/*
 * vayu_gpu_fair.h -- the GPU's fair share of the one ring, and the selective push out of this processor's cache.
 *
 * Two switches, both off unless a boot argument says otherwise (default 0), and both of them a decision that the
 * submission path asks this file for and nothing more:
 *
 *  vayu_gpu_fair_ms=N   (0, the default; 0..VAYU_GPU_FAIR_MS_MAX = 200; 30 recommended)
 *
 *      The Adreno has one ring and the 3D core does not preempt it, so a program that hands it frame after frame (the
 *      wallpaper's 40-55 ms ones, a widget) puts the window server's frames behind all of them. With N != 0 every
 *      program but the compositor (backboardd, WindowServer, SpringBoard) submits only once its own last submission is
 *      done, or N ms have gone by: at most one of its submissions is ahead of the compositor's next, and the
 *      compositor never waits at all. (oosexgang/BoardGPU.cpp:263-273,2088-2094, the one piece of that tree that is
 *      worth taking as it is: "frame pacing = the kernel's". reports/research-2026-12/03-metal-gpu-video-smoothness.md
 *      section 2.8.)
 *
 *  vayu_gpu_sel_flush=1 (default 0)
 *
 *      Every submission pushes the cached memory of the buffers it names out of this processor's cache (a dc cvac per
 *      line, hakios_gpu_to_memory / hakios_gpu_for_device). A window server with a hundred surfaces imported pushes
 *      megabytes a frame: 79 472 KB and 6 039-17 600 us of a 16.6 ms frame, in the T120 measurement (GIT-LINCC/
 *      nx789j-hakios-ios26's g2 work: the same push done once per import and skipped for read-only buffers became
 *      90 KB and 8 us). A buffer the GPU only reads needs that push once -- at its first import, and again only if
 *      something has written it since -- so with this on the submission path asks skip_flush() and pushes nothing for
 *      a read-only buffer that is already in memory.
 *
 * Both are decisions, not actions. The wait itself is the caller's, and it must be taken with no lock held: what it
 * waits for is the GPU's to finish, and the lock a submission holds is the one the next submission wants -- waiting
 * under it is the deadlock this file exists to avoid. The flush is the caller's too.
 *
 * With both off every function here answers what the unmodified submission path does: no wait, no skip, and not one
 * line. Nothing is counted either: the counters below are the switches' telemetry, not a second bookkeeping.
 *
 * This file holds no kernel header and calls nothing: the same code is in the kernel and in a host's gcc
 * (test_f31_gpu_fair.c). Everything is static inline, so it adds no object file to a kernel's conf/files.
 */
#ifndef _VAYU_GPU_FAIR_H_
#define _VAYU_GPU_FAIR_H_

#include <stdint.h>
#include <stddef.h>

#define VAYU_GPU_FAIR_MS_DEFAULT        0       /* off: every submission goes as it always did */
#define VAYU_GPU_FAIR_MS_RECOMMENDED    30      /* (the reference's own default: two frames at 60 Hz) */
#define VAYU_GPU_FAIR_MS_MAX            200     /* (a longer wait is a GPU that has stopped: the caller's own patience) */
#define VAYU_GPU_FAIR_LOG_NS            5000000000ull   /* the compact line, once in five seconds */
#define VAYU_GPU_FAIR_LINE_MAX          192             /* room for the line below, digits and all */
#define VAYU_GPU_FAIR_NAME_MAX          32              /* a program's name, as proc_selfname() gives it */

/* The clock the policy measures its five seconds and its waits with: this processor's, in nanoseconds. */
typedef uint64_t (*vayu_gpu_fair_now_fn)(void * context);

/* Is the 3D core done with submission `fence`? (hakios_gpu_done(): the fence word the core writes) */
typedef int (*vayu_gpu_fair_done_fn)(uint32_t fence, void * context);

/* What the last seconds' submissions were, for the one line: the counters the two switches are judged by. */
typedef struct {
	uint64_t        submits;        /* submissions that came through the path with a switch on */
	uint64_t        waited;         /* ... of which this many waited for their own last one first (fair_ms) */
	uint64_t        wait_ns;        /* ... and how long they waited together */
	uint64_t        rw_flushed;     /* buffers still pushed out of the cache (a read-write buffer's every submission) */
	uint64_t        ro_skipped;     /* read-only buffers whose push was skipped (already in memory) */
	uint64_t        bytes_flushed;  /* bytes those pushes sent to memory */
	uint32_t        max_submit_us;  /* the longest a submission took here, in the window (the fair wait is `waited`) */
} vayu_gpu_fair_stats;

