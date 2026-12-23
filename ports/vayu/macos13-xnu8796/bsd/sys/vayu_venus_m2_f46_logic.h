/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * F46-08: Pure freestanding C11 SM8150 Venus VPU5 (0x5010002f, firmware
 * "14:VIDEO.IR.1.2-00065-PROD-4") M2/M3 HFI 4xx packet builders, parsers,
 * NV12 128x32 geometry/repacker, error diagnostics, and session state machine.
 *
 * Ground truth verified line-by-line against official Xiaomi POCO X3 Pro
 * (vayu) kernel source:
 *   MiCode/Xiaomi_Kernel_OpenSource@vayu-r-oss:
 *     - drivers/media/platform/msm/vidc/vidc_hfi_helper.h
 *     - drivers/media/platform/msm/vidc/vidc_hfi.h
 *     - drivers/media/platform/msm/vidc/hfi_packetization.c
 *     - drivers/media/platform/msm/vidc/hfi_response_handler.c
 *     - drivers/media/platform/msm/vidc/venus_hfi.c
 *     - drivers/media/platform/msm/vidc/msm_vidc.c
 *     - drivers/media/platform/msm/vidc/msm_vidc_common.c
 *     - drivers/media/platform/msm/vidc/msm_venc.c
 *     - drivers/media/platform/msm/vidc/msm_vidc_clocks.c
 *     - include/uapi/media/msm_media_info.h
 *     - include/uapi/media/msm_vidc_utils.h
 *
 * Strictly freestanding C11: includes ONLY <stdbool.h>, <stddef.h>, <stdint.h>.
 * Zero libc calls, zero floating point, zero kernel-only headers.
 * Shared verbatim by:
 *   - XNU-12377 (iOS 27 vayu-shared bsd/dev/vayu_venus.c)
 *   - XNU-8796  (iOS 16.5 i16-f12 & macOS 13.4 mac-f12 bsd/dev/vayu_venus.c)
 *   - Host ASan+UBSan verification suite (test_f46_08.c)
 */
#ifndef _SYS_VAYU_VENUS_M2_F46_LOGIC_H_
#define _SYS_VAYU_VENUS_M2_F46_LOGIC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- SM8150 VPU5 HFI 4xx Packet Types (vidc_hfi_helper.h & vidc_hfi.h) ------------------------ */

#define VAYU_HFI_VPU5_CMD_SYS_INIT                      0x00010001u
#define VAYU_HFI_VPU5_CMD_SYS_SET_PROPERTY              0x00010005u
#define VAYU_HFI_VPU5_CMD_SYS_GET_PROPERTY              0x00010006u
#define VAYU_HFI_VPU5_CMD_SYS_SESSION_INIT              0x00010007u
#define VAYU_HFI_VPU5_CMD_SYS_SESSION_END               0x00010008u
#define VAYU_HFI_VPU5_CMD_SESSION_SET_PROPERTY          0x00011001u
#define VAYU_HFI_VPU5_CMD_SESSION_SET_BUFFERS           0x00011002u
#define VAYU_HFI_VPU5_CMD_SESSION_GET_SEQUENCE_HEADER   0x00011003u

#define VAYU_HFI_VPU5_CMD_SYS_SESSION_ABORT             0x00210001u
#define VAYU_HFI_VPU5_CMD_SYS_PING                      0x00210002u /* rejected on IR.1.2 -> 0x1004 */

#define VAYU_HFI_VPU5_CMD_SESSION_LOAD_RESOURCES        0x00211001u
#define VAYU_HFI_VPU5_CMD_SESSION_START                 0x00211002u
#define VAYU_HFI_VPU5_CMD_SESSION_STOP                  0x00211003u
#define VAYU_HFI_VPU5_CMD_SESSION_EMPTY_BUFFER          0x00211004u
#define VAYU_HFI_VPU5_CMD_SESSION_FILL_BUFFER           0x00211005u
#define VAYU_HFI_VPU5_CMD_SESSION_FLUSH                 0x00211008u
#define VAYU_HFI_VPU5_CMD_SESSION_GET_PROPERTY          0x00211009u
#define VAYU_HFI_VPU5_CMD_SESSION_RELEASE_BUFFERS       0x0021100bu
#define VAYU_HFI_VPU5_CMD_SESSION_RELEASE_RESOURCES     0x0021100cu

#define VAYU_HFI_VPU5_MSG_SYS_INIT_DONE                 0x00020001u
#define VAYU_HFI_VPU5_MSG_SYS_SESSION_INIT_DONE         0x00020006u
#define VAYU_HFI_VPU5_MSG_SYS_SESSION_END_DONE          0x00020007u
#define VAYU_HFI_VPU5_MSG_SYS_PROPERTY_INFO             0x0002000au
#define VAYU_HFI_VPU5_MSG_EVENT_NOTIFY                  0x00021001u
#define VAYU_HFI_VPU5_MSG_SYS_PING_ACK                  0x00220002u
#define VAYU_HFI_VPU5_MSG_SYS_SESSION_ABORT_DONE        0x00220004u
#define VAYU_HFI_VPU5_MSG_SESSION_LOAD_RESOURCES_DONE   0x00221001u
#define VAYU_HFI_VPU5_MSG_SESSION_START_DONE            0x00221002u
#define VAYU_HFI_VPU5_MSG_SESSION_STOP_DONE             0x00221003u
#define VAYU_HFI_VPU5_MSG_SESSION_FLUSH_DONE            0x00221006u
#define VAYU_HFI_VPU5_MSG_SESSION_EMPTY_BUFFER_DONE     0x00221007u
#define VAYU_HFI_VPU5_MSG_SESSION_FILL_BUFFER_DONE      0x00221008u
#define VAYU_HFI_VPU5_MSG_SESSION_PROPERTY_INFO         0x00221009u
#define VAYU_HFI_VPU5_MSG_SESSION_RELEASE_RESOURCES_DONE 0x0022100au
#define VAYU_HFI_VPU5_MSG_SESSION_RELEASE_BUFFERS_DONE  0x0022100cu

/* ---- SM8150 VPU5 Property IDs (vidc_hfi_helper.h & vidc_hfi.h) -------------------------------- */

#define VAYU_HFI_VPU5_PROP_SYS_DEBUG_CONFIG             0x00000001u
#define VAYU_HFI_VPU5_PROP_SYS_POWER_PLANE_CTRL         0x00000005u
#define VAYU_HFI_VPU5_PROP_SYS_IMAGE_VERSION            0x00000006u
#define VAYU_HFI_VPU5_PROP_SYS_UBWC_CONFIG              0x00000008u /* NULL on SM8150 default_data */

#define VAYU_HFI_VPU5_PROP_PARAM_FRAME_SIZE             0x00001001u
#define VAYU_HFI_VPU5_PROP_PARAM_PLANE_ACTUAL_INFO_DEAD 0x00001002u /* UNUSED in vayu-r-oss */
#define VAYU_HFI_VPU5_PROP_PARAM_UNCOMP_FMT_SELECT      0x00001003u
#define VAYU_HFI_VPU5_PROP_PARAM_PROFILE_LEVEL_CURRENT  0x00001005u
#define VAYU_HFI_VPU5_PROP_PARAM_WORK_MODE              0x00001015u
#define VAYU_HFI_VPU5_PROP_PARAM_WORK_ROUTE             0x00001017u

#define VAYU_HFI_VPU5_PROP_CONFIG_FRAME_RATE            0x00002001u
#define VAYU_HFI_VPU5_PROP_CONFIG_OPERATING_RATE        0x00002003u

/* OX common properties (HFI_DOMAIN_BASE_COMMON + HFI_ARCH_OX_OFFSET (0x00200000)). */
#define VAYU_HFI_VPU5_PROP_PARAM_BUFFER_COUNT_ACTUAL    0x00201001u /* vidc_hfi.h:122 */
#define VAYU_HFI_VPU5_PROP_PARAM_BUFFER_SIZE_MINIMUM    0x0020100cu /* vidc_hfi.h:130 */
#define VAYU_HFI_VPU5_PROP_CONFIG_BUFFER_REQUIREMENTS   0x00202001u /* vidc_hfi.h:137 */

/* VENC properties (HFI_DOMAIN_BASE_VENC (0x02000000) + 0x5000 / 0x6000). */
#define VAYU_HFI_VPU5_PROP_PARAM_VENC_RATE_CONTROL      0x02005004u
#define VAYU_HFI_VPU5_PROP_CONFIG_VENC_TARGET_BITRATE   0x02006001u
#define VAYU_HFI_VPU5_PROP_CONFIG_VENC_IDR_PERIOD       0x02006002u
#define VAYU_HFI_VPU5_PROP_CONFIG_VENC_INTRA_PERIOD     0x02006003u
#define VAYU_HFI_VPU5_PROP_CONFIG_VENC_REQ_SYNC_FRAME   0x02006004u
#define VAYU_HFI_VPU5_PROP_CONFIG_VENC_MAX_BITRATE_DEAD 0x02006007u /* ABSENT in vayu-r-oss! */
#define VAYU_HFI_VPU5_PROP_CONFIG_VENC_SYNC_SEQ_HDR     0x02006008u

/* ---- Domains, Codecs, Profiles, Levels, Rate Control, Work Mode/Route ------------------------- */

#define VAYU_HFI_VPU5_DOMAIN_ENC                        0x00000001u
#define VAYU_HFI_VPU5_DOMAIN_DEC                        0x00000002u
#define VAYU_HFI_VPU5_CODEC_H264                        0x00000002u
#define VAYU_HFI_VPU5_CODEC_HEVC                        0x00002000u
#define VAYU_HFI_VPU5_COLOR_NV12                        0x00000002u

