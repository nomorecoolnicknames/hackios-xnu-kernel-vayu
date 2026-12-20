/*
 * cam_05x_ui_logic.h: HakiOS F41-02 iOS 16.5 Camera 0.5x|1x DualWide UI,
 * fast preview downscale, shutter capture routing, and SDP camera exemption.
 *
 * Pure C11 + optional ARM64 NEON (define CAMERA_ISP_NO_NEON for bit-exact scalar
 * cross-validation on host). Zero Apple/iOS headers required.
 *
 * Strictly opt-in behind default-off (=0) boot arguments:
 *   vayu_cam_05x_f41=1          Umbrella flag enabling all F41-02 fixes:
 *                               - Full CAMCaptureCapabilities 0.5x|1x zoom platter &
 *                                 zoomDialStyle=1 ivar+method hook in Camera.app
 *                               - Fast Q10+NEON full-sensor->preview NV12 downscaler
 *                                 (eliminates slow scalar fallback on 12MP/8MP/5MP frames)
 *                               - DualWide zero-black-screen state sync &
 *                                 StillImageCaptureNow active-sensor routing + deadline
 *                               - OV8856 bin0 (1632x1224 @ 60fps) preview mode preference
 *                               - Kernel SDP camera exemption (battery >= 15% floor)
 *   vayu_cam_05x_platter=0|1    Override Camera.app platter+ivar hook independently
 *   vayu_cam_fast_preview=0|1   Override fast preview downscaler independently
 *   vayu_cam_uw_preview_bin0=0|1 Override OV8856 bin0 preview preference independently
 *   vayu_sdp_cam_exempt=0|1     Override kernel SDP hold camera exemption independently
 */
#ifndef VAYU_CAM_05X_UI_LOGIC_H
#define VAYU_CAM_05X_UI_LOGIC_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__ARM_NEON) && !defined(CAMERA_ISP_NO_NEON)
#include <arm_neon.h>
#define VAYU_F41_NEON 1
#else
#define VAYU_F41_NEON 0
#endif

/* ---- 0. Constants matching iOS 16.5 CameraUI (20F66) & vayu_camera.c -------------------- */

#define VAYU_F41_SENSOR_IMX582  1   /* Rear Wide 48MP Quad-Bayer (12MP binned, RGGB) */
#define VAYU_F41_SENSOR_S5K3T2  2   /* Front 20MP (GRBG) */
#define VAYU_F41_SENSOR_OV8856  3   /* Rear UltraWide 8MP (BGGR, CSIPHY0 2-lane) */

/* CAMCaptureDevice enum values verified from CameraUI 20F66 @ 0x1da772450 */
enum vayu_cam_ui_device {
	VAYU_CAM_DEV_BACK_AUTO       = 0,
	VAYU_CAM_DEV_FRONT_AUTO      = 1,
	VAYU_CAM_DEV_BACK_WIDE       = 2,
	VAYU_CAM_DEV_BACK_TELEPHOTO  = 3,
	VAYU_CAM_DEV_BACK_DUAL       = 4,
	VAYU_CAM_DEV_BACK_SUPERWIDE  = 5,
	VAYU_CAM_DEV_BACK_WIDEDUAL   = 6,
	VAYU_CAM_DEV_BACK_TRIPLE     = 7,
	VAYU_CAM_DEV_FRONT_WIDE      = 8,
	VAYU_CAM_DEV_FRONT_PEARL     = 9,
	VAYU_CAM_DEV_FRONT_SUPERWIDE = 10,
};

/* CAMCaptureMode enum values (CameraUI 20F66) */
enum vayu_cam_ui_mode {
	VAYU_CAM_MODE_PHOTO     = 0,
	VAYU_CAM_MODE_VIDEO     = 1,
	VAYU_CAM_MODE_SLOMO     = 2,
	VAYU_CAM_MODE_PANO      = 3,
	VAYU_CAM_MODE_SQUARE    = 4,
	VAYU_CAM_MODE_TIMELAPSE = 5,
	VAYU_CAM_MODE_PORTRAIT  = 6,
	VAYU_CAM_MODE_CINEMATIC = 7,
};

#define VAYU_CAM_POS_BACK  0
#define VAYU_CAM_POS_FRONT 1

#define VAYU_F41_DW_HYST_LOW_Z       1.65f
#define VAYU_F41_DW_HYST_HIGH_Z      1.90f
#define VAYU_F41_DW_SNAP_UW_MAX      1.05f
#define VAYU_F41_DW_SNAP_WIDE_MIN    1.95f
#define VAYU_F41_DW_DEBOUNCE_MS      120u
#define VAYU_F41_STILL_DEADLINE_MS   1200u
#define VAYU_F41_SDP_MIN_BATT_PCT    15u

/* ---- 1. Boot-arg parser (token-boundary safe, 4096+ byte cmdline safe) ------------------ */

struct vayu_cam_05x_f41_cfg {
	bool umbrella_f41;      /* vayu_cam_05x_f41=1 (default 0) */
	bool cam_05x;           /* vayu_cam_05x=1 (default 0) */
	bool ui_platter_hook;   /* Camera.app full CAMCaptureCapabilities platter+ivar hook */
	bool fast_preview;      /* Fast Q10+NEON full-sensor -> preview downscaler */
	bool uw_preview_bin0;   /* Keep OV8856 in bin0 (1632x1224 @ 60fps) during preview */
	bool still_route_fix;   /* DualWide StillImageCaptureNow routing + bounded deadline */
	bool sdp_cam_exempt;    /* Exempt active camera from 300 MHz SDP hold (batt >= 15%) */
};

static inline bool
vayu_f41_parse_arg_long(const char *args, const char *key, long *out)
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
vayu_cam_05x_f41_cfg_parse(const char *bootargs, struct vayu_cam_05x_f41_cfg *cfg)
{
	long v = 0;

	if (cfg == NULL) {
		return;
	}
	memset(cfg, 0, sizeof(*cfg));
	if (bootargs == NULL) {
		return;
	}
	if (vayu_f41_parse_arg_long(bootargs, "vayu_cam_05x=", &v) && v != 0) {
		cfg->cam_05x = true;
	}
	if (vayu_f41_parse_arg_long(bootargs, "vayu_cam_05x_f41=", &v) && v != 0) {
		cfg->umbrella_f41 = true;
		cfg->ui_platter_hook = true;
		cfg->fast_preview = true;
		cfg->uw_preview_bin0 = true;
		cfg->still_route_fix = true;
		cfg->sdp_cam_exempt = true;
	}
	/* Explicit per-feature overrides always win over umbrella */
	if (vayu_f41_parse_arg_long(bootargs, "vayu_cam_05x_platter=", &v)) {
		cfg->ui_platter_hook = (v != 0);
	}
	if (vayu_f41_parse_arg_long(bootargs, "vayu_cam_fast_preview=", &v)) {
		cfg->fast_preview = (v != 0);
	}
	if (vayu_f41_parse_arg_long(bootargs, "vayu_cam_uw_preview_bin0=", &v)) {
		cfg->uw_preview_bin0 = (v != 0);
	}
	if (vayu_f41_parse_arg_long(bootargs, "vayu_cam_still_fix=", &v)) {
		cfg->still_route_fix = (v != 0);
	}
	if (vayu_f41_parse_arg_long(bootargs, "vayu_sdp_cam_exempt=", &v)) {
		cfg->sdp_cam_exempt = (v != 0);
	}
}

