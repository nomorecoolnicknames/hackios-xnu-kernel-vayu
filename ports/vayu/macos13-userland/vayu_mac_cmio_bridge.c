/*
 * vayu_mac_cmio_bridge.c -- Native macOS 13.4 CoreMediaIO DAL Plugin (`HakiosCamera.plugin`)
 * for HakiOS on POCO X3 Pro (vayu, SM8150) -- Round F45 (F45-04).
 *
 * F45-04 Audit Fixes over F43-10:
 *   1. CRITICAL: Fixed bogus `kCMIOHardwarePlugInInterfaceID` UUID in fallback stub
 *      (`454E8F9C-...` -> exact Apple macOS 13.4 SDK `B89DFABA-93BF-11D8-8EA6-000A95AF9C6A`)
 *      and build directly against real `MacOSX13.3.sdk` `<CoreMediaIO/CMIOHardwarePlugIn.h>`
 *      linked with `-framework CoreMediaIO` (eliminating broken iOS SDK dylib paths!).
 *   2. CRITICAL: Added ALL mandatory macOS 13.4 CoreMediaIO / AVFoundation / Photo Booth /
 *      FaceTime properties:
 *        - PlugIn: Class, OwnedObjects, BundleID, IsExtension
 *        - Device: Class, Owner, Name, Manufacturer, DeviceUID, ModelUID, OwnedObjects,
 *          Streams (scope-aware), TransportType ('bltn'), DeviceIsAlive, DeviceIsRunning,
 *          DeviceIsRunningSomewhere, DeviceCanBeDefaultDevice, HogMode (-1), SuspendedByUser,
 *          Location (BuiltInDisplay), ExcludeNonDALAccess, DeviceMaster (settable)
 *        - Stream: Class, Owner, Name, Direction (1=input), TerminalType (0x0201),
 *          StartingChannel, Latency, FormatDescription (retained, settable),
 *          FormatDescriptions (retained CFArrayRef of 420v NV12 + 32BGRA!),
 *          FrameRate (settable), MinimumFrameRate, FrameRates, FrameRateRanges,
 *          Clock (CMIOStreamClockCreate + CMIOStreamClockPostTimingEvent), CanProcessDeckCommand
 *   3. CRITICAL: Added primary `kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange` ('420v' / NV12)
 *      alongside `kCVPixelFormatType_32BGRA` ('BGRA'), with sRGB gamma + bounded gray-world AWB
 *      and fixed MIPI RAW10 stride formula `(((w + 3) / 4) * 5)`.
 *   4. CRITICAL: Publishes BOTH devices AND streams via `CMIOObjectsPublishedAndDied()`, and
 *      cleanly unpublishes (marks dead) both on `Teardown()`.
 *   5. CRITICAL: Uses `CMIOSampleBufferCreateForImageBuffer()` with host-time PTS + monotonic
 *      sequence numbers, probes `/dev/hakios-camera` header to handle 16B-aligned kernel strides
 *      dynamically, serializes single-active-sensor access (closing `/dev/hakios-camera` when
 *      idle), evicts oldest frame on full queue (no deadlock/leak), drains queues on stop, and
 *      uses atomic COM refcounting.
 *   6. Conflict-free gating: strictly opt-in behind `vayu_mac_cmio=1` (or `vayu_mac_f38=1`
 *      without `vayu_mac_cmio=0`), and cleanly yields (0 devices) if `macos_cam_enable=1`
 *      (`vayucamd` + `VayuCamDAL.plugin`) is active unless `vayu_mac_cmio=2`.
 *
 * Install path on macOS 13.4:
 *   /Library/CoreMediaIO/Plug-Ins/DAL/HakiosCamera.plugin
 *   (exposed via `bindfs` `MNT_RDONLY | MNT_UNION` in `macos_root.h` when `vayu_mac_cmio=1`)
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifdef __APPLE__
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#endif

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "vayu_mac13_cmio_init_f45_logic.h"
#include "vayu_mac13_f47_polish_logic.h" /* F47_08_CMIO_BRIDGE_INC */
#include "vayu_mac13_polish_f46_logic.h" /* F46_11_CMIO_LOGIC_INC */

/* ---- Exact kernel ABI from bsd/sys/hakios.camera.h -------------------------------------------- */

#define VAYU_CAM_DEV_PATH        "/dev/hakios-camera"
#define VAYU_CAM_MAGIC           "RWFRAME1"
#define VAYU_CAM_CMD_EXPOSURE    1u
#define VAYU_CAM_CMD_KEEP        2u
#define VAYU_CAM_CMD_SENSOR      3u
#define VAYU_CAM_CMD_FOCUS       4u
#define VAYU_CAM_MAX_DIM         8192u

/* Exact Apple macOS 13.4 CoreMediaIO DAL UUIDs (verified from MacOSX13.3.sdk CMIOHardwarePlugIn.h) */
#define VAYU_CMIO_TYPE_UUID_STR      "30010C1C-93BF-11D8-8B5B-000A95AF9C6A"
#define VAYU_CMIO_INTERFACE_UUID_STR "B89DFABA-93BF-11D8-8EA6-000A95AF9C6A"
#define VAYU_CMIO_FACTORY_UUID_STR   "7E8B4310-5641-5955-434D-494F48414B49"
#define VAYU_CMIO_BUNDLE_ID_STR      "com.hakios.vayu.HakiosCamera"

struct vayu_cam_cmd {
	uint32_t command;
	uint32_t bytes;
	uint32_t a;
	uint32_t b;
	uint32_t c;
	uint32_t d;
};

