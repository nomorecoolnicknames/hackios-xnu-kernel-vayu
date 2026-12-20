/*
 * test_n03_appstore.c -- C11 host unit test for vayu_store_f38_logic.h (round f38).
 *
 * Build & run:
 *   cc -std=c11 -Wall -Wextra -Werror -pedantic -O2 test_n03_appstore.c -o test_n03_appstore
 *   ./test_n03_appstore
 *
 * Exercises:
 *   1. Boot-arg parser (whole-word boundaries, last-wins, negative/junk values, 4KB+ cmdlines).
 *   2. Master umbrella vayu_store_f38=1 & individual flag overrides (default-off =0 invariant).
 *   3. Exact live-log kern.exec_inject deduplication & conflict resolution:
 *      - removes duplicate libhakios-appleid.dylib
 *      - strips conflicting libhakios.fairplay.dylib when libhakios-fairplay.dylib is present
 *      - narrows libhakios-fairplay.dylib to fairplayd.H2
 *      - fixes false libhakios-mad.dylib vs libhakios-activation.dylib collision in mobileactivationd
 *      - ensures weatherd & mobileactivationd are included in libhakios-mescal-full.dylib
 *   4. System & SystemGroup container DAC classification and idempotent repair policy:
 *      - repairs /private/var/containers/Data/System/<UUID>/Library/Caches (akd Error=10 root cause)
 *      - repairs root/nobody owned Cache.db / -wal / -shm / -journal files
 *      - preserves dedicated non-root system daemon UIDs (_iconservices=276, _nsurlsessiond=242)
 *      - preserves Apple's com.apple.IconsCache 0711 directory untouched
 *      - rejects path traversal ("/..") and unrelated paths
 *      - enforces /private/var/tmp -> 01777 root:wheel
 *   5. FairPlay serve-mode state machine & MIG 1200/1202/1203 OOL helpers.
 *   6. WeatherKit + libhakios-mescal-full.dylib compatibility & double-timeout prevention.
 *   7. sapd asset cache layout & >1024 B bootargs strict opt-in gate.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "vayu_store_f38_logic.h"

static unsigned g_checks;
static unsigned g_failed;

#define CHECK(cond)                                                                         \
	do {                                                                                    \
		g_checks++;                                                                         \
		if (!(cond)) {                                                                      \
			g_failed++;                                                                     \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                 \
		}                                                                                   \
	} while (0)

static void
check_str(const char *got, const char *want, int line)
{
	g_checks++;
	if (got == NULL || want == NULL || strcmp(got, want) != 0) {
		g_failed++;
		fprintf(stderr, "FAIL %s:%d: got \"%s\" want \"%s\"\n", __FILE__, line,
		    got != NULL ? got : "(null)", want != NULL ? want : "(null)");
	}
}

#define CHECK_STR(got, want) check_str((got), (want), __LINE__)

/* ---- 1. Boot-args & master umbrella policy --------------------------------------------------- */

