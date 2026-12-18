/*
 * test_f31_gpu_fair.c -- the host test of iokit/Kernel/vayu_gpu_fair.h (Track 5, round f31).
 *
 *   gcc -Wall -Wextra -Werror -O2 test_f31_gpu_fair.c -o test_f31_gpu_fair && ./test_f31_gpu_fair
 *
 * What it holds the header to:
 *  - the compositor (backboardd, WindowServer, SpringBoard) never waits, whatever its last fence is doing;
 *  - another program with vayu_gpu_fair_ms=30 waits for its own unfinished fence, and does not wait for one the GPU
 *    is done with;
 *  - with both switches off (the default) nobody waits, nothing is skipped, nothing is counted, no line is written;
 *  - vayu_gpu_sel_flush=1 pushes a read-only buffer's memory on its first import, skips it while nothing has written
 *    it, pushes it again once something has, and pushes a read-write buffer's every time;
 *  - the compact "gpu-fair:" line is written once in five seconds, its numbers are the ones counted, and a buffer
 *    too small for it leaves nothing behind.
 *
 * The clock and the fence test are the test's own: `now_ns` moved by hand, and a fence done when it is at or below
 * `done_fence` (hakios_gpu_done()'s signed compare, the way the fence word wraps).
 */
#include <stdio.h>
#include <string.h>

#include "vayu_gpu_fair.h"

static int failures;
static int checks;

static void
check(int condition, const char * what)
{
	checks++;
	if (!condition) {
		failures++;
		printf("FAIL: %s\n", what);
	}
}

static uint64_t now_ns;

static uint64_t
test_now(void * context)
{
	(void) context;
	return now_ns;
}

static uint32_t done_fence;

static int
test_done(uint32_t fence, void * context)
{
	(void) context;
	return (int32_t) (done_fence - fence) >= 0;
}

/* The compositor is never held back, in any spelling, and a name that only starts like one is another program. */
static void
test_compositor_never_waits(void)
{
	static const char * const names[] = { "backboardd", "WindowServer", "SpringBoard", "BACKBOARDD", "windowserver" };
	static const char * const others[] = { "backboardd-helper", "SpringBoard ", "Window", "", "backboar" };
	vayu_gpu_fair fair;
	vayu_gpu_fair_client client;
	uint32_t fence = 0xfeed;
	size_t i;

	vayu_gpu_fair_init(&fair, VAYU_GPU_FAIR_MS_RECOMMENDED, 0, test_now, test_done, NULL);
	done_fence = 5;                                         /* nothing handed over since is done */
	for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		vayu_gpu_fair_client_init(&client, names[i]);
		check(client.yields == 0, "the compositor does not yield");
		vayu_gpu_fair_submitted(&fair, &client, 100, 10);       /* a fence that is not done */
		check(vayu_gpu_fair_wait_ms(&fair, &client, &fence) == 0, "the compositor waits for nothing");
		check(fence == 0, "no fence is asked of the compositor");
	}
	for (i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
		vayu_gpu_fair_client_init(&client, others[i]);
		check(client.yields == 1, "a program that is not the compositor yields");
	}
	check(vayu_gpu_fair_is_compositor(NULL) == 0, "no name is not the compositor");
	check(fair.stats.waited == 0, "the compositor never counted a wait");
}