struct vayu_cam_frame_hdr {
	char     magic[8];
	uint32_t header_bytes;
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	uint32_t format;
	uint32_t bayer;
	uint32_t black;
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

_Static_assert(sizeof(struct vayu_cam_cmd) == 24,
    "vayu_cam_cmd must match 24-byte hakios_camera_command");
_Static_assert(sizeof(struct vayu_cam_frame_hdr) == 120,
    "vayu_cam_frame_hdr must match 120-byte hakios_camera_frame");

typedef struct {
	uint32_t    sensor_id;
	const char *name;
	const char *uid;
	const char *model_uid;
	uint32_t    width;
	uint32_t    height;
	uint32_t    fps;
	bool        requires_uw_arg;
} vayu_cmio_sensor_desc_t;

static const vayu_cmio_sensor_desc_t kVayuSensors[] = {
	{ 1u, "vayu Rear Wide (IMX582)",  "com.hakios.vayu.cam.rear.imx582",
	  "com.hakios.vayu.model.imx582", 1920u, 1080u, 30u, false },
	{ 2u, "vayu Front (S5K3T2)",      "com.hakios.vayu.cam.front.s5k3t2",
	  "com.hakios.vayu.model.s5k3t2", 1280u,  720u, 30u, false },
	{ 3u, "vayu Ultrawide (OV8856)",  "com.hakios.vayu.cam.uw.ov8856",
	  "com.hakios.vayu.model.ov8856", 1632u, 1224u, 30u, true  },
};

/* ---- Pure-C unit-testable helpers (boot-arg gating, RAW10->NV12 & RAW10->BGRA) ---------------- */

static inline bool
vayu_cmio_is_enabled(const char *bootargs)
{
	return vayu_f45_cmio_plugin_should_publish(bootargs);
}

static inline uint32_t
vayu_cmio_enumerate_sensors(const char *bootargs, uint32_t out_ids[3])
{
	uint32_t uw = 0u, n = 0u;

	if (!vayu_cmio_is_enabled(bootargs)) {
		return 0u;
	}
	(void)vayu_f45_bootarg_u32(bootargs, "vayu_cam_uw", &uw);
	for (uint32_t i = 0u; i < (uint32_t)(sizeof(kVayuSensors) / sizeof(kVayuSensors[0])); i++) {
		if (kVayuSensors[i].requires_uw_arg && uw == 0u) {
			continue;
		}
		if (out_ids != NULL) {
			out_ids[n] = kVayuSensors[i].sensor_id;
		}
		n++;
	}
	return n;
}

static inline size_t
vayu_cmio_raw10_min_stride(uint32_t width)
{
	return (((size_t)width + 3u) / 4u) * 5u;
}

static uint8_t g_cmio_srgb_lut[1024];
static bool g_cmio_srgb_ready = false;
static bool g_cmio_f47_polish = false; /* F47_08_CMIO_GLOBAL_FLAG: macos_f47_polish=1 */

static inline uint32_t
vayu_cmio_isqrt32(uint32_t v)
{
	uint32_t res = 0u;
	uint32_t bit = 1u << 30;
	while (bit > v) bit >>= 2;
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

static inline void
vayu_cmio_init_srgb_lut(void)
{
	if (g_cmio_srgb_ready) {
		return;
	}
	for (uint32_t i = 0u; i < 1024u; i++) {
		if (i == 0u) {
			g_cmio_srgb_lut[i] = 0u;
		} else if (i <= 8u) {
			uint32_t v = (i * 12u + 4u) / 8u;
			g_cmio_srgb_lut[i] = (uint8_t)(v > 255u ? 255u : v);
		} else {
			uint32_t sq = vayu_cmio_isqrt32(i * 65535u / 1023u);
			uint32_t lin = (i * 255u + 511u) / 1023u;
			uint32_t y = (sq * 4u + lin) / 5u;
			g_cmio_srgb_lut[i] = (uint8_t)(y > 255u ? 255u : y);
		}
	}
	g_cmio_srgb_ready = true;
}

static inline uint8_t
vayu_cmio_lin10_to_srgb8(uint32_t v10)
{
	if (v10 > 1023u) v10 = 1023u;
	return g_cmio_srgb_lut[v10];
}

static inline void
vayu_cmio_measure_awb(const uint8_t *raw, uint32_t stride, uint32_t w, uint32_t h,
    uint32_t bayer, uint32_t black, uint32_t *out_rgain, uint32_t *out_bgain)
{
	static const int kR[4]  = { 0, 1, 2, 3 };
	static const int kB[4]  = { 3, 2, 1, 0 };
	static const int kG0[4] = { 1, 0, 0, 1 };
	static const int kG1[4] = { 2, 3, 3, 2 };
	int ri = kR[bayer & 3u], bi = kB[bayer & 3u];
	int g0i = kG0[bayer & 3u], g1i = kG1[bayer & 3u];

	uint64_t sr = 0, sg = 0, sb = 0, samples = 0;
	uint32_t step_y = (h >= 256u) ? 8u : 2u;
	uint32_t step_x = (w >= 256u) ? 8u : 2u;
	for (uint32_t y = 0u; y < h; y += step_y) {
		const uint8_t *sr0 = raw + (size_t)y * stride;
		const uint8_t *sr1 = raw + (size_t)(y + 1u) * stride;
		for (uint32_t x = 0u; x < w; x += step_x) {
			size_t grp = (size_t)(x >> 2) * 5u;
			unsigned o = (x & 2u);
			uint32_t p[4];
			p[0] = ((uint32_t)sr0[grp + o]      << 2) | ((sr0[grp + 4u] >> (o * 2u))      & 3u);
			p[1] = ((uint32_t)sr0[grp + o + 1u] << 2) | ((sr0[grp + 4u] >> (o * 2u + 2u)) & 3u);
			p[2] = ((uint32_t)sr1[grp + o]      << 2) | ((sr1[grp + 4u] >> (o * 2u))      & 3u);
			p[3] = ((uint32_t)sr1[grp + o + 1u] << 2) | ((sr1[grp + 4u] >> (o * 2u + 2u)) & 3u);
			for (int k = 0; k < 4; k++) {
				p[k] = (p[k] > black) ? (p[k] - black) : 0u;
			}
			sr += p[ri];
			sg += (p[g0i] + p[g1i]) / 2u;
			sb += p[bi];
			samples++;
		}
	}

	/* F47_08_CMIO_AWB_WIDE: delegate AWB clamp to shared F47 logic */
	*out_rgain = vayu_f47_awb_compute_gain_q8(sg, sr, samples, g_cmio_f47_polish);
	*out_bgain = vayu_f47_awb_compute_gain_q8(sg, sb, samples, g_cmio_f47_polish);
}

/* Pure-C bounds-checked 2x2 Bayer MIPI RAW10 -> 32BGRA color demosaic (with AWB + sRGB LUT). */
static inline int
vayu_cmio_raw10_to_bgra(const uint8_t *raw, size_t raw_bytes, uint32_t stride,
    uint32_t w, uint32_t h, uint32_t bayer, uint32_t black,
    uint8_t *bgra, uint32_t bgra_stride)
{
	if (raw == NULL || bgra == NULL) {
		return -EINVAL;
	}
	if (w < 4u || h < 2u || (w & 1u) != 0u || (h & 1u) != 0u ||
	    w > VAYU_CAM_MAX_DIM || h > VAYU_CAM_MAX_DIM) {
		return -EINVAL;
	}
	if (bayer > 3u || black >= 1023u) {
		return -EINVAL;
	}
	size_t min_stride = vayu_cmio_raw10_min_stride(w);
	if (stride < min_stride || raw_bytes / stride < h) {
		return -ENOBUFS;
	}
	if (bgra_stride < w * 4u) {
		return -ENOBUFS;
	}

	vayu_cmio_init_srgb_lut();
	uint32_t r_gain = 256u, b_gain = 256u;
	vayu_cmio_measure_awb(raw, stride, w, h, bayer, black, &r_gain, &b_gain);

	static const int kR[4]  = { 0, 1, 2, 3 };
	static const int kB[4]  = { 3, 2, 1, 0 };
	static const int kG0[4] = { 1, 0, 0, 1 };
	static const int kG1[4] = { 2, 3, 3, 2 };
	int ri = kR[bayer & 3u], bi = kB[bayer & 3u];
	int g0i = kG0[bayer & 3u], g1i = kG1[bayer & 3u];
	uint32_t range = 1023u - black;

	for (uint32_t y = 0u; y < h; y += 2u) {
		const uint8_t *sr0 = raw + (size_t)y * stride;
		const uint8_t *sr1 = raw + (size_t)(y + 1u) * stride;
		uint8_t *dr0 = bgra + (size_t)y * bgra_stride;
		uint8_t *dr1 = bgra + (size_t)(y + 1u) * bgra_stride;

		for (uint32_t x = 0u; x < w; x += 2u) {
			size_t grp = (size_t)(x >> 2) * 5u;
			unsigned o = (x & 2u);
			uint32_t p[4];

			p[0] = ((uint32_t)sr0[grp + o]      << 2) | ((sr0[grp + 4u] >> (o * 2u))      & 3u);
			p[1] = ((uint32_t)sr0[grp + o + 1u] << 2) | ((sr0[grp + 4u] >> (o * 2u + 2u)) & 3u);
			p[2] = ((uint32_t)sr1[grp + o]      << 2) | ((sr1[grp + 4u] >> (o * 2u))      & 3u);
			p[3] = ((uint32_t)sr1[grp + o + 1u] << 2) | ((sr1[grp + 4u] >> (o * 2u + 2u)) & 3u);

			for (int k = 0; k < 4; k++) {
				p[k] = (p[k] > black) ? (p[k] - black) : 0u;
			}

			uint32_t r10 = ((p[ri] * 1023u) / range * r_gain) >> 8;
			uint32_t g10 = (((p[g0i] + p[g1i]) / 2u) * 1023u) / range;
			uint32_t b10 = ((p[bi] * 1023u) / range * b_gain) >> 8;

			uint8_t r8 = vayu_cmio_lin10_to_srgb8(r10);
			uint8_t g8 = vayu_cmio_lin10_to_srgb8(g10);
			uint8_t b8 = vayu_cmio_lin10_to_srgb8(b10);

			uint8_t *q00 = dr0 + (size_t)x * 4u;
			uint8_t *q01 = q00 + 4u;
			uint8_t *q10 = dr1 + (size_t)x * 4u;
			uint8_t *q11 = q10 + 4u;

			q00[0] = b8; q00[1] = g8; q00[2] = r8; q00[3] = 0xffu;
			q01[0] = b8; q01[1] = g8; q01[2] = r8; q01[3] = 0xffu;
			q10[0] = b8; q10[1] = g8; q10[2] = r8; q10[3] = 0xffu;
			q11[0] = b8; q11[1] = g8; q11[2] = r8; q11[3] = 0xffu;
		}
	}
	return 0;
}

/*
 * Pure-C bounds-checked 2x2 Bayer MIPI RAW10 -> 420v (NV12 bi-planar video-range YCbCr).
 * Video-range BT.601: Y in [16..235], Cb/Cr interleaved in [16..240].
 * Ideal native format for macOS 13.4 Photo Booth, FaceTime, QuickTime & VideoToolbox!
 */
static inline int
vayu_cmio_raw10_to_nv12(const uint8_t *raw, size_t raw_bytes, uint32_t stride,
    uint32_t w, uint32_t h, uint32_t bayer, uint32_t black,
    uint8_t *y_plane, uint32_t y_stride, uint8_t *uv_plane, uint32_t uv_stride)
{
	if (raw == NULL || y_plane == NULL || uv_plane == NULL) {
		return -EINVAL;
	}
	if (w < 4u || h < 2u || (w & 1u) != 0u || (h & 1u) != 0u ||
	    w > VAYU_CAM_MAX_DIM || h > VAYU_CAM_MAX_DIM) {
		return -EINVAL;
	}
	if (bayer > 3u || black >= 1023u) {
		return -EINVAL;
	}
	size_t min_stride = vayu_cmio_raw10_min_stride(w);
	if (stride < min_stride || raw_bytes / stride < h) {
		return -ENOBUFS;
	}
	if (y_stride < w || uv_stride < w) {
		return -ENOBUFS;
	}

	vayu_cmio_init_srgb_lut();
	uint32_t r_gain = 256u, b_gain = 256u;
	vayu_cmio_measure_awb(raw, stride, w, h, bayer, black, &r_gain, &b_gain);

	static const int kR[4]  = { 0, 1, 2, 3 };
	static const int kB[4]  = { 3, 2, 1, 0 };
	static const int kG0[4] = { 1, 0, 0, 1 };
	static const int kG1[4] = { 2, 3, 3, 2 };
	int ri = kR[bayer & 3u], bi = kB[bayer & 3u];
	int g0i = kG0[bayer & 3u], g1i = kG1[bayer & 3u];
	uint32_t range = 1023u - black;

	for (uint32_t y = 0u; y < h; y += 2u) {
		const uint8_t *sr0 = raw + (size_t)y * stride;
		const uint8_t *sr1 = raw + (size_t)(y + 1u) * stride;
		uint8_t *dy0 = y_plane + (size_t)y * y_stride;
		uint8_t *dy1 = y_plane + (size_t)(y + 1u) * y_stride;
		uint8_t *duv = uv_plane + (size_t)(y >> 1) * uv_stride;

		for (uint32_t x = 0u; x < w; x += 2u) {
			size_t grp = (size_t)(x >> 2) * 5u;
			unsigned o = (x & 2u);
			uint32_t p[4];

			p[0] = ((uint32_t)sr0[grp + o]      << 2) | ((sr0[grp + 4u] >> (o * 2u))      & 3u);
			p[1] = ((uint32_t)sr0[grp + o + 1u] << 2) | ((sr0[grp + 4u] >> (o * 2u + 2u)) & 3u);
			p[2] = ((uint32_t)sr1[grp + o]      << 2) | ((sr1[grp + 4u] >> (o * 2u))      & 3u);
			p[3] = ((uint32_t)sr1[grp + o + 1u] << 2) | ((sr1[grp + 4u] >> (o * 2u + 2u)) & 3u);

			for (int k = 0; k < 4; k++) {
				p[k] = (p[k] > black) ? (p[k] - black) : 0u;
			}

			uint32_t r10 = ((p[ri] * 1023u) / range * r_gain) >> 8;
			uint32_t g10 = (((p[g0i] + p[g1i]) / 2u) * 1023u) / range;
			uint32_t b10 = ((p[bi] * 1023u) / range * b_gain) >> 8;

			int r = (int)vayu_cmio_lin10_to_srgb8(r10);
			int g = (int)vayu_cmio_lin10_to_srgb8(g10);
			int b = (int)vayu_cmio_lin10_to_srgb8(b10);

			/* BT.601 studio/video range ('420v'): Y in [16..235], U/V in [16..240] */
			int yv = (( 66 * r + 129 * g +  25 * b + 128) >> 8) + 16;
			int uv = ((-38 * r -  74 * g + 112 * b + 128) >> 8) + 128;
			int vv = ((112 * r -  94 * g -  18 * b + 128) >> 8) + 128;
			if (yv < 16) yv = 16; else if (yv > 235) yv = 235;
			if (uv < 16) uv = 16; else if (uv > 240) uv = 240;
			if (vv < 16) vv = 16; else if (vv > 240) vv = 240;

			dy0[x]      = (uint8_t)yv;
			dy0[x + 1u] = (uint8_t)yv;
			dy1[x]      = (uint8_t)yv;
			dy1[x + 1u] = (uint8_t)yv;
			duv[x]      = (uint8_t)uv;
			duv[x + 1u] = (uint8_t)vv;
		}
	}
	return 0;
}

#ifdef __APPLE__

#include <sys/sysctl.h>
#include <mach/mach_time.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <CoreMediaIO/CMIOHardwarePlugIn.h>
#include <CoreMediaIO/CMIOSampleBuffer.h>

#define VAYU_CMIO_NUM_FMTS 2u
/* Format 0 = 420v (NV12 video range, primary for Photo Booth / FaceTime), Format 1 = 32BGRA */
static const OSType kVayuPixFmts[VAYU_CMIO_NUM_FMTS] = {
	kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
	kCVPixelFormatType_32BGRA,
};

static const Float64 kVayuFrameRates[2] = { 30.0, 15.0 };

#define VAYU_TRANSPORT_BUILTIN 0x626c746eu /* 'bltn' = kIOAudioDeviceTransportTypeBuiltIn */
#define VAYU_TERMINAL_CAMERA   0x0201u     /* USB/built-in camera sensor terminal type */

typedef struct vayu_cmio_plugin vayu_cmio_plugin_t;

typedef struct {
	vayu_cmio_plugin_t *plug;
	uint32_t            idx;
} vayu_cmio_stream_ctx_t;

struct vayu_cmio_plugin {
	CMIOHardwarePlugInInterface      *vtable;
	volatile int32_t                  refcount;
	CMIOObjectID                      plugin_id;
	CMIOObjectID                      dev_ids[3];
	CMIOObjectID                      stream_ids[3];
	uint32_t                          sensor_ids[3];
	uint32_t                          sensor_count;
	CMVideoFormatDescriptionRef       fmts[3][VAYU_CMIO_NUM_FMTS];
	uint32_t                          active_fmt[3];
	Float64                           fps[3];
	CFTypeRef                         clock[3];
	pid_t                             master_pid[3];
	pid_t                             hog_pid[3];         /* F46_11_CMIO_HOG_FIELDS */
	UInt32                            exclude_non_dal[3];
	CMSimpleQueueRef                  queue[3];
	CMIODeviceStreamQueueAlteredProc  altered_proc[3];
	void                             *altered_refcon[3];
	pthread_t                         reader_thr[3];
	bool                              thr_active[3];
	volatile bool                     streaming[3];
	uint64_t                          seq_num[3];
	vayu_cmio_stream_ctx_t            stream_ctx[3];
	int                               cam_fd;
	int                               active_streams;
	bool                              f47_polish; /* F47_08_CMIO_PLUGIN_FIELD */
	pthread_mutex_t                   lock;
};

static int
vayu_cmio_find_by_dev(const vayu_cmio_plugin_t *plug, CMIOObjectID dev_id)
{
	for (uint32_t i = 0u; i < plug->sensor_count; i++) {
		if (plug->dev_ids[i] == dev_id) {
			return (int)i;
		}
	}
	return -1;
}

static int
vayu_cmio_find_by_stream(const vayu_cmio_plugin_t *plug, CMIOObjectID stream_id)
{
	for (uint32_t i = 0u; i < plug->sensor_count; i++) {
		if (plug->stream_ids[i] == stream_id) {
			return (int)i;
		}
	}
	return -1;
}

static void
vayu_cmio_drain_queue(CMSimpleQueueRef q)
{
	if (q == NULL) {
		return;
	}
	while (CMSimpleQueueGetCount(q) > 0) {
		const void *item = CMSimpleQueueDequeue(q);
		if (item != NULL) {
			CFRelease((CFTypeRef)item);
		}
	}
}

static void
vayu_cmio_ensure_formats(vayu_cmio_plugin_t *plug, uint32_t idx)
{
	const vayu_cmio_sensor_desc_t *desc = &kVayuSensors[plug->sensor_ids[idx] - 1u];
	for (uint32_t f = 0u; f < VAYU_CMIO_NUM_FMTS; f++) {
		if (plug->fmts[idx][f] == NULL) {
			CFDictionaryRef ext = NULL;
			if (vayu_f47_cmio_needs_bt601_attachments((uint32_t)kVayuPixFmts[f], plug->f47_polish)) {
				/* F47_08_CMIO_FMT_BT601: advertise Rec.709 primaries/transfer + BT.601 matrix */
				const void *keys[3] = {
					kCMFormatDescriptionExtension_ColorPrimaries,
					kCMFormatDescriptionExtension_TransferFunction,
					kCMFormatDescriptionExtension_YCbCrMatrix,
				};
				const void *vals[3] = {
					kCVImageBufferColorPrimaries_ITU_R_709_2,
					kCVImageBufferTransferFunction_ITU_R_709_2,
					kCVImageBufferYCbCrMatrix_ITU_R_601_4,
				};
				ext = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 3,
				    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
			}
			(void)CMVideoFormatDescriptionCreate(kCFAllocatorDefault,
			    kVayuPixFmts[f], (int32_t)desc->width, (int32_t)desc->height,
			    ext, &plug->fmts[idx][f]);
			if (ext != NULL) {
				CFRelease(ext);
			}
		}
	}
}

static void *
vayu_cmio_stream_thread(void *arg)
{
	vayu_cmio_stream_ctx_t *ctx = (vayu_cmio_stream_ctx_t *)arg;
	vayu_cmio_plugin_t *plug = ctx->plug;
	uint32_t idx = ctx->idx;
	const vayu_cmio_sensor_desc_t *desc = &kVayuSensors[plug->sensor_ids[idx] - 1u];

	/* Start with conservative buffer sized for mode 0 + 16B stride alignment slack */
	size_t raw_stride = vayu_cmio_raw10_min_stride(desc->width) + 64u;
	size_t buf_sz = sizeof(struct vayu_cam_frame_hdr) + raw_stride * desc->height;
	uint8_t *buf = (uint8_t *)malloc(buf_sz);
	if (buf == NULL) {
		return NULL;
	}

	pthread_mutex_lock(&plug->lock);
	if (plug->cam_fd < 0) {
		plug->cam_fd = open(VAYU_CAM_DEV_PATH, O_RDWR);
		if (plug->cam_fd < 0) {
			fprintf(stderr, "HakiosCamera.plugin: open(%s) failed: %s (errno=%d)\n",
			    VAYU_CAM_DEV_PATH, strerror(errno), errno);
		}
	}
	int fd = plug->cam_fd;
	if (fd >= 0) {
		plug->active_streams++;
		struct vayu_cam_cmd cmd;
		memset(&cmd, 0, sizeof(cmd));
		cmd.command = VAYU_CAM_CMD_SENSOR;
		cmd.bytes = 0u;
		cmd.a = desc->sensor_id;
		cmd.b = 0u;
		ssize_t wn = write(fd, &cmd, sizeof(cmd));
		(void)wn;
	}
	pthread_mutex_unlock(&plug->lock);

	struct timespec ts_retry = { 0, 10000000L }; /* 10 ms */
	bool first_frame = true;

	while (fd >= 0 && plug->streaming[idx]) {
		ssize_t n = read(fd, buf, buf_sz);
		if (n < (ssize_t)sizeof(struct vayu_cam_frame_hdr)) {
			(void)nanosleep(&ts_retry, NULL);
			continue;
		}
		struct vayu_cam_frame_hdr hdr;
		memcpy(&hdr, buf, sizeof(hdr));
		if (memcmp(hdr.magic, VAYU_CAM_MAGIC, 8) != 0 ||
		    hdr.header_bytes < sizeof(hdr) ||
		    (size_t)n < hdr.header_bytes) {
			continue;
		}
		if (hdr.sensor != desc->sensor_id) {
			continue;
		}
		if (hdr.width < 4u || hdr.height < 2u ||
		    hdr.width > VAYU_CAM_MAX_DIM || hdr.height > VAYU_CAM_MAX_DIM ||
		    hdr.stride < vayu_cmio_raw10_min_stride(hdr.width)) {
			continue;
		}
		size_t need = (size_t)hdr.header_bytes + (size_t)hdr.stride * (size_t)hdr.height;
		if (need > buf_sz) {
			uint8_t *nb = (uint8_t *)realloc(buf, need);
			if (nb == NULL) {
				break;
			}
			buf = nb;
			buf_sz = need;
			continue;
		}
		size_t payload_bytes = (size_t)n - (size_t)hdr.header_bytes;
		if (payload_bytes / hdr.stride < hdr.height) {
			continue;
		}

		uint32_t fmt_idx = plug->active_fmt[idx];
		if (fmt_idx >= VAYU_CMIO_NUM_FMTS) fmt_idx = 0u;
		OSType pix_fmt = kVayuPixFmts[fmt_idx];

		CVPixelBufferRef pb = NULL;
		if (CVPixelBufferCreate(kCFAllocatorDefault, hdr.width, hdr.height,
		    pix_fmt, NULL, &pb) != kCVReturnSuccess || pb == NULL) {
			continue;
		}

		CVPixelBufferLockBaseAddress(pb, 0);
		int drc = -EINVAL;
		if (pix_fmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
			uint8_t *yp = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
			uint32_t ys = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
			uint8_t *uvp = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
			uint32_t uvs = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
			drc = vayu_cmio_raw10_to_nv12(buf + hdr.header_bytes, payload_bytes,
			    hdr.stride, hdr.width, hdr.height, hdr.bayer, hdr.black,
			    yp, ys, uvp, uvs);
		} else {
			uint8_t *dst = (uint8_t *)CVPixelBufferGetBaseAddress(pb);
			uint32_t dst_stride = (uint32_t)CVPixelBufferGetBytesPerRow(pb);
			drc = vayu_cmio_raw10_to_bgra(buf + hdr.header_bytes, payload_bytes,
			    hdr.stride, hdr.width, hdr.height, hdr.bayer, hdr.black,
			    dst, dst_stride);
		}
		CVPixelBufferUnlockBaseAddress(pb, 0);

		if (drc == 0 && vayu_f47_cmio_needs_bt601_attachments((uint32_t)pix_fmt, plug->f47_polish)) {
			/* F47_08_CMIO_PB_BT601_ATTACH: explicit Rec.709 primaries/transfer + BT.601 matrix on '420v' */
			CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey,
			    kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
			CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey,
			    kCVImageBufferTransferFunction_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
			CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey,
			    kCVImageBufferYCbCrMatrix_ITU_R_601_4, kCVAttachmentMode_ShouldPropagate);
		}

		if (drc == 0) {
			CMVideoFormatDescriptionRef fmt = NULL;
			if (CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, pb, &fmt) == noErr &&
			    fmt != NULL) {
				CMTime now_pts = CMClockGetTime(CMClockGetHostTimeClock());
				uint64_t host_t = mach_absolute_time();
				if (plug->clock[idx] != NULL) {
					(void)CMIOStreamClockPostTimingEvent(now_pts, host_t,
					    first_frame ? true : false, plug->clock[idx]);
				}
				CMSampleTimingInfo timing;
				int32_t fps_i = (plug->fps[idx] > 1.0) ? (int32_t)plug->fps[idx] : (int32_t)desc->fps;
				timing.duration = CMTimeMake(1, fps_i);
				timing.presentationTimeStamp = now_pts;
				timing.decodeTimeStamp = kCMTimeInvalid;

				uint64_t seq = ++plug->seq_num[idx];
				UInt32 disc = first_frame ? kCMIOSampleBufferDiscontinuityFlag_UnknownDiscontinuity : 0u;
				first_frame = false;

				CMSampleBufferRef sb = NULL;
				if (CMIOSampleBufferCreateForImageBuffer(kCFAllocatorDefault, pb, fmt,
				    &timing, seq, disc, &sb) == noErr && sb != NULL) {
					CMSimpleQueueRef q = plug->queue[idx];
					if (q != NULL) {
						/* Evict oldest frame if queue is full to prevent stalls/leaks */
						if (CMSimpleQueueGetFullness(q) >= 1.0f) {
							const void *old = CMSimpleQueueDequeue(q);
							if (old != NULL) {
								CFRelease((CFTypeRef)old);
							}
						}
						if (CMSimpleQueueEnqueue(q, sb) == noErr) {
							CMIODeviceStreamQueueAlteredProc proc = plug->altered_proc[idx];
							void *refcon = plug->altered_refcon[idx];
							if (proc != NULL) {
								proc(plug->stream_ids[idx], sb, refcon);
							}
						} else {
							CFRelease(sb);
						}
					} else {
						CFRelease(sb);
					}
				}
				CFRelease(fmt);
			}
		}
		CVPixelBufferRelease(pb);
	}

