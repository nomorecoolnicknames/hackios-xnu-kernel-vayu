/*
 * test_f42_02_cam.c: Host C11 ASan+UBSan unit test suite for HakiOS F42-02
 * (iOS 16.5 Camera [0.5x | 1x] Dual-Wide Zoom Pill + AVGestalt + ARM64 Detour
 *  Relocator + FigCaptureSource/AVCaptureFigVideoDevice + CAMZoomControl +
 *  Zero-Freeze Sensor Switch + Preview Hygiene).
 *
 * Build & run:
 *   gcc -std=c11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined \
 *       -I../../f41-work/f41_02_i16_camera_05x_gcam test_f42_02_cam.c -lm -o test_f42_02_cam
 */
#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Verify zero symbol/macro collision when co-included with F41-02 header */
#include "cam_05x_ui_logic.h"
#include "cam_05x_f42_logic.h"

static unsigned g_pass = 0;
static unsigned g_fail = 0;

#define EXPECT(cond, msg) do { \
	if (cond) { \
		g_pass++; \
	} else { \
		g_fail++; \
		fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
	} \
} while (0)

#define EXPECT_EQ_I(a, b, msg) do { \
	long long _a = (long long)(a), _b = (long long)(b); \
	if (_a == _b) { \
		g_pass++; \
	} else { \
		g_fail++; \
		fprintf(stderr, "FAIL [%s:%d]: %s (got %lld, expected %lld)\n", __FILE__, __LINE__, (msg), _a, _b); \
	} \
} while (0)

#define EXPECT_EQ_U64(a, b, msg) do { \
	uint64_t _a = (uint64_t)(a), _b = (uint64_t)(b); \
	if (_a == _b) { \
		g_pass++; \
	} else { \
		g_fail++; \
		fprintf(stderr, "FAIL [%s:%d]: %s (got 0x%llx, expected 0x%llx)\n", \
		    __FILE__, __LINE__, (msg), (unsigned long long)_a, (unsigned long long)_b); \
	} \
} while (0)

#define EXPECT_NEAR(a, b, eps, msg) do { \
	double _a = (double)(a), _b = (double)(b); \
	if (fabs(_a - _b) <= (eps)) { \
		g_pass++; \
	} else { \
		g_fail++; \
		fprintf(stderr, "FAIL [%s:%d]: %s (got %.6f, expected %.6f)\n", __FILE__, __LINE__, (msg), _a, _b); \
	} \
} while (0)

static uint64_t
decode_movz_movk64(const uint32_t w[4], uint32_t *rd_out)
{
	uint64_t v = 0;
	if (rd_out) *rd_out = w[0] & 31u;
	v |= (uint64_t)((w[0] >> 5) & 0xFFFFu);
	v |= (uint64_t)((w[1] >> 5) & 0xFFFFu) << 16;
	v |= (uint64_t)((w[2] >> 5) & 0xFFFFu) << 32;
	v |= (uint64_t)((w[3] >> 5) & 0xFFFFu) << 48;
	return v;
}

static uint64_t
decode_u64_le(uint32_t lo, uint32_t hi)
{
	return ((uint64_t)hi << 32) | (uint64_t)lo;
}

/* ---- 1. Boot-arg parser tests ------------------------------------------------------------ */

