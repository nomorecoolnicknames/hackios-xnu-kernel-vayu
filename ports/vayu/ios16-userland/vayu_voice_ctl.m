/*
 * vayu_voice_ctl: the userland side of /dev/vayu-voice (bsd/dev/vayu_voice.c), the QMI VOICE
 * client of the modem's service 0x09.
 *
 *   vayu_voice_ctl status                 the client's state and counters
 *   vayu_voice_ctl calls                  Get All Call Info (0x002f) now: one CALL line per call
 *   vayu_voice_ctl info ID                Get Call Info (0x0023) for one call
 *   vayu_voice_ctl record                 the modem's calls as one structure (ioctl
 *                                         VAYU_VOICE_IOC_RECORD, vayu_voice_real=1) plus the state
 *                                         of that call's q6voice path
 *   vayu_voice_ctl watch [SECONDS]        poll the record every 500 ms and print every change
 *                                         (0 or no argument: until SIGINT)
 *   vayu_voice_ctl events [SECONDS]       read the device and print EVENT lines as they come
 *   vayu_voice_ctl dial NUMBER            Dial Call (0x0020); the kernel allows vayu_call=2,
 *                                         vayu_call_dial=1 and vayu_call_allow only
 *   vayu_voice_ctl answer ID              Answer Call (0x0022)
 *   vayu_voice_ctl end ID                 End Call (0x0021)
 *   vayu_voice_ctl dtmf ID KEYS           Burst DTMF (0x0028), one request per key
 *   vayu_voice_ctl dtmfstart ID KEY       Start Continuous DTMF (0x0029)
 *   vayu_voice_ctl dtmfstop ID            Stop Continuous DTMF (0x002a)
 *   vayu_voice_ctl flash ID               Send Flash (0x0024)
 *   vayu_voice_ctl route earpiece|speaker|headset
 *                                         the call's downlink while it is up (vayu_voice_real=1):
 *                                         the receiver, the loudspeaker or the 3.5 mm jack
 *   vayu_voice_ctl help                   the device's own list, from the kernel
 *
 * The device's grammar and the meaning of every boot-argument are in sys/vayu_voice.h; the kernel
 * decides what is allowed (a boot-arg that is not set makes the command an ERR line, which is
 * printed and becomes the exit status), so this program never pretends a call exists: it prints
 * what /dev/vayu-voice answered and nothing else.  A call's state is the modem's, and the audio
 * path is bsd/dev/vayu_audio.c's; `record' shows both.
 *
 * VAYU_VOICE_MASK=1 masks every number to its last four digits in what this program prints; the
 * device carries the whole number because a phone UI hands it to the user, and the kernel log never
 * does.  This program writes nothing to any log but stderr, and no number to it.
 *
 * Built for iOS 16.5/arm64 by userland/build.sh; src/vayu_voice.h is the kernel's header, so the
 * record's layout and the ioctl number are the same on both sides.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "vayu_voice.h"

#define VOICE_DEVICE            "/dev/vayu-voice"
#define VOICE_LINE              512             /* one protocol line, with room to spare */
#define VOICE_ANSWER_MS         8000            /* the longest wait for OK/ERR (the kernel's is 5 s) */
#define VOICE_DRAIN_MS          300             /* after OK: how long to wait for the lines after it */
#define VOICE_WATCH_MS          500             /* the record is polled this often */

static bool mask_numbers;
static volatile sig_atomic_t stop_requested;

static void
on_signal(int signal_number __unused)
{
	stop_requested = 1;
}

/* The device's numbers are digits; a terminal is not a log, but a run of digits is still not printed
 * in full when the caller asked for the mask. */
static const char *
shown(const char *number)
{
	static char text[VAYU_VOICE_NUMBER_MAX + 8];
	size_t length;

	if (!mask_numbers || number == NULL || number[0] == 0 || strcmp(number, "unknown") == 0) {
		return number != NULL ? number : "unknown";
	}
	length = strlen(number);
	if (length <= 4) {
		return number;
	}
	snprintf(text, sizeof(text), "...%s", number + length - 4);
	return text;
}

