/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 *
 * Origin: rb-k33 b4-tree 6a36d992 bsd/dev/vayu_wled.c (the 8796 line, same authors): the arbiter's read path and the
 * look (step 1), unchanged in what they read. Ported to xnu-12377 by A-K5: started by a VAYU_HOOK (vayu27=1 and
 * vayu_wled=1), only on the phone (/arm-io "vayu"); the SPMI arbiter is taken through A-K3's one hakios_spmi_lock
 * (bsd/sys/vayu_locks.h), not a copy; lines through the console (the loader's log); the summary line "VAYU WLED: the
 * backlight is LIT|NOT LIT" for the display probes. A-K5 2nd step: B's write path (vayu_wled=2: module on/off,
 * brightness, each register read back, fail-closed), published to SweetFramebuffer as hakios_display_power and
 * hakios_display_brightness (defined there, once); vayu_wled_test=1 steps the brightness and the module once so the
 * log and the eye can see the writes work; the backlight as found goes back on the way to the loader.
 */
/*
 * The panel's backlight of the POCO X3 Pro (vayu, SM8150-AC): the PM8150L's WLED (version 5),
 * bsd/dev/vayu_wled.c. iOS turns the screen off by asking the framebuffer to power the display down
 * (MiniIOMobileFramebuffer, RequestPowerChange); with no backlight driver the panel stayed lit.
 *
 * The facts:
 *
 *   the panel   stock live DT qcom,mdss_dsi_j20s_42_02_0b_dsc_video: qcom,mdss-dsi-bl-pmic-control-type
 *               = "bl_ctrl_wled", levels 1..4095 (fable-hang/recovery-live.dts:3014-3060); vendor
 *               dsi-panel-j20s-42-02-0b-lcd-dsc-vid.dtsi:40-42 (min 2, max 4095).
 *   the WLED    vendor pm8150l.dtsi:311-323, qcom,wled@d800 "qcom,pm8150l-spmi-wled": control
 *               registers 0xd800, sink registers 0xd900; vayu-sm8150.dtsi:1549-1555: strings 0-2
 *               (string-cfg 7), ovp 28000, fs-current 22500, cabc-sel 1. The PM8150L's peripherals
 *               are on SPMI slave 5 (the torch's flash module is 0x5d3), so: control 0x5d8, sink 0x5d9.
 *   registers   mainline drivers/video/backlight/qcom-wled.c (WLED5 is the pm8150l's): control 0x08
 *               fault status, 0x10 real-time interrupt status, 0x46 module enable (bit 7), 0x4c
 *               frequency, 0x4d OVP, 0x4e current limit (l.27-61); sink 0x46 string enables (bits
 *               7:4), 0x50/0x60 modulator A/B enable (bit 7), 0x52/0x62 brightness width (0: 12 bits,
 *               1: 15 bits), 0x53-0x54/0x63-0x64 brightness LSB/MSB, 0x65 sync (bit 0 A, bit 1 B),
 *               0x73 + 0x10 n string n's modulator (l.115-146). Brightness: two bytes little-endian
 *               into the modulator's LSB/MSB (wled5_set_brightness, l.272-290), then the sync bits
 *               cleared and set again (wled5_mod_sync_toggle, l.350-370). Module on/off: control
 *               0x46 bit 7 (wled_module_enable, l.300-306).
 *
 * Boot-args (each also needs vayu27=1, and the phone):
 *
 *   vayu_wled=1        a look, reading only: both register blocks and what they say
 *   vayu_wled=2        and then writes allowed: vayu_wled_power() (module on/off, which the framebuffer
 *                      calls when iOS turns the display off and on) and vayu_wled_brightness()
 *   vayu_wled_level=N  with vayu_wled=2: the brightness set once at the start, N permille (1..1000)
 *   vayu_wled_test=1   with vayu_wled=2: once, 5 s after the look: 25 %, 6 %, 15 %, the module off for 2 s and on,
 *                      then the brightness as found (A-K5: the writes seen working; one line each)
 *   vayu_spmi_fast=1   (sys/vayu_locks.h, shared with vayu_spmi.c; 0 by default, then this file is as A-K5 had it)
 *                      the way to the brightness no longer costs the log: a crumb writes the loader's log back at
 *                      most every CRUMB_SYNC_MS instead of after every one of the ~12 lines a brightness step says,
 *                      and each transfer waits for the arbiter in FAST_SLICES polls of VAYU_SPMI_FAST_POLL_US, the
 *                      SPMI lock given back between them, so a stalled arbiter holds preemption off for 200 us at a
 *                      time instead of TRANSFER_TIMEOUT_US on end (s08: the watchdog panics at a few ms)
 *
 * Only control 0x46 and sink 0x53, 0x54, 0x63, 0x64, 0x65 are ever written, each read back; one
 * failure and nothing more is written for the rest of the run. Nothing is written through a channel
 * that is not ours. The arbiter section is the torch's (bsd/dev/hakios.torch.c), shared with the
 * buttons through hakios_spmi_lock().
 */
