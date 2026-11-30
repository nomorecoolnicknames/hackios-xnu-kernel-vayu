/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 *
 * :146-166, :739-770), the temperature guard (:88-127), the fuel gauge (:230-281), the charger limits (:282-319), the
 * register dump (:320-372), the power line (:373-426), the charger read (:427-438) and the poll (:440-560). Not ported:
 * the charger writes of vayu_charge (:602-703; this tree has no write path to the PMIC) and the audio DSP's battery
 * manager (hakios.adsp.c, which has no 12377 port yet). Both are explained at the end of the header below.
 */
/*
 * VAYU (POCO X3 Pro, SM8150): the phone's battery, as far as this kernel can see it without owning the charger.
 *
 * Boot arguments (all off by default: without them nothing here is mapped, read or written, and the kernel behaves as
 * it does without this file):
 *   vayu_battery27=1        the whole driver runs (0 or no argument: it returns at once and the kernel is the base's).
 *                           A VAYU_HOOK of sys/vayu_12377_abi.h, so it also needs vayu27=1: without that no hook runs.
 *   vayu_battery27_log_s=N  one "power:" line every N seconds (10..3600; 0 or none: no line)
 *   vayu_battery27_dump_s=S the charger's and the gauge's registers, all 256 of each, every S seconds (30 or more;
 *                           0 or none: no dump)
 *
 * Two sources, both read only:
 *   - the loader's cache. Qualcomm's charger stack stays a UEFI client of the loader's core 0 while XNU runs, so only
 *     the loader may call it: xnuloader polls it and publishes struct loader_battery (xnuloader/loader.c:1285-1326,
 *     charger_poll() :1519-1600) and passes its physical address as battery_shared_pa= when the payload's command line
 *     said battery=1 (loader.c:5381, 5627-5643). This kernel maps that page and reads the last snapshot.
 *   - the PM8150B's charger and fuel gauge (SPMI slave 2), read live through hakios_spmi_peek() of bsd/dev/vayu_spmi.c:
 *     the loader's snapshot with loader_charger=0 is the boot's and stops changing, and a "charging" that stays after
 *     the cable comes out is what the 8796 line's tester found on 2026-10-24.
 *
 * The readings go to kern.hakios.battery_* (sysctl, read only) and, every time what iOS shows changes, to the power
 * source that iOS reads: HakiosBatteryReport() of iokit/Kernel/arm/SweetBattery.cpp.
 *
 * Nothing here writes a PMIC register. Every register read goes through hakios_spmi_peek(), whose only write is the
 * observer channel's command word that asks the arbiter for the read (bsd/dev/vayu_spmi.c:27-31). No charger limit, no
 * watchdog, no JEITA state, no GPIO and no flash are touched: the charger remains UEFI's, as the hardware rules demand.
 *
 * What is not here, and why:
 *   - vayu_charge: the 8796 line let the kernel pet the SMB5 watchdog and raise FCC/USB ICL. That needs a write path
 *     (hakios_spmi_update()/hakios_spmi_owned() of the 8796 buttons driver) which 12377 does not have: this tree's
 *     SPMI arbiter port (bsd/dev/vayu_spmi.c) exposes reads only. The loader does the same job from firmware context
 *     when its own command line says vayu_charge=1 (xnuloader/loader.c:1332-1353, 1497-1514).
 *   - the DSP's values (full/design uAh, the cycles, the port's type and the adapter's own volts and amps): they come
 *     from the audio DSP's battery manager, which has no 12377 port. The iOS side keeps publishing the design capacity
 *     it already has (SweetBattery.cpp's BATTERY_DESIGN_MAH) instead of a guess.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <sys/hakios.input.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/vayu_12377_abi.h>
#include <sys/vayu_cpufreq.h>
#include <sys/vayu_display_power.h>
#include <sys/vayu_dma_compat.h>
#include <sys/vayu_loader.h>
#include <sys/vayu_mdp.h>
#include <sys/vayu_spmi.h>
#include <vm/memory_types.h>           /* VM_WIMG_WCOMB: the loader's page is RAM, mapped Normal NC (vayu_ufs.c) */

extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);

/* (the console reaches the loader's log already, sweet_log_append; with interrupts off -- a quiesce -- no console) */
static void
tell(const char *format, ...) __printflike(1, 2);

