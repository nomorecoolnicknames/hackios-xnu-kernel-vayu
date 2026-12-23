/*
 * mac13_cam_photo.c -- Hardened macOS 13.4 (arm64) Flash-Photo CLI tool for HakiOS
 * on POCO X3 Pro (vayu, SM8150) -- Round F45 (F45-04).
 *
 * Interfaces directly with mac-f12 XNU kernel character devices:
 *   - /dev/hakios-torch   (bsd/dev/hakios.torch.c, boot-arg torch=3 [vayu_torch_fix=1])
 *                         write(uint32_t level 0..1000), read(uint32_t current_level)
 *   - /dev/hakios-camera  (bsd/dev/vayu_camera.c, boot-arg vayu_camera=6 vayu_camera_xnu_tlmm=1
 *                          vayu_cam_pins=1 [vayu_cam_uw=1 vayu_cam_uw_pin=1])
 *                         ABI defined in bsd/sys/hakios.camera.h:
 *                           magic   = "RWFRAME1"
 *                           cmd     = struct hakios_camera_command (24 B, HAKIOS_CAMERA_SENSOR = 3)
 *                           frame   = struct hakios_camera_frame   (120 B + MIPI RAW10 payload)
 *
 * F45-04 fixes over F43-10:
 *   1. Accepts BOTH numeric (1/2/3, plus 0 explicitly aliased to rear IMX582 ABI sensor 1)
 *      AND named (rear/back/wide/main/1x/imx582, front/selfie/s5k3t2,
 *      uw/ultrawide/ultra/0.5x/ov8856, case-insensitive) sensors, plus `--opt=val` syntax.
 *   2. Accepts `--flash <0|1|on|off|2..1000>` (and bare `--flash`) in addition to `--torch <0..1000>`,
 *      verifying PM8150L torch readback state after 150 ms LED ramp settle.
 *   3. Encodes REAL valid Baseline JFIF JPEG files (`FF D8 FF E0 ... FF D9`) when `--out` ends
 *      in `.jpg`/`.jpeg` (or `--format jpg`), while preserving binary PPM P6 for `.ppm`.
 *   4. Refuses silent fake/black images: retries up to 3 extra frames if raw signal is dead/black
 *      (`raw_mean == 0 && max_y <= 1`), exiting rc=3 without writing a black file unless `--allow-black`.
 *   5. Fixes MIPI RAW10 min stride formula `(((width + 3) / 4) * 5)` to prevent OOB over-read when
 *      `width % 4 != 0`, dynamically grows read buffer if actual header exceeds probe, verifies
 *      `hdr.sensor == sensor`, and uses atomic temp-file + rename writes.
 *
 * Safety invariants:
 *   - PM8150L flash/torch is ALWAYS extinguished via atexit() + async-signal-safe handlers
 *     (SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGPIPE, SIGALRM, SIGABRT) + hard alarm() leash (<= 15 s).
 *   - Front sensor (S5K3T2, sensor 2) clamps flash/torch to 0 unless `--allow-front-torch` is passed.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifdef __APPLE__
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#endif

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#include <sys/sysctl.h>
#endif
#include "mac13_jpeg_enc.h"

/* F47_08_CAM_PHOTO_BOOTARG_HELPER: opt-in macos_f47_polish=1 gate (default 0) */
static bool g_f47_wide_awb = false;
static bool g_f47_exif_enable = false;
static const char *g_f47_exif_make = "POCO";
static const char *g_f47_exif_model = "vayu HakiOS";
static bool g_f47_exif_flash_fired = false;

static inline bool
mac13_f47_bootarg_polish_enabled(void)
{
#ifdef __APPLE__
	char bootargs[4096];
	size_t blen = sizeof(bootargs) - 1u;
	memset(bootargs, 0, sizeof(bootargs));
	if (sysctlbyname("kern.bootargs", bootargs, &blen, NULL, 0) == 0) {
		return vayu_f47_polish_enabled(bootargs);
	}
#endif
	return false;
}

static inline void
mac13_f47_format_utc_datetime(char out[20])
{
	time_t now = time(NULL);
	struct tm g;
	memset(&g, 0, sizeof(g));
	if (now > 0 && gmtime_r(&now, &g) != NULL) {
		int yr = g.tm_year + 1900;
		int mo = g.tm_mon + 1;
		int dy = g.tm_mday;
		int hr = g.tm_hour;
		int mn = g.tm_min;
		int sc = (g.tm_sec >= 0 && g.tm_sec <= 59) ? g.tm_sec : 0;
		if (yr >= 1970 && yr <= 9999 && mo >= 1 && mo <= 12 && dy >= 1 && dy <= 31 &&
		    hr >= 0 && hr <= 23 && mn >= 0 && mn <= 59) {
			out[0]  = (char)('0' + (yr / 1000) % 10);
			out[1]  = (char)('0' + (yr / 100)  % 10);
			out[2]  = (char)('0' + (yr / 10)   % 10);
			out[3]  = (char)('0' + (yr % 10));
			out[4]  = ':';
			out[5]  = (char)('0' + (mo / 10));
			out[6]  = (char)('0' + (mo % 10));
			out[7]  = ':';
			out[8]  = (char)('0' + (dy / 10));
			out[9]  = (char)('0' + (dy % 10));
			out[10] = ' ';
			out[11] = (char)('0' + (hr / 10));
			out[12] = (char)('0' + (hr % 10));
			out[13] = ':';
			out[14] = (char)('0' + (mn / 10));
			out[15] = (char)('0' + (mn % 10));
			out[16] = ':';
			out[17] = (char)('0' + (sc / 10));
			out[18] = (char)('0' + (sc % 10));
			out[19] = '\0';
			return;
		}
	}
	memcpy(out, "2026:12:23 00:00:00", 20u);
}

/* ---- Exact kernel ABI from bsd/sys/hakios.camera.h & bsd/dev/hakios.torch.c ------------------- */

#define HAKIOS_CAMERA_DEVICE       "/dev/hakios-camera"
#define HAKIOS_CAMERA_MAGIC        "RWFRAME1"
#define HAKIOS_CAMERA_NO_FOCUS     0xffffffffu
#define HAKIOS_TORCH_DEVICE        "/dev/hakios-torch"
#define HAKIOS_TORCH_MAX_LEVEL     1000u
#define MAC13_MAX_TORCH_SEC_LIMIT  15u
#define MAC13_MAX_WARMUP_FRAMES    30u
#define MAC13_MAX_FRAME_DIM        8192u
#define MAC13_DEFAULT_JPEG_QUALITY 90
#define MAC13_BLACK_EXTRA_RETRIES  3u

enum {
	HAKIOS_CAMERA_EXPOSURE = 1,
	HAKIOS_CAMERA_KEEP     = 2,
	HAKIOS_CAMERA_SENSOR   = 3,
	HAKIOS_CAMERA_FOCUS    = 4,
};

enum {
	VAYU_SENSOR_MACRO = 0,
	VAYU_SENSOR_REAR  = 1, /* IMX582 1x wide */
	VAYU_SENSOR_FRONT = 2, /* S5K3T2 front */
	VAYU_SENSOR_UW    = 3, /* OV8856 0.5x ultrawide (requires vayu_cam_uw=1 vayu_cam_uw_pin=1) */
};

typedef enum {
	MAC13_FMT_AUTO = 0,
	MAC13_FMT_JPEG = 1,
	MAC13_FMT_PPM  = 2,
} mac13_out_fmt_t;

