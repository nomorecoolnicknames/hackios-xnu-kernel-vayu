/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * F47-01: Pure freestanding C11 SM8150 Venus VPU5 (0x5010002f, firmware
 * "14:VIDEO.IR.1.2-00065-PROD-4") Frame 0+ Hardware Encode Logic:
 *   - HFI_BUFFER_COMMON_INTERNAL_RECON (0x9) policy & opt-in SET_BUFFERS builder
 *   - Exact 64B uncompressed ETB & 44B FTB wire-format builders & validators
 *   - Missing vayu-r-oss encoder properties:
 *       * HFI_PROPERTY_CONFIG_VIDEOCORES_USAGE (0x00002002)
 *       * HFI_PROPERTY_CONFIG_OPERATING_RATE   (0x00002003)
 *       * HFI_PROPERTY_PARAM_VENC_LOW_LATENCY  (0x02005022)
 *       * HFI_PROPERTY_CONFIG_VENC_PERF_MODE   (0x0200600e)
 *       * HFI_PROPERTY_PARAM_VPE_ROTATION      (0x03007001)
 *   - Any-order EBD + FBD frame tracker, input slot cycling, multi-FTB priming
 *   - HFI_MSG_SYS_DEBUG (0x00020004) debug-queue parser & timeout root-cause classifier
 *   - Single-variable boot-arg configuration resolver
 *
 * Ground truth verified line-by-line against official Xiaomi POCO X3 Pro
 * (vayu) kernel source:
 *   MiCode/Xiaomi_Kernel_OpenSource@vayu-r-oss:
 *     - drivers/media/platform/msm/vidc/vidc_hfi_helper.h
 *     - drivers/media/platform/msm/vidc/vidc_hfi.h
 *     - drivers/media/platform/msm/vidc/vidc_hfi_io.h
 *     - drivers/media/platform/msm/vidc/hfi_packetization.c
 *     - drivers/media/platform/msm/vidc/hfi_response_handler.c
 *     - drivers/media/platform/msm/vidc/venus_hfi.c
 *     - drivers/media/platform/msm/vidc/msm_vidc.c
 *     - drivers/media/platform/msm/vidc/msm_vidc_common.c
 *     - drivers/media/platform/msm/vidc/msm_vidc_clocks.c
 *     - drivers/media/platform/msm/vidc/msm_venc.c
 *
 * Strictly freestanding C11: includes ONLY <stdbool.h>, <stddef.h>, <stdint.h>.
 * Zero libc calls, zero floating point, zero kernel-only headers.
 * Shared verbatim by XNU-12377 (vayu-shared), XNU-8796 (i16-f12 / mac-f12),
 * and host ASan+UBSan unit test suite (test_f47_01.c).
 */
#ifndef _SYS_VAYU_VENUS_F47_RECON_LOGIC_H_
#define _SYS_VAYU_VENUS_F47_RECON_LOGIC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- SM8150 VPU5 HFI Constants (vayu-r-oss vidc_hfi_helper.h & vidc_hfi.h) -------------------- */

#define VAYU_HFI_F47_CMD_SESSION_SET_PROPERTY       0x00011001u
#define VAYU_HFI_F47_CMD_SESSION_SET_BUFFERS        0x00011002u
#define VAYU_HFI_F47_CMD_SESSION_EMPTY_BUFFER       0x00211004u
#define VAYU_HFI_F47_CMD_SESSION_FILL_BUFFER        0x00211005u

#define VAYU_HFI_F47_MSG_SYS_DEBUG                  0x00020004u /* HFI_MSG_SYS_COMMON_START + 0x4 */
#define VAYU_HFI_F47_MSG_SYS_COV                    0x00020009u /* HFI_MSG_SYS_COMMON_START + 0x9 */
#define VAYU_HFI_F47_MSG_EVENT_NOTIFY               0x00021001u
#define VAYU_HFI_F47_MSG_SESSION_EBD                0x00221007u
#define VAYU_HFI_F47_MSG_SESSION_FBD                0x00221008u

/* Buffer types (vidc_hfi_helper.h:163-174). */
#define VAYU_HFI_F47_BUF_INPUT                      0x00000001u
#define VAYU_HFI_F47_BUF_OUTPUT                     0x00000002u
#define VAYU_HFI_F47_BUF_OUTPUT2                    0x00000003u
#define VAYU_HFI_F47_BUF_INTERNAL_PERSIST           0x00000004u
#define VAYU_HFI_F47_BUF_INTERNAL_PERSIST_1         0x00000005u
#define VAYU_HFI_F47_BUF_INTERNAL_SCRATCH           0x00000006u
#define VAYU_HFI_F47_BUF_INTERNAL_SCRATCH_1         0x00000007u
#define VAYU_HFI_F47_BUF_INTERNAL_SCRATCH_2         0x00000008u
#define VAYU_HFI_F47_BUF_INTERNAL_RECON             0x00000009u /* HFI_BUFFER_COMMON_INTERNAL_RECON */

/* VPU5 Encoder / VPE / Core Properties (vidc_hfi_helper.h). */
#define VAYU_HFI_F47_PROP_PARAM_WORK_MODE           0x00001015u
#define VAYU_HFI_F47_PROP_PARAM_WORK_ROUTE          0x00001017u
#define VAYU_HFI_F47_PROP_CONFIG_VIDEOCORES_USAGE   0x00002002u /* vidc_hfi_helper.h:253 */
#define VAYU_HFI_F47_PROP_CONFIG_OPERATING_RATE     0x00002003u /* vidc_hfi_helper.h:255 */
#define VAYU_HFI_F47_PROP_PARAM_VENC_LOW_LATENCY    0x02005022u /* vidc_hfi_helper.h:315 */
#define VAYU_HFI_F47_PROP_CONFIG_VENC_PERF_MODE     0x0200600eu /* vidc_hfi_helper.h:366 */
#define VAYU_HFI_F47_PROP_PARAM_VPE_ROTATION        0x03007001u /* vidc_hfi_helper.h:383 */

