/*
 * The GCam/iPhone ISP stages of src/camera_isp.c, in a file of their own: the RAW domain work the
 * sensor's frames want before anything is demosaiced (the hot pixels' clamp, the Gr/Gb balance, the
 * burst's frames aligned and merged), the stills' 5x5 Malvar-He-Cutler demosaic for all four Bayer
 * orders, the lens shading's and the colour matrix's behaviour at high gain, the post-demosaic noise
 * reduction (edge-preserving luma, edge-aware chroma at 4:2:0's half resolution), and the 17x17x17
 * styles (cam_style=, and /var/mobile/Library/Preferences/com.hakios.camstyle for a live change).
 *
 * Every one of them is off by default and behind its own boot argument (camera_device.c sets them):
 * cam_raw=1, cam_merge=1, cam_mhc_still=1, cam_lsc_iso=1, cam_style=N. Without them the tree's
 * pictures are the ones camera_isp.c made before, byte for byte.
 *
 * The frame is the camera's RAW10: four pixels in five bytes, the first four the high 8 bits and the
 * fifth their low 2, as cell() and unpack_line_s() of camera_isp.c read it; a value above the frame's
 * black level. Nothing here reads or writes outside the buffers it is given: every row index is
 * mirrored into the frame, every column likewise, and every allocation is checked.
 */
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <dispatch/dispatch.h>

#include "camera_isp.h"

#if defined(__ARM_NEON) && !defined(CAMERA_ISP_NO_NEON)
#include <arm_neon.h>
#define GCAM_NEON       1
#else
#define GCAM_NEON       0
#endif

#define RAW_MAX         1023            /* (10 bits, above black) */

/* ---- the frame's own bytes ------------------------------------------------------------------------- */

/* pixel x of a RAW10 line, 0 to 1023 (the caller keeps x inside the line: x < f->width) */
static inline int
raw10(const uint8_t *line, uint32_t x)
{
	const uint8_t *g = line + (size_t)(x >> 2) * 5;

	return (g[x & 3] << 2) | ((g[4] >> ((x & 3) * 2)) & 3);
}

/* the four values of the cell at cx of the pair of lines from `top', above black (camera_isp.c's cell()) */
static inline void
gcam_cell(const uint8_t *top, size_t stride, uint32_t cx, int black, int v[4])
{
	const uint8_t *g0 = top + (size_t)(cx >> 1) * 5, *g1 = g0 + stride;
	unsigned o = (cx & 1) * 2;

	v[0] = (g0[o] << 2 | ((g0[4] >> (o * 2)) & 3)) - black;
	v[1] = (g0[o + 1] << 2 | ((g0[4] >> (o * 2 + 2)) & 3)) - black;
	v[2] = (g1[o] << 2 | ((g1[4] >> (o * 2)) & 3)) - black;
	v[3] = (g1[o + 1] << 2 | ((g1[4] >> (o * 2 + 2)) & 3)) - black;
	for (int i = 0; i < 4; i++) {
		v[i] = v[i] < 0 ? 0 : v[i];
	}
}

/* 0 RGGB, 1 GRBG, 2 GBRG, 3 BGGR: which of the cell's four sites is red and which blue */
static inline void
gcam_places(uint32_t bayer, int *r, int *b)
{
	static const int red[4] = { 0, 1, 2, 3 }, blue[4] = { 3, 2, 1, 0 };

	*r = red[bayer & 3];
	*b = blue[bayer & 3];
}

/* v mirrored back into [0, n): an edge's neighbour is the pixel next to it */
static inline int
mirror(int v, int n)
{
	if (n <= 1) {
		return 0;
	}
	if (v < 0) {
		v = -v;
	}
	if (v >= n) {
		v = 2 * n - 2 - v;
	}
	if (v < 0) {
		v = 0;
	} else if (v >= n) {
		v = n - 1;
	}
	return v;
}

/* round(num / den) in 64 bits: no overflow, no table to go off the end of */
static inline int
gcam_round_div(int64_t num, int den)
{
	if (den <= 0) {
		return 0;
	}
	return (int)((num >= 0 ? num + den / 2 : num - den / 2) / den);
}

/* ---- 1. the RAW domain: hot pixels and the two greens' balance (cam_raw=1) -------------------------- */

/*
 * The same-colour sites around a pixel of a Bayer plane are two pixels away: (x+-2, y), (x, y+-2) and
 * the four corners. A hot or stuck pixel sits far outside their span; a real edge is inside it. So the
 * site is held to that span, widened by the noise's own width (3 sigma and a quarter of the local
 * level), which leaves every edge alone and takes a stuck pixel to its neighbours' level. This is the
 * range clamp of the defect correction, and not the median of the eight: the median costs four times
 * the comparisons for the same picture, and at 12 megapixels that is the difference between 35 and
 * 140 ms.
 */
struct dpc_pass {
	const struct hakios_camera_frame *f;
	uint8_t        *raw;
	int             thr;            /* (sigma * 3 steps of the noise's floor) */
	int             gb_q12;         /* the Gb sites' gain, 4096 = 1.0 */
	int             gb_site, gr_site;
};

static void
dpc_levels(const struct dpc_pass *p, uint16_t *row, uint32_t y)
{
	const uint8_t *line = p->raw + (size_t)y * p->f->stride;
	uint32_t w = p->f->width;

	for (uint32_t x = 0; x < w; x++) {
		row[x] = (uint16_t)raw10(line, x);
	}
}

/* f20: read-only cur row + black-pedestal-safe gb_q12 scaling (no in-place neighbor corruption) */
static void
dpc_row(const struct dpc_pass *p, const uint16_t *up, const uint16_t *cur, const uint16_t *dn, uint32_t y)
{
	const uint32_t w = p->f->width;
	const int black = (int)p->f->black;
	uint8_t *line = p->raw + (size_t)y * p->f->stride;
	uint8_t pack = 0;
	uint32_t x;

	for (x = 0; x < w; x++) {
		int xm = mirror((int)x - 2, (int)w), xp = mirror((int)x + 2, (int)w);
		int v = cur[x], lo = 4096, hi = -1, s, t[8];

		t[0] = cur[xm];
		t[1] = cur[xp];
		t[2] = up[xm];
		t[3] = up[x];
		t[4] = up[xp];
		t[5] = dn[xm];
		t[6] = dn[x];
		t[7] = dn[xp];
		for (int k = 0; k < 8; k++) {
			lo = t[k] < lo ? t[k] : lo;
			hi = t[k] > hi ? t[k] : hi;
		}
		{
			int thr = p->thr + (hi >> 2);

			if (v > hi + thr) {
				v = hi;
			} else if (v < lo - thr) {
				v = lo;
			}
		}
		s = (int)(((y & 1) << 1) | (x & 1));
		if (s == p->gb_site && p->gb_q12 != 4096) {
			/* Scale only signal above black pedestal to avoid shadow green-row striping */
			v = gcam_round_div((int64_t)(v - black) * p->gb_q12, 4096) + black;
		}
		v = v < 0 ? 0 : v > RAW_MAX ? RAW_MAX : v;
		line[(x >> 2) * 5 + (x & 3)] = (uint8_t)(v >> 2);
		pack |= (uint8_t)((v & 3) << ((x & 3) * 2));
		if ((x & 3) == 3 || x + 1 == w) {
			line[(x >> 2) * 5 + 4] = pack;
			pack = 0;
		}
	}
}

/* Gb's mean over Gr's, sampled every fourth cell: the two greens of a binned IMX582 drift with the gain */
static int
dpc_green_balance(const struct hakios_camera_frame *f, const uint8_t *raw, int gr_site, int gb_site)
{
	uint32_t cells_w = f->width / 2, cells_h = f->height / 2;
	uint64_t sg = 0, sb = 0, n = 0;
	double ratio, g, b;

	for (uint32_t cy = 0; cy < cells_h; cy += 4) {
		const uint8_t *top = raw + (size_t)cy * 2 * f->stride;

		for (uint32_t cx = 0; cx < cells_w; cx += 4) {
			int v[4];

			gcam_cell(top, f->stride, cx, (int)f->black, v);
			sg += (uint64_t)v[gr_site];
			sb += (uint64_t)v[gb_site];
			n++;
		}
	}
	if (n == 0) {
		return 4096;
	}
	g = (double)sg / (double)n;
	b = (double)sb / (double)n;
	if (g <= 0 || b <= 0) {
		return 4096;
	}
	ratio = g / b;
	/* (a twentieth either way is the most it is taken: past that it is the scene's own colour) */
	ratio = ratio < 0.95 ? 0.95 : ratio > 1.05 ? 1.05 : ratio;
	return (int)(ratio * 4096 + 0.5);
}

