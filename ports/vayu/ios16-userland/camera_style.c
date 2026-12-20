/*
 * The photographic styles' model, its cube, its tables, and the plist that picks one (see
 * camera_style.h). Everything here is the same grade written twice: once as floats, over the cube's
 * 4913 nodes, and once as the integer tables the per-pixel path reads, made by running the same
 * floats over each table's entries. The two agree to within a code (the tests of tools/stylecheck
 * hold them to it), so which one a picture takes is a question of speed, not of look.
 *
 * The grade, in this order, on linear light (sRGB's primaries):
 *
 *   1. the light's warmth: wb, a gain on red and blue around a green of 1;
 *   2. the 3x3: hue and purity (rows sum to 1, so a neutral stays neutral and the white balance's
 *      work is not undone);
 *   3. monochrome, if the style is (bw_mix's weights, and no chroma after this);
 *   4. the tone per channel: the toe (v^(1/(1+0.9 toe)) blended in by 0.5 toe), the shoulder
 *      (tanh(v k)/tanh(k) blended in by 0.6 shoulder), then the S (smoothstep blended in by contrast).
 *      Each blend is convex -- (1-a) v + a g(v) with 0 <= a <= 1 and g monotone -- so the curve cannot
 *      fold back on itself, which is what a lifted toe and a rolled shoulder do when they are added
 *      instead of blended;
 *   5. skin protection: where the hue is 15 to 45 degrees (BT.601's Cb, Cr) the curve is blended back
 *      toward identity by 0.55 skin and the saturation is held near 1.08 -- a face keeps its shape
 *      and its colour while the background takes the style;
 *   6. saturation per hue: saturation + vibrancy * (1 - the chroma) scaled per hue by band[] -- the
 *      greens' and the sky's own, so a Vibrant can lift them without touching a face;
 *   7. split toning: the shadows lean by shadow_tint * (1 - Y)^2, the lights by high_tint * Y^2;
 *   8. the strength: the grade blended with what came in, in linear light.
 *
 * The vignette is not in the grade: it is a gain by place, and the cube has no place in it (the
 * renderer puts it on the row, see camera_isp.c's isp_style_vignette_row()).
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "camera_style.h"

/* (a preset's name as the plist may spell it) */
static const char *const preset_names[STYLE_PRESETS] = {
	"natural", "rich", "vibrant", "warmgold", "gcam", "leica", "fuji", "portra", "noir",
};

/*
 * The eight styles. The numbers are the grade each name stands for, in the order the header lists:
 * the warmth, the 3x3, the toe, the shoulder, the S, the saturation, the vibrancy, the hues'
 * saturation (red, yellow, green, cyan, blue, magenta), the shadows' and the lights' tint, the skin,
 * the monochrome and its weights, the vignette.
 */