static void
tell(const char *format, ...)
{
	char line[320];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	if (ml_get_interrupts_enabled()) {
		printf("%s", line);
	} else {
		loader_log_line(line);
	}
}

/* ---------------------------------------------------------------------------------------------------------------
 * The loader's cache: struct loader_battery of xnuloader/loader.c:1288-1300 -- same magic, version and fields.
 */
#define LOADER_BATTERY_MAGIC            0x2154544142574452ULL   /* "RDWBATT!" (loader.c:1285) */
#define LOADER_BATTERY_VERSION          1
#define LOADER_BATTERY_VALID            (1u << 0)
#define LOADER_BATTERY_PRESENT          (1u << 1)
#define LOADER_BATTERY_CHARGER_PRESENT  (1u << 2)
#define LOADER_BATTERY_VOLTAGE_VALID    (1u << 3)
#define LOADER_BATTERY_CHARGING         (1u << 4)
#define LOADER_BATTERY_SOC_ESTIMATED    (1u << 5)
#define LOADER_PAGE_SIZE                0x4000UL        /* a 16K page (pexpert/pexpert/arm64/VAYU.h) */

struct loader_battery {
	uint64_t magic;
	uint32_t version, size;
	volatile uint32_t sequence;
	uint32_t flags;
	int32_t soc_percent, voltage_mv, current_ma, temperature_c;
	uint32_t charger_action, polls, failures, reserved;
};

/* The snapshot is copied under the loader's own sequence counter (it writes it odd, publishes, writes it even). */
#define LOADER_SNAPSHOT_TRIES           4

static volatile struct loader_battery *shared_battery;

/* ---------------------------------------------------------------------------------------------------------------
 * What is known now: for the sysctls and for the power source iOS reads
 */
static int battery_soc_percent = -1, battery_voltage_mv = -1, battery_current_ma;
static int battery_temperature_c = -273, battery_present, battery_charger_present;
static int battery_charging, battery_soc_estimated, battery_charger_action = -1;
static int battery_reads, battery_failures;

SYSCTL_NODE(_kern, OID_AUTO, hakios, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "vayu phone bits");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_soc, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_soc_percent, 0, "battery state of charge, 0..100 percent, or -1 if unknown");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_voltage_mv, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_voltage_mv, 0, "battery voltage in millivolts, or -1 if unknown");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_current_ma, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_current_ma, 0, "battery current in milliamps, more than 0 while the battery takes charge");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_temperature_c, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_temperature_c, 0, "battery temperature in degrees Celsius, or -273 if unknown");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_present, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_present, 0, "1 if the firmware or the gauge reports a battery");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_charger_present, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charger_present, 0, "1 while the PM8150B's USBIN says a cable is in");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_charging, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charging, 0, "1 while an attached charger charges a non-full battery");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_soc_estimated, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_soc_estimated, 0, "1 only when the charge had to be estimated from the voltage");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_charger_action, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charger_action, 0, "the last charger action the firmware answered, for diagnostics");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_reads, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_reads, 0, "how many polls have read a battery");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_failures, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_failures, 0, "how many polls found nothing to read");

/*
 * For a thermal guard (the 8796 line's torch, through hakios_battery_temperature()): a temperature counts only while a
 * live source keeps giving it (the gauge, or a loader snapshot whose sequence moves). None for 30 s and it is -273,
 * unknown. A snapshot that stops changing must not renew the guard.
 */
#define BATTERY_TEMPERATURE_MAX_AGE_NS  (30ULL * NSEC_PER_SEC)
#define BATTERY_TEMPERATURE_UNKNOWN     (-273)
#define BATTERY_TEMPERATURE_PUBLISHED   2500    /* what the power source publishes while it does not know (25 C) */

static LCK_GRP_DECLARE(battery_lock_group, "vayu-battery");
static LCK_SPIN_DECLARE(battery_temperature_lock, &battery_lock_group);
static uint64_t battery_temperature_at;
static int battery_guard_temperature = BATTERY_TEMPERATURE_UNKNOWN;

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