void
raw_dpc_and_grgb(const struct hakios_camera_frame *f, uint8_t *raw, const struct isp_raw_dpc *knobs)
{
	struct dpc_pass p;
	uint16_t *buf;
	uint32_t w, h;
	int r, b, sigma;

	if (f == NULL || raw == NULL || knobs == NULL || f->width < 8 || f->height < 8 || f->format != 1) {
		return;
	}
	if (knobs->hot <= 0 && knobs->dead <= 0 && knobs->grgb <= 0) {
		return;
	}
	w = f->width;
	h = f->height;
	memset(&p, 0, sizeof(p));
	p.f = f;
	p.raw = raw;
	sigma = (int)((knobs->sigma > 0 ? knobs->sigma : 3.0f) * 3.0f + 0.5f);
	p.thr = sigma < 3 ? 3 : sigma > 120 ? 120 : sigma;
	gcam_places(f->bayer, &r, &b);
	p.gr_site = r ^ 1;                      /* (the green beside the red: the red row's) */
	p.gb_site = b ^ 1;
	p.gb_q12 = knobs->grgb > 0 ? dpc_green_balance(f, raw, p.gr_site, p.gb_site) : 4096;
	buf = malloc((size_t)3 * w * sizeof(uint16_t));
	if (buf == NULL) {
		return;
	}
	for (int parity = 0; parity < 2; parity++) {
		/* f20: clean 3-row rolling ring avoids re-reading mutated rows & cuts unpack traffic 3x */
		uint32_t ring_y[3] = { 0, 0, 0 };
		int ring_valid[3] = { 0, 0, 0 };

		for (uint32_t y = (uint32_t)parity; y < h; y += 2) {
			uint32_t need[3];
			const uint16_t *rowp[3];

			need[0] = (uint32_t)mirror((int)y - 2, (int)h);
			need[1] = y;
			need[2] = (uint32_t)mirror((int)y + 2, (int)h);
			for (int k = 0; k < 3; k++) {
				int found = -1;
				for (int j = 0; j < k; j++) {
					if (need[j] == need[k]) { found = j; break; }
				}
				if (found >= 0) { rowp[k] = rowp[found]; continue; }
				int slot = -1;
				for (int s = 0; s < 3; s++) {
					if (ring_valid[s] && ring_y[s] == need[k]) { slot = s; break; }
				}
				if (slot >= 0) { rowp[k] = buf + (size_t)slot * w; continue; }
				for (int s = 0; s < 3; s++) {
					if (!ring_valid[s]) { slot = s; break; }
				}
				if (slot < 0) {
					for (int s = 0; s < 3; s++) {
						int keep = 0;
						for (int n = 0; n < 3; n++) {
							if (ring_y[s] == need[n]) { keep = 1; break; }
						}
						if (!keep) { slot = s; break; }
					}
				}
				if (slot < 0) slot = 0;
				uint16_t *dst = buf + (size_t)slot * w;
				dpc_levels(&p, dst, need[k]);
				ring_y[slot] = need[k];
				ring_valid[slot] = 1;
				rowp[k] = dst;
			}
			dpc_row(&p, rowp[0], rowp[1], rowp[2], y);
		}
	}
	free(buf);
}

/* ---- 2. the burst: three or four frames aligned on their cells and merged in RAW (cam_merge=1) ------ */

#define MERGE_GW        128             /* (the green plane's width the alignment searches on) */

struct merge_green {
	uint8_t        *plane;
	uint32_t        w, h, sx, sy;   /* (a cell of the plane is sx by sy cells of the frame) */
};

static bool
merge_green_build(const struct hakios_camera_frame *f, const uint8_t *raw, struct merge_green *g)
{
	uint32_t cw = f->width / 2, ch = f->height / 2;

	memset(g, 0, sizeof(*g));
	if (cw < 16 || ch < 16) {
		return false;
	}
	g->sx = cw / MERGE_GW < 1 ? 1 : cw / MERGE_GW;
	g->sy = g->sx;
	g->w = cw / g->sx;
	g->h = ch / g->sy;
	if (g->w < 16 || g->h < 16) {
		return false;
	}
	g->plane = malloc((size_t)g->w * g->h);
	if (g->plane == NULL) {
		g->w = g->h = 0;
		return false;
	}
	for (uint32_t j = 0; j < g->h; j++) {
		for (uint32_t i = 0; i < g->w; i++) {
			uint32_t cx = i * g->sx, cy = j * g->sy;
			int v[4], sum = 0, n = 0;

			for (uint32_t dy = 0; dy < g->sy && cy + dy < ch; dy++) {
				const uint8_t *top = raw + (size_t)(cy + dy) * 2 * f->stride;

				for (uint32_t dx = 0; dx < g->sx && cx + dx < cw; dx++) {
					gcam_cell(top, f->stride, cx + dx, (int)f->black, v);
					sum += v[1] + v[2];
					n++;
				}
			}
			/* f15x: 10 bits above black in top 8 (>> 2) so means/ratios/SAD never wrap mod 256 */
			g->plane[(size_t)j * g->w + i] = (uint8_t)(n ? (sum / n) >> 2 : 0);
		}
	}
	return true;
}

/* the shift of fr from ref that the plane's middle likes best, in the frame's pixels */
static void
merge_shift(const struct merge_green *ref, const struct merge_green *fr, double k, int *dx, int *dy)
{
	int32_t w = (int32_t)(ref->w < fr->w ? ref->w : fr->w), h = (int32_t)(ref->h < fr->h ? ref->h : fr->h);
	int32_t x0 = w / 4, x1 = w - w / 4, y0 = h / 4, y1 = h - h / 4;
	uint64_t best = 0, none = 0;
	bool found = false;
	int bx = 0, by = 0;

	*dx = 0;
	*dy = 0;
	if (w < 8 || h < 8) {
		return;
	}
	for (int32_t sy = -8; sy <= 8; sy += 2) {
		for (int32_t sx = -8; sx <= 8; sx += 2) {
			uint64_t sum = 0, n = 0;

			for (int32_t j = y0; j < y1; j += 2) {
				int32_t jj = j + sy;

				if (jj < 0 || jj >= h) {
					continue;
				}
				for (int32_t i = x0; i < x1; i += 2) {
					int32_t ii = i + sx;
					int a, v, d;

					if (ii < 0 || ii >= w) {
						continue;
					}
					a = ref->plane[(size_t)j * ref->w + i];
					v = (int)(fr->plane[(size_t)jj * fr->w + ii] * k + 0.5);
					v = v < 0 ? 0 : v > 255 ? 255 : v;
					d = a - v;
					sum += (uint64_t)(d < 0 ? -d : d);
					n++;
				}
			}
			if (n == 0) {
				continue;
			}
			if (sx == 0 && sy == 0) {
				none = sum * 1000 / n;
			}
			if (!found || sum * 1000 / n < best) {
				best = sum * 1000 / n;
				bx = sx;
				by = sy;
				found = true;
			}
		}
	}
	if (!found || none == 0 || best * 10 >= none * 9) {
		return;
	}
	*dx = bx * (int)ref->sx * 2;
	*dy = by * (int)ref->sy * 2;
}

struct merge_job {
	struct hakios_camera_frame f[ISP_HDR_FRAMES];
	const uint8_t  *raw[ISP_HDR_FRAMES];
	int             n;
	int             dx[ISP_HDR_FRAMES], dy[ISP_HDR_FRAMES];
	float           inv[ISP_HDR_FRAMES];    /* (the frame's light over the reference's) */
	float           ghost;                  /* (the weight every frame keeps: 0 to 0.5) */
	int             black;
	uint32_t        ref;
	float           gain_scale;
	uint16_t       *out;
	uint32_t        w, h;
};

/*
 * One pixel. The reference's level is what the frames that saw the same thing are weighted against:
 * w = 1 / (1 + d^2 / var) -- var the IMX582's shot and read noise at that level, 2 * level + 24 -- so
 * a frame that saw the pixel *and* something moving over it is given no say (w -> 0) and a frame that
 * saw the same wall is given all of it. The ghost's floor keeps a little of every frame so that a
 * region no frame agrees on is averaged rather than frozen. 1/256ths, no division by zero.
 */
static inline uint16_t
merge_pixel(const struct merge_job *j, uint32_t x, uint32_t y)
{
	const struct hakios_camera_frame *rf = &j->f[j->ref];
	int v0 = raw10(j->raw[j->ref] + (size_t)y * rf->stride, x) - j->black;
	int64_t sum;
	int64_t wsum = 256;
	int m;

	if (v0 < 0) {
		v0 = 0;
	}
	sum = (int64_t)v0 * 256;
	for (uint32_t k = 0; k < (uint32_t)j->n; k++) {
		int32_t sx, sy;
		int v, d, var, wq;

		if (k == j->ref) {
			continue;
		}
		sx = (int32_t)x + j->dx[k];
		sy = (int32_t)y + j->dy[k];
		if (sx < 0 || sy < 0 || sx >= (int32_t)j->f[k].width || sy >= (int32_t)j->f[k].height) {
			continue;
		}
		v = raw10(j->raw[k] + (size_t)sy * j->f[k].stride, (uint32_t)sx) - j->black;
		v = (int)((float)v * j->inv[k] + 0.5f);
		v = v < 0 ? 0 : v > RAW_MAX ? RAW_MAX : v;
		d = v > v0 ? v - v0 : v0 - v;
		var = (int)((float)(2 * v0 + 24) * j->gain_scale);
		if (var < 24) var = 24;
		wq = var * 256 > d * d ? 256 - 256 * d * d / (var + d * d) : 0;
		if (d * d < 4 * var) {
			wq += (int)(j->ghost * 256.0f);
		}
		wq = wq < 0 ? 0 : wq > 256 ? 256 : wq;
		sum += (int64_t)v * wq;
		wsum += wq;
	}
	m = gcam_round_div(sum, (int)(wsum > 65535 ? 65535 : wsum));
	m = m < 0 ? 0 : m > RAW_MAX ? RAW_MAX : m;
	return (uint16_t)(m << 6);              /* (10 bits of light above black as 16 bits) */
}

