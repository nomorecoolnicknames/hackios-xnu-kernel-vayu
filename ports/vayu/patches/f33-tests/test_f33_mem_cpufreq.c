/*
 * test_f33_mem_cpufreq.c -- the host test of B-f33's two pure-C headers, on the memory map and the row tables this
 * phone really has.
 *
 *   gcc -std=c11 -Wall -Wextra -Werror -O2 -I. test_f33_mem_cpufreq.c -o test_f33_mem_cpufreq && ./test_f33_mem_cpufreq
 *
 * What it proves, and why each of these is here:
 *
 *  1. vayu_f33_plan_legacy() -- the f32 caller -- puts the two slots of the f32d log at 0xfe848000 and 0xff240000 and
 *     returns KERN_NO_SPACE (3) for the third.  The bug is reproduced before it is fixed: if this test ever stops
 *     reproducing the log, the map it is written against stopped being the phone's.
 *  2. vayu_f33_plan_pool() places three, and four, slots on the same map -- below 0x100000000, page aligned, outside
 *     the top guard, inside a region, and on no page another slot owns -- where f32 placed two.
 *  3. The same, on the other realistic SM8150 maps (6 GB and 8 GB, carveouts, a fragmented top band, a map with
 *     nothing below 4 GiB, a map with room for exactly two slots).
 *  4. Graceful fallback: fewer slots than asked for is a count and a code, never a panic, never an address outside
 *     the contract.
 *  5. Default off: vayu_surface_pool=0 places nothing and asks for nothing.
 *  6. The invariant checker itself catches every defect it exists for.
 *  7. vayu_cf33_decide(): a group at 85 % busy with cpufreq_busy_floor=1500 is put back on the row at or above
 *     1500 MHz; at 49 % it is not; the display wake asks for the top row; and -- the rule that outranks the other
 *     three -- a floor faster than the temperature's row is *refused*, on every combination of inputs.
 *  8. Default off, to the letter: with all three arguments at 0, decide() asks for nothing and vayu_cf33_resolve()
 *     returns the row it was given, for every row, every safety row and both screen-off states.
 *
 * The maps and the row tables below are the phone's numbers, written out so the test does not need a device tree.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "vayu_cpufreq_f33_logic.h"
#include "vayu_surfpool_f33_math.h"

/* ---- the smallest harness that can say "100 % PASS" and mean it ---- */

static unsigned checks_run;
static unsigned checks_failed;
static const char *current_test = "";

static void
check(bool ok, const char *what, int line)
{
	checks_run++;
	if (!ok) {
		checks_failed++;
		printf("FAIL %s (line %d): %s\n", current_test, line, what);
	}
}

#define CHECK(cond)             check((cond), #cond, __LINE__)
#define CHECK_EQ(got, want)     check((got) == (want), #got " == " #want, __LINE__)

static void
begin(const char *name)
{
	current_test = name;
}

static void
pass(const char *what)
{
	printf("  ok  %-58s %s\n", current_test, what);
}

/* ---- the SM8150 memory maps (free RAM only: the vendor's carveouts are already subtracted) ---- */

/* 10.45 MB, the slot of the f32d log: 638 pages of 16K */
#define SLOT        VAYU_F33_SLOT_BYTES
#define GIB4        VAYU_F33_GIB4
#define PAGE        VAYU_F33_PAGE
#define MIB         (UINT64_C(1) << 20)

/*
 * The map the f32d boot showed.  Two things are worth reading twice:
 *   - below 4 GiB the only run with 638 consecutive free pages is the top band [0xfe848000, 0x100000000), 24.8 MB:
 *     two slots and 3.9 MB over.  That is why slot 0 is 0xfe848000 and slot 1 0xff240000 (the linear scan takes the
 *     lowest fit first, then the next one up) and why the third call is told there is no space.
 *   - 2.4 GiB of free RAM sit below that band.  f32 never asked for them: one ceiling, one window, one answer.
 */
static struct vayu_f33_map
map_sm8150_f32d(void)
{
	struct vayu_f33_map m;

	memset(&m, 0, sizeof m);
	(void)vayu_f33_map_add(&m, 0x80000000ULL, 0xD0000000ULL);       /*  1.25 GiB: system, apps */
	(void)vayu_f33_map_add(&m, 0xE0000000ULL, 0xF8000000ULL);       /*   384 MiB: page cache */
	(void)vayu_f33_map_add(&m, 0xFE848000ULL, 0x100000000ULL);      /*  24.8 MB: the top band */
	(void)vayu_f33_map_add(&m, 0x100000000ULL, 0x200000000ULL);     /*     4 GiB: above 4 GiB */
	return m;
}

/* 8 GB, the loader's own split: four runs below 4 GiB, two above */
static struct vayu_f33_map
map_sm8150_8g(void)
{
	struct vayu_f33_map m;

	memset(&m, 0, sizeof m);
	(void)vayu_f33_map_add(&m, 0x80000000ULL, 0x9E400000ULL);       /*   488 MiB: kernel, page tables */
	(void)vayu_f33_map_add(&m, 0xA0000000ULL, 0xC0000000ULL);       /*   512 MiB */
	(void)vayu_f33_map_add(&m, 0xC8000000ULL, 0xFEC00000ULL);       /*   822 MiB */
	(void)vayu_f33_map_add(&m, 0x100000000ULL, 0x1C0000000ULL);     /*     3 GiB */
	(void)vayu_f33_map_add(&m, 0x1C0000000ULL, 0x200000000ULL);     /*     1 GiB */
	return m;
}

/* 6 GB (the 6/128 SKU): 2 GiB below 4 GiB, 2 GiB above */
static struct vayu_f33_map
map_sm8150_6g(void)
{
	struct vayu_f33_map m;

	memset(&m, 0, sizeof m);
	(void)vayu_f33_map_add(&m, 0x80000000ULL, 0x90000000ULL);       /*   256 MiB */
	(void)vayu_f33_map_add(&m, 0x98000000ULL, 0x100000000ULL);      /*  1.6 GiB */
	(void)vayu_f33_map_add(&m, 0x100000000ULL, 0x180000000ULL);     /*     2 GiB */
	return m;
}

