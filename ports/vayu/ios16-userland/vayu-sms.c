/*
 * vayu-sms: the userland side of /dev/vayu-sms for the whole message, not one PDU
 * (bsd/dev/vayu_sms.c with vayu_sms_real=1).
 *
 *   vayu-sms inbox [--unread]    the kernel's inbox: seq, time, sender, flags and text;
 *                                --unread only the messages whose tag is MT_NOT_READ
 *   vayu-sms send NUMBER TEXT... one message, as many SMS-SUBMITs as the text needs
 *   vayu-sms delete SEQ          remove one stored message, and a joined message's parts
 *   vayu-sms watch [SECONDS]     print each message as the kernel takes it in, for SECONDS
 *                                seconds or until interrupted
 *   vayu-sms status              the WMS client's state, its store and its counters
 *
 * A message the network split into parts is one line: the kernel joins the parts under
 * vayu_sms_real=1, and a part that is still waiting is shown as such.  This program moves the
 * structures of sys/vayu_sms.h through ioctl and prints them; the PDU codec and QMI WMS are the
 * kernel's (vayu_sms.h).
 */
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "vayu_sms.h"

static const char *
state_name(uint32_t state)
{
	switch (state) {
	case VAYU_SMS_STATE_OFF: return "off";
	case VAYU_SMS_STATE_WAITING: return "waiting for WMS";
	case VAYU_SMS_STATE_CONFIGURING: return "configuring";
	case VAYU_SMS_STATE_READY: return "ready";
	case VAYU_SMS_STATE_FAILED: return "failed";
	case VAYU_SMS_STATE_COMMCENTER: return "CommCenter owns WMS";
	default: return "?";
	}
}

static const char *
alphabet_name(uint32_t alphabet)
{
	switch (alphabet) {
	case VAYU_SMS_ALPHABET_GSM7: return "GSM 7-bit";
	case VAYU_SMS_ALPHABET_8BIT: return "8-bit";
	case VAYU_SMS_ALPHABET_UCS2: return "UCS-2";
	default: return "?";
	}
}

/* The flags a message carries, as words: the joined one and the cut one are vayu_sms_real=1's. */
static void
print_flags(uint32_t flags)
{
	if ((flags & VAYU_SMS_F_JOINED) != 0) {
		printf("  joined");
	} else if ((flags & VAYU_SMS_F_MULTIPART) != 0) {
		printf("  multipart part");
	}
	if ((flags & VAYU_SMS_F_TRUNCATED) != 0) {
		printf("  cut");
	}
	if ((flags & VAYU_SMS_F_ALPHANUMERIC) != 0) {
		printf("  name");
	}
}

static int
open_device(void)
{
	int device = open("/dev/" VAYU_SMS_DEVICE, O_RDWR);

	if (device < 0) {
		fprintf(stderr, "vayu-sms: /dev/%s: %s\n", VAYU_SMS_DEVICE, strerror(errno));
	}
	return device;
}

static int
read_count(int device, struct vayu_sms_count *count)
{
	if (ioctl(device, VAYU_SMS_IOC_COUNT, count) < 0) {
		fprintf(stderr, "vayu-sms: count: %s\n", strerror(errno));
		return 1;
	}
	return 0;
}

/*
 * Print one message: 1 when it was printed, 0 when the seq is not in the inbox (or the message is
 * not unread and only the unread ones were asked for), -1 on an error.
 */
static int
print_message(int device, uint32_t seq, bool unread_only)
{
	struct vayu_sms_get get;

	memset(&get, 0, sizeof(get));
	get.seq = seq;
	if (ioctl(device, VAYU_SMS_IOC_GET, &get) < 0) {
		if (errno == ENOENT) {
			return 0;
		}
		fprintf(stderr, "vayu-sms: get %u: %s\n", seq, strerror(errno));
		return -1;
	}
	if (unread_only && get.message.tag != VAYU_SMS_TAG_MT_NOT_READ) {
		return 0;
	}
	printf("#%u  %s  %s  [%s, %u bytes]", get.message.seq,
	    get.message.timestamp[0] != 0 ? get.message.timestamp : "(no time)",
	    get.message.number[0] != 0 ? get.message.number : "(no sender)",
	    alphabet_name(get.message.alphabet), get.message.text_length);
	print_flags(get.message.flags);
	if (get.message.tag == VAYU_SMS_TAG_MT_NOT_READ) {
		printf("  UNREAD");
	}
	printf("\n    ");
	fwrite(get.message.text, 1, get.message.text_length, stdout);
	fputc('\n', stdout);
	return 1;
}

