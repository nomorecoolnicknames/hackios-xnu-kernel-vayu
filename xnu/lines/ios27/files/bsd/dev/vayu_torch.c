/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 *
 * (:177-296), the PM8150L's module map and its on/off sequence (:330-700), the iOS node (:790-900) and the quiesce.
 *  - it is its own file (bsd/dev/vayu_torch.c): the 8796 file carried two modules (the PM8350C's of the POCO X5 Pro
 *    and the PM8150L's of this phone) and picked one by its type/subtype; vayu has the PM8150L's only, so the other
 *    one's registers are not here at all and the module is checked to be 0x18/0x04 before anything is written;
 *  - started by a VAYU_HOOK after devfs (bsd/sys/vayu_12377_abi.h), only with vayu27=1 vayu_torch27=N, and only on
 *    the phone (/arm-io "vayu", vayu_display_hw_present()): the 8796 line's torch= is vayu_torch27= here;
 *  - the arbiter is taken through A-K3's one hakios_spmi_lock (bsd/sys/vayu_locks.h), not a copy of the buttons';
 *  - the way back to the loader is a registration (loader_quiesce_register(), bsd/sys/vayu_loader.h) instead of a
 *    call from osfmk/arm64/loader_return.c, and every write is crumbed into the loader's log (loader_log_line() +
 *    loader_log_sync(), as bsd/dev/vayu_wled.c does) so that a hang shows the step it began;
 *  - the current is capped at Android's 125 mA IN ALL and the light at 30 s at a time (TORCH_MA_MAX, MAX_SECS): the
 *    clamp is the 12377 rule for this driver, and vayu_torch27_ma / vayu_torch27_max_s can only ask for less;
 *  - the battery's temperature is not asked for: an 8796 line had hakios_battery_temperature() (hakios.battery.c),
 *    which this tree does not have (bsd/sys/hakios.input.h declares it, nothing defines it). What watches the light
 *    here is the module's own over-temperature and supply-droop flags, the PM8150L's temperature alarm and the 30 s
 *    limit; see the report for what a battery temperature would add;
 *  - a thread that returns ends (no thread_terminate()).
 */
/*
 * The flashlight of the POCO X3 Pro (vayu): the rear flash LED module of the PM8150L (SPMI slave 5, registers 0xd300;
 * arbiter channel 333, type 0x18, subtype 0x04; "qcom,qpnp-flash-led-v2", three channels). Its map and sequence are
 * Xiaomi's vayu kernel (MiCode/Xiaomi_Kernel_OpenSource vayu-r-oss): drivers/leds/leds-qpnp-flash-v2.c ("v2:N" below
 * is its line N) and arch/arm64/boot/dts/qcom/pm8150l.dtsi (qcom,leds@d300). The rear flash is LED1 and LED2
 * (torch_0 and torch_1 through led:switch_2, mask 3: vayu-sm8150-camera-sensor-mtp.dtsi); a torch node has 12.5 mA
 * steps and no safety timer. The sequence, qpnp_flash_led_switch_set() (v2:1488) and _switch_disable() (v2:1294):
 *
 *   on    IRES (0x47) 2 bits per LED: 0 for 12.5 mA, 3 for 5 mA at 20 mA or less (PM8150L_IRES_WA, v2:1272); per
 *         LED: STROBE_CTRL (0x49 + n) bit 2 clear (software strobe), TGR_CURRENT (0x43 + n) round(mA / step) - 1,
 *         SAFETY_TMR (0x40 + n) 0x13 (off); then MOD_CTRL (0x46) bit 7, then EN_LED_CTRL (0x4c) the LEDs' bits
 *   off   EN_LED_CTRL bits clear, MITIGATION_SW (0x6f) bit 4 clear, MOD_CTRL bit 7 clear; per LED TGR_CURRENT 0,
 *         SAFETY_TMR 0x13
 *   probe per LED HDRM_PRGM (0x4d + n) 0x84 (325 mV headroom, 100 mV window) and SAFETY_TMR 0x13 (v2:441-453), and
 *         the module-wide writes of qpnp_flash_led_init_settings() (v2:441-641, vendor defaults: vayu's DT sets none
 *         of them): HDRM_AUTO_MODE 0x50 = a bit per LED channel = 0x07, ISC_DELAY 0x52 [1:0] = 3, THERMAL_RMP_DN 0x55
 *         [7] on, VPH_DROOP_DEBOUNCE 0x62 [1:0] = 2, ILED_GRT_THRSH 0x67 [5:0] = 0x0a
 *
 * What iOS's flashlight is on this machine: the loader says the camera has a flash (with torch=N, /product/camera
 * "flash": MobileGestalt's camera-flash, Control Center's flashlight button), and libhakios.media.dylib in
 * mediaserverd hands FigFlashlight, which finds no camera here, a device of ours whose torch level is written to
 * /dev/hakios-torch (userland/src/inject_media.c, camera_device.c).
 *
 * Nothing here is done unless a boot-arg asks for it (each also needs vayu27=1, which is what runs a hook at all):
 *
 *   vayu_torch27=1         a look, reading only: the arbiter's channel for the module and who may write through it,
 *                          the module's type, its registers, the PMIC's temperature alarm
 *   vayu_torch27=2         ... and the light on once at vayu_torch27_ma for vayu_torch27_secs (default 2), then off,
 *                          every write read back
 *   vayu_torch27=3         ... no light at the start; the light for iOS until the run ends: /dev/hakios-torch takes a
 *                          level of 0 to 1000 (a 32-bit number; thousandths of the current, 0 off) and the module is
 *                          set to it; a read gives what is lit now
 *   vayu_torch27_ma=N      the current at full brightness, in all: default 125, 12..125 (Android's torch current)
 *   vayu_torch27_max_s=N   how long the light may stay on at a time: default 30, 1..30 (never more than 30)
 *   vayu_torch27_secs=N    vayu_torch27=2's length, default 2, 1..vayu_torch27_max_s
 *   vayu_torch27_leds=N    3 (LED1 and LED2, the vendor's flashlight) or 1 (LED1 alone); default 3
 *
 * Limits, whatever asks: never more than 125 mA in all (the register code is checked against it before it is
 * written); the light on for vayu_torch27_max_s at a time at most (30 at most), after which it stays off until it is
 * asked for anew (0, then more); while it is on, ten times a second, the module's fault and over-temperature flags and
 * the PM8150L's temperature alarm stage are read -- any of them, a read that fails or a write that does not read back,
 * and the light goes off and stays off for the rest of the run. At the run's end (and on a panic's way out) it goes
 * off. Only the registers of v2_writable_regs[] are ever written, each read back; nothing above 0x6f and nothing that
 * needs SEC_ACCESS.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/conf.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vayu_12377_abi.h>
#include <sys/vayu_loader.h>
#include <sys/vayu_locks.h>
#include <sys/vayu_mdp.h>
#include <sys/vayu_torch.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void loader_log_sync(void);              /* osfmk/arm64/loader_return.c */

