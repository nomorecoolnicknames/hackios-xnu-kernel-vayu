/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * The host's test of the vayu_fbstream protocol (vayu_fbstream.h): the header's bytes, the client's line, the
 * BGRA8888 shrinker, and the encoder and decoder of the row-delta + RGB565 RLE payload -- bit for bit, against
 * images built here (solid, gradient, sparse "UI" changes, identical frames, keyframes, one-pixel frames), then
 * against buffers that are too small, payloads that were cut short, and 20 000 rounds of corruption.
 *
 *   gcc -Wall -Wextra -Werror -O2 -I out out/test_f32_fbstream.c -o /tmp/test_f32_fbstream
 *   /tmp/test_f32_fbstream
 *
 * Everything is deterministic (an xorshift64* here, not rand()), so a failure is a failure again.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vayu_fbstream.h"

static unsigned long checks, failures;

#define CHECK(cond) do { \
	checks++; \
	if (!(cond)) { \
		failures++; \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
	} \
} while (0)

#define CHECK_MSG(cond, ...) do { \
	checks++; \
	if (!(cond)) { \
		failures++; \
		fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
		fprintf(stderr, __VA_ARGS__); \
		fputc('\n', stderr); \
	} \
} while (0)

/* ---- xorshift64*, so that the fuzz is the same fuzz every run --------------------------------- */

static uint64_t rng_state = 0x9e3779b97f4a7c15ull;

static uint64_t
rng_next(void)
{
	uint64_t x = rng_state;

	x ^= x >> 12;
	x ^= x << 25;
	x ^= x >> 27;
	rng_state = x;
	return x * 0x2545f4914f6cdd1dull;
}

static uint32_t
rng_below(uint32_t n)
{
	return n == 0 ? 0 : (uint32_t)(rng_next() % n);
}

/* ---- images the tests build ------------------------------------------------------------------- */

/* a solid frame */
static void
img_solid(uint16_t *px, uint32_t w, uint32_t h, uint16_t v)
{
	for (size_t i = 0; i < (size_t)w * h; i++) {
		px[i] = v;
	}
}

/* a gradient, the worst case for the delta and the RLE both: no two neighbours alike */
static void
img_gradient(uint16_t *px, uint32_t w, uint32_t h, uint32_t seed)
{
	for (uint32_t y = 0; y < h; y++) {
		for (uint32_t x = 0; x < w; x++) {
			px[(size_t)y * w + x] = (uint16_t)(((x * 3u + y * 5u + seed) & 0x1f) |
			    ((((x + seed) * 7u + y * 3u) & 0x3f) << 5) | ((((y + seed) * 11u + x) & 0x1f) << 11));
		}
	}
}

/* what the phone's screen looks like: a status bar, a few lines of text, one thing that moves */
static void
img_ui(uint16_t *px, uint32_t w, uint32_t h, uint32_t frame)
{
	uint16_t bg = 0xffff, ink = 0x0000, accent = 0x07e0;

	img_solid(px, w, h, bg);
	for (uint32_t y = 0; y < h / 16 && y < h; y++) {
		for (uint32_t x = 0; x < w; x++) {
			px[(size_t)y * w + x] = 0x8410;
		}
	}
	for (uint32_t line = 0; line < 6; line++) {
		uint32_t ty = h / 8 + line * (h / 16 + 1);

		if (ty + 2 >= h) {
			break;
		}
		for (uint32_t x = w / 16; x < w - w / 16; x += 4) {
			for (uint32_t d = 0; d < 2; d++) {
				px[(size_t)(ty + d) * w + x] = ink;
				if (x + 1 < w) {
					px[(size_t)(ty + d) * w + x + 1] = ink;
				}
			}
		}
	}
	/* a bar that moves: a few rows of the frame, different every time */
	{
		uint32_t by = (frame * 3) % (h - 4);

		for (uint32_t y = by; y < by + 4 && y < h; y++) {
			for (uint32_t x = w / 8; x < w - w / 8; x++) {
				px[(size_t)y * w + x] = accent;
			}
		}
	}
}

/* ---- 1. the header --------------------------------------------------------------------------- */

