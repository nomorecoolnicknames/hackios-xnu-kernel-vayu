/*
 * camera_isp_pro.h: HakiOS f38 Pro ISP stages (POCO X3 Pro / vayu, SM8150, iOS 16.5).
 *
 * Pure C11 with ARM64 NEON acceleration + bit-exact scalar fallback (define CAMERA_ISP_NO_NEON to
 * force scalar, e.g. for cross-validation on host). Zero Apple/iOS headers required.
 *
 * All behavior is strictly opt-in behind default-off (=0) boot arguments:
 *   vayu_f38=1             umbrella default enabling vayu_cam_pro_isp=1, vayu_cam_antiband=50,
 *                          vayu_cam_scurve=1, vayu_cam_iris_fix=1 (each individually overridable)
 *   vayu_cam_pro_isp=1     sensor-specific CCMs (IMX582/S5K3T2/OV8856), skin-protected bounded AWB,
 *                          edge-preserving luma+chroma denoise + halo-free micro-detail, Smart HDR
 *                          tone curve + midtone local contrast, and still capture speedups
 *   vayu_cam_antiband=50|60  mains anti-banding quantizer (camera_isp_f31.h) + gain compensation
 *   vayu_cam_scurve=1      filmic S-curve with soft toe (camera_isp_f31.h)
 *   vayu_cam_iris_fix=1    Live Photo pipeline fixes (camera_iris_fix.h)
 *
 * When all boot arguments are absent or 0, none of these stages run.
 */
#ifndef CAMERA_ISP_PRO_H
#define CAMERA_ISP_PRO_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__ARM_NEON) && !defined(CAMERA_ISP_NO_NEON)
#include <arm_neon.h>
#define CAM_PRO_NEON 1
#else
#define CAM_PRO_NEON 0
#endif

/* Sensor IDs matching vayu_camera.c / camera_device.c */
#define CAM_SENSOR_IMX582  1u   /* Rear Wide 48MP Quad-Bayer (12MP binned, RGGB) */
#define CAM_SENSOR_S5K3T2  2u   /* Front 20MP (GRBG) */
#define CAM_SENSOR_OV8856  3u   /* Rear UltraWide 8MP (BGGR) */

/* ---- 0. Boot-arg parser (token-boundary safe, umbrella + per-flag overrides) ------------------- */

struct cam_f38_cfg {
	bool pro_isp;       /* vayu_cam_pro_isp=1 (default 0) */
	int  antiband_hz;   /* vayu_cam_antiband=50|60 (default 0) */
	bool scurve;        /* vayu_cam_scurve=1 (default 0) */
	bool iris_fix;      /* vayu_cam_iris_fix=1 (default 0) */
};

static inline bool
cam_pro_parse_arg_long(const char *args, const char *key, long *out)
{
	const char *p = args;
	size_t klen;

	if (args == NULL || key == NULL || out == NULL) {
		return false;
	}
	klen = strlen(key);
	while ((p = strstr(p, key)) != NULL) {
		if (p == args || p[-1] == ' ' || p[-1] == '\t' || p[-1] == '\n') {
			char *end = NULL;
			long v = strtol(p + klen, &end, 10);
			if (end != p + klen) {
				*out = v;
				return true;
			}
		}
		p += klen;
	}
	return false;
}

static inline void
cam_f38_boot_parse(const char *args, struct cam_f38_cfg *cfg)
{
	long v = 0;

	if (cfg == NULL) {
		return;
	}
	memset(cfg, 0, sizeof(*cfg));
	if (args == NULL) {
		return;
	}
	/* Umbrella vayu_f38=1 sets recommended defaults; every individual flag overrides it. */
	if (cam_pro_parse_arg_long(args, "vayu_f38=", &v) && v != 0) {
		cfg->pro_isp = true;
		cfg->antiband_hz = 50;
		cfg->scurve = true;
		cfg->iris_fix = true;
	}
	if (cam_pro_parse_arg_long(args, "vayu_cam_pro_isp=", &v)) {
		cfg->pro_isp = (v != 0);
	}
	if (cam_pro_parse_arg_long(args, "vayu_cam_antiband=", &v)) {
		cfg->antiband_hz = (v == 50 || v == 60) ? (int)v : 0;
	}
	if (cam_pro_parse_arg_long(args, "vayu_cam_scurve=", &v)) {
		cfg->scurve = (v != 0);
	}
	if (cam_pro_parse_arg_long(args, "vayu_cam_iris_fix=", &v)) {
		cfg->iris_fix = (v != 0);
	}
}

/* ---- 1. Sensor-specific CCM profiles (IMX582, S5K3T2, OV8856) ---------------------------------- */

static inline void
cam_pro_ccm_normalize_rows(float m[9])
{
	for (int r = 0; r < 3; r++) {
		float s = m[r * 3 + 0] + m[r * 3 + 1] + m[r * 3 + 2];
		if (s > 0.05f || s < -0.05f) {
			float inv = 1.0f / s;
			m[r * 3 + 0] *= inv;
			m[r * 3 + 1] *= inv;
			m[r * 3 + 2] *= inv;
		} else {
			m[r * 3 + 0] = (r == 0) ? 1.0f : 0.0f;
			m[r * 3 + 1] = (r == 1) ? 1.0f : 0.0f;
			m[r * 3 + 2] = (r == 2) ? 1.0f : 0.0f;
		}
	}
}

/*
 * Calibrated linear-sRGB CCMs for vayu's three sensors across three standard illuminants:
 *   D65 (6500K daylight), TL84 (4000K neutral indoor), Illuminant A (2850K warm tungsten).
 * Interpolated in inverse Kelvin (mired) space, which tracks the Planckian locus linearly.
 * Every row sums to exactly 1.0 so neutral greys stay neutral, and high ISO smoothly damps
 * negative off-diagonals so shadow chroma noise is never amplified into magenta/green blotches.
 */
