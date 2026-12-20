/*
 * vayu_bt_probe: the HCI questions a pairing and a stream begin with, asked with bluetoothd out of the
 * way -- and nothing else.
 *
 * The kernel side of this port (bsd/dev/vayu_bt.c) brings the WCN3990 up, downloads its firmware, hands
 * the H4 stream to bluetoothd through /dev/cu.bluetooth (and /dev/uart.bluetooth, one dev_t) and through
 * the kernel control "com.vayu.bt.uart", and traces what goes past. Two runs in the field stopped where
 * the trace cannot help: a secure simple pairing that never saw 0x042c/0x042d leave the host, and an
 * A2DP stream whose bitrate has to fit the wire. Neither can be settled from bluetoothd's own log,
 * because bluetoothd is what is being tested.
 *
 * So this program speaks H4 to the controller by itself and prints what the controller says:
 *
 *   Read_Local_Version_Information, Read_BD_ADDR, Read_Local_Supported_Features,
 *   Read_Local_Supported_Commands and Read_Buffer_Size -- the identity a pairing and an A2DP stream are
 *   negotiated against (HCI 4.1, Vol 4, Part E, 7.4.1-7.4.5), with the LMP bit that says the controller
 *   supports secure simple pairing (7.4.3, octet 6, bit 3) and the one that says it is an LE controller
 *   (octet 6, bit 6);
 *
 *   a BR/EDR inquiry -- Write_Scan_Enable with inquiry and page scan, Inquiry (GIAC, 3 x 1.28 s) and
 *   Inquiry_Cancel, three seconds in all, counting the Inquiry Result events (7.1.1-7.1.3, 7.7.1-7.7.2) --
 *   the address of every answer is printed with its maker's three octets only, as the kernel prints a
 *   neighbour;
 *
 *   an LE scan -- LE_Set_Scan_Parameters and LE_Set_Scan_Enable for three seconds, counting the LE
 *   Advertising Reports (7.8.10, 7.8.11, 7.7.65.2), and saying the status the controller really answered:
 *   a run in the field saw Command Disallowed there until a random address was set, which is what
 *   vayu_bt_leinit does in the kernel and what the answer of the scan says happened;
 *
 *   the wire's rate, measured rather than assumed: 64 Read_BD_ADDR commands in one write, then the time
 *   until their 64 Command Completes have arrived, which is 960 bytes of H4 either way -- about 83 ms at
 *   115200 and about 3 ms at 3 Mbit/s (vayu_bt_baud=3000000). The kernel's own line "vayu-bt: baud:
 *   after 0xfc48 at 3000000 baud: the controller answers" is the authority; this is what a run without
 *   the loader's log still has.
 *
 * It writes no flash, no PMIC and no GPIO, and it changes nothing that outlives the run: the scan
 * enables it turns on are turned off again, and the controller is reset at the start, as any host does.
 * The one thing it refuses is a fight with bluetoothd: one H4 speaker at a time, because two would
 * interleave their commands and their parsers. The control answers EBUSY while bluetoothd holds it, and
 * the tty is refused while bluetoothd runs (checked through KERN_PROC_ALL).
 *
 *     vayu_bt_probe                 the control first, the tty as a fallback
 *     vayu_bt_probe -t              the tty (/dev/cu.bluetooth) only
 *     vayu_bt_probe -c NAME         another control name
 *     vayu_bt_probe -a              whole peer addresses in the inquiry's answers
 *     vayu_bt_probe -q              only the verdicts, for a script
 *
 * Built by userland/build.sh ("clang -o obj/vayu_bt_probe src/vayu_bt_probe.c"); run by hand or from
 * rc.jobs while bluetoothd is stopped.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/kern_control.h>
#include <sys/sys_domain.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define PROBE_CONTROL           "com.vayu.bt.uart"
#define PROBE_TTY               "/dev/cu.bluetooth"
#define PROBE_SCAN_SECONDS      3
#define PROBE_INQUIRY_LENGTH    3               /* N x 1.28 s, HCI 7.1.1 */
#define PROBE_BAUD_COMMANDS     64              /* Read_BD_ADDR x 64: 960 bytes of H4 either way */
#define PROBE_COMMAND_TIMEOUT   2000            /* ms, one command's answer */
#define PROBE_EVENT_BYTES       260             /* the longest event this reads (0x3e with a report) */

