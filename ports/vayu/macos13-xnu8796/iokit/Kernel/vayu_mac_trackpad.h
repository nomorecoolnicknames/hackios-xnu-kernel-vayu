/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * vayu_mac_trackpad.h -- Pure C11 freestanding fixed-point Q8 Virtual Multi-Touch
 * Trackpad state machine for macOS 13.4 "Pocket MacBook" on POCO X3 Pro (vayu).
 *
 * ZERO floating-point operations (100% safe in XNU kernel / IOKit context).
 * Strictly opt-in behind boot-arg `vayu_mac_trackpad=1` (default 0: direct touch
 * via VayuTouchGesture.h remains 100% untouched).
 *
 * Gestures supported when `vayu_mac_trackpad=1`:
 *   1-finger:
 *     - Tap-to-click (<200 ms, <40 px)
 *     - Cursor move with 4-tier Q8 acceleration (0.6x / 1.0x / 1.6x / 2.3x),
 *       clamped to [-127, 127], with Q8 fractional remainder accumulator so
 *       slow 1 px precision never stalls
 *     - Double-tap-and-hold drag lock (<260 ms) + quick double-tap double-click
 *     - Stationary long-press right-click (>=500 ms via vmt_deadline / vmt_tick)
 *   2-finger:
 *     - 2-finger tap right-click (<220 ms)
 *     - 2-finger vertical + horizontal scroll (`vayu_mac_trackpad_natural=1` sign)
 *       with exponential inertia decay (0.85x = 218/256 per 16 ms tick, stops <1 px)
 *     - Pinch-to-zoom (|dist - d0| >= 18 px -> VMT_OUT_ZOOM + optional Cmd +/-)
 *   3-finger:
 *     - Horizontal swipe (>=80 px) -> Space switch (Ctrl+Left / Ctrl+Right)
 *     - Vertical swipe up (>=80 px) -> Mission Control (Ctrl+Up)
 *     - Vertical swipe down (>=80 px) -> App Expose (Ctrl+Down)
 *   4-finger:
 *     - 4-finger tap (<280 ms, <35 px per finger) -> toggles trackpad_mode ^= 1,
 *       releasing any held buttons and resetting cleanly to VMT_IDLE
 */
#ifndef _VAYU_MAC_TRACKPAD_H_
#define _VAYU_MAC_TRACKPAD_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "vayu_mac13_polish_f46_logic.h" /* F46_11_TP_LOGIC_INC */

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Touch event types (matching sys/hakios.input.h) ----------------------------------------- */

#define VMT_TOUCH_DOWN              1u
#define VMT_TOUCH_MOVE              2u
#define VMT_TOUCH_UP                3u

/* ---- Limits & Q8 fixed-point constants ------------------------------------------------------- */

#define VMT_MAX_FINGERS             5u
#define VMT_OUT_MAX                 16

#define VMT_Q8_ONE                  256
#define VMT_ACCEL_TIER0_Q8          154     /* 0.60x (154 / 256 = 0.6015625) */
#define VMT_ACCEL_TIER1_Q8          256     /* 1.00x (256 / 256 = 1.0000000) */
#define VMT_ACCEL_TIER2_Q8          410     /* 1.60x (410 / 256 = 1.6015625) */
#define VMT_ACCEL_TIER3_Q8          589     /* 2.30x (589 / 256 = 2.3007812) */

#define VMT_INERTIA_DECAY_Q8        218     /* 0.85x (218 / 256 = 0.8515625) per 16 ms */
#define VMT_INERTIA_TICK_US         16000ULL
#define VMT_INERTIA_MAX_VEL_Q8      (64 * VMT_Q8_ONE)
#define VMT_REL_CLAMP               127

/* ---- USB HID Keyboard / Keypad Page (0x07) usages for macOS shortcuts ------------------------ */

#define VMT_HID_KEY_LCTRL           0xE0u
#define VMT_HID_KEY_LGUI            0xE3u   /* Command */
#define VMT_HID_KEY_RIGHT           0x4Fu
#define VMT_HID_KEY_LEFT            0x50u
#define VMT_HID_KEY_DOWN            0x51u
#define VMT_HID_KEY_UP              0x52u
#define VMT_HID_KEY_EQUAL           0x2Eu   /* '+' / '=' (Zoom In) */
#define VMT_HID_KEY_MINUS           0x2Du   /* '-' (Zoom Out) */

/* ---- Output event kinds & diagnostic tags ---------------------------------------------------- */

enum vmt_out_kind {
	VMT_OUT_NONE        = 0,
	VMT_OUT_REL         = 1,    /* Relative pointer move/click: a=dx [-127,127], b=dy [-127,127], buttons */
	VMT_OUT_SCROLL      = 2,    /* 2-finger / inertia scroll: a=sx, b=sy */
	VMT_OUT_ZOOM        = 3,    /* Pinch-to-zoom: a=delta_px, b=delta_q8 */
	VMT_OUT_KEY_COMBO   = 4,    /* Shortcut: mod_usage + key_usage (check keyboard_ready before dispatch) */
	VMT_OUT_MODE_TOGGLE = 5,    /* 4-finger tap toggled trackpad_mode: a = new mode (0 or 1) */
};

enum vmt_tag {
	VMT_TAG_NONE          = 0,
	VMT_TAG_TAP           = 1,
	VMT_TAG_MOVE          = 2,
	VMT_TAG_DRAG          = 3,
	VMT_TAG_LONG_PRESS    = 4,
	VMT_TAG_TWO_TAP       = 5,
	VMT_TAG_SCROLL        = 6,
	VMT_TAG_INERTIA       = 7,
	VMT_TAG_PINCH         = 8,
	VMT_TAG_SPACE_LEFT    = 9,
	VMT_TAG_SPACE_RIGHT   = 10,
	VMT_TAG_MISSION_CTRL  = 11,
	VMT_TAG_APP_EXPOSE    = 12,
	VMT_TAG_MODE_TOGGLE   = 13,
	VMT_TAG_BUTTON_REL    = 14,
};

enum vmt_fsm_state {
	VMT_IDLE          = 0,
	VMT_ONE_PENDING   = 1,
	VMT_ONE_MOVE      = 2,
	VMT_DRAG_ARMED    = 3,
	VMT_DRAG          = 4,
	VMT_TWO_PENDING   = 5,
	VMT_SCROLL        = 6,
	VMT_INERTIA       = 7,
	VMT_PINCH         = 8,
	VMT_THREE_PENDING = 9,
	VMT_FOUR_PENDING  = 10,
	VMT_SPENT         = 11,
};

struct vmt_out {
	uint8_t  kind;
	uint8_t  buttons;       /* bit 0 = primary/left, bit 1 = secondary/right */
	uint16_t mod_usage;
	uint16_t key_usage;
	uint16_t tag;
	int32_t  a;
	int32_t  b;
};