/* sys/hakios.input.h: the battery's temperature in C, -273 while it is not known */
int
hakios_battery_temperature(void)
{
	uint64_t age;
	int temperature;

	lck_spin_lock(&battery_temperature_lock);
	temperature = battery_guard_temperature;
	absolutetime_to_nanoseconds(mach_absolute_time() - battery_temperature_at, &age);
	lck_spin_unlock(&battery_temperature_lock);
	return temperature <= BATTERY_TEMPERATURE_UNKNOWN || age > BATTERY_TEMPERATURE_MAX_AGE_NS ?
	    BATTERY_TEMPERATURE_UNKNOWN : temperature;
}

/* The loader's last snapshot, whole; false while it is inside a publication that does not settle. */
static bool
battery_snapshot(struct loader_battery *out)
{
	uint32_t before, after;

	for (unsigned retry = 0; retry < LOADER_SNAPSHOT_TRIES; retry++) {
		before = shared_battery->sequence;
		if (before & 1) {
			continue;
		}
		__asm__ volatile ("dmb ishld" ::: "memory");
		memcpy(out, (const void *)(uintptr_t)shared_battery, sizeof(*out));
		__asm__ volatile ("dmb ishld" ::: "memory");
		after = shared_battery->sequence;
		if (before == after && !(after & 1)) {
			return true;
		}
	}
	return false;
}

/* ---------------------------------------------------------------------------------------------------------------
 * The charger as it is now, from the PM8150B (SPMI slave 2), not from the loader's sample.
 * Read only, as the vendor's smb5 driver reads them (msm-4.14 smb5-reg.h, smblib_get_prop_usb_present, smb5-lib.c):
 *   USBIN_INT_RT_STS          USBIN_BASE 0x1300 + 0x10, bit 4 = a cable is in
 *   BATTERY_CHARGER_STATUS_1  CHGR_BASE 0x1000 + 0x06, [2:0]: 1 trickle, 2 pre, 3 full-on, 4 taper = charging;
 *                             5 terminated = full; 0 inhibit, 6 pause, 7 disabled
 */
#define CHARGER_USBIN_ID                0x213           /* slave 2, peripheral 0x13 */
#define CHARGER_CHGR_ID                 0x210           /* slave 2, peripheral 0x10 */
#define CHARGER_STATUS_TERMINATED       5

static int charger_live = -1;                           /* -1 not read yet; else plugged << 4 | status */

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

/*
 * The fuel gauge as it is now (the PM8150B's FG gen4, qcom,fg in pm8150b.dtsi:383-420: BATT_SOC 0x4000, BATT_INFO
 * 0x4100), read only, as the vendor's fg-util.c reads it:
 *   monotonic SOC   BATT_SOC + 0x09, its shadow + 0x0a: equal, else read again; percent = raw x 100 / 255
 *                   (fg_get_msoc_raw, fg-util.c:880-900; FULL_SOC_RAW 255, fg-core.h:93-94)
 *   battery volts   BATT_INFO + 0xa0/0xa1, copy at 0xa6/0xa7: LSB first, x 122070 nV (fg-util.c:1034-1072)
 *   battery amps    BATT_INFO + 0xa2/0xa3, copy at 0xa8/0xa9: signed 16 bits x 488281 nA (fg-util.c:990-1030). The
 *                   gauge counts discharge as positive; iOS gets -raw. FACT, runs of 2026-10-25 with a charger on:
 *                   raw -61 mA at 3790 mV and +751 mA at 3660 mV -- the terminal voltage falls as the raw value rises
 *                   (about 0.15 ohm), so raw > 0 is discharge, as the vendor says.
 *   temperature     the gen4 gauge's ADC_RR (DT qcom,fg-rradc@4200; subtype 0x13 = FG_ADC_RR_PM8150B, vendor
 *                   qpnp-fg-gen4.c:38,5948) has BATT_TEMP at +0x88/0x89, MSB [1:0] (vayu-r-oss fg-reg.h:46-48). The
 *                   vendor itself reads the SRAM BATT_TEMP word (fg_gen4_get_battery_temp, qpnp-fg-gen4.c:742-760:
 *                   10 bits signed, 0.25 C a step), but this register is not in that format (run 064554: raw 0x23..0x25
 *                   would be 9 C on a phone whose SoC sensors read 41-48 C while charging). INFERENCE: 1 C a step,
 *                   signed 10 bits; no source states the unit, so the log keeps the raw value next to it. Used if it
 *                   reads -20..70 C; else gen3's BATT_INFO + 0x50/0x51 (11 bits of K/4, qpnp-fg-gen3.c:568-587) under
 *                   the same check; else the loader's boot reading stays.
 */
