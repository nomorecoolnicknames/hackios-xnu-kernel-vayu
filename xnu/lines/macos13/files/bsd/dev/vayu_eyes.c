/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * VAYU diagnostics (B-EYES): the bench's eyes and finger on a running macOS 13.4 (or iOS 16.5) of the 8796 line, from
 * the computer at the other end of the USB cable, with nobody at the phone. The same port and protocol as the
 * xnu-12377 line's bsd/dev/vayu_eyes.c (B-EYES 625276f, iOS 27), and the same host end (eyes.sh / eyes.py,
 *  - a tap, a swipe or a button is a program's sample, hakios_touch_post_synthetic() (bsd/dev/hakios.input.c: the
 *    usbctl way, counted apart from the touch screen's), into the /dev/hakios-touch queue and vayu_hid_post(): with
 *    macos_hid=1 VayuTouchPointer's gestures and VayuHIDButtons (iokit/Kernel/VayuTouchPointer.cpp) -- so in its
 *    trackpad mode (macos_hid_rel=1) a tap clicks where the pointer is and a swipe moves the pointer by its length,
 *    as a finger on the panel does; in the absolute mode a tap clicks at (X, Y);
 *  - macOS has no home gesture ("home" is refused) and its power key sleeps or shuts the Mac down: "button power"
 *    is refused under macos_abi=1 unless vayu_eyes_power=1;
 *  - the picture is the panel's memory as MiniIOMobileFramebuffer has it (hakios_fb_scanned(); with fb_zero=1 a frame
 *    flipped onto the panel without a copy is not in it, as vayu_fbthumb.c says);
 *  - started by MiniIOMobileFramebuffer::start() (as vayu_fbthumb_start()), not by a hook.
 *
 * vayu_eyes=1: TCP 5142 on en2 alone (IP_BOUND_IF, as the command port 5141 of bsd/dev/vayu_usbnet_ecm.c; a port of
 * its own, so that a long transfer never stands in the way of the command port's "recovery"), peers of 10.11.0.0/24
 * alone. One request line per connection; each connection is served by a thread of its own (at most EYES_CONNS at
 * once), so a stream of pictures and the taps of a scenario go side by side.
 *
 *   ping                              "pong eyes macos" (or "pong eyes ios16" without macos_abi=1)
 *   info                              one line: the panel, the buffer on scanout, the touch queue, the counts
 *   tap X Y [MS]                      finger 0 down at panel pixel (X, Y), held MS ms (default 80, 10..5000), lifted
 *   swipe X1 Y1 X2 Y2 [MS]            down, a move every 8 ms for MS ms (default 300, 8..10000), lifted
 *   home                              iOS 16.5 only: the home gesture (up from the bottom edge, 250 ms)
 *   button power|volup|voldown|home [MS]   a button held MS ms (default 80, 10..5000)
 *   power                             "button power"
 *   snap [DIV [FMT [ENC]]]            one picture: every DIV-th pixel's block (1 = the whole panel, up to 8), FMT
 *                                     bgra (default: the panel's own bytes), rgb565 or rgb888, ENC zlib (default) or raw
 *   stream N MS [DIV [FMT [ENC]]]     N pictures (1..100000), one every MS ms at most (0..60000), on this connection;
 *                                     a picture the same as the last one is "SAME <seq> ..." without bytes; "END <n>"
 *
 * X is 0..W-1 from the left, Y 0..H-1 from the top: the panel's pixels (1080x2400 upright, the same as a picture's at
 * DIV 1). The reply to an input command is one line, "ok ..." with the samples posted, or "refused: ..." -- a finger
 * is on the panel (the real touch is never fought), a coordinate is off the panel, a 4th press of the side button
 * within 10 s (five call Emergency SOS on an iPhone), or the two refusals of macOS above. A picture is a header line and
 * its bytes:
 *
 *   FRAME <seq> <w>x<h> fmt=<f> div=<d> enc=<zlib|raw> bytes=<n> raw=<m> crc32=<crc of the raw bytes> src=<W>x<H>
 *         grab_us=<us> zip_us=<us> t_ms=<ms since boot>\n  then n bytes (a zlib stream of m bytes, rows top down)
 *
 * Boot-args (DEVELOPMENT and DEBUG kernels only):
 *   vayu_eyes=1          the port (default 0: nothing is started)
 *   vayu_eyes_port=N     another port (default 5142)
 *   vayu_eyes_if=enN     another interface (default en2, the USB network; en0 is QEMU's virtio NIC)
 *   vayu_eyes_pri=P      the priority of a picture's thread, 4..80 (default 31: below the UI's threads); a gesture's
 *                        thread runs at the kernel's 81, so that its 8 ms samples keep their time
 *   vayu_eyes_power=1    macOS: "button power" taken (default: refused)
 * Writes nothing but touch samples and the socket; reads the panel's memory only. Its memory (the picture, its zlib
 * copy and zlib's state, about 21 MB at DIV 1) is taken at the first picture and kept.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/crc.h>
#include <libkern/libkern.h>
#include <libkern/zlib.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <net/if.h>
#include <net/kpi_interface.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kpi_socket.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/hakios.input.h>
#include <sys/systm.h>

#pragma clang diagnostic error "-Wuninitialized"
#pragma clang diagnostic error "-Wsometimes-uninitialized"

#if DEVELOPMENT || DEBUG

extern void IOSleep(unsigned int milliseconds);
extern uint64_t mach_absolute_time(void);
extern void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result);
extern void nanoseconds_to_absolutetime(uint64_t nanoseconds, uint64_t *result);
/* kern/sched.h's priorities, which a BSD file does not see (as bsd/dev/starlte_touch.c) */
extern kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter, integer_t priority,
    thread_t *new_thread);
