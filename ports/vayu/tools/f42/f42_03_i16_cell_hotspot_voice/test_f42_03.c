/*
 * test_f42_03.c — C11 ASan + UBSan host test suite for HakiOS Track F42-03
 * Tests:
 *   1. IPA runtime banner accuracy & vayu_ipa_flt_lift opt-in / explicit =0 override
 *   2. VoLTE vs MegaFon CSFB q6voice audio path selection
 *   3. vayu_voice_f41 audio & voice flag resolution (all 4 audio flags + route_fix)
 *   4. apphangd explicit dial error / saw_modem_call / record_generation vs 12 s CSFB grace
 *   5. Hotspot bootpd / MobileInternetSharing runtime re-enable FSM (edge + cooldown + opt-in)
 *   6. Freestanding XML disabled.plist sanitizer (edge cases, binary plist rejection, boundaries)
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "vayu_f42_03_logic.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg) do { \
	if (cond) { \
		g_pass++; \
	} else { \
		g_fail++; \
		fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
	} \
} while (0)

static void
test_ipa_banner_and_flt_lift(void)
{
	char buf[256];
	size_t n;

	/* Default OFF when neither cell_failover nor flt_lift is set */
	CHECK(vayu_f42_ipa_resolve_flt_lift(0U, false, 0U) == 0U, "flt_lift default 0");
	CHECK(vayu_f42_ipa_filter_error_should_poison(0U) == true, "flt_lift=0 poisons ready");

	/* vayu_cell_failover=1 enables flt_lift=1 unless explicitly overridden */
	CHECK(vayu_f42_ipa_resolve_flt_lift(1U, false, 0U) == 1U, "cell_failover=1 enables flt_lift");
	CHECK(vayu_f42_ipa_filter_error_should_poison(1U) == false, "flt_lift=1 does not poison ready");

	/* Explicit vayu_ipa_flt_lift=0 ALWAYS wins over vayu_cell_failover=1 */
	CHECK(vayu_f42_ipa_resolve_flt_lift(1U, true, 0U) == 0U, "explicit flt_lift=0 wins");
	CHECK(vayu_f42_ipa_resolve_flt_lift(0U, true, 1U) == 1U, "explicit flt_lift=1 works");
	CHECK(vayu_f42_ipa_resolve_flt_lift(1U, true, 2U) == 0U, "out-of-range flt_lift=2 clamps to 0");

	/* Banner: filter_accept=1 & vendor_acks=1 -> ACCEPTED, NOT "still fail closed" or "no internet claim" */
	n = vayu_f42_ipa_format_banner(true, true, true, false, buf, sizeof(buf));
	CHECK(n > 0U && buf[n] == '\0', "banner NUL-terminated");
	CHECK(strstr(buf, "ACCEPTED") != NULL, "banner reports ACCEPTED");
	CHECK(strstr(buf, "fail closed") == NULL, "banner does not falsely claim fail closed");
	CHECK(strstr(buf, "no internet claim") == NULL, "banner drops stale no internet claim");
	CHECK(strstr(buf, "filter_accept=1 vendor_acks=1 flt_lift=1 filter_failed=0") != NULL,
	    "banner reports all 4 flags accurately");

	/* Banner: filter_accept=1 & vendor_acks=1 & flt_lift=0 */
	n = vayu_f42_ipa_format_banner(true, true, false, false, buf, sizeof(buf));
	CHECK(n > 0U && strstr(buf, "ACCEPTED (filter_accept=1 vendor_acks=1 flt_lift=0 filter_failed=0)") != NULL,
	    "banner accepted with flt_lift=0");

	/* Banner: flt_lift=1 without filter_accept -> LIFTED */
	n = vayu_f42_ipa_format_banner(false, true, true, false, buf, sizeof(buf));
	CHECK(n > 0U && strstr(buf, "LIFTED (filter_accept=0 vendor_acks=1 flt_lift=1 filter_failed=0)") != NULL,
	    "banner lifted when flt_lift=1 without filter_accept");

	/* Banner: all 0 -> fail closed */
	n = vayu_f42_ipa_format_banner(false, false, false, false, buf, sizeof(buf));
	CHECK(n > 0U && strstr(buf, "fail closed (filter_accept=0 vendor_acks=0 flt_lift=0 filter_failed=0)") != NULL,
	    "banner fail closed when all off");

	/* Banner: filter_failed=1 overrides everything */
	n = vayu_f42_ipa_format_banner(true, true, false, true, buf, sizeof(buf));
	CHECK(n > 0U && strstr(buf, "filter_failed=1 (data closed: filter_accept=1 vendor_acks=1 flt_lift=0)") != NULL,
	    "banner reports filter_failed=1");

	/* Small buffer & NULL safety */
	CHECK(vayu_f42_ipa_format_banner(true, true, true, false, NULL, 10U) == 0U, "NULL buf returns 0");
	CHECK(vayu_f42_ipa_format_banner(true, true, true, false, buf, 0U) == 0U, "zero cap returns 0");
	n = vayu_f42_ipa_format_banner(true, true, true, false, buf, 16U);
	CHECK(n == 15U && buf[15] == '\0', "small cap safely truncated and NUL-terminated");
}