/* Property values (vidc_hfi_helper.h & vidc_hfi_api.h). */
#define VAYU_HFI_F47_CORE_ID_1                      0x00000001u /* VIDC_CORE_ID_1 */
#define VAYU_HFI_F47_CORE_ID_2                      0x00000002u /* VIDC_CORE_ID_2 */
#define VAYU_HFI_F47_CORE_ID_3                      0x00000003u /* VIDC_CORE_ID_3 */
#define VAYU_HFI_F47_PERFMODE_MAX_QUALITY           0x00000001u /* HFI_VENC_PERFMODE_MAX_QUALITY */
#define VAYU_HFI_F47_PERFMODE_POWER_SAVE            0x00000002u /* HFI_VENC_PERFMODE_POWER_SAVE */
#define VAYU_HFI_F47_ROTATE_NONE                    0x00000001u /* HFI_ROTATE_NONE */
#define VAYU_HFI_F47_ROTATE_90                      0x00000002u /* HFI_ROTATE_90 */
#define VAYU_HFI_F47_ROTATE_180                     0x00000003u /* HFI_ROTATE_180 */
#define VAYU_HFI_F47_ROTATE_270                     0x00000004u /* HFI_ROTATE_270 */
#define VAYU_HFI_F47_FLIP_NONE                      0x00000001u /* HFI_FLIP_NONE */
#define VAYU_HFI_F47_WORK_MODE_1                    0x00000001u /* single-stage low-latency */
#define VAYU_HFI_F47_WORK_MODE_2                    0x00000002u /* 2-stage pipelined */
#define VAYU_HFI_F47_WORK_ROUTE_1                   0x00000001u
#define VAYU_HFI_F47_WORK_ROUTE_2                   0x00000002u

/* SM8150 VPU5 Hardware Diagnostic Register Offsets (vidc_hfi_io.h:169-185). */
#define VAYU_HFI_F47_VCODEC0_NOC_BASE               0x00004000u
#define VAYU_HFI_F47_CVP_NOC_BASE                   0x0000c000u
#define VAYU_HFI_F47_NOC_ERRVLD_LOW                 0x00000510u
#define VAYU_HFI_F47_NOC_ERRLOG0_LOW                0x00000520u
#define VAYU_HFI_F47_NOC_ERRLOG0_HIGH               0x00000524u
#define VAYU_HFI_F47_NOC_ERRLOG1_LOW                0x00000528u
#define VAYU_HFI_F47_NOC_ERRLOG1_HIGH               0x0000052cu
#define VAYU_HFI_F47_NOC_ERRLOG2_LOW                0x00000530u
#define VAYU_HFI_F47_NOC_ERRLOG2_HIGH               0x00000534u
#define VAYU_HFI_F47_NOC_ERRLOG3_LOW                0x00000538u
#define VAYU_HFI_F47_NOC_ERRLOG3_HIGH               0x0000053cu

/* HFI_CTRL_STATUS (CPU_CS_SCIACMDARG0) bits (vidc_hfi_io.h:40-48). */
#define VAYU_HFI_F47_CTRL_INIT_STATUS               0x00000001u
#define VAYU_HFI_F47_CTRL_ERROR_MASK                0x000000feu
#define VAYU_HFI_F47_CTRL_PC_READY                  0x00000100u
#define VAYU_HFI_F47_CTRL_IDLE_MSG                  0x40000000u

/* Limits. */
#define VAYU_HFI_F47_INTERNAL_TYPES_MAX             6u
#define VAYU_HFI_F47_PORT_SLOTS_MAX                 8u
#define VAYU_HFI_F47_ETB_UNCOMP_BYTES               64u
#define VAYU_HFI_F47_ETB_UNCOMP_WORDS               16u
#define VAYU_HFI_F47_FTB_BYTES                      44u
#define VAYU_HFI_F47_FTB_WORDS                      11u
#define VAYU_HFI_F47_SETBUF_1_BYTES                 36u
#define VAYU_HFI_F47_SETBUF_1_WORDS                 9u

/* ---- Single-Variable Boot-Arg Configuration Resolver ------------------------------------------ */

struct vayu_venus_f47_cfg {
	bool     umbrella;         /* vayu_venus_f47=1 */
	bool     mvs0_sw;          /* vayu_venus_mvs0_sw=1: keep mvs0 GDSC SW-ON, skip HW_CONTROL/MMCC=1 */
	bool     core_usage;       /* vayu_venus_core_usage=1: send VIDEOCORES_USAGE+PERF_MODE+OP_RATE+VPE_ROT */
	uint32_t work_mode;        /* 1 (1-stage low-latency) or 2 (2-stage pipeline) */
	uint32_t work_route;       /* 1 or 2 */
	bool     low_latency;      /* true when work_mode == 1 (vayu_msm_vidc_clocks.c:1432) */
	uint32_t out_ftb_min;      /* minimum output buffers to allocate & prime (2..8) */
	bool     recon_setbuf;     /* vayu_venus_recon_setbuf=1: opt-in A/B SET_BUFFERS(type 9) (default 0!) */
};

struct vayu_venus_f47_raw_args {
	uint32_t f47_umbrella;
	bool     has_mvs0_sw;
	uint32_t mvs0_sw;
	bool     has_core_usage;
	uint32_t core_usage;
	bool     has_work_mode;
	uint32_t work_mode;
	bool     has_work_route;
	uint32_t work_route;
	bool     has_out_ftb_min;
	uint32_t out_ftb_min;
	bool     has_recon_setbuf;
	uint32_t recon_setbuf;
};

