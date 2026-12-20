/*
 * vayu_ui_blur_neon.h -- f38 Track 1 (120 Hz / Metal UI smoothness) pure-C11 helpers:
 *   1. 2-pass separable Gaussian blur (ARM64 NEON + portable scalar fallback)
 *   2. 2x box downscale + bilinear upscale for backdrop blur
 *   3. 8-slot LRU backdrop blur cache keyed by (surface_id, seed, w, h, radius_q8)
 *   4. NEON 16-byte shadow diff-merge for HakiosMetalCA.m hakiosWriteBackShadow()
 *   5. Native CABackdropLayer.scale clamp policy for SpringBoard (inject_sb.c)
 *
 * Self-contained C11 header (static inline), safe to include from Objective-C/C11
 * userland and from host unit tests (test_n06.c).
 */
#ifndef _VAYU_UI_BLUR_NEON_H_
#define _VAYU_UI_BLUR_NEON_H_

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__ARM_NEON) && !defined(VAYU_BLUR_NO_NEON)
#include <arm_neon.h>
#define VAYU_BLUR_HAS_NEON 1
#else
#define VAYU_BLUR_HAS_NEON 0
#endif

#define VAYU_BLUR_MAX_RADIUS        32u
#define VAYU_BLUR_MAX_TAPS          (2u * VAYU_BLUR_MAX_RADIUS + 1u)
#define VAYU_BLUR_Q_SHIFT           15u
#define VAYU_BLUR_Q_SCALE           (1u << VAYU_BLUR_Q_SHIFT)
#define VAYU_BACKDROP_CACHE_SLOTS   8u

static inline uint32_t
vayu_blur_clamp_u32(int32_t v, int32_t lo, int32_t hi)
{
	if (v < lo) return (uint32_t)lo;
	if (v > hi) return (uint32_t)hi;
	return (uint32_t)v;
}

static inline uint8_t
vayu_blur_clamp_u8(int32_t v)
{
	if (v <= 0) return 0u;
	if (v >= 255) return 255u;
	return (uint8_t)v;
}

/*
 * Build symmetric 1D Gaussian weights in Q15 (sum == 32768 exactly) for radius 1..32.
 * Returns number of taps (2*radius + 1), or 0 on invalid arguments.
 */
static inline unsigned
vayu_blur_build_kernel_q15(unsigned radius, double sigma, uint16_t *weights, unsigned max_taps)
{
	double raw[VAYU_BLUR_MAX_TAPS];
	double sum = 0.0;
	unsigned taps;
	uint32_t qsum = 0;

	if (weights == NULL || radius == 0 || radius > VAYU_BLUR_MAX_RADIUS) {
		return 0;
	}
	taps = 2u * radius + 1u;
	if (max_taps < taps) {
		return 0;
	}
	if (sigma <= 0.0) {
		sigma = (double)radius * 0.5;
		if (sigma < 0.5) sigma = 0.5;
	}
	for (unsigned i = 0; i < taps; i++) {
		double d = (double)((int)i - (int)radius);
		raw[i] = exp(-(d * d) / (2.0 * sigma * sigma));
		sum += raw[i];
	}
	if (sum <= 0.0) {
		return 0;
	}
	for (unsigned i = 0; i < taps; i++) {
		double scaled = (raw[i] / sum) * (double)VAYU_BLUR_Q_SCALE;
		uint32_t w = (uint32_t)(scaled + 0.5);
		if (w > 65535u) w = 65535u;
		weights[i] = (uint16_t)w;
		qsum += w;
	}
	/* Adjust center tap so sum of Q15 weights is strictly 32768 (zero DC drift). */
	if (qsum != VAYU_BLUR_Q_SCALE) {
		int32_t diff = (int32_t)VAYU_BLUR_Q_SCALE - (int32_t)qsum;
		int32_t center = (int32_t)weights[radius] + diff;
		if (center < 1) center = 1;
		if (center > 65535) center = 65535;
		weights[radius] = (uint16_t)center;
	}
	return taps;
}

