/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * vayu_mac13_input_disp_f44_logic.h -- Pure C11 freestanding (zero floats, zero
 * libc/stdio) logic for F44-05 macOS 13.4 Display EDID/HiDPI 2x, PM8150L WLED
 * Brightness Slider, Virtual Trackpad Fixes, and Hardware Button Chords on
 * POCO X3 Pro (vayu, SM8150).
 *
 * Strictly opt-in behind boot-args (all default 0):
 *   - macos_display_fix=1    : EDID / ColorSync IODisplay + WLED slider bridge
 *   - macos_hidpi=1          : publish 2x HiDPI mode (540x1200@2x / 1200x540@2x)
 *                              alongside native 1x (1080x2400)
 *   - macos_wled_slider=1    : wire IODisplayParameters (brightness,
 *                              linear-brightness, commit) -> vayu_wled_set()
 *   - macos_btn_chords=1     : VolUp+VolDown -> LALT+LGUI+F5 (AssistiveControl);
 *                              Power+VolUp/VolDown -> WLED +/-15% (128..3600)
 *   - vayu_mac_trackpad=1    : trackpad fixes (natural scroll sign, zoom bridge,
 *                              initial displacement on tap-slop exit, mode sync,
 *                              loader_log_putc diagnostics tee)
 */
#ifndef _VAYU_MAC13_INPUT_DISP_F44_LOGIC_H_
#define _VAYU_MAC13_INPUT_DISP_F44_LOGIC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. Display EDID / ColorSync & HiDPI 2x Scaling Logic
 * ========================================================================== */

#define VAYU_F44_DISP_VENDOR_ID         0x2173u     /* EDID maker "HKS" */
#define VAYU_F44_DISP_PRODUCT_ID        0x7679u     /* "vy" */
#define VAYU_F44_PANEL_W                1080u
#define VAYU_F44_PANEL_H                2400u
#define VAYU_F44_PANEL_W_MM             70u
#define VAYU_F44_PANEL_H_MM             154u
#define VAYU_F44_CONNECT_FLAGS          0x00000840u /* built-in internal panel */
#define VAYU_F44_TIMING_NATIVE_ID       1u
#define VAYU_F44_TIMING_HIDPI_ID        2u

struct vayu_f44_hidpi_mode {
	bool     valid;
	uint32_t backing_w;
	uint32_t backing_h;
	uint32_t logical_w;
	uint32_t logical_h;
	uint32_t rot90_logical_w;
	uint32_t rot90_logical_h;
	uint32_t scale;
};

static inline bool
vayu_f44_should_publish_display(uint32_t macos_abi, uint32_t display_fix, uint32_t wled_slider)
{
	return (macos_abi != 0u) && (display_fix >= 1u || wled_slider != 0u);
}

static inline bool
vayu_f44_should_enable_wled_slider(uint32_t macos_abi, uint32_t display_fix, uint32_t wled_slider)
{
	return (macos_abi != 0u) && (wled_slider != 0u || display_fix >= 1u);
}

static inline bool
vayu_f44_should_publish_hidpi(uint32_t macos_abi, uint32_t hidpi)
{
	return (macos_abi != 0u) && (hidpi != 0u);
}

/*
 * Compute 2x HiDPI logical resolution for native 1080x2400 portrait or
 * 2400x1080 landscape backing surfaces without breaking 1x native scanout.
 */
static inline bool
vayu_f44_compute_hidpi_mode(uint32_t fb_w, uint32_t fb_h, bool turned,
    struct vayu_f44_hidpi_mode *out)
{
	if (out == NULL) {
		return false;
	}
	out->valid = false;
	out->backing_w = fb_w;
	out->backing_h = fb_h;
	out->logical_w = 0u;
	out->logical_h = 0u;
	out->rot90_logical_w = 0u;
	out->rot90_logical_h = 0u;
	out->scale = 1u;

	if (fb_w < 2u || fb_h < 2u) {
		return false;
	}
	(void)turned;
	out->logical_w = fb_w / 2u;
	out->logical_h = fb_h / 2u;
	out->rot90_logical_w = out->logical_h;
	out->rot90_logical_h = out->logical_w;
	out->scale = 2u;
	out->valid = true;
	return true;
}

static inline void
vayu_f44_put_be32(uint8_t dst[4], uint32_t v)
{
	dst[0] = (uint8_t)((v >> 24) & 0xffu);
	dst[1] = (uint8_t)((v >> 16) & 0xffu);
	dst[2] = (uint8_t)((v >> 8) & 0xffu);
	dst[3] = (uint8_t)(v & 0xffu);
}