static const struct style_params presets[STYLE_PRESETS] = {
	/* 0: iPhone Natural (Smart HDR): the reference, a clean neutral with a soft shoulder */
	{ "iPhone Natural (Smart HDR)",
	  { 1.000f, 1.000f, 1.000f },
	  { 1.02f, -0.01f, -0.01f, -0.01f, 1.02f, -0.01f, 0.00f, -0.02f, 1.02f },
	  0.06f, 0.30f, 0.16f, 1.04f, 0.10f,
	  { 0.02f, 0.03f, 0.01f, -0.02f, -0.04f, 0.00f },
	  { 0.0000f, 0.0000f, 0.0002f }, { 0.0004f, 0.0002f, -0.0006f },
	  0.85f, 0.0f, { 0.30f, 0.59f, 0.11f }, 0.0f },
	/* 1: iPhone Rich Contrast: deep shadows, packed microcontrast, restrained saturation */
	{ "iPhone Rich Contrast",
	  { 1.000f, 1.000f, 1.000f },
	  { 1.04f, -0.02f, -0.02f, -0.02f, 1.05f, -0.03f, -0.01f, -0.02f, 1.03f },
	  0.22f, 0.35f, 0.42f, 0.94f, 0.06f,
	  { 0.04f, 0.02f, -0.02f, -0.06f, -0.08f, 0.00f },
	  { -0.0010f, -0.0012f, 0.0002f }, { 0.0022f, 0.0014f, -0.0004f },
	  0.90f, 0.0f, { 0.30f, 0.59f, 0.11f }, 0.0f },
	/* 2: iPhone Vibrant: the sky and the greens, a face's hue spared */
	{ "iPhone Vibrant",
	  { 1.000f, 1.000f, 1.000f },
	  { 1.05f, -0.03f, -0.02f, -0.03f, 1.06f, -0.03f, -0.02f, -0.03f, 1.05f },
	  0.04f, 0.45f, 0.22f, 1.16f, 0.22f,
	  { 0.06f, 0.10f, 0.14f, 0.50f, 0.46f, 0.02f },
	  { 0.0000f, 0.0000f, 0.0006f }, { 0.0010f, 0.0008f, -0.0018f },
	  1.00f, 0.0f, { 0.30f, 0.59f, 0.11f }, 0.0f },
	/* 3: iPhone Warm Gold: a golden light that leaves a face's yellow alone */
	{ "iPhone Warm Gold",
	  { 1.045f, 1.000f, 0.940f },
	  { 1.03f, 0.00f, -0.03f, 0.00f, 1.02f, -0.02f, -0.02f, -0.01f, 1.03f },
	  0.08f, 0.60f, 0.18f, 1.02f, 0.10f,
	  { 0.05f, -0.06f, -0.05f, -0.10f, -0.12f, 0.02f },
	  { 0.0012f, 0.0006f, -0.0006f }, { 0.0030f, 0.0018f, -0.0012f },
	  1.00f, 0.0f, { 0.30f, 0.59f, 0.11f }, 0.0f },
	/* 4: GCam Natural HDR+: the Pixel's sharpness, clean lifted shadows, neutral white */
	{ "GCam Natural HDR+",
	  { 1.000f, 1.000f, 1.000f },
	  { 1.03f, -0.02f, -0.01f, -0.02f, 1.04f, -0.02f, -0.01f, -0.02f, 1.03f },
	  -0.18f, 0.75f, 0.30f, 1.06f, 0.14f,
	  { 0.02f, 0.02f, 0.04f, 0.12f, 0.10f, 0.00f },
	  { 0.0012f, 0.0018f, 0.0022f }, { 0.0006f, 0.0004f, 0.0000f },
	  0.90f, 0.0f, { 0.30f, 0.59f, 0.11f }, 0.0f },
	/* 5: Leica Authentic: a film's density, a deep black, muted greens, warm flesh, a vignette */
	{ "Leica Authentic",
	  { 1.012f, 1.000f, 0.988f },
	  { 1.06f, -0.03f, -0.03f, -0.02f, 1.05f, -0.03f, -0.03f, -0.02f, 1.05f },
	  0.26f, 0.30f, 0.50f, 0.90f, 0.04f,
	  { 0.10f, -0.04f, -0.22f, -0.18f, -0.10f, 0.02f },
	  { -0.0018f, -0.0012f, 0.0004f }, { 0.0034f, 0.0022f, -0.0002f },
	  0.95f, 0.0f, { 0.30f, 0.59f, 0.11f }, 0.0f },   /* (the vignette: see isp_style_vignette()) */
	/* 6: Fuji Classic Chrome: a cyan sky, muted greens, soft contrast, warm lights */
	{ "Fuji Classic Chrome",
	  { 1.006f, 1.000f, 1.004f },
	  { 1.02f, -0.02f, 0.00f, -0.01f, 1.02f, -0.01f, 0.02f, -0.02f, 1.00f },
	  0.10f, 0.42f, 0.26f, 0.88f, 0.02f,
	  { -0.10f, -0.14f, -0.26f, 0.34f, 0.28f, -0.06f },
	  { -0.0006f, 0.0004f, 0.0010f }, { 0.0028f, 0.0014f, -0.0008f },
	  0.90f, 0.0f, { 0.30f, 0.59f, 0.11f }, 0.0f },
	/* 7: Kodak Portra 400: a portrait's pastel, the shadows velvet, the skin peach */
	{ "Kodak Portra 400",
	  { 1.018f, 1.000f, 0.996f },
	  { 1.02f, -0.01f, -0.01f, -0.01f, 1.02f, -0.01f, -0.01f, -0.01f, 1.02f },
	  0.04f, 0.72f, 0.12f, 0.92f, 0.08f,
	  { 0.08f, 0.02f, -0.12f, -0.16f, -0.12f, 0.02f },
	  { 0.0016f, 0.0008f, 0.0004f }, { 0.0036f, 0.0020f, -0.0002f },
	  1.00f, 0.0f, { 0.30f, 0.59f, 0.11f }, 0.04f },
	/* 8: Apple Noir B&W: a high-contrast black and white, the red lifted, a rich grey */
	{ "Apple Noir B&W",
	  { 1.000f, 1.000f, 1.000f },
	  { 1.10f, -0.05f, -0.05f, -0.05f, 1.10f, -0.05f, -0.05f, -0.05f, 1.10f },
	  0.30f, 0.25f, 0.55f, 1.00f, 0.00f,
	  { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f },
	  { -0.0022f, -0.0022f, -0.0022f }, { 0.0030f, 0.0030f, 0.0032f },
	  0.60f, 1.0f, { 0.42f, 0.50f, 0.08f }, 0.0f },
};