	pthread_mutex_lock(&plug->lock);
	if (fd >= 0 && plug->active_streams > 0) {
		plug->active_streams--;
		if (plug->active_streams == 0 && plug->cam_fd >= 0) {
			(void)close(plug->cam_fd);
			plug->cam_fd = -1;
		}
	}
	pthread_mutex_unlock(&plug->lock);
	free(buf);
	return NULL;
}

static HRESULT
vayu_cmio_query_interface(void *self, REFIID uuid, LPVOID *iface)
{
	vayu_cmio_plugin_t *plug = (vayu_cmio_plugin_t *)self;
	if (iface == NULL) {
		return E_POINTER;
	}
	CFUUIDRef req = CFUUIDCreateFromUUIDBytes(NULL, uuid);
	CFUUIDRef fac = CFUUIDCreateFromString(NULL, CFSTR(VAYU_CMIO_FACTORY_UUID_STR));
	bool match = (req != NULL) &&
	    (CFEqual(req, IUnknownUUID) ||
	     CFEqual(req, kCMIOHardwarePlugInInterfaceID) ||
	     (fac != NULL && CFEqual(req, fac)));
	if (fac != NULL) CFRelease(fac);
	if (req != NULL) CFRelease(req);
	if (match) {
		(void)__atomic_add_fetch(&plug->refcount, 1, __ATOMIC_SEQ_CST);
		*iface = self;
		return S_OK;
	}
	*iface = NULL;
	return E_NOINTERFACE;
}