static void
test_bootargs(void)
{
	struct vayu_cam_05x_f42_cfg c;

	vayu_cam_05x_f42_cfg_parse(NULL, &c);
	EXPECT(!c.cam_05x && !c.umbrella_f41 && !c.umbrella_f42 &&
	       !c.avgq_hook && !c.avdev_hook && !c.zoom_ctrl_hook &&
	       !c.fcs_attr_fix && !c.preview_diag,
	       "NULL bootargs keeps all F42 flags default-off");

	vayu_cam_05x_f42_cfg_parse("vayu_camera=6 vayu_cam_05x=1", &c);
	EXPECT(c.cam_05x && !c.avgq_hook && !c.avdev_hook && !c.zoom_ctrl_hook &&
	       !c.fcs_attr_fix && !c.preview_diag,
	       "vayu_cam_05x=1 alone does not auto-enable F42 hooks");

	vayu_cam_05x_f42_cfg_parse("vayu_cam_05x=1 vayu_cam_05x_f41=1", &c);
	EXPECT(c.cam_05x && c.umbrella_f41 && c.avgq_hook && c.avdev_hook &&
	       c.zoom_ctrl_hook && c.fcs_attr_fix && c.preview_diag,
	       "vayu_cam_05x=1 + vayu_cam_05x_f41=1 enables all F42 hooks");

	vayu_cam_05x_f42_cfg_parse("vayu_cam_05x=1 vayu_cam_05x_f42=1 vayu_cam_05x_avgq=0 vayu_cam_preview_diag=0", &c);
	EXPECT(c.umbrella_f42 && !c.avgq_hook && c.avdev_hook && c.zoom_ctrl_hook &&
	       c.fcs_attr_fix && !c.preview_diag,
	       "Explicit =0 per-feature overrides win over umbrella");

	/* Token-boundary check + long cmdline (>3600B) */
	char big[4096];
	memset(big, 'a', 3600);
	memcpy(big, "foo_vayu_cam_05x=1 ", 19);
	snprintf(big + 3600, sizeof(big) - 3600, " vayu_cam_05x=1 vayu_cam_05x_f41=1");
	vayu_cam_05x_f42_cfg_parse(big, &c);
	EXPECT(c.cam_05x && c.avgq_hook && c.zoom_ctrl_hook, "Parses flags past 3600 bytes");

	vayu_cam_05x_f42_cfg_parse("foo_vayu_cam_05x=1 bar_vayu_cam_05x_f41=1", &c);
	EXPECT(!c.cam_05x && !c.umbrella_f41 && !c.avgq_hook, "Rejects prefixed substring keys");
}

/* ---- 2. AVGQ* Gestalt matcher tests ------------------------------------------------------ */

static void
test_avgq_overrides(void)
{
	bool bval = false;
	float fval = 0.0f;
	enum vayu_f42_avgq_id aid = VAYU_F42_AVGQ_NONE;

	EXPECT(vayu_f42_avgq_match_bool_cstr("AVGQDeviceHasAggregateCamera", &bval, &aid) &&
	       bval == true && aid == VAYU_F42_AVGQ_HAS_AGGREGATE_CAMERA,
	       "AVGQDeviceHasAggregateCamera -> true");

	EXPECT(vayu_f42_avgq_match_bool_cstr("AVGQRearFacingCameraSuperWideCameraCapability", &bval, &aid) &&
	       bval == true && aid == VAYU_F42_AVGQ_REAR_SUPERWIDE_CAP,
	       "AVGQRearFacingCameraSuperWideCameraCapability -> true");

	bval = true;
	EXPECT(vayu_f42_avgq_match_bool_cstr("AVGQRearFacingTelephotoCameraCapability", &bval, &aid) &&
	       bval == false && aid == VAYU_F42_AVGQ_REAR_TELEPHOTO_CAP,
	       "AVGQRearFacingTelephotoCameraCapability -> false");

	/* Stripped prefix variants */
	EXPECT(vayu_f42_avgq_match_bool_cstr("DeviceHasAggregateCamera", &bval, NULL) && bval == true,
	       "Stripped DeviceHasAggregateCamera -> true");
	EXPECT(vayu_f42_avgq_match_bool_cstr("RearFacingCameraSuperWideCameraCapability", &bval, NULL) && bval == true,
	       "Stripped SuperWide capability -> true");
	EXPECT(vayu_f42_avgq_match_bool_cstr("RearFacingTelephotoCameraCapability", &bval, NULL) && bval == false,
	       "Stripped Telephoto capability -> false");

	/* Unrelated keys must not match */
	EXPECT(!vayu_f42_avgq_match_bool_cstr("AVGQFrontFacingCameraCapability", &bval, NULL),
	       "Front camera AVGQ key untouched");
	EXPECT(!vayu_f42_avgq_match_bool_cstr(NULL, &bval, NULL), "NULL key safe");
	EXPECT(!vayu_f42_avgq_match_bool_cstr("", &bval, NULL), "Empty key safe");

	/* Float key */
	EXPECT(vayu_f42_avgq_match_float_cstr("AVGQSuperWideCameraToWideCameraRelativeZoomFactor", &fval, &aid) &&
	       fabsf(fval - 2.0f) < 1e-6f && aid == VAYU_F42_AVGQ_SW_TO_WIDE_REL_ZOOM,
	       "AVGQSuperWideCameraToWideCameraRelativeZoomFactor -> 2.0f");
	EXPECT(vayu_f42_avgq_match_float_cstr("SuperWideCameraToWideCameraRelativeZoomFactor", &fval, NULL) &&
	       fabsf(fval - 2.0f) < 1e-6f,
	       "Stripped SuperWideToWideRelZoom -> 2.0f");
	EXPECT(!vayu_f42_avgq_match_float_cstr("AVGQSomeOtherFloatKey", &fval, NULL),
	       "Unrelated float AVGQ key untouched");
}