struct vmt_config {
	bool     enabled;           /* boot-arg vayu_mac_trackpad=1 (default false) */
	bool     natural_scroll;    /* boot-arg vayu_mac_trackpad_natural=1 (default true) */
	bool     pinch_key_mode;    /* emit Cmd+'=' / Cmd+'-' key combos on pinch steps (default false) */
	uint32_t panel_w;           /* upright panel width in px (1080 on vayu) */
	uint32_t panel_h;           /* upright panel height in px (2400 on vayu) */
	uint32_t rotation;          /* 0, 90 (default landscape), 180, 270 */
	int32_t  tap_slop_px;       /* default 40 px */
	int32_t  scroll_thresh_px;  /* default 12 px */
	int32_t  pinch_thresh_px;   /* default 18 px */
	int32_t  swipe3_thresh_px;  /* default 80 px */
	int32_t  tap4_slop_px;      /* default 35 px */
	uint64_t tap_max_us;        /* default 200000 us (<200 ms) */
	uint64_t drag_gap_us;       /* default 260000 us (<260 ms) */
	uint64_t long_press_us;     /* default 500000 us (>=500 ms) */
	uint64_t two_tap_max_us;    /* default 220000 us (<220 ms) */
	uint64_t four_tap_max_us;   /* default 280000 us (<280 ms) */
};

struct vmt_finger {
	bool     active;
	int32_t  x;
	int32_t  y;
	int32_t  start_x;
	int32_t  start_y;
	int32_t  four_start_x;
	int32_t  four_start_y;
	int32_t  max_travel_sq;
	uint64_t down_us;
	uint64_t last_us;
};

struct vmt_state {
	struct vmt_config cfg;
	bool              trackpad_mode;    /* true while virtual trackpad owns touch; toggled by 4-finger tap */
	uint8_t           state;            /* enum vmt_fsm_state */
	uint8_t           held_buttons;     /* currently asserted mouse buttons */
	uint8_t           active_count;     /* number of currently down fingers */
	uint8_t           primary_finger;   /* slot index of primary finger */
	uint8_t           two_f0;
	uint8_t           two_f1;

	struct vmt_finger fingers[VMT_MAX_FINGERS];

	/* 1-finger acceleration fractional remainder (Q8) & double-tap tracking */
	int32_t           acc_x_q8;
	int32_t           acc_y_q8;
	uint64_t          one_down_us;
	uint64_t          last_tap_up_us;
	bool              has_last_tap;

	/* 2-finger scroll / inertia / pinch tracking */
	uint64_t          two_start_us;
	int32_t           two_cx0;
	int32_t           two_cy0;
	int32_t           two_last_cx;
	int32_t           two_last_cy;
	int32_t           two_d0;
	int32_t           pinch_last_dist;
	int32_t           pinch_key_accum;
	bool              two_tap_armed;
	uint64_t          vel_window_us;
	int32_t           vel_accum_x;
	int32_t           vel_accum_y;
	int32_t           vel_x_q8;
	int32_t           vel_y_q8;
	uint64_t          next_inertia_us;

	/* 3-finger swipe tracking */
	int32_t           three_cx0;
	int32_t           three_cy0;

	/* 4-finger tap tracking (also monitored in passthrough mode so user can toggle back ON) */
	bool              four_tracking;
	bool              four_ruined;
	uint8_t           four_peak;
	uint64_t          four_start_us;
};

/* ---- Safe keyboard dispatch callback (never panics if gVayuKeyboard == NULL) ----------------- */

typedef bool (*vmt_hid_key_fn)(void *ctx, uint32_t usage, bool down);

static inline bool
vmt_dispatch_key_combo(bool keyboard_ready, vmt_hid_key_fn send_key, void *ctx,
    uint16_t mod_usage, uint16_t key_usage)
{
	if (!keyboard_ready || send_key == NULL || key_usage == 0u) {
		return false;
	}
	if (mod_usage != 0u) {
		if (!send_key(ctx, (uint32_t)mod_usage, true)) {
			return false;
		}
	}
	bool ok = send_key(ctx, (uint32_t)key_usage, true);
	(void)send_key(ctx, (uint32_t)key_usage, false);
	if (mod_usage != 0u) {
		(void)send_key(ctx, (uint32_t)mod_usage, false);
	}
	return ok;
}

/* ---- Pure integer math helpers (ZERO floats) ------------------------------------------------- */

static inline void
vmt_zero_bytes(void *ptr, size_t n)
{
	uint8_t *p = (uint8_t *)ptr;
	for (size_t i = 0; i < n; i++) {
		p[i] = 0u;
	}
}

static inline int32_t
vmt_abs32(int32_t v)
{
	if (v == INT32_MIN) {
		return INT32_MAX;
	}
	return v < 0 ? -v : v;
}

static inline int32_t
vmt_clamp32(int32_t v, int32_t lo, int32_t hi)
{
	if (v < lo) return lo;
	if (v > hi) return hi;
	return v;
}

/* Integer floor(sqrt(n)) via binary restoring algorithm (exact for all uint64_t). */
static inline uint32_t
vmt_isqrt_u64(uint64_t n)
{
	uint64_t res = 0u;
	uint64_t bit = (uint64_t)1u << 62;

	while (bit > n) {
		bit >>= 2;
	}
	while (bit != 0u) {
		if (n >= res + bit) {
			n -= res + bit;
			res = (res >> 1) + bit;
		} else {
			res >>= 1;
		}
		bit >>= 2;
	}
	return (uint32_t)res;
}

static inline int32_t
vmt_dist_px(int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
	int64_t dx = (int64_t)x1 - (int64_t)x0;
	int64_t dy = (int64_t)y1 - (int64_t)y0;
	uint64_t sq = (uint64_t)(dx * dx) + (uint64_t)(dy * dy);
	return (int32_t)vmt_isqrt_u64(sq);
}

/* 4-tier Q8 pointer acceleration gain from speed in panel px/sec (strictly non-decreasing). */
static inline int32_t
vmt_accel_q8(uint32_t speed_px_per_sec)
{
	if (speed_px_per_sec < 250u) {
		return VMT_ACCEL_TIER0_Q8;      /* 0.6x */
	}
	if (speed_px_per_sec < 700u) {
		return VMT_ACCEL_TIER1_Q8;      /* 1.0x */
	}
	if (speed_px_per_sec < 1600u) {
		return VMT_ACCEL_TIER2_Q8;      /* 1.6x */
	}
	return VMT_ACCEL_TIER3_Q8;              /* 2.3x */
}

/* ---- Configuration & Initialization ---------------------------------------------------------- */

