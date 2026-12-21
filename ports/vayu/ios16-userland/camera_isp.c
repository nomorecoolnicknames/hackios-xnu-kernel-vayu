/*
 * The cameras' frames made into pictures by the processor (see camera_isp.h): one pixel per 2x2
 * cell, the nearest cell for each pixel of the picture (previews), or every pixel by bilinear
 * demosaic (stills); per pixel, in this order: the black level off, lens shading (a grid of gains per
 * colour, when there is one), the white balance's and AE's gains, the colour matrix (identity until
 * one is set), sRGB's curve. Grey-world white balance. The colour matrix and the lens shading can
 * come from the camera's own tuning (isp_load_tuning(), isp_tune()). The photographs then get the
 * "iPhone look" (spec L): noise reduction, sharpening, local contrast and vibrance on Y and the
 * chroma, and the highlight roll-off in their own gamma table (the look_pipe below).
 *
 * The preview, which the sensor's whole frame is too much for (6-11 of 15-30 a second), is demosaiced
 * at half resolution instead -- one pixel per cell, then scaled up (isp_render_nv12_half()) -- and its
 * Y and chroma conversions and its line-wide unsharp mask run in NEON: the cost of a frame of
 * 1920x1080 falls to about a fifth of what it was (see the numbers in the report). Both paths are
 * behind isp_fast (cam_preview_half=0, cam_neon=0: the old ones).
 * cam_beauty=1 (default 0) is the beauty pipeline, the preview's fast paths as they were: AE's steps
 * smoothed and kept inside a dead band, the cells near white watched before they clip, the white
 * balance anchored to skin and kept from swinging from frame to frame, the stills' film shoulder from
 * 0.85, and -- on the photograph, before the sharpening -- skin smoothed with a bilateral filter and
 * the chroma denoised 5x5 with the same edge-preserving weights, the sharpening limited to the range
 * of its neighbourhood, and the vibrance leaving skin hues alone.
 * cam_hdr=1 (default 0) is the photographs' multi-frame merge (isp_set_hdr(), the hdr_* below): the
 * bracket's frames aligned on the green of their cells, brought to one exposure's light, merged by how
 * well each holds each pixel, and tone-mapped in linear light; the Exif the picture is written with
 * (isp_exif_app1()) is filled from the same state.
 */
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include "camera_isp.h"
#include "camera_isp_f31.h"
#include "camera_isp_pro.h" /* f38_n02_isp_livephoto */
#include "camera_style.h"
#include <sys/sysctl.h>
#include "cam_05x_ui_logic.h" /* f41_02_camisp_hdr */

static bool
vayu_f41_fast_preview_enabled(void)
{
	static int cached = -1;
	if (cached < 0) {
		char ba[4096];
		size_t bsz = sizeof(ba) - 1;
		struct vayu_cam_05x_f41_cfg cfg;
		memset(ba, 0, sizeof(ba));
		memset(&cfg, 0, sizeof(cfg));
		if (sysctlbyname("kern.bootargs", ba, &bsz, NULL, 0) == 0) {
			vayu_cam_05x_f41_cfg_parse(ba, &cfg);
		}
		cached = cfg.fast_preview ? 1 : 0;
	}
	return cached != 0;
}

static unsigned long long now_ns(void);

#if defined(__ARM_NEON) && !defined(CAMERA_ISP_NO_NEON)
#include <arm_neon.h>
#define ISP_HAVE_NEON   1
#else
#define ISP_HAVE_NEON   0
#endif

#define WHITE           959             /* 1023 less the black level of 64 */
#define LUT_WHITE       3836            /* WHITE in the gamma table's steps */
/*
 * f31 (camera_isp_f31.h): the tone's S-curve as vayu's stills want it (vayu_cam_scurve=1): 0.48 of
 * contrast, a middle slope of 1.17 and ends of 0.5, with a soft toe (0.03) that keeps the deepest
 * shadows out of a hole. The ant-banding (vayu_cam_antiband=50|60) has no number of its own: the
 * light's half period is the whole of it.
 */
#define ISP_SCURVE_CONTRAST     0.48f
#define ISP_SCURVE_TOE          0.03f
/*
 * The HDR merge's tone curve (cam_hdr=1): HDR_TONE_N entries from no light to HDR_TONE_TOP times the
 * reference frame's white, so that what the shortest exposure holds of a lamp has somewhere to be.
 */
#define HDR_TONE_N      4096
#define HDR_TONE_TOP    8.0
#define HDR_TONE_STEP   (HDR_TONE_N / (HDR_TONE_TOP * LUT_WHITE))

/*
 * The gamma table: sRGB's curve, the tone's S-curve on it, and -- the stills' -- the look's highlight
 * roll-off in its last tenth (v > 0.9, or 0.85 with cam_beauty=1: a film shoulder that starts earlier,
 * so that the sky and a lamp keep their shape): a shoulder that leaves the knee where it is, is a
 * parabola up to where white lands (0.975 at rolloff 1), and has half the slope there, so a lamp goes
 * on getting a little brighter instead of a hard 255.
 */
static void
build_gamma(const struct isp *isp, uint8_t *table, bool still)
{
	if (isp->pro_isp) {
		float g = still ? (isp->pro_gain > 1.0f ? isp->pro_gain : 1.0f) : 1.0f;
		cam_pro_tone_lut_build(table, LUT_WHITE, g, isp->scurve, isp->scurve ? isp->scurve_lut : NULL);
		return;
	}
	double rolloff = still ? (double)isp->look.rolloff : 0;
	double knee = still && isp->beauty ? 0.85 : 0.9;

	for (int i = 0; i < 4096; i++) {
		double v;
		uint8_t code;

		if (still && isp->knee) {
			/*
			 * f15x: C1-continuous highlight rolloff (knee at 0.85 linear = ~238 sRGB) that maps
			 * LUT_WHITE -> ~251/255 and smoothly reaches exact 255/255 at i=4095 (instead of the
			 * old unnormalized exp knee that capped white at 248/255 and made highlights grey).
			 */
			const double lin_knee = 0.85;
			const double top = 4095.0 / (double)LUT_WHITE;
			const double L = top - lin_knee;
			const double R = 1.0 - lin_knee;
			const double s0 = L / R;
			v = (double)i / (double)LUT_WHITE;
			if (v > lin_knee) {
				double x = (v - lin_knee) / L;
				if (x > 1.0) x = 1.0;
				v = lin_knee + R * (s0 * x + (1.0 - s0) * x * x);
			}
		} else {
			v = i >= LUT_WHITE ? 1 : (double)i / LUT_WHITE;
		}
		v = v <= 0.0031308 ? 12.92 * v : 1.055 * pow(v, 1 / 2.4) - 0.055;
		v += isp->contrast * (v * v * (3 - 2 * v) - v);
		if (!isp->knee && rolloff > 0 && v > knee) {
			double t = (v - knee) / (1 - knee);
			v = knee + (1 - knee) * (t - 0.25 * rolloff * t * t);
		}
		v = v < 0 ? 0 : v > 1 ? 1 : v;
		code = (uint8_t)(v * 255 + 0.5);
		/* (f31: vayu_cam_scurve=1 puts the film's S over the code sRGB made; off, the code itself) */
		table[i] = isp->scurve ? isp->scurve_lut[code] : code;
	}
}

void
isp_set_gcam(struct isp *isp, bool mhc, bool knee, bool signed_black, bool cnr, bool warm_awb)
{
	isp->mhc = mhc;
	isp->knee = knee;
	isp->signed_black = signed_black;
	isp->cnr = cnr;
	isp->warm_awb = warm_awb;
	build_gamma(isp, isp->gamma_still, true);
}

void
isp_init(struct isp *isp)
{
	memset(isp, 0, sizeof(*isp));
	isp->wb[0] = isp->wb[1] = isp->wb[2] = 1;
	isp->digital = 1;
	isp->zoom = 1;
	isp->saturation = 1;
	for (int i = 0; i < 3; i++) {
		isp->ccm[i][i] = 1;
		isp->ccm_plain[i][i] = 1;
	}
	isp->fast.preview_half = true;
	isp->fast.neon = true;
	isp->beauty_knobs.skin = 0.6f;
	isp->beauty_knobs.range = 14;
	isp->beauty_knobs.chroma_range = 12;
	isp->hdr.tone = 0.8f;
	isp->hdr.shadows = 0.35f;
	isp->hdr.highlights = 0.7f;
	build_gamma(isp, isp->gamma, false);
	build_gamma(isp, isp->gamma_still, true);
}

/* the fast paths (NULL: both on); off, the pictures are the ones the code made before them, byte for byte */
void
isp_set_fast(struct isp *isp, const struct isp_fast *fast)
{
	isp->fast.preview_half = true;
	isp->fast.neon = true;
	if (fast != NULL) {
		isp->fast = *fast;
	}
}

/*
 * The gamma table again, with an S-curve of contrast c on sRGB's values (v + c * (smoothstep(v) - v): darker darks,
 * brighter lights, the ends and the middle where they were), and the saturation the colour matrix gets from now on.
 * vayu's pictures came out flat (camera work, 2026-10-26): sRGB's curve and a 15 % exposure target alone.
 */
void
isp_set_tone(struct isp *isp, float contrast, float saturation)
{
	isp->contrast = contrast;
	isp->saturation = saturation > 0 ? saturation : 1;
	build_gamma(isp, isp->gamma, false);
	build_gamma(isp, isp->gamma_still, true);
}

/*
 * The photographic style (cam_style=1..9, default 0: none): the preset at the strength given (1 is the
 * preset's own), and which of the two paths the pixels take -- the cube (true: 17 x 17 x 17, tetrahedrally
 * interpolated, the way CoreImage's cubes are) or the tables (false: the same grade per pixel). Off, the
 * pictures are the ones they were, byte for byte.
 */
void
isp_set_style(struct isp *isp, int preset, float strength, bool cube)
{
	if (isp->style == NULL) {
		if (preset < 0 || preset >= STYLE_PRESETS || strength <= 0) {
			return;
		}
		isp->style = isp_style_new();
	}
	if (isp->style == NULL || !isp_style_configure(isp->style, preset, strength)) {
		return;
	}
	isp->style->lut = cube;
}

/* the stills' look and the preview's sharpening; NULL (or a field at 0) is the pictures as they were before */
void
isp_set_look(struct isp *isp, const struct isp_look *look)
{
	memset(&isp->look, 0, sizeof(isp->look));
	if (look != NULL) {
		isp->look = *look;
	}
	isp->look.nr = isp->look.nr > 0 ? isp->look.nr : 0;
	isp->look.sharpen = isp->look.sharpen > 0 ? isp->look.sharpen : 0;
	isp->look.lcon = isp->look.lcon > 0 ? isp->look.lcon : 0;
	isp->look.vibrance = isp->look.vibrance > 0 ? isp->look.vibrance : 0;
	isp->look.rolloff = isp->look.rolloff > 0 ? isp->look.rolloff : 0;
	isp->look.preview_sharp = isp->look.preview_sharp > 0 ? isp->look.preview_sharp : 0;
	/* (the curve already has the tone's contrast in it: the roll-off goes on top) */
	build_gamma(isp, isp->gamma_still, true);
}

/*
 * The beauty pipeline (cam_beauty=1; off, every stage of it is the code it was, byte for byte). The
 * flag the AE, the white balance, the gamma, the skin smoothing, the sharpening's limit and the
 * vibrance read; how much of each the stills get is isp->beauty_knobs, whose defaults isp_init() sets.
 */
void
isp_set_beauty(struct isp *isp, bool on)
{
	isp->beauty = on;
	isp->ae_want_set = false;
	isp->ae_settled = 0;
	isp->awb_r = isp->awb_b = 0;
	isp->awb_settled = 0;
	build_gamma(isp, isp->gamma, false);
	build_gamma(isp, isp->gamma_still, true);
}

/*
 * vayu_cam_look=1 (default 0): natural iPhone/GCam stills tuning.
 * Restrained contrast/saturation/sharpening, softer skin smoothing, gentler highlight AE.
 */
void
isp_set_natural_look(struct isp *isp, bool on)
{
	if (isp == NULL) return;
	isp->natural_look = on;
	if (!on) return;

	isp->beauty_knobs.skin = 0.45f;
	isp->beauty_knobs.range = 12;
	isp->beauty_knobs.chroma_range = 16;

	if (!isp->nr_fast) {
		isp->look.nr = 1.05f;
		isp->look.sharpen = 0.78f;
	}
	isp->look.lcon = 0.08f;
	isp->look.vibrance = 0.15f;
	isp->look.rolloff = 0.85f;
	isp->look.preview_sharp = 0.35f;
	isp_set_tone(isp, 0.24f, 1.09f);
}

/*
 * f31: the ant-banding (50 or 60, anything else off) and the tone's S-curve, from code. Both off,
 * and every picture is byte for byte the one it was -- the quantizer hands an exposure it does not
 * snap straight back, and build_gamma() only looks the curve up when it is on.
 */
void
isp_set_f31(struct isp *isp, int antiband_hz, bool scurve)
{
	if (isp == NULL) {
		return;
	}
	isp->antiband_hz = (antiband_hz == CAM_ANTIBAND_HZ50 || antiband_hz == CAM_ANTIBAND_HZ60) ?
	    antiband_hz : 0;
	isp->antiband_us = 0;
	isp->scurve = scurve;
	if (scurve) {
		cam_scurve_lut_build(isp->scurve_lut, ISP_SCURVE_CONTRAST, ISP_SCURVE_TOE);
	}
	build_gamma(isp, isp->gamma, false);
	build_gamma(isp, isp->gamma_still, true);
}

/*
 * f31: the same, out of the boot arguments (camera_device.c has the string): vayu_cam_antiband=50|60
 * and vayu_cam_scurve=1, each default 0, so that a boot with neither is the pictures it had.
 */
void
isp_f31_boot(struct isp *isp, const char *arguments)
{
	struct cam_f38_cfg cfg;

	if (isp == NULL) {
		return;
	}
	cam_f38_boot_parse(arguments, &cfg);
	isp_set_f31(isp, cfg.antiband_hz, cfg.scurve);
}

void
isp_set_pro(struct isp *isp, bool on, uint32_t sensor)
{
	if (isp == NULL) {
		return;
	}
	isp->pro_isp = on;
	isp->pro_sensor = sensor;
	isp->pro_gain = 1.0f;
	isp->pro_lcon_ready = false;
	if (on) {
		float m[9];
		cam_pro_ccm_for_sensor(sensor, 5000.0f, 1.0f, m);
		isp_set_ccm(isp, m);
		build_gamma(isp, isp->gamma, false);
		build_gamma(isp, isp->gamma_still, true);
	}
}

void
isp_f38_boot(struct isp *isp, const char *arguments, uint32_t sensor)
{
	struct cam_f38_cfg cfg;

	if (isp == NULL) {
		return;
	}
	cam_f38_boot_parse(arguments, &cfg);
	isp_set_f31(isp, cfg.antiband_hz, cfg.scurve);
	isp_set_pro(isp, cfg.pro_isp, sensor);
}

/* the photographs' HDR (cam_hdr=1); NULL, or off, and a photograph is the one frame it was made of */
void
isp_set_hdr(struct isp *isp, const struct isp_hdr *hdr)
{
	if (hdr == NULL) {
		memset(&isp->hdr, 0, sizeof(isp->hdr));
		return;
	}
	isp->hdr = *hdr;
	isp->hdr.tone = isp->hdr.tone < 0 ? 0 : isp->hdr.tone > 1 ? 1 : isp->hdr.tone;
	isp->hdr.shadows = isp->hdr.shadows < 0 ? 0 : isp->hdr.shadows > 1 ? 1 : isp->hdr.shadows;
	isp->hdr.highlights = isp->hdr.highlights < 0 ? 0 : isp->hdr.highlights > 1 ? 1 : isp->hdr.highlights;
}

/* where red and blue are in a cell (0 top left, 1 top right, 2 bottom left, 3 bottom right) */
static void
cell_places(uint32_t bayer, int *r, int *b)
{
	static const int red[4] = { 0, 1, 2, 3 }, blue[4] = { 3, 2, 1, 0 };

	*r = red[bayer & 3];
	*b = blue[bayer & 3];
}

/* the four values of the cell at cx of the pair of lines from `top' (above black, 0 and up) */
static inline void
cell(const uint8_t *top, size_t stride, uint32_t cx, int black, int v[4])
{
	const uint8_t *g0 = top + (size_t)(cx >> 1) * 5, *g1 = g0 + stride;
	unsigned o = (cx & 1) * 2;

	/* the frame's own black level (the kernel says 64 today; it was taken as 64 here before) */
	v[0] = (g0[o] << 2 | (g0[4] >> (o * 2) & 3)) - black;
	v[1] = (g0[o + 1] << 2 | (g0[4] >> (o * 2 + 2) & 3)) - black;
	v[2] = (g1[o] << 2 | (g1[4] >> (o * 2) & 3)) - black;
	v[3] = (g1[o + 1] << 2 | (g1[4] >> (o * 2 + 2) & 3)) - black;
	for (int i = 0; i < 4; i++) {
		v[i] = v[i] < 0 ? 0 : v[i];
	}
}

float
isp_sharpness(const struct hakios_camera_frame *f, const uint8_t *raw, float x0, float y0, float x1, float y1, float *level)
{
	enum { BLOCK = 4, MAX_BLOCKS = 512 };
	uint32_t cells_w = f->width / 2, cells_h = f->height / 2;
	uint32_t cx0 = x0 <= 0.0f ? 0u : (uint32_t)(x0 * cells_w);
	uint32_t cx1 = x1 <= 0.0f ? 0u : (uint32_t)(x1 * cells_w);
	uint32_t cy0 = y0 <= 0.0f ? 0u : (uint32_t)(y0 * cells_h);
	uint32_t cy1 = y1 <= 0.0f ? 0u : (uint32_t)(y1 * cells_h);
	float above[MAX_BLOCKS], here[MAX_BLOCKS];
	double steps = 0, sum = 0;
	uint32_t blocks_w, rows = 0, n = 0;
	int r, b;

	cell_places(f->bayer, &r, &b);
	cx0 = cx0 > cells_w ? cells_w : cx0;
	cy0 = cy0 > cells_h ? cells_h : cy0;
	cx1 = cx1 > cells_w ? cells_w : cx1;
	cy1 = cy1 > cells_h ? cells_h : cy1;
	blocks_w = cx1 > cx0 ? (cx1 - cx0) / BLOCK : 0;
	blocks_w = blocks_w > MAX_BLOCKS ? MAX_BLOCKS : blocks_w;
	/*
	 * Green's mean over blocks of 4x4 cells, and the squares of the steps between neighbouring
	 * blocks: a cell's own noise is a quarter of itself in a block's mean, and the picture's edges are
	 * not -- in the dark, at 32x and more, the steps from cell to cell were the noise's alone and the
	 * focus went wherever it liked.
	 */
	for (uint32_t by = cy0; by + BLOCK <= cy1; by += BLOCK, rows++) {
		for (uint32_t bx = 0; bx < blocks_w; bx++) {
			uint32_t g = 0;

			for (uint32_t cy = by; cy < by + BLOCK; cy++) {
				const uint8_t *top = raw + (size_t)cy * 2 * f->stride;

				for (uint32_t cx = cx0 + bx * BLOCK; cx < cx0 + bx * BLOCK + BLOCK; cx++) {
					int v[4];

					cell(top, f->stride, cx, (int)f->black, v);
					for (int i = 0; i < 4; i++) {
						g += i != r && i != b ? (uint32_t)v[i] : 0;
					}
				}
			}
			here[bx] = g / (2.0f * BLOCK * BLOCK);
			sum += here[bx];
			n++;
			if (bx > 0) {
				steps += (here[bx] - here[bx - 1]) * (here[bx] - here[bx - 1]);
			}
			if (rows > 0) {
				steps += (here[bx] - above[bx]) * (here[bx] - above[bx]);
			}
		}
		memcpy(above, here, sizeof(float) * blocks_w);
	}
	double mean = n ? sum / n : 0;

	if (level != NULL) {
		*level = (float)mean;
	}
	return mean > 0 ? (float)(steps / n / (mean * mean)) : 0;
}

static inline void lsc_at(const struct isp *isp, float u, float v, float g[3]);

void
isp_measure(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, struct isp_stats *s)
{
	uint32_t cells_w = f->width / 2, cells_h = f->height / 2;
	double sum[3] = { 0, 0, 0 }, grey[2] = { 0, 0 }, neutral[2] = { 0, 0 }, skin[2] = { 0, 0 };
	float gains[3] = { 1, 1, 1 };
	int r, b;

	memset(s, 0, sizeof(*s));
	cell_places(f->bayer, &r, &b);
	for (uint32_t cy = 0; cy < cells_h; cy += 4) {
		const uint8_t *top = raw + (size_t)cy * 2 * f->stride;
		float v_pos = cells_h > 1 ? (float)cy / (cells_h - 1) : 0;

		for (uint32_t cx = 0; cx < cells_w; cx += 4) {
			int v[4], g = 0, top_v = 0;

			cell(top, f->stride, cx, (int)f->black, v);
			for (int i = 0; i < 4; i++) {
				g += i != r && i != b ? v[i] : 0;
				top_v = v[i] > top_v ? v[i] : top_v;
			}
			g /= 2;
			sum[0] += v[r];
			sum[1] += g;
			sum[2] += v[b];
			/*
			 * The white balance leaves out a cell with a colour near white -- a lamp, a screen:
			 * green, the most sensitive, stops there first and the cell would count as magenta --
			 * and one near black, where noise cut off at the black level is all there is.
			 */
			if (top_v < WHITE * 9 / 10 && g >= 24) {
				float cr = (float)v[r], cg = (float)g, cb = (float)v[b];

				/*
				 * As the picture will have it: the lens shading raises the corners several times, and
				 * the light there counts for that much more than in the frame as it comes.
				 */
				if (isp != NULL && isp->lsc.on) {
					lsc_at(isp, cells_w > 1 ? (float)cx / (cells_w - 1) : 0, v_pos, gains);
					cr *= gains[0];
					cg *= gains[1];
					cb *= gains[2];
				}
				/*
				 * Each cell's colour, not its light: summed, a lamp or a screen in the picture -- tens of
				 * times brighter than the room it is in -- would have the white balance to itself, and
				 * the room would be left the colour of its light.
				 */
				grey[0] += cr / cg;
				grey[1] += cb / cg;
				s->grey_cells++;
				/*
				 * Grey, or within a third of it in red and blue, with the white balance as it is: what
				 * the white balance should make grey, without the coloured things around it (the
				 * colour matrix makes any mistake in it twice as plain).
				 */
				if (isp != NULL) {
					float wr = cr * isp->wb[0] / cg, wb = cb * isp->wb[2] / cg;

					if (wr > 0.75f && wr < 1.33f && wb > 0.75f && wb < 1.33f) {
						neutral[0] += cr / cg;
						neutral[1] += cb / cg;
						s->neutral_cells++;
					}
					/*
					 * The skin window (cam_beauty=1): red above green and blue just under it, with the
					 * white balance as it is -- a face, not a lamp or a wall. The beauty white balance
					 * keeps to it, so that a face does not take the colour of the light it is in.
					 */
					if ((isp->beauty || isp->pro_isp) && wr > 1.06f && wr < 1.48f && wb > 0.68f && wb < 0.99f) {
						skin[0] += wr;
						skin[1] += wb;
						s->skin_cells++;
					}
				}
			}
			{
				int bin = g >> 4;
				s->hist[bin < 0 ? 0 : bin > 63 ? 63 : bin]++;
			}
			s->cells++;
		}
	}
	for (int c = 0; c < 3; c++) {
		s->mean[c] = s->cells ? sum[c] / s->cells : 0;
	}
	for (int c = 0; c < 2; c++) {
		s->grey[c] = s->grey_cells ? grey[c] / s->grey_cells : 0;
		s->neutral[c] = s->neutral_cells ? neutral[c] / s->neutral_cells : 0;
		s->skin[c] = s->skin_cells ? skin[c] / s->skin_cells : 0;
	}
	for (int i = 63, above = 0; i >= 0; i--) {
		above += s->hist[i];
		if (above * 100 >= (int)s->cells) {
			s->bright = i * 16 + 8;
			break;
		}
	}
}

/*
 * Green's mean towards 15 % of white, unless that would put 1 % of the picture into white. The
 * exposure, longest first: the frame's lines at the shortest frame, then gain to 16x, then frames up
 * to max_frame_lines, then gain to the most; beyond that, digital gain (up to 4x).
 *
 * A frame of another mode (its frame length or line time differ from the last one AE stepped from)
 * starts the exposure from the vendor block's guess, so the first request after it is undamped: the
 * measurement's ratio, not its 0.7th power, and no waiting for a change that is not in the frames.
 * With isp->fixed_frame the frame length is the mode's own (the kernel's stills mode writes no
 * 0x0340), so the ladder stops at the frame's lines and never asks for a longer frame.
 */
void
isp_mode_changed(struct isp *isp)
{
	isp->asked = false;
	isp->ae_stall = 0;
	isp->mode_jump = true;
	isp->ae_settled = 0;            /* (cam_beauty=1: the next step is not taken as a settled one) */
	isp->antiband_us = 0;           /* (f31: the half period's multiple in place is the old mode's) */
}

/*
 * f31: vayu_cam_antiband=50|60 (default 0). The exposure the ladder chose, snapped to a whole
 * multiple of the half period of the light (cam_quantize_antiband_us(), camera_isp_f31.h), so that a
 * lamp's bands are gone from the picture: every row of the frame is then exposed over the same number
 * of half periods of the lamp's swing, and its light lands at the same place in each of them. Daylight
 * is under a half period, has no bands to lose and is left alone. Off at 0, and the exposure is the
 * ladder's, byte for byte.
 *
 * The multiple already asked for is what keeps the loop from swinging between two of them, which
 * would be a flicker of its own: cam_quantize_antiband_hold_us() holds it while AE's next step is
 * within 0.6 of a half period of it, and the windows of two neighbours overlap, so an exposure that
 * sits halfway between 10 and 20 ms at 50 Hz stays on the one it is on. Only a move further than
 * that re-snaps it. (isp_mode_changed() forgets it: a new mode's exposure is the vendor's guess,
 * not this one's.)
 *
 * The multiple is held inside what the mode can do -- four lines at the bottom, the frame's own
 * length less its margin at the top -- and a limit can leave it off the grid: a limit wins over the
 * bands. The frame is asked for only when the snapped exposure needs one.
 */
