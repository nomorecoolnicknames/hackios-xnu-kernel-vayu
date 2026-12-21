/*
 * The "bluetooth" service bluetoothd looks for: the device-tree entry iOS reads the local address
 * and the HCI transport from.
 *
 * iOS 16.5/17 bluetoothd (usr/sbin/bluetoothd, FindLocalMacAddress and the port check before it,
 * disassembly 2026-11-02) does, in this order:
 *
 *   IOServiceNameMatching("marconi-bt") -> IOServiceGetMatchingService()
 *   IORegistryEntrySearchCFProperty(service, "IODeviceTree", <key>, kCFAllocatorDefault,
 *                                   kIORegistryIterateRecursively)
 *
 * and repeats the same with "bluetooth" when "marconi-bt" does not match. The keys are
 * "local-mac-address" (6 raw bytes: CFDataGetBytes of 6), "transport-encoding" (4 bytes, 1 = H4) and
 * "transport-speed" (4 bytes). Without the service the daemon falls back to BT_DEVICE_ADDRESS and the
 * com.apple.BTServer plist, and with neither of them it logs "Not a valid MAC address (all 00s)" and
 * exits with "No bluetooth on this device" (nightly run of 2026-11-01, another kernel).
 *
 * The registry search reads the property of the matched entry itself before it walks any plane, so an
 * IOService with these properties is enough; "IODeviceTree" is only the plane the caller names.
 * There is no driver for the class and no user client: it carries properties, as hakios.wlan.cpp's
 * IO80211Controller does for wifid. Both names are published, one instance each, and
 * vayu_bt_dt_publish() may be called again to update the address (early from the NVM file, then from
 * the controller's own Read_BD_ADDR).
 *
 * macos_bt_hci=2 (or macos_bt_iokit=1) adds what the two macOS 13.4 clients need to get past
 * IOServiceOpen: IOBluetoothHCIController::newUserClient() answers with a real
 * IOBluetoothHCIUserClient for the client types 0..3 (bluetoothd's HIDShim and IOBluetooth.framework's
 * IOBluetoothHostController both open it; before this the answer was kIOReturnUnsupported --
 * 0xe00002c7 -- and both gave up), and that client carries the properties the framework reads and a
 * documented selector set that reaches the controller through bsd/dev/vayu_bt.c, which is where the
 * WCN3990 is: the address, the power state, the version the probe already read, an HCI command with
 * its answer, and the next unsolicited event. Nothing in it stands in for hardware: an answer is the
 * controller's own, and a property this driver has no value for is left out rather than invented.
 *
 * With macos_bt_hci=0 (the default) this file behaves exactly as before, and so does it with
 * macos_bt_hci=1: 0 publishes nothing, 1 publishes the property carrier and refuses every open with
 * the same line as before.
 */

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
/* F45_02_BT_HB_INCLUDES: opt-in vayu_bt_hb_fix=N thread_call + IODataQueue + Mach notify headers */
#include <IOKit/IODataQueueShared.h>
#include <IOKit/IOLocks.h>
#include <IOKit/OSMessageNotification.h>
#include <kern/clock.h>
#include <kern/ipc_mig.h>
#include <kern/thread_call.h>
#include <mach/message.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <os/atomic_private.h>
#include <sys/errno.h>
#include <sys/proc.h>

extern "C" bool vayu_bt_dt_publish(const uint8_t * mac, uint32_t transport, uint32_t speed);
extern "C" void vayu_bt_dt_attach_armio(void);
extern "C" bool vayu_bt_hci_publish(const uint8_t * mac, uint32_t transport, uint32_t speed);
/*
 * macos_bt_hci=2 / macos_bt_iokit=1: the HCI bridge bsd/dev/vayu_bt.c exports for the user client
 * below. Plain C types only, so neither file needs the other's header; what each call may do is
 * documented in that file's "the macOS IOBluetoothHCIUserClient bridge" section, and the errno it
 * returns is what btucResult() turns into an IOReturn.
 */
extern "C" bool vayu_bt_bridge_user_client(void);
extern "C" bool vayu_bt_bridge_transport_up(void);
extern "C" bool vayu_bt_bridge_uc_info(void);
extern "C" int vayu_bt_bridge_address(uint8_t out[6]);
extern "C" int vayu_bt_bridge_power(uint32_t * state);
extern "C" int vayu_bt_bridge_version(uint32_t out[5]);
extern "C" int vayu_bt_bridge_power_set(uint32_t wanted);
extern "C" int vayu_bt_bridge_command(const uint8_t * command, uint32_t length, uint8_t * event,
    uint32_t capacity, uint32_t * event_length, uint32_t timeout_ms);
extern "C" int vayu_bt_bridge_event(uint8_t * event, uint32_t capacity, uint32_t * event_length,
    uint32_t timeout_ms);
/* bsd/dev/vayu_bt.c's console tee: the loader's log keeps what the 128 KB kernel buffer loses. */
extern "C" void loader_log_putc(char c);

#define VAYU_BT_DT_NAMES        2
#define VAYU_BT_DT_TRANSPORT_H4 1               /* bluetoothd's encoding: H4 over the POSIX driver */
#define VAYU_BT_VENDOR_QCOM     0x001dULL       /* Bluetooth SIG Company ID: Qualcomm */
#define VAYU_BT_PRODUCT_WCN3998 0x3998ULL       /* WCN399x UART HCI controller */

/*
 * IOBluetoothHCIUserClient's selectors (macos_bt_hci=2 / macos_bt_iokit=1). They are this kernel's
 * own, not Apple's: IOBluetooth.framework calls its transport kext with numbers that no header of
 * Apple's publishes, and the first run with this client on says which ones it asks for (the
 * unknown-selector line names every one with the shape of its arguments). What is here is the part
 * that this driver can answer today; each selector is checked against the exact scalar and structure
 * counts in its comment, in this order: (scalars in, structure in, scalars out, structure out).
 */
#define VAYU_BT_UC_ABI          1
#define VAYU_BT_UC_FEATURES     0x000001ffULL   /* one bit per selector that exists: 0..8 */
#define VAYU_BT_UC_PACKET_MAX   258             /* one H4 packet: type, 2 header bytes, 255 payload */
#define VAYU_BT_UC_NAME_MAX     248             /* Read_Local_Name's field: 248 bytes, NUL padded */
/* F44_04_BT_HB_CONFIG: opt-in 'BluT' heartbeat notification behind vayu_bt_hb_fix=1 (default 0) */
/* F45_02_BT_HB_CONFIG:
 *   vayu_bt_hb_fix=0 (default): disabled (legacy behavior)
 *   vayu_bt_hb_fix=1 (recommended): bare 24-byte IODataQueue notification (msgh_id=0) + IODataQueueMemory init
 *   vayu_bt_hb_fix=2: bare 24-byte Mach notification with msgh_id='BluT'
 *   vayu_bt_hb_fix=3: fixed OSNotificationHeader64 (msgh_id=53, type=160, reference[1]=0, reference[2]=refCon)
 *   vayu_bt_hb_fix=4: enqueue 4-byte heartbeat entry into 0xfe IODataQueue ring + bare msgh_id=0 notify
 *   vayu_bt_hb_init_ms: first heartbeat delay (default 1000 ms, clamped 100..15000 ms)
 *   vayu_bt_hb_ms:      steady-state period (default 10000 ms, clamped 1000..30000 ms) */
