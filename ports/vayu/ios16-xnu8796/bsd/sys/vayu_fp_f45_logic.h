/*
 * vayu_fp_f45_logic.h -- Pure freestanding C11/C++17 hardware-accurate Touch ID logic
 *   for Round F45-01 on POCO X3 Pro (vayu, Qualcomm SM8150, Goodix GF3626 / gfvayu TA)
 *   across BOTH iOS 16.5 (XNU-8796) and iOS 27 (XNU-12377).
 *
 * Root causes fixed (zero libc / Apple / XNU-only dependencies):
 *   1. Opt-in umbrella & explicit `=0` override precedence (`vayu_fp_f45=1` / `vayu_f45=1`,
 *      default OFF when unset/0; explicit `<flag>=0` ALWAYS overrides umbrella).
 *   2. SPI / DMA / SFS bus-garbage rejection (all-0x00 and all-0xFF frames/IDs/blobs).
 *   3. GPIO 120 (TLMM SOUTH, active-HIGH rising-edge) IRQ edge-debounce, bounded pre-auth
 *      drain, stuck-HIGH fault detector, and mandatory finger-lift (`WAIT_LIFT`) gate
 *      (eliminates the perpetual `allow_high=true` storm & side-power-button lock bounce).
 *   4. Goodix `GF_CMD_IRQ` multi-step result accumulator:
 *      - Fixes `best_fid=0` freeze on pass 0 overwriting real `fid!=0` from later steps.
 *      - Fixes `ta_rc_err` poisoning a successful final match.
 *      - Classifies `GF_IRQ_RESET/FDT_UP/NAV/UPDATE_BASE` as non-image (never mismatch).
 *      - Maps quality errors (`1094..1099`, `1062`) to silent `-EAGAIN`, never `-ENOENT`.
 *   5. Clean-air FDT baseline drift storm detector & automatic recalibration trigger
 *      (detects drifted/corrupted `gf_fdt_base.so` firing on empty air and suppresses
 *      phantom `-ENOENT` while recalibrating on clean air).
 *   6. Late-mount GPFILE preload -> `GF_CMD_SET_ACTIVE_GROUP(0)` template reload trigger
 *      (fixes 0 templates loaded in TZ RAM when `/private/var` mounts after bringup).
 *   7. `vayu_biod.c` strict NO-PHANTOM-NO_MATCH auth classifier & match state machine:
 *      - Exhausted transient errors (`-EIO`, `-EBUSY`, `-ETIMEDOUT`, `rc > 0`) emit
 *        `BK_STATUS_CANCELLED`, NEVER rewrite to `-ENOENT` / `matchResult:nil`.
 *      - Fatal errors (`-EINVAL`, `-ENOTCONN`, `-ENOTTY`, `-EACCES`, `-EPERM`, `-ENOSYS`,
 *        `-ENODEV`, `-EBADF`, `-ENXIO`, unknown `<0`) abort cleanly without `matchResult:nil`.
 *      - Portable Darwin/XNU + host errno map for cross-OS verification.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _SYS_VAYU_FP_F45_LOGIC_H_
#define _SYS_VAYU_FP_F45_LOGIC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__GNUC__) || defined(__clang__)
#define VAYU_FP_F45_INLINE static inline __attribute__((unused))
#else
#define VAYU_FP_F45_INLINE static inline
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Opt-In Boot-Arg & Umbrella Gate Resolution (Explicit `=0` Always Wins)
 * ============================================================================ */

struct vayu_fp_f45_boot_inputs {
	bool     has_f45;
	uint32_t f45;
	bool     has_fp_f45;
	uint32_t fp_f45;
	bool     has_f43;
	uint32_t f43;
	bool     has_bio_f41;
	uint32_t bio_f41;
	bool     has_bio27;
	uint32_t bio27;
	bool     has_f38;
	uint32_t f38;
	bool     has_f39_hw;
	uint32_t f39_hw;
	bool     has_bio_sleep_fix;
	uint32_t bio_sleep_fix;
	bool     has_fdt_recal;
	uint32_t fdt_recal;
};

struct vayu_fp_f45_cfg {
	bool     f45_enabled;        /* IRQ debounce + lift gate + GF_IRQ acc + no-phantom biod */
	bool     bio_sleep_fix;      /* userland vayu_biod transient silent retry (no -ENOENT) */
	bool     fdt_auto_recal;     /* auto-invalidate stale gf_fdt_base.so on air-drift storm */
	uint8_t  lift_low_samples;   /* consecutive LOW samples required before arming (default 2) */
	uint8_t  edge_high_samples;  /* consecutive HIGH samples to confirm rising edge (default 2) */
	uint8_t  max_pre_drains;     /* max GF_CMD_IRQ drains before declaring STUCK_HIGH (default 2) */
	uint8_t  biod_max_retries;   /* bounded silent transient retries in vayu_biod (default 6) */
};

