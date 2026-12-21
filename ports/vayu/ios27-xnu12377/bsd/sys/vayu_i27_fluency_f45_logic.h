/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * vayu_i27_fluency_f45_logic.h -- Pure freestanding C11/C++17 shared logic for Round F45-05:
 *   iOS 27 UI Smoothness, Compositor FPS, Touch-to-Photon Latency, Idle CPU & Screen Recording Fluency
 *   Target: POCO X3 Pro (vayu, SM8150-AC, Adreno 640), XNU-12377 / iOS 27
 *
 * Strictly opt-in (default 0 = ZERO behavioral change when vayu_fluency27=0 and individual flags unset):
 *   1. Master umbrella & per-knob opt-in boot-arg resolver (`vayu_fluency27=1`, explicit `=0` overrides):
 *        - cpufreq_touch_poke=1             : instant OSM boost on VAYU_TOUCH_DOWN (0-100ms -> <0.1ms)
 *        - cpufreq_touch_boost_latch_ms=350 : inertial scroll tail after finger lift (i16 parity)
 *        - cpufreq_ui_floor=1               : 3/4-row UI floor while frames present (i16 parity)
 *        - vayu_sdp_icl_lift=1              : lift SDP 300/710/825MHz clamp when ICL>=900mA & VBAT>=3600mV
 *                                             (emergency VBAT<3500mV ALWAYS forces SDP hold!)
 *        - vayu_fb_irq_wait=1               : sleep on SPI 332 GPU IRQ in sweet_fb_vayu_gpu_ready()
 *                                             instead of delay(100) busy-spin on AppleCLCD::fWorkLoop
 *        - vayu_mdp_sleep_flush=1           : adaptive 200us fast-poll then 250us sleepable yield in
 *                                             vayu_mdp.c scanout_flush() (eliminates ~8ms busy-spin/frame)
 *        - vayu_vsync_lead_us=800           : schedule vsyncFired just ahead of line 0 so CTL0_FLUSH
 *                                             latches on the immediate frame edge (-8.3ms display latency)
 *        - vayu_calm27_xpcproxy_cap_ms=500  : cap xpcproxy exit-pace hold so 1 broken XPC service cannot
 *                                             freeze interactive app/CC launches for 12s (named loopers
 *                                             keep full 5/10/15s & 3/6/12s pacing!)
 *        - vayu_metal_fg_prio=1             : foreground-first CompilerGateF45 + unlock before disk save +
 *                                             QOS_CLASS_UTILITY on hakios.metal.specialise
 *        - vayu_replay_hw_prefer=1          : when vayu_venus_vt=2 & /dev/vayu-venus ok, prefer HW Venus
 *                                             (30fps/3-inflight) with instant SW VCPHEVC fallback (24fps/2)
 *   2. Exact whole-token `metal_nospec` parser (fixes strstr("metal_nospec=0") false positive).
 *   3. iOS 27 daily cmdline fluency & 3950 B budget auditor.
 *
 * Zero libc stdio/stdlib/string dependencies, zero heap allocations, zero mutable globals,
 * zero DualSense/gamepad code, zero secrets.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _VAYU_I27_FLUENCY_F45_LOGIC_H_
#define _VAYU_I27_FLUENCY_F45_LOGIC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 0. Constants & Freestanding Micro-Helpers
 * ============================================================================ */

#define VAYU_F45_BOOTARGS_MAX           8192u
#define VAYU_F45_BOOTLOADER_PREFIX_B    355u
#define VAYU_F45_CMDLINE_SAFE_MAX_B     3950u

#define VAYU_F45_TOUCH_POKE_MIN_GAP_NS  (20ULL * 1000000ULL)  /* 20 ms OSM write rate-limit */
#define VAYU_F45_LATCH_DEFAULT_MS       350u
#define VAYU_F45_LATCH_MAX_MS           5000u
#define VAYU_F45_UI_FLOOR_DEFAULT_MS    200u
#define VAYU_F45_UI_FLOOR_MIN_MS        50u
#define VAYU_F45_UI_FLOOR_MAX_MS        2000u
#define VAYU_F45_DISPLAY_ACTIVE_NS      (100ULL * 1000000ULL) /* 100 ms frame recency window */

#define VAYU_F45_SDP_VBAT_EMERG_MV      3500u  /* <3500 mV ALWAYS holds (brownout guard) */
#define VAYU_F45_SDP_VBAT_LIFT_MV       3600u  /* >=3600 mV + ICL>=900mA lifts SDP hold */
#define VAYU_F45_SDP_ICL_LIFT_MA        900u

