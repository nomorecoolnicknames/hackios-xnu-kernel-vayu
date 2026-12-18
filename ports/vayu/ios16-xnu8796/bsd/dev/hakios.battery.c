/*
 * Battery monitor for Xiaomi redwood (POCO X5 Pro).
 *
 * The phone selects PM7325B and qcom,battery-charger over PMIC GLINK/ADSP, not
 * the local PM7250B/QG layout.  The resident UEFI contains the matching
 * Qualcomm charger drivers.  xnuloader owns that firmware context on core 0,
 * polls it, and publishes a read-only cache; XNU only consumes that cache.
 * Charger limits and JEITA protection therefore remain firmware-owned unless
 * vayu_charge=1 or vayu_chg_enable=1 ask this system to keep them (the two
 * governors below, each off by default).
 */
#include <machine/machine_routines.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.input.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

/*
 * Every line of this driver also goes into the loader's log (as the torch's and the audio's say() do):
 * a long run's live log is the loader's log and a ring of the kernel's, and the ring fills with what
 * user space logs -- runs 005616 and 022501 kept no printf-only line of this driver at all, while the
 * torch's lines were there. (printf in parentheses below is the kernel's own.)
 */
extern void loader_log_putc(char c);
static int tee_printf(const char *format, ...) __printflike(1, 2);

static int
tee_printf(const char *format, ...)
{
	char line[320];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	if (ml_get_interrupts_enabled()) {        /* (not on the way out: loader_return runs with interrupts off) */
		(printf)("%s", line);
	}
	return length;
}
#define printf(...) tee_printf(__VA_ARGS__)

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

#define LOADER_BATTERY_MAGIC            0x2154544142574452ULL
#define LOADER_BATTERY_VERSION          1
#define LOADER_BATTERY_VALID            (1u << 0)
#define LOADER_BATTERY_PRESENT          (1u << 1)
#define LOADER_BATTERY_CHARGER_PRESENT  (1u << 2)
#define LOADER_BATTERY_VOLTAGE_VALID    (1u << 3)
#define LOADER_BATTERY_CHARGING         (1u << 4)
#define LOADER_BATTERY_SOC_ESTIMATED    (1u << 5)
#define LOADER_PAGE_SIZE                0x4000UL

struct loader_battery {
	uint64_t magic;
	uint32_t version, size;
	volatile uint32_t sequence;
	uint32_t flags;
	int32_t soc_percent, voltage_mv, current_ma, temperature_c;
	uint32_t charger_action, polls, failures, reserved;
};

static volatile struct loader_battery *shared_battery;
static int battery_soc_percent = -1, battery_voltage_mv = -1, battery_current_ma;
static int battery_temperature_c = -273, battery_present, battery_charger_present;
static int battery_charging, battery_soc_estimated, battery_charger_action = -1;
static uint64_t battery_updates, battery_failures;
static uint32_t battery_ios = 1;

/*
 * For the flashlight's thermal guard: a temperature counts only while a live source keeps giving it
 * (the gauge, the DSP, or a loader snapshot whose sequence moves); none for 30 s and it is -273, unknown,
 * which the torch takes as too hot. A snapshot that stops changing must not renew the guard.
 */
#define BATTERY_TEMPERATURE_MAX_AGE_NS  (30ULL * NSEC_PER_SEC)
static LCK_GRP_DECLARE(battery_lock_group, "hakios-battery");
static LCK_SPIN_DECLARE(battery_temperature_lock, &battery_lock_group);
static uint64_t battery_temperature_at;
static int battery_guard_temperature = -273;

static void
battery_temperature_update(int temperature)
{
	lck_spin_lock(&battery_temperature_lock);
	battery_temperature_c = battery_guard_temperature = temperature;
	battery_temperature_at = mach_absolute_time();
	lck_spin_unlock(&battery_temperature_lock);
}

static void
battery_loader_temperature_update(uint32_t sequence, int temperature)
{
	static uint32_t last_sequence;
	static bool seen;

	/* (the first snapshot has no age: only a later publication by the firmware shows it is live) */
	if (seen && sequence != last_sequence) {
		battery_temperature_update(temperature);
	}
	last_sequence = sequence;
	seen = true;
}

int
hakios_battery_temperature(void)
{
	uint64_t age;
	int temperature;

	lck_spin_lock(&battery_temperature_lock);
	temperature = battery_guard_temperature;
	absolutetime_to_nanoseconds(mach_absolute_time() - battery_temperature_at, &age);
	lck_spin_unlock(&battery_temperature_lock);
	return temperature <= -273 || age > BATTERY_TEMPERATURE_MAX_AGE_NS ? -273 : temperature;
}

SYSCTL_NODE(_kern, OID_AUTO, hakios, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "redwood phone bits");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_soc, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_soc_percent, 0, "battery state of charge, 0..100 percent, or -1 if unknown");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_voltage_mv, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_voltage_mv, 0, "battery voltage in millivolts, or -1 if unknown");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_current_ma, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_current_ma, 0, "battery current reported by Qualcomm firmware, in milliamps");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_temperature_c, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_temperature_c, 0, "battery temperature reported by Qualcomm firmware, in Celsius");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_present, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_present, 0, "1 if Qualcomm firmware reports a battery");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_charger_present, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charger_present, 0, "1 if Qualcomm firmware reports an attached charger");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_charging, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charging, 0, "1 while an attached charger is charging a non-full battery");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_soc_estimated, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_soc_estimated, 0, "1 only when SOC had to be estimated from voltage");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_charger_action, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charger_action, 0, "last Qualcomm charger action, for diagnostics");

static bool
battery_snapshot(struct loader_battery *out)
{
	uint32_t before, after;

	for (unsigned retry = 0; retry < 4; retry++) {
		before = shared_battery->sequence;
		if (before & 1) continue;
		__asm__ volatile ("dmb ishld" ::: "memory");
		memcpy(out, (const void *)(uintptr_t)shared_battery, sizeof(*out));
		__asm__ volatile ("dmb ishld" ::: "memory");
		after = shared_battery->sequence;
		if (before == after && !(after & 1)) return true;
	}
	return false;
}

extern void HakiosBatteryReport(const void *state, unsigned size);     /* iokit/Kernel/hakios.battery.cpp */
/* bsd/dev/hakios.buttons.c: the PMIC arbiter mapped and its version checked, once, whoever asks first */
extern bool hakios_spmi_arbiter_map(void);
extern bool hakios_spmi_arbiter_mapped(void);   /* ... and whether it is up, which maps nothing */

/*
 * The charger as it is now, from the PM8150B (SPMI slave 2) and not from the loader's sample, which
 * with loader_charger=0 is the boot's and never changes (tester, 2026-10-24: "charging" stayed after
 * the cable came out). Read only, as the vendor's smb5 driver reads them:
 *   USBIN_INT_RT_STS  USBIN_BASE 0x1300 + 0x10, bit 4 = a cable is in (smb5-reg.h:21,31,239;
 *                     smblib_get_prop_usb_present, smb5-lib.c:4219-4225)
 *   BATTERY_CHARGER_STATUS_1  CHGR_BASE 0x1000 + 0x06, [2:0]: 1 trickle, 2 pre, 3 full-on, 4 taper =
 *                     charging; 5 terminated = full; 0 inhibit, 6 pause, 7 disabled (smb5-reg.h:18,36-47)
 * Through hakios_spmi_peek(), which needs the PMIC arbiter mapped: the buttons' driver does it with buttons=1, and
 * vayu_chg_init() below asks for it itself (hakios_spmi_arbiter_map()), so a run that has the charger asked for and no
 * driver of the keys reads the charger all the same.
 */
#define CHARGER_USBIN_ID        0x213           /* slave 2, peripheral 0x13 */
#define CHARGER_CHGR_ID         0x210           /* slave 2, peripheral 0x10 */
static int charger_live = -1;                   /* -1 not read yet; else plugged << 4 | status */

/*
 * The fuel gauge as it is now (the PM8150B's FG gen4, qpnp,fg in pm8150b.dtsi:383-420: BATT_SOC 0x4000, BATT_INFO 0x4100),
 * read only, as the vendor's fg-util.c reads it:
 *   monotonic SOC  BATT_SOC + 0x09, its shadow + 0x0a: equal, else read again; percent = raw * 100 / 255
 *                  (fg_get_msoc_raw, fg-util.c:880-900; FULL_SOC_RAW 255, fg-core.h:93-94)
 *   battery volts  BATT_INFO + 0xa0/0xa1, copy at 0xa6/0xa7: LSB first, x 122070 nV (fg-util.c:1034-1072)
 *   battery amps   BATT_INFO + 0xa2/0xa3, copy at 0xa8/0xa9: signed 16 bits x 488281 nA (fg-util.c:990-1030); the
 *                  gauge counts discharge as positive (HYPOTHESIS: inverted for iOS, whose current is > 0 while
 *                  charging; the log prints the raw value next to the charger state to check)
 *   battery amps sign: FACT-backed (runs of 2026-10-25, charger "charging"): raw -61 mA at 3790 mV, +751 mA at
 *                  3660 mV -- the terminal voltage falls as the raw value rises (about 0.15 ohm), so raw > 0 is
 *                  discharge, as the vendor says; iOS gets -raw.
 *   temperature    the gen4 gauge's ADC_RR (DT qcom,fg-rradc@4200; subtype 0x13 = FG_ADC_RR_PM8150B, vendor
 *                  qpnp-fg-gen4.c:38,5948) has BATT_TEMP at +0x88/0x89, MSB [1:0] (vendor vayu-r-oss fg-reg.h:46-48).
 *                  The vendor itself reads the SRAM BATT_TEMP word (fg_gen4_get_battery_temp, qpnp-fg-gen4.c:742-760:
 *                  10 bits signed, 0.25 C a step). REJECTED (run 064554): the register is not in that format -- raw
 *                  0x23..0x25 would be 9 C on a phone whose SoC sensors read 41-48 C while charging. INFERENCE: 1 C a
 *                  step, signed 10 bits (35..37 C there); no source states the unit, the log keeps the raw value. Used if it reads -20..70 C; else gen3's BATT_INFO + 0x50/0x51 (11 bits of
 *                  K/4, qpnp-fg-gen3.c:568-587) under the same check; else the loader's boot reading stays.
 */
