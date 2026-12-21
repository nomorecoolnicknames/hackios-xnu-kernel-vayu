/*
 * cam_flash_f43_logic.h: HakiOS F43-01 iOS 16.5 Camera [0.5x | 1x] DualWide Pill Fix,
 * Native PM8150L Flash/Torch Wiring, AVFlashlight/AVGestalt/FigCaptureSource Fix,
 * AE Dark-Frame Recovery, and NV12 -> RGB24 PPM Capture Helper.
 *
 * Pure C11, host-testable (zero Apple/iOS headers required).
 * Co-includable alongside cam_05x_ui_logic.h (F41-02) and cam_05x_f42_logic.h (F42-02).
 *
 * Strictly opt-in behind default-off (=0) boot arguments:
 *   vayu_cam_05x=1 + (vayu_cam_05x_f41=1 | vayu_cam_05x_f42=1):
 *     - Umbrella gate in Camera.app now activates when EITHER f41 platter OR f42 umbrella is set.
 *     - displayVideoZoomFactorMultiplier tracks vayu_f42_dualwide_mult_active (TRUE only when
 *       0.5 is actually returned; accepts D22 DualWide/DualCamera back aggregate devices).
 *     - defaultZoomFactor returns 2.0 ONLY when vayu_f42_dualwide_mult_active is TRUE (else 1.0),
 *       eliminating the rogue single "2x" display.
 *     - CAMZoomControl _setZoomFactors promotes cleanly to 2-stop {1.0, 2.0} / {0.5, 1.0}
 *       for the [0.5x | 1x] pill (gated on vayu_cam_05x_zoomctl=1 or vayu_cam_05x_f42=1).
 *   vayu_cam_flash=1 (default 0):
 *     - Native PM8150L still flash in camera_device.c (FlashMode 0=Off, 1=On, 2=Auto < 35.0 green),
 *       hardware-capped <= 500 ms via HAKIOS_TORCH_SYNC (ENOTTY-only write() fallback),
 *       instant flash-off + isp_mode_changed() after still dispatch or deadline expiry,
 *       unconditional torch-off & close in stream_stop_locked().
 *     - AVFlashlight hasFlashlight == YES when /dev/hakios-torch exists:
 *       MobileGestalt camera-flash (init.c via mgtool), AVGestalt AVGQHasFlashlight (inject_app.c),
 *       FigCaptureSourceBackings FlashAvailable/TorchAvailable + AVFlashlight hook (inject_media.c).
 */
#ifndef VAYU_CAM_FLASH_F43_LOGIC_H
#define VAYU_CAM_FLASH_F43_LOGIC_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- 0. Constants ------------------------------------------------------------------------ */

#define VAYU_F43_SENSOR_MACRO           0u
#define VAYU_F43_SENSOR_IMX582          1u
#define VAYU_F43_SENSOR_S5K3T2          2u
#define VAYU_F43_SENSOR_OV8856          3u

#define VAYU_F43_AVPOS_UNSPECIFIED      0L
#define VAYU_F43_AVPOS_BACK             1L
#define VAYU_F43_AVPOS_FRONT            2L

#define VAYU_F43_FLASH_MODE_OFF         0
#define VAYU_F43_FLASH_MODE_ON          1
#define VAYU_F43_FLASH_MODE_AUTO        2

#define VAYU_F43_FLASH_PERMILLE_DEFAULT 500u
#define VAYU_F43_FLASH_PERMILLE_MAX     1000u
#define VAYU_F43_FLASH_HOLD_CAP_MS      500u    /* hardware safety cap for still flash pulse */
#define VAYU_F43_FLASH_AUTO_GREEN_MAX   35.0    /* Auto flash triggers when green mean < 35.0 */

#define VAYU_F43_CHECK_TORCH_PERMILLE   600u    /* vayu_cam_check optical flash test level */
#define VAYU_F43_CHECK_TORCH_HOLD_MS    2500u   /* vayu_cam_check optical flash test lease */

#define VAYU_F43_PILL_STOPS_COUNT       2u
#define VAYU_F43_PILL_DEV_Z0            1.0
#define VAYU_F43_PILL_DEV_Z1            2.0
#define VAYU_F43_PILL_DISP_Z0           0.5
#define VAYU_F43_PILL_DISP_Z1           1.0

/* ---- 1. Token-boundary-safe boot-arg parser ---------------------------------------------- */

