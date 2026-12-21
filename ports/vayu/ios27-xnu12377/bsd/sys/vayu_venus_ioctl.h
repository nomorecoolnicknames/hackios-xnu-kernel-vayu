/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * Shared Kernel <-> Userland ioctl ABI and pure-C11 validation/pool helpers for
 * SM8150 Venus hardware VideoToolbox (/dev/vayu-venus).
 *
 * Pure C11 header (only <stdbool.h>, <stddef.h>, <stdint.h>) so XNU kernel code,
 * iOS userland (libhakios-venus-vt.dylib, venus_vt_ctl), and Linux ASan/UBSan
 * host tests compile and execute the EXACT same ABI and bounds checks.
 */
#ifndef _SYS_VAYU_VENUS_IOCTL_H_
#define _SYS_VAYU_VENUS_IOCTL_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define VAYU_VENUS_DEV_NAME             "vayu-venus"
#define VAYU_VENUS_DEV_PATH             "/dev/vayu-venus"

#define VAYU_VENUS_MAGIC                0x564E5553u /* 'VNUS' */
#define VAYU_VENUS_ABI_VER              1u

/* Device state (struct vayu_venus_caps.state). */
#define VAYU_VENUS_STATE_OFF            0u
#define VAYU_VENUS_STATE_READY          1u
#define VAYU_VENUS_STATE_FAULT          2u
#define VAYU_VENUS_STATE_QUIESCING      3u

/* Codec identifiers / capability bitmask. */
#define VAYU_VENUS_CODEC_H264           (1u << 0)
#define VAYU_VENUS_CODEC_HEVC           (1u << 1)

/* Session direction identifiers / capability bitmask. */
#define VAYU_VENUS_DIR_ENC              (1u << 0)
#define VAYU_VENUS_DIR_DEC              (1u << 1)

/* Uncompressed pixel formats (linear NV12 forced in Phase 1). */
#define VAYU_VENUS_PIXFMT_NV12          (1u << 0)
#define VAYU_VENUS_PIXFMT_NV12_UBWC     (1u << 1) /* defined, off in Phase 1 */

/* Capability feature flags. */
#define VAYU_VENUS_CAP_POLL_ONLY        (1u << 0) /* WRAPPER_INTR_MASK=0, bounded poll */
#define VAYU_VENUS_CAP_IOSURFACE_ID     (1u << 1) /* Phase-2 zero-copy IOSurface map */
#define VAYU_VENUS_CAP_ANNEXB           (1u << 2) /* Annex-B compressed bitstream */

/* Per-frame flags (struct vayu_venus_frame.flags). */
#define VAYU_VENUS_FRAME_KEYFRAME       (1u << 0) /* in: force IDR; out: IDR produced */
#define VAYU_VENUS_FRAME_EOS            (1u << 1) /* in/out: end-of-stream */
#define VAYU_VENUS_FRAME_CSD            (1u << 2) /* out: VPS/SPS/PPS header attached */
#define VAYU_VENUS_FRAME_IOSURFACE      (1u << 3) /* in: Phase-2 iosurface_id slot */
#define VAYU_VENUS_FRAME_PORT_RECFG     (1u << 4) /* out: DEC port settings changed */
#define VAYU_VENUS_FRAME_KNOWN_MASK     (VAYU_VENUS_FRAME_KEYFRAME | VAYU_VENUS_FRAME_EOS | \
                                         VAYU_VENUS_FRAME_CSD | VAYU_VENUS_FRAME_IOSURFACE | \
                                         VAYU_VENUS_FRAME_PORT_RECFG)

/* Hard safety bounds (shared by kernel ioctl handlers and host unit tests). */
#define VAYU_VENUS_MIN_WIDTH            128u
#define VAYU_VENUS_MAX_WIDTH            3840u
#define VAYU_VENUS_MIN_HEIGHT           128u
/* F45_07_PORTRAIT_HEIGHT_2400 */
#define VAYU_VENUS_MAX_HEIGHT           2400u /* supports portrait 1080x2400 & 540x1200 */
#define VAYU_VENUS_MAX_STRIDE           8192u
#define VAYU_VENUS_MAX_SCANLINES        4320u
#define VAYU_VENUS_MIN_FPS              1u
#define VAYU_VENUS_MAX_FPS              120u
#define VAYU_VENUS_MIN_BITRATE          64000u
#define VAYU_VENUS_MAX_BITRATE          100000000u
#define VAYU_VENUS_MIN_TIMEOUT_MS       50u
#define VAYU_VENUS_DEFAULT_TIMEOUT_MS   1000u
#define VAYU_VENUS_MAX_TIMEOUT_MS       5000u
#define VAYU_VENUS_MAX_FRAME_BYTES      (32u * 1024u * 1024u)