static void
test_volte_vs_csfb_audio_path(void)
{
	/* VOICE_IP ALWAYS selects VoLTE path 2, even with vayu_call_type=1 and voice_f41=1 */
	CHECK(vayu_f42_voice_select_audio_path(true, VAYU_F42_VC_STATE_ORIGINATION,
	    VAYU_F42_VC_MODE_LTE, VAYU_F42_VC_TYPE_VOICE_IP, 1U, false) == 2U,
	    "VOICE_IP origination -> path 2 even when call_type_arg=1");
	CHECK(vayu_f42_voice_select_audio_path(true, VAYU_F42_VC_STATE_CONVERSATION,
	    VAYU_F42_VC_MODE_LTE, VAYU_F42_VC_TYPE_VOICE_IP, 1U, true) == 2U,
	    "VOICE_IP conversation -> path 2");

	/* Genuine active VoLTE (CONVERSATION or HOLD on LTE, or volte_active=true) NEVER forced to CS 3 */
	CHECK(vayu_f42_voice_select_audio_path(true, VAYU_F42_VC_STATE_CONVERSATION,
	    VAYU_F42_VC_MODE_LTE, VAYU_F42_VC_TYPE_VOICE, 1U, true) == 2U,
	    "active LTE VoLTE conversation (call_type_arg=1) -> path 2");
	CHECK(vayu_f42_voice_select_audio_path(true, VAYU_F42_VC_STATE_CONVERSATION,
	    VAYU_F42_VC_MODE_LTE, VAYU_F42_VC_TYPE_VOICE, 1U, false) == 2U,
	    "LTE conversation without VOICE_IP tag -> path 2 (genuine VoLTE did not CSFB)");
	CHECK(vayu_f42_voice_select_audio_path(true, VAYU_F42_VC_STATE_HOLD,
	    VAYU_F42_VC_MODE_LTE, VAYU_F42_VC_TYPE_VOICE, 1U, false) == 2U,
	    "LTE HOLD -> path 2");
	CHECK(vayu_f42_voice_select_audio_path(true, VAYU_F42_VC_STATE_ORIGINATION,
	    VAYU_F42_VC_MODE_LTE, VAYU_F42_VC_TYPE_VOICE, 1U, true) == 2U,
	    "explicit volte_active=true -> path 2");
	CHECK(vayu_f42_voice_select_audio_path(true, VAYU_F42_VC_STATE_ORIGINATION,
	    VAYU_F42_VC_MODE_LTE, VAYU_F42_VC_TYPE_VOICE, 2U, false) == 2U,
	    "explicit vayu_call_type=2 on LTE -> path 2");

	/* MegaFon CSFB: LTE setup/origination/alerting with call_type=VOICE -> CS path 3 */
	CHECK(vayu_f42_voice_select_audio_path(true, VAYU_F42_VC_STATE_ORIGINATION,
	    VAYU_F42_VC_MODE_LTE, VAYU_F42_VC_TYPE_VOICE, 1U, false) == 3U,
	    "CSFB origination on LTE -> CS path 3");
	CHECK(vayu_f42_voice_select_audio_path(true, VAYU_F42_VC_STATE_ALERTING,
	    VAYU_F42_VC_MODE_LTE, VAYU_F42_VC_TYPE_VOICE, 1U, false) == 3U,
	    "CSFB alerting on LTE -> CS path 3");
	CHECK(vayu_f42_voice_select_audio_path(true, VAYU_F42_VC_STATE_INCOMING,
	    VAYU_F42_VC_MODE_LTE, VAYU_F42_VC_TYPE_VOICE, 0U, false) == 3U,
	    "CSFB incoming on LTE -> CS path 3");

	/* UMTS & GSM CS calls -> always CS path 3 */
	CHECK(vayu_f42_voice_select_audio_path(true, VAYU_F42_VC_STATE_CONVERSATION,
	    VAYU_F42_VC_MODE_UMTS, VAYU_F42_VC_TYPE_VOICE, 1U, false) == 3U,
	    "UMTS conversation -> CS path 3");
	CHECK(vayu_f42_voice_select_audio_path(true, VAYU_F42_VC_STATE_CONVERSATION,
	    VAYU_F42_VC_MODE_GSM, VAYU_F42_VC_TYPE_VOICE, 1U, false) == 3U,
	    "GSM conversation -> CS path 3");

	/* Opt-in OFF (voice_f41=false): base behavior preserved */
	CHECK(vayu_f42_voice_select_audio_path(false, VAYU_F42_VC_STATE_ORIGINATION,
	    VAYU_F42_VC_MODE_LTE, VAYU_F42_VC_TYPE_VOICE, 1U, false) == 2U,
	    "voice_f41=0 preserves legacy LTE -> 2");
	CHECK(vayu_f42_voice_select_audio_path(false, VAYU_F42_VC_STATE_ORIGINATION,
	    VAYU_F42_VC_MODE_UMTS, VAYU_F42_VC_TYPE_VOICE, 1U, false) == 3U,
	    "voice_f41=0 preserves legacy UMTS -> 3");
}

