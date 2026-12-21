/*
 * cam_05x_f42_logic.h: HakiOS F42-02 iOS 16.5 Camera [0.5x | 1x] Dual-Wide
 * Zoom Pill + AVGestalt/FigCaptureSource/CAMZoomControl + Preview Hygiene Logic.
 *
 * Pure C11, host-testable (zero Apple/iOS headers required).
 * Designed to coexist cleanly alongside cam_05x_ui_logic.h (F41-02).
 *
 * Strictly opt-in behind default-off (=0) boot arguments:
 *   vayu_cam_05x=1 + (vayu_cam_05x_f41=1 | vayu_cam_05x_f42=1):
 *     - AVGestaltGetBoolAnswer / AVGestaltGetFloatAnswerWithDefault hooks
 *       for AVGQDeviceHasAggregateCamera, AVGQRearFacingCameraSuperWideCameraCapability,
 *       AVGQRearFacingTelephotoCameraCapability, AVGQSuperWideCameraToWideCameraRelativeZoomFactor
 *     - Full CAMCaptureCapabilities selector hit/miss + ivar logging and missing selectors
 *     - FigCaptureSource / sync_group BravoSwitchOverVideoZoomFactors=@[@2], DeviceType=8,
 *       SupportedConstituentDeviceTypes=@[@7,@2] + AVCaptureFigVideoDevice hooks
 *     - CAMZoomControl [0.5x | 1x] promotion & OV8856 <-> IMX582 zero-freeze switching
 *     - Preview hygiene diagnostics (first 3 preview frames: st.mean[1], exposure_lines, gain, y[0..3])
 *   Per-feature overrides (all default 0 when umbrella is off):
 *     vayu_cam_05x_avgq=0|1
 *     vayu_cam_05x_avdev=0|1
 *     vayu_cam_05x_zoomctl=0|1
 *     vayu_cam_05x_fcs=0|1
 *     vayu_cam_preview_diag=0|1
 */
#ifndef VAYU_CAM_05X_F42_LOGIC_H
#define VAYU_CAM_05X_F42_LOGIC_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- 0. Constants ------------------------------------------------------------------------ */

#define VAYU_F42_SENSOR_IMX582          1u
#define VAYU_F42_SENSOR_S5K3T2          2u
#define VAYU_F42_SENSOR_OV8856          3u

#define VAYU_F42_FCS_DEV_TYPE_WIDE      2
#define VAYU_F42_FCS_DEV_TYPE_TELE      3
#define VAYU_F42_FCS_DEV_TYPE_DUAL      4
#define VAYU_F42_FCS_DEV_TYPE_ULTRAWIDE 7
#define VAYU_F42_FCS_DEV_TYPE_DUAL_WIDE 8

#define VAYU_F42_SWITCHOVER_INT         2
#define VAYU_F42_MIN_ZOOM               1.0
#define VAYU_F42_DISPLAY_MIN_ZOOM       0.5
#define VAYU_F42_SWITCHOVER_ZOOM        2.0
#define VAYU_F42_DISPLAY_SWITCHOVER     1.0
#define VAYU_F42_DISPLAY_MULTIPLIER     0.5
#define VAYU_F42_MAX_ZOOM_PHOTO         10.0
#define VAYU_F42_MAX_ZOOM_VIDEO         6.0
#define VAYU_F42_MAX_ZOOM_UW            5.0

#define VAYU_F42_UID_WIDE               "com.apple.avfoundation.avcapturedevice.built-in_video:0"
#define VAYU_F42_UID_FRONT              "com.apple.avfoundation.avcapturedevice.built-in_video:1"
#define VAYU_F42_UID_UW                 "com.apple.avfoundation.avcapturedevice.built-in_video:5"
#define VAYU_F42_UID_DUAL_WIDE          "com.apple.avfoundation.avcapturedevice.built-in_video:6"

#define VAYU_F42_LENS_IPC_PATH          "/private/var/tmp/vayu_cam_05x_lens"
#define VAYU_F42_PREVIEW_DIAG_FRAMES    3u

/* AVCaptureDevicePosition values */
#define VAYU_F42_AVPOS_UNSPECIFIED      0L
#define VAYU_F42_AVPOS_BACK             1L
#define VAYU_F42_AVPOS_FRONT            2L

