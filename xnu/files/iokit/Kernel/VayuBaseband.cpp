/*
 * VayuBaseband: the two IOKit services iOS's CommCenter looks for on the cellular
 * path, as far as it takes to keep the process alive -- no PCIe, no firmware, no
 * DMA, no QMI.  Behind boot-arg vayu_bb=1 (services are there; every method says
 * kIOReturnNotReady), vayu_bb=2 (the same, but methods answer success with
 * zeros, for an A/B against a caller that treats a failure as fatal), or
 * vayu_bb=3 (plausible answers read out of the 16.5 client: no reset, manager
 * started/stopped echoed back, valid self-identify, baseband booted; see the
 * table above VayuBBUserClient::externalMethod and REPORT.md section 1), or
 * vayu_bb=4 (mode 3 plus the asynchronous half: after the first AppleBaseband
 * user client opens, the baseband state is walked Not Booted -> Resetting ->
 * Booting -> Booted -> IsReady, each step is sent to every IOGeneralInterest
 * client of the AppleBaseband service with IOService::messageClients(), and
 * sel 26 reports the current value; see REPORT.md section 2 of the bb4 run).
 *
 * What CommCenter asks for, and where that was read from (docs/research/
 * VAYU_APPLE_BASEBAND_ABI.md has the addresses and the full tables):
 *
 *   AppleIPAppender  -- ApplePDPHelper.framework, ApplePDPHelperInterface::init():
 *                       IOServiceMatching("AppleIPAppender"), then
 *                       IOServiceOpen(service, mach_task_self(), 0, &connect),
 *                       then an IOGeneralInterest notification.  The user client
 *                       methods are IOConnectCallMethod selectors 0..0x13 (PDP
 *                       contexts, traffic-class flows, dedicated bearers).
 *
 *   AppleBaseband    -- libTelephonyBasebandDynamic.dylib registers
 *                       IOServiceAddMatchingNotification("AppleBaseband",
 *                       "IOServiceMatched", ...), then opens type 0.  Its methods
 *                       are scalar selectors 0..42 (reset, power, mux, baseband
 *                       state/property, coredump, timesync, SPMI).
 *
 * The kext these belong to is com.apple.driver.AppleBasebandPCI; the service
 * CommCenter matches is the AppleBaseband nub under it, not the PCI driver.
 * Both are here, as is AppleBasebandPCIControl, the name libPCITransport probes
 * before it decides which transport variant to use.
 *
 * Everything is a stub: the methods log and return an error (or zeros), and
 * nothing here talks to the modem.  The first milestone is only that CommCenter
 * stays alive; data needs the QMI client in the vayu-cell work.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOReturn.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <IOKit/IOLocks.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/lock.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include "../../bsd/sys/vayu_qmux.h"     /* not an exported header: vayu_abb=2 shares its record and calls */

/* 0: off; 1: services present, methods refuse; 2: services present, methods answer zeros;
 * 3: plausible answers (see the table in externalMethod). */
static uint32_t gVayuBBMode;

/*
 * vayu_bb_extra=1: also publish AppleConvergedIPCBBControl, the second name
 * libPCITransport::probeVariant() asks about (docs/research/VAYU_APPLE_BASEBAND_ABI.md
 * section 3).  Off by default: a service that is there and cannot answer makes the
 * probe choose a variant that is not implemented, where an absent service lets it
 * fall to the other one.  One variable per run.
 */
static uint32_t gVayuBBExtra;

/*
 * Mode 3 state.  The AppleBaseband user client is a set of setters and getters over one
 * driver-side state word, and the 16.5 caller reads several of them back:
 *
 *   sel 22 (manager started/stopped) stores 1 for Started and 0 for Stopped, and
 *   sel 23 (get manager state) must return that same word -- libTelephonyBasebandDynamic
 *   only writes its out-parameter when the call succeeds (0x1e9a4a1b8..0x1e9a4a1c8),
 *   so an error there is "unknown manager state", not "stopped".
 *
 *   sel 26 (get baseband state) returns one scalar that ABM maps to its own
 *   abm::BasebandBootState*.  The numeric enum lives in the Apple kext and was not
 *   recovered.  The strings in libBasebandManager name the states in this order:
 *   Reset, Not Booted, Resetting, Booting, Booted, IsReady, Boot Error, Dead,
 *   Shutting Down, Shutdown (REPORT.md section 2, HYPOTHESIS).  The default is 4
 *   ("Booted" in that order) and vayu_bb_bbstate=N overrides it, so a run can sweep
 *   the value without a new kernel.
 *
 *   sel 27 (set baseband state) is expected to be the driver telling itself the state;
 *   it is remembered and reported back by sel 26.
 */
static uint32_t gVayuBBBasebandState = 4;       /* mode 3/4: value sel 26 reports */
static uint32_t gVayuBBManagerState;            /* mode 3: last value set by sel 22 */
static uint32_t gVayuBBSelfIdentify;            /* mode 3: number of 64-byte self-identifies seen */
static char     gVayuBBSelfIdentifyText[64];    /* mode 3: the last one, printable only */

/*
 * Mode 4: the asynchronous half.
 *
 * The 16.5 client does not poll the baseband state while it waits for the modem: it
 * registers an IOKit general-interest notification on the "AppleBaseband" service
 * (IOServiceAddInterestNotification with "IOGeneralInterest", libTelephonyBasebandDynamic
 * 0x1e9a4938c, callback 0x1e9a49448) and reacts to the message types the kext sends with
 * IOService::messageClients().  The values that have a consumer in 16.5 are:
 *
 *   0xE3FF8000  "baseband reset detected"   ResetDetection 0x1b7f40dd0..0x1b7f40e88
 *                                           ("Baseband state: reset detected");
 *                                           CommCenter 0x100439cd0..0x100439d04
 *   0xE3FF8001  "baseband alive detected"   same sites ("#I baseband alive detected")
 *   0xE3FF8007  "wake asserted"             libTelephonyBasebandDynamic 0x1e9a49470..0x1e9a494a4
 *   0xE3FF800D  "coredump ready"            libTelephonyBasebandDynamic 0x1e9a494d4..0x1e9a49508
 *
 * Messages with any other type are delivered to the block registered by
 * TelephonyBasebandRegisterForReset and ignored by both consumers, so mode 4 sends
 * 0xE3FF8002 (= 0xE3FF8000 + state 2 "Booting") and 0xE3FF8004 (+ state 4 "IsReady") only
 * to make the transition visible in a client that logs the raw type.  The payload is the
 * abm::BasebandState value, four bytes.
 *
 * The state numbers are the ones from libBasebandManager itself, not a guess: the
 * "boot state changing %s -> %s" table in BootModule::changeState_sync (0x1b7eda1a0,
 * table 0x1d90f1420) is indexed by the value directly, and BootModule::boot_sync indexes
 * the same names with state-2 (0x1b7ee5a90, table 0x1d90f14f8).  The first entry of the
 * direct table is "Not Booted", so:
 *
 *   0 Not Booted, 1 Resetting, 2 Booting, 3 Booted, 4 IsReady, 5 Boot Error,
 *   6 Dead, 7 Shutting Down, 8 Shutdown.
 *
 * That also matches the code: boot_sync sets 2 ("Booting") before it powers the modem
 * (0x1b7ee5aac, `mov w1,#2`), the boot-success path sets 3 ("Booted") at 0x1b7eea150,
 * and finishInitialization turns 3 into 4 when it logs "Baseband state: transport is
 * ready" (0x1b7ee2634..0x1b7ee2684).
 */
#define VAYU_BB_MSG_RESET   0xE3FF8000u
#define VAYU_BB_MSG_ALIVE   0xE3FF8001u

static uint32_t gVayuBBEventDelayMs = 5000;     /* mode 4: wait after the first client opens */
static uint32_t gVayuBBEventsStarted;           /* mode 4: the walk is started once */
static uint32_t gVayuBBAliveMs;                 /* mode 4: repeat 0xE3FF8001 every N ms (0 = off) */
static uint32_t gVayuBBStateTarget = 4;         /* mode 4: last state of the walk */

/* Per-selector call counters, printed as a one-line summary every VAYU_BB_SUMMARY_EVERY
 * calls.  The point is the tail of a run: which selectors were new, and how often the
 * reset/recovery loop came back.  Two tables because the PDP interface has its own set. */
#define VAYU_BB_SEL_MAX 64
#define VAYU_BB_PDP_MAX 32
#define VAYU_BB_SUMMARY_EVERY 24
static uint32_t gVayuBBSelCount[VAYU_BB_SEL_MAX];
static uint32_t gVayuBBPdpCount[VAYU_BB_PDP_MAX];
static uint32_t gVayuBBSelCalls;
static uint32_t gVayuBBPdpCalls;

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/*
 * The msgbuf is a ring: with msgbuf=1048576 the boot half of a twenty-minute run is
 * overwritten before anyone reads it, and the first lines lost are exactly the ones this
 * stub exists to produce ("stubs up", which user client was opened, the first selector).
 * The run on 2026-11-04 15:23 lost all of them that way; only a single selector line
 * survived at kernel t=160.
 *
 * So every line this file prints is also appended here, and the tail is readable as
 * kern.vayu_bb_trace at any time:
 *
 *     sysctl kern.vayu_bb_trace
 *
 * Text only, and only what the stub itself says: class names, selector numbers, counts and
 * the scalar arguments the caller passed. No payload of any kind, and this file never sees
 * a QMI message in the first place.
 */
#define VAYU_BB_TRACE_SIZE 32768
#define VAYU_BB_BOOT_SIZE  16384

static char vayu_bb_trace_buf[VAYU_BB_TRACE_SIZE];
/* The boot ring never forgets.  The tail ring above keeps the last 32 KB, which is the
 * right thing for a long run; the first 16 KB are the only copy of "stubs up", "which
 * user client opened" and the first selector, and msgbuf overwrites them long before the
 * log is read.  This buffer stops appending when full, so those lines survive any msgbuf
 * setting and any run length.  Read it as sysctl kern.vayu_bb_boot. */
static char vayu_bb_boot_buf[VAYU_BB_BOOT_SIZE];
static size_t vayu_bb_boot_used;

/* One-line state for a dumper job: open counts and selector counts.  Rebuilt after every
 * call (a few thousand in a run), so a reader always sees the latest summary. */
static char vayu_bb_summary_buf[640];

static LCK_GRP_DECLARE(vayu_bb_trace_lck_grp, "vayu-bb-trace");
static LCK_MTX_DECLARE(vayu_bb_trace_lock, &vayu_bb_trace_lck_grp);

SYSCTL_STRING(_kern, OID_AUTO, vayu_bb_trace, CTLFLAG_RD, vayu_bb_trace_buf,
    sizeof(vayu_bb_trace_buf), "VayuBaseband stub trace (IOLog lines, tail kept)");
SYSCTL_STRING(_kern, OID_AUTO, vayu_bb_boot, CTLFLAG_RD, vayu_bb_boot_buf,
    sizeof(vayu_bb_boot_buf), "VayuBaseband stub trace (the first 16 KB, never overwritten)");
SYSCTL_STRING(_kern, OID_AUTO, vayu_bb_summary, CTLFLAG_RD, vayu_bb_summary_buf,
    sizeof(vayu_bb_summary_buf), "VayuBaseband stub summary (open and selector counts)");

static void
vayu_bb_say(const char *format, ...) __printflike(1, 2);

/* One formatted line: IOLog (as before) plus the ring.  The lock is held only for the
 * copy; IOLog is called outside it so a slow console cannot stall another user client. */