static ULONG
vayu_cmio_add_ref(void *self)
{
	vayu_cmio_plugin_t *plug = (vayu_cmio_plugin_t *)self;
	return (ULONG)__atomic_add_fetch(&plug->refcount, 1, __ATOMIC_SEQ_CST);
}

static ULONG
vayu_cmio_release(void *self)
{
	vayu_cmio_plugin_t *plug = (vayu_cmio_plugin_t *)self;
	int32_t rc = __atomic_sub_fetch(&plug->refcount, 1, __ATOMIC_SEQ_CST);
	if (rc <= 0) {
		for (uint32_t i = 0u; i < 3u; i++) {
			for (uint32_t f = 0u; f < VAYU_CMIO_NUM_FMTS; f++) {
				if (plug->fmts[i][f] != NULL) {
					CFRelease(plug->fmts[i][f]);
					plug->fmts[i][f] = NULL;
				}
			}
			if (plug->clock[i] != NULL) {
				(void)CMIOStreamClockInvalidate(plug->clock[i]);
				CFRelease(plug->clock[i]);
				plug->clock[i] = NULL;
			}
		}
		pthread_mutex_destroy(&plug->lock);
		free(plug);
		return 0u;
	}
	return (ULONG)rc;
}

static OSStatus
vayu_cmio_init_with_id(CMIOHardwarePlugInRef self, CMIOObjectID objectID)
{
	vayu_cmio_plugin_t *plug = (vayu_cmio_plugin_t *)self;
	char bootargs[4096];
	size_t blen = sizeof(bootargs) - 1u;

	memset(bootargs, 0, sizeof(bootargs));
	(void)sysctlbyname("kern.bootargs", bootargs, &blen, NULL, 0);
	plug->plugin_id = objectID;
	plug->f47_polish = vayu_f47_polish_enabled(bootargs); /* F47_08_CMIO_INIT_POLISH */
	g_cmio_f47_polish = plug->f47_polish;
	plug->sensor_count = vayu_cmio_enumerate_sensors(bootargs, plug->sensor_ids);
	if (plug->sensor_count == 0u) {
		return kCMIOHardwareNoError; /* Opt-in gate off or yielded to vayucamd */
	}

	uint32_t created = 0u;
	for (uint32_t i = 0u; i < plug->sensor_count; i++) {
		const vayu_cmio_sensor_desc_t *desc = &kVayuSensors[plug->sensor_ids[i] - 1u];
		plug->stream_ctx[i].plug = plug;
		plug->stream_ctx[i].idx = i;
		plug->active_fmt[i] = 0u; /* 420v NV12 default */
		plug->fps[i] = (Float64)desc->fps;
		plug->master_pid[i] = (pid_t)-1;
		plug->hog_pid[i] = (pid_t)-1; /* F46_11_CMIO_INIT_HOG */
		plug->exclude_non_dal[i] = 0u;
		vayu_cmio_ensure_formats(plug, i);

		if (CMIOObjectCreate(self, kCMIOObjectSystemObject, kCMIODeviceClassID,
		    &plug->dev_ids[i]) == noErr) {
			if (CMIOObjectCreate(self, plug->dev_ids[i], kCMIOStreamClassID,
			    &plug->stream_ids[i]) == noErr) {
				(void)CMSimpleQueueCreate(kCFAllocatorDefault, 4, &plug->queue[i]);
				CFStringRef clk_name = CFStringCreateWithCString(kCFAllocatorDefault,
				    desc->name, kCFStringEncodingUTF8);
				if (clk_name != NULL) {
					(void)CMIOStreamClockCreate(kCFAllocatorDefault, clk_name,
					    &plug->stream_ctx[i], CMTimeMake(1, 10), 100u, 10u,
					    &plug->clock[i]);
					CFRelease(clk_name);
				}
				/* Publish stream under its owning device BEFORE publishing device */
				(void)CMIOObjectsPublishedAndDied(self, plug->dev_ids[i],
				    1u, &plug->stream_ids[i], 0u, NULL);
			}
			created++;
		}
	}
	if (created > 0u) {
		(void)CMIOObjectsPublishedAndDied(self, kCMIOObjectSystemObject,
		    created, plug->dev_ids, 0u, NULL);
	}
	return kCMIOHardwareNoError;
}