static void
test_boot_args_and_policy(void)
{
	long v = -99;
	vayu_f38_store_policy_t p;

	/* Default-off invariant: NULL, empty, unrelated args -> everything 0 */
	p = vayu_f38_store_policy(NULL);
	CHECK(p.umbrella == 0 && p.dedup == 0 && p.container_dac_fix == 0 &&
	      p.sapd_home_fix == 0 && p.mescal_f38 == 0 && p.fairplay_serve == 0 &&
	      p.native_cookies == 0);

	p = vayu_f38_store_policy("");
	CHECK(p.umbrella == 0 && p.dedup == 0 && p.container_dac_fix == 0 &&
	      p.sapd_home_fix == 0 && p.mescal_f38 == 0 && p.fairplay_serve == 0 &&
	      p.native_cookies == 0);

	p = vayu_f38_store_policy("sapd=2 sapd_buy=1 appleid_compat=1 vayu_f37=1");
	CHECK(p.umbrella == 0 && p.dedup == 0 && p.container_dac_fix == 0 &&
	      p.sapd_home_fix == 0 && p.mescal_f38 == 0 && p.fairplay_serve == 0 &&
	      p.native_cookies == 0);

	/* Umbrella turns on all 6 mechanisms */
	p = vayu_f38_store_policy("sapd=2 vayu_store_f38=1");
	CHECK(p.umbrella == 1 && p.dedup == 1 && p.container_dac_fix == 1 &&
	      p.sapd_home_fix == 1 && p.mescal_f38 == 1 && p.fairplay_serve == 1 &&
	      p.native_cookies == 1);

	/* Individual =0 overrides umbrella (single-variable A/B testing) */
	p = vayu_f38_store_policy("vayu_store_f38=1 vayu_fairplay_serve=0 vayu_container_dac_fix=0");
	CHECK(p.umbrella == 1 && p.dedup == 1 && p.container_dac_fix == 0 &&
	      p.sapd_home_fix == 1 && p.mescal_f38 == 1 && p.fairplay_serve == 0 &&
	      p.native_cookies == 1);

	/* Individual =1 works without umbrella */
	p = vayu_f38_store_policy("vayu_container_dac_fix=1");
	CHECK(p.umbrella == 0 && p.dedup == 0 && p.container_dac_fix == 1 &&
	      p.sapd_home_fix == 0 && p.mescal_f38 == 0 && p.fairplay_serve == 0 &&
	      p.native_cookies == 0);

	/* Word boundaries: prefix/suffix lookalikes must NOT match */
	CHECK(vayu_f38_boot_arg_long("no_vayu_store_f38=1", "vayu_store_f38", &v) == 0);
	CHECK(vayu_f38_boot_arg_long("vayu_store_f38_extra=1", "vayu_store_f38", &v) == 0);
	CHECK(vayu_f38_boot_arg_long("vayu_store_f38", "vayu_store_f38", &v) == 0);
	CHECK(vayu_f38_boot_arg_long("vayu_store_f38=", "vayu_store_f38", &v) == 0);
	CHECK(vayu_f38_boot_arg_long("vayu_store_f38=1abc", "vayu_store_f38", &v) == 0);
	CHECK(vayu_f38_boot_arg_long("vayu_store_f38=yes", "vayu_store_f38", &v) == 0);

	/* Last occurrence wins */
	CHECK(vayu_f38_boot_arg_long("vayu_store_f38=1 vayu_store_f38=0", "vayu_store_f38", &v) == 1);
	CHECK(v == 0);
	CHECK(vayu_f38_boot_arg_long("vayu_store_f38=0\tvayu_store_f38=1", "vayu_store_f38", &v) == 1);
	CHECK(v == 1);
	CHECK(vayu_f38_boot_arg_long("x=-42", "x", &v) == 1);
	CHECK(v == -42);

	/* >1024 B bootargs gate (simulating ~3765 B iOS 16.5 cmdline) */
	{
		char long_args[4200];
		size_t pos = 0u;
		while (pos + 24u < 3600u) {
			memcpy(long_args + pos, "vayu_dummy_opt=1 ", 17u);
			pos += 17u;
		}
		memcpy(long_args + pos, "sapd=2 sapd_buy=1", 18u);
		pos += 17u;

		/* Without vayu_store_f38 / vayu_mescal_f38: long bootargs stays gated off */
		CHECK(vayu_f38_allow_long_bootargs(long_args, pos, "vayu_mescal_f38") == 0);
		CHECK(vayu_f38_allow_long_bootargs(long_args, pos, "vayu_sapd_home_fix") == 0);
		/* Short bootargs (<1024) still allowed for backwards compat */
		CHECK(vayu_f38_allow_long_bootargs("sapd=2", 6u, "vayu_mescal_f38") == 1);

		/* With vayu_store_f38=1 at byte ~3700: allowed */
		memcpy(long_args + pos, " vayu_store_f38=1", 18u);
		pos += 17u;
		CHECK(vayu_f38_allow_long_bootargs(long_args, pos, "vayu_mescal_f38") == 1);
		CHECK(vayu_f38_allow_long_bootargs(long_args, pos, "vayu_sapd_home_fix") == 1);

		/* Explicit individual =0 overrides umbrella even on long cmdline */
		memcpy(long_args + pos, " vayu_mescal_f38=0", 19u);
		pos += 18u;
		CHECK(vayu_f38_allow_long_bootargs(long_args, pos, "vayu_mescal_f38") == 0);
		CHECK(vayu_f38_allow_long_bootargs(long_args, pos, "vayu_sapd_home_fix") == 1);
	}
}

/* ---- 2. Live-log kern.exec_inject deduplication & conflict resolution ------------------------ */