static void
vayu_bb_say(const char *format, ...)
{
	char line[256];
	va_list list;
	size_t used, length;
	int written;

	va_start(list, format);
	written = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	if (written < 0) {
		return;
	}
	IOLog("%s", line);

	length = strlen(line);
	if (length == 0) {
		return;
	}
	if (length >= VAYU_BB_TRACE_SIZE) {
		length = VAYU_BB_TRACE_SIZE - 1;
	}

	lck_mtx_lock(&vayu_bb_trace_lock);
	used = strlen(vayu_bb_trace_buf);
	if (used + length + 1 > VAYU_BB_TRACE_SIZE) {
		/* Keep the tail: drop the older half before appending. */
		size_t keep = VAYU_BB_TRACE_SIZE / 2;
		if (used > keep) {
			memmove(vayu_bb_trace_buf, vayu_bb_trace_buf + (used - keep), keep);
			used = keep;
			vayu_bb_trace_buf[used] = 0;
		}
		if (used + length + 1 > VAYU_BB_TRACE_SIZE) {
			length = VAYU_BB_TRACE_SIZE - 1 - used;
		}
	}
	memcpy(vayu_bb_trace_buf + used, line, length);
	vayu_bb_trace_buf[used + length] = 0;

	/* The first-16-KB ring: append while there is room, then stop for good. */
	if (vayu_bb_boot_used + length + 1 <= VAYU_BB_BOOT_SIZE) {
		memcpy(vayu_bb_boot_buf + vayu_bb_boot_used, line, length);
		vayu_bb_boot_used += length;
		vayu_bb_boot_buf[vayu_bb_boot_used] = 0;
	}
	lck_mtx_unlock(&vayu_bb_trace_lock);
}

/* Open counters: [0] AppleBaseband, [1] AppleIPAppender, [2] PCI control,
 * [3] PCI data interface.  Declared here because vayu_bb_say/summary use them and the
 * user client start() below increments them. */
static uint32_t gVayuBBOpenCount[4];

/* Build the one-line summary that a root job can read as kern.vayu_bb_summary.  It is
 * deliberately narrow: open counts, call totals, the two state words and a compact list
 * of the selectors that were actually used.  No payload, no identifiers. */
static void
vayu_bb_refresh_summary(void)
{
	char line[sizeof(vayu_bb_summary_buf)];
	size_t used;
	int written;

	written = snprintf(line, sizeof(line),
	    "opens bb=%u pdp=%u pci=%u iface=%u; calls bb=%u pdp=%u; state=%u mgr=%u; sel:",
	    (unsigned) gVayuBBOpenCount[0], (unsigned) gVayuBBOpenCount[1],
	    (unsigned) gVayuBBOpenCount[2], (unsigned) gVayuBBOpenCount[3],
	    (unsigned) gVayuBBSelCalls, (unsigned) gVayuBBPdpCalls,
	    (unsigned) gVayuBBBasebandState, (unsigned) gVayuBBManagerState);
	if (written <= 0) {
		return;
	}
	used = (size_t) written;

	for (uint32_t i = 0; i < VAYU_BB_SEL_MAX && used + 12 < sizeof(line); i++) {
		if (gVayuBBSelCount[i] == 0) {
			continue;
		}
		written = snprintf(line + used, sizeof(line) - used, " %u=%u", (unsigned) i,
		    (unsigned) gVayuBBSelCount[i]);
		if (written <= 0) {
			break;
		}
		used += (size_t) written;
	}
	for (uint32_t i = 0; i < VAYU_BB_PDP_MAX && used + 12 < sizeof(line); i++) {
		if (gVayuBBPdpCount[i] == 0) {
			continue;
		}
		written = snprintf(line + used, sizeof(line) - used, " p%u=%u", (unsigned) i,
		    (unsigned) gVayuBBPdpCount[i]);
		if (written <= 0) {
			break;
		}
		used += (size_t) written;
	}
	lck_mtx_lock(&vayu_bb_trace_lock);
	strlcpy(vayu_bb_summary_buf, line, sizeof(vayu_bb_summary_buf));
	lck_mtx_unlock(&vayu_bb_trace_lock);
}

/* Mode 4/5: defined with the rest of the event code, after the services exist. */
static void vayu_bb_start_events(void);
static const char * vayu_bb_state_name(uint32_t state);

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/*
 * The selector names are the strings the callers pass to IOConnectCallMethod as
 * their second argument ("get baseband state", "Enable QoS header prepend", ...).
 * They are not part of the ABI -- the selector is -- but a log line that says
 * "selector 26" without a name is not much use when the next run is being read.
 */
static const char *
vayu_bb_selector_name(uint32_t selector)
{
	switch (selector) {
	case 0:  return "reset modem";
	case 1:  return "power on/off";
	case 2:  return "mux on/off";
	case 3:  return "get reset";
	case 6:  return "powercycle modem";
	case 8:  return "usb on/off";
	case 10: return "assert/deassert device wake";
	case 11: return "get pmuext on";
	case 15: return "self-identify";
	case 16: return "get diag ready";
	case 17: return "get efs-erase done";
	case 18: return "get reset request";
	case 19: return "coredump on/off";
	case 20: return "timesync";
	case 22: return "manager started/stopped";
	case 23: return "get manager state";
	case 25: return "charger desense on/off";
	case 26: return "get baseband state";
	case 27: return "set baseband state";
	case 28: return "get baseband property";
	case 29: return "set baseband property";
	case 32: return "clear frequency list";
	case 35: return "reset SPMI";
	case 42: return "get coredump ready status";
	default: return NULL;
	}
}

static const char *
vayu_pdp_selector_name(uint32_t selector)
{
	switch (selector) {
	case 0:  return "add flow (traffic class -> flow id)";
	case 1:  return "remove flow";
	case 2:  return "get flow for traffic class";
	case 3:  return "enable QoS header prepend";
	case 4:  return "set dormancy";
	case 5:  return "get dormancy time";
	case 6:  return "get sleep time adjustment";
	case 7:  return "get status";
	case 8:  return "set link quality metric";
	case 9:  return "restart dormancy check";
	case 10: return "copy wake buffer";
	case 11: return "report link throughput";
	case 12: return "get open ports (extension)";
	case 13: return "enable low-power PDP throttle";
	case 14: return "activate low-power PDP throttle";
	case 15: return "get low-power PDP throttle stats";
	case 16: return "block PDP traffic";
	case 17: return "enable metadata trailer";
	case 18: return "get keepalive offload frames";
	case 19: return "notify dedicated bearer";
	default: return NULL;
	}
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class VayuBBService;

class VayuBBUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(VayuBBUserClient);

protected:
	uint32_t fKind;                 /* 0: AppleBaseband, 1: AppleIPAppender, 2: PCI control */
	UInt32   fType;
	task_t   fTask;
	uint32_t fChannelPlus1;         /* vayu_abb: 1 + the channel of an AppleBasebandPCIInterface; 0 none */

public:
	void setKind(uint32_t kind) { fKind = kind; }
	void setChannel(uint32_t channelPlus1) { fChannelPlus1 = channelPlus1; }
	/* vayu_abb: IOUserClient::sendAsyncResult64 is protected; the channel code completes with it. */
	static IOReturn abbSend(OSAsyncReference64 reference, IOReturn result, io_user_reference_t * values,
	    UInt32 count) { return sendAsyncResult64(reference, result, values, count); }
	IOReturn abbMethod(uint32_t selector, IOExternalMethodArguments * args);

	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type,
	    OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	/* Mode 4: the 16.5 baseband client does not call this (it uses
	 * IOServiceAddInterestNotification on the service instead), but the call exists in
	 * the IOKit ABI and "accept the port" is cheaper than a surprise. */
	virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type,
	    io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;

	/* Mode 5: complete an IOConnectCallAsync* call now (see the definition). */
	static void asyncDone(IOExternalMethodArguments * args, uint64_t value, bool hasValue);
};

OSDefineMetaClassAndStructors(VayuBBUserClient, IOUserClient);

static void vayu_bb_zero_descriptor(IOMemoryDescriptor * descriptor, IOByteCount bytes);

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/*
 * vayu_abb=1|2 (c-cell, default 0; needs vayu_bb=3..5): the channel ABI of AppleBasebandPCIInterface
 * that libIOABP/libPCITransport speak, so the stock CommCenter's ABM can use QMI without a shim.
 *
 * What the stub had: one AppleBasebandPCIInterface with no ABPInterfaceProtocol, whose writeAsync said
 * "accepted" and threw the bytes away and whose readAsync returned 0 bytes at once -- no QMI ever
 * crossed it. ABM finds a channel with IOServiceMatching("AppleBasebandPCIInterface") plus
 * ABPInterfaceProtocol = <name>, opens it (type 0), calls selector 0 (open), then 2 (write) and 3
 * (read) with an async reference; a read completes when the channel has a frame for it, not before.
 * The channel names, selectors and their shapes are the ones UniXNU QcomBaseband / ios-sweet
 * xnu/patches/0184 (BSD-2-Clause, from Trogdor-ipadOS) read out of libIOABP/libPCITransport
 * (coachz_bb_channels.h); this is our own implementation of that interface, not their code.
 *
 *   vayu_abb=1  one AppleBasebandPCIInterface per channel ("pbl", "sahara", "diag", "qmux1", "qmux2",
 *               ...), matched on ABPInterfaceProtocol; open/close, write (counted, dropped), read
 *               (pending until close or abort: no channel has data), the other selectors answered the
 *               way a quiet channel would. Nothing reaches the modem. The log shows which channels ABM
 *               opens and with which shapes.
 *   vayu_abb=2  the same, and qmux1/qmux2 are the user of the QMux bridge (bsd/dev/vayu_qmux.c,
 *               needs vayu_qmux=1; /dev/vayu-qmux is then EBUSY): a write is one QMux frame
 *               (I/F type 1, length, flags, service, client, QMI) handed to vayu_qmux_kern_write(); what
 *               comes back (the local control service, refusals, 0xE1/0xE2 with their own boot-args,
 *               modem responses and indications) is queued on the channel whose client it is and
 *               completes a pending read. Frames written before the bridge is up (the modem starts
 *               after CommCenter) are kept, 32 at most, and sent once it is.
 * pbl/sahara get no SAHARA device end here: with vayu_bb=5 the baseband is presented as booted, and a
 * boot loader dialogue on them would show in the log as writes on those channels.
 */
#define VAYU_ABB_FRAME_MAX      VAYU_QMUX_MAX_PAYLOAD
#define VAYU_ABB_QUEUE          32      /* frames waiting for a read, per channel */
#define VAYU_ABB_READS          8       /* reads waiting for a frame, per channel */
#define VAYU_ABB_BACKLOG        32      /* qmux frames written before the bridge was up */
#define VAYU_ABB_CLIENTS        64      /* (service, client) -> channel */
#define VAYU_ABB_COOKIE         0xab00000000000000ull

static const char * const gVayuABBNames[] = {
	"pbl", "sahara", "diag", "refs", "qmux1", "qmux2", "rom", "boot", "ari", "trace", "at", "dpl",
	"mediactl", "vcom", "gnss", "qdss", "virtual_timesync", "boot_logger",
};
#define VAYU_ABB_CHANNELS       (sizeof(gVayuABBNames) / sizeof(gVayuABBNames[0]))
#define VAYU_ABB_QMUX1          4
#define VAYU_ABB_QMUX2          5

struct vayu_abb_frame {
	uint32_t len;
	uint8_t * data;
};

struct vayu_abb_read {
	OSAsyncReference64 reference;
	IOMemoryDescriptor * memory;    /* retained and prepared; the caller's buffer */
	uint32_t len;
	void * owner;
};

struct vayu_abb_channel {
	struct vayu_abb_frame frames[VAYU_ABB_QUEUE];
	uint32_t head, count;
	struct vayu_abb_read reads[VAYU_ABB_READS];
	uint32_t waiting;
	void * owner;
	uint32_t opens, writes, written_bytes, delivered, dropped, seen_selectors;
};

