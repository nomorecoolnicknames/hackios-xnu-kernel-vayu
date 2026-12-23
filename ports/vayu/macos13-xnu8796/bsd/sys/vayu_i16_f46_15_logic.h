/*
 * vayu_i16_f46_15_logic.h -- Pure freestanding C11/C++17 logic for Round F46-15
 *   on POCO X3 Pro (vayu, Qualcomm SM8150, HakiOS iOS 16.5 / XNU-8796):
 *
 *   1. Touch ID F45-01 Refinements (R46-01 P0-4):
 *      - Bug A: Never run vayu_fp_ta_gf_recal_fdt() while GPIO 120 is HIGH (finger on
 *        side power button). Distinguish normal power-button holds (100..1500 ms) from
 *        a true multi-second stuck-HIGH HW fault (>= 2000 ms), and require confirmed
 *        clean-air LOW (>= 500 ms) before any deferred FDT recalibration.
 *      - Bug B: FDT drift-storm detector requires a real sustained clean-idle window
 *        (>= 1500 ms continuous LOW without IRQ) or a genuine match before clearing
 *        rapid_mismatches — 20 ms LOW gaps no longer defeat storm_limit=3.
 *      - Bug C: Quality-retry AUTH_START error propagation helper (never swallows err).
 *      - Bug D: Auth deadline computed strictly after the finger-lift wait completes.
 *   2. com.apple.nfcd Non-Crash Gate (R46-01 P0-2, opt-in vayu_nfc_nodl_loop=1, def 0):
 *      - Strictly preserves PN553 hardware safety (NEVER allows download mode!).
 *      - Rate-limits MiniAppleStockholm SetDownloadRequest(1) refusal logs and fixes
 *        A01A/A01B/A01C length truncation (0x0b -> 0x0e).
 *      - Coordinates libnfcrestore.dylib clean idle-park when nfcd attempts exit(1)
 *        after a refused SetDownloadRequest(1), eliminating the 10 s launchd crash-loop.
 *   3. com.hakios.jbreg Native Execution Plan (R46-01 P1-5):
 *      - Eliminates exit(78) ENOENT (/var/jb/bin/sh) by running via /redwood/sbin/init --jbreg.
 *   4. vayu_nvt.c Adaptive Idle Backoff & Instant Wake (R46-05 P1-2, opt-in
 *      vayu_nvt_idle_hz=60, default 0 = legacy 240 Hz):
 *      - Smoothly steps down 240 Hz -> 120 Hz (@500 ms) -> idle_hz (@1000 ms) with 0
 *        contacts, slashing idle SPI/QUP CPU burn by 4x, and snaps INSTANTLY back to
 *        240 Hz on the first touch contact, fresh report, or IRQ with 0 added latency.
 *   5. AirDrop f38 Overlay Resolution Helper (R46-01 P1-4).
 *
 * Zero libc / Apple / XNU-only dependencies; every function is static inline.
 * SPDX-License-Identifier: MIT
 */
#ifndef _SYS_VAYU_I16_F46_15_LOGIC_H_
#define _SYS_VAYU_I16_F46_15_LOGIC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__GNUC__) || defined(__clang__)
#define VAYU_F46_15_INLINE static inline __attribute__((unused))
#else
#define VAYU_F46_15_INLINE static inline
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Touch ID F45-01 Bug Fixes (R46-01 P0-4: Bugs A, B, C, D)
 * ============================================================================ */

#define VAYU_F46_15_FP_STUCK_HIGH_MS           2000u
#define VAYU_F46_15_FP_DRAIN_INTERVAL_US       150000ULL  /* 150 ms between pre-drains */
#define VAYU_F46_15_FP_RECAL_MIN_CLEAN_LOW_MS  500u       /* >= 500 ms verified clean-air LOW */
#define VAYU_F46_15_FP_CLEAN_IDLE_RESET_US     1500000ULL /* >= 1500 ms clean idle decays storm */
#define VAYU_F46_15_FP_STORM_WINDOW_US         3000000ULL /* 3.0 s sliding storm window */
#define VAYU_F46_15_FP_STORM_LIMIT             3u
#define VAYU_F46_15_FP_MAX_WAIT_MS             600000u

enum vayu_f46_15_fp_hold_state {
	VAYU_F46_15_FP_WAIT_LIFT  = 0, /* Waiting for finger/power-button release (stable LOW) */
	VAYU_F46_15_FP_ARMED      = 1, /* Confirmed clean-air LOW; ready for rising edge */
	VAYU_F46_15_FP_DEBOUNCING = 2, /* Rising edge seen; confirming sustained HIGH */
	VAYU_F46_15_FP_TRIGGERED  = 3, /* Debounced real touch event ready for capture */
	VAYU_F46_15_FP_STUCK_HIGH = 4  /* Continuous HIGH >= stuck_high_ms (true HW/FDT fault) */
};