static int
command_inbox(int device, bool unread_only)
{
	struct vayu_sms_count count;
	uint32_t shown = 0;

	if (read_count(device, &count) != 0) {
		return 1;
	}
	for (uint32_t seq = 1; seq < count.next_seq; seq++) {
		int printed = print_message(device, seq, unread_only);

		if (printed < 0) {
			return 1;
		}
		shown += (uint32_t)printed;
	}
	printf("%u message(s), %u unread, capacity %u\n", count.count, count.unread, count.capacity);
	if (!unread_only && shown < count.count) {
		fprintf(stderr, "vayu-sms: %u of %u could not be fetched\n", count.count - shown, count.count);
	}
	return 0;
}

static int
command_send(int device, int argc, char **argv)
{
	struct vayu_sms_send send;
	size_t used = 0;

	if (argc < 4) {
		fprintf(stderr, "usage: vayu-sms send NUMBER TEXT...\n");
		return 2;
	}
	memset(&send, 0, sizeof(send));
	if (strlen(argv[2]) >= sizeof(send.number)) {
		fprintf(stderr, "vayu-sms: the number is longer than %u bytes\n", (unsigned)sizeof(send.number) - 1);
		return 2;
	}
	strcpy(send.number, argv[2]);
	for (int i = 3; i < argc; i++) {
		size_t length = strlen(argv[i]);

		if (used != 0) {
			if (used + 1 >= sizeof(send.text)) {
				fprintf(stderr, "vayu-sms: the text is longer than %u bytes\n",
				    (unsigned)sizeof(send.text) - 1);
				return 2;
			}
			send.text[used++] = ' ';
		}
		if (used + length >= sizeof(send.text)) {
			fprintf(stderr, "vayu-sms: the text is longer than %u bytes\n", (unsigned)sizeof(send.text) - 1);
			return 2;
		}
		memcpy(send.text + used, argv[i], length);
		used += length;
	}
	send.text[used] = 0;
	send.text_length = (uint32_t)used;
	if (ioctl(device, VAYU_SMS_IOC_SEND, &send) < 0) {
		if (errno == EMSGSIZE) {
			fprintf(stderr, "vayu-sms: send: the text needs more segments than the kernel builds "
			    "(vayu_sms_real=1 builds up to 8)\n");
		} else {
			fprintf(stderr, "vayu-sms: send: %s%s\n", strerror(errno),
			    errno == ENOTSUP ? " (CommCenter owns WMS: Messages sends and deletes)" : "");
		}
		return 1;
	}
	printf("sent: %u segment(s), message id %u, reference %u, %u bytes of PDU\n", send.segments,
	    send.message_id, send.message_reference, send.pdu_length);
	return 0;
}

static int
command_delete(int device, const char *argument)
{
	struct vayu_sms_delete delete;
	char *end = NULL;
	unsigned long seq = strtoul(argument != NULL ? argument : "", &end, 10);

	if (argument == NULL || end == NULL || *end != 0 || seq == 0 || seq > 0xffffffffu) {
		fprintf(stderr, "usage: vayu-sms delete SEQ\n");
		return 2;
	}
	memset(&delete, 0, sizeof(delete));
	delete.seq = (uint32_t)seq;
	if (ioctl(device, VAYU_SMS_IOC_DELETE, &delete) < 0) {
		fprintf(stderr, "vayu-sms: delete %lu: %s%s\n", seq, strerror(errno),
		    errno == EOPNOTSUPP ? " (the message came over a transfer route; no slot to delete)" : "");
		return 1;
	}
	printf("deleted #%lu\n", seq);
	return 0;
}