/* ---- 3. ARM64 prologue analyzer & relocating trampoline builder tests -------------------- */

static void
test_arm64_trampoline(void)
{
	uint32_t tramp[VAYU_F42_ARM64_TRAMP_MAX_WORDS];
	size_t nwords = 0;

	/* 3a. Standard 4-insn prologue (non-PC-rel) */
	{
		uint64_t pc = 0x19f012340ULL;
		const uint32_t orig[4] = {
			0xA9BE7BFD, /* stp x29, x30, [sp, #-32]! */
			0x910003FD, /* mov x29, sp */
			0xAA0003F3, /* mov x19, x0 */
			0xD10083FF, /* sub sp, sp, #32 */
		};
		EXPECT_EQ_I(vayu_f42_arm64_build_trampoline(pc, orig, tramp, VAYU_F42_ARM64_TRAMP_MAX_WORDS, &nwords),
		    VAYU_F42_ARM64_OK, "Standard prologue builds OK");
		EXPECT_EQ_I(nwords, 8, "4 verbatim + 4 tail abs branch = 8 words");
		EXPECT(memcmp(tramp, orig, sizeof(orig)) == 0, "Verbatim instructions match");
		EXPECT_EQ_U64(tramp[4], 0x58000050u, "Tail LDR X16, #8");
		EXPECT_EQ_U64(tramp[5], 0xD61F0200u, "Tail BR X16");
		EXPECT_EQ_U64(decode_u64_le(tramp[6], tramp[7]), pc + 16ULL, "Tail jumps to target+16");
	}

	/* 3b. ADRP X8, +0x10000 (immlo=0, immhi=0x10>>2=4 -> page + 16 pages = +0x10000) */
	{
		uint64_t pc = 0x19f012344ULL;
		uint32_t adrp = 0x90000008u | (4u << 5); /* imm21 = (4 << 2) | 0 = 16 pages */
		const uint32_t orig[4] = {
			0xA9BE7BFD, /* stp */
			adrp,       /* adrp x8, #0x10000 */
			0x91000108, /* add x8, x8, #0 */
			0xF9400100, /* ldr x0, [x8] */
		};
		EXPECT_EQ_I(vayu_f42_arm64_build_trampoline(pc, orig, tramp, VAYU_F42_ARM64_TRAMP_MAX_WORDS, &nwords),
		    VAYU_F42_ARM64_OK, "ADRP prologue relocates OK");
		EXPECT_EQ_I(nwords, 1 + 4 + 2 + 4, "1 + 4(mov64) + 2 + 4(tail) = 11 words");
		uint32_t rd = 99;
		uint64_t mat = decode_movz_movk64(&tramp[1], &rd);
		EXPECT_EQ_I(rd, 8, "ADRP destination register X8 preserved");
		EXPECT_EQ_U64(mat, ((pc + 4ULL) & ~0xFFFULL) + 0x10000ULL, "ADRP target page exact");
	}

	/* 3c. BL #imm26 (+0x100 bytes -> imm26 = 0x40) */
	{
		uint64_t pc = 0x19f020000ULL;
		const uint32_t orig[4] = {
			0xA9BE7BFD,
			0x910003FD,
			0x94000040, /* bl pc+8 + 0x100 */
			0xAA0003F3,
		};
		EXPECT_EQ_I(vayu_f42_arm64_build_trampoline(pc, orig, tramp, VAYU_F42_ARM64_TRAMP_MAX_WORDS, &nwords),
		    VAYU_F42_ARM64_OK, "BL prologue relocates OK");
		EXPECT_EQ_I(nwords, 2 + 5 + 1 + 4, "2 + 5(BL) + 1 + 4(tail) = 12 words");
		EXPECT_EQ_U64(tramp[2], 0x58000070u, "BL LDR X16, #12");
		EXPECT_EQ_U64(tramp[3], 0xD63F0200u, "BL BLR X16");
		EXPECT_EQ_U64(tramp[4], 0x14000003u, "BL skip-literal B #12");
		EXPECT_EQ_U64(decode_u64_le(tramp[5], tramp[6]), pc + 8ULL + 0x100ULL, "BL target exact");
	}

	/* 3d. CBZ X0, +0x20 (imm19 = 8) */
	{
		uint64_t pc = 0x19f030000ULL;
		const uint32_t orig[4] = {
			0xB4000100, /* cbz x0, #0x20 */
			0xA9BE7BFD,
			0x910003FD,
			0xAA0003F3,
		};
		EXPECT_EQ_I(vayu_f42_arm64_build_trampoline(pc, orig, tramp, VAYU_F42_ARM64_TRAMP_MAX_WORDS, &nwords),
		    VAYU_F42_ARM64_OK, "CBZ prologue relocates OK");
		EXPECT_EQ_I(nwords, 5 + 3 + 4, "5(CBZ->CBNZ+abs) + 3 + 4(tail) = 12 words");
		EXPECT_EQ_U64(tramp[0], 0xB50000A0u, "CBZ X0 inverted to CBNZ X0, #20");
		EXPECT_EQ_U64(decode_u64_le(tramp[3], tramp[4]), pc + 0x20ULL, "CBZ branch dest exact");
	}

	/* 3e. ADR X1, -0x20 & TBZ/B.cond relocation */
	{
		uint64_t pc = 0x19f038000ULL;
		/* ADR X1, #-32: imm21 = -32 = 0x1FFFE0 -> immlo=0, immhi=0x7FFF8 -> (0x7FFF8 << 5) | 1 */
		uint32_t adr_neg = 0x10000001u | ((0x7FFF8u & 0x7FFFFu) << 5);
		/* TBZ X2, #3, +0x18 (imm14 = 6) */
		uint32_t tbz = 0x36180002u | (6u << 5);
		/* B.EQ +0x40 (imm19 = 16, cond = 0) */
		uint32_t beq = 0x54000000u | (16u << 5) | 0u;
		const uint32_t orig[4] = {
			adr_neg,
			tbz,
			beq,
			0xAA0003F3,
		};
		EXPECT_EQ_I(vayu_f42_arm64_build_trampoline(pc, orig, tramp, VAYU_F42_ARM64_TRAMP_MAX_WORDS, &nwords),
		    VAYU_F42_ARM64_OK, "ADR + TBZ + B.EQ prologue relocates OK");
		EXPECT_EQ_I(nwords, 4 + 5 + 5 + 1 + 4, "4(ADR) + 5(TBZ) + 5(B.EQ) + 1 + 4(tail) = 19 words");
		uint32_t rd = 99;
		EXPECT_EQ_U64(decode_movz_movk64(&tramp[0], &rd), pc - 32ULL, "ADR negative offset exact");
		EXPECT_EQ_I(rd, 1, "ADR dest X1 preserved");
		/* TBZ inverted to TBNZ (bit 24 set) with imm14=5 */
		EXPECT_EQ_U64(tramp[4], 0x371800A2u, "TBZ inverted to TBNZ +20");
		EXPECT_EQ_U64(decode_u64_le(tramp[7], tramp[8]), pc + 4ULL + 0x18ULL, "TBZ target exact");
		/* B.EQ (cond 0) inverted to B.NE (cond 1) with imm19=5 */
		EXPECT_EQ_U64(tramp[9], 0x540000A1u, "B.EQ inverted to B.NE +20");
		EXPECT_EQ_U64(decode_u64_le(tramp[12], tramp[13]), pc + 8ULL + 0x40ULL, "B.EQ target exact");
	}

	/* 3f. Tail B at index 3 (no fallthrough tail needed) */
	{
		uint64_t pc = 0x19f040000ULL;
		const uint32_t orig[4] = {
			0xD503201F, /* nop */
			0xD503201F,
			0x52800001, /* mov w1, #0 */
			0x14000010, /* b +0x40 */
		};
		EXPECT_EQ_I(vayu_f42_arm64_build_trampoline(pc, orig, tramp, VAYU_F42_ARM64_TRAMP_MAX_WORDS, &nwords),
		    VAYU_F42_ARM64_OK, "B at index 3 relocates OK");
		EXPECT_EQ_I(nwords, 3 + 4, "3 verbatim + 4(abs B), no dead fallthrough");
		EXPECT_EQ_U64(decode_u64_le(tramp[5], tramp[6]), pc + 12ULL + 0x40ULL, "B dest exact");
	}

	/* 3f. Short leaf/thunk functions MUST be rejected (no adjacent clobber!) */
	{
		uint64_t pc = 0x19f050000ULL;
		const uint32_t short_ret[4] = { 0x52800020, 0xD65F03C0, 0xD503201F, 0xD503201F };
		const uint32_t short_b[4]   = { 0x52800001, 0x14000020, 0xA9BE7BFD, 0x910003FD };
		const uint32_t ldr_lit[4]   = { 0x58000100, 0xA9BE7BFD, 0x910003FD, 0xAA0003F3 };
		EXPECT_EQ_I(vayu_f42_arm64_build_trampoline(pc, short_ret, tramp, VAYU_F42_ARM64_TRAMP_MAX_WORDS, &nwords),
		    VAYU_F42_ARM64_ERR_TOO_SHORT, "2-insn RET leaf rejected");
		EXPECT_EQ_I(vayu_f42_arm64_build_trampoline(pc, short_b, tramp, VAYU_F42_ARM64_TRAMP_MAX_WORDS, &nwords),
		    VAYU_F42_ARM64_ERR_TOO_SHORT, "2-insn B thunk rejected");
		EXPECT_EQ_I(vayu_f42_arm64_build_trampoline(pc, ldr_lit, tramp, VAYU_F42_ARM64_TRAMP_MAX_WORDS, &nwords),
		    VAYU_F42_ARM64_ERR_UNSUPPORTED_PCREL, "LDR literal rejected safely");
	}

	/* 3g. Detour encoding */
	{
		uint32_t d[4];
		uint64_t repl = 0x104567890ULL;
		vayu_f42_arm64_encode_detour(repl, d);
		EXPECT_EQ_U64(d[0], 0x58000050u, "Detour LDR X16, #8");
		EXPECT_EQ_U64(d[1], 0xD61F0200u, "Detour BR X16");
		EXPECT_EQ_U64(decode_u64_le(d[2], d[3]), repl, "Detour 64-bit target exact");
	}
}

