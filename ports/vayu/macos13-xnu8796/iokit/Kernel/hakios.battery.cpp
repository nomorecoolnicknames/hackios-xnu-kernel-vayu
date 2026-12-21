/*
 * HakiosBattery: the phone's battery as iOS looks for it, an IOPMPowerSource.
 *
 * powerd finds every service of the class IOPMPowerSource (it calls the first "InternalBattery-0"),
 * listens for its kIOPMMessageBatteryStatusHasChanged and then reads its properties: whether a
 * battery is installed, CurrentCapacity and MaxCapacity (without both it gives up on the battery),
 * whether a charger is connected and charging, voltage, current, cycles, the charger's details.
 * From them it makes the power sources list (IOPSCopyPowerSourcesInfo) and posts its notifications,
 * and everything else follows from that: the status bar's battery, the lock screen's "Charging",
 * the Batteries widget, Settings > Battery.
 *
 * What the values are comes from the audio DSP's battery manager (bsd/dev/hakios.adsp.c,
 * with adsp=1, unless battmgr=0), by way of bsd/dev/hakios.battery.c, which calls
 * HakiosBatteryReport() with every reading; the first one makes the service. Nothing here asks
 * the charger anything or tells it anything.
 *
 * As on Apple's newer batteries, CurrentCapacity is the percentage that the fuel gauge shows (and
 * MaxCapacity 100); the charges in mAh are AppleRawCurrentCapacity, AppleRawMaxCapacity (what the
 * gauge has learnt a full charge to be), NominalChargeCapacity and DesignCapacity.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>

/* The same as struct hakios_battery_state in bsd/sys/hakios.input.h, which is not seen from here. */
struct hakios_battery_state {
	uint32_t size;
	int32_t percent_hundredths;
	int32_t voltage_uv;
	int32_t current_ua;             /* more than 0 while the battery takes charge */
	int32_t temperature_hundredths;
	int32_t present, external, status;
	int32_t charge_uah, full_uah, design_uah, cycles;
	int32_t usb_type;
	int32_t usb_voltage_uv, usb_current_ua;
};

extern "C" void HakiosBatteryReport(const void * state, unsigned size);

class HakiosBattery : public IOPMPowerSource
{
	OSDeclareDefaultStructors(HakiosBattery);

public:
	void report(const struct hakios_battery_state * b);

private:
	void number(const char * key, long long value);
	void flag(const char * key, bool value);
	void string(const char * key, const char * value);
	void object(const char * key, OSObject * value);
	void publishHealth(const struct hakios_battery_state * b, int percent);
};

OSDefineMetaClassAndStructors(HakiosBattery, IOPMPowerSource);

static HakiosBattery * battery;
static bool batteryHealthChecked;
static bool batteryHealthEnabled;
static bool batteryHealthLogged;

static bool
battery_health_enabled(void)
{
	if (!batteryHealthChecked) {
		uint32_t v = 0;

		batteryHealthEnabled = PE_parse_boot_argn("vayu_battery_health", &v, sizeof(v)) && v != 0;
		batteryHealthChecked = true;
	}
	return batteryHealthEnabled;
}

void
HakiosBattery::number(const char * key, long long value)
{
	const OSSymbol * symbol = OSSymbol::withCString(key);
	OSNumber * n = OSNumber::withNumber((unsigned long long) value, 32);

	if (symbol != NULL && n != NULL) {
		setPSProperty(symbol, n);
	}
	OSSafeReleaseNULL(n);
	OSSafeReleaseNULL(symbol);
}

void
HakiosBattery::flag(const char * key, bool value)
{
	const OSSymbol * symbol = OSSymbol::withCString(key);

	if (symbol != NULL) {
		setPSProperty(symbol, value ? kOSBooleanTrue : kOSBooleanFalse);
	}
	OSSafeReleaseNULL(symbol);
}

void
HakiosBattery::string(const char * key, const char * value)
{
	const OSSymbol * symbol = OSSymbol::withCString(key);
	OSString * s = OSString::withCString(value);

	if (symbol != NULL && s != NULL) {
		setPSProperty(symbol, s);
	}
	OSSafeReleaseNULL(s);
	OSSafeReleaseNULL(symbol);
}

void
HakiosBattery::object(const char * key, OSObject * value)
{
	const OSSymbol * symbol = OSSymbol::withCString(key);

	if (symbol != NULL && value != NULL) {
		setPSProperty(symbol, value);
	}
	OSSafeReleaseNULL(symbol);
}

static const char *
adapter_description(int usb_type)
{
	switch (usb_type) {
	case 1: return "usb host";
	case 2: return "usb charger";
	case 3: return "usb cdp";
	case 5: return "usb type-c";
	case 6: case 7: case 8: return "usb pd";
	default: return "usb charger";
	}
}

