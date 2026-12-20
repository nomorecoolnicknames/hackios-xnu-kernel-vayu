/*
 * vayu_nfc_ctl: the phone's NFC controller (NXP PN553, i2c@a84000) from userland, over the kernel's
 * raw NCI channel "com.vayu.nfc.nci" (bsd/dev/vayu_nfc.c, boot-arg vayu_nfc_nci_user=1).
 *
 * The run of 2026-11-30 (i16-v2-nfclisten, vayu_nfc_listen=1) ended with the chip answering all 23
 * frames of the probe without an error, and no "61 05" (RF_INTF_ACTIVATED_NTF) in it: nothing had
 * asked the controller for a Listen or a Poll cycle, because nothing in userland did. This program is
 * that something. It is the whole host of the RF interface: it sends
 *
 *   CORE_RESET_CMD     20 00 01 00            (keep configuration)
 *   CORE_INIT_CMD      20 01 00 | 20 01 02 00 00
 *   CORE_SET_CONFIG_CMD 20 02 ...             (the card's side only: LI_FWI 0x07 and LA_SEL_INFO
 *                                              0x20, then RF_FIELD_INFO 0x01 for the 61 07 field
 *                                              notifications -- the driver's step 2 with
 *                                              vayu_nfc_listen=1, sent by the host that has the chip)
 *   RF_DISCOVER_MAP_CMD 21 00 ...             (T1T/T2T/T3T in Frame, ISO-DEP in ISO-DEP, poll and,
 *                                              with it, the same ISO-DEP mapped in Listen mode)
 *   RF_DISCOVER_CMD    21 03 ...              (NFC-A poll 0x00 and NFC-A listen 0x80)
 *
 * and then reads what comes back for --secs seconds: RF_DISCOVER_NTF (61 03), RF_INTF_ACTIVATED_NTF
 * (61 05), RF_DEACTIVATE_NTF (61 06), RF_FIELD_INFO_NTF (61 07), CORE_CONN_CREDITS_NTF (60 06) and
 * the chip's error notifications. An activation of NFC-A is decoded into SENS_RES (ATQA), NFCID1
 * (the UID) and SEL_RES (the SAK), and, when the interface is ISO-DEP and the chip appends it, the
 * ATS. With --apdu the program is a reader: it sends that command APDU to the activated ISO-DEP tag
 * as a data packet on connection 0 and prints the answer and its status word.
 *
 * It is also the terminal side of this port's emulated card. The card's own logic is the kernel's
 * Type 4 NDEF application (vayu_nfc_tag_hce=4: CC E103, NDEF E104, SELECT/READ BINARY/UPDATE BINARY),
 * reachable without any radio through the kernel's event channel "com.vayu.nfc.events": "hce HEX"
 * hands the card one command APDU and answers with its R-APDU and status word. That is what
 * --hce-apdu (default: SELECT AID D2760000850101) uses, and what --listen puts in the middle of a
 * real terminal exchange: the terminal's C-APDU comes in on the data connection, goes to the kernel's
 * card, and its answer goes back to the terminal.
 *
 * Boot-args of the kernel side (all default 0, so none of this runs unless asked for):
 *   vayu_nfc_nci_user=1     the raw NCI channel this program opens; the kernel then reads the pins
 *                           and leaves the chip to userland
 *   vayu_nfc_xnu_tlmm=1     the pin exception the I2C transactions need, as for every step >= 2
 *   vayu_nfc_listen=1       the card's side: LI_FWI 0x07, LA_SEL_INFO 0x20 and the 500 us look at
 *                           the IRQ line between a Listen activation and its deactivation
 *   vayu_nfc_tag_hce=4      the kernel's Type 4 NDEF application behind "hce HEX" (with
 *                           vayu_nfc_listen=1 for a real terminal; without the radio it needs no
 *                           more than the events channel)
 *
 * Nothing here writes to the controller's flash, its configuration or its fuses: CORE_RESET keeps
 * the configuration, and the only commands that leave this program are the four above, one command
 * APDU when asked for one, and RF_DEACTIVATE. The emulated card's NDEF lives in the kernel's RAM.
 *
 * Usage:
 *   vayu_nfc_ctl [-s SECS] [--poll-only | --listen-only] [--apdu HEX] [-v]
 *   vayu_nfc_ctl --hce-apdu [HEX] | --hce-text TEXT | --hce-uri URI | --status
 *   vayu_nfc_ctl --listen [-s SECS] [--hce-text TEXT]     (needs both channels of the kernel)
 *
 * The NCI codes and layouts are NFC Forum NCI 1.0's (§7), the same ones bsd/dev/vayu_nfc.c's steps
 * 2..4 use; NCI 2.x chips (the PN553 reports 2.0 in CORE_RESET_NTF) differ only where the code says.
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <notify.h>

#include <sys/ioctl.h>
#include <sys/kern_control.h>
#include <sys/socket.h>
#include <sys/sys_domain.h>
#include <sys/types.h>

#define NCI_CTL_NAME            "com.vayu.nfc.nci"
#define NCI_EVENT_NAME          "com.vayu.nfc.events"

/* NCI's message types and group ids (NCI 1.0 §4.2). */
#define NCI_MT_DATA             0x00
#define NCI_MT_CMD              0x20
#define NCI_MT_RSP              0x40
#define NCI_MT_NTF              0x60
#define NCI_GID_CORE            0x00
#define NCI_GID_RF              0x01
#define NCI_GID_NFCEE           0x02
#define NCI_GID_PROP            0x0f

/* The RF technology-and-mode values the discovery asks for (NCI 1.0 §6.3). */
#define NCI_TECH_A_POLL         0x00
#define NCI_TECH_B_POLL         0x01
#define NCI_TECH_F_POLL         0x02
#define NCI_TECH_A_LISTEN       0x80
#define NCI_TECH_B_LISTEN       0x81
#define NCI_FREQUENCY_212       0x00
#define NCI_FREQUENCY_424       0x01

/* The interfaces and protocols of RF_DISCOVER_MAP (NCI 1.0 §6.1). */
#define NCI_IF_FRAME            0x01
#define NCI_IF_ISO_DEP          0x02
#define NCI_PROTO_T1T           0x01
#define NCI_PROTO_T2T           0x02
#define NCI_PROTO_T3T           0x03
#define NCI_PROTO_ISO_DEP       0x04
#define NCI_MODE_POLL           0x01
#define NCI_MODE_LISTEN         0x02

/* RF_DEACTIVATE_CMD's types (NCI 1.0 §6.6.2): back to discovery, or to idle. */
#define NCI_DEACTIVATE_DISCOVERY 0x03
#define NCI_DEACTIVATE_IDLE     0x00

/*
 * The RF parameters of the card's side (the driver's step 2, vayu_nfc_listen=1): the frame waiting
 * time a terminal accepts (LI_FWI, EMV Contactless Book D's 38.66 ms ceiling) and the ISO-DEP bit of
 * the SAK (LA_SEL_INFO), without which no terminal sends RATS. RF_FIELD_INFO only turns on the 61 07
 * notifications that say the terminal's field came and went.
 */
#define NCI_PARAM_LA_SEL_INFO   0x32
#define NCI_PARAM_LA_BIT_FRAME_SDD 0x30
#define NCI_PARAM_LA_NFCID1     0x33
#define NCI_PARAM_LI_FWI        0x58
#define NCI_PARAM_RF_FIELD_INFO 0x80
#define LA_SEL_INFO_ISO_DEP     0x20
#define LI_FWI_EMV_MAX          0x07

/* A data packet's PBF flag: more segments of the same message follow (NCI 1.0 §3.4.2). */
#define NCI_DATA_PBF            0x10

#define NCI_FRAME_MAX           258             /* 3 + the 255-byte payload NCI allows */
#define NCI_SHOW                32              /* bytes of a frame in one line */
#define SELECT_NDEF_AID         "00A4040007D2760000850101"

static unsigned trace_level = 1;                /* -v: every frame, both directions */

/* Milliseconds on the host's monotonic clock: every deadline of this program is one. */
static uint64_t
ms_now(void)
{
	struct timespec now;

	if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
		return 0;
	}
	return (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
}

static void
dump(const char *prefix, const uint8_t *bytes, size_t length)
{
	char line[3 * NCI_SHOW + 8];
	size_t shown = length < NCI_SHOW ? length : NCI_SHOW;
	size_t used = 0;

	for (size_t i = 0; i < shown; i++) {
		used += (size_t)snprintf(line + used, sizeof(line) - used, "%s%02x", i ? " " : "", bytes[i]);
	}
	if (length > shown) {
		snprintf(line + used, sizeof(line) - used, " ..");
	}
	printf("%s %zu byte%s: %s\n", prefix, length, length == 1 ? "" : "s", line);
}

static unsigned
hex_to_bytes(const char *text, uint8_t *out, unsigned capacity)
{
	unsigned digits = 0, length = 0;

	for (const char *c = text; *c != 0; c++) {
		unsigned value;

		if (*c >= '0' && *c <= '9') {
			value = (unsigned)(*c - '0');
		} else if (*c >= 'a' && *c <= 'f') {
			value = (unsigned)(*c - 'a' + 10);
		} else if (*c >= 'A' && *c <= 'F') {
			value = (unsigned)(*c - 'A' + 10);
		} else if (*c == ':' || *c == '-' || *c == ' ') {
			continue;
		} else {
			return 0;
		}
		if (length == capacity) {
			return 0;
		}
		if (digits == 0) {
			out[length] = (uint8_t)(value << 4);
		} else {
			out[length++] |= (uint8_t)value;
		}
		digits = (digits + 1) & 1;
	}
	return digits == 0 ? length : 0;
}