/* the top band cut into 4 MiB pieces by the firmware's own reservations: 3 slots must come from lower down */
static struct vayu_f33_map
map_fragmented_top(void)
{
	struct vayu_f33_map m;
	uint64_t at;

	memset(&m, 0, sizeof m);
	(void)vayu_f33_map_add(&m, 0x80000000ULL, 0x100000000ULL);      /* (2 GiB, and then the holes below) */
	for (at = 0xFE000000ULL; at < 0x100000000ULL; at += 8 * MIB) {
		(void)vayu_f33_map_add(&m, at, at + 4 * MIB);           /* 4 MiB free, 4 MiB reserved, ... */
	}
	return m;
}

/* exactly two slots below 4 GiB, all the room in the world above it */
static struct vayu_f33_map
map_two_slots_only(void)
{
	struct vayu_f33_map m;

	memset(&m, 0, sizeof m);
	(void)vayu_f33_map_add(&m, 0xF0000000ULL, 0xF0000000ULL + 2 * SLOT);
	(void)vayu_f33_map_add(&m, 0x100000000ULL, 0x300000000ULL);
	return m;
}

/* nothing at all below 4 GiB: 32-bit DMA has to be told so, not crashed on */
static struct vayu_f33_map
map_nothing_below4g(void)
{
	struct vayu_f33_map m;

	memset(&m, 0, sizeof m);
	(void)vayu_f33_map_add(&m, 0x100000000ULL, 0x200000000ULL);
	return m;
}

/* ---- the OSM row tables (the phone's frequencies, exactly the steps build_ladder() would keep) ---- */

static const uint32_t small_khz[] = {
	1785000, 1612000, 1478000, 1324000, 1200000, 1056000, 902000, 710000, 576000, 300000
};
static const uint32_t big_khz[] = {
	2419000, 2208000, 2016000, 1804000, 1651000, 1478000, 1324000, 1200000, 1056000, 902000, 710000, 576000, 300000
};
static const uint32_t prime_khz[] = {
	2956000, 2803000, 2660000, 2419000, 2208000, 2016000, 1804000, 1650000, 1478000, 1324000, 1200000, 1056000,
	902000, 825000, 576000, 300000
};

static void
ladder_from(struct vayu_cf33_ladder *l, const uint32_t *khz, uint32_t n)
{
	l->steps = n;
	for (uint32_t i = 0; i < n; i++) {
		/* Real SM8150 OSM row order: row 0 = slowest (300 MHz), row (n - 1) = fastest (top MHz). */
		l->step[i].row = (n - 1u) - i;
		l->step[i].khz = khz[i];
	}
}

/* ---- 1/2. the f32d log, reproduced and then fixed ---- */

static void
test_f32d_reproduced_and_fixed(void)
{
	struct vayu_f33_map m = map_sm8150_f32d();
	struct vayu_f33_plan legacy, pool;
	uint32_t n;

	begin("f32d: the two slots of the log, then the third");

	n = vayu_f33_plan_legacy(&m, 3, SLOT, PAGE, 0, &legacy);
	CHECK_EQ(n, 2u);
	CHECK_EQ(legacy.pa[0], UINT64_C(0xFE848000));           /* "reserve slot 0 pa 0xfe848000" */
	CHECK_EQ(legacy.pa[1], UINT64_C(0xFF240000));           /* "reserve slot 1 pa 0xff240000" */
	CHECK_EQ(legacy.last_error, VAYU_F33_NO_SPACE);         /* "reserve slot 2 failed (3)" */
	CHECK_EQ(legacy.pa[0] + SLOT, legacy.pa[1]);            /* the two of them, one after the other */
	CHECK(GIB4 - legacy.pa[0] == 0x17B8000ULL);             /* the band they were both taken from: 24.8 MB */
	CHECK(GIB4 - (legacy.pa[1] + SLOT) < SLOT);             /* 3.78 MB left, and a slot needs 10.45 MB */
	CHECK_EQ(GIB4 - (legacy.pa[1] + SLOT), 0x3C8000ULL);
	CHECK_EQ(vayu_f33_validate(&legacy, SLOT, PAGE, 0, &m), 0u);
	pass("0xfe848000 + 0xff240000, then KERN_NO_SPACE (3): the bug is reproduced");

	n = vayu_f33_plan_pool(&m, 3, SLOT, PAGE, 0, VAYU_F33_DEFAULT_GUARD, &pool);
	CHECK_EQ(n, 3u);
	CHECK_EQ(pool.last_error, VAYU_F33_OK);
	CHECK_EQ(pool.slots, 3u);
	CHECK(pool.single_block);
	CHECK_EQ(vayu_f33_validate(&pool, SLOT, PAGE, 0, &m), 0u);
	for (uint32_t i = 0; i < pool.slots; i++) {
		CHECK(pool.pa[i] + SLOT <= GIB4 - VAYU_F33_DEFAULT_GUARD);      /* below the guard band */
		CHECK(pool.pa[i] + SLOT <= GIB4);                               /* below 4 GiB */
		CHECK((pool.pa[i] & (PAGE - 1)) == 0);                          /* 16K aligned */
		if (i != 0) {
			CHECK_EQ(pool.pa[i], pool.pa[i - 1] + SLOT);            /* one reservation, split */
		}
	}
	CHECK(pool.slots > legacy.slots);                       /* what the f32d boot needed: one more slot */
	pass("3 of 3 below 4 GiB, one reservation, outside the guard band");
}

/* ---- 3/4. every realistic map ---- */

