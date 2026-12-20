/*
 * vayu voice: the control surface between bsd/dev/vayu_voice.c and userland.
 *
 * The kernel keeps a QMI VOICE client (service 0x09, version 2) of the modem and
 * exposes it as /dev/vayu-voice with a text protocol: one command per line is
 * written, and the lines that answer it -- plus the asynchronous call events --
 * are read back.  Nothing here talks to CommCenter or to IMS; the modem decides
 * whether a call goes over VoLTE (IMS on the modem) or falls back to CSFB, and
 * this client only asks for the call.
 *
 * What the client does by itself (vayu_call=1, the default when the argument is
 * present): it looks the VOICE service up, registers for indications and reports
 * every call it is told about -- an incoming call is an EVENT line and one kernel
 * log line.  It sends no call command at all.
 *
 * Boot-args read by vayu_voice_start() (bsd/dev/vayu_voice.c has their meaning):
 *   vayu_call=0          nothing at all (the default)
 *   vayu_call=1          indications and status only; `dial`, `answer`, `end`,
 *                         `dtmf` are refused
 *   vayu_call=2          the same, and the call commands are allowed from
 *                         /dev/vayu-voice (still subject to vayu_call_dial)
 *   vayu_call_wait=S     how long to wait for the VOICE service (default 30,
 *                         1..120)
 *   vayu_call_dial=1     permit `dial`; without it every dial is refused.  Even
 *                         with it, only the number in vayu_call_allow may be
 *                         dialled.
 *   vayu_call_allow=N    the one number `dial` accepts (digits, at most 32).
 *                         Default: 0500, the operator's free service number the
 *                         owner approved for the outbound test.  There is no way
 *                         to dial anything else from this device.
 *   vayu_call_poll=S     seconds between Get All Call Info sweeps (default 0:
 *                         indications only; 5..3600 otherwise)
 *   vayu_call_ind_all=1  register every indication group, not just the four the
 *                         client needs (default 0)
 *   vayu_call_ind_invert=1  send the Indication Register flags inverted (0 for
 *                         the groups wanted).  A hedge for the one thing that
 *                         cannot be checked offline: whether 1 means "report" or
 *                         "do not report" on this firmware.  Default 0.
 *   vayu_call_dump=1     print the bytes of every indication TLV.  Default 0:
 *                         the log gets the TLV types and lengths only, because a
 *                         value may hold the other party's number.  vayu_call_dump=2
 *                         prints only the call-list TLV 0x01 (id, state, type,
 *                         direction, mode, multipart, als -- never a number), which
 *                         is what says whether the field order is the expected one.
 *   vayu_call_audio=1    the q6voice path of bsd/dev/vayu_audio.c follows the call
 *                         (sys/vayu_audio.h): CONVERSATION asks for it, its end
 *                         takes it down.  The path mode is vayu_voice=2 for an
 *                         LTE/VoIP call and vayu_voice=3 for a CS one; those are
 *                         the *audio* module's flags, not this client's.
 *   vayu_call_auto=1     the client dials by itself, so a run needs no shell on the
 *                         phone: vayu_call_auto_delay seconds (default 30) after the
 *                         Indication Register was accepted it sends Dial Call for
 *                         vayu_call_allow, waits for CONVERSATION, holds it
 *                         vayu_call_auto_end seconds (default 45) and sends End Call.
 *                         Needs vayu_call=2 and vayu_call_dial=1; no other number
 *                         can be dialled.  Every step is logged with the masked tail.
 *   vayu_call_auto_delay=S  seconds after READY before the auto-dial (5..300, 30).
 *   vayu_call_auto_end=S    seconds in CONVERSATION before the auto-end (10..600, 45);
 *                         also the wait for CONVERSATION before a listed call is ended.
 *   vayu_voice_fix=1     the call's audio path (bsd/dev/vayu_audio.c's q6voice path) follows the
 *                         call's whole life instead of one report of CONVERSATION: it is kept while
 *                         any call is in CONVERSATION or HOLD (a multiparty call, a call resumed
 *                         after a hold), it is restarted in the other mode when the modem's call
 *                         moves between VoLTE and CS, and Get All Call Info is polled every 5 s even
 *                         when vayu_call_poll is 0, so a missed indication cannot leave the path up
 *                         or the voice path missing.  It also redacts every digit run of seven
 *                         digits or more -- a caller's number, an IMSI, an ICCID -- from every line
 *                         this client writes to the kernel log, and it keeps the bytes of the
 *                         number-carrying TLVs (0x10, 0x11) out of vayu_call_dump=1's dump.  Its third
 *                         part is the screen hook below.  Default 0: 1-in-1 as before.
 *   vayu_voice_screen=1  with vayu_voice_fix=1 or vayu_voice_real=1: the backlight of the display
 *                         (the one iOS's own driver owns: hakios_display_power, installed by
 *                         vayu_wled=2) is put out while a call is in CONVERSATION and the ear is at
 *                         the phone, and lit again when the ear leaves or the call ends; the display
 *                         beyond the backlight follows (vayu_display_power_state/wake: INTF1's
 *                         timing engine and the touch rate, each behind its own argument).  The
 *                         proximity report comes from vayu_ssc.c's decoded sample
 *                         (vayu_voice_screen_near(), below): this module never reads the sensor
 *                         itself and never writes the PMIC.  Default 0.
 *   vayu_voice_real=1    the whole call, end to end, instead of the reports alone:
 *                         - the call's DSP path (bsd/dev/vayu_audio.c, the q6voice sessions of
 *                           vayu_voice=2|3) is asked for at the FIRST report of a call -- the phone
 *                           ringing, or the outgoing call being set up -- and not only when the modem
 *                           says CONVERSATION, so its bring-up (seconds: MVM, CVS, CVP, the AFE ports)
 *                           runs under the ringing and the first second of speech is not lost; it is
 *                           taken down when the modem lists no call any more.  A call in HOLD keeps
 *                           it, as with vayu_voice_fix=1;
 *                         - the call's route follows the call even without vayu_voice_fix=1: the
 *                           earpiece (TAS2564) when vayu_call_route=1 says a call has a route, and
 *                           back when the call is over;
 *                         - CommCenter's SetVolume on Apple's audio service 0xE1 (vayu_call_bb=1) is
 *                           APPLIED to the call's amplifier: bsd/dev/vayu_audio.c takes the level as
 *                           the call's index (vayu_voice_dvc, 40 = -30 dB) less iOS's own volume
 *                           (hakios_audio_volume(), 2 dB a step), muffled to silence, never above the
 *                           earpiece's own ceiling.  The level the media path had is put back when the
 *                           call's path goes down;
 *                         - the record below: `calls' (one ioctl, VAYU_VOICE_IOC_RECORD) hands the
 *                           modem's calls to a CoreTelephony server as one structure, numbers and all,
 *                           without parsing the text lines, plus whether that call's DSP path is up
 *                           and in which mode.  Without the argument the ioctl is ENOTTY and the
 *                           device is the text protocol it was;
 *                         - with vayu_call_audio=1 the call list is read every 5 s when
 *                           vayu_call_poll=0 (as vayu_voice_fix=1 does), because the path is up from
 *                           the call's first report and a report the modem never sends would leave it
 *                           up; the accepted dial reads the call list at once, so the bring-up starts
 *                           with the ringback instead of at the next indication; and a call that
 *                           moves between VoLTE and CS restarts the path in the other mode;
 *                         - `route earpiece|speaker|headset' (below) switches the call's downlink
 *                           while it is up: the earpiece (TAS2564 at 0x4d), the loudspeaker (TAS2562
 *                           at 0x4c) or the headphones on the 3.5 mm jack (the codec's path, AFE
 *                           0x400c, so vayu_jack>=2).  The record says which one the call is on.  With
 *                           vayu_jack>=3 (the MBHC polls the jack) the call also follows the plug by
 *                           itself: headphones in, the call goes to them; out, back where it was;
 *                         Default 0: none of it, 1-in-1 as before.  It moves no PMIC, no flash and no
 *                         GPIO it did not move already, and it writes to the amplifier only while a
 *                         call's path is up.
 *
 * Privacy: the kernel log never prints a caller's number -- only its last four
 * digits, "...1234" -- and never prints an IMSI, ICCID or IMEI (this client does
 * not ask for any).  The device carries the full number it was told, because the
 * device is what a phone UI reads.  The dialled number is never printed in full
 * in the log either: only the same masked tail.
 *
 * The text protocol (no ioctls: both sides agree on lines, not on struct sizes):
 *
 *   commands (write, '\n'-separated; the reply is queued as 'OK ...'/'ERR ...'):
 *     help                       the command list
 *     status                     one 'OK status ...' line: service, registration,
 *                                counters
 *     calls                      Get All Call Info (0x002f) now; the reply is
 *                                one 'OK calls=N' line followed by N 'CALL ...'
 *                                lines
 *     info <id>                  Get Call Info (0x0023) for that call
 *     answer <id>                Answer Call (0x0022)      [vayu_call=2]
 *     end <id>                   End Call (0x0021)         [vayu_call=2]
 *     dtmf <id> <digits>         Burst DTMF (0x0028)       [vayu_call=2]
 *     dtmfstart <id> <digit>     Start Continuous DTMF (0x0029) [vayu_call=2]
 *     dtmfstop <id>              Stop Continuous DTMF (0x002a)  [vayu_call=2]
 *     flash <id>                 Send Flash (0x0024)       [vayu_call=2]
 *     dial <number>              Dial Call (0x0020)        [vayu_call=2 and
 *                                vayu_call_dial=1, and <number> must equal
 *                                vayu_call_allow]
 *     prox near|far              vayu_voice_fix=1 or vayu_voice_real=1: the ear
 *                                is at the phone / away, as a proximity sensor
 *                                would report it (vayu_voice_screen_near); the
 *                                screen hook is told.  A test that needs no sensor.
 *     route earpiece|speaker|headset
 *                                vayu_voice_real=1 only: the call's downlink on
 *                                the receiver, on the loudspeaker or on the 3.5 mm
 *                                jack (the codec, vayu_jack>=2).  The headphones
 *                                are another AFE leg, so moving to them or away
 *                                from them brings the call's path up again.
 *
 *   events (read; they arrive without a command):
 *     EVENT CALL id=1 state=incoming dir=MT type=voice mode=lte number=...
 *     EVENT INCOMING id=1 number=... mode=lte
 *     EVENT SERVICE present|gone
 *     EVENT READY indications=registered
 *
 *   read() returns whole lines only.  With no line queued it waits up to
 *   VAYU_VOICE_READ_WAIT_MS and then returns EAGAIN, so a reader may poll.
 */