static uint32_t level;
static bool broken, leaving;
/* set only while dark() runs: the "turn off" writes may pass the `broken' latch (a lit LED must always get its off writes) */
static volatile bool forcing;

static int say(const char *format, ...) __printflike(1, 2);
static void note(const char *format, ...) __printflike(1, 2);

/*
 * Every line to the console (and so to the loader's log). On the way out (a quiesce: interrupts off, no printf) the
 * line goes straight into the loader's log, which is written back to RAM with it.
 */
static int
say(const char *format, ...)
{
	char line[300];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	if (leaving) {
		loader_log_line(line);
		loader_log_sync();
		return length;
	}
	printf("%s", line);
	return length;
}

/*
 * The events that matter (lit, off, cut, trouble) are also kept, and said again at the run's end: the log of a long
 * run keeps its beginning and its end, and these happen in between.
 */
#define NOTES                   24
static char notes[NOTES][200];
static unsigned noted;

static void
note(const char *format, ...)
{
	va_list list;
	char *line = notes[noted % NOTES];

	va_start(list, format);
	vsnprintf(line, sizeof(notes[0]), format, list);
	va_end(list);
	noted++;
	say("vayu-torch: %s\n", line);
}

/* a step of the write path, straight into the loader's log and written back to RAM (as bsd/dev/vayu_wled.c does) */
static void
crumb(const char *format, ...) __printflike(1, 2);
static void
crumb(const char *format, ...)
{
	char line[200];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	loader_log_line(line);
	loader_log_sync();
}

static inline uint32_t
rd(vm_offset_t address)
{
	return *(volatile uint32_t *)address;
}

static inline void
wr(vm_offset_t address, uint32_t value)
{
	*(volatile uint32_t *)address = value;
}

/* (on the panic's way out nothing waits in a scheduler, only spins) */
static void
wait_ms(uint32_t ms)
{
	if (leaving) {
		uint64_t until;

		nanoseconds_to_absolutetime((uint64_t)ms * 1000 * NSEC_PER_USEC, &until);
		until += mach_absolute_time();
		while (mach_absolute_time() < until) {
		}
	} else {
		delay_for_interval(ms, NSEC_PER_MSEC);
	}
}

static uint64_t
now_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

/* ---- the PMIC arbiter (version 5), from bsd/dev/hakios.torch.c ------------------------------------ */

#define ARB_CORE_PHYS           0x0c440000UL    /* the version, and which peripheral each channel is */
#define ARB_CORE_SIZE           0x1100UL
#define ARB_CNFG_PHYS           0x0c40a000UL    /* which system may write through each channel */
#define ARB_CNFG_SIZE           0x1000UL
#define ARB_OBSERVER_PHYS       0x0e600000UL    /* reads: 0x80 per channel for our system (the first) */
#define ARB_OBSERVER_SIZE       0x10000UL
#define ARB_CHNLS_PHYS          0x0c600000UL    /* writes: 0x10000 per channel */
#define ARB_SYSTEM              0               /* who we are to the arbiter: the device tree's "qcom,ee" */

#define ARB_VERSION             0x000
#define ARB_VERSION_5           0x50000000u
#define ARB_VERSION_7           0x70000000u
#define ARB_FEATURES            0x004
#define ARB_CHANNEL(n)          (0x900 + 4 * (n))       /* [19:8] slave and peripheral */
#define ARB_OWNER(n)            (0x700 + 4 * (n))       /* [2:0] the system that may write through channel n */
#define ARB_MAX_CHANNELS        512