struct vayu_cam_f43_cfg {
	bool cam_flash;         /* vayu_cam_flash=1 (default 0) */
	bool cam_05x;           /* vayu_cam_05x=1 (default 0) */
	bool umbrella_f41;      /* vayu_cam_05x_f41=1 (default 0) */
	bool umbrella_f42;      /* vayu_cam_05x_f42=1 (default 0) */
	bool zoom_ctrl_hook;    /* vayu_cam_05x_zoomctl=1 or (cam_05x && umbrella_f42) */
};

static inline bool
vayu_f43_parse_arg_long(const char *args, const char *key, long *out)
{
	const char *p = args;
	size_t klen;

	if (args == NULL || key == NULL || out == NULL) {
		return false;
	}
	klen = strlen(key);
	if (klen == 0) {
		return false;
	}
	while ((p = strstr(p, key)) != NULL) {
		if (p == args || p[-1] == ' ' || p[-1] == '\t' || p[-1] == '\n' || p[-1] == '\r') {
			char *end = NULL;
			long v = strtol(p + klen, &end, 10);
			if (end != p + klen &&
			    (*end == '\0' || *end == ' ' || *end == '\t' || *end == '\n' || *end == '\r')) {
				*out = v;
				return true;
			}
		}
		p += klen;
	}
	return false;
}

static inline void
vayu_cam_f43_cfg_parse(const char *bootargs, struct vayu_cam_f43_cfg *cfg)
{
	long v = 0;

	if (cfg == NULL) {
		return;
	}
	memset(cfg, 0, sizeof(*cfg));
	if (bootargs == NULL) {
		return;
	}
	if (vayu_f43_parse_arg_long(bootargs, "vayu_cam_flash=", &v) && v != 0) {
		cfg->cam_flash = true;
	}
	if (vayu_f43_parse_arg_long(bootargs, "vayu_cam_05x=", &v) && v != 0) {
		cfg->cam_05x = true;
	}
	if (vayu_f43_parse_arg_long(bootargs, "vayu_cam_05x_f41=", &v) && v != 0) {
		cfg->umbrella_f41 = true;
	}
	if (vayu_f43_parse_arg_long(bootargs, "vayu_cam_05x_f42=", &v) && v != 0) {
		cfg->umbrella_f42 = true;
	}
	if (cfg->cam_05x && (cfg->umbrella_f41 || cfg->umbrella_f42)) {
		cfg->zoom_ctrl_hook = true;
	}
	if (vayu_f43_parse_arg_long(bootargs, "vayu_cam_05x_zoomctl=", &v)) {
		cfg->zoom_ctrl_hook = (v != 0);
	}
}

/* ---- 2. Bug 1: Camera.app [0.5x | 1x] DualWide Gate, Multiplier & 2-Stop Pill ------------ */

/*
 * Umbrella gate for inject_app.c:2762:
 * Activates F42 CameraUI hooks whenever (ui_platter_hook || umbrella_f42) && cam_05x.
 */
static inline bool
vayu_f43_should_install_05x_hooks(bool ui_platter_hook, bool umbrella_f42, bool cam_05x)
{
	return (ui_platter_hook || umbrella_f42) && cam_05x;
}

/*
 * Accepts DualWide back devices AND D22 aggregate DualCamera back devices when f42_enabled=true.
 * Strictly rejects Front camera (position == 2, built-in_video:1, or Front/TrueDepth deviceType).
 */
static inline bool
vayu_f43_is_dualwide_back_avdevice(const char *unique_id, const char *device_type,
    long position, bool f42_enabled)
{
	if (position == VAYU_F43_AVPOS_FRONT) {
		return false;
	}
	if (unique_id != NULL && strstr(unique_id, "built-in_video:1") != NULL) {
		return false;
	}
	if (device_type != NULL &&
	    (strstr(device_type, "Front") != NULL || strstr(device_type, "TrueDepth") != NULL)) {
		return false;
	}
	if (unique_id != NULL && strstr(unique_id, "built-in_video:6") != NULL) {
		return true;
	}
	if (device_type != NULL && strstr(device_type, "DualWide") != NULL) {
		return true;
	}
	if (f42_enabled) {
		if (device_type != NULL &&
		    (strstr(device_type, "DualCamera") != NULL || strstr(device_type, "TripleCamera") != NULL)) {
			return true;
		}
		if (position == VAYU_F43_AVPOS_BACK && unique_id != NULL &&
		    (strstr(unique_id, "built-in_video:2") != NULL ||
		     strstr(unique_id, "built-in_video:3") != NULL)) {
			return true;
		}
	}
	return false;
}