static char *
bytes_to_hex(const uint8_t *bytes, unsigned length, char *out, size_t capacity)
{
	size_t used = 0;

	out[0] = 0;
	for (unsigned i = 0; i < length && used + 3 < capacity; i++) {
		used += (size_t)snprintf(out + used, capacity - used, "%02x", bytes[i]);
	}
	return out;
}

/*
 * One kernel control by name: the socket, CTLIOCGINFO for its id, then the connect that runs the
 * driver's ctl_connect (which is where the chip is taken).
 */
static int
control_open(const char *name, const char *what)
{
	struct ctl_info info;
	struct sockaddr_ctl address;
	int fd, error;

	fd = socket(PF_SYSTEM, SOCK_STREAM, SYSPROTO_CONTROL);
	if (fd < 0) {
		fprintf(stderr, "vayu_nfc_ctl: socket(PF_SYSTEM): %s\n", strerror(errno));
		return -1;
	}
	memset(&info, 0, sizeof(info));
	snprintf(info.ctl_name, sizeof(info.ctl_name), "%s", name);
	if (ioctl(fd, CTLIOCGINFO, &info) != 0) {
		fprintf(stderr, "vayu_nfc_ctl: %s: ioctl(CTLIOCGINFO): %s (is %s registered?)\n", what,
		    strerror(errno), name);
		close(fd);
		return -1;
	}
	memset(&address, 0, sizeof(address));
	address.sc_len = sizeof(address);
	address.sc_family = AF_SYSTEM;
	address.ss_sysaddr = AF_SYS_CONTROL;
	address.sc_id = info.ctl_id;
	address.sc_unit = 0;
	if (connect(fd, (struct sockaddr *)&address, sizeof(address)) != 0) {
		error = errno;
		fprintf(stderr, "vayu_nfc_ctl: %s: connect(%s): %s\n", what, name, strerror(error));
		close(fd);
		return -1;
	}
	if (trace_level >= 1) {
		printf("%s: %s open\n", what, name);
	}
	return fd;
}

/* One write of the whole buffer, or -1: a kernel control takes one frame per write here. */
static int
channel_write(int fd, const uint8_t *bytes, size_t length)
{
	size_t sent = 0;

	while (sent < length) {
		ssize_t wrote = write(fd, bytes + sent, length - sent);

		if (wrote < 0) {
			if (errno == EINTR) {
				continue;
			}
			return -1;
		}
		if (wrote == 0) {
			return -1;
		}
		sent += (size_t)wrote;
	}
	return 0;
}