VAYU_FP_F45_INLINE void
vayu_fp_f45_resolve_cfg(const struct vayu_fp_f45_boot_inputs *in,
    struct vayu_fp_f45_cfg *out)
{
	bool umbrella_f45;
	bool umbrella_sleep;

	if (out == NULL) {
		return;
	}
	out->f45_enabled = false;
	out->bio_sleep_fix = false;
	out->fdt_auto_recal = false;
	out->lift_low_samples = 2u;
	out->edge_high_samples = 2u;
	out->max_pre_drains = 2u;
	out->biod_max_retries = 6u;

	if (in == NULL) {
		return;
	}

	/* Core F45 gate: explicit vayu_fp_f45={0,1} always wins over vayu_f45=1 */
	umbrella_f45 = (in->has_f45 && in->f45 != 0u);
	if (in->has_fp_f45) {
		out->f45_enabled = (in->fp_f45 != 0u);
	} else {
		out->f45_enabled = umbrella_f45;
	}

	/* FDT auto-recalibration follows f45_enabled unless explicitly overridden */
	if (in->has_fdt_recal) {
		out->fdt_auto_recal = (in->fdt_recal != 0u);
	} else {
		out->fdt_auto_recal = out->f45_enabled;
	}

	/* Userland sleep/no-phantom guard: explicit vayu_bio_sleep_fix={0,1} always wins */
	umbrella_sleep = out->f45_enabled ||
	    (in->has_f43 && in->f43 != 0u) ||
	    (in->has_bio_f41 && in->bio_f41 != 0u) ||
	    (in->has_bio27 && in->bio27 != 0u) ||
	    (in->has_f38 && in->f38 != 0u) ||
	    (in->has_f39_hw && in->f39_hw != 0u);
	if (in->has_bio_sleep_fix) {
		out->bio_sleep_fix = (in->bio_sleep_fix != 0u);
	} else {
		out->bio_sleep_fix = umbrella_sleep;
	}
}

/* ============================================================================
 * 2. SPI / DMA / SFS Bus-Garbage Rejection (All-0x00 and All-0xFF)
 * ============================================================================ */

/*
 * Return true iff `buf[0..len-1]` is empty, NULL, all-0x00, or all-0xFF
 * (floating/unpowered MISO, TZ XPU-blocked SE3 read, or dead DMA buffer).
 */
VAYU_FP_F45_INLINE bool
vayu_fp_f45_buf_is_bus_garbage(const uint8_t *buf, size_t len)
{
	bool all_zero = true;
	bool all_ff = true;

	if (buf == NULL || len == 0u) {
		return true;
	}
	for (size_t i = 0u; i < len; i++) {
		if (buf[i] != 0x00u) {
			all_zero = false;
		}
		if (buf[i] != 0xffu) {
			all_ff = false;
		}
		if (!all_zero && !all_ff) {
			return false;
		}
	}
	return true;
}

/* Valid Goodix chip ID: rejects 0x00000000 and 0xffffffff dead-bus reads */
VAYU_FP_F45_INLINE bool
vayu_fp_f45_chip_id_valid(uint32_t chip_id)
{
	return chip_id != 0x00000000u && chip_id != 0xffffffffu;
}

/* Valid Goodix finger ID: rejects 0 and 0xffffffff DMA/uninitialized garbage */
VAYU_FP_F45_INLINE bool
vayu_fp_f45_finger_id_valid(uint32_t finger_id)
{
	return finger_id != 0x00000000u && finger_id != 0xffffffffu;
}

/*
 * Validate an SFS calibration/baseline blob (`gf_fdt_base.so`, `gf_calibration.so`,
 * `gf_otp_info.so`, `gf_nav_base.so`) on preload so a truncated or all-0x00/all-0xFF
 * file cannot poison Goodix FDT thresholds on empty air.
 */
VAYU_FP_F45_INLINE bool
vayu_fp_f45_sfs_blob_valid(const uint8_t *data, size_t len, size_t min_len)
{
	if (data == NULL || len < min_len || len == 0u) {
		return false;
	}
	return !vayu_fp_f45_buf_is_bus_garbage(data, len);
}

/* ============================================================================
 * 3. GPIO 120 IRQ Edge-Debounce, Stuck-HIGH Detector & Mandatory Finger-Lift SM
 * ============================================================================ */