/*
 * Computes displayVideoZoomFactorMultiplier and updates *mult_active_out.
 * *mult_active_out is set TRUE if and only if 0.5 is actually returned for a DualWide/D22 back device.
 */
static inline double
vayu_f43_resolve_disp_mult(const char *unique_id, const char *device_type, long position,
    bool f42_enabled, double orig_mult, bool *mult_active_out, bool *overridden_out)
{
	bool matched = vayu_f43_is_dualwide_back_avdevice(unique_id, device_type, position, f42_enabled);
	double res = isfinite(orig_mult) && orig_mult > 0.0 ? orig_mult : 1.0;
	bool overridden = false;

	if (matched) {
		if (res > 0.75) {
			res = 0.5;
			overridden = true;
		}
		if (mult_active_out != NULL) {
			*mult_active_out = (res >= 0.45 && res <= 0.55);
		}
	}
	if (overridden_out != NULL) {
		*overridden_out = overridden;
	}
	return res;
}

/*
 * Resolves defaultZoomFactor for CAMCaptureCapabilities:
 * Returns 2.0 ONLY when dualwide_mult_active is TRUE (for back dualwide UI device + mode);
 * otherwise returns 1.0 (preventing rogue "2x" display when multiplier == 1.0).
 */
static inline double
vayu_f43_resolve_default_zoom(long mode, long device, bool dualwide_mult_active, double orig_zoom)
{
	bool is_dw_dev = (device == 0L || device == 6L); /* BACK_AUTO or BACK_WIDEDUAL */
	bool is_dw_mode = (mode == 0L || mode == 1L || mode == 4L || mode == 5L); /* PHOTO/VIDEO/SQUARE/TIMELAPSE */

	if (!is_dw_dev || !is_dw_mode) {
		return (isfinite(orig_zoom) && orig_zoom > 0.0) ? orig_zoom : 1.0;
	}
	if (dualwide_mult_active) {
		return 2.0;
	}
	return 1.0;
}

/*
 * Clean 2-stop [0.5x | 1x] pill promotion policy for CAMZoomControl
 * _setZoomFactors:displayZoomFactors:zoomFactor:animated:.
 * Never promotes Front camera or when zoomctl_gate is false.
 * Returns true if the caller should replace zoomFactors/displayZoomFactors with the 2-stop arrays.
 */
struct vayu_f43_pill_stops {
	double dev_z[2];
	double disp_z[2];
	double cur_z;
	bool   promoted;
};

static inline bool
vayu_f43_promote_pill_2stop(bool zoomctl_gate, bool is_front, unsigned long orig_cnt,
    double orig_first_disp, double orig_cur_z, struct vayu_f43_pill_stops *out)
{
	if (out == NULL) {
		return false;
	}
	out->dev_z[0] = VAYU_F43_PILL_DEV_Z0;
	out->dev_z[1] = VAYU_F43_PILL_DEV_Z1;
	out->disp_z[0] = VAYU_F43_PILL_DISP_Z0;
	out->disp_z[1] = VAYU_F43_PILL_DISP_Z1;
	out->cur_z = (isfinite(orig_cur_z) && orig_cur_z > 0.0) ? orig_cur_z : 1.0;
	out->promoted = false;

	if (!zoomctl_gate || is_front) {
		return false;
	}
	/* Already a clean 2-stop [0.5x | 1x] pill */
	if (orig_cnt == 2UL && isfinite(orig_first_disp) && orig_first_disp >= 0.45 && orig_first_disp <= 0.60) {
		return false;
	}
	/* Promote single-stop [1x], D22 [1x | 2x], or 3-stop [0.5x | 1x | 5x] -> clean 2-stop [0.5x | 1x] */
	if (!isfinite(orig_cur_z) || orig_cur_z <= 1.05) {
		out->cur_z = VAYU_F43_PILL_DEV_Z1; /* 2.0 device == 1.0x display */
	} else if (orig_cur_z > 10.0) {
		out->cur_z = 10.0;
	}
	out->promoted = true;
	return true;
}

/* ---- 3. Bug 2: Native PM8150L Flash/Torch Policy & AVFlashlight / AVGestalt Matching ----- */

static inline bool
vayu_f43_is_rear_sensor(uint32_t sensor)
{
	return sensor == VAYU_F43_SENSOR_IMX582 || sensor == VAYU_F43_SENSOR_OV8856;
}