/*
 * Horizontal 1D pass: RGBA8 src -> RGBA8 dst (both width x height, tightly packed 4*w bytes/row).
 * Uses symmetric tap pairing (w[radius - k] == w[radius + k]) to halve multiplications,
 * plus ARM64 NEON vector accumulation on interior pixels.
 */
static inline void
vayu_blur_pass_h_rgba8(const uint8_t *src, uint8_t *dst, unsigned width, unsigned height,
    unsigned radius, const uint16_t *w)
{
	const int32_t max_x = (int32_t)width - 1;
	const uint16_t w0 = w[radius];

	for (unsigned y = 0; y < height; y++) {
		const uint8_t *srow = src + (size_t)y * width * 4u;
		uint8_t *drow = dst + (size_t)y * width * 4u;
		unsigned x = 0;

		/* Left border (clamped) */
		unsigned left_end = radius < width ? radius : width;
		for (; x < left_end; x++) {
			uint32_t acc[4];
			const uint8_t *pc = srow + (size_t)x * 4u;
			acc[0] = (uint32_t)pc[0] * w0 + (VAYU_BLUR_Q_SCALE >> 1);
			acc[1] = (uint32_t)pc[1] * w0 + (VAYU_BLUR_Q_SCALE >> 1);
			acc[2] = (uint32_t)pc[2] * w0 + (VAYU_BLUR_Q_SCALE >> 1);
			acc[3] = (uint32_t)pc[3] * w0 + (VAYU_BLUR_Q_SCALE >> 1);
			for (unsigned k = 1; k <= radius; k++) {
				uint32_t xl = vayu_blur_clamp_u32((int32_t)x - (int32_t)k, 0, max_x);
				uint32_t xr = vayu_blur_clamp_u32((int32_t)x + (int32_t)k, 0, max_x);
				const uint8_t *pl = srow + (size_t)xl * 4u;
				const uint8_t *pr = srow + (size_t)xr * 4u;
				uint32_t wk = w[radius - k];
				acc[0] += ((uint32_t)pl[0] + (uint32_t)pr[0]) * wk;
				acc[1] += ((uint32_t)pl[1] + (uint32_t)pr[1]) * wk;
				acc[2] += ((uint32_t)pl[2] + (uint32_t)pr[2]) * wk;
				acc[3] += ((uint32_t)pl[3] + (uint32_t)pr[3]) * wk;
			}
			drow[(size_t)x * 4u + 0u] = (uint8_t)(acc[0] >> VAYU_BLUR_Q_SHIFT);
			drow[(size_t)x * 4u + 1u] = (uint8_t)(acc[1] >> VAYU_BLUR_Q_SHIFT);
			drow[(size_t)x * 4u + 2u] = (uint8_t)(acc[2] >> VAYU_BLUR_Q_SHIFT);
			drow[(size_t)x * 4u + 3u] = (uint8_t)(acc[3] >> VAYU_BLUR_Q_SHIFT);
		}

		/* Interior (no clamping needed) */
		unsigned right_start = (width > radius) ? (width - radius) : width;
#if VAYU_BLUR_HAS_NEON
		const uint32x4_t vhalf = vdupq_n_u32(VAYU_BLUR_Q_SCALE >> 1);
		const uint16x4_t vw0 = vdup_n_u16(w0);
		for (; x + 2u <= right_start; x += 2u) {
			uint8x8_t vc = vld1_u8(srow + (size_t)x * 4u);
			uint16x8_t vc16 = vmovl_u8(vc);
			uint32x4_t acc0 = vmlal_u16(vhalf, vget_low_u16(vc16), vw0);
			uint32x4_t acc1 = vmlal_u16(vhalf, vget_high_u16(vc16), vw0);
			for (unsigned k = 1; k <= radius; k++) {
				uint16x4_t vwk = vdup_n_u16(w[radius - k]);
				uint8x8_t vl = vld1_u8(srow + (size_t)(x - k) * 4u);
				uint8x8_t vr = vld1_u8(srow + (size_t)(x + k) * 4u);
				uint16x8_t sum16 = vaddl_u8(vl, vr);
				acc0 = vmlal_u16(acc0, vget_low_u16(sum16), vwk);
				acc1 = vmlal_u16(acc1, vget_high_u16(sum16), vwk);
			}
			uint16x4_t r0 = vshrn_n_u32(acc0, VAYU_BLUR_Q_SHIFT);
			uint16x4_t r1 = vshrn_n_u32(acc1, VAYU_BLUR_Q_SHIFT);
			uint8x8_t out8 = vqmovn_u16(vcombine_u16(r0, r1));
			vst1_u8(drow + (size_t)x * 4u, out8);
		}
#endif
		for (; x < right_start; x++) {
			uint32_t acc[4];
			const uint8_t *pc = srow + (size_t)x * 4u;
			acc[0] = (uint32_t)pc[0] * w0 + (VAYU_BLUR_Q_SCALE >> 1);
			acc[1] = (uint32_t)pc[1] * w0 + (VAYU_BLUR_Q_SCALE >> 1);
			acc[2] = (uint32_t)pc[2] * w0 + (VAYU_BLUR_Q_SCALE >> 1);
			acc[3] = (uint32_t)pc[3] * w0 + (VAYU_BLUR_Q_SCALE >> 1);
			for (unsigned k = 1; k <= radius; k++) {
				const uint8_t *pl = srow + (size_t)(x - k) * 4u;
				const uint8_t *pr = srow + (size_t)(x + k) * 4u;
				uint32_t wk = w[radius - k];
				acc[0] += ((uint32_t)pl[0] + (uint32_t)pr[0]) * wk;
				acc[1] += ((uint32_t)pl[1] + (uint32_t)pr[1]) * wk;
				acc[2] += ((uint32_t)pl[2] + (uint32_t)pr[2]) * wk;
				acc[3] += ((uint32_t)pl[3] + (uint32_t)pr[3]) * wk;
			}
			drow[(size_t)x * 4u + 0u] = (uint8_t)(acc[0] >> VAYU_BLUR_Q_SHIFT);
			drow[(size_t)x * 4u + 1u] = (uint8_t)(acc[1] >> VAYU_BLUR_Q_SHIFT);
			drow[(size_t)x * 4u + 2u] = (uint8_t)(acc[2] >> VAYU_BLUR_Q_SHIFT);
			drow[(size_t)x * 4u + 3u] = (uint8_t)(acc[3] >> VAYU_BLUR_Q_SHIFT);
		}

		/* Right border (clamped) */
		for (; x < width; x++) {
			uint32_t acc[4];
			const uint8_t *pc = srow + (size_t)x * 4u;
			acc[0] = (uint32_t)pc[0] * w0 + (VAYU_BLUR_Q_SCALE >> 1);
			acc[1] = (uint32_t)pc[1] * w0 + (VAYU_BLUR_Q_SCALE >> 1);
			acc[2] = (uint32_t)pc[2] * w0 + (VAYU_BLUR_Q_SCALE >> 1);
			acc[3] = (uint32_t)pc[3] * w0 + (VAYU_BLUR_Q_SCALE >> 1);
			for (unsigned k = 1; k <= radius; k++) {
				uint32_t xl = vayu_blur_clamp_u32((int32_t)x - (int32_t)k, 0, max_x);
				uint32_t xr = vayu_blur_clamp_u32((int32_t)x + (int32_t)k, 0, max_x);
				const uint8_t *pl = srow + (size_t)xl * 4u;
				const uint8_t *pr = srow + (size_t)xr * 4u;
				uint32_t wk = w[radius - k];
				acc[0] += ((uint32_t)pl[0] + (uint32_t)pr[0]) * wk;
				acc[1] += ((uint32_t)pl[1] + (uint32_t)pr[1]) * wk;
				acc[2] += ((uint32_t)pl[2] + (uint32_t)pr[2]) * wk;
				acc[3] += ((uint32_t)pl[3] + (uint32_t)pr[3]) * wk;
			}
			drow[(size_t)x * 4u + 0u] = (uint8_t)(acc[0] >> VAYU_BLUR_Q_SHIFT);
			drow[(size_t)x * 4u + 1u] = (uint8_t)(acc[1] >> VAYU_BLUR_Q_SHIFT);
			drow[(size_t)x * 4u + 2u] = (uint8_t)(acc[2] >> VAYU_BLUR_Q_SHIFT);
			drow[(size_t)x * 4u + 3u] = (uint8_t)(acc[3] >> VAYU_BLUR_Q_SHIFT);
		}
	}
}