static inline void
vmt_default_config(struct vmt_config *cfg)
{
	if (cfg == NULL) {
		return;
	}
	vmt_zero_bytes(cfg, sizeof(*cfg));
	cfg->enabled          = false;          /* opt-in vayu_mac_trackpad=1 */
	cfg->natural_scroll   = true;           /* vayu_mac_trackpad_natural=1 */
	cfg->pinch_key_mode   = false;
	cfg->panel_w          = 1080u;
	cfg->panel_h          = 2400u;
	cfg->rotation         = 90u;
	cfg->tap_slop_px      = 40;
	cfg->scroll_thresh_px = 12;
	cfg->pinch_thresh_px  = 18;
	cfg->swipe3_thresh_px = 80;
	cfg->tap4_slop_px     = 35;
	cfg->tap_max_us       = 200000ULL;
	cfg->drag_gap_us      = 260000ULL;
	cfg->long_press_us    = 500000ULL;
	cfg->two_tap_max_us   = 220000ULL;
	cfg->four_tap_max_us  = 280000ULL;
}

static inline void
vmt_init(struct vmt_state *s, const struct vmt_config *cfg)
{
	struct vmt_config def;

	if (s == NULL) {
		return;
	}
	vmt_zero_bytes(s, sizeof(*s));
	vmt_default_config(&def);
	if (cfg != NULL) {
		s->cfg = *cfg;
		if (s->cfg.panel_w == 0u)          s->cfg.panel_w = def.panel_w;
		if (s->cfg.panel_h == 0u)          s->cfg.panel_h = def.panel_h;
		if (s->cfg.rotation != 0u && s->cfg.rotation != 90u &&
		    s->cfg.rotation != 180u && s->cfg.rotation != 270u) {
			s->cfg.rotation = def.rotation;
		}
		if (s->cfg.tap_slop_px <= 0)       s->cfg.tap_slop_px = def.tap_slop_px;
		if (s->cfg.scroll_thresh_px <= 0)  s->cfg.scroll_thresh_px = def.scroll_thresh_px;
		if (s->cfg.pinch_thresh_px <= 0)   s->cfg.pinch_thresh_px = def.pinch_thresh_px;
		if (s->cfg.swipe3_thresh_px <= 0)  s->cfg.swipe3_thresh_px = def.swipe3_thresh_px;
		if (s->cfg.tap4_slop_px <= 0)      s->cfg.tap4_slop_px = def.tap4_slop_px;
		if (s->cfg.tap_max_us == 0ULL)     s->cfg.tap_max_us = def.tap_max_us;
		if (s->cfg.drag_gap_us == 0ULL)    s->cfg.drag_gap_us = def.drag_gap_us;
		if (s->cfg.long_press_us == 0ULL)  s->cfg.long_press_us = def.long_press_us;
		if (s->cfg.two_tap_max_us == 0ULL) s->cfg.two_tap_max_us = def.two_tap_max_us;
		if (s->cfg.four_tap_max_us == 0ULL) s->cfg.four_tap_max_us = def.four_tap_max_us;
	} else {
		s->cfg = def;
	}
	s->trackpad_mode = s->cfg.enabled;
	s->state = VMT_IDLE;
}

static inline bool
vmt_is_trackpad_mode(const struct vmt_state *s)
{
	return s != NULL && s->cfg.enabled && s->trackpad_mode;
}

/* ---- Internal helpers ------------------------------------------------------------------------ */

static inline void
vmt_emit(struct vmt_out *out, int out_cap, int *count,
    uint8_t kind, uint8_t buttons, int32_t a, int32_t b,
    uint16_t mod_usage, uint16_t key_usage, uint16_t tag)
{
	if (out == NULL || count == NULL || *count >= out_cap) {
		return;
	}
	struct vmt_out *o = &out[*count];
	o->kind      = kind;
	o->buttons   = buttons;
	o->mod_usage = mod_usage;
	o->key_usage = key_usage;
	o->tag       = tag;
	o->a         = a;
	o->b         = b;
	(*count)++;
}

static inline void
vmt_to_panel_px(const struct vmt_config *cfg, uint32_t raw_x, uint32_t raw_y,
    int32_t *px_out, int32_t *py_out)
{
	if (raw_x > 65535u) raw_x = 65535u;
	if (raw_y > 65535u) raw_y = 65535u;
	int32_t ux = (int32_t)(((uint64_t)raw_x * (uint64_t)(cfg->panel_w - 1u) + 32767u) / 65535u);
	int32_t uy = (int32_t)(((uint64_t)raw_y * (uint64_t)(cfg->panel_h - 1u) + 32767u) / 65535u);

	switch (cfg->rotation) {
	case 90u:
		*px_out = uy;
		*py_out = (int32_t)(cfg->panel_w - 1u) - ux;
		break;
	case 180u:
		*px_out = (int32_t)(cfg->panel_w - 1u) - ux;
		*py_out = (int32_t)(cfg->panel_h - 1u) - uy;
		break;
	case 270u:
		*px_out = (int32_t)(cfg->panel_h - 1u) - uy;
		*py_out = ux;
		break;
	default: /* 0 */
		*px_out = ux;
		*py_out = uy;
		break;
	}
}

static inline void
vmt_find_two_active(const struct vmt_state *s, uint8_t *f0_out, uint8_t *f1_out)
{
	uint8_t found = 0u;
	*f0_out = 0u;
	*f1_out = 1u;
	for (uint8_t i = 0u; i < VMT_MAX_FINGERS; i++) {
		if (s->fingers[i].active) {
			if (found == 0u) {
				*f0_out = i;
				found = 1u;
			} else {
				*f1_out = i;
				return;
			}
		}
	}
}

static inline void
vmt_centroid_active(const struct vmt_state *s, int32_t *cx_out, int32_t *cy_out)
{
	int64_t sx = 0, sy = 0;
	int64_t n = 0;
	for (uint8_t i = 0u; i < VMT_MAX_FINGERS; i++) {
		if (s->fingers[i].active) {
			sx += s->fingers[i].x;
			sy += s->fingers[i].y;
			n++;
		}
	}
	if (n == 0) {
		*cx_out = 0;
		*cy_out = 0;
		return;
	}
	*cx_out = (int32_t)(sx / n);
	*cy_out = (int32_t)(sy / n);
}

static inline void
vmt_reset_gesture_state(struct vmt_state *s)
{
	s->state = VMT_IDLE;
	s->held_buttons = 0u;
	s->acc_x_q8 = 0;
	s->acc_y_q8 = 0;
	s->has_last_tap = false;
	s->two_tap_armed = false;
	s->vel_accum_x = 0;
	s->vel_accum_y = 0;
	s->vel_x_q8 = 0;
	s->vel_y_q8 = 0;
	s->next_inertia_us = 0ULL;
	s->pinch_key_accum = 0;
	s->four_tracking = false;
	s->four_ruined = false;
	s->four_peak = 0u;
}

/* F44_05_TP_SET_MODE: safe runtime toggle for applyMode()/toggleMode() when no fingers are down */
static inline bool
vmt_set_mode(struct vmt_state *s, bool trackpad_mode)
{
	if (s == NULL || !s->cfg.enabled || s->active_count != 0u) {
		return false;
	}
	if (s->trackpad_mode == trackpad_mode) {
		return true;
	}
	s->trackpad_mode = trackpad_mode;
	vmt_reset_gesture_state(s);
	return true;
}

