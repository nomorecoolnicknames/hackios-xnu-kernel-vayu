/*
 * GenericARMPE: a minimal platform expert for non-Apple ARMv8 boards.
 *
 * On Apple hardware the platform expert comes from a closed kext
 * (AppleARMPlatform). Without one, IOKit falls through to IOPanicPlatform
 * ("Unable to find driver for this platform"). This class is the least that
 * lets IOKit start on a board described by a loader-built device tree:
 * it publishes the device-tree nodes as nubs and names the machine.
 */
extern "C" {
#include <pexpert/pexpert.h>
#include <pexpert/arm64/board_config.h>
#include <kern/cpu_number.h>
}
#include <machine/machine_routines.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOCPU.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/pwr_mgt/IOPMPrivate.h>

#include "MiniDrivers.h"

extern "C" {
kern_return_t processor_start(processor_t processor);
kern_return_t processor_exit(processor_t processor);
extern uint32_t processor_avail_count;

/* osfmk/arm64/psci_smp.c and gic_v3_irq.c */
void psci_smp_init(void);
kern_return_t psci_smp_start_cpu(int cpu);
void psci_smp_cpu_running(void);
void psci_smp_cpu_off(void) __dead2;
void gic_v3_irq_signal(uint32_t phys_id);

/*
 * The system's sleep (boot argument syssleep=1, off by default; osfmk/arm64/psci_smp.c):
 *   - a processor other than the boot one switches itself off for it with the devices' lines left alone
 *     (psci_smp_cpu_sleep(), where a shutdown for good would call psci_smp_cpu_off()): IOCPUSleepKernel() starts it
 *     again on waking, as this driver starts one at boot;
 *   - the boot processor is the last one, and it is the one that sleeps: vayu_syssleep_enter() waits in WFI for the
 *     power button or a wake asked for, and comes back here, so that IOCPUSleepKernel() goes on with its wake.
 */
void psci_smp_cpu_sleep(void) __dead2;
int vayu_syssleep_enter(void);
bool vayu_syssleep_enabled(void);
extern uint64_t psci_sleep_wake_at;             /* a wake asked for, in mach_absolute_time(); 0: none */
}

/*
 * GenericARMCPU: registers a device-tree CPU node with the kernel. The closed
 * AppleARMCPU driver does this on Apple hardware; without it the kernel waits
 * forever for the CPU count (ml_wait_max_cpus) and never calls
 * cpu_machine_init() on the boot processor.
 *
 * The other processors are started through the firmware (PSCI CPU_ON, see
 * osfmk/arm64/psci_smp.c) and signalled with interrupts of the GIC
 * (osfmk/arm64/gic_v3_irq.c). How many there are is the device tree's and the
 * boot-arg cpus=N's to say (ml_parse_cpu_topology()); with one, nothing of
 * that is used.
 */
class GenericARMCPU : public IOCPU
{
	OSDeclareDefaultStructors(GenericARMCPU);

	uint32_t physID;        /* the device tree's "reg": the low affinity fields of the core's MPIDR */

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual void initCPU(bool boot) APPLE_KEXT_OVERRIDE;
	virtual void quiesceCPU(void) APPLE_KEXT_OVERRIDE;
	virtual kern_return_t startCPU(vm_offset_t start_paddr, vm_offset_t arg_paddr) APPLE_KEXT_OVERRIDE;
	virtual void haltCPU(void) APPLE_KEXT_OVERRIDE;
	virtual void signalCPU(IOCPU * target) APPLE_KEXT_OVERRIDE;
	virtual const OSSymbol * getCPUName(void) APPLE_KEXT_OVERRIDE;

	static int cpuNumberOfNub(IOService * nub);
	void run(void);
};

OSDefineMetaClassAndStructors(GenericARMCPU, IOCPU);