#define CHANNEL_COMMAND         0x00
#define CHANNEL_STATUS          0x08
#define CHANNEL_WDATA0          0x10
#define OBSERVER_DATA0          0x18
#define OBSERVER_DATA1          0x1c
#define STATUS_DONE             0x1
#define STATUS_FAILURE          0x2
#define STATUS_DENIED           0x4
#define STATUS_DROPPED          0x8
#define COMMAND_WRITE           (0u << 27)      /* "extended register write long"; [11:4] register, [2:0] bytes - 1 */
#define COMMAND_READ            (1u << 27)      /* "extended register read long" */
#define TRANSFER_TIMEOUT_US     2000
#define DROPPED                 "the transfer was dropped"

struct peripheral {
	const char *    name;
	uint16_t        id;             /* slave << 8 | peripheral */
	uint16_t        channel;
	bool            found, writable;
	vm_offset_t     write;          /* its write channel, mapped (only the flash module's) */
};

static struct peripheral flash = { .name = "the PM8150L's flash LED module", .id = 0x5d3 };   /* pm8150l.dtsi: interrupts <0x5 0xd3 ..> */
static struct peripheral alarm = { .name = "the PM8150L's temperature alarm", .id = 0x424 };
static uint8_t alarm_subtype;

static vm_offset_t arb_core, arb_cnfg, arb_observer;

/* (the arbiter one transfer at a time with the other vayu drivers; at the run's end it may be held) */
static void
lock(void)
{
	if (!leaving) {
		hakios_spmi_lock();
	}
}

static void
unlock(void)
{
	if (!leaving) {
		hakios_spmi_unlock();
	}
}

static const char *
wait_done(vm_offset_t channel)
{
	uint64_t start = mach_absolute_time(), interval;
	uint32_t status;

	nanoseconds_to_absolutetime(TRANSFER_TIMEOUT_US * (uint64_t)NSEC_PER_USEC, &interval);
	do {
		status = rd(channel + CHANNEL_STATUS);
	} while (!(status & STATUS_DONE) && mach_absolute_time() - start < interval);
	return !(status & STATUS_DONE) ? "no answer from the arbiter" : (status & STATUS_DENIED) ? "the arbiter refuses" :
	       (status & STATUS_FAILURE) ? "the transfer failed" : (status & STATUS_DROPPED) ? DROPPED : NULL;
}

static const char *spmi_read_once(const struct peripheral *p, uint8_t reg, uint8_t *bytes, uint32_t count);

/* `count' (1 to 8) registers from `reg' on; a dropped transfer asked for again, twice at most. */
static const char *
spmi_read(const struct peripheral *p, uint8_t reg, uint8_t *bytes, uint32_t count)
{
	const char *problem = NULL;

	for (int tries = 0; tries < 3; tries++) {
		if ((problem = spmi_read_once(p, reg, bytes, count)) == NULL || strcmp(problem, DROPPED) != 0) {
			break;
		}
	}
	return problem;
}

static const char *
spmi_read_once(const struct peripheral *p, uint8_t reg, uint8_t *bytes, uint32_t count)
{
	vm_offset_t channel = arb_observer + 0x10000UL * ARB_SYSTEM + 0x80UL * p->channel;
	const char *problem;
	uint32_t data[2];

	if (!p->found) {
		return "no channel";
	}
	lock();
	wr(channel + CHANNEL_COMMAND, COMMAND_READ | (uint32_t)reg << 4 | (count - 1));
	problem = wait_done(channel);
	data[0] = rd(channel + OBSERVER_DATA0);
	data[1] = count > 4 ? rd(channel + OBSERVER_DATA1) : 0;
	unlock();
	if (problem != NULL) {
		return problem;
	}
	for (uint32_t i = 0; i < count; i++) {
		bytes[i] = (uint8_t)(data[i / 4] >> (8 * (i % 4)));
	}
	return NULL;
}

static void
find_channel(struct peripheral *p, uint32_t channels)
{
	for (uint32_t n = 0; n < channels; n++) {
		uint32_t map = rd(arb_core + ARB_CHANNEL(n)), owner;

		if (map == 0 || ((map >> 8) & 0xfff) != p->id) {
			continue;
		}
		owner = rd(arb_cnfg + ARB_OWNER(n)) & 7;
		say("vayu-torch: channel %u is %s (%#x); written by system %u%s\n", n, p->name, map, owner,
		    owner == ARB_SYSTEM ? ", which is us" : "");
		if (!p->found || owner == ARB_SYSTEM) {
			p->found = true;
			p->channel = (uint16_t)n;
			p->writable = owner == ARB_SYSTEM;
		}
	}
	if (!p->found) {
		say("vayu-torch: no channel of the arbiter is %s\n", p->name);
	}
}

/* ---- the PM8150L's module, subtype 0x04 (leds-qpnp-flash-v2.c of vayu-r-oss; "v2:N" is its line N) ----------- */