static uint32_t gVayuABB;
static IOLock * gVayuABBLock;
static thread_call_t gVayuABBCall;
static struct vayu_abb_channel gVayuABBChan[VAYU_ABB_CHANNELS];
/* vayu_abb=2: the bridge side. */
static bool gVayuABBAttached;           /* vayu_qmux_kern_open() succeeded */
struct vayu_abb_kept {
	uint32_t channel, len;
	uint8_t * data;
};
static struct vayu_abb_kept gVayuABBBacklog[VAYU_ABB_BACKLOG];
static uint32_t gVayuABBBacklogCount, gVayuABBBacklogDropped;
static struct { uint8_t used, service, client, channel; } gVayuABBOwner[VAYU_ABB_CLIENTS];
static uint32_t gVayuABBRecords, gVayuABBUnrouted, gVayuABBStatus;

static bool
vayu_abb_is_qmux(uint32_t channel)
{
	return channel == VAYU_ABB_QMUX1 || channel == VAYU_ABB_QMUX2;
}

/* (service, client) is the channel's from now on. Lock held. */
static void
vayu_abb_own_locked(uint8_t service, uint8_t client, uint32_t channel)
{
	uint32_t free_slot = VAYU_ABB_CLIENTS;

	for (uint32_t i = 0; i < VAYU_ABB_CLIENTS; i++) {
		if (gVayuABBOwner[i].used && gVayuABBOwner[i].service == service && gVayuABBOwner[i].client == client) {
			gVayuABBOwner[i].channel = (uint8_t) channel;
			return;
		}
		if (!gVayuABBOwner[i].used && free_slot == VAYU_ABB_CLIENTS) {
			free_slot = i;
		}
	}
	if (free_slot < VAYU_ABB_CLIENTS) {
		gVayuABBOwner[free_slot].used = 1;
		gVayuABBOwner[free_slot].service = service;
		gVayuABBOwner[free_slot].client = client;
		gVayuABBOwner[free_slot].channel = (uint8_t) channel;
	}
}

/* The qmux channel a record from the bridge belongs to: the cookie of the frame it answers, else its
 * client's channel, else qmux1. Lock held. */
static uint32_t
vayu_abb_route_locked(const struct vayu_qmux_hdr * hdr)
{
	if ((hdr->vm_cookie & 0xff00000000000000ull) == VAYU_ABB_COOKIE &&
	    vayu_abb_is_qmux((uint32_t) (hdr->vm_cookie & 0xff))) {
		return (uint32_t) (hdr->vm_cookie & 0xff);
	}
	for (uint32_t i = 0; i < VAYU_ABB_CLIENTS; i++) {
		if (gVayuABBOwner[i].used && gVayuABBOwner[i].service == hdr->vm_service &&
		    gVayuABBOwner[i].client == hdr->vm_client) {
			return gVayuABBOwner[i].channel;
		}
	}
	gVayuABBUnrouted++;
	return VAYU_ABB_QMUX1;
}

/* A frame for the channel's reader. Lock held; the completion runs on the thread call. */
static void
vayu_abb_push_locked(uint32_t channel, const uint8_t * data, uint32_t len)
{
	struct vayu_abb_channel * ch = &gVayuABBChan[channel];
	uint8_t * copy;

	if (len == 0 || len > VAYU_ABB_FRAME_MAX || ch->count == VAYU_ABB_QUEUE ||
	    (copy = (uint8_t *) IOMallocData(len)) == NULL) {
		ch->dropped++;
		return;
	}
	memcpy(copy, data, len);
	ch->frames[(ch->head + ch->count++) % VAYU_ABB_QUEUE] = { len, copy };
	ch->delivered++;
	if (ch->waiting != 0 && gVayuABBCall != NULL) {
		thread_call_enter(gVayuABBCall);
	}
}

/* End one read: the frame (or nothing) into the caller's buffer, then the async result. No lock. */
static void
vayu_abb_finish(struct vayu_abb_read * read, IOReturn result, const uint8_t * data, uint32_t len)
{
	io_user_reference_t value[1] = { 0 };

	if (data != NULL && read->memory != NULL) {
		uint32_t n = len < read->len ? len : read->len;

		value[0] = read->memory->writeBytes(0, data, n);
		if (len > read->len) {
			result = kIOReturnOverrun;
		}
	}
	if (read->memory != NULL) {
		read->memory->complete();
		read->memory->release();
		read->memory = NULL;
	}
	VayuBBUserClient::abbSend(read->reference, result, value, 1);
}

/* The thread call: every channel that has both a frame and a waiting read. */
static void
vayu_abb_complete(thread_call_param_t, thread_call_param_t)
{
	for (;;) {
		struct vayu_abb_read read;
		struct vayu_abb_frame frame = { 0, NULL };
		bool found = false;

		IOLockLock(gVayuABBLock);
		for (uint32_t c = 0; c < VAYU_ABB_CHANNELS && !found; c++) {
			struct vayu_abb_channel * ch = &gVayuABBChan[c];

			if (ch->waiting == 0 || ch->count == 0) {
				continue;
			}
			read = ch->reads[0];
			ch->waiting--;
			memmove(&ch->reads[0], &ch->reads[1], ch->waiting * sizeof(ch->reads[0]));
			frame = ch->frames[ch->head];
			ch->head = (ch->head + 1) % VAYU_ABB_QUEUE;
			ch->count--;
			found = true;
		}
		IOLockUnlock(gVayuABBLock);
		if (!found) {
			return;
		}
		vayu_abb_finish(&read, kIOReturnSuccess, frame.data, frame.len);
		IOFreeData(frame.data, frame.len);
	}
}

/* Every read of `owner` (all of them when NULL) on the channel ends with `result`. */
static void
vayu_abb_abort(uint32_t channel, void * owner, IOReturn result)
{
	struct vayu_abb_read ended[VAYU_ABB_READS];
	uint32_t n = 0;
	struct vayu_abb_channel * ch = &gVayuABBChan[channel];

	IOLockLock(gVayuABBLock);
	for (uint32_t i = 0; i < ch->waiting;) {
		if (owner == NULL || ch->reads[i].owner == owner) {
			ended[n++] = ch->reads[i];
			ch->waiting--;
			memmove(&ch->reads[i], &ch->reads[i + 1], (ch->waiting - i) * sizeof(ch->reads[0]));
		} else {
			i++;
		}
	}
	IOLockUnlock(gVayuABBLock);
	for (uint32_t i = 0; i < n; i++) {
		vayu_abb_finish(&ended[i], result, NULL, 0);
	}
}

/* One frame written on a channel (copied in already). */
static void
vayu_abb_written(uint32_t channel, const uint8_t * data, uint32_t len)
{
	struct vayu_abb_channel * ch = &gVayuABBChan[channel];
	bool send = false;
	uint32_t first;

	IOLockLock(gVayuABBLock);
	first = ch->writes++;
	ch->written_bytes += len;
	if (vayu_abb_is_qmux(channel) && len >= 6 && data[0] == 0x01 && data[4] != 0x00) {
		vayu_abb_own_locked(data[4], data[5], channel);     /* I/F 1, length, flags, service, client */
	}
	if (gVayuABB == 2 && vayu_abb_is_qmux(channel)) {
		if (gVayuABBAttached) {
			send = true;
		} else if (gVayuABBBacklogCount < VAYU_ABB_BACKLOG) {
			uint8_t * copy = (uint8_t *) IOMallocData(len);

			if (copy != NULL) {
				memcpy(copy, data, len);
				gVayuABBBacklog[gVayuABBBacklogCount].channel = channel;
				gVayuABBBacklog[gVayuABBBacklogCount].len = len;
				gVayuABBBacklog[gVayuABBBacklogCount].data = copy;
				gVayuABBBacklogCount++;
			} else {
				gVayuABBBacklogDropped++;
			}
		} else {
			gVayuABBBacklogDropped++;
		}
	}
	IOLockUnlock(gVayuABBLock);
	if (first == 0) {
		vayu_bb_say("VayuBaseband: abb: first write on %s, %u bytes%s\n", gVayuABBNames[channel], len,
		    !vayu_abb_is_qmux(channel) ? " (nothing behind this channel)" : gVayuABB == 1 ?
		    " (vayu_abb=1: not sent)" : send ? "" : " (kept until the QMux bridge is up)");
	}
	if (send) {
		int error = vayu_qmux_kern_write(data, len, VAYU_ABB_COOKIE | channel);

		if (error != 0) {
			vayu_bb_say("VayuBaseband: abb: %s: the bridge refused a frame (%d)\n", gVayuABBNames[channel], error);
		}
	}
}

/* A GET_CLIENT_ID answer (control service, message 0x22, TLV 0x01 = service, client) gives the
 * client to the channel that asked. Lock held. */
static void
vayu_abb_note_ctl_locked(const uint8_t * frame, size_t len, uint32_t channel)
{
	/* I/F 1 | length 2 | flags | service 0 | client | CTL: flags, txn 1, message 2, length 2 | TLVs */
	size_t at = 12;

	if (len < 12 || frame[0] != 0x01 || frame[4] != 0x00 || (frame[8] | frame[9] << 8) != 0x0022) {
		return;
	}
	while (at + 3 <= len) {
		uint8_t type = frame[at];
		uint16_t size = (uint16_t) (frame[at + 1] | frame[at + 2] << 8);

		if (at + 3 + size > len) {
			return;
		}
		if (type == 0x01 && size >= 2) {
			vayu_abb_own_locked(frame[at + 3], frame[at + 4], channel);
			return;
		}
		at += 3 + (size_t) size;
	}
}

/* vayu_abb=2: attach to the bridge once a qmux channel is open, pump what comes back, give the bridge
 * back when both qmux channels are closed. */
static void
vayu_abb_thread(void *, wait_result_t)
{
	static uint8_t frame[VAYU_ABB_FRAME_MAX];
	uint64_t refused_said = 0;

	for (;;) {
		bool wanted;

		IOLockLock(gVayuABBLock);
		wanted = gVayuABBChan[VAYU_ABB_QMUX1].owner != NULL || gVayuABBChan[VAYU_ABB_QMUX2].owner != NULL;
		IOLockUnlock(gVayuABBLock);
		if (!gVayuABBAttached) {
			int error;

			if (!wanted) {
				IOSleep(200);
				continue;
			}
			error = vayu_qmux_kern_open();
			if (error != 0) {
				if (refused_said++ % 60 == 0) {
					vayu_bb_say("VayuBaseband: abb: the QMux bridge is not ours yet (%d: %s); qmux frames "
					    "are kept\n", error, error == ENXIO ? "vayu_qmux=1 not up yet" :
					    error == EBUSY ? "/dev/vayu-qmux is open" : "error");
				}
				IOSleep(500);
				continue;
			}
			/* The kept frames first, in order; "attached" only once none is left, so a write that
			 * comes meanwhile is kept behind them instead of overtaking them. */
			uint32_t sent = 0, dropped;
			for (;;) {
				uint32_t count;
				struct vayu_abb_kept batch[VAYU_ABB_BACKLOG];

				IOLockLock(gVayuABBLock);
				count = gVayuABBBacklogCount;
				dropped = gVayuABBBacklogDropped;
				if (count == 0) {
					gVayuABBAttached = true;
					IOLockUnlock(gVayuABBLock);
					break;
				}
				memcpy(batch, gVayuABBBacklog, count * sizeof(batch[0]));
				gVayuABBBacklogCount = 0;
				IOLockUnlock(gVayuABBLock);
				for (uint32_t i = 0; i < count; i++) {
					(void) vayu_qmux_kern_write(batch[i].data, batch[i].len, VAYU_ABB_COOKIE | batch[i].channel);
					IOFreeData(batch[i].data, batch[i].len);
				}
				sent += count;
			}
			vayu_bb_say("VayuBaseband: abb: the QMux bridge is the qmux channels' now; %u kept frame(s) sent, "
			    "%u lost\n", sent, dropped);
			continue;
		}
		if (!wanted) {
			vayu_qmux_kern_close();
			IOLockLock(gVayuABBLock);
			gVayuABBAttached = false;
			memset(gVayuABBOwner, 0, sizeof(gVayuABBOwner));
			IOLockUnlock(gVayuABBLock);
			vayu_bb_say("VayuBaseband: abb: both qmux channels closed; the QMux bridge is given back "
			    "(its clients are released)\n");
			continue;
		}
		struct vayu_qmux_hdr hdr;
		size_t len = 0;
		int error = vayu_qmux_kern_read(&hdr, frame, sizeof(frame), &len, 200);

		if (error == ETIMEDOUT || error == EMSGSIZE) {
			continue;
		}
		if (error != 0) {
			/* The bridge stopped under us (the modem went down): start over. */
			IOLockLock(gVayuABBLock);
			gVayuABBAttached = false;
			memset(gVayuABBOwner, 0, sizeof(gVayuABBOwner));
			IOLockUnlock(gVayuABBLock);
			vayu_bb_say("VayuBaseband: abb: the QMux bridge went away (%d)\n", error);
			continue;
		}
		IOLockLock(gVayuABBLock);
		gVayuABBRecords++;
		if (hdr.vm_kind != VAYU_QMUX_KIND_FRAME || len == 0) {
			gVayuABBStatus++;       /* a status record has no wire form on a channel */
		} else {
			uint32_t channel = vayu_abb_route_locked(&hdr);

			vayu_abb_note_ctl_locked(frame, len, channel);
			vayu_abb_push_locked(channel, frame, (uint32_t) len);
		}
		IOLockUnlock(gVayuABBLock);
	}
}

