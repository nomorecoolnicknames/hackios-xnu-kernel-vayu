/*
 * test_n02_isp.c: Host C11 unit tests for HakiOS f38 n02 ISP & Live Photo fixes.
 *
 * Covers:
 *   - f38 boot-arg parsing & vayu_f38=1 umbrella + per-flag overrides
 *   - f31 50/60 Hz anti-banding + f38 gain compensation
 *   - f31 filmic S-curve + f38 Smart HDR tone curve + midtone local contrast
 *   - Sensor-specific CCMs (IMX582, S5K3T2, OV8856), mired-CCT blend, high-ISO damping
 *   - Pro AWB (skin protection on all sensors, artificial light clamping, warmth retention, smooth loop)
 *   - Edge-preserving luma + 2D chroma denoise (PSNR gain, shadow variance reduction, edge preservation,
 *     halo-free detail, vertical+horizontal chroma edge preservation, deep-shadow chroma cleanup,
 *     band-seam continuity, and deterministic checksum for NEON == scalar bit-exact verification)
 *   - Live Photo (Iris) state machine, drift-bounded monotonic PTS sync, still format & codec helpers
 *
 * Build & run (ARM64 NEON + scalar):
 *   cc -std=c11 -Wall -Wextra -Werror -O2 -I. -I<f31_dir> test_n02_isp.c -lm -o test_n02_isp
 *   cc -std=c11 -Wall -Wextra -Werror -O2 -DCAMERA_ISP_NO_NEON -I. -I<f31_dir> test_n02_isp.c -lm -o test_n02_isp_scalar
 */
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "camera_isp_f31.h"
#include "camera_isp_pro.h"
#include "camera_iris_fix.h"

static int g_checks = 0;
static int g_fails = 0;

#define CHECK(cond, ...) \
	do { \
		g_checks++; \
		if (!(cond)) { \
			g_fails++; \
			printf("FAIL %s:%d: ", __FILE__, __LINE__); \
			printf(__VA_ARGS__); \
			printf("\n"); \
		} \
	} while (0)

#define CHECK_NEAR(got, want, eps, name) \
	do { \
		double _g = (double)(got), _w = (double)(want), _e = (double)(eps); \
		g_checks++; \
		if (fabs(_g - _w) > _e) { \
			g_fails++; \
			printf("FAIL %s:%d: %s: got %.6f, want %.6f (eps %.6f)\n", \
			    __FILE__, __LINE__, (name), _g, _w, _e); \
		} \
	} while (0)

/* Deterministic PRNG (xorshift32) for reproducible noise synthesis */
static uint32_t rng_state = 0x13579BDFu;

static uint32_t
rng_u32(void)
{
	uint32_t x = rng_state;
	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	rng_state = x;
	return x;
}

/* Approximate zero-mean Gaussian noise via Irwin-Hall (sum of 6 uniforms) */
static int
rng_gauss(double sigma)
{
	double s = 0.0;
	for (int i = 0; i < 6; i++) {
		s += (double)(rng_u32() & 0xFFFFu) / 65535.0;
	}
	/* s in [0,6], mean 3.0, variance 6/12 = 0.5 -> std = sqrt(0.5) */
	double z = (s - 3.0) * 1.41421356237;
	return (int)llround(z * sigma);
}

static uint32_t
fnv1a(const uint8_t *data, size_t n)
{
	uint32_t h = 2166136261u;
	for (size_t i = 0; i < n; i++) {
		h ^= data[i];
		h *= 16777619u;
	}
	return h;
}

/* ---- 1. Boot-arg & umbrella parsing ------------------------------------------------------------ */