/* ---- 2. iOS 16.5 CameraUI CAMCaptureCapabilities 0.5x | 1x DualWide Policy -------------- */

/*
 * Exact iOS 16.5 (20F66) CAMCaptureCapabilities rules verified from ARM64 disassembly:
 *   - isZoomPlatterSupported (0x1cdd565c4, ivar +0x61 _zoomPlatterSupported): MUST be YES,
 *     otherwise -[CAMZoomControl initWithLayoutStyle:] (0x1cdcc5ae0) never allocates
 *     _buttonPlatter (CAMZoomButtonPlatter) and falls back to legacy D22 single circle button!
 *   - zoomDialStyle (0x1cdd565bc, ivar +0x178 _zoomDialStyle): MUST be 1 (modern iPhone 11+
 *     DualWide platter dial; 0 is legacy iPhone X D22 single-button dial).
 *   - isZoomPlatterSupportedForMode:devicePosition: (0x1cdd550bc): returns YES when
 *     pos == 0 && (mode < 6 || mode == 7), NO for front camera and Portrait (mode 6 unless quadra).
 *   - isWideDualSupportedForMode:devicePosition:videoConfiguration: (0x1cdd547ac):
 *     pos == 0 && (mode == Photo(0) || Video(1) || Square(4) || Timelapse(5)).
 *   - isSuperWideSupportedForMode:devicePosition:videoConfiguration: (0x1cdd54624):
 *     pos == 0 && (mode == Photo(0) || Video(1) || Pano(3) || Square(4) || Timelapse(5)).
 *   - isBackDualSupported / isBackTelephotoSupported / isBackTripleCameraSupported: MUST be NO.
 *   - wideDualCameraSwitchOverZoomFactorForDevicePosition: / superWideToWideZoomFactorForDevicePosition: /
 *     _backWideDualCameraSwitchOverZoomFactor: MUST be 2.0 for back (pos == 0), 1.0 for front.
 *   - superWideDisplayZoomFactor = 0.5, wideDisplayZoomFactor = 1.0.
 *   - _backDualPhotoModeMaximumZoomFactor = 10.0 (-> 10.0 / 2.0 = 5.0x display max in Photo),
 *     _backDualVideoModeMaximumZoomFactor = 6.0  (->  6.0 / 2.0 = 3.0x display max in Video).
 *   - backSuperWideFocalLengthDisplayValue = 13 (13mm), backWideFocalLengthDisplayValue = 26 (26mm).
 */

static inline bool
vayu_cam_05x_is_zoom_platter_supported(void)
{
	return true;
}

static inline long
vayu_cam_05x_zoom_dial_style(void)
{
	return 1;
}

static inline bool
vayu_cam_05x_is_zoom_platter_for_mode_pos(long mode, long pos)
{
	if (pos != VAYU_CAM_POS_BACK) {
		return false;
	}
	/* Matches CameraUI 20F66 @ 0x1cdd550ec: mode < 6 || mode == 7 */
	return (mode >= 0 && mode < 6) || mode == VAYU_CAM_MODE_CINEMATIC;
}

static inline bool
vayu_cam_05x_is_wide_dual_for_mode_pos(long mode, long pos)
{
	if (pos != VAYU_CAM_POS_BACK) {
		return false;
	}
	return mode == VAYU_CAM_MODE_PHOTO ||
	       mode == VAYU_CAM_MODE_VIDEO ||
	       mode == VAYU_CAM_MODE_SQUARE ||
	       mode == VAYU_CAM_MODE_TIMELAPSE;
}

static inline bool
vayu_cam_05x_is_super_wide_for_mode_pos(long mode, long pos)
{
	if (pos != VAYU_CAM_POS_BACK) {
		return false;
	}
	return mode == VAYU_CAM_MODE_PHOTO ||
	       mode == VAYU_CAM_MODE_VIDEO ||
	       mode == VAYU_CAM_MODE_PANO ||
	       mode == VAYU_CAM_MODE_SQUARE ||
	       mode == VAYU_CAM_MODE_TIMELAPSE;
}

static inline double
vayu_cam_05x_switchover_zoom(long pos)
{
	return pos == VAYU_CAM_POS_BACK ? 2.0 : 1.0;
}

static inline double
vayu_cam_05x_max_zoom_for_mode(long mode)
{
	if (mode == VAYU_CAM_MODE_VIDEO || mode == VAYU_CAM_MODE_SLOMO || mode == VAYU_CAM_MODE_TIMELAPSE) {
		return 6.0; /* 6.0 / 2.0 = 3.0x display max */
	}
	return 10.0; /* 10.0 / 2.0 = 5.0x display max (iPhone 11/12/13 DualWide Photo) */
}

static inline long
vayu_cam_05x_preferred_back_device(long mode)
{
	if (vayu_cam_05x_is_wide_dual_for_mode_pos(mode, VAYU_CAM_POS_BACK)) {
		return VAYU_CAM_DEV_BACK_WIDEDUAL;
	}
	return VAYU_CAM_DEV_BACK_WIDE;
}

/*
 * Mirrors +[CAMZoomControlUtilities shouldApplyContinuousZoomForMode:...] (0x1cdca9d10)
 * and -[CAMZoomControl _numberOfZoomPlatterButtonsForZoomFactorCount:] (0x1cdcca068).
 * Returns true if continuous DualWide zoom applies and fills 3 zoom/display points:
 *   zoomFactors        = { 1.0, 2.0, maxZoom }
 *   displayZoomFactors = { 0.5, 1.0, maxZoom / 2.0 }
 *   platter_buttons    = 2  ("0.5x" and "1x")
 */
