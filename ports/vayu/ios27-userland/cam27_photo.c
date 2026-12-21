/*
 * cam27_photo.c -- standalone arm64e iOS 27 Flash-Photo & Torch CLI tool for POCO X3 Pro (vayu).
 *
 * Compiles cleanly both:
 *   - iOS 27 arm64e (macbuild):
 *       xcrun --sdk iphoneos clang -arch arm64e -fno-ptrauth-returns -O2 -std=c11 \
 *           -Wall -Wextra -Werror -o cam27_photo cam27_photo.c -lm
 *   - Linux host unit tests:
 *       gcc/clang -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -O2 \
 *           -DCAM27_PHOTO_LIBRARY ...
 *
 * Usage:
 *   cam27_photo torch <0..1000|status> [--ms <duration_ms>]
 *   cam27_photo snap <wide0|wide1|uw|front> <frames> <out.ppm> [--torch <0..1000>]
 *
 * Safety:
 *   - /dev/hakios-torch levels are strictly clamped to 0..1000.
 *   - atexit() + SIGINT/SIGTERM/SIGHUP handlers unconditionally write 0 to /dev/hakios-torch
 *     whenever torch auto-off is armed (always in snap --torch and torch --ms).
 */
#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "vayu_cam27_f43_logic.h"

/* ---- Exact bsd/sys/hakios.camera.h ABI (self-contained) -------------------------------------- */

#ifndef _SYS_HAKIOS_CAMERA_H_
#define _SYS_HAKIOS_CAMERA_H_

#define HAKIOS_CAMERA_DEVICE            "/dev/hakios-camera"
#define HAKIOS_CAMERA_MAGIC             "RWFRAME1"
#define HAKIOS_CAMERA_NO_FOCUS          0xffffffffu

struct hakios_camera_frame {
	char            magic[8];
	uint32_t        header_bytes;
	uint32_t        width, height;
	uint32_t        stride;
	uint32_t        format;         /* 1: MIPI RAW10 */
	uint32_t        bayer;          /* 0 RGGB, 1 GRBG, 2 GBRG, 3 BGGR */
	uint32_t        black;          /* 10-bit black level */
	uint64_t        sequence;
	uint64_t        time;
	uint32_t        exposure_lines;
	uint32_t        line_ns;
	uint32_t        gain;
	uint32_t        gain_unity;
	uint32_t        gain_max;
	uint32_t        frame_lines;
	uint32_t        frame_lines_min;
	uint32_t        frame_lines_max;
	uint32_t        margin;
	uint32_t        sensor;         /* 1 wide IMX582, 2 front S5K3T2, 3 uw OV8856 */
	uint32_t        mode;           /* 0 usual, 1 full stills */
	uint32_t        focus;
	uint32_t        reserved[4];
};

#if defined(__LP64__) && (defined(__clang__) || (defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L))
_Static_assert(sizeof(struct hakios_camera_frame) == 120, "hakios_camera_frame must be 120 bytes");
_Static_assert(offsetof(struct hakios_camera_frame, header_bytes) == 8, "header_bytes at 8");
_Static_assert(offsetof(struct hakios_camera_frame, sequence) == 40, "sequence at 40");
_Static_assert(offsetof(struct hakios_camera_frame, exposure_lines) == 56, "exposure_lines at 56");
_Static_assert(offsetof(struct hakios_camera_frame, sensor) == 92, "sensor at 92");
_Static_assert(offsetof(struct hakios_camera_frame, mode) == 96, "mode at 96");
_Static_assert(offsetof(struct hakios_camera_frame, focus) == 100, "focus at 100");
_Static_assert(offsetof(struct hakios_camera_frame, reserved) == 104, "reserved at 104");
#endif

enum {
	HAKIOS_CAMERA_EXPOSURE = 1,
	HAKIOS_CAMERA_KEEP     = 2,
	HAKIOS_CAMERA_SENSOR   = 3,
	HAKIOS_CAMERA_FOCUS    = 4,
};

struct hakios_camera_command {
	uint32_t        command;
	uint32_t        bytes;
	uint32_t        a, b, c, d;
};

#if defined(__LP64__) && (defined(__clang__) || (defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L))
_Static_assert(sizeof(struct hakios_camera_command) == 24, "hakios_camera_command must be 24 bytes");
#endif

#endif /* _SYS_HAKIOS_CAMERA_H_ */

#define HAKIOS_TORCH_DEVICE             "/dev/hakios-torch"
#define CAM27_TORCH_SETTLE_MS           120u
#define CAM27_TORCH_MAX_HOLD_MS         30000u
#define CAM27_GAMMA_LUT_SIZE            4096u

/* ---- Torch safety state (async-signal-safe shutdown) ----------------------------------------- */