/*
 * Vertical 1D pass: RGBA8 src -> RGBA8 dst (stride = width * 4).
 * Contiguous row streaming enables full 16-byte (4 RGBA pixel) ARM64 NEON throughput.
 */
static inline void
vayu_blur_pass_v_rgba8(const uint8_t *src, uint8_t *dst, unsigned width, unsigned height,
    unsigned radius, const uint16_t *w)
{
	const int32_t max_y = (int32_t)height - 1;
	const size_t row_bytes = (size_t)width * 4u;
	const uint16_t w0 = w[radius];

	for (unsigned y = 0; y < height; y++) {
		const uint8_t *row_c = src + (size_t)y * row_bytes;
		uint8_t *drow = dst + (size_t)y * row_bytes;
		const uint8_t *rows_u[VAYU_BLUR_MAX_RADIUS];
		const uint8_t *rows_d[VAYU_BLUR_MAX_RADIUS];

		for (unsigned k = 0; k < radius; k++) {
			uint32_t yu = vayu_blur_clamp_u32((int32_t)y - (int32_t)(k + 1u), 0, max_y);
			uint32_t yd = vayu_blur_clamp_u32((int32_t)y + (int32_t)(k + 1u), 0, max_y);
			rows_u[k] = src + (size_t)yu * row_bytes;
			rows_d[k] = src + (size_t)yd * row_bytes;
		}

		size_t b = 0;
#if VAYU_BLUR_HAS_NEON
		const uint32x4_t vhalf = vdupq_n_u32(VAYU_BLUR_Q_SCALE >> 1);
		const uint16x4_t vw0 = vdup_n_u16(w0);
		for (; b + 8u <= row_bytes; b += 8u) {
			uint8x8_t vc = vld1_u8(row_c + b);
			uint16x8_t vc16 = vmovl_u8(vc);
			uint32x4_t acc0 = vmlal_u16(vhalf, vget_low_u16(vc16), vw0);
			uint32x4_t acc1 = vmlal_u16(vhalf, vget_high_u16(vc16), vw0);
			for (unsigned k = 0; k < radius; k++) {
				uint16x4_t vwk = vdup_n_u16(w[radius - (k + 1u)]);
				uint8x8_t vu = vld1_u8(rows_u[k] + b);
				uint8x8_t vd = vld1_u8(rows_d[k] + b);
				uint16x8_t sum16 = vaddl_u8(vu, vd);
				acc0 = vmlal_u16(acc0, vget_low_u16(sum16), vwk);
				acc1 = vmlal_u16(acc1, vget_high_u16(sum16), vwk);
			}
			uint16x4_t r0 = vshrn_n_u32(acc0, VAYU_BLUR_Q_SHIFT);
			uint16x4_t r1 = vshrn_n_u32(acc1, VAYU_BLUR_Q_SHIFT);
			vst1_u8(drow + b, vqmovn_u16(vcombine_u16(r0, r1)));
		}
#endif
		for (; b < row_bytes; b++) {
			uint32_t acc = (uint32_t)row_c[b] * w0 + (VAYU_BLUR_Q_SCALE >> 1);
			for (unsigned k = 0; k < radius; k++) {
				acc += ((uint32_t)rows_u[k][b] + (uint32_t)rows_d[k][b]) * w[radius - (k + 1u)];
			}
			drow[b] = (uint8_t)(acc >> VAYU_BLUR_Q_SHIFT);
		}
	}
}