static void
test_maps(void)
{
	static struct {
		const char *name;
		struct vayu_f33_map (*build)(void);
		uint32_t want;
	} maps[] = {
		{ "sm8150 8 GB", map_sm8150_8g, 3 },
		{ "sm8150 6 GB", map_sm8150_6g, 3 },
		{ "fragmented top band", map_fragmented_top, 3 },
		{ "f32d top band", map_sm8150_f32d, 3 },
	};

	for (unsigned k = 0; k < sizeof(maps) / sizeof(maps[0]); k++) {
		struct vayu_f33_map m = maps[k].build();
		struct vayu_f33_plan p, again;
		char what[96];

		begin(maps[k].name);
		snprintf(what, sizeof what, "%s: %u slots placed", maps[k].name, maps[k].want);
		CHECK_EQ(vayu_f33_plan_pool(&m, maps[k].want, SLOT, PAGE, 0, VAYU_F33_DEFAULT_GUARD, &p), maps[k].want);
		CHECK_EQ(vayu_f33_validate(&p, SLOT, PAGE, 0, &m), 0u);
		for (uint32_t i = 0; i < p.slots; i++) {
			CHECK(p.pa[i] < GIB4);                                  /* every slot below 4 GiB */
			CHECK(p.pa[i] + SLOT <= GIB4 - VAYU_F33_DEFAULT_GUARD || m.count == 0);
			CHECK((p.pa[i] & (PAGE - 1)) == 0);
			CHECK(vayu_f33_map_has(&m, p.pa[i], SLOT));              /* inside RAM the loader named */
			for (uint32_t j = 0; j < i; j++) {
				CHECK(p.pa[i] >= p.pa[j] + SLOT || p.pa[j] >= p.pa[i] + SLOT);   /* no overlap */
			}
		}
		/* the same map, twice: the same plan (nothing here depends on time or on a hash) */
		CHECK_EQ(vayu_f33_plan_pool(&m, maps[k].want, SLOT, PAGE, 0, VAYU_F33_DEFAULT_GUARD, &again), maps[k].want);
		CHECK(memcmp(&p, &again, sizeof p) == 0);
		/* four slots, where they fit, on the same map */
		CHECK_EQ(vayu_f33_plan_pool(&m, 4, SLOT, PAGE, 0, VAYU_F33_DEFAULT_GUARD, &again), 4u);
		CHECK_EQ(vayu_f33_validate(&again, SLOT, PAGE, 0, &m), 0u);
		pass(what);
	}
}

/* ---- 5. default off ---- */

static void
test_default_off(void)
{
	struct vayu_f33_map m = map_sm8150_f32d();
	struct vayu_f33_plan p;

	begin("vayu_surface_pool=0 (the default)");

	memset(&p, 0xA5, sizeof p);                             /* (a caller that does not clear it must still be safe) */
	CHECK_EQ(vayu_f33_plan_pool(&m, 0, SLOT, PAGE, 0, 0, &p), 0u);
	CHECK_EQ(p.slots, 0u);
	CHECK_EQ(p.tried, 0u);                                  /* not one allocation was asked for */
	CHECK_EQ(p.last_error, VAYU_F33_OK);
	CHECK_EQ(p.pa[0], 0u);
	CHECK(!p.single_block);
	CHECK_EQ(vayu_f33_plan_legacy(&m, 0, SLOT, PAGE, 0, &p), 0u);
	CHECK_EQ(p.slots, 0u);
	pass("0 slots, 0 attempts, no error");
}

/* ---- 6. graceful fallback ---- */

static void
test_graceful(void)
{
	struct vayu_f33_map tight = map_two_slots_only();
	struct vayu_f33_map none = map_nothing_below4g();
	struct vayu_f33_plan p;

	begin("fewer slots than asked for");

	/* two slots of room, three asked: two placed, KERN_NO_SPACE, and the pool keeps what it has */
	CHECK_EQ(vayu_f33_plan_pool(&tight, 3, SLOT, PAGE, 0, 0, &p), 2u);
	CHECK_EQ(p.slots, 2u);
	CHECK_EQ(p.last_error, VAYU_F33_NO_SPACE);
	CHECK_EQ(vayu_f33_validate(&p, SLOT, PAGE, 0, &tight), 0u);
	for (uint32_t i = 0; i < p.slots; i++) {
		CHECK(p.pa[i] < GIB4);                          /* the 8 GiB above 4 GiB is never used */
	}
	pass("2 of 3, KERN_NO_SPACE, both below 4 GiB");

	/* nothing below 4 GiB: zero slots and a code, not a crash */
	CHECK_EQ(vayu_f33_plan_pool(&none, 3, SLOT, PAGE, 0, 0, &p), 0u);
	CHECK_EQ(p.slots, 0u);
	CHECK_EQ(p.last_error, VAYU_F33_NO_SPACE);
	CHECK_EQ(vayu_f33_validate(&p, SLOT, PAGE, 0, &none), 0u);
	pass("0 of 3 with nothing below 4 GiB, KERN_NO_SPACE");

	/* the cap: more than VAYU_F33_POOL_CAP asked for is capped, and said so */
	{
		struct vayu_f33_map big = map_sm8150_8g();

		CHECK_EQ(vayu_f33_plan_pool(&big, 9, SLOT, PAGE, 0, 0, &p), VAYU_F33_POOL_CAP);
		CHECK(p.capped);
		CHECK(p.slots <= VAYU_F33_POOL_CAP);
	}
	pass("9 asked for: capped at 4");

	/* bad arguments are refused, not misused */
	CHECK_EQ(vayu_f33_plan_pool(&tight, 3, 0, PAGE, 0, 0, &p), 0u);
	CHECK_EQ(p.last_error, VAYU_F33_INVALID);
	CHECK_EQ(vayu_f33_plan_pool(&tight, 3, SLOT, 3 * PAGE, 0, 0, &p), 0u);
	CHECK_EQ(p.last_error, VAYU_F33_INVALID);
	pass("a zero size and a 48K alignment are refused");
}