static OSStatus
vayu_cmio_initialize(CMIOHardwarePlugInRef self)
{
	return vayu_cmio_init_with_id(self, kCMIOObjectUnknown);
}

static OSStatus
vayu_cmio_teardown(CMIOHardwarePlugInRef self)
{
	vayu_cmio_plugin_t *plug = (vayu_cmio_plugin_t *)self;
	for (uint32_t i = 0u; i < plug->sensor_count; i++) {
		plug->streaming[i] = false;
		if (plug->thr_active[i]) {
			(void)pthread_join(plug->reader_thr[i], NULL);
			plug->thr_active[i] = false;
		}
		if (plug->queue[i] != NULL) {
			vayu_cmio_drain_queue(plug->queue[i]);
			CFRelease(plug->queue[i]);
			plug->queue[i] = NULL;
		}
		if (plug->clock[i] != NULL) {
			(void)CMIOStreamClockInvalidate(plug->clock[i]);
			CFRelease(plug->clock[i]);
			plug->clock[i] = NULL;
		}
		if (plug->stream_ids[i] != kCMIOObjectUnknown && plug->dev_ids[i] != kCMIOObjectUnknown) {
			(void)CMIOObjectsPublishedAndDied(self, plug->dev_ids[i],
			    0u, NULL, 1u, &plug->stream_ids[i]);
		}
	}
	if (plug->sensor_count > 0u) {
		(void)CMIOObjectsPublishedAndDied(self, kCMIOObjectSystemObject,
		    0u, NULL, plug->sensor_count, plug->dev_ids);
	}
	pthread_mutex_lock(&plug->lock);
	if (plug->cam_fd >= 0) {
		(void)close(plug->cam_fd);
		plug->cam_fd = -1;
	}
	pthread_mutex_unlock(&plug->lock);
	return kCMIOHardwareNoError;
}

static void
vayu_cmio_object_show(CMIOHardwarePlugInRef self, CMIOObjectID objectID)
{
	(void)self;
	(void)objectID;
}

static Boolean
vayu_cmio_object_has_property(CMIOHardwarePlugInRef self, CMIOObjectID objectID,
    const CMIOObjectPropertyAddress *address)
{
	vayu_cmio_plugin_t *plug = (vayu_cmio_plugin_t *)self;
	if (address == NULL) {
		return false;
	}
	/* F46_11_CMIO_HAS_LISTENER_PROPS: accept CoreMediaIO listener added/removed on all objects */
	if (vayu_f46_cmio_is_listener_selector((uint32_t)address->mSelector)) {
		if ((objectID == plug->plugin_id && objectID != kCMIOObjectUnknown) ||
		    vayu_cmio_find_by_dev(plug, objectID) >= 0 ||
		    vayu_cmio_find_by_stream(plug, objectID) >= 0) {
			return true;
		}
	}
	if (objectID == plug->plugin_id && objectID != kCMIOObjectUnknown) {
		switch (address->mSelector) {
		case kCMIOObjectPropertyClass:
		case kCMIOObjectPropertyOwnedObjects:
		case kCMIOPlugInPropertyBundleID:
		case kCMIOPlugInPropertyIsExtension:
			return true;
		default:
			return false;
		}
	}
	if (vayu_cmio_find_by_dev(plug, objectID) >= 0) {
		switch (address->mSelector) {
		case kCMIOObjectPropertyClass:
		case kCMIOObjectPropertyOwner:
		case kCMIOObjectPropertyName:
		case kCMIOObjectPropertyManufacturer:
		case kCMIOObjectPropertyOwnedObjects:
		case kCMIODevicePropertyDeviceUID:
		case kCMIODevicePropertyModelUID:
		case kCMIODevicePropertyTransportType:
		case kCMIODevicePropertyDeviceIsAlive:
		case kCMIODevicePropertyDeviceIsRunning:
		case kCMIODevicePropertyDeviceIsRunningSomewhere:
		case kCMIODevicePropertyDeviceCanBeDefaultDevice:
		case kCMIODevicePropertyHogMode:
		case kCMIODevicePropertySuspendedByUser:
		case kCMIODevicePropertyLocation:
		case kCMIODevicePropertyExcludeNonDALAccess:
		case kCMIODevicePropertyDeviceMaster:
		case kCMIODevicePropertyStreams:
			return true;
		default:
			return false;
		}
	}
	if (vayu_cmio_find_by_stream(plug, objectID) >= 0) {
		switch (address->mSelector) {
		case kCMIOObjectPropertyClass:
		case kCMIOObjectPropertyOwner:
		case kCMIOObjectPropertyName:
		case kCMIOStreamPropertyDirection:
		case kCMIOStreamPropertyTerminalType:
		case kCMIOStreamPropertyStartingChannel:
		case kCMIOStreamPropertyLatency:
		case kCMIOStreamPropertyFormatDescription:
		case kCMIOStreamPropertyFormatDescriptions:
		case kCMIOStreamPropertyFrameRate:
		case kCMIOStreamPropertyMinimumFrameRate:
		case kCMIOStreamPropertyFrameRates:
		case kCMIOStreamPropertyFrameRateRanges:
		case kCMIOStreamPropertyClock:
		case kCMIOStreamPropertyCanProcessDeckCommand:
			return true;
		default:
			return false;
		}
	}
	return false;
}

static OSStatus
vayu_cmio_object_is_settable(CMIOHardwarePlugInRef self, CMIOObjectID objectID,
    const CMIOObjectPropertyAddress *address, Boolean *isSettable)
{
	vayu_cmio_plugin_t *plug = (vayu_cmio_plugin_t *)self;
	if (address == NULL || isSettable == NULL) {
		return kCMIOHardwareBadPropertySizeError;
	}
	/* F46_11_CMIO_IS_SETTABLE: expose listener + hog/exclude/master/format/fps settability */
	enum vayu_f46_cmio_obj_kind kind = VAYU_F46_CMIO_OBJ_UNKNOWN;
	if (objectID == plug->plugin_id && objectID != kCMIOObjectUnknown) {
		kind = VAYU_F46_CMIO_OBJ_PLUGIN;
	} else if (vayu_cmio_find_by_dev(plug, objectID) >= 0) {
		kind = VAYU_F46_CMIO_OBJ_DEVICE;
	} else if (vayu_cmio_find_by_stream(plug, objectID) >= 0) {
		kind = VAYU_F46_CMIO_OBJ_STREAM;
	}
	*isSettable = vayu_f46_cmio_is_settable_selector(kind, (uint32_t)address->mSelector);
	return kCMIOHardwareNoError;
	return kCMIOHardwareNoError;
}

static OSStatus
vayu_cmio_object_get_size(CMIOHardwarePlugInRef self, CMIOObjectID objectID,
    const CMIOObjectPropertyAddress *address, UInt32 qualifierDataSize,
    const void *qualifierData, UInt32 *dataSize)
{
	(void)qualifierDataSize;
	(void)qualifierData;
	vayu_cmio_plugin_t *plug = (vayu_cmio_plugin_t *)self;
	if (address == NULL || dataSize == NULL) {
		return kCMIOHardwareBadPropertySizeError;
	}
	if (objectID == plug->plugin_id && objectID != kCMIOObjectUnknown) {
		switch (address->mSelector) {
		case kCMIOObjectPropertyClass:
			*dataSize = (UInt32)sizeof(CMIOClassID);
			return kCMIOHardwareNoError;
		case kCMIOObjectPropertyOwnedObjects:
			*dataSize = (UInt32)(plug->sensor_count * sizeof(CMIOObjectID));
			return kCMIOHardwareNoError;
		case kCMIOPlugInPropertyBundleID:
			*dataSize = (UInt32)sizeof(CFStringRef);
			return kCMIOHardwareNoError;
		case kCMIOPlugInPropertyIsExtension:
			*dataSize = (UInt32)sizeof(UInt32);
			return kCMIOHardwareNoError;
		default:
			return kCMIOHardwareUnknownPropertyError;
		}
	}
	if (vayu_cmio_find_by_dev(plug, objectID) >= 0) {
		switch (address->mSelector) {
		case kCMIOObjectPropertyClass:
			*dataSize = (UInt32)sizeof(CMIOClassID);
			return kCMIOHardwareNoError;
		case kCMIOObjectPropertyOwner:
			*dataSize = (UInt32)sizeof(CMIOObjectID);
			return kCMIOHardwareNoError;
		case kCMIOObjectPropertyName:
		case kCMIOObjectPropertyManufacturer:
		case kCMIODevicePropertyDeviceUID:
		case kCMIODevicePropertyModelUID:
			*dataSize = (UInt32)sizeof(CFStringRef);
			return kCMIOHardwareNoError;
		case kCMIOObjectPropertyOwnedObjects:
		case kCMIODevicePropertyStreams:
			if (address->mScope == kCMIODevicePropertyScopeOutput) {
				*dataSize = 0u;
			} else {
				*dataSize = (UInt32)sizeof(CMIOStreamID);
			}
			return kCMIOHardwareNoError;
		case kCMIODevicePropertyHogMode:
		case kCMIODevicePropertyDeviceMaster:
			*dataSize = (UInt32)sizeof(pid_t);
			return kCMIOHardwareNoError;
		case kCMIODevicePropertyTransportType:
		case kCMIODevicePropertyDeviceIsAlive:
		case kCMIODevicePropertyDeviceIsRunning:
		case kCMIODevicePropertyDeviceIsRunningSomewhere:
		case kCMIODevicePropertyDeviceCanBeDefaultDevice:
		case kCMIODevicePropertySuspendedByUser:
		case kCMIODevicePropertyLocation:
		case kCMIODevicePropertyExcludeNonDALAccess:
			*dataSize = (UInt32)sizeof(UInt32);
			return kCMIOHardwareNoError;
		default:
			return kCMIOHardwareUnknownPropertyError;
		}
	}
	if (vayu_cmio_find_by_stream(plug, objectID) >= 0) {
		switch (address->mSelector) {
		case kCMIOObjectPropertyClass:
			*dataSize = (UInt32)sizeof(CMIOClassID);
			return kCMIOHardwareNoError;
		case kCMIOObjectPropertyOwner:
			*dataSize = (UInt32)sizeof(CMIOObjectID);
			return kCMIOHardwareNoError;
		case kCMIOObjectPropertyName:
			*dataSize = (UInt32)sizeof(CFStringRef);
			return kCMIOHardwareNoError;
		case kCMIOStreamPropertyDirection:
		case kCMIOStreamPropertyTerminalType:
		case kCMIOStreamPropertyStartingChannel:
		case kCMIOStreamPropertyLatency:
			*dataSize = (UInt32)sizeof(UInt32);
			return kCMIOHardwareNoError;
		case kCMIOStreamPropertyCanProcessDeckCommand:
			*dataSize = (UInt32)sizeof(Boolean);
			return kCMIOHardwareNoError;
		case kCMIOStreamPropertyFormatDescription:
			*dataSize = (UInt32)sizeof(CMFormatDescriptionRef);
			return kCMIOHardwareNoError;
		case kCMIOStreamPropertyFormatDescriptions:
			*dataSize = (UInt32)sizeof(CFArrayRef);
			return kCMIOHardwareNoError;
		case kCMIOStreamPropertyFrameRate:
		case kCMIOStreamPropertyMinimumFrameRate:
			*dataSize = (UInt32)sizeof(Float64);
			return kCMIOHardwareNoError;
		case kCMIOStreamPropertyFrameRates:
			*dataSize = (UInt32)sizeof(kVayuFrameRates);
			return kCMIOHardwareNoError;
		case kCMIOStreamPropertyFrameRateRanges:
			*dataSize = (UInt32)sizeof(AudioValueRange);
			return kCMIOHardwareNoError;
		case kCMIOStreamPropertyClock:
			*dataSize = (UInt32)sizeof(CFTypeRef);
			return kCMIOHardwareNoError;
		default:
			return kCMIOHardwareUnknownPropertyError;
		}
	}
	return kCMIOHardwareUnknownPropertyError;
}

