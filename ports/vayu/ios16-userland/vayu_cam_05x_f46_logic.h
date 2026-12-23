/*
 * vayu_cam_05x_f46_logic.h: HakiOS F46-09 iOS 16.5 (20F66) Camera.app [0.5x | 1x]
 * DualWide Zoom Pill & Physical Sensor-Switching Logic for POCO X3 Pro (vayu, SM8150).
 *
 * Pure freestanding C11 header (zero Apple/iOS/libc-IO headers required; compiles cleanly
 * under `-std=c11 -ffreestanding -Wall -Wextra -Werror -Wshadow -Wconversion` and is
 * co-includable alongside cam_05x_ui_logic.h, cam_05x_f42_logic.h, cam_flash_f43_logic.h).
 *
 * Hardware sensors on vayu (SM8150):
 *   Logical Role Index   Kernel /dev/hakios-camera ID   Physical Sensor      Role
 *   ------------------   ----------------------------   ---------------      ------------------
 *   0 (WIDE)             1 (VAYU_F46_HW_IMX582)         Sony IMX582          Rear Wide 1x
 *   1 (ULTRAWIDE)        3 (VAYU_F46_HW_OV8856)         OmniVision OV8856    Rear UltraWide 0.5x
 *   2 (FRONT)            2 (VAYU_F46_HW_S5K3T2)         Samsung S5K3T2       Front Selfie
 *
 * Forensic iOS 16.5 (20F66) CameraUI invariants (verified by ARM64 disassembly):
 *   - -[CAMZoomControl configureForContinuousZoomWithZoomFactor:zoomPoints:animated:]
 *     (0x1cdcc623c): requires zoomPoints.count >= 3 to select controlMode == 0 (Continuous,
 *     platter ENABLED). count == 2 forces controlMode == 2 (SingleCamera), which causes
 *     _isButtonPlatterSupportedForConfiguration (0x1cdcc9fd8: cmp mode, #1; b.hi NO) to
 *     HIDE the platter!
 *   - -[CAMZoomControl _numberOfZoomPlatterButtonsForZoomFactorCount:] (0x1cdcca068):
 *     in controlMode == 0, buttonCount = count - 1. For 3 zoom points:
 *       Photo/Square:    zoomFactors = {1.0, 2.0, 10.0}, display = {0.5, 1.0, 5.0} -> 2 pills [0.5 | 1x]
 *       Video/Timelapse: zoomFactors = {1.0, 2.0,  6.0}, display = {0.5, 1.0, 3.0} -> 2 pills [0.5 | 1x]
 *   - Default launch zoom is 1x Wide (IMX582): logical zoom = 2.0, displayZoom = 1.0x
 *     (displayVideoZoomFactorMultiplier = 0.5, switchOver = @[@2]).
 *   - Sensor switching threshold: logical zoom < 1.95 -> OV8856 (0.5x), >= 1.95 -> IMX582 (1x).
 *   - Capability flags: DualWide = YES, UltraWide = YES, Telephoto = NO,
 *     DualCamera (Wide+Tele) = NO, TripleCamera = NO, ZoomPlatter = YES, ZoomDialStyle = 1.
 *   - Strictly opt-in (default OFF when vayu_cam_05x=0); supports Seatbelt EPERM fallback
 *     by inspecting CMCapture.framework/D22/AVCaptureSession.plist (bind-mounted by init.c
 *     ONLY when vayu_cam_05x != 0) for the DualWide "built-in_video:6" device marker.
 */
#ifndef VAYU_CAM_05X_F46_LOGIC_H
#define VAYU_CAM_05X_F46_LOGIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- 0. Constants ------------------------------------------------------------------------ */

/* Logical sensor role indices (0=IMX582 1x, 1=OV8856 0.5x, 2=S5K3T2 Front) */
#define VAYU_F46_ROLE_WIDE              0u
#define VAYU_F46_ROLE_ULTRAWIDE         1u
#define VAYU_F46_ROLE_FRONT             2u

/* Kernel /dev/hakios-camera & camera_device.c hardware sensor IDs */
#define VAYU_F46_HW_IMX582              1u  /* Rear Wide 1x */
#define VAYU_F46_HW_S5K3T2              2u  /* Front Selfie */
#define VAYU_F46_HW_OV8856              3u  /* Rear UltraWide 0.5x */