/* ---- 7. the ladder ---- */

static void
test_ladder(void)
{
	uint64_t rungs[VAYU_F33_LADDER];
	uint32_t n;

	begin("the ceiling ladder");

	n = vayu_f33_ladder(GIB4, 0x80000000ULL, SLOT, rungs);
	CHECK_EQ(n, VAYU_F33_LADDER);
	CHECK_EQ(rungs[0], GIB4);                               /* rung 0 is the ceiling itself, as f32 asked */
	CHECK_EQ(vayu_f33_ladder(GIB4 - VAYU_F33_DEFAULT_GUARD, 0x80000000ULL, SLOT, rungs),
	    VAYU_F33_LADDER);
	CHECK_EQ(rungs[0], GIB4 - VAYU_F33_DEFAULT_GUARD);
	for (uint32_t i = 0; i < n; i++) {
		CHECK((rungs[i] & (PAGE - 1)) == 0);            /* every rung page aligned */
		CHECK(rungs[i] < GIB4);                         /* never above the ceiling */
		CHECK(rungs[i] >= 0x80000000ULL + SLOT);        /* every rung can hold one slot */
		if (i != 0) {
			CHECK(rungs[i] < rungs[i - 1]);         /* strictly descending: one attempt per rung */
		}
	}
	pass("4 rungs, descending, page aligned, the first one the ceiling");

	CHECK_EQ(vayu_f33_ladder(0x80000000ULL, 0x80000000ULL, SLOT, rungs), 0u);       /* ceiling == floor */
	CHECK_EQ(vayu_f33_ladder(GIB4, GIB4, SLOT, rungs), 0u);
	CHECK_EQ(vayu_f33_ladder(GIB4, 0x80000000ULL, 0, rungs), 0u);                   /* no size */
	/* a ceiling with room for one slot only: one rung, and it is the ceiling */
	CHECK_EQ(vayu_f33_ladder(0x80000000ULL + SLOT, 0x80000000ULL, SLOT, rungs), 1u);
	CHECK_EQ(rungs[0], 0x80000000ULL + SLOT);
	pass("degenerate ceilings give no rung, or just the one");
}

/* ---- 8. the invariant checker ---- */

static void
test_validate(void)
{
	struct vayu_f33_map m = map_sm8150_8g();
	struct vayu_f33_plan p;

	begin("vayu_f33_validate()");

	vayu_f33_plan_clear(&p, SLOT);
	p.slots = 2;
	p.pa[0] = 0xA0000000ULL;
	p.pa[1] = 0xA0000000ULL + SLOT;
	CHECK_EQ(vayu_f33_validate(&p, SLOT, PAGE, 0, &m), 0u);

	p.pa[1] = 0xA0001000ULL;                                /* not 16K aligned */
	CHECK(vayu_f33_validate(&p, SLOT, PAGE, 0, &m) & VAYU_F33_BAD_ADDRESS);

	p.pa[1] = 0xA0000000ULL;                                /* the same run twice */
	CHECK(vayu_f33_validate(&p, SLOT, PAGE, 0, &m) & VAYU_F33_BAD_OVERLAP);

	p.pa[1] = GIB4 - 4096;                                  /* straddles 4 GiB */
	CHECK(vayu_f33_validate(&p, SLOT, PAGE, 0, &m) & VAYU_F33_BAD_ABOVE);

	p.pa[1] = 0x50000000ULL;                                /* below every region the loader named */
	CHECK(vayu_f33_validate(&p, SLOT, PAGE, 0, &m) & VAYU_F33_BAD_OUTSIDE);

	p.pa[1] = 0xA0000000ULL + SLOT;
	p.bytes = SLOT - PAGE;                                  /* a plan that forgot its own size */
	CHECK(vayu_f33_validate(&p, SLOT, PAGE, 0, &m) & VAYU_F33_BAD_BYTES);

	p.bytes = vayu_f33_round_up(SLOT, PAGE);
	CHECK_EQ(vayu_f33_validate(&p, SLOT, PAGE, 0, NULL), 0u);                       /* no map: nothing to compare to */
	CHECK(vayu_f33_validate(&p, SLOT, 3 * PAGE, 0, &m) & VAYU_F33_BAD_ALIGN);
	CHECK(vayu_f33_validate(NULL, SLOT, PAGE, 0, &m) & VAYU_F33_BAD_BYTES);
	pass("every defect it exists for is one it finds");
}

/* ---- 9. the small arithmetic ---- */