enum vayu_f46_15_fp_hold_action {
	VAYU_F46_15_FP_ACT_NONE                   = 0, /* Keep polling */
	VAYU_F46_15_FP_ACT_DRAIN                  = 1, /* Bounded residual IRQ drain (NO recal!) */
	VAYU_F46_15_FP_ACT_CAPTURE                = 2, /* Genuine debounced rising edge */
	VAYU_F46_15_FP_ACT_STUCK_BACKOFF_NO_RECAL = 3, /* Sustained >=2s HIGH: -EAGAIN, NEVER recal while HIGH */
	VAYU_F46_15_FP_ACT_DEFERRED_RECAL_AIR     = 4  /* Deferred recal now safe: GPIO LOW >= 500 ms */
};

struct vayu_f46_15_fp_hold_sm {
	enum vayu_f46_15_fp_hold_state state;
	uint8_t  low_streak;
	uint8_t  high_streak;
	uint8_t  drain_attempts;
	uint8_t  lift_low_needed;
	uint8_t  edge_high_needed;
	uint8_t  max_drains;
	uint32_t stuck_high_ms;
	uint32_t min_clean_low_ms;
	uint64_t drain_interval_us;
	uint64_t high_start_us;
	uint64_t last_drain_us;
	uint64_t low_start_us;
	bool     recal_pending;
};

/*
 * HARD SAFETY INVARIANT (Bug A):
 *   NEVER delete gf_fdt_base.so or invoke vayu_fp_ta_gf_recal_fdt() while GPIO 120
 *   is HIGH (user's thumb may be pressing the side power button!).
 *   Recalibration is ONLY permitted when:
 *     1. fdt_auto_recal is enabled, AND
 *     2. gpio_is_high is strictly false (line is LOW = air idle), AND
 *     3. clean_low_ms >= effective min_clean_low_ms (default 500 ms).
 */
VAYU_F46_15_INLINE bool
vayu_f46_15_fp_recal_allowed(bool fdt_auto_recal, bool gpio_is_high,
    uint64_t clean_low_ms, uint32_t min_clean_low_ms)
{
	uint32_t req = (min_clean_low_ms == 0u) ? VAYU_F46_15_FP_RECAL_MIN_CLEAN_LOW_MS : min_clean_low_ms;

	if (!fdt_auto_recal) {
		return false;
	}
	if (gpio_is_high) {
		return false;
	}
	return clean_low_ms >= (uint64_t)req;
}

VAYU_F46_15_INLINE void
vayu_f46_15_fp_hold_init(struct vayu_f46_15_fp_hold_sm *sm,
    uint8_t lift_low_needed, uint8_t edge_high_needed, uint8_t max_drains,
    uint32_t stuck_high_ms, uint32_t min_clean_low_ms)
{
	if (sm == NULL) {
		return;
	}
	sm->state = VAYU_F46_15_FP_WAIT_LIFT;
	sm->low_streak = 0u;
	sm->high_streak = 0u;
	sm->drain_attempts = 0u;
	sm->lift_low_needed = (lift_low_needed == 0u) ? 2u : lift_low_needed;
	sm->edge_high_needed = (edge_high_needed == 0u) ? 2u : edge_high_needed;
	sm->max_drains = (max_drains == 0u) ? 2u : max_drains;
	sm->stuck_high_ms = (stuck_high_ms == 0u) ? VAYU_F46_15_FP_STUCK_HIGH_MS : stuck_high_ms;
	sm->min_clean_low_ms = (min_clean_low_ms == 0u) ? VAYU_F46_15_FP_RECAL_MIN_CLEAN_LOW_MS : min_clean_low_ms;
	sm->drain_interval_us = VAYU_F46_15_FP_DRAIN_INTERVAL_US;
	sm->high_start_us = 0u;
	sm->last_drain_us = 0u;
	sm->low_start_us = 0u;
	sm->recal_pending = false;
}

VAYU_F46_15_INLINE void
vayu_f46_15_fp_hold_require_lift(struct vayu_f46_15_fp_hold_sm *sm)
{
	if (sm == NULL) {
		return;
	}
	sm->state = VAYU_F46_15_FP_WAIT_LIFT;
	sm->low_streak = 0u;
	sm->high_streak = 0u;
	sm->drain_attempts = 0u;
	sm->high_start_us = 0u;
	sm->last_drain_us = 0u;
	sm->low_start_us = 0u;
}