/* The switches, the clock, the fence and the window. One of these in the driver, next to gGPULock. */
typedef struct {
	uint32_t                fair_ms;        /* vayu_gpu_fair_ms, clamped to 0..VAYU_GPU_FAIR_MS_MAX */
	int                     sel_flush;      /* vayu_gpu_sel_flush != 0 */
	vayu_gpu_fair_now_fn    now;            /* may be NULL (then the five seconds never end: no line) */
	vayu_gpu_fair_done_fn   done;           /* may be NULL (then no fence is known to be done: everybody waits) */
	void *                  context;        /* theirs, handed back as it is */
	uint64_t                since;          /* the window's start, in the clock's nanoseconds (0: not started) */
	vayu_gpu_fair_stats     stats;
} vayu_gpu_fair;

/* A client's: who it is (the compositor is not held back) and its last submission. One per HakiosGPUUserClient. */
typedef struct {
	char            name[VAYU_GPU_FAIR_NAME_MAX];
	uint32_t        last_fence;     /* the last submission handed over for it (0: none yet) */
	int             yields;         /* 1: waits for that one before the next (every program but the compositor) */
} vayu_gpu_fair_client;

/* A buffer's: whether its memory has been pushed out of this processor's cache since it was imported. */
typedef struct {
	uint32_t        flushed;        /* 1: pushed once (the first import's push, or one after a change) */
} vayu_gpu_fair_flush;

static inline uint32_t
vayu_gpu_fair_clamp_ms(uint32_t milliseconds)
{
	if (milliseconds > VAYU_GPU_FAIR_MS_MAX) {
		return VAYU_GPU_FAIR_MS_MAX;
	}
	return milliseconds;
}

/* ASCII, and only the case of it: a name that comes from a process table and one that a reader typed differ so. */
static inline int
vayu_gpu_fair_same(const char * one, const char * other)
{
	if (one == NULL || other == NULL) {
		return 0;
	}
	for (;; one++, other++) {
		int a = (unsigned char) *one, b = (unsigned char) *other;

		if (a >= 'A' && a <= 'Z') {
			a += 'a' - 'A';
		}
		if (b >= 'A' && b <= 'Z') {
			b += 'a' - 'A';
		}
		if (a != b) {
			return 0;
		}
		if (a == 0) {
			return 1;
		}
	}
}

/*
 * The programs whose frames are everybody else's: the one that composes what the panel shows, and the one that owns
 * the screen. They are never held back -- a wait in the window server's path is a frame late for the whole phone,
 * which is the very thing vayu_gpu_fair_ms is for.
 */
static inline int
vayu_gpu_fair_is_compositor(const char * name)
{
	return vayu_gpu_fair_same(name, "backboardd") || vayu_gpu_fair_same(name, "WindowServer") ||
	    vayu_gpu_fair_same(name, "SpringBoard");
}

/*
 * The switches once, at the driver's start: `milliseconds` is vayu_gpu_fair_ms as the boot argument left it, `sel` is
 * vayu_gpu_sel_flush != 0. The clock and the fence test may be NULL, as above.
 */
static inline void
vayu_gpu_fair_init(vayu_gpu_fair * fair, uint32_t milliseconds, int sel, vayu_gpu_fair_now_fn now,
    vayu_gpu_fair_done_fn done, void * context)
{
	if (fair == NULL) {
		return;
	}
	fair->fair_ms = vayu_gpu_fair_clamp_ms(milliseconds);
	fair->sel_flush = sel != 0;
	fair->now = now;
	fair->done = done;
	fair->context = context;
	fair->since = 0;
	fair->stats.submits = 0;
	fair->stats.waited = 0;
	fair->stats.wait_ns = 0;
	fair->stats.rw_flushed = 0;
	fair->stats.ro_skipped = 0;
	fair->stats.bytes_flushed = 0;
	fair->stats.max_submit_us = 0;
}

/* Is any of it on? With both off the submission path does not call this file at all. */
static inline int
vayu_gpu_fair_on(const vayu_gpu_fair * fair)
{
	return fair != NULL && (fair->fair_ms != 0 || fair->sel_flush);
}

/* A client's, when it is opened (proc_selfname()'s name of the process that opened it). */
static inline void
vayu_gpu_fair_client_init(vayu_gpu_fair_client * client, const char * name)
{
	size_t i;

	if (client == NULL) {
		return;
	}
	for (i = 0; name != NULL && name[i] != 0 && i + 1 < VAYU_GPU_FAIR_NAME_MAX; i++) {
		client->name[i] = name[i];
	}
	client->name[i] = 0;
	client->last_fence = 0;
	client->yields = vayu_gpu_fair_is_compositor(client->name) ? 0 : 1;
}