#define HCI_CMD                 0x01
#define HCI_ACL                 0x02
#define HCI_SCO                 0x03
#define HCI_EVT                 0x04

#define HCI_EVT_DISCONN_COMPLETE 0x05
#define HCI_EVT_INQUIRY_COMPLETE 0x01
#define HCI_EVT_INQUIRY_RESULT   0x02
#define HCI_EVT_CONN_COMPLETE    0x03
#define HCI_EVT_CMD_COMPLETE     0x0e
#define HCI_EVT_CMD_STATUS       0x0f
#define HCI_EVT_LE_META          0x3e

#define HCI_CMD_INQUIRY          0x0401
#define HCI_CMD_INQUIRY_CANCEL   0x0402
#define HCI_CMD_RESET            0x0c03
#define HCI_CMD_WRITE_SCAN_EN    0x0c1a
#define HCI_CMD_READ_BUFFER_SIZE 0x1005
#define HCI_CMD_READ_BD_ADDR     0x1009
#define HCI_CMD_READ_LOCAL_VER   0x1001
#define HCI_CMD_READ_LOCAL_CMD   0x1002
#define HCI_CMD_READ_LOCAL_FEAT  0x1003
#define HCI_CMD_LE_SET_SCAN_PAR 0x200b
#define HCI_CMD_LE_SET_SCAN_EN   0x200c

#define LE_META_ADV_REPORT       0x02
#define GIAC_LAP                 0x9e8b33u      /* the general inquiry access code, HCI 7.1.1 */
#define SCAN_ENABLE_INQUIRY      0x03           /* inquiry scan and page scan, HCI 7.3.18 */

struct probe {
	int fd;
	bool quiet;
	bool whole_addresses;           /* -a: print every octet of a peer's address */
	unsigned char buf[PROBE_EVENT_BYTES];
	size_t got;
};

static void
probe_hex(char *out, size_t size, const unsigned char *bytes, size_t count)
{
	size_t used = 0;

	out[0] = '\0';
	for (size_t i = 0; i < count && used + 4 < size; i++) {
		used += (size_t)snprintf(out + used, size - used, "%s%02x", i != 0 ? " " : "",
		    (unsigned)bytes[i]);
	}
}

/* A BD address in the order the box prints it (HCI carries the least significant octet first). */
static void
probe_address(char *out, size_t size, const unsigned char *a, bool whole)
{
	if (whole) {
		snprintf(out, size, "%02X:%02X:%02X:%02X:%02X:%02X", a[5], a[4], a[3], a[2], a[1], a[0]);
	} else {
		snprintf(out, size, "%02X:%02X:%02X:..", a[5], a[4], a[3]);
	}
}

static uint64_t
probe_now_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
		return 0;
	}
	return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

/*
 * One HCI command packet: type, opcode (little endian), the parameter length, the parameters
 * (HCI 4.1, Vol 4, Part E, 5.4.1). Everything this program sends fits a single write.
 */
static int
probe_command(struct probe *p, uint16_t opcode, const unsigned char *params, size_t count)
{
	unsigned char packet[4 + 255];
	ssize_t written;

	if (count > sizeof(packet) - 4) {
		errno = EINVAL;
		return -1;
	}
	packet[0] = HCI_CMD;
	packet[1] = (unsigned char)(opcode & 0xff);
	packet[2] = (unsigned char)(opcode >> 8);
	packet[3] = (unsigned char)count;
	if (count != 0) {
		memcpy(packet + 4, params, count);
	}
	/* the tty is opened non-blocking, so a packet may go out in more than one write */
	for (size_t sent = 0; sent < 4 + count; ) {
		written = write(p->fd, packet + sent, (size_t)(4 + count) - sent);
		if (written < 0) {
			if (errno == EINTR || errno == EAGAIN) {
				continue;
			}
			return -1;
		}
		if (written == 0) {
			errno = EIO;
			return -1;
		}
		sent += (size_t)written;
	}
	return 0;
}