#define FG_SOC_ID               0x240           /* slave 2, peripheral 0x40 */
#define FG_INFO_ID              0x241           /* slave 2, peripheral 0x41 */
#define FG_RRADC_ID             0x242           /* slave 2, peripheral 0x42 (qcom,fg-rradc@4200) */

struct fg_live {
	int percent, raw_soc, voltage_mv, current_ma, temperature_c;
	bool soc_ok, voltage_ok, current_ok, temperature_ok;
	int temperature_raw;                    /* the ADC_RR word as read (-1: not read) */
	const char *temperature_from;           /* "rradc", "gen3" or NULL */
};

static int rradc_subtype = -1;                  /* the ADC_RR peripheral's subtype, read once (0x13: PM8150B's) */

static bool
fg_pair(uint16_t id, uint8_t reg, uint8_t copy, uint16_t *value)
{
	uint8_t a[2], b[2];

	for (int tries = 0; tries < 3; tries++) {
		if (!hakios_spmi_peek(id, reg, &a[0]) || !hakios_spmi_peek(id, (uint8_t)(reg + 1), &a[1]) ||
		    !hakios_spmi_peek(id, copy, &b[0]) || !hakios_spmi_peek(id, (uint8_t)(copy + 1), &b[1])) {
			return false;
		}
		if (a[0] == b[0] && a[1] == b[1]) {
			*value = (uint16_t)(a[1] << 8 | a[0]);
			return true;
		}
	}
	return false;
}

static void
fg_read(struct fg_live *f)
{
	uint8_t soc[2], t[2];
	uint16_t v;

	bzero(f, sizeof(*f));
	for (int tries = 0; tries < 3 && !f->soc_ok; tries++) {
		if (hakios_spmi_peek(FG_SOC_ID, 0x09, &soc[0]) && hakios_spmi_peek(FG_SOC_ID, 0x0a, &soc[1]) && soc[0] == soc[1]) {
			f->raw_soc = soc[0];
			f->percent = (soc[0] * 100 + 127) / 255;
			f->soc_ok = true;
		}
	}
	if (fg_pair(FG_INFO_ID, 0xa0, 0xa6, &v)) {
		f->voltage_mv = (int)((uint64_t)v * 122070 / 1000000);
		f->voltage_ok = f->voltage_mv > 2500 && f->voltage_mv < 5000;
	}
	if (fg_pair(FG_INFO_ID, 0xa2, 0xa8, &v)) {
		f->current_ma = (int)((int64_t)(int16_t)v * 488281 / 1000000);
		f->current_ok = true;
	}
	f->temperature_raw = -1;
	if (rradc_subtype < 0 && hakios_spmi_peek(FG_RRADC_ID, 0x05, &t[0])) {
		rradc_subtype = t[0];
	}
	if (rradc_subtype == 0x13 && hakios_spmi_peek(FG_RRADC_ID, 0x88, &t[0]) && hakios_spmi_peek(FG_RRADC_ID, 0x89, &t[1])) {
		int raw = (t[1] & 0x03) << 8 | t[0];

		f->temperature_raw = raw;
		f->temperature_c = raw >= 0x200 ? raw - 0x400 : raw;     /* 1 C a step: see the comment above */
		f->temperature_ok = f->temperature_c >= -20 && f->temperature_c <= 70 && raw != 0;
		f->temperature_from = f->temperature_ok ? "rradc" : NULL;
	}
	if (!f->temperature_ok && hakios_spmi_peek(FG_INFO_ID, 0x50, &t[0]) && hakios_spmi_peek(FG_INFO_ID, 0x51, &t[1])) {
		int kelvin = ((((t[1] & 0x07) << 8) | t[0]) + 2) / 4;

		f->temperature_c = kelvin - 273;
		f->temperature_ok = f->temperature_c >= -20 && f->temperature_c <= 70 && kelvin != 0;
		f->temperature_from = f->temperature_ok ? "gen3" : NULL;
	}
}

/*
 * The charger's limits as UEFI left them, read only (run 064554: +750 mA discharge while "charging", the battery
 * falling overnight). PM8150B SMB5 (vendor vayu-r-oss smb5-reg.h; scales from qpnp-smb5.c smb5_pm8150b_params,
 * 50 mA a step): FCC CHGR 0x1061; USB ICL USBIN 0x1370; ICL max status DCDC 0x1106; AICL ICL status DCDC 0x1108;
 * APSD result USBIN 0x1308 (bit 0 SDP, 2 CDP, 3 DCP, 4 float, 5 QC2, 6 QC3); ICL options USBIN 0x1366 (bit 0
 * USBIN_MODE_CHG = high-current mode, bit 1 USB51 = 500 mA rather than 100, bit 2 USB 3.0); CMD_ICL_OVERRIDE
 * USBIN 0x1342 bit 0; AICL status DCDC 0x110a (bit 0 done, 6 soft limit); power path DCDC 0x110b (bit 4 USBIN in
 * use, bit 6 USBIN suspended); Type-C sink status 0x1506 (bit 3 Rp default, 2 Rp 1.5 A, 1 Rp 3 A).
 */
static void
charger_limits(void)
{
	static const struct { uint16_t id; uint8_t reg; const char *name; } regs[] = {
		{ 0x210, 0x61, "FCC" }, { 0x213, 0x70, "USB ICL" }, { 0x211, 0x06, "ICL max status" },
		{ 0x211, 0x08, "AICL ICL status" }, { 0x213, 0x08, "APSD" }, { 0x213, 0x66, "ICL options" },
		{ 0x213, 0x42, "ICL override" }, { 0x211, 0x0a, "AICL" }, { 0x211, 0x0b, "power path" },
		{ 0x215, 0x06, "Type-C sink" },
	};
	static char said[200];
	char line[200];
	uint8_t v[sizeof(regs) / sizeof(regs[0])];

	for (unsigned i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
		if (!hakios_spmi_peek(regs[i].id, regs[i].reg, &v[i])) {
			return;
		}
	}
	snprintf(line, sizeof(line), "FCC %u mA, USB ICL %u mA, ICL max %u mA, AICL ICL %u mA, APSD %#x, ICL options %#x, "
	    "override %#x, AICL %#x, power path %#x, Type-C sink %#x", v[0] * 50u, v[1] * 50u, v[2] * 50u, v[3] * 50u, v[4], v[5],
	    v[6], v[7], v[8], v[9]);
	if (strcmp(line, said) != 0) {
		printf("battery: charger limits (read only): %s\n", line);
		strlcpy(said, line, sizeof(said));
	}
}