static void
isp_antiband(struct isp *isp, const struct hakios_camera_frame *f, uint32_t *lines, uint32_t *frame_lines,
    uint32_t fast, uint32_t longest)
{
	uint32_t lo, hi, exp_us, min_us, max_us, q_us, q_lines;

	if (isp->antiband_hz != CAM_ANTIBAND_HZ50 && isp->antiband_hz != CAM_ANTIBAND_HZ60) {
		return;
	}
	if (f->line_ns == 0 || *lines == 0) {
		return;
	}
	lo = 4;                         /* (the ladder's floor: isp_ae() never asks for fewer) */
	hi = isp->fixed_frame ? fast : (longest > f->margin ? longest - f->margin : longest);
	if (hi < lo) {
		hi = lo;
	}
	exp_us = (uint32_t)((double)(*lines) * (double)f->line_ns / 1000.0 + 0.5);
	min_us = (uint32_t)((double)lo * (double)f->line_ns / 1000.0 + 0.5);
	max_us = (uint32_t)((double)hi * (double)f->line_ns / 1000.0);
	q_us = cam_quantize_antiband_hold_us(exp_us, isp->antiband_hz, min_us, max_us, isp->antiband_us);
	{
		uint32_t half = isp->antiband_hz == CAM_ANTIBAND_HZ50 ? CAM_ANTIBAND_HALF50_US : CAM_ANTIBAND_HALF60_US;
		isp->antiband_us = (q_us >= half && (q_us % half == 0)) ? q_us : 0;
	}
	q_lines = (uint32_t)((double)q_us * 1000.0 / (double)f->line_ns + 0.5);
	q_lines = q_lines < lo ? lo : q_lines > hi ? hi : q_lines;
	*lines = q_lines;
	*frame_lines = isp->fixed_frame ? 0 : (q_lines > fast ? q_lines + f->margin : 0);
}

bool
isp_ae(struct isp *isp, const struct hakios_camera_frame *f, const struct isp_stats *s, struct hakios_camera_command *c)
{
	if (isp->style != NULL) {
		isp_style_reload(isp->style, (int64_t)now_ns());
	}
	/* (a frame whose header has no unity gain, or no room between the exposure and the frame's length,
	 * left the ladder dividing by zero: both are held to a floor of one and of four lines) */
	uint32_t unity = f->gain_unity > 0 ? f->gain_unity : 1;
	double now = (double)f->exposure_lines * f->gain / (double)unity * isp->digital, ratio, want;
	double target = 0.15 * WHITE, mean = s->mean[1] * isp->digital > 0.5 ? s->mean[1] * isp->digital : 0.5;
	double bright = s->bright * isp->digital;
	uint32_t fast = f->frame_lines_min > f->margin ? f->frame_lines_min - f->margin : f->frame_lines_min;
	uint32_t longest = isp->ae_ceiling > f->frame_lines_min ? isp->ae_ceiling :
	    (isp->max_frame_lines ? isp->max_frame_lines :
	    (f->frame_lines_max >= f->frame_lines_min && f->frame_lines_max != 0 ? f->frame_lines_max : f->frame_lines_min));
	uint32_t lines, gain, frame_lines = 0;
	double digital = 1;

	if (fast < 4) {
		fast = 4;
	}
	if (longest < fast) {
		longest = fast;
	}
	/* (cam_beauty=1: a little more room under the brightest cell, and a dead band that widens once settled) */
	double head = isp->beauty ? 0.93 : 0.9, band;

	if (isp->last_frame_lines != 0 &&
	    (isp->last_frame_lines != f->frame_lines_min || isp->last_line_ns != f->line_ns)) {
		isp_mode_changed(isp);          /* (the vendor block's exposure, not the one we asked for) */
	}
	isp->last_frame_lines = f->frame_lines_min;
	isp->last_line_ns = f->line_ns;
	if (isp->fixed_frame) {
		longest = f->frame_lines_min;   /* (the mode's own: 0x0340 is never written for it) */
	}
	/* f15x: handheld shutter ceiling (cam_still_max_ms, default 33 ms = 1/30 s) */
	if (isp->still_max_ms > 0 && f->line_ns > 0 && !isp->fixed_frame) {
		uint32_t cap = (uint32_t)((double)isp->still_max_ms * 1e6 / (double)f->line_ns + 0.5);
		uint32_t own = f->frame_lines_min > f->margin ? f->frame_lines_min - f->margin : f->frame_lines_min;

		if (cap > own) cap = own;
		if (cap < fast) cap = fast;
		if (longest > cap) longest = cap;
	}
	if (isp->asked && (f->exposure_lines != isp->asked_lines || f->gain != isp->asked_gain)) {
		if (isp->ae_stall++ < 6) {
			return false;           /* (the last change not in the frames yet) */
		}
		isp->asked = false;             /* (clamped by kernel: break stall and re-meter) */
	}
	isp->ae_stall = 0;
	/* (the measured levels are the sensor's: digital gain is applied to the picture only) */
	ratio = target / mean;
	if (bright * ratio > head * WHITE && bright > 0) {
		ratio = head * WHITE / bright > target / mean * 0.5 ? head * WHITE / bright : target / mean * 0.5;
	}
	/*
	 * (cam_beauty=1: the cells already near white, before they clip -- the top of green's histogram at
	 * the gain the picture is given -- take the step down as well; the 1 % cell above only sees one.)
	 */
	if ((isp->beauty || isp->pro_isp) && s->cells > 0) {
		double dg = isp->digital > 0 ? isp->digital : 1;
		int b0 = (int)(0.95 * WHITE / dg) >> 4, above = 0;

		b0 = b0 < 0 ? 0 : b0 > 63 ? 63 : b0;
		for (int i = b0; i < 64; i++) {
			above += s->hist[i];
		}
		if (above * 250 > (int)s->cells) {              /* more than 0.4 % of the frame near white */
			double frac = (double)above / s->cells;
			double gain = isp->natural_look ? 1.5 : 4.0;
			double floor = isp->natural_look ? 0.45 : 0.05;

			ratio *= 1 - gain * (frac - 0.004);
			ratio = ratio < floor ? floor : ratio;
		}
	}
	ratio = ratio < 0.25 ? 0.25 : ratio > (isp->mode_jump ? 4096 : 4) ? (isp->mode_jump ? 4096 : 4) : ratio;
	/*
	 * The dead band: a scene that is where AE wants it is left alone, and the band the loop has to be
	 * inside to count as settled is wider than the one it takes to move -- once settled, a small drift
	 * does not start the ladder again, so the exposure does not breathe frame after frame.
	 */
	band = 0.06;
	if (isp->beauty) {
		band = isp->ae_settled > 20 ? 0.09 : 0.045;
	}
	if (ratio > 1 - band && ratio < 1 + band) {
		isp->mode_jump = false;
		if (isp->ae_settled < 1000) {
			isp->ae_settled++;
		}
		return false;
	}
	isp->ae_settled = 0;
	want = now * (isp->mode_jump ? ratio : pow(ratio, 0.7));
	if (isp->beauty && !isp->mode_jump && ratio > 0.4 && ratio < 2.5) {
		/*
		 * (cam_beauty=1: the step near the target is half the last one's and half this one's, so that
		 * the loop settles instead of hunting; a correction of more than +-60 % still goes at once.)
		 */
		want = isp->ae_want_set ? isp->ae_want * 0.5 + want * 0.5 : want;
	}
	isp->ae_want = want;
	isp->ae_want_set = true;
	isp->mode_jump = false;
	if (!isfinite(want) || want <= 0) { /* f43_01_ae_dark_fix */
		want = (double)fast;            /* keep full frame-rate exposure on dark/NaN frames */
	} else if (want > 4e9) {
		want = 4e9;                     /* (the ladder saturates at the gain and the digital gain below) */
	}
	{
		uint32_t ceiling = (!isp->fixed_frame && isp->ae_ceiling > fast) ? isp->ae_ceiling : fast;
		double pref = (isp->ae_mode && isp->ae_gain_pref > 1.0f) ? (double)isp->ae_gain_pref : 16.0;

		if (ceiling > longest) {
			ceiling = longest;
		}

		if (want <= fast) {
			lines = want < 4 ? 4 : (uint32_t)want;
			gain = unity;
		} else if (isp->ae_mode && !isp->fixed_frame && want <= (double)ceiling * pref) {
			lines = (uint32_t)(want / pref);
			lines = lines > ceiling ? ceiling : lines < fast ? fast : lines;
			if (lines > fast) {
				frame_lines = lines + f->margin;
			}
			gain = (uint32_t)(want / lines * unity);
			gain = gain > f->gain_max ? f->gain_max : (gain < unity ? unity : gain);
		} else if (want <= (double)fast * 16) {
			lines = fast;
			gain = (uint32_t)(want / fast * unity);
		} else {
			uint32_t cap = isp->fixed_frame ? fast : longest > f->margin ? longest - f->margin : longest;
			if (cap < ceiling) cap = ceiling;
			if (cap < fast) cap = fast;

			lines = (uint32_t)(want / pref);
			lines = lines > cap ? cap : lines < fast ? fast : lines;
			frame_lines = isp->fixed_frame ? 0 : (lines > fast ? lines + f->margin : 0);
			double g = want / lines, top = (double)f->gain_max / (double)unity;

			if (top <= 0) {
				top = 1;                /* (no gain register at all: digital gain does it) */
			}
			if (g > top) {
				digital = g / top;
				digital = digital > 4 ? 4 : digital;
				g = top;
			}
			gain = (uint32_t)(g * unity);
			gain = gain > f->gain_max ? f->gain_max : gain < unity ? unity : gain;
		}
	}
	/* (f31/f38: vayu_cam_antiband=50|60 snaps exposure; pro_isp re-balances gain to keep brightness flat) */
	{
		uint32_t pre_lines = lines;
		isp_antiband(isp, f, &lines, &frame_lines, fast, longest);
		if (isp->pro_isp && lines != pre_lines && lines > 0) {
			cam_pro_antiband_compensate(want, lines, unity, f->gain_max, &gain, &digital);
		}
	}
	isp->digital = (float)digital;
	isp->asked_lines = lines;
	isp->asked_gain = gain;
	isp->asked_frame_lines = frame_lines;
	isp->asked = true;
	memset(c, 0, sizeof(*c));
	c->command = HAKIOS_CAMERA_EXPOSURE;
	c->a = lines;
	c->b = gain;
	c->c = frame_lines;
	return true;
}

static const uint32_t bracket_den[4] = { 1, 2, 4, 8 };

bool
isp_bracket_step(struct isp *isp, const struct hakios_camera_frame *f, struct hakios_camera_command *c)
{
	uint32_t i = isp->bracket_i & 3u, lines;
	bool last = (isp->bracket_i + 1) >= isp->bracket_n;

	if (!isp->bracket_on) return false;
	if (isp->asked && (f->exposure_lines != isp->asked_lines || f->gain != isp->asked_gain)) {
		if (isp->ae_stall++ < 4) return false;
		isp->asked = false;
	}
	isp->ae_stall = 0;
	lines = isp->bracket_lines / bracket_den[i];
	lines = lines < 4 ? 4 : lines;
	isp->asked_lines = lines;
	isp->asked_gain = isp->bracket_gain;
	isp->asked_frame_lines = 0;
	isp->asked = true;
	isp->bracket_i = last ? 0 : isp->bracket_i + 1;
	if (last) isp->bracket_on = false;
	memset(c, 0, sizeof(*c));
	c->command = HAKIOS_CAMERA_EXPOSURE;
	c->a = lines;
	c->b = isp->bracket_gain;
	c->c = 0;
	return true;
}

/*
 * The point of the reference lights' line nearest a light seen as red over green rg and blue over
 * green bg, on their logarithms: where along it (segment i and how far into it, 0 to 1).
 */
static void
on_reference_line(const struct isp_tuning *t, float rg, float bg, uint32_t *segment, float *along)
{
	float x = logf(rg), y = logf(bg), best = INFINITY;

	*segment = 0;
	*along = 0;
	for (uint32_t i = 0; i + 1 < t->refs; i++) {
		float x0 = logf(t->ref[i][0]), y0 = logf(t->ref[i][1]), dx = logf(t->ref[i + 1][0]) - x0,
		    dy = logf(t->ref[i + 1][1]) - y0, length = dx * dx + dy * dy;
		float u = length > 0 ? ((x - x0) * dx + (y - y0) * dy) / length : 0, d;

		u = u < 0 ? 0 : u > 1 ? 1 : u;
		d = (x0 + u * dx - x) * (x0 + u * dx - x) + (y0 + u * dy - y) * (y0 + u * dy - y);
		if (d < best) {
			best = d;
			*segment = i;
			*along = u;
		}
	}
}

float
isp_cct(const struct isp *isp)
{
	const struct isp_tuning *t = isp->tuning;
	uint32_t i;
	float u;

	if (t == NULL || t->refs < 2 || isp->wb[0] <= 0 || isp->wb[2] <= 0) {
		return 0;
	}
	on_reference_line(t, 1 / isp->wb[0], 1 / isp->wb[2], &i, &u);
	return t->ref[i][2] + u * (t->ref[i + 1][2] - t->ref[i][2]);
}

void
isp_awb(struct isp *isp, const struct isp_stats *s)
{
	if (isp->pro_isp) {
		struct cam_pro_awb_in ai;
		struct cam_pro_awb_out ao;
		float raw_r = 0, raw_b = 0;
		memset(&ai, 0, sizeof(ai));
		ai.sensor = isp->pro_sensor;
		ai.cur_r = isp->wb[0];
		ai.cur_b = isp->wb[2];
		ai.awb_r = isp->awb_r;
		ai.awb_b = isp->awb_b;
		ai.settled = isp->awb_settled;
		ai.cells = s->cells;
		ai.neutral_cells = s->neutral_cells;
		ai.grey_cells = s->grey_cells;
		ai.skin_cells = s->skin_cells;
		memcpy(ai.mean, s->mean, sizeof(ai.mean));
		memcpy(ai.neutral, s->neutral, sizeof(ai.neutral));
		memcpy(ai.grey, s->grey, sizeof(ai.grey));
		memcpy(ai.skin, s->skin, sizeof(ai.skin));
		if (s->neutral_cells * 32 >= s->cells && s->neutral[0] > 0.05 && s->neutral[1] > 0.05) {
			raw_r = (float)(1.0 / s->neutral[0]); raw_b = (float)(1.0 / s->neutral[1]);
		} else if (s->grey_cells * 16 >= s->cells && s->grey[0] > 0.05 && s->grey[1] > 0.05) {
			raw_r = (float)(1.0 / s->grey[0]); raw_b = (float)(1.0 / s->grey[1]);
		}
		if (isp->tuning != NULL && isp->tuning->refs >= 2 && raw_r > 0.1f && raw_b > 0.1f) {
			const struct isp_tuning *t = isp->tuning;
			uint32_t seg = 0;
			float u = 0;
			on_reference_line(t, 1.0f / raw_r, 1.0f / raw_b, &seg, &u);
			ai.has_ref = true;
			ai.ref_r = 1.0f / expf(logf(t->ref[seg][0]) + u * (logf(t->ref[seg + 1][0]) - logf(t->ref[seg][0])));
			ai.ref_b = 1.0f / expf(logf(t->ref[seg][1]) + u * (logf(t->ref[seg + 1][1]) - logf(t->ref[seg][1])));
		}
		ao = cam_pro_awb_step(&ai);
		if (ao.valid) {
			isp->wb[0] = ao.wb_r;
			isp->wb[2] = ao.wb_b;
			isp->awb_r = ao.wb_r;
			isp->awb_b = ao.wb_b;
			isp->awb_settled = ao.settled;
		}
		return;
	}
	/*
	 * The nearly grey cells, when there are enough of them (1 in 32); else every cell neither near
	 * white nor near black, when there are enough of those (1 in 16); else every cell's light.
	 */
	float r, b;

	if (s->neutral_cells * 32 >= s->cells && s->neutral[0] > 0.01 && s->neutral[1] > 0.01) {
		r = (float)(1 / s->neutral[0]);
		b = (float)(1 / s->neutral[1]);
	} else if (s->grey_cells * 16 >= s->cells && s->grey[0] > 0.01 && s->grey[1] > 0.01) {
		r = (float)(1 / s->grey[0]);
		b = (float)(1 / s->grey[1]);
	} else if (s->mean[0] >= 2 && s->mean[1] >= 2 && s->mean[2] >= 2) {
		r = (float)(s->mean[1] / s->mean[0]);
		b = (float)(s->mean[1] / s->mean[2]);
	} else {
		return;
	}

	/*
	 * Skin (cam_beauty=1), when there is enough of it in the frame (1 cell in 64): a third of the way
	 * to the gains that would put it where skin is -- red a little above green, blue just under it,
	 * 1.22 and 0.86 with the balance as it is -- so that a face keeps its colour instead of taking
	 * the room's light, and not so far that it goes green or magenta.
	 */
	if (isp->beauty && s->skin_cells * 64 >= s->cells && s->skin[0] > 0.5 && s->skin[1] > 0.5) {
		float rs = isp->wb[0] * 1.22f / (float)s->skin[0], bs = isp->wb[2] * 0.86f / (float)s->skin[1];

		r = r * 0.7f + rs * 0.3f;
		b = b * 0.7f + bs * 0.3f;
	}
	/*
	 * Onto the line of the reference lights: a scene's own colours pull grey world off it -- a pink
	 * screen, a green wall -- and off it is what shows as green or magenta, while along it is a
	 * warmer or colder white. (The wide camera under a warm white LED: grey world of the room with a
	 * screen in it 15 % short in both red and blue, the light measured on a white sheet; kept to the
	 * line, 2 % off.)
	 */
	if (isp->tuning != NULL && isp->tuning->refs >= 2) {
		const struct isp_tuning *t = isp->tuning;
		uint32_t i;
		float u;

		on_reference_line(t, 1 / r, 1 / b, &i, &u);
		r = 1 / expf(logf(t->ref[i][0]) + u * (logf(t->ref[i + 1][0]) - logf(t->ref[i][0])));
		b = 1 / expf(logf(t->ref[i][1]) + u * (logf(t->ref[i + 1][1]) - logf(t->ref[i][1])));
	}
	if (isp->warm_awb) {
		r = 1.0f + (r - 1.0f) * 0.88f;
		b = 1.0f + (b - 1.0f) * 0.88f;
	}
	r = r < 0.5f ? 0.5f : r > 4 ? 4 : r;
	b = b < 0.5f ? 0.5f : b > 4 ? 4 : b;
	if (!isp->beauty) {
		isp->wb[0] = isp->wb[0] * 0.9f + r * 0.1f;
		isp->wb[2] = isp->wb[2] * 0.9f + b * 0.1f;
		return;
	}
	/*
	 * cam_beauty=1: the white balance as a second-order loop -- a dead band the gains are left alone
	 * inside, a most this far a frame in the logarithm when they are not (a swing of the gains shows
	 * as green and then magenta), and a slower blend once it has settled.
	 */
	{
		if (isp->awb_r == 0.0f && isp->awb_b == 0.0f) {
			/* First valid AWB estimate after open/switch: seed directly so indoor frames do not stay green for 5 s. */
			isp->wb[0] = r;
			isp->wb[2] = b;
			isp->awb_r = r;
			isp->awb_b = b;
			isp->awb_settled = 0;
			return;
		}
		float lo_r = logf(isp->wb[0]), lo_b = logf(isp->wb[2]), lr = logf(r), lb = logf(b);
		float band = isp->awb_settled > 30 ? 0.012f : 0.006f;
		float step = isp->awb_settled > 30 ? 0.02f : 0.06f;
		float rate = isp->awb_settled > 30 ? 0.08f : 0.20f;

		if (fabsf(lr - lo_r) < band && fabsf(lb - lo_b) < band) {
			if (isp->awb_settled < 1000) {
				isp->awb_settled++;
			}
			return;
		}
		isp->awb_settled = 0;
		float dlr = (lr - lo_r) * rate;
		float dlb = (lb - lo_b) * rate;
		dlr = dlr < -step ? -step : dlr > step ? step : dlr;
		dlb = dlb < -step ? -step : dlb > step ? step : dlb;
		isp->wb[0] = expf(lo_r + dlr);
		isp->wb[2] = expf(lo_b + dlb);
		isp->awb_r = isp->wb[0];
		isp->awb_b = isp->wb[2];
	}
}

/* the part of the sensor's cells the picture shows: its middle, in the picture's proportions, 1/zoom of it each way */
static void
crop(const struct isp *isp, const struct hakios_camera_frame *f, uint32_t width, uint32_t height, uint32_t *x0, uint32_t *y0,
    uint32_t *cw, uint32_t *ch)
{
	uint32_t w = f->width / 2, h = f->height / 2;
	float zoom = isp->zoom < 1 ? 1 : isp->zoom;

	if ((uint64_t)width * h > (uint64_t)height * w) {
		*cw = w;
		*ch = (uint32_t)((uint64_t)w * height / width);
	} else {
		*ch = h;
		*cw = (uint32_t)((uint64_t)h * width / height);
	}
	*cw = (uint32_t)(*cw / zoom) < 2 ? 2 : (uint32_t)(*cw / zoom);
	*ch = (uint32_t)(*ch / zoom) < 2 ? 2 : (uint32_t)(*ch / zoom);
	*x0 = (w - *cw) / 2;
	*y0 = (h - *ch) / 2;
}

void
isp_set_ccm(struct isp *isp, const float m[9])
{
	/* the saturation after the matrix: S = (1 - s) L + s I, L every row the luma weights, so rows still sum to 1 */
	static const float luma[3] = { 0.2126f, 0.7152f, 0.0722f };
	float s = isp->saturation > 0 ? isp->saturation : 1;

	if (isp == NULL || m == NULL) {
		return;                         /* (a tuning file with a matrix missing is not a crash) */
	}

	/* kept without it: the stills' vibrance does the saturating instead (pipe_init) */
	for (int r = 0; r < 3; r++) {
		for (int c = 0; c < 3; c++) {
			isp->ccm_plain[r][c] = m[r * 3 + c];
		}
	}
	for (int r = 0; r < 3; r++) {
		for (int c = 0; c < 3; c++) {
			float sum = 0;

			for (int k = 0; k < 3; k++) {
				sum += ((1 - s) * luma[k] + (r == k ? s : 0)) * m[k * 3 + c];
			}
			isp->ccm[r][c] = sum;
		}
	}
}

/*
 * The colour matrix with the white balance's and AE's gains folded in, in the gamma table's steps
 * (per 10-bit step above black): out[c] = sum over j of m[c][j] * value[j] (each value lens-shaded).
 */
struct pipe {
	float           m[3][3];
	bool            identity;
};

static void
pipe_init(const struct isp *isp, struct pipe *p, bool still)
{
	/* the stills' vibrance wants the colours as the matrix has them, not with its saturation folded in */
	const float (*m)[3] = still && isp->look.vibrance > 0 ? isp->ccm_plain : isp->ccm;

	p->identity = true;
	for (int c = 0; c < 3; c++) {
		for (int j = 0; j < 3; j++) {
			p->m[c][j] = m[c][j] * isp->wb[j] * isp->digital * (LUT_WHITE / (float)WHITE);
			p->identity = p->identity && (c == j ? m[c][j] == 1 : m[c][j] == 0);
		}
	}
}

static inline uint8_t
curve(const struct isp *isp, const uint8_t *table, float v)
{
	int i = (int)(v + 0.5f);

	return table[i < 0 ? 0 : i > 4095 ? 4095 : i];
}

static inline void
pixel(const struct isp *isp, const struct pipe *p, const uint8_t *table, float r, float g, float b, uint8_t *rgb,
    uint32_t x, uint32_t row)
{
	if (p->identity) {
		rgb[0] = curve(isp, table, r * p->m[0][0]);
		rgb[1] = curve(isp, table, g * p->m[1][1]);
		rgb[2] = curve(isp, table, b * p->m[2][2]);
	} else {
		rgb[0] = curve(isp, table, p->m[0][0] * r + p->m[0][1] * g + p->m[0][2] * b);
		rgb[1] = curve(isp, table, p->m[1][0] * r + p->m[1][1] * g + p->m[1][2] * b);
		rgb[2] = curve(isp, table, p->m[2][0] * r + p->m[2][1] * g + p->m[2][2] * b);
	}
	/*
	 * cam_style= (default off): the style, on the gamma-encoded sRGB the curve has just made -- the same
	 * place in the chain Apple's CIPhotoEffect3D applies its cube (the working space to sRGB, the cube,
	 * and back to the working space). The cube's kind is 17 x 17 x 17, tetrahedrally interpolated; the
	 * tables' kind is the same grade per pixel (camera_style.h).
	 */
	if (isp->style != NULL && isp->style->on) {
		if (isp->style->lut) {
			isp_style_pixel(isp->style, rgb, x, row);
		} else {
			isp_style_pixel_fast(isp->style, rgb, x, row);
		}
	}
}

/* the lens shading's gains at (u, v), 0 to 1 across the sensor */
static inline void
lsc_at(const struct isp *isp, float u, float v, float g[3])
{
	/* (gx and gy are clamped before the cast: (int) of a NaN or of an infinity is not a number at all) */
	u = u > 0 ? u < 1 ? u : 1 : 0;
	v = v > 0 ? v < 1 ? v : 1 : 0;
	float gx = u * (LSC_W - 1), gy = v * (LSC_H - 1);
	int x = (int)gx, y = (int)gy;

	x = x < 0 ? 0 : x > LSC_W - 2 ? LSC_W - 2 : x;
	y = y < 0 ? 0 : y > LSC_H - 2 ? LSC_H - 2 : y;
	float fx = gx - x, fy = gy - y;

	for (int c = 0; c < 3; c++) {
		const float (*t)[LSC_W] = isp->lsc.gain[c];

		g[c] = (t[y][x] * (1 - fx) + t[y][x + 1] * fx) * (1 - fy) + (t[y + 1][x] * (1 - fx) + t[y + 1][x + 1] * fx) * fy;
	}
}