static const char *g_torch_path = HAKIOS_TORCH_DEVICE;
static volatile sig_atomic_t g_torch_fd = -1;
static volatile sig_atomic_t g_torch_auto_off = 0;

static void
cam27_torch_write_zero_raw(void)
{
	uint32_t zero = 0u;
	int fd = (int)g_torch_fd;

	if (fd >= 0) {
		ssize_t r = write(fd, &zero, sizeof(zero));
		(void)r;
		return;
	}
	fd = open(g_torch_path, O_WRONLY);
	if (fd >= 0) {
		ssize_t r = write(fd, &zero, sizeof(zero));
		(void)r;
		close(fd);
	}
}

static void
cam27_torch_atexit_off(void)
{
	if (g_torch_auto_off) {
		cam27_torch_write_zero_raw();
		g_torch_auto_off = 0;
	}
	if (g_torch_fd >= 0) {
		close((int)g_torch_fd);
		g_torch_fd = -1;
	}
}

static void
cam27_torch_signal_handler(int sig)
{
	/* Unconditionally switch PM8150L torch OFF on SIGINT/SIGTERM/SIGHUP. */
	cam27_torch_write_zero_raw();
	g_torch_auto_off = 0;
	_exit(128 + (sig & 0x7f));
}

static void
cam27_torch_install_guards(void)
{
	static bool installed = false;
	struct sigaction sa;

	if (installed) {
		return;
	}
	installed = true;
	(void)atexit(cam27_torch_atexit_off);
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = cam27_torch_signal_handler;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	(void)sigaction(SIGINT, &sa, NULL);
	(void)sigaction(SIGTERM, &sa, NULL);
	(void)sigaction(SIGHUP, &sa, NULL);
}

static int
cam27_torch_set_path(const char *path, int32_t raw_level, bool arm_auto_off, uint32_t *out_clamped)
{
	uint32_t level = vayu_torch_clamp_level(raw_level);
	int fd;
	ssize_t wr;

	if (out_clamped != NULL) {
		*out_clamped = level;
	}
	if (path == NULL) {
		path = HAKIOS_TORCH_DEVICE;
	}
	g_torch_path = path;
	cam27_torch_install_guards();

	if (g_torch_fd < 0) {
		fd = open(path, O_RDWR);
		if (fd < 0) {
			fd = open(path, O_WRONLY);
		}
		if (fd < 0) {
			return -errno;
		}
		g_torch_fd = fd;
	}
	if (arm_auto_off && level > 0u) {
		g_torch_auto_off = 1;
	}
	wr = write((int)g_torch_fd, &level, sizeof(level));
	if (wr != (ssize_t)sizeof(level)) {
		int err = (wr < 0) ? -errno : -EIO;
		if (arm_auto_off) {
			cam27_torch_write_zero_raw();
			g_torch_auto_off = 0;
		}
		return err;
	}
	if (level == 0u) {
		g_torch_auto_off = 0;
	}
	return 0;
}

static int
cam27_torch_read_path(const char *path, uint32_t *out_level)
{
	uint32_t lit = 0u;
	int fd;
	ssize_t rd;

	if (out_level == NULL) {
		return -EINVAL;
	}
	if (path == NULL) {
		path = HAKIOS_TORCH_DEVICE;
	}
	fd = open(path, O_RDONLY);
	if (fd < 0) {
		return -errno;
	}
	rd = read(fd, &lit, sizeof(lit));
	close(fd);
	if (rd != (ssize_t)sizeof(lit)) {
		return (rd < 0) ? -errno : -EIO;
	}
	*out_level = lit;
	return 0;
}

/* ---- Sensor presets & ISP pipeline ----------------------------------------------------------- */

struct cam27_isp_stats {
	double mean_r;
	double mean_g;
	double mean_b;
	double bright_1pct;
	double sharpness;
	float  awb_r;
	float  awb_g;
	float  awb_b;
	uint64_t r_count;
	uint64_t g_count;
	uint64_t b_count;
};

static bool
cam27_parse_sensor_preset(const char *name, uint32_t *out_sensor, uint32_t *out_mode)
{
	if (name == NULL || out_sensor == NULL || out_mode == NULL) {
		return false;
	}
	if (strcmp(name, "wide0") == 0) {
		*out_sensor = 1u;
		*out_mode = 0u;
		return true;
	}
	if (strcmp(name, "wide1") == 0) {
		*out_sensor = 1u;
		*out_mode = 1u;
		return true;
	}
	if (strcmp(name, "uw") == 0 || strcmp(name, "uw0") == 0) {
		*out_sensor = 3u;
		*out_mode = 0u;
		return true;
	}
	if (strcmp(name, "uw1") == 0) {
		*out_sensor = 3u;
		*out_mode = 1u;
		return true;
	}
	if (strcmp(name, "front") == 0 || strcmp(name, "front0") == 0) {
		*out_sensor = 2u;
		*out_mode = 0u;
		return true;
	}
	if (strcmp(name, "front1") == 0) {
		*out_sensor = 2u;
		*out_mode = 1u;
		return true;
	}
	return false;
}

