/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * vayu_venus_vt_e2e.h -- Pure C11/C++17 shared end-to-end SM8150 Venus Hardware
 * VideoToolbox, venus_vt_ctl, and vayu_screenrec integration helpers (Round F45-07).
 *
 * Shared directly by:
 *   - venus_vt_ctl.c       (on-device /dev/vayu-venus ES + MP4 smoke test)
 *   - libhakios_venus_vt.m (arm64e -fno-ptrauth-returns VTCompressionSession bridge)
 *   - vayu_screenrec.m     (iOS 27 VideoToolbox HW/SW verification CLI)
 *   - test_f45_07_vt_e2e.c (GCC + Clang ASan/UBSan host end-to-end test suite)
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef VAYU_VENUS_VT_E2E_H
#define VAYU_VENUS_VT_E2E_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "vayu_venus_ioctl.h"
#include "venus_vt_conv.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 1. ABI Layout & Ioctl Command Static Assertions ------------------------------------------ */

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct vayu_venus_caps) == 128u, "caps size mismatch");
_Static_assert(sizeof(struct vayu_venus_session_cfg) == 64u, "session_cfg size mismatch");
_Static_assert(sizeof(struct vayu_venus_frame) == 80u, "frame size mismatch");
_Static_assert(sizeof(struct vayu_venus_session_ctl) == 16u, "session_ctl size mismatch");
_Static_assert(offsetof(struct vayu_venus_frame, pts_us) == 16u, "pts_us 8B aligned");
_Static_assert(offsetof(struct vayu_venus_frame, in_ptr) == 24u, "in_ptr 8B aligned");
_Static_assert(offsetof(struct vayu_venus_frame, out_ptr) == 40u, "out_ptr 8B aligned");
_Static_assert(offsetof(struct vayu_venus_frame, out_height) == 76u, "out_height at end");
_Static_assert(VAYU_VENUS_IOC_GET_CAPS == 0x40805601u, "GET_CAPS ioctl code");
_Static_assert(VAYU_VENUS_IOC_SESSION_OPEN == 0xc0405602u, "SESSION_OPEN ioctl code");
_Static_assert(VAYU_VENUS_IOC_SESSION_CLOSE == 0xc0105603u, "SESSION_CLOSE ioctl code");
_Static_assert(VAYU_VENUS_IOC_PROCESS_FRAME == 0xc0505604u, "PROCESS_FRAME ioctl code");
_Static_assert(VAYU_VENUS_IOC_FLUSH == 0xc0105605u, "FLUSH ioctl code");
_Static_assert(VAYU_VENUS_IOC_RESET == 0x20005606u, "RESET ioctl code");
#endif

/* Portrait-capable SM8150 Phase-1 limits (supports 1920x1080, 1080x1920, 540x1200, 1080x2400). */
#define VAYU_VENUS_E2E_MAX_WIDTH        1920u
#define VAYU_VENUS_E2E_MAX_HEIGHT       2400u
#define VAYU_VENUS_E2E_MAX_PIXELS       (1080ull * 2400ull) /* 2,592,000 px (~3.89 MB NV12) */

/*
 * Check whether (width, height) fits within Phase-1 Venus encoder bounds (including POCO X3 Pro
 * portrait modes 540x1200, 720x1600, 1080x1920, 1080x2400 and landscape 1280x720, 1920x1080).
 */
static inline bool
vayu_venus_e2e_dims_ok(uint32_t width, uint32_t height, uint32_t max_w, uint32_t max_h,
    uint64_t max_pixels)
{
	uint64_t px;
	uint64_t nv12_sz = 0u;

	if (max_w == 0u) {
		max_w = VAYU_VENUS_E2E_MAX_WIDTH;
	}
	if (max_h == 0u) {
		max_h = VAYU_VENUS_E2E_MAX_HEIGHT;
	}
	if (max_pixels == 0u) {
		max_pixels = VAYU_VENUS_E2E_MAX_PIXELS;
	}
	if (width < VAYU_VENUS_MIN_WIDTH || width > max_w || (width & 1u) != 0u) {
		return false;
	}
	if (height < VAYU_VENUS_MIN_HEIGHT || height > max_h || (height & 1u) != 0u) {
		return false;
	}
	px = (uint64_t)width * (uint64_t)height;
	if (px == 0u || px > max_pixels) {
		return false;
	}
	return vayu_venus_nv12_bytes(width, width, height, height, &nv12_sz);
}