/*
 * Encode a macOS CoreDisplay scale-resolutions entry:
 *   - HiDPI 2x (16 bytes BE): [w, h, 0x00000001, 0x00200000]
 *   - 1x standard (8 bytes BE): [w, h]
 */
static inline size_t
vayu_f44_encode_scale_res(uint8_t out[16], uint32_t w, uint32_t h, bool hidpi)
{
	if (out == NULL || w == 0u || h == 0u) {
		return 0u;
	}
	vayu_f44_put_be32(out + 0, w);
	vayu_f44_put_be32(out + 4, h);
	if (hidpi) {
		vayu_f44_put_be32(out + 8, 0x00000001u);
		vayu_f44_put_be32(out + 12, 0x00200000u);
		return 16u;
	}
	return 8u;
}

static inline bool
vayu_f44_edid_checksum_valid(const uint8_t edid[128])
{
	static const uint8_t kHdr[8] = { 0x00u, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0x00u };
	uint32_t sum = 0u;

	if (edid == NULL) {
		return false;
	}
	for (size_t i = 0; i < 8u; i++) {
		if (edid[i] != kHdr[i]) {
			return false;
		}
	}
	for (size_t i = 0; i < 128u; i++) {
		sum += edid[i];
	}
	return (sum & 0xffu) == 0u;
}

/* ==========================================================================
 * 2. PM8150L WLED Brightness Slider Normalization & Readback Logic
 * ========================================================================== */

#define VAYU_F44_WLED_MAX_RAW           4095u
#define VAYU_F44_WLED_NORM_MAX          65536u
#define VAYU_F44_WLED_MILLINITS_MAX     500000u
#define VAYU_F44_WLED_DEFAULT_RAW       491u        /* UEFI boot level ~12% */
#define VAYU_F44_WLED_CHORD_MIN         128u        /* Safe minimum (never dark) */
#define VAYU_F44_WLED_CHORD_MAX         3600u       /* Safe thermal/current cap */
#define VAYU_F44_WLED_CHORD_STEP        521u        /* 15% of (3600 - 128) = 520.8 */

enum vayu_f44_bl_key {
	VAYU_F44_BL_KEY_NONE              = 0,
	VAYU_F44_BL_KEY_BRIGHTNESS        = 1,      /* 0..65536 (default) */
	VAYU_F44_BL_KEY_LINEAR_BRIGHTNESS = 2,      /* 0..4095 or 0..65536 */
	VAYU_F44_BL_KEY_RAW_BRIGHTNESS    = 3,      /* 0..4095 */
	VAYU_F44_BL_KEY_COMMIT            = 4,      /* IODisplayCommitParameters */
};

struct vayu_f44_bl_conversion {
	bool     valid;
	bool     power_on;
	uint32_t raw_12bit;     /* 0..4095 */
	uint32_t norm_16bit;    /* 0..65536 */
	uint32_t permille;      /* 0..1000 */
	uint32_t millinits;     /* 0..500000 */
};

static inline uint32_t
vayu_f44_wled_raw_to_hw(uint32_t raw_12bit, uint32_t hw_max_level)
{
	if (hw_max_level == 0u) {
		hw_max_level = VAYU_F44_WLED_MAX_RAW;
	}
	if (raw_12bit < 1u) {
		raw_12bit = 1u;
	}
	if (raw_12bit > VAYU_F44_WLED_MAX_RAW) {
		raw_12bit = VAYU_F44_WLED_MAX_RAW;
	}
	if (hw_max_level == VAYU_F44_WLED_MAX_RAW) {
		return raw_12bit;
	}
	uint64_t scaled = ((uint64_t)raw_12bit * (uint64_t)hw_max_level + (VAYU_F44_WLED_MAX_RAW / 2u)) /
	    (uint64_t)VAYU_F44_WLED_MAX_RAW;
	if (scaled < 1u) {
		scaled = 1u;
	}
	if (scaled > hw_max_level) {
		scaled = hw_max_level;
	}
	return (uint32_t)scaled;
}

static inline uint32_t
vayu_f44_wled_raw_to_norm16(uint32_t raw_12bit)
{
	if (raw_12bit >= VAYU_F44_WLED_MAX_RAW) {
		return VAYU_F44_WLED_NORM_MAX;
	}
	return (uint32_t)(((uint64_t)raw_12bit * (uint64_t)VAYU_F44_WLED_NORM_MAX +
	    (VAYU_F44_WLED_MAX_RAW / 2u)) / (uint64_t)VAYU_F44_WLED_MAX_RAW);
}