/* iokit/Kernel/MiniIOMobileFramebuffer.cpp: the buffer on scanout; 0 before the framebuffer has started */
extern int hakios_fb_scanned(uintptr_t *base, uint32_t *width, uint32_t *height, uint32_t *rowbytes, unsigned *index);

#define EYES_PORT               5142
#define EYES_CONNS              4               /* connections served at once */
#define EYES_LINE               128
#define EYES_PEER_NET           0x0a0b0000u     /* 10.11.0.0/24: the host at the other end of the cable */
#define EYES_GESTURE_PRI        81              /* BASEPRI_KERNEL: what kernel_thread_start gives vayu_ctl.c's thread */
#define EYES_SAMPLE_MS          8               /* a move every 8 ms, as the touch screen and vayu_ctl.c */
#define EYES_MAX_DIV            8
#define EYES_SOS_PRESSES        3               /* side-button presses allowed within EYES_SOS_WINDOW_S */
#define EYES_SOS_WINDOW_S       10

enum eyes_fmt { EYES_BGRA, EYES_RGB565, EYES_RGB888 };
static const char *const eyes_fmt_name[] = { "bgra", "rgb565", "rgb888" };
static const uint32_t eyes_fmt_bpp[] = { 4, 2, 3 };

static LCK_GRP_DECLARE(eyes_lck_grp, "vayu-eyes");
static LCK_MTX_DECLARE(eyes_frame_lock, &eyes_lck_grp);         /* the picture's buffers and zlib's state */
static LCK_MTX_DECLARE(eyes_touch_lock, &eyes_lck_grp);         /* one gesture or button at a time */

static char eyes_ifname[IFNAMSIZ] = "en2";
static uint32_t eyes_port = EYES_PORT, eyes_pri = 31;
static const char *eyes_os = "ios16";                          /* "macos" with macos_abi=1 */
static bool eyes_macos, eyes_power_ok = true;                   /* macOS: vayu_eyes_power=1 */
static uint32_t eyes_panel_w = 1080, eyes_panel_h = 2400;     /* hakios_touch_panel_size(), at each command */
static uint32_t eyes_conns;                                     /* connections being served */
static struct {
	uint64_t taps, swipes, buttons, frames, same, bytes, refused, samples;
} eyes_count;
static uint64_t eyes_power_at[EYES_SOS_PRESSES];               /* the last side-button presses (absolute time) */

/* the picture's memory: taken at the first picture, grown when a bigger one is asked for, never given back */
static struct {
	uint8_t *raw, *zip, *rows, *arena;
	size_t raw_size, zip_size, rows_size, arena_size, arena_used;
	z_stream zs;
	bool zs_ready;
	uint32_t seq;
} ef;

struct eyes_conn {
	socket_t so;
	char line[EYES_LINE];
};

static uint64_t
eyes_us(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000;
}

/* ---- the connection ---------------------------------------------------------------------------------------- */

/* length bytes to the peer; false when it is gone (or took nothing in SO_SNDTIMEO) */
static bool
eyes_send(socket_t so, const void *data, size_t length)
{
	const uint8_t *p = data;

	while (length > 0) {
		struct iovec iov = { .iov_base = (void *)(uintptr_t)p, .iov_len = length };
		struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
		size_t sent = 0;

		if (sock_send(so, &msg, 0, &sent) != 0 || sent == 0) {
			return false;
		}
		p += sent;
		length -= sent;
	}
	return true;
}

static bool
eyes_say(socket_t so, const char *text)
{
	return eyes_send(so, text, strlen(text));
}

/* the words of a line, split at spaces (the line is cut up in place) */
static int
eyes_words(char *line, char **word, int max)
{
	int n = 0;

	for (char *p = line; *p != 0 && n < max;) {
		while (*p == ' ' || *p == '\t') {
			*p++ = 0;
		}
		if (*p == 0) {
			break;
		}
		word[n++] = p;
		while (*p != 0 && *p != ' ' && *p != '\t') {
			p++;
		}
	}
	return n;
}

/* a decimal number of at most 9 digits; false for anything else */
static bool
eyes_num(const char *text, uint32_t *value)
{
	uint32_t v = 0;
	int digits = 0;

	for (; *text != 0; text++, digits++) {
		if (*text < '0' || *text > '9' || digits >= 9) {
			return false;
		}
		v = v * 10 + (uint32_t)(*text - '0');
	}
	*value = v;
	return digits > 0;
}