/* ---- 2. Strict Registration Gate for libhakios-venus-vt.dylib --------------------------------- */

/*
 * Determine whether libhakios-venus-vt.dylib should advertise Venus HW encoders in
 * VTCopyVideoEncoderList (IsHardwareAccelerated = true).
 *
 * Strictly requires vt_mode >= 2 (vayu_venus_vt=2) AND /dev/vayu-venus probed READY.
 * When vt_mode == 0 or 1 (CLI/direct-C mode), returns false so VideoToolbox stays on
 * VCPHEVC/H264SW with ZERO fake HW entries in VTCopyVideoEncoderList.
 */
static inline bool
vayu_venus_e2e_should_register_hw(uint32_t vt_mode, bool hw_ready, uint32_t caps_codecs,
    uint32_t codec_bit)
{
	return vt_mode >= 2u && hw_ready && (caps_codecs & codec_bit) != 0u;
}

/* ---- 3. Kernel Multi-Buffer FTB Ring Tracker (Zero Double-Ownership) -------------------------- */

#define VAYU_VENUS_E2E_MAX_OUT_BUFS     16u

struct vayu_venus_e2e_ftb_tracker {
	uint32_t count;
	bool     primed;
	bool     owned_by_fw[VAYU_VENUS_E2E_MAX_OUT_BUFS];
	uint32_t fw_queued_count;
};

static inline void
vayu_venus_e2e_ftb_reset(struct vayu_venus_e2e_ftb_tracker *t, uint32_t buf_count)
{
	if (t == NULL) {
		return;
	}
	memset(t, 0, sizeof(*t));
	t->count = buf_count > VAYU_VENUS_E2E_MAX_OUT_BUFS ?
	    VAYU_VENUS_E2E_MAX_OUT_BUFS : buf_count;
}

/* Record that output buffer `idx` was handed to firmware via HFI FILL_BUFFER. */
static inline bool
vayu_venus_e2e_ftb_queue(struct vayu_venus_e2e_ftb_tracker *t, uint32_t idx)
{
	if (t == NULL || idx >= t->count || t->owned_by_fw[idx]) {
		return false; /* prevents double-queuing a buffer already owned by firmware */
	}
	t->owned_by_fw[idx] = true;
	t->fw_queued_count++;
	return true;
}

/* Record that output buffer `idx` returned to host via HFI FILL_BUFFER_DONE. */
static inline bool
vayu_venus_e2e_ftb_complete(struct vayu_venus_e2e_ftb_tracker *t, uint32_t idx)
{
	if (t == NULL || idx >= t->count || !t->owned_by_fw[idx]) {
		return false;
	}
	t->owned_by_fw[idx] = false;
	if (t->fw_queued_count > 0u) {
		t->fw_queued_count--;
	}
	return true;
}

/* ---- 4. Exact CMSampleTimingInfo Planner (Preserves Caller Timescale & Duration) -------------- */

struct vayu_venus_e2e_timing {
	int64_t  pts_val;
	int32_t  pts_scale;
	int64_t  dur_val;
	int32_t  dur_scale;
	uint64_t pts_us;
};