static void
test_header_bytes(void)
{
	uint8_t wire[VAYU_FBS_HDR_SIZE];
	struct vayu_fbs_hdr h, back;

	memset(&h, 0, sizeof(h));
	h.magic = VAYU_FBS_MAGIC;
	h.seq = 0x11223344u;
	h.ts_ms = 0xa1b2c3d4u;
	h.width = 0x1234u;
	h.height = 0x5678u;
	h.fmt = VAYU_FBS_FMT_RGB565_ROWRLE;
	h.flags = VAYU_FBS_FLAG_KEYFRAME;
	h.reserved = 0x9abcu;
	h.payload_len = 0xdeadbeefu;
	vayu_fbs_hdr_write(wire, &h);

	CHECK(sizeof(struct vayu_fbs_hdr) == VAYU_FBS_HDR_SIZE);
	CHECK(sizeof(h) == 24);
	/* "VSF1" as bytes, then every field little-endian */
	CHECK(wire[0] == 0x56 && wire[1] == 0x53 && wire[2] == 0x46 && wire[3] == 0x31);
	CHECK(wire[4] == 0x44 && wire[5] == 0x33 && wire[6] == 0x22 && wire[7] == 0x11);
	CHECK(wire[8] == 0xd4 && wire[9] == 0xc3 && wire[10] == 0xb2 && wire[11] == 0xa1);
	CHECK(wire[12] == 0x34 && wire[13] == 0x12);
	CHECK(wire[14] == 0x78 && wire[15] == 0x56);
	CHECK(wire[16] == 1);
	CHECK(wire[17] == VAYU_FBS_FLAG_KEYFRAME);
	CHECK(wire[18] == 0xbc && wire[19] == 0x9a);
	CHECK(wire[20] == 0xef && wire[21] == 0xbe && wire[22] == 0xad && wire[23] == 0xde);

	CHECK(vayu_fbs_hdr_read(wire, &back) == 0);
	CHECK(back.magic == h.magic && back.seq == h.seq && back.ts_ms == h.ts_ms);
	CHECK(back.width == h.width && back.height == h.height && back.fmt == h.fmt && back.flags == h.flags);
	CHECK(back.reserved == h.reserved && back.payload_len == h.payload_len);

	wire[0] ^= 0xff;
	CHECK(vayu_fbs_hdr_read(wire, &back) == -1);
	CHECK(back.magic != VAYU_FBS_MAGIC);
	CHECK(VAYU_FBS_MAGIC == 0x31465356u);
}

/* ---- 2. the client's line -------------------------------------------------------------------- */

static void
test_parse_req(void)
{
	uint32_t div = 0, fps = 0;
	static const struct {
		const char *line;
		uint32_t div, fps;
		int found;
	} cases[] = {
		{ NULL, VAYU_FBS_DIV_DEFAULT, VAYU_FBS_FPS_DEFAULT, 0 },
		{ "", VAYU_FBS_DIV_DEFAULT, VAYU_FBS_FPS_DEFAULT, 0 },
		{ "\n", VAYU_FBS_DIV_DEFAULT, VAYU_FBS_FPS_DEFAULT, 0 },
		{ "\r\n", VAYU_FBS_DIV_DEFAULT, VAYU_FBS_FPS_DEFAULT, 0 },
		{ "div=3 fps=30\n", 3, 30, 2 },
		{ "div=2 fps=60\r\n", 2, 60, 2 },
		{ "div=8 fps=1", 8, 1, 2 },
		{ "fps=15 div=4\n", 4, 15, 2 },
		{ "  div = 5   fps = 24  \n", 5, 24, 2 },
		{ "div=1 fps=30\n", VAYU_FBS_DIV_MIN, 30, 2 },          /* clamped up */
		{ "div=0 fps=0\n", VAYU_FBS_DIV_MIN, VAYU_FBS_FPS_MIN, 2 },
		{ "div=99 fps=999\n", VAYU_FBS_DIV_MAX, VAYU_FBS_FPS_MAX, 2 },
		{ "div=999999999999\n", VAYU_FBS_DIV_MAX, VAYU_FBS_FPS_DEFAULT, 1 },
		{ "div=\n", VAYU_FBS_DIV_DEFAULT, VAYU_FBS_FPS_DEFAULT, 0 },
		{ "div=abc\n", VAYU_FBS_DIV_DEFAULT, VAYU_FBS_FPS_DEFAULT, 0 },
		{ "div=4\n", 4, VAYU_FBS_FPS_DEFAULT, 1 },
		{ "fps=7\n", VAYU_FBS_DIV_DEFAULT, 7, 1 },
		{ "hello\n", VAYU_FBS_DIV_DEFAULT, VAYU_FBS_FPS_DEFAULT, 0 },
		{ "div\n", VAYU_FBS_DIV_DEFAULT, VAYU_FBS_FPS_DEFAULT, 0 },
		{ "=5\n", VAYU_FBS_DIV_DEFAULT, VAYU_FBS_FPS_DEFAULT, 0 },
		{ "div=3 fps=30 junk more\n", 3, 30, 2 },
		{ "div=3, fps=30\n", 3, 30, 2 },
		{ "div=3\tfps=30\n", 3, 30, 2 },
		{ "div=8fps=1", 8, VAYU_FBS_FPS_DEFAULT, 1 },            /* (one word: the value ends the parse) */
		{ "fps=30 fps=45\n", VAYU_FBS_DIV_DEFAULT, 45, 2 },      /* (the last one wins) */
		{ "div=-4 fps=30\n", VAYU_FBS_DIV_DEFAULT, 30, 1 },      /* (a sign is not a digit) */
	};

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		int found;

		div = 0xffffffffu;
		fps = 0xffffffffu;
		found = vayu_fbs_parse_req(cases[i].line, &div, &fps);
		CHECK_MSG(div == cases[i].div, "line %zu: div %u, wanted %u", i, div, cases[i].div);
		CHECK_MSG(fps == cases[i].fps, "line %zu: fps %u, wanted %u", i, fps, cases[i].fps);
		CHECK_MSG(found == cases[i].found, "line %zu: found %d, wanted %d", i, found, cases[i].found);
	}
	/* NULL outputs are not a crash: a caller that only wants one of the two */
	CHECK(vayu_fbs_parse_req("div=5 fps=20\n", NULL, NULL) == 2);
	CHECK(vayu_fbs_parse_req("div=5\n", &div, NULL) == 1 && div == 5);
	CHECK(vayu_fbs_parse_req("fps=20\n", NULL, &fps) == 1 && fps == 20);
}