/* One read with a deadline in milliseconds: the length, 0 on the deadline, -1 on an error or EOF. */
static int
channel_read(int fd, uint8_t *bytes, size_t capacity, int timeout_ms)
{
	struct pollfd want;
	uint64_t deadline = ms_now() + (uint64_t)(timeout_ms < 0 ? 0 : timeout_ms);
	int ready;

	for (;;) {
		uint64_t now = ms_now();
		long slice = 0;

		if (now >= deadline) {
			slice = 0;
		} else {
			slice = (long)(deadline - now);
			if (slice > timeout_ms) {
				slice = timeout_ms;
			}
		}
		want.fd = fd;
		want.events = POLLIN;
		want.revents = 0;
		ready = poll(&want, 1, (int)slice);
		if (ready < 0) {
			if (errno == EINTR) {
				continue;
			}
			return -1;
		}
		if (ready == 0) {
			if (ms_now() >= deadline) {
				return 0;
			}
			continue;
		}
		if ((want.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
			return -1;
		}
		{
			ssize_t got = read(fd, bytes, capacity);

			if (got > 0) {
				return (int)got;
			}
			if (got == 0) {
				return -1;
			}
			if (errno == EINTR || errno == EAGAIN) {
				continue;
			}
			return -1;
		}
	}
}

static const char *
message_name(uint8_t byte0)
{
	switch (byte0 & 0xe0) {
	case NCI_MT_DATA: return "data";
	case NCI_MT_CMD: return "command";
	case NCI_MT_RSP: return "response";
	case NCI_MT_NTF: return "notification";
	}
	return "?";
}

static const char *
notification_name(uint8_t gid, uint8_t oid)
{
	if (gid == NCI_GID_CORE) {
		switch (oid) {
		case 0x00: return "CORE_RESET_NTF";
		case 0x01: return "CORE_INIT_NTF";
		case 0x06: return "CORE_CONN_CREDITS_NTF";
		case 0x07: return "CORE_GENERIC_ERROR_NTF";
		case 0x08: return "CORE_INTERFACE_ERROR_NTF";
		}
	}
	if (gid == NCI_GID_RF) {
		switch (oid) {
		case 0x03: return "RF_DISCOVER_NTF";
		case 0x05: return "RF_INTF_ACTIVATED_NTF";
		case 0x06: return "RF_DEACTIVATE_NTF";
		case 0x07: return "RF_FIELD_INFO_NTF";
		}
	}
	return "unknown";
}

static const char *
tech_name(uint8_t tech)
{
	switch (tech) {
	case NCI_TECH_A_POLL: return "NFC-A poll";
	case NCI_TECH_B_POLL: return "NFC-B poll";
	case NCI_TECH_F_POLL: return "NFC-F poll";
	case 0x06: return "NFC-V poll";
	case NCI_TECH_A_LISTEN: return "NFC-A listen";
	case NCI_TECH_B_LISTEN: return "NFC-B listen";
	}
	return "unknown";
}

static const char *
protocol_name(uint8_t protocol)
{
	switch (protocol) {
	case NCI_PROTO_T1T: return "T1T";
	case NCI_PROTO_T2T: return "T2T";
	case NCI_PROTO_T3T: return "T3T";
	case NCI_PROTO_ISO_DEP: return "ISO-DEP";
	case 0x05: return "NFC-DEP";
	case 0x06: return "T5T";
	}
	return "unknown";
}

/* What one session needs to know about the chip's answer to an activation (61 05). */
struct activation {
	bool valid;
	uint8_t discovery_id;
	uint8_t interface;
	uint8_t protocol;
	uint8_t tech;
	unsigned max_payload;           /* one data packet's ceiling, from the notification */
	unsigned credits;               /* data packets the chip takes before 60 06 grants more */
	uint8_t uid[10];
	unsigned uid_length;
	uint8_t atqa[2];
	bool have_sak;
	uint8_t sak;
	uint8_t ats[NCI_FRAME_MAX];
	unsigned ats_length;
};

/*
 * The technology-specific parameters of an activation (NCI 1.0 §7.1.2, table "Activation Parameters
 * for NFC-A technology"): SENS_RES, NFCID1 Length, NFCID1, SEL_RES Length, SEL_RES. NCI 2.x chips
 * append the ATS after SEL_RES, so whatever is left once the named fields are consumed is printed as
 * the ATS and never guessed at.
 */
static void
decode_nfc_a(struct activation *found, const uint8_t *parameters, unsigned length)
{
	unsigned offset, id_length, sel_length;

	if (length < 3) {
		return;
	}
	found->atqa[0] = parameters[0];
	found->atqa[1] = parameters[1];
	id_length = parameters[2];
	if (id_length > sizeof(found->uid) || 3 + id_length > length) {
		return;
	}
	found->uid_length = id_length;
	memcpy(found->uid, parameters + 3, id_length);
	offset = 3 + id_length;
	if (offset >= length) {
		return;
	}
	sel_length = parameters[offset];
	if (sel_length >= 1 && offset + 1 < length) {
		found->have_sak = true;
		found->sak = parameters[offset + 1];
		offset += 1 + sel_length;
	} else {
		offset += 1;
	}
	if (offset < length) {
		found->ats_length = length - offset;
		memcpy(found->ats, parameters + offset, found->ats_length);
	}
}

static void
print_activation(const struct activation *found)
{
	char uid[3 * sizeof(found->uid) + 1], sak[4], ats[3 * sizeof(found->ats) + 1];

	if (found->uid_length == 0) {
		printf("tag: no uid in the activation's parameters (tech %s, protocol %s)\n",
		    tech_name(found->tech), protocol_name(found->protocol));
		return;
	}
	snprintf(sak, sizeof(sak), "%02x", found->have_sak ? found->sak : 0);
	printf("tag: uid %s atqa %02x%02x sak %s protocol %s interface %#x\n",
	    bytes_to_hex(found->uid, found->uid_length, uid, sizeof(uid)), found->atqa[0],
	    found->atqa[1], found->have_sak ? sak : "-", protocol_name(found->protocol),
	    found->interface);
	if (found->ats_length != 0) {
		printf("tag: ats %s (%u byte%s, NCI 2.x parameter block)\n",
		    bytes_to_hex(found->ats, found->ats_length, ats, sizeof(ats)), found->ats_length,
		    found->ats_length == 1 ? "" : "s");
	}
}

/*
 * The chip's answer to one of this program's commands: 4x gid oid len payload. Anything else that
 * arrives meanwhile (the 60 00 of a reset, a credit grant, a notification about the field) is printed
 * and skipped, so a wait for a response cannot swallow what it was not looking for.
 */
static int
wait_response(int fd, uint8_t gid, uint8_t oid, uint8_t *frame, size_t capacity, int timeout_ms,
    uint8_t *credits_seen)
{
	uint64_t deadline = ms_now() + (uint64_t)timeout_ms;

	for (;;) {
		uint64_t now = ms_now();
		int got;

		if (now >= deadline) {
			return -1;
		}
		got = channel_read(fd, frame, capacity, (int)(deadline - now));
		if (got <= 0) {
			return -1;
		}
		if (got < 3) {
			fprintf(stderr, "vayu_nfc_ctl: a %d-byte read is not a frame\n", got);
			continue;
		}
		if (frame[0] == (NCI_MT_RSP | gid) && frame[1] == oid) {
			if (trace_level >= 1) {
				dump("  <-", frame, (size_t)got);
			}
			return got;
		}
		if (frame[0] == (NCI_MT_NTF | NCI_GID_CORE) && frame[1] == 0x06 && got >= 6 &&
		    credits_seen != NULL) {
			*credits_seen = frame[5];
			continue;
		}
		if (trace_level >= 1) {
			printf("  <- %s\n", (frame[0] & 0xe0) == NCI_MT_NTF && got >= 3 ?
			    notification_name(frame[1], frame[2]) : message_name(frame[0]));
			dump("  <-", frame, (size_t)got);
		}
	}
}

/* The status byte of a response: 4x gid oid status. */
static uint8_t
response_status(const uint8_t *frame, int length)
{
	if (length < 4) {
		return 0xff;
	}
	return frame[3];
}

/*
 * The lines of the kernel's event channel: "hce command=12 response=2 sw=9000 data=e103", "status ...",
 * "ndef text bytes=13", "error ...". One line at a time, with the socket's own buffering between calls.
 */
static char event_buffer[2048];
static size_t event_length;

static int
event_read_line(int fd, char *line, size_t capacity, int timeout_ms)
{
	uint64_t deadline = ms_now() + (uint64_t)timeout_ms;

	for (;;) {
		char *newline;
		uint64_t now = ms_now();
		int got;

		if (event_length != 0 && (newline = memchr(event_buffer, '\n', event_length)) != NULL) {
			size_t actual = (size_t)(newline - event_buffer);
			size_t shown = actual < capacity ? actual : capacity - 1;

			memcpy(line, event_buffer, shown);
			line[shown] = 0;
			memmove(event_buffer, newline + 1, event_length - actual - 1);
			event_length -= actual + 1;
			return (int)shown;
		}
		if (now >= deadline) {
			return -1;
		}
		got = channel_read(fd, (uint8_t *)event_buffer + event_length,
		    sizeof(event_buffer) - event_length, (int)(deadline - now));
		if (got <= 0) {
			return -1;
		}
		event_length += (size_t)got;
		if (event_length == sizeof(event_buffer)) {
			fprintf(stderr, "vayu_nfc_ctl: an event line is longer than %zu bytes\n",
			    sizeof(event_buffer));
			event_length = 0;
		}
	}
}

static int
event_send_line(int fd, const char *line, size_t length)
{
	return channel_write(fd, (const uint8_t *)line, length);
}

/* One "hce HEX" to the kernel's card, and its answer parsed out of the line it brings back. */
static int
hce_apdu(const char *events_name, const uint8_t *command, unsigned command_length, uint8_t *answer,
    unsigned *answer_length, uint16_t *status)
{
	char line[2 * NCI_FRAME_MAX + 16];
	char reply[1024];
	int fd, got, length;
	const char *field;

	*answer_length = 0;
	*status = 0;
	fd = control_open(events_name, "events");
	if (fd < 0) {
		return -1;
	}
	length = snprintf(line, sizeof(line), "hce ");
	if (length < 0 || (size_t)length + 2 * command_length + 2 > sizeof(line)) {
		fprintf(stderr, "vayu_nfc_ctl: a %u-byte APDU does not fit one line\n", command_length);
		close(fd);
		return -1;
	}
	for (unsigned i = 0; i < command_length; i++) {
		length += snprintf(line + length, sizeof(line) - (size_t)length, "%02x", command[i]);
	}
	line[length++] = '\n';
	if (event_send_line(fd, line, (size_t)length) != 0) {
		fprintf(stderr, "vayu_nfc_ctl: events: the APDU is not sent: %s\n", strerror(errno));
		close(fd);
		return -1;
	}
	for (;;) {
		got = event_read_line(fd, reply, sizeof(reply), 5000);
		if (got < 0) {
			fprintf(stderr, "vayu_nfc_ctl: events: no answer to the APDU within 5 s\n");
			close(fd);
			return -1;
		}
		if (trace_level >= 2) {
			printf("  <- %s\n", reply);
		}
		if (strncmp(reply, "error ", 6) == 0) {
			fprintf(stderr, "vayu_nfc_ctl: the card refused the APDU: %s\n", reply + 6);
			close(fd);
			return -1;
		}
		if (strncmp(reply, "hce ", 4) == 0) {
			break;
		}
	}
	close(fd);

	field = strstr(reply, "sw=");
	if (field != NULL) {
		unsigned long value = strtoul(field + 3, NULL, 16);

		*status = (uint16_t)(value & 0xffff);
	}
	field = strstr(reply, "response=");
	if (field != NULL) {
		*answer_length = (unsigned)strtoul(field + 9, NULL, 10);
	}
	field = strstr(reply, "data=");
	if (field != NULL) {
		unsigned parsed = hex_to_bytes(field + 5, answer, NCI_FRAME_MAX);

		if (parsed == 0 && *answer_length != 0) {
			fprintf(stderr, "vayu_nfc_ctl: the card's answer is not hex: %s\n", field + 5);
			return -1;
		}
		*answer_length = parsed;
	}
	return 0;
}

static int
event_command(const char *events_name, const char *line)
{
	char reply[1024];
	int fd, length, got;

	fd = control_open(events_name, "events");
	if (fd < 0) {
		return 1;
	}
	length = snprintf(reply, sizeof(reply), "%s\n", line);
	if (event_send_line(fd, reply, (size_t)length) != 0) {
		fprintf(stderr, "vayu_nfc_ctl: events: \"%s\" is not sent: %s\n", line, strerror(errno));
		close(fd);
		return 1;
	}
	for (;;) {
		got = event_read_line(fd, reply, sizeof(reply), 3000);
		if (got < 0) {
			fprintf(stderr, "vayu_nfc_ctl: events: no answer to \"%s\"\n", line);
			close(fd);
			return 1;
		}
		if (trace_level >= 2) {
			printf("  <- %s\n", reply);
		}
		if (strncmp(reply, "error ", 6) == 0) {
			fprintf(stderr, "vayu_nfc_ctl: %s\n", reply + 6);
			close(fd);
			return 1;
		}
		if (strncmp(reply, "status ", 7) == 0 || strncmp(reply, "ndef ", 5) == 0 || strncmp(reply, "card ", 5) == 0) {
			printf("%s\n", reply);
			close(fd);
			return 0;
		}
	}
}

/* The chip's answer to one frame of this program's own: print, then hand it back to the caller. */
static int
send_command(int fd, const uint8_t *frame, size_t length)
{
	if (trace_level >= 1) {
		dump("  ->", frame, length);
	}
	if (channel_write(fd, frame, length) != 0) {
		fprintf(stderr, "vayu_nfc_ctl: the %zu-byte frame is not sent: %s\n", length,
		    strerror(errno));
		return -1;
	}
	return 0;
}

/*
 * CORE_RESET_CMD with "keep configuration" (0x00), then its response and the CORE_RESET_NTF of an
 * NCI 2.x chip. Returns the NCI version the chip reports (0x10, 0x20, ...), 0 if it said none.
 */
static uint8_t
core_reset(int fd)
{
	static const uint8_t command[] = { NCI_MT_CMD | NCI_GID_CORE, 0x00, 0x01, 0x00 };
	uint8_t frame[NCI_FRAME_MAX];
	uint8_t version = 0;
	uint64_t deadline;
	int length;

	if (send_command(fd, command, sizeof(command)) != 0) {
		return 0;
	}
	length = wait_response(fd, NCI_GID_CORE, 0x00, frame, sizeof(frame), 1000, NULL);
	if (length < 4) {
		fprintf(stderr, "vayu_nfc_ctl: CORE_RESET_CMD: no response within 1 s\n");
		return 0;
	}
	if (response_status(frame, length) != 0) {
		fprintf(stderr, "vayu_nfc_ctl: CORE_RESET_RSP: status %#x\n", response_status(frame, length));
		return 0;
	}
	if (frame[2] >= 3) {
		version = frame[4];
		printf("core: reset, NCI version %#02x, configuration %#x\n", version, frame[5]);
	} else {
		printf("core: reset, NCI 2.x style (the version comes in CORE_RESET_NTF)\n");
	}

	/* The 2.x notification follows within a few milliseconds; its version byte is what CORE_INIT needs. */
	deadline = ms_now() + 500;
	while (ms_now() < deadline) {
		int got = channel_read(fd, frame, sizeof(frame), (int)(deadline - ms_now()));

		if (got <= 0) {
			break;
		}
		if (trace_level >= 1) {
			dump("  <-", frame, (size_t)got);
		}
		if (got >= 8 && frame[0] == (NCI_MT_NTF | NCI_GID_CORE) && frame[1] == 0x00 &&
		    frame[2] >= 5) {
			unsigned info_length = frame[7];

			if (info_length > (unsigned)frame[2] - 5) {
				info_length = (unsigned)frame[2] - 5;
			}
			version = frame[5];
			printf("core: CORE_RESET_NTF: trigger %#x, configuration %#x, NCI version %#02x, "
			    "manufacturer %#x, info %u byte%s\n", frame[3], frame[4], version, frame[6],
			    info_length, info_length == 1 ? "" : "s");
		}
	}
	return version;
}

/* CORE_INIT_CMD, in the form the chip's NCI version wants; 0 when the chip took it. */
static int
core_init(int fd, uint8_t version)
{
	static const uint8_t init_1x[] = { NCI_MT_CMD | NCI_GID_CORE, 0x01, 0x00 };
	static const uint8_t init_2x[] = { NCI_MT_CMD | NCI_GID_CORE, 0x01, 0x02, 0x00, 0x00 };
	const uint8_t *command = (version >> 4) >= 2 ? init_2x : init_1x;
	size_t command_length = (version >> 4) >= 2 ? sizeof(init_2x) : sizeof(init_1x);
	uint8_t frame[NCI_FRAME_MAX];
	char shown[4 * 32 + 1];
	int length;

	if (send_command(fd, command, command_length) != 0) {
		return -1;
	}
	length = wait_response(fd, NCI_GID_CORE, 0x01, frame, sizeof(frame), 1000, NULL);
	if (length < 4) {
		fprintf(stderr, "vayu_nfc_ctl: CORE_INIT_CMD: no response within 1 s\n");
		return -1;
	}
	if (response_status(frame, length) != 0) {
		fprintf(stderr, "vayu_nfc_ctl: CORE_INIT_RSP: status %#x\n", response_status(frame, length));
		return -1;
	}
	bytes_to_hex(frame + 3, frame[2], shown, sizeof(shown));
	printf("core: init, %u-byte payload: %s\n", frame[2], shown);
	if ((version >> 4) >= 2 && length >= 12) {
		printf("core: %u logical connection%s, %u-byte control payload\n", frame[7],
		    frame[7] == 1 ? "" : "s", frame[11]);
	}
	return 0;
}


/* ---- M05: Read-only PN553 UICC-SWP / NFCEE probe (--probe-nfcee, opt-in --route-uicc) ---- */
static const char *
nfcee_status_str(uint8_t s)
{
	switch (s) {
	case 0x00: return "DISABLED";
	case 0x01: return "ENABLED";
	case 0x02: return "UNRECOVERABLE";
	default:   return "?";
	}
}

static const char *
nfcee_proto_str(uint8_t p)
{
	switch (p) {
	case 0x00: return "APDU";
	case 0x01: return "HCI-Access";
	case 0x02: return "T3T";
	case 0x03: return "Transparent";
	case 0x05: return "NCI-NFCEE";
	case 0x80: return "NXP-HCI";
	default:   return "?";
	}
}

static void
probe_get_config_ids(int fd, const uint16_t *ids, unsigned count)
{
	uint8_t cmd[64], frame[NCI_FRAME_MAX];
	unsigned pos = 4;
	int len;

	cmd[0] = NCI_MT_CMD | NCI_GID_CORE;
	cmd[1] = 0x03; /* CORE_GET_CONFIG */
	cmd[3] = (uint8_t)count;
	for (unsigned i = 0; i < count; i++) {
		if (ids[i] >= 0xa000u) {
			cmd[pos++] = (uint8_t)(ids[i] >> 8);
			cmd[pos++] = (uint8_t)(ids[i] & 0xff);
		} else {
			cmd[pos++] = (uint8_t)ids[i];
		}
	}
	cmd[2] = (uint8_t)(pos - 3);
	if (send_command(fd, cmd, pos) != 0) {
		printf("nfcee: CORE_GET_CONFIG send failed\n");
		return;
	}
	len = wait_response(fd, NCI_GID_CORE, 0x03, frame, sizeof(frame), 1000, NULL);
	if (len < 4) {
		printf("nfcee: CORE_GET_CONFIG timeout/short (len=%d)\n", len);
		return;
	}
	printf("nfcee: 40 03 GET_CONFIG_RSP: status=%#x", frame[3]);
	if (len >= 5) {
		unsigned p = 5, end = 3 + frame[2], n = frame[4];
		if (end > (unsigned)len) end = (unsigned)len;
		printf(" n=%u:", n);
		for (unsigned i = 0; i < n && p < end; i++) {
			uint16_t id;
			if (frame[p] >= 0xa0 && p + 1 < end) {
				id = (uint16_t)((frame[p] << 8) | frame[p + 1]);
				p += 2;
			} else {
				id = frame[p++];
			}
			if (p >= end) break;
			unsigned vlen = frame[p++];
			if (p + vlen > end) break;
			char hex[132];
			bytes_to_hex(frame + p, vlen > 64 ? 64 : vlen, hex, sizeof(hex));
			printf(" [0x%04x(%u)=%s]", id, vlen, hex);
			p += vlen;
		}
	}
	printf("\n");
}

static int
run_probe_nfcee(int fd, bool route_uicc)
{
	static const uint8_t prop_ext[] = { NCI_MT_CMD | NCI_GID_PROP, 0x02, 0x00 };
	static const uint8_t disc_cmd[] = { NCI_MT_CMD | NCI_GID_NFCEE, 0x00, 0x01, 0x01 };
	static const uint16_t pair_ec_ed[] = { 0xa0ec, 0xa0ed };
	static const uint16_t extra_ids[] = { 0xa012, 0xa037, 0xa040, 0xa0d4, 0xa00f };
	uint8_t frame[NCI_FRAME_MAX];
	char hex[2 * NCI_FRAME_MAX + 1];
	int len;
	bool saw_uicc_02 = false;

	/* Activate NXP proprietary extensions (volatile RAM, does NOT write EEPROM). */
	if (send_command(fd, prop_ext, sizeof(prop_ext)) == 0) {
		len = wait_response(fd, NCI_GID_PROP, 0x02, frame, sizeof(frame), 1000, NULL);
		printf("nfcee: 2f 02 NXP_ACT_PROP_EXTN -> len=%d status=%#x\n",
		    len, len >= 4 ? frame[3] : 0xff);
	}
	/* Read-only factory EEPROM inspection */
	probe_get_config_ids(fd, pair_ec_ed, 2);
	for (unsigned i = 0; i < sizeof(extra_ids) / sizeof(extra_ids[0]); i++) {
		probe_get_config_ids(fd, &extra_ids[i], 1);
	}
	/* Real NFCEE_DISCOVER directly to PN553 */
	if (send_command(fd, disc_cmd, sizeof(disc_cmd)) != 0) {
		fprintf(stderr, "vayu_nfc_ctl: NFCEE_DISCOVER send failed\n");
		return 1;
	}
	len = wait_response(fd, NCI_GID_NFCEE, 0x00, frame, sizeof(frame), 1500, NULL);
	if (len < 5) {
		fprintf(stderr, "vayu_nfc_ctl: NFCEE_DISCOVER_RSP timeout/short (len=%d)\n", len);
		return 1;
	}
	printf("nfcee: 42 00 NFCEE_DISCOVER_RSP: status=%#x count=%u\n", frame[3], frame[4]);

	/* Drain all 62 00 NFCEE_DISCOVER_NTFs for up to 1200 ms */
	uint64_t deadline = ms_now() + 1200;
	unsigned ntfs = 0;
	while (ms_now() < deadline) {
		int rem = (int)(deadline - ms_now());
		if (rem <= 0) break;
		int got = channel_read(fd, frame, sizeof(frame), rem > 250 ? 250 : rem);
		if (got <= 0) continue;
		bytes_to_hex(frame, (size_t)got, hex, sizeof(hex));
		if (frame[0] == (NCI_MT_NTF | NCI_GID_NFCEE) && frame[1] == 0x00 && got >= 6) {
			uint8_t id = frame[3], st = frame[4], np = frame[5];
			ntfs++;
			if (id == 0x02) saw_uicc_02 = true;
			printf("nfcee: 62 00 NTF #%u: id=0x%02x status=%u(%s) nproto=%u [",
			    ntfs, id, st, nfcee_status_str(st), np);
			for (unsigned k = 0; k < np && 6 + k < (unsigned)got; k++) {
				printf("%s0x%02x(%s)", k ? "," : "", frame[6 + k], nfcee_proto_str(frame[6 + k]));
			}
			printf("] raw=%s\n", hex);
		} else {
			printf("nfcee: extra frame (%d B): %s\n", got, hex);
		}
	}
	printf("nfcee: summary: %u NTF(s), uicc_0x02=%s\n", ntfs, saw_uicc_02 ? "YES" : "NO");

	if (route_uicc && saw_uicc_02) {
		static const uint8_t mode_on[]  = { NCI_MT_CMD | NCI_GID_NFCEE, 0x01, 0x02, 0x02, 0x01 };
		static const uint8_t mode_off[] = { NCI_MT_CMD | NCI_GID_NFCEE, 0x01, 0x02, 0x02, 0x00 };
		static const uint8_t rt_uicc[]  = { NCI_MT_CMD | NCI_GID_RF, 0x01, 0x07, 0x00, 0x01, 0x01, 0x03, 0x02, 0x07, 0x04 };
		if (send_command(fd, mode_on, sizeof(mode_on)) == 0) {
			len = wait_response(fd, NCI_GID_NFCEE, 0x01, frame, sizeof(frame), 1000, NULL);
			printf("nfcee: 22 01 mode_on(0x02) -> len=%d status=%#x\n", len, len >= 4 ? frame[3] : 0xff);
		}
		if (send_command(fd, rt_uicc, sizeof(rt_uicc)) == 0) {
			len = wait_response(fd, NCI_GID_RF, 0x01, frame, sizeof(frame), 1000, NULL);
			printf("nfcee: 21 01 route ISO-DEP->0x02(power 0x07) -> len=%d status=%#x\n", len, len >= 4 ? frame[3] : 0xff);
		}
		if (send_command(fd, mode_off, sizeof(mode_off)) == 0) {
			(void)wait_response(fd, NCI_GID_NFCEE, 0x01, frame, sizeof(frame), 500, NULL);
		}
	} else if (route_uicc) {
		printf("nfcee: --route-uicc skipped because NFCEE 0x02 was NOT reported by PN553\n");
	}
	return 0;
}

/*
 * CORE_SET_CONFIG_CMD: 20 02, the payload length, the number of parameters, then id, length, value
 * for each. One command per group of parameters, as the driver does: the chip may take one group and
 * refuse the other, and a refused group is reported and not fatal for the ones that were taken.
 */
static int
set_config(int fd, const uint8_t (*parameters)[2], unsigned count, const char *what, bool fatal)
{
	uint8_t command[4 + 3 * 4], frame[NCI_FRAME_MAX];
	int length;
	uint8_t status;

	if (count == 0 || count > 4) {
		return -1;
	}
	command[0] = NCI_MT_CMD | NCI_GID_CORE;
	command[1] = 0x02;
	command[2] = (uint8_t)(1 + 3 * count);
	command[3] = (uint8_t)count;
	for (unsigned i = 0; i < count; i++) {
		command[4 + 3 * i] = parameters[i][0];
		command[5 + 3 * i] = 0x01;
		command[6 + 3 * i] = parameters[i][1];
	}
	if (send_command(fd, command, 4 + 3 * count) != 0) {
		return -1;
	}
	length = wait_response(fd, NCI_GID_CORE, 0x02, frame, sizeof(frame), 1000, NULL);
	if (length < 4) {
		fprintf(stderr, "vayu_nfc_ctl: CORE_SET_CONFIG_CMD (%s): no response within 1 s\n", what);
		return -1;
	}
	status = response_status(frame, length);
	if (status != 0) {
		if (fatal) {
			fprintf(stderr, "vayu_nfc_ctl: CORE_SET_CONFIG_CMD (%s): status %#x\n", what, status);
		} else {
			printf("rf: CORE_SET_CONFIG_CMD (%s): status %#x, not fatal\n", what, status);
		}
		return -1;
	}
	printf("rf: %s accepted\n", what);
	return 0;
}

/* The two groups the card's side needs before RF_DISCOVER_MAP, in the driver's own order. */
struct ctl_param {
	uint8_t id;
	uint8_t length;
	const uint8_t *value;
};

static int
set_config_values(int fd, const struct ctl_param *params, unsigned count, const char *what, bool fatal)
{
	uint8_t command[4 + 255], frame[NCI_FRAME_MAX];
	unsigned used = 4;
	int length;
	uint8_t status;

	if (count == 0) return -1;
	command[0] = NCI_MT_CMD | NCI_GID_CORE;
	command[1] = 0x02;
	command[3] = (uint8_t)count;
	for (unsigned i = 0; i < count; i++) {
		if (params[i].length == 0 || used + 2 + params[i].length > sizeof(command)) return -1;
		command[used++] = params[i].id;
		command[used++] = params[i].length;
		memcpy(command + used, params[i].value, params[i].length);
		used += params[i].length;
	}
	command[2] = (uint8_t)(used - 3);
	if (send_command(fd, command, used) != 0) return -1;
	length = wait_response(fd, NCI_GID_CORE, 0x02, frame, sizeof(frame), 1000, NULL);
	if (length < 4) {
		fprintf(stderr, "vayu_nfc_ctl: CORE_SET_CONFIG_CMD (%s): no response\n", what);
		return -1;
	}
	status = response_status(frame, length);
	if (status != 0) {
		if (fatal) fprintf(stderr, "vayu_nfc_ctl: CORE_SET_CONFIG_CMD (%s): status %#x\n", what, status);
		else printf("rf: CORE_SET_CONFIG_CMD (%s): status %#x, not fatal\n", what, status);
		return -1;
	}
	printf("rf: %s accepted\n", what);
	return 0;
}

static int
listen_config_ext(int fd, const uint8_t *uid, unsigned uid_len, const uint8_t *atqa, unsigned atqa_len)
{
	uint8_t sel = LA_SEL_INFO_ISO_DEP, fwi = LI_FWI_EMV_MAX, rf_one = 0x01;
	const struct ctl_param selected[2] = {
		{ NCI_PARAM_LA_SEL_INFO, 1, &sel },
		{ NCI_PARAM_LI_FWI, 1, &fwi },
	};
	const struct ctl_param field[1] = { { NCI_PARAM_RF_FIELD_INFO, 1, &rf_one } };

	if (set_config_values(fd, selected, 2, "LA_SEL_INFO 0x20 and LI_FWI 0x07", true) != 0) {
		return -1;
	}
	if (atqa_len == 2) {
		const struct ctl_param p[1] = { { NCI_PARAM_LA_BIT_FRAME_SDD, 2, atqa } };
		(void)set_config_values(fd, p, 1, "LA_BIT_FRAME_SDD", false);
	}
	if (uid_len == 4 || uid_len == 7 || uid_len == 10) {
		const struct ctl_param p[1] = { { NCI_PARAM_LA_NFCID1, (uint8_t)uid_len, uid } };
		(void)set_config_values(fd, p, 1, "LA_NFCID1", false);
	}
	(void)set_config_values(fd, field, 1, "RF_FIELD_INFO 0x01", false);
	return 0;
}

/*
 * NCI 1.0 §6.3.2 RF_SET_LISTEN_MODE_ROUTING_CMD (21 01):
 *   21 01 <2+used> <More=0x00> <NumEntries> <TLV...>
 * Protocol TLV (Type 0x01): [0x01, 0x03, Route=0x00(DH), PowerState=0x01(On), Protocol=0x04(ISO-DEP)]
 * AID TLV      (Type 0x02): [0x02, 2+aidLen, Route=0x00(DH), PowerState=0x01(On), AID...]
 */
static int
listen_routing(int fd, unsigned profile, const uint8_t *custom_aid, unsigned custom_len)
{
	static const uint8_t ppse[] = {
		0x32, 0x50, 0x41, 0x59, 0x2e, 0x53, 0x59, 0x53, 0x2e, 0x44, 0x44, 0x46, 0x30, 0x31
	};
	static const uint8_t ndef[] = { 0xd2, 0x76, 0x00, 0x00, 0x85, 0x01, 0x01 };
	static const uint8_t proto_tlv[] = { 0x01, 0x03, 0x00, 0x01, NCI_PROTO_ISO_DEP };
	uint8_t cmd[NCI_FRAME_MAX], frame[NCI_FRAME_MAX];
	uint8_t *p = cmd + 5;
	unsigned used = 0, count = 0;
	int length;

	cmd[0] = NCI_MT_CMD | NCI_GID_RF;
	cmd[1] = 0x01;
	cmd[3] = 0x00;                          /* More = 0 (last/only message) */

	/* Protocol-based: ISO-DEP (0x04) -> Device Host (0x00) */
	memcpy(p + used, proto_tlv, sizeof(proto_tlv));
	used += sizeof(proto_tlv);
	count++;

	/* AID-based: NDEF Type-4 */
	p[used++] = 0x02;
	p[used++] = (uint8_t)(2 + sizeof(ndef));
	p[used++] = 0x00;                       /* Route: DH */
	p[used++] = 0x01;                       /* Power: Switched On */
	memcpy(p + used, ndef, sizeof(ndef));
	used += sizeof(ndef);
	count++;

	/* AID-based: PPSE (profiles >= 2) */
	if (profile == 0 || profile >= 2) {
		p[used++] = 0x02;
		p[used++] = (uint8_t)(2 + sizeof(ppse));
		p[used++] = 0x00;
		p[used++] = 0x01;
		memcpy(p + used, ppse, sizeof(ppse));
		used += sizeof(ppse);
		count++;
	}
	/* Profile 4: Open EMV Contactless Book 2 Lab AID F056415955504159 (VAYUPAY) */
	if (profile == 4 && used + 12 <= 250) {
		static const uint8_t vayu_emv[] = { 0xf0, 0x56, 0x41, 0x59, 0x55, 0x50, 0x41, 0x59 };
		p[used++] = 0x02;
		p[used++] = (uint8_t)(2 + sizeof(vayu_emv));
		p[used++] = 0x00;
		p[used++] = 0x01;
		memcpy(p + used, vayu_emv, sizeof(vayu_emv));
		used += sizeof(vayu_emv);
		count++;
	}
	/* Optional custom AID */
	if (custom_aid != NULL && custom_len >= 5 && custom_len <= 16 && used + 4 + custom_len <= 250) {
		p[used++] = 0x02;
		p[used++] = (uint8_t)(2 + custom_len);
		p[used++] = 0x00;
		p[used++] = 0x01;
		memcpy(p + used, custom_aid, custom_len);
		used += custom_len;
		count++;
	}
	cmd[2] = (uint8_t)(2 + used);           /* payload = More + NumEntries + entries */
	cmd[4] = (uint8_t)count;
	if (send_command(fd, cmd, 5 + used) != 0) return -1;
	length = wait_response(fd, NCI_GID_RF, 0x01, frame, sizeof(frame), 1000, NULL);
	if (length < 4 || response_status(frame, length) != 0) {
		fprintf(stderr, "vayu_nfc_ctl: RF_SET_LISTEN_MODE_ROUTING (21 01) failed (len=%d status=%#x)\n",
		    length, length >= 4 ? response_status(frame, length) : 0xff);
		return -1;
	}
	printf("rf: listen routing (21 01): ISO-DEP + %u AID(s) -> DH (profile %u)\n", count - 1, profile);
	return 0;
}

static void
listen_routing_clear(int fd)
{
	/* PN553 fw 1.22 rejects a 0-entry 21 01 with 03 (STATUS_REJECTED); reset to 1 default DH ISO-DEP entry cleanly. */
	static const uint8_t cmd[] = { NCI_MT_CMD | NCI_GID_RF, 0x01, 0x07, 0x00, 0x01, 0x01, 0x03, 0x00, 0x01, NCI_PROTO_ISO_DEP };
	uint8_t frame[NCI_FRAME_MAX];
	if (send_command(fd, cmd, sizeof(cmd)) == 0) {
		(void)wait_response(fd, NCI_GID_RF, 0x01, frame, sizeof(frame), 500, NULL);
	}
}

/*
 * RF_DISCOVER_MAP_CMD: which interface each protocol of each mode gets. The poll side is what step 3 of
 * the driver maps for a reader (T1T, T2T and T3T in the Frame interface, ISO-DEP in ISO-DEP); the
 * listen side is the one entry the plan's §2.1 gives the card's side: ISO-DEP, mode listen, ISO-DEP.
 */
static int
discover_map(int fd, bool poll, bool listen)
{
	static const uint8_t poll_entries[][3] = {
		{ NCI_PROTO_T1T, NCI_MODE_POLL, NCI_IF_FRAME },
		{ NCI_PROTO_T2T, NCI_MODE_POLL, NCI_IF_FRAME },
		{ NCI_PROTO_T3T, NCI_MODE_POLL, NCI_IF_FRAME },
		{ NCI_PROTO_ISO_DEP, NCI_MODE_POLL, NCI_IF_ISO_DEP },
	};
	static const uint8_t listen_entries[][3] = {
		{ NCI_PROTO_ISO_DEP, NCI_MODE_LISTEN, NCI_IF_ISO_DEP },
	};
	uint8_t command[4 + 3 * 6], frame[NCI_FRAME_MAX];
	unsigned count = 0;
	int length;
	uint8_t status;

	command[0] = NCI_MT_CMD | NCI_GID_RF;
	command[1] = 0x00;
	if (poll) {
		for (unsigned i = 0; i < sizeof(poll_entries) / sizeof(poll_entries[0]); i++) {
			memcpy(command + 4 + 3 * count++, poll_entries[i], 3);
		}
	}
	if (listen) {
		memcpy(command + 4 + 3 * count++, listen_entries[0], 3);
	}
	if (count == 0 || count > 6) {
		return -1;
	}
	command[2] = (uint8_t)(1 + 3 * count);
	command[3] = (uint8_t)count;
	if (send_command(fd, command, 4 + 3 * count) != 0) {
		return -1;
	}
	length = wait_response(fd, NCI_GID_RF, 0x00, frame, sizeof(frame), 1000, NULL);
	if (length < 4) {
		fprintf(stderr, "vayu_nfc_ctl: RF_DISCOVER_MAP_CMD: no response within 1 s\n");
		return -1;
	}
	status = response_status(frame, length);
	if (status != 0) {
		fprintf(stderr, "vayu_nfc_ctl: RF_DISCOVER_MAP_CMD: status %#x (%u entries)\n", status, count);
		return -1;
	}
	printf("rf: %u mapping entr%s, poll %u, listen %u\n", count, count == 1 ? "y" : "ies", poll,
	    listen);
	return 0;
}

/* RF_DISCOVER_CMD: the technologies of the cycle, each with its frequency (NFC-A: 212/424 kbit). */
static int
discover_start(int fd, bool poll, bool listen)
{
	uint8_t command[4 + 2 * 4], frame[NCI_FRAME_MAX];
	unsigned count = 0;
	int length;
	uint8_t status;

	command[0] = NCI_MT_CMD | NCI_GID_RF;
	command[1] = 0x03;
	if (poll) {
		command[4 + 2 * count] = NCI_TECH_A_POLL;
		command[5 + 2 * count] = NCI_FREQUENCY_424;
		count++;
	}
	if (listen) {
		command[4 + 2 * count] = NCI_TECH_A_LISTEN;
		command[5 + 2 * count] = NCI_FREQUENCY_424;
		count++;
	}
	if (count == 0) {
		return -1;
	}
	command[2] = (uint8_t)(1 + 2 * count);
	command[3] = (uint8_t)count;
	if (send_command(fd, command, 4 + 2 * count) != 0) {
		return -1;
	}
	length = wait_response(fd, NCI_GID_RF, 0x03, frame, sizeof(frame), 1000, NULL);
	if (length < 4) {
		fprintf(stderr, "vayu_nfc_ctl: RF_DISCOVER_CMD: no response within 1 s\n");
		return -1;
	}
	status = response_status(frame, length);
	if (status != 0) {
		fprintf(stderr, "vayu_nfc_ctl: RF_DISCOVER_CMD: status %#x (%u technolog%s)\n", status, count,
		    count == 1 ? "y" : "ies");
		return -1;
	}
	printf("rf: discovery on, NFC-A poll %u and listen %u\n", poll, listen);
	return 0;
}

static int
deactivate(int fd, uint8_t type)
{
	uint8_t command[] = { NCI_MT_CMD | NCI_GID_RF, 0x06, 0x01, type };
	uint8_t frame[NCI_FRAME_MAX];
	int length;

	if (send_command(fd, command, sizeof(command)) != 0) {
		return -1;
	}
	length = wait_response(fd, NCI_GID_RF, 0x06, frame, sizeof(frame), 1000, NULL);
	if (length < 4 || response_status(frame, length) != 0) {
		return -1;
	}
	return 0;
}

/* One data packet on the static RF connection: [MT 000][PBF][conn] RFU len payload (NCI 1.0 §3.4.2). */
static int
data_send(int fd, uint8_t connection, bool more, const uint8_t *payload, unsigned length)
{
	uint8_t frame[3 + 255];

	if (length == 0 || length > sizeof(frame) - 3) {
		return -1;
	}
	frame[0] = (uint8_t)(NCI_MT_DATA | (more ? NCI_DATA_PBF : 0x00) | (connection & 0x0f));
	frame[1] = 0x00;
	frame[2] = (uint8_t)length;
	memcpy(frame + 3, payload, length);
	return send_command(fd, frame, 3 + (size_t)length);
}

/*
 * One whole RF answer from the chip: the segments with PBF = 1 until the one without it, joined. This
 * is what a terminal's C-APDU arrives as, and what an ISO-DEP tag's R-APDU comes back as.
 */
static int
data_receive(int fd, uint8_t *out, unsigned capacity, unsigned *length, uint8_t *credits,
    int timeout_ms)
{
	uint8_t frame[NCI_FRAME_MAX];
	uint64_t deadline = ms_now() + (uint64_t)timeout_ms;

	*length = 0;
	for (;;) {
		uint64_t now = ms_now();
		int got;

		if (now >= deadline) {
			return -1;
		}
		got = channel_read(fd, frame, sizeof(frame), (int)(deadline - now));
		if (got <= 0) {
			return -1;
		}
		if (trace_level >= 1) {
			dump("  <-", frame, (size_t)got);
		}
		if (got >= 6 && frame[0] == (NCI_MT_NTF | NCI_GID_CORE) && frame[1] == 0x06) {
			*credits = frame[5];
			continue;
		}
		if (got >= 5 && frame[0] == (NCI_MT_NTF | NCI_GID_RF) && frame[1] == 0x06) {
			printf("rf: the tag or the terminal left the field (type %#x, reason %#x)\n",
			    frame[3], frame[4]);
			return -2;
		}
		if ((frame[0] & 0xe0) != NCI_MT_DATA || got < 3 + (int)frame[2]) {
			continue;
		}
		if (*length + frame[2] > capacity) {
			fprintf(stderr, "vayu_nfc_ctl: an answer of %u bytes does not fit this buffer\n",
			    *length + frame[2]);
			return -1;
		}
		memcpy(out + *length, frame + 3, frame[2]);
		*length += frame[2];
		if ((frame[0] & NCI_DATA_PBF) == 0) {
			return 0;
		}
	}
}

/* An ISO-DEP tag, read: the command APDU out, the answer and its status word back. */
static int
apdu_exchange(int fd, struct activation *found, const uint8_t *command, unsigned command_length,
    uint8_t *response, unsigned *response_length)
{
	uint8_t credits = (uint8_t)found->credits;
	unsigned length = 0;
	int result;

	if (found->credits == 0) {
		/* Nothing granted in the activation: wait for the chip's 60 06 before the packet. */
		uint8_t frame[NCI_FRAME_MAX];
		uint64_t deadline = ms_now() + 1000;

		while (credits == 0 && ms_now() < deadline) {
			int got = channel_read(fd, frame, sizeof(frame), (int)(deadline - ms_now()));

			if (got >= 6 && frame[0] == (NCI_MT_NTF | NCI_GID_CORE) && frame[1] == 0x06) {
				credits = frame[5];
			}
		}
		if (credits == 0) {
			fprintf(stderr, "vayu_nfc_ctl: the chip reports no credit for connection 0\n");
			return -1;
		}
	}
	if (data_send(fd, 0x00, false, command, command_length) != 0) {
		return -1;
	}
	found->credits = credits - 1;
	result = data_receive(fd, response, NCI_FRAME_MAX, &length, &credits, 2000);
	found->credits = credits;
	if (result != 0) {
		fprintf(stderr, "vayu_nfc_ctl: no answer to the APDU within 2 s\n");
		return -1;
	}
	*response_length = length;
	return 0;
}

/*
 * --listen: the terminal's C-APDU arrives as a data packet, the kernel's card answers it, and its
 * R-APDU goes back to the terminal. The card's buffer is the kernel's (vayu_nfc_tag_hce=4); this
 * program carries the bytes and nothing else.
 */
static int
serve_terminal(int fd, const char *events_name, struct activation *found, const uint8_t *command,
    unsigned command_length)
{
	uint8_t answer[NCI_FRAME_MAX + 2], frame[3 + 255];
	unsigned answer_length = 0, sent = 0, chunk;
	uint16_t status = 0;
	char shown[4 * NCI_SHOW + 1];

	if (hce_apdu(events_name, command, command_length, answer, &answer_length, &status) != 0) {
		/* An unsupported command still gets a status word: 6D00 is what a card says then. */
		status = 0x6d00;
		answer_length = 0;
		printf("card: %u-byte command, no card answer, status %04x\n", command_length, status);
	} else {
		printf("card: %u-byte command -> %u-byte answer, status %04x\n", command_length, answer_length,
		    status);
		if (answer_length != 0) {
			printf("card: %s\n", bytes_to_hex(answer, answer_length, shown, sizeof(shown)));
		}
	}
	answer[answer_length++] = (uint8_t)(status >> 8);
	answer[answer_length++] = (uint8_t)(status);

	chunk = found->max_payload != 0 && found->max_payload < 255 ? found->max_payload : 255;
	if (chunk > sizeof(frame) - 3) {
		chunk = (unsigned)sizeof(frame) - 3;
	}
	while (sent < answer_length) {
		unsigned piece = answer_length - sent > chunk ? chunk : answer_length - sent;
		bool more = sent + piece < answer_length;
		uint8_t credits = (uint8_t)found->credits;

		if (found->credits == 0) {
			uint64_t deadline = ms_now() + 1000;

			while (credits == 0 && ms_now() < deadline) {
				int got = channel_read(fd, frame, sizeof(frame), (int)(deadline - ms_now()));

				if (got >= 6 && frame[0] == (NCI_MT_NTF | NCI_GID_CORE) && frame[1] == 0x06) {
					credits = frame[5];
				}
			}
		}
		if (credits == 0) {
			fprintf(stderr, "vayu_nfc_ctl: no credit to answer the terminal with\n");
			return -1;
		}
		found->credits = credits - 1;
		if (data_send(fd, 0x00, more, answer + sent, piece) != 0) {
			return -1;
		}
		sent += piece;
	}
	return 0;
}

/* The 61 05's own fields and, for ISO-DEP answers, the APDU the caller asked to send. */
static int
handle_activation(int fd, const char *events_name, const uint8_t *frame, int length,
    struct activation *found, const uint8_t *apdu, unsigned apdu_length, bool serve)
{
	const uint8_t *parameters;
	unsigned parameter_length;
	int result = 0;

	if (length < 10 || frame[2] < 7 || 10 + (unsigned)frame[9] > (unsigned)length) {
		fprintf(stderr, "vayu_nfc_ctl: RF_INTF_ACTIVATED_NTF of %d bytes: short\n", length);
		return 0;
	}
	memset(found, 0, sizeof(*found));
	found->valid = true;
	found->discovery_id = frame[3];
	found->interface = frame[4];
	found->protocol = frame[5];
	found->tech = frame[6];
	found->max_payload = frame[7];
	found->credits = frame[8];
	parameter_length = frame[9];
	parameters = frame + 10;

	printf("rf: activated: id %u, %s, protocol %s, %s, %u-byte payload, %u credit%s\n",
	    found->discovery_id, found->interface == NCI_IF_ISO_DEP ? "ISO-DEP interface" :
	    found->interface == NCI_IF_FRAME ? "Frame interface" : "interface ?",
	    protocol_name(found->protocol), tech_name(found->tech), found->max_payload, found->credits,
	    found->credits == 1 ? "" : "s");
	if (found->tech == NCI_TECH_A_POLL || found->tech == NCI_TECH_A_LISTEN) {
		decode_nfc_a(found, parameters, parameter_length);
		print_activation(found);
	} else {
		char shown[2 * NCI_SHOW + 1];

		printf("rf: parameters: %s\n", bytes_to_hex(parameters, parameter_length, shown, sizeof(shown)));
	}

	if (apdu != NULL && apdu_length != 0 && found->interface == NCI_IF_ISO_DEP) {
		uint8_t response[NCI_FRAME_MAX];
		unsigned response_length = 0;
		uint16_t status = 0;

		if (apdu_exchange(fd, found, apdu, apdu_length, response, &response_length) == 0) {
			char hex[2 * NCI_FRAME_MAX + 1];

			if (response_length >= 2) {
				status = (uint16_t)((response[response_length - 2] << 8) |
				    response[response_length - 1]);
				response_length -= 2;
			}
			printf("apdu: %u-byte answer, status %04x: %s\n", response_length, status,
			    bytes_to_hex(response, response_length, hex, sizeof(hex)));
			result = 1;
		}
	}
	if (serve && found->tech == NCI_TECH_A_LISTEN) {
		uint8_t command[2 + 255];
		unsigned command_length = 0;
		uint8_t credits = (uint8_t)found->credits;
		int got = data_receive(fd, command, sizeof(command), &command_length, &credits, 5000);

		found->credits = credits;
		if (got == 0 && command_length >= 4) {
			printf("card: the terminal sent %u bytes\n", command_length);
			result = serve_terminal(fd, events_name, found, command, command_length);
		} else if (got == 0) {
			printf("card: the terminal sent %u byte(s), not a command APDU\n", command_length);
		}
	}
	return result;
}

static void
usage(const char *name)
{
	printf("usage: %s [options]\n", name);
	printf("  -s SECS          the discovery cycle's length (default 5 s)\n");
	printf("  --poll-only      NFC-A poll only (a reader)\n");
	printf("  --listen-only    NFC-A listen only (the card's side)\n");
	printf("  --listen         NFC-A listen, and what the terminal sends goes to the kernel's\n");
	printf("                   card (vayu_nfc_tag_hce=4) and back\n");
	printf("  --apdu HEX       send this command APDU to the activated ISO-DEP tag\n");
	printf("  --channel NAME   the NCI control (default %s)\n", NCI_CTL_NAME);
	printf("  --events NAME    the event control (default %s)\n", NCI_EVENT_NAME);
	printf("  --hce-apdu [HEX] the kernel card's answer to this APDU (default SELECT AID %s)\n",
	    SELECT_NDEF_AID);
	printf("  --hce-text TEXT  the kernel card's NDEF: a Text record of TEXT\n");
	printf("  --hce-uri URI    ... or a URI record\n");
	printf("  --status         what the kernel's tag side carries\n");
	printf("  --probe-nfcee    read-only PN553 A0EC/A0ED + NFCEE_DISCOVER (22 00) hardware probe\n");
	printf("  --route-uicc     with --probe-nfcee: test runtime ISO-DEP route to NFCEE 0x02\n");
	printf("  -v               every frame, both directions (-vv: the events too)\n");
	printf("\nKernel boot-args, all default 0: vayu_nfc_nci_user=1 vayu_nfc_xnu_tlmm=1\n"
	    "vayu_nfc_listen=1 vayu_nfc_tag_hce=4\n");
}

int
main(int argc, char **argv)
{
	const char *nci_name = NCI_CTL_NAME;
	const char *events_name = NCI_EVENT_NAME;
	const char *apdu_text = NULL;
	const char *hce_apdu_text = NULL;
	const char *hce_text = NULL;
	const char *hce_uri = NULL;
	uint8_t apdu[2 + 255];
	uint8_t custom_aid[16];
	unsigned custom_aid_len = 0;
	unsigned apdu_length = 0;
	bool poll = true, listen = false;
	bool hce_only = false, status_only = false, serve = false, radio_asked = false, daemon_loop = false;
	bool probe_nfcee = false, route_uicc = false;
	uint8_t uid[10], atqa[2];
	unsigned uid_length = 0, atqa_length = 0, profile = 0;
	const char *wait_notify = NULL;
	unsigned secs = 5;
	int fd, result = 0;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
			secs = (unsigned)strtoul(argv[++i], NULL, 10);
			if (secs == 0 || secs > 3600) {
				fprintf(stderr, "vayu_nfc_ctl: -s takes 1..3600\n");
				return 2;
			}
		} else if (strcmp(argv[i], "--channel") == 0 && i + 1 < argc) {
			nci_name = argv[++i];
		} else if (strcmp(argv[i], "--events") == 0 && i + 1 < argc) {
			events_name = argv[++i];
		} else if (strcmp(argv[i], "--apdu") == 0 && i + 1 < argc) {
			apdu_text = argv[++i];
		} else if (strcmp(argv[i], "--poll-only") == 0) {
			poll = true;
			listen = false;
			radio_asked = true;
		} else if (strcmp(argv[i], "--listen-only") == 0) {
			poll = false;
			listen = true;
			radio_asked = true;
		} else if (strcmp(argv[i], "--listen") == 0) {
			poll = false;
			listen = true;
			serve = true;
			radio_asked = true;
		} else if (strcmp(argv[i], "--hce-apdu") == 0) {
			hce_only = true;
			if (i + 1 < argc && argv[i + 1][0] != '-') {
				hce_apdu_text = argv[++i];
			}
		} else if (strcmp(argv[i], "--hce-text") == 0 && i + 1 < argc) {
			hce_text = argv[++i];
		} else if (strcmp(argv[i], "--hce-uri") == 0 && i + 1 < argc) {
			hce_uri = argv[++i];
		} else if (strcmp(argv[i], "--uid") == 0 && i + 1 < argc) {
			uid_length = hex_to_bytes(argv[++i], uid, sizeof(uid));
			if (uid_length != 4 && uid_length != 7 && uid_length != 10) {
				fprintf(stderr, "vayu_nfc_ctl: --uid takes 4, 7 or 10 bytes\n");
				return 2;
			}
		} else if (strcmp(argv[i], "--atqa") == 0 && i + 1 < argc) {
			atqa_length = hex_to_bytes(argv[++i], atqa, sizeof(atqa));
		} else if (strcmp(argv[i], "--aid") == 0 && i + 1 < argc) {
			custom_aid_len = hex_to_bytes(argv[++i], custom_aid, sizeof(custom_aid));
		} else if (strcmp(argv[i], "--profile") == 0 && i + 1 < argc) {
			profile = (unsigned)strtoul(argv[++i], NULL, 0);
		} else if (strcmp(argv[i], "--wait-notify") == 0 && i + 1 < argc) {
			wait_notify = argv[++i];
		} else if (strcmp(argv[i], "--daemon") == 0) {
			daemon_loop = true;
		} else if (strcmp(argv[i], "--status") == 0) {
			status_only = true;
		} else if (strcmp(argv[i], "--probe-nfcee") == 0) {
			probe_nfcee = true;
			radio_asked = true;
		} else if (strcmp(argv[i], "--route-uicc") == 0) {
			route_uicc = true;
		} else if (strcmp(argv[i], "-v") == 0) {
			trace_level++;
		} else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
			usage(argv[0]);
			return 0;
		} else {
			fprintf(stderr, "vayu_nfc_ctl: %s is not an option (--help)\n", argv[i]);
			return 2;
		}
	}

	if (apdu_text != NULL) {
		apdu_length = hex_to_bytes(apdu_text, apdu, sizeof(apdu));
		if (apdu_length < 4 || apdu_length > 255) {
			fprintf(stderr, "vayu_nfc_ctl: --apdu needs a four- to 255-byte command APDU\n");
			return 2;
		}
	}

	/*
	 * The card's side alone: no radio, no chip, only the kernel's NDEF application behind its event
	 * channel. Without any of these options -- and unless --listen or --poll-only asked for the
	 * radio explicitly -- the run is the controller's.
	 */
	if (!hce_only && !status_only && hce_text == NULL && hce_uri == NULL) {
		radio_asked = true;
	}
	if (hce_text != NULL || hce_uri != NULL || status_only) {
		if (hce_text != NULL && hce_text[0] != 0) {
			char line[512];

			snprintf(line, sizeof(line), "ndef text %s", hce_text);
			if (event_command(events_name, line) != 0) {
				return 1;
			}
		}
		if (hce_uri != NULL && hce_uri[0] != 0) {
			char line[512];

			snprintf(line, sizeof(line), "ndef uri %s", hce_uri);
			if (event_command(events_name, line) != 0) {
				return 1;
			}
		}
		if (event_command(events_name, "status") != 0) {
			return 1;
		}
		if (!radio_asked) {
			return 0;
		}
	}
	if (hce_only) {
		uint8_t command[2 + 255], answer[NCI_FRAME_MAX];
		unsigned command_length, answer_length = 0;
		uint16_t status = 0;
		char hex[2 * NCI_FRAME_MAX + 1];

		if (hce_apdu_text != NULL) {
			command_length = hex_to_bytes(hce_apdu_text, command, sizeof(command));
			if (command_length < 4) {
				fprintf(stderr, "vayu_nfc_ctl: --hce-apdu needs a four-byte command APDU\n");
				return 2;
			}
		} else {
			command_length = hex_to_bytes(SELECT_NDEF_AID, command, sizeof(command));
		}
		if (hce_apdu(events_name, command, command_length, answer, &answer_length, &status) != 0) {
			return 1;
		}
		printf("card: %u-byte answer, status %04x: %s\n", answer_length, status,
		    bytes_to_hex(answer, answer_length, hex, sizeof(hex)));
		return 0;
	}

	if (profile != 0) {
		char pline[32];
		snprintf(pline, sizeof(pline), "card profile %u", profile);
		(void)event_command(events_name, pline);
	}
	int arm_token = NOTIFY_TOKEN_INVALID;
	uint64_t arm_last = 0;
	if (wait_notify != NULL) {
		notify_register_check(wait_notify, &arm_token);
		notify_get_state(arm_token, &arm_last);
	}