struct hakios_camera_frame {
	char     magic[8];        /* HAKIOS_CAMERA_MAGIC ("RWFRAME1") */
	uint32_t header_bytes;    /* sizeof(struct hakios_camera_frame) == 120 */
	uint32_t width;
	uint32_t height;
	uint32_t stride;          /* bytes per RAW10 line */
	uint32_t format;          /* 1: MIPI RAW10, 4 pixels in 5 bytes */
	uint32_t bayer;           /* 0 RGGB, 1 GRBG, 2 GBRG, 3 BGGR */
	uint32_t black;           /* black level in 10-bit steps */
	uint64_t sequence;
	uint64_t time;
	uint32_t exposure_lines;
	uint32_t line_ns;
	uint32_t gain;
	uint32_t gain_unity;
	uint32_t gain_max;
	uint32_t frame_lines;
	uint32_t frame_lines_min;
	uint32_t frame_lines_max;
	uint32_t margin;
	uint32_t sensor;
	uint32_t mode;
	uint32_t focus;
	uint32_t reserved[4];
};

struct hakios_camera_command {
	uint32_t command;
	uint32_t bytes;
	uint32_t a;
	uint32_t b;
	uint32_t c;
	uint32_t d;
};

_Static_assert(sizeof(struct hakios_camera_frame) == 120,
    "hakios_camera_frame ABI size must be 120 bytes");
_Static_assert(sizeof(struct hakios_camera_command) == 24,
    "hakios_camera_command ABI size must be 24 bytes");

typedef struct {
	uint32_t width;
	uint32_t height;
	double   mean_r;
	double   mean_g;
	double   mean_b;
	double   mean_y;
	double   p01_y;
	double   p50_y;
	double   p99_y;
	uint8_t  min_y;
	uint8_t  max_y;
	double   nonzero_pct;
	uint32_t raw_mean_above_black;
	size_t   out_bytes;
	mac13_out_fmt_t out_fmt;
} mac13_frame_stats_t;

/* ---- Case-insensitive string helpers & CLI option parsers ------------------------------------- */

static bool
mac13_strieq(const char *a, const char *b)
{
	if (a == NULL || b == NULL) {
		return false;
	}
	while (*a != '\0' && *b != '\0') {
		if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
			return false;
		}
		a++;
		b++;
	}
	return (*a == '\0' && *b == '\0');
}

static bool
mac13_parse_u32_strict(const char *s, uint32_t *out)
{
	if (s == NULL || s[0] == '\0') {
		return false;
	}
	uint64_t acc = 0u;
	for (const char *p = s; *p != '\0'; p++) {
		if (*p < '0' || *p > '9') {
			return false;
		}
		acc = acc * 10u + (uint64_t)(*p - '0');
		if (acc > UINT32_MAX) {
			return false;
		}
	}
	if (out != NULL) {
		*out = (uint32_t)acc;
	}
	return true;
}

/*
 * Parse sensor specifier:
 *   Rear Wide IMX582 (ABI sensor 1): "1", "0" (aliased -> *was_zero_alias=true),
 *                                     "rear", "back", "wide", "main", "1x", "imx582"
 *   Front S5K3T2     (ABI sensor 2): "2", "front", "selfie", "s5k3t2"
 *   Ultrawide OV8856 (ABI sensor 3): "3", "uw", "ultrawide", "ultra", "0.5x", "ov8856"
 */
static int
mac13_parse_sensor_arg(const char *s, uint32_t *out, bool *was_zero_alias)
{
	if (was_zero_alias != NULL) {
		*was_zero_alias = false;
	}
	if (s == NULL || s[0] == '\0' || out == NULL) {
		return -EINVAL;
	}
	if (strcmp(s, "0") == 0) {
		*out = VAYU_SENSOR_REAR;
		if (was_zero_alias != NULL) {
			*was_zero_alias = true;
		}
		return 0;
	}
	if (strcmp(s, "1") == 0 || mac13_strieq(s, "rear") || mac13_strieq(s, "back") ||
	    mac13_strieq(s, "wide") || mac13_strieq(s, "main") || mac13_strieq(s, "1x") ||
	    mac13_strieq(s, "imx582")) {
		*out = VAYU_SENSOR_REAR;
		return 0;
	}
	if (strcmp(s, "2") == 0 || mac13_strieq(s, "front") || mac13_strieq(s, "selfie") ||
	    mac13_strieq(s, "s5k3t2")) {
		*out = VAYU_SENSOR_FRONT;
		return 0;
	}
	if (strcmp(s, "3") == 0 || mac13_strieq(s, "uw") || mac13_strieq(s, "ultrawide") ||
	    mac13_strieq(s, "ultra") || mac13_strieq(s, "0.5x") || mac13_strieq(s, "ov8856")) {
		*out = VAYU_SENSOR_UW;
		return 0;
	}
	return -EINVAL;
}

/*
 * Parse `--flash` value:
 *   "0" | "off" | "false" | "no" -> 0
 *   "1" | "on"  | "true"  | "yes" -> HAKIOS_TORCH_MAX_LEVEL (1000)
 *   "2".."1000" -> explicit permille level (clamped to 1000)
 */
static int
mac13_parse_flash_arg(const char *s, uint32_t *out_level)
{
	if (s == NULL || s[0] == '\0' || out_level == NULL) {
		return -EINVAL;
	}
	if (mac13_strieq(s, "off") || mac13_strieq(s, "false") || mac13_strieq(s, "no")) {
		*out_level = 0u;
		return 0;
	}
	if (mac13_strieq(s, "on") || mac13_strieq(s, "true") || mac13_strieq(s, "yes")) {
		*out_level = HAKIOS_TORCH_MAX_LEVEL;
		return 0;
	}
	uint32_t v = 0u;
	if (!mac13_parse_u32_strict(s, &v)) {
		return -EINVAL;
	}
	if (v == 0u) {
		*out_level = 0u;
	} else if (v == 1u) {
		*out_level = HAKIOS_TORCH_MAX_LEVEL;
	} else if (v > HAKIOS_TORCH_MAX_LEVEL) {
		*out_level = HAKIOS_TORCH_MAX_LEVEL;
	} else {
		*out_level = v;
	}
	return 0;
}

static mac13_out_fmt_t
mac13_detect_out_format(const char *out_path, mac13_out_fmt_t explicit_fmt)
{
	if (explicit_fmt != MAC13_FMT_AUTO) {
		return explicit_fmt;
	}
	if (out_path == NULL || out_path[0] == '\0') {
		return MAC13_FMT_JPEG;
	}
	const char *dot = strrchr(out_path, '.');
	if (dot != NULL) {
		if (mac13_strieq(dot, ".ppm") || mac13_strieq(dot, ".pnm")) {
			return MAC13_FMT_PPM;
		}
		if (mac13_strieq(dot, ".jpg") || mac13_strieq(dot, ".jpeg")) {
			return MAC13_FMT_JPEG;
		}
	}
	return MAC13_FMT_JPEG;
}

static const char *
mac13_sensor_name(uint32_t sensor)
{
	switch (sensor) {
	case VAYU_SENSOR_REAR:  return "rear-imx582";
	case VAYU_SENSOR_FRONT: return "front-s5k3t2";
	case VAYU_SENSOR_UW:    return "ultrawide-ov8856";
	default:                return "unknown";
	}
}

/* ---- Async-signal-safe torch safety guard ----------------------------------------------------- */

static volatile sig_atomic_t g_torch_fd = -1;
static volatile sig_atomic_t g_torch_armed = 0;
static volatile sig_atomic_t g_torch_off_calls = 0;
static char g_torch_dev_path[256] = HAKIOS_TORCH_DEVICE;
static bool g_atexit_registered = false;

static void
mac13_sleep_ms(uint32_t ms)
{
	struct timespec ts;
	ts.tv_sec = (time_t)(ms / 1000u);
	ts.tv_nsec = (long)((ms % 1000u) * 1000000u);
	while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
		/* retry remaining duration */
	}
}