#define VAYU_BT_NOTIFY_TYPE_BLUT        0x426c7554u
#define VAYU_BT_SHMEM_TYPE_FE           0xfeu
#define VAYU_BT_SHMEM_TYPE_FF           0xffu
#define VAYU_BT_SHMEM_SIZE              65536u
#define VAYU_BT_HB_INIT_DEFAULT_MS      1000u
#define VAYU_BT_HB_INIT_MIN_MS          100u
#define VAYU_BT_HB_INIT_MAX_MS          15000u
#define VAYU_BT_HB_PERIOD_DEFAULT_MS    10000u
#define VAYU_BT_HB_PERIOD_MIN_MS        1000u
#define VAYU_BT_HB_PERIOD_MAX_MS        30000u
#define VAYU_BT_HB_MAX_CONSEC_ERRS      8u

static uint32_t
vayu_bt_hb_fix_mode(void)
{
	static bool checked = false;
	static uint32_t mode = 0u;

	if (!checked) {
		uint32_t v = 0u;
		if (PE_parse_boot_argn("vayu_bt_hb_fix", &v, sizeof(v))) {
			mode = v;
		}
		checked = true;
	}
	return mode;
}

static uint32_t
vayu_bt_hb_init_ms(void)
{
	static bool checked = false;
	static uint32_t ms = VAYU_BT_HB_INIT_DEFAULT_MS;

	if (!checked) {
		uint32_t v = 0u;
		if (PE_parse_boot_argn("vayu_bt_hb_init_ms", &v, sizeof(v)) && v != 0u) {
			ms = v < VAYU_BT_HB_INIT_MIN_MS ? VAYU_BT_HB_INIT_MIN_MS :
			     v > VAYU_BT_HB_INIT_MAX_MS ? VAYU_BT_HB_INIT_MAX_MS : v;
		}
		checked = true;
	}
	return ms;
}

static uint32_t
vayu_bt_hb_period_ms(void)
{
	static bool checked = false;
	static uint32_t ms = VAYU_BT_HB_PERIOD_DEFAULT_MS;

	if (!checked) {
		uint32_t v = 0u;
		if (PE_parse_boot_argn("vayu_bt_hb_ms", &v, sizeof(v)) && v != 0u) {
			ms = v < VAYU_BT_HB_PERIOD_MIN_MS ? VAYU_BT_HB_PERIOD_MIN_MS :
			     v > VAYU_BT_HB_PERIOD_MAX_MS ? VAYU_BT_HB_PERIOD_MAX_MS : v;
		}
		checked = true;
	}
	return ms;
}
enum {
	kBTUCGetABI         = 0,        /* (0, 0,      2, 0)     version, feature bits */
	kBTUCGetAddress     = 1,        /* (0, 0,      1, 0)     BD_ADDR, HCI order, in the low 48 bits */
	kBTUCGetAddressText = 2,        /* (0, 0,      0, 18)    "aa-bb-cc-dd-ee-ff", as Address is */
	kBTUCGetPower       = 3,        /* (0, 0,      1, 0)     0/1, the controller's own state */
	kBTUCSetPower       = 4,        /* (1, 0,      0, 0)     in: 0/1 (a set of 0 is refused, below) */
	kBTUCGetVersion     = 5,        /* (0, 0,      5, 0)     HCI, HCI rev, LMP, manufacturer, subver */
	kBTUCSendCommand    = 6,        /* (1, 4..258, 1, 8..258) timeout ms; an H4 command in, its H4 answer
	                                 *                       out, its length as the scalar */
	kBTUCReadEvent      = 7,        /* (1, 0,      1, 8..258) timeout ms; the next unsolicited event */
	kBTUCGetState       = 8,        /* (0, 0,      3, 0)     power, transport up, user client served */
};

class VayuBluetoothNub : public IOService
{
	OSDeclareDefaultStructors(VayuBluetoothNub);
};

OSDefineMetaClassAndStructors(VayuBluetoothNub, IOService);

/*
 * macos_bt_hci=1 (default 0): the IOBluetoothHCIController service that macOS bluetoothd's
 * HIDShim ("Couldn't find IOBluetoothHCIController service, waiting for it to appear -- HIDShim")
 * and IOBluetooth.framework match via IOServiceMatching("IOBluetoothHCIController").
 * macos_bt_hci=2 (or macos_bt_iokit=1) adds the user client below; 1 alone keeps the first
 * attempt's behaviour exactly: the service, and kIOReturnUnsupported for every open.
 */
class IOBluetoothHCIUserClient;

class IOBluetoothHCIController : public IOService
{
	OSDeclareDefaultStructors(IOBluetoothHCIController);

public:
	virtual IOReturn newUserClient(task_t owningTask, void * securityID, UInt32 type,
	    OSDictionary * properties, IOUserClient ** handler) APPLE_KEXT_OVERRIDE;

	/* The three things the user client asks of the service it was opened on. */
	uint32_t controllerPowerState(void);
	void publishPowerState(void);
	void readControllerInfo(void);
};

OSDefineMetaClassAndStructors(IOBluetoothHCIController, IOService);

static VayuBluetoothNub * g_vayu_bt_nub[VAYU_BT_DT_NAMES];
static bool g_vayu_bt_dt_armio_attached;
static IOBluetoothHCIController * g_vayu_bt_hci;
static const char * const g_vayu_bt_name[VAYU_BT_DT_NAMES] = { "marconi-bt", "bluetooth" };

static void
vayu_bt_set_data(IOService * service, const char * key, const void * bytes, unsigned int length)
{
	OSData * data = OSData::withBytes(bytes, length);

	if (data != NULL) {
		service->setProperty(key, data);
		data->release();
	}
}

static void
vayu_bt_set_u32(IOService * service, const char * key, unsigned long long value)
{
	OSNumber * number = OSNumber::withNumber(value, 32);

	if (number != NULL) {
		service->setProperty(key, number);
		number->release();
	}
}

static void
vayu_bt_format_address(const uint8_t * mac, char out[18])
{
	/* mac is in HCI little-endian byte order; macOS Address string is MSB-first "aa-bb-cc-dd-ee-ff". */
	snprintf(out, 18, "%02x-%02x-%02x-%02x-%02x-%02x",
	    (unsigned)mac[5], (unsigned)mac[4], (unsigned)mac[3],
	    (unsigned)mac[2], (unsigned)mac[1], (unsigned)mac[0]);
}

/*
 * The log line goes to the loader's log as well as to IOLog: the kernel message buffer is 128 KB and
 * a run's boot wraps it long before the user client's first call.
 */
static void btucLog(const char * format, ...) __printflike(1, 2);
static void
btucLog(const char * format, ...)
{
	char line[320];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char * c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	IOLog("%s", line);
}

static void
vayu_bt_set_string(IOService * service, const char * key, const char * value)
{
	OSString * string = OSString::withCString(value);

	if (string != NULL) {
		service->setProperty(key, string);
		string->release();
	}
}

/* A bridge errno as an IOReturn (bsd/dev/vayu_bt.c's section says which errno means what). */
static IOReturn
btucResult(int error)
{
	switch (error) {
	case 0:         return kIOReturnSuccess;
	case EINVAL:    return kIOReturnBadArgument;
	case ENXIO:     return kIOReturnNotReady;
	case EBUSY:     return kIOReturnBusy;
	case ETIMEDOUT: return kIOReturnTimeout;
	case ENOSPC:    return kIOReturnNoSpace;
	case ENOTSUP:   return kIOReturnUnsupported;
	case EAGAIN:    return kIOReturnNotReady;
	default:        return kIOReturnError;
	}
}