static OSStatus
vayu_cmio_object_get_data(CMIOHardwarePlugInRef self, CMIOObjectID objectID,
    const CMIOObjectPropertyAddress *address, UInt32 qualifierDataSize,
    const void *qualifierData, UInt32 dataSize, UInt32 *dataUsed, void *data)
{
	(void)qualifierDataSize;
	(void)qualifierData;
	vayu_cmio_plugin_t *plug = (vayu_cmio_plugin_t *)self;
	if (address == NULL || data == NULL || dataUsed == NULL) {
		return kCMIOHardwareBadPropertySizeError;
	}
	if (objectID == plug->plugin_id && objectID != kCMIOObjectUnknown) {
		switch (address->mSelector) {
		case kCMIOObjectPropertyClass:
			if (dataSize < sizeof(CMIOClassID)) return kCMIOHardwareBadPropertySizeError;
			*(CMIOClassID *)data = kCMIOPlugInClassID;
			*dataUsed = (UInt32)sizeof(CMIOClassID);
			return kCMIOHardwareNoError;
		case kCMIOObjectPropertyOwnedObjects: {
			UInt32 need = (UInt32)(plug->sensor_count * sizeof(CMIOObjectID));
			if (dataSize < need) return kCMIOHardwareBadPropertySizeError;
			if (need > 0u) memcpy(data, plug->dev_ids, need);
			*dataUsed = need;
			return kCMIOHardwareNoError;
		}
		case kCMIOPlugInPropertyBundleID:
			if (dataSize < sizeof(CFStringRef)) return kCMIOHardwareBadPropertySizeError;
			*(CFStringRef *)data = CFStringCreateWithCString(kCFAllocatorDefault,
			    VAYU_CMIO_BUNDLE_ID_STR, kCFStringEncodingUTF8);
			*dataUsed = (UInt32)sizeof(CFStringRef);
			return kCMIOHardwareNoError;
		case kCMIOPlugInPropertyIsExtension:
			if (dataSize < sizeof(UInt32)) return kCMIOHardwareBadPropertySizeError;
			*(UInt32 *)data = 0u;
			*dataUsed = (UInt32)sizeof(UInt32);
			return kCMIOHardwareNoError;
		default:
			return kCMIOHardwareUnknownPropertyError;
		}
	}

	int di = vayu_cmio_find_by_dev(plug, objectID);
	if (di >= 0) {
		const vayu_cmio_sensor_desc_t *desc = &kVayuSensors[plug->sensor_ids[di] - 1u];
		switch (address->mSelector) {
		case kCMIOObjectPropertyClass:
			if (dataSize < sizeof(CMIOClassID)) return kCMIOHardwareBadPropertySizeError;
			*(CMIOClassID *)data = kCMIODeviceClassID;
			*dataUsed = (UInt32)sizeof(CMIOClassID);
			return kCMIOHardwareNoError;
		case kCMIOObjectPropertyOwner:
			if (dataSize < sizeof(CMIOObjectID)) return kCMIOHardwareBadPropertySizeError;
			*(CMIOObjectID *)data = kCMIOObjectSystemObject;
			*dataUsed = (UInt32)sizeof(CMIOObjectID);
			return kCMIOHardwareNoError;
		case kCMIOObjectPropertyName:
			if (dataSize < sizeof(CFStringRef)) return kCMIOHardwareBadPropertySizeError;
			*(CFStringRef *)data = CFStringCreateWithCString(kCFAllocatorDefault, desc->name, kCFStringEncodingUTF8);
			*dataUsed = (UInt32)sizeof(CFStringRef);
			return kCMIOHardwareNoError;
		case kCMIOObjectPropertyManufacturer:
			if (dataSize < sizeof(CFStringRef)) return kCMIOHardwareBadPropertySizeError;
			*(CFStringRef *)data = CFStringCreateWithCString(kCFAllocatorDefault, "HakiOS", kCFStringEncodingUTF8);
			*dataUsed = (UInt32)sizeof(CFStringRef);
			return kCMIOHardwareNoError;
		case kCMIODevicePropertyDeviceUID:
			if (dataSize < sizeof(CFStringRef)) return kCMIOHardwareBadPropertySizeError;
			*(CFStringRef *)data = CFStringCreateWithCString(kCFAllocatorDefault, desc->uid, kCFStringEncodingUTF8);
			*dataUsed = (UInt32)sizeof(CFStringRef);
			return kCMIOHardwareNoError;
		case kCMIODevicePropertyModelUID:
			if (dataSize < sizeof(CFStringRef)) return kCMIOHardwareBadPropertySizeError;
			*(CFStringRef *)data = CFStringCreateWithCString(kCFAllocatorDefault, desc->model_uid, kCFStringEncodingUTF8);
			*dataUsed = (UInt32)sizeof(CFStringRef);
			return kCMIOHardwareNoError;
		case kCMIOObjectPropertyOwnedObjects:
		case kCMIODevicePropertyStreams:
			if (address->mScope == kCMIODevicePropertyScopeOutput) {
				*dataUsed = 0u;
				return kCMIOHardwareNoError;
			}
			if (dataSize < sizeof(CMIOStreamID)) return kCMIOHardwareBadPropertySizeError;
			*(CMIOStreamID *)data = plug->stream_ids[di];
			*dataUsed = (UInt32)sizeof(CMIOStreamID);
			return kCMIOHardwareNoError;
		case kCMIODevicePropertyTransportType:
			if (dataSize < sizeof(UInt32)) return kCMIOHardwareBadPropertySizeError;
			*(UInt32 *)data = VAYU_TRANSPORT_BUILTIN;
			*dataUsed = (UInt32)sizeof(UInt32);
			return kCMIOHardwareNoError;
		case kCMIODevicePropertyDeviceIsAlive:
			if (dataSize < sizeof(UInt32)) return kCMIOHardwareBadPropertySizeError;
			*(UInt32 *)data = 1u;
			*dataUsed = (UInt32)sizeof(UInt32);
			return kCMIOHardwareNoError;
		case kCMIODevicePropertyDeviceIsRunning:
		case kCMIODevicePropertyDeviceIsRunningSomewhere:
			if (dataSize < sizeof(UInt32)) return kCMIOHardwareBadPropertySizeError;
			*(UInt32 *)data = plug->streaming[di] ? 1u : 0u;
			*dataUsed = (UInt32)sizeof(UInt32);
			return kCMIOHardwareNoError;
		case kCMIODevicePropertyDeviceCanBeDefaultDevice:
			if (dataSize < sizeof(UInt32)) return kCMIOHardwareBadPropertySizeError;
			*(UInt32 *)data = (address->mScope == kCMIODevicePropertyScopeOutput) ? 0u : 1u;
			*dataUsed = (UInt32)sizeof(UInt32);
			return kCMIOHardwareNoError;
		case kCMIODevicePropertyHogMode: /* F46_11_CMIO_GET_HOG_EXCLUDE */
			if (dataSize < sizeof(pid_t)) return kCMIOHardwareBadPropertySizeError;
			pthread_mutex_lock(&plug->lock);
			*(pid_t *)data = plug->hog_pid[di];
			pthread_mutex_unlock(&plug->lock);
			*dataUsed = (UInt32)sizeof(pid_t);
			return kCMIOHardwareNoError;
		case kCMIODevicePropertyDeviceMaster:
			if (dataSize < sizeof(pid_t)) return kCMIOHardwareBadPropertySizeError;
			pthread_mutex_lock(&plug->lock);
			*(pid_t *)data = plug->master_pid[di];
			pthread_mutex_unlock(&plug->lock);
			*dataUsed = (UInt32)sizeof(pid_t);
			return kCMIOHardwareNoError;
		case kCMIODevicePropertySuspendedByUser:
			if (dataSize < sizeof(UInt32)) return kCMIOHardwareBadPropertySizeError;
			*(UInt32 *)data = 0u;
			*dataUsed = (UInt32)sizeof(UInt32);
			return kCMIOHardwareNoError;
		case kCMIODevicePropertyExcludeNonDALAccess:
			if (dataSize < sizeof(UInt32)) return kCMIOHardwareBadPropertySizeError;
			pthread_mutex_lock(&plug->lock);
			*(UInt32 *)data = plug->exclude_non_dal[di];
			pthread_mutex_unlock(&plug->lock);
			*dataUsed = (UInt32)sizeof(UInt32);
			return kCMIOHardwareNoError;
		case kCMIODevicePropertyLocation:
			if (dataSize < sizeof(UInt32)) return kCMIOHardwareBadPropertySizeError;
			*(UInt32 *)data = kCMIODevicePropertyLocationBuiltInDisplay;
			*dataUsed = (UInt32)sizeof(UInt32);
			return kCMIOHardwareNoError;
		default:
			return kCMIOHardwareUnknownPropertyError;
		}
	}

	int si = vayu_cmio_find_by_stream(plug, objectID);
	if (si >= 0) {
		const vayu_cmio_sensor_desc_t *desc = &kVayuSensors[plug->sensor_ids[si] - 1u];
		vayu_cmio_ensure_formats(plug, (uint32_t)si);
		switch (address->mSelector) {
		case kCMIOObjectPropertyClass:
			if (dataSize < sizeof(CMIOClassID)) return kCMIOHardwareBadPropertySizeError;
			*(CMIOClassID *)data = kCMIOStreamClassID;
			*dataUsed = (UInt32)sizeof(CMIOClassID);
			return kCMIOHardwareNoError;
		case kCMIOObjectPropertyOwner:
			if (dataSize < sizeof(CMIOObjectID)) return kCMIOHardwareBadPropertySizeError;
			*(CMIOObjectID *)data = plug->dev_ids[si];
			*dataUsed = (UInt32)sizeof(CMIOObjectID);
			return kCMIOHardwareNoError;
		case kCMIOObjectPropertyName: {
			if (dataSize < sizeof(CFStringRef)) return kCMIOHardwareBadPropertySizeError;
			char sname[128];
			snprintf(sname, sizeof(sname), "%s Video", desc->name);
			*(CFStringRef *)data = CFStringCreateWithCString(kCFAllocatorDefault, sname, kCFStringEncodingUTF8);
			*dataUsed = (UInt32)sizeof(CFStringRef);
			return kCMIOHardwareNoError;
		}
		case kCMIOStreamPropertyDirection:
			if (dataSize < sizeof(UInt32)) return kCMIOHardwareBadPropertySizeError;
			*(UInt32 *)data = 1u; /* 1 = input / capture stream per CMIOHardwareStream.h */
			*dataUsed = (UInt32)sizeof(UInt32);
			return kCMIOHardwareNoError;
		case kCMIOStreamPropertyTerminalType:
			if (dataSize < sizeof(UInt32)) return kCMIOHardwareBadPropertySizeError;
			*(UInt32 *)data = VAYU_TERMINAL_CAMERA;
			*dataUsed = (UInt32)sizeof(UInt32);
			return kCMIOHardwareNoError;
		case kCMIOStreamPropertyStartingChannel:
			if (dataSize < sizeof(UInt32)) return kCMIOHardwareBadPropertySizeError;
			*(UInt32 *)data = 1u;
			*dataUsed = (UInt32)sizeof(UInt32);
			return kCMIOHardwareNoError;
		case kCMIOStreamPropertyLatency:
			if (dataSize < sizeof(UInt32)) return kCMIOHardwareBadPropertySizeError;
			*(UInt32 *)data = 0u;
			*dataUsed = (UInt32)sizeof(UInt32);
			return kCMIOHardwareNoError;
		case kCMIOStreamPropertyCanProcessDeckCommand:
			if (dataSize < sizeof(Boolean)) return kCMIOHardwareBadPropertySizeError;
			*(Boolean *)data = false;
			*dataUsed = (UInt32)sizeof(Boolean);
			return kCMIOHardwareNoError;
		case kCMIOStreamPropertyFormatDescription: {
			if (dataSize < sizeof(CMFormatDescriptionRef)) return kCMIOHardwareBadPropertySizeError;
			uint32_t fi = plug->active_fmt[si];
			if (fi >= VAYU_CMIO_NUM_FMTS) fi = 0u;
			CMFormatDescriptionRef fd = plug->fmts[si][fi];
			if (fd == NULL) return kCMIOHardwareUnspecifiedError;
			CFRetain(fd); /* Client releases per CMIOHardwareStream.h */
			*(CMFormatDescriptionRef *)data = fd;
			*dataUsed = (UInt32)sizeof(CMFormatDescriptionRef);
			return kCMIOHardwareNoError;
		}
		case kCMIOStreamPropertyFormatDescriptions: {
			if (dataSize < sizeof(CFArrayRef)) return kCMIOHardwareBadPropertySizeError;
			const void *vals[VAYU_CMIO_NUM_FMTS];
			CFIndex cnt = 0;
			for (uint32_t f = 0u; f < VAYU_CMIO_NUM_FMTS; f++) {
				if (plug->fmts[si][f] != NULL) {
					vals[cnt++] = plug->fmts[si][f];
				}
			}
			CFArrayRef arr = CFArrayCreate(kCFAllocatorDefault, vals, cnt, &kCFTypeArrayCallBacks);
			if (arr == NULL) return kCMIOHardwareUnspecifiedError;
			*(CFArrayRef *)data = arr; /* Client releases CFArrayRef per CMIOHardwareStream.h */
			*dataUsed = (UInt32)sizeof(CFArrayRef);
			return kCMIOHardwareNoError;
		}
		case kCMIOStreamPropertyFrameRate:
			if (dataSize < sizeof(Float64)) return kCMIOHardwareBadPropertySizeError;
			*(Float64 *)data = plug->fps[si];
			*dataUsed = (UInt32)sizeof(Float64);
			return kCMIOHardwareNoError;
		case kCMIOStreamPropertyMinimumFrameRate:
			if (dataSize < sizeof(Float64)) return kCMIOHardwareBadPropertySizeError;
			*(Float64 *)data = 15.0;
			*dataUsed = (UInt32)sizeof(Float64);
			return kCMIOHardwareNoError;
		case kCMIOStreamPropertyFrameRates:
			if (dataSize < sizeof(kVayuFrameRates)) return kCMIOHardwareBadPropertySizeError;
			memcpy(data, kVayuFrameRates, sizeof(kVayuFrameRates));
			*dataUsed = (UInt32)sizeof(kVayuFrameRates);
			return kCMIOHardwareNoError;
		case kCMIOStreamPropertyFrameRateRanges: {
			if (dataSize < sizeof(AudioValueRange)) return kCMIOHardwareBadPropertySizeError;
			AudioValueRange rng = { 15.0, 30.0 };
			*(AudioValueRange *)data = rng;
			*dataUsed = (UInt32)sizeof(AudioValueRange);
			return kCMIOHardwareNoError;
		}
		case kCMIOStreamPropertyClock: {
			if (dataSize < sizeof(CFTypeRef)) return kCMIOHardwareBadPropertySizeError;
			CFTypeRef clk = plug->clock[si];
			if (clk == NULL) {
				clk = CMClockGetHostTimeClock();
			}
			if (clk == NULL) return kCMIOHardwareUnspecifiedError;
			CFRetain(clk);
			*(CFTypeRef *)data = clk;
			*dataUsed = (UInt32)sizeof(CFTypeRef);
			return kCMIOHardwareNoError;
		}
		default:
			return kCMIOHardwareUnknownPropertyError;
		}
	}
	return kCMIOHardwareUnknownPropertyError;
}