/* Strictly POSIX async-signal-safe: uses only open/write/close on static state. */
static void
mac13_torch_force_off_async_safe(void)
{
	uint32_t zero = 0u;
	int fd = (int)g_torch_fd;
	bool opened_here = false;

	if (fd < 0 && g_torch_armed) {
		fd = open(g_torch_dev_path, O_WRONLY | O_NONBLOCK);
		opened_here = (fd >= 0);
	}
	if (fd >= 0) {
		for (int tries = 0; tries < 4; tries++) {
			ssize_t n = write(fd, &zero, sizeof(zero));
			if (n == (ssize_t)sizeof(zero)) {
				break;
			}
			if (n < 0 && errno == EINTR) {
				continue;
			}
			break;
		}
		if (opened_here) {
			(void)close(fd);
		}
	}
	g_torch_armed = 0;
	g_torch_off_calls++;
}

static void
mac13_torch_atexit_handler(void)
{
	if (g_torch_armed || g_torch_fd >= 0) {
		mac13_torch_force_off_async_safe();
		if (g_torch_fd >= 0) {
			(void)close((int)g_torch_fd);
			g_torch_fd = -1;
		}
	}
}

static void
mac13_torch_signal_handler(int sig)
{
	mac13_torch_force_off_async_safe();
	(void)signal(sig, SIG_DFL);
	_exit(128 + (sig & 0x7f));
}

static void
mac13_torch_install_guards(const char *torch_dev_path)
{
	static const int kSigs[] = { SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGPIPE, SIGALRM, SIGABRT };

	if (torch_dev_path != NULL && torch_dev_path[0] != '\0') {
		size_t n = strlen(torch_dev_path);
		if (n >= sizeof(g_torch_dev_path)) {
			n = sizeof(g_torch_dev_path) - 1u;
		}
		memcpy(g_torch_dev_path, torch_dev_path, n);
		g_torch_dev_path[n] = '\0';
	}
	if (!g_atexit_registered) {
		(void)atexit(mac13_torch_atexit_handler);
		g_atexit_registered = true;
	}
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = mac13_torch_signal_handler;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	for (size_t i = 0; i < sizeof(kSigs) / sizeof(kSigs[0]); i++) {
		(void)sigaction(kSigs[i], &sa, NULL);
	}
}

static int
mac13_torch_set(const char *torch_dev_path, uint32_t level, uint32_t max_sec)
{
	if (level > HAKIOS_TORCH_MAX_LEVEL) {
		level = HAKIOS_TORCH_MAX_LEVEL;
	}
	if (max_sec > MAC13_MAX_TORCH_SEC_LIMIT) {
		max_sec = MAC13_MAX_TORCH_SEC_LIMIT;
	}
	mac13_torch_install_guards(torch_dev_path);

	if (g_torch_fd < 0) {
		int fd = open(g_torch_dev_path, O_RDWR);
		if (fd < 0) {
			fd = open(g_torch_dev_path, O_WRONLY);
		}
		if (fd < 0) {
			return -errno;
		}
		g_torch_fd = fd;
	}

	if (level > 0u) {
		g_torch_armed = 1;
		if (max_sec > 0u) {
			(void)alarm(max_sec);
		}
	}

	ssize_t n;
	do {
		n = write((int)g_torch_fd, &level, sizeof(level));
	} while (n < 0 && errno == EINTR);

	if (n != (ssize_t)sizeof(level)) {
		int err = (n < 0) ? errno : EIO;
		if (level > 0u) {
			mac13_torch_force_off_async_safe();
			(void)alarm(0u);
		}
		return -err;
	}

	if (level == 0u) {
		(void)alarm(0u);
		g_torch_armed = 0;
	}
	return 0;
}

static int
mac13_torch_read_level(const char *torch_dev_path, uint32_t *out_level)
{
	if (out_level == NULL) {
		return -EINVAL;
	}
	const char *path = (torch_dev_path != NULL && torch_dev_path[0] != '\0')
	    ? torch_dev_path : HAKIOS_TORCH_DEVICE;
	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		return -errno;
	}
	uint32_t v = 0u;
	ssize_t n;
	do {
		n = read(fd, &v, sizeof(v));
	} while (n < 0 && errno == EINTR);
	int saved = errno;
	(void)close(fd);
	if (n != (ssize_t)sizeof(v)) {
		return (n < 0) ? -saved : -EIO;
	}
	*out_level = v;
	return 0;
}

static void
mac13_torch_close_safely(void)
{
	if (g_torch_armed) {
		mac13_torch_force_off_async_safe();
	}
	(void)alarm(0u);
	if (g_torch_fd >= 0) {
		uint32_t zero = 0u;
		ssize_t n = write((int)g_torch_fd, &zero, sizeof(zero));
		(void)n;
		(void)close((int)g_torch_fd);
		g_torch_fd = -1;
	}
}

/* ---- MIPI RAW10 unpacking & Bayer-to-RGB888 demosaic ------------------------------------------ */

/*
 * Exact minimum stride in bytes for MIPI RAW10: each group of up to 4 pixels occupies
 * 5 bytes (4 MSB bytes + 1 packed LSB byte at index +4).
 */
static inline size_t
mac13_raw10_min_stride(uint32_t width)
{
	return (((size_t)width + 3u) / 4u) * 5u;
}

/* Unpack 4 consecutive MIPI RAW10 pixels from a 5-byte group (exact camera_isp.c convention). */
static inline void
mac13_raw10_unpack4(const uint8_t g[5], uint16_t out[4])
{
	uint8_t lsbs = g[4];
	out[0] = (uint16_t)(((uint16_t)g[0] << 2) | ((lsbs >> 0) & 3u));
	out[1] = (uint16_t)(((uint16_t)g[1] << 2) | ((lsbs >> 2) & 3u));
	out[2] = (uint16_t)(((uint16_t)g[2] << 2) | ((lsbs >> 4) & 3u));
	out[3] = (uint16_t)(((uint16_t)g[3] << 2) | ((lsbs >> 6) & 3u));
}

/* Unpack a full RAW10 row of `width` pixels into `dst` (must hold `width` uint16_t entries). */
static int
mac13_raw10_unpack_row(const uint8_t *src, size_t src_bytes, uint32_t width, uint16_t *dst)
{
	if (src == NULL || dst == NULL || width == 0u || width > MAC13_MAX_FRAME_DIM) {
		return -EINVAL;
	}
	if (src_bytes < mac13_raw10_min_stride(width)) {
		return -EINVAL;
	}
	uint32_t x = 0u;
	size_t off = 0u;
	while (x + 4u <= width) {
		mac13_raw10_unpack4(src + off, dst + x);
		x += 4u;
		off += 5u;
	}
	if (x < width) {
		uint32_t rem = width - x;
		uint8_t lsbs = src[off + 4u];
		for (uint32_t k = 0u; k < rem; k++) {
			dst[x + k] = (uint16_t)(((uint16_t)src[off + k] << 2) | ((lsbs >> (k * 2u)) & 3u));
		}
	}
	return 0;
}

/* Integer sRGB gamma LUT (0..1023 linear 10-bit -> 0..255 sRGB 8-bit) without requiring libm. */
static uint8_t g_srgb_lut[1024];
static bool g_srgb_lut_ready = false;

static uint32_t
mac13_isqrt32(uint32_t v)
{
	uint32_t res = 0u;
	uint32_t bit = 1u << 30;
	while (bit > v) {
		bit >>= 2;
	}
	while (bit != 0u) {
		if (v >= res + bit) {
			v -= res + bit;
			res = (res >> 1) + bit;
		} else {
			res >>= 1;
		}
		bit >>= 2;
	}
	return res;
}