#define VAYU_HFI_VPU5_H264_PROFILE_BASELINE             0x00000001u
#define VAYU_HFI_VPU5_H264_PROFILE_MAIN                 0x00000002u
#define VAYU_HFI_VPU5_H264_PROFILE_HIGH                 0x00000004u
#define VAYU_HFI_VPU5_H264_LEVEL_41                     0x00001000u
#define VAYU_HFI_VPU5_H264_LEVEL_51                     0x00008000u

#define VAYU_HFI_VPU5_HEVC_PROFILE_MAIN                 0x00000001u
#define VAYU_HFI_VPU5_HEVC_LEVEL_51                     0x00000100u

#define VAYU_HFI_VPU5_RC_OFF                            0x01000001u
#define VAYU_HFI_VPU5_RC_VBR_VFR                        0x01000002u
#define VAYU_HFI_VPU5_RC_VBR_CFR                        0x01000003u
#define VAYU_HFI_VPU5_RC_CBR_VFR                        0x01000004u
#define VAYU_HFI_VPU5_RC_CBR_CFR                        0x01000005u

#define VAYU_HFI_VPU5_ALL_LAYER_ID                      0x000000ffu /* MSM_VIDC_ALL_LAYER_ID */
#define VAYU_HFI_VPU5_WORK_MODE_1                       0x00000001u
#define VAYU_HFI_VPU5_WORK_MODE_2                       0x00000002u
#define VAYU_HFI_VPU5_WORK_ROUTE_1                      0x00000001u
#define VAYU_HFI_VPU5_WORK_ROUTE_2                      0x00000002u

/* Buffer types (vidc_hfi_helper.h:163-174). */
#define VAYU_HFI_VPU5_BUF_INPUT                         0x00000001u
#define VAYU_HFI_VPU5_BUF_OUTPUT                        0x00000002u
#define VAYU_HFI_VPU5_BUF_OUTPUT2                       0x00000003u
#define VAYU_HFI_VPU5_BUF_INTERNAL_PERSIST              0x00000004u
#define VAYU_HFI_VPU5_BUF_INTERNAL_PERSIST_1            0x00000005u
#define VAYU_HFI_VPU5_BUF_INTERNAL_SCRATCH              0x00000006u
#define VAYU_HFI_VPU5_BUF_INTERNAL_SCRATCH_1            0x00000007u
#define VAYU_HFI_VPU5_BUF_INTERNAL_SCRATCH_2            0x00000008u
#define VAYU_HFI_VPU5_BUF_INTERNAL_RECON                0x00000009u
#define VAYU_HFI_VPU5_BUF_EXTRADATA_OUTPUT              0x0000000au
#define VAYU_HFI_VPU5_BUF_EXTRADATA_OUTPUT2             0x0000000bu
#define VAYU_HFI_VPU5_BUF_EXTRADATA_INPUT               0x0000000cu
#define VAYU_HFI_VPU5_BUF_TYPE_MAX                      13u

/* Events (vidc_hfi_helper.h:76-77, vidc_hfi.h:20-23). */
#define VAYU_HFI_VPU5_EVENT_SYS_ERROR                   0x00000001u
#define VAYU_HFI_VPU5_EVENT_SESSION_ERROR               0x00000002u
#define VAYU_HFI_VPU5_EVENT_SEQ_CHANGED                 0x01000003u
#define VAYU_HFI_VPU5_EVENT_PROP_CHANGED                0x01000004u
#define VAYU_HFI_VPU5_EVENT_RELEASE_BUF_REF             0x01000006u

/* HFI Error Codes (vidc_hfi_helper.h:39-74, vidc_hfi.h:50-57). */
#define VAYU_HFI_VPU5_ERR_NONE                          0x00000000u
#define VAYU_HFI_VPU5_ERR_SYS_FATAL                     0x00000001u
#define VAYU_HFI_VPU5_ERR_SYS_INVALID_PARAM             0x00000002u
#define VAYU_HFI_VPU5_ERR_SYS_VERSION_MISMATCH          0x00000003u
#define VAYU_HFI_VPU5_ERR_SYS_INSUFF_RESOURCES          0x00000004u
#define VAYU_HFI_VPU5_ERR_SYS_MAX_SESSIONS              0x00000005u
#define VAYU_HFI_VPU5_ERR_SYS_UNSUPPORTED_CODEC         0x00000006u
#define VAYU_HFI_VPU5_ERR_SYS_SESSION_IN_USE            0x00000007u
#define VAYU_HFI_VPU5_ERR_SYS_SESSION_ID_OOR            0x00000008u
#define VAYU_HFI_VPU5_ERR_SYS_UNSUPPORTED_DOMAIN        0x00000009u
#define VAYU_HFI_VPU5_ERR_SYS_NOC_ERROR                 0x00000011u
#define VAYU_HFI_VPU5_ERR_SESS_FATAL                    0x00001001u
#define VAYU_HFI_VPU5_ERR_SESS_INVALID_PARAM            0x00001002u
#define VAYU_HFI_VPU5_ERR_SESS_BAD_POINTER              0x00001003u
#define VAYU_HFI_VPU5_ERR_SESS_INVALID_SESSION_ID       0x00001004u
#define VAYU_HFI_VPU5_ERR_SESS_INVALID_STREAM_ID        0x00001005u
#define VAYU_HFI_VPU5_ERR_SESS_INCORRECT_STATE          0x00001006u
#define VAYU_HFI_VPU5_ERR_SESS_UNSUPPORTED_PROP         0x00001007u
#define VAYU_HFI_VPU5_ERR_SESS_UNSUPPORTED_SETTING      0x00001008u
#define VAYU_HFI_VPU5_ERR_SESS_INSUFF_RESOURCES         0x00001009u
#define VAYU_HFI_VPU5_ERR_SESS_STREAM_STALLED           0x0000100au
#define VAYU_HFI_VPU5_ERR_SESS_STREAM_CORRUPT           0x0000100bu
#define VAYU_HFI_VPU5_ERR_SESS_ENC_OVERFLOW             0x0000100cu
#define VAYU_HFI_VPU5_ERR_SESS_UNSUPPORTED_STREAM       0x0000100du
#define VAYU_HFI_VPU5_ERR_SESS_CMDSIZE                  0x0000100eu
#define VAYU_HFI_VPU5_ERR_SESS_UNSUPPORT_CMD            0x0000100fu
#define VAYU_HFI_VPU5_ERR_SESS_UNSUPPORT_BUFTYPE        0x00001010u
#define VAYU_HFI_VPU5_ERR_SESS_BUFCOUNT_TOOSMALL        0x00001011u
#define VAYU_HFI_VPU5_ERR_SESS_INVALID_SCALE            0x00001012u
#define VAYU_HFI_VPU5_ERR_SESS_UPSCALE_UNSUP            0x00001013u
#define VAYU_HFI_VPU5_ERR_SESS_EBD_OUTPUT_PENDING       0x01001001u
#define VAYU_HFI_VPU5_ERR_SESS_SAME_STATE_OP            0x01001002u
#define VAYU_HFI_VPU5_ERR_SESS_SYNC_NOT_DETECTED        0x01001003u
#define VAYU_HFI_VPU5_ERR_SESS_START_CODE_NOT_FOUND     0x01001004u

/* SM8150 Venus linear NV12 hardware alignment rules (msm_media_info.h:918-1367). */
#define VAYU_VENUS_VPU5_NV12_Y_STRIDE_ALIGN             128u
#define VAYU_VENUS_VPU5_NV12_Y_SCANLINE_ALIGN           32u
#define VAYU_VENUS_VPU5_NV12_UV_STRIDE_ALIGN            128u
#define VAYU_VENUS_VPU5_NV12_UV_SCANLINE_ALIGN          16u
#define VAYU_VENUS_VPU5_NV12_TAIL_PAD                   4096u
#define VAYU_VENUS_VPU5_NV12_SIZE_ALIGN                 4096u

/* M2/M3 pipeline stages for exact failure attribution. */
enum vayu_hfi_vpu5_stage {
	VAYU_HFI_STAGE_NONE = 0,
	VAYU_HFI_STAGE_SYS_INIT = 1,
	VAYU_HFI_STAGE_SESSION_INIT = 2,
	VAYU_HFI_STAGE_SET_PROPERTIES = 3,
	VAYU_HFI_STAGE_GET_BUF_REQS = 4,
	VAYU_HFI_STAGE_SET_BUF_COUNTS = 5,
	VAYU_HFI_STAGE_SET_BUF_SIZE_MIN = 6,
	VAYU_HFI_STAGE_SET_INTERNAL_BUFS = 7,
	VAYU_HFI_STAGE_LOAD_RESOURCES = 8,
	VAYU_HFI_STAGE_START = 9,
	VAYU_HFI_STAGE_FTB = 10,
	VAYU_HFI_STAGE_ETB = 11,
	VAYU_HFI_STAGE_FBD = 12,
	VAYU_HFI_STAGE_FLUSH = 13,
	VAYU_HFI_STAGE_STOP = 14,
	VAYU_HFI_STAGE_RELEASE_RESOURCES = 15,
	VAYU_HFI_STAGE_SESSION_END = 16,
	VAYU_HFI_STAGE_RESET = 17
};

/* ---- Diagnostic String Decoders --------------------------------------------------------------- */