static inline int
vayu_f43_clamp_flash_mode(int mode)
{
	if (mode < VAYU_F43_FLASH_MODE_OFF) return VAYU_F43_FLASH_MODE_OFF;
	if (mode > VAYU_F43_FLASH_MODE_AUTO) return VAYU_F43_FLASH_MODE_AUTO;
	return mode;
}

static inline uint32_t
vayu_f43_clamp_flash_permille(uint32_t permille)
{
	return permille > VAYU_F43_FLASH_PERMILLE_MAX ? VAYU_F43_FLASH_PERMILLE_MAX : permille;
}

static inline uint32_t
vayu_f43_clamp_flash_hold_ms(uint32_t hold_ms)
{
	return hold_ms > VAYU_F43_FLASH_HOLD_CAP_MS ? VAYU_F43_FLASH_HOLD_CAP_MS : hold_ms;
}

/*
 * Decides whether StillImageCaptureNow should pulse the PM8150L flash LED.
 * Strict opt-in (cam_flash_enabled), rear sensors ONLY (1=IMX582, 3=OV8856):
 *   - flash_mode == 1 (On)   -> true
 *   - flash_mode == 2 (Auto) -> true iff isfinite(last_green_mean) && last_green_mean < 35.0
 *   - flash_mode == 0 (Off)  -> false
 */
static inline bool
vayu_f43_should_fire_flash(bool cam_flash_enabled, uint32_t sensor, int flash_mode, double last_green_mean)
{
	if (!cam_flash_enabled || !vayu_f43_is_rear_sensor(sensor)) {
		return false;
	}
	if (flash_mode == VAYU_F43_FLASH_MODE_ON) {
		return true;
	}
	if (flash_mode == VAYU_F43_FLASH_MODE_AUTO) {
		return isfinite(last_green_mean) && last_green_mean < VAYU_F43_FLASH_AUTO_GREEN_MAX;
	}
	return false;
}

static inline bool
vayu_f43_flash_deadline_expired(bool flash_active, uint64_t now_ms, uint64_t flash_off_at)
{
	return flash_active && flash_off_at != 0ULL && now_ms >= flash_off_at;
}

static inline bool
vayu_f43_stream_stop_needs_torch_off(uint32_t torch_level, bool flash_active)
{
	return torch_level != 0u || flash_active;
}

/*
 * Matches AVGestalt / MobileGestalt flashlight capability keys.
 * Returns true if key is a flashlight/camera-flash capability query, setting *out_val = torch_present.
 */
static inline bool
vayu_f43_avgq_match_flash_bool_cstr(const char *key, bool torch_present, bool *out_val)
{
	if (key == NULL || key[0] == '\0') {
		return false;
	}
	if (strcmp(key, "AVGQHasFlashlight") == 0 ||
	    strcmp(key, "HasFlashlight") == 0 ||
	    strcmp(key, "camera-flash") == 0 ||
	    strcmp(key, "FlashlightCapability") == 0 ||
	    strcmp(key, "AVGQRearFacingCameraFlashCapability") == 0 ||
	    strcmp(key, "RearFacingCameraFlashCapability") == 0 ||
	    strstr(key, "HasFlashlight") != NULL ||
	    strstr(key, "RearFacingCameraFlashCapability") != NULL) {
		if (out_val != NULL) {
			*out_val = torch_present;
		}
		return true;
	}
	return false;
}

/*
 * Identifies rear FigCaptureSourceBackings entries for FlashAvailable/TorchAvailable patching.
 * Never matches Front camera (position == 2 or built-in_video:1).
 */
static inline bool
vayu_f43_is_rear_fcs_source(const char *unique_id, int position)
{
	if (position == 2) {
		return false;
	}
	if (unique_id != NULL && strstr(unique_id, "built-in_video:1") != NULL) {
		return false;
	}
	if (position == 1) {
		return true;
	}
	if (unique_id != NULL &&
	    (strstr(unique_id, "built-in_video:0") != NULL ||
	     strstr(unique_id, "built-in_video:2") != NULL ||
	     strstr(unique_id, "built-in_video:5") != NULL ||
	     strstr(unique_id, "built-in_video:6") != NULL)) {
		return true;
	}
	return false;
}

/* ---- 4. Bug 3: AE Dark-Frame Recovery (camera_isp.c:740-741) ----------------------------- */

/*
 * Replaces catastrophic `if (!(want > 0)) want = 4;` collapse with `(double)fast`.
 */