static void
mac13_init_srgb_lut(void)
{
	if (g_srgb_lut_ready) {
		return;
	}
	for (uint32_t i = 0u; i < 1024u; i++) {
		if (i == 0u) {
			g_srgb_lut[i] = 0u;
			continue;
		}
		if (i <= 8u) {
			uint32_t v = (i * 12u + 4u) / 8u;
			g_srgb_lut[i] = (uint8_t)(v > 255u ? 255u : v);
			continue;
		}
		uint32_t sq = mac13_isqrt32(i * 65535u / 1023u);
		uint32_t lin = (i * 255u + 511u) / 1023u;
		uint32_t y = (sq * 4u + lin) / 5u;
		g_srgb_lut[i] = (uint8_t)(y > 255u ? 255u : y);
	}
	g_srgb_lut_ready = true;
}

static inline uint8_t
mac13_linear10_to_srgb8(uint32_t v10)
{
	if (v10 > 1023u) {
		v10 = 1023u;
	}
	return g_srgb_lut[v10];
}

/* Validate frame header and payload length before touching any pixel bytes. */
static int
mac13_validate_frame(const struct hakios_camera_frame *hdr, size_t payload_bytes)
{
	if (hdr == NULL) {
		return -EINVAL;
	}
	if (memcmp(hdr->magic, HAKIOS_CAMERA_MAGIC, 8) != 0) {
		return -EBADMSG;
	}
	if (hdr->header_bytes < sizeof(struct hakios_camera_frame)) {
		return -EBADMSG;
	}
	if (hdr->format != 1u) {
		return -ENOTSUP;
	}
	if (hdr->width < 4u || hdr->height < 2u ||
	    hdr->width > MAC13_MAX_FRAME_DIM || hdr->height > MAC13_MAX_FRAME_DIM) {
		return -EINVAL;
	}
	if ((hdr->width & 1u) != 0u || (hdr->height & 1u) != 0u) {
		return -EINVAL;
	}
	if (hdr->bayer > 3u || hdr->black >= 1023u) {
		return -EINVAL;
	}
	size_t min_stride = mac13_raw10_min_stride(hdr->width);
	if (hdr->stride < min_stride) {
		return -EINVAL;
	}
	if (payload_bytes / hdr->stride < hdr->height) {
		return -ENOBUFS;
	}
	return 0;
}

/*
 * Demosaic MIPI RAW10 into RGB888 using 2x2 Bayer cells (half-res: width/2 x height/2)
 * or full-res (width x height, duplicating each 2x2 cell cleanly with zero edge OOB).
 * Applies black-level subtraction, bounded gray-world AWB, and sRGB gamma LUT.
 */
static int
mac13_raw10_demosaic_rgb(const struct hakios_camera_frame *hdr,
    const uint8_t *raw, size_t payload_bytes,
    bool full_res, uint8_t *rgb_out, size_t rgb_out_bytes,
    uint32_t *out_w, uint32_t *out_h, uint32_t *out_raw_mean_above_black)
{
	int rc = mac13_validate_frame(hdr, payload_bytes);
	if (rc != 0) {
		return rc;
	}
	if (raw == NULL || rgb_out == NULL || out_w == NULL || out_h == NULL) {
		return -EINVAL;
	}

	uint32_t cw = hdr->width / 2u;
	uint32_t ch = hdr->height / 2u;
	uint32_t ow = full_res ? hdr->width : cw;
	uint32_t oh = full_res ? hdr->height : ch;
	size_t need = (size_t)ow * (size_t)oh * 3u;
	if (rgb_out_bytes < need) {
		return -ENOBUFS;
	}

	mac13_init_srgb_lut();

	uint16_t *row0 = (uint16_t *)malloc((size_t)hdr->width * sizeof(uint16_t));
	uint16_t *row1 = (uint16_t *)malloc((size_t)hdr->width * sizeof(uint16_t));
	if (row0 == NULL || row1 == NULL) {
		free(row0);
		free(row1);
		return -ENOMEM;
	}

	static const int kRedIdx[4]  = { 0, 1, 2, 3 };
	static const int kBlueIdx[4] = { 3, 2, 1, 0 };
	static const int kG0Idx[4]   = { 1, 0, 0, 1 };
	static const int kG1Idx[4]   = { 2, 3, 3, 2 };
	int ri = kRedIdx[hdr->bayer & 3u];
	int bi = kBlueIdx[hdr->bayer & 3u];
	int g0i = kG0Idx[hdr->bayer & 3u];
	int g1i = kG1Idx[hdr->bayer & 3u];
	uint32_t black = hdr->black;
	uint32_t range = 1023u - black;
	if (range == 0u) {
		range = 1u;
	}

	/* Pass 1: measure channel sums on subsampled cells for bounded gray-world AWB */
	uint64_t sum_r = 0, sum_g = 0, sum_b = 0, samples = 0;
	uint32_t step_y = (ch >= 128u) ? 4u : 1u;
	uint32_t step_x = (cw >= 128u) ? 4u : 1u;
	for (uint32_t cy = 0u; cy < ch; cy += step_y) {
		const uint8_t *s0 = raw + (size_t)(cy * 2u) * hdr->stride;
		const uint8_t *s1 = raw + (size_t)(cy * 2u + 1u) * hdr->stride;
		(void)mac13_raw10_unpack_row(s0, hdr->stride, hdr->width, row0);
		(void)mac13_raw10_unpack_row(s1, hdr->stride, hdr->width, row1);
		for (uint32_t cx = 0u; cx < cw; cx += step_x) {
			uint32_t x2 = cx * 2u;
			uint32_t c[4];
			c[0] = (row0[x2]     > black) ? (uint32_t)(row0[x2]     - black) : 0u;
			c[1] = (row0[x2 + 1] > black) ? (uint32_t)(row0[x2 + 1] - black) : 0u;
			c[2] = (row1[x2]     > black) ? (uint32_t)(row1[x2]     - black) : 0u;
			c[3] = (row1[x2 + 1] > black) ? (uint32_t)(row1[x2 + 1] - black) : 0u;
			sum_r += c[ri];
			sum_g += (c[g0i] + c[g1i]) / 2u;
			sum_b += c[bi];
			samples++;
		}
	}

	uint32_t raw_mean = (samples > 0u) ? (uint32_t)((sum_r + 2u * sum_g + sum_b) / (4u * samples)) : 0u;
	if (out_raw_mean_above_black != NULL) {
		*out_raw_mean_above_black = raw_mean;
	}

	/* F47_08_WIDER_AWB_CLAMP: Q8.8 AWB gains: [0.5x, 3.0x] under macos_f47_polish=1,
	 * legacy [0.75x, 2.0x] when off. */
	uint32_t r_gain = vayu_f47_awb_compute_gain_q8(sum_g, sum_r, samples, g_f47_wide_awb);
	uint32_t b_gain = vayu_f47_awb_compute_gain_q8(sum_g, sum_b, samples, g_f47_wide_awb);

	/* Pass 2: demosaic all cells */
	for (uint32_t cy = 0u; cy < ch; cy++) {
		const uint8_t *s0 = raw + (size_t)(cy * 2u) * hdr->stride;
		const uint8_t *s1 = raw + (size_t)(cy * 2u + 1u) * hdr->stride;
		(void)mac13_raw10_unpack_row(s0, hdr->stride, hdr->width, row0);
		(void)mac13_raw10_unpack_row(s1, hdr->stride, hdr->width, row1);

		for (uint32_t cx = 0u; cx < cw; cx++) {
			uint32_t x2 = cx * 2u;
			uint32_t c[4];
			c[0] = (row0[x2]     > black) ? (uint32_t)(row0[x2]     - black) : 0u;
			c[1] = (row0[x2 + 1] > black) ? (uint32_t)(row0[x2 + 1] - black) : 0u;
			c[2] = (row1[x2]     > black) ? (uint32_t)(row1[x2]     - black) : 0u;
			c[3] = (row1[x2 + 1] > black) ? (uint32_t)(row1[x2 + 1] - black) : 0u;

			uint32_t r10 = ((c[ri] * 1023u) / range * r_gain) >> 8;
			uint32_t g10 = (((c[g0i] + c[g1i]) / 2u) * 1023u) / range;
			uint32_t b10 = ((c[bi] * 1023u) / range * b_gain) >> 8;

			uint8_t r8 = mac13_linear10_to_srgb8(r10);
			uint8_t g8 = mac13_linear10_to_srgb8(g10);
			uint8_t b8 = mac13_linear10_to_srgb8(b10);

			if (!full_res) {
				uint8_t *p = rgb_out + ((size_t)cy * cw + cx) * 3u;
				p[0] = r8;
				p[1] = g8;
				p[2] = b8;
			} else {
				uint8_t *p00 = rgb_out + ((size_t)(cy * 2u) * ow + x2) * 3u;
				uint8_t *p01 = p00 + 3u;
				uint8_t *p10 = rgb_out + ((size_t)(cy * 2u + 1u) * ow + x2) * 3u;
				uint8_t *p11 = p10 + 3u;
				p00[0] = r8; p00[1] = g8; p00[2] = b8;
				p01[0] = r8; p01[1] = g8; p01[2] = b8;
				p10[0] = r8; p10[1] = g8; p10[2] = b8;
				p11[0] = r8; p11[1] = g8; p11[2] = b8;
			}
		}
	}

	free(row0);
	free(row1);
	*out_w = ow;
	*out_h = oh;
	return 0;
}

