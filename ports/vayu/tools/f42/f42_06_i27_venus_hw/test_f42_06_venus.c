/*
 * test_f42_06_venus.c -- Host C11 unit test for Track F42-06
 * (iOS 27 SM8150 Venus Hardware Video Codec Step 4/15..15/15 Bring-Up)
 *
 * Compile & run:
 *   cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
 *      -o test_f42_06_venus test_f42_06_venus.c && ./test_f42_06_venus
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "vayu_venus_f42_logic.h"

static unsigned g_checks = 0u;
static unsigned g_failures = 0u;

#define CHECK(cond, msg)                                                                   \
	do {                                                                               \
		g_checks++;                                                                \
		if (!(cond)) {                                                             \
			fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));  \
			g_failures++;                                                      \
		}                                                                          \
	} while (0)

static void
test_power_plan_tables(void)
{
	uint8_t plan[VAYU_VENUS_F42_STEPS];
	uint8_t small[4];
	unsigned n;

	/* Mode 4 forward sequence: exact 19 fine-grained steps covering logical stages 1..12 */
	n = vayu_venus_f42_power_plan(VAYU_VENUS_F42_MODE_GDSC_THEN_REST, plan, (unsigned)sizeof(plan));
	CHECK(n == 19u, "mode 4 plan has 19 fine-grained steps (logical stages 1..12)");

	static const uint8_t expected_m4[19] = {
		VAYU_VENUS_F42_RAILS,
		VAYU_VENUS_F42_BCM,
		VAYU_VENUS_F42_GCC_AHB,
		VAYU_VENUS_F42_CC_XO,
		VAYU_VENUS_F42_GCC_XO,
		VAYU_VENUS_F42_PLL0,
		VAYU_VENUS_F42_IRIS_RCG,
		VAYU_VENUS_F42_IRIS_AHB,
		VAYU_VENUS_F42_GDSC_MVSC,
		VAYU_VENUS_F42_MVSC_CORE,
		VAYU_VENUS_F42_GCC_AXIC,
		VAYU_VENUS_F42_GDSC_MVS0,
		VAYU_VENUS_F42_MVS0_CORE,
		VAYU_VENUS_F42_GCC_AXI0,
		VAYU_VENUS_F42_GDSC_MVS1,
		VAYU_VENUS_F42_MVS1_CORE,
		VAYU_VENUS_F42_GCC_AXI1,
		VAYU_VENUS_F42_MMCC_HANDSHAKE,
		VAYU_VENUS_F42_RESETS,
	};
	for (unsigned i = 0u; i < 19u; i++) {
		CHECK(plan[i] == expected_m4[i], "mode 4 forward step matches exact sequence");
	}

	/* Verify mode 4 helpers */
	CHECK(vayu_venus_f42_mmcc_control(VAYU_VENUS_F42_MODE_GDSC_THEN_REST) == 1,
	    "mode 4 mmcc control is tolerant 1");
	CHECK(vayu_venus_f42_mmcc_deferred(VAYU_VENUS_F42_MODE_GDSC_THEN_REST),
	    "mode 4 defers MMCC handshake");
	CHECK(!vayu_venus_f42_clocks_first(VAYU_VENUS_F42_MODE_GDSC_THEN_REST),
	    "mode 4 is not legacy clocks-first");

	/* Modes 0..3 remain 15 steps and unchanged */
	CHECK(vayu_venus_f42_power_plan(0u, plan, (unsigned)sizeof(plan)) == 15u, "mode 0 is 15 steps");
	CHECK(plan[3] == VAYU_VENUS_F42_GDSC_MVSC, "mode 0 puts GDSC_MVSC at step 4");
	CHECK(vayu_venus_f42_power_plan(1u, plan, (unsigned)sizeof(plan)) == 15u, "mode 1 is 15 steps");
	CHECK(plan[3] == VAYU_VENUS_F42_GCC_REST, "mode 1 puts GCC_REST at step 4");
	CHECK(vayu_venus_f42_power_plan(2u, plan, (unsigned)sizeof(plan)) == 15u, "mode 2 is 15 steps");
	CHECK(vayu_venus_f42_power_plan(3u, plan, (unsigned)sizeof(plan)) == 15u, "mode 3 is 15 steps");
	CHECK(vayu_venus_f42_power_plan(99u, plan, (unsigned)sizeof(plan)) == 15u, "unknown mode falls back to legacy");
	CHECK(vayu_venus_f42_power_plan(4u, small, (unsigned)sizeof(small)) == 0u, "small buffer rejected");
	CHECK(vayu_venus_f42_power_plan(4u, NULL, 32u) == 0u, "NULL buffer rejected");

	/* Reverse teardown table for mode 4 is exact mirror of steps 11 -> 1 (minus RESETS and shared RAILS) */
	uint8_t down[VAYU_VENUS_F42_STEPS];
	unsigned dn = vayu_venus_f42_teardown_plan(VAYU_VENUS_F42_MODE_GDSC_THEN_REST, down, (unsigned)sizeof(down));
	CHECK(dn == 17u, "mode 4 reverse teardown has 17 steps");
	for (unsigned i = 0u; i < 17u; i++) {
		/* forward indices 1..17 reversed are 17..1 */
		CHECK(down[i] == expected_m4[17u - i], "mode 4 teardown is exact mirror of forward plan");
	}
}

