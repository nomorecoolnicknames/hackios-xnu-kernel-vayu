/*
 * test_n07_i27.c -- Host C11 unit test suite for Round f38 (n07: iOS 27 Metal planar NV12,
 * ReplayKit VideoToolbox policy, and Prefs27 About state machine).
 *
 * Build & run:
 *   gcc -std=c11 -Wall -Wextra -Werror -O2 -I . test_n07_i27.c -o test_n07_i27 && ./test_n07_i27
 *
 * SPDX-License-Identifier: MIT
 */
#include "vayu_metal27_planar_logic.h"
#include "vayu_replay_policy_f38.h"
#include "vayu_prefs27_f38_logic.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks;
static int g_failed;
static const char *g_case = "?";

static void
begin_case(const char *name)
{
	g_case = name;
}

#define CHECK(cond)                                                                     \
	do {                                                                            \
		g_checks++;                                                             \
		if (!(cond)) {                                                          \
			g_failed++;                                                     \
			printf("FAIL  %-50s  %s:%d  %s\n", g_case, __FILE__, __LINE__,  \
			    #cond);                                                     \
		}                                                                       \
	} while (0)

#define CHECK_STR(got, want)                                                            \
	do {                                                                            \
		const char *g_ = (got);                                                 \
		const char *w_ = (want);                                                \
		g_checks++;                                                             \
		if (g_ == NULL || w_ == NULL || strcmp(g_, w_) != 0) {                  \
			g_failed++;                                                     \
			printf("FAIL  %-50s  %s:%d  got=\"%s\" want=\"%s\"\n", g_case,  \
			    __FILE__, __LINE__, g_ ? g_ : "(null)", w_ ? w_ : "(null)"); \
		}                                                                       \
	} while (0)

/* =========================================================================
 * 1. Metal bi-planar NV12 ('420f'/'420v') & 10-bit ('x420') tests
 * ========================================================================= */

static void
test_planar_bootargs(void)
{
	struct vayu_planar_cfg cfg;

	begin_case("planar bootargs: default off");
	vayu_planar_cfg_parse(NULL, &cfg);
	CHECK(cfg.umbrella == 0 && cfg.planar_mode == 0 && cfg.ui_clean == 0);
	vayu_planar_cfg_parse("metal=4 vayu_metal27_planar=1 vayu_metal27_ui_clean=1", &cfg);
	CHECK(cfg.umbrella == 0 && cfg.planar_mode == 0 && cfg.ui_clean == 0);
	vayu_planar_cfg_parse("vayu_i27_f38=0 vayu_metal27_planar=1", &cfg);
	CHECK(cfg.umbrella == 0 && cfg.planar_mode == 0);

	begin_case("planar bootargs: opt-in with umbrella");
	vayu_planar_cfg_parse("vayu_i27_f38=1 vayu_metal27_planar=1", &cfg);
	CHECK(cfg.umbrella == 1 && cfg.planar_mode == 1 && cfg.ui_clean == 0);
	vayu_planar_cfg_parse("vayu_i27_f38=1 vayu_metal27_planar=2 vayu_metal27_ui_clean=1", &cfg);
	CHECK(cfg.umbrella == 1 && cfg.planar_mode == 2 && cfg.ui_clean == 1);

	begin_case("planar bootargs: long (>4KB) cmdline & prefix safety");
	{
		char big[6000];
		memset(big, 'x', 4500);
		big[4500] = ' ';
		snprintf(big + 4501, sizeof(big) - 4501,
		    "vayu_i27_f380=1 vayu_i27_f38=1 vayu_metal27_planar=1 vayu_metal27_ui_clean=1");
		vayu_planar_cfg_parse(big, &cfg);
		CHECK(cfg.umbrella == 1 && cfg.planar_mode == 1 && cfg.ui_clean == 1);
	}
}

static void
test_planar_validation_and_alignment(void)
{
	struct vayu_planar_spec s;
	struct vayu_planar_plan p;

	begin_case("planar: 420f 1080x2400 plane 0 R8Unorm writable (aligned)");
	memset(&s, 0, sizeof(s));
	s.fourcc = VAYU_FOURCC_420F;
	s.plane_count = 2;
	s.plane_index = 0;
	s.pixel_format = VAYU_MTL_FMT_R8_UNORM;
	s.tex_width = 1080;
	s.tex_height = 2400;
	s.usage = VAYU_MTL_USAGE_SHADER_WRITE | VAYU_MTL_USAGE_RENDER_TARGET;
	s.surface_width = 1080;
	s.surface_height = 2400;
	s.surface_base_offset = 64;
	s.plane_width = 1080;
	s.plane_height = 2400;
	s.plane_offset = 0;
	s.plane_row_bytes = 1088;	/* 17 * 64 */
	s.surface_alloc_size = 64u + 1088ull * 2400u + 1088ull * 1200u + 4096u;
	CHECK(vayu_planar_validate(&s, &p) == VAYU_PLANAR_OK);
	CHECK(p.bpp == 1u);
	CHECK(p.row_copy_bytes == 1080u);
	CHECK(p.gpu_buffer_offset == 64u);
	CHECK(p.pitch_align == 0u);
	CHECK(p.writable == true);
	CHECK(p.can_direct_wrap == true);
	CHECK((p.effective_usage & (VAYU_MTL_USAGE_SHADER_READ | VAYU_MTL_USAGE_SHADER_WRITE |
	    VAYU_MTL_USAGE_RENDER_TARGET)) == 7u);

	begin_case("planar: 420f 1080x2400 plane 1 RG8Unorm writable (aligned)");
	s.plane_index = 1;
	s.pixel_format = VAYU_MTL_FMT_RG8_UNORM;
	s.tex_width = 540;
	s.tex_height = 1200;
	s.plane_width = 540;
	s.plane_height = 1200;
	s.plane_offset = 1088ull * 2400u;	/* multiple of 64 */
	s.plane_row_bytes = 1152;		/* 9 * 128 -> pitch_align = 1 */
	s.surface_alloc_size = 64u + s.plane_offset + 1152ull * 1200u;
	CHECK(vayu_planar_validate(&s, &p) == VAYU_PLANAR_OK);
	CHECK(p.bpp == 2u);
	CHECK(p.row_copy_bytes == 1080u);
	CHECK(p.gpu_buffer_offset == 64u + 1088ull * 2400u);
	CHECK(p.pitch_align == 1u);
	CHECK(p.writable == true);
	CHECK(p.can_direct_wrap == true);

	begin_case("planar: 420v unaligned rowBytes -> shadow required (can_direct_wrap=false)");
	s.fourcc = VAYU_FOURCC_420V;
	s.plane_row_bytes = 1084;		/* not a multiple of 64 */
	CHECK(vayu_planar_validate(&s, &p) == VAYU_PLANAR_OK);
	CHECK(p.can_direct_wrap == false);
	CHECK(p.writable == true);

	begin_case("planar: 10-bit x420 plane 0 R16Unorm & plane 1 RG16Unorm");
	s.fourcc = VAYU_FOURCC_X420;
	s.plane_index = 0;
	s.pixel_format = VAYU_MTL_FMT_R16_UNORM;
	s.tex_width = 540;
	s.tex_height = 1200;
	s.plane_width = 540;
	s.plane_height = 1200;
	s.plane_offset = 0;
	s.plane_row_bytes = 1152;
	s.surface_alloc_size = 64u + 1152ull * 1200u + 1152ull * 600u;
	CHECK(vayu_planar_validate(&s, &p) == VAYU_PLANAR_OK);
	CHECK(p.bpp == 2u);
	s.plane_index = 1;
	s.pixel_format = VAYU_MTL_FMT_RG16_UNORM;
	s.tex_width = 270;
	s.tex_height = 600;
	s.plane_width = 270;
	s.plane_height = 600;
	s.plane_offset = 1152ull * 1200u;
	s.plane_row_bytes = 1152;
	CHECK(vayu_planar_validate(&s, &p) == VAYU_PLANAR_OK);
	CHECK(p.bpp == 4u);

	begin_case("planar: negative validation (mismatch, bounds, stride, overflow)");
	s.fourcc = VAYU_FOURCC_420F;
	s.plane_index = 0;
	s.pixel_format = VAYU_MTL_FMT_RG8_UNORM;	/* wrong format for plane 0 */
	CHECK(vayu_planar_validate(&s, &p) == VAYU_PLANAR_ERR_FORMAT);
	s.plane_index = 1;
	s.pixel_format = VAYU_MTL_FMT_R16_UNORM;	/* 1-ch 2B must NOT match 2-ch UV plane 1 */
	CHECK(vayu_planar_validate(&s, &p) == VAYU_PLANAR_ERR_FORMAT);
	s.pixel_format = VAYU_MTL_FMT_RG8_UNORM;
	s.plane_index = 2;				/* plane out of range */
	CHECK(vayu_planar_validate(&s, &p) == VAYU_PLANAR_ERR_PLANE);
	s.plane_index = 1;
	s.plane_row_bytes = 500;			/* < 270 * 2 = 540 */
	CHECK(vayu_planar_validate(&s, &p) == VAYU_PLANAR_ERR_STRIDE);
	s.plane_row_bytes = 576;
	s.surface_alloc_size = s.plane_offset + 100u;	/* truncated surface */
	CHECK(vayu_planar_validate(&s, &p) == VAYU_PLANAR_ERR_BOUNDS);
	s.surface_base_offset = UINT64_MAX - 8u;	/* offset overflow */
	s.plane_offset = 64u;
	s.surface_alloc_size = 0;
	CHECK(vayu_planar_validate(&s, &p) == VAYU_PLANAR_ERR_BOUNDS);
	s.surface_base_offset = 0;
	s.fourcc = 0x42475241u;				/* 'BGRA' is not bi-planar */
	CHECK(vayu_planar_validate(&s, &p) == VAYU_PLANAR_ERR_FOURCC);
}

static void
test_planar_writeback_and_refresh_memory(void)
{
	/* Simulate a 540x120 NV12 '420f' IOSurface with UNALIGNED pitches & canary guard bytes */
	const uint32_t w = 540, h = 120;
	const uint32_t cw = w / 2, ch = h / 2;
	const uint32_t p0_row = 544;		/* 4 bytes padding per row */
	const uint32_t p1_row = 548;		/* 8 bytes padding per row */
	const uint64_t gpu_p0_pitch = vayu_planar_a6xx_pitch(w, 1);	/* 576 */
	const uint64_t gpu_p1_pitch = vayu_planar_a6xx_pitch(cw, 2);	/* 640 */
	const size_t canary_pre = 64, canary_mid = 64, canary_post = 64;
	const size_t p0_bytes = (size_t)p0_row * h;
	const size_t p1_bytes = (size_t)p1_row * ch;
	const size_t surf_total = canary_pre + p0_bytes + canary_mid + p1_bytes + canary_post;

	uint8_t *surf = (uint8_t *)malloc(surf_total);
	uint8_t *gpu_y = (uint8_t *)calloc(h, (size_t)gpu_p0_pitch);
	uint8_t *gpu_uv = (uint8_t *)calloc(ch, (size_t)gpu_p1_pitch);
	CHECK(surf != NULL && gpu_y != NULL && gpu_uv != NULL);
	CHECK(gpu_p0_pitch == 576u && gpu_p1_pitch == 640u);

	memset(surf, 0xA5, surf_total);
	uint8_t *plane0 = surf + canary_pre;
	uint8_t *plane1 = plane0 + p0_bytes + canary_mid;

	/* Fill GPU shadow textures as if rendered by replayd's RGB->NV12 shader */
	for (uint32_t y = 0; y < h; y++) {
		for (uint32_t x = 0; x < w; x++) {
			gpu_y[y * gpu_p0_pitch + x] = (uint8_t)((x * 3u + y * 7u + 17u) & 0xFFu);
		}
	}
	for (uint32_t y = 0; y < ch; y++) {
		for (uint32_t x = 0; x < cw; x++) {
			gpu_uv[y * gpu_p1_pitch + x * 2u + 0u] = (uint8_t)((x * 5u + y * 11u + 3u) & 0xFFu);
			gpu_uv[y * gpu_p1_pitch + x * 2u + 1u] = (uint8_t)((x * 9u + y * 13u + 91u) & 0xFFu);
		}
	}

	begin_case("planar writeback: GPU Y/UV -> locked IOSurface planes + zero canary corruption");
	CHECK(vayu_planar_writeback_plane(plane0, p0_row, w, h, gpu_y, gpu_p0_pitch, w, h, 1));
	CHECK(vayu_planar_writeback_plane(plane1, p1_row, cw, ch, gpu_uv, gpu_p1_pitch, cw, ch, 2));

	/* Verify every Y pixel and every row-padding canary */
	int bad = 0;
	for (size_t i = 0; i < canary_pre; i++) if (surf[i] != 0xA5) bad++;
	for (uint32_t y = 0; y < h; y++) {
		for (uint32_t x = 0; x < w; x++) {
			uint8_t want = (uint8_t)((x * 3u + y * 7u + 17u) & 0xFFu);
			if (plane0[y * p0_row + x] != want) bad++;
		}
		for (uint32_t x = w; x < p0_row; x++) {
			if (plane0[y * p0_row + x] != 0xA5) bad++;
		}
	}
	for (size_t i = 0; i < canary_mid; i++) if (plane0[p0_bytes + i] != 0xA5) bad++;
	for (uint32_t y = 0; y < ch; y++) {
		for (uint32_t x = 0; x < cw; x++) {
			uint8_t want_u = (uint8_t)((x * 5u + y * 11u + 3u) & 0xFFu);
			uint8_t want_v = (uint8_t)((x * 9u + y * 13u + 91u) & 0xFFu);
			if (plane1[y * p1_row + x * 2u + 0u] != want_u) bad++;
			if (plane1[y * p1_row + x * 2u + 1u] != want_v) bad++;
		}
		for (uint32_t x = cw * 2u; x < p1_row; x++) {
			if (plane1[y * p1_row + x] != 0xA5) bad++;
		}
	}
	for (size_t i = 0; i < canary_post; i++) if (plane1[p1_bytes + i] != 0xA5) bad++;
	CHECK(bad == 0);

	begin_case("planar refresh: CPU plane edit -> GPU shadow texture");
	plane0[10u * p0_row + 25u] = 0xEE;
	plane1[5u * p1_row + 12u * 2u + 1u] = 0xCC;
	memset(gpu_y, 0, h * (size_t)gpu_p0_pitch);
	memset(gpu_uv, 0, ch * (size_t)gpu_p1_pitch);
	CHECK(vayu_planar_refresh_plane(gpu_y, gpu_p0_pitch, w, h, plane0, p0_row, w, h, 1));
	CHECK(vayu_planar_refresh_plane(gpu_uv, gpu_p1_pitch, cw, ch, plane1, p1_row, cw, ch, 2));
	CHECK(gpu_y[10u * gpu_p0_pitch + 25u] == 0xEE);
	CHECK(gpu_uv[5u * gpu_p1_pitch + 12u * 2u + 1u] == 0xCC);

	begin_case("swizzleKey: identity 0, non-identity unique");
	CHECK(vayu_metal_swizzle_key(2, 3, 4, 5) == 0u);
	CHECK(vayu_metal_swizzle_key(2, 2, 2, 2) == 0x02020202u);
	CHECK(vayu_metal_swizzle_key(1, 1, 1, 2) == 0x02010101u);

	free(surf);
	free(gpu_y);
	free(gpu_uv);
}

/* =========================================================================
 * 2. ReplayKit f38 VideoToolbox policy tests
 * ========================================================================= */

static void
test_replay_policy_f38(void)
{
	struct vayu_replay_cfg cfg;
	struct vayu_replay_retry_plan plan;

	begin_case("replay f38: opt-in gating & error code softening");
	vayu_replay_cfg_parse("", &cfg);
	CHECK(cfg.enc == 0 && cfg.f38_on == 0 && cfg.hevc_fallback == 0);
	vayu_replay_cfg_parse("vayu_replay_f38=1", &cfg);
	CHECK(cfg.f38_on == 0 && cfg.enc == 0);
	vayu_replay_cfg_parse("vayu_i27_f38=1 vayu_replay_f38=1 vayu_replay_dirs=1", &cfg);
	CHECK(cfg.f38_on == 1 && cfg.enc == 1 && cfg.hevc_fallback == 1 && cfg.unknown == 0);

	/* Real Apple kVTPropertyNotSupportedErr (-12900) AND legacy (-12100) softened ONLY on SW */
	CHECK(vayu_replay_should_soften_status(-12900, 1) == true);
	CHECK(vayu_replay_should_soften_status(-12900, 0) == false);
	CHECK(vayu_replay_should_soften_status(-12100, 1) == true);
	CHECK(vayu_replay_should_soften_status(-12100, 0) == false);
	/* Fatal errors NEVER softened */
	CHECK(vayu_replay_should_soften_status(-12902, 1) == false);
	CHECK(vayu_replay_should_soften_status(-12903, 1) == false);
	CHECK(vayu_replay_should_soften_status(-12904, 1) == false);
	CHECK(vayu_replay_should_soften_status(-12908, 1) == false);
	CHECK(vayu_replay_should_soften_status(-12912, 1) == false);
	CHECK(vayu_replay_should_soften_status(0, 1) == false);

	begin_case("replay f38: spec actions & H264EntropyMode");
	CHECK(vayu_replay_spec_action_for_key("EnableHardwareAcceleratedVideoEncoder") ==
	    VAYU_REPLAY_SPEC_SET_FALSE);
	CHECK(vayu_replay_spec_action_for_key("RequireHardwareAcceleratedVideoEncoder") ==
	    VAYU_REPLAY_SPEC_REMOVE);
	CHECK(vayu_replay_is_hw_only_prop("H264EntropyMode") == true);
	CHECK(vayu_replay_is_hw_only_prop("ProfileLevel") == true);
	CHECK(vayu_replay_is_hw_only_prop("AverageBitRate") == false);
	CHECK(vayu_replay_is_hw_only_prop("ExpectedFrameRate") == false);

	begin_case("replay f38: -12912/-12908/-12900 retry plan with captured anon-5");
	CHECK(vayu_replay_retry_plan_for_failure(&cfg, VAYU_REPLAY_CODEC_HEVC, -12912, 0,
	    "anon-5", &plan) == true);
	CHECK(plan.action == VAYU_REPLAY_RETRY_SAME_CODEC_WITH_SOFTWARE_ENCODER);
	CHECK(plan.codec_type == VAYU_REPLAY_CODEC_HEVC);
	CHECK(plan.force_enable_false == 1 && plan.force_require_false == 1 && plan.set_encoder_id == 1);
	CHECK_STR(plan.encoder_id, "anon-5");
	/* No second retry */
	CHECK(vayu_replay_retry_plan_for_failure(&cfg, VAYU_REPLAY_CODEC_HEVC, -12912, 1,
	    "anon-5", &plan) == false);
	/* H.264 -> HEVC fallback */
	CHECK(vayu_replay_retry_plan_for_failure(&cfg, VAYU_REPLAY_CODEC_H264, -12908, 0,
	    NULL, &plan) == true);
	CHECK(plan.action == VAYU_REPLAY_RETRY_HEVC_WITH_SOFTWARE_ENCODER);
	CHECK_STR(plan.encoder_id, VAYU_REPLAY_SOFTWARE_HEVC_ENCODER_ID);
}

/* =========================================================================
 * 3. Prefs27 f38 About state machine tests
 * ========================================================================= */

static void
test_prefs27_f38_state_machine(void)
{
	struct vp38_observation o;
	struct vp38_vc_ring ring;

	begin_case("prefs27 f38: strict opt-in gating");
	CHECK(vp38_gate("") == 0);
	CHECK(vp38_gate("vayu_prefs27_f38=1") == 0);
	CHECK(vp38_gate("vayu_i27_f38=0 vayu_prefs27_f38=1") == 0);
	CHECK(vp38_gate("vayu_i27_f38=1 vayu_prefs27_f38=1") == 1);
	CHECK(vp38_native_push_on("vayu_i27_f38=1 vayu_prefs27_f38=1") == 1);
	CHECK(vp38_native_push_on("vayu_i27_f38=1 vayu_prefs27_f38=1 vayu_about27_native_push=0") == 0);
	CHECK(vp38_mg_patch_on("vayu_about27_mg_patch=1") == 0);
	CHECK(vp38_mg_patch_on("vayu_i27_f38=1 vayu_about27_mg_patch=1") == 1);

	begin_case("prefs27 f38: English & Russian About / General titles");
	CHECK(vp38_title_is_about("About") == 1);
	CHECK(vp38_title_is_about("  ABOUT  ") == 1);
	CHECK(vp38_title_is_about("\xD0\x9E\xD0\xB1 \xD1\x8D\xD1\x82\xD0\xBE\xD0\xBC "
	    "\xD1\x83\xD1\x81\xD1\x82\xD1\x80\xD0\xBE\xD0\xB9\xD1\x81\xD1\x82\xD0\xB2\xD0\xB5") == 1);
	CHECK(vp38_title_is_about("\xD0\x9E\xD0\x91 \xD0\xA3\xD0\xA1\xD0\xA2\xD0\xA0\xD0\x9E\xD0\x99\xD0\xA1\xD0\xA2\xD0\x92\xD0\x95") == 1);
	CHECK(vp38_title_is_about("General") == 0);
	CHECK(vp38_title_is_general("General") == 1);
	CHECK(vp38_title_is_general("\xD0\x9E\xD1\x81\xD0\xBD\xD0\xBE\xD0\xB2\xD0\xBD\xD1\x8B\xD0\xB5") == 1);

	begin_case("prefs27 f38: iOS 27 untitled SwiftUI/EXHost pushed from General -> WATCH -> NATIVE_FIRST -> POPULATE");
	memset(&o, 0, sizeof(o));
	o.native_push_on = 1;
	o.is_hosting = 1;		/* _TtGC7SwiftUI19UIHostingController... */
	o.parent_is_general = 1;	/* parent is "Основные" / "General" */
	o.depth_after = 2;
	/* At push time, title is nil (title_is_about=0, title_is_other_nonempty=0): MUST WATCH, NEVER mutate! */
	CHECK(vp38_push_decide(&o) == VP38_ACT_WATCH);

	/* At 600ms: still blank, native PSGAboutController not tried yet -> NATIVE_FIRST */
	o.subviews = 2;
	o.table_rows = 0;
	o.non_empty_labels = 0;
	CHECK(vp38_recheck_decide(&o) == VP38_ACT_NATIVE_FIRST);

	/* At 1200ms after PSGAboutController still produced 0 rows -> POPULATE */
	o.native_tried_for_vc = 1;
	CHECK(vp38_recheck_decide(&o) == VP38_ACT_POPULATE);

	/* After populate -> LEAVE */
	o.populated_for_vc = 1;
	CHECK(vp38_recheck_decide(&o) == VP38_ACT_LEAVE);

	begin_case("prefs27 f38: populated native pane or other General pane (Software Update) -> LEAVE");
	memset(&o, 0, sizeof(o));
	o.native_push_on = 1;
	o.is_hosting = 1;
	o.parent_is_general = 1;
	o.depth_after = 2;
	o.title_is_other_nonempty = 1;	/* e.g. "Software Update" */
	CHECK(vp38_push_decide(&o) == VP38_ACT_LEAVE);
	CHECK(vp38_recheck_decide(&o) == VP38_ACT_LEAVE);

	o.title_is_other_nonempty = 0;
	o.title_is_about = 1;
	o.table_rows = 8;		/* Apple's pane drew real rows */
	CHECK(vp38_recheck_decide(&o) == VP38_ACT_LEAVE);

	begin_case("prefs27 f38: per-VC tracking allows Back + re-tap About");
	memset(&ring, 0, sizeof(ring));
	vp38_vc_stage_set(&ring, 0x10001000u, 2);
	CHECK(vp38_vc_stage_get(&ring, 0x10001000u) == 2);
	CHECK(vp38_vc_stage_get(&ring, 0x20002000u) == 0);	/* fresh tap after Back is allowed! */

	begin_case("prefs27 f38: deadlock & re-entrancy guard");
	{
		int g = 0;
		CHECK(vp38_hook_body_allowed(&g, 1) == 0);	/* never touch replaced API */
		CHECK(vp38_hook_body_allowed(&g, 0) == 1);
		CHECK(vp38_hook_body_allowed(&g, 0) == 0);	/* nested call blocked */
		vp38_hook_body_done(&g);
		CHECK(vp38_hook_body_allowed(&g, 0) == 1);
		vp38_hook_body_done(&g);
	}

	begin_case("prefs27 f38: GB/GiB device-fact formatters");
	{
		char buf[32];
		vp38_format_gb(128000000000ULL, buf, sizeof(buf));
		CHECK_STR(buf, "128 GB");
		vp38_format_gib(8ULL * 1073741824ULL, buf, sizeof(buf));
		CHECK_STR(buf, "8 GB");
	}
}

int
main(void)
{
	test_planar_bootargs();
	test_planar_validation_and_alignment();
	test_planar_writeback_and_refresh_memory();
	test_replay_policy_f38();
	test_prefs27_f38_state_machine();

	printf("test_n07_i27: %d checks, %d failed\n", g_checks, g_failed);
	return g_failed == 0 ? 0 : 1;
}