/* one line of the picture as 8-bit R, G, B */
static void
render_line(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint32_t width, uint32_t height,
    uint32_t row, uint8_t *rgb)
{
	uint32_t x0, y0, cw, ch, cells_w = f->width / 2, cells_h = f->height / 2;
	int r, b;
	struct pipe p;

	crop(isp, f, width, height, &x0, &y0, &cw, &ch);
	cell_places(f->bayer, &r, &b);
	pipe_init(isp, &p, false);
	if (isp->turned) {
		row = height - 1 - row;         /* (and each line from its end, below) */
	}
	if (cw < width && ch < height) {
		/*
		 * Magnified (the zoom): each pixel between the four cells around it. The nearest cell blown up
		 * to a square of pixels showed every cell's own colour, its noise and the colours a 2x2 cell
		 * gets wrong at an edge, as coloured dots.
		 */
		float fy = y0 + (row + 0.5f) * ch / height - 0.5f, ty, v_at;
		uint32_t cy0 = fy < 0 ? 0 : (uint32_t)fy, cy1;

		cy0 = cy0 > cells_h - 1 ? cells_h - 1 : cy0;
		cy1 = cy0 + 1 > cells_h - 1 ? cells_h - 1 : cy0 + 1;
		ty = fy < (float)cy0 ? 0 : fy - cy0;
		v_at = cells_h > 1 ? (float)cy0 / (cells_h - 1) : 0;
		const uint8_t *t0 = raw + (size_t)cy0 * 2 * f->stride, *t1 = raw + (size_t)cy1 * 2 * f->stride;
		float gains[3] = { 1, 1, 1 };

		for (uint32_t x = 0; x < width; x++) {
			float fx = x0 + (x + 0.5f) * cw / width - 0.5f, tx, c[3] = { 0, 0, 0 };
			uint32_t cx0 = fx < 0 ? 0 : (uint32_t)fx, cx1;

			cx0 = cx0 > cells_w - 1 ? cells_w - 1 : cx0;
			cx1 = cx0 + 1 > cells_w - 1 ? cells_w - 1 : cx0 + 1;
			tx = fx < (float)cx0 ? 0 : fx - cx0;
			for (int k = 0; k < 4; k++) {
				int v[4];
				float w = (k & 1 ? tx : 1 - tx) * (k & 2 ? ty : 1 - ty);

				cell(k & 2 ? t1 : t0, f->stride, k & 1 ? cx1 : cx0, (int)f->black, v);
				c[0] += w * v[r];
				c[2] += w * v[b];
				for (int j = 0; j < 4; j++) {
					c[1] += j != r && j != b ? w * v[j] * 0.5f : 0;
				}
			}
			if (isp->lsc.on) {
				lsc_at(isp, cells_w > 1 ? (float)cx0 / (cells_w - 1) : 0, v_at, gains);
			}
			pixel(isp, &p, isp->gamma, c[0] * gains[0], c[1] * gains[1], c[2] * gains[2],
			    rgb + 3 * (isp->turned ? width - 1 - x : x), x, row);
		}
		return;
	}
	uint32_t cy = y0 + (uint32_t)((uint64_t)row * ch / height);
	const uint8_t *top = raw + (size_t)cy * 2 * f->stride;
	uint64_t step = ((uint64_t)cw << 16) / width, at = (uint64_t)x0 << 16;
	float v_pos = cells_h > 1 ? (float)cy / (cells_h - 1) : 0, gains[3] = { 1, 1, 1 };

	for (uint32_t x = 0; x < width; x++, at += step) {
		uint32_t cx = (uint32_t)(at >> 16);
		int v[4], g = 0;

		cell(top, f->stride, cx, (int)f->black, v);
		for (int j = 0; j < 4; j++) {
			g += j != r && j != b ? v[j] : 0;
		}
		if (isp->lsc.on) {
			lsc_at(isp, cells_w > 1 ? (float)cx / (cells_w - 1) : 0, v_pos, gains);
		}
		pixel(isp, &p, isp->gamma, v[r] * gains[0], g * 0.5f * gains[1], v[b] * gains[2],
		    rgb + 3 * (isp->turned ? width - 1 - x : x), x, row);
	}
}

/*
 * Two lines of 8-bit R, G, B as NV12 (BT.601's matrix, which CoreVideo's 420f and 420v and
 * tools/camraw.py take): each pixel's Y (y1 NULL: the second line has none, the picture's last of an
 * odd height), each 2x2's Cb and Cr from the sum of its four. The coefficients in 1/65536ths, video
 * range's scaled to its 219 steps of luma (16 to 235) and 224 of chroma (16 to 240); every value
 * rounded to the nearest step, so that the primaries come back within one step of 0 and 255 (red's and
 * blue's cannot be exact: no 8-bit Y, Cb, Cr is both).
 */
static const int32_t bt601[9] = { 19595, 38470, 7471, -11058, -21710, 32768, 32768, -27439, -5329 };
static const int32_t bt601_video[9] = { 16829, 33039, 6416, -9714, -19070, 28784, 28784, -24103, -4681 };

#if ISP_HAVE_NEON
/*
 * The same arithmetic in NEON: eight pixels' Y at a time, and sixteen pixels' chroma (eight pairs).
 * The sums and shifts are the scalar ones', so the bytes are the scalar ones' too.
 */
static void
y_row_neon(const uint8_t *p, uint8_t *out, uint32_t width, int32_t oy)
{
	uint32_t x = 0;
	uint32x4_t round = vdupq_n_u32((uint32_t)oy);

	for (; x + 8 <= width; x += 8) {
		uint8x8x3_t px = vld3_u8(p + 3 * x);
		uint16x8_t r = vmovl_u8(px.val[0]), g = vmovl_u8(px.val[1]), b = vmovl_u8(px.val[2]);
		uint32x4_t lo = vmulq_n_u32(vmovl_u16(vget_low_u16(r)), (uint32_t)bt601[0]);
		uint32x4_t hi = vmulq_n_u32(vmovl_u16(vget_high_u16(r)), (uint32_t)bt601[0]);

		lo = vmlaq_n_u32(lo, vmovl_u16(vget_low_u16(g)), (uint32_t)bt601[1]);
		lo = vmlaq_n_u32(lo, vmovl_u16(vget_low_u16(b)), (uint32_t)bt601[2]);
		hi = vmlaq_n_u32(hi, vmovl_u16(vget_high_u16(g)), (uint32_t)bt601[1]);
		hi = vmlaq_n_u32(hi, vmovl_u16(vget_high_u16(b)), (uint32_t)bt601[2]);
		vst1_u8(out + x, vmovn_u16(vcombine_u16(vshrn_n_u32(vaddq_u32(lo, round), 16),
		    vshrn_n_u32(vaddq_u32(hi, round), 16))));
	}
	for (; x < width; x++) {
		out[x] = (uint8_t)((bt601[0] * p[3 * x] + bt601[1] * p[3 * x + 1] + bt601[2] * p[3 * x + 2] + oy) >> 16);
	}
}

static void
uv_row_neon(const uint8_t *rgb0, const uint8_t *rgb1, uint32_t width, const int32_t *k, uint8_t *uv)
{
	int32x4_t bias = vdupq_n_s32((128 << 18) + (1 << 17) - 1);
	uint32_t x = 0;

	for (; x + 16 <= width; x += 16) {
		uint8x16x3_t a = vld3q_u8(rgb0 + 3 * x), b = vld3q_u8(rgb1 + 3 * x);

		for (int half = 0; half < 2; half++) {
			uint16x8_t r = vaddq_u16(vmovl_u8(half ? vget_high_u8(a.val[0]) : vget_low_u8(a.val[0])),
			    vmovl_u8(half ? vget_high_u8(b.val[0]) : vget_low_u8(b.val[0])));
			uint16x8_t g = vaddq_u16(vmovl_u8(half ? vget_high_u8(a.val[1]) : vget_low_u8(a.val[1])),
			    vmovl_u8(half ? vget_high_u8(b.val[1]) : vget_low_u8(b.val[1])));
			uint16x8_t bl = vaddq_u16(vmovl_u8(half ? vget_high_u8(a.val[2]) : vget_low_u8(a.val[2])),
			    vmovl_u8(half ? vget_high_u8(b.val[2]) : vget_low_u8(b.val[2])));
			uint32x4_t R = vpaddlq_u16(r), G = vpaddlq_u16(g), B = vpaddlq_u16(bl);
			int32x4_t cb = vmulq_n_s32(vreinterpretq_s32_u32(R), k[3]);
			int32x4_t cr = vmulq_n_s32(vreinterpretq_s32_u32(R), k[6]);
			int16_t cbt[4], crt[4];

			cb = vmlaq_n_s32(cb, vreinterpretq_s32_u32(G), k[4]);
			cb = vmlaq_n_s32(cb, vreinterpretq_s32_u32(B), k[5]);
			cr = vmlaq_n_s32(cr, vreinterpretq_s32_u32(G), k[7]);
			cr = vmlaq_n_s32(cr, vreinterpretq_s32_u32(B), k[8]);
			cb = vshrq_n_s32(vaddq_s32(cb, bias), 18);
			cr = vshrq_n_s32(vaddq_s32(cr, bias), 18);
			cb = vmaxq_s32(vminq_s32(cb, vdupq_n_s32(255)), vdupq_n_s32(0));
			cr = vmaxq_s32(vminq_s32(cr, vdupq_n_s32(255)), vdupq_n_s32(0));
			vst1_s16(cbt, vmovn_s32(cb));
			vst1_s16(crt, vmovn_s32(cr));
			for (int i = 0; i < 4; i++) {
				uint32_t at = 2 * (x / 2 + (uint32_t)half * 4 + (uint32_t)i);

				uv[at] = (uint8_t)cbt[i];
				uv[at + 1] = (uint8_t)crt[i];
			}
		}
	}
	for (; x < width; x += 2) {
		uint32_t x1 = x + 1 < width ? x + 1 : x;
		int32_t R = rgb0[3 * x] + rgb0[3 * x1] + rgb1[3 * x] + rgb1[3 * x1];
		int32_t G = rgb0[3 * x + 1] + rgb0[3 * x1 + 1] + rgb1[3 * x + 1] + rgb1[3 * x1 + 1];
		int32_t B = rgb0[3 * x + 2] + rgb0[3 * x1 + 2] + rgb1[3 * x + 2] + rgb1[3 * x1 + 2];
		int32_t cb = (k[3] * R + k[4] * G + k[5] * B + (128 << 18) + (1 << 17) - 1) >> 18;
		int32_t cr = (k[6] * R + k[7] * G + k[8] * B + (128 << 18) + (1 << 17) - 1) >> 18;

		uv[x] = (uint8_t)(cb < 0 ? 0 : cb > 255 ? 255 : cb);
		uv[x + 1] = (uint8_t)(cr < 0 ? 0 : cr > 255 ? 255 : cr);
	}
}
#endif

static void
nv12_pair(const uint8_t *rgb0, const uint8_t *rgb1, uint32_t width, uint8_t *y0, uint8_t *y1, uint8_t *uv, bool video_range,
    bool neon)
{
	const int32_t *k = video_range ? bt601_video : bt601;
	int32_t oy = (video_range ? 16 << 16 : 0) + (1 << 15);

#if ISP_HAVE_NEON
	if (neon) {
		if (y0 != NULL) {
			y_row_neon(rgb0, y0, width, oy);
		}
		if (y1 != NULL) {
			y_row_neon(rgb1, y1, width, oy);
		}
		uv_row_neon(rgb0, rgb1, width, k, uv);
		return;
	}
#else
	(void)neon;
#endif
	for (int l = 0; l < 2; l++) {
		const uint8_t *p = l ? rgb1 : rgb0;
		uint8_t *out = l ? y1 : y0;

		for (uint32_t x = 0; out != NULL && x < width; x++, p += 3) {
			out[x] = (uint8_t)((k[0] * p[0] + k[1] * p[1] + k[2] * p[2] + oy) >> 16);
		}
	}
	for (uint32_t x = 0; x < width; x += 2) {
		uint32_t x1 = x + 1 < width ? x + 1 : x;
		int32_t R = rgb0[3 * x] + rgb0[3 * x1] + rgb1[3 * x] + rgb1[3 * x1];
		int32_t G = rgb0[3 * x + 1] + rgb0[3 * x1 + 1] + rgb1[3 * x + 1] + rgb1[3 * x1 + 1];
		int32_t B = rgb0[3 * x + 2] + rgb0[3 * x1 + 2] + rgb1[3 * x + 2] + rgb1[3 * x1 + 2];
		/*
		 * (the sums are four pixels': 18 bits off, with 128 added and just under half a step to round;
		 * a tie goes down, so that chroma's -127.5, a full colour's, comes out 0 as its +127.5 does 255)
		 */
		int32_t cb = (k[3] * R + k[4] * G + k[5] * B + (128 << 18) + (1 << 17) - 1) >> 18;
		int32_t cr = (k[6] * R + k[7] * G + k[8] * B + (128 << 18) + (1 << 17) - 1) >> 18;

		uv[x] = (uint8_t)(cb < 0 ? 0 : cb > 255 ? 255 : cb);
		uv[x + 1] = (uint8_t)(cr < 0 ? 0 : cr > 255 ? 255 : cr);
	}
}

/* one pixel of the preview's unsharp mask (the scalar loop's arithmetic, and its +-24 halo limit) */
static inline uint8_t
sharpened_pixel(int prev, int cur, int next, float amount)
{
	int blur = (prev + 2 * cur + next + 2) >> 2, delta = cur - blur;

	if (delta > 2) {
		delta -= 2;
	} else if (delta < -2) {
		delta += 2;
	} else {
		return (uint8_t)cur;
	}
	if (delta != 0) {
		int add = (int)(delta * amount + (delta > 0 ? 0.5f : -0.5f));

		add = add > 24 ? 24 : add < -24 ? -24 : add;
		cur += add;
		cur = cur < 0 ? 0 : cur > 255 ? 255 : cur;
	}
	return (uint8_t)cur;
}

/*
 * The preview's sharpening (spec L: only this of the look, at 0.3): an unsharp mask of radius 1 across the
 * line, on the Y that is already made. Down the line too it would keep two more lines of the picture and
 * cost what the preview cannot: the camera's frames are already down to 6-11 of 15-30 a second.
 * The middle of the line in NEON (eight pixels at a time, the same arithmetic); its two ends, whose
 * neighbours are themselves, one at a time.
 */
#if ISP_HAVE_NEON
/* the middle of the line, x from 1 to width - 2: the ends, whose neighbours are themselves, are the caller's */
static void
preview_sharpen_mid_neon(uint8_t *line, uint32_t width, float amount)
{
	int16x8_t two = vdupq_n_s16(2), zero = vdupq_n_s16(0);
	uint8_t src[8192];
	uint32_t x = 1;

	/* (the line as it was: the block a pixel is in has already written its left neighbour) */
	memcpy(src, line, width);
	for (; x + 8 <= width - 1; x += 8) {
		uint8x8_t prev = vld1_u8(src + x - 1), cur = vld1_u8(src + x), next = vld1_u8(src + x + 1);
		uint16x8_t sum = vaddq_u16(vaddq_u16(vmovl_u8(prev), vshlq_n_u16(vmovl_u8(cur), 1)), vmovl_u8(next));
		int16x8_t d = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(cur)),
		    vreinterpretq_s16_u16(vshrq_n_u16(vaddq_u16(sum, vdupq_n_u16(2)), 2)));
		int16x8_t t = vbslq_s16(vcgtq_s16(d, two), vsubq_s16(d, two),
		    vbslq_s16(vcltq_s16(d, vnegq_s16(two)), vaddq_s16(d, two), zero));
		int16x8_t add;

		{
			float32x4_t f0 = vcvtq_f32_s32(vmovl_s16(vget_low_s16(t)));
			float32x4_t f1 = vcvtq_f32_s32(vmovl_s16(vget_high_s16(t)));
			float32x4_t a0 = vmulq_n_f32(f0, amount), a1 = vmulq_n_f32(f1, amount);
			float32x4_t h = vdupq_n_f32(0.5f), mh = vdupq_n_f32(-0.5f), zero_f = vdupq_n_f32(0);
			int32x4_t i0, i1;

			a0 = vaddq_f32(a0, vbslq_f32(vcgtq_f32(f0, zero_f), h, vbslq_f32(vcltq_f32(f0, zero_f), mh, zero_f)));
			a1 = vaddq_f32(a1, vbslq_f32(vcgtq_f32(f1, zero_f), h, vbslq_f32(vcltq_f32(f1, zero_f), mh, zero_f)));
			i0 = vcvtq_s32_f32(a0);
			i1 = vcvtq_s32_f32(a1);
			i0 = vmaxq_s32(vminq_s32(i0, vdupq_n_s32(24)), vdupq_n_s32(-24));
			i1 = vmaxq_s32(vminq_s32(i1, vdupq_n_s32(24)), vdupq_n_s32(-24));
			add = vcombine_s16(vmovn_s32(i0), vmovn_s32(i1));
		}
		{
			int16x8_t out = vaddq_s16(vreinterpretq_s16_u16(vmovl_u8(cur)), add);

			out = vmaxq_s16(vminq_s16(out, vdupq_n_s16(255)), zero);
			vst1_u8(line + x, vmovn_u16(vreinterpretq_u16_s16(out)));
		}
	}
	for (; x + 1 < width; x++) {
		line[x] = sharpened_pixel(src[x - 1], src[x], src[x + 1], amount);
	}
}
#endif

static void
preview_sharpen(uint8_t *line, uint32_t width, float amount, bool neon)
{
	int prev;

	if (width < 3) {
		return;
	}
#if ISP_HAVE_NEON
	if (neon && width >= 10) {
		uint8_t first = line[0], first_next = line[1], last = line[width - 1], last_prev = line[width - 2];

		preview_sharpen_mid_neon(line, width, amount);
		line[0] = sharpened_pixel(first, first, first_next, amount);
		/* (the scalar loop's last pixel reads its next from the line as the pixel before it left it) */
		line[width - 1] = sharpened_pixel(last_prev, last, line[width - 2], amount);
		return;
	}
#else
	(void)neon;
#endif
	prev = line[0];
	for (uint32_t x = 0; x < width; x++) {
		int cur = line[x], next = line[x + 1 < width ? x + 1 : x - 1];

		line[x] = sharpened_pixel(prev, cur, next, amount);
		prev = cur;
	}
}

void
isp_render_nv12(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row, bool video_range)
{
	uint8_t line[2][3 * 8192];

	if (width > 8192) {
		return;
	}
	for (uint32_t row = first_row & ~1u; row < end_row && row < height; row += 2) {
		bool second = row + 1 < height;

		render_line(isp, f, raw, width, height, row, line[0]);
		render_line(isp, f, raw, width, height, second ? row + 1 : row, line[1]);
		nv12_pair(line[0], line[1], width, y + (size_t)row * y_stride, second ? y + (size_t)(row + 1) * y_stride : NULL,
		    uv + (size_t)(row / 2) * uv_stride, video_range, isp->fast.neon);
		if (isp->look.preview_sharp > 0) {
			preview_sharpen(y + (size_t)row * y_stride, width, isp->look.preview_sharp, isp->fast.neon);
			if (second) {
				preview_sharpen(y + (size_t)(row + 1) * y_stride, width, isp->look.preview_sharp, isp->fast.neon);
			}
		}
	}
}

/* ---- the preview at half resolution --------------------------------------------------------------------- */

/*
 * One row of the cell picture: the 2x2 cell at cx as 8-bit R, G, B -- the frame demosaiced once per cell
 * instead of once per pixel, with the lens shading, the white balance, the matrix and the curve as
 * render_line() has them at the cell's place. cell RGB of a cell is what render_line() makes of a pixel
 * that falls on it, so at a picture the cells' own size this is exactly the old path.
 */
static void
cell_rgb_row(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint32_t cy, uint32_t x0,
    uint32_t cw, int r, int b, const struct pipe *p, const uint8_t *lut, uint8_t *out)
{
	uint32_t cells_w = f->width / 2, cells_h = f->height / 2;
	float v = cells_h > 1 ? (float)cy / (cells_h - 1) : 0;
	float gains[3] = { 1, 1, 1 };

	for (uint32_t j = 0; j < cw; j++) {
		uint32_t cx = x0 + j;
		int v4[4], g = 0;

		cell(raw + (size_t)cy * 2 * f->stride, f->stride, cx, (int)f->black, v4);
		for (int k = 0; k < 4; k++) {
			g += k != r && k != b ? v4[k] : 0;
		}
		if (isp->lsc.on) {
			lsc_at(isp, cells_w > 1 ? (float)cx / (cells_w - 1) : 0, v, gains);
		}
		pixel(isp, p, lut, v4[r] * gains[0], g * 0.5f * gains[1], v4[b] * gains[2], out + 3 * j, j, cy);
	}
}

#define HALF_ROWS       3               /* (the cell rows the picture's own row pair needs, and the next pair's) */

/* this thread's: the cell rows the piece is on, and the columns' places in them */
struct half_preview {
	uint8_t         *row[HALF_ROWS];        /* 3 * cw: a row of the cell picture */
	int32_t         row_at[HALF_ROWS];      /* which cell row each is (-1: not made yet) */
	uint8_t         *vrow[2];               /* 3 * cw: the two rows blended down the picture */
	uint16_t        *at;                    /* per column: the cell it starts at */
	uint16_t        *w;                     /* and the weight, 0 to 256, of the next */
	uint32_t        have_cw, have_w;
};
static __thread struct half_preview half;

static bool
half_alloc(uint32_t width, uint32_t cw)
{
	struct half_preview *h = &half;

	if (cw > h->have_cw) {
		for (int i = 0; i < HALF_ROWS; i++) {
			free(h->row[i]);
			h->row[i] = malloc(3 * (size_t)cw);
			h->row_at[i] = -1;
		}
		for (int i = 0; i < 2; i++) {
			free(h->vrow[i]);
			h->vrow[i] = malloc(3 * (size_t)cw);
		}
		h->have_cw = cw;
	}
	if (width > h->have_w) {
		free(h->at);
		free(h->w);
		h->at = malloc(sizeof(uint16_t) * width);
		h->w = malloc(sizeof(uint16_t) * width);
		h->have_w = width;
	}
	for (int i = 0; i < HALF_ROWS; i++) {
		if (h->row[i] == NULL) {
			return false;
		}
	}
	return h->vrow[0] != NULL && h->vrow[1] != NULL && h->at != NULL && h->w != NULL;
}

/* the cell row cy, made when this piece has not made it already */
static const uint8_t *
half_cell_row(struct half_preview *h, const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw,
    uint32_t cy, uint32_t x0, uint32_t cw, int r, int b, const struct pipe *p, const uint8_t *lut)
{
	uint32_t slot = cy % HALF_ROWS;

	if (h->row_at[slot] != (int32_t)cy) {
		cell_rgb_row(isp, f, raw, cy, x0, cw, r, b, p, lut, h->row[slot]);
		h->row_at[slot] = (int32_t)cy;
	}
	return h->row[slot];
}

/* a row of the cell picture down into one of the picture's: out = (top * (256 - w) + bottom * w + 128) >> 8 */
static void
half_blend_down(const uint8_t *top, const uint8_t *bottom, uint32_t w, uint32_t bytes, uint8_t *out)
{
	uint32_t i;

	if (w == 0) {
		memcpy(out, top, bytes);
		return;
	}
	if (w == 256) {
		memcpy(out, bottom, bytes);
		return;
	}
	for (i = 0; i < bytes; i++) {
		out[i] = (uint8_t)((top[i] * (256 - w) + bottom[i] * w + 128) >> 8);
	}
}

/* and across it into the picture's own RGB: each column between the two cells at[x] and at[x] + 1 */
static void
half_blend_across(const uint8_t *in, const uint16_t *at, const uint16_t *w, uint32_t width, uint32_t cw, bool turned,
    uint8_t *rgb)
{
	for (uint32_t x = 0; x < width; x++) {
		uint32_t sx = turned ? width - 1 - x : x, c = at[sx], i = 3 * c, j = c + 1 < cw ? i + 3 : i;
		uint32_t t = w[sx], s = 256 - t;
		uint8_t *px = rgb + 3 * x;

		px[0] = (uint8_t)((in[i] * s + in[j] * t + 128) >> 8);
		px[1] = (uint8_t)((in[i + 1] * s + in[j + 1] * t + 128) >> 8);
		px[2] = (uint8_t)((in[i + 2] * s + in[j + 2] * t + 128) >> 8);
	}
}