/* CAMCaptureDevice enum values (CameraUI 20F66) */
#define VAYU_F42_UI_DEV_BACK_AUTO       0L
#define VAYU_F42_UI_DEV_FRONT_AUTO      1L
#define VAYU_F42_UI_DEV_BACK_WIDE       2L
#define VAYU_F42_UI_DEV_BACK_TELE       3L
#define VAYU_F42_UI_DEV_BACK_DUAL       4L
#define VAYU_F42_UI_DEV_BACK_SUPERWIDE  5L
#define VAYU_F42_UI_DEV_BACK_WIDEDUAL   6L
#define VAYU_F42_UI_DEV_BACK_TRIPLE     7L

/* CAMCaptureMode enum values (CameraUI 20F66) */
#define VAYU_F42_UI_MODE_PHOTO          0L
#define VAYU_F42_UI_MODE_VIDEO          1L
#define VAYU_F42_UI_MODE_SLOMO          2L
#define VAYU_F42_UI_MODE_PANO           3L
#define VAYU_F42_UI_MODE_SQUARE         4L
#define VAYU_F42_UI_MODE_TIMELAPSE      5L
#define VAYU_F42_UI_MODE_PORTRAIT       6L
#define VAYU_F42_UI_MODE_CINEMATIC      7L

/* ---- 1. Token-boundary-safe boot-arg parser ---------------------------------------------- */

struct vayu_cam_05x_f42_cfg {
	bool cam_05x;           /* vayu_cam_05x=1 */
	bool umbrella_f41;      /* vayu_cam_05x_f41=1 */
	bool umbrella_f42;      /* vayu_cam_05x_f42=1 */
	bool avgq_hook;         /* AVGestaltGetBoolAnswer / Float hook */
	bool avdev_hook;        /* AVCaptureFigVideoDevice + DiscoverySession hooks */
	bool zoom_ctrl_hook;    /* CAMZoomControl [0.5x | 1x] promotion + lens handoff */
	bool fcs_attr_fix;      /* FigCaptureSource / sync_group BravoSwitchOver=@[@2], DeviceType=8 */
	bool preview_diag;      /* First-3-frames preview diagnostics log */
};

static inline bool
vayu_f42_parse_arg_long(const char *args, const char *key, long *out)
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
vayu_cam_05x_f42_cfg_parse(const char *bootargs, struct vayu_cam_05x_f42_cfg *cfg)
{
	long v = 0;

	if (cfg == NULL) {
		return;
	}
	memset(cfg, 0, sizeof(*cfg));
	if (bootargs == NULL) {
		return;
	}
	if (vayu_f42_parse_arg_long(bootargs, "vayu_cam_05x=", &v) && v != 0) {
		cfg->cam_05x = true;
	}
	if (vayu_f42_parse_arg_long(bootargs, "vayu_cam_05x_f41=", &v) && v != 0) {
		cfg->umbrella_f41 = true;
	}
	if (vayu_f42_parse_arg_long(bootargs, "vayu_cam_05x_f42=", &v) && v != 0) {
		cfg->umbrella_f42 = true;
	}
	if (cfg->umbrella_f41 || cfg->umbrella_f42) {
		cfg->preview_diag = true;
		if (cfg->cam_05x) {
			cfg->avgq_hook = true;
			cfg->avdev_hook = true;
			cfg->zoom_ctrl_hook = true;
			cfg->fcs_attr_fix = true;
		}
	}
	/* Explicit per-feature overrides always win over umbrellas */
	if (vayu_f42_parse_arg_long(bootargs, "vayu_cam_05x_avgq=", &v)) {
		cfg->avgq_hook = (v != 0);
	}
	if (vayu_f42_parse_arg_long(bootargs, "vayu_cam_05x_avdev=", &v)) {
		cfg->avdev_hook = (v != 0);
	}
	if (vayu_f42_parse_arg_long(bootargs, "vayu_cam_05x_zoomctl=", &v)) {
		cfg->zoom_ctrl_hook = (v != 0);
	}
	if (vayu_f42_parse_arg_long(bootargs, "vayu_cam_05x_fcs=", &v)) {
		cfg->fcs_attr_fix = (v != 0);
	}
	if (vayu_f42_parse_arg_long(bootargs, "vayu_cam_preview_diag=", &v)) {
		cfg->preview_diag = (v != 0);
	}
}

/* ---- 2. AVGestalt (AVGQ*) override matcher ----------------------------------------------- */

