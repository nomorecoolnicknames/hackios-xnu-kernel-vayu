/*
 * Minimal device-tree platform expert for Redmi Note 10 Pro (sweet).
 * Uses XNU's normal platform, power-domain and nub initialization. Hardware
 * interrupt and power-management services are supplied by separate drivers.
 *
 * VAYU: vayu_sleep_safe=1 (0, the default: every line of this file behaves as it did) refuses a system sleep in
 * sleepKernel(), so IOPMrootDomain's request never reaches IOCPUSleepKernel() and the CPU halt it wants (SweetCPU has
 * no vayu suspend) is never asked for. See sleepKernel() below for what the refusal is worth.
 *
 * VAYU, the two services of the platform (each is in the registry only with its own boot argument, and with it absent
 * every line of this file behaves as it did):
 *  - ioreport_hub=1: IOReportHub, what libIOReport subscribes to the drivers' reports through (MiniIOReport.cpp).
 *    analyticsd crashed three times a boot without it; powerd, thermalmonitord and wifid lost their reports silently.
 *  - mini_fairplay=1: com_apple_driver_FairPlayIOKit, the user client adid's ADI library reaches for (MiniFairPlay.cpp).
 *    An instrument: its selectors are logged and answered with zeroes, not a FairPlay.
 *
 * VAYU, the system sleep (i27-f11-04): syssleep=1 (0, the default: the same refusal as before) hands the sleep to
 * vayu_syssleep_enter() (osfmk/arm64/psci_smp.c), which parks the secondary cores in PSCI CPU_OFF, keeps the boot core
 * in WFI and re-initialises the GICv3 on the way back. It is a weak symbol, so this file links and boots exactly as it
 * did when that half is not in the tree. Nothing is called and nothing is written with syssleep=0.
 */
#include <pexpert/arm64/board_config.h>

#if defined(SWEET)
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>            /* PE_parse_boot_argn() */
#if defined(VAYU)
#include "../../../bsd/sys/vayu_i27_perf_sleep_logic.h"  /* F41_06_PE_INC */
extern "C" bool vayu_arg(const char *name);
extern "C" bool vayu_i27_f43_on(void);
extern "C" bool vayu_arg_or(const char *name, bool umbrella_implied);
#endif

#if defined(VAYU)
extern "C" bool vayu_sleep_safe(void);   /* iokit/Kernel/arm/SweetCPU.cpp: vayu_sleep_safe=1, false if 0 or absent */
/*
 * i27-f11-04's half of a real system sleep, osfmk/arm64/psci_smp.c. Weak on purpose: this file is in the tree whatever
 * that one says, and a kernel built before it gets NULL here and the refusal below, exactly as before.
 */
extern "C" __attribute__((weak)) int vayu_syssleep_enter(void);
#endif

/* the two services of this file, each in the registry only with its own boot argument (read in its own file) */
extern "C" void MiniIOReportStart(void);        /* iokit/Kernel/arm/MiniIOReport.cpp: ioreport_hub=1 */
extern "C" void MiniFairPlayStart(void);        /* iokit/Kernel/arm/MiniFairPlay.cpp: mini_fairplay=1 */

/*
 * syssleep=1 (0, the default): a real system sleep, by vayu_syssleep_enter(). Looked at once.
 */
#if defined(VAYU)
static int
vayu_syssleep_wanted(void)
{
	static int wanted = -1;

	if (wanted < 0) {
		uint32_t asked = 0;

		wanted = PE_parse_boot_argn("syssleep", &asked, sizeof(asked)) && asked != 0;
	}
	return wanted;
}
#endif

