/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * The wire protocol of vayu_fbstream=1: the screen, shrunken, as binary frames over TCP 5144 on en2.
 *
 * This header is pure C11 with no XNU headers, so the 12377 kernel (bsd/dev/vayu_usbnet_ecm.c), the 8796 kernel
 * (the same file in the 8796 tree) and a Linux host test all include it as it is. It holds the whole of the
 * protocol: the 24-byte frame header, the row-delta + RGB565 RLE payload codec, the BGRA8888 shrinker and the one
 * line of client configuration. Everything else -- sockets, threads, the framebuffer -- is the caller's.
 *
 * A connection is one line from the client, then frames until either end goes away:
 *
 *   div=3 fps=30\n            (optional; absent, unreadable or late: div 3, fps 30 -- plain `nc` works)
 *   <24-byte header><payload_len bytes>   repeated, one after another, no padding, no separators
 *   ...
 *
 * The client's line is read with a 200 ms patience, so a host that says nothing is a client with the defaults,
 * not an error. div 2..8 (3 gives 360x800 from 1080x2400), fps 1..60 (30 is 576 KB/s of keyframes at the default
 * 1-in-60 and a few hundred bytes a frame otherwise). The kernel never prints a byte of this and never base64s
 * anything: the stream is binary on its own port, and the log on 5140 stays exactly the log.
 *
 * struct vayu_fbs_hdr, little-endian, 24 bytes, no padding:
 *
 *   offset  size  field
 *   0       4     magic        0x31465356, "VSF1" read as bytes 56 53 46 31
 *   4       4     seq          the frame's number, from 0, +1 a frame
 *   8       4     ts_ms        mach_absolute_time() in ms, truncated to 32 bits: the exact moment the panel was read
 *   12      2     width        pixels, after div
 *   14      2     height
 *   16      1     fmt          1: RGB565_ROWRLE (the only one so far)
 *   17      1     flags        bit 0 keyframe, bit 1 unchanged (payload_len is 0 then)
 *   18      2     reserved    0
 *   20      4     payload_len  bytes after the header
 *
 * The payload of fmt 1, h rows one after another, each row a byte and then its pixels until w of them are read:
 *
 *   0x00                  this row is exactly the row of the previous frame: keep it, nothing follows
 *   0x01 <tokens...>      w pixels of RGB565, little-endian, as
 *                           c & 0x80: (c & 0x7f) + 1 copies of the uint16 that follows      (1..128)
 *                           else:     (c & 0x7f) + 1 uint16s that follow, as they are       (1..128)
 *
 * A keyframe (flags bit 0) has no 0x00 rows: it stands alone. A frame in which every row was identical to the
 * previous one is not sent at all: flags bit 1 (unchanged) with payload_len 0, 24 bytes on the wire. The encoder
 * never writes past the buffer it was given -- it returns (size_t)-1 instead -- and the decoder never reads past
 * the payload it was given: it returns a negative number and leaves nothing half-written that it can avoid.
 *
 * A host's end is rb-k33/bin/fbstream2mp4.py (the same protocol from the other side: it decodes VSF1 into
 * rgb24 and pipes it to ffmpeg at the stream's own timestamps, so the video runs at 1.0x).
 *
 * In the tree this file is bsd/sys/vayu_fbstream.h, where vayu_usbnet_ecm.c's
 *   #include <sys/vayu_fbstream.h>
 * finds it in both trees (12377 and 8796). A host test builds against it directly:
 *   gcc -Wall -Wextra -Werror -O2 -I out out/test_f32_fbstream.c -o /tmp/test_f32_fbstream
 */
#ifndef _VAYU_FBSTREAM_H_
#define _VAYU_FBSTREAM_H_

#include <stddef.h>
#include <stdint.h>

#define VAYU_FBS_MAGIC              0x31465356u         /* "VSF1" */
#define VAYU_FBS_HDR_SIZE           24u
#define VAYU_FBS_FMT_RGB565_ROWRLE  1u

#define VAYU_FBS_FLAG_KEYFRAME      0x01u
#define VAYU_FBS_FLAG_UNCHANGED     0x02u