/* ---- 4. FigCaptureSource / AVCaptureFigVideoDevice tests --------------------------------- */

static void
test_avdev_and_fcs(void)
{
	EXPECT(vayu_f42_is_dualwide_fcs_dict(VAYU_F42_UID_DUAL_WIDE, 0), "built-in_video:6 matches FCS DualWide");
	EXPECT(vayu_f42_is_dualwide_fcs_dict(NULL, VAYU_F42_FCS_DEV_TYPE_DUAL_WIDE), "DeviceType=8 matches FCS DualWide");
	EXPECT(!vayu_f42_is_dualwide_fcs_dict(VAYU_F42_UID_WIDE, VAYU_F42_FCS_DEV_TYPE_WIDE), "Wide is not DualWide");
	EXPECT(!vayu_f42_is_dualwide_fcs_dict(VAYU_F42_UID_UW, VAYU_F42_FCS_DEV_TYPE_ULTRAWIDE), "UW is not DualWide");

	EXPECT(vayu_f42_is_dualwide_avdevice(VAYU_F42_UID_DUAL_WIDE, "AVCaptureDeviceTypeBuiltInDualWideCamera",
	    VAYU_F42_AVPOS_BACK), "Back DualWide device matches");
	EXPECT(vayu_f42_is_dualwide_avdevice(VAYU_F42_UID_DUAL_WIDE, "unknown", VAYU_F42_AVPOS_BACK),
	       "built-in_video:6 matches even with unknown type");
	EXPECT(!vayu_f42_is_dualwide_avdevice(VAYU_F42_UID_FRONT, "AVCaptureDeviceTypeBuiltInWideAngleCamera",
	    VAYU_F42_AVPOS_FRONT), "Front camera never matches DualWide");
	EXPECT(!vayu_f42_is_dualwide_avdevice(VAYU_F42_UID_DUAL_WIDE, "DualWide", VAYU_F42_AVPOS_FRONT),
	       "Front position hard-blocked from DualWide");
	EXPECT(!vayu_f42_is_dualwide_avdevice(VAYU_F42_UID_WIDE, "AVCaptureDeviceTypeBuiltInWideAngleCamera",
	    VAYU_F42_AVPOS_BACK), "Single Back Wide not misclassified as DualWide");
}