static void
test_exec_inject_dedup(void)
{
	/* Exact shape observed in ctx/live_logs/appstore_log.txt line 20 */
	char conf[4096];
	const char *live =
	    "/redwood/lib/libhakios.dylib backboardd containermanagerd containermanagerd_system;"
	    "/redwood/lib/libhakios.fairplay.dylib fairplayd.H2 mobileactivationd;"
	    "/redwood/lib/libhakios-store.dylib appstored AppStore storebookkeeperd;"
	    "/redwood/lib/libhakios-fairplay.dylib fairplayd.H2 mobileactivationd appstored;"
	    "/redwood/lib/libhakios-mad.dylib appstored itunesstored AppStore;"
	    "/redwood/lib/libhakios-appleid.dylib akd accountsd appstored itunesstored amsaccountsd AppStore;"
	    "/redwood/lib/libhakios-mescal-full.dylib appstored itunesstored Weather WeatherWidget com.apple.weatherkit.authservice akd accountsd amsaccountsd;"
	    "/redwood/lib/libhakios-appleid.dylib akd accountsd appstored itunesstored amsaccountsd AppStore;"
	    "/redwood/lib/libhakios.ruca.dylib MobileSafari @apps";

	strcpy(conf, live);

	/* Verify bug reproduction before fix:
	 * libhakios-mad.dylib is present, yet does NOT target mobileactivationd! */
	CHECK(vayu_inject_group_targets_prog(conf, "/redwood/lib/libhakios-mad.dylib", NULL) == 1);
	CHECK(vayu_inject_group_targets_prog(conf, "/redwood/lib/libhakios-mad.dylib", "appstored") == 1);
	CHECK(vayu_inject_group_targets_prog(conf, "/redwood/lib/libhakios-mad.dylib", "mobileactivationd") == 0);
	/* Substring trap: "appstore" must not match "appstored" */
	CHECK(vayu_inject_group_targets_prog(conf, "/redwood/lib/libhakios-mad.dylib", "appstore") == 0);

	/* 1. Strip conflicting libhakios.fairplay.dylib when libhakios-fairplay.dylib is present */
	CHECK(vayu_inject_strip_library(conf, "/redwood/lib/libhakios.fairplay.dylib") == 1);
	CHECK(vayu_inject_group_targets_prog(conf, "/redwood/lib/libhakios.fairplay.dylib", NULL) == 0);
	/* Idempotent second call removes 0 */
	CHECK(vayu_inject_strip_library(conf, "/redwood/lib/libhakios.fairplay.dylib") == 0);

	/* 2. Narrow libhakios-fairplay.dylib to fairplayd.H2 only */
	CHECK(vayu_inject_replace_targets(conf, sizeof(conf),
	    "/redwood/lib/libhakios-fairplay.dylib", "fairplayd.H2") == 1);
	CHECK(vayu_inject_group_targets_prog(conf, "/redwood/lib/libhakios-fairplay.dylib", "fairplayd.H2") == 1);
	CHECK(vayu_inject_group_targets_prog(conf, "/redwood/lib/libhakios-fairplay.dylib", "appstored") == 0);
	CHECK(vayu_inject_group_targets_prog(conf, "/redwood/lib/libhakios-fairplay.dylib", "mobileactivationd") == 0);

	/* 3. Deduplicate libhakios-appleid.dylib */
	CHECK(vayu_inject_dedup_groups(conf) == 1);
	CHECK(vayu_inject_dedup_groups(conf) == 0); /* idempotent */
	CHECK(vayu_inject_group_targets_prog(conf, "/redwood/lib/libhakios-appleid.dylib", "akd") == 1);
	/* Confirm libhakios-appleid.dylib appears exactly once */
	{
		const char *first = strstr(conf, "libhakios-appleid.dylib");
		CHECK(first != NULL);
		CHECK(strstr(first + 1, "libhakios-appleid.dylib") == NULL);
	}

	/* 4. Ensure weatherd and mobileactivationd are added to libhakios-mescal-full.dylib */
	CHECK(vayu_inject_ensure_prog_in_group(conf, sizeof(conf),
	    "/redwood/lib/libhakios-mescal-full.dylib", "weatherd") == 1);
	CHECK(vayu_inject_ensure_prog_in_group(conf, sizeof(conf),
	    "/redwood/lib/libhakios-mescal-full.dylib", "weatherd") == 0); /* idempotent */
	CHECK(vayu_inject_ensure_prog_in_group(conf, sizeof(conf),
	    "/redwood/lib/libhakios-mescal-full.dylib", "mobileactivationd") == 1);
	CHECK(vayu_inject_group_targets_prog(conf, "/redwood/lib/libhakios-mescal-full.dylib", "weatherd") == 1);
	CHECK(vayu_inject_group_targets_prog(conf, "/redwood/lib/libhakios-mescal-full.dylib", "mobileactivationd") == 1);

	/* 5. No leading, trailing, or double semicolons */
	CHECK(conf[0] != ';');
	CHECK(conf[strlen(conf) - 1] != ';');
	CHECK(strstr(conf, ";;") == NULL);

	/* 6. Capacity overflow protection */
	{
		char tight[32] = "/a.dylib foo";
		CHECK(vayu_inject_ensure_prog_in_group(tight, sizeof(tight), "/a.dylib",
		    "very_long_daemon_name_exceeding_32") == -1);
		CHECK_STR(tight, "/a.dylib foo");
		CHECK(vayu_inject_replace_targets(tight, sizeof(tight), "/a.dylib",
		    "very_long_target_list_exceeding_cap") == -1);
		CHECK_STR(tight, "/a.dylib foo");
	}
}