static inline bool
vayu_cam_05x_compute_zoom_points(long mode, long pos,
    double out_zoom[3], double out_disp[3], unsigned *out_platter_buttons)
{
	if (!vayu_cam_05x_is_wide_dual_for_mode_pos(mode, pos)) {
		if (out_platter_buttons != NULL) {
			*out_platter_buttons = 0;
		}
		return false;
	}
	double sw = vayu_cam_05x_switchover_zoom(pos);
	double zmax = vayu_cam_05x_max_zoom_for_mode(mode);
	if (out_zoom != NULL) {
		out_zoom[0] = 1.0;
		out_zoom[1] = sw;
		out_zoom[2] = zmax;
	}
	if (out_disp != NULL) {
		out_disp[0] = 0.5;
		out_disp[1] = 1.0;
		out_disp[2] = zmax / sw;
	}
	if (out_platter_buttons != NULL) {
		/* Continuous mode (mode==0): count(3) - 1 = 2 platter buttons ("0.5x" and "1x") */
		*out_platter_buttons = vayu_cam_05x_is_zoom_platter_for_mode_pos(mode, pos) ? 2u : 0u;
	}
	return true;
}

/* Canonical CAMCaptureCapabilities ivar patch descriptor (applied via ivar_getOffset at runtime) */
enum vayu_cam_ivar_kind {
	VAYU_IVAR_BOOL = 1,
	VAYU_IVAR_LONG = 2,
	VAYU_IVAR_DOUBLE = 3,
};

struct vayu_cam_ivar_patch {
	const char *name;
	enum vayu_cam_ivar_kind kind;
	int64_t ival;
	double dval;
};

static const struct vayu_cam_ivar_patch vayu_cam_05x_ivar_patches[] = {
	{ "_backSuperWideSupported",                   VAYU_IVAR_BOOL,   1,  0.0 },
	{ "_backWideDualSupported",                    VAYU_IVAR_BOOL,   1,  0.0 },
	{ "_backDualSupported",                        VAYU_IVAR_BOOL,   0,  0.0 },
	{ "_backTelephotoSupported",                   VAYU_IVAR_BOOL,   0,  0.0 },
	{ "_backTripleCameraSupported",                VAYU_IVAR_BOOL,   0,  0.0 },
	{ "_zoomPlatterSupported",                     VAYU_IVAR_BOOL,   1,  0.0 },
	{ "_zoomDialStyle",                            VAYU_IVAR_LONG,   1,  0.0 },
	{ "_superWideDisplayZoomFactor",               VAYU_IVAR_DOUBLE, 0,  0.5 },
	{ "_wideDisplayZoomFactor",                    VAYU_IVAR_DOUBLE, 0,  1.0 },
	{ "__backWideDualCameraSwitchOverZoomFactor",  VAYU_IVAR_DOUBLE, 0,  2.0 },
	{ "__backDualPhotoModeMaximumZoomFactor",      VAYU_IVAR_DOUBLE, 0, 10.0 },
	{ "__backDualVideoModeMaximumZoomFactor",      VAYU_IVAR_DOUBLE, 0,  6.0 },
	{ "_backSuperWideFocalLengthDisplayValue",     VAYU_IVAR_LONG,  13,  0.0 },
	{ "_backWideFocalLengthDisplayValue",          VAYU_IVAR_LONG,  26,  0.0 },
};

#define VAYU_CAM_05X_IVAR_PATCH_COUNT \
	(sizeof(vayu_cam_05x_ivar_patches) / sizeof(vayu_cam_05x_ivar_patches[0]))

/* Helper to apply one ivar patch to raw object storage at verified offset */
static inline void
vayu_cam_05x_apply_ivar_at(void *obj_bytes, ptrdiff_t offset, const struct vayu_cam_ivar_patch *p)
{
	if (obj_bytes == NULL || p == NULL || offset <= 0) {
		return;
	}
	uint8_t *dst = (uint8_t *)obj_bytes + offset;
	if (p->kind == VAYU_IVAR_BOOL) {
		uint8_t b = p->ival ? 1u : 0u;
		memcpy(dst, &b, sizeof(b));
	} else if (p->kind == VAYU_IVAR_LONG) {
		int64_t lv = p->ival;
		memcpy(dst, &lv, sizeof(lv));
	} else if (p->kind == VAYU_IVAR_DOUBLE) {
		double dv = p->dval;
		memcpy(dst, &dv, sizeof(dv));
	}
}

/* ---- 3. Hardened DualWide 0.5x <-> 1x + StillImageCaptureNow State Machine -------------- */

enum vayu_f41_dw_action {
	VAYU_F41_DW_NOOP           = 0,
	VAYU_F41_DW_SWITCH_TO_WIDE = 1,
	VAYU_F41_DW_SWITCH_TO_UW   = 3,
	VAYU_F41_DW_DEBOUNCED      = -1,
};

struct vayu_f41_dw_state {
	bool     dualwide_session;      /* true when RequestStreams asked for both s1 & s3 */
	bool     dualwide_graph_active; /* stays true across internal 0.5x<->1x handoffs (0 black screen!) */
	int      active_sensor;         /* 1 = IMX582 wide, 3 = OV8856 ultrawide */
	bool     stream_started[4];     /* per-sensor graph_running requested by capture graph */
	float    sensor_zoom[4];        /* optical-normalized per-sensor digital zoom */
	uint64_t last_switch_ms;
	uint32_t switch_count;
	uint32_t routed_stills;
};

static inline void
vayu_f41_dw_init(struct vayu_f41_dw_state *st, bool dualwide, int initial_sensor)
{
	if (st == NULL) {
		return;
	}
	memset(st, 0, sizeof(*st));
	st->dualwide_session = dualwide;
	st->active_sensor = (initial_sensor == VAYU_F41_SENSOR_OV8856) ?
	    VAYU_F41_SENSOR_OV8856 : VAYU_F41_SENSOR_IMX582;
	for (int i = 0; i < 4; i++) {
		st->sensor_zoom[i] = 1.0f;
	}
}

static inline float
vayu_f41_dw_digital_zoom(float device_zoom, int sensor, bool dualwide)
{
	float dz;
	if (!isfinite(device_zoom) || device_zoom < 1.0f) {
		device_zoom = 1.0f;
	}
	if (!dualwide) {
		dz = device_zoom;
	} else if (sensor == VAYU_F41_SENSOR_IMX582) {
		/* Wide base zoom is 2.0x in DualWide coordinate space */
		dz = device_zoom * 0.5f;
	} else {
		/* UltraWide base zoom is 1.0x */
		dz = device_zoom;
	}
	if (dz < 1.0f) dz = 1.0f;
	if (dz > 10.0f) dz = 10.0f;
	return dz;
}

static inline void
vayu_f41_dw_on_request_streams(struct vayu_f41_dw_state *st, bool has_wide, bool has_uw)
{
	if (st == NULL) {
		return;
	}
	if (has_wide && has_uw) {
		st->dualwide_session = true;
		if (st->active_sensor != VAYU_F41_SENSOR_IMX582 &&
		    st->active_sensor != VAYU_F41_SENSOR_OV8856) {
			st->active_sensor = VAYU_F41_SENSOR_IMX582;
		}
	} else if (has_uw) {
		st->dualwide_session = false;
		st->active_sensor = VAYU_F41_SENSOR_OV8856;
	} else if (has_wide) {
		st->dualwide_session = false;
		st->active_sensor = VAYU_F41_SENSOR_IMX582;
	}
}