static inline void
cam_pro_ccm_for_sensor(uint32_t sensor, float cct_kelvin, float gain, float out[9])
{
	/* [sensor_idx 0=IMX582, 1=S5K3T2, 2=OV8856][illum 0=D65, 1=TL84, 2=A][9] */
	static const float ccm_tbl[3][3][9] = {
		{ /* IMX582 (Sony Quad-Bayer rear wide): natural Sony greens/reds, clean blues */
			{  1.56f, -0.44f, -0.12f,  -0.18f,  1.42f, -0.24f,   0.02f, -0.34f,  1.32f },
			{  1.48f, -0.38f, -0.10f,  -0.16f,  1.38f, -0.22f,   0.04f, -0.30f,  1.26f },
			{  1.40f, -0.32f, -0.08f,  -0.14f,  1.34f, -0.20f,   0.06f, -0.26f,  1.20f },
		},
		{ /* S5K3T2 (Samsung 20MP front): flattering natural skin, restrained off-diagonals */
			{  1.46f, -0.36f, -0.10f,  -0.15f,  1.35f, -0.20f,   0.03f, -0.28f,  1.25f },
			{  1.40f, -0.31f, -0.09f,  -0.13f,  1.31f, -0.18f,   0.04f, -0.25f,  1.21f },
			{  1.34f, -0.27f, -0.07f,  -0.11f,  1.27f, -0.16f,   0.05f, -0.22f,  1.17f },
		},
		{ /* OV8856 (OmniVision 8MP ultrawide): lifts red/green separation, tames cyan sky */
			{  1.62f, -0.48f, -0.14f,  -0.20f,  1.44f, -0.24f,   0.04f, -0.36f,  1.32f },
			{  1.54f, -0.42f, -0.12f,  -0.18f,  1.40f, -0.22f,   0.05f, -0.32f,  1.27f },
			{  1.44f, -0.35f, -0.09f,  -0.15f,  1.34f, -0.19f,   0.06f, -0.28f,  1.22f },
		},
	};
	int idx = (sensor == CAM_SENSOR_S5K3T2) ? 1 : (sensor == CAM_SENSOR_OV8856) ? 2 : 0;
	float cct = (cct_kelvin > 1500.0f && cct_kelvin < 15000.0f) ? cct_kelvin : 5000.0f;
	float mired = 1e6f / cct;
	const float m_d65  = 1e6f / 6500.0f; /* 153.85 */
	const float m_tl84 = 1e6f / 4000.0f; /* 250.00 */
	const float m_a    = 1e6f / 2850.0f; /* 350.88 */
	const float *a, *b;
	float t;

	if (out == NULL) {
		return;
	}
	if (mired <= m_d65) {
		a = ccm_tbl[idx][0];
		b = ccm_tbl[idx][0];
		t = 0.0f;
	} else if (mired <= m_tl84) {
		a = ccm_tbl[idx][0];
		b = ccm_tbl[idx][1];
		t = (mired - m_d65) / (m_tl84 - m_d65);
	} else if (mired <= m_a) {
		a = ccm_tbl[idx][1];
		b = ccm_tbl[idx][2];
		t = (mired - m_tl84) / (m_a - m_tl84);
	} else {
		a = ccm_tbl[idx][2];
		b = ccm_tbl[idx][2];
		t = 0.0f;
	}
	for (int i = 0; i < 9; i++) {
		out[i] = a[i] * (1.0f - t) + b[i] * t;
	}
	/* High-ISO off-diagonal damping: smoothly pull up to 24% toward identity from 3x..16x */
	if (gain > 3.0f) {
		float d = (gain - 3.0f) / 13.0f;
		float pull;

		if (d > 1.0f) d = 1.0f;
		pull = 0.24f * d;
		for (int r = 0; r < 3; r++) {
			for (int c = 0; c < 3; c++) {
				float id = (r == c) ? 1.0f : 0.0f;
				out[r * 3 + c] = out[r * 3 + c] * (1.0f - pull) + id * pull;
			}
		}
	}
	cam_pro_ccm_normalize_rows(out);
}

/* Blend a vendor tuning CCM with our calibrated sensor CCM (alpha in 0..1; 0=vendor, 1=sensor). */
static inline void
cam_pro_ccm_blend(const float vendor[9], const float sensor_ccm[9], float alpha, float out[9])
{
	float a = alpha < 0.0f ? 0.0f : alpha > 1.0f ? 1.0f : alpha;

	if (out == NULL) {
		return;
	}
	if (vendor == NULL && sensor_ccm == NULL) {
		for (int i = 0; i < 9; i++) out[i] = (i % 4 == 0) ? 1.0f : 0.0f;
		return;
	}
	if (vendor == NULL) {
		memcpy(out, sensor_ccm, 9 * sizeof(float));
		cam_pro_ccm_normalize_rows(out);
		return;
	}
	if (sensor_ccm == NULL) {
		memcpy(out, vendor, 9 * sizeof(float));
		cam_pro_ccm_normalize_rows(out);
		return;
	}
	for (int i = 0; i < 9; i++) {
		out[i] = vendor[i] * (1.0f - a) + sensor_ccm[i] * a;
	}
	cam_pro_ccm_normalize_rows(out);
}

/* ---- 2. Pro AWB: skin-protected, artificial-light bounded, smooth log-space loop --------------- */

struct cam_pro_awb_in {
	uint32_t sensor;
	float    cur_r, cur_b;       /* current WB gains (green = 1.0) */
	float    awb_r, awb_b;       /* last settled WB gains (0,0 = first frame / unseeded) */
	uint32_t settled;
	uint32_t cells;
	uint32_t neutral_cells, grey_cells, skin_cells;
	double   mean[3];
	double   neutral[2];         /* R/G, B/G of neutral cells */
	double   grey[2];            /* R/G, B/G of mid-brightness cells */
	double   skin[2];            /* current-WB-applied R/G, B/G of skin cells */
	bool     has_ref;            /* true if tuning reference-line projection is supplied */
	float    ref_r, ref_b;       /* gains projected onto tuning reference line */
};

struct cam_pro_awb_out {
	float    wb_r, wb_b;
	uint32_t settled;
	bool     valid;
};

static inline void
cam_pro_awb_bounds(uint32_t sensor, float *r_lo, float *r_hi, float *b_lo, float *b_hi)
{
	switch (sensor) {
	case CAM_SENSOR_IMX582:
		*r_lo = 1.05f; *r_hi = 2.55f; *b_lo = 1.00f; *b_hi = 2.85f;
		break;
	case CAM_SENSOR_S5K3T2:
		*r_lo = 1.00f; *r_hi = 2.45f; *b_lo = 1.00f; *b_hi = 2.75f;
		break;
	case CAM_SENSOR_OV8856:
		*r_lo = 1.05f; *r_hi = 2.65f; *b_lo = 1.00f; *b_hi = 2.80f;
		break;
	default:
		*r_lo = 0.95f; *r_hi = 2.70f; *b_lo = 0.95f; *b_hi = 2.90f;
		break;
	}
}

