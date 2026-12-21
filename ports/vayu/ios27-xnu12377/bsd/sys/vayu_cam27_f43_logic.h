/*
 * vayu_cam27_f43_logic.h -- pure C11 freestanding state machines and helpers for Round f43
 * iOS 27 (XNU 12377) Camera (IMX582 + OV8856 + S5K3T2) + PM8150L Torch + Audio call_mic_share.
 *
 * No kernel-only headers, no dynamic allocation, no global mutable state. Compiles cleanly both
 * inside XNU 12377 (bsd/dev/vayu_camera.c, bsd/dev/vayu_audio.c) and in standalone C11 userland
 * / host tests (-std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined).
 */
#ifndef _VAYU_CAM27_F43_LOGIC_H_
#define _VAYU_CAM27_F43_LOGIC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* ------------------------------------------------------ CSIPHY v1.1 IRQ status registers */

#define VAYU_CSIPHY_IRQ_STATUS0         0x820u
#define VAYU_CSIPHY_IRQ_STATUS1         0x824u
#define VAYU_CSIPHY_IRQ_STATUS2         0x828u

struct vayu_cam27_csiphy_irq {
	uint32_t s0;
	uint32_t s1;
	uint32_t s2;
};

static inline bool
vayu_cam27_csiphy_irq_any(const struct vayu_cam27_csiphy_irq *q)
{
	if (q == NULL) {
		return false;
	}
	return (q->s0 | q->s1 | q->s2) != 0u;
}

/* --------------------------------------------------- f43 camera boot-arg config resolver */

#define VAYU_CAM27_LEGACY_IDLE_MS       1000u
#define VAYU_CAM27_F39_IDLE_MS          3000u
#define VAYU_CAM27_IDLE_MIN_MS          500u
#define VAYU_CAM27_IDLE_MAX_MS          60000u

#define VAYU_OV8856_DEFAULT_LINES       600u
#define VAYU_OV8856_DEFAULT_GAIN        0x100u

struct vayu_cam27_f43_cfg {
	uint32_t f39_umbrella;   /* vayu_cam27_f39=1 */
	uint32_t uw_fix;         /* vayu_cam_uw_fix=1 (implied by vayu_cam27_f39=1) */
	uint32_t idle_ms;        /* vayu_cam_idle_ms (1000 legacy; 3000 when vayu_cam27_f39=1) */
	uint32_t lazy_ring;      /* vayu_cam27_lazy_ring=1 (implied by vayu_cam27_f39=1) */
	uint32_t csiphy_diag;    /* vayu_cam27_csiphy_diag=1 (implied by vayu_cam27_f39=1) */
};

static inline uint32_t
vayu_cam27_f43_clamp_idle_ms(uint32_t ms, uint32_t fallback_ms)
{
	if (ms == 0u) {
		ms = fallback_ms;
	}
	if (ms < VAYU_CAM27_IDLE_MIN_MS) {
		return VAYU_CAM27_IDLE_MIN_MS;
	}
	if (ms > VAYU_CAM27_IDLE_MAX_MS) {
		return VAYU_CAM27_IDLE_MAX_MS;
	}
	return ms;
}

/*
 * Resolves all f43 iOS 27 camera switches with strict default-0 preservation:
 * - When f39_umbrella == 0 and no individual arg is passed: uw_fix=0, lazy_ring=0,
 *   csiphy_diag=0, idle_ms=1000 (legacy behavior unchanged).
 * - When f39_umbrella != 0: uw_fix=1, lazy_ring=1, csiphy_diag=1, idle_ms=3000 unless
 *   explicitly overridden by an individual boot-arg (e.g. vayu_cam27_lazy_ring=0).
 */