static inline const char *
vayu_hfi_vpu5_err_name(uint32_t err)
{
	switch (err) {
	case VAYU_HFI_VPU5_ERR_NONE:                    return "HFI_ERR_NONE";
	case VAYU_HFI_VPU5_ERR_SYS_FATAL:               return "HFI_ERR_SYS_FATAL";
	case VAYU_HFI_VPU5_ERR_SYS_INVALID_PARAM:       return "HFI_ERR_SYS_INVALID_PARAMETER";
	case VAYU_HFI_VPU5_ERR_SYS_VERSION_MISMATCH:    return "HFI_ERR_SYS_VERSION_MISMATCH";
	case VAYU_HFI_VPU5_ERR_SYS_INSUFF_RESOURCES:    return "HFI_ERR_SYS_INSUFFICIENT_RESOURCES";
	case VAYU_HFI_VPU5_ERR_SYS_MAX_SESSIONS:        return "HFI_ERR_SYS_MAX_SESSIONS_REACHED";
	case VAYU_HFI_VPU5_ERR_SYS_UNSUPPORTED_CODEC:   return "HFI_ERR_SYS_UNSUPPORTED_CODEC";
	case VAYU_HFI_VPU5_ERR_SYS_SESSION_IN_USE:      return "HFI_ERR_SYS_SESSION_IN_USE";
	case VAYU_HFI_VPU5_ERR_SYS_SESSION_ID_OOR:      return "HFI_ERR_SYS_SESSION_ID_OUT_OF_RANGE";
	case VAYU_HFI_VPU5_ERR_SYS_UNSUPPORTED_DOMAIN:  return "HFI_ERR_SYS_UNSUPPORTED_DOMAIN";
	case VAYU_HFI_VPU5_ERR_SYS_NOC_ERROR:           return "HFI_ERR_SYS_NOC_ERROR";
	case VAYU_HFI_VPU5_ERR_SESS_FATAL:              return "HFI_ERR_SESSION_FATAL";
	case VAYU_HFI_VPU5_ERR_SESS_INVALID_PARAM:      return "HFI_ERR_SESSION_INVALID_PARAMETER";
	case VAYU_HFI_VPU5_ERR_SESS_BAD_POINTER:        return "HFI_ERR_SESSION_BAD_POINTER";
	case VAYU_HFI_VPU5_ERR_SESS_INVALID_SESSION_ID: return "HFI_ERR_SESSION_INVALID_SESSION_ID";
	case VAYU_HFI_VPU5_ERR_SESS_INVALID_STREAM_ID:  return "HFI_ERR_SESSION_INVALID_STREAM_ID";
	case VAYU_HFI_VPU5_ERR_SESS_INCORRECT_STATE:    return "HFI_ERR_SESSION_INCORRECT_STATE_OPERATION";
	case VAYU_HFI_VPU5_ERR_SESS_UNSUPPORTED_PROP:   return "HFI_ERR_SESSION_UNSUPPORTED_PROPERTY";
	case VAYU_HFI_VPU5_ERR_SESS_UNSUPPORTED_SETTING:return "HFI_ERR_SESSION_UNSUPPORTED_SETTING";
	case VAYU_HFI_VPU5_ERR_SESS_INSUFF_RESOURCES:   return "HFI_ERR_SESSION_INSUFFICIENT_RESOURCES";
	case VAYU_HFI_VPU5_ERR_SESS_STREAM_STALLED:     return "HFI_ERR_SESSION_STREAM_CORRUPT_OUTPUT_STALLED";
	case VAYU_HFI_VPU5_ERR_SESS_STREAM_CORRUPT:     return "HFI_ERR_SESSION_STREAM_CORRUPT";
	case VAYU_HFI_VPU5_ERR_SESS_ENC_OVERFLOW:       return "HFI_ERR_SESSION_ENC_OVERFLOW";
	case VAYU_HFI_VPU5_ERR_SESS_UNSUPPORTED_STREAM: return "HFI_ERR_SESSION_UNSUPPORTED_STREAM";
	case VAYU_HFI_VPU5_ERR_SESS_CMDSIZE:            return "HFI_ERR_SESSION_CMDSIZE";
	case VAYU_HFI_VPU5_ERR_SESS_UNSUPPORT_CMD:      return "HFI_ERR_SESSION_UNSUPPORT_CMD";
	case VAYU_HFI_VPU5_ERR_SESS_UNSUPPORT_BUFTYPE:  return "HFI_ERR_SESSION_UNSUPPORT_BUFFERTYPE";
	case VAYU_HFI_VPU5_ERR_SESS_BUFCOUNT_TOOSMALL:  return "HFI_ERR_SESSION_BUFFERCOUNT_TOOSMALL";
	case VAYU_HFI_VPU5_ERR_SESS_INVALID_SCALE:      return "HFI_ERR_SESSION_INVALID_SCALE_FACTOR";
	case VAYU_HFI_VPU5_ERR_SESS_UPSCALE_UNSUP:      return "HFI_ERR_SESSION_UPSCALE_NOT_SUPPORTED";
	case VAYU_HFI_VPU5_ERR_SESS_EBD_OUTPUT_PENDING: return "HFI_ERR_SESSION_EBD_OUTPUT_PENDING";
	case VAYU_HFI_VPU5_ERR_SESS_SAME_STATE_OP:      return "HFI_ERR_SESSION_SAME_STATE_OPERATION";
	case VAYU_HFI_VPU5_ERR_SESS_SYNC_NOT_DETECTED:  return "HFI_ERR_SESSION_SYNC_FRAME_NOT_DETECTED";
	case VAYU_HFI_VPU5_ERR_SESS_START_CODE_NOT_FOUND:return "HFI_ERR_SESSION_START_CODE_NOT_FOUND";
	default:                                        return "HFI_ERR_UNKNOWN";
	}
}

static inline const char *
vayu_hfi_vpu5_msg_name(uint32_t pkt_type)
{
	switch (pkt_type) {
	case VAYU_HFI_VPU5_MSG_SYS_INIT_DONE:               return "MSG_SYS_INIT_DONE";
	case VAYU_HFI_VPU5_MSG_SYS_SESSION_INIT_DONE:       return "MSG_SYS_SESSION_INIT_DONE";
	case VAYU_HFI_VPU5_MSG_SYS_SESSION_END_DONE:        return "MSG_SYS_SESSION_END_DONE";
	case VAYU_HFI_VPU5_MSG_SYS_PROPERTY_INFO:           return "MSG_SYS_PROPERTY_INFO";
	case VAYU_HFI_VPU5_MSG_EVENT_NOTIFY:                return "MSG_EVENT_NOTIFY";
	case VAYU_HFI_VPU5_MSG_SYS_PING_ACK:                return "MSG_SYS_PING_ACK";
	case VAYU_HFI_VPU5_MSG_SESSION_LOAD_RESOURCES_DONE: return "MSG_SESSION_LOAD_RESOURCES_DONE";
	case VAYU_HFI_VPU5_MSG_SESSION_START_DONE:          return "MSG_SESSION_START_DONE";
	case VAYU_HFI_VPU5_MSG_SESSION_STOP_DONE:           return "MSG_SESSION_STOP_DONE";
	case VAYU_HFI_VPU5_MSG_SESSION_FLUSH_DONE:          return "MSG_SESSION_FLUSH_DONE";
	case VAYU_HFI_VPU5_MSG_SESSION_EMPTY_BUFFER_DONE:   return "MSG_SESSION_EMPTY_BUFFER_DONE";
	case VAYU_HFI_VPU5_MSG_SESSION_FILL_BUFFER_DONE:    return "MSG_SESSION_FILL_BUFFER_DONE";
	case VAYU_HFI_VPU5_MSG_SESSION_PROPERTY_INFO:       return "MSG_SESSION_PROPERTY_INFO";
	case VAYU_HFI_VPU5_MSG_SESSION_RELEASE_RESOURCES_DONE: return "MSG_SESSION_RELEASE_RESOURCES_DONE";
	default:                                            return "MSG_UNKNOWN";
	}
}

static inline const char *
vayu_hfi_vpu5_event_name(uint32_t event_id)
{
	switch (event_id) {
	case VAYU_HFI_VPU5_EVENT_SYS_ERROR:         return "EVT_SYS_ERROR";
	case VAYU_HFI_VPU5_EVENT_SESSION_ERROR:     return "EVT_SESSION_ERROR";
	case VAYU_HFI_VPU5_EVENT_SEQ_CHANGED:       return "EVT_SEQ_CHANGED";
	case VAYU_HFI_VPU5_EVENT_PROP_CHANGED:      return "EVT_PROP_CHANGED";
	case VAYU_HFI_VPU5_EVENT_RELEASE_BUF_REF:   return "EVT_RELEASE_BUF_REF";
	default:                                    return "EVT_UNKNOWN";
	}
}

static inline const char *
vayu_hfi_vpu5_stage_name(uint32_t stage)
{
	switch (stage) {
	case VAYU_HFI_STAGE_NONE:               return "NONE";
	case VAYU_HFI_STAGE_SYS_INIT:           return "SYS_INIT";
	case VAYU_HFI_STAGE_SESSION_INIT:       return "SESSION_INIT";
	case VAYU_HFI_STAGE_SET_PROPERTIES:     return "SET_PROPERTIES";
	case VAYU_HFI_STAGE_GET_BUF_REQS:       return "GET_BUF_REQS";
	case VAYU_HFI_STAGE_SET_BUF_COUNTS:     return "SET_BUF_COUNTS";
	case VAYU_HFI_STAGE_SET_BUF_SIZE_MIN:   return "SET_BUF_SIZE_MIN";
	case VAYU_HFI_STAGE_SET_INTERNAL_BUFS:  return "SET_INTERNAL_BUFS";
	case VAYU_HFI_STAGE_LOAD_RESOURCES:     return "LOAD_RESOURCES";
	case VAYU_HFI_STAGE_START:              return "START";
	case VAYU_HFI_STAGE_FTB:                return "FTB";
	case VAYU_HFI_STAGE_ETB:                return "ETB";
	case VAYU_HFI_STAGE_FBD:                return "FBD";
	case VAYU_HFI_STAGE_FLUSH:              return "FLUSH";
	case VAYU_HFI_STAGE_STOP:               return "STOP";
	case VAYU_HFI_STAGE_RELEASE_RESOURCES:  return "RELEASE_RESOURCES";
	case VAYU_HFI_STAGE_SESSION_END:        return "SESSION_END";
	case VAYU_HFI_STAGE_RESET:              return "RESET";
	default:                                return "UNKNOWN";
	}
}