wait_again:
	if (wait_notify != NULL) {
		printf("arm: waiting for %s (seq=%llu)\n", wait_notify, (unsigned long long)arm_last);
		fflush(stdout);
		for (;;) {
			uint64_t now_seq = 0;
			notify_get_state(arm_token, &now_seq);
			if (now_seq != arm_last) {
				arm_last = now_seq;
				break;
			}
			usleep(50000);
		}
		printf("arm: %s fired (seq=%llu), opening PN553 Listen Mode for %u s\n",
		    wait_notify, (unsigned long long)arm_last, secs);
		fflush(stdout);
	}
	/* The chip: this program is its host from the connect on. */
	fd = control_open(nci_name, "nci");
	if (fd < 0) {
		if (daemon_loop) { sleep(1); goto wait_again; }
		return 1;
	}
	{
		uint8_t version = core_reset(fd);

		if (version == 0) {
			fprintf(stderr, "vayu_nfc_ctl: the chip reported no NCI version: CORE_INIT is not sent\n");
			close(fd);
			if (daemon_loop) { sleep(1); goto wait_again; }
			return 1;
		}
		if (core_init(fd, version) != 0) {
			close(fd);
			if (daemon_loop) { sleep(1); goto wait_again; }
			return 1;
		}
	}
	if (probe_nfcee) {
		int rc = run_probe_nfcee(fd, route_uicc);
		close(fd);
		return rc;
	}
	if (listen) {
		if (listen_config_ext(fd, uid, uid_length, atqa, atqa_length) != 0) {
			fprintf(stderr, "vayu_nfc_ctl: the card's parameters are not accepted: no terminal can "
			    "reach the ATS\n");
			close(fd);
			if (daemon_loop) { sleep(1); goto wait_again; }
			return 1;
		}
		(void)listen_routing(fd, profile, custom_aid, custom_aid_len);
	} else if (poll) {
		listen_routing_clear(fd);
	}
	if (discover_map(fd, poll, listen) != 0 || discover_start(fd, poll, listen) != 0) {
		if (listen) listen_routing_clear(fd);
		close(fd);
		if (daemon_loop) { sleep(1); goto wait_again; }
		return 1;
	}

	printf("rf: %u s of %s%s\n", secs, poll ? "NFC-A poll" : "", listen ?
	    (poll ? " and NFC-A listen" : "NFC-A listen") : "");
	{
		struct activation found;
		uint8_t frame[NCI_FRAME_MAX];
		uint64_t deadline = ms_now() + (uint64_t)secs * 1000;

		memset(&found, 0, sizeof(found));
		while (ms_now() < deadline) {
			int got = channel_read(fd, frame, sizeof(frame), (int)(deadline - ms_now()));

			if (got == 0) {
				continue;
			}
			if (got < 0) {
				fprintf(stderr, "vayu_nfc_ctl: the NCI channel is gone\n");
				result = 1;
				break;
			}
			if (got < 3) {
				continue;
			}
			if (trace_level >= 1) {
				dump("  <-", frame, (size_t)got);
			}
			if (frame[0] == (NCI_MT_NTF | NCI_GID_RF) && frame[1] == 0x05) {
				if (handle_activation(fd, events_name, frame, got, &found, apdu, apdu_length,
				    serve) < 0) {
					result = 1;
					break;
				}
			} else if (frame[0] == (NCI_MT_NTF | NCI_GID_RF) && frame[1] == 0x06) {
				printf("rf: deactivated (type %#x, reason %#x)\n", got >= 5 ? frame[3] : 0,
				    got >= 5 ? frame[4] : 0);
				memset(&found, 0, sizeof(found));
			} else if (frame[0] == (NCI_MT_NTF | NCI_GID_RF) && frame[1] == 0x03) {
				unsigned count = got >= 4 ? frame[3] : 0;

				printf("rf: %u more target%s in the field (RF_DISCOVER_NTF)\n", count,
				    count == 1 ? "" : "s");
			} else if (frame[0] == (NCI_MT_NTF | NCI_GID_RF) && frame[1] == 0x07) {
				printf("rf: field info: the terminal's field %s\n",
				    got >= 4 && frame[3] != 0 ? "is on" : "is gone");
			} else if (frame[0] == (NCI_MT_NTF | NCI_GID_CORE) && frame[1] == 0x06) {
				if (got >= 6 && found.valid) {
					found.credits = frame[5];
				}
			} else if (frame[0] == (NCI_MT_NTF | NCI_GID_CORE) && (frame[1] == 0x07 || frame[1] == 0x08)) {
				fprintf(stderr, "vayu_nfc_ctl: %s: status %#x\n",
				    notification_name(frame[1], frame[2]), got >= 4 ? frame[3] : 0xff);
			} else if ((frame[0] & 0xe0) == NCI_MT_DATA) {
				unsigned payload = got >= 3 ? frame[2] : 0;

				if (serve && found.valid && found.tech == NCI_TECH_A_LISTEN && payload >= 4 &&
				    3 + (int)payload <= got) {
					printf("card: the terminal sent %u bytes\n", payload);
					if (serve_terminal(fd, events_name, &found, frame + 3, payload) < 0) {
						result = 1;
						break;
					}
				} else {
					printf("rf: %u-byte data packet with no command out\n", payload);
				}
			}
		}
	}

	(void)deactivate(fd, NCI_DEACTIVATE_IDLE);
	if (listen) listen_routing_clear(fd);
	close(fd);
	if (daemon_loop && wait_notify != NULL) {
		printf("arm: Listen Mode window finished, chip returned to idle\n");
		fflush(stdout);
		goto wait_again;
	}
	return result;
}