/*
 * Feed one GPIO 120 sample with monotonic timestamp `now_us`.
 * Guarantees:
 *   - 150 ms or 500 ms power-button hold stays in WAIT_LIFT (drains up to max_drains
 *     times cleanly, NEVER declares STUCK_HIGH, NEVER triggers FDT recalibration).
 *   - Only sustained continuous HIGH >= stuck_high_ms (default 2000 ms) enters
 *     STUCK_HIGH and returns ACT_STUCK_BACKOFF_NO_RECAL (sets recal_pending=true,
 *     still NEVER recalibrates while GPIO 120 is HIGH!).
 *   - Once GPIO 120 returns LOW and stays continuously LOW >= min_clean_low_ms
 *     (default 500 ms) while recal_pending is true, returns ACT_DEFERRED_RECAL_AIR
 *     so the caller may safely recalibrate on verified clean air.
 */
VAYU_F46_15_INLINE enum vayu_f46_15_fp_hold_action
vayu_f46_15_fp_hold_sample(struct vayu_f46_15_fp_hold_sm *sm, int level, uint64_t now_us)
{
	bool high = (level != 0);

	if (sm == NULL) {
		return VAYU_F46_15_FP_ACT_NONE;
	}

	switch (sm->state) {
	case VAYU_F46_15_FP_WAIT_LIFT:
		if (!high) {
			sm->high_start_us = 0u;
			sm->last_drain_us = 0u;
			sm->drain_attempts = 0u;
			if (sm->low_start_us == 0u || now_us < sm->low_start_us) {
				sm->low_start_us = now_us;
			}
			if (sm->low_streak < 255u) {
				sm->low_streak++;
			}
			if (sm->recal_pending) {
				uint64_t clean_ms = (now_us >= sm->low_start_us)
				    ? ((now_us - sm->low_start_us) / 1000ULL)
				    : 0ULL;
				if (clean_ms >= (uint64_t)sm->min_clean_low_ms) {
					sm->recal_pending = false;
					sm->state = VAYU_F46_15_FP_ARMED;
					sm->high_streak = 0u;
					return VAYU_F46_15_FP_ACT_DEFERRED_RECAL_AIR;
				}
				return VAYU_F46_15_FP_ACT_NONE;
			}
			if (sm->low_streak >= sm->lift_low_needed) {
				sm->state = VAYU_F46_15_FP_ARMED;
				sm->high_streak = 0u;
			}
			return VAYU_F46_15_FP_ACT_NONE;
		}
		/* Line is HIGH while waiting for finger lift (e.g., side power button held) */
		sm->low_streak = 0u;
		sm->low_start_us = 0u;
		if (sm->high_start_us == 0u || now_us < sm->high_start_us) {
			sm->high_start_us = now_us;
			if (sm->drain_attempts < sm->max_drains) {
				sm->drain_attempts++;
				sm->last_drain_us = now_us;
				return VAYU_F46_15_FP_ACT_DRAIN;
			}
			return VAYU_F46_15_FP_ACT_NONE;
		}
		{
			uint64_t held_us = now_us - sm->high_start_us;
			uint64_t stuck_us = (uint64_t)sm->stuck_high_ms * 1000ULL;

			if (held_us >= stuck_us) {
				sm->state = VAYU_F46_15_FP_STUCK_HIGH;
				sm->recal_pending = true;
				return VAYU_F46_15_FP_ACT_STUCK_BACKOFF_NO_RECAL;
			}
			if (sm->drain_attempts < sm->max_drains &&
			    now_us >= sm->last_drain_us &&
			    (now_us - sm->last_drain_us) >= sm->drain_interval_us) {
				sm->drain_attempts++;
				sm->last_drain_us = now_us;
				return VAYU_F46_15_FP_ACT_DRAIN;
			}
		}
		return VAYU_F46_15_FP_ACT_NONE;

	case VAYU_F46_15_FP_STUCK_HIGH:
		if (!high) {
			/* Pin returned to LOW: move back to WAIT_LIFT and verify clean-air window */
			sm->state = VAYU_F46_15_FP_WAIT_LIFT;
			sm->low_streak = 1u;
			sm->low_start_us = now_us;
			sm->high_start_us = 0u;
			sm->last_drain_us = 0u;
			sm->drain_attempts = 0u;
			if (!sm->recal_pending && sm->low_streak >= sm->lift_low_needed) {
				sm->state = VAYU_F46_15_FP_ARMED;
			}
			return VAYU_F46_15_FP_ACT_NONE;
		}
		return VAYU_F46_15_FP_ACT_STUCK_BACKOFF_NO_RECAL;

	case VAYU_F46_15_FP_ARMED:
		if (!high) {
			sm->high_streak = 0u;
			if (sm->low_start_us == 0u || now_us < sm->low_start_us) {
				sm->low_start_us = now_us;
			}
			if (sm->recal_pending) {
				uint64_t clean_ms = (now_us >= sm->low_start_us)
				    ? ((now_us - sm->low_start_us) / 1000ULL)
				    : 0ULL;
				if (clean_ms >= (uint64_t)sm->min_clean_low_ms) {
					sm->recal_pending = false;
					return VAYU_F46_15_FP_ACT_DEFERRED_RECAL_AIR;
				}
			}
			return VAYU_F46_15_FP_ACT_NONE;
		}
		sm->low_start_us = 0u;
		sm->high_streak = 1u;
		if (sm->high_streak >= sm->edge_high_needed) {
			sm->state = VAYU_F46_15_FP_TRIGGERED;
			return VAYU_F46_15_FP_ACT_CAPTURE;
		}
		sm->state = VAYU_F46_15_FP_DEBOUNCING;
		return VAYU_F46_15_FP_ACT_NONE;

	case VAYU_F46_15_FP_DEBOUNCING:
		if (!high) {
			/* Glitch fell back to LOW before debounce completed -> reject EMI spike */
			sm->state = VAYU_F46_15_FP_ARMED;
			sm->high_streak = 0u;
			sm->low_start_us = now_us;
			return VAYU_F46_15_FP_ACT_NONE;
		}
		if (sm->high_streak < 255u) {
			sm->high_streak++;
		}
		if (sm->high_streak >= sm->edge_high_needed) {
			sm->state = VAYU_F46_15_FP_TRIGGERED;
			return VAYU_F46_15_FP_ACT_CAPTURE;
		}
		return VAYU_F46_15_FP_ACT_NONE;

	case VAYU_F46_15_FP_TRIGGERED:
		/* Caller must invoke require_lift() after handling capture */
		return VAYU_F46_15_FP_ACT_NONE;
	}

	return VAYU_F46_15_FP_ACT_NONE;
}