#define VAYU_FBS_ROW_SKIP           0x00u               /* (the row is the previous frame's row) */
#define VAYU_FBS_ROW_DATA           0x01u
#define VAYU_FBS_RUN_REPEAT         0x80u               /* (the token's top bit) */
#define VAYU_FBS_RUN_MAX            128u                /* (a token carries at most this many pixels) */

#define VAYU_FBS_DIV_MIN            2u
#define VAYU_FBS_DIV_MAX            8u
#define VAYU_FBS_DIV_DEFAULT        3u                  /* (1080x2400 -> 360x800) */
#define VAYU_FBS_FPS_MIN            1u
#define VAYU_FBS_FPS_MAX            60u
#define VAYU_FBS_FPS_DEFAULT        30u
#define VAYU_FBS_KEYFRAME_EVERY     60u                 /* (seq % 60 == 0: a keyframe every two seconds at 30) */
#define VAYU_FBS_CFG_MAX            64u                 /* (the client's line: "div=3 fps=30\n" and room to spare) */
#define VAYU_FBS_PAYLOAD_MAX        (4u * 1024u * 1024u) /* (a payload bigger than this is not a frame of ours) */

struct vayu_fbs_hdr {
	uint32_t magic;                 /* VAYU_FBS_MAGIC */
	uint32_t seq;                   /* 0, 1, 2 ... */
	uint32_t ts_ms;                 /* mach_absolute_time() in ms, low 32 bits */
	uint16_t width;                 /* pixels after the shrink */
	uint16_t height;
	uint8_t  fmt;                   /* VAYU_FBS_FMT_RGB565_ROWRLE */
	uint8_t  flags;                 /* KEYFRAME | UNCHANGED */
	uint16_t reserved;              /* 0 */
	uint32_t payload_len;           /* bytes after the header */
};

/*
 * 24 bytes, always: the fields sit where they do with no padding on any compiler that has the widths of C11 (and
 * the protocol is little-endian regardless, see vayu_fbs_hdr_write below). The kernel builds with clang: this is
 * a build-time error there, not a surprise on the phone.
 */
#if defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L)
_Static_assert(sizeof(struct vayu_fbs_hdr) == VAYU_FBS_HDR_SIZE, "struct vayu_fbs_hdr is 24 bytes on the wire");
#endif

/* ---- little-endian scalars ------------------------------------------------------------------- */

static inline void
vayu_fbs_put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static inline uint16_t
vayu_fbs_get16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8));
}

static inline void
vayu_fbs_put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline uint32_t
vayu_fbs_get32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* the header as it goes on the wire (24 bytes), and back; 0 from the read when the magic is not VSF1 */
static inline void
vayu_fbs_hdr_write(uint8_t out[VAYU_FBS_HDR_SIZE], const struct vayu_fbs_hdr *in)
{
	vayu_fbs_put32(out + 0, in->magic);
	vayu_fbs_put32(out + 4, in->seq);
	vayu_fbs_put32(out + 8, in->ts_ms);
	vayu_fbs_put16(out + 12, in->width);
	vayu_fbs_put16(out + 14, in->height);
	out[16] = in->fmt;
	out[17] = in->flags;
	vayu_fbs_put16(out + 18, in->reserved);
	vayu_fbs_put32(out + 20, in->payload_len);
}

static inline int
vayu_fbs_hdr_read(const uint8_t in[VAYU_FBS_HDR_SIZE], struct vayu_fbs_hdr *out)
{
	out->magic = vayu_fbs_get32(in + 0);
	out->seq = vayu_fbs_get32(in + 4);
	out->ts_ms = vayu_fbs_get32(in + 8);
	out->width = vayu_fbs_get16(in + 12);
	out->height = vayu_fbs_get16(in + 14);
	out->fmt = in[16];
	out->flags = in[17];
	out->reserved = vayu_fbs_get16(in + 18);
	out->payload_len = vayu_fbs_get32(in + 20);
	return out->magic == VAYU_FBS_MAGIC ? 0 : -1;
}

/* ---- the client's one line ------------------------------------------------------------------- */

/*
 * "div=3 fps=30\n" (in any order, spaces around '=' and between the two, "\r\n" or nothing at the end, unknown
 * words ignored) into div and fps, clamped: div 2..8, fps 1..60. A missing, empty, NULL or unreadable line gives
 * the defaults (3 and 30), so a client that just connects is a client with the defaults. Returns how many of the
 * two it understood (0..2); div_out and fps_out are always written.
 */