static void
test_audio_and_voice_f41_wiring(void)
{
	/* All OFF -> all 0 */
	struct vayu_f42_audio_voice_flags z = vayu_f42_audio_resolve_voice_flags(
	    0, 0, 0, 0, 0, 0, false, 0, false, 0, false, 0, false, 0);
	CHECK(z.call_mic_share == 0U && z.call_route_arg == 0U &&
	    z.call_route_fb == 0U && z.call_audio_fast_stop == 0U,
	    "all off -> all audio voice flags 0");

	/* vayu_voice_f41=1 alone wires ALL 4 flags */
	struct vayu_f42_audio_voice_flags v = vayu_f42_audio_resolve_voice_flags(
	    0, 0, 0, 0, 0, 1, false, 0, false, 0, false, 0, false, 0);
	CHECK(v.call_mic_share == 1U, "voice_f41=1 wires call_mic_share=1");
	CHECK(v.call_route_arg == 1U, "voice_f41=1 wires call_route_arg=1");
	CHECK(v.call_route_fb == 1U, "voice_f41=1 wires call_route_fb=1");
	CHECK(v.call_audio_fast_stop == 1U, "voice_f41=1 wires call_audio_fast_stop=1");

	/* Explicit =0 overrides win on every single flag */
	struct vayu_f42_audio_voice_flags o = vayu_f42_audio_resolve_voice_flags(
	    1, 1, 1, 1, 1, 1, true, 0, true, 0, true, 0, true, 0);
	CHECK(o.call_mic_share == 0U && o.call_route_arg == 0U &&
	    o.call_route_fb == 0U && o.call_audio_fast_stop == 0U,
	    "explicit =0 overrides all 4 audio voice flags");

	/* route_fix under vayu_voice_f41 */
	CHECK(vayu_f42_voice_resolve_route_fix(0U, false, 0U) == 0U, "route_fix default 0");
	CHECK(vayu_f42_voice_resolve_route_fix(1U, false, 0U) == 1U, "voice_f41=1 enables route_fix");
	CHECK(vayu_f42_voice_resolve_route_fix(1U, true, 0U) == 0U, "explicit route_fix=0 wins");
}

static void
test_apphangd_explicit_dial_err_and_grace(void)
{
	/* Active CSFB dial: 1s elapsed, no write err, not seen modem call, gen unchanged -> DO NOT END */
	CHECK(!vayu_f42_apphang_should_end_call(true, true, true, true,
	    11000ULL, 10000ULL, 0U, false, false, true, 42U, 42U),
	    "CSFB grace protects 1s dial with unchanged record_generation");

	/* 11.999 s elapsed -> still protected */
	CHECK(!vayu_f42_apphang_should_end_call(true, true, true, true,
	    21999ULL, 10000ULL, 0U, false, false, true, 42U, 42U),
	    "CSFB grace protects up to 11999 ms");

	/* 12.000 s elapsed -> grace expires, ends call */
	CHECK(vayu_f42_apphang_should_end_call(true, true, true, true,
	    22000ULL, 10000ULL, 0U, false, false, true, 42U, 42U),
	    "CSFB grace expires at 12000 ms");

	/* Explicit write error at t+100 ms -> ENDS IMMEDIATELY (no 12 s hang!) */
	CHECK(vayu_f42_apphang_should_end_call(true, true, true, true,
	    10100ULL, 10000ULL, 0U, true, false, true, 42U, 42U),
	    "explicit dial_write_err ends immediately at +100ms");

	/* Modem already reported call, then dropped to 0 at t+500 ms -> ENDS IMMEDIATELY */
	CHECK(vayu_f42_apphang_should_end_call(true, true, true, true,
	    10500ULL, 10000ULL, 0U, false, true, true, 42U, 42U),
	    "saw_modem_call then 0 calls ends immediately");

	/* Kernel bumped record_generation (QMI DIAL_CALL refusal) at t+300 ms -> ENDS IMMEDIATELY */
	CHECK(vayu_f42_apphang_should_end_call(true, true, true, true,
	    10300ULL, 10000ULL, 0U, false, false, true, 42U, 43U),
	    "bumped record_generation with 0 calls ends immediately");

	/* record_calls > 0 -> NEVER ends */
	CHECK(!vayu_f42_apphang_should_end_call(true, true, true, true,
	    50000ULL, 10000ULL, 1U, true, true, true, 42U, 43U),
	    "record_calls=1 never ends call");

	/* voice_f41=0 -> base behavior (ends immediately on record_calls==0) */
	CHECK(vayu_f42_apphang_should_end_call(false, true, true, true,
	    10100ULL, 10000ULL, 0U, false, false, true, 42U, 42U),
	    "voice_f41=0 preserves immediate teardown");
}