/* ---- VPU5 Protocol Safety Predicates ---------------------------------------------------------- */

/*
 * Properties proven unsupported/absent on SM8150 VPU5 ("14:VIDEO.IR.1.2-00065-PROD-4"):
 *   - 0x02006007 (HFI_PROPERTY_CONFIG_VENC_MAX_BITRATE): absent from vidc_hfi_helper.h
 *     and hfi_packetization.c in vayu-r-oss; sending it triggers HFI_EVENT_SESSION_ERROR.
 *   - 0x00001002 (HFI_PROPERTY_PARAM_UNCOMPRESSED_PLANE_ACTUAL_INFO): no-op in vayu-r-oss
 *     (hfi_packetization.c:1084); firmware derives linear NV12 128x32 layout natively.
 */
static inline bool
vayu_hfi_vpu5_prop_is_unsupported(uint32_t prop)
{
	return prop == VAYU_HFI_VPU5_PROP_CONFIG_VENC_MAX_BITRATE_DEAD ||
	       prop == VAYU_HFI_VPU5_PROP_PARAM_PLANE_ACTUAL_INFO_DEAD;
}

/*
 * HFI_CMD_SYS_PING (0x00210002) is proven rejected on "14:VIDEO.IR.1.2-00065-PROD-4"
 * (i27_f45_5140.log:9587: EVENT_NOTIFY session=0xbeef event=0x2 data=0x1004).
 */
static inline bool
vayu_hfi_vpu5_cmd_is_unsupported(uint32_t cmd)
{
	return cmd == VAYU_HFI_VPU5_CMD_SYS_PING;
}

/*
 * In SM8150 VPU5 HFI_BUFFER_MODE_DYNAMIC (the sole mode in vidc_hfi.h:60),
 * HFI_CMD_SESSION_SET_BUFFERS is ONLY legal for firmware internal scratch/persist
 * buffers (types 4..8). INPUT/OUTPUT buffers are passed dynamically in ETB/FTB,
 * with counts/sizes declared via BUFFER_COUNT_ACTUAL and BUFFER_SIZE_MINIMUM.
 */
static inline bool
vayu_hfi_vpu5_buf_type_uses_set_buffers(uint32_t buf_type)
{
	return buf_type == VAYU_HFI_VPU5_BUF_INTERNAL_PERSIST ||
	       buf_type == VAYU_HFI_VPU5_BUF_INTERNAL_PERSIST_1 ||
	       buf_type == VAYU_HFI_VPU5_BUF_INTERNAL_SCRATCH ||
	       buf_type == VAYU_HFI_VPU5_BUF_INTERNAL_SCRATCH_1 ||
	       buf_type == VAYU_HFI_VPU5_BUF_INTERNAL_SCRATCH_2;
}

/* ---- SM8150 VPU5 NV12 Linear Geometry & Repacker (msm_media_info.h) --------------------------- */

static inline bool
vayu_venus_vpu5_align_up(uint32_t val, uint32_t align, uint32_t *out)
{
	uint64_t a, res;

	if (out == NULL || align == 0u || (align & (align - 1u)) != 0u) {
		return false;
	}
	a = (uint64_t)align;
	res = ((uint64_t)val + (a - 1ull)) & ~(a - 1ull);
	if (res > 0xffffffffull) {
		return false;
	}
	*out = (uint32_t)res;
	return true;
}

struct vayu_venus_vpu5_nv12_geom {
	uint32_t width;
	uint32_t height;
	uint32_t y_stride;
	uint32_t y_scanlines;
	uint32_t uv_stride;
	uint32_t uv_scanlines;
	uint32_t uv_offset;
	uint32_t y_plane_bytes;
	uint32_t uv_plane_bytes;
	uint32_t total_bytes;
};

static inline bool
vayu_venus_vpu5_nv12_geometry(uint32_t width, uint32_t height,
    struct vayu_venus_vpu5_nv12_geom *out)
{
	uint32_t ys = 0u, ysc = 0u, uvs = 0u, uvsc = 0u, total = 0u;
	uint64_t yp, uvp, sum;

	if (out == NULL || width < 16u || height < 16u ||
	    width > 8192u || height > 4320u ||
	    (width & 1u) != 0u || (height & 1u) != 0u) {
		return false;
	}
	if (!vayu_venus_vpu5_align_up(width, VAYU_VENUS_VPU5_NV12_Y_STRIDE_ALIGN, &ys) ||
	    !vayu_venus_vpu5_align_up(height, VAYU_VENUS_VPU5_NV12_Y_SCANLINE_ALIGN, &ysc) ||
	    !vayu_venus_vpu5_align_up(width, VAYU_VENUS_VPU5_NV12_UV_STRIDE_ALIGN, &uvs) ||
	    !vayu_venus_vpu5_align_up(height / 2u, VAYU_VENUS_VPU5_NV12_UV_SCANLINE_ALIGN, &uvsc)) {
		return false;
	}
	yp = (uint64_t)ys * (uint64_t)ysc;
	uvp = (uint64_t)uvs * (uint64_t)uvsc + (uint64_t)VAYU_VENUS_VPU5_NV12_TAIL_PAD;
	sum = yp + uvp;
	if (yp > 0xffffffffull || uvp > 0xffffffffull || sum > 0x7fffffff0ull) {
		return false;
	}
	if (!vayu_venus_vpu5_align_up((uint32_t)sum, VAYU_VENUS_VPU5_NV12_SIZE_ALIGN, &total)) {
		return false;
	}
	out->width = width;
	out->height = height;
	out->y_stride = ys;
	out->y_scanlines = ysc;
	out->uv_stride = uvs;
	out->uv_scanlines = uvsc;
	out->uv_offset = (uint32_t)yp;
	out->y_plane_bytes = (uint32_t)yp;
	out->uv_plane_bytes = (uint32_t)uvp;
	out->total_bytes = total;
	return true;
}

static inline bool
vayu_venus_vpu5_nv12_is_direct(uint32_t src_stride_y, uint32_t src_stride_uv,
    uint32_t src_scanlines, const struct vayu_venus_vpu5_nv12_geom *geom)
{
	if (geom == NULL) {
		return false;
	}
	return src_stride_y == geom->y_stride &&
	       src_stride_uv == geom->uv_stride &&
	       src_scanlines == geom->y_scanlines;
}

/*
 * Freestanding NV12 linear repacker: converts packed/strided caller NV12
 * (src_stride_y, src_scanlines, src_stride_uv) into SM8150 Venus 128x32 aligned
 * NV12 DMA layout with neutral padding (Y padding=16, UV padding=128, tail=0).
 */
static inline bool
vayu_venus_vpu5_repack_nv12(uint8_t *dst, uint32_t dst_cap,
    const uint8_t *src, uint32_t src_len,
    uint32_t src_stride_y, uint32_t src_stride_uv, uint32_t src_scanlines,
    const struct vayu_venus_vpu5_nv12_geom *geom)
{
	uint64_t src_y_bytes, src_uv_bytes, src_need;
	uint32_t uv_h;

	if (dst == NULL || src == NULL || geom == NULL) {
		return false;
	}
	if (dst_cap < geom->total_bytes) {
		return false;
	}
	if (src_stride_y < geom->width || src_stride_uv < geom->width ||
	    src_scanlines < geom->height) {
		return false;
	}
	uv_h = geom->height / 2u;
	src_y_bytes = (uint64_t)src_stride_y * (uint64_t)src_scanlines;
	src_uv_bytes = (uint64_t)src_stride_uv * (uint64_t)uv_h;
	if (src_y_bytes > UINT64_MAX - src_uv_bytes) {
		return false;
	}
	src_need = src_y_bytes + src_uv_bytes;
	if ((uint64_t)src_len < src_need) {
		return false;
	}

	/* Y plane rows [0..height-1], with right-edge stride padding. */
	for (uint32_t r = 0u; r < geom->height; r++) {
		const uint8_t *srow = src + (size_t)r * (size_t)src_stride_y;
		uint8_t *drow = dst + (size_t)r * (size_t)geom->y_stride;
		uint8_t edge = srow[geom->width - 1u];

		for (uint32_t c = 0u; c < geom->width; c++) {
			drow[c] = srow[c];
		}
		for (uint32_t c = geom->width; c < geom->y_stride; c++) {
			drow[c] = edge;
		}
	}
	/* Y scanline padding rows [height..y_scanlines-1]. */
	for (uint32_t r = geom->height; r < geom->y_scanlines; r++) {
		uint8_t *drow = dst + (size_t)r * (size_t)geom->y_stride;

		for (uint32_t c = 0u; c < geom->y_stride; c++) {
			drow[c] = 16u;
		}
	}

	/* UV plane rows [0..height/2-1], starting at exact uv_offset = y_stride * y_scanlines. */
	{
		const uint8_t *suv = src + (size_t)src_y_bytes;
		uint8_t *duv = dst + (size_t)geom->uv_offset;

		for (uint32_t r = 0u; r < uv_h; r++) {
			const uint8_t *srow = suv + (size_t)r * (size_t)src_stride_uv;
			uint8_t *drow = duv + (size_t)r * (size_t)geom->uv_stride;

			for (uint32_t c = 0u; c < geom->width; c++) {
				drow[c] = srow[c];
			}
			for (uint32_t c = geom->width; c < geom->uv_stride; c++) {
				drow[c] = 128u;
			}
		}
		for (uint32_t r = uv_h; r < geom->uv_scanlines; r++) {
			uint8_t *drow = duv + (size_t)r * (size_t)geom->uv_stride;

			for (uint32_t c = 0u; c < geom->uv_stride; c++) {
				drow[c] = 128u;
			}
		}
		/* Zero trailing 4 KiB tail padding to total_bytes. */
		{
			uint32_t tail_off = geom->uv_offset + geom->uv_stride * geom->uv_scanlines;

			for (uint32_t i = tail_off; i < geom->total_bytes; i++) {
				dst[i] = 0u;
			}
		}
	}
	return true;
}