#define FLASH_REVISION1         0x00
#define FLASH_TYPE              0x04            /* 0x18: a flash LED module */
#define FLASH_SUBTYPE           0x05            /* 0x04: three channels (the PM8150L's) */
#define FLASH_INT_RT_STS        0x10
#define  RT_STS_FAULT           0x01            /* open, short, or its supply not ready */
#define V2_STATUS1              0x08            /* v2:36, a LED open or shorted */
#define V2_STATUS2              0x09            /* v2:38 */
#define  V2_STATUS2_OTST        0x07            /* the over-temperature level (v2:1158-1167) */
#define  V2_STATUS2_VPH_DROOP   0x10            /* v2:39 */
#define V2_SAFETY_TMR(n)        (0x40 + (n))    /* v2:43 */
#define  V2_SAFETY_TMR_OFF      0x13            /* v2:184 */
#define V2_TGR_CURRENT(n)       (0x43 + (n))    /* v2:46, [6:0] (v2:110) */
#define V2_MOD_CTRL             0x46            /* v2:48, [7] (v2:50) */
#define V2_IRES                 0x47            /* v2:52, 2 bits per LED (v2:1516-1524) */
#define  V2_IRES_12P5           0               /* v2:170-172, 1980-1985: 3 - (12500 - 5000) / 2500 */
#define  V2_IRES_5P0            3
#define V2_STROBE_CTRL(n)       (0x49 + (n))    /* v2:57, [2] hardware strobe (v2:58) */
#define V2_EN_LED_CTRL          0x4c            /* v2:61, a bit per LED */
#define V2_HDRM_PRGM(n)         (0x4d + (n))    /* v2:64 */
#define  V2_HDRM_VAYU           0x84            /* ((325 - 125) / 25) << 4 | 100 / 25 (v2:2035-2049, pm8150l.dtsi:208-209) */
#define V2_MITIGATION_SW        0x6f            /* v2:116, [4] the charger's mitigation (v2:118) */
#define V2_HDRM_AUTO_MODE       0x50            /* v2:446: a bit per LED channel, 0x07 on this three-channel module */
#define V2_ISC_DELAY            0x52            /* v2:71-72, [1:0] = 3 */
#define V2_THERMAL_RMP_DN       0x55            /* v2:75-77, [7] the OTST1 ramp backup on */
#define V2_VPH_DROOP_DEBOUNCE   0x62            /* v2:99-100, [1:0] = 2 */
#define V2_ILED_GRT_THRSH       0x67            /* v2:102-103, [5:0] = 0x0a */

#define ALARM_SUBTYPE           0x05            /* 0x08: the first generation of the alarm, 0x09 the second */
#define ALARM_STATUS            0x08            /* the over-temperature stage: [1:0] (first generation) or [6:4] */

#define IRES_UA                 12500u          /* the torch's resolution ("qcom,ires-ua") */
#define IRES_WA_UA              5000u           /* 20 mA or less in 5 mA steps on the PM8150L (v2:1272-1275, 2299) */
#define WA_MAX_MA               20u
#define TORCH_MA_MIN            12u             /* the torch's least: its ires 12500 / 1000 (v2:1248-1253) */
#define TORCH_MA_MAX            125u            /* Android's torch current, and this port's ceiling (never above it) */
#define MAX_SECS                30u             /* the light on for 30 s at a time at most, whatever asks */
#define V2_LED_MAX_MA           300u            /* the DT's per-LED maximum (pm8150l.dtsi:240-257): a sanity bound */
#define MONITOR_MS              100u            /* how often the flags are read while the light is on */

static const uint8_t v2_writable_regs[] = {
	V2_SAFETY_TMR(0), V2_SAFETY_TMR(1), V2_TGR_CURRENT(0), V2_TGR_CURRENT(1), V2_MOD_CTRL, V2_IRES, V2_STROBE_CTRL(0),
	V2_STROBE_CTRL(1), V2_EN_LED_CTRL, V2_HDRM_PRGM(0), V2_HDRM_PRGM(1), V2_MITIGATION_SW,
	V2_HDRM_AUTO_MODE, V2_ISC_DELAY, V2_THERMAL_RMP_DN, V2_VPH_DROOP_DEBOUNCE, V2_ILED_GRT_THRSH,
};

static uint32_t torch_leds = 3;         /* vayu_torch27_leds: LED1 and LED2 (3, the vendor's flashlight), or LED1 (1) */
static uint32_t torch_ma = TORCH_MA_MAX;        /* vayu_torch27_ma: the total at full brightness */
static uint32_t max_secs = MAX_SECS;

static bool configured, lit;

static void
give_up(const char *why)
{
	if (!broken) {
		broken = true;
		note("%s: no more writing to the flash module for the rest of the run", why);
	}
}

/*
 * One register of the flash module (and of the ones above only) written and read back: false, and no more writing, if
 * it cannot be or does not read back. `verify': the bits that must read back as written -- the ones the write means to
 * set. Bits the write leaves as they were (a masked write) may be changed by the module itself meanwhile (status,
 * self-clearing) and are not held against it.
 */
