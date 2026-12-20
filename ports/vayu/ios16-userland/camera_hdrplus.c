/*
 * camera_hdrplus.c — HakiOS Round f40 (N05) GCam HDR+ Burst Align/Merge,
 * Edge-Preserving Fast Guided Filter Local Tone Mapping, RWCISP03 Profile Loader,
 * and Hardened 0.5x <-> 1x DualWide State Machine.
 *
 * BIT-EXACT NEON == SCALAR INVARIANT:
 * Every NEON kernel (#if HDRPLUS_NEON) computes the exact same integer arithmetic
 * as its scalar fallback (#else), verified byte-for-byte in test_n05_camera_f40.
 */
#include "camera_hdrplus.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__ARM_NEON) && !defined(CAMERA_ISP_NO_NEON)
#include <arm_neon.h>
#define HDRPLUS_NEON 1
#else
#define HDRPLUS_NEON 0
#endif

/* ---- Internal helpers ------------------------------------------------------------------------- */

static inline int32_t
clamp_s32(int32_t v, int32_t lo, int32_t hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

static inline uint32_t
clamp_u32(uint32_t v, uint32_t lo, uint32_t hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

static inline float
clamp_f32(float v, float lo, float hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

static inline uint32_t
rd_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void
wr_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline float
rd_lef32(const uint8_t *p)
{
	uint32_t u = rd_le32(p);
	float f = 0.0f;
	memcpy(&f, &u, sizeof(f));
	return f;
}

static inline void
wr_lef32(uint8_t *p, float f)
{
	uint32_t u = 0;
	memcpy(&u, &f, sizeof(u));
	wr_le32(p, u);
}

static inline uint16_t
raw10_px(const uint8_t *line, uint32_t x)
{
	const uint8_t *g = line + (size_t)(x >> 2) * 5u;
	uint32_t shift = (x & 3u) * 2u;
	return (uint16_t)(((uint32_t)g[x & 3u] << 2) | (((uint32_t)g[4] >> shift) & 3u));
}

/* Map Bayer pattern (0=RGGB,1=GRBG,2=GBRG,3=BGGR) + site ((y&1)<<1)|(x&1) -> channel (0=R,1=Gr,2=Gb,3=B). */
static inline uint32_t
bayer_site_to_ch(uint32_t bayer, uint32_t site)
{
	static const uint8_t map[4][4] = {
		{ 0, 1, 2, 3 }, /* RGGB */
		{ 1, 0, 3, 2 }, /* GRBG */
		{ 2, 3, 0, 1 }, /* GBRG */
		{ 3, 2, 1, 0 }, /* BGGR */
	};
	return map[bayer & 3u][site & 3u];
}

/* Clamp shifted coordinate preserving parity (x & 1) so Bayer CFA phase is NEVER inverted! */
static inline uint32_t
clamp_even_parity(int32_t pos, uint32_t dim, uint32_t parity)
{
	if (pos < 0) {
		return parity;
	}
	if ((uint32_t)pos >= dim) {
		uint32_t max_even = (dim >= 2u) ? ((dim - 2u) & ~1u) : 0u;
		uint32_t c = max_even | parity;
		return c < dim ? c : (dim > 0u ? dim - 1u : 0u);
	}
	return (uint32_t)pos;
}

/* ---- 1. Boot-arg parser (strictly opt-in, ALL default 0; Bug 1 fix: cam_gcam_lut= at +13) ------ */

static bool
bootarg_flag_eq1(const char *bootargs, const char *key)
{
	size_t klen;
	const char *p;

	if (bootargs == NULL || key == NULL) {
		return false;
	}
	klen = strlen(key);
	p = bootargs;
	while (*p != '\0') {
		while (*p != '\0' && isspace((unsigned char)*p)) {
			p++;
		}
		const char *tok = p;
		while (*p != '\0' && !isspace((unsigned char)*p)) {
			p++;
		}
		size_t tlen = (size_t)(p - tok);
		if (tlen == klen + 2u && memcmp(tok, key, klen) == 0 && tok[klen] == '=') {
			if (tok[klen + 1u] == '1') {
				return true;
			}
			if (tok[klen + 1u] == '0') {
				return false;
			}
		}
	}
	return false;
}

void
vayu_cam_f40_boot_parse(const char *bootargs, struct vayu_cam_f40_boot_cfg *cfg)
{
	const char *at;
	char *end = NULL;

	if (cfg == NULL) {
		return;
	}
	memset(cfg, 0, sizeof(*cfg));
	cfg->gcam_lut_index = -1;
	cfg->gcam_lut_amount = 1.0f;
	if (bootargs == NULL) {
		return;
	}
	cfg->gcam_hdrplus = bootarg_flag_eq1(bootargs, "vayu_gcam_hdrplus");
	cfg->gcam_ltm = bootarg_flag_eq1(bootargs, "vayu_gcam_ltm");
	cfg->portrait_bokeh = bootarg_flag_eq1(bootargs, "vayu_portrait_bokeh");
	cfg->cam_05x_harden = bootarg_flag_eq1(bootargs, "vayu_cam_05x_harden");

	/* Bug 1 fix: strlen("cam_gcam_lut=") == 13 (was erroneously at + 10 in camera_isp_gcam.c:1546) */
	at = strstr(bootargs, "cam_gcam_lut=");
	if (at != NULL) {
		long v = strtol(at + 13, &end, 10);
		if (end != at + 13 && v >= 0 && v < 9) {
			cfg->gcam_lut_index = (int)v;
			const char *am = strstr(bootargs, "cam_style_amount=");
			if (am != NULL) {
				char *aend = NULL;
				float a = strtof(am + 17, &aend);
				if (aend != am + 17) {
					cfg->gcam_lut_amount = clamp_f32(a, 0.0f, 1.5f);
				}
			}
		}
	}
}

/* ---- 2. RWCISP02 / RWCISP03 Sensor Profile & Binary Loader ------------------------------------ */

void
hdrplus_profile_defaults(uint32_t sensor_id, struct hdrplus_sensor_profile *out)
{
	static const float ident[9] = {
		1.0f, 0.0f, 0.0f,
		0.0f, 1.0f, 0.0f,
		0.0f, 0.0f, 1.0f,
	};
	/* D65 / A fallback CCMs (W05 Sony IMX582/IMX586 family baseline) */
	static const float imx582_d65[9] = {
		 1.60f, -0.52f, -0.08f,
		-0.23f,  1.60f, -0.37f,
		-0.04f, -0.55f,  1.59f,
	};
	static const float imx582_a[9] = {
		 1.55f, -0.44f, -0.11f,
		-0.29f,  1.61f, -0.32f,
		-0.03f, -0.72f,  1.75f,
	};
	float alpha = 1.8f;
	float beta = 20.0f;
	uint32_t bayer = HDRPLUS_BAYER_RGGB;

	if (out == NULL) {
		return;
	}
	memset(out, 0, sizeof(*out));
	out->version = HDRPLUS_PROFILE_VER;
	out->sensor_id = sensor_id;

	if (sensor_id == HDRPLUS_SENSOR_S5K3T2) {
		bayer = HDRPLUS_BAYER_GRBG;
		alpha = 2.4f;
		beta = 32.0f;
	} else if (sensor_id == HDRPLUS_SENSOR_OV8856) {
		bayer = HDRPLUS_BAYER_BGGR;
		alpha = 3.0f;
		beta = 44.0f;
	} else {
		/* IMX582 (sensor_id == 1) and generic default */
		bayer = HDRPLUS_BAYER_RGGB;
		alpha = 1.8f;
		beta = 20.0f;
	}

	out->bayer = bayer;
	out->white_level = 1023u;
	out->flags = 0u;
	for (int c = 0; c < 4; c++) {
		out->black_level[c] = 64u;
		out->noise_alpha[c] = alpha;
		out->noise_beta[c] = beta;
	}
	memcpy(out->color_matrix_d65, imx582_d65, sizeof(imx582_d65));
	memcpy(out->color_matrix_a, imx582_a, sizeof(imx582_a));
	memcpy(out->forward_matrix_d65, ident, sizeof(ident));
	memcpy(out->forward_matrix_a, ident, sizeof(ident));
	out->ltm_strength = 0.45f;
	out->ltm_eps = 0.02f;
	out->ltm_shadow_floor = 24.0f;
}

bool
hdrplus_profile_pack(const struct hdrplus_sensor_profile *p, uint8_t out[HDRPLUS_PROFILE_BYTES])
{
	uint8_t *w = out;

	if (p == NULL || out == NULL) {
		return false;
	}
	memcpy(w, HDRPLUS_PROFILE_MAGIC, 4); w += 4;
	wr_le32(w, p->version); w += 4;
	wr_le32(w, p->sensor_id); w += 4;
	wr_le32(w, p->bayer); w += 4;
	for (int i = 0; i < 4; i++) { wr_le32(w, p->black_level[i]); w += 4; }
	wr_le32(w, p->white_level); w += 4;
	wr_le32(w, p->flags); w += 4;
	for (int i = 0; i < 4; i++) { wr_lef32(w, p->noise_alpha[i]); w += 4; }
	for (int i = 0; i < 4; i++) { wr_lef32(w, p->noise_beta[i]); w += 4; }
	for (int i = 0; i < 9; i++) { wr_lef32(w, p->color_matrix_d65[i]); w += 4; }
	for (int i = 0; i < 9; i++) { wr_lef32(w, p->color_matrix_a[i]); w += 4; }
	for (int i = 0; i < 9; i++) { wr_lef32(w, p->forward_matrix_d65[i]); w += 4; }
	for (int i = 0; i < 9; i++) { wr_lef32(w, p->forward_matrix_a[i]); w += 4; }
	wr_lef32(w, p->ltm_strength); w += 4;
	wr_lef32(w, p->ltm_eps); w += 4;
	wr_lef32(w, p->ltm_shadow_floor); w += 4;
	wr_le32(w, 0u); w += 4;
	wr_le32(w, 0u); w += 4;
	return (size_t)(w - out) == HDRPLUS_PROFILE_BYTES;
}

bool
hdrplus_profile_unpack(const uint8_t in[HDRPLUS_PROFILE_BYTES], struct hdrplus_sensor_profile *out)
{
	const uint8_t *r = in;

	if (in == NULL || out == NULL) {
		return false;
	}
	if (memcmp(r, HDRPLUS_PROFILE_MAGIC, 4) != 0) {
		return false;
	}
	r += 4;
	memset(out, 0, sizeof(*out));
	out->version = rd_le32(r); r += 4;
	if (out->version != HDRPLUS_PROFILE_VER) {
		return false;
	}
	out->sensor_id = rd_le32(r); r += 4;
	out->bayer = rd_le32(r); r += 4;
	if (out->bayer > 3u) {
		return false;
	}
	for (int i = 0; i < 4; i++) { out->black_level[i] = rd_le32(r); r += 4; }
	out->white_level = rd_le32(r); r += 4;
	out->flags = rd_le32(r); r += 4;
	for (int i = 0; i < 4; i++) { out->noise_alpha[i] = rd_lef32(r); r += 4; }
	for (int i = 0; i < 4; i++) { out->noise_beta[i] = rd_lef32(r); r += 4; }
	for (int i = 0; i < 9; i++) { out->color_matrix_d65[i] = rd_lef32(r); r += 4; }
	for (int i = 0; i < 9; i++) { out->color_matrix_a[i] = rd_lef32(r); r += 4; }
	for (int i = 0; i < 9; i++) { out->forward_matrix_d65[i] = rd_lef32(r); r += 4; }
	for (int i = 0; i < 9; i++) { out->forward_matrix_a[i] = rd_lef32(r); r += 4; }
	out->ltm_strength = rd_lef32(r); r += 4;
	out->ltm_eps = rd_lef32(r); r += 4;
	out->ltm_shadow_floor = rd_lef32(r); r += 4;
	r += 8; /* reserved[2] */
	return (size_t)(r - in) == HDRPLUS_PROFILE_BYTES && out->white_level > 0u;
}

static bool
skip_tune_set(const uint8_t **pp, const uint8_t *end, size_t floats, uint32_t *lights_out)
{
	const uint8_t *p = *pp;
	uint32_t lights;

	if ((size_t)(end - p) < 4u) {
		return false;
	}
	lights = rd_le32(p);
	p += 4;
	if (lights > 64u) {
		return false;
	}
	for (uint32_t i = 0; i < lights; i++) {
		uint32_t ccts;
		size_t entry_bytes = (2u + floats) * 4u;

		if ((size_t)(end - p) < 12u) {
			return false;
		}
		ccts = rd_le32(p + 8);
		p += 12;
		if (ccts > 64u) {
			return false;
		}
		if ((size_t)(end - p) < (size_t)ccts * entry_bytes) {
			return false;
		}
		p += (size_t)ccts * entry_bytes;
	}
	*pp = p;
	if (lights_out != NULL) {
		*lights_out = lights;
	}
	return true;
}

bool
hdrplus_load_tuning_mem(const uint8_t *buf, size_t len, uint32_t sensor_id,
    struct hdrplus_tuning_meta *out)
{
	const uint8_t *p, *end;
	uint32_t ver = 0;
	uint32_t ccm_l = 0, lsc_l = 0, refs = 0;

	if (buf == NULL || out == NULL || len < 8u) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	if (memcmp(buf, HDRPLUS_MAGIC_V2, 8) == 0) {
		ver = 2u;
	} else if (memcmp(buf, HDRPLUS_MAGIC_V3, 8) == 0) {
		ver = 3u;
	} else {
		return false;
	}
	p = buf + 8;
	end = buf + len;
	if (!skip_tune_set(&p, end, 9u, &ccm_l)) {
		return false;
	}
	if (!skip_tune_set(&p, end, 4u * 17u * 13u, &lsc_l)) {
		return false;
	}
	if ((size_t)(end - p) < 4u) {
		return false;
	}
	refs = rd_le32(p);
	p += 4;
	if (refs > 16u || (size_t)(end - p) < (size_t)refs * 12u) {
		return false;
	}
	p += (size_t)refs * 12u;

	out->format_version = ver;
	out->ccm_lights = ccm_l;
	out->lsc_lights = lsc_l;
	out->refs = refs;

	if (ver == 3u) {
		if ((size_t)(end - p) < HDRPLUS_PROFILE_BYTES) {
			return false;
		}
		if (!hdrplus_profile_unpack(p, &out->profile)) {
			return false;
		}
		out->has_v3_profile = true;
	} else {
		hdrplus_profile_defaults(sensor_id, &out->profile);
		out->has_v3_profile = false;
	}
	return true;
}

bool
hdrplus_load_tuning_file(const char *path, uint32_t sensor_id, struct hdrplus_tuning_meta *out)
{
	FILE *fp;
	long fsz;
	uint8_t *buf;
	bool ok;

	if (path == NULL || out == NULL) {
		return false;
	}
	fp = fopen(path, "rb");
	if (fp == NULL) {
		return false;
	}
	if (fseek(fp, 0, SEEK_END) != 0) {
		fclose(fp);
		return false;
	}
	fsz = ftell(fp);
	if (fsz <= 8 || fsz > (16L << 20) || fseek(fp, 0, SEEK_SET) != 0) {
		fclose(fp);
		return false;
	}
	buf = malloc((size_t)fsz);
	if (buf == NULL) {
		fclose(fp);
		return false;
	}
	ok = fread(buf, 1, (size_t)fsz, fp) == (size_t)fsz;
	fclose(fp);
	if (ok) {
		ok = hdrplus_load_tuning_mem(buf, (size_t)fsz, sensor_id, out);
	}
	free(buf);
	return ok;
}

/* ---- 3. 3-Level Quarter-Res Green/Luma Pyramid (NEON == scalar bit-exact) --------------------- */

void
hdrplus_downsample_2x2(const uint8_t *src, uint32_t src_w, uint32_t src_h, size_t src_stride,
    uint8_t *dst, uint32_t dst_w, uint32_t dst_h, size_t dst_stride)
{
	if (src == NULL || dst == NULL || dst_w == 0u || dst_h == 0u) {
		return;
	}
	for (uint32_t y = 0; y < dst_h; y++) {
		uint32_t sy0 = (2u * y < src_h) ? (2u * y) : (src_h - 1u);
		uint32_t sy1 = (2u * y + 1u < src_h) ? (2u * y + 1u) : (src_h - 1u);
		const uint8_t *r0 = src + (size_t)sy0 * src_stride;
		const uint8_t *r1 = src + (size_t)sy1 * src_stride;
		uint8_t *d = dst + (size_t)y * dst_stride;
		uint32_t x = 0;

#if HDRPLUS_NEON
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

static void
unpack_raw10_row_u16(const uint8_t *line, uint32_t width, uint16_t *out)
{
	uint32_t x = 0;

	for (; x + 4u <= width; x += 4u) {
		const uint8_t *g = line + (size_t)(x >> 2) * 5u;
		uint8_t p = g[4];
		out[x + 0u] = (uint16_t)(((uint32_t)g[0] << 2) | (p & 3u));
		out[x + 1u] = (uint16_t)(((uint32_t)g[1] << 2) | ((p >> 2) & 3u));
		out[x + 2u] = (uint16_t)(((uint32_t)g[2] << 2) | ((p >> 4) & 3u));
		out[x + 3u] = (uint16_t)(((uint32_t)g[3] << 2) | ((p >> 6) & 3u));
	}
	for (; x < width; x++) {
		out[x] = raw10_px(line, x);
	}
}

bool
hdrplus_pyramid_build(const struct hdrplus_raw_frame *f, struct hdrplus_pyramid *pyr)
{
	uint32_t w, h;
	uint16_t *row0 = NULL, *row1 = NULL;
	bool g_diag_01; /* true for RGGB (0) and BGGR (3): greens at (0,1) & (1,0) */
	uint16_t black;

	if (f == NULL || pyr == NULL || f->raw == NULL || f->width < 16u || f->height < 16u) {
		return false;
	}
	memset(pyr, 0, sizeof(*pyr));
	w = f->width & ~1u;
	h = f->height & ~1u;
	pyr->w0 = w / 2u;
	pyr->h0 = h / 2u;
	pyr->w1 = pyr->w0 / 2u;
	pyr->h1 = pyr->h0 / 2u;
	pyr->w2 = pyr->w1 / 2u;
	pyr->h2 = pyr->h1 / 2u;
	if (pyr->w2 < 2u || pyr->h2 < 2u) {
		return false;
	}

	pyr->l0 = malloc((size_t)pyr->w0 * pyr->h0);
	pyr->l1 = malloc((size_t)pyr->w1 * pyr->h1);
	pyr->l2 = malloc((size_t)pyr->w2 * pyr->h2);
	row0 = malloc((size_t)w * sizeof(uint16_t));
	row1 = malloc((size_t)w * sizeof(uint16_t));
	if (pyr->l0 == NULL || pyr->l1 == NULL || pyr->l2 == NULL || row0 == NULL || row1 == NULL) {
		free(row0);
		free(row1);
		hdrplus_pyramid_free(pyr);
		return false;
	}

	g_diag_01 = ((f->bayer & 3u) == HDRPLUS_BAYER_RGGB || (f->bayer & 3u) == HDRPLUS_BAYER_BGGR);
	black = (uint16_t)(f->black > 1023u ? 1023u : f->black);

	for (uint32_t cy = 0; cy < pyr->h0; cy++) {
		const uint8_t *r0 = f->raw + (size_t)(2u * cy) * f->stride;
		const uint8_t *r1 = f->raw + (size_t)(2u * cy + 1u) * f->stride;
		uint8_t *dst = pyr->l0 + (size_t)cy * pyr->w0;
		uint32_t cx = 0;

		unpack_raw10_row_u16(r0, w, row0);
		unpack_raw10_row_u16(r1, w, row1);

#if HDRPLUS_NEON
		uint16x8_t vblack = vdupq_n_u16(black);
		uint16x8_t vmax = vdupq_n_u16(1023u);
		for (; cx + 8u <= pyr->w0; cx += 8u) {
			uint16x8x2_t p0 = vld2q_u16(row0 + (size_t)2u * cx);
			uint16x8x2_t p1 = vld2q_u16(row1 + (size_t)2u * cx);
			uint16x8_t gr = g_diag_01 ? p0.val[1] : p0.val[0];
			uint16x8_t gb = g_diag_01 ? p1.val[0] : p1.val[1];
			gr = vminq_u16(vqsubq_u16(gr, vblack), vmax);
			gb = vminq_u16(vqsubq_u16(gb, vblack), vmax);
			uint16x8_t sum = vaddq_u16(gr, gb);
			/* ((gr + gb) >> 1) >> 2 == (gr + gb) >> 3 */
			vst1_u8(dst + cx, vshrn_n_u16(sum, 3));
		}
#endif
		for (; cx < pyr->w0; cx++) {
			uint16_t g0 = g_diag_01 ? row0[2u * cx + 1u] : row0[2u * cx];
			uint16_t g1 = g_diag_01 ? row1[2u * cx] : row1[2u * cx + 1u];
			uint32_t gr = (g0 > black) ? (uint32_t)(g0 - black) : 0u;
			uint32_t gb = (g1 > black) ? (uint32_t)(g1 - black) : 0u;
			if (gr > 1023u) gr = 1023u;
			if (gb > 1023u) gb = 1023u;
			dst[cx] = (uint8_t)(((gr + gb) >> 1) >> 2);
		}
	}

	free(row0);
	free(row1);

	hdrplus_downsample_2x2(pyr->l0, pyr->w0, pyr->h0, pyr->w0, pyr->l1, pyr->w1, pyr->h1, pyr->w1);
	hdrplus_downsample_2x2(pyr->l1, pyr->w1, pyr->h1, pyr->w1, pyr->l2, pyr->w2, pyr->h2, pyr->w2);
	return true;
}

void
hdrplus_pyramid_free(struct hdrplus_pyramid *pyr)
{
	if (pyr == NULL) {
		return;
	}
	free(pyr->l0);
	free(pyr->l1);
	free(pyr->l2);
	memset(pyr, 0, sizeof(*pyr));
}

/* ---- 4. Coarse-to-Fine 16x16 Tile NEON SAD Alignment (NEON == scalar bit-exact) --------------- */

static uint32_t
sad_block_u8(const uint8_t *ref, uint32_t rw, uint32_t rh,
    const uint8_t *alt, uint32_t aw, uint32_t ah,
    int32_t rx, int32_t ry, int32_t ax, int32_t ay, uint32_t bw, uint32_t bh)
{
	/* Fast interior path when both blocks lie completely inside bounds */
	if (rx >= 0 && ry >= 0 && ax >= 0 && ay >= 0 &&
	    (uint32_t)rx + bw <= rw && (uint32_t)ry + bh <= rh &&
	    (uint32_t)ax + bw <= aw && (uint32_t)ay + bh <= ah) {
		const uint8_t *rp = ref + (size_t)ry * rw + (size_t)rx;
		const uint8_t *ap = alt + (size_t)ay * aw + (size_t)ax;

#if HDRPLUS_NEON
		if (bw == 16u) {
			uint32x4_t acc32 = vdupq_n_u32(0);
			for (uint32_t j = 0; j < bh; j++) {
				uint8x16_t d = vabdq_u8(vld1q_u8(rp + (size_t)j * rw),
				                        vld1q_u8(ap + (size_t)j * aw));
				uint16x8_t s16 = vpaddlq_u8(d);
				acc32 = vpadalq_u16(acc32, s16);
			}
			uint32_t lanes[4];
			vst1q_u32(lanes, acc32);
			return lanes[0] + lanes[1] + lanes[2] + lanes[3];
		}
		if (bw == 8u && bh <= 16u) {
			uint16x8_t acc16 = vdupq_n_u16(0);
			for (uint32_t j = 0; j < bh; j++) {
				acc16 = vabal_u8(acc16,
				                 vld1_u8(rp + (size_t)j * rw),
				                 vld1_u8(ap + (size_t)j * aw));
			}
			uint16_t lanes[8];
			vst1q_u16(lanes, acc16);
			return (uint32_t)lanes[0] + lanes[1] + lanes[2] + lanes[3] +
			       lanes[4] + lanes[5] + lanes[6] + lanes[7];
		}
#endif
		uint32_t sum = 0;
		for (uint32_t j = 0; j < bh; j++) {
			const uint8_t *rr = rp + (size_t)j * rw;
			const uint8_t *aa = ap + (size_t)j * aw;
			for (uint32_t i = 0; i < bw; i++) {
				int32_t d = (int32_t)rr[i] - (int32_t)aa[i];
				sum += (uint32_t)(d < 0 ? -d : d);
			}
		}
		return sum;
	}

	/* Border-clamped fallback (exact integer SAD) */
	uint32_t sum = 0;
	for (uint32_t j = 0; j < bh; j++) {
		int32_t ryy = clamp_s32(ry + (int32_t)j, 0, (int32_t)rh - 1);
		int32_t ayy = clamp_s32(ay + (int32_t)j, 0, (int32_t)ah - 1);
		const uint8_t *rr = ref + (size_t)ryy * rw;
		const uint8_t *aa = alt + (size_t)ayy * aw;
		for (uint32_t i = 0; i < bw; i++) {
			int32_t rxx = clamp_s32(rx + (int32_t)i, 0, (int32_t)rw - 1);
			int32_t axx = clamp_s32(ax + (int32_t)i, 0, (int32_t)aw - 1);
			int32_t d = (int32_t)rr[rxx] - (int32_t)aa[axx];
			sum += (uint32_t)(d < 0 ? -d : d);
		}
	}
	return sum;
}

static void
search_level(const uint8_t *ref, uint32_t rw, uint32_t rh,
    const uint8_t *alt, uint32_t aw, uint32_t ah,
    int32_t rx, int32_t ry, uint32_t bw, uint32_t bh,
    int32_t init_dx, int32_t init_dy, int32_t radius,
    int32_t *out_dx, int32_t *out_dy, uint32_t *out_sad)
{
	int32_t best_dx = init_dx;
	int32_t best_dy = init_dy;
	uint32_t best_sad = sad_block_u8(ref, rw, rh, alt, aw, ah,
	    rx, ry, rx + init_dx, ry + init_dy, bw, bh);

	for (int32_t dy = -radius; dy <= radius; dy++) {
		for (int32_t dx = -radius; dx <= radius; dx++) {
			int32_t cdx = init_dx + dx;
			int32_t cdy = init_dy + dy;
			uint32_t s = sad_block_u8(ref, rw, rh, alt, aw, ah,
			    rx, ry, rx + cdx, ry + cdy, bw, bh);
			/* Strictly smaller SAD wins; exact tie breaks deterministically toward smaller shift */
			if (s < best_sad ||
			    (s == best_sad &&
			     (abs(cdx) + abs(cdy)) < (abs(best_dx) + abs(best_dy)))) {
				best_sad = s;
				best_dx = cdx;
				best_dy = cdy;
			}
		}
	}
	*out_dx = best_dx;
	*out_dy = best_dy;
	if (out_sad != NULL) {
		*out_sad = best_sad;
	}
}

bool
hdrplus_align_tiles(const struct hdrplus_pyramid *ref, const struct hdrplus_pyramid *alt,
    struct hdrplus_align_grid *out)
{
	uint32_t tx_n, ty_n;

	if (ref == NULL || alt == NULL || out == NULL ||
	    ref->l0 == NULL || alt->l0 == NULL ||
	    ref->w0 != alt->w0 || ref->h0 != alt->h0) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	tx_n = (ref->w0 + HDRPLUS_TILE_L0 - 1u) / HDRPLUS_TILE_L0;
	ty_n = (ref->h0 + HDRPLUS_TILE_L0 - 1u) / HDRPLUS_TILE_L0;
	out->shifts = calloc((size_t)tx_n * ty_n, sizeof(*out->shifts));
	if (out->shifts == NULL) {
		return false;
	}
	out->tiles_x = tx_n;
	out->tiles_y = ty_n;

	for (uint32_t ty = 0; ty < ty_n; ty++) {
		for (uint32_t tx = 0; tx < tx_n; tx++) {
			int32_t rx0 = (int32_t)(tx * HDRPLUS_TILE_L0);
			int32_t ry0 = (int32_t)(ty * HDRPLUS_TILE_L0);
			int32_t dx2 = 0, dy2 = 0;
			int32_t dx1 = 0, dy1 = 0;
			int32_t dx0 = 0, dy0 = 0;
			uint32_t sad0 = 0;

			/* L2: 4x4 patch (or 8x8 centered when image large enough), search +-4 -> +-16 L0 cells */
			uint32_t bw2 = (ref->w2 >= 8u && ref->h2 >= 8u) ? 8u : 4u;
			int32_t rx2 = rx0 / 4 - (bw2 == 8u ? 2 : 0);
			int32_t ry2 = ry0 / 4 - (bw2 == 8u ? 2 : 0);
			search_level(ref->l2, ref->w2, ref->h2, alt->l2, alt->w2, alt->h2,
			    rx2, ry2, bw2, bw2, 0, 0, 4, &dx2, &dy2, NULL);

			/* L1: 8x8 patch, search +-4 around 2*L2 */
			search_level(ref->l1, ref->w1, ref->h1, alt->l1, alt->w1, alt->h1,
			    rx0 / 2, ry0 / 2, 8u, 8u, dx2 * 2, dy2 * 2, 4, &dx1, &dy1, NULL);

			/* Clamp L1 shift so L0 total stays within +-20 L0 cells (+-40 Bayer px) */
			dx1 = clamp_s32(dx1, -9, 9);
			dy1 = clamp_s32(dy1, -9, 9);

			/* L0: 16x16 patch, search +-2 around 2*L1 */
			search_level(ref->l0, ref->w0, ref->h0, alt->l0, alt->w0, alt->h0,
			    rx0, ry0, HDRPLUS_TILE_L0, HDRPLUS_TILE_L0,
			    dx1 * 2, dy1 * 2, 2, &dx0, &dy0, &sad0);

			/* Store EVEN Bayer pixel shifts (2*dx0, 2*dy0) so Bayer CFA phase is NEVER inverted! */
			struct hdrplus_tile_shift *ts = &out->shifts[(size_t)ty * tx_n + tx];
			ts->dx = (int16_t)(dx0 * 2);
			ts->dy = (int16_t)(dy0 * 2);
			ts->sad = sad0;
		}
	}
	return true;
}

void
hdrplus_align_grid_free(struct hdrplus_align_grid *grid)
{
	if (grid == NULL) {
		return;
	}
	free(grid->shifts);
	memset(grid, 0, sizeof(*grid));
}

/* ---- 5. 4-Channel Bayer Wiener / Robust Temporal Merge (Q8 Integer; NEON == scalar) ----------- */

static uint16_t *
unpack_frame_above_black(const struct hdrplus_raw_frame *f)
{
	uint32_t w = f->width, h = f->height;
	uint16_t black = (uint16_t)(f->black > 1023u ? 1023u : f->black);
	uint16_t *out = malloc((size_t)w * h * sizeof(uint16_t));
	uint16_t *tmp = NULL;

	if (out == NULL) {
		return NULL;
	}
	tmp = malloc((size_t)w * sizeof(uint16_t));
	if (tmp == NULL) {
		free(out);
		return NULL;
	}
	for (uint32_t y = 0; y < h; y++) {
		const uint8_t *line = f->raw + (size_t)y * f->stride;
		uint16_t *dst = out + (size_t)y * w;
		uint32_t x = 0;

		unpack_raw10_row_u16(line, w, tmp);
#if HDRPLUS_NEON
		uint16x8_t vblack = vdupq_n_u16(black);
		uint16x8_t vmax = vdupq_n_u16(1023u);
		for (; x + 8u <= w; x += 8u) {
			uint16x8_t v = vld1q_u16(tmp + x);
			v = vminq_u16(vqsubq_u16(v, vblack), vmax);
			vst1q_u16(dst + x, v);
		}
#endif
		for (; x < w; x++) {
			uint16_t v = tmp[x] > black ? (uint16_t)(tmp[x] - black) : 0u;
			dst[x] = v > 1023u ? 1023u : v;
		}
	}
	free(tmp);
	return out;
}

static uint32_t
compute_inv_exposure_q8(const struct hdrplus_raw_frame *ref, const struct hdrplus_raw_frame *alt)
{
	double ex_ref, ex_alt, ratio;
	double g_ref = (ref->gain_unity > 0u && ref->gain > 0u) ?
	    ((double)ref->gain / (double)ref->gain_unity) : 1.0;
	double g_alt = (alt->gain_unity > 0u && alt->gain > 0u) ?
	    ((double)alt->gain / (double)alt->gain_unity) : 1.0;

	if (ref->exposure_lines == 0u || alt->exposure_lines == 0u) {
		return 256u;
	}
	double lns_ref = ref->line_ns > 0u ? (double)ref->line_ns : 1.0;
	double lns_alt = alt->line_ns > 0u ? (double)alt->line_ns : 1.0;
	ex_ref = (double)ref->exposure_lines * lns_ref * g_ref;
	ex_alt = (double)alt->exposure_lines * lns_alt * g_alt;
	if (ex_ref <= 0.0 || ex_alt <= 0.0) {
		return 256u;
	}
	ratio = ex_ref / ex_alt;
	if (ratio < 0.25) ratio = 0.25;
	if (ratio > 4.0) ratio = 4.0;
	return (uint32_t)(ratio * 256.0 + 0.5);
}

/* Compute exact tile_d2 and tile_var sums over a Bayer tile (NEON == scalar bit-exact). */
static void
compute_tile_d2_var(const uint16_t *ref_u16, const uint16_t *alt_u16,
    uint32_t w, uint32_t h, uint32_t bayer,
    uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1,
    int32_t sx, int32_t sy, uint32_t inv_q8,
    const uint32_t alpha_q8[4], const uint32_t beta_q8[4],
    uint64_t *d2_sum_out, uint64_t *var_sum_out)
{
	uint64_t d2_sum = 0;
	uint64_t var_sum = 0;

	for (uint32_t y = y0; y < y1; y++) {
		uint32_t ay = clamp_even_parity((int32_t)y + sy, h, y & 1u);
		const uint16_t *rr = ref_u16 + (size_t)y * w;
		const uint16_t *ar = alt_u16 + (size_t)ay * w;
		uint32_t ch_even = bayer_site_to_ch(bayer, (y & 1u) << 1);
		uint32_t ch_odd = bayer_site_to_ch(bayer, ((y & 1u) << 1) | 1u);
		uint32_t a_ev = alpha_q8[ch_even], b_ev = beta_q8[ch_even];
		uint32_t a_od = alpha_q8[ch_odd],  b_od = beta_q8[ch_odd];
		uint32_t x = x0;

#if HDRPLUS_NEON
		if ((x & 1u) == 0u && (int32_t)x + sx >= 0 && (int32_t)x1 + sx <= (int32_t)w) {
			uint32x4_t v_inv = vdupq_n_u32(inv_q8);
			uint32x4_t v_128 = vdupq_n_u32(128u);
			uint32x4_t v_1023 = vdupq_n_u32(1023u);
			uint32x4_t v_one = vdupq_n_u32(1u);
			uint32x4_t v_aev = vdupq_n_u32(a_ev);
			uint32x4_t v_bev = vdupq_n_u32(b_ev);
			uint32x4_t v_aod = vdupq_n_u32(a_od);
			uint32x4_t v_bod = vdupq_n_u32(b_od);
			uint32x4_t d2_acc = vdupq_n_u32(0);
			uint32x4_t var_acc = vdupq_n_u32(0);

			for (; x + 8u <= x1; x += 8u) {
				uint16x4x2_t rv = vld2_u16(rr + x);
				uint16x4x2_t av = vld2_u16(ar + (size_t)((int32_t)x + sx));
				/* Even columns */
				uint32x4_t re = vmovl_u16(rv.val[0]);
				uint32x4_t ae = vmovl_u16(av.val[0]);
				ae = vminq_u32(vshrq_n_u32(vmlaq_u32(v_128, ae, v_inv), 8), v_1023);
				int32x4_t de = vsubq_s32(vreinterpretq_s32_u32(ae), vreinterpretq_s32_u32(re));
				d2_acc = vaddq_u32(d2_acc, vreinterpretq_u32_s32(vmulq_s32(de, de)));
				uint32x4_t ve = vmaxq_u32(vshrq_n_u32(vaddq_u32(vmlaq_u32(v_bev, v_aev, re), v_128), 8), v_one);
				var_acc = vaddq_u32(var_acc, ve);

				/* Odd columns */
				uint32x4_t ro = vmovl_u16(rv.val[1]);
				uint32x4_t ao = vmovl_u16(av.val[1]);
				ao = vminq_u32(vshrq_n_u32(vmlaq_u32(v_128, ao, v_inv), 8), v_1023);
				int32x4_t dod = vsubq_s32(vreinterpretq_s32_u32(ao), vreinterpretq_s32_u32(ro));
				d2_acc = vaddq_u32(d2_acc, vreinterpretq_u32_s32(vmulq_s32(dod, dod)));
				uint32x4_t vo = vmaxq_u32(vshrq_n_u32(vaddq_u32(vmlaq_u32(v_bod, v_aod, ro), v_128), 8), v_one);
				var_acc = vaddq_u32(var_acc, vo);
			}
			uint32_t d2_l[4], var_l[4];
			vst1q_u32(d2_l, d2_acc);
			vst1q_u32(var_l, var_acc);
			d2_sum += (uint64_t)d2_l[0] + d2_l[1] + d2_l[2] + d2_l[3];
			var_sum += (uint64_t)var_l[0] + var_l[1] + var_l[2] + var_l[3];
		}
#endif
		for (; x < x1; x++) {
			uint32_t ax = clamp_even_parity((int32_t)x + sx, w, x & 1u);
			uint32_t vr = rr[x];
			uint32_t va = ((uint32_t)ar[ax] * inv_q8 + 128u) >> 8;
			if (va > 1023u) va = 1023u;
			int32_t diff = (int32_t)va - (int32_t)vr;
			uint32_t d2 = (uint32_t)(diff * diff);
			uint32_t a = (x & 1u) ? a_od : a_ev;
			uint32_t b = (x & 1u) ? b_od : b_ev;
			uint32_t var = (a * vr + b + 128u) >> 8;
			if (var < 1u) var = 1u;
			d2_sum += d2;
			var_sum += var;
		}
	}
	*d2_sum_out = d2_sum;
	*var_sum_out = var_sum;
}

/* Intra-channel 3x3 same-Bayer-plane spatial Wiener shrinkage (exact integer; NEON == scalar). */
static void
spatial_wiener_bayer(const uint16_t *in_plane, const uint32_t *w_sum_plane,
    uint16_t *out_plane, uint32_t w, uint32_t h, uint32_t bayer,
    const uint32_t alpha_q8[4], const uint32_t beta_q8[4])
{
	for (uint32_t y = 0; y < h; y++) {
		uint32_t ym = clamp_even_parity((int32_t)y - 2, h, y & 1u);
		uint32_t yp = clamp_even_parity((int32_t)y + 2, h, y & 1u);
		const uint16_t *rm = in_plane + (size_t)ym * w;
		const uint16_t *rc = in_plane + (size_t)y * w;
		const uint16_t *rp = in_plane + (size_t)yp * w;
		const uint32_t *wr = w_sum_plane + (size_t)y * w;
		uint16_t *dst = out_plane + (size_t)y * w;
		uint32_t ch_ev = bayer_site_to_ch(bayer, (y & 1u) << 1);
		uint32_t ch_od = bayer_site_to_ch(bayer, ((y & 1u) << 1) | 1u);

		for (uint32_t x = 0; x < w; x++) {
			uint32_t xm = clamp_even_parity((int32_t)x - 2, w, x & 1u);
			uint32_t xp = clamp_even_parity((int32_t)x + 2, w, x & 1u);
			uint32_t s[9];
			s[0] = rm[xm]; s[1] = rm[x]; s[2] = rm[xp];
			s[3] = rc[xm]; s[4] = rc[x]; s[5] = rc[xp];
			s[6] = rp[xm]; s[7] = rp[x]; s[8] = rp[xp];

			uint32_t sum = s[0] + s[1] + s[2] + s[3] + s[4] + s[5] + s[6] + s[7] + s[8];
			uint32_t mu = (sum + 4u) / 9u;
			uint32_t v_sum = 0;
			for (int k = 0; k < 9; k++) {
				int32_t d = (int32_t)s[k] - (int32_t)mu;
				v_sum += (uint32_t)(d * d);
			}
			uint32_t v_loc = (v_sum + 4u) / 9u;
			uint32_t ch = (x & 1u) ? ch_od : ch_ev;
			uint32_t var_single = (alpha_q8[ch] * mu + beta_q8[ch] + 128u) >> 8;
			if (var_single < 1u) var_single = 1u;
			uint32_t eff_w = wr[x] >= 256u ? wr[x] : 256u;
			uint32_t var_post = (var_single * 256u + (eff_w >> 1)) / eff_w;
			if (var_post < 1u) var_post = 1u;

			uint32_t m;
			if (v_loc <= var_post) {
				m = mu;
			} else {
				uint32_t k_q8 = ((v_loc - var_post) * 256u) / v_loc;
				int32_t diff = (int32_t)s[4] - (int32_t)mu;
				int32_t adj = (diff >= 0) ?
				    (int32_t)(((uint32_t)diff * k_q8 + 128u) >> 8) :
				    -(int32_t)(((uint32_t)(-diff) * k_q8 + 128u) >> 8);
				m = (uint32_t)clamp_s32((int32_t)mu + adj, 0, 1023);
			}
			dst[x] = (uint16_t)(m << 6);
		}
	}
}

uint16_t *
hdrplus_burst_merge(const struct hdrplus_raw_frame *frames, uint32_t count,
    const struct hdrplus_sensor_profile *profile, const struct hdrplus_merge_params *params,
    struct hdrplus_merge_stats *stats_out)
{
	struct hdrplus_sensor_profile def_prof;
	const struct hdrplus_sensor_profile *prof;
	uint32_t ref_idx = 0;
	bool do_spatial = true;
	uint32_t w, h, bayer;
	uint32_t alpha_q8[4], beta_q8[4];
	uint16_t *unpacked[HDRPLUS_MAX_BURST] = { NULL };
	struct hdrplus_pyramid pyrs[HDRPLUS_MAX_BURST];
	struct hdrplus_align_grid grids[HDRPLUS_MAX_BURST];
	uint32_t inv_q8[HDRPLUS_MAX_BURST];
	uint32_t *acc_val = NULL;
	uint32_t *acc_w = NULL;
	uint16_t *merged_10 = NULL;
	uint16_t *out_plane = NULL;
	struct hdrplus_merge_stats stats;

	memset(pyrs, 0, sizeof(pyrs));
	memset(grids, 0, sizeof(grids));
	memset(&stats, 0, sizeof(stats));

	if (frames == NULL || count == 0u || count > HDRPLUS_MAX_BURST) {
		return NULL;
	}
	if (params != NULL) {
		ref_idx = params->ref_index < count ? params->ref_index : 0u;
		do_spatial = params->enable_spatial_wiener;
	}
	w = frames[ref_idx].width;
	h = frames[ref_idx].height;
	bayer = frames[ref_idx].bayer & 3u;
	if (w < 16u || h < 16u || (w & 1u) != 0u || (h & 1u) != 0u) {
		return NULL;
	}
	for (uint32_t k = 0; k < count; k++) {
		if (frames[k].raw == NULL || frames[k].width != w || frames[k].height != h) {
			return NULL;
		}
	}

	if (profile != NULL) {
		prof = profile;
	} else {
		hdrplus_profile_defaults(HDRPLUS_SENSOR_IMX582, &def_prof);
		prof = &def_prof;
	}

	/* Precompute fixed-point Q8 noise parameters scaled by reference frame analog gain */
	{
		double g = (frames[ref_idx].gain_unity > 0u && frames[ref_idx].gain > 0u) ?
		    ((double)frames[ref_idx].gain / (double)frames[ref_idx].gain_unity) : 1.0;
		if (g < 1.0) g = 1.0;
		if (g > 32.0) g = 32.0;
		for (int c = 0; c < 4; c++) {
			double a = (double)prof->noise_alpha[c] * g;
			double b = (double)prof->noise_beta[c] * g * g;
			if (a < 0.05) a = 0.05;
			if (b < 1.0) b = 1.0;
			alpha_q8[c] = (uint32_t)(a * 256.0 + 0.5);
			beta_q8[c] = (uint32_t)(b * 256.0 + 0.5);
		}
	}

	/* Unpack frames & build 3-level pyramids */
	for (uint32_t k = 0; k < count; k++) {
		unpacked[k] = unpack_frame_above_black(&frames[k]);
		if (unpacked[k] == NULL || !hdrplus_pyramid_build(&frames[k], &pyrs[k])) {
			goto fail;
		}
		inv_q8[k] = (k == ref_idx) ? 256u : compute_inv_exposure_q8(&frames[ref_idx], &frames[k]);
	}

	/* Align every alternate frame to reference frame */
	for (uint32_t k = 0; k < count; k++) {
		if (k == ref_idx) continue;
		if (!hdrplus_align_tiles(&pyrs[ref_idx], &pyrs[k], &grids[k])) {
			goto fail;
		}
	}

	size_t npix = (size_t)w * h;
	acc_val = malloc(npix * sizeof(uint32_t));
	acc_w = malloc(npix * sizeof(uint32_t));
	merged_10 = malloc(npix * sizeof(uint16_t));
	out_plane = malloc(npix * sizeof(uint16_t));
	if (acc_val == NULL || acc_w == NULL || merged_10 == NULL || out_plane == NULL) {
		goto fail;
	}

	/* Initialize accumulator with reference frame (weight 256 in Q8) */
	for (size_t i = 0; i < npix; i++) {
		acc_val[i] = (uint32_t)unpacked[ref_idx][i] * 256u;
		acc_w[i] = 256u;
	}

	/* Temporal 4-channel Bayer Wiener merge per tile */
	uint32_t tile_px = HDRPLUS_TILE_L0 * 2u; /* 32 Bayer pixels */
	for (uint32_t k = 0; k < count; k++) {
		if (k == ref_idx) continue;
		const struct hdrplus_align_grid *g = &grids[k];
		const uint16_t *alt_u16 = unpacked[k];
		const uint16_t *ref_u16 = unpacked[ref_idx];

		for (uint32_t ty = 0; ty < g->tiles_y; ty++) {
			uint32_t y0 = ty * tile_px;
			uint32_t y1 = y0 + tile_px;
			if (y1 > h) y1 = h;

			for (uint32_t tx = 0; tx < g->tiles_x; tx++) {
				uint32_t x0 = tx * tile_px;
				uint32_t x1 = x0 + tile_px;
				if (x1 > w) x1 = w;

				const struct hdrplus_tile_shift *ts = &g->shifts[(size_t)ty * g->tiles_x + tx];
				int32_t sx = ts->dx; /* Guaranteed EVEN */
				int32_t sy = ts->dy; /* Guaranteed EVEN */
				uint64_t tile_d2 = 0, tile_var = 0;

				stats.tiles_total++;
				compute_tile_d2_var(ref_u16, alt_u16, w, h, bayer,
				    x0, y0, x1, y1, sx, sy, inv_q8[k], alpha_q8, beta_q8,
				    &tile_d2, &tile_var);

				/* Tile mismatch rejection: tile_d2 > 9 * var_tile -> w = 0 */
				if (tile_d2 > 9ULL * tile_var) {
					stats.tiles_rejected++;
					stats.pixels_rejected += (uint64_t)(x1 - x0) * (uint64_t)(y1 - y0);
					continue;
				}

				/* 2x2 Bayer cell-coupled smooth Wiener shrinkage (exact Q8 integer) */
				for (uint32_t y = y0; y + 1u < y1; y += 2u) {
					uint32_t ay0 = clamp_even_parity((int32_t)y + sy, h, 0u);
					uint32_t ay1 = clamp_even_parity((int32_t)(y + 1u) + sy, h, 1u);
					const uint16_t *rr0 = ref_u16 + (size_t)y * w;
					const uint16_t *rr1 = ref_u16 + (size_t)(y + 1u) * w;
					const uint16_t *ar0 = alt_u16 + (size_t)ay0 * w;
					const uint16_t *ar1 = alt_u16 + (size_t)ay1 * w;
					uint32_t *av0 = acc_val + (size_t)y * w;
					uint32_t *av1 = acc_val + (size_t)(y + 1u) * w;
					uint32_t *aw0 = acc_w + (size_t)y * w;
					uint32_t *aw1 = acc_w + (size_t)(y + 1u) * w;

					uint32_t ch00 = bayer_site_to_ch(bayer, 0u);
					uint32_t ch01 = bayer_site_to_ch(bayer, 1u);
					uint32_t ch10 = bayer_site_to_ch(bayer, 2u);
					uint32_t ch11 = bayer_site_to_ch(bayer, 3u);

					for (uint32_t x = x0; x + 1u < x1; x += 2u) {
						uint32_t ax0 = clamp_even_parity((int32_t)x + sx, w, 0u);
						uint32_t ax1 = clamp_even_parity((int32_t)(x + 1u) + sx, w, 1u);

						uint32_t vr[4] = { rr0[x], rr0[x + 1u], rr1[x], rr1[x + 1u] };
						uint32_t va[4] = {
							clamp_u32(((uint32_t)ar0[ax0] * inv_q8[k] + 128u) >> 8, 0u, 1023u),
							clamp_u32(((uint32_t)ar0[ax1] * inv_q8[k] + 128u) >> 8, 0u, 1023u),
							clamp_u32(((uint32_t)ar1[ax0] * inv_q8[k] + 128u) >> 8, 0u, 1023u),
							clamp_u32(((uint32_t)ar1[ax1] * inv_q8[k] + 128u) >> 8, 0u, 1023u),
						};
						uint32_t ch[4] = { ch00, ch01, ch10, ch11 };
						uint32_t d2[4], var[4];
						uint32_t cell_d2 = 0, cell_var = 0;
						bool outlier = false;

						for (int s = 0; s < 4; s++) {
							int32_t df = (int32_t)va[s] - (int32_t)vr[s];
							d2[s] = (uint32_t)(df * df);
							var[s] = (alpha_q8[ch[s]] * vr[s] + beta_q8[ch[s]] + 128u) >> 8;
							if (var[s] < 1u) var[s] = 1u;
							if (d2[s] >= 16u * var[s]) {
								outlier = true;
							}
							cell_d2 += d2[s];
							cell_var += var[s];
						}
						cell_d2 = (cell_d2 + 2u) >> 2;
						cell_var = (cell_var + 2u) >> 2;
						if (cell_var < 1u) cell_var = 1u;

						uint32_t wq = 0;
						if (!outlier && cell_d2 < 12u * cell_var) {
							uint32_t var_eff = 4u * cell_var;
							wq = (var_eff * 256u) / (var_eff + cell_d2);
						} else {
							stats.pixels_rejected += 4u;
						}
						if (wq > 0u) {
							av0[x]      += wq * va[0]; aw0[x]      += wq;
							av0[x + 1u] += wq * va[1]; aw0[x + 1u] += wq;
							av1[x]      += wq * va[2]; aw1[x]      += wq;
							av1[x + 1u] += wq * va[3]; aw1[x + 1u] += wq;
						}
					}
				}
			}
		}
	}

	/* Normalize temporal sum to 10-bit above black */
	for (size_t i = 0; i < npix; i++) {
		uint32_t m = (acc_val[i] + (acc_w[i] >> 1)) / acc_w[i];
		if (m > 1023u) m = 1023u;
		merged_10[i] = (uint16_t)m;
	}

	/* Intra-channel 3x3 Bayer spatial Wiener -> outputs (m << 6) directly for debayer_mhc_plane() */
	if (do_spatial) {
		spatial_wiener_bayer(merged_10, acc_w, out_plane, w, h, bayer, alpha_q8, beta_q8);
	} else {
		for (size_t i = 0; i < npix; i++) {
			out_plane[i] = (uint16_t)(merged_10[i] << 6);
		}
	}

	stats.frames_merged = count;
	if (stats_out != NULL) {
		*stats_out = stats;
	}

	free(acc_val);
	free(acc_w);
	free(merged_10);
	for (uint32_t k = 0; k < count; k++) {
		free(unpacked[k]);
		hdrplus_pyramid_free(&pyrs[k]);
		hdrplus_align_grid_free(&grids[k]);
	}
	return out_plane;

fail:
	free(acc_val);
	free(acc_w);
	free(merged_10);
	free(out_plane);
	for (uint32_t k = 0; k < count; k++) {
		free(unpacked[k]);
		hdrplus_pyramid_free(&pyrs[k]);
		hdrplus_align_grid_free(&grids[k]);
	}
	return NULL;
}

/* ---- 6. Edge-Preserving Fast Guided Filter Local Tone Mapping (NEON == scalar bit-exact) ------ */

/* O(1) separable box filter on signed int32_t buffer -> returns exact rounded mean in int32_t */
static void
box_filter_s32(const int32_t *src, int32_t *tmp, int32_t *dst,
    uint32_t w, uint32_t h, uint32_t radius)
{
	int32_t r = (int32_t)radius;
	int32_t win = 2 * r + 1;

	/* Horizontal pass */
	for (uint32_t y = 0; y < h; y++) {
		const int32_t *sr = src + (size_t)y * w;
		int32_t *tr = tmp + (size_t)y * w;
		int64_t sum = 0;
		for (int32_t k = -r; k <= r; k++) {
			sum += sr[clamp_s32(k, 0, (int32_t)w - 1)];
		}
		for (uint32_t x = 0; x < w; x++) {
			tr[x] = (int32_t)(sum >= 0 ? (sum + win / 2) / win : (sum - win / 2) / win);
			int32_t rm = clamp_s32((int32_t)x - r, 0, (int32_t)w - 1);
			int32_t ad = clamp_s32((int32_t)x + r + 1, 0, (int32_t)w - 1);
			sum += (int64_t)sr[ad] - (int64_t)sr[rm];
		}
	}

	/* Vertical pass */
	for (uint32_t x = 0; x < w; x++) {
		int64_t sum = 0;
		for (int32_t k = -r; k <= r; k++) {
			int32_t yy = clamp_s32(k, 0, (int32_t)h - 1);
			sum += tmp[(size_t)yy * w + x];
		}
		for (uint32_t y = 0; y < h; y++) {
			dst[(size_t)y * w + x] = (int32_t)(sum >= 0 ? (sum + win / 2) / win : (sum - win / 2) / win);
			int32_t rm = clamp_s32((int32_t)y - r, 0, (int32_t)h - 1);
			int32_t ad = clamp_s32((int32_t)y + r + 1, 0, (int32_t)h - 1);
			sum += (int64_t)tmp[(size_t)ad * w + x] - (int64_t)tmp[(size_t)rm * w + x];
		}
	}
}

static inline int32_t
bilerp_s32_q8(const int32_t *grid, uint32_t gw, uint32_t gh, uint32_t x0, uint32_t x1, uint32_t fx,
    uint32_t y0, uint32_t y1, uint32_t fy)
{
	(void)gh;
	int64_t v00 = grid[(size_t)y0 * gw + x0];
	int64_t v10 = grid[(size_t)y0 * gw + x1];
	int64_t v01 = grid[(size_t)y1 * gw + x0];
	int64_t v11 = grid[(size_t)y1 * gw + x1];
	int64_t top = v00 * (256 - (int64_t)fx) + v10 * (int64_t)fx;
	int64_t bot = v01 * (256 - (int64_t)fx) + v11 * (int64_t)fx;
	int64_t val = top * (256 - (int64_t)fy) + bot * (int64_t)fy;
	return (int32_t)(val >= 0 ? (val + 32768) / 65536 : (val - 32768) / 65536);
}

bool
hdrplus_fgf_ltm(uint8_t *y, size_t y_stride, uint32_t width, uint32_t height,
    const struct hdrplus_ltm_params *params)
{
	uint32_t radius = 8u;
	float eps = 0.02f;
	float strength = 0.45f;
	uint8_t shadow_floor = 24u;
	uint32_t hw, hh, qw, qh;
	uint8_t *half_y = NULL, *qtr_y = NULL;
	int32_t *i_q8 = NULL, *ii_q8 = NULL, *m_i = NULL, *m_ii = NULL;
	int32_t *a_q12 = NULL, *b_q8 = NULL, *ma_q12 = NULL, *mb_q8 = NULL, *tmp = NULL;
	uint8_t *base_row = NULL;

	if (y == NULL || width < 8u || height < 8u || y_stride < width) {
		return false;
	}
	if (params != NULL) {
		if (params->radius > 0u) radius = params->radius;
		if (params->eps > 0.0f) eps = params->eps;
		strength = clamp_f32(params->strength, 0.0f, 2.0f);
		shadow_floor = params->shadow_floor;
	}
	if (strength <= 0.0f) {
		return true;
	}

	hw = width / 2u;
	hh = height / 2u;
	qw = hw / 2u;
	qh = hh / 2u;
	if (qw < 2u || qh < 2u) {
		return false;
	}
	if (radius >= qw) radius = qw - 1u;
	if (radius >= qh) radius = qh - 1u;
	if (radius < 1u) radius = 1u;

	size_t qn = (size_t)qw * qh;
	half_y = malloc((size_t)hw * hh);
	qtr_y  = malloc(qn);
	i_q8   = malloc(qn * sizeof(int32_t));
	ii_q8  = malloc(qn * sizeof(int32_t));
	m_i    = malloc(qn * sizeof(int32_t));
	m_ii   = malloc(qn * sizeof(int32_t));
	a_q12  = malloc(qn * sizeof(int32_t));
	b_q8   = malloc(qn * sizeof(int32_t));
	ma_q12 = malloc(qn * sizeof(int32_t));
	mb_q8  = malloc(qn * sizeof(int32_t));
	tmp    = malloc(qn * sizeof(int32_t));
	base_row = malloc(width);
	if (!half_y || !qtr_y || !i_q8 || !ii_q8 || !m_i || !m_ii ||
	    !a_q12 || !b_q8 || !ma_q12 || !mb_q8 || !tmp || !base_row) {
		free(half_y); free(qtr_y); free(i_q8); free(ii_q8);
		free(m_i); free(m_ii); free(a_q12); free(b_q8);
		free(ma_q12); free(mb_q8); free(tmp); free(base_row);
		return false;
	}

	/* 1. Downsample Y to 1/4-res using exact 2x2 box twice (NEON == scalar bit-exact) */
	hdrplus_downsample_2x2(y, width, height, y_stride, half_y, hw, hh, hw);
	hdrplus_downsample_2x2(half_y, hw, hh, hw, qtr_y, qw, qh, qw);

	for (size_t i = 0; i < qn; i++) {
		int32_t v = (int32_t)qtr_y[i];
		i_q8[i] = v << 8;
		ii_q8[i] = (v * v) << 8;
	}

	/* 2. Separable O(1) box filter for mean_I and mean_II */
	box_filter_s32(i_q8, tmp, m_i, qw, qh, radius);
	box_filter_s32(ii_q8, tmp, m_ii, qw, qh, radius);

	/* 3. a = var_I / (var_I + eps), b = mean_I - a * mean_I (exact integer Q12/Q8) */
	uint32_t eps_q8 = (uint32_t)(eps * 255.0f * 255.0f * 256.0f + 0.5f);
	if (eps_q8 < 1u) eps_q8 = 1u;

	for (size_t i = 0; i < qn; i++) {
		int64_t mi = m_i[i]; /* Q8 */
		int64_t mi_sq_q8 = (mi * mi + 128) >> 8;
		int64_t var_q8 = (int64_t)m_ii[i] - mi_sq_q8;
		if (var_q8 < 0) var_q8 = 0;
		uint64_t den = (uint64_t)var_q8 + (uint64_t)eps_q8;
		int32_t a = (int32_t)(((uint64_t)var_q8 * 4096ULL + (den >> 1)) / den);
		if (a > 4096) a = 4096;
		int32_t b = (int32_t)(mi - ((mi * (int64_t)a + 2048) >> 12));
		a_q12[i] = a;
		b_q8[i] = b;
	}

	box_filter_s32(a_q12, tmp, ma_q12, qw, qh, radius);
	box_filter_s32(b_q8, tmp, mb_q8, qw, qh, radius);

	/* 4. Bilinear upsample to full-res Y + shadow-masked detail boost (Y > shadow_floor) */
	int32_t str_q8 = (int32_t)(strength * 256.0f + 0.5f);
	int32_t flr = (int32_t)shadow_floor;
	int32_t ramp_hi = flr + 32;

	for (uint32_t row = 0; row < height; row++) {
		uint32_t gy_q8 = (qh > 1u && height > 1u) ?
		    (uint32_t)(((uint64_t)row * (uint64_t)(qh - 1u) * 256ULL) / (uint64_t)(height - 1u)) : 0u;
		uint32_t y0 = gy_q8 >> 8;
		uint32_t y1 = (y0 + 1u < qh) ? (y0 + 1u) : (qh - 1u);
		uint32_t fy = gy_q8 & 255u;
		uint8_t *yr = y + (size_t)row * y_stride;

		for (uint32_t x = 0; x < width; x++) {
			uint32_t gx_q8 = (qw > 1u && width > 1u) ?
			    (uint32_t)(((uint64_t)x * (uint64_t)(qw - 1u) * 256ULL) / (uint64_t)(width - 1u)) : 0u;
			uint32_t x0 = gx_q8 >> 8;
			uint32_t x1 = (x0 + 1u < qw) ? (x0 + 1u) : (qw - 1u);
			uint32_t fx = gx_q8 & 255u;

			int32_t a_up = bilerp_s32_q8(ma_q12, qw, qh, x0, x1, fx, y0, y1, fy);
			int32_t b_up = bilerp_s32_q8(mb_q8,  qw, qh, x0, x1, fx, y0, y1, fy);
			int64_t base_q8 = (((int64_t)a_up * (int64_t)yr[x]) >> 4) + (int64_t)b_up;
			int32_t base = (int32_t)((base_q8 >= 0 ? base_q8 + 128 : base_q8 - 128) / 256);
			base_row[x] = (uint8_t)clamp_s32(base, 0, 255);
		}

		/* Apply detail boost with shadow mask (Y > 24): NEON == scalar bit-exact */
		uint32_t x = 0;
#if HDRPLUS_NEON
		int16x8_t v_flr = vdupq_n_s16((int16_t)flr);
		int16x8_t v_zero = vdupq_n_s16(0);
		int16x8_t v_256 = vdupq_n_s16(256);
		int32x4_t v_str = vdupq_n_s32(str_q8);
		int32x4_t v_half = vdupq_n_s32(32768);
		int32x4_t v_neg_half = vdupq_n_s32(-32768);
		int32x4_t v_z32 = vdupq_n_s32(0);

		for (; x + 8u <= width; x += 8u) {
			int16x8_t vy = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(yr + x)));
			int16x8_t vb = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(base_row + x)));
			int16x8_t detail = vsubq_s16(vy, vb);
			int16x8_t diff_flr = vmaxq_s16(vsubq_s16(vy, v_flr), v_zero);
			int16x8_t mask = vminq_s16(vshlq_n_s16(diff_flr, 3), v_256);

			/* Low 4 lanes */
			int32x4_t dm_lo = vmull_s16(vget_low_s16(detail), vget_low_s16(mask));
			int32x4_t p_lo = vmulq_s32(dm_lo, v_str);
			uint32x4_t ge0_lo = vcgeq_s32(p_lo, v_z32);
			int32x4_t round_lo = vbslq_s32(ge0_lo, v_half, v_neg_half);
			/* Signed exact division by 65536 matching scalar (p >= 0 ? (p+32768)/65536 : (p-32768)/65536) */
			int32_t pl[4], ph[4];
			vst1q_s32(pl, vaddq_s32(p_lo, round_lo));
			/* High 4 lanes */
			int32x4_t dm_hi = vmull_s16(vget_high_s16(detail), vget_high_s16(mask));
			int32x4_t p_hi = vmulq_s32(dm_hi, v_str);
			uint32x4_t ge0_hi = vcgeq_s32(p_hi, v_z32);
			int32x4_t round_hi = vbslq_s32(ge0_hi, v_half, v_neg_half);
			vst1q_s32(ph, vaddq_s32(p_hi, round_hi));

			int16_t adj_arr[8];
			for (int k = 0; k < 4; k++) {
				adj_arr[k]     = (int16_t)(pl[k] / 65536);
				adj_arr[k + 4] = (int16_t)(ph[k] / 65536);
			}
			int16x8_t out16 = vaddq_s16(vy, vld1q_s16(adj_arr));
			vst1_u8(yr + x, vqmovun_s16(out16));
		}
#endif
		for (; x < width; x++) {
			int32_t yv = (int32_t)yr[x];
			int32_t detail = yv - (int32_t)base_row[x];
			int32_t mask = (yv <= flr) ? 0 : (yv >= ramp_hi ? 256 : (yv - flr) * 8);
			int32_t prod = detail * mask * str_q8;
			int32_t adj = (prod >= 0) ? (prod + 32768) / 65536 : (prod - 32768) / 65536;
			yr[x] = (uint8_t)clamp_s32(yv + adj, 0, 255);
		}
	}

	free(half_y); free(qtr_y); free(i_q8); free(ii_q8);
	free(m_i); free(m_ii); free(a_q12); free(b_q8);
	free(ma_q12); free(mb_q8); free(tmp); free(base_row);
	return true;
}

/* ---- 7. Bug 2/3/4: Hardened 0.5x <-> 1x DualWide Target-Stream & rear_running State Machine --- */

static float
vayu_05x_norm_dig(float device_zoom, int target_sensor, bool dualwide)
{
	float base = (dualwide && target_sensor == 1) ? 2.0f : 1.0f;
	float z = (device_zoom < 1.0f ? 1.0f : device_zoom) / base;
	if (z < 1.0f) z = 1.0f;
	if (z > 8.0f) z = 8.0f;
	return z;
}

static struct vayu_05x_f40_stream_slot *
slot_for(struct vayu_05x_f40_ctrl *c, int sensor)
{
	if (sensor == 1) return &c->wide;
	if (sensor == 3) return &c->uw;
	return NULL;
}

static void
update_rear_running(struct vayu_05x_f40_ctrl *c)
{
	c->rear_running = c->wide.graph_running || c->uw.graph_running ||
	                  c->wide.running || c->uw.running;
}

void
vayu_05x_f40_init(struct vayu_05x_f40_ctrl *c, bool dualwide, int initial_sensor)
{
	if (c == NULL) return;
	memset(c, 0, sizeof(*c));
	c->dualwide_session = dualwide;
	c->desired_sensor = (initial_sensor == 3) ? 3 : 1;
	c->wide.sensor = 1;
	c->wide.zoom = 1.0f;
	c->uw.sensor = 3;
	c->uw.zoom = 1.0f;
}

bool
vayu_05x_f40_rear_running(const struct vayu_05x_f40_ctrl *c)
{
	return c != NULL && c->rear_running;
}

void
vayu_05x_f40_stream_start(struct vayu_05x_f40_ctrl *c, int sensor, bool graph)
{
	struct vayu_05x_f40_stream_slot *s, *other;

	if (c == NULL) return;
	s = slot_for(c, sensor);
	if (s == NULL) return;
	if (graph) {
		s->graph_running = true;
	}
	if (!c->dualwide_session) {
		c->desired_sensor = sensor;
	} else if (sensor != c->desired_sensor) {
		update_rear_running(c);
		return;
	}
	other = (sensor == 1) ? &c->uw : &c->wide;
	if (other->running) {
		other->running = false;
		other->graph_running = false;
	}
	s->running = true;
	update_rear_running(c);
}

void
vayu_05x_f40_stream_stop(struct vayu_05x_f40_ctrl *c, int sensor)
{
	struct vayu_05x_f40_stream_slot *s;

	if (c == NULL) return;
	s = slot_for(c, sensor);
	if (s == NULL) return;
	s->running = false;
	s->graph_running = false;
	update_rear_running(c);
}

static void
select_sensor_atomic(struct vayu_05x_f40_ctrl *c, int target, bool graph)
{
	struct vayu_05x_f40_stream_slot *dst = slot_for(c, target);
	struct vayu_05x_f40_stream_slot *old = (target == 1) ? &c->uw : &c->wide;
	bool any_graph = c->wide.graph_running || c->uw.graph_running;
	bool any_run = c->wide.running || c->uw.running;

	c->desired_sensor = target;
	if (dst == NULL) return;
	/* Bug 3 fix: never start worker prematurely before stream_start/RequestStreams! */
	if (!graph && !any_graph && !any_run) {
		return;
	}
	if (old->running) {
		old->running = false;
		old->graph_running = false;
	}
	dst->running = true;
	if (graph || any_graph) {
		dst->graph_running = true;
	}
	update_rear_running(c);
}

int
vayu_05x_f40_on_zoom(struct vayu_05x_f40_ctrl *c, int caller_sensor, float device_zoom,
    uint64_t now_ms, float *applied_dig_out)
{
	int target;
	bool is_snap = false;
	float dig;
	struct vayu_05x_f40_stream_slot *dst, *old;

	if (c == NULL || (caller_sensor != 1 && caller_sensor != 3)) {
		if (applied_dig_out != NULL) *applied_dig_out = clamp_f32(device_zoom, 1.0f, 8.0f);
		return 0;
	}
	if (device_zoom < 1.0f) device_zoom = 1.0f;

	if (!c->dualwide_session) {
		dig = vayu_05x_norm_dig(device_zoom, caller_sensor, false);
		dst = slot_for(c, caller_sensor);
		if (dst != NULL) dst->zoom = dig;
		if (applied_dig_out != NULL) *applied_dig_out = dig;
		return 0;
	}

	target = c->desired_sensor;
	if (device_zoom <= 1.05f) {
		target = 3;
		is_snap = true;
	} else if (device_zoom >= 1.95f) {
		target = 1;
		is_snap = true;
	} else if (c->desired_sensor == 1 && device_zoom < 1.65f) {
		target = 3;
	} else if (c->desired_sensor == 3 && device_zoom >= 1.90f) {
		target = 1;
	}

	if (target != c->desired_sensor) {
		if (!is_snap && c->switches > 0u && now_ms >= c->last_switch_ms &&
		    (now_ms - c->last_switch_ms) < 120u) {
			/* Debounced mid-band bounce */
			target = c->desired_sensor;
		} else {
			c->last_switch_ms = now_ms;
			c->switches++;
			select_sensor_atomic(c, target, c->rear_running);
			/* Bug 2 fix: reset OLD sensor zoom = 1.0f and apply dig to NEW active target stream! */
			old = (target == 1) ? &c->uw : &c->wide;
			dst = slot_for(c, target);
			dig = vayu_05x_norm_dig(device_zoom, target, true);
			old->zoom = 1.0f;
			dst->zoom = dig;
			if (applied_dig_out != NULL) *applied_dig_out = dig;
			return target;
		}
	}

	/* No switch: apply normalized zoom to the currently active target stream */
	dst = slot_for(c, target);
	dig = vayu_05x_norm_dig(device_zoom, target, true);
	if (dst != NULL) dst->zoom = dig;
	if (applied_dig_out != NULL) *applied_dig_out = dig;
	return 0;
}

bool
vayu_05x_f40_on_master_cfg(struct vayu_05x_f40_ctrl *c, int master_sensor, uint64_t now_ms)
{
	if (c == NULL || (master_sensor != 1 && master_sensor != 3)) {
		return false;
	}
	if (master_sensor == c->desired_sensor) {
		return false;
	}
	c->last_switch_ms = now_ms;
	c->switches++;
	/* Bug 3 fix: pass c->rear_running instead of unconditional true! */
	select_sensor_atomic(c, master_sensor, c->rear_running);
	/* Reset old sensor's zoom on handoff */
	((master_sensor == 1) ? &c->uw : &c->wide)->zoom = 1.0f;
	return true;
}

bool
vayu_05x_f40_on_zoom_by_port(struct vayu_05x_f40_ctrl *c, bool has_wide, float wide_zoom,
    bool has_uw, float uw_zoom, uint64_t now_ms)
{
	bool updated = false;

	(void)now_ms;
	if (c == NULL || (!has_wide && !has_uw)) {
		return false;
	}
	/* Bug 4 fix: apply per-port zoom updates cleanly (normalized when DualWide) */
	if (has_wide) {
		c->wide.zoom = vayu_05x_norm_dig(wide_zoom, 1, c->dualwide_session);
		updated = true;
	}
	if (has_uw) {
		c->uw.zoom = vayu_05x_norm_dig(uw_zoom, 3, c->dualwide_session);
		updated = true;
	}
	return updated;
}
