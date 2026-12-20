/*
 * Photographic Styles for the cameras' pictures (see camera_isp.c): the eight styles Camera.app's
 * Photographic Styles and Photos' filters give, made by our ISP instead of CoreImage's.
 *
 * Each style is one parametric grade -- the lights' warm/cool gains, a 3x3, a tone curve per channel
 * (toe, shoulder, an S), a saturation per hue band, split toning and skin protection -- evaluated
 * twice: as a 17 x 17 x 17 cube with tetrahedral interpolation (the way CIPhotoEffect3D applies
 * CoreImage's cubes: sRGB in, sRGB out), and as the same model per pixel with the tables the cube is
 * made from. The cube is what the tests hold the model to (they agree within one code), and what a
 * Metal color cube filter can be handed as it is.
 *
 * Skin protection is in the model, not around it: a node whose hue is in 15 to 45 degrees (BT.601's
 * Cb, Cr) gets the saturation of a much gentler grade and its luma is kept from the curve's toe and
 * shoulder, so a face keeps its own colour and its shape while the sky and the greens around it take
 * the style.
 *
 * The style is off unless cam_style= says otherwise (0, the default: every picture is the one it was
 * before, byte for byte), and on the fly it follows /var/mobile/Library/Preferences/com.hakios.camera.plist:
 * isp_style_reload() reads it again when its modification time moves, so a style changes without a
 * restart of mediaserverd or a reboot.
 */
#ifndef CAMERA_STYLE_H
#define CAMERA_STYLE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define STYLE_DIM       17              /* (the cube's nodes each way: 17 x 17 x 17, as CoreImage's) */
#define STYLE_NODES     (STYLE_DIM * STYLE_DIM * STYLE_DIM)
#define STYLE_PRESETS   9
#define STYLE_PREFS     "/var/mobile/Library/Preferences/com.hakios.camera.plist"

/*
 * A style's grade. Everything after the matrix is done on that matrix's light, so the fields read as
 * a photographer's notes: the light's warmth, how the tone curve's ends sit, how much of each hue's
 * saturation to keep, what colour the shadows and the lights lean to, and how much a face is spared.
 */
struct style_params {
	const char      *name;
	float           wb[3];          /* linear-light gains, red and blue around a green of 1 (warmth) */
	float           m[9];           /* 3x3 on linear sRGB, rows summing to 1 (hue and purity) */
	float           toe;            /* 0: none; the deep end's curve, v^(1/(1 + 0.9 * toe)) */
	float           shoulder;       /* 0: none; the top's, tanh(v * k) / tanh(k), k = 1 + 2.2 * shoulder */
	float           contrast;       /* 0: none; smoothstep blended into the tone, v + c * (ss(v) - v) */
	float           saturation;     /* 1: none; every hue's */
	float           vibrancy;       /* 0: none; what has little chroma takes the most of it */
	float           band[6];        /* per-hue saturation deltas, red, yellow, green, cyan, blue, magenta */
	float           shadow_tint[3]; /* added to the shadows' light (linear, small: -0.02 to 0.02) */
	float           high_tint[3];   /* the same for the lights */
	float           skin;           /* 0: none; 1: a face's hue keeps its colour and its contrast whole */
	float           bw;             /* 0: colour; 1: monochrome (the luma's own weights) */
	float           bw_mix[3];      /* the monochrome's weights, red, green, blue */
	float           vignette;       /* 0: none; how much darker the corners are (0.12: 12 % at the corner) */
};

/* the presets (cam_style=1 is index 0, cam_style=9 is index 8); NULL for one that does not exist */
const struct style_params *style_params_get(int preset);

/*
 * The style as the pipeline holds it: the cube, and what the per-pixel path reads -- the tone curve
 * per channel, the sRGB and the linear tables, the hues' saturation, the tints. All of it in the
 * integer form the inner loop wants.
 */