/*
 * Full 2-pass separable Gaussian blur: O(W*H*(2R+1)) instead of O(W*H*(2R+1)^2).
 * tmp must be at least width * height * 4 bytes. Returns true on success.
 */
static inline bool
vayu_blur_gauss_rgba8_sep(const uint8_t *src, uint8_t *dst, uint8_t *tmp,
    unsigned width, unsigned height, unsigned radius, double sigma)
{
	uint16_t weights[VAYU_BLUR_MAX_TAPS];

	if (src == NULL || dst == NULL || tmp == NULL || width == 0 || height == 0) {
		return false;
	}
	if (radius == 0) {
		memcpy(dst, src, (size_t)width * height * 4u);
		return true;
	}
	if (vayu_blur_build_kernel_q15(radius, sigma, weights, VAYU_BLUR_MAX_TAPS) == 0) {
		return false;
	}
	vayu_blur_pass_h_rgba8(src, tmp, width, height, radius, weights);
	vayu_blur_pass_v_rgba8(tmp, dst, width, height, radius, weights);
	return true;
}

/* Naive 2D Gaussian blur reference (for host accuracy & speedup benchmarking in test_n06.c). */
static inline bool
vayu_blur_gauss_rgba8_2d_ref(const uint8_t *src, uint8_t *dst,
    unsigned width, unsigned height, unsigned radius, double sigma)
{
	uint16_t w1d[VAYU_BLUR_MAX_TAPS];
	const int32_t max_x = (int32_t)width - 1;
	const int32_t max_y = (int32_t)height - 1;

	if (src == NULL || dst == NULL || width == 0 || height == 0) {
		return false;
	}
	if (radius == 0) {
		memcpy(dst, src, (size_t)width * height * 4u);
		return true;
	}
	if (vayu_blur_build_kernel_q15(radius, sigma, w1d, VAYU_BLUR_MAX_TAPS) == 0) {
		return false;
	}
	for (unsigned y = 0; y < height; y++) {
		for (unsigned x = 0; x < width; x++) {
			uint64_t acc[4] = { 0, 0, 0, 0 };
			for (int32_t dy = -(int32_t)radius; dy <= (int32_t)radius; dy++) {
				uint32_t sy = vayu_blur_clamp_u32((int32_t)y + dy, 0, max_y);
				uint64_t wy = w1d[(unsigned)(dy + (int32_t)radius)];
				const uint8_t *srow = src + (size_t)sy * width * 4u;
				for (int32_t dx = -(int32_t)radius; dx <= (int32_t)radius; dx++) {
					uint32_t sx = vayu_blur_clamp_u32((int32_t)x + dx, 0, max_x);
					uint64_t w2 = wy * (uint64_t)w1d[(unsigned)(dx + (int32_t)radius)];
					const uint8_t *p = srow + (size_t)sx * 4u;
					acc[0] += (uint64_t)p[0] * w2;
					acc[1] += (uint64_t)p[1] * w2;
					acc[2] += (uint64_t)p[2] * w2;
					acc[3] += (uint64_t)p[3] * w2;
				}
			}
			const uint64_t half = 1ULL << (2u * VAYU_BLUR_Q_SHIFT - 1u);
			uint8_t *d = dst + ((size_t)y * width + x) * 4u;
			d[0] = (uint8_t)((acc[0] + half) >> (2u * VAYU_BLUR_Q_SHIFT));
			d[1] = (uint8_t)((acc[1] + half) >> (2u * VAYU_BLUR_Q_SHIFT));
			d[2] = (uint8_t)((acc[2] + half) >> (2u * VAYU_BLUR_Q_SHIFT));
			d[3] = (uint8_t)((acc[3] + half) >> (2u * VAYU_BLUR_Q_SHIFT));
		}
	}
	return true;
}