/* ---- the finger ------------------------------------------------------------------------------------------------ */

/* a panel pixel as the 0..65535 that hakios_touch_post_synthetic() takes: its x * width / 65535 gives it back */
static uint32_t
eyes_unit(uint32_t px, uint32_t size)
{
	return (uint32_t)(((uint64_t)px * 65535 + size - 1) / size);
}

static void
eyes_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y)
{
	hakios_touch_post_synthetic(type, finger, x, y);
	eyes_count.samples++;
}

/* "" when a gesture may start now (eyes_touch_lock held), else why not */
static const char *
eyes_touch_refusal(void)
{
	if (hakios_touch_idle_abs() == 0) {
		return "a finger is on the panel (the real touch is not fought)";
	}
	return "";
}

static void
eyes_tap(uint32_t u, uint32_t v, uint32_t ms)
{
	/* vayu_ctl.c's vctl_tap(): the down, a second sample at the same place, the up after ms */
	eyes_post(HAKIOS_TOUCH_DOWN, 0, u, v);
	IOSleep(20);
	eyes_post(HAKIOS_TOUCH_MOVE, 0, u, v);
	IOSleep(ms > 20 ? ms - 20 : 1);
	eyes_post(HAKIOS_TOUCH_UP, 0, u, v);
}

static void
eyes_swipe(uint32_t u0, uint32_t v0, uint32_t u1, uint32_t v1, uint32_t ms)
{
	/* vayu_ctl.c's vctl_swipe(): a sample every 8 ms, the finger a frame longer on the panel at the end */
	uint32_t steps = ms / EYES_SAMPLE_MS ? ms / EYES_SAMPLE_MS : 1;
	int64_t du = (int64_t)u1 - (int64_t)u0, dv = (int64_t)v1 - (int64_t)v0;

	eyes_post(HAKIOS_TOUCH_DOWN, 0, u0, v0);
	for (uint32_t i = 1; i <= steps; i++) {
		IOSleep(EYES_SAMPLE_MS);
		eyes_post(HAKIOS_TOUCH_MOVE, 0, (uint32_t)((int64_t)u0 + du * (int64_t)i / (int64_t)steps),
		    (uint32_t)((int64_t)v0 + dv * (int64_t)i / (int64_t)steps));
	}
	IOSleep(16);
	eyes_post(HAKIOS_TOUCH_UP, 0, u1, v1);
}

/* the side button's presses within the window; true (and the press counted) when one more is allowed */
static bool
eyes_power_allowed(void)
{
	uint64_t now = mach_absolute_time(), window;
	unsigned oldest = 0;

	nanoseconds_to_absolutetime((uint64_t)EYES_SOS_WINDOW_S * NSEC_PER_SEC, &window);
	for (unsigned i = 0; i < EYES_SOS_PRESSES; i++) {
		if (eyes_power_at[i] < eyes_power_at[oldest]) {
			oldest = i;
		}
	}
	if (eyes_power_at[oldest] != 0 && now - eyes_power_at[oldest] < window) {
		return false;
	}
	eyes_power_at[oldest] = now;
	return true;
}