/* The kernel's number for the processor of a /cpus node, -1 if it is not to be used (boot-arg cpus=N). */
int
GenericARMCPU::cpuNumberOfNub(IOService * nub)
{
	OSData * reg = OSDynamicCast(OSData, nub->getProperty("reg"));

	if (nub->getProperty("state") == NULL || reg == NULL || reg->getLength() < sizeof(uint32_t)) {
		return -1;
	}
	return ml_get_cpu_number(*(const uint32_t *)reg->getBytesNoCopy());
}

/* Registers the processor; run() starts it. */
bool
GenericARMCPU::start(IOService * provider)
{
	ml_processor_info_t info;
	perfmon_interrupt_handler_func pmi_handler = NULL;
	int cpu = cpuNumberOfNub(provider);

	if (cpu < 0 || !IOCPU::start(provider)) {
		return false;
	}
	const ml_topology_cpu_t * topology = &ml_get_topology_info()->cpus[cpu];

	physID = topology->phys_id;
	setCPUNumber((UInt32)cpu);

	bzero(&info, sizeof(info));
	info.cpu_id = (cpu_id_t)this;
	info.log_id = getCPUNumber();
	info.phys_id = physID;
	info.cluster_id = topology->cluster_id;
	info.cluster_type = topology->cluster_type;
	if (ml_processor_register(&info, &machProcessor, &ipi_handler, &pmi_handler) != KERN_SUCCESS) {
		IOLog("GenericARMCPU: ml_processor_register failed\n");
		return false;
	}

	setCPUState(kIOCPUStateUninitalized);
	registerService();
	IOLog("GenericARMCPU: cpu %u (phys id 0x%x) registered\n", (unsigned)getCPUNumber(), physID);
	return true;
}

/*
 * The boot processor: runs cpu_machine_init() -> initCPU(true) on it, right here.
 * Any other: cpu_start() -> startCPU(), and the new core comes to initCPU() by itself.
 */
void
GenericARMCPU::run(void)
{
	processor_start(machProcessor);
}

/* On the processor itself, with its interrupts off, when it joins (or rejoins) the scheduler. */
void
GenericARMCPU::initCPU(bool boot)
{
	/* The interrupt controller and timer were set up in arm_init / arm_init_cpu (pe_init_fiq). */
	setCPUState(kIOCPUStateRunning);
	if (ml_get_cpu_count() > 1) {
		psci_smp_cpu_running();
		/*
		 * A processor takes no signals until it has handled an interrupt for one
		 * (cpu_signal_handler() lifts SIGPdisabled), and until then it does not go to
		 * sleep when idle either: send it its first.
		 */
		gic_v3_irq_signal(physID);
	}
}

/*
 * On the processor itself, at the end of processor_exit(): it is to stop for good -- or, with syssleep=1, for the
 * system's sleep. A processor other than the boot one switches itself off either way (PSCI CPU_OFF); what differs is
 * what it leaves behind: for good it takes the devices' lines with it, for the sleep it leaves them, and the boot
 * processor takes them when it wakes the system. The boot processor never switches itself off: it sleeps here --
 * from processor_exit() as any other, and from haltCPU(), which is how IOCPUSleepKernel() reaches it -- and comes back
 * to IOCPUSleepKernel(), which starts the others again.
 */
void
GenericARMCPU::quiesceCPU(void)
{
	if (getCPUNumber() != (UInt32)master_cpu) {
		setCPUState(kIOCPUStateStopped);
		if (vayu_syssleep_enabled()) {
			psci_smp_cpu_sleep();
		} else {
			psci_smp_cpu_off();
		}
	}
	if (vayu_syssleep_enabled()) {
		/* the last processor: the system sleeps here, and this returns when it is awake again */
		(void)vayu_syssleep_enter();
	}
}

kern_return_t
GenericARMCPU::startCPU(vm_offset_t start_paddr, vm_offset_t arg_paddr)
{
	return psci_smp_start_cpu((int)getCPUNumber());
}