static inline float
cam27_clamp_f(float v, float lo, float hi)
{
	if (!(v >= lo)) {
		return lo;
	}
	if (v > hi) {
		return hi;
	}
	return v;
}

static void
cam27_build_gamma22_lut(uint8_t lut[CAM27_GAMMA_LUT_SIZE])
{
	const double inv_gamma = 1.0 / 2.2;

	for (uint32_t i = 0u; i < CAM27_GAMMA_LUT_SIZE; i++) {
		double x = (double)i / (double)(CAM27_GAMMA_LUT_SIZE - 1u);
		double y = pow(x, inv_gamma) * 255.0 + 0.5;
		if (y < 0.0) {
			y = 0.0;
		} else if (y > 255.0) {
			y = 255.0;
		}
		lut[i] = (uint8_t)y;
	}
}

static inline uint8_t
cam27_gamma_lookup(const uint8_t lut[CAM27_GAMMA_LUT_SIZE], float linear)
{
	float c = cam27_clamp_f(linear, 0.0f, 1.0f);
	uint32_t idx = (uint32_t)(c * (float)(CAM27_GAMMA_LUT_SIZE - 1u) + 0.5f);

	if (idx >= CAM27_GAMMA_LUT_SIZE) {
		idx = CAM27_GAMMA_LUT_SIZE - 1u;
	}
	return lut[idx];
}

/*
 * Real bilinear Bayer demosaic (0=RGGB, 1=GRBG, 2=GBRG, 3=BGGR) at pixel (x, y)
 * from black-subtracted, normalized [0..1] 10-bit plane `lin` of size w*h.
 */
static inline void
cam27_bayer_bilinear_px(const float *lin, uint32_t w, uint32_t h,
    uint32_t x, uint32_t y, uint32_t r_x, uint32_t r_y,
    float *out_r, float *out_g, float *out_b)
{
	uint32_t xm = (x > 0u) ? (x - 1u) : 0u;
	uint32_t xp = (x + 1u < w) ? (x + 1u) : (w - 1u);
	uint32_t ym = (y > 0u) ? (y - 1u) : 0u;
	uint32_t yp = (y + 1u < h) ? (y + 1u) : (h - 1u);

	const float *row_m = lin + (size_t)ym * w;
	const float *row_0 = lin + (size_t)y  * w;
	const float *row_p = lin + (size_t)yp * w;

	bool is_r_row = ((y & 1u) == r_y);
	bool is_r_col = ((x & 1u) == r_x);

	if (is_r_row && is_r_col) {
		/* Red site */
		*out_r = row_0[x];
		*out_g = 0.25f * (row_0[xm] + row_0[xp] + row_m[x] + row_p[x]);
		*out_b = 0.25f * (row_m[xm] + row_m[xp] + row_p[xm] + row_p[xp]);
	} else if (!is_r_row && !is_r_col) {
		/* Blue site */
		*out_r = 0.25f * (row_m[xm] + row_m[xp] + row_p[xm] + row_p[xp]);
		*out_g = 0.25f * (row_0[xm] + row_0[xp] + row_m[x] + row_p[x]);
		*out_b = row_0[x];
	} else if (is_r_row) {
		/* Green site on Red row: horizontal neighbors are Red, vertical are Blue */
		*out_r = 0.5f * (row_0[xm] + row_0[xp]);
		*out_g = row_0[x];
		*out_b = 0.5f * (row_m[x] + row_p[x]);
	} else {
		/* Green site on Blue row: horizontal neighbors are Blue, vertical are Red */
		*out_r = 0.5f * (row_m[x] + row_p[x]);
		*out_g = row_0[x];
		*out_b = 0.5f * (row_0[xm] + row_0[xp]);
	}
}

/*
 * Computes noise-robust sharpness over 4x4 Bayer-cell blocks (or pixel-level fallback for tiny frames)
 * on the black-subtracted green channel in the center 50% ROI.
 */