static void
test_f41b_failure_repro_vs_mode4(void)
{
	struct vayu_venus_f42_hw hw;

	/* Reproduce i27-f41b: mode 1 tries gcc video_axi0 BEFORE GDSC_MVS0 -> stuck CLK_OFF=1 */
	vayu_venus_f42_hw_init(&hw, true, true);
	CHECK(!vayu_venus_f42_power_up(&hw, VAYU_VENUS_F42_MODE_CLOCKS_FIRST_1, 0x3u, 1u),
	    "mode 1 reproduces i27-f41b failure on SM8150");
	CHECK(hw.failed_step == VAYU_VENUS_F42_GCC_REST, "mode 1 fails at step 4 (GCC_REST)");
	CHECK(hw.fail_reason == VAYU_VENUS_F42_ERR_GCC_AXIC_CLK_OFF ||
	      hw.fail_reason == VAYU_VENUS_F42_ERR_GCC_AXI0_CLK_OFF,
	    "mode 1 fails with GCC AXI CLK_OFF=1 because GDSCs are still off");

	/* Verify mode 4 succeeds cleanly on the exact same hardware model */
	vayu_venus_f42_hw_init(&hw, true, true);
	CHECK(vayu_venus_f42_power_up(&hw, VAYU_VENUS_F42_MODE_GDSC_THEN_REST, 0x3u, 1u),
	    "mode 4 succeeds on SM8150 hardware model (mask=0x3)");
	CHECK(hw.fail_reason == VAYU_VENUS_F42_OK, "mode 4 fail_reason is OK");
}