/* Validation result codes (0 = valid; non-zero maps to EINVAL in kernel). */
enum vayu_venus_val_err {
	VAYU_VENUS_VAL_OK = 0,
	VAYU_VENUS_VAL_NULL = 1,
	VAYU_VENUS_VAL_BAD_MAGIC = 2,
	VAYU_VENUS_VAL_BAD_ABI = 3,
	VAYU_VENUS_VAL_BAD_DIR = 4,
	VAYU_VENUS_VAL_BAD_CODEC = 5,
	VAYU_VENUS_VAL_BAD_PIXFMT = 6,
	VAYU_VENUS_VAL_BAD_DIMS = 7,
	VAYU_VENUS_VAL_BAD_STRIDE = 8,
	VAYU_VENUS_VAL_BAD_FPS = 9,
	VAYU_VENUS_VAL_BAD_BITRATE = 10,
	VAYU_VENUS_VAL_BAD_FLAGS = 11,
	VAYU_VENUS_VAL_BAD_SESSION = 12,
	VAYU_VENUS_VAL_BAD_TIMEOUT = 13,
	VAYU_VENUS_VAL_BAD_BUFFER = 14,
	VAYU_VENUS_VAL_OVERFLOW = 15,
	VAYU_VENUS_VAL_UNSUPPORTED = 16
};

/*
 * Device capability snapshot returned by VAYU_VENUS_IOC_GET_CAPS.
 * Size: 128 bytes, naturally aligned, zero implicit padding.
 */
struct vayu_venus_caps {
	uint32_t magic;
	uint32_t abi_version;
	uint32_t state;
	uint32_t codecs;
	uint32_t dirs;
	uint32_t pixfmts;
	uint32_t flags;
	uint32_t max_width;
	uint32_t max_height;
	uint32_t max_sessions;
	uint32_t pool_bytes;
	uint32_t hw_version;
	uint32_t smmu_faults;
	uint32_t active_sessions;
	uint32_t reserved[2];
	char     fw_version[64];
};

/*
 * Session open configuration passed to VAYU_VENUS_IOC_SESSION_OPEN.
 * Size: 64 bytes, naturally aligned, zero implicit padding.
 */
struct vayu_venus_session_cfg {
	uint32_t magic;
	uint32_t abi_version;
	uint32_t session_id;            /* out: assigned non-zero handle */
	uint32_t dir;                   /* in: VAYU_VENUS_DIR_ENC / _DEC */
	uint32_t codec;                 /* in: VAYU_VENUS_CODEC_H264 / _HEVC */
	uint32_t pixfmt;                /* in: VAYU_VENUS_PIXFMT_NV12 */
	uint32_t width;                 /* in: even, [128..max_width] */
	uint32_t height;                /* in: even, [128..max_height] */
	uint32_t stride_y;              /* in: 0 -> width, else >= width even */
	uint32_t stride_uv;             /* in: 0 -> stride_y, else >= width even */
	uint32_t scanlines;             /* in: 0 -> height, else >= height even */
	uint32_t fps;                   /* in: [1..120] */
	uint32_t bitrate;               /* in: ENC [64k..100M], DEC 0 allowed */
	uint32_t keyframe_interval;     /* in: 0 = default */
	uint32_t flags;                 /* in: reserved (must be 0 in v1) */
	uint32_t out_min_buf_bytes;     /* out: firmware's output buffer size */
};

/*
 * Single-frame encode/decode request passed to VAYU_VENUS_IOC_PROCESS_FRAME.
 * Supports Phase-1 validated copyin/copyout (in_ptr/out_ptr) plus Phase-2
 * IOSurfaceID zero-copy slot (iosurface_id).
 * Size: 80 bytes, naturally aligned, zero implicit padding.
 */