#include <machine/machine_routines.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <os/atomic_private.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <sys/vayu_locks.h>
#include <sys/vayu_12377_abi.h>
#include <sys/vayu_loader.h>
#include <sys/vayu_mdp.h>
#include <sys/systm.h>
#include <sys/vayu_wled.h>
#include <sys/vayu_wow_gestalt.h> /* F41_09_I27_WLED_AOD_INC */
#include <sys/vayu_display_power.h>


extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void IOSleep(unsigned int milliseconds);
extern bool (*hakios_display_power)(bool on);
extern bool (*hakios_display_brightness)(uint32_t permille);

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

/*
 * A-K5 (after ak5-p9, 21.11: vayu_wled=2 vayu_wled_test=1 hung the whole phone, no log): every step of the write path
 * is said to the loader's log first and the log written back to RAM (loader_log_sync, A-K2b), so that the recovery
 * that reads the RAM after a hang (loader_live "XNULIVE!") shows the last step begun. Straight into the loader's log,
 * not through the console: nothing on the way can block.
 */
extern void loader_log_sync(void);              /* osfmk/arm64/loader_return.c */
#define CRUMB_SYNC_MS   100     /* vayu_spmi_fast=1: at most one write-back of the log in this long */
static void crumb(const char *format, ...) __printflike(1, 2);

/*
 * Whether the log is to be written back to RAM now. loader_log_sync() cleans the loader's whole 8 MB log, and one
 * brightness step says about twelve lines (s08), so with vayu_spmi_fast=1 the lines go into the log as before but the
 * 8 MB is cleaned at most every CRUMB_SYNC_MS: a hang still leaves the lines of the step it began, 100 ms old at worst,
 * and the swap path stops spending tens of milliseconds on the cache. The default is after every line, as A-K5 had it.
 * (`last' is a plain word: two callers at once can only cost one extra write-back.)
 */
static bool
crumb_sync_due(void)
{
	static uint64_t last;
	uint64_t now, interval;

	if (!vayu_spmi_fast()) {
		return true;
	}
	nanoseconds_to_absolutetime((uint64_t)CRUMB_SYNC_MS * NSEC_PER_MSEC, &interval);
	now = mach_absolute_time();
	if (last != 0 && now - last < interval) {
		return false;
	}
	last = now;
	return true;
}