/* ---- 3. Container DAC classification & repair policy ----------------------------------------- */

static void
test_container_dac(void)
{
	uint32_t u = 0, g = 0, m = 0;

	/* Exact akd path from ctx/live_logs/appstore_log.txt line 56 */
	CHECK(vayu_container_path_kind(
	    "/private/var/containers/Data/System/D9FEABC3-48FE-4F58-ABC4-96D29B1CD74F") == VAYU_CPATH_ROOT);
	CHECK(vayu_container_path_kind(
	    "/private/var/containers/Data/System/D9FEABC3-48FE-4F58-ABC4-96D29B1CD74F/Library") == VAYU_CPATH_WRITABLE_SUBDIR);
	CHECK(vayu_container_path_kind(
	    "/private/var/containers/Data/System/D9FEABC3-48FE-4F58-ABC4-96D29B1CD74F/Library/Caches") == VAYU_CPATH_WRITABLE_SUBDIR);
	CHECK(vayu_container_path_kind(
	    "/private/var/containers/Data/System/D9FEABC3-48FE-4F58-ABC4-96D29B1CD74F/Library/Caches/Cache.db") == VAYU_CPATH_CACHE_DB_FILE);
	CHECK(vayu_container_path_kind(
	    "/private/var/containers/Data/System/D9FEABC3-48FE-4F58-ABC4-96D29B1CD74F/Library/Caches/Cache.db-wal") == VAYU_CPATH_CACHE_DB_FILE);
	CHECK(vayu_container_path_kind(
	    "/private/var/containers/Data/System/D9FEABC3-48FE-4F58-ABC4-96D29B1CD74F/Library/Caches/Cache.db-shm") == VAYU_CPATH_CACHE_DB_FILE);
	CHECK(vayu_container_path_kind(
	    "/private/var/containers/Data/System/D9FEABC3-48FE-4F58-ABC4-96D29B1CD74F/tmp") == VAYU_CPATH_WRITABLE_SUBDIR);

	/* Both /private/var/... and /var/... forms match */
	CHECK(vayu_container_path_kind("/var/containers/Data/System") == VAYU_CPATH_PARENT);
	CHECK(vayu_container_path_kind("/private/var/containers/Data") == VAYU_CPATH_PARENT);
	CHECK(vayu_container_path_kind("/private/var/containers/Shared/SystemGroup/ABC/Library/Caches") == VAYU_CPATH_WRITABLE_SUBDIR);
	CHECK(vayu_container_path_kind("/private/var/tmp") == VAYU_CPATH_VAR_TMP);

	/* Apple's 0711 IconsCache, metadata plists, traversal, and unrelated paths are NOT touched */
	CHECK(vayu_container_path_kind(
	    "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.lsd.iconscache/Library/Caches/com.apple.IconsCache") == VAYU_CPATH_NONE);
	CHECK(vayu_container_path_kind(
	    "/private/var/containers/Data/System/D9FEABC3/.com.apple.mobile_container_manager.metadata.plist") == VAYU_CPATH_NONE);
	CHECK(vayu_container_path_kind(
	    "/private/var/containers/Data/System/D9FEABC3/../etc/passwd") == VAYU_CPATH_NONE);
	CHECK(vayu_container_path_kind("/System/Library/Caches") == VAYU_CPATH_NONE);
	CHECK(vayu_container_path_kind(NULL) == VAYU_CPATH_NONE);

	/* Root-owned 0700 Library/Caches -> 501:501 0755 */
	CHECK(vayu_container_desired_dac(VAYU_CPATH_WRITABLE_SUBDIR, 0u, 0u, 0700u, &u, &g, &m) == 1);
	CHECK(u == 501u && g == 501u && m == 0755u);
	/* Idempotent once fixed */
	CHECK(vayu_container_desired_dac(VAYU_CPATH_WRITABLE_SUBDIR, 501u, 501u, 0755u, &u, &g, &m) == 0);

	/* Nobody-owned 0000 Library/Caches -> 501:501 0755 */
	CHECK(vayu_container_desired_dac(VAYU_CPATH_WRITABLE_SUBDIR, VAYU_F38_NOBODY_U32, VAYU_F38_NOBODY_U32, 0000u, &u, &g, &m) == 1);
	CHECK(u == 501u && g == 501u && m == 0755u);

	/* Dedicated system daemon UID (_iconservices=276, _nsurlsessiond=242): KEEP owner, ensure >=0755! */
	CHECK(vayu_container_desired_dac(VAYU_CPATH_WRITABLE_SUBDIR, 276u, 276u, 0700u, &u, &g, &m) == 1);
	CHECK(u == 276u && g == 276u && m == 0755u);
	CHECK(vayu_container_desired_dac(VAYU_CPATH_WRITABLE_SUBDIR, 242u, 242u, 0755u, &u, &g, &m) == 0);

	/* Container root keeps root owner (containermanagerd bookkeeping) but becomes 0755 */
	CHECK(vayu_container_desired_dac(VAYU_CPATH_ROOT, 0u, 0u, 0700u, &u, &g, &m) == 1);
	CHECK(u == 0u && g == 0u && m == 0755u);
	CHECK(vayu_container_desired_dac(VAYU_CPATH_ROOT, 0u, 0u, 0755u, &u, &g, &m) == 0);

	/* Root-owned Cache.db 0600 -> 501:501 0644 */
	CHECK(vayu_container_desired_dac(VAYU_CPATH_CACHE_DB_FILE, 0u, 0u, 0600u, &u, &g, &m) == 1);
	CHECK(u == 501u && g == 501u && m == 0644u);

	/* /private/var/tmp -> 01777 0:0 */
	CHECK(vayu_container_desired_dac(VAYU_CPATH_VAR_TMP, 0u, 0u, 0755u, &u, &g, &m) == 1);
	CHECK(u == 0u && g == 0u && m == 01777u);
	CHECK(vayu_container_desired_dac(VAYU_CPATH_VAR_TMP, 0u, 0u, 01777u, &u, &g, &m) == 0);
}