enum vayu_f42_avgq_id {
	VAYU_F42_AVGQ_NONE = 0,
	VAYU_F42_AVGQ_HAS_AGGREGATE_CAMERA = 1,
	VAYU_F42_AVGQ_REAR_SUPERWIDE_CAP = 2,
	VAYU_F42_AVGQ_REAR_TELEPHOTO_CAP = 3,
	VAYU_F42_AVGQ_SW_TO_WIDE_REL_ZOOM = 4,
};

static inline bool
vayu_f42_avgq_match_bool_cstr(const char *key, bool *out_val, enum vayu_f42_avgq_id *out_id)
{
	if (key == NULL || key[0] == '\0') {
		return false;
	}
	if (strcmp(key, "AVGQDeviceHasAggregateCamera") == 0 ||
	    strcmp(key, "DeviceHasAggregateCamera") == 0 ||
	    strstr(key, "DeviceHasAggregateCamera") != NULL) {
		if (out_val) *out_val = true;
		if (out_id) *out_id = VAYU_F42_AVGQ_HAS_AGGREGATE_CAMERA;
		return true;
	}
	if (strcmp(key, "AVGQRearFacingCameraSuperWideCameraCapability") == 0 ||
	    strcmp(key, "RearFacingCameraSuperWideCameraCapability") == 0 ||
	    strstr(key, "RearFacingCameraSuperWideCameraCapability") != NULL) {
		if (out_val) *out_val = true;
		if (out_id) *out_id = VAYU_F42_AVGQ_REAR_SUPERWIDE_CAP;
		return true;
	}
	if (strcmp(key, "AVGQRearFacingTelephotoCameraCapability") == 0 ||
	    strcmp(key, "RearFacingTelephotoCameraCapability") == 0 ||
	    strstr(key, "RearFacingTelephotoCameraCapability") != NULL) {
		if (out_val) *out_val = false;
		if (out_id) *out_id = VAYU_F42_AVGQ_REAR_TELEPHOTO_CAP;
		return true;
	}
	return false;
}

static inline bool
vayu_f42_avgq_match_float_cstr(const char *key, float *out_val, enum vayu_f42_avgq_id *out_id)
{
	if (key == NULL || key[0] == '\0') {
		return false;
	}
	if (strcmp(key, "AVGQSuperWideCameraToWideCameraRelativeZoomFactor") == 0 ||
	    strcmp(key, "SuperWideCameraToWideCameraRelativeZoomFactor") == 0 ||
	    strstr(key, "SuperWideCameraToWideCameraRelativeZoomFactor") != NULL) {
		if (out_val) *out_val = (float)VAYU_F42_SWITCHOVER_ZOOM;
		if (out_id) *out_id = VAYU_F42_AVGQ_SW_TO_WIDE_REL_ZOOM;
		return true;
	}
	return false;
}

/* ---- 3. ARM64 safe prologue validator & relocating trampoline builder -------------------- */

enum vayu_f42_arm64_status {
	VAYU_F42_ARM64_OK = 0,
	VAYU_F42_ARM64_ERR_PARAM = 1,
	VAYU_F42_ARM64_ERR_TOO_SHORT = 2,
	VAYU_F42_ARM64_ERR_UNSUPPORTED_PCREL = 3,
	VAYU_F42_ARM64_ERR_OVERFLOW = 4,
};

#define VAYU_F42_ARM64_TRAMP_MAX_WORDS  32u

static inline int64_t
vayu_f42_sign_ext(uint64_t v, unsigned bits)
{
	uint64_t shift = 64u - bits;
	return (int64_t)(v << shift) >> shift;
}

static inline void
vayu_f42_arm64_encode_detour(uint64_t replacement_pc, uint32_t out[4])
{
	/* LDR X16, #8; BR X16; .quad replacement_pc */
	out[0] = 0x58000050u;
	out[1] = 0xD61F0200u;
	out[2] = (uint32_t)(replacement_pc & 0xFFFFFFFFULL);
	out[3] = (uint32_t)((replacement_pc >> 32) & 0xFFFFFFFFULL);
}

static inline bool
vayu_f42_arm64_emit_word(uint32_t *buf, size_t max_words, size_t *pos, uint32_t w)
{
	if (*pos >= max_words) {
		return false;
	}
	buf[(*pos)++] = w;
	return true;
}