/* tap, swipe, home, button, power: one line back */
static void
eyes_input(socket_t so, int argc, char **argv)
{
	char reply[200];
	const char *why;
	uint32_t a[5] = { 0, 0, 0, 0, 0 }, ms = 0;
	uint64_t before, t0;
	bool ok = true;
	const char *cmd = argv[0];

	hakios_touch_panel_size(&eyes_panel_w, &eyes_panel_h);

	if (strcmp(cmd, "tap") == 0) {
		ok = (argc == 3 || argc == 4) && eyes_num(argv[1], &a[0]) && eyes_num(argv[2], &a[1]) &&
		    (argc == 3 || eyes_num(argv[3], &ms));
		ms = argc == 4 ? ms : 80;
		ok = ok && a[0] < eyes_panel_w && a[1] < eyes_panel_h && ms >= 10 && ms <= 5000;
	} else if (strcmp(cmd, "swipe") == 0) {
		ok = argc == 5 || argc == 6;
		for (int i = 0; ok && i < 4; i++) {
			ok = eyes_num(argv[i + 1], &a[i]);
		}
		ok = ok && (argc == 5 || eyes_num(argv[5], &ms));
		ms = argc == 6 ? ms : 300;
		ok = ok && a[0] < eyes_panel_w && a[2] < eyes_panel_w && a[1] < eyes_panel_h && a[3] < eyes_panel_h &&
		    ms >= EYES_SAMPLE_MS && ms <= 10000;
	} else if (strcmp(cmd, "home") == 0) {
		ok = argc == 1;
	} else {                                /* button NAME [MS], power */
		const char *name = strcmp(cmd, "power") == 0 ? "power" : argc >= 2 ? argv[1] : "";

		ok = strcmp(cmd, "power") == 0 ? argc == 1 : (argc == 2 || argc == 3) && (argc == 2 || eyes_num(argv[2], &ms));
		ms = argc == 3 ? ms : 80;
		a[0] = strcmp(name, "power") == 0 ? 1 : strcmp(name, "volup") == 0 ? 2 : strcmp(name, "voldown") == 0 ? 3 :
		    strcmp(name, "home") == 0 ? 4 : 0;
		ok = ok && a[0] != 0 && ms >= 10 && ms <= 5000;
		cmd = "button";
	}
	if (!ok) {
		eyes_count.refused++;
		snprintf(reply, sizeof(reply), "refused: tap X Y [MS], swipe X1 Y1 X2 Y2 [MS], home, button power|volup|voldown|"
		    "home [MS], power (X 0..%u, Y 0..%u, panel pixels)\n", eyes_panel_w - 1, eyes_panel_h - 1);
		(void)eyes_say(so, reply);
		return;
	}

	lck_mtx_lock(&eyes_touch_lock);
	why = strcmp(cmd, "button") == 0 ? "" : eyes_touch_refusal();
	if (*why == 0 && eyes_macos && strcmp(cmd, "home") == 0) {
		why = "macOS has no home gesture";
	}
	if (*why == 0 && strcmp(cmd, "button") == 0 && a[0] == 1 && !eyes_power_ok) {
		why = "macOS's power key sleeps or shuts the machine down (vayu_eyes_power=1 to press it)";
	}
	if (*why == 0 && strcmp(cmd, "button") == 0 && a[0] == 1 && !eyes_power_allowed()) {
		why = "a 4th press of the side button within 10 s (five call Emergency SOS)";
	}
	if (*why != 0) {
		lck_mtx_unlock(&eyes_touch_lock);
		eyes_count.refused++;
		snprintf(reply, sizeof(reply), "refused: %s\n", why);
		(void)eyes_say(so, reply);
		printf("VAYU EYES: %s refused: %s\n", cmd, why);
		return;
	}
	before = eyes_count.samples;
	t0 = eyes_us();
	if (strcmp(cmd, "tap") == 0) {
		eyes_tap(eyes_unit(a[0], eyes_panel_w), eyes_unit(a[1], eyes_panel_h), ms);
		eyes_count.taps++;
		snprintf(reply, sizeof(reply), "ok tap %u %u %u ms", a[0], a[1], ms);
	} else if (strcmp(cmd, "swipe") == 0) {
		eyes_swipe(eyes_unit(a[0], eyes_panel_w), eyes_unit(a[1], eyes_panel_h), eyes_unit(a[2], eyes_panel_w),
		    eyes_unit(a[3], eyes_panel_h), ms);
		eyes_count.swipes++;
		snprintf(reply, sizeof(reply), "ok swipe %u %u -> %u %u in %u ms", a[0], a[1], a[2], a[3], ms);
	} else if (strcmp(cmd, "home") == 0) {
		/* vayu_ctl_home_swipe()'s gesture, in its units (that one needs vayu_ctl's input, touchscreen=1 or usbctl=1) */
		eyes_swipe((UINT16_MAX + 1) / 2, UINT16_MAX * 996 / 1000, (UINT16_MAX + 1) / 2, UINT16_MAX * 55 / 100, 250);
		eyes_count.swipes++;
		snprintf(reply, sizeof(reply), "ok home (a swipe up from the bottom edge, 250 ms)");
	} else {
		eyes_post(HAKIOS_BUTTON_DOWN, a[0], 0, 0);
		IOSleep(ms);
		eyes_post(HAKIOS_BUTTON_UP, a[0], 0, 0);
		eyes_count.buttons++;
		snprintf(reply, sizeof(reply), "ok button %s %u ms", a[0] == 1 ? "power" : a[0] == 2 ? "volup" :
		    a[0] == 3 ? "voldown" : "home", ms);
	}
	lck_mtx_unlock(&eyes_touch_lock);
	{
		size_t n = strlen(reply);

		snprintf(reply + n, sizeof(reply) - n, ": %llu samples posted, %llu ms\n", eyes_count.samples - before,
		    (eyes_us() - t0) / 1000);
	}
	(void)eyes_say(so, reply);
	printf("VAYU EYES: %s", reply);
}

/* ---- the picture ------------------------------------------------------------------------------------------------ */

/* *buf at least want bytes (eyes_frame_lock held); false when there is no memory for it */
static bool
eyes_grow(uint8_t **buf, size_t *size, size_t want)
{
	if (*size >= want) {
		return true;
	}
	if (*buf != NULL) {
		kfree_data(*buf, *size);
		*buf = NULL;
		*size = 0;
	}
	*buf = kalloc_data(want, Z_WAITOK);
	if (*buf == NULL) {
		return false;
	}
	*size = want;
	return true;
}