void
isp_render_nv12_half(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row, bool video_range)
{
	uint8_t line[2][3 * 8192];
	uint32_t x0, y0, cw, ch, xs, xe, n, cells_w = f->width / 2, cells_h = f->height / 2;
	int r, b;
	struct pipe p;
	struct half_preview *h = &half;
	const uint8_t *lut = isp->gamma;

	if (!isp->fast.preview_half || width > 8192) {
		isp_render_nv12(isp, f, raw, y, y_stride, uv, uv_stride, width, height, first_row, end_row, video_range);
		return;
	}
	if (width == 0 || height == 0 || end_row <= (first_row & ~1u)) {
		return;
	}
	crop(isp, f, width, height, &x0, &y0, &cw, &ch);
	/*
	 * The cells the picture is between: the crop's, and one either side, because the first and last
	 * pixels of the picture are half a cell outside it (render_line()'s sampling, kept), and at a zoom
	 * that is a cell of the frame's outside the crop.
	 */
	xs = x0 > 0 ? x0 - 1 : 0;
	xe = x0 + cw < cells_w ? x0 + cw : cells_w - 1;
	n = xe >= xs ? xe - xs + 1 : 0;
	/* f42_02_preview_half_guard: explicit isp->fast.preview_half + bounds guard before fast downscale */
	if (isp->fast.preview_half && (cw >= width || ch >= height) && width <= 4096 &&
	    f->width >= 4u && f->height >= 4u && raw != NULL && y != NULL && uv != NULL &&
	    isp->fast.neon && vayu_f41_fast_preview_enabled()) {
		struct vayu_f41_preview_params fp;
		memset(&fp, 0, sizeof(fp));
		fp.src_w = f->width;
		fp.src_h = f->height;
		fp.src_stride = f->stride;
		fp.bayer = f->bayer;
		fp.black = f->black;
		memcpy(fp.ccm, isp->ccm, sizeof(fp.ccm));
		memcpy(fp.wb, isp->wb, sizeof(fp.wb));
		fp.digital = isp->digital;
		fp.zoom = isp->zoom;
		fp.turned = isp->turned;
		fp.video_range = video_range;
		fp.lsc_on = isp->lsc.on;
		fp.lsc_w = LSC_W;
		fp.lsc_h = LSC_H;
		fp.lsc_r = &isp->lsc.gain[0][0][0];
		fp.lsc_g = &isp->lsc.gain[1][0][0];
		fp.lsc_b = &isp->lsc.gain[2][0][0];
		fp.gamma = lut;
		if (vayu_f41_preview_downscale_nv12(&fp, raw, y, y_stride, uv, uv_stride,
		    width, height, first_row, end_row)) {
			if (isp->look.preview_sharp > 0) {
				for (uint32_t srow = first_row & ~1u; srow < end_row && srow < height; srow++) {
					preview_sharpen(y + (size_t)srow * y_stride, width, isp->look.preview_sharp, isp->fast.neon);
				}
			}
			return;
		}
	}
	/* a picture no bigger than the cell one has nothing to gain (and is the old path's, exactly) */
	if (cw < 2 || ch < 2 || cw >= width || ch >= height || n < 2 || !half_alloc(width, n)) {
		isp_render_nv12(isp, f, raw, y, y_stride, uv, uv_stride, width, height, first_row, end_row, video_range);
		return;
	}
	cell_places(f->bayer, &r, &b);
	pipe_init(isp, &p, false);
	/* the columns' cell and weight, the same for every row */
	for (uint32_t x = 0; x < width; x++) {
		float fx = x0 + (x + 0.5f) * cw / width - 0.5f, t;
		int c0 = (int)fx;

		t = fx - c0;
		if (c0 < (int)xs) {
			c0 = (int)xs;
			t = 0;
		}
		if (c0 > (int)xe) {
			c0 = (int)xe;
			t = 0;
		}
		h->at[x] = (uint16_t)(c0 - (int)xs);
		h->w[x] = (uint16_t)(t <= 0 ? 0 : t >= 1 ? 256 : (int)(t * 256 + 0.5f));
	}
	for (int i = 0; i < HALF_ROWS; i++) {
		h->row_at[i] = -1;      /* (the buffers are the last picture's) */
	}
	for (uint32_t row = first_row & ~1u; row < end_row && row < height; row += 2) {
		bool second = row + 1 < height;

		for (int k = 0; k < 2; k++) {
			uint32_t out_row = k && !second ? row : row + k;
			uint32_t at = isp->turned ? height - 1 - out_row : out_row;
			float fy = y0 + (at + 0.5f) * ch / height - 0.5f, t;
			int c0 = (int)fy;
			uint32_t cy0, cy1, wv;
			const uint8_t *a, *below;

			t = fy - c0;
			if (c0 < 0) {
				c0 = 0;
				t = 0;
			}
			if (c0 > (int)cells_h - 1) {
				c0 = (int)cells_h - 1;
				t = 0;
			}
			cy0 = (uint32_t)c0;
			cy1 = cy0 + 1 > cells_h - 1 ? cells_h - 1 : cy0 + 1;
			wv = t <= 0 ? 0 : t >= 1 ? 256 : (uint32_t)(t * 256 + 0.5f);
			a = half_cell_row(h, isp, f, raw, cy0, xs, n, r, b, &p, lut);
			below = half_cell_row(h, isp, f, raw, cy1, xs, n, r, b, &p, lut);
			half_blend_down(a, below, wv, 3 * n, h->vrow[k]);
			half_blend_across(h->vrow[k], h->at, h->w, width, n, isp->turned, line[k]);
		}
		nv12_pair(line[0], line[1], width, y + (size_t)row * y_stride, second ? y + (size_t)(row + 1) * y_stride : NULL,
		    uv + (size_t)(row / 2) * uv_stride, video_range, isp->fast.neon);
		if (isp->look.preview_sharp > 0) {
			preview_sharpen(y + (size_t)row * y_stride, width, isp->look.preview_sharp, isp->fast.neon);
			if (second) {
				preview_sharpen(y + (size_t)(row + 1) * y_stride, width, isp->look.preview_sharp, isp->fast.neon);
			}
		}
	}
}

void
isp_render_bgra(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *out, size_t stride,
    uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row)
{
	uint8_t line[3 * 8192];

	if (width > 8192) {
		return;
	}
	for (uint32_t row = first_row; row < end_row && row < height; row++) {
		uint8_t *o = out + (size_t)row * stride;

		render_line(isp, f, raw, width, height, row, line);
		for (uint32_t x = 0; x < width; x++) {
			o[4 * x] = line[3 * x + 2];
			o[4 * x + 1] = line[3 * x + 1];
			o[4 * x + 2] = line[3 * x];
			o[4 * x + 3] = 255;
		}
	}
}

/* ---- every pixel: bilinear demosaic -------------------------------------------------------------------- */

/* the colour of each site of a 2x2 cell (0 R, 1 G, 2 B), position y * 2 + x */
static void
cfa(uint32_t bayer, int colour[4])
{
	int r, b;

	cell_places(bayer, &r, &b);
	for (int i = 0; i < 4; i++) {
		colour[i] = i == r ? 0 : i == b ? 2 : 1;
	}
}

/* line y of the frame as values above black (y clamped into the frame) */
static void
unpack_line_s(const struct hakios_camera_frame *f, const uint8_t *raw, int y, int *out, bool keep_signed)
{
	y = y < 0 ? 0 : y >= (int)f->height ? (int)f->height - 1 : y;
	const uint8_t *line = raw + (size_t)y * f->stride;

	for (uint32_t x = 0; x + 3 < f->width + 3 && x < f->width; x += 4) {
		const uint8_t *g = line + (x >> 2) * 5;

		for (int i = 0; i < 4 && x + i < f->width; i++) {
			int v = (g[i] << 2 | (g[4] >> (i * 2) & 3)) - (int)f->black;

			out[x + i] = (keep_signed || v >= 0) ? v : 0;
		}
	}
}

static float *
full_line_scratch(uint32_t width)
{
	static __thread float *buf;
	static __thread uint32_t have;

	if (width > have) {
		free(buf);
		buf = malloc(3 * sizeof(float) * width);
		have = buf != NULL ? width : 0;
	}
	return buf;
}

/* Exact ICASSP 2004 Malvar-He-Cutler 5x5 demosaic kernels (all four sums verified == 16) */
#define MHC_SUM_GREEN   (8 + 4 * 4 - 2 * 4)
#define MHC_SUM_ACROSS  (10 + 8 * 2 - 2 * 4 - 2 * 2 + 1 * 2)
#define MHC_SUM_VERT    (10 + 8 * 2 - 2 * 4 - 2 * 2 + 1 * 2)
#define MHC_SUM_OPP     (12 + 4 * 4 - 3 * 4)
_Static_assert(MHC_SUM_GREEN == 16 && MHC_SUM_ACROSS == 16 && MHC_SUM_VERT == 16 && MHC_SUM_OPP == 16, "MHC kernel sum != 16");

static inline int
mhc_round4(int v)
{
	return v >= 0 ? (v + 8) >> 4 : -((-v + 8) >> 4);
}

static void
full_line_linear(const struct isp *isp, const struct hakios_camera_frame *f, const int *const l[5], uint32_t y,
    const int colour[4], const float chan[3], float *out)
{
	int w = (int)f->width;
	float v_pos = f->height > 1 ? (float)y / (f->height - 1) : 0, gains[3] = { 1, 1, 1 };

	if (isp->mhc) {
		int row = (int)(y & 1);
		const int *a = l[0], *b = l[1], *c = l[2], *d = l[3], *e = l[4];

		for (int x = 0; x < w; x++) {
			int xm2 = x > 1 ? x - 2 : 0, xm1 = x > 0 ? x - 1 : 0;
			int xp1 = x + 1 < w ? x + 1 : w - 1, xp2 = x + 2 < w ? x + 2 : w - 1;
			int own = colour[row * 2 + (x & 1)], v[3];

			if (own == 1) {
				int across = colour[row * 2 + ((x & 1) ^ 1)], vert = 2 - across;
				int diag_g = b[xm1] + b[xp1] + d[xm1] + d[xp1];

				v[1] = c[x];
				v[across] = mhc_round4(10 * c[x] + 8 * (c[xm1] + c[xp1]) - 2 * diag_g - 2 * (c[xm2] + c[xp2]) + (a[x] + e[x]));
				v[vert]   = mhc_round4(10 * c[x] + 8 * (b[x] + d[x]) - 2 * diag_g - 2 * (a[x] + e[x]) + (c[xm2] + c[xp2]));
			} else {
				v[own] = c[x];
				v[1] = mhc_round4(8 * c[x] + 4 * (b[x] + d[x] + c[xm1] + c[xp1]) - 2 * (a[x] + e[x] + c[xm2] + c[xp2]));
				v[own == 0 ? 2 : 0] = mhc_round4(12 * c[x] + 4 * (b[xm1] + b[xp1] + d[xm1] + d[xp1]) -
				    3 * (a[x] + e[x] + c[xm2] + c[xp2]));
			}
			if (isp->lsc.on) {
				lsc_at(isp, w > 1 ? (float)x / (w - 1) : 0, v_pos, gains);
			}
			out[3 * x]     = (float)(v[0] < 0 ? 0 : v[0]) * gains[0] * chan[0];
			out[3 * x + 1] = (float)(v[1] < 0 ? 0 : v[1]) * gains[1] * chan[1];
			out[3 * x + 2] = (float)(v[2] < 0 ? 0 : v[2]) * gains[2] * chan[2];
		}
		return;
	}

	int col[3][2];
	for (int dy = 0; dy < 3; dy++) {
		int yy = (int)y + dy - 1;
		yy = yy < 0 ? 0 : yy >= (int)f->height ? (int)f->height - 1 : yy;
		col[dy][0] = colour[(yy & 1) * 2 + 0];
		col[dy][1] = colour[(yy & 1) * 2 + 1];
	}
	for (int x = 0; x < w; x++) {
		int xm = x > 0 ? x - 1 : 0, xp = x + 1 < w ? x + 1 : w - 1;
		int e = x & 1, em = xm & 1, ep = xp & 1, own = col[1][e];
		int sum[3] = { 0, 0, 0 }, n[3] = { 0, 0, 0 };
		float val[3];

		for (int dy = 0; dy < 3; dy++) {
			const int *line = l[dy + 1];
			int c0 = col[dy][em], c1 = col[dy][e], c2 = col[dy][ep];

			if (c0 != own) { sum[c0] += line[xm]; n[c0]++; }
			if (c1 != own) { sum[c1] += line[x];  n[c1]++; }
			if (c2 != own) { sum[c2] += line[xp]; n[c2]++; }
		}
		for (int c = 0; c < 3; c++) {
			val[c] = n[c] ? (float)sum[c] / (float)n[c] : 0;
		}
		val[own] = (float)l[2][x];
		if (isp->lsc.on) {
			lsc_at(isp, w > 1 ? (float)x / (w - 1) : 0, v_pos, gains);
		}
		out[3 * x]     = (val[0] < 0 ? 0 : val[0]) * gains[0] * chan[0];
		out[3 * x + 1] = (val[1] < 0 ? 0 : val[1]) * gains[1] * chan[1];
		out[3 * x + 2] = (val[2] < 0 ? 0 : val[2]) * gains[2] * chan[2];
	}
}

static void
full_line(const struct isp *isp, const struct hakios_camera_frame *f, const int *const l[5], uint32_t y, const int colour[4],
    const struct pipe *p, const uint8_t *lut, uint8_t *rgb)
{
	static const float one[3] = { 1, 1, 1 };
	float *lin = full_line_scratch(f->width);

	if (lin == NULL) {
		memset(rgb, 0, 3 * (size_t)f->width);
		return;
	}
	full_line_linear(isp, f, l, y, colour, one, lin);
	for (uint32_t x = 0; x < f->width; x++) {
		pixel(isp, p, lut, lin[3 * x], lin[3 * x + 1], lin[3 * x + 2], rgb + 3 * x, x, y);
	}
}

void
isp_render_full_nv12(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t first_row, uint32_t end_row, bool video_range)
{
	uint32_t width = f->width;
	int colour[4];
	struct pipe p;
	static __thread int *lines[6];
	static __thread uint8_t *rgb[2];
	static __thread uint32_t have;

	if (width > have) {
		for (int i = 0; i < 6; i++) {
			free(lines[i]);
			lines[i] = malloc(sizeof(int) * width);
		}
		for (int i = 0; i < 2; i++) {
			free(rgb[i]);
			rgb[i] = malloc(3 * (size_t)width);
		}
		have = width;
	}
	cfa(f->bayer, colour);
	pipe_init(isp, &p, false);
	for (uint32_t row = first_row & ~1u; row < end_row && row < f->height; row += 2) {
		for (int i = 0; i < 6; i++) {
			unpack_line_s(f, raw, (int)row - 2 + i, lines[i], isp->signed_black);
		}
		const int *const above[5] = { lines[0], lines[1], lines[2], lines[3], lines[4] };
		const int *const below[5] = { lines[1], lines[2], lines[3], lines[4], lines[5] };
		bool second = row + 1 < f->height;

		full_line(isp, f, above, row, colour, &p, isp->gamma, rgb[0]);
		full_line(isp, f, below, second ? row + 1 : row, colour, &p, isp->gamma, rgb[1]);
		nv12_pair(rgb[0], rgb[1], width, y + (size_t)row * y_stride, second ? y + (size_t)(row + 1) * y_stride : NULL,
		    uv + (size_t)(row / 2) * uv_stride, video_range, isp->fast.neon);
	}
}

static void
mhc_line(const struct isp *isp, const struct hakios_camera_frame *f, const int32_t *rgb, uint32_t row,
    const struct pipe *p, const uint8_t *lut, uint8_t *out)
{
	uint32_t w = f->width;
	float v_pos = f->height > 1 ? (float)row / (float)(f->height - 1) : 0;
	float gains[3] = { 1, 1, 1 };

	for (uint32_t x = 0; x < w; x++) {
		const int32_t *v = rgb + 3 * x;
		int32_t c0 = v[0] < 0 ? 0 : v[0];
		int32_t c1 = v[1] < 0 ? 0 : v[1];
		int32_t c2 = v[2] < 0 ? 0 : v[2];

		if (isp->lsc.on) {
			lsc_at(isp, w > 1 ? (float)x / (float)(w - 1) : 0, v_pos, gains);
		}
		pixel(isp, p, lut, (float)c0 * gains[0], (float)c1 * gains[1], (float)c2 * gains[2],
		    out + 3 * x, x, row);
	}
}

static void
demosaic_row(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint32_t row, const int colour[4],
    const struct pipe *p, const uint8_t *lut, int *const l[5], uint8_t *rgb)
{
	static __thread int32_t *mhc_rgb;
	static __thread uint32_t mhc_have;

	if (isp->mhc_still || isp->merge_plane != NULL) {
		if (f->width > mhc_have) {
			int32_t *q = realloc(mhc_rgb, 3 * sizeof(int32_t) * f->width);
			if (q != NULL) {
				mhc_rgb = q;
				mhc_have = f->width;
			}
		}
		if (mhc_rgb != NULL && f->format == 1) {
			if (isp->merge_plane != NULL && isp->merge_w == f->width && isp->merge_h == f->height) {
				debayer_mhc_plane(f, isp->merge_plane, row, mhc_rgb);
			} else {
				debayer_mhc_neon(f, raw, row, mhc_rgb);
			}
			mhc_line(isp, f, mhc_rgb, row, p, lut, rgb);
			return;
		}
	}
	for (int i = 0; i < 5; i++) {
		unpack_line_s(f, raw, (int)row - 2 + i, l[i], isp->signed_black);
	}
	full_line(isp, f, (const int *const *)l, row, colour, p, lut, rgb);
}

/* ---- the stills' look ----------------------------------------------------------------------------------- */

/*
 * Noise reduction (1), sharpening (2), local contrast (3), vibrance (4) and the highlight roll-off (5) of
 * spec L, all but the roll-off on the photograph's Y: the roll-off is in gamma_still. The rows come in
 * pairs from the demosaic below; they are kept in a small ring of LOOK_ROWS so that the 5x5's and the
 * sharpening's 3x3 have their neighbours. A piece of the picture (the render is done in pieces) clamps
 * at its own ends for those: two rows of the same scene at most, where a piece meets the next.
 */
#define LOOK_ROWS       12              /* (5 rows for the 5x5's, 3 for the sharpening, 7 for the beauty's skin, and the lag) */
#define LOOK_LCON_W     33              /* (the local contrast's box: 1/32 of the width, 33 points across) */
#define LOOK_LCON_H     25
#define LOOK_THRESHOLD  3.5f            /* f15x: 2.5 sharpened shadow grain */
#define LOOK_HALO       14              /* f15x: tighter radius-1 halo clamp */
#define LOOK_HALO_SLACK 2               /* (cam_beauty=1: how far past its neighbourhood's range the sharpening may go) */
/*
 * The beauty stages of the stills (cam_beauty=1). LOOK_SKIN_R: the radius of the skin smoothing's
 * bilateral, 7x7 codes of Y around each pixel; LOOK_SKIN_STEP: how much of the picture (1 in this many
 * rows) the skin look is for -- the stage skips a row none of whose half-resolution pixels is skin.
 */
#define LOOK_SKIN_R     3
#define LOOK_CW_STEP    256             /* (the chroma bilateral's weights, of 256: the range's ramp and the largest sum) */

#define LOOK_T_NR       0
#define LOOK_T_SHARPEN  1
#define LOOK_T_LCON     2
#define LOOK_T_CONV     3
#define LOOK_T_SKIN     4
#define LOOK_T_BUCKETS  5
#define LOOK_MAX_THREADS 16

static unsigned long long look_ns[LOOK_MAX_THREADS][LOOK_T_BUCKETS];
static int look_ns_used;

static inline unsigned long long
now_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (unsigned long long)t.tv_sec * 1000000000ull + (unsigned long long)t.tv_nsec;
}

static inline unsigned
look_slot_thread(void)
{
	static __thread unsigned slot = LOOK_MAX_THREADS;
	if (slot == LOOK_MAX_THREADS) {
		int n = __sync_fetch_and_add(&look_ns_used, 1);
		slot = (unsigned)(n < LOOK_MAX_THREADS ? n : LOOK_MAX_THREADS - 1);
	}
	return slot;
}

static inline void
look_add(unsigned i, unsigned long long ns)
{
	look_ns[look_slot_thread()][i] += ns;
}

void
isp_take_still_timing(struct isp_still_timing *timing)
{
	unsigned long long sum[LOOK_T_BUCKETS] = { 0 };
	unsigned active = 0;

	for (int t = 0; t < LOOK_MAX_THREADS; t++) {
		bool used = false;
		for (int b = 0; b < LOOK_T_BUCKETS; b++) {
			if (look_ns[t][b] != 0) used = true;
			sum[b] += look_ns[t][b];
			look_ns[t][b] = 0;
		}
		if (used) active++;
	}
	timing->nr_ms = (double)sum[LOOK_T_NR] / 1e6;
	timing->sharpen_ms = (double)sum[LOOK_T_SHARPEN] / 1e6;
	timing->lcon_ms = (double)sum[LOOK_T_LCON] / 1e6;
	timing->conv_ms = (double)sum[LOOK_T_CONV] / 1e6;
	timing->skin_ms = (double)sum[LOOK_T_SKIN] / 1e6;
	timing->threads = active;
}

/* the rows the look works on, this thread's (the pieces run on several at once) */
struct look_rows {
	uint8_t         *luma[LOOK_ROWS];       /* the row's Y, as the picture has it */
	uint8_t         *h[LOOK_ROWS];          /* and after the noise reduction's 1-D pass across it */
	uint8_t         *nr[LOOK_ROWS];         /* and after the noise reduction, the sharpening's input */
	uint8_t         *skin[LOOK_ROWS];       /* and after the beauty's skin smoothing (cam_beauty=1) */
	int16_t         *cb[LOOK_ROWS], *cr[LOOK_ROWS];        /* chroma rows, 5 across summed */
	uint8_t         *cbraw[LOOK_ROWS], *crraw[LOOK_ROWS];  /* the same rows unsmoothed, for the chroma bilateral */
	uint8_t         *mask[LOOK_ROWS];       /* and the skin mask of each, at half resolution */
	uint8_t         *cbcur, *crcur;         /* one chroma row before the box */
	uint8_t         *cbout, *crout;         /* one chroma row after the beauty's 5x5, before the vibrance */
	float           sy[LOOK_ROWS];          /* the sensor line each row is from (the local contrast's map) */
	uint32_t        *u_q;                   /* precomputed (x0 << 9) | tx for integer local contrast */
	uint32_t        have_w, have_cw;        /* (the sizes of the rows every picture needs) */
	uint32_t        have_bw, have_bcw;      /* and of those only the beauty's stages need (cam_beauty=1) */
};
static __thread struct look_rows look_rows;

static inline uint32_t
look_slot(uint32_t row)
{
	return row % LOOK_ROWS;
}