/* One H4 command packet with no parameters: type 0x01, the opcode little-endian, length 0. */
static void
btucCommand(uint16_t opcode, uint8_t out[4])
{
	out[0] = 0x01;                          /* H4: HCI command */
	out[1] = (uint8_t)(opcode & 0xff);
	out[2] = (uint8_t)(opcode >> 8);
	out[3] = 0x00;
}

/*
 * The parameters of a Command Complete for opcode, or NULL: ev[0..2] are type, code and length,
 * ev[3] the number of packets, ev[4..5] the opcode and ev[6] the status (7.7.14). A status other
 * than 0 is the controller's own refusal, not a parameter set.
 */
static const uint8_t *
btucComplete(const uint8_t * ev, uint32_t length, uint16_t opcode, uint32_t * params)
{
	if (length < 7 || ev[0] != 0x04 || ev[1] != 0x0e || ev[6] != 0x00) {
		return NULL;
	}
	if ((((uint16_t)ev[5] << 8) | (uint16_t)ev[4]) != opcode) {
		return NULL;
	}
	*params = length - 7;
	return ev + 7;
}

/*
 * A structure answer: inline for a buffer XNU hands over that way, through the memory descriptor for
 * one over 4 KB (the shape MiniAppleKeyStore.cpp's answer() uses). The length is checked against the
 * caller's own buffer before a byte is written.
 */
static IOReturn
btucAnswer(IOExternalMethodArguments * args, const uint8_t * bytes, uint32_t length)
{
	if (args->structureOutputDescriptor != NULL) {
		IOMemoryDescriptor * out = args->structureOutputDescriptor;
		IOReturn ret;

		if (out->getLength() < length) {
			return kIOReturnNoSpace;
		}
		ret = out->prepare();
		if (ret == kIOReturnSuccess) {
			out->writeBytes(0, bytes, length);
			out->complete();
			args->structureOutputDescriptorSize = length;
		}
		return ret;
	}
	if (args->structureOutput == NULL || args->structureOutputSize < length) {
		return kIOReturnNoSpace;
	}
	memcpy(args->structureOutput, bytes, length);
	args->structureOutputSize = length;
	return kIOReturnSuccess;
}

/*
 * The user client macOS 13.4's IOBluetooth.framework (IOBluetoothHostController) and bluetoothd
 * (HIDShim) open on IOBluetoothHCIController: macos_bt_hci=2 or macos_bt_iokit=1, types 0..3.
 *
 * Everything it answers is bounded by the request's own counts before a byte is written, an unknown
 * selector is said once and refused, and an asynchronous call is refused outright -- this client has
 * no asynchronous answer yet, and a wake port that no one ever sends to would leave the caller
 * waiting for ever. The one port it keeps is the type 0 notification port, given back when it is
 * replaced and in clientClose(): nothing is sent to it yet, for the same reason.
 */
class IOBluetoothHCIUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(IOBluetoothHCIUserClient);

	IOBluetoothHCIController * fOwner;
	bool                       fNotifyUsed[4];
	UInt32                     fNotifyTypes[4];
	mach_port_t                fNotifyPorts[4];
	io_user_reference_t        fNotifyRefCon[4];
	IOBufferMemoryDescriptor * fShmem[4];
	UInt32                     fShmemTypes[4];
	bool                       fShmemUsed[4];
	uint32_t                   fType;
	char                       fName[32];
	/* F45_02_BT_HB_MEMBERS: thread_call_t + generation counter + fNotifyLock (zero WL race/UAF) */
	IOLock *                   fNotifyLock;
	thread_call_t              fHeartbeatCall;
	uint32_t                   fHeartbeatGen;
	pid_t                      fClientPid;
	bool                       fHeartbeatClosing;
	uint32_t                   fHeartbeatSent;
	uint32_t                   fHeartbeatConsecErrs;

	IOReturn method(uint32_t selector, IOExternalMethodArguments * args);
	IOReturn unknown(uint32_t selector, IOExternalMethodArguments * args);
	IOReturn answer(IOExternalMethodArguments * args, const uint8_t * bytes, uint32_t length,
	    uint64_t * out);
	void teardownHeartbeat(void);
	void armHeartbeatLocked(uint32_t delay_ms);
	bool enqueueHeartbeatDataQueueLocked(uint32_t seq);
	void sendHeartbeatTick(uint32_t gen);
	static void heartbeatCallout(thread_call_param_t param0, thread_call_param_t param1);

public:
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type,
	    OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual void stop(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type,
	    io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits * options,
	    IOMemoryDescriptor ** memory) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target,
	    void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOBluetoothHCIUserClient, IOUserClient);

bool
IOBluetoothHCIUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type,
    OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	fOwner = NULL;
	for (unsigned i = 0; i < 4; i++) {
		fNotifyUsed[i] = false;
		fNotifyTypes[i] = 0;
		fNotifyPorts[i] = NULL;
		fNotifyRefCon[i] = 0;
		fShmem[i] = NULL;
		fShmemTypes[i] = 0;
		fShmemUsed[i] = false;
	}
	fType = type;
	fName[0] = 0;
	proc_selfname(fName, sizeof(fName));
	/* F45_02_BT_HB_INIT */
	fNotifyLock = IOLockAlloc();
	fHeartbeatCall = NULL;
	fHeartbeatGen = 0;
	fClientPid = proc_selfpid();
	fHeartbeatClosing = false;
	fHeartbeatSent = 0;
	fHeartbeatConsecErrs = 0;
	return true;
}

bool
IOBluetoothHCIUserClient::start(IOService * provider)
{
	fOwner = OSDynamicCast(IOBluetoothHCIController, provider);
	if (fOwner == NULL || !IOUserClient::start(provider)) {
		return false;
	}
	/*
	 * The properties the framework reads before it sends anything are refreshed here, on this
	 * client's own thread, and the three reads that need the controller itself (its features, its
	 * name, its scan state) go through the bridge once. Each of them says no at once when the
	 * transport is not up or a POSIX client has it, so an open before step 9 changes nothing.
	 */
	if (vayu_bt_bridge_user_client()) {
		fOwner->publishPowerState();
		fOwner->readControllerInfo();
	}
	/* F45_02_BT_HB_START: allocate race-free thread_call_t when vayu_bt_hb_fix != 0 */
	if (vayu_bt_hb_fix_mode() != 0u && fNotifyLock != NULL) {
		thread_call_t call = thread_call_allocate_with_options(
		    &IOBluetoothHCIUserClient::heartbeatCallout, (thread_call_param_t)this,
		    THREAD_CALL_PRIORITY_KERNEL_HIGH, THREAD_CALL_OPTIONS_ONCE);
		if (call != NULL) {
			IOLockLock(fNotifyLock);
			fHeartbeatCall = call;
			IOLockUnlock(fNotifyLock);
		}
	}
	btucLog("IOBluetoothHCIController: %s[%d] opened type %u: IOBluetoothHCIUserClient is up "
	    "(controller power %u, transport %s, hb_fix %u, init %u ms, period %u ms)\n",
	    fName, (int)fClientPid, (unsigned)fType,
	    (unsigned)fOwner->controllerPowerState(),
	    vayu_bt_bridge_transport_up() ? "up" : "not up",
	    (unsigned)vayu_bt_hb_fix_mode(), (unsigned)vayu_bt_hb_init_ms(),
	    (unsigned)vayu_bt_hb_period_ms());
	return true;
}