struct vayu_venus_frame {
	uint32_t magic;
	uint32_t abi_version;
	uint32_t session_id;            /* in: handle from SESSION_OPEN */
	uint32_t flags;                 /* in/out: VAYU_VENUS_FRAME_* */
	uint64_t pts_us;                /* in/out: presentation timestamp (us) */
	uint64_t in_ptr;                /* in: userland VA (Phase 1 copyin) */
	uint32_t in_bytes;              /* in: input payload bytes */
	uint32_t in_stride_y;           /* in: 0 = session stride_y */
	uint64_t out_ptr;               /* in: userland VA (Phase 1 copyout) */
	uint32_t out_capacity;          /* in: caller output buffer size */
	uint32_t out_bytes;             /* out: bytes written to out_ptr */
	uint32_t iosurface_id;          /* in: Phase-2 IOSurfaceID slot (0 in P1) */
	uint32_t timeout_ms;            /* in: 0 -> 1000, else [50..5000] */
	uint32_t picture_type;          /* out: HFI picture type */
	uint32_t status;                /* out: HFI status/error detail */
	uint32_t out_width;             /* out: actual decoded/encoded width */
	uint32_t out_height;            /* out: actual decoded/encoded height */
};

/*
 * Session control argument for VAYU_VENUS_IOC_SESSION_CLOSE and _FLUSH.
 * Size: 16 bytes.
 */
struct vayu_venus_session_ctl {
	uint32_t magic;
	uint32_t abi_version;
	uint32_t session_id;
	uint32_t flags;
};

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct vayu_venus_caps) == 128u, "vayu_venus_caps ABI size");
_Static_assert(sizeof(struct vayu_venus_session_cfg) == 64u, "vayu_venus_session_cfg ABI size");
_Static_assert(sizeof(struct vayu_venus_frame) == 80u, "vayu_venus_frame ABI size");
_Static_assert(sizeof(struct vayu_venus_session_ctl) == 16u, "vayu_venus_session_ctl ABI size");
#endif

/*
 * XNU <sys/ioccom.h>-compatible ioctl numbers written out explicitly so userland
 * and host tests produce identical command codes without kernel headers.
 *   _IO   = 0x20000000
 *   _IOR  = 0x40000000
 *   _IOW  = 0x80000000
 *   _IOWR = 0xc0000000
 */
#define VAYU_VENUS_IOC_ENC(dir, group, num, len) \
	((uint32_t)(dir) | (((uint32_t)(len) & 0x1fffu) << 16) | \
	 ((uint32_t)(group) << 8) | (uint32_t)(num))

#define VAYU_VENUS_IOC_GET_CAPS \
	VAYU_VENUS_IOC_ENC(0x40000000u, 'V', 1u, sizeof(struct vayu_venus_caps))
#define VAYU_VENUS_IOC_SESSION_OPEN \
	VAYU_VENUS_IOC_ENC(0xc0000000u, 'V', 2u, sizeof(struct vayu_venus_session_cfg))
#define VAYU_VENUS_IOC_SESSION_CLOSE \
	VAYU_VENUS_IOC_ENC(0xc0000000u, 'V', 3u, sizeof(struct vayu_venus_session_ctl))
#define VAYU_VENUS_IOC_PROCESS_FRAME \
	VAYU_VENUS_IOC_ENC(0xc0000000u, 'V', 4u, sizeof(struct vayu_venus_frame))
#define VAYU_VENUS_IOC_FLUSH \
	VAYU_VENUS_IOC_ENC(0xc0000000u, 'V', 5u, sizeof(struct vayu_venus_session_ctl))
#define VAYU_VENUS_IOC_RESET \
	VAYU_VENUS_IOC_ENC(0x20000000u, 'V', 6u, 0u)

/* ---- Pure-C validation helpers (shared by kernel & host tests) -------------------------------- */

static inline bool
vayu_venus_nv12_bytes(uint32_t stride_y, uint32_t stride_uv, uint32_t scanlines,
    uint32_t height, uint64_t *out_bytes)
{
	uint64_t y_bytes, uv_bytes, total;

	if (stride_y == 0 || stride_uv == 0 || scanlines == 0 || height == 0 || (height & 1u) != 0) {
		return false;
	}
	y_bytes = (uint64_t)stride_y * (uint64_t)scanlines;
	uv_bytes = (uint64_t)stride_uv * (uint64_t)(height / 2u);
	if (y_bytes > UINT64_MAX - uv_bytes) {
		return false;
	}
	total = y_bytes + uv_bytes;
	if (total == 0 || total > (uint64_t)VAYU_VENUS_MAX_FRAME_BYTES) {
		return false;
	}
	if (out_bytes != NULL) {
		*out_bytes = total;
	}
	return true;
}

