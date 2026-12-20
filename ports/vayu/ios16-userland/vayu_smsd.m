/*
 * vayu_smsd — the delivery agent of /dev/vayu-sms: every message the kernel's WMS client takes in
 * goes to a history of ours, and the log says it arrived.
 *
 * The kernel already answers the network (bsd/dev/vayu_sms.c: a transfer route's Send Ack is sent
 * once the message, or its part, is in the kernel's hands).  This daemon is the durable half on
 * this side of it: it reads the inbox every second, writes each new message to a database of ours
 * and reports it.  It speaks no QMI, owns no WMS id and sends nothing.
 *
 * The history is /private/var/hakios/sms.db, this daemon's own SQLite database with this daemon's
 * own schema (kSchema below).  It is not Apple's /private/var/mobile/Library/SMS/sms.db:
 * Messages.app reads that one through imagent and IMDPersistenceAgent, and its schema is not part
 * of this tree -- so nothing here writes it.  A bridge into the application needs that schema and
 * the CoreTelephony side of the send path first; until then the CLI (vayu-sms inbox) and this
 * database are where the messages are, and the messages reach no banner: a system notification
 * from a daemon is SpringBoard's bulletin board, which is not part of the tree either.
 *
 * The log never carries a whole number and never a message body: a sender is its last four digits
 * ("...0986"), the body is its length.
 *
 * Boot-args it depends on: vayu_sms=1 (the kernel's WMS client and /dev/vayu-sms) and
 * vayu_sms_real=1 (the parts of a longer message joined, so one message, one row).  Without the
 * device the daemon waits for it and says so once.
 *
 * Build: iOS SDK, arm64, -fobjc-arc, Foundation + sqlite3.
 */
#import <Foundation/Foundation.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sqlite3.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "vayu_sms.h"

static const char *const kDevice = "/dev/" VAYU_SMS_DEVICE;
static const char *const kDirectory = "/private/var/hakios";
static const char *const kDatabase = "/private/var/hakios/sms.db";
static const char *const kSchema =
    "CREATE TABLE IF NOT EXISTS message ("
    " boot TEXT NOT NULL,"            /* this daemon's start, so a seq stays unique across boots */
    " seq INTEGER NOT NULL,"
    " stored_at INTEGER NOT NULL,"    /* the wall clock when the daemon saw it */
    " received_ms INTEGER NOT NULL,"  /* the kernel's uptime when it decoded the message */
    " sender TEXT NOT NULL,"
    " sender_last4 TEXT NOT NULL,"
    " scts TEXT NOT NULL,"            /* the modem's TP-SCTS: "2026-11-02 06:30:00 +0300" */
    " alphabet INTEGER NOT NULL,"
    " flags INTEGER NOT NULL,"
    " body TEXT NOT NULL,"
    " PRIMARY KEY (boot, seq))";
static const char *const kInsert =
    "INSERT OR REPLACE INTO message (boot, seq, stored_at, received_ms, sender, sender_last4, scts,"
    " alphabet, flags, body) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)";

static volatile sig_atomic_t g_stop;
static char g_boot[32];                         /* this run's id: its start, to the second */
static uint32_t g_seen = 1;                     /* the inbox seq this daemon reads next */

static void
smsdlog(const char *format, ...)
{
	va_list list;

	fprintf(stderr, "vayu_smsd: ");
	va_start(list, format);
	vfprintf(stderr, format, list);
	va_end(list);
	fputc('\n', stderr);
	fflush(stderr);
}

static void
on_signal(int number)
{
	if (number == SIGTERM || number == SIGINT) {
		g_stop = 1;
	}
}

/* Only the last four digits, or "..." for a name or a short address: what a log may carry. */
static void
mask_last4(const char *number, char out[8])
{
	size_t length = number != NULL ? strlen(number) : 0;
	size_t kept = 0;

	out[0] = '.'; out[1] = '.'; out[2] = '.';
	if (length >= 5) {
		for (size_t i = length; i > 0 && kept < 4; i--) {
			if (number[i - 1] < '0' || number[i - 1] > '9') {
				break;
			}
			kept++;
		}
	}
	for (size_t i = 0; i < kept; i++) {
		out[3 + i] = number[length - kept + i];
	}
	out[3 + kept] = 0;
}

/*
 * One message into the history.  The row goes in before the log line is written, so a message the
 * log reports is a message the database has; a row the database refuses is said so, with the
 * reason.
 */