/* F45_02_BT_HB_LIFECYCLE: synchronous thread_call_cancel_wait teardown + bounded Mach/IODataQueue heartbeat */
void
IOBluetoothHCIUserClient::teardownHeartbeat(void)
{
	thread_call_t call = NULL;

	if (fNotifyLock != NULL) {
		IOLockLock(fNotifyLock);
		fHeartbeatClosing = true;
		fHeartbeatGen++;
		call = fHeartbeatCall;
		fHeartbeatCall = NULL;
		IOLockUnlock(fNotifyLock);
	} else {
		fHeartbeatClosing = true;
		fHeartbeatGen++;
		call = fHeartbeatCall;
		fHeartbeatCall = NULL;
	}
	if (call != NULL) {
		thread_call_cancel_wait(call);
		thread_call_free(call);
	}
}

void
IOBluetoothHCIUserClient::armHeartbeatLocked(uint32_t delay_ms)
{
	if (fHeartbeatClosing || fHeartbeatCall == NULL) {
		return;
	}
	uint64_t deadline = 0;
	clock_interval_to_deadline(delay_ms, kMillisecondScale, &deadline);
	thread_call_enter1_delayed(fHeartbeatCall,
	    (thread_call_param_t)(uintptr_t)fHeartbeatGen, deadline);
}

bool
IOBluetoothHCIUserClient::enqueueHeartbeatDataQueueLocked(uint32_t seq)
{
	IOBufferMemoryDescriptor * md = NULL;
	for (unsigned i = 0; i < 4; i++) {
		if (fShmemUsed[i] && fShmemTypes[i] == VAYU_BT_SHMEM_TYPE_FE && fShmem[i] != NULL) {
			md = fShmem[i];
			break;
		}
	}
	if (md == NULL) {
		return false;
	}
	uint8_t * raw = (uint8_t *)md->getBytesNoCopy();
	if (raw == NULL) {
		return false;
	}
	IODataQueueMemory * dq = (IODataQueueMemory *)raw;
	const uint32_t max_q = VAYU_BT_SHMEM_SIZE - (uint32_t)DATA_QUEUE_MEMORY_HEADER_SIZE -
	    (uint32_t)DATA_QUEUE_MEMORY_APPENDIX_SIZE;
	const uint32_t qsize = dq->queueSize;
	const uint32_t head = os_atomic_load(&dq->head, acquire);
	const uint32_t tail = dq->tail;
	const uint32_t data_size = sizeof(uint32_t);
	const uint32_t entry_size = (uint32_t)DATA_QUEUE_ENTRY_HEADER_SIZE + data_size;
	if (qsize == 0u || qsize > max_q || head > qsize || tail > qsize || entry_size >= qsize) {
		return false;
	}
	uint8_t * base = raw + DATA_QUEUE_MEMORY_HEADER_SIZE;
	if (tail >= head) {
		if (qsize - tail >= entry_size) {
			uint32_t new_tail = tail + entry_size;
			if (new_tail == qsize && head == 0u) {
				return false;
			}
			memcpy(base + tail, &data_size, sizeof(data_size));
			memcpy(base + tail + DATA_QUEUE_ENTRY_HEADER_SIZE, &seq, sizeof(seq));
			os_atomic_store(&dq->tail, new_tail, release);
			return true;
		}
		if (head <= entry_size) {
			return false;
		}
		uint32_t zero_sz = 0u;
		memcpy(base + tail, &zero_sz, sizeof(zero_sz));
		memcpy(base, &data_size, sizeof(data_size));
		memcpy(base + DATA_QUEUE_ENTRY_HEADER_SIZE, &seq, sizeof(seq));
		os_atomic_store(&dq->tail, entry_size, release);
		return true;
	}
	if (head - tail <= entry_size) {
		return false;
	}
	memcpy(base + tail, &data_size, sizeof(data_size));
	memcpy(base + tail + DATA_QUEUE_ENTRY_HEADER_SIZE, &seq, sizeof(seq));
	os_atomic_store(&dq->tail, tail + entry_size, release);
	return true;
}

void
IOBluetoothHCIUserClient::heartbeatCallout(thread_call_param_t param0, thread_call_param_t param1)
{
	IOBluetoothHCIUserClient * self = (IOBluetoothHCIUserClient *)param0;

	if (self != NULL) {
		self->sendHeartbeatTick((uint32_t)(uintptr_t)param1);
	}
}

void
IOBluetoothHCIUserClient::sendHeartbeatTick(uint32_t gen)
{
	uint32_t mode = vayu_bt_hb_fix_mode();
	bool rearm = false;
	mach_msg_return_t kr = MACH_MSG_SUCCESS;
	bool log_tick = false;
	bool log_err = false;
	bool dq_pushed = false;
	uint32_t sent_snap = 0;

	if (mode == 0u || fNotifyLock == NULL) {
		return;
	}
	IOLockLock(fNotifyLock);
	if (!fHeartbeatClosing && !isInactive() && fHeartbeatCall != NULL && gen == fHeartbeatGen) {
		mach_port_t port = NULL;
		io_user_reference_t refCon = 0;
		for (unsigned i = 0; i < 4; i++) {
			if (fNotifyUsed[i] && fNotifyTypes[i] == VAYU_BT_NOTIFY_TYPE_BLUT &&
			    fNotifyPorts[i] != NULL) {
				port = fNotifyPorts[i];
				refCon = fNotifyRefCon[i];
				break;
			}
		}
		if (port != NULL) {
			if (mode == 3u) {
				struct {
					mach_msg_header_t      hdr;
					OSNotificationHeader64 notify;
				} msg;
				bzero(&msg, sizeof(msg));
				msg.hdr.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
				msg.hdr.msgh_size = sizeof(msg);
				msg.hdr.msgh_remote_port = port;
				msg.hdr.msgh_local_port = MACH_PORT_NULL;
				msg.hdr.msgh_id = kOSNotificationMessageID;
				msg.notify.size = 0;
				msg.notify.type = kIOServiceMessageNotificationType;
				msg.notify.reference[kIOAsyncCalloutFuncIndex] = 0;
				msg.notify.reference[kIOAsyncCalloutRefconIndex] = refCon;
				kr = mach_msg_send_from_kernel_with_options(&msg.hdr, msg.hdr.msgh_size,
				    MACH_SEND_TIMEOUT, MACH_MSG_TIMEOUT_NONE);
			} else {
				if (mode == 4u) {
					dq_pushed = enqueueHeartbeatDataQueueLocked(fHeartbeatSent + 1u);
				}
				mach_msg_header_t msg;
				bzero(&msg, sizeof(msg));
				msg.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
				msg.msgh_size = sizeof(msg);
				msg.msgh_remote_port = port;
				msg.msgh_local_port = MACH_PORT_NULL;
				msg.msgh_id = (mode == 2u) ? (mach_msg_id_t)VAYU_BT_NOTIFY_TYPE_BLUT : 0;
				kr = mach_msg_send_from_kernel_with_options(&msg, msg.msgh_size,
				    MACH_SEND_TIMEOUT, MACH_MSG_TIMEOUT_NONE);
			}
			if (kr == MACH_MSG_SUCCESS || kr == MACH_SEND_TIMED_OUT) {
				fHeartbeatSent++;
				fHeartbeatConsecErrs = 0;
				sent_snap = fHeartbeatSent;
				log_tick = (fHeartbeatSent <= 4u) || ((fHeartbeatSent % 16u) == 0u);
				rearm = !fHeartbeatClosing;
			} else if (kr == MACH_SEND_INVALID_DEST) {
				fHeartbeatConsecErrs++;
				sent_snap = fHeartbeatSent;
				log_err = true;
				rearm = false;
			} else {
				fHeartbeatConsecErrs++;
				sent_snap = fHeartbeatSent;
				log_err = (fHeartbeatConsecErrs == 1 || fHeartbeatConsecErrs >= VAYU_BT_HB_MAX_CONSEC_ERRS);
				rearm = !fHeartbeatClosing && (fHeartbeatConsecErrs < VAYU_BT_HB_MAX_CONSEC_ERRS);
			}
			if (rearm && !fHeartbeatClosing && fHeartbeatCall != NULL && gen == fHeartbeatGen) {
				armHeartbeatLocked(vayu_bt_hb_period_ms());
			}
		}
	}
	IOLockUnlock(fNotifyLock);
	if (log_tick) {
		btucLog("IOBluetoothHCIController: %s[%d] 'BluT' heartbeat #%u sent (mode %u, period %u ms, dq %u, kr %#x)\n",
		    fName, (int)fClientPid, (unsigned)sent_snap, (unsigned)mode,
		    (unsigned)vayu_bt_hb_period_ms(), dq_pushed ? 1u : 0u, (unsigned)kr);
	} else if (log_err) {
		btucLog("IOBluetoothHCIController: %s[%d] 'BluT' heartbeat send kr=%#x (sent %u, rearm %u)\n",
		    fName, (int)fClientPid, (unsigned)kr, (unsigned)sent_snap, rearm ? 1u : 0u);
	}
}