/*
 * Read one H4 packet from the controller. ACL and SCO packets are skipped (by their own length, so the
 * parser stays on a boundary), and an event of the code asked for is returned whole. A timeout of 0
 * looks once. Returns 1 with *got set, 0 on a timeout, -1 on an error.
 */
static int
probe_event(struct probe *p, uint8_t want, int timeout_ms, unsigned char *out, size_t out_size,
    size_t *out_len, uint64_t deadline_ms)
{
	for (;;) {
		uint64_t now = probe_now_ms();
		struct pollfd pfd;
		int ready, wait = timeout_ms;

		if (deadline_ms != 0) {
			uint64_t left;

			if (now >= deadline_ms) {
				return 0;
			}
			left = deadline_ms - now;
			wait = left < (uint64_t)timeout_ms ? (int)left : timeout_ms;
		}
		pfd.fd = p->fd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		ready = poll(&pfd, 1, wait < 0 ? 0 : wait);
		if (ready < 0) {
			if (errno == EINTR) {
				continue;
			}
			return -1;
		}
		if (ready == 0) {
			return 0;
		}
		{
			ssize_t n = read(p->fd, p->buf + p->got, sizeof(p->buf) - p->got);

			if (n < 0) {
				if (errno == EINTR || errno == EAGAIN) {
					continue;
				}
				return -1;
			}
			if (n == 0) {
				return -1;      /* the transport closed */
			}
			p->got += (size_t)n;
		}
		/* A whole packet in the buffer? The lengths live in each type's own header. */
		for (;;) {
			size_t need;

			if (p->got < 1) {
				break;
			}
			switch (p->buf[0]) {
			case HCI_EVT:
				if (p->got < 3) {
					goto incomplete;
				}
				need = 3u + p->buf[2];
				break;
			case HCI_ACL:
				if (p->got < 5) {
					goto incomplete;
				}
				need = 5u + (size_t)p->buf[3] + ((size_t)p->buf[4] << 8);
				break;
			case HCI_SCO:
				if (p->got < 4) {
					goto incomplete;
				}
				need = 4u + p->buf[3];
				break;
			case HCI_CMD:
				if (p->got < 4) {
					goto incomplete;
				}
				need = 4u + p->buf[3];
				break;
			default:
				/* not a packet type: shift one byte and try again */
				memmove(p->buf, p->buf + 1, p->got - 1);
				p->got--;
				continue;
			}
			if (p->got < need) {
				goto incomplete;
			}
			if (p->buf[0] == HCI_EVT && (want == 0 || p->buf[1] == want)) {
				size_t keep = need < out_size ? need : out_size;

				memcpy(out, p->buf, keep);
				*out_len = keep;
				memmove(p->buf, p->buf + need, p->got - need);
				p->got -= need;
				return 1;
			}
			memmove(p->buf, p->buf + need, p->got - need);
			p->got -= need;
		}
incomplete:
		timeout_ms = 50;
	}
}

/*
 * One command and its answer: a Command Complete (7.7.14) or a Command Status (7.7.15) for this opcode.
 * *status is the controller's status byte. Returns 0 when the controller answered, -1 otherwise.
 */