static double
cam27_compute_sharpness(const uint16_t *raw16, uint32_t w, uint32_t h,
    uint32_t bayer, uint32_t black)
{
	static const uint32_t red_site[4]  = { 0u, 1u, 2u, 3u };
	static const uint32_t blue_site[4] = { 3u, 2u, 1u, 0u };
	uint32_t rs = red_site[bayer & 3u];
	uint32_t bs = blue_site[bayer & 3u];
	uint32_t cells_w = w / 2u;
	uint32_t cells_h = h / 2u;
	uint32_t cx0, cx1, cy0, cy1;
	uint32_t block = 4u;
	uint32_t bw, bh;
	double *grid;
	double grad_sum = 0.0;
	uint64_t grad_n = 0u;

	if (cells_w < 2u || cells_h < 2u) {
		return 0.0;
	}
	if (cells_w >= 16u && cells_h >= 16u) {
		cx0 = cells_w / 4u;
		cx1 = cells_w - cx0;
		cy0 = cells_h / 4u;
		cy1 = cells_h - cy0;
	} else {
		cx0 = 0u;
		cx1 = cells_w;
		cy0 = 0u;
		cy1 = cells_h;
		block = 1u;
	}
	bw = (cx1 - cx0) / block;
	bh = (cy1 - cy0) / block;
	if (bw < 2u || bh < 2u) {
		block = 1u;
		bw = cx1 - cx0;
		bh = cy1 - cy0;
		if (bw < 2u || bh < 2u) {
			return 0.0;
		}
	}
	grid = (double *)calloc((size_t)bw * bh, sizeof(double));
	if (grid == NULL) {
		return 0.0;
	}
	for (uint32_t by = 0u; by < bh; by++) {
		for (uint32_t bx = 0u; bx < bw; bx++) {
			double acc = 0.0;
			uint32_t cnt = 0u;

			for (uint32_t dy = 0u; dy < block; dy++) {
				uint32_t y0 = (cy0 + by * block + dy) * 2u;
				const uint16_t *r0 = raw16 + (size_t)y0 * w;
				const uint16_t *r1 = raw16 + (size_t)(y0 + 1u) * w;

				for (uint32_t dx = 0u; dx < block; dx++) {
					uint32_t x0 = (cx0 + bx * block + dx) * 2u;
					uint16_t c[4] = { r0[x0], r0[x0 + 1u], r1[x0], r1[x0 + 1u] };

					for (uint32_t s = 0u; s < 4u; s++) {
						if (s != rs && s != bs) {
							uint32_t v = (c[s] > black) ? (uint32_t)(c[s] - black) : 0u;
							acc += (double)v;
							cnt++;
						}
					}
				}
			}
			grid[(size_t)by * bw + bx] = (cnt > 0u) ? (acc / (double)cnt) : 0.0;
		}
	}
	for (uint32_t by = 0u; by < bh; by++) {
		for (uint32_t bx = 0u; bx < bw; bx++) {
			double v = grid[(size_t)by * bw + bx];

			if (bx + 1u < bw) {
				double d = grid[(size_t)by * bw + (bx + 1u)] - v;
				grad_sum += d * d;
				grad_n++;
			}
			if (by + 1u < bh) {
				double d = grid[(size_t)(by + 1u) * bw + bx] - v;
				grad_sum += d * d;
				grad_n++;
			}
		}
	}
	free(grid);
	return (grad_n > 0u) ? sqrt(grad_sum / (double)grad_n) : 0.0;
}

/*
 * Unpacks MIPI RAW10, computes exact R/G/B means above black, 1% bright (99th percentile green),
 * sharpness, gray-world AWB, real bilinear Bayer demosaic, 2x linear box downscale, and gamma 2.2.
 * Allocates *out_rgb (caller frees). Returns 0 on success, negative errno on failure.
 */