/*
 * IOCPUSleepKernel() halts every processor but the boot one with this, and then the boot processor -- the order in
 * iokit/Kernel/IOCPU.cpp, and the comment there says the boot processor is the last to go. For the others it is
 * processor_exit(), which ends in quiesceCPU() on that processor; for the boot processor this used to return at once,
 * which left the boot processor awake and its own half of the shutdown undone: IOCPUSleepKernel() then went straight on
 * to "wake" the processors it had just switched off. The system never slept -- every fifteen seconds it took every
 * other processor down and started it again, and a device's lines came and went unsaved each time. With syssleep=1 the
 * boot processor makes its own sleep here instead (vayu_syssleep_enter(), through quiesceCPU()) and comes back awake;
 * with syssleep=0 nothing of this is reached and the call is the base tree's.
 */
void
GenericARMCPU::haltCPU(void)
{
	if (getCPUNumber() != (UInt32)master_cpu) {
		processor_exit(machProcessor);
		return;
	}
	/*
	 * ml_is_quiescing() is IOCPUSleepKernel()'s own mark, set just before it halts the processors: the sleep is
	 * taken here only for it, so that any other halt of the boot processor (a panic, a debugger) is the base tree's.
	 */
	if (vayu_syssleep_enabled() && ml_is_quiescing()) {
		quiesceCPU();
	}
}

void
GenericARMCPU::signalCPU(IOCPU * target)
{
	gic_v3_irq_signal(((GenericARMCPU *)target)->physID);
}

const OSSymbol *
GenericARMCPU::getCPUName(void)
{
	char name[32];
	snprintf(name, sizeof(name), "Primary%u", (unsigned)getCPUNumber());
	return OSSymbol::withCString(name);
}

static void registerWakeSettings(void);
static void scheduledWake(void);

class GenericARMPE : public IODTPlatformExpert
{
	OSDeclareDefaultStructors(GenericARMPE);

public:
	virtual IOService * probe(IOService * provider, SInt32 * score) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual const char * deleteList(void) APPLE_KEXT_OVERRIDE;
	virtual const char * excludeList(void) APPLE_KEXT_OVERRIDE;
	virtual bool getMachineName(char * name, int maxLength) APPLE_KEXT_OVERRIDE;
	virtual long getGMTTimeOfDay(void) APPLE_KEXT_OVERRIDE;
	virtual void setGMTTimeOfDay(long secs) APPLE_KEXT_OVERRIDE;
	virtual void sleepKernel(void) APPLE_KEXT_OVERRIDE;
};

#define super IODTPlatformExpert

OSDefineMetaClassAndStructors(GenericARMPE, IODTPlatformExpert);

IOService *
GenericARMPE::probe(IOService * provider, SInt32 * score)
{
	/*
	 * IODTPlatformExpert::probe() wants an IONameMatch against the root
	 * node; this expert is the only one built in, so it takes any board.
	 */
	if (!IOPlatformExpert::probe(provider, score)) {
		return NULL;
	}
	return this;
}