#define STYLE_CURVE     1024            /* (the tone and the inverse sRGB tables: 10 bits in, 8 bits out) */
struct isp_style {
	bool            on;
	bool            lut;            /* true: the cube (isp_style_pixel()); false: the tables (isp_style_pixel_fast()) */
	int             preset;
	float           strength;       /* 0 to 1, the style's own amount (a strength of 0: off) */
	float           skin;           /* 0 to 1, how much a face is spared (the preset's, or the plist's) */
	float           vignette;
	/* the cube: sRGB in, sRGB out, 6 fractional bits, R, G and B at each node's three entries */
	uint16_t        *cube;
	/* the per-pixel path's tables */
	uint8_t         curve[3][STYLE_CURVE];  /* linear light in (10 bits) to sRGB 8 bits, the tone included */
	uint16_t        lin[256];               /* sRGB 8 bits to linear 12 bits */
	uint16_t        inv[STYLE_CURVE];       /* linear light (10 bits) to sRGB 8 bits, no tone */
	uint8_t         sat_map[256];           /* the saturation at a chroma (Cb, Cr in 16 x 16 bins), 128 is 1.0 */
	uint8_t         skin_map[256];          /* how much of that chroma is a face, 255 is a face */
	int16_t         tint_shadow[3];         /* in linear 12-bit steps, added by (1 - Y) squared */
	int16_t         tint_high[3];           /* the same by Y squared */
	int32_t         m[9];                   /* the 3x3 in linear 12-bit light */
	int32_t         luma[3];                /* the luma's weights, 12 bits */
	bool            bw;
	uint32_t        dim;
	uint32_t        stride_y, stride_z;     /* (STYLE_DIM, STYLE_DIM * STYLE_DIM) */
};

struct isp_style *isp_style_new(void);
void isp_style_free(struct isp_style *s);
/*
 * The style preset (0 to STYLE_PRESETS - 1) at an amount (1: the preset's own); preset 0 with
 * strength 1 is the first preset, so the caller passes preset + 1 for cam_style=1..9 and 0 for none.
 * The cube and the tables are made again only when something changed. False if it is off.
 */
bool isp_style_configure(struct isp_style *s, int preset, float strength);
/*
 * The plist read again if its file changed since the last look (no more than every 200 ms of the
 * caller's clock): Enabled, Style (0 to 8, or a name), Strength, Skin, Vignette. False if nothing was
 * read: the style stays what it was. Nothing is read while the style is off.
 */
bool isp_style_reload(struct isp_style *s, int64_t now_ns);
/*
 * The plist's Style (0 to 8; -1 if it names none) and its Hold (1: the style is the plist's and
 * Camera.app's sliders do not move it), for inject_media.c's FigCaptureSemanticStyle getters.
 */
int isp_style_prefs_preset(void);
int isp_style_prefs_hold(void);
/* the cube as CoreImage's CIColorCube wants it: RGBA float, 17 x 17 x 17, R fastest */
float *isp_style_cube_rgba(const struct isp_style *s, float *out);

/*
 * One pixel of the picture through the style, 8-bit sRGB in and out. Tetrahedral interpolation of the
 * cube (Kasson's six cases, the one CoreImage's cubes are interpolated with), plus a dither of less
 * than half a code from the pixel's place: a gradient keeps its slope through 8 bits instead of
 * landing on the same code for a run of pixels.
 */