/* ---- 5. Extended CAMCaptureCapabilities tests -------------------------------------------- */

static void
test_cap_extensions(void)
{
	EXPECT(vayu_f42_cap_zoom_control_supported(), "zoomControlSupported == true");
	EXPECT_EQ_I(vayu_f42_cap_zoom_control_display_mode(), 0, "zoomControlDisplayMode == 0 (continuous platter)");
	EXPECT_NEAR(vayu_f42_cap_superwide_logical_zoom(), 0.5, 1e-6, "backSuperWideLogicalZoomFactor == 0.5");

	EXPECT_NEAR(vayu_f42_cap_default_zoom_for_mode_device(VAYU_F42_UI_MODE_PHOTO, VAYU_F42_UI_DEV_BACK_WIDEDUAL),
	    2.0, 1e-6, "Default zoom Photo DualWide == 2.0 (1x display)");
	EXPECT_NEAR(vayu_f42_cap_default_zoom_for_mode_device(VAYU_F42_UI_MODE_VIDEO, VAYU_F42_UI_DEV_BACK_AUTO),
	    2.0, 1e-6, "Default zoom Video BackAuto == 2.0");
	EXPECT_NEAR(vayu_f42_cap_default_zoom_for_mode_device(VAYU_F42_UI_MODE_PHOTO, VAYU_F42_UI_DEV_FRONT_AUTO),
	    1.0, 1e-6, "Default zoom Front == 1.0");

	bool dis = true;
	EXPECT_NEAR(vayu_f42_cap_max_zoom_for_mode_device(VAYU_F42_UI_MODE_PHOTO, VAYU_F42_UI_DEV_BACK_WIDEDUAL, &dis),
	    10.0, 1e-6, "Max zoom Photo DualWide == 10.0");
	EXPECT(!dis, "Zoom enabled in Photo DualWide");
	EXPECT_NEAR(vayu_f42_cap_max_zoom_for_mode_device(VAYU_F42_UI_MODE_VIDEO, VAYU_F42_UI_DEV_BACK_WIDEDUAL, &dis),
	    6.0, 1e-6, "Max zoom Video DualWide == 6.0");
	EXPECT(!dis, "Zoom enabled in Video DualWide");
	EXPECT_NEAR(vayu_f42_cap_max_zoom_for_mode_device(VAYU_F42_UI_MODE_PHOTO, VAYU_F42_UI_DEV_FRONT_AUTO, &dis),
	    1.0, 1e-6, "Max zoom Front == 1.0");
	EXPECT(dis, "Zoom disabled on Front");

	double vals[4] = { 0 };
	EXPECT_EQ_I(vayu_f42_cap_significant_zoom_factors(VAYU_F42_UI_MODE_PHOTO, VAYU_F42_UI_DEV_BACK_WIDEDUAL, true, vals),
	    2, "2 significant display zoom factors in Photo DualWide");
	EXPECT_NEAR(vals[0], 0.5, 1e-6, "sig disp[0] == 0.5");
	EXPECT_NEAR(vals[1], 1.0, 1e-6, "sig disp[1] == 1.0");
	EXPECT_EQ_I(vayu_f42_cap_significant_zoom_factors(VAYU_F42_UI_MODE_PHOTO, VAYU_F42_UI_DEV_BACK_WIDEDUAL, false, vals),
	    2, "2 significant device zoom factors in Photo DualWide");
	EXPECT_NEAR(vals[0], 1.0, 1e-6, "sig dev[0] == 1.0");
	EXPECT_NEAR(vals[1], 2.0, 1e-6, "sig dev[1] == 2.0");
	EXPECT_EQ_I(vayu_f42_cap_significant_zoom_factors(VAYU_F42_UI_MODE_PHOTO, VAYU_F42_UI_DEV_FRONT_AUTO, true, vals),
	    0, "No DualWide significant zoom factors on Front");
}