/*
 * Resolve F47 boot-args with strict single-variable override semantics:
 *   - Default (all args 0/absent): preserves F46-08 HW/HFI behavior (work_mode=2,
 *     work_route=2, out_ftb_min=2, mvs0_sw=false, core_usage=false, recon_setbuf=false).
 *   - vayu_venus_f47=1: activates the proven vayu-r-oss Frame 0+ fix bundle:
 *     mvs0_sw=true, core_usage=true, work_mode=1 (+ low_latency=true),
 *     work_route=2, out_ftb_min=4, recon_setbuf=false (per vayu-r-oss!).
 *   - Any explicit per-feature boot-arg overrides the umbrella for A/B bisection.
 */
static inline void
vayu_venus_f47_resolve_cfg(const struct vayu_venus_f47_raw_args *raw,
    struct vayu_venus_f47_cfg *out)
{
	bool umb;
	uint32_t wm, wr, out_min;

	if (out == NULL) {
		return;
	}
	umb = (raw != NULL && raw->f47_umbrella != 0u);
	out->umbrella = umb;
	out->mvs0_sw = (raw != NULL && raw->has_mvs0_sw) ? (raw->mvs0_sw != 0u) : umb;
	out->core_usage = (raw != NULL && raw->has_core_usage) ? (raw->core_usage != 0u) : umb;
	out->recon_setbuf = (raw != NULL && raw->has_recon_setbuf) ? (raw->recon_setbuf != 0u) : false;

	wm = umb ? VAYU_HFI_F47_WORK_MODE_1 : VAYU_HFI_F47_WORK_MODE_2;
	if (raw != NULL && raw->has_work_mode) {
		if (raw->work_mode == VAYU_HFI_F47_WORK_MODE_1 ||
		    raw->work_mode == VAYU_HFI_F47_WORK_MODE_2) {
			wm = raw->work_mode;
		}
	}
	out->work_mode = wm;
	out->low_latency = (wm == VAYU_HFI_F47_WORK_MODE_1);

	wr = VAYU_HFI_F47_WORK_ROUTE_2;
	if (raw != NULL && raw->has_work_route) {
		if (raw->work_route == VAYU_HFI_F47_WORK_ROUTE_1 ||
		    raw->work_route == VAYU_HFI_F47_WORK_ROUTE_2) {
			wr = raw->work_route;
		}
	}
	out->work_route = wr;

	out_min = umb ? 4u : 2u;
	if (raw != NULL && raw->has_out_ftb_min) {
		if (raw->out_ftb_min >= 2u && raw->out_ftb_min <= VAYU_HFI_F47_PORT_SLOTS_MAX) {
			out_min = raw->out_ftb_min;
		}
	}
	out->out_ftb_min = out_min;
}

/* ---- HFI_BUFFER_COMMON_INTERNAL_RECON (0x9) Policy & SET_BUFFERS Builder ---------------------- */

/*
 * Ground truth verified in vayu-r-oss:
 *   - vidc_hfi_helper.h:171 defines HFI_BUFFER_COMMON_INTERNAL_RECON = 0x9.
 *   - hfi_response_handler.c:1409 parses type 9 from BUFFER_REQUIREMENTS.
 *   - hfi_packetization.c:472-517 get_hfi_buffer() does NOT include HAL_BUFFER_INTERNAL_RECON.
 *   - msm_vidc_common.c:5182-5229 msm_comm_set_recon_buffers() ONLY allocates host-side
 *     struct recon_buf bookkeeping nodes for EBD UBWC CR stats (NEVER DMA, NEVER SET_BUFFERS).
 *   - Mainline Linux venus/helpers.c:324-330 intbuf_types_4xx[] ONLY passes types {6,7,8,4,5}.
 *
 * Therefore:
 *   - Types {4, 5, 6, 7, 8} ALWAYS use SET_BUFFERS when size > 0.
 *   - Type 9 (INTERNAL_RECON) is SKIPPED for SET_BUFFERS by default (matching vayu-r-oss),
 *     and ONLY sent via SET_BUFFERS when opt-in allow_recon_setbuf == true for A/B testing!
 */
static inline bool
vayu_hfi_f47_is_internal_dma_type(uint32_t buf_type, bool allow_recon_setbuf)
{
	switch (buf_type) {
	case VAYU_HFI_F47_BUF_INTERNAL_PERSIST:
	case VAYU_HFI_F47_BUF_INTERNAL_PERSIST_1:
	case VAYU_HFI_F47_BUF_INTERNAL_SCRATCH:
	case VAYU_HFI_F47_BUF_INTERNAL_SCRATCH_1:
	case VAYU_HFI_F47_BUF_INTERNAL_SCRATCH_2:
		return true;
	case VAYU_HFI_F47_BUF_INTERNAL_RECON:
		return allow_recon_setbuf;
	default:
		return false;
	}
}

static inline uint32_t
vayu_hfi_f47_plan_internal_count(uint32_t buf_type, uint32_t req_size,
    uint32_t count_min, uint32_t count_actual, uint32_t max_count,
    bool allow_recon_setbuf)
{
	uint32_t c;

	if (req_size == 0u || max_count == 0u) {
		return 0u;
	}
	if (!vayu_hfi_f47_is_internal_dma_type(buf_type, allow_recon_setbuf)) {
		return 0u;
	}
	c = count_actual;
	if (count_min > c) {
		c = count_min;
	}
	if (c == 0u) {
		c = 1u;
	}
	if (c > max_count) {
		c = max_count;
	}
	return c;
}

/*
 * Exact 36-byte (9-word) HFI_CMD_SESSION_SET_BUFFERS packet for one internal buffer
 * (hfi_packetization.c:658-705). Permits types {4,5,6,7,8} unconditionally and type 9
 * (RECON) strictly when allow_recon_setbuf == true. Always rejects INPUT/OUTPUT/OUTPUT2.
 */