/* ---- 3. the shrinker ------------------------------------------------------------------------- */

static void
test_downsample(void)
{
	enum { SW = 24, SH = 16, RB = SW * 4 + 8 };
	static uint8_t bgra[RB * SH];
	uint16_t dst[SW * SH];
	uint32_t ow = 0, oh = 0, div;

	/* each pixel of the source knows where it is: B = x * 8, G = y * 8, R = 0x80 + x + y */
	for (uint32_t y = 0; y < SH; y++) {
		for (uint32_t x = 0; x < SW; x++) {
			uint8_t *p = bgra + (size_t)y * RB + (size_t)x * 4;

			p[0] = (uint8_t)(x * 8);
			p[1] = (uint8_t)(y * 8);
			p[2] = (uint8_t)(0x80 + ((x + y) & 0x3f));
			p[3] = 0xff;
		}
	}
	for (div = VAYU_FBS_DIV_MIN; div <= VAYU_FBS_DIV_MAX; div++) {
		uint32_t w = SW / div, h = SH / div, off = div / 2;

		memset(dst, 0xa5, sizeof(dst));
		CHECK(vayu_fbs_downsample_rgb565(bgra, SW, SH, RB, div, dst, &ow, &oh) == 0);
		CHECK(ow == w && oh == h);
		for (uint32_t y = 0; y < h; y++) {
			for (uint32_t x = 0; x < w; x++) {
				uint32_t sx = x * div + off, sy = y * div + off;
				uint32_t b = sx * 8, g = sy * 8, r = 0x80 + ((sx + sy) & 0x3f);
				uint16_t want = (uint16_t)((b >> 3) | ((g >> 2) << 5) | ((r >> 3) << 11));

				CHECK_MSG(dst[(size_t)y * w + x] == want, "div %u at %u,%u: %04x, wanted %04x", div, x, y,
				    dst[(size_t)y * w + x], want);
				/* (one sample a block, at its middle: the other three corners must not matter) */
				if (dst[(size_t)y * w + x] != want) {
					return;
				}
			}
		}
		/* what was past w * h in dst is untouched: the shrinker writes exactly its output */
		CHECK(dst[(size_t)w * h] == 0xa5a5);
	}
	/* the exact RGB565 of a single pixel, all three channels of it */
	{
		uint8_t one[4] = { 0x00, 0x00, 0x00, 0xff };
		uint16_t out = 0xffff;

		CHECK(vayu_fbs_downsample_rgb565(one, 1, 1, 4, 1, &out, &ow, &oh) == 0 && ow == 1 && oh == 1);
		CHECK(out == 0x0000);
		one[0] = 0xff;                                  /* blue: the low five bits */
		CHECK(vayu_fbs_downsample_rgb565(one, 1, 1, 4, 1, &out, &ow, &oh) == 0 && out == 0x001f);
		one[0] = 0; one[1] = 0xff;                      /* green: the middle six */
		CHECK(vayu_fbs_downsample_rgb565(one, 1, 1, 4, 1, &out, &ow, &oh) == 0 && out == 0x07e0);
		one[1] = 0; one[2] = 0xff;                      /* red: the top five */
		CHECK(vayu_fbs_downsample_rgb565(one, 1, 1, 4, 1, &out, &ow, &oh) == 0 && out == 0xf800);
		one[2] = 0;
		CHECK(vayu_fbs_downsample_rgb565(one, 1, 1, 4, 2, &out, &ow, &oh) == -1);   /* (1 / 2 is no frame) */
	}
	/* arguments that cannot be one */
	CHECK(vayu_fbs_downsample_rgb565(NULL, SW, SH, RB, 3, dst, &ow, &oh) == -1);
	CHECK(vayu_fbs_downsample_rgb565(bgra, SW, SH, RB, 3, NULL, &ow, &oh) == -1);
	CHECK(vayu_fbs_downsample_rgb565(bgra, SW, SH, RB, 3, dst, NULL, &oh) == -1);
	CHECK(vayu_fbs_downsample_rgb565(bgra, SW, SH, RB, 3, dst, &ow, NULL) == -1);
	CHECK(vayu_fbs_downsample_rgb565(bgra, 0, SH, RB, 3, dst, &ow, &oh) == -1);
	CHECK(vayu_fbs_downsample_rgb565(bgra, SW, SH, RB, 0, dst, &ow, &oh) == -1);
	CHECK(vayu_fbs_downsample_rgb565(bgra, SW, SH, SW * 4 - 4, 3, dst, &ow, &oh) == -1);   /* (a short row) */
}

/* ---- 4. encode and decode, bit for bit -------------------------------------------------------- */