static const char *
state_name(uint32_t state)
{
	switch (state) {
	case VAYU_VOICE_STATE_UNKNOWN: return "unknown";
	case VAYU_VOICE_STATE_ORIGINATION: return "originating";
	case VAYU_VOICE_STATE_INCOMING: return "incoming";
	case VAYU_VOICE_STATE_CONVERSATION: return "conversation";
	case VAYU_VOICE_STATE_CC_IN_PROGRESS: return "cc-in-progress";
	case VAYU_VOICE_STATE_ALERTING: return "alerting";
	case VAYU_VOICE_STATE_HOLD: return "hold";
	case VAYU_VOICE_STATE_WAITING: return "waiting";
	case VAYU_VOICE_STATE_DISCONNECTING: return "disconnecting";
	case VAYU_VOICE_STATE_END: return "end";
	case VAYU_VOICE_STATE_SETUP: return "setup";
	default: return "?";
	}
}

static const char *
direction_name(uint32_t direction)
{
	switch (direction) {
	case VAYU_VOICE_DIRECTION_MO: return "MO";
	case VAYU_VOICE_DIRECTION_MT: return "MT";
	case VAYU_VOICE_DIRECTION_UNKNOWN: return "?";
	default: return "?";
	}
}

static const char *
route_name(uint32_t route)
{
	switch (route) {
	case VAYU_VOICE_ROUTE_EARPIECE: return "earpiece";
	case VAYU_VOICE_ROUTE_SPEAKER: return "speaker";
	case VAYU_VOICE_ROUTE_HEADSET: return "headset";
	default: return "none";
	}
}

static const char *
type_name(uint32_t type)
{
	switch (type) {
	case VAYU_VOICE_TYPE_VOICE: return "voice";
	case VAYU_VOICE_TYPE_VOICE_IP: return "voice-ip";
	case VAYU_VOICE_TYPE_OTAPA: return "otapa";
	case VAYU_VOICE_TYPE_NON_STD_OTASP: return "otasp";
	case VAYU_VOICE_TYPE_EMERGENCY: return "emergency";
	case VAYU_VOICE_TYPE_SUPS: return "sups";
	default: return "?";
	}
}

static const char *
mode_name(uint32_t mode)
{
	switch (mode) {
	case VAYU_VOICE_MODE_CDMA: return "cdma";
	case VAYU_VOICE_MODE_GSM: return "gsm";
	case VAYU_VOICE_MODE_UMTS: return "umts";
	case VAYU_VOICE_MODE_LTE: return "lte";
	case VAYU_VOICE_MODE_UNKNOWN: return "?";
	default: return "?";
	}
}

static const char *
service_name(uint32_t state)
{
	switch (state) {
	case VAYU_VOICE_OFF: return "off";
	case VAYU_VOICE_WAITING: return "waiting for the VOICE service";
	case VAYU_VOICE_CONFIGURING: return "registering the indications";
	case VAYU_VOICE_READY: return "ready";
	case VAYU_VOICE_FAILED: return "the register was refused";
	default: return "?";
	}
}

static int
open_device(void)
{
	int fd = open(VOICE_DEVICE, O_RDWR);

	if (fd < 0) {
		fprintf(stderr, "vayu_voice_ctl: %s: %s\n", VOICE_DEVICE, strerror(errno));
	}
	return fd;
}

/*
 * One command and the lines that answer it.  The kernel queues the answer, and EVENT lines may come
 * in between; every whole line is printed as it arrives.  The answer is the first OK or ERR line,
 * and `calls' answers with `OK calls=N' followed by N `CALL ...' lines -- so the read goes on until
 * the device has been quiet for VOICE_DRAIN_MS, which is what tells the two cases apart without
 * counting lines this program would have to know the grammar of.
 */