enum vayu_fp_f45_irq_state {
	VAYU_FP_F45_IRQ_WAIT_LIFT  = 0, /* Require stable LOW (finger lifted / air idle) */
	VAYU_FP_F45_IRQ_ARMED      = 1, /* Clean idle LOW seen; waiting for rising edge */
	VAYU_FP_F45_IRQ_DEBOUNCING = 2, /* Rising edge seen; confirming sustained HIGH */
	VAYU_FP_F45_IRQ_TRIGGERED  = 3, /* Debounced real touch event ready for GF_CMD_IRQ */
	VAYU_FP_F45_IRQ_STUCK_HIGH = 4  /* Line stuck HIGH past max drains: HW/FDT fault */
};

enum vayu_fp_f45_irq_action {
	VAYU_FP_F45_ACT_NONE       = 0, /* Keep polling */
	VAYU_FP_F45_ACT_DRAIN      = 1, /* Line still HIGH during WAIT_LIFT: drain via GF_CMD_IRQ */
	VAYU_FP_F45_ACT_CAPTURE    = 2, /* Genuine debounced rising edge: invoke GF_CMD_IRQ */
	VAYU_FP_F45_ACT_FAULT_BACKOFF = 3 /* Stuck-HIGH fault: do NOT emit NO_MATCH; recal/backoff */
};

struct vayu_fp_f45_irq_sm {
	enum vayu_fp_f45_irq_state state;
	uint8_t  low_streak;
	uint8_t  high_streak;
	uint8_t  drain_attempts;
	uint8_t  lift_low_needed;
	uint8_t  edge_high_needed;
	uint8_t  max_drains;
	uint32_t stuck_high_samples;
	uint32_t drain_interval_samples;
};

VAYU_FP_F45_INLINE void
vayu_fp_f45_irq_init(struct vayu_fp_f45_irq_sm *sm, uint8_t lift_low_needed,
    uint8_t edge_high_needed, uint8_t max_drains, uint32_t drain_interval_samples)
{
	if (sm == NULL) {
		return;
	}
	sm->state = VAYU_FP_F45_IRQ_WAIT_LIFT;
	sm->low_streak = 0u;
	sm->high_streak = 0u;
	sm->drain_attempts = 0u;
	sm->lift_low_needed = (lift_low_needed == 0u) ? 2u : lift_low_needed;
	sm->edge_high_needed = (edge_high_needed == 0u) ? 2u : edge_high_needed;
	sm->max_drains = (max_drains == 0u) ? 2u : max_drains;
	sm->stuck_high_samples = 0u;
	sm->drain_interval_samples = (drain_interval_samples == 0u) ? 5u : drain_interval_samples;
}

/*
 * Call after a match, mismatch, or cancel so the next attempt ALWAYS requires
 * the finger to lift cleanly (stable LOW) before re-arming.
 */
VAYU_FP_F45_INLINE void
vayu_fp_f45_irq_require_lift(struct vayu_fp_f45_irq_sm *sm)
{
	if (sm == NULL) {
		return;
	}
	sm->state = VAYU_FP_F45_IRQ_WAIT_LIFT;
	sm->low_streak = 0u;
	sm->high_streak = 0u;
	sm->drain_attempts = 0u;
	sm->stuck_high_samples = 0u;
}

/*
 * Feed one GPIO 120 level sample (0 = LOW idle, non-zero = HIGH active).
 * Guarantees:
 *   - Idle air (level == 0) NEVER triggers CAPTURE.
 *   - Single-sample EMI/noise spikes (0 -> 1 -> 0) NEVER trigger CAPTURE.
 *   - Stuck-HIGH floating/faulty IRQ NEVER triggers CAPTURE (enters STUCK_HIGH after max_drains).
 *   - Power-button lock press (initially HIGH) is drained & waits for lift -> 0 false triggers.
 *   - Genuine finger (stable LOW -> sustained HIGH) triggers CAPTURE exactly ONCE until lift.
 */