/* Freestanding NV12 gradient generator directly in SM8150 128x32 Venus layout. */
static inline bool
vayu_venus_vpu5_fill_gradient_nv12(uint8_t *dst, uint32_t dst_cap, uint32_t frame_idx,
    const struct vayu_venus_vpu5_nv12_geom *geom)
{
	uint32_t uv_h;

	if (dst == NULL || geom == NULL || dst_cap < geom->total_bytes) {
		return false;
	}
	uv_h = geom->height / 2u;
	for (uint32_t r = 0u; r < geom->height; r++) {
		uint32_t tilt = (r * 16u) / geom->height;
		uint8_t *line = dst + (size_t)r * (size_t)geom->y_stride;
		uint32_t shift = (frame_idx * 7u) & 0x3fu;

		for (uint32_t c = 0u; c < geom->width; c++) {
			uint32_t v = 16u + (c * 200u) / (geom->width > 1u ? geom->width - 1u : 1u) +
			    tilt + shift;
			line[c] = (uint8_t)(v > 235u ? 235u : v);
		}
		for (uint32_t c = geom->width; c < geom->y_stride; c++) {
			line[c] = line[geom->width - 1u];
		}
	}
	for (uint32_t r = geom->height; r < geom->y_scanlines; r++) {
		uint8_t *line = dst + (size_t)r * (size_t)geom->y_stride;
		for (uint32_t c = 0u; c < geom->y_stride; c++) {
			line[c] = 16u;
		}
	}
	{
		uint8_t *duv = dst + (size_t)geom->uv_offset;
		uint32_t uv_total_rows = geom->uv_scanlines;
		uint8_t chroma = (uint8_t)(128u + (frame_idx & 0x0fu));

		for (uint32_t r = 0u; r < uv_total_rows; r++) {
			uint8_t *line = duv + (size_t)r * (size_t)geom->uv_stride;
			uint8_t fill = r < uv_h ? chroma : 128u;
			for (uint32_t c = 0u; c < geom->uv_stride; c++) {
				line[c] = fill;
			}
		}
		{
			uint32_t tail_off = geom->uv_offset + geom->uv_stride * geom->uv_scanlines;
			for (uint32_t i = tail_off; i < geom->total_bytes; i++) {
				dst[i] = 0u;
			}
		}
	}
	return true;
}

/* ---- Exact SM8150 VPU5 HFI Packet Builders ---------------------------------------------------- */

/*
 * Optional SYS_UBWC_CONFIG (0x00000008, hfi_packetization.c:2112-2148).
 * NOTE: On SM8150 (vayu-r-oss msm_vidc_platform.c:769), default_data.ubwc_config == NULL,
 * so SM8150 does NOT need this packet; provided here for exact wire-format completeness.
 */
struct vayu_hfi_vpu5_ubwc_cfg {
	uint32_t override_bits;
	uint32_t max_channels;
	uint32_t mal_length;
	uint32_t highest_bank_bit;
	uint32_t bank_swzl_level;
	uint32_t reserved[2];
};

static inline uint32_t
vayu_hfi_vpu5_sys_ubwc_config(uint32_t *packet, uint32_t words,
    const struct vayu_hfi_vpu5_ubwc_cfg *cfg)
{
	/* size = 16 (hdr + prop_id) + 28 (7 u32 payload) = 44 bytes = 11 words. */
	if (packet == NULL || cfg == NULL || words < 11u) {
		return 0u;
	}
	packet[0] = 44u;
	packet[1] = VAYU_HFI_VPU5_CMD_SYS_SET_PROPERTY;
	packet[2] = 1u;
	packet[3] = VAYU_HFI_VPU5_PROP_SYS_UBWC_CONFIG;
	packet[4] = cfg->override_bits;
	packet[5] = cfg->max_channels;
	packet[6] = cfg->mal_length;
	packet[7] = cfg->highest_bank_bit;
	packet[8] = cfg->bank_swzl_level;
	packet[9] = cfg->reserved[0];
	packet[10] = cfg->reserved[1];
	return 44u;
}

/* SYS_SESSION_INIT: {20, 0x00010007, session_id, domain, codec}. */
static inline uint32_t
vayu_hfi_vpu5_session_init(uint32_t *packet, uint32_t words, uint32_t session,
    uint32_t domain, uint32_t codec)
{
	if (packet == NULL || words < 5u || session == 0u) {
		return 0u;
	}
	if (domain != VAYU_HFI_VPU5_DOMAIN_ENC && domain != VAYU_HFI_VPU5_DOMAIN_DEC) {
		return 0u;
	}
	if (codec != VAYU_HFI_VPU5_CODEC_H264 && codec != VAYU_HFI_VPU5_CODEC_HEVC) {
		return 0u;
	}
	packet[0] = 20u;
	packet[1] = VAYU_HFI_VPU5_CMD_SYS_SESSION_INIT;
	packet[2] = session;
	packet[3] = domain;
	packet[4] = codec;
	return 20u;
}

/*
 * SESSION_SET_PROPERTY (single property):
 * {20 + 4*count, 0x00011001, session, 1, property, values[0..count-1]}.
 * Explicitly refuses properties proven unsupported on SM8150 VPU5!
 */
static inline uint32_t
vayu_hfi_vpu5_session_set_prop(uint32_t *packet, uint32_t words, uint32_t session,
    uint32_t property, const uint32_t *values, uint32_t count)
{
	uint32_t size;

	if (packet == NULL || session == 0u || count > 10u ||
	    (count != 0u && values == NULL)) {
		return 0u;
	}
	if (vayu_hfi_vpu5_prop_is_unsupported(property)) {
		return 0u;
	}
	size = 20u + 4u * count;
	if (words < size / 4u) {
		return 0u;
	}
	packet[0] = size;
	packet[1] = VAYU_HFI_VPU5_CMD_SESSION_SET_PROPERTY;
	packet[2] = session;
	packet[3] = 1u;
	packet[4] = property;
	for (uint32_t i = 0u; i < count; i++) {
		packet[5u + i] = values[i];
	}
	return size;
}

static inline uint32_t
vayu_hfi_vpu5_session_frame_size(uint32_t *packet, uint32_t words, uint32_t session,
    uint32_t buffer_type, uint32_t width, uint32_t height)
{
	const uint32_t vals[3] = { buffer_type, width, height };

	if (width < 16u || height < 16u || (width & 1u) != 0u || (height & 1u) != 0u) {
		return 0u;
	}
	return vayu_hfi_vpu5_session_set_prop(packet, words, session,
	    VAYU_HFI_VPU5_PROP_PARAM_FRAME_SIZE, vals, 3u);
}

static inline uint32_t
vayu_hfi_vpu5_session_color_format(uint32_t *packet, uint32_t words, uint32_t session,
    uint32_t buffer_type, uint32_t format)
{
	const uint32_t vals[2] = { buffer_type, format };

	return vayu_hfi_vpu5_session_set_prop(packet, words, session,
	    VAYU_HFI_VPU5_PROP_PARAM_UNCOMP_FMT_SELECT, vals, 2u);
}

static inline uint32_t
vayu_hfi_vpu5_session_work_route(uint32_t *packet, uint32_t words, uint32_t session,
    uint32_t work_route)
{
	if (work_route != VAYU_HFI_VPU5_WORK_ROUTE_1 &&
	    work_route != VAYU_HFI_VPU5_WORK_ROUTE_2) {
		return 0u;
	}
	return vayu_hfi_vpu5_session_set_prop(packet, words, session,
	    VAYU_HFI_VPU5_PROP_PARAM_WORK_ROUTE, &work_route, 1u);
}

static inline uint32_t
vayu_hfi_vpu5_session_work_mode(uint32_t *packet, uint32_t words, uint32_t session,
    uint32_t work_mode)
{
	if (work_mode != VAYU_HFI_VPU5_WORK_MODE_1 &&
	    work_mode != VAYU_HFI_VPU5_WORK_MODE_2) {
		return 0u;
	}
	return vayu_hfi_vpu5_session_set_prop(packet, words, session,
	    VAYU_HFI_VPU5_PROP_PARAM_WORK_MODE, &work_mode, 1u);
}

static inline uint32_t
vayu_hfi_vpu5_session_frame_rate(uint32_t *packet, uint32_t words, uint32_t session,
    uint32_t buffer_type, uint32_t fps)
{
	const uint32_t vals[2] = { buffer_type, fps << 16 };

	if (fps == 0u || fps > 240u) {
		return 0u;
	}
	return vayu_hfi_vpu5_session_set_prop(packet, words, session,
	    VAYU_HFI_VPU5_PROP_CONFIG_FRAME_RATE, vals, 2u);
}

static inline uint32_t
vayu_hfi_vpu5_session_profile_level(uint32_t *packet, uint32_t words, uint32_t session,
    uint32_t codec)
{
	uint32_t vals[2];

	if (codec == VAYU_HFI_VPU5_CODEC_HEVC) {
		vals[0] = VAYU_HFI_VPU5_HEVC_PROFILE_MAIN;
		vals[1] = VAYU_HFI_VPU5_HEVC_LEVEL_51;
	} else if (codec == VAYU_HFI_VPU5_CODEC_H264) {
		vals[0] = VAYU_HFI_VPU5_H264_PROFILE_HIGH;
		vals[1] = VAYU_HFI_VPU5_H264_LEVEL_51;
	} else {
		return 0u;
	}
	return vayu_hfi_vpu5_session_set_prop(packet, words, session,
	    VAYU_HFI_VPU5_PROP_PARAM_PROFILE_LEVEL_CURRENT, vals, 2u);
}