#ifndef _SYS_VAYU_VOICE_H_
#define _SYS_VAYU_VOICE_H_

#include <stdint.h>

#define VAYU_VOICE_DEVICE                "vayu-voice"
#define VAYU_VOICE_MAGIC                 0x564f4931u     /* "VOI1" */

#define VAYU_VOICE_NUMBER_MAX            33      /* 32 digits and the zero */
#define VAYU_VOICE_DIGITS_MAX            33      /* one Burst DTMF request's digits */
#define VAYU_VOICE_CALLS                 8       /* calls in one report */
#define VAYU_VOICE_LINE_MAX              192     /* one protocol line, zero included */
#define VAYU_VOICE_LINES                 32      /* lines queued for the reader */
#define VAYU_VOICE_COMMAND_MAX           160     /* one write() of commands */
#define VAYU_VOICE_READ_WAIT_MS          3000    /* then EAGAIN */

/* QmiVoiceCallState (libqmi qmi-enums-voice.h, values confirmed from libqmi 1.32.2). */
enum {
	VAYU_VOICE_STATE_UNKNOWN = 0x00,
	VAYU_VOICE_STATE_ORIGINATION = 0x01,
	VAYU_VOICE_STATE_INCOMING = 0x02,
	VAYU_VOICE_STATE_CONVERSATION = 0x03,
	VAYU_VOICE_STATE_CC_IN_PROGRESS = 0x04,
	VAYU_VOICE_STATE_ALERTING = 0x05,
	VAYU_VOICE_STATE_HOLD = 0x06,
	VAYU_VOICE_STATE_WAITING = 0x07,
	VAYU_VOICE_STATE_DISCONNECTING = 0x08,
	VAYU_VOICE_STATE_END = 0x09,
	VAYU_VOICE_STATE_SETUP = 0x0a,
};