static inline uint32_t
vayu_venus_clamp_timeout_ms(uint32_t timeout_ms)
{
	if (timeout_ms == 0u) {
		return VAYU_VENUS_DEFAULT_TIMEOUT_MS;
	}
	if (timeout_ms < VAYU_VENUS_MIN_TIMEOUT_MS) {
		return VAYU_VENUS_MIN_TIMEOUT_MS;
	}
	if (timeout_ms > VAYU_VENUS_MAX_TIMEOUT_MS) {
		return VAYU_VENUS_MAX_TIMEOUT_MS;
	}
	return timeout_ms;
}

static inline int
vayu_venus_validate_ctl(const struct vayu_venus_session_ctl *ctl, uint32_t active_session)
{
	if (ctl == NULL) {
		return VAYU_VENUS_VAL_NULL;
	}
	if (ctl->magic != VAYU_VENUS_MAGIC) {
		return VAYU_VENUS_VAL_BAD_MAGIC;
	}
	if (ctl->abi_version != VAYU_VENUS_ABI_VER) {
		return VAYU_VENUS_VAL_BAD_ABI;
	}
	if (ctl->flags != 0u) {
		return VAYU_VENUS_VAL_BAD_FLAGS;
	}
	if (ctl->session_id == 0u || (active_session != 0u && ctl->session_id != active_session)) {
		return VAYU_VENUS_VAL_BAD_SESSION;
	}
	return VAYU_VENUS_VAL_OK;
}

static inline int
vayu_venus_validate_cfg(const struct vayu_venus_session_cfg *cfg, uint32_t max_w, uint32_t max_h)
{
	uint32_t eff_stride_y, eff_stride_uv, eff_scanlines;
	uint64_t nv12_sz = 0;

	if (cfg == NULL) {
		return VAYU_VENUS_VAL_NULL;
	}
	if (cfg->magic != VAYU_VENUS_MAGIC) {
		return VAYU_VENUS_VAL_BAD_MAGIC;
	}
	if (cfg->abi_version != VAYU_VENUS_ABI_VER) {
		return VAYU_VENUS_VAL_BAD_ABI;
	}
	if (cfg->dir != VAYU_VENUS_DIR_ENC && cfg->dir != VAYU_VENUS_DIR_DEC) {
		return VAYU_VENUS_VAL_BAD_DIR;
	}
	if (cfg->codec != VAYU_VENUS_CODEC_H264 && cfg->codec != VAYU_VENUS_CODEC_HEVC) {
		return VAYU_VENUS_VAL_BAD_CODEC;
	}
	/* Phase 1 enforces linear NV12; UBWC is rejected explicitly. */
	if (cfg->pixfmt != VAYU_VENUS_PIXFMT_NV12) {
		return VAYU_VENUS_VAL_BAD_PIXFMT;
	}
	if (max_w == 0u || max_w > VAYU_VENUS_MAX_WIDTH) {
		max_w = VAYU_VENUS_MAX_WIDTH;
	}
	if (max_h == 0u || max_h > VAYU_VENUS_MAX_HEIGHT) {
		max_h = VAYU_VENUS_MAX_HEIGHT;
	}
	if (cfg->width < VAYU_VENUS_MIN_WIDTH || cfg->width > max_w || (cfg->width & 1u) != 0u) {
		return VAYU_VENUS_VAL_BAD_DIMS;
	}
	if (cfg->height < VAYU_VENUS_MIN_HEIGHT || cfg->height > max_h || (cfg->height & 1u) != 0u) {
		return VAYU_VENUS_VAL_BAD_DIMS;
	}
	eff_stride_y = cfg->stride_y != 0u ? cfg->stride_y : cfg->width;
	eff_stride_uv = cfg->stride_uv != 0u ? cfg->stride_uv : eff_stride_y;
	eff_scanlines = cfg->scanlines != 0u ? cfg->scanlines : cfg->height;
	if (eff_stride_y < cfg->width || eff_stride_y > VAYU_VENUS_MAX_STRIDE ||
	    (eff_stride_y & 1u) != 0u) {
		return VAYU_VENUS_VAL_BAD_STRIDE;
	}
	if (eff_stride_uv < cfg->width || eff_stride_uv > VAYU_VENUS_MAX_STRIDE ||
	    (eff_stride_uv & 1u) != 0u) {
		return VAYU_VENUS_VAL_BAD_STRIDE;
	}
	if (eff_scanlines < cfg->height || eff_scanlines > VAYU_VENUS_MAX_SCANLINES ||
	    (eff_scanlines & 1u) != 0u) {
		return VAYU_VENUS_VAL_BAD_STRIDE;
	}
	if (cfg->fps < VAYU_VENUS_MIN_FPS || cfg->fps > VAYU_VENUS_MAX_FPS) {
		return VAYU_VENUS_VAL_BAD_FPS;
	}
	if (cfg->dir == VAYU_VENUS_DIR_ENC) {
		if (cfg->bitrate < VAYU_VENUS_MIN_BITRATE || cfg->bitrate > VAYU_VENUS_MAX_BITRATE) {
			return VAYU_VENUS_VAL_BAD_BITRATE;
		}
	} else {
		if (cfg->bitrate > VAYU_VENUS_MAX_BITRATE) {
			return VAYU_VENUS_VAL_BAD_BITRATE;
		}
	}
	if (cfg->flags != 0u) {
		return VAYU_VENUS_VAL_BAD_FLAGS;
	}
	if (!vayu_venus_nv12_bytes(eff_stride_y, eff_stride_uv, eff_scanlines, cfg->height, &nv12_sz)) {
		return VAYU_VENUS_VAL_OVERFLOW;
	}
	return VAYU_VENUS_VAL_OK;
}