/* 2x box downscale RGBA8: dst dimensions are dw = (w+1)/2, dh = (h+1)/2. */
static inline void
vayu_blur_downscale2x_rgba8(const uint8_t *src, unsigned sw, unsigned sh,
    uint8_t *dst, unsigned *dw_out, unsigned *dh_out)
{
	unsigned dw = (sw + 1u) >> 1;
	unsigned dh = (sh + 1u) >> 1;

	if (dw_out != NULL) *dw_out = dw;
	if (dh_out != NULL) *dh_out = dh;
	if (src == NULL || dst == NULL || sw == 0 || sh == 0) return;

	for (unsigned dy = 0; dy < dh; dy++) {
		unsigned sy0 = dy * 2u;
		unsigned sy1 = (sy0 + 1u < sh) ? (sy0 + 1u) : sy0;
		const uint8_t *r0 = src + (size_t)sy0 * sw * 4u;
		const uint8_t *r1 = src + (size_t)sy1 * sw * 4u;
		uint8_t *dr = dst + (size_t)dy * dw * 4u;

		for (unsigned dx = 0; dx < dw; dx++) {
			unsigned sx0 = dx * 2u;
			unsigned sx1 = (sx0 + 1u < sw) ? (sx0 + 1u) : sx0;
			const uint8_t *p00 = r0 + (size_t)sx0 * 4u;
			const uint8_t *p01 = r0 + (size_t)sx1 * 4u;
			const uint8_t *p10 = r1 + (size_t)sx0 * 4u;
			const uint8_t *p11 = r1 + (size_t)sx1 * 4u;
			for (unsigned c = 0; c < 4u; c++) {
				dr[(size_t)dx * 4u + c] = (uint8_t)(((uint32_t)p00[c] + p01[c] + p10[c] + p11[c] + 2u) >> 2);
			}
		}
	}
}

