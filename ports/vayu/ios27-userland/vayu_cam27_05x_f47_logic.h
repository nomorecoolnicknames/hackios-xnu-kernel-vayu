/*
 * vayu_cam27_05x_f47_logic.h: HakiOS F47-07 iOS 27 (24A446) Camera.app [0.5x | 1x]
 * DualWide Zoom Pill & Physical Sensor-Switching Logic for POCO X3 Pro (vayu, SM8150).
 *
 * Pure freestanding C11 header (zero Apple/iOS/libc-IO headers; compiles cleanly under
 * `-std=c11 -ffreestanding -O2 -Wall -Wextra -Werror -Wshadow -Wconversion` with both
 * GCC and Clang, and co-includes cleanly alongside vayu_exec_inject_merge.f43.h).
 *
 * Hardware sensors on vayu (SM8150):
 *   Logical Role Index   Kernel /dev/hakios-camera ID   Physical Sensor      Role
 *   ------------------   ----------------------------   ---------------      ------------------
 *   0 (WIDE)             1 (VAYU_C27_HW_IMX582)         Sony IMX582          Rear Wide 1x
 *   1 (ULTRAWIDE)        3 (VAYU_C27_HW_OV8856)         OmniVision OV8856    Rear UltraWide 0.5x
 *   2 (FRONT)            2 (VAYU_C27_HW_S5K3T2)         Samsung S5K3T2       Front Selfie
 *
 * Forensic iOS 27 (24A446, iPhone12,1 N104) CameraUI.framework invariants
 * (verified by direct ARM64e disassembly of /mnt/ios27/24A446/cache-stock):
 *   1. +[CAMZoomControlUtilities shouldApplyContinuousZoomForMode:device:videoConfiguration:
 *        videoStabilizationStrength:frontRearSimultaneousVideoEnabled:zoomFactors:displayZoomFactors:]
 *      (7 args; iOS 27 added BOOL frontRearSimultaneousVideoEnabled!).
 *   2. +[CAMZoomPoint zoomPointsWithFactors:displayZoomFactors:customLensGroup:]
 *      (3 args; 2-arg zoomPointsWithFactors:displayZoomFactors: was removed in iOS 27!).
 *   3. -[CAMZoomControl configureForContinuousZoomWithZoomFactor:zoomPoints:
 *        createButtonForMaxZoomFactor:compactPlatterLayout:animated:] @ 0x1befad924 (5 args, BOOL):
 *        - Calls [CAMZoomPoint significantIndexesInZoomPoints:zoomPoints].count:
 *            cmp x0, #0x2 ; csinc w8, w23, wzr, ls -> controlMode = (w8 != 0) ? 0 : 2
 *          When significantCount >= 3 -> controlMode == 0 (Continuous, platter ON).
 *          When significantCount == 2 and createButtonForMaxZoomFactor == NO -> controlMode == 2
 *          (SingleCamera, platter HIDDEN!).
 *   4. -[CAMZoomControl _isButtonPlatterSupportedForConfiguration] @ 0x1befb1d98:
 *        - Rejects controlMode > 1 (cmp x0, #1; b.hi NO) and requires _buttonPlatter != nil.
 *   5. -[CAMZoomControl _numberOfZoomPlatterButtonsForZoomFactorCount:] @ 0x1befb1e2c:
 *        - In controlMode == 0: returns count - (createButtonForMaxZoomFactor ? 0 : 1).
 *        - Therefore 3 zoom points ({1.0, 2.0, 10.0}/{0.5, 1.0, 5.0} Photo;
 *          {1.0, 2.0, 6.0}/{0.5, 1.0, 3.0} Video) with createButtonForMaxZoomFactor == NO
 *          yields controlMode == 0 and 3 - 1 = 2 platter buttons: [0.5 | 1x]!
 *   6. CMCapture.framework in iOS 27 renamed FigCaptureSourceBackings ->
 *      FigCaptureSourceBackingsProvider (-initWithSourceInfoDictionaries:commonSettings:,
 *      -sourceBackings returning FigCaptureSourceBacking objects).
 *   7. Strictly opt-in behind vayu_cam27_05x=1 (default 0). On Seatbelt EPERM inside
 *      Camera.app, falls back ONLY to HakiOS's opt-in marker plist written by root
 *      vayu-preboot exclusively when vayu_cam27_05x=1 (NEVER triggers on stock N104
 *      AVCaptureSession.plist!).
 */
#ifndef VAYU_CAM27_05X_F47_LOGIC_H
#define VAYU_CAM27_05X_F47_LOGIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- 0. Constants ------------------------------------------------------------------------ */

/* Logical sensor role indices (0=IMX582 1x, 1=OV8856 0.5x, 2=S5K3T2 Front) */
#define VAYU_C27_ROLE_WIDE               0u
#define VAYU_C27_ROLE_ULTRAWIDE          1u
#define VAYU_C27_ROLE_FRONT              2u

/* Kernel /dev/hakios-camera hardware sensor IDs */
#define VAYU_C27_HW_IMX582               1u  /* Rear Wide 1x */
#define VAYU_C27_HW_S5K3T2               2u  /* Front Selfie */
#define VAYU_C27_HW_OV8856               3u  /* Rear UltraWide 0.5x */

