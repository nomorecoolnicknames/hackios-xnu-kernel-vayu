/*
 * vayu SMS: the control surface between bsd/dev/vayu_sms.c and userland.
 *
 * The kernel keeps a QMI WMS client of the modem (service 0x05) and a small inbox of
 * the messages it has decoded.  /dev/vayu-sms exposes that inbox and the two
 * actions this first stage has: send one short message and delete one stored one.
 * Nothing here talks to CommCenter: the kernel device is the only transport, and a
 * userland tool (work/hackios-vayu/userland/src/sms.c, /redwood/bin/sms) is its
 * first user.
 *
 * Boot-args read by vayu_sms_start():
 *   vayu_sms=0          nothing at all (the default)
 *   vayu_sms=1          the WMS client, /dev/vayu-sms and the inbox
 *   vayu_sms_wait=S     how long to wait for the WMS service (default 30, 1..120)
 *   vayu_sms_routes=1   permit Set Routes 0x0032, and only when Get Routes returns an
 *                       empty table: point-to-point class 0 and 1, UIM storage,
 *                       STORE_AND_NOTIFY.  Default 0: the table is only read.  NV is
 *                       never requested.  An existing table is never rewritten.
 *   vayu_sms_store=N    storage enumerated at startup and by `sms refresh`:
 *                       0 UIM (default), 1 NV
 *   vayu_sms_refresh=S  seconds between automatic List Messages sweeps (default 60,
 *                       0 disables, at least 15 otherwise)
 *   vayu_sms_smsc=0|1   0: Raw Send carries the TPDU and the modem reads EF_SMSC;
 *                       1: the full PDU with a leading 0x00 "default SMSC" byte
 *   vayu_sms_list=0|1|2 0 (default): List with message tag 1 (MT not read), then with
 *                       tag 0 (MT read) when the first is refused; 1: tag 1 only;
 *                       2: tag 0 only.  Read-only; nothing is sent or deleted.
 *   vayu_sms_ims_tlv=N  Raw Send's SMS-on-IMS TLV type: 2 (default, the
 *                       qmi-service-wms.json value), 19 (0x13, the k25 form), 0 (omit)
 *   vayu_sms_format=N   Raw Send's message format byte (default 6, GSM point-to-point)
 *   vayu_sms_send_timeout=S  seconds Raw Send waits for the network's answer
 *                       (default 30, 5..120)
 *   vayu_sms=2          as 1, and every List/Raw Read sweep is dumped
 *   vayu_sms=3          CommCenter owns WMS (the stock path through the baseband bridge,
 *                       vayu_qmux=1): the kernel starts no WMS client of its own -- no
 *                       event report, no route, no ack, no delete, no inbox -- and only
 *                       reads the WMS frames the bridge passes (vayu_sms_wms_observe()),
 *                       for content-free log lines and the STATUS counters.  SEND,
 *                       DELETE and REFRESH answer ENOTSUP.  vayu_sms=1/2 together with
 *                       vayu_qmux=1 is taken as 3 (two WMS clients would both answer a
 *                       transfer route's ack), unless vayu_sms_coexist=1.
 *   vayu_sms_strict=1   /dev/vayu-sms is 0600 root:wheel instead of 0666
 *   vayu_sms_real=0|1   1: the whole SMS path, off by default and 1-in-1 as before at 0 --
 *                       the parts of a concatenated message (UDH 0x00 reference/total/sequence,
 *                       and the 0x08 16-bit form) are joined in the kernel and one whole message
 *                       reaches the inbox; every part owes its ack only after it is in the
 *                       kernel's queue; a text too long for one segment is sent as several
 *                       SMS-SUBMITs with the same reference instead of being refused; and an
 *                       SMS-STATUS-REPORT about a message this device sent is decoded, counted
 *                       and logged (masked) instead of dropped as an unknown MTI; the report is
 *                       matched to the send it is about (TP-MR and destination) so STATUS says
 *                       how many of them came back delivered and how many with an error; a part
 *                       that a sweep reads again is recognised as the same part and neither
 *                       counted twice nor queued twice; the memory-full indication 0x003F is
 *                       decoded (its TLVs by number and length, its effect on the storage kept in
 *                       the STATUS counters) instead of being only named; and a message the UDH
 *                       addresses to an application port (TS 23.040 9.2.3.24.3/.4) keeps its two
 *                       ports, a WAP push (an MMS notification) marked as such.  No flag, no frame
 *                       on the wire and no write differs: every number the modem sees is the one
 *                       the base sends.
 *
 * Privacy: the kernel log masks a sender number to its last four digits, never
 * prints message text or a PDU byte, and never prints an identifier.  The inbox
 * carries the full number and text because that is what the user asked to see; the
 * device is 0666 on a research image.
 *
 * ioctl commands are plain numbers, not _IOWR(): the userland tool is built without
 * the kernel headers and both sides must agree on one value, not on a structure's
 * size.  The structures below are the ABI; their fields are fixed-width and no
 * pointers are passed.
 */
#ifndef _SYS_VAYU_SMS_H_
#define _SYS_VAYU_SMS_H_

#include <stddef.h>
#include <stdint.h>