static inline bool
vayu_f42_arm64_emit_mov64(uint32_t *buf, size_t max_words, size_t *pos, uint32_t rd, uint64_t val)
{
	/* MOVZ Xd, #imm16, LSL #0; MOVK Xd, #imm16, LSL #16/32/48 */
	uint32_t r = rd & 31u;
	if (!vayu_f42_arm64_emit_word(buf, max_words, pos, 0xD2800000u | (((uint32_t)(val & 0xFFFFu)) << 5) | r))
		return false;
	if (!vayu_f42_arm64_emit_word(buf, max_words, pos, 0xF2A00000u | (((uint32_t)((val >> 16) & 0xFFFFu)) << 5) | r))
		return false;
	if (!vayu_f42_arm64_emit_word(buf, max_words, pos, 0xF2C00000u | (((uint32_t)((val >> 32) & 0xFFFFu)) << 5) | r))
		return false;
	if (!vayu_f42_arm64_emit_word(buf, max_words, pos, 0xF2E00000u | (((uint32_t)((val >> 48) & 0xFFFFu)) << 5) | r))
		return false;
	return true;
}

static inline bool
vayu_f42_arm64_emit_abs_br(uint32_t *buf, size_t max_words, size_t *pos, uint64_t addr)
{
	uint32_t d[4];
	vayu_f42_arm64_encode_detour(addr, d);
	for (int i = 0; i < 4; i++) {
		if (!vayu_f42_arm64_emit_word(buf, max_words, pos, d[i])) {
			return false;
		}
	}
	return true;
}

static inline bool
vayu_f42_arm64_is_ret_or_br(uint32_t insn)
{
	/* RET / RETAA / RETAB / BR / BRAA / BRAB */
	if ((insn & 0xFFFFFC1Fu) == 0xD65F0000u) return true; /* RET Xn */
	if (insn == 0xD65F0BFFu || insn == 0xD65F0FFFu) return true; /* RETAA / RETAB */
	if ((insn & 0xFFFFFC1Fu) == 0xD61F0000u) return true; /* BR Xn */
	if ((insn & 0xFEFFF800u) == 0xD61F0800u) return true; /* BRAA/BRAB/BRAAZ/BRABZ */
	return false;
}

/*
 * Validates and relocates the first 4 ARM64 instructions (16 bytes) of a function at
 * target_pc into tramp_words[0..*out_words-1], followed by an absolute jump back to
 * (target_pc + 16).
 *
 * Refuses functions shorter than 16 bytes (RET/BR/unconditional B in insns[0..2]) and
 * unsupported PC-relative literal loads so adjacent functions are NEVER clobbered.
 */