void
IOBluetoothHCIUserClient::stop(IOService * provider)
{
	teardownHeartbeat();
	IOUserClient::stop(provider);
}

IOReturn
IOBluetoothHCIUserClient::clientClose(void)
{
	mach_port_t to_release[4] = { NULL, NULL, NULL, NULL };

	teardownHeartbeat();
	if (fNotifyLock != NULL) {
		IOLockLock(fNotifyLock);
	}
	for (unsigned i = 0; i < 4; i++) {
		to_release[i] = fNotifyPorts[i];
		fNotifyPorts[i] = NULL;
		fNotifyUsed[i] = false;
		fNotifyTypes[i] = 0;
		fNotifyRefCon[i] = 0;
	}
	if (fNotifyLock != NULL) {
		IOLockUnlock(fNotifyLock);
	}
	for (unsigned i = 0; i < 4; i++) {
		if (to_release[i] != NULL) {
			releaseNotificationPort(to_release[i]);
		}
	}
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
IOBluetoothHCIUserClient::free(void)
{
	mach_port_t to_release[4] = { NULL, NULL, NULL, NULL };

	teardownHeartbeat();
	if (fNotifyLock != NULL) {
		IOLockLock(fNotifyLock);
	}
	for (unsigned i = 0; i < 4; i++) {
		to_release[i] = fNotifyPorts[i];
		fNotifyPorts[i] = NULL;
		fNotifyUsed[i] = false;
		fNotifyTypes[i] = 0;
		fNotifyRefCon[i] = 0;
	}
	if (fNotifyLock != NULL) {
		IOLockUnlock(fNotifyLock);
	}
	for (unsigned i = 0; i < 4; i++) {
		if (to_release[i] != NULL) {
			releaseNotificationPort(to_release[i]);
		}
		if (fShmem[i] != NULL) {
			fShmem[i]->release();
			fShmem[i] = NULL;
		}
		fShmemUsed[i] = false;
	}
	if (fNotifyLock != NULL) {
		IOLockFree(fNotifyLock);
		fNotifyLock = NULL;
	}
	IOUserClient::free();
}

/* F45_02_BT_HB_REGPORT_AND_SHMEM */
IOReturn
IOBluetoothHCIUserClient::registerNotificationPort(mach_port_t port, UInt32 type,
    io_user_reference_t refCon)
{
	mach_port_t old = NULL;
	bool arm_hb = false;
	unsigned slot = 4;

	if (fNotifyLock != NULL) {
		IOLockLock(fNotifyLock);
	}
	for (unsigned i = 0; i < 4; i++) {
		if (fNotifyUsed[i] && fNotifyTypes[i] == type) {
			slot = i;
			break;
		}
	}
	if (slot == 4) {
		for (unsigned i = 0; i < 4; i++) {
			if (!fNotifyUsed[i]) {
				slot = i;
				break;
			}
		}
	}
	if (slot == 4) {
		slot = 3;
	}
	old = fNotifyPorts[slot];
	fNotifyUsed[slot] = (port != NULL);
	fNotifyTypes[slot] = type;
	fNotifyPorts[slot] = port;
	fNotifyRefCon[slot] = refCon;
	if (vayu_bt_hb_fix_mode() != 0u && type == VAYU_BT_NOTIFY_TYPE_BLUT &&
	    !fHeartbeatClosing && fHeartbeatCall != NULL) {
		fHeartbeatConsecErrs = 0;
		fHeartbeatGen++;
		if (port != NULL) {
			armHeartbeatLocked(vayu_bt_hb_init_ms());
			arm_hb = true;
		} else {
			thread_call_cancel(fHeartbeatCall);
		}
	}
	if (fNotifyLock != NULL) {
		IOLockUnlock(fNotifyLock);
	}
	if (old != NULL) {
		releaseNotificationPort(old);
	}
	btucLog("IOBluetoothHCIController: %s[%d] notification port for type %#x slot %u (reference %#llx%s)\n",
	    fName, (int)fClientPid, (unsigned)type, slot, (unsigned long long)refCon,
	    arm_hb ? ", hb armed" : "");
	return kIOReturnSuccess;
}

IOReturn
IOBluetoothHCIUserClient::clientMemoryForType(UInt32 type, IOOptionBits * options,
    IOMemoryDescriptor ** memory)
{
	unsigned slot = 4;
	IOBufferMemoryDescriptor * md;
	bool dq_inited = false;

	if (memory == NULL) {
		return kIOReturnBadArgument;
	}
	if (fNotifyLock != NULL) {
		IOLockLock(fNotifyLock);
	}
	for (unsigned i = 0; i < 4; i++) {
		if (fShmemUsed[i] && fShmemTypes[i] == type) {
			slot = i;
			break;
		}
	}
	if (slot == 4) {
		for (unsigned i = 0; i < 4; i++) {
			if (!fShmemUsed[i]) {
				slot = i;
				break;
			}
		}
	}
	if (slot == 4) {
		if (fNotifyLock != NULL) {
			IOLockUnlock(fNotifyLock);
		}
		return kIOReturnNoResources;
	}
	if (fShmem[slot] == NULL) {
		/* 64 KB shared page for macOS bluetoothd IODataQueue / shared state */
		md = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
		    kIODirectionInOut | kIOMemoryKernelUserShared, VAYU_BT_SHMEM_SIZE, PAGE_SIZE);
		if (md == NULL) {
			if (fNotifyLock != NULL) {
				IOLockUnlock(fNotifyLock);
			}
			return kIOReturnNoMemory;
		}
		bzero(md->getBytesNoCopy(), VAYU_BT_SHMEM_SIZE);
		if (vayu_bt_hb_fix_mode() != 0u &&
		    (type == VAYU_BT_SHMEM_TYPE_FE || type == VAYU_BT_SHMEM_TYPE_FF)) {
			IODataQueueMemory * dq = (IODataQueueMemory *)md->getBytesNoCopy();
			dq->queueSize = VAYU_BT_SHMEM_SIZE - (uint32_t)DATA_QUEUE_MEMORY_HEADER_SIZE -
			    (uint32_t)DATA_QUEUE_MEMORY_APPENDIX_SIZE;
			dq->head = 0;
			dq->tail = 0;
			dq_inited = true;
		}
		fShmem[slot] = md;
		fShmemTypes[slot] = type;
		fShmemUsed[slot] = true;
	}
	fShmem[slot]->retain();
	*memory = fShmem[slot];
	if (fNotifyLock != NULL) {
		IOLockUnlock(fNotifyLock);
	}
	if (options != NULL) {
		*options = 0;
	}
	btucLog("IOBluetoothHCIController: %s[%d] clientMemoryForType %#x slot %u (%u B%s)\n",
	    fName, (int)fClientPid, (unsigned)type, slot, (unsigned)VAYU_BT_SHMEM_SIZE,
	    dq_inited ? ", IODataQueue init" : "");
	return kIOReturnSuccess;
}