static inline uint32_t
vayu_hfi_f47_build_set_internal_buffer(uint32_t *packet, uint32_t words,
    uint32_t session, uint32_t buf_type, uint32_t buf_size, uint32_t device_addr,
    bool allow_recon_setbuf)
{
	if (packet == NULL || words < VAYU_HFI_F47_SETBUF_1_WORDS ||
	    session == 0u || buf_size == 0u || device_addr == 0u) {
		return 0u;
	}
	if (!vayu_hfi_f47_is_internal_dma_type(buf_type, allow_recon_setbuf)) {
		return 0u;
	}
	packet[0] = VAYU_HFI_F47_SETBUF_1_BYTES;
	packet[1] = VAYU_HFI_F47_CMD_SESSION_SET_BUFFERS;
	packet[2] = session;
	packet[3] = buf_type;
	packet[4] = buf_size;
	packet[5] = 0u;         /* extra_data_size */
	packet[6] = buf_size;   /* min_buffer_size */
	packet[7] = 1u;         /* num_buffers */
	packet[8] = device_addr;/* rg_buffer_info[0] */
	return VAYU_HFI_F47_SETBUF_1_BYTES;
}

/* ---- Missing SM8150 VPU5 Encoder Property Builders (vayu-r-oss) ------------------------------- */

static inline uint32_t
vayu_hfi_f47_build_session_prop(uint32_t *packet, uint32_t words, uint32_t session,
    uint32_t prop_id, const uint32_t *vals, uint32_t count)
{
	uint32_t size;

	if (packet == NULL || session == 0u || count > 8u ||
	    (count != 0u && vals == NULL)) {
		return 0u;
	}
	size = 20u + 4u * count;
	if (words < size / 4u) {
		return 0u;
	}
	packet[0] = size;
	packet[1] = VAYU_HFI_F47_CMD_SESSION_SET_PROPERTY;
	packet[2] = session;
	packet[3] = 1u;
	packet[4] = prop_id;
	for (uint32_t i = 0u; i < count; i++) {
		packet[5u + i] = vals[i];
	}
	return size;
}

/*
 * HFI_PROPERTY_CONFIG_VIDEOCORES_USAGE (0x00002002):
 *   hfi_packetization.c:1964-1976, msm_vidc_clocks.c:1714-1725.
 *   24 bytes (6 words): [24, 0x11001, sid, 1, 0x2002, core_enable_mask].
 */
static inline uint32_t
vayu_hfi_f47_build_videocores_usage(uint32_t *packet, uint32_t words,
    uint32_t session, uint32_t core_mask)
{
	if (core_mask != VAYU_HFI_F47_CORE_ID_1 &&
	    core_mask != VAYU_HFI_F47_CORE_ID_2 &&
	    core_mask != VAYU_HFI_F47_CORE_ID_3) {
		return 0u;
	}
	return vayu_hfi_f47_build_session_prop(packet, words, session,
	    VAYU_HFI_F47_PROP_CONFIG_VIDEOCORES_USAGE, &core_mask, 1u);
}

/*
 * HFI_PROPERTY_CONFIG_OPERATING_RATE (0x00002003):
 *   hfi_packetization.c:1019-1030: operating_rate in Q16.16 (fps << 16).
 *   24 bytes (6 words): [24, 0x11001, sid, 1, 0x2003, fps << 16].
 */
static inline uint32_t
vayu_hfi_f47_build_operating_rate(uint32_t *packet, uint32_t words,
    uint32_t session, uint32_t fps)
{
	uint32_t rate_q16;

	if (fps == 0u || fps > 240u) {
		return 0u;
	}
	rate_q16 = fps << 16;
	return vayu_hfi_f47_build_session_prop(packet, words, session,
	    VAYU_HFI_F47_PROP_CONFIG_OPERATING_RATE, &rate_q16, 1u);
}

/*
 * HFI_PROPERTY_PARAM_VENC_LOW_LATENCY_MODE (0x02005022):
 *   msm_vidc_clocks.c:1432-1438: mandatory for WORK_MODE_1 encoder sessions.
 *   24 bytes (6 words): [24, 0x11001, sid, 1, 0x02005022, enable ? 1 : 0].
 */
static inline uint32_t
vayu_hfi_f47_build_venc_low_latency(uint32_t *packet, uint32_t words,
    uint32_t session, bool enable)
{
	uint32_t v = enable ? 1u : 0u;

	return vayu_hfi_f47_build_session_prop(packet, words, session,
	    VAYU_HFI_F47_PROP_PARAM_VENC_LOW_LATENCY, &v, 1u);
}

/*
 * HFI_PROPERTY_CONFIG_VENC_PERF_MODE (0x0200600e):
 *   msm_vidc_clocks.c:1495-1505, hfi_packetization.c:1788-1796.
 *   24 bytes (6 words): [24, 0x11001, sid, 1, 0x0200600e, 1=MAX_QUALITY | 2=POWER_SAVE].
 */
static inline uint32_t
vayu_hfi_f47_build_venc_perf_mode(uint32_t *packet, uint32_t words,
    uint32_t session, uint32_t perf_mode)
{
	if (perf_mode != VAYU_HFI_F47_PERFMODE_MAX_QUALITY &&
	    perf_mode != VAYU_HFI_F47_PERFMODE_POWER_SAVE) {
		return 0u;
	}
	return vayu_hfi_f47_build_session_prop(packet, words, session,
	    VAYU_HFI_F47_PROP_CONFIG_VENC_PERF_MODE, &perf_mode, 1u);
}

/*
 * HFI_PROPERTY_PARAM_VPE_ROTATION (0x03007001):
 *   msm_vidc.c:1032-1080, hfi_packetization.c:1515-1555.
 *   NOTE: HFI_ROTATE_NONE = 1, HFI_FLIP_NONE = 1 (NOT 0!).
 *   28 bytes (7 words): [28, 0x11001, sid, 1, 0x03007001, rotate, flip].
 */
static inline uint32_t
vayu_hfi_f47_build_vpe_rotation(uint32_t *packet, uint32_t words,
    uint32_t session, uint32_t rotate, uint32_t flip)
{
	const uint32_t vals[2] = { rotate, flip };

	if (rotate < VAYU_HFI_F47_ROTATE_NONE || rotate > VAYU_HFI_F47_ROTATE_270 ||
	    flip == 0u) {
		return 0u;
	}
	return vayu_hfi_f47_build_session_prop(packet, words, session,
	    VAYU_HFI_F47_PROP_PARAM_VPE_ROTATION, vals, 2u);
}

