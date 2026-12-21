/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * vayu_venus_vt_f44_logic.h -- Pure C11/C++17 shared logic for Round F44-09:
 *   iOS 27 SM8150 Venus VideoToolbox Userland Encoder Bridge (R44-02 Gaps #1 & #6).
 *
 * Shared directly between:
 *   - libhakios_venus_vt.m (arm64e -fno-ptrauth-returns VideoToolbox plugin)
 *   - test_f44_09.c (Linux C11 ASan + UBSan host test suite)
 *
 * Key Round F44-09 guarantees:
 *   1. Strict opt-in boot-arg gating (vayu_venus_vt=2):
 *        - mode 0 (default): completely off; SW VCPHEVC/H264SW only; ZERO ReplayKit impact.
 *        - mode 1: /dev/vayu-venus CLI/direct C API only; VT CreateInstance stays on SW VCPHEVC.
 *        - mode 2: active VTVideoEncoder / CMBaseObject HW wrapper calling /dev/vayu-venus
 *          (VAYU_VENUS_IOC_GET_CAPS / _SESSION_OPEN / _PROCESS_FRAME / _FLUSH / _SESSION_CLOSE).
 *   2. Safe SW fallback on ENODEV / EIO / ETIMEDOUT / EBUSY / wrong ABI:
 *        - Fatal errors (ENODEV, EIO, ETIMEDOUT, ENXIO) latch sticky SW fallback so ReplayKit /
 *          Camera / AVAssetWriter never stall or crash; delegates cleanly to VCPHEVC / H264SW.
 *        - Transient EBUSY falls back for the current session without permanently disabling HW.
 *   3. Gap #6 fix (kCMSampleAttachmentKey_NotSync):
 *        - Non-IDR frames MUST attach kCMSampleAttachmentKey_NotSync = kCFBooleanTrue.
 *        - IDR/IRAP keyframes MUST omit/clear kCMSampleAttachmentKey_NotSync (and mark
 *          kCMSampleAttachmentKey_DependsOnOthers = kCFBooleanFalse) so QuickTime / Photos /
 *          AVAssetWriter seek & scrub cleanly.
 *        - Cross-checks actual Annex-B NAL IDR/IRAP scan when available so firmware flag bugs
 *          never mis-tag a P-frame as sync or an IDR as non-sync.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef VAYU_VENUS_VT_F44_LOGIC_H
#define VAYU_VENUS_VT_F44_LOGIC_H

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "vayu_venus_ioctl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Boot-arg / mode levels for vayu_venus_vt=<N> */
#define VAYU_VENUS_VT_BOOTARG_KEY       "vayu_venus_vt"
#define VAYU_VENUS_VT_MODE_OFF          0u
#define VAYU_VENUS_VT_MODE_CDEV         1u
#define VAYU_VENUS_VT_MODE_BRIDGE       2u /* F44-09 opt-in VTVideoEncoder CMBaseObject wrapper */

/* Convenience aliases matching R44-02 shorthand while using exact vayu_venus_ioctl.h ABI v1 codes */
#ifndef VAYU_VENUS_IOC_OPEN
#define VAYU_VENUS_IOC_OPEN             VAYU_VENUS_IOC_SESSION_OPEN
#endif
#ifndef VAYU_VENUS_IOC_ENCODE
#define VAYU_VENUS_IOC_ENCODE           VAYU_VENUS_IOC_PROCESS_FRAME
#endif
#ifndef VAYU_VENUS_IOC_CLOSE
#define VAYU_VENUS_IOC_CLOSE            VAYU_VENUS_IOC_SESSION_CLOSE
#endif

#define VAYU_VENUS_VT_DEFAULT_FPS       30u
#define VAYU_VENUS_VT_DEFAULT_BITRATE   8000000u
#define VAYU_VENUS_VT_DEFAULT_GOP       60u
#define VAYU_VENUS_VT_DEFAULT_TIMEOUT   1500u

/* ---- 1. Strict boot-arg & env mode parser ----------------------------------------------------- */

static inline uint32_t
vayu_venus_vt_parse_bootarg_mode(const char *bootargs)
{
	const char *p, *end;
	const size_t klen = sizeof(VAYU_VENUS_VT_BOOTARG_KEY) - 1u;
	uint32_t mode = VAYU_VENUS_VT_MODE_OFF;

	if (bootargs == NULL) {
		return VAYU_VENUS_VT_MODE_OFF;
	}
	for (p = bootargs; *p != '\0'; p = end) {
		while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		for (end = p; *end != '\0' && *end != ' ' && *end != '\t' && *end != '\r' && *end != '\n';
		    end++) {
		}
		size_t tlen = (size_t)(end - p);
		if (tlen >= klen + 2u &&
		    memcmp(p, VAYU_VENUS_VT_BOOTARG_KEY, klen) == 0 &&
		    p[klen] == '=') {
			const char *v = p + klen + 1u;
			size_t vlen = tlen - (klen + 1u);
			uint32_t acc = 0u;
			bool valid = (vlen > 0u && vlen <= 3u);
			for (size_t i = 0; i < vlen && valid; i++) {
				if (v[i] < '0' || v[i] > '9') {
					valid = false;
				} else {
					acc = acc * 10u + (uint32_t)(v[i] - '0');
				}
			}
			if (valid) {
				mode = (acc > VAYU_VENUS_VT_MODE_BRIDGE) ? VAYU_VENUS_VT_MODE_BRIDGE : acc;
			}
		}
	}
	return mode;
}

static inline uint32_t
vayu_venus_vt_effective_mode(const char *bootargs, const char *env_override)
{
	if (env_override != NULL && env_override[0] != '\0' && env_override[1] == '\0') {
		if (env_override[0] == '0') {
			return VAYU_VENUS_VT_MODE_OFF;
		}
		if (env_override[0] == '1') {
			return VAYU_VENUS_VT_MODE_CDEV;
		}
		if (env_override[0] == '2') {
			return VAYU_VENUS_VT_MODE_BRIDGE;
		}
	}
	return vayu_venus_vt_parse_bootarg_mode(bootargs);
}

/* ---- 2. Safe HW-vs-SW fallback policy --------------------------------------------------------- */

enum vayu_vt_fallback_action {
	VAYU_VT_FB_NONE = 0,
	VAYU_VT_FB_USE_VCPHEVC = 1,
	VAYU_VT_FB_USE_H264SW = 2,
	VAYU_VT_FB_LATCH_AND_VCPHEVC = 3,
	VAYU_VT_FB_LATCH_AND_H264SW = 4
};

static inline bool
vayu_venus_vt_should_use_hw_bridge(uint32_t mode, bool hw_available, bool fallback_latched)
{
	return mode >= VAYU_VENUS_VT_MODE_BRIDGE && hw_available && !fallback_latched;
}

static inline bool
vayu_venus_vt_errno_latches_fallback(int err)
{
	return err == ENODEV || err == EIO || err == ETIMEDOUT || err == ENXIO;
}

static inline enum vayu_vt_fallback_action
vayu_venus_vt_decide_fallback(int err, uint32_t codec_ioctl, bool has_vcphevc)
{
	bool latch = vayu_venus_vt_errno_latches_fallback(err);
	if (codec_ioctl == VAYU_VENUS_CODEC_HEVC && has_vcphevc) {
		return latch ? VAYU_VT_FB_LATCH_AND_VCPHEVC : VAYU_VT_FB_USE_VCPHEVC;
	}
	return latch ? VAYU_VT_FB_LATCH_AND_H264SW : VAYU_VT_FB_USE_H264SW;
}

/* ---- 3. Gap #6: kCMSampleAttachmentKey_NotSync classifier ------------------------------------- */

struct vayu_vt_sync_decision {
	bool is_keyframe;
	bool attach_not_sync_true;
	bool clear_not_sync;
	bool attach_depends_on_others_false;
};

/*
 * Determine exact CoreMedia sample buffer sync attachments for an encoded frame.
 *   - When bitstream_scanned is true (from venus_conv_extract_{h264,hevc}_ps), actual NAL
 *     IDR/IRAP presence is authoritative over firmware flags.
 *   - Non-IDR frames: attach_not_sync_true = true (caller sets kCMSampleAttachmentKey_NotSync = true).
 *   - IDR keyframes:  clear_not_sync = true, attach_depends_on_others_false = true
 *                     (caller omits/removes kCMSampleAttachmentKey_NotSync).
 */
static inline struct vayu_vt_sync_decision
vayu_venus_vt_classify_sync(uint32_t frame_out_flags, bool bitstream_has_idr, bool bitstream_scanned)
{
	struct vayu_vt_sync_decision d;
	bool is_kf;

	if (bitstream_scanned) {
		is_kf = bitstream_has_idr;
	} else {
		is_kf = (frame_out_flags & VAYU_VENUS_FRAME_KEYFRAME) != 0u;
	}
	d.is_keyframe = is_kf;
	d.attach_not_sync_true = !is_kf;
	d.clear_not_sync = is_kf;
	d.attach_depends_on_others_false = is_kf;
	return d;
}

/* ---- 4. Property sanitization, GOP scheduler & overflow-safe CMTime -> us --------------------- */

static inline uint32_t
vayu_venus_vt_clamp_bitrate(uint32_t br)
{
	if (br == 0u) {
		return VAYU_VENUS_VT_DEFAULT_BITRATE;
	}
	if (br < VAYU_VENUS_MIN_BITRATE) {
		return VAYU_VENUS_MIN_BITRATE;
	}
	if (br > VAYU_VENUS_MAX_BITRATE) {
		return VAYU_VENUS_MAX_BITRATE;
	}
	return br;
}

static inline uint32_t
vayu_venus_vt_clamp_fps(uint32_t fps)
{
	if (fps == 0u) {
		return VAYU_VENUS_VT_DEFAULT_FPS;
	}
	if (fps < VAYU_VENUS_MIN_FPS) {
		return VAYU_VENUS_MIN_FPS;
	}
	if (fps > VAYU_VENUS_MAX_FPS) {
		return VAYU_VENUS_MAX_FPS;
	}
	return fps;
}

static inline bool
vayu_venus_vt_should_force_keyframe(uint64_t frame_index, uint32_t max_kf_interval, bool req_force)
{
	if (req_force || frame_index == 0u) {
		return true;
	}
	if (max_kf_interval > 0u && (frame_index % (uint64_t)max_kf_interval) == 0u) {
		return true;
	}
	return false;
}

/* Overflow-safe conversion of (CMTime.value, CMTime.timescale) to non-negative microseconds. */
static inline uint64_t
vayu_venus_vt_cmtime_to_us(int64_t value, int32_t timescale, uint64_t fallback_pts_us)
{
	if (timescale <= 0 || value < 0) {
		return fallback_pts_us;
	}
	uint64_t v = (uint64_t)value;
	uint64_t ts = (uint64_t)timescale;
	uint64_t sec = v / ts;
	uint64_t rem = v % ts;
	if (sec > UINT64_MAX / 1000000ull) {
		return fallback_pts_us;
	}
	uint64_t us = sec * 1000000ull;
	uint64_t rem_us = (rem * 1000000ull) / ts;
	if (us > UINT64_MAX - rem_us) {
		return fallback_pts_us;
	}
	return us + rem_us;
}

/* ---- 5. Gap #1: Mockable VTVideoEncoder / CMBaseObject session state machine ------------------ */

enum vayu_vt_core_state {
	VAYU_VT_STATE_IDLE = 0,
	VAYU_VT_STATE_OPEN = 1,
	VAYU_VT_STATE_FLUSHED = 2,
	VAYU_VT_STATE_CLOSED = 3,
	VAYU_VT_STATE_FALLBACK_SW = 4
};

struct vayu_vt_ioctl_ops {
	int (*open_dev)(const char *path, int flags, void *ctx);
	int (*ioctl_dev)(int fd, unsigned long req, void *arg, void *ctx);
	int (*close_dev)(int fd, void *ctx);
	void *ctx;
};

struct vayu_vt_encoder_core {
	enum vayu_vt_core_state state;
	int fd;
	bool session_open;
	bool fallback_latched;
	bool realtime;
	uint32_t codec_ioctl;
	uint32_t width;
	uint32_t height;
	uint32_t fps;
	uint32_t bitrate;
	uint32_t max_keyframe_interval;
	uint32_t timeout_ms;
	int last_errno;
	uint64_t frame_index;
	uint64_t frames_encoded;
	uint64_t keyframes_encoded;
	uint64_t non_keyframes_encoded;
	struct vayu_venus_caps caps;
	struct vayu_venus_session_cfg cfg;
	struct vayu_vt_sync_decision last_sync;
};

static inline void
vayu_vt_core_init(struct vayu_vt_encoder_core *c, uint32_t codec_ioctl)
{
	if (c == NULL) {
		return;
	}
	memset(c, 0, sizeof(*c));
	c->state = VAYU_VT_STATE_IDLE;
	c->fd = -1;
	c->codec_ioctl = codec_ioctl;
	c->fps = VAYU_VENUS_VT_DEFAULT_FPS;
	c->bitrate = VAYU_VENUS_VT_DEFAULT_BITRATE;
	c->max_keyframe_interval = VAYU_VENUS_VT_DEFAULT_GOP;
	c->timeout_ms = VAYU_VENUS_VT_DEFAULT_TIMEOUT;
	c->realtime = true;
}

static inline bool
vayu_vt_core_probe(const struct vayu_vt_ioctl_ops *ops, struct vayu_venus_caps *out_caps, int *out_err)
{
	struct vayu_venus_caps caps;
	int fd;

	if (out_err != NULL) {
		*out_err = 0;
	}
	if (ops == NULL || ops->open_dev == NULL || ops->ioctl_dev == NULL || ops->close_dev == NULL) {
		if (out_err != NULL) {
			*out_err = EINVAL;
		}
		return false;
	}
	memset(&caps, 0, sizeof(caps));
	fd = ops->open_dev(VAYU_VENUS_DEV_PATH, 2 /* O_RDWR */, ops->ctx);
	if (fd < 0) {
		if (out_err != NULL) {
			*out_err = (errno != 0) ? errno : ENODEV;
		}
		return false;
	}
	if (ops->ioctl_dev(fd, (unsigned long)VAYU_VENUS_IOC_GET_CAPS, &caps, ops->ctx) != 0) {
		int e = (errno != 0) ? errno : EIO;
		(void)ops->close_dev(fd, ops->ctx);
		if (out_err != NULL) {
			*out_err = e;
		}
		return false;
	}
	(void)ops->close_dev(fd, ops->ctx);

	if (caps.magic != VAYU_VENUS_MAGIC ||
	    caps.abi_version != VAYU_VENUS_ABI_VER ||
	    caps.state != VAYU_VENUS_STATE_READY ||
	    (caps.pixfmts & VAYU_VENUS_PIXFMT_NV12) == 0u ||
	    (caps.dirs & VAYU_VENUS_DIR_ENC) == 0u) {
		if (out_err != NULL) {
			*out_err = ENODEV;
		}
		return false;
	}
	if (out_caps != NULL) {
		*out_caps = caps;
	}
	return true;
}

static inline void
vayu_vt_core_end_session(struct vayu_vt_encoder_core *c, const struct vayu_vt_ioctl_ops *ops)
{
	if (c == NULL) {
		return;
	}
	if (c->fd >= 0 && ops != NULL && ops->ioctl_dev != NULL && ops->close_dev != NULL) {
		if (c->session_open && c->cfg.session_id != 0u) {
			struct vayu_venus_session_ctl ctl;
			memset(&ctl, 0, sizeof(ctl));
			ctl.magic = VAYU_VENUS_MAGIC;
			ctl.abi_version = VAYU_VENUS_ABI_VER;
			ctl.session_id = c->cfg.session_id;
			(void)ops->ioctl_dev(c->fd, (unsigned long)VAYU_VENUS_IOC_SESSION_CLOSE, &ctl, ops->ctx);
		}
		(void)ops->close_dev(c->fd, ops->ctx);
	}
	c->fd = -1;
	c->session_open = false;
	c->cfg.session_id = 0u;
	if (!c->fallback_latched) {
		c->state = VAYU_VT_STATE_CLOSED;
	}
}

static inline bool
vayu_vt_core_begin_session(struct vayu_vt_encoder_core *c, const struct vayu_vt_ioctl_ops *ops,
    uint32_t width, uint32_t height, uint32_t fps, uint32_t bitrate, int *out_err)
{
	struct vayu_venus_caps caps;
	int err = 0;

	if (out_err != NULL) {
		*out_err = 0;
	}
	if (c == NULL || ops == NULL || ops->open_dev == NULL ||
	    ops->ioctl_dev == NULL || ops->close_dev == NULL) {
		if (out_err != NULL) {
			*out_err = EINVAL;
		}
		return false;
	}
	if (c->fallback_latched) {
		if (out_err != NULL) {
			*out_err = ENODEV;
		}
		return false;
	}
	if (c->session_open) {
		vayu_vt_core_end_session(c, ops);
	}

	if (!vayu_vt_core_probe(ops, &caps, &err)) {
		c->last_errno = err;
		if (vayu_venus_vt_errno_latches_fallback(err)) {
			c->fallback_latched = true;
			c->state = VAYU_VT_STATE_FALLBACK_SW;
		}
		if (out_err != NULL) {
			*out_err = err;
		}
		return false;
	}
	if ((caps.codecs & c->codec_ioctl) == 0u) {
		c->last_errno = ENODEV;
		c->fallback_latched = true;
		c->state = VAYU_VT_STATE_FALLBACK_SW;
		if (out_err != NULL) {
			*out_err = ENODEV;
		}
		return false;
	}

	c->caps = caps;
	c->width = width;
	c->height = height;
	c->fps = vayu_venus_vt_clamp_fps(fps != 0u ? fps : c->fps);
	c->bitrate = vayu_venus_vt_clamp_bitrate(bitrate != 0u ? bitrate : c->bitrate);

	memset(&c->cfg, 0, sizeof(c->cfg));
	c->cfg.magic = VAYU_VENUS_MAGIC;
	c->cfg.abi_version = VAYU_VENUS_ABI_VER;
	c->cfg.dir = VAYU_VENUS_DIR_ENC;
	c->cfg.codec = c->codec_ioctl;
	c->cfg.pixfmt = VAYU_VENUS_PIXFMT_NV12;
	c->cfg.width = c->width;
	c->cfg.height = c->height;
	c->cfg.fps = c->fps;
	c->cfg.bitrate = c->bitrate;
	c->cfg.keyframe_interval = c->max_keyframe_interval;

	if (vayu_venus_validate_cfg(&c->cfg, caps.max_width, caps.max_height) != VAYU_VENUS_VAL_OK) {
		c->last_errno = EINVAL;
		if (out_err != NULL) {
			*out_err = EINVAL;
		}
		return false;
	}

	c->fd = ops->open_dev(VAYU_VENUS_DEV_PATH, 2 /* O_RDWR */, ops->ctx);
	if (c->fd < 0) {
		err = (errno != 0) ? errno : ENODEV;
		c->last_errno = err;
		if (vayu_venus_vt_errno_latches_fallback(err)) {
			c->fallback_latched = true;
			c->state = VAYU_VT_STATE_FALLBACK_SW;
		}
		if (out_err != NULL) {
			*out_err = err;
		}
		return false;
	}

	if (ops->ioctl_dev(c->fd, (unsigned long)VAYU_VENUS_IOC_SESSION_OPEN, &c->cfg, ops->ctx) != 0) {
		err = (errno != 0) ? errno : EIO;
		c->last_errno = err;
		(void)ops->close_dev(c->fd, ops->ctx);
		c->fd = -1;
		c->session_open = false;
		if (vayu_venus_vt_errno_latches_fallback(err)) {
			c->fallback_latched = true;
			c->state = VAYU_VT_STATE_FALLBACK_SW;
		}
		if (out_err != NULL) {
			*out_err = err;
		}
		return false;
	}

	c->session_open = true;
	c->frame_index = 0u;
	c->state = VAYU_VT_STATE_OPEN;
	return true;
}

static inline bool
vayu_vt_core_submit_frame(struct vayu_vt_encoder_core *c, const struct vayu_vt_ioctl_ops *ops,
    uint64_t in_ptr, uint32_t in_bytes, uint32_t in_stride_y,
    uint64_t out_ptr, uint32_t out_capacity,
    uint64_t pts_us, bool req_force_kf, uint32_t iosurface_id,
    bool bitstream_has_idr, bool bitstream_scanned,
    struct vayu_venus_frame *out_frame, int *out_err)
{
	struct vayu_venus_frame fr;
	bool force_kf;

	if (out_err != NULL) {
		*out_err = 0;
	}
	if (c == NULL || ops == NULL || ops->ioctl_dev == NULL || !c->session_open || c->fd < 0) {
		if (out_err != NULL) {
			*out_err = ENODEV;
		}
		return false;
	}

	force_kf = vayu_venus_vt_should_force_keyframe(c->frame_index, c->max_keyframe_interval, req_force_kf);
	memset(&fr, 0, sizeof(fr));
	fr.magic = VAYU_VENUS_MAGIC;
	fr.abi_version = VAYU_VENUS_ABI_VER;
	fr.session_id = c->cfg.session_id;
	fr.flags = force_kf ? VAYU_VENUS_FRAME_KEYFRAME : 0u;
	fr.pts_us = pts_us;
	fr.in_ptr = in_ptr;
	fr.in_bytes = in_bytes;
	fr.in_stride_y = in_stride_y != 0u ? in_stride_y : c->width;
	fr.out_ptr = out_ptr;
	fr.out_capacity = out_capacity;
	fr.iosurface_id = iosurface_id;
	fr.timeout_ms = c->timeout_ms != 0u ? c->timeout_ms : VAYU_VENUS_VT_DEFAULT_TIMEOUT;

	if (vayu_venus_validate_frame(&fr, &c->cfg, VAYU_VENUS_MAX_FRAME_BYTES, VAYU_VENUS_MAX_FRAME_BYTES) !=
	    VAYU_VENUS_VAL_OK) {
		c->last_errno = EINVAL;
		if (out_err != NULL) {
			*out_err = EINVAL;
		}
		return false;
	}

	if (ops->ioctl_dev(c->fd, (unsigned long)VAYU_VENUS_IOC_PROCESS_FRAME, &fr, ops->ctx) != 0) {
		int err = (errno != 0) ? errno : EIO;
		c->last_errno = err;
		if (vayu_venus_vt_errno_latches_fallback(err)) {
			c->fallback_latched = true;
			c->state = VAYU_VT_STATE_FALLBACK_SW;
			vayu_vt_core_end_session(c, ops);
		}
		if (out_err != NULL) {
			*out_err = err;
		}
		return false;
	}

	if (fr.out_bytes == 0u || fr.out_bytes > out_capacity) {
		c->last_errno = EIO;
		if (out_err != NULL) {
			*out_err = EIO;
		}
		return false;
	}

	c->last_sync = vayu_venus_vt_classify_sync(fr.flags, bitstream_has_idr, bitstream_scanned);
	c->frame_index++;
	c->frames_encoded++;
	if (c->last_sync.is_keyframe) {
		c->keyframes_encoded++;
	} else {
		c->non_keyframes_encoded++;
	}
	if (out_frame != NULL) {
		*out_frame = fr;
	}
	return true;
}

static inline bool
vayu_vt_core_flush(struct vayu_vt_encoder_core *c, const struct vayu_vt_ioctl_ops *ops, int *out_err)
{
	struct vayu_venus_session_ctl ctl;

	if (out_err != NULL) {
		*out_err = 0;
	}
	if (c == NULL || ops == NULL || ops->ioctl_dev == NULL || !c->session_open || c->fd < 0) {
		return true;
	}
	memset(&ctl, 0, sizeof(ctl));
	ctl.magic = VAYU_VENUS_MAGIC;
	ctl.abi_version = VAYU_VENUS_ABI_VER;
	ctl.session_id = c->cfg.session_id;
	if (ops->ioctl_dev(c->fd, (unsigned long)VAYU_VENUS_IOC_FLUSH, &ctl, ops->ctx) != 0) {
		int err = (errno != 0) ? errno : EIO;
		c->last_errno = err;
		if (vayu_venus_vt_errno_latches_fallback(err)) {
			c->fallback_latched = true;
			c->state = VAYU_VT_STATE_FALLBACK_SW;
			vayu_vt_core_end_session(c, ops);
		}
		if (out_err != NULL) {
			*out_err = err;
		}
		return false;
	}
	c->state = VAYU_VT_STATE_FLUSHED;
	return true;
}

#ifdef __cplusplus
}
#endif

#endif /* VAYU_VENUS_VT_F44_LOGIC_H */