static inline int
vayu_venus_validate_frame(const struct vayu_venus_frame *f,
    const struct vayu_venus_session_cfg *cfg, uint32_t max_in_bytes, uint32_t max_out_bytes)
{
	uint32_t eff_stride_y, eff_stride_uv, eff_scanlines;
	uint64_t nv12_sz = 0;
	bool is_eos;

	if (f == NULL || cfg == NULL) {
		return VAYU_VENUS_VAL_NULL;
	}
	if (f->magic != VAYU_VENUS_MAGIC) {
		return VAYU_VENUS_VAL_BAD_MAGIC;
	}
	if (f->abi_version != VAYU_VENUS_ABI_VER) {
		return VAYU_VENUS_VAL_BAD_ABI;
	}
	if (f->session_id == 0u || f->session_id != cfg->session_id) {
		return VAYU_VENUS_VAL_BAD_SESSION;
	}
	if ((f->flags & ~VAYU_VENUS_FRAME_KNOWN_MASK) != 0u) {
		return VAYU_VENUS_VAL_BAD_FLAGS;
	}
	if (f->timeout_ms != 0u &&
	    (f->timeout_ms < VAYU_VENUS_MIN_TIMEOUT_MS || f->timeout_ms > VAYU_VENUS_MAX_TIMEOUT_MS)) {
		return VAYU_VENUS_VAL_BAD_TIMEOUT;
	}
	/* Phase 1 requires copyin/copyout VA; Phase-2 IOSurface-only requests are rejected cleanly. */
	if ((f->flags & VAYU_VENUS_FRAME_IOSURFACE) != 0u && f->in_ptr == 0u) {
		return VAYU_VENUS_VAL_UNSUPPORTED;
	}
	if (max_in_bytes == 0u || max_in_bytes > VAYU_VENUS_MAX_FRAME_BYTES) {
		max_in_bytes = VAYU_VENUS_MAX_FRAME_BYTES;
	}
	if (max_out_bytes == 0u || max_out_bytes > VAYU_VENUS_MAX_FRAME_BYTES) {
		max_out_bytes = VAYU_VENUS_MAX_FRAME_BYTES;
	}
	if (f->in_bytes > max_in_bytes || f->out_capacity == 0u || f->out_capacity > max_out_bytes) {
		return VAYU_VENUS_VAL_BAD_BUFFER;
	}
	if (f->out_ptr == 0u) {
		return VAYU_VENUS_VAL_BAD_BUFFER;
	}
	/* Guard userland VA + length arithmetic against 64-bit wrap-around. */
	if (f->in_bytes > 0u) {
		if (f->in_ptr == 0u) {
			return VAYU_VENUS_VAL_BAD_BUFFER;
		}
		if (f->in_ptr > UINT64_MAX - (uint64_t)f->in_bytes) {
			return VAYU_VENUS_VAL_OVERFLOW;
		}
	}
	if (f->out_ptr > UINT64_MAX - (uint64_t)f->out_capacity) {
		return VAYU_VENUS_VAL_OVERFLOW;
	}

	eff_stride_y = f->in_stride_y != 0u ? f->in_stride_y :
	    (cfg->stride_y != 0u ? cfg->stride_y : cfg->width);
	eff_stride_uv = cfg->stride_uv != 0u ? cfg->stride_uv : eff_stride_y;
	eff_scanlines = cfg->scanlines != 0u ? cfg->scanlines : cfg->height;
	if (eff_stride_y < cfg->width || eff_stride_y > VAYU_VENUS_MAX_STRIDE ||
	    (eff_stride_y & 1u) != 0u) {
		return VAYU_VENUS_VAL_BAD_STRIDE;
	}
	if (!vayu_venus_nv12_bytes(eff_stride_y, eff_stride_uv, eff_scanlines, cfg->height, &nv12_sz)) {
		return VAYU_VENUS_VAL_OVERFLOW;
	}

	is_eos = (f->flags & VAYU_VENUS_FRAME_EOS) != 0u;
	if (cfg->dir == VAYU_VENUS_DIR_ENC) {
		if (!is_eos) {
			if (f->in_ptr == 0u || (uint64_t)f->in_bytes < nv12_sz) {
				return VAYU_VENUS_VAL_BAD_BUFFER;
			}
		}
	} else {
		if (!is_eos && (f->in_ptr == 0u || f->in_bytes == 0u)) {
			return VAYU_VENUS_VAL_BAD_BUFFER;
		}
		if ((uint64_t)f->out_capacity < nv12_sz) {
			return VAYU_VENUS_VAL_BAD_BUFFER;
		}
	}
	return VAYU_VENUS_VAL_OK;
}