static inline struct vayu_cam27_f43_cfg
vayu_cam27_f43_resolve_cfg(uint32_t f39_umbrella,
    bool has_uw_fix, uint32_t exp_uw_fix,
    bool has_idle_ms, uint32_t exp_idle_ms,
    bool has_lazy_ring, uint32_t exp_lazy_ring,
    bool has_csiphy_diag, uint32_t exp_csiphy_diag)
{
	struct vayu_cam27_f43_cfg c;
	uint32_t def_flag = (f39_umbrella != 0u) ? 1u : 0u;
	uint32_t def_idle = (f39_umbrella != 0u) ? VAYU_CAM27_F39_IDLE_MS : VAYU_CAM27_LEGACY_IDLE_MS;

	c.f39_umbrella = def_flag;
	c.uw_fix = has_uw_fix ? (exp_uw_fix != 0u ? 1u : 0u) : def_flag;
	c.idle_ms = has_idle_ms ? vayu_cam27_f43_clamp_idle_ms(exp_idle_ms, def_idle) : def_idle;
	c.lazy_ring = has_lazy_ring ? (exp_lazy_ring != 0u ? 1u : 0u) : def_flag;
	c.csiphy_diag = has_csiphy_diag ? (exp_csiphy_diag != 0u ? 1u : 0u) : def_flag;
	return c;
}

static inline void
vayu_cam27_f43_ov8856_clamp_ae(uint32_t lines, uint32_t most_lines,
    uint32_t gain, uint32_t gain_unity, uint32_t gain_max,
    uint32_t *out_lines, uint32_t *out_gain)
{
	uint32_t l = lines;
	uint32_t g = gain;

	if (most_lines < 4u) {
		most_lines = 4u;
	}
	if (l < 4u) {
		l = 4u;
	} else if (l > most_lines) {
		l = most_lines;
	}
	if (gain_unity == 0u) {
		gain_unity = VAYU_OV8856_DEFAULT_GAIN;
	}
	if (gain_max < gain_unity) {
		gain_max = gain_unity;
	}
	if (g < gain_unity) {
		g = gain_unity;
	} else if (g > gain_max) {
		g = gain_max;
	}
	if (out_lines != NULL) {
		*out_lines = l;
	}
	if (out_gain != NULL) {
		*out_gain = g;
	}
}

/* ----------------------------------------------------- lazy ring buffer state machine */

enum vayu_cam27_ring_state {
	VAYU_CAM_RING_UNALLOCATED = 0,
	VAYU_CAM_RING_ALLOCATING  = 1,
	VAYU_CAM_RING_READY       = 2,
	VAYU_CAM_RING_FAILED      = 3
};

struct vayu_cam27_lazy_ring {
	enum vayu_cam27_ring_state state;
	bool lazy_enabled;
	uint32_t ring_slots;
	uint32_t place_bytes;
	uint64_t ring_bytes;
	uint32_t alloc_attempts;
	uint32_t alloc_failures;
	uint32_t opens_seen;
};

static inline uint32_t
vayu_cam27_align_up_u32(uint32_t value, uint32_t align)
{
	uint32_t rem;

	if (align <= 1u) {
		return value;
	}
	rem = value % align;
	if (rem == 0u) {
		return value;
	}
	if (value > UINT32_MAX - (align - rem)) {
		return 0u; /* overflow */
	}
	return value + (align - rem);
}

static inline bool
vayu_cam27_lazy_ring_init(struct vayu_cam27_lazy_ring *r, bool lazy_enabled,
    uint32_t ring_slots, uint32_t largest_frame_bytes, uint32_t page_size)
{
	uint32_t place;

	if (r == NULL) {
		return false;
	}
	memset(r, 0, sizeof(*r));
	if (ring_slots == 0u || largest_frame_bytes == 0u || page_size == 0u) {
		return false;
	}
	place = vayu_cam27_align_up_u32(largest_frame_bytes, page_size);
	if (place == 0u) {
		return false;
	}
	r->state = VAYU_CAM_RING_UNALLOCATED;
	r->lazy_enabled = lazy_enabled;
	r->ring_slots = ring_slots;
	r->place_bytes = place;
	r->ring_bytes = (uint64_t)ring_slots * (uint64_t)place;
	return true;
}

static inline bool
vayu_cam27_lazy_ring_is_ready(const struct vayu_cam27_lazy_ring *r)
{
	return r != NULL && r->state == VAYU_CAM_RING_READY;
}

/* Returns resident kernel bytes (0 at idle before first open() when lazy_enabled). */
static inline uint64_t
vayu_cam27_lazy_ring_resident_bytes(const struct vayu_cam27_lazy_ring *r)
{
	if (r == NULL || r->state != VAYU_CAM_RING_READY) {
		return 0ULL;
	}
	return r->ring_bytes;
}