/* ---------------------------------------------------------------------------------------------------------------
 * vayu_chg_enable=1 (default 0): the charger's input limit, the one place in this kernel that writes a PMIC register.
 *
 * Why the phone drains on a cable, as the runs say it: nothing is off. Runs 1078 and 064554 read the charger in
 * full-on (CHARGER_STATUS_1 0x1006 = 3), APSD = SDP (0x1308 bit 0), Type-C sink Rp default (0x1506 = 0x8), the input
 * limit 500 mA (0x1370 = 10, AICL ICL status 0x1108 = 10, AICL done with the soft limit on, 0x110a = 0x41) and FCC
 * 1500 mA -- all of it what UEFI programmed. A USB 2.0 port (SDP) may give
 * 500 mA, which after the buck is about 2.2 W, while the system with the display on draws 4 W: the battery makes up the
 * difference, and the phone is "charging" the whole time.
 *
 * So what is raised here is the input limit only, and only as far as it is safe:
 *   USBIN 0x1370  USBIN_CURRENT_LIMIT_CFG, 50 mA a step: the target (vayu_chg_max_ma, default 900 mA)
 *   USBIN 0x1366  USBIN_ICL_OPTIONS bit 0 USBIN_MODE_CHG: the programmed limit is the one that applies, not USB51's
 *                 500 mA (UEFI left 0x7: high-current mode, USB51 and USB 3.0 already set)
 *   USBIN 0x1342  CMD_ICL_OVERRIDE bit 0 = 0: no software override, so the hardware's own AICL stays in the loop and
 *                 cuts the current back if the port cannot hold the voltage. This is what makes a raise safe on a port
 *                 whose real capability is unknown: the PMIC measures it.
 *   USBIN 0x1365  USBIN_LOAD_CFG bit 4 ICL_OVERRIDE_AFTER_APSD: the limit applies once APSD has settled
 *   MISC  0x1643  BARK_BITE_WDOG_PET bit 0: the SMB5's watchdog petted (bark 16 s, vayu-sm8150.dtsi:163)
 * (registers and bits: msm-4.14 smb5-reg.h / smb5-lib.c, as vayu_charge above cites them; the PM8150B map is
 * reports/P/BT-SCO-AND-SMB5/answer.md: 0x1042/0x1043 charge enable/pause, 0x1061/0x1070 FCC/FV, 0x1090 JEITA, 0x10a2
 * safety timer, 0x1370/0x1380 USB ICL/AICL, 0x1609/0x160a connector/SMB temperature, 0x1643 pet.)
 *
 * Not written, on purpose: FCC (the battery's charge current, which the vendor's JEITA and step charging own -- 1800 mA
 * with vayu_charge=1), the float voltage, the JEITA thresholds, the safety timer, CHARGING_ENABLE_CMD (nothing is off,
 * so nothing needs enabling), the Type-C registers, any GPIO, and no flash.
 *
 * Refused while any of these holds (and then the registers go back to exactly what UEFI left):
 *   - no cable (USBIN_INT_RT_STS 0x1310 bit 4 clear), or the charger is not in a charge phase (CHARGER_STATUS_1 not
 *     1..4: 0 inhibited, 5 terminated/full, 6 paused, 7 disabled);
 *   - the battery at or above 4350 mV, or its temperature at or above 42 C, or below 0 C, or not known/fresh (the
 *     gauge's, through hakios_battery_temperature(): -273 when unknown or older than 30 s);
 *   - the PM8150B's own die at or past its first temperature alarm: the qcom,spmi-temp-alarm block at 0x2400 of slave 2
 *     (id 0x224), STATUS 0x08 -- gen1 the stage in [1:0], gen2 a state in [6:4] mapped {0,1,1,2,2,3,3,3} (mainline
 *     qcom-spmi-temp-alarm.c:23-43,153, as bsd/dev/vayu_cpufreq.c reads it); stage 1 is 90..105 C on that die. The
 *     connector's and the SMB's temperature status words (MISC 0x1609, 0x160a) are read and logged, and a read that
 *     fails blocks the raise as well: their bits are not decoded anywhere in this tree, so they are not interpreted.
 *
 * The battery's volts and temperature are this driver's own (battery_voltage_mv, hakios_battery_temperature()), so the
 * monitor must run (battery=1); without it nothing is known and only the watchdog is petted. One failure and nothing
 * more is written this run (as vayu_charge above). hakios_battery_quiesce() puts everything back on the way out
 * (osfmk/arm64/loader_return.c calls it), so the loader resumes with the charger exactly as it left it.
 */
#define CHG_MISC_ID             0x216           /* slave 2, peripheral 0x16: MISC_BASE 0x1600 */
#define CHG_USBIN_ID            0x213           /* slave 2, peripheral 0x13: USBIN_BASE 0x1300 */
#define CHG_CHGR_ID             0x210           /* slave 2, peripheral 0x10: CHGR_BASE 0x1000 */
#define CHG_ALARM_ID            0x224           /* slave 2, peripheral 0x24: qcom,temp-alarm@2400 */

#define CHG_MISC_WDOG_PET       0x43            /* 0x1643 BARK_BITE_WDOG_PET, bit 0 */
#define CHG_MISC_CONN_TEMP      0x09            /* 0x1609 the connector's temperature status */
#define CHG_MISC_SMB_TEMP       0x0a            /* 0x160a the SMB's (the die's) temperature status */
#define CHG_USBIN_RT_STS        0x10            /* 0x1310, bit 4: a cable is in */
#define CHG_USBIN_APSD          0x08            /* 0x1308, bit 0 SDP, 2 CDP, 3 DCP */
#define CHG_USBIN_ICL_CFG       0x70            /* 0x1370 USBIN_CURRENT_LIMIT_CFG, 50 mA a step */
#define CHG_USBIN_ICL_OPTIONS   0x66            /* 0x1366, bit 0 USBIN_MODE_CHG */
#define CHG_USBIN_LOAD_CFG      0x65            /* 0x1365, bit 4 ICL_OVERRIDE_AFTER_APSD */
#define CHG_USBIN_ICL_OVERRIDE  0x42            /* 0x1342, bit 0 CMD_ICL_OVERRIDE */
#define CHG_CHGR_STATUS_1       0x06            /* 0x1006, [2:0] the charge phase */
#define CHG_ALARM_TYPE          0x04            /* the temp-alarm block: TYPE, SUBTYPE, STATUS */
#define CHG_ALARM_SUBTYPE       0x05
#define CHG_ALARM_STATUS        0x08

#define CHG_PLUGIN              (1u << 4)       /* USBIN_INT_RT_STS bit 4 */
#define CHG_MODE_HC             (1u << 0)       /* USBIN_ICL_OPTIONS bit 0 */
#define CHG_AFTER_APSD          (1u << 4)       /* USBIN_LOAD_CFG bit 4 */
#define CHG_OVERRIDE            (1u << 0)       /* CMD_ICL_OVERRIDE bit 0 */
#define CHG_WDOG_PET_BIT        (1u << 0)
#define CHG_STATUS_TRICKLE      1
#define CHG_STATUS_TAPER        4
#define CHG_ALARM_TYPE_VALUE    0x09            /* PM8150B's temperature alarm: TYPE 0x09 */
#define CHG_ALARM_SUBTYPE_GEN2  0x09            /* ... of the second generation (0x08 is the first) */

#define CHG_STEP_MA             50u             /* qpnp-smb5.c smb5_pm8150b_params: USB ICL 50 mA a step */
#define CHG_MA_MIN              100u
#define CHG_MA_MAX              1500u           /* what vayu_charge above raises to: the ceiling of both */
#define CHG_MA_DEFAULT          900u
#define CHG_VBAT_MIN_MV         2500            /* (the loader's own valid range for its reading) */
#define CHG_VBAT_MAX_MV         4350            /* the cutoff this module may not charge above */
#define CHG_TEMP_MAX_C          42
#define CHG_TEMP_MIN_C          0               /* the vendor's first JEITA boundary (fg-gen4-batterydata-vayu) */
#define CHG_TEMP_UNKNOWN        (-273)          /* hakios_battery_temperature()'s "not known, or stale" */
#define CHG_POLL_MS             10000           /* (the watchdog barks at 16 s: vayu-sm8150.dtsi:163) */

/* Set by vayu_chg_init(): the older vayu_charge=1 switch then leaves these registers to this module. */
static int vayu_chg_requested;

static struct {
	int max_ma;                             /* vayu_chg_max_ma, clamped: 0 while the module is off */
	uint8_t icl_uefi, options_uefi, load_uefi, override_uefi;   /* the four registers as UEFI left them */
	bool baseline_ready;                    /* true once UEFI's four baseline registers have been read */
	bool raised;                            /* the input limit is up, so it has to be given back */
	bool broken;                            /* a write failed: nothing more this run */
	bool owner_said;                        /* the "not ours" line said */
	const char *last_why;                   /* last hold reason logged (deduplicated) */
	int smb_temp, conn_temp;                /* the last raw 0x160a / 0x1609 (-1: not read) */
} chg;
static int chg_writes;                          /* registers actually written (the pet counts too) */

SYSCTL_INT(_kern_hakios, OID_AUTO, battery_chg_ma, CTLFLAG_RD | CTLFLAG_LOCKED,
    &chg.max_ma, 0, "the charger's input limit vayu_chg_enable=1 raises to, in milliamps (0: the module is off)");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_chg_writes, CTLFLAG_RD | CTLFLAG_LOCKED,
    &chg_writes, 0, "how many PMIC registers vayu_chg_enable=1 has written (0: the charger is UEFI's)");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_chg_temp_smb, CTLFLAG_RD | CTLFLAG_LOCKED,
    &chg.smb_temp, 0, "the PM8150B's own temperature status word 0x160a as it reads, undecoded (-1: not read)");

/* One write (mask 0: a command register); false and no more writes this run if it cannot be made. */
static bool
chg_put(uint16_t id, uint8_t reg, uint8_t mask, uint8_t value, const char *what)
{
	uint8_t before = 0, after = 0;
	bool written = false;

	if (!hakios_spmi_update(id, reg, mask, value, &before, &after, &written)) {
		printf("vayu-chg: %s (%#x) not written: no more PMIC writes this run\n", what, (id << 8 | reg) & 0xffff);
		chg.broken = true;
		return false;
	}
	if (written) {
		chg_writes++;
		printf("vayu-chg: %s (%#x): %#x -> %#x\n", what, (id << 8 | reg) & 0xffff, before, after);
	}
	return true;
}

/* The pet: made every poll, said only when it fails (a line every 10 s would bury the log). */
static bool
chg_pet(void)
{
	uint8_t before = 0, after = 0;
	bool written = false;

	if (!hakios_spmi_update(CHG_MISC_ID, CHG_MISC_WDOG_PET, 0, CHG_WDOG_PET_BIT, &before, &after, &written)) {
		printf("vayu-chg: the watchdog cannot be petted (0x1643): no more PMIC writes this run\n");
		chg.broken = true;
		return false;
	}
	if (written) {
		chg_writes++;
	}
	return true;
}