static void
mac13_compute_rgb_stats(const uint8_t *rgb, uint32_t w, uint32_t h,
    uint32_t raw_mean_above_black, mac13_frame_stats_t *st)
{
	memset(st, 0, sizeof(*st));
	st->width = w;
	st->height = h;
	st->raw_mean_above_black = raw_mean_above_black;
	if (rgb == NULL || w == 0u || h == 0u) {
		return;
	}

	size_t n = (size_t)w * (size_t)h;
	uint64_t sr = 0, sg = 0, sb = 0, sy = 0, nonzero = 0;
	uint64_t hist[256];
	memset(hist, 0, sizeof(hist));
	uint8_t min_y = 255u, max_y = 0u;

	for (size_t i = 0u; i < n; i++) {
		uint8_t r = rgb[i * 3u + 0u];
		uint8_t g = rgb[i * 3u + 1u];
		uint8_t b = rgb[i * 3u + 2u];
		uint8_t y = (uint8_t)((77u * r + 150u * g + 29u * b + 128u) >> 8);
		sr += r;
		sg += g;
		sb += b;
		sy += y;
		hist[y]++;
		if (y < min_y) min_y = y;
		if (y > max_y) max_y = y;
		if (y > 2u) nonzero++;
	}

	st->mean_r = (double)sr / (double)n;
	st->mean_g = (double)sg / (double)n;
	st->mean_b = (double)sb / (double)n;
	st->mean_y = (double)sy / (double)n;
	st->min_y = min_y;
	st->max_y = max_y;
	st->nonzero_pct = 100.0 * (double)nonzero / (double)n;

	uint64_t t01 = (n * 1u) / 100u;
	uint64_t t50 = (n * 50u) / 100u;
	uint64_t t99 = (n * 99u) / 100u;
	uint64_t acc = 0u;
	bool got01 = false, got50 = false, got99 = false;
	for (uint32_t v = 0u; v < 256u; v++) {
		acc += hist[v];
		if (!got01 && acc > t01) { st->p01_y = (double)v; got01 = true; }
		if (!got50 && acc > t50) { st->p50_y = (double)v; got50 = true; }
		if (!got99 && acc > t99) { st->p99_y = (double)v; got99 = true; }
	}
}

static inline bool
mac13_frame_is_dead_black(const mac13_frame_stats_t *st)
{
	if (st == NULL) {
		return true;
	}
	return (st->raw_mean_above_black == 0u && st->max_y <= 1u);
}

/* Write binary PPM (P6) strictly and completely. */
static int
mac13_write_ppm(const char *path, const uint8_t *rgb, uint32_t w, uint32_t h, size_t *out_bytes)
{
	if (path == NULL || path[0] == '\0' || rgb == NULL || w == 0u || h == 0u) {
		return -EINVAL;
	}
	FILE *fp = fopen(path, "wb");
	if (fp == NULL) {
		return -errno;
	}
	int hlen = fprintf(fp, "P6\n%u %u\n255\n", w, h);
	if (hlen < 0) {
		int err = errno ? errno : EIO;
		(void)fclose(fp);
		return -err;
	}
	size_t total = (size_t)w * (size_t)h * 3u;
	size_t written = fwrite(rgb, 1u, total, fp);
	if (written != total) {
		int err = errno ? errno : EIO;
		(void)fclose(fp);
		return -err;
	}
	if (fflush(fp) != 0 || fclose(fp) != 0) {
		return -(errno ? errno : EIO);
	}
	if (out_bytes != NULL) {
		*out_bytes = (size_t)hlen + total;
	}
	return 0;
}

/* Atomic file writer for JPEG or PPM (writes temp sibling then renames, never leaves truncated file). */
static int
mac13_write_image_atomic(const char *path, mac13_out_fmt_t fmt, int jpeg_quality,
    const uint8_t *rgb, uint32_t w, uint32_t h, size_t *out_bytes)
{
	if (path == NULL || path[0] == '\0') {
		return -EINVAL;
	}
	bool use_tmp = (strncmp(path, "/dev/", 5) != 0);
	char tmp_path[PATH_MAX];
	const char *target = path;

	if (use_tmp) {
		int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%ld", path, (long)getpid());
		if (n <= 0 || (size_t)n >= sizeof(tmp_path)) {
			use_tmp = false;
		} else {
			target = tmp_path;
		}
	}

	int rc;
	if (fmt == MAC13_FMT_PPM) {
		rc = mac13_write_ppm(target, rgb, w, h, out_bytes);
	} else if (g_f47_exif_enable) { /* F47_08_ATOMIC_WRITE_EXIF */
		char dt_buf[20];
		mac13_f47_format_utc_datetime(dt_buf);
		vayu_f47_exif_info_t ex;
		memset(&ex, 0, sizeof(ex));
		ex.make = g_f47_exif_make;
		ex.model = g_f47_exif_model;
		ex.datetime = dt_buf;
		ex.orientation = VAYU_F47_EXIF_ORIENTATION_NORM;
		ex.flash_fired = g_f47_exif_flash_fired;
		rc = mac13_write_jpeg_exif(target, rgb, w, h, jpeg_quality, &ex, out_bytes);
	} else {
		rc = mac13_write_jpeg(target, rgb, w, h, jpeg_quality, out_bytes);
	}
	if (rc != 0) {
		if (use_tmp) {
			(void)unlink(tmp_path);
		}
		return rc;
	}
	if (use_tmp) {
		if (rename(tmp_path, path) != 0) {
			int err = errno ? errno : EIO;
			(void)unlink(tmp_path);
			return -err;
		}
	}
	return 0;
}

/* ---- /dev/hakios-camera capture driver -------------------------------------------------------- */

static int
mac13_camera_select_sensor(int cam_fd, uint32_t sensor, uint32_t mode)
{
	struct hakios_camera_command cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.command = HAKIOS_CAMERA_SENSOR;
	cmd.bytes = 0u;
	cmd.a = sensor;
	cmd.b = mode;

	ssize_t n;
	do {
		n = write(cam_fd, &cmd, sizeof(cmd));
	} while (n < 0 && errno == EINTR);
	if (n != (ssize_t)sizeof(cmd)) {
		return (n < 0) ? -errno : -EIO;
	}
	return 0;
}

static int
mac13_camera_capture_fd_ex(int fd, uint32_t sensor, uint32_t mode,
    uint32_t warmup_frames, bool full_res, const char *out_path,
    mac13_out_fmt_t fmt, int jpeg_quality, bool allow_black,
    struct hakios_camera_frame *out_hdr, mac13_frame_stats_t *out_stats)
{
	int rc = mac13_camera_select_sensor(fd, sensor, mode);
	if (rc != 0) {
		return rc;
	}