static void
test_arithmetic(void)
{
	struct vayu_f33_map m = map_sm8150_f32d();
	uint64_t at = 0;

	begin("rounding, fits and the map");

	CHECK_EQ(vayu_f33_round_up(0, PAGE), 0u);
	CHECK_EQ(vayu_f33_round_up(1, PAGE), PAGE);
	CHECK_EQ(vayu_f33_round_up(PAGE, PAGE), PAGE);
	CHECK_EQ(vayu_f33_round_up(PAGE + 1, PAGE), 2 * PAGE);
	CHECK_EQ(vayu_f33_round_down(PAGE + 1, PAGE), PAGE);
	CHECK_EQ(vayu_f33_round_down(0, PAGE), 0u);
	CHECK_EQ(vayu_f33_round_up(UINT64_MAX, PAGE), 0u);      /* overflow is refused, not wrapped */
	CHECK_EQ(vayu_f33_round_up(5, 0), 5u);

	CHECK(vayu_f33_align_ok(PAGE));
	CHECK(vayu_f33_align_ok(4 * PAGE));
	CHECK(!vayu_f33_align_ok(PAGE / 2));
	CHECK(!vayu_f33_align_ok(3 * PAGE));
	CHECK(!vayu_f33_align_ok(0));

	CHECK_EQ(vayu_f33_map_low(&m), 0x80000000ULL);
	CHECK_EQ(vayu_f33_room_below(&m, GIB4), (0xD0000000ULL - 0x80000000ULL) + (0xF8000000ULL - 0xE0000000ULL) +
	    (GIB4 - 0xFE848000ULL));

	/* one slot, the whole map: the highest fit ends at 4 GiB (the top of the guard band), the lowest is the first
	 * run the loader named.  The pool's planner asks for the highest fit below its ceiling on purpose -- a scan that
	 * fills from the bottom (the legacy one) takes that end last. */
	CHECK(vayu_f33_fit_top(&m, SLOT, PAGE, GIB4, 0, &at));
	CHECK_EQ(at, UINT64_C(0xFF608000));                     /* 0x100000000 - 0x9f8000 */
	CHECK_EQ(at + SLOT, GIB4);
	CHECK(vayu_f33_fit_low(&m, SLOT, PAGE, GIB4, 0, &at));
	CHECK_EQ(at, UINT64_C(0x80000000));
	/* with f32's 64 MiB window the lowest fit is the bottom of the top band: the address of the f32d log */
	CHECK(vayu_f33_fit_low(&m, SLOT, PAGE, GIB4, VAYU_F33_LEGACY_WINDOW, &at));
	CHECK_EQ(at, UINT64_C(0xFE848000));
	CHECK(vayu_f33_fit_top(&m, SLOT, PAGE, GIB4, VAYU_F33_LEGACY_WINDOW, &at));
	CHECK_EQ(at, UINT64_C(0xFF608000));                      /* the same window, from the top: flush against 4 GiB */
	CHECK_EQ(at + SLOT, GIB4);
	/* the window is what f32 gave the allocator: 24.8 MB of it, and no second question */
	CHECK(vayu_f33_fit_low(&m, SLOT, PAGE, GIB4, VAYU_F33_LEGACY_WINDOW, &at));
	CHECK_EQ(at, UINT64_C(0xFE848000));
	CHECK(!vayu_f33_fit_top(&m, 3 * SLOT, PAGE, GIB4, VAYU_F33_LEGACY_WINDOW, &at));    /* 31.35 MB does not fit */
	CHECK(vayu_f33_fit_top(&m, 3 * SLOT, PAGE, GIB4, 0, &at));                          /* ... but it is there */
	CHECK_EQ(at, UINT64_C(0xF6218000));                     /* in the 384 MiB run, not against 4 GiB */
	CHECK_EQ(at + 3 * SLOT, UINT64_C(0xF8000000));
	pass("the top band gives two slots; the map below gives three");
}

/* ---- 10. the slot size the log shows ---- */

static void
test_constants(void)
{
	begin("the numbers of the f32d log");

	CHECK_EQ(SLOT, 10452992u);                              /* "bytes 10452992" */
	CHECK_EQ(SLOT / PAGE, 638u);                            /* 638 pages of 16K */
	CHECK_EQ(SLOT & (PAGE - 1), 0u);                        /* a whole number of pages */
	CHECK_EQ(GIB4, 0x100000000ULL);
	CHECK_EQ(PAGE, 16384u);
	CHECK_EQ(VAYU_F33_POOL_CAP, 4u);
	pass("10.45 MB = 0x9f8000 = 638 x 16K");
}

/* ---- 11. cpufreq: a shader compile must not be answered with 300 MHz ---- */

static void
test_cpufreq_busy_floor(void)
{
	struct vayu_cf33_ladder prime;
	struct vayu_cf33_policy policy;
	struct vayu_cf33_input in;
	struct vayu_cf33_output out;
	uint32_t row, khz = 0;

	begin("cpufreq_busy_floor=1500 under a Metal compile");

	ladder_from(&prime, prime_khz, (uint32_t)(sizeof prime_khz / sizeof prime_khz[0]));
	vayu_cf33_policy_clear(&policy);
	policy.on = true;
	policy.busy_floor_mhz = 1500;
	policy.busy_pct = 50;

	/* 85 % busy, the governor had left the group on its slowest row (OSM row 0): the floor is the slowest step at
	 * or above 1500 MHz, which in this table is 1650 MHz (step 7, OSM row 8); 1478 MHz, step 8, is below the ask */
	in.busy_pct = 85;
	in.safety_row = prime.step[0].row;                      /* cool: the top OSM row (15) is allowed */
	in.compile_khz = 0;
	in.wake = false;
	in.screen_hold = false;
	vayu_cf33_decide(&policy, &in, &prime, &out);
	CHECK(out.on);
	CHECK_EQ(out.why, VAYU_CF33_WHY_BUSY);
	CHECK_EQ(out.khz, 1650000u);                            /* the slowest step at or above the ask */
	CHECK_EQ(out.step, 7u);                                 /* prime_khz[8] is 1478000: step 7 is 1650000 */
	CHECK(!out.safety_capped);
	row = vayu_cf33_resolve(0, 300000, prime.step[0].row, &out, &khz);
	CHECK_EQ(row, out.row);
	CHECK_EQ(khz, 1650000u);

	/* 49 % busy: quiet enough, and the floor asks for nothing (f32's answer) */
	in.busy_pct = 49;
	vayu_cf33_decide(&policy, &in, &prime, &out);
	CHECK(!out.on);
	CHECK_EQ(out.why, VAYU_CF33_WHY_NONE);
	CHECK_EQ(vayu_cf33_resolve(0, 300000, prime.step[0].row, &out, &khz), 0u);
	CHECK_EQ(khz, 300000u);

	/* exactly 50 % counts as busy */
	in.busy_pct = 50;
	vayu_cf33_decide(&policy, &in, &prime, &out);
	CHECK(out.on);
	pass("on at 50 % and above, off at 49 %, never below the ask");

	/* a floor above the top row asks for the top row; one below the slowest asks for the slowest */
	policy.busy_floor_mhz = 4000;
	vayu_cf33_decide(&policy, &in, &prime, &out);
	CHECK_EQ(out.step, 0u);
	CHECK_EQ(out.khz, 2956000u);
	policy.busy_floor_mhz = 100;                            /* clamped up to 300 */
	CHECK_EQ(vayu_cf33_clamp_floor_mhz(100), 300u);
	vayu_cf33_decide(&policy, &in, &prime, &out);
	CHECK_EQ(out.step, prime.steps - 1);
	CHECK_EQ(out.khz, 300000u);
	pass("the ask is clamped to the group's own table");

	/* cpufreq_compile_boost: the group's ~3/4 row, cheaper than a floor in MHz */
	vayu_cf33_policy_clear(&policy);
	policy.on = true;
	policy.compile_boost = true;
	in.compile_khz = 1800000;                               /* (the ~3/4 row of the prime table here) */
	vayu_cf33_decide(&policy, &in, &prime, &out);
	CHECK(out.on);
	CHECK_EQ(out.why, VAYU_CF33_WHY_COMPILE);
	CHECK_EQ(out.khz, 1804000u);
	in.compile_khz = 0;                                     /* no row to ask for: nothing */
	vayu_cf33_decide(&policy, &in, &prime, &out);
	CHECK(!out.on);
	pass("compile boost asks for the ~3/4 row, and only when there is one");

	/* no ladder at all (a table with no usable row): nothing is asked, nothing crashes */
	{
		struct vayu_cf33_ladder empty;

		memset(&empty, 0, sizeof empty);
		vayu_cf33_decide(&policy, &in, &empty, &out);
		CHECK(!out.on);
		CHECK_EQ(vayu_cf33_step_for_khz(&empty, 1500000), 0u);
		CHECK_EQ(vayu_cf33_top_khz(&empty), 0u);
	}
	pass("an empty ladder asks for nothing");
}