/* ---- 6. CAMZoomControl promotion & sensor selection tests -------------------------------- */

static void
test_zoom_control_and_sensor(void)
{
	/* Single-factor [1.0] -> promoted to [0.5x | 1x] starting at 1x (zoom=2.0) */
	struct vayu_f42_dual_zoom_cfg cfg = {
		.zoom_factor = 1.0, .min_zoom = 1.0, .disp_min = 1.0,
		.max_zoom = 5.0, .disp_max = 5.0, .switch_over = 1.0, .disp_switch_over = 1.0,
	};
	EXPECT(vayu_f42_normalize_dual_zoom_config(false, &cfg) && cfg.promoted, "Single [1.0] promoted");
	EXPECT_NEAR(cfg.zoom_factor, 2.0, 1e-6, "Starts at 1x (z=2.0)");
	EXPECT_NEAR(cfg.min_zoom, 1.0, 1e-6, "min=1.0");
	EXPECT_NEAR(cfg.disp_min, 0.5, 1e-6, "dispMin=0.5");
	EXPECT_NEAR(cfg.switch_over, 2.0, 1e-6, "switchOver=2.0");
	EXPECT_NEAR(cfg.disp_switch_over, 1.0, 1e-6, "dispSwitchOver=1.0");
	EXPECT_NEAR(cfg.max_zoom, 10.0, 1e-6, "max=10.0");
	EXPECT_NEAR(cfg.disp_max, 5.0, 1e-6, "dispMax=5.0");

	/* Already valid DualWide -> untouched (promoted=false) */
	struct vayu_f42_dual_zoom_cfg already = {
		.zoom_factor = 1.0, .min_zoom = 1.0, .disp_min = 0.5,
		.max_zoom = 6.0, .disp_max = 3.0, .switch_over = 2.0, .disp_switch_over = 1.0,
	};
	EXPECT(!vayu_f42_normalize_dual_zoom_config(false, &already) && !already.promoted,
	       "Already valid [0.5x | 1x] Video config untouched");
	EXPECT_NEAR(already.zoom_factor, 1.0, 1e-6, "User 0.5x selection preserved");
	EXPECT_NEAR(already.max_zoom, 6.0, 1e-6, "Video max=6.0 preserved");

	/* D22 legacy Wide+Tele [1x | 2x] -> promoted to [0.5x | 1x] */
	struct vayu_f42_dual_zoom_cfg d22 = {
		.zoom_factor = 1.0, .min_zoom = 1.0, .disp_min = 1.0,
		.max_zoom = 10.0, .disp_max = 10.0, .switch_over = 2.0, .disp_switch_over = 2.0,
	};
	EXPECT(vayu_f42_normalize_dual_zoom_config(false, &d22) && d22.promoted, "D22 [1x|2x] promoted to [0.5x|1x]");
	EXPECT_NEAR(d22.disp_min, 0.5, 1e-6, "D22 dispMin -> 0.5");
	EXPECT_NEAR(d22.disp_switch_over, 1.0, 1e-6, "D22 dispSwitchOver -> 1.0");

	/* Front camera MUST never be promoted */
	struct vayu_f42_dual_zoom_cfg front = {
		.zoom_factor = 1.0, .min_zoom = 1.0, .disp_min = 1.0,
		.max_zoom = 5.0, .disp_max = 5.0, .switch_over = 1.0, .disp_switch_over = 1.0,
	};
	EXPECT(!vayu_f42_normalize_dual_zoom_config(true, &front) && !front.promoted, "Front camera never promoted");

	/* Sensor selection by display zoom & device zoom */
	float dig = 0.0f;
	EXPECT_EQ_I(vayu_f42_sensor_for_display_zoom(0.5, &dig), VAYU_F42_SENSOR_OV8856, "0.5x -> OV8856 (s3)");
	EXPECT_NEAR(dig, 1.0, 1e-5, "0.5x digital zoom == 1.0");
	EXPECT_EQ_I(vayu_f42_sensor_for_display_zoom(1.0, &dig), VAYU_F42_SENSOR_IMX582, "1.0x -> IMX582 (s1)");
	EXPECT_NEAR(dig, 1.0, 1e-5, "1.0x digital zoom == 1.0");
	EXPECT_EQ_I(vayu_f42_sensor_for_display_zoom(2.5, &dig), VAYU_F42_SENSOR_IMX582, "2.5x -> IMX582 (s1)");
	EXPECT_NEAR(dig, 2.5, 1e-5, "2.5x digital zoom == 2.5");
	EXPECT_EQ_I(vayu_f42_sensor_for_device_zoom(1.0, &dig), VAYU_F42_SENSOR_OV8856, "dev 1.0 -> OV8856");
	EXPECT_EQ_I(vayu_f42_sensor_for_device_zoom(2.0, &dig), VAYU_F42_SENSOR_IMX582, "dev 2.0 -> IMX582");
	EXPECT_NEAR(dig, 1.0, 1e-5, "dev 2.0 digital zoom == 1.0");
	EXPECT_EQ_I(vayu_f42_sensor_for_device_zoom(4.0, &dig), VAYU_F42_SENSOR_IMX582, "dev 4.0 -> IMX582");
	EXPECT_NEAR(dig, 2.0, 1e-5, "dev 4.0 digital zoom == 2.0");
}