static inline uint32_t
vayu_f44_wled_raw_to_millinits(uint32_t raw_12bit)
{
	if (raw_12bit >= VAYU_F44_WLED_MAX_RAW) {
		return VAYU_F44_WLED_MILLINITS_MAX;
	}
	return (uint32_t)(((uint64_t)raw_12bit * (uint64_t)VAYU_F44_WLED_MILLINITS_MAX +
	    (VAYU_F44_WLED_MAX_RAW / 2u)) / (uint64_t)VAYU_F44_WLED_MAX_RAW);
}

static inline uint32_t
vayu_f44_wled_raw_to_permille(uint32_t raw_12bit)
{
	if (raw_12bit == 0u) {
		return 0u;
	}
	if (raw_12bit >= VAYU_F44_WLED_MAX_RAW) {
		return 1000u;
	}
	uint32_t p = (uint32_t)(((uint64_t)raw_12bit * 1000ULL + (VAYU_F44_WLED_MAX_RAW / 2u)) /
	    (uint64_t)VAYU_F44_WLED_MAX_RAW);
	return p < 1u ? 1u : (p > 1000u ? 1000u : p);
}

/*
 * Convert an IODisplayParameters value into unified 12-bit raw WLED level,
 * 16-bit normalized slider readback, permille, and millinits.
 */
static inline bool
vayu_f44_bl_convert(enum vayu_f44_bl_key kind, uint64_t value, uint64_t explicit_max,
    struct vayu_f44_bl_conversion *out)
{
	uint64_t eff_max = explicit_max;

	if (out == NULL) {
		return false;
	}
	out->valid = false;
	out->power_on = false;
	out->raw_12bit = 0u;
	out->norm_16bit = 0u;
	out->permille = 0u;
	out->millinits = 0u;

	switch (kind) {
	case VAYU_F44_BL_KEY_BRIGHTNESS:
		if (eff_max == 0u) {
			eff_max = VAYU_F44_WLED_NORM_MAX;
		}
		break;
	case VAYU_F44_BL_KEY_LINEAR_BRIGHTNESS:
		if (eff_max == 0u) {
			/* DisplayServices may pass 0..4095 or 0..65536 */
			eff_max = (value > VAYU_F44_WLED_MAX_RAW) ? VAYU_F44_WLED_NORM_MAX : VAYU_F44_WLED_MAX_RAW;
		}
		break;
	case VAYU_F44_BL_KEY_RAW_BRIGHTNESS:
		if (eff_max == 0u) {
			eff_max = VAYU_F44_WLED_MAX_RAW;
		}
		break;
	default:
		return false;
	}

	if (value > eff_max) {
		value = eff_max;
	}
	out->valid = true;
	if (value == 0u) {
		out->power_on = false;
		return true;
	}

	uint64_t raw = (value * (uint64_t)VAYU_F44_WLED_MAX_RAW + (eff_max / 2u)) / eff_max;
	if (raw < 1u) {
		raw = 1u;
	}
	if (raw > VAYU_F44_WLED_MAX_RAW) {
		raw = VAYU_F44_WLED_MAX_RAW;
	}
	out->power_on = true;
	out->raw_12bit = (uint32_t)raw;
	out->norm_16bit = vayu_f44_wled_raw_to_norm16(out->raw_12bit);
	out->permille = vayu_f44_wled_raw_to_permille(out->raw_12bit);
	out->millinits = vayu_f44_wled_raw_to_millinits(out->raw_12bit);
	return true;
}

/*
 * Step PM8150L WLED raw brightness up (+1) or down (-1) by 15% of the safe
 * range [128..3600], clamped strictly within [128..3600].
 */
static inline uint32_t
vayu_f44_wled_chord_step(uint32_t current_raw, int32_t direction)
{
	int64_t cur = (int64_t)current_raw;
	if (direction > 0) {
		if (cur < (int64_t)VAYU_F44_WLED_CHORD_MIN) {
			cur = (int64_t)VAYU_F44_WLED_CHORD_MIN;
		}
		cur += (int64_t)VAYU_F44_WLED_CHORD_STEP;
	} else if (direction < 0) {
		if (cur > (int64_t)VAYU_F44_WLED_CHORD_MAX) {
			cur = (int64_t)VAYU_F44_WLED_CHORD_MAX;
		}
		cur -= (int64_t)VAYU_F44_WLED_CHORD_STEP;
	}
	if (cur < (int64_t)VAYU_F44_WLED_CHORD_MIN) {
		cur = (int64_t)VAYU_F44_WLED_CHORD_MIN;
	}
	if (cur > (int64_t)VAYU_F44_WLED_CHORD_MAX) {
		cur = (int64_t)VAYU_F44_WLED_CHORD_MAX;
	}
	return (uint32_t)cur;
}