#define VAYU_SMS_MAGIC          0x534d5331u     /* "SMS1" little-endian */
#define VAYU_SMS_VERSION        4
#define VAYU_SMS_DEVICE         "vayu-sms"

#define VAYU_SMS_NUMBER_MAX     32
#define VAYU_SMS_TEXT_MAX       640
#define VAYU_SMS_TIMESTAMP_MAX  26
#define VAYU_SMS_INBOX          16

/* vayu_sms_message.flags */
#define VAYU_SMS_F_ALPHANUMERIC 0x00000001u     /* the sender is a name, not a number */
#define VAYU_SMS_F_MULTIPART    0x00000002u     /* a UDH concatenation header was present */
#define VAYU_SMS_F_UCS2         0x00000004u     /* DCS said UCS-2 */
#define VAYU_SMS_F_8BIT         0x00000008u     /* DCS said 8-bit data; text is a byte view */
#define VAYU_SMS_F_JOINED       0x00000010u     /* the parts of a longer message, joined here */
#define VAYU_SMS_F_TRUNCATED    0x00000020u     /* the joined text did not fit VAYU_SMS_TEXT_MAX */
#define VAYU_SMS_F_PORT_ADDRESSING 0x00000040u  /* the UDH named application ports (dest_port) */
#define VAYU_SMS_F_WAP_PUSH     0x00000080u     /* vayu_sms_real=1: a WAP push (an MMS notification) */

/*
 * The WAP push port: a message addressed by the UDH to this application port carries a WAP
 * (push) payload, which is how an MMS notification arrives (OMA WAP-235 push, WDP port 2948).
 * With vayu_sms_real=1 such a message is marked VAYU_SMS_F_WAP_PUSH and its ports are kept; the
 * kernel never reads the payload, and the WBXML inside it is parsed by userland/src/sms.c.
 */
#define VAYU_SMS_WAP_PUSH_PORT  2948

/* vayu_sms_message.alphabet */
#define VAYU_SMS_ALPHABET_GSM7  0
#define VAYU_SMS_ALPHABET_8BIT  1
#define VAYU_SMS_ALPHABET_UCS2  2
#define VAYU_SMS_ALPHABET_NONE  0xff

/* QmiWmsMessageTagType, the two the inbox cares for. */
#define VAYU_SMS_TAG_MT_READ      0
#define VAYU_SMS_TAG_MT_NOT_READ  1

/* The state of the WMS client, as `sms status` prints it. */
#define VAYU_SMS_STATE_OFF          0
#define VAYU_SMS_STATE_WAITING      1
#define VAYU_SMS_STATE_CONFIGURING  2
#define VAYU_SMS_STATE_READY        3
#define VAYU_SMS_STATE_FAILED       4
#define VAYU_SMS_STATE_COMMCENTER   5   /* vayu_sms=3: CommCenter is the WMS client; the kernel only watches */

struct vayu_sms_message {
	uint32_t seq;                   /* inbox sequence, never 0; Delete and dedupe key */
	uint32_t storage;               /* QmiWmsStorageType (0 UIM, 1 NV, 0xff unknown) */
	uint32_t index;                 /* memory index inside that storage */
	uint32_t tag;                   /* QmiWmsMessageTagType (0 MT read, 1 MT not read) */
	uint32_t flags;                 /* VAYU_SMS_F_* */
	uint32_t alphabet;              /* VAYU_SMS_ALPHABET_* */
	uint32_t text_length;           /* bytes in text, UTF-8 (or raw 8-bit view) */
	uint32_t number_length;         /* bytes in number */
	uint64_t received_ms;           /* kernel uptime when it was decoded */
	char     timestamp[VAYU_SMS_TIMESTAMP_MAX];  /* "2026-11-02 06:30:00 +0300" from TP-SCTS */
	char     number[VAYU_SMS_NUMBER_MAX];        /* full number, NUL-terminated */
	char     text[VAYU_SMS_TEXT_MAX];            /* UTF-8, NUL-terminated */
	/* appended, so a reader that predates them still reads the fields above at their offsets */
	uint32_t dest_port;             /* UDH application port, 0 when none was carried */
	uint32_t src_port;
};

/*
 * The inbox is read in two steps: COUNT says how many and which seq the next one
 * will get, then GET fetches one message by its seq.  (A whole inbox in one ioctl
 * would exceed IOCPARM_MAX, 8 KiB.)  The tool walks seq 1 .. next_seq-1 and skips
 * the ENOENT answers: at most VAYU_SMS_INBOX of them are there.
 */
struct vayu_sms_count {
	uint32_t count;                 /* messages in the inbox */
	uint32_t capacity;              /* VAYU_SMS_INBOX */
	uint32_t unread;                /* tag == MT_NOT_READ */
	uint32_t next_seq;              /* the seq the next message will get */
};

struct vayu_sms_get {
	uint32_t seq;                   /* in: the seq to fetch */
	struct vayu_sms_message message;/* out */
};