/*
 * An encoder buffer with canaries either side of it, so that "never writes past out_cap" is checked by looking,
 * not by trusting.
 */
#define CANARY_BYTES 64
#define CANARY_BYTE  0x5a

typedef struct {
	uint8_t *base;
	uint8_t *buf;
	size_t cap;
} enc_buf;

static void
enc_buf_init(enc_buf *e, size_t cap)
{
	e->base = malloc(cap + 2 * CANARY_BYTES);
	e->buf = e->base + CANARY_BYTES;
	e->cap = cap;
	memset(e->base, CANARY_BYTE, cap + 2 * CANARY_BYTES);
}

static int
enc_buf_canaries_ok(const enc_buf *e)
{
	for (size_t i = 0; i < CANARY_BYTES; i++) {
		if (e->base[i] != CANARY_BYTE || e->base[CANARY_BYTES + e->cap + i] != CANARY_BYTE) {
			return 0;
		}
	}
	return 1;
}

static void
enc_buf_free(enc_buf *e)
{
	free(e->base);
	e->base = NULL;
	e->buf = NULL;
	e->cap = 0;
}

/* decode into a frame with canaries either side, and check them */
#define FRAME_GUARD 16

static uint16_t *
frame_new(uint32_t w, uint32_t h)
{
	uint16_t *p = malloc(((size_t)w * h + 2 * FRAME_GUARD) * sizeof(uint16_t));

	memset(p, 0x5a, ((size_t)w * h + 2 * FRAME_GUARD) * sizeof(uint16_t));
	return p;
}

static uint16_t *
frame_px(uint16_t *allocated)
{
	return allocated + FRAME_GUARD;
}

static int
frame_canaries_ok(const uint16_t *allocated, uint32_t w, uint32_t h)
{
	for (size_t i = 0; i < FRAME_GUARD; i++) {
		if (allocated[i] != 0x5a5a || allocated[FRAME_GUARD + (size_t)w * h + i] != 0x5a5a) {
			return 0;
		}
	}
	return 1;
}

/*
 * Every prefix of a payload must be refused -- but a keyframe is 100 KB and a decode of it is O(pixels), so a
 * payload longer than a few KB is cut at its start, at its end, and 4096 places of the middle (a stride that
 * shrinks as the payload grows): every byte of a small payload, and every kind of cut of a big one.
 */
static void
check_truncations(const uint8_t *payload, size_t len, uint8_t flags, uint32_t w, uint32_t h, uint16_t *frame,
    const char *what)
{
	size_t step = len <= 4096 ? 1 : (len / 4096) + 1;

	for (size_t cut = 0; cut < len; cut++) {
		int rc;

		/* the end of the payload, byte by byte, and every step through the rest */
		if (cut > 4096 && cut + 64 < len && (cut % step) != 0) {
			continue;
		}
		rc = vayu_fbs_decode_frame(payload, cut, flags, w, h, frame);
		CHECK_MSG(rc < 0, "%s: %zu of %zu bytes decoded as a frame", what, cut, len);
		if (rc >= 0) {
			return;
		}
	}
	if (len != 0) {
		CHECK_MSG(vayu_fbs_decode_frame(payload, len - 1, flags, w, h, frame) < 0, "%s: one byte short decoded",
		    what);
	}
}

/*
 * One image pair through the codec: a keyframe of prev (when prev is not NULL the client already has it), then the
 * delta to cur. Checks the flags, the roundtrip of both, the canaries, the UNCHANGED frame when the two are equal,
 * and that every truncation of the payload is refused.
 */