/* ---- Pure-C pool bump/reset allocator (shared by kernel & host tests) ------------------------- */

struct vayu_venus_pool {
	uint64_t base_kva;
	uint32_t base_iova;
	uint64_t capacity;
	uint64_t used;
	uint32_t alloc_count;
	uint32_t reset_count;
};

static inline void
vayu_venus_pool_init(struct vayu_venus_pool *p, uint64_t base_kva, uint32_t base_iova,
    uint64_t capacity)
{
	if (p == NULL) {
		return;
	}
	p->base_kva = base_kva;
	p->base_iova = base_iova;
	p->capacity = capacity;
	p->used = 0u;
	p->alloc_count = 0u;
	p->reset_count = 0u;
}

static inline void
vayu_venus_pool_reset(struct vayu_venus_pool *p)
{
	if (p == NULL) {
		return;
	}
	p->used = 0u;
	p->alloc_count = 0u;
	p->reset_count++;
}

static inline bool
vayu_venus_pool_alloc(struct vayu_venus_pool *p, uint32_t bytes, uint32_t alignment,
    uint32_t *out_iova, uint64_t *out_kva)
{
	uint64_t align, at, end;

	if (p == NULL || p->capacity == 0u || bytes == 0u) {
		return false;
	}
	if (alignment < 4096u || (alignment & (alignment - 1u)) != 0u || alignment > 0x100000u) {
		align = 4096u;
	} else {
		align = alignment;
	}
	if (p->used > UINT64_MAX - (align - 1u)) {
		return false;
	}
	at = (p->used + (align - 1u)) & ~(align - 1u);
	if (at > p->capacity || (uint64_t)bytes > p->capacity - at) {
		return false;
	}
	end = at + (uint64_t)bytes;
	/* Ensure 32-bit IOVA arithmetic does not wrap. */
	if (end > UINT32_MAX || (uint64_t)p->base_iova + end > UINT32_MAX) {
		return false;
	}
	if (p->base_kva > UINT64_MAX - end) {
		return false;
	}
	p->used = end;
	p->alloc_count++;
	if (out_iova != NULL) {
		*out_iova = p->base_iova + (uint32_t)at;
	}
	if (out_kva != NULL) {
		*out_kva = p->base_kva + at;
	}
	return true;
}

#endif /* _SYS_VAYU_VENUS_IOCTL_H_ */
