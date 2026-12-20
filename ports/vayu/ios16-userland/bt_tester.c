/*
 * bt_tester: the two HCI exchanges a Bluetooth headset needs and a kernel log cannot start -- a secure simple
 * pairing that ends in a link key, and a synchronous link's PCM -- driven from one program, with bluetoothd out of
 * the way.
 *
 * The port's own trace (bsd/dev/vayu_bt.c) stopped at the controller's User Confirmation Request (event 0x33):
 * bluetoothd never sent 0x042c, and thirty seconds later the controller finished with Simple Pairing Complete
 * status 0x05 (Authentication Failure). Neither half can be settled from bluetoothd's log, because bluetoothd is
 * what is being tested. So this program speaks H4 to the controller by itself (the kernel control
 * "com.vayu.bt.uart", the same one bluetoothd's H4:POSIX driver uses, or the tty /dev/cu.bluetooth):
 *
 *   bt_tester ssp                 Read_Simple_Pairing_Mode (0x0c55) and Write_Simple_Pairing_Mode (0x0c56) with
 *                                 the current value again: what the controller thinks of SSP right now. 0x0c55
 *                                 READS the mode and 0x0c56 WRITES it (HCI 4.1, Vol 4, Part E, 7.3.58 and 7.3.59:
 *                                 OGF 0x03 Host Control, OCF 0x0055 and 0x0056) -- the pair is often quoted the
 *                                 other way round.
 *
 *   bt_tester pair [ADDR]         the pairing itself: Reset, Write_Simple_Pairing_Mode(1), then the peer -- the
 *                                 one given, or the first answer of a three-second GIAC inquiry -- and
 *                                 Create_Connection (7.1.5). From there this program prints every pairing event it
 *                                 sees and keeps the link key of 0x18 (the key itself is never printed). With
 *                                 --answer it is also the host's half: IO Capability Request 0x31 -> 0x042b,
 *                                 User Confirmation Request 0x33 -> 0x042c (or 0x042d with --reject), User Passkey
 *                                 Request 0x34 -> 0x042f, Link Key Request 0x17 -> 0x040b with the key it kept (or
 *                                 0x040c), PIN Code Request 0x16 -> 0x040e. Without --answer the kernel may be the
 *                                 one that answers (vayu_bt_ssp_fix=1): then this program only starts the pairing
 *                                 and prints what comes back -- one host's answer at a time, never two.
 *
 *   bt_tester sco ADDR [SECONDS]  a synchronous link (HCI 7.1.40 Setup_Synchronous_Connection): the address has
 *                                 to be paired, and the ACL link is opened first. The voice setting is linear PCM,
 *                                 16 bits, two's complement, CVSD on the air (bit fields per 7.1.40) -- 8 kHz
 *                                 PCM, which is what a call's narrowband link carries. The packets of the link are
 *                                 counted (type 0x03 either way) and printed once a second; the link is closed
 *                                 after SECONDS (default 10). This is the trigger the kernel's route needs:
 *                                 vayu_bt_a2dp=1 publishes the link (sys/vayu_bt_audio.h), vayu_audio.c silences the
 *                                 local amplifiers, and vayu_bt_sco=1 moves the DSP's playback to AFE 0x400e.
 *
 *   bt_tester mic ADDR [SECONDS] [--echo]
 *                                 the link's uplink, measured: the same synchronous link, and then
 *                                 /dev/hakios-mic read for as long as it lasts -- the ring vayu_audio.c fills from
 *                                 AFE 0x400f (SLIMbus 7, channel 161, the WCN's SCO TX) when vayu_bt_sco_mic=1.
 *                                 One line a second: the peak, the integer RMS, the dBFS and how many of the
 *                                 second's frames were exact zeros (a muted headset, or a route that is not
 *                                 there). The link's own HCI packets are counted both ways; --echo sends a copy of
 *                                 every SCO packet the controller delivers back to it, which is the loopback --
 *                                 what the headset's microphone carries goes out to it again.
 *
 * It writes no flash, no PMIC and no GPIO. A scan enable it turns on is turned off again, and a link it opens is
 * closed again, also when it gives up. It refuses to fight bluetoothd for the transport (one H4 speaker at a
 * time): the control answers EBUSY while bluetoothd holds it, and the tty is refused while bluetoothd runs
 * (checked through KERN_PROC_ALL).
 *
 *     bt_tester [-q] [-a] [-c control] [-t] ssp
 *     bt_tester [-q] [-a] [-c control] [-t] [--answer] [--reject] [--io N] [--timeout S] pair [ADDR]
 *     bt_tester [-q] [-a] [-c control] [-t] sco ADDR [SECONDS]
 *     bt_tester [-q] [-a] [-c control] [-t] [--echo] mic ADDR [SECONDS]
 *
 * -q prints only the verdicts, -a whole peer addresses (the default masks a peer's last three octets, as the
 * kernel prints a neighbour), -c another control name, -t the tty only.
 *
 * Built by userland/build.sh ("$DYN -o obj/bt_tester src/bt_tester.c"), installed in /redwood/bin, and run by
 * hand with bluetoothd stopped.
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

#define TESTER_CONTROL          "com.vayu.bt.uart"
#define TESTER_TTY              "/dev/cu.bluetooth"
#define TESTER_MIC              "/dev/hakios-mic"      /* the capture's ring (vayu_audio.c, vayu_mic=1) */
#define TESTER_COMMAND_TIMEOUT  2000            /* ms, one command's answer */
#define TESTER_PAGE_TIMEOUT     10000           /* ms, Create_Connection to Connection Complete */
#define TESTER_SSP_TIMEOUT      30              /* s, the pairing's whole dialogue */
#define TESTER_EVENT_BYTES      260             /* the longest event this reads */

#define HCI_CMD                 0x01
#define HCI_ACL                 0x02
#define HCI_SCO                 0x03
#define HCI_EVT                 0x04