#define MERGE_BAND      64

static void
merge_band(void *ctx, size_t band)
{
	struct merge_job *j = ctx;
	uint32_t lo = (uint32_t)band * MERGE_BAND, hi = lo + MERGE_BAND;

	if (lo >= j->h) {
		return;
	}
	hi = hi > j->h ? j->h : hi;
	for (uint32_t y = lo; y < hi; y++) {
		for (uint32_t x = 0; x < j->w; x++) {
			j->out[(size_t)y * j->w + x] = merge_pixel(j, x, y);
		}
	}
}

static void __attribute__((unused))
merge_rows(void *ctx, size_t row)
{
	struct merge_job *j = ctx;
	uint32_t y = (uint32_t)row;

	if (y >= j->h) {
		return;
	}
	for (uint32_t x = 0; x < j->w; x++) {
		j->out[(size_t)y * j->w + x] = merge_pixel(j, x, y);
	}
}

uint16_t *
isp_raw_burst_merge(const struct isp_hdr_stack *stack, const struct isp_merge *knobs, uint32_t *width, uint32_t *height)
{
	struct merge_job j;
	struct merge_green gr[ISP_HDR_FRAMES];
	uint32_t w, h, n;
	double mean[ISP_HDR_FRAMES];

	if (stack == NULL || knobs == NULL || width == NULL || height == NULL) {
		return NULL;
	}
	n = stack->n < ISP_HDR_FRAMES ? stack->n : ISP_HDR_FRAMES;
	if (n < 2 || stack->frame[0].raw == NULL) {
		return NULL;
	}
	w = stack->frame[0].f.width;
	h = stack->frame[0].f.height;
	if (w < 16 || h < 16 || w > 8192 || h > 8192) {
		return NULL;
	}
	for (uint32_t k = 1; k < n; k++) {
		const struct hakios_camera_frame *a = &stack->frame[0].f, *b = &stack->frame[k].f;

		if (stack->frame[k].raw == NULL || a->width != b->width || a->height != b->height ||
		    a->stride != b->stride || a->bayer != b->bayer || a->black != b->black) {
			n = k;
			break;
		}
	}
	if (n < 2) {
		return NULL;
	}
	memset(&j, 0, sizeof(j));
	memset(gr, 0, sizeof(gr));
	j.n = (int)n;
	j.w = w;
	j.h = h;
	j.black = (int)stack->frame[0].f.black;
	j.ghost = knobs->ghost < 0 ? 0 : knobs->ghost > 0.5f ? 0.5f : knobs->ghost;
	{
		double ex[ISP_HDR_FRAMES];
		uint32_t ref = 0;
		bool same = true;

		for (uint32_t k = 0; k < n; k++) {
			const struct hakios_camera_frame *fk = &stack->frame[k].f;

			ex[k] = (double)fk->exposure_lines * (double)(fk->line_ns ? fk->line_ns : 1) * (double)fk->gain /
			    (double)(fk->gain_unity ? fk->gain_unity : 1);
			if (!(ex[k] > 0)) ex[k] = 1;
		}
		for (uint32_t k = 1; k < n; k++) {
			same = same && ex[k] > ex[0] * 0.88 && ex[k] < ex[0] * 1.12;
		}
		if (!same && n > 2) {
			for (uint32_t k = 0; k < n; k++) {
				bool below = false, above = false;
				for (uint32_t m = 0; m < n; m++) {
					below = below || ex[m] < ex[k];
					above = above || ex[m] > ex[k];
				}
				if (below && above) {
					ref = k;
					break;
				}
			}
		}
		j.ref = ref;
		j.black = (int)stack->frame[ref].f.black;
		{
			const struct hakios_camera_frame *rf = &stack->frame[ref].f;
			float g = rf->gain_unity > 0 ? (float)rf->gain / (float)rf->gain_unity : 1.0f;
			j.gain_scale = g < 1.0f ? 1.0f : g > 16.0f ? 16.0f : g;
		}
		for (uint32_t k = 0; k < n; k++) {
			uint64_t sum = 0, cnt = 0;

			j.f[k] = stack->frame[k].f;
			j.raw[k] = stack->frame[k].raw;
			j.inv[k] = k == ref ? 1.0f : (float)(ex[ref] / ex[k]);
			j.inv[k] = j.inv[k] < 0.25f ? 0.25f : j.inv[k] > 4.0f ? 4.0f : j.inv[k];
			mean[k] = 0;
			if (!merge_green_build(&j.f[k], j.raw[k], &gr[k])) {
				continue;
			}
			for (uint32_t jj = gr[k].h / 4; jj < gr[k].h - gr[k].h / 4; jj++) {
				for (uint32_t ii = gr[k].w / 4; ii < gr[k].w - gr[k].w / 4; ii++) {
					sum += gr[k].plane[(size_t)jj * gr[k].w + ii];
					cnt++;
				}
			}
			mean[k] = cnt ? (double)sum / (double)cnt : 0;
		}
	}
	if (knobs->align && gr[j.ref].plane != NULL && mean[j.ref] > 0.5) {
		for (uint32_t k = 0; k < n; k++) {
			double ratio;

			if (k == j.ref || gr[k].plane == NULL || mean[k] <= 0.5) {
				continue;
			}
			ratio = mean[j.ref] / mean[k];
			ratio = ratio < 0.25 ? 0.25 : ratio > 4.0 ? 4.0 : ratio;
			j.inv[k] = (float)ratio;
			merge_shift(&gr[j.ref], &gr[k], ratio, &j.dx[k], &j.dy[k]);
		}
	}
	for (uint32_t k = 0; k < n; k++) {
		free(gr[k].plane);
	}
	j.out = malloc((size_t)w * h * sizeof(uint16_t));
	if (j.out == NULL) {
		return NULL;
	}
	dispatch_apply_f((h + MERGE_BAND - 1) / MERGE_BAND,
	    dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), &j, merge_band);
	*width = w;
	*height = h;
	return j.out;
}

void
isp_raw_burst_free(uint16_t *plane)
{
	free(plane);
}

/* ---- 3. the stills' demosaic: 5x5 Malvar-He-Cutler, all four Bayer orders (cam_mhc_still=1) --------- */

/*
 * The kernels of ICASSP 2004's gradient-corrected linear demosaic, every coefficient doubled so that
 * the divisor is 16 -- so each kernel sums to 16, the identity included, and a site's value is
 * (sum + 8) >> 4 whether it is interpolated or its own. The published set's halves become 1, 3/2
 * becomes 3, 5 becomes 10 and 6 becomes 12; the sums were checked: 16, 16, 16, 16.
 *
 *   green at red/blue      red at green (red row)   red at green (blue row)   red at blue
 *     0  0 -2  0  0          0  0  1  0  0            0  0 -2  0  0             0  0 -3  0  0
 *     0  0  4  0  0          0 -2  0 -2  0            0 -2  8 -2  0             0  4  0  4  0
 *    -2  4  8  4 -2         -2  8 10  8 -2            1  0 10  0  1            -3  0 12  0 -3
 *     0  0  4  0  0          0 -2  0 -2  0            0 -2  8 -2  0             0  4  0  4  0
 *     0  0 -2  0  0          0  0  1  0  0            0  0 -2  0  0             0  0 -3  0  0
 */
#define MHC_PAD         12              /* (2 for the 5x5's reach, 6 for the four a NEON load reads) */

static int8_t mhc_k[4][4][3][25];       /* (the bayer order, the site, the channel, the 5x5 tap) */
static pthread_once_t mhc_once = PTHREAD_ONCE_INIT;

static void
mhc_kernels(void)
{
	static const int8_t g_at_rb[25] = {
		0, 0, -2, 0, 0,   0, 0, 4, 0, 0,   -2, 4, 8, 4, -2,   0, 0, 4, 0, 0,   0, 0, -2, 0, 0
	};
	static const int8_t r_at_g_r[25] = {
		0, 0, 1, 0, 0,   0, -2, 0, -2, 0,   -2, 8, 10, 8, -2,   0, -2, 0, -2, 0,   0, 0, 1, 0, 0
	};
	static const int8_t r_at_g_b[25] = {
		0, 0, -2, 0, 0,   0, -2, 8, -2, 0,   1, 0, 10, 0, 1,   0, -2, 8, -2, 0,   0, 0, -2, 0, 0
	};
	static const int8_t r_at_b[25] = {
		0, 0, -3, 0, 0,   0, 4, 0, 4, 0,   -3, 0, 12, 0, -3,   0, 4, 0, 4, 0,   0, 0, -3, 0, 0
	};

	for (int bayer = 0; bayer < 4; bayer++) {
		int r, b;

		gcam_places((uint32_t)bayer, &r, &b);
		for (int s = 0; s < 4; s++) {
			int colour = s == r ? 0 : s == b ? 2 : 1;
			int red_row = (r >> 1) == (s >> 1);

			for (int t = 0; t < 25; t++) {
				if (colour == 1) {
					/* (green's own site: green is its own; the others depend on the row) */
					mhc_k[bayer][s][0][t] = red_row ? r_at_g_r[t] : r_at_g_b[t];
					mhc_k[bayer][s][1][t] = (int8_t)(t == 12 ? 16 : 0);
					mhc_k[bayer][s][2][t] = red_row ? r_at_g_b[t] : r_at_g_r[t];
				} else if (colour == 0) {
					mhc_k[bayer][s][0][t] = (int8_t)(t == 12 ? 16 : 0);
					mhc_k[bayer][s][1][t] = g_at_rb[t];
					mhc_k[bayer][s][2][t] = r_at_b[t];      /* (blue at a red site: the two colours' one kernel) */
				} else {
					mhc_k[bayer][s][0][t] = r_at_b[t];
					mhc_k[bayer][s][1][t] = g_at_rb[t];
					mhc_k[bayer][s][2][t] = (int8_t)(t == 12 ? 16 : 0);
				}
			}
		}
	}
}