#define FG_SOC_ID                       0x240           /* slave 2, peripheral 0x40 */
#define FG_INFO_ID                      0x241           /* slave 2, peripheral 0x41 */
#define FG_RRADC_ID                     0x242           /* slave 2, peripheral 0x42 (qcom,fg-rradc@4200) */
#define FG_VOLTAGE_LSB_NV               122070ULL       /* fg-util.c:1034-1072 */
#define FG_CURRENT_LSB_NA               488281ULL       /* fg-util.c:990-1030 */
#define FG_ADC_RR_PM8150B               0x13            /* qpnp-fg-gen4.c:38,5948 */
#define FG_TEMPERATURE_MIN              (-20)
#define FG_TEMPERATURE_MAX              70
#define FG_VOLTAGE_MIN_MV               2500
#define FG_VOLTAGE_MAX_MV               5000

struct fg_live {
	int percent, raw_soc, voltage_mv, current_ma, temperature_c;
	bool soc_ok, voltage_ok, current_ok, temperature_ok;
	int temperature_raw;                            /* the ADC_RR word as read (-1: not read) */
	const char *temperature_from;                   /* "rradc", "gen3" or NULL */
};

static int rradc_subtype = -1;                          /* the ADC_RR peripheral's subtype, read once */

/* A gauge word and its copy (fg-util.c's *_lsb / *_hi pairs): two equal reads, else again. */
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
		if (hakios_spmi_peek(FG_SOC_ID, 0x09, &soc[0]) && hakios_spmi_peek(FG_SOC_ID, 0x0a, &soc[1]) &&
		    soc[0] == soc[1]) {
			f->raw_soc = soc[0];
			f->percent = (soc[0] * 100 + 127) / 255;
			f->soc_ok = true;
		}
	}
	if (fg_pair(FG_INFO_ID, 0xa0, 0xa6, &v)) {
		f->voltage_mv = (int)((uint64_t)v * FG_VOLTAGE_LSB_NV / 1000000);
		f->voltage_ok = f->voltage_mv > FG_VOLTAGE_MIN_MV && f->voltage_mv < FG_VOLTAGE_MAX_MV;
	}
	if (fg_pair(FG_INFO_ID, 0xa2, 0xa8, &v)) {
		f->current_ma = (int)((int64_t)(int16_t)v * FG_CURRENT_LSB_NA / 1000000);
		f->current_ok = true;
	}
	f->temperature_raw = -1;
	if (rradc_subtype < 0 && hakios_spmi_peek(FG_RRADC_ID, 0x05, &t[0])) {
		rradc_subtype = t[0];
	}
	if (rradc_subtype == FG_ADC_RR_PM8150B && hakios_spmi_peek(FG_RRADC_ID, 0x88, &t[0]) &&
	    hakios_spmi_peek(FG_RRADC_ID, 0x89, &t[1])) {
		int raw = (t[1] & 0x03) << 8 | t[0];

		f->temperature_raw = raw;
		f->temperature_c = raw >= 0x200 ? raw - 0x400 : raw;     /* (1 C a step: see above) */
		f->temperature_ok = f->temperature_c >= FG_TEMPERATURE_MIN && f->temperature_c <= FG_TEMPERATURE_MAX &&
		    raw != 0;
		f->temperature_from = f->temperature_ok ? "rradc" : NULL;
	}
	if (!f->temperature_ok && hakios_spmi_peek(FG_INFO_ID, 0x50, &t[0]) &&
	    hakios_spmi_peek(FG_INFO_ID, 0x51, &t[1])) {
		int kelvin = ((((t[1] & 0x07) << 8) | t[0]) + 2) / 4;

		f->temperature_c = kelvin - 273;
		f->temperature_ok = f->temperature_c >= FG_TEMPERATURE_MIN && f->temperature_c <= FG_TEMPERATURE_MAX &&
		    kelvin != 0;
		f->temperature_from = f->temperature_ok ? "gen3" : NULL;
	}
}