static void
test_mode4_mask03_skips_mvs1_axi1_and_teardown(void)
{
	struct vayu_venus_f42_hw hw;

	vayu_venus_f42_hw_init(&hw, true, true);
	CHECK(vayu_venus_f42_power_up(&hw, VAYU_VENUS_F42_MODE_GDSC_THEN_REST, 0x3u, 1u),
	    "mode 4 mask=0x3 power-up succeeds");

	/* Active domains: mvsc + mvs0 */
	CHECK(hw.rails_on && hw.bcm_mm3_on && hw.bcm_shared_on, "rails + BCMs on");
	CHECK((hw.gdscr_mvsc & VAYU_VENUS_GDSCR_PWR_ON) != 0u, "GDSC_MVSC PWR_ON=1");
	CHECK((hw.gdscr_mvs0 & VAYU_VENUS_GDSCR_PWR_ON) != 0u, "GDSC_MVS0 PWR_ON=1");
	CHECK((hw.cbcr_gcc_axic & VAYU_VENUS_CBCR_CLK_OFF) == 0u, "GCC_AXIC CLK_OFF=0");
	CHECK((hw.cbcr_gcc_axi0 & VAYU_VENUS_CBCR_CLK_OFF) == 0u, "GCC_AXI0 CLK_OFF=0");
	CHECK(hw.mmcc0_touched && hw.mmcc0_acked && hw.mmcc0_ctrl == 1u, "MMCC0 acked with ctrl=1");
	CHECK((hw.gdscr_mvs0 & VAYU_VENUS_GDSCR_HW_CONTROL) != 0u, "GDSC_MVS0 HW_CONTROL set after ack");

	/* Skipped domain: mvs1 + axi1 MUST NOT be touched at all */
	CHECK(!hw.mvs1_touched, "mask=0x3 skips GDSC_MVS1 and MVS1_CORE");
	CHECK(!hw.axi1_touched, "mask=0x3 skips GCC_AXI1 enable and reset");
	CHECK(!hw.ours_gdsc[2] && !hw.ours_mvs1_core && !hw.ours_gcc_axi1, "mvs1/axi1 ownership false");
	CHECK(!hw.mmcc1_touched && !hw.ours_wrapper[2], "MMCC1 untouched for mask=0x3");
	CHECK((hw.gdscr_mvs1 & VAYU_VENUS_GDSCR_PWR_ON) == 0u, "GDSC_MVS1 remains off");
	CHECK((hw.cbcr_gcc_axi1 & VAYU_VENUS_CBCR_ENABLE) == 0u, "GCC_AXI1 enable bit remains 0");

	/* Resets + wrapper polled interrupt mask */
	CHECK(hw.reset_axic_cnt == 1u, "gcc video_axic pulsed once");
	CHECK(hw.reset_mvsc_cnt == 1u, "video_cc mvsc_core pulsed once");
	CHECK(hw.reset_axi0_cnt == 1u, "gcc video_axi0 pulsed once (mask & 2)");
	CHECK(hw.reset_axi1_cnt == 0u, "gcc video_axi1 reset skipped (mask & 4 == 0)");
	CHECK(hw.wrapper_intr_mask == 0u, "wrapper intr_mask kept 0 (polled)");
	CHECK(hw.cpu_a2h_clr == 1u, "cpu_cs A2HSOFTINTCLR written 1");
	CHECK(hw.wrapper_intr_clr == VAYU_VENUS_INTR_ALL, "wrapper intr_clear written 0x1c");

	/* Reverse teardown */
	vayu_venus_f42_power_down(&hw, VAYU_VENUS_F42_MODE_GDSC_THEN_REST);
	CHECK(!hw.teardown_order_violation, "mode 4 mask=0x3 teardown has zero ordering violations");
	CHECK(hw.down_trace_len == 17u, "teardown executed all 17 stages");
	CHECK(!hw.ours_wrapper[1] && !hw.ours_gdsc[1] && !hw.ours_gdsc[0], "GDSCs & wrapper released");
	CHECK(!hw.ours_gcc_axi0 && !hw.ours_gcc_axic && !hw.ours_gcc_xo && !hw.ours_gcc_ahb,
	    "all GCC branches released");
	CHECK(!hw.ours_mvs0_core && !hw.ours_mvsc_core && !hw.ours_iris_ahb && !hw.ours_cc_xo,
	    "all video_cc branches released");
	CHECK(!hw.pll0_on && !hw.iris_rcg_set, "PLL0 and iris RCG restored");
	CHECK((hw.gdscr_mvs0 & VAYU_VENUS_GDSCR_PWR_ON) == 0u, "GDSC_MVS0 collapsed");
	CHECK((hw.gdscr_mvs0 & VAYU_VENUS_GDSCR_HW_CONTROL) != 0u, "GDSC_MVS0 HW_CONTROL restored to initial");
	CHECK(!hw.bcm_mm3_on, "BCM MM3 voted off");
	CHECK(hw.bcm_shared_on && hw.rails_on, "shared SH0/MC0/ACV BCMs and mmcx/mx rails stay up");
}

static void
test_mode4_mask07_includes_mvs1_axi1(void)
{
	struct vayu_venus_f42_hw hw;

	vayu_venus_f42_hw_init(&hw, true, true);
	CHECK(vayu_venus_f42_power_up(&hw, VAYU_VENUS_F42_MODE_GDSC_THEN_REST, 0x7u, 1u),
	    "mode 4 mask=0x7 power-up succeeds");

	CHECK(hw.mvs1_touched && hw.axi1_touched, "mask=0x7 enables GDSC_MVS1, MVS1_CORE, GCC_AXI1");
	CHECK((hw.gdscr_mvs1 & VAYU_VENUS_GDSCR_PWR_ON) != 0u, "GDSC_MVS1 PWR_ON=1");
	CHECK((hw.cbcr_gcc_axi1 & VAYU_VENUS_CBCR_CLK_OFF) == 0u, "GCC_AXI1 CLK_OFF=0");
	CHECK(hw.mmcc1_touched && hw.mmcc1_acked && hw.mmcc1_ctrl == 1u, "MMCC1 acked with ctrl=1");
	CHECK((hw.gdscr_mvs1 & VAYU_VENUS_GDSCR_HW_CONTROL) != 0u, "GDSC_MVS1 HW_CONTROL set after ack");
	CHECK(hw.reset_axic_cnt == 1u && hw.reset_mvsc_cnt == 1u &&
	      hw.reset_axi0_cnt == 1u && hw.reset_axi1_cnt == 1u,
	    "all 4 block resets pulsed for mask=0x7");

	vayu_venus_f42_power_down(&hw, VAYU_VENUS_F42_MODE_GDSC_THEN_REST);
	CHECK(!hw.teardown_order_violation, "mode 4 mask=0x7 teardown has zero ordering violations");
	CHECK(!hw.ours_gdsc[2] && !hw.ours_gcc_axi1 && !hw.ours_mvs1_core && !hw.ours_wrapper[2],
	    "mvs1/axi1/mmcc1 cleanly released on teardown");
	CHECK((hw.gdscr_mvs1 & VAYU_VENUS_GDSCR_PWR_ON) == 0u, "GDSC_MVS1 collapsed");
}

