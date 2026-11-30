/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 *
 * (:99-125), the observer read (spmi_read, :176-215) and hakios_spmi_peek() (:245-290). There the buttons' driver
 * mapped the arbiter (buttons=1) and peek answered false without it; this tree has no buttons driver, so the peek maps
 * the arbiter itself on its first call, checks its version as the buttons' step 1 and bsd/dev/vayu_wled.c do, and asks
 * again for a transfer the arbiter dropped (twice at most), as vayu_wled.c does (B-CPUF).
 */
/*
 * VAYU: one PMIC register read through the SPMI arbiter (version 5) of the SM8150, for drivers that only look at a
 * PMIC: bsd/dev/vayu_cpufreq.c's thermal throttle (the PMICs' temperature alarms, the charger port's type and the
 * battery's charge for the SDP hold) and bsd/dev/vayu_buttons.c (the keys, buttons=1). Nothing here runs by itself:
 * the first hakios_spmi_peek() maps the arbiter.
 *
 * Read only. Reads go through the "observer" channels, which every system on the chip has for every peripheral,
 * whoever owns it; the one thing written is the observer channel's command word that asks the arbiter for a read.
 * No PMIC register is written, and no write channel is mapped. One transfer at a time, whoever asks: under
 * hakios_spmi_lock() (bsd/dev/vayu_locks.c), which vayu_wled.c takes for its own transfers too.
 *
 * vayu_spmi_fast=1 (default 0): the wait for the arbiter's answer is cut in FAST_SLICES polls of VAYU_SPMI_FAST_POLL_US,
 * the lock given back between them and the pause spent outside it (delay_for_interval), so the wait holds preemption off
 * for 200 us at a time instead of READ_TIMEOUT_US on end -- a stalled arbiter (a foreign master, a PMIC asleep) then
 * cannot trip the preemption watchdog of a 7-processor run. The whole wait stays READ_TIMEOUT_US, so a slow transfer is
 * still waited for. 0: one poll of READ_TIMEOUT_US, as A-K5 had it.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/vayu_dma_compat.h>
#include <sys/vayu_locks.h>
#include <sys/vayu_mdp.h>
#include <sys/vayu_spmi.h>
#include <sys/vayu_12377_abi.h>

#define ARB_CORE_PHYS           0x0c440000UL    /* "core": the version, and which peripheral each channel is */
#define ARB_CORE_SIZE           0x1100UL
#define ARB_OBSERVER_PHYS       0x0e600000UL    /* "obsrvr": 0x10000 per system, 0x80 per channel in it */
#define ARB_OBSERVER_SIZE       0x10000UL       /* ours is the first */
#define ARB_SYSTEM              0               /* who we are to the arbiter: the device tree's "qcom,ee" */

#define ARB_VERSION             0x000
#define ARB_VERSION_5           0x50000000u     /* what follows is version 5's; 7 moved things again */
#define ARB_VERSION_7           0x70000000u
#define ARB_FEATURES            0x004           /* [10:0] the number of channels */
#define ARB_CHANNEL(n)          (0x900 + 4 * (n))       /* core: [19:8] slave and peripheral */
#define ARB_MAX_CHANNELS        512

#define OBSERVER_COMMAND        0x00
#define OBSERVER_STATUS         0x08
#define OBSERVER_DATA0          0x18            /* the bytes read, the first in the lowest byte */
#define STATUS_DONE             0x1
#define STATUS_FAILURE          0x2
#define STATUS_DENIED           0x4
#define STATUS_DROPPED          0x8
#define COMMAND_READ            (1u << 27)      /* "extended register read long"; [11:4] register, [2:0] bytes - 1 */
#define READ_TIMEOUT_US         VAYU_SPMI_WAIT_US       /* a read takes some tens of microseconds */
#define FAST_SLICES             (READ_TIMEOUT_US / (2 * VAYU_SPMI_FAST_POLL_US))        /* 5: one polls, the next waits outside the lock */
#define NO_ANSWER               "no answer from the arbiter"
#define PEEK_KEPT               16              /* peripherals looked up (the thermal throttle asks for 5, the keys 2) */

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

static LCK_GRP_DECLARE(vayu_spmi_grp, "vayu-spmi");
static LCK_MTX_DECLARE(peek_lock, &vayu_spmi_grp);     /* the mapping and the channels looked up (may sleep) */

static vm_offset_t arb_core, arb_observer;
static uint32_t arb_channels;
static int arb_state;                                   /* 0 not looked at; 1 version 5, mapped; -1 not to be used */

static struct {
	uint16_t id;                                    /* slave << 8 | peripheral */
	uint16_t channel;
	bool found;
} kept[PEEK_KEPT];
static unsigned kept_count;

/* Under peek_lock: the arbiter mapped and its version checked, once. */
static bool
arb_ready(void)
{
	uint32_t found_version;

	if (arb_state != 0) {
		return arb_state > 0;
	}
	arb_state = -1;
	if (!vayu_display_hw_present()) {
		printf("vayu-spmi: not the phone (/arm-io is not \"vayu\"): no PMIC is read\n");
		return false;
	}
	arb_core = ml_io_map(ARB_CORE_PHYS, ARB_CORE_SIZE);
	arb_observer = ml_io_map(ARB_OBSERVER_PHYS, ARB_OBSERVER_SIZE);
	if (arb_core == 0 || arb_observer == 0) {
		printf("vayu-spmi: the arbiter cannot be mapped: no PMIC is read\n");
		return false;
	}
	found_version = rd(arb_core + ARB_VERSION);
	if (found_version < ARB_VERSION_5 || found_version >= ARB_VERSION_7) {
		printf("vayu-spmi: the arbiter is version %#x, not 5: no PMIC is read\n", found_version);
		return false;
	}
	arb_channels = rd(arb_core + ARB_FEATURES) & 0x7ff;
	if (arb_channels == 0 || arb_channels > ARB_MAX_CHANNELS) {
		arb_channels = ARB_MAX_CHANNELS;
	}
	arb_state = 1;
	printf("vayu-spmi: arbiter version %#x, %u channels: PMIC registers read through observer channels only\n", found_version,
	    arb_channels);
	if (vayu_spmi_fast()) {
		printf("vayu-spmi: vayu_spmi_fast=1: a transfer waits in %d slices of %u us, the lock given back between them\n",
		    FAST_SLICES, VAYU_SPMI_FAST_POLL_US);
	}
	return true;
}