/* QmiVoiceCallType. */
enum {
	VAYU_VOICE_TYPE_VOICE = 0x00,
	VAYU_VOICE_TYPE_VOICE_IP = 0x02,
	VAYU_VOICE_TYPE_OTAPA = 0x06,
	VAYU_VOICE_TYPE_NON_STD_OTASP = 0x08,
	VAYU_VOICE_TYPE_EMERGENCY = 0x09,
	VAYU_VOICE_TYPE_SUPS = 0x0a,
};

/* QmiVoiceCallDirection. */
enum {
	VAYU_VOICE_DIRECTION_UNKNOWN = 0x00,
	VAYU_VOICE_DIRECTION_MO = 0x01,
	VAYU_VOICE_DIRECTION_MT = 0x02,
};

/* QmiVoiceCallMode. */
enum {
	VAYU_VOICE_MODE_UNKNOWN = 0x00,
	VAYU_VOICE_MODE_CDMA = 0x01,
	VAYU_VOICE_MODE_GSM = 0x02,
	VAYU_VOICE_MODE_UMTS = 0x03,
	VAYU_VOICE_MODE_LTE = 0x04,
};

/* What the client is doing (the `status` line's service= field). */
enum {
	VAYU_VOICE_OFF = 0,
	VAYU_VOICE_WAITING = 1,         /* no VOICE service yet */
	VAYU_VOICE_CONFIGURING = 2,     /* the service is there, the register is in flight */
	VAYU_VOICE_READY = 3,           /* indications registered */
	VAYU_VOICE_FAILED = 4,          /* the register was refused */
};