static inline enum vayu_f42_arm64_status
vayu_f42_arm64_build_trampoline(uint64_t target_pc, const uint32_t orig[4],
    uint32_t *tramp_words, size_t max_words, size_t *out_words)
{
	size_t pos = 0;
	bool ended_uncond = false;

	if (target_pc == 0 || (target_pc & 3ULL) != 0 || orig == NULL ||
	    tramp_words == NULL || out_words == NULL || max_words < 16u) {
		return VAYU_F42_ARM64_ERR_PARAM;
	}

	for (unsigned i = 0; i < 4u; i++) {
		uint32_t insn = orig[i];
		uint64_t pc = target_pc + (uint64_t)i * 4ULL;

		/* Guard against <16-byte leaf functions / thunks */
		if (i < 3u && (vayu_f42_arm64_is_ret_or_br(insn) || (insn & 0xFC000000u) == 0x14000000u)) {
			return VAYU_F42_ARM64_ERR_TOO_SHORT;
		}
		/* ADRP Xd, #imm */
		if ((insn & 0x9F000000u) == 0x90000000u) {
			uint32_t rd = insn & 31u;
			uint64_t imm21 = (((uint64_t)((insn >> 5) & 0x7FFFFu)) << 2) | ((insn >> 29) & 3u);
			uint64_t dest = (pc & ~0xFFFULL) + (uint64_t)(vayu_f42_sign_ext(imm21, 21u) * 4096LL);
			if (!vayu_f42_arm64_emit_mov64(tramp_words, max_words, &pos, rd, dest)) {
				return VAYU_F42_ARM64_ERR_OVERFLOW;
			}
			continue;
		}
		/* ADR Xd, #imm */
		if ((insn & 0x9F000000u) == 0x10000000u) {
			uint32_t rd = insn & 31u;
			uint64_t imm21 = (((uint64_t)((insn >> 5) & 0x7FFFFu)) << 2) | ((insn >> 29) & 3u);
			uint64_t dest = pc + (uint64_t)vayu_f42_sign_ext(imm21, 21u);
			if (!vayu_f42_arm64_emit_mov64(tramp_words, max_words, &pos, rd, dest)) {
				return VAYU_F42_ARM64_ERR_OVERFLOW;
			}
			continue;
		}
		/* B #imm26 (only reachable at i == 3) */
		if ((insn & 0xFC000000u) == 0x14000000u) {
			int64_t off = vayu_f42_sign_ext(insn & 0x03FFFFFFu, 26u) * 4LL;
			uint64_t dest = pc + (uint64_t)off;
			if (!vayu_f42_arm64_emit_abs_br(tramp_words, max_words, &pos, dest)) {
				return VAYU_F42_ARM64_ERR_OVERFLOW;
			}
			ended_uncond = true;
			continue;
		}
		/* BL #imm26 */
		if ((insn & 0xFC000000u) == 0x94000000u) {
			int64_t off = vayu_f42_sign_ext(insn & 0x03FFFFFFu, 26u) * 4LL;
			uint64_t dest = pc + (uint64_t)off;
			/* LDR X16, #12; BLR X16; B #12; .quad dest */
			if (!vayu_f42_arm64_emit_word(tramp_words, max_words, &pos, 0x58000070u) ||
			    !vayu_f42_arm64_emit_word(tramp_words, max_words, &pos, 0xD63F0200u) ||
			    !vayu_f42_arm64_emit_word(tramp_words, max_words, &pos, 0x14000003u) ||
			    !vayu_f42_arm64_emit_word(tramp_words, max_words, &pos, (uint32_t)(dest & 0xFFFFFFFFULL)) ||
			    !vayu_f42_arm64_emit_word(tramp_words, max_words, &pos, (uint32_t)((dest >> 32) & 0xFFFFFFFFULL))) {
				return VAYU_F42_ARM64_ERR_OVERFLOW;
			}
			continue;
		}
		/* CBZ / CBNZ */
		if ((insn & 0x7E000000u) == 0x34000000u) {
			int64_t off = vayu_f42_sign_ext((insn >> 5) & 0x7FFFFu, 19u) * 4LL;
			uint64_t dest = pc + (uint64_t)off;
			/* Invert CBZ<->CBNZ (bit 24) to skip 4 words (+20 bytes = imm19=5) */
			uint32_t inv = (insn & 0xFF00001Fu) ^ (1u << 24);
			inv |= (5u << 5);
			if (!vayu_f42_arm64_emit_word(tramp_words, max_words, &pos, inv) ||
			    !vayu_f42_arm64_emit_abs_br(tramp_words, max_words, &pos, dest)) {
				return VAYU_F42_ARM64_ERR_OVERFLOW;
			}
			continue;
		}
		/* TBZ / TBNZ */
		if ((insn & 0x7E000000u) == 0x36000000u) {
			int64_t off = vayu_f42_sign_ext((insn >> 5) & 0x3FFFu, 14u) * 4LL;
			uint64_t dest = pc + (uint64_t)off;
			/* Invert TBZ<->TBNZ (bit 24) to skip 4 words (+20 bytes = imm14=5) */
			uint32_t inv = (insn & 0xFFF8001Fu) ^ (1u << 24);
			inv |= (5u << 5);
			if (!vayu_f42_arm64_emit_word(tramp_words, max_words, &pos, inv) ||
			    !vayu_f42_arm64_emit_abs_br(tramp_words, max_words, &pos, dest)) {
				return VAYU_F42_ARM64_ERR_OVERFLOW;
			}
			continue;
		}
		/* B.cond */
		if ((insn & 0xFF000010u) == 0x54000000u) {
			int64_t off = vayu_f42_sign_ext((insn >> 5) & 0x7FFFFu, 19u) * 4LL;
			uint64_t dest = pc + (uint64_t)off;
			uint32_t cond = insn & 0xFu;
			if (cond >= 14u) {
				return VAYU_F42_ARM64_ERR_UNSUPPORTED_PCREL;
			}
			uint32_t inv = 0x54000000u | (5u << 5) | (cond ^ 1u);
			if (!vayu_f42_arm64_emit_word(tramp_words, max_words, &pos, inv) ||
			    !vayu_f42_arm64_emit_abs_br(tramp_words, max_words, &pos, dest)) {
				return VAYU_F42_ARM64_ERR_OVERFLOW;
			}
			continue;
		}
		/* LDR (literal) GP / SIMD / PRFM (literal) — refuse safely */
		if ((insn & 0x3B000000u) == 0x18000000u) {
			return VAYU_F42_ARM64_ERR_UNSUPPORTED_PCREL;
		}
		/* Non-PC-relative instruction: copy verbatim */
		if (!vayu_f42_arm64_emit_word(tramp_words, max_words, &pos, insn)) {
			return VAYU_F42_ARM64_ERR_OVERFLOW;
		}
	}

	if (!ended_uncond) {
		if (!vayu_f42_arm64_emit_abs_br(tramp_words, max_words, &pos, target_pc + 16ULL)) {
			return VAYU_F42_ARM64_ERR_OVERFLOW;
		}
	}
	*out_words = pos;
	return VAYU_F42_ARM64_OK;
}