static void
crumb(const char *format, ...)
{
	char line[200];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	loader_log_line(line);
	if (crumb_sync_due()) {
		loader_log_sync();
	}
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
#define TRANSFER_TIMEOUT_US     VAYU_SPMI_WAIT_US       /* the whole wait of one transfer */
#define FAST_SLICES             (TRANSFER_TIMEOUT_US / (2 * VAYU_SPMI_FAST_POLL_US))    /* 5: one polls, the next waits outside the lock */
#define DROPPED                 "the transfer was dropped"
#define NO_ANSWER               "no answer from the arbiter"

struct peripheral {
	const char *    name;
	uint16_t        id;             /* slave << 8 | peripheral */
	uint16_t        channel;
	bool            found, writable;
	vm_offset_t     write;          /* its write channel, mapped */
	const uint8_t * allowed;        /* the only registers written */
	size_t          allowed_count;
};

static const uint8_t ctrl_writable[] = { 0x46 };
static const uint8_t sink_writable[] = { 0x53, 0x54, 0x63, 0x64, 0x65 };
static struct peripheral ctrl = { .name = "the PM8150L's WLED control", .id = 0x5d8,  /* pm8150l.dtsi:313 */
	                          .allowed = ctrl_writable, .allowed_count = sizeof(ctrl_writable) };
static struct peripheral sink = { .name = "the PM8150L's WLED sink", .id = 0x5d9,     /* pm8150l.dtsi:313 */
	                          .allowed = sink_writable, .allowed_count = sizeof(sink_writable) };

static vm_offset_t arb_core, arb_cnfg, arb_observer;

static void
lock(void)
{
	hakios_spmi_lock();
}

static void
unlock(void)
{
	hakios_spmi_unlock();
}

/* One poll of a channel's status word, the lock taken by the caller for this and nothing else. */
static const char *
wait_done(vm_offset_t channel, uint32_t timeout_us)
{
	uint64_t start = mach_absolute_time(), interval;
	uint32_t status;

	nanoseconds_to_absolutetime(timeout_us * (uint64_t)NSEC_PER_USEC, &interval);
	do {
		status = rd(channel + CHANNEL_STATUS);
	} while (!(status & STATUS_DONE) && mach_absolute_time() - start < interval);
	return !(status & STATUS_DONE) ? NO_ANSWER : (status & STATUS_DENIED) ? "the arbiter refuses" :
	       (status & STATUS_FAILURE) ? "the transfer failed" : (status & STATUS_DROPPED) ? DROPPED : NULL;
}

/*
 * A write (`value' goes to WDATA0) or a read command through one channel, its status waited for, the four bytes of a
 * read left in `data' (NULL: not looked for). vayu_spmi_fast=1: the wait in FAST_SLICES polls of VAYU_SPMI_FAST_POLL_US,
 * the lock given back between them and the pause spent outside it, so a stalled arbiter cannot hold preemption off for
 * the whole TRANSFER_TIMEOUT_US; a slice re-issues the same command -- a read, or a write of the same value, both of
 * which the WLED takes as often as they come. The default is one poll of TRANSFER_TIMEOUT_US under the lock, as A-K5.
 */
static const char *
transfer(vm_offset_t channel, uint32_t command, uint32_t value, bool write, uint32_t data[2])
{
	const char *problem = NULL;
	int fast = vayu_spmi_fast();
	int slices = fast ? FAST_SLICES : 1;

	for (int i = 0; i < slices; i++) {
		lock();
		if (write) {
			wr(channel + CHANNEL_WDATA0, value);
		}
		wr(channel + CHANNEL_COMMAND, command);
		problem = wait_done(channel, fast ? VAYU_SPMI_FAST_POLL_US : TRANSFER_TIMEOUT_US);
		if (data != NULL) {
			data[0] = rd(channel + OBSERVER_DATA0);
			if ((command & 7) > 3) {        /* (a read of 5 bytes or more: the second word) */
				data[1] = rd(channel + OBSERVER_DATA1);
			}
		}
		unlock();
		if (problem == NULL || strcmp(problem, NO_ANSWER) != 0) {
			break;
		}
		if (i + 1 < slices) {
			delay_for_interval(VAYU_SPMI_FAST_POLL_US, NSEC_PER_USEC);      /* (the lock is free: the others run) */
		}
	}
	return problem;
}

static const char *
spmi_read_once(const struct peripheral *p, uint8_t reg, uint8_t *bytes, uint32_t count)
{
	vm_offset_t channel = arb_observer + 0x10000UL * ARB_SYSTEM + 0x80UL * p->channel;
	uint32_t data[2];
	const char *problem;

	if (!p->found) {
		return "no channel";
	}
	problem = transfer(channel, COMMAND_READ | (uint32_t)reg << 4 | (count - 1), 0, false, data);
	if (problem != NULL) {
		return problem;
	}
	for (uint32_t i = 0; i < count; i++) {
		bytes[i] = (uint8_t)(data[i / 4] >> (8 * (i % 4)));
	}
	return NULL;
}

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

static void
find_channel(struct peripheral *p, uint32_t channels)
{
	for (uint32_t n = 0; n < channels; n++) {
		uint32_t map = rd(arb_core + ARB_CHANNEL(n)), owner;

		if (map == 0 || ((map >> 8) & 0xfff) != p->id) {
			continue;
		}
		owner = rd(arb_cnfg + ARB_OWNER(n)) & 7;
		printf("vayu-wled: channel %u is %s (%#x); written by system %u%s\n", n, p->name, map, owner,
		    owner == ARB_SYSTEM ? ", which is us" : "");
		if (!p->found || owner == ARB_SYSTEM) {
			p->found = true;
			p->channel = (uint16_t)n;
			p->writable = owner == ARB_SYSTEM;
		}
	}
	if (!p->found) {
		printf("vayu-wled: no channel of the arbiter is %s\n", p->name);
	}
}

/* ---- writing (vayu_wled=2 only) ------------------------------------------------------------------------ */

static LCK_GRP_DECLARE(wled_lck_grp, "vayu_wled");
static LCK_MTX_DECLARE(wled_lock, &wled_lck_grp);       /* our writes, one caller at a time */
static bool writes_ok, broken;
static uint8_t saved_mod_en;                            /* control 0x46 as found */
static bool use_b;                                      /* the modulator in use: B, else A */
static bool brightness_ok;                              /* the strings agree on one enabled modulator */
static uint32_t max_level = 0xfff;                      /* 12 bits, or 0x7fff with a 15-bit width */
static uint32_t saved_level;                            /* the modulator's brightness as found */
static bool restore_level(void);

static void
give_up(const char *why)
{
	if (!broken) {
		broken = true;
		printf("vayu-wled: %s: no more writing to the WLED for the rest of the run\n", why);
	}
}

/* One allowed register written and read back; false, and no more writing, if it cannot be. */
/*
 * `restore': the one write let through after a failure -- control 0x46 back to bit 7 set, the module
 * on as it was found -- so that a failure while the backlight is off cannot keep the screen dark.
 * The sync register (0x65) is checked by the transfer only: its bits may clear themselves once the
 * modulator has taken the new value (mainline writes it without reading back, qcom-wled.c:350-365).
 */
static bool
put_any(struct peripheral *p, uint8_t reg, uint8_t value, bool restore)
{
	const char *problem = NULL;
	uint8_t back = 0xff;
	bool allowed = false;

	for (size_t i = 0; i < p->allowed_count; i++) {
		allowed |= p->allowed[i] == reg;
	}
	if ((broken && !restore) || !os_atomic_load(&writes_ok, acquire) || !allowed || !p->writable || p->write == 0) {
		give_up(allowed ? "a write that may not be made" : "a register that is not to be written");
		return false;
	}
	if (((rd(arb_core + ARB_CHANNEL(p->channel)) >> 8) & 0xfff) != p->id) {
		give_up("the arbiter's channel is no longer the WLED's");
		return false;
	}
	for (int tries = 0; tries < 3; tries++) {
		crumb("VAYU WLED crumb: write %s (ch %u) reg %#04x <- %#04x, try %d: begins\n", p->name, p->channel, reg, value, tries);
		problem = transfer(p->write, COMMAND_WRITE | (uint32_t)reg << 4, value, true, NULL);
		crumb("VAYU WLED crumb: write %#04x: %s\n", reg, problem != NULL ? problem : "done");
		if (problem == NULL || strcmp(problem, DROPPED) != 0) {
			break;
		}
	}
	if (problem == NULL) {
		crumb("VAYU WLED crumb: read back %#04x\n", reg);
	}
	if (problem != NULL || (problem = spmi_read(p, reg, &back, 1)) != NULL) {
		printf("vayu-wled: %s %#04x <- %#04x: %s\n", p->name, reg, value, problem);
		give_up("a write that failed");
		return false;
	}
	if (back != value && !(p == &sink && reg == 0x65)) {
		printf("vayu-wled: %s %#04x <- %#04x, but it reads %#04x\n", p->name, reg, value, back);
		give_up("a register that did not read back as written");
		return false;
	}
	return true;
}

static bool
put(struct peripheral *p, uint8_t reg, uint8_t value)
{
	return put_any(p, reg, value, false);
}

/* only the bits of `mask' changed; *was: the register before */
static bool
put_bits(struct peripheral *p, uint8_t reg, uint8_t mask, uint8_t value, uint8_t *was)
{
	uint8_t now;

	if (spmi_read(p, reg, &now, 1) != NULL) {
		give_up("a read that failed");
		return false;
	}
	if (was != NULL) {
		*was = now;
	}
	return (now & mask) == (value & mask) || put(p, reg, (uint8_t)((now & ~mask) | (value & mask)));
}

bool
vayu_wled_power(bool on)
{
	uint8_t was = 0;
	bool done = false, known;

	if (!os_atomic_load(&writes_ok, acquire)) {
		return false;
	}
	if (on) {
		vayu_display_power_wake();      /* (display_off_intf=1: the panel's stream back before the light) */
	}
	lck_mtx_lock(&wled_lock);
	known = spmi_read(&ctrl, 0x46, &was, 1) == NULL;
	if (!on) {
		done = known && put_bits(&ctrl, 0x46, 0x80, 0x00, NULL);        /* wled_module_enable: 0x46 bit 7 */
	} else {
		/* on: the module bit as found at the start (set), allowed even after a failure; three tries */
		for (int tries = 0; tries < 3 && !done; tries++) {
			done = put_any(&ctrl, 0x46, (uint8_t)((known ? was : saved_mod_en) | 0x80), true);
		}
	}
	lck_mtx_unlock(&wled_lock);
	if (known) {
		printf("vayu-wled: backlight %s (0x46 %#x -> %#x)%s\n", on ? "on" : "off", was, (was & ~0x80) | (on ? 0x80 : 0),
		    done ? "" : ": NOT DONE");
	} else {
		printf("vayu-wled: backlight %s (0x46 unreadable)%s\n", on ? "on" : "off", done ? "" : ": NOT DONE");
	}
	return done;
}

bool
vayu_wled_brightness(uint32_t permille)
{
	uint32_t value;
	uint8_t lsb = use_b ? 0x63 : 0x53, sync_bit = use_b ? 0x02 : 0x01;
	bool done;

	if (!os_atomic_load(&writes_ok, acquire) || !brightness_ok) {
		return false;
	}
	permille = permille < 1 ? 1 : permille > 1000 ? 1000 : permille;
	value = max_level * permille / 1000;
	value = value < 1 ? 1 : value;
	lck_mtx_lock(&wled_lock);
	/* wled5_set_brightness (l.272-290), then wled5_mod_sync_toggle (l.350-370) */
	done = put(&sink, lsb, (uint8_t)(value & 0xff)) && put(&sink, (uint8_t)(lsb + 1), (uint8_t)(value >> 8)) &&
	    put_bits(&sink, 0x65, 0x03, 0x00, NULL) && put_bits(&sink, 0x65, 0x03, sync_bit, NULL);
	lck_mtx_unlock(&wled_lock);
	{
		static unsigned said;           /* (iOS fades in many steps: the first 20, then every 50th) */

		if (!done || said < 20 || said % 50 == 0) {
			printf("vayu-wled: brightness %u permille = %u of %u (modulator %c)%s\n", permille, value, max_level,
			    use_b ? 'B' : 'A', done ? "" : ": NOT DONE");
		}
		said++;
	}
	return done;
}

/* F41_09_I27_WLED_AOD_FUNC: Safe IPS LCD AOD floor (strictly opt-in behind vayu_wow_aod=1, default 0) */
bool
vayu_wled_set_aod(bool aod_active)
{
	uint32_t wow_aod = 0, aod_pm = VAYU_WLED_AOD_PERMILLE_DEFAULT;
	(void)PE_parse_boot_argn("vayu_wow_aod", &wow_aod, sizeof(wow_aod));
	if (wow_aod == 0 || !aod_active) {
		return false;
	}
	(void)PE_parse_boot_argn("vayu_aod_permille", &aod_pm, sizeof(aod_pm));
	struct vayu_wled_aod_result r = vayu_wled_aod_clamp(aod_pm, true, true, aod_pm, max_level ? max_level : VAYU_WLED_HW_MAX_12BIT);
	return vayu_wled_brightness(r.clamped_permille);
}

/* ---- the look ---------------------------------------------------------------------------------------- */

static void
dump(struct peripheral *p, const char *which)
{
	for (uint8_t reg = 0; reg < 0x80; reg += 8) {
		uint8_t b[8];
		const char *problem = spmi_read(p, reg, b, 8);

		if (problem != NULL) {
			printf("vayu-wled: %s 0x%02x: %s\n", which, reg, problem);
			continue;
		}
		printf("vayu-wled: %s 0x%02x: %02x %02x %02x %02x %02x %02x %02x %02x\n", which, reg, b[0], b[1], b[2], b[3], b[4],
		    b[5], b[6], b[7]);
	}
}

static void
vayu_wled_thread(void *parameter, __unused wait_result_t result)
{
	uint32_t level = (uint32_t)(uintptr_t)parameter, version, channels, start_level = 0, test = 0;
	uint8_t c[0x80], s[0x80];

	printf("vayu-wled: step 1: a look at the PM8150L's WLED (the panel's backlight)\n");
	if (vayu_spmi_fast()) {
		printf("vayu-wled: vayu_spmi_fast=1: a crumb writes the log back at most every %d ms, a transfer waits in %d slices of %u us\n",
		    CRUMB_SYNC_MS, FAST_SLICES, VAYU_SPMI_FAST_POLL_US);
	}
	arb_core = ml_io_map(ARB_CORE_PHYS, ARB_CORE_SIZE);
	arb_cnfg = ml_io_map(ARB_CNFG_PHYS, ARB_CNFG_SIZE);
	arb_observer = ml_io_map(ARB_OBSERVER_PHYS, ARB_OBSERVER_SIZE);
	version = rd(arb_core + ARB_VERSION);
	channels = rd(arb_core + ARB_FEATURES) & 0x7ff;
	if (version < ARB_VERSION_5 || version >= ARB_VERSION_7) {
		printf("vayu-wled: the arbiter is version %#x, not 5: nothing done\n", version);
		goto out;
	}
	if (channels == 0 || channels > ARB_MAX_CHANNELS) {
		channels = ARB_MAX_CHANNELS;
	}
	find_channel(&ctrl, channels);
	find_channel(&sink, channels);
	if (!ctrl.found || !sink.found) {
		goto out;
	}
	dump(&ctrl, "ctrl");
	dump(&sink, "sink");
	for (uint8_t reg = 0; reg < 0x80; reg += 8) {
		if (spmi_read(&ctrl, reg, c + reg, 8) != NULL || spmi_read(&sink, reg, s + reg, 8) != NULL) {
			printf("vayu-wled: the registers cannot be read again: nothing more done\n");
			goto out;
		}
	}
	printf("vayu-wled: type %#x subtype %#x; module %s (0x46 = %#x); fault %#x int_rt %#x; ovp %#x ilim %#x freq %#x\n",
	    c[0x04], c[0x05], (c[0x46] & 0x80) ? "ON" : "off", c[0x46], c[0x08], c[0x10], c[0x4d], c[0x4e], c[0x4c]);
	printf("vayu-wled: sink: strings %#x; MOD_A en %u width %s brightness %u; MOD_B en %u width %s brightness %u; sync %#x\n",
	    (unsigned)(s[0x46] >> 4), (unsigned)(s[0x50] >> 7), s[0x52] & 1 ? "15-bit" : "12-bit", (unsigned)(s[0x53] | s[0x54] << 8),
	    (unsigned)(s[0x60] >> 7), s[0x62] & 1 ? "15-bit" : "12-bit", (unsigned)(s[0x63] | s[0x64] << 8), s[0x65]);
	printf("vayu-wled: sink: MOD_A source %#x, MOD_B source %#x (0: high, 3: external)\n", s[0x51], s[0x61]);
	unsigned on_a = 0, on_b = 0, unknown = 0;

	for (unsigned n = 0; n < 4; n++) {
		uint8_t src = 0xff;                     /* STR_SRC_SEL(n) = 0x73 + 0x10 n (l.143); 1 = B (l.144-146) */
		bool enabled = (s[0x46] >> (4 + n)) & 1; /* CURR_SINK bits 7:4 (l.89-91, wled5_setup l.1129) */
		bool read = spmi_read(&sink, (uint8_t)(0x73 + 0x10 * n), &src, 1) == NULL;

		printf("vayu-wled: string %u: %s, modulator %s (%#x)\n", n, enabled ? "ENABLED" : "off",
		    !read ? "?" : (src & 3) ? "B" : "A", src);
		if (enabled) {
			if (!read) {
				unknown++;
			} else if (src & 3) {
				on_b++;
			} else {
				on_a++;
			}
		}
	}
	saved_mod_en = c[0x46];
	/* the modulator is the one the enabled strings take (mainline wled5_setup, l.1124-1128), and it must be enabled */
	use_b = on_b > 0;
	brightness_ok = unknown == 0 && (on_a == 0) != (on_b == 0) && ((use_b ? s[0x60] : s[0x50]) & 0x80);
	max_level = (use_b ? s[0x62] : s[0x52]) & 1 ? 0x7fff : 0xfff;
	printf("vayu-wled: the strings take modulator %c (%u on A, %u on B, %u unread; A %s, B %s), at most %u: brightness %s\n",
	    use_b ? 'B' : 'A', on_a, on_b, unknown, (s[0x50] & 0x80) ? "on" : "off", (s[0x60] & 0x80) ? "on" : "off", max_level,
	    brightness_ok ? "may be set" : "WILL NOT BE SET (the strings and modulators do not agree)");
	printf("VAYU WLED: the backlight is %s (module %s, %u string(s) enabled, modulator %c %s, brightness %u)\n",
	    (c[0x46] & 0x80) && (on_a + on_b) != 0 && ((use_b ? s[0x60] : s[0x50]) & 0x80) &&
	    (use_b ? (s[0x63] | s[0x64] << 8) : (s[0x53] | s[0x54] << 8)) != 0 ? "LIT" : "NOT LIT",
	    (c[0x46] & 0x80) ? "on" : "off", on_a + on_b, use_b ? 'B' : 'A', ((use_b ? s[0x60] : s[0x50]) & 0x80) ? "on" : "off",
	    use_b ? (unsigned)(s[0x63] | s[0x64] << 8) : (unsigned)(s[0x53] | s[0x54] << 8));
	saved_level = use_b ? (uint32_t)(s[0x63] | s[0x64] << 8) : (uint32_t)(s[0x53] | s[0x54] << 8);
	if (level < 2) {
		printf("vayu-wled: step 1 done, nothing written\n");
		goto out;
	}
	if (!ctrl.writable || !sink.writable) {
		printf("vayu-wled: the channels are not ours to write through: nothing will be written\n");
		goto out;
	}
	crumb("VAYU WLED crumb: level 2: mapping the write channels %u (ctrl) and %u (sink) at %#lx + 0x10000 n\n",
	    ctrl.channel, sink.channel, ARB_CHNLS_PHYS);
	ctrl.write = ml_io_map(ARB_CHNLS_PHYS + 0x10000UL * ctrl.channel, 0x1000);
	sink.write = ml_io_map(ARB_CHNLS_PHYS + 0x10000UL * sink.channel, 0x1000);
	os_atomic_store(&writes_ok, true, release);
	crumb("VAYU WLED crumb: write channels mapped (%#lx, %#lx); the quiesce\n", (unsigned long)ctrl.write,
	    (unsigned long)sink.write);
	if (loader_quiesce_register("vayu_wled", vayu_wled_quiesce) != 0) {
		printf("vayu-wled: no quiesce slot: the backlight could not be put back on the way out: nothing written\n");
		os_atomic_store(&writes_ok, false, release);
		goto out;
	}
	os_atomic_store(&hakios_display_brightness, vayu_wled_brightness, release);
	os_atomic_store(&hakios_display_power, vayu_wled_power, release);
	printf("vayu-wled: writes allowed (module on/off when iOS turns the display off/on, brightness); found 0x46 %#x, "
	    "level %u\n", saved_mod_en, saved_level);
	PE_parse_boot_argn("vayu_wled_level", &start_level, sizeof(start_level));
	if (start_level != 0) {
		vayu_wled_brightness(start_level);
	}
	if (PE_parse_boot_argn("vayu_wled_test", &test, sizeof(test)) && test != 0) {
		/* (not full scale: ak5-p9 began at 1000 permille and hung; the found level is ~120) */
		static const uint32_t steps[3] = { 250, 60, 150 };
		IOSleep(5000);
		crumb("VAYU WLED crumb: test begins (found 0x46 %#x, level %u of %u, modulator %c)\n", saved_mod_en, saved_level,
		    max_level, use_b ? 'B' : 'A');
		for (unsigned i = 0; i < 3; i++) {
			crumb("VAYU WLED crumb: test: brightness %u permille\n", steps[i]);
			bool ok = vayu_wled_brightness(steps[i]);
			printf("VAYU WLED: test: brightness %u permille: %s\n", steps[i], ok ? "written, read back" : "FAILED");
			IOSleep(2000);
		}
		crumb("VAYU WLED crumb: test: module off\n");
		bool off = vayu_wled_power(false);    /* the light first, then the stream (display_off_intf=1) */
		vayu_display_power_state(false);
		printf("VAYU WLED: test: module off: %s\n", off ? "written, read back" : "FAILED");
		IOSleep(2000);
		crumb("VAYU WLED crumb: test: module on\n");
		bool on = vayu_wled_power(true);       /* (vayu_display_power_wake: the stream back first, two frames) */
		vayu_display_power_state(true);
		printf("VAYU WLED: test: module on: %s\n", on ? "written, read back" : "FAILED");
		crumb("VAYU WLED crumb: test: the level as found\n");
		bool back = restore_level();
		printf("VAYU WLED: test: brightness back to %u: %s; test %s\n", saved_level, back ? "written" : "FAILED",
		    off && on && back ? "PASS" : "FAILED");
	}
out:
	/* (returning ends the thread) */
	return;
}

/* the brightness as found (raw value of the modulator in use), through the same checked writes */
static bool
restore_level(void)
{
	uint8_t lsb = use_b ? 0x63 : 0x53, sync_bit = use_b ? 0x02 : 0x01;
	bool done;

	if (!os_atomic_load(&writes_ok, acquire) || !brightness_ok || saved_level == 0) {
		return false;
	}
	lck_mtx_lock(&wled_lock);
	done = put(&sink, lsb, (uint8_t)(saved_level & 0xff)) && put(&sink, (uint8_t)(lsb + 1), (uint8_t)(saved_level >> 8)) &&
	    put_bits(&sink, 0x65, 0x03, 0x00, NULL) && put_bits(&sink, 0x65, 0x03, sync_bit, NULL);
	lck_mtx_unlock(&wled_lock);
	return done;
}

/*
 * On the way to the loader (interrupts off, no lock can be waited for): the module bit as found, so that UEFI's screen
 * after the run is lit. Raw arbiter writes, one try each, no read back: what can be done there.
 */
void
vayu_wled_quiesce(void)
{
	if (!os_atomic_load(&writes_ok, acquire) || ctrl.write == 0) {
		return;
	}
	*(volatile uint32_t *)(ctrl.write + CHANNEL_WDATA0) = (uint32_t)(saved_mod_en | 0x80);
	*(volatile uint32_t *)(ctrl.write + CHANNEL_COMMAND) = COMMAND_WRITE | (uint32_t)0x46 << 4;
	(void)wait_done(ctrl.write, TRANSFER_TIMEOUT_US);
}

static void
vayu_wled_start(void)
{
	thread_t thread;
	uint32_t level = 0;

	if (!PE_parse_boot_argn("vayu_wled", &level, sizeof(level)) || level == 0) {
		return;
	}
	if (!vayu_display_hw_present()) {
		printf("vayu-wled: not the phone (/arm-io is not \"vayu\"): no PMIC to look at\n");
		return;
	}
	if (kernel_thread_start(vayu_wled_thread, (void *)(uintptr_t)level, &thread) != KERN_SUCCESS) {
		printf("vayu-wled: the thread cannot be started\n");
		return;
	}
	thread_deallocate(thread);
}

VAYU_HOOK(VAYU_PHASE_BEFORE_ROOT, wled, vayu_wled_start);
