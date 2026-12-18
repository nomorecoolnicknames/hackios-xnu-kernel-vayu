/*
 * Host test of the vayu_5finger_exit state machine (sys/vayu_5finger_exit.h): the rules of the five-finger way
 * back to the loader, as bsd/dev/vayu_nvt.c asks them on every look at the touch screen.
 *
 *   gcc -Wall -Wextra -Werror -O2 -std=c11 -o test_f31_5finger test_f31_5finger.c && ./test_f31_5finger
 *
 * Every case is a run's worth of looks: a finger count held over a span of milliseconds, one look per step. The
 * machine is fed the way nvt_poll() feeds it -- 240 looks a second -- except where the case is about an exact
 * millisecond, and then one look per millisecond.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "vayu_5finger_exit.h"

static unsigned checks, failures;

#define CHECK(cond) do { \
	checks++; \
	if (!(cond)) { \
		failures++; \
		printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
	} \
} while (0)

/*
 * A span of looks with the same finger count: from_ms .. to_ms inclusive, one look every step_ms. The answer is
 * how many times the gesture fired in it, so a case can say "and it did not fire again".
 */
static unsigned
feed(struct vayu_5finger_exit *g, uint32_t fingers, uint64_t from_ms, uint64_t to_ms, uint64_t step_ms)
{
	unsigned fires = 0;

	for (uint64_t now = from_ms; now <= to_ms; now += step_ms) {
		if (vayu_5finger_exit_update(g, fingers, now)) {
			fires++;
		}
	}
	return fires;
}