static void
dict_set_u32(OSDictionary * dict, const char * key, unsigned long long value)
{
	OSNumber * n = OSNumber::withNumber(value, 32);

	if (dict != NULL && n != NULL) {
		dict->setObject(key, n);
	}
	OSSafeReleaseNULL(n);
}

void
HakiosBattery::publishHealth(const struct hakios_battery_state * b, int percent)
{
	unsigned design_mah = b->design_uah > 0 ? (unsigned)(b->design_uah / 1000) : 5160u;
	unsigned full_mah = b->full_uah > 0 ? (unsigned)(b->full_uah / 1000) : design_mah;
	unsigned cur_mah = b->charge_uah > 0 ? (unsigned)(b->charge_uah / 1000) : (full_mah * (unsigned)percent) / 100u;
	unsigned cycles = b->cycles > 0 ? (unsigned)b->cycles : 0u;
	unsigned voltage_mv = b->voltage_uv > 0 ? (unsigned)(b->voltage_uv / 1000) : 3800u;
	const OSSymbol * sym;
	OSArray * arr;
	OSNumber * n;
	OSDictionary * data;

	number("DesignCapacity", design_mah);
	number("NominalChargeCapacity", full_mah);
	number("AppleRawMaxCapacity", full_mah);
	number("AppleRawCurrentCapacity", cur_mah);
	setCycleCount(cycles);
	/* F44_04_BATT_HEALTH_DATA_AND_TIME: time remaining, AvgTimeToFull/Empty, health condition */
	const char * health_cond = ((unsigned long long)full_mah * 100ULL < (unsigned long long)design_mah * 80ULL)
	    ? "Check Battery" : "Normal";
	{
		bool fully_charged = b->external && (b->status == 4 || percent >= 100);
		bool charging = b->external && (b->status == 1);
		long long full_u = b->full_uah > 0 ? (long long)b->full_uah : (long long)full_mah * 1000LL;
		long long cur_u = b->charge_uah > 0 ? (long long)b->charge_uah : (full_u * (long long)percent) / 100LL;
		int time_rem = -1;
		unsigned avg_full = 65535u, avg_empty = 65535u;

		if (cur_u < 0) {
			cur_u = 0;
		} else if (cur_u > full_u) {
			cur_u = full_u;
		}
		if (fully_charged) {
			time_rem = 0;
			avg_full = 0u;
		} else if (charging && b->current_ua >= 10000) {
			long long rem_u = full_u - cur_u;
			long long cur64 = (long long)b->current_ua;
			long long mins = (rem_u > 0) ? ((rem_u * 60LL + cur64 / 2LL) / cur64) : 0LL;
			if (rem_u > 0 && mins < 1LL) {
				mins = 1LL;
			}
			if (mins > 14400LL) {
				mins = 14400LL;
			}
			time_rem = (int)mins;
			avg_full = (unsigned)mins;
		} else if (!b->external && b->current_ua <= -10000) {
			long long drain_u = -(long long)b->current_ua;
			long long mins = (cur_u > 0) ? ((cur_u * 60LL + drain_u / 2LL) / drain_u) : 0LL;
			if (cur_u > 0 && mins < 1LL) {
				mins = 1LL;
			}
			if (mins > 14400LL) {
				mins = 14400LL;
			}
			time_rem = (int)mins;
			avg_empty = (unsigned)mins;
		}
		setTimeRemaining(time_rem);
		number("AvgTimeToFull", avg_full);
		number("AvgTimeToEmpty", avg_empty);
		number("InstantTimeToEmpty", avg_empty);
	}
	number("DesignCycleCount9C", 1000);
	number("PermanentFailureStatus", 0);
	number("MaxErr", 1);
	number("BatteryInvalidWakeSeconds", 30);
	string(kIOPMPSBatteryHealthKey, "Good");
	string(kIOPMPSHealthConfidenceKey, "Good");
	string("BatteryHealthCondition", health_cond);
	string("DeviceName", "BM53");

	if ((sym = OSSymbol::withCString("HakiOS")) != NULL) {
		setManufacturer(const_cast<OSSymbol *>(sym));
		sym->release();
	}
	if ((sym = OSSymbol::withCString("BM53")) != NULL) {
		setModel(const_cast<OSSymbol *>(sym));
		sym->release();
	}
	if ((sym = OSSymbol::withCString("VAYU-BM53-0001")) != NULL) {
		setSerial(const_cast<OSSymbol *>(sym));
		sym->release();
	}

	arr = OSArray::withCapacity(1);
	n = OSNumber::withNumber((unsigned long long)voltage_mv, 32);
	if (arr != NULL && n != NULL) {
		arr->setObject(n);
		object("CellVoltage", arr);
	}
	OSSafeReleaseNULL(n);
	OSSafeReleaseNULL(arr);

	data = OSDictionary::withCapacity(16);
	if (data != NULL) {
		OSString * serial = OSString::withCString("VAYU-BM53-0001");
		OSString * bh_cond = OSString::withCString(health_cond);
		OSDictionary * lifetime = OSDictionary::withCapacity(5);
		OSArray * qmax = OSArray::withCapacity(1);
		OSArray * wra = OSArray::withCapacity(1);
		OSNumber * qn = OSNumber::withNumber((unsigned long long)full_mah, 32);
		OSNumber * rn = OSNumber::withNumber(50ULL, 32);

		/* F44_04_BATT_DATA_DICT_EXTRA */
		dict_set_u32(data, "DesignCapacity", design_mah);
		dict_set_u32(data, "MaxCapacity", full_mah);
		dict_set_u32(data, "CycleCount", cycles);
		dict_set_u32(data, "PermanentFailureStatus", 0);
		if (bh_cond != NULL) {
			data->setObject("BatteryHealthCondition", bh_cond);
			bh_cond->release();
		}
		dict_set_u32(data, "StateOfCharge", (unsigned long long)percent);
		dict_set_u32(data, "Voltage", voltage_mv);
		dict_set_u32(data, "FccComp1", full_mah);
		dict_set_u32(data, "FccComp2", full_mah);
		dict_set_u32(data, "ResScale", 100);
		if (serial != NULL) {
			data->setObject("BatterySerialNumber", serial);
			serial->release();
		}
		if (qmax != NULL && qn != NULL) {
			qmax->setObject(qn);
			data->setObject("Qmax", qmax);
		}
		if (wra != NULL && rn != NULL) {
			wra->setObject(rn);
			data->setObject("WeightedRa", wra);
		}
		if (lifetime != NULL) {
			dict_set_u32(lifetime, "CycleCountLastQmax", cycles);
			dict_set_u32(lifetime, "MinimumTemperature", 200);
			dict_set_u32(lifetime, "MaximumTemperature", 350);
			dict_set_u32(lifetime, "TotalOperatingTime", 1);
			dict_set_u32(lifetime, "UpdateTime", 1);
			data->setObject("LifetimeData", lifetime);
			lifetime->release();
		}
		OSSafeReleaseNULL(qn);
		OSSafeReleaseNULL(rn);
		OSSafeReleaseNULL(qmax);
		OSSafeReleaseNULL(wra);
		object("BatteryData", data);
		data->release();
	}

	if (!batteryHealthLogged) {
		batteryHealthLogged = true;
		IOLog("HakiosBattery: vayu_battery_health=1: published health properties "
		    "(DesignCapacity=%u, NominalChargeCapacity=%u, CycleCount=%u, BatteryData present)\n",
		    design_mah, full_mah, cycles);
	}
}