/* zlib's state out of ef.arena, as osfmk/kern/kern_cdata.c gives it its own: taken once, kept with the stream */
static void *
eyes_zalloc(__unused void *opaque, u_int items, u_int size)
{
	size_t n = ~(size_t)31 & (31 + (size_t)items * size);
	void *p;

	if (ef.arena_used + n > ef.arena_size) {
		return Z_NULL;
	}
	p = ef.arena + ef.arena_used;
	ef.arena_used += n;
	return p;
}

static void
eyes_zfree(__unused void *opaque, __unused void *ptr)
{
}

/* in (n bytes) as one zlib stream into ef.zip; its length, or 0 (eyes_frame_lock held) */
static size_t
eyes_zip(const uint8_t *in, size_t n)
{
	if (!ef.zs_ready) {
		/* (deflate's state for 15-bit windows and memory level 8, kern_cdata.c's ZLIB_METADATA_SIZE on top) */
		if (!eyes_grow(&ef.arena, &ef.arena_size, round_page(1440 + zlib_deflate_memory_size(15, 8) + 4096))) {
			return 0;
		}
		ef.arena_used = 0;
		bzero(&ef.zs, sizeof(ef.zs));
		ef.zs.zalloc = eyes_zalloc;
		ef.zs.zfree = eyes_zfree;
		if (deflateInit2(&ef.zs, Z_BEST_SPEED, Z_DEFLATED, 15, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
			return 0;
		}
		ef.zs_ready = true;
	} else if (deflateReset(&ef.zs) != Z_OK) {
		return 0;
	}
	if (!eyes_grow(&ef.zip, &ef.zip_size, (size_t)deflateBound(&ef.zs, (uLong)n) + 64)) {
		return 0;
	}
	ef.zs.next_in = (Bytef *)(uintptr_t)in;
	ef.zs.avail_in = (uInt)n;
	ef.zs.next_out = ef.zip;
	ef.zs.avail_out = (uInt)ef.zip_size;
	if (deflate(&ef.zs, Z_FINISH) != Z_STREAM_END) {
		return 0;
	}
	return (size_t)ef.zs.total_out;
}

/* the panel's BGRA8888 word: memory order B, G, R, A */
static inline void
eyes_add(const uint8_t *row, uint32_t x, uint32_t *r, uint32_t *g, uint32_t *b)
{
	uint32_t p = *(const uint32_t *)(const void *)(row + (uint64_t)x * 4);

	*b += p & 0xff;
	*g += (p >> 8) & 0xff;
	*r += (p >> 16) & 0xff;
}

/*
 * The buffer on scanout into ef.raw (eyes_frame_lock held): at DIV 1 and bgra its rows as they are, else each
 * picture pixel the average of four samples of its DIV x DIV block (vayu_fbthumb.c's rule: at DIV 2 all four pixels).
 * The panel's memory is write-combined (uncached): it is read a row at a time with memcpy, into ef.rows, and the
 * samples are taken from there. 0, or an errno.
 */
static int
eyes_grab(uint32_t div, enum eyes_fmt fmt, uint32_t *w, uint32_t *h, size_t *bytes, uint32_t *sw, uint32_t *sh)
{
	uintptr_t base = 0;
	uint32_t rowbytes = 0, bpp = eyes_fmt_bpp[fmt], q = div / 4, q3 = div - 1 - div / 4;
	unsigned index = 0;

	if (hakios_fb_scanned(&base, sw, sh, &rowbytes, &index) == 0 || base == 0 || *sw < div || *sh < div ||
	    rowbytes < *sw * 4) {
		return ENXIO;
	}
	*w = *sw / div;
	*h = *sh / div;
	*bytes = (size_t)*w * *h * bpp;
	if (!eyes_grow(&ef.raw, &ef.raw_size, *bytes) || !eyes_grow(&ef.rows, &ef.rows_size, (size_t)*sw * 8)) {
		return ENOMEM;
	}
	if (div == 1 && fmt == EYES_BGRA) {
		for (uint32_t y = 0; y < *h; y++) {
			memcpy(ef.raw + (size_t)y * *w * 4, (const void *)(base + (uint64_t)y * rowbytes), (size_t)*w * 4);
		}
		return 0;
	}
	for (uint32_t ty = 0; ty < *h; ty++) {
		uint8_t *r0 = ef.rows, *r1 = q3 != q ? ef.rows + (size_t)*sw * 4 : ef.rows;
		uint8_t *o = ef.raw + (size_t)ty * *w * bpp;

		memcpy(r0, (const void *)(base + (uint64_t)(ty * div + q) * rowbytes), (size_t)*sw * 4);
		if (r1 != r0) {
			memcpy(r1, (const void *)(base + (uint64_t)(ty * div + q3) * rowbytes), (size_t)*sw * 4);
		}
		for (uint32_t tx = 0; tx < *w; tx++, o += bpp) {
			uint32_t r = 0, g = 0, b = 0, x0 = tx * div + q, x1 = tx * div + q3;

			eyes_add(r0, x0, &r, &g, &b);
			eyes_add(r0, x1, &r, &g, &b);
			eyes_add(r1, x0, &r, &g, &b);
			eyes_add(r1, x1, &r, &g, &b);
			r /= 4; g /= 4; b /= 4;
			if (fmt == EYES_BGRA) {
				o[0] = (uint8_t)b; o[1] = (uint8_t)g; o[2] = (uint8_t)r; o[3] = 0xff;
			} else if (fmt == EYES_RGB888) {
				o[0] = (uint8_t)r; o[1] = (uint8_t)g; o[2] = (uint8_t)b;
			} else {
				uint16_t v = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));

				o[0] = (uint8_t)v; o[1] = (uint8_t)(v >> 8);       /* little-endian, as vayu_fbthumb.c */
			}
		}
	}
	return 0;
}