static bool
put_verified(uint8_t reg, uint8_t value, uint8_t verify)
{
	const char *problem = NULL;
	uint8_t back = 0xff;
	bool allowed = false;

	for (size_t i = 0; i < sizeof(v2_writable_regs); i++) {
		allowed |= v2_writable_regs[i] == reg;
	}
	/* (the latch does not stop dark(): after a failed write the final "off" would otherwise do nothing and the LED stay on) */
	if ((broken && !forcing) || !allowed || !flash.writable || flash.write == 0) {
		give_up(allowed ? "a write that may not be made" : "a register that is not to be written");
		return false;
	}
	/* (the channel is still the module's: its entry in the arbiter's table is looked at again) */
	if (((rd(arb_core + ARB_CHANNEL(flash.channel)) >> 8) & 0xfff) != flash.id) {
		give_up("the arbiter's channel is no longer the flash module's");
		return false;
	}
	for (int tries = 0; tries < 3; tries++) {
		crumb("vayu-torch crumb: write %#04x <- %#04x (channel %u), try %d: begins\n", reg, value, flash.channel, tries);
		lock();
		wr(flash.write + CHANNEL_WDATA0, value);
		wr(flash.write + CHANNEL_COMMAND, COMMAND_WRITE | (uint32_t)reg << 4);
		problem = wait_done(flash.write);
		unlock();
		crumb("vayu-torch crumb: write %#04x: %s\n", reg, problem != NULL ? problem : "done");
		if (problem == NULL || strcmp(problem, DROPPED) != 0) {
			break;          /* (a dropped write has not been made: asked for again, then read back) */
		}
	}
	if (problem != NULL || (problem = spmi_read(&flash, reg, &back, 1)) != NULL) {
		say("vayu-torch: %#04x <- %#04x: %s\n", reg, value, problem);
		give_up("a write that failed");
		return false;
	}
	if ((back & verify) != (value & verify)) {
		say("vayu-torch: %#04x <- %#04x, but it reads %#04x (the bits %#04x matter)\n", reg, value, back, verify);
		give_up("a register that did not read back as written");
		return false;
	}
	if (back != value) {
		say("vayu-torch: %#04x <- %#04x reads %#04x: bits outside %#04x changed by the module (not held against it)\n", reg,
		    value, back, verify);
	}
	return true;
}

static bool
put(uint8_t reg, uint8_t value)
{
	return put_verified(reg, value, 0xff);
}

static bool
get(const struct peripheral *p, uint8_t reg, uint8_t *value)
{
	const char *problem = spmi_read(p, reg, value, 1);

	if (problem != NULL) {
		say("vayu-torch: reading %#04x of %s: %s\n", reg, p->name, problem);
		return false;
	}
	return true;
}

/* only the bits of `mask' changed, as the driver's masked writes do */
static bool
put_bits(uint8_t reg, uint8_t mask, uint8_t value)
{
	uint8_t now;

	if (!get(&flash, reg, &now)) {
		give_up("a read that failed");
		return false;
	}
	return (now & mask) == (value & mask) || put_verified(reg, (uint8_t)((now & ~mask) | (value & mask)), mask);
}

/* An "off" step that says what it did: after a failure the next ones are still tried, and the log shows which landed. */
static bool
off_bits(uint8_t reg, uint8_t mask)
{
	bool ok = put_bits(reg, mask, 0);

	note("off %#04x mask %#04x: %s", reg, mask, ok ? "verified" : "FAILED");
	return ok;
}

static void
show_registers(void)
{
	uint8_t r[8];
	char line[200];

	for (unsigned base = 0; base < 0x100; base += 0x20) {
		int n = snprintf(line, sizeof(line), "vayu-torch: %#04x:", base);

		for (unsigned i = 0; i < 0x20; i += 8) {
			if (spmi_read(&flash, (uint8_t)(base + i), r, 8) != NULL) {
				n += snprintf(line + n, sizeof(line) - (size_t)n, " (unreadable)");
				continue;
			}
			for (unsigned j = 0; j < 8; j++) {
				n += snprintf(line + n, sizeof(line) - (size_t)n, " %02x", r[j]);
			}
		}
		say("%s\n", line);
	}
}

/* What would make the light go off now, or NULL. */
static const char *
trouble(void)
{
	static char why[180];
	uint8_t rt = 0, status1 = 0, status2 = 0, alarm_status = 0, stage = 0;

	if (!get(&flash, FLASH_INT_RT_STS, &rt) || !get(&flash, V2_STATUS1, &status1) || !get(&flash, V2_STATUS2, &status2) ||
	    (alarm.found && !get(&alarm, ALARM_STATUS, &alarm_status))) {
		return "a read of the flags that failed";
	}
	if (alarm.found) {
		stage = alarm_subtype == 0x08 ? alarm_status & 0x03 : (alarm_status >> 4) & 0x07;
	}
	/*
	 * A channel's open/short flag (LED_STATUS1) and the fault bit of INT_RT_STS that goes with it are what the
	 * vendor's driver only reports ("led short/open fault detected!", qpnp_flash_led_irq_handler,
	 * leds-qpnp-flash-v2.c:1862-1886): it goes on driving the LEDs, and so does Android's torch on this phone. They
	 * are said once per lighting here; what stops the light is over-temperature, VPH droop (STATUS2), the PMIC's
	 * temperature stage -- or the battery's, which this tree has no reading of (see the file's header).
	 */
	if ((rt & RT_STS_FAULT) || status1 != 0) {
		static uint8_t said_rt = 0xff, said_status1 = 0xff;

		if (!(status2 & (V2_STATUS2_OTST | V2_STATUS2_VPH_DROOP)) && stage == 0) {
			if (rt != said_rt || status1 != said_status1) {
				note("the module reports fault %#x, channels %#x (open/short; reported only, as the vendor's driver does)",
				    rt, status1);
				said_rt = rt;
				said_status1 = status1;
			}
			rt &= (uint8_t)~RT_STS_FAULT;
			status1 = 0;
		}
	}
	if ((rt & RT_STS_FAULT) || status1 != 0 || (status2 & (V2_STATUS2_OTST | V2_STATUS2_VPH_DROOP)) || stage != 0) {
		uint8_t more[8] = { 0 }, latched[2] = { 0 };

		(void)spmi_read(&flash, 0x06, more, 8);
		(void)spmi_read(&flash, 0x18, latched, 2);
		snprintf(why, sizeof(why), "the module says fault %#x, channels %#x, temperature and supply %#x (0x06-0x0d: %02x %02x "
		    "%02x %02x %02x %02x %02x %02x, latched %#x); the PMIC's temperature stage %u", rt, status1, status2, more[0],
		    more[1], more[2], more[3], more[4], more[5], more[6], more[7], latched[0], stage);
		return why;
	}
	return NULL;
}