static inline uint32_t
vayu_hfi_vpu5_session_rate_control(uint32_t *packet, uint32_t words, uint32_t session,
    uint32_t rc_mode)
{
	return vayu_hfi_vpu5_session_set_prop(packet, words, session,
	    VAYU_HFI_VPU5_PROP_PARAM_VENC_RATE_CONTROL, &rc_mode, 1u);
}

/*
 * CONFIG_VENC_TARGET_BITRATE: {bitrate, MSM_VIDC_ALL_LAYER_ID (0xFF)}
 * (msm_venc.c:1531, msm_vidc_utils.h:374).
 */
static inline uint32_t
vayu_hfi_vpu5_session_target_bitrate(uint32_t *packet, uint32_t words, uint32_t session,
    uint32_t bitrate)
{
	const uint32_t vals[2] = { bitrate, VAYU_HFI_VPU5_ALL_LAYER_ID };

	if (bitrate == 0u) {
		return 0u;
	}
	return vayu_hfi_vpu5_session_set_prop(packet, words, session,
	    VAYU_HFI_VPU5_PROP_CONFIG_VENC_TARGET_BITRATE, vals, 2u);
}

static inline uint32_t
vayu_hfi_vpu5_session_sync_hdr(uint32_t *packet, uint32_t words, uint32_t session,
    uint32_t enable)
{
	uint32_t v = enable != 0u ? 1u : 0u;

	return vayu_hfi_vpu5_session_set_prop(packet, words, session,
	    VAYU_HFI_VPU5_PROP_CONFIG_VENC_SYNC_SEQ_HDR, &v, 1u);
}

static inline uint32_t
vayu_hfi_vpu5_session_idr_period(uint32_t *packet, uint32_t words, uint32_t session,
    uint32_t idr_period)
{
	if (idr_period == 0u) {
		idr_period = 1u;
	}
	return vayu_hfi_vpu5_session_set_prop(packet, words, session,
	    VAYU_HFI_VPU5_PROP_CONFIG_VENC_IDR_PERIOD, &idr_period, 1u);
}

static inline uint32_t
vayu_hfi_vpu5_session_intra_period(uint32_t *packet, uint32_t words, uint32_t session,
    uint32_t pframes, uint32_t bframes)
{
	const uint32_t vals[2] = { pframes, bframes };

	return vayu_hfi_vpu5_session_set_prop(packet, words, session,
	    VAYU_HFI_VPU5_PROP_CONFIG_VENC_INTRA_PERIOD, vals, 2u);
}

static inline uint32_t
vayu_hfi_vpu5_session_request_sync_frame(uint32_t *packet, uint32_t words, uint32_t session)
{
	return vayu_hfi_vpu5_session_set_prop(packet, words, session,
	    VAYU_HFI_VPU5_PROP_CONFIG_VENC_REQ_SYNC_FRAME, NULL, 0u);
}

/*
 * HFI_PROPERTY_PARAM_BUFFER_COUNT_ACTUAL (0x00201001, vidc_hfi.h:240-244):
 *   struct hfi_buffer_count_actual { u32 buffer_type; u32 buffer_count_actual; u32 buffer_count_min_host; };
 * Total size = 20 + 12 = 32 bytes (8 words).
 */
static inline uint32_t
vayu_hfi_vpu5_session_buffer_count_actual(uint32_t *packet, uint32_t words, uint32_t session,
    uint32_t buffer_type, uint32_t count_actual, uint32_t count_min_host)
{
	const uint32_t vals[3] = { buffer_type, count_actual, count_min_host };

	if (count_actual == 0u || count_min_host == 0u || count_actual < count_min_host) {
		return 0u;
	}
	return vayu_hfi_vpu5_session_set_prop(packet, words, session,
	    VAYU_HFI_VPU5_PROP_PARAM_BUFFER_COUNT_ACTUAL, vals, 3u);
}

/*
 * HFI_PROPERTY_PARAM_BUFFER_SIZE_MINIMUM (0x0020100c, vidc_hfi.h:246-249):
 *   struct hfi_buffer_size_minimum { u32 buffer_type; u32 buffer_size; };
 * Total size = 20 + 8 = 28 bytes (7 words).
 */
static inline uint32_t
vayu_hfi_vpu5_session_buffer_size_minimum(uint32_t *packet, uint32_t words, uint32_t session,
    uint32_t buffer_type, uint32_t buffer_size)
{
	const uint32_t vals[2] = { buffer_type, buffer_size };

	if (buffer_size == 0u) {
		return 0u;
	}
	return vayu_hfi_vpu5_session_set_prop(packet, words, session,
	    VAYU_HFI_VPU5_PROP_PARAM_BUFFER_SIZE_MINIMUM, vals, 2u);
}

/*
 * HFI_CMD_SESSION_SET_BUFFERS for ONE firmware internal buffer (SCRATCH* / PERSIST*).
 * Explicitly rejects INPUT/OUTPUT/OUTPUT2/RECON in VPU5 dynamic buffer mode!
 * Size = 36 bytes (9 words), matching hfi_packetization.c:693-699.
 */
static inline uint32_t
vayu_hfi_vpu5_session_set_internal_buffer(uint32_t *packet, uint32_t words, uint32_t session,
    uint32_t buffer_type, uint32_t buffer_size, uint32_t device_addr)
{
	if (packet == NULL || words < 9u || session == 0u ||
	    buffer_size == 0u || device_addr == 0u) {
		return 0u;
	}
	if (!vayu_hfi_vpu5_buf_type_uses_set_buffers(buffer_type)) {
		return 0u;
	}
	packet[0] = 36u;
	packet[1] = VAYU_HFI_VPU5_CMD_SESSION_SET_BUFFERS;
	packet[2] = session;
	packet[3] = buffer_type;
	packet[4] = buffer_size;
	packet[5] = 0u;             /* extra_data_size */
	packet[6] = buffer_size;    /* min_buffer_size */
	packet[7] = 1u;             /* num_buffers */
	packet[8] = device_addr;    /* rg_buffer_info[0] */
	return 36u;
}

/*
 * Uncompressed encoder ETB: struct hfi_cmd_session_empty_buffer_uncompressed_plane0_packet
 * (vidc_hfi.h:429-446): 16 words = 64 bytes.
 *   [9] = alloc_len, [10] = filled_len, [11] = offset (exact vidc_hfi.h order!).
 */
static inline uint32_t
vayu_hfi_vpu5_session_etb_uncompressed(uint32_t *packet, uint32_t words, uint32_t session,
    uint64_t pts_us, uint32_t flags, uint32_t alloc_len, uint32_t filled_len,
    uint32_t offset, uint32_t input_tag, uint32_t address)
{
	if (packet == NULL || words < 16u || session == 0u ||
	    address == 0u || alloc_len == 0u) {
		return 0u;
	}
	if (offset > alloc_len || filled_len > alloc_len - offset) {
		return 0u;
	}
	packet[0] = 64u;
	packet[1] = VAYU_HFI_VPU5_CMD_SESSION_EMPTY_BUFFER;
	packet[2] = session;
	packet[3] = 0u;                                 /* view_id */
	packet[4] = (uint32_t)(pts_us >> 32);           /* time_stamp_hi */
	packet[5] = (uint32_t)(pts_us & 0xffffffffu);   /* time_stamp_lo */
	packet[6] = flags;
	packet[7] = 0u;                                 /* mark_target */
	packet[8] = 0u;                                 /* mark_data */
	packet[9] = alloc_len;
	packet[10] = filled_len;
	packet[11] = offset;
	packet[12] = input_tag;
	packet[13] = address;                           /* packet_buffer */
	packet[14] = 0u;                                /* extra_data_buffer */
	packet[15] = 0u;                                /* rgData[0] */
	return 64u;
}

/*
 * Compressed decoder ETB: struct hfi_cmd_session_empty_buffer_compressed_packet
 * (vidc_hfi.h:411-428): 15 words = 60 bytes (includes extra_data_buffer at [13]!).
 *   [8] = offset, [9] = alloc_len, [10] = filled_len (exact vidc_hfi.h order!).
 */
static inline uint32_t
vayu_hfi_vpu5_session_etb_compressed(uint32_t *packet, uint32_t words, uint32_t session,
    uint64_t pts_us, uint32_t flags, uint32_t offset, uint32_t alloc_len,
    uint32_t filled_len, uint32_t input_tag, uint32_t address)
{
	if (packet == NULL || words < 15u || session == 0u ||
	    address == 0u || alloc_len == 0u) {
		return 0u;
	}
	if (offset > alloc_len || filled_len > alloc_len - offset) {
		return 0u;
	}
	packet[0] = 60u;
	packet[1] = VAYU_HFI_VPU5_CMD_SESSION_EMPTY_BUFFER;
	packet[2] = session;
	packet[3] = (uint32_t)(pts_us >> 32);
	packet[4] = (uint32_t)(pts_us & 0xffffffffu);
	packet[5] = flags;
	packet[6] = 0u;                                 /* mark_target */
	packet[7] = 0u;                                 /* mark_data */
	packet[8] = offset;
	packet[9] = alloc_len;
	packet[10] = filled_len;
	packet[11] = input_tag;
	packet[12] = address;                           /* packet_buffer */
	packet[13] = 0u;                                /* extra_data_buffer */
	packet[14] = 0u;                                /* rgData[0] */
	return 60u;
}

/*
 * FTB: struct hfi_cmd_session_fill_buffer_packet (vidc_hfi.h:466-478): 11 words = 44 bytes.
 */
static inline uint32_t
vayu_hfi_vpu5_session_ftb(uint32_t *packet, uint32_t words, uint32_t session,
    uint32_t stream_id, uint32_t address, uint32_t alloc_len, uint32_t output_tag)
{
	if (packet == NULL || words < 11u || session == 0u ||
	    address == 0u || alloc_len == 0u) {
		return 0u;
	}
	packet[0] = 44u;
	packet[1] = VAYU_HFI_VPU5_CMD_SESSION_FILL_BUFFER;
	packet[2] = session;
	packet[3] = stream_id;
	packet[4] = 0u;                                 /* offset */
	packet[5] = alloc_len;
	packet[6] = 0u;                                 /* filled_len */
	packet[7] = output_tag;
	packet[8] = address;                            /* packet_buffer */
	packet[9] = 0u;                                 /* extra_data_buffer */
	packet[10] = 0u;                                /* rgData[0] = extradata_size */
	return 44u;
}