static inline int
clamp_int(int v, int lo, int hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

static inline uint32_t
clamp_row(int r, uint32_t lo, uint32_t hi)
{
	return (uint32_t)(r < (int)lo ? (int)lo : r > (int)hi ? (int)hi : r);
}

/*
 * The rows the look works on, this thread's: the ones every picture needs, and -- cam_beauty=1, when the
 * caller asks for them -- the skin's and the colour bilateral's, which are another picture's worth of rows
 * and are not paid for when the beauty pipeline is off.
 */
static bool
look_alloc(uint32_t width, bool beauty)
{
	struct look_rows *r = &look_rows;
	uint32_t cw = (width + 1) / 2;

	if (width > r->have_w) {
		for (int i = 0; i < LOOK_ROWS; i++) {
			free(r->luma[i]);
			free(r->h[i]);
			free(r->nr[i]);
			r->luma[i] = malloc(width);
			r->h[i] = malloc(width);
			r->nr[i] = malloc(width);
		}
		free(r->u_q);
		r->u_q = malloc(sizeof(uint32_t) * width);
		r->have_w = width;
	}
	if (cw > r->have_cw) {
		for (int i = 0; i < LOOK_ROWS; i++) {
			free(r->cb[i]);
			free(r->cr[i]);
			free(r->cbraw[i]);
			free(r->crraw[i]);
			r->cb[i] = malloc(sizeof(int16_t) * cw);
			r->cr[i] = malloc(sizeof(int16_t) * cw);
			r->cbraw[i] = malloc(cw);
			r->crraw[i] = malloc(cw);
		}
		free(r->cbcur);
		free(r->crcur);
		r->cbcur = malloc(cw);
		r->crcur = malloc(cw);
		r->have_cw = cw;
	}
	if (beauty && width > r->have_bw) {
		bool fits = true;

		for (int i = 0; i < LOOK_ROWS; i++) {
			free(r->skin[i]);
			r->skin[i] = malloc(width);
			fits = fits && r->skin[i] != NULL;
		}
		r->have_bw = fits ? width : 0;
	}
	if (beauty && cw > r->have_bcw) {
		bool fits = true;

		for (int i = 0; i < LOOK_ROWS; i++) {
			free(r->mask[i]);
			r->mask[i] = malloc(cw);
			fits = fits && r->mask[i] != NULL;
		}
		free(r->cbout);
		free(r->crout);
		r->cbout = malloc(cw);
		r->crout = malloc(cw);
		fits = fits && r->cbout != NULL && r->crout != NULL;
		r->have_bcw = fits ? cw : 0;
	}
	for (int i = 0; i < LOOK_ROWS; i++) {
		if (r->luma[i] == NULL || r->h[i] == NULL || r->nr[i] == NULL || r->cb[i] == NULL || r->cr[i] == NULL || r->cbraw[i] == NULL || r->crraw[i] == NULL) {
			return false;
		}
		if (beauty && (r->skin[i] == NULL || r->cbraw[i] == NULL || r->crraw[i] == NULL || r->mask[i] == NULL)) {
			return false;
		}
	}
	if (r->cbcur == NULL || r->crcur == NULL || r->u_q == NULL) {
		return false;
	}
	return !beauty || (r->cbout != NULL && r->crout != NULL);
}

/* the row's Y as BT.601 makes it of the 8-bit R, G, B (the same coefficients as nv12_pair's full range) */
static void
look_luma_row(const uint8_t *rgb, uint8_t *out, uint32_t width, bool neon)
{
#if ISP_HAVE_NEON
	if (neon) {
		y_row_neon(rgb, out, width, 1 << 15);
		return;
	}
#else
	(void)neon;
#endif
	for (uint32_t x = 0; x < width; x++, rgb += 3) {
		out[x] = (uint8_t)((19595 * rgb[0] + 38470 * rgb[1] + 7471 * rgb[2] + 32768) >> 16);
	}
}

/* the noise reduction's pass across a row: the mean of the cells around, each weighted by how near its Y is
 * to the middle's (exp(-(dY/sigma)^2), w[] of the 256 differences), so an edge does not go soft */
/*
 * Fast fixed-point reciprocal LUT: (x * look_recip[d] + 32768) >> 16 == round(x / d) for d in 1..1024.
 *
 * Filled once, by pthread_once: look_h_row(), look_chroma_push() and look_uv_row_fast_cnr() are called
 * from the look's own threads (look_slot_thread) and from the render's pieces (dispatch_apply_f) at the
 * same time, and a check-then-fill let two of them write the table while a third was dividing by its
 * halves -- a zero read there is a black pixel, and the barrier only ordered the writer.
 */
#define LOOK_RECIP_N    1024
static uint32_t look_recip[LOOK_RECIP_N + 1];
static int look_recip_ready;
static pthread_once_t look_recip_once = PTHREAD_ONCE_INIT;

static void
look_recip_fill(void)
{
	look_recip[0] = 65536u;
	for (uint32_t d = 1; d <= LOOK_RECIP_N; d++) {
		look_recip[d] = (65536u + (d >> 1)) / d;
	}
	look_recip_ready = 1;
}

static void
look_recip_init(void)
{
	pthread_once(&look_recip_once, look_recip_fill);
}

/* (den of 1..1024: anything else is held to the table's ends rather than run off it, and the product is
 * 64 bits, so a numerator past 2^31 cannot wrap either) */
static inline int
look_sdiv(int num, int den)
{
	int64_t n = num, r;

	if (den < 1) den = 1;
	if (den > LOOK_RECIP_N) den = LOOK_RECIP_N;
	r = (int64_t)look_recip[den];
	return (int)((n >= 0 ? n * r + 32768 : n * r - 32768) >> 16);
}

static void
look_h_row(const uint8_t *in, uint8_t *out, uint32_t width, int radius, const uint16_t *w)
{
	int rad = radius;
	look_recip_init();
	int w_i = (int)width;
	int x0 = rad < w_i ? rad : w_i;
	int x1 = w_i - rad > x0 ? w_i - rad : x0;

	for (int x = 0; x < x0; x++) {
		int c = in[x], sum = c * 128, wsum = 128;
		for (int dx = -rad; dx <= rad; dx++) {
			if (dx == 0) continue;
			int v = in[clamp_int(x + dx, 0, w_i - 1)];
			int wt = w[v > c ? v - c : c - v];
			sum += v * wt;
			wsum += wt;
		}
		out[x] = (uint8_t)(((uint32_t)sum * look_recip[wsum] + 32768u) >> 16);
	}
	if (rad == 1) {
		for (int x = x0; x < x1; x++) {
			int c = in[x], vl = in[x - 1], vr = in[x + 1];
			int wl = w[vl > c ? vl - c : c - vl];
			int wr = w[vr > c ? vr - c : c - vr];
			int wsum = 128 + wl + wr;
			int sum = c * 128 + vl * wl + vr * wr;
			out[x] = (uint8_t)(((uint32_t)sum * look_recip[wsum] + 32768u) >> 16);
		}
	} else {
		for (int x = x0; x < x1; x++) {
			int c = in[x], sum = c * 128, wsum = 128;
			int v0 = in[x - 2], v1 = in[x - 1], v3 = in[x + 1], v4 = in[x + 2];
			int wt;
			wt = w[v0 > c ? v0 - c : c - v0]; sum += v0 * wt; wsum += wt;
			wt = w[v1 > c ? v1 - c : c - v1]; sum += v1 * wt; wsum += wt;
			wt = w[v3 > c ? v3 - c : c - v3]; sum += v3 * wt; wsum += wt;
			wt = w[v4 > c ? v4 - c : c - v4]; sum += v4 * wt; wsum += wt;
			out[x] = (uint8_t)(((uint32_t)sum * look_recip[wsum] + 32768u) >> 16);
		}
	}
	for (int x = x1; x < w_i; x++) {
		int c = in[x], sum = c * 128, wsum = 128;
		for (int dx = -rad; dx <= rad; dx++) {
			if (dx == 0) continue;
			int v = in[clamp_int(x + dx, 0, w_i - 1)];
			int wt = w[v > c ? v - c : c - v];
			sum += v * wt;
			wsum += wt;
		}
		out[x] = (uint8_t)(((uint32_t)sum * look_recip[wsum] + 32768u) >> 16);
	}
}

/* and down a row: the same integer weights across the rows above and below it */
static void
look_nr_row(const struct look_rows *r, uint32_t row, uint32_t lo, uint32_t hi, int radius, const uint16_t *w, bool nr,
    uint32_t width)
{
	unsigned long long began = now_ns();
	uint8_t *out = r->nr[look_slot(row)];

	if (!nr) {
		memcpy(out, r->luma[look_slot(row)], width);
	} else {
		const uint8_t *c = r->h[look_slot(row)];
		if (radius == 1) {
			const uint8_t *up = r->h[look_slot(clamp_row((int)row - 1, lo, hi))];
			const uint8_t *dn = r->h[look_slot(clamp_row((int)row + 1, lo, hi))];
			for (uint32_t x = 0; x < width; x++) {
				int cv = c[x], vu = up[x], vd = dn[x];
				int wu = w[vu > cv ? vu - cv : cv - vu];
				int wd = w[vd > cv ? vd - cv : cv - vd];
				int wsum = 128 + wu + wd;
				int sum = cv * 128 + vu * wu + vd * wd;
				out[x] = (uint8_t)(((uint32_t)sum * look_recip[wsum] + 32768u) >> 16);
			}
		} else {
			const uint8_t *u2 = r->h[look_slot(clamp_row((int)row - 2, lo, hi))];
			const uint8_t *u1 = r->h[look_slot(clamp_row((int)row - 1, lo, hi))];
			const uint8_t *d1 = r->h[look_slot(clamp_row((int)row + 1, lo, hi))];
			const uint8_t *d2 = r->h[look_slot(clamp_row((int)row + 2, lo, hi))];
			for (uint32_t x = 0; x < width; x++) {
				int cv = c[x], sum = cv * 128, wsum = 128, v, wt;
				v = u2[x]; wt = w[v > cv ? v - cv : cv - v]; sum += v * wt; wsum += wt;
				v = u1[x]; wt = w[v > cv ? v - cv : cv - v]; sum += v * wt; wsum += wt;
				v = d1[x]; wt = w[v > cv ? v - cv : cv - v]; sum += v * wt; wsum += wt;
				v = d2[x]; wt = w[v > cv ? v - cv : cv - v]; sum += v * wt; wsum += wt;
				out[x] = (uint8_t)(((uint32_t)sum * look_recip[wsum] + 32768u) >> 16);
			}
		}
	}
	look_add(0, now_ns() - began);
}

/* the stills' local contrast map: the Y of a 33x25 grid of the frame's blocks (a box of 1/32 of the width),
 * made from the sensor's own cells (the lens shading and the white balance on them, as the picture has them) */
static void
lcon_map(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, const uint8_t *lut,
    uint8_t map[LOOK_LCON_H][LOOK_LCON_W])
{
	uint32_t cells_w = f->width / 2, cells_h = f->height / 2;
	int r, b, g1 = -1, g2 = -1;

	cell_places(f->bayer, &r, &b);
	for (int i = 0; i < 4; i++) {
		if (i != r && i != b) {
			if (g1 < 0) {
				g1 = i;
			} else {
				g2 = i;
			}
		}
	}
	if (cells_w == 0 || cells_h == 0) {
		memset(map, 128, sizeof(uint8_t) * LOOK_LCON_H * LOOK_LCON_W);
		return;
	}
	for (int gy = 0; gy < LOOK_LCON_H; gy++) {
		uint32_t cy0 = (uint32_t)((uint64_t)gy * cells_h / LOOK_LCON_H), cy1;
		uint32_t cy_at = (uint32_t)((uint64_t)(gy + 1) * cells_h / LOOK_LCON_H);

		cy1 = cy_at > cy0 ? cy_at : cy0 + 1;
		cy1 = cy1 > cells_h ? cells_h : cy1;
		for (int gx = 0; gx < LOOK_LCON_W; gx++) {
			uint32_t cx0 = (uint32_t)((uint64_t)gx * cells_w / LOOK_LCON_W), cx1;
			uint32_t cx_at = (uint32_t)((uint64_t)(gx + 1) * cells_w / LOOK_LCON_W);
			double sum = 0;
			int n = 0;

			cx1 = cx_at > cx0 ? cx_at : cx0 + 1;
			cx1 = cx1 > cells_w ? cells_w : cx1;
			/* nine cells spread over the block, not all of them: a cheap picture of where the light is */
			for (int j = 0; j < 3; j++) {
				uint32_t cy = cy0 + (uint32_t)((uint64_t)(2 * j + 1) * (cy1 - cy0) / 6);
				float v_pos;

				cy = cy >= cells_h ? cells_h - 1 : cy;
				v_pos = cells_h > 1 ? (float)cy / (cells_h - 1) : 0;
				for (int i = 0; i < 3; i++) {
					uint32_t cx = cx0 + (uint32_t)((uint64_t)(2 * i + 1) * (cx1 - cx0) / 6);
					float gains[3] = { 1, 1, 1 }, y;
					int v[4], index;

					cx = cx >= cells_w ? cells_w - 1 : cx;
					cell(raw + (size_t)cy * 2 * f->stride, f->stride, cx, (int)f->black, v);
					if (isp->lsc.on) {
						lsc_at(isp, cells_w > 1 ? (float)cx / (cells_w - 1) : 0, v_pos, gains);
					}
					gains[0] *= isp->wb[0] * isp->digital;
					gains[1] *= isp->wb[1] * isp->digital;
					gains[2] *= isp->wb[2] * isp->digital;
					y = 0.2126f * v[r] * gains[0] + 0.7152f * (v[g1] + v[g2]) * 0.5f * gains[1] +
					    0.0722f * v[b] * gains[2];
					index = (int)(y * (LUT_WHITE / (float)WHITE) + 0.5f);
					sum += lut[clamp_int(index, 0, 4095)];
					n++;
				}
			}
			map[gy][gx] = (uint8_t)(sum / n + 0.5);
		}
	}
}

/* the local contrast's blur where the sensor is at (u, v), 0 to 1 across it: the map, between its points */
static int
lcon_at(const uint8_t map[LOOK_LCON_H][LOOK_LCON_W], float u, float v)
{
	float mx = (u < 0 ? 0 : u > 1 ? 1 : u) * (LOOK_LCON_W - 1), my = (v < 0 ? 0 : v > 1 ? 1 : v) * (LOOK_LCON_H - 1);
	int x = clamp_int((int)mx, 0, LOOK_LCON_W - 2), y = clamp_int((int)my, 0, LOOK_LCON_H - 2);
	float fx = mx - x, fy = my - y, top, bottom;

	fx = fx < 0 ? 0 : fx > 1 ? 1 : fx;
	fy = fy < 0 ? 0 : fy > 1 ? 1 : fy;
	top = map[y][x] * (1 - fx) + map[y][x + 1] * fx;
	bottom = map[y + 1][x] * (1 - fx) + map[y + 1][x + 1] * fx;
	return (int)(top * (1 - fy) + bottom * fy + 0.5f);
}

/* ---- the beauty's skin and colour stages (cam_beauty=1) -------------------------------------------------- */

/*
 * Where the colour says skin: Cb and Cr inside skin's box of BT.601 (Cb 80 to 127, Cr 133 to 173), fading
 * out over the 12 steps outside it. 0 to 255: how much of the pixel the smoothing may have. It is the
 * half-resolution chroma the picture is written with, so a face's eyes and lips -- far outside the box --
 * keep their pixels, while a cheek's noise, a code or two inside it, does not leave them.
 */
static inline int
skin_mask(int cb, int cr)
{
	int off, d;

	off = cb < 80 ? 80 - cb : cb > 127 ? cb - 127 : 0;
	d = cr < 133 ? 133 - cr : cr > 173 ? cr - 173 : 0;
	off = d > off ? d : off;
	return off == 0 ? 255 : off >= 12 ? 0 : 255 - off * 21;
}

/*
 * The weight of a neighbour whose value is `d` off the middle's, of 256: 256 at none, nothing at `ramp`
 * and over. A ramp rather than a Gaussian so that the weight is an integer multiply and a shift -- the
 * NEON loop and the scalar one then sum exactly the same numbers, and a picture is the same picture
 * with cam_neon=0.
 */
static inline int
skin_weight(int d, int k256)
{
	int w = 256 - (((d < 0 ? -d : d) * k256) >> 8);

	return w < 0 ? 0 : w;
}

/* the skin-smoothed Y of one pixel: the mean of the 7x7 around it, each neighbour's weight its Y's ramp times its place's */
static inline uint8_t
skin_at(const uint8_t *const *mrows, uint8_t cv, uint32_t x, uint32_t width, int k256)
{
	int sum = 0, weights = 0;

	for (int dy = -LOOK_SKIN_R; dy <= LOOK_SKIN_R; dy++) {
		const uint8_t *row = mrows[dy + LOOK_SKIN_R];
		int wy = LOOK_SKIN_R + 1 - (dy < 0 ? -dy : dy);

		for (int dx = -LOOK_SKIN_R; dx <= LOOK_SKIN_R; dx++) {
			int v = row[clamp_int((int)x + dx, 0, (int)width - 1)];
			int w = skin_weight(v - cv, k256) * (wy * (LOOK_SKIN_R + 1 - (dx < 0 ? -dx : dx)));

			sum += v * w;
			weights += w;
		}
	}
	return (uint8_t)((sum + weights / 2) / weights);
}

static void
skin_span_scalar(const uint8_t *const *mrows, const uint8_t *c, uint8_t *out, uint32_t width, uint32_t x0, uint32_t x1,
    int k256)
{
	for (uint32_t x = x0; x < x1; x++) {
		out[x] = skin_at(mrows, c[x], x, width, k256);
	}
}

#if ISP_HAVE_NEON
/* the same sums eight pixels at a time */
static void
skin_span_neon(const uint8_t *const *mrows, const uint8_t *c, uint8_t *out, uint32_t width, uint32_t x0, uint32_t x1,
    int k256)
{
	int16x8_t zero = vdupq_n_s16(0), full = vdupq_n_s16(256);
	uint32_t x = x0;

	for (; x + 8 <= x1; x += 8) {
		int16x8_t cv = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(c + x)));
		int32x4_t sum_lo = vdupq_n_s32(0), sum_hi = vdupq_n_s32(0);
		int32x4_t w_lo = vdupq_n_s32(0), w_hi = vdupq_n_s32(0);

		for (int dy = -LOOK_SKIN_R; dy <= LOOK_SKIN_R; dy++) {
			const uint8_t *row = mrows[dy + LOOK_SKIN_R];
			int wy = LOOK_SKIN_R + 1 - (dy < 0 ? -dy : dy);

			for (int dx = -LOOK_SKIN_R; dx <= LOOK_SKIN_R; dx++) {
				int16x8_t v = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(row + x + dx)));
				int16x8_t ad = vabsq_s16(vsubq_s16(v, cv));
				int32x4_t lo = vshrq_n_s32(vmulq_n_s32(vmovl_s16(vget_low_s16(ad)), k256), 8);
				int32x4_t hi = vshrq_n_s32(vmulq_n_s32(vmovl_s16(vget_high_s16(ad)), k256), 8);
				int16x8_t w = vsubq_s16(full, vcombine_s16(vmovn_s32(lo), vmovn_s32(hi)));

				w = vmaxq_s16(w, zero);
				w = vmulq_n_s16(w, (int16_t)(wy * (LOOK_SKIN_R + 1 - (dx < 0 ? -dx : dx))));
				sum_lo = vmlal_s16(sum_lo, vget_low_s16(v), vget_low_s16(w));
				sum_hi = vmlal_s16(sum_hi, vget_high_s16(v), vget_high_s16(w));
				w_lo = vaddw_s16(w_lo, vget_low_s16(w));
				w_hi = vaddw_s16(w_hi, vget_high_s16(w));
			}
		}
		{
			int32_t sums[8], weights[8];

			vst1q_s32(sums, sum_lo);
			vst1q_s32(sums + 4, sum_hi);
			vst1q_s32(weights, w_lo);
			vst1q_s32(weights + 4, w_hi);
			for (int i = 0; i < 8; i++) {
				out[x + (uint32_t)i] = (uint8_t)((sums[i] + weights[i] / 2) / weights[i]);
			}
		}
	}
	for (; x < x1; x++) {
		out[x] = skin_at(mrows, c[x], x, width, k256);
	}
}
#endif

/*
 * The beauty's skin smoothing: the stills' bilateral, 7x7, blended in by how much of the pixel the colour
 * says is skin. A face's shading is evened out while its edges -- the line of a cheek against a wall, a
 * brow, a lip -- keep theirs, because a neighbour far from the middle in Y weighs nothing; the pixels
 * that are not skin stay the noise reduction's.
 */
static void
look_skin_row(struct look_rows *r, uint32_t row, uint32_t lo, uint32_t hi, uint32_t width, const struct isp_beauty *knobs,
    bool neon)
{
	unsigned long long began = now_ns();
	const uint8_t *c = r->nr[look_slot(row)];
	uint8_t *out = r->skin[look_slot(row)];
	const uint8_t *mask = r->mask[look_slot(row / 2)];
	const uint8_t *mrows[2 * LOOK_SKIN_R + 1];
	uint32_t cw = (width + 1) / 2, x;
	int ramp = (int)(knobs->range + 0.5f), strength = (int)(knobs->skin * 256 + 0.5f);
	int k256;
	bool any = false;

	if (width < 2 * (uint32_t)LOOK_SKIN_R + 2) {
		memcpy(out, c, width);
		look_add(LOOK_T_SKIN, now_ns() - began);
		return;
	}
	ramp = ramp < 4 ? 4 : ramp > 255 ? 255 : ramp;
	k256 = 65536 / ramp;
	for (x = 0; x < cw && !any; x++) {
		any = mask[x] != 0;
	}
	if (!any || strength <= 0) {
		memcpy(out, c, width);
		look_add(LOOK_T_SKIN, now_ns() - began);
		return;
	}
	for (int dy = -LOOK_SKIN_R; dy <= LOOK_SKIN_R; dy++) {
		mrows[dy + LOOK_SKIN_R] = r->nr[look_slot(clamp_row((int)row + dy, lo, hi))];
	}
	x = 0;
#if ISP_HAVE_NEON
	if (neon) {
		uint32_t mid0 = LOOK_SKIN_R, mid1 = width > LOOK_SKIN_R + 8 ? width - LOOK_SKIN_R - 8 : 0;

		skin_span_scalar(mrows, c, out, width, 0, mid0, k256);
		if (mid1 > mid0) {
			skin_span_neon(mrows, c, out, width, mid0, mid1, k256);
			x = mid1;
		} else {
			x = mid0;
		}
	}
#else
	(void)neon;
#endif
	skin_span_scalar(mrows, c, out, width, x, width, k256);
	/* (the mask is the colour's, at half resolution: each of its pixels is two of the picture's) */
	for (x = 0; x < width; x++) {
		int m = (mask[x / 2] * strength + 128) >> 8;

		m = m > 255 ? 255 : m;
		out[x] = (uint8_t)((c[x] * (256 - m) + out[x] * m + 128) >> 8);
	}
	look_add(0, now_ns() - began);
}

/*
 * The colour's pixel after the beauty's 5x5: the mean of the neighbours whose Cb and Cr are within the
 * colour's ramp of the middle's, each by its place's weight. Colour edges -- a red lip on a cheek, a
 * wall's shadow line -- keep their place instead of bleeding across.
 */
static inline int
uv_skin_at(const struct look_rows *r, uint32_t pair, uint32_t lo, uint32_t hi, uint32_t cw, uint32_t x, int k256, bool cr)
{
	const uint8_t *sb0 = r->cbraw[look_slot(pair)], *sr0 = r->crraw[look_slot(pair)];
	int sum = 0, weights = 0;

	for (int dy = -2; dy <= 2; dy++) {
		uint32_t row = clamp_row((int)pair + dy, lo, hi);
		const uint8_t *sb = r->cbraw[look_slot(row)], *sr = r->crraw[look_slot(row)];
		int wy = 3 - (dy < 0 ? -dy : dy);

		for (int dx = -2; dx <= 2; dx++) {
			int xx = clamp_int((int)x + dx, 0, (int)cw - 1);
			int db = sb[xx] - sb0[x], dr = sr[xx] - sr0[x];
			int w = skin_weight((db < 0 ? -db : db) + (dr < 0 ? -dr : dr), k256) * (wy * (3 - (dx < 0 ? -dx : dx)));

			sum += (cr ? sr[xx] : sb[xx]) * w;
			weights += w;
		}
	}
	return (sum + weights / 2) / weights;
}

#if ISP_HAVE_NEON
/* the same 5x5, eight pixels of the row at a time (the weight is one plane's sum, the two share it) */
static void
uv_skin_span_neon(const struct look_rows *r, uint32_t pair, uint32_t lo, uint32_t hi, uint32_t cw, uint32_t x0,
    uint32_t x1, int k256, uint8_t *cbout, uint8_t *crout)
{
	int16x8_t full = vdupq_n_s16(256), zero = vdupq_n_s16(0);
	uint32_t x = x0;

	for (; x + 8 <= x1; x += 8) {
		int16x8_t b0 = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(r->cbraw[look_slot(pair)] + x)));
		int16x8_t r0 = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(r->crraw[look_slot(pair)] + x)));
		int32x4_t b_lo = vdupq_n_s32(0), b_hi = vdupq_n_s32(0), r_lo = vdupq_n_s32(0), r_hi = vdupq_n_s32(0);
		int32x4_t w_lo = vdupq_n_s32(0), w_hi = vdupq_n_s32(0);

		for (int dy = -2; dy <= 2; dy++) {
			uint32_t row = clamp_row((int)pair + dy, lo, hi);
			const uint8_t *sb = r->cbraw[look_slot(row)], *sr = r->crraw[look_slot(row)];
			int wy = 3 - (dy < 0 ? -dy : dy);

			for (int dx = -2; dx <= 2; dx++) {
				int16x8_t bv = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(sb + x + dx)));
				int16x8_t rv = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(sr + x + dx)));
				int16x8_t d = vaddq_s16(vabsq_s16(vsubq_s16(bv, b0)), vabsq_s16(vsubq_s16(rv, r0)));
				int32x4_t lo4 = vshrq_n_s32(vmulq_n_s32(vmovl_s16(vget_low_s16(d)), k256), 8);
				int32x4_t hi4 = vshrq_n_s32(vmulq_n_s32(vmovl_s16(vget_high_s16(d)), k256), 8);
				int16x8_t w = vsubq_s16(full, vcombine_s16(vmovn_s32(lo4), vmovn_s32(hi4)));

				w = vmaxq_s16(w, zero);
				w = vmulq_n_s16(w, (int16_t)(wy * (3 - (dx < 0 ? -dx : dx))));
				b_lo = vmlal_s16(b_lo, vget_low_s16(bv), vget_low_s16(w));
				b_hi = vmlal_s16(b_hi, vget_high_s16(bv), vget_high_s16(w));
				r_lo = vmlal_s16(r_lo, vget_low_s16(rv), vget_low_s16(w));
				r_hi = vmlal_s16(r_hi, vget_high_s16(rv), vget_high_s16(w));
				w_lo = vaddw_s16(w_lo, vget_low_s16(w));
				w_hi = vaddw_s16(w_hi, vget_high_s16(w));
			}
		}
		{
			int32_t sb[8], sr[8], sw[8];

			vst1q_s32(sb, b_lo);
			vst1q_s32(sb + 4, b_hi);
			vst1q_s32(sr, r_lo);
			vst1q_s32(sr + 4, r_hi);
			vst1q_s32(sw, w_lo);
			vst1q_s32(sw + 4, w_hi);
			for (int i = 0; i < 8; i++) {
				cbout[x + (uint32_t)i] = (uint8_t)((sb[i] + sw[i] / 2) / sw[i]);
				crout[x + (uint32_t)i] = (uint8_t)((sr[i] + sw[i] / 2) / sw[i]);
			}
		}
	}
	for (; x < x1; x++) {
		cbout[x] = (uint8_t)uv_skin_at(r, pair, lo, hi, cw, x, k256, false);
		crout[x] = (uint8_t)uv_skin_at(r, pair, lo, hi, cw, x, k256, true);
	}
}
#endif

/* the vibrance of one chroma pixel (cam_beauty=1 leaves skin's hue alone), then the range it is written in */
static inline void
uv_put(uint8_t *uv, uint32_t x, int cb, int cr, float vibrance, bool beauty, bool video_range)
{
	if (vibrance > 0) {
		int dcb = cb - 128, dcr = cr - 128;
		int mag = dcb > 0 ? dcb : -dcb, other = dcr > 0 ? dcr : -dcr;
		float s, vscale = 1;

		mag = other > mag ? other : mag;
		if (beauty && dcr > 2 && dcb < -1 && mag < 70) {
			vscale = 0.35f;         /* (skin's hue: a little red, less blue -- the one the vibrance takes most of) */
		}
		s = 1 + vibrance * vscale * (1 - (float)mag / 127);
		cb = 128 + (int)(dcb * s + (dcb >= 0 ? 0.5f : -0.5f));
		cr = 128 + (int)(dcr * s + (dcr >= 0 ? 0.5f : -0.5f));
	}
	if (video_range) {
		cb = 128 + (cb - 128) * 224 / 255;
		cr = 128 + (cr - 128) * 224 / 255;
	}
	uv[2 * x] = (uint8_t)clamp_int(cb, 0, 255);
	uv[2 * x + 1] = (uint8_t)clamp_int(cr, 0, 255);
}

/*
 * One row out: the sharpening's unsharp mask (a 3x3 Gaussian of radius 1, the threshold, the +-24 halo
 * limit), then the local contrast, then the picture's range. With cam_beauty=1 the mask's input is the
 * skin smoothing's row, and the delta is limited to the range of the neighbourhood it came from (its 3x3
 * least and most, plus a couple of codes): a sharpened edge can then be as crisp as the edge itself and
 * no crisper, which is what a halo is -- the light or dark rim a mask leaves along a high contrast edge.
 */