/*
 * The charger's limits as UEFI left them, read only -- the line that says whether the input limit is the one the
 * charger negotiated (run 064554 on the 8796 line: +750 mA discharge while "charging", the battery falling overnight).
 * PM8150B SMB5, scales from qpnp-smb5.c smb5_pm8150b_params, 50 mA a step: FCC CHGR 0x61; USB ICL USBIN 0x70; ICL
 * options USBIN 0x66 (bit 0 USBIN_MODE_CHG = high-current mode, bit 1 USB51 = 500 mA rather than 100, bit 2 USB 3.0);
 * APSD result USBIN 0x08 (bit 0 SDP, 2 CDP, 3 DCP, 4 float, 5 QC2, 6 QC3).
 */
static void
charger_limits(void)
{
	static const struct { uint16_t id; uint8_t reg; } regs[] = {
		{ CHARGER_CHGR_ID, 0x61 }, { CHARGER_USBIN_ID, 0x70 },
		{ CHARGER_USBIN_ID, 0x66 }, { CHARGER_USBIN_ID, 0x08 },
	};
	static char said[160];
	char line[160];
	uint8_t v[sizeof(regs) / sizeof(regs[0])];

	for (unsigned i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
		if (!hakios_spmi_peek(regs[i].id, regs[i].reg, &v[i])) {
			return;
		}
	}
	snprintf(line, sizeof(line), "FCC %u mA, USB ICL %u mA, ICL options %#x, APSD %#x", v[0] * 50u, v[1] * 50u,
	    v[2], v[3]);
	if (strcmp(line, said) != 0) {
		tell("VAYU BATTERY: charger limits (read only): %s\n", line);
		strlcpy(said, line, sizeof(said));
	}
}

/*
 * vayu_battery27_dump_s=S (default 0: off): at the first poll and then every S seconds (30 or more), the registers of
 * the PM8150B's CHGR 0x1000, USBIN 0x1300 and of the gauge's BATT_SOC 0x4000, BATT_INFO 0x4100 and ADC_RR 0x4200, all
 * 256 of each, as they are: hex lines "VAYU BATTERY: dump 0x213 70: ...", "--" where a read fails, a peripheral with
 * nothing readable left out. Read only, through hakios_spmi_peek(), and nothing decoded: the same port under Android,
 * dumped the same way, says what Android sets that UEFI did not. The five peripherals are the ones this driver already
 * reads, because the arbiter's channel table is shared by every driver of this kernel and holds 16 entries
 * (bsd/dev/vayu_spmi.c:PEEK_KEPT); the 8796 line also dumped DCDC 0x1100 and TYPEC 0x1500, which this port reads for
 * nothing else.
 */
static uint32_t battery_dump_secs;

static void
charger_dump(void)
{
	static const uint16_t ids[] = { CHARGER_CHGR_ID, CHARGER_USBIN_ID, FG_SOC_ID, FG_INFO_ID, FG_RRADC_ID };
	static uint64_t next;
	uint64_t now = mach_absolute_time(), every;

	if (battery_dump_secs == 0 || (next != 0 && now < next)) {
		return;
	}
	nanoseconds_to_absolutetime((uint64_t)battery_dump_secs * NSEC_PER_SEC, &every);
	next = now + every;
	tell("VAYU BATTERY: dump (read only, vayu_battery27_dump_s=%u): PM8150B 0x10 CHGR, 0x13 USBIN, the gauge's "
	    "0x40 BATT_SOC, 0x41 BATT_INFO, 0x42 ADC_RR\n", battery_dump_secs);
	for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
		for (unsigned row = 0; row < 256; row += 16) {
			char line[96];
			int at = snprintf(line, sizeof(line), "VAYU BATTERY: dump %#x %02x:", ids[i], row);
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
				tell("%s\n", line);
			}
		}
	}
}

/*
 * vayu_battery27_log_s=N (default 0: off; 10..3600): one line every N seconds for comparing runs, from the gauge
 * samples of the 0.5 s poll (only those that read):
 *   "VAYU BATTERY: power: 60 s: battery -152 mA avg (-190..-98), 3957 mV, -601 mW, 62 %, 31 C; charger charging,
 *    USB ICL 500 mA; display on; cpu 1785/2419/2956 MHz"
 * The current has iOS's sign (into the battery > 0; the gauge counts discharge as positive, see above), the power is
 * V x I of the same samples; "display" is iOS's display power (vayu_display_power.c), the MHz the rows the cpufreq
 * driver wants now ("-" while it does not run). Read only, like everything here.
 */
