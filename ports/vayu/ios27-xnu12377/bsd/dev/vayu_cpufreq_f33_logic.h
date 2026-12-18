/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * vayu_cpufreq_f33_logic.h -- the "do not stall while the phone is working" floor, as arithmetic.
 *
 * B-f33.  Included by bsd/dev/vayu_cpufreq.c and by the host test
 * tools/vayu/tests/f33/test_f33_mem_cpufreq.c.  Pure C11: <stdbool.h>, <stdint.h>, <stddef.h> and
 * nothing else -- no kernel header, no printf, no static data -- so the decision that puts a group
 * back on a healthy row can be proved on a build machine.
 *
 * What it is for
 * --------------
 * f30-f32, live: cpufreq_gov=1 cpufreq_gov_prop=1 cpufreq_screen_off=1 cpufreq_boot_hold=90, the
 * daily5 profile.  Three separate ways for a working phone to end up on the slowest row:
 *
 *   - cpufreq_boot_hold=90 asks for the top rows until 90 s of uptime and then stops, whatever the
 *     phone is doing.  WidgetRenderer_Default, SpringBoard and iconservicesagent compile Metal
 *     shaders for 20-29 s at a time well past 90 s; the governor meets the *first* sample after the
 *     hold with no history, sees a quiet interval (the compile had not started yet), and the group
 *     goes to 300 MHz exactly when the work arrives.
 *   - cpufreq_screen_off=1 holds every group on its slowest row once the display has been off for
 *     cpufreq_screen_off_ms (5 s) -- a *policy* hold, evaluated with no reference to the load at
 *     all.  A notification lighting and blanking the display, an AOD tick, a screenshot: 5 s later
 *     the phone is at 300 MHz while SpringBoard is still animating the wake.
 *   - both of them are folded into effective_level() as if they were the temperature: the level
 *     that a governor step is compared against cannot tell "the junction is at 85 C" from "nobody
 *     has touched the screen for five seconds".  The first must never be overruled; the second
 *     must be, when there is work to do.
 *
 * What this header decides, per group and per sample
 * --------------------------------------------------
 *   given  the busiest core's share of the interval, cpufreq_busy_floor (MHz, 0 = off),
 *          cpufreq_compile_boost (the group's ~3/4 row while busy), the display-wake boost,
 *          and -- separately -- the *safety* row the temperature and the SDP hold allow,
 *   it answers
 *          the row the floor asks for (0 when it asks for nothing), and
 *          whether the safety row refused it (in which case the caller keeps what it had).
 *
 * The two rules that must never be broken, and are the reason this is a separate, tested function:
 *
 *   1. vayu_thermal_hot wins, always.  The floor is clamped by the safety row *here*
 *      (safety_capped) and again in vayu_cf33_resolve(); a floor can never lift a group above the
 *      row the throttle allows, on any input, including a wake boost on a phone at 90 C.
 *   2. with every argument at its default (busy_floor 0, compile_boost 0, wake_boost 0) the answer
 *      is exactly the f32 answer: "no floor", and vayu_cf33_resolve() returns the row it was given,
 *      unchanged.  Default-off is not a mode: it is the absence of one.
 *
 * The screen-off hold is *policy*, so the busy floor may lift a group out of it (screen_overridden);
 * the temperature and the SDP hold are *safety*, so nothing may.  That split is the fix: f32 could
 * not tell the two apart, which is why a 5 s display blank cost 120 Hz.
 */

#ifndef _VAYU_CPUFREQ_F33_LOGIC_H_
#define _VAYU_CPUFREQ_F33_LOGIC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* As many steps as an OSM table has rows (vayu_cpufreq.c: OSM_ROWS 40), so the caller can copy its
 * ladder in without a decision about which steps matter. */
#define VAYU_CF33_LADDER_MAX     40u

/* The groups this policy knows about: 0 small, 1 big, 2 prime (vayu_cpufreq.c: OSM_DOMAINS, osm_cores). */
#define VAYU_CF33_DOMAINS        3u

/* cpufreq_busy_pct: the share of the interval from which a group counts as working. */
#define VAYU_CF33_BUSY_PCT       50u

/* cpufreq_busy_floor is clamped to this, in MHz (0 means "off" and stays 0). */
#define VAYU_CF33_FLOOR_MIN_MHZ  300u
#define VAYU_CF33_FLOOR_MAX_MHZ  3000u

/* cpufreq_wake_boost_ms is clamped to this; the display is polled no slower than this while it is on. */
#define VAYU_CF33_WAKE_MS_MAX    10000u
#define VAYU_CF33_WAKE_POLL_MS   250u

/* why the floor is in force: for one log line, never for a decision */
enum vayu_cf33_why {
	VAYU_CF33_WHY_NONE = 0,
	VAYU_CF33_WHY_BUSY,             /* cpufreq_busy_floor, the group is working */
	VAYU_CF33_WHY_COMPILE,          /* cpufreq_compile_boost, the group's ~3/4 row */
	VAYU_CF33_WHY_WAKE,             /* the display just came back */
};

struct vayu_cf33_step {
	uint32_t row;                   /* the OSM row index (0..39) */
	uint32_t khz;                   /* its frequency */
};

struct vayu_cf33_ladder {
	uint32_t steps;                 /* 0: no usable table, and then nothing is asked for */
	struct vayu_cf33_step step[VAYU_CF33_LADDER_MAX];       /* fastest first */
};

/* the boot arguments, as decisions rather than as strings (cpufreq_gov=1 is the caller's business) */
struct vayu_cf33_policy {
	uint32_t busy_floor_mhz;        /* cpufreq_busy_floor (0: off) */
	uint32_t busy_pct;              /* cpufreq_busy_pct (50) */
	bool compile_boost;             /* cpufreq_compile_boost=1 (default 0) */
	bool on;                        /* any of the three off-by-default arguments was given */
};

struct vayu_cf33_input {
	uint32_t busy_pct;              /* the busiest core's share of the last interval, per cent */
	uint32_t safety_row;            /* the row the temperature and the SDP hold allow *now* (the
	                                 * group's top row when they allow everything) */
	uint32_t compile_khz;           /* cpufreq_compile_boost: the group's ~3/4 row (0: none) */
	bool wake;                      /* the display-wake boost is in force for this group */
	bool screen_hold;               /* cpufreq_screen_off's policy hold is in force */
};

struct vayu_cf33_output {
	bool on;                        /* the floor asks for something */
	bool safety_capped;             /* it asked faster than the safety row allows: refused */
	bool screen_overridden;         /* it lifts the group out of the screen-off hold */
	enum vayu_cf33_why why;         /* which argument asked */
	uint32_t step;                  /* the ladder step it asks for (0: the top) */
	uint32_t row;                   /* that step's row */
	uint32_t khz;                   /* that step's frequency */
};

/* ---- the boot arguments, clamped once, where the test can see it ---- */

static inline uint32_t
vayu_cf33_clamp_floor_mhz(uint32_t mhz)
{
	if (mhz == 0) {
		return 0;               /* (off: not 300, which would be a floor nobody asked for) */
	}
	if (mhz < VAYU_CF33_FLOOR_MIN_MHZ) {
		return VAYU_CF33_FLOOR_MIN_MHZ;
	}
	return mhz > VAYU_CF33_FLOOR_MAX_MHZ ? VAYU_CF33_FLOOR_MAX_MHZ : mhz;
}

static inline uint32_t
vayu_cf33_clamp_busy_pct(uint32_t pct)
{
	if (pct == 0) {
		return VAYU_CF33_BUSY_PCT;
	}
	return pct > 100 ? 100 : pct;
}

static inline uint32_t
vayu_cf33_clamp_wake_ms(uint32_t ms)
{
	return ms > VAYU_CF33_WAKE_MS_MAX ? VAYU_CF33_WAKE_MS_MAX : ms;
}

static inline void
vayu_cf33_policy_clear(struct vayu_cf33_policy *p)
{
	p->busy_floor_mhz = 0;
	p->busy_pct = VAYU_CF33_BUSY_PCT;
	p->compile_boost = false;
	p->on = false;
}

/* ---- the ladder ---- */

/* the frequency of the top row (0: no ladder) */
static inline uint32_t
vayu_cf33_top_khz(const struct vayu_cf33_ladder *l)
{
	if (l == NULL || l->steps == 0) {
		return 0;
	}
	return l->step[0].khz;
}

/*
 * The slowest step whose frequency still covers `khz` -- the same rule as ladder_step_for() in
 * vayu_cpufreq.c, so the floor and the proportional governor agree about where 1500 MHz is.  A `khz`
 * above the top row is step 0; one below every row is the slowest step.
 */
static inline uint32_t
vayu_cf33_step_for_khz(const struct vayu_cf33_ladder *l, uint32_t khz)
{
	uint32_t step = 0;

	if (l == NULL || l->steps == 0 || khz == 0) {
		return 0;
	}
	for (uint32_t i = 1; i < l->steps && i < VAYU_CF33_LADDER_MAX; i++) {
		if (l->step[i].khz < khz) {
			break;
		}
		step = i;
	}
	return step;
}

/* ---- the decision ---- */

/*
 * One group, one sample.  `out` is written in full: a decision that asked for nothing leaves it all
 * zero, so a caller that copies it into its state and later reads it never sees a stale row.
 */
static inline void
vayu_cf33_decide(const struct vayu_cf33_policy *p, const struct vayu_cf33_input *in,
    const struct vayu_cf33_ladder *l, struct vayu_cf33_output *out)
{
	uint32_t want = 0, step, top;
	enum vayu_cf33_why why = VAYU_CF33_WHY_NONE;

	out->on = false;
	out->safety_capped = false;
	out->screen_overridden = false;
	out->why = VAYU_CF33_WHY_NONE;
	out->step = 0;
	out->row = 0;
	out->khz = 0;
	if (p == NULL || in == NULL || l == NULL || l->steps == 0) {
		return;                 /* (no table: nothing to ask for, and nothing changes) */
	}
	if (!p->on) {
		return;                 /* (every argument off: f32's answer, whatever the inputs say) */
	}
	top = l->step[0].khz;
	if (top == 0) {
		return;
	}
	if (in->wake) {
		want = top;             /* the display is back: the top row at once */
		why = VAYU_CF33_WHY_WAKE;
	} else if (in->busy_pct >= vayu_cf33_clamp_busy_pct(p->busy_pct)) {
		if (p->busy_floor_mhz != 0) {
			want = vayu_cf33_clamp_floor_mhz(p->busy_floor_mhz) * 1000u;
			why = VAYU_CF33_WHY_BUSY;
		}
		if (p->compile_boost && in->compile_khz != 0 && in->compile_khz > want) {
			want = in->compile_khz;
			why = VAYU_CF33_WHY_COMPILE;
		}
	}
	if (want == 0) {
		return;                 /* (quiet group, or nothing asked: as f32) */
	}
	if (want > top) {
		want = top;             /* (never above the group's own top row) */
	}
	step = vayu_cf33_step_for_khz(l, want);
	out->on = true;
	out->why = why;
	out->step = step;
	out->row = l->step[step].row;
	out->khz = l->step[step].khz;
	/* the temperature and the SDP hold are not negotiable: higher OSM row = faster, so row > safety_row is refused */
	out->safety_capped = out->row > in->safety_row;
	out->screen_overridden = in->screen_hold && !out->safety_capped;
}

/*
 * The row to write: the faster of what the levels/governor asked for and what the floor asks for,
 * clamped so that it can never be faster than the safety row.  With the floor off -- or refused by
 * the safety row -- `chosen` comes back untouched, which is f32 to the letter.
 *
 * `khz_out` (may be NULL) follows the row: the floor's frequency when the floor won, the caller's
 * otherwise.
 */
static inline uint32_t
vayu_cf33_resolve(uint32_t chosen_row, uint32_t chosen_khz, uint32_t safety_row,
    const struct vayu_cf33_output *o, uint32_t *khz_out)
{
	if (khz_out != NULL) {
		*khz_out = chosen_khz;
	}
	if (o == NULL || !o->on || o->safety_capped) {
		return chosen_row;
	}
	if (o->row <= chosen_row) {
		return chosen_row;      /* (the floor asks for nothing faster: nothing changes) */
	}
	if (o->row > safety_row) {
		/* (refused: the throttle's row is the last word, and the caller's row and frequency stand) */
		return chosen_row;
	}
	if (khz_out != NULL) {
		*khz_out = o->khz;
	}
	return o->row;
}

/* ---- the display-wake boost ---- */

/*
 * off -> on: arm the boost until now + ms.  Anything else (on -> on, on -> off, ms 0 -- the default
 * with cpufreq_wake_boost=0) returns false and leaves `until_ns` alone, so a caller that only arms
 * on the transition cannot accidentally extend the boost every tick.
 */
static inline bool
vayu_cf33_wake_arm(uint64_t now_ns, bool off_before, bool off_now, uint32_t ms, uint64_t *until_ns)
{
	uint64_t span;

	if (until_ns == NULL || ms == 0 || !off_before || off_now) {
		return false;
	}
	span = (uint64_t)vayu_cf33_clamp_wake_ms(ms) * UINT64_C(1000000);
	if (now_ns > UINT64_MAX - span) {
		return false;
	}
	*until_ns = now_ns + span;
	return true;
}

/* is the boost still in force? (0 is "never armed", not "armed at boot") */
static inline bool
vayu_cf33_wake_live(uint64_t now_ns, uint64_t until_ns)
{
	return until_ns != 0 && now_ns < until_ns;
}

/* the groups the wake boost lifts: the big and the prime one (domain >= 1), plus the small one when
 * the caller asks for it (cpufreq_wake_boost_all=1) */
static inline bool
vayu_cf33_wake_domain(uint32_t domain, bool all)
{
	return all || domain >= 1;
}

#endif /* _VAYU_CPUFREQ_F33_LOGIC_H_ */