static void
look_out_row(struct look_rows *r, uint32_t row, uint32_t lo, uint32_t hi, float amount, float thresh, float lcon,
    const uint8_t map[LOOK_LCON_H][LOOK_LCON_W], uint32_t width, uint32_t fh, bool turned, bool video_range,
    bool use_skin, bool halo_clamp, bool midtone_lcon, uint8_t *dst)
{
	const uint8_t *const *in = (const uint8_t *const *)(use_skin ? r->skin : r->nr);
	const uint8_t *a = in[look_slot(clamp_row((int)row - 1, lo, hi))];
	const uint8_t *c = in[look_slot(row)];
	const uint8_t *b = in[look_slot(clamp_row((int)row + 1, lo, hi))];
	float sy = r->sy[look_slot(row)];
	int amt_q8 = amount > 0 ? (int)(amount * 256.0f + 0.5f) : 0;
	int thr_i = (int)(thresh + 0.5f);
	int lcon_q8 = lcon > 0 ? (int)(lcon * 256.0f + 0.5f) : 0;
	unsigned long long began = now_ns(), sharpened;

	if (amt_q8 == 0) {
		memcpy(dst, c, width);
	} else {
		for (uint32_t x = 0; x < width; x++) {
			int xm = x > 0 ? (int)x - 1 : 0, xp = x + 1 < width ? (int)x + 1 : (int)width - 1;
			int axm = a[xm], ax = a[x], axp = a[xp];
			int cxm = c[xm], y = c[x], cxp = c[xp];
			int bxm = b[xm], bx = b[x], bxp = b[xp];
			int blur = (axm + 2 * ax + axp + 2 * (cxm + 2 * y + cxp) + bxm + 2 * bx + bxp + 8) >> 4;
			int delta = y - blur;
			if (delta > thr_i) {
				delta = ((delta - thr_i) * amt_q8 + 128) >> 8;
			} else if (delta < -thr_i) {
				delta = -(((-delta - thr_i) * amt_q8 + 128) >> 8);
			} else {
				delta = 0;
			}
			delta = clamp_int(delta, -LOOK_HALO, LOOK_HALO);
			int out = clamp_int(y + delta, 0, 255);
			if (halo_clamp && delta != 0) {
				int lo3 = y, hi3 = y;
				if (axm < lo3) lo3 = axm; if (axm > hi3) hi3 = axm;
				if (ax  < lo3) lo3 = ax;  if (ax  > hi3) hi3 = ax;
				if (axp < lo3) lo3 = axp; if (axp > hi3) hi3 = axp;
				if (cxm < lo3) lo3 = cxm; if (cxm > hi3) hi3 = cxm;
				if (cxp < lo3) lo3 = cxp; if (cxp > hi3) hi3 = cxp;
				if (bxm < lo3) lo3 = bxm; if (bxm > hi3) hi3 = bxm;
				if (bx  < lo3) lo3 = bx;  if (bx  > hi3) hi3 = bx;
				if (bxp < lo3) lo3 = bxp; if (bxp > hi3) hi3 = bxp;
				out = clamp_int(out, lo3 - LOOK_HALO_SLACK, hi3 + LOOK_HALO_SLACK);
			}
			dst[x] = (uint8_t)out;
		}
	}
	sharpened = now_ns();

	if (lcon_q8 > 0) {
		float v = fh > 1 ? sy / (fh - 1) : 0;
		float fy = v * (LOOK_LCON_H - 1);
		int y0 = (int)fy;
		if (y0 < 0) y0 = 0; else if (y0 >= LOOK_LCON_H - 1) y0 = LOOK_LCON_H - 2;
		int ty = (int)((fy - (float)y0) * 256.0f + 0.5f);
		if (ty < 0) ty = 0; else if (ty > 256) ty = 256;
		const uint8_t *m0 = map[y0], *m1 = map[y0 + 1];
		int mrow[LOOK_LCON_W];
		for (int gx = 0; gx < LOOK_LCON_W; gx++) {
			mrow[gx] = (m0[gx] * (256 - ty) + m1[gx] * ty + 128) >> 8;
		}
		const uint32_t *uq = r->u_q;
		if (!video_range) {
			for (uint32_t x = 0; x < width; x++) {
				uint32_t q = uq[turned ? width - 1 - x : x];
				int x0 = (int)(q >> 9);
				int tx = (int)(q & 511u);
				int blur = (mrow[x0] * (256 - tx) + mrow[x0 + 1] * tx + 128) >> 8;
				int cur = (int)dst[x];
				int diff = cur - blur;
				int lc = midtone_lcon ? ((lcon_q8 * cam_pro_lcon_weight(cur) + 128) >> 8) : lcon_q8;
				int out = cur + ((lc * diff + (diff >= 0 ? 128 : -128)) >> 8);
				dst[x] = (uint8_t)(out < 0 ? 0 : out > 255 ? 255 : out);
			}
		} else {
			for (uint32_t x = 0; x < width; x++) {
				uint32_t q = uq[turned ? width - 1 - x : x];
				int x0 = (int)(q >> 9);
				int tx = (int)(q & 511u);
				int blur = (mrow[x0] * (256 - tx) + mrow[x0 + 1] * tx + 128) >> 8;
				int cur = (int)dst[x];
				int diff = cur - blur;
				int lc = midtone_lcon ? ((lcon_q8 * cam_pro_lcon_weight(cur) + 128) >> 8) : lcon_q8;
				int out = cur + ((lc * diff + (diff >= 0 ? 128 : -128)) >> 8);
				out = clamp_int(out, 0, 255);
				out = 16 + ((out * 219 + 127) / 255);
				dst[x] = (uint8_t)clamp_int(out, 16, 235);
			}
		}
	} else if (video_range) {
		for (uint32_t x = 0; x < width; x++) {
			int out = 16 + (((int)dst[x] * 219 + 127) / 255);
			dst[x] = (uint8_t)clamp_int(out, 16, 235);
		}
	}
	look_add(amt_q8 > 0 ? LOOK_T_SHARPEN : LOOK_T_CONV, sharpened - began);
	look_add(lcon_q8 > 0 ? LOOK_T_LCON : LOOK_T_CONV, now_ns() - sharpened);
}

/* a pair's chroma at half resolution, as BT.601 makes it of the four pixels; kept 5 across summed (when the
 * noise reduction is on: without it the row is kept as it is) */
static void
look_chroma_push(struct look_rows *r, const uint8_t *rgb0, const uint8_t *rgb1, uint32_t width, uint32_t pair, bool nr,
    bool beauty, bool cnr, int cramp)
{
	static const int32_t k[9] = { 19595, 38470, 7471, -11058, -21710, 32768, 32768, -27439, -5329 };
	uint32_t cw = (width + 1) / 2;
	int16_t *hsb = r->cb[look_slot(pair)], *hsr = r->cr[look_slot(pair)];
	unsigned long long began = now_ns();

	for (uint32_t x = 0; x < cw; x++) {
		uint32_t x0 = 2 * x, x1 = x0 + 1 < width ? x0 + 1 : x0;
		int32_t R = rgb0[3 * x0] + rgb0[3 * x1] + rgb1[3 * x0] + rgb1[3 * x1];
		int32_t G = rgb0[3 * x0 + 1] + rgb0[3 * x1 + 1] + rgb1[3 * x0 + 1] + rgb1[3 * x1 + 1];
		int32_t B = rgb0[3 * x0 + 2] + rgb0[3 * x1 + 2] + rgb1[3 * x0 + 2] + rgb1[3 * x1 + 2];
		int32_t cb = (k[3] * R + k[4] * G + k[5] * B + (128 << 18) + (1 << 17) - 1) >> 18;
		int32_t cr = (k[6] * R + k[7] * G + k[8] * B + (128 << 18) + (1 << 17) - 1) >> 18;

		r->cbcur[x] = (uint8_t)(cb < 0 ? 0 : cb > 255 ? 255 : cb);
		r->crcur[x] = (uint8_t)(cr < 0 ? 0 : cr > 255 ? 255 : cr);
	}
	if (cnr) {
		/* f15x: 3-tap horizontal bilateral (1.5x ramp, halves edge bleed + ~2.5x faster) */
		int ramp = (cramp * 3 + 1) / 2;
		ramp = ramp < 6 ? 6 : ramp > 128 ? 128 : ramp;
		look_recip_init();
		for (uint32_t x = 0; x < cw; x++) {
			uint32_t xl = x > 0 ? x - 1 : 0, xr = x + 1 < cw ? x + 1 : cw - 1;
			int cb0 = r->cbcur[x], cr0 = r->crcur[x];
			int cbl = r->cbcur[xl], crl = r->crcur[xl];
			int cbr2 = r->cbcur[xr], crr2 = r->crcur[xr];
			int dl = (cbl > cb0 ? cbl - cb0 : cb0 - cbl) + (crl > cr0 ? crl - cr0 : cr0 - crl);
			int dr = (cbr2 > cb0 ? cbr2 - cb0 : cb0 - cbr2) + (crr2 > cr0 ? crr2 - cr0 : cr0 - crr2);
			int wl = ramp > dl ? ramp - dl : 0;
			int wr = ramp > dr ? ramp - dr : 0;
			int sb = cb0 * ramp + cbl * wl + cbr2 * wr;
			int sr = cr0 * ramp + crl * wl + crr2 * wr;
			int ws = ramp + wl + wr;
			hsb[x] = (int16_t)(((uint32_t)sb * look_recip[ws] + 32768u) >> 16);
			hsr[x] = (int16_t)(((uint32_t)sr * look_recip[ws] + 32768u) >> 16);
		}
	} else {
		for (uint32_t x = 0; x < cw; x++) {
			if (nr) {
				int sb = 0, sr = 0;
				for (int dx = -2; dx <= 2; dx++) {
					int xx = clamp_int((int)x + dx, 0, (int)cw - 1);
					sb += r->cbcur[xx];
					sr += r->crcur[xx];
				}
				hsb[x] = (int16_t)sb;
				hsr[x] = (int16_t)sr;
			} else {
				hsb[x] = r->cbcur[x];
				hsr[x] = r->crcur[x];
			}
		}
	}
	{
		uint8_t *cbr = r->cbraw[look_slot(pair)], *crr = r->crraw[look_slot(pair)];
		memcpy(cbr, r->cbcur, cw);
		memcpy(crr, r->crcur, cw);
		if (beauty) {
			uint8_t *msk = r->mask[look_slot(pair)];
			for (uint32_t x = 0; x < cw; x++) {
				msk[x] = (uint8_t)skin_mask(r->cbcur[x], r->crcur[x]);
			}
		}
	}
	look_add((nr || cnr) ? LOOK_T_NR : LOOK_T_CONV, now_ns() - began);
}

/* one chroma row out: the 5x5 box of the rows around (clamped into the piece), the vibrance, the range */
static void
look_uv_row(const struct look_rows *r, uint32_t pair, uint32_t lo, uint32_t hi, uint32_t cw, bool nr, float vibrance,
    bool skin_protect, bool video_range, uint8_t *uv)
{
	unsigned long long began = now_ns();

	for (uint32_t x = 0; x < cw; x++) {
		int cb = 0, cr = 0;

		if (nr) {
			for (int dy = -2; dy <= 2; dy++) {
				uint32_t row = clamp_row((int)pair + dy, lo, hi);

				cb += r->cb[look_slot(row)][x];
				cr += r->cr[look_slot(row)][x];
			}
			cb = (cb + 12) / 25;
			cr = (cr + 12) / 25;
		} else {
			cb = r->cb[look_slot(pair)][x];
			cr = r->cr[look_slot(pair)][x];
		}
		uv_put(uv, x, cb, cr, vibrance, skin_protect, video_range);
	}
	look_add(0, now_ns() - began);
}

/*
 * And the same row with cam_beauty=1: the 5x5 of the colour, each neighbour weighted by how near its Cb
 * and Cr are to the middle's, so that the denoise evens a cheek out and leaves a lip's edge where it is.
 */
static inline void
uv_put_int(uint8_t *uv, uint32_t x, int cb, int cr, int vib_q8, bool video_range)
{
	if (vib_q8 > 0) {
		int dcb = cb - 128, dcr = cr - 128;
		int ab = dcb < 0 ? -dcb : dcb, ar = dcr < 0 ? -dcr : dcr;
		int mag = ar > ab ? ar : ab;
		int vscale = (dcr > 2 && dcb < -1 && mag < 70) ? 90 : 256;
		int s_q8 = 256 + (vib_q8 * vscale * (127 - (mag > 127 ? 127 : mag))) / (256 * 127);
		cb = 128 + ((dcb * s_q8 + (dcb >= 0 ? 128 : -128)) >> 8);
		cr = 128 + ((dcr * s_q8 + (dcr >= 0 ? 128 : -128)) >> 8);
	}
	if (video_range) {
		cb = 128 + (cb - 128) * 224 / 255;
		cr = 128 + (cr - 128) * 224 / 255;
	}
	uv[2 * x] = (uint8_t)clamp_int(cb, 0, 255);
	uv[2 * x + 1] = (uint8_t)clamp_int(cr, 0, 255);
}

/* f15x: 3x3 raw-guided bilateral vertical chroma NR + integer vibrance (halves edge bleed, ~4x faster) */
static void
look_uv_row_fast_cnr(const struct look_rows *r, uint32_t pair, uint32_t lo, uint32_t hi, uint32_t cw, int ramp,
    float vibrance, bool video_range, uint8_t *uv)
{
	unsigned long long began = now_ns();
	int rmp = (ramp * 3 + 1) / 2;
	rmp = rmp < 6 ? 6 : rmp > 128 ? 128 : rmp;
	int vib_q8 = vibrance > 0 ? (int)(vibrance * 256.0f + 0.5f) : 0;
	look_recip_init();
	const uint8_t *gb = r->cbraw[look_slot(pair)], *gr = r->crraw[look_slot(pair)];
	const int16_t *b0 = r->cb[look_slot(pair)], *r0 = r->cr[look_slot(pair)];
	const int16_t *bu = r->cb[look_slot(clamp_row((int)pair - 1, lo, hi))];
	const int16_t *ru = r->cr[look_slot(clamp_row((int)pair - 1, lo, hi))];
	const int16_t *bd = r->cb[look_slot(clamp_row((int)pair + 1, lo, hi))];
	const int16_t *rd = r->cr[look_slot(clamp_row((int)pair + 1, lo, hi))];
	uint32_t x = 0;

#if ISP_HAVE_NEON
	uint16x8_t vrmp = vdupq_n_u16((uint16_t)rmp);
	for (; x + 8 <= cw; x += 8) {
		uint16x8_t vgb = vmovl_u8(vld1_u8(gb + x));
		uint16x8_t vgr = vmovl_u8(vld1_u8(gr + x));
		uint16x8_t vb0 = vreinterpretq_u16_s16(vld1q_s16(b0 + x));
		uint16x8_t vr0 = vreinterpretq_u16_s16(vld1q_s16(r0 + x));
		uint16x8_t vbu = vreinterpretq_u16_s16(vld1q_s16(bu + x));
		uint16x8_t vru = vreinterpretq_u16_s16(vld1q_s16(ru + x));
		uint16x8_t vbd = vreinterpretq_u16_s16(vld1q_s16(bd + x));
		uint16x8_t vrd = vreinterpretq_u16_s16(vld1q_s16(rd + x));
		uint16x8_t du = vaddq_u16(vabdq_u16(vbu, vgb), vabdq_u16(vru, vgr));
		uint16x8_t dd = vaddq_u16(vabdq_u16(vbd, vgb), vabdq_u16(vrd, vgr));
		uint16x8_t wu = vqsubq_u16(vrmp, du);
		uint16x8_t wd = vqsubq_u16(vrmp, dd);
		uint16x8_t ws = vaddq_u16(vrmp, vaddq_u16(wu, wd));
		uint32x4_t sb0 = vmull_u16(vget_low_u16(vb0), vget_low_u16(vrmp));
		uint32x4_t sb1 = vmull_u16(vget_high_u16(vb0), vget_high_u16(vrmp));
		uint32x4_t sr0 = vmull_u16(vget_low_u16(vr0), vget_low_u16(vrmp));
		uint32x4_t sr1 = vmull_u16(vget_high_u16(vr0), vget_high_u16(vrmp));
		sb0 = vmlal_u16(sb0, vget_low_u16(vbu), vget_low_u16(wu));
		sb1 = vmlal_u16(sb1, vget_high_u16(vbu), vget_high_u16(wu));
		sr0 = vmlal_u16(sr0, vget_low_u16(vru), vget_low_u16(wu));
		sr1 = vmlal_u16(sr1, vget_high_u16(vru), vget_high_u16(wu));
		sb0 = vmlal_u16(sb0, vget_low_u16(vbd), vget_low_u16(wd));
		sb1 = vmlal_u16(sb1, vget_high_u16(vbd), vget_high_u16(wd));
		sr0 = vmlal_u16(sr0, vget_low_u16(vrd), vget_low_u16(wd));
		sr1 = vmlal_u16(sr1, vget_high_u16(vrd), vget_high_u16(wd));
		uint32_t sba[8], sra[8];
		uint16_t wsa[8];
		vst1q_u32(sba, sb0); vst1q_u32(sba + 4, sb1);
		vst1q_u32(sra, sr0); vst1q_u32(sra + 4, sr1);
		vst1q_u16(wsa, ws);
		for (uint32_t k = 0; k < 8; k++) {
			uint32_t rc = look_recip[wsa[k]];
			int cb = (int)((sba[k] * rc + 32768u) >> 16);
			int cr = (int)((sra[k] * rc + 32768u) >> 16);
			uv_put_int(uv, x + k, cb, cr, vib_q8, video_range);
		}
	}
#endif
	for (; x < cw; x++) {
		int gcb = gb[x], gcr = gr[x];
		int sb = b0[x] * rmp, sr = r0[x] * rmp, ws = rmp;
		int cbu = bu[x], cru = ru[x], cbd = bd[x], crd = rd[x];
		int du = (cbu > gcb ? cbu - gcb : gcb - cbu) + (cru > gcr ? cru - gcr : gcr - cru);
		int dd = (cbd > gcb ? cbd - gcb : gcb - cbd) + (crd > gcr ? crd - gcr : gcr - crd);
		int wu = rmp > du ? rmp - du : 0;
		int wd = rmp > dd ? rmp - dd : 0;
		sb += cbu * wu + cbd * wd;
		sr += cru * wu + crd * wd;
		ws += wu + wd;
		{
			uint32_t rc = look_recip[ws];
			uv_put_int(uv, x, (int)(((uint32_t)sb * rc + 32768u) >> 16),
			    (int)(((uint32_t)sr * rc + 32768u) >> 16), vib_q8, video_range);
		}
	}
	look_add(0, now_ns() - began);
}

static void __attribute__((unused))
look_uv_row_skin(const struct look_rows *r, uint32_t pair, uint32_t lo, uint32_t hi, uint32_t cw, int ramp, float vibrance,
    bool neon, bool video_range, uint8_t *uv)
{
	unsigned long long began = now_ns();
	uint32_t x = 0;

	ramp = ramp < 4 ? 4 : ramp > 255 ? 255 : ramp;
	{
		int k256 = 65536 / ramp;

#if ISP_HAVE_NEON
		if (neon && cw > 12) {
			uint32_t mid0 = 2, mid1 = cw - 10;

			for (x = 0; x < mid0; x++) {
				r->cbout[x] = (uint8_t)uv_skin_at(r, pair, lo, hi, cw, x, k256, false);
				r->crout[x] = (uint8_t)uv_skin_at(r, pair, lo, hi, cw, x, k256, true);
			}
			uv_skin_span_neon(r, pair, lo, hi, cw, mid0, mid1, k256, r->cbout, r->crout);
			x = mid1;
		}
#else
		(void)neon;
#endif
		for (; x < cw; x++) {
			r->cbout[x] = (uint8_t)uv_skin_at(r, pair, lo, hi, cw, x, k256, false);
			r->crout[x] = (uint8_t)uv_skin_at(r, pair, lo, hi, cw, x, k256, true);
		}
	}
	for (x = 0; x < cw; x++) {
		uv_put(uv, x, r->cbout[x], r->crout[x], vibrance, true, video_range);
	}
	look_add(0, now_ns() - began);
}

/* the generator: two output rows of the photograph at a time (demosaic, scale, the matrix and the curve) */
struct still_gen {
	const struct isp *isp;
	const struct hakios_camera_frame *f;
	const uint8_t *raw;
	uint32_t        width, height, x0, y0, cw, ch, fw;
	float           sx_step, sy_step;
	int             colour[4];
	struct pipe     p;
	int32_t         cached[2];
	int             *lines[5];
	uint8_t         *rows[2], *out[2];
	/*
	 * cam_fast_still=1: which sensor column of the pair each of the picture's columns is between, and
	 * how far between (0 to 256), worked out once for the picture -- the rows all use the same ones.
	 */
	const uint32_t  *col0, *col1;
	const uint16_t  *colt;
	float           sy[2];          /* the sensor line each of the two is from */
	bool            hdr;            /* cam_hdr=1 and a bracket of more than one frame: the rows are the merge's */
	float           *hrows[ISP_HDR_FRAMES][2];      /* each frame's two lines demosaiced, in the reference frame's light */
	int             *hlines[ISP_HDR_FRAMES][5];     /* and the lines of the sensor they are made from */
	float           hchan[ISP_HDR_FRAMES][3];       /* the white balance, the digital gain and the frame's light, per channel */
};

static void still_gen_cols(struct still_gen *g);

static bool
still_gen_init(struct still_gen *g, const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw,
    uint32_t width, uint32_t height)
{
	static __thread int *lines[5];
	static __thread uint8_t *rows[2], *out[2];
	static __thread float *hrows[ISP_HDR_FRAMES][2];
	static __thread int *hlines[ISP_HDR_FRAMES][5];
	static __thread uint32_t have_fw, have_width, have_hw;

	memset(g, 0, sizeof(*g));
	g->isp = isp;
	g->f = f;
	g->raw = raw;
	g->width = width;
	g->height = height;
	g->fw = f->width;
	g->cached[0] = g->cached[1] = -1;
	if (f->width > have_fw) {
		for (int i = 0; i < 5; i++) {
			free(lines[i]);
			lines[i] = malloc(sizeof(int) * f->width);
		}
		for (int i = 0; i < 2; i++) {
			free(rows[i]);
			rows[i] = malloc(3 * (size_t)f->width);
		}
		have_fw = f->width;
	}
	if (width > have_width) {
		for (int i = 0; i < 2; i++) {
			free(out[i]);
			out[i] = malloc(3 * (size_t)width);
		}
		have_width = width;
	}
	if (lines[4] == NULL || rows[1] == NULL || out[1] == NULL) {
		return false;
	}
	for (int i = 0; i < 5; i++) {
		g->lines[i] = lines[i];
	}
	for (int i = 0; i < 2; i++) {
		g->rows[i] = rows[i];
		g->out[i] = out[i];
	}
	/*
	 * cam_hdr=1: the photograph's other frames, when the caller collected a bracket of them and had it
	 * aligned. Each is brought to one light -- the white balance, the digital gain and its own exposure's
	 * ratio to the reference's, per channel -- and read at its own shift (still_gen_hdr_rows()).
	 */
	g->hdr = isp->hdr.on && isp->hdr_stack != NULL && isp->hdr_stack->n >= 2 && isp->hdr_stack->aligned &&
	    isp->hdr_stack->frame[isp->hdr_stack->ref].f.width == f->width;
	if (g->hdr) {
		if (f->width > have_hw) {
			bool fits = true;

			for (int j = 0; j < ISP_HDR_FRAMES; j++) {
				for (int i = 0; i < 5; i++) {
					free(hlines[j][i]);
					hlines[j][i] = malloc(sizeof(int) * f->width);
					fits = fits && hlines[j][i] != NULL;
				}
				for (int n = 0; n < 2; n++) {
					free(hrows[j][n]);
					hrows[j][n] = malloc(3 * sizeof(float) * f->width);
					fits = fits && hrows[j][n] != NULL;
				}
			}
			have_hw = fits ? f->width : 0;      /* (one that did not fit: tried again at the next picture) */
		}
		for (uint32_t j = 0; j < isp->hdr_stack->n; j++) {
			if (hrows[j][0] == NULL || hrows[j][1] == NULL || hlines[j][0] == NULL || hlines[j][4] == NULL) {
				g->hdr = false;
			}
			for (int c = 0; c < 3; c++) {
				g->hchan[j][c] = isp->wb[c] * isp->digital * (LUT_WHITE / (float)WHITE) *
				    isp->hdr_stack->frame[j].scale;
			}
		}
	}
	for (int j = 0; g->hdr && j < ISP_HDR_FRAMES; j++) {
		for (int n = 0; n < 2; n++) {
			g->hrows[j][n] = hrows[j][n];
		}
		for (int i = 0; i < 5; i++) {
			g->hlines[j][i] = hlines[j][i];
		}
	}
	crop(isp, f, width, height, &g->x0, &g->y0, &g->cw, &g->ch);
	cfa(f->bayer, g->colour);
	pipe_init(isp, &g->p, true);
	g->sx_step = 2.0f * g->cw / width;
	g->sy_step = 2.0f * g->ch / height;
	if (isp->fast.still_fixed) {
		still_gen_cols(g);
	}
	return true;
}

/*
 * The sensor columns each of the picture's columns comes from, and the weight of the second of them, of
 * 256 (cam_fast_still=1). One table for the whole picture: the same float expression the loop below
 * works out per pixel is worked out once per column here, and the table is larger only than the widest
 * picture this thread has made (the render's pieces are threads of their own, and each keeps its own).
 * The weight is of 256 rather than of 1: 8.8 is finer than the 8 bits a channel ends in, so the
 * picture is the float one to within a code, and two multiplies and a shift do what two float lerps
 * and three conversions did.
 */
static void
still_gen_cols(struct still_gen *g)
{
	static __thread uint32_t *c0, *c1, have = 0;
	static __thread uint16_t *tq;
	static __thread uint32_t key_w = ~0u, key_x0 = ~0u, key_step = ~0u;
	uint32_t w = g->width, fw = g->fw;

	if (w == 0 || fw == 0) {
		return;
	}
	if (w > have) {
		free(c0);
		free(c1);
		free(tq);
		c0 = malloc(sizeof(uint32_t) * w);
		c1 = malloc(sizeof(uint32_t) * w);
		tq = malloc(sizeof(uint16_t) * w);
		have = (c0 != NULL && c1 != NULL && tq != NULL) ? w : 0;
		key_w = ~0u;
		if (have == 0) {
			return;
		}
	}
	{
		uint32_t step;

		memcpy(&step, &g->sx_step, sizeof(step));
		if (key_w != w || key_x0 != g->x0 || key_step != step) {
			key_w = w;
			key_x0 = g->x0;
			key_step = step;
			for (uint32_t x = 0; x < w; x++) {
				float sx = 2.0f * g->x0 + (x + 0.5f) * g->sx_step - 0.5f;
				float tx;
				uint32_t s0 = sx < 0 ? 0 : (uint32_t)sx, s1;

				s0 = s0 > fw - 1 ? fw - 1 : s0;
				s1 = s0 + 1 > fw - 1 ? fw - 1 : s0 + 1;
				tx = sx < (float)s0 ? 0 : sx - s0;
				c0[x] = s0;
				c1[x] = s1;
				tq[x] = (uint16_t)(tx * 256.0f + 0.5f);
			}
		}
	}
	g->col0 = c0;
	g->col1 = c1;
	g->colt = tq;
}

/*
 * The merged light of a pixel through the colour matrix and the tone curve: the three channels, in the
 * reference frame's codes above black (its white is LUT_WHITE), to 8-bit R, G, B. The matrix is the
 * stills' one; the white balance, the gain and the exposure's ratio are already in the light.
 */
static inline void
hdr_pixel(const struct isp *isp, const float *m, const uint8_t *tone, float r, float g, float b, uint8_t *rgb)
{
	for (int c = 0; c < 3; c++) {
		float v = (m[c * 3] * r + m[c * 3 + 1] * g + m[c * 3 + 2] * b) * HDR_TONE_STEP + 0.5f;

		/* (the merge's light has no ceiling -- a lamp, the sun: the table's ends are where it stops) */
		rgb[c] = tone[!(v > 0) ? 0 : v >= (float)(HDR_TONE_N - 1) ? HDR_TONE_N - 1 : (int)v];
	}
	/* (cam_style=1..9: the style, as pixel() gives it) */
	if (isp->style != NULL && isp->style->on) {
		if (isp->style->lut) {
			isp_style_pixel(isp->style, rgb, 0, 0);
		} else {
			isp_style_pixel_fast(isp->style, rgb, 0, 0);
		}
	}
}

/*
 * How much a frame's pixel counts in the merge, from where it is in its own codes (0 to 1): nothing at
 * its white, where there is no telling how much light there was, and next to nothing in its deepest
 * shadows, where its noise is; most in the middle, and a floor so that a frame that is all a pixel can
 * be -- a black room at the shortest exposure -- still counts for something.
 */
static inline float
hdr_weight(float u)
{
	if (u >= 0.98f) {
		return 0;
	}
	if (u <= 0.5f) {
		return 0.12f + 1.76f * u;
	}
	{
		float t = (u - 0.5f) / 0.48f;

		return 1 - t * t;
	}
}