#define VAYU_F45_VSYNC_LEAD_DEFAULT_US  800u
#define VAYU_F45_VSYNC_LEAD_MAX_US      2000u

#define VAYU_F45_MDP_FAST_SPIN_US       200u   /* first 200 us: 50 us tight poll for immediate vblank latch */
#define VAYU_F45_MDP_FAST_STEP_US       50u
#define VAYU_F45_MDP_SLEEP_STEP_US      250u

#define VAYU_F45_XPCPROXY_CAP_DEFAULT_MS 500u
#define VAYU_F45_XPCPROXY_CAP_MAX_MS     5000u

#define VAYU_F45_REPLAY_HW_FPS_DEFAULT      30u
#define VAYU_F45_REPLAY_HW_INFLIGHT_DEFAULT 3u
#define VAYU_F45_REPLAY_SW_FPS_DEFAULT      24u
#define VAYU_F45_REPLAY_SW_INFLIGHT_DEFAULT 2u
#define VAYU_F45_REPLAY_SW_THREADS_DEFAULT  2u
#define VAYU_F45_REPLAY_FPS_MIN             1u
#define VAYU_F45_REPLAY_FPS_MAX             60u
#define VAYU_F45_REPLAY_INFLIGHT_MIN        1u
#define VAYU_F45_REPLAY_INFLIGHT_MAX        8u
#define VAYU_F45_REPLAY_THREADS_MIN         1u
#define VAYU_F45_REPLAY_THREADS_MAX         7u