/* ==========================================================================
 * 3. Touchpad Bugfix Helpers (Scroll Sign, Pinch Zoom, Mode Fallback)
 * ========================================================================== */

#define VAYU_F44_HID_LALT               0xE2u   /* Option */
#define VAYU_F44_HID_LGUI               0xE3u   /* Command */
#define VAYU_F44_HID_F5                 0x3Eu   /* F5 */
#define VAYU_F44_HID_MINUS              0x2Du   /* '-' */
#define VAYU_F44_HID_EQUAL              0x2Eu   /* '+' / '=' */

/*
 * Natural scrolling sign matching proven VayuTouchGesture.h:525-531:
 * finger moving up (dy < 0) produces positive scrollEvent delta (+sy).
 */
static inline int32_t
vayu_f44_scroll_sign(bool natural_scroll)
{
	return natural_scroll ? -1 : 1;
}

/*
 * Convert Q8 magnification delta to signed 16.16 IOFixed without signed shift UB.
 */
static inline int32_t
vayu_f44_zoom_q8_to_fixed16(int32_t zoom_q8)
{
	if (zoom_q8 > 32767) {
		zoom_q8 = 32767;
	} else if (zoom_q8 < -32768) {
		zoom_q8 = -32768;
	}
	return (int32_t)((uint32_t)zoom_q8 << 8);
}

/*
 * Map a pinch delta to Cmd+'=' (zoom in) or Cmd+'-' (zoom out) key combo.
 */
static inline bool
vayu_f44_zoom_to_key_combo(int32_t delta_px, int32_t thresh_px,
    uint16_t *mod_out, uint16_t *key_out)
{
	if (mod_out == NULL || key_out == NULL || thresh_px <= 0) {
		return false;
	}
	if (delta_px >= thresh_px) {
		*mod_out = VAYU_F44_HID_LGUI;
		*key_out = VAYU_F44_HID_EQUAL;
		return true;
	}
	if (delta_px <= -thresh_px) {
		*mod_out = VAYU_F44_HID_LGUI;
		*key_out = VAYU_F44_HID_MINUS;
		return true;
	}
	return false;
}

/*
 * When vayu_mac_trackpad=1 is enabled, fallback mode after 4-finger tap or
 * mode toggle MUST stay relative (true) so macOS 13.4 never drops into broken
 * absolute pointer mode (where cursor creeps to 2,6).
 */
static inline bool
vayu_f44_trackpad_fallback_relative(bool trackpad_enabled, bool current_relative)
{
	return trackpad_enabled ? true : current_relative;
}

/* ==========================================================================
 * 4. Hardware Button Chords State Machine (macos_btn_chords=1, default 0)
 * ========================================================================== */

#define VAYU_F44_BTN_LOCK               1u
#define VAYU_F44_BTN_VOL_UP             2u
#define VAYU_F44_BTN_VOL_DOWN           3u

enum vayu_f44_chord_action {
	VAYU_F44_CHORD_NONE             = 0,
	VAYU_F44_CHORD_ACCESSIBILITY_KBD = 1,   /* VolUp + VolDown -> LALT + LGUI + F5 */
	VAYU_F44_CHORD_WLED_UP          = 2,    /* Power + VolUp   -> WLED +15% */
	VAYU_F44_CHORD_WLED_DOWN        = 3,    /* Power + VolDown -> WLED -15% */
};

struct vayu_f44_btn_chord {
	bool     enabled;           /* boot-arg macos_btn_chords=1 (default false) */
	bool     phys_down[3];      /* 0:LOCK, 1:VOL_UP, 2:VOL_DOWN */
	bool     posted_down[3];    /* tracks paired DOWN->UP forwarded to HID */
	bool     power_chord_used;  /* true if Power was used with VolUp/VolDown */
	bool     vol_chord_fired;   /* true while VolUp+VolDown chord is active */
	uint32_t kbd_chord_count;
	uint32_t wled_up_count;
	uint32_t wled_down_count;
};

struct vayu_f44_chord_result {
	enum vayu_f44_chord_action action;
	bool forward_to_hid;        /* true if caller should call hakios_touch_post() */
	bool cancel_power_hold;     /* true if Power hold timer must be canceled */
};