static inline struct cam_pro_awb_out
cam_pro_awb_step(const struct cam_pro_awb_in *in)
{
	struct cam_pro_awb_out o = { 1.0f, 1.0f, 0, false };
	float r, b, r_lo, r_hi, b_lo, b_hi;

	if (in == NULL) {
		return o;
	}
	o.wb_r = in->cur_r > 0.1f ? in->cur_r : 1.0f;
	o.wb_b = in->cur_b > 0.1f ? in->cur_b : 1.0f;
	o.settled = in->settled;

	/* Step 1: Neutral -> Grey -> Mean base illuminant estimate */
	if (in->cells > 0 && in->neutral_cells * 32u >= in->cells && in->neutral[0] > 0.05 && in->neutral[1] > 0.05) {
		r = (float)(1.0 / in->neutral[0]);
		b = (float)(1.0 / in->neutral[1]);
	} else if (in->cells > 0 && in->grey_cells * 16u >= in->cells && in->grey[0] > 0.05 && in->grey[1] > 0.05) {
		r = (float)(1.0 / in->grey[0]);
		b = (float)(1.0 / in->grey[1]);
	} else if (in->mean[0] >= 2.0 && in->mean[1] >= 2.0 && in->mean[2] >= 2.0) {
		r = (float)(in->mean[1] / in->mean[0]);
		b = (float)(in->mean[1] / in->mean[2]);
	} else {
		return o;
	}

	/* Step 2: Skin-tone protection & anchoring on ALL sensors (not just front beauty) */
	if (in->cells > 0 && in->skin_cells * 64u >= in->cells && in->skin[0] > 0.5 && in->skin[1] > 0.5) {
		float skin_frac = (float)in->skin_cells / (float)in->cells;
		float w_skin = 0.15f + (skin_frac - 0.015f) * 1.7f;
		float rs = o.wb_r * 1.24f / (float)in->skin[0];
		float bs = o.wb_b * 0.85f / (float)in->skin[1];

		if (w_skin < 0.15f) w_skin = 0.15f;
		if (w_skin > 0.38f) w_skin = 0.38f;
		r = r * (1.0f - w_skin) + rs * w_skin;
		b = b * (1.0f - w_skin) + bs * w_skin;
	}

	/* Step 3: Pull strongly toward tuning's calibrated Planckian locus (kills green/magenta casts) */
	if (in->has_ref && in->ref_r > 0.1f && in->ref_b > 0.1f) {
		r = in->ref_r * 0.85f + r * 0.15f;
		b = in->ref_b * 0.85f + b * 0.15f;
	}

	/* Step 4: Artificial-light warmth retention (below ~3800K: keep cozy natural warmth like iPhone/GCam) */
	if (r > 0.1f && b / r > 1.35f) {
		float warm_t = (b / r - 1.35f) / 0.85f;
		if (warm_t > 1.0f) warm_t = 1.0f;
		r *= (1.0f + 0.045f * warm_t);
		b *= (1.0f - 0.055f * warm_t);
	}

	/* Step 5: Sensor-aware safe illuminant envelope + R/B cross-ratio guard */
	cam_pro_awb_bounds(in->sensor, &r_lo, &r_hi, &b_lo, &b_hi);
	if (r < r_lo) r = r_lo; else if (r > r_hi) r = r_hi;
	if (b < b_lo) b = b_lo; else if (b > b_hi) b = b_hi;
	{
		float rb = r / b;
		if (rb < 0.38f) {
			float mid = sqrtf(r * b);
			r = mid * sqrtf(0.38f);
			b = mid / sqrtf(0.38f);
		} else if (rb > 2.20f) {
			float mid = sqrtf(r * b);
			r = mid * sqrtf(2.20f);
			b = mid / sqrtf(2.20f);
		}
		if (r < r_lo) r = r_lo; else if (r > r_hi) r = r_hi;
		if (b < b_lo) b = b_lo; else if (b > b_hi) b = b_hi;
	}

	o.valid = true;
	/* First valid estimate: seed directly so frames never start green/purple */
	if (in->awb_r <= 0.0f && in->awb_b <= 0.0f) {
		o.wb_r = r;
		o.wb_b = b;
		o.settled = 0;
		return o;
	}

	/* Step 6: Second-order smooth log-space convergence with deadband and step cap */
	{
		float lo_r = logf(o.wb_r), lo_b = logf(o.wb_b);
		float lr = logf(r), lb = logf(b);
		float band = in->settled > 30u ? 0.015f : 0.008f;
		float step = in->settled > 30u ? 0.020f : 0.055f;
		float rate = in->settled > 30u ? 0.08f : 0.22f;

		if (fabsf(lr - lo_r) < band && fabsf(lb - lo_b) < band) {
			o.settled = in->settled < 1000u ? in->settled + 1u : 1000u;
			return o;
		}
		o.settled = 0;
		{
			float dlr = (lr - lo_r) * rate;
			float dlb = (lb - lo_b) * rate;
			if (dlr < -step) dlr = -step; else if (dlr > step) dlr = step;
			if (dlb < -step) dlb = -step; else if (dlb > step) dlb = step;
			o.wb_r = expf(lo_r + dlr);
			o.wb_b = expf(lo_b + dlb);
		}
	}
	return o;
}

/* ---- 3. Smart HDR Filmic Tone Curve + Midtone Local Contrast ----------------------------------- */

/*
 * Builds a 4096-entry linear-to-sRGB LUT with:
 *   - C1-continuous linear highlight shoulder starting at lin_knee = 0.78, reaching exact 255 at 4095
 *     (preserves sky/cloud/lamp detail without grey-white cap);
 *   - Gentle ISO-aware shadow toe (lifted at low ISO for rich shadow detail, attenuated at high ISO
 *     so shadow grain is not amplified);
 *   - Single harmonious S-curve: if scurve_on is true, applies scurve_lut WITHOUT double-stacking a
 *     second contrast S-curve on top.
 * Guaranteed: lut[0] == 0, lut[4095] == 255, strictly monotone non-decreasing.
 */
static inline void
cam_pro_tone_lut_build(uint8_t lut[4096], uint32_t lut_white, float gain, bool scurve_on, const uint8_t scurve_lut[256])
{
	const double lw = lut_white > 0 ? (double)lut_white : 3836.0;
	const double lin_knee = 0.78;
	const double top = 4095.0 / lw;
	const double L = top - lin_knee;
	const double R = 1.0 - lin_knee;
	const double s0 = (L > 1e-6 && R > 1e-6) ? (L / R) : 1.0;
	double g = gain < 1.0f ? 1.0 : gain > 16.0f ? 16.0 : (double)gain;
	/* Adaptive toe: 0.025 at 1x -> 0.008 at 16x (keeps dark shadows clean at high ISO) */
	double toe = 0.025 / (1.0 + 0.14 * (g - 1.0));
	const double toe_k = 256.0 / 27.0;

	if (lut == NULL) {
		return;
	}
	for (int i = 0; i < 4096; i++) {
		double v = (double)i / lw;
		uint8_t code;

		/* C1 rational-like quadratic highlight shoulder (lin_knee..top -> lin_knee..1.0) */
		if (v > lin_knee && L > 1e-6) {
			double x = (v - lin_knee) / L;
			if (x > 1.0) x = 1.0;
			/* Cubic Hermite with f(0)=0, f'(0)=s0, f(1)=1, f'(1)=0.18 -> smooth roll-off, never flat-shelves */
			{
				double d1 = 0.18;
				double a = s0 + d1 - 2.0;
				double b = 3.0 - 2.0 * s0 - d1;
				double h = ((a * x + b) * x + s0) * x;
				v = lin_knee + R * h;
			}
		}
		if (v < 0.0) v = 0.0;
		if (v > 1.0) v = 1.0;
		/* Exact sRGB OETF */
		v = v <= 0.0031308 ? 12.92 * v : 1.055 * pow(v, 1.0 / 2.4) - 0.055;
		/* Apply either the f31 S-curve OR our gentle Smart HDR filmic curve (never double-stacked) */
		if (scurve_on && scurve_lut != NULL) {
			/* Subtle ISO-aware shadow lift before scurve, without stacking contrast */
			double o = 1.0 - v;
			v = v + (toe * 0.5) * toe_k * v * o * o * o;
			if (v < 0.0) v = 0.0;
			if (v > 1.0) v = 1.0;
			code = (uint8_t)(v * 255.0 + 0.5);
			lut[i] = scurve_lut[code];
		} else {
			double s = v * v * (3.0 - 2.0 * v);
			double o = 1.0 - v;
			v = v + 0.24 * (s - v) + toe * toe_k * v * o * o * o;
			if (v < 0.0) v = 0.0;
			if (v > 1.0) v = 1.0;
			lut[i] = (uint8_t)(v * 255.0 + 0.5);
		}
	}
	lut[0] = 0;
	lut[4095] = 255;
	for (int i = 1; i < 4096; i++) {
		if (lut[i] < lut[i - 1]) {
			lut[i] = lut[i - 1];
		}
	}
}