static inline void
isp_style_pixel(const struct isp_style *s, uint8_t rgb[3], uint32_t x, uint32_t y)
{
	const uint32_t d = s->dim - 1;
	const uint32_t k = (d * 65536u + 127u) / 255u;
	uint32_t ir = (uint32_t)rgb[0] * k, ig = (uint32_t)rgb[1] * k, ib = (uint32_t)rgb[2] * k;
	uint32_t r0 = ir >> 16, g0 = ig >> 16, b0 = ib >> 16;
	float fr = (float)(ir & 0xffff) * (1.0f / 65536.0f);
	float fg = (float)(ig & 0xffff) * (1.0f / 65536.0f);
	float fb = (float)(ib & 0xffff) * (1.0f / 65536.0f);
	const uint16_t *lut = s->cube;
	uint32_t at, i0, i1, i2, i3;
	float w0, w1, w2, w3;

	r0 = r0 > d - 1 ? d - 1 : r0;
	g0 = g0 > d - 1 ? d - 1 : g0;
	b0 = b0 > d - 1 ? d - 1 : b0;
	at = b0 * s->stride_z + g0 * s->stride_y + r0;
	if (fr > fg) {
		if (fg > fb) {
			i0 = at; i1 = at + 1; i2 = at + s->stride_y + 1; i3 = at + s->stride_z + s->stride_y + 1;
			w0 = 1 - fr; w1 = fr - fg; w2 = fg - fb; w3 = fb;
		} else if (fr > fb) {
			i0 = at; i1 = at + 1; i2 = at + s->stride_z + 1; i3 = at + s->stride_z + s->stride_y + 1;
			w0 = 1 - fr; w1 = fr - fb; w2 = fb - fg; w3 = fg;
		} else {
			i0 = at; i1 = at + s->stride_z; i2 = at + s->stride_z + 1; i3 = at + s->stride_z + s->stride_y + 1;
			w0 = 1 - fb; w1 = fb - fr; w2 = fr - fg; w3 = fg;
		}
	} else {
		if (fr > fb) {
			i0 = at; i1 = at + s->stride_y; i2 = at + s->stride_y + 1; i3 = at + s->stride_z + s->stride_y + 1;
			w0 = 1 - fg; w1 = fg - fr; w2 = fr - fb; w3 = fb;
		} else if (fg > fb) {
			i0 = at; i1 = at + s->stride_y; i2 = at + s->stride_y + s->stride_z; i3 = at + s->stride_z + s->stride_y + 1;
			w0 = 1 - fg; w1 = fg - fb; w2 = fb - fr; w3 = fr;
		} else {
			i0 = at; i1 = at + s->stride_z; i2 = at + s->stride_z + s->stride_y; i3 = at + s->stride_z + s->stride_y + 1;
			w0 = 1 - fb; w1 = fb - fg; w2 = fg - fr; w3 = fr;
		}
	}
	/* (the dither: a quarter of a code either way, off the pixel's place -- below a code, after the rounding) */
	{
		float dth = (float)((int32_t)((x + 3 * y) & 3) - 2) * 0.125f;

		for (int c = 0; c < 3; c++) {
			float v = w0 * lut[3 * i0 + c] + w1 * lut[3 * i1 + c] + w2 * lut[3 * i2 + c] + w3 * lut[3 * i3 + c] + dth;

			rgb[c] = (uint8_t)(v > 16383 ? 255 : v < 0 ? 0 : (int)(v * (1.0f / 64.0f) + 0.5f));
		}
	}
}

/*
 * The same style per pixel, without the cube: the tables the cube was made from. This is the path the
 * preview and the photographs take by default (cam_style_lut=0): three lookups into sRGB's curve to
 * linear, the 3x3, one tone-curve lookup per channel (10 bits of the linear value), the saturation from
 * the chroma map with a face's own held near 1.08, the split toning, and sRGB's inverse. About 20
 * operations a pixel, no gathers and no branches but the maps' -- the cost is in the report
 * (answers/t02_cam_iphone_styles_filters.md), measured on a 12 MP frame.
 */