/* DualWide zoom geometry */
#define VAYU_F46_MIN_LOGICAL_ZOOM       1.0     /* 0.5x UltraWide (OV8856) */
#define VAYU_F46_SWITCHOVER_ZOOM        2.0     /* 1.0x Wide (IMX582), @[@2] */
#define VAYU_F46_SWITCHOVER_INT         2
#define VAYU_F46_SWITCH_THRESHOLD       1.95    /* < 1.95 -> OV8856 (0.5x); >= 1.95 -> IMX582 (1x) */
#define VAYU_F46_DISPLAY_MULTIPLIER     0.5     /* displayZoom = logicalZoom * 0.5 */
#define VAYU_F46_LAUNCH_LOGICAL_ZOOM    2.0     /* Launch default: 1x Wide (IMX582) */
#define VAYU_F46_LAUNCH_DISPLAY_ZOOM    1.0
#define VAYU_F46_MAX_ZOOM_PHOTO         10.0    /* 5.0x display max */
#define VAYU_F46_MAX_ZOOM_VIDEO         6.0     /* 3.0x display max */
#define VAYU_F46_MAX_ZOOM_UW            2.0     /* 1.0x display max on standalone UW */

/* CameraUI CAMCaptureDevice enum (20F66 @ 0x1da772450) */
#define VAYU_F46_UI_DEV_BACK_AUTO       0L
#define VAYU_F46_UI_DEV_FRONT_AUTO      1L
#define VAYU_F46_UI_DEV_BACK_WIDE       2L
#define VAYU_F46_UI_DEV_BACK_TELEPHOTO  3L
#define VAYU_F46_UI_DEV_BACK_DUAL       4L
#define VAYU_F46_UI_DEV_BACK_SUPERWIDE  5L
#define VAYU_F46_UI_DEV_BACK_WIDEDUAL   6L
#define VAYU_F46_UI_DEV_BACK_TRIPLE     7L
#define VAYU_F46_UI_DEV_FRONT_WIDE      8L
#define VAYU_F46_UI_DEV_FRONT_PEARL     9L
#define VAYU_F46_UI_DEV_FRONT_SUPERWIDE 10L

/* CameraUI CAMCaptureMode enum (20F66) */
#define VAYU_F46_UI_MODE_PHOTO          0L
#define VAYU_F46_UI_MODE_VIDEO          1L
#define VAYU_F46_UI_MODE_SLOMO          2L
#define VAYU_F46_UI_MODE_PANO           3L
#define VAYU_F46_UI_MODE_SQUARE         4L
#define VAYU_F46_UI_MODE_TIMELAPSE      5L
#define VAYU_F46_UI_MODE_PORTRAIT       6L
#define VAYU_F46_UI_MODE_CINEMATIC      7L

/* CameraUI CAMCaptureDevicePosition (Back=0, Front=1) vs AVCaptureDevicePosition (Back=1, Front=2) */
#define VAYU_F46_CAMPOS_BACK            0L
#define VAYU_F46_CAMPOS_FRONT           1L
#define VAYU_F46_AVPOS_UNSPECIFIED      0L
#define VAYU_F46_AVPOS_BACK             1L
#define VAYU_F46_AVPOS_FRONT            2L

/* CAMZoomControlMode (20F66 @ 0x1cdcc6268 / 0x1cdcca008) */
#define VAYU_F46_ZC_MODE_CONTINUOUS     0L  /* Platter ENABLED (requires >= 3 zoomPoints) */
#define VAYU_F46_ZC_MODE_SELECTION      1L  /* Platter ENABLED (selection-only) */
#define VAYU_F46_ZC_MODE_SINGLE_CAMERA  2L  /* Platter DISABLED (2 zoomPoints -> single button!) */
#define VAYU_F46_ZC_MODE_TOGGLE_ONLY    3L  /* Platter DISABLED */

/* FigCaptureSource DeviceType enum */
#define VAYU_F46_FCS_DEVTYPE_WIDE       2
#define VAYU_F46_FCS_DEVTYPE_TELE       3
#define VAYU_F46_FCS_DEVTYPE_DUAL       4
#define VAYU_F46_FCS_DEVTYPE_ULTRAWIDE  7
#define VAYU_F46_FCS_DEVTYPE_DUAL_WIDE  8

/* CMCapture D22 plist path (bind-mounted by init.c ONLY when vayu_cam_05x != 0) */
#define VAYU_F46_CMCAPTURE_D22_PLIST \
	"/System/Library/PrivateFrameworks/CMCapture.framework/D22/AVCaptureSession.plist"

/* ---- 1. Freestanding helpers (zero libc dependencies) ------------------------------------ */

static inline bool
vayu_f46_is_finite(double x)
{
	/* IEEE-754 double: NaN/Inf have all 11 exponent bits set (0x7FF) */
	union { double d; uint64_t u; } v;
	v.d = x;
	return ((v.u >> 52) & 0x7FFULL) != 0x7FFULL;
}

static inline size_t
vayu_f46_strlen(const char *s)
{
	size_t n = 0u;
	if (s == NULL) return 0u;
	while (s[n] != '\0') n++;
	return n;
}