VAYU_FP_F45_INLINE enum vayu_fp_f45_irq_action
vayu_fp_f45_irq_sample(struct vayu_fp_f45_irq_sm *sm, int level)
{
	bool high = (level != 0);

	if (sm == NULL) {
		return VAYU_FP_F45_ACT_NONE;
	}

	switch (sm->state) {
	case VAYU_FP_F45_IRQ_WAIT_LIFT:
		if (!high) {
			sm->stuck_high_samples = 0u;
			sm->drain_attempts = 0u;
			if (sm->low_streak < 255u) {
				sm->low_streak++;
			}
			if (sm->low_streak >= sm->lift_low_needed) {
				sm->state = VAYU_FP_F45_IRQ_ARMED;
				sm->high_streak = 0u;
			}
			return VAYU_FP_F45_ACT_NONE;
		}
		/* Line is HIGH while waiting for lift/air-idle */
		sm->low_streak = 0u;
		sm->stuck_high_samples++;
		if (sm->stuck_high_samples == 1u ||
		    (sm->stuck_high_samples % sm->drain_interval_samples) == 0u) {
			if (sm->drain_attempts < sm->max_drains) {
				sm->drain_attempts++;
				return VAYU_FP_F45_ACT_DRAIN;
			}
			sm->state = VAYU_FP_F45_IRQ_STUCK_HIGH;
			return VAYU_FP_F45_ACT_FAULT_BACKOFF;
		}
		return VAYU_FP_F45_ACT_NONE;

	case VAYU_FP_F45_IRQ_STUCK_HIGH:
		if (!high) {
			/* Pin finally recovered to LOW -> require full lift settle before arming */
			sm->state = VAYU_FP_F45_IRQ_WAIT_LIFT;
			sm->low_streak = 1u;
			sm->drain_attempts = 0u;
			sm->stuck_high_samples = 0u;
			if (sm->low_streak >= sm->lift_low_needed) {
				sm->state = VAYU_FP_F45_IRQ_ARMED;
			}
			return VAYU_FP_F45_ACT_NONE;
		}
		sm->stuck_high_samples++;
		return VAYU_FP_F45_ACT_FAULT_BACKOFF;

	case VAYU_FP_F45_IRQ_ARMED:
		if (!high) {
			sm->high_streak = 0u;
			return VAYU_FP_F45_ACT_NONE;
		}
		/* Rising edge observed after confirmed LOW */
		sm->high_streak = 1u;
		if (sm->high_streak >= sm->edge_high_needed) {
			sm->state = VAYU_FP_F45_IRQ_TRIGGERED;
			return VAYU_FP_F45_ACT_CAPTURE;
		}
		sm->state = VAYU_FP_F45_IRQ_DEBOUNCING;
		return VAYU_FP_F45_ACT_NONE;

	case VAYU_FP_F45_IRQ_DEBOUNCING:
		if (!high) {
			/* Glitch fell back to LOW before debounce completed -> reject noise */
			sm->state = VAYU_FP_F45_IRQ_ARMED;
			sm->high_streak = 0u;
			return VAYU_FP_F45_ACT_NONE;
		}
		if (sm->high_streak < 255u) {
			sm->high_streak++;
		}
		if (sm->high_streak >= sm->edge_high_needed) {
			sm->state = VAYU_FP_F45_IRQ_TRIGGERED;
			return VAYU_FP_F45_ACT_CAPTURE;
		}
		return VAYU_FP_F45_ACT_NONE;

	case VAYU_FP_F45_IRQ_TRIGGERED:
		/* Stay latched until caller completes handling & calls require_lift() */
		return VAYU_FP_F45_ACT_NONE;
	}

	return VAYU_FP_F45_ACT_NONE;
}

/* ============================================================================
 * 4. Goodix `GF_CMD_IRQ` Multi-Step Accumulator & IRQ Type Classifier
 * ============================================================================ */

/* Goodix Milan-F / GF3626 `irq_type` bitmask definitions */
#define VAYU_FP_F45_GF_IRQ_RESET       0x0001u
#define VAYU_FP_F45_GF_IRQ_FDT_DOWN    0x0002u
#define VAYU_FP_F45_GF_IRQ_FDT_UP      0x0004u
#define VAYU_FP_F45_GF_IRQ_NAV         0x0008u
#define VAYU_FP_F45_GF_IRQ_UPDATE_BASE 0x0010u
#define VAYU_FP_F45_GF_IRQ_IMAGE       0x0080u

/* Goodix TA result codes */
#define VAYU_FP_F45_GF_ERR_SENSOR_NA   1062
#define VAYU_FP_F45_GF_ERR_NOT_MATCH   1064
#define VAYU_FP_F45_GF_ERR_QUAL_MIN    1094
#define VAYU_FP_F45_GF_ERR_QUAL_MAX    1099

enum vayu_fp_f45_gf_outcome {
	VAYU_FP_F45_GF_NON_IMAGE     = 0, /* RESET / FDT_UP / NAV / UPDATE_BASE / irq==0: ignore */
	VAYU_FP_F45_GF_MATCH         = 1, /* Real TA match: IMAGE + ta_rc==0 + valid fid */
	VAYU_FP_F45_GF_MISMATCH      = 2, /* Genuine wrong finger: IMAGE + ta_rc==1064 */
	VAYU_FP_F45_GF_QUALITY_RETRY = 3, /* Partial/wet/blurry/sensor-busy: silent -EAGAIN */
	VAYU_FP_F45_GF_GARBAGE       = 4  /* All-0xFF DMA/SPI garbage: transient EIO, never match */
};