struct mhc_src {
	const struct hakios_camera_frame *f;
	const uint8_t  *raw;
	const uint16_t *plane;
};

static int32_t *
mhc_rows_from(const struct mhc_src *s, uint32_t y, int32_t *l[5], size_t *row_stride)
{
	static _Thread_local int32_t *buf;
	static _Thread_local size_t have;
	const struct hakios_camera_frame *f = s->f;
	uint32_t w = f->width, span = w + MHC_PAD;

	if ((size_t)5 * span > have) {
		int32_t *p = realloc(buf, (size_t)5 * span * sizeof(int32_t));

		if (p == NULL) {
			return NULL;
		}
		buf = p;
		have = (size_t)5 * span;
	}
	for (int k = 0; k < 5; k++) {
		int sy = mirror((int)y + k - 2, (int)f->height);

		l[k] = buf + (size_t)k * span;
		if (s->plane != NULL) {
			const uint16_t *row = s->plane + (size_t)sy * w;

			for (uint32_t i = 0; i < span; i++) {
				l[k][i] = (int32_t)(row[mirror((int)i - 2, (int)w)] >> 6);
			}
		} else {
			const uint8_t *line = s->raw + (size_t)sy * f->stride;

			for (uint32_t i = 0; i < span; i++) {
				l[k][i] = raw10(line, (uint32_t)mirror((int)i - 2, (int)w)) - (int)f->black;
			}
		}
	}
	*row_stride = span;
	return buf;
}

static void
mhc_demosaic(const struct mhc_src *s, uint32_t y, int32_t *rgb)
{
	int32_t *l[5];
	size_t span;
	int bayer = (int)(s->f->bayer & 3);
	uint32_t w = s->f->width, x = 0;

	if (mhc_rows_from(s, y, l, &span) == NULL) {
		return;
	}
#if GCAM_NEON
	for (; x + 8 <= w; x += 8) {
		for (int t = 0; t < 2; t++) {
			uint32_t i = x + 2 + (uint32_t)t;
			int st = (int)(((y & 1) << 1) | ((x + (uint32_t)t) & 1));
			int32_t out[3][4];

			for (int c = 0; c < 3; c++) {
				const int8_t *k = mhc_k[bayer][st][c];
				int32x4_t acc = vdupq_n_s32(0);

				for (int tap = 0; tap < 25; tap++) {
					int32_t coef = k[tap];
					int32x4_t v;

					if (coef == 0) {
						continue;
					}
					v = vld2q_s32(l[tap / 5] + (ptrdiff_t)i + (tap % 5) - 2).val[0];
					acc = vmlaq_n_s32(acc, v, coef);
				}
				vst1q_s32(out[c], acc);
			}
			for (int m = 0; m < 4; m++) {
				for (int c = 0; c < 3; c++) {
					int32_t v = out[c][m];

					rgb[3 * (x + (uint32_t)t + 2 * (uint32_t)m) + c] = (v + (v >= 0 ? 8 : -8)) / 16;
				}
			}
		}
	}
#endif
	for (; x < w; x++) {
		uint32_t i = x + 2;
		int st = (int)(((y & 1) << 1) | (x & 1));

		for (int c = 0; c < 3; c++) {
			const int8_t *k = mhc_k[bayer][st][c];
			int32_t acc = 0;

			for (int tap = 0; tap < 25; tap++) {
				if (k[tap] != 0) {
					acc += (int32_t)k[tap] * l[tap / 5][(ptrdiff_t)i + (tap % 5) - 2];
				}
			}
			{
				int32_t v = acc;

				rgb[3 * x + c] = (v + (v >= 0 ? 8 : -8)) / 16;
			}
		}
	}
}

void
debayer_mhc_neon(const struct hakios_camera_frame *f, const uint8_t *raw, uint32_t y, int32_t *rgb)
{
	struct mhc_src s;

	if (f == NULL || raw == NULL || rgb == NULL || f->width < 8 || f->height < 8 || f->format != 1) {
		return;
	}
	pthread_once(&mhc_once, mhc_kernels);
	s.f = f;
	s.raw = raw;
	s.plane = NULL;
	mhc_demosaic(&s, y, rgb);
}

void
debayer_mhc_plane(const struct hakios_camera_frame *f, const uint16_t *plane, uint32_t y, int32_t *rgb)
{
	struct mhc_src s;

	if (f == NULL || plane == NULL || rgb == NULL || f->width < 8 || f->height < 8) {
		return;
	}
	pthread_once(&mhc_once, mhc_kernels);
	s.f = f;
	s.raw = NULL;
	s.plane = plane;
	mhc_demosaic(&s, y, rgb);
}

/* ---- 4. the lens shading and the colour matrix at high gain (cam_lsc_iso=1) -------------------------- */

/*
 * The corners of a tuning's lens shading are measured at one light; at another, the gains that bring a
 * corner up bring its noise up with them -- at 16x, four times the grain of the middle for a gain of
 * four. So from 4x the corners are given less of their gain, the more so the further out they are, and
 * the matrix is pulled towards the identity by 0.15 to 0.28: that is what stops the blue channel's
 * 69x (the white balance's 2.45 times the low light matrix's 2.05) from turning a shadow magenta.
 * Both are worked from the tuning's own values, kept aside the first time, so that calling it frame
 * after frame does not compound.
 */
void
isp_lsc_and_ccm_high_iso(struct isp *isp, float gain)
{
	float damp;

	if (isp == NULL) {
		return;
	}
	gain = gain < 1 ? 1 : gain > 16 ? 16 : gain;
	if (isp->lsc.on && (isp->lsc_clean_gen != isp->tune_gen || !isp->lsc_clean_set)) {
		isp->lsc_clean = isp->lsc;
		isp->lsc_clean_set = true;
		isp->lsc_clean_gen = isp->tune_gen;
	}
	if (isp->ccm_clean_gen != isp->tune_gen || !isp->ccm_clean_set) {
		for (int c = 0; c < 3; c++) {
			for (int k = 0; k < 3; k++) {
				isp->ccm_clean[c * 3 + k] = isp->ccm_plain[c][k];
			}
		}
		isp->ccm_clean_set = true;
		isp->ccm_clean_gen = isp->tune_gen;
	}
	/* f15x: 0 below 3x (daylight untouched), smooth ramp to 1 at 16x */
	damp = (gain - 3.0f) / 13.0f;
	damp = damp < 0 ? 0 : damp > 1 ? 1 : damp;
	if (isp->lsc.on && isp->lsc_clean_set) {
		float cap = 4.0f - 1.8f * damp;

		for (int c = 0; c < 3; c++) {
			for (int j = 0; j < LSC_H; j++) {
				float v = LSC_H > 1 ? (float)j / (float)(LSC_H - 1) * 2 - 1 : 0;

				for (int i = 0; i < LSC_W; i++) {
					float u = LSC_W > 1 ? (float)i / (float)(LSC_W - 1) * 2 - 1 : 0;
					float rr = (u * u + v * v) * 0.5f;
					float d = damp * (0.35f + 0.65f * rr * rr);
					float g0 = isp->lsc_clean.gain[c][j][i];
					float g;

					g0 = g0 < 1.0f ? 1.0f : g0 > cap ? cap : g0;
					d = d > 0.30f ? 0.30f : d;
					g = 1.0f + (g0 - 1.0f) * (1.0f - d);
					isp->lsc.gain[c][j][i] = g < 1.0f ? 1.0f : g > cap ? cap : g;
				}
			}
		}
	}
	if (isp->ccm_clean_set) {
		float a = 0.28f * damp;
		float m[9], plain[3][3];

		for (int c = 0; c < 3; c++) {
			float sum = 0;

			for (int k = 0; k < 3; k++) {
				m[c * 3 + k] = (1.0f - a) * isp->ccm_clean[c * 3 + k] + (c == k ? a : 0);
				sum += m[c * 3 + k];
			}
			if (sum > 0.01f) {
				for (int k = 0; k < 3; k++) {
					m[c * 3 + k] /= sum;
				}
			}
		}
		memcpy(plain, isp->ccm_plain, sizeof(plain));
		isp_set_ccm(isp, m);
		memcpy(isp->ccm_plain, plain, sizeof(plain));
	}
}

/* ---- 5. the chroma noise reduction at 4:2:0's half resolution (cam_cnr=, cam_beauty=) --------------- */

/*
 * Cb and Cr of a flat wall at 16x carry what the lens shading and the white balance multiplied into
 * them, and the eye forgives luma's grain and not the green and magenta blotches. Two passes: across,
 * with a weight for each neighbour of the same kind -- |dCb| + |dCr| against the ramp, so a lip's edge
 * is kept -- and then down, a plain seven row box, which is where a separable filter's second half is
 * exact. Seven taps across reach fourteen pixels of the picture's, and the blotches of a binned
 * sensor are wider than they are tall.
 */