/* ---- Exact 64B Uncompressed ETB & 44B FTB Builders + Wire-Layout Validators ------------------- */

struct vayu_hfi_f47_etb_params {
	uint32_t session_id;
	uint32_t view_id;
	uint64_t timestamp_us;
	uint32_t flags;
	uint32_t mark_target;
	uint32_t mark_data;
	uint32_t alloc_len;
	uint32_t filled_len;
	uint32_t offset;
	uint32_t input_tag;
	uint32_t packet_buffer;
	uint32_t extradata_buffer;
};

/*
 * Exact 64-byte (16-word) struct hfi_cmd_session_empty_buffer_uncompressed_plane0_packet
 * (vayu-r-oss vidc_hfi.h:429-446, hfi_packetization.c:854-888):
 *   [ 0] size              = 64
 *   [ 1] packet_type       = 0x00211004 (HFI_CMD_SESSION_EMPTY_BUFFER)
 *   [ 2] session_id
 *   [ 3] view_id           = 0
 *   [ 4] time_stamp_hi
 *   [ 5] time_stamp_lo
 *   [ 6] flags
 *   [ 7] mark_target
 *   [ 8] mark_data
 *   [ 9] alloc_len
 *   [10] filled_len
 *   [11] offset
 *   [12] input_tag
 *   [13] packet_buffer     (32-bit SMMU IOVA, non-zero)
 *   [14] extra_data_buffer
 *   [15] rgData[0]         = 0
 */
static inline uint32_t
vayu_hfi_f47_build_etb_uncompressed(uint32_t *packet, uint32_t words,
    const struct vayu_hfi_f47_etb_params *p)
{
	if (packet == NULL || p == NULL || words < VAYU_HFI_F47_ETB_UNCOMP_WORDS) {
		return 0u;
	}
	if (p->session_id == 0u || p->packet_buffer == 0u || p->alloc_len == 0u) {
		return 0u;
	}
	if (p->offset > p->alloc_len || p->filled_len > p->alloc_len - p->offset) {
		return 0u;
	}
	packet[0] = VAYU_HFI_F47_ETB_UNCOMP_BYTES;
	packet[1] = VAYU_HFI_F47_CMD_SESSION_EMPTY_BUFFER;
	packet[2] = p->session_id;
	packet[3] = p->view_id;
	packet[4] = (uint32_t)(p->timestamp_us >> 32);
	packet[5] = (uint32_t)(p->timestamp_us & 0xffffffffu);
	packet[6] = p->flags;
	packet[7] = p->mark_target;
	packet[8] = p->mark_data;
	packet[9] = p->alloc_len;
	packet[10] = p->filled_len;
	packet[11] = p->offset;
	packet[12] = p->input_tag;
	packet[13] = p->packet_buffer;
	packet[14] = p->extradata_buffer;
	packet[15] = 0u;
	return VAYU_HFI_F47_ETB_UNCOMP_BYTES;
}

static inline bool
vayu_hfi_f47_verify_etb_uncompressed(const uint32_t *packet, uint32_t size_bytes)
{
	uint32_t alloc_len, filled_len, offset;

	if (packet == NULL || size_bytes != VAYU_HFI_F47_ETB_UNCOMP_BYTES) {
		return false;
	}
	if (packet[0] != VAYU_HFI_F47_ETB_UNCOMP_BYTES ||
	    packet[1] != VAYU_HFI_F47_CMD_SESSION_EMPTY_BUFFER ||
	    packet[2] == 0u || packet[13] == 0u) {
		return false;
	}
	alloc_len = packet[9];
	filled_len = packet[10];
	offset = packet[11];
	if (alloc_len == 0u || offset > alloc_len || filled_len > alloc_len - offset) {
		return false;
	}
	return true;
}

struct vayu_hfi_f47_ftb_params {
	uint32_t session_id;
	uint32_t output_buffer_type; /* VAYU_HFI_F47_BUF_OUTPUT (2) -> stream_id 0; OUTPUT2 (3) -> 1 */
	uint32_t offset;
	uint32_t alloc_len;
	uint32_t filled_len;
	uint32_t output_tag;
	uint32_t packet_buffer;
	uint32_t extradata_buffer;
	uint32_t extradata_size;
};

/*
 * Exact 44-byte (11-word) struct hfi_cmd_session_fill_buffer_packet
 * (vayu-r-oss vidc_hfi.h:466-478, hfi_packetization.c:890-926):
 *   [ 0] size              = 44
 *   [ 1] packet_type       = 0x00211005 (HFI_CMD_SESSION_FILL_BUFFER)
 *   [ 2] session_id
 *   [ 3] stream_id         = 0 for HFI_BUFFER_OUTPUT (2), 1 for HFI_BUFFER_OUTPUT2 (3)
 *   [ 4] offset            = 0
 *   [ 5] alloc_len
 *   [ 6] filled_len        = 0
 *   [ 7] output_tag
 *   [ 8] packet_buffer     (32-bit SMMU IOVA, non-zero)
 *   [ 9] extra_data_buffer
 *   [10] rgData[0]         = extradata_size
 */