struct vayu_fp_f45_gf_irq_acc {
	bool     have_image;
	bool     have_match;
	bool     saw_garbage;
	uint32_t irq_type;
	uint32_t op;
	uint32_t mode;
	uint32_t grp;
	uint32_t fid;
	uint32_t rem;
	int32_t  last_ta_rc;
	int32_t  image_ta_rc;
	int32_t  match_ta_rc;
};

VAYU_FP_F45_INLINE void
vayu_fp_f45_gf_acc_init(struct vayu_fp_f45_gf_irq_acc *acc)
{
	if (acc == NULL) {
		return;
	}
	acc->have_image = false;
	acc->have_match = false;
	acc->saw_garbage = false;
	acc->irq_type = 0u;
	acc->op = 0u;
	acc->mode = 0u;
	acc->grp = 0u;
	acc->fid = 0u;
	acc->rem = 0u;
	acc->last_ta_rc = 0;
	acc->image_ta_rc = 0;
	acc->match_ta_rc = 0;
}

/*
 * Feed one pass of `vayu_fp_ta_gf_irq()` (steps 1..7) into the accumulator.
 * Fixes TWO real bugs from `vayu_fp_ta.c:2182-2215`:
 *   1. Pass 0 (`step=GET_IRQ`) often reports `irq_type=0x80, fid=0` before `GET_IMG`/`PROCESS`
 *      fills `fid`. Previously `&& !have_best` froze `best_fid=0` and overwrote `fid` if a
 *      subsequent `CLEAR_IRQ` pass cleared `irq_type` to 0! Now a real match (`ta_rc==0 &&
 *      valid fid`) ALWAYS wins and is never overwritten by pass 0 or a later `CLEAR_IRQ` pass.
 *   2. An intermediate pass's non-zero `ta_rc` can no longer poison a later authoritative
 *      `ta_rc == 0 && valid fid` match.
 */
VAYU_FP_F45_INLINE void
vayu_fp_f45_gf_acc_feed(struct vayu_fp_f45_gf_irq_acc *acc,
    uint32_t irq_type, uint32_t op, uint32_t mode, uint32_t grp,
    uint32_t fid, uint32_t rem, int32_t ta_rc)
{
	if (acc == NULL) {
		return;
	}
	/* Reject all-0xFF DMA/SPI bus garbage immediately */
	if (irq_type == 0xffffffffu || fid == 0xffffffffu) {
		acc->saw_garbage = true;
		return;
	}

	acc->last_ta_rc = ta_rc;

	/* Authoritative match: valid finger_id with ta_rc == 0 (even if CLEAR_IRQ cleared irq_type) */
	if (ta_rc == 0 && vayu_fp_f45_finger_id_valid(fid) &&
	    ((irq_type & VAYU_FP_F45_GF_IRQ_IMAGE) != 0u || acc->have_image)) {
		acc->have_image = true;
		acc->have_match = true;
		acc->irq_type = (irq_type != 0u) ? irq_type : (acc->irq_type | VAYU_FP_F45_GF_IRQ_IMAGE);
		acc->op = op;
		acc->mode = mode;
		acc->grp = grp;
		acc->fid = fid;
		acc->rem = rem;
		acc->match_ta_rc = 0;
		acc->image_ta_rc = 0;
		return;
	}

	/* Otherwise record latest IMAGE pass unless a match was already locked in */
	if ((irq_type & VAYU_FP_F45_GF_IRQ_IMAGE) != 0u && !acc->have_match) {
		acc->have_image = true;
		acc->irq_type = irq_type;
		acc->op = op;
		acc->mode = mode;
		acc->grp = grp;
		acc->fid = fid;
		acc->rem = rem;
		acc->image_ta_rc = ta_rc;
		return;
	}

	/* If an image was already seen and a later PROCESS pass reports mismatch/quality rc */
	if (acc->have_image && !acc->have_match && ta_rc != 0) {
		acc->image_ta_rc = ta_rc;
		return;
	}

	/* No image yet: record latest non-image IRQ metadata (RESET, FDT_UP, NAV, etc.) */
	if (!acc->have_image && !acc->have_match) {
		acc->irq_type = irq_type;
		acc->op = op;
		acc->mode = mode;
		acc->grp = grp;
		acc->fid = fid;
		acc->rem = rem;
	}
}