/* The user memory of a write: async (address, length scalars), an out-of-line or an inline structure. */
static uint8_t *
vayu_abb_copy_in(task_t task, IOExternalMethodArguments * args, uint32_t * len)
{
	uint8_t * copy = NULL;
	IOMemoryDescriptor * memory = NULL;
	bool ok = false;

	*len = 0;
	if (args->structureInputDescriptor != NULL) {
		memory = args->structureInputDescriptor;
		memory->retain();
	} else if (args->structureInput != NULL && args->structureInputSize != 0) {
		*len = args->structureInputSize;
		if (*len > VAYU_ABB_FRAME_MAX || (copy = (uint8_t *) IOMallocData(*len)) == NULL) {
			return NULL;
		}
		memcpy(copy, args->structureInput, *len);
		return copy;
	} else if (args->scalarInputCount >= 2 && args->scalarInput[1] != 0 &&
	    args->scalarInput[1] <= VAYU_ABB_FRAME_MAX) {
		memory = IOMemoryDescriptor::withAddressRange(args->scalarInput[0], args->scalarInput[1],
		    kIODirectionOut, task);
	}
	if (memory == NULL) {
		return NULL;
	}
	*len = (uint32_t) memory->getLength();
	if (*len != 0 && *len <= VAYU_ABB_FRAME_MAX && (copy = (uint8_t *) IOMallocData(*len)) != NULL &&
	    memory->prepare() == kIOReturnSuccess) {
		ok = memory->readBytes(0, copy, *len) == *len;
		memory->complete();
	}
	memory->release();
	if (!ok && copy != NULL) {
		IOFreeData(copy, *len);
		copy = NULL;
	}
	return copy;
}

static bool
vayu_abb_async(IOExternalMethodArguments * args)
{
	return args->asyncWakePort != MACH_PORT_NULL && args->asyncReference != NULL && args->asyncReferenceCount != 0;
}

static void
vayu_abb_reference(IOExternalMethodArguments * args, OSAsyncReference64 reference)
{
	uint32_t n = args->asyncReferenceCount < kOSAsyncRef64Count ? args->asyncReferenceCount : kOSAsyncRef64Count;

	bzero(reference, sizeof(OSAsyncReference64));
	memcpy(reference, args->asyncReference, n * sizeof(io_user_reference_t));
}

static void
vayu_abb_reply(IOExternalMethodArguments * args, IOReturn result, uint32_t count, uint64_t a, uint64_t b)
{
	OSAsyncReference64 reference;
	io_user_reference_t values[2] = { a, b };

	vayu_abb_reference(args, reference);
	VayuBBUserClient::abbSend(reference, result, values, count);
}

static void vayu_abb_client_gone(uint32_t channel, void * owner);

/* The AppleBasebandPCIInterface user client of one channel (vayu_abb). */
IOReturn
VayuBBUserClient::abbMethod(uint32_t selector, IOExternalMethodArguments * args)
{
	uint32_t channel = fChannelPlus1 - 1;
	struct vayu_abb_channel * ch = &gVayuABBChan[channel];
	const char * name = gVayuABBNames[channel];

	if (selector < 32 && !(OSBitOrAtomic(1u << selector, &ch->seen_selectors) & (1u << selector))) {
		vayu_bb_say("VayuBaseband: abb: %s: first selector %u (scalars in %u, struct in %u%s, struct out %u%s, "
		    "async %s)\n", name, selector, (unsigned) args->scalarInputCount, (unsigned) args->structureInputSize,
		    args->structureInputDescriptor != NULL ? " +ool" : "", (unsigned) args->structureOutputSize,
		    args->structureOutputDescriptor != NULL ? " +ool" : "", vayu_abb_async(args) ? "yes" : "no");
	}
	switch (selector) {
	case 0: {       /* open */
		IOReturn result = kIOReturnSuccess;
		uint32_t opens = 0;

		IOLockLock(gVayuABBLock);
		if (ch->owner != NULL && ch->owner != this) {
			result = kIOReturnExclusiveAccess;
		} else {
			ch->owner = this;
			opens = ++ch->opens;
		}
		IOLockUnlock(gVayuABBLock);
		vayu_bb_say("VayuBaseband: abb: %s open%s (%u)\n", name, result == kIOReturnSuccess ? "" :
		    ": REFUSED, another client has it", opens);
		return result;
	}
	case 1:         /* close */
		vayu_abb_client_gone(channel, this);
		vayu_bb_say("VayuBaseband: abb: %s closed (%u write(s), %u frame(s) delivered, %u dropped)\n", name,
		    ch->writes, ch->delivered, ch->dropped);
		return kIOReturnSuccess;
	case 2: {       /* write */
		uint32_t len = 0;
		uint8_t * copy = vayu_abb_copy_in(fTask, args, &len);

		if (copy == NULL) {
			return kIOReturnBadArgument;
		}
		vayu_abb_written(channel, copy, len);
		IOFreeData(copy, len);
		if (vayu_abb_async(args)) {
			vayu_abb_reply(args, kIOReturnSuccess, 1, len, 0);
		}
		args->scalarOutputCount = 0;
		return kIOReturnSuccess;
	}
	case 3: {       /* read */
		struct vayu_abb_read r;
		bool queued, ready;

		if (!vayu_abb_async(args)) {
			/* Not seen from libIOABP: its reads are async. Nothing to give now. */
			args->structureOutputSize = 0;
			return kIOReturnNotReady;
		}
		bzero(&r, sizeof(r));
		vayu_abb_reference(args, r.reference);
		r.owner = this;
		if (args->structureOutputDescriptor != NULL) {
			r.memory = args->structureOutputDescriptor;
			r.memory->retain();
		} else if (args->scalarInputCount >= 2 && args->scalarInput[1] != 0) {
			r.memory = IOMemoryDescriptor::withAddressRange(args->scalarInput[0], args->scalarInput[1],
			    kIODirectionIn, fTask);
		}
		if (r.memory == NULL || r.memory->prepare() != kIOReturnSuccess) {
			OSSafeReleaseNULL(r.memory);
			return kIOReturnBadArgument;
		}
		r.len = (uint32_t) r.memory->getLength();
		IOLockLock(gVayuABBLock);
		queued = ch->waiting < VAYU_ABB_READS;
		if (queued) {
			ch->reads[ch->waiting++] = r;
		}
		ready = queued && ch->count != 0;
		IOLockUnlock(gVayuABBLock);
		if (!queued) {
			r.memory->complete();
			r.memory->release();
			return kIOReturnNoResources;
		}
		if (ready) {
			thread_call_enter(gVayuABBCall);
		}
		args->scalarOutputCount = 0;
		return kIOReturnSuccess;
	}
	case 4:         /* sendImage: the modem runs already; the image is dropped */
		vayu_bb_say("VayuBaseband: abb: %s sendImage of %llu bytes dropped\n", name,
		    (unsigned long long) (args->scalarInputCount > 1 ? args->scalarInput[1] : 0));
		if (vayu_abb_async(args)) {
			vayu_abb_reply(args, kIOReturnSuccess, 2, args->scalarInputCount > 1 ? args->scalarInput[1] : 0, 0);
		}
		return kIOReturnSuccess;
	case 5:         /* readRegister: zeros (no boot ROM behind this) */
		if (args->structureOutput != NULL && args->structureOutputSize != 0) {
			bzero(args->structureOutput, args->structureOutputSize);
		} else if (args->structureOutputDescriptor != NULL) {
			vayu_bb_zero_descriptor(args->structureOutputDescriptor, args->structureOutputDescriptor->getLength());
		}
		return kIOReturnSuccess;
	case 6:         /* abortChannel: the pending reads end */
		vayu_abb_abort(channel, this, kIOReturnAborted);
		if (vayu_abb_async(args)) {
			vayu_abb_reply(args, kIOReturnSuccess, 0, 0, 0);
		}
		return kIOReturnSuccess;
	case 7:         /* startChannel */
	case 9:         /* mapMemory: nothing here reads it */
	case 10:        /* unmapMemory */
	case 12:        /* deregisterTimeEvent */
		if (vayu_abb_async(args)) {
			vayu_abb_reply(args, kIOReturnSuccess, 0, 0, 0);
		}
		return kIOReturnSuccess;
	case 11:        /* registerTimeEvent: none is ever sent */
		return kIOReturnSuccess;
	default:        /* 8 timeSync: no time base behind a channel */
		return kIOReturnUnsupported;
	}
}

/* The client went (close, or its task died): its reads end, the channel is free again, and what was
 * queued for it goes (a new ABM must not read the answers of the old one). */
static void
vayu_abb_client_gone(uint32_t channel, void * owner)
{
	struct vayu_abb_channel * ch = &gVayuABBChan[channel];

	vayu_abb_abort(channel, owner, kIOReturnAborted);
	IOLockLock(gVayuABBLock);
	if (ch->owner == owner) {
		ch->owner = NULL;
		while (ch->count != 0) {
			IOFreeData(ch->frames[ch->head].data, ch->frames[ch->head].len);
			ch->head = (ch->head + 1) % VAYU_ABB_QUEUE;
			ch->count--;
		}
	}
	IOLockUnlock(gVayuABBLock);
}

bool
VayuBBUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	fTask = owningTask;
	fType = type;
	return true;
}

bool
VayuBBUserClient::start(IOService * provider)
{
	if (!IOUserClient::start(provider)) {
		return false;
	}
	vayu_bb_say("VayuBaseband: %s opened (type 0x%x, mode %u: %s)\n",
	    getMetaClass()->getClassName(), (unsigned) fType, gVayuBBMode,
	    gVayuBBMode == 5 ? "answered as already booted; state events and the durable trace (vayu_bb=5)" :
	    (gVayuBBMode == 4 ? "answers plausible success and sends state events (vayu_bb=4)" :
	    (gVayuBBMode == 3 ? "answers plausible success (vayu_bb=3)" :
	    (gVayuBBMode == 2 ? "answers success with zeros" : "answers kIOReturnNotReady"))));

	if (fKind < 4) {
		gVayuBBOpenCount[fKind]++;
	}
	vayu_bb_refresh_summary();

	if (gVayuBBMode >= 4 && fKind == 0) {
		/* First controller client: the kext would have a listener for its events
		 * from now on.  The walk itself is idempotent and time-delayed. */
		vayu_bb_start_events();
	}
	return true;
}