static inline void
vmt_emit_rel_accel(struct vmt_state *s, int32_t dx, int32_t dy, uint64_t dt_us,
    uint8_t buttons, uint16_t tag, struct vmt_out *out, int out_cap, int *count)
{
	if (dx == 0 && dy == 0) {
		return;
	}
	uint64_t eff_dt = dt_us;
	if (eff_dt < 1000ULL)  eff_dt = 4166ULL;    /* default 240 Hz sample interval */
	if (eff_dt > 100000ULL) eff_dt = 100000ULL;

	uint32_t dist_px = (uint32_t)vmt_dist_px(0, 0, dx, dy);
	uint64_t spd64 = ((uint64_t)dist_px * 1000000ULL) / eff_dt;
	uint32_t spd = spd64 > 0xffffffffULL ? 0xffffffffu : (uint32_t)spd64;
	int32_t gain_q8 = vmt_accel_q8(spd);

	int64_t ax = (int64_t)s->acc_x_q8 + (int64_t)dx * (int64_t)gain_q8;
	int64_t ay = (int64_t)s->acc_y_q8 + (int64_t)dy * (int64_t)gain_q8;

	int64_t ix = ax / VMT_Q8_ONE;
	int64_t iy = ay / VMT_Q8_ONE;
	s->acc_x_q8 = (int32_t)(ax - ix * VMT_Q8_ONE);
	s->acc_y_q8 = (int32_t)(ay - iy * VMT_Q8_ONE);

	int32_t ex = (ix > VMT_REL_CLAMP) ? VMT_REL_CLAMP : (ix < -VMT_REL_CLAMP ? -VMT_REL_CLAMP : (int32_t)ix);
	int32_t ey = (iy > VMT_REL_CLAMP) ? VMT_REL_CLAMP : (iy < -VMT_REL_CLAMP ? -VMT_REL_CLAMP : (int32_t)iy);

	if (ex != 0 || ey != 0) {
		vmt_emit(out, out_cap, count, VMT_OUT_REL, buttons, ex, ey, 0u, 0u, tag);
	}
}

static inline void
vmt_release_buttons(struct vmt_state *s, struct vmt_out *out, int out_cap, int *count)
{
	if (s->held_buttons != 0u) {
		s->held_buttons = 0u;
		vmt_emit(out, out_cap, count, VMT_OUT_REL, 0u, 0, 0, 0u, 0u, VMT_TAG_BUTTON_REL);
	}
}

/* ---- Deadline & Tick ------------------------------------------------------------------------- */

/* Returns absolute timestamp in us when vmt_tick() should next fire, or 0 if no timer needed. */
static inline uint64_t
vmt_deadline(const struct vmt_state *s)
{
	if (s == NULL || !s->cfg.enabled || !s->trackpad_mode) {
		return 0ULL;
	}
	if (s->state == VMT_ONE_PENDING) {
		return s->one_down_us + s->cfg.long_press_us;
	}
	if (s->state == VMT_DRAG_ARMED) {
		return s->one_down_us + s->cfg.tap_max_us;
	}
	if (s->state == VMT_INERTIA) {
		return s->next_inertia_us;
	}
	return 0ULL;
}

static inline int
vmt_tick(struct vmt_state *s, uint64_t now_us, struct vmt_out *out, int out_cap)
{
	int count = 0;

	if (s == NULL || !s->cfg.enabled || !s->trackpad_mode) {
		return 0;
	}

	if (s->state == VMT_ONE_PENDING) {
		if (now_us >= s->one_down_us && (now_us - s->one_down_us) >= s->cfg.long_press_us) {
			/* Stationary long press >= 500 ms -> right-click */
			vmt_emit(out, out_cap, &count, VMT_OUT_REL, 2u, 0, 0, 0u, 0u, VMT_TAG_LONG_PRESS);
			vmt_emit(out, out_cap, &count, VMT_OUT_REL, 0u, 0, 0, 0u, 0u, VMT_TAG_LONG_PRESS);
			s->has_last_tap = false;
			s->state = VMT_SPENT;
		}
		return count;
	}

	if (s->state == VMT_DRAG_ARMED) {
		if (now_us >= s->one_down_us && (now_us - s->one_down_us) >= s->cfg.tap_max_us) {
			/* Double-tap held stationary -> lock left button for drag */
			s->state = VMT_DRAG;
			s->held_buttons = 1u;
			s->acc_x_q8 = 0;
			s->acc_y_q8 = 0;
			vmt_emit(out, out_cap, &count, VMT_OUT_REL, 1u, 0, 0, 0u, 0u, VMT_TAG_DRAG);
		}
		return count;
	}

	if (s->state == VMT_INERTIA) {
		int guard = 0;
		while (s->state == VMT_INERTIA && now_us >= s->next_inertia_us && guard < 8) {
			guard++;
			s->vel_x_q8 = (int32_t)(((int64_t)s->vel_x_q8 * VMT_INERTIA_DECAY_Q8) / VMT_Q8_ONE);
			s->vel_y_q8 = (int32_t)(((int64_t)s->vel_y_q8 * VMT_INERTIA_DECAY_Q8) / VMT_Q8_ONE);

			if (vmt_abs32(s->vel_x_q8) < VMT_Q8_ONE && vmt_abs32(s->vel_y_q8) < VMT_Q8_ONE) {
				s->vel_x_q8 = 0;
				s->vel_y_q8 = 0;
				s->next_inertia_us = 0ULL;
				s->state = VMT_IDLE;
				break;
			}
			int32_t sx = s->vel_x_q8 / VMT_Q8_ONE;
			int32_t sy = s->vel_y_q8 / VMT_Q8_ONE;
			vmt_emit(out, out_cap, &count, VMT_OUT_SCROLL, 0u, sx, sy, 0u, 0u, VMT_TAG_INERTIA);
			s->next_inertia_us += VMT_INERTIA_TICK_US;
		}
		/* F46_11_TP_LATE_INERTIA_REBASE: never leave next_inertia_us in the past after a stall */
		if (s->state == VMT_INERTIA) {
			bool cancel_inertia = false;
			s->next_inertia_us = vayu_f46_tp_rearm_inertia_deadline(
			    now_us, s->next_inertia_us, VMT_INERTIA_TICK_US, &cancel_inertia);
			if (cancel_inertia) {
				s->vel_x_q8 = 0;
				s->vel_y_q8 = 0;
				s->state = VMT_IDLE;
			}
		}
		return count;
	}

	return 0;
}

/* ---- Main touch entry point ------------------------------------------------------------------ */