static int
probe_command_answer(struct probe *p, uint16_t opcode, const unsigned char *params, size_t count,
    unsigned char *answer, size_t answer_size, size_t *answer_len, unsigned *status)
{
	uint64_t deadline = probe_now_ms() + PROBE_COMMAND_TIMEOUT;

	if (probe_command(p, opcode, params, count) != 0) {
		return -1;
	}
	for (;;) {
		unsigned char event[PROBE_EVENT_BYTES];
		size_t length = 0;
		int got = probe_event(p, 0, 50, event, sizeof(event), &length, deadline);

		if (got < 0) {
			return -1;
		}
		if (got == 0) {
			return -1;
		}
		if (event[1] == HCI_EVT_CMD_COMPLETE && length >= 7 &&
		    (uint16_t)(event[4] | ((uint16_t)event[5] << 8)) == opcode) {
			*status = event[6];
			if (answer != NULL) {
				/* the status stays answer[0]: Read_Local_Version and its siblings read from +1 */
				size_t payload = length - 6;

				if (payload > answer_size) {
					payload = answer_size;
				}
				memcpy(answer, event + 6, payload);
				*answer_len = payload;
			}
			return 0;
		}
		if (event[1] == HCI_EVT_CMD_STATUS && length >= 7 &&
		    (uint16_t)(event[5] | ((uint16_t)event[6] << 8)) == opcode) {
			*status = event[3];
			if (answer != NULL) {
				*answer_len = 0;
			}
			return 0;
		}
	}
}

/* ---- who is on the transport: one H4 speaker at a time ----------------------------------------- */

/*
 * bluetoothd holds the control from the moment it starts (the kernel answers EBUSY to a second client)
 * and reads the tty whenever it is open. Returns 1 when bluetoothd runs, 0 when it does not, -1 when the
 * process table cannot be read (then the tty path is refused: two hosts on one stream is the one thing
 * this program must not do).
 */
static int
probe_bluetoothd_running(void)
{
	int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
	struct kinfo_proc *procs;
	size_t size = 0;
	int running = 0;

	if (sysctl(mib, 4, NULL, &size, NULL, 0) != 0 || size == 0) {
		return -1;
	}
	procs = calloc(1, size);
	if (procs == NULL) {
		return -1;
	}
	if (sysctl(mib, 4, procs, &size, NULL, 0) != 0) {
		free(procs);
		return -1;
	}
	for (size_t at = 0; at + sizeof(struct kinfo_proc) <= size; at += sizeof(struct kinfo_proc)) {
		const struct kinfo_proc *kp = (const struct kinfo_proc *)(void *)((const char *)procs + at);

		if (strcmp(kp->kp_proc.p_comm, "bluetoothd") == 0) {
			running = 1;
			break;
		}
	}
	free(procs);
	return running;
}

static int
probe_open_control(struct probe *p, const char *name)
{
	struct ctl_info info;
	struct sockaddr_ctl addr;
	int fd = socket(PF_SYSTEM, SOCK_STREAM, SYSPROTO_CONTROL);

	if (fd < 0) {
		return -1;
	}
	memset(&info, 0, sizeof(info));
	snprintf(info.ctl_name, sizeof(info.ctl_name), "%s", name);
	if (ioctl(fd, CTLIOCGINFO, &info) != 0) {
		int error = errno;

		close(fd);
		errno = error;
		return -1;
	}
	memset(&addr, 0, sizeof(addr));
	addr.sc_len = sizeof(addr);
	addr.sc_family = AF_SYSTEM;
	addr.ss_sysaddr = AF_SYS_CONTROL;
	addr.sc_id = info.ctl_id;
	addr.sc_unit = 0;
	if (connect(fd, (struct sockaddr *)(void *)&addr, sizeof(addr)) != 0) {
		int error = errno;

		close(fd);
		errno = error;
		return -1;
	}
	p->fd = fd;
	return 0;
}

static int
probe_open_tty(struct probe *p)
{
	int fd = open(PROBE_TTY, O_RDWR | O_NOCTTY | O_NONBLOCK);

	if (fd < 0) {
		return -1;
	}
	p->fd = fd;
	return 0;
}

/* ---- the controller's identity ------------------------------------------------------------------ */

