/*
 * camera_portrait.c — HakiOS Round f40 (N05) Real-Time Portrait Matte Refinement &
 * Variable-Radius Circular Bokeh on NV12.
 *
 * Pure C11 with ARM64 NEON + bit-exact scalar fallback (#ifdef CAMERA_ISP_NO_NEON).
 */
#include "camera_portrait.h"

#include <stdlib.h>
#include <string.h>

#if defined(__ARM_NEON) && !defined(CAMERA_ISP_NO_NEON)
#include <arm_neon.h>
#define PORTRAIT_NEON 1
#else
#define PORTRAIT_NEON 0
#endif

static inline int32_t
p_clamp_s32(int32_t v, int32_t lo, int32_t hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

static inline uint8_t
p_blend_u8_scalar(uint8_t fg, uint8_t bg, uint8_t a)
{
	uint32_t num = (uint32_t)fg * (uint32_t)a + (uint32_t)bg * (255u - (uint32_t)a) + 127u;
	return (uint8_t)(num / 255u);
}

/* Exact 2x2 downsample: (a + b + c + d + 2) >> 2 (NEON == scalar bit-exact). */
static void
p_downsample_2x2(const uint8_t *src, uint32_t src_w, uint32_t src_h, size_t src_stride,
    uint8_t *dst, uint32_t dst_w, uint32_t dst_h, size_t dst_stride)
{
	for (uint32_t y = 0; y < dst_h; y++) {
		uint32_t sy0 = (2u * y < src_h) ? (2u * y) : (src_h - 1u);
		uint32_t sy1 = (2u * y + 1u < src_h) ? (2u * y + 1u) : (src_h - 1u);
		const uint8_t *r0 = src + (size_t)sy0 * src_stride;
		const uint8_t *r1 = src + (size_t)sy1 * src_stride;
		uint8_t *d = dst + (size_t)y * dst_stride;
		uint32_t x = 0;

#if PORTRAIT_NEON
		for (; x + 8u <= dst_w && (2u * x + 16u) <= src_w; x += 8u) {
			uint8x16_t v0 = vld1q_u8(r0 + (size_t)2u * x);
			uint8x16_t v1 = vld1q_u8(r1 + (size_t)2u * x);
			uint16x8_t sum = vaddq_u16(vpaddlq_u8(v0), vpaddlq_u8(v1));
			vst1_u8(d + x, vrshrn_n_u16(sum, 2));
		}
#endif
		for (; x < dst_w; x++) {
			uint32_t sx0 = (2u * x < src_w) ? (2u * x) : (src_w - 1u);
			uint32_t sx1 = (2u * x + 1u < src_w) ? (2u * x + 1u) : (src_w - 1u);
			uint32_t sum = (uint32_t)r0[sx0] + (uint32_t)r0[sx1] +
			               (uint32_t)r1[sx0] + (uint32_t)r1[sx1];
			d[x] = (uint8_t)((sum + 2u) >> 2);
		}
	}
}

/* Exact separable O(1) box filter on int32_t (matching camera_hdrplus.c) */
static void
p_box_filter_s32(const int32_t *src, int32_t *tmp, int32_t *dst,
    uint32_t w, uint32_t h, uint32_t radius)
{
	int32_t r = (int32_t)radius;
	int32_t win = 2 * r + 1;

	for (uint32_t y = 0; y < h; y++) {
		const int32_t *sr = src + (size_t)y * w;
		int32_t *tr = tmp + (size_t)y * w;
		int64_t sum = 0;
		for (int32_t k = -r; k <= r; k++) {
			sum += sr[p_clamp_s32(k, 0, (int32_t)w - 1)];
		}
		for (uint32_t x = 0; x < w; x++) {
			tr[x] = (int32_t)(sum >= 0 ? (sum + win / 2) / win : (sum - win / 2) / win);
			int32_t rm = p_clamp_s32((int32_t)x - r, 0, (int32_t)w - 1);
			int32_t ad = p_clamp_s32((int32_t)x + r + 1, 0, (int32_t)w - 1);
			sum += (int64_t)sr[ad] - (int64_t)sr[rm];
		}
	}

	for (uint32_t x = 0; x < w; x++) {
		int64_t sum = 0;
		for (int32_t k = -r; k <= r; k++) {
			int32_t yy = p_clamp_s32(k, 0, (int32_t)h - 1);
			sum += tmp[(size_t)yy * w + x];
		}
		for (uint32_t y = 0; y < h; y++) {
			dst[(size_t)y * w + x] = (int32_t)(sum >= 0 ? (sum + win / 2) / win : (sum - win / 2) / win);
			int32_t rm = p_clamp_s32((int32_t)y - r, 0, (int32_t)h - 1);
			int32_t ad = p_clamp_s32((int32_t)y + r + 1, 0, (int32_t)h - 1);
			sum += (int64_t)tmp[(size_t)ad * w + x] - (int64_t)tmp[(size_t)rm * w + x];
		}
	}
}

static inline int32_t
p_bilerp_s32_q8(const int32_t *grid, uint32_t gw, uint32_t x0, uint32_t x1, uint32_t fx,
    uint32_t y0, uint32_t y1, uint32_t fy)
{
	int64_t v00 = grid[(size_t)y0 * gw + x0];
	int64_t v10 = grid[(size_t)y0 * gw + x1];
	int64_t v01 = grid[(size_t)y1 * gw + x0];
	int64_t v11 = grid[(size_t)y1 * gw + x1];
	int64_t top = v00 * (256 - (int64_t)fx) + v10 * (int64_t)fx;
	int64_t bot = v01 * (256 - (int64_t)fx) + v11 * (int64_t)fx;
	int64_t val = top * (256 - (int64_t)fy) + bot * (int64_t)fy;
	return (int32_t)(val >= 0 ? (val + 32768) / 65536 : (val - 32768) / 65536);
}

/* ---- 1. Smooth Elliptical Subject Mask Synthesis from af_window[0..3] ------------------------- */

void
portrait_synth_ellipse_matte(uint8_t *matte, uint32_t width, uint32_t height,
    const float af_window[4])
{
	float x0 = 0.3f, y0 = 0.3f, x1 = 0.7f, y1 = 0.7f;

	if (matte == NULL || width == 0u || height == 0u) {
		return;
	}
	if (af_window != NULL &&
	    af_window[0] >= 0.0f && af_window[1] >= 0.0f &&
	    af_window[2] <= 1.0f && af_window[3] <= 1.0f &&
	    af_window[2] > af_window[0] + 0.02f &&
	    af_window[3] > af_window[1] + 0.02f) {
		x0 = af_window[0];
		y0 = af_window[1];
		x1 = af_window[2];
		y1 = af_window[3];
	}

	/* Fixed-point Q12 ellipse geometry for deterministic cross-platform bit-exactness */
	float cx_f = 0.5f * (x0 + x1);
	float cy_f = 0.5f * (y0 + y1);
	float rx_f = (x1 - x0) * 0.75f;
	float ry_f = (y1 - y0) * 0.95f;
	if (rx_f < 0.14f) rx_f = 0.14f;
	if (ry_f < 0.18f) ry_f = 0.18f;
	if (rx_f > 0.48f) rx_f = 0.48f;
	if (ry_f > 0.48f) ry_f = 0.48f;

	int64_t cx_q12 = (int64_t)(cx_f * (float)width * 4096.0f + 0.5f);
	int64_t cy_q12 = (int64_t)(cy_f * (float)height * 4096.0f + 0.5f);
	int64_t inv_rx_q12 = (int64_t)((4096.0f / (rx_f * (float)width)) + 0.5f);
	int64_t inv_ry_q12 = (int64_t)((4096.0f / (ry_f * (float)height)) + 0.5f);
	if (inv_rx_q12 < 1) inv_rx_q12 = 1;
	if (inv_ry_q12 < 1) inv_ry_q12 = 1;

	/* Smooth cubic falloff in normalized r^2: core r^2 <= 0.5625 (0.75^2) -> 255, outer r^2 >= 1.5625 (1.25^2) -> 0 */
	const int64_t r2_in  = 2304;  /* 0.5625 * 4096 */
	const int64_t r2_out = 6400;  /* 1.5625 * 4096 */
	const int64_t r2_span = r2_out - r2_in; /* 4096 */

	for (uint32_t y = 0; y < height; y++) {
		int64_t dy_q12 = ((int64_t)y * 4096 + 2048) - cy_q12;
		int64_t ny_q12 = (dy_q12 * inv_ry_q12) >> 12;
		int64_t ny2_q12 = (ny_q12 * ny_q12) >> 12;
		uint8_t *row = matte + (size_t)y * width;

		for (uint32_t x = 0; x < width; x++) {
			int64_t dx_q12 = ((int64_t)x * 4096 + 2048) - cx_q12;
			int64_t nx_q12 = (dx_q12 * inv_rx_q12) >> 12;
			int64_t r2_q12 = ((nx_q12 * nx_q12) >> 12) + ny2_q12;

			if (r2_q12 <= r2_in) {
				row[x] = 255u;
			} else if (r2_q12 >= r2_out) {
				row[x] = 0u;
			} else {
				/* t in [0..4096], smoothstep(1 - t) = (1-t)^2 * (3 - 2*(1-t)) */
				int64_t u = r2_out - r2_q12; /* 0..4096 */
				int64_t u2 = (u * u) >> 12;
				int64_t ss = (u2 * (3 * 4096 - 2 * u)) >> 12; /* 0..4096 */
				int64_t a = (ss * 255 + (r2_span >> 1)) / r2_span;
				row[x] = (uint8_t)p_clamp_s32((int32_t)a, 0, 255);
			}
		}
	}
}

/* ---- 2. 1/4-Res Fast Guided Filter Matte Refinement (r=4, eps=0.004f) ------------------------- */

bool
portrait_refine_matte(const uint8_t *y, size_t y_stride, const uint8_t *raw_matte,
    uint8_t *refined_out, uint32_t width, uint32_t height, uint32_t fgf_radius, float fgf_eps)
{
	uint32_t hw, hh, qw, qh, radius;
	uint8_t *hy = NULL, *hp = NULL, *qy = NULL, *qp = NULL;
	int32_t *i_q8 = NULL, *p_q8 = NULL, *ii_q8 = NULL, *ip_q8 = NULL;
	int32_t *m_i = NULL, *m_p = NULL, *m_ii = NULL, *m_ip = NULL;
	int32_t *a_q12 = NULL, *b_q8 = NULL, *ma_q12 = NULL, *mb_q8 = NULL, *tmp = NULL;

	if (y == NULL || raw_matte == NULL || refined_out == NULL ||
	    width < 8u || height < 8u || y_stride < width) {
		return false;
	}
	hw = width / 2u;
	hh = height / 2u;
	qw = hw / 2u;
	qh = hh / 2u;
	if (qw < 2u || qh < 2u) {
		memcpy(refined_out, raw_matte, (size_t)width * height);
		return true;
	}

	radius = (fgf_radius > 0u) ? fgf_radius : 4u;
	if (radius >= qw) radius = qw - 1u;
	if (radius >= qh) radius = qh - 1u;
	if (radius < 1u) radius = 1u;
	if (fgf_eps <= 0.0f) fgf_eps = 0.004f;

	size_t hn = (size_t)hw * hh;
	size_t qn = (size_t)qw * qh;

	hy    = malloc(hn);
	hp    = malloc(hn);
	qy    = malloc(qn);
	qp    = malloc(qn);
	i_q8  = malloc(qn * sizeof(int32_t));
	p_q8  = malloc(qn * sizeof(int32_t));
	ii_q8 = malloc(qn * sizeof(int32_t));
	ip_q8 = malloc(qn * sizeof(int32_t));
	m_i   = malloc(qn * sizeof(int32_t));
	m_p   = malloc(qn * sizeof(int32_t));
	m_ii  = malloc(qn * sizeof(int32_t));
	m_ip  = malloc(qn * sizeof(int32_t));
	a_q12 = malloc(qn * sizeof(int32_t));
	b_q8  = malloc(qn * sizeof(int32_t));
	ma_q12 = malloc(qn * sizeof(int32_t));
	mb_q8  = malloc(qn * sizeof(int32_t));
	tmp    = malloc(qn * sizeof(int32_t));
	if (!hy || !hp || !qy || !qp || !i_q8 || !p_q8 || !ii_q8 || !ip_q8 ||
	    !m_i || !m_p || !m_ii || !m_ip || !a_q12 || !b_q8 || !ma_q12 || !mb_q8 || !tmp) {
		free(hy); free(hp); free(qy); free(qp);
		free(i_q8); free(p_q8); free(ii_q8); free(ip_q8);
		free(m_i); free(m_p); free(m_ii); free(m_ip);
		free(a_q12); free(b_q8); free(ma_q12); free(mb_q8); free(tmp);
		return false;
	}

	/* Downsample guide Y and input matte p to 1/4-res */
	p_downsample_2x2(y, width, height, y_stride, hy, hw, hh, hw);
	p_downsample_2x2(hy, hw, hh, hw, qy, qw, qh, qw);
	p_downsample_2x2(raw_matte, width, height, width, hp, hw, hh, hw);
	p_downsample_2x2(hp, hw, hh, hw, qp, qw, qh, qw);

	for (size_t i = 0; i < qn; i++) {
		int32_t iv = (int32_t)qy[i];
		int32_t pv = (int32_t)qp[i];
		i_q8[i]  = iv << 8;
		p_q8[i]  = pv << 8;
		ii_q8[i] = (iv * iv) << 8;
		ip_q8[i] = (iv * pv) << 8;
	}

	p_box_filter_s32(i_q8,  tmp, m_i,  qw, qh, radius);
	p_box_filter_s32(p_q8,  tmp, m_p,  qw, qh, radius);
	p_box_filter_s32(ii_q8, tmp, m_ii, qw, qh, radius);
	p_box_filter_s32(ip_q8, tmp, m_ip, qw, qh, radius);

	int64_t eps_q8 = (int64_t)(fgf_eps * 255.0f * 255.0f * 256.0f + 0.5f);
	if (eps_q8 < 1) eps_q8 = 1;

	for (size_t i = 0; i < qn; i++) {
		int64_t mi = m_i[i];
		int64_t mp = m_p[i];
		int64_t var_q8 = (int64_t)m_ii[i] - ((mi * mi + 128) >> 8);
		int64_t cov_q8 = (int64_t)m_ip[i] - ((mi * mp + 128) >> 8);
		if (var_q8 < 0) var_q8 = 0;
		int64_t den = var_q8 + eps_q8;
		int64_t num = cov_q8 * 4096;
		int32_t a = (int32_t)(num >= 0 ? (num + den / 2) / den : (num - den / 2) / den);
		a = p_clamp_s32(a, -32768, 32768);
		int64_t am = (int64_t)a * mi;
		int32_t b = (int32_t)(mp - (am >= 0 ? (am + 2048) / 4096 : (am - 2048) / 4096));
		a_q12[i] = a;
		b_q8[i] = b;
	}

	p_box_filter_s32(a_q12, tmp, ma_q12, qw, qh, radius);
	p_box_filter_s32(b_q8,  tmp, mb_q8,  qw, qh, radius);

	/* Bilinear upsample a, b to full-res and evaluate q = clamp(a * Y + b, 0, 255) */
	for (uint32_t row = 0; row < height; row++) {
		uint32_t gy_q8 = (qh > 1u && height > 1u) ?
		    (uint32_t)(((uint64_t)row * (uint64_t)(qh - 1u) * 256ULL) / (uint64_t)(height - 1u)) : 0u;
		uint32_t y0 = gy_q8 >> 8;
		uint32_t y1 = (y0 + 1u < qh) ? (y0 + 1u) : (qh - 1u);
		uint32_t fy = gy_q8 & 255u;
		const uint8_t *yr = y + (size_t)row * y_stride;
		uint8_t *dst = refined_out + (size_t)row * width;

		for (uint32_t x = 0; x < width; x++) {
			uint32_t gx_q8 = (qw > 1u && width > 1u) ?
			    (uint32_t)(((uint64_t)x * (uint64_t)(qw - 1u) * 256ULL) / (uint64_t)(width - 1u)) : 0u;
			uint32_t x0 = gx_q8 >> 8;
			uint32_t x1 = (x0 + 1u < qw) ? (x0 + 1u) : (qw - 1u);
			uint32_t fx = gx_q8 & 255u;

			int32_t a_up = p_bilerp_s32_q8(ma_q12, qw, x0, x1, fx, y0, y1, fy);
			int32_t b_up = p_bilerp_s32_q8(mb_q8,  qw, x0, x1, fx, y0, y1, fy);
			int64_t ay = (int64_t)a_up * (int64_t)yr[x];
			int64_t q_q8 = (ay >= 0 ? (ay + 8) / 16 : (ay - 8) / 16) + (int64_t)b_up;
			int32_t q = (int32_t)(q_q8 >= 0 ? (q_q8 + 128) / 256 : (q_q8 - 128) / 256);
			dst[x] = (uint8_t)p_clamp_s32(q, 0, 255);
		}
	}

	free(hy); free(hp); free(qy); free(qp);
	free(i_q8); free(p_q8); free(ii_q8); free(ip_q8);
	free(m_i); free(m_p); free(m_ii); free(m_ip);
	free(a_q12); free(b_q8); free(ma_q12); free(mb_q8); free(tmp);
	return true;
}

/* ---- 3. Exact Integer Q8 Foreground/Background Blend (NEON == scalar bit-exact) --------------- */

void
portrait_blend_u8_row(uint8_t *dst, const uint8_t *fg, const uint8_t *bg,
    const uint8_t *alpha, uint32_t count)
{
	uint32_t i = 0;

	if (dst == NULL || fg == NULL || bg == NULL || alpha == NULL) {
		return;
	}
#if PORTRAIT_NEON
	uint16x8_t v255 = vdupq_n_u16(255u);
	uint16x8_t v127 = vdupq_n_u16(127u);
	uint16x8_t v1   = vdupq_n_u16(1u);

	for (; i + 8u <= count; i += 8u) {
		uint16x8_t vfg = vmovl_u8(vld1_u8(fg + i));
		uint16x8_t vbg = vmovl_u8(vld1_u8(bg + i));
		uint16x8_t va  = vmovl_u8(vld1_u8(alpha + i));
		uint16x8_t via = vsubq_u16(v255, va);
		uint16x8_t num = vmlaq_u16(vmlaq_u16(v127, vfg, va), vbg, via);
		/* Exact integer division by 255 for all 0 <= num <= 65534: (num + 1 + (num >> 8)) >> 8 */
		uint16x8_t q = vshrq_n_u16(vaddq_u16(vaddq_u16(num, v1), vshrq_n_u16(num, 8)), 8);
		vst1_u8(dst + i, vmovn_u16(q));
	}
#endif
	for (; i < count; i++) {
		dst[i] = p_blend_u8_scalar(fg[i], bg[i], alpha[i]);
	}
}

/* ---- 4. 2-Tier Variable-Radius Circular Bokeh (8-tap + 12-tap disc at 1/2 res) ---------------- */

struct disc_tap {
	int32_t dx, dy;
};

/* Background-weighted circular disc kernel on single 1/2-res plane (NEON == scalar bit-exact). */
static void
bokeh_disc_plane(const uint8_t *src, const uint8_t *alpha_half, uint8_t *dst,
    uint32_t hw, uint32_t hh, const struct disc_tap *taps, uint32_t ntaps)
{
	int32_t max_r = 0;

	for (uint32_t t = 0; t < ntaps; t++) {
		int32_t ax = taps[t].dx < 0 ? -taps[t].dx : taps[t].dx;
		int32_t ay = taps[t].dy < 0 ? -taps[t].dy : taps[t].dy;
		if (ax > max_r) max_r = ax;
		if (ay > max_r) max_r = ay;
	}

	for (uint32_t y = 0; y < hh; y++) {
		uint8_t *dr = dst + (size_t)y * hw;
		uint32_t x = 0;

#if PORTRAIT_NEON
		if ((int32_t)y >= max_r && (int32_t)y + max_r < (int32_t)hh &&
		    (int32_t)hw > 2 * max_r + 8) {
			/* Left border */
			for (; (int32_t)x < max_r; x++) {
				uint32_t acc_v = 0, acc_w = 0, unw = 0;
				for (uint32_t t = 0; t < ntaps; t++) {
					uint32_t tx = (uint32_t)p_clamp_s32((int32_t)x + taps[t].dx, 0, (int32_t)hw - 1);
					uint32_t ty = (uint32_t)p_clamp_s32((int32_t)y + taps[t].dy, 0, (int32_t)hh - 1);
					size_t idx = (size_t)ty * hw + tx;
					uint32_t v = src[idx];
					uint32_t w = 255u - (uint32_t)alpha_half[idx];
					acc_v += v * w;
					acc_w += w;
					unw += v;
				}
				dr[x] = (acc_w > 0u) ? (uint8_t)((acc_v + (acc_w >> 1)) / acc_w)
				                     : (uint8_t)((unw + (ntaps >> 1)) / ntaps);
			}

			/* Interior NEON 8-pixel chunks (guaranteed in-bounds for all taps) */
			uint8x8_t v255_8 = vdup_n_u8(255u);
			for (; (int32_t)x + 8 + max_r <= (int32_t)hw; x += 8u) {
				uint32x4_t av_lo = vdupq_n_u32(0), av_hi = vdupq_n_u32(0);
				uint16x8_t aw16  = vdupq_n_u16(0);
				uint16x8_t unw16 = vdupq_n_u16(0);

				for (uint32_t t = 0; t < ntaps; t++) {
					size_t off = (size_t)((int32_t)y + taps[t].dy) * hw + (size_t)((int32_t)x + taps[t].dx);
					uint8x8_t sv = vld1_u8(src + off);
					uint8x8_t bw = vsub_u8(v255_8, vld1_u8(alpha_half + off));
					uint16x8_t prod = vmull_u8(sv, bw);
					av_lo = vaddw_u16(av_lo, vget_low_u16(prod));
					av_hi = vaddw_u16(av_hi, vget_high_u16(prod));
					aw16  = vaddw_u8(aw16, bw);
					unw16 = vaddw_u8(unw16, sv);
				}

				uint32_t av_arr[8];
				uint16_t aw_arr[8], unw_arr[8];
				vst1q_u32(av_arr, av_lo);
				vst1q_u32(av_arr + 4, av_hi);
				vst1q_u16(aw_arr, aw16);
				vst1q_u16(unw_arr, unw16);
				for (uint32_t k = 0; k < 8u; k++) {
					uint32_t w = aw_arr[k];
					dr[x + k] = (w > 0u) ? (uint8_t)((av_arr[k] + (w >> 1)) / w)
					                     : (uint8_t)(((uint32_t)unw_arr[k] + (ntaps >> 1)) / ntaps);
				}
			}
		}
#endif
		for (; x < hw; x++) {
			uint32_t acc_v = 0, acc_w = 0, unw = 0;
			for (uint32_t t = 0; t < ntaps; t++) {
				uint32_t tx = (uint32_t)p_clamp_s32((int32_t)x + taps[t].dx, 0, (int32_t)hw - 1);
				uint32_t ty = (uint32_t)p_clamp_s32((int32_t)y + taps[t].dy, 0, (int32_t)hh - 1);
				size_t idx = (size_t)ty * hw + tx;
				uint32_t v = src[idx];
				uint32_t w = 255u - (uint32_t)alpha_half[idx];
				acc_v += v * w;
				acc_w += w;
				unw += v;
			}
			dr[x] = (acc_w > 0u) ? (uint8_t)((acc_v + (acc_w >> 1)) / acc_w)
			                     : (uint8_t)((unw + (ntaps >> 1)) / ntaps);
		}
	}
}

static void
combine_two_tier_bokeh(const uint8_t *t1, const uint8_t *t2, const uint8_t *alpha_half,
    uint8_t *out, uint32_t count)
{
	/* alpha >= 128 -> pure Tier 1 (8-tap); alpha < 128 -> smooth blend Tier 1 -> Tier 2 (12-tap) */
	for (uint32_t i = 0; i < count; i++) {
		uint8_t a = alpha_half[i];
		if (a >= 128u) {
			out[i] = t1[i];
		} else {
			uint32_t w2 = (128u - (uint32_t)a) * 2u;
			if (w2 > 255u) w2 = 255u;
			out[i] = p_blend_u8_scalar(t2[i], t1[i], (uint8_t)w2);
		}
	}
}

static void
upsample_bilerp_u8(const uint8_t *src, uint32_t sw, uint32_t sh,
    uint8_t *dst, uint32_t dw, uint32_t dh)
{
	for (uint32_t y = 0; y < dh; y++) {
		uint32_t gy_q8 = (sh > 1u && dh > 1u) ?
		    (uint32_t)(((uint64_t)y * (uint64_t)(sh - 1u) * 256ULL) / (uint64_t)(dh - 1u)) : 0u;
		uint32_t y0 = gy_q8 >> 8;
		uint32_t y1 = (y0 + 1u < sh) ? (y0 + 1u) : (sh - 1u);
		uint32_t fy = gy_q8 & 255u;
		const uint8_t *r0 = src + (size_t)y0 * sw;
		const uint8_t *r1 = src + (size_t)y1 * sw;
		uint8_t *dr = dst + (size_t)y * dw;

		for (uint32_t x = 0; x < dw; x++) {
			uint32_t gx_q8 = (sw > 1u && dw > 1u) ?
			    (uint32_t)(((uint64_t)x * (uint64_t)(sw - 1u) * 256ULL) / (uint64_t)(dw - 1u)) : 0u;
			uint32_t x0 = gx_q8 >> 8;
			uint32_t x1 = (x0 + 1u < sw) ? (x0 + 1u) : (sw - 1u);
			uint32_t fx = gx_q8 & 255u;

			uint32_t top = (uint32_t)r0[x0] * (256u - fx) + (uint32_t)r0[x1] * fx;
			uint32_t bot = (uint32_t)r1[x0] * (256u - fx) + (uint32_t)r1[x1] * fx;
			uint32_t val = (top * (256u - fy) + bot * fy + 32768u) >> 16;
			dr[x] = (uint8_t)(val > 255u ? 255u : val);
		}
	}
}

bool
portrait_apply_bokeh_nv12(uint8_t *y, size_t y_stride, uint8_t *uv, size_t uv_stride,
    uint32_t width, uint32_t height, const uint8_t *ext_matte,
    const struct portrait_params *params, uint8_t *matte_out)
{
	struct portrait_params cfg;
	uint32_t hw, hh;
	uint8_t *raw_matte = NULL, *ref_matte = NULL, *alpha_half = NULL;
	uint8_t *y_half = NULL, *y_t1 = NULL, *y_t2 = NULL, *y_bokeh_h = NULL, *y_bokeh_full = NULL;
	uint8_t *cb_src = NULL, *cr_src = NULL, *cb_t1 = NULL, *cb_t2 = NULL, *cb_bg = NULL;
	uint8_t *cr_t1 = NULL, *cr_t2 = NULL, *cr_bg = NULL;
	uint8_t *cb_out = NULL, *cr_out = NULL;
	bool ok = false;

	if (y == NULL || width < 8u || height < 8u || y_stride < width) {
		return false;
	}
	memset(&cfg, 0, sizeof(cfg));
	cfg.af_window[0] = 0.3f; cfg.af_window[1] = 0.3f;
	cfg.af_window[2] = 0.7f; cfg.af_window[3] = 0.7f;
	cfg.fgf_radius = 4u;
	cfg.fgf_eps = 0.004f;
	if (params != NULL) {
		cfg = *params;
		if (cfg.fgf_radius == 0u) cfg.fgf_radius = 4u;
		if (cfg.fgf_eps <= 0.0f) cfg.fgf_eps = 0.004f;
	}

	hw = width / 2u;
	hh = height / 2u;
	size_t full_n = (size_t)width * height;
	size_t half_n = (size_t)hw * hh;

	raw_matte    = malloc(full_n);
	ref_matte    = malloc(full_n);
	alpha_half   = malloc(half_n);
	y_half       = malloc(half_n);
	y_t1         = malloc(half_n);
	y_t2         = malloc(half_n);
	y_bokeh_h    = malloc(half_n);
	y_bokeh_full = malloc(full_n);
	if (!raw_matte || !ref_matte || !alpha_half || !y_half ||
	    !y_t1 || !y_t2 || !y_bokeh_h || !y_bokeh_full) {
		goto cleanup;
	}

	/* 1. External matte OR smooth elliptical mask from af_window */
	if (ext_matte != NULL) {
		memcpy(raw_matte, ext_matte, full_n);
	} else {
		portrait_synth_ellipse_matte(raw_matte, width, height, cfg.af_window);
	}

	/* 2. Refine matte via 1/4-res Fast Guided Filter against luminance Y */
	if (cfg.skip_fgf) {
		memcpy(ref_matte, raw_matte, full_n);
	} else if (!portrait_refine_matte(y, y_stride, raw_matte, ref_matte,
	    width, height, cfg.fgf_radius, cfg.fgf_eps)) {
		goto cleanup;
	}
	if (matte_out != NULL) {
		memcpy(matte_out, ref_matte, full_n);
	}

	/* 3. Build 1/2-res Y and matte, plus 2-tier 8-tap + 12-tap circular disc kernels */
	p_downsample_2x2(y, width, height, y_stride, y_half, hw, hh, hw);
	p_downsample_2x2(ref_matte, width, height, width, alpha_half, hw, hh, hw);

	uint32_t min_dim = hw < hh ? hw : hh;
	int32_t r1 = (int32_t)(cfg.bokeh_r1 > 0u ? cfg.bokeh_r1 : (min_dim / 24u < 2u ? 2u : min_dim / 24u));
	int32_t r2 = (int32_t)(cfg.bokeh_r2 > 0u ? cfg.bokeh_r2 : (uint32_t)(r1 * 2));
	if (r1 > 16) r1 = 16;
	if (r2 > 32) r2 = 32;
	int32_t d1 = (r1 * 181 + 128) >> 8;
	int32_t d2 = (r2 * 181 + 128) >> 8;
	if (d1 < 1) d1 = 1;
	if (d2 < 1) d2 = 1;

	const struct disc_tap taps8[8] = {
		{  r1,   0 }, { -r1,   0 }, {   0,  r1 }, {   0, -r1 },
		{  d1,  d1 }, { -d1,  d1 }, {  d1, -d1 }, { -d1, -d1 },
	};
	const struct disc_tap taps12[12] = {
		{  r1,   0 }, { -r1,   0 }, {   0,  r1 }, {   0, -r1 },
		{  r2,   0 }, { -r2,   0 }, {   0,  r2 }, {   0, -r2 },
		{  d2,  d2 }, { -d2,  d2 }, {  d2, -d2 }, { -d2, -d2 },
	};

	bokeh_disc_plane(y_half, alpha_half, y_t1, hw, hh, taps8, 8u);
	bokeh_disc_plane(y_half, alpha_half, y_t2, hw, hh, taps12, 12u);
	combine_two_tier_bokeh(y_t1, y_t2, alpha_half, y_bokeh_h, (uint32_t)half_n);
	upsample_bilerp_u8(y_bokeh_h, hw, hh, y_bokeh_full, width, height);

	/* 4. Blend full-res Y with bokeh Y using exact (fg * a + bg * (255 - a) + 127) / 255 */
	for (uint32_t row = 0; row < height; row++) {
		uint8_t *yr = y + (size_t)row * y_stride;
		const uint8_t *br = y_bokeh_full + (size_t)row * width;
		const uint8_t *ar = ref_matte + (size_t)row * width;
		portrait_blend_u8_row(yr, yr, br, ar, width);
	}

	/* 5. Apply matching 2-tier circular bokeh + exact blend to NV12 UV (already 1/2 res) */
	if (uv != NULL && uv_stride >= (size_t)hw * 2u) {
		cb_src = malloc(half_n); cr_src = malloc(half_n);
		cb_t1  = malloc(half_n); cb_t2  = malloc(half_n); cb_bg = malloc(half_n);
		cr_t1  = malloc(half_n); cr_t2  = malloc(half_n); cr_bg = malloc(half_n);
		cb_out = malloc(half_n); cr_out = malloc(half_n);
		if (!cb_src || !cr_src || !cb_t1 || !cb_t2 || !cb_bg ||
		    !cr_t1 || !cr_t2 || !cr_bg || !cb_out || !cr_out) {
			goto cleanup;
		}
		for (uint32_t row = 0; row < hh; row++) {
			const uint8_t *uvr = uv + (size_t)row * uv_stride;
			uint8_t *cb = cb_src + (size_t)row * hw;
			uint8_t *cr = cr_src + (size_t)row * hw;
			for (uint32_t x = 0; x < hw; x++) {
				cb[x] = uvr[2u * x];
				cr[x] = uvr[2u * x + 1u];
			}
		}
		bokeh_disc_plane(cb_src, alpha_half, cb_t1, hw, hh, taps8, 8u);
		bokeh_disc_plane(cb_src, alpha_half, cb_t2, hw, hh, taps12, 12u);
		combine_two_tier_bokeh(cb_t1, cb_t2, alpha_half, cb_bg, (uint32_t)half_n);

		bokeh_disc_plane(cr_src, alpha_half, cr_t1, hw, hh, taps8, 8u);
		bokeh_disc_plane(cr_src, alpha_half, cr_t2, hw, hh, taps12, 12u);
		combine_two_tier_bokeh(cr_t1, cr_t2, alpha_half, cr_bg, (uint32_t)half_n);

		portrait_blend_u8_row(cb_out, cb_src, cb_bg, alpha_half, (uint32_t)half_n);
		portrait_blend_u8_row(cr_out, cr_src, cr_bg, alpha_half, (uint32_t)half_n);

		for (uint32_t row = 0; row < hh; row++) {
			uint8_t *uvr = uv + (size_t)row * uv_stride;
			const uint8_t *cb = cb_out + (size_t)row * hw;
			const uint8_t *cr = cr_out + (size_t)row * hw;
			for (uint32_t x = 0; x < hw; x++) {
				uvr[2u * x]      = cb[x];
				uvr[2u * x + 1u] = cr[x];
			}
		}
	}

	ok = true;

cleanup:
	free(raw_matte); free(ref_matte); free(alpha_half);
	free(y_half); free(y_t1); free(y_t2); free(y_bokeh_h); free(y_bokeh_full);
	free(cb_src); free(cr_src); free(cb_t1); free(cb_t2); free(cb_bg);
	free(cr_t1); free(cr_t2); free(cr_bg); free(cb_out); free(cr_out);
	return ok;
}