int
main(void)
{
	/*
	 * 1. The default: a boot without vayu_5finger_exit=1. Five fingers, ten of them, held for twenty seconds
	 *    from the first millisecond -- nothing, ever, and nothing armed.
	 */
	{
		struct vayu_5finger_exit g;

		vayu_5finger_exit_init(&g, false);
		CHECK(!g.enabled);
		CHECK(g.hold_ms == VAYU_5FINGER_EXIT_HOLD_MS);
		CHECK(g.exit_fingers == VAYU_5FINGER_EXIT_FINGERS);
		CHECK(g.grace_ms == VAYU_5FINGER_EXIT_GRACE_MS);
		CHECK(feed(&g, 5, 0, 5000, 5) == 0);
		CHECK(feed(&g, 10, 5000, 20000, 5) == 0);
		CHECK(!g.armed && !g.triggered);
		CHECK(g.hold_start_ms == 0);
		printf("ok  1 default-off: five (and ten) fingers held 20 s, 0 fires\n");
	}

	/*
	 * 2. Enabled, four fingers for five seconds: four is not the gesture (k90_input.c: EXIT_FINGERS 5).
	 */
	{
		struct vayu_5finger_exit g;

		vayu_5finger_exit_init(&g, true);
		CHECK(g.enabled);
		CHECK(feed(&g, 4, 10000, 15000, 5) == 0);
		CHECK(!g.armed && !g.triggered);
		CHECK(feed(&g, 3, 15000, 25000, 5) == 0);
		printf("ok  2 four fingers for 5 s: 0 fires\n");
	}

	/*
	 * 3. Five fingers for 1499 ms: one millisecond short, and nothing fires. Let one finger lift and the hold
	 *    is gone -- not paused, gone.
	 */
	{
		struct vayu_5finger_exit g;

		vayu_5finger_exit_init(&g, true);
		CHECK(feed(&g, 5, 10000, 11499, 1) == 0);       /* 1499 ms of contact */
		CHECK(g.armed && !g.triggered);
		CHECK(g.hold_start_ms == 10000);
		CHECK(feed(&g, 4, 11500, 11500, 1) == 0);       /* one finger lifts */
		CHECK(!g.armed);
		CHECK(g.hold_start_ms == 0);
		CHECK(feed(&g, 5, 11501, 11600, 1) == 0);
		printf("ok  3 five fingers 1499 ms: 0 fires\n");
	}

	/*
	 * 4. Five fingers for 1500 ms: fires, on the look that completes the 1500th millisecond, and exactly once --
	 *    not again on a repeated look, not while the hand stays on the glass, not on a second hold ten seconds
	 *    later.
	 */
	{
		struct vayu_5finger_exit g;

		vayu_5finger_exit_init(&g, true);
		CHECK(feed(&g, 5, 10000, 11499, 1) == 0);
		CHECK(vayu_5finger_exit_update(&g, 5, 11500));  /* 1500 ms: here */
		CHECK(g.triggered && !g.armed);
		CHECK(!vayu_5finger_exit_update(&g, 5, 11500)); /* the same look again: no */
		CHECK(feed(&g, 5, 11501, 20000, 1) == 0);       /* the hand stays on the glass */
		CHECK(feed(&g, 0, 20001, 25000, 1) == 0);
		CHECK(feed(&g, 5, 30000, 40000, 1) == 0);       /* a second hold, a second time: still no */
		CHECK(g.triggered);
		printf("ok  4 five fingers 1500 ms: 1 fire, at 11500 ms, and only that one\n");
	}

	/*
	 * 5. Five fingers 1400 ms, four fingers, five fingers 1400 ms: no fire. If the timer had survived the lift,
	 *    the second hold would have fired at 1280 ms; the machine must start it again from nothing.
	 */
	{
		struct vayu_5finger_exit g;

		vayu_5finger_exit_init(&g, true);
		CHECK(feed(&g, 5, 10000, 11400, 1) == 0);       /* 1400 ms */
		CHECK(g.armed);
		CHECK(feed(&g, 4, 11401, 11405, 1) == 0);       /* one finger lifts for five looks */
		CHECK(!g.armed && g.hold_start_ms == 0);
		CHECK(feed(&g, 5, 11406, 12905, 1) == 0);       /* another 1400 ms of contact */
		CHECK(vayu_5finger_exit_update(&g, 5, 12906));  /* and now a full 1500 ms since 11406 */
		printf("ok  5 1400 ms / 4 fingers / 1400 ms: 0 fires until the second hold is 1500 ms\n");
	}

	/*
	 * 6. The grace period: five fingers already on the glass from the first millisecond of the boot. Nothing for
	 *    the first ten seconds, and nothing from the ten seconds either -- the hold begins when the grace ends,
	 *    so the gesture fires at 11500 ms and not at 1500.
	 */
	{
		struct vayu_5finger_exit g;

		vayu_5finger_exit_init(&g, true);
		CHECK(feed(&g, 5, 0, 9999, 1) == 0);
		CHECK(!g.armed);                                /* nothing is timed in the grace period */
		CHECK(g.hold_start_ms == 0);
		CHECK(feed(&g, 5, 10000, 11499, 1) == 0);       /* 1499 ms since the grace ended */
		CHECK(vayu_5finger_exit_update(&g, 5, 11500));
		printf("ok  6 grace period: 0 fires before 10 s, and the hold starts at 10 s\n");
	}

	/*
	 * 7. exit_fingers == 0 is read as five: "no finger at all" is never the gesture, however the field was set.
	 */
	{
		struct vayu_5finger_exit g;

		vayu_5finger_exit_init(&g, true);
		g.exit_fingers = 0;
		CHECK(feed(&g, 0, 10000, 15000, 5) == 0);
		CHECK(feed(&g, 4, 15000, 20000, 5) == 0);
		CHECK(feed(&g, 5, 20000, 22000, 5) == 1);
		printf("ok  7 exit_fingers = 0: no fingers are not a gesture, five still are\n");
	}

	/*
	 * 8. A clock that steps back mid-hold restarts the hold instead of firing at once (an unsigned subtraction
	 *    would have said "a very long time").
	 */
	{
		struct vayu_5finger_exit g;

		vayu_5finger_exit_init(&g, true);
		CHECK(feed(&g, 5, 20000, 21000, 1) == 0);
		CHECK(g.armed);
		CHECK(!vayu_5finger_exit_update(&g, 5, 15000));
		CHECK(g.armed && g.hold_start_ms == 15000);
		CHECK(feed(&g, 5, 15001, 16499, 1) == 0);
		CHECK(vayu_5finger_exit_update(&g, 5, 16500));
		printf("ok  8 a clock that steps back restarts the hold\n");
	}

	/*
	 * 9. hold_ms == 0 (the knob at its floor) fires on the second look with five fingers, and the machine keeps
	 *    the count it was given.
	 */
	{
		struct vayu_5finger_exit g;

		vayu_5finger_exit_init(&g, true);
		g.hold_ms = 0;
		CHECK(feed(&g, 5, 10000, 10000, 1) == 0);       /* the first look only arms it */
		CHECK(g.finger_count == 5);
		CHECK(vayu_5finger_exit_update(&g, 5, 10001));
		printf("ok  9 hold_ms = 0: fires on the second look\n");
	}

	printf("\n%s: %u checks, %u failed\n", failures == 0 ? "PASS" : "FAIL", checks, failures);
	return failures == 0 ? 0 : 1;
}