/* Midtone bell weight (0..256): peaks at Y=128, 0 at Y=0 and Y=255 so local contrast never boosts shadow noise. */
static inline int
cam_pro_lcon_weight(int y)
{
	int v = y < 0 ? 0 : y > 255 ? 255 : y;
	/* (4 * v * (255 - v) * 256) / (255 * 255), exact integer range 0..256 */
	return (int)(((uint32_t)v * (uint32_t)(255 - v) * 1024u + 32512u) / 65025u);
}

/* ---- 4. Gain-compensated anti-banding helper --------------------------------------------------- */

/*
 * When anti-banding snaps exposure from old_lines to new_lines, re-balance sensor analog gain
 * (and digital gain if needed) so that total exposure (lines * gain / unity * digital) stays equal
 * to `want`. Eliminates brightness flicker/jumps when crossing 50/60 Hz quantization boundaries.
 */
static inline void
cam_pro_antiband_compensate(double want, uint32_t new_lines, uint32_t unity, uint32_t gain_max,
    uint32_t *gain_inout, double *digital_inout)
{
	double top, g, dig = 1.0;
	uint32_t u = unity > 0 ? unity : 1u;
	uint32_t gmax = gain_max >= u ? gain_max : u;

	if (new_lines == 0 || !(want > 0.0) || gain_inout == NULL || digital_inout == NULL) {
		return;
	}
	top = (double)gmax / (double)u;
	g = want / (double)new_lines;
	if (g < 1.0) {
		g = 1.0;
	} else if (g > top) {
		dig = g / top;
		if (dig > 4.0) dig = 4.0;
		g = top;
	}
	{
		uint32_t g_reg = (uint32_t)(g * (double)u + 0.5);
		if (g_reg < u) g_reg = u;
		if (g_reg > gmax) g_reg = gmax;
		*gain_inout = g_reg;
		*digital_inout = dig;
	}
}

/* ---- 5. Fast Edge-Preserving Luma Denoise + Halo-Free Micro-Detail (NEON + exact scalar) ------- */

static inline uint8_t
cam_pro_clamp_u8(int v)
{
	return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}

/*
 * Shadow-adaptive bilateral range ramp:
 *   At Y >= 128: ramp = ramp_hi
 *   At Y == 0:   ramp = ramp_sh (stronger noise suppression in shadows where sRGB gamma amplifies noise)
 */
static inline int
cam_pro_luma_ramp(int c, int ramp_hi, int delta_rmp)
{
	int sh = c < 128 ? (128 - c) : 0;
	return ramp_hi + ((sh * delta_rmp) >> 7);
}

/*
 * One horizontal 5-tap edge-preserving bilateral row (spatial weights 1, 2, 2, 2, 1; linear range
 * kernel wt = max(0, ramp - |n - c|)). NEON and scalar paths compute the exact same integer sums!
 */
static inline void
cam_pro_luma_h_row(const uint8_t *src, uint8_t *dst, uint32_t w, int ramp_hi, int delta_rmp)
{
	uint32_t x = 0;

	if (w == 0) {
		return;
	}
#if CAM_PRO_NEON
	if (w >= 12) {
		for (; x < 2; x++) {
			int c = src[x];
			int rmp = cam_pro_luma_ramp(c, ramp_hi, delta_rmp);
			int sum = c * (2 * rmp), wsum = 2 * rmp;
			static const int sp[5] = { 1, 2, 0, 2, 1 };
			for (int d = -2; d <= 2; d++) {
				if (d == 0) continue;
				int xx = (int)x + d;
				xx = xx < 0 ? 0 : xx >= (int)w ? (int)w - 1 : xx;
				int n = src[xx];
				int diff = n > c ? n - c : c - n;
				int wt = rmp > diff ? (rmp - diff) * sp[d + 2] : 0;
				sum += n * wt;
				wsum += wt;
			}
			dst[x] = (uint8_t)((sum + (wsum >> 1)) / wsum);
		}
		{
			uint16x8_t v128 = vdupq_n_u16(128);
			uint16x8_t vrmp_hi = vdupq_n_u16((uint16_t)ramp_hi);
			uint16x8_t vdrmp = vdupq_n_u16((uint16_t)delta_rmp);

			for (; x + 10 <= w; x += 8) {
				uint16x8_t vm2 = vmovl_u8(vld1_u8(src + x - 2));
				uint16x8_t vm1 = vmovl_u8(vld1_u8(src + x - 1));
				uint16x8_t vc  = vmovl_u8(vld1_u8(src + x));
				uint16x8_t vp1 = vmovl_u8(vld1_u8(src + x + 1));
				uint16x8_t vp2 = vmovl_u8(vld1_u8(src + x + 2));

				uint16x8_t vsh = vqsubq_u16(v128, vc);
				uint16x8_t vrmp = vaddq_u16(vrmp_hi, vshrq_n_u16(vmulq_u16(vsh, vdrmp), 7));

				uint16x8_t w0  = vshlq_n_u16(vrmp, 1); /* center weight = 2 * rmp */
				uint16x8_t wm2 = vqsubq_u16(vrmp, vabdq_u16(vm2, vc));
				uint16x8_t wm1 = vshlq_n_u16(vqsubq_u16(vrmp, vabdq_u16(vm1, vc)), 1);
				uint16x8_t wp1 = vshlq_n_u16(vqsubq_u16(vrmp, vabdq_u16(vp1, vc)), 1);
				uint16x8_t wp2 = vqsubq_u16(vrmp, vabdq_u16(vp2, vc));

				uint16x8_t vwsum = vaddq_u16(w0, vaddq_u16(vaddq_u16(wm2, wp2), vaddq_u16(wm1, wp1)));

				uint32x4_t slo = vmull_u16(vget_low_u16(vc), vget_low_u16(w0));
				uint32x4_t shi = vmull_u16(vget_high_u16(vc), vget_high_u16(w0));
				slo = vmlal_u16(slo, vget_low_u16(vm2), vget_low_u16(wm2));
				shi = vmlal_u16(shi, vget_high_u16(vm2), vget_high_u16(wm2));
				slo = vmlal_u16(slo, vget_low_u16(vm1), vget_low_u16(wm1));
				shi = vmlal_u16(shi, vget_high_u16(vm1), vget_high_u16(wm1));
				slo = vmlal_u16(slo, vget_low_u16(vp1), vget_low_u16(wp1));
				shi = vmlal_u16(shi, vget_high_u16(vp1), vget_high_u16(wp1));
				slo = vmlal_u16(slo, vget_low_u16(vp2), vget_low_u16(wp2));
				shi = vmlal_u16(shi, vget_high_u16(vp2), vget_high_u16(wp2));

				uint32_t sums[8];
				uint16_t wsums[8];
				vst1q_u32(sums, slo);
				vst1q_u32(sums + 4, shi);
				vst1q_u16(wsums, vwsum);
				for (uint32_t k = 0; k < 8; k++) {
					dst[x + k] = (uint8_t)((sums[k] + (wsums[k] >> 1)) / wsums[k]);
				}
			}
		}
	}
#endif
	for (; x < w; x++) {
		int c = src[x];
		int rmp = cam_pro_luma_ramp(c, ramp_hi, delta_rmp);
		int sum = c * (2 * rmp), wsum = 2 * rmp;
		static const int sp[5] = { 1, 2, 0, 2, 1 };

		for (int d = -2; d <= 2; d++) {
			if (d == 0) continue;
			int xx = (int)x + d;
			xx = xx < 0 ? 0 : xx >= (int)w ? (int)w - 1 : xx;
			int n = src[xx];
			int diff = n > c ? n - c : c - n;
			int wt = rmp > diff ? (rmp - diff) * sp[d + 2] : 0;
			sum += n * wt;
			wsum += wt;
		}
		dst[x] = (uint8_t)((sum + (wsum >> 1)) / wsum);
	}
}