/* ---- 7. Lens IPC & Zero-Freeze Worker Sensor Resolver + Preview Diag --------------------- */

static void
test_ipc_worker_and_preview_diag(void)
{
	char buf[48];
	uint32_t s = 0;
	float z = 0.0f;

	EXPECT(vayu_f42_lens_ipc_format(VAYU_F42_SENSOR_OV8856, 1.0f, buf, sizeof(buf)) > 0, "Format s3 IPC");
	EXPECT(vayu_f42_lens_ipc_parse(buf, &s, &z) && s == VAYU_F42_SENSOR_OV8856 && fabsf(z - 1.0f) < 1e-4f,
	       "Parse s3 IPC roundtrip");

	EXPECT(vayu_f42_lens_ipc_format(VAYU_F42_SENSOR_IMX582, 2.75f, buf, sizeof(buf)) > 0, "Format s1 2.75x IPC");
	EXPECT(vayu_f42_lens_ipc_parse(buf, &s, &z) && s == VAYU_F42_SENSOR_IMX582 && fabsf(z - 2.75f) < 1e-3f,
	       "Parse s1 2.75x IPC roundtrip");

	EXPECT(!vayu_f42_lens_ipc_parse("2 1.0\n", &s, &z), "Reject front sensor 2 in rear lens IPC");
	EXPECT(!vayu_f42_lens_ipc_parse("garbage", &s, &z), "Reject malformed IPC");

	/* Worker resolver: Front camera untouched, DualWide native untouched, Single Wide in-stream handoff */
	uint32_t ws = 0;
	float wz = 0.0f;
	vayu_f42_resolve_worker_sensor(VAYU_F42_SENSOR_S5K3T2, false, true, VAYU_F42_SENSOR_OV8856, 1.0f, 1.0f, &ws, &wz);
	EXPECT_EQ_I(ws, VAYU_F42_SENSOR_S5K3T2, "Front worker never hijacked by rear IPC");

	vayu_f42_resolve_worker_sensor(VAYU_F42_SENSOR_IMX582, true, true, VAYU_F42_SENSOR_OV8856, 1.0f, 1.5f, &ws, &wz);
	EXPECT_EQ_I(ws, VAYU_F42_SENSOR_IMX582, "Native DualWide stream keeps its own sensor");
	EXPECT_NEAR(wz, 1.5, 1e-5, "Native DualWide keeps stream zoom");

	vayu_f42_resolve_worker_sensor(VAYU_F42_SENSOR_IMX582, false, true, VAYU_F42_SENSOR_OV8856, 1.0f, 2.0f, &ws, &wz);
	EXPECT_EQ_I(ws, VAYU_F42_SENSOR_OV8856, "Single-Wide fallback switches in-stream to OV8856 (0.5x)");
	EXPECT_NEAR(wz, 1.0, 1e-5, "Single-Wide 0.5x forces digital zoom 1.0x (no double crop)");

	vayu_f42_resolve_worker_sensor(VAYU_F42_SENSOR_IMX582, false, true, VAYU_F42_SENSOR_IMX582, 1.0f, 2.0f, &ws, &wz);
	EXPECT_EQ_I(ws, VAYU_F42_SENSOR_IMX582, "Single-Wide fallback returns to IMX582 (1x)");
	EXPECT_NEAR(wz, 1.0, 1e-5, "Single-Wide 1x uses IPC 1.0x (not 2.0x cropped)");

	/* Preview diagnostics first-3-frames policy */
	EXPECT(!vayu_f42_preview_diag_should_log(0), "Frame 0 not logged");
	EXPECT(vayu_f42_preview_diag_should_log(1), "Preview frame 1 logged");
	EXPECT(vayu_f42_preview_diag_should_log(2), "Preview frame 2 logged");
	EXPECT(vayu_f42_preview_diag_should_log(3), "Preview frame 3 logged");
	EXPECT(!vayu_f42_preview_diag_should_log(4), "Preview frame 4 quiet");
	EXPECT(!vayu_f42_preview_diag_should_log(100), "Preview frame 100 quiet");
}

int
main(void)
{
	test_bootargs();
	test_avgq_overrides();
	test_arm64_trampoline();
	test_avdev_and_fcs();
	test_cap_extensions();
	test_zoom_control_and_sensor();
	test_ipc_worker_and_preview_diag();

	printf("F42-02 Camera 0.5x Pill tests: %u PASS, %u FAIL\n", g_pass, g_fail);
	return g_fail == 0 ? 0 : 1;
}