static void
test_mode4_mask01_mvsc_only(void)
{
	struct vayu_venus_f42_hw hw;

	vayu_venus_f42_hw_init(&hw, true, true);
	CHECK(vayu_venus_f42_power_up(&hw, VAYU_VENUS_F42_MODE_GDSC_THEN_REST, 0x1u, 1u),
	    "mode 4 mask=0x1 (mvsc only) power-up succeeds");
	CHECK(!hw.ours_gdsc[1] && !hw.ours_gcc_axi0 && !hw.mmcc0_touched, "mask=0x1 skips mvs0/axi0/mmcc0");
	CHECK(!hw.ours_gdsc[2] && !hw.ours_gcc_axi1 && !hw.mmcc1_touched, "mask=0x1 skips mvs1/axi1/mmcc1");
	CHECK(hw.reset_axic_cnt == 1u && hw.reset_mvsc_cnt == 1u, "mvsc resets pulsed");
	CHECK(hw.reset_axi0_cnt == 0u && hw.reset_axi1_cnt == 0u, "axi0 & axi1 resets skipped");

	vayu_venus_f42_power_down(&hw, VAYU_VENUS_F42_MODE_GDSC_THEN_REST);
	CHECK(!hw.teardown_order_violation, "mode 4 mask=0x1 teardown clean");
}

static void
test_mmcc_no_ack_sw_fallback_vs_legacy_fatal(void)
{
	struct vayu_venus_f42_hw hw;

	/* Mode 4 with MMCC NO-ACK: tolerant! Must succeed and leave mvs0 SW-controlled (bit 1 = 0) */
	vayu_venus_f42_hw_init(&hw, false, false);
	CHECK(vayu_venus_f42_power_up(&hw, VAYU_VENUS_F42_MODE_GDSC_THEN_REST, 0x3u, 1u),
	    "mode 4 succeeds even when wrapper MMCC does not ack");
	CHECK(hw.mmcc0_touched && !hw.mmcc0_acked && hw.mmcc0_ctrl == 1u, "MMCC0 attempted ctrl=1, no ack");
	CHECK((hw.gdscr_mvs0 & VAYU_VENUS_GDSCR_PWR_ON) != 0u, "GDSC_MVS0 stays PWR_ON=1 on no-ack");
	CHECK((hw.gdscr_mvs0 & VAYU_VENUS_GDSCR_HW_CONTROL) == 0u,
	    "GDSC_MVS0 bit 1 (HW_CONTROL) stays 0 (SW-controlled) on no-ack!");
	CHECK(hw.reset_axi0_cnt == 1u && hw.wrapper_intr_mask == 0u, "reaches step 12 resets after no-ack");

	vayu_venus_f42_power_down(&hw, VAYU_VENUS_F42_MODE_GDSC_THEN_REST);
	CHECK(!hw.teardown_order_violation, "no-ack teardown clean");
	CHECK((hw.gdscr_mvs0 & VAYU_VENUS_GDSCR_PWR_ON) == 0u, "GDSC_MVS0 collapsed after SW-controlled run");

	/* Mode 4 mask=0x7 with MMCC0 ack + MMCC1 no-ack */
	vayu_venus_f42_hw_init(&hw, true, false);
	CHECK(vayu_venus_f42_power_up(&hw, VAYU_VENUS_F42_MODE_GDSC_THEN_REST, 0x7u, 1u),
	    "mode 4 mask=0x7 partial ack succeeds");
	CHECK((hw.gdscr_mvs0 & VAYU_VENUS_GDSCR_HW_CONTROL) != 0u, "mvs0 gets HW_CONTROL after ack");
	CHECK((hw.gdscr_mvs1 & VAYU_VENUS_GDSCR_HW_CONTROL) == 0u, "mvs1 stays SW-controlled after no-ack");
	vayu_venus_f42_power_down(&hw, VAYU_VENUS_F42_MODE_GDSC_THEN_REST);
	CHECK(!hw.teardown_order_violation, "partial ack teardown clean");

	/* Legacy mode 0 with MMCC NO-ACK: MUST remain fatal */
	vayu_venus_f42_hw_init(&hw, false, false);
	CHECK(!vayu_venus_f42_power_up(&hw, VAYU_VENUS_F42_MODE_LEGACY, 0x3u, 1u),
	    "legacy mode 0 stays fatal when MMCC does not ack");
	CHECK(hw.fail_reason == VAYU_VENUS_F42_ERR_MMCC_FATAL_NO_ACK, "legacy fail_reason is MMCC fatal");
}