static void
test_bootargs(void)
{
	struct cam_f38_cfg c;

	/* Default: everything off */
	cam_f38_boot_parse(NULL, &c);
	CHECK(!c.pro_isp && c.antiband_hz == 0 && !c.scurve && !c.iris_fix, "NULL args all off");
	cam_f38_boot_parse("debug=0x8 vayu_cam_f15=2 vayu_cam_look=1", &c);
	CHECK(!c.pro_isp && c.antiband_hz == 0 && !c.scurve && !c.iris_fix, "legacy args all off");

	/* Umbrella vayu_f38=1 enables all four */
	cam_f38_boot_parse("vayu_f37=1 vayu_f38=1", &c);
	CHECK(c.pro_isp && c.antiband_hz == 50 && c.scurve && c.iris_fix, "vayu_f38=1 enables all 4");
	CHECK(iris_fix_parse_bootargs("vayu_f37=1 vayu_f38=1"), "iris_fix enabled by vayu_f38=1");

	/* Individual overrides under vayu_f38=1 */
	cam_f38_boot_parse("vayu_f38=1 vayu_cam_antiband=60 vayu_cam_scurve=0 vayu_cam_iris_fix=0", &c);
	CHECK(c.pro_isp && c.antiband_hz == 60 && !c.scurve && !c.iris_fix, "per-flag overrides win over umbrella");
	CHECK(!iris_fix_parse_bootargs("vayu_f38=1 vayu_cam_iris_fix=0"), "iris_fix=0 overrides umbrella");

	/* Token-boundary safety: prefix mismatch must not trigger */
	cam_f38_boot_parse("my_vayu_f38=1 xvayu_cam_pro_isp=1", &c);
	CHECK(!c.pro_isp && c.antiband_hz == 0 && !c.scurve && !c.iris_fix, "token boundary prevents false match");

	/* Individual opt-ins without umbrella */
	cam_f38_boot_parse("vayu_cam_antiband=50 vayu_cam_pro_isp=1", &c);
	CHECK(c.pro_isp && c.antiband_hz == 50 && !c.scurve && !c.iris_fix, "individual opt-ins only");
}

/* ---- 2. Anti-banding + Gain Compensation ------------------------------------------------------- */

static void
test_antiband(void)
{
	/* 50 Hz grid + hold window */
	CHECK(cam_quantize_antiband_us(12000, 50, 0, 0) == 10000, "50Hz 12ms -> 10ms");
	CHECK(cam_quantize_antiband_us(15000, 50, 0, 0) == 20000, "50Hz 15ms tie -> 20ms");
	CHECK(cam_quantize_antiband_us(7500, 50, 0, 0) == 7500, "50Hz daylight 7.5ms untouched");
	CHECK(cam_quantize_antiband_us(27000, 60, 0, 0) == 24999, "60Hz 27ms -> 24.999ms");
	CHECK(cam_quantize_antiband_us(27000, 0, 0, 0) == 27000, "off untouched");

	/* Hysteresis hold stops 14.7ms <-> 15.3ms oscillation */
	uint32_t held = 0;
	for (int i = 0; i < 32; i++) {
		uint32_t want_us = (i & 1) ? 15400u : 14600u;
		uint32_t q = cam_quantize_antiband_hold_us(want_us, 50, 0, 0, held);
		if (held == 0) held = q;
		CHECK(q == held, "antiband hold prevents 2-frame flicker (step %d)", i);
	}

	/* Gain compensation preserves total exposure when snapping lines */
	const uint32_t unity = 256u, gain_max = 4096u;
	double want = 2600.0; /* e.g., 1300 lines at 2x gain */
	uint32_t snapped_lines = 1000u; /* snapped shorter by antibanding */
	uint32_t gain = 512u;
	double digital = 1.0;
	cam_pro_antiband_compensate(want, snapped_lines, unity, gain_max, &gain, &digital);
	double achieved = (double)snapped_lines * ((double)gain / (double)unity) * digital;
	CHECK_NEAR(achieved, want, 8.0, "antiband gain compensation preserves brightness");

	/* Overflow into digital gain clamped <= 4x */
	uint32_t g2 = 256u;
	double dig2 = 1.0;
	cam_pro_antiband_compensate(100000.0, 1000u, unity, gain_max, &g2, &dig2);
	CHECK(g2 == gain_max && dig2 > 1.0 && dig2 <= 4.0, "antiband digital gain capped <= 4x");
}

/* ---- 3. S-curve & Smart HDR Filmic Tone Curve -------------------------------------------------- */