IOReturn
IOBluetoothHCIUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch __unused, OSObject * target __unused,
    void * reference __unused)
{
	IOReturn result;

	if (args == NULL) {
		return kIOReturnBadArgument;
	}
	/*
	 * An asynchronous call carries a wake port the kernel owns once the call is in, and an answer
	 * this client does not have: refuse it and leave the right with the caller's MIG machinery
	 * (it takes the right back on an error), so nothing dangles and nothing is released twice.
	 */
	if (args->asyncWakePort != NULL || args->asyncReference != NULL) {
		static uint32_t said;

		if (said++ < 8) {
			btucLog("IOBluetoothHCIController: %s[%d] selector %u is asynchronous (%u reference "
			    "word(s)): this client answers nothing asynchronously yet\n", fName,
			    proc_selfpid(), (unsigned)selector, (unsigned)args->asyncReferenceCount);
		}
		if (args->asyncWakePort != NULL && args->asyncReference != NULL &&
		    args->asyncReferenceCount != 0) {
			releaseAsyncReference64(args->asyncReference);
		}
		return kIOReturnUnsupported;
	}
	result = method(selector, args);
	if (result == kIOReturnUnsupported) {
		result = unknown(selector, args);
	}
	return result;
}

IOReturn
IOBluetoothHCIUserClient::method(uint32_t selector, IOExternalMethodArguments * args)
{
	uint64_t * out = args->scalarOutput;
	uint32_t scalars = args->scalarOutputCount;
	uint8_t packet[VAYU_BT_UC_PACKET_MAX];
	uint32_t got = 0;
	int error;

	switch (selector) {
	case kBTUCGetABI:
		if (out == NULL || scalars < 2) {
			return kIOReturnBadArgument;
		}
		out[0] = VAYU_BT_UC_ABI;
		out[1] = VAYU_BT_UC_FEATURES;
		args->scalarOutputCount = 2;
		return kIOReturnSuccess;

	case kBTUCGetAddress: {
		uint8_t mac[6];

		if (out == NULL || scalars < 1) {
			return kIOReturnBadArgument;
		}
		error = vayu_bt_bridge_address(mac);
		if (error != 0) {
			return btucResult(error);
		}
		/* HCI order (least significant byte first) in the low 48 bits, as the controller said it */
		out[0] = (uint64_t)mac[0] | ((uint64_t)mac[1] << 8) | ((uint64_t)mac[2] << 16) |
		    ((uint64_t)mac[3] << 24) | ((uint64_t)mac[4] << 32) | ((uint64_t)mac[5] << 40);
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;
	}

	case kBTUCGetAddressText: {
		uint8_t mac[6];
		char text[18];

		if (args->structureOutput == NULL && args->structureOutputDescriptor == NULL) {
			return kIOReturnBadArgument;
		}
		error = vayu_bt_bridge_address(mac);
		if (error != 0) {
			return btucResult(error);
		}
		vayu_bt_format_address(mac, text);      /* the same string the Address property carries */
		return btucAnswer(args, (const uint8_t *)text, sizeof(text));
	}

	case kBTUCGetPower:
		if (out == NULL || scalars < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = fOwner != NULL ? fOwner->controllerPowerState() : 0;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kBTUCSetPower:
		if (args->scalarInput == NULL || args->scalarInputCount < 1) {
			return kIOReturnBadArgument;
		}
		return btucResult(vayu_bt_bridge_power_set((uint32_t)args->scalarInput[0]));

	case kBTUCGetVersion: {
		uint32_t version[5];

		if (out == NULL || scalars < 5) {
			return kIOReturnBadArgument;
		}
		error = vayu_bt_bridge_version(version);
		if (error != 0) {
			return btucResult(error);
		}
		for (unsigned int i = 0; i < 5; i++) {
			out[i] = version[i];
		}
		args->scalarOutputCount = 5;
		return kIOReturnSuccess;
	}

	case kBTUCSendCommand: {
		uint32_t timeout;

		if (args->scalarInput == NULL || args->scalarInputCount < 1 || out == NULL ||
		    scalars < 1) {
			return kIOReturnBadArgument;
		}
		if (args->structureInput == NULL || args->structureInputSize < 4 ||
		    args->structureInputSize > sizeof(packet) ||
		    (args->structureOutput == NULL && args->structureOutputDescriptor == NULL)) {
			return kIOReturnBadArgument;
		}
		timeout = (uint32_t)args->scalarInput[0];
		if (timeout == 0 || timeout > 30000) {
			timeout = 1000;         /* (0 asks for the bridge's own default; 30 s is the ceiling) */
		}
		error = vayu_bt_bridge_command((const uint8_t *)args->structureInput,
		    args->structureInputSize, packet, sizeof(packet), &got, timeout);
		if (error != 0) {
			return btucResult(error);
		}
		if (got == 0) {
			return kIOReturnNoSpace;
		}
		return answer(args, packet, got, out);
	}

	case kBTUCReadEvent: {
		uint32_t timeout;

		if (args->scalarInput == NULL || args->scalarInputCount < 1 || out == NULL ||
		    scalars < 1) {
			return kIOReturnBadArgument;
		}
		if (args->structureOutput == NULL && args->structureOutputDescriptor == NULL) {
			return kIOReturnBadArgument;
		}
		timeout = (uint32_t)args->scalarInput[0];
		if (timeout == 0 || timeout > 30000) {
			timeout = 1000;
		}
		error = vayu_bt_bridge_event(packet, sizeof(packet), &got, timeout);
		if (error != 0) {
			return btucResult(error);
		}
		if (got == 0) {
			return kIOReturnNoSpace;
		}
		return answer(args, packet, got, out);
	}

	case kBTUCGetState:
		if (out == NULL || scalars < 3) {
			return kIOReturnBadArgument;
		}
		out[0] = fOwner != NULL ? fOwner->controllerPowerState() : 0;
		out[1] = vayu_bt_bridge_transport_up() ? 1 : 0;
		out[2] = vayu_bt_bridge_user_client() ? 1 : 0;
		args->scalarOutputCount = 3;
		return kIOReturnSuccess;

	default:
		break;
	}
	return kIOReturnUnsupported;
}

/*
 * The two selectors that hand a whole H4 packet back (kBTUCSendCommand, kBTUCReadEvent): the answer
 * into the caller's structure and its length as the one scalar out.
 */
IOReturn
IOBluetoothHCIUserClient::answer(IOExternalMethodArguments * args, const uint8_t * bytes,
    uint32_t length, uint64_t * out)
{
	IOReturn result = btucAnswer(args, bytes, length);

	if (result != kIOReturnSuccess) {
		return result;
	}
	out[0] = length;
	args->scalarOutputCount = 1;
	return kIOReturnSuccess;
}

/*
 * A selector this client does not answer: said once per number, with the call's shape. That line is
 * the point of the first run -- it is how Apple's own selector numbers, which no header publishes,
 * are learned -- so it is not a complaint but a measurement, and it cannot flood a log.
 */
IOReturn
IOBluetoothHCIUserClient::unknown(uint32_t selector, IOExternalMethodArguments * args)
{
	static uint32_t told[8];                /* selectors 0..255, one bit each */
	static uint32_t toldOther;
	bool say;

	if (selector < 256) {
		say = (os_atomic_or_orig(&told[selector >> 5], 1u << (selector & 31), relaxed) &
		    (1u << (selector & 31))) == 0;
	} else {
		say = os_atomic_inc_orig(&toldOther, relaxed) < 16;
	}
	if (say) {
		btucLog("IOBluetoothHCIController: %s[%d] selector %u is not one this client answers "
		    "(scalars %u in, %u out; structure %u in, %u out)\n", fName, proc_selfpid(),
		    (unsigned)selector, (unsigned)args->scalarInputCount,
		    (unsigned)args->scalarOutputCount, (unsigned)args->structureInputSize,
		    (unsigned)args->structureOutputSize);
	}
	return kIOReturnUnsupported;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/* The controller's power state as bsd/dev/vayu_bt.c keeps it: 0 before step 8's HCI_Reset, 1 after. */
uint32_t
IOBluetoothHCIController::controllerPowerState(void)
{
	uint32_t state = 0;

	if (vayu_bt_bridge_power(&state) != 0) {
		return 0;
	}
	return state;
}

/*
 * The names macOS 13.4's two sides read for the controller's power. They follow the driver's own
 * state, never a wish: the keys exist so that a framework that asks the registry before it sends its
 * first command finds the truth, and HCIControllerPowerIsOn is the one IOBluetooth's
 * host-controller side tests when it decides whether it has a radio at all.
 */
void
IOBluetoothHCIController::publishPowerState(void)
{
	uint32_t state = controllerPowerState();

	vayu_bt_set_u32(this, "ControllerPowerState", state);
	vayu_bt_set_u32(this, "HCIControllerPowerState", state);
	vayu_bt_set_u32(this, "PowerState", state);
	vayu_bt_set_u32(this, "IOBluetoothHCIControllerInternalPowerState", state != 0 ? 1 : 0);
	setProperty("HCIControllerPowerIsOn", state != 0);
}

/*
 * The three properties this driver has no reading for until it asks the controller: its supported
 * features (Read_Local_Supported_Features 0x1003), its local name (Read_Local_Name 0x0C14) and its
 * inquiry-scan state (Read_Scan_Enable 0x0C19). Through the bridge, once, only while the transport
 * is up and no POSIX client has it; a read that fails leaves its property absent, which is the
 * truth, rather than a made-up value. HCIVersion/LMPVersion/Manufacturer/LMPSubversion come from
 * step 8's own Read_Local_Version, so those cost nothing here.
 */
void
IOBluetoothHCIController::readControllerInfo(void)
{
	static bool done;
	static uint32_t have;                   /* the reads that answered, one bit each: 1 version,
	                                         * 2 features, 4 name, 8 scan */
	static volatile uint32_t running;
	uint8_t command[4];
	uint8_t event[VAYU_BT_UC_PACKET_MAX];
	uint32_t got = 0, length = 0;
	const uint8_t * p;
	uint32_t version[5];
	int error;

	if (done || !vayu_bt_bridge_uc_info() || !vayu_bt_bridge_user_client() ||
	    !vayu_bt_bridge_transport_up()) {
		return;
	}
	if (!__sync_bool_compare_and_swap(&running, 0u, 1u)) {
		return;
	}
	error = vayu_bt_bridge_version(version);
	if (error == 0) {
		vayu_bt_set_u32(this, "HCIVersion", version[0]);
		vayu_bt_set_u32(this, "HCIRevision", version[1]);
		vayu_bt_set_u32(this, "LMPVersion", version[2]);
		vayu_bt_set_u32(this, "Manufacturer", version[3]);
		vayu_bt_set_u32(this, "LMPSubversion", version[4]);
		have |= 1;
	}

	btucCommand(0x1003, command);           /* HCI_Read_Local_Supported_Features */
	error = vayu_bt_bridge_command(command, sizeof(command), event, sizeof(event), &got, 1000);
	if (error == 0 && (p = btucComplete(event, got, 0x1003, &length)) != NULL && length >= 8) {
		vayu_bt_set_data(this, "SupportedFeatures", p, 8);
		have |= 2;
	}

	btucCommand(0x0c14, command);           /* HCI_Read_Local_Name */
	error = vayu_bt_bridge_command(command, sizeof(command), event, sizeof(event), &got, 1000);
	if (error == 0 && (p = btucComplete(event, got, 0x0c14, &length)) != NULL && length != 0) {
		char name[VAYU_BT_UC_NAME_MAX + 1];
		uint32_t limit = length < VAYU_BT_UC_NAME_MAX ? length : VAYU_BT_UC_NAME_MAX;

		memcpy(name, p, limit);
		name[limit] = 0;
		if (name[0] != 0) {
			vayu_bt_set_string(this, "DeviceName", name);
			have |= 4;
		}
	}

	btucCommand(0x0c19, command);           /* HCI_Read_Scan_Enable */
	error = vayu_bt_bridge_command(command, sizeof(command), event, sizeof(event), &got, 1000);
	if (error == 0 && (p = btucComplete(event, got, 0x0c19, &length)) != NULL && length >= 1) {
		/* the inquiry-scan bit: what makes the local controller discoverable (7.4.7) */
		vayu_bt_set_u32(this, "DiscoverableState", (p[0] & 0x02) != 0 ? 1 : 0);
		have |= 8;
	}

	done = (have & 0x0f) == 0x0f;
	btucLog("IOBluetoothHCIController: the controller's own properties: %s%s%s%s%s\n",
	    (have & 1) ? "version " : "", (have & 2) ? "features " : "",
	    (have & 4) ? "name " : "", (have & 8) ? "scan state " : "",
	    have == 0 ? "none answered (the transport is up but the controller did not answer)" : "");
	running = 0;
}

IOReturn
IOBluetoothHCIController::newUserClient(task_t owningTask, void * securityID, UInt32 type,
    OSDictionary * properties, IOUserClient ** handler)
{
	static unsigned said;

	if (handler == NULL) {
		return kIOReturnBadArgument;
	}
	*handler = NULL;

	/*
	 * macos_bt_hci=2 or macos_bt_iokit=1, and types 0..3: the client IOBluetooth.framework and
	 * bluetoothd open (0 is the one both use). Every other open -- and every open with the switch
	 * off, which is the default -- keeps the answer this file always gave, with its exact line.
	 */
	if (vayu_bt_bridge_user_client() && type <= 3) {
		IOBluetoothHCIUserClient * client = OSTypeAlloc(IOBluetoothHCIUserClient);
		char name[32];

		if (client == NULL) {
			IOLog("IOBluetoothHCIController: newUserClient type %u: no memory for the client\n",
			    (unsigned)type);
			return kIOReturnNoMemory;
		}
		if (!client->initWithTask(owningTask, securityID, type, properties) ||
		    !client->attach(this)) {
			OSSafeReleaseNULL(client);
			return kIOReturnNoMemory;
		}
		if (!client->start(this)) {
			client->detach(this);
			client->release();
			return kIOReturnError;
		}
		*handler = client;
		proc_selfname(name, sizeof(name));
		/* one line per call: the type, the task, and whether the controller can be talked to */
		btucLog("IOBluetoothHCIController: %s[%d] newUserClient type %u: IOBluetoothHCIUserClient "
		    "(controller power %u, transport %s)\n", name, proc_selfpid(), (unsigned)type,
		    (unsigned)controllerPowerState(), vayu_bt_bridge_transport_up() ? "up" : "not up");
		return kIOReturnSuccess;
	}
	if (said++ < 8) {
		IOLog("IOBluetoothHCIController: newUserClient type %u requested (no user client)\n",
		    (unsigned)type);
	}
	(void)owningTask;
	(void)securityID;
	(void)properties;
	return kIOReturnUnsupported;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/* One property carrier under the platform, registered so that IOServiceGetMatchingService() sees it. */
static VayuBluetoothNub *
vayu_bt_dt_make(IOService * platform, const char * name, const uint8_t * mac, uint32_t transport,
    uint32_t speed)
{
	VayuBluetoothNub * nub = OSTypeAlloc(VayuBluetoothNub);

	if (nub == NULL || !nub->init()) {
		OSSafeReleaseNULL(nub);
		return NULL;
	}
	vayu_bt_set_data(nub, "local-mac-address", mac, 6);
	vayu_bt_set_data(nub, "transport-encoding", &transport, sizeof(transport));
	vayu_bt_set_data(nub, "transport-speed", &speed, sizeof(speed));
	nub->setProperty("built-in", true);

	if (!nub->attach(platform)) {
		nub->release();
		return NULL;
	}
	nub->setName(name);
	if (!nub->start(platform)) {
		nub->detach(platform);
		nub->release();
		return NULL;
	}
	nub->registerService();
	return nub;
}

extern "C" bool
vayu_bt_dt_publish(const uint8_t * mac, uint32_t transport, uint32_t speed)
{
	IOService * platform;
	bool published = false;

	if (mac == NULL) {
		return false;
	}
	if (g_vayu_bt_nub[0] != NULL) {
		/* the address and wire speed may update after step 8 (Read_BD_ADDR and vayu_bt_baud) */
		for (unsigned int i = 0; i < VAYU_BT_DT_NAMES; i++) {
			if (g_vayu_bt_nub[i] != NULL) {
				vayu_bt_set_data(g_vayu_bt_nub[i], "local-mac-address", mac, 6);
				vayu_bt_set_data(g_vayu_bt_nub[i], "transport-encoding", &transport, sizeof(transport));
				vayu_bt_set_data(g_vayu_bt_nub[i], "transport-speed", &speed, sizeof(speed));
				published = true;
			}
		}
		return published;
	}

	platform = IOService::getPlatform();
	if (platform == NULL) {
		IOLog("vayu-bt: S10 dt: there is no platform expert\n");
		return false;
	}
	for (unsigned int i = 0; i < VAYU_BT_DT_NAMES; i++) {
		g_vayu_bt_nub[i] = vayu_bt_dt_make(platform, g_vayu_bt_name[i], mac, transport, speed);
		if (g_vayu_bt_nub[i] != NULL) {
			published = true;
		} else {
			IOLog("vayu-bt: S10 dt: \"%s\" was not published\n", g_vayu_bt_name[i]);
		}
	}
	return published;
}

/*
 * macos_bt_dt=1: attach the already-published "marconi-bt" and "bluetooth" nubs under /arm-io on
 * gIODTPlane as well as platform on gIOServicePlane, so callers walking IODeviceTree:/arm-io find
 * the exact same entries carrying local-mac-address, transport-encoding and transport-speed.
 */
extern "C" void
vayu_bt_dt_attach_armio(void)
{
	IORegistryEntry * armio;

	if (g_vayu_bt_dt_armio_attached || g_vayu_bt_nub[0] == NULL) {
		return;
	}
	armio = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
	if (armio == NULL) {
		IOLog("vayu-bt: S10 dt: no /arm-io in gIODTPlane (nubs remain in gIOServicePlane)\n");
		return;
	}
	for (unsigned int i = 0; i < VAYU_BT_DT_NAMES; i++) {
		if (g_vayu_bt_nub[i] != NULL) {
			vayu_bt_set_data(g_vayu_bt_nub[i], "name", g_vayu_bt_name[i],
			    (unsigned int)strlen(g_vayu_bt_name[i]) + 1);
			vayu_bt_set_data(g_vayu_bt_nub[i], "compatible", "bluetooth,uart-h4",
			    (unsigned int)sizeof("bluetooth,uart-h4"));
			g_vayu_bt_nub[i]->setProperty("transport-type", "UART");
			g_vayu_bt_nub[i]->attachToParent(armio, gIODTPlane);
		}
	}
	g_vayu_bt_dt_armio_attached = true;
	armio->release();
}

/*
 * macos_bt_hci=1 (default 0): publish (or update) IOBluetoothHCIController under the platform
 * expert so macOS bluetoothd's HIDShim and IOBluetooth.framework match the service instead of
 * waiting indefinitely for it to appear.
 */
extern "C" bool
vayu_bt_hci_publish(const uint8_t * mac, uint32_t transport, uint32_t speed)
{
	IOService * platform;
	IOBluetoothHCIController * hci;
	char addr_str[18];

	if (mac == NULL) {
		return false;
	}
	vayu_bt_format_address(mac, addr_str);
	if (g_vayu_bt_hci != NULL) {
		vayu_bt_set_data(g_vayu_bt_hci, "local-mac-address", mac, 6);
		g_vayu_bt_hci->setProperty("Address", addr_str);
		vayu_bt_set_data(g_vayu_bt_hci, "transport-encoding", &transport, sizeof(transport));
		vayu_bt_set_data(g_vayu_bt_hci, "transport-speed", &speed, sizeof(speed));
		g_vayu_bt_hci->publishPowerState();
		return true;
	}
	platform = IOService::getPlatform();
	if (platform == NULL) {
		IOLog("vayu-bt: macos_bt_hci: there is no platform expert\n");
		return false;
	}
	hci = OSTypeAlloc(IOBluetoothHCIController);
	if (hci == NULL || !hci->init()) {
		OSSafeReleaseNULL(hci);
		return false;
	}
	vayu_bt_set_data(hci, "local-mac-address", mac, 6);
	hci->setProperty("Address", addr_str);
	hci->setProperty("Transport", "UART");
	hci->setProperty("BluetoothTransport", "UART");
	hci->setProperty("BluetoothControllerTransport", "UART");
	vayu_bt_set_data(hci, "transport-encoding", &transport, sizeof(transport));
	vayu_bt_set_data(hci, "transport-speed", &speed, sizeof(speed));
	vayu_bt_set_u32(hci, "VendorID", VAYU_BT_VENDOR_QCOM);
	vayu_bt_set_u32(hci, "ProductID", VAYU_BT_PRODUCT_WCN3998);
	/* the four power keys follow the driver's own state, not a constant (bsd/dev/vayu_bt.c) */
	hci->publishPowerState();
	hci->setProperty("IOBuiltin", true);
	hci->setProperty("built-in", true);
	/*
	 * The class IOServiceOpen makes when the switch is on (macos_bt_hci=2 / macos_bt_iokit=1);
	 * with it off this service carries exactly the properties it always did.
	 */
	if (vayu_bt_bridge_user_client()) {
		hci->setProperty(kIOUserClientClassKey, "IOBluetoothHCIUserClient");
	}

	if (!hci->attach(platform)) {
		hci->release();
		return false;
	}
	hci->setName("IOBluetoothHCIController");
	if (!hci->start(platform)) {
		hci->detach(platform);
		hci->release();
		return false;
	}
	hci->registerService();
	g_vayu_bt_hci = hci;
	return true;
}