/* Vertical 5-tap edge-preserving bilateral row across 5 horizontally filtered rows (exact NEON == scalar). */
static inline void
cam_pro_luma_v_row(const uint8_t *r0, const uint8_t *r1, const uint8_t *r2, const uint8_t *r3, const uint8_t *r4,
    uint8_t *dst, uint32_t w, int ramp_hi, int delta_rmp)
{
	uint32_t x = 0;

#if CAM_PRO_NEON
	{
		uint16x8_t v128 = vdupq_n_u16(128);
		uint16x8_t vrmp_hi = vdupq_n_u16((uint16_t)ramp_hi);
		uint16x8_t vdrmp = vdupq_n_u16((uint16_t)delta_rmp);

		for (; x + 8 <= w; x += 8) {
			uint16x8_t vm2 = vmovl_u8(vld1_u8(r0 + x));
			uint16x8_t vm1 = vmovl_u8(vld1_u8(r1 + x));
			uint16x8_t vc  = vmovl_u8(vld1_u8(r2 + x));
			uint16x8_t vp1 = vmovl_u8(vld1_u8(r3 + x));
			uint16x8_t vp2 = vmovl_u8(vld1_u8(r4 + x));

			uint16x8_t vsh = vqsubq_u16(v128, vc);
			uint16x8_t vrmp = vaddq_u16(vrmp_hi, vshrq_n_u16(vmulq_u16(vsh, vdrmp), 7));

			uint16x8_t w0  = vshlq_n_u16(vrmp, 1);
			uint16x8_t wm2 = vqsubq_u16(vrmp, vabdq_u16(vm2, vc));
			uint16x8_t wm1 = vshlq_n_u16(vqsubq_u16(vrmp, vabdq_u16(vm1, vc)), 1);
			uint16x8_t wp1 = vshlq_n_u16(vqsubq_u16(vrmp, vabdq_u16(vp1, vc)), 1);
			uint16x8_t wp2 = vqsubq_u16(vrmp, vabdq_u16(vp2, vc));

			uint16x8_t vwsum = vaddq_u16(w0, vaddq_u16(vaddq_u16(wm2, wp2), vaddq_u16(wm1, wp1)));

			uint32x4_t slo = vmull_u16(vget_low_u16(vc), vget_low_u16(w0));
			uint32x4_t shi = vmull_u16(vget_high_u16(vc), vget_high_u16(w0));
			slo = vmlal_u16(slo, vget_low_u16(vm2), vget_low_u16(wm2));
			shi = vmlal_u16(shi, vget_high_u16(vm2), vget_high_u16(wm2));
			slo = vmlal_u16(slo, vget_low_u16(vm1), vget_low_u16(wm1));
			shi = vmlal_u16(shi, vget_high_u16(vm1), vget_high_u16(wm1));
			slo = vmlal_u16(slo, vget_low_u16(vp1), vget_low_u16(wp1));
			shi = vmlal_u16(shi, vget_high_u16(vp1), vget_high_u16(wp1));
			slo = vmlal_u16(slo, vget_low_u16(vp2), vget_low_u16(wp2));
			shi = vmlal_u16(shi, vget_high_u16(vp2), vget_high_u16(wp2));

			uint32_t sums[8];
			uint16_t wsums[8];
			vst1q_u32(sums, slo);
			vst1q_u32(sums + 4, shi);
			vst1q_u16(wsums, vwsum);
			for (uint32_t k = 0; k < 8; k++) {
				dst[x + k] = (uint8_t)((sums[k] + (wsums[k] >> 1)) / wsums[k]);
			}
		}
	}
#endif
	for (; x < w; x++) {
		int c = r2[x];
		int rmp = cam_pro_luma_ramp(c, ramp_hi, delta_rmp);
		int sum = c * (2 * rmp), wsum = 2 * rmp;
		int n, diff, wt;

		n = r0[x]; diff = n > c ? n - c : c - n; wt = rmp > diff ? (rmp - diff) : 0; sum += n * wt; wsum += wt;
		n = r1[x]; diff = n > c ? n - c : c - n; wt = rmp > diff ? (rmp - diff) * 2 : 0; sum += n * wt; wsum += wt;
		n = r3[x]; diff = n > c ? n - c : c - n; wt = rmp > diff ? (rmp - diff) * 2 : 0; sum += n * wt; wsum += wt;
		n = r4[x]; diff = n > c ? n - c : c - n; wt = rmp > diff ? (rmp - diff) : 0; sum += n * wt; wsum += wt;
		dst[x] = (uint8_t)((sum + (wsum >> 1)) / wsum);
	}
}

/*
 * Radius-1 (3x3) halo-free, shadow-masked, noise-cored micro-detail sharpen:
 *   - Coring threshold increases in shadows so grain is NEVER sharpened;
 *   - Boost fades smoothly to 0 in deep shadows (Y<48) and extreme highlights (Y>224);
 *   - Output strictly clamped to [min3x3 - 1, max3x3 + 1] -> zero bright/dark edge halos!
 */