static inline bool
vayu_f46_streq(const char *a, const char *b)
{
	if (a == NULL || b == NULL) return false;
	while (*a != '\0' && *b != '\0') {
		if (*a != *b) return false;
		a++;
		b++;
	}
	return *a == '\0' && *b == '\0';
}

static inline bool
vayu_f46_mem_contains(const uint8_t *hay, size_t hay_len, const char *needle)
{
	size_t nlen = vayu_f46_strlen(needle);
	if (hay == NULL || needle == NULL || nlen == 0u || hay_len < nlen) {
		return false;
	}
	for (size_t i = 0u; i + nlen <= hay_len; i++) {
		size_t j = 0u;
		while (j < nlen && hay[i + j] == (uint8_t)needle[j]) {
			j++;
		}
		if (j == nlen) {
			return true;
		}
	}
	return false;
}

static inline bool
vayu_f46_cstr_contains(const char *hay, const char *needle)
{
	if (hay == NULL || needle == NULL) return false;
	return vayu_f46_mem_contains((const uint8_t *)hay, vayu_f46_strlen(hay), needle);
}

static inline bool
vayu_f46_is_space(char c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/* Token-boundary-safe boot-arg integer parser (last occurrence wins, matching XNU PE_parse_boot_argn) */
static inline bool
vayu_f46_parse_arg_long(const char *args, const char *key, long *out)
{
	size_t klen = vayu_f46_strlen(key);
	size_t alen = vayu_f46_strlen(args);
	bool found = false;
	long last_val = 0L;

	if (args == NULL || key == NULL || out == NULL || klen == 0u || alen < klen) {
		return false;
	}
	for (size_t i = 0u; i + klen <= alen; i++) {
		if (i > 0u && !vayu_f46_is_space(args[i - 1u])) {
			continue;
		}
		bool match = true;
		for (size_t j = 0u; j < klen; j++) {
			if (args[i + j] != key[j]) {
				match = false;
				break;
			}
		}
		if (!match) {
			continue;
		}
		size_t pos = i + klen;
		bool neg = false;
		if (pos < alen && args[pos] == '-') {
			neg = true;
			pos++;
		}
		if (pos >= alen || args[pos] < '0' || args[pos] > '9') {
			continue;
		}
		long val = 0L;
		while (pos < alen && args[pos] >= '0' && args[pos] <= '9') {
			long digit = (long)(args[pos] - '0');
			if (val <= 100000000L) {
				val = val * 10L + digit;
			}
			pos++;
		}
		if (pos < alen && !vayu_f46_is_space(args[pos])) {
			continue;
		}
		last_val = neg ? -val : val;
		found = true;
	}
	if (found) {
		*out = last_val;
	}
	return found;
}

/* ---- 2. Opt-in boot-arg + Seatbelt EPERM fallback configuration -------------------------- */

struct vayu_cam_05x_f46_cfg {
	bool enabled;           /* Master opt-in: true iff vayu_cam_05x=1 (+ f46/f42/f41 or EPERM plist match) */
	bool cam_05x;           /* vayu_cam_05x=1 */
	bool umbrella_f46;      /* vayu_cam_05x_f46=1 (or inferred from vayu_cam_05x_f42=1 / f41=1) */
	bool from_eperm_plist;  /* True if activated via Seatbelt EPERM AVCaptureSession.plist DualWide check */
	bool force_off;         /* Explicit vayu_cam_05x_f46=0 or vayu_cam_05x=0 */
};

/*
 * Opt-in-safe detector for Seatbelt EPERM fallback:
 * init.c:321-325 bind-mounts /etc/cmcapture-d22-05x over CMCapture.framework/D22 ONLY when
 * boot_number("vayu_cam_05x", 0) != 0. Stock Apple iPhone10,3 (D22) AVCaptureSession.plist
 * NEVER contains "built-in_video:6" or "Back Dual Wide Camera".
 */
static inline bool
vayu_f46_plist_has_dualwide_marker(const uint8_t *plist_bytes, size_t plist_len)
{
	if (plist_bytes == NULL || plist_len < 32u) {
		return false;
	}
	return vayu_f46_mem_contains(plist_bytes, plist_len, "built-in_video:6") &&
	       vayu_f46_mem_contains(plist_bytes, plist_len, "Back Dual Wide Camera");
}

static inline void
vayu_cam_05x_f46_cfg_resolve(const char *bootargs, bool sysctl_eperm,
    const uint8_t *d22_plist_bytes, size_t d22_plist_len,
    struct vayu_cam_05x_f46_cfg *out)
{
	long v = 0L;
	bool has_f41 = false, has_f42 = false, has_f46 = false;
	bool explicit_f46_off = false;

	if (out == NULL) return;
	out->enabled = false;
	out->cam_05x = false;
	out->umbrella_f46 = false;
	out->from_eperm_plist = false;
	out->force_off = false;

	if (bootargs != NULL && bootargs[0] != '\0') {
		if (vayu_f46_parse_arg_long(bootargs, "vayu_cam_05x=", &v)) {
			out->cam_05x = (v != 0L);
			if (v == 0L) out->force_off = true;
		}
		if (vayu_f46_parse_arg_long(bootargs, "vayu_cam_05x_f41=", &v) && v != 0L) {
			has_f41 = true;
		}
		if (vayu_f46_parse_arg_long(bootargs, "vayu_cam_05x_f42=", &v) && v != 0L) {
			has_f42 = true;
		}
		if (vayu_f46_parse_arg_long(bootargs, "vayu_cam_05x_f46=", &v)) {
			if (v != 0L) {
				has_f46 = true;
			} else {
				explicit_f46_off = true;
				out->force_off = true;
			}
		}
		if (out->cam_05x && !explicit_f46_off && (has_f46 || has_f42 || has_f41)) {
			out->umbrella_f46 = true;
			out->enabled = true;
		}
		return;
	}

	/* Seatbelt EPERM fallback: strictly opt-in via init.c's vayu_cam_05x=1 bind-mounted plist */
	if (sysctl_eperm && vayu_f46_plist_has_dualwide_marker(d22_plist_bytes, d22_plist_len)) {
		out->cam_05x = true;
		out->umbrella_f46 = true;
		out->from_eperm_plist = true;
		out->enabled = true;
	}
}

/* ---- 3. Capability flags (DualWide=YES, UltraWide=YES, Telephoto=NO) --------------------- */

struct vayu_f46_capabilities {
	bool dual_wide;          /* YES: Back DualWideCamera (UltraWide + Wide) */
	bool ultra_wide;         /* YES: Back UltraWideCamera (OV8856 0.5x) */
	bool telephoto;          /* NO:  vayu has NO telephoto lens (must NEVER draw 1x|2x!) */
	bool dual_tele;          /* NO:  D22 iPhone X Wide+Tele DualCamera disabled */
	bool triple_camera;      /* NO:  No 3-rear-camera array */
	bool zoom_platter;       /* YES: CAMZoomButtonPlatter allocated in initWithLayoutStyle: */
	long zoom_dial_style;    /* 1:   iPhone 11+ DualWide platter dial */
	double switchover_zoom;  /* 2.0: @[@2] */
	double display_mult;     /* 0.5: displayZoom = logicalZoom * 0.5 */
	double launch_zoom;      /* 2.0: launches at 1x Wide (IMX582), NOT 0.5x */
	double max_zoom_photo;   /* 10.0 (5.0x display) */
	double max_zoom_video;   /* 6.0  (3.0x display) */
};

static inline struct vayu_f46_capabilities
vayu_f46_get_capabilities(void)
{
	struct vayu_f46_capabilities c;
	c.dual_wide = true;
	c.ultra_wide = true;
	c.telephoto = false;
	c.dual_tele = false;
	c.triple_camera = false;
	c.zoom_platter = true;
	c.zoom_dial_style = 1L;
	c.switchover_zoom = VAYU_F46_SWITCHOVER_ZOOM;
	c.display_mult = VAYU_F46_DISPLAY_MULTIPLIER;
	c.launch_zoom = VAYU_F46_LAUNCH_LOGICAL_ZOOM;
	c.max_zoom_photo = VAYU_F46_MAX_ZOOM_PHOTO;
	c.max_zoom_video = VAYU_F46_MAX_ZOOM_VIDEO;
	return c;
}

/* Mirrors -[CAMCaptureCapabilities isCameraSupportedForDevice:] (20F66 @ 0x1cdc41a14) */
static inline bool
vayu_f46_is_camera_supported_for_device(long device)
{
	switch (device) {
	case VAYU_F46_UI_DEV_BACK_AUTO:
	case VAYU_F46_UI_DEV_BACK_WIDE:
	case VAYU_F46_UI_DEV_BACK_SUPERWIDE:
	case VAYU_F46_UI_DEV_BACK_WIDEDUAL:
	case VAYU_F46_UI_DEV_FRONT_AUTO:
	case VAYU_F46_UI_DEV_FRONT_WIDE:
		return true;
	case VAYU_F46_UI_DEV_BACK_TELEPHOTO:
	case VAYU_F46_UI_DEV_BACK_DUAL:
	case VAYU_F46_UI_DEV_BACK_TRIPLE:
	case VAYU_F46_UI_DEV_FRONT_PEARL:
	case VAYU_F46_UI_DEV_FRONT_SUPERWIDE:
	default:
		return false;
	}
}

static inline bool
vayu_f46_is_front_ui_device(long device)
{
	return device == VAYU_F46_UI_DEV_FRONT_AUTO ||
	       device == VAYU_F46_UI_DEV_FRONT_WIDE ||
	       device == VAYU_F46_UI_DEV_FRONT_PEARL ||
	       device == VAYU_F46_UI_DEV_FRONT_SUPERWIDE;
}

static inline bool
vayu_f46_is_dualwide_ui_mode(long mode)
{
	return mode == VAYU_F46_UI_MODE_PHOTO ||
	       mode == VAYU_F46_UI_MODE_VIDEO ||
	       mode == VAYU_F46_UI_MODE_SQUARE ||
	       mode == VAYU_F46_UI_MODE_TIMELAPSE;
}

static inline bool
vayu_f46_is_back_dualwide_target(long mode, long device)
{
	if (!vayu_f46_is_dualwide_ui_mode(mode) || vayu_f46_is_front_ui_device(device)) {
		return false;
	}
	return device == VAYU_F46_UI_DEV_BACK_AUTO ||
	       device == VAYU_F46_UI_DEV_BACK_WIDE ||
	       device == VAYU_F46_UI_DEV_BACK_DUAL ||
	       device == VAYU_F46_UI_DEV_BACK_WIDEDUAL;
}

static inline double
vayu_f46_max_zoom_for_mode_device(long mode, long device)
{
	if (vayu_f46_is_front_ui_device(device) || mode == VAYU_F46_UI_MODE_PANO ||
	    mode == VAYU_F46_UI_MODE_PORTRAIT) {
		return 1.0;
	}
	if (device == VAYU_F46_UI_DEV_BACK_SUPERWIDE) {
		return VAYU_F46_MAX_ZOOM_UW;
	}
	if (mode == VAYU_F46_UI_MODE_VIDEO || mode == VAYU_F46_UI_MODE_SLOMO ||
	    mode == VAYU_F46_UI_MODE_TIMELAPSE) {
		return VAYU_F46_MAX_ZOOM_VIDEO;
	}
	return VAYU_F46_MAX_ZOOM_PHOTO;
}

static inline bool
vayu_f46_is_zoom_allowed(long mode, long device)
{
	return vayu_f46_max_zoom_for_mode_device(mode, device) > 1.0;
}

static inline double
vayu_f46_default_zoom_for_mode_device(long mode, long device)
{
	if (vayu_f46_is_back_dualwide_target(mode, device)) {
		return VAYU_F46_LAUNCH_LOGICAL_ZOOM; /* 2.0 logical == 1.0x Wide (IMX582) */
	}
	return 1.0;
}

/* ---- 4. AVGestalt float & bool query matcher --------------------------------------------- */

static inline bool
vayu_f46_avgq_match_bool(const char *key, bool *out_val)
{
	if (key == NULL || key[0] == '\0') return false;
	if (vayu_f46_streq(key, "AVGQDeviceHasAggregateCamera") ||
	    vayu_f46_streq(key, "DeviceHasAggregateCamera") ||
	    vayu_f46_cstr_contains(key, "HasAggregateCamera")) {
		if (out_val) *out_val = true;
		return true;
	}
	if (vayu_f46_streq(key, "AVGQRearFacingCameraSuperWideCameraCapability") ||
	    vayu_f46_streq(key, "RearFacingCameraSuperWideCameraCapability") ||
	    vayu_f46_cstr_contains(key, "SuperWideCameraCapability")) {
		if (out_val) *out_val = true;
		return true;
	}
	if (vayu_f46_streq(key, "AVGQRearFacingTelephotoCameraCapability") ||
	    vayu_f46_streq(key, "RearFacingTelephotoCameraCapability") ||
	    vayu_f46_cstr_contains(key, "TelephotoCameraCapability")) {
		if (out_val) *out_val = false;
		return true;
	}
	return false;
}

static inline bool
vayu_f46_avgq_match_float(const char *key, float *out_val)
{
	if (key == NULL || key[0] == '\0') return false;
	if (vayu_f46_streq(key, "AVGQSuperWideCameraToWideCameraRelativeZoomFactor") ||
	    vayu_f46_cstr_contains(key, "SuperWideCameraToWideCameraRelativeZoomFactor")) {
		if (out_val) *out_val = (float)VAYU_F46_SWITCHOVER_ZOOM;
		return true;
	}
	if (vayu_f46_streq(key, "AVGQAggregateDevicePhotoZoomFactor") ||
	    vayu_f46_cstr_contains(key, "AggregateDevicePhotoZoomFactor")) {
		if (out_val) *out_val = (float)VAYU_F46_MAX_ZOOM_PHOTO;
		return true;
	}
	if (vayu_f46_streq(key, "AVGQAggregateDeviceVideoZoomFactor") ||
	    vayu_f46_cstr_contains(key, "AggregateDeviceVideoZoomFactor")) {
		if (out_val) *out_val = (float)VAYU_F46_MAX_ZOOM_VIDEO;
		return true;
	}
	return false;
}

/* ---- 5. Exact 3-Point DualWide Zoom Platter Plan (CameraUI 20F66 verified) --------------- */

struct vayu_f46_platter_plan {
	unsigned point_count;        /* Always 3 for DualWide Continuous platter (NEVER 2!) */
	double   zoom_factors[3];    /* { 1.0, 2.0, max_zoom } */
	double   display_factors[3]; /* { 0.5, 1.0, max_zoom * 0.5 } */
	long     control_mode;       /* VAYU_F46_ZC_MODE_CONTINUOUS (0) */
	unsigned platter_buttons;    /* 3 - 1 = 2 buttons ("0.5" and "1x") */
	double   initial_zoom;       /* 2.0 logical -> 1.0x display (Wide IMX582) */
	const char *pill_labels[2];  /* { "0.5x", "1x" } */
};

/*
 * Computes the exact iOS 16.5 CameraUI 3-point DualWide Continuous Zoom configuration.
 * Matches:
 *   +[CAMZoomControlUtilities shouldApplyContinuousZoomForMode:...] (0x1cdcaa0b4..0x1cdcaa17c)
 *   -[CAMZoomControl configureForContinuousZoomWithZoomFactor:zoomPoints:animated:] (0x1cdcc6268)
 *   -[CAMZoomControl _numberOfZoomPlatterButtonsForZoomFactorCount:] (0x1cdcca068)
 */
static inline bool
vayu_f46_build_platter_plan(long mode, long device, struct vayu_f46_platter_plan *out)
{
	if (out == NULL) return false;
	out->point_count = 0u;
	out->control_mode = VAYU_F46_ZC_MODE_SINGLE_CAMERA;
	out->platter_buttons = 0u;
	out->initial_zoom = 1.0;
	out->pill_labels[0] = "";
	out->pill_labels[1] = "";

	if (!vayu_f46_is_back_dualwide_target(mode, device)) {
		return false;
	}
	double zmax = vayu_f46_max_zoom_for_mode_device(mode, device);
	if (zmax < 4.0) zmax = VAYU_F46_MAX_ZOOM_PHOTO;

	out->point_count = 3u;
	out->zoom_factors[0] = VAYU_F46_MIN_LOGICAL_ZOOM;
	out->zoom_factors[1] = VAYU_F46_SWITCHOVER_ZOOM;
	out->zoom_factors[2] = zmax;
	out->display_factors[0] = VAYU_F46_MIN_LOGICAL_ZOOM * VAYU_F46_DISPLAY_MULTIPLIER;  /* 0.5 */
	out->display_factors[1] = VAYU_F46_SWITCHOVER_ZOOM * VAYU_F46_DISPLAY_MULTIPLIER;   /* 1.0 */
	out->display_factors[2] = zmax * VAYU_F46_DISPLAY_MULTIPLIER;                       /* 5.0 / 3.0 */
	out->control_mode = VAYU_F46_ZC_MODE_CONTINUOUS;
	out->platter_buttons = out->point_count - 1u; /* 3 - 1 = 2 */
	out->initial_zoom = VAYU_F46_LAUNCH_LOGICAL_ZOOM; /* 2.0 -> 1.0x Wide */
	out->pill_labels[0] = "0.5x";
	out->pill_labels[1] = "1x";
	return true;
}

/* Mirrors -[CAMZoomControl _numberOfZoomPlatterButtonsForZoomFactorCount:] (20F66 @ 0x1cdcca068) */
static inline unsigned
vayu_f46_platter_buttons_for_mode_count(long control_mode, unsigned factor_count)
{
	if (control_mode == VAYU_F46_ZC_MODE_CONTINUOUS) {
		return factor_count > 0u ? (factor_count - 1u) : 0u;
	}
	if (control_mode == VAYU_F46_ZC_MODE_SELECTION) {
		return factor_count;
	}
	return 0u;
}

/* Mirrors -[CAMZoomControl configureForContinuousZoomWithZoomFactor:zoomPoints:animated:] (0x1cdcc6268) */
static inline long
vayu_f46_control_mode_for_zoom_point_count(unsigned zoom_point_count)
{
	if (zoom_point_count >= 3u) {
		return VAYU_F46_ZC_MODE_CONTINUOUS;
	}
	if (zoom_point_count == 2u) {
		return VAYU_F46_ZC_MODE_SINGLE_CAMERA;
	}
	return VAYU_F46_ZC_MODE_TOGGLE_ONLY;
}

/* Mirrors -[CAMZoomControl _isButtonPlatterSupportedForConfiguration] (20F66 @ 0x1cdcc9fd8) */
static inline bool
vayu_f46_is_platter_visible(bool has_platter_view, long control_mode,
    unsigned display_factor_count, unsigned platter_button_count)
{
	if (!has_platter_view) return false;
	if (control_mode < 0L || control_mode > VAYU_F46_ZC_MODE_SELECTION) return false;
	return display_factor_count >= platter_button_count && platter_button_count >= 2u;
}

/* Mirrors +[CAMZoomControlUtilities piecewiseLinearMappingForX:fromXValues:toYValues:] */
static inline double
vayu_f46_piecewise_linear_map(double x, const double *xs, const double *ys, unsigned count)
{
	if (xs == NULL || ys == NULL || count == 0u || !vayu_f46_is_finite(x)) {
		return 1.0;
	}
	if (count == 1u || x <= xs[0]) {
		return ys[0];
	}
	if (x >= xs[count - 1u]) {
		return ys[count - 1u];
	}
	for (unsigned i = 0u; i + 1u < count; i++) {
		if (x >= xs[i] && x <= xs[i + 1u]) {
			double dx = xs[i + 1u] - xs[i];
			if (dx <= 1e-12) return ys[i];
			double t = (x - xs[i]) / dx;
			return ys[i] + t * (ys[i + 1u] - ys[i]);
		}
	}
	return ys[count - 1u];
}

/*
 * Decides whether CAMZoomControl's incoming zoomPoints / zoomFactors must be promoted to
 * the 3-point DualWide [0.5x | 1x] configuration (catches D22 Wide+Tele [1x|2x], single
 * Wide 2-point [1.0, 10.0], F43 broken 2-point {1.0,2.0}/{0.5,1.0}, and ToggleOnly).
 * Strictly NEVER promotes Front camera.
 */
static inline bool
vayu_f46_should_promote_zoom_points(bool is_front, unsigned count,
    double first_disp, double second_disp, double max_zoom,
    double incoming_zoom, struct vayu_f46_platter_plan *plan_out, double *fixed_zoom_out)
{
	if (is_front) {
		return false;
	}
	/* Already a valid 3-point DualWide config: disp[0] ~= 0.5, disp[1] ~= 1.0 */
	if (count == 3u && vayu_f46_is_finite(first_disp) && vayu_f46_is_finite(second_disp) &&
	    first_disp >= 0.45 && first_disp <= 0.55 &&
	    second_disp >= 0.95 && second_disp <= 1.05) {
		return false;
	}
	long mode = (vayu_f46_is_finite(max_zoom) && max_zoom >= 5.5 && max_zoom <= 6.5) ?
	    VAYU_F46_UI_MODE_VIDEO : VAYU_F46_UI_MODE_PHOTO;
	if (plan_out != NULL) {
		(void)vayu_f46_build_platter_plan(mode, VAYU_F46_UI_DEV_BACK_WIDEDUAL, plan_out);
	}
	if (fixed_zoom_out != NULL) {
		double zmax = (mode == VAYU_F46_UI_MODE_VIDEO) ? VAYU_F46_MAX_ZOOM_VIDEO : VAYU_F46_MAX_ZOOM_PHOTO;
		double z = incoming_zoom;
		if (!vayu_f46_is_finite(z) || z <= 1.05) {
			/* Was 1.0 in single-wide/D22 space -> 2.0 (1x Wide) in DualWide space */
			z = VAYU_F46_LAUNCH_LOGICAL_ZOOM;
		} else if (z > zmax) {
			z = zmax;
		}
		*fixed_zoom_out = z;
	}
	return true;
}

/* ---- 6. DualWide Zoom <-> Physical Sensor Mapping (OV8856 0.5x <-> IMX582 1x) ------------ */

struct vayu_f46_sensor_switch {
	uint32_t role_index;     /* 0 = IMX582 (1x Wide), 1 = OV8856 (0.5x UW), 2 = S5K3T2 (Front) */
	uint32_t hw_sensor_id;   /* 1 = IMX582, 3 = OV8856, 2 = S5K3T2 (/dev/hakios-camera ID) */
	double   logical_zoom;   /* Clamped logical DualWide zoom [1.0 .. max_zoom] */
	double   display_zoom;   /* logical_zoom * 0.5 [0.5 .. max_zoom*0.5] */
	float    digital_zoom;   /* Per-sensor ISP digital crop factor (>= 1.0f) */
};

static inline uint32_t
vayu_f46_role_to_hw_sensor(uint32_t role_index)
{
	if (role_index == VAYU_F46_ROLE_ULTRAWIDE) return VAYU_F46_HW_OV8856;
	if (role_index == VAYU_F46_ROLE_FRONT) return VAYU_F46_HW_S5K3T2;
	return VAYU_F46_HW_IMX582;
}

static inline uint32_t
vayu_f46_hw_sensor_to_role(uint32_t hw_sensor_id)
{
	if (hw_sensor_id == VAYU_F46_HW_OV8856) return VAYU_F46_ROLE_ULTRAWIDE;
	if (hw_sensor_id == VAYU_F46_HW_S5K3T2) return VAYU_F46_ROLE_FRONT;
	return VAYU_F46_ROLE_WIDE;
}

/*
 * Core DualWide logical zoom -> physical rear sensor mapping:
 *   - logical_zoom < 1.95  -> OV8856 (0.5x UltraWide, role 1, hw sensor 3), dig = logical_zoom [1.0 .. 1.95)
 *   - logical_zoom >= 1.95 -> IMX582 (1x Wide,        role 0, hw sensor 1), dig = max(1.0, logical_zoom / 2.0)
 *   - Non-finite / <= 0    -> safe default launch 1x Wide (IMX582, logical 2.0, display 1.0x, dig 1.0)
 */
static inline struct vayu_f46_sensor_switch
vayu_f46_map_logical_zoom(double logical_zoom, double max_zoom)
{
	struct vayu_f46_sensor_switch sw;
	double zmax = (vayu_f46_is_finite(max_zoom) && max_zoom >= 2.0 && max_zoom <= 20.0) ?
	    max_zoom : VAYU_F46_MAX_ZOOM_PHOTO;

	if (!vayu_f46_is_finite(logical_zoom) || logical_zoom <= 0.0) {
		sw.role_index = VAYU_F46_ROLE_WIDE;
		sw.hw_sensor_id = VAYU_F46_HW_IMX582;
		sw.logical_zoom = VAYU_F46_LAUNCH_LOGICAL_ZOOM;
		sw.display_zoom = VAYU_F46_LAUNCH_DISPLAY_ZOOM;
		sw.digital_zoom = 1.0f;
		return sw;
	}
	double z = logical_zoom;
	if (z < VAYU_F46_MIN_LOGICAL_ZOOM) z = VAYU_F46_MIN_LOGICAL_ZOOM;
	if (z > zmax) z = zmax;

	sw.logical_zoom = z;
	sw.display_zoom = z * VAYU_F46_DISPLAY_MULTIPLIER;

	if (z < VAYU_F46_SWITCH_THRESHOLD) {
		sw.role_index = VAYU_F46_ROLE_ULTRAWIDE;
		sw.hw_sensor_id = VAYU_F46_HW_OV8856;
		sw.digital_zoom = (float)z;
	} else {
		sw.role_index = VAYU_F46_ROLE_WIDE;
		sw.hw_sensor_id = VAYU_F46_HW_IMX582;
		double dig = z / VAYU_F46_SWITCHOVER_ZOOM;
		if (dig < 1.0) dig = 1.0;
		sw.digital_zoom = (float)dig;
	}
	return sw;
}

/* Converts UI display zoom (e.g. 0.5 on 0.5x pill tap, 1.0 on 1x pill tap) -> logical -> sensor */
static inline struct vayu_f46_sensor_switch
vayu_f46_map_display_zoom(double display_zoom, double max_zoom)
{
	if (!vayu_f46_is_finite(display_zoom) || display_zoom <= 0.0) {
		return vayu_f46_map_logical_zoom(VAYU_F46_LAUNCH_LOGICAL_ZOOM, max_zoom);
	}
	return vayu_f46_map_logical_zoom(display_zoom / VAYU_F46_DISPLAY_MULTIPLIER, max_zoom);
}

/* Front camera helper: Front S5K3T2 never maps into DualWide rear sensors */
static inline struct vayu_f46_sensor_switch
vayu_f46_map_front_camera(void)
{
	struct vayu_f46_sensor_switch sw;
	sw.role_index = VAYU_F46_ROLE_FRONT;
	sw.hw_sensor_id = VAYU_F46_HW_S5K3T2;
	sw.logical_zoom = 1.0;
	sw.display_zoom = 1.0;
	sw.digital_zoom = 1.0f;
	return sw;
}

/* Launch default state for DualWide session start (always 1x IMX582, never stuck on 0.5x) */
static inline struct vayu_f46_sensor_switch
vayu_f46_launch_default(void)
{
	return vayu_f46_map_logical_zoom(VAYU_F46_LAUNCH_LOGICAL_ZOOM, VAYU_F46_MAX_ZOOM_PHOTO);
}

#endif /* VAYU_CAM_05X_F46_LOGIC_H */