/*
 * Called under cam_fake_lock on open() (or boot when !lazy_enabled).
 * Returns true iff the caller is elected to perform kmem_alloc() OUTSIDE the lock.
 * Returns false if already READY or if another thread is currently ALLOCATING.
 */
static inline bool
vayu_cam27_lazy_ring_begin_alloc(struct vayu_cam27_lazy_ring *r)
{
	if (r == NULL || r->ring_bytes == 0ULL) {
		return false;
	}
	if (r->state == VAYU_CAM_RING_READY || r->state == VAYU_CAM_RING_ALLOCATING) {
		return false;
	}
	r->state = VAYU_CAM_RING_ALLOCATING;
	r->alloc_attempts++;
	return true;
}

/* Called under cam_fake_lock after kmem_alloc() completes. */
static inline void
vayu_cam27_lazy_ring_finish_alloc(struct vayu_cam27_lazy_ring *r, bool ok)
{
	if (r == NULL || r->state != VAYU_CAM_RING_ALLOCATING) {
		return;
	}
	if (ok) {
		r->state = VAYU_CAM_RING_READY;
	} else {
		r->state = VAYU_CAM_RING_FAILED;
		r->alloc_failures++;
	}
}

static inline void
vayu_cam27_lazy_ring_record_open(struct vayu_cam27_lazy_ring *r)
{
	if (r != NULL) {
		r->opens_seen++;
	}
}

/* ------------------------------------------- audio call_mic_share state machine (f37/f43) */

#define VAYU_CALL_MIC_PAUSE_TIMEOUT_MS  600u
#define VAYU_CALL_MIC_PAUSE_POLL_MS     5u

enum vayu_call_mic_share_action {
	VAYU_MIC_SHARE_PROCEED        = 0, /* vayu_mic=0: no contention */
	VAYU_MIC_SHARE_ABORT_CONFLICT = 1, /* vayu_mic=1 && call_mic_share=0: legacy abort */
	VAYU_MIC_SHARE_WAIT_PAUSE     = 2  /* vayu_mic=1 && call_mic_share=1: pause mic & wait */
};

struct vayu_call_mic_share_state {
	bool enabled;              /* vayu_call_mic_share=1 */
	bool mic_ios;              /* vayu_mic=1 */
	bool mic_active;           /* /dev/hakios-mic DSP capture currently active */
	bool mic_paused_for_call;  /* paused for q6voice ownership of AFE TX */
	bool call_conv_rearm;      /* CONVERSATION arrived after ring timeout */
};

static inline void
vayu_call_mic_share_init(struct vayu_call_mic_share_state *st, bool enabled, bool mic_ios)
{
	if (st == NULL) {
		return;
	}
	memset(st, 0, sizeof(*st));
	st->enabled = enabled;
	st->mic_ios = mic_ios;
}

static inline enum vayu_call_mic_share_action
vayu_call_mic_share_voice_begin(struct vayu_call_mic_share_state *st)
{
	if (st == NULL || !st->mic_ios) {
		return VAYU_MIC_SHARE_PROCEED;
	}
	if (!st->enabled) {
		return VAYU_MIC_SHARE_ABORT_CONFLICT;
	}
	st->mic_paused_for_call = true;
	return VAYU_MIC_SHARE_WAIT_PAUSE;
}

static inline void
vayu_call_mic_share_voice_fail(struct vayu_call_mic_share_state *st)
{
	if (st == NULL) {
		return;
	}
	st->mic_paused_for_call = false;
}

/*
 * When a voice path ends:
 * - If has_next_mode is true (VoLTE <-> CS handover), keep mic paused so /dev/hakios-mic
 *   does not steal AFE TX between teardown and bring-up of the next mode.
 * - Otherwise, resume /dev/hakios-mic cleanly and clear call_conv_rearm.
 */
static inline void
vayu_call_mic_share_voice_end(struct vayu_call_mic_share_state *st, bool has_next_mode)
{
	if (st == NULL || has_next_mode) {
		return;
	}
	st->mic_paused_for_call = false;
	st->call_conv_rearm = false;
}

static inline bool
vayu_call_mic_share_should_mic_run(const struct vayu_call_mic_share_state *st,
    bool ios_wants, bool mic_stopping)
{
	if (!ios_wants || mic_stopping) {
		return false;
	}
	if (st != NULL && st->mic_paused_for_call) {
		return false;
	}
	return true;
}