const struct style_params *
style_params_get(int preset)
{
	return preset < 0 || preset >= STYLE_PRESETS ? NULL : &presets[preset];
}

/* ---- sRGB's curve, both ways (the tables and the cube are made with these) --------------------------------- */

static float
srgb_decode(float v)
{
	return v <= 0.04045f ? v / 12.92f : powf((v + 0.055f) / 1.055f, 2.4f);
}

static float
srgb_encode(float v)
{
	v = v < 0 ? 0 : v > 1 ? 1 : v;
	return v <= 0.0031308f ? 12.92f * v : 1.055f * powf(v, 1 / 2.4f) - 0.055f;
}

static float
smoothstep(float v)
{
	return v * v * (3 - 2 * v);
}

/*
 * The hue of a colour in degrees: HSV's, 0 red, 60 the yellows, 120 the greens, 180 the cyans, 240 the
 * blues, 300 the magentas. (A face's hue there is 15 to 45 degrees -- a warm mid tone of 0.80, 0.62,
 * 0.50 is 24 -- which is the window Apple's and Qualcomm's skin masks use; Cb and Cr's own angle puts
 * it elsewhere and cannot be compared to those numbers.)
 */
static float
hue_deg(float r, float g, float b)
{
	float mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
	float mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
	float d = mx - mn, h;

	if (d <= 1e-6f) {
		return 0;
	}
	if (mx == r) {
		h = 60.0f * (g - b) / d;
	} else if (mx == g) {
		h = 60.0f * (2.0f + (b - r) / d);
	} else {
		h = 60.0f * (4.0f + (r - g) / d);
	}
	return h < 0 ? h + 360.0f : h;
}

/* how much of a colour is skin: 1 in the window, a cosine's taper either side of it, by its chroma and its light */
static float
skin_weight(float r, float g, float b)
{
	float cb = -0.168736f * r - 0.331264f * g + 0.5f * b;
	float cr = 0.5f * r - 0.418688f * g - 0.081312f * b;
	float mag = sqrtf(cb * cb + cr * cr);
	float y = 0.299f * r + 0.587f * g + 0.114f * b;
	float h, w, lo = 15.0f, hi = 45.0f, ramp = 10.0f;

	if (y < 0.04f || y > 0.97f || mag < 0.015f || mag > 0.34f) {
		return 0;
	}
	h = hue_deg(r, g, b);
	if (h >= lo && h <= hi) {
		w = 1;
	} else {
		float d = h < lo ? lo - h : h - hi;

		w = d >= ramp ? 0 : 0.5f + 0.5f * cosf((float)M_PI * d / ramp);
	}
	/* (a very saturated "skin" is a red flower or a wood: less of it) */
	if (mag > 0.22f) {
		w *= 1 - (mag - 0.22f) / 0.12f * 0.6f;
	}
	return w < 0 ? 0 : w > 1 ? 1 : w;
}

/* the per-hue saturation of the 3x3's chroma: band[] by the hue, smooth between the six */
static float
hue_band(const float band[6], float h)
{
	static const float at[6] = { 0.0f, 60.0f, 120.0f, 180.0f, 240.0f, 300.0f };
	float x = h / 60.0f;
	int i = (int)x, j;
	float t;

	i = i < 0 ? 0 : i > 5 ? 5 : i;
	j = (i + 1) % 6;
	t = x - (float)i;
	if (t < 0) {
		t = 0;
	}
	(void)at;
	return band[i] * (1 - t) + band[j] * t;
}

/*
 * The grade itself: linear light in, linear light out. strength is the style's own amount, skin_scale
 * the plist's say over how much a face is spared (1: the preset's). The forward one takes the two
 * tints and the band[] as they are; the tables are made by running it over their entries, so there is
 * one definition of each style and the cube and the tables cannot drift apart.
 */
