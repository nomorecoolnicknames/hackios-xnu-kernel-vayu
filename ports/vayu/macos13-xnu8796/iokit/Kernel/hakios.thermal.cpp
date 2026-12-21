/*
 * HakiosThermal: the SoC's temperature and the level the phone is held at, as macOS's power
 * management reads them. Only with boot-arg macos_thermal=1 (default 0): with it off nothing calls
 * HakiosThermalReport() and no property is set.
 *
 * bsd/dev/vayu_cpufreq.c's thermal thread reads the SM8150's two TSENS controllers (0x0c263000 and
 * 0x0c265000, a status word per sensor at 0xa0 + 4n: tenths of a degree in [11:0], valid in bit 21;
 * mainline tsens-v2.c) every 100 ms, together with the PM8150/PM8150B/PM8150L die alarms, and
 * decides a level from the hottest of them: 0 nothing held back, 1 about three quarters of the rows,
 * 2 the slowest. Each tick it hands the reading in tenths of a degree, that level and whether any
 * sensor answered to HakiosThermalReport() below.
 *
 * What macOS's side of that is: IOPMrootDomain's power status dictionary and its thermal warning,
 * which powerd polls and acts on -- kIOPMThermalLevelWarningKey with kIOPMThermalLevelNormal,
 * kIOPMThermalLevelWarning and kIOPMThermalLevelTrap (iokit/IOKit/pwr_mgt/IOPM.h:753-776), published
 * through IOPMrootDomain::systemPowerEventOccurred() (iokit/IOKit/pwr_mgt/RootDomain.h:169-182),
 * the same call Apple's own thermal drivers make; the root domain turns the warning into its
 * thermal state at iokit/Kernel/IOPMrootDomain.cpp:8138-8157 and tells every client
 * (kIOPMMessageSystemPowerEventOccurred). The reading itself is published beside it as
 * "HakiosThermalTemperature" (tenths of a degree) and the level as "HakiosThermalLevel", so that
 * ioreg and the check tool show the number the level came from.
 *
 * No sensor answering publishes nothing: the old warning is left in force rather than telling macOS
 * the phone is cool because a sensor stopped answering -- the same rule the throttle itself keeps.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>

extern "C" void HakiosThermalReport(int hottest_tenths, unsigned level, bool valid);

/*
 * The level as the value macOS's thermal warning takes: nothing held back is Normal, one step down is
 * Warning (the state powerd acts on), the slowest rows are Trap. Both of the last two are what
 * IOPMrootDomain::setThermalState() treats as "the system is hot" (IOPMrootDomain.cpp:8149-8152).
 */
static unsigned
hakios_thermal_warning(unsigned level)
{
	if (level >= 2) {
		return kIOPMThermalLevelTrap;
	}
	return level >= 1 ? kIOPMThermalLevelWarning : kIOPMThermalLevelNormal;
}

void
HakiosThermalReport(int hottest_tenths, unsigned level, bool valid)
{
	static unsigned last_level = ~0u;
	static int last_tenths = 0;
	IOPMrootDomain *root;
	const OSSymbol *key; /* F44_04_THERMAL_CONST_TYPO */

	if (!valid) {
		return;
	}
	if (level == last_level && hottest_tenths == last_tenths) {
		return;
	}
	root = IOService::getPMRootDomain();
	if (root == NULL) {
		return;
	}
	last_level = level;
	last_tenths = hottest_tenths;
	key = OSSymbol::withCString(kIOPMThermalLevelWarningKey);
	if (key != NULL) {
		root->systemPowerEventOccurred(key, hakios_thermal_warning(level));
		key->release();
	}
	root->setProperty("HakiosThermalTemperature", (unsigned long long)(unsigned)hottest_tenths, 32);
	root->setProperty("HakiosThermalLevel", (unsigned long long)level, 32);
	IOLog("HakiosThermal: %d.%d C, level %u: powerd told %u\n", hottest_tenths / 10,
	    (hottest_tenths < 0 ? -hottest_tenths : hottest_tenths) % 10, level, hakios_thermal_warning(level));
}
