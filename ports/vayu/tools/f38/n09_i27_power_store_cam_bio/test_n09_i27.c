/*
 * test_n09_i27.c -- C11 host unit tests for iOS 27 (xnu12377, Round f38 n09)
 *                   Power/Thermal, App Store/WeatherKit (arm64e), Camera/Torch/Mic, Touch ID.
 *
 * Build & run:
 *   cc -std=c11 -Wall -Wextra -Werror -O2 \
 *      -I/home/vlad/brawl2/f38-work/ctx/i27_ul/f33 \
 *      -I/home/vlad/brawl2/f38-work/ctx/i16_sapd/f11b_store \
 *      -I/home/vlad/brawl2/f38-work/ctx/i16_sapd/f11b_compat \
 *      -o test_n09_i27 test_n09_i27.c && ./test_n09_i27
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vayu_i27_n09_logic.h"
#include "vayu_cpufreq_f33_logic.h"
#include "vayu_mescal_logic.h"
#include "vayu_compat_logic.h"

static unsigned g_checks;

#define CHECK(cond) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
		exit(1); \
	} \
	g_checks++; \
} while (0)

/* ---- 1. Boot-arg parser & default-off invariance ----------------------------------------------- */

static void
test_bootargs_default_off_and_overrides(void)
{
	struct vayu_n09_power_cfg cfg;

	/* Empty, NULL, explicit 0, and look-alike tokens must keep everything OFF */
	vayu_n09_power_cfg_parse(NULL, &cfg);
	CHECK(cfg.l3_low == 0 && cfg.l3_hyst == 0 && cfg.ddr_off_vote == 0 &&
	      cfg.glink_idle_ms == 0 && cfg.chg_sdp_cap == 0 && cfg.cpu_suspend == 0);

	vayu_n09_power_cfg_parse("vayu_i27_f38=0 xvayu_i27_f38=1 vayu_i27_f38_extra=1", &cfg);
	CHECK(cfg.l3_low == 0 && cfg.l3_hyst == 0 && cfg.ddr_off_vote == 0 &&
	      cfg.glink_idle_ms == 0 && cfg.chg_sdp_cap == 0 && cfg.cpu_suspend == 0);

	/* Umbrella enables f37b defaults; cpu_suspend remains explicit-only */
	vayu_n09_power_cfg_parse("vayu27=1 vayu_i27_f38=1", &cfg);
	CHECK(cfg.l3_low == 1);
	CHECK(cfg.l3_hyst == 1);
	CHECK(cfg.ddr_off_vote == 4096);
	CHECK(cfg.glink_idle_ms == 10);
	CHECK(cfg.chg_sdp_cap == 1);
	CHECK(cfg.cpu_suspend == 0);

	/* Explicit =0 overrides umbrella; explicit values override umbrella & clamp */
	vayu_n09_power_cfg_parse(
	    "vayu_i27_f38=1 vayu_l3_low=0 vayu_ddr_off_vote=0 vayu_glink_idle_ms=99 "
	    "vayu_chg_sdp_cap=0 cpu_suspend=2", &cfg);
	CHECK(cfg.l3_low == 0);
	CHECK(cfg.l3_hyst == 1);
	CHECK(cfg.ddr_off_vote == 0);
	CHECK(cfg.glink_idle_ms == 50); /* clamped to 50 ms */
	CHECK(cfg.chg_sdp_cap == 0);
	CHECK(cfg.cpu_suspend == 2);

	/* Last token wins */
	vayu_n09_power_cfg_parse("vayu_ddr_off_vote=2048 vayu_ddr_off_vote=6144", &cfg);
	CHECK(cfg.ddr_off_vote == 6144);
}

/* ---- 2. Power / Thermal: L3 hysteresis, DDR safety + f33 compatibility, GLINK, SDP cap --------- */