static void
style_grade(const struct style_params *pp, float strength, float skin_scale, const float in[3], float out[3])
{
	float c[3], y, ch[3], s, w, mag, m2;
	float r_enc, g_enc, b_enc;

	for (int i = 0; i < 3; i++) {
		float v = in[i];

		/* 1. the light's warmth, 2. the 3x3 */
		c[i] = (pp->m[i * 3] * in[0] * pp->wb[0] + pp->m[i * 3 + 1] * in[1] * pp->wb[1] +
		    pp->m[i * 3 + 2] * in[2] * pp->wb[2]);
		(void)v;
	}
	y = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
	if (pp->bw > 0) {
		float mono = pp->bw_mix[0] * c[0] + pp->bw_mix[1] * c[1] + pp->bw_mix[2] * c[2];

		for (int i = 0; i < 3; i++) {
			c[i] += pp->bw * (mono - c[i]);
		}
		y = mono;
	}
	r_enc = srgb_encode(c[0]);
	g_enc = srgb_encode(c[1]);
	b_enc = srgb_encode(c[2]);
	w = pp->skin > 0 ? skin_weight(r_enc, g_enc, b_enc) * pp->skin * skin_scale : 0;
	w = w < 0 ? 0 : w > 1 ? 1 : w;
	/* 4. the tone per channel: toe, shoulder, the S -- each blended, so none of them can fold */
	for (int i = 0; i < 3; i++) {
		float v = c[i], t;

		if (v < 0) {
			v = 0;
		}
		t = v;
		if (pp->toe != 0) {
			float g = powf(t + 1e-6f, 1.0f / (1.0f + 0.9f * pp->toe));

			t = t + 0.5f * pp->toe * (g - t);
		}
		if (pp->shoulder > 0) {
			float k = 1.0f + 2.2f * pp->shoulder;
			float g = tanhf(k * t) / tanhf(k);

			t = t + 0.6f * pp->shoulder * (g - t);
		}
		if (pp->contrast != 0) {
			float ss = smoothstep(t > 1 ? 1 : t);

			t = t + pp->contrast * (ss - t);
		}
		/* 5. a face keeps its curve */
		c[i] = t + (0.55f * w) * (v - t);
	}
	if (pp->bw >= 1) {
		y = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
	}
	/* 6. the saturation, per hue, what has little chroma taking the most of the vibrancy */
	if (pp->bw < 1) {
		float y2 = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
		float h;

		y = y2;
		mag = 0;
		for (int i = 0; i < 3; i++) {
			float d = c[i] - y2;

			mag += d * d;
		}
		mag = sqrtf(mag);
		r_enc = srgb_encode(c[0]);
		g_enc = srgb_encode(c[1]);
		b_enc = srgb_encode(c[2]);
		h = hue_deg(r_enc, g_enc, b_enc);
		s = pp->saturation * (1 + pp->vibrancy * (1 - (mag > 0.5f ? 0.5f : mag) * 2)) *
		    (1 + hue_band(pp->band, h));
		/* (a face's hue: near its own colour, whatever the style) */
		m2 = s < 1.08f ? s : 1.08f;
		s = s + w * (m2 - s);
		for (int i = 0; i < 3; i++) {
			c[i] = y + s * (c[i] - y);
		}
		/* 7. the split toning, by how much of the pixel is shadow or light */
		ch[0] = (1 - y) * (1 - y);
		ch[1] = y * y;
		for (int i = 0; i < 3; i++) {
			c[i] += pp->shadow_tint[i] * ch[0] + pp->high_tint[i] * ch[1];
		}
	} else {
		for (int i = 0; i < 3; i++) {
			c[i] = y;
		}
		ch[0] = (1 - y) * (1 - y);
		m2 = y * y;
		for (int i = 0; i < 3; i++) {
			c[i] += pp->shadow_tint[i] * ch[0] + pp->high_tint[i] * m2;
		}
	}
	/* 8. the strength, and out */
	for (int i = 0; i < 3; i++) {
		out[i] = in[i] + strength * (c[i] - in[i]);
	}
}

/* ---- the tables the per-pixel path reads ------------------------------------------------------------------ */

static int32_t
q12(float v)
{
	return (int32_t)(v * 4096.0f + (v < 0 ? -0.5f : 0.5f));
}