	/* Probe header to learn exact frame dimensions & stride */
	struct hakios_camera_frame probe;
	memset(&probe, 0, sizeof(probe));
	bool got_probe = false;
	for (int attempt = 0; attempt < 30; attempt++) {
		ssize_t n = read(fd, &probe, sizeof(probe));
		if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
			mac13_sleep_ms(50u);
			continue;
		}
		if (n < (ssize_t)sizeof(probe)) {
			return (n < 0) ? -errno : -EIO;
		}
		if (memcmp(probe.magic, HAKIOS_CAMERA_MAGIC, 8) != 0) {
			mac13_sleep_ms(20u);
			continue;
		}
		if (probe.sensor != sensor) {
			/* Wait for kernel session switch to requested sensor */
			mac13_sleep_ms(50u);
			continue;
		}
		got_probe = true;
		break;
	}
	if (!got_probe) {
		return -ETIMEDOUT;
	}

	if (probe.width < 4u || probe.height < 2u ||
	    probe.width > MAC13_MAX_FRAME_DIM || probe.height > MAC13_MAX_FRAME_DIM ||
	    probe.header_bytes < sizeof(probe) ||
	    probe.stride < mac13_raw10_min_stride(probe.width)) {
		return -EBADMSG;
	}
	size_t payload_need = (size_t)probe.stride * (size_t)probe.height;
	size_t buf_sz = (size_t)probe.header_bytes + payload_need;
	uint8_t *buf = (uint8_t *)malloc(buf_sz);
	if (buf == NULL) {
		return -ENOMEM;
	}

	struct hakios_camera_frame last_hdr;
	memset(&last_hdr, 0, sizeof(last_hdr));
	size_t last_payload = 0u;
	uint8_t *rgb = NULL;
	size_t rgb_cap = 0u;
	uint32_t actual_w = 0u, actual_h = 0u;
	mac13_frame_stats_t stats;
	memset(&stats, 0, sizeof(stats));
	bool have_valid = false;

	uint32_t max_reads = warmup_frames + 1u + (allow_black ? 0u : MAC13_BLACK_EXTRA_RETRIES);
	for (uint32_t i = 0u; i < max_reads; i++) {
		ssize_t n = -1;
		for (int retry = 0; retry < 15; retry++) {
			n = read(fd, buf, buf_sz);
			if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
				mac13_sleep_ms(40u);
				continue;
			}
			break;
		}
		if (n < (ssize_t)sizeof(struct hakios_camera_frame)) {
			rc = (n < 0) ? -errno : -EIO;
			free(rgb);
			free(buf);
			return rc;
		}
		memcpy(&last_hdr, buf, sizeof(last_hdr));
		if (memcmp(last_hdr.magic, HAKIOS_CAMERA_MAGIC, 8) != 0 ||
		    last_hdr.header_bytes < sizeof(last_hdr) ||
		    (size_t)n < last_hdr.header_bytes ||
		    last_hdr.sensor != sensor) {
			continue;
		}

		/* Dynamically grow buffer if kernel frame grew between probe and capture */
		if (last_hdr.width <= MAC13_MAX_FRAME_DIM && last_hdr.height <= MAC13_MAX_FRAME_DIM &&
		    last_hdr.stride >= mac13_raw10_min_stride(last_hdr.width)) {
			size_t frame_need = (size_t)last_hdr.header_bytes +
			    (size_t)last_hdr.stride * (size_t)last_hdr.height;
			if (frame_need > buf_sz) {
				uint8_t *nb = (uint8_t *)realloc(buf, frame_need);
				if (nb == NULL) {
					free(rgb);
					free(buf);
					return -ENOMEM;
				}
				buf = nb;
				buf_sz = frame_need;
				continue; /* re-read full frame into enlarged buffer */
			}
		}

		last_payload = (size_t)n - (size_t)last_hdr.header_bytes;
		if (i < warmup_frames) {
			continue; /* drain warmup frames */
		}

		uint32_t ow = full_res ? last_hdr.width : (last_hdr.width / 2u);
		uint32_t oh = full_res ? last_hdr.height : (last_hdr.height / 2u);
		size_t rgb_sz = (size_t)ow * (size_t)oh * 3u;
		if (rgb_sz > rgb_cap) {
			uint8_t *nrgb = (uint8_t *)realloc(rgb, rgb_sz);
			if (nrgb == NULL) {
				free(rgb);
				free(buf);
				return -ENOMEM;
			}
			rgb = nrgb;
			rgb_cap = rgb_sz;
		}

		uint32_t raw_mean = 0u;
		rc = mac13_raw10_demosaic_rgb(&last_hdr, buf + last_hdr.header_bytes, last_payload,
		    full_res, rgb, rgb_sz, &actual_w, &actual_h, &raw_mean);
		if (rc != 0) {
			continue;
		}
		mac13_compute_rgb_stats(rgb, actual_w, actual_h, raw_mean, &stats);
		have_valid = true;

		if (allow_black || !mac13_frame_is_dead_black(&stats)) {
			break; /* got a genuine non-black frame */
		}
	}

	free(buf);
	if (!have_valid) {
		free(rgb);
		return -ETIMEDOUT;
	}
	if (!allow_black && mac13_frame_is_dead_black(&stats)) {
		free(rgb);
		if (out_hdr != NULL) {
			*out_hdr = last_hdr;
		}
		if (out_stats != NULL) {
			*out_stats = stats;
		}
		return -ENODATA;
	}

	mac13_out_fmt_t resolved_fmt = mac13_detect_out_format(out_path, fmt);
	stats.out_fmt = resolved_fmt;
	rc = 0;
	if (out_path != NULL && out_path[0] != '\0') {
		rc = mac13_write_image_atomic(out_path, resolved_fmt, jpeg_quality,
		    rgb, actual_w, actual_h, &stats.out_bytes);
	}
	free(rgb);
	if (rc != 0) {
		return rc;
	}
	if (out_hdr != NULL) {
		*out_hdr = last_hdr;
	}
	if (out_stats != NULL) {
		*out_stats = stats;
	}
	return 0;
}

static int
mac13_camera_capture_one_ex(const char *cam_dev_path, uint32_t sensor, uint32_t mode,
    uint32_t warmup_frames, bool full_res, const char *out_path,
    mac13_out_fmt_t fmt, int jpeg_quality, bool allow_black,
    struct hakios_camera_frame *out_hdr, mac13_frame_stats_t *out_stats)
{
	const char *path = (cam_dev_path != NULL && cam_dev_path[0] != '\0')
	    ? cam_dev_path : HAKIOS_CAMERA_DEVICE;
	int fd = open(path, O_RDWR);
	if (fd < 0) {
		return -errno;
	}
	int rc = mac13_camera_capture_fd_ex(fd, sensor, mode, warmup_frames, full_res,
	    out_path, fmt, jpeg_quality, allow_black, out_hdr, out_stats);
	(void)close(fd);
	return rc;
}

#ifndef MAC13_CAM_PHOTO_LIB

static bool
match_opt_val(int argc, char **argv, int *idx, const char *opt, const char **val_out)
{
	size_t olen = strlen(opt);
	const char *arg = argv[*idx];
	if (strcmp(arg, opt) == 0) {
		if (*idx + 1 < argc) {
			*val_out = argv[++(*idx)];
			return true;
		}
		*val_out = NULL;
		return true;
	}
	if (strncmp(arg, opt, olen) == 0 && arg[olen] == '=') {
		*val_out = arg + olen + 1;
		return true;
	}
	return false;
}