static void
test_power_l3_hysteresis(void)
{
	struct vayu_n09_l3_state st = { .written_row = 10, .top_row = 10, .pending_valid = false };
	const uint64_t MS = 1000000ULL;

	/* Step down from top (10 -> 0) is immediate even with hyst_on=true */
	CHECK(vayu_n09_l3_should_write(&st, 0, 1000 * MS, true));
	CHECK(st.written_row == 0);

	/* Step up to top (0 -> 10) is held for 500 ms */
	CHECK(!vayu_n09_l3_should_write(&st, 10, 1100 * MS, true));
	CHECK(st.written_row == 0);
	CHECK(!vayu_n09_l3_should_write(&st, 10, 1599 * MS, true));
	CHECK(st.written_row == 0);

	/* At 1100 + 500 ms -> allowed */
	CHECK(vayu_n09_l3_should_write(&st, 10, 1600 * MS, true));
	CHECK(st.written_row == 10);

	/* Re-dropping cancels pending raise */
	CHECK(vayu_n09_l3_should_write(&st, 0, 2000 * MS, true));
	CHECK(!vayu_n09_l3_should_write(&st, 10, 2100 * MS, true));
	CHECK(!vayu_n09_l3_should_write(&st, 0, 2300 * MS, true)); /* already at 0, clears pending */
	CHECK(!st.pending_valid);
	CHECK(!vayu_n09_l3_should_write(&st, 10, 2700 * MS, true)); /* must wait fresh 500 ms */
	CHECK(vayu_n09_l3_should_write(&st, 10, 3200 * MS, true));

	/* With hyst_on=false, step up is immediate */
	CHECK(vayu_n09_l3_should_write(&st, 0, 4000 * MS, false));
	CHECK(vayu_n09_l3_should_write(&st, 10, 4001 * MS, false));
}

static void
test_power_ddr_and_f33_compat(void)
{
	/* Build a realistic big-cluster ladder for vayu_cpufreq_f33_logic.h */
	struct vayu_cf33_ladder ladder;
	memset(&ladder, 0, sizeof(ladder));
	ladder.steps = 4;
	ladder.step[0] = (struct vayu_cf33_step){ .row = 20, .khz = 2419200 };
	ladder.step[1] = (struct vayu_cf33_step){ .row = 14, .khz = 1804800 };
	ladder.step[2] = (struct vayu_cf33_step){ .row = 10, .khz = 1516800 };
	ladder.step[3] = (struct vayu_cf33_step){ .row = 0,  .khz = 710400  };

	struct vayu_cf33_policy cf_pol;
	vayu_cf33_policy_clear(&cf_pol);
	cf_pol.busy_floor_mhz = 1500;
	cf_pol.busy_pct = 50;
	cf_pol.on = true;

	/* Case A: Screen hold ON, quiet load -> f33 does NOT override screen_hold */
	struct vayu_cf33_input cf_in = {
		.busy_pct = 10, .safety_row = 20, .compile_khz = 0, .wake = false, .screen_hold = true
	};
	struct vayu_cf33_output cf_out;
	vayu_cf33_decide(&cf_pol, &cf_in, &ladder, &cf_out);
	CHECK(!cf_out.on);
	CHECK(!cf_out.screen_overridden);

	struct vayu_n09_ddr_in ddr = {
		.ready = true,
		.screen_hold = true,
		.camera_streaming = false,
		.cf33_screen_overridden = cf_out.screen_overridden,
		.uptime_ns = 90ULL * 1000000000ULL,
		.idle_passes = 100,
		.active_vote = 16383,
		.off_vote = 4096,
	};
	/* All 5 safety guards satisfied -> drops to 4096 */
	CHECK(vayu_n09_ddr_target_vote(&ddr) == 4096);

	/* Guard 1: uptime < 90s -> stays at 16383 */
	ddr.uptime_ns = 89ULL * 1000000000ULL;
	CHECK(vayu_n09_ddr_target_vote(&ddr) == 16383);
	ddr.uptime_ns = 90ULL * 1000000000ULL;

	/* Guard 2: idle_passes < 100 -> stays at 16383 */
	ddr.idle_passes = 99;
	CHECK(vayu_n09_ddr_target_vote(&ddr) == 16383);
	ddr.idle_passes = 100;

	/* Guard 3: active camera streaming -> MUST stay at 16383 */
	ddr.camera_streaming = true;
	CHECK(vayu_n09_ddr_target_vote(&ddr) == 16383);
	ddr.camera_streaming = false;

	/* Guard 4: f33 busy floor overrides screen_hold (e.g. Metal shader compile during blank) */
	cf_in.busy_pct = 85;
	vayu_cf33_decide(&cf_pol, &cf_in, &ladder, &cf_out);
	CHECK(cf_out.on && cf_out.screen_overridden && cf_out.row == 10);
	ddr.cf33_screen_overridden = cf_out.screen_overridden;
	CHECK(vayu_n09_ddr_target_vote(&ddr) == 16383);

	/* Guard 5: thermal safety cap beats f33 floor AND still never violates safety_row */
	cf_in.safety_row = 0; /* hot thermal level 2 */
	vayu_cf33_decide(&cf_pol, &cf_in, &ladder, &cf_out);
	CHECK(cf_out.safety_capped && !cf_out.screen_overridden);
	CHECK(vayu_cf33_resolve(0, 710400, 0, &cf_out, NULL) == 0);

	/* Guard 6: screen wakes up -> immediate restore to 16383 */
	ddr.cf33_screen_overridden = false;
	ddr.screen_hold = false;
	CHECK(vayu_n09_ddr_target_vote(&ddr) == 16383);
}