/*
 * Watch: the count record's next_seq moves when a message lands, so a poll of COUNT is enough
 * and no ioctl of this tool is invented for it.  One second is the interval; a joined message
 * appears once, with VAYU_SMS_F_JOINED, when its last part is in.
 */
static int
command_watch(int device, const char *argument)
{
	struct vayu_sms_count count;
	uint32_t seen;
	time_t deadline = 0;

	if (argument != NULL) {
		char *end = NULL;
		unsigned long seconds = strtoul(argument, &end, 10);

		if (end == NULL || *end != 0 || seconds == 0) {
			fprintf(stderr, "usage: vayu-sms watch [SECONDS]\n");
			return 2;
		}
		deadline = time(NULL) + (time_t)seconds;
	}
	if (read_count(device, &count) != 0) {
		return 1;
	}
	seen = count.next_seq > 0 ? count.next_seq : 1;
	printf("watching from seq %u: %u message(s) in the inbox now\n", seen, count.count);
	for (;;) {
		fflush(stdout);
		sleep(1);
		if (deadline != 0 && time(NULL) >= deadline) {
			return 0;
		}
		if (read_count(device, &count) != 0) {
			return 1;
		}
		for (uint32_t seq = seen; seq < count.next_seq; seq++) {
			if (print_message(device, seq, false) < 0) {
				return 1;
			}
		}
		if (count.next_seq > seen) {
			seen = count.next_seq;
		}
	}
}

static int
command_status(int device)
{
	struct vayu_sms_status status;
	struct vayu_sms_count count;

	if (ioctl(device, VAYU_SMS_IOC_STATUS, &status) < 0) {
		fprintf(stderr, "vayu-sms: status: %s\n", strerror(errno));
		return 1;
	}
	if (status.magic != VAYU_SMS_MAGIC || status.version != VAYU_SMS_VERSION) {
		fprintf(stderr, "vayu-sms: the device speaks another version (magic %#x, version %u, %u bytes)\n",
		    status.magic, status.version, status.size);
		return 1;
	}
	printf("state: %s, WMS %s, event report %s\n", state_name(status.state),
	    status.wms_present ? "present" : "absent", status.event_report ? "on" : "off");
	if (read_count(device, &count) == 0) {
		printf("store: %u, inbox: %u of %u, unread %u\n", status.store, count.count, count.capacity,
		    count.unread);
	} else {
		printf("store: %u, inbox: %u of %u\n", status.store, status.inbox_count, VAYU_SMS_INBOX);
	}
	printf("received %u, sent %u, deleted %u, dropped %u\n", status.received, status.sent, status.deleted,
	    status.dropped);
	printf("segments sent %u, parts taken %u, joined %u, status reports %u\n", status.segments_sent,
	    status.parts, status.joined, status.reports);
	printf("requests %u, failures %u, last result %u error %u message %#x, RP cause %u\n", status.requests,
	    status.failures, status.last_result, status.last_error, status.last_message, status.last_gsm_cause);
	return 0;
}

int
main(int argc, char **argv)
{
	int device, ret;

	if (argc < 2) {
		fprintf(stderr, "usage: vayu-sms inbox [--unread] | send NUMBER TEXT... | delete SEQ | "
		    "watch [SECONDS] | status\n");
		return 2;
	}
	device = open_device();
	if (device < 0) {
		return 1;
	}
	if (strcmp(argv[1], "inbox") == 0) {
		ret = command_inbox(device, argc > 2 && strcmp(argv[2], "--unread") == 0);
	} else if (strcmp(argv[1], "send") == 0) {
		ret = command_send(device, argc, argv);
	} else if (strcmp(argv[1], "delete") == 0 && argc > 2) {
		ret = command_delete(device, argv[2]);
	} else if (strcmp(argv[1], "watch") == 0) {
		ret = command_watch(device, argc > 2 ? argv[2] : NULL);
	} else if (strcmp(argv[1], "status") == 0) {
		ret = command_status(device);
	} else {
		fprintf(stderr, "vayu-sms: unknown command %s\n", argv[1]);
		ret = 2;
	}
	close(device);
	return ret;
}