static inline struct vayu_venus_e2e_timing
vayu_venus_e2e_plan_timing(int64_t in_pts_val, int32_t in_pts_scale, bool pts_valid,
    int64_t in_dur_val, int32_t in_dur_scale, bool dur_valid,
    uint64_t frame_index, uint32_t fps)
{
	struct vayu_venus_e2e_timing out;
	uint32_t safe_fps = (fps >= VAYU_VENUS_MIN_FPS && fps <= VAYU_VENUS_MAX_FPS) ? fps : 30u;
	uint64_t fallback_us = frame_index * (1000000ull / (uint64_t)safe_fps);

	if (pts_valid && in_pts_scale > 0 && in_pts_val >= 0) {
		uint64_t v = (uint64_t)in_pts_val;
		uint64_t ts = (uint64_t)in_pts_scale;
		uint64_t sec = v / ts;
		uint64_t rem = v % ts;
		if (sec <= UINT64_MAX / 1000000ull) {
			uint64_t us = sec * 1000000ull;
			uint64_t rem_us = (rem * 1000000ull) / ts;
			out.pts_us = (us <= UINT64_MAX - rem_us) ? (us + rem_us) : fallback_us;
		} else {
			out.pts_us = fallback_us;
		}
		out.pts_val = in_pts_val;
		out.pts_scale = in_pts_scale;
	} else {
		out.pts_us = fallback_us;
		out.pts_val = (int64_t)fallback_us;
		out.pts_scale = 1000000;
	}

	if (dur_valid && in_dur_scale > 0 && in_dur_val > 0) {
		out.dur_val = in_dur_val;
		out.dur_scale = in_dur_scale;
	} else {
		out.dur_val = 1;
		out.dur_scale = (int32_t)safe_fps;
	}
	return out;
}

/* ---- 5. Bounds-Checked 32BGRA -> Linear NV12 Converter (For vayu_screenrec & AVAssetWriter) --- */

static inline uint8_t
vayu_e2e_clamp_u8(int32_t v)
{
	if (v < 0) {
		return 0u;
	}
	if (v > 255) {
		return 255u;
	}
	return (uint8_t)v;
}

/*
 * Convert 32-bit BGRA (B=0, G=1, R=2, A=3) with arbitrary `bgra_stride >= width * 4`
 * into tightly packed linear NV12 (Y plane w*h followed by interleaved UV plane w*(h/2)).
 *
 * Uses exact fixed-point BT.601 integer math:
 *   full_range == false ('420v', video range): Y in [16..235], UV in [16..240]
 *   full_range == true  ('420f', full range):  Y in [0..255],  UV in [0..255]
 */