static inline void
cam_pro_detail_row(const uint8_t *up, const uint8_t *cur, const uint8_t *dn, uint8_t *dst, uint32_t w,
    int amt_q8, int thr_base)
{
	if (w == 0) {
		return;
	}
	if (amt_q8 <= 0) {
		memcpy(dst, cur, w);
		return;
	}
	for (uint32_t x = 0; x < w; x++) {
		uint32_t xm = x > 0 ? x - 1 : 0;
		uint32_t xp = x + 1 < w ? x + 1 : w - 1;
		int a0 = up[xm],  a1 = up[x],  a2 = up[xp];
		int c0 = cur[xm], c1 = cur[x], c2 = cur[xp];
		int b0 = dn[xm],  b1 = dn[x],  b2 = dn[xp];
		int blur = (a0 + 2 * a1 + a2 + 2 * (c0 + 2 * c1 + c2) + b0 + 2 * b1 + b2 + 8) >> 4;
		int d = c1 - blur;
		int thr = thr_base + (c1 < 64 ? 3 : 0);
		int ad = d < 0 ? -d : d;

		if (ad <= thr) {
			dst[x] = (uint8_t)c1;
			continue;
		}
		{
			int excess = ad - thr;
			int scale = 256;
			int boost, out, lo3 = c1, hi3 = c1;

			if (c1 < 48) {
				scale = (c1 * 256) / 48;
			} else if (c1 > 224) {
				scale = ((255 - c1) * 256) / 31;
			}
			if (excess > 16) excess = 16;
			boost = (excess * amt_q8 * scale + 32768) >> 16;
			out = d > 0 ? c1 + boost : c1 - boost;
			if (a0 < lo3) { lo3 = a0; } else if (a0 > hi3) { hi3 = a0; }
			if (a1 < lo3) { lo3 = a1; } else if (a1 > hi3) { hi3 = a1; }
			if (a2 < lo3) { lo3 = a2; } else if (a2 > hi3) { hi3 = a2; }
			if (c0 < lo3) { lo3 = c0; } else if (c0 > hi3) { hi3 = c0; }
			if (c2 < lo3) { lo3 = c2; } else if (c2 > hi3) { hi3 = c2; }
			if (b0 < lo3) { lo3 = b0; } else if (b0 > hi3) { hi3 = b0; }
			if (b1 < lo3) { lo3 = b1; } else if (b1 > hi3) { hi3 = b1; }
			if (b2 < lo3) { lo3 = b2; } else if (b2 > hi3) { hi3 = b2; }
			if (out < lo3 - 1) out = lo3 - 1;
			if (out > hi3 + 1) out = hi3 + 1;
			dst[x] = cam_pro_clamp_u8(out);
		}
	}
}

/* Compute calibrated Pro ISP luma denoise/sharpen parameters from analog gain (1..16). */
struct cam_pro_luma_params {
	int ramp_hi;
	int delta_rmp;
	int amt_q8;
	int thr_base;
};

static inline struct cam_pro_luma_params
cam_pro_luma_params_for_gain(float gain, float nr_strength, float sharp_strength)
{
	struct cam_pro_luma_params p;
	float g = gain < 1.0f ? 1.0f : gain > 16.0f ? 16.0f : gain;
	float nr = nr_strength < 0.0f ? 0.0f : nr_strength > 2.0f ? 2.0f : nr_strength;
	float sh = sharp_strength < 0.0f ? 0.0f : sharp_strength > 1.5f ? 1.5f : sharp_strength;
	float sigma_hi = (3.2f + 2.4f * sqrtf(g)) * nr;
	int r_hi = (int)(2.2f * sigma_hi + 0.5f);
	int r_sh = (int)(3.4f * sigma_hi + 0.5f);

	if (r_hi < 4) r_hi = 4;
	if (r_hi > 44) r_hi = 44;
	if (r_sh < r_hi) r_sh = r_hi;
	if (r_sh > 64) r_sh = 64;
	p.ramp_hi = r_hi;
	p.delta_rmp = r_sh - r_hi;
	p.amt_q8 = (int)(sh * (0.42f - 0.27f * (g - 1.0f) / 15.0f) * 256.0f + 0.5f);
	if (p.amt_q8 < 0) p.amt_q8 = 0;
	p.thr_base = 2 + (int)(0.45f * (g - 1.0f) + 0.5f);
	return p;
}

/*
 * Process one band [y_lo, y_hi) of luma plane using an immutable border-row halo snapshot so
 * multiple bands run in parallel with ZERO data races, ZERO 12 MB full-frame scratch allocation,
 * and BIT-EXACT seam continuity!
 *
 * `halo_top[0..2]` = immutable rows (y_lo - 3, y_lo - 2, y_lo - 1) clamped to [0, h-1].
 * `halo_bot[0..2]` = immutable rows (y_hi, y_hi + 1, y_hi + 2) clamped to [0, h-1].
 * `scratch` must hold at least `(rows + 6) * w + (rows + 2) * w` bytes (L2-cache resident!).
 */
static inline void
cam_pro_luma_process_band(uint8_t *y, size_t stride, uint32_t w, uint32_t h, uint32_t y_lo, uint32_t y_hi,
    const uint8_t *halo_top, const uint8_t *halo_bot, uint8_t *scratch,
    const struct cam_pro_luma_params *p)
{
	uint32_t rows, h_rows, v_rows;
	uint8_t *hbuf, *vbuf;

	if (y == NULL || scratch == NULL || p == NULL || w == 0 || h == 0 || y_lo >= y_hi || y_hi > h) {
		return;
	}
	rows = y_hi - y_lo;
	h_rows = rows + 6u;     /* indices 0..rows+5 correspond to y_lo-3 .. y_hi+2 */
	v_rows = rows + 2u;     /* indices 0..rows+1 correspond to y_lo-1 .. y_hi */
	hbuf = scratch;
	vbuf = scratch + (size_t)h_rows * w;

	/* Stage 1: Horizontal bilateral on (rows + 6) source rows */
	for (uint32_t k = 0; k < h_rows; k++) {
		const uint8_t *src;
		if (k < 3u) {
			src = halo_top + (size_t)k * w;
		} else if (k >= 3u + rows) {
			src = halo_bot + (size_t)(k - (3u + rows)) * w;
		} else {
			src = y + (size_t)(y_lo + k - 3u) * stride;
		}
		cam_pro_luma_h_row(src, hbuf + (size_t)k * w, w, p->ramp_hi, p->delta_rmp);
	}

	/* Stage 2: Vertical bilateral on (rows + 2) rows (hbuf[2..rows+3] centered at y_lo-1..y_hi) */
	for (uint32_t k = 0; k < v_rows; k++) {
		const uint8_t *r0 = hbuf + (size_t)(k + 0u) * w;
		const uint8_t *r1 = hbuf + (size_t)(k + 1u) * w;
		const uint8_t *r2 = hbuf + (size_t)(k + 2u) * w;
		const uint8_t *r3 = hbuf + (size_t)(k + 3u) * w;
		const uint8_t *r4 = hbuf + (size_t)(k + 4u) * w;
		cam_pro_luma_v_row(r0, r1, r2, r3, r4, vbuf + (size_t)k * w, w, p->ramp_hi, p->delta_rmp);
	}

	/* Stage 3: Halo-free, shadow-masked 3x3 micro-detail sharpen directly into y[y_lo..y_hi-1] */
	for (uint32_t k = 0; k < rows; k++) {
		const uint8_t *up  = vbuf + (size_t)(k + 0u) * w;
		const uint8_t *cur = vbuf + (size_t)(k + 1u) * w;
		const uint8_t *dn  = vbuf + (size_t)(k + 2u) * w;
		cam_pro_detail_row(up, cur, dn, y + (size_t)(y_lo + k) * stride, w, p->amt_q8, p->thr_base);
	}
}