static inline int
vayu_fbs_parse_req(const char *line, uint32_t *div_out, uint32_t *fps_out)
{
	uint32_t div = VAYU_FBS_DIV_DEFAULT, fps = VAYU_FBS_FPS_DEFAULT;
	int found = 0;

	if (line != NULL) {
		const char *p = line;

		while (*p != 0) {
			while (*p == ' ' || *p == '\t' || *p == ',' || *p == ';' || *p == '\r' || *p == '\n') {
				p++;
			}
			if (*p == 0) {
				break;
			}
			/* a word: name, optional blanks, '=', optional blanks, digits */
			const char *name = p;
			size_t name_len = 0;
			int value = 0, digits = 0;

			while (*p != 0 && *p != '=' && *p != ' ' && *p != '\t' && *p != ',' && *p != ';' && *p != '\r' &&
			    *p != '\n') {
				p++;
				name_len++;
			}
			while (*p == ' ' || *p == '\t') {
				p++;
			}
			if (*p == '=') {
				p++;
				while (*p == ' ' || *p == '\t') {
					p++;
				}
				while (*p >= '0' && *p <= '9') {
					if (value < 100000) {
						value = value * 10 + (*p - '0');
					}
					digits++;
					p++;
				}
				if (digits != 0) {
					if (name_len == 3 && name[0] == 'd' && name[1] == 'i' && name[2] == 'v') {
						div = (uint32_t)value;
						found++;
					} else if (name_len == 3 && name[0] == 'f' && name[1] == 'p' && name[2] == 's') {
						fps = (uint32_t)value;
						found++;
					}
				}
			}
			/* (anything else -- a bare word, a name without a value -- is stepped over) */
			while (*p != 0 && *p != ' ' && *p != '\t' && *p != ',' && *p != ';' && *p != '\r' && *p != '\n') {
				p++;
			}
			if (p == name) {
				p++;            /* (a byte that is neither a name nor a delimiter is stepped over alone) */
			}
		}
	}
	div = div < VAYU_FBS_DIV_MIN ? VAYU_FBS_DIV_MIN : div > VAYU_FBS_DIV_MAX ? VAYU_FBS_DIV_MAX : div;
	fps = fps < VAYU_FBS_FPS_MIN ? VAYU_FBS_FPS_MIN : fps > VAYU_FBS_FPS_MAX ? VAYU_FBS_FPS_MAX : fps;
	if (div_out != NULL) {
		*div_out = div;
	}
	if (fps_out != NULL) {
		*fps_out = fps;
	}
	return found;
}

/* ---- BGRA8888 to RGB565, D x D blocks in one sample each -------------------------------------- */

/*
 * The panel's buffer -- what hakios_fb_scanned() names -- is BGRA8888 in memory order B, G, R, A, rowbytes to a
 * row. Each block of div x div pixels becomes one RGB565 pixel, taken at the block's middle: a single read a
 * pixel, no average, which is what makes this fast enough to run 30 times a second on a 1080x2400 panel
 * (shrinking is a line of the panel per line of the frame, and the rest of the block is never touched).
 *
 * Writes out_w = src_w / div by out_h = src_h / div RGB565 pixels (little-endian in memory on both of this tree's
 * machines, as the encoder expects) and returns 0; -1 for arguments that cannot be one.
 */