/* ---- 4. FigCaptureSource / AVCaptureFigVideoDevice matching ------------------------------ */

static inline bool
vayu_f42_is_dualwide_fcs_dict(const char *unique_id, int device_type)
{
	if (device_type == VAYU_F42_FCS_DEV_TYPE_DUAL_WIDE) {
		return true;
	}
	if (unique_id != NULL && strstr(unique_id, "built-in_video:6") != NULL) {
		return true;
	}
	return false;
}

static inline bool
vayu_f42_is_dualwide_avdevice(const char *unique_id, const char *device_type, long position)
{
	/* Never touch Front camera */
	if (position == VAYU_F42_AVPOS_FRONT) {
		return false;
	}
	if (unique_id != NULL && strstr(unique_id, "built-in_video:6") != NULL) {
		return true;
	}
	if (device_type != NULL && strstr(device_type, "DualWide") != NULL) {
		return true;
	}
	return false;
}

/* ---- 5. Extended CAMCaptureCapabilities policy (F42-02 missing selectors) ---------------- */

static inline bool
vayu_f42_is_back_dualwide_ui_device(long device)
{
	return device == VAYU_F42_UI_DEV_BACK_AUTO ||
	       device == VAYU_F42_UI_DEV_BACK_WIDEDUAL;
}

static inline bool
vayu_f42_is_back_dualwide_ui_mode(long mode)
{
	return mode == VAYU_F42_UI_MODE_PHOTO ||
	       mode == VAYU_F42_UI_MODE_VIDEO ||
	       mode == VAYU_F42_UI_MODE_SQUARE ||
	       mode == VAYU_F42_UI_MODE_TIMELAPSE;
}

static inline bool
vayu_f42_cap_zoom_control_supported(void)
{
	return true;
}

static inline long
vayu_f42_cap_zoom_control_display_mode(void)
{
	/* Continuous zoom platter mode (0): renders [0.5x | 1x] buttons + dial */
	return 0L;
}

static inline double
vayu_f42_cap_superwide_logical_zoom(void)
{
	return VAYU_F42_DISPLAY_MIN_ZOOM; /* 0.5 */
}

static inline double
vayu_f42_cap_default_zoom_for_mode_device(long mode, long device, bool dualwide_mult_active) /* f43_01_def_zoom_gate */
{
	if (dualwide_mult_active &&
	    vayu_f42_is_back_dualwide_ui_device(device) &&
	    vayu_f42_is_back_dualwide_ui_mode(mode)) {
		return VAYU_F42_SWITCHOVER_ZOOM; /* 2.0 device zoom -> 1.0x display zoom */
	}
	return 1.0;
}

static inline double
vayu_f42_cap_max_zoom_for_mode_device(long mode, long device, bool *should_disable_out)
{
	bool disable = false;
	double zmax = 1.0;

	if (device == VAYU_F42_UI_DEV_FRONT_AUTO || device > VAYU_F42_UI_DEV_BACK_TRIPLE) {
		disable = true;
		zmax = 1.0;
	} else if (mode == VAYU_F42_UI_MODE_PANO) {
		disable = true;
		zmax = 1.0;
	} else if (device == VAYU_F42_UI_DEV_BACK_SUPERWIDE) {
		disable = false;
		zmax = VAYU_F42_MAX_ZOOM_UW;
	} else if (mode == VAYU_F42_UI_MODE_VIDEO || mode == VAYU_F42_UI_MODE_SLOMO ||
	           mode == VAYU_F42_UI_MODE_TIMELAPSE) {
		disable = false;
		zmax = VAYU_F42_MAX_ZOOM_VIDEO; /* 6.0 -> 3.0x display */
	} else {
		disable = false;
		zmax = VAYU_F42_MAX_ZOOM_PHOTO; /* 10.0 -> 5.0x display */
	}
	if (should_disable_out != NULL) {
		*should_disable_out = disable;
	}
	return zmax;
}