/* Android's probe for the LEDs used: their headroom, their safety timers off, and the module-wide defaults (v2:441-641) */
static bool
configure(void)
{
	if (!configured && (!put_bits(V2_HDRM_AUTO_MODE, 0xff, 0x07) || !put_bits(V2_ISC_DELAY, 0x03, 0x03) ||
	    !put_bits(V2_THERMAL_RMP_DN, 0x80, 0x80) || !put_bits(V2_VPH_DROOP_DEBOUNCE, 0x03, 0x02) ||
	    !put_bits(V2_ILED_GRT_THRSH, 0x3f, 0x0a))) {
		return false;
	}
	for (unsigned n = 0; n < 2 && !configured; n++) {
		if ((torch_leds & (1u << n)) && (!put_bits(V2_HDRM_PRGM(n), 0xff, V2_HDRM_VAYU) ||
		    !put_bits(V2_SAFETY_TMR(n), 0xff, V2_SAFETY_TMR_OFF))) {
			return false;
		}
	}
	configured = true;
	return true;
}

/* qpnp_flash_led_switch_disable() (v2:1294-1352) for the LEDs of vayu_torch27_leds */
static bool
dark(void)
{
	bool ok;

	/* every step is tried even if an earlier one failed, and none is stopped by `broken': a half-done "off" leaves the LED on */
	forcing = true;
	ok = off_bits(V2_EN_LED_CTRL, (uint8_t)torch_leds);
	ok = off_bits(V2_MITIGATION_SW, 0x10) && ok;
	ok = off_bits(V2_MOD_CTRL, 0x80) && ok;
	for (unsigned n = 0; n < 2; n++) {
		if (torch_leds & (1u << n)) {
			ok = put_bits(V2_TGR_CURRENT(n), 0x7f, 0x00) && ok;
			ok = put_bits(V2_SAFETY_TMR(n), 0xff, V2_SAFETY_TMR_OFF) && ok;
		}
	}
	forcing = false;
	lit = !ok && lit;
	return ok;
}

/*
 * qpnp_flash_led_node_set() (v2:1244-1292) and _switch_set() (v2:1488-1634): `permille' of the current in
 * vayu_torch27_ma, split between the LEDs. A new level while lit goes through dark() first: the driver never changes
 * the current of a lit switch.
 */
static bool
light(uint32_t permille)
{
	uint32_t count = (torch_leds & 1) + ((torch_leds >> 1) & 1), ma, ires_ua, code;
	uint8_t ires = 0, ires_mask = 0;
	const char *why;

	ma = torch_ma * permille / 1000 / count;
	ma = ma < TORCH_MA_MIN ? TORCH_MA_MIN : ma;
	ires_ua = ma <= WA_MAX_MA ? IRES_WA_UA : IRES_UA;
	code = (ma * 1000 + ires_ua / 2) / ires_ua - 1;         /* get_current_reg_code() (v2:362-368) */
	if ((code + 1) * ires_ua > TORCH_MA_MAX * 1000u || (code + 1) * ires_ua > V2_LED_MAX_MA * 1000u) {
		give_up("a current above the 125 mA this port allows");
		return false;
	}
	if (lit && !dark()) {
		return false;
	}
	if ((why = trouble()) != NULL) {
		note("not lit: %s", why);
		give_up("trouble before the light");
		return false;
	}
	if (!configure()) {
		return false;
	}
	for (unsigned n = 0; n < 2; n++) {
		if (torch_leds & (1u << n)) {
			ires |= (uint8_t)((ires_ua == IRES_UA ? V2_IRES_12P5 : V2_IRES_5P0) << (2 * n));
			ires_mask |= (uint8_t)(3u << (2 * n));
		}
	}
	if (!put_bits(V2_IRES, ires_mask, ires)) {
		return false;
	}
	for (unsigned n = 0; n < 2; n++) {
		if ((torch_leds & (1u << n)) && (!put_bits(V2_STROBE_CTRL(n), 0x04, 0x00) ||
		    !put_bits(V2_TGR_CURRENT(n), 0x7f, (uint8_t)code) || !put_bits(V2_SAFETY_TMR(n), 0xff, V2_SAFETY_TMR_OFF))) {
			return false;
		}
	}
	lit = true;             /* (from here on whatever fails is switched off: here, at the run's end) */
	if (!put_bits(V2_MOD_CTRL, 0x80, 0x80) || !put_bits(V2_EN_LED_CTRL, (uint8_t)torch_leds, (uint8_t)torch_leds)) {
		broken = false;         /* (one last time, to switch off) */
		(void)dark();
		broken = true;
		return false;
	}
	return true;
}

/* ---- vayu_torch27=3: the light for iOS ----------------------------------------------------------- */

static volatile uint32_t wanted;                /* the level asked for last, 0 to 1000 */
static volatile uint32_t asked;                 /* how many times one was */
static uint32_t shown;                          /* what is lit now: the level, 0 if nothing */