struct vayu_voice_call {
	uint8_t id;
	uint8_t state;
	uint8_t type;
	uint8_t direction;
	uint8_t mode;
	uint8_t multipart;
	uint8_t als;
	uint8_t entry_size;                     /* 7 or 8: the layout that decoded */
	char number[VAYU_VOICE_NUMBER_MAX];     /* digits as the modem sent them; "" if unknown */
};

struct vayu_voice_calls {
	uint32_t count;
	struct vayu_voice_call call[VAYU_VOICE_CALLS];
};

/* A snapshot for `status`; no pointers, so the reader may take it as it is. */
struct vayu_voice_status {
	uint32_t magic;
	uint32_t version;
	uint32_t size;
	uint32_t state;
	uint32_t present;                       /* the VOICE service is there */
	uint32_t registered;                    /* Indication Register was accepted */
	uint32_t indications;                   /* datagrams the modem sent us */
	uint32_t unknown_indications;           /* ... whose shape we did not know */
	uint32_t calls;                         /* calls in the last report */
	uint32_t incoming;                      /* incoming calls seen */
	uint32_t requests;
	uint32_t failures;
	uint32_t dial_allowed;                  /* vayu_call_dial=1 */
	uint32_t commands_allowed;              /* vayu_call=2 */
	uint32_t last_result;
	uint32_t last_error;
	uint32_t last_message;
};

/*
 * vayu_voice_real=1: the modem's calls as one record.  A CoreTelephony server (ctshimd's
 * com.apple.commcenter.coretelephony.xpc) needs a call's state, its direction and its number as
 * fields, not as a line to parse, and it needs them without a write() to the device -- so the same
 * facts the EVENT lines carry are also one struct, read with ioctl(VAYU_VOICE_IOC_RECORD).  The
 * record is a copy of what the last report said: `generation' grows each time a report arrives, so
 * a reader can tell two reports with the same calls apart, and `received_ms' is that report's
 * uptime.  `active' is a call in CONVERSATION (the fact the screen hook and a UI care about most);
 * `audio', `path' and `route' say whether the call's q6voice path (bsd/dev/vayu_audio.c) is up, in
 * which mode and on which route -- the difference between a call whose state is known and one whose
 * audio flows to something.
 */
#define VAYU_VOICE_RECORD_MAGIC         0x564f4932u     /* "VOI2" */
#define VAYU_VOICE_RECORD_VERSION       2               /* 2: `route' (the owner's, VAYU_VOICE_ROUTE_*) */