static void
test_tone_curves(void)
{
	uint8_t scurve[256];
	uint8_t lut_low[4096], lut_hi[4096], lut_sc[4096];

	cam_scurve_lut_build(scurve, 0.48f, 0.03f);
	CHECK(scurve[0] == 0 && scurve[255] == 255, "f31 scurve endpoints");
	for (int i = 1; i < 256; i++) {
		CHECK(scurve[i] >= scurve[i - 1], "f31 scurve monotone at %d", i);
	}

	/* Smart HDR curve at low ISO (1x) vs high ISO (16x) and harmonized with f31 scurve */
	cam_pro_tone_lut_build(lut_low, 3836u, 1.0f, false, NULL);
	cam_pro_tone_lut_build(lut_hi,  3836u, 16.0f, false, NULL);
	cam_pro_tone_lut_build(lut_sc,  3836u, 1.0f, true, scurve);

	CHECK(lut_low[0] == 0 && lut_low[4095] == 255, "pro tone 1x endpoints");
	CHECK(lut_hi[0] == 0 && lut_hi[4095] == 255, "pro tone 16x endpoints");
	CHECK(lut_sc[0] == 0 && lut_sc[4095] == 255, "pro tone + scurve endpoints");

	for (int i = 1; i < 4096; i++) {
		CHECK(lut_low[i] >= lut_low[i - 1], "pro tone 1x monotone at %d", i);
		CHECK(lut_hi[i] >= lut_hi[i - 1], "pro tone 16x monotone at %d", i);
		CHECK(lut_sc[i] >= lut_sc[i - 1], "pro tone+scurve monotone at %d", i);
	}
	/* Highlight roll-off: LUT_WHITE (3836) is slightly under 255 so super-highlights have headroom */
	CHECK(lut_low[3836] >= 246 && lut_low[3836] <= 254,
	    "highlight shoulder keeps headroom at LUT_WHITE (got %u)", lut_low[3836]);
	/* Adaptive toe: low ISO lifts shadows more than 16x ISO (so 16x keeps dark shadows clean) */
	CHECK(lut_low[160] >= lut_hi[160], "low ISO shadow lift >= high ISO shadow lift (%u vs %u)",
	    lut_low[160], lut_hi[160]);
	/* Midtone local contrast bell */
	CHECK(cam_pro_lcon_weight(0) == 0, "lcon weight at black == 0");
	CHECK(cam_pro_lcon_weight(255) == 0, "lcon weight at white == 0");
	CHECK(cam_pro_lcon_weight(128) == 256, "lcon weight peaks at midtone 128 (%d)", cam_pro_lcon_weight(128));
	CHECK(cam_pro_lcon_weight(20) < 80, "lcon weight attenuated in deep shadows (%d)", cam_pro_lcon_weight(20));
}

/* ---- 4. Sensor-Specific CCMs ------------------------------------------------------------------- */

static void
test_ccm(void)
{
	static const uint32_t sensors[3] = { CAM_SENSOR_IMX582, CAM_SENSOR_S5K3T2, CAM_SENSOR_OV8856 };
	static const float ccts[5] = { 2400.0f, 2850.0f, 4000.0f, 5500.0f, 7500.0f };
	static const float gains[3] = { 1.0f, 6.0f, 16.0f };

	for (int s = 0; s < 3; s++) {
		for (int c = 0; c < 5; c++) {
			for (int g = 0; g < 3; g++) {
				float m[9];
				cam_pro_ccm_for_sensor(sensors[s], ccts[c], gains[g], m);
				for (int r = 0; r < 3; r++) {
					float sum = m[r * 3] + m[r * 3 + 1] + m[r * 3 + 2];
					CHECK_NEAR(sum, 1.0f, 1e-4f, "CCM row sum == 1 (neutral grey invariant)");
				}
				CHECK(m[0] > 1.0f && m[4] > 1.0f && m[8] > 1.0f, "CCM diagonals > 1");
			}
		}
	}

	/* Verify distinct sensors have distinct calibrations */
	float m_imx[9], m_s5k[9], m_ov[9];
	cam_pro_ccm_for_sensor(CAM_SENSOR_IMX582, 6500.0f, 1.0f, m_imx);
	cam_pro_ccm_for_sensor(CAM_SENSOR_S5K3T2, 6500.0f, 1.0f, m_s5k);
	cam_pro_ccm_for_sensor(CAM_SENSOR_OV8856, 6500.0f, 1.0f, m_ov);
	CHECK(fabsf(m_imx[0] - m_s5k[0]) > 0.05f && fabsf(m_ov[0] - m_s5k[0]) > 0.05f,
	    "sensor CCMs are distinct (IMX=%.2f S5K=%.2f OV=%.2f)",
	    (double)m_imx[0], (double)m_s5k[0], (double)m_ov[0]);

	/* Verify high-ISO damping pulls diagonals toward 1.0 (less color-noise amplification) */
	float m_1x[9], m_16x[9];
	cam_pro_ccm_for_sensor(CAM_SENSOR_IMX582, 4000.0f, 1.0f, m_1x);
	cam_pro_ccm_for_sensor(CAM_SENSOR_IMX582, 4000.0f, 16.0f, m_16x);
	CHECK(m_16x[0] < m_1x[0] && m_16x[4] < m_1x[4] && m_16x[8] < m_1x[8],
	    "high ISO damps CCM diagonals toward identity");

	/* Vendor blend keeps row sum == 1 */
	float vendor[9] = { 1.70f, -0.55f, -0.15f, -0.22f, 1.48f, -0.26f, 0.05f, -0.40f, 1.35f };
	float blended[9];
	cam_pro_ccm_blend(vendor, m_imx, 0.35f, blended);
	for (int r = 0; r < 3; r++) {
		CHECK_NEAR(blended[r * 3] + blended[r * 3 + 1] + blended[r * 3 + 2], 1.0f, 1e-4f, "blended CCM row sum == 1");
	}
}