static void
usage(const char *prog)
{
	fprintf(stderr,
	    "Usage: %s [options]\n"
	    "  --sensor <S>          Sensor (1|rear|wide|imx582|0, 2|front|s5k3t2, 3|uw|ultrawide|0.5x|ov8856;\n"
	    "                        default: 1; note: 0 is aliased to rear IMX582 ABI sensor 1)\n"
	    "  --mode <0|1>          Sensor mode (0=usual preview/video, 1=full stills; default: 0)\n"
	    "  --flash <0|1|on|off|N> Flash/torch sync via /dev/hakios-torch (1/on=1000, 2..1000=permille)\n"
	    "  --torch <0..1000>     Explicit PM8150L torch level (auto-OFF on exit/signal)\n"
	    "  --torch-off           Unconditionally turn /dev/hakios-torch OFF and exit\n"
	    "  --torch-status        Print current /dev/hakios-torch level and exit\n"
	    "  --allow-front-torch   Allow non-zero flash/torch even with front sensor\n"
	    "  --allow-black         Allow writing an all-black frame (default: fail rc=3)\n"
	    "  --warmup <N>          Warmup frames before capture (default: 4, max: 30)\n"
	    "  --max-torch-sec <S>   Hard SIGALRM leash while torch is ON (default: 8, max: 15)\n"
	    "  --full-res            Emit full WxH image instead of 2x2 cell W/2 x H/2\n"
	    "  --out <PATH>          Output photo path (.jpg/.jpeg -> real JFIF JPEG, .ppm -> PPM P6)\n"
	    "  --format <jpg|ppm>    Force output format (default: auto from --out extension)\n"
	    "  --quality <1..100>    JPEG quality (default: %d)\n"
	    "  --cam-dev <PATH>      Camera device path (default: /dev/hakios-camera)\n"
	    "  --torch-dev <PATH>    Torch device path (default: /dev/hakios-torch)\n"
	    "  --json                Print JSON summary line to stdout\n",
	    prog, MAC13_DEFAULT_JPEG_QUALITY);
}