/* The PM8150B's die temperature alarm: 0 below the first stage, 1..3 a stage; -1 if it does not answer. */
static int
chg_alarm_stage(void)
{
	static int gen2 = -1;
	static const uint8_t stage_of_state[8] = { 0, 1, 1, 2, 2, 3, 3, 3 };
	uint8_t type, subtype, status;

	if (gen2 < 0) {
		if (!hakios_spmi_peek(CHG_ALARM_ID, CHG_ALARM_TYPE, &type) ||
		    !hakios_spmi_peek(CHG_ALARM_ID, CHG_ALARM_SUBTYPE, &subtype)) {
			return -1;
		}
		gen2 = type == CHG_ALARM_TYPE_VALUE && subtype == CHG_ALARM_SUBTYPE_GEN2;
	}
	if (!hakios_spmi_peek(CHG_ALARM_ID, CHG_ALARM_STATUS, &status)) {
		return -1;
	}
	return gen2 ? stage_of_state[(status >> 4) & 0x07] : status & 0x03;
}

/* Why the input limit may not be raised now, or NULL. */
static const char *
chg_blocked(void)
{
	int stage = chg_alarm_stage();
	int temperature = hakios_battery_temperature();

	if (stage < 0) {
		return "the PM8150B's temperature alarm does not answer";
	}
	if (stage != 0) {
		return "the PM8150B's die is at its temperature alarm";
	}
	if (battery_voltage_mv < CHG_VBAT_MIN_MV) {
		return "the battery's voltage is not known";
	}
	if (battery_voltage_mv >= CHG_VBAT_MAX_MV) {
		return "the battery is at or above 4350 mV";
	}
	if (temperature <= CHG_TEMP_UNKNOWN) {
		return "the battery's temperature is not known";
	}
	if (temperature > CHG_TEMP_MAX_C) {
		return "the battery is at or above 42 C";
	}
	if (temperature < CHG_TEMP_MIN_C) {
		return "the battery is below 0 C";
	}
	return NULL;
}

/* Everything back to what UEFI left, the value first and the modes after, so the limit never jumps. */
static void
chg_restore(const char *why)
{
	chg.raised = false;
	printf("vayu-chg: back to UEFI's (%s): USB ICL %u mA, ICL options %#x, load %#x, override %#x\n", why,
	    chg.icl_uefi * CHG_STEP_MA, chg.options_uefi, chg.load_uefi, chg.override_uefi);
	if (!chg_put(CHG_USBIN_ID, CHG_USBIN_ICL_CFG, 0xff, chg.icl_uefi, "the input limit back")) {
		return;
	}
	(void)chg_put(CHG_USBIN_ID, CHG_USBIN_ICL_OVERRIDE, CHG_OVERRIDE, chg.override_uefi & CHG_OVERRIDE,
	    "the ICL override back");
	(void)chg_put(CHG_USBIN_ID, CHG_USBIN_LOAD_CFG, CHG_AFTER_APSD, chg.load_uefi & CHG_AFTER_APSD,
	    "the ICL load config back");
	(void)chg_put(CHG_USBIN_ID, CHG_USBIN_ICL_OPTIONS, CHG_MODE_HC, chg.options_uefi & CHG_MODE_HC,
	    "the ICL options back");
}

/*
 * Whether /arm-io is this phone's: the arbiter's addresses below (0xc440000 and the rest) are vayu's, and a run of
 * another board (a test on QEMU) with vayu_chg_enable=1 must not reach them. The check is the one bsd/dev/vayu_ir.c and
 * bsd/dev/hakios.cpufreq.c make, and it is only asked when this module is the one that would map the arbiter: with
 * buttons=1 the mapping is the buttons driver's, as it always was.
 */
static bool
chg_board_is_vayu(void)
{
	static int board = -1;
	DTEntry entry;
	void const *type;
	unsigned int size;

	if (board < 0) {
		board = SecureDTLookupEntry(NULL, "/arm-io", &entry) == kSuccess &&
		    SecureDTGetProperty(entry, "device_type", &type, &size) == kSuccess && size >= 4 &&
		    memcmp(type, "vayu", 4) == 0 && (size == 4 || ((const char *)type)[4] == 0);
	}
	return board > 0;
}

/*
 * Capture the four UEFI baseline registers; nothing is written before this succeeds.
 *
 * The SPMI arbiter is asked for here rather than waited for: hakios_spmi_arbiter_map() maps it and checks its version,
 * and answers true at once when the buttons' driver (buttons=1) has mapped it already, so both drivers share one
 * mapping and neither races the other. That is the bug this used to have -- the charger's registers were asked of an
 * arbiter nobody had mapped yet in a run whose driver of the keys came later (or never), the reads failed, and the
 * module held at "the charger does not answer" with UEFI's 500 mA for the whole run.
 *
 * A transfer the arbiter drops is not a peripheral that does not answer: the modem and the always-on processor share
 * the bus, and a look that lost a transfer to one of them reads again (three looks here, three inside the poll).
 */
#define CHG_LOOKS               3

/*
 * The arbiter up for the charger: already mapped by the buttons' driver (buttons=1: one mapping, as it always was), or
 * mapped here on this board. On another board nothing of the arbiter's is touched at all -- not even read: the addresses
 * are vayu's, and a run of another board with vayu_chg_enable=1 must not reach them.
 */
static bool
chg_arbiter(void)
{
	if (hakios_spmi_arbiter_mapped() || chg_board_is_vayu()) {
		return hakios_spmi_arbiter_map();
	}
	{
		static bool said;

		if (!said) {
			said = true;
			printf("vayu-chg: vayu_chg_enable=1 but /arm-io is not \"vayu\": the PMIC arbiter is not mapped here, "
			    "nothing is read and nothing is written\n");
		}
	}
	return false;
}

static bool
chg_capture_baseline(void)
{
	uint8_t icl = 0, options = 0, load = 0, override = 0;

	if (chg.baseline_ready) {
		return true;
	}
	if (!chg_arbiter()) {
		return false;
	}
	for (unsigned look = 0; look < CHG_LOOKS; look++) {
		if (hakios_spmi_peek(CHG_USBIN_ID, CHG_USBIN_ICL_CFG, &icl) &&
		    hakios_spmi_peek(CHG_USBIN_ID, CHG_USBIN_ICL_OPTIONS, &options) &&
		    hakios_spmi_peek(CHG_USBIN_ID, CHG_USBIN_LOAD_CFG, &load) &&
		    hakios_spmi_peek(CHG_USBIN_ID, CHG_USBIN_ICL_OVERRIDE, &override)) {
			break;
		}
		if (look + 1 == CHG_LOOKS) {
			return false;
		}
		delay_for_interval(5, NSEC_PER_MSEC);   /* (a transfer the arbiter dropped: the next look is a new one) */
	}
	chg.icl_uefi = icl;
	chg.options_uefi = options;
	chg.load_uefi = load;
	chg.override_uefi = override;
	chg.baseline_ready = true;
	printf("vayu-chg: vayu_chg_enable=1: the input limit raised to %u mA when the cable, the battery and the PM8150B's "
	    "die allow it (UEFI left %u mA), the watchdog petted every %u s; no FCC, no float voltage, no JEITA, no "
	    "safety timer, no GPIO, no flash\n", (uint32_t)chg.max_ma, chg.icl_uefi * CHG_STEP_MA,
	    (uint32_t)(CHG_POLL_MS / 1000));
	return true;
}

/*
 * One look: the watchdog, then -- if the cable, the battery and the PMIC's own die allow it -- the input limit raised to
 * vayu_chg_max_ma, or put back to UEFI's when one of them stops allowing it. Read only unless a register has to change.
 */