static int
cam27_demosaic_and_process(const struct hakios_camera_frame *hdr, const uint8_t *raw, size_t raw_bytes,
    uint8_t **out_rgb, uint32_t *out_w, uint32_t *out_h, struct cam27_isp_stats *out_stats)
{
	static const uint32_t red_site[4]  = { 0u, 1u, 2u, 3u };
	static const uint32_t blue_site[4] = { 3u, 2u, 1u, 0u };
	uint32_t w, h, ow, oh, black, bayer, r_x, r_y, rs, bs;
	size_t pixels, need_row_bytes;
	uint16_t *raw16 = NULL;
	float *lin = NULL;
	uint8_t *rgb = NULL;
	uint8_t gamma_lut[CAM27_GAMMA_LUT_SIZE];
	uint64_t g_hist[1024];
	double sum_r = 0.0, sum_g = 0.0, sum_b = 0.0;
	uint64_t cnt_r = 0u, cnt_g = 0u, cnt_b = 0u;
	float inv_range, awb_r, awb_g, awb_b;
	struct cam27_isp_stats st;

	if (hdr == NULL || raw == NULL || out_rgb == NULL || out_w == NULL || out_h == NULL) {
		return -EINVAL;
	}
	*out_rgb = NULL;
	*out_w = 0u;
	*out_h = 0u;

	if (hdr->format != 1u || hdr->bayer > 3u || hdr->black >= 1023u ||
	    hdr->width < 2u || hdr->height < 2u || hdr->width > 16384u || hdr->height > 16384u) {
		return -EINVAL;
	}
	w = hdr->width;
	h = hdr->height;
	black = hdr->black;
	bayer = hdr->bayer & 3u;
	need_row_bytes = (size_t)(w / 4u) * 5u + ((w & 3u) != 0u ? 5u : 0u);
	if (hdr->stride < need_row_bytes || raw_bytes < (size_t)hdr->stride * (size_t)h) {
		return -EINVAL;
	}

	pixels = (size_t)w * (size_t)h;
	ow = w / 2u;
	oh = h / 2u;
	raw16 = (uint16_t *)malloc(pixels * sizeof(uint16_t));
	lin = (float *)malloc(pixels * sizeof(float));
	rgb = (uint8_t *)malloc((size_t)ow * (size_t)oh * 3u);
	if (raw16 == NULL || lin == NULL || rgb == NULL) {
		free(raw16);
		free(lin);
		free(rgb);
		return -ENOMEM;
	}

	memset(g_hist, 0, sizeof(g_hist));
	rs = red_site[bayer];
	bs = blue_site[bayer];
	r_x = rs & 1u;
	r_y = (rs >> 1) & 1u;
	inv_range = 1.0f / (float)(1023u - black);

	for (uint32_t y = 0u; y < h; y++) {
		const uint8_t *src_row = raw + (size_t)y * (size_t)hdr->stride;
		uint16_t *dst_row = raw16 + (size_t)y * (size_t)w;
		float *lin_row = lin + (size_t)y * (size_t)w;

		if (vayu_raw10_unpack_row(src_row, hdr->stride, w, dst_row) != w) {
			free(raw16);
			free(lin);
			free(rgb);
			return -EIO;
		}
		for (uint32_t x = 0u; x < w; x++) {
			uint32_t v = (dst_row[x] > black) ? (uint32_t)(dst_row[x] - black) : 0u;
			uint32_t site = ((y & 1u) << 1) | (x & 1u);

			lin_row[x] = (float)v * inv_range;
			if (site == rs) {
				sum_r += (double)v;
				cnt_r++;
			} else if (site == bs) {
				sum_b += (double)v;
				cnt_b++;
			} else {
				sum_g += (double)v;
				cnt_g++;
				g_hist[v < 1024u ? v : 1023u]++;
			}
		}
	}

	memset(&st, 0, sizeof(st));
	st.r_count = cnt_r;
	st.g_count = cnt_g;
	st.b_count = cnt_b;
	st.mean_r = (cnt_r > 0u) ? (sum_r / (double)cnt_r) : 0.0;
	st.mean_g = (cnt_g > 0u) ? (sum_g / (double)cnt_g) : 0.0;
	st.mean_b = (cnt_b > 0u) ? (sum_b / (double)cnt_b) : 0.0;

	/* 1% bright: 99th percentile green above black */
	if (cnt_g > 0u) {
		uint64_t target = (cnt_g + 99u) / 100u;
		uint64_t acc = 0u;

		for (int bin = 1023; bin >= 0; bin--) {
			acc += g_hist[bin];
			if (acc >= target) {
				st.bright_1pct = (double)bin;
				break;
			}
		}
	}
	st.sharpness = cam27_compute_sharpness(raw16, w, h, bayer, black);

	/* Gray-world AWB gains, clamped to [0.5, 3.0] for numerical stability */
	awb_g = 1.0f;
	awb_r = (st.mean_r > 1e-3 && st.mean_g > 1e-3)
	    ? cam27_clamp_f((float)(st.mean_g / st.mean_r), 0.5f, 3.0f)
	    : 1.0f;
	awb_b = (st.mean_b > 1e-3 && st.mean_g > 1e-3)
	    ? cam27_clamp_f((float)(st.mean_g / st.mean_b), 0.5f, 3.0f)
	    : 1.0f;
	st.awb_r = awb_r;
	st.awb_g = awb_g;
	st.awb_b = awb_b;

	cam27_build_gamma22_lut(gamma_lut);

	/* Full bilinear Bayer demosaic + AWB + linear-light 2x box downscale + gamma 2.2 */
	for (uint32_t oy = 0u; oy < oh; oy++) {
		uint32_t sy = oy * 2u;
		uint8_t *out_row = rgb + (size_t)oy * (size_t)ow * 3u;

		for (uint32_t ox = 0u; ox < ow; ox++) {
			uint32_t sx = ox * 2u;
			float r0, g0, b0, r1, g1, b1, r2, g2, b2, r3, g3, b3;
			float mr, mg, mb;

			cam27_bayer_bilinear_px(lin, w, h, sx,      sy,      r_x, r_y, &r0, &g0, &b0);
			cam27_bayer_bilinear_px(lin, w, h, sx + 1u, sy,      r_x, r_y, &r1, &g1, &b1);
			cam27_bayer_bilinear_px(lin, w, h, sx,      sy + 1u, r_x, r_y, &r2, &g2, &b2);
			cam27_bayer_bilinear_px(lin, w, h, sx + 1u, sy + 1u, r_x, r_y, &r3, &g3, &b3);

			mr = 0.25f * (r0 + r1 + r2 + r3) * awb_r;
			mg = 0.25f * (g0 + g1 + g2 + g3) * awb_g;
			mb = 0.25f * (b0 + b1 + b2 + b3) * awb_b;

			out_row[(size_t)ox * 3u + 0u] = cam27_gamma_lookup(gamma_lut, mr);
			out_row[(size_t)ox * 3u + 1u] = cam27_gamma_lookup(gamma_lut, mg);
			out_row[(size_t)ox * 3u + 2u] = cam27_gamma_lookup(gamma_lut, mb);
		}
	}

	free(raw16);
	free(lin);
	*out_rgb = rgb;
	*out_w = ow;
	*out_h = oh;
	if (out_stats != NULL) {
		*out_stats = st;
	}
	return 0;
}