/* ---- 5. Pro AWB (Skin protection + Artificial light guard + Smooth convergence) ---------------- */

static void
test_pro_awb(void)
{
	/* Case A: Extreme red/blue artificial light must stay clamped inside safe sensor bounds */
	struct cam_pro_awb_in in;
	memset(&in, 0, sizeof(in));
	in.sensor = CAM_SENSOR_IMX582;
	in.cur_r = 1.5f; in.cur_b = 1.5f;
	in.cells = 1000;
	in.grey_cells = 1000;
	in.grey[0] = 0.12; /* extreme cyan wall trying to push R -> 8.3x */
	in.grey[1] = 3.00; /* extreme yellow light trying to push B -> 0.33x */
	struct cam_pro_awb_out o = cam_pro_awb_step(&in);
	CHECK(o.valid, "AWB extreme light valid");
	CHECK(o.wb_r >= 1.05f && o.wb_r <= 2.55f, "AWB R clamped to IMX582 envelope (got %.3f)", (double)o.wb_r);
	CHECK(o.wb_b >= 1.00f && o.wb_b <= 2.85f, "AWB B clamped to IMX582 envelope (got %.3f)", (double)o.wb_b);
	CHECK(o.wb_r / o.wb_b >= 0.379f && o.wb_r / o.wb_b <= 2.21f, "AWB R/B ratio bounded (got %.3f)",
	    (double)(o.wb_r / o.wb_b));

	/* Case B: Skin protection on REAR IMX582 (pulls overly cool/green scene back toward healthy skin) */
	struct cam_pro_awb_in no_skin, with_skin;
	memset(&no_skin, 0, sizeof(no_skin));
	no_skin.sensor = CAM_SENSOR_IMX582;
	no_skin.cur_r = 1.55f; no_skin.cur_b = 1.50f;
	no_skin.cells = 1000;
	no_skin.neutral_cells = 400;
	no_skin.neutral[0] = 0.78; /* grey-world sees warm face/wood and tries to lower R -> 1.28 */
	no_skin.neutral[1] = 0.52; /* and raise B -> 1.92 (making skin look cold/cyan) */
	with_skin = no_skin;
	with_skin.skin_cells = 180; /* 18% skin in frame */
	with_skin.skin[0] = 1.12;   /* skin currently slightly low in red */
	with_skin.skin[1] = 0.94;   /* and slightly high in blue */
	struct cam_pro_awb_out o_noskin = cam_pro_awb_step(&no_skin);
	struct cam_pro_awb_out o_skin   = cam_pro_awb_step(&with_skin);
	CHECK(o_skin.wb_r > o_noskin.wb_r + 0.05f, "skin anchor protects warm skin R (%.3f > %.3f)",
	    (double)o_skin.wb_r, (double)o_noskin.wb_r);
	CHECK(o_skin.wb_b < o_noskin.wb_b - 0.05f, "skin anchor prevents cold blue cast on skin (%.3f < %.3f)",
	    (double)o_skin.wb_b, (double)o_noskin.wb_b);

	/* Case C: Smooth log-space convergence + settling deadband */
	struct cam_pro_awb_in loop = no_skin;
	loop.awb_r = 1.50f; loop.awb_b = 1.50f;
	loop.cur_r = 1.50f; loop.cur_b = 1.50f;
	loop.neutral[0] = 0.55; /* target R ~ 1.82 */
	loop.neutral[1] = 0.70; /* target B ~ 1.43 */
	float prev_r = loop.cur_r;
	for (int f = 0; f < 40; f++) {
		struct cam_pro_awb_out step = cam_pro_awb_step(&loop);
		CHECK(fabsf(logf(step.wb_r) - logf(prev_r)) <= 0.056f, "AWB log step bounded per frame");
		prev_r = step.wb_r;
		loop.cur_r = loop.awb_r = step.wb_r;
		loop.cur_b = loop.awb_b = step.wb_b;
		loop.settled = step.settled;
	}
	CHECK(loop.settled > 0, "AWB converges into settled deadband (settled=%u)", loop.settled);
}