static inline double
vayu_f43_ae_sanitize_want(double want, uint32_t fast)
{
	if (!isfinite(want) || want <= 0.0) {
		return (double)fast;
	}
	if (want > 4e9) {
		return 4e9;
	}
	return want;
}

/* ---- 5. Bug 4: NV12 (full-range BT.601 420f) -> RGB24 + Binary PPM (P6) Writer ----------- */

static inline uint8_t
vayu_f43_clamp_u8(int v)
{
	if (v < 0) return 0u;
	if (v > 255) return 255u;
	return (uint8_t)v;
}

/*
 * Converts full-range BT.601 NV12 (Y plane w*h, interleaved CbCr plane w*(h/2)) to packed RGB24.
 * rgb_out must hold at least (size_t)width * height * 3 bytes.
 */
static inline bool
vayu_f43_nv12_to_rgb24(const uint8_t *y_plane, size_t y_stride,
    const uint8_t *uv_plane, size_t uv_stride,
    uint32_t width, uint32_t height, uint8_t *rgb_out, size_t rgb_cap)
{
	if (y_plane == NULL || uv_plane == NULL || rgb_out == NULL ||
	    width == 0u || height == 0u || (width & 1u) != 0u || (height & 1u) != 0u ||
	    y_stride < width || uv_stride < width) {
		return false;
	}
	size_t pixels = (size_t)width * (size_t)height;
	if (pixels / width != height || pixels > SIZE_MAX / 3u || rgb_cap < pixels * 3u) {
		return false;
	}
	for (uint32_t row = 0; row < height; row++) {
		const uint8_t *yrow = y_plane + (size_t)row * y_stride;
		const uint8_t *uvrow = uv_plane + (size_t)(row >> 1) * uv_stride;
		uint8_t *dst = rgb_out + (size_t)row * (size_t)width * 3u;
		for (uint32_t col = 0; col < width; col++) {
			int Y  = (int)yrow[col];
			int Cb = (int)uvrow[col & ~1u] - 128;
			int Cr = (int)uvrow[(col & ~1u) + 1u] - 128;
			int R  = Y + ((359 * Cr + 128) >> 8);
			int G  = Y - ((88 * Cb + 183 * Cr + 128) >> 8);
			int B  = Y + ((454 * Cb + 128) >> 8);
			dst[0] = vayu_f43_clamp_u8(R);
			dst[1] = vayu_f43_clamp_u8(G);
			dst[2] = vayu_f43_clamp_u8(B);
			dst += 3;
		}
	}
	return true;
}

/*
 * Writes a binary RGB24 PPM (P6) file from NV12 planes.
 * Returns total bytes written on success, or 0 on error.
 */
static inline size_t
vayu_f43_write_nv12_ppm(const char *path, const uint8_t *y_plane, size_t y_stride,
    const uint8_t *uv_plane, size_t uv_stride, uint32_t width, uint32_t height)
{
	if (path == NULL || path[0] == '\0' || width == 0u || height == 0u ||
	    (width & 1u) != 0u || (height & 1u) != 0u) {
		return 0u;
	}
	size_t pixels = (size_t)width * (size_t)height;
	if (pixels / width != height || pixels > SIZE_MAX / 3u) {
		return 0u;
	}
	size_t rgb_bytes = pixels * 3u;
	uint8_t *rgb = (uint8_t *)malloc(rgb_bytes);
	if (rgb == NULL) {
		return 0u;
	}
	if (!vayu_f43_nv12_to_rgb24(y_plane, y_stride, uv_plane, uv_stride, width, height, rgb, rgb_bytes)) {
		free(rgb);
		return 0u;
	}
	FILE *fp = fopen(path, "wb");
	if (fp == NULL) {
		free(rgb);
		return 0u;
	}
	char hdr[64];
	int hlen = snprintf(hdr, sizeof(hdr), "P6\n%u %u\n255\n", width, height);
	size_t written = 0u;
	if (hlen > 0 && (size_t)hlen < sizeof(hdr) &&
	    fwrite(hdr, 1u, (size_t)hlen, fp) == (size_t)hlen &&
	    fwrite(rgb, 1u, rgb_bytes, fp) == rgb_bytes) {
		written = (size_t)hlen + rgb_bytes;
	}
	if (fclose(fp) != 0) {
		written = 0u;
	}
	free(rgb);
	return written;
}

#endif /* VAYU_CAM_FLASH_F43_LOGIC_H */