static void
style_build_tables(struct isp_style *s, const struct style_params *pp)
{
	float skin = s->skin > 0 ? s->skin : pp->skin;

	for (int i = 0; i < 256; i++) {
		s->lin[i] = (uint16_t)(srgb_decode((float)i / 255.0f) * 4095.0f + 0.5f);
	}
	for (int i = 0; i < STYLE_CURVE; i++) {
		float lin = (float)i / (STYLE_CURVE - 1);
		float t = lin, k, g;

		s->inv[i] = (uint16_t)(srgb_encode(lin) * 255.0f + 0.5f);
		/* Apply the tone curve once (toe -> shoulder -> S-contrast), then blend by style strength. */
		if (pp->toe != 0) {
			g = powf(t + 1e-6f, 1.0f / (1.0f + 0.9f * pp->toe));
			t = t + 0.5f * pp->toe * (g - t);
		}
		if (pp->shoulder > 0) {
			k = 1.0f + 2.2f * pp->shoulder;
			g = tanhf(k * t) / tanhf(k);
			t = t + 0.6f * pp->shoulder * (g - t);
		}
		if (pp->contrast != 0) {
			float ss = smoothstep(t > 1 ? 1 : t);

			t = t + pp->contrast * (ss - t);
		}
		t = lin + s->strength * (t - lin);
		s->curve[0][i] = s->curve[1][i] = s->curve[2][i] = (uint8_t)(srgb_encode(t) * 255.0f + 0.5f);
	}
	for (int i = 0; i < 9; i++) {
		float id = (i % 4 == 0) ? 1.0f : 0.0f;
		s->m[i] = q12(id + s->strength * (pp->m[i] * pp->wb[i % 3] - id));
	}
	s->luma[0] = q12(pp->bw >= 1 ? pp->bw_mix[0] : 0.2126f);
	s->luma[1] = q12(pp->bw >= 1 ? pp->bw_mix[1] : 0.7152f);
	s->luma[2] = q12(pp->bw >= 1 ? pp->bw_mix[2] : 0.0722f);
	s->bw = pp->bw >= 1;
	for (int i = 0; i < 3; i++) {
		s->tint_shadow[i] = (int16_t)(pp->shadow_tint[i] * 256.0f * s->strength);
		s->tint_high[i] = (int16_t)(pp->high_tint[i] * 256.0f * s->strength);
	}
	/* the two maps: the saturation at a chroma, and how much of that chroma is a face */
	for (int iy = 0; iy < 16; iy++) {
		for (int ix = 0; ix < 16; ix++) {
			float cb = ((float)ix + 0.5f) / 16.0f - 0.5f;
			float cr = ((float)iy + 0.5f) / 16.0f - 0.5f;
			float mag = sqrtf(cb * cb + cr * cr);
			/* (the bin's colour back from its chroma at a middle light, for its hue) */
			float y = 0.5f;
			float rr = y + 1.402f * cr;
			float bb = y + 1.772f * cb;
			float gg = (y - 0.299f * rr - 0.114f * bb) / 0.587f;
			float h = hue_deg(rr, gg, bb);
			float sk = 0, sat;
			if (mag >= 0.015f && mag <= 0.34f) {
				float d = h < 15.0f ? 15.0f - h : h > 45.0f ? h - 45.0f : 0;

				sk = d > 10.0f ? 0 : d == 0 ? 1 : 0.5f + 0.5f * cosf((float)M_PI * d / 10.0f);
				if (mag > 0.22f) {
					sk *= 1 - (mag - 0.22f) / 0.12f * 0.6f;
				}
			}
			{
				float base_sat = pp->saturation * (1 + pp->vibrancy * (1 - (mag > 0.5f ? 0.5f : mag) * 2)) *
				    (1 + hue_band(pp->band, h));
				sat = 1.0f + s->strength * (base_sat - 1.0f);
			}
			if (sk > 0) {
				float near = sat < 1.08f ? sat : 1.08f;

				sat = sat + sk * skin * (near - sat);
			}
			sat = sat < 0 ? 0 : sat > 2 ? 2 : sat;
			s->sat_map[iy * 16 + ix] = (uint8_t)(sat * 128.0f + 0.5f);
			s->skin_map[iy * 16 + ix] = (uint8_t)(sk * skin * 200.0f + 0.5f);
		}
	}
}

/* ---- the cube --------------------------------------------------------------------------------------------- */

static void
style_build_cube(struct isp_style *s, const struct style_params *pp)
{
	const uint32_t d = s->dim - 1;
	float skin = s->skin > 0 ? s->skin : pp->skin;

	if (s->cube == NULL) {
		s->cube = malloc(sizeof(uint16_t) * 3 * STYLE_NODES);
		if (s->cube == NULL) {
			return;
		}
	}
	for (uint32_t b = 0; b <= d; b++) {
		for (uint32_t g = 0; g <= d; g++) {
			for (uint32_t r = 0; r <= d; r++) {
				float in[3], out[3];
				uint32_t at = (b * s->stride_z + g * s->stride_y + r) * 3;

				in[0] = srgb_decode((float)r / (float)d);
				in[1] = srgb_decode((float)g / (float)d);
				in[2] = srgb_decode((float)b / (float)d);
				style_grade(pp, s->strength, skin, in, out);
				for (int c = 0; c < 3; c++) {
					float v = srgb_encode(out[c]) * 255.0f * 64.0f;

					s->cube[at + c] = (uint16_t)(v < 0 ? 0 : v > 16383.0f ? 16383.0f : v + 0.5f);
				}
			}
		}
	}
}