/*
 * Bug B: FDT Drift-Storm Detector with Real Sustained Clean-Idle Decay (>= 1500 ms).
 * Short 20..500 ms LOW gaps between spurious air-drift IRQs do NOT clear rapid_mismatches.
 */
struct vayu_f46_15_fp_fdt_guard {
	uint64_t window_start_us;
	uint64_t clean_idle_start_us;
	uint64_t last_clean_idle_us;
	uint32_t rapid_mismatches;
	uint32_t recal_count;
	bool     recal_needed;
	/* Thresholds */
	uint64_t storm_window_us;      /* default 3000000 us (3.0 s) */
	uint64_t clean_idle_reset_us;  /* default 1500000 us (1.5 s continuous clean LOW) */
	uint32_t storm_limit;          /* default 3 rapid mismatches -> drift storm */
	uint32_t min_frame_nonzero;    /* optional image energy floor (0 = disabled) */
};

VAYU_F46_15_INLINE void
vayu_f46_15_fp_fdt_init(struct vayu_f46_15_fp_fdt_guard *g)
{
	if (g == NULL) {
		return;
	}
	g->window_start_us = 0u;
	g->clean_idle_start_us = 0u;
	g->last_clean_idle_us = 0u;
	g->rapid_mismatches = 0u;
	g->recal_count = 0u;
	g->recal_needed = false;
	g->storm_window_us = VAYU_F46_15_FP_STORM_WINDOW_US;
	g->clean_idle_reset_us = VAYU_F46_15_FP_CLEAN_IDLE_RESET_US;
	g->storm_limit = VAYU_F46_15_FP_STORM_LIMIT;
	g->min_frame_nonzero = 0u;
}

/*
 * Record that GPIO 120 is cleanly LOW (no IRQ) at `now_us`.
 * Only clears `rapid_mismatches` once continuous clean idle reaches >= clean_idle_reset_us
 * (default 1500 ms). A 20 ms or 200 ms LOW gap will NOT reset an active drift storm!
 */
VAYU_F46_15_INLINE bool
vayu_f46_15_fp_fdt_note_clean_low(struct vayu_f46_15_fp_fdt_guard *g, uint64_t now_us)
{
	if (g == NULL) {
		return false;
	}
	if (g->clean_idle_start_us == 0u || now_us < g->clean_idle_start_us) {
		g->clean_idle_start_us = now_us;
		g->last_clean_idle_us = 0u;
		return false;
	}
	g->last_clean_idle_us = now_us - g->clean_idle_start_us;
	if (g->last_clean_idle_us >= g->clean_idle_reset_us) {
		g->window_start_us = 0u;
		g->rapid_mismatches = 0u;
		return true;
	}
	return false;
}