static void
roundtrip(const uint16_t *cur, const uint16_t *prev, uint32_t w, uint32_t h, const char *what)
{
	size_t cap = (size_t)w * h * 2 + (size_t)h * 2 + (size_t)h * ((w + 127) / 128) + 64;
	enc_buf e;
	uint8_t flags = 0xff;
	size_t len;
	uint16_t *frame = frame_new(w, h);
	uint16_t *expect = frame_new(w, h);

	enc_buf_init(&e, cap);
	len = vayu_fbs_encode_frame(cur, prev, w, h, 1, e.buf, e.cap, &flags);
	CHECK_MSG(len != (size_t)-1, "%s: a keyframe did not fit in %zu bytes", what, cap);
	CHECK_MSG((flags & VAYU_FBS_FLAG_KEYFRAME) != 0, "%s: no keyframe flag", what);
	CHECK_MSG((flags & VAYU_FBS_FLAG_UNCHANGED) == 0, "%s: a keyframe cannot be unchanged", what);
	memset(frame_px(frame), 0, (size_t)w * h * 2);
	CHECK_MSG(vayu_fbs_decode_frame(e.buf, len, flags, w, h, frame_px(frame)) == 0, "%s: the keyframe did not "
	    "decode", what);
	CHECK_MSG(memcmp(frame_px(frame), cur, (size_t)w * h * 2) == 0, "%s: the keyframe is not bit for bit the "
	    "frame", what);
	CHECK_MSG(frame_canaries_ok(frame, w, h), "%s: the decoder wrote outside the frame", what);

	/* every prefix of the payload is refused */
	check_truncations(e.buf, len, flags, w, h, frame_px(frame), what);

	/* the delta: prev is what the client has, cur is the new screen */
	len = vayu_fbs_encode_frame(cur, prev, w, h, 0, e.buf, e.cap, &flags);
	CHECK_MSG(len != (size_t)-1, "%s: the delta did not fit in %zu bytes", what, cap);
	if (prev != NULL && memcmp(cur, prev, (size_t)w * h * 2) == 0) {
		CHECK_MSG(len == 0, "%s: an identical frame is %zu bytes, not 0", what, len);
		CHECK_MSG(flags == VAYU_FBS_FLAG_UNCHANGED, "%s: an identical frame is flags %02x", what, flags);
	} else {
		CHECK_MSG(len > 0, "%s: a changed frame is 0 bytes", what);
		CHECK_MSG((flags & VAYU_FBS_FLAG_KEYFRAME) == 0, "%s: a delta says keyframe", what);
		CHECK_MSG((flags & VAYU_FBS_FLAG_UNCHANGED) == 0, "%s: a delta says unchanged", what);
	}
	/* decode the delta on top of prev: the client's frame is cur, exactly */
	if (prev != NULL) {
		memcpy(frame_px(frame), prev, (size_t)w * h * 2);
	} else {
		memset(frame_px(frame), 0, (size_t)w * h * 2);
	}
	CHECK_MSG(vayu_fbs_decode_frame(e.buf, len, flags, w, h, frame_px(frame)) == 0, "%s: the delta did not "
	    "decode", what);
	CHECK_MSG(memcmp(frame_px(frame), cur, (size_t)w * h * 2) == 0, "%s: the delta is not bit for bit the frame",
	    what);
	CHECK_MSG(frame_canaries_ok(frame, w, h), "%s: the decoder wrote outside the frame", what);

	/* a delta's prefixes are refused too, except the whole of an UNCHANGED frame (0 bytes is the whole of it) */
	check_truncations(e.buf, len, flags, w, h, frame_px(frame), what);

	/* out_cap: every cap short of the payload is (size_t)-1 and writes nothing past itself */
	for (size_t shortcap = 0; shortcap < len; shortcap++) {
		size_t rc;

		memset(e.base, CANARY_BYTE, e.cap + 2 * CANARY_BYTES);
		rc = vayu_fbs_encode_frame(cur, prev, w, h, 0, e.buf, shortcap, &flags);
		CHECK_MSG(rc == (size_t)-1, "%s: a cap of %zu of %zu took the payload", what, shortcap, len);
		CHECK_MSG(enc_buf_canaries_ok(&e), "%s: out_cap %zu: the encoder wrote past its buffer", what, shortcap);
		if (shortcap > 4096) {
			break;          /* (the walk is by byte, and a keyframe can be long: the start is what matters) */
		}
	}
	/*
	 * ... and the exact cap is enough. (An UNCHANGED frame is the one case where the payload is 0 bytes and the
	 * buffer still has to hold the row ops the encoder writes before it knows they were all skipped: h bytes,
	 * which every caller sizes for.)
	 */
	if (len != 0) {
		size_t rc;

		memset(e.base, CANARY_BYTE, e.cap + 2 * CANARY_BYTES);
		rc = vayu_fbs_encode_frame(cur, prev, w, h, 0, e.buf, len, &flags);
		CHECK_MSG(rc == len, "%s: a cap of exactly %zu bytes gave %zu", what, len, rc);
	} else {
		size_t rc;

		memset(e.base, CANARY_BYTE, e.cap + 2 * CANARY_BYTES);
		rc = vayu_fbs_encode_frame(cur, prev, w, h, 0, e.buf, h, &flags);
		CHECK_MSG(rc == 0 && flags == VAYU_FBS_FLAG_UNCHANGED, "%s: a cap of exactly h bytes gave %zu", what, rc);
		CHECK_MSG(enc_buf_canaries_ok(&e), "%s: the unchanged frame wrote past h bytes", what);
	}

	/* the encoded keyframe with the wrong flags is refused, not misread */
	if (len != 0) {
		CHECK_MSG(vayu_fbs_decode_frame(e.buf, len, (uint8_t)(flags | VAYU_FBS_FLAG_UNCHANGED), w, h,
		    frame_px(frame)) < 0, "%s: an UNCHANGED frame with a payload decoded", what);
	}

	free(expect);
	free(frame);
	enc_buf_free(&e);
}