/* ---- 12. cpufreq: the display wake ---- */

static void
test_cpufreq_wake(void)
{
	struct vayu_cf33_ladder small, big, prime;
	struct vayu_cf33_policy policy;
	struct vayu_cf33_input in;
	struct vayu_cf33_output out;
	uint64_t until = 0;

	begin("cpufreq_wake_boost=1: the display comes back");

	ladder_from(&small, small_khz, (uint32_t)(sizeof small_khz / sizeof small_khz[0]));
	ladder_from(&big, big_khz, (uint32_t)(sizeof big_khz / sizeof big_khz[0]));
	ladder_from(&prime, prime_khz, (uint32_t)(sizeof prime_khz / sizeof prime_khz[0]));
	vayu_cf33_policy_clear(&policy);
	policy.on = true;
	policy.busy_floor_mhz = 1500;

	/* the boost is per group: the big and the prime one, and the small one only when asked */
	CHECK(vayu_cf33_wake_domain(1, false));
	CHECK(vayu_cf33_wake_domain(2, false));
	CHECK(!vayu_cf33_wake_domain(0, false));
	CHECK(vayu_cf33_wake_domain(0, true));

	/* 5 % busy -- the governor would keep 300 MHz -- and the display just came back */
	in.busy_pct = 5;
	in.safety_row = prime.step[0].row;                      /* cool: top OSM row 15 allowed */
	in.compile_khz = 0;
	in.wake = true;
	in.screen_hold = false;
	vayu_cf33_decide(&policy, &in, &prime, &out);
	CHECK(out.on);
	CHECK_EQ(out.why, VAYU_CF33_WHY_WAKE);
	CHECK_EQ(out.step, 0u);
	CHECK_EQ(out.khz, 2956000u);
	CHECK_EQ(vayu_cf33_resolve(3, 1056000, prime.step[0].row, &out, NULL), prime.step[0].row);
	in.safety_row = big.step[0].row;
	vayu_cf33_decide(&policy, &in, &big, &out);
	CHECK_EQ(out.khz, 2419000u);
	/* cpufreq_wake_boost_all=0: the kernel does not ask the small group, and its ladder is unchanged */
	in.safety_row = small.step[0].row;
	in.wake = false;
	vayu_cf33_decide(&policy, &in, &small, &out);
	CHECK(!out.on);
	CHECK_EQ(vayu_cf33_top_khz(&small), 1785000u);
	in.wake = true;                                                         /* cpufreq_wake_boost_all=1 */
	vayu_cf33_decide(&policy, &in, &small, &out);
	CHECK_EQ(out.khz, 1785000u);
	pass("the top row of the big and the prime group, at 5 % busy");

	/* armed on the off -> on edge only, and for cpufreq_wake_boost_ms */
	CHECK(!vayu_cf33_wake_arm(1000000, false, false, 3000, &until));        /* on -> on */
	CHECK(!vayu_cf33_wake_arm(1000000, true, true, 3000, &until));          /* off -> off */
	CHECK(!vayu_cf33_wake_arm(1000000, true, false, 0, &until));            /* cpufreq_wake_boost=0 */
	CHECK(vayu_cf33_wake_arm(1000000, true, false, 3000, &until));
	CHECK_EQ(until, 1000000u + 3000000000u);
	CHECK(vayu_cf33_wake_live(until - 1, until));
	CHECK(!vayu_cf33_wake_live(until, until));                              /* the window is half open */
	CHECK(!vayu_cf33_wake_live(0, 0));                                      /* never armed */
	CHECK_EQ(vayu_cf33_clamp_wake_ms(99999), VAYU_CF33_WAKE_MS_MAX);
	pass("armed on the edge only, for 3000 ms");

	/* the wake boost is not a way around the throttle: the safety row decides, in decide() and in resolve() */
	in.safety_row = 0;                                                      /* slowest OSM row (0): hot */
	vayu_cf33_decide(&policy, &in, &prime, &out);
	CHECK(out.safety_capped);
	CHECK_EQ(out.khz, 2956000u);                                            /* what it asked for... */
	CHECK_EQ(vayu_cf33_resolve(0, 300000, 0, &out, NULL), 0u);              /* ... and what is written */
	pass("a wake boost on a hot phone writes the slowest row");
}