static inline int
vmt_touch(struct vmt_state *s, uint32_t type, uint32_t finger, uint32_t raw_x, uint32_t raw_y,
    uint64_t now_us, struct vmt_out *out, int out_cap)
{
	int count = 0;
	int32_t px = 0, py = 0;

	if (s == NULL || !s->cfg.enabled || finger >= VMT_MAX_FINGERS) {
		return 0;
	}
	if (type < VMT_TOUCH_DOWN || type > VMT_TOUCH_UP) {
		return 0;
	}

	vmt_to_panel_px(&s->cfg, raw_x, raw_y, &px, &py);
	struct vmt_finger *f = &s->fingers[finger];

	/* ----------------------------------------------------------------
	 * Update per-finger slot & 4-finger tap watchdog (active in BOTH
	 * trackpad_mode=1 and passthrough mode=0 so 4-finger tap toggles
	 * both ways cleanly).
	 * ---------------------------------------------------------------- */
	int32_t prev_x = f->x;
	int32_t prev_y = f->y;
	uint64_t prev_us = f->last_us;

	if (type == VMT_TOUCH_DOWN) {
		/* Any new finger immediately halts scroll inertia */
		if (s->state == VMT_INERTIA) {
			s->vel_x_q8 = 0;
			s->vel_y_q8 = 0;
			s->next_inertia_us = 0ULL;
			s->state = VMT_IDLE;
		}
		if (!f->active) {
			f->active = true;
			s->active_count++;
		}
		f->x = px;
		f->y = py;
		f->start_x = px;
		f->start_y = py;
		f->four_start_x = px;
		f->four_start_y = py;
		f->max_travel_sq = 0;
		f->down_us = now_us;
		f->last_us = now_us;

		if (s->active_count == 1u) {
			s->four_tracking = true;
			s->four_ruined = false;
			s->four_peak = 1u;
			s->four_start_us = now_us;
		} else if (s->four_tracking) {
			if (s->active_count > s->four_peak) {
				s->four_peak = s->active_count;
			}
			if (s->active_count > 4u ||
			    (now_us >= s->four_start_us && (now_us - s->four_start_us) >= s->cfg.four_tap_max_us)) {
				s->four_ruined = true;
			}
		}
	} else if (type == VMT_TOUCH_MOVE) {
		if (!f->active) {
			return 0;
		}
		f->x = px;
		f->y = py;
		f->last_us = now_us;
		int64_t tdx = (int64_t)px - (int64_t)f->four_start_x;
		int64_t tdy = (int64_t)py - (int64_t)f->four_start_y;
		int64_t tsq = tdx * tdx + tdy * tdy;
		int64_t lim4 = (int64_t)s->cfg.tap4_slop_px * (int64_t)s->cfg.tap4_slop_px;
		if (tsq >= lim4) {
			s->four_ruined = true;
		}
		if (tsq > (int64_t)f->max_travel_sq && tsq <= (int64_t)INT32_MAX) {
			f->max_travel_sq = (int32_t)tsq;
		}
	} else { /* VMT_TOUCH_UP */
		if (!f->active) {
			return 0;
		}
		f->x = px;
		f->y = py;
		f->last_us = now_us;
		int64_t tdx = (int64_t)px - (int64_t)f->four_start_x;
		int64_t tdy = (int64_t)py - (int64_t)f->four_start_y;
		int64_t tsq = tdx * tdx + tdy * tdy;
		int64_t lim4 = (int64_t)s->cfg.tap4_slop_px * (int64_t)s->cfg.tap4_slop_px;
		if (tsq >= lim4) {
			s->four_ruined = true;
		}
		f->active = false;
		if (s->active_count > 0u) {
			s->active_count--;
		}

		/* Check 4-finger tap completion when all fingers lift */
		if (s->active_count == 0u && s->four_tracking && !s->four_ruined &&
		    s->four_peak == 4u &&
		    now_us >= s->four_start_us &&
		    (now_us - s->four_start_us) < s->cfg.four_tap_max_us) {
			vmt_release_buttons(s, out, out_cap, &count);
			s->trackpad_mode = !s->trackpad_mode;
			vmt_reset_gesture_state(s);
			vmt_emit(out, out_cap, &count, VMT_OUT_MODE_TOGGLE, 0u,
			    s->trackpad_mode ? 1 : 0, 0, 0u, 0u, VMT_TAG_MODE_TOGGLE);
			return count;
		}
		if (s->active_count == 0u) {
			s->four_tracking = false;
			s->four_ruined = false;
			s->four_peak = 0u;
		}
	}

	/* If user toggled into direct-touch passthrough mode, do not emit trackpad events. */
	if (!s->trackpad_mode) {
		return count;
	}

	/* ----------------------------------------------------------------
	 * Virtual Trackpad FSM (trackpad_mode == true)
	 * ---------------------------------------------------------------- */
	if (type == VMT_TOUCH_DOWN) {
		if (s->active_count == 1u) {
			s->primary_finger = (uint8_t)finger;
			s->one_down_us = now_us;
			s->acc_x_q8 = 0;
			s->acc_y_q8 = 0;

			if (s->has_last_tap && now_us >= s->last_tap_up_us &&
			    (now_us - s->last_tap_up_us) < s->cfg.drag_gap_us) {
				s->state = VMT_DRAG_ARMED;
			} else {
				s->has_last_tap = false;
				s->state = VMT_ONE_PENDING;
			}
			return count;
		}

		if (s->active_count == 2u) {
			/* Second finger landed: promote from 1-finger pending/move/drag-armed to 2-finger */
			if (s->state == VMT_DRAG) {
				vmt_release_buttons(s, out, out_cap, &count);
			}
			if (s->state == VMT_SPENT) {
				return count;
			}
			vmt_find_two_active(s, &s->two_f0, &s->two_f1);
			struct vmt_finger *a = &s->fingers[s->two_f0];
			struct vmt_finger *b = &s->fingers[s->two_f1];
			/* Re-anchor both fingers for 2-finger gesture */
			a->start_x = a->x;
			a->start_y = a->y;
			b->start_x = b->x;
			b->start_y = b->y;
			s->two_cx0 = (a->x + b->x) / 2;
			s->two_cy0 = (a->y + b->y) / 2;
			s->two_last_cx = s->two_cx0;
			s->two_last_cy = s->two_cy0;
			s->two_d0 = vmt_dist_px(a->x, a->y, b->x, b->y);
			s->pinch_last_dist = s->two_d0;
			s->pinch_key_accum = 0;
			s->two_start_us = now_us;
			s->two_tap_armed = false;
			s->vel_window_us = now_us;
			s->vel_accum_x = 0;
			s->vel_accum_y = 0;
			s->vel_x_q8 = 0;
			s->vel_y_q8 = 0;
			s->has_last_tap = false;
			s->state = VMT_TWO_PENDING;
			return count;
		}

		if (s->active_count == 3u) {
			if (s->state == VMT_DRAG) {
				vmt_release_buttons(s, out, out_cap, &count);
			}
			if (s->state == VMT_SPENT) {
				return count;
			}
			vmt_centroid_active(s, &s->three_cx0, &s->three_cy0);
			s->has_last_tap = false;
			s->two_tap_armed = false;
			s->state = VMT_THREE_PENDING;
			return count;
		}

		if (s->active_count == 4u) {
			if (s->state == VMT_DRAG) {
				vmt_release_buttons(s, out, out_cap, &count);
			}
			s->has_last_tap = false;
			s->two_tap_armed = false;
			if (!s->four_ruined) {
				s->state = VMT_FOUR_PENDING;
			} else {
				s->state = VMT_SPENT;
			}
			return count;
		}

		/* >= 5 fingers */
		vmt_release_buttons(s, out, out_cap, &count);
		s->state = VMT_SPENT;
		return count;
	}

	if (type == VMT_TOUCH_MOVE) {
		switch (s->state) {
		case VMT_ONE_PENDING: {
			if ((uint8_t)finger != s->primary_finger) {
				return count;
			}
			/* Check overdue long-press before testing movement */
			if (now_us >= s->one_down_us && (now_us - s->one_down_us) >= s->cfg.long_press_us) {
				vmt_emit(out, out_cap, &count, VMT_OUT_REL, 2u, 0, 0, 0u, 0u, VMT_TAG_LONG_PRESS);
				vmt_emit(out, out_cap, &count, VMT_OUT_REL, 0u, 0, 0, 0u, 0u, VMT_TAG_LONG_PRESS);
				s->state = VMT_SPENT;
				return count;
			}
			int32_t dist = vmt_dist_px(f->start_x, f->start_y, px, py);
			if (dist >= s->cfg.tap_slop_px) {
				/* F44_05_TP_INIT_DELTA: preserve initial displacement from start_x/start_y */
				s->state = VMT_ONE_MOVE;
				s->four_ruined = true;
				uint64_t dt = now_us > f->down_us ? (now_us - f->down_us) : 0ULL;
				vmt_emit_rel_accel(s, px - f->start_x, py - f->start_y, dt, 0u, VMT_TAG_MOVE, out, out_cap, &count);
			}
			return count;
		}

		case VMT_ONE_MOVE: {
			if ((uint8_t)finger != s->primary_finger) {
				return count;
			}
			uint64_t dt = now_us > prev_us ? (now_us - prev_us) : 0ULL;
			vmt_emit_rel_accel(s, px - prev_x, py - prev_y, dt, 0u, VMT_TAG_MOVE, out, out_cap, &count);
			return count;
		}

		case VMT_DRAG_ARMED: {
			if ((uint8_t)finger != s->primary_finger) {
				return count;
			}
			int32_t dist = vmt_dist_px(f->start_x, f->start_y, px, py);
			if (dist >= 4) {
				/* F44_05_TP_DRAG_INIT_DELTA: preserve initial drag displacement from start_x/start_y */
				s->state = VMT_DRAG;
				s->held_buttons = 1u;
				s->has_last_tap = false;
				s->four_ruined = true;
				uint64_t dt = now_us > f->down_us ? (now_us - f->down_us) : 0ULL;
				vmt_emit(out, out_cap, &count, VMT_OUT_REL, 1u, 0, 0, 0u, 0u, VMT_TAG_DRAG);
				vmt_emit_rel_accel(s, px - f->start_x, py - f->start_y, dt, 1u, VMT_TAG_DRAG, out, out_cap, &count);
			}
			return count;
		}

		case VMT_DRAG: {
			if ((uint8_t)finger != s->primary_finger) {
				return count;
			}
			uint64_t dt = now_us > prev_us ? (now_us - prev_us) : 0ULL;
			vmt_emit_rel_accel(s, px - prev_x, py - prev_y, dt, 1u, VMT_TAG_DRAG, out, out_cap, &count);
			return count;
		}

		case VMT_TWO_PENDING: {
			if (s->active_count != 2u) {
				return count;
			}
			const struct vmt_finger *a = &s->fingers[s->two_f0];
			const struct vmt_finger *b = &s->fingers[s->two_f1];
			int32_t cur_d = vmt_dist_px(a->x, a->y, b->x, b->y);
			int32_t dd = cur_d - s->two_d0;
			int32_t cx = (a->x + b->x) / 2;
			int32_t cy = (a->y + b->y) / 2;

			/* F46_11_TP_PINCH_DOMINANCE: avoid accidental pinch misfire during parallel 2-finger scroll */
			int32_t pre_cdist = vmt_dist_px(s->two_cx0, s->two_cy0, cx, cy);
			if (vayu_f46_tp_two_finger_prefers_pinch(s->two_d0, dd, pre_cdist,
			    s->cfg.pinch_thresh_px, s->cfg.scroll_thresh_px)) {
				s->state = VMT_PINCH;
				s->four_ruined = true;
				int32_t zdelta = cur_d - s->pinch_last_dist;
				s->pinch_last_dist = cur_d;
				int32_t zq8 = (int32_t)(((int64_t)zdelta * VMT_Q8_ONE) / (int64_t)s->cfg.pinch_thresh_px);
				vmt_emit(out, out_cap, &count, VMT_OUT_ZOOM, 0u, zdelta, zq8, 0u, 0u, VMT_TAG_PINCH);
				if (s->cfg.pinch_key_mode) {
					s->pinch_key_accum += zdelta;
					while (s->pinch_key_accum >= s->cfg.pinch_thresh_px) {
						s->pinch_key_accum -= s->cfg.pinch_thresh_px;
						vmt_emit(out, out_cap, &count, VMT_OUT_KEY_COMBO, 0u, 1, 0,
						    VMT_HID_KEY_LGUI, VMT_HID_KEY_EQUAL, VMT_TAG_PINCH);
					}
					while (s->pinch_key_accum <= -s->cfg.pinch_thresh_px) {
						s->pinch_key_accum += s->cfg.pinch_thresh_px;
						vmt_emit(out, out_cap, &count, VMT_OUT_KEY_COMBO, 0u, -1, 0,
						    VMT_HID_KEY_LGUI, VMT_HID_KEY_MINUS, VMT_TAG_PINCH);
					}
				}
				return count;
			}

			/* Check 2-finger scroll centroid displacement */
			int32_t cdist = vmt_dist_px(s->two_cx0, s->two_cy0, cx, cy);
			if (cdist >= s->cfg.scroll_thresh_px) {
				s->state = VMT_SCROLL;
				s->four_ruined = true;
				int32_t sign = s->cfg.natural_scroll ? -1 : 1; /* F44_05_TP_SCROLL_SIGN_PENDING */
				int32_t sx = (cx - s->two_last_cx) * sign;
				int32_t sy = (cy - s->two_last_cy) * sign;
				s->two_last_cx = cx;
				s->two_last_cy = cy;
				if (sx != 0 || sy != 0) {
					vmt_emit(out, out_cap, &count, VMT_OUT_SCROLL, 0u, sx, sy, 0u, 0u, VMT_TAG_SCROLL);
					s->vel_accum_x += sx;
					s->vel_accum_y += sy;
					if (now_us > s->vel_window_us && (now_us - s->vel_window_us) >= 8000ULL) {
						uint64_t dt = now_us - s->vel_window_us;
						if (dt > 100000ULL) dt = 100000ULL;
						s->vel_x_q8 = vmt_clamp32((int32_t)(((int64_t)s->vel_accum_x * VMT_Q8_ONE * (int64_t)VMT_INERTIA_TICK_US) / (int64_t)dt),
						    -VMT_INERTIA_MAX_VEL_Q8, VMT_INERTIA_MAX_VEL_Q8);
						s->vel_y_q8 = vmt_clamp32((int32_t)(((int64_t)s->vel_accum_y * VMT_Q8_ONE * (int64_t)VMT_INERTIA_TICK_US) / (int64_t)dt),
						    -VMT_INERTIA_MAX_VEL_Q8, VMT_INERTIA_MAX_VEL_Q8);
						s->vel_accum_x = 0;
						s->vel_accum_y = 0;
						s->vel_window_us = now_us;
					}
				}
			}
			return count;
		}

		case VMT_SCROLL: {
			if (s->active_count != 2u) {
				return count;
			}
			const struct vmt_finger *a = &s->fingers[s->two_f0];
			const struct vmt_finger *b = &s->fingers[s->two_f1];
			int32_t cx = (a->x + b->x) / 2;
			int32_t cy = (a->y + b->y) / 2;
			int32_t sign = s->cfg.natural_scroll ? -1 : 1; /* F44_05_TP_SCROLL_SIGN_ACTIVE */
			int32_t sx = (cx - s->two_last_cx) * sign;
			int32_t sy = (cy - s->two_last_cy) * sign;
			s->two_last_cx = cx;
			s->two_last_cy = cy;
			if (sx != 0 || sy != 0) {
				vmt_emit(out, out_cap, &count, VMT_OUT_SCROLL, 0u, sx, sy, 0u, 0u, VMT_TAG_SCROLL);
				s->vel_accum_x += sx;
				s->vel_accum_y += sy;
				if (now_us > s->vel_window_us && (now_us - s->vel_window_us) >= 8000ULL) {
					uint64_t dt = now_us - s->vel_window_us;
					if (dt > 100000ULL) dt = 100000ULL;
					int32_t inst_vx = vmt_clamp32((int32_t)(((int64_t)s->vel_accum_x * VMT_Q8_ONE * (int64_t)VMT_INERTIA_TICK_US) / (int64_t)dt),
					    -VMT_INERTIA_MAX_VEL_Q8, VMT_INERTIA_MAX_VEL_Q8);
					int32_t inst_vy = vmt_clamp32((int32_t)(((int64_t)s->vel_accum_y * VMT_Q8_ONE * (int64_t)VMT_INERTIA_TICK_US) / (int64_t)dt),
					    -VMT_INERTIA_MAX_VEL_Q8, VMT_INERTIA_MAX_VEL_Q8);
					if (s->vel_x_q8 == 0 && s->vel_y_q8 == 0) {
						s->vel_x_q8 = inst_vx;
						s->vel_y_q8 = inst_vy;
					} else {
						s->vel_x_q8 = (s->vel_x_q8 + inst_vx) / 2;
						s->vel_y_q8 = (s->vel_y_q8 + inst_vy) / 2;
					}
					s->vel_accum_x = 0;
					s->vel_accum_y = 0;
					s->vel_window_us = now_us;
				}
			}
			return count;
		}

		case VMT_PINCH: {
			if (s->active_count != 2u) {
				return count;
			}
			const struct vmt_finger *a = &s->fingers[s->two_f0];
			const struct vmt_finger *b = &s->fingers[s->two_f1];
			int32_t cur_d = vmt_dist_px(a->x, a->y, b->x, b->y);
			int32_t zdelta = cur_d - s->pinch_last_dist;
			if (zdelta != 0) {
				s->pinch_last_dist = cur_d;
				int32_t zq8 = (int32_t)(((int64_t)zdelta * VMT_Q8_ONE) / (int64_t)s->cfg.pinch_thresh_px);
				vmt_emit(out, out_cap, &count, VMT_OUT_ZOOM, 0u, zdelta, zq8, 0u, 0u, VMT_TAG_PINCH);
				if (s->cfg.pinch_key_mode) {
					s->pinch_key_accum += zdelta;
					while (s->pinch_key_accum >= s->cfg.pinch_thresh_px) {
						s->pinch_key_accum -= s->cfg.pinch_thresh_px;
						vmt_emit(out, out_cap, &count, VMT_OUT_KEY_COMBO, 0u, 1, 0,
						    VMT_HID_KEY_LGUI, VMT_HID_KEY_EQUAL, VMT_TAG_PINCH);
					}
					while (s->pinch_key_accum <= -s->cfg.pinch_thresh_px) {
						s->pinch_key_accum += s->cfg.pinch_thresh_px;
						vmt_emit(out, out_cap, &count, VMT_OUT_KEY_COMBO, 0u, -1, 0,
						    VMT_HID_KEY_LGUI, VMT_HID_KEY_MINUS, VMT_TAG_PINCH);
					}
				}
			}
			return count;
		}

		case VMT_THREE_PENDING: {
			if (s->active_count != 3u) {
				return count;
			}
			int32_t cx = 0, cy = 0;
			vmt_centroid_active(s, &cx, &cy);
			int32_t dx = cx - s->three_cx0;
			int32_t dy = cy - s->three_cy0;
			int32_t adx = vmt_abs32(dx);
			int32_t ady = vmt_abs32(dy);

			if (adx >= s->cfg.swipe3_thresh_px || ady >= s->cfg.swipe3_thresh_px) {
				s->four_ruined = true;
				if (adx >= ady) {
					/* Horizontal 3-finger swipe -> Space switch */
					if (dx > 0) {
						vmt_emit(out, out_cap, &count, VMT_OUT_KEY_COMBO, 0u, dx, dy,
						    VMT_HID_KEY_LCTRL, VMT_HID_KEY_LEFT, VMT_TAG_SPACE_LEFT);
					} else {
						vmt_emit(out, out_cap, &count, VMT_OUT_KEY_COMBO, 0u, dx, dy,
						    VMT_HID_KEY_LCTRL, VMT_HID_KEY_RIGHT, VMT_TAG_SPACE_RIGHT);
					}
				} else {
					/* Vertical 3-finger swipe -> Mission Control (up) / App Expose (down) */
					if (dy < 0) {
						vmt_emit(out, out_cap, &count, VMT_OUT_KEY_COMBO, 0u, dx, dy,
						    VMT_HID_KEY_LCTRL, VMT_HID_KEY_UP, VMT_TAG_MISSION_CTRL);
					} else {
						vmt_emit(out, out_cap, &count, VMT_OUT_KEY_COMBO, 0u, dx, dy,
						    VMT_HID_KEY_LCTRL, VMT_HID_KEY_DOWN, VMT_TAG_APP_EXPOSE);
					}
				}
				s->state = VMT_SPENT;
			}
			return count;
		}

		default:
			return count;
		}
	}

	/* ----------------------------------------------------------------
	 * VMT_TOUCH_UP handling (trackpad_mode == true)
	 * ---------------------------------------------------------------- */
	switch (s->state) {
	case VMT_ONE_PENDING:
		if (s->active_count == 0u) {
			int32_t dist = vmt_dist_px(f->start_x, f->start_y, px, py);
			if (now_us >= s->one_down_us && (now_us - s->one_down_us) < s->cfg.tap_max_us &&
			    dist < s->cfg.tap_slop_px) {
				vmt_emit(out, out_cap, &count, VMT_OUT_REL, 1u, 0, 0, 0u, 0u, VMT_TAG_TAP);
				vmt_emit(out, out_cap, &count, VMT_OUT_REL, 0u, 0, 0, 0u, 0u, VMT_TAG_TAP);
				s->last_tap_up_us = now_us;
				s->has_last_tap = true;
			} else if (now_us >= s->one_down_us && (now_us - s->one_down_us) >= s->cfg.long_press_us &&
			    dist < s->cfg.tap_slop_px) {
				vmt_emit(out, out_cap, &count, VMT_OUT_REL, 2u, 0, 0, 0u, 0u, VMT_TAG_LONG_PRESS);
				vmt_emit(out, out_cap, &count, VMT_OUT_REL, 0u, 0, 0, 0u, 0u, VMT_TAG_LONG_PRESS);
				s->has_last_tap = false;
			}
			s->state = VMT_IDLE;
		}
		break;

	case VMT_DRAG_ARMED:
		if (s->active_count == 0u) {
			int32_t dist = vmt_dist_px(f->start_x, f->start_y, px, py);
			if (now_us >= s->one_down_us && (now_us - s->one_down_us) < s->cfg.tap_max_us &&
			    dist < s->cfg.tap_slop_px) {
				/* Quick second tap -> second click (double-click) */
				vmt_emit(out, out_cap, &count, VMT_OUT_REL, 1u, 0, 0, 0u, 0u, VMT_TAG_TAP);
				vmt_emit(out, out_cap, &count, VMT_OUT_REL, 0u, 0, 0, 0u, 0u, VMT_TAG_TAP);
			}
			s->has_last_tap = false;
			s->state = VMT_IDLE;
		}
		break;

	case VMT_DRAG:
		if (s->active_count == 0u || (uint8_t)finger == s->primary_finger) {
			vmt_release_buttons(s, out, out_cap, &count);
			s->state = (s->active_count == 0u) ? VMT_IDLE : VMT_SPENT;
		}
		break;

	case VMT_ONE_MOVE:
		if (s->active_count == 0u) {
			s->state = VMT_IDLE;
		}
		break;

	case VMT_TWO_PENDING: {
		bool fast_ok = (now_us >= s->two_start_us) && ((now_us - s->two_start_us) < s->cfg.two_tap_max_us);
		int32_t travel = vmt_dist_px(f->start_x, f->start_y, px, py);
		if (s->active_count == 1u) {
			/* First of two fingers lifted cleanly -> arm 2-finger tap for when second lifts */
			if (fast_ok && travel < s->cfg.tap_slop_px) {
				s->two_tap_armed = true;
			} else {
				s->two_tap_armed = false;
				s->state = VMT_SPENT;
			}
		} else if (s->active_count == 0u) {
			if (s->two_tap_armed && fast_ok && travel < s->cfg.tap_slop_px) {
				vmt_emit(out, out_cap, &count, VMT_OUT_REL, 2u, 0, 0, 0u, 0u, VMT_TAG_TWO_TAP);
				vmt_emit(out, out_cap, &count, VMT_OUT_REL, 0u, 0, 0, 0u, 0u, VMT_TAG_TWO_TAP);
			}
			s->two_tap_armed = false;
			s->state = VMT_IDLE;
		}
		break;
	}

	case VMT_SCROLL:
		if (s->active_count == 0u) {
			/* Fold any trailing scroll accumulator into final release velocity */
			if (s->vel_accum_x != 0 || s->vel_accum_y != 0) {
				uint64_t dt = (now_us > s->vel_window_us) ? (now_us - s->vel_window_us) : VMT_INERTIA_TICK_US;
				if (dt < 8000ULL)   dt = 8000ULL;
				if (dt > 100000ULL) dt = 100000ULL;
				int32_t inst_vx = vmt_clamp32((int32_t)(((int64_t)s->vel_accum_x * VMT_Q8_ONE * (int64_t)VMT_INERTIA_TICK_US) / (int64_t)dt),
				    -VMT_INERTIA_MAX_VEL_Q8, VMT_INERTIA_MAX_VEL_Q8);
				int32_t inst_vy = vmt_clamp32((int32_t)(((int64_t)s->vel_accum_y * VMT_Q8_ONE * (int64_t)VMT_INERTIA_TICK_US) / (int64_t)dt),
				    -VMT_INERTIA_MAX_VEL_Q8, VMT_INERTIA_MAX_VEL_Q8);
				if (s->vel_x_q8 == 0 && s->vel_y_q8 == 0) {
					s->vel_x_q8 = inst_vx;
					s->vel_y_q8 = inst_vy;
				} else {
					s->vel_x_q8 = (s->vel_x_q8 + inst_vx) / 2;
					s->vel_y_q8 = (s->vel_y_q8 + inst_vy) / 2;
				}
				s->vel_accum_x = 0;
				s->vel_accum_y = 0;
			}
			/* F46_11_TP_INERTIA_PAUSE_GUARD: suppress ghost inertia after >80 ms finger pause */
			if (vayu_f46_tp_should_launch_inertia(now_us, s->vel_window_us,
			    s->vel_x_q8, s->vel_y_q8, VMT_Q8_ONE)) {
				s->state = VMT_INERTIA;
				s->next_inertia_us = now_us + VMT_INERTIA_TICK_US;
			} else {
				s->vel_x_q8 = 0;
				s->vel_y_q8 = 0;
				s->state = VMT_IDLE;
			}
		}
		break;

	case VMT_PINCH:
	case VMT_THREE_PENDING:
	case VMT_FOUR_PENDING:
	case VMT_SPENT:
	default:
		if (s->active_count == 0u) {
			vmt_release_buttons(s, out, out_cap, &count);
			s->state = VMT_IDLE;
		}
		break;
	}

	return count;
}

#ifdef __cplusplus
}
#endif

#endif /* _VAYU_MAC_TRACKPAD_H_ */