static int
cam27_write_ppm(const char *path, const uint8_t *rgb, uint32_t width, uint32_t height)
{
	FILE *fp;
	size_t bytes;

	if (path == NULL || rgb == NULL || width == 0u || height == 0u) {
		return -EINVAL;
	}
	fp = fopen(path, "wb");
	if (fp == NULL) {
		return -errno;
	}
	if (fprintf(fp, "P6\n%u %u\n255\n", width, height) < 0) {
		int err = -errno;
		fclose(fp);
		return err;
	}
	bytes = (size_t)width * (size_t)height * 3u;
	if (fwrite(rgb, 1u, bytes, fp) != bytes || fflush(fp) != 0 || ferror(fp)) {
		int err = errno != 0 ? -errno : -EIO;
		fclose(fp);
		return err;
	}
	if (fclose(fp) != 0) {
		return -errno;
	}
	return 0;
}

#ifndef CAM27_PHOTO_LIBRARY

static void
cam27_sleep_ms(uint32_t ms)
{
	struct timespec ts;

	ts.tv_sec = (time_t)(ms / 1000u);
	ts.tv_nsec = (long)((ms % 1000u) * 1000000u);
	while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
		/* interrupted */
	}
}

static int
cam27_send_sensor_cmd(int fd, uint32_t sensor, uint32_t mode)
{
	struct hakios_camera_command c;

	memset(&c, 0, sizeof(c));
	c.command = HAKIOS_CAMERA_SENSOR;
	c.a = sensor;
	c.b = mode;
	if (write(fd, &c, sizeof(c)) != (ssize_t)sizeof(c)) {
		return errno != 0 ? -errno : -EIO;
	}
	return 0;
}

static int
cam27_cmd_torch(int argc, char **argv)
{
	uint32_t hold_ms = 0u;
	bool read_only = false;
	int32_t req_level = 0;

	if (argc < 3 || strcmp(argv[2], "status") == 0 || strcmp(argv[2], "read") == 0) {
		read_only = true;
	} else {
		char *end = NULL;
		long parsed = strtol(argv[2], &end, 0);
		if (end == argv[2] || *end != '\0') {
			fprintf(stderr, "cam27_photo: invalid torch level '%s'\n", argv[2]);
			return 2;
		}
		if (parsed < -1000000L) {
			parsed = -1000000L;
		} else if (parsed > 1000000L) {
			parsed = 1000000L;
		}
		req_level = (int32_t)parsed;
	}
	for (int i = 3; i < argc; i++) {
		if (strcmp(argv[i], "--ms") == 0 && i + 1 < argc) {
			unsigned long v = strtoul(argv[++i], NULL, 0);
			hold_ms = (uint32_t)(v > CAM27_TORCH_MAX_HOLD_MS ? CAM27_TORCH_MAX_HOLD_MS : v);
		} else {
			fprintf(stderr, "cam27_photo: unknown option '%s'\n", argv[i]);
			return 2;
		}
	}

	if (read_only) {
		uint32_t cur = 0u;
		int rc = cam27_torch_read_path(HAKIOS_TORCH_DEVICE, &cur);
		if (rc != 0) {
			fprintf(stderr, "cam27_photo: cannot read %s (%s)\n",
			    HAKIOS_TORCH_DEVICE, strerror(-rc));
			return 1;
		}
		printf("cam27_photo: torch state: %u / %u\n", cur, VAYU_TORCH_LEVEL_MAX);
		return 0;
	}

	uint32_t clamped = 0u;
	bool auto_off = (hold_ms > 0u);
	int rc = cam27_torch_set_path(HAKIOS_TORCH_DEVICE, req_level, auto_off, &clamped);
	if (rc != 0) {
		fprintf(stderr, "cam27_photo: cannot write %s (%s)\n",
		    HAKIOS_TORCH_DEVICE, strerror(-rc));
		return 1;
	}
	uint32_t readback = clamped;
	(void)cam27_torch_read_path(HAKIOS_TORCH_DEVICE, &readback);
	printf("cam27_photo: torch set=%u (requested %d), readback=%u / %u%s\n",
	    clamped, req_level, readback, VAYU_TORCH_LEVEL_MAX,
	    auto_off ? " (auto-off armed)" : "");
	if (hold_ms > 0u) {
		cam27_sleep_ms(hold_ms);
		(void)cam27_torch_set_path(HAKIOS_TORCH_DEVICE, 0, false, NULL);
		printf("cam27_photo: torch OFF after %u ms\n", hold_ms);
	}
	return 0;
}