/* DualWide zoom geometry */
#define VAYU_C27_MIN_LOGICAL_ZOOM        1.0     /* 0.5x UltraWide (OV8856) */
#define VAYU_C27_SWITCHOVER_ZOOM         2.0     /* 1.0x Wide (IMX582), @[@2] */
#define VAYU_C27_SWITCHOVER_INT          2
#define VAYU_C27_SWITCH_THRESHOLD        1.95    /* < 1.95 -> OV8856 (0.5x); >= 1.95 -> IMX582 (1x) */
#define VAYU_C27_DISPLAY_MULTIPLIER      0.5     /* displayZoom = logicalZoom * 0.5 */
#define VAYU_C27_LAUNCH_LOGICAL_ZOOM     2.0     /* Launch default: 1x Wide (IMX582) */
#define VAYU_C27_LAUNCH_DISPLAY_ZOOM     1.0
#define VAYU_C27_MAX_ZOOM_PHOTO          10.0    /* 5.0x display max */
#define VAYU_C27_MAX_ZOOM_VIDEO          6.0     /* 3.0x display max */
#define VAYU_C27_MAX_ZOOM_UW             2.0     /* 1.0x display max on standalone UW */

/* CameraUI CAMCaptureDevice enum (24A446) */
#define VAYU_C27_UI_DEV_BACK_AUTO        0L
#define VAYU_C27_UI_DEV_FRONT_AUTO       1L
#define VAYU_C27_UI_DEV_BACK_WIDE        2L
#define VAYU_C27_UI_DEV_BACK_TELEPHOTO   3L
#define VAYU_C27_UI_DEV_BACK_DUAL        4L
#define VAYU_C27_UI_DEV_BACK_SUPERWIDE   5L
#define VAYU_C27_UI_DEV_BACK_WIDEDUAL    6L
#define VAYU_C27_UI_DEV_BACK_TRIPLE      7L
#define VAYU_C27_UI_DEV_FRONT_WIDE       8L
#define VAYU_C27_UI_DEV_FRONT_PEARL      9L
#define VAYU_C27_UI_DEV_FRONT_SUPERWIDE  10L

/* CameraUI CAMCaptureMode enum (24A446) */
#define VAYU_C27_UI_MODE_PHOTO           0L
#define VAYU_C27_UI_MODE_VIDEO           1L
#define VAYU_C27_UI_MODE_SLOMO           2L
#define VAYU_C27_UI_MODE_PANO            3L
#define VAYU_C27_UI_MODE_SQUARE          4L
#define VAYU_C27_UI_MODE_TIMELAPSE       5L
#define VAYU_C27_UI_MODE_PORTRAIT        6L
#define VAYU_C27_UI_MODE_CINEMATIC       7L

/* CameraUI CAMCaptureDevicePosition (Back=0, Front=1) vs AVCaptureDevicePosition (Back=1, Front=2) */
#define VAYU_C27_CAMPOS_BACK             0L
#define VAYU_C27_CAMPOS_FRONT            1L
#define VAYU_C27_AVPOS_UNSPECIFIED       0L
#define VAYU_C27_AVPOS_BACK              1L
#define VAYU_C27_AVPOS_FRONT             2L

/* CAMZoomControlMode (24A446 @ 0x1befad9cc / 0x1befb1dcc) */
#define VAYU_C27_ZC_MODE_CONTINUOUS      0L  /* Platter ENABLED */
#define VAYU_C27_ZC_MODE_SELECTION       1L  /* Platter ENABLED (selection-only) */
#define VAYU_C27_ZC_MODE_SINGLE_CAMERA   2L  /* Platter DISABLED */
#define VAYU_C27_ZC_MODE_TOGGLE_ONLY     3L  /* Platter DISABLED */

/* FigCaptureSource DeviceType enum */
#define VAYU_C27_FCS_DEVTYPE_WIDE        2
#define VAYU_C27_FCS_DEVTYPE_TELE        3
#define VAYU_C27_FCS_DEVTYPE_DUAL        4
#define VAYU_C27_FCS_DEVTYPE_ULTRAWIDE   7
#define VAYU_C27_FCS_DEVTYPE_DUAL_WIDE   8

/* Injection dylib path, Seatbelt-safe opt-in marker plists, and lens IPC path */
#define VAYU_C27_DYLIB_PATH              "/private/bootstrap/lib/libvayu-cam05x-i27.dylib"
#define VAYU_C27_DYLIB_BASENAME          "libvayu-cam05x-i27.dylib"
#define VAYU_C27_OPTIN_PLIST_SYS         "/System/Library/PrivateFrameworks/CMCapture.framework/VayuCam27DualWide.plist"
#define VAYU_C27_OPTIN_PLIST_TMP         "/private/var/tmp/com.hakios.cam27_05x.plist"
#define VAYU_C27_LENS_IPC_PATH           "/private/var/tmp/vayu_cam27_lens.ipc"
#define VAYU_C27_EXEC_INJECT_CAP         4095u

/* Canonical opt-in plist body written by root vayu-preboot ONLY when vayu_cam27_05x=1 */
#define VAYU_C27_OPTIN_PLIST_XML \
	"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n" \
	"<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n" \
	"<plist version=\"1.0\">\n" \
	"<dict>\n" \
	"\t<key>VayuCam27DualWideEnabled</key>\n" \
	"\t<true/>\n" \
	"\t<key>VayuCam27DualWideSwitchOver</key>\n" \
	"\t<real>2.0</real>\n" \
	"\t<key>VayuCam27DisplayMultiplier</key>\n" \
	"\t<real>0.5</real>\n" \
	"\t<key>VayuCam27DualWideDeviceID</key>\n" \
	"\t<string>com.apple.avfoundation.avcapturedevice.built-in_video:6</string>\n" \
	"</dict>\n" \
	"</plist>\n"

/* ---- 1. Freestanding helpers (zero libc dependencies) ------------------------------------ */

static inline bool
vayu_c27_is_finite(double x)
{
	union { double d; uint64_t u; } v;
	v.d = x;
	return ((v.u >> 52) & 0x7FFULL) != 0x7FFULL;
}

static inline size_t
vayu_c27_strlen(const char *s)
{
	size_t n = 0u;
	if (s == NULL) return 0u;
	while (s[n] != '\0') n++;
	return n;
}