static void
chg_poll(void)
{
	uint8_t rt_sts = 0, apsd = 0, status = 0, icl = 0, options = 0, load = 0, override = 0, conn = 0, smb = 0;
	uint8_t target = (uint8_t)((uint32_t)chg.max_ma / CHG_STEP_MA);
	const char *why;
	bool plugged, charging, owned, read_ok;

	if (chg.max_ma == 0 || chg.broken || !chg.baseline_ready) {
		return;
	}
	owned = hakios_spmi_owned(CHG_MISC_ID) && hakios_spmi_owned(CHG_USBIN_ID) && hakios_spmi_owned(CHG_CHGR_ID);
	if (!owned) {
		if (!chg.owner_said) {
			chg.owner_said = true;
			printf("vayu-chg: MISC, USBIN and CHGR are not all this system's to write: nothing written\n");
		}
		return;
	}
	/*
	 * The whole set of nine reads, given CHG_LOOKS looks: a drop is the bus's (a foreign master), not the PMIC's, and
	 * a look that has a stale half of it is no look at all -- the limits are raised from this, and they are raised on
	 * numbers that were read together.
	 */
	read_ok = false;
	for (unsigned look = 0; look < CHG_LOOKS && !read_ok; look++) {
		read_ok = hakios_spmi_peek(CHG_USBIN_ID, CHG_USBIN_RT_STS, &rt_sts) &&
		    hakios_spmi_peek(CHG_USBIN_ID, CHG_USBIN_APSD, &apsd) &&
		    hakios_spmi_peek(CHG_CHGR_ID, CHG_CHGR_STATUS_1, &status) &&
		    hakios_spmi_peek(CHG_USBIN_ID, CHG_USBIN_ICL_CFG, &icl) &&
		    hakios_spmi_peek(CHG_USBIN_ID, CHG_USBIN_ICL_OPTIONS, &options) &&
		    hakios_spmi_peek(CHG_USBIN_ID, CHG_USBIN_LOAD_CFG, &load) &&
		    hakios_spmi_peek(CHG_USBIN_ID, CHG_USBIN_ICL_OVERRIDE, &override) &&
		    hakios_spmi_peek(CHG_MISC_ID, CHG_MISC_CONN_TEMP, &conn) &&
		    hakios_spmi_peek(CHG_MISC_ID, CHG_MISC_SMB_TEMP, &smb);
		if (!read_ok && look + 1 < CHG_LOOKS) {
			delay_for_interval(5, NSEC_PER_MSEC);
		}
	}
	if (!read_ok) {
		printf("vayu-chg: the PM8150B's registers are not read: nothing written this time\n");
		return;
	}
	chg.conn_temp = conn;
	chg.smb_temp = smb;
	if (!chg_pet()) {
		return;
	}
	plugged = (rt_sts & CHG_PLUGIN) != 0;
	status &= 0x07;
	charging = status >= CHG_STATUS_TRICKLE && status <= CHG_STATUS_TAPER;
	if (!plugged) {
		why = "no cable";
	} else if (!charging) {
		why = "the charger is not in a charge phase";
	} else {
		why = chg_blocked();
	}
	if (why != NULL) {
		if (chg.raised) {
			chg_restore(why);
		}
		if (chg.last_why != why) {
			chg.last_why = why;
			printf("vayu-chg: holding at UEFI's limit (%s; %d mV, %d C, APSD %#x, status %d)\n",
			    why, battery_voltage_mv, hakios_battery_temperature(), apsd, status);
		}
		return;
	}
	chg.last_why = NULL;
	if (icl < target) {
		if (!chg_put(CHG_USBIN_ID, CHG_USBIN_ICL_CFG, 0xff, target, "the input limit")) {
			return;
		}
	}
	if (!(options & CHG_MODE_HC)) {
		if (!chg_put(CHG_USBIN_ID, CHG_USBIN_ICL_OPTIONS, CHG_MODE_HC, CHG_MODE_HC, "the high-current mode")) {
			return;
		}
	}
	if (override & CHG_OVERRIDE) {
		if (!chg_put(CHG_USBIN_ID, CHG_USBIN_ICL_OVERRIDE, CHG_OVERRIDE, 0, "the software ICL override off")) {
			return;
		}
	}
	if (!(load & CHG_AFTER_APSD)) {
		if (!chg_put(CHG_USBIN_ID, CHG_USBIN_LOAD_CFG, CHG_AFTER_APSD, CHG_AFTER_APSD, "the ICL after APSD")) {
			return;
		}
	}
	if (!chg.raised) {
		chg.raised = true;
		printf("vayu-chg: input limit %u mA (APSD %#x, CHARGER_STATUS_1 %d, %d mV, %d C) -- the AICL stays in the "
		    "loop and cuts it back if the port cannot hold it\n", (uint32_t)chg.max_ma, apsd, status,
		    battery_voltage_mv, hakios_battery_temperature());
	}
}

static void
chg_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t waited_ms = 0;
	bool stalled_said = false;

	for (;;) {
		if (!chg.baseline_ready) {
			if (!chg_capture_baseline()) {
				uint32_t step_ms = waited_ms < 10000 ? 200 : CHG_POLL_MS;

				if (!stalled_said && waited_ms >= 5000) {
					stalled_said = true;
					printf("vayu-chg: the charger still does not answer after %u ms "
					    "(the arbiter is mapped: the PM8150B itself): waiting, nothing written\n", waited_ms);
				}
				delay_for_interval(step_ms, NSEC_PER_MSEC);
				waited_ms += step_ms;
				continue;
			}
		}
		chg_poll();
		delay_for_interval(CHG_POLL_MS, NSEC_PER_MSEC);
	}
}

/* On the way out (osfmk/arm64/loader_return.c, interrupts off): the limit back to UEFI's, if it was raised. */
void
hakios_battery_quiesce(void)
{
	if (!chg.raised || !chg.baseline_ready) {
		return;
	}
	chg_restore("the run is ending");           /* (also after a failed write: the charger must not stay raised) */
}

/*
 * vayu_chg_enable=1 (default 0: not one PMIC register is written, no write window is mapped, no thread is started).
 * The four UEFI registers are captured before anything can be written, and the SPMI arbiter they are read through is
 * mapped here if no other driver has (hakios_spmi_arbiter_map()): with buttons=1 the same mapping is shared, and with
 * no driver of the keys at all the charger is still read. A look that fails is tried again (chg_thread) instead of
 * giving up for the run.
 */
static void
vayu_chg_init(void)
{
	uint32_t enabled = 0, max_ma = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("vayu_chg_enable", &enabled, sizeof(enabled)) || enabled != 1) {
		return;                                 /* (0 or anything else: the base kernel, 1-in-1) */
	}
	/*
	 * vayu_chg_ma (the name this boot argument has in runs that read the charger), or vayu_chg_max_ma as it was
	 * called before: both, the first first. Clamped to CHG_MA_MIN..CHG_MA_MAX (100..1500 mA, the ceiling the older
	 * vayu_charge=1 path uses), then rounded to the nearest 50 mA step the register holds: the clamp comes first, so
	 * no value asks the USB port for more than 1500 mA.
	 */
	if (!PE_parse_boot_argn("vayu_chg_ma", &max_ma, sizeof(max_ma)) || max_ma == 0) {
		if (!PE_parse_boot_argn("vayu_chg_max_ma", &max_ma, sizeof(max_ma)) || max_ma == 0) {
			max_ma = CHG_MA_DEFAULT;
		}
	}
	max_ma = max_ma < CHG_MA_MIN ? CHG_MA_MIN : max_ma > CHG_MA_MAX ? CHG_MA_MAX : max_ma;
	chg.max_ma = (int)(((max_ma + CHG_STEP_MA / 2) / CHG_STEP_MA) * CHG_STEP_MA);
	chg.smb_temp = chg.conn_temp = -1;
	vayu_chg_requested = 1;          /* (charge_init() below must then leave the charger alone) */
	if (!chg_capture_baseline()) {
		printf("vayu-chg: UEFI's charger baseline is not read (%s): waiting, nothing written\n",
		    hakios_spmi_arbiter_mapped() ? "the PMIC arbiter is up, so the PM8150B is what does not answer" :
		    "the PMIC arbiter is not up (not this board, or not version 5)");
	}
	if (kernel_thread_start(chg_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
		return;
	}
	printf("vayu-chg: the thread cannot be started: the input limit is left as it is\n");
	chg.max_ma = 0;
}

/*
 * battery_charger_dump=S (o6; default 0: off): at the first poll and then every S seconds (30 or more),
 * the registers of the PM8150B's charger peripherals that charger_limits() reads -- CHGR 0x1000, DCDC
 * 0x1100, USBIN 0x1300, TYPEC 0x1500 -- and of the gauge's ADC_RR 0x4200, all 256 of each, as they are:
 * hex lines "battery: dump 0x213 70: ...", "--" where a read fails, a peripheral with nothing readable left
 * out. Read only, through hakios_spmi_peek(), and nothing decoded: the same port under Android, dumped
 * the same way, says what Android sets that UEFI did not (the USB input limit, its mode bits, AICL)
 * before anything is ever written to the charger here.
 */
static uint32_t charger_dump_secs;

static void
charger_dump(void)
{
	static const uint16_t ids[] = { 0x210, 0x211, 0x213, 0x215, 0x242 };
	static uint64_t next;
	uint64_t now = mach_absolute_time(), every;

	if (charger_dump_secs == 0 || (next != 0 && now < next)) {
		return;
	}
	nanoseconds_to_absolutetime((uint64_t)charger_dump_secs * NSEC_PER_SEC, &every);
	next = now + every;
	printf("battery: charger dump (read only, battery_charger_dump=%u): PM8150B 0x10 CHGR, 0x11 DCDC, 0x13 USBIN, "
	    "0x15 TYPEC, 0x42 the gauge's ADC_RR\n", charger_dump_secs);
	for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
		for (unsigned row = 0; row < 256; row += 16) {
			char line[96];
			int at = snprintf(line, sizeof(line), "battery: dump %#x %02x:", ids[i], row);
			bool any = false;

			for (unsigned col = 0; col < 16 && at > 0 && at < (int)sizeof(line); col++) {
				uint8_t value;

				if (hakios_spmi_peek(ids[i], (uint8_t)(row + col), &value)) {
					at += snprintf(line + at, sizeof(line) - at, " %02x", value);
					any = true;
				} else {
					at += snprintf(line + at, sizeof(line) - at, " --");
				}
			}
			if (any) {
				printf("%s\n", line);
			}
		}
	}
}