struct isp_style *
isp_style_new(void)
{
	struct isp_style *s = calloc(1, sizeof(*s));

	if (s == NULL) {
		return NULL;
	}
	s->dim = STYLE_DIM;
	s->stride_y = STYLE_DIM;
	s->stride_z = STYLE_DIM * STYLE_DIM;
	s->skin = -1;           /* (the preset's, until the plist says otherwise) */
	s->vignette = -1;
	return s;
}

void
isp_style_free(struct isp_style *s)
{
	if (s == NULL) {
		return;
	}
	free(s->cube);
	free(s);
}

bool
isp_style_configure(struct isp_style *s, int preset, float strength)
{
	const struct style_params *pp;

	if (s == NULL) {
		return false;
	}
	if (preset < 0 || preset >= STYLE_PRESETS || strength <= 0) {
		s->on = false;
		return false;
	}
	pp = &presets[preset];
	strength = strength > 1 ? 1 : strength;
	if (s->on && s->preset == preset && s->strength == strength && s->curve[0][0] != 0) {
		return true;            /* (the same style at the same amount: nothing to do) */
	}
	s->preset = preset;
	s->strength = strength;
	s->on = true;
	if (s->skin < 0) s->skin = pp->skin;     /* f15x: honor preset's skin value (0.85) */
	s->vignette = s->vignette < 0 ? 1.0f : s->vignette;
	style_build_tables(s, pp);
	style_build_cube(s, pp);
	return s->cube != NULL;
}

/* the cube as CIColorCube's data: rgba float, 17 x 17 x 17, R fastest (the order CoreImage's expects) */
float *
isp_style_cube_rgba(const struct isp_style *s, float *out)
{
	if (s == NULL || s->cube == NULL || out == NULL) {
		return NULL;
	}
	for (uint32_t i = 0; i < STYLE_NODES; i++) {
		for (int c = 0; c < 3; c++) {
			out[i * 4 + c] = (float)s->cube[i * 3 + c] / (255.0f * 64.0f);
		}
		out[i * 4 + 3] = 1.0f;
	}
	return out;
}

/* ---- the plist that picks a style: read on the fly, no reboot and no restart --------------------------------- */

struct prefs {
	bool            enabled, enabled_set;
	bool            hold;
	int             preset;         /* -1: not in the file */
	float           strength, skin, vignette;
};

static uint64_t
be_uint(const uint8_t *p, int n)
{
	uint64_t v = 0;

	for (int i = 0; i < n; i++) {
		v = (v << 8) | p[i];
	}
	return v;
}

/* a binary plist's object's count (the low nibble; 0xF: the int object that follows) */
static uint64_t
plist_count(const uint8_t *b, size_t at, size_t end, size_t ref)
{
	uint64_t n = b[at] & 0xF;

	if (n != 0xF) {
		return n;
	}
	at += 1;
	if (at >= end || (b[at] & 0xF0) != 0x10) {
		return 0;
	}
	n = be_uint(b + at + 1, 1 << (b[at] & 0xF));
	(void)ref;
	return n;
}