static void
test_codec(void)
{
	enum { W = 97, H = 61 };                /* (odd, and not a multiple of anything) */
	uint16_t *a = malloc((size_t)W * H * sizeof(uint16_t));
	uint16_t *b = malloc((size_t)W * H * sizeof(uint16_t));
	uint16_t *one = malloc(sizeof(uint16_t));
	char what[96];

	CHECK(a != NULL && b != NULL && one != NULL);
	if (a == NULL || b == NULL || one == NULL) {
		return;
	}

	/* 1x1 */
	one[0] = 0x1234;
	roundtrip(one, NULL, 1, 1, "1x1 keyframe");
	roundtrip(one, one, 1, 1, "1x1 identical");
	one[0] = 0x1235;
	roundtrip(one, (const uint16_t[]){ 0x1234 }, 1, 1, "1x1 delta");

	/* one row, one column */
	{
		uint16_t row[128], col[128];

		for (int i = 0; i < 128; i++) {
			row[i] = (uint16_t)(i * 0x0101);
			col[i] = (uint16_t)(0xffff - i);
		}
		roundtrip(row, NULL, 128, 1, "a row");
		roundtrip(col, row, 1, 128, "a column");
		roundtrip(row, row, 128, 1, "a row unchanged");
		/* a row of one value: one token, three bytes */
		for (int i = 0; i < 128; i++) {
			row[i] = 0x07e0;
		}
		roundtrip(row, NULL, 128, 1, "a row of one colour");
	}

	/* solid, keyframe and delta */
	img_solid(a, W, H, 0xffff);
	roundtrip(a, NULL, W, H, "solid keyframe");
	roundtrip(a, a, W, H, "solid identical");
	img_solid(b, W, H, 0x0000);
	roundtrip(b, a, W, H, "solid to solid");

	/* gradient: the worst case for the delta */
	img_gradient(a, W, H, 1);
	roundtrip(a, NULL, W, H, "gradient keyframe");
	img_gradient(b, W, H, 2);
	roundtrip(b, a, W, H, "gradient to gradient");

	/* what a screen does: text stays, one bar moves */
	for (uint32_t f = 0; f < 8; f++) {
		img_ui(a, W, H, f);
		img_ui(b, W, H, f + 1);
		snprintf(what, sizeof(what), "UI frame %u", f);
		roundtrip(a, NULL, W, H, what);
		roundtrip(a, a, W, H, what);
		roundtrip(b, a, W, H, what);
	}

	/* one row changed in a frame that is otherwise identical: 1 + 1 + a token, at most a few hundred bytes */
	img_ui(a, W, H, 3);
	memcpy(b, a, (size_t)W * H * sizeof(uint16_t));
	for (uint32_t x = 0; x < W; x++) {
		b[(size_t)(H / 2) * W + x] = (uint16_t)(b[(size_t)(H / 2) * W + x] ^ 0x0821);
	}
	roundtrip(b, a, W, H, "one row changed");
	CHECK(vayu_fbs_encode_frame(b, a, W, H, 0, (uint8_t[64 * 1024]){ 0 }, 64 * 1024, NULL) < 600);

	/* a frame of many runs: 128-pixel repeats, the ends of both token kinds */
	{
		uint16_t runs[300];

		for (int i = 0; i < 300; i++) {
			runs[i] = (uint16_t)((i / 128) * 0x1111 + (i & 1));
		}
		roundtrip(runs, NULL, 300, 1, "runs of 128");
		for (int i = 0; i < 300; i++) {
			runs[i] = (uint16_t)((i / 2) & 0x0f0f);
		}
		roundtrip(runs, NULL, 300, 1, "runs of 2");
	}

	/* a keyframe that is all noise must still fit the worst case the caller sizes its buffer by */
	{
		size_t worst = (size_t)W * H * 2 + (size_t)H + (size_t)H * ((W + 127) / 128) + 16;
		enc_buf e;
		uint8_t flags = 0;

		for (size_t i = 0; i < (size_t)W * H; i++) {
			a[i] = (uint16_t)rng_next();
		}
		enc_buf_init(&e, worst);
		CHECK(vayu_fbs_encode_frame(a, NULL, W, H, 1, e.buf, e.cap, &flags) != (size_t)-1);
		CHECK(enc_buf_canaries_ok(&e));
		enc_buf_free(&e);
	}

	free(one);
	free(b);
	free(a);
}

/* ---- 5. arguments the codec must refuse ------------------------------------------------------ */