/* Call on a genuine fingerprint match: proves FDT baseline is healthy */
VAYU_F46_15_INLINE void
vayu_f46_15_fp_fdt_note_match(struct vayu_f46_15_fp_fdt_guard *g)
{
	if (g == NULL) {
		return;
	}
	g->window_start_us = 0u;
	g->clean_idle_start_us = 0u;
	g->last_clean_idle_us = 0u;
	g->rapid_mismatches = 0u;
	g->recal_needed = false;
}

/* Call after verified clean-air FDT recalibration completes */
VAYU_F46_15_INLINE void
vayu_f46_15_fp_fdt_note_recalibrated(struct vayu_f46_15_fp_fdt_guard *g)
{
	if (g == NULL) {
		return;
	}
	g->window_start_us = 0u;
	g->clean_idle_start_us = 0u;
	g->last_clean_idle_us = 0u;
	g->rapid_mismatches = 0u;
	g->recal_needed = false;
	g->recal_count++;
}

/*
 * Evaluate a Goodix `ta_rc=1064` mismatch at `now_us` after `clean_idle_gap_us`
 * continuous clean LOW time immediately preceding this capture.
 * Returns:
 *   true  -> genuine wrong-finger mismatch (OK to emit -ENOENT once).
 *   false -> FDT drift storm / blank frame detected (`g->recal_needed = true`);
 *            suppress phantom -ENOENT and schedule verified clean-air recal!
 */