/*
 * battery_log_s=N (default 0: off; 10..3600): one line every N seconds for comparing runs, from the
 * gauge samples of the 0.5 s poll (only those that read):
 *   "power: 60 s: battery -152 mA avg (-190..-98), 3957 mV, -601 mW, 62 %, 31 C; charger charging,
 *    USB ICL 500 mA; display on; cpu 1785/2419/2956 MHz; idle resets 1234"
 * The current has iOS's sign (into the battery > 0: the gauge counts discharge as positive, see above),
 * the power is V x I of the same samples; "display" is iOS's display power (vayu_display_power.c), the
 * MHz the rows the cpufreq driver wants now (none: "-"), "idle resets" the power collapses the cores
 * came back from since the start (cpu_suspend=N, psci_smp.c). Read only, like everything here.
 */
static uint32_t power_log_secs;

extern bool vayu_display_is_off(void);
extern void vayu_cpufreq_rows(uint32_t row[3], uint32_t mhz[3]);
extern uint64_t psci_idle_resets_total(void);

static void
power_log(const struct fg_live *f)
{
	static uint64_t next, every;
	static int64_t sum_ma, sum_mv, sum_mw;
	static int min_ma, max_ma, n;
	uint64_t now = mach_absolute_time();
	uint32_t row[3], mhz[3];
	uint8_t icl = 0;
	char cpu[40];

	if (power_log_secs == 0) {
		return;
	}
	if (every == 0) {
		nanoseconds_to_absolutetime((uint64_t)power_log_secs * NSEC_PER_SEC, &every);
		next = now + every;
	}
	if (f->current_ok && f->voltage_ok) {
		int ma = -f->current_ma;

		sum_ma += ma;
		sum_mv += f->voltage_mv;
		sum_mw += (int64_t)ma * f->voltage_mv / 1000;
		min_ma = n == 0 || ma < min_ma ? ma : min_ma;
		max_ma = n == 0 || ma > max_ma ? ma : max_ma;
		n++;
	}
	if (now < next) {
		return;
	}
	next = now + every;
	vayu_cpufreq_rows(row, mhz);
	if (row[0] == UINT32_MAX && row[1] == UINT32_MAX && row[2] == UINT32_MAX) {
		strlcpy(cpu, "-", sizeof(cpu));
	} else {
		snprintf(cpu, sizeof(cpu), "%u/%u/%u MHz", mhz[0], mhz[1], mhz[2]);
	}
	(void)hakios_spmi_peek(0x213, 0x70, &icl);      /* USB ICL, 50 mA a step (charger_limits()) */
	if (n == 0) {
		printf("power: %u s: no gauge sample read; %d %%; charger %s; display %s; cpu %s; idle resets %llu\n",
		    power_log_secs, battery_soc_percent, battery_charging ? "charging" : battery_charger_present ?
		    "plugged, not charging" : "unplugged", vayu_display_is_off() ? "off" : "on", cpu, psci_idle_resets_total());
		return;
	}
	printf("power: %u s: battery %lld mA avg (%d..%d), %lld mV, %lld mW, %d %%, %d C; charger %s, USB ICL %u mA; "
	    "display %s; cpu %s; idle resets %llu\n", power_log_secs, sum_ma / n, min_ma, max_ma, sum_mv / n, sum_mw / n,
	    battery_soc_percent, battery_temperature_c, battery_charging ? "charging" : battery_charger_present ?
	    "plugged, not charging" : "unplugged", icl * 50u, vayu_display_is_off() ? "off" : "on", cpu,
	    psci_idle_resets_total());
	sum_ma = sum_mv = sum_mw = 0;
	n = 0;
}

static bool
charger_read(bool *plugged, int *status)
{
	uint8_t usbin, chgr;

	if (!hakios_spmi_peek(CHARGER_USBIN_ID, 0x10, &usbin) || !hakios_spmi_peek(CHARGER_CHGR_ID, 0x06, &chgr)) {
		return false;
	}
	*plugged = (usbin & 0x10) != 0;
	*status = chgr & 0x07;
	return true;
}

static void battery_health_sample(void);

static void
battery_poll(void)
{
	struct loader_battery sample;

	if (!battery_snapshot(&sample) || sample.magic != LOADER_BATTERY_MAGIC ||
	    sample.version != LOADER_BATTERY_VERSION || sample.size < sizeof(sample) ||
	    !(sample.flags & LOADER_BATTERY_VALID) || sample.soc_percent < 0 || sample.soc_percent > 100) {
		battery_failures++;
		return;
	}
	battery_soc_percent = sample.soc_percent;
	battery_voltage_mv = (sample.flags & LOADER_BATTERY_VOLTAGE_VALID) ? sample.voltage_mv : -1;
	battery_current_ma = sample.current_ma;
	battery_temperature_c = sample.temperature_c;
	battery_loader_temperature_update(sample.sequence, sample.temperature_c);
	battery_present = (sample.flags & LOADER_BATTERY_PRESENT) != 0;
	battery_charger_present = (sample.flags & LOADER_BATTERY_CHARGER_PRESENT) != 0;
	battery_charging = (sample.flags & LOADER_BATTERY_CHARGING) != 0;
	battery_soc_estimated = (sample.flags & LOADER_BATTERY_SOC_ESTIMATED) != 0;
	battery_charger_action = (int)sample.charger_action;
	{
		bool plugged;
		int status, now;
		static const char *const names[8] = { "inhibited", "trickle", "pre-charge", "full-on", "taper", "terminated (full)",
			                              "paused", "disabled" };

		if (charger_read(&plugged, &status)) {
			now = (plugged ? 0x10 : 0) | status;
			if (now != charger_live) {
				printf("battery: charger now %s, %s (PM8150B USBIN %s, CHARGER_STATUS_1 %d)%s\n",
				    plugged ? "PLUGGED IN" : "UNPLUGGED", names[status], plugged ? "plug-in" : "no plug-in", status,
				    charger_live < 0 ? " (first read)" : "");
				charger_live = now;
			}
			battery_charger_present = plugged;
			battery_charging = plugged && status >= 1 && status <= 4;
		}
	}
	{
		static int said_percent = -1;
		static unsigned said_fg;
		struct fg_live f;

		fg_read(&f);
		if (f.soc_ok) {
			if (f.percent != said_percent) {
				printf("battery: fuel gauge %d%% (raw %d/255)%s\n", f.percent, f.raw_soc, said_percent < 0 ? " (first read)" : "");
				said_percent = f.percent;
			}
			sample.soc_percent = f.percent;
			battery_soc_percent = f.percent;
			battery_soc_estimated = 0;
		}
		if (f.voltage_ok) {
			sample.voltage_mv = f.voltage_mv;
			sample.flags |= LOADER_BATTERY_VOLTAGE_VALID;
			battery_voltage_mv = f.voltage_mv;
		}
		if (f.current_ok) {
			sample.current_ma = -f.current_ma;      /* (the gauge: discharge > 0; iOS: charge > 0) */
			battery_current_ma = -f.current_ma;
		}
		if (f.temperature_ok) {
			sample.temperature_c = f.temperature_c;
			battery_temperature_update(f.temperature_c);
		}
		if (said_fg % 120 == 0) {
			charger_limits();               /* (said when it changes; looked at once a minute) */
		}
		charger_dump();                         /* (battery_charger_dump=S: every S s) */
		power_log(&f);                          /* (battery_log_s=N: every N s) */
		if (said_fg++ % 120 == 0) {                      /* (once a minute) */
			printf("battery: live: %s%d%%, %s%d mV, gauge current %s%d mA (raw sign), %s%d C (%s, rradc %#x raw, subtype %d); charger %s\n",
			    f.soc_ok ? "" : "?", f.percent, f.voltage_ok ? "" : "?", f.voltage_mv, f.current_ok ? "" : "?", f.current_ma,
			    f.temperature_ok ? "" : "?", f.temperature_c, f.temperature_from ? f.temperature_from : "none",
			    f.temperature_raw, rradc_subtype, battery_charging ? "charging" : battery_charger_present ?
			    "plugged, not charging" : "unplugged");
		}
	}
	battery_updates++;
	battery_health_sample();
	{
		/* to iOS when what it shows changes (the charger, the percent), else every 5 s: polled every 0.5 s */
		static int last_key = -1;
		static unsigned since;
		int key = (battery_charger_present ? 0x1000 : 0) | (battery_charging ? 0x800 : 0) | sample.soc_percent;

		if (key == last_key && ++since < 10) {
			return;
		}
		last_key = key;
		since = 0;
	}
	if (battery_ios) {
		struct hakios_battery_state st = { 0 };

		st.size = sizeof(st);
		st.percent_hundredths = sample.soc_percent * 100;
		st.voltage_uv = (sample.flags & LOADER_BATTERY_VOLTAGE_VALID) ? sample.voltage_mv * 1000 : 0;
		st.current_ua = sample.current_ma * 1000;
		st.temperature_hundredths = sample.temperature_c * 100;
		st.present = battery_present;
		st.external = battery_charger_present;
		if (battery_charging) {
			st.status = 1;
		} else if (battery_charger_present && (sample.soc_percent == 100 || (charger_live & 0x0f) == 5)) {
			st.status = 4;
		} else if (battery_charger_present) {
			st.status = 3;
		} else {
			st.status = 2;
		}
		HakiosBatteryReport(&st, sizeof(st));
	}
}