static inline uint32_t
vayu_hfi_f47_build_ftb(uint32_t *packet, uint32_t words,
    const struct vayu_hfi_f47_ftb_params *p)
{
	uint32_t stream_id;

	if (packet == NULL || p == NULL || words < VAYU_HFI_F47_FTB_WORDS) {
		return 0u;
	}
	if (p->session_id == 0u || p->packet_buffer == 0u || p->alloc_len == 0u) {
		return 0u;
	}
	if (p->output_buffer_type == VAYU_HFI_F47_BUF_OUTPUT) {
		stream_id = 0u;
	} else if (p->output_buffer_type == VAYU_HFI_F47_BUF_OUTPUT2) {
		stream_id = 1u;
	} else {
		return 0u;
	}
	if (p->offset > p->alloc_len || p->filled_len > p->alloc_len - p->offset) {
		return 0u;
	}
	packet[0] = VAYU_HFI_F47_FTB_BYTES;
	packet[1] = VAYU_HFI_F47_CMD_SESSION_FILL_BUFFER;
	packet[2] = p->session_id;
	packet[3] = stream_id;
	packet[4] = p->offset;
	packet[5] = p->alloc_len;
	packet[6] = p->filled_len;
	packet[7] = p->output_tag;
	packet[8] = p->packet_buffer;
	packet[9] = p->extradata_buffer;
	packet[10] = p->extradata_size;
	return VAYU_HFI_F47_FTB_BYTES;
}

static inline bool
vayu_hfi_f47_verify_ftb(const uint32_t *packet, uint32_t size_bytes)
{
	if (packet == NULL || size_bytes != VAYU_HFI_F47_FTB_BYTES) {
		return false;
	}
	if (packet[0] != VAYU_HFI_F47_FTB_BYTES ||
	    packet[1] != VAYU_HFI_F47_CMD_SESSION_FILL_BUFFER ||
	    packet[2] == 0u || packet[3] > 1u ||
	    packet[5] == 0u || packet[8] == 0u) {
		return false;
	}
	if (packet[4] > packet[5] || packet[6] > packet[5] - packet[4]) {
		return false;
	}
	return true;
}

/* ---- Exact EBD Parser (vayu-r-oss vidc_hfi.h:604-617) ----------------------------------------- */

struct vayu_hfi_f47_ebd_info {
	uint32_t session_id;
	uint32_t error_type;
	uint32_t offset;
	uint32_t filled_len;
	uint32_t input_tag;
	uint32_t packet_buffer;
	uint32_t extradata_buffer;
	uint32_t flags;
};

static inline bool
vayu_hfi_f47_parse_ebd(const uint32_t *packet, uint32_t size_bytes,
    struct vayu_hfi_f47_ebd_info *out)
{
	if (packet == NULL || out == NULL || size_bytes < 32u || (size_bytes & 3u) != 0u) {
		return false;
	}
	if (packet[0] != size_bytes || packet[1] != VAYU_HFI_F47_MSG_SESSION_EBD) {
		return false;
	}
	out->session_id = packet[2];
	out->error_type = packet[3];
	out->offset = packet[4];
	out->filled_len = packet[5];
	out->input_tag = packet[6];
	out->packet_buffer = packet[7];
	out->extradata_buffer = size_bytes >= 36u ? packet[8] : 0u;
	out->flags = size_bytes >= 40u ? packet[9] : 0u;
	return true;
}

/* ---- Any-Order EBD + FBD Tracker & Multi-FTB / Input Slot Manager ----------------------------- */

struct vayu_hfi_f47_frame_tracker {
	uint32_t in_count;
	uint32_t out_count;
	uint32_t in_iova[VAYU_HFI_F47_PORT_SLOTS_MAX];
	uint32_t out_iova[VAYU_HFI_F47_PORT_SLOTS_MAX];
	uint32_t in_inflight_mask;
	uint32_t out_inflight_mask;
	uint32_t next_in_slot;
	bool     out_primed;
	/* Per-wait telemetry (reset at start of each frame submission). */
	bool     ebd_seen;
	uint32_t ebd_error;
	uint32_t ebd_iova;
	uint32_t ebd_tag;
	bool     fbd_seen;
	uint32_t fbd_error;
	uint32_t fbd_iova;
	uint32_t fbd_slot;
	uint32_t fbd_filled_len;
	uint32_t rx_packets;
	uint32_t dropped_packets;
	uint32_t last_msg_hdr;
};

static inline void
vayu_hfi_f47_tracker_init(struct vayu_hfi_f47_frame_tracker *tr,
    const uint32_t *in_iovas, uint32_t in_count,
    const uint32_t *out_iovas, uint32_t out_count)
{
	if (tr == NULL) {
		return;
	}
	if (in_count > VAYU_HFI_F47_PORT_SLOTS_MAX) {
		in_count = VAYU_HFI_F47_PORT_SLOTS_MAX;
	}
	if (out_count > VAYU_HFI_F47_PORT_SLOTS_MAX) {
		out_count = VAYU_HFI_F47_PORT_SLOTS_MAX;
	}
	tr->in_count = in_count;
	tr->out_count = out_count;
	for (uint32_t i = 0u; i < VAYU_HFI_F47_PORT_SLOTS_MAX; i++) {
		tr->in_iova[i] = (in_iovas != NULL && i < in_count) ? in_iovas[i] : 0u;
		tr->out_iova[i] = (out_iovas != NULL && i < out_count) ? out_iovas[i] : 0u;
	}
	tr->in_inflight_mask = 0u;
	tr->out_inflight_mask = 0u;
	tr->next_in_slot = 0u;
	tr->out_primed = false;
	tr->ebd_seen = false;
	tr->ebd_error = 0u;
	tr->ebd_iova = 0u;
	tr->ebd_tag = 0u;
	tr->fbd_seen = false;
	tr->fbd_error = 0u;
	tr->fbd_iova = 0u;
	tr->fbd_slot = VAYU_HFI_F47_PORT_SLOTS_MAX;
	tr->fbd_filled_len = 0u;
	tr->rx_packets = 0u;
	tr->dropped_packets = 0u;
	tr->last_msg_hdr = 0u;
}

static inline void
vayu_hfi_f47_tracker_begin_frame(struct vayu_hfi_f47_frame_tracker *tr)
{
	if (tr == NULL) {
		return;
	}
	tr->ebd_seen = false;
	tr->ebd_error = 0u;
	tr->ebd_iova = 0u;
	tr->ebd_tag = 0u;
	tr->fbd_seen = false;
	tr->fbd_error = 0u;
	tr->fbd_iova = 0u;
	tr->fbd_slot = VAYU_HFI_F47_PORT_SLOTS_MAX;
	tr->fbd_filled_len = 0u;
	tr->rx_packets = 0u;
	tr->dropped_packets = 0u;
	tr->last_msg_hdr = 0u;
}