/* A program that is not the compositor: waits for its own unfinished fence, not for one that is done. */
static void
test_background_waits(void)
{
	vayu_gpu_fair fair;
	vayu_gpu_fair_client client;
	uint32_t fence = 0;

	vayu_gpu_fair_init(&fair, VAYU_GPU_FAIR_MS_RECOMMENDED, 0, test_now, test_done, NULL);
	vayu_gpu_fair_client_init(&client, "CometWallpaper");
	check(client.yields == 1, "the wallpaper yields");
	check(vayu_gpu_fair_wait_ms(&fair, &client, &fence) == 0, "a program that has not submitted waits for nothing");

	done_fence = 6;
	vayu_gpu_fair_submitted(&fair, &client, 7, 250);
	check(client.last_fence == 7, "its last fence is remembered");
	check(vayu_gpu_fair_wait_ms(&fair, &client, &fence) == VAYU_GPU_FAIR_MS_RECOMMENDED,
	    "a fence the GPU is not done with is waited for");
	check(fence == 7, "the fence waited for is its own");
	vayu_gpu_fair_waited(&fair, 1234567);
	check(fair.stats.waited == 1 && fair.stats.wait_ns == 1234567, "the wait is counted");

	done_fence = 7;                                         /* the GPU got there */
	check(vayu_gpu_fair_wait_ms(&fair, &client, &fence) == 0, "a fence the GPU is done with is not waited for");
	check(fence == 0, "and none is asked for");

	done_fence = 6;
	vayu_gpu_fair_submitted(&fair, &client, 0, 5);          /* a submission given again keeps its fence */
	check(client.last_fence == 7, "a submission that was given again keeps the fence it had");
	check(fair.stats.submits == 2, "both submissions counted");

	/* A driver that cannot tell whether a fence is done waits, rather than giving up its turn in the ring. */
	fair.done = NULL;
	check(vayu_gpu_fair_wait_ms(&fair, &client, &fence) == VAYU_GPU_FAIR_MS_RECOMMENDED && fence == 7,
	    "with no fence test the wait happens");

	/* The budget is the switch, clamped to what the ring can take. */
	check(vayu_gpu_fair_clamp_ms(0) == 0 && vayu_gpu_fair_clamp_ms(30) == 30 &&
	    vayu_gpu_fair_clamp_ms(500) == VAYU_GPU_FAIR_MS_MAX, "the budget is clamped to 0..200");
	vayu_gpu_fair_init(&fair, 500, 0, test_now, test_done, NULL);
	check(fair.fair_ms == VAYU_GPU_FAIR_MS_MAX, "a boot argument of 500 is clamped");
}

/* Both off, the default: not a wait, not a skip, not a counter, not a line -- the submission path as it was. */
static void
test_default_off(void)
{
	vayu_gpu_fair fair;
	vayu_gpu_fair_client client;
	vayu_gpu_fair_flush flush;
	char line[VAYU_GPU_FAIR_LINE_MAX];
	uint32_t fence = 0xfeed;

	vayu_gpu_fair_init(&fair, VAYU_GPU_FAIR_MS_DEFAULT, 0, test_now, test_done, NULL);
	check(!vayu_gpu_fair_on(&fair), "both switches off: the policy is not on");
	vayu_gpu_fair_client_init(&client, "CometWallpaper");
	done_fence = 0;
	vayu_gpu_fair_submitted(&fair, &client, 9, 10);         /* an unfinished fence */
	check(vayu_gpu_fair_wait_ms(&fair, &client, &fence) == 0, "with fair_ms=0 nobody waits");
	check(fence == 0, "and no fence is asked for");

	vayu_gpu_fair_flush_reset(&flush);
	check(vayu_gpu_fair_skip_flush(&fair, &flush, 1, 0, 4096) == 0, "with sel_flush=0 the first import is pushed");
	check(vayu_gpu_fair_skip_flush(&fair, &flush, 1, 0, 4096) == 0, "with sel_flush=0 every read-only buffer is pushed");
	check(vayu_gpu_fair_skip_flush(&fair, &flush, 0, 0, 4096) == 0, "with sel_flush=0 a read-write buffer is pushed");
	check(fair.stats.rw_flushed == 0 && fair.stats.ro_skipped == 0 && fair.stats.bytes_flushed == 0,
	    "with sel_flush=0 nothing is counted");

	now_ns += 10 * VAYU_GPU_FAIR_LOG_NS;
	check(vayu_gpu_fair_log(&fair, line, sizeof(line)) == 0, "with both off no line is written");
	check(line[0] == 0, "and nothing is left in the buffer");
}

/* vayu_gpu_sel_flush=1: a read-only buffer once, then only when it changed; a read-write one every time. */
static void
test_selective_flush(void)
{
	vayu_gpu_fair fair;
	vayu_gpu_fair_flush flush;

	vayu_gpu_fair_init(&fair, VAYU_GPU_FAIR_MS_DEFAULT, 1, test_now, test_done, NULL);
	check(vayu_gpu_fair_on(&fair), "sel_flush alone turns the policy on");

	vayu_gpu_fair_flush_reset(&flush);
	check(vayu_gpu_fair_skip_flush(&fair, &flush, 1, 0, 4096) == 0, "the first import of a read-only buffer is pushed");
	check(fair.stats.rw_flushed == 1 && fair.stats.bytes_flushed == 4096 && fair.stats.ro_skipped == 0,
	    "the first push is counted");
	check(vayu_gpu_fair_skip_flush(&fair, &flush, 1, 0, 4096) == 1, "the same read-only buffer again is skipped");
	check(fair.stats.ro_skipped == 1 && fair.stats.bytes_flushed == 4096, "a skip is counted and is not bytes pushed");
	check(vayu_gpu_fair_skip_flush(&fair, &flush, 1, 0, 4096) == 1, "and again");
	check(fair.stats.ro_skipped == 2, "every skip counted");
	check(vayu_gpu_fair_skip_flush(&fair, &flush, 1, 1, 4096) == 0, "a read-only buffer that changed is pushed");
	check(fair.stats.rw_flushed == 2 && fair.stats.bytes_flushed == 8192, "a push after a change is counted");
	check(vayu_gpu_fair_skip_flush(&fair, &flush, 1, 0, 4096) == 1, "and after it, skipped again");

	vayu_gpu_fair_flush_reset(&flush);
	check(vayu_gpu_fair_skip_flush(&fair, &flush, 0, 0, 1024) == 0, "a read-write buffer is pushed on its first");
	check(vayu_gpu_fair_skip_flush(&fair, &flush, 0, 0, 1024) == 0, "a read-write buffer unchanged is still pushed");
	check(vayu_gpu_fair_skip_flush(&fair, &flush, 0, 1, 1024) == 0, "a read-write buffer that changed is pushed");

	vayu_gpu_fair_flush_reset(&flush);                      /* the buffer given back and imported again */
	check(vayu_gpu_fair_skip_flush(&fair, &flush, 1, 0, 4096) == 0, "a re-imported read-only buffer is pushed again");
}