int
main(int argc, char **argv)
{
	uint32_t sensor = VAYU_SENSOR_REAR;
	uint32_t mode = 0u;
	uint32_t torch_level = 0u;
	uint32_t warmup = 4u;
	uint32_t max_torch_sec = 8u;
	int jpeg_quality = MAC13_DEFAULT_JPEG_QUALITY;
	mac13_out_fmt_t out_fmt = MAC13_FMT_AUTO;
	bool torch_off_only = false;
	bool torch_status_only = false;
	bool allow_front_torch = false;
	bool allow_black = false;
	bool full_res = false;
	bool json_out = false;
	const char *out_path = NULL;
	const char *cam_dev = HAKIOS_CAMERA_DEVICE;
	const char *torch_dev = HAKIOS_TORCH_DEVICE;
	bool f47_def = mac13_f47_bootarg_polish_enabled(); /* F47_08_CLI_EXIF_AWB_OPTS */
	g_f47_wide_awb = f47_def;
	g_f47_exif_enable = f47_def;
	g_f47_exif_make = "POCO";
	g_f47_exif_model = "vayu HakiOS";
	g_f47_exif_flash_fired = false;

	for (int i = 1; i < argc; i++) {
		const char *val = NULL;
		if (match_opt_val(argc, argv, &i, "--sensor", &val)) {
			bool zero_alias = false;
			if (val == NULL || mac13_parse_sensor_arg(val, &sensor, &zero_alias) != 0) {
				fprintf(stderr, "mac13_cam_photo: invalid --sensor '%s' "
				    "(valid: 1|rear|wide|imx582|0, 2|front|s5k3t2, 3|uw|ultrawide|0.5x|ov8856)\n",
				    val ? val : "");
				return 2;
			}
			if (zero_alias) {
				fprintf(stderr, "mac13_cam_photo: note: --sensor 0 aliased to rear IMX582 (kernel ABI sensor 1)\n");
			}
		} else if (match_opt_val(argc, argv, &i, "--mode", &val)) {
			if (val == NULL || !mac13_parse_u32_strict(val, &mode) || mode > 1u) {
				fprintf(stderr, "mac13_cam_photo: --mode must be 0 or 1\n");
				return 2;
			}
		} else if (strcmp(argv[i], "--flash") == 0) {
			if (i + 1 < argc && argv[i + 1][0] != '-') {
				val = argv[++i];
				if (mac13_parse_flash_arg(val, &torch_level) != 0) {
					fprintf(stderr, "mac13_cam_photo: invalid --flash '%s'\n", val);
					return 2;
				}
			} else {
				torch_level = HAKIOS_TORCH_MAX_LEVEL;
			}
		} else if (strncmp(argv[i], "--flash=", 8) == 0) {
			if (mac13_parse_flash_arg(argv[i] + 8, &torch_level) != 0) {
				fprintf(stderr, "mac13_cam_photo: invalid --flash '%s'\n", argv[i] + 8);
				return 2;
			}
		} else if (match_opt_val(argc, argv, &i, "--torch", &val)) {
			if (val == NULL || !mac13_parse_u32_strict(val, &torch_level)) {
				fprintf(stderr, "mac13_cam_photo: invalid --torch '%s'\n", val ? val : "");
				return 2;
			}
			if (torch_level > HAKIOS_TORCH_MAX_LEVEL) {
				torch_level = HAKIOS_TORCH_MAX_LEVEL;
			}
		} else if (strcmp(argv[i], "--torch-off") == 0) {
			torch_off_only = true;
		} else if (strcmp(argv[i], "--torch-status") == 0) {
			torch_status_only = true;
		} else if (strcmp(argv[i], "--allow-front-torch") == 0) {
			allow_front_torch = true;
		} else if (strcmp(argv[i], "--allow-black") == 0) {
			allow_black = true;
		} else if (match_opt_val(argc, argv, &i, "--warmup", &val)) {
			if (val == NULL || !mac13_parse_u32_strict(val, &warmup)) {
				fprintf(stderr, "mac13_cam_photo: invalid --warmup '%s'\n", val ? val : "");
				return 2;
			}
			if (warmup > MAC13_MAX_WARMUP_FRAMES) {
				warmup = MAC13_MAX_WARMUP_FRAMES;
			}
		} else if (match_opt_val(argc, argv, &i, "--max-torch-sec", &val)) {
			if (val == NULL || !mac13_parse_u32_strict(val, &max_torch_sec)) {
				fprintf(stderr, "mac13_cam_photo: invalid --max-torch-sec '%s'\n", val ? val : "");
				return 2;
			}
			if (max_torch_sec == 0u || max_torch_sec > MAC13_MAX_TORCH_SEC_LIMIT) {
				max_torch_sec = MAC13_MAX_TORCH_SEC_LIMIT;
			}
		} else if (strcmp(argv[i], "--full-res") == 0) {
			full_res = true;
		} else if (match_opt_val(argc, argv, &i, "--out", &val)) {
			if (val == NULL || val[0] == '\0') {
				fprintf(stderr, "mac13_cam_photo: --out requires a path\n");
				return 2;
			}
			out_path = val;
		} else if (match_opt_val(argc, argv, &i, "--format", &val)) {
			if (val == NULL) {
				fprintf(stderr, "mac13_cam_photo: --format requires jpg or ppm\n");
				return 2;
			}
			if (mac13_strieq(val, "jpg") || mac13_strieq(val, "jpeg")) {
				out_fmt = MAC13_FMT_JPEG;
			} else if (mac13_strieq(val, "ppm")) {
				out_fmt = MAC13_FMT_PPM;
			} else {
				fprintf(stderr, "mac13_cam_photo: invalid --format '%s' (use jpg or ppm)\n", val);
				return 2;
			}
		} else if (match_opt_val(argc, argv, &i, "--quality", &val)) {
			uint32_t q = 0u;
			if (val == NULL || !mac13_parse_u32_strict(val, &q) || q < 1u || q > 100u) {
				fprintf(stderr, "mac13_cam_photo: --quality must be 1..100\n");
				return 2;
			}
			jpeg_quality = (int)q;
		} else if (match_opt_val(argc, argv, &i, "--cam-dev", &val)) {
			if (val == NULL || val[0] == '\0') {
				fprintf(stderr, "mac13_cam_photo: --cam-dev requires a path\n");
				return 2;
			}
			cam_dev = val;
		} else if (match_opt_val(argc, argv, &i, "--torch-dev", &val)) {
			if (val == NULL || val[0] == '\0') {
				fprintf(stderr, "mac13_cam_photo: --torch-dev requires a path\n");
				return 2;
			}
			torch_dev = val;
		} else if (strcmp(argv[i], "--exif") == 0) { /* F47_08_CLI_PARSE_EXIF */
			g_f47_exif_enable = true;
		} else if (strcmp(argv[i], "--no-exif") == 0) {
			g_f47_exif_enable = false;
		} else if (match_opt_val(argc, argv, &i, "--exif-make", &val)) {
			if (val == NULL || val[0] == '\0') {
				fprintf(stderr, "mac13_cam_photo: --exif-make requires a value\n");
				return 2;
			}
			g_f47_exif_make = val;
			g_f47_exif_enable = true;
		} else if (strcmp(argv[i], "--awb-wide") == 0) {
			g_f47_wide_awb = true;
		} else if (strcmp(argv[i], "--awb-legacy") == 0) {
			g_f47_wide_awb = false;
		} else if (strcmp(argv[i], "--json") == 0) {
			json_out = true;
		} else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
			usage(argv[0]);
			return 0;
		} else {
			fprintf(stderr, "mac13_cam_photo: unknown option '%s'\n", argv[i]);
			usage(argv[0]);
			return 2;
		}
	}

	if (torch_status_only) {
		uint32_t cur = 0u;
		int rc = mac13_torch_read_level(torch_dev, &cur);
		if (rc != 0) {
			fprintf(stderr, "mac13_cam_photo: read %s failed: %s\n", torch_dev, strerror(-rc));
			return 1;
		}
		if (json_out) {
			printf("{\"torch_dev\":\"%s\",\"level\":%u}\n", torch_dev, cur);
		} else {
			printf("torch_level=%u\n", cur);
		}
		return 0;
	}

	if (torch_off_only) {
		int rc = mac13_torch_set(torch_dev, 0u, 0u);
		mac13_torch_close_safely();
		if (rc != 0) {
			fprintf(stderr, "mac13_cam_photo: torch OFF %s failed: %s\n", torch_dev, strerror(-rc));
			return 1;
		}
		if (json_out) {
			printf("{\"torch_dev\":\"%s\",\"level\":0,\"status\":\"off\"}\n", torch_dev);
		} else {
			printf("torch_off=ok\n");
		}
		return 0;
	}

	if (sensor == VAYU_SENSOR_FRONT && torch_level > 0u && !allow_front_torch) {
		fprintf(stderr, "mac13_cam_photo: clamping flash/torch=0 for front sensor "
		    "(pass --allow-front-torch to override)\n");
		torch_level = 0u;
	}

	bool torch_was_set = false;
	bool flash_verified = false;
	if (torch_level > 0u) {
		int trc = mac13_torch_set(torch_dev, torch_level, max_torch_sec);
		if (trc != 0) {
			fprintf(stderr, "mac13_cam_photo: failed to set torch=%u on %s: %s\n",
			    torch_level, torch_dev, strerror(-trc));
			mac13_torch_close_safely();
			return 1;
		}
		torch_was_set = true;
		/* Give PM8150L flash driver 150 ms to ramp LED current before first frame */
		mac13_sleep_ms(150u);
		uint32_t rb = 0u;
		if (mac13_torch_read_level(torch_dev, &rb) == 0 && rb > 0u) {
			flash_verified = true;
		} else {
			fprintf(stderr, "mac13_cam_photo: warning: %s readback reports level=%u after requesting %u\n",
			    torch_dev, rb, torch_level);
		}
	}

	struct hakios_camera_frame hdr;
	mac13_frame_stats_t st;
	memset(&hdr, 0, sizeof(hdr));
	memset(&st, 0, sizeof(st));
	g_f47_exif_flash_fired = (torch_was_set && torch_level > 0u); /* F47_08_EXIF_FLASH_STATE */
	int rc = mac13_camera_capture_one_ex(cam_dev, sensor, mode, warmup, full_res,
	    out_path, out_fmt, jpeg_quality, allow_black, &hdr, &st);

	/* Unconditional torch OFF immediately after capture regardless of capture result */
	if (torch_was_set) {
		(void)mac13_torch_set(torch_dev, 0u, 0u);
		mac13_torch_close_safely();
	}

	if (rc == -ENODATA) {
		fprintf(stderr, "mac13_cam_photo: refused dead/black frame on sensor=%u (%s) "
		    "(raw_mean=%u max_y=%u; pass --allow-black to override)\n",
		    sensor, mac13_sensor_name(sensor), st.raw_mean_above_black, (unsigned)st.max_y);
		return 3;
	}
	if (rc != 0) {
		fprintf(stderr, "mac13_cam_photo: capture sensor=%u (%s) mode=%u failed: %s\n",
		    sensor, mac13_sensor_name(sensor), mode, strerror(-rc));
		return 1;
	}

	const char *fmt_str = (st.out_fmt == MAC13_FMT_PPM) ? "ppm" : "jpeg";
	if (json_out) {
		printf("{\"sensor\":%u,\"sensor_name\":\"%s\",\"mode\":%u,\"raw_w\":%u,\"raw_h\":%u,"
		       "\"out_w\":%u,\"out_h\":%u,\"seq\":%llu,\"bayer\":%u,\"black\":%u,"
		       "\"torch\":%u,\"flash_verified\":%s,\"format\":\"%s\",\"bytes\":%zu,"
		       "\"mean_y\":%.2f,\"p01_y\":%.1f,\"p50_y\":%.1f,\"p99_y\":%.1f,"
		       "\"mean_r\":%.2f,\"mean_g\":%.2f,\"mean_b\":%.2f,"
		       "\"nonzero_pct\":%.2f,\"raw_mean\":%u,\"out\":\"%s\"}\n",
		    hdr.sensor, mac13_sensor_name(hdr.sensor), hdr.mode, hdr.width, hdr.height,
		    st.width, st.height, (unsigned long long)hdr.sequence, hdr.bayer, hdr.black,
		    torch_level, flash_verified ? "true" : "false", fmt_str, st.out_bytes,
		    st.mean_y, st.p01_y, st.p50_y, st.p99_y,
		    st.mean_r, st.mean_g, st.mean_b,
		    st.nonzero_pct, st.raw_mean_above_black,
		    out_path != NULL ? out_path : "");
	} else {
		printf("sensor=%u(%s) mode=%u raw=%ux%u out=%ux%u seq=%llu bayer=%u black=%u "
		       "torch=%u(verified=%d) fmt=%s bytes=%zu mean_y=%.2f p99=%.1f "
		       "rgb=(%.1f,%.1f,%.1f) nonzero=%.1f%% out=%s\n",
		    hdr.sensor, mac13_sensor_name(hdr.sensor), hdr.mode, hdr.width, hdr.height,
		    st.width, st.height, (unsigned long long)hdr.sequence, hdr.bayer, hdr.black,
		    torch_level, flash_verified ? 1 : 0, fmt_str, st.out_bytes,
		    st.mean_y, st.p99_y, st.mean_r, st.mean_g, st.mean_b, st.nonzero_pct,
		    out_path != NULL ? out_path : "(none)");
	}
	return 0;
}

#endif /* !MAC13_CAM_PHOTO_LIB */