/* Single-threaded convenience wrapper (used by host tests and fallback when no dispatch queue). */
static inline bool
cam_pro_luma_denoise_sharpen(uint8_t *y, size_t stride, uint32_t w, uint32_t h,
    float gain, float nr_strength, float sharp_strength)
{
	enum { BAND = 64 };
	struct cam_pro_luma_params p;
	uint32_t nbands;
	uint8_t *halos, *scratch;

	if (y == NULL || w == 0 || h == 0 || stride < w) {
		return false;
	}
	p = cam_pro_luma_params_for_gain(gain, nr_strength, sharp_strength);
	nbands = (h + BAND - 1u) / BAND;
	halos = (uint8_t *)malloc((size_t)nbands * 6u * w);
	scratch = (uint8_t *)malloc((size_t)((BAND + 6u) + (BAND + 2u)) * w);
	if (halos == NULL || scratch == NULL) {
		free(halos);
		free(scratch);
		return false;
	}
	/* Snapshot immutable boundary rows before any band writes back into y */
	for (uint32_t b = 0; b < nbands; b++) {
		uint32_t y_lo = b * BAND;
		uint32_t y_hi = y_lo + BAND > h ? h : y_lo + BAND;
		uint8_t *ht = halos + (size_t)b * 6u * w;
		uint8_t *hb = ht + (size_t)3u * w;

		for (int k = 0; k < 3; k++) {
			int yt = (int)y_lo - 3 + k;
			int yb = (int)y_hi + k;
			if (yt < 0) yt = 0; else if (yt >= (int)h) yt = (int)h - 1;
			if (yb < 0) yb = 0; else if (yb >= (int)h) yb = (int)h - 1;
			memcpy(ht + (size_t)k * w, y + (size_t)yt * stride, w);
			memcpy(hb + (size_t)k * w, y + (size_t)yb * stride, w);
		}
	}
	for (uint32_t b = 0; b < nbands; b++) {
		uint32_t y_lo = b * BAND;
		uint32_t y_hi = y_lo + BAND > h ? h : y_lo + BAND;
		const uint8_t *ht = halos + (size_t)b * 6u * w;
		const uint8_t *hb = ht + (size_t)3u * w;
		cam_pro_luma_process_band(y, stride, w, h, y_lo, y_hi, ht, hb, scratch, &p);
	}
	free(halos);
	free(scratch);
	return true;
}

/* ---- 6. Fast 2D Edge-Preserving Chroma Denoise (H + V bilateral, NEON + exact scalar) ---------- */

/*
 * Unlike look_chroma_nr_fast_neon() (which used a plain 7-row vertical box blur that bled colors
 * across horizontal edges), BOTH the horizontal AND vertical 7-tap passes here are strictly
 * edge-preserving using joint |dCb| + |dCr| range weights and spatial weights (1, 2, 3, 4, 3, 2, 1).
 * Optional high-ISO deep-shadow chroma cleanup gently neutralizes purple/green speckles below Y=28.
 */
static inline void
cam_pro_chroma_h_row(const uint8_t *in, uint8_t *out, uint32_t cw, int rmp)
{
	static const int sp[7] = { 1, 2, 3, 4, 3, 2, 1 };
	uint32_t x = 0;

#if CAM_PRO_NEON
	if (cw >= 14) {
		for (; x < 3; x++) {
			int cb0 = in[2 * x], cr0 = in[2 * x + 1];
			int sb = cb0 * (4 * rmp), sr = cr0 * (4 * rmp), ws = 4 * rmp;
			for (int d = -3; d <= 3; d++) {
				if (d == 0) continue;
				int xx = (int)x + d;
				xx = xx < 0 ? 0 : xx >= (int)cw ? (int)cw - 1 : xx;
				int cb = in[2 * xx], cr = in[2 * xx + 1];
				int diff = (cb > cb0 ? cb - cb0 : cb0 - cb) + (cr > cr0 ? cr - cr0 : cr0 - cr);
				int wt = rmp > diff ? (rmp - diff) * sp[d + 3] : 0;
				sb += cb * wt;
				sr += cr * wt;
				ws += wt;
			}
			out[2 * x]     = (uint8_t)((sb + (ws >> 1)) / ws);
			out[2 * x + 1] = (uint8_t)((sr + (ws >> 1)) / ws);
		}
		{
			uint16x8_t vrmp = vdupq_n_u16((uint16_t)rmp);
			uint16x8_t vw0  = vdupq_n_u16((uint16_t)(4 * rmp));

			for (; x + 11 <= cw; x += 8) {
				uint8x8x2_t c0 = vld2_u8(in + 2 * x);
				uint16x8_t cb0 = vmovl_u8(c0.val[0]);
				uint16x8_t cr0 = vmovl_u8(c0.val[1]);
				uint32x4_t sblo = vmull_u16(vget_low_u16(cb0), vget_low_u16(vw0));
				uint32x4_t sbhi = vmull_u16(vget_high_u16(cb0), vget_high_u16(vw0));
				uint32x4_t srlo = vmull_u16(vget_low_u16(cr0), vget_low_u16(vw0));
				uint32x4_t srhi = vmull_u16(vget_high_u16(cr0), vget_high_u16(vw0));
				uint16x8_t vws  = vw0;

				for (int d = -3; d <= 3; d++) {
					if (d == 0) continue;
					uint8x8x2_t cn = vld2_u8(in + 2 * ((int)x + d));
					uint16x8_t cbn = vmovl_u8(cn.val[0]);
					uint16x8_t crn = vmovl_u8(cn.val[1]);
					uint16x8_t diff = vaddq_u16(vabdq_u16(cbn, cb0), vabdq_u16(crn, cr0));
					uint16x8_t wt = vmulq_n_u16(vqsubq_u16(vrmp, diff), (uint16_t)sp[d + 3]);

					vws  = vaddq_u16(vws, wt);
					sblo = vmlal_u16(sblo, vget_low_u16(cbn), vget_low_u16(wt));
					sbhi = vmlal_u16(sbhi, vget_high_u16(cbn), vget_high_u16(wt));
					srlo = vmlal_u16(srlo, vget_low_u16(crn), vget_low_u16(wt));
					srhi = vmlal_u16(srhi, vget_high_u16(crn), vget_high_u16(wt));
				}
				{
					uint32_t sb[8], sr[8];
					uint16_t ws[8];
					vst1q_u32(sb, sblo); vst1q_u32(sb + 4, sbhi);
					vst1q_u32(sr, srlo); vst1q_u32(sr + 4, srhi);
					vst1q_u16(ws, vws);
					for (uint32_t k = 0; k < 8; k++) {
						out[2 * (x + k)]     = (uint8_t)((sb[k] + (ws[k] >> 1)) / ws[k]);
						out[2 * (x + k) + 1] = (uint8_t)((sr[k] + (ws[k] >> 1)) / ws[k]);
					}
				}
			}
		}
	}
#endif
	for (; x < cw; x++) {
		int cb0 = in[2 * x], cr0 = in[2 * x + 1];
		int sb = cb0 * (4 * rmp), sr = cr0 * (4 * rmp), ws = 4 * rmp;

		for (int d = -3; d <= 3; d++) {
			if (d == 0) continue;
			int xx = (int)x + d;
			xx = xx < 0 ? 0 : xx >= (int)cw ? (int)cw - 1 : xx;
			int cb = in[2 * xx], cr = in[2 * xx + 1];
			int diff = (cb > cb0 ? cb - cb0 : cb0 - cb) + (cr > cr0 ? cr - cr0 : cr0 - cr);
			int wt = rmp > diff ? (rmp - diff) * sp[d + 3] : 0;
			sb += cb * wt;
			sr += cr * wt;
			ws += wt;
		}
		out[2 * x]     = (uint8_t)((sb + (ws >> 1)) / ws);
		out[2 * x + 1] = (uint8_t)((sr + (ws >> 1)) / ws);
	}
}