/*
 * What the audio DSP's battery manager says (bsd/dev/hakios.adsp.c, with adsp=1 unless battmgr=0):
 * the values that Android shows, from where Android takes them. They are kept here for the sysctls
 * and passed on to the power source that iOS reads (iokit/Kernel/hakios.battery.cpp). The loader's
 * own reading goes there too unless battery_ios=0.
 */
static int battery_full_uah, battery_design_uah, battery_cycles, battery_source_dsp;

SYSCTL_INT(_kern_hakios, OID_AUTO, battery_full_uah, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_full_uah, 0, "the battery's full charge as the fuel gauge has learnt it, in uAh (0 if unknown)");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_design_uah, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_design_uah, 0, "the battery's charge as designed, in uAh (0 if unknown)");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_cycles, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_cycles, 0, "the battery's charge cycles (0 if unknown)");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_from_dsp, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_source_dsp, 0, "1 when the values come from the audio DSP's battery manager");

/*
 * vayu_battery_health=1 (default 0): what the pack has been through, from the two readings this driver already
 * takes -- read only, no register written, no charge parameter changed. The gauge's own cycle counter and its
 * full-charge capacity live in its SRAM parameters, reached through the gauge's command interface, which is not
 * in this tree; so both are estimated instead:
 *
 *   charge    |current| integrated over the poll period, in mA.ms (what went in and came out)
 *   cycles    that charge divided by twice the design capacity (one cycle = a full charge and a full discharge)
 *   capacity  the charge measured between two states of charge at least 5 points apart, scaled to 100 -- the
 *             pack's usable capacity as this run has watched it, in mAh
 *
 * The design capacity is the DSP's when it gave one (battery_design_uah, adsp=1), else vayu_battery_design_mah=N.
 * With neither, the charge is published and the cycles stay 0: a cycle count from a capacity this driver invented
 * would be a number, not a measurement. Nothing here publishes to iOS or changes what the driver reports.
 */
static uint32_t battery_health;         /* vayu_battery_health=1: the estimator below runs */
static uint32_t battery_design_mah;     /* vayu_battery_design_mah=N: the pack's design capacity when the DSP has none */
static uint64_t health_mams;            /* the charge in and out, in mA.ms */
static uint64_t health_since;           /* mach_absolute_time() of the last sample (0: none yet) */
static int health_charge_mah, health_cycles_milli, health_capacity_mah;
static int health_anchor_soc = -1, health_anchor_mah;

SYSCTL_INT(_kern_hakios, OID_AUTO, battery_health_charge_mah, CTLFLAG_RD | CTLFLAG_LOCKED,
    &health_charge_mah, 0, "vayu_battery_health: the charge that went in and out this run, in mAh");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_health_cycles_milli, CTLFLAG_RD | CTLFLAG_LOCKED,
    &health_cycles_milli, 0, "vayu_battery_health: equivalent full cycles this run, thousandths (0: no design capacity)");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_health_capacity_mah, CTLFLAG_RD | CTLFLAG_LOCKED,
    &health_capacity_mah, 0, "vayu_battery_health: the pack's capacity as this run measured it, in mAh (0: not yet)");

static int
health_design_mah(void)
{
	if (battery_design_uah > 0) {
		return battery_design_uah / 1000;
	}
	return (int)battery_design_mah;
}

static void
battery_health_sample(void)
{
	static uint64_t next_log, every_log;
	uint64_t now = mach_absolute_time(), delta_ns = 0;
	int design, current;

	if (battery_health == 0) {
		return;                         /* (the base's poll: not one extra read) */
	}
	if (health_since != 0 && now > health_since) {
		absolutetime_to_nanoseconds(now - health_since, &delta_ns);
		if (delta_ns <= 60ULL * NSEC_PER_SEC) {
			current = battery_current_ma < 0 ? -battery_current_ma : battery_current_ma;
			health_mams += (uint64_t)current * (delta_ns / NSEC_PER_MSEC);
		}
	}
	health_since = now;
	health_charge_mah = (int)(health_mams / 3600000ULL);            /* mA.ms -> mAh */
	design = health_design_mah();
	if (design > 0) {
		health_cycles_milli = (int)((health_mams * 1000ULL) / (3600000ULL * 2ULL * (uint64_t)design));
	}
	if (battery_soc_percent >= 0) {
		if (health_anchor_soc < 0) {
			health_anchor_soc = battery_soc_percent;
			health_anchor_mah = health_charge_mah;
		} else {
			int dropped = health_anchor_soc - battery_soc_percent, moved = health_charge_mah - health_anchor_mah;

			if (dropped >= 5 && moved > 0) {
				health_capacity_mah = (int)((int64_t)moved * 100 / dropped);
				printf("battery: health: %d mAh between %d%% and %d%% -> the pack's capacity %d mAh, %d.%03d cycles "
				    "(vayu_battery_health)\n", moved, health_anchor_soc, battery_soc_percent, health_capacity_mah,
				    health_cycles_milli / 1000, health_cycles_milli % 1000);
				health_anchor_soc = battery_soc_percent;
				health_anchor_mah = health_charge_mah;
			} else if (dropped < 0) {
				health_anchor_soc = battery_soc_percent;       /* (a rise re-anchors: only a discharge measures) */
				health_anchor_mah = health_charge_mah;
			}
		}
		if (every_log == 0) {
			nanoseconds_to_absolutetime(60ULL * NSEC_PER_SEC, &every_log);
		}
		if (next_log == 0 || now >= next_log) {
			next_log = now + every_log;
			printf("battery: health: SOC %d%% (anchor %d%%), charge %d mAh (%llu mA.ms), "
			    "cycles %d.%03d, capacity %d mAh, design %d mAh (vayu_battery_health=1)\n",
			    battery_soc_percent, health_anchor_soc, health_charge_mah,
			    (unsigned long long)health_mams, health_cycles_milli / 1000,
			    health_cycles_milli % 1000, health_capacity_mah, design);
		}
	}
}

void
hakios_battery_report(const struct hakios_battery_state *b)
{
	int percent = (b->percent_hundredths + 50) / 100;

	battery_soc_percent = percent < 0 ? 0 : percent > 100 ? 100 : percent;
	battery_voltage_mv = b->voltage_uv / 1000;
	battery_current_ma = b->current_ua / 1000;
	/* (rounded in 64 bits: the DSP's value near INT32_MAX plus 50 would overflow, and a hot battery read as cold) */
	battery_temperature_update((int)(((int64_t)b->temperature_hundredths + 50) / 100));
	battery_present = b->present != 0;
	battery_charger_present = b->external != 0;
	battery_charging = b->status == 1;      /* POWER_SUPPLY_STATUS_CHARGING */
	battery_soc_estimated = 0;
	battery_charger_action = b->status;
	if (b->full_uah > 0) {
		battery_full_uah = b->full_uah;
	}
	if (b->design_uah > 0) {
		battery_design_uah = b->design_uah;
	}
	if (b->cycles > 0) {
		battery_cycles = b->cycles;
	}
	battery_source_dsp = 1;
	battery_updates++;
	battery_health_sample();
	HakiosBatteryReport(b, sizeof(*b));
}

/*
 * vayu_battery_health=1 (default 0): the cycle count and the pack's capacity, estimated read-only from the
 * current and the state of charge this driver already reports (see the section above the sysctls); the
 * gauge's own counter is in its SRAM parameters, which this tree has no interface to. vayu_battery_design_mah=N
 * supplies the design capacity when the DSP has none.
 * vayu_charge=1 (default 0; from snatch e777381, after Akhdaa/hakios-xiaomi-munch's SMB5 sequence): keep the
 * PM8150B charging. Every 10 s: pet the SMB5 watchdog (MISC BARK_BITE_WDOG_PET_REG 0x1643 bit 0, as smb5-lib.c
 * does); and, only while a cable is in (USBIN_INT_RT_STS 0x1310 bit 4) and APSD says CDP or DCP
 * (APSD_RESULT_STATUS_REG 0x1308 bits 2, 3), raise -- never lower -- the input limit to 1500 mA
 * (USBIN_CURRENT_LIMIT_CFG_REG 0x1370, 50 mA steps) in the high-current mode smblib_icl_override
 * SW_OVERRIDE_HC_MODE sets (USBIN_ICL_OPTIONS_REG 0x1366 USBIN_MODE_CHG_BIT 1, CMD_ICL_OVERRIDE_REG 0x1342
 * ICL_OVERRIDE_BIT 0, USBIN_LOAD_CFG_REG 0x1365 ICL_OVERRIDE_AFTER_APSD_BIT 1) and the fast-charge current to
 * 1800 mA (CHGR_FAST_CHARGE_CURRENT_CFG_REG 0x1061, 50 mA steps). A computer's port (SDP): the watchdog only.
 * The registers checked against msm-4.14 smb5-reg.h and smb5-lib.c. Writes only through channels this system owns
 * (hakios_spmi_update: read, write and read back under the arbiter's lock); one failure and nothing more is
 * written this run. Needs buttons=1 (the buttons' driver maps the arbiter). Nothing else is touched.
 */