static void
test_codec_args(void)
{
	uint16_t px[4] = { 1, 2, 3, 4 };
	uint8_t buf[64];
	uint8_t flags = 0;

	CHECK(vayu_fbs_encode_frame(NULL, NULL, 2, 2, 1, buf, sizeof(buf), &flags) == (size_t)-1);
	CHECK(vayu_fbs_encode_frame(px, NULL, 2, 2, 1, NULL, sizeof(buf), &flags) == (size_t)-1);
	CHECK(vayu_fbs_encode_frame(px, NULL, 0, 2, 1, buf, sizeof(buf), &flags) == (size_t)-1);
	CHECK(vayu_fbs_encode_frame(px, NULL, 2, 0, 1, buf, sizeof(buf), &flags) == (size_t)-1);
	/* a NULL flags_out is a caller that does not want them */
	CHECK(vayu_fbs_encode_frame(px, NULL, 2, 2, 1, buf, sizeof(buf), NULL) > 0);
	/* an empty buffer is (size_t)-1, not a crash */
	CHECK(vayu_fbs_encode_frame(px, NULL, 2, 2, 1, buf, 0, &flags) == (size_t)-1);

	CHECK(vayu_fbs_decode_frame(NULL, 0, 0, 2, 2, NULL) == -1);
	CHECK(vayu_fbs_decode_frame(NULL, 4, 0, 2, 2, px) == -1);
	CHECK(vayu_fbs_decode_frame(buf, 0, 0, 0, 2, px) == -1);
	CHECK(vayu_fbs_decode_frame(buf, 0, 0, 2, 0, px) == -1);
	/* UNCHANGED with nothing is the only UNCHANGED that decodes */
	CHECK(vayu_fbs_decode_frame(NULL, 0, VAYU_FBS_FLAG_UNCHANGED, 2, 2, px) == 0);
	CHECK(vayu_fbs_decode_frame(buf, 1, VAYU_FBS_FLAG_UNCHANGED, 2, 2, px) == -1);
	/* a row op that is neither skip nor data */
	buf[0] = 0x42;
	CHECK(vayu_fbs_decode_frame(buf, 1, 0, 2, 2, px) == -2);
	/* a token that runs past the row */
	buf[0] = VAYU_FBS_ROW_DATA;
	buf[1] = (uint8_t)(VAYU_FBS_RUN_REPEAT | 3);   /* 4 pixels of a row of 2 */
	buf[2] = 0x00;
	buf[3] = 0x00;
	CHECK(vayu_fbs_decode_frame(buf, 4, 0, 2, 2, px) == -3);
	/* a payload with bytes left over */
	memset(buf, 0, sizeof(buf));
	buf[0] = VAYU_FBS_ROW_DATA;
	buf[1] = 1;                                     /* 2 literal pixels: fills a 2-pixel row */
	CHECK(vayu_fbs_decode_frame(buf, 6, 0, 2, 1, px) == 0);
	buf[6] = 0;
	CHECK(vayu_fbs_decode_frame(buf, 7, 0, 2, 1, px) == -4);
}

/* ---- 6. the fuzz: 20 000 rounds of corrupted payloads ----------------------------------------- */

static void
test_fuzz(void)
{
	enum { MAXW = 40, MAXH = 30 };
	uint16_t *cur = malloc((size_t)MAXW * MAXH * sizeof(uint16_t));
	uint16_t *prev = malloc((size_t)MAXW * MAXH * sizeof(uint16_t));
	uint16_t *frame = NULL;
	uint8_t *payload = malloc(MAXW * MAXH * 2 + 4096);
	size_t payload_cap = MAXW * MAXH * 2 + 4096;
	unsigned long rounds = 0, accepted = 0, refused = 0;
	uint32_t w = 1, h = 1;
	size_t have = 0;
	uint8_t flags = 0;

	CHECK(cur != NULL && prev != NULL && payload != NULL);
	if (cur == NULL || prev == NULL || payload == NULL) {
		return;
	}
	for (unsigned round = 0; round < 20000; round++) {
		/* every so often, a new frame to corrupt: a keyframe or a delta of a small image */
		if (round % 37 == 0) {
			w = 1 + rng_below(MAXW);
			h = 1 + rng_below(MAXH);
			if (frame != NULL) {
				free(frame);
			}
			frame = frame_new(w, h);
			for (size_t i = 0; i < (size_t)w * h; i++) {
				/* runs, literals and noise, all three in one image */
				uint32_t kind = rng_below(4);

				cur[i] = kind == 0 ? 0xffff : kind == 1 ? (uint16_t)rng_next() :
				    (uint16_t)((i / 3) & 0x1f1f);
			}
			for (size_t i = 0; i < (size_t)w * h; i++) {
				prev[i] = rng_below(3) == 0 ? cur[i] : (uint16_t)rng_next();
			}
			have = vayu_fbs_encode_frame(cur, rng_below(2) ? prev : NULL, w, h, (int)rng_below(2), payload,
			    payload_cap, &flags);
			if (have == (size_t)-1) {
				have = 0;
			}
		}
		if (frame == NULL || have == 0) {
			continue;
		}
		/* a copy, then one to four bytes of damage somewhere in it */
		{
			uint8_t *bad = malloc(have);
			size_t len = have;
			unsigned hurt = 1 + (unsigned)rng_below(4);

			if (bad == NULL) {
				break;
			}
			memcpy(bad, payload, have);
			for (unsigned k = 0; k < hurt; k++) {
				switch (rng_below(4)) {
				case 0:                                 /* a byte flipped */
					bad[rng_below((uint32_t)len)] ^= (uint8_t)(1u << rng_below(8));
					break;
				case 1:                                 /* a byte set to something */
					bad[rng_below((uint32_t)len)] = (uint8_t)rng_next();
					break;
				case 2:                                 /* cut short */
					len = rng_below((uint32_t)len);
					break;
				default:                                /* a byte too many, if it fits */
					if (len + 1 < have) {
						memmove(bad + 1, bad, len);
						len++;
					}
					break;
				}
				if (len == 0) {
					break;
				}
			}
			{
				int rc = vayu_fbs_decode_frame(bad, len, flags, w, h, frame_px(frame));

				if (rc == 0) {
					accepted++;
				} else {
					refused++;
					CHECK_MSG(rc < 0, "round %u: rc %d", round, rc);
				}
			}
			CHECK_MSG(frame_canaries_ok(frame, w, h), "round %u: the decoder wrote outside the frame", round);
			free(bad);
			rounds++;
		}
		/* and now a payload that is nothing but noise, of every length there is */
		{
			size_t len = rng_below((uint32_t)payload_cap);
			uint8_t *noise = malloc(len == 0 ? 1 : len);

			if (noise == NULL) {
				break;
			}
			for (size_t i = 0; i < len; i++) {
				noise[i] = (uint8_t)rng_next();
			}
			(void)vayu_fbs_decode_frame(noise, len, (uint8_t)rng_next(), w, h, frame_px(frame));
			CHECK_MSG(frame_canaries_ok(frame, w, h), "round %u: noise wrote outside the frame", round);
			free(noise);
			rounds++;
		}
	}
	CHECK_MSG(rounds >= 20000, "only %lu rounds", rounds);
	printf("fuzz: %lu rounds, %lu payloads accepted as frames, %lu refused\n", rounds, accepted, refused);
	free(frame);
	free(payload);
	free(prev);
	free(cur);
}