#define HCI_EVT_INQUIRY_COMPLETE 0x01
#define HCI_EVT_INQUIRY_RESULT  0x02
#define HCI_EVT_CONN_COMPLETE   0x03
#define HCI_EVT_DISCONN_COMPLETE 0x05
#define HCI_EVT_AUTH_COMPLETE   0x06
#define HCI_EVT_CMD_COMPLETE    0x0e
#define HCI_EVT_CMD_STATUS      0x0f
#define HCI_EVT_PIN_CODE_REQ    0x16
#define HCI_EVT_LINK_KEY_REQ    0x17
#define HCI_EVT_LINK_KEY_NOTIFY 0x18
#define HCI_EVT_SYNC_CONN_COMPLETE 0x2c
#define HCI_EVT_IO_CAP_REQ      0x31
#define HCI_EVT_IO_CAP_RSP      0x32
#define HCI_EVT_USER_CONFIRM_REQ 0x33
#define HCI_EVT_USER_PASSKEY_REQ 0x34
#define HCI_EVT_SIMPLE_PAIR_COMPLETE 0x36

#define HCI_CMD_INQUIRY         0x0401
#define HCI_CMD_INQUIRY_CANCEL  0x0402
#define HCI_CMD_CREATE_CONN     0x0405
#define HCI_CMD_DISCONNECT      0x0406
#define HCI_CMD_LINK_KEY_REPLY  0x040b
#define HCI_CMD_LINK_KEY_NEG    0x040c
#define HCI_CMD_PIN_CODE_NEG    0x040e
#define HCI_CMD_SETUP_SYNC_CONN 0x0428
#define HCI_CMD_IO_CAP_REPLY    0x042b
#define HCI_CMD_USER_CONFIRM_REPLY 0x042c
#define HCI_CMD_USER_CONFIRM_NEG 0x042d
#define HCI_CMD_USER_PASSKEY_NEG 0x042f
#define HCI_CMD_RESET           0x0c03
#define HCI_CMD_WRITE_SCAN_EN   0x0c1a
#define HCI_CMD_READ_BD_ADDR    0x1009
#define HCI_CMD_WRITE_SSP_MODE  0x0c56
#define HCI_CMD_READ_SSP_MODE   0x0c55

#define GIAC_LAP                0x9e8b33u       /* the general inquiry access code, HCI 7.1.1 */
#define INQUIRY_LENGTH          3               /* x 1.28 s */
#define SCAN_ENABLE_INQUIRY     0x03            /* inquiry scan and page scan, HCI 7.3.18 */
#define PAGE_SCAN_R0            0x00            /* the page scan repetition modes, HCI 7.1.5 */
#define CONN_PACKET_TYPES       0xcc18u         /* DM1 DH1 DM3 DH5 */
#define INQUIRY_RESULT_BYTES    14              /* one Inquiry Result entry: 6 + 1 + 2 + 3 + 2, 7.7.2 */
#define INQUIRY_RESULT_BASE     4               /* type, code, length, Num_Responses (7.7.1) */
/*
 * The synchronous link's voice setting (HCI 7.1.40, Voice_Setting): Input_Coding [1:0] 0 = linear PCM,
 * Input_Data_Format [3:2] 1 = two's complement, Input_Sample_Size [5:4] 1 = 16 bits, Linear_PCM_Bit_Position
 * [7:6] 0, Air_Coding_Format [9:8] 0 = CVSD; the remaining bits describe the transparent mode only.
 */
#define VOICE_SETTING_CVSD_16   ((0u << 0) | (1u << 2) | (1u << 4))
#define RETRANSMISSION_BEST_EFFORT 0x01         /* HCI 7.1.40, Retransmission_Effort */
#define SYNC_PACKET_TYPES       0x000fu         /* HV1 0x0001, HV2 0x0002, HV3 0x0004, EV3 0x0008 (7.1.40) */

/* IO capabilities (Core 5.x Vol 3 Part C 5.2.2.4): what this program says about itself. */
#define IO_DISPLAY_YESNO        1
#define IO_NO_INPUT_NO_OUTPUT   3
#define AUTH_MITM_GENERAL       5               /* 5 = MITM protection required, dedicated bonding */

struct tester {
	int fd;
	bool quiet;
	bool whole_addresses;                   /* -a: a peer's whole address in the lines */
	bool answer;                            /* --answer: this program is the host's half of the pairing */
	bool reject;                            /* --reject: refuse the confirmation (a pairing seen to fail) */
	unsigned io_capability;
	unsigned char buf[TESTER_EVENT_BYTES];
	size_t got;
	unsigned char link_key[16];
	bool key_kept;
	unsigned sco_packets;                   /* type 0x03, either way, while the link is up */
	unsigned sco_bytes;
	bool sco_echo;                          /* --echo: every SCO packet is written back to the controller */
	unsigned sco_echoed;                    /* ... and how many of them were */
};

static uint64_t
tester_now_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
		return 0;
	}
	return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

/* A BD address in the order the box prints it (HCI carries the least significant octet first). */
static void
tester_address(char *out, size_t size, const unsigned char *a, bool whole)
{
	if (whole) {
		snprintf(out, size, "%02X:%02X:%02X:%02X:%02X:%02X", a[5], a[4], a[3], a[2], a[1], a[0]);
	} else {
		snprintf(out, size, "%02X:%02X:%02X:..", a[5], a[4], a[3]);
	}
}