bool
GenericARMPE::start(IOService * provider)
{
	if (!super::start(provider)) {
		return false;
	}
	IOLog("GenericARMPE: platform \"%s\"\n", provider->getName());

	/*
	 * super::start() published the /cpus children as nubs. Attach a CPU driver to each
	 * one the kernel has a number for, register them all -- that settles the CPU count --
	 * and then start them, the boot processor (number master_cpu) first.
	 */
	static GenericARMCPU * cpus[MAX_CPUS];        /* (static: the slower cores may be started later, see below) */
	unsigned int count = 0;
	OSIterator * iter = getChildIterator(gIOServicePlane);
	if (iter != NULL) {
		OSObject * obj;
		while ((obj = iter->getNextObject()) != NULL) {
			IOService * nub = OSDynamicCast(IOService, obj);
			int number = nub ? GenericARMCPU::cpuNumberOfNub(nub) : -1;

			if (number < 0 || number >= MAX_CPUS || cpus[number] != NULL) {
				continue;
			}
			GenericARMCPU * cpu = new GenericARMCPU;
			if (cpu != NULL && cpu->init() && cpu->attach(nub)) {
				if (cpu->start(nub)) {
					cpus[number] = cpu;     /* kept: the kernel has its address as the cpu's id */
					count++;
					continue;
				}
				cpu->detach(nub);
			}
			if (cpu != NULL) {
				cpu->release();
			}
		}
		iter->release();
	}
	if (cpus[master_cpu] != NULL) {
		/* Unblocks everything that waits for the CPU count to be known. */
		ml_set_max_cpus(count);
		if (count > 1) {
			psci_smp_init();
		}
		/*
		 * The slower cores (an L2 access penalty, the loader's "small-core") are started 28 seconds
		 * later (boot-arg small_cores_after=S; 0: at once). With all seven from the start the lock
		 * screen came 1.5 s later than with the four big ones alone (26.5-27.0 s after the kernel
		 * began instead of 25.3-25.5: start-up's other work shares memory and cache with
		 * SpringBoard's), while that work as a whole was done earlier (34 s instead of 38). With
		 * the slower cores joining once the lock screen is there: 25.3 s and 36 s.
		 */
		uint32_t later = 28;
		static thread_call_t later_call;

		PE_parse_boot_argn("small_cores_after", &later, sizeof(later));
		cpus[master_cpu]->run();
		for (unsigned int number = 0; number < MAX_CPUS; number++) {
			if (cpus[number] != NULL && number != (unsigned int)master_cpu) {
				if (later != 0 && ml_get_topology_info()->cpus[number].l2_access_penalty != 0) {
					continue;
				}
				cpus[number]->run();
			}
		}
		if (later != 0) {
			uint64_t deadline;

			later_call = thread_call_allocate([](thread_call_param_t, thread_call_param_t) {
				for (unsigned int number = 0; number < MAX_CPUS; number++) {
					if (cpus[number] != NULL && ml_get_topology_info()->cpus[number].l2_access_penalty != 0) {
						cpus[number]->run();
					}
				}
				IOLog("GenericARMPE: the slower cores started too: %u processors running\n", processor_avail_count);
			}, NULL);
			clock_interval_to_deadline(later, NSEC_PER_SEC, &deadline);
			thread_call_enter_delayed(later_call, deadline);
		}
		if (count > 1) {
			IOLog("GenericARMPE: %u of %u processors are running\n", processor_avail_count, count);
		}
	}

	/* BSD looks the platform expert up by class (IOSecureBSDRoot). */
	registerService();

	/*
	 * The wakes asked for (boot argument syssleep=1 only): what the system is to wake for, so that the processor that
	 * sleeps knows when (sleepKernel() below, psci_sleep_wake_at).
	 */
	if (vayu_syssleep_enabled()) {
		registerWakeSettings();
	}

	/* Stand-ins for the closed graphics drivers that the iOS window server talks to. */
	MiniIOSurfaceStart(this);
	MiniIOMobileFramebufferStart(this);
	MiniAppleKeyStoreStart();
	MiniIONetworkStackStart();
	MiniAppleStockholmStart();      /* boot-arg vayu_nfc_ios=1 only */
	MiniAppleBiometricStart();      /* boot-arg vayu_fp_biometrickit=1 only */
	return true;
}

/*
 * The time of day. There is no driver for a real-time clock here; whoever started the kernel
 * says what time it was then -- the boot-arg epoch= (seconds since 1970, put there by the
 * host scripts) or, failing that, the property boot-epoch of /chosen (the loader, from the
 * firmware's clock) -- and the kernel's own timer counts from there. Without either the
 * calendar starts in 1970, as before.
 */
static long gBootEpoch;         /* the calendar time at which the system timer read zero */
static bool gBootEpochKnown;

static void
findBootEpoch(void)
{
	uint64_t epoch = 0;

	if (gBootEpochKnown) {
		return;
	}
	gBootEpochKnown = true;
	if (!PE_parse_boot_argn("epoch", &epoch, sizeof(epoch)) || epoch == 0) {
		IORegistryEntry * chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
		OSData * data = chosen ? OSDynamicCast(OSData, chosen->getProperty("boot-epoch")) : NULL;

		if (data != NULL && data->getLength() == sizeof(epoch)) {
			memcpy(&epoch, data->getBytesNoCopy(), sizeof(epoch));
		}
		OSSafeReleaseNULL(chosen);
	}
	if (epoch != 0) {
		clock_sec_t secs;
		clock_usec_t usecs;

		clock_get_system_microtime(&secs, &usecs);
		gBootEpoch = (long) epoch - (long) secs;
	}
}