static inline void
vayu_f41_dw_on_stream_start(struct vayu_f41_dw_state *st, int sensor)
{
	if (st == NULL || sensor < 1 || sensor > 3) {
		return;
	}
	st->stream_started[sensor] = true;
	if (sensor == VAYU_F41_SENSOR_IMX582 || sensor == VAYU_F41_SENSOR_OV8856) {
		if (st->dualwide_session) {
			st->dualwide_graph_active = true;
		} else {
			st->active_sensor = sensor;
		}
	}
}

/*
 * internal_handoff == true when stream_begin_locked stops the old sensor to start the new one:
 * keep dualwide_graph_active = true so the incoming sensor ALWAYS receives graph_running = true!
 * internal_handoff == false when capture graph explicitly stops a stream.
 */
static inline void
vayu_f41_dw_on_stream_stop(struct vayu_f41_dw_state *st, int sensor, bool internal_handoff)
{
	if (st == NULL || sensor < 1 || sensor > 3) {
		return;
	}
	if (!internal_handoff) {
		st->stream_started[sensor] = false;
		if (!st->stream_started[VAYU_F41_SENSOR_IMX582] &&
		    !st->stream_started[VAYU_F41_SENSOR_OV8856]) {
			st->dualwide_graph_active = false;
		}
	}
}

static inline bool
vayu_f41_dw_rear_should_run(const struct vayu_f41_dw_state *st)
{
	if (st == NULL) {
		return false;
	}
	return st->dualwide_graph_active ||
	       st->stream_started[VAYU_F41_SENSOR_IMX582] ||
	       st->stream_started[VAYU_F41_SENSOR_OV8856];
}

static inline enum vayu_f41_dw_action
vayu_f41_dw_on_zoom(struct vayu_f41_dw_state *st, int stream_sensor, float device_zoom,
    uint64_t now_ms, float *digital_zoom_out)
{
	if (st == NULL) {
		if (digital_zoom_out) *digital_zoom_out = 1.0f;
		return VAYU_F41_DW_NOOP;
	}
	if (stream_sensor != VAYU_F41_SENSOR_IMX582 && stream_sensor != VAYU_F41_SENSOR_OV8856) {
		float dz = vayu_f41_dw_digital_zoom(device_zoom, stream_sensor, false);
		if (stream_sensor >= 0 && stream_sensor < 4) st->sensor_zoom[stream_sensor] = dz;
		if (digital_zoom_out) *digital_zoom_out = dz;
		return VAYU_F41_DW_NOOP;
	}
	if (!st->dualwide_session) {
		float dz = vayu_f41_dw_digital_zoom(device_zoom, stream_sensor, false);
		st->sensor_zoom[stream_sensor] = dz;
		if (digital_zoom_out) *digital_zoom_out = dz;
		return VAYU_F41_DW_NOOP;
	}

	int cur = st->active_sensor;
	int want = cur;
	bool snap = false;

	if (cur == VAYU_F41_SENSOR_IMX582 && device_zoom < VAYU_F41_DW_HYST_LOW_Z) {
		want = VAYU_F41_SENSOR_OV8856;
		snap = (device_zoom <= VAYU_F41_DW_SNAP_UW_MAX);
	} else if (cur == VAYU_F41_SENSOR_OV8856 && device_zoom >= VAYU_F41_DW_HYST_HIGH_Z) {
		want = VAYU_F41_SENSOR_IMX582;
		snap = (device_zoom >= VAYU_F41_DW_SNAP_WIDE_MIN);
	}

	if (want != cur) {
		if (!snap && st->last_switch_ms != 0 &&
		    now_ms >= st->last_switch_ms &&
		    (now_ms - st->last_switch_ms) < VAYU_F41_DW_DEBOUNCE_MS) {
			float dz = vayu_f41_dw_digital_zoom(device_zoom, cur, true);
			st->sensor_zoom[cur] = dz;
			if (digital_zoom_out) *digital_zoom_out = dz;
			return VAYU_F41_DW_DEBOUNCED;
		}
		st->sensor_zoom[cur] = 1.0f;
		st->active_sensor = want;
		st->last_switch_ms = now_ms;
		st->switch_count++;
		float dz = vayu_f41_dw_digital_zoom(device_zoom, want, true);
		st->sensor_zoom[want] = dz;
		if (digital_zoom_out) *digital_zoom_out = dz;
		return want == VAYU_F41_SENSOR_IMX582 ?
		    VAYU_F41_DW_SWITCH_TO_WIDE : VAYU_F41_DW_SWITCH_TO_UW;
	}

	float dz = vayu_f41_dw_digital_zoom(device_zoom, cur, true);
	st->sensor_zoom[cur] = dz;
	if (digital_zoom_out) *digital_zoom_out = dz;
	return VAYU_F41_DW_NOOP;
}

static inline enum vayu_f41_dw_action
vayu_f41_dw_on_sync_group(struct vayu_f41_dw_state *st, bool has_wide, bool has_uw,
    int master_sensor, uint64_t now_ms)
{
	int want = 0;

	if (st == NULL) {
		return VAYU_F41_DW_NOOP;
	}
	if (has_wide && !has_uw) {
		want = VAYU_F41_SENSOR_IMX582;
	} else if (has_uw && !has_wide) {
		want = VAYU_F41_SENSOR_OV8856;
	} else if (has_wide && has_uw &&
	           (master_sensor == VAYU_F41_SENSOR_IMX582 || master_sensor == VAYU_F41_SENSOR_OV8856)) {
		want = master_sensor;
	}
	if (want == 0 || want == st->active_sensor) {
		return VAYU_F41_DW_NOOP;
	}
	st->sensor_zoom[st->active_sensor] = 1.0f;
	st->active_sensor = want;
	st->last_switch_ms = now_ms;
	st->switch_count++;
	return want == VAYU_F41_SENSOR_IMX582 ?
	    VAYU_F41_DW_SWITCH_TO_WIDE : VAYU_F41_DW_SWITCH_TO_UW;
}

/*
 * DualWide StillImageCaptureNow routing:
 * When Camera.app taps shutter in DualWide mode, BWStillImageCoordinatorNode may send
 * StillImageCaptureNow to the SynchronizationMaster (Wide, sensor 1) even while UltraWide
 * (sensor 3) is actively streaming (0.5x), or to an inactive slave stream.
 * Returns the sensor ID that MUST receive stills_wanted++ so the capture is NEVER dropped!
 */