/*
 * How long (milliseconds) this submission is to wait for the client's own last one first, before it is handed to the
 * GPU: 0, the answer with the switch off and for the compositor, and otherwise vayu_gpu_fair_ms -- the caller then
 * waits for `*fence` that long, with no lock held, and says so with vayu_gpu_fair_waited().
 *
 * It is asked with the submission's lock held (it reads the fence word, which is memory), the wait it asks for is not.
 */
static inline uint32_t
vayu_gpu_fair_wait_ms(const vayu_gpu_fair * fair, const vayu_gpu_fair_client * client, uint32_t * fence)
{
	if (fence != NULL) {
		*fence = 0;
	}
	if (fair == NULL || client == NULL || fair->fair_ms == 0) {
		return 0;                                       /* off: nobody waits */
	}
	if (!client->yields) {
		return 0;                                       /* the compositor: its next frame is the phone's */
	}
	if (client->last_fence == 0) {
		return 0;                                       /* its first: there is nothing of its own to wait for */
	}
	if (fair->done != NULL && fair->done(client->last_fence, fair->context)) {
		return 0;                                       /* its last one is done: the ring is its already */
	}
	if (fence != NULL) {
		*fence = client->last_fence;
	}
	return fair->fair_ms;
}

/* The wait happened: `nanoseconds` of it, once. */
static inline void
vayu_gpu_fair_waited(vayu_gpu_fair * fair, uint64_t nanoseconds)
{
	if (fair == NULL) {
		return;
	}
	fair->stats.waited++;
	fair->stats.wait_ns += nanoseconds;
}

/*
 * A submission handed to the GPU: the fence the next one waits for, and what this one cost here (`submit_us` is its
 * time in the submission path, lock and all). A submission that was given again keeps the fence it had (fence 0).
 */
static inline void
vayu_gpu_fair_submitted(vayu_gpu_fair * fair, vayu_gpu_fair_client * client, uint32_t fence, uint32_t submit_us)
{
	if (fair == NULL) {
		return;
	}
	fair->stats.submits++;
	if (submit_us > fair->stats.max_submit_us) {
		fair->stats.max_submit_us = submit_us;
	}
	if (client != NULL && fence != 0) {
		client->last_fence = fence;
	}
}

/* A buffer imported (made, or a kept one given again): its memory has not been pushed yet, its first push is due. */
static inline void
vayu_gpu_fair_flush_reset(vayu_gpu_fair_flush * flush)
{
	if (flush != NULL) {
		flush->flushed = 0;
	}
}

/*
 * May this buffer's push out of the cache be skipped for this submission? 1: yes, push nothing; 0: push, as always.
 *
 *   read_only   the GPU only reads it: msm_gem_new's MSM_BO_GPU_READONLY, or a submission that names it with
 *               MSM_SUBMIT_BO_READ and not MSM_SUBMIT_BO_WRITE. Nothing but this processor's own writes can make its
 *               lines in the cache differ from its memory, and those are over.
 *   changed     something may have written it through this processor's cache since the last push (the surface's seed
 *               moved, the program has the memory mapped, ...). A buffer that has changed is pushed.
 *   bytes       its size, for the counter.
 *
 * A read-write buffer is pushed every time, as before: the GPU writes it, so its lines are stale for the next reader
 * as soon as a submission has run. A read-only one is pushed when it is imported (its first push, `flushed` still 0)
 * and only again once it has changed -- which is the whole of nx789j's G2 win, without the driver-side dirty bits.
 */
static inline int
vayu_gpu_fair_skip_flush(vayu_gpu_fair * fair, vayu_gpu_fair_flush * flush, int read_only, int changed, uint64_t bytes)
{
	if (fair == NULL || flush == NULL || !fair->sel_flush) {
		return 0;                                       /* off: every push happens, as it always did */
	}
	if (read_only && !changed && flush->flushed) {
		fair->stats.ro_skipped++;
		return 1;                                       /* (already in memory, and nothing has written it) */
	}
	flush->flushed = 1;
	fair->stats.rw_flushed++;
	fair->stats.bytes_flushed += bytes;
	return 0;
}

/* n06-f38: vayu_gpu_fair_skip_flush_guarded */
/* Safe selective flush: NEVER skip command buffers or CPU-mapped/cross-proc surfaces
 * whose seed moved or age exceeded periodic refresh. Only opt-in when sel_flush >= 2. */