/* The line: once in five seconds, the numbers that were counted, and nothing when there is no room for it. */
static void
test_log(void)
{
	vayu_gpu_fair fair;
	vayu_gpu_fair_client client;
	vayu_gpu_fair_flush flush;
	char line[VAYU_GPU_FAIR_LINE_MAX];

	now_ns = 1000000000ull;
	vayu_gpu_fair_init(&fair, VAYU_GPU_FAIR_MS_RECOMMENDED, 1, test_now, test_done, NULL);
	check(vayu_gpu_fair_log(&fair, line, sizeof(line)) == 0, "the first call only starts the window");

	vayu_gpu_fair_client_init(&client, "Widget");
	vayu_gpu_fair_submitted(&fair, &client, 3, 900);
	vayu_gpu_fair_waited(&fair, 3000000);
	vayu_gpu_fair_flush_reset(&flush);
	check(vayu_gpu_fair_skip_flush(&fair, &flush, 1, 0, 65536) == 0, "pushed");
	check(vayu_gpu_fair_skip_flush(&fair, &flush, 1, 0, 65536) == 1, "skipped");

	now_ns += 4999999999ull;
	check(vayu_gpu_fair_log(&fair, line, sizeof(line)) == 0, "not yet five seconds");
	now_ns += 1;
	check(vayu_gpu_fair_log(&fair, line, sizeof(line)) == 1, "five seconds: the line");
	check(line[0] != 0 && strcmp(line, "gpu-fair: 1 submits in 5000 ms: 1 waited (3000 us each), 1 flushed (64 KB), "
	    "1 ro skipped, max submit 900 us (fair_ms 30, sel_flush 1)\n") == 0, "the line is the compact one");
	check(fair.stats.submits == 0 && fair.stats.waited == 0 && fair.stats.wait_ns == 0 &&
	    fair.stats.rw_flushed == 0 && fair.stats.ro_skipped == 0 && fair.stats.bytes_flushed == 0 &&
	    fair.stats.max_submit_us == 0, "the counters are given back to zero");
	check(vayu_gpu_fair_log(&fair, line, sizeof(line)) == 0, "and the next line is five seconds away");

	/* (nothing submitted, two switches on: the line still comes, its zeros and all) */
	now_ns += VAYU_GPU_FAIR_LOG_NS;
	check(vayu_gpu_fair_log(&fair, line, sizeof(line)) == 1, "an empty window is written too");
	check(strcmp(line, "gpu-fair: 0 submits in 5000 ms: 0 waited (0 us each), 0 flushed (0 KB), 0 ro skipped, "
	    "max submit 0 us (fair_ms 30, sel_flush 1)\n") == 0, "with zeros in it");

	/* A buffer too small for the line: nothing, not a cut line. */
	now_ns += VAYU_GPU_FAIR_LOG_NS;
	check(vayu_gpu_fair_log(&fair, line, 16) == 0, "no room: no line");
	check(line[0] == 0, "and the buffer is left empty");
	check(vayu_gpu_fair_log(&fair, line, sizeof(line)) == 1, "the window is still the one that ran out");

}

int
main(void)
{
	test_compositor_never_waits();
	test_background_waits();
	test_default_off();
	test_selective_flush();
	test_log();

	printf("%d checks, %d failed\n", checks, failures);
	return failures == 0 ? 0 : 1;
}