/* Bilinear upscale RGBA8: (sw x sh) -> (dw x dh). */
static inline void
vayu_blur_upscale_bilinear_rgba8(const uint8_t *src, unsigned sw, unsigned sh,
    uint8_t *dst, unsigned dw, unsigned dh)
{
	if (src == NULL || dst == NULL || sw == 0 || sh == 0 || dw == 0 || dh == 0) return;

	for (unsigned y = 0; y < dh; y++) {
		uint32_t fy = (dh > 1u) ? (uint32_t)(((uint64_t)y * (sh - 1u) * 256u) / (dh - 1u)) : 0u;
		unsigned sy0 = fy >> 8;
		unsigned sy1 = (sy0 + 1u < sh) ? (sy0 + 1u) : sy0;
		uint32_t wy = fy & 0xffu;
		uint32_t iwy = 256u - wy;
		const uint8_t *r0 = src + (size_t)sy0 * sw * 4u;
		const uint8_t *r1 = src + (size_t)sy1 * sw * 4u;
		uint8_t *dr = dst + (size_t)y * dw * 4u;

		for (unsigned x = 0; x < dw; x++) {
			uint32_t fx = (dw > 1u) ? (uint32_t)(((uint64_t)x * (sw - 1u) * 256u) / (dw - 1u)) : 0u;
			unsigned sx0 = fx >> 8;
			unsigned sx1 = (sx0 + 1u < sw) ? (sx0 + 1u) : sx0;
			uint32_t wx = fx & 0xffu;
			uint32_t iwx = 256u - wx;
			const uint8_t *p00 = r0 + (size_t)sx0 * 4u;
			const uint8_t *p01 = r0 + (size_t)sx1 * 4u;
			const uint8_t *p10 = r1 + (size_t)sx0 * 4u;
			const uint8_t *p11 = r1 + (size_t)sx1 * 4u;

			for (unsigned c = 0; c < 4u; c++) {
				uint32_t top = (uint32_t)p00[c] * iwx + (uint32_t)p01[c] * wx;
				uint32_t bot = (uint32_t)p10[c] * iwx + (uint32_t)p11[c] * wx;
				dr[(size_t)x * 4u + c] = (uint8_t)((top * iwy + bot * wy + 32768u) >> 16);
			}
		}
	}
}