/* One poll of the arbiter, the lock taken for this and nothing else; NULL, or what went wrong. */
static const char *
observer_poll(vm_offset_t observer, uint8_t reg, uint32_t timeout_us, bool issue, uint8_t *value)
{
	uint64_t start = mach_absolute_time(), interval;
	uint32_t status, data;

	nanoseconds_to_absolutetime(timeout_us * (uint64_t)NSEC_PER_USEC, &interval);
	hakios_spmi_lock();
	if (issue) {
		wr(observer + OBSERVER_COMMAND, COMMAND_READ | (uint32_t)reg << 4);    /* (one byte: [2:0] = 0) */
	}
	do {
		status = rd(observer + OBSERVER_STATUS);
	} while (!(status & STATUS_DONE) && mach_absolute_time() - start < interval);
	data = rd(observer + OBSERVER_DATA0);
	hakios_spmi_unlock();
	if (!(status & STATUS_DONE)) {
		return NO_ANSWER;
	} else if (status & STATUS_DENIED) {
		return "the arbiter refuses";
	} else if (status & STATUS_FAILURE) {
		return "the transfer failed";
	} else if (status & STATUS_DROPPED) {
		return "the transfer was dropped";
	}
	*value = (uint8_t)data;
	return NULL;
}

/* One register through the observer channel; NULL, or what went wrong. */
static const char *
observer_read(uint16_t channel, uint8_t reg, uint8_t *value)
{
	vm_offset_t observer = arb_observer + 0x10000UL * ARB_SYSTEM + 0x80UL * channel;
	int fast = vayu_spmi_fast();
	int slices = fast ? FAST_SLICES : 1;
	const char *problem;

	for (int i = 0; i < slices; i++) {
		problem = observer_poll(observer, reg, fast ? VAYU_SPMI_FAST_POLL_US : READ_TIMEOUT_US, i == 0, value);
		if (problem == NULL || strcmp(problem, NO_ANSWER) != 0) {
			return problem;
		}
		if (i + 1 < slices) {
			delay_for_interval(VAYU_SPMI_FAST_POLL_US, NSEC_PER_USEC);      /* (the lock is free: the others run) */
		}
	}
	return problem;
}

bool
hakios_spmi_peek(uint16_t id, uint8_t reg, uint8_t *value)
{
	uint16_t channel = 0;
	bool found = false;
	const char *problem = NULL;

	if (!ml_get_interrupts_enabled()) {
		return false;                   /* (a mutex, and the first call maps: not with interrupts off) */
	}
	lck_mtx_lock(&peek_lock);
	if (!arb_ready()) {
		lck_mtx_unlock(&peek_lock);
		return false;
	}
	for (unsigned i = 0; i < kept_count; i++) {
		if (kept[i].id == id) {
			found = kept[i].found;
			channel = kept[i].channel;
			goto known;
		}
	}
	if (kept_count >= PEEK_KEPT) {
		lck_mtx_unlock(&peek_lock);
		return false;
	}
	/* (as Linux and the 8796 line choose for a read: the first channel that is that peripheral's) */
	for (uint32_t n = 0; n < arb_channels && !found; n++) {
		uint32_t map = rd(arb_core + ARB_CHANNEL(n));

		if (map != 0 && ((map >> 8) & 0xfff) == id) {
			found = true;
			channel = (uint16_t)n;
		}
	}
	kept[kept_count].id = id;
	kept[kept_count].channel = channel;
	kept[kept_count].found = found;
	kept_count++;                           /* (kept even if not found: not looked for again) */
	if (!found) {
		printf("vayu-spmi: no channel of the arbiter is slave %u peripheral %#x\n", id >> 8, id & 0xff);
	}
known:
	lck_mtx_unlock(&peek_lock);
	if (!found) {
		return false;
	}
	for (int tries = 0; tries < 3; tries++) {
		problem = observer_read(channel, reg, value);
		if (problem == NULL || strcmp(problem, "the transfer was dropped") != 0) {
			break;
		}
	}
	return problem == NULL;
}

/* vayu_pon_ro=1 (default 0): Gen2 qpnp-power-on.c, one snapshot; no PMIC write channels. */
static void
vayu_pon_start(void)
{
	uint32_t on = 0;
	static const uint8_t regs[] = { 0x05, 0xc0, 0xc2, 0xc5, 0xc7, 0xc8, 0xc9, 0xca };

	if (!PE_parse_boot_argn("vayu_pon_ro", &on, sizeof(on)) || !on || !vayu_display_hw_present()) {
		return;
	}
	for (uint16_t sid = 0; sid <= 4; sid += 2) {
		for (unsigned i = 0; i < sizeof(regs); i++) {
			uint8_t value = 0;
			bool ok = hakios_spmi_peek((sid << 8) | 8, regs[i], &value);
			printf("pon-ro: sid%u reg=%#x value=%#x %s\n", sid, 0x800 | regs[i], value, ok ? "ok" : "UNREAD");
		}
	}
}
VAYU_HOOK(VAYU_PHASE_AFTER_DEVFS, pon_ro, vayu_pon_start);