static int
cam27_cmd_snap(int argc, char **argv)
{
	uint32_t sensor = 1u, mode = 0u, frames = 1u;
	int32_t torch_req = -1;
	const char *preset, *out_path;
	int fd = -1;
	uint8_t *buf = NULL;
	size_t buf_cap = 0u;
	struct hakios_camera_frame last_hdr;
	bool have_frame = false;
	uint8_t *rgb = NULL;
	uint32_t ow = 0u, oh = 0u;
	struct cam27_isp_stats st;
	int ret = 1;

	if (argc < 5) {
		fprintf(stderr, "usage: %s snap <wide0|wide1|uw|front> <frames> <out.ppm> [--torch <0..1000>]\n", argv[0]);
		return 2;
	}
	preset = argv[2];
	if (!cam27_parse_sensor_preset(preset, &sensor, &mode)) {
		fprintf(stderr, "cam27_photo: unknown sensor preset '%s' (expected wide0|wide1|uw|front)\n", preset);
		return 2;
	}
	frames = (uint32_t)strtoul(argv[3], NULL, 0);
	if (frames == 0u) {
		frames = 1u;
	} else if (frames > 300u) {
		frames = 300u;
	}
	out_path = argv[4];
	for (int i = 5; i < argc; i++) {
		if (strcmp(argv[i], "--torch") == 0 && i + 1 < argc) {
			long v = strtol(argv[++i], NULL, 0);
			if (v < 0L) {
				v = 0L;
			} else if (v > (long)VAYU_TORCH_LEVEL_MAX) {
				v = (long)VAYU_TORCH_LEVEL_MAX;
			}
			torch_req = (int32_t)v;
		} else {
			fprintf(stderr, "cam27_photo: unknown option '%s'\n", argv[i]);
			return 2;
		}
	}

	cam27_torch_install_guards();
	if (torch_req > 0) {
		uint32_t clamped = 0u;
		int trc = cam27_torch_set_path(HAKIOS_TORCH_DEVICE, torch_req, true, &clamped);
		if (trc != 0) {
			fprintf(stderr, "cam27_photo: WARNING: torch level %d failed (%s), continuing without flash\n",
			    torch_req, strerror(-trc));
		} else {
			printf("cam27_photo: flash ON level=%u / %u (auto-off armed)\n", clamped, VAYU_TORCH_LEVEL_MAX);
			cam27_sleep_ms(CAM27_TORCH_SETTLE_MS);
		}
	}

	fd = open(HAKIOS_CAMERA_DEVICE, O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "cam27_photo: cannot open %s (%s)\n", HAKIOS_CAMERA_DEVICE, strerror(errno));
		goto out;
	}
	{
		int src = cam27_send_sensor_cmd(fd, sensor, mode);
		if (src != 0) {
			fprintf(stderr, "cam27_photo: SENSOR(%u, %u) refused (%s)\n",
			    sensor, mode, strerror(-src));
			goto out;
		}
	}

	/* Probe header first to learn frame geometry (stride * height) cleanly. */
	memset(&last_hdr, 0, sizeof(last_hdr));
	for (unsigned tries = 0u; tries < 8u; tries++) {
		ssize_t got = read(fd, &last_hdr, sizeof(last_hdr));
		if (got == (ssize_t)sizeof(last_hdr)) {
			if (memcmp(last_hdr.magic, HAKIOS_CAMERA_MAGIC, 8u) != 0 ||
			    last_hdr.header_bytes != (uint32_t)sizeof(last_hdr)) {
				fprintf(stderr, "cam27_photo: ABI mismatch (header_bytes=%u expected=%zu)\n",
				    last_hdr.header_bytes, sizeof(last_hdr));
				goto out;
			}
			if (last_hdr.sensor == sensor && last_hdr.mode == mode) {
				break;
			}
			continue;
		}
		if (got < 0 && errno == EAGAIN) {
			continue;
		}
		fprintf(stderr, "cam27_photo: probe header read failed (%s)\n",
		    got < 0 ? strerror(errno) : "short read");
		goto out;
	}

	if (last_hdr.width < 2u || last_hdr.height < 2u ||
	    last_hdr.stride < vayu_raw10_stride(last_hdr.width)) {
		fprintf(stderr, "cam27_photo: invalid geometry %ux%u stride=%u\n",
		    last_hdr.width, last_hdr.height, last_hdr.stride);
		goto out;
	}

	buf_cap = sizeof(struct hakios_camera_frame) + (size_t)last_hdr.stride * (size_t)last_hdr.height;
	buf = (uint8_t *)malloc(buf_cap);
	if (buf == NULL) {
		fprintf(stderr, "cam27_photo: OOM allocating %zu bytes\n", buf_cap);
		goto out;
	}

	/* Capture `frames` full frames (header + RAW10 in a single read() per frame). */
	for (uint32_t i = 0u; i < frames; i++) {
		ssize_t got = read(fd, buf, buf_cap);
		if (got < (ssize_t)sizeof(struct hakios_camera_frame)) {
			fprintf(stderr, "cam27_photo: frame %u/%u read failed (%s)\n",
			    i + 1u, frames, got < 0 ? strerror(errno) : "short read");
			goto out;
		}
		memcpy(&last_hdr, buf, sizeof(last_hdr));
		if (memcmp(last_hdr.magic, HAKIOS_CAMERA_MAGIC, 8u) != 0 ||
		    last_hdr.header_bytes != (uint32_t)sizeof(last_hdr)) {
			fprintf(stderr, "cam27_photo: frame %u ABI mismatch\n", i + 1u);
			goto out;
		}
		size_t need = sizeof(struct hakios_camera_frame) + (size_t)last_hdr.stride * (size_t)last_hdr.height;
		if ((size_t)got < need) {
			fprintf(stderr, "cam27_photo: frame %u truncated (%zd < %zu)\n", i + 1u, got, need);
			goto out;
		}
		have_frame = true;
	}

	/* Turn torch OFF immediately once capture finishes, before ISP/file I/O. */
	if (g_torch_auto_off) {
		(void)cam27_torch_set_path(HAKIOS_TORCH_DEVICE, 0, false, NULL);
		printf("cam27_photo: flash OFF\n");
	}

	if (!have_frame) {
		fprintf(stderr, "cam27_photo: no frame captured\n");
		goto out;
	}

	{
		const uint8_t *raw = buf + last_hdr.header_bytes;
		size_t raw_bytes = buf_cap - last_hdr.header_bytes;
		int prc = cam27_demosaic_and_process(&last_hdr, raw, raw_bytes, &rgb, &ow, &oh, &st);
		if (prc != 0) {
			fprintf(stderr, "cam27_photo: ISP demosaic failed (%s)\n", strerror(-prc));
			goto out;
		}
		int wrc = cam27_write_ppm(out_path, rgb, ow, oh);
		if (wrc != 0) {
			fprintf(stderr, "cam27_photo: failed to write %s (%s)\n", out_path, strerror(-wrc));
			goto out;
		}
	}

	printf("cam27_photo: PASS preset=%s sensor=%u mode=%u seq=%llu raw=%ux%u bayer=%u black=%u "
	    "exp=%u/%u gain=%#x(1x=%#x) -> ppm=%ux%u '%s'\n",
	    preset, last_hdr.sensor, last_hdr.mode, (unsigned long long)last_hdr.sequence,
	    last_hdr.width, last_hdr.height, last_hdr.bayer, last_hdr.black,
	    last_hdr.exposure_lines, last_hdr.frame_lines, last_hdr.gain, last_hdr.gain_unity,
	    ow, oh, out_path);
	printf("cam27_photo: STATS mean_above_black R=%.2f G=%.2f B=%.2f | 1%%_bright=%.1f | "
	    "sharpness=%.2f | awb=(%.3f, %.3f, %.3f)\n",
	    st.mean_r, st.mean_g, st.mean_b, st.bright_1pct, st.sharpness,
	    (double)st.awb_r, (double)st.awb_g, (double)st.awb_b);
	ret = 0;

out:
	if (g_torch_auto_off) {
		(void)cam27_torch_set_path(HAKIOS_TORCH_DEVICE, 0, false, NULL);
	}
	free(rgb);
	free(buf);
	if (fd >= 0) {
		close(fd);
	}
	return ret;
}

static void
cam27_usage(const char *prog)
{
	fprintf(stderr,
	    "usage:\n"
	    "  %s torch <0..1000|status> [--ms <duration_ms>]\n"
	    "  %s snap <wide0|wide1|uw|front> <frames> <out.ppm> [--torch <0..1000>]\n",
	    prog, prog);
}

int
main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc < 2) {
		cam27_usage(argv[0]);
		return 2;
	}
	if (strcmp(argv[1], "torch") == 0) {
		return cam27_cmd_torch(argc, argv);
	}
	if (strcmp(argv[1], "snap") == 0) {
		return cam27_cmd_snap(argc, argv);
	}
	cam27_usage(argv[0]);
	return 2;
}

#endif /* CAM27_PHOTO_LIBRARY */