/* ---- 7. a whole session: keyframes every 60, deltas between ---------------------------------- */

/*
 * What the phone sends to a 30 fps client for a screen that changes a little every frame, and what the client's
 * buffer holds at the end: the encoder of the kernel file and the decoder of the Python one, in a loop, with the
 * UNCHANGED frames (24 bytes, no payload) in it.
 */
static void
test_session(void)
{
	enum { W = 120, H = 200, FRAMES = 200 };
	uint16_t *cur = malloc((size_t)W * H * sizeof(uint16_t));
	uint16_t *prev = malloc((size_t)W * H * sizeof(uint16_t));
	uint16_t *client = malloc((size_t)W * H * sizeof(uint16_t));
	uint8_t *payload = malloc((size_t)W * H * 2 + 4096);
	size_t payload_cap = (size_t)W * H * 2 + 4096;
	size_t keyframe_bytes = 0, unchanged = 0, biggest = 0, total = 0;
	uint32_t seq;

	CHECK(cur != NULL && prev != NULL && client != NULL && payload != NULL);
	if (cur == NULL || prev == NULL || client == NULL || payload == NULL) {
		return;
	}
	memset(prev, 0, (size_t)W * H * 2);
	memset(client, 0, (size_t)W * H * 2);
	for (seq = 0; seq < FRAMES; seq++) {
		uint8_t flags = 0;
		size_t len;

		/* the bar moves until frame 100, then the screen is still for the rest of the session */
		img_ui(cur, W, H, seq < 100 ? seq : 100);
		len = vayu_fbs_encode_frame(cur, seq == 0 ? NULL : prev, W, H,
		    (seq % VAYU_FBS_KEYFRAME_EVERY) == 0, payload, payload_cap, &flags);
		CHECK(len != (size_t)-1);
		if (len == (size_t)-1) {
			break;
		}
		total += len;
		if (len > biggest) {
			biggest = len;
		}
		if ((flags & VAYU_FBS_FLAG_UNCHANGED) != 0) {
			unchanged++;
			CHECK(len == 0);
		}
		if ((flags & VAYU_FBS_FLAG_KEYFRAME) != 0) {
			CHECK(seq % VAYU_FBS_KEYFRAME_EVERY == 0);
			if (seq == VAYU_FBS_KEYFRAME_EVERY || seq == 0) {
				keyframe_bytes = len;
			}
		}
		CHECK(vayu_fbs_decode_frame(payload, len, flags, W, H, client) == 0);
		CHECK(memcmp(client, cur, (size_t)W * H * 2) == 0);
		memcpy(prev, cur, (size_t)W * H * 2);
	}
	/*
	 * 120x200 of a screen: white background, a grey bar, "text" -- the RLE takes the flat runs down a long way, so
	 * a keyframe is a few KB rather than the 96000 bytes of raw RGB565, the still frames are 24 bytes on the wire
	 * (0 in the payload), and the deltas are smaller than a keyframe each.
	 */
	printf("session: %u frames, %lu bytes of payload, biggest %lu, %lu unchanged\n", FRAMES, (unsigned long)total,
	    (unsigned long)biggest, (unsigned long)unchanged);
	CHECK(keyframe_bytes > 1000 && keyframe_bytes < (size_t)W * H * 2);
	CHECK(biggest <= keyframe_bytes);
	CHECK(unchanged > FRAMES / 4);                  /* (frames 101..199 are the same screen) */
	CHECK(total < keyframe_bytes * (FRAMES / 2));   /* (the deltas are small next to the keyframes) */

	free(payload);
	free(client);
	free(prev);
	free(cur);
}

int
main(void)
{
	printf("test_f32_fbstream: the vayu_fbstream protocol\n");
	test_header_bytes();
	test_parse_req();
	test_downsample();
	test_codec();
	test_codec_args();
	test_session();
	test_fuzz();
	printf("%lu checks, %lu failures\n", checks, failures);
	if (failures != 0) {
		printf("FAIL\n");
		return 1;
	}
	printf("PASS\n");
	return 0;
}