static uint32_t battery_log_secs;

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

	if (battery_log_secs == 0) {
		return;
	}
	if (every == 0) {
		nanoseconds_to_absolutetime((uint64_t)battery_log_secs * NSEC_PER_SEC, &every);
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
	(void)hakios_spmi_peek(CHARGER_USBIN_ID, 0x70, &icl);    /* (USB ICL, 50 mA a step: charger_limits()) */
	if (n == 0) {
		tell("VAYU BATTERY: power: %u s: no gauge sample read; %d %%; charger %s; display %s; cpu %s\n",
		    battery_log_secs, battery_soc_percent, battery_charging ? "charging" : battery_charger_present ?
		    "plugged, not charging" : "unplugged", vayu_display_is_off() ? "off" : "on", cpu);
		return;
	}
	tell("VAYU BATTERY: power: %u s: battery %lld mA avg (%d..%d), %lld mV, %lld mW, %d %%, %d C; charger %s, "
	    "USB ICL %u mA; display %s; cpu %s\n", battery_log_secs, sum_ma / n, min_ma, max_ma, sum_mv / n, sum_mw / n,
	    battery_soc_percent, battery_temperature_c, battery_charging ? "charging" : battery_charger_present ?
	    "plugged, not charging" : "unplugged", icl * 50u, vayu_display_is_off() ? "off" : "on", cpu);
	sum_ma = sum_mv = sum_mw = 0;
	n = 0;
}

/* iokit/Kernel/arm/SweetBattery.cpp, an IOPMPowerSource: what iOS reads; the structure is sys/hakios.input.h's */
extern void HakiosBatteryReport(const void *state, unsigned size);

/*
 * One poll: the loader's last snapshot, then the PM8150B's charger and gauge over it (the live source wins), then the
 * log and the power source. Every value is read only.
 */