static inline bool
venus_e2e_bgra_to_nv12(const uint8_t *bgra, uint32_t width, uint32_t height,
    uint32_t bgra_stride, bool full_range,
    uint8_t *nv12_dst, size_t nv12_cap, size_t *out_bytes)
{
	uint64_t need = 0u;
	uint8_t *y_dst;
	uint8_t *uv_dst;

	if (out_bytes != NULL) {
		*out_bytes = 0u;
	}
	if (bgra == NULL || nv12_dst == NULL || width == 0u || height == 0u ||
	    (width & 1u) != 0u || (height & 1u) != 0u) {
		return false;
	}
	if ((uint64_t)width * 4ull > (uint64_t)bgra_stride) {
		return false;
	}
	if (!vayu_venus_nv12_bytes(width, width, height, height, &need) ||
	    need > (uint64_t)nv12_cap) {
		return false;
	}

	y_dst = nv12_dst;
	uv_dst = nv12_dst + (size_t)width * (size_t)height;

	for (uint32_t row = 0u; row < height; row += 2u) {
		const uint8_t *s0 = bgra + (size_t)row * (size_t)bgra_stride;
		const uint8_t *s1 = bgra + (size_t)(row + 1u) * (size_t)bgra_stride;
		uint8_t *y0 = y_dst + (size_t)row * (size_t)width;
		uint8_t *y1 = y_dst + (size_t)(row + 1u) * (size_t)width;
		uint8_t *uv = uv_dst + (size_t)(row / 2u) * (size_t)width;

		for (uint32_t col = 0u; col < width; col += 2u) {
			const uint8_t *p00 = s0 + (size_t)col * 4u;
			const uint8_t *p01 = p00 + 4u;
			const uint8_t *p10 = s1 + (size_t)col * 4u;
			const uint8_t *p11 = p10 + 4u;

			int32_t b00 = p00[0], g00 = p00[1], r00 = p00[2];
			int32_t b01 = p01[0], g01 = p01[1], r01 = p01[2];
			int32_t b10 = p10[0], g10 = p10[1], r10 = p10[2];
			int32_t b11 = p11[0], g11 = p11[1], r11 = p11[2];

			int32_t r_avg = (r00 + r01 + r10 + r11 + 2) >> 2;
			int32_t g_avg = (g00 + g01 + g10 + g11 + 2) >> 2;
			int32_t b_avg = (b00 + b01 + b10 + b11 + 2) >> 2;

			if (full_range) {
				y0[col + 0u] = vayu_e2e_clamp_u8((77 * r00 + 150 * g00 + 29 * b00 + 128) >> 8);
				y0[col + 1u] = vayu_e2e_clamp_u8((77 * r01 + 150 * g01 + 29 * b01 + 128) >> 8);
				y1[col + 0u] = vayu_e2e_clamp_u8((77 * r10 + 150 * g10 + 29 * b10 + 128) >> 8);
				y1[col + 1u] = vayu_e2e_clamp_u8((77 * r11 + 150 * g11 + 29 * b11 + 128) >> 8);

				uv[col + 0u] = vayu_e2e_clamp_u8(((-43 * r_avg - 85 * g_avg + 128 * b_avg + 128) >> 8) + 128);
				uv[col + 1u] = vayu_e2e_clamp_u8(((128 * r_avg - 107 * g_avg - 21 * b_avg + 128) >> 8) + 128);
			} else {
				y0[col + 0u] = vayu_e2e_clamp_u8(((66 * r00 + 129 * g00 + 25 * b00 + 128) >> 8) + 16);
				y0[col + 1u] = vayu_e2e_clamp_u8(((66 * r01 + 129 * g01 + 25 * b01 + 128) >> 8) + 16);
				y1[col + 0u] = vayu_e2e_clamp_u8(((66 * r10 + 129 * g10 + 25 * b10 + 128) >> 8) + 16);
				y1[col + 1u] = vayu_e2e_clamp_u8(((66 * r11 + 129 * g11 + 25 * b11 + 128) >> 8) + 16);

				uv[col + 0u] = vayu_e2e_clamp_u8(((-38 * r_avg - 74 * g_avg + 112 * b_avg + 128) >> 8) + 128);
				uv[col + 1u] = vayu_e2e_clamp_u8(((112 * r_avg - 94 * g_avg - 18 * b_avg + 128) >> 8) + 128);
			}
		}
	}

	if (out_bytes != NULL) {
		*out_bytes = (size_t)need;
	}
	return true;
}

/* ---- 6. VCL-Only Annex-B -> AVCC/HVCC Converter (ISO/IEC 14496-15 'avc1'/'hvc1') -------------- */

struct venus_e2e_sample_stats {
	uint32_t total_nals;
	uint32_t ps_nals;       /* VPS / SPS / PPS / AUD stripped from sample payload */
	uint32_t vcl_nals;      /* picture slice NALs written into AVCC/HVCC sample */
	bool     has_idr;       /* true if IDR / IRAP slice present */
	bool     has_csd;       /* true if any parameter set present */
};

static inline size_t
vayu_e2e_find_sc3(const uint8_t *in, size_t in_len, size_t from)
{
	if (in == NULL || from >= in_len || in_len - from < 3u) {
		return in_len;
	}
	for (size_t i = from; i + 3u <= in_len; i++) {
		if (in[i] == 0x00u && in[i + 1u] == 0x00u && in[i + 2u] == 0x01u) {
			return i;
		}
	}
	return in_len;
}

static inline bool
vayu_e2e_next_nal(const uint8_t *in, size_t in_len, size_t *cursor,
    size_t *nal_off, size_t *nal_len)
{
	while (*cursor < in_len) {
		size_t sc = vayu_e2e_find_sc3(in, in_len, *cursor);
		size_t start, next_sc, end;

		if (sc >= in_len || sc + 3u > in_len) {
			*cursor = in_len;
			return false;
		}
		start = sc + 3u;
		if (start >= in_len) {
			*cursor = in_len;
			return false;
		}
		next_sc = vayu_e2e_find_sc3(in, in_len, start);
		end = next_sc;
		while (end > start && in[end - 1u] == 0x00u) {
			end--;
		}
		*cursor = next_sc;
		if (end > start) {
			*nal_off = start;
			*nal_len = end - start;
			return true;
		}
	}
	return false;
}