static inline int
vayu_fbs_downsample_rgb565(const uint8_t *bgra, uint32_t src_w, uint32_t src_h, uint32_t rowbytes, uint32_t div,
    uint16_t *dst_rgb565, uint32_t *out_w, uint32_t *out_h)
{
	uint32_t w, h, off, x, y;

	if (bgra == NULL || dst_rgb565 == NULL || out_w == NULL || out_h == NULL) {
		return -1;
	}
	if (src_w == 0 || src_h == 0 || div == 0) {
		return -1;
	}
	if ((uint64_t)rowbytes < (uint64_t)src_w * 4u) {
		return -1;
	}
	w = src_w / div;
	h = src_h / div;
	if (w == 0 || h == 0) {
		return -1;
	}
	off = div / 2;
	if ((((uintptr_t)bgra | (uintptr_t)rowbytes) & 3u) == 0u) {
		/* f35: single 32-bit load per pixel (3x fewer uncached/WC framebuffer reads on ARM64) */
		for (y = 0; y < h; y++) {
			const uint32_t *row32 = (const uint32_t *)(const void *)(bgra + (size_t)(y * div + off) * (size_t)rowbytes);
			uint16_t *dst = dst_rgb565 + (size_t)y * w;

			for (x = 0; x < w; x++) {
				uint32_t px = row32[(size_t)(x * div + off)];

				dst[x] = (uint16_t)(((px & 0xf8u) >> 3) | (((px >> 8) & 0xfcu) << 3) | (((px >> 16) & 0xf8u) << 8));
			}
		}
	} else {
		for (y = 0; y < h; y++) {
			const uint8_t *row = bgra + (size_t)(y * div + off) * (size_t)rowbytes;
			uint16_t *dst = dst_rgb565 + (size_t)y * w;

			for (x = 0; x < w; x++) {
				const uint8_t *p = row + (size_t)(x * div + off) * 4u;

				dst[x] = (uint16_t)((uint16_t)(p[0] >> 3) | ((uint16_t)(p[1] >> 2) << 5) | ((uint16_t)(p[2] >> 3) << 11));
			}
		}
	}
	*out_w = w;
	*out_h = h;
	return 0;
}

/* ---- row delta + RLE, the encoder ------------------------------------------------------------- */

/* two rows of w RGB565 pixels the same? (a byte compare, w * 2 of them: what the delta needs to know) */
static inline int
vayu_fbs_row_eq(const uint16_t *a, const uint16_t *b, uint32_t w)
{
	uint32_t i = 0;

	for (; i + 8 <= w; i += 8) {
		if (a[i] != b[i] || a[i + 1] != b[i + 1] || a[i + 2] != b[i + 2] || a[i + 3] != b[i + 3] ||
		    a[i + 4] != b[i + 4] || a[i + 5] != b[i + 5] || a[i + 6] != b[i + 6] || a[i + 7] != b[i + 7]) {
			return 0;
		}
	}
	for (; i < w; i++) {
		if (a[i] != b[i]) {
			return 0;
		}
	}
	return 1;
}

/*
 * cur (w by h, w * h pixels) against prev (the frame the client has, or NULL for none: then every row is written)
 * into out_buf, at most out_cap bytes. force_keyframe writes every row and sets KEYFRAME in *flags_out;
 * otherwise a row equal to prev's is one 0x00 byte, and a frame whose every row was equal is no payload at all,
 * *flags_out = UNCHANGED and a return of 0. Returns the payload's length, or (size_t)-1 if out_cap is too small:
 * out_buf is never written past out_cap, whatever it is.
 *
 * Worst case a row is 1 + 2 * w + (w + 127) / 128 bytes; a frame of w = 360, h = 800 that is all noise is 576 KB,
 * and a static screen 800 bytes (all rows skipped) or 0 (the UNCHANGED frame).
 */