static void
battery_poll(void)
{
	struct loader_battery sample;
	struct fg_live f;
	bool plugged = false, charging = false, estimated = false, present = false, have = false;
	int soc = -1, voltage_mv = -1, current_ma = 0, temperature_c = BATTERY_TEMPERATURE_UNKNOWN;
	bool charger_read_ok;

	if (shared_battery != NULL && battery_snapshot(&sample) && sample.magic == LOADER_BATTERY_MAGIC &&
	    sample.version == LOADER_BATTERY_VERSION && sample.size >= sizeof(sample) &&
	    (sample.flags & LOADER_BATTERY_VALID) && sample.soc_percent >= 0 && sample.soc_percent <= 100) {
		have = true;
		soc = sample.soc_percent;
		voltage_mv = (sample.flags & LOADER_BATTERY_VOLTAGE_VALID) ? sample.voltage_mv : -1;
		current_ma = sample.current_ma;
		temperature_c = sample.temperature_c;
		battery_loader_temperature_update(sample.sequence, sample.temperature_c);
		present = (sample.flags & LOADER_BATTERY_PRESENT) != 0;
		plugged = (sample.flags & LOADER_BATTERY_CHARGER_PRESENT) != 0;
		charging = (sample.flags & LOADER_BATTERY_CHARGING) != 0;
		estimated = (sample.flags & LOADER_BATTERY_SOC_ESTIMATED) != 0;
		battery_charger_action = (int)sample.charger_action;
	}
	{
		int status = 0;

		charger_read_ok = charger_read(&plugged, &status);
		if (charger_read_ok) {
			int now = (plugged ? 0x10 : 0) | status;

			if (now != charger_live) {
				static const char *const names[8] = { "inhibited", "trickle", "pre-charge", "full-on",
					"taper", "terminated (full)", "paused", "disabled" };

				tell("VAYU BATTERY: charger now %s, %s (PM8150B USBIN %s, CHARGER_STATUS_1 %d)%s\n",
				    plugged ? "PLUGGED IN" : "UNPLUGGED", names[status],
				    plugged ? "plug-in" : "no plug-in", status,
				    charger_live < 0 ? " (first read)" : "");
				charger_live = now;
			}
			charging = plugged && status >= 1 && status <= 4;
		}
	}
	fg_read(&f);
	if (f.soc_ok) {
		static int said_percent = -1;

		if (f.percent != said_percent) {
			tell("VAYU BATTERY: fuel gauge %d%% (raw %d/255)%s\n", f.percent, f.raw_soc,
			    said_percent < 0 ? " (first read)" : "");
			said_percent = f.percent;
		}
		soc = f.percent;
		estimated = false;
	}
	if (f.voltage_ok) {
		voltage_mv = f.voltage_mv;
	}
	if (f.current_ok) {
		current_ma = -f.current_ma;             /* (the gauge: discharge > 0; iOS: charge > 0) */
	}
	if (f.temperature_ok) {
		battery_temperature_update(f.temperature_c);   /* (also sets battery_temperature_c) */
	} else {
		battery_temperature_c = temperature_c;          /* (the loader's, or -273: unknown) */
	}

	/* what the sysctls, the log and iOS see from now on */
	battery_soc_percent = soc;
	battery_voltage_mv = voltage_mv;
	battery_current_ma = current_ma;
	battery_present = present || f.soc_ok;
	battery_charger_present = plugged;
	battery_charging = charging;
	battery_soc_estimated = estimated;
	if (have || f.soc_ok) {
		battery_reads++;
	} else {
		battery_failures++;
	}

	{
		static unsigned looks;

		if (looks++ % 120 == 0) {
			charger_limits();                       /* (said when it changes; looked at once a minute) */
			tell("VAYU BATTERY: live: %s%d%%, %s%d mV, gauge current %s%d mA (raw sign), %s%d C (%s, rradc "
			    "%#x raw, subtype %d); charger %s%s\n", f.soc_ok ? "" : "?", f.percent,
			    f.voltage_ok ? "" : "?", f.voltage_mv, f.current_ok ? "" : "?", f.current_ma,
			    f.temperature_ok ? "" : "?", f.temperature_c, f.temperature_from ? f.temperature_from :
			    "none", f.temperature_raw, rradc_subtype, battery_charging ? "charging" :
			    battery_charger_present ? "plugged, not charging" : "unplugged",
			    charger_read_ok ? "" : " (the PM8150B did not answer)");
		}
	}
	charger_dump();                                 /* (vayu_battery27_dump_s=S: every S s) */
	power_log(&f);                                  /* (vayu_battery27_log_s=N: every N s) */

	if (battery_soc_percent < 0) {
		return;                                 /* (nothing to show yet: no usable reading at all) */
	}
	{
		/* to iOS when what it shows changes (the charger, the percent), else every 5 s: polled every 0.5 s */
		static int last_key = -1;
		static unsigned since;
		int key = (battery_charger_present ? 0x1000 : 0) | (battery_charging ? 0x800 : 0) | battery_soc_percent;

		if (key == last_key && ++since < 10) {
			return;
		}
		last_key = key;
		since = 0;
	}
	{
		struct hakios_battery_state st = { 0 };

		st.size = sizeof(st);
		st.percent_hundredths = battery_soc_percent * 100;
		st.voltage_uv = battery_voltage_mv > 0 ? battery_voltage_mv * 1000 : 0;
		st.current_ua = battery_current_ma * 1000;
		/* ("unknown" is not a temperature: the power source keeps publishing what it published before, 25 C) */
		st.temperature_hundredths = battery_temperature_c <= BATTERY_TEMPERATURE_UNKNOWN ? 0 :
		    battery_temperature_c * 100;
		st.present = battery_present;
		st.external = battery_charger_present;
		if (battery_charging) {
			st.status = 1;                  /* POWER_SUPPLY_STATUS_CHARGING */
		} else if (battery_charger_present && (battery_soc_percent == 100 ||
		    (charger_live & 0x0f) == CHARGER_STATUS_TERMINATED)) {
			st.status = 4;                  /* ... FULL */
		} else if (battery_charger_present) {
			st.status = 3;                  /* ... NOT_CHARGING */
		} else {
			st.status = 2;                  /* ... DISCHARGING */
		}
		HakiosBatteryReport(&st, sizeof(st));
	}
}