static inline void
vayu_hfi_f47_tracker_on_flush(struct vayu_hfi_f47_frame_tracker *tr)
{
	if (tr == NULL) {
		return;
	}
	tr->in_inflight_mask = 0u;
	tr->out_inflight_mask = 0u;
	tr->out_primed = false;
}

/*
 * Choose the next free input slot (cycling round-robin so an in-flight input buffer
 * whose EBD arrives after FBD is never clobbered by the next frame!).
 * Falls back to round-robin next_in_slot if all slots are marked inflight.
 */
static inline bool
vayu_hfi_f47_tracker_acquire_in_slot(struct vayu_hfi_f47_frame_tracker *tr, uint32_t *slot_out)
{
	if (tr == NULL || slot_out == NULL || tr->in_count == 0u) {
		return false;
	}
	for (uint32_t step = 0u; step < tr->in_count; step++) {
		uint32_t idx = (tr->next_in_slot + step) % tr->in_count;

		if ((tr->in_inflight_mask & (1u << idx)) == 0u) {
			tr->in_inflight_mask |= (1u << idx);
			tr->next_in_slot = (idx + 1u) % tr->in_count;
			*slot_out = idx;
			return true;
		}
	}
	{
		uint32_t idx = tr->next_in_slot % tr->in_count;
		tr->in_inflight_mask |= (1u << idx);
		tr->next_in_slot = (idx + 1u) % tr->in_count;
		*slot_out = idx;
	}
	return true;
}

/*
 * Return which output buffer indices need FTB commands before the next ETB:
 *   - Before initial priming (or after FLUSH): returns ALL [0..out_count-1].
 *   - Steady state: returns any output slot not currently inflight.
 */
static inline uint32_t
vayu_hfi_f47_tracker_collect_ftb_slots(struct vayu_hfi_f47_frame_tracker *tr,
    uint32_t *slots_out, uint32_t max_slots)
{
	uint32_t n = 0u;

	if (tr == NULL || slots_out == NULL || max_slots == 0u || tr->out_count == 0u) {
		return 0u;
	}
	for (uint32_t i = 0u; i < tr->out_count && n < max_slots; i++) {
		if (!tr->out_primed || (tr->out_inflight_mask & (1u << i)) == 0u) {
			slots_out[n++] = i;
		}
	}
	return n;
}

static inline void
vayu_hfi_f47_tracker_mark_ftb_sent(struct vayu_hfi_f47_frame_tracker *tr, uint32_t slot)
{
	if (tr == NULL || slot >= tr->out_count) {
		return;
	}
	tr->out_inflight_mask |= (1u << slot);
	if (tr->out_inflight_mask == ((1u << tr->out_count) - 1u)) {
		tr->out_primed = true;
	}
}

/*
 * Record an incoming EBD packet (can arrive BEFORE or AFTER FBD).
 * Returns true if the EBD carried a non-zero error_type (caller should fail fast).
 */
static inline bool
vayu_hfi_f47_tracker_on_ebd(struct vayu_hfi_f47_frame_tracker *tr,
    const struct vayu_hfi_f47_ebd_info *ebd)
{
	if (tr == NULL || ebd == NULL) {
		return false;
	}
	tr->rx_packets++;
	tr->last_msg_hdr = VAYU_HFI_F47_MSG_SESSION_EBD;
	tr->ebd_seen = true;
	tr->ebd_error = ebd->error_type;
	tr->ebd_iova = ebd->packet_buffer;
	tr->ebd_tag = ebd->input_tag;
	for (uint32_t i = 0u; i < tr->in_count; i++) {
		if (tr->in_iova[i] == ebd->packet_buffer) {
			tr->in_inflight_mask &= ~(1u << i);
			break;
		}
	}
	return ebd->error_type != 0u;
}

/*
 * Record an incoming FBD packet (can arrive BEFORE or AFTER EBD).
 * Matches packet_buffer back to its output slot and marks that slot available for re-queuing.
 */
static inline bool
vayu_hfi_f47_tracker_on_fbd(struct vayu_hfi_f47_frame_tracker *tr,
    uint32_t packet_buffer, uint32_t error_type, uint32_t filled_len, uint32_t *slot_out)
{
	uint32_t matched = VAYU_HFI_F47_PORT_SLOTS_MAX;

	if (tr == NULL) {
		return false;
	}
	tr->rx_packets++;
	tr->last_msg_hdr = VAYU_HFI_F47_MSG_SESSION_FBD;
	tr->fbd_seen = true;
	tr->fbd_error = error_type;
	tr->fbd_iova = packet_buffer;
	tr->fbd_filled_len = filled_len;
	for (uint32_t i = 0u; i < tr->out_count; i++) {
		if (tr->out_iova[i] == packet_buffer) {
			tr->out_inflight_mask &= ~(1u << i);
			matched = i;
			break;
		}
	}
	tr->fbd_slot = matched;
	if (slot_out != NULL) {
		*slot_out = matched;
	}
	return matched < tr->out_count;
}

/* ---- HFI Debug Queue (HFI_MSG_SYS_DEBUG = 0x00020004) Parser ---------------------------------- */

/*
 * struct hfi_msg_sys_debug_packet (vidc_hfi_helper.h:1103-1111):
 *   [0] size
 *   [1] packet_type = 0x00020004 (HFI_MSG_SYS_DEBUG)
 *   [2] msg_type
 *   [3] msg_size
 *   [4] time_stamp_hi
 *   [5] time_stamp_lo
 *   byte[24..] ASCII message text
 */
struct vayu_hfi_f47_debug_msg {
	uint32_t msg_type;
	uint32_t msg_size;
	uint64_t timestamp;
	uint32_t text_offset;
	uint32_t text_len;
};