/* ---- 4. FairPlay serve-mode state machine & MIG helpers -------------------------------------- */

static void
test_fairplay_policy(void)
{
	/* Default off (f38_serve_enabled=0) -> inert everywhere */
	CHECK(vayu_fairplay_decide_mode("fairplayd.H2", 0, 0, 0, 0) == VAYU_FP_MODE_INERT);
	/* Never runs in non-fairplayd daemons */
	CHECK(vayu_fairplay_decide_mode("mobileactivationd", 1, 0, 0, 0) == VAYU_FP_MODE_INERT);
	CHECK(vayu_fairplay_decide_mode("appstored", 1, 0, 0, 0) == VAYU_FP_MODE_INERT);
	CHECK(vayu_fairplay_decide_mode(NULL, 1, 0, 0, 0) == VAYU_FP_MODE_INERT);
	/* Opt-out watch-only -> inert */
	CHECK(vayu_fairplay_decide_mode("fairplayd.H2", 1, 0, 0, 1) == VAYU_FP_MODE_INERT);
	/* No kernel driver on vayu -> SERVE_NOW */
	CHECK(vayu_fairplay_decide_mode("fairplayd.H2", 1, 0, 0, 0) == VAYU_FP_MODE_SERVE_NOW);
	/* Kernel FairPlay bridge present -> native passthrough + 15s fallback */
	CHECK(vayu_fairplay_decide_mode("fairplayd.H2", 1, 1, 0, 0) == VAYU_FP_MODE_PASSTHROUGH_FALLBACK);
	/* Force stub overrides bridge */
	CHECK(vayu_fairplay_decide_mode("fairplayd.H2", 1, 1, 1, 0) == VAYU_FP_MODE_SERVE_NOW);

	/* MIG reply ID & complex OOL bit */
	CHECK(vayu_fairplay_mig_reply_id(1200) == 1300);
	CHECK(vayu_fairplay_mig_reply_id(1203) == 1303);
	CHECK(vayu_fairplay_mig_has_ool(0x80001513u) == 1);
	CHECK(vayu_fairplay_mig_has_ool(0x00001513u) == 0);
	CHECK_STR(vayu_fairplay_mig_describe(1200), "fp_session_or_devicetype_ool");
	CHECK_STR(vayu_fairplay_mig_describe(1202), "fp_context_ool");
	CHECK_STR(vayu_fairplay_mig_describe(1203), "fp_versioned_query");
	CHECK_STR(vayu_fairplay_mig_describe(9999), "fp_other");
}