/*
 * 8-slot LRU backdrop blur cache keyed by (surface_id, seed, width, height, radius_q8).
 * Stationary Widget Panel / App Library / Notification Center / Control Center frames
 * hit the cache in O(1) and avoid recomputing backdrop blurs.
 */
struct vayu_backdrop_cache_key {
	uint32_t surface_id;
	uint32_t seed;
	uint16_t width;
	uint16_t height;
	uint16_t radius_q8;
	uint16_t reserved;
};

struct vayu_backdrop_cache_slot {
	bool valid;
	struct vayu_backdrop_cache_key key;
	uint64_t last_used;
	uint64_t payload_tag;
	uint8_t *pixels;
	size_t bytes;
};

struct vayu_backdrop_cache {
	struct vayu_backdrop_cache_slot slots[VAYU_BACKDROP_CACHE_SLOTS];
	uint64_t clock;
	uint64_t hits;
	uint64_t misses;
	uint64_t evictions;
};

static inline void
vayu_backdrop_cache_init(struct vayu_backdrop_cache *cache)
{
	if (cache == NULL) return;
	memset(cache, 0, sizeof(*cache));
}

static inline void
vayu_backdrop_cache_destroy(struct vayu_backdrop_cache *cache)
{
	if (cache == NULL) return;
	for (unsigned i = 0; i < VAYU_BACKDROP_CACHE_SLOTS; i++) {
		free(cache->slots[i].pixels);
		cache->slots[i].pixels = NULL;
		cache->slots[i].valid = false;
		cache->slots[i].bytes = 0;
	}
}

static inline bool
vayu_backdrop_key_eq(const struct vayu_backdrop_cache_key *a, const struct vayu_backdrop_cache_key *b)
{
	return a->surface_id == b->surface_id && a->seed == b->seed &&
	    a->width == b->width && a->height == b->height && a->radius_q8 == b->radius_q8;
}

static inline const struct vayu_backdrop_cache_slot *
vayu_backdrop_cache_lookup(struct vayu_backdrop_cache *cache, const struct vayu_backdrop_cache_key *key)
{
	if (cache == NULL || key == NULL) return NULL;
	for (unsigned i = 0; i < VAYU_BACKDROP_CACHE_SLOTS; i++) {
		if (cache->slots[i].valid && vayu_backdrop_key_eq(&cache->slots[i].key, key)) {
			cache->slots[i].last_used = ++cache->clock;
			cache->hits++;
			return &cache->slots[i];
		}
	}
	cache->misses++;
	return NULL;
}