/*
 * Computes the DualWide significant zoom factors for Back Photo/Video/Square/Timelapse.
 * Returns count (2 for DualWide [0.5x | 1x], 0 if caller should keep original).
 * display_space == true  -> { 0.5, 1.0 }
 * display_space == false -> { 1.0, 2.0 }
 */
static inline unsigned
vayu_f42_cap_significant_zoom_factors(long mode, long device, bool display_space, double out[4])
{
	if (!vayu_f42_is_back_dualwide_ui_device(device) || !vayu_f42_is_back_dualwide_ui_mode(mode)) {
		return 0u;
	}
	if (out != NULL) {
		out[0] = display_space ? VAYU_F42_DISPLAY_MIN_ZOOM : VAYU_F42_MIN_ZOOM;
		out[1] = display_space ? VAYU_F42_DISPLAY_SWITCHOVER : VAYU_F42_SWITCHOVER_ZOOM;
	}
	return 2u;
}

/* ---- 6. CAMZoomControl [0.5x | 1x] promotion & sensor selection -------------------------- */

struct vayu_f42_dual_zoom_cfg {
	double zoom_factor;
	double min_zoom;
	double disp_min;
	double max_zoom;
	double disp_max;
	double switch_over;
	double disp_switch_over;
	bool   promoted;
};

static inline bool
vayu_f42_should_promote_zoom_control(bool is_front, double min_zoom, double disp_min,
    double max_zoom, double switch_over, double disp_switch_over)
{
	if (is_front) {
		return false;
	}
	if (!isfinite(max_zoom) || max_zoom < 1.05) {
		return false;
	}
	/* Already valid DualWide [0.5x | 1x] */
	if (isfinite(disp_min) && disp_min <= 0.60 &&
	    isfinite(switch_over) && switch_over >= 1.80 &&
	    isfinite(disp_switch_over) && disp_switch_over >= 0.90 && disp_switch_over <= 1.15 &&
	    isfinite(min_zoom) && min_zoom >= 0.90 && min_zoom <= 1.10) {
		return false;
	}
	return true;
}

static inline bool
vayu_f42_normalize_dual_zoom_config(bool is_front, struct vayu_f42_dual_zoom_cfg *cfg)
{
	if (cfg == NULL) {
		return false;
	}
	cfg->promoted = false;
	if (!vayu_f42_should_promote_zoom_control(is_front, cfg->min_zoom, cfg->disp_min,
	    cfg->max_zoom, cfg->switch_over, cfg->disp_switch_over)) {
		return false;
	}
	double max_z = (isfinite(cfg->max_zoom) && cfg->max_zoom >= 6.0 && cfg->max_zoom <= 16.0) ?
	    cfg->max_zoom : VAYU_F42_MAX_ZOOM_PHOTO;
	double cur_z = cfg->zoom_factor;

	/* Single-factor [1.0] or D22 Wide-at-1.0 launches at 1x -> map to 2.0 in DualWide space */
	if (!isfinite(cur_z) || cur_z <= 1.05) {
		cur_z = VAYU_F42_SWITCHOVER_ZOOM;
	} else if (cur_z > max_z) {
		cur_z = max_z;
	}
	cfg->zoom_factor = cur_z;
	cfg->min_zoom = VAYU_F42_MIN_ZOOM;
	cfg->disp_min = VAYU_F42_DISPLAY_MIN_ZOOM;
	cfg->max_zoom = max_z;
	cfg->disp_max = max_z * VAYU_F42_DISPLAY_MULTIPLIER;
	cfg->switch_over = VAYU_F42_SWITCHOVER_ZOOM;
	cfg->disp_switch_over = VAYU_F42_DISPLAY_SWITCHOVER;
	cfg->promoted = true;
	return true;
}