/* ---- 13. cpufreq: vayu_thermal_hot always wins ---- */

static void
test_cpufreq_thermal(void)
{
	static const uint32_t busy_set[] = { 0, 10, 49, 50, 85, 100 };
	static const uint32_t safety_rows[] = { 0, 4, 9, 15 };
	struct vayu_cf33_ladder prime;
	struct vayu_cf33_policy policy;
	unsigned cases = 0;

	begin("vayu_thermal_hot is not negotiable");

	ladder_from(&prime, prime_khz, (uint32_t)(sizeof prime_khz / sizeof prime_khz[0]));
	vayu_cf33_policy_clear(&policy);
	policy.on = true;
	policy.busy_floor_mhz = 1800;
	policy.compile_boost = true;
	policy.busy_pct = 50;

	for (unsigned b = 0; b < sizeof(busy_set) / sizeof(busy_set[0]); b++) {
		for (unsigned s = 0; s < sizeof(safety_rows) / sizeof(safety_rows[0]); s++) {
			for (unsigned w = 0; w < 2; w++) {
				struct vayu_cf33_input in;
				struct vayu_cf33_output out;
				uint32_t row, khz = 0;
				uint32_t safety = prime.step[safety_rows[s]].row;

				in.busy_pct = busy_set[b];
				in.safety_row = safety;
				in.compile_khz = 1804000;
				in.wake = w != 0;
				in.screen_hold = s % 2 != 0;
				vayu_cf33_decide(&policy, &in, &prime, &out);
				row = vayu_cf33_resolve(0, 300000, safety, &out, &khz);
				/* the invariant: never an OSM row faster (higher) than the throttle's, whatever was asked */
				CHECK(row <= safety);
				if (out.safety_capped) {
					CHECK_EQ(row, 0u);                      /* the caller's slowest row, untouched */
					CHECK_EQ(khz, 300000u);
				}
				if (out.on && !out.safety_capped) {
					CHECK_EQ(khz, out.khz);
				}
				cases++;
			}
		}
	}
	CHECK_EQ(cases, 6u * 4u * 2u);
	pass("48 combinations of load, cap and wake: the cap holds in every one");

	/* and the answer with a hot junction is exactly the answer a phone with no floor gives */
	{
		struct vayu_cf33_input in;
		struct vayu_cf33_output out, off;

		in.busy_pct = 100;
		in.safety_row = 0;                                      /* slowest OSM row (0): hot */
		in.compile_khz = 1804000;
		in.wake = true;
		in.screen_hold = false;
		vayu_cf33_decide(&policy, &in, &prime, &out);
		off = out;
		vayu_cf33_policy_clear(&policy);
		vayu_cf33_decide(&policy, &in, &prime, &off);
		CHECK(!off.on);
		CHECK_EQ(vayu_cf33_resolve(0, 300000, 0, &out, NULL), vayu_cf33_resolve(0, 300000, 0, &off, NULL));
	}
	pass("at the throttle's row the floor changes nothing at all");
}

/* ---- 14. cpufreq: default off, to the letter ---- */

static void
test_cpufreq_default_off(void)
{
	static const uint32_t chosen_khz[3] = { 2956000, 1804000, 300000 };
	static const uint32_t safety_rows[3] = { 0, 4, 15 };
	struct vayu_cf33_ladder prime;
	struct vayu_cf33_policy policy;
	unsigned cases = 0;

	begin("all three arguments at 0: the f32 row, unchanged");

	ladder_from(&prime, prime_khz, (uint32_t)(sizeof prime_khz / sizeof prime_khz[0]));
	vayu_cf33_policy_clear(&policy);                        /* exactly what the boot args leave behind */

	for (uint32_t chosen = 0; chosen < 3; chosen++) {
		for (uint32_t s = 0; s < 3; s++) {
			for (unsigned screen = 0; screen < 2; screen++) {
				for (unsigned busy = 0; busy < 3; busy++) {
					struct vayu_cf33_input in;
					struct vayu_cf33_output out;
					uint32_t row, khz = 0;

					in.busy_pct = busy == 0 ? 0 : busy == 1 ? 49 : 100;
					in.safety_row = prime.step[safety_rows[s]].row;
					in.compile_khz = 1804000;
					in.wake = false;                /* (cpufreq_wake_boost=0: the kernel never sets it) */
					in.screen_hold = screen != 0;
					vayu_cf33_decide(&policy, &in, &prime, &out);
					CHECK(!out.on);                 /* nothing is asked... */
					CHECK(!out.safety_capped);
					CHECK_EQ(out.why, VAYU_CF33_WHY_NONE);
					row = vayu_cf33_resolve(chosen, chosen_khz[chosen], in.safety_row, &out, &khz);
					CHECK_EQ(row, chosen);          /* ... and the caller's row comes back */
					CHECK_EQ(khz, chosen_khz[chosen]);
					cases++;
				}
			}
		}
	}
	CHECK_EQ(cases, 3u * 3u * 2u * 3u);
	pass("54 combinations: decide() off, resolve() untouched");

	/* and a zeroed output -- what a boot without the arguments has -- resolves to the caller's row too */
	{
		struct vayu_cf33_output zero;
		uint32_t khz = 1234;

		memset(&zero, 0, sizeof zero);
		CHECK_EQ(vayu_cf33_resolve(3, 2000000, 0, &zero, &khz), 3u);
		CHECK_EQ(khz, 2000000u);
		CHECK_EQ(vayu_cf33_resolve(3, 2000000, 2, NULL, NULL), 3u);
	}
	pass("a zeroed floor is no floor");
}