static void
test_power_glink_and_chg_sdp_cap(void)
{
	/* GLINK backoff disabled when glink_idle_ms == 0 */
	CHECK(vayu_n09_glink_sleep_us(0, 500, 200ULL * 1000000ULL, true) == 1000u);
	/* Deferred before 90s warmup */
	CHECK(vayu_n09_glink_sleep_us(10, 500, 89ULL * 1000000ULL, true) == 1000u);
	/* Deferred before 100 idle passes */
	CHECK(vayu_n09_glink_sleep_us(10, 99, 120ULL * 1000000ULL, true) == 1000u);
	/* Active display on -> 10 ms; display off -> 25 ms */
	CHECK(vayu_n09_glink_sleep_us(10, 100, 90ULL * 1000000ULL, false) == 10000u);
	CHECK(vayu_n09_glink_sleep_us(10, 100, 90ULL * 1000000ULL, true) == 25000u);
	/* Explicit 40 ms stays 40 ms on display off; >50 ms clamped to 50 ms */
	CHECK(vayu_n09_glink_sleep_us(40, 100, 90ULL * 1000000ULL, true) == 40000u);
	CHECK(vayu_n09_glink_sleep_us(80, 100, 90ULL * 1000000ULL, false) == 50000u);

	/* PM8150B SDP cap: pure SDP (bit 0 only) capped at 500 mA */
	CHECK(vayu_n09_chg_is_pure_sdp(0x01));
	CHECK(!vayu_n09_chg_is_pure_sdp(0x04)); /* CDP */
	CHECK(!vayu_n09_chg_is_pure_sdp(0x05)); /* SDP+CDP */
	CHECK(!vayu_n09_chg_is_pure_sdp(0x08)); /* DCP */
	CHECK(vayu_n09_chg_effective_ma(900, 0x01, true) == 500u);
	CHECK(vayu_n09_chg_effective_ma(900, 0x01, false) == 900u); /* off by default */
	CHECK(vayu_n09_chg_effective_ma(900, 0x08, true) == 900u);  /* DCP allowed */
	CHECK(vayu_n09_chg_effective_ma(900, 0x04, true) == 900u);  /* CDP allowed */
}

/* ---- 3. App Store + Apple ID + WeatherKit (arm64e) --------------------------------------------- */