static void
test_partial_failure_rollback(void)
{
	struct vayu_venus_f42_hw hw;

	/* Inject failure at GCC_AXI0 (after GDSC_MVS0 and MVS0_CORE are up) */
	vayu_venus_f42_hw_init(&hw, true, true);
	hw.inject_fail_step = VAYU_VENUS_F42_GCC_AXI0;
	CHECK(!vayu_venus_f42_power_up(&hw, VAYU_VENUS_F42_MODE_GDSC_THEN_REST, 0x3u, 1u),
	    "injected failure at GCC_AXI0 stops power-up");
	CHECK(hw.failed_step == VAYU_VENUS_F42_GCC_AXI0, "failed step recorded accurately");
	CHECK(!hw.mmcc0_touched, "MMCC was not touched before GCC_AXI0 failed");

	vayu_venus_f42_power_down(&hw, VAYU_VENUS_F42_MODE_GDSC_THEN_REST);
	CHECK(!hw.teardown_order_violation, "partial failure rollback has zero ordering violations");
	CHECK(!hw.ours_gdsc[0] && !hw.ours_gdsc[1] && !hw.ours_gcc_axic && !hw.ours_gcc_ahb &&
	      !hw.ours_pll0 && !hw.bcm_mm3_on,
	    "partial failure rollback cleanly unwinds all acquired resources");
}