/* ---- Exact BUFFER_REQUIREMENTS Parser & Count Planner (vidc_hfi.h:250-259) -------------------- */

/*
 * Exact 8-word struct hfi_buffer_requirements from vayu-r-oss vidc_hfi.h:250-259:
 *   [0] buffer_type
 *   [1] buffer_size
 *   [2] buffer_region_size
 *   [3] buffer_count_min
 *   [4] buffer_count_min_host
 *   [5] buffer_count_actual
 *   [6] contiguous
 *   [7] buffer_alignment
 */
struct vayu_hfi_vpu5_buf_req {
	uint32_t type;
	uint32_t size;
	uint32_t region_size;
	uint32_t count_min;
	uint32_t count_min_host;
	uint32_t count_actual;
	uint32_t contiguous;
	uint32_t alignment;
};

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct vayu_hfi_vpu5_buf_req) == 32u, "hfi_buffer_requirements must be 8 words");
#endif

static inline bool
vayu_hfi_vpu5_parse_buf_req(const uint32_t *data, uint32_t data_words, uint32_t index,
    struct vayu_hfi_vpu5_buf_req *out)
{
	uint64_t end_word;
	const uint32_t *w;

	if (data == NULL || out == NULL) {
		return false;
	}
	end_word = ((uint64_t)index + 1ull) * 8ull;
	if (end_word > (uint64_t)data_words) {
		return false;
	}
	w = &data[index * 8u];
	out->type = w[0];
	out->size = w[1];
	out->region_size = w[2];
	out->count_min = w[3];
	out->count_min_host = w[4];
	out->count_actual = w[5];
	out->contiguous = w[6];
	out->alignment = w[7];
	return true;
}

/*
 * Compute safe buffer count for firmware internal scratch/persist buffers:
 * handles firmware reporting count_min > 0 with count_actual == 0 (or size > 0 with both 0).
 */