/* one picture to the peer (eyes_frame_lock held); *last_crc: the stream's last, for SAME. false: the peer is gone */
static bool
eyes_frame(socket_t so, uint32_t div, enum eyes_fmt fmt, bool zip, uint32_t *last_crc, bool *sent_one)
{
	char header[320];
	uint32_t w = 0, h = 0, sw = 0, sh = 0, crc;
	size_t bytes = 0, out = 0;
	uint64_t t0 = eyes_us(), t1, t2, ms;
	int error = eyes_grab(div, fmt, &w, &h, &bytes, &sw, &sh);

	if (error != 0) {
		snprintf(header, sizeof(header), "NOFRAME %s\n", error == ENXIO ? "no buffer on scanout yet" : "no memory");
		return eyes_say(so, header);
	}
	t1 = eyes_us();
	crc = crc32(0, ef.raw, bytes);
	ms = t1 / 1000;
	ef.seq++;
	if (last_crc != NULL && *sent_one && crc == *last_crc) {
		eyes_count.same++;
		snprintf(header, sizeof(header), "SAME %u crc32=%08x grab_us=%llu t_ms=%llu\n", ef.seq, crc, t1 - t0, ms);
		return eyes_say(so, header);
	}
	if (zip) {
		out = eyes_zip(ef.raw, bytes);
		zip = out != 0;                 /* (zlib failed: the raw bytes, said so) */
	}
	t2 = eyes_us();
	snprintf(header, sizeof(header), "FRAME %u %ux%u fmt=%s div=%u enc=%s bytes=%lu raw=%lu crc32=%08x src=%ux%u "
	    "grab_us=%llu zip_us=%llu t_ms=%llu\n", ef.seq, w, h, eyes_fmt_name[fmt], div, zip ? "zlib" : "raw",
	    (unsigned long)(zip ? out : bytes), (unsigned long)bytes, crc, sw, sh, t1 - t0, t2 - t1, ms);
	if (!eyes_say(so, header) || !eyes_send(so, zip ? ef.zip : ef.raw, zip ? out : bytes)) {
		return false;
	}
	eyes_count.frames++;
	eyes_count.bytes += zip ? out : bytes;
	if (last_crc != NULL) {
		*last_crc = crc;
		*sent_one = true;
	}
	return true;
}

/* snap [DIV [FMT [ENC]]], stream N MS [DIV [FMT [ENC]]] */
static void
eyes_pictures(socket_t so, int argc, char **argv)
{
	bool stream = strcmp(argv[0], "stream") == 0, zip = true, ok = true, sent_one = false;
	uint32_t n = 1, every = 0, div = 1, last_crc = 0, done = 0;
	enum eyes_fmt fmt = EYES_BGRA;
	int at = 1;
	uint64_t t0 = eyes_us();
	char line[160];

	if (stream) {
		ok = argc >= 3 && eyes_num(argv[1], &n) && eyes_num(argv[2], &every) && n >= 1 && n <= 100000 &&
		    every <= 60000;
		at = 3;
	}
	if (ok && argc > at) {
		ok = eyes_num(argv[at], &div) && div >= 1 && div <= EYES_MAX_DIV;
	}
	if (ok && argc > at + 1) {
		fmt = strcmp(argv[at + 1], "bgra") == 0 ? EYES_BGRA : strcmp(argv[at + 1], "rgb565") == 0 ||
		    strcmp(argv[at + 1], "565") == 0 ? EYES_RGB565 : EYES_RGB888;
		ok = fmt != EYES_RGB888 || strcmp(argv[at + 1], "rgb888") == 0 || strcmp(argv[at + 1], "888") == 0;
	}
	if (ok && argc > at + 2) {
		zip = strcmp(argv[at + 2], "zlib") == 0;
		ok = zip || strcmp(argv[at + 2], "raw") == 0;
	}
	if (!ok || argc > at + 3) {
		eyes_count.refused++;
		(void)eyes_say(so, "refused: snap [DIV [FMT [ENC]]], stream N MS [DIV [FMT [ENC]]] (DIV 1..8, FMT bgra|rgb565|"
		    "rgb888, ENC zlib|raw, N 1..100000, MS 0..60000)\n");
		return;
	}
	for (uint32_t i = 0; i < n; i++) {
		uint64_t start = eyes_us();

		lck_mtx_lock(&eyes_frame_lock);
		ok = eyes_frame(so, div, fmt, zip, stream ? &last_crc : NULL, &sent_one);
		lck_mtx_unlock(&eyes_frame_lock);
		if (!ok) {
			break;
		}
		done++;
		if (i + 1 < n && every != 0) {
			uint64_t spent = (eyes_us() - start) / 1000;

			if (spent < every) {
				IOSleep((unsigned int)(every - spent));
			}
		}
	}
	if (stream) {
		snprintf(line, sizeof(line), "END %u\n", done);
		(void)eyes_say(so, line);
		printf("VAYU EYES: stream of %u (div %u %s %s): %u sent in %llu ms%s\n", n, div, eyes_fmt_name[fmt],
		    zip ? "zlib" : "raw", done, (eyes_us() - t0) / 1000, ok ? "" : ", the peer went away");
	}
}