long
GenericARMPE::getGMTTimeOfDay(void)
{
	clock_sec_t secs;
	clock_usec_t usecs;

	findBootEpoch();
	if (gBootEpoch == 0) {
		return 0;
	}
	clock_get_system_microtime(&secs, &usecs);
	return gBootEpoch + (long) secs;
}

void
GenericARMPE::setGMTTimeOfDay(long secs)
{
	clock_sec_t uptime;
	clock_usec_t usecs;

	clock_get_system_microtime(&uptime, &usecs);
	gBootEpoch = secs - (long) uptime;
	gBootEpochKnown = true;
}

/* Device-tree nodes to drop entirely. */
const char *
GenericARMPE::deleteList(void)
{
	return "('packages', 'psuedo-usb', 'psuedo-hid', 'multiboot', 'rtas')";
}

/* Top-level nodes that describe boot state rather than devices: no nubs for these. */
const char *
GenericARMPE::excludeList(void)
{
	return "('chosen', 'memory', 'options', 'aliases', 'defaults', 'pram', 'cpus')";
}

/* ---- the system's sleep: the wakes asked for (boot argument syssleep=1) ---------------------------- */

/*
 * What the system is to wake for, as the power management's root domain has it: a date for each kind the settings
 * name, and the debug wake so many seconds after sleeping. The earliest of them, at the time of day above, is given to
 * the sleeping processor as an interval (osfmk/arm64/psci_smp.c psci_sleep_wake_at) when the system goes to sleep:
 * sleepKernel(), just before IOCPUSleepKernel() takes the other processors down and the boot processor sleeps.
 * Nothing here is registered with syssleep=0.
 */
enum { kWakeCalendar, kWakeMaintenance, kWakeKinds };
static long gWakeUTC[kWakeKinds];       /* seconds since 1970; 0: none */
static long gWakeRelative;              /* seconds after sleeping; 0: none */

/* The time of day as the platform expert above has it, in seconds since 1970 (0: the calendar is not set). */
static long
platformSeconds(void)
{
	clock_sec_t secs;
	clock_usec_t usecs;

	findBootEpoch();
	if (gBootEpoch == 0) {
		return 0;
	}
	clock_get_system_microtime(&secs, &usecs);
	return gBootEpoch + (long) secs;
}

/* An IOPMCalendarStruct (UTC) in seconds since 1970; 0 for one without a year (a wake taken back). */
static long
calendarSeconds(const IOPMCalendarStruct * c)
{
	long y = (long) c->year, m = c->month, d = c->day;

	if (c->year == 0 || m < 1 || m > 12 || d < 1 || d > 31) {
		return 0;
	}
	/* days from 1970-01-01 to that date (the proleptic Gregorian calendar, Howard Hinnant's days_from_civil) */
	y -= m <= 2;
	long era = (y >= 0 ? y : y - 399) / 400;
	long yoe = y - era * 400;
	long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	long days = era * 146097 + doe - 719468;

	return days * 86400 + c->hour * 3600 + c->minute * 60 + c->second;
}

static IOReturn
wakeSetting(OSObject * target, const OSSymbol * type, OSObject * value, uintptr_t refcon)
{
	OSData * data = OSDynamicCast(OSData, value);
	OSNumber * number = OSDynamicCast(OSNumber, value);
	long secs = 0;

	if (data != NULL && data->getLength() == sizeof(IOPMCalendarStruct)) {
		secs = calendarSeconds((const IOPMCalendarStruct *) data->getBytesNoCopy());
	}
	if (refcon < kWakeKinds) {
		gWakeUTC[refcon] = secs;
	} else if (number != NULL) {
		gWakeRelative = (long) number->unsigned32BitValue();
	}
	IOLog("GenericARMPE: a wake asked for: %s, %ld s from now\n", type->getCStringNoCopy(),
	    refcon < kWakeKinds ? (secs != 0 ? secs - platformSeconds() : 0) : gWakeRelative);
	return kIOReturnSuccess;
}