static inline bool
vayu_backdrop_cache_store(struct vayu_backdrop_cache *cache, const struct vayu_backdrop_cache_key *key,
    const uint8_t *pixels, size_t bytes, uint64_t payload_tag)
{
	unsigned chosen = VAYU_BACKDROP_CACHE_SLOTS;
	uint64_t oldest = UINT64_MAX;
	uint8_t *copy = NULL;

	if (cache == NULL || key == NULL) return false;
	for (unsigned i = 0; i < VAYU_BACKDROP_CACHE_SLOTS; i++) {
		if (cache->slots[i].valid && cache->slots[i].key.surface_id == key->surface_id &&
		    cache->slots[i].key.width == key->width && cache->slots[i].key.height == key->height &&
		    cache->slots[i].key.radius_q8 == key->radius_q8) {
			/* Update existing entry for same surface (seed changed). */
			chosen = i;
			break;
		}
		if (!cache->slots[i].valid && chosen == VAYU_BACKDROP_CACHE_SLOTS) {
			chosen = i;
		}
	}
	if (chosen == VAYU_BACKDROP_CACHE_SLOTS) {
		for (unsigned i = 0; i < VAYU_BACKDROP_CACHE_SLOTS; i++) {
			if (cache->slots[i].last_used < oldest) {
				oldest = cache->slots[i].last_used;
				chosen = i;
			}
		}
		cache->evictions++;
	}
	if (pixels != NULL && bytes > 0) {
		copy = (uint8_t *)malloc(bytes);
		if (copy == NULL) return false;
		memcpy(copy, pixels, bytes);
	}
	free(cache->slots[chosen].pixels);
	cache->slots[chosen].pixels = copy;
	cache->slots[chosen].bytes = (copy != NULL) ? bytes : 0;
	cache->slots[chosen].key = *key;
	cache->slots[chosen].payload_tag = payload_tag;
	cache->slots[chosen].last_used = ++cache->clock;
	cache->slots[chosen].valid = true;
	return true;
}

/*
 * NEON 16-byte vectorized diff-merge for HakiosMetalCA.m -hakiosWriteBackShadow:
 *   for (i = 0; i < bytes; i++) if (now[i] != base[i]) dst[i] = now[i];
 * Replaces 11M scalar branches on 1125x2436 RGBA8 App Library / switcher snapshots.
 */
static inline void
vayu_shadow_merge_bytes(uint8_t *dst, const uint8_t *now, const uint8_t *base, size_t bytes)
{
	size_t i = 0;

	if (dst == NULL || now == NULL || base == NULL || bytes == 0) return;

#if VAYU_BLUR_HAS_NEON
	for (; i + 16u <= bytes; i += 16u) {
		uint8x16_t vn = vld1q_u8(now + i);
		uint8x16_t vb = vld1q_u8(base + i);
		uint8x16_t eq = vceqq_u8(vn, vb);
		uint8x16_t vd = vld1q_u8(dst + i);
		/* where eq is 0xFF (unchanged), keep vd; where 0x00 (changed), take vn */
		vst1q_u8(dst + i, vbslq_u8(eq, vd, vn));
	}
#else
	/* 8-byte fast skip on unchanged spans (common in partial-damage snapshots) */
	for (; i + 8u <= bytes; i += 8u) {
		uint64_t wn, wb;
		memcpy(&wn, now + i, 8u);
		memcpy(&wb, base + i, 8u);
		if (wn != wb) {
			for (size_t k = 0; k < 8u; k++) {
				if (now[i + k] != base[i + k]) {
					dst[i + k] = now[i + k];
				}
			}
		}
	}
#endif
	for (; i < bytes; i++) {
		if (now[i] != base[i]) {
			dst[i] = now[i];
		}
	}
}

/*
 * Native CABackdropLayer.scale clamp policy for SpringBoard (inject_sb.c):
 * When vayu_backdrop_scale=1 (pct 10..100, default 25 -> 0.25), clamp scales > max_scale
 * to max_scale. Preserves <= 0.0 (disabled) and already-smaller scales unchanged.
 */
static inline double
vayu_backdrop_clamp_scale(double asked, unsigned max_pct)
{
	double cap;

	if (max_pct == 0 || max_pct >= 100u || asked <= 0.0) {
		return asked;
	}
	if (max_pct < 10u) {
		max_pct = 10u;
	}
	cap = (double)max_pct / 100.0;
	return asked > cap ? cap : asked;
}

#endif /* _VAYU_UI_BLUR_NEON_H_ */