struct vayu_voice_record {
	uint32_t magic;                         /* VAYU_VOICE_RECORD_MAGIC */
	uint32_t version;                       /* VAYU_VOICE_RECORD_VERSION */
	uint32_t size;                          /* sizeof(struct vayu_voice_record) */
	uint32_t generation;                    /* reports seen since the client started */
	uint32_t active;                        /* a call is in CONVERSATION */
	uint32_t registered;                    /* Indication Register was accepted */
	uint32_t calls;                         /* entries in call[] */
	uint32_t service;                       /* VAYU_VOICE_* */
	uint32_t audio;                         /* the call's DSP path is up (vayu_call_audio=1) */
	uint32_t path;                          /* that path's mode: 2 VoLTE/VoIP, 3 CS, 0 none */
	uint32_t route;                         /* the call's route: VAYU_VOICE_ROUTE_*, 0 none yet */
	uint64_t received_ms;                   /* the report's uptime, milliseconds */
	struct vayu_voice_call call[VAYU_VOICE_CALLS];
};

/*
 * The ioctl number, encoded the way XNU's <sys/ioccom.h> does (_IOWR: 0xc0000000, the structure's
 * size in bits 16..28, the group in 8..15, the number in 0..7).  The macro is written out here, as
 * in sys/vayu_sms.h, so that a userland program built without the kernel headers gets exactly the
 * same number; the structure's layout is the ABI.
 */
#define VAYU_VOICE_IOC_NUMBER(group, number, type) \
	((uint32_t)0xc0000000u | (((uint32_t)sizeof(type) & 0x1fffu) << 16) | \
	 ((uint32_t)(group) << 8) | (uint32_t)(number))
#define VAYU_VOICE_IOC_RECORD           VAYU_VOICE_IOC_NUMBER('V', 1, struct vayu_voice_record)

/*
 * The call's route, as the owner sets it (`route earpiece|speaker|headset' on /dev/vayu-voice) with
 * vayu_voice_real=1: bsd/dev/vayu_audio.c switches it.  The earpiece and the loudspeaker are the two
 * amplifiers of the one MI2S port; the headphones are the codec's own path on AFE 0x400c, so a call
 * moves between those two kinds of route by taking its path down and bringing it up on the other
 * leg.  With vayu_jack>=3 (the MBHC polls the jack) the call also follows the plug by itself.
 */
#define VAYU_VOICE_ROUTE_NONE           0       /* no route decided yet (the record's field) */
#define VAYU_VOICE_ROUTE_EARPIECE       1       /* TAS2564 at 0x4d, the receiver */
#define VAYU_VOICE_ROUTE_SPEAKER        2       /* TAS2562 at 0x4c, the loudspeaker */
#define VAYU_VOICE_ROUTE_HEADSET        3       /* the 3.5 mm jack, the codec's path (AFE 0x400c) */

/*
 * The screen at the ear: the hook a proximity sensor drives (vayu_voice_screen=1 with
 * vayu_voice_fix=1 or vayu_voice_real=1; bsd/dev/vayu_voice.c has the why).  Only this client knows
 * both facts the decision needs -- a call is in CONVERSATION, and the owner's ear is at the phone --
 * so it keeps them and tells a listener.
 *
 * The sensor's side (bsd/dev/vayu_ssc.c, where a proximity sample is decoded) reports a sample with
 * vayu_voice_screen_near(1) (near) or vayu_voice_screen_near(0) (far) as it arrives; this module
 * asks for nothing of the SLPI itself, so the sample is only there while the sensors DSP's
 * proximity stream runs (vayu_slpi/vayu_ssc, level 6).  The listener is called with both facts, from
 * a thread call, never from the QRTR indication thread and never with a lock of this module held: it
 * may sleep, and it may be the one that puts the backlight out.  A listener registered while both
 * arguments are 0 is remembered but never called, and a report that arrives with no listener costs
 * one log line and nothing else.
 */
typedef void (*vayu_voice_screen_t)(int in_call, int near);

#ifdef KERNEL
void vayu_voice_screen_register(vayu_voice_screen_t listener);
void vayu_voice_screen_near(int near);          /* 1: the ear is at the phone, 0: away */
int  vayu_voice_call_active(void);              /* 1: a call is in CONVERSATION (vayu_voice_fix|real) */
#endif

#endif /* _SYS_VAYU_VOICE_H_ */