static void
test_bootpd_guard_fsm(void)
{
	struct vayu_f42_bootpd_guard g;
	struct vayu_f42_bootpd_actions a;

	vayu_f42_bootpd_guard_init(&g);

	/* Opt-in OFF -> never acts */
	a = vayu_f42_bootpd_guard_step(&g, false, true, true, true, false, true, 1000ULL);
	CHECK(!a.clear_disabled_plists && !a.enable_launchd_domains &&
	    !a.ensure_ip_forwarding && !a.kickstart_bootpd,
	    "hotspot_fix=0 does nothing");

	/* Reset and test rising edge of asserted with pdp_ip0 UP (bridge not up yet) */
	vayu_f42_bootpd_guard_init(&g);
	a = vayu_f42_bootpd_guard_step(&g, true, true, true, false, false, true, 5000ULL);
	CHECK(a.clear_disabled_plists && a.enable_launchd_domains && a.ensure_ip_forwarding,
	    "assert rising edge with WAN UP clears plists, enables launchd domains & forwarding");
	CHECK(!a.kickstart_bootpd, "does not kickstart bootpd before bridge100 is up");
	CHECK(g.reenable_count == 1U, "reenable_count == 1");

	/* 1 s later, steady state, no bridge, within 10s cooldown -> no spam */
	a = vayu_f42_bootpd_guard_step(&g, true, true, true, false, false, true, 6000ULL);
	CHECK(!a.clear_disabled_plists && !a.enable_launchd_domains, "cooldown suppresses 1s spam");

	/* Bridge comes UP at t=7000 ms while bootpd is NOT running -> rising edge triggers kickstart! */
	a = vayu_f42_bootpd_guard_step(&g, true, true, true, true, false, false, 7000ULL);
	CHECK(a.enable_launchd_domains && a.kickstart_bootpd,
	    "bridge_up rising edge with !bootpd kickstarts bootpd");
	CHECK(g.reenable_count == 2U, "reenable_count == 2");

	/* Steady state with bootpd running and not disabled -> quiet forever */
	a = vayu_f42_bootpd_guard_step(&g, true, true, true, true, true, false, 30000ULL);
	CHECK(!a.clear_disabled_plists && !a.enable_launchd_domains && !a.kickstart_bootpd,
	    "healthy hotspot with bootpd running triggers nothing");

	/* Runtime launchd disables com.apple.bootpd mid-session & bootpd dies at t=31000 -> recovers! */
	a = vayu_f42_bootpd_guard_step(&g, true, true, true, true, false, true, 31000ULL);
	CHECK(a.clear_disabled_plists && a.enable_launchd_domains && a.kickstart_bootpd,
	    "mid-session launchd disable recovers after cooldown");
	CHECK(g.reenable_count == 3U, "reenable_count == 3");

	/* Asserted=true while WAN down -> waits until WAN comes UP, then triggers on WAN rising edge */
	vayu_f42_bootpd_guard_init(&g);
	a = vayu_f42_bootpd_guard_step(&g, true, true, false, false, false, true, 1000ULL);
	CHECK(!a.enable_launchd_domains, "waits while WAN down");
	a = vayu_f42_bootpd_guard_step(&g, true, true, true, false, false, true, 2000ULL);
	CHECK(a.clear_disabled_plists && a.enable_launchd_domains, "WAN rising edge triggers re-enable");
}