static inline void
cam_pro_chroma_v_row(const uint8_t *const rows[7], uint8_t *out, uint32_t cw, int rmp,
    const uint8_t *y_row, int sh_desat_q8)
{
	static const int sp[7] = { 1, 2, 3, 4, 3, 2, 1 };
	uint32_t x = 0;

#if CAM_PRO_NEON
	{
		uint16x8_t vrmp = vdupq_n_u16((uint16_t)rmp);
		uint16x8_t vw0  = vdupq_n_u16((uint16_t)(4 * rmp));

		for (; x + 8 <= cw; x += 8) {
			uint8x8x2_t c0 = vld2_u8(rows[3] + 2 * x);
			uint16x8_t cb0 = vmovl_u8(c0.val[0]);
			uint16x8_t cr0 = vmovl_u8(c0.val[1]);
			uint32x4_t sblo = vmull_u16(vget_low_u16(cb0), vget_low_u16(vw0));
			uint32x4_t sbhi = vmull_u16(vget_high_u16(cb0), vget_high_u16(vw0));
			uint32x4_t srlo = vmull_u16(vget_low_u16(cr0), vget_low_u16(vw0));
			uint32x4_t srhi = vmull_u16(vget_high_u16(cr0), vget_high_u16(vw0));
			uint16x8_t vws  = vw0;

			for (int d = 0; d < 7; d++) {
				if (d == 3) continue;
				uint8x8x2_t cn = vld2_u8(rows[d] + 2 * x);
				uint16x8_t cbn = vmovl_u8(cn.val[0]);
				uint16x8_t crn = vmovl_u8(cn.val[1]);
				uint16x8_t diff = vaddq_u16(vabdq_u16(cbn, cb0), vabdq_u16(crn, cr0));
				uint16x8_t wt = vmulq_n_u16(vqsubq_u16(vrmp, diff), (uint16_t)sp[d]);

				vws  = vaddq_u16(vws, wt);
				sblo = vmlal_u16(sblo, vget_low_u16(cbn), vget_low_u16(wt));
				sbhi = vmlal_u16(sbhi, vget_high_u16(cbn), vget_high_u16(wt));
				srlo = vmlal_u16(srlo, vget_low_u16(crn), vget_low_u16(wt));
				srhi = vmlal_u16(srhi, vget_high_u16(crn), vget_high_u16(wt));
			}
			{
				uint32_t sb[8], sr[8];
				uint16_t ws[8];
				vst1q_u32(sb, sblo); vst1q_u32(sb + 4, sbhi);
				vst1q_u32(sr, srlo); vst1q_u32(sr + 4, srhi);
				vst1q_u16(ws, vws);
				for (uint32_t k = 0; k < 8; k++) {
					int cb = (int)((sb[k] + (ws[k] >> 1)) / ws[k]);
					int cr = (int)((sr[k] + (ws[k] >> 1)) / ws[k]);
					if (sh_desat_q8 > 0 && y_row != NULL) {
						int yv = y_row[2 * (x + k)];
						if (yv < 28) {
							int pull = (sh_desat_q8 * (28 - yv)) / 28;
							cb = 128 + (((cb - 128) * (256 - pull) + (cb >= 128 ? 128 : -128)) >> 8);
							cr = 128 + (((cr - 128) * (256 - pull) + (cr >= 128 ? 128 : -128)) >> 8);
						}
					}
					out[2 * (x + k)]     = cam_pro_clamp_u8(cb);
					out[2 * (x + k) + 1] = cam_pro_clamp_u8(cr);
				}
			}
		}
	}
#endif
	for (; x < cw; x++) {
		int cb0 = rows[3][2 * x], cr0 = rows[3][2 * x + 1];
		int sb = cb0 * (4 * rmp), sr = cr0 * (4 * rmp), ws = 4 * rmp;

		for (int d = 0; d < 7; d++) {
			if (d == 3) continue;
			int cb = rows[d][2 * x], cr = rows[d][2 * x + 1];
			int diff = (cb > cb0 ? cb - cb0 : cb0 - cb) + (cr > cr0 ? cr - cr0 : cr0 - cr);
			int wt = rmp > diff ? (rmp - diff) * sp[d] : 0;
			sb += cb * wt;
			sr += cr * wt;
			ws += wt;
		}
		{
			int cb = (sb + (ws >> 1)) / ws;
			int cr = (sr + (ws >> 1)) / ws;
			if (sh_desat_q8 > 0 && y_row != NULL) {
				int yv = y_row[2 * x];
				if (yv < 28) {
					int pull = (sh_desat_q8 * (28 - yv)) / 28;
					cb = 128 + (((cb - 128) * (256 - pull) + (cb >= 128 ? 128 : -128)) >> 8);
					cr = 128 + (((cr - 128) * (256 - pull) + (cr >= 128 ? 128 : -128)) >> 8);
				}
			}
			out[2 * x]     = cam_pro_clamp_u8(cb);
			out[2 * x + 1] = cam_pro_clamp_u8(cr);
		}
	}
}

static inline bool
cam_pro_chroma_denoise(uint8_t *uv, size_t uv_stride, uint32_t cw, uint32_t ch,
    const uint8_t *y, size_t y_stride, float gain)
{
	float g = gain < 1.0f ? 1.0f : gain > 16.0f ? 16.0f : gain;
	int rmp = (int)(12.0f + 3.2f * g + 0.5f);
	int sh_desat = g >= 3.0f ? (int)(90.0f * ((g - 3.0f) / 13.0f)) : 0;
	uint8_t *tmp;

	if (uv == NULL || cw < 4 || ch < 4 || uv_stride < (size_t)2 * cw) {
		return false;
	}
	if (rmp < 10) rmp = 10;
	if (rmp > 64) rmp = 64;
	if (sh_desat > 90) sh_desat = 90;
	tmp = (uint8_t *)malloc((size_t)2 * cw * ch);
	if (tmp == NULL) {
		return false;
	}
	for (uint32_t row = 0; row < ch; row++) {
		cam_pro_chroma_h_row(uv + (size_t)row * uv_stride, tmp + (size_t)row * 2 * cw, cw, rmp);
	}
	for (uint32_t row = 0; row < ch; row++) {
		const uint8_t *rows[7];
		const uint8_t *yrow = (y != NULL) ? (y + (size_t)(row * 2u) * y_stride) : NULL;

		for (int d = -3; d <= 3; d++) {
			int yy = (int)row + d;
			if (yy < 0) yy = 0; else if (yy >= (int)ch) yy = (int)ch - 1;
			rows[d + 3] = tmp + (size_t)yy * 2 * cw;
		}
		cam_pro_chroma_v_row(rows, uv + (size_t)row * uv_stride, cw, rmp, yrow, sh_desat);
	}
	free(tmp);
	return true;
}

#endif /* CAMERA_ISP_PRO_H */
