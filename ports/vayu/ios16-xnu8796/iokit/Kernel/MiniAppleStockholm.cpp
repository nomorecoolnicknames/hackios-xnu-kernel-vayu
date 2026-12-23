/*
 * MiniAppleStockholm: AppleStockholmControl (GPIO) and AppleStockholmSPMI (SPMI socket), as iOS
 * 16.5's nfcd reaches them through libNFC_HAL / libPN548_API (iPhone10,3 20F66 dyld cache).
 *   GPIO: _NFHardwareGPIOOpen (0x1f51eac20) matches AppleStockholmControl by name, opens type 0;
 *   absent -> "Could not open service". Selectors (0x1f51e8e08): 0 SetPower, 1 SetDownloadRequest,
 *   2 SetPMUStandbyPower, 3 SetDeviceWake, 5 SetVBAT (one scalar in), 6 ValidateSPMIConfig,
 *   7 ConfigureHammerfestSPMI; 4 unused.
 *   SPMI: _NFHardwareSerialGetDefaultInterfaceType (0x1f51ed934) matches AppleStockholmControl on
 *   "nfc,primary,gpio" and AppleStockholmSPMI on "nfc,primary,spmi"; type 3 only if the SPMI node
 *   has "stockholm-spmi-data-socket" as a true boolean, else type 2 (UART), whose relative
 *   open("com.apple.uart.stockholm") fails -- SPMI is the only route. Type 3 -> "com.apple.spmi.nfc"
 *   (libPN548_API 0x1f14004b0). _NFHardwareSerialOpen (0x1f51ec0f4): socket(PF_SYSTEM, SOCK_STREAM,
 *   SYSPROTO_CONTROL), ioctl(CTLIOCGINFO) with ctl_name verbatim, connect() unit 0; getsockopt
 *   0x40487413 / setsockopt 0x80487414 (72 bytes, termios), setsockopt 0x80047301 (IO_STOCKHOLM_CRC),
 *   0x80047302 (IO_STOCKHOLM_ON_DEMAND_CLIENT), getsockopt 0x40407303 (64 bytes, SPMIERRORS); data
 *   are read()/write(). Framing is raw NCI (reassembled in ctlSend); with vayu_nfc_ios >= 2 the
 *   packets are bridged to the PN553 by bsd/dev/vayu_nfc.c.
 * On this phone (POCO X3 Pro "vayu") the controller is an NXP PN553 driven by bsd/dev/vayu_nfc.c;
 * this file touches no hardware. Selector 1 with a non-zero value is still refused
 * (kIOReturnNotPermitted): the firmware-download line is never raised.
 *
 * N9 (TEST21): the PN553 rejects the NXP proprietary CORE_SET_CONFIG parameter 0xA0BF ("NFCC CRC
 * check configuration", the only work of _NFDriverEnableCRC) with status 05, and after a local
 * success the re-init that follows waits for a CORE_RESET_NTF the chip never sends. The bridge now
 * answers A0BF locally and injects that one NTF; both are in filterSetConfig() and bridgeRx().
 *
 * N11 (TEST22C): the local A0BF answer and the synthetic CORE_RESET_NTF were not enough because
 * the success of A0BF makes Comet do phTmlNfc_IoCtl(70) (phLibNfc_IoctlSetPropRfCfgComplete
 * 0x1f456bd94) -> setsockopt IO_STOCKHOLM_CRC=1 -> phNciNfc_UpdateCrcChkFlag 0x1f45f15fc, and from
 * then on nfcd checks a CRC16 on every frame it receives (phNciNfc_CoreUtilsVerifyCrc 0x1f455612c)
 * and appends one to every frame it sends (phNciNfc_CoreUtilsAppendCrc 0x1f4550054). The bridge
 * sent plain NCI, so the very first frame after the flag - the CORE_RESET_RSP 40 00 03 00 10 00 -
 * was rejected: "Incorrect CRC / Received CRC: =0x6000 / Calculated CRC: =0xFCAF" (the 0x6000
 * were the first two bytes of the injected NTF, eaten as the CRC of the RSP). The re-init then
 * returned 137 = 0x89 and _NFDriverEnableCRC turned it into 13 = 0xd: "Step 2 error : 0xd".
 * The bridge now emulates the SPMI CRC in deliverToNfcd() (append) and ctlReassemblyAppend()
 * (verify/strip); nciCrc16() is CRC-16/CCITT-FALSE, poly 0x1021, init 0xFFFF, big-endian on the
 * wire. CRC(40 00 03 00 10 00) = 0xFCAF, exactly the number in the TEST22C log.
 *
 * N12 (TEST23C): the CRC emulation itself was right - every frame of the re-init, including the
 * second CORE_RESET (20 00 01 00 80 bf) and the chip's answers on the second cycle, was verified
 * and stripped/appended - but the log could not show it: both frames were #9 and #10 on counters
 * whose printout stopped at 8 (see the limits that N12 removed: ctlSend/filterLog/deliverToNfcd/
 * ctlReassemblyAppend/... now print every frame, each line with the time since boot in us).
 * The status 0x89 of TEST23C is not a parse error: it arrives exactly 2.033 s after the CORE_RESET
 * of the A0BF re-init, i.e. two expiries of the 1000 ms init watchdog phLibNfc_InitCompleteWdTimer
 * (0x1f4559874, armed by phLibNfc_InitializeComplete 0x1f45533d8 / ReInitializeComplete 0x1f455a350),
 * whose callback 0x1f45d48b0 calls phLibNfc_ReleaseLibNfcContext(ctx, 137) when the re-init flag
 * ctx[2755] is set - that prints "LibNfc Init/Re-init Failed" (0x1f4593e08) and completes ioctl 226
 * with 137 = "NFCC Re-Init failed" (0x1f456be3c), which _NFDriverEnableCRC 0x1f13e67c0 turns into
 * 13 = 0xd. The re-init is waiting for the CORE_RESET_NTF that vayu_nfc_resetntf=0 does not send.
 * It is NOT phNciNfc_RspTimeOutCb (0x1f45a6f08): its "NCI RSP : Timer expired" line never appears
 * in that window. With the NTF (TEST23B) the stack instead runs
 * phLibNfc_ResetNtfHandler 0x1f45960ec -> phLibNfc_LibNfcRecovery 0x1f45921ac, which reads the
 * NFCC assert dump (20 03 09 04 a0 1a a0 1b a0 1c a0 27 -> 40 03 92 ...), gets zeros and reports
 * 0x00FF: the synthetic NTF is a dead end either way. vayu_nfc_hwbyte=NN is the N12 way out:
 * phLibNfc_GetPlatformInfo (libPN548_API 0x1f1401f74) maps the CORE_INIT_RSP hardware byte to a
 * controller generation and _NFDriverEnableCRC 0x1f13e6638 skips the whole A0BF/CRC/re-init step
 * when that generation is < 5; 0x42 maps to 5 (step 2 runs, as TEST23B/C show), 0x06 maps to 1.
 *
 * N13 (TEST25): with generation 1 the next wall is the HSU baud-rate step. nfcd's TML writes
 * ff ff 2f 03 07 10 00 00 5a 05 dc 02; the leading ff ff is the UART wake-up preamble, not NCI
 * (MT 7), and the old reassembly dropped all 12 bytes as desync. ctlReassemblyAppend() now strips
 * the preamble before length/CRC parsing. The 2F 03 step itself is answered locally (SPMI/I2C,
 * no baud change) as before, through deliverToNfcd() so it gets the SPMI CRC16 when that mode is
 * on. The HSU sequence behind it (gphLibNfc_HsuBrSequence 0x21171d858) continues with a second
 * 2F 03 (phLibNfc_ReApplyHsuBrCmd 0x1f45d85d8), 2F 02 00 (phLibNfc_EnablePropExtn 0x1f458f3a4)
 * and 2F 21 00 (phLibNfc_FlushSramData 0x1f4591218 -> phNciNfc_FlushDataCmd 0x1f45e5618); the
 * last one is a flash write and is answered locally 4F 21 01 00, never forwarded. The main init
 * sequence (gphLibNfc_InitSequence 0x21171a538) then has steps 5..18 (10..14 are skipped by
 * the 0xC3C3A5A5 bConfig "Skipping set config" path): 2F 19, 2F 02, 2F 06, 2F 00,
 * 20 03 A0 0F, 20 02, 20 02 A0 0F, 21 01, 21 00, 20 02 A0, 20 03 A0 EC/A0 ED, 22 00 -
 * all already handled by filter()/filterSetConfig()/filterGetConfig()/filterNfcee(). Two of the
 * local answers were corrected for generation 1: 2F 19 now returns 0x0022 (34) because
 * phLibNfc_MwFwCompatibilityChkProcess 0x1f458f1ec expects 34 for ctx[2812] (hw 6..8), not the
 * 0x0015 that belongs to hw 0x42; and 2F 06 now returns the 2-byte payload [status 0][fw type 3]
 * that phNciNfc_GetFwTypeRsp 0x1f455e6e4 requires (the old 1-byte answer fails the length check).
 *
 * N13b: the ff ff is nfcd's own framing on the write path; the chip never sends it, so stripping
 * it (vayu_nfc_preamble, default 1) invents nothing. The answer changes of N13 are synthetic and
 * are off unless vayu_nfc_synth asks for them; vayu_nfc_propfwd sends the read-only 2F 19/06/00
 * to the PN553 instead, so its real answers can be compared with the local ones run by run.
 *
 * N14 (2026-11-03, ds-nfc2): the wall has moved. With the N13c table in place, d11a/d11c/d12/d12b
 * all get past 2F 19 (4F 19 03 00 00 01 is accepted for hw 0x06) and die at the very next
 * proprietary step, 2F 00 standby, which the bridge refused with 4F 00 01 01 unless
 * vayu_nfc_propinit=1: nfcd prints "Set Power Mode failed!" -> "LibNfc Init/Re-init Failed" ->
 * "Stack load failed with 0x10". phNciNfc_ProcessStandbyRsp 0x1f4581054 accepts exactly
 * 4F 00 01 00 (payload length 1 = status 0, or 0xF1 for "already enabled"). 2F 06 never appears
 * in those four logs, so vayu_nfc_synth=4 was unreachable; the 1-byte 4F 06 form is a parse error
 * anyway (phNciNfc_GetFwTypeRsp 0x1f455e6e4 wants 2 payload bytes). Both are now answered locally
 * by default (vayu_nfc_standby=0 / vayu_nfc_fwtype=0 restore the refusal).
 *
 * The step behind them is NFCEE: a local 42 00 02 00 00 alone sits 9.118 s (TEST15), because
 * phLibNfc_GetNfceeIntfCfgProc 0x1f45903fc still maps the chip's A0EC=1 to ctx[325]=3 and the
 * "no SE" init branch 0x1f45533e0 needs ctx[325..328] all 2. vayu_nfc_se=1 (default) therefore
 * answers 20 03 05 02 a0 ec a0 ed with A0EC=0/A0ED=0 and 22 00 with 0 NFCEEs; vayu_nfc_se=0
 * leaves both to the chip. This is the untested part: static evidence only, see REPORT.md §2.2.
 *
 * f31 (track 2): vayu_nfc_ndef=1. The NCI/NDEF decoders this file and bsd/dev/vayu_nfc.c use are
 * now the shared ones of bsd/sys/vayu_nfc_ndef.h, which test_f31_nfc_ndef.c exercises on the host
 * (gcc -Wall -Wextra -Werror -O2, plus a 200 000-frame fuzz under ASan/UBSan). Two defects of the
 * nx789j reference are the reason (GIT-LINCC/nx789j-hakios-ios26, report 04 §3.5-3.6):
 *   - RF_DISCOVER_NTF is 61 03, the OID of RF_DISCOVER_CMD; 04h belongs to RF_DISCOVER_SELECT, and
 *     a parser that waits for 04h never selects a tag and never sees 61 05 at all. This file and
 *     vayu_nfc.c already used 03h; the header pins that down and the host test refuses 61 04.
 *   - CORE_RESET_NTF's NCI 2.0 layout is Status, Trigger, Configuration Status, NCI Version,
 *     Manufacturer ID, Manufacturer Info Length, Manufacturer Info. Both of our readers used the
 *     1.0 offset (Status, Version, Manufacturer, Length, ...), i.e. they dropped the Status octet
 *     and read 01h as the version and 20h as the manufacturer. With vayu_nfc_ndef=1 both now use
 *     the parser that knows both layouts, with the CORE_RESET_RSP's shape as the hint; the
 *     synthetic 60 00 05 00 00 10 00 00 injected below is deliberately the 1.0 shape nfcd accepts.
 * The argument changes nothing that is sent: it decodes the packets that pass, prints one line per
 * notification, and for a Type 2 tag reassembles the area nfcd read and prints the NDEF TLV it
 * carries. Default 0, and then not one line of it runs.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kern_control.h>
#include <sys/kpi_mbuf.h>
#include <sys/proc.h>
#include <sys/systm.h>
/*
 * bsd/sys/vayu_nfc_ndef.h: the NCI/NDEF decoders this file shares with bsd/dev/vayu_nfc.c, both
 * off unless boot-arg vayu_nfc_ndef=1. The path is spelled out for the same reason the bridge API
 * below is declared by hand -- bsd/sys is not on IOKit's include path. The header itself needs
 * nothing from the kernel: <stdint.h> and <stddef.h>, no libc, every function static inline.
 */
#include "../../bsd/sys/vayu_nfc_ndef.h"
#include "../../bsd/sys/vayu_i16_f46_15_logic.h" /* F46_15_I16_FIXES */
/*
 * bsd/dev/vayu_nfc.c's bridge API (declared in bsd/sys/vayu_nfc.h, which IOKit's build cannot include: that
 * header is not exported). Keep these three in step with it.
 */
extern "C" {
typedef void (*vayu_nfc_rx_fn)(const uint8_t *packet, unsigned length);
int vayu_nfc_bridge_start(vayu_nfc_rx_fn rx);
int vayu_nfc_bridge_send(const uint8_t *packet, unsigned length);
void vayu_nfc_bridge_stop(void);
#define VAYU_NFC_OWNER_NONE  0u
#define VAYU_NFC_OWNER_NFCD  1u
#define VAYU_NFC_OWNER_USER  2u
int vayu_nfc_bridge_open(unsigned owner, vayu_nfc_rx_fn rx);
void vayu_nfc_bridge_close(unsigned owner);
void vayu_nfc_bridge_rf_active(bool active);
}

#include "MiniDrivers.h"

#define kSpmiCtlName "com.apple.spmi.nfc"
#define kVseCtlName  "com.vayu.vse"

extern "C" void loader_log_putc(char c);

/*
 * IOLog alone did not reach the run log (a test run: no MiniAppleStockholm line at all), so
 * every line also goes to the loader's log, as bsd/dev/vayu_nfc.c's say() does.
 *
 * N12: every line now ends with the time since boot in microseconds ([+123.456789]). The merged
 * log has no kernel timestamps for these lines, so TEST23C's decisive frames could not be put
 * next to nfcd's NCIDump without arithmetic on unrelated lines. The stamp makes that trivial and
 * is the same clock the tl: lines of the run log use (clock_get_uptime / 1000).
 */
static void stockholmLog(const char * format, ...) __printflike(1, 2);

static uint64_t
stockholmUptime(void)
{
	uint64_t now = 0;

	clock_get_uptime(&now);
	return now / 1000ULL;
}

static void
stockholmLog(const char * format, ...)
{
	char line[1200];
	char stamped[1248];
	va_list list;
	size_t used = 0;
	uint64_t us;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	while (line[used] != 0 && used + 1 < sizeof(line)) used++;
	if (used > 0 && line[used - 1] == '\n') line[used - 1] = 0;
	us = stockholmUptime();
	snprintf(stamped, sizeof(stamped), "%s [+%llu.%06llu]\n", line,
	    (unsigned long long)(us / 1000000ULL), (unsigned long long)(us % 1000000ULL));
	for (const char * c = stamped; *c != 0; c++) {
		loader_log_putc(*c);
	}
	IOLog("%s", stamped);
}

/*
 * N12: the full frame as hex, not the first eight bytes. 8 bytes were enough for a header and a
 * status, not for an NCI answer whose payload decides what the stack does next (the 149-byte
 * assert dump, the 28-byte CORE_INIT_RSP, the two CRC bytes of a frame). The buffer must hold
 * 3 * length + 1; longer frames are cut and marked with "...".
 */
static const char *
hexAll(const uint8_t * bytes, unsigned length, char * out, size_t out_size)
{
	static const char hexdig[] = "0123456789abcdef";
	size_t used = 0;
	unsigned shown = 0;

	while (shown < length && used + 4 < out_size) {
		out[used++] = hexdig[bytes[shown] >> 4];
		out[used++] = hexdig[bytes[shown] & 0xf];
		if (shown + 1 < length) out[used++] = ' ';
		shown++;
	}
	if (shown < length && used + 4 <= out_size) {
		out[used++] = '.'; out[used++] = '.'; out[used++] = '.';
	}
	if (used == 0) out[used++] = '-';
	out[used] = 0;
	return out;
}

enum {
	kStockholmSetPower             = 0,     /* one scalar in: enable */
	kStockholmSetDownloadRequest   = 1,     /* one scalar in; non-zero is refused */
	kStockholmSetPMUStandbyPower   = 2,
	kStockholmSetDeviceWake        = 3,
	kStockholmSelector4            = 4,     /* no caller found in the HAL */
	kStockholmSetVBAT              = 5,
	kStockholmValidateSPMIConfig   = 6,     /* no scalars */
	kStockholmConfigureHammerfestSPMI = 7,  /* no scalars */
	kStockholmSelectorCount        = 8,
};

static const char * const kStockholmNames[kStockholmSelectorCount] = {
	"SetPower", "SetDownloadRequest", "SetPMUStandbyPowerEnabled", "SetDeviceWake",
	"selector 4", "SetVBAT", "ValidateSPMIConfig", "ConfigureHammerfestSPMI",
};

/* calls per selector, the last value of each setter, and the selectors already reported */
static uint32_t gStockholmCalls[kStockholmSelectorCount];
static uint64_t gStockholmLast[kStockholmSelectorCount];
static bool     gStockholmHaveLast[kStockholmSelectorCount];
static uint64_t gStockholmUnknown[8];   /* selectors 8..511, one bit each */
static uint32_t gNfcNoDlLoop;           /* vayu_nfc_nodl_loop=1 (default 0): rate-limit DL refusal & fix fwver len F46_15_I16_FIXES */
static struct vayu_f46_15_nfcd_gate gNfcdDlGate;

class AppleStockholmControl : public IOService
{
	OSDeclareDefaultStructors(AppleStockholmControl);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleStockholmControl, IOService);

bool
AppleStockholmControl::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "AppleStockholmControlUserClient");
	/*
	 * _NFHardwareGetMatchingService (libNFC_HAL 0x1f51f1650) matches IOServiceMatching(class) with
	 * IOPropertyMatch {IONameMatched: "nfc,primary,gpio"}: on an iPhone the driver matched a device-tree
	 * node by that name. A test run had a boolean key instead: "Failed to get iterator for service",
	 * then "Failed to open device: Unknown device".
	 */
	setProperty("IONameMatched", "nfc,primary,gpio");
	setName("AppleStockholmControl");
	registerService();
	stockholmLog("MiniAppleStockholm: AppleStockholmControl published (no hardware access, step 1)\n");
	return true;
}

class AppleStockholmControlUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(AppleStockholmControlUserClient);

public:
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type,
	    OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleStockholmControlUserClient, IOUserClient);

bool
AppleStockholmControlUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type,
    OSDictionary * properties)
{
	char procname[32] = "?";

	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	proc_selfname(procname, sizeof(procname));
	stockholmLog("MiniAppleStockholm: %s[%d] opened the connection (type %u)\n", procname, proc_selfpid(), type);
	return true;
}

IOReturn
AppleStockholmControlUserClient::clientClose(void)
{
	char procname[32] = "?";

	proc_selfname(procname, sizeof(procname));
	stockholmLog("MiniAppleStockholm: %s[%d] closed the connection\n", procname, proc_selfpid());
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

/*
 * The setters: one scalar in, nothing out. A value is logged for the first eight calls of its
 * selector and when it changes; selector 1 with a non-zero value is always refused and logged.
 */
static IOReturn
setScalar(uint32_t selector, IOExternalMethodArguments * args)
{
	uint64_t value;
	char procname[32] = "?";

	if (args->scalarInputCount < 1) {
		return kIOReturnBadArgument;
	}
	value = args->scalarInput[0];
	proc_selfname(procname, sizeof(procname));
	if (selector == kStockholmSetDownloadRequest && value != 0) {
		uint64_t now_ns = 0;
		clock_get_uptime(&now_ns);
		enum vayu_f46_15_nfcd_dl_action dl_act = vayu_f46_15_nfcd_on_dl_request(
		    &gNfcdDlGate, now_ns / 1000ULL, gNfcNoDlLoop);
		if (dl_act == VAYU_F46_15_NFCD_DL_REFUSE_LOG) {
			stockholmLog("MiniAppleStockholm: %s[%d] SetDownloadRequest(%llu) REFUSED: the PN553 is never put in download mode\n",
			    procname, proc_selfpid(), value);
		} else if (dl_act == VAYU_F46_15_NFCD_DL_REFUSE_QUIESCE_LOG) {
			stockholmLog("MiniAppleStockholm: %s[%d] SetDownloadRequest(%llu) REFUSED (%u in window, vayu_nfc_nodl_loop=1): "
			    "quiescing refusal logs; PN553 stays out of download mode\n",
			    procname, proc_selfpid(), value, gNfcdDlGate.dl_refusals_window);
		}
		gStockholmCalls[selector]++;
		args->scalarOutputCount = 0;
		return kIOReturnNotPermitted;
	}
	if (gStockholmCalls[selector] < 8 || !gStockholmHaveLast[selector] || gStockholmLast[selector] != value) {
		stockholmLog("MiniAppleStockholm: %s[%d] %s(%llu)\n", procname, proc_selfpid(),
		    kStockholmNames[selector], value);
	}
	gStockholmCalls[selector]++;
	gStockholmLast[selector] = value;
	gStockholmHaveLast[selector] = true;
	args->scalarOutputCount = 0;
	return kIOReturnSuccess;
}

IOReturn
AppleStockholmControlUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	switch (selector) {
	case kStockholmSetPower:
	case kStockholmSetDownloadRequest:
	case kStockholmSetPMUStandbyPower:
	case kStockholmSetDeviceWake:
	case kStockholmSetVBAT:
		return setScalar(selector, args);

	case kStockholmSelector4:
	case kStockholmValidateSPMIConfig:
	case kStockholmConfigureHammerfestSPMI:
		if (gStockholmCalls[selector]++ < 4) {
			uint64_t in[4] = { 0, 0, 0, 0 };
			char procname[32] = "?";
			for (uint32_t i = 0; i < 4 && i < args->scalarInputCount; i++) {
				in[i] = args->scalarInput[i];
			}
			proc_selfname(procname, sizeof(procname));
			stockholmLog("MiniAppleStockholm: %s[%d] %s (%u scalars in: %llu %llu %llu %llu; "
			    "structure %u in, %u out)\n", procname, proc_selfpid(), kStockholmNames[selector],
			    args->scalarInputCount, in[0], in[1], in[2], in[3], args->structureInputSize,
			    args->structureOutputSize);
		}
		args->scalarOutputCount = 0;
		return kIOReturnSuccess;
	}

	if (selector < 512 && !(gStockholmUnknown[selector / 64] & (1ULL << (selector % 64)))) {
		char procname[32] = "?";

		gStockholmUnknown[selector / 64] |= 1ULL << (selector % 64);
		proc_selfname(procname, sizeof(procname));
		stockholmLog("MiniAppleStockholm: %s[%d] selector 0x%x not implemented (scalars %u in, %u out; "
		    "structure %u in, %u out)\n", procname, proc_selfpid(), selector, args->scalarInputCount,
		    args->scalarOutputCount, args->structureInputSize, args->structureOutputSize);
	}
	return kIOReturnUnsupported;
}