static void
probe_identity(struct probe *p)
{
	unsigned char answer[96];
	size_t length = 0;
	unsigned status = 0;

	/*
	 * Every answer below starts with the controller's own status byte (HCI 7.7.14: status, then the
	 * command's return parameters), so byte 0 is the status and the values follow at +1.
	 */
	if (probe_command_answer(p, HCI_CMD_READ_LOCAL_VER, NULL, 0, answer, sizeof(answer), &length,
	    &status) == 0) {
		if (status == 0 && length >= 9) {
			/* status, HCI_Version, HCI_Revision, LMP_Version, Manufacturer_Name, LMP_Subversion */
			printf("local version: hci %u, revision %#06x, lmp %u, manufacturer %#06x, "
			    "subversion %#06x\n", (unsigned)answer[1],
			    (unsigned)(answer[2] | ((unsigned)answer[3] << 8)), (unsigned)answer[4],
			    (unsigned)(answer[5] | ((unsigned)answer[6] << 8)),
			    (unsigned)(answer[7] | ((unsigned)answer[8] << 8)));
		} else {
			printf("local version: status %#x, %u byte(s) of answer\n", status, (unsigned)length);
		}
	} else {
		printf("local version: no answer\n");
	}

	if (probe_command_answer(p, HCI_CMD_READ_BD_ADDR, NULL, 0, answer, sizeof(answer), &length,
	    &status) == 0 && status == 0 && length >= 7) {
		char text[32];

		probe_address(text, sizeof(text), answer + 1, true);
		printf("own address: %s\n", text);
	} else {
		printf("own address: no answer\n");
	}

	if (probe_command_answer(p, HCI_CMD_READ_LOCAL_FEAT, NULL, 0, answer, sizeof(answer), &length,
	    &status) == 0 && status == 0 && length >= 9) {
		char hex[3 * 8 + 1];

		probe_hex(hex, sizeof(hex), answer + 1, 8);
		printf("lmp features: %s\n", hex);
		printf("  secure simple pairing (octet 6, bit 3): %s\n",
		    (answer[7] & 0x08) ? "yes" : "no");
		printf("  le supported, controller (octet 6, bit 6): %s\n",
		    (answer[7] & 0x40) ? "yes" : "no");
	} else {
		printf("lmp features: no answer\n");
	}

	/*
	 * Supported_Commands is 64 octets of bits (7.4.4). The bitmap is printed as it came: turning a bit
	 * back into the opcode it stands for is a layout this program does not assert.
	 */
	if (probe_command_answer(p, HCI_CMD_READ_LOCAL_CMD, NULL, 0, answer, sizeof(answer), &length,
	    &status) == 0 && status == 0 && length >= 65) {
		char hex[3 * 64 + 1];

		probe_hex(hex, sizeof(hex), answer + 1, 64);
		printf("supported commands (64 octets): %s\n", hex);
	} else {
		printf("supported commands: no answer\n");
	}

	if (probe_command_answer(p, HCI_CMD_READ_BUFFER_SIZE, NULL, 0, answer, sizeof(answer), &length,
	    &status) == 0 && status == 0 && length >= 8) {
		printf("buffers: acl mtu %u, sco mtu %u, acl packets %u, sco packets %u\n",
		    (unsigned)(answer[1] | ((unsigned)answer[2] << 8)), (unsigned)answer[3],
		    (unsigned)(answer[4] | ((unsigned)answer[5] << 8)),
		    (unsigned)(answer[6] | ((unsigned)answer[7] << 8)));
	} else {
		printf("buffers: no answer\n");
	}
}

/* ---- a BR/EDR inquiry, three seconds ------------------------------------------------------------ */