/* the top dictionary's value for one of the keys we know, as a double (a string's first digit out of it) */
static bool
plist_lookup(const uint8_t *b, size_t n, const char *key, double *out, int *kind)
{
	size_t tail = n - 32, table, top, nb, rb, nobjects;
	uint8_t osize, rsize;

	if (n < 40 || memcmp(b, "bplist00", 8) != 0) {
		return false;
	}
	osize = b[n - 26];
	rsize = b[n - 25];
	nobjects = (size_t)be_uint(b + n - 24, 8);
	top = (size_t)be_uint(b + n - 16, 8);
	table = (size_t)be_uint(b + n - 8, 8);
	if (osize == 0 || rsize == 0 || top >= nobjects || table >= tail) {
		return false;
	}
#define OBJ(i)  be_uint(b + table + (size_t)(i) * osize, osize)
	{
		size_t at = (size_t)OBJ(top), count;
		const uint8_t *k;

		if (at >= tail || (b[at] & 0xF0) != 0xD0) {
			return false;
		}
		count = plist_count(b, at, tail, rsize);
		if (count == 0 || at + 1 + 2 * count * rsize > tail) {
			return false;
		}
		for (size_t i = 0; i < count; i++) {
			size_t kat = (size_t)OBJ(be_uint(b + at + 1 + i * rsize, rsize));
			size_t vat = (size_t)OBJ(be_uint(b + at + 1 + (count + i) * rsize, rsize));
			size_t klen;

			if (kat >= tail || vat >= tail || (b[kat] & 0xF0) != 0x50) {
				continue;
			}
			klen = (size_t)plist_count(b, kat, tail, rsize);
			k = b + kat + 1 + ((b[kat] & 0xF) == 0xF ? 2 : 0);
			if (klen != strlen(key) || memcmp(k, key, klen) != 0) {
				continue;
			}
			switch (b[vat] & 0xF0) {
			case 0x10:              /* an int */
				*out = (double)be_uint(b + vat + 1, 1 << (b[vat] & 0xF));
				*kind = 'i';
				return true;
			case 0x20: {            /* a real */
				uint8_t tmp[8];
				int size = 1 << (b[vat] & 0xF);

				memset(tmp, 0, sizeof(tmp));
				if (size == 8) {
					memcpy(tmp, b + vat + 1, 8);
					{
						uint64_t bits = be_uint(tmp, 8);
						double d;

						memcpy(&d, &bits, 8);
						*out = d;
					}
				} else if (size == 4) {
					uint32_t bits;
					float f;

					memcpy(tmp, b + vat + 1, 4);
					bits = (uint32_t)be_uint(tmp, 4);
					memcpy(&f, &bits, 4);
					*out = f;
				} else {
					*out = 0;
				}
				*kind = 'f';
				return true;
			}
			case 0x80:              /* true, false, null */
				*out = (b[vat] & 0xF) == 8 || (b[vat] & 0xF) == 9 ? 1 : 0;
				*kind = 'b';
				return true;
			case 0x50: {            /* a string: a number in it, or a preset's name */
				size_t len = (size_t)plist_count(b, vat, tail, rsize);
				char tmp[32];
				size_t i;

				if (len >= sizeof(tmp)) {
					len = sizeof(tmp) - 1;
				}
				memcpy(tmp, b + vat + 1 + ((b[vat] & 0xF) == 0xF ? 2 : 0), len);
				tmp[len] = 0;
				for (i = 0; i < len && (tmp[i] < '0' || tmp[i] > '9') && tmp[i] != '-'; i++) {
				}
				*out = tmp[i] == 0 ? 0 : strtod(tmp + i, NULL);
				*kind = 's';
				return true;
			}
			default:
				return false;
			}
		}
	}
#undef OBJ
	return false;
}

/* the XML one too (a file written by hand); the first of what the key names */
static bool
xml_lookup(const char *text, const char *key, double *out, int *kind)
{
	char pat[64];
	const char *p, *v;

	snprintf(pat, sizeof(pat), "<key>%s</key>", key);
	p = strstr(text, pat);
	if (p == NULL) {
		return false;
	}
	p += strlen(pat);
	v = strchr(p, '<');
	if (v == NULL) {
		return false;
	}
	*out = strtod(v + 1, NULL);
	*kind = strncmp(v, "<true", 5) == 0 ? 'b' : strncmp(v, "<real", 5) == 0 ? 'f' :
	    strncmp(v, "<string", 7) == 0 ? 's' : 'i';
	if (*kind == 'b') {
		*out = 1;
	}
	if (*kind == 's') {
		*out = 0;
	}
	return true;
}

/* the style's name in the file, as a preset: -1 if it is not one we have */
static int
preset_by_name(const char *text, const char *key)
{
	char pat[64];
	const char *p;

	snprintf(pat, sizeof(pat), "<key>%s</key>", key);
	p = strstr(text, pat);
	if (p == NULL) {
		return -1;
	}
	p += strlen(pat);
	for (int i = 0; i < STYLE_PRESETS; i++) {
		if (strstr(p, preset_names[i]) != NULL) {
			return i;
		}
	}
	return -1;
}