/* "AA:BB:CC:DD:EE:FF", the way a run's notes write it, into HCI's own order. 0 on success. */
static int
tester_parse_address(const char *text, unsigned char *out)
{
	unsigned v[6];

	if (sscanf(text, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) {
		return -1;
	}
	for (unsigned i = 0; i < 6; i++) {
		if (v[i] > 0xffu) {
			return -1;
		}
		out[5 - i] = (unsigned char)v[i];
	}
	return 0;
}

/*
 * One HCI command packet: type, opcode (little endian), the parameter length, the parameters (HCI 4.1, Vol 4,
 * Part E, 5.4.1). Everything this program sends fits one write.
 */
static int
tester_command(struct tester *t, uint16_t opcode, const unsigned char *params, size_t count)
{
	unsigned char packet[4 + 255];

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
	for (size_t sent = 0; sent < 4 + count; ) {
		ssize_t written = write(t->fd, packet + sent, (size_t)(4 + count) - sent);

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
 * Read one H4 packet from the controller. ACL and SCO packets are skipped by their own length (the SCO ones are
 * counted: they are the link's data), so the parser stays on a boundary; an event of the code asked for is
 * returned whole (want 0: any event). A timeout of 0 looks once. 1 with *out_len set, 0 on a timeout, -1 on an
 * error.
 */
static int
tester_event(struct tester *t, uint8_t want, int timeout_ms, unsigned char *out, size_t out_size, size_t *out_len,
    uint64_t deadline_ms)
{
	for (;;) {
		uint64_t now = tester_now_ms();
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
		pfd.fd = t->fd;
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
			if (deadline_ms != 0) {
				continue;               /* (the deadline at the top of the loop is the real limit) */
			}
			return 0;
		}
		{
			ssize_t n = read(t->fd, t->buf + t->got, sizeof(t->buf) - t->got);

			if (n < 0) {
				if (errno == EINTR || errno == EAGAIN) {
					continue;
				}
				return -1;
			}
			if (n == 0) {
				return -1;              /* the transport closed */
			}
			t->got += (size_t)n;
		}
		for (;;) {
			size_t need;

			if (t->got < 1) {
				break;
			}
			switch (t->buf[0]) {
			case HCI_EVT:
				if (t->got < 3) {
					goto incomplete;
				}
				need = 3u + t->buf[2];
				break;
			case HCI_ACL:
				if (t->got < 5) {
					goto incomplete;
				}
				need = 5u + (size_t)t->buf[3] + ((size_t)t->buf[4] << 8);
				break;
			case HCI_SCO:
				if (t->got < 4) {
					goto incomplete;
				}
				need = 4u + t->buf[3];
				break;
			default:
				/* not a packet type: shift one byte and try again */
				memmove(t->buf, t->buf + 1, t->got - 1);
				t->got--;
				continue;
			}
			if (t->got < need) {
				goto incomplete;
			}
			if (t->buf[0] == HCI_SCO) {
				t->sco_packets++;
				t->sco_bytes += t->buf[3];
				if (t->sco_echo && need > 4) {
					/* (the loopback: the same frames back to the controller, in one write) */
					if (write(t->fd, t->buf, need) == (ssize_t)need) {
						t->sco_echoed++;
					}
				}
			}
			if (t->buf[0] == HCI_EVT && (want == 0 || t->buf[1] == want)) {
				size_t keep = need < out_size ? need : out_size;

				memcpy(out, t->buf, keep);
				*out_len = keep;
				memmove(t->buf, t->buf + need, t->got - need);
				t->got -= need;
				return 1;
			}
			memmove(t->buf, t->buf + need, t->got - need);
			t->got -= need;
		}
incomplete:
		timeout_ms = 50;
	}
}

/*
 * One command and its answer: a Command Complete (7.7.14) or a Command Status (7.7.15) for this opcode. *status is
 * the controller's status byte, and *answer_len what came back from it on (the status stays answer[0]).
 */
static int
tester_command_answer(struct tester *t, uint16_t opcode, const unsigned char *params, size_t count,
    unsigned char *answer, size_t answer_size, size_t *answer_len, unsigned *status)
{
	uint64_t deadline = tester_now_ms() + TESTER_COMMAND_TIMEOUT;

	if (tester_command(t, opcode, params, count) != 0) {
		return -1;
	}
	for (;;) {
		unsigned char event[TESTER_EVENT_BYTES];
		size_t length = 0;
		int got = tester_event(t, 0, 50, event, sizeof(event), &length, deadline);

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
		if (!t->quiet) {
			printf("  (while waiting for opcode %#06x: event %#04x, %u byte(s))\n", opcode,
			    (unsigned)event[1], (unsigned)length);
		}
	}
}

/* ---- who is on the transport: one H4 speaker at a time ----------------------------------------- */

static int
tester_bluetoothd_running(void)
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
tester_open_control(struct tester *t, const char *name)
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
	t->fd = fd;
	return 0;
}

static int
tester_open_tty(struct tester *t)
{
	int fd = open(TESTER_TTY, O_RDWR | O_NOCTTY | O_NONBLOCK);

	if (fd < 0) {
		return -1;
	}
	t->fd = fd;
	return 0;
}

/* ---- the secure simple pairing mode: 0x0c55 reads it, 0x0c56 writes it -------------------------- */

static void
tester_ssp_mode_report(struct tester *t)
{
	unsigned char answer[32];
	size_t length = 0;
	unsigned status = 0;
	unsigned char enable = 1;

	if (tester_command_answer(t, HCI_CMD_READ_SSP_MODE, NULL, 0, answer, sizeof(answer), &length, &status) == 0) {
		if (status == 0 && length >= 2) {
			printf("simple pairing mode: %u (%s), status %#x\n", (unsigned)answer[1],
			    answer[1] != 0 ? "on" : "off", status);
		} else {
			printf("simple pairing mode: status %#x, %u byte(s) of answer\n", status, (unsigned)length);
		}
	} else {
		printf("simple pairing mode: no answer to 0x0c55 (Read_Simple_Pairing_Mode)\n");
	}
	if (tester_command_answer(t, HCI_CMD_WRITE_SSP_MODE, &enable, 1, answer, sizeof(answer), &length, &status) ==
	    0) {
		printf("write simple pairing mode 1: status %#x%s\n", status, status == 0 ? "" : " (refused)");
	} else if (!t->quiet) {
		printf("write simple pairing mode 1: no answer to 0x0c56\n");
	}
}

/* ---- the peer: an inquiry, then a connection -------------------------------------------------- */

/*
 * A three-second GIAC inquiry (HCI 7.1.1-7.1.3), with both scans enabled for it and turned off again whatever
 * happens. The first answer's address goes into *peer unless one was given; *found is how many answered.
 */
static int
tester_inquiry(struct tester *t, unsigned char *peer, bool *peer_known, unsigned *found)
{
	unsigned char event[TESTER_EVENT_BYTES];
	unsigned char inquiry[5] = { (unsigned char)(GIAC_LAP & 0xff), (unsigned char)((GIAC_LAP >> 8) & 0xff),
		(unsigned char)((GIAC_LAP >> 16) & 0xff), INQUIRY_LENGTH, 0 };     /* Num_Responses 0: no limit */
	unsigned char scan = SCAN_ENABLE_INQUIRY;
	size_t length = 0;
	unsigned status = 0;
	uint64_t deadline;

	*found = 0;
	if (tester_command_answer(t, HCI_CMD_WRITE_SCAN_EN, &scan, 1, NULL, 0, &length, &status) != 0 ||
	    status != 0) {
		printf("scan enable: status %#x (the inquiry goes ahead without it)\n", status);
	}
	if (tester_command_answer(t, HCI_CMD_INQUIRY, inquiry, sizeof(inquiry), NULL, 0, &length, &status) != 0 ||
	    status != 0) {
		printf("inquiry: status %#x (Command Status)\n", status);
		scan = 0;
		(void)tester_command_answer(t, HCI_CMD_WRITE_SCAN_EN, &scan, 1, NULL, 0, &length, &status);
		return -1;
	}
	deadline = tester_now_ms() + (uint64_t)INQUIRY_LENGTH * 1280ull + 2000ull;
	for (;;) {
		int got = tester_event(t, 0, 200, event, sizeof(event), &length, deadline);

		if (got < 0) {
			printf("inquiry: the transport failed\n");
			break;
		}
		if (got == 0) {
			break;
		}
		if (event[1] == HCI_EVT_INQUIRY_COMPLETE) {
			break;
		}
		if (event[1] == HCI_EVT_INQUIRY_RESULT && length >= INQUIRY_RESULT_BASE + INQUIRY_RESULT_BYTES) {
			unsigned count = event[3];

			for (unsigned i = 0; i < count && INQUIRY_RESULT_BASE + (i + 1) * INQUIRY_RESULT_BYTES <= length;
			    i++) {
				const unsigned char *entry = event + INQUIRY_RESULT_BASE + i * INQUIRY_RESULT_BYTES;
				char text[32];

				tester_address(text, sizeof(text), entry, t->whole_addresses);
				printf("  answer %u: %s\n", ++(*found), text);
				if (!*peer_known) {
					memcpy(peer, entry, 6);
					*peer_known = true;
				}
			}
		}
	}
	(void)tester_command_answer(t, HCI_CMD_INQUIRY_CANCEL, NULL, 0, NULL, 0, &length, &status);
	scan = 0;
	(void)tester_command_answer(t, HCI_CMD_WRITE_SCAN_EN, &scan, 1, NULL, 0, &length, &status);
	printf("inquiry: %u answer(s)\n", *found);
	return *found != 0 ? 0 : -1;
}

/* Create_Connection (HCI 7.1.5), then its Connection Complete (7.7.3). 0 with *handle set. */
static int
tester_connect(struct tester *t, const unsigned char *peer, uint16_t *handle)
{
	unsigned char event[TESTER_EVENT_BYTES];
	unsigned char params[13];
	size_t length = 0;
	unsigned status = 0;
	uint64_t deadline;
	char text[32];

	memcpy(params, peer, 6);
	params[6] = CONN_PACKET_TYPES & 0xff;
	params[7] = (unsigned char)(CONN_PACKET_TYPES >> 8);
	params[8] = PAGE_SCAN_R0;
	params[9] = 0;                          /* Clock_Offset_Valid 0 */
	params[10] = 0;
	params[11] = 0;
	params[12] = 1;                         /* Allow_Role_Switch */
	if (tester_command_answer(t, HCI_CMD_CREATE_CONN, params, sizeof(params), NULL, 0, &length, &status) != 0) {
		printf("create connection: no answer to 0x0405\n");
		return -1;
	}
	if (status != 0) {
		printf("create connection: status %#x (Command Status)\n", status);
		return -1;
	}
	deadline = tester_now_ms() + TESTER_PAGE_TIMEOUT;
	for (;;) {
		int got = tester_event(t, HCI_EVT_CONN_COMPLETE, 200, event, sizeof(event), &length, deadline);

		if (got < 0) {
			printf("create connection: the transport failed\n");
			return -1;
		}
		if (got == 0) {
			printf("create connection: no Connection Complete in %u ms (the peer out of reach?)\n",
			    TESTER_PAGE_TIMEOUT);
			return -1;
		}
		if (length < 13) {
			continue;
		}
		*handle = (uint16_t)(event[4] | ((uint16_t)event[5] << 8)) & 0x0fffu;
		tester_address(text, sizeof(text), event + 6, t->whole_addresses);
		printf("connection complete: status %#x, handle %#x, peer %s, link type %u\n", (unsigned)event[3],
		    (unsigned)*handle, text, (unsigned)event[12]);
		return event[3] == 0 ? 0 : -1;
	}
}

/* ---- the pairing's own events: answered here with --answer, printed either way ----------------- */

/*
 * One pairing event from the controller (the event byte has already been read). With --answer this program sends
 * the host's half -- 0x042b, 0x042c/0x042d, 0x042f, 0x040b/0x040c, 0x040e -- and says what it sent; without it,
 * the kernel's own responder (vayu_bt_ssp_fix=1) is the host and only the event is printed. Two answers to one
 * event must never leave: the controller would take the first and fail the exchange.
 * Returns 1 when the pairing is over (Simple Pairing Complete seen), 0 to keep listening.
 */
static int
tester_pair_event(struct tester *t, const unsigned char *event, size_t length)
{
	char text[32];
	unsigned char reply[6 + 16];            /* the longest: the address and a link key (0x040b) */
	size_t reply_len = 0;
	unsigned status = 0;

	if (length < 3) {
		return 0;
	}
	switch (event[1]) {
	case HCI_EVT_IO_CAP_REQ:
		if (length < 9) {
			return 0;
		}
		tester_address(text, sizeof(text), event + 3, t->whole_addresses);
		printf("io capability request: peer %s%s\n", text, t->answer ? "" : " (the kernel answers)");
		if (!t->answer) {
			break;
		}
		memcpy(reply, event + 3, 6);
		reply[6] = (unsigned char)t->io_capability;
		reply[7] = 0;                   /* OOB data: none */
		reply[8] = AUTH_MITM_GENERAL;
		(void)tester_command_answer(t, HCI_CMD_IO_CAP_REPLY, reply, 9, NULL, 0, &reply_len, &status);
		printf("  0x042b: io capability %u, authentication %u: status %#x\n", t->io_capability,
		    AUTH_MITM_GENERAL, status);
		break;
	case HCI_EVT_USER_CONFIRM_REQ: {
		uint32_t value = 0;

		if (length < 13) {
			return 0;
		}
		tester_address(text, sizeof(text), event + 3, t->whole_addresses);
		value = (uint32_t)event[9] | ((uint32_t)event[10] << 8);
		value |= ((uint32_t)event[11] << 16) | ((uint32_t)event[12] << 24);
		printf("user confirmation request: peer %s, the code %06u%s\n", text, (unsigned)(value % 1000000u),
		    t->answer ? "" : " (the kernel answers)");
		if (!t->answer) {
			break;
		}
		memcpy(reply, event + 3, 6);
		(void)tester_command_answer(t, t->reject ? HCI_CMD_USER_CONFIRM_NEG : HCI_CMD_USER_CONFIRM_REPLY, reply,
		    6, NULL, 0, &reply_len, &status);
		printf("  %#06x: status %#x (%s)\n", t->reject ? HCI_CMD_USER_CONFIRM_NEG : HCI_CMD_USER_CONFIRM_REPLY,
		    status, t->reject ? "refused, as asked" : "the code confirmed");
		break;
	}
	case HCI_EVT_USER_PASSKEY_REQ:
		if (length < 9) {
			return 0;
		}
		tester_address(text, sizeof(text), event + 3, t->whole_addresses);
		printf("user passkey request: peer %s%s\n", text, t->answer ? "" : " (the kernel answers)");
		if (!t->answer) {
			break;
		}
		memcpy(reply, event + 3, 6);
		(void)tester_command_answer(t, HCI_CMD_USER_PASSKEY_NEG, reply, 6, NULL, 0, &reply_len, &status);
		printf("  0x042f: status %#x (no passkey to give)\n", status);
		break;
	case HCI_EVT_LINK_KEY_REQ:
		if (length < 9) {
			return 0;
		}
		tester_address(text, sizeof(text), event + 3, t->whole_addresses);
		printf("link key request: peer %s, %s%s\n", text, t->key_kept ? "a key is kept from this run" : "none kept",
		    t->answer ? "" : " (the kernel answers)");
		if (!t->answer) {
			break;
		}
		if (t->key_kept) {
			memcpy(reply, event + 3, 6);
			memcpy(reply + 6, t->link_key, sizeof(t->link_key));
			(void)tester_command_answer(t, HCI_CMD_LINK_KEY_REPLY, reply, 22, NULL, 0, &reply_len, &status);
			printf("  0x040b: the kept key, status %#x\n", status);
		} else {
			memcpy(reply, event + 3, 6);
			(void)tester_command_answer(t, HCI_CMD_LINK_KEY_NEG, reply, 6, NULL, 0, &reply_len, &status);
			printf("  0x040c: no key, pairing from scratch: status %#x\n", status);
		}
		break;
	case HCI_EVT_LINK_KEY_NOTIFY:
		if (length < 26) {
			return 0;
		}
		memcpy(t->link_key, event + 9, sizeof(t->link_key));
		t->key_kept = true;
		tester_address(text, sizeof(text), event + 3, t->whole_addresses);
		printf("link key notification: peer %s, type %u, 16 byte(s) kept (not printed)\n", text,
		    (unsigned)event[25]);
		break;
	case HCI_EVT_PIN_CODE_REQ:
		if (length < 9) {
			return 0;
		}
		tester_address(text, sizeof(text), event + 3, t->whole_addresses);
		printf("pin code request: peer %s%s\n", text, t->answer ? "" : " (the kernel answers)");
		if (!t->answer) {
			break;
		}
		memcpy(reply, event + 3, 6);
		(void)tester_command_answer(t, HCI_CMD_PIN_CODE_NEG, reply, 6, NULL, 0, &reply_len, &status);
		printf("  0x040e: no PIN for a legacy peer, status %#x\n", status);
		break;
	case HCI_EVT_SIMPLE_PAIR_COMPLETE:
		if (length < 10) {
			return 0;
		}
		tester_address(text, sizeof(text), event + 4, t->whole_addresses);
		printf("simple pairing complete: status %#x%s, peer %s\n", (unsigned)event[3],
		    event[3] == 0 ? " (paired)" : " (FAILED)", text);
		return 1;
	case HCI_EVT_AUTH_COMPLETE:
		printf("authentication complete: status %#x\n", (unsigned)event[3]);
		break;
	case HCI_EVT_IO_CAP_RSP:
		printf("io capability response: %u byte(s) seen\n", (unsigned)length);
		break;
	default:
		break;
	}
	return 0;
}

/* The dialogue: pairing events until Simple Pairing Complete or the timeout. 0 when the pair was made. */
static int
tester_pair_session(struct tester *t, unsigned timeout_s)
{
	unsigned char event[TESTER_EVENT_BYTES];
	size_t length = 0;
	uint64_t deadline = tester_now_ms() + (uint64_t)timeout_s * 1000ull;
	int paired = -1;

	for (;;) {
		int got = tester_event(t, 0, 200, event, sizeof(event), &length, deadline);

		if (got < 0) {
			printf("pairing: the transport failed\n");
			return -1;
		}
		if (got == 0) {
			printf("pairing: nothing arrived in %u s\n", timeout_s);
			return -1;
		}
		if (length < 3) {
			continue;
		}
		if (event[1] == HCI_EVT_DISCONN_COMPLETE && length >= 7) {
			printf("disconnection complete: handle %#x, reason %#x\n",
			    (unsigned)(event[4] | ((uint16_t)event[5] << 8)) & 0x0fffu, (unsigned)event[6]);
			if (paired < 0) {
				paired = 0;
			}
			break;
		}
		if (tester_pair_event(t, event, length) == 1) {
			paired = event[3] == 0 ? 1 : 0;
			break;
		}
	}
	return paired == 1 ? 0 : -1;
}

/* Reset (7.3.2) and the SSP mode, as every host starts. */
static int
tester_begin(struct tester *t)
{
	unsigned char answer[16];
	size_t length = 0;
	unsigned status = 0;

	if (tester_command_answer(t, HCI_CMD_RESET, NULL, 0, NULL, 0, &length, &status) != 0) {
		printf("reset: no answer to 0x0c03\n");
		return -1;
	}
	printf("reset: status %#x\n", status);
	if (tester_command_answer(t, HCI_CMD_READ_BD_ADDR, NULL, 0, answer, sizeof(answer), &length, &status) == 0 &&
	    status == 0 && length >= 7) {
		char text[32];

		tester_address(text, sizeof(text), answer + 1, true);
		printf("own address: %s\n", text);
	}
	tester_ssp_mode_report(t);
	return 0;
}

/* ---- the commands ---------------------------------------------------------------------------- */

static int
tester_cmd_ssp(struct tester *t)
{
	if (tester_begin(t) != 0) {
		return 1;
	}
	return 0;
}

static int
tester_cmd_pair(struct tester *t, const unsigned char *given, bool given_known, unsigned timeout_s)
{
	unsigned char peer[6];
	size_t length = 0;
	unsigned status = 0;
	uint16_t handle = 0;
	unsigned found = 0;
	int paired;

	memcpy(peer, given, 6);
	if (tester_begin(t) != 0) {
		return 1;
	}
	if (!given_known) {
		if (tester_inquiry(t, peer, &given_known, &found) != 0) {
			printf("pairing: no peer answered the inquiry\n");
			return 1;
		}
	} else {
		char text[32];

		tester_address(text, sizeof(text), peer, t->whole_addresses);
		printf("pairing with the given peer %s\n", text);
	}
	if (!t->answer) {
		printf("pairing: the kernel answers this exchange (vayu_bt_ssp_fix=1); --answer makes this program "
		    "the host\n");
	}
	if (tester_connect(t, peer, &handle) != 0) {
		return 1;
	}
	paired = tester_pair_session(t, timeout_s);
	if (handle != 0) {
		unsigned char params[3] = { (unsigned char)(handle & 0xff), (unsigned char)(handle >> 8), 0x13 };

		(void)tester_command_answer(t, HCI_CMD_DISCONNECT, params, sizeof(params), NULL, 0, &length, &status);
	}
	if (paired != 0) {
		printf("pairing: FAILED (no link key)\n");
		return 1;
	}
	printf("pairing: done%s\n", t->key_kept ? ", the link key is kept for this run" : "");
	return 0;
}

/*
 * A synchronous link's first half, shared by `sco` and `mic`: Reset, the ACL link (it is the pairing's own link,
 * already there or made now), Setup_Synchronous_Connection (7.1.40) with linear PCM, 16 bits, two's complement,
 * CVSD, and then the controller's 0x2c that names the link's handle. *acl and *sco are what the caller closes
 * again; 0 on success.
 */
static int
tester_sco_open(struct tester *t, const unsigned char *peer, uint16_t *acl, unsigned *sco)
{
	unsigned char params[17];
	unsigned char event[TESTER_EVENT_BYTES];
	size_t length = 0;
	unsigned status = 0;
	uint64_t began, deadline;
	int described = 0;

	*sco = 0;
	if (tester_begin(t) != 0) {
		return -1;
	}
	if (tester_connect(t, peer, acl) != 0) {
		printf("sco: the ACL link did not come up (a synchronous link needs one)\n");
		return -1;
	}
	memset(params, 0, sizeof(params));
	params[0] = (unsigned char)(*acl & 0xff);                      /* the ACL link, HCI 7.1.40 */
	params[1] = (unsigned char)(*acl >> 8);
	/* transmit and receive bandwidth 0xffff (best effort), max latency 0xffff */
	params[2] = 0xff; params[3] = 0xff;
	params[6] = 0xff; params[7] = 0xff;
	params[10] = 0xff; params[11] = 0xff;
	params[12] = (unsigned char)(VOICE_SETTING_CVSD_16 & 0xff);
	params[13] = (unsigned char)(VOICE_SETTING_CVSD_16 >> 8);
	params[14] = RETRANSMISSION_BEST_EFFORT;
	params[15] = (unsigned char)(SYNC_PACKET_TYPES & 0xff);
	params[16] = (unsigned char)(SYNC_PACKET_TYPES >> 8);
	if (tester_command_answer(t, HCI_CMD_SETUP_SYNC_CONN, params, sizeof(params), NULL, 0, &length, &status) != 0) {
		printf("sco: no answer to 0x0428\n");
		return -1;
	}
	printf("sco: setup synchronous connection: status %#x (voice setting %#06x)\n", status, VOICE_SETTING_CVSD_16);
	if (status != 0) {
		return -1;
	}
	/*
	 * The link's handle comes with 0x2c (Synchronous Connection Complete, 7.7.32). It is waited for on its own
	 * so that a command that needs nothing else of the link (`mic`) does not have to carry a loop of its own.
	 */
	began = tester_now_ms();
	deadline = began + 5000;
	while (tester_now_ms() < deadline) {
		int got = tester_event(t, 0, 200, event, sizeof(event), &length, deadline);

		if (got < 0) {
			printf("sco: the transport failed before the link was up\n");
			return -1;
		}
		if (got != 0 && length >= 3 && event[1] == HCI_EVT_SYNC_CONN_COMPLETE && described == 0) {
			described = 1;
			*sco = (unsigned)(event[4] | ((uint16_t)event[5] << 8)) & 0x0fff;
			printf("sco: synchronous connection complete: status %#x, handle %#x, link type %u%s\n",
			    (unsigned)event[3], *sco, length >= 13 ? (unsigned)event[12] : 0,
			    length >= 13 ? "" : " (short layout)");
		}
		if (got != 0 && length >= 3 && event[1] == HCI_EVT_DISCONN_COMPLETE) {
			printf("sco: the link was disconnected (reason %#x)\n", length >= 7 ? (unsigned)event[6] : 0);
			break;
		}
		if (got != 0) {
			(void)tester_pair_event(t, event, length);
		}
		if (*sco != 0) {
			break;
		}
	}
	return 0;
}

/* ... and its other half: both links closed, the synchronous one first (0x13 = user ended, HCI 7.1.6). */
static void
tester_sco_close(struct tester *t, uint16_t acl, unsigned sco)
{
	unsigned char stop[3];
	size_t length = 0;
	unsigned status = 0;

	if (sco != 0) {
		stop[0] = (unsigned char)(sco & 0xff);
		stop[1] = (unsigned char)(sco >> 8);
		stop[2] = 0x13;
		(void)tester_command_answer(t, HCI_CMD_DISCONNECT, stop, sizeof(stop), NULL, 0, &length, &status);
	}
	if (acl != 0) {
		stop[0] = (unsigned char)(acl & 0xff);
		stop[1] = (unsigned char)(acl >> 8);
		stop[2] = 0x13;
		(void)tester_command_answer(t, HCI_CMD_DISCONNECT, stop, sizeof(stop), NULL, 0, &length, &status);
	}
}

/*
 * `sco`: the link up, its packets counted once a second, closed after `secs`. What the kernel's playback route
 * needs (vayu_bt_sco=1 moves the DSP's session 1 to 0x400e).
 */
static int
tester_cmd_sco(struct tester *t, const unsigned char *peer, unsigned secs)
{
	unsigned char event[TESTER_EVENT_BYTES];
	size_t length = 0;
	uint64_t began, deadline, last_report;
	uint16_t handle = 0;
	unsigned sco_handle = 0;

	if (tester_sco_open(t, peer, &handle, &sco_handle) != 0) {
		tester_sco_close(t, handle, sco_handle);
		return 1;
	}
	began = tester_now_ms();
	deadline = began + ((uint64_t)secs + 5ull) * 1000ull;
	last_report = began;
	t->sco_packets = 0;
	t->sco_bytes = 0;
	while (tester_now_ms() < deadline) {
		int got = tester_event(t, 0, 200, event, sizeof(event), &length, 0);

		if (got < 0) {
			printf("sco: the transport failed\n");
			break;
		}
		if (tester_now_ms() - began >= (uint64_t)secs * 1000ull) {
			break;
		}
		if (got != 0 && length >= 3 && event[1] == HCI_EVT_DISCONN_COMPLETE) {
			printf("sco: the link was disconnected (reason %#x)\n", length >= 7 ? (unsigned)event[6] : 0);
			sco_handle = 0;
			break;
		}
		if (got != 0) {
			(void)tester_pair_event(t, event, length);
		}
		if (tester_now_ms() - last_report >= 1000ull) {
			printf("sco: %u packet(s), %u byte(s) of link data\n", t->sco_packets, t->sco_bytes);
			t->sco_packets = 0;
			t->sco_bytes = 0;
			last_report = tester_now_ms();
		}
	}
	tester_sco_close(t, handle, sco_handle);
	printf("sco: the link is closed\n");
	return 0;
}

/* An integer square root: the level lines need no floating point (the kernel's capture does the same). */
static uint32_t
tester_isqrt(uint64_t value)
{
	uint64_t root = 0, bit = 1ull << 62;

	while (bit > value) {
		bit >>= 2;
	}
	while (bit != 0) {
		if (value >= root + bit) {
			value -= root + bit;
			root = (root >> 1) + bit;
		} else {
			root >>= 1;
		}
		bit >>= 2;
	}
	return (uint32_t)root;
}

/*
 * `mic`: the same link, and the capture's ring read while it lasts -- the uplink, measured.
 *
 * The kernel's side (vayu_audio.c, vayu_bt_sco_mic=1) takes the link's microphone in place of the codec's while a
 * synchronous link is up and fills /dev/hakios-mic with one channel of 16-bit samples, exactly as it does when the
 * handset's microphones are the source. This program therefore says what the kernel gives: peak, RMS and dBFS of
 * each second, and how many of its frames were exact zeros. It is the one measurement the kernel's log cannot make
 * -- the peaks there are the DSP's, not the ring's, and a ring that is not read is a ring that looks empty.
 *
 * --echo writes every SCO packet the controller delivers back to it (the framer does it), which is the loopback of
 * the HCI half: if the headset's audio never reaches SLIMbus, that echo is the only way it is heard at all.
 */
static int
tester_cmd_mic(struct tester *t, const unsigned char *peer, unsigned secs)
{
	unsigned char event[TESTER_EVENT_BYTES];
	size_t length = 0;
	uint64_t began, deadline, last_report;
	uint16_t handle = 0;
	unsigned sco_handle = 0;
	struct { uint8_t bytes[1920]; } frame;  /* (one second's worth at most: 960 samples of 16 bits) */
	uint64_t sums = 0, echoed_before;
	uint32_t peak = 0, count = 0, zeros = 0, seconds = 0;
	int fd;

	/*
	 * The link first and the node after it: the kernel decides which microphone a capture is when it opens
	 * one, so a node opened before the link exists would come up on the handset's path, and the capture would
	 * then be rebuilt on the link's (vayu_audio.c's feed does make that switch, but a measurement wants its
	 * subject on the first try).
	 */
	if (access(TESTER_MIC, R_OK) != 0) {
		fprintf(stderr, "%s: %s: %s (the capture is vayu_mic=1, and its path comes up while the node is open)\n",
		    getprogname(), TESTER_MIC, strerror(errno));
		return 1;
	}
	if (tester_sco_open(t, peer, &handle, &sco_handle) != 0) {
		tester_sco_close(t, handle, sco_handle);
		return 1;
	}
	fd = open(TESTER_MIC, O_RDONLY | O_NONBLOCK);
	if (fd < 0) {
		fprintf(stderr, "%s: %s: %s\n", getprogname(), TESTER_MIC, strerror(errno));
		tester_sco_close(t, handle, sco_handle);
		return 1;
	}
	began = tester_now_ms();
	deadline = began + ((uint64_t)secs + 5ull) * 1000ull;
	last_report = began;
	t->sco_packets = 0;
	t->sco_bytes = 0;
	echoed_before = t->sco_echoed;
	printf("mic: reading %s for %u s%s\n", TESTER_MIC, secs, t->sco_echo ? ", and echoing the link's packets" : "");
	while (tester_now_ms() < deadline) {
		int got = tester_event(t, 0, 20, event, sizeof(event), &length, 0);
		ssize_t got_bytes;

		if (got < 0) {
			printf("mic: the transport failed\n");
			break;
		}
		if (got != 0 && length >= 3 && event[1] == HCI_EVT_DISCONN_COMPLETE) {
			printf("mic: the link was disconnected (reason %#x)\n", length >= 7 ? (unsigned)event[6] : 0);
			sco_handle = 0;
			break;
		}
		if (got != 0) {
			(void)tester_pair_event(t, event, length);
		}
		/* the ring's frames are 16-bit signed little-endian, one channel: what the plug-in declares */
		got_bytes = read(fd, frame.bytes, sizeof(frame.bytes));
		if (got_bytes < 0) {
			if (errno != EAGAIN && errno != EINTR) {
				printf("mic: %s: %s\n", TESTER_MIC, strerror(errno));
				break;
			}
			got_bytes = 0;
		}
		for (ssize_t i = 0; i + 1 < got_bytes; i += 2) {
			int16_t sample = (int16_t)((uint16_t)frame.bytes[i] | ((uint16_t)frame.bytes[i + 1] << 8));
			uint32_t magnitude = sample < 0 ? (uint32_t)-sample : (uint32_t)sample;

			peak = magnitude > peak ? magnitude : peak;
			sums += (uint64_t)((int64_t)sample * sample);
			zeros += sample == 0;
			count++;
		}
		if (tester_now_ms() - last_report >= 1000ull) {
			uint32_t rms = count != 0 ? tester_isqrt(sums / count) : 0;

			seconds++;
			printf("mic: +%u s: %u frame(s), peak %u, rms %u, %u of them exact zeros; link %u packet(s), "
			    "%u byte(s)\n", seconds, count, peak, rms, zeros, t->sco_packets, t->sco_bytes);
			if (count == 0) {
				printf("mic:   the ring gave nothing at all in this second\n");
			} else if (peak == 0) {
				printf("mic:   every sample was zero: the link is up and the headset's microphone is not "
				    "in the capture (vayu_bt_sco_mic=1?)\n");
			}
			if (t->sco_echo) {
				printf("mic:   echoed %llu packet(s) back to the controller\n",
				    (unsigned long long)(t->sco_echoed - echoed_before));
				echoed_before = t->sco_echoed;
			}
			peak = 0;
			sums = 0;
			count = 0;
			zeros = 0;
			t->sco_packets = 0;
			t->sco_bytes = 0;
			last_report = tester_now_ms();
		}
		if (tester_now_ms() - began >= (uint64_t)secs * 1000ull) {
			break;
		}
	}
	close(fd);
	tester_sco_close(t, handle, sco_handle);
	printf("mic: the link is closed, %u second(s) read\n", seconds);
	return 0;
}

int
main(int argc, char **argv)
{
	struct tester t;
	const char *control = TESTER_CONTROL;
	bool tty_only = false;
	unsigned char given[6] = { 0, 0, 0, 0, 0, 0 };
	bool given_known = false;
	unsigned timeout_s = TESTER_SSP_TIMEOUT;
	int running, result, at = 1;
	const char *command;

	memset(&t, 0, sizeof(t));
	t.fd = -1;
	t.io_capability = IO_DISPLAY_YESNO;
	/*
	 * The options come first: -q, -a, -t, -c NAME, and the three this program needs in words (--answer,
	 * --reject, --io N, --timeout S). getopt(3) knows no long options, so the array is walked here.
	 */
	while (at < argc && argv[at][0] == '-') {
		const char *option = argv[at++];

		if (strcmp(option, "-q") == 0) {
			t.quiet = true;
		} else if (strcmp(option, "-a") == 0) {
			t.whole_addresses = true;
		} else if (strcmp(option, "-t") == 0) {
			tty_only = true;
		} else if (strcmp(option, "-c") == 0 && at < argc) {
			control = argv[at++];
		} else if (strcmp(option, "--answer") == 0) {
			t.answer = true;
		} else if (strcmp(option, "--reject") == 0) {
			t.answer = true;
			t.reject = true;
		} else if (strcmp(option, "--echo") == 0) {
			t.sco_echo = true;
		} else if (strcmp(option, "--io") == 0 && at < argc) {
			t.io_capability = (unsigned)strtoul(argv[at++], NULL, 10);
		} else if (strcmp(option, "--timeout") == 0 && at < argc) {
			timeout_s = (unsigned)strtoul(argv[at++], NULL, 10);
		} else {
			fprintf(stderr, "%s: %s is not an option\n", getprogname(), option);
			return 2;
		}
	}
	if (at >= argc) {
		fprintf(stderr, "usage: %s [-q] [-a] [-t] [-c control] [--answer] [--reject] [--io N] [--timeout S] "
		    "[--echo] ssp|pair|sco|mic ...\n", getprogname());
		return 2;
	}
	command = argv[at++];
	if (t.io_capability > IO_NO_INPUT_NO_OUTPUT) {
		t.io_capability = IO_DISPLAY_YESNO;
	}
	if (timeout_s == 0 || timeout_s > 600) {
		timeout_s = TESTER_SSP_TIMEOUT;
	}
	running = tester_bluetoothd_running();
	if (running == 1) {
		fprintf(stderr, "%s: bluetoothd is running and holds the H4 transport: stop it first (launchctl stop "
		    "com.apple.bluetoothd, or boot without it), then run this again\n", getprogname());
		return 1;
	}
	if (running < 0 && !t.quiet) {
		fprintf(stderr, "%s: the process table cannot be read (KERN_PROC_ALL): bluetoothd's state is unknown, "
		    "the control is still tried and the tty is not\n", getprogname());
	}
	if (!tty_only) {
		if (tester_open_control(&t, control) == 0) {
			printf("transport: the kernel control \"%s\"\n", control);
		} else if (errno == EBUSY) {
			fprintf(stderr, "%s: \"%s\" is held by another client (EBUSY): bluetoothd is inside it, stop it "
			    "and run this again\n", getprogname(), control);
			return 1;
		} else {
			printf("transport: the kernel control \"%s\" is not there (%s)\n", control, strerror(errno));
		}
	}
	if (t.fd < 0) {
		if (running == 1 || tester_open_tty(&t) != 0) {
			fprintf(stderr, "%s: %s: %s\n", getprogname(), TESTER_TTY, strerror(errno));
			return 1;
		}
		printf("transport: the tty %s\n", TESTER_TTY);
	}

	if (strcmp(command, "ssp") == 0) {
		result = tester_cmd_ssp(&t);
	} else if (strcmp(command, "pair") == 0) {
		if (at < argc) {
			if (tester_parse_address(argv[at], given) != 0) {
				fprintf(stderr, "%s: %s is not an address (AA:BB:CC:DD:EE:FF)\n", getprogname(),
				    argv[at]);
				return 2;
			}
			given_known = true;
		}
		result = tester_cmd_pair(&t, given, given_known, timeout_s);
	} else if (strcmp(command, "sco") == 0) {
		unsigned secs = 10;

		if (at >= argc || tester_parse_address(argv[at], given) != 0) {
			fprintf(stderr, "%s: sco needs the paired peer's address (AA:BB:CC:DD:EE:FF)\n", getprogname());
			return 2;
		}
		at++;
		if (at < argc) {
			secs = (unsigned)strtoul(argv[at], NULL, 10);
		}
		result = tester_cmd_sco(&t, given, secs);
	} else if (strcmp(command, "mic") == 0) {
		unsigned secs = 10;

		if (at >= argc || tester_parse_address(argv[at], given) != 0) {
			fprintf(stderr, "%s: mic needs the paired peer's address (AA:BB:CC:DD:EE:FF)\n", getprogname());
			return 2;
		}
		at++;
		if (at < argc) {
			secs = (unsigned)strtoul(argv[at], NULL, 10);
		}
		if (secs == 0 || secs > 600) {
			secs = 10;
		}
		result = tester_cmd_mic(&t, given, secs);
	} else {
		fprintf(stderr, "%s: %s is not a command (ssp, pair, sco, mic)\n", getprogname(), command);
		return 2;
	}
	close(t.fd);
	return result;
}