static void
test_boot_arg_resolution_and_zero_impact(void)
{
	struct vayu_venus_f42_boot_args args;
	struct vayu_venus_f42_boot_cfg cfg;

	/* 1. Default (vayu_venus_vt=0, vayu_venus27=0): ZERO impact */
	memset(&args, 0, sizeof(args));
	vayu_venus_f42_resolve_boot(&args, &cfg);
	CHECK(!cfg.active, "vayu_venus_vt=0 & vayu_venus27=0 -> completely inactive (zero impact)");

	/* Explicit vayu_venus_vt=0 with vayu_venus27=0 -> inactive */
	args.have_vt = true;
	args.vt_mode = 0u;
	args.have_venus27 = true;
	args.venus27 = 0u;
	vayu_venus_f42_resolve_boot(&args, &cfg);
	CHECK(!cfg.active, "explicit vayu_venus_vt=0 vayu_venus27=0 -> inactive");

	/* 2. vayu_venus_vt=1 alone -> auto-defaults g_pwr=4, g_voted=1, gdsc_mask=0x3 */
	memset(&args, 0, sizeof(args));
	args.have_vt = true;
	args.vt_mode = 1u;
	vayu_venus_f42_resolve_boot(&args, &cfg);
	CHECK(cfg.active, "vayu_venus_vt=1 activates Venus");
	CHECK(cfg.pwr == VAYU_VENUS_F42_MODE_GDSC_THEN_REST, "vayu_venus_vt=1 defaults to g_pwr=4");
	CHECK(cfg.voted == 1u, "vayu_venus_vt=1 defaults to g_voted=1");
	CHECK(cfg.gdsc_mask == 0x3u, "vayu_venus_vt=1 defaults to gdsc_mask=0x3 (mvsc+mvs0, no mvs1)");
	CHECK(cfg.level == 2u && cfg.hfi == 1u, "vayu_venus_vt=1 sets level=2 and hfi=1");

	/* 3. vayu_venus_vt=1 with explicit vayu_venus_pwr=N override */
	for (uint32_t m = 0u; m < VAYU_VENUS_F42_MODES; m++) {
		memset(&args, 0, sizeof(args));
		args.have_vt = true;
		args.vt_mode = 1u;
		args.have_pwr = true;
		args.pwr = m;
		vayu_venus_f42_resolve_boot(&args, &cfg);
		CHECK(cfg.pwr == m, "explicit vayu_venus_pwr=N overrides vt default");
	}

	/* 4. vayu_venus_vt=1 with explicit vayu_venus27_voted=0 override */
	memset(&args, 0, sizeof(args));
	args.have_vt = true;
	args.vt_mode = 1u;
	args.have_voted = true;
	args.voted = 0u;
	vayu_venus_f42_resolve_boot(&args, &cfg);
	CHECK(cfg.pwr == 4u && cfg.voted == 0u, "explicit vayu_venus27_voted=0 overrides auto-default");

	/* 5. Out-of-range vayu_venus_pwr=5 clamps to legacy 0 */
	memset(&args, 0, sizeof(args));
	args.have_vt = true;
	args.vt_mode = 1u;
	args.have_pwr = true;
	args.pwr = 5u;
	vayu_venus_f42_resolve_boot(&args, &cfg);
	CHECK(cfg.pwr == VAYU_VENUS_F42_MODE_LEGACY, "invalid vayu_venus_pwr=5 clamps to legacy 0");

	/* 6. Legacy vayu_venus27=1 without vt keeps pwr=0, voted=0, gdsc_mask=1 */
	memset(&args, 0, sizeof(args));
	args.have_venus27 = true;
	args.venus27 = 1u;
	vayu_venus_f42_resolve_boot(&args, &cfg);
	CHECK(cfg.active && cfg.pwr == 0u && cfg.voted == 0u && cfg.gdsc_mask == 1u,
	    "vayu_venus_vt=0 vayu_venus27=1 preserves legacy pwr=0 voted=0 gdsc=1");

	/* 7. Standalone vayu_venus27=1 vayu_venus_pwr=4 auto-enables voted=1 */
	memset(&args, 0, sizeof(args));
	args.have_venus27 = true;
	args.venus27 = 1u;
	args.have_pwr = true;
	args.pwr = 4u;
	vayu_venus_f42_resolve_boot(&args, &cfg);
	CHECK(cfg.active && cfg.pwr == 4u && cfg.voted == 1u,
	    "standalone vayu_venus_pwr=4 defaults voted=1");
}

static void
test_fw_dirs_and_pil_region(void)
{
	const char *dirs[4] = { NULL, NULL, NULL, NULL };
	unsigned n = vayu_venus_f42_fw_search_dirs(dirs, 4u);

	CHECK(n == 3u, "3 firmware search directories configured");
	CHECK(strcmp(dirs[0], "/fw") == 0, "dir[0] is /fw");
	CHECK(strcmp(dirs[1], "/private/bootstrap/fw") == 0, "dir[1] is /private/bootstrap/fw");
	CHECK(strcmp(dirs[2], "/redwood/fw") == 0, "dir[2] is /redwood/fw");

	CHECK(vayu_venus_f42_pil_region_valid(9u, 0x97600000u, 0x500000u),
	    "pil_video_region 0x97600000 + 5 MiB (PAS 9) valid");
	CHECK(!vayu_venus_f42_pil_region_valid(9u, 0x96e00000u, 0x500000u),
	    "forbidden pil_video_region 0x96e00000 rejected");
	CHECK(!vayu_venus_f42_pil_region_valid(9u, 0x97600000u, 0x400000u),
	    "wrong pil_video_region size rejected");
}

int
main(void)
{
	test_power_plan_tables();
	test_f41b_failure_repro_vs_mode4();
	test_mode4_mask03_skips_mvs1_axi1_and_teardown();
	test_mode4_mask07_includes_mvs1_axi1();
	test_mode4_mask01_mvsc_only();
	test_mmcc_no_ack_sw_fallback_vs_legacy_fatal();
	test_partial_failure_rollback();
	test_boot_arg_resolution_and_zero_impact();
	test_fw_dirs_and_pil_region();

	printf("test_f42_06_venus: %u checks, %u failures\n", g_checks, g_failures);
	return g_failures == 0u ? 0 : 1;
}