static inline int
vayu_f41_dw_route_still_capture(struct vayu_f41_dw_state *st, int addressed_sensor,
    bool addressed_running, bool active_running)
{
	if (st == NULL || !st->dualwide_session) {
		return addressed_sensor;
	}
	if (addressed_sensor != VAYU_F41_SENSOR_IMX582 &&
	    addressed_sensor != VAYU_F41_SENSOR_OV8856) {
		return addressed_sensor;
	}
	if (addressed_running) {
		return addressed_sensor;
	}
	if (active_running &&
	    (st->active_sensor == VAYU_F41_SENSOR_IMX582 ||
	     st->active_sensor == VAYU_F41_SENSOR_OV8856)) {
		st->routed_stills++;
		return st->active_sensor;
	}
	return st->active_sensor;
}

/*
 * Bounded still AF + bracket deadline policy:
 * - Never add an extra 2-frame af.hold penalty after still_af_ms timeout.
 * - If a still capture has waited >= VAYU_F41_STILL_DEADLINE_MS (1200 ms), force immediate
 *   single-frame delivery so shutter tap ALWAYS saves a JPEG even on dark/slow scenes.
 */
static inline bool
vayu_f41_still_deadline_exceeded(uint64_t asked_at_ms, uint64_t now_ms, uint32_t deadline_ms)
{
	if (asked_at_ms == 0 || now_ms < asked_at_ms) {
		return false;
	}
	if (deadline_ms == 0) {
		deadline_ms = VAYU_F41_STILL_DEADLINE_MS;
	}
	return (now_ms - asked_at_ms) >= (uint64_t)deadline_ms;
}

/* Keep OV8856 (sensor 3) in fast 60 fps bin0 (1632x1224, 2.5 MB) for preview unless still asked */
static inline bool
vayu_f41_prefer_uw_bin0(uint32_t sensor, bool still_wanted, bool uw_preview_bin0_enabled)
{
	return uw_preview_bin0_enabled && sensor == VAYU_F41_SENSOR_OV8856 && !still_wanted;
}

/* ---- 4. Kernel SDP-vs-Camera CPU Hold Exemption Policy ---------------------------------- */

/*
 * Evaluates whether thermal.sdp_hold should clamp CPU clusters to level 2 (300/710/825 MHz).
 * - When sdp_cam_exempt == false (default): preserves exact legacy behavior (returns sdp_hold).
 * - When sdp_cam_exempt == true: exempts active camera streaming (cam_hold_active == true)
 *   as long as battery_pct >= VAYU_F41_SDP_MIN_BATT_PCT (15%) safety floor.
 */
static inline bool
vayu_f41_sdp_should_hold(bool sdp_hold, bool cam_hold_active, uint32_t battery_pct, bool sdp_cam_exempt)
{
	if (!sdp_hold) {
		return false;
	}
	if (sdp_cam_exempt && cam_hold_active && battery_pct >= VAYU_F41_SDP_MIN_BATT_PCT) {
		return false;
	}
	return true;
}

/* ---- 5. Fast Q10 + ARM64 NEON Full-Sensor -> Preview NV12 Downscaler -------------------- */

/*
 * Replaces the slow scalar isp_render_nv12() fallback triggered in camera_isp.c:1636 whenever
 * a sensor runs in full stills mode (4000x3000 IMX582 -> cells 2000x1500, 3264x2448 OV8856 ->
 * cells 1632x1224, 2592x1944 S5K3T2 -> cells 1296x972) and preview output is smaller
 * (e.g. 1440x1080 or 1280x960 -> cw >= width || ch >= height).
 *
 * Optimizations vs legacy scalar render_line():
 *   1. Integer 16.16 fixed-point Bayer cell coordinate lookup (zero per-pixel float math).
 *   2. LSC grid evaluated into a 256-entry row gain table in Q8 (1x per output row, not per pixel).
 *   3. Q10 fixed-point 3x3 CCM (pre-folded with WB, digital gain, and LUT_WHITE/WHITE).
 *   4. Direct 4096-entry gamma LUT lookup.
 *   5. ARM64 NEON (vld3q_u8 + vmull_u8 + vrshrn_n_u16) 16-pixel-wide NV12 Y+UV pack,
 *      with bit-exact scalar fallback under -DCAMERA_ISP_NO_NEON.
 */

struct vayu_f41_preview_params {
	uint32_t       src_w;          /* RAW10 width (even) */
	uint32_t       src_h;          /* RAW10 height (even) */
	uint32_t       src_stride;     /* RAW10 row stride in bytes */
	uint32_t       bayer;          /* 0=RGGB, 1=GRBG, 2=GBRG, 3=BGGR */
	uint32_t       black;          /* black level (e.g. 64) */
	float          ccm[3][3];      /* camera RGB -> linear sRGB */
	float          wb[3];          /* R, G, B white-balance gains */
	float          digital;        /* digital gain */
	float          zoom;           /* >= 1.0 */
	bool           turned;         /* 180-degree rotation */
	bool           video_range;    /* false = 420f full range, true = 420v video range */
	bool           lsc_on;
	uint32_t       lsc_w;          /* LSC grid width (<= 32) */
	uint32_t       lsc_h;          /* LSC grid height (<= 32) */
	const float   *lsc_r;          /* lsc_w * lsc_h */
	const float   *lsc_g;          /* lsc_w * lsc_h */
	const float   *lsc_b;          /* lsc_w * lsc_h */
	const uint8_t *gamma;          /* 4096-entry sRGB gamma table */
};

static inline void
vayu_f41_bayer_rb(uint32_t bayer, int *r_idx, int *b_idx)
{
	/* cell indices: 0=(0,0) 1=(0,1) 2=(1,0) 3=(1,1) */
	switch (bayer & 3u) {
	case 0: *r_idx = 0; *b_idx = 3; break; /* RGGB */
	case 1: *r_idx = 1; *b_idx = 2; break; /* GRBG */
	case 2: *r_idx = 2; *b_idx = 1; break; /* GBRG */
	default: *r_idx = 3; *b_idx = 0; break; /* BGGR */
	}
}

static inline uint16_t
vayu_f41_raw10_px(const uint8_t *row, uint32_t x)
{
	const uint8_t *g = row + (x >> 2) * 5u;
	uint32_t k = x & 3u;
	return (uint16_t)(((uint32_t)g[k] << 2) | ((g[4] >> (2u * k)) & 3u));
}