static inline bool
vayu_f45_is_ws(char c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static inline size_t
vayu_f45_cstrlen(const char *s)
{
	size_t n = 0u;
	if (s == NULL) {
		return 0u;
	}
	while (s[n] != '\0') {
		n++;
	}
	return n;
}

static inline bool
vayu_f45_mem_eq(const char *a, const char *b, size_t n)
{
	for (size_t i = 0u; i < n; i++) {
		if (a[i] != b[i]) {
			return false;
		}
	}
	return true;
}

static inline bool
vayu_f45_str_eq(const char *a, const char *b)
{
	size_t la, lb;
	if (a == NULL || b == NULL) {
		return false;
	}
	la = vayu_f45_cstrlen(a);
	lb = vayu_f45_cstrlen(b);
	if (la != lb) {
		return false;
	}
	return vayu_f45_mem_eq(a, b, la);
}

static inline void
vayu_f45_zero(void *dst, size_t len)
{
	uint8_t *p = (uint8_t *)dst;
	if (p == NULL) {
		return;
	}
	for (size_t i = 0u; i < len; i++) {
		p[i] = 0u;
	}
}

static inline uint32_t
vayu_f45_clamp_u32(uint32_t v, uint32_t lo, uint32_t hi)
{
	if (v < lo) return lo;
	if (v > hi) return hi;
	return v;
}

/*
 * Exact whitespace-delimited `key=<u32>` boot-arg finder (last occurrence wins).
 * Never matches substring prefixes/suffixes. Rejects non-digits and u32 overflow.
 */
static inline bool
vayu_f45_find_u32_arg(const char *cmdline, const char *key, uint32_t *out_val)
{
	size_t klen;
	const char *p;
	bool found = false;
	uint32_t last_val = 0u;

	if (cmdline == NULL || key == NULL) {
		return false;
	}
	klen = vayu_f45_cstrlen(key);
	if (klen == 0u) {
		return false;
	}
	p = cmdline;
	while (*p != '\0') {
		const char *tok;
		size_t tlen;
		while (vayu_f45_is_ws(*p)) {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		tok = p;
		while (*p != '\0' && !vayu_f45_is_ws(*p)) {
			p++;
		}
		tlen = (size_t)(p - tok);
		if (tlen > klen + 1u && vayu_f45_mem_eq(tok, key, klen) && tok[klen] == '=') {
			uint64_t val = 0ULL;
			bool ok = true;
			for (size_t i = klen + 1u; i < tlen; i++) {
				char c = tok[i];
				if (c < '0' || c > '9') {
					ok = false;
					break;
				}
				val = val * 10ULL + (uint64_t)(unsigned int)(c - '0');
				if (val > 0xffffffffULL) {
					ok = false;
					break;
				}
			}
			if (ok) {
				found = true;
				last_val = (uint32_t)val;
			}
		}
	}
	if (found && out_val != NULL) {
		*out_val = last_val;
	}
	return found;
}

/*
 * Exact whole-token check for a bare flag `key` OR `key=<u32>` (last occurrence wins).
 * Fixes the classic `strstr(args, "metal_nospec") != NULL` bug where `metal_nospec=0`
 * was misread as enabled!
 */
static inline bool
vayu_f45_flag_enabled(const char *cmdline, const char *key)
{
	size_t klen;
	const char *p;
	bool state = false;

	if (cmdline == NULL || key == NULL) {
		return false;
	}
	klen = vayu_f45_cstrlen(key);
	if (klen == 0u) {
		return false;
	}
	p = cmdline;
	while (*p != '\0') {
		const char *tok;
		size_t tlen;
		while (vayu_f45_is_ws(*p)) {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		tok = p;
		while (*p != '\0' && !vayu_f45_is_ws(*p)) {
			p++;
		}
		tlen = (size_t)(p - tok);
		if (tlen == klen && vayu_f45_mem_eq(tok, key, klen)) {
			state = true;
		} else if (tlen > klen + 1u && vayu_f45_mem_eq(tok, key, klen) && tok[klen] == '=') {
			uint64_t val = 0ULL;
			bool ok = true;
			for (size_t i = klen + 1u; i < tlen; i++) {
				char c = tok[i];
				if (c < '0' || c > '9') {
					ok = false;
					break;
				}
				val = val * 10ULL + (uint64_t)(unsigned int)(c - '0');
				if (val > 0xffffffffULL) {
					ok = false;
					break;
				}
			}
			if (ok) {
				state = (val != 0ULL);
			}
		}
	}
	return state;
}

static inline bool
vayu_f45_resolve_bool(bool has_explicit, uint32_t explicit_val, bool umbrella_implied)
{
	return has_explicit ? (explicit_val != 0u) : umbrella_implied;
}

static inline uint32_t
vayu_f45_resolve_u32(bool has_explicit, uint32_t explicit_val, bool umbrella_implied,
    uint32_t implied_val, uint32_t default_val, uint32_t max_val)
{
	uint32_t v = has_explicit ? explicit_val : (umbrella_implied ? implied_val : default_val);
	if (max_val != 0u && v > max_val) {
		v = max_val;
	}
	return v;
}

/* ============================================================================
 * 1. Master Opt-In Fluency Configuration Resolver (`vayu_fluency27=1`)
 * ============================================================================ */

struct vayu_i27_fluency_cfg {
	bool     vayu27;
	bool     fluency27;            /* master opt-in umbrella (requires vayu27=1) */

	/* CPUFreq responsiveness & power */
	bool     touch_poke;           /* cpufreq_touch_poke */
	uint32_t touch_latch_ms;       /* cpufreq_touch_boost_latch_ms (0..5000) */
	bool     ui_floor;             /* cpufreq_ui_floor */
	uint32_t ui_floor_ms;          /* cpufreq_ui_floor_ms (50..2000) */
	bool     sdp_icl_lift;         /* vayu_sdp_icl_lift */

	/* Display compositor & VSync */
	bool     fb_irq_wait;          /* vayu_fb_irq_wait */
	bool     mdp_sleep_flush;      /* vayu_mdp_sleep_flush */
	uint32_t vsync_lead_us;        /* vayu_vsync_lead_us (0..2000) */

	/* Calm27 interactive launch protection */
	uint32_t xpcproxy_cap_ms;      /* vayu_calm27_xpcproxy_cap_ms (0..5000) */

	/* Metal & Screen Recording */
	bool     metal_fg_prio;        /* vayu_metal_fg_prio */
	bool     replay_hw_prefer;     /* vayu_replay_hw_prefer */
};

static inline void
vayu_f45_fluency_resolve(const char *cmdline, struct vayu_i27_fluency_cfg *out)
{
	uint32_t v = 0u;
	bool has;

	if (out == NULL) {
		return;
	}
	vayu_f45_zero(out, sizeof(*out));

	out->vayu27 = vayu_f45_find_u32_arg(cmdline, "vayu27", &v) && v != 0u;
	has = vayu_f45_find_u32_arg(cmdline, "vayu_fluency27", &v);
	out->fluency27 = out->vayu27 && has && v != 0u;

	has = vayu_f45_find_u32_arg(cmdline, "cpufreq_touch_poke", &v);
	out->touch_poke = vayu_f45_resolve_bool(has, v, out->fluency27);

	has = vayu_f45_find_u32_arg(cmdline, "cpufreq_touch_boost_latch_ms", &v);
	out->touch_latch_ms = vayu_f45_resolve_u32(has, v, out->fluency27,
	    VAYU_F45_LATCH_DEFAULT_MS, 0u, VAYU_F45_LATCH_MAX_MS);

	has = vayu_f45_find_u32_arg(cmdline, "cpufreq_ui_floor", &v);
	out->ui_floor = vayu_f45_resolve_bool(has, v, out->fluency27);

	has = vayu_f45_find_u32_arg(cmdline, "cpufreq_ui_floor_ms", &v);
	out->ui_floor_ms = vayu_f45_clamp_u32(
	    has ? v : VAYU_F45_UI_FLOOR_DEFAULT_MS,
	    VAYU_F45_UI_FLOOR_MIN_MS, VAYU_F45_UI_FLOOR_MAX_MS);

	has = vayu_f45_find_u32_arg(cmdline, "vayu_sdp_icl_lift", &v);
	out->sdp_icl_lift = vayu_f45_resolve_bool(has, v, out->fluency27);

	has = vayu_f45_find_u32_arg(cmdline, "vayu_fb_irq_wait", &v);
	out->fb_irq_wait = vayu_f45_resolve_bool(has, v, out->fluency27);

	has = vayu_f45_find_u32_arg(cmdline, "vayu_mdp_sleep_flush", &v);
	out->mdp_sleep_flush = vayu_f45_resolve_bool(has, v, out->fluency27);

	has = vayu_f45_find_u32_arg(cmdline, "vayu_vsync_lead_us", &v);
	out->vsync_lead_us = vayu_f45_resolve_u32(has, v, out->fluency27,
	    VAYU_F45_VSYNC_LEAD_DEFAULT_US, 0u, VAYU_F45_VSYNC_LEAD_MAX_US);

	has = vayu_f45_find_u32_arg(cmdline, "vayu_calm27_xpcproxy_cap_ms", &v);
	out->xpcproxy_cap_ms = vayu_f45_resolve_u32(has, v, out->fluency27,
	    VAYU_F45_XPCPROXY_CAP_DEFAULT_MS, 0u, VAYU_F45_XPCPROXY_CAP_MAX_MS);

	has = vayu_f45_find_u32_arg(cmdline, "vayu_metal_fg_prio", &v);
	out->metal_fg_prio = vayu_f45_resolve_bool(has, v, out->fluency27);

	has = vayu_f45_find_u32_arg(cmdline, "vayu_replay_hw_prefer", &v);
	out->replay_hw_prefer = vayu_f45_resolve_bool(has, v, out->fluency27);
}

/* ============================================================================
 * 2. CPUFreq Touch-Poke, Inertial Latch, UI Floor & SDP ICL Lift
 * ============================================================================ */

/*
 * Decide whether VAYU_TOUCH_DOWN may immediately write the boost OSM row.
 * Safety invariants:
 *   - Never fires when disabled, touch_boost=0, stopped, or Low Power Mode is active.
 *   - Never overrides thermal throttle (thermal_level > 0), SDP hold, or screen_hold.
 *   - Rate-limited by min_gap_ns (20 ms) to prevent back-to-back multi-finger MMIO spam.
 */
static inline bool
vayu_f45_touch_poke_allowed(bool poke_enabled, bool touch_boost_on, bool stopped,
    bool lpm_on, uint32_t thermal_level, bool sdp_hold, bool screen_hold,
    uint64_t now_ns, uint64_t last_poke_ns, uint64_t min_gap_ns)
{
	if (!poke_enabled || !touch_boost_on || stopped || lpm_on) {
		return false;
	}
	if (thermal_level != 0u || sdp_hold || screen_hold) {
		return false;
	}
	if (last_poke_ns != 0ULL && now_ns >= last_poke_ns &&
	    (now_ns - last_poke_ns) < min_gap_ns) {
		return false;
	}
	return true;
}

/*
 * Descending OSM ladder helper (step 0 = fastest, step steps-1 = slowest):
 * returns fastest step whose frequency is <= top * boost_pct / 100.
 */
static inline uint32_t
vayu_f45_touch_boost_step(const uint32_t *ladder_khz, uint32_t steps, uint32_t boost_pct)
{
	uint64_t most_khz;
	uint32_t clamped_pct;

	if (ladder_khz == NULL || steps == 0u) {
		return 0u;
	}
	clamped_pct = vayu_f45_clamp_u32(boost_pct, 20u, 100u);
	most_khz = ((uint64_t)ladder_khz[0] * (uint64_t)clamped_pct) / 100ULL;
	for (uint32_t i = 0u; i < steps; i++) {
		if ((uint64_t)ladder_khz[i] <= most_khz) {
			return i;
		}
	}
	return steps - 1u;
}

/* Inertial scroll latch after finger lift (matches iOS 16.5 vayu_cpufreq.c:1273). */
static inline bool
vayu_f45_latch_active(uint32_t latch_ms, uint64_t boost_off_ns, uint64_t now_ns)
{
	if (latch_ms == 0u || boost_off_ns == 0ULL || now_ns < boost_off_ns) {
		return false;
	}
	return (now_ns - boost_off_ns) < ((uint64_t)latch_ms * 1000000ULL);
}

/* Active-display UI floor (matches iOS 16.5 vayu_cpufreq.c:1297). */
static inline bool
vayu_f45_ui_floor_active(bool ui_floor_on, bool display_off, bool frames_active,
    uint64_t now_ns, uint32_t ui_floor_ms, uint64_t *ui_floor_until_ns)
{
	uint64_t span;
	if (!ui_floor_on || display_off) {
		return false;
	}
	span = (uint64_t)vayu_f45_clamp_u32(ui_floor_ms, VAYU_F45_UI_FLOOR_MIN_MS,
	    VAYU_F45_UI_FLOOR_MAX_MS) * 1000000ULL;
	if (frames_active) {
		if (ui_floor_until_ns != NULL) {
			*ui_floor_until_ns = (now_ns <= UINT64_MAX - span) ? (now_ns + span) : UINT64_MAX;
		}
		return true;
	}
	if (ui_floor_until_ns != NULL && *ui_floor_until_ns != 0ULL && now_ns < *ui_floor_until_ns) {
		return true;
	}
	return false;
}

/*
 * SDP hold with ICL lift + brownout guard (ported from F44-04 for XNU-12377):
 *   - Legacy (icl_lift_on == false): exact stock behavior.
 *   - With icl_lift_on == true:
 *       1. Emergency brownout guard (HIGHEST priority): if vbat_ok && vbat_mv < 3500 -> ALWAYS true.
 *       2. If unplugged or !apsd_sdp or soc >= sdp_below + 5 -> false.
 *       3. If icl_ok && icl_ma >= 900 && vbat_ok && vbat_mv >= 3600 -> false (ICL lift!).
 *       4. Hysteresis band 3500..3599 mV when icl >= 900 mA -> keep prev_hold.
 *       5. Otherwise standard SOC < sdp_below rule.
 */
static inline bool
vayu_f45_sdp_icl_decide(bool prev_hold, bool sdp_on, bool icl_lift_on,
    bool plugged, bool apsd_sdp, uint32_t soc_pct, uint32_t sdp_below,
    bool icl_ok, uint32_t icl_ma, bool vbat_ok, uint32_t vbat_mv)
{
	if (!sdp_on) {
		return false;
	}
	if (!icl_lift_on) {
		if (!prev_hold && plugged && apsd_sdp && soc_pct < sdp_below) {
			return true;
		}
		if (prev_hold && (!plugged || !apsd_sdp || soc_pct >= sdp_below + 5u)) {
			return false;
		}
		return prev_hold;
	}
	/* Highest priority: brownout protection when battery voltage is critically low */
	if (vbat_ok && vbat_mv < VAYU_F45_SDP_VBAT_EMERG_MV) {
		return true;
	}
	if (!plugged || !apsd_sdp || soc_pct >= sdp_below + 5u) {
		return false;
	}
	if (icl_ok && icl_ma >= VAYU_F45_SDP_ICL_LIFT_MA && vbat_ok) {
		if (vbat_mv >= VAYU_F45_SDP_VBAT_LIFT_MV) {
			return false; /* 900 mA+ charger with healthy voltage: lift 300/710/825 MHz cap */
		}
		return prev_hold; /* 3500..3599 mV hysteresis band */
	}
	if (!prev_hold && soc_pct < sdp_below) {
		return true;
	}
	return prev_hold;
}

/* ============================================================================
 * 3. Display Compositor: VSync Lead-Time, Adaptive MDP Flush & Frame Recency
 * ============================================================================ */

/*
 * Computes the next hardware-aligned vsyncFired wakeup time in mach_absolute_time ticks.
 * When lead_abs > 0 (clamped strictly to <= frame_abs / 4), targets `lead_abs` ticks BEFORE
 * line 0 so AppleCLCD::vsyncFired() writes VIG0_SRC0_ADDR + CTL0_FLUSH before the frame edge
 * and hardware latches it on the IMMEDIATE vblank (< 1 ms) instead of waiting +8.33 ms!
 * Guarantees returned wakeup is strictly > now_abs (never causes a 0-delay timer storm).
 */
static inline uint64_t
vayu_f45_vsync_next_with_lead(uint64_t now_abs, uint64_t frame_abs,
    uint32_t line, uint32_t vtotal, uint64_t lead_abs)
{
	uint64_t into, next, max_lead;

	if (frame_abs == 0ULL || vtotal == 0u) {
		return 0ULL;
	}
	if (line >= vtotal) {
		line = vtotal - 1u;
	}
	into = (frame_abs * (uint64_t)line) / (uint64_t)vtotal;
	next = (now_abs - into) + frame_abs;
	if (lead_abs == 0ULL) {
		return next;
	}
	max_lead = frame_abs / 4ULL;
	if (lead_abs > max_lead) {
		lead_abs = max_lead;
	}
	if (next > now_abs + lead_abs) {
		next -= lead_abs;
	} else {
		/* Already inside the lead window of this frame: target the lead window of the next frame */
		next = (next + frame_abs) - lead_abs;
	}
	return next;
}

struct vayu_f45_mdp_poll_step {
	bool     use_sleep; /* true -> delay_for_interval(step_us); false -> delay(step_us) */
	uint32_t step_us;
};

/*
 * Adaptive CTL0_FLUSH wait step for vayu_mdp.c scanout_flush():
 *   - First 200 us: tight 50 us delay() so an on-time vblank flush latches immediately with zero scheduler jitter.
 *   - Past 200 us: if sleep_flush_on && can_sleep, sleep 250 us via delay_for_interval() instead of burning
 *     a full CPU core in delay(50) for up to 8.3 ms per frame!
 */
static inline struct vayu_f45_mdp_poll_step
vayu_f45_mdp_flush_poll_step(uint32_t elapsed_us, bool sleep_flush_on, bool can_sleep)
{
	struct vayu_f45_mdp_poll_step st;
	if (sleep_flush_on && can_sleep && elapsed_us >= VAYU_F45_MDP_FAST_SPIN_US) {
		st.use_sleep = true;
		st.step_us = VAYU_F45_MDP_SLEEP_STEP_US;
	} else {
		st.use_sleep = false;
		st.step_us = VAYU_F45_MDP_FAST_STEP_US;
	}
	return st;
}

/* Wired into hakios_display_frames() callback for both vayu_adreno.c and vayu_cpufreq.c */
static inline uint32_t
vayu_f45_display_frames_active(uint64_t last_present_ns, uint64_t now_ns, uint64_t window_ns)
{
	if (last_present_ns == 0ULL || now_ns < last_present_ns) {
		return 0u;
	}
	return (now_ns - last_present_ns) <= window_ns ? 1u : 0u;
}

/* ============================================================================
 * 4. Calm27 `xpcproxy` Collateral-Freeze Cap
 * ============================================================================ */

/*
 * On iOS 27, processes that fail before exec() finishes share comm == "xpcproxy".
 * Capping "xpcproxy" exit-pace sleep to xpcproxy_cap_ms (default 500 ms under vayu_fluency27=1)
 * breaks tight spin loops while preventing 12-second freezes of interactive app/CC launches.
 * All named non-protected crash-loopers keep their full 5/10/15 s or 3/6/12 s pacing untouched!
 */
static inline uint32_t
vayu_f45_calm27_adjust_hold_ms(const char *comm, uint32_t raw_hold_ms, uint32_t xpcproxy_cap_ms)
{
	if (raw_hold_ms == 0u || xpcproxy_cap_ms == 0u || comm == NULL) {
		return raw_hold_ms;
	}
	if (vayu_f45_str_eq(comm, "xpcproxy") && raw_hold_ms > xpcproxy_cap_ms) {
		return xpcproxy_cap_ms;
	}
	return raw_hold_ms;
}

/* ============================================================================
 * 5. ReplayKit HW Venus (`vayu_venus_vt=2`) vs SW `VCPHEVC` Profile Selector
 * ============================================================================ */

struct vayu_f45_replay_plan {
	bool     try_hw_first;        /* true: attempt EnableHardwareAcceleratedVideoEncoder=true first */
	uint32_t hw_max_fps;          /* active FPS gate when HW Venus session succeeds (default 30, up to 60) */
	uint32_t hw_max_inflight;     /* active inflight gate when HW Venus session succeeds (default 3) */
	uint32_t sw_fallback_fps;     /* safe SW VCPHEVC FPS cap if HW unavailable/fails (default 24) */
	uint32_t sw_fallback_inflight;/* safe SW VCPHEVC inflight cap (default 2) */
	uint32_t sw_fallback_threads; /* safe SW VCPHEVC threads (default 2 -> >=5 cores free for USB+WDT) */
};

static inline void
vayu_f45_replay_select_plan(uint32_t venus_vt_mode, bool hw_prefer, bool venus_dev_ok,
    bool has_explicit_fps, uint32_t explicit_fps,
    bool has_explicit_inflight, uint32_t explicit_inflight,
    bool has_explicit_threads, uint32_t explicit_threads,
    struct vayu_f45_replay_plan *out)
{
	if (out == NULL) {
		return;
	}
	vayu_f45_zero(out, sizeof(*out));
	out->sw_fallback_fps = has_explicit_fps
	    ? vayu_f45_clamp_u32(explicit_fps, VAYU_F45_REPLAY_FPS_MIN, VAYU_F45_REPLAY_FPS_MAX)
	    : VAYU_F45_REPLAY_SW_FPS_DEFAULT;
	out->sw_fallback_inflight = has_explicit_inflight
	    ? vayu_f45_clamp_u32(explicit_inflight, VAYU_F45_REPLAY_INFLIGHT_MIN, VAYU_F45_REPLAY_INFLIGHT_MAX)
	    : VAYU_F45_REPLAY_SW_INFLIGHT_DEFAULT;
	out->sw_fallback_threads = has_explicit_threads
	    ? vayu_f45_clamp_u32(explicit_threads, VAYU_F45_REPLAY_THREADS_MIN, VAYU_F45_REPLAY_THREADS_MAX)
	    : VAYU_F45_REPLAY_SW_THREADS_DEFAULT;

	out->try_hw_first = (venus_vt_mode >= 2u && hw_prefer && venus_dev_ok);
	out->hw_max_fps = has_explicit_fps
	    ? vayu_f45_clamp_u32(explicit_fps, VAYU_F45_REPLAY_FPS_MIN, VAYU_F45_REPLAY_FPS_MAX)
	    : VAYU_F45_REPLAY_HW_FPS_DEFAULT;
	out->hw_max_inflight = has_explicit_inflight
	    ? vayu_f45_clamp_u32(explicit_inflight, VAYU_F45_REPLAY_INFLIGHT_MIN, VAYU_F45_REPLAY_INFLIGHT_MAX)
	    : VAYU_F45_REPLAY_HW_INFLIGHT_DEFAULT;
}

/* ============================================================================
 * 6. Metal Exact `metal_nospec` Parser & iOS 27 Cmdline Fluency Auditor
 * ============================================================================ */

static inline bool
vayu_f45_metal_nospec_enabled(const char *cmdline)
{
	return vayu_f45_flag_enabled(cmdline, "metal_nospec");
}

struct vayu_f45_cmdline_audit {
	size_t   payload_bytes;
	size_t   total_bytes;         /* payload_bytes + 355 bootloader prefix */
	bool     over_budget;         /* total_bytes > 3950 */
	bool     has_metal27_fix_trace;    /* vayu_metal27_fix=1/2 enables hm_trace() spam */
	bool     has_metal_io_trace;       /* metal_trace=1 or metal_log_file=1 */
	bool     ev27_missing_gpu_irq;     /* vayu_surface_ev27=1 without vayu_gpu_irq=1 */
	bool     touch_boost_missing_fix;  /* cpufreq_touch_boost=1 without cpufreq_touch_boost_fix=1 */
	bool     turbo_without_wb_fast;    /* vayu_metal_turbo=1 without vayu_metal_wb_fast=1 / vayu_i27_f43=1 */
	bool     calm27_enoexec_spin;      /* vayu_calm27=1 (legacy ENOEXEC spin) without vayu_calm27_f41=1 */
	bool     missing_busy_floor;       /* cpufreq_gov_prop=1 without cpufreq_busy_floor */
	uint32_t warning_count;
};

static inline void
vayu_f45_audit_i27_cmdline(const char *cmdline, struct vayu_f45_cmdline_audit *out)
{
	uint32_t v = 0u;
	bool has_f43 = false, has_wb_fast = false, wb_fast_on = false;
	bool has_ev27 = false, has_gpu_irq = false, has_spi = false;
	bool has_tb = false, has_tbfix = false, has_turbo = false;
	bool has_calm = false, calm_f41 = false, has_prop = false, has_bf = false;
	uint32_t calm_val = 0u, m27fix = 0u;

	if (out == NULL) {
		return;
	}
	vayu_f45_zero(out, sizeof(*out));
	if (cmdline == NULL) {
		return;
	}
	out->payload_bytes = vayu_f45_cstrlen(cmdline);
	out->total_bytes = out->payload_bytes + VAYU_F45_BOOTLOADER_PREFIX_B;
	out->over_budget = (out->total_bytes > VAYU_F45_CMDLINE_SAFE_MAX_B);

	if (vayu_f45_find_u32_arg(cmdline, "vayu_metal27_fix", &m27fix) && (m27fix == 1u || m27fix == 2u)) {
		out->has_metal27_fix_trace = true;
	}
	if ((vayu_f45_find_u32_arg(cmdline, "metal_trace", &v) && v != 0u) ||
	    (vayu_f45_find_u32_arg(cmdline, "metal_log_file", &v) && v != 0u)) {
		out->has_metal_io_trace = true;
	}

	has_ev27 = (vayu_f45_find_u32_arg(cmdline, "vayu_surface_ev27", &v) && v != 0u) ||
	           (vayu_f45_find_u32_arg(cmdline, "vayu_apps27_fix", &v) && v != 0u);
	has_gpu_irq = vayu_f45_find_u32_arg(cmdline, "vayu_gpu_irq", &v) && v != 0u;
	has_spi = vayu_f45_find_u32_arg(cmdline, "vayu_spi", &v) && v != 0u;
	out->ev27_missing_gpu_irq = has_ev27 && (!has_gpu_irq || !has_spi);

	has_tb = vayu_f45_find_u32_arg(cmdline, "cpufreq_touch_boost", &v) && v != 0u;
	has_tbfix = vayu_f45_find_u32_arg(cmdline, "cpufreq_touch_boost_fix", &v) && v != 0u;
	out->touch_boost_missing_fix = has_tb && !has_tbfix;

	has_turbo = vayu_f45_find_u32_arg(cmdline, "vayu_metal_turbo", &v) && v != 0u;
	has_f43 = vayu_f45_find_u32_arg(cmdline, "vayu_i27_f43", &v) && v != 0u;
	has_wb_fast = vayu_f45_find_u32_arg(cmdline, "vayu_metal_wb_fast", &v);
	wb_fast_on = has_wb_fast ? (v != 0u) : has_f43;
	out->turbo_without_wb_fast = has_turbo && !wb_fast_on;

	has_calm = vayu_f45_find_u32_arg(cmdline, "vayu_calm27", &calm_val);
	calm_f41 = vayu_f45_find_u32_arg(cmdline, "vayu_calm27_f41", &v) && v != 0u;
	out->calm27_enoexec_spin = has_calm && calm_val == 1u && !calm_f41;

	has_prop = vayu_f45_find_u32_arg(cmdline, "cpufreq_gov_prop", &v) && v != 0u;
	has_bf = vayu_f45_find_u32_arg(cmdline, "cpufreq_busy_floor", &v) && v != 0u;
	out->missing_busy_floor = has_prop && !has_bf;

	out->warning_count =
	    (uint32_t)out->over_budget +
	    (uint32_t)out->has_metal27_fix_trace +
	    (uint32_t)out->has_metal_io_trace +
	    (uint32_t)out->ev27_missing_gpu_irq +
	    (uint32_t)out->touch_boost_missing_fix +
	    (uint32_t)out->turbo_without_wb_fast +
	    (uint32_t)out->calm27_enoexec_spin +
	    (uint32_t)out->missing_busy_floor;
}

#ifdef __cplusplus
}
#endif

#endif /* _VAYU_I27_FLUENCY_F45_LOGIC_H_ */