VAYU_FP_F45_INLINE enum vayu_fp_f45_gf_outcome
vayu_fp_f45_gf_acc_finalize(const struct vayu_fp_f45_gf_irq_acc *acc,
    uint32_t *irq_type_out, uint32_t *fid_out, int32_t *ta_rc_out)
{
	if (acc == NULL) {
		return VAYU_FP_F45_GF_GARBAGE;
	}
	if (acc->saw_garbage && !acc->have_match) {
		if (irq_type_out != NULL) *irq_type_out = 0xffffffffu;
		if (fid_out != NULL) *fid_out = 0u;
		if (ta_rc_out != NULL) *ta_rc_out = -1;
		return VAYU_FP_F45_GF_GARBAGE;
	}
	if (acc->have_match && vayu_fp_f45_finger_id_valid(acc->fid)) {
		if (irq_type_out != NULL) *irq_type_out = acc->irq_type;
		if (fid_out != NULL) *fid_out = acc->fid;
		if (ta_rc_out != NULL) *ta_rc_out = 0;
		return VAYU_FP_F45_GF_MATCH;
	}
	if (!acc->have_image) {
		if (irq_type_out != NULL) *irq_type_out = acc->irq_type;
		if (fid_out != NULL) *fid_out = 0u;
		if (ta_rc_out != NULL) *ta_rc_out = acc->last_ta_rc;
		return VAYU_FP_F45_GF_NON_IMAGE;
	}

	/* Image IRQ received without a match */
	if (irq_type_out != NULL) *irq_type_out = acc->irq_type;
	if (fid_out != NULL) *fid_out = 0u;
	if (ta_rc_out != NULL) *ta_rc_out = acc->image_ta_rc;

	if (acc->image_ta_rc == VAYU_FP_F45_GF_ERR_NOT_MATCH) {
		return VAYU_FP_F45_GF_MISMATCH;
	}
	/* Quality codes (1094..1099), sensor-not-avail (1062), or image with rc==0 & fid==0 */
	return VAYU_FP_F45_GF_QUALITY_RETRY;
}

/* ============================================================================
 * 5. Clean-Air FDT Baseline Drift Storm Detector & Recalibration Guard
 * ============================================================================ */

struct vayu_fp_f45_fdt_guard {
	uint64_t window_start_us;
	uint32_t rapid_mismatches;
	uint32_t recal_count;
	bool     recal_needed;
	/* Thresholds */
	uint64_t storm_window_us;      /* default 2000000 us (2.0 s) */
	uint32_t storm_limit;          /* default 3 rapid mismatches without clean idle -> drift */
	uint32_t min_frame_nonzero;    /* optional image energy floor (0 = disabled) */
};

VAYU_FP_F45_INLINE void
vayu_fp_f45_fdt_init(struct vayu_fp_f45_fdt_guard *g)
{
	if (g == NULL) {
		return;
	}
	g->window_start_us = 0u;
	g->rapid_mismatches = 0u;
	g->recal_count = 0u;
	g->recal_needed = false;
	g->storm_window_us = 2000000ULL;
	g->storm_limit = 3u;
	g->min_frame_nonzero = 0u;
}

/* Call when the sensor has been cleanly idle on air (LOW) or after a real match */
VAYU_FP_F45_INLINE void
vayu_fp_f45_fdt_note_clean_idle(struct vayu_fp_f45_fdt_guard *g)
{
	if (g == NULL) {
		return;
	}
	g->window_start_us = 0u;
	g->rapid_mismatches = 0u;
}

VAYU_FP_F45_INLINE void
vayu_fp_f45_fdt_note_recalibrated(struct vayu_fp_f45_fdt_guard *g)
{
	if (g == NULL) {
		return;
	}
	g->window_start_us = 0u;
	g->rapid_mismatches = 0u;
	g->recal_needed = false;
	g->recal_count++;
}

/*
 * Evaluate a `VAYU_FP_F45_GF_MISMATCH` event at timestamp `now_us`.
 * Returns:
 *   true  -> genuine wrong-finger mismatch (OK to emit `-ENOENT` once).
 *   false -> air-drift storm / blank frame detected (`g->recal_needed` set true);
 *            suppress phantom `-ENOENT` and trigger clean-air FDT recalibration!
 */