static void
store_message(sqlite3 *database, sqlite3_stmt *insert, const struct vayu_sms_message *message)
{
	char tail[8];
	bool stored = false;

	mask_last4(message->number, tail);
	sqlite3_reset(insert);
	sqlite3_bind_text(insert, 1, g_boot, -1, SQLITE_STATIC);
	sqlite3_bind_int64(insert, 2, (sqlite3_int64)message->seq);
	sqlite3_bind_int64(insert, 3, (sqlite3_int64)time(NULL));
	sqlite3_bind_int64(insert, 4, (sqlite3_int64)message->received_ms);
	sqlite3_bind_text(insert, 5, message->number, (int)message->number_length, SQLITE_STATIC);
	sqlite3_bind_text(insert, 6, tail, -1, SQLITE_STATIC);
	sqlite3_bind_text(insert, 7, message->timestamp, -1, SQLITE_STATIC);
	sqlite3_bind_int(insert, 8, (int)message->alphabet);
	sqlite3_bind_int(insert, 9, (int)message->flags);
	sqlite3_bind_text(insert, 10, message->text, (int)message->text_length, SQLITE_STATIC);
	if (sqlite3_step(insert) == SQLITE_DONE) {
		stored = true;
	} else {
		smsdlog("history: message %u is not written: %s", message->seq, sqlite3_errmsg(database));
	}
	sqlite3_reset(insert);
	smsdlog("message %u from %s, %u bytes, %s%s%s, %s", message->seq, tail, message->text_length,
	    message->alphabet == VAYU_SMS_ALPHABET_UCS2 ? "UCS-2" :
	    message->alphabet == VAYU_SMS_ALPHABET_8BIT ? "8-bit" : "GSM 7-bit",
	    (message->flags & VAYU_SMS_F_JOINED) != 0 ? ", joined parts" :
	    ((message->flags & VAYU_SMS_F_MULTIPART) != 0 ? ", multipart part" : ""),
	    (message->flags & VAYU_SMS_F_TRUNCATED) != 0 ? ", cut at the kernel's buffer" : "",
	    stored ? "in the history" : "NOT in the history");
}

/* The inbox's new messages, from the seq this daemon has not read yet. */
static void
read_inbox(int device, sqlite3 *database, sqlite3_stmt *insert)
{
	struct vayu_sms_count count;

	if (ioctl(device, VAYU_SMS_IOC_COUNT, &count) < 0) {
		smsdlog("count: %s", strerror(errno));
		return;
	}
	if (count.next_seq <= g_seen) {
		return;
	}
	for (uint32_t seq = g_seen; seq < count.next_seq; seq++) {
		struct vayu_sms_get get;

		memset(&get, 0, sizeof(get));
		get.seq = seq;
		if (ioctl(device, VAYU_SMS_IOC_GET, &get) < 0) {
			if (errno != ENOENT) {
				smsdlog("get %u: %s", seq, strerror(errno));
			}
			continue;
		}
		store_message(database, insert, &get.message);
	}
	g_seen = count.next_seq;
}

/* /dev/vayu-sms appears when the kernel's WMS client starts; a missing one is not an error. */
static int
open_device(bool *said)
{
	int device = open(kDevice, O_RDWR);

	if (device < 0) {
		if (!*said) {
			smsdlog("%s is not there yet (%s); one try a second", kDevice, strerror(errno));
			*said = true;
		}
		return -1;
	}
	if (*said) {
		smsdlog("%s appeared", kDevice);
		*said = false;
	}
	return device;
}

int
main(void)
{
	NSFileManager *files = [NSFileManager defaultManager];
	sqlite3 *database = NULL;
	sqlite3_stmt *insert = NULL;
	time_t started = time(NULL);
	bool said_missing = false;
	NSError *error = nil;
	int device = -1;

	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	snprintf(g_boot, sizeof(g_boot), "%ld", (long)started);
	smsdlog("started (%s): %s into %s", g_boot, kDevice, kDatabase);

	if (![files createDirectoryAtPath:[NSString stringWithUTF8String:kDirectory]
	      withIntermediateDirectories:YES attributes:nil error:&error]) {
		smsdlog("%s cannot be made: %s", kDirectory,
		    error != nil ? error.localizedDescription.UTF8String : "no reason given");
		return 1;
	}
	if (sqlite3_open_v2(kDatabase, &database, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) != SQLITE_OK) {
		smsdlog("%s cannot be opened: %s", kDatabase, database != NULL ? sqlite3_errmsg(database) : "no memory");
		if (database != NULL) {
			sqlite3_close(database);
		}
		return 1;
	}
	sqlite3_busy_timeout(database, 2000);
	if (sqlite3_exec(database, kSchema, NULL, NULL, NULL) != SQLITE_OK) {
		smsdlog("the schema is refused: %s", sqlite3_errmsg(database));
		sqlite3_close(database);
		return 1;
	}
	if (sqlite3_prepare_v2(database, kInsert, -1, &insert, NULL) != SQLITE_OK) {
		smsdlog("the insert is refused: %s", sqlite3_errmsg(database));
		sqlite3_close(database);
		return 1;
	}

	@autoreleasepool {
		while (!g_stop) {
			if (device < 0) {
				device = open_device(&said_missing);
			}
			if (device >= 0) {
				read_inbox(device, database, insert);
			}
			sleep(1);
		}
	}
	if (device >= 0) {
		close(device);
	}
	sqlite3_finalize(insert);
	sqlite3_close(database);
	smsdlog("done: %ld s, the history has the messages it saw", (long)(time(NULL) - started));
	return 0;
}