/* ---- 15. cpufreq: the screen-off hold is policy, and the floor may lift it ---- */

static void
test_cpufreq_screen_off(void)
{
	struct vayu_cf33_ladder prime;
	struct vayu_cf33_policy policy;
	struct vayu_cf33_input in;
	struct vayu_cf33_output out;

	begin("cpufreq_screen_off's hold versus cpufreq_busy_floor");

	ladder_from(&prime, prime_khz, (uint32_t)(sizeof prime_khz / sizeof prime_khz[0]));
	vayu_cf33_policy_clear(&policy);
	policy.on = true;
	policy.busy_floor_mhz = 1500;
	in.busy_pct = 85;
	in.safety_row = prime.step[0].row;                      /* cool: top OSM row 15 allowed */
	in.compile_khz = 0;
	in.wake = false;
	in.screen_hold = true;

	vayu_cf33_decide(&policy, &in, &prime, &out);
	CHECK(out.on);
	CHECK(out.screen_overridden);                           /* the 5 s blank no longer costs the slot */
	CHECK_EQ(vayu_cf33_resolve(0, 300000, prime.step[0].row, &out, NULL), out.row);
	pass("85 % busy lifts the group out of a screen-off hold");

	in.busy_pct = 5;
	vayu_cf33_decide(&policy, &in, &prime, &out);
	CHECK(!out.on);
	CHECK(!out.screen_overridden);
	CHECK_EQ(vayu_cf33_resolve(0, 300000, prime.step[0].row, &out, NULL), 0u);   /* a quiet screen-off keeps the slowest row */
	pass("5 % busy leaves the hold alone");

	/* the SDP hold is safety, not policy: it refuses the floor even at 100 % busy */
	in.busy_pct = 100;
	in.safety_row = 0;                                      /* slowest OSM row (0): SDP safety hold */
	vayu_cf33_decide(&policy, &in, &prime, &out);
	CHECK(out.on);
	CHECK(out.safety_capped);
	CHECK(!out.screen_overridden);
	CHECK_EQ(vayu_cf33_resolve(0, 300000, 0, &out, NULL), 0u);
	pass("the SDP hold's row wins over a 100 % busy group");
}

/* ---- 16. cpufreq: the argument clamps ---- */

static void
test_cpufreq_clamps(void)
{
	struct vayu_cf33_ladder prime;
	uint32_t khz = 0;

	begin("the argument clamps");

	CHECK_EQ(vayu_cf33_clamp_floor_mhz(0), 0u);             /* off stays off, it does not become 300 */
	CHECK_EQ(vayu_cf33_clamp_floor_mhz(1), VAYU_CF33_FLOOR_MIN_MHZ);
	CHECK_EQ(vayu_cf33_clamp_floor_mhz(1500), 1500u);
	CHECK_EQ(vayu_cf33_clamp_floor_mhz(9000), VAYU_CF33_FLOOR_MAX_MHZ);
	CHECK_EQ(vayu_cf33_clamp_busy_pct(0), VAYU_CF33_BUSY_PCT);
	CHECK_EQ(vayu_cf33_clamp_busy_pct(1), 1u);
	CHECK_EQ(vayu_cf33_clamp_busy_pct(250), 100u);
	CHECK_EQ(vayu_cf33_clamp_wake_ms(0), 0u);
	CHECK_EQ(vayu_cf33_clamp_wake_ms(3000), 3000u);
	CHECK_EQ(vayu_cf33_clamp_wake_ms(60000), VAYU_CF33_WAKE_MS_MAX);
	pass("floor 300..3000, busy 1..100, wake <= 10000, and 0 means off");

	/* step_for_khz agrees with ladder_step_for() in vayu_cpufreq.c: the slowest step at or above the ask */
	ladder_from(&prime, prime_khz, (uint32_t)(sizeof prime_khz / sizeof prime_khz[0]));
	CHECK_EQ(vayu_cf33_step_for_khz(&prime, 4000000), 0u);          /* above the top: the top */
	CHECK_EQ(vayu_cf33_step_for_khz(&prime, 2956000), 0u);          /* exactly the top */
	CHECK_EQ(vayu_cf33_step_for_khz(&prime, 2956001), 0u);
	CHECK_EQ(vayu_cf33_step_for_khz(&prime, 2660000), 2u);          /* exactly a step */
	CHECK_EQ(vayu_cf33_step_for_khz(&prime, 2659999), 2u);          /* just under it: the same step */
	CHECK_EQ(vayu_cf33_step_for_khz(&prime, 300000), prime.steps - 1);
	CHECK_EQ(vayu_cf33_step_for_khz(&prime, 1), prime.steps - 1);
	CHECK_EQ(vayu_cf33_step_for_khz(&prime, 0), 0u);                /* (0 is "no ladder" in a few callers) */
	CHECK_EQ(vayu_cf33_top_khz(&prime), 2956000u);
	CHECK_EQ(vayu_cf33_resolve(7, prime.step[7].khz, 0, NULL, &khz), 7u);
	CHECK_EQ(khz, prime.step[7].khz);
	pass("the floor lands on the same row the governor would");
}

/* ---- main ---- */

int
main(void)
{
	printf("B-f33 host test: vayu_surfpool_f33_math.h + vayu_cpufreq_f33_logic.h\n\n");

	test_constants();
	test_f32d_reproduced_and_fixed();
	test_maps();
	test_default_off();
	test_graceful();
	test_ladder();
	test_validate();
	test_arithmetic();

	printf("\n");
	test_cpufreq_busy_floor();
	test_cpufreq_wake();
	test_cpufreq_thermal();
	test_cpufreq_default_off();
	test_cpufreq_screen_off();
	test_cpufreq_clamps();

	printf("\n%s: %u check(s), %u failed\n", checks_failed == 0 ? "PASS" : "FAIL", checks_run, checks_failed);
	return checks_failed == 0 ? 0 : 1;
}