static void
test_store_appleid_weather_i27(void)
{
	/* Simulate realistic 3.6 KB vayu bootargs with store flags at the very tail (>1024 B!) */
	char big_args[VAYU_N09_BOOTARGS_CAP];
	memset(big_args, 0, sizeof(big_args));
	size_t pos = 0;
	for (int i = 0; i < 160; i++) {
		int n = snprintf(big_args + pos, sizeof(big_args) - pos, "arg_%03d=1234567890 ", i);
		CHECK(n > 0);
		pos += (size_t)n;
	}
	CHECK(pos > 2500);
	int tail = snprintf(big_args + pos, sizeof(big_args) - pos,
	    "sapd=2 sapd_buy=1 appleid_compat=1 vayu_weather_mescal=1 vayu_i27_f38=1");
	CHECK(tail > 0 && (size_t)tail < sizeof(big_args) - pos);

	vayu_sapd_policy_t sp = vayu_sapd_policy(big_args);
	CHECK(sp.sapd == 1 && sp.buy == 1 && sp.compat == 1 && sp.keychain == 1 && sp.stdq == 1);
	CHECK(vayu_sapd_memlimit_mb(big_args, NULL) == VAYU_SAPD_MEMLIMIT_MB);
	CHECK(vayu_appleid_compat_enabled_c(big_args) == 1);

	/* Default off when absent */
	vayu_sapd_policy_t sp_off = vayu_sapd_policy("vayu27=1");
	CHECK(sp_off.sapd == 0 && sp_off.buy == 0 && sp_off.keychain == 0);
	CHECK(vayu_sapd_memlimit_mb("vayu27=1", NULL) == 0);
	CHECK(vayu_appleid_compat_enabled_c("vayu27=1") == 0);

	/* Never inject into fairplayd.H2 or fairplaydeviceidentityd */
	CHECK(vayu_n09_is_fairplay_daemon("fairplayd.H2"));
	CHECK(vayu_n09_is_fairplay_daemon("fairplaydeviceidentityd"));
	CHECK(!vayu_n09_is_fairplay_daemon("appstored"));
	CHECK(!vayu_n09_weather_mescal_target("fairplayd.H2", true));
	CHECK(vayu_n09_weather_mescal_target("weatherd", false));
	CHECK(vayu_n09_weather_mescal_target("com.apple.weatherkit.authservice", false));
	CHECK(vayu_n09_weather_mescal_target("Weather", false));
	CHECK(!vayu_n09_weather_mescal_target("SpringBoard", false));

	/* iOS 27 externalVersionId guard: NEVER downgrades iOS 27 to an iOS 16 build */
	vayu_ext_version_candidate_t cands[] = {
		{ 1001, "16.5" },
		{ 1002, "27.0" },
		{ 1003, "27.4" },
	};
	size_t probes = 0;
	int pick = vayu_pick_external_version(cands, 3, vayu_os_version(27, 1, 0), 8, &probes);
	CHECK(pick == 1); /* picks 27.0, skips 27.4 */
	vayu_ext_version_candidate_t only_i16[] = { { 1001, "16.5" } };
	CHECK(vayu_pick_external_version(only_i16, 1, vayu_os_version(27, 1, 0), 8, &probes) == -1);
}

/* ---- 4. Camera + Torch + Mic (i27) ------------------------------------------------------------- */

static void
test_camera_fixes(void)
{
	/* Live repro bug: pre_start=1000ms, src->start() takes 3500ms (start_done=4500ms),
	 * idle_limit=3000ms, first loop check at now=4510ms:
	 *   - without fix: 4510 - 1000 = 3510 > 3000 -> immediate 0-frame teardown!
	 *   - with fix:    4510 - 4500 = 10   <= 3000 -> stays alive! */
	CHECK(vayu_n09_cam_session_timed_out(4510, 1000, 4500, 1000, 3000, false));
	CHECK(!vayu_n09_cam_session_timed_out(4510, 1000, 4500, 1000, 3000, true));
	/* Real idle 3001 ms after start_done DOES still time out */
	CHECK(vayu_n09_cam_session_timed_out(7501, 1000, 4500, 1000, 3000, true));
	/* Active reader at 6000 ms keeps session alive at 7501 ms */
	CHECK(!vayu_n09_cam_session_timed_out(7501, 1000, 4500, 6000, 3000, true));

	/* OV8856 exposure/gain clamping (vayu_cam_uw_fix=1) */
	uint32_t lines = 0, exp20 = 0, gain = 0;
	vayu_n09_ov8856_clamp(1246, 2000, 0x800, &lines, &exp20, &gain);
	CHECK(lines == 1230);
	CHECK(exp20 == (1230u << 4));
	CHECK(gain == 0x400u);

	vayu_n09_ov8856_clamp(1246, 1, 0x50, &lines, &exp20, &gain);
	CHECK(lines == 4);
	CHECK(gain == 0x100u);

	/* Zero-hardcoded-address FigFlashlight caller matching via dladdr symbol name */
	CHECK(vayu_n09_is_flashlight_symbol("flashlight_IsAvailable"));
	CHECK(vayu_n09_is_flashlight_symbol("flashlight_setupDevice"));
	CHECK(vayu_n09_is_flashlight_symbol("-[FigFlashlight setLevel:]"));
	CHECK(!vayu_n09_is_flashlight_symbol("-[BWFigVideoCaptureDevice init]"));
	CHECK(!vayu_n09_is_flashlight_symbol(NULL));
}