static int
torch_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint32_t value;
	int error;

	while (uio_resid(uio) >= (user_ssize_t)sizeof(value)) {
		if ((error = uiomove((caddr_t)&value, sizeof(value), uio)) != 0) {
			return error;
		}
		wanted = value > 1000 ? 1000 : value;
		asked++;
	}
	return 0;
}

static int
torch_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint32_t value = shown;

	return uiomove((caddr_t)&value, (int)MIN(sizeof(value), (size_t)uio_resid(uio)), uio);
}

static int
torch_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static const struct cdevsw torch_cdevsw = {
	.d_open = torch_open, .d_close = torch_open, .d_read = torch_read, .d_write = torch_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

/* The node the plug-in opens, made first thing, before any hardware is touched. */
static bool
make_node(void)
{
	int major = cdevsw_add(-1, &torch_cdevsw);

	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-torch") == NULL) {
		say("vayu-torch: /dev/hakios-torch cannot be made\n");
		return false;
	}
	say("vayu-torch: /dev/hakios-torch (0666) is made; iOS's flashlight writes go there\n");
	return true;
}

/*
 * iOS's level in, the light out. Nothing is lit until iOS asks for something: with vayu_torch27=3 this driver has
 * written nothing to the PMIC when the node appears.
 */
static void
serve(void)
{
	uint32_t applied = 0, times = 0, cut = 0;
	uint64_t since = 0, last_look = 0;
	bool waiting_for_off = false;           /* cut at the limit: dark until iOS asks for 0 */

	say("vayu-torch: THE LIGHT IS IOS'S (/dev/hakios-torch) from here on, until the run ends: at most %u mA, at most "
	    "%u s at a time\n", (unsigned)torch_ma, (unsigned)max_secs);
	while (!broken && !leaving) {
		uint32_t want = wanted;
		uint64_t now = now_ms();

		if (want == 0) {
			waiting_for_off = false;
		}
		if (waiting_for_off) {
			want = 0;
		}
		if (want != applied) {
			if (want == 0 ? dark() : light(want)) {
				if (applied == 0) {
					since = now;
					times++;
				}
				if (want == 0) {
					note("off (iOS asked for 0)");
				} else {
					note("ON (iOS asked for %u of 1000)", want);
				}
				applied = want;
				shown = want;
			} else {
				break;
			}
		}
		if (applied != 0 && now - since >= max_secs * 1000ull) {
			cut++;
			note("on for %u s, the limit: off until iOS asks again", (unsigned)max_secs);
			waiting_for_off = true;
			if (!dark()) {
				break;
			}
			applied = 0;
			shown = 0;
			continue;
		}
		if (applied != 0 && now - last_look >= MONITOR_MS) {
			const char *why;

			last_look = now;
			if ((why = trouble()) != NULL) {
				note("OFF: %s", why);
				(void)dark();
				give_up("trouble while lit");
				break;
			}
		}
		wait_ms(20);
	}
	if (lit) {
		(void)dark();
	}
	shown = 0;
	say("vayu-torch: the light is given up on (%u times lit, %u cut at %u s)\n", times, cut, (unsigned)max_secs);
}

/* ---- the start ------------------------------------------------------------------------------------- */