/*
 * The two rows of the photograph at `row`, merged from the bracket's frames: each frame's sensor lines
 * demosaiced into linear light of the reference's (its own exposure's ratio, the white balance and the
 * gain in it), the pixels of the frames blended by hdr_weight(), the blend through the colour matrix
 * and the tone curve. The frames are read at their own shift (isp_hdr_stack_align()), so a hand's
 * shake between them is not a second edge.
 */
static void
still_gen_hdr_rows(struct still_gen *g, uint32_t row)
{
	const struct isp *isp = g->isp;
	const struct hakios_camera_frame *f = g->f;
	const struct isp_hdr_stack *stack = isp->hdr_stack;
	const float *ccm = isp->look.vibrance > 0 ? &isp->ccm_plain[0][0] : &isp->ccm[0][0];
	uint32_t fw = g->fw;

	for (int k = 0; k < 2; k++) {
		uint32_t r = row + k < g->height ? row + k : row, at = isp->turned ? g->height - 1 - r : r;
		float sy = 2.0f * g->y0 + (at + 0.5f) * g->sy_step - 0.5f, ty;
		uint32_t sy0 = sy < 0 ? 0 : (uint32_t)sy, sy1;
		uint8_t *o = g->out[k];

		sy0 = sy0 > f->height - 1 ? f->height - 1 : sy0;
		sy1 = sy0 + 1 > f->height - 1 ? f->height - 1 : sy0 + 1;
		ty = sy < (float)sy0 ? 0 : sy - sy0;
		g->sy[k] = sy;
		for (uint32_t j = 0; j < stack->n; j++) {
			const struct isp_hdr_frame *fr = &stack->frame[j];

			for (int n = 0; n < 2; n++) {
				int32_t want = (int32_t)(n ? sy1 : sy0) + fr->dy;
				uint32_t hl;

				want = want < 0 ? 0 : want > (int32_t)f->height - 1 ? (int32_t)f->height - 1 : want;
				hl = (uint32_t)want;
				for (int i = 0; i < 5; i++) {
					unpack_line_s(f, fr->raw, (int)hl - 2 + i, g->hlines[j][i], isp->signed_black);
				}
				full_line_linear(isp, f, (const int *const *)g->hlines[j], hl, g->colour, g->hchan[j], g->hrows[j][n]);
			}
		}
		for (uint32_t x = 0; x < g->width; x++) {
			float sx = 2.0f * g->x0 + (x + 0.5f) * g->sx_step - 0.5f;
			float sum[3] = { 0, 0, 0 }, weights = 0, least_u = INFINITY, least[3] = { 0, 0, 0 };
			float own = (isp->digital > 0 ? isp->digital : 1) * (float)LUT_WHITE;
			uint8_t *px = o + 3 * (isp->turned ? g->width - 1 - x : x);

			for (uint32_t j = 0; j < stack->n; j++) {
				const struct isp_hdr_frame *fr = &stack->frame[j];
				float fxj = sx + (float)fr->dx, tx, v[3], u, w;
				uint32_t sx0 = fxj < 0 ? 0 : (uint32_t)fxj, sx1;

				sx0 = sx0 > fw - 1 ? fw - 1 : sx0;
				sx1 = sx0 + 1 > fw - 1 ? fw - 1 : sx0 + 1;
				tx = fxj < (float)sx0 ? 0 : fxj - sx0;
				for (int c = 0; c < 3; c++) {
					const float *a = g->hrows[j][0], *b = g->hrows[j][1];
					float top = a[3 * sx0 + c] + tx * (a[3 * sx1 + c] - a[3 * sx0 + c]);
					float bottom = b[3 * sx0 + c] + tx * (b[3 * sx1 + c] - b[3 * sx0 + c]);

					v[c] = top + ty * (bottom - top);
				}
				u = fr->scale > 0 ? v[1] / (fr->scale * own) : 1;
				if (u < least_u) {
					least_u = u;
					least[0] = v[0];
					least[1] = v[1];
					least[2] = v[2];
				}
				w = hdr_weight(u);
				sum[0] += v[0] * w;
				sum[1] += v[1] * w;
				sum[2] += v[2] * w;
				weights += w;
			}
			/* (every frame clipped there -- the sun itself: the one whose white is furthest off) */
			if (!(weights > 0)) {
				sum[0] = least[0];
				sum[1] = least[1];
				sum[2] = least[2];
				weights = 1;
			}
			hdr_pixel(isp, ccm, stack->tone, sum[0] / weights, sum[1] / weights, sum[2] / weights, px);
		}
	}
}

static void
still_gen_rows(struct still_gen *g, uint32_t row)
{
	const struct isp *isp = g->isp;
	const struct hakios_camera_frame *f = g->f;
	uint32_t fw = g->fw;

	if (g->hdr) {
		still_gen_hdr_rows(g, row);
		return;
	}

	for (int k = 0; k < 2; k++) {
		uint32_t r = row + k < g->height ? row + k : row, at = isp->turned ? g->height - 1 - r : r;
		float sy = 2.0f * g->y0 + (at + 0.5f) * g->sy_step - 0.5f, ty;
		uint32_t sy0 = sy < 0 ? 0 : (uint32_t)sy, sy1, slot[2];

		sy0 = sy0 > f->height - 1 ? f->height - 1 : sy0;
		sy1 = sy0 + 1 > f->height - 1 ? f->height - 1 : sy0 + 1;
		ty = sy < (float)sy0 ? 0 : sy - sy0;
		g->sy[k] = sy;
		/* the two lines of the sensor it is between, demosaiced (kept from the line before where they are the same) */
		for (int n = 0; n < 2; n++) {
			uint32_t want = n ? sy1 : sy0;

			if (g->cached[0] == (int32_t)want || g->cached[1] == (int32_t)want) {
				slot[n] = g->cached[0] == (int32_t)want ? 0 : 1;
				continue;
			}
			/* (into the slot the other line does not need: sy0's for sy1, and sy1's kept for sy0) */
			slot[n] = n == 1 ? slot[0] ^ 1 : g->cached[0] == (int32_t)sy1 ? 1 : 0;
			demosaic_row(isp, f, g->raw, want, g->colour, &g->p, isp->look.rolloff > 0 ? isp->gamma_still : isp->gamma,
			    g->lines, g->rows[slot[n]]);
			g->cached[slot[n]] = (int32_t)want;
		}
		const uint8_t *a = g->rows[slot[0]], *b = g->rows[slot[1]];
		uint8_t *o = g->out[k];

		/* (a picture of the sensor's own size and place: the rows are the demosaic's, no scaling to do) */
		if (g->sx_step == 1.0f && g->sy_step == 1.0f && g->x0 == 0 && g->y0 == 0 && g->width == fw) {
			if (!isp->turned) {
				memcpy(o, a, 3 * (size_t)g->width);
			} else {
				for (uint32_t x = 0; x < g->width; x++) {
					memcpy(o + 3 * (g->width - 1 - x), a + 3 * x, 3);
				}
			}
			continue;
		}
		if (g->col0 != NULL) {
			/* (cam_fast_still=1: 8.8 in each direction, off the column table -- see still_gen_cols()) */
			int32_t ty8 = (int32_t)(ty * 256.0f + 0.5f);
			int32_t ny8 = 256 - ty8;

			for (uint32_t x = 0; x < g->width; x++) {
				uint32_t sx0 = g->col0[x], sx1 = g->col1[x];
				int32_t tx8 = (int32_t)g->colt[x], ntx8 = 256 - tx8;
				uint8_t *px = o + 3 * (isp->turned ? g->width - 1 - x : x);

				for (int c = 0; c < 3; c++) {
					int32_t top = (int32_t)a[3 * sx0 + c] * ntx8 + (int32_t)a[3 * sx1 + c] * tx8;
					int32_t bottom = (int32_t)b[3 * sx0 + c] * ntx8 + (int32_t)b[3 * sx1 + c] * tx8;

					px[c] = (uint8_t)((top * ny8 + bottom * ty8 + 32768) >> 16);
				}
			}
			continue;
		}
		for (uint32_t x = 0; x < g->width; x++) {
			float sx = 2.0f * g->x0 + (x + 0.5f) * g->sx_step - 0.5f, tx;
			uint32_t sx0 = sx < 0 ? 0 : (uint32_t)sx, sx1;

			sx0 = sx0 > fw - 1 ? fw - 1 : sx0;
			sx1 = sx0 + 1 > fw - 1 ? fw - 1 : sx0 + 1;
			tx = sx < (float)sx0 ? 0 : sx - sx0;
			uint8_t *px = o + 3 * (isp->turned ? g->width - 1 - x : x);

			for (int c = 0; c < 3; c++) {
				float top = a[3 * sx0 + c] + tx * (a[3 * sx1 + c] - a[3 * sx0 + c]);
				float bottom = b[3 * sx0 + c] + tx * (b[3 * sx1 + c] - b[3 * sx0 + c]);

				px[c] = (uint8_t)(top + ty * (bottom - top) + 0.5f);
			}
		}
	}
}

/* the look's rows through the noise reduction, the sharpening, the local contrast and the vibrance, into y and uv */
static void
look_render(struct still_gen *g, uint8_t *y, size_t y_stride, uint8_t *uv, size_t uv_stride, uint32_t lo, uint32_t hi,
    bool video_range, const uint8_t *lut)
{
	const struct isp *isp = g->isp;
	struct look_rows *rows = &look_rows;
	uint32_t width = g->width;
	float gain = g->f->gain_unity ? (float)g->f->gain / g->f->gain_unity : 1;
	uint8_t map[LOOK_LCON_H][LOOK_LCON_W];
	uint16_t w[256];
	float amount, thresh, lcon, vibrance = isp->look.vibrance;
	bool nr = isp->look.nr > 0;
	bool beauty = isp->beauty;
	/* f38 pro_isp runs full 2D edge-preserving 7x7 chroma NR in isp_pro_still_postprocess: skip redundant 3x3 here */
	bool cnr = !isp->pro_isp && (beauty || isp->cnr);
	bool halo_clamp = beauty || isp->cnr;
	bool skin = beauty && isp->beauty_knobs.skin > 0;
	gain = gain < 1 ? 1 : gain > 16 ? 16 : gain;
	int radius, cramp = beauty ? (int)(isp->beauty_knobs.chroma_range + 2.5f * gain) : (int)(10.0f + 4.0f * gain);
	uint32_t next_nr = lo, next_out = lo, nr_hi = lo, gen_hi = lo - 1;
	uint32_t next_skin = lo, skin_hi = lo - 1;
	uint32_t next_uv = lo / 2, uv_hi = lo / 2 - 1;
	bool have_nr = false, have_skin = false;

	if (!look_alloc(width, beauty)) {
		return;
	}
	radius = gain >= 6 ? 2 : 1;
	if (nr) {
		double sigma = 3.5 * isp->look.nr * sqrt((double)gain);

		for (int d = 0; d < 256; d++) {
			w[d] = (uint16_t)(128.0 * exp(-(double)d * d / (sigma * sigma)) + 0.5);
		}
	}
	/* noise-aware sharpening & local contrast: crisp at low ISO, gentle at high ISO so grain is never amplified */
	thresh = LOOK_THRESHOLD + 0.45f * (gain - 1.0f);
	amount = isp->look.sharpen * (0.55f - 0.40f * (gain - 1.0f) / 15.0f);
	lcon = isp->look.lcon * (1.0f - 0.55f * (gain - 1.0f) / 15.0f);
	if (lcon > 0) {
		float sx_at = 2.0f * g->x0 + 0.5f * g->sx_step - 0.5f;

		if (isp->pro_lcon_ready) {
			memcpy(map, isp->pro_lcon_map, sizeof(map));
		} else {
			lcon_map(isp, g->f, g->raw, lut, map);
		}
		/* (the map's place across, the same for every row: the columns are the picture's, not the row's) */
		for (uint32_t x = 0; x < width; x++) {
			float uf = (g->fw > 1 ? (sx_at + (float)x * g->sx_step) / (g->fw - 1) : 0.0f) * (LOOK_LCON_W - 1);
			int x0 = (int)uf;
			if (x0 < 0) x0 = 0; else if (x0 >= LOOK_LCON_W - 1) x0 = LOOK_LCON_W - 2;
			int tx = (int)((uf - (float)x0) * 256.0f + 0.5f);
			if (tx < 0) tx = 0; else if (tx > 256) tx = 256;
			rows->u_q[x] = ((uint32_t)x0 << 9) | (uint32_t)tx;
		}
	}

	for (uint32_t row = lo; row <= hi; row += 2) {
		still_gen_rows(g, row);
		for (int k = 0; k < 2; k++) {
			uint32_t at = row + k > hi ? row : row + k, slot = look_slot(at);
			unsigned long long t0 = now_ns(), t1;
			uint8_t *luma = rows->luma[slot];

			look_luma_row(g->out[k], luma, width, isp->fast.neon);
			t1 = now_ns();
			look_add(LOOK_T_CONV, t1 - t0);
			if (nr) {
				look_h_row(luma, rows->h[slot], width, radius, w);
				look_add(LOOK_T_NR, now_ns() - t1);
			}
			rows->sy[slot] = g->sy[k];
			gen_hi = at;
		}
		look_chroma_push(rows, g->out[0], g->out[1], width, row / 2, nr, beauty, cnr, cramp);
		uv_hi = row / 2;

		while (next_nr <= gen_hi && next_nr + (uint32_t)radius <= gen_hi) {
			look_nr_row(rows, next_nr, lo, gen_hi, radius, w, nr, width);
			nr_hi = next_nr++;
			have_nr = true;
		}
		while (skin && have_nr && next_skin + LOOK_SKIN_R <= nr_hi) {
			look_skin_row(rows, next_skin, lo, nr_hi, width, &isp->beauty_knobs, isp->fast.neon);
			skin_hi = next_skin++;
			have_skin = true;
		}
		while (have_skin && next_out + 1 <= skin_hi) {
			look_out_row(rows, next_out, lo, skin_hi, amount, thresh, lcon, map, width, g->f->height, isp->turned,
			    video_range, true, true, isp->pro_isp, y + (size_t)next_out * y_stride);
			next_out++;
		}
		while (!skin && have_nr && next_out + 1 <= nr_hi) {
			look_out_row(rows, next_out, lo, nr_hi, amount, thresh, lcon, map, width, g->f->height, isp->turned,
			    video_range, false, halo_clamp, isp->pro_isp, y + (size_t)next_out * y_stride);
			next_out++;
		}
		while (next_uv + 2 <= uv_hi) {
			if (cnr) {
				look_uv_row_fast_cnr(rows, next_uv, lo / 2, uv_hi, (width + 1) / 2, cramp, vibrance,
				    video_range, uv + (size_t)next_uv * uv_stride);
			} else {
				look_uv_row(rows, next_uv, lo / 2, uv_hi, (width + 1) / 2, nr, vibrance, isp->pro_isp, video_range,
				    uv + (size_t)next_uv * uv_stride);
			}
			next_uv++;
		}
	}
	while (next_nr <= hi) {
		look_nr_row(rows, next_nr, lo, hi, radius, w, nr, width);
		nr_hi = next_nr++;
		have_nr = true;
	}
	if (skin) {
		while (next_skin <= hi) {
			look_skin_row(rows, next_skin, lo, hi, width, &isp->beauty_knobs, isp->fast.neon);
			skin_hi = next_skin++;
			have_skin = true;
		}
	}
	while (have_skin && next_out <= hi) {
		look_out_row(rows, next_out, lo, hi, amount, thresh, lcon, map, width, g->f->height, isp->turned, video_range,
		    true, true, isp->pro_isp, y + (size_t)next_out * y_stride);
		next_out++;
	}
	while (!skin && have_nr && next_out <= hi) {
		look_out_row(rows, next_out, lo, nr_hi, amount, thresh, lcon, map, width, g->f->height, isp->turned, video_range,
		    false, halo_clamp, isp->pro_isp, y + (size_t)next_out * y_stride);
		next_out++;
	}
	while (next_uv <= hi / 2) {
		if (cnr) {
			look_uv_row_fast_cnr(rows, next_uv, lo / 2, hi / 2, (width + 1) / 2, cramp, vibrance,
			    video_range, uv + (size_t)next_uv * uv_stride);
		} else {
			look_uv_row(rows, next_uv, lo / 2, hi / 2, (width + 1) / 2, nr, vibrance, isp->pro_isp, video_range,
			    uv + (size_t)next_uv * uv_stride);
		}
		next_uv++;
	}
}

void
isp_pro_prepare_lcon(struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw)
{
	if (isp == NULL || f == NULL || raw == NULL || !isp->pro_isp) {
		return;
	}
	{
		float g = f->gain_unity > 0 ? (float)f->gain / (float)f->gain_unity : 1.0f;
		isp->pro_gain = g < 1.0f ? 1.0f : g > 16.0f ? 16.0f : g;
		build_gamma(isp, isp->gamma_still, true);
	}
	if (isp->look.lcon > 0) {
		const uint8_t *lut = isp->look.rolloff > 0 ? isp->gamma_still : isp->gamma;
		lcon_map(isp, f, raw, lut, isp->pro_lcon_map);
		isp->pro_lcon_ready = true;
	} else {
		isp->pro_lcon_ready = false;
	}
}

void
isp_render_still_nv12(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row, bool video_range)
{
	struct still_gen g;
	uint32_t lo = first_row & ~1u, hi;
	bool filters = isp->look.nr > 0 || isp->look.sharpen > 0 || isp->look.lcon > 0 || isp->look.vibrance > 0 ||
	    isp->beauty;
	const uint8_t *lut = isp->look.rolloff > 0 ? isp->gamma_still : isp->gamma;

	if (width == 0 || height == 0 || end_row <= lo) {
		return;
	}
	hi = end_row > height ? height : end_row;
	hi--;
	if (hi < lo) {
		return;
	}
	if (!still_gen_init(&g, isp, f, raw, width, height)) {
		return;
	}
	if (filters) {
		look_render(&g, y, y_stride, uv, uv_stride, lo, hi, video_range, lut);
		return;
	}
	for (uint32_t row = lo; row <= hi; row += 2) {
		bool second = row + 1 < height;

		still_gen_rows(&g, row);
		nv12_pair(g.out[0], g.out[1], width, y + (size_t)row * y_stride, second ? y + (size_t)(row + 1) * y_stride : NULL,
		    uv + (size_t)(row / 2) * uv_stride, video_range, isp->fast.neon);
	}
}

/* ---- lens shading from a flat field --------------------------------------------------------------------- */

bool
isp_lsc_from_flat(struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, float *min_ratio)
{
	uint32_t cells_w = f->width / 2, cells_h = f->height / 2, half_w = cells_w / (LSC_W - 1) / 2, half_h = cells_h / (LSC_H - 1) / 2;
	float level[3][LSC_H][LSC_W], top[3] = { 0, 0, 0 };
	uint32_t clipped = 0, seen = 0;
	int r, b;

	cell_places(f->bayer, &r, &b);
	for (int gy = 0; gy < LSC_H; gy++) {
		for (int gx = 0; gx < LSC_W; gx++) {
			int cx0 = (int)((uint64_t)gx * (cells_w - 1) / (LSC_W - 1)) - (int)half_w;
			int cy0 = (int)((uint64_t)gy * (cells_h - 1) / (LSC_H - 1)) - (int)half_h;
			double sum[3] = { 0, 0, 0 };
			uint32_t n = 0;

			for (int cy = cy0; cy <= cy0 + 2 * (int)half_h; cy += 2) {
				for (int cx = cx0; cx <= cx0 + 2 * (int)half_w; cx += 2) {
					int v[4];

					if (cx < 0 || cy < 0 || cx >= (int)cells_w || cy >= (int)cells_h) {
						continue;
					}
					cell(raw + (size_t)cy * 2 * f->stride, f->stride, (uint32_t)cx, (int)f->black, v);
					sum[0] += v[r];
					sum[2] += v[b];
					for (int j = 0; j < 4; j++) {
						sum[1] += j != r && j != b ? v[j] / 2.0 : 0;
						clipped += v[j] > WHITE - 30;
					}
					seen += 4;
					n++;
				}
			}
			for (int c = 0; c < 3; c++) {
				level[c][gy][gx] = n ? (float)(sum[c] / n) : 0;
				top[c] = level[c][gy][gx] > top[c] ? level[c][gy][gx] : top[c];
			}
		}
	}
	/* bright enough to tell shading from noise, and not clipped anywhere that counts */
	if (top[1] < 100 || clipped * 1000 > seen) {
		return false;
	}
	float darkest = 1;

	for (int c = 0; c < 3; c++) {
		for (int gy = 0; gy < LSC_H; gy++) {
			for (int gx = 0; gx < LSC_W; gx++) {
				float l = level[c][gy][gx] > 1 ? level[c][gy][gx] : 1;

				isp->lsc.gain[c][gy][gx] = top[c] / l;
				if (c == 1 && l / top[c] < darkest) {
					darkest = l / top[c];
				}
			}
		}
	}
	isp->tune_gen++;
	isp->lsc.on = true;
	if (min_ratio != NULL) {
		*min_ratio = darkest;
	}
	return true;
}

/* one module's part of a tuning file (tools/camtuning.py): its ranges, and where each range's values are */
static bool
tune_set(const uint8_t **p, const uint8_t *end, struct isp_tune_set *set, size_t floats)
{
	uint32_t n;

	if (end - *p < 4) {
		return false;
	}
	memcpy(&n, *p, 4);
	*p += 4;
	if (n == 0 || n > TUNE_LIGHTS) {
		return false;
	}
	set->lights = n;
	for (uint32_t i = 0; i < n; i++) {
		if (end - *p < 12) {
			return false;
		}
		memcpy(&set->light[i].lux_from, *p, 4);
		memcpy(&set->light[i].lux_to, *p + 4, 4);
		memcpy(&set->light[i].ccts, *p + 8, 4);
		*p += 12;
		if (set->light[i].ccts == 0 || set->light[i].ccts > TUNE_CCTS) {
			return false;
		}
		for (uint32_t j = 0; j < set->light[i].ccts; j++) {
			if ((size_t)(end - *p) < (2 + floats) * 4) {
				return false;
			}
			memcpy(&set->light[i].cct_from[j], *p, 4);
			memcpy(&set->light[i].cct_to[j], *p + 4, 4);
			set->light[i].v[j] = (const float *)(const void *)(*p + 8);     /* (every field is 4 bytes) */
			*p += (2 + floats) * 4;
		}
	}
	return true;
}

bool
isp_load_tuning(struct isp *isp, const char *path)
{
	struct isp_tuning *t = calloc(1, sizeof(*t));
	int fd = open(path, O_RDONLY);
	struct stat st;
	const uint8_t *p, *end;
	bool good = false;

	if (isp->tuning != NULL) {
		free(isp->tuning->file);
		free(isp->tuning);
		isp->tuning = NULL;
	}
	if (t != NULL && fd >= 0 && fstat(fd, &st) == 0 && st.st_size > 8 && st.st_size < (16 << 20) &&
	    (t->file = malloc((size_t)st.st_size)) != NULL && read(fd, t->file, (size_t)st.st_size) == st.st_size) {
		p = t->file;
		end = p + st.st_size;
		good = memcmp(p, "RWCISP02", 8) == 0 || memcmp(p, "RWCISP03", 8) == 0;
		p += 8;
		good = good && tune_set(&p, end, &t->ccm, 9) && tune_set(&p, end, &t->lsc, 4 * LSC_W * LSC_H) && end - p >= 4;
		if (good) {
			memcpy(&t->refs, p, 4);
			p += 4;
			good = t->refs <= 16 && (size_t)(end - p) >= t->refs * 12;
		}
		if (good) {
			memcpy(t->ref, p, t->refs * 12);
		}
	}
	if (fd >= 0) {
		close(fd);
	}
	if (!good) {
		if (t != NULL) {
			free(t->file);
		}
		free(t);
		return false;
	}
	isp->tuning = t;
	return true;
}

/*
 * Where x falls among ascending ranges [from[i], to[i]]: in one (a = b), or between two (a, b and how
 * far from a's end to b's start, 0 to 1); before the first, the first; after the last, the last.
 */
static void
pick(const float *from, const float *to, uint32_t n, float x, uint32_t *a, uint32_t *b, float *t)
{
	*a = *b = n - 1;
	*t = 0;
	for (uint32_t i = 0; i < n; i++) {
		if (x <= to[i]) {
			*a = *b = i;
			if (i > 0 && x < from[i]) {
				*a = i - 1;
				*t = (x - to[i - 1]) / (from[i] - to[i - 1]);
				*t = *t < 0 ? 0 : *t > 1 ? 1 : *t;
			}
			return;
		}
	}
}

/* a module's values for this light and temperature: those of the ranges they fall in, or between */
static void
tune_blend(const struct isp_tune_set *set, float lux_index, float cct, size_t floats, float *out)
{
	float from[TUNE_LIGHTS], to[TUNE_LIGHTS], tl;
	uint32_t la, lb;

	for (uint32_t i = 0; i < set->lights; i++) {
		from[i] = set->light[i].lux_from;
		to[i] = set->light[i].lux_to;
	}
	pick(from, to, set->lights, lux_index, &la, &lb, &tl);
	memset(out, 0, floats * sizeof(float));
	for (int k = 0; k < 2; k++) {
		uint32_t l = k ? lb : la, ca, cb;
		float w = k ? tl : 1 - tl, tc;

		if (w == 0) {
			continue;
		}
		pick(set->light[l].cct_from, set->light[l].cct_to, set->light[l].ccts, cct, &ca, &cb, &tc);
		for (size_t i = 0; i < floats; i++) {
			out[i] += w * ((1 - tc) * set->light[l].v[ca][i] + tc * set->light[l].v[cb][i]);
		}
	}
}

void
isp_tune(struct isp *isp, float lux_index, float cct)
{
	const struct isp_tuning *t = isp->tuning;
	float m[9], g[4 * LSC_H * LSC_W];
	const int grid = LSC_H * LSC_W;

	if (t == NULL) {
		if (isp->pro_isp) {
			float sc[9];
			cam_pro_ccm_for_sensor(isp->pro_sensor, cct, isp->pro_gain, sc);
			isp_set_ccm(isp, sc);
		}
		return;
	}
	isp->tune_gen++;
	tune_blend(&t->ccm, lux_index, cct, 9, m);
	if (isp->pro_isp) {
		float sc[9], blended[9];
		cam_pro_ccm_for_sensor(isp->pro_sensor, cct, isp->pro_gain, sc);
		cam_pro_ccm_blend(m, sc, 0.35f, blended);
		isp_set_ccm(isp, blended);
	} else {
		isp_set_ccm(isp, m);
	}
	tune_blend(&t->lsc, lux_index, cct, 4 * (size_t)grid, g);
	for (int gy = 0; gy < LSC_H; gy++) {
		for (int gx = 0; gx < LSC_W; gx++) {
			int at = gy * LSC_W + gx;

			isp->lsc.gain[0][gy][gx] = g[at];
			isp->lsc.gain[1][gy][gx] = (g[grid + at] + g[2 * grid + at]) / 2;
			isp->lsc.gain[2][gy][gx] = g[3 * grid + at];
		}
	}
	isp->lsc.on = true;
}