static int
command(int fd, const char *line)
{
	char buffer[2048];
	size_t used = 0;
	bool answered = false;
	int status = 1;

	if (write(fd, line, strlen(line)) < 0) {
		fprintf(stderr, "vayu_voice_ctl: write: %s\n", strerror(errno));
		return 2;
	}
	for (;;) {
		fd_set read_set;
		struct timeval timeout;
		int ready;
		ssize_t got;

		FD_ZERO(&read_set);
		FD_SET(fd, &read_set);
		timeout.tv_sec = answered ? 0 : VOICE_ANSWER_MS / 1000;
		timeout.tv_usec = answered ? VOICE_DRAIN_MS * 1000 : (VOICE_ANSWER_MS % 1000) * 1000;
		ready = select(fd + 1, &read_set, NULL, NULL, &timeout);
		if (ready < 0) {
			if (errno == EINTR) {
				continue;
			}
			fprintf(stderr, "vayu_voice_ctl: select: %s\n", strerror(errno));
			return 2;
		}
		if (ready == 0) {
			if (!answered) {
				fprintf(stderr, "vayu_voice_ctl: the device did not answer %s\n", line);
				return 2;
			}
			return status;          /* (the device has nothing more for this command) */
		}
		got = read(fd, buffer + used, sizeof(buffer) - 1 - used);
		if (got < 0) {
			if (errno == EINTR) {
				continue;
			}
			fprintf(stderr, "vayu_voice_ctl: read: %s\n", strerror(errno));
			return 2;
		}
		if (got == 0) {
			return answered ? status : 2;
		}
		used += (size_t)got;
		buffer[used] = 0;
		for (;;) {
			char *newline = strchr(buffer, '\n');
			size_t consumed;

			if (newline == NULL) {
				break;
			}
			*newline = 0;
			if (strncmp(buffer, "OK", 2) == 0) {
				answered = true;
				status = 0;
			} else if (strncmp(buffer, "ERR", 3) == 0) {
				answered = true;
				status = 1;
			}
			printf("%s\n", buffer);
			consumed = (size_t)(newline + 1 - buffer);
			memmove(buffer, newline + 1, used - consumed + 1);
			used -= consumed;
		}
		fflush(stdout);
	}
}

static int
read_record(int fd, struct vayu_voice_record *record)
{
	memset(record, 0, sizeof(*record));
	if (ioctl(fd, VAYU_VOICE_IOC_RECORD, record) < 0) {
		if (errno == ENOTTY) {
			fprintf(stderr, "vayu_voice_ctl: the record is the kernel's vayu_voice_real=1 "
			    "(the ioctl is ENOTTY without it)\n");
		} else {
			fprintf(stderr, "vayu_voice_ctl: ioctl VAYU_VOICE_IOC_RECORD: %s\n", strerror(errno));
		}
		return -1;
	}
	if (record->magic != VAYU_VOICE_RECORD_MAGIC || record->version != VAYU_VOICE_RECORD_VERSION) {
		fprintf(stderr, "vayu_voice_ctl: the record is 0x%08x version %u, this program knows "
		    "0x%08x version %u\n", record->magic, record->version, VAYU_VOICE_RECORD_MAGIC,
		    VAYU_VOICE_RECORD_VERSION);
		return -1;
	}
	return 0;
}

static void
print_record(const struct vayu_voice_record *record)
{
	printf("record generation=%u service=%s registered=%u active=%u audio=%s path=%u route=%s "
	    "received=%llums calls=%u\n", record->generation, service_name(record->service),
	    record->registered, record->active,
	    record->audio != 0 ? (record->path == 2 ? "up (VoLTE/VoIP)" : record->path == 3 ? "up (CS)" :
	    "up") : "down", record->path, route_name(record->route),
	    (unsigned long long)record->received_ms, record->calls);
	for (uint32_t i = 0; i < record->calls && i < VAYU_VOICE_CALLS; i++) {
		const struct vayu_voice_call *call = &record->call[i];

		printf("  call id=%u state=%s dir=%s type=%s mode=%s multi=%u als=%u number=%s\n",
		    call->id, state_name(call->state), direction_name(call->direction),
		    type_name(call->type), mode_name(call->mode), call->multipart, call->als,
		    shown(call->number));
	}
}

static uint64_t
now_ms(void)
{
	struct timeval tv;

	gettimeofday(&tv, NULL);
	return (uint64_t)tv.tv_sec * 1000u + (uint64_t)tv.tv_usec / 1000u;
}

/* `watch' and `events' run until SECONDS have passed (0: until SIGINT). */
static bool
watching(uint64_t began_ms, long seconds)
{
	if (stop_requested) {
		return false;
	}
	if (seconds <= 0) {
		return true;
	}
	return now_ms() - began_ms < (uint64_t)seconds * 1000u;
}