static inline bool
vayu_c27_streq(const char *a, const char *b)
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
vayu_c27_memeq(const char *a, const char *b, size_t n)
{
	if (a == NULL || b == NULL) return false;
	for (size_t i = 0u; i < n; i++) {
		if (a[i] != b[i]) return false;
	}
	return true;
}

static inline bool
vayu_c27_mem_contains(const uint8_t *hay, size_t hay_len, const char *needle)
{
	size_t nlen = vayu_c27_strlen(needle);
	if (hay == NULL || needle == NULL || nlen == 0u || hay_len < nlen) {
		return false;
	}
	for (size_t i = 0u; i + nlen <= hay_len; i++) {
		size_t j = 0u;
		while (j < nlen && hay[i + j] == (uint8_t)needle[j]) {
			j++;
		}
		if (j == nlen) return true;
	}
	return false;
}

static inline bool
vayu_c27_cstr_contains(const char *hay, const char *needle)
{
	if (hay == NULL || needle == NULL) return false;
	return vayu_c27_mem_contains((const uint8_t *)hay, vayu_c27_strlen(hay), needle);
}

static inline bool
vayu_c27_is_space(char c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/*
 * Token-boundary-safe last-wins boot-arg integer parser (matches XNU PE_parse_boot_argn).
 * Never matches prefixes/suffixes (e.g. "my_vayu_cam27_05x=1" or "vayu_cam27_05x=10foo").
 * If key appears multiple times, the last valid token wins (e.g. "vayu_cam27_05x=1 vayu_cam27_05x=0" -> 0).
 */
static inline bool
vayu_c27_parse_arg_long(const char *args, const char *key, long *out)
{
	size_t klen = vayu_c27_strlen(key);
	size_t alen = vayu_c27_strlen(args);
	bool found = false;
	long last_val = 0L;

	if (args == NULL || key == NULL || out == NULL || klen == 0u || alen < klen) {
		return false;
	}
	for (size_t i = 0u; i + klen <= alen; i++) {
		if (i > 0u && !vayu_c27_is_space(args[i - 1u])) {
			continue;
		}
		if (!vayu_c27_memeq(args + i, key, klen)) {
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
		if (pos < alen && !vayu_c27_is_space(args[pos])) {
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

/* ---- 2. Process role & opt-in boot-arg + Seatbelt EPERM plist resolver ------------------- */

enum vayu_cam27_05x_role {
	VAYU_C27_PROC_NONE           = 0,
	VAYU_C27_PROC_CAMERA         = 1, /* Camera.app (MobileSlideshow/Camera) */
	VAYU_C27_PROC_CAMERACAPTURED = 2  /* iOS 27 capture daemon (cameracaptured) */
};

static inline enum vayu_cam27_05x_role
vayu_cam27_05x_classify_proc(const char *progname)
{
	if (progname == NULL || progname[0] == '\0') {
		return VAYU_C27_PROC_NONE;
	}
	if (vayu_c27_streq(progname, "Camera")) {
		return VAYU_C27_PROC_CAMERA;
	}
	if (vayu_c27_streq(progname, "cameracaptured")) {
		return VAYU_C27_PROC_CAMERACAPTURED;
	}
	return VAYU_C27_PROC_NONE;
}

struct vayu_cam27_05x_cfg {
	bool enabled;          /* Master opt-in: true iff vayu_cam27_05x=1 (or EPERM opt-in plist) */
	bool cam27_05x;        /* Explicit vayu_cam27_05x=1 */
	bool cam27_present;    /* vayu_cam27=1 observed in bootargs (or implied under EPERM plist) */
	bool from_eperm_plist; /* True iff activated via Seatbelt EPERM opt-in marker plist */
	bool force_off;        /* Explicit vayu_cam27_05x=0 or vayu_cam27=0 kill-switch */
	bool diag;             /* vayu_cam27_05x_diag=1 verbose logging */
};

/*
 * Opt-in-safe Seatbelt EPERM marker plist detector.
 * Requires the explicit HakiOS-written key `<key>VayuCam27DualWideEnabled</key>` followed
 * by `<true/>` (with only XML whitespace between them). Stock Apple iOS 27 N104
 * AVCaptureSession.plist NEVER contains `VayuCam27DualWideEnabled`, so default-0 runs
 * cannot falsely enable DualWide hooks.
 */
static inline bool
vayu_cam27_05x_plist_is_enabled(const uint8_t *plist_bytes, size_t plist_len)
{
	static const char key_tok[] = "<key>VayuCam27DualWideEnabled</key>";
	static const char true_tok[] = "<true/>";
	size_t klen = sizeof(key_tok) - 1u;
	size_t tlen = sizeof(true_tok) - 1u;

	if (plist_bytes == NULL || plist_len < klen + tlen) {
		return false;
	}
	for (size_t i = 0u; i + klen <= plist_len; i++) {
		size_t j = 0u;
		while (j < klen && plist_bytes[i + j] == (uint8_t)key_tok[j]) {
			j++;
		}
		if (j == klen) {
			size_t pos = i + klen;
			while (pos < plist_len && vayu_c27_is_space((char)plist_bytes[pos])) {
				pos++;
			}
			if (pos + tlen <= plist_len) {
				size_t k = 0u;
				while (k < tlen && plist_bytes[pos + k] == (uint8_t)true_tok[k]) {
					k++;
				}
				if (k == tlen) {
					return true;
				}
			}
			return false; /* key present with <false/> or malformed -> fail closed */
		}
	}
	return false;
}

/*
 * Resolves opt-in gating for libvayu-cam05x-i27.f47.dylib (strictly default OFF):
 *   - When kern.bootargs is readable: enabled iff `vayu_cam27_05x=1` AND NOT `vayu_cam27=0`.
 *     (Does NOT auto-activate from `vayu_cam27=1` alone: `vayu_cam27_05x=1` is its own
 *      one-variable-per-run switch!)
 *   - When kern.bootargs returns EPERM/EACCES (Seatbelt sandbox inside Camera.app):
 *     falls back ONLY to the opt-in marker plist written by root vayu-preboot when
 *     `vayu_cam27_05x=1` was set at boot.
 */
static inline void
vayu_cam27_05x_cfg_resolve(const char *bootargs, bool sysctl_eperm,
    const uint8_t *optin_plist_bytes, size_t optin_plist_len,
    struct vayu_cam27_05x_cfg *out)
{
	long v = 0L;

	if (out == NULL) return;
	out->enabled = false;
	out->cam27_05x = false;
	out->cam27_present = false;
	out->from_eperm_plist = false;
	out->force_off = false;
	out->diag = false;

	if (bootargs != NULL && bootargs[0] != '\0') {
		bool cam27_explicit_off = false;
		if (vayu_c27_parse_arg_long(bootargs, "vayu_cam27=", &v)) {
			if (v != 0L) {
				out->cam27_present = true;
			} else {
				cam27_explicit_off = true;
				out->force_off = true;
			}
		}
		if (vayu_c27_parse_arg_long(bootargs, "vayu_cam27_05x=", &v)) {
			if (v != 0L) {
				out->cam27_05x = true;
			} else {
				out->force_off = true;
			}
		}
		if (vayu_c27_parse_arg_long(bootargs, "vayu_cam27_05x_diag=", &v) && v != 0L) {
			out->diag = true;
		}
		if (out->cam27_05x && !cam27_explicit_off && !out->force_off) {
			out->enabled = true;
		}
		return;
	}

	if (sysctl_eperm && vayu_cam27_05x_plist_is_enabled(optin_plist_bytes, optin_plist_len)) {
		out->enabled = true;
		out->cam27_05x = true;
		out->cam27_present = true;
		out->from_eperm_plist = true;
	}
}

/* ---- 3. iOS 27 (24A446) CAMCaptureCapabilities table & predicates ------------------------ */

struct vayu_cam27_05x_caps {
	bool   dual_wide;               /* YES: Back DualWide (OV8856 0.5x + IMX582 1x) */
	bool   ultra_wide;              /* YES: Back UltraWide (OV8856 0.5x) */
	bool   telephoto;               /* NO:  vayu has NO telephoto lens */
	bool   dual_tele;               /* NO:  No Wide+Tele DualCamera */
	bool   triple_camera;           /* NO:  No TripleCamera */
	bool   zoom_platter;            /* YES: CAMZoomButtonPlatter enabled */
	double super_wide_display_zoom; /* 0.5 */
	double wide_display_zoom;       /* 1.0 */
	double switchover_zoom;         /* 2.0 (@[@2]) */
	double display_mult;            /* 0.5 */
	double launch_zoom;             /* 2.0 logical -> 1.0x Wide (IMX582) */
	double max_zoom_photo;          /* 10.0 (5.0x display) */
	double max_zoom_video;          /* 6.0  (3.0x display) */
};

static inline struct vayu_cam27_05x_caps
vayu_cam27_05x_get_caps(void)
{
	struct vayu_cam27_05x_caps c;
	c.dual_wide = true;
	c.ultra_wide = true;
	c.telephoto = false;
	c.dual_tele = false;
	c.triple_camera = false;
	c.zoom_platter = true;
	c.super_wide_display_zoom = 0.5;
	c.wide_display_zoom = 1.0;
	c.switchover_zoom = VAYU_C27_SWITCHOVER_ZOOM;
	c.display_mult = VAYU_C27_DISPLAY_MULTIPLIER;
	c.launch_zoom = VAYU_C27_LAUNCH_LOGICAL_ZOOM;
	c.max_zoom_photo = VAYU_C27_MAX_ZOOM_PHOTO;
	c.max_zoom_video = VAYU_C27_MAX_ZOOM_VIDEO;
	return c;
}

static inline bool
vayu_cam27_05x_is_camera_supported_for_device(long device)
{
	switch (device) {
	case VAYU_C27_UI_DEV_BACK_AUTO:
	case VAYU_C27_UI_DEV_BACK_WIDE:
	case VAYU_C27_UI_DEV_BACK_SUPERWIDE:
	case VAYU_C27_UI_DEV_BACK_WIDEDUAL:
	case VAYU_C27_UI_DEV_FRONT_AUTO:
	case VAYU_C27_UI_DEV_FRONT_WIDE:
		return true;
	case VAYU_C27_UI_DEV_BACK_TELEPHOTO:
	case VAYU_C27_UI_DEV_BACK_DUAL:
	case VAYU_C27_UI_DEV_BACK_TRIPLE:
	case VAYU_C27_UI_DEV_FRONT_PEARL:
	case VAYU_C27_UI_DEV_FRONT_SUPERWIDE:
	default:
		return false;
	}
}

static inline bool
vayu_cam27_05x_is_front_ui_device(long device)
{
	return device == VAYU_C27_UI_DEV_FRONT_AUTO ||
	       device == VAYU_C27_UI_DEV_FRONT_WIDE ||
	       device == VAYU_C27_UI_DEV_FRONT_PEARL ||
	       device == VAYU_C27_UI_DEV_FRONT_SUPERWIDE;
}

static inline bool
vayu_cam27_05x_is_dualwide_ui_mode(long mode)
{
	return mode == VAYU_C27_UI_MODE_PHOTO ||
	       mode == VAYU_C27_UI_MODE_VIDEO ||
	       mode == VAYU_C27_UI_MODE_SQUARE ||
	       mode == VAYU_C27_UI_MODE_TIMELAPSE;
}

static inline bool
vayu_cam27_05x_is_back_dualwide_target(long mode, long device)
{
	if (!vayu_cam27_05x_is_dualwide_ui_mode(mode) ||
	    vayu_cam27_05x_is_front_ui_device(device)) {
		return false;
	}
	return device == VAYU_C27_UI_DEV_BACK_AUTO ||
	       device == VAYU_C27_UI_DEV_BACK_WIDE ||
	       device == VAYU_C27_UI_DEV_BACK_DUAL ||
	       device == VAYU_C27_UI_DEV_BACK_WIDEDUAL;
}

static inline double
vayu_cam27_05x_max_zoom_for_mode_device(long mode, long device)
{
	if (vayu_cam27_05x_is_front_ui_device(device) ||
	    mode == VAYU_C27_UI_MODE_PANO ||
	    mode == VAYU_C27_UI_MODE_PORTRAIT) {
		return 1.0;
	}
	if (device == VAYU_C27_UI_DEV_BACK_SUPERWIDE) {
		return VAYU_C27_MAX_ZOOM_UW;
	}
	if (mode == VAYU_C27_UI_MODE_VIDEO ||
	    mode == VAYU_C27_UI_MODE_SLOMO ||
	    mode == VAYU_C27_UI_MODE_TIMELAPSE) {
		return VAYU_C27_MAX_ZOOM_VIDEO;
	}
	return VAYU_C27_MAX_ZOOM_PHOTO;
}

static inline bool
vayu_cam27_05x_is_zoom_allowed(long mode, long device)
{
	return vayu_cam27_05x_max_zoom_for_mode_device(mode, device) > 1.0;
}

static inline double
vayu_cam27_05x_default_zoom_for_mode_device(long mode, long device)
{
	if (vayu_cam27_05x_is_back_dualwide_target(mode, device)) {
		return VAYU_C27_LAUNCH_LOGICAL_ZOOM; /* 2.0 logical == 1.0x Wide (IMX582) */
	}
	return 1.0;
}

/* ---- 4. AVGestalt (AVFCapture) key matcher ----------------------------------------------- */

static inline bool
vayu_cam27_05x_avgq_match_bool(const char *key, bool *out_val)
{
	if (key == NULL || key[0] == '\0') return false;
	if (vayu_c27_streq(key, "AVGQDeviceHasAggregateCamera") ||
	    vayu_c27_streq(key, "AVGQDeviceSupportsWideBravoCamera") ||
	    vayu_c27_cstr_contains(key, "HasAggregateCamera") ||
	    vayu_c27_cstr_contains(key, "SupportsWideBravoCamera")) {
		if (out_val) *out_val = true;
		return true;
	}
	if (vayu_c27_streq(key, "AVGQRearFacingCameraSuperWideCameraCapability") ||
	    vayu_c27_cstr_contains(key, "SuperWideCameraCapability")) {
		if (out_val) *out_val = true;
		return true;
	}
	if (vayu_c27_streq(key, "AVGQRearFacingTelephotoCameraCapability") ||
	    vayu_c27_cstr_contains(key, "TelephotoCameraCapability")) {
		if (out_val) *out_val = false;
		return true;
	}
	return false;
}

static inline bool
vayu_cam27_05x_avgq_match_float(const char *key, float *out_val)
{
	if (key == NULL || key[0] == '\0') return false;
	if (vayu_c27_streq(key, "AVGQSuperWideCameraToWideCameraRelativeZoomFactor") ||
	    vayu_c27_cstr_contains(key, "SuperWideCameraToWideCameraRelativeZoomFactor")) {
		if (out_val) *out_val = (float)VAYU_C27_SWITCHOVER_ZOOM;
		return true;
	}
	if (vayu_c27_streq(key, "AVGQAggregateDevicePhotoZoomFactor") ||
	    vayu_c27_cstr_contains(key, "AggregateDevicePhotoZoomFactor")) {
		if (out_val) *out_val = (float)VAYU_C27_MAX_ZOOM_PHOTO;
		return true;
	}
	if (vayu_c27_streq(key, "AVGQAggregateDeviceVideoZoomFactor") ||
	    vayu_c27_cstr_contains(key, "AggregateDeviceVideoZoomFactor")) {
		if (out_val) *out_val = (float)VAYU_C27_MAX_ZOOM_VIDEO;
		return true;
	}
	return false;
}

/* ---- 5. Exact iOS 27 (24A446) 3-Point DualWide Zoom Platter Plan ------------------------- */

struct vayu_cam27_05x_platter_plan {
	unsigned point_count;                /* Always 3 for DualWide Continuous platter */
	double   zoom_factors[3];            /* { 1.0, 2.0, max_zoom } */
	double   display_factors[3];         /* { 0.5, 1.0, max_zoom * 0.5 } */
	bool     create_button_for_max_zoom; /* MUST be false on iOS 27 so 3 pts -> 2 pills [0.5|1x] */
	long     control_mode;               /* VAYU_C27_ZC_MODE_CONTINUOUS (0) */
	unsigned platter_buttons;            /* 3 - 1 = 2 buttons ("0.5" and "1x") */
	double   initial_zoom;               /* 2.0 logical -> 1.0x display (Wide IMX582) */
	const char *pill_labels[2];          /* { "0.5x", "1x" } */
};

/*
 * Exact mirror of 24A446 -[CAMZoomControl configureForContinuousZoomWithZoomFactor:zoomPoints:
 * createButtonForMaxZoomFactor:compactPlatterLayout:animated:] @ 0x1befad9c0..0x1befad9d0:
 *   if (significant_count > 2 || create_button_for_max_zoom) -> CONTINUOUS (0)
 *   else -> SINGLE_CAMERA (2)
 */
static inline long
vayu_cam27_05x_control_mode_i27(unsigned significant_count, bool create_button_for_max_zoom)
{
	if (significant_count < 2u) {
		return VAYU_C27_ZC_MODE_TOGGLE_ONLY;
	}
	if (significant_count > 2u || create_button_for_max_zoom) {
		return VAYU_C27_ZC_MODE_CONTINUOUS;
	}
	return VAYU_C27_ZC_MODE_SINGLE_CAMERA;
}

/*
 * Exact mirror of 24A446 -[CAMZoomControl _numberOfZoomPlatterButtonsForZoomFactorCount:] @ 0x1befb1e2c:
 *   control_mode == 0 (CONTINUOUS): factor_count - (create_button_for_max_zoom ? 0 : 1)
 *   control_mode == 1 (SELECTION):  factor_count
 *   control_mode >= 2:              0
 */
static inline unsigned
vayu_cam27_05x_platter_buttons_i27(long control_mode, unsigned factor_count,
    bool create_button_for_max_zoom)
{
	if (control_mode == VAYU_C27_ZC_MODE_CONTINUOUS) {
		unsigned sub = create_button_for_max_zoom ? 0u : 1u;
		return factor_count > sub ? (factor_count - sub) : 0u;
	}
	if (control_mode == VAYU_C27_ZC_MODE_SELECTION) {
		return factor_count;
	}
	return 0u;
}

/* Exact mirror of 24A446 -[CAMZoomControl _isButtonPlatterSupportedForConfiguration] @ 0x1befb1d98 */
static inline bool
vayu_cam27_05x_is_platter_visible(bool has_platter_view, long control_mode,
    unsigned display_factor_count, unsigned platter_button_count)
{
	if (!has_platter_view) return false;
	if (control_mode < 0L || control_mode > VAYU_C27_ZC_MODE_SELECTION) return false;
	return display_factor_count >= platter_button_count && platter_button_count >= 2u;
}

static inline bool
vayu_cam27_05x_build_platter_plan(long mode, long device,
    struct vayu_cam27_05x_platter_plan *out)
{
	if (out == NULL) return false;
	out->point_count = 0u;
	out->create_button_for_max_zoom = false;
	out->control_mode = VAYU_C27_ZC_MODE_SINGLE_CAMERA;
	out->platter_buttons = 0u;
	out->initial_zoom = 1.0;
	out->pill_labels[0] = "";
	out->pill_labels[1] = "";

	if (!vayu_cam27_05x_is_back_dualwide_target(mode, device)) {
		return false;
	}
	double zmax = vayu_cam27_05x_max_zoom_for_mode_device(mode, device);
	if (zmax < 4.0) zmax = VAYU_C27_MAX_ZOOM_PHOTO;

	out->point_count = 3u;
	out->zoom_factors[0] = VAYU_C27_MIN_LOGICAL_ZOOM;
	out->zoom_factors[1] = VAYU_C27_SWITCHOVER_ZOOM;
	out->zoom_factors[2] = zmax;
	out->display_factors[0] = VAYU_C27_MIN_LOGICAL_ZOOM * VAYU_C27_DISPLAY_MULTIPLIER;  /* 0.5 */
	out->display_factors[1] = VAYU_C27_SWITCHOVER_ZOOM * VAYU_C27_DISPLAY_MULTIPLIER;   /* 1.0 */
	out->display_factors[2] = zmax * VAYU_C27_DISPLAY_MULTIPLIER;                       /* 5.0 / 3.0 */
	out->create_button_for_max_zoom = false;
	out->control_mode = vayu_cam27_05x_control_mode_i27(out->point_count, out->create_button_for_max_zoom);
	out->platter_buttons = vayu_cam27_05x_platter_buttons_i27(
	    out->control_mode, out->point_count, out->create_button_for_max_zoom);
	out->initial_zoom = VAYU_C27_LAUNCH_LOGICAL_ZOOM;
	out->pill_labels[0] = "0.5x";
	out->pill_labels[1] = "1x";
	return true;
}

static inline double
vayu_cam27_05x_piecewise_linear_map(double x, const double *xs, const double *ys, unsigned count)
{
	if (xs == NULL || ys == NULL || count == 0u || !vayu_c27_is_finite(x)) {
		return 1.0;
	}
	if (count == 1u || x <= xs[0]) return ys[0];
	if (x >= xs[count - 1u]) return ys[count - 1u];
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
 * the exact iOS 27 3-point DualWide [0.5x | 1x] configuration (createButtonForMaxZoomFactor=NO).
 * Strictly NEVER promotes Front camera.
 */
static inline bool
vayu_cam27_05x_should_promote_zoom_points(bool is_front, unsigned count,
    double first_disp, double second_disp, double max_zoom,
    bool create_btn_for_max, double incoming_zoom,
    struct vayu_cam27_05x_platter_plan *plan_out, double *fixed_zoom_out)
{
	if (is_front) {
		return false;
	}
	if (count == 3u && !create_btn_for_max &&
	    vayu_c27_is_finite(first_disp) && vayu_c27_is_finite(second_disp) &&
	    first_disp >= 0.45 && first_disp <= 0.55 &&
	    second_disp >= 0.95 && second_disp <= 1.05) {
		return false;
	}
	long mode = (vayu_c27_is_finite(max_zoom) && max_zoom >= 5.5 && max_zoom <= 6.5) ?
	    VAYU_C27_UI_MODE_VIDEO : VAYU_C27_UI_MODE_PHOTO;
	if (plan_out != NULL) {
		(void)vayu_cam27_05x_build_platter_plan(mode, VAYU_C27_UI_DEV_BACK_WIDEDUAL, plan_out);
	}
	if (fixed_zoom_out != NULL) {
		double zmax = (mode == VAYU_C27_UI_MODE_VIDEO) ?
		    VAYU_C27_MAX_ZOOM_VIDEO : VAYU_C27_MAX_ZOOM_PHOTO;
		double z = incoming_zoom;
		if (!vayu_c27_is_finite(z) || z <= 1.05) {
			z = VAYU_C27_LAUNCH_LOGICAL_ZOOM; /* 1.0 in single-wide -> 2.0 (1x) in DualWide */
		} else if (z > zmax) {
			z = zmax;
		}
		*fixed_zoom_out = z;
	}
	return true;
}

/* ---- 6. DualWide Zoom <-> Physical Sensor Mapping (OV8856 0.5x <-> IMX582 1x) ------------ */

struct vayu_cam27_05x_sensor_switch {
	uint32_t role_index;   /* 0=IMX582 (1x Wide), 1=OV8856 (0.5x UW), 2=S5K3T2 (Front) */
	uint32_t hw_sensor_id; /* 1=IMX582, 3=OV8856, 2=S5K3T2 (/dev/hakios-camera ID) */
	double   logical_zoom; /* Clamped logical DualWide zoom [1.0 .. max_zoom] */
	double   display_zoom; /* logical_zoom * 0.5 */
	float    digital_zoom; /* Per-sensor ISP digital crop factor (>= 1.0f) */
};

static inline uint32_t
vayu_cam27_05x_role_to_hw_sensor(uint32_t role_index)
{
	if (role_index == VAYU_C27_ROLE_ULTRAWIDE) return VAYU_C27_HW_OV8856;
	if (role_index == VAYU_C27_ROLE_FRONT) return VAYU_C27_HW_S5K3T2;
	return VAYU_C27_HW_IMX582;
}

static inline uint32_t
vayu_cam27_05x_hw_sensor_to_role(uint32_t hw_sensor_id)
{
	if (hw_sensor_id == VAYU_C27_HW_OV8856) return VAYU_C27_ROLE_ULTRAWIDE;
	if (hw_sensor_id == VAYU_C27_HW_S5K3T2) return VAYU_C27_ROLE_FRONT;
	return VAYU_C27_ROLE_WIDE;
}

static inline struct vayu_cam27_05x_sensor_switch
vayu_cam27_05x_map_logical_zoom(double logical_zoom, double max_zoom)
{
	struct vayu_cam27_05x_sensor_switch sw;
	double zmax = (vayu_c27_is_finite(max_zoom) && max_zoom >= 2.0 && max_zoom <= 20.0) ?
	    max_zoom : VAYU_C27_MAX_ZOOM_PHOTO;

	if (!vayu_c27_is_finite(logical_zoom) || logical_zoom <= 0.0) {
		sw.role_index = VAYU_C27_ROLE_WIDE;
		sw.hw_sensor_id = VAYU_C27_HW_IMX582;
		sw.logical_zoom = VAYU_C27_LAUNCH_LOGICAL_ZOOM;
		sw.display_zoom = VAYU_C27_LAUNCH_DISPLAY_ZOOM;
		sw.digital_zoom = 1.0f;
		return sw;
	}
	double z = logical_zoom;
	if (z < VAYU_C27_MIN_LOGICAL_ZOOM) z = VAYU_C27_MIN_LOGICAL_ZOOM;
	if (z > zmax) z = zmax;

	sw.logical_zoom = z;
	sw.display_zoom = z * VAYU_C27_DISPLAY_MULTIPLIER;

	if (z < VAYU_C27_SWITCH_THRESHOLD) {
		sw.role_index = VAYU_C27_ROLE_ULTRAWIDE;
		sw.hw_sensor_id = VAYU_C27_HW_OV8856;
		sw.digital_zoom = (float)z;
	} else {
		sw.role_index = VAYU_C27_ROLE_WIDE;
		sw.hw_sensor_id = VAYU_C27_HW_IMX582;
		double dig = z / VAYU_C27_SWITCHOVER_ZOOM;
		if (dig < 1.0) dig = 1.0;
		sw.digital_zoom = (float)dig;
	}
	return sw;
}

static inline struct vayu_cam27_05x_sensor_switch
vayu_cam27_05x_map_display_zoom(double display_zoom, double max_zoom)
{
	if (!vayu_c27_is_finite(display_zoom) || display_zoom <= 0.0) {
		return vayu_cam27_05x_map_logical_zoom(VAYU_C27_LAUNCH_LOGICAL_ZOOM, max_zoom);
	}
	return vayu_cam27_05x_map_logical_zoom(display_zoom / VAYU_C27_DISPLAY_MULTIPLIER, max_zoom);
}

static inline struct vayu_cam27_05x_sensor_switch
vayu_cam27_05x_map_front_camera(void)
{
	struct vayu_cam27_05x_sensor_switch sw;
	sw.role_index = VAYU_C27_ROLE_FRONT;
	sw.hw_sensor_id = VAYU_C27_HW_S5K3T2;
	sw.logical_zoom = 1.0;
	sw.display_zoom = 1.0;
	sw.digital_zoom = 1.0f;
	return sw;
}

static inline struct vayu_cam27_05x_sensor_switch
vayu_cam27_05x_launch_default(void)
{
	return vayu_cam27_05x_map_logical_zoom(VAYU_C27_LAUNCH_LOGICAL_ZOOM, VAYU_C27_MAX_ZOOM_PHOTO);
}

/* ---- 7. cameracaptured FigCaptureSource DualWide & Rear classifiers ---------------------- */

static inline bool
vayu_cam27_05x_is_dualwide_fcs_dict(const char *uid, int device_type)
{
	if (uid != NULL && vayu_c27_cstr_contains(uid, "built-in_video:6")) {
		return true;
	}
	return device_type == VAYU_C27_FCS_DEVTYPE_DUAL_WIDE ||
	       device_type == VAYU_C27_FCS_DEVTYPE_DUAL;
}

static inline bool
vayu_cam27_05x_is_rear_fcs_source(const char *uid, int av_position)
{
	if (av_position == (int)VAYU_C27_AVPOS_FRONT) {
		return false;
	}
	if (uid != NULL && vayu_c27_cstr_contains(uid, "built-in_video:1")) {
		return false; /* Front Selfie S5K3T2 */
	}
	return av_position == (int)VAYU_C27_AVPOS_BACK ||
	       (uid != NULL && (vayu_c27_cstr_contains(uid, "built-in_video:0") ||
	                        vayu_c27_cstr_contains(uid, "built-in_video:2") ||
	                        vayu_c27_cstr_contains(uid, "built-in_video:6")));
}

/* ---- 8. Lens IPC serializer / parser (Camera.app <-> cameracaptured) --------------------- */

/*
 * Wire format: "<hw_sensor_id> <dig_x100>\n" (e.g. "3 100\n" for OV8856 0.5x, "1 100\n" for IMX582 1x).
 * Pure integer decimal encoding avoids locale/float formatting issues in freestanding code.
 */
static inline size_t
vayu_cam27_05x_format_lens_ipc(uint32_t hw_sensor_id, float digital_zoom, char *buf, size_t cap)
{
	if (buf == NULL || cap < 16u) return 0u;
	if (hw_sensor_id != VAYU_C27_HW_IMX582 && hw_sensor_id != VAYU_C27_HW_OV8856 &&
	    hw_sensor_id != VAYU_C27_HW_S5K3T2) {
		hw_sensor_id = VAYU_C27_HW_IMX582;
	}
	double dz = (double)digital_zoom;
	if (!vayu_c27_is_finite(dz) || dz < 1.0) dz = 1.0;
	if (dz > 20.0) dz = 20.0;
	uint32_t dz_x100 = (uint32_t)(dz * 100.0 + 0.5);

	char tmp[24];
	size_t n = 0u;
	buf[0] = (char)('0' + hw_sensor_id);
	buf[1] = ' ';
	size_t pos = 2u;
	if (dz_x100 == 0u) {
		tmp[n++] = '0';
	} else {
		while (dz_x100 > 0u && n < sizeof(tmp)) {
			tmp[n++] = (char)('0' + (dz_x100 % 10u));
			dz_x100 /= 10u;
		}
	}
	if (pos + n + 2u > cap) {
		buf[0] = '\0';
		return 0u;
	}
	while (n > 0u) {
		buf[pos++] = tmp[--n];
	}
	buf[pos++] = '\n';
	buf[pos] = '\0';
	return pos;
}

static inline bool
vayu_cam27_05x_parse_lens_ipc(const char *buf, size_t len,
    uint32_t *hw_sensor_out, float *dig_zoom_out)
{
	if (buf == NULL || len < 3u || hw_sensor_out == NULL || dig_zoom_out == NULL) {
		return false;
	}
	size_t i = 0u;
	while (i < len && vayu_c27_is_space(buf[i])) i++;
	if (i >= len || buf[i] < '1' || buf[i] > '3') return false;
	uint32_t hw = (uint32_t)(buf[i] - '0');
	i++;
	if (i >= len || !vayu_c27_is_space(buf[i])) return false;
	while (i < len && vayu_c27_is_space(buf[i])) i++;
	if (i >= len || buf[i] < '0' || buf[i] > '9') return false;
	uint32_t dz_x100 = 0u;
	while (i < len && buf[i] >= '0' && buf[i] <= '9') {
		if (dz_x100 <= 100000u) {
			dz_x100 = dz_x100 * 10u + (uint32_t)(buf[i] - '0');
		}
		i++;
	}
	if (dz_x100 < 100u) dz_x100 = 100u;
	if (dz_x100 > 2000u) dz_x100 = 2000u;
	*hw_sensor_out = hw;
	*dig_zoom_out = (float)dz_x100 / 100.0f;
	return true;
}

/* ---- 9. Cmdline token cost helper for F47-09 budget verification ------------------------- */

struct vayu_cam27_cmdline_cost {
	size_t cam27_05x_token_bytes;   /* " vayu_cam27_05x=1" = 17 B */
	size_t sweetinject_delta_bytes; /* 0 B (merged via vayu-preboot into kern.exec_inject!) */
	size_t full_cam27_group_bytes;  /* All 9 tokens if added from scratch */
	size_t savings_drop_camera6;    /* 14 B saved if redundant " vayu_camera=6" omitted */
};

static inline struct vayu_cam27_cmdline_cost
vayu_cam27_05x_cmdline_cost_info(void)
{
	struct vayu_cam27_cmdline_cost c;
	/* " vayu_cam27_05x=1" -> 1 space + 16 chars = 17 B */
	c.cam27_05x_token_bytes = 17u;
	/* vayu-preboot Action CAM05X merges into kern.exec_inject at runtime -> 0 B cmdline */
	c.sweetinject_delta_bytes = 0u;
	/*
	 * Full 9-token set (with leading space each):
	 *   " vayu_cam27=1" (13) + " vayu_camera=6" (14) + " vayu_camera_xnu_tlmm=1" (23) +
	 *   " vayu_cam_pins=1" (16) + " vayu_cam_uw=1" (14) + " vayu_cam_uw_pin=1" (18) +
	 *   " vayu_cam27_smmu_free=1" (23) + " vayu_cam27_f39=1" (17) + " vayu_cam27_05x=1" (17)
	 * = 155 B (or 141 B when omitting redundant vayu_camera=6, implied by vayu_cam27=1 + xnu_tlmm=1).
	 */
	c.full_cam27_group_bytes = 155u;
	c.savings_drop_camera6 = 14u;
	return c;
}

#endif /* VAYU_CAM27_05X_F47_LOGIC_H */