/* ---- 5. WeatherKit & Mescal compatibility + sapd assets -------------------------------------- */

static void
test_weather_and_sapd(void)
{
	/* Target matching (case-insensitive, safe on short strings) */
	CHECK(vayu_weather_is_target_prog("Weather", 0) == 1);
	CHECK(vayu_weather_is_target_prog("weatherd", 0) == 1);
	CHECK(vayu_weather_is_target_prog("WeatherWidget", 0) == 1);
	CHECK(vayu_weather_is_target_prog("com.apple.weatherkit.authservice", 0) == 1);
	CHECK(vayu_weather_is_target_prog("AppStore", 0) == 0);
	CHECK(vayu_weather_is_target_prog("w", 0) == 0);
	CHECK(vayu_weather_is_target_prog("", 0) == 0);
	CHECK(vayu_weather_is_target_prog(NULL, 0) == 0);
	CHECK(vayu_weather_is_target_prog("AppStore", 1) == 1);

	/* Default off */
	CHECK(vayu_weather_should_hook("", "weatherd", 0) == 0);
	/* Word-boundary fix: no_vayu_weather_mescal=1 must NOT enable */
	CHECK(vayu_weather_should_hook("no_vayu_weather_mescal=1", "weatherd", 0) == 0);
	/* Last-wins fix */
	CHECK(vayu_weather_should_hook("vayu_weather_mescal=1 vayu_weather_mescal=0", "weatherd", 0) == 0);
	CHECK(vayu_weather_should_hook("vayu_weather_mescal=0 vayu_weather_mescal=1", "weatherd", 0) == 1);
	/* Yields when libhakios-mescal-full.dylib already installed +[AMSMescal ...] hooks */
	CHECK(vayu_weather_should_hook("vayu_weather_mescal=1", "weatherd", 1) == 0);
	CHECK(vayu_weather_should_hook("vayu_weather_mescal=1", "AppStore", 0) == 0);
	CHECK(vayu_weather_should_hook("vayu_weather_mescal=1 vayu_weather_mescal_all=1", "AppStore", 0) == 1);

	/* sapd pinned asset names */
	CHECK(vayu_sapd_is_asset_file("CommerceCore") == 1);
	CHECK(vayu_sapd_is_asset_file("CommerceKit") == 1);
	CHECK(vayu_sapd_is_asset_file("CoreFP") == 1);
	CHECK(vayu_sapd_is_asset_file("CoreFP.icxs") == 1);
	CHECK(vayu_sapd_is_asset_file("other") == 0);
	CHECK(vayu_sapd_is_asset_file(NULL) == 0);
}

int
main(void)
{
	test_boot_args_and_policy();
	test_exec_inject_dedup();
	test_container_dac();
	test_fairplay_policy();
	test_weather_and_sapd();

	printf("test_n03_appstore: %u checks, %u failed\n", g_checks, g_failed);
	return g_failed == 0u ? 0 : 1;
}