static inline void
vayu_f41_sample_cell_q0(const uint8_t *raw, uint32_t stride, uint32_t cx, uint32_t cy,
    int black, int r_idx, int b_idx, int32_t *out_r, int32_t *out_g, int32_t *out_b)
{
	const uint8_t *r0 = raw + (size_t)(cy * 2u) * stride;
	const uint8_t *r1 = r0 + stride;
	uint32_t px = cx * 2u;
	int v[4];

	v[0] = (int)vayu_f41_raw10_px(r0, px) - black;
	v[1] = (int)vayu_f41_raw10_px(r0, px + 1u) - black;
	v[2] = (int)vayu_f41_raw10_px(r1, px) - black;
	v[3] = (int)vayu_f41_raw10_px(r1, px + 1u) - black;
	for (int i = 0; i < 4; i++) {
		if (v[i] < 0) v[i] = 0;
	}
	int gsum = 0;
	for (int i = 0; i < 4; i++) {
		if (i != r_idx && i != b_idx) gsum += v[i];
	}
	*out_r = v[r_idx];
	*out_g = (gsum + 1) >> 1;
	*out_b = v[b_idx];
}

static inline void
vayu_f41_crop_cells(const struct vayu_f41_preview_params *p, uint32_t out_w, uint32_t out_h,
    uint32_t *x0, uint32_t *y0, uint32_t *cw, uint32_t *ch)
{
	uint32_t cells_w = p->src_w / 2u;
	uint32_t cells_h = p->src_h / 2u;
	float z = (p->zoom >= 1.0f && isfinite(p->zoom)) ? p->zoom : 1.0f;
	uint32_t w = cells_w, h = cells_h;

	if ((uint64_t)cells_w * out_h > (uint64_t)out_w * cells_h) {
		w = (uint32_t)(((uint64_t)cells_h * out_w) / out_h);
	} else {
		h = (uint32_t)(((uint64_t)cells_w * out_h) / out_w);
	}
	w = (uint32_t)((float)w / z + 0.5f);
	h = (uint32_t)((float)h / z + 0.5f);
	if (w < 2u) w = 2u;
	if (h < 2u) h = 2u;
	if (w > cells_w) w = cells_w;
	if (h > cells_h) h = cells_h;
	*cw = w;
	*ch = h;
	*x0 = (cells_w - w) / 2u;
	*y0 = (cells_h - h) / 2u;
}

static inline void
vayu_f41_eval_lsc_row_q8(const struct vayu_f41_preview_params *p, uint32_t cy,
    uint32_t cells_h, uint16_t lsc_row[3][32])
{
	if (!p->lsc_on || p->lsc_w < 2u || p->lsc_h < 2u || p->lsc_w > 32u || p->lsc_h > 32u ||
	    p->lsc_r == NULL || p->lsc_g == NULL || p->lsc_b == NULL) {
		for (uint32_t i = 0; i < 32u; i++) {
			lsc_row[0][i] = 256u;
			lsc_row[1][i] = 256u;
			lsc_row[2][i] = 256u;
		}
		return;
	}
	float v = (cells_h > 1u) ? ((float)cy / (float)(cells_h - 1u)) : 0.0f;
	float fy = v * (float)(p->lsc_h - 1u);
	uint32_t y0 = (uint32_t)fy;
	if (y0 >= p->lsc_h - 1u) y0 = p->lsc_h - 2u;
	float ty = fy - (float)y0;
	if (ty < 0.0f) ty = 0.0f;
	if (ty > 1.0f) ty = 1.0f;
	uint32_t y1 = y0 + 1u;

	for (uint32_t gx = 0; gx < p->lsc_w; gx++) {
		float gr = p->lsc_r[y0 * p->lsc_w + gx] * (1.0f - ty) + p->lsc_r[y1 * p->lsc_w + gx] * ty;
		float gg = p->lsc_g[y0 * p->lsc_w + gx] * (1.0f - ty) + p->lsc_g[y1 * p->lsc_w + gx] * ty;
		float gb = p->lsc_b[y0 * p->lsc_w + gx] * (1.0f - ty) + p->lsc_b[y1 * p->lsc_w + gx] * ty;
		int ir = (int)(gr * 256.0f + 0.5f);
		int ig = (int)(gg * 256.0f + 0.5f);
		int ib = (int)(gb * 256.0f + 0.5f);
		lsc_row[0][gx] = (uint16_t)(ir < 0 ? 0 : ir > 4095 ? 4095 : ir);
		lsc_row[1][gx] = (uint16_t)(ig < 0 ? 0 : ig > 4095 ? 4095 : ig);
		lsc_row[2][gx] = (uint16_t)(ib < 0 ? 0 : ib > 4095 ? 4095 : ib);
	}
}