static void
test_xml_disabled_plist_sanitizer(void)
{
	static const char xml_disabled[] =
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		"<plist version=\"1.0\">\n"
		"<dict>\n"
		"\t<key>com.apple.dhcp6d</key>\n"
		"\t<true/>\n"
		"\t<key>com.apple.bootpd</key>\n"
		"\t<true/>\n"
		"\t<key>com.apple.MobileInternetSharing</key>\n"
		"\t<true/>\n"
		"</dict>\n"
		"</plist>\n";

	char out1[1024];
	char out2[1024];
	size_t len1 = 0U, len2 = 0U;
	int rc;

	/* Clear com.apple.bootpd: leaves dhcp6d untouched as <true/> */
	rc = vayu_f42_plist_clear_disabled_buf(xml_disabled, strlen(xml_disabled),
	    "com.apple.bootpd", out1, sizeof(out1) - 1U, &len1);
	CHECK(rc == VAYU_F42_PLIST_CLEARED, "clears com.apple.bootpd");
	CHECK(len1 == strlen(xml_disabled) + 1U, "length grew by exactly +1 byte");
	out1[len1] = '\0';
	CHECK(strstr(out1, "<key>com.apple.bootpd</key>\n\t<false/>") != NULL, "bootpd is now <false/>");
	CHECK(strstr(out1, "<key>com.apple.dhcp6d</key>\n\t<true/>") != NULL, "dhcp6d untouched");
	CHECK(strstr(out1, "<key>com.apple.MobileInternetSharing</key>\n\t<true/>") != NULL,
	    "MIS untouched on bootpd pass");

	/* Second pass on com.apple.bootpd -> ALREADY_ENABLED (idempotent!) */
	rc = vayu_f42_plist_clear_disabled_buf(out1, len1, "com.apple.bootpd",
	    out2, sizeof(out2) - 1U, &len2);
	CHECK(rc == VAYU_F42_PLIST_ALREADY_ENABLED, "second pass on bootpd is idempotent");

	/* Clear com.apple.MobileInternetSharing */
	rc = vayu_f42_plist_clear_disabled_buf(out1, len1, "com.apple.MobileInternetSharing",
	    out2, sizeof(out2) - 1U, &len2);
	CHECK(rc == VAYU_F42_PLIST_CLEARED, "clears MobileInternetSharing");
	out2[len2] = '\0';
	CHECK(strstr(out2, "<key>com.apple.MobileInternetSharing</key>\n\t<false/>") != NULL,
	    "MIS is now <false/>");

	/* Absent label -> ALREADY_ENABLED */
	rc = vayu_f42_plist_clear_disabled_buf(xml_disabled, strlen(xml_disabled),
	    "com.apple.nonexistent", out1, sizeof(out1), &len1);
	CHECK(rc == VAYU_F42_PLIST_ALREADY_ENABLED, "absent label returns ALREADY_ENABLED");

	/* Binary plist rejected safely */
	static const char bplist[] = "bplist00\x01\x02\x03<key>com.apple.bootpd</key><true/>";
	rc = vayu_f42_plist_clear_disabled_buf(bplist, sizeof(bplist) - 1U,
	    "com.apple.bootpd", out1, sizeof(out1), &len1);
	CHECK(rc == VAYU_F42_PLIST_ERR, "binary plist safely rejected");

	/* Buffer too small rejected safely */
	rc = vayu_f42_plist_clear_disabled_buf(xml_disabled, strlen(xml_disabled),
	    "com.apple.bootpd", out1, strlen(xml_disabled), &len1);
	CHECK(rc == VAYU_F42_PLIST_ERR, "insufficient out_cap rejected");

	/* Malformed value after key (not <true/> or <false/>) rejected safely */
	static const char bad_val[] = "<dict><key>com.apple.bootpd</key><dict><key>x</key><true/></dict></dict>";
	rc = vayu_f42_plist_clear_disabled_buf(bad_val, strlen(bad_val),
	    "com.apple.bootpd", out1, sizeof(out1), &len1);
	CHECK(rc == VAYU_F42_PLIST_ERR, "nested dict after key does not touch inner <true/>");
}

int
main(void)
{
	test_ipa_banner_and_flt_lift();
	test_volte_vs_csfb_audio_path();
	test_audio_and_voice_f41_wiring();
	test_apphangd_explicit_dial_err_and_grace();
	test_bootpd_guard_fsm();
	test_xml_disabled_plist_sanitizer();

	printf("test_f42_03: %d PASS, %d FAIL\n", g_pass, g_fail);
	return g_fail == 0 ? 0 : 1;
}