static void
probe_inquiry(struct probe *p)
{
	unsigned char params[5];
	unsigned char event[PROBE_EVENT_BYTES];
	unsigned char scan_enable = SCAN_ENABLE_INQUIRY;
	unsigned char cancel = 0;
	unsigned status = 0;
	size_t length = 0;
	uint64_t deadline;
	unsigned results = 0, responses = 0, results_events = 0;
	int complete = 0;

	if (probe_command_answer(p, HCI_CMD_RESET, NULL, 0, NULL, 0, &length, &status) != 0 ||
	    status != 0) {
		printf("inquiry: the controller did not reset (status %#x): not started\n", status);
		return;
	}
	if (probe_command_answer(p, HCI_CMD_WRITE_SCAN_EN, &scan_enable, 1, NULL, 0, &length,
	    &status) != 0 || status != 0) {
		printf("inquiry: Write_Scan_Enable status %#x: the inquiry still runs, the phone is only "
		    "not discoverable\n", status);
	}
	params[0] = (unsigned char)(GIAC_LAP & 0xff);
	params[1] = (unsigned char)((GIAC_LAP >> 8) & 0xff);
	params[2] = (unsigned char)((GIAC_LAP >> 16) & 0xff);
	params[3] = PROBE_INQUIRY_LENGTH;
	params[4] = 0;                          /* no limit on the responses */
	deadline = probe_now_ms() + PROBE_COMMAND_TIMEOUT;
	if (probe_command_answer(p, HCI_CMD_INQUIRY, params, sizeof(params), NULL, 0, &length,
	    &status) != 0) {
		printf("inquiry: no Command Status\n");
		(void)probe_command_answer(p, HCI_CMD_WRITE_SCAN_EN, &cancel, 1, NULL, 0, &length,
		    &status);
		return;
	}
	if (status != 0) {
		printf("inquiry: refused, status %#x (HCI 7.7.15)\n", status);
		(void)probe_command_answer(p, HCI_CMD_WRITE_SCAN_EN, &cancel, 1, NULL, 0, &length,
		    &status);
		return;
	}
	deadline = probe_now_ms() + (uint64_t)PROBE_SCAN_SECONDS * 1000ull;
	while (probe_now_ms() < deadline) {
		int got = probe_event(p, 0, 100, event, sizeof(event), &length, deadline);

		if (got < 0) {
			break;
		}
		if (got == 0) {
			continue;
		}
		if (event[1] == HCI_EVT_INQUIRY_RESULT && length >= 3) {
			unsigned count = event[2];

			results_events++;
			responses += count;
			for (unsigned i = 0; i < count; i++) {
				size_t at = 3 + (size_t)i * 14;   /* addr 6, psrmode 1, ... (7.7.2) */

				if (at + 6 > length) {
					break;
				}
				results++;
				if (!p->quiet) {
					char text[32];

					probe_address(text, sizeof(text), event + at, p->whole_addresses);
					printf("inquiry: answer %u: %s\n", (unsigned)results, text);
				}
			}
		} else if (event[1] == HCI_EVT_INQUIRY_COMPLETE && length >= 4) {
			complete = 1;
			printf("inquiry: complete, status %#x (HCI 7.7.1)\n", (unsigned)event[3]);
			break;
		}
	}
	if (!complete) {
		(void)probe_command_answer(p, HCI_CMD_INQUIRY_CANCEL, NULL, 0, NULL, 0, &length, &status);
		printf("inquiry: cancelled after %u s, status %#x\n", (unsigned)PROBE_SCAN_SECONDS,
		    status);
	}
	printf("inquiry: %u device(s) from %u result event(s) in %u s\n", (unsigned)results,
	    (unsigned)results_events, (unsigned)PROBE_SCAN_SECONDS);
	(void)probe_command_answer(p, HCI_CMD_WRITE_SCAN_EN, &cancel, 1, NULL, 0, &length, &status);
}

/* ---- an LE scan, three seconds ------------------------------------------------------------------ */