VAYU_F46_15_INLINE bool
vayu_f46_15_fp_fdt_accept_mismatch(struct vayu_f46_15_fp_fdt_guard *g,
    uint64_t now_us, uint64_t clean_idle_gap_us, uint32_t frame_nonzero_words)
{
	if (g == NULL) {
		return true;
	}
	/* Any mismatch interrupts continuous clean idle */
	g->clean_idle_start_us = 0u;
	g->last_clean_idle_us = clean_idle_gap_us;

	if (g->min_frame_nonzero != 0u && frame_nonzero_words < g->min_frame_nonzero) {
		g->recal_needed = true;
		return false;
	}
	if (clean_idle_gap_us >= g->clean_idle_reset_us) {
		/* Real sustained >= 1500 ms calm air idle preceded this touch -> fresh window */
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

/*
 * Bug C: Quality-retry AUTH_START error propagation.
 * Returns true if AUTH_START succeeded (caller keeps polling), or false on failure
 * with positive errno in `*ioctl_rc_out` and negative errno in `*auth_result_out`.
 */
VAYU_F46_15_INLINE bool
vayu_f46_15_fp_quality_retry_ok(int auth_start_err, int *ioctl_rc_out, int *auth_result_out)
{
	if (auth_start_err == 0) {
		return true;
	}
	int pos_err = (auth_start_err < 0) ? -auth_start_err : auth_start_err;
	if (ioctl_rc_out != NULL) {
		*ioctl_rc_out = pos_err;
	}
	if (auth_result_out != NULL) {
		*auth_result_out = -pos_err;
	}
	return false;
}

/*
 * Bug D: Compute auth capture deadline strictly AFTER lift_deadline completes so
 * waiting up to 400 ms for finger release does not eat into the capture budget.
 */
VAYU_F46_15_INLINE uint64_t
vayu_f46_15_fp_compute_auth_deadline(uint64_t post_lift_now_us, uint32_t wait_ms)
{
	uint32_t clamped = (wait_ms > VAYU_F46_15_FP_MAX_WAIT_MS) ? VAYU_F46_15_FP_MAX_WAIT_MS : wait_ms;
	uint64_t delta_us = (uint64_t)clamped * 1000ULL;

	if (UINT64_MAX - post_lift_now_us < delta_us) {
		return UINT64_MAX;
	}
	return post_lift_now_us + delta_us;
}

/* ============================================================================
 * 2. com.apple.nfcd Non-Crash Gate (R46-01 P0-2, opt-in vayu_nfc_nodl_loop=1)
 * ============================================================================ */

#define VAYU_F46_15_NFCD_DEFAULT_LOG_BUDGET    4u
#define VAYU_F46_15_NFCD_DEFAULT_LOOP_LIMIT    3u
#define VAYU_F46_15_NFCD_DEFAULT_LOOP_WIN_US   60000000ULL  /* 60 s crash-loop window */
#define VAYU_F46_15_NFCD_DEFAULT_PARK_WIN_US   30000000ULL  /* 30 s post-refusal exit park window */

/*
 * HARDWARE SAFETY INVARIANT:
 *   Notice there is NO "allow download" action in this enum. PN553 is NEVER
 *   placed into firmware download mode regardless of vayu_nfc_nodl_loop.
 */
enum vayu_f46_15_nfcd_dl_action {
	VAYU_F46_15_NFCD_DL_REFUSE_LOG         = 0, /* Return kIOReturnNotPermitted + log refusal */
	VAYU_F46_15_NFCD_DL_REFUSE_QUIESCE_LOG = 1, /* Return kIOReturnNotPermitted + log 1 quiesce summary */
	VAYU_F46_15_NFCD_DL_REFUSE_SILENT      = 2  /* Return kIOReturnNotPermitted silently (no log spam) */
};

struct vayu_f46_15_nfcd_gate {
	uint64_t window_start_us;
	uint64_t last_refusal_us;
	uint64_t loop_window_us;
	uint64_t park_window_us;
	uint32_t dl_refusals_total;
	uint32_t dl_refusals_window;
	uint32_t logs_emitted;
	uint32_t log_budget;
	uint32_t loop_limit;
	bool     quiesced;
	bool     summary_logged;
};

VAYU_F46_15_INLINE void
vayu_f46_15_nfcd_gate_init(struct vayu_f46_15_nfcd_gate *g)
{
	if (g == NULL) {
		return;
	}
	g->window_start_us = 0u;
	g->last_refusal_us = 0u;
	g->loop_window_us = VAYU_F46_15_NFCD_DEFAULT_LOOP_WIN_US;
	g->park_window_us = VAYU_F46_15_NFCD_DEFAULT_PARK_WIN_US;
	g->dl_refusals_total = 0u;
	g->dl_refusals_window = 0u;
	g->logs_emitted = 0u;
	g->log_budget = VAYU_F46_15_NFCD_DEFAULT_LOG_BUDGET;
	g->loop_limit = VAYU_F46_15_NFCD_DEFAULT_LOOP_LIMIT;
	g->quiesced = false;
	g->summary_logged = false;
}

/*
 * Kernel MiniAppleStockholm SetDownloadRequest(non-zero) refusal handler.
 *   - nodl_loop_enabled == 0 (default): legacy behavior (always REFUSE_LOG).
 *   - nodl_loop_enabled != 0: ALWAYS refuses download mode (PN553 100% safe),
 *     rate-limits refusal log spam, and marks `quiesced = true` when a crash-loop
 *     burst is detected.
 */
VAYU_F46_15_INLINE enum vayu_f46_15_nfcd_dl_action
vayu_f46_15_nfcd_on_dl_request(struct vayu_f46_15_nfcd_gate *g,
    uint64_t now_us, uint32_t nodl_loop_enabled)
{
	if (g == NULL) {
		return VAYU_F46_15_NFCD_DL_REFUSE_LOG;
	}
	g->dl_refusals_total++;
	g->last_refusal_us = now_us;

	if (nodl_loop_enabled == 0u) {
		g->logs_emitted++;
		return VAYU_F46_15_NFCD_DL_REFUSE_LOG;
	}

	if (g->quiesced) {
		return VAYU_F46_15_NFCD_DL_REFUSE_SILENT;
	}

	if (g->window_start_us == 0u || now_us < g->window_start_us ||
	    (now_us - g->window_start_us) > g->loop_window_us) {
		g->window_start_us = now_us;
		g->dl_refusals_window = 1u;
	} else {
		g->dl_refusals_window++;
	}

	if (g->dl_refusals_window >= g->loop_limit) {
		g->quiesced = true;
		if (!g->summary_logged) {
			g->summary_logged = true;
			g->logs_emitted++;
			return VAYU_F46_15_NFCD_DL_REFUSE_QUIESCE_LOG;
		}
		return VAYU_F46_15_NFCD_DL_REFUSE_SILENT;
	}

	if (g->logs_emitted < g->log_budget) {
		g->logs_emitted++;
		return VAYU_F46_15_NFCD_DL_REFUSE_LOG;
	}
	return VAYU_F46_15_NFCD_DL_REFUSE_SILENT;
}

/*
 * Userland libnfcrestore.dylib: record that SetDownloadRequest(1) was refused
 * by MiniAppleStockholm in the current nfcd process.
 */
VAYU_F46_15_INLINE void
vayu_f46_15_nfcd_note_dl_refused(struct vayu_f46_15_nfcd_gate *g, uint64_t now_us)
{
	if (g == NULL) {
		return;
	}
	g->dl_refusals_total++;
	g->last_refusal_us = now_us;
}

/*
 * Userland libnfcrestore.dylib exit() interpose gate:
 * Returns true iff nfcd should cleanly park idle (waking on SIGTERM/SIGINT for
 * clean shutdown) instead of executing exit(1) and triggering launchd's infinite
 * 10-second crash-loop.
 *   - nodl_loop_enabled == 0 -> false (exact legacy behavior).
 *   - exit_status == 0       -> false (clean exit is never parked).
 *   - no prior DL refusal    -> false (unrelated crash is not masked).
 */
VAYU_F46_15_INLINE bool
vayu_f46_15_nfcd_should_park_exit(const struct vayu_f46_15_nfcd_gate *g,
    int exit_status, uint64_t now_us, uint32_t nodl_loop_enabled)
{
	if (g == NULL || nodl_loop_enabled == 0u || exit_status == 0) {
		return false;
	}
	if (g->dl_refusals_total == 0u || now_us < g->last_refusal_us) {
		return false;
	}
	return (now_us - g->last_refusal_us) <= g->park_window_us;
}

/*
 * MiniAppleStockholm 20 03 A01A/A01B/A01C payload length helper:
 * Fixes f38 vayu_nfc_fwver=1 truncation (0x0b truncated A01C; full length is 0x0e)
 * when vayu_nfc_nodl_loop=1 or vayu_nfc_fwver>=2.
 */
VAYU_F46_15_INLINE uint8_t
vayu_f46_15_nfcd_fwver_payload_len(uint32_t fwver_mode, uint32_t nodl_loop_enabled)
{
	if (fwver_mode >= 2u || (fwver_mode == 1u && nodl_loop_enabled != 0u)) {
		return 0x0eu;
	}
	return 0x0bu;
}

/* ============================================================================
 * 3. com.hakios.jbreg Native Plan (R46-01 P1-5: Fix exit(78) ENOENT)
 * ============================================================================ */

struct vayu_f46_15_jbreg_plan {
	bool write_metal_clients;
	bool run_uicache;
	bool run_ls_rebuild;
	int  exit_code;
};

/*
 * Compute what `/redwood/sbin/init --jbreg` executes on boot.
 * Because stock iOS 16.5 has no /bin/sh and /var/jb/bin/sh is absent whenever
 * Procursus is not mounted, running jbreg natively in /redwood/sbin/init guarantees:
 *   - ProgramArguments[0] ALWAYS exists (never xpcproxy ENOENT -> exit(78)).
 *   - /private/var/tmp/HakiosMetal.clients is ALWAYS written.
 *   - uicache runs ONLY when both /var/jb/usr/bin/uicache and staged apps exist.
 *   - /redwood/bin/ls_rebuild runs whenever executable.
 *   - Exit code is ALWAYS 0.
 */
VAYU_F46_15_INLINE void
vayu_f46_15_jbreg_plan_build(bool has_jb_apps_dir, bool has_jb_uicache,
    bool has_ls_rebuild, struct vayu_f46_15_jbreg_plan *out)
{
	if (out == NULL) {
		return;
	}
	out->write_metal_clients = true;
	out->run_uicache = (has_jb_apps_dir && has_jb_uicache);
	out->run_ls_rebuild = has_ls_rebuild;
	out->exit_code = 0;
}

/* ============================================================================
 * 4. vayu_nvt.c Adaptive Idle Backoff & Instant Wake (R46-05 P1-2)
 *    Opt-in: vayu_nvt_idle_hz=60 (default 0 = legacy 240 Hz)
 * ============================================================================ */

#define VAYU_F46_15_NVT_MIN_IDLE_HZ       15u
#define VAYU_F46_15_NVT_STEP1_IDLE_MS     500u   /* 240 Hz -> 120 Hz after 500 ms untouched */
#define VAYU_F46_15_NVT_STEP2_IDLE_MS     1000u  /* 120 Hz -> idle_hz after 1000 ms untouched */

struct vayu_f46_15_nvt_idle {
	bool     enabled;
	uint32_t active_hz;
	uint32_t mid_hz;
	uint32_t idle_hz;
	uint32_t current_hz;
	uint64_t idle_since_us;
	uint64_t step1_idle_us;
	uint64_t step2_idle_us;
	uint32_t wake_count;
	uint32_t backoff_count;
};

/*
 * Initialize adaptive touch idle backoff.
 *   - opt_idle_hz == 0 (default): disabled -> stays at active_hz (100% legacy 240 Hz).
 *   - opt_idle_hz in [15, active_hz - 1]: smooth 2-step backoff
 *       active_hz (e.g. 240) -> mid_hz (e.g. 120 @500 ms) -> idle_hz (e.g. 60 @1000 ms)
 *     and INSTANT snap back to active_hz on first contact, fresh report, or IRQ!
 */
VAYU_F46_15_INLINE void
vayu_f46_15_nvt_idle_init(struct vayu_f46_15_nvt_idle *sm, uint32_t active_hz,
    uint32_t opt_idle_hz, uint32_t step1_ms, uint32_t step2_ms)
{
	if (sm == NULL) {
		return;
	}
	sm->enabled = false;
	sm->active_hz = (active_hz == 0u) ? 240u : active_hz;
	sm->mid_hz = sm->active_hz;
	sm->idle_hz = sm->active_hz;
	sm->current_hz = sm->active_hz;
	sm->idle_since_us = 0u;
	sm->step1_idle_us = (uint64_t)((step1_ms == 0u) ? VAYU_F46_15_NVT_STEP1_IDLE_MS : step1_ms) * 1000ULL;
	sm->step2_idle_us = (uint64_t)((step2_ms == 0u) ? VAYU_F46_15_NVT_STEP2_IDLE_MS : step2_ms) * 1000ULL;
	if (sm->step2_idle_us < sm->step1_idle_us) {
		sm->step2_idle_us = sm->step1_idle_us;
	}
	sm->wake_count = 0u;
	sm->backoff_count = 0u;

	if (opt_idle_hz < VAYU_F46_15_NVT_MIN_IDLE_HZ || opt_idle_hz >= sm->active_hz) {
		return;
	}
	sm->enabled = true;
	sm->idle_hz = opt_idle_hz;
	uint32_t half = sm->active_hz / 2u;
	sm->mid_hz = (half > opt_idle_hz) ? half : opt_idle_hz;
}

/*
 * Advance adaptive idle state machine after one poll at monotonic `now_us`.
 * Returns the effective target poll frequency in Hz.
 * Sets `*snap_wake_out = true` iff we just snapped back from a backed-off rate to
 * `active_hz` (telling vayu_nvt.c to reset `next = after` immediately with 0 lag!).
 */
VAYU_F46_15_INLINE uint32_t
vayu_f46_15_nvt_idle_step(struct vayu_f46_15_nvt_idle *sm, uint64_t now_us,
    uint32_t active_contacts, bool fresh_report, bool irq_asserted,
    uint32_t display_off_hz, bool *snap_wake_out)
{
	if (snap_wake_out != NULL) {
		*snap_wake_out = false;
	}
	/* Screen-off touch_off_hz ALWAYS takes precedence (never speed up screen-off) */
	if (display_off_hz != 0u) {
		if (sm != NULL) {
			sm->current_hz = display_off_hz;
		}
		return display_off_hz;
	}
	if (sm == NULL || !sm->enabled) {
		return (sm != NULL) ? sm->active_hz : 240u;
	}

	/* Instant wake on ANY touch contact, fresh report, or hardware IRQ */
	if (active_contacts > 0u || fresh_report || irq_asserted) {
		bool was_backed_off = (sm->current_hz < sm->active_hz);
		sm->current_hz = sm->active_hz;
		sm->idle_since_us = 0u;
		if (was_backed_off) {
			sm->wake_count++;
			if (snap_wake_out != NULL) {
				*snap_wake_out = true;
			}
		}
		return sm->active_hz;
	}

	/* No contacts / no report / no IRQ: track continuous idle window */
	if (sm->idle_since_us == 0u || now_us < sm->idle_since_us) {
		sm->idle_since_us = now_us;
		sm->current_hz = sm->active_hz;
		return sm->active_hz;
	}

	uint64_t elapsed_us = now_us - sm->idle_since_us;
	uint32_t target_hz = sm->active_hz;
	if (elapsed_us >= sm->step2_idle_us) {
		target_hz = sm->idle_hz;
	} else if (elapsed_us >= sm->step1_idle_us) {
		target_hz = sm->mid_hz;
	}

	if (target_hz < sm->current_hz) {
		sm->backoff_count++;
	}
	sm->current_hz = target_hz;
	return target_hz;
}

/* ============================================================================
 * 5. AirDrop f38 Overlay Resolution Helper (R46-01 P1-4)
 * ============================================================================ */

VAYU_F46_15_INLINE bool
vayu_f46_15_airdrop_overlay_enabled(bool has_airdrop_f38, uint32_t airdrop_f38,
    bool has_sharingd_fix, uint32_t sharingd_fix)
{
	/* Explicit vayu_sharingd_fix={0,1} overrides vayu_airdrop_f38 */
	if (has_sharingd_fix) {
		return sharingd_fix != 0u;
	}
	if (has_airdrop_f38) {
		return airdrop_f38 != 0u;
	}
	return false;
}

#ifdef __cplusplus
}
#endif

#endif /* _SYS_VAYU_I16_F46_15_LOGIC_H_ */