/*
 * What iOS calls the charger by (IOPSKeysPrivate.h's kIOPSFamilyCode*, iokit_family_err(sub_iokit_usb, n)),
 * from Linux's POWER_SUPPLY_USB_TYPE_*, as the DSP gives it.
 */
static unsigned
family_code(int usb_type)
{
	switch (usb_type) {
	case 1: return 0xe0004000;      /* SDP, a computer's port: kIOPSFamilyCodeUSBHost */
	case 2: return 0xe0004004;      /* DCP, a charger: kIOPSFamilyCodeUSBChargingPortDedicated */
	case 3: return 0xe0004005;      /* CDP, a computer's charging port: kIOPSFamilyCodeUSBChargingPortDownstream */
	case 5: return 0xe0004009;      /* USB-C: kIOPSFamilyCodeUSBCTypeC */
	case 6: case 7: case 8: return 0xe000400a;      /* USB Power Delivery: kIOPSFamilyCodeUSBCPD */
	default: return 0xe0004007;     /* kIOPSFamilyCodeUSBUnknown */
	}
}

void
HakiosBattery::report(const struct hakios_battery_state * b)
{
	int percent = (b->percent_hundredths + 50) / 100;
	bool charging = b->external && b->status == 1;          /* POWER_SUPPLY_STATUS_CHARGING */

	percent = percent < 0 ? 0 : percent > 100 ? 100 : percent;
	setBatteryInstalled(b->present != 0);
	setExternalConnected(b->external != 0);
	setExternalChargeCapable(b->external != 0);
	setIsCharging(charging);
	flag("FullyCharged", b->external && (b->status == 4 || percent == 100));    /* POWER_SUPPLY_STATUS_FULL */
	flag("AppleRawExternalConnected", b->external != 0);
	setCurrentCapacity((unsigned) percent);
	setMaxCapacity(100);
	setVoltage((unsigned) (b->voltage_uv / 1000));
	setAmperage(b->current_ua / 1000);
	number("InstantAmperage", b->current_ua / 1000);
	if (battery_health_enabled()) {
		/* F44_04_BATT_TEMP_DK: deci-Kelvin (centiC / 10) + 2731; fallback 2981 (25.0 C) */
		long long temp_dk = (b->temperature_hundredths >= -4000 && b->temperature_hundredths <= 10000)
		    ? ((long long)(b->temperature_hundredths / 10) + 2731LL)
		    : 2981LL;
		number("Temperature", temp_dk);
		publishHealth(b, percent);
	} else {
		number("Temperature", b->temperature_hundredths);
		if (b->charge_uah > 0) {
			number("AppleRawCurrentCapacity", b->charge_uah / 1000);
		}
		if (b->full_uah > 0) {
			number("AppleRawMaxCapacity", b->full_uah / 1000);
			number("NominalChargeCapacity", b->full_uah / 1000);
		}
		if (b->design_uah > 0) {
			number("DesignCapacity", b->design_uah / 1000);
		}
		if (b->cycles > 0) {
			setCycleCount((unsigned) b->cycles);
		}
	}

	if (b->external) {
		OSDictionary * adapter = OSDictionary::withCapacity(8);
		long long mv = b->usb_voltage_uv / 1000, ma = b->usb_current_ua / 1000;
		OSNumber * n;

		if (adapter != NULL) {
			if ((n = OSNumber::withNumber((unsigned long long) ((mv * ma + 500000) / 1000000), 32)) != NULL) {
				adapter->setObject(kIOPMPSAdapterDetailsWattsKey, n);
				n->release();
			}
			if ((n = OSNumber::withNumber((unsigned long long) ma, 32)) != NULL) {
				adapter->setObject(kIOPMPSAdapterDetailsAmperageKey, n);
				n->release();
			}
			if ((n = OSNumber::withNumber((unsigned long long) mv, 32)) != NULL) {
				adapter->setObject(kIOPMPSAdapterDetailsVoltage, n);
				n->release();
			}
			if ((n = OSNumber::withNumber((unsigned long long) family_code(b->usb_type), 32)) != NULL) {
				adapter->setObject(kIOPMPSAdapterDetailsFamilyKey, n);
				n->release();
			}
			if (battery_health_enabled()) {
				OSString * desc = OSString::withCString(adapter_description(b->usb_type));

				dict_set_u32(adapter, kIOPMPSAdapterDetailsIDKey, 0);
				if (desc != NULL) {
					adapter->setObject(kIOPMPSAdapterDetailsDescriptionKey, desc);
					desc->release();
				}
			}
			adapter->setObject("IsWireless", kOSBooleanFalse);
			object(kIOPMPSAdapterDetailsKey, adapter);
			adapter->release();
		}
	} else {
		OSDictionary * none = OSDictionary::withCapacity(1);
		OSNumber * n = OSNumber::withNumber(0ULL, 32);    /* kIOPSFamilyCodeDisconnected */

		if (none != NULL && n != NULL) {
			none->setObject(kIOPMPSAdapterDetailsFamilyKey, n);
			object(kIOPMPSAdapterDetailsKey, none);
		}
		OSSafeReleaseNULL(n);
		OSSafeReleaseNULL(none);
	}
	updateStatus();
}