static void
battery_thread(__unused void *parameter, __unused wait_result_t result)
{
	for (unsigned tick = 0;; tick++) {
		battery_poll();
		if (tick % 120 == 0) {
			tell("VAYU BATTERY: SOC=%d%%%s, V=%d mV, I=%d mA, T=%d C, battery=%d charger=%d charging=%d "
			    "action=%d (%d reads, %d failed)\n", battery_soc_percent,
			    battery_soc_estimated ? " (voltage estimate)" : "", battery_voltage_mv, battery_current_ma,
			    battery_temperature_c, battery_present, battery_charger_present, battery_charging,
			    battery_charger_action, battery_reads, battery_failures);
		}
		delay_for_interval(500, NSEC_PER_MSEC);         /* (0.5 s: a cable out shows within half a second) */
	}
}

/* vayu_battery27=1: the loader's cache mapped, the gauge and the charger polled every 0.5 s, iOS told. */
static void
vayu_battery_start(void)
{
	uint32_t enabled = 0, log_secs = 0, dump_secs = 0;
	uint64_t shared_pa = 0;
	vm_offset_t page;
	thread_t thread;

	if (!PE_parse_boot_argn("vayu_battery27", &enabled, sizeof(enabled)) || enabled == 0) {
		return;                                         /* (no argument: the base kernel, 1-in-1) */
	}
	if (!vayu_display_hw_present()) {
		tell("VAYU BATTERY: not the phone (/arm-io is not \"vayu\"): nothing read\n");
		return;
	}
	if (PE_parse_boot_argn("vayu_battery27_log_s", &log_secs, sizeof(log_secs)) && log_secs != 0) {
		battery_log_secs = log_secs < 10 ? 10 : log_secs > 3600 ? 3600 : log_secs;
	}
	if (PE_parse_boot_argn("vayu_battery27_dump_s", &dump_secs, sizeof(dump_secs)) && dump_secs != 0) {
		battery_dump_secs = dump_secs < 30 ? 30 : dump_secs;
	}
	if (PE_parse_boot_argn("battery_shared_pa", &shared_pa, sizeof(shared_pa)) && shared_pa != 0) {
		/* (the loader's RAM, not a register block: as vayu_ufs.c:877-882 maps its page, Normal NC) */
		page = ml_io_map_unmappable((vm_offset_t)(shared_pa & ~(uint64_t)(LOADER_PAGE_SIZE - 1)),
		    (vm_size_t)(((shared_pa & (uint64_t)(LOADER_PAGE_SIZE - 1)) + sizeof(struct loader_battery) +
		    LOADER_PAGE_SIZE - 1) & ~(uint64_t)(LOADER_PAGE_SIZE - 1)), VM_WIMG_WCOMB);
		if (page != 0) {
			shared_battery = (volatile struct loader_battery *)(page +
			    (shared_pa & (uint64_t)(LOADER_PAGE_SIZE - 1)));
		}
	}
	if (shared_battery == NULL) {
		tell("VAYU BATTERY: xnuloader published no battery_shared_pa (its command line wants battery=1): the "
		    "PM8150B's gauge and charger are read live instead\n");
	} else if (shared_battery->magic != LOADER_BATTERY_MAGIC ||
	    shared_battery->version != LOADER_BATTERY_VERSION ||
	    shared_battery->size < sizeof(struct loader_battery)) {
		tell("VAYU BATTERY: bad xnuloader cache at %#llx (magic %#llx version %u size %u): the PM8150B's gauge "
		    "and charger are read live instead\n", shared_pa, shared_battery->magic, shared_battery->version,
		    shared_battery->size);
		shared_battery = NULL;
	} else {
		tell("VAYU BATTERY: the loader's cache at pa %#llx (sequence %u); the charger and the gauge are read "
		    "live from the PM8150B every 0.5 s, read only\n", shared_pa, shared_battery->sequence);
	}
	tell("VAYU BATTERY: vayu_battery27=1: read only (no PMIC write, no charger limit, no watchdog)%s%s\n",
	    battery_log_secs != 0 ? ", the power line on" : "", battery_dump_secs != 0 ? ", the register dump on" : "");
	if (kernel_thread_start(battery_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
VAYU_HOOK(VAYU_PHASE_AFTER_DEVFS, battery27, vayu_battery_start);