/*
 * Convert Annex-B access unit to ISO/IEC 14496-15 4-byte BE length-prefixed 'avc1'/'hvc1'
 * sample payload, stripping out-of-band parameter sets (H.264 SPS/PPS/AUD; HEVC VPS/SPS/PPS/AUD)
 * that live inside avcC/hvcC (CMVideoFormatDescription).
 *
 * If the input contains ONLY parameter sets (CSD-only packet), returns VENUS_CONV_OK with
 * *out_len == 0 and stats->vcl_nals == 0, stats->has_csd == true so callers can cache
 * CMVideoFormatDescription / hvcC / avcC without emitting an invalid empty sample!
 */
static inline int
venus_e2e_annexb_to_avcc_vcl(const uint8_t *in, size_t in_len, uint32_t codec_ioctl,
    uint8_t *out, size_t out_cap, size_t *out_len, struct venus_e2e_sample_stats *stats)
{
	size_t cursor = 0u, written = 0u, nal_off = 0u, nal_len = 0u;
	struct venus_e2e_sample_stats st;

	memset(&st, 0, sizeof(st));
	if (out_len != NULL) {
		*out_len = 0u;
	}
	if (stats != NULL) {
		*stats = st;
	}
	if ((in == NULL && in_len > 0u) ||
	    (codec_ioctl != VAYU_VENUS_CODEC_H264 && codec_ioctl != VAYU_VENUS_CODEC_HEVC)) {
		return VENUS_CONV_ERR_INVAL;
	}
	if (in_len < 4u) {
		return VENUS_CONV_ERR_NO_NALS;
	}

	while (vayu_e2e_next_nal(in, in_len, &cursor, &nal_off, &nal_len)) {
		uint8_t b0 = in[nal_off];
		bool is_ps_or_aud = false;

		if ((b0 & 0x80u) != 0u) {
			continue; /* forbidden_zero_bit violated */
		}
		if (codec_ioctl == VAYU_VENUS_CODEC_HEVC) {
			if (nal_len < 2u) {
				continue;
			}
			uint8_t nt = (uint8_t)((b0 >> 1) & 0x3fu);
			st.total_nals++;
			if (nt == VENUS_HEVC_NAL_VPS || nt == VENUS_HEVC_NAL_SPS ||
			    nt == VENUS_HEVC_NAL_PPS) {
				st.has_csd = true;
				is_ps_or_aud = true;
			} else if (nt == VENUS_HEVC_NAL_AUD) {
				is_ps_or_aud = true;
			} else if (nt == VENUS_HEVC_NAL_IDR_W_RADL ||
			           nt == VENUS_HEVC_NAL_IDR_N_LP ||
			           nt == VENUS_HEVC_NAL_CRA_NUT) {
				st.has_idr = true;
			}
		} else {
			uint8_t nt = (uint8_t)(b0 & 0x1fu);
			st.total_nals++;
			if (nt == VENUS_H264_NAL_SPS || nt == VENUS_H264_NAL_PPS) {
				st.has_csd = true;
				is_ps_or_aud = true;
			} else if (nt == VENUS_H264_NAL_AUD) {
				is_ps_or_aud = true;
			} else if (nt == VENUS_H264_NAL_IDR) {
				st.has_idr = true;
			}
		}

		if (is_ps_or_aud) {
			st.ps_nals++;
			continue;
		}

		if (nal_len > UINT32_MAX || written > SIZE_MAX - 4u ||
		    written + 4u > SIZE_MAX - nal_len) {
			return VENUS_CONV_ERR_OVERFLOW;
		}
		size_t need = written + 4u + nal_len;
		if (out != NULL) {
			uint32_t len32 = (uint32_t)nal_len;
			if (need > out_cap) {
				return VENUS_CONV_ERR_NOBUF;
			}
			out[written + 0u] = (uint8_t)((len32 >> 24) & 0xffu);
			out[written + 1u] = (uint8_t)((len32 >> 16) & 0xffu);
			out[written + 2u] = (uint8_t)((len32 >> 8) & 0xffu);
			out[written + 3u] = (uint8_t)(len32 & 0xffu);
			memcpy(out + written + 4u, in + nal_off, nal_len);
		}
		written = need;
		st.vcl_nals++;
	}

	if (st.total_nals == 0u) {
		return VENUS_CONV_ERR_NO_NALS;
	}
	if (out_len != NULL) {
		*out_len = written;
	}
	if (stats != NULL) {
		*stats = st;
	}
	return VENUS_CONV_OK;
}