/* Pausing for a call must never increment mic_failures toward permanent shutdown. */
static inline bool
vayu_call_mic_share_feed_ok_on_exit(const struct vayu_call_mic_share_state *st, bool feed_ok)
{
	if (feed_ok) {
		return true;
	}
	return st != NULL && st->mic_paused_for_call;
}

static inline void
vayu_call_mic_share_on_conversation(struct vayu_call_mic_share_state *st, int on)
{
	if (st == NULL) {
		return;
	}
	if (on != 0 && st->enabled) {
		st->call_conv_rearm = true;
	}
}

static inline bool
vayu_call_mic_share_consume_rearm(struct vayu_call_mic_share_state *st,
    bool voice_started, bool gave_up_said)
{
	if (st == NULL || !st->call_conv_rearm) {
		return false;
	}
	st->call_conv_rearm = false;
	return !voice_started && gave_up_said;
}

/* ------------------------------------------- torch clamp & MIPI RAW10 helpers */

#define VAYU_TORCH_LEVEL_MAX            1000u

static inline uint32_t
vayu_torch_clamp_level(int32_t raw_level)
{
	if (raw_level <= 0) {
		return 0u;
	}
	if ((uint32_t)raw_level > VAYU_TORCH_LEVEL_MAX) {
		return VAYU_TORCH_LEVEL_MAX;
	}
	return (uint32_t)raw_level;
}

static inline uint32_t
vayu_torch_from_float(float unit_level)
{
	/* NaN fails both comparisons below and safely clamps to 0. */
	if (!(unit_level > 0.0f)) {
		return 0u;
	}
	if (unit_level >= 1.0f) {
		return VAYU_TORCH_LEVEL_MAX;
	}
	return (uint32_t)(unit_level * 1000.0f + 0.5f);
}

/* Exact RAW10 line stride matching bsd/dev/vayu_camera.c RAW10_STRIDE(w) for all 4-pixel-aligned widths,
 * and safely rounding up partial 4-pixel tails to a full 5-byte MIPI RAW10 group. */
static inline uint32_t
vayu_raw10_stride(uint32_t width)
{
	uint32_t groups = (width + 3u) / 4u;
	return ((groups * 5u) + 15u) & ~15u;
}

/*
 * Unpack one row of packed MIPI RAW10 (4 pixels in 5 bytes: g[0..3] hold bits [9:2],
 * g[4] holds the 4 low 2-bit pairs with pixel i in bits [2*i+1 : 2*i]).
 * Returns number of pixels unpacked (equals width on success, 0 on bounds error).
 */
static inline uint32_t
vayu_raw10_unpack_row(const uint8_t *src, size_t src_bytes, uint32_t width, uint16_t *dst)
{
	size_t full_groups;
	uint32_t tail;
	size_t need_bytes;

	if (src == NULL || dst == NULL || width == 0u) {
		return 0u;
	}
	full_groups = (size_t)(width / 4u);
	tail = width & 3u;
	need_bytes = full_groups * 5u + (tail != 0u ? 5u : 0u);
	if (src_bytes < need_bytes) {
		return 0u;
	}
	for (size_t g = 0u; g < full_groups; g++) {
		const uint8_t *p = src + g * 5u;
		uint8_t lo = p[4];
		uint32_t x = (uint32_t)(g * 4u);

		dst[x + 0u] = (uint16_t)(((uint16_t)p[0] << 2) | ((lo >> 0) & 3u));
		dst[x + 1u] = (uint16_t)(((uint16_t)p[1] << 2) | ((lo >> 2) & 3u));
		dst[x + 2u] = (uint16_t)(((uint16_t)p[2] << 2) | ((lo >> 4) & 3u));
		dst[x + 3u] = (uint16_t)(((uint16_t)p[3] << 2) | ((lo >> 6) & 3u));
	}
	if (tail != 0u) {
		const uint8_t *p = src + full_groups * 5u;
		uint8_t lo = p[4];
		uint32_t base = (uint32_t)(full_groups * 4u);

		for (uint32_t i = 0u; i < tail; i++) {
			dst[base + i] = (uint16_t)(((uint16_t)p[i] << 2) | ((lo >> (2u * i)) & 3u));
		}
	}
	return width;
}

#endif /* _VAYU_CAM27_F43_LOGIC_H_ */