/* ---- the photographs' HDR: the frames, their alignment, the merged light and its curve ------------------ */

#define HDR_ALIGN_CELLS 48              /* (the most of a hand's shake the alignment looks for: 96 sensor pixels) */
#define HDR_ALIGN_COARSE 8              /* (cells between the coarse search's tries) */
#define HDR_SAD_COARSE  16              /* (cells between the alignment's samples, of the coarse and the fine search) */
#define HDR_SAD_FINE    8

struct isp_hdr_stack *
isp_hdr_stack_new(void)
{
	return calloc(1, sizeof(struct isp_hdr_stack));
}

void
isp_hdr_stack_free(struct isp_hdr_stack *stack)
{
	if (stack == NULL) {
		return;
	}
	for (uint32_t i = 0; i < stack->n && i < ISP_HDR_FRAMES; i++) {
		free(stack->frame[i].raw);
	}
	free(stack);
}

bool
isp_hdr_stack_add(struct isp_hdr_stack *stack, const struct hakios_camera_frame *f, const uint8_t *raw)
{
	struct isp_hdr_frame *fr;
	size_t bytes;

	if (stack == NULL || f == NULL || raw == NULL || stack->n >= ISP_HDR_FRAMES || f->width < 8 || f->height < 8) {
		return false;
	}
	bytes = (size_t)f->stride * f->height;
	if (bytes == 0) {
		return false;
	}
	/*
	 * (the exposures' ratios and the tone curve's white divide by these, so the first frame is held to
	 * them too: before, only the second and the rest were, and a first frame of no unity gain poisoned
	 * every ratio the stack went on to compute)
	 */
	if (f->gain_unity == 0 || f->line_ns == 0 || f->exposure_lines == 0) {
		return false;
	}
	if (stack->n > 0) {
		const struct hakios_camera_frame *a = &stack->frame[0].f;

		/* (one scene, one sensor, one mode: what the merge can line up and bring to one light) */
		if (a->sensor != f->sensor || a->mode != f->mode || a->width != f->width || a->height != f->height ||
		    a->stride != f->stride || a->bayer != f->bayer || a->black != f->black) {
			return false;
		}
	}
	fr = &stack->frame[stack->n];
	memset(fr, 0, sizeof(*fr));
	fr->f = *f;
	if ((fr->raw = malloc(bytes)) == NULL) {
		return false;
	}
	memcpy(fr->raw, raw, bytes);
	fr->scale = 1;
	stack->n++;
	stack->aligned = false;
	return true;
}

/* the green of a cell, above black: the frame's light where the cell is */
static inline int
hdr_cell_green(const uint8_t *top, size_t stride, uint32_t cx, int black, int g1, int g2)
{
	int v[4];

	cell(top, stride, cx, black, v);
	return (v[g1] + v[g2]) / 2;
}

/* the mean green of the cells of the middle of the frame: its light, for the alignment and the ratios */
static double
hdr_mean_green(const struct isp_hdr_frame *fr, int g1, int g2)
{
	const struct hakios_camera_frame *f = &fr->f;
	uint32_t cells_w = f->width / 2, cells_h = f->height / 2;
	uint32_t cx0 = cells_w / 8, cx1 = cells_w - cells_w / 8, cy0 = cells_h / 8, cy1 = cells_h - cells_h / 8;
	uint64_t sum = 0, n = 0;

	for (uint32_t cy = cy0; cy < cy1; cy += 8) {
		const uint8_t *top = fr->raw + (size_t)cy * 2 * f->stride;

		for (uint32_t cx = cx0; cx < cx1; cx += 8) {
			sum += (uint64_t)hdr_cell_green(top, f->stride, cx, (int)f->black, g1, g2);
			n++;
		}
	}
	return n ? (double)sum / (double)n : 0;
}

/*
 * How far the frame fr is from the reference at the shift (dx, dy) of cells, the frame's light brought
 * to the reference's by k (the ratio of their means, in 1/256ths): the mean of the differences of the
 * green of the same cells of the middle of the frame, over 1000. The mean rather than the sum, so that a
 * shift that runs off the frame -- fewer cells compared -- is no cheaper than one that does not.
 */
static uint64_t
hdr_sad(const struct isp_hdr_frame *ref, const struct isp_hdr_frame *fr, int g1, int g2, int dx, int dy, int k, int step)
{
	const struct hakios_camera_frame *a = &ref->f, *b = &fr->f;
	int32_t cells_w = (int32_t)(a->width / 2), cells_h = (int32_t)(a->height / 2);
	int32_t cx0 = cells_w / 4, cx1 = cells_w - cells_w / 4, cy0 = cells_h / 4, cy1 = cells_h - cells_h / 4;
	uint64_t sum = 0, n = 0;

	for (int32_t cy = cy0; cy < cy1; cy += step) {
		int32_t fy = cy + dy;
		const uint8_t *top_reference, *top_frame;

		if (fy < 0 || fy >= cells_h) {
			continue;
		}
		top_reference = ref->raw + (size_t)cy * 2 * a->stride;
		top_frame = fr->raw + (size_t)fy * 2 * b->stride;
		for (int32_t cx = cx0; cx < cx1; cx += step) {
			int32_t fx = cx + dx, rv, fv, d;

			if (fx < 0 || fx >= cells_w) {
				continue;
			}
			rv = hdr_cell_green(top_reference, a->stride, (uint32_t)cx, (int)a->black, g1, g2);
			fv = hdr_cell_green(top_frame, b->stride, (uint32_t)fx, (int)b->black, g1, g2);
			d = rv - ((fv * k) >> 8);
			sum += (uint64_t)(d < 0 ? -d : d);
			n++;
		}
	}
	return n ? sum * 1000 / n : UINT64_MAX;
}

/* the frame's own shift from the reference's, of the cells: coarse, then a cell at a time around the best */
static void
hdr_align_frame(const struct isp_hdr_frame *ref, struct isp_hdr_frame *fr, int g1, int g2, double ratio)
{
	int best_dx = 0, best_dy = 0, k = (int)(ratio * 256 + 0.5);
	uint64_t best = UINT64_MAX;

	if (k < 1) {
		k = 1;
	}
	for (int dy = -HDR_ALIGN_CELLS; dy <= HDR_ALIGN_CELLS; dy += HDR_ALIGN_COARSE) {
		for (int dx = -HDR_ALIGN_CELLS; dx <= HDR_ALIGN_CELLS; dx += HDR_ALIGN_COARSE) {
			uint64_t sad = hdr_sad(ref, fr, g1, g2, dx, dy, k, HDR_SAD_COARSE);

			if (sad < best) {
				best = sad;
				best_dx = dx;
				best_dy = dy;
			}
		}
	}
	for (int dy = best_dy - HDR_ALIGN_COARSE; dy <= best_dy + HDR_ALIGN_COARSE; dy++) {
		for (int dx = best_dx - HDR_ALIGN_COARSE; dx <= best_dx + HDR_ALIGN_COARSE; dx++) {
			uint64_t sad = hdr_sad(ref, fr, g1, g2, dx, dy, k, HDR_SAD_FINE);

			if (sad < best) {
				best = sad;
				best_dx = dx;
				best_dy = dy;
			}
		}
	}
	fr->dx = 2 * best_dx;           /* (a cell is two pixels) */
	fr->dy = 2 * best_dy;
}

/*
 * The light the tone curve takes for white: the 99.5 % point of what the frames see across the middle of
 * the frame, each frame's light scaled to the reference's and a frame that clipped there left out. A
 * sky's brightest cloud, a lamp's filament: the curve's shoulder is under them rather than through them.
 */
static void
hdr_white(struct isp_hdr_stack *stack, const struct isp *isp, int g1, int g2)
{
	enum { BINS = 512 };
	const struct isp_hdr_frame *ref = &stack->frame[stack->ref];
	const struct hakios_camera_frame *f = &ref->f;
	int32_t cells_w = (int32_t)(f->width / 2), cells_h = (int32_t)(f->height / 2);
	double top = (double)HDR_TONE_TOP * LUT_WHITE, white;
	uint32_t hist[BINS];
	uint64_t total = 0, above = 0;

	memset(hist, 0, sizeof(hist));
	for (int32_t cy = cells_h / 4; cy < cells_h - cells_h / 4; cy += 8) {
		for (int32_t cx = cells_w / 4; cx < cells_w - cells_w / 4; cx += 8) {
			double best = 0;

			for (uint32_t j = 0; j < stack->n; j++) {
				const struct isp_hdr_frame *fr = &stack->frame[j];
				int32_t fx = cx + fr->dx / 2, fy = cy + fr->dy / 2;
				int32_t v;

				if (fx < 0 || fx >= cells_w || fy < 0 || fy >= cells_h) {
					continue;
				}
				v = hdr_cell_green(fr->raw + (size_t)fy * 2 * f->stride, f->stride, (uint32_t)fx, (int)f->black, g1, g2);
				if (v >= WHITE * 95 / 100) {
					continue;       /* (clipped in that frame: no telling how much light there was) */
				}
				{
					double light = (double)v * (LUT_WHITE / (double)WHITE) * isp->wb[1] * isp->digital * fr->scale;

					best = light > best ? light : best;
				}
			}
			if (best > 0) {
				int bin = (int)(best / top * BINS);

				hist[bin < 0 ? 0 : bin > BINS - 1 ? BINS - 1 : bin]++;
				total++;
			}
		}
	}
	white = LUT_WHITE;
	for (int i = BINS - 1; i >= 0; i--) {
		above += hist[i];
		if (total > 0 && above * 200 >= total) {
			white = (double)(i + 1) / BINS * top;
			break;
		}
	}
	white = white < 0.5 * LUT_WHITE ? 0.5 * LUT_WHITE : white > 0.95 * top ? 0.95 * top : white;
	stack->white = (float)white;
}

/*
 * The tone curve: the merged light, in the reference frame's codes above black, to 8 bits -- the shadows
 * lifted by a gamma (a face's shading, what the shorter exposures have of a dark room), then a shoulder
 * from the knee (a sky's clouds, a lamp's centre) that never reaches white but approaches it, then the
 * stills' own gamma table, with the tone's S-curve and the highlight roll-off in it.
 */
static void
hdr_tone_build(struct isp_hdr_stack *stack, const struct isp *isp)
{
	double white = stack->white > 0 ? stack->white : LUT_WHITE;
	double lift = 1 / (1 + (double)isp->hdr.shadows * isp->hdr.tone);
	double knee = 1 - 0.5 * (double)isp->hdr.highlights;

	knee = knee < 0.4 ? 0.4 : knee > 0.95 ? 0.95 : knee;
	for (int i = 0; i < HDR_TONE_N; i++) {
		double x = (double)i / (HDR_TONE_STEP * white), t;

		if (!(x > 0)) {
			t = 0;
		} else {
			x = pow(x, lift);
			if (x <= knee) {
				t = x;
			} else {
				t = knee + (1 - knee) * (1 - exp(-(x - knee) / (1 - knee)));
			}
		}
		t = t < 0 ? 0 : t > 1 ? 1 : t;
		stack->tone[i] = isp->gamma_still[(int)(t * LUT_WHITE + 0.5)];
	}
}

/*
 * Everything the merge needs of the bracket, once per photograph and before the pieces: which frame the
 * others are brought to (the middle exposure of the three -- neither the noisiest nor the soonest
 * clipped), each frame's light over that one's, each frame's shift from it, and the tone curve.
 */
void
isp_hdr_stack_align(struct isp *isp, struct isp_hdr_stack *stack)
{
	double exposure[ISP_HDR_FRAMES];
	int g1 = -1, g2 = -1, r, b;
	uint32_t ref;

	if (stack == NULL || stack->n == 0) {
		return;
	}
	cell_places(stack->frame[0].f.bayer, &r, &b);
	for (int i = 0; i < 4; i++) {
		if (i != r && i != b) {
			if (g1 < 0) {
				g1 = i;
			} else {
				g2 = i;
			}
		}
	}
	for (uint32_t j = 0; j < stack->n; j++) {
		const struct hakios_camera_frame *f = &stack->frame[j].f;

		exposure[j] = (double)f->exposure_lines * (double)f->line_ns * (double)f->gain /
		    (double)(f->gain_unity ? f->gain_unity : 1);
		if (!(exposure[j] > 0)) {
			exposure[j] = 1;
		}
	}
	ref = 0;
	if (stack->n == 2) {
		ref = exposure[1] > exposure[0] ? 1 : 0;
	} else if (stack->n > 2) {
		for (uint32_t j = 0; j < stack->n; j++) {
			bool below = false, above = false;

			for (uint32_t k = 0; k < stack->n; k++) {
				if (k != j && exposure[k] < exposure[j]) {
					below = true;
				}
				if (k != j && exposure[k] > exposure[j]) {
					above = true;
				}
			}
			if (below && above) {
				ref = j;
				break;
			}
		}
	}
	stack->ref = ref;
	for (uint32_t j = 0; j < stack->n; j++) {
		stack->frame[j].scale = (float)(exposure[ref] / exposure[j]);
		stack->frame[j].dx = 0;
		stack->frame[j].dy = 0;
		stack->frame[j].mean = (float)hdr_mean_green(&stack->frame[j], g1, g2);
	}
	for (uint32_t j = 0; j < stack->n; j++) {
		if (j == ref || stack->frame[j].mean <= 0 || stack->frame[ref].mean <= 0) {
			continue;
		}
		hdr_align_frame(&stack->frame[ref], &stack->frame[j], g1, g2, stack->frame[ref].mean / stack->frame[j].mean);
	}
	hdr_white(stack, isp, g1, g2);
	hdr_tone_build(stack, isp);
	stack->aligned = true;
}

/* ---- the photograph's Exif and MakerNote ---------------------------------------------------------------- */

#define EXIF_ASCII      2
#define EXIF_SHORT      3
#define EXIF_LONG       4
#define EXIF_RATIONAL   5
#define EXIF_UNDEFINED  7

struct exif_entry {
	uint16_t        tag, type;
	uint32_t        count, value;
};

/* the MakerNote's own buffer: the ISP's values as they were when the picture was made */
struct exif_note {
	uint8_t         b[256];
	size_t          n;
};

static void
exif_bytes(struct isp_exif_blob *b, const void *p, size_t n)
{
	if (!b->ok || b->size + n > b->cap) {
		b->ok = false;
		return;
	}
	memcpy(b->data + b->size, p, n);
	b->size += n;
}

static void
exif_u16(struct isp_exif_blob *b, unsigned v)
{
	uint8_t t[2];

	t[0] = (uint8_t)(v & 255);
	t[1] = (uint8_t)((v >> 8) & 255);
	exif_bytes(b, t, 2);
}

static void
exif_u32(struct isp_exif_blob *b, uint32_t v)
{
	uint8_t t[4];

	t[0] = (uint8_t)(v & 255);
	t[1] = (uint8_t)((v >> 8) & 255);
	t[2] = (uint8_t)((v >> 16) & 255);
	t[3] = (uint8_t)((v >> 24) & 255);
	exif_bytes(b, t, 4);
}

/* an IFD: its entries, then the offset of the next one (0: none) */
static void
exif_ifd(struct isp_exif_blob *b, const struct exif_entry *e, uint32_t n, uint32_t next)
{
	exif_u16(b, n);
	for (uint32_t i = 0; i < n; i++) {
		exif_u16(b, e[i].tag);
		exif_u16(b, e[i].type);
		exif_u32(b, e[i].count);
		exif_u32(b, e[i].value);
	}
	exif_u32(b, next);
}

static void
note_u32(struct exif_note *m, uint32_t v)
{
	uint8_t t[4];

	t[0] = (uint8_t)(v & 255);
	t[1] = (uint8_t)((v >> 8) & 255);
	t[2] = (uint8_t)((v >> 16) & 255);
	t[3] = (uint8_t)((v >> 24) & 255);
	for (int i = 0; i < 4; i++) {
		if (m->n < sizeof(m->b)) {
			m->b[m->n++] = t[i];
		}
	}
}

/* a float of the ISP's state as a signed 16.16 number */
static void
note_fixed(struct exif_note *m, float v)
{
	double d = (double)v * 65536.0;

	d = d < -2147483648.0 ? -2147483648.0 : d > 2147483647.0 ? 2147483647.0 : d;
	note_u32(m, (uint32_t)(int32_t)(d < 0 ? d - 0.5 : d + 0.5));
}

void
isp_exif_blob_free(struct isp_exif_blob *blob)
{
	if (blob == NULL) {
		return;
	}
	free(blob->data);
	blob->data = NULL;
	blob->size = blob->cap = 0;
	blob->ok = false;
}

static size_t
even(size_t n)
{
	return (n + 1) & ~(size_t)1;
}

/*
 * The photograph's Exif APP1 payload: "Exif\0\0", the TIFF header, IFD0 (make, model, orientation,
 * software, the Exif IFD's offset), the Exif IFD (the exposure in seconds, the aperture, the ISO, the
 * focal length and its 35 mm equivalent, the picture's size, sRGB, auto white balance, the frame's
 * version, and the MakerNote), and the MakerNote itself: the sensor's and the ISP's state as the picture
 * was made with it, which nothing else in the file could tell.
 */
bool
isp_exif_app1(const struct isp *isp, const struct hakios_camera_frame *f, const struct isp_stats *st,
    const struct isp_exif *info, const struct isp_hdr_stack *stack, struct isp_exif_blob *blob)
{
	const char *make = info != NULL && info->make != NULL ? info->make : "HakiOS";
	const char *model = info != NULL && info->model != NULL ? info->model : "camera";
	const char *software = "HakiOS camera";
	struct exif_entry ifd0[5], exif[12];
	struct exif_note note;
	size_t make_len = strlen(make) + 1, model_len = strlen(model) + 1, software_len = strlen(software) + 1;
	size_t ifd0_at, exif_at, data_at, make_at, model_at, software_at, exposure_at, fnumber_at, focal_at, note_at, total;
	uint32_t n0 = 0, n1 = 0, iso = 32, f35 = 0, exposure_num = 1, fnumber_num = 28, focal_num = 40;
	double seconds, analog, sensor_mm;

	if (isp == NULL || f == NULL || blob == NULL) {
		return false;
	}
	if (info != NULL && info->pixel_size > 0 && info->focal_length > 0 && f->width > 0) {
		sensor_mm = info->pixel_size * (double)f->width / 1000.0;
		if (sensor_mm > 0) {
			double mm35 = info->focal_length * 36.0 / sensor_mm;

			f35 = (uint32_t)(mm35 + 0.5);
		}
		focal_num = (uint32_t)(info->focal_length * 100 + 0.5);
		if (info->f_number > 0) {
			fnumber_num = (uint32_t)(info->f_number * 10 + 0.5);
		}
	}
	seconds = (double)f->exposure_lines * (double)f->line_ns / 1e9;
	exposure_num = (uint32_t)(seconds * 1e6 + 0.5);
	exposure_num = exposure_num == 0 ? 1 : exposure_num;
	analog = f->gain_unity ? (double)f->gain / f->gain_unity : 1;
	iso = (uint32_t)(32 * analog * (isp->digital > 0 ? isp->digital : 1) + 0.5);
	iso = iso < 1 ? 1 : iso > 65535 ? 65535 : iso;

	/* the MakerNote: this ISP and this frame, as the picture has them */
	memset(&note, 0, sizeof(note));
	for (int i = 0; i < 8; i++) {
		note.b[note.n++] = i < 6 ? (uint8_t)("HakiOS"[i]) : 0;
	}
	note_u32(&note, 1);                                     /* (its version) */
	note_u32(&note, f->sensor);
	note_u32(&note, f->mode);
	note_u32(&note, f->bayer);
	note_u32(&note, f->black);
	note_u32(&note, f->exposure_lines);
	note_u32(&note, f->line_ns);
	note_u32(&note, f->gain);
	note_u32(&note, f->gain_unity);
	note_u32(&note, f->gain_max);
	note_fixed(&note, isp->digital);
	note_fixed(&note, isp->wb[0]);
	note_fixed(&note, isp->wb[1]);
	note_fixed(&note, isp->wb[2]);
	for (int i = 0; i < 9; i++) {
		note_fixed(&note, isp->ccm_plain[i / 3][i % 3]);
	}
	note_fixed(&note, info != NULL ? info->lux_index : 0);
	note_fixed(&note, info != NULL ? info->cct : 0);
	note_fixed(&note, st != NULL ? (float)st->mean[0] : 0);
	note_fixed(&note, st != NULL ? (float)st->mean[1] : 0);
	note_fixed(&note, st != NULL ? (float)st->mean[2] : 0);
	note_u32(&note, isp->hdr.on && stack != NULL ? stack->n : 0);
	note_u32(&note, stack != NULL ? stack->ref : 0);
	for (uint32_t j = 0; j < ISP_HDR_FRAMES; j++) {
		note_fixed(&note, stack != NULL && j < stack->n ? stack->frame[j].scale : 0);
	}
	for (uint32_t j = 0; j < ISP_HDR_FRAMES; j++) {
		note_u32(&note, stack != NULL && j < stack->n ? (uint32_t)(int32_t)stack->frame[j].dx : 0);
	}
	for (uint32_t j = 0; j < ISP_HDR_FRAMES; j++) {
		note_u32(&note, stack != NULL && j < stack->n ? (uint32_t)(int32_t)stack->frame[j].dy : 0);
	}
	note_fixed(&note, stack != NULL ? stack->white : 0);
	note_fixed(&note, isp->hdr.tone);
	note_fixed(&note, isp->hdr.shadows);
	note_fixed(&note, isp->hdr.highlights);
	note_u32(&note, isp->beauty ? 1 : 0);
	note_fixed(&note, isp->look.nr);
	note_fixed(&note, isp->look.sharpen);
	note_fixed(&note, isp->look.lcon);
	note_fixed(&note, isp->look.vibrance);
	note_fixed(&note, isp->look.rolloff);

	/* the layout, from the TIFF header on: IFD0, the Exif IFD, then what does not fit in an entry */
	ifd0_at = 8;
	exif_at = ifd0_at + 2 + 5 * 12 + 4;
	data_at = exif_at + 2 + 12 * 12 + 4;
	make_at = data_at;
	model_at = make_at + even(make_len);
	software_at = model_at + even(model_len);
	exposure_at = software_at + even(software_len);
	fnumber_at = exposure_at + 8;
	focal_at = fnumber_at + 8;
	note_at = focal_at + 8;
	total = 6 + note_at + note.n;

	isp_exif_blob_free(blob);
	if ((blob->data = malloc(total)) == NULL) {
		return false;
	}
	blob->cap = total;
	blob->size = 0;
	blob->ok = true;
	exif_bytes(blob, "Exif\0\0", 6);
	exif_bytes(blob, "II", 2);
	exif_u16(blob, 42);
	exif_u32(blob, (uint32_t)ifd0_at);

	ifd0[n0++] = (struct exif_entry){ 0x010F, EXIF_ASCII, (uint32_t)make_len, (uint32_t)make_at };
	ifd0[n0++] = (struct exif_entry){ 0x0110, EXIF_ASCII, (uint32_t)model_len, (uint32_t)model_at };
	ifd0[n0++] = (struct exif_entry){ 0x0112, EXIF_SHORT, 1, 1 };
	ifd0[n0++] = (struct exif_entry){ 0x0131, EXIF_ASCII, (uint32_t)software_len, (uint32_t)software_at };
	ifd0[n0++] = (struct exif_entry){ 0x8769, EXIF_LONG, 1, (uint32_t)exif_at };
	exif_ifd(blob, ifd0, n0, 0);

	exif[n1++] = (struct exif_entry){ 0x829A, EXIF_RATIONAL, 1, (uint32_t)exposure_at };
	exif[n1++] = (struct exif_entry){ 0x829D, EXIF_RATIONAL, 1, (uint32_t)fnumber_at };
	exif[n1++] = (struct exif_entry){ 0x8822, EXIF_SHORT, 1, 2 };                    /* (normal program) */
	exif[n1++] = (struct exif_entry){ 0x8827, EXIF_SHORT, 1, iso };
	exif[n1++] = (struct exif_entry){ 0x9000, EXIF_UNDEFINED, 4, 0x30333230u };      /* ("0230") */
	exif[n1++] = (struct exif_entry){ 0x920A, EXIF_RATIONAL, 1, (uint32_t)focal_at };
	exif[n1++] = (struct exif_entry){ 0x927C, EXIF_UNDEFINED, (uint32_t)note.n, (uint32_t)note_at };
	exif[n1++] = (struct exif_entry){ 0xA001, EXIF_SHORT, 1, 1 };                    /* (sRGB) */
	exif[n1++] = (struct exif_entry){ 0xA002, EXIF_LONG, 1, info != NULL ? info->width : f->width };
	exif[n1++] = (struct exif_entry){ 0xA003, EXIF_LONG, 1, info != NULL ? info->height : f->height };
	exif[n1++] = (struct exif_entry){ 0xA403, EXIF_SHORT, 1, 0 };                    /* (auto white balance) */
	exif[n1++] = (struct exif_entry){ 0xA405, EXIF_SHORT, 1, f35 };
	exif_ifd(blob, exif, n1, 0);

	exif_bytes(blob, make, make_len);
	for (size_t i = make_len; i < even(make_len); i++) {
		exif_bytes(blob, "", 1);
	}
	exif_bytes(blob, model, model_len);
	for (size_t i = model_len; i < even(model_len); i++) {
		exif_bytes(blob, "", 1);
	}
	exif_bytes(blob, software, software_len);
	for (size_t i = software_len; i < even(software_len); i++) {
		exif_bytes(blob, "", 1);
	}
	exif_u32(blob, exposure_num);   /* (the exposure, in seconds, over 1e6) */
	exif_u32(blob, 1000000);
	exif_u32(blob, fnumber_num);    /* (the aperture, over 10) */
	exif_u32(blob, 10);
	exif_u32(blob, focal_num);      /* (the focal length in mm, over 100) */
	exif_u32(blob, 100);
	exif_bytes(blob, note.b, note.n);
	return blob->ok && blob->size == total;
}