/* ---- the threads ------------------------------------------------------------------------------------------------ */

static void
eyes_info(socket_t so)
{
	char line[400];
	uintptr_t base = 0;
	uint32_t sw = 0, sh = 0, rowbytes = 0;
	unsigned index = 0;
	int scanned = hakios_fb_scanned(&base, &sw, &sh, &rowbytes, &index);

	uint32_t hid = 0, rel = 0;

	(void)PE_parse_boot_argn("macos_hid", &hid, sizeof(hid));
	(void)PE_parse_boot_argn("macos_hid_rel", &rel, sizeof(rel));
	hakios_touch_panel_size(&eyes_panel_w, &eyes_panel_h);
	snprintf(line, sizeof(line), "eyes %s: panel %ux%u; scanout %s %ux%u rowbytes %u (buffer %u); macos_hid=%u%s, %llu "
	    "samples posted, a finger %s; served %llu taps %llu swipes %llu buttons %llu pictures (%llu same, %llu "
	    "bytes), %llu refused; %u connections\n", eyes_os, eyes_panel_w, eyes_panel_h,
	    scanned != 0 && base != 0 ? "yes" : "NONE", sw, sh, rowbytes, index, hid,
	    hid == 0 ? "" : rel != 0 ? " (trackpad: a tap clicks at the pointer)" : " (absolute)", eyes_count.samples,
	    hakios_touch_idle_abs() == 0 ? "IS DOWN" : "is not down", eyes_count.taps, eyes_count.swipes, eyes_count.buttons,
	    eyes_count.frames, eyes_count.same, eyes_count.bytes, eyes_count.refused, eyes_conns);
	(void)eyes_say(so, line);
}

static void
eyes_serve(void *arg, __unused wait_result_t wr)
{
	struct eyes_conn *c = arg;
	char *argv[12];
	int argc = eyes_words(c->line, argv, 12);

	if (argc == 0) {
		(void)eyes_say(c->so, "?\n");
	} else if (strcmp(argv[0], "ping") == 0) {
		char pong[32];

		snprintf(pong, sizeof(pong), "pong eyes %s\n", eyes_os);
		(void)eyes_say(c->so, pong);
	} else if (strcmp(argv[0], "info") == 0) {
		eyes_info(c->so);
	} else if (strcmp(argv[0], "snap") == 0 || strcmp(argv[0], "stream") == 0) {
		eyes_pictures(c->so, argc, argv);
	} else if (strcmp(argv[0], "tap") == 0 || strcmp(argv[0], "swipe") == 0 || strcmp(argv[0], "home") == 0 ||
	    strcmp(argv[0], "button") == 0 || strcmp(argv[0], "power") == 0) {
		eyes_input(c->so, argc, argv);
	} else {
		(void)eyes_say(c->so, "? (ping, info, tap, swipe, home, button, power, snap, stream)\n");
	}
	sock_close(c->so);
	kfree_type(struct eyes_conn, c);
	os_atomic_dec(&eyes_conns, relaxed);
	/* (a kernel thread that returns is terminated) */
}

/* the request line of a new connection into c->line; false when none came in time */
static bool
eyes_read_line(socket_t so, char *line, size_t max)
{
	size_t got = 0;

	while (got < max - 1) {
		struct iovec iov = { .iov_base = line + got, .iov_len = max - 1 - got };
		struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
		size_t n = 0;

		if (sock_receive(so, &msg, 0, &n) != 0 || n == 0) {
			break;
		}
		got += n;
		line[got] = 0;
		if (strchr(line, '\n') != NULL) {
			break;
		}
	}
	line[got] = 0;
	for (char *p = line; *p != 0; p++) {
		if (*p == '\r' || *p == '\n') {
			*p = 0;
			return true;
		}
	}
	return false;
}