/* Bit-exact BT.601 RGB888 pair -> NV12 Y + UV (NEON 16-px / scalar bit-exact!) */
static inline void
vayu_f41_rgb_pair_to_nv12(const uint8_t *rgb0, const uint8_t *rgb1, uint32_t width,
    uint8_t *y0, uint8_t *y1, uint8_t *uv, bool video_range)
{
	/*
	 * Exact Q8 integer BT.601 coefficients:
	 *   Full (420f):  Y  = ( 77*R + 150*G +  29*B + 128) >> 8
	 *                 Cb = (-43*R -  85*G + 128*B + 128) >> 8 + 128
	 *                 Cr = (128*R - 107*G -  21*B + 128) >> 8 + 128
	 *   Video (420v): Y  = ( 66*R + 129*G +  25*B + 128) >> 8 + 16
	 *                 Cb = (-38*R -  74*G + 112*B + 128) >> 8 + 128
	 *                 Cr = (112*R -  94*G -  18*B + 128) >> 8 + 128
	 */
	const uint8_t yr = video_range ? 66u : 77u;
	const uint8_t yg = video_range ? 129u : 150u;
	const uint8_t yb = video_range ? 25u : 29u;
	const uint16_t ybias = video_range ? (128u + (16u << 8)) : 128u;
	const int16_t ur = video_range ? -38 : -43;
	const int16_t ug = video_range ? -74 : -85;
	const int16_t ub = video_range ? 112 : 128;
	const int16_t vr = video_range ? 112 : 128;
	const int16_t vg = video_range ? -94 : -107;
	const int16_t vb = video_range ? -18 : -21;

	uint32_t x = 0;

#if VAYU_F41_NEON
	const uint8x8_t v_yr = vdup_n_u8(yr);
	const uint8x8_t v_yg = vdup_n_u8(yg);
	const uint8x8_t v_yb = vdup_n_u8(yb);
	const uint16x8_t v_ybias = vdupq_n_u16(ybias);
	const int16x4_t v_ur = vdup_n_s16(ur);
	const int16x4_t v_ug = vdup_n_s16(ug);
	const int16x4_t v_ub = vdup_n_s16(ub);
	const int16x4_t v_vr = vdup_n_s16(vr);
	const int16x4_t v_vg = vdup_n_s16(vg);
	const int16x4_t v_vb = vdup_n_s16(vb);
	const int32x4_t v_128_32 = vdupq_n_s32(128);
	const int16x8_t v_128 = vdupq_n_s16(128);
	const int16x8_t v_0 = vdupq_n_s16(0);
	const int16x8_t v_255 = vdupq_n_s16(255);

	for (; x + 16u <= width; x += 16u) {
		uint8x16x3_t p0 = vld3q_u8(rgb0 + 3u * x);
		uint8x16x3_t p1 = vld3q_u8(rgb1 + 3u * x);

		/* Row 0 Y */
		uint16x8_t y0_lo = vmlal_u8(vmlal_u8(vmlal_u8(v_ybias, vget_low_u8(p0.val[0]), v_yr),
		    vget_low_u8(p0.val[1]), v_yg), vget_low_u8(p0.val[2]), v_yb);
		uint16x8_t y0_hi = vmlal_u8(vmlal_u8(vmlal_u8(v_ybias, vget_high_u8(p0.val[0]), v_yr),
		    vget_high_u8(p0.val[1]), v_yg), vget_high_u8(p0.val[2]), v_yb);
		vst1q_u8(y0 + x, vcombine_u8(vqshrn_n_u16(y0_lo, 8), vqshrn_n_u16(y0_hi, 8)));

		if (y1 != NULL) {
			uint16x8_t y1_lo = vmlal_u8(vmlal_u8(vmlal_u8(v_ybias, vget_low_u8(p1.val[0]), v_yr),
			    vget_low_u8(p1.val[1]), v_yg), vget_low_u8(p1.val[2]), v_yb);
			uint16x8_t y1_hi = vmlal_u8(vmlal_u8(vmlal_u8(v_ybias, vget_high_u8(p1.val[0]), v_yr),
			    vget_high_u8(p1.val[1]), v_yg), vget_high_u8(p1.val[2]), v_yb);
			vst1q_u8(y1 + x, vcombine_u8(vqshrn_n_u16(y1_lo, 8), vqshrn_n_u16(y1_hi, 8)));
		}

		/* 2x2 box average of R, G, B -> 8 chroma pairs (32-bit MAC: zero int16 overflow at RGB=255!) */
		uint16x8_t rs = vaddq_u16(vpaddlq_u8(p0.val[0]), vpaddlq_u8(p1.val[0]));
		uint16x8_t gs = vaddq_u16(vpaddlq_u8(p0.val[1]), vpaddlq_u8(p1.val[1]));
		uint16x8_t bs = vaddq_u16(vpaddlq_u8(p0.val[2]), vpaddlq_u8(p1.val[2]));
		int16x8_t ra = vreinterpretq_s16_u16(vrshrq_n_u16(rs, 2));
		int16x8_t ga = vreinterpretq_s16_u16(vrshrq_n_u16(gs, 2));
		int16x8_t ba = vreinterpretq_s16_u16(vrshrq_n_u16(bs, 2));

		int32x4_t u_lo = vmlal_s16(vmlal_s16(vmlal_s16(v_128_32, vget_low_s16(ra), v_ur),
		    vget_low_s16(ga), v_ug), vget_low_s16(ba), v_ub);
		int32x4_t u_hi = vmlal_s16(vmlal_s16(vmlal_s16(v_128_32, vget_high_s16(ra), v_ur),
		    vget_high_s16(ga), v_ug), vget_high_s16(ba), v_ub);
		int32x4_t v_lo = vmlal_s16(vmlal_s16(vmlal_s16(v_128_32, vget_low_s16(ra), v_vr),
		    vget_low_s16(ga), v_vg), vget_low_s16(ba), v_vb);
		int32x4_t v_hi = vmlal_s16(vmlal_s16(vmlal_s16(v_128_32, vget_high_s16(ra), v_vr),
		    vget_high_s16(ga), v_vg), vget_high_s16(ba), v_vb);

		int16x8_t u = vaddq_s16(vcombine_s16(vshrn_n_s32(u_lo, 8), vshrn_n_s32(u_hi, 8)), v_128);
		int16x8_t v = vaddq_s16(vcombine_s16(vshrn_n_s32(v_lo, 8), vshrn_n_s32(v_hi, 8)), v_128);
		u = vmaxq_s16(vminq_s16(u, v_255), v_0);
		v = vmaxq_s16(vminq_s16(v, v_255), v_0);
		uint8x8x2_t uv_pair;
		uv_pair.val[0] = vmovn_u16(vreinterpretq_u16_s16(u));
		uv_pair.val[1] = vmovn_u16(vreinterpretq_u16_s16(v));
		vst2_u8(uv + x, uv_pair);
	}
#endif

	for (; x < width; x += 2u) {
		uint32_t x1 = (x + 1u < width) ? (x + 1u) : x;
		for (uint32_t j = 0; j < 2u && (x + j) < width; j++) {
			uint32_t xx = x + j;
			uint32_t r0v = rgb0[3u * xx + 0u], g0v = rgb0[3u * xx + 1u], b0v = rgb0[3u * xx + 2u];
			uint32_t yv0 = ((uint32_t)yr * r0v + (uint32_t)yg * g0v + (uint32_t)yb * b0v + ybias) >> 8;
			y0[xx] = (uint8_t)(yv0 > 255u ? 255u : yv0);
			if (y1 != NULL) {
				uint32_t r1v = rgb1[3u * xx + 0u], g1v = rgb1[3u * xx + 1u], b1v = rgb1[3u * xx + 2u];
				uint32_t yv1 = ((uint32_t)yr * r1v + (uint32_t)yg * g1v + (uint32_t)yb * b1v + ybias) >> 8;
				y1[xx] = (uint8_t)(yv1 > 255u ? 255u : yv1);
			}
		}
		int32_t ra = ((int32_t)rgb0[3u * x + 0u] + (int32_t)rgb0[3u * x1 + 0u] +
		              (int32_t)rgb1[3u * x + 0u] + (int32_t)rgb1[3u * x1 + 0u] + 2) >> 2;
		int32_t ga = ((int32_t)rgb0[3u * x + 1u] + (int32_t)rgb0[3u * x1 + 1u] +
		              (int32_t)rgb1[3u * x + 1u] + (int32_t)rgb1[3u * x1 + 1u] + 2) >> 2;
		int32_t ba = ((int32_t)rgb0[3u * x + 2u] + (int32_t)rgb0[3u * x1 + 2u] +
		              (int32_t)rgb1[3u * x + 2u] + (int32_t)rgb1[3u * x1 + 2u] + 2) >> 2;
		int32_t u = ((ur * ra + ug * ga + ub * ba + 128) >> 8) + 128;
		int32_t v = ((vr * ra + vg * ga + vb * ba + 128) >> 8) + 128;
		uv[x + 0u] = (uint8_t)(u < 0 ? 0 : u > 255 ? 255 : u);
		if (x + 1u < width) {
			uv[x + 1u] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
		}
	}
}