static inline void
isp_style_pixel_fast(const struct isp_style *s, uint8_t rgb[3], uint32_t x, uint32_t y)
{
	static const int8_t dth_tbl[4] = { -1, 0, 0, 1 };
	const int32_t dth = dth_tbl[(x + 3 * y) & 3];
	int32_t l0 = s->lin[rgb[0]], l1 = s->lin[rgb[1]], l2 = s->lin[rgb[2]];
	int32_t r = (s->m[0] * l0 + s->m[1] * l1 + s->m[2] * l2) >> 12;
	int32_t g = (s->m[3] * l0 + s->m[4] * l1 + s->m[5] * l2) >> 12;
	int32_t b = (s->m[6] * l0 + s->m[7] * l1 + s->m[8] * l2) >> 12;
	int32_t yy, cb, cr, at, sat, sk, near, q, t, sw;
	uint32_t i0, i1, i2;

	r = r < 0 ? 0 : r > 4095 ? 4095 : r;
	g = g < 0 ? 0 : g > 4095 ? 4095 : g;
	b = b < 0 ? 0 : b > 4095 ? 4095 : b;
	yy = (int32_t)s->luma[0] * r + (int32_t)s->luma[1] * g + (int32_t)s->luma[2] * b;
	yy >>= 12;
	yy = yy < 0 ? 0 : yy > 4095 ? 4095 : yy;
	/* (the chroma, Cb and Cr in 12-bit light's steps, in the 16 x 16 map's bins) */
	cb = ((b - yy) >> 3) + 128;
	cr = ((r - yy) >> 3) + 128;
	cb = cb < 0 ? 0 : cb > 255 ? 255 : cb;
	cr = cr < 0 ? 0 : cr > 255 ? 255 : cr;
	at = ((cr >> 4) << 4) | (cb >> 4);
	sat = s->sat_map[at];
	sk = s->skin_map[at];
	near = sat < 138 ? sat : 138;                    /* (1.08 * 128) */
	sat += (int32_t)sk * (near - sat) / 255;
	if (s->bw) {
		r = g = b = yy;
		sat = 0;
		sk = 0;
	}
	i0 = (uint32_t)r >> 2;
	i1 = (uint32_t)g >> 2;
	i2 = (uint32_t)b >> 2;
	/* (the tone's curve in sRGB, with a face's own blended back toward sRGB identity s->inv[]) */
	sw = sk * 60 / 255;                     /* f15x: 23% blend preserves natural face & room contrast */
	t = s->curve[0][i0];
	r = (t * (255 - sw) + (int32_t)s->inv[i0] * sw) / 255;
	t = s->curve[1][i1];
	g = (t * (255 - sw) + (int32_t)s->inv[i1] * sw) / 255;
	t = s->curve[2][i2];
	b = (t * (255 - sw) + (int32_t)s->inv[i2] * sw) / 255;
	/* (the saturation: an 8-bit sRGB's chroma about its luma) */
	yy = (299 * r + 587 * g + 114 * b) / 1000;
	if (sat != 128) {
		r = yy + ((r - yy) * sat + 64) / 128;
		g = yy + ((g - yy) * sat + 64) / 128;
		b = yy + ((b - yy) * sat + 64) / 128;
	}
	/* (the split toning, by how much of the pixel is shadow or light, in linear light's steps) */
	q = (yy * yy * s->tint_high[0]) / 255;
	q = (q + ((255 - yy) * (255 - yy) * s->tint_shadow[0]) / 255) / 256;
	r += q;
	q = (yy * yy * s->tint_high[1]) / 255;
	q = (q + ((255 - yy) * (255 - yy) * s->tint_shadow[1]) / 255) / 256;
	g += q;
	q = (yy * yy * s->tint_high[2]) / 255;
	q = (q + ((255 - yy) * (255 - yy) * s->tint_shadow[2]) / 255) / 256;
	b += q;
	r = r + dth < 0 ? 0 : r + dth > 255 ? 255 : r + dth;
	g = g + dth < 0 ? 0 : g + dth > 255 ? 255 : g + dth;
	b = b + dth < 0 ? 0 : b + dth > 255 ? 255 : b + dth;
	rgb[0] = (uint8_t)r;
	rgb[1] = (uint8_t)g;
	rgb[2] = (uint8_t)b;
}

/*
 * The vignette's gain at (x, y) of a picture w by h, 256 is no gain (230 is 10 % darker). A gain by
 * place, so it is not in the cube: the row loops of camera_isp.c call it where they know the picture's
 * size (render_line(), full_line()). The presets ship without a vignette (vignette 0) until those calls
 * are in: a table must not claim a look the renderer does not give (answers/t02, section 6).
 */
static inline uint32_t
isp_style_vignette(const struct isp_style *s, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
	if (s->vignette <= 0 || w == 0 || h == 0) {
		return 256;
	}
	{
		float dx = ((float)x + 0.5f) / (float)w * 2 - 1, dy = ((float)y + 0.5f) / (float)h * 2 - 1;
		float r2 = (dx * dx + dy * dy) * 0.55f;

		return (uint32_t)(256.0f - 96.0f * s->vignette * (r2 > 1 ? 1 : r2));
	}
}

#endif /* CAMERA_STYLE_H */