static void
eyes_listen(__unused void *arg, __unused wait_result_t wr)
{
	struct sockaddr_in me = { .sin_len = sizeof(me), .sin_family = AF_INET, .sin_port = htons((uint16_t)eyes_port) };
	socket_t ls = NULL;
	int on = 1;

	/* the interface is there once its driver has attached it (en2: vayu_usbnet_ecm.c, some seconds into the boot) */
	for (;;) {
		ifnet_t ifp = NULL;
		int index = 0;

		if (ifnet_find_by_name(eyes_ifname, &ifp) == 0 && ifp != NULL) {
			index = (int)ifnet_index(ifp);
			ifnet_release(ifp);
		}
		if (index != 0 && sock_socket(PF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, NULL, &ls) == 0) {
			(void)sock_setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
			if (sock_setsockopt(ls, IPPROTO_IP, IP_BOUND_IF, &index, sizeof(index)) == 0 &&
			    sock_bind(ls, (struct sockaddr *)&me) == 0 && sock_listen(ls, EYES_CONNS) == 0) {
				break;
			}
			sock_close(ls);
			ls = NULL;
		}
		IOSleep(1000);
	}
	printf("VAYU EYES: listening on TCP %u of %s alone, peers of 10.11.0.0/24 (ping info tap swipe home button power "
	    "snap stream); %s; pictures at priority %u\n", eyes_port, eyes_ifname, eyes_os, eyes_pri);
	for (;;) {
		struct timeval patience = { .tv_sec = 10, .tv_usec = 0 };
		struct sockaddr_in peer = { .sin_len = sizeof(peer) };
		struct eyes_conn *c;
		socket_t cs = NULL;
		thread_t thread;
		integer_t pri;
		char first[8];

		if (sock_accept(ls, NULL, 0, 0, NULL, NULL, &cs) != 0 || cs == NULL) {
			IOSleep(500);
			continue;
		}
		/* (a host that says nothing, or went away with the cable, frees the connection in 10 s) */
		(void)sock_setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, &patience, sizeof(patience));
		(void)sock_setsockopt(cs, SOL_SOCKET, SO_SNDTIMEO, &patience, sizeof(patience));
		(void)sock_setsockopt(cs, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
		if (sock_getpeername(cs, (struct sockaddr *)&peer, sizeof(peer)) != 0 || peer.sin_family != AF_INET ||
		    (ntohl(peer.sin_addr.s_addr) & 0xffffff00u) != EYES_PEER_NET) {
			sock_close(cs);
			continue;
		}
		if (os_atomic_inc(&eyes_conns, relaxed) > EYES_CONNS) {
			os_atomic_dec(&eyes_conns, relaxed);
			(void)eyes_say(cs, "busy: four connections are being served\n");
			sock_close(cs);
			continue;
		}
		c = kalloc_type(struct eyes_conn, Z_WAITOK | Z_ZERO);
		if (c == NULL || !eyes_read_line(cs, c->line, sizeof(c->line))) {
			if (c != NULL) {
				kfree_type(struct eyes_conn, c);
			}
			(void)eyes_say(cs, "?\n");
			sock_close(cs);
			os_atomic_dec(&eyes_conns, relaxed);
			continue;
		}
		c->so = cs;
		/* a picture's thread below the UI, a gesture's at the kernel's priority (its samples keep their time) */
		strlcpy(first, c->line, sizeof(first));
		pri = strncmp(first, "snap", 4) == 0 || strncmp(first, "stream", 6) == 0 ? (integer_t)eyes_pri : EYES_GESTURE_PRI;
		if (kernel_thread_start_priority(eyes_serve, c, pri, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		} else {
			(void)eyes_say(cs, "busy: no thread\n");
			sock_close(cs);
			kfree_type(struct eyes_conn, c);
			os_atomic_dec(&eyes_conns, relaxed);
		}
	}
}

void vayu_eyes_start(void);

/* MiniIOMobileFramebuffer::start(), once: off without vayu_eyes=1 */
void
vayu_eyes_start(void)
{
	thread_t thread;
	char ifname[IFNAMSIZ];
	uint32_t on = 0;

	if (!PE_parse_boot_argn("vayu_eyes", &on, sizeof(on)) || on == 0) {
		return;
	}
	on = 0;
	eyes_macos = PE_parse_boot_argn("macos_abi", &on, sizeof(on)) && on != 0;
	eyes_os = eyes_macos ? "macos" : "ios16";
	on = 0;
	eyes_power_ok = !eyes_macos || (PE_parse_boot_argn("vayu_eyes_power", &on, sizeof(on)) && on != 0);
	PE_parse_boot_argn("vayu_eyes_port", &eyes_port, sizeof(eyes_port));
	PE_parse_boot_argn("vayu_eyes_pri", &eyes_pri, sizeof(eyes_pri));
	if (PE_parse_boot_arg_str("vayu_eyes_if", ifname, sizeof(ifname)) && ifname[0] != 0) {
		strlcpy(eyes_ifname, ifname, sizeof(eyes_ifname));
	}
	eyes_port = eyes_port == 0 || eyes_port > 65535 ? EYES_PORT : eyes_port;
	eyes_pri = eyes_pri < 4 ? 4 : eyes_pri > 80 ? 80 : eyes_pri;
	if (kernel_thread_start(eyes_listen, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

#else /* DEVELOPMENT || DEBUG */

void vayu_eyes_start(void);

void
vayu_eyes_start(void)
{
}

#endif /* DEVELOPMENT || DEBUG */