#define CHARGE_MISC_ID          0x216           /* slave 2, peripheral 0x16 */
#define CHARGE_ICL_MA           1500
#define CHARGE_FCC_MA           1800
#define CHARGE_APSD_CDP         (1u << 2)
#define CHARGE_APSD_DCP         (1u << 3)
#define CHARGE_USBIN_PLUGIN     (1u << 4)

static bool charge_broken, charge_seen, charge_read_failed, charge_owner_known, charge_owner;
static uint8_t charge_input, charge_apsd, charge_state;

/*
 * One register of the charger, read, written and read back under the arbiter's lock (hakios_spmi_update), said when
 * it changed. A failure stops the caller's writes for the rest of the run (*broken), because a channel that answers
 * once and then does not is not a channel to keep writing limits through.
 */
static bool
charger_put(bool *broken, const char *tag, uint16_t id, uint8_t reg, uint8_t mask, uint8_t value, const char *what)
{
	uint8_t before = 0, after = 0;
	bool written = false;

	if (!hakios_spmi_update(id, reg, mask, value, &before, &after, &written)) {
		printf("%s: %s (%#x) not written: no more writes this run\n", tag, what, (id << 8 | reg) & 0xffff);
		*broken = true;
		return false;
	}
	if (written) {
		printf("%s: %s (%#x): %#x -> %#x\n", tag, what, (id << 8 | reg) & 0xffff, before, after);
	}
	return true;
}

static bool
charge_put(uint16_t id, uint8_t reg, uint8_t mask, uint8_t value, const char *what)
{
	return charger_put(&charge_broken, "vayu-charge", id, reg, mask, value, what);
}

static void
charge_poll(void)
{
	uint8_t input, apsd, state, icl, fcc;
	bool owner;

	if (charge_broken) {
		return;
	}
	owner = hakios_spmi_owned(CHARGE_MISC_ID) && hakios_spmi_owned(CHARGER_USBIN_ID) &&
	    hakios_spmi_owned(CHARGER_CHGR_ID);
	if (!charge_owner_known || owner != charge_owner) {
		printf("vayu-charge: the charger's channels (MISC, USBIN, CHGR) %s\n", owner ? "are this system's" :
		    "are not all this system's (or the arbiter is not mapped: buttons=1): nothing written");
		charge_owner_known = true;
		charge_owner = owner;
	}
	if (!owner || !charge_put(CHARGE_MISC_ID, 0x43, 0, 0x01, "charger watchdog pet")) {
		return;
	}
	if (!hakios_spmi_peek(CHARGER_USBIN_ID, 0x10, &input) || !hakios_spmi_peek(CHARGER_USBIN_ID, 0x08, &apsd) ||
	    !hakios_spmi_peek(CHARGER_CHGR_ID, 0x06, &state)) {
		if (!charge_read_failed) {
			printf("vayu-charge: USBIN/APSD/CHGR not read: no limits changed this time\n");
		}
		charge_read_failed = true;
		return;
	}
	charge_read_failed = false;
	if (!charge_seen || input != charge_input || apsd != charge_apsd || state != charge_state) {
		printf("vayu-charge: USBIN_INT_RT_STS 0x1310 %#x, APSD 0x1308 %#x (%s), BATTERY_CHARGER_STATUS_1 0x1006 %#x\n",
		    input, apsd, (apsd & CHARGE_APSD_DCP) ? "DCP" : (apsd & CHARGE_APSD_CDP) ? "CDP" : "not CDP/DCP", state);
		charge_seen = true;
		charge_input = input;
		charge_apsd = apsd;
		charge_state = state;
	}
	if (!(input & CHARGE_USBIN_PLUGIN) || !(apsd & (CHARGE_APSD_CDP | CHARGE_APSD_DCP))) {
		return;
	}
	if (hakios_spmi_peek(CHARGER_USBIN_ID, 0x70, &icl) && icl < CHARGE_ICL_MA / 50 &&
	    (!charge_put(CHARGER_USBIN_ID, 0x70, 0xff, CHARGE_ICL_MA / 50, "USB input current limit") ||
	    !charge_put(CHARGER_USBIN_ID, 0x66, 0x01, 0x01, "USBIN_ICL_OPTIONS high-current mode") ||
	    !charge_put(CHARGER_USBIN_ID, 0x42, 0x01, 0x00, "CMD_ICL_OVERRIDE off") ||
	    !charge_put(CHARGER_USBIN_ID, 0x65, 0x10, 0x10, "ICL_OVERRIDE_AFTER_APSD"))) {
		return;
	}
	if (hakios_spmi_peek(CHARGER_CHGR_ID, 0x61, &fcc) && fcc < CHARGE_FCC_MA / 50) {
		(void)charge_put(CHARGER_CHGR_ID, 0x61, 0xff, CHARGE_FCC_MA / 50, "fast-charge current");
	}
}

static void
charge_thread(__unused void *parameter, __unused wait_result_t result)
{
	for (;;) {
		charge_poll();
		delay_for_interval(10, NSEC_PER_SEC);
	}
}

static void
charge_init(void)
{
	uint32_t enabled = 0;
	thread_t thread;

	if (vayu_chg_requested) {
		printf("vayu-charge: vayu_chg_enable=1 owns the charger's registers: vayu_charge is not started\n");
		return;
	}
	if (!PE_parse_boot_argn("vayu_charge", &enabled, sizeof(enabled)) || enabled == 0) {
		return;
	}
	if (enabled != 1) {
		printf("vayu-charge: vayu_charge=%u: only 1 turns it on; off\n", enabled);
		return;
	}
	printf("vayu-charge: vayu_charge=1: the PM8150B charger watchdog petted every 10 s; with CDP/DCP the input "
	    "limit raised to %u mA and the fast-charge current to %u mA (never lowered)\n", CHARGE_ICL_MA, CHARGE_FCC_MA);
	if (kernel_thread_start(charge_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

static void
battery_thread(__unused void *parameter, __unused wait_result_t result)
{
	for (unsigned tick = 0;; tick++) {
		battery_poll();
		if (tick % 120 == 0) {
			printf("battery: SOC=%d%%%s, V=%d mV, I=%d mA, T=%d C, battery=%d charger=%d charging=%d "
			    "action=%d (%llu reads, %llu failed)\n", battery_soc_percent,
			    battery_soc_estimated ? " (voltage estimate)" : "", battery_voltage_mv,
			    battery_current_ma, battery_temperature_c, battery_present, battery_charger_present,
			    battery_charging, battery_charger_action, battery_updates, battery_failures);
		}
		delay_for_interval(500, NSEC_PER_MSEC);       /* (0.5 s: a cable out shows within half a second) */
	}
}

void
hakios_battery_init(void)
{
	uint32_t enabled = 0;
	uint64_t shared_pa = 0;
	vm_offset_t page;
	thread_t thread;

	vayu_chg_init();                        /* vayu_chg_enable=1: the charger's input limit (default 0: nothing) */
	charge_init();
	if (PE_parse_boot_argn("vayu_battery_health", &battery_health, sizeof(battery_health)) && battery_health != 0) {
		PE_parse_boot_argn("vayu_battery_design_mah", &battery_design_mah, sizeof(battery_design_mah));
		battery_design_mah = battery_design_mah > 20000 ? 20000 : battery_design_mah;
		printf("battery: vayu_battery_health=1: cycles and capacity estimated from the current and the state of "
		    "charge, read only; design capacity %d mAh\n", health_design_mah());
	}
	if (!PE_parse_boot_argn("battery", &enabled, sizeof(enabled)) || !enabled) return;
	PE_parse_boot_argn("battery_ios", &battery_ios, sizeof(battery_ios));
	if (PE_parse_boot_argn("battery_charger_dump", &charger_dump_secs, sizeof(charger_dump_secs)) &&
	    charger_dump_secs != 0 && charger_dump_secs < 30) {
		charger_dump_secs = 30;
	}
	if (PE_parse_boot_argn("battery_log_s", &power_log_secs, sizeof(power_log_secs)) && power_log_secs != 0) {
		power_log_secs = power_log_secs < 10 ? 10 : power_log_secs > 3600 ? 3600 : power_log_secs;
	}
	if (!PE_parse_boot_argn("battery_shared_pa", &shared_pa, sizeof(shared_pa)) || shared_pa == 0) {
		printf("battery: xnuloader did not provide battery_shared_pa\n");
		return;
	}
	page = ml_io_map((vm_offset_t)(shared_pa & ~(LOADER_PAGE_SIZE - 1)), LOADER_PAGE_SIZE);
	shared_battery = (volatile struct loader_battery *)(page + (shared_pa & (LOADER_PAGE_SIZE - 1)));
	if (shared_battery->magic != LOADER_BATTERY_MAGIC || shared_battery->version != LOADER_BATTERY_VERSION ||
	    shared_battery->size < sizeof(struct loader_battery)) {
		printf("battery: bad xnuloader cache at %#llx (magic %#llx version %u size %u)\n", shared_pa,
		    shared_battery->magic, shared_battery->version, shared_battery->size);
		return;
	}
	printf("battery: Qualcomm UEFI cache at pa %#llx; polling every 0.5 s, the charger and the fuel gauge read live from the PM8150B\n", shared_pa);
	if (kernel_thread_start(battery_thread, NULL, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