static void
probe_le_scan(struct probe *p)
{
	unsigned char params[7];
	unsigned char enable[2];
	unsigned char event[PROBE_EVENT_BYTES];
	unsigned char off[2] = { 0x00, 0x00 };
	unsigned status = 0;
	size_t length = 0;
	uint64_t deadline;
	unsigned reports = 0, events = 0;

	params[0] = 0x01;                       /* active scanning */
	params[1] = 0x10;                       /* interval 0x0010 * 0.625 ms */
	params[2] = 0x00;
	params[3] = 0x10;                       /* window */
	params[4] = 0x00;
	params[5] = 0x00;                       /* public address */
	params[6] = 0x00;                       /* no filter */
	if (probe_command_answer(p, HCI_CMD_LE_SET_SCAN_PAR, params, sizeof(params), NULL, 0, &length,
	    &status) != 0 || status != 0) {
		printf("le scan: LE_Set_Scan_Parameters status %#x (HCI 7.8.10)\n", status);
		return;
	}
	enable[0] = 0x01;
	enable[1] = 0x00;
	if (probe_command_answer(p, HCI_CMD_LE_SET_SCAN_EN, enable, sizeof(enable), NULL, 0, &length,
	    &status) != 0 || status != 0) {
		printf("le scan: LE_Set_Scan_Enable status %#x (HCI 7.8.11): no advertising report will "
		    "come\n", status);
		return;
	}
	deadline = probe_now_ms() + (uint64_t)PROBE_SCAN_SECONDS * 1000ull;
	while (probe_now_ms() < deadline) {
		int got = probe_event(p, 0, 100, event, sizeof(event), &length, deadline);

		if (got < 0) {
			break;
		}
		if (got == 0) {
			continue;
		}
		if (event[1] == HCI_EVT_LE_META && length >= 4 && event[3] == LE_META_ADV_REPORT) {
			unsigned count = length >= 5 ? event[4] : 0;

			events++;
			reports += count;
			for (unsigned i = 0, at = 5; i < count; i++) {
				unsigned data_len;

				/* event type 1, address type 1, address 6, data length 1, data, rssi 1 (7.7.65.2) */
				if ((size_t)at + 9 > length) {
					break;
				}
				data_len = event[at + 8];
				if (!p->quiet) {
					char text[32];

					probe_address(text, sizeof(text), event + at + 2, p->whole_addresses);
					printf("le scan: report %u: %s (event type %#x, %u byte(s) of data, "
					    "rssi %d)\n", (unsigned)(reports - count + i + 1), text,
					    (unsigned)event[at], data_len,
					    (int)(int8_t)event[at + 9 + data_len]);
				}
				at += 9 + data_len + 1;
			}
		}
	}
	(void)probe_command_answer(p, HCI_CMD_LE_SET_SCAN_EN, off, sizeof(off), NULL, 0, &length,
	    &status);
	printf("le scan: %u advertising report(s) from %u meta event(s) in %u s\n", (unsigned)reports,
	    (unsigned)events, (unsigned)PROBE_SCAN_SECONDS);
}

/* ---- the wire's rate, measured ---------------------------------------------------------------- */

/*
 * 64 Read_BD_ADDR commands go out in one write and 64 Command Completes come back: 64 * (4 + 11) = 960
 * bytes of H4 either way. At 115200 that is ~83 ms of wire; at 3 Mbit/s ~3 ms. A command the controller
 * does not know would cost an extra event per command, so the one command that answers with the same
 * length every time is used.
 */