/* With every reading of the battery (bsd/dev/hakios.battery.c); the first one makes the service. One caller at a time. */
void
HakiosBatteryReport(const void * state, unsigned size)
{
	const struct hakios_battery_state * b = (const struct hakios_battery_state *) state;
	IOService * platform;

	if (size != sizeof(struct hakios_battery_state) || b->size != sizeof(struct hakios_battery_state)) {
		static bool said;

		if (!said) {
			said = true;
			IOLog("HakiosBattery: the battery's state is %u bytes, not %lu: bsd/sys/hakios.input.h and this file disagree\n",
			    size, sizeof(struct hakios_battery_state));
		}
		return;
	}
	if (battery == NULL) {
		HakiosBattery * made = OSTypeAlloc(HakiosBattery);

		if ((platform = IOService::getPlatform()) == NULL || made == NULL || !made->init()) {
			OSSafeReleaseNULL(made);
			return;
		}
		made->report(b);        /* (the properties are there before anybody finds the service) */
		if (!made->attach(platform)) {
			made->release();
			return;
		}
		made->setName("HakiosBattery");
		if (!made->start(platform)) {
			made->detach(platform);
			made->release();
			return;
		}
		made->registerService();
		battery = made;
		IOLog("HakiosBattery: the battery's power source is up: %d%%, %s\n", (b->percent_hundredths + 50) / 100,
		    b->external ? (b->status == 1 ? "charging" : "on a charger, not charging") : "not on a charger");
		return;
	}
	battery->report(b);
}