/* ---- 5. Touch ID (f37b AKS BFU + button guard + VFP1 ABI bridge) ------------------------------- */

static void
test_touchid_i27(void)
{
	struct vayu_n09_aks_boot_out aks;

	/* Default (vayu_bio_bfu_ok=0): boots locked, unlockedOnce=false, notify_state=false */
	vayu_n09_aks_boot_state(true, true, false, &aks);
	CHECK(aks.locked && !aks.unlocked_once && !aks.notify_state);

	/* f37b (vayu_bio_bfu_ok=1 + vayu_bio_unlock=1): still boots locked, sets BOTH unlockedOnce & gAKSNotifyState */
	vayu_n09_aks_boot_state(true, true, true, &aks);
	CHECK(aks.locked && aks.unlocked_once && aks.notify_state);

	/* Without vayu_bio_unlock=1, vayu_bio_bfu_ok=1 alone does NOT unlock */
	vayu_n09_aks_boot_state(true, false, true, &aks);
	CHECK(aks.locked && !aks.unlocked_once && !aks.notify_state);

	/* Button guard: =0 never suppresses; =1 enroll only; =2 enroll + 700ms auth window */
	uint64_t t = 5000000ULL;
	CHECK(!vayu_n09_fp_btn_suppressed(0, t, t + 1000000ULL, t + VAYU_N09_FP_AUTH_GUARD_US));
	CHECK(vayu_n09_fp_btn_suppressed(1, t, t + 1000000ULL, 0));
	CHECK(!vayu_n09_fp_btn_suppressed(1, t, 0, t + VAYU_N09_FP_AUTH_GUARD_US));
	CHECK(vayu_n09_fp_btn_suppressed(2, t, 0, t + VAYU_N09_FP_AUTH_GUARD_US));
	CHECK(!vayu_n09_fp_btn_suppressed(2, t + VAYU_N09_FP_AUTH_GUARD_US, 0, t + VAYU_N09_FP_AUTH_GUARD_US));

	/* VFP1 ABI bridge matches libhakios.bio.dylib struct layout */
	_Static_assert(sizeof(struct vayu_n09_fp_info_abi) == 120u, "VFP1 struct size must be 120 B");
	struct vayu_n09_fp_info_abi info;
	vayu_n09_fp_fill_info_abi(&info, 2, true, true, true, 42);
	CHECK(info.magic == 0x31504656u);
	CHECK(info.version == 1u);
	CHECK(info.ready == 1u);
	CHECK(info.flags == 0x0fu);
	CHECK(info.transfers == 42u);
}

int
main(void)
{
	test_bootargs_default_off_and_overrides();
	test_power_l3_hysteresis();
	test_power_ddr_and_f33_compat();
	test_power_glink_and_chg_sdp_cap();
	test_store_appleid_weather_i27();
	test_camera_fixes();
	test_touchid_i27();
	printf("PASS test_n09_i27: %u assertions passed (0 failures)\n", g_checks);
	return 0;
}