IOReturn
VayuBBUserClient::registerNotificationPort(mach_port_t port, UInt32 type,
    io_user_reference_t refCon)
{
	vayu_bb_say("VayuBaseband: %s registerNotificationPort(type %u, port 0x%llx, ref %llu) "
	    "accepted (events are delivered through IOGeneralInterest)\n",
	    getMetaClass()->getClassName(), (unsigned) type,
	    (unsigned long long)(uintptr_t) port, (unsigned long long) refCon);
	return kIOReturnSuccess;
}

IOReturn
VayuBBUserClient::clientClose(void)
{
	if (fChannelPlus1 != 0) {
		vayu_abb_client_gone(fChannelPlus1 - 1, this);
	}
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
VayuBBUserClient::free(void)
{
	IOUserClient::free();
}

/*
 * Helpers for the mode-3 answers.  The counts in IOExternalMethodArguments are capacities on
 * the way in and must be rewritten to the number of items actually produced on the way out.
 */
static void
vayu_bb_scalar_out(IOExternalMethodArguments * args, uint64_t value)
{
	if (args->scalarOutput != NULL && args->scalarOutputCount > 0) {
		args->scalarOutput[0] = value;
		args->scalarOutputCount = 1;
	} else {
		args->scalarOutputCount = 0;
	}
}

static void
vayu_bb_struct_out_zero(IOExternalMethodArguments * args, uint32_t bytes)
{
	if (args->structureOutput != NULL && args->structureOutputSize >= bytes) {
		bzero(args->structureOutput, bytes);
		args->structureOutputSize = bytes;
	} else {
		args->structureOutputSize = 0;
	}
}

/* Mode 5: zero-fill an out-of-line output buffer.  libIOABP's readAsync passes the user
 * buffer this way; a stub that refuses the descriptor makes the transport look broken, so
 * fill it with zeros and let the caller move on.  Nothing is read from the modem here. */
static void
vayu_bb_zero_descriptor(IOMemoryDescriptor * descriptor, IOByteCount bytes)
{
	char zeros[512];
	IOByteCount offset = 0;

	if (descriptor == NULL || bytes == 0) {
		return;
	}
	bzero(zeros, sizeof(zeros));
	while (offset < bytes) {
		IOByteCount chunk = bytes - offset;

		if (chunk > sizeof(zeros)) {
			chunk = sizeof(zeros);
		}
		if (descriptor->writeBytes(offset, zeros, chunk) != chunk) {
			break;
		}
		offset += chunk;
	}
}

/* Mode 5: finish an IOConnectCallAsync* call now.  libIOABP's readAsync/writeAsync are
 * asynchronous; without a result the client's callback never fires and the transport
 * open times out.  One scalar (bytes, or 0 for "no data yet") is what its callback reads.
 * A member function because IOUserClient::sendAsyncResult64 is protected. */
void
VayuBBUserClient::asyncDone(IOExternalMethodArguments * args, uint64_t value, bool hasValue)
{
	if (args->asyncReference == NULL || args->asyncReferenceCount < 2) {
		return;
	}
	sendAsyncResult64((io_user_reference_t *) args->asyncReference, kIOReturnSuccess,
	    hasValue ? &value : NULL, hasValue ? 1 : 0);
}

/* Which property ids ABM asks for is not reversed; every one answers 0 ("not set"), which is
 * what a driver with no NVRAM-backed baseband properties would say.  Logged so the next run
 * shows the ids. */
static uint64_t
vayu_bb_baseband_property(uint64_t property_id)
{
	(void) property_id;
	return 0;
}

/* Called for every method while mode 3 is on.  Keeps the per-selector counters and prints a
 * one-line summary every VAYU_BB_SUMMARY_EVERY calls: the tail of a long run is easier to read
 * than a thousand identical selector lines. */
static void
vayu_bb_note_call(uint32_t kind, uint32_t selector)
{
	uint32_t * table;
	uint32_t * calls;
	uint32_t limit;
	uint32_t total;

	if (kind == 1) {
		table = gVayuBBPdpCount;
		calls = &gVayuBBPdpCalls;
		limit = VAYU_BB_PDP_MAX;
	} else {
		table = gVayuBBSelCount;
		calls = &gVayuBBSelCalls;
		limit = VAYU_BB_SEL_MAX;
	}
	if (selector < limit) {
		table[selector]++;
	}
	total = ++(*calls);
	if (total % VAYU_BB_SUMMARY_EVERY != 0) {
		return;
	}

	char line[256];
	size_t used = 0;
	int written;

	written = snprintf(line, sizeof(line), "VayuBaseband: %s summary after %u:",
	    kind == 1 ? "PDP" : "BB", (unsigned) total);
	if (written > 0) {
		used = (size_t) written;
	}
	for (uint32_t i = 0; i < limit && used + 12 < sizeof(line); i++) {
		if (table[i] == 0) {
			continue;
		}
		written = snprintf(line + used, sizeof(line) - used, " %u=%u", (unsigned) i,
		    (unsigned) table[i]);
		if (written <= 0) {
			break;
		}
		used += (size_t) written;
	}
	vayu_bb_say("%s\n", line);
	vayu_bb_refresh_summary();
}

IOReturn
VayuBBUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	const char * name;
	const char * who;
	uint32_t mode = gVayuBBMode;

	if (fKind == 3 && fChannelPlus1 != 0) {
		return abbMethod(selector, args);       /* vayu_abb: one channel of the libIOABP interface */
	}
	if (fKind == 1) {
		name = vayu_pdp_selector_name(selector);
		who = "ApplePDPHelperInterface";
	} else if (fKind == 2) {
		/* The PCI control interface's selectors were not reversed; they are logged by
		 * number and answered success in mode 5. */
		name = NULL;
		who = "AppleBasebandPCIControlClient";
	} else if (fKind == 3) {
		/* libIOABP's data class (AppleBasebandPCIInterface): selectors 2 and 3 are
		 * writeAsync/readAsync, the rest are the channel and memory calls. */
		name = NULL;
		who = "AppleBasebandPCIInterfaceClient";
	} else {
		name = vayu_bb_selector_name(selector);
		who = "AppleBasebandUserClient";
	}

	/*
	 * The scalar arguments are part of the question: "get baseband property" carries a
	 * property id in scalarInput[0], and a bare count does not say which one was asked.
	 * PDP selectors 8 and 9 are mapped now (set link quality metric, restart dormancy
	 * check) -- they were read out of ApplePDPHelper: 0x1f230eea0 and 0x1f230ee80 in
	 * REPORT.md section 1.3; the 16.5 caller in the 1054b trace used exactly those two.
	 */
	const char * label = name != NULL ? name : "unknown";

	vayu_bb_say("VayuBaseband: %s selector %u (%s): scalars in %u, struct in %u, "
	    "scalars out %u, struct out %u%s (in %llu %llu %llu %llu)\n",
	    who, (unsigned) selector, label,
	    (unsigned) args->scalarInputCount, (unsigned) args->structureInputSize,
	    (unsigned) args->scalarOutputCount, (unsigned) args->structureOutputSize,
	    args->structureOutputDescriptor != NULL ? " (out-of-line output)" : "",
	    (unsigned long long) (args->scalarInput != NULL && args->scalarInputCount > 0 ?
	    args->scalarInput[0] : 0),
	    (unsigned long long) (args->scalarInput != NULL && args->scalarInputCount > 1 ?
	    args->scalarInput[1] : 0),
	    (unsigned long long) (args->scalarInput != NULL && args->scalarInputCount > 2 ?
	    args->scalarInput[2] : 0),
	    (unsigned long long) (args->scalarInput != NULL && args->scalarInputCount > 3 ?
	    args->scalarInput[3] : 0));

	if (name == NULL && fKind != 2 && fKind != 3) {
		/* Not one of the selectors the 16.5 caller was seen to use. */
		args->scalarOutputCount = 0;
		args->structureOutputSize = 0;
		return kIOReturnUnsupported;
	}
	if (mode >= 3) {
		vayu_bb_note_call(fKind, selector);
	}
	if (mode != 2 && mode != 3 && mode != 4 && mode != 5) {
		/* The stub knows the request (or, for the PCI control, does not) and has no hardware. */
		args->scalarOutputCount = 0;
		args->structureOutputSize = 0;
		return name != NULL ? kIOReturnNotReady : kIOReturnUnsupported;
	}

	/*
	 * Modes 2 and 3: a well-formed answer.  Out-of-line output is not touched -- no caller
	 * seen in 16.5 asks for one of these structures out of line, and writing a user's
	 * memory descriptor from a stub is not worth the code until one does.
	 *
	 * Mode 5 does touch it: libIOABP's data class passes readAsync's destination there,
	 * and the transport only needs the call to complete.  Zeros, never modem data.
	 */
	if (args->structureOutputDescriptor != NULL) {
		if (mode == 5 && (fKind == 2 || fKind == 3)) {
			vayu_bb_zero_descriptor(args->structureOutputDescriptor,
			    args->structureOutputDescriptorSize);
			args->scalarOutputCount = 0;
			args->structureOutputSize = 0;
			vayu_bb_say("VayuBaseband: %s selector %u: out-of-line output %llu bytes "
			    "zero-filled (mode 5)\n", who, (unsigned) selector,
			    (unsigned long long) args->structureOutputDescriptorSize);
			if (fKind == 3) {
				/* This is how libIOABP posts readAsync (buf/size in the
				 * descriptor).  Do not complete it at once: see the note in
				 * the data-class block below. */
				if (selector == 3 && args->asyncReference != NULL) {
					IOSleep(10);
				}
				asyncDone(args, 0, true);
			}
			return kIOReturnSuccess;
		}
		args->scalarOutputCount = 0;
		args->structureOutputSize = 0;
		return kIOReturnUnsupported;
	}

	uint64_t in0 = (args->scalarInput != NULL && args->scalarInputCount > 0) ?
	    args->scalarInput[0] : 0;
	uint64_t in1 = (args->scalarInput != NULL && args->scalarInputCount > 1) ?
	    args->scalarInput[1] : 0;

	if (mode == 2) {
		if (args->scalarOutput != NULL && args->scalarOutputCount != 0) {
			bzero(args->scalarOutput,
			    (size_t) args->scalarOutputCount * sizeof(uint64_t));
		}
		if (args->structureOutput != NULL && args->structureOutputSize != 0) {
			bzero(args->structureOutput, args->structureOutputSize);
		}
		return kIOReturnSuccess;
	}

	/*
	 * Mode 3: the plausible answers.  Everything here is read out of the 16.5 callers; the
	 * addresses are in REPORT.md section 1 and in VAYU_APPLE_BASEBAND_ABI.md.
	 *
	 *  - sel 3 (get reset): libTelephonyBasebandDynamic 0x1e9a49250..0x1e9a49264 makes
	 *    "a reset happened" = (!call_ok) || (value != 0).  Success + 0 is the only answer
	 *    that says "no reset"; kIOReturnNotReady itself was being read as a reset in the
	 *    1054b trace and is what produced the powercycle/recovery loop.
	 *  - sel 15 (self-identify): 64-byte struct input, a C string "<process>:
	 *    TelephonyBaseband" (0x1e9a482bc..0x1e9a48308).  A failure is only logged by the
	 *    client, so this is about the trace, not about staying alive.  The string is
	 *    copied here and printed (printable bytes only) -- it names the process that
	 *    opened the controller.
	 *  - sel 22/23: 1 = Started, 0 = Stopped; sel 23 returns the last value set.
	 *  - sel 26/27: the baseband boot state scalar; 27 remembers, 26 reports.
	 *  - sel 16/17: "diag ready" and "efs-erase done" answer 1: a booted baseband would
	 *    have both.  HYPOTHESIS for 16 -- ABM may use it only as a hint.
	 *  - sel 28: property id in scalarInput[0], value 0 for every id (see above).
	 *  - sel 20 (timesync): echoes the caller's value; the shape is scalar in/out.
	 *  - PDP sel 6 (get sleep time adjustment): 8-byte mach_timespec, zero is a valid
	 *    "no adjustment"; sel 17 (enable metadata trailer) answers 1 = enabled.
	 *  - PCI control: selectors 0..12 are the libIOABP control/data calls (open, close,
	 *    write, read, sendImage, readRegister, abortChannel, startChannel, timeSync,
	 *    mapMemory, unmapMemory, registerTimeEvent, deregisterTimeEvent; libIOABP
	 *    0x1e92e07c8..0x1e92e2c44).  Success with zeros lets the caller show its next
	 *    selector instead of failing on the first one; nothing is mapped and nothing is
	 *    read from the modem.
	 */
	/*
	 * Mode 5, the libIOABP data class (AppleBasebandPCIInterface).  Selectors 0..12 are
	 * the channel/memory calls; 2 is writeAsync, 3 readAsync.  Nothing is transferred to
	 * the modem through this path in this build: the QMux seam in userland carries the
	 * frames over /dev/vayu-qmux.  A call that completes is what the transport needs to
	 * reach "open"; an async call that never completes would leave it waiting forever.
	 */
	if (mode == 5 && fKind == 3) {
		uint64_t out = 0;

		if (selector == 3) {
			/*
			 * readAsync: no data in this stub; 0 bytes is a legal short read.
			 * An immediate completion makes libIOABP re-arm at once, which is a
			 * userspace busy loop (the same shape as the "burning CPU" thread
			 * reported in d-1081).  Throttle it: the QMux seam, not this class,
			 * carries the modem frames.
			 */
			out = 0;
			if (args->asyncReference != NULL) {
				IOSleep(10);
			}
		} else if (selector == 2) {
			/* writeAsync: report the whole buffer as accepted. */
			out = (args->scalarInput != NULL && args->scalarInputCount > 1) ?
			    args->scalarInput[1] : 0;
			if (args->structureInputDescriptor != NULL) {
				out = args->structureInputDescriptor->getLength();
			}
		}
		if (args->scalarOutput != NULL && args->scalarOutputCount > 0) {
			args->scalarOutput[0] = out;
			args->scalarOutputCount = 1;
		} else {
			args->scalarOutputCount = 0;
		}
		args->structureOutputSize = 0;
		vayu_bb_say("VayuBaseband: AppleBasebandPCIInterfaceClient selector %u -> "
		    "success %llu (mode 5, async=%s)\n", (unsigned) selector,
		    (unsigned long long) out, args->asyncReference != NULL ? "yes" : "no");
		if (args->asyncReference != NULL) {
			asyncDone(args, out, true);
		}
		return kIOReturnSuccess;
	}

	/* Mode 5, the PCI control class: every selector the 16.5 client can send is answered
	 * success.  The selectors were not reversed; the log records the numbers, and a
	 * zero output is the "nothing attached, nothing logged" answer a quiet control
	 * channel would give. */
	if (mode == 5 && fKind == 2) {
		uint64_t out = 0;

		if (selector == 3) {
			/* getLastKnownBootStage / getLogInternalBufferSize share this number
			 * in IOABPControlClass; a booted baseband and a 4 KB log buffer are
			 * both plausible and non-zero (the caller only checks success). */
			out = 0x1000;
		}
		if (args->scalarOutput != NULL && args->scalarOutputCount > 0) {
			bzero(args->scalarOutput,
			    (size_t) args->scalarOutputCount * sizeof(uint64_t));
			args->scalarOutput[0] = out;
		} else if (args->scalarOutput != NULL) {
			args->scalarOutput[0] = out;
			args->scalarOutputCount = 1;
		} else {
			args->scalarOutputCount = 0;
		}
		if (args->structureOutput != NULL && args->structureOutputSize != 0) {
			bzero(args->structureOutput, args->structureOutputSize);
		}
		args->structureOutputSize = 0;
		vayu_bb_say("VayuBaseband: AppleBasebandPCIControlClient selector %u -> success "
		    "(mode 5, scalars in %u out %u, struct in %u, async=%s)\n", (unsigned) selector,
		    (unsigned) args->scalarInputCount, (unsigned) args->scalarOutputCount,
		    (unsigned) args->structureInputSize,
		    args->asyncReference != NULL ? "yes" : "no");
		if (args->asyncReference != NULL) {
			asyncDone(args, 0, true);
		}
		return kIOReturnSuccess;
	}

	if (fKind == 2) {
		if (selector > 12) {
			args->scalarOutputCount = 0;
			args->structureOutputSize = 0;
			return kIOReturnUnsupported;
		}
		if (args->scalarOutput != NULL && args->scalarOutputCount != 0) {
			bzero(args->scalarOutput,
			    (size_t) args->scalarOutputCount * sizeof(uint64_t));
		}
		if (args->structureOutput != NULL && args->structureOutputSize != 0) {
			bzero(args->structureOutput, args->structureOutputSize);
		}
		return kIOReturnSuccess;
	}

	if (fKind == 1) {
		switch (selector) {
		case 3:         /* enable QoS header prepend: status = on */
			vayu_bb_scalar_out(args, 1);
			break;
		case 6:         /* get sleep time adjustment: mach_timespec {0, 0} */
			vayu_bb_struct_out_zero(args, 8);
			break;
		case 17:        /* enable metadata trailer: enabled */
			vayu_bb_scalar_out(args, 1);
			break;
		default:
			args->scalarOutputCount = 0;
			args->structureOutputSize = 0;
			break;
		}
		return kIOReturnSuccess;
	}

	switch (selector) {
	case 1:                 /* power on modem: the call that starts the boot flow */
		vayu_bb_say("VayuBaseband: power on modem accepted (mode %u); baseband state %u (%s)\n",
		    (unsigned) mode, (unsigned) gVayuBBBasebandState,
		    vayu_bb_state_name(gVayuBBBasebandState));
		args->scalarOutputCount = 0;
		args->structureOutputSize = 0;
		break;
	case 3:                 /* get reset: no reset */
		vayu_bb_scalar_out(args, 0);
		vayu_bb_say("VayuBaseband: get reset -> success, reset 0\n");
		break;
	case 6:                 /* powercycle modem: accepted, no hardware behind it */
		vayu_bb_say("VayuBaseband: powercycle modem accepted (mode %u); baseband state %u\n",
		    (unsigned) mode, (unsigned) gVayuBBBasebandState);
		args->scalarOutputCount = 0;
		args->structureOutputSize = 0;
		break;
	case 11:                /* get pmuext on: off */
		vayu_bb_scalar_out(args, 0);
		break;
	case 15: {              /* self-identify: 64-byte string */
		const char * text = (const char *) args->structureInput;
		size_t length = 0;

		args->scalarOutputCount = 0;
		args->structureOutputSize = 0;
		if (text != NULL && args->structureInputSize > 0) {
			while (length < args->structureInputSize && length < 63 && text[length] != 0) {
				length++;
			}
			lck_mtx_lock(&vayu_bb_trace_lock);
			for (size_t i = 0; i < length; i++) {
				char c = text[i];
				gVayuBBSelfIdentifyText[i] = (c >= 0x20 && c < 0x7f) ? c : '.';
			}
			gVayuBBSelfIdentifyText[length] = 0;
			gVayuBBSelfIdentify++;
			lck_mtx_unlock(&vayu_bb_trace_lock);
			vayu_bb_say("VayuBaseband: self-identify #%u: \"%s\" (%u bytes of %u)\n",
			    (unsigned) gVayuBBSelfIdentify, gVayuBBSelfIdentifyText,
			    (unsigned) length, (unsigned) args->structureInputSize);
		}
		break;
	}
	case 16:                /* get diag ready: ready */
		vayu_bb_scalar_out(args, 1);
		break;
	case 17:                /* get efs-erase done: done */
		vayu_bb_scalar_out(args, 1);
		break;
	case 18:                /* get reset request: none */
		vayu_bb_scalar_out(args, 0);
		break;
	case 20:                /* timesync: echo the caller's value */
		vayu_bb_scalar_out(args, in0);
		break;
	case 22:                /* manager started (1) / stopped (0) */
		gVayuBBManagerState = in0 != 0 ? 1 : 0;
		args->scalarOutputCount = 0;
		args->structureOutputSize = 0;
		vayu_bb_say("VayuBaseband: manager state set to %u\n",
		    (unsigned) gVayuBBManagerState);
		break;
	case 23:                /* get manager state */
		vayu_bb_scalar_out(args, gVayuBBManagerState);
		vayu_bb_say("VayuBaseband: get manager state -> %u\n",
		    (unsigned) gVayuBBManagerState);
		break;
	case 26:                /* get baseband state */
		vayu_bb_scalar_out(args, gVayuBBBasebandState);
		vayu_bb_say("VayuBaseband: get baseband state -> %u (%s)\n",
		    (unsigned) gVayuBBBasebandState, vayu_bb_state_name(gVayuBBBasebandState));
		break;
	case 27:                /* set baseband state */
		gVayuBBBasebandState = (uint32_t) in0;
		args->scalarOutputCount = 0;
		args->structureOutputSize = 0;
		vayu_bb_say("VayuBaseband: baseband state set to %u (%s)\n",
		    (unsigned) gVayuBBBasebandState, vayu_bb_state_name(gVayuBBBasebandState));
		break;
	case 28:                /* get baseband property */
		vayu_bb_scalar_out(args, vayu_bb_baseband_property(in0));
		vayu_bb_say("VayuBaseband: get baseband property %llu -> 0\n",
		    (unsigned long long) in0);
		break;
	default:
		args->scalarOutputCount = 0;
		args->structureOutputSize = 0;
		break;
	}
	(void) in1;
	return kIOReturnSuccess;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class AppleBasebandUserClient : public VayuBBUserClient
{
	OSDeclareDefaultStructors(AppleBasebandUserClient);
};

OSDefineMetaClassAndStructors(AppleBasebandUserClient, VayuBBUserClient);

class AppleBasebandPCIControlClient : public VayuBBUserClient
{
	OSDeclareDefaultStructors(AppleBasebandPCIControlClient);
};

OSDefineMetaClassAndStructors(AppleBasebandPCIControlClient, VayuBBUserClient);

/* Mode 5: the data class of libIOABP (AppleBasebandPCIInterface).  A separate
 * IOUserClient subclass only so the trace says which half opened; the method body is the
 * shared VayuBBUserClient::externalMethod with fKind 3. */
class AppleBasebandPCIInterfaceClient : public VayuBBUserClient
{
	OSDeclareDefaultStructors(AppleBasebandPCIInterfaceClient);
};

OSDefineMetaClassAndStructors(AppleBasebandPCIInterfaceClient, VayuBBUserClient);

class ApplePDPHelperInterface : public VayuBBUserClient
{
	OSDeclareDefaultStructors(ApplePDPHelperInterface);
};

OSDefineMetaClassAndStructors(ApplePDPHelperInterface, VayuBBUserClient);

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class VayuBBService : public IOService
{
	OSDeclareDefaultStructors(VayuBBService);

protected:
	/* 0: baseband controller, 1: IP appender, 2: PCI control */
	virtual uint32_t vayuKind(void) const { return 0; }
	/* vayu_abb: 1 + the channel of an AppleBasebandPCIInterface, 0 for every other service */
	virtual uint32_t vayuChannel(void) const { return 0; }

public:
	virtual IOReturn newUserClient(task_t owningTask, void * securityID, UInt32 type,
	    OSDictionary * properties, IOUserClient ** handler) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(VayuBBService, IOService);

IOReturn
VayuBBService::newUserClient(task_t owningTask, void * securityID, UInt32 type,
    OSDictionary * properties, IOUserClient ** handler)
{
	VayuBBUserClient * client;
	uint32_t kind = vayuKind();

	switch (kind) {
	case 1:
		client = OSTypeAlloc(ApplePDPHelperInterface);
		break;
	case 2:
		client = OSTypeAlloc(AppleBasebandPCIControlClient);
		break;
	case 3:
		client = OSTypeAlloc(AppleBasebandPCIInterfaceClient);
		break;
	default:
		client = OSTypeAlloc(AppleBasebandUserClient);
		break;
	}
	if (client == NULL) {
		return kIOReturnNoMemory;
	}
	if (!client->initWithTask(owningTask, securityID, type, properties)) {
		client->release();
		return kIOReturnBadArgument;
	}
	client->setKind(kind);
	client->setChannel(vayuChannel());
	if (!client->start(this)) {
		client->release();
		return kIOReturnError;
	}
	*handler = client;
	return kIOReturnSuccess;
}

class AppleBasebandPCI : public VayuBBService
{
	OSDeclareDefaultStructors(AppleBasebandPCI);
};

OSDefineMetaClassAndStructors(AppleBasebandPCI, VayuBBService);

class AppleBaseband : public VayuBBService
{
	OSDeclareDefaultStructors(AppleBaseband);
};

OSDefineMetaClassAndStructors(AppleBaseband, VayuBBService);

class AppleBasebandPCIControl : public VayuBBService
{
	OSDeclareDefaultStructors(AppleBasebandPCIControl);

protected:
	virtual uint32_t vayuKind(void) const APPLE_KEXT_OVERRIDE { return 2; }
};

OSDefineMetaClassAndStructors(AppleBasebandPCIControl, VayuBBService);

class AppleIPAppender : public VayuBBService
{
	OSDeclareDefaultStructors(AppleIPAppender);

protected:
	virtual uint32_t vayuKind(void) const APPLE_KEXT_OVERRIDE { return 1; }
};

OSDefineMetaClassAndStructors(AppleIPAppender, VayuBBService);

/*
 * libIOABP (the userland half of AppleBasebandPCI) matches two names, not one:
 *
 *   IOABPControlClass  -> IOServiceMatching("AppleBasebandPCIControl")     (0x1e92e0134)
 *   IOABPClass         -> IOServiceMatching("AppleBasebandPCIInterface")   (0x1e92e14c4)
 *
 * The first one is the control channel (open/close/logs/registers); the second is the data
 * channel (read/write/sendImage/mapMemory, selectors 0..12 of the same user client).  The
 * 16.5 kext publishes both; the stub published only the control name, so a transport that
 * got as far as IOABPControlClass::start would stop at "could not get matching service" for
 * the data one.  Only in mode 3: it is part of "let the caller show its next step", not of
 * keeping CommCenter alive.
 */
class AppleBasebandPCIInterface : public VayuBBService
{
	OSDeclareDefaultStructors(AppleBasebandPCIInterface);

protected:
	uint32_t fChannelPlus1;         /* vayu_abb: 1 + its channel; 0 the old single interface */

	virtual uint32_t vayuKind(void) const APPLE_KEXT_OVERRIDE { return 3; }
	virtual uint32_t vayuChannel(void) const APPLE_KEXT_OVERRIDE { return fChannelPlus1; }

	/* libIOABP puts ABPInterfaceProtocol straight into the IOServiceMatching dictionary. IOKit's
	 * passive match does not compare a key it does not know; the family's matchPropertyTable does
	 * (the reason UniXNU QcomBaseband overrides it too), or every channel would match every name. */
	bool
	matchProtocol(OSDictionary * table) const
	{
		OSString * wanted;

		if (fChannelPlus1 == 0 || table == NULL) {
			return true;
		}
		wanted = OSDynamicCast(OSString, table->getObject("ABPInterfaceProtocol"));
		return wanted == NULL || wanted->isEqualTo(gVayuABBNames[fChannelPlus1 - 1]);
	}

public:
	void
	setChannel(uint32_t channel)
	{
		fChannelPlus1 = channel + 1;
		setProperty("ABPInterfaceProtocol", gVayuABBNames[channel]);
	}
	virtual bool
	matchPropertyTable(OSDictionary * table, SInt32 * score) APPLE_KEXT_OVERRIDE
	{
		return IOService::matchPropertyTable(table, score) && matchProtocol(table);
	}
	virtual bool
	matchPropertyTable(OSDictionary * table) APPLE_KEXT_OVERRIDE
	{
		return IOService::matchPropertyTable(table) && matchProtocol(table);
	}
};

OSDefineMetaClassAndStructors(AppleBasebandPCIInterface, VayuBBService);

/*
 * The other variant libPCITransport::probeVariant() asks about (the newer Converged IPC
 * control, whose Apple user client is IOAppleConvergedIPCBBControlUserClient).  Only with
 * vayu_bb_extra=1; the selectors were not reversed, so it answers like the PCI control.
 */
class AppleConvergedIPCBBControl : public VayuBBService
{
	OSDeclareDefaultStructors(AppleConvergedIPCBBControl);

protected:
	virtual uint32_t vayuKind(void) const APPLE_KEXT_OVERRIDE { return 2; }
};

OSDefineMetaClassAndStructors(AppleConvergedIPCBBControl, VayuBBService);

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

static AppleBasebandPCI *        gPCI;
static AppleBaseband *           gBaseband;
static AppleBasebandPCIControl * gControl;
static AppleConvergedIPCBBControl * gConvergedControl;
static AppleBasebandPCIInterface * gInterface;
static AppleIPAppender *         gAppender;

/* Put a service under `provider` and into the service plane.  It owns itself from
 * registerService() on; the globals above are the parent the next one attaches to. */
static IOService *
vayu_bb_publish(IOService * service, IOService * provider, const char * name,
    const char * bundle, const char * userClientClass, int abbChannel = -1)
{
	if (service == NULL || provider == NULL || !service->init()) {
		OSSafeReleaseNULL(service);
		return NULL;
	}
	if (abbChannel >= 0) {
		/* before registerService(): matching must see the protocol */
		((AppleBasebandPCIInterface *) service)->setChannel((uint32_t) abbChannel);
	}
	service->setName(name);
	service->setProperty(kIOUserClientClassKey, userClientClass);
	service->setProperty("CFBundleIdentifier", bundle);
	service->setProperty("VayuBasebandStub", kOSBooleanTrue);
	service->setProperty("VayuBasebandMode", (unsigned long long) gVayuBBMode, 32);
	if (!service->attach(provider)) {
		vayu_bb_say("VayuBaseband: %s: attach failed\n", name);
		service->release();
		return NULL;
	}
	if (!service->start(provider)) {
		vayu_bb_say("VayuBaseband: %s: start failed\n", name);
		service->detach(provider);
		service->release();
		return NULL;
	}
	service->registerService();
	if (!service->inPlane(gIOServicePlane)) {
		vayu_bb_say("VayuBaseband: %s: registerService did not put it in the service plane\n", name);
	}
	return service;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/* The abm::BasebandState names, in the order that libBasebandManager indexes them
 * (BootModule::changeState_sync, table 0x1d90f1420; see the block comment above). */
static const char *
vayu_bb_state_name(uint32_t state)
{
	switch (state) {
	case 0:  return "Not Booted";
	case 1:  return "Resetting";
	case 2:  return "Booting";
	case 3:  return "Booted";
	case 4:  return "IsReady";
	case 5:  return "Boot Error";
	case 6:  return "Dead";
	case 7:  return "Shutting Down";
	case 8:  return "Shutdown";
	default: return "Unknown";
	}
}

/* Tell every IOGeneralInterest client of the AppleBaseband service that the baseband
 * state changed.  This is the kernel end of IOServiceAddInterestNotification: the client
 * owns the notification port (IONotificationPortCreate), IOKit wraps it in an
 * IOServiceMessageUserNotification, and messageClients() posts one mach message per
 * registered client.  The message type is the AppleBaseband message id, the payload is
 * the abm::BasebandState value (4 bytes).  Nothing is sent when no client is registered
 * -- messageClients() then just walks an empty notifier list. */
static void
vayu_bb_notify_state(uint32_t state)
{
	uint32_t message;
	uint32_t payload = state;
	IOReturn result;

	switch (state) {
	case 1:
		/* "Reset detected": the only type ABM treats as "the baseband is rebooting". */
		message = VAYU_BB_MSG_RESET;
		break;
	case 3:
		/* "Alive": ABM's ResetDetection logs "#I baseband alive detected" for this
		 * one, so it is the closest thing 16.5 has to a "baseband booted" event. */
		message = VAYU_BB_MSG_ALIVE;
		break;
	case 2:
	case 4:
		/* No consumer in 16.5 (both callbacks ignore unknown types); sent so the
		 * transition is visible if anything ever logs the raw message type. */
		message = VAYU_BB_MSG_RESET + state;
		break;
	default:
		return;
	}

	if (gBaseband == NULL) {
		vayu_bb_say("VayuBaseband: mode %u: no AppleBaseband service; state %u not sent\n",
		    (unsigned) gVayuBBMode, (unsigned) state);
		return;
	}

	result = gBaseband->messageClients(message, &payload, sizeof(payload));
	vayu_bb_say("VayuBaseband: mode %u: state -> %u (%s), messageClients(0x%08x, %u) = 0x%x\n",
	    (unsigned) gVayuBBMode, (unsigned) state, vayu_bb_state_name(state),
	    (unsigned) message, (unsigned) state, (unsigned) result);
}

/* Mode 4 walk.  It starts when the first AppleBaseband user client opens (that is the
 * point where a client exists to receive the notification), waits vayu_bb_delay ms so
 * the client has finished registering its port, then moves the state forward.  Each step
 * is one message (see vayu_bb_notify_state) and one change of what sel 26 reports. */
static void
vayu_bb_events_thread(void * arg, wait_result_t result)
{
	static const uint32_t states[] = { 1, 2, 3, 4 };
	uint32_t target = gVayuBBStateTarget > 4 ? 4 : gVayuBBStateTarget;
	uint32_t i;

	(void) arg;
	(void) result;

	IOSleep(gVayuBBEventDelayMs);
	vayu_bb_say("VayuBaseband: mode %u: starting the state walk after %u ms (target %u %s)\n",
	    (unsigned) gVayuBBMode, (unsigned) gVayuBBEventDelayMs, (unsigned) target,
	    vayu_bb_state_name(target));

	if (gVayuBBMode >= 5) {
		/* Mode 5 presents a baseband that is already up: no reset, no "Booting".
		 * ABM's own state machine is what boots the modem on a real iPhone, and this
		 * port has no Apple firmware to give it; the userland side (libvayu-abm)
		 * tells ABM the boot is done.  What the kext must do is not contradict that:
		 * answer sel 26 with Booted from the first call, then send "alive" and move
		 * to IsReady once a client is attached. */
		gVayuBBBasebandState = 3;
		if (gBaseband != NULL) {
			gBaseband->setProperty("BasebandState", (unsigned long long) 3, 32);
		}
		vayu_bb_notify_state(3);
		IOSleep(800);
		gVayuBBBasebandState = target;
		if (gBaseband != NULL) {
			gBaseband->setProperty("BasebandState", (unsigned long long) target, 32);
		}
		if (target > 3) {
			vayu_bb_notify_state(target);
		}
	} else {
		for (i = 0; i < sizeof(states) / sizeof(states[0]); i++) {
			uint32_t state = states[i];

			gVayuBBBasebandState = state;
			if (gBaseband != NULL) {
				gBaseband->setProperty("BasebandState", (unsigned long long) state, 32);
			}
			vayu_bb_notify_state(state);

			if (state >= target) {
				break;
			}
			/* Short, but long enough for a client that logs a transition to see two
			 * different values if it samples sel 26 in between. */
			IOSleep(state == 1 ? 500 : (state == 2 ? 1000 : 1500));
		}
	}

	if (gVayuBBAliveMs != 0) {
		for (;;) {
			IOSleep(gVayuBBAliveMs);
			vayu_bb_notify_state(3);
		}
	}
}

static void
vayu_bb_start_events(void)
{
	thread_t thread = NULL;

	if (gVayuBBMode < 4) {
		return;
	}
	if (!OSCompareAndSwap(0, 1, &gVayuBBEventsStarted)) {
		return;
	}
	if (kernel_thread_start(vayu_bb_events_thread, NULL, &thread) != KERN_SUCCESS) {
		vayu_bb_say("VayuBaseband: mode %u: cannot start the state walk thread\n",
		    (unsigned) gVayuBBMode);
		return;
	}
	thread_deallocate(thread);
}

static void
vayu_bb_register(IOService * platform)
{
	if (platform == NULL || gPCI != NULL) {
		return;
	}

	gPCI = (AppleBasebandPCI *) vayu_bb_publish(OSTypeAlloc(AppleBasebandPCI), platform,
	    "AppleBasebandPCI", "com.apple.driver.AppleBasebandPCI", "AppleBasebandPCIControlClient");
	if (gPCI == NULL) {
		vayu_bb_say("VayuBaseband: no AppleBasebandPCI; nothing else can be attached\n");
		return;
	}

	/* The nub CommCenter matches: IOServiceMatching("AppleBaseband"). */
	gBaseband = (AppleBaseband *) vayu_bb_publish(OSTypeAlloc(AppleBaseband), gPCI,
	    "AppleBaseband", "com.apple.driver.AppleBasebandPCI", "AppleBasebandUserClient");
	if (gBaseband == NULL) {
		vayu_bb_say("VayuBaseband: no AppleBaseband nub\n");
	} else if (gVayuBBMode >= 5) {
		/* libTelephonyBasebandDynamic has one optional lookup by registry name
		 * (IOServiceNameMatching("baseband"), 0x1e9a4ae2c) next to the class match.
		 * Class matching is independent of the name, so renaming the same object
		 * costs nothing and covers that path too.  vayu_bb_named=0 turns it off. */
		uint32_t named = 1;

		PE_parse_boot_argn("vayu_bb_named", &named, sizeof(named));
		if (named != 0) {
			gBaseband->setName("baseband");
			vayu_bb_say("VayuBaseband: mode 5: the AppleBaseband nub is also named "
			    "\"baseband\" (IOServiceNameMatching)\n");
		}
	}

	/* libPCITransport's isServicePresent() probes this one before it picks a transport. */
	gControl = (AppleBasebandPCIControl *) vayu_bb_publish(OSTypeAlloc(AppleBasebandPCIControl), gPCI,
	    "AppleBasebandPCIControl", "com.apple.driver.AppleBasebandPCI", "AppleBasebandPCIControlClient");
	if (gControl == NULL) {
		vayu_bb_say("VayuBaseband: no AppleBasebandPCIControl\n");
	}

	/* The second variant libPCITransport may probe; only with vayu_bb_extra=1. */
	if (gVayuBBExtra != 0) {
		gConvergedControl = (AppleConvergedIPCBBControl *) vayu_bb_publish(
		    OSTypeAlloc(AppleConvergedIPCBBControl), gPCI, "AppleConvergedIPCBBControl",
		    "com.apple.driver.AppleConvergedIPCBB", "AppleBasebandPCIControlClient");
		if (gConvergedControl == NULL) {
			vayu_bb_say("VayuBaseband: no AppleConvergedIPCBBControl\n");
		}
	}

	/* vayu_abb: one AppleBasebandPCIInterface per channel, instead of the single one below. */
	if (gVayuABB != 0) {
		uint32_t made = 0;

		for (uint32_t c = 0; c < VAYU_ABB_CHANNELS; c++) {
			made += vayu_bb_publish(OSTypeAlloc(AppleBasebandPCIInterface), gPCI, "AppleBasebandPCIInterface",
			    "com.apple.driver.AppleBasebandPCI", "AppleBasebandPCIInterfaceClient", (int) c) != NULL;
		}
		vayu_bb_say("VayuBaseband: abb: %u of %u AppleBasebandPCIInterface channels up (vayu_abb=%u: %s)\n", made,
		    (unsigned) VAYU_ABB_CHANNELS, gVayuABB, gVayuABB == 2 ? "qmux1/qmux2 to the QMux bridge" :
		    "nothing reaches the modem");
	}
	/* The data half of libIOABP; mode 3 and 4 (see the class comment above). */
	if (gVayuBBMode >= 3 && gVayuABB == 0) {
		gInterface = (AppleBasebandPCIInterface *) vayu_bb_publish(
		    OSTypeAlloc(AppleBasebandPCIInterface), gPCI, "AppleBasebandPCIInterface",
		    "com.apple.driver.AppleBasebandPCI", "AppleBasebandPCIInterfaceClient");
		if (gInterface == NULL) {
			vayu_bb_say("VayuBaseband: no AppleBasebandPCIInterface\n");
		} else {
			vayu_bb_say("VayuBaseband: AppleBasebandPCIInterface up (mode %u: libIOABP data class)\n",
			    (unsigned) gVayuBBMode);
		}
	}

	/* The PDP helper is a sibling of the PCI driver, not a child: CommCenter matches it by class. */
	gAppender = (AppleIPAppender *) vayu_bb_publish(OSTypeAlloc(AppleIPAppender), platform,
	    "AppleIPAppender", "com.apple.driver.AppleIPAppender", "ApplePDPHelperInterface");
	if (gAppender == NULL) {
		vayu_bb_say("VayuBaseband: no AppleIPAppender\n");
	}

	vayu_bb_say("VayuBaseband: stubs up (%s): AppleBasebandPCI/AppleBaseband/AppleBasebandPCIControl/"
	    "AppleIPAppender%s, mode %u\n",
	    gAppender != NULL && gBaseband != NULL ? "all four" : "incomplete",
	    gInterface != NULL ? "/AppleBasebandPCIInterface" : "", gVayuBBMode);
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

static void
vayu_bb_thread(void * arg, wait_result_t result)
{
	IOService * platform = NULL;

	(void) arg;
	(void) result;

	/* bsd_init() can run before the platform expert is attached; wait for it. */
	for (unsigned i = 0; i < 600; i++) {
		platform = IOService::getPlatform();
		if (platform != NULL && IOService::getRegistryRoot() != NULL) {
			break;
		}
		IOSleep(100);
	}
	if (platform == NULL) {
		vayu_bb_say("VayuBaseband: no platform expert after 60 s; not registering\n");
		return;
	}
	vayu_bb_register(platform);
}

extern "C" void
vayu_bb_init(void)
{
	uint32_t mode = 0;

	if (!PE_parse_boot_argn("vayu_bb", &mode, sizeof(mode)) || mode == 0) {
		return;
	}
	if (mode > 5) {
		vayu_bb_say("VayuBaseband: vayu_bb=%u is not 1 (refuse), 2 (zeros), 3 (plausible), "
		    "4 (plausible + state events) or 5 (booted baseband + events + durable trace); "
		    "using 1\n", mode);
		mode = 1;
	}
	gVayuBBMode = mode;

	uint32_t extra = 0;
	if (PE_parse_boot_argn("vayu_bb_extra", &extra, sizeof(extra))) {
		gVayuBBExtra = extra != 0;
	}

	uint32_t abb = 0;
	if (PE_parse_boot_argn("vayu_abb", &abb, sizeof(abb)) && abb != 0) {
		if (abb > 2 || mode < 3) {
			vayu_bb_say("VayuBaseband: vayu_abb=%u refused: 1 or 2, with vayu_bb=3..5 (now %u)\n", abb, mode);
		} else if ((gVayuABBLock = IOLockAlloc()) == NULL ||
		    (gVayuABBCall = thread_call_allocate(vayu_abb_complete, NULL)) == NULL) {
			vayu_bb_say("VayuBaseband: vayu_abb=%u: no lock or thread call; off\n", abb);
		} else {
			gVayuABB = abb;
			if (abb == 2) {
				thread_t abb_thread = NULL;

				if (kernel_thread_start(vayu_abb_thread, NULL, &abb_thread) != KERN_SUCCESS) {
					vayu_bb_say("VayuBaseband: vayu_abb=2: no bridge thread; vayu_abb=1 instead\n");
					gVayuABB = 1;
				} else {
					thread_deallocate(abb_thread);
				}
			}
			vayu_bb_say("VayuBaseband: vayu_abb=%u: the AppleBasebandPCIInterface channel ABI%s\n", gVayuABB,
			    gVayuABB == 2 ? ", qmux1/qmux2 carried by the QMux bridge (vayu_qmux=1)" : ", no modem behind it");
		}
	}

	/* Mode 3: the scalar sel 26 reports.  The value is the abm::BasebandState enum that
	 * libBasebandManager itself uses (0 Not Booted, 1 Resetting, 2 Booting, 3 Booted,
	 * 4 IsReady, 5 Boot Error, 6 Dead, 7 Shutting Down, 8 Shutdown; see the table above
	 * vayu_bb_notify_state).  Mode 4 starts at 0 and walks to this value. */
	uint32_t bbstate = 0;
	bool have_bbstate = PE_parse_boot_argn("vayu_bb_bbstate", &bbstate, sizeof(bbstate)) != 0;
	if (mode == 4) {
		/* Mode 4 shows the transition: the first answer is "Not Booted" and the walk
		 * ends at 4 ("IsReady", the state ABM sets once it considers the transport
		 * up: 0x1b7ee2684 in finishInitialization_sync).  vayu_bb_bbstate=N moves
		 * the end of the walk. */
		gVayuBBBasebandState = 0;
		gVayuBBStateTarget = have_bbstate ? bbstate : 4;
	} else if (mode == 5) {
		/* Mode 5 presents a booted baseband from the first selector: 3 (Booted) is
		 * what ABM reads as "the modem is already up", and the event thread then
		 * sends "alive" and moves to 4 (IsReady).  vayu_bb_bbstate=N moves the end. */
		gVayuBBBasebandState = have_bbstate ? bbstate : 3;
		gVayuBBStateTarget = have_bbstate ? bbstate : 4;
	} else if (have_bbstate) {
		gVayuBBBasebandState = bbstate;
	}

	/* Mode 4/5 timing: how long after the first controller client opens the walk starts,
	 * and an optional "alive" heartbeat afterwards (0 = one-shot walk). */
	uint32_t delay = 0;
	if (PE_parse_boot_argn("vayu_bb_delay", &delay, sizeof(delay))) {
		gVayuBBEventDelayMs = delay;
	} else if (mode >= 5) {
		gVayuBBEventDelayMs = 1500;
	}
	uint32_t alive = 0;
	if (PE_parse_boot_argn("vayu_bb_alive", &alive, sizeof(alive))) {
		gVayuBBAliveMs = alive;
	} else if (mode >= 5) {
		gVayuBBAliveMs = 20000;        /* one "baseband alive" every 20 s */
	}
	if (mode >= 4 && gVayuBBEventDelayMs > 600000) {
		gVayuBBEventDelayMs = 600000;
	}

	vayu_bb_say("VayuBaseband: vayu_bb=%u%s: registering the CommCenter stubs (k31-stockcell2)%s\n", mode,
	    gVayuBBExtra ? " extra=1 (also AppleConvergedIPCBBControl)" : "",
	    mode == 3 ? "; mode 3 answers: reset 0, manager echo, self-identify ok, baseband state" :
	    (mode == 4 ? "; mode 4 answers like mode 3 and walks NotBooted->Resetting->Booting->Booted->IsReady" :
	    (mode == 5 ? "; mode 5 presents Booted/IsReady, sends alive, answers every PCI "
	    "selector, and keeps the first 16 KB of this trace in kern.vayu_bb_boot" : "")));

	/* Usually the platform expert is already there by bsd_init(); if not, wait in a thread. */
	if (IOService::getPlatform() != NULL && IOService::getRegistryRoot() != NULL) {
		vayu_bb_register(IOService::getPlatform());
		return;
	}

	thread_t thread = NULL;
	if (kernel_thread_start(vayu_bb_thread, NULL, &thread) != KERN_SUCCESS) {
		vayu_bb_say("VayuBaseband: cannot start the wait thread\n");
		return;
	}
	thread_deallocate(thread);
}