static inline uint32_t
vayu_hfi_vpu5_internal_buf_count(const struct vayu_hfi_vpu5_buf_req *req, uint32_t max_count)
{
	uint32_t c;

	if (req == NULL || req->size == 0u || max_count == 0u) {
		return 0u;
	}
	c = req->count_actual;
	if (req->count_min > c) {
		c = req->count_min;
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
 * Compute safe port buffer count for INPUT / OUTPUT ports, returning both count_actual
 * and count_min_host suitable for HFI_PROPERTY_PARAM_BUFFER_COUNT_ACTUAL.
 */
static inline uint32_t
vayu_hfi_vpu5_port_buf_count(const struct vayu_hfi_vpu5_buf_req *req,
    uint32_t min_default, uint32_t max_count, uint32_t *out_min_host)
{
	uint32_t c = min_default;
	uint32_t mh = min_default;

	if (max_count == 0u) {
		if (out_min_host != NULL) {
			*out_min_host = 0u;
		}
		return 0u;
	}
	if (req != NULL) {
		if (req->count_min > mh) {
			mh = req->count_min;
		}
		if (req->count_min_host > mh) {
			mh = req->count_min_host;
		}
		if (req->count_actual > c) {
			c = req->count_actual;
		}
	}
	if (mh > c) {
		c = mh;
	}
	if (c > max_count) {
		c = max_count;
	}
	if (mh > c) {
		mh = c;
	}
	if (out_min_host != NULL) {
		*out_min_host = mh;
	}
	return c;
}

/* ---- Structured HFI Error Diagnostics & SYS vs SESSION Fault Isolation ------------------------ */

struct vayu_hfi_vpu5_diag {
	uint32_t stage;
	uint32_t msg_hdr;
	uint32_t msg_size;
	uint32_t session_id;
	uint32_t error_type;
	uint32_t event_id;
	uint32_t event_data1;
	uint32_t event_data2;
	bool     sys_fatal;
	bool     sess_error;
};

static inline void
vayu_hfi_vpu5_diag_reset(struct vayu_hfi_vpu5_diag *d, uint32_t stage)
{
	if (d == NULL) {
		return;
	}
	d->stage = stage;
	d->msg_hdr = 0u;
	d->msg_size = 0u;
	d->session_id = 0u;
	d->error_type = VAYU_HFI_VPU5_ERR_NONE;
	d->event_id = 0u;
	d->event_data1 = 0u;
	d->event_data2 = 0u;
	d->sys_fatal = false;
	d->sess_error = false;
}

/*
 * Classify an HFI_MSG_EVENT_NOTIFY into sys_fatal vs session-scoped sess_error.
 * Matches vayu-r-oss hfi_response_handler.c:425-464:
 *   - HFI_EVENT_SYS_ERROR (1): core-fatal -> sys_fatal = true
 *   - HFI_EVENT_SESSION_ERROR (2): session-scoped -> sess_error = true (core stays READY!)
 *     (non-fatal scale warnings 0x1012/0x1013 are ignored per hfi_response_handler.c:427-431)
 */
static inline bool
vayu_hfi_vpu5_record_event(struct vayu_hfi_vpu5_diag *d, uint32_t msg_size,
    uint32_t session_id, uint32_t event_id, uint32_t data1, uint32_t data2)
{
	if (d == NULL) {
		return false;
	}
	if (event_id == VAYU_HFI_VPU5_EVENT_SYS_ERROR) {
		d->msg_hdr = VAYU_HFI_VPU5_MSG_EVENT_NOTIFY;
		d->msg_size = msg_size;
		d->session_id = session_id;
		d->event_id = event_id;
		d->event_data1 = data1;
		d->event_data2 = data2;
		d->error_type = data1;
		d->sys_fatal = true;
		return true;
	}
	if (event_id == VAYU_HFI_VPU5_EVENT_SESSION_ERROR) {
		if (data1 == VAYU_HFI_VPU5_ERR_SESS_INVALID_SCALE ||
		    data1 == VAYU_HFI_VPU5_ERR_SESS_UPSCALE_UNSUP) {
			return false;
		}
		d->msg_hdr = VAYU_HFI_VPU5_MSG_EVENT_NOTIFY;
		d->msg_size = msg_size;
		d->session_id = session_id;
		d->event_id = event_id;
		d->event_data1 = data1;
		d->event_data2 = data2;
		d->error_type = data1;
		d->sess_error = true;
		return true;
	}
	return false;
}

static inline void
vayu_hfi_vpu5_record_msg_error(struct vayu_hfi_vpu5_diag *d, uint32_t stage,
    uint32_t msg_hdr, uint32_t msg_size, uint32_t session_id, uint32_t error_type)
{
	if (d == NULL) {
		return;
	}
	d->stage = stage;
	d->msg_hdr = msg_hdr;
	d->msg_size = msg_size;
	d->session_id = session_id;
	d->error_type = error_type;
	if (error_type == VAYU_HFI_VPU5_ERR_SYS_FATAL ||
	    error_type == VAYU_HFI_VPU5_ERR_SYS_NOC_ERROR) {
		d->sys_fatal = true;
	} else if (error_type != VAYU_HFI_VPU5_ERR_NONE) {
		d->sess_error = true;
	}
}

/*
 * Only SYS_ERROR or a hardware SMMU fault should latch /dev/vayu-venus into
 * VAYU_VENUS_STATE_FAULT (2). A session-scoped error closes the session cleanly
 * and leaves the healthy Venus ARM9 core READY for the next SESSION_OPEN!
 */
static inline bool
vayu_hfi_vpu5_should_fault_core(const struct vayu_hfi_vpu5_diag *d, bool smmu_fault)
{
	if (smmu_fault) {
		return true;
	}
	return d != NULL && d->sys_fatal;
}

/* ---- VPU5 M2/M3 Session State Machine (for kernel invariants & host verification) ------------- */

enum vayu_venus_m2_state {
	VAYU_M2_STATE_IDLE = 0,
	VAYU_M2_STATE_INIT_SENT = 1,
	VAYU_M2_STATE_OPEN = 2,
	VAYU_M2_STATE_PROPS_SET = 3,
	VAYU_M2_STATE_BUFREQS_OK = 4,
	VAYU_M2_STATE_BUFS_BOUND = 5,
	VAYU_M2_STATE_LOAD_SENT = 6,
	VAYU_M2_STATE_LOADED = 7,
	VAYU_M2_STATE_START_SENT = 8,
	VAYU_M2_STATE_STARTED = 9,
	VAYU_M2_STATE_ERROR_SESSION = 10,
	VAYU_M2_STATE_ERROR_SYS = 11
};

struct vayu_venus_vpu5_m2_fsm {
	uint32_t state;
	uint32_t session_id;
	uint32_t domain;
	uint32_t codec;
	uint32_t props_sent;
	uint32_t in_count;
	uint32_t out_count;
	uint32_t internal_count;
	uint32_t ftb_inflight;
	uint32_t etb_inflight;
	uint32_t frames_done;
	bool     core_ready;
	struct vayu_hfi_vpu5_diag diag;
};

static inline void
vayu_venus_m2_fsm_init(struct vayu_venus_vpu5_m2_fsm *f)
{
	if (f == NULL) {
		return;
	}
	f->state = VAYU_M2_STATE_IDLE;
	f->session_id = 0u;
	f->domain = 0u;
	f->codec = 0u;
	f->props_sent = 0u;
	f->in_count = 0u;
	f->out_count = 0u;
	f->internal_count = 0u;
	f->ftb_inflight = 0u;
	f->etb_inflight = 0u;
	f->frames_done = 0u;
	f->core_ready = true;
	vayu_hfi_vpu5_diag_reset(&f->diag, VAYU_HFI_STAGE_NONE);
}

static inline bool
vayu_venus_m2_fsm_send_init(struct vayu_venus_vpu5_m2_fsm *f, uint32_t sid,
    uint32_t domain, uint32_t codec)
{
	if (f == NULL || !f->core_ready || f->state != VAYU_M2_STATE_IDLE || sid == 0u) {
		return false;
	}
	if ((domain != VAYU_HFI_VPU5_DOMAIN_ENC && domain != VAYU_HFI_VPU5_DOMAIN_DEC) ||
	    (codec != VAYU_HFI_VPU5_CODEC_H264 && codec != VAYU_HFI_VPU5_CODEC_HEVC)) {
		return false;
	}
	vayu_hfi_vpu5_diag_reset(&f->diag, VAYU_HFI_STAGE_SESSION_INIT);
	f->session_id = sid;
	f->domain = domain;
	f->codec = codec;
	f->props_sent = 0u;
	f->in_count = 0u;
	f->out_count = 0u;
	f->internal_count = 0u;
	f->ftb_inflight = 0u;
	f->etb_inflight = 0u;
	f->state = VAYU_M2_STATE_INIT_SENT;
	return true;
}

static inline bool
vayu_venus_m2_fsm_on_init_done(struct vayu_venus_vpu5_m2_fsm *f, uint32_t sid, uint32_t err)
{
	if (f == NULL || f->state != VAYU_M2_STATE_INIT_SENT) {
		return false;
	}
	if (sid != f->session_id || err != VAYU_HFI_VPU5_ERR_NONE) {
		vayu_hfi_vpu5_record_msg_error(&f->diag, VAYU_HFI_STAGE_SESSION_INIT,
		    VAYU_HFI_VPU5_MSG_SYS_SESSION_INIT_DONE, 20u, sid,
		    err != 0u ? err : VAYU_HFI_VPU5_ERR_SESS_INVALID_SESSION_ID);
		f->state = f->diag.sys_fatal ? VAYU_M2_STATE_ERROR_SYS : VAYU_M2_STATE_ERROR_SESSION;
		if (f->diag.sys_fatal) {
			f->core_ready = false;
		}
		return false;
	}
	f->state = VAYU_M2_STATE_OPEN;
	return true;
}

static inline bool
vayu_venus_m2_fsm_set_prop(struct vayu_venus_vpu5_m2_fsm *f, uint32_t prop)
{
	if (f == NULL || (f->state != VAYU_M2_STATE_OPEN && f->state != VAYU_M2_STATE_PROPS_SET &&
	    f->state != VAYU_M2_STATE_BUFREQS_OK && f->state != VAYU_M2_STATE_STARTED)) {
		return false;
	}
	if (vayu_hfi_vpu5_prop_is_unsupported(prop)) {
		vayu_hfi_vpu5_record_event(&f->diag, 24u, f->session_id,
		    VAYU_HFI_VPU5_EVENT_SESSION_ERROR, VAYU_HFI_VPU5_ERR_SESS_UNSUPPORTED_PROP, prop);
		f->state = VAYU_M2_STATE_ERROR_SESSION;
		return false;
	}
	f->props_sent++;
	if (f->state == VAYU_M2_STATE_OPEN) {
		f->state = VAYU_M2_STATE_PROPS_SET;
	}
	return true;
}

static inline bool
vayu_venus_m2_fsm_on_bufreqs(struct vayu_venus_vpu5_m2_fsm *f)
{
	if (f == NULL || f->state != VAYU_M2_STATE_PROPS_SET || f->props_sent == 0u) {
		return false;
	}
	f->diag.stage = VAYU_HFI_STAGE_GET_BUF_REQS;
	f->state = VAYU_M2_STATE_BUFREQS_OK;
	return true;
}

static inline bool
vayu_venus_m2_fsm_bind_buffers(struct vayu_venus_vpu5_m2_fsm *f,
    uint32_t in_cnt, uint32_t out_cnt, uint32_t internal_cnt, bool used_static_io_setbuf)
{
	if (f == NULL || f->state != VAYU_M2_STATE_BUFREQS_OK) {
		return false;
	}
	if (used_static_io_setbuf) {
		vayu_hfi_vpu5_record_event(&f->diag, 24u, f->session_id,
		    VAYU_HFI_VPU5_EVENT_SESSION_ERROR, VAYU_HFI_VPU5_ERR_SESS_UNSUPPORT_BUFTYPE,
		    VAYU_HFI_VPU5_BUF_INPUT);
		f->state = VAYU_M2_STATE_ERROR_SESSION;
		return false;
	}
	if (in_cnt == 0u || out_cnt == 0u) {
		return false;
	}
	f->in_count = in_cnt;
	f->out_count = out_cnt;
	f->internal_count = internal_cnt;
	f->state = VAYU_M2_STATE_BUFS_BOUND;
	return true;
}

static inline bool
vayu_venus_m2_fsm_load_and_start(struct vayu_venus_vpu5_m2_fsm *f, uint32_t load_err,
    uint32_t start_err)
{
	if (f == NULL || f->state != VAYU_M2_STATE_BUFS_BOUND) {
		return false;
	}
	f->state = VAYU_M2_STATE_LOAD_SENT;
	if (load_err != VAYU_HFI_VPU5_ERR_NONE) {
		vayu_hfi_vpu5_record_msg_error(&f->diag, VAYU_HFI_STAGE_LOAD_RESOURCES,
		    VAYU_HFI_VPU5_MSG_SESSION_LOAD_RESOURCES_DONE, 16u, f->session_id, load_err);
		f->state = f->diag.sys_fatal ? VAYU_M2_STATE_ERROR_SYS : VAYU_M2_STATE_ERROR_SESSION;
		if (f->diag.sys_fatal) {
			f->core_ready = false;
		}
		return false;
	}
	f->state = VAYU_M2_STATE_LOADED;
	f->state = VAYU_M2_STATE_START_SENT;
	if (start_err != VAYU_HFI_VPU5_ERR_NONE) {
		vayu_hfi_vpu5_record_msg_error(&f->diag, VAYU_HFI_STAGE_START,
		    VAYU_HFI_VPU5_MSG_SESSION_START_DONE, 16u, f->session_id, start_err);
		f->state = f->diag.sys_fatal ? VAYU_M2_STATE_ERROR_SYS : VAYU_M2_STATE_ERROR_SESSION;
		if (f->diag.sys_fatal) {
			f->core_ready = false;
		}
		return false;
	}
	f->state = VAYU_M2_STATE_STARTED;
	return true;
}

static inline bool
vayu_venus_m2_fsm_on_event(struct vayu_venus_vpu5_m2_fsm *f, uint32_t event_id,
    uint32_t data1, uint32_t data2)
{
	if (f == NULL) {
		return false;
	}
	if (vayu_hfi_vpu5_record_event(&f->diag, 24u, f->session_id, event_id, data1, data2)) {
		if (f->diag.sys_fatal) {
			f->core_ready = false;
			f->state = VAYU_M2_STATE_ERROR_SYS;
		} else if (f->diag.sess_error) {
			f->state = VAYU_M2_STATE_ERROR_SESSION;
		}
		return true;
	}
	return false;
}

static inline bool
vayu_venus_m2_fsm_queue_ftb(struct vayu_venus_vpu5_m2_fsm *f)
{
	if (f == NULL || f->state != VAYU_M2_STATE_STARTED || f->ftb_inflight >= f->out_count) {
		return false;
	}
	f->ftb_inflight++;
	return true;
}

static inline bool
vayu_venus_m2_fsm_queue_etb(struct vayu_venus_vpu5_m2_fsm *f)
{
	if (f == NULL || f->state != VAYU_M2_STATE_STARTED || f->ftb_inflight == 0u ||
	    f->etb_inflight >= f->in_count) {
		return false;
	}
	f->etb_inflight++;
	return true;
}

static inline bool
vayu_venus_m2_fsm_on_fbd(struct vayu_venus_vpu5_m2_fsm *f, uint32_t err, uint32_t filled_len)
{
	if (f == NULL || f->state != VAYU_M2_STATE_STARTED || f->ftb_inflight == 0u) {
		return false;
	}
	f->ftb_inflight--;
	if (f->etb_inflight > 0u) {
		f->etb_inflight--;
	}
	if (err != VAYU_HFI_VPU5_ERR_NONE) {
		vayu_hfi_vpu5_record_msg_error(&f->diag, VAYU_HFI_STAGE_FBD,
		    VAYU_HFI_VPU5_MSG_SESSION_FILL_BUFFER_DONE, 72u, f->session_id, err);
		f->state = f->diag.sys_fatal ? VAYU_M2_STATE_ERROR_SYS : VAYU_M2_STATE_ERROR_SESSION;
		if (f->diag.sys_fatal) {
			f->core_ready = false;
		}
		return false;
	}
	if (filled_len > 0u) {
		f->frames_done++;
	}
	return true;
}

/*
 * Close/rollback session. If core_ready is still true (no SYS_ERROR), returns FSM
 * cleanly to IDLE so the next SESSION_OPEN succeeds without needing a reboot!
 */
static inline void
vayu_venus_m2_fsm_close(struct vayu_venus_vpu5_m2_fsm *f)
{
	if (f == NULL) {
		return;
	}
	f->session_id = 0u;
	f->props_sent = 0u;
	f->in_count = 0u;
	f->out_count = 0u;
	f->internal_count = 0u;
	f->ftb_inflight = 0u;
	f->etb_inflight = 0u;
	f->state = f->core_ready ? VAYU_M2_STATE_IDLE : VAYU_M2_STATE_ERROR_SYS;
}

#endif /* _SYS_VAYU_VENUS_M2_F46_LOGIC_H_ */