/* The registry node that makes _NFHardwareSerialGetDefaultInterfaceType answer 3. No user client. */
class AppleStockholmSPMI : public IOService
{
	OSDeclareDefaultStructors(AppleStockholmSPMI);
public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(AppleStockholmSPMI, IOService);

bool
AppleStockholmSPMI::start(IOService * provider)
{
	if (!IOService::start(provider)) return false;
	setProperty("IONameMatched", "nfc,primary,spmi");    /* as above (0x1f51f1650) */
	setProperty("stockholm-spmi-data-socket", true);
	setName("AppleStockholmSPMI");
	registerService();
	stockholmLog("MiniAppleStockholm: AppleStockholmSPMI published (nfc,primary,spmi)\n");
	return true;
}

/* one client (nfcd, user mobile: no CTL_FLAG_PRIVILEGED); writes are logged and dropped */
static kern_ctl_ref gKctlRef;           /* registration ref, then the client's ref */
static uint32_t gKctlUnit, gKctlWrites, gKctlGetopts;
static int      gSpmiCrc, gSpmiOnDemand;
static uint8_t  gSpmiTermios[72];       /* TIOCSETA-shaped, zeros until nfcd sets it */

/*
 * The bridge (vayu_nfc_ios >= 2). nfcd's stream is raw NCI packets, but one write may carry
 * several packets or half of one and one read may do the same, so ctlSend appends to a 1 KB
 * buffer and takes whole packets out of it before the filter decides what the PN553 may see.
 */
static uint32_t gIosLevel;
static uint32_t gHwSpoof;               /* vayu_nfc_hwspoof=1: CORE_INIT_RSP hardware byte 0x41 shown to nfcd as 0x42 */
static uint32_t gNfcHwByte = 0x42;      /* vayu_nfc_hwbyte=NN: the byte hwspoof writes (N12: 0x06 -> controller generation 1) */

/*
 * The hardware byte nfcd is shown, wherever an answer of ours is chosen from it: the spoofed byte
 * when vayu_nfc_hwspoof=1, the PN553's own 0x41 otherwise. The 2F 19 answer used to be computed
 * from `gNfcHwByte' when the spoof was on and from a hard 0x42 when it was off, so with
 * vayu_nfc_hwbyte set and hwspoof off the firmware-interface version was chosen for a byte the
 * stack never saw. One function now, and the A/B run of vayu_nfc_hwbyte=0x06 reaches the answer
 * that belongs to 0x06 only when 0x06 is also the byte shown (vayu_nfc_hwspoof=1).
 */
static uint8_t
nfcHwShown(void)
{
	return gHwSpoof != 0 ? (uint8_t)gNfcHwByte : 0x41u;
}
static uint32_t gPropInit;              /* vayu_nfc_propinit=1: also answer the 2F 06 and 2F 00 init steps (filter()) */
static uint32_t gNfceeMode;             /* vayu_nfc_nfcee=2: answer 0 NFCEEs locally; otherwise forward 22 00/22 01 */
static uint32_t gNfceeNtfFilter = 1;    /* vayu_nfc_nfcee_ntf=0: pass every 62 00, do not cut after the RSP count */
static int32_t  gNfceeAnnounced = -1;   /* NFCEE count from the forwarded 42 00 RSP; -1 = no RSP seen yet */
static uint32_t gNfceeNtfSeen;          /* 62 00 notifications passed since that RSP */

/*
 * N8 (TEST17): after 40 04 CORE_CONN_CREATE_RSP (status 0, conn id 3) nfcd waits 2.02 s and then
 * tears the session down. phLibNfc_OpenLogConnProcess 0x1f4593588 immediately calls
 * phHciNfc_CoreInit 0x1f45433a4; the first HCI command goes through phHciNfc_CoreSend
 * 0x1f45465fc -> phNciNfc_SeSendData 0x1f45670b8 -> the mux ->
 * phNciMuxNfc_BuildHciNciPkt 0x1f4541cb4. That function asks phNciNfc_GetConnCredits
 * 0x1f457a0c0 for credits; with none it calls phNciNfc_RegForConnCredits 0x1f457a1e8 and returns
 * "pending" (0x1f4541f44: strb w20,[x25,#841]; mov w22,#13), so no data packet is ever written.
 * The HCI command-response timer armed by phHciNfc_CoreSend is 2000 ms (0x1f45466e4), which is
 * exactly the observed 2.02 s. A synthetic CORE_CONN_CREDITS_NTF (60 06) for that conn id lets
 * the HCI CORE_RESET travel. The PN553 never sends 60 06 by itself for this connection.
 */
static uint32_t gNfcCredits;            /* vayu_nfc_credits=N: after a successful CORE_CONN_CREATE_RSP send 60 06 with N credits; 0 = off */
static uint32_t gNfcA0bf;               /* vayu_nfc_a0bf: 0 = answer 0xA0BF locally with success (default), 1 = forward as is, 3 = 2-byte probe */
static uint32_t gNfcData;               /* vayu_nfc_data=1: forward data packets on the logical connections learnt from 40 04 */
/*
 * N9: the PN553 never sends CORE_RESET_NTF (no "60 00" in any NCIDump of TEST17/20B/21), but the
 * re-init that phLibNfc_IoctlSetPropRfCfgComplete 0x1f456be04 starts after a successful 0xA0BF
 * waits for it: the RSP arrives, the stack still holds the NCI response timer, and 2.03 s later
 * phNciNfc_RspTimeOutCb 0x1f45a6f08 logs "NCI RSP : Timer expired before response is received!"
 * (TEST20B 16:53:00.016). The re-init then returns 137 = 0x89 ("NFCC Re-Init failed",
 * 0x1f456be3c), _NFDriverEnableCRC fails, "Step 2 error : 0xd", seven retries, "Max retries
 * reached" and "Failed to start stack : 16". A synthetic NTF after the RSP of a *re*-init closes
 * that loop; the first CORE_RESET of a session is passed without one, exactly as in TEST21,
 * because there the stack goes straight from the RSP to CORE_INIT.
 */
static uint32_t gNfcResetNtf = 1;       /* vayu_nfc_resetntf=0: never inject; default 1 */
static uint32_t gCoreInits;             /* CORE_INIT_RSP (40 01) seen: the next CORE_RESET is a re-init */
static uint32_t gResetNtfInjected;
/*
 * N11: the SPMI CRC16. gSpmiCrc is what nfcd asked for through IO_STOCKHOLM_CRC (0x80047301,
 * ctlSetopt); gNfcCrc is the bridge's own switch (vayu_nfc_crc=0 for an A/B run). When both are
 * non-zero every frame delivered to nfcd gets two CRC bytes appended and every frame received
 * from nfcd is expected to carry them (see nciCrc16(), deliverToNfcd(), ctlReassemblyAppend()).
 */
static uint32_t gNfcCrc = 1;            /* vayu_nfc_crc=0: no CRC emulation (diagnostic) */
static uint32_t gCrcAppended, gCrcStripped, gCrcPlainFromNfcd;
static uint32_t gNfcdTxCrc;             /* N12: last nfcd frame seen with a valid CRC (1) or plain (0) */
static uint32_t gPreambleStripped;      /* N13: leading ff ff UART/HSU wake-up preambles removed */
/*
 * N13b: what is real and what is made up. vayu_nfc_preamble only removes framing that nfcd puts
 * in front of its own frames (nothing is invented). The two masks below are the switches for the
 * answers: vayu_nfc_synth enables the N13 synthetic answers (default 0: TEST26 behaviour), and
 * vayu_nfc_propfwd sends the read-only 2F queries to the PN553 so that nfcd gets the chip's own
 * answer instead of any local one. propfwd wins over synth.
 */
static uint32_t gNfcPreamble = 1;       /* vayu_nfc_preamble=0: old desync on ff ff (TEST26) */
static uint32_t gNfcSynth;              /* vayu_nfc_synth: 1 = 2F 21 local ok, 2 = unused since N13c (2F 19 always per hw byte), 4 = 2F 06 2-byte */
static uint32_t gNfcPropFwd;            /* vayu_nfc_propfwd: 1 = 2F 19, 2 = 2F 06, 4 = 2F 00 forwarded to the chip */
static uint32_t gNfcFwIf;               /* N13c: vayu_nfc_fwif=0xNNNN forces the 2F 19 version; 0 = per platform group */
/*
 * N14: the three init answers that are not the chip's to give on this board.
 *   gNfcStandby  2F 00 standby/power mode. phNciNfc_ProcessStandbyRsp 0x1f4581054 accepts only
 *                a 1-byte payload (the status) of 0x00 or 0xF1; the old refusal 4F 00 01 01 is
 *                what stopped every 03.11 run with "Set Power Mode failed!". On by default.
 *   gNfcFwType   2F 06 GET_FW_TYPE. phNciNfc_GetFwTypeRsp 0x1f455e6e4 needs a 2-byte payload
 *                ([status 0][type]); the 1-byte TEST26 form is a parse error. On by default.
 *   gNfcSe       report the PN553's eSE/UICC away: A0EC/A0ED answer 0/0 and NFCEE_DISCOVER
 *                answers 0. phLibNfc_GetNfceeIntfCfgProc 0x1f45903fc turns A0EC=0/A0ED=0 into
 *                ctx[325]=ctx[326]=2, which is what the "no SE" init branch 0x1f45533e0 needs;
 *                with the chip's own A0EC=1 an empty 42 00 just waits 9.118 s (TEST15). On by
 *                default; vayu_nfc_se=0 restores the chip's answer.
 *
 * N16 (2026-11-04, ds-nfc4, run 1062): the N15 shadow must NOT be echoed for A0EC/A0ED when
 * vayu_nfc_se says "no SE". Run 1062 showed why: nfcd itself writes a0 ec = 00 and a0 ed = 01
 * (its platform's "no eSE, UICC present" default) in CORE_SET_CONFIG, N15 remembers the pair,
 * and filterGetConfig() then answered 00/01. phLibNfc_GetNfceeIntfCfgProc 0x1f45903fc sets
 * ctx[325]=2 from A0EC=0 but leaves ctx[326]=3 from A0ED=1, so the init-complete callback
 * 0x1f45533e0 (all four of ctx[325..328] must be 2) is skipped, the stack enters the NFCEE
 * path, nobody brings up the per-SE HCI child device, and after 1 s + 8 retries the
 * InitComplete watchdog 0x1f4559874 gives up: "LibNfc Init/Re-init Failed" and
 * _NFDriverLoadStackSteps returning 0x10 (0x1f13e5c78: the 0x10 override when
 * 0x1f13f5114(ctx) says the stack is unusable). The "0 NFCEE" RSP itself is fine: NCI's own
 * 42 00 parser accepts [status 0][count 0] and phNciNfc_CompleteNfceeDiscoverSequence
 * 0x1f4555290 finishes the sequence at once; no 62 00 notification is needed for count 0.
 *
 * The write-back check of step 3 uses the multi-parameter CORE_GET_CONFIG (17 ids in
 * good-1050, the shadow rewrite in nfcCfgRewriteGetConfig()), not this two-id probe, so
 * answering 00/00 here does not disturb it. Mode 2 keeps the N15 behaviour for an A/B run.
 */
static uint32_t gNfcStandby = 1;        /* vayu_nfc_standby=0: refuse 2F 00 again (A/B) */
static uint32_t gNfcFwType = 1;         /* vayu_nfc_fwtype=0: refuse 2F 06 again (A/B) */
static uint32_t gNfcSe = 1;             /* 0 = chip; 1 = no SE, A0EC/A0ED 00/00 regardless of the shadow;
                                         * 2 = no SE but echo what nfcd wrote (the N15 A/B) */
static uint32_t gNfcConnId;             /* vayu_nfc_connid=1: NCI 1.0 data ConnID from byte 0 */
static uint32_t gNfcVerbose = 1;        /* vayu_nfc_verbose=0: suppress per-frame hex logs */
static uint32_t gNfcOwnerFix;           /* vayu_nfc_owner_fix=1: propagate EBUSY & use owner API */
static uint32_t gNfcVse;                /* vayu_nfc_vse=1: Virtual NFCEE (com.vayu.vse) */
static uint32_t gNfcCoreNfc;            /* vayu_nfc_corenfc=1: 41 02 02 00 00; =2: RSP+empty NTF; =3: cache 21 01 and echo in 61 02 */
/* n06-f38: vayu_nfc_rf_guard */
static uint32_t gNfcRfGuard;            /* vayu_nfc_rf_guard=1: RF state tracker, disconnect deact, duplicate 21 03 guard */
/* F41_09_NFC_RF_ATOMICS: atomic RF state + deactivate swallow + routing table overflow guard */
static volatile uint32_t gNfcRfState;   /* 0=IDLE, 1=DISCOVERY, 2=POLL_ACTIVE, 3=LISTEN_ACTIVE */
static volatile uint32_t gNfcSwallowDeactRsp;
static volatile uint32_t gNfcSwallowDeactNtf;
static bool     gNfcRfListen;
static uint8_t  gCoreNfcRtBuf[252];
static uint8_t  gCoreNfcRtLen;
static uint16_t gCoreNfcRtEntries;
static bool     gCoreNfcRtBuilding;
static bool     gCoreNfcRtTruncated;
static uint32_t gNfcFwVer;              /* vayu_nfc_fwver=1: answer 20 03 A01A/A01B/A01C locally (never allow SetDownloadRequest) */
static uint8_t  gNfcVseId = 0x01;       /* Virtual NFCEE ID (0x01 or 0xc0) */
static uint8_t  gNfcVseConn = 0x03;
static bool     gNfcVseConnValid;
static kern_ctl_ref gVseKctlRef;
static uint32_t gVseKctlUnit;
static uint32_t gVseFrames;
/*
 * N15 (2026-11-04, ds-nfc3): step 3 of _NFDriverLoadStackSteps, _NFDriverValidateEEPROM, no
 * longer dies on the NCI init but on its own read-back of the NXP configuration. The 04.11 run
 * (ds-pdmap/good-1050.log:11173-11539) is a full cycle of it:
 *
 *   20 03 1d 11 ...  -> chip answers 40 03 3e 00 10 ... (16 configuration parameters)
 *   20 02 25 09 00 02 2c 01 a0 07 01 02 a0 08 01 01 a0 13 01 01 a0 19 01 02
 *                     a0 d5 01 04 a0 37 01 ee a0 ec 01 00 a0 ed 01 01
 *                    -> filterSetConfig() strips all eight 0xA0xx parameters ("strip 8") and
 *                       forwards only 00 02 2c 01, so the PN553 applies one of the nine values
 *   20 03 1d 11 ...  -> the chip returns its own values again: a0 07=03, a0 08=00 00,
 *                       a0 d5=0a, a0 37=35, a0 ec=01, a0 ed=00
 *   phLibNfc_GetEepromSettingsProc 0x1f45d6eb4: (cfg->flags & 0x1B5B0) != 0 -> retry
 *   "phLibNfc_GetEepromSettingsProc-Retry Failed to Configs Entries"
 *   after the third attempt: 0xFF -> "phLibNfc_VldteEepromStngsComp: Internal LibNfc status =
 *   =0xFF" -> _NFDriverValidateEEPROM:771 "EEPROM validation failed (3/3)" ->
 *   _NFDriverLoadStackSteps:359 "Step 3 error : 0x1" -> _openDriver:1349 "Failed to start
 *   stack : 1".
 *
 * The visible loop is a plain write-then-verify: the one parameter that is forwarded (0x0002,
 * value 2c 01) comes back changed in the next read (it was f4 01 before), while every stripped
 * 0xA0xx keeps the value the chip had. The counter at ctx[3105] allows two retries and then
 * returns 0xFF, exactly the three "EEPROM validation failed (n/3)" lines of the log.
 *
 * gNfcCfg decides what the bridge does with the extended parameters of CORE_SET_CONFIG:
 *   0  legacy: strip every 0xA0xx, answer nothing (the 04.11 behaviour) - A/B only;
 *   1  shadow (default): strip them but remember id/length/value, and put the remembered value
 *      back into every CORE_GET_CONFIG_RSP that carries the parameter. The chip is not written;
 *      nfcd reads back exactly what it wrote, which is what the validation compares;
 *   2  forward: hand the extended parameters to the PN553 verbatim (except 0xA0BF, 0xA013 and
 *      the 0xA1xx ids this firmware does not know) and keep no shadow - the other A/B.
 */
static uint32_t gNfcCfg = 1;            /* vayu_nfc_cfg: 0 = legacy strip, 1 = shadow (default), 2 = forward to the chip */
static uint32_t gNfcCfg09;              /* vayu_nfc_cfg09=1 (default 0): rebuild status!=0 CORE_GET_CONFIG_RSP when all ids are in shadow */
static uint32_t gNfcA1xx;               /* vayu_nfc_a1xx=1 (default 0): well-formed 8-byte status 09 for 0xA1xx GET_CONFIG */
static uint32_t gNfcCfgA1;              /* vayu_nfc_cfgA1=1 (default 0): synthetic 00 answer for bare 0xA1xx GET_CONFIG */
static uint32_t gNfcRfLog;              /* vayu_nfc_rflog=1 (default 0): decode RF_DISCOVER/ACTIVATED/DEACTIVATE NTFs */
#define kNfcA1xxMax 8
#define kNfcUnsupportedMax 8
static uint16_t gNfcUnsupportedIds[kNfcUnsupportedMax];
static unsigned gNfcUnsupportedCount;
static struct {
	uint16_t id;
	unsigned before_index;
} gNfcPendingInject[kNfcUnsupportedMax];
static unsigned gNfcPendingInjectCount;

/* ---- f31: the NCI/NDEF decoders of bsd/sys/vayu_nfc_ndef.h (vayu_nfc_ndef=1) ------------------- */

/*
 * vayu_nfc_ndef=1. nfcd is the reader of a tag, so the tag's whole NDEF passes through this bridge
 * as data packets on the static RF connection: the READ command on its way to the PN553, the
 * sixteen bytes and their status on the way back. Nothing here changes a packet -- the arrays are
 * filled from bytes that pass -- and with vayu_nfc_ndef=0 (the default) not one line of it runs,
 * so every other argument of this file and of bsd/dev/vayu_nfc.c behaves exactly as in f30.
 *
 * What it adds, in one line each: RF_DISCOVER_NTF (61 03), RF_INTF_ACTIVATED_NTF (61 05: the
 * discovery id, interface, protocol, technology, UID, SAK, ATQA and ATS of the tag) and
 * RF_DEACTIVATE_NTF (61 06), both CORE_RESET_NTF layouts (60 00 -- NCI 2.0's Status, Trigger and
 * Configuration Status in front of the version, report 04 §3.6) and, for a Type 2 tag, the NDEF TLV
 * of the area nfcd read: its capability container, the TLV's length and the record decoded (text,
 * URI, MIME). The parsers are the host-tested ones of the header (test_f31_nfc_ndef.c).
 *
 * The Type 2 side, spelled out: nfcd reads page 0 (the capability container sits in its bytes
 * 12..15) and then sixteen bytes at a time from page 4 on; the page it asked for is remembered
 * from its own READ (30h page) in filter(), and each answer (sixteen bytes plus the 00h status) is
 * put back at (page - 4) * 4. The TLV walk of the header refuses a value that runs past what has
 * arrived, so ndefT2TReport() simply waits for the next answer.
 */
static uint32_t gNfcNdef;               /* vayu_nfc_ndef=1: decode the tag packets as they pass */
static uint8_t  gNdefResetLayout;       /* the CORE_RESET_RSP's shape, for the NTF after it */
static uint8_t  gNdefT2TArea[256];      /* the Type 2 data area from page 4 on, as nfcd read it */
static uint32_t gNdefT2TBlocks;         /* bit n: the sixteen bytes at 16 * n of the area arrived */
static uint8_t  gNdefT2TPage;           /* the page nfcd's last READ asked for */
static uint8_t  gNdefT2TCC[4];          /* page 3's capability container, learned from page 0 */
static bool     gNdefT2TActive;         /* a Type 2 tag is activated on the static connection */
static bool     gNdefT2THaveCC;
static bool     gNdefReported;          /* this activation's NDEF was printed */
static bool     gNdefSaidNothing;       /* ... or the area carried none, and that was printed */

static void
ndefT2TReset(void)
{
	memset(gNdefT2TArea, 0, sizeof(gNdefT2TArea));
	gNdefT2TBlocks = 0;
	gNdefT2TPage = 0;
	gNdefT2TActive = false;
	gNdefT2THaveCC = false;
	gNdefReported = false;
	gNdefSaidNothing = false;
}

/* The contiguous prefix of the area that has arrived, capped at the container's own size. */
static unsigned
ndefT2TLength(void)
{
	unsigned length = 0;

	while (length + 16 <= sizeof(gNdefT2TArea) &&
	    (gNdefT2TBlocks & (1UL << (length / 16))) != 0) {
		length += 16;
	}
	if (gNdefT2THaveCC) {
		struct vndef_t2t_cc cc;

		if (vndef_t2t_cc_parse(gNdefT2TCC, (unsigned)sizeof(gNdefT2TCC), &cc) &&
		    length > cc.capacity) {
			length = cc.capacity;
		}
	}
	return length;
}

/* The NDEF of the gathered area, once: the header's TLV walk and its record decoder. */
static void
ndefT2TReport(void)
{
	const uint8_t *message = 0;
	unsigned message_length = 0;
	unsigned length = ndefT2TLength();
	char line[VNDEF_NDEF_TEXT_MAX + 64];
	struct vndef_t2t_cc cc;

	if (gNdefReported || gNdefSaidNothing || length == 0) {
		return;
	}
	if (vndef_t2t_find_ndef(gNdefT2TArea, length, &message, &message_length) != 1) {
		return;                 /* the TLV has not arrived whole yet, or there is none */
	}
	(void)vndef_format_ndef(line, sizeof(line), message, message_length);
	if (gNdefT2THaveCC && vndef_t2t_cc_parse(gNdefT2TCC, (unsigned)sizeof(gNdefT2TCC), &cc)) {
		stockholmLog("MiniAppleStockholm: ndef: T2T tag: %u-byte area, write access %02x, "
		    "NDEF TLV %u bytes: %s\n", cc.capacity, cc.access & 0x0fu, message_length, line);
	} else {
		stockholmLog("MiniAppleStockholm: ndef: T2T tag: NDEF TLV %u bytes: %s\n",
		    message_length, line);
	}
	gNdefReported = true;
}

/*
 * nfcd's own command on its way to the chip: a Type 2 READ (30h page) says where the answer that
 * follows belongs. Read-only, like everything else here.
 */
static void
ndefNoteCommand(const uint8_t *packet, unsigned length)
{
	if (gNfcNdef == 0 || length < 5 || (packet[0] >> 5) != 0) {
		return;                 /* not a data packet */
	}
	if (length - 3 == 2 && packet[3] == 0x30) {
		gNdefT2TPage = packet[4];
	}
}

/* One packet from the chip: the notifications, the CORE_RESET pair, and the Type 2 answer. */
static void
ndefWatchRx(const uint8_t *packet, unsigned length)
{
	char line[256];
	struct vndef_discover discover;
	struct vndef_activated activated;
	struct vndef_deactivate deactivate;
	struct vndef_core_reset_rsp rsp;

	if (gNfcNdef == 0 || packet == NULL || length < 3) {
		return;
	}
	if (vndef_parse_rf_discover_ntf(packet, length, &discover)) {
		(void)vndef_format_discover(line, sizeof(line), &discover);
		stockholmLog("MiniAppleStockholm: ndef: RF_DISCOVER_NTF (61 03): %s\n", line);
		return;
	}
	if (vndef_parse_rf_intf_activated_ntf(packet, length, &activated)) {
		ndefT2TReset();
		(void)vndef_format_tag(line, sizeof(line), &activated);
		stockholmLog("MiniAppleStockholm: ndef: RF_INTF_ACTIVATED_NTF (61 05): %s\n", line);
		if (activated.rf_protocol == VNDEF_PROTO_T2T &&
		    activated.rf_interface == VNDEF_IF_FRAME) {
			gNdefT2TActive = true;
			stockholmLog("MiniAppleStockholm: ndef: a Type 2 tag: its NDEF is TLV 03h "
			    "from page 4 on, its size in the container of page 3\n");
		} else if (activated.rf_protocol == VNDEF_PROTO_ISO_DEP) {
			uint8_t apdu[16];
			unsigned got = vndef_t4t_apdu_select_ndef_app(apdu, (unsigned)sizeof(apdu), 0);

			stockholmLog("MiniAppleStockholm: ndef: an ISO-DEP tag: its NDEF is the file "
			    "E104h after SELECT AID %02x %02x %02x %02x %02x %02x %02x (%u-byte "
			    "command, built by the header's Type 4 helper)\n",
			    apdu[5], apdu[6], apdu[7], apdu[8], apdu[9], apdu[10], apdu[11], got);
		}
		return;
	}
	if (vndef_parse_rf_deactivate_ntf(packet, length, &deactivate)) {
		stockholmLog("MiniAppleStockholm: ndef: RF_DEACTIVATE_NTF (61 06): type %u (%s), "
		    "reason %#x\n", deactivate.type, vndef_deactivate_name(deactivate.type),
		    deactivate.reason);
		ndefT2TReport();
		if (gNdefT2TActive && !gNdefReported && !gNdefSaidNothing && ndefT2TLength() != 0) {
			stockholmLog("MiniAppleStockholm: ndef: the %u-byte Type 2 area carried no "
			    "NDEF TLV\n", ndefT2TLength());
			gNdefSaidNothing = true;
		}
		ndefT2TReset();
		return;
	}
	if (vndef_frame_mt(packet) == 2 && vndef_frame_gid(packet) == VNDEF_GID_CORE &&
	    vndef_frame_oid(packet) == VNDEF_OID_CORE_RESET) {
		if (vndef_parse_core_reset_rsp(packet, length, &rsp)) {
			gNdefResetLayout = rsp.layout;
			stockholmLog("MiniAppleStockholm: ndef: CORE_RESET_RSP: %s, status %#x, "
			    "version %#x\n", rsp.layout == VNDEF_LAYOUT_NCI2 ? "NCI 2.0" : "NCI 1.0",
			    rsp.status, rsp.version);
		}
		return;
	}
	if (vndef_ntf_kind(packet, length) == VNDEF_NTF_CORE_RESET) {
		struct vndef_core_reset reset;

		if (vndef_parse_core_reset_ntf(packet, length, gNdefResetLayout, &reset)) {
			(void)vndef_format_core_reset(line, sizeof(line), &reset);
			stockholmLog("MiniAppleStockholm: ndef: CORE_RESET_NTF (60 00): %s\n", line);
		}
		return;
	}
	/* A Type 2 answer: sixteen bytes and the status octet, put back where nfcd asked. */
	if (gNdefT2TActive && vndef_frame_mt(packet) == 0 && length >= 3 + 17) {
		if (packet[3 + 16] != 0x00) {
			return;         /* the tag refused the read: no data to keep */
		}
		if (gNdefT2TPage == 0) {
			memcpy(gNdefT2TCC, packet + 3 + 12, sizeof(gNdefT2TCC));
			gNdefT2THaveCC = true;
			stockholmLog("MiniAppleStockholm: ndef: page 0 read: capability container "
			    "%02x %02x %02x %02x\n", gNdefT2TCC[0], gNdefT2TCC[1], gNdefT2TCC[2],
			    gNdefT2TCC[3]);
		} else if (gNdefT2TPage >= VNDEF_T2T_FIRST_DATA_PAGE) {
			unsigned offset = (unsigned)(gNdefT2TPage - VNDEF_T2T_FIRST_DATA_PAGE) *
			    VNDEF_T2T_PAGE;

			if (offset + 16 <= sizeof(gNdefT2TArea)) {
				memcpy(gNdefT2TArea + offset, packet + 3, 16);
				gNdefT2TBlocks |= 1UL << (offset / 16);
				ndefT2TReport();
			}
		}
	}
}

static bool
nfcUnsupportedHas(uint16_t id)
{
	for (unsigned i = 0; i < gNfcUnsupportedCount; i++) {
		if (gNfcUnsupportedIds[i] == id) return true;
	}
	return false;
}

static void
nfcUnsupportedAdd(uint16_t id)
{
	if (nfcUnsupportedHas(id)) return;
	if (gNfcUnsupportedCount < kNfcUnsupportedMax) {
		gNfcUnsupportedIds[gNfcUnsupportedCount++] = id;
		stockholmLog("MiniAppleStockholm: cfg09: PN553 rejected 0x%04x (status 0x09); remembered as shadow-only (#%u)\n",
		    id, gNfcUnsupportedCount);
	}
}
#define kNfcCfgSlots    24              /* distinct extended parameters remembered */
#define kNfcCfgValueMax 8               /* every 0xA0xx value on this path is 1 or 2 bytes */
static struct {
	uint16_t id;
	uint8_t  len;
	uint8_t  value[kNfcCfgValueMax];
} gNfcCfgStore[kNfcCfgSlots];
static unsigned gNfcCfgUsed, gNfcCfgWrites, gNfcCfgSubs, gNfcCfgRefused;
#define NFC_SYNTH_FLUSH         0x1u
#define NFC_SYNTH_FWIF          0x2u
#define NFC_SYNTH_FWTYPE        0x4u
#define NFC_PROPFWD_FWIF        0x1u
#define NFC_PROPFWD_FWTYPE      0x2u
#define NFC_PROPFWD_STANDBY     0x4u
static int32_t  gLogConns[4] = { -1, -1, -1, -1 };      /* logical conn ids created by a successful CORE_CONN_CREATE_RSP */
static uint32_t gCreditsInjected, gCreditsErrors;
static uint8_t  gCtlReassembly[1024];
static size_t   gCtlReassemblyLength;
static uint32_t gFilterDecisions, gBridgeRxErrors, gForwardErrors, gAnswerErrors;

/*
 * N12: one line per frame, the whole frame, no limit. The old code printed the first 400
 * decisions and then every 20th; the TEST23C re-init alone spends 11, and the frame after that
 * (2F 00 01 01 at 00:40:51.631) fell into the hidden window - the one frame that ended the step.
 */
static void
filterLog(const uint8_t * packet, unsigned length, const char * decision)
{
	char hex[3 * 300 + 8];

	gFilterDecisions++;
	if (gNfcVerbose == 0) {
		return;
	}
	stockholmLog("MiniAppleStockholm: filter: %s -> %s\n",
	    hexAll(packet, length, hex, sizeof(hex)), decision);
}

/*
 * N11: CRC-16/CCITT-FALSE, the checksum of the SPMI transport iOS turns on with IO_STOCKHOLM_CRC.
 * phNciNfc_CalcCrc16 (libNFC_Comet 0x1f45f17ac) is the same table-driven CRC: poly 0x1021,
 * init 0xFFFF, no reflection, no final xor; phNciNfc_CoreUtilsAppendCrc 0x1f4550054 writes it
 * with rev16, i.e. big-endian. Reference: CRC16(40 00 03 00 10 00) = 0xFCAF, the "Calculated
 * CRC" of TEST22C.
 */
static uint16_t
nciCrc16(const uint8_t * bytes, unsigned length)
{
	uint16_t crc = 0xffff;

	for (unsigned i = 0; i < length; i++) {
		crc ^= (uint16_t)((uint16_t)bytes[i] << 8);
		for (unsigned bit = 0; bit < 8; bit++) {
			if ((crc & 0x8000) != 0) {
				crc = (uint16_t)((crc << 1) ^ 0x1021);
			} else {
				crc = (uint16_t)(crc << 1);
			}
		}
	}
	return crc;
}

static bool
spmiCrcEnabled(void)
{
	return gNfcCrc != 0 && gSpmiCrc != 0;
}

/*
 * One place that hands a complete NCI frame to nfcd. With the SPMI CRC on, the two checksum
 * bytes go after the frame; the chip itself never sees them (it is on the other side of the
 * bridge and the PN553 I2C link has no CRC). Every producer - the filter's answers, the
 * forwarded chip packets, the synthetic 60 06 credits and the synthetic 60 00 reset NTF -
 * must come through here, or nfcd rejects the frame with status 34 (0x22) and flushes TML.
 *
 * N12: every delivery is logged with the bytes that actually leave the bridge (frame + CRC),
 * not a sample. This is the only place that can prove what nfcd saw on the second cycle.
 */
static errno_t
deliverToNfcd(kern_ctl_ref ref, uint32_t unit, const uint8_t * packet, unsigned length,
    const char * what)
{
	uint8_t framed[262];
	char hex[3 * 270 + 8];
	errno_t error;

	if (spmiCrcEnabled() && length + 2 <= sizeof(framed)) {
		uint16_t crc = nciCrc16(packet, length);

		memcpy(framed, packet, length);
		framed[length] = (uint8_t)(crc >> 8);
		framed[length + 1] = (uint8_t)(crc & 0xff);
		gCrcAppended++;
		error = ctl_enqueuedata(ref, unit, framed, length + 2, 0);
		stockholmLog("MiniAppleStockholm: crc: %s %u bytes + crc %02x %02x (#%u)%s: %s\n", what,
		    length, framed[length], framed[length + 1], gCrcAppended,
		    error == 0 ? "" : " NOT DELIVERED",
		    hexAll(framed, length + 2, hex, sizeof(hex)));
		return error;
	}
	if (spmiCrcEnabled()) {
		stockholmLog("MiniAppleStockholm: crc: %s %u bytes does not fit with a CRC: sent plain "
		    "(#%u): %s\n", what, length, gCrcAppended, hexAll(packet, length, hex, sizeof(hex)));
	}
	error = ctl_enqueuedata(ref, unit, (void *)(uintptr_t)packet, length, 0);
	if (spmiCrcEnabled() || error != 0) {
		stockholmLog("MiniAppleStockholm: tx: %s %u bytes%s%s: %s\n", what, length,
		    spmiCrcEnabled() ? "" : " (plain, no CRC asked for)",
		    error == 0 ? "" : " NOT DELIVERED", hexAll(packet, length, hex, sizeof(hex)));
	}
	return error;
}

static void
answerNfcd(const uint8_t * bytes, unsigned length)
{
	kern_ctl_ref ref = gKctlRef;
	uint32_t unit = gKctlUnit;
	errno_t error;

	if (ref == NULL) return;
	error = deliverToNfcd(ref, unit, bytes, length, "answer");
	if (error != 0) {
		gAnswerErrors++;
		stockholmLog("MiniAppleStockholm: filter: answer of %u bytes not delivered: %d%s (#%u)\n",
		    length, error, error == ENOBUFS ? " (ENOBUFS)" : "", gAnswerErrors);
	}
}

static void
forwardPacket(const uint8_t * log_packet, unsigned log_length,
    const uint8_t * packet, unsigned length, const char * decision)
{
	char hex[3 * 270 + 8];
	errno_t error;

	filterLog(log_packet, log_length, decision);
	/*
	 * N12: the exact bytes the PN553 gets. "filter: ... -> forward" says what nfcd asked;
	 * this says what crossed the SPMI link after the rewrite (CRC stripped, params cut,
	 * hwspoof), and it is the line the next analysis needs when a chip answer looks wrong.
	 */
	stockholmLog("MiniAppleStockholm: pn553 <- %u bytes: %s\n", length,
	    hexAll(packet, length, hex, sizeof(hex)));
	error = vayu_nfc_bridge_send(packet, length);
	if (error != 0) {
		gForwardErrors++;
		stockholmLog("MiniAppleStockholm: filter: forward of %u bytes failed: %d%s (#%u)\n",
		    length, error, error == EIO ? " (EIO)" : "", gForwardErrors);
	}
}

static void
answerRejected(const uint8_t * packet, unsigned length, uint8_t first, uint8_t oid)
{
	uint8_t answer[4] = { first, oid, 0x01, 0x01 };
	char decision[32];

	snprintf(decision, sizeof(decision), "answer %02x %02x 01 01", first, oid);
	filterLog(packet, length, decision);
	answerNfcd(answer, sizeof(answer));
}

/*
 * The conn id in a successful 40 04 CORE_CONN_CREATE_RSP (payload: status, max data packet
 * payload size, number of connections, conn id...) is what phNciNfc_LogConnResp stores at
 * ctx+3392 (0x1f45432fc..0x1f4543320) and what HCI data packets then carry in byte 1.
 */
static void
rememberLogConn(uint8_t id)
{
	for (unsigned i = 0; i < sizeof(gLogConns) / sizeof(gLogConns[0]); i++) {
		if (gLogConns[i] == (int32_t)id) return;
	}
	for (unsigned i = 0; i < sizeof(gLogConns) / sizeof(gLogConns[0]); i++) {
		if (gLogConns[i] < 0) {
			gLogConns[i] = id;
			stockholmLog("MiniAppleStockholm: data: conn %u known (CORE_CONN_CREATE_RSP)\n", id);
			return;
		}
	}
	stockholmLog("MiniAppleStockholm: data: conn %u not remembered (table full)\n", id);
}

static bool
isLogConn(uint8_t id)
{
	for (unsigned i = 0; i < sizeof(gLogConns) / sizeof(gLogConns[0]); i++) {
		if (gLogConns[i] == (int32_t)id) return true;
	}
	return false;
}

/*
 * vayu_nfc_credits=N. A CORE_CONN_CREDITS_NTF is [60 06][03][count=1][conn id][credits]
 * (phNciNfc_LogConnNotifCB: payload[0] count, payload[1] conn id, payload[2] credits; the
 * credits are added to the per-connection entry at ctx+3393 and clamp at 254). The delay lets
 * nfcd process the 40 04 first: the registration for credits happens in
 * phNciNfc_RegForConnCredits, called from the HCI send that runs *after* the connect callback.
 */
static void
injectConnCredits(kern_ctl_ref ref, uint32_t unit, uint8_t conn)
{
	uint8_t ntf[6] = { 0x60, 0x06, 0x03, 0x01, conn, (uint8_t)gNfcCredits };
	errno_t error;

	IOSleep(20);
	if (gKctlRef != ref) return;
	error = deliverToNfcd(ref, unit, ntf, sizeof(ntf), "credits");
	if (error == 0) {
		gCreditsInjected++;
		stockholmLog("MiniAppleStockholm: credits: synthetic 60 06 03 01 %02x %02x "
		    "(conn %u, %u credits, #%u)\n", conn, (uint8_t)gNfcCredits, conn,
		    gNfcCredits, gCreditsInjected);
	} else {
		gCreditsErrors++;
		stockholmLog("MiniAppleStockholm: credits: 60 06 for conn %u not delivered: %d%s (#%u)\n",
		    conn, error, error == ENOBUFS ? " (ENOBUFS)" : "", gCreditsErrors);
	}
}

/*
 * CORE_SET_CONFIG_CMD: payload = [count][params], a param = [id][len][value]. NXP's extended
 * ids take two id bytes, the first 0xA0; the PN553 answers those, the firmware here does not
 * know them, so they are stripped and the count and the length are rebuilt.
 *
 * N15: stripping them is also why step 3 of the stack load fails, because nfcd writes a
 * configuration and then reads it back (see gNfcCfg). In the shadow mode the value is recorded
 * here and delivered to nfcd again in nfcCfgRewriteGetConfig(); in the forward mode the
 * parameter is kept in the rebuilt frame unless the PN553 is known not to know it.
 */
static void
nfcCfgRemember(uint16_t id, const uint8_t * value, unsigned length)
{
	unsigned i;

	if (length > kNfcCfgValueMax) {
		gNfcCfgRefused++;
		stockholmLog("MiniAppleStockholm: cfg: 0x%04x has %u bytes, more than the %u-byte shadow "
		    "slot; not remembered (#%u)\n", id, length, (unsigned)kNfcCfgValueMax, gNfcCfgRefused);
		return;
	}
	for (i = 0; i < gNfcCfgUsed; i++) {
		if (gNfcCfgStore[i].id == id) break;
	}
	if (i == gNfcCfgUsed) {
		if (gNfcCfgUsed == kNfcCfgSlots) {
			gNfcCfgRefused++;
			stockholmLog("MiniAppleStockholm: cfg: no free shadow slot for 0x%04x (#%u)\n",
			    id, gNfcCfgRefused);
			return;
		}
		gNfcCfgUsed++;
	}
	gNfcCfgStore[i].id = id;
	gNfcCfgStore[i].len = (uint8_t)length;
	if (length != 0) memcpy(gNfcCfgStore[i].value, value, length);
	gNfcCfgWrites++;
	{
		char hex[3 * kNfcCfgValueMax + 8];

		stockholmLog("MiniAppleStockholm: cfg: shadow 0x%04x = %s (%u byte(s), #%u; the chip is "
		    "not written, vayu_nfc_cfg=1)\n", id,
		    hexAll(value, length, hex, sizeof(hex)), length, gNfcCfgWrites);
	}
}

static const uint8_t *
nfcCfgLookup(uint16_t id, unsigned * length)
{
	unsigned i;

	for (i = 0; i < gNfcCfgUsed; i++) {
		if (gNfcCfgStore[i].id == id) {
			*length = gNfcCfgStore[i].len;
			return gNfcCfgStore[i].value;
		}
	}
	*length = 0;
	return NULL;
}

static void
filterSetConfig(const uint8_t * packet, unsigned length)
{
	uint8_t rebuilt[260];
	unsigned payload = packet[2];
	unsigned end = 3 + payload;
	unsigned input = 4, written = 0, kept = 0, stripped = 0, kept_extended = 0;
	unsigned count;
	bool saw_a0bf = false;
	char decision[48];

	/*
	 * N9: 20 02 05 01 A0 BF 01 01 is the whole work of _NFDriverEnableCRC (libPN548_API
	 * 0x1f13e65f0, step 2 of _NFDriverLoadStackSteps 0x1f13e4eb8). It reaches Comet as ioctl
	 * 226 (0xE2): phLibNfc_Ioctl_PropSetCrcChkConfig 0x1f455a194 ->
	 * phLibNfc_SM_IoctlCrcChkConfigTrans 0x1f4555808, which writes the parameter id itself -
	 * 0x1f4555888 mov w8,#49056 (0xBFA0); 0x1f455588c strh w8,[x1,#216]! - then length 1
	 * (0x1f4555894) and the value from the ioctl input (0x1f45558a0). So 0xA0BF is the NXP
	 * "NFCC CRC check configuration" parameter, value 1 = enable; it is not an RF parameter and
	 * not an OID. The PN553 answers 40 02 02 05 00 (status 0x05 SYNTAX_ERROR: the id is in no
	 * PN553 NXP configuration at all), and Comet resends five times ("Resend Count Reached")
	 * before "IoctlSetPropRfCfgComplete: Failed" / "Step 2 error : 0x1" (TEST21).
	 *
	 * The value is not what the stack needs: every SET_CONFIG status other than 0 (and 147 in
	 * one internal case) is failure (0x1f456bbbc cbz w20 / cmp w20,#147), so a local status 0 is
	 * all that is required; phLibNfc_IoctlSetPropRfCfgComplete then advances the sequence and
	 * re-inits the NFCC. Answer success locally (default). The completion then asks the host for
	 * CRC via phTmlNfc_IoCtl 70 (0x1f456bd94) -> setsockopt IO_STOCKHOLM_CRC, which ctlSetopt
	 * only logs: the SPMI link stays plain NCI, no CRC bytes are added or expected.
	 */
	if (length == 8 && packet[2] == 5 && packet[3] == 1 && packet[4] == 0xa0 && packet[5] == 0xbf &&
	    packet[6] == 1) {
		if (gNfcA0bf == 1) {
			/* TEST21 behaviour, kept for A/B: the PN553 answers 40 02 02 05 00. */
			stockholmLog("MiniAppleStockholm: a0bf: forwarding 20 02 05 01 a0 bf 01 %02x to the chip "
			    "(vayu_nfc_a0bf=1; the PN553 is expected to answer status 05)\n", packet[7]);
			forwardPacket(packet, length, packet, length, "forward (keep A0BF, strip 0)");
			return;
		}
		if (gNfcA0bf == 3) {
			/*
			 * H9-a probe: phNciNfc_BuildPropConfigParams 0x1f45eb1d4 builds the same id with a
			 * TWO-byte value (0x1f45eb40c mov w2,#41151; 0x1f45eb410 mov w3,#2). Ask the chip
			 * that form with value 0x0000 - even if it accepts, CRC stays off on the wire.
			 */
			static const uint8_t probe[] = {
				0x20, 0x02, 0x06, 0x01, 0xa0, 0xbf, 0x02, 0x00, 0x00
			};

			stockholmLog("MiniAppleStockholm: a0bf: probing the 2-byte form 20 02 06 01 a0 bf 02 00 00 "
			    "(vayu_nfc_a0bf=3; a 40 02 03 00 00 .. means the PN553 knows the parameter)\n");
			forwardPacket(packet, length, probe, sizeof(probe), "forward (A0BF 2-byte probe)");
			return;
		}
		{
			static const uint8_t ok[] = { 0x40, 0x02, 0x02, 0x00, 0x00 };

			stockholmLog("MiniAppleStockholm: a0bf: local success 40 02 02 00 00 for "
			    "20 02 05 01 a0 bf 01 %02x (NFCC CRC check config; nothing sent to the PN553)\n",
			    packet[7]);
			filterLog(packet, length, "answer 40 02 02 00 00 (A0BF local)");
			answerNfcd(ok, sizeof(ok));
			return;
		}
	}
	if (payload < 1 || length < 4 || length != end) {
		answerRejected(packet, length, 0x40, 0x02);
		return;
	}
	count = packet[3];
	rebuilt[0] = packet[0];
	rebuilt[1] = packet[1];
	for (unsigned i = 0; i < count; i++) {
		unsigned start = input;
		unsigned parameter_length, parameter_bytes;
		bool extended, keep_extended = false;

		if (input >= end) {
			answerRejected(packet, length, 0x40, 0x02);
			return;
		}
		/*
		 * N11: NXP's extended ids are two bytes and the first one is 0xA0 or 0xA1
		 * (phNciNfc_ProcessRfParams 0x1f45eb608 takes 0xA0/0xA1 that way). The PN553 knows
		 * only some 0xA0xx; nothing with 0xA1. Step 5 of _NFDriverLoadStackSteps
		 * (_NFDriverEnableWriteCounters 0x1f13e6cb0) asks for 0xA154 with
		 * "A1 54 01 01" through ioctl 0x90A1 and step 10 (_NFDriverSetupRFClockTimeout
		 * 0x1f13e73e4) computes its id at run time; both must be stripped, not forwarded.
		 */
		extended = packet[input] >= 0xa0;
		if (extended) {
			if (input + 1 >= end) {
				answerRejected(packet, length, 0x40, 0x02);
				return;
			}
			/*
			 * N9: 0xA0BF is the NFCC CRC check parameter (see the block above). Only
			 * vayu_nfc_a0bf=1 forwards it; in the default mode it is stripped like every
			 * other 0xA0xx and, when it was the only parameter, the whole command is
			 * answered locally with status 0.
			 */
			saw_a0bf = packet[input + 1] == 0xbf;
			keep_extended = gNfcA0bf == 1 && saw_a0bf;
			/*
			 * N15: vayu_nfc_cfg=2 forwards the rest of the 0xA0xx parameters to the
			 * PN553. 0xA013 is not in its configuration at all (the chip answers
			 * 40 03 05 09 01 a0 13 00, status 0x09, to a GET_CONFIG that names it and
			 * nfcd then drops it from the list), and nothing with 0xA1 exists on this
			 * firmware (0xA154 is NXP's write-counter id), so those two stay local.
			 */
			if (gNfcCfg == 2 && !saw_a0bf && packet[input] == 0xa0 && packet[input + 1] != 0x13) {
				keep_extended = true;
			}
			input += 2;
		} else {
			input++;
		}
		if (input >= end) {
			answerRejected(packet, length, 0x40, 0x02);
			return;
		}
		parameter_length = packet[input++];
		if (input + parameter_length > end) {
			answerRejected(packet, length, 0x40, 0x02);
			return;
		}
		if (extended && !keep_extended && gNfcCfg == 1 && !saw_a0bf) {
			nfcCfgRemember((uint16_t)((packet[start] << 8) | packet[start + 1]),
			    packet + input, parameter_length);
		}
		parameter_bytes = input - start + parameter_length;
		if (extended && !keep_extended) {
			stripped++;
		} else {
			if (4 + written + parameter_bytes > sizeof(rebuilt)) {
				answerRejected(packet, length, 0x40, 0x02);
				return;
			}
			memcpy(rebuilt + 4 + written, packet + start, parameter_bytes);
			written += parameter_bytes;
			kept++;
			if (keep_extended) kept_extended++;
		}
		input += parameter_length;
	}
	if (input != end) {
		answerRejected(packet, length, 0x40, 0x02);
		return;
	}
	rebuilt[2] = (uint8_t)(1 + written);
	rebuilt[3] = (uint8_t)kept;
	if (kept == 0) {
		static const uint8_t ok[] = { 0x40, 0x02, 0x02, 0x00, 0x00 };

		if (saw_a0bf) {
			stockholmLog("MiniAppleStockholm: a0bf: local success 40 02 02 00 00 (mixed SET_CONFIG, "
			    "%u parameter(s) stripped, nothing sent to the PN553)\n", stripped);
		}
		if (gNfcCfg == 1 && stripped != 0) {
			stockholmLog("MiniAppleStockholm: cfg: %u extended parameter(s) remembered, SET_CONFIG "
			    "answered 40 02 02 00 00 locally (vayu_nfc_cfg=1 shadow)\n", stripped);
		}
		filterLog(packet, length, "answer 40 02 02 00 00");
		answerNfcd(ok, sizeof(ok));
		return;
	}
	if (kept_extended != 0) {
		snprintf(decision, sizeof(decision), "forward (keep %u 0xA0xx, strip %u)",
		    kept_extended, stripped);
	} else if (stripped != 0) {
		snprintf(decision, sizeof(decision), "strip %u", stripped);
	} else {
		snprintf(decision, sizeof(decision), "forward");
	}
	forwardPacket(packet, length, rebuilt, 4 + written, decision);
}

/*
 * CORE_GET_CONFIG_CMD. The first config nfcd reads after the init sequence is 0xA00F, the
 * controller's EEPROM user data. iOS 16.5 (libNFC_Comet 20F66) expects a 64-byte value
 * there and nothing else: phNciNfc_ProcessRfParams 0x1f45eb608 takes a 0xA0/0xA1 parameter
 * as a two-byte id and the length from the third byte (0x1f45ebc78 ldrb w8,[x10,#2]!,
 * 0x1f45ebc80 cbz), and its 0xA00F branch is 0x1f45ebe7c (ldrb w8,[x23,#1]; cmp w8,#15),
 * 0x1f45ebe8c (cmp w8,#64; b.ne 0x1f45ecb00 -> w21=1). Any other length, including the
 * 0x20 bytes the PN553 sends, fails the parse; phLibNfc_GetEepromParamsProc 0x1f458f7c0
 * then runs with status 1 and returns 255 (0x1f458f7fc cbnz w20 -> 0x1f458f844), so
 * phLibNfc_Mgt_Initialize completes with 1 and _NFDriverLoadMW 0x1f13e5570 prints
 * "status=0x0001" (0x1f13e5bac) and "Stack load failed with 0x10" (via NFDriverLoadStack).
 *
 * Answer it locally with the 64-byte block phLibNfc_SetEepromParams 0x1f458fe84 writes
 * after a successful configuration: wCurrMwVer 0x0134 (0x1f458ff00), wCurrFwVer (read only
 * by the "EEPROM User param - wCurrFwVer" log line, 0x1f458f910), bConfig 0xC3C3A5A5 which
 * makes phLibNfc_GetEepromParamsProc 0x1f458f9bc say "Skipping set config" and advance the
 * sequence by five steps, then 56 zero bytes - the same 8 + 56 layout SetEepromParams
 * zeroes and fills at ctx+4053 (= the descriptor's A00F value, ctx+3440+613). The chip is
 * still asked nothing: every CORE_SET_CONFIG carrying an 0xA0xx parameter is stripped in
 * filterSetConfig(), so the PN553's own 32-byte 0xA00F is never a source of truth here.
 */
static void
filterGetConfig(const uint8_t * packet, unsigned length)
{
	/*
	 * N14: the SE map, the other half of the NFCEE wall. nfcd asks for the two NXP
	 * parameters in one command:
	 *   20 03 05 02 a0 ec a0 ed      (payload length 5: count 2, two-byte ids)
	 * The PN553 answers 40 03 0a 00 02 a0 ec 01 01 a0 ed 01 00 - A0EC=1 (eSE present),
	 * A0ED=0 (TEST14R, receipts/2026-10-23-vayu-backup-fw-hwruns.md:679). With A0EC=1,
	 * phLibNfc_GetNfceeIntfCfgProc 0x1f45903fc leaves ctx[325]=3, and the "no SE" branch of
	 * the init (0x1f45533e0, taken only when ctx[325..328] are all 2) is skipped; a local
	 * 42 00 02 00 00 then sits 9.118 s until phLibNfc_InitCompleteWdTimer 0x1f4559874 gives
	 * up (TEST15). Reporting the SE away here makes the bridge's 0-NFCEE answer agree with
	 * the map nfcd builds, and the init goes to "Init Comp- Static feature config"
	 * (0x1f4553444) without HCI/eSE traffic:
	 *   A0EC=0 -> ctx[325]=2 (0x1f459043c)   A0ED=0 -> ctx[326]=2 (0x1f4590474)
	 *   ctx[327]=2 for hw 6..8 (ctx[2810] is only set for hw 0x1d), ctx[328]=2.
	 * The values come from the same parse the chip's answer goes through:
	 * phNciNfc_ProcessRfParams stores A0EC/A0ED at ctx+1174/ctx+1176 (offsets 0x98c218,
	 * 0x98c278). vayu_nfc_se=0 restores the chip's own answer.
	 */
	if (gNfcFwVer != 0 && length == 10 && packet[0] == 0x20 && packet[1] == 0x03 &&
	    packet[2] == 0x07 && packet[3] == 0x03 &&
	    packet[4] == 0xa0 && packet[5] == 0x1a &&
	    packet[6] == 0xa0 && packet[7] == 0x1b &&
	    packet[8] == 0xa0 && packet[9] == 0x1c) {
		/* f30 (vayu_nfc_fwver=2): payload is 2 + 3*4 = 14 (0x0e) bytes, not 0x0b (which truncated A01C!). */
		uint8_t fwver_rsp[17] = {
			0x40, 0x03, vayu_f46_15_nfcd_fwver_payload_len(gNfcFwVer, gNfcNoDlLoop), 0x00, 0x03,
			0xa0, 0x1a, 0x01, 0x00,
			0xa0, 0x1b, 0x01, 0x00,
			0xa0, 0x1c, 0x01, 0x00,
		};
		filterLog(packet, length, gNfcFwVer >= 2
		    ? "answer 40 03 0e .. a01a/1b/1c (vayu_nfc_fwver=2)"
		    : "answer 40 03 0b .. a01a/1b/1c (vayu_nfc_fwver=1)");
		stockholmLog("MiniAppleStockholm: fwver: A01A/A01B/A01C answered locally (vayu_nfc_fwver=%u, len=0x%02x)\n",
		    gNfcFwVer, fwver_rsp[2]);
		answerNfcd(fwver_rsp, sizeof(fwver_rsp));
		return;
	}
	if (gNfcSe != 0 && length == 8 && packet[2] == 5 && packet[3] == 2 &&
	    packet[4] == 0xa0 && packet[5] == 0xec && packet[6] == 0xa0 && packet[7] == 0xed) {
		uint8_t no_se[13] = {
			0x40, 0x03, 0x0a, 0x00, 0x02, 0xa0, 0xec, 0x01, 0x00, 0xa0, 0xed, 0x01, 0x00
		};
		/*
		 * N16: with vayu_nfc_se=1 the answer is 00/00 even when nfcd has just written
		 * A0EC/A0ED itself (run 1062: a0ec=00, a0ed=01). Echoing the write back is what
		 * kept ctx[326]=3 and skipped the "no SE" branch; see the gNfcSe block. Mode 2 is
		 * the N15 behaviour (read-back must agree with the shadow), for the A/B run.
		 */
		if (gNfcVse != 0) {
			no_se[8] = 0x01;        /* A0EC=01 (virtual eSE/SWP present) */
			no_se[12] = 0x00;       /* A0ED=00 */
			filterLog(packet, length, "answer 40 03 0a .. a0 ec=01 a0 ed=00 (vayu_nfc_vse)");
			stockholmLog("MiniAppleStockholm: vse: A0EC/A0ED answered 01/00 locally (vayu_nfc_vse=1)\n");
			answerNfcd(no_se, sizeof(no_se));
			return;
		}
		if (gNfcSe >= 2) {
			unsigned ec_length = 0, ed_length = 0;
			const uint8_t * ec = nfcCfgLookup(0xa0ec, &ec_length);
			const uint8_t * ed = nfcCfgLookup(0xa0ed, &ed_length);

			if (ec != NULL && ec_length >= 1) no_se[8] = ec[0];
			if (ed != NULL && ed_length >= 1) no_se[12] = ed[0];
		}
		filterLog(packet, length, "answer 40 03 0a .. a0 ec/a0 ed (SYNTHETIC, no SE)");
		stockholmLog("MiniAppleStockholm: se: A0EC/A0ED answered %02x/%02x locally (vayu_nfc_se=%u, "
		    "%s; phLibNfc_GetNfceeIntfCfgProc 0x1f45903fc turns 0/0 into ctx[325]=ctx[326]=2)\n",
		    no_se[8], no_se[12], gNfcSe,
		    gNfcSe >= 2 ? "the N15 shadow wins" : "the shadow is not echoed");
		answerNfcd(no_se, sizeof(no_se));
		return;
	}
	if (gNfcSe != 0 && length == 6 && packet[2] == 4 && packet[3] == 1 &&
	    packet[4] == 0xa0 && (packet[5] == 0xec || packet[5] == 0xed)) {
		uint8_t one[9] = { 0x40, 0x03, 0x06, 0x00, 0x01, 0xa0, packet[5], 0x01, 0x00 };
		unsigned shadow_length = 0;
		const uint8_t * shadow = gNfcSe >= 2 ?
		    nfcCfgLookup((uint16_t)(0xa000u | packet[5]), &shadow_length) : NULL;

		if (shadow != NULL && shadow_length >= 1) one[8] = shadow[0];
		filterLog(packet, length, "answer 40 03 06 .. a0 ec|ed (SYNTHETIC, no SE)");
		answerNfcd(one, sizeof(one));
		return;
	}
	/* 20 03 03 01 a0 0f: one parameter, 0xA00F, no value. */
	if (length == 6 && packet[2] == 3 && packet[3] == 1 && packet[4] == 0xa0 && packet[5] == 0x0f) {
		static const uint8_t eepromUserData[64] = {
			0x34, 0x01,             /* wCurrMwVer = 0x0134, as phLibNfc_SetEepromParams writes it */
			0x00, 0x00,             /* wCurrFwVer: read only by phLibNfc_LogEepromUserData */
			0xa5, 0xa5, 0xc3, 0xc3, /* bConfig = 0xC3C3A5A5: "Skipping set config" */
		};
		uint8_t answer[3 + 1 + 1 + 3 + sizeof(eepromUserData)];

		answer[0] = 0x40;                       /* CORE_GET_CONFIG_RSP */
		answer[1] = 0x03;
		answer[2] = (uint8_t)(sizeof(answer) - 3);
		answer[3] = 0x00;                       /* status OK */
		answer[4] = 0x01;                       /* one parameter */
		answer[5] = 0xa0;                       /* 0xA00F */
		answer[6] = 0x0f;
		answer[7] = (uint8_t)sizeof(eepromUserData);
		memcpy(answer + 8, eepromUserData, sizeof(eepromUserData));
		filterLog(packet, length, "answer 40 03 45 .. a0 0f 40 (64-byte EEPROM user data)");
		answerNfcd(answer, sizeof(answer));
		return;
	}
	if (gNfcCfgA1 != 0 && length == 6 && packet[0] == 0x20 && packet[1] == 0x03 &&
	    packet[2] == 3 && packet[3] == 1 && packet[4] == 0xa1) {
		uint8_t local[9] = { 0x40, 0x03, 0x06, 0x00, 0x01, 0xa1, packet[5], 0x01, 0x00 };
		filterLog(packet, length, "answer 40 03 06 .. a1 xx = 00 (cfgA1)");
		stockholmLog("MiniAppleStockholm: cfgA1: 0x%04x answered 00 locally (vayu_nfc_cfgA1=1)\n",
		    (unsigned)(0xa100u | packet[5]));
		answerNfcd(local, sizeof(local));
		return;
	}
	if (gNfcA1xx != 0 && length >= 6 && packet[0] == 0x20 && packet[1] == 0x03 &&
	    (unsigned)packet[2] + 3 == length) {
		unsigned count = packet[3], in = 4, entries = 0, w = 5;
		uint8_t answer[3 + 2 + kNfcA1xxMax * 3];
		bool all = count != 0 && count <= kNfcA1xxMax;

		answer[0] = 0x40;
		answer[1] = 0x03;
		answer[3] = 0x09;
		for (unsigned i = 0; all && i < count; i++) {
			if (in + 1 >= length || packet[in] != 0xa1) { all = false; break; }
			answer[w++] = packet[in];
			answer[w++] = packet[in + 1];
			answer[w++] = 0x00;
			entries++;
			in += 2;
		}
		if (all && in == length && entries != 0) {
			answer[2] = (uint8_t)(w - 3);
			answer[4] = (uint8_t)entries;
			filterLog(packet, length, "answer 40 03 .. 09 (well-formed 0xA1xx refusal)");
			stockholmLog("MiniAppleStockholm: a1xx: %u 0xA1xx id(s) answered locally with well-formed status 09\n", entries);
			answerNfcd(answer, w);
			return;
		}
	}
	if (gNfcCfg09 != 0 && gNfcCfg == 1 && gNfcUnsupportedCount != 0 &&
	    length >= 5 && packet[0] == 0x20 && packet[1] == 0x03 && (unsigned)packet[2] + 3 == length) {
		uint8_t stripped[260];
		unsigned count = packet[3];
		unsigned in = 4, out_len = 4, fwd_count = 0;
		unsigned inj_count = 0;
		bool ok = true;

		stripped[0] = 0x20;
		stripped[1] = 0x03;
		for (unsigned i = 0; i < count; i++) {
			uint16_t id;
			unsigned id_bytes, slen = 0;

			if (in >= length) { ok = false; break; }
			if (packet[in] >= 0xa0) {
				if (in + 1 >= length) { ok = false; break; }
				id = (uint16_t)((packet[in] << 8) | packet[in + 1]);
				id_bytes = 2;
			} else {
				id = packet[in];
				id_bytes = 1;
			}
			if (nfcUnsupportedHas(id) && nfcCfgLookup(id, &slen) != NULL &&
			    inj_count < kNfcUnsupportedMax) {
				gNfcPendingInject[inj_count].id = id;
				gNfcPendingInject[inj_count].before_index = fwd_count;
				inj_count++;
			} else {
				if (out_len + id_bytes > sizeof(stripped)) { ok = false; break; }
				memcpy(stripped + out_len, packet + in, id_bytes);
				out_len += id_bytes;
				fwd_count++;
			}
			in += id_bytes;
		}
		if (ok && in == length && inj_count > 0) {
			if (fwd_count == 0) {
				uint8_t local[260];
				unsigned w = 5;
				bool loc_ok = true;

				local[0] = 0x40;
				local[1] = 0x03;
				local[3] = 0x00;
				local[4] = (uint8_t)inj_count;
				for (unsigned k = 0; k < inj_count; k++) {
					uint16_t id = gNfcPendingInject[k].id;
					unsigned slen = 0;
					const uint8_t * sval = nfcCfgLookup(id, &slen);
					unsigned idb = id >= 0xa000u ? 2u : 1u;
					if (sval == NULL || w + idb + 1 + slen > sizeof(local) || w + idb + 1 + slen - 3 > 255) {
						loc_ok = false; break;
					}
					if (idb == 2) { local[w++] = (uint8_t)(id >> 8); local[w++] = (uint8_t)(id & 0xff); }
					else { local[w++] = (uint8_t)id; }
					local[w++] = (uint8_t)slen;
					if (slen != 0) { memcpy(local + w, sval, slen); w += slen; }
				}
				gNfcPendingInjectCount = 0;
				if (loc_ok) {
					local[2] = (uint8_t)(w - 3);
					filterLog(packet, length, "answer 40 03 (cfg09 shadow-only local)");
					answerNfcd(local, w);
					return;
				}
			} else {
				gNfcPendingInjectCount = inj_count;
				stripped[2] = (uint8_t)(out_len - 3);
				stripped[3] = (uint8_t)fwd_count;
				stockholmLog("MiniAppleStockholm: cfg09: stripped %u unsupported shadow id(s) from CORE_GET_CONFIG_CMD (%u -> %u ids)\n",
				    inj_count, count, fwd_count);
				forwardPacket(packet, length, stripped, out_len, "forward (cfg09 stripped)");
				return;
			}
		}
	}
	gNfcPendingInjectCount = 0;
	forwardPacket(packet, length, packet, length, "forward");
}

/*
 * NFCEE management (GID 2). iOS 16.5's init asks NFCEE_DISCOVER (22 00) right after the
 * CORE_SET_CONFIG/GET_CONFIG block. Two facts decide what the bridge must do with it.
 *
 * 1. The response shape is [status][number of NFCEEs], payload length 2;
 *    phNciNfc_ProcessNfceeDiscoverRsp 0x1f45a3aa0 reads it at ctx+3360/3368:
 *      0x1f45a3ae0  ldr  w9, [x19, #3368]    ; payload length; >2 -> 255
 *      0x1f45a3aec  ldrb w8, [x8]            ; status
 *      0x1f45a3af0  cmp  w8, #0xf1           ; already started -> 81
 *      0x1f45a3af8  cbnz w8, 0x1f45a3b58     ; any other status -> 255
 *      0x1f45a3b24  ldrb w5, [x8, #1]        ; number of NFCEEs
 *      0x1f45a3b28  strb w5, [x19, #3545]
 *    TEST14's 42 00 01 01 (status 1) takes the 255 branch: "LibNfc Init/Re-init Failed"
 *    in 16 ms. TEST15's local 42 00 02 00 00 (status 0, count 0) passes this parser.
 *
 * 2. Count 0 nevertheless does not finish the init. phNciNfc_CompleteNfceeDiscoverSequence
 *    0x1f4555290 does register the 62 00 handler (0x1f4555310, handler
 *    phNciNfc_NfceeDiscNtfHandler 0x1f45a41a0) and calls phNciNfc_Notify 0x1f45d552c at
 *    0x1f45553cc at once - the branch at 0x1f4555380 is only the "DeRegistering for Nfcee
 *    Discover Notification" / stop-discovery path (ctx+4088 = 1 is set in
 *    phNciNfc_Nfcee_StartDiscovery 0x1f45ed4ec), it is not a timer. What then runs out is
 *    phLibNfc_InitCompleteWdTimer 0x1f4559874, armed by phLibNfc_InitializeComplete
 *    0x1f45533dc with 1000 ms and ctx+2752 = 8 retries (0x1f4559a2c); its callback
 *    phLibNfc_InitCompleteWdTimerCb 0x1f45d4674 restarts it at 0x1f45d477c (1000 ms) until
 *    the count is 0, then 0x1f45d48c0-0x1f45d48c8 calls phLibNfc_ReleaseLibNfcContext
 *    with 255 -> "LibNfc Init/Re-init Failed" 0x1f4593e20. 1 + 8 s = the 9.118 s silence of
 *    TEST15. The only thing that stops that timer is phLibNfc_staticFeatureCfgComplete
 *    0x1f4558880, which is reached from phLibNfc_NfceeInitializeComplete 0x1f459474c after
 *    the per-SE (HCI child device) init - i.e. iOS expects the discovery result to agree
 *    with its own SE map (A0EC=1/A0ED=0 -> ctx+325 = 3 at phLibNfc_GetNfceeIntfCfgProc
 *    0x1f45903fc, so the empty "no SE" path at 0x1f45533e0..0x1f455340c is not taken).
 *
 * So an empty list is only consistent when the controller itself says it has no NFCEE.
 * The PN553 keeps A0EC=1 because filterSetConfig() strips iOS's "A0EC=0/A0ED=1" write, and
 * its firmware is the only authority on what it really reports. Forward 22 00 (discover is
 * read only) and the 22 01 that follows when the chip reports an NFCEE; a local "0 NFCEE"
 * answer stays available for comparison, where 22 01 is refused as before.
 *
 * TEST15B (forward, job 0766) proved the point: the chip answered 42 00 02 00 01 and sent
 * 62 00 05 01 00 01 01 00 (id 0x01, status DISABLED, one protocol, no TLV); nfcd then sent
 * 20 04 06 03 01 01 02 01 01 CORE_CONN_CREATE. But the chip also sent two more 62 00 (ids
 * 0x81 and 0x02) for one announced NFCEE, iOS keeps one SE entry per NTF, and the init ended
 * in "NCI RSP: Timer expired". bridgeRx() therefore passes only the first "count" 62 00 of
 * the current discovery (vayu_nfc_nfcee_ntf=0 disables that cut).
 *
 * vayu_nfc_nfcee=0 (default) or 1: forward (1 keeps the old spelling used by TEST15)
 * vayu_nfc_nfcee=2: answer 42 00 02 00 00 locally, refuse 22 01 (N6/TEST15 behaviour)
 *
 * N14: vayu_nfc_se=1 (the default) also answers 22 00 with 0 NFCEEs, because filterGetConfig()
 * reports A0EC=0/A0ED=0 at the same time: the empty answer is only consistent - and only lets
 * the init take the 0x1f45533e0 "no SE" branch - when nfcd's own map says there is no SE.
 * Without the A0EC/A0ED part this local answer is the 9.118 s hang of TEST15.
 */
static void
filterNfcee(const uint8_t * packet, unsigned length)
{
	uint8_t oid = packet[1] & 0x3f;

	if (oid == 0x00) {                      /* NFCEE_DISCOVER */
		static const uint8_t no_nfcee[] = { 0x42, 0x00, 0x02, 0x00, 0x00 };

		if (gNfcVse != 0) {
			uint8_t rsp[5] = { 0x42, 0x00, 0x02, 0x00, 0x01 };
			uint8_t ntf[8] = { 0x62, 0x00, 0x05, gNfcVseId, 0x00, 0x01, 0x01, 0x00 };
			filterLog(packet, length, "answer 42 00 02 00 01 + 62 00 (Virtual NFCEE; vayu_nfc_vse=1)");
			stockholmLog("MiniAppleStockholm: vse: announcing 1 Virtual NFCEE (id 0x%02x)\n", gNfcVseId);
			answerNfcd(rsp, sizeof(rsp));
			answerNfcd(ntf, sizeof(ntf));
			return;
		}
		if (gNfcSe != 0 || gNfceeMode == 2) {
			filterLog(packet, length, gNfcSe != 0 ?
			    "answer 42 00 02 00 00 (0 NFCEEs, local; vayu_nfc_se)" :
			    "answer 42 00 02 00 00 (0 NFCEEs, local)");
			answerNfcd(no_nfcee, sizeof(no_nfcee));
			return;
		}
		/*
		 * A new discovery: forget the previous list. The 62 00 count filter in bridgeRx() is
		 * re-armed by the 42 00 that the chip answers this command with.
		 */
		gNfceeAnnounced = -1;
		gNfceeNtfSeen = 0;
		forwardPacket(packet, length, packet, length, "forward (NFCEE_DISCOVER)");
		return;
	}
	if (oid == 0x01) {                      /* NFCEE_MODE_SET */
		if (gNfcVse != 0 && length >= 5 && packet[3] == gNfcVseId) {
			static const uint8_t ok[] = { 0x42, 0x01, 0x01, 0x00 };
			stockholmLog("MiniAppleStockholm: vse: NFCEE_MODE_SET id 0x%02x mode %u -> OK\n",
			    packet[3], packet[4]);
			answerNfcd(ok, sizeof(ok));
			return;
		}
		if (gNfcSe != 0 || gNfceeMode == 2) {
			/* No NFCEE was reported, so there is nothing to switch on. */
			answerRejected(packet, length, 0x42, oid);
			return;
		}
		forwardPacket(packet, length, packet, length, "forward (NFCEE_MODE_SET)");
		return;
	}
	/* The rest of GID 2 (22 02..22 3f) has no meaning for this board. */
	answerRejected(packet, length, 0x42, oid);
}

static void
filter(const uint8_t * packet, unsigned length)
{
	uint8_t mt = packet[0] >> 5;
	uint8_t gid = packet[0] & 0x0f;
	uint8_t oid = packet[1] & 0x3f;
	char decision[64];

	if (mt == 0) {                          /* data packet: straight to the chip or Virtual SE */
		uint8_t conn = (uint8_t)(packet[0] & 0x0f);

		/*
		 * f31: vayu_nfc_ndef=1 needs to know which page nfcd's Type 2 READ asks for before
		 * the answer arrives; nothing is changed and nothing happens with the argument off.
		 */
		if (gNfcNdef != 0) {
			ndefNoteCommand(packet, length);
		}

		if (gNfcVse != 0 && gNfcVseConnValid && conn == gNfcVseConn && length >= 3) {
			uint8_t frame[262];
			unsigned plen = length - 3;
			if (gVseKctlRef != NULL && plen + 1 <= sizeof(frame)) {
				frame[0] = 0x01; /* HCI channel */
				memcpy(frame + 1, packet + 3, plen);
				gVseFrames++;
				(void)ctl_enqueuedata(gVseKctlRef, gVseKctlUnit, frame, plen + 1, 0);
			}
			{
				uint8_t cred[6] = { 0x60, 0x06, 0x03, 0x01, gNfcVseConn, 0x01 };
				answerNfcd(cred, sizeof(cred));
			}
			filterLog(packet, length, "route to vayu-vse (HCI conn)");
			return;
		}
		if (gNfcConnId != 0) {
			/* NCI 1.0 data header: byte 0 = MT(0)|PBF|ConnID, byte 1 = RFU(0). */
			if ((packet[0] & 0xef) == 0) {
				forwardPacket(packet, length, packet, length, "forward (static RF)");
				return;
			}
			if (gNfcData != 0 && isLogConn(conn)) {
				snprintf(decision, sizeof(decision), "forward (data, conn %u)", conn);
				forwardPacket(packet, length, packet, length, decision);
				return;
			}
			if (gNfcData == 0) {
				snprintf(decision, sizeof(decision), "drop (data on conn %u; vayu_nfc_data=0)", conn);
			} else {
				snprintf(decision, sizeof(decision), "drop (data on unknown conn %u)", conn);
			}
			filterLog(packet, length, decision);
			return;
		}
		if (packet[1] == 0) {
			forwardPacket(packet, length, packet, length, "forward");
			return;
		}
		if (gNfcData != 0 && isLogConn(packet[1])) {
			snprintf(decision, sizeof(decision), "forward (data, conn %u)", packet[1]);
			forwardPacket(packet, length, packet, length, decision);
			return;
		}
		if (gNfcData == 0) {
			snprintf(decision, sizeof(decision), "drop (data on conn %u; vayu_nfc_data=0)", packet[1]);
		} else {
			snprintf(decision, sizeof(decision), "drop (data on unknown conn %u)", packet[1]);
		}
		filterLog(packet, length, decision);
		return;
	}
	if (mt != 1) {
		filterLog(packet, length, "drop");
		return;
	}
	if (gid == 0) {                         /* CORE */
		switch (oid) {
		case 0x00:                      /* CORE_RESET */
			gCoreNfcRtLen = 0;
			gCoreNfcRtEntries = 0;
			gCoreNfcRtBuilding = false;
			if (gNfcRfGuard != 0) {
				gNfcRfState = 0;
				gNfcRfListen = false;
				vayu_nfc_bridge_rf_active(false);
			}
			/*
			 * N8: only NCI's two defined payloads go through: 0x00 keep configuration,
			 * 0x01 reset configuration. Anything else (download/PN553 test modes) is
			 * refused with CORE_RESET_RSP status 1.
			 */
			if (length >= 4 && packet[3] > 0x01) {
				filterLog(packet, length, "refuse 40 00 01 01 (bad CORE_RESET payload)");
				answerRejected(packet, length, 0x40, 0x00);
				return;
			}
			forwardPacket(packet, length, packet, length, "forward");
			return;
		case 0x04:                      /* CORE_CONN_CREATE */
			if (gNfcVse != 0 && length >= 7 && packet[3] == 0x03) {
				uint8_t rsp[7] = { 0x40, 0x04, 0x04, 0x00, 0xff, 0x01, gNfcVseConn };
				uint8_t cred[6] = { 0x60, 0x06, 0x03, 0x01, gNfcVseConn, 0x10 };
				gNfcVseConnValid = true;
				rememberLogConn(gNfcVseConn);
				stockholmLog("MiniAppleStockholm: vse: CORE_CONN_CREATE -> conn %u (vayu_nfc_vse=1)\n", gNfcVseConn);
				answerNfcd(rsp, sizeof(rsp));
				answerNfcd(cred, sizeof(cred));
				return;
			}
			forwardPacket(packet, length, packet, length, "forward");
			return;
		case 0x01:                      /* CORE_INIT */
		case 0x05:                      /* CORE_CONN_CLOSE */
			forwardPacket(packet, length, packet, length, "forward");
			return;
		case 0x03:                      /* CORE_GET_CONFIG: 0xA00F is answered locally */
			filterGetConfig(packet, length);
			return;
		case 0x02:                      /* CORE_SET_CONFIG */
			filterSetConfig(packet, length);
			return;
		default:
			answerRejected(packet, length, 0x40, oid);
			return;
		}
	}
	if (gid == 1) {                         /* RF management */
		if (gNfcCoreNfc >= 3 && oid == 0x01 && length >= 5 &&
		    packet[2] == (uint8_t)(length - 3) && packet[2] <= sizeof(gCoreNfcRtBuf)) {
			/* NCI 1.0 sec 6.3.2: accumulate single or multi-segment (more=1 -> more=0) 21 01 routing table */
			uint8_t more = packet[3], num = packet[4];
			unsigned body = (unsigned)packet[2] - 2u;
			/* F41_09_NFC_RT_OVERFLOW_AND_DEACT */
			if (!gCoreNfcRtBuilding) {
				gCoreNfcRtLen = 2;
				gCoreNfcRtBuf[0] = 0;
				gCoreNfcRtEntries = 0;
				gCoreNfcRtBuilding = true;
				gCoreNfcRtTruncated = false;
			}
			if (!gCoreNfcRtTruncated &&
			    (unsigned)gCoreNfcRtLen + body <= sizeof(gCoreNfcRtBuf) && gCoreNfcRtEntries + num <= 255u) {
				if (body != 0) {
					memcpy(gCoreNfcRtBuf + gCoreNfcRtLen, packet + 5, body);
					gCoreNfcRtLen = (uint8_t)(gCoreNfcRtLen + body);
				}
				gCoreNfcRtEntries = (uint16_t)(gCoreNfcRtEntries + num);
				gCoreNfcRtBuf[1] = (uint8_t)gCoreNfcRtEntries;
			} else {
				gCoreNfcRtTruncated = true;
				gCoreNfcRtLen = 0;
				gCoreNfcRtEntries = 0;
			}
			if (more == 0) gCoreNfcRtBuilding = false;
			stockholmLog("MiniAppleStockholm: corenfc=3: cached RF_SET_LISTEN_MODE_ROUTING (%u B, more=%u entries=%u trunc=%u)\n",
			    gCoreNfcRtLen, more, gCoreNfcRtEntries, gCoreNfcRtTruncated ? 1u : 0u);
			/* Still forward 21 01 to PN553 so real hardware applies & answers 41 01 01 00 */
		}
		if (gNfcRfGuard != 0 && oid == 0x03 && length >= 4) {
			/* Guard against duplicate RF_DISCOVER while PN553 is non-idle (bounded wait up to 150ms) */
			if (__atomic_load_n(&gNfcRfState, __ATOMIC_ACQUIRE) != 0) {
				static const uint8_t deact_idle[4] = { 0x21, 0x06, 0x01, 0x00 };
				stockholmLog("MiniAppleStockholm: rf_guard: RF_DISCOVER while state=%u -> atomic pre-deactivate IDLE\n",
				    __atomic_load_n(&gNfcRfState, __ATOMIC_RELAXED));
				__atomic_store_n(&gNfcSwallowDeactRsp, 1u, __ATOMIC_RELEASE);
				__atomic_store_n(&gNfcSwallowDeactNtf, 1u, __ATOMIC_RELEASE);
				(void)vayu_nfc_bridge_send(deact_idle, sizeof(deact_idle));
				for (unsigned w = 0; w < 75u; w++) {
					if (__atomic_load_n(&gNfcSwallowDeactRsp, __ATOMIC_ACQUIRE) == 0u) break;
					IOSleep(2);
				}
				__atomic_store_n(&gNfcSwallowDeactRsp, 0u, __ATOMIC_RELEASE);
				__atomic_store_n(&gNfcSwallowDeactNtf, 0u, __ATOMIC_RELEASE);
				__atomic_store_n(&gNfcRfState, 0u, __ATOMIC_RELEASE);
			}
			bool has_listen = false;
			for (unsigned ri = 0; ri < packet[3] && (4u + ri * 2u) < length; ri++) {
				if (packet[4u + ri * 2u] >= 0x80u) has_listen = true;
			}
			gNfcRfState = 1;
			gNfcRfListen = has_listen;
			vayu_nfc_bridge_rf_active(has_listen);
		} else if (gNfcRfGuard != 0 && oid == 0x06 && length >= 4) {
			if (packet[3] == 0x00) {
				gNfcRfState = 0;
				gNfcRfListen = false;
				vayu_nfc_bridge_rf_active(false);
			} else if (packet[3] == 0x03) {
				gNfcRfState = 1;
				vayu_nfc_bridge_rf_active(gNfcRfListen);
			}
		}
		if (gNfcCoreNfc >= 3 && oid == 0x02 && length == 3 && packet[2] == 0x00) {
			/* NCI 1.0 sec 6.3.3: RF_GET_LISTEN_MODE_ROUTING_RSP (41 02 01 00) + NTF (61 02 <cached>) */
			static const uint8_t routing_rsp[4] = { 0x41, 0x02, 0x01, 0x00 };
			uint8_t routing_ntf[3 + sizeof(gCoreNfcRtBuf)];
			uint32_t ntf_len;
			if (!gCoreNfcRtTruncated && gCoreNfcRtLen >= 2) { /* F41_09_NFC_RT_ECHO_GUARD */
				routing_ntf[0] = 0x61;
				routing_ntf[1] = 0x02;
				routing_ntf[2] = gCoreNfcRtLen;
				memcpy(routing_ntf + 3, gCoreNfcRtBuf, gCoreNfcRtLen);
				ntf_len = 3u + gCoreNfcRtLen;
			} else {
				routing_ntf[0] = 0x61;
				routing_ntf[1] = 0x02;
				routing_ntf[2] = 0x02;
				routing_ntf[3] = 0x00;
				routing_ntf[4] = 0x00;
				ntf_len = 5u;
			}
			filterLog(packet, length, "answer RSP 41 02 01 00 + cached NTF 61 02 (vayu_nfc_corenfc=3)");
			stockholmLog("MiniAppleStockholm: corenfc=3: RF_GET_LISTEN_MODE_ROUTING -> RSP 41 02 01 00 + NTF 61 02 (%u B, cached=%u)\n",
			    ntf_len, gCoreNfcRtLen);
			answerNfcd(routing_rsp, sizeof(routing_rsp));
			answerNfcd(routing_ntf, ntf_len);
			return;
		}
		if (gNfcCoreNfc == 2 && oid == 0x02 && length == 3 && packet[2] == 0x00) {
			/* NCI 1.0 sec 6.3.3: RF_GET_LISTEN_MODE_ROUTING_RSP (41 02 01 00) + NTF (61 02 02 00 00) */
			static const uint8_t routing_rsp[4] = { 0x41, 0x02, 0x01, 0x00 };
			static const uint8_t routing_ntf[5] = { 0x61, 0x02, 0x02, 0x00, 0x00 };
			filterLog(packet, length, "answer RSP 41 02 01 00 + NTF 61 02 02 00 00 (vayu_nfc_corenfc=2)");
			stockholmLog("MiniAppleStockholm: corenfc: RF_GET_LISTEN_MODE_ROUTING -> RSP 41 02 01 00 + NTF 61 02 02 00 00 (vayu_nfc_corenfc=2)\n");
			answerNfcd(routing_rsp, sizeof(routing_rsp));
			answerNfcd(routing_ntf, sizeof(routing_ntf));
			return;
		}
		if (gNfcCoreNfc == 1 && oid == 0x02 && length == 3 && packet[2] == 0x00) {
			static const uint8_t routing_rsp[5] = { 0x41, 0x02, 0x02, 0x00, 0x00 };
			filterLog(packet, length, "answer 41 02 02 00 00 (vayu_nfc_corenfc=1)");
			stockholmLog("MiniAppleStockholm: corenfc: RF_GET_LISTEN_MODE_ROUTING -> 41 02 02 00 00 (vayu_nfc_corenfc=1)\n");
			answerNfcd(routing_rsp, sizeof(routing_rsp));
			return;
		}
		/*
		 * Forward. RF_DISCOVER_MAP (21 00) only fills the protocol-to-interface table and
		 * RF_DISCOVER (21 03) starts polling; the same two commands bsd/dev/vayu_nfc.c sends
		 * to this PN553 in its own discovery step (build_discover, vayu_nfc.c:1354 and :1398),
		 * so the chip is known to answer them. RF_DISCOVER_SELECT (21 04) and RF_DEACTIVATE
		 * (21 06) are the rest of that conversation. None of them is a firmware/download
		 * operation. CORE_SET_CONFIG (20 02) is the one that is filtered, above: 0xA0xx
		 * parameters are stripped, the standard ones still go to the chip.
		 */
		forwardPacket(packet, length, packet, length, "forward");
		return;
	}
	if (gid == 2) {                         /* NFCEE: no eSE and no UICC on this phone */
		filterNfcee(packet, length);
		return;
	}
	if (gid == 0x0f) {                      /* NXP proprietary */
		/*
		 * N8: 2F 2C, phNciNfc_SetConfigSigned 0x1f45e64d8 ("phLibNfc_Ioctl_PropSetConfigSigned"
		 * 0x1f4575c18), is the signed firmware/RF blob write. It is never needed for bring-up,
		 * and it is the one 2F command that can touch persistent controller data. Refuse it
		 * explicitly (0x4F 0x2C 01 01) before the generic 2F handling; every other 0x2F OID
		 * outside the whitelist below also ends in answerRejected(), never in a forward.
		 */
		if (oid == 0x2c) {
			filterLog(packet, length, "refuse 4f 2c 01 01 (SET_CONFIG_SIGNED/download)");
			answerRejected(packet, length, 0x4f, oid);
			return;
		}
		/*
		 * 2F 03 = "configure the HSU baud rate" (builder phNciNfc_PropConfigHsuBr 0x1f4546f9c,
		 * label "phLibNfc_ConfigHsuBrCmd" 0x1f4548a20). On an iPhone the controller sits behind
		 * HSU; here nfcd's bytes go to the PN553 over I2C (bsd/dev/vayu_nfc.c), so there is no
		 * baud rate to change and the chip must not see the command. It cannot be refused either:
		 * phNciNfc_ConfigHsuBrCmdRsp 0x1f4581154 accepts only payload status 0 (44/0x2C means
		 * "retry" one level up, phLibNfc_ConfigHsuBrResp 0x1f454c548), the failure reaches
		 * phLibNfc as 0x00FF, and the init dies with "Stack load failed with 0x10" ->
		 * "_openDriver: Failed to start stack : 16" (TEST10: the third command of the session,
		 * 2F 03 08 10 00 00 5A 05 DC 02 04 -> the old blanket 4F 03 01 01). Status 0 with no
		 * payload is what phTmlNfc_ConfigHsuBaudRate() then needs; the kctl accepts the ioctl.
		 *
		 * N13: in TEST25 this is the frame that arrived as ff ff 2f 03 07 10 00 00 5a 05 dc 02.
		 * The ff ff is the UART/HSU wake-up preamble and is removed in ctlReassemblyAppend()
		 * before this function sees the packet, so the payload here is 7 bytes, not 9. The
		 * answer goes through answerNfcd() -> deliverToNfcd(), which appends the SPMI CRC16
		 * automatically when nfcd has asked for that mode (gen 1 does not: phLibNfc_CrcConfig
		 * is skipped for controller generation < 5, so gSpmiCrc stays 0).
		 */
		if (oid == 0x03) {
			static const uint8_t hsu_ok[] = { 0x4f, 0x03, 0x01, 0x00 };

			filterLog(packet, length, "answer 4f 03 01 00 (SYNTHETIC, no HSU here)");
			stockholmLog("MiniAppleStockholm: hsu: 2F 03 baud-rate step answered locally, %u-byte "
			    "payload, %s; the SPMI/I2C link keeps its speed\n",
			    length > 3 ? length - 3 : 0,
			    spmiCrcEnabled() ? "with SPMI CRC16" : "plain (SPMI CRC off)");
			answerNfcd(hsu_ok, sizeof(hsu_ok));
			return;
		}
		/*
		 * N13: 2F 21 = phNciNfc_FlushDataCmd 0x1f45e5618 ("flush SRAM to flash"), the fourth
		 * step of the HSU sequence that follows the baud-rate step (gphLibNfc_HsuBrSequence
		 * 0x21171d858: ConfigHsuBrCmd -> ReApplyHsuBrCmd -> EnablePropExtn -> FlushSramData).
		 * It writes the controller's SRAM to its flash: exactly the class of operation this
		 * bridge must not perform (same rule as 2F 2C), and there is no SRAM/flash to flush on
		 * the SPMI/I2C path. phNciNfc_FlushDataRsp 0x1f45e5718 accepts only status 0 (status 1
		 * is "Flush Data command rejected by NFCC", 0x1f45e57c0), so answer 4F 21 01 00 locally
		 * and never forward it. Only the zero-length form is the flush command; a 2F 21 with a
		 * payload is refused.
		 */
		if (oid == 0x21) {
			static const uint8_t flush_ok[] = { 0x4f, 0x21, 0x01, 0x00 };

			if (length != 3) {
				filterLog(packet, length, "refuse 4f 21 01 01 (2F 21 with payload)");
				answerRejected(packet, length, 0x4f, oid);
				return;
			}
			if ((gNfcSynth & NFC_SYNTH_FLUSH) == 0) {
				/* N13b: never to the chip; without vayu_nfc_synth bit 1 the answer is the truth */
				filterLog(packet, length, "refuse 4f 21 01 01 (flush SRAM; vayu_nfc_synth&1 off)");
				answerRejected(packet, length, 0x4f, oid);
				return;
			}
			filterLog(packet, length, "answer 4f 21 01 00 (SYNTHETIC, flush SRAM: no flash write)");
			answerNfcd(flush_ok, sizeof(flush_ok));
			return;
		}
		/*
		 * 2F 19 = "get FW interface version" (builder phNciNfc_GetFwInterfaceVersionCmd
		 * 0x1f454ed38: GID 0x0F, OID 0x19, len 0). It is step 5 of the init sequence
		 * (phLibNfc_MwFwCompatibilityChk 0x1f455049c -> phNciNfc_GetFwInterfaceVersion
		 * 0x1f45ed110), before 2F 06 and 2F 00, so it must be answered locally whatever
		 * vayu_nfc_propinit says. Refusing it is fatal: phNciNfc_GetFwInterfaceVersionRsp
		 * 0x1f4580f34 takes payload[0] == 1 (REJECTED) or 5 (SYNTAX_ERROR) as "Hence this is
		 * OLD FW" and returns 0x80 (0x1f4580fa8); _NFDriverLoadMW 0x1f13e5570 turns 0x80/0x81
		 * into its status 2 ("Incompatible firmware !", 0x1f13e5778), and NFDriverLoadStack:441
		 * prints "Stack load failed with 0x2" -> "_openDriver: Failed to start stack : 2".
		 * The answer needs three payload bytes [status 0][version high][version low]; the
		 * response handler requires length 3 and phLibNfc_MwFwCompatibilityChkProcess
		 * 0x1f458f1ec compares rev16(the two bytes) with a per-platform constant.
		 *
		 * N13: that constant is not always 21. phLibNfc_GetNfccFeatures 0x1f45929f4 maps the
		 * (spoofed) hardware byte to a platform group, and 0x1f458f1ec picks the expected
		 * version from it:
		 *   ctx[2811] (hw 66 = 0x42)                  -> 21 (0x15)  [old answer, TEST23C]
		 *   ctx[2812] (hw 6..8, 162..164)             -> 34 (0x22)  [vayu_nfc_hwbyte=0x06]
		 *   ctx[2813] (hw 177/178/186 = 0xb1/0xb2/0xba) -> 38 (0x26)
		 *   ctx[2809] (hw 13 = 0x0d)                  -> 5
		 *   ctx[2810] (hw 29 = 0x1d)                  -> 9
		 * With hwbyte 0x06 the old 0x0015 would be "FW IS TOO OLD" (status 128 at 0x1f458f348),
		 * and _NFDriverLoadMW would fail with "Incompatible firmware !". Hence the switch.
		 *
		 * N13c: the N13 table above is wrong for hw 6..8, and TEST 152455 (hwbyte 0x06, answer
		 * 0x0015) got "FW IS TOO NEW", not "too old". Read again from the dyld cache of
		 * system-test22 (subcache .33, libNFC_Comet): phLibNfc_GetNfccFeatures 0x1f4592adc
		 * does "w11 = hw - 6; if (w11 < 3) strb 1, [ctx + 0xaf8]" - hw 6..8 set ctx[2808], and
		 * only hw 0xa2..0xa4 set ctx[2812] (0x1f4592b00). In 0x1f458f1ec ctx[2808] == 1 branches
		 * to the compare with w9 still holding the flag byte, so the expected version is 1:
		 *   ctx[2809] hw 0x0d -> 5      ctx[2808] hw 6..8 -> 1     ctx[2810] hw 0x1d -> 9
		 *   ctx[2811] hw 0x42 -> 0x15   ctx[2812] hw 0xa2..0xa4 -> 0x22
		 *   ctx[2813] hw 0xb1/0xb2/0xba -> 0x26   ctx[2819] hw 0xd0..0xd2 -> 3, or 0x0c when
		 *   ctx[2820] (hw 0xd1/0xd2) is also set; anything else -> "Invalid platform" (0xff).
		 * The real PN553 byte 0x41 is in none of the groups, so the chip's own 2F 19 answer
		 * cannot pass this check without hwspoof anyway. The answer now follows the byte nfcd is
		 * shown (gNfcHwByte with hwspoof on, 0x42 otherwise); vayu_nfc_fwif=0xNNNN forces a
		 * value (vayu_nfc_fwif=0x15 is the N13b answer).
		 */
		if (oid == 0x19 && (gNfcPropFwd & NFC_PROPFWD_FWIF) != 0 && length == 3) {
			forwardPacket(packet, length, packet, length, "forward (vayu_nfc_propfwd&1: chip answers 2F 19)");
			return;
		}
		if (oid == 0x19) {
			uint8_t fw_interface_ok[6] = { 0x4f, 0x19, 0x03, 0x00, 0x00, 0x15 };
			char decision[48];
			unsigned fw_version;

			switch (nfcHwShown()) {
			case 0x06: case 0x07: case 0x08:
				fw_version = 0x01;
				break;
			case 0xa2: case 0xa3: case 0xa4:
				fw_version = 0x22;
				break;
			case 0xd0:
				fw_version = 0x03;
				break;
			case 0xd1: case 0xd2:
				fw_version = 0x0c;
				break;
			case 0x0d:
				fw_version = 0x05;
				break;
			case 0x1d:
				fw_version = 0x09;
				break;
			case 0xba: case 0xb1: case 0xb2:
				fw_version = 0x26;
				break;
			default:
				fw_version = 0x15;
				break;
			}
			if (gNfcFwIf != 0) {
				fw_version = gNfcFwIf & 0xffff;
			}
			fw_interface_ok[4] = (uint8_t)(fw_version >> 8);
			fw_interface_ok[5] = (uint8_t)(fw_version & 0xff);
			snprintf(decision, sizeof(decision), "answer 4f 19 03 00 %02x %02x (SYNTHETIC)",
			    fw_version >> 8, fw_version & 0xff);
			filterLog(packet, length, decision);
			stockholmLog("MiniAppleStockholm: mwfw: 2F 19 FW interface version 0x%04x for hw byte "
			    "0x%02x (%s; N13c table: phLibNfc_MwFwCompatibilityChkProcess 0x1f458f1ec)\n",
			    fw_version, nfcHwShown(),
			    gNfcFwIf != 0 ? "forced by vayu_nfc_fwif" : "per platform group");
			answerNfcd(fw_interface_ok, sizeof(fw_interface_ok));
			return;
		}
		/*
		 * The rest of the 2F family stays refused; the two proprietary init steps that come
		 * after the HSU one are answered locally and never go to the chip, because on the
		 * SPMI/I2C path there is no HSU, no standby mode to enter and no firmware to load.
		 *
		 * N14: 2F 00 (standby / set power mode) is THE wall of d11a/d11c/d12/d12b: the old
		 * answer (refused unless vayu_nfc_propinit=1) is 4F 00 01 01, and nfcd prints
		 * "Set Power Mode failed!" -> "LibNfc Init/Re-init Failed" -> "Stack load failed
		 * with 0x10" (ds-ui-logs/d12b-134444-merged.log:12181-12189). phNciNfc_ProcessStandbyRsp
		 * 0x1f4581054 takes ctx[3360]/ctx[3368] (the NCI payload and its length, status byte
		 * included) and requires length == 1 with byte 0x00 ("Set Power Mode Successful") or
		 * 0xF1 ("already enabled"); any other value is 0xff and the "failed" line. So the
		 * accepted answer is exactly 4F 00 01 00.
		 */
		if (oid == 0x00 && (gNfcPropFwd & NFC_PROPFWD_STANDBY) != 0 && length == 4 && packet[3] <= 0x01) {
			forwardPacket(packet, length, packet, length, "forward (vayu_nfc_propfwd&4: chip answers 2F 00)");
			return;
		}
		if (oid == 0x00 && length == 4 && packet[3] <= 0x01 && gNfcStandby != 0) {
			static const uint8_t standby_ok[] = { 0x4f, 0x00, 0x01, 0x00 };

			filterLog(packet, length, "answer 4f 00 01 00 (SYNTHETIC, standby; vayu_nfc_standby)");
			stockholmLog("MiniAppleStockholm: standby: 2F 00 payload %02x answered status 0 locally "
			    "(phNciNfc_ProcessStandbyRsp 0x1f4581054 wants payload length 1 = the status)\n",
			    packet[3]);
			answerNfcd(standby_ok, sizeof(standby_ok));
			return;
		}
		/*
		 * N14: 2F 06 GET_FW_TYPE never appears in the 03.11 logs (grep -c '2f 06' = 0 in
		 * d11a/d11c/d12/d12b), so the old "vayu_nfc_synth=4" 2-byte branch was never reached.
		 * phNciNfc_GetFwTypeRsp 0x1f455e6e4 requires a payload of exactly 2 bytes
		 * (0x1f455e760 cmp w9,#2) with payload[0] == 0, and copies payload[1] as the type;
		 * the 1-byte TEST26 form is a parse error by construction. 3 is what
		 * phLibNfc_GetFwTypeProc 0x1f45e37a0 clamps an unknown type to (0x1f45e38a4).
		 */
		if (oid == 0x06 && (gNfcPropFwd & NFC_PROPFWD_FWTYPE) != 0 && length == 3) {
			forwardPacket(packet, length, packet, length, "forward (vayu_nfc_propfwd&2: chip answers 2F 06)");
			return;
		}
		if (oid == 0x06 && length == 3 && gNfcFwType != 0) {
			static const uint8_t fwtype_ok[] = { 0x4f, 0x06, 0x02, 0x00, 0x03 };

			filterLog(packet, length, "answer 4f 06 02 00 03 (SYNTHETIC, fw type 3)");
			answerNfcd(fwtype_ok, sizeof(fwtype_ok));
			return;
		}
		if (oid == 0x02) {
			/*
			 * N8: 2F 02 is the zero-length "enable NXP extensions" command
			 * (phNciNfc_EnableExtnCmd 0x1f45e5300, payload length 0). A 2F 02 with a
			 * payload is not that command and has no known safe meaning here; refuse it.
			 */
			if (length != 3) {
				filterLog(packet, length, "refuse 4f 02 01 01 (2F 02 with payload)");
				answerRejected(packet, length, 0x4f, oid);
				return;
			}
			forwardPacket(packet, length, packet, length, "forward");
		} else {
			answerRejected(packet, length, 0x4f, oid);
		}
		return;
	}
	/* A group this phone does not implement: reject instead of forwarding. */
	answerRejected(packet, length, (uint8_t)(0x40 | gid), oid);
}

static bool
ctlReassemblyAppend(const uint8_t * bytes, size_t count, bool final)
{
	(void)final;    /* N12: the CRC decision no longer depends on the mbuf boundary */
	if (count > sizeof(gCtlReassembly) - gCtlReassemblyLength) {
		stockholmLog("MiniAppleStockholm: reassembly: %zu bytes do not fit with %zu held: dropped\n",
		    count, gCtlReassemblyLength);
		gCtlReassemblyLength = 0;
		return false;
	}
	memcpy(gCtlReassembly + gCtlReassemblyLength, bytes, count);
	gCtlReassemblyLength += count;
	/*
	 * N13: nfcd's HSU/UART transport writes the two-byte wake-up preamble ff ff in front of
	 * the NCI packet (TEST25: ff ff 2f 03 07 10 00 00 5a 05 dc 02, 12 bytes in one write).
	 * 0xff is not a valid NCI MT (MT = 7), so the old code declared desync and dropped the
	 * whole write; nfcd then retried the baud-rate step four times, each attempt waiting
	 * 2.03 s for an NCI response, and the stack never loaded ("Baudrate retry reached max
	 * count"). A real PN553 consumes this
	 * preamble in its UART before the NCI frame; this bridge is SPMI/I2C and has no baud
	 * rate to wake, so the preamble is removed here - before the length and CRC parsing,
	 * because the SPMI CRC (when nfcd enables one) covers the NCI frame and not the
	 * preamble. The check sits at the top of the reassembly loop, not before it, so a
	 * preamble in front of a second frame in the same write is stripped too. Pairs are
	 * stripped in a loop so ff ff ff ff (two wake characters repeated) also works; a lone
	 * 0xff is left in the buffer until the next write, because the two bytes can be split
	 * across writes.
	 */
	while (gCtlReassemblyLength >= 1) {
		size_t packet_length;
		size_t consumed;
		uint8_t mt;
		char hex[3 * 300 + 8];

		if (gNfcPreamble != 0 && gCtlReassembly[0] == 0xff) {
			if (gCtlReassemblyLength < 2) {
				/* the second preamble byte is still in flight */
				break;
			}
			if (gCtlReassembly[1] == 0xff) {
				char preamble_hex[3 * 300 + 8];

				gPreambleStripped++;
				stockholmLog("MiniAppleStockholm: reassembly: UART/HSU preamble ff ff "
				    "stripped (#%u, %zu bytes left): %s\n", gPreambleStripped,
				    gCtlReassemblyLength - 2,
				    hexAll(gCtlReassembly + 2,
				    (unsigned)(gCtlReassemblyLength - 2), preamble_hex,
				    sizeof(preamble_hex)));
				gCtlReassemblyLength -= 2;
				if (gCtlReassemblyLength != 0) {
					memmove(gCtlReassembly, gCtlReassembly + 2,
					    gCtlReassemblyLength);
				}
				continue;
			}
			/* ff followed by something else: not the wake-up preamble, a real desync. */
			stockholmLog("MiniAppleStockholm: reassembly: desync (first byte 0x%02x, "
			    "second 0x%02x, %zu bytes held): dropping %zu bytes: %s\n",
			    gCtlReassembly[0], gCtlReassembly[1], gCtlReassemblyLength,
			    gCtlReassemblyLength, hexAll(gCtlReassembly,
			    (unsigned)gCtlReassemblyLength, hex, sizeof(hex)));
			gCtlReassemblyLength = 0;
			break;
		}
		if (gCtlReassemblyLength < 3) break;
		packet_length = 3u + gCtlReassembly[2];
		consumed = packet_length;
		mt = gCtlReassembly[0] >> 5;

		if (mt != 0 && mt != 1) {
			stockholmLog("MiniAppleStockholm: reassembly: desync (first byte 0x%02x, MT %u, "
			    "%zu bytes held): dropping %zu bytes: %s\n", gCtlReassembly[0], mt,
			    gCtlReassemblyLength, gCtlReassemblyLength,
			    hexAll(gCtlReassembly, (unsigned)gCtlReassemblyLength, hex, sizeof(hex)));
			gCtlReassemblyLength = 0;
			break;
		}
		/*
		 * N11/N12: with the SPMI CRC on, nfcd appends the two checksum bytes itself
		 * (phNciNfc_CorePktSendToTml 0x1f454d8e0 -> phNciNfc_CoreUtilsAppendCrc 0x1f4550054)
		 * once phNciNfc_UpdateCrcChkFlag has armed the flag. The flag becomes active only in
		 * phNciNfc_ProcessResetRsp (0x1f458087c copies ctx+5825 to ctx+5824), so the first
		 * CORE_RESET after the A0BF ioctl is plain; every frame after it - including the
		 * CORE_RESET of a *second* re-init, which is what TEST23C shows at 00:40:51.660 - is
		 * sent with a CRC that must be stripped.
		 *
		 * The decision is per frame and is logged with both numbers, because the cases look
		 * identical from the outside: a frame whose last two bytes are its CRC (strip), a frame
		 * that has no CRC at all (pass plain: the first reset of a session, or a stack that
		 * cleared its own TX flag without telling the TML), a frame whose last byte is missing
		 * (wait), and a frame with exactly one spare byte (wait only if that byte is the first
		 * half of the CRC, otherwise it belongs to the next frame - TEST23C's "frame 3 bytes"
		 * line came from exactly that mistake).
		 */
		if (spmiCrcEnabled()) {
			bool have_crc_bytes = gCtlReassemblyLength >= packet_length + 2;
			bool reset_frame = gCtlReassembly[0] == 0x20 && gCtlReassembly[1] == 0x00;
			uint16_t received = 0;
			uint16_t calculated = 0;

			if (gCtlReassemblyLength >= packet_length) {
				calculated = nciCrc16(gCtlReassembly, (unsigned)packet_length);
			}
			if (have_crc_bytes) {
				received = (uint16_t)(((uint16_t)gCtlReassembly[packet_length] << 8) |
				    gCtlReassembly[packet_length + 1]);
			}
			if (have_crc_bytes && received == calculated) {
				consumed = packet_length + 2;
				gNfcdTxCrc = 1;
				gCrcStripped++;
				stockholmLog("MiniAppleStockholm: crc: nfcd frame %zu bytes crc %04x verified and "
				    "stripped (#%u): %s\n", packet_length, calculated, gCrcStripped,
				    hexAll(gCtlReassembly, (unsigned)(packet_length + 2), hex, sizeof(hex)));
			} else if (have_crc_bytes) {
				gNfcdTxCrc = 0;
				gCrcPlainFromNfcd++;
				stockholmLog("MiniAppleStockholm: crc: nfcd frame %zu bytes has no CRC (read "
				    "%04x, expected %04x): passing plain (#%u): %s\n", packet_length,
				    received, calculated, gCrcPlainFromNfcd,
				    hexAll(gCtlReassembly, (unsigned)gCtlReassemblyLength, hex, sizeof(hex)));
			} else if (gCtlReassemblyLength < packet_length) {
				/* the rest of this frame is still in flight */
				break;
			} else if (gCtlReassemblyLength > packet_length &&
			    gCtlReassembly[packet_length] == (uint8_t)(calculated >> 8)) {
				/*
				 * Exactly one spare byte and it is the high half of this frame's CRC: the low
				 * half is in the next write. Nothing is emitted until it arrives, so the frame
				 * cannot be handed to the filter half-checked.
				 */
				stockholmLog("MiniAppleStockholm: crc: nfcd frame %zu bytes has the first CRC byte "
				    "(%02x of %04x): waiting for the second (%zu bytes held): %s\n", packet_length,
				    gCtlReassembly[packet_length], calculated, gCtlReassemblyLength,
				    hexAll(gCtlReassembly, (unsigned)gCtlReassemblyLength, hex, sizeof(hex)));
				break;
			} else {
				gCrcPlainFromNfcd++;
				stockholmLog("MiniAppleStockholm: crc: nfcd frame %zu bytes is too short to carry a "
				    "CRC%s: passing plain (#%u): %s\n", packet_length,
				    reset_frame ? " (a CORE_RESET, the one command nfcd may send before its flag is "
				    "active)" : (gNfcdTxCrc != 0 ? " (the previous frame from nfcd had one)"
				    : " (nfcd is sending plain frames)"), gCrcPlainFromNfcd,
				    hexAll(gCtlReassembly, (unsigned)gCtlReassemblyLength, hex, sizeof(hex)));
				gNfcdTxCrc = 0;
			}
		}
		if (gCtlReassemblyLength < packet_length) break;
		filter(gCtlReassembly, (unsigned)packet_length);
		gCtlReassemblyLength -= consumed;
		if (gCtlReassemblyLength != 0) {
			memmove(gCtlReassembly, gCtlReassembly + consumed, gCtlReassemblyLength);
		}
	}
	return true;
}

static void
ctlReassemblyMbuf(mbuf_t m, size_t total)
{
	uint8_t chunk[128];
	size_t offset = 0;

	while (offset < total) {
		size_t count = total - offset;

		if (count > sizeof(chunk)) count = sizeof(chunk);
		if (mbuf_copydata(m, offset, count, chunk) != 0) {
			stockholmLog("MiniAppleStockholm: reassembly: cannot copy %zu bytes at %zu of %zu: "
			    "dropped\n", count, offset, total);
			gCtlReassemblyLength = 0;
			return;
		}
		if (!ctlReassemblyAppend(chunk, count, offset + count >= total)) return;
		offset += count;
	}
}

/*
 * N15: CORE_GET_CONFIG_RSP, the other half of the EEPROM validation (see gNfcCfg). nfcd writes a
 * configuration with CORE_SET_CONFIG, reads it back with CORE_GET_CONFIG and compares. The bridge
 * cannot let the extended parameters through to the chip in the default mode, so the values it
 * remembered from the SET_CONFIG are put back here, in the frame the chip answered: id, length
 * and value are replaced, which can change the frame length (A0 08 was written as one byte and
 * the chip reports two). Anything else in the response - the parameters the PN553 really owns -
 * is passed through unchanged, and a response whose status is not 0 is never touched.
 */
static const uint8_t *
nfcCfgRewriteGetConfig(const uint8_t * packet, unsigned length, unsigned * out_length,
    uint8_t * out, unsigned capacity)
{
	unsigned count, in, written, substitutions = 0, injected = 0;
	unsigned pending = gNfcPendingInjectCount;

	if (length < 5 || length > capacity) return packet;
	if (packet[0] != 0x40 || packet[1] != 0x03) return packet;
	if ((unsigned)packet[2] + 3 != length) return packet;
	gNfcPendingInjectCount = 0;
	count = packet[4];
	/* f20: always log non-zero CORE_GET_CONFIG_RSP status so we never fly blind */
	if (packet[3] != 0x00) {
		char rhex[3 * 128 + 8];
		stockholmLog("MiniAppleStockholm: cfg09: PN553 40 03 status=0x%02x count=%u (%u B): %s\n",
		    packet[3], count, length, hexAll(packet, length < 128 ? length : 128, rhex, sizeof(rhex)));
	}
	/* Auto-detect NCI 0x09 bare-ID list (no vlen bytes) vs PN553 TLV (id, 0x00) format. */
	bool bare_ids = false;
	if (gNfcCfg09 != 0 && packet[3] == 0x09 && count > 0) {
		unsigned p_tlv = 5, p_bare = 5;
		bool tlv_ok = true, bare_ok = true;
		for (unsigned i = 0; i < count; i++) {
			if (p_tlv >= length) { tlv_ok = false; break; }
			unsigned idb = packet[p_tlv] >= 0xa0 ? 2u : 1u;
			if (p_tlv + idb >= length) { tlv_ok = false; break; }
			unsigned vlen = packet[p_tlv + idb];
			if (p_tlv + idb + 1 + vlen > length) { tlv_ok = false; break; }
			p_tlv += idb + 1 + vlen;
		}
		if (p_tlv != length) tlv_ok = false;
		for (unsigned i = 0; i < count; i++) {
			if (p_bare >= length) { bare_ok = false; break; }
			unsigned idb = packet[p_bare] >= 0xa0 ? 2u : 1u;
			if (p_bare + idb > length) { bare_ok = false; break; }
			p_bare += idb;
		}
		if (p_bare != length) bare_ok = false;
		if (!tlv_ok && bare_ok) {
			bare_ids = true;
			stockholmLog("MiniAppleStockholm: cfg09: detected bare-id status 0x09 layout (%u ids)\n", count);
		}
		unsigned p = 5;
		for (unsigned i = 0; i < count && p < length; i++) {
			uint16_t id;
			unsigned idb, vlen = 0;
			if (packet[p] >= 0xa0) {
				if (p + 1 >= length) break;
				id = (uint16_t)((packet[p] << 8) | packet[p + 1]);
				idb = 2;
			} else {
				id = packet[p];
				idb = 1;
			}
			if (!bare_ids) {
				if (p + idb >= length) break;
				vlen = packet[p + idb];
				if (p + idb + 1 + vlen > length) break;
			}
			if (bare_ids || vlen == 0) {
				nfcUnsupportedAdd(id);
				if (id >= 0xa000u && nfcCfgLookup(id, NULL) == NULL) {
					static const uint8_t zero = 0x00;
					nfcCfgRemember(id, &zero, 1);
					stockholmLog("MiniAppleStockholm: cfg09: seeded 0x%04x=00 (PN553 status 0x09)\n", id);
				}
			}
			p += bare_ids ? idb : (idb + 1 + vlen);
		}
	}
	if (gNfcCfg != 1 || gNfcCfgUsed == 0) return packet;
	if (packet[3] != 0x00 && gNfcCfg09 == 0) return packet;
	memcpy(out, packet, 5);
	in = 5;
	written = 5;
	for (unsigned i = 0; i <= count; i++) {
		/* Re-inject any stripped shadow-only ids that belonged before index i. */
		if (gNfcCfg09 != 0 && packet[3] == 0x00 && pending > 0) {
			for (unsigned k = 0; k < pending; k++) {
				if (gNfcPendingInject[k].before_index != i) continue;
				uint16_t iid = gNfcPendingInject[k].id;
				unsigned slen = 0;
				const uint8_t * sval = nfcCfgLookup(iid, &slen);
				unsigned idb = iid >= 0xa000u ? 2u : 1u;
				if (sval == NULL || written + idb + 1 + slen > capacity ||
				    written + idb + 1 + slen - 3 > 255) return packet;
				if (idb == 2) { out[written++] = (uint8_t)(iid >> 8); out[written++] = (uint8_t)(iid & 0xff); }
				else { out[written++] = (uint8_t)iid; }
				out[written++] = (uint8_t)slen;
				if (slen != 0) { memcpy(out + written, sval, slen); written += slen; }
				injected++;
				substitutions++;
			}
		}
		if (i == count) break;
		uint16_t id;
		unsigned id_bytes, value_length, shadow_length;
		const uint8_t * shadow;

		if (in >= length) return packet;
		if (packet[in] >= 0xa0) {
			if (in + 1 >= length) return packet;
			id = (uint16_t)((packet[in] << 8) | packet[in + 1]);
			id_bytes = 2;
		} else {
			id = packet[in];
			id_bytes = 1;
		}
		if (bare_ids) {
			value_length = 0;
		} else {
			if (in + id_bytes >= length) return packet;
			value_length = packet[in + id_bytes];
			if (in + id_bytes + 1 + value_length > length) return packet;
		}
		shadow = nfcCfgLookup(id, &shadow_length);
		if (shadow != NULL && (bare_ids || shadow_length != value_length ||
		    memcmp(shadow, packet + in + id_bytes + 1, value_length) != 0)) {
			if (written + id_bytes + 1 + shadow_length > capacity ||
			    written + id_bytes + 1 + shadow_length - 3 > 255) return packet;
			memcpy(out + written, packet + in, id_bytes);
			out[written + id_bytes] = (uint8_t)shadow_length;
			if (shadow_length != 0) {
				memcpy(out + written + id_bytes + 1, shadow, shadow_length);
			}
			written += id_bytes + 1 + shadow_length;
			substitutions++;
		} else if (!bare_ids) {
			if (written + id_bytes + 1 + value_length > capacity ||
			    written + id_bytes + 1 + value_length - 3 > 255) return packet;
			memcpy(out + written, packet + in, id_bytes + 1 + value_length);
			written += id_bytes + 1 + value_length;
		} else {
			return packet;
		}
		in += bare_ids ? id_bytes : (id_bytes + 1 + value_length);
	}
	if (in != length) return packet;
	if (packet[3] != 0x00) {
		if (substitutions != count) return packet;
		out[3] = 0x00;
	}
	out[4] = (uint8_t)(count + injected);
	out[2] = (uint8_t)(written - 3);
	*out_length = written;
	if (substitutions != 0) {
		char hex[3 * 300 + 8];

		gNfcCfgSubs += substitutions;
		stockholmLog("MiniAppleStockholm: cfg: CORE_GET_CONFIG_RSP, %u parameter(s) answered from the "
		    "shadow (%u injected, count %u -> %u, total %u): %s\n", substitutions, injected,
		    count, count + injected, gNfcCfgSubs,
		    hexAll(out, written, hex, sizeof(hex)));
	}
	return out;
}

/* Called on the bridge thread, with packets the PN553 has already put in the I2C buffer. */
static void
bridgeRx(const uint8_t * packet, unsigned length)
{
	kern_ctl_ref ref = gKctlRef;
	uint32_t unit = gKctlUnit;
	errno_t error;
	uint8_t spoofed[260];
	uint8_t cfgFixed[300];
	char hex[3 * 270 + 8];

	/*
	 * N12: the PN553's answer as it came off the SPMI link, before hwspoof rewrites one byte
	 * and before any filter drops it. One line per answer, always.
	 */
	if (gNfcVerbose != 0) {
		stockholmLog("MiniAppleStockholm: pn553 -> %u bytes: %s\n", length,
		    hexAll(packet, length, hex, sizeof(hex)));
	}
	/* F41_09_NFC_BRIDGE_RX_SWALLOW: consume synthetic pre-deactivate 41 06 / 61 06 before nfcd */
	if (gNfcRfGuard != 0 && length >= 3) {
		if (packet[0] == 0x41 && packet[1] == 0x06 &&
		    __atomic_load_n(&gNfcSwallowDeactRsp, __ATOMIC_ACQUIRE) != 0u) {
			__atomic_store_n(&gNfcSwallowDeactRsp, 0u, __ATOMIC_RELEASE);
			return;
		}
		if (packet[0] == 0x61 && packet[1] == 0x06 &&
		    __atomic_load_n(&gNfcSwallowDeactNtf, __ATOMIC_ACQUIRE) != 0u) {
			__atomic_store_n(&gNfcSwallowDeactNtf, 0u, __ATOMIC_RELEASE);
			return;
		}
	}
	/*
	 * f31: vayu_nfc_ndef=1. The same bytes, decoded: the notifications, the CORE_RESET pair and
	 * the Type 2 answer nfcd asked for. Before the hwspoof rewrite below, so the UID and the
	 * capability container are the chip's own; read-only, and not one line with the argument off.
	 */
	if (gNfcNdef != 0) {
		ndefWatchRx(packet, length);
	}
	if (ref == NULL) return;
	if (gNfcRfGuard != 0 && length >= 4) {
		if (packet[0] == 0x61 && packet[1] == 0x05 && length >= 7) {
			gNfcRfState = packet[6] >= 0x80u ? 3 : 2;
			vayu_nfc_bridge_rf_active(true);
		} else if (packet[0] == 0x61 && packet[1] == 0x06) {
			if (packet[3] == 0x00) {
				gNfcRfState = 0; gNfcRfListen = false;
				vayu_nfc_bridge_rf_active(false);
			} else if (packet[3] == 0x03) {
				gNfcRfState = 1;
				vayu_nfc_bridge_rf_active(gNfcRfListen);
			}
		} else if (packet[0] == 0x41 && packet[1] == 0x03 && packet[3] != 0x00 && packet[3] != 0x09) {
			gNfcRfState = 0; gNfcRfListen = false;
			vayu_nfc_bridge_rf_active(false);
		} else if (packet[0] == 0x60 && packet[1] == 0x00) {
			gNfcRfState = 0; gNfcRfListen = false;
			vayu_nfc_bridge_rf_active(false);
		}
	}
	if (gNfcRfLog != 0 && length >= 4) {
		if (packet[0] == 0x61 && packet[1] == 0x03 && length >= 7) {
			stockholmLog("MiniAppleStockholm: rf: RF_DISCOVER_NTF id=%u proto=%u tech=0x%02x n=%u\n",
			    packet[3], packet[4], packet[5], packet[6]);
		} else if (packet[0] == 0x61 && packet[1] == 0x05 && length >= 9) {
			stockholmLog("MiniAppleStockholm: rf: RF_INTF_ACTIVATED_NTF id=%u intf=%u proto=%u tech=0x%02x max=%u cred=%u\n",
			    packet[3], packet[4], packet[5], packet[6], packet[7], packet[8]);
		} else if (packet[0] == 0x61 && packet[1] == 0x06) {
			stockholmLog("MiniAppleStockholm: rf: RF_DEACTIVATE_NTF type=%u reason=%u\n",
			    packet[3], length > 4 ? packet[4] : 0);
		} else if (packet[0] == 0x41 && packet[1] <= 0x06) {
			stockholmLog("MiniAppleStockholm: rf: RSP 41 %02x status=0x%02x\n", packet[1], packet[3]);
		}
	}
	/*
	 * vayu_nfc_hwspoof=1. iOS's NXP stack checks the CORE_INIT_RSP hardware byte right after INIT
	 * (libNFC_Comet phLibNfc_SysConfigInitRspCb 0x1f45e2a2c -> phLibNfc_GetPlatformInfo 0x1f4570764): the
	 * PN553's 0x41 is not in its table ("Unknown platform", a test run), 0x42 is (index 4). Only that one
	 * byte of that one answer is changed (NCI 1.x layout: payload[13 + n], n = the RF-interface count at
	 * payload[5]); the chip itself is never told anything else. Download mode and the 2Fxx commands stay
	 * refused by the filter whatever the stack decides from it.
	 */
	if (gHwSpoof != 0 && length >= 4 && length <= sizeof(spoofed) && packet[0] == 0x40 && packet[1] == 0x01 &&
	    length == 3u + packet[2] && packet[2] >= 6) {
		unsigned n = packet[3 + 5];
		unsigned hw = 3 + 13 + n;
		uint8_t wanted = (uint8_t)gNfcHwByte;

		if (hw < length && packet[hw] != wanted) {
			memcpy(spoofed, packet, length);
			spoofed[hw] = wanted;
			stockholmLog("MiniAppleStockholm: hwspoof: CORE_INIT_RSP hardware byte 0x%02x -> 0x%02x for "
			    "nfcd (offset %u; phLibNfc_GetPlatformInfo maps it to the controller generation that "
			    "_NFDriverEnableCRC compares with 5)\n", packet[hw], wanted, hw);
			packet = spoofed;
		}
	}
	/*
	 * N15: the configuration read-back of step 3 (_NFDriverValidateEEPROM). Only a successful
	 * CORE_GET_CONFIG_RSP is touched, and only for the parameters the bridge remembered from
	 * nfcd's own CORE_SET_CONFIG (see gNfcCfg / nfcCfgRewriteGetConfig()).
	 */
	{
		unsigned fixed_length = length;

		packet = nfcCfgRewriteGetConfig(packet, length, &fixed_length, cfgFixed, sizeof(cfgFixed));
		if (packet == cfgFixed) {
			length = fixed_length;
		}
	}
	/*
	 * NFCEE discovery: TEST15B showed the PN553 answering 42 00 02 00 01 (one NFCEE) and then
	 * sending three 62 00 notifications (ids 01, 81, 02). iOS keeps one SE entry per NTF and
	 * then tries to connect to each of them; the extras describe NFCEEs its own configuration
	 * does not have (A0ED=0 -> no UICC), and the init ends in "NCI RSP: Timer expired". Keep
	 * the list to the count the RSP announced: the first N notifications pass, the rest are
	 * dropped here. vayu_nfc_nfcee_ntf=0 passes every NTF instead.
	 */
	if (length >= 5 && packet[0] == 0x42 && packet[1] == 0x00 && packet[2] == 0x02) {
		gNfceeAnnounced = packet[4];
		gNfceeNtfSeen = 0;
		stockholmLog("MiniAppleStockholm: nfcee rsp: status %02x, %u NFCEE(s)\n",
		    packet[3], packet[4]);
	} else if (length >= 4 && packet[0] == 0x62 && packet[1] == 0x00) {
		/* payload: [0] id, [1] status, [2] number of supported protocols (filterNfcee()) */
		uint8_t nfcee_id = packet[3];
		uint8_t nfcee_status = length > 4 ? packet[4] : 0;
		uint8_t nfcee_protocols = length > 5 ? packet[5] : 0;

		if (gNfceeNtfFilter != 0 && gNfceeAnnounced >= 0 &&
		    gNfceeNtfSeen >= (uint32_t)gNfceeAnnounced) {
			stockholmLog("MiniAppleStockholm: nfcee ntf: id %02x status %02x dropped "
			    "(RSP announced %d NFCEE(s), %u already passed)\n",
			    nfcee_id, nfcee_status, gNfceeAnnounced, gNfceeNtfSeen);
			return;
		}
		gNfceeNtfSeen++;
		stockholmLog("MiniAppleStockholm: nfcee ntf: %u bytes: id %02x status %02x protocols %u\n",
		    length, nfcee_id, nfcee_status, nfcee_protocols);
	}
	error = deliverToNfcd(ref, unit, packet, length, "rx");
	if (error != 0) {
		gBridgeRxErrors++;
		stockholmLog("MiniAppleStockholm: bridge rx: %u bytes not delivered: %d%s (error %u)\n",
		    length, error, error == ENOBUFS ? " (ENOBUFS)" : "", gBridgeRxErrors);
		return;
	}
	/*
	 * N8: 40 04 CORE_CONN_CREATE_RSP, payload [status][max pld][count][conn id...]. Remember the
	 * conn id for data forwarding and, with vayu_nfc_credits=N, answer the credit wait that
	 * phNciNfc_RegForConnCredits started. The NTF goes after the RSP on the same socket, 20 ms
	 * later (injectConnCredits), so nfcd has already run phLibNfc_OpenLogConnProcess.
	 */
	if (length >= 7 && packet[0] == 0x40 && packet[1] == 0x04 && packet[2] >= 4 && packet[3] == 0x00) {
		uint8_t conn = packet[6];

		rememberLogConn(conn);
		if (gNfcCredits != 0) {
			injectConnCredits(ref, unit, conn);
		}
	}
	/*
	 * N9: the CORE_RESET_NTF the PN553 never sends. The first CORE_RESET of a session is fine
	 * without it (TEST21: RSP, then CORE_INIT 0.7 ms later), but every CORE_RESET that follows a
	 * CORE_INIT belongs to a re-init - the one phLibNfc_IoctlSetPropRfCfgComplete starts after
	 * the 0xA0BF CRC config - and that one waits for the NTF until the 2 s NCI response timer
	 * fires (TEST20B NCIDump: RSP at ...614.989708, Rx-Abort at ...617.020559). NCI 1.0 payload:
	 * [reset trigger 00][configuration status 00][NCI version 10][manufacturer info len 00].
	 * phNciNfc_ResetNtfCb 0x1f4582070 takes the payload as opaque bytes, so only the shape
	 * matters here.
	 */
	if (gNfcResetNtf != 0 && gCoreInits != 0 && length >= 4 && packet[0] == 0x40 &&
	    packet[1] == 0x00 && packet[3] == 0x00) {
		static const uint8_t reset_ntf[] = {
			0x60, 0x00, 0x05, 0x00, 0x00, 0x10, 0x00, 0x00
		};

		error = deliverToNfcd(ref, unit, reset_ntf, sizeof(reset_ntf), "resetntf");
		if (error == 0) {
			gResetNtfInjected++;
			stockholmLog("MiniAppleStockholm: resetntf: synthetic 60 00 05 00 00 10 00 00 after the "
			    "CORE_RESET_RSP of a re-init (#%u)%s\n", gResetNtfInjected,
			    spmiCrcEnabled() ? " + CRC" : "");
		} else {
			stockholmLog("MiniAppleStockholm: resetntf: 60 00 not delivered: %d%s\n", error,
			    error == ENOBUFS ? " (ENOBUFS)" : "");
		}
	}
	if (length >= 3 && packet[0] == 0x40 && packet[1] == 0x01) {
		if (gCoreInits == 0) {
			stockholmLog("MiniAppleStockholm: resetntf: CORE_INIT_RSP seen; a later CORE_RESET is a "
			    "re-init and will get the synthetic NTF\n");
		}
		gCoreInits++;
	}
}

static errno_t
ctlConnect(kern_ctl_ref kctlref, struct sockaddr_ctl * sac, void ** unitinfo)
{
	char procname[32] = "?";

	proc_selfname(procname, sizeof(procname));
	gKctlRef = kctlref;
	gKctlUnit = sac != NULL ? sac->sc_unit : 0;
	*unitinfo = NULL;
	gCtlReassemblyLength = 0;
	gCoreInits = 0;         /* N9: a new session starts with its own first CORE_RESET (no synthetic NTF) */
	gSpmiCrc = 0;           /* N11: nfcd turns the SPMI CRC on again after its A0BF, per session */
	gNfcdTxCrc = 0;         /* N12: no CRC frame seen in this session yet */
	gNfcUnsupportedCount = 0;
	gNfcPendingInjectCount = 0;
	stockholmLog("MiniAppleStockholm: %s[%d] connected unit %u\n", procname, proc_selfpid(), gKctlUnit);
	if (gIosLevel >= 2) {
		int error = gNfcOwnerFix != 0 ? vayu_nfc_bridge_open(VAYU_NFC_OWNER_NFCD, bridgeRx) :
		    vayu_nfc_bridge_start(bridgeRx);

		stockholmLog("MiniAppleStockholm: vayu_nfc_bridge_%s -> %d%s\n",
		    gNfcOwnerFix != 0 ? "open" : "start", error,
		    error == 0 ? " (started)" : error == EPERM ? " (EPERM)" :
		    error == ENODEV ? " (ENODEV)" : error == EBUSY ? " (EBUSY)" : "");
		if (gNfcOwnerFix != 0 && error != 0) {
			gKctlRef = NULL;
			gKctlUnit = 0;
			return error;
		}
	}
	return 0;
}

static errno_t
ctlDisconnect(kern_ctl_ref kctlref, u_int32_t unit, void * unitinfo)
{
	char procname[32] = "?";

	proc_selfname(procname, sizeof(procname));
	stockholmLog("MiniAppleStockholm: %s[%d] disconnected unit %u\n", procname, proc_selfpid(), unit);
	if (gIosLevel >= 2) {
		/* F41_09_NFC_CTLDISCONNECT_ATOMIC */
		if (gNfcRfGuard != 0 && __atomic_load_n(&gNfcRfState, __ATOMIC_ACQUIRE) != 0) {
			static const uint8_t deact_idle[4] = { 0x21, 0x06, 0x01, 0x00 };
			stockholmLog("MiniAppleStockholm: rf_guard: disconnect in RF state %u -> atomic RF_DEACTIVATE(IDLE)\n",
			    __atomic_load_n(&gNfcRfState, __ATOMIC_RELAXED));
			__atomic_store_n(&gNfcSwallowDeactRsp, 1u, __ATOMIC_RELEASE);
			__atomic_store_n(&gNfcSwallowDeactNtf, 1u, __ATOMIC_RELEASE);
			(void)vayu_nfc_bridge_send(deact_idle, sizeof(deact_idle));
			for (unsigned w = 0; w < 50u; w++) {
				if (__atomic_load_n(&gNfcSwallowDeactRsp, __ATOMIC_ACQUIRE) == 0u) break;
				IOSleep(2);
			}
			__atomic_store_n(&gNfcSwallowDeactRsp, 0u, __ATOMIC_RELEASE);
			__atomic_store_n(&gNfcSwallowDeactNtf, 0u, __ATOMIC_RELEASE);
		}
		__atomic_store_n(&gNfcRfState, 0u, __ATOMIC_RELEASE);
		gNfcRfListen = false;
		vayu_nfc_bridge_rf_active(false);
		if (gNfcOwnerFix != 0) {
			vayu_nfc_bridge_close(VAYU_NFC_OWNER_NFCD);
		} else {
			vayu_nfc_bridge_stop();
		}
	}
	gCtlReassemblyLength = 0;
	gNfceeAnnounced = -1;
	gNfceeNtfSeen = 0;
	gNfcUnsupportedCount = 0;
	gNfcPendingInjectCount = 0;
	/*
	 * N9: a new nfcd session starts with its own first CORE_RESET, which must not get the
	 * synthetic NTF (the stack goes straight to CORE_INIT there).
	 */
	gCoreInits = 0;
	gSpmiCrc = 0;
	gNfcdTxCrc = 0;
	for (unsigned i = 0; i < sizeof(gLogConns) / sizeof(gLogConns[0]); i++) {
		gLogConns[i] = -1;
	}
	gKctlRef = NULL;
	gKctlUnit = 0;
	return 0;
}

static errno_t
ctlSend(kern_ctl_ref kctlref, u_int32_t unit, void * unitinfo, mbuf_t m, int flags)
{
	uint8_t data[300];
	char line[3 * 300 + 8] = "", procname[32] = "?";
	size_t total = 0, copied;

	if (m != NULL && (mbuf_flags(m) & MBUF_PKTHDR)) {
		total = mbuf_pkthdr_len(m);
	} else {
		mbuf_t cur;

		for (cur = m; cur != NULL; cur = mbuf_next(cur)) total += mbuf_len(cur);
	}
	copied = total > sizeof(data) ? sizeof(data) : total;
	if (copied > 0 && mbuf_copydata(m, 0, copied, data) != 0) copied = 0;
	proc_selfname(procname, sizeof(procname));
	/*
	 * N12: every write, whole, no "after the first 200 only every 50th". The old limit kept
	 * the 2F 00 01 01 of TEST23C visible but hid nothing else that mattered - still, a log
	 * that silently drops frames is exactly what made TEST23C's second CORE_RESET look like a
	 * parse bug.
	 */
	gKctlWrites++;
	stockholmLog("MiniAppleStockholm: %s[%d] write %u bytes: %s%s\n", procname, proc_selfpid(),
	    (uint32_t) total, hexAll(data, (unsigned)copied, line, sizeof(line)),
	    total > copied ? " ..." : "");
	if (gIosLevel >= 2 && total != 0) {
		ctlReassemblyMbuf(m, total);
	}
	mbuf_freem(m);
	return 0;
}

static errno_t
ctlSetopt(kern_ctl_ref kctlref, u_int32_t unit, void * unitinfo, int opt, void * data, size_t len)
{
	int value = 0;

	if (data != NULL && len >= sizeof(int)) memcpy(&value, data, sizeof(value));
	stockholmLog("MiniAppleStockholm: setsockopt 0x%x len %zu value %d\n", (uint32_t) opt, len, value);
	switch ((uint32_t) opt) {
	case 0x80047301:
		/*
		 * N9/N11: IO_STOCKHOLM_CRC. nfcd sets this right after the 0xA0BF answer, from
		 * phLibNfc_IoctlSetPropRfCfgComplete 0x1f456bd94 (phTmlNfc_IoCtl 70 when the CRC value
		 * is 1, 71 when 0). Comet then checks the CRC16 on every received frame and appends
		 * one to every sent frame (phNciNfc_UpdateCrcChkFlag 0x1f45f15fc, VerifyCrc 0x1f455612c,
		 * AppendCrc 0x1f4550054). The bridge emulates that on its own side of the SPMI link:
		 * deliverToNfcd() adds the two bytes, ctlReassemblyAppend() verifies and strips them.
		 * The PN553 itself stays on plain NCI.
		 */
		if (gSpmiCrc != value) {
			stockholmLog("MiniAppleStockholm: crc: nfcd asks for NFCC CRC (IO_STOCKHOLM_CRC=%d); "
			    "the bridge %s CRC16 on its side of the SPMI link (the PN553 stays plain NCI)\n",
			    value, (value != 0 && gNfcCrc != 0) ? "emulates" : "does not emulate");
		}
		gSpmiCrc = value;
		break;
	case 0x80047302: gSpmiOnDemand = value; break;          /* IO_STOCKHOLM_ON_DEMAND_CLIENT */
	case 0x80487414:                                        /* TIOCSETA-shaped termios */
		memset(gSpmiTermios, 0, sizeof(gSpmiTermios));
		if (data != NULL && len > 0) {
			memcpy(gSpmiTermios, data, len < sizeof(gSpmiTermios) ? len : sizeof(gSpmiTermios));
		}
		break;
	default:
		stockholmLog("MiniAppleStockholm: setsockopt 0x%x unknown (len %zu)\n", (uint32_t) opt, len);
		break;
	}
	return 0;
}

static errno_t
ctlGetopt(kern_ctl_ref kctlref, u_int32_t unit, void * unitinfo, int opt, void * data, size_t * len)
{
	size_t n;

	if (len == NULL) return EINVAL;
	n = *len;
	if (++gKctlGetopts <= 20) {
		stockholmLog("MiniAppleStockholm: getsockopt 0x%x len %zu\n", (uint32_t) opt, n);
	}
	switch ((uint32_t) opt) {
	case 0x40487413:        /* TIOCGETA-shaped: what nfcd set, zeros at first */
		n = n < sizeof(gSpmiTermios) ? n : sizeof(gSpmiTermios);
		if (data != NULL) memcpy(data, gSpmiTermios, n);
		break;
	case 0x40407303:        /* IO_STOCKHOLM_SPMIERRORS: 64 zero bytes */
		n = n < 64 ? n : 64;
		if (data != NULL) memset(data, 0, n);
		break;
	default:
		stockholmLog("MiniAppleStockholm: getsockopt 0x%x unknown\n", (uint32_t) opt);
		if (data != NULL) memset(data, 0, n);
		break;
	}
	*len = n;
	return 0;
}

static errno_t
vseCtlConnect(kern_ctl_ref kctlref, struct sockaddr_ctl * sac, void ** unitinfo)
{
	gVseKctlRef = kctlref;
	gVseKctlUnit = sac != NULL ? sac->sc_unit : 0;
	*unitinfo = NULL;
	stockholmLog("MiniAppleStockholm: vse: daemon connected unit %u\n", gVseKctlUnit);
	return 0;
}

static errno_t
vseCtlDisconnect(kern_ctl_ref kctlref, u_int32_t unit, void * unitinfo)
{
	(void)kctlref; (void)unitinfo;
	stockholmLog("MiniAppleStockholm: vse: daemon disconnected unit %u (%u frames)\n", unit, gVseFrames);
	gVseKctlRef = NULL;
	gVseKctlUnit = 0;
	return 0;
}

static errno_t
vseCtlSend(kern_ctl_ref kctlref, u_int32_t unit, void * unitinfo, mbuf_t m, int flags)
{
	uint8_t buf[300];
	size_t copied = 0;
	(void)kctlref; (void)unit; (void)unitinfo; (void)flags;

	if (m != NULL) {
		copied = mbuf_pkthdr_len(m);
		if (copied > sizeof(buf)) copied = sizeof(buf);
		if (copied > 0 && mbuf_copydata(m, 0, copied, buf) != 0) copied = 0;
		mbuf_freem(m);
	}
	if (copied < 2) return 0;
	if (buf[0] == 0x01 && gNfcVseConnValid && copied - 1 <= 255) {
		uint8_t nci[3 + 255];
		unsigned len = (unsigned)(copied - 1);
		nci[0] = (uint8_t)(gNfcVseConn & 0x0f);
		nci[1] = 0x00;
		nci[2] = (uint8_t)len;
		memcpy(nci + 3, buf + 1, len);
		answerNfcd(nci, 3 + len);
	} else if (buf[0] == 0x02 && copied - 1 <= 255) {
		uint8_t nci[3 + 255];
		unsigned len = (unsigned)(copied - 1);
		nci[0] = 0x00;
		nci[1] = 0x00;
		nci[2] = (uint8_t)len;
		memcpy(nci + 3, buf + 1, len);
		(void)vayu_nfc_bridge_send(nci, 3 + len);
	}
	return 0;
}

static void
registerVseControl(void)
{
	struct kern_ctl_reg reg = {};
	kern_ctl_ref ref = NULL;
	errno_t err;

	strlcpy(reg.ctl_name, kVseCtlName, sizeof(reg.ctl_name));
	reg.ctl_flags = CTL_FLAG_PRIVILEGED;
	reg.ctl_sendsize = 16384;
	reg.ctl_recvsize = 16384;
	reg.ctl_connect = vseCtlConnect;
	reg.ctl_disconnect = vseCtlDisconnect;
	reg.ctl_send = vseCtlSend;
	err = ctl_register(&reg, &ref);
	stockholmLog("MiniAppleStockholm: vse: kctl %s registered (err=%d)\n", kVseCtlName, err);
}

static void
registerSpmiControl(void)
{
	struct kern_ctl_reg reg = {};

	strlcpy(reg.ctl_name, kSpmiCtlName, sizeof(reg.ctl_name));
	/*
	 * A stream control: _NFHardwareSerialOpen does socket(PF_SYSTEM, SOCK_STREAM, SYSPROTO_CONTROL) (libNFC_HAL
	 * 0x1f51ec204-0x1f51ec210: w1 = 1), and kern_control.c refuses a datagram control to it with EPROTOTYPE (test run
	 * 231946: "Protocol wrong type for socket" errno=41 connect). No CTL_FLAG_PRIVILEGED: nfcd runs as user mobile.
	 */
	reg.ctl_flags = CTL_FLAG_REG_SOCK_STREAM;
	reg.ctl_sendsize = 4096;
	reg.ctl_recvsize = 8192;
	reg.ctl_connect = ctlConnect;
	reg.ctl_disconnect = ctlDisconnect;
	reg.ctl_send = ctlSend;
	reg.ctl_setopt = ctlSetopt;
	reg.ctl_getopt = ctlGetopt;
	errno_t err = ctl_register(&reg, &gKctlRef);
	if (err != 0) {
		gKctlRef = NULL;
	}
	stockholmLog("MiniAppleStockholm: kctl %s %s (%d)\n", kSpmiCtlName,
	    err == 0 ? "registered" : "registration failed", err);
}

static void
publishNode(IOService * node, IOService * provider, const char * name)
{
	if (node == NULL || !node->init() || !node->attach(provider)) {
		OSSafeReleaseNULL(node);
		stockholmLog("MiniAppleStockholm: cannot create %s\n", name);
		return;
	}
	if (!node->start(provider)) node->detach(provider);
	node->release();
}

void
MiniAppleStockholmStart(void)
{
	IOService * resources;

	/* the services exist only when asked for; every other boot stays without them */
	if (!PE_parse_boot_argn("vayu_nfc_ios", &gIosLevel, sizeof(gIosLevel)) || gIosLevel == 0) return;
	{
		uint32_t f20 = 0;
		if (PE_parse_boot_argn("vayu_f20", &f20, sizeof(f20)) && f20 != 0) {
			gHwSpoof = 1;
			gNfcHwByte = 0x06;
			gNfcSynth = 1;
			gNfcCfg09 = 1;
			gNfcA1xx = 1;
			gNfcRfLog = 1;
			gNfcConnId = 1;
			gNfcVerbose = 0;
			gNfcOwnerFix = 1;
			stockholmLog("MiniAppleStockholm: f20: vayu_f20=1 umbrella presets applied (individual args override)\n");
		}
		uint32_t f38 = 0;
		if (PE_parse_boot_argn("vayu_f38", &f38, sizeof(f38)) && f38 != 0) {
			gNfcCoreNfc = 3;
			gNfcNdef = 1;
			gNfcFwVer = 1;
			gNfcRfGuard = 1;
			stockholmLog("MiniAppleStockholm: f38: vayu_f38=1 CoreNFC/NDEF/RF-guard presets applied (individual args override)\n");
		}
	}
	(void)PE_parse_boot_argn("vayu_nfc_hwspoof", &gHwSpoof, sizeof(gHwSpoof));
	/*
	 * N12: which byte hwspoof writes. The PN553 reports 0x41, which phLibNfc_GetPlatformInfo
	 * (libPN548_API 0x1f1401f74) maps to 0 ("unknown"); 0x42 maps to 5, and 5 is exactly what
	 * _NFDriverEnableCRC 0x1f13e6638 needs to run - i.e. the A0BF/CRC/re-init step that dead-ends
	 * in 0x89 without a CORE_RESET_NTF and in 0xFF with one. Any byte that maps below 5 makes the
	 * step return 0 and the stack goes on to step 3. The table in 0x1f1401f74:
	 *   6..8 -> 1, 13 -> 2, 29 -> 3, 65/unknown -> 0, 66 -> 5, 163 -> 7, 164 -> 8,
	 *   177/178 -> 10/11/12, 186 -> 20, 209 -> 14, 210/211 -> 15/16.
	 * vayu_nfc_hwbyte=0x06 is the N12 experiment (generation 1 < 5, step 2 skipped).
	 */
	(void)PE_parse_boot_argn("vayu_nfc_hwbyte", &gNfcHwByte, sizeof(gNfcHwByte));
	gNfcHwByte &= 0xff;
	if (gNfcHwByte == 0) gNfcHwByte = 0x42;
	if (gHwSpoof == 0 && gNfcHwByte != 0x42) {
		stockholmLog("MiniAppleStockholm: hwbyte: 0x%02x is asked for, but vayu_nfc_hwspoof=0: nfcd is "
		    "shown the chip's own 0x41 and every answer that depends on the byte follows it\n",
		    (uint8_t)gNfcHwByte);
	}
	/*
	 * Say it here and not only when a packet is rewritten: a test run had vayu_nfc_hwspoof=1 in the
	 * command line and not a single line about it, because nfcd never started and no CORE_INIT_RSP
	 * ever crossed the bridge (the kernel's own probe at vayu_nfc.c is a different path). This line
	 * makes the next log answer "was the option seen?" before the answer "was a byte rewritten?".
	 */
	if (gHwSpoof != 0) {
		stockholmLog("MiniAppleStockholm: hwspoof: on (CORE_INIT_RSP hardware byte -> 0x%02x for nfcd)\n",
		    (uint8_t)gNfcHwByte);
	}
	(void)PE_parse_boot_argn("vayu_nfc_preamble", &gNfcPreamble, sizeof(gNfcPreamble));
	(void)PE_parse_boot_argn("vayu_nfc_synth", &gNfcSynth, sizeof(gNfcSynth));
	(void)PE_parse_boot_argn("vayu_nfc_propfwd", &gNfcPropFwd, sizeof(gNfcPropFwd));
	(void)PE_parse_boot_argn("vayu_nfc_fwif", &gNfcFwIf, sizeof(gNfcFwIf));
	/*
	 * N14: the three init answers of REPORT.md §2. All on by default: the 03.11 runs died at
	 * 2F 00 before anything else could be measured, and an answer that needs a new boot-arg
	 * would not be in the owner's job file. Each has an opt-out for the A/B run.
	 */
	(void)PE_parse_boot_argn("vayu_nfc_standby", &gNfcStandby, sizeof(gNfcStandby));
	(void)PE_parse_boot_argn("vayu_nfc_fwtype", &gNfcFwType, sizeof(gNfcFwType));
	(void)PE_parse_boot_argn("vayu_nfc_se", &gNfcSe, sizeof(gNfcSe));
	if (gNfcSe > 2) gNfcSe = 1;
	stockholmLog("MiniAppleStockholm: se: vayu_nfc_se=%u: %s\n", gNfcSe,
	    gNfcSe == 0 ? "A0EC/A0ED and 22 00 from the chip" :
	    gNfcSe == 2 ? "no SE, but A0EC/A0ED echo the N15 shadow (A/B)" :
	    "no SE: A0EC/A0ED 00/00 and 22 00 answered with 0 NFCEEs (the shadow is not echoed)");
	/*
	 * N15: what happens to the extended (0xA0xx) parameters of CORE_SET_CONFIG. Step 3 of
	 * _NFDriverLoadStackSteps writes a configuration and reads it back; stripping the writes
	 * made the read-back disagree and produced "Failed to start stack : 1" (see gNfcCfg).
	 */
	(void)PE_parse_boot_argn("vayu_nfc_cfg", &gNfcCfg, sizeof(gNfcCfg));
	if (gNfcCfg > 2) gNfcCfg = 1;
	(void)PE_parse_boot_argn("vayu_nfc_cfg09", &gNfcCfg09, sizeof(gNfcCfg09));
	if (gNfcCfg09 != 0) {
		stockholmLog("MiniAppleStockholm: cfg09: on (status!=0 CORE_GET_CONFIG_RSP with all shadow-known ids rebuilt as status 0)\n");
	}
	{
		uint32_t nfc_f15 = 0;
		if (PE_parse_boot_argn("vayu_nfc_f15", &nfc_f15, sizeof(nfc_f15)) && nfc_f15 != 0) {
			gNfcA1xx = 1;
			gNfcRfLog = 1;
		}
	}
	(void)PE_parse_boot_argn("vayu_nfc_a1xx", &gNfcA1xx, sizeof(gNfcA1xx));
	(void)PE_parse_boot_argn("vayu_nfc_cfgA1", &gNfcCfgA1, sizeof(gNfcCfgA1));
	(void)PE_parse_boot_argn("vayu_nfc_rflog", &gNfcRfLog, sizeof(gNfcRfLog));
	/*
	 * f31: vayu_nfc_ndef=1 turns on the decoders of bsd/sys/vayu_nfc_ndef.h here and in
	 * bsd/dev/vayu_nfc.c. Default 0: nothing decoded, not one line printed, the same behaviour
	 * as f30.
	 */
	(void)PE_parse_boot_argn("vayu_nfc_ndef", &gNfcNdef, sizeof(gNfcNdef));
	if (gNfcNdef != 0) {
		gNfcNdef = 1;
		ndefT2TReset();
		stockholmLog("MiniAppleStockholm: ndef: the NCI/NDEF decoders are on "
		    "(vayu_nfc_ndef=1): every 61 03/61 05/61 06, both CORE_RESET_NTF layouts and the "
		    "NDEF of a Type 2 tag nfcd reads; nothing is written\n");
	}
	if (gNfcA1xx != 0 || gNfcCfgA1 != 0 || gNfcRfLog != 0) {
		stockholmLog("MiniAppleStockholm: n17: a1xx=%u cfgA1=%u rflog=%u\n", gNfcA1xx, gNfcCfgA1, gNfcRfLog);
	}
	stockholmLog("MiniAppleStockholm: cfg: extended SET_CONFIG parameters %s (vayu_nfc_cfg=%u)\n",
	    gNfcCfg == 0 ? "stripped, read-back left to the chip (legacy)" :
	    gNfcCfg == 2 ? "forwarded to the PN553" :
	    "stripped and answered back from the shadow (EEPROM read-back)", gNfcCfg);
	stockholmLog("MiniAppleStockholm: n13c: 2F 19 version %s 0x%x\n",
	    gNfcFwIf != 0 ? "forced to" : "per platform group (N13c table), fwif", gNfcFwIf);
	stockholmLog("MiniAppleStockholm: n13b: preamble %s, synth 0x%x (2F 21 %s, 2F 19 %s, 2F 06 %s), "
	    "propfwd 0x%x (2F 19 %s, 2F 06 %s, 2F 00 %s)\n",
	    gNfcPreamble != 0 ? "strip ff ff" : "off (desync)", gNfcSynth,
	    (gNfcSynth & NFC_SYNTH_FLUSH) != 0 ? "local ok" : "refused",
	    "per hw byte (N13c)",
	    gNfcFwType != 0 ? "local 2-byte" : "refused",
	    gNfcPropFwd,
	    (gNfcPropFwd & NFC_PROPFWD_FWIF) != 0 ? "chip" : "local",
	    (gNfcPropFwd & NFC_PROPFWD_FWTYPE) != 0 ? "chip" : "local",
	    (gNfcPropFwd & NFC_PROPFWD_STANDBY) != 0 ? "chip" : "local");
	stockholmLog("MiniAppleStockholm: init answers: 2F 00 standby %s, 2F 06 fw type %s, "
	    "SE map %s (vayu_nfc_standby/fwtype/se)\n",
	    gNfcStandby != 0 ? "local 4f 00 01 00" : "refused",
	    gNfcFwType != 0 ? "local 4f 06 02 00 03" : "refused",
	    gNfcSe != 0 ? "A0EC/A0ED 0/0, 0 NFCEE" : "from the chip");
	(void)PE_parse_boot_argn("vayu_nfc_propinit", &gPropInit, sizeof(gPropInit));
	if (gPropInit != 0) {
		stockholmLog("MiniAppleStockholm: propinit: on (kept for old jobs; 2F 06 and 2F 00 are "
		    "answered locally by default since N14)\n");
	}
	/*
	 * NFCEE (see filterNfcee()). Default is forward: the PN553's own discovery answer and its
	 * 62 00 notifications are the only pair that agrees with the A0EC=1 its EEPROM keeps, so
	 * forward both 22 00 and 22 01. vayu_nfc_nfcee=2 answers 42 00 02 00 00 locally and
	 * refuses 22 01 (the N6/TEST15 behaviour, kept for A/B runs). =1 is the old spelling of
	 * "forward" and still means that.
	 */
	(void)PE_parse_boot_argn("vayu_nfc_connid", &gNfcConnId, sizeof(gNfcConnId));
	(void)PE_parse_boot_argn("vayu_nfc_verbose", &gNfcVerbose, sizeof(gNfcVerbose));
	(void)PE_parse_boot_argn("vayu_nfc_owner_fix", &gNfcOwnerFix, sizeof(gNfcOwnerFix));
	(void)PE_parse_boot_argn("vayu_nfc_vse", &gNfcVse, sizeof(gNfcVse));
	(void)PE_parse_boot_argn("vayu_nfc_corenfc", &gNfcCoreNfc, sizeof(gNfcCoreNfc));
	(void)PE_parse_boot_argn("vayu_nfc_fwver", &gNfcFwVer, sizeof(gNfcFwVer));
	(void)PE_parse_boot_argn("vayu_nfc_rf_guard", &gNfcRfGuard, sizeof(gNfcRfGuard));
	vayu_f46_15_nfcd_gate_init(&gNfcdDlGate);
	(void)PE_parse_boot_argn("vayu_nfc_nodl_loop", &gNfcNoDlLoop, sizeof(gNfcNoDlLoop));
	if (gNfcNoDlLoop != 0) {
		stockholmLog("MiniAppleStockholm: f46-15: vayu_nfc_nodl_loop=%u (rate-limited DL refusal + 0x0e fwver len; PN553 DL permanently blocked)\n",
		    gNfcNoDlLoop);
	}
	if (gNfcCoreNfc != 0 || gNfcFwVer != 0) {
		stockholmLog("MiniAppleStockholm: f21: corenfc=%u fwver=%u\n", gNfcCoreNfc, gNfcFwVer);
	}
	if (gNfcConnId != 0 || gNfcVerbose == 0 || gNfcOwnerFix != 0 || gNfcVse != 0) {
		stockholmLog("MiniAppleStockholm: f18: connid=%u verbose=%u owner_fix=%u vse=%u\n",
		    gNfcConnId, gNfcVerbose, gNfcOwnerFix, gNfcVse);
	}
	(void)PE_parse_boot_argn("vayu_nfc_nfcee", &gNfceeMode, sizeof(gNfceeMode));
	if (gNfceeMode == 2) {
		stockholmLog("MiniAppleStockholm: nfcee: answering NFCEE_DISCOVER (22 00) locally with "
		    "0 NFCEEs; 22 01 refused\n");
	} else {
		stockholmLog("MiniAppleStockholm: nfcee: forwarding NFCEE_DISCOVER (22 00) and "
		    "NFCEE_MODE_SET (22 01) to the chip\n");
	}
	/*
	 * TEST15B: the chip announced one NFCEE but sent three 62 00. The count filter in
	 * bridgeRx() keeps the notifications equal to the announced number. vayu_nfc_nfcee_ntf=0
	 * turns it off (pure forward, the TEST15B behaviour).
	 */
	(void)PE_parse_boot_argn("vayu_nfc_nfcee_ntf", &gNfceeNtfFilter, sizeof(gNfceeNtfFilter));
	if (gNfceeNtfFilter == 0) {
		stockholmLog("MiniAppleStockholm: nfcee: 62 00 count filter off (every NTF passed)\n");
	}
	/*
	 * N8 (TEST17). Three independent switches, all off by default so an A/B run changes one
	 * variable at a time:
	 *   vayu_nfc_credits=N  after 40 04 status 0 send 60 06 03 01 <conn> N; this answers the
	 *                       credit wait that otherwise holds the first HCI packet for 2000 ms.
	 *   vayu_nfc_a0bf=1     keep 0xA0BF in a CORE_SET_CONFIG and forward it to the PN553.
	 *                       N9 changed the default: 0 answers it locally with success (the
	 *                       NFCC CRC check config of _NFDriverEnableCRC), 1 is the old TEST21
	 *                       forward, 3 is the 2-byte probe; see filterSetConfig().
	 *   vayu_nfc_data=1     forward data packets (00 <conn> ...) on the conn id from 40 04.
	 */
	(void)PE_parse_boot_argn("vayu_nfc_credits", &gNfcCredits, sizeof(gNfcCredits));
	if (gNfcCredits > 254) gNfcCredits = 254;
	if (gNfcCredits != 0) {
		stockholmLog("MiniAppleStockholm: credits: on (synthetic 60 06 with %u credits after a "
		    "successful CORE_CONN_CREATE_RSP)\n", gNfcCredits);
	}
	(void)PE_parse_boot_argn("vayu_nfc_a0bf", &gNfcA0bf, sizeof(gNfcA0bf));
	if (gNfcA0bf == 1) {
		stockholmLog("MiniAppleStockholm: a0bf: forward (0xA0BF kept in CORE_SET_CONFIG and sent to the "
		    "chip; TEST21 behaviour, the PN553 answers status 05)\n");
	} else if (gNfcA0bf == 3) {
		stockholmLog("MiniAppleStockholm: a0bf: 2-byte probe (20 02 06 01 a0 bf 02 00 00; diagnostic "
		    "for H9-a, not for a normal run)\n");
	} else {
		stockholmLog("MiniAppleStockholm: a0bf: local success (default: 20 02 05 01 a0 bf 01 .. gets "
		    "40 02 02 00 00 and never reaches the chip; this is the NFCC CRC check config of "
		    "_NFDriverEnableCRC)\n");
	}
	/*
	 * N9: see the comment at gNfcResetNtf. On by default: it is the only thing between a local
	 * A0BF success and the 2 s "NCI RSP : Timer expired" of the re-init (TEST20B).
	 */
	(void)PE_parse_boot_argn("vayu_nfc_resetntf", &gNfcResetNtf, sizeof(gNfcResetNtf));
	if (gNfcResetNtf != 0) {
		stockholmLog("MiniAppleStockholm: resetntf: on (a synthetic 60 00 05 00 00 10 00 00 follows "
		    "the CORE_RESET_RSP of every re-init; the PN553 never sends one)\n");
	} else {
		stockholmLog("MiniAppleStockholm: resetntf: off (a re-init after A0BF will time out after 2 s)\n");
	}
	(void)PE_parse_boot_argn("vayu_nfc_data", &gNfcData, sizeof(gNfcData));
	if (gNfcData != 0) {
		stockholmLog("MiniAppleStockholm: data: on (data packets on conn ids from "
		    "CORE_CONN_CREATE_RSP are forwarded; 2F 2C stays refused)\n");
	}
	/*
	 * N11: emulate the SPMI CRC16 on the bridge's side of the link. On by default; the nfcd
	 * side only turns it on when it asks for it (IO_STOCKHOLM_CRC=1 after the A0BF answer).
	 * vayu_nfc_crc=0 keeps the old TEST22C behaviour for an A/B run (Step 2 error 0xd).
	 */
	(void)PE_parse_boot_argn("vayu_nfc_crc", &gNfcCrc, sizeof(gNfcCrc));
	if (gNfcCrc != 0) {
		stockholmLog("MiniAppleStockholm: crc: on (CRC-16/CCITT-FALSE, poly 0x1021 init 0xFFFF, "
		    "big-endian; appended to every frame for nfcd and stripped from nfcd's frames once "
		    "IO_STOCKHOLM_CRC=1)\n");
	} else {
		stockholmLog("MiniAppleStockholm: crc: off (vayu_nfc_crc=0; plain NCI in both directions, "
		    "the re-init after A0BF will fail with 0xd)\n");
	}
	if (gNfcCredits != 0 && gNfcData == 0) {
		stockholmLog("MiniAppleStockholm: credits: on but vayu_nfc_data=0: the HCI packet the "
		    "credits unblock would still be dropped\n");
	}
	resources = IOService::getResourceService();
	if (resources == NULL) return;
	/* IOService:/IOResources/AppleStockholmControl and .../AppleStockholmSPMI */
	publishNode(OSTypeAlloc(AppleStockholmControl), resources, "AppleStockholmControl");
	publishNode(OSTypeAlloc(AppleStockholmSPMI), resources, "AppleStockholmSPMI");
	registerSpmiControl();
	if (gNfcVse != 0) {
		registerVseControl();
	}
}
