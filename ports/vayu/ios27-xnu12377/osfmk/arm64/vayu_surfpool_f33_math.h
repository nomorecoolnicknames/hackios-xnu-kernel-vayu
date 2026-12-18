/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * vayu_surfpool_f33_math.h -- where the vayu_surface_pool's slots below 4 GiB go, as arithmetic.
 *
 * B-f33.  This header is included by bsd/arm/vayu_mem.c (the surface pool's EARLY_BOOT reservation) and by
 * tools/vayu/tests/f33/test_f33_mem_cpufreq.c on the host.  It is pure C11: <stdbool.h>, <stdint.h>,
 * <stddef.h> and nothing else, no kernel header, no libc call, no static data -- so the same lines that
 * decide the placement on the phone can be proved on a build machine.
 *
 * What it is for
 * --------------
 * f32d, POCO X3 Pro (11cc4e72, 8 GB), vayu_surface_pool=3 vayu27=1 vayu_surface_contig=1:
 *
 *     VAYU SURFPOOL: reserve slot 0 pa 0xfe848000 bytes 10452992 below4g
 *     VAYU SURFPOOL: reserve slot 1 pa 0xff240000 bytes 10452992 below4g
 *     VAYU SURFPOOL: reserve slot 2 failed (3); keeping 2 slots
 *
 * 0xfe848000 + 0x9f8000 = 0xff240000: the two slots are one 20.9 MB run in the topmost 24.8 MB of the
 * below-4-GiB window (0x100000000 - 0xfe848000 = 24.8 MB), and what is left of that band is 3.78 MB
 * against the 10.45 MB the third slot needs.  So the third call came back 3 (KERN_NO_SPACE) -- not
 * "SM8150 has no memory below 4 GiB": it has ~2 GiB of it, and 3 x 10.45 MB is 4 % of that.  The
 * caller asked three times with one and the same ceiling (max_pnum = the last page below 4 GiB), each
 * answer came from the top of that window, and when the top band was used up the allocator said "no
 * space" and the caller stopped.  Nothing ever asked lower, and nothing checked that the three
 * addresses were placed as a set.
 *
 * So the two things this header computes are the two things the caller lacked:
 *
 *   1. vayu_f33_plan_pool(): a *plan* for all N slots together.  First one contiguous N-slot run
 *      (31.35 MB for three), then one slot at a time, and at each step a *ladder* of ceilings that
 *      steps down through the below-4-GiB window instead of hammering the same top band.  A top guard
 *      band (2 MiB by default) keeps the slots out of the last pages below 4 GiB, which is where the
 *      kernel's own low allocations land.
 *   2. vayu_f33_validate(): the invariant on the *result*, checked with the addresses the allocator
 *      really returned -- 16K aligned, inside [base, base + bytes), entirely below the ceiling, no two
 *      slots overlapping, no slot in the guard band.  The kernel calls this before it keeps a slot, so
 *      an allocator that answers outside the contract is given the run back instead of being trusted.
 *
 * f32 behaviour is kept exactly, and is modelable: vayu_f33_plan_legacy() is the f32 caller -- one
 * ceiling, one window, one kmem_alloc_contig() per slot, no retry, no guard, no set check.  On the
 * SM8150 map of the f32d boot it puts the two slots at 0xff240000 and 0xfe848000 (the two addresses
 * of the log) and returns KERN_NO_SPACE (3) for the third, which is the bug the test reproduces.
 *
 * The model, stated plainly (this is arithmetic, not a model of XNU's page allocator)
 * ----------------------------------------------------------------------------------
 *   - Physical memory is a list of free regions [base, end), page aligned, below and above 4 GiB.
 *   - A run of `bytes` at `align` fits a region when it lies entirely inside it, page-aligned and
 *     align-aligned, and inside [low, high).
 *   - One `window` bounds how far below the ceiling a single request may look -- which is what a
 *     contig allocation with a fixed max_pnum does.  The legacy model uses VAYU_F33_LEGACY_WINDOW;
 *     the f33 planner searches the whole map below each rung (window 0), because its rungs, not its
 *     luck, decide how low it looks.
 *   - Direction: a linear scan of the free pages takes the *lowest* fit in its window, which is why
 *     f32d's two slots are 0xfe848000 and then 0xff240000 -- the bottom of the only free band below
 *     4 GiB, then the next page up.  The planner asks for the *highest* fit below each rung instead:
 *     with a scan that fills from the bottom, the pages nearest the ceiling are the last ones taken
 *     by everybody else, so a slot placed there survives the boot.  Both are first-fit; the end of
 *     the window is the caller's choice.
 *
 * The numbers the header refuses to guess are the caller's: VAYU_SURFACE_POOL_BYTES (10.45 MB,
 * 0x9f8000 = 638 16K pages) comes from <arm/vayu_surface_pool.h>; the regions come from the loader;
 * the ceiling comes from the boot args.  Everything else is here, in one place, with a test.
 */

#ifndef _VAYU_SURFPOOL_F33_MATH_H_
#define _VAYU_SURFPOOL_F33_MATH_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The 4 GiB line every slot of the pool must stay under (a 32-bit DMA master's limit). */
#define VAYU_F33_GIB4           (UINT64_C(1) << 32)

/* The page this kernel is built with (vayu_mem.c: __ARM_16K_PG__, "VAYU: 16K pages"). */
#define VAYU_F33_PAGE           (UINT64_C(16384))

/* The slot the f32d log shows, kept here so the host test can name it: 10.45 MB = 0x9f8000 = 638 pages. */
#define VAYU_F33_SLOT_BYTES     (UINT64_C(0x9F8000))

/* At most this many slots are planned below 4 GiB (asked for more: capped, and said so). */
#define VAYU_F33_POOL_CAP      4u

/* Bounds of the fixed-size arrays; the kernel's own limits are what matter, these only size them. */
#define VAYU_F33_MAX_SLOTS     8u
#define VAYU_F33_MAX_REGIONS   12u
#define VAYU_F33_LADDER        4u

/* The band at the top of the below-4-GiB window that is never used, unless the boot args say otherwise. */
#define VAYU_F33_DEFAULT_GUARD  (UINT64_C(2) << 20)

/*
 * How far below its ceiling one request looks.  This is the number that made f32d fail: the caller
 * gave the allocator a ceiling and no way to look anywhere but the top, and the top band held two
 * slots and not three.  The legacy model below uses it; the f33 planner does not need it.
 */
#define VAYU_F33_LEGACY_WINDOW  (UINT64_C(64) << 20)

/* The kernel's own codes, so a log line and the header agree about what "(3)" meant. */
#define VAYU_F33_OK             0
#define VAYU_F33_NO_SPACE       3       /* KERN_NO_SPACE: no such run below the ceiling */
#define VAYU_F33_INVALID        4       /* KERN_INVALID_ARGUMENT */
#define VAYU_F33_FAILURE        5       /* KERN_FAILURE: a run came back outside the contract */

/* What vayu_f33_validate() found wrong with a plan; 0 is the only good answer. */
#define VAYU_F33_BAD_BYTES      (1u << 0)       /* the slot size is 0, or not a whole number of pages */
#define VAYU_F33_BAD_ALIGN      (1u << 1)       /* align is 0, not a power of two, or below a page */
#define VAYU_F33_BAD_TOO_MANY   (1u << 2)       /* more slots in the plan than VAYU_F33_MAX_SLOTS */
#define VAYU_F33_BAD_ADDRESS    (1u << 3)       /* a slot is not 16K / align aligned */
#define VAYU_F33_BAD_ABOVE      (1u << 4)       /* a slot ends at or above the ceiling (4 GiB, or less) */
#define VAYU_F33_BAD_OVERLAP    (1u << 5)       /* two slots share a page */
#define VAYU_F33_BAD_OUTSIDE    (1u << 6)       /* a slot is not inside any region of the map */
#define VAYU_F33_BAD_WRAP       (1u << 7)       /* base + bytes overflows 64 bits */

struct vayu_f33_region {
	uint64_t base, end;                     /* [base, end), page aligned, base < end */
};

struct vayu_f33_map {
	uint32_t count;
	struct vayu_f33_region region[VAYU_F33_MAX_REGIONS];
};

struct vayu_f33_plan {
	uint32_t slots;                         /* how many were placed */
	uint32_t reserved;                      /* (padding: keep the struct's layout obvious) */
	uint64_t bytes;                         /* one slot, as planned (page rounded) */
	uint64_t pa[VAYU_F33_MAX_SLOTS];        /* the addresses, in placement order */
	uint32_t rung;                          /* the ladder rung the plan settled on (0: the ceiling itself) */
	uint32_t tried;                         /* ceiling(s) that were tried */
	uint32_t last_error;                    /* the code of the attempt that stopped it (0: all placed) */
	bool single_block;                      /* one contiguous N-slot run, split into slots */
	bool capped;                            /* the request was above VAYU_F33_POOL_CAP */
};

/* ---- small arithmetic ---- */

/* v rounded down to a multiple of a (a a power of two, or 1). */
static inline uint64_t
vayu_f33_round_down(uint64_t v, uint64_t a)
{
	return a > 1 ? (v & ~(a - 1)) : v;
}

/* v rounded up to a multiple of a; v + a - 1 cannot overflow for the addresses here, but is checked. */
static inline uint64_t
vayu_f33_round_up(uint64_t v, uint64_t a)
{
	uint64_t up;

	if (a <= 1) {
		return v;
	}
	if (v > UINT64_MAX - (a - 1)) {
		return 0;
	}
	up = vayu_f33_round_down(v + a - 1, a);
	return up;
}

/* a is a power of two and at least one page: the only alignments this header accepts. */
static inline bool
vayu_f33_align_ok(uint64_t a)
{
	return a >= VAYU_F33_PAGE && (a & (a - 1)) == 0 && (a % VAYU_F33_PAGE) == 0;
}

/* what a kernel code means, for a log line ("reserve slot 2 failed (3)" -> "KERN_NO_SPACE") */
static inline const char *
vayu_f33_reason(uint32_t code)
{
	switch (code) {
	case VAYU_F33_OK:
		return "KERN_SUCCESS";
	case VAYU_F33_NO_SPACE:
		return "KERN_NO_SPACE";
	case VAYU_F33_INVALID:
		return "KERN_INVALID_ARGUMENT";
	case VAYU_F33_FAILURE:
		return "KERN_FAILURE";
	default:
		return "other";
	}
}

/* what vayu_f33_validate() found, first problem only, for a log line */
static inline const char *
vayu_f33_problem(uint32_t bad)
{
	switch (bad) {
	case 0:
		return "none";
	case VAYU_F33_BAD_BYTES:
		return "slot size";
	case VAYU_F33_BAD_ALIGN:
		return "alignment";
	case VAYU_F33_BAD_TOO_MANY:
		return "too many slots";
	case VAYU_F33_BAD_ADDRESS:
		return "address not aligned";
	case VAYU_F33_BAD_ABOVE:
		return "above the ceiling";
	case VAYU_F33_BAD_OVERLAP:
		return "two slots overlap";
	case VAYU_F33_BAD_OUTSIDE:
		return "outside the memory map";
	case VAYU_F33_BAD_WRAP:
		return "base + bytes wraps";
	default:
		return "several";
	}
}

/* ---- the map ---- */

static inline bool
vayu_f33_map_add(struct vayu_f33_map *m, uint64_t base, uint64_t end)
{
	uint64_t b = vayu_f33_round_up(base, VAYU_F33_PAGE);
	uint64_t e = vayu_f33_round_down(end, VAYU_F33_PAGE);

	if (m == NULL || m->count == VAYU_F33_MAX_REGIONS || e <= b) {
		return false;
	}
	m->region[m->count].base = b;
	m->region[m->count].end = e;
	m->count++;
	return true;
}

/* the lowest page any region starts at (the ladder's floor); 0 when the map is empty */
static inline uint64_t
vayu_f33_map_low(const struct vayu_f33_map *m)
{
	uint64_t low = 0;

	if (m == NULL) {
		return 0;
	}
	for (uint32_t i = 0; i < m->count && i < VAYU_F33_MAX_REGIONS; i++) {
		if (low == 0 || m->region[i].base < low) {
			low = m->region[i].base;
		}
	}
	return low;
}

/* is [base, base + bytes) inside one region? (what the kernel cannot check: it has no map there) */
static inline bool
vayu_f33_map_has(const struct vayu_f33_map *m, uint64_t base, uint64_t bytes)
{
	uint64_t end;

	if (m == NULL || __builtin_add_overflow(base, bytes, &end)) {
		return true;                    /* (no map: nothing to check against) */
	}
	for (uint32_t i = 0; i < m->count && i < VAYU_F33_MAX_REGIONS; i++) {
		if (base >= m->region[i].base && end <= m->region[i].end) {
			return true;
		}
	}
	return false;
}

/*
 * Take [base, base + bytes) out of the map: the region it lies in becomes two, or shrinks, or goes.
 * A full array drops the smaller half rather than the larger one: the planner then simply does not
 * place anything there, which can only make it plan fewer slots, never an overlapping one.
 */
static inline void
vayu_f33_map_take(struct vayu_f33_map *m, uint64_t base, uint64_t bytes)
{
	uint64_t end;

	if (m == NULL || bytes == 0 || __builtin_add_overflow(base, bytes, &end)) {
		return;
	}
	for (uint32_t i = 0; i < m->count && i < VAYU_F33_MAX_REGIONS; i++) {
		struct vayu_f33_region *r = &m->region[i];

		if (base < r->base || end > r->end) {
			continue;               /* (not this one: the caller placed inside a region) */
		}
		if (base == r->base && end == r->end) {
			for (uint32_t j = i + 1; j < m->count; j++) {
				m->region[j - 1] = m->region[j];
			}
			m->count--;
			return;
		}
		if (base == r->base) {
			r->base = end;
			return;
		}
		if (end == r->end) {
			r->end = base;
			return;
		}
		/* a hole in the middle: [r->base, base) and [end, r->end); the larger half is kept */
		if (m->count < VAYU_F33_MAX_REGIONS) {
			m->region[m->count].base = end;
			m->region[m->count].end = r->end;
			m->count++;
			r->end = base;
		} else if (base - r->base >= r->end - end) {
			r->end = base;
		} else {
			r->base = end;
		}
		return;
	}
}

/* ---- one run, at a ceiling, inside a window ---- */

/*
 * The highest `bytes` run at `align` that fits a region and lies in [low, high): the address the
 * allocator is asked for, and the one it answers with when the top of the window is free.
 * `low`/`high` are the window's bounds; the region's own bounds are intersected in.
 */
static inline bool
vayu_f33_fit_region(const struct vayu_f33_region *r, uint64_t low, uint64_t high,
    uint64_t bytes, uint64_t align, uint64_t *pa)
{
	uint64_t lo, hi, start;

	if (r == NULL || pa == NULL || bytes == 0 || high <= low || r->end <= low || r->base >= high) {
		return false;
	}
	lo = r->base > low ? r->base : low;
	hi = r->end < high ? r->end : high;
	if (hi <= lo || hi - lo < bytes) {
		return false;
	}
	start = vayu_f33_round_down(hi - bytes, align);
	if (start < lo || start > hi - bytes) {
		return false;
	}
	*pa = start;
	return true;
}

/*
 * The lowest such run: what a linear scan of the free pages returns first, and what f32d's two
 * addresses are (0xfe848000, then 0xff240000 directly above it).
 */
static inline bool
vayu_f33_fit_region_low(const struct vayu_f33_region *r, uint64_t low, uint64_t high,
    uint64_t bytes, uint64_t align, uint64_t *pa)
{
	uint64_t lo, hi, start;

	if (r == NULL || pa == NULL || bytes == 0 || high <= low || r->end <= low || r->base >= high) {
		return false;
	}
	lo = r->base > low ? r->base : low;
	hi = r->end < high ? r->end : high;
	if (hi <= lo || hi - lo < bytes) {
		return false;
	}
	start = vayu_f33_round_up(lo, align);
	if (start > hi - bytes) {
		return false;
	}
	*pa = start;
	return true;
}

/*
 * The highest fit anywhere in the map below `ceiling`, looking no further down than `window`
 * (0: the whole map).  This is one request: the caller's velocity is what the kernel's
 * kmem_alloc_contig() has, one ceiling and one answer.
 */
static inline bool
vayu_f33_fit_top(const struct vayu_f33_map *m, uint64_t bytes, uint64_t align,
    uint64_t ceiling, uint64_t window, uint64_t *pa)
{
	uint64_t low, best = 0;
	bool found = false;

	if (m == NULL || pa == NULL || bytes == 0 || ceiling == 0) {
		return false;
	}
	low = window != 0 && ceiling > window ? ceiling - window : 0;
	for (uint32_t i = 0; i < m->count && i < VAYU_F33_MAX_REGIONS; i++) {
		uint64_t at;

		if (!vayu_f33_fit_region(&m->region[i], low, ceiling, bytes, align, &at)) {
			continue;
		}
		if (!found || at > best) {
			best = at;
			found = true;
		}
	}
	if (found) {
		*pa = best;
	}
	return found;
}

/* the same, the other way round: the lowest fit (the legacy model's linear scan) */
static inline bool
vayu_f33_fit_low(const struct vayu_f33_map *m, uint64_t bytes, uint64_t align,
    uint64_t ceiling, uint64_t window, uint64_t *pa)
{
	uint64_t low, best = 0;
	bool found = false;

	if (m == NULL || pa == NULL || bytes == 0 || ceiling == 0) {
		return false;
	}
	low = window != 0 && ceiling > window ? ceiling - window : 0;
	for (uint32_t i = 0; i < m->count && i < VAYU_F33_MAX_REGIONS; i++) {
		uint64_t at;

		if (!vayu_f33_fit_region_low(&m->region[i], low, ceiling, bytes, align, &at)) {
			continue;
		}
		if (!found || at < best) {
			best = at;
			found = true;
		}
	}
	if (found) {
		*pa = best;
	}
	return found;
}

/* ---- the ceiling ladder ---- */

/*
 * The ceilings to ask with, highest first: the ceiling itself, then the three quarters of the span
 * above `low` -- so a caller that cannot get its run at the top of the below-4-GiB window asks again
 * a quarter of the window lower, and again, instead of repeating the request that just failed.
 * Rungs that cannot hold `bytes` above `low` are dropped, so every rung returned can fit one slot.
 */
static inline uint32_t
vayu_f33_ladder(uint64_t max_pa, uint64_t low, uint64_t bytes, uint64_t rungs[VAYU_F33_LADDER])
{
	uint64_t span, quarter, floor;
	uint32_t n = 0;

	if (rungs == NULL || bytes == 0 || max_pa <= low) {
		return 0;
	}
	low = vayu_f33_round_up(low, VAYU_F33_PAGE);
	if (low == 0 || max_pa <= low) {
		return 0;
	}
	floor = low + bytes;                    /* (a rung below this cannot hold even one slot) */
	span = max_pa - low;
	quarter = vayu_f33_round_down(span / 4, VAYU_F33_PAGE);
	for (uint32_t i = 0; i < VAYU_F33_LADDER; i++) {
		uint64_t rung = i == 0 ? max_pa : low + quarter * (VAYU_F33_LADDER - i);

		rung = vayu_f33_round_down(rung, VAYU_F33_PAGE);
		if (rung < floor) {
			continue;
		}
		if (n != 0 && rung >= rungs[n - 1]) {
			continue;               /* (strictly descending: one attempt per rung) */
		}
		rungs[n++] = rung;
	}
	return n;
}

/* ---- the two callers ---- */

static inline void
vayu_f33_plan_clear(struct vayu_f33_plan *p, uint64_t bytes)
{
	uint32_t i;

	p->slots = 0;
	p->reserved = 0;
	p->bytes = bytes;
	for (i = 0; i < VAYU_F33_MAX_SLOTS; i++) {
		p->pa[i] = 0;
	}
	p->rung = 0;
	p->tried = 0;
	p->last_error = VAYU_F33_OK;
	p->single_block = false;
	p->capped = false;
}

/*
 * The f32 caller, as a model: one ceiling (4 GiB, or max_pa), one window, one request per slot, the
 * lowest fit each time (a linear scan of the eligible pages), no retry and no guard.  Its purpose is
 * to be wrong in exactly the way the f32d log is wrong -- and then to be replaced by
 * vayu_f33_plan_pool() below.
 */
static inline uint32_t
vayu_f33_plan_legacy(const struct vayu_f33_map *m, uint32_t requested, uint64_t bytes,
    uint64_t align, uint64_t max_pa, struct vayu_f33_plan *plan)
{
	struct vayu_f33_map work;
	uint64_t ceiling = max_pa != 0 && max_pa < VAYU_F33_GIB4 ? max_pa : VAYU_F33_GIB4;

	if (plan == NULL || m == NULL) {
		return 0;
	}
	if (bytes == 0 || !vayu_f33_align_ok(align)) {
		vayu_f33_plan_clear(plan, bytes);
		plan->last_error = VAYU_F33_INVALID;
		return 0;
	}
	if (requested > VAYU_F33_MAX_SLOTS) {
		requested = VAYU_F33_MAX_SLOTS;
	}
	vayu_f33_plan_clear(plan, vayu_f33_round_up(bytes, VAYU_F33_PAGE));
	work = *m;
	for (uint32_t i = 0; i < requested; i++) {
		uint64_t pa = 0;

		plan->tried++;
		if (!vayu_f33_fit_low(&work, plan->bytes, align, ceiling, VAYU_F33_LEGACY_WINDOW, &pa)) {
			plan->last_error = VAYU_F33_NO_SPACE;
			return plan->slots;
		}
		plan->pa[plan->slots++] = pa;
		vayu_f33_map_take(&work, pa, plan->bytes);
	}
	return plan->slots;
}

/*
 * The f33 planner.  For `requested` slots of `bytes` at `align`, entirely below
 * min(max_pa, 4 GiB) and entirely below min(max_pa, 4 GiB) - guard:
 *
 *   1. one contiguous run of requested x bytes (a single reservation, split into slots), from the
 *      highest rung that can hold it; f32 never tried this, and for three slots it is the difference
 *      between 31.35 MB of luck and 31.35 MB of arithmetic;
 *   2. failing that, one slot at a time over the ladder, highest rung first, the whole map below each
 *      rung -- so a fragmented top band costs a rung, not a slot;
 *   3. graceful at every step: fewer slots than asked for, last_error set, never more than
 *      VAYU_F33_POOL_CAP, never a slot outside the map, never two on the same page.
 *
 * `requested == 0` is the default (`vayu_surface_pool=0`) and does nothing at all.
 */
static inline uint32_t
vayu_f33_plan_pool(const struct vayu_f33_map *m, uint32_t requested, uint64_t bytes,
    uint64_t align, uint64_t max_pa, uint64_t guard, struct vayu_f33_plan *plan)
{
	struct vayu_f33_map work;
	uint64_t ceiling, low, rungs[VAYU_F33_LADDER];
	uint32_t n, i;

	if (plan == NULL) {
		return 0;
	}
	if (bytes == 0 || !vayu_f33_align_ok(align) || m == NULL) {
		vayu_f33_plan_clear(plan, bytes);
		plan->last_error = VAYU_F33_INVALID;
		return 0;
	}
	bytes = vayu_f33_round_up(bytes, VAYU_F33_PAGE);
	vayu_f33_plan_clear(plan, bytes);
	if (requested == 0) {
		return 0;                       /* (vayu_surface_pool=0: off, exactly as f32) */
	}
	if (requested > VAYU_F33_POOL_CAP) {
		requested = VAYU_F33_POOL_CAP;
		plan->capped = true;
	}
	ceiling = max_pa != 0 && max_pa < VAYU_F33_GIB4 ? max_pa : VAYU_F33_GIB4;
	if (ceiling > VAYU_F33_GIB4) {
		ceiling = VAYU_F33_GIB4;
	}
	if (guard >= ceiling) {
		guard = 0;
	}
	ceiling -= guard;
	low = vayu_f33_map_low(m);
	if (ceiling <= low || low == 0) {
		plan->last_error = VAYU_F33_NO_SPACE;
		return 0;
	}
	n = vayu_f33_ladder(ceiling, low, bytes, rungs);
	if (n == 0) {
		plan->last_error = VAYU_F33_NO_SPACE;
		return 0;
	}
	work = *m;
	/* 1. one run for every slot (one reservation, split: fewer requests, one contiguity) */
	if (requested <= VAYU_F33_MAX_SLOTS && bytes <= UINT64_MAX / requested) {
		uint64_t total = bytes * requested;

		for (i = 0; i < n; i++) {
			uint64_t at = 0;

			plan->tried++;
			if (!vayu_f33_fit_top(&work, total, align, rungs[i], 0, &at)) {
				continue;
			}
			for (uint32_t k = 0; k < requested; k++) {
				plan->pa[k] = at + (uint64_t)k * bytes;
			}
			plan->slots = requested;
			plan->rung = i;
			plan->single_block = true;
			plan->last_error = VAYU_F33_OK;
			return plan->slots;
		}
	}
	/* 2. one slot at a time, from the top of each rung down */
	plan->rung = 0;
	for (i = 0; i < n && plan->slots < requested; i++) {
		plan->tried++;
		plan->rung = i;
		for (;;) {
			uint64_t at = 0;

			if (!vayu_f33_fit_top(&work, bytes, align, rungs[i], 0, &at)) {
				break;
			}
			plan->pa[plan->slots++] = at;
			vayu_f33_map_take(&work, at, bytes);
			if (plan->slots == requested) {
				break;
			}
		}
		if (plan->slots >= requested) {
			break;
		}
	}
	if (plan->slots < requested) {
		plan->last_error = VAYU_F33_NO_SPACE;
	}
	return plan->slots;
}

/* ---- the invariant on the result ---- */

/*
 * Everything the pool's slots must satisfy, checked on the addresses that really came back:
 * a whole number of pages, 16K/align aligned, entirely below the ceiling, no two on the same page,
 * and (when a map is given) inside RAM the loader named.  0: the plan is sound.
 */
static inline uint32_t
vayu_f33_validate(const struct vayu_f33_plan *p, uint64_t bytes, uint64_t align,
    uint64_t max_pa, const struct vayu_f33_map *m)
{
	uint64_t ceiling = max_pa != 0 && max_pa < VAYU_F33_GIB4 ? max_pa : VAYU_F33_GIB4;
	uint64_t want = vayu_f33_round_up(bytes, VAYU_F33_PAGE);
	uint32_t bad = 0;

	if (p == NULL || bytes == 0 || want == 0) {
		return VAYU_F33_BAD_BYTES;
	}
	if (!vayu_f33_align_ok(align)) {
		return VAYU_F33_BAD_ALIGN;
	}
	if (p->slots > VAYU_F33_MAX_SLOTS) {
		return VAYU_F33_BAD_TOO_MANY;
	}
	if (p->bytes != want) {
		bad |= VAYU_F33_BAD_BYTES;
	}
	for (uint32_t i = 0; i < p->slots && i < VAYU_F33_MAX_SLOTS; i++) {
		uint64_t base = p->pa[i], end;

		if ((base & (align - 1)) != 0 || (base & (VAYU_F33_PAGE - 1)) != 0) {
			bad |= VAYU_F33_BAD_ADDRESS;
		}
		if (__builtin_add_overflow(base, want, &end)) {
			bad |= VAYU_F33_BAD_WRAP;
			continue;
		}
		if (end > ceiling) {
			bad |= VAYU_F33_BAD_ABOVE;
		}
		if (m != NULL && !vayu_f33_map_has(m, base, want)) {
			bad |= VAYU_F33_BAD_OUTSIDE;
		}
		for (uint32_t j = 0; j < i; j++) {
			uint64_t other = p->pa[j];

			if (base < other + want && other < end) {
				bad |= VAYU_F33_BAD_OVERLAP;
			}
		}
	}
	return bad;
}

/* the last page a plan may use (its highest slot's end), 0 when it has none: for a log line */
static inline uint64_t
vayu_f33_plan_top(const struct vayu_f33_plan *p)
{
	uint64_t top = 0;

	if (p == NULL) {
		return 0;
	}
	for (uint32_t i = 0; i < p->slots && i < VAYU_F33_MAX_SLOTS; i++) {
		uint64_t end = p->pa[i] + (p->bytes != 0 ? p->bytes : VAYU_F33_SLOT_BYTES);

		if (end > top) {
			top = end;
		}
	}
	return top;
}

/* the room left below `ceiling` in a map, for a log line when a slot did not fit (0: none) */
static inline uint64_t
vayu_f33_room_below(const struct vayu_f33_map *m, uint64_t ceiling)
{
	uint64_t room = 0;

	if (m == NULL) {
		return 0;
	}
	for (uint32_t i = 0; i < m->count && i < VAYU_F33_MAX_REGIONS; i++) {
		uint64_t end = m->region[i].end < ceiling ? m->region[i].end : ceiling;

		if (end > m->region[i].base) {
			room += end - m->region[i].base;
		}
	}
	return room;
}

#endif /* _VAYU_SURFPOOL_F33_MATH_H_ */