VAYU_FP_F45_INLINE bool
vayu_fp_f45_fdt_accept_mismatch(struct vayu_fp_f45_fdt_guard *g,
    uint64_t now_us, bool had_clean_idle_gap, uint32_t frame_nonzero_words)
{
	if (g == NULL) {
		return true;
	}
	/* Optional blank-frame filter when frame stats are sampled */
	if (g->min_frame_nonzero != 0u && frame_nonzero_words < g->min_frame_nonzero) {
		g->recal_needed = true;
		return false;
	}
	/* F46_15_I16_FIXES */
	/*
	 * Bug B fix (F46-15): a brief 20 ms lift LOW between spurious air-drift IRQs
	 * MUST NOT clear rapid_mismatches; only caller-verified sustained >= 1500 ms
	 * clean idle (vayu_f46_15_fp_fdt_accept_mismatch) resets the storm window.
	 * Legacy callers passing had_clean_idle_gap=true still reset ONLY if the
	 * prior mismatch was > storm_window_us ago (or window_start_us == 0).
	 */
	if (had_clean_idle_gap &&
	    (g->window_start_us == 0u || now_us < g->window_start_us ||
	     (now_us - g->window_start_us) >= 1500000ULL)) {
		g->window_start_us = now_us;
		g->rapid_mismatches = 1u;
		return true;
	}
	if (g->window_start_us == 0u || now_us < g->window_start_us ||
	    (now_us - g->window_start_us) > g->storm_window_us) {
		g->window_start_us = now_us;
		g->rapid_mismatches = 1u;
		return true;
	}
	g->rapid_mismatches++;
	if (g->rapid_mismatches >= g->storm_limit) {
		g->recal_needed = true;
		return false;
	}
	return true;
}

/* ============================================================================
 * 6. Late-Mount GPFILE Preload -> TZ Active-Group Template Reload Trigger
 * ============================================================================ */

/*
 * Return true iff `ta_gpfile_preload_manifest()` loaded >= 1 file AFTER
 * `ta_gf_bringup_real()` had already initialized the TA (meaning TZ ran
 * `GF_CMD_SET_ACTIVE_GROUP(0)` against an empty RAM store and holds 0 templates).
 */
VAYU_FP_F45_INLINE bool
vayu_fp_f45_need_group_reload(bool bringup_done, bool preloaded_now,
    uint32_t files_loaded_now, bool group_reloaded)
{
	return bringup_done && preloaded_now && files_loaded_now > 0u && !group_reloaded;
}

/* ============================================================================
 * 7. Userland `vayu_biod.c` Classifier & Strict No-Phantom Match Decision
 *    (Shared across iOS 16.5 and iOS 27; zero phantom `-ENOENT` rewrites!)
 * ============================================================================ */

enum vayu_fp_f45_biod_action {
	VAYU_FP_F45_BIOD_MATCH          = 0, /* rc==0 && valid fid: unlock + deliver identity */
	VAYU_FP_F45_BIOD_NO_MATCH       = 1, /* rc==-ENOENT ONLY: genuine wrong finger */
	VAYU_FP_F45_BIOD_WAIT_AGAIN     = 2, /* rc==-EAGAIN: idle timeout / kernel qual retry */
	VAYU_FP_F45_BIOD_CANCELED       = 3, /* rc==-ECANCELED: cancelled cleanly */
	VAYU_FP_F45_BIOD_RETRY_SILENT   = 4, /* transient err within retry budget: sleep & retry */
	VAYU_FP_F45_BIOD_ABORT_QUIET    = 5  /* fatal or exhausted transient: BK_STATUS_CANCELLED, NEVER NO_MATCH */
};

struct vayu_fp_f45_errno_map {
	int32_t e_noent;
	int32_t e_again;
	int32_t e_canceled;
	int32_t e_io;
	int32_t e_timedout;
	int32_t e_busy;
	int32_t e_inval;
	int32_t e_notconn;
	int32_t e_acces;
	int32_t e_notty;
	int32_t e_perm;
	int32_t e_nosys;
	int32_t e_nodev;
	int32_t e_badf;
	int32_t e_nxio;
};

/*
 * Classify one `sensor_auth()` result for `vayu_biod.c` (`run_match()`).
 * CRITICAL INVARIANT:
 *   - NEVER turns `-EIO`, `-EBUSY`, `-ETIMEDOUT`, positive quality codes, or any
 *     fatal errno (`-EINVAL`, `-ENOTCONN`, `-ENOTTY`, `-EACCES`, `-ENODEV`, ...)
 *     into `VAYU_FP_F45_BIOD_NO_MATCH`!
 *   - ONLY genuine `rc == -ENOENT` returns `VAYU_FP_F45_BIOD_NO_MATCH`.
 *   - `rc == 0` requires `vayu_fp_f45_finger_id_valid(finger_id)` (rejects 0 and 0xffffffff).
 */