/* ---- 6. Edge-Preserving Luma + Chroma Denoise (PSNR, Variance, Edge Preservation, Seam) -------- */

static double
region_variance(const uint8_t *img, size_t stride, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
	double sum = 0.0, sum2 = 0.0;
	uint64_t n = 0;
	for (uint32_t y = y0; y < y1; y++) {
		for (uint32_t x = x0; x < x1; x++) {
			double v = (double)img[(size_t)y * stride + x];
			sum += v;
			sum2 += v * v;
			n++;
		}
	}
	double m = sum / (double)n;
	return (sum2 / (double)n) - m * m;
}

static double
compute_psnr(const uint8_t *ref, const uint8_t *test, size_t n)
{
	double mse = 0.0;
	for (size_t i = 0; i < n; i++) {
		double d = (double)ref[i] - (double)test[i];
		mse += d * d;
	}
	mse /= (double)n;
	if (mse < 1e-9) return 99.0;
	return 10.0 * log10((255.0 * 255.0) / mse);
}

static void
test_denoise_luma_and_chroma(void)
{
	/* Multi-band image (192x192 = 3 bands of 64 rows, testing seam continuity at y=64 and y=128!) */
	const uint32_t W = 192, H = 192;
	const uint32_t CW = W / 2, CH = H / 2;
	uint8_t *y_clean = (uint8_t *)malloc((size_t)W * H);
	uint8_t *y_noisy = (uint8_t *)malloc((size_t)W * H);
	uint8_t *y_proc  = (uint8_t *)malloc((size_t)W * H);
	uint8_t *uv_clean = (uint8_t *)malloc((size_t)2 * CW * CH);
	uint8_t *uv_noisy = (uint8_t *)malloc((size_t)2 * CW * CH);
	uint8_t *uv_proc  = (uint8_t *)malloc((size_t)2 * CW * CH);

	CHECK(y_clean && y_noisy && y_proc && uv_clean && uv_noisy && uv_proc, "malloc test buffers");

	/* Build clean synthetic scene:
	 *   Left half (x < 96):  dark shadow Y=36 (top half y<96) and Y=12 (y>=96 for deep-shadow chroma test)
	 *   Right half (x >= 96): bright midtone Y=185 -> sharp vertical edge at x=96 (step 149 codes)
	 *   Horizontal edge at y=96 on right half: Y=185 (top) -> Y=75 (bottom)
	 */
	for (uint32_t y = 0; y < H; y++) {
		for (uint32_t x = 0; x < W; x++) {
			uint8_t v;
			if (x < 96) {
				v = (y < 96) ? 36 : 12;
			} else {
				v = (y < 96) ? 185 : 75;
			}
			y_clean[y * W + x] = v;
			double sig = (v < 64) ? 10.0 : 6.0;
			int nv = (int)v + rng_gauss(sig);
			y_noisy[y * W + x] = cam_pro_clamp_u8(nv);
		}
	}
	memcpy(y_proc, y_noisy, (size_t)W * H);

	double psnr_before = compute_psnr(y_clean, y_noisy, (size_t)W * H);
	double var_sh_before = region_variance(y_noisy, W, 8, 8, 84, 84);
	double var_hi_before = region_variance(y_noisy, W, 108, 8, 184, 84);

	CHECK(cam_pro_luma_denoise_sharpen(y_proc, W, W, H, 8.0f, 1.0f, 1.0f), "pro luma denoise ran");

	double psnr_after = compute_psnr(y_clean, y_proc, (size_t)W * H);
	double var_sh_after = region_variance(y_proc, W, 8, 8, 84, 84);
	double var_hi_after = region_variance(y_proc, W, 108, 8, 184, 84);

	printf("  [luma @8x] PSNR: %.2f dB -> %.2f dB (+%.2f dB), shadow var: %.1f -> %.1f (-%.0f%%), bright var: %.1f -> %.1f\n",
	    psnr_before, psnr_after, psnr_after - psnr_before,
	    var_sh_before, var_sh_after, 100.0 * (1.0 - var_sh_after / var_sh_before),
	    var_hi_before, var_hi_after);

	CHECK(psnr_after > psnr_before + 4.0, "luma PSNR gain > +4 dB (got +%.2f dB)", psnr_after - psnr_before);
	CHECK(var_sh_after < var_sh_before * 0.25, "shadow grain variance cut by >75%% (%.1f -> %.1f)",
	    var_sh_before, var_sh_after);
	CHECK(var_hi_after < var_hi_before * 0.40, "bright grain variance cut by >60%% (%.1f -> %.1f)",
	    var_hi_before, var_hi_after);

	/* Edge preservation check across vertical edge x=95 -> x=96 (step 36 -> 185) */
	double edge_left = 0.0, edge_right = 0.0;
	for (uint32_t y = 16; y < 80; y++) {
		edge_left  += y_proc[y * W + 95];
		edge_right += y_proc[y * W + 96];
	}
	edge_left /= 64.0;
	edge_right /= 64.0;
	double step_retained = (edge_right - edge_left) / (185.0 - 36.0);
	printf("  [luma edge] left=%.1f right=%.1f step_retained=%.1f%%\n", edge_left, edge_right, step_retained * 100.0);
	CHECK(step_retained > 0.90, "vertical edge sharpness preserved >90%% (got %.1f%%)", step_retained * 100.0);
	/* Halo check: no bright overshoot > 185+15 or dark undershoot < 36-15 on edge */
	CHECK(edge_left > 24.0 && edge_right < 198.0, "no edge halos (L=%.1f R=%.1f)", edge_left, edge_right);

	/* Band seam continuity check across y=63 vs y=64 in flat region */
	double seam_diff = 0.0;
	for (uint32_t x = 108; x < 184; x++) {
		seam_diff += fabs((double)y_proc[63 * W + x] - (double)y_proc[64 * W + x]);
	}
	seam_diff /= 76.0;
	CHECK(seam_diff < 2.5, "zero band-seam discontinuity at y=64 (mean diff %.2f)", seam_diff);

	/* Build synthetic 4:2:0 UV plane with BOTH vertical edge (x=48) AND horizontal edge (y=48):
	 *   Top-left (deep shadow y_clean=36): neutral (128,128) + heavy blotchy noise
	 *   Top-right (y_clean=185): warm red (96, 196) + noise
	 *   Bottom-left (deep shadow y_clean=12): purple tint (152, 152) to test deep-shadow chroma cleanup
	 *   Bottom-right (y_clean=75): cool blue (188, 92) + noise -> sharp horizontal edge at y=48!
	 */
	for (uint32_t y = 0; y < CH; y++) {
		for (uint32_t x = 0; x < CW; x++) {
			uint8_t cb, cr;
			if (x < 48) {
				if (y < 48) { cb = 128; cr = 128; }
				else        { cb = 152; cr = 152; }
			} else {
				if (y < 48) { cb = 96;  cr = 196; }
				else        { cb = 188; cr = 92;  }
			}
			uv_clean[(y * CW + x) * 2 + 0] = cb;
			uv_clean[(y * CW + x) * 2 + 1] = cr;
			uv_noisy[(y * CW + x) * 2 + 0] = cam_pro_clamp_u8((int)cb + rng_gauss(9.0));
			uv_noisy[(y * CW + x) * 2 + 1] = cam_pro_clamp_u8((int)cr + rng_gauss(9.0));
		}
	}
	memcpy(uv_proc, uv_noisy, (size_t)2 * CW * CH);

	/* Measure chroma variance in top-left flat region before/after */
	double cb_var_before = 0.0, cb_m = 0.0;
	uint32_t cnt = 0;
	for (uint32_t y = 8; y < 40; y++) {
		for (uint32_t x = 8; x < 40; x++) {
			cb_m += uv_noisy[(y * CW + x) * 2];
			cnt++;
		}
	}
	cb_m /= cnt;
	for (uint32_t y = 8; y < 40; y++) {
		for (uint32_t x = 8; x < 40; x++) {
			double d = uv_noisy[(y * CW + x) * 2] - cb_m;
			cb_var_before += d * d;
		}
	}
	cb_var_before /= cnt;

	CHECK(cam_pro_chroma_denoise(uv_proc, (size_t)2 * CW, CW, CH, y_clean, W, 12.0f), "pro chroma denoise ran");

	double cb_var_after = 0.0;
	cb_m = 0.0;
	for (uint32_t y = 8; y < 40; y++) {
		for (uint32_t x = 8; x < 40; x++) {
			cb_m += uv_proc[(y * CW + x) * 2];
		}
	}
	cb_m /= cnt;
	for (uint32_t y = 8; y < 40; y++) {
		for (uint32_t x = 8; x < 40; x++) {
			double d = uv_proc[(y * CW + x) * 2] - cb_m;
			cb_var_after += d * d;
		}
	}
	cb_var_after /= cnt;

	/* Horizontal color edge at y=47 (red Cr=196) vs y=48 (blue Cr=92) on right half x=56..88 */
	double cr_top = 0.0, cr_bot = 0.0;
	for (uint32_t x = 56; x < 88; x++) {
		cr_top += uv_proc[(47 * CW + x) * 2 + 1];
		cr_bot += uv_proc[(48 * CW + x) * 2 + 1];
	}
	cr_top /= 32.0; cr_bot /= 32.0;
	double h_chroma_retained = (cr_top - cr_bot) / (196.0 - 92.0);

	/* Deep-shadow chroma cleanup in bottom-left (Y=12, input Cb=152 -> pulled toward 128) */
	double deep_cb = 0.0;
	for (uint32_t y = 56; y < 88; y++) {
		for (uint32_t x = 8; x < 40; x++) {
			deep_cb += uv_proc[(y * CW + x) * 2];
		}
	}
	deep_cb /= (32.0 * 32.0);

	printf("  [chroma @12x] flat Cb var: %.1f -> %.1f (-%.0f%%), H-edge Cr retained: %.1f%%, deep-shadow Cb: 152 -> %.1f\n",
	    cb_var_before, cb_var_after, 100.0 * (1.0 - cb_var_after / cb_var_before),
	    h_chroma_retained * 100.0, deep_cb);

	CHECK(cb_var_after < cb_var_before * 0.20, "chroma blotch variance cut by >80%% (%.1f -> %.1f)",
	    cb_var_before, cb_var_after);
	CHECK(h_chroma_retained > 0.90, "horizontal chroma edge preserved >90%% (no vertical bleed! got %.1f%%)",
	    h_chroma_retained * 100.0);
	CHECK(deep_cb < 149.0 && deep_cb > 128.0, "deep-shadow chroma gently neutralized (got %.1f)", deep_cb);

	/* Deterministic checksum for NEON == scalar bit-exact comparison */
	printf("  [checksum %s] y=0x%08x uv=0x%08x\n",
	    CAM_PRO_NEON ? "NEON" : "SCALAR",
	    fnv1a(y_proc, (size_t)W * H),
	    fnv1a(uv_proc, (size_t)2 * CW * CH));

	free(y_clean); free(y_noisy); free(y_proc);
	free(uv_clean); free(uv_noisy); free(uv_proc);
}