/* ---- 7. ISO/IEC 14496-15 avcC & hvcC Configuration Record Builders ---------------------------- */

/*
 * Build ISO/IEC 14496-15 AVCDecoderConfigurationRecord (avcC payload) from raw
 * H.264 SPS (NAL type 7) and PPS (NAL type 8) bytes (start codes already stripped).
 */
static inline int
venus_e2e_build_avcc_config(const uint8_t *sps, size_t sps_len,
    const uint8_t *pps, size_t pps_len,
    uint8_t *out, size_t out_cap, size_t *out_len)
{
	size_t need;
	uint8_t profile_idc, compat, level_idc;

	if (out_len != NULL) {
		*out_len = 0u;
	}
	if (sps == NULL || pps == NULL || sps_len < 4u || pps_len < 1u ||
	    sps_len > 65535u || pps_len > 65535u) {
		return VENUS_CONV_ERR_INVAL;
	}
	need = 11u + sps_len + pps_len;
	if (out_len != NULL) {
		*out_len = need;
	}
	if (out == NULL) {
		return VENUS_CONV_OK;
	}
	if (need > out_cap) {
		return VENUS_CONV_ERR_NOBUF;
	}

	profile_idc = sps[1];
	compat = sps[2];
	level_idc = sps[3];

	size_t p = 0u;
	out[p++] = 1u;                                  /* configurationVersion */
	out[p++] = profile_idc;                         /* AVCProfileIndication */
	out[p++] = compat;                              /* profile_compatibility */
	out[p++] = level_idc;                           /* AVCLevelIndication */
	out[p++] = 0xffu;                               /* 6b reserved(1) + 2b lengthSizeMinusOne(3) */
	out[p++] = 0xe1u;                               /* 3b reserved(1) + 5b numOfSPS(1) */
	out[p++] = (uint8_t)((sps_len >> 8) & 0xffu);
	out[p++] = (uint8_t)(sps_len & 0xffu);
	memcpy(out + p, sps, sps_len);
	p += sps_len;
	out[p++] = 1u;                                  /* numOfPPS */
	out[p++] = (uint8_t)((pps_len >> 8) & 0xffu);
	out[p++] = (uint8_t)(pps_len & 0xffu);
	memcpy(out + p, pps, pps_len);
	return VENUS_CONV_OK;
}

/*
 * Build ISO/IEC 14496-15 HEVCDecoderConfigurationRecord (hvcC payload) from raw
 * HEVC VPS (32), SPS (33), and PPS (34) bytes (start codes already stripped).
 * Extracts profile_tier_level from SPS RBSP when present (falls back to Main L5.1).
 */