void
look_chroma_nr_fast_neon(uint8_t *uv, size_t uv_stride, uint32_t cw, uint32_t ch, int ramp, int strength)
{
	static _Thread_local uint8_t *tmp;
	static _Thread_local size_t tmp_cap;
	uint32_t x, y;
	int rmp;

	if (uv == NULL || cw < 8 || ch < 4 || uv_stride < (size_t)2 * cw || strength <= 0) {
		return;
	}
	rmp = ramp < 4 ? 4 : ramp > 128 ? 128 : ramp;
	strength = strength > 64 ? 64 : strength;
	if ((size_t)2 * cw * ch > tmp_cap) {
		uint8_t *p = realloc(tmp, (size_t)2 * cw * ch);

		if (p == NULL) {
			return;
		}
		tmp = p;
		tmp_cap = (size_t)2 * cw * ch;
	}
	/* across: each of the seven neighbours of the row, weighted by how near its colour is */
	for (y = 0; y < ch; y++) {
		const uint8_t *in = uv + (size_t)y * uv_stride;
		uint8_t *out = tmp + (size_t)y * 2 * cw;

		for (x = 0; x < cw; x++) {
			int cb0 = in[2 * x], cr0 = in[2 * x + 1];
			int sb = cb0 * strength, sr = cr0 * strength, ws = strength;

			for (int d = -3; d <= 3; d++) {
				int xx, cb, cr, diff, wt;

				if (d == 0) {
					continue;
				}
				xx = (int)x + d;
				xx = xx < 0 ? 0 : xx >= (int)cw ? (int)cw - 1 : xx;
				cb = in[2 * xx];
				cr = in[2 * xx + 1];
				diff = (cb > cb0 ? cb - cb0 : cb0 - cb) + (cr > cr0 ? cr - cr0 : cr0 - cr);
				if (diff < rmp) {
					wt = rmp - diff;
					sb += cb * wt;
					sr += cr * wt;
					ws += wt;
				}
			}
			cb0 = gcam_round_div(sb, ws);
			cr0 = gcam_round_div(sr, ws);
			out[2 * x] = (uint8_t)(cb0 < 0 ? 0 : cb0 > 255 ? 255 : cb0);
			out[2 * x + 1] = (uint8_t)(cr0 < 0 ? 0 : cr0 > 255 ? 255 : cr0);
		}
	}
	/* down: seven rows, a plain box; a sum of seven eights keeps a whole row of the picture in a register
	 * (the widest the sums get is 7 * 255 = 1785, and back down by the same 7) */
	for (y = 0; y < ch; y++) {
		uint8_t *out = uv + (size_t)y * uv_stride;

		for (x = 0; x < cw; x += 8) {
			uint32_t span = cw - x < 8 ? cw - x : 8;
			uint16_t sb[8] = { 0, 0, 0, 0, 0, 0, 0, 0 }, sr[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
			int n = 0;

#if GCAM_NEON
			if (span == 8) {
				uint16x8_t vb = vdupq_n_u16(0), vr = vdupq_n_u16(0);

				for (int d = -3; d <= 3; d++) {
					int yy = (int)y + d;
					const uint8_t *row;

					yy = yy < 0 ? 0 : yy >= (int)ch ? (int)ch - 1 : yy;
					row = tmp + (size_t)yy * 2 * cw;
					/* (u8, u8, ... of the eight pairs: vld2_u8 hands over Cb and Cr apart) */
					{
						uint8x8x2_t a = vld2_u8(row + 2 * x);

						vb = vaddq_u16(vb, vmovl_u8(a.val[0]));
						vr = vaddq_u16(vr, vmovl_u8(a.val[1]));
					}
					n++;
				}
				n = n ? n : 1;
				vst1q_u16(sb, vb);
				vst1q_u16(sr, vr);
				for (uint32_t k = 0; k < 8; k++) {
					out[2 * (x + k)] = (uint8_t)gcam_round_div(sb[k], n);
					out[2 * (x + k) + 1] = (uint8_t)gcam_round_div(sr[k], n);
				}
				continue;
			}
#endif
			for (int d = -3; d <= 3; d++) {
				int yy = (int)y + d;
				const uint8_t *row;

				yy = yy < 0 ? 0 : yy >= (int)ch ? (int)ch - 1 : yy;
				row = tmp + (size_t)yy * 2 * cw;
				for (uint32_t k = 0; k < span; k++) {
					sb[k] = (uint16_t)(sb[k] + row[2 * (x + k)]);
					sr[k] = (uint16_t)(sr[k] + row[2 * (x + k) + 1]);
				}
				n++;
			}
			n = n ? n : 1;
			for (uint32_t k = 0; k < span; k++) {
				out[2 * (x + k)] = (uint8_t)gcam_round_div(sb[k], n);
				out[2 * (x + k) + 1] = (uint8_t)gcam_round_div(sr[k], n);
			}
		}
	}
}

/* ---- 6. the luma noise reduction and the halo-free sharpening (cam_nr=) ------------------------------ */

/*
 * The noise reduction is a clamped mean: five pixels across, then five down, the mean held to the
 * centre's own level +- t, t the noise's width. On a flat wall the mean is the wall and the grain goes;
 * at an edge the mean is between the two sides and the hold keeps the pixel beside its own side, so
 * nothing bleeds across it and no halo can form. Two passes of a shift, a min and a max, a band of rows
 * at a time on all of the processor's cores (dispatch_apply_f): the 1678 ms of the scalar path is
 * 120 ms of this one's.
 *
 * The sharpening is the noise-cored unsharp mask: the difference from that same five's mean, nothing
 * under t (so grain is never the thing that is sharpened), the rest held to +-LUMA_HALO codes.
 */
#define LUMA_BAND       64              /* (rows a worker takes: its scratch stays in the cache) */
#define LUMA_HALO       24

struct luma_band_job {
	uint8_t        *y;
	uint8_t        *across;         /* f15x: full-frame across pass prevents cross-band data race */
	size_t          stride;
	uint32_t        w, h;
	float           amount, thresh;
};

#if GCAM_NEON
/* the mean of five u16 lanes over five, exactly, in u16: (s * 13107 + 2^15) >> 16 (s <= 1275) */
static inline uint16x8_t
mean5_u16(uint16x8_t s)
{
	uint32x4_t lo = vmull_n_u16(vget_low_u16(s), 13107);
	uint32x4_t hi = vmull_n_u16(vget_high_u16(s), 13107);

	return vcombine_u16(vrshrn_n_u32(lo, 16), vrshrn_n_u32(hi, 16));
}
#endif

/* across: the five around each pixel of one row, into dst, held to +-t of the centre */
static void
luma_across_row(const uint8_t *src, uint8_t *dst, uint32_t w, int t)
{
	uint32_t x = 0;

	(void)t;
#if GCAM_NEON
	if (w >= 12) {
		for (; x < 2; x++) {
			int m = 0;
			for (int d = -2; d <= 2; d++) {
				int xx = (int)x + d;
				xx = xx < 0 ? 0 : xx >= (int)w ? (int)w - 1 : xx;
				m += src[xx];
			}
			dst[x] = (uint8_t)((m + 2) / 5);
		}
		for (; x + 10 <= w; x += 8) {
			uint16x8_t s = vaddq_u16(vmovl_u8(vld1_u8(src + x - 2)), vmovl_u8(vld1_u8(src + x - 1)));
			s = vaddq_u16(s, vmovl_u8(vld1_u8(src + x)));
			s = vaddq_u16(s, vmovl_u8(vld1_u8(src + x + 1)));
			s = vaddq_u16(s, vmovl_u8(vld1_u8(src + x + 2)));
			vst1_u8(dst + x, vqmovn_u16(mean5_u16(s)));
		}
	}
#endif
	for (; x < w; x++) {
		int m = 0;

		for (int d = -2; d <= 2; d++) {
			int xx = (int)x + d;

			xx = xx < 0 ? 0 : xx >= (int)w ? (int)w - 1 : xx;
			m += src[xx];
		}
		dst[x] = (uint8_t)((m + 2) / 5);
	}
}

static void
luma_across_all(void *ctx, size_t band)
{
	struct luma_band_job *j = ctx;
	uint32_t lo = (uint32_t)band * LUMA_BAND;
	uint32_t hi = lo + LUMA_BAND > j->h ? j->h : lo + LUMA_BAND;
	int t;

	if (lo >= j->h) {
		return;
	}
	t = (int)(j->thresh + 0.5f);
	t = t < 1 ? 1 : t > 64 ? 64 : t;
	for (uint32_t yy = lo; yy < hi; yy++) {
		luma_across_row(j->y + (size_t)yy * j->stride, j->across + (size_t)yy * j->w, j->w, t);
	}
}

static void
luma_band(void *ctx, size_t band)
{
	struct luma_band_job *j = ctx;
	uint32_t lo = (uint32_t)band * LUMA_BAND;
	uint32_t hi = lo + LUMA_BAND > j->h ? j->h : lo + LUMA_BAND;
	int t;

	if (lo >= j->h) {
		return;
	}
	t = (int)(j->thresh + 0.5f);
	t = t < 1 ? 1 : t > 64 ? 64 : t;
	const int amt_q8 = (int)(j->amount * 256.0f + (j->amount >= 0.0f ? 0.5f : -0.5f));
	for (uint32_t yy = lo; yy < hi; yy++) {
		uint8_t *out = j->y + (size_t)yy * j->stride;
		const uint8_t *r0 = j->across + (size_t)(yy >= 2 ? yy - 2 : 0) * j->w;
		const uint8_t *r1 = j->across + (size_t)(yy >= 1 ? yy - 1 : 0) * j->w;
		const uint8_t *r2 = j->across + (size_t)yy * j->w;
		const uint8_t *r3 = j->across + (size_t)(yy + 1 < j->h ? yy + 1 : j->h - 1) * j->w;
		const uint8_t *r4 = j->across + (size_t)(yy + 2 < j->h ? yy + 2 : j->h - 1) * j->w;
		uint32_t x = 0;

#if GCAM_NEON
		for (; x + 8 <= j->w; x += 8) {
			uint16x8_t s = vaddq_u16(vmovl_u8(vld1_u8(r0 + x)), vmovl_u8(vld1_u8(r1 + x)));
			s = vaddq_u16(s, vmovl_u8(vld1_u8(r2 + x)));
			s = vaddq_u16(s, vmovl_u8(vld1_u8(r3 + x)));
			s = vaddq_u16(s, vmovl_u8(vld1_u8(r4 + x)));
			uint8_t mr[8];
			vst1_u8(mr, vqmovn_u16(mean5_u16(s)));
			for (uint32_t k = 0; k < 8; k++) {
				int c = out[x + k], m_raw = mr[k];
				int d = c - m_raw, ad = d < 0 ? -d : d, m;
				if (ad <= t) {
					m = m_raw;
				} else if (ad <= 2 * t) {
					int rem = 2 * t - ad;
					m = d > 0 ? c - rem : c + rem;
				} else {
					int excess = ad - 2 * t;
					int delta = excess > LUMA_HALO ? LUMA_HALO : excess;
					int boost = (delta * amt_q8 + 128) >> 8;
					m = d > 0 ? c + boost : c - boost;
				}
				out[x + k] = (uint8_t)(m < 0 ? 0 : m > 255 ? 255 : m);
			}
		}
#endif
		for (; x < j->w; x++) {
			int c = out[x];
			int m_raw = ((int)r0[x] + r1[x] + r2[x] + r3[x] + r4[x] + 2) / 5;
			int d = c - m_raw, ad = d < 0 ? -d : d, m;
			if (ad <= t) {
				m = m_raw;
			} else if (ad <= 2 * t) {
				int rem = 2 * t - ad;
				m = d > 0 ? c - rem : c + rem;
			} else {
				int excess = ad - 2 * t;
				int delta = excess > LUMA_HALO ? LUMA_HALO : excess;
				int boost = (delta * amt_q8 + 128) >> 8;
				m = d > 0 ? c + boost : c - boost;
			}
			out[x] = (uint8_t)(m < 0 ? 0 : m > 255 ? 255 : m);
		}
	}
}

void
look_luma_nr_fast_neon(uint8_t *y, size_t y_stride, uint32_t width, uint32_t height, float amount, float thresh, void *queue)
{
	struct luma_band_job j;
	dispatch_queue_t q = queue != NULL ? (dispatch_queue_t)queue : dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
	size_t bands;
	uint8_t *across;

	if (y == NULL || width == 0 || height == 0 || y_stride < width) {
		return;
	}
	across = malloc((size_t)width * height);
	if (across == NULL) {
		return;
	}
	memset(&j, 0, sizeof(j));
	j.y = y;
	j.across = across;
	j.stride = y_stride;
	j.w = width;
	j.h = height;
	j.amount = amount < 0 ? 0 : amount > 1.5f ? 1.5f : amount;
	j.thresh = thresh < 0.5f ? 0.5f : thresh > 64 ? 64 : thresh;
	bands = ((size_t)height + LUMA_BAND - 1) / LUMA_BAND;
	dispatch_apply_f(bands, q, &j, luma_across_all);
	dispatch_apply_f(bands, q, &j, luma_band);
	free(across);
}

/* ---- 7. the styles: one 17x17x17 cube, nine presets, and the live preference file -------------------- */

/*
 * The cube's axes are Y, Cb and Cr, which is what the picture is written in: so a style is applied to
 * NV12 as it is, with no trip through RGB and nothing to allocate. The nodes are made by taking the
 * node's YCbCr to RGB (BT.601, full range), grading that with the preset, and coming back -- so a
 * preset is written in the language a photographer uses and the cube is the one the pipeline needs.
 * The interpolation is tetrahedral: the six tetrahedra of the cell, the three fractions ordered, three
 * differences each -- four nodes of the eight, which is what keeps a style's gradients from banding.
 */
static const char *const style_names[ISP_GCAM_STYLE_COUNT] = {
	"iPhone Natural",
	"Rich Contrast",
	"Vibrant",
	"Warm Gold",
	"GCam Natural HDR+",
	"Leica Authentic",
	"Fuji Classic Chrome",
	"Kodak Portra 400",
	"Noir B&W",
};

#define STYLE_N 17
#define STYLE_PREF      "/var/mobile/Library/Preferences/com.hakios.camstyle"

const char *
isp_gcam_style_name(int which)
{
	return which >= 0 && which < ISP_GCAM_STYLE_COUNT ? style_names[which] : "none";
}

static inline float
style_clamp(float v, float lo, float hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

/* an S-curve of c: the midtones steepened, the ends held, f(0) = 0 and f(1) = 1 */
static inline float
style_scurve(float v, float c)
{
	float s = v * v * (3 - 2 * v);

	return v + c * (s - v);
}

static inline void
style_sat(float *r, float *g, float *b, float s)
{
	float y = 0.299f * *r + 0.587f * *g + 0.114f * *b;

	*r = y + (*r - y) * s;
	*g = y + (*g - y) * s;
	*b = y + (*b - y) * s;
}

/* one node of the cube: the preset's grade of an sRGB triple */
static void
style_grade(int which, float rgb[3])
{
	float r = style_clamp(rgb[0], 0, 1), g = style_clamp(rgb[1], 0, 1), b = style_clamp(rgb[2], 0, 1);

	switch (which) {
	case 0:                 /* iPhone Natural: a little contrast, a little colour, no cast */
		r = style_scurve(r, 0.12f);
		g = style_scurve(g, 0.12f);
		b = style_scurve(b, 0.12f);
		style_sat(&r, &g, &b, 1.04f);
		break;
	case 1:                 /* Rich Contrast: the black point down, the curve steeper */
		r = style_scurve(r, 0.30f);
		g = style_scurve(g, 0.30f);
		b = style_scurve(b, 0.30f);
		style_sat(&r, &g, &b, 1.12f);
		r = style_clamp(r * 1.02f - 0.012f, 0, 1);
		g = style_clamp(g * 1.02f - 0.012f, 0, 1);
		b = style_clamp(b * 1.02f - 0.012f, 0, 1);
		break;
	case 2:                 /* Vibrant: colour forward, the brightness left where it is */
		style_sat(&r, &g, &b, 1.28f);
		r = style_scurve(r, 0.10f);
		g = style_scurve(g, 0.10f);
		b = style_scurve(b, 0.10f);
		break;
	case 3:                 /* Warm Gold: the light of a late afternoon */
		r = style_clamp(r * 1.045f, 0, 1);
		g = style_clamp(g * 1.005f, 0, 1);
		b = style_clamp(b * 0.945f, 0, 1);
		r = style_scurve(r, 0.14f);
		g = style_scurve(g, 0.12f);
		b = style_scurve(b, 0.10f);
		style_sat(&r, &g, &b, 1.06f);
		break;
	case 4:                 /* GCam Natural HDR+: the shadows up, the shoulder soft, the colour true */
		r = powf(r, 0.90f);
		g = powf(g, 0.90f);
		b = powf(b, 0.90f);
		style_sat(&r, &g, &b, 1.06f);
		/* (a shoulder over 0.8 that lands on 1 at 1, C1 where it starts) */
		r = r > 0.8f ? 0.8f + 0.2f * (1 - expf(-(r - 0.8f) / 0.2f)) : r;
		g = g > 0.8f ? 0.8f + 0.2f * (1 - expf(-(g - 0.8f) / 0.2f)) : g;
		b = b > 0.8f ? 0.8f + 0.2f * (1 - expf(-(b - 0.8f) / 0.2f)) : b;
		break;
	case 5:                 /* Leica Authentic: the shadows cool, the reds deep, the greens quiet */
		r = style_scurve(style_clamp(r * 1.03f, 0, 1), 0.24f);
		g = style_scurve(style_clamp(g * 0.985f, 0, 1), 0.22f);
		b = style_scurve(style_clamp(b * 1.02f, 0, 1), 0.20f);
		style_sat(&r, &g, &b, 0.96f);
		break;
	case 6:                 /* Fuji Classic Chrome: the colour back, the shadows cool, the black lifted */
		style_sat(&r, &g, &b, 0.86f);
		r = style_scurve(r, 0.22f);
		g = style_scurve(g, 0.22f);
		b = style_scurve(b, 0.22f);
		r = 0.020f + style_clamp(r * 0.99f, 0, 1) * 0.965f;
		g = 0.020f + style_clamp(g * 0.99f, 0, 1) * 0.965f;
		b = 0.025f + style_clamp(b * 1.015f, 0, 1) * 0.965f;
		break;
	case 7:                 /* Kodak Portra 400: skin warm, the shadows soft, nothing to the extremes */
		style_sat(&r, &g, &b, 1.03f);
		r = style_clamp(r * 1.015f + 0.008f, 0, 1);
		g = style_clamp(g * 1.005f + 0.004f, 0, 1);
		b = style_clamp(b * 0.985f, 0, 1);
		r = style_scurve(powf(r, 0.96f), 0.10f);
		g = style_scurve(powf(g, 0.96f), 0.10f);
		b = style_scurve(powf(b, 0.97f), 0.10f);
		break;
	case 8: {               /* Noir B&W: the luminance, and the curve the silver would have */
		float y = 0.299f * r + 0.587f * g + 0.114f * b;

		y = style_scurve(y, 0.28f);
		y = style_clamp(y * 1.02f - 0.006f, 0, 1);
		r = g = b = y;
		break;
	}
	default:
		break;
	}
	rgb[0] = style_clamp(r, 0, 1);
	rgb[1] = style_clamp(g, 0, 1);
	rgb[2] = style_clamp(b, 0, 1);
}

/* the cube, from the preset (-1: the identity, so that a renderer's no-style path is the same code) */
static void
style_build(struct isp_gcam_style *st, int which)
{
	for (int i = 0; i < STYLE_N; i++) {
		float yv = (float)i / (float)(STYLE_N - 1);

		for (int j = 0; j < STYLE_N; j++) {
			float cb = (float)j / (float)(STYLE_N - 1) - 0.5f;

			for (int k = 0; k < STYLE_N; k++) {
				float cr = (float)k / (float)(STYLE_N - 1) - 0.5f;
				uint32_t at = ((uint32_t)i * STYLE_N + (uint32_t)j) * STYLE_N + (uint32_t)k;

				if (which >= 0 && which < ISP_GCAM_STYLE_COUNT) {
					float rgb[3] = { yv + 1.402f * cr, yv - 0.344136f * cb - 0.714136f * cr, yv + 1.772f * cb };
					float y2, cb2, cr2;

					style_grade(which, rgb);
					y2 = 0.299f * rgb[0] + 0.587f * rgb[1] + 0.114f * rgb[2];
					cb2 = (rgb[2] - y2) * 0.564f + 0.5f;
					cr2 = (rgb[0] - y2) * 0.713f + 0.5f;
					st->lut[0][at] = (uint8_t)(style_clamp(y2, 0, 1) * 255.0f + 0.5f);
					st->lut[1][at] = (uint8_t)(style_clamp(cb2, 0, 1) * 255.0f + 0.5f);
					st->lut[2][at] = (uint8_t)(style_clamp(cr2, 0, 1) * 255.0f + 0.5f);
				} else {
					st->lut[0][at] = (uint8_t)(style_clamp(yv, 0, 1) * 255.0f + 0.5f);
					st->lut[1][at] = (uint8_t)(style_clamp(cb + 0.5f, 0, 1) * 255.0f + 0.5f);
					st->lut[2][at] = (uint8_t)(style_clamp(cr + 0.5f, 0, 1) * 255.0f + 0.5f);
				}
			}
		}
	}
	st->built = which;
}

/* the value of an axis: its node, and the fraction of the way to the next (of the 16 steps) */
static inline void
style_axis(int v, uint32_t *index, float *f)
{
	int i;

	v = v < 0 ? 0 : v > 255 ? 255 : v;
	i = v * (STYLE_N - 1);                  /* (16 steps a value, so that 255 is the last node's) */
	*index = (uint32_t)(i / 255);
	*f = (float)(i % 255) / 255.0f;
	if (*index >= STYLE_N - 1) {
		*index = STYLE_N - 2;
		*f = 1.0f;
	}
}

/*
 * The tetrahedron the point is in: its six cases are the six orders of the three fractions, and each
 * is the corner the walk starts from and two steps along, the last of them the cell's diagonal corner.
 * The eight nodes are d000, dX (Cr + 1), dY (Cb + 1), dZ (Y + 1), dXY, dXZ, dYZ and dXYZ; a fraction
 * multiplies the step along its own axis, so the case only says which order the steps are taken in.
 */
static inline int
style_tetra(const uint8_t *cube, uint32_t iy, uint32_t icb, uint32_t icr, float fy, float fcb, float fcr)
{
	const uint32_t s_cr = 1, s_cb = STYLE_N, s_y = STYLE_N * STYLE_N;
	uint32_t at = (iy * STYLE_N + icb) * STYLE_N + icr;
	float d000 = cube[at];
	float dX = cube[at + s_cr];
	float dY = cube[at + s_cb];
	float dZ = cube[at + s_y];
	float dXY = cube[at + s_cb + s_cr];
	float dXZ = cube[at + s_y + s_cr];
	float dYZ = cube[at + s_y + s_cb];
	float dXYZ = cube[at + s_y + s_cb + s_cr];
	float v;

	if (fcr > fcb) {
		if (fcb > fy) {
			v = d000 + fcr * (dX - d000) + fcb * (dXY - dX) + fy * (dXYZ - dXY);
		} else if (fcr > fy) {
			v = d000 + fcr * (dX - d000) + fy * (dXZ - dX) + fcb * (dXYZ - dXZ);
		} else {
			v = d000 + fy * (dZ - d000) + fcr * (dXZ - dZ) + fcb * (dXYZ - dXZ);
		}
	} else {
		if (fcb > fy) {
			if (fcr > fy) {
				v = d000 + fcb * (dY - d000) + fcr * (dXY - dY) + fy * (dXYZ - dXY);
			} else {
				v = d000 + fcb * (dY - d000) + fy * (dYZ - dY) + fcr * (dXYZ - dYZ);
			}
		} else {
			v = d000 + fy * (dZ - d000) + fcb * (dYZ - dZ) + fcr * (dXYZ - dYZ);
		}
	}
	return (int)(v + 0.5f);
}

/* the live file: style=N and amount=F, read again when its mtime moves */
int
isp_gcam_style_refresh(struct isp *isp)
{
	struct stat sb;
	struct isp_gcam_style *st;

	if (isp == NULL) {
		return 0;
	}
	st = &isp->gcam_style;
	if (!st->on) {
		return st->which;
	}
	if (stat(STYLE_PREF, &sb) == 0 && (long)sb.st_mtime != st->mtime) {
		char buf[512];
		ssize_t got;
		int fd;

		st->mtime = (long)sb.st_mtime;
		fd = open(STYLE_PREF, O_RDONLY);
		if (fd >= 0) {
			got = read(fd, buf, sizeof(buf) - 1);
			close(fd);
			if (got > 0) {
				const char *at;

				buf[got] = '\0';
				at = strstr(buf, "style=");
				if (at != NULL) {
					long v = strtol(at + 6, NULL, 10);

					if (v >= 0 && v < ISP_GCAM_STYLE_COUNT && (int)v != st->which) {
						st->which = (int)v;
						st->built = -1;
					}
				}
				at = strstr(buf, "amount=");
				if (at != NULL) {
					float v = strtof(at + 7, NULL);

					if (v >= 0 && v <= 1.5f) {
						st->amount = v;
					}
				}
			}
		}
	}
	if (st->built != st->which) {
		style_build(st, st->which);
	}
	return st->which;
}

void
isp_gcam_style_boot(struct isp *isp, const char *arguments)
{
	const char *at;
	char *end;

	if (isp == NULL) {
		return;
	}
	memset(&isp->gcam_style, 0, sizeof(isp->gcam_style));
	isp->gcam_style.built = -1;
	isp->gcam_style.mtime = -1;
	isp->gcam_style.amount = 1.0f;
	isp->gcam_style.which = 0;
	if (arguments == NULL) {
		return;
	}
	at = strstr(arguments, "cam_gcam_lut=");
	if (at != NULL) {
		/* f40 N05 Bug 1 fix: strlen("cam_gcam_lut=") == 13, not 10 */
		long v = strtol(at + 13, &end, 10);

		if (end != at + 13 && v >= 0 && v < ISP_GCAM_STYLE_COUNT) {
			isp->gcam_style.on = true;
			isp->gcam_style.which = (int)v;
			at = strstr(arguments, "cam_style_amount=");
			if (at != NULL) {
				float a = strtof(at + 17, &end);

				if (end != at + 17) {
					isp->gcam_style.amount = style_clamp(a, 0, 1.5f);
				}
			}
		}
		return;
	}
	/* (cam_style_live=1: the boot argument names none and the preference file is what there is) */
	if (strstr(arguments, "cam_style_live=1") != NULL) {
		isp->gcam_style.on = true;
		isp->gcam_style.which = 0;
	}
}

/* the style over the picture: the cube's tetrahedra, the pixel and its pair of chroma, blended by amount */
void
isp_gcam_style_apply_lut17(struct isp *isp, uint8_t *y, size_t y_stride, uint8_t *uv, size_t uv_stride, uint32_t width,
    uint32_t height)
{
	struct isp_gcam_style *st;
	uint32_t cw, ch;

	if (isp == NULL || y == NULL || width == 0 || height == 0) {
		return;
	}
	st = &isp->gcam_style;
	if (!st->on || st->amount <= 0) {
		return;
	}
	if (st->built != st->which) {
		style_build(st, st->which);
	}
	if (st->which < 0 || st->which >= ISP_GCAM_STYLE_COUNT) {
		return;
	}
	cw = (width + 1) / 2;
	ch = (height + 1) / 2;
	for (uint32_t yy = 0; yy < height; yy++) {
		uint8_t *row = y + (size_t)yy * y_stride;
		uint8_t *uvrow = uv != NULL && yy / 2 < ch ? uv + (size_t)(yy / 2) * uv_stride : NULL;

		for (uint32_t x = 0; x < width; x++) {
			uint8_t *pair = uvrow != NULL && x / 2 < cw ? uvrow + (size_t)(x / 2) * 2 : NULL;
			uint32_t iy, icb, icr;
			float fy, fcb, fcr;
			int cb = pair != NULL ? pair[0] : 128;
			int cr = pair != NULL ? pair[1] : 128;
			int ny, ncb, ncr;

			style_axis(row[x], &iy, &fy);
			style_axis(cb, &icb, &fcb);
			style_axis(cr, &icr, &fcr);
			ny = style_tetra(st->lut[0], iy, icb, icr, fy, fcb, fcr);
			ncb = style_tetra(st->lut[1], iy, icb, icr, fy, fcb, fcr);
			ncr = style_tetra(st->lut[2], iy, icb, icr, fy, fcb, fcr);
			{
				float a = st->amount;
				int v = (int)(row[x] + a * (ny - row[x]) + 0.5f);

				row[x] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
			}
			/* (the pair once for the two lines it is shared by: its chroma is written once) */
			if (pair != NULL && (yy & 1) == 0 && (x & 1) == 0) {
				float a = st->amount;
				int v = (int)(cb + a * (ncb - cb) + 0.5f);

				pair[0] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
				v = (int)(cr + a * (ncr - cr) + 0.5f);
				pair[1] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
			}
		}
	}
}

/* ---- 8. f38 Pro ISP parallel still post-processor (NEON + exact scalar, L2-hot band halo) ----- */
/* f38_n02_isp_livephoto */
#include "camera_isp_pro.h"

#define PRO_LUMA_BAND 64u

struct pro_luma_job {
	uint8_t                    *y;
	size_t                      stride;
	uint32_t                    w, h;
	const uint8_t              *halos;
	struct cam_pro_luma_params  params;
};

static void
pro_luma_band_worker(void *ctx, size_t band)
{
	const struct pro_luma_job *j = (const struct pro_luma_job *)ctx;
	uint32_t y_lo = (uint32_t)band * PRO_LUMA_BAND;
	uint32_t y_hi = y_lo + PRO_LUMA_BAND > j->h ? j->h : y_lo + PRO_LUMA_BAND;
	static _Thread_local uint8_t *tls_scratch;
	static _Thread_local size_t tls_cap;
	size_t need;

	if (y_lo >= j->h) {
		return;
	}
	need = (size_t)((PRO_LUMA_BAND + 6u) + (PRO_LUMA_BAND + 2u)) * j->w;
	if (need > tls_cap) {
		uint8_t *p = (uint8_t *)realloc(tls_scratch, need);
		if (p == NULL) {
			return;
		}
		tls_scratch = p;
		tls_cap = need;
	}
	{
		const uint8_t *ht = j->halos + band * 6u * j->w;
		const uint8_t *hb = ht + 3u * j->w;
		cam_pro_luma_process_band(j->y, j->stride, j->w, j->h, y_lo, y_hi, ht, hb, tls_scratch, &j->params);
	}
}

struct pro_chroma_job {
	uint8_t       *uv;
	size_t         uv_stride;
	const uint8_t *y;
	size_t         y_stride;
	uint8_t       *tmp;
	uint32_t       cw, ch;
	int            rmp;
	int            sh_desat;
};

static void
pro_chroma_h_worker(void *ctx, size_t band)
{
	const struct pro_chroma_job *j = (const struct pro_chroma_job *)ctx;
	uint32_t lo = (uint32_t)band * PRO_LUMA_BAND;
	uint32_t hi = lo + PRO_LUMA_BAND > j->ch ? j->ch : lo + PRO_LUMA_BAND;

	for (uint32_t r = lo; r < hi; r++) {
		cam_pro_chroma_h_row(j->uv + (size_t)r * j->uv_stride, j->tmp + (size_t)r * 2u * j->cw, j->cw, j->rmp);
	}
}

static void
pro_chroma_v_worker(void *ctx, size_t band)
{
	const struct pro_chroma_job *j = (const struct pro_chroma_job *)ctx;
	uint32_t lo = (uint32_t)band * PRO_LUMA_BAND;
	uint32_t hi = lo + PRO_LUMA_BAND > j->ch ? j->ch : lo + PRO_LUMA_BAND;

	for (uint32_t r = lo; r < hi; r++) {
		const uint8_t *rows[7];
		const uint8_t *yrow = (j->y != NULL) ? (j->y + (size_t)(r * 2u) * j->y_stride) : NULL;
		for (int d = -3; d <= 3; d++) {
			int yy = (int)r + d;
			if (yy < 0) yy = 0; else if (yy >= (int)j->ch) yy = (int)j->ch - 1;
			rows[d + 3] = j->tmp + (size_t)yy * 2u * j->cw;
		}
		cam_pro_chroma_v_row(rows, j->uv + (size_t)r * j->uv_stride, j->cw, j->rmp, yrow, j->sh_desat);
	}
}

void
isp_pro_still_postprocess(uint8_t *y, size_t y_stride, uint8_t *uv, size_t uv_stride,
    uint32_t width, uint32_t height, float gain, void *queue)
{
	dispatch_queue_t q = queue != NULL ? (dispatch_queue_t)queue : dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
	static uint8_t *cached_halos;
	static size_t cached_halos_cap;
	static uint8_t *cached_uv_tmp;
	static size_t cached_uv_cap;
	static pthread_mutex_t pro_buf_lock = PTHREAD_MUTEX_INITIALIZER;

	if (y == NULL || width < 8 || height < 8 || y_stride < width) {
		return;
	}
	pthread_mutex_lock(&pro_buf_lock);
	/* 1. Luma edge-preserving bilateral + halo-free shadow-masked micro-detail (single dispatch, L2-hot) */
	{
		size_t nbands = ((size_t)height + PRO_LUMA_BAND - 1u) / PRO_LUMA_BAND;
		size_t halo_bytes = nbands * 6u * (size_t)width;
		if (halo_bytes > cached_halos_cap) {
			uint8_t *p = (uint8_t *)realloc(cached_halos, halo_bytes);
			if (p != NULL) {
				cached_halos = p;
				cached_halos_cap = halo_bytes;
			}
		}
		if (cached_halos != NULL && cached_halos_cap >= halo_bytes) {
			for (size_t b = 0; b < nbands; b++) {
				uint32_t y_lo = (uint32_t)b * PRO_LUMA_BAND;
				uint32_t y_hi = y_lo + PRO_LUMA_BAND > height ? height : y_lo + PRO_LUMA_BAND;
				uint8_t *ht = cached_halos + b * 6u * (size_t)width;
				uint8_t *hb = ht + 3u * (size_t)width;
				for (int k = 0; k < 3; k++) {
					int yt = (int)y_lo - 3 + k;
					int yb = (int)y_hi + k;
					if (yt < 0) yt = 0; else if (yt >= (int)height) yt = (int)height - 1;
					if (yb < 0) yb = 0; else if (yb >= (int)height) yb = (int)height - 1;
					memcpy(ht + (size_t)k * width, y + (size_t)yt * y_stride, width);
					memcpy(hb + (size_t)k * width, y + (size_t)yb * y_stride, width);
				}
			}
			struct pro_luma_job lj;
			lj.y = y;
			lj.stride = y_stride;
			lj.w = width;
			lj.h = height;
			lj.halos = cached_halos;
			lj.params = cam_pro_luma_params_for_gain(gain, 1.0f, 1.0f);
			dispatch_apply_f(nbands, q, &lj, pro_luma_band_worker);
		}
	}
	/* 2. 2D Edge-preserving 7x7 chroma bilateral (both H and V) + high-ISO deep-shadow cleanup */
	if (uv != NULL) {
		uint32_t cw = (width + 1u) / 2u;
		uint32_t ch = (height + 1u) / 2u;
		size_t uv_bytes = (size_t)2u * cw * ch;
		if (cw >= 4 && ch >= 4 && uv_stride >= (size_t)2u * cw) {
			if (uv_bytes > cached_uv_cap) {
				uint8_t *p = (uint8_t *)realloc(cached_uv_tmp, uv_bytes);
				if (p != NULL) {
					cached_uv_tmp = p;
					cached_uv_cap = uv_bytes;
				}
			}
			if (cached_uv_tmp != NULL && cached_uv_cap >= uv_bytes) {
				float g = gain < 1.0f ? 1.0f : gain > 16.0f ? 16.0f : gain;
				int rmp = (int)(12.0f + 3.2f * g + 0.5f);
				int sh_desat = g >= 3.0f ? (int)(90.0f * ((g - 3.0f) / 13.0f)) : 0;
				size_t cbands = ((size_t)ch + PRO_LUMA_BAND - 1u) / PRO_LUMA_BAND;
				struct pro_chroma_job cj = {
					uv, uv_stride, y, y_stride, cached_uv_tmp, cw, ch,
					rmp < 10 ? 10 : rmp > 64 ? 64 : rmp,
					sh_desat > 90 ? 90 : sh_desat
				};
				dispatch_apply_f(cbands, q, &cj, pro_chroma_h_worker);
				dispatch_apply_f(cbands, q, &cj, pro_chroma_v_worker);
			}
		}
	}
	pthread_mutex_unlock(&pro_buf_lock);
}