VAYU_FP_F45_INLINE enum vayu_fp_f45_biod_action
vayu_fp_f45_biod_classify_ex(int32_t rc, uint32_t finger_id,
    bool extend_enroll, bool sleep_fix, uint32_t *faults_inout, uint32_t max_retries,
    const struct vayu_fp_f45_errno_map *e)
{
	uint32_t faults = (faults_inout != NULL) ? *faults_inout : 0u;
	uint32_t cap = (max_retries == 0u) ? 6u : max_retries;

	if (rc == 0) {
		if (vayu_fp_f45_finger_id_valid(finger_id)) {
			if (faults_inout != NULL) *faults_inout = 0u;
			return VAYU_FP_F45_BIOD_MATCH;
		}
		/* rc == 0 with invalid fid (0 or 0xffffffff) is a malformed/garbage response, not a match */
		return VAYU_FP_F45_BIOD_ABORT_QUIET;
	}

	/* Positive Goodix TA quality codes (e.g. 1094..1099): transient, NEVER wrong finger */
	if (rc > 0) {
		if (!extend_enroll && sleep_fix && faults < cap) {
			if (faults_inout != NULL) *faults_inout = faults + 1u;
			return VAYU_FP_F45_BIOD_RETRY_SILENT;
		}
		return VAYU_FP_F45_BIOD_ABORT_QUIET;
	}

	if (e == NULL || rc == (-2147483647 - 1)) {
		return VAYU_FP_F45_BIOD_ABORT_QUIET;
	}

	int32_t err = -rc;

	if (err == e->e_again) {
		/* Normal idle poll timeout or kernel-absorbed quality retry: reset fault streak */
		if (faults_inout != NULL) *faults_inout = 0u;
		return VAYU_FP_F45_BIOD_WAIT_AGAIN;
	}
	if (err == e->e_canceled) {
		return VAYU_FP_F45_BIOD_CANCELED;
	}
	if (err == e->e_noent) {
		if (faults_inout != NULL) *faults_inout = 0u;
		return VAYU_FP_F45_BIOD_NO_MATCH;
	}

	/* Explicit fatal / driver-down / TA-unarmed / ABI-mismatch errors: abort quietly immediately */
	if (err == e->e_inval ||
	    err == e->e_notconn ||
	    err == e->e_acces ||
	    err == e->e_notty ||
	    err == e->e_perm ||
	    err == e->e_nosys ||
	    err == e->e_nodev ||
	    err == e->e_badf ||
	    err == e->e_nxio) {
		return VAYU_FP_F45_BIOD_ABORT_QUIET;
	}

	/* Strictly allowlisted transient wake/bus errors: bounded silent retry -> ABORT_QUIET */
	if (err == e->e_io || err == e->e_timedout || err == e->e_busy) {
		if (!extend_enroll && sleep_fix && faults < cap) {
			if (faults_inout != NULL) *faults_inout = faults + 1u;
			return VAYU_FP_F45_BIOD_RETRY_SILENT;
		}
		return VAYU_FP_F45_BIOD_ABORT_QUIET;
	}

	/* Fail-safe: unknown negative errno NEVER becomes phantom wrong finger */
	return VAYU_FP_F45_BIOD_ABORT_QUIET;
}

#if defined(ENOENT) && defined(EAGAIN) && defined(ECANCELED) && \
    defined(EIO) && defined(ETIMEDOUT) && defined(EBUSY) && \
    defined(EINVAL) && defined(ENOTCONN) && defined(EACCES) && \
    defined(ENOTTY) && defined(EPERM) && defined(ENOSYS) && \
    defined(ENODEV) && defined(EBADF) && defined(ENXIO)
VAYU_FP_F45_INLINE enum vayu_fp_f45_biod_action
vayu_fp_f45_biod_classify(int32_t rc, uint32_t finger_id,
    bool extend_enroll, bool sleep_fix, uint32_t *faults_inout, uint32_t max_retries)
{
	static const struct vayu_fp_f45_errno_map platform_map = {
		.e_noent    = ENOENT,
		.e_again    = EAGAIN,
		.e_canceled = ECANCELED,
		.e_io       = EIO,
		.e_timedout = ETIMEDOUT,
		.e_busy     = EBUSY,
		.e_inval    = EINVAL,
		.e_notconn  = ENOTCONN,
		.e_acces    = EACCES,
		.e_notty    = ENOTTY,
		.e_perm     = EPERM,
		.e_nosys    = ENOSYS,
		.e_nodev    = ENODEV,
		.e_badf     = EBADF,
		.e_nxio     = ENXIO,
	};
	return vayu_fp_f45_biod_classify_ex(rc, finger_id, extend_enroll, sleep_fix,
	    faults_inout, max_retries, &platform_map);
}
#endif

#ifdef __cplusplus
}
#endif

#endif /* _SYS_VAYU_FP_F45_LOGIC_H_ */