static bool
prefs_read(struct prefs *pr)
{
	static uint8_t *buffer;
	static size_t have;
	struct stat st;
	int fd;
	ssize_t got;
	bool ok = false;

	memset(pr, 0, sizeof(*pr));
	pr->preset = -1;
	pr->strength = 1;
	pr->skin = -1;
	pr->vignette = -1;
	fd = open(STYLE_PREFS, O_RDONLY);
	if (fd < 0) {
		return false;
	}
	if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > (1 << 20)) {
		close(fd);
		return false;
	}
	if ((size_t)st.st_size + 1 > have) {
		uint8_t *p = realloc(buffer, (size_t)st.st_size + 1);

		if (p == NULL) {
			close(fd);
			return false;
		}
		buffer = p;
		have = (size_t)st.st_size + 1;
	}
	got = read(fd, buffer, (size_t)st.st_size);
	close(fd);
	if (got != st.st_size) {
		return false;
	}
	buffer[got] = 0;
	if (got > 8 && memcmp(buffer, "bplist00", 8) == 0) {
		double v;
		int kind;

		if (plist_lookup(buffer, (size_t)got, "Enabled", &v, &kind)) {
			pr->enabled = v != 0;
			pr->enabled_set = true;
			ok = true;
		}
		if (plist_lookup(buffer, (size_t)got, "Style", &v, &kind)) {
			pr->preset = kind == 's' ? (int)v : (int)(v + 0.5);
			if (pr->preset < 0 || pr->preset >= STYLE_PRESETS) {
				pr->preset = -1;
			}
			ok = true;
		}
		if (plist_lookup(buffer, (size_t)got, "Hold", &v, &kind)) {
			pr->hold = v != 0;
			ok = true;
		}
		if (plist_lookup(buffer, (size_t)got, "Strength", &v, &kind)) {
			pr->strength = (float)v;
			ok = true;
		}
		if (plist_lookup(buffer, (size_t)got, "Skin", &v, &kind)) {
			pr->skin = (float)v;
			ok = true;
		}
		if (plist_lookup(buffer, (size_t)got, "Vignette", &v, &kind)) {
			pr->vignette = (float)v;
			ok = true;
		}
	} else {
		double v;
		int kind;
		char *text = (char *)buffer;

		if (xml_lookup(text, "Enabled", &v, &kind)) {
			pr->enabled = v != 0;
			pr->enabled_set = true;
			ok = true;
		}
		if (preset_by_name(text, "Style") >= 0) {
			pr->preset = preset_by_name(text, "Style");
			ok = true;
		} else if (xml_lookup(text, "Style", &v, &kind)) {
			pr->preset = (int)(v + 0.5);
			if (pr->preset < 0 || pr->preset >= STYLE_PRESETS) {
				pr->preset = -1;
			}
			ok = true;
		}
		if (xml_lookup(text, "Hold", &v, &kind)) {
			pr->hold = v != 0;
			ok = true;
		}
		if (xml_lookup(text, "Strength", &v, &kind)) {
			pr->strength = (float)v;
			ok = true;
		}
		if (xml_lookup(text, "Skin", &v, &kind)) {
			pr->skin = (float)v;
			ok = true;
		}
		if (xml_lookup(text, "Vignette", &v, &kind)) {
			pr->vignette = (float)v;
			ok = true;
		}
	}
	return ok;
}

/*
 * The plist read again when its modification time (or its size) moved, and no more often than every
 * 200 ms: the style changes under the running mediaserverd, and a preview shows it a frame or two
 * later. Enabled 0 turns it off; Style is the preset's number or its name; Strength, Skin and Vignette
 * override the preset's own. No key is read while there is nothing to read.
 */
bool
isp_style_reload(struct isp_style *s, int64_t now_ns)
{
	static int64_t last_check;
	static int64_t last_mtime;
	static long last_size;
	struct stat st;
	struct prefs pr;

	if (s == NULL) {
		return false;
	}
	if (now_ns - last_check < 200 * 1000 * 1000LL) {
		return false;
	}
	last_check = now_ns;
	if (stat(STYLE_PREFS, &st) != 0) {
		return false;
	}
	if (st.st_mtime == last_mtime && st.st_size == last_size) {
		return false;
	}
	last_mtime = st.st_mtime;
	last_size = (long)st.st_size;
	if (!prefs_read(&pr)) {
		return false;
	}
	if (pr.enabled_set && !pr.enabled) {
		s->on = false;
		return true;
	}
	if (pr.preset >= 0) {
		s->preset = pr.preset;
	}
	if (pr.skin >= 0) {
		s->skin = pr.skin;
	}
	if (pr.vignette >= 0) {
		s->vignette = pr.vignette;
	}
	if (s->preset < 0) {
		return false;
	}
	return isp_style_configure(s, s->preset, pr.strength > 0 ? pr.strength : s->strength);
}

/* the plist's Style and Hold, for the semantic style's getters (inject_media.c); no state is kept here */
int
isp_style_prefs_preset(void)
{
	struct prefs pr;

	return prefs_read(&pr) ? pr.preset : -1;
}

int
isp_style_prefs_hold(void)
{
	struct prefs pr;

	return prefs_read(&pr) && pr.hold ? 1 : 0;
}