static inline bool
vayu_hfi_f47_parse_debug_msg(const uint32_t *packet, uint32_t size_bytes,
    struct vayu_hfi_f47_debug_msg *out)
{
	uint32_t avail, copy_len;

	if (packet == NULL || out == NULL || size_bytes < 28u || (size_bytes & 3u) != 0u) {
		return false;
	}
	if (packet[0] != size_bytes || packet[1] != VAYU_HFI_F47_MSG_SYS_DEBUG) {
		return false;
	}
	avail = size_bytes - 24u;
	copy_len = packet[3];
	if (copy_len == 0u || copy_len > avail) {
		copy_len = avail;
	}
	out->msg_type = packet[2];
	out->msg_size = packet[3];
	out->timestamp = ((uint64_t)packet[4] << 32) | (uint64_t)packet[5];
	out->text_offset = 24u;
	out->text_len = copy_len;
	return true;
}

/* ---- Timeout Hardware/Queue Snapshot & Root-Cause Classifier ---------------------------------- */

enum vayu_hfi_f47_timeout_cause {
	VAYU_F47_CAUSE_UNKNOWN = 0,
	VAYU_F47_CAUSE_MVS0_GDSC_COLLAPSED = 1, /* mvs0 PWR_ON=0 (HW_CONTROL collapsed vcodec0) */
	VAYU_F47_CAUSE_NOC_ERROR = 2,           /* VCODEC0 or CVP Video NoC error latched */
	VAYU_F47_CAUSE_CMDQ_UNREAD = 3,         /* ARM9 never advanced CMDQ read_idx (hung/dead) */
	VAYU_F47_CAUSE_CTRL_ERROR = 4,          /* CPU_CS_SCIACMDARG0 reported FW error bits */
	VAYU_F47_CAUSE_EBD_ERROR = 5,           /* EBD returned non-zero error_type */
	VAYU_F47_CAUSE_ARM9_WFI_NO_FBD = 6,     /* ARM9 read CMDQ and went WFI without emitting FBD */
	VAYU_F47_CAUSE_ARM9_BUSY_STALL = 7      /* ARM9 read CMDQ and is still spinning/stalled */
};

struct vayu_hfi_f47_timeout_snap {
	uint32_t cmdq_rd;
	uint32_t cmdq_wr;
	uint32_t msgq_rd;
	uint32_t msgq_wr;
	uint32_t dbgq_rd;
	uint32_t dbgq_wr;
	uint32_t ctrl_status;      /* CPU_CS_SCIACMDARG0 */
	uint32_t cpu_status;       /* WRAPPER_CPU_STATUS (bit 0 = WFI) */
	uint32_t intr_status;      /* WRAPPER_INTR_STATUS */
	uint32_t gdscr_mvsc;       /* video_cc 0x814 (bit 31 = PWR_ON) */
	uint32_t gdscr_mvs0;       /* video_cc 0x874 (bit 31 = PWR_ON, bit 1 = HW_CONTROL) */
	uint32_t mmcc0_status;     /* wrapper 0x90 */
	uint32_t mmcc0_ctrl;       /* wrapper 0x94 */
	uint32_t vcodec0_noc_vld;  /* VCODEC_CORE0_VIDEO_NOC_ERR_ERRVLD_LOW */
	uint32_t cvp_noc_vld;      /* CVP_NOC_ERR_ERRVLD_LOW */
	uint32_t ebd_error;
	bool     ebd_seen;
};

static inline uint32_t
vayu_hfi_f47_classify_timeout(const struct vayu_hfi_f47_timeout_snap *s)
{
	if (s == NULL) {
		return VAYU_F47_CAUSE_UNKNOWN;
	}
	if (s->ebd_seen && s->ebd_error != 0u) {
		return VAYU_F47_CAUSE_EBD_ERROR;
	}
	if ((s->vcodec0_noc_vld != 0u && s->vcodec0_noc_vld != 0xffffffffu) ||
	    (s->cvp_noc_vld != 0u && s->cvp_noc_vld != 0xffffffffu)) {
		return VAYU_F47_CAUSE_NOC_ERROR;
	}
	if ((s->ctrl_status & VAYU_HFI_F47_CTRL_ERROR_MASK) != 0u) {
		return VAYU_F47_CAUSE_CTRL_ERROR;
	}
	if ((s->gdscr_mvs0 & 0x80000000u) == 0u) {
		return VAYU_F47_CAUSE_MVS0_GDSC_COLLAPSED;
	}
	if (s->cmdq_rd != s->cmdq_wr) {
		return VAYU_F47_CAUSE_CMDQ_UNREAD;
	}
	if ((s->cpu_status & 1u) != 0u) {
		return VAYU_F47_CAUSE_ARM9_WFI_NO_FBD;
	}
	return VAYU_F47_CAUSE_ARM9_BUSY_STALL;
}

static inline const char *
vayu_hfi_f47_timeout_cause_name(uint32_t cause)
{
	switch (cause) {
	case VAYU_F47_CAUSE_MVS0_GDSC_COLLAPSED: return "MVS0_GDSC_COLLAPSED";
	case VAYU_F47_CAUSE_NOC_ERROR:           return "VIDEO_NOC_ERROR";
	case VAYU_F47_CAUSE_CMDQ_UNREAD:         return "CMDQ_UNREAD_ARM9_HUNG";
	case VAYU_F47_CAUSE_CTRL_ERROR:          return "HFI_CTRL_ERROR";
	case VAYU_F47_CAUSE_EBD_ERROR:           return "EBD_NONZERO_ERROR";
	case VAYU_F47_CAUSE_ARM9_WFI_NO_FBD:     return "ARM9_WFI_NO_FBD";
	case VAYU_F47_CAUSE_ARM9_BUSY_STALL:     return "ARM9_BUSY_STALL";
	default:                                 return "UNKNOWN";
	}
}

#endif /* _SYS_VAYU_VENUS_F47_RECON_LOGIC_H_ */