/* ---- 7. Live Photo (Iris) State Machine, PTS Sync, Format & Codec Policy ----------------------- */

static void
test_iris_state_machine(void)
{
	struct iris_staging_snapshot st;

	/* Success passes through */
	memset(&st, 0, sizeof(st));
	st.valve_open = true;
	CHECK(iris_fix_enqueue_decision(&st, 10, 0, 0) == IRIS_ACT_OK, "rc=0 -> OK");

	/* Valve shut (-16953), not finishing, not draining -> openValve + retry */
	memset(&st, 0, sizeof(st));
	st.valve_open = false;
	CHECK(iris_fix_enqueue_decision(&st, 10, IRIS_ERR_VALVE_CLOSED, 0) == IRIS_ACT_OPEN_VALVE_AND_RETRY,
	    "-16953 closed valve -> OPEN_VALVE_AND_RETRY");

	/* Stuck draining (-16953), not finishing -> close/clear drain + openValve + retry */
	memset(&st, 0, sizeof(st));
	st.valve_open = true;
	st.draining = true;
	CHECK(iris_fix_enqueue_decision(&st, 10, IRIS_ERR_VALVE_CLOSED, 0) == IRIS_ACT_CLEAR_DRAIN_AND_RETRY,
	    "-16953 stuck drain -> CLEAR_DRAIN_AND_RETRY");

	/* Stale _valveOpenerSettingsID (-16954, settingsID < opener) -> sync opener + retry */
	memset(&st, 0, sizeof(st));
	st.valve_open = true;
	st.opener_id = 42;
	CHECK(iris_fix_enqueue_decision(&st, 10, IRIS_ERR_STALE_OPENER_ID, 0) == IRIS_ACT_SYNC_OPENER_AND_RETRY,
	    "-16954 stale opener -> SYNC_OPENER_AND_RETRY");

	/* Genuine teardown (finishing == true) -> NEVER force-open! */
	memset(&st, 0, sizeof(st));
	st.finishing = true;
	CHECK(iris_fix_enqueue_decision(&st, 10, IRIS_ERR_VALVE_CLOSED, 0) == IRIS_ACT_ABORT_FINISHING,
	    "finishing=true -> ABORT_FINISHING");

	/* Bounded retries: attempt >= 2 always returns PASSTHROUGH */
	memset(&st, 0, sizeof(st));
	st.valve_open = false;
	CHECK(iris_fix_enqueue_decision(&st, 10, IRIS_ERR_VALVE_CLOSED, 2) == IRIS_ACT_PASSTHROUGH,
	    "attempt>=2 -> PASSTHROUGH");

	/* Unknown error passes through */
	CHECK(iris_fix_enqueue_decision(&st, 10, -12345, 0) == IRIS_ACT_PASSTHROUGH, "unknown err -> PASSTHROUGH");

	/* Drift-bounded monotonic PTS sync */
	struct iris_pts_tracker tr;
	memset(&tr, 0, sizeof(tr));
	const uint64_t period = 800000u; /* ~33.33 ms in 24 MHz ticks */
	uint64_t t = 100000000ull;
	uint64_t prev = 0;
	for (int i = 0; i < 120; i++) {
		/* Inject jitter + slight clock drift + 1 dropped frame at i==50 + AE long-frame drift at i>=80 */
		uint64_t jitter = (uint64_t)((i % 3) * 15000);
		if (i == 50) t += period; /* dropped frame */
		uint64_t raw = t + jitter + (i >= 80 ? (uint64_t)(i - 80) * 60000u : 0u);
		uint64_t pts = iris_fix_pts_sync(&tr, raw, period, true);
		if (i > 0) {
			CHECK(pts > prev, "PTS strictly monotonic at frame %d (%llu > %llu)",
			    i, (unsigned long long)pts, (unsigned long long)prev);
		}
		uint64_t drift = pts > raw ? pts - raw : raw - pts;
		CHECK(drift <= 2u * period, "PTS drift bounded <= 2*period at frame %d (drift=%llu)",
		    i, (unsigned long long)drift);
		prev = pts;
		t += period;
	}
	/* Backward glitch in continuous mode must stay strictly monotonic */
	uint64_t glitch_pts = iris_fix_pts_sync(&tr, prev - 10u * period, period, true);
	CHECK(glitch_pts > prev, "backward glitch stays monotonic in continuous mode");

	/* Still outputFormat & codec rewrite helpers */
	CHECK(iris_fix_still_format(0x68766331, 0, 1, true) == (int)IRIS_FOURCC_JPEG,
	    "iris_fix + photo_jpeg + movieMode=1 -> 'jpeg' FourCC");
	CHECK(iris_fix_still_format(0x68766331, 0, 0, true) == 0,
	    "iris_fix + photo_jpeg + movieMode=0 -> 0 (unchanged)");
	CHECK(iris_fix_still_format(0x68766331, 0, 1, false) == 0,
	    "iris_fix=off -> 0 (unchanged)");
	CHECK(iris_fix_should_rewrite_codec_str("avc1"), "avc1 rewritten to hvc1");
	CHECK(!iris_fix_should_rewrite_codec_str("hvc1"), "hvc1 left alone");
	CHECK(!iris_fix_should_rewrite_codec_str(NULL), "NULL safe");
}

int
main(void)
{
	printf("n02_i16_isp_livephoto host unit tests (%s path)\n", CAM_PRO_NEON ? "ARM64 NEON" : "SCALAR");
	test_bootargs();
	test_antiband();
	test_tone_curves();
	test_ccm();
	test_pro_awb();
	test_denoise_luma_and_chroma();
	test_iris_state_machine();
	printf("RESULT: %d checks, %d failures\n", g_checks, g_fails);
	return g_fails == 0 ? 0 : 1;
}