/*
 * Fast full-sensor -> preview NV12 downscaler (Q10 CCM + Q8 row LSC + gamma LUT + NEON NV12).
 * Handles slices [first_row, end_row) safely for dispatch_apply_f.
 * Returns true if rendered, false if parameters are invalid.
 */
static inline bool
vayu_f41_preview_downscale_nv12(const struct vayu_f41_preview_params *p, const uint8_t *raw,
    uint8_t *y_plane, size_t y_stride, uint8_t *uv_plane, size_t uv_stride,
    uint32_t out_w, uint32_t out_h, uint32_t first_row, uint32_t end_row)
{
	if (p == NULL || raw == NULL || y_plane == NULL || uv_plane == NULL || p->gamma == NULL ||
	    p->src_w < 4u || p->src_h < 4u || out_w < 2u || out_h < 2u || out_w > 4096u) {
		return false;
	}
	uint32_t row_start = first_row & ~1u;
	uint32_t row_end = end_row > out_h ? out_h : end_row;
	if (row_start >= row_end) {
		return true;
	}

	uint32_t x0 = 0, y0 = 0, cw = 0, ch = 0;
	vayu_f41_crop_cells(p, out_w, out_h, &x0, &y0, &cw, &ch);
	uint32_t cells_w = p->src_w / 2u;
	uint32_t cells_h = p->src_h / 2u;

	int r_idx = 0, b_idx = 3;
	vayu_f41_bayer_rb(p->bayer, &r_idx, &b_idx);

	/* Precompute Q10 CCM folded with WB, digital gain, and LUT_WHITE/WHITE (3836/959 = 4.0) */
	const float lut_scale = 3836.0f / 959.0f;
	int32_t cm[3][3];
	for (int c = 0; c < 3; c++) {
		for (int j = 0; j < 3; j++) {
			float f = p->ccm[c][j] * p->wb[j] * p->digital * lut_scale * 1024.0f;
			cm[c][j] = (int32_t)(f >= 0.0f ? (f + 0.5f) : (f - 0.5f));
		}
	}

	/* Precompute per-output-column source Bayer cell index & LSC grid interpolation */
	uint16_t col_cx[4096];
	uint8_t  col_gx[4096];
	uint8_t  col_tx[4096];
	const bool use_lsc = p->lsc_on && p->lsc_w >= 2u && p->lsc_h >= 2u &&
	                     p->lsc_w <= 32u && p->lsc_h <= 32u &&
	                     p->lsc_r != NULL && p->lsc_g != NULL && p->lsc_b != NULL;

	for (uint32_t x = 0; x < out_w; x++) {
		uint32_t sx = p->turned ? (out_w - 1u - x) : x;
		uint32_t cx = x0 + (uint32_t)(((uint64_t)sx * cw + (out_w >> 1)) / out_w);
		if (cx >= cells_w) cx = cells_w - 1u;
		col_cx[x] = (uint16_t)cx;
		if (use_lsc) {
			float u = (cells_w > 1u) ? ((float)cx / (float)(cells_w - 1u)) : 0.0f;
			float fx = u * (float)(p->lsc_w - 1u);
			uint32_t gx = (uint32_t)fx;
			if (gx >= p->lsc_w - 1u) gx = p->lsc_w - 2u;
			int tx = (int)((fx - (float)gx) * 256.0f + 0.5f);
			if (tx < 0) tx = 0;
			if (tx > 255) tx = 255;
			col_gx[x] = (uint8_t)gx;
			col_tx[x] = (uint8_t)tx;
		}
	}

	uint8_t rgb[2][3u * 4096u];
	uint16_t lsc_row[3][32];
	int32_t last_lsc_cy = -1;

	for (uint32_t row = row_start; row < row_end; row += 2u) {
		bool second = (row + 1u) < out_h;
		for (int k = 0; k < 2; k++) {
			uint32_t out_row = (k && !second) ? row : (row + (uint32_t)k);
			uint32_t sy = p->turned ? (out_h - 1u - out_row) : out_row;
			uint32_t cy = y0 + (uint32_t)(((uint64_t)sy * ch + (out_h >> 1)) / out_h);
			if (cy >= cells_h) cy = cells_h - 1u;
			if (use_lsc && (int32_t)cy != last_lsc_cy) {
				vayu_f41_eval_lsc_row_q8(p, cy, cells_h, lsc_row);
				last_lsc_cy = (int32_t)cy;
			}
			uint8_t *dst = rgb[k];
			for (uint32_t x = 0; x < out_w; x++) {
				int32_t r0, g0, b0;
				vayu_f41_sample_cell_q0(raw, p->src_stride, col_cx[x], cy,
				    (int)p->black, r_idx, b_idx, &r0, &g0, &b0);
				if (use_lsc) {
					uint32_t gx = col_gx[x];
					int32_t tx = col_tx[x];
					int32_t itx = 256 - tx;
					int32_t gr = ((int32_t)lsc_row[0][gx] * itx + (int32_t)lsc_row[0][gx + 1u] * tx + 128) >> 8;
					int32_t gg = ((int32_t)lsc_row[1][gx] * itx + (int32_t)lsc_row[1][gx + 1u] * tx + 128) >> 8;
					int32_t gb = ((int32_t)lsc_row[2][gx] * itx + (int32_t)lsc_row[2][gx + 1u] * tx + 128) >> 8;
					r0 = (r0 * gr + 128) >> 8;
					g0 = (g0 * gg + 128) >> 8;
					b0 = (b0 * gb + 128) >> 8;
				}
				int32_t lr = (cm[0][0] * r0 + cm[0][1] * g0 + cm[0][2] * b0 + 512) >> 10;
				int32_t lg = (cm[1][0] * r0 + cm[1][1] * g0 + cm[1][2] * b0 + 512) >> 10;
				int32_t lb = (cm[2][0] * r0 + cm[2][1] * g0 + cm[2][2] * b0 + 512) >> 10;
				dst[3u * x + 0u] = p->gamma[lr < 0 ? 0 : lr > 4095 ? 4095 : lr];
				dst[3u * x + 1u] = p->gamma[lg < 0 ? 0 : lg > 4095 ? 4095 : lg];
				dst[3u * x + 2u] = p->gamma[lb < 0 ? 0 : lb > 4095 ? 4095 : lb];
			}
		}
		vayu_f41_rgb_pair_to_nv12(rgb[0], rgb[1], out_w,
		    y_plane + (size_t)row * y_stride,
		    second ? (y_plane + (size_t)(row + 1u) * y_stride) : NULL,
		    uv_plane + (size_t)(row >> 1) * uv_stride,
		    p->video_range);
	}
	return true;
}

#endif /* VAYU_CAM_05X_UI_LOGIC_H */