static inline int
vayu_gpu_fair_skip_flush_guarded(vayu_gpu_fair * fair, vayu_gpu_fair_flush * flush,
    int is_cmdbuf, int is_surface, int cpu_mapped, uint32_t cur_seed, uint32_t * last_seed,
    int read_only, uint64_t bytes)
{
	int changed = 0;
	if (fair == NULL || flush == NULL || fair->sel_flush < 2) {
		return 0;
	}
	if (is_cmdbuf || cpu_mapped) {
		changed = 1;
	} else if (is_surface) {
		if (last_seed == NULL || *last_seed != cur_seed) {
			changed = 1;
			if (last_seed != NULL) *last_seed = cur_seed;
		}
	}
	return vayu_gpu_fair_skip_flush(fair, flush, read_only, changed, bytes);
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/* Both append and give the new end; `room` itself means "it did not fit" and no more is written after it. */
static inline size_t
vayu_gpu_fair_puts(char * line, size_t room, size_t at, const char * text)
{
	size_t length = 0, i;

	if (at >= room || text == NULL) {
		return room;
	}
	while (text[length] != 0) {
		length++;
	}
	if (at + length >= room) {
		return room;                            /* (a byte is kept for the terminator the caller writes at the end) */
	}
	for (i = 0; i < length; i++) {
		line[at + i] = text[i];
	}
	return at + length;
}

/* Decimal, no libc: the kernel's log line and the host test's are the same characters. */
static inline size_t
vayu_gpu_fair_putu(char * line, size_t room, size_t at, uint64_t value)
{
	char digits[20];
	size_t count = 0;

	if (at >= room) {
		return room;
	}
	do {
		digits[count++] = (char) ('0' + (int) (value % 10));
		value /= 10;
	} while (value != 0);
	if (at + count >= room) {
		return room;
	}
	while (count != 0) {
		line[at++] = digits[--count];
	}
	return at;
}

/*
 * The compact line, once in five seconds and only with a switch on: 1 when `line` holds one (NUL-terminated, counters
 * given back to zero), 0 when nothing is due. `line` holds 192 bytes at least (VAYU_GPU_FAIR_LINE_MAX).
 */
static inline int
vayu_gpu_fair_log(vayu_gpu_fair * fair, char * line, size_t room)
{
	uint64_t now_ns;
	size_t at = 0;
	const vayu_gpu_fair_stats * s;

	if (fair == NULL || line == NULL || room == 0) {
		return 0;
	}
	line[0] = 0;
	if (!vayu_gpu_fair_on(fair)) {
		return 0;                                       /* off: not one line, as before */
	}
	if (fair->now == NULL) {
		return 0;                                       /* no clock to tell five seconds by */
	}
	now_ns = fair->now(fair->context);
	if (fair->since == 0) {
		fair->since = now_ns;
		return 0;
	}
	if (now_ns - fair->since < VAYU_GPU_FAIR_LOG_NS) {
		return 0;
	}
	s = &fair->stats;
	at = vayu_gpu_fair_puts(line, room, at, "gpu-fair: ");
	at = vayu_gpu_fair_putu(line, room, at, s->submits);
	at = vayu_gpu_fair_puts(line, room, at, " submits in ");
	at = vayu_gpu_fair_putu(line, room, at, (now_ns - fair->since) / 1000000ull);
	at = vayu_gpu_fair_puts(line, room, at, " ms: ");
	at = vayu_gpu_fair_putu(line, room, at, s->waited);
	at = vayu_gpu_fair_puts(line, room, at, " waited (");
	at = vayu_gpu_fair_putu(line, room, at, s->waited != 0 ? s->wait_ns / s->waited / 1000ull : 0);
	at = vayu_gpu_fair_puts(line, room, at, " us each), ");
	at = vayu_gpu_fair_putu(line, room, at, s->rw_flushed);
	at = vayu_gpu_fair_puts(line, room, at, " flushed (");
	at = vayu_gpu_fair_putu(line, room, at, s->bytes_flushed >> 10);
	at = vayu_gpu_fair_puts(line, room, at, " KB), ");
	at = vayu_gpu_fair_putu(line, room, at, s->ro_skipped);
	at = vayu_gpu_fair_puts(line, room, at, " ro skipped, max submit ");
	at = vayu_gpu_fair_putu(line, room, at, s->max_submit_us);
	at = vayu_gpu_fair_puts(line, room, at, " us (fair_ms ");
	at = vayu_gpu_fair_putu(line, room, at, fair->fair_ms);
	at = vayu_gpu_fair_puts(line, room, at, ", sel_flush ");
	at = vayu_gpu_fair_putu(line, room, at, (uint64_t) fair->sel_flush);
	at = vayu_gpu_fair_puts(line, room, at, ")\n");
	if (at >= room) {
		line[0] = 0;                            /* (the room was too small: rather nothing than a cut line) */
		return 0;
	}
	line[at] = 0;
	fair->stats.submits = 0;
	fair->stats.waited = 0;
	fair->stats.wait_ns = 0;
	fair->stats.rw_flushed = 0;
	fair->stats.ro_skipped = 0;
	fair->stats.bytes_flushed = 0;
	fair->stats.max_submit_us = 0;
	fair->since = now_ns;
	return 1;
}

#endif /* _VAYU_GPU_FAIR_H_ */