class SweetPlatformExpert : public IODTPlatformExpert {
	OSDeclareDefaultStructors(SweetPlatformExpert);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void sleepKernel(void) APPLE_KEXT_OVERRIDE;
	void processTopLevel(IORegistryEntry *root) APPLE_KEXT_OVERRIDE;
	const char *deleteList(void) APPLE_KEXT_OVERRIDE;
	const char *excludeList(void) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(SweetPlatformExpert, IODTPlatformExpert);

bool
SweetPlatformExpert::start(IOService *provider)
{
#if defined(A5XELTE)
	IOLog("A5XELTE: starting device-tree platform expert\n");
#else
	IOLog("SWEET: starting device-tree platform expert\n");
#endif
	if (!IODTPlatformExpert::start(provider)) {
		return false;
	}
	registerService();
	/*
	 * The platform's services, after the registry can take them and before user space is up: each asks its own boot
	 * argument first (ioreport_hub=1, mini_fairplay=1) and returns without a trace when it is absent, so a boot
	 * without either is exactly the one this file made before.
	 */
	MiniIOReportStart();
	MiniFairPlayStart();
#if defined(A5XELTE)
	IOLog("A5XELTE: platform expert registered\n");
#else
	IOLog("SWEET: platform expert registered\n");
#endif
	return true;
}

/*
 * vayu_sleep_safe=1 (0, the default: IOCPUSleepKernel() runs as it did): refuse the sleep here, before
 * IOCPUSleepKernel() (iokit/Kernel/IOCPU.cpp:257) asks every running CPU to haltCPU() and then to quiesce.
 * SweetCPU has neither a vayu suspend nor a resume, so a sleep that gets that far panics on the boot CPU, and the
 * panic's way back to the loader (osfmk/arm64/psci_smp.c vayu_smp_stop_others()) answers for the CPUs that are still
 * running: one of them not confirmed off and the loader does not get the machine back (loader_return.c
 * loader_fail_closed(): a black phone, no reset). Refused, every CPU keeps running and the request leaves a line in
 * the log instead. Nothing is written on this path: no PSCI, no PMIC, no GIC, no display, no flash.
 */
void
SweetPlatformExpert::sleepKernel(void)
{
#if defined(VAYU)
	/*
	 * syssleep=1 (0, the default): i27-f11-04's sleep, osfmk/arm64/psci_smp.c. It refuses the request itself when the
	 * argument is not there, and it is not in the tree at all in a build of the older half -- the weak reference is
	 * NULL then and this line is the only thing that runs.
	 */
	if (vayu_syssleep_wanted() && vayu_syssleep_enter != NULL) {
		(void) vayu_syssleep_enter();
		return;
	}
	if (vayu_sleep_safe()) {
		static uint32_t refused;
		uint32_t n = __atomic_add_fetch(&refused, 1, __ATOMIC_RELAXED);

		/* an idle sleep is asked for again and again: the first few and then every 64th, not every one */
		if (n <= 4 || (n & 63) == 0) {
			IOLog("VAYU SLEEP: sleep #%u refused (vayu_sleep_safe=1): no IOCPUSleepKernel, every CPU keeps running\n",
			    n);
		}
		/* F41_06_PE_SLEEP_BACKOFF: pace repeated demand-sleep loops so WDT/USB are never starved */
		uint32_t backoff = vayu_sleep_kernel_refuse_backoff_ms(vayu_arg_or("vayu_sleep_f41", vayu_i27_f43_on()), n);
		if (backoff > 0) {
			IOSleep(backoff);
		}
		return;
	}
#endif /* VAYU */
	IOPlatformExpert::sleepKernel();
}

const char *
SweetPlatformExpert::deleteList(void)
{
	return "()";
}

const char *
SweetPlatformExpert::excludeList(void)
{
	return "('chosen', 'defaults', 'cpus', 'options')";
}

void
SweetPlatformExpert::processTopLevel(IORegistryEntry *root)
{
	/*
	 * The stock implementation requires an Apple NVRAM /options node.
	 * SWEET has no NVRAM controller; publish real CPU/device nodes without
	 * inventing one. createNubs adds the topology's logical CPU/cluster IDs.
	 */
	IORegistryEntry *cpus = root->childFromPath("cpus", gIODTPlane);
	if (cpus != NULL) {
		createNubs(this, IODTFindMatchingEntries(cpus, kIODTExclusive, NULL));
		cpus->release();
	}
	createNubs(this, IODTFindMatchingEntries(root, kIODTExclusive, excludeList()));

	/*
	 * No AppleARMIO driver publishes the /arm-io children: do it here so
	 * built-in drivers (the display, AppleCLCD) can match them. The GIC is
	 * driven by the platform code and gets no nub. The nubs hang off this
	 * platform expert: IOPlatformDevice::compareName asks its provider.
	 */
	IORegistryEntry *armio = root->childFromPath("arm-io", gIODTPlane);
	if (armio != NULL) {
		createNubs(this, IODTFindMatchingEntries(armio, kIODTExclusive, "('gic')"));
		armio->release();
	}
}

/*
 * hw.target / hw.product come from IODTPlatformExpert: the first root
 * "compatible" string and "model" (D22AP / iPhone10,3 in the ADT), which
 * is what the iPhone userland (MobileGestalt) expects.
 */
#endif /* SWEET */