static inline size_t
vayu_fbs_encode_frame(const uint16_t *cur, const uint16_t *prev, uint32_t w, uint32_t h, int force_keyframe,
    uint8_t *out_buf, size_t out_cap, uint8_t *flags_out)
{
	size_t o = 0;
	uint32_t skipped = 0, y;

	if (flags_out != NULL) {
		*flags_out = 0;
	}
	if (cur == NULL || out_buf == NULL || w == 0 || h == 0) {
		return (size_t)-1;
	}
	for (y = 0; y < h; y++) {
		const uint16_t *row = cur + (size_t)y * w;
		uint32_t x = 0;

		if (!force_keyframe && prev != NULL && vayu_fbs_row_eq(row, prev + (size_t)y * w, w)) {
			if (o + 1 > out_cap) {
				return (size_t)-1;
			}
			out_buf[o++] = (uint8_t)VAYU_FBS_ROW_SKIP;
			skipped++;
			continue;
		}
		if (o + 1 > out_cap) {
			return (size_t)-1;
		}
		out_buf[o++] = (uint8_t)VAYU_FBS_ROW_DATA;
		while (x < w) {
			uint32_t run = 1;

			while (x + run < w && run < VAYU_FBS_RUN_MAX && row[x + run] == row[x]) {
				run++;
			}
			if (run >= 2) {
				if (o + 3 > out_cap) {
					return (size_t)-1;
				}
				out_buf[o++] = (uint8_t)(VAYU_FBS_RUN_REPEAT | (run - 1));
				out_buf[o++] = (uint8_t)(row[x] & 0xffu);
				out_buf[o++] = (uint8_t)((row[x] >> 8) & 0xffu);
				x += run;
			} else {
				uint32_t start = x, n = 0;

				/* a literal run: up to 128 pixels, stopping where a repeat would pay */
				while (x < w && n < VAYU_FBS_RUN_MAX) {
					if (x + 1 < w && row[x] == row[x + 1]) {
						break;
					}
					x++;
					n++;
				}
				if (o + 1 + (size_t)n * 2 > out_cap) {
					return (size_t)-1;
				}
				out_buf[o++] = (uint8_t)(n - 1);
				for (uint32_t k = 0; k < n; k++) {
					uint16_t v = row[start + k];

					out_buf[o++] = (uint8_t)(v & 0xffu);
					out_buf[o++] = (uint8_t)((v >> 8) & 0xffu);
				}
			}
		}
	}
	if (!force_keyframe && prev != NULL && skipped == h) {
		if (flags_out != NULL) {
			*flags_out = (uint8_t)VAYU_FBS_FLAG_UNCHANGED;
		}
		return 0;
	}
	if (force_keyframe && flags_out != NULL) {
		*flags_out = (uint8_t)VAYU_FBS_FLAG_KEYFRAME;
	}
	return o;
}

/* ---- row delta + RLE, the decoder ------------------------------------------------------------- */

/*
 * The encoder above, backwards: payload into frame_inout (w by h pixels, the client's frame, which must already
 * hold what the previous frame left). rows not in the payload stay as they are; UNCHANGED takes no payload and
 * changes nothing. Every byte read is bounds-checked against payload_len: a payload that is short, long, or not
 * this format at all is a negative return, never a read or a write of something outside the two buffers.
 */
static inline int
vayu_fbs_decode_frame(const uint8_t *payload, size_t payload_len, uint8_t flags, uint32_t w, uint32_t h,
    uint16_t *frame_inout)
{
	size_t o = 0;
	uint32_t x, y;

	if (frame_inout == NULL || w == 0 || h == 0) {
		return -1;
	}
	if (payload_len != 0 && payload == NULL) {
		return -1;
	}
	if ((flags & VAYU_FBS_FLAG_UNCHANGED) != 0) {
		return payload_len == 0 ? 0 : -1;
	}
	for (y = 0; y < h; y++) {
		uint8_t op;
		uint16_t *row = frame_inout + (size_t)y * w;

		if (o + 1 > payload_len) {
			return -1;
		}
		op = payload[o++];
		if (op == VAYU_FBS_ROW_SKIP) {
			continue;
		}
		if (op != VAYU_FBS_ROW_DATA) {
			return -2;
		}
		x = 0;
		while (x < w) {
			uint8_t c;
			uint32_t n;

			if (o + 1 > payload_len) {
				return -1;
			}
			c = payload[o++];
			n = (uint32_t)(c & 0x7fu) + 1u;
			if (n > w - x) {
				return -3;
			}
			if ((c & VAYU_FBS_RUN_REPEAT) != 0) {
				uint16_t v;

				if (o + 2 > payload_len) {
					return -1;
				}
				v = vayu_fbs_get16(payload + o);
				o += 2;
				for (uint32_t k = 0; k < n; k++) {
					row[x + k] = v;
				}
			} else {
				if (o + (size_t)n * 2 > payload_len) {
					return -1;
				}
				for (uint32_t k = 0; k < n; k++) {
					row[x + k] = vayu_fbs_get16(payload + o);
					o += 2;
				}
			}
			x += n;
		}
	}
	if (o != payload_len) {
		return -4;              /* (bytes left over: not a payload of this format) */
	}
	return 0;
}

#endif /* _VAYU_FBSTREAM_H_ */