static inline int
venus_e2e_build_hvcc_config(const uint8_t *vps, size_t vps_len,
    const uint8_t *sps, size_t sps_len,
    const uint8_t *pps, size_t pps_len,
    uint8_t *out, size_t out_cap, size_t *out_len)
{
	size_t need;
	uint8_t ptl[12];
	uint8_t rbsp[64];
	size_t rbsp_len = 0u;

	if (out_len != NULL) {
		*out_len = 0u;
	}
	if (vps == NULL || sps == NULL || pps == NULL ||
	    vps_len < 2u || sps_len < 2u || pps_len < 2u ||
	    vps_len > 65535u || sps_len > 65535u || pps_len > 65535u) {
		return VENUS_CONV_ERR_INVAL;
	}
	/* 23-byte fixed header + 3 arrays * (3B array hdr + 2B nal len) + vps + sps + pps */
	need = 23u + 15u + vps_len + sps_len + pps_len;
	if (out_len != NULL) {
		*out_len = need;
	}
	if (out == NULL) {
		return VENUS_CONV_OK;
	}
	if (need > out_cap) {
		return VENUS_CONV_ERR_NOBUF;
	}

	/* Default Main profile, tier 0, level 5.1 (153) */
	memset(ptl, 0, sizeof(ptl));
	ptl[0] = 0x01u;         /* general_profile_space=0, tier=0, profile_idc=1 (Main) */
	ptl[1] = 0x60u;         /* general_profile_compatibility_flags */
	ptl[5] = 0xb0u;         /* general_constraint_indicator_flags (progressive, non-interlaced) */
	ptl[11] = 153u;         /* general_level_idc = 5.1 * 30 = 153 */

	/* Extract exact 12-byte profile_tier_level from SPS RBSP if long enough:
	 *   bytes 0..1: HEVC NAL header (2B)
	 *   byte 2:     sps_video_parameter_set_id(4) | sps_max_sub_layers_minus1(3) | sps_temporal_id_nesting(1)
	 *   bytes 3..14: general profile_tier_level (12 bytes) */
	{
		size_t scan_n = sps_len < 48u ? sps_len : 48u;
		if (venus_conv_strip_epb(sps, scan_n, rbsp, sizeof(rbsp), &rbsp_len) == VENUS_CONV_OK &&
		    rbsp_len >= 15u) {
			memcpy(ptl, rbsp + 3u, 12u);
		}
	}

	size_t p = 0u;
	out[p++] = 1u;                                  /* configurationVersion */
	memcpy(out + p, ptl, 12u);                      /* general_profile_tier_level (12B) */
	p += 12u;
	out[p++] = 0xf0u;                               /* reserved(1111) + min_spatial_seg_idc hi */
	out[p++] = 0x00u;                               /* min_spatial_seg_idc lo */
	out[p++] = 0xfcu;                               /* reserved(111111) + parallelismType(0) */
	out[p++] = 0xfdu;                               /* reserved(111111) + chromaFormat(1 = 4:2:0) */
	out[p++] = 0xf8u;                               /* reserved(11111) + bitDepthLumaMinus8(0) */
	out[p++] = 0xf8u;                               /* reserved(11111) + bitDepthChromaMinus8(0) */
	out[p++] = 0x00u;                               /* avgFrameRate hi */
	out[p++] = 0x00u;                               /* avgFrameRate lo */
	out[p++] = 0x0fu;                               /* constFR=0, numTempLayers=1, tempIdNested=1, lenSizeMinus1=3 */
	out[p++] = 3u;                                  /* numOfArrays = 3 (VPS, SPS, PPS) */

	/* Array 0: VPS (32) */
	out[p++] = (uint8_t)(0x80u | VENUS_HEVC_NAL_VPS);
	out[p++] = 0x00u;
	out[p++] = 0x01u;
	out[p++] = (uint8_t)((vps_len >> 8) & 0xffu);
	out[p++] = (uint8_t)(vps_len & 0xffu);
	memcpy(out + p, vps, vps_len);
	p += vps_len;

	/* Array 1: SPS (33) */
	out[p++] = (uint8_t)(0x80u | VENUS_HEVC_NAL_SPS);
	out[p++] = 0x00u;
	out[p++] = 0x01u;
	out[p++] = (uint8_t)((sps_len >> 8) & 0xffu);
	out[p++] = (uint8_t)(sps_len & 0xffu);
	memcpy(out + p, sps, sps_len);
	p += sps_len;

	/* Array 2: PPS (34) */
	out[p++] = (uint8_t)(0x80u | VENUS_HEVC_NAL_PPS);
	out[p++] = 0x00u;
	out[p++] = 0x01u;
	out[p++] = (uint8_t)((pps_len >> 8) & 0xffu);
	out[p++] = (uint8_t)(pps_len & 0xffu);
	memcpy(out + p, pps, pps_len);
	return VENUS_CONV_OK;
}

#ifdef __cplusplus
}
#endif

#endif /* VAYU_VENUS_VT_E2E_H */