static OSStatus
vayu_cmio_object_set_data(CMIOHardwarePlugInRef self, CMIOObjectID objectID,
    const CMIOObjectPropertyAddress *address, UInt32 qualifierDataSize,
    const void *qualifierData, UInt32 dataSize, const void *data)
{
	(void)qualifierDataSize;
	(void)qualifierData;
	vayu_cmio_plugin_t *plug = (vayu_cmio_plugin_t *)self;
	if (address == NULL || data == NULL) {
		return kCMIOHardwareBadPropertySizeError;
	}
	/* F46_11_CMIO_SET_LISTENERS_HOG: handle listener added/removed ('lisa'/'lisr') cleanly
	 * so ControlCenter/AVFoundation never hit CMIO_DAL_PlugIn.cpp:260 Error 1852797029 ('nope') */
	if (vayu_f46_cmio_is_listener_selector((uint32_t)address->mSelector)) {
		if ((objectID == plug->plugin_id && objectID != kCMIOObjectUnknown) ||
		    vayu_cmio_find_by_dev(plug, objectID) >= 0 ||
		    vayu_cmio_find_by_stream(plug, objectID) >= 0) {
			return kCMIOHardwareNoError;
		}
		return kCMIOHardwareBadObjectError;
	}
	int di = vayu_cmio_find_by_dev(plug, objectID);
	if (di >= 0) {
		if (address->mSelector == kCMIODevicePropertyDeviceMaster) {
			if (dataSize < sizeof(pid_t)) return kCMIOHardwareBadPropertySizeError;
			pthread_mutex_lock(&plug->lock);
			plug->master_pid[di] = *(const pid_t *)data;
			pthread_mutex_unlock(&plug->lock);
			return kCMIOHardwareNoError;
		}
		if (address->mSelector == kCMIODevicePropertyHogMode) {
			if (dataSize < sizeof(pid_t)) return kCMIOHardwareBadPropertySizeError;
			int32_t next_hog = -1;
			pthread_mutex_lock(&plug->lock);
			bool ok = vayu_f46_cmio_hog_transition((int32_t)plug->hog_pid[di],
			    (int32_t)(*(const pid_t *)data), &next_hog);
			if (ok) plug->hog_pid[di] = (pid_t)next_hog;
			pthread_mutex_unlock(&plug->lock);
			return ok ? kCMIOHardwareNoError : kCMIODevicePermissionsError;
		}
		if (address->mSelector == kCMIODevicePropertyExcludeNonDALAccess) {
			if (dataSize < sizeof(UInt32)) return kCMIOHardwareBadPropertySizeError;
			pthread_mutex_lock(&plug->lock);
			plug->exclude_non_dal[di] = (*(const UInt32 *)data) ? 1u : 0u;
			pthread_mutex_unlock(&plug->lock);
			return kCMIOHardwareNoError;
		}
	}
	int si = vayu_cmio_find_by_stream(plug, objectID);
	if (si >= 0) {
		if (address->mSelector == kCMIOStreamPropertyFormatDescription) {
			if (dataSize < sizeof(CMFormatDescriptionRef)) return kCMIOHardwareBadPropertySizeError;
			CMFormatDescriptionRef want = *(const CMFormatDescriptionRef *)data;
			if (want == NULL) return kCMIODeviceUnsupportedFormatError;
			FourCharCode sub = CMFormatDescriptionGetMediaSubType(want);
			for (uint32_t f = 0u; f < VAYU_CMIO_NUM_FMTS; f++) {
				if (kVayuPixFmts[f] == sub) {
					plug->active_fmt[si] = f;
					return kCMIOHardwareNoError;
				}
			}
			return kCMIODeviceUnsupportedFormatError;
		}
		if (address->mSelector == kCMIOStreamPropertyFrameRate) {
			if (dataSize < sizeof(Float64)) return kCMIOHardwareBadPropertySizeError;
			Float64 r = *(const Float64 *)data;
			if (r < 1.0 || r > 60.0) return kCMIOHardwareIllegalOperationError;
			plug->fps[si] = r;
			return kCMIOHardwareNoError;
		}
	}
	return kCMIOHardwareIllegalOperationError;
}