/* Maps display zoom factor (0.5, 1.0, 2.0...) to physical rear sensor & digital crop */
static inline uint32_t
vayu_f42_sensor_for_display_zoom(double disp_zoom, float *digital_zoom_out)
{
	if (!isfinite(disp_zoom) || disp_zoom <= 0.0) {
		if (digital_zoom_out) *digital_zoom_out = 1.0f;
		return VAYU_F42_SENSOR_IMX582;
	}
	if (disp_zoom < 0.75) {
		if (digital_zoom_out) *digital_zoom_out = 1.0f;
		return VAYU_F42_SENSOR_OV8856;
	}
	float dz = (float)disp_zoom;
	if (dz < 1.0f) dz = 1.0f;
	if (dz > 10.0f) dz = 10.0f;
	if (digital_zoom_out) *digital_zoom_out = dz;
	return VAYU_F42_SENSOR_IMX582;
}

/* Maps DualWide device zoom factor (1.0=0.5x, 2.0=1x, 4.0=2x) to physical rear sensor & digital crop */
static inline uint32_t
vayu_f42_sensor_for_device_zoom(double device_zoom, float *digital_zoom_out)
{
	if (!isfinite(device_zoom) || device_zoom < 1.0) {
		device_zoom = 1.0;
	}
	return vayu_f42_sensor_for_display_zoom(device_zoom * VAYU_F42_DISPLAY_MULTIPLIER, digital_zoom_out);
}

/* ---- 7. Lens IPC serializer/parser & zero-freeze worker sensor resolver ------------------ */

static inline int
vayu_f42_lens_ipc_format(uint32_t sensor, float digital_zoom, char *buf, size_t cap)
{
	if (buf == NULL || cap < 16u) {
		return -1;
	}
	if (sensor != VAYU_F42_SENSOR_IMX582 && sensor != VAYU_F42_SENSOR_OV8856) {
		sensor = VAYU_F42_SENSOR_IMX582;
	}
	if (!isfinite(digital_zoom) || digital_zoom < 1.0f) digital_zoom = 1.0f;
	if (digital_zoom > 10.0f) digital_zoom = 10.0f;
	return snprintf(buf, cap, "%u %.3f\n", sensor, (double)digital_zoom);
}

static inline bool
vayu_f42_lens_ipc_parse(const char *buf, uint32_t *sensor_out, float *digital_zoom_out)
{
	unsigned s = 0;
	float z = 1.0f;

	if (buf == NULL || buf[0] == '\0') {
		return false;
	}
	int n = sscanf(buf, "%u %f", &s, &z);
	if (n < 1) {
		return false;
	}
	if (s != VAYU_F42_SENSOR_IMX582 && s != VAYU_F42_SENSOR_OV8856) {
		return false;
	}
	if (n < 2 || !isfinite(z) || z < 1.0f) z = 1.0f;
	if (z > 10.0f) z = 10.0f;
	if (sensor_out) *sensor_out = (uint32_t)s;
	if (digital_zoom_out) *digital_zoom_out = z;
	return true;
}

static inline void
vayu_f42_resolve_worker_sensor(uint32_t stream_sensor, bool dualwide_session,
    bool ipc_valid, uint32_t ipc_sensor, float ipc_zoom, float stream_zoom,
    uint32_t *want_sensor_out, float *want_zoom_out)
{
	uint32_t ws = stream_sensor;
	float wz = (isfinite(stream_zoom) && stream_zoom >= 1.0f) ? stream_zoom : 1.0f;

	if (!dualwide_session && stream_sensor == VAYU_F42_SENSOR_IMX582 && ipc_valid) {
		if (ipc_sensor == VAYU_F42_SENSOR_OV8856) {
			ws = VAYU_F42_SENSOR_OV8856;
			wz = 1.0f;
		} else if (ipc_sensor == VAYU_F42_SENSOR_IMX582) {
			ws = VAYU_F42_SENSOR_IMX582;
			wz = (isfinite(ipc_zoom) && ipc_zoom >= 1.0f && ipc_zoom <= 10.0f) ? ipc_zoom : wz;
		}
	}
	if (want_sensor_out) *want_sensor_out = ws;
	if (want_zoom_out) *want_zoom_out = wz;
}

/* ---- 8. Preview Hygiene Diagnostics Policy ----------------------------------------------- */

static inline bool
vayu_f42_preview_diag_should_log(uint64_t rendered_count)
{
	return rendered_count >= 1ULL && rendered_count <= (uint64_t)VAYU_F42_PREVIEW_DIAG_FRAMES;
}

#endif /* VAYU_CAM_05X_F42_LOGIC_H */