static void
torch_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t version, channels, secs = 2;
	uint8_t id[2] = { 0, 0 }, revision = 0, alarm_status = 0;

	/* the module's node first: userland finds it before any hardware is touched (level 3 only) */
	if (level == 3 && !make_node()) {
		goto out;
	}
	say("vayu-torch: level %u: %s\n", (unsigned)level, level == 1 ? "a look, reading only" : level == 2 ? "the light on once" :
	    "the light for iOS");
	arb_core = ml_io_map(ARB_CORE_PHYS, ARB_CORE_SIZE);
	arb_cnfg = ml_io_map(ARB_CNFG_PHYS, ARB_CNFG_SIZE);
	arb_observer = ml_io_map(ARB_OBSERVER_PHYS, ARB_OBSERVER_SIZE);
	version = rd(arb_core + ARB_VERSION);
	channels = rd(arb_core + ARB_FEATURES) & 0x7ff;
	if (version < ARB_VERSION_5 || version >= ARB_VERSION_7) {
		say("vayu-torch: PMIC arbiter version %#x, not 5: nothing done\n", version);
		goto out;
	}
	if (channels == 0 || channels > ARB_MAX_CHANNELS) {
		channels = ARB_MAX_CHANNELS;
	}
	find_channel(&flash, channels);
	find_channel(&alarm, channels);
	if (!flash.found || spmi_read(&flash, FLASH_TYPE, id, 2) != NULL ||
	    spmi_read(&flash, FLASH_REVISION1, &revision, 1) != NULL) {
		say("vayu-torch: the flash module cannot be read\n");
		goto out;
	}
	say("vayu-torch: the module says type %#x, subtype %#x, revision %#x%s\n", id[0], id[1], revision,
	    id[0] == 0x18 && id[1] == 0x04 ? ": a flash LED module of three channels (the PM8150L's qpnp-flash-v2 map)" :
	    ": NOT WHAT WAS EXPECTED");
	show_registers();
	if (alarm.found && get(&alarm, ALARM_SUBTYPE, &alarm_subtype) && get(&alarm, ALARM_STATUS, &alarm_status)) {
		uint8_t stage = alarm_subtype == 0x08 ? alarm_status & 0x03 : (alarm_status >> 4) & 0x07;

		say("vayu-torch: the PMIC's temperature alarm (subtype %#x) says %#x: stage %u%s\n", alarm_subtype, alarm_status,
		    stage, stage == 0 ? " (all is well)" : "");
	} else {
		alarm.found = false;
	}
	if (id[0] != 0x18 || id[1] != 0x04 || level < 2) {
		goto out;
	}
	if (!flash.writable) {
		say("vayu-torch: the channel is not ours to write through: nothing written\n");
		goto out;
	}
	flash.write = ml_io_map(ARB_CHNLS_PHYS + 0x10000UL * flash.channel, 0x1000);
	if (flash.write == 0) {
		say("vayu-torch: the write window of channel %u cannot be mapped: nothing written\n", flash.channel);
		goto out;
	}
	if (loader_quiesce_register("vayu_torch", vayu_torch_quiesce) != 0) {
		say("vayu-torch: no quiesce slot: the light could not be switched off on the way out: nothing written\n");
		flash.write = 0;
		goto out;
	}
	PE_parse_boot_argn("vayu_torch27_ma", &torch_ma, sizeof(torch_ma));
	torch_ma = torch_ma < TORCH_MA_MIN ? TORCH_MA_MIN : torch_ma > TORCH_MA_MAX ? TORCH_MA_MAX : torch_ma;   /* never above 125 mA */
	if (PE_parse_boot_argn("vayu_torch27_leds", &torch_leds, sizeof(torch_leds)) && torch_leds != 1 && torch_leds != 3) {
		say("vayu-torch: vayu_torch27_leds=%u is neither 1 (LED1) nor 3 (LED1 and LED2): nothing written\n", (unsigned)torch_leds);
		goto out;
	}
	PE_parse_boot_argn("vayu_torch27_max_s", &max_secs, sizeof(max_secs));
	max_secs = max_secs < 1 ? 1 : max_secs > MAX_SECS ? MAX_SECS : max_secs;      /* never more than 30 s at a time */
	if (level == 2) {
		uint64_t until;
		const char *why = NULL;

		PE_parse_boot_argn("vayu_torch27_secs", &secs, sizeof(secs));
		secs = secs < 1 ? 1 : secs > max_secs ? max_secs : secs;
		say("vayu-torch: the light ON at %u mA in all (LEDs %#x, 12.5 mA steps) for %u s\n", (unsigned)torch_ma,
		    (unsigned)torch_leds, (unsigned)secs);
		if (light(1000)) {
			note("the light is on; 50 ms on");
			wait_ms(50);
			for (until = now_ms() + secs * 1000ull; now_ms() < until && (why = trouble()) == NULL;) {
				wait_ms(MONITOR_MS);
			}
			if (why != NULL) {
				note("OFF early: %s", why);
			}
			if (dark()) {
				note("off again after %u s", (unsigned)secs);
			}
		} else if (lit) {
			/* light() failed after it may have enabled the channel: switch it off again */
			(void)dark();
		}
	} else {
		serve();
	}
out:
	say("vayu-torch: done\n");
	/* (returning ends the thread) */
}

void
vayu_torch_start(void)
{
	thread_t thread;

	if (!PE_parse_boot_argn("vayu_torch27", &level, sizeof(level)) || level == 0) {
		return;
	}
	if (level > 3) {
		say("vayu-torch: only steps 1 to 3 exist\n");
		level = 1;
	}
	if (!vayu_display_hw_present()) {
		say("vayu-torch: not the phone (/arm-io is not \"vayu\"): no PMIC to look at\n");
		return;
	}
	if (kernel_thread_start(torch_thread, NULL, &thread) != KERN_SUCCESS) {
		say("vayu-torch: the probe's thread cannot be started\n");
		return;
	}
	thread_deallocate(thread);
}

/*
 * At the run's end and on a panic's way out (loader_quiesce_register()). If the light was ever lit it goes off,
 * whichever failure got here; then the run's events are said (the log keeps its beginning and its end, and the events
 * happen in between) and the module's state is read back. `leaving' makes the transfers take no lock and never wait
 * more than the arbiter's 2000 us, and silences say() and note().
 */
void
vayu_torch_quiesce(void)
{
	uint8_t module = 0xff, channels = 0xff, target = 0xff;

	if (level < 2 || flash.write == 0) {
		return;
	}
	leaving = true;
	if (lit) {
		broken = false;         /* (one last time, whatever went before) */
		say("vayu-torch: at the run's end: the light %s\n", dark() ? "switched off" : "COULD NOT BE SWITCHED OFF");
	}
	say("vayu-torch: what happened in this run (%u events):\n", noted);
	for (unsigned i = noted > NOTES ? noted - NOTES : 0; i < noted; i++) {
		say("vayu-torch:   %s\n", notes[i % NOTES]);
	}
	(void)spmi_read(&flash, V2_MOD_CTRL, &module, 1);
	(void)spmi_read(&flash, V2_EN_LED_CTRL, &channels, 1);
	(void)spmi_read(&flash, V2_TGR_CURRENT(0), &target, 1);
	say("vayu-torch: at the run's end the module reads: enable %#04x, channels %#04x, target %#04x%s\n", module, channels,
	    target, (module & 0x80) == 0 && (channels & 0x07) == 0 && (target & 0x7f) == 0 ? " (dark)" : " (NOT DARK)");
}

VAYU_HOOK(VAYU_PHASE_AFTER_DEVFS, torch, vayu_torch_start);