struct vayu_sms_send {
	char     number[VAYU_SMS_NUMBER_MAX];   /* in: digits, optional leading '+' */
	uint32_t text_length;                   /* in: bytes of text, 1..VAYU_SMS_TEXT_MAX-1 */
	uint32_t message_id;                    /* out: QMI message id */
	uint32_t message_reference;             /* out: TP-MR used */
	uint32_t pdu_length;                    /* out: bytes of the SMS-SUBMIT PDUs, all segments */
	uint32_t segments;                      /* out: SMS-SUBMITs sent (vayu_sms_real=1: 1..8) */
	char     text[VAYU_SMS_TEXT_MAX];       /* in: UTF-8 */
};

struct vayu_sms_delete {
	uint32_t seq;                   /* in: the inbox sequence to delete */
};

struct vayu_sms_status {
	uint32_t magic;                 /* VAYU_SMS_MAGIC */
	uint32_t version;               /* VAYU_SMS_VERSION */
	uint32_t size;                  /* sizeof(struct vayu_sms_status) */
	uint32_t state;                 /* VAYU_SMS_STATE_* */
	uint32_t wms_present;
	uint32_t event_report;
	uint32_t routes_known;
	uint32_t routes_written;
	uint32_t routes_allowed;
	uint32_t route_count;
	uint32_t store;                 /* vayu_sms_store */
	uint32_t inbox_count;
	uint32_t received;
	uint32_t sent;
	uint32_t deleted;
	uint32_t dropped;
	uint32_t requests;
	uint32_t failures;
	uint32_t last_result;
	uint32_t last_error;
	uint32_t last_message;
	uint32_t last_gsm_cause;        /* RP cause of the last Raw Send failure, 0xffff none */
	uint32_t last_failure;          /* local errno of the last failed request */
	uint32_t segments_sent;         /* vayu_sms_real=1: SMS-SUBMITs sent, all messages */
	uint32_t parts;                 /* vayu_sms_real=1: parts of longer messages taken in */
	uint32_t joined;                /* vayu_sms_real=1: joined messages put in the inbox */
	uint32_t reports;               /* vayu_sms_real=1: SMS-STATUS-REPORTs decoded */
	uint32_t reports_delivered;     /* vayu_sms_real=1: those whose TP-ST says delivered */
	uint32_t reports_failed;        /* vayu_sms_real=1: those whose TP-ST is an error */
	uint32_t memory_full;           /* vayu_sms_real=1: WMS memory-full indications decoded */
	uint32_t memory_full_active;    /* 1 while the modem says its storage is full */
	uint32_t wap_push;              /* vayu_sms_real=1: messages that came on a WAP push port */
};

/*
 * ioctl numbers, encoded the way XNU's <sys/ioccom.h> does (_IOWR: 0xc0000000,
 * the structure's size in bits 16..28, group in 8..15, number in 0..7).  The
 * macro is written out here so that a userland program built without the kernel
 * headers gets exactly the same numbers; the structures' layouts are the ABI.
 */
#define VAYU_SMS_IOC_NUMBER(group, number, type) \
	((uint32_t)0xc0000000u | (((uint32_t)sizeof(type) & 0x1fffu) << 16) | \
	 ((uint32_t)(group) << 8) | (uint32_t)(number))
#define VAYU_SMS_IOC_COUNT     VAYU_SMS_IOC_NUMBER('S', 1, struct vayu_sms_count)
#define VAYU_SMS_IOC_GET       VAYU_SMS_IOC_NUMBER('S', 2, struct vayu_sms_get)
#define VAYU_SMS_IOC_SEND      VAYU_SMS_IOC_NUMBER('S', 3, struct vayu_sms_send)
#define VAYU_SMS_IOC_DELETE    VAYU_SMS_IOC_NUMBER('S', 4, struct vayu_sms_delete)
#define VAYU_SMS_IOC_STATUS    VAYU_SMS_IOC_NUMBER('S', 5, struct vayu_sms_status)
#define VAYU_SMS_IOC_REFRESH   VAYU_SMS_IOC_NUMBER('S', 6, uint32_t)

#ifdef KERNEL
struct vayu_qrtr;

/*
 * Start the client's thread after the modem's QRTR transport is registered.  It does
 * nothing unless vayu_sms=1.  Returns 0 when the thread is running (or was already),
 * -EBUSY while an earlier stop is still completing, or a negative errno.
 */
int vayu_sms_start(struct vayu_qrtr *q);
/* Ask the thread to stop and wait a bounded time; /dev/vayu-sms stays readable. */
void vayu_sms_stop(void);

/*
 * The baseband bridge's hook: one call per WMS (0x05) QMI message it carries, `qmi` the
 * 7-byte QMI header and its TLVs, direction VAYU_SMS_WMS_AP_TO_MODEM (0) or
 * VAYU_SMS_WMS_MODEM_TO_AP (1).  It reads the frame and returns: no allocation, no sleep,
 * only vayu_sms's own lock, nothing kept from the frame but numbers.  A no-op unless
 * vayu_sms=3 (or 1/2 taken as 3).  Safe to call before vayu_sms_start() and after stop.
 */
void vayu_sms_wms_observe(uint32_t direction, const void *qmi, size_t length);
#endif /* KERNEL */

#endif /* _SYS_VAYU_SMS_H_ */