static int
watch(int fd, long seconds, bool events)
{
	char buffer[VOICE_LINE];
	uint64_t began = now_ms();
	uint32_t last_generation = 0;
	bool first = true;

	if (events) {
		if (write(fd, "status\n", 7) < 0) {
			fprintf(stderr, "vayu_voice_ctl: write: %s\n", strerror(errno));
			return 2;
		}
		while (watching(began, seconds)) {
			fd_set read_set;
			struct timeval timeout;
			int ready;

			FD_ZERO(&read_set);
			FD_SET(fd, &read_set);
			timeout.tv_sec = 0;
			timeout.tv_usec = VOICE_WATCH_MS * 1000;
			ready = select(fd + 1, &read_set, NULL, NULL, &timeout);
			if (ready < 0) {
				if (errno == EINTR) {
					continue;
				}
				fprintf(stderr, "vayu_voice_ctl: select: %s\n", strerror(errno));
				return 2;
			}
			if (ready == 0) {
				continue;
			}
			{
				ssize_t got = read(fd, buffer, sizeof(buffer) - 1);

				if (got <= 0) {
					if (got < 0 && errno != EINTR) {
						fprintf(stderr, "vayu_voice_ctl: read: %s\n", strerror(errno));
						return 2;
					}
					continue;
				}
				buffer[got] = 0;
				fputs(buffer, stdout);
				fflush(stdout);
			}
		}
		return 0;
	}
	while (watching(began, seconds)) {
		struct vayu_voice_record record;
		if (read_record(fd, &record) != 0) {
			return 2;
		}
		if (first || record.generation != last_generation) {
			print_record(&record);
			fflush(stdout);
			last_generation = record.generation;
			first = false;
		}
		{
			struct timespec pause = { .tv_sec = 0, .tv_nsec = VOICE_WATCH_MS * 1000000L };

			nanosleep(&pause, NULL);
		}
	}
	return 0;
}

static void
usage(void)
{
	fprintf(stderr, "usage: vayu_voice_ctl [status | calls | info ID | record | watch [S] | "
	    "events [S] |\n                       dial NUMBER | answer ID | end ID | dtmf ID KEYS | "
	    "dtmfstart ID KEY |\n                       dtmfstop ID | flash ID | "
	    "route earpiece|speaker|headset | help]\n"
	    "vayu_voice_real=1 is what `record', `watch' and `route' read; `calls' and the call "
	    "commands need\nvayu_call=2 (and vayu_call_dial=1 for `dial').\n");
}

/* The device takes one command per line; the number and the keys are checked by the kernel, so all
 * this does is put them on the line. */
static int
command_line(int fd, const char *verb, const char *arguments)
{
	char line[VAYU_VOICE_COMMAND_MAX];

	if (arguments != NULL && arguments[0] != 0) {
		snprintf(line, sizeof(line), "%s %s\n", verb, arguments);
	} else {
		snprintf(line, sizeof(line), "%s\n", verb);
	}
	return command(fd, line);
}

int
main(int argc, char *argv[])
{
	const char *verb;
	const char *environment;
	int fd, status;

	if (argc < 2) {
		usage();
		return 2;
	}
	verb = argv[1];
	environment = getenv("VAYU_VOICE_MASK");
	mask_numbers = environment != NULL && environment[0] != 0 && environment[0] != '0';

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGPIPE, SIG_IGN);

	if (strcmp(verb, "help") == 0 || strcmp(verb, "-h") == 0 || strcmp(verb, "--help") == 0) {
		usage();
	}
	fd = open_device();
	if (fd < 0) {
		return 2;
	}
	if (strcmp(verb, "record") == 0) {
		struct vayu_voice_record record;

		status = read_record(fd, &record) == 0 ? 0 : 2;
		if (status == 0) {
			print_record(&record);
		}
		close(fd);
		return status;
	}
	if (strcmp(verb, "watch") == 0 || strcmp(verb, "events") == 0) {
		long seconds = argc > 2 ? strtol(argv[2], NULL, 10) : 0;

		status = watch(fd, seconds, strcmp(verb, "events") == 0);
		close(fd);
		return status;
	}
	if (argc > 2) {
		char arguments[VAYU_VOICE_COMMAND_MAX];
		size_t used = 0;

		for (int i = 2; i < argc && used + 1 < sizeof(arguments); i++) {
			int wrote = snprintf(arguments + used, sizeof(arguments) - used, "%s%s",
			    used != 0 ? " " : "", argv[i]);

			if (wrote < 0 || (size_t)wrote >= sizeof(arguments) - used) {
				fprintf(stderr, "vayu_voice_ctl: the command line is too long\n");
				close(fd);
				return 2;
			}
			used += (size_t)wrote;
		}
		status = command_line(fd, verb, arguments);
	} else {
		status = command_line(fd, verb, NULL);
	}
	close(fd);
	return status;
}