static OSStatus
vayu_cmio_device_suspend(CMIOHardwarePlugInRef self, CMIODeviceID device)
{
	(void)self; (void)device;
	return kCMIOHardwareNoError;
}

static OSStatus
vayu_cmio_device_resume(CMIOHardwarePlugInRef self, CMIODeviceID device)
{
	(void)self; (void)device;
	return kCMIOHardwareNoError;
}

static OSStatus
vayu_cmio_device_start_stream(CMIOHardwarePlugInRef self, CMIODeviceID device, CMIOStreamID stream)
{
	(void)device;
	vayu_cmio_plugin_t *plug = (vayu_cmio_plugin_t *)self;
	int idx = vayu_cmio_find_by_stream(plug, stream);
	if (idx < 0) {
		return kCMIOHardwareBadObjectError;
	}
	if (plug->thr_active[idx]) {
		return kCMIOHardwareNoError;
	}
	/* Single hardware /dev/hakios-camera session: cleanly stop any other active sensor stream first */
	for (uint32_t j = 0u; j < plug->sensor_count; j++) {
		if ((int)j != idx && plug->thr_active[j]) {
			plug->streaming[j] = false;
			(void)pthread_join(plug->reader_thr[j], NULL);
			plug->thr_active[j] = false;
			vayu_cmio_drain_queue(plug->queue[j]);
		}
	}
	plug->streaming[idx] = true;
	if (pthread_create(&plug->reader_thr[idx], NULL, vayu_cmio_stream_thread,
	    &plug->stream_ctx[idx]) != 0) {
		plug->streaming[idx] = false;
		return kCMIOHardwareUnspecifiedError;
	}
	plug->thr_active[idx] = true;
	return kCMIOHardwareNoError;
}

static OSStatus
vayu_cmio_device_stop_stream(CMIOHardwarePlugInRef self, CMIODeviceID device, CMIOStreamID stream)
{
	(void)device;
	vayu_cmio_plugin_t *plug = (vayu_cmio_plugin_t *)self;
	int idx = vayu_cmio_find_by_stream(plug, stream);
	if (idx < 0) {
		return kCMIOHardwareBadObjectError;
	}
	plug->streaming[idx] = false;
	if (plug->thr_active[idx]) {
		(void)pthread_join(plug->reader_thr[idx], NULL);
		plug->thr_active[idx] = false;
	}
	vayu_cmio_drain_queue(plug->queue[idx]);
	return kCMIOHardwareNoError;
}

static OSStatus
vayu_cmio_unsupported_avc(CMIOHardwarePlugInRef self, CMIODeviceID device, CMIODeviceAVCCommand *cmd)
{
	(void)self; (void)device; (void)cmd;
	return kCMIOHardwareUnsupportedOperationError;
}

static OSStatus
vayu_cmio_unsupported_rs422(CMIOHardwarePlugInRef self, CMIODeviceID device, CMIODeviceRS422Command *cmd)
{
	(void)self; (void)device; (void)cmd;
	return kCMIOHardwareUnsupportedOperationError;
}

static OSStatus
vayu_cmio_stream_copy_queue(CMIOHardwarePlugInRef self, CMIOStreamID stream,
    CMIODeviceStreamQueueAlteredProc alteredProc, void *alteredRefCon, CMSimpleQueueRef *queue)
{
	vayu_cmio_plugin_t *plug = (vayu_cmio_plugin_t *)self;
	int idx = vayu_cmio_find_by_stream(plug, stream);
	if (idx < 0 || queue == NULL) {
		return kCMIOHardwareBadObjectError;
	}
	plug->altered_proc[idx] = alteredProc;
	plug->altered_refcon[idx] = alteredRefCon;
	if (plug->queue[idx] != NULL) {
		CFRetain(plug->queue[idx]);
	}
	*queue = plug->queue[idx];
	return kCMIOHardwareNoError;
}

static OSStatus vayu_cmio_deck_noop(CMIOHardwarePlugInRef s, CMIOStreamID st)
{ (void)s; (void)st; return kCMIOHardwareUnsupportedOperationError; }
static OSStatus vayu_cmio_deck_jog(CMIOHardwarePlugInRef s, CMIOStreamID st, SInt32 sp)
{ (void)s; (void)st; (void)sp; return kCMIOHardwareUnsupportedOperationError; }
static OSStatus vayu_cmio_deck_cue(CMIOHardwarePlugInRef s, CMIOStreamID st, Float64 fn, Boolean p)
{ (void)s; (void)st; (void)fn; (void)p; return kCMIOHardwareUnsupportedOperationError; }

static CMIOHardwarePlugInInterface gVayuCMIOVTable = {
	._reserved                 = NULL,
	.QueryInterface            = vayu_cmio_query_interface,
	.AddRef                    = vayu_cmio_add_ref,
	.Release                   = vayu_cmio_release,
	.Initialize                = vayu_cmio_initialize,
	.InitializeWithObjectID    = vayu_cmio_init_with_id,
	.Teardown                  = vayu_cmio_teardown,
	.ObjectShow                = vayu_cmio_object_show,
	.ObjectHasProperty         = vayu_cmio_object_has_property,
	.ObjectIsPropertySettable  = vayu_cmio_object_is_settable,
	.ObjectGetPropertyDataSize = vayu_cmio_object_get_size,
	.ObjectGetPropertyData     = vayu_cmio_object_get_data,
	.ObjectSetPropertyData     = vayu_cmio_object_set_data,
	.DeviceSuspend             = vayu_cmio_device_suspend,
	.DeviceResume              = vayu_cmio_device_resume,
	.DeviceStartStream         = vayu_cmio_device_start_stream,
	.DeviceStopStream          = vayu_cmio_device_stop_stream,
	.DeviceProcessAVCCommand   = vayu_cmio_unsupported_avc,
	.DeviceProcessRS422Command = vayu_cmio_unsupported_rs422,
	.StreamCopyBufferQueue     = vayu_cmio_stream_copy_queue,
	.StreamDeckPlay            = vayu_cmio_deck_noop,
	.StreamDeckStop            = vayu_cmio_deck_noop,
	.StreamDeckJog             = vayu_cmio_deck_jog,
	.StreamDeckCueTo           = vayu_cmio_deck_cue,
};

/* Symbol entry point referenced by Info.plist CFPlugInFactories */
void *HakiosCameraCMIOFactory(CFAllocatorRef allocator, CFUUIDRef typeUUID);
void *
HakiosCameraCMIOFactory(CFAllocatorRef allocator, CFUUIDRef typeUUID)
{
	(void)allocator;
	if (typeUUID == NULL || !CFEqual(typeUUID, kCMIOHardwarePlugInTypeID)) {
		return NULL;
	}
	vayu_cmio_plugin_t *plug = (vayu_cmio_plugin_t *)calloc(1u, sizeof(*plug));
	if (plug == NULL) {
		return NULL;
	}
	plug->vtable = &gVayuCMIOVTable;
	plug->cam_fd = -1;
	plug->refcount = 1;
	pthread_mutex_init(&plug->lock, NULL);
	return plug;
}
#endif /* __APPLE__ */