static void
probe_wire_rate(struct probe *p)
{
	unsigned char packet[4 * PROBE_BAUD_COMMANDS];
	unsigned char event[PROBE_EVENT_BYTES];
	uint32_t commands = 0, complete = 0;
	uint64_t start, elapsed, bytes, kbit;
	size_t length = 0;
	ssize_t written;

	for (uint32_t i = 0; i < PROBE_BAUD_COMMANDS; i++) {
		packet[4 * i] = HCI_CMD;
		packet[4 * i + 1] = (unsigned char)(HCI_CMD_READ_BD_ADDR & 0xff);
		packet[4 * i + 2] = (unsigned char)(HCI_CMD_READ_BD_ADDR >> 8);
		packet[4 * i + 3] = 0;
		commands++;
	}
	start = probe_now_ms();
	for (size_t sent = 0; sent < sizeof(packet); ) {
		written = write(p->fd, packet + sent, sizeof(packet) - sent);
		if (written < 0) {
			if (errno == EINTR || errno == EAGAIN) {
				continue;
			}
			printf("wire rate: the write stopped at %u of %u bytes: %s\n", (unsigned)sent,
			    (unsigned)sizeof(packet), strerror(errno));
			return;
		}
		if (written == 0) {
			printf("wire rate: the write stopped at %u of %u bytes\n", (unsigned)sent,
			    (unsigned)sizeof(packet));
			return;
		}
		sent += (size_t)written;
	}
	{
		uint64_t deadline = start + 3000;

		while (probe_now_ms() < deadline && complete < commands) {
			int got = probe_event(p, 0, 50, event, sizeof(event), &length, deadline);

			if (got < 0) {
				break;
			}
			if (got == 0) {
				continue;
			}
			if (event[1] == HCI_EVT_CMD_COMPLETE && length >= 7 &&
			    (uint16_t)(event[4] | ((uint16_t)event[5] << 8)) == HCI_CMD_READ_BD_ADDR) {
				complete++;
			}
		}
	}
	elapsed = probe_now_ms() - start;
	if (elapsed == 0) {
		elapsed = 1;
	}
	bytes = commands * 15ull;               /* command 4, answer 11 */
	kbit = bytes * 8 / elapsed;
	printf("wire rate: %u command(s) and %u answer(s), %llu byte(s) in %llu ms: %llu kbit/s of "
	    "payload, %s\n", (unsigned)commands, (unsigned)complete, (unsigned long long)bytes,
	    (unsigned long long)elapsed, (unsigned long long)kbit,
	    complete < commands ? "not every answer came back (a wire or controller stall)" :
	    kbit >= 120000 ? "3 Mbit/s (vayu_bt_baud=3000000)" :
	    kbit >= 80000 ? "115200 baud" : "slower than 115200: check the RCG and the divider");
}

int
main(int argc, char **argv)
{
	struct probe p;
	const char *control = PROBE_CONTROL;
	bool tty_only = false;
	bool opened = false;
	int ch, running;

	memset(&p, 0, sizeof(p));
	p.fd = -1;
	while ((ch = getopt(argc, argv, "ac:qt")) != -1) {
		switch (ch) {
		case 'a':
			p.whole_addresses = true;
			break;
		case 'c':
			control = optarg;
			break;
		case 'q':
			p.quiet = true;
			break;
		case 't':
			tty_only = true;
			break;
		default:
			fprintf(stderr, "usage: %s [-a] [-q] [-t] [-c control]\n", getprogname());
			return 2;
		}
	}

	running = probe_bluetoothd_running();
	if (running == 1) {
		fprintf(stderr, "%s: bluetoothd is running and holds the H4 transport: stop it first "
		    "(launchctl stop com.apple.bluetoothd, or boot without it), then run this again\n",
		    getprogname());
		return 1;
	}
	if (running < 0 && !p.quiet) {
		fprintf(stderr, "%s: the process table cannot be read (KERN_PROC_ALL): bluetoothd's "
		    "state is unknown, the control is still tried and the tty is not\n", getprogname());
	}
	if (!tty_only) {
		if (probe_open_control(&p, control) == 0) {
			opened = true;
			printf("transport: the kernel control \"%s\"\n", control);
		} else if (errno == EBUSY) {
			fprintf(stderr, "%s: \"%s\" is held by another client (EBUSY): bluetoothd is "
			    "inside it, stop it and run this again\n", getprogname(), control);
			return 1;
		} else if (!p.quiet) {
			printf("transport: the kernel control \"%s\" is not there (%s)\n", control,
			    strerror(errno));
		}
	}
	if (!opened) {
		if (probe_open_tty(&p) != 0) {
			fprintf(stderr, "%s: %s: %s\n", getprogname(), PROBE_TTY, strerror(errno));
			return 1;
		}
		printf("transport: the tty %s\n", PROBE_TTY);
	}

	printf("vayu_bt_probe: the controller, asked directly\n");
	probe_identity(&p);
	probe_wire_rate(&p);
	probe_inquiry(&p);
	probe_le_scan(&p);
	close(p.fd);
	return 0;
}
