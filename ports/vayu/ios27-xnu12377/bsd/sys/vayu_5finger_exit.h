/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * vayu_5finger_exit=1: five fingers held on the screen for 1.5 s end the run and go back to the loader.
 *
 * The gesture is iola1999's (k90_input.c, /dev/annibale-touch: EXIT_FINGERS 5, EXIT_HOLD_MS 1500 -- a thread_call
 * armed when the fifth finger comes down and cancelled the moment one of them lifts). This header is that state
 * machine with the clock handed in by the caller instead of a timer: the vayu touch screen is polled, not
 * interrupt-driven (bsd/dev/vayu_nvt.c, nvt_thread()), so every look says "this many fingers are down now, and it
 * is this many milliseconds since the boot". Nothing here needs a kernel header, a lock or an allocation, so the
 * rules are tested on the host (test_f31_5finger.c, gcc -Wall -Wextra -Werror -O2).
 *
 * The rules, in the order vayu_5finger_exit_update() applies them:
 *
 *   1. enabled == 0: never. The default, and every boot without vayu_5finger_exit=1.
 *   2. triggered: once per run. The way out stops the other processors and quiesces every block, so a second
 *      request is never made (a hand still on the glass after the gesture, a run that came back).
 *   3. now_ms < grace_ms (10 s): never, and any hold in progress is dropped. A palm on the panel, or the hand
 *      that pressed the power button, must not end the run while the system is still coming up. Not in
 *      k90_input.c: its gesture is only ever reached by a driver's fingers on a system that is up.
 *   4. finger_count < exit_fingers (5): never, and the hold starts again from nothing. One finger let go and the
 *      1.5 s begin over -- a game held with five fingers, or a thumb that rolls off, cannot end the run.
 *   5. five fingers down continuously for hold_ms (1500): fire. Exactly once.
 *
 * What this state machine does NOT decide is whether there is a loader to go back to. That is the driver's side
 * (see vayu_nvt.c: loader_present() on 12377, loader_stub_slot[1] on 8796) and it is asked before loader_return()
 * is called, on the way out and not on every look.
 *
 * Note the two knobs a caller must not zero by accident: exit_fingers == 0 would make "no finger at all" a
 * gesture, so it is read as 5; hold_ms == 0 is legal (five fingers fire on their second look).
 */
#ifndef VAYU_5FINGER_EXIT_H
#define VAYU_5FINGER_EXIT_H

#include <stdbool.h>
#include <stdint.h>

/* k90_input.c's EXIT_FINGERS / EXIT_HOLD_MS, and the grace period this port adds. */
#define VAYU_5FINGER_EXIT_FINGERS       5u
#define VAYU_5FINGER_EXIT_HOLD_MS       1500u
#define VAYU_5FINGER_EXIT_GRACE_MS      10000u

struct vayu_5finger_exit {
	bool     enabled;               /* boot arg vayu_5finger_exit=1; false in every other boot */
	uint32_t finger_count;          /* the count of the last look the caller passed in */
	uint64_t hold_start_ms;         /* when the hold being timed began (meaningful while armed) */
	uint64_t hold_ms;               /* how long five fingers must stay down: 1500 */
	uint32_t exit_fingers;          /* how many fingers are the gesture: 5 */
	bool     armed;                 /* a hold is being timed */
	bool     triggered;             /* it has fired; once per run */
	uint64_t grace_ms;              /* a now_ms below this cannot fire: 10000 */
};

/* The machine with the gesture off and every number at its default. */
static inline void
vayu_5finger_exit_defaults(struct vayu_5finger_exit *g)
{
	g->enabled = false;
	g->finger_count = 0;
	g->hold_start_ms = 0;
	g->hold_ms = VAYU_5FINGER_EXIT_HOLD_MS;
	g->exit_fingers = VAYU_5FINGER_EXIT_FINGERS;
	g->armed = false;
	g->triggered = false;
	g->grace_ms = VAYU_5FINGER_EXIT_GRACE_MS;
}

/* The machine as the boot argument left it: defaults, and the gesture on only when asked for. */
static inline void
vayu_5finger_exit_init(struct vayu_5finger_exit *g, bool enabled)
{
	vayu_5finger_exit_defaults(g);
	g->enabled = enabled;
}

/*
 * One look: how many fingers the driver sees down now, and the time in milliseconds since the boot (a monotonic
 * count -- mach_absolute_time() through absolutetime_to_nanoseconds()). True exactly once, on the look that
 * completes the gesture: the caller then checks that there is a loader to return to and calls loader_return().
 * Cheap when the gesture is off: two loads and a branch.
 */
static inline bool
vayu_5finger_exit_update(struct vayu_5finger_exit *g, uint32_t finger_count, uint64_t now_ms)
{
	/* (0 would make "no finger at all" the gesture; a caller cannot disable the safety this way) */
	uint32_t need = g->exit_fingers != 0 ? g->exit_fingers : VAYU_5FINGER_EXIT_FINGERS;

	g->finger_count = finger_count;
	if (!g->enabled || g->triggered || finger_count < need || now_ms < g->grace_ms) {
		/*
		 * Not armed at all, or nothing to time: too few fingers, or a look inside the grace period. Both
		 * drop the hold, so the 1.5 s are always 1.5 s of *continuous* five-finger contact.
		 */
		g->armed = false;
		g->hold_start_ms = 0;
		return false;
	}
	if (!g->armed || now_ms < g->hold_start_ms) {
		/* The first look with five fingers down, or a clock that stepped back: start the hold here. */
		g->armed = true;
		g->hold_start_ms = now_ms;
		return false;
	}
	if (now_ms - g->hold_start_ms < g->hold_ms) {
		return false;
	}
	g->armed = false;
	g->triggered = true;
	return true;
}

#endif /* VAYU_5FINGER_EXIT_H */