static inline int
vayu_f44_btn_index(uint32_t button)
{
	if (button == VAYU_F44_BTN_LOCK)     return 0;
	if (button == VAYU_F44_BTN_VOL_UP)   return 1;
	if (button == VAYU_F44_BTN_VOL_DOWN) return 2;
	return -1;
}

static inline void
vayu_f44_btn_chord_init(struct vayu_f44_btn_chord *st, bool enabled)
{
	if (st == NULL) {
		return;
	}
	st->enabled = enabled;
	for (int i = 0; i < 3; i++) {
		st->phys_down[i] = false;
		st->posted_down[i] = false;
	}
	st->power_chord_used = false;
	st->vol_chord_fired = false;
	st->kbd_chord_count = 0u;
	st->wled_up_count = 0u;
	st->wled_down_count = 0u;
}

/*
 * Feed one debounced hardware button edge (DOWN/UP) into the chord recognizer.
 * Guarantees:
 *   - When enabled == false: always forwards unchanged (action = NONE).
 *   - Every forwarded DOWN is matched by exactly one forwarded UP (zero stuck keys).
 *   - Power + VolUp / VolDown fires WLED_UP / WLED_DOWN, cancels Power hold,
 *     and suppresses the volume key from reaching macOS.
 *   - VolUp + VolDown (either order, Power not down) fires ACCESSIBILITY_KBD
 *     once and suppresses the second volume key from reaching macOS.
 */
static inline void
vayu_f44_btn_chord_feed(struct vayu_f44_btn_chord *st, uint32_t button, bool down,
    struct vayu_f44_chord_result *res)
{
	if (res == NULL) {
		return;
	}
	res->action = VAYU_F44_CHORD_NONE;
	res->forward_to_hid = true;
	res->cancel_power_hold = false;

	if (st == NULL || !st->enabled) {
		return;
	}
	int idx = vayu_f44_btn_index(button);
	if (idx < 0) {
		return;
	}

	st->phys_down[idx] = down;

	if (!down) {
		/* Button released */
		if (idx == 0) {
			st->power_chord_used = false;
		}
		if (!st->phys_down[1] && !st->phys_down[2]) {
			st->vol_chord_fired = false;
		}
		if (st->posted_down[idx]) {
			st->posted_down[idx] = false;
			res->forward_to_hid = true;
		} else {
			res->forward_to_hid = false;
		}
		return;
	}

	/* Button pressed (DOWN edge) */
	if (idx == 1 || idx == 2) {
		/* Power + VolUp / VolDown -> WLED +/-15% */
		if (st->phys_down[0]) {
			st->power_chord_used = true;
			res->forward_to_hid = false;
			res->cancel_power_hold = true;
			if (idx == 1) {
				res->action = VAYU_F44_CHORD_WLED_UP;
				st->wled_up_count++;
			} else {
				res->action = VAYU_F44_CHORD_WLED_DOWN;
				st->wled_down_count++;
			}
			return;
		}
		/* VolUp + VolDown together -> AssistiveControl (LALT + LGUI + F5) */
		int other = (idx == 1) ? 2 : 1;
		if (st->phys_down[other] && !st->vol_chord_fired) {
			st->vol_chord_fired = true;
			res->action = VAYU_F44_CHORD_ACCESSIBILITY_KBD;
			res->forward_to_hid = false;
			st->kbd_chord_count++;
			return;
		}
	}

	st->posted_down[idx] = true;
	res->forward_to_hid = true;
}

typedef bool (*vayu_f44_key_send_fn)(void *ctx, uint32_t usage, bool down);

/*
 * Dispatch Option (LALT) + Command (LGUI) + F5 to toggle macOS Accessibility
 * Shortcuts / On-Screen Keyboard (AssistiveControl), always balancing modifiers.
 */
static inline bool
vayu_f44_dispatch_accessibility_kbd(vayu_f44_key_send_fn send_key, void *ctx)
{
	if (send_key == NULL) {
		return false;
	}
	if (!send_key(ctx, VAYU_F44_HID_LALT, true)) {
		return false;
	}
	if (!send_key(ctx, VAYU_F44_HID_LGUI, true)) {
		(void)send_key(ctx, VAYU_F44_HID_LALT, false);
		return false;
	}
	bool ok = send_key(ctx, VAYU_F44_HID_F5, true);
	(void)send_key(ctx, VAYU_F44_HID_F5, false);
	(void)send_key(ctx, VAYU_F44_HID_LGUI, false);
	(void)send_key(ctx, VAYU_F44_HID_LALT, false);
	return ok;
}

#ifdef __cplusplus
}
#endif

#endif /* _VAYU_MAC13_INPUT_DISP_F44_LOGIC_H_ */