static void
registerWakeSettings(void)
{
	static const char * const names[kWakeKinds + 1] = {
		kIOPMSettingAutoWakeCalendarKey, kIOPMSettingMaintenanceWakeCalendarKey, kIOPMSettingDebugWakeRelativeKey,
	};
	IOPMrootDomain * root = IOService::getPMRootDomain();

	if (root == NULL) {
		IOLog("GenericARMPE: no power management root: wakes asked for are not kept\n");
		return;
	}
	for (uintptr_t i = 0; i <= kWakeKinds; i++) {
		const OSSymbol * one[2] = { OSSymbol::withCString(names[i]), NULL };
		OSObject * handle = NULL;

		if (root->registerPMSettingController(one, wakeSetting, NULL, i, &handle) != kIOReturnSuccess) {
			IOLog("GenericARMPE: %s cannot be taken\n", names[i]);
		}
		/* (the handle is kept for the system's life: nothing here gives the settings back) */
		one[0]->release();
	}
}

/* At the system's sleep, on the boot processor alone: the earliest wake asked for, as mach_absolute_time(). */
static void
scheduledWake(void)
{
	long now = platformSeconds(), earliest = 0;
	uint64_t interval;

	for (int i = 0; i < kWakeKinds; i++) {
		if (gWakeUTC[i] != 0 && (earliest == 0 || gWakeUTC[i] < earliest)) {
			earliest = gWakeUTC[i];
		}
	}
	if (gWakeRelative != 0 && (earliest == 0 || now + gWakeRelative < earliest)) {
		earliest = now + gWakeRelative;
	}
	if (earliest == 0 || now == 0) {
		psci_sleep_wake_at = 0;
		return;
	}
	nanoseconds_to_absolutetime((uint64_t) (earliest > now ? earliest - now : 0) * NSEC_PER_SEC, &interval);
	psci_sleep_wake_at = mach_absolute_time() + interval;
}

/*
 * The system sleeps (boot argument syssleep=1): the wakes asked for are worked out here, and then the platform's own
 * sleep runs -- IOCPUSleepKernel(), which takes every other processor down (GenericARMCPU::quiesceCPU() ->
 * psci_smp_cpu_sleep()) and lets the boot processor sleep in vayu_syssleep_enter(), then starts them again. With
 * syssleep=0 nothing of this is read: the call is the platform expert's own, as before.
 */
void
GenericARMPE::sleepKernel(void)
{
	if (vayu_syssleep_enabled()) {
		scheduledWake();
	}
	IOPlatformExpert::sleepKernel();
}

/*
 * hw.machine. On Apple's devices it is the product type ("iPhone10,3"), from the device tree's
 * "model", and iOS decides from it what kind of device it is on: with anything it does not know
 * MobileGestalt settles for an iPod touch.
 */
bool
GenericARMPE::getMachineName(char * name, int maxLength)
{
	uint32_t real = 1;

	/*
	 * hw.machine is the model the loader put into the device tree, "iPhone10,3". It has to
	 * begin with "iPhone": CoreFoundation picks the device-specific variants of resources
	 * (Something~iphone.plist, Key~iphone in an Info.plist) by this string, and for a name it
	 * does not know it picks none at all -- Control Center, for one, then lays its modules out
	 * without their sizes. (boot-arg machine_name=0: the plain "arm64" this used to be.)
	 */
	PE_parse_boot_argn("machine_name", &real, sizeof(real));
	if (!real || !IODTPlatformExpert::getMachineName(name, maxLength) || name[0] == 0) {
		strlcpy(name, "arm64", maxLength);
	}
	return true;
}
