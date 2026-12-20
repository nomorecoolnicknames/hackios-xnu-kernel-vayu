/*
 * test_f42_09.c -- C11 ASan + UBSan Verification Suite for F42-09 (Cross-OS Polish)
 *
 * Verifies:
 *   1. Strict Russian-only MinCifry RUCA v2 (`vayu_ruca_scoped=2`):
 *      - Positive RU gov/bank/NSPK/SBP/Mir domains ALLOWED
 *      - Global domains (google.com, telegram.org, apple.com, github.com, etc.) 100% REJECTED
 *      - Global-brand anti-MITM on .ru/.su/.xn--p1ai (google.ru, apple.ru, telegram.ru) REJECTED
 *      - Non-allowlisted .ru domains (random-blog.ru, mitm.ru, evil-sberbank.ru) REJECTED in Mode 2
 *      - Seatbelt EPERM fail-strict: NEVER downgrades Mode 2 -> Mode 1!
 *      - Embedded-NUL smuggling, IP literals, wildcards, custom anchors, explicit deny, non-SSL REJECTED
 *      - Global TrustStore / .mobileconfig targets strictly forbidden
 *      - 2,000 randomized fuzz hostnames (global TLDs & random .ru hosts in Mode 2 = 100% REJECTED)
 *   2. iOS 27 AirDrop (`awdl0` + `vayu_bt_adv_bridge` + `vayu_launchd_merge` + `vayu_calm27`):
 *      - Full boot-arg dependency matrix & explicit `=0` overrides
 *      - Compound Apple 0xFF 0x4C 0x00 Continuity 0x10 + 0x05 AirDrop & 0x07 AirPods parsing
 *      - AWDL TLV 0x14 ARPA & IPv6 mDNS ff02::fb / fe80:: TCP classification
 *   3. iOS 16.5 Touch ID BFU override hygiene (`vayu_bio_bfu_ok=0` precedence + kHKBioUnlock)
 *   4. iOS 27 `vayu_cam27` / `vayu_bio27` safety arbiter & 3950 B cmdline budget guard
 *
 * Build & run:
 *   gcc -std=c11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined \
 *       -I /home/vlad/brawl2/f41-work/f41_09_airdrop_hotspot_nfc_ir \
 *       -I /home/vlad/brawl2/f42-work/f42_09_cross_os_polish \
 *       test_f42_09.c -o test_f42_09 && ./test_f42_09
 *
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vayu_f42_09_policy.h"

static uint64_t g_pass = 0;
static uint64_t g_fail = 0;

#define CHECK(cond, msg) do { \
	if (cond) { \
		g_pass++; \
	} else { \
		g_fail++; \
		fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
	} \
} while (0)

static uint64_t g_rng = 0x4209cafe12345678ULL;
static uint32_t xorshift32(void)
{
	uint64_t x = g_rng;
	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	g_rng = x;
	return (uint32_t)(x >> 16);
}

static void test_ruca_strict_mode2(void)
{
	char norm[256];
	struct vayu_ruca_policy_ctx ctx = {
		.mode = VAYU_RUCA_MODE_STRICT_RU,
		.apple_eval_ok = false,
		.explicit_deny = false,
		.has_custom_anchors = false,
		.ssl_server_policies = 1U,
		.has_ssl_client_policy = false,
		.has_non_ssl_policy = false,
		.pin_sha256_valid = true,
	};

	/* 1. Seatbelt EPERM fail-strict guarantee: MUST return Mode 2, NEVER Mode 1! */
	CHECK(vayu_f42_ruca_resolve_mode(false, EPERM, EPERM, NULL) == VAYU_RUCA_MODE_STRICT_RU,
	    "Seatbelt EPERM must fail-strict to Mode 2 (never downgrade to Mode 1)");
	CHECK(vayu_f42_ruca_resolve_mode(false, ENOENT, EPERM, NULL) == VAYU_RUCA_MODE_OFF,
	    "Non-EPERM sysctl failure must fail-closed to Mode 0");
	CHECK(vayu_f42_ruca_resolve_mode(true, 0, EPERM, "vayu27=1 vayu_ruca_scoped=2") == VAYU_RUCA_MODE_STRICT_RU,
	    "Explicit vayu_ruca_scoped=2 -> Mode 2");
	CHECK(vayu_f42_ruca_resolve_mode(true, 0, EPERM, "vayu_ruca_scoped=2 vayu_ruca_scoped=0") == VAYU_RUCA_MODE_OFF,
	    "Last-wins vayu_ruca_scoped=0 overrides =2");
	CHECK(vayu_f42_ruca_resolve_mode(true, 0, EPERM, "vayu27=1") == VAYU_RUCA_MODE_OFF,
	    "Unset vayu_ruca_scoped defaults to 0 (OFF)");
	CHECK(vayu_f42_ruca_resolve_mode(true, 0, EPERM, "vayu_ruca_scoped=99") == VAYU_RUCA_MODE_STRICT_RU,
	    "Mode > 2 clamps to strict Mode 2");

	/* 2. Positive strict Russian services (Mode 2) -> ALLOW */
	static const char *const kAllowStrict[] = {
		"qr.nspk.ru",
		"sbp.nspk.ru",
		"online.sberbank.ru",
		"sberbank.ru",
		"SBERBANK.RU.",
		"gosuslugi.ru",
		"esia.gosuslugi.ru",
		"lkfl2.nalog.ru",
		"nalog.gov.ru",
		"mos.ru",
		"cbr.ru",
		"tbank.ru",
		"vtb.ru",
		"alfabank.ru",
		"mirpayonline.ru",
		"xn--d1abbgf6aiiy.xn--p1ai",
		"xn--c1aaceme9acfqh.xn--p1ai",
		"api.ozon.ru",
		"wildberries.ru",
		"yandex.ru",
		"vk.ru",
		"megafon.ru",
	};
	for (size_t i = 0; i < sizeof(kAllowStrict) / sizeof(kAllowStrict[0]); i++) {
		enum vayu_ruca_reject_reason rc = vayu_ruca_should_try_fallback(
		    &ctx, kAllowStrict[i], strlen(kAllowStrict[i]), norm, sizeof(norm));
		CHECK(rc == VAYU_RUCA_OK, kAllowStrict[i]);
	}

	/* 3. Global domains -> 100% REJECTED in BOTH Mode 1 and Mode 2 */
	static const char *const kRejectGlobal[] = {
		"google.com", "www.google.com", "accounts.google.com",
		"telegram.org", "web.telegram.org", "core.telegram.org",
		"apple.com", "icloud.com", "gsa.apple.com", "init.itunes.apple.com",
		"github.com", "raw.githubusercontent.com", "api.github.com",
		"youtube.com", "whatsapp.com", "signal.org", "proton.me",
		"cloudflare.com", "openai.com", "anthropic.com", "wikipedia.org",
		"microsoft.com", "amazon.com", "facebook.com", "x.com",
		"qr.nspk.ru.evil.com", "sberbank.ru.attacker.org", "gosuslugi.ru.net",
		"1.1.1.1", "8.8.8.8", "127.0.0.1", "::1", "[2001:db8::1]",
	};
	for (size_t i = 0; i < sizeof(kRejectGlobal) / sizeof(kRejectGlobal[0]); i++) {
		ctx.mode = VAYU_RUCA_MODE_STRICT_RU;
		CHECK(vayu_ruca_should_try_fallback(&ctx, kRejectGlobal[i], strlen(kRejectGlobal[i]),
		    norm, sizeof(norm)) != VAYU_RUCA_OK, kRejectGlobal[i]);
		ctx.mode = VAYU_RUCA_MODE_RU_TLD;
		CHECK(vayu_ruca_should_try_fallback(&ctx, kRejectGlobal[i], strlen(kRejectGlobal[i]),
		    norm, sizeof(norm)) != VAYU_RUCA_OK, kRejectGlobal[i]);
	}

	/* 4. Global-brand anti-MITM on .ru/.su/.xn--p1ai -> REJECTED in Mode 1 & Mode 2 */
	static const char *const kRejectGlobalBrandsOnRu[] = {
		"google.ru", "mail.google.ru", "apple.ru", "icloud.ru",
		"telegram.ru", "t.ru", "github.ru", "youtube.ru",
		"whatsapp.ru", "signal.ru", "proton.ru", "cloudflare.ru",
		"openai.ru", "anthropic.ru", "microsoft.ru", "amazon.ru",
		"google.su", "telegram.xn--p1ai", "apple.moscow",
	};
	for (size_t i = 0; i < sizeof(kRejectGlobalBrandsOnRu) / sizeof(kRejectGlobalBrandsOnRu[0]); i++) {
		ctx.mode = VAYU_RUCA_MODE_STRICT_RU;
		CHECK(vayu_ruca_should_try_fallback(&ctx, kRejectGlobalBrandsOnRu[i],
		    strlen(kRejectGlobalBrandsOnRu[i]), norm, sizeof(norm)) != VAYU_RUCA_OK,
		    kRejectGlobalBrandsOnRu[i]);
		ctx.mode = VAYU_RUCA_MODE_RU_TLD;
		CHECK(vayu_ruca_should_try_fallback(&ctx, kRejectGlobalBrandsOnRu[i],
		    strlen(kRejectGlobalBrandsOnRu[i]), norm, sizeof(norm)) == VAYU_RUCA_REJ_GLOBAL_BRAND_DENY,
		    kRejectGlobalBrandsOnRu[i]);
	}

	/* 5. Mode 2 MUST REJECT non-allowlisted .ru domains (proving why Mode 2 > Mode 1!) */
	ctx.mode = VAYU_RUCA_MODE_STRICT_RU;
	static const char *const kRejectNonAllowlistedRu[] = {
		"random-blog.ru", "mitm-proxy.ru", "evil-sberbank.ru",
		"fakesberbank.ru", "notgosuslugi.ru", "phishing.moscow",
		"unknown-corp.su", "tracker.tatar",
	};
	for (size_t i = 0; i < sizeof(kRejectNonAllowlistedRu) / sizeof(kRejectNonAllowlistedRu[0]); i++) {
		enum vayu_ruca_reject_reason rc = vayu_ruca_should_try_fallback(
		    &ctx, kRejectNonAllowlistedRu[i], strlen(kRejectNonAllowlistedRu[i]), norm, sizeof(norm));
		CHECK(rc == VAYU_RUCA_REJ_NOT_IN_STRICT_LIST, kRejectNonAllowlistedRu[i]);
	}

	/* 6. Embedded-NUL smuggling, bad labels, wildcards, ports, paths -> REJECTED */
	{
		const char smuggle[] = "sberbank.ru\0.google.com";
		CHECK(vayu_ruca_should_try_fallback(&ctx, smuggle, sizeof(smuggle) - 1U, norm, sizeof(norm))
		    == VAYU_RUCA_REJ_EMBEDDED_NUL, "embedded NUL smuggling rejected");
		CHECK(vayu_ruca_should_try_fallback(&ctx, "*.sberbank.ru", 13, norm, sizeof(norm))
		    == VAYU_RUCA_REJ_BAD_CHAR, "wildcard rejected");
		CHECK(vayu_ruca_should_try_fallback(&ctx, "sberbank.ru:443", 15, norm, sizeof(norm))
		    == VAYU_RUCA_REJ_IP_LITERAL, "port suffix rejected");
		CHECK(vayu_ruca_should_try_fallback(&ctx, "-sberbank.ru", 12, norm, sizeof(norm))
		    == VAYU_RUCA_REJ_BAD_LABEL, "leading dash label rejected");
		CHECK(vayu_ruca_should_try_fallback(&ctx, "sberbank-.ru", 12, norm, sizeof(norm))
		    == VAYU_RUCA_REJ_BAD_LABEL, "trailing dash label rejected");
		CHECK(vayu_ruca_should_try_fallback(&ctx, "sberbank.ru..", 13, norm, sizeof(norm))
		    == VAYU_RUCA_REJ_BAD_LABEL, "double trailing dot rejected");
	}

	/* 7. Trust context policy invariants */
	{
		struct vayu_ruca_policy_ctx c2 = ctx;
		c2.apple_eval_ok = true;
		CHECK(vayu_ruca_should_try_fallback(&c2, "qr.nspk.ru", 10, norm, sizeof(norm)) != VAYU_RUCA_OK,
		    "never touch Apple-trusted connections");
		c2 = ctx; c2.explicit_deny = true;
		CHECK(vayu_ruca_should_try_fallback(&c2, "qr.nspk.ru", 10, norm, sizeof(norm)) == VAYU_RUCA_REJ_EXPLICIT_DENY,
		    "never override explicit deny");
		c2 = ctx; c2.has_custom_anchors = true;
		CHECK(vayu_ruca_should_try_fallback(&c2, "qr.nspk.ru", 10, norm, sizeof(norm)) == VAYU_RUCA_REJ_CUSTOM_ANCHOR,
		    "never override app custom pinning");
		c2 = ctx; c2.has_non_ssl_policy = true;
		CHECK(vayu_ruca_should_try_fallback(&c2, "qr.nspk.ru", 10, norm, sizeof(norm)) == VAYU_RUCA_REJ_BAD_POLICY,
		    "reject BasicX509/CodeSigning/SMIME");
		c2 = ctx; c2.has_ssl_client_policy = true;
		CHECK(vayu_ruca_should_try_fallback(&c2, "qr.nspk.ru", 10, norm, sizeof(norm)) == VAYU_RUCA_REJ_BAD_POLICY,
		    "reject SSL client policy");
		c2 = ctx; c2.pin_sha256_valid = false;
		CHECK(vayu_ruca_should_try_fallback(&c2, "qr.nspk.ru", 10, norm, sizeof(norm)) == VAYU_RUCA_REJ_DISABLED,
		    "reject bad SHA-256 pin");
	}

	/* 8. Global TrustStore prohibition & injection allowlist */
	CHECK(vayu_f42_ruca_is_forbidden_global_target("/private/var/protected/trustd/private/TrustStore.sqlite3"),
	    "TrustStore.sqlite3 is forbidden for RUCA");
	CHECK(vayu_f42_ruca_is_forbidden_global_target("/redwood/profiles/russian_trusted.mobileconfig"),
	    ".mobileconfig is forbidden for RUCA");
	CHECK(vayu_f42_ruca_is_forbidden_global_target("/Library/Keychains/System.keychain"),
	    "System.keychain is forbidden for RUCA");
	CHECK(!vayu_f42_ruca_is_forbidden_global_target("/private/bootstrap/etc/certs/ru-scoped/russian_trusted_root_ca.der"),
	    "scoped bootstrap DER path is permitted");
	CHECK(vayu_f42_ruca_inject_target_allowed("MobileSafari"), "MobileSafari allowed for libhakios.ruca");
	CHECK(vayu_f42_ruca_inject_target_allowed("com.apple.WebKit.Networking"), "WebKit.Networking allowed");
	CHECK(!vayu_f42_ruca_inject_target_allowed("trustd"), "trustd MUST NOT be injected");
	CHECK(!vayu_f42_ruca_inject_target_allowed("securityd"), "securityd MUST NOT be injected");
	CHECK(!vayu_f42_ruca_inject_target_allowed("launchd"), "launchd MUST NOT be injected");

	/* 9. 2,000-iteration randomized fuzz: global TLDs + random .ru hosts in Mode 2 = 100% REJECTED */
	static const char *const kFuzzTlds[] = { ".com", ".org", ".net", ".io", ".dev", ".app", ".me", ".ru" };
	for (unsigned i = 0; i < 2000U; i++) {
		char host[64];
		size_t pos = 0;
		unsigned llen = 5U + (xorshift32() % 10U);
		host[pos++] = 'f';
		host[pos++] = 'z';
		for (unsigned j = 0; j < llen; j++) {
			host[pos++] = (char)('a' + (xorshift32() % 26U));
		}
		const char *tld = kFuzzTlds[i % (sizeof(kFuzzTlds) / sizeof(kFuzzTlds[0]))];
		size_t tlen = strlen(tld);
		memcpy(host + pos, tld, tlen);
		pos += tlen;
		host[pos] = '\0';

		ctx.mode = VAYU_RUCA_MODE_STRICT_RU;
		CHECK(vayu_ruca_should_try_fallback(&ctx, host, pos, norm, sizeof(norm)) != VAYU_RUCA_OK,
		    "fuzz host must be rejected in Mode 2");
	}
}

static void test_i27_airdrop_awdl_bt(void)
{
	struct vayu_f42_i27_airdrop_cfg cfg;

	/* 1. Current i27-f41b baseline (Wi-Fi + BT live, but AirDrop args omitted) -> NOT ready, exact missing mask */
	const char *i27_f41b =
	    "vayu27=1 vayu_cell27=1 vayu_wifi27=1 vayu_wifi=2 vayu_bt27=1 vayu_bt=9 "
	    "nbdroot_launchd_merge=1 vayu_sleep_f41=1";
	vayu_f42_i27_airdrop_resolve(i27_f41b, &cfg);
	CHECK(cfg.wifi_en0_live, "i27-f41b Wi-Fi en0 live");
	CHECK(cfg.bt_hci_live, "i27-f41b BT HCI live");
	CHECK(cfg.launchd_merge_on, "i27-f41b launchd merge on");
	CHECK(!cfg.airdrop_stack_ready, "i27-f41b baseline not yet AirDrop-ready without BLE/AWDL flags");
	CHECK((cfg.missing_mask & VAYU_F42_AD_MISS_BT_BLE_FIX) != 0U, "detects missing vayu_bt_ble_fix=1");
	CHECK((cfg.missing_mask & VAYU_F42_AD_MISS_ADV_BRIDGE) != 0U, "detects missing adv_bridge");
	CHECK((cfg.missing_mask & VAYU_F42_AD_MISS_AWDL_IFACE) != 0U, "detects missing awdl0");

	/* 2. i27-f42 clean AirDrop opt-in cmdline -> 100% READY */
	const char *i27_f42_ad =
	    "vayu27=1 vayu_cell27=1 vayu_wifi27=1 vayu_wifi=2 vayu_bt27=1 vayu_bt=9 "
	    "vayu_bt_ble_fix=1 vayu_bt_ssp_fix=1 vayu_airdrop_f38=1 nbdroot_launchd_merge=1";
	vayu_f42_i27_airdrop_resolve(i27_f42_ad, &cfg);
	CHECK(cfg.airdrop_stack_ready && cfg.missing_mask == 0U, "i27-f42 AirDrop stack 100% ready");
	CHECK(cfg.bt_adv_bridge_on && cfg.bt_adv_bridge_mode == 1U, "adv_bridge armed by vayu_airdrop_f38=1");
	CHECK(cfg.awdl.awdl_on && cfg.awdl.awdl_tx_on && cfg.awdl.awdl_ipv6_on, "awdl0 + TX + IPv6 fe80:: armed");

	/* 3. Explicit =0 overrides MUST work cleanly */
	const char *i27_override =
	    "vayu27=1 vayu_cell27=1 vayu_wifi27=1 vayu_wifi=2 vayu_bt27=1 vayu_bt=9 "
	    "vayu_bt_ble_fix=1 vayu_airdrop_f38=1 vayu_bt_adv_bridge=0 vayu_wifi_awdl=0 nbdroot_launchd_merge=1";
	vayu_f42_i27_airdrop_resolve(i27_override, &cfg);
	CHECK(!cfg.bt_adv_bridge_on, "explicit vayu_bt_adv_bridge=0 overrides vayu_airdrop_f38=1");
	CHECK(!cfg.awdl.awdl_on && !cfg.awdl.awdl_tx_on, "explicit vayu_wifi_awdl=0 overrides vayu_airdrop_f38=1");
	CHECK(!cfg.airdrop_stack_ready, "overridden stack cleanly reports not ready");

	/* 4. Standalone vayu_wifi_awdl=1 + vayu_bt_adv_bridge=1 works without umbrella */
	const char *i27_explicit =
	    "vayu27=1 vayu_modem27_clients=1 vayu_wifi27=1 vayu_wifi=2 vayu_bt27=1 vayu_bt=9 "
	    "vayu_bt_ble_fix=1 vayu_bt_adv_bridge=2 vayu_wifi_awdl=1 nbdroot_launchd_merge=1";
	vayu_f42_i27_airdrop_resolve(i27_explicit, &cfg);
	CHECK(cfg.airdrop_stack_ready && cfg.bt_adv_bridge_mode == 2U, "explicit vayu_wifi_awdl=1 + adv_bridge=2 ready");
	CHECK(cfg.awdl.awdl_tx_on && cfg.awdl.awdl_ipv6_on, "standalone vayu_wifi_awdl=1 auto-arms TX + fe80::");

	/* 5. Compound Continuity AD (0x10 Nearby Info + 0x05 AirDrop) + AWDL TLV 0x14 + IPv6 mDNS */
	{
		const uint8_t compound[] = {
			0x10, 0x05, 0x01, 0x18, 0x00, 0x00, 0x00,
			0x05, 0x12, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x01, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x11, 0x22, 0x00
		};
		struct vayu_f41_ble_apple_scan sc;
		CHECK(vayu_f41_ble_scan_compound_apple_ad(compound, sizeof(compound), &sc), "compound 0x10+0x05 parsed");
		CHECK(sc.has_nearby_10 && sc.has_airdrop_05 && sc.primary_type == 0x05 && sc.sub_tlv_count == 2U,
		    "compound AirDrop prioritized as 0x05");

		uint8_t arpa[16];
		size_t alen = vayu_f41_awdl_build_arpa_tlv(arpa, sizeof(arpa));
		CHECK(alen == 12U && arpa[0] == 0x14U && arpa[1] == 0x09U && arpa[5] == 0x05U, "AWDL ARPA TLV 0x14 valid");

		uint8_t mdns_eth[14 + 40 + 8];
		memset(mdns_eth, 0, sizeof(mdns_eth));
		mdns_eth[12] = 0x86; mdns_eth[13] = 0xdd;
		mdns_eth[14] = 0x60; mdns_eth[14 + 6] = 17;
		mdns_eth[14 + 24] = 0xff; mdns_eth[14 + 25] = 0x02; mdns_eth[14 + 39] = 0xfb;
		mdns_eth[14 + 42] = (uint8_t)(5353 >> 8); mdns_eth[14 + 43] = (uint8_t)(5353 & 0xff);
		CHECK(vayu_f41_awdl_classify_eth(mdns_eth, sizeof(mdns_eth)) == VAYU_AWDL_PKT_MDNS_V6,
		    "awdl0 IPv6 mDNS ff02::fb:5353 classified");
	}
}

static void test_i16_touchid_bfu_hygiene(void)
{
	/* F42-09 regression fix: explicit vayu_bio_bfu_ok=0 MUST beat vayu_bio_unlock_f41=1! */
	CHECK(!vayu_f42_passcoded_bio_bfu_ok("vayu_bio_bfu_ok=0 vayu_bio_unlock_f41=1 vayu_f38=1"),
	    "explicit vayu_bio_bfu_ok=0 MUST override vayu_bio_unlock_f41=1 and vayu_f38=1");
	CHECK(vayu_f42_passcoded_bio_bfu_ok("vayu_bio_unlock_f41=1"),
	    "vayu_bio_unlock_f41=1 alone enables bio_bfu_ok");
	CHECK(vayu_f42_passcoded_bio_bfu_ok("vayu_bio_bfu_ok=0 vayu_bio_bfu_ok=1"),
	    "last-wins vayu_bio_bfu_ok=1 succeeds");
	CHECK(!vayu_f42_passcoded_bio_bfu_ok("vayu_bio_bfu_ok=1 vayu_bio_bfu_ok=0"),
	    "last-wins vayu_bio_bfu_ok=0 disables");
	CHECK(!vayu_f42_passcoded_bio_bfu_ok("xvayu_bio_unlock_f41=1"),
	    "prefix typo rejected");

	/* MiniAppleKeyStore kHKBioUnlock: no-passcode mode accepts bio_unlock_f41=1 */
	CHECK(vayu_f42_aks_eval_bio_unlock(false, false, false, 0, false, true) == VAYU_F42_AKS_OK,
	    "no-passcode mode accepts vayu_bio_unlock_f41=1 without legacy vayu_bio_unlock=1");
	CHECK(vayu_f42_aks_eval_bio_unlock(false, false, false, 0, false, false) == VAYU_F42_AKS_UNSUPPORTED,
	    "no-passcode mode rejects when neither bio_unlock nor bio_unlock_f41 is set");
	/* Strict BFU with passcode: blocked until unlocked_once when legacy vayu_bio_unlock=0 */
	CHECK(vayu_f42_aks_eval_bio_unlock(true, true, false, 0, false, true) == VAYU_F42_AKS_BLOCKED,
	    "strict BFU blocks before first passcode unlock when vayu_bio_unlock=0");
	CHECK(vayu_f42_aks_eval_bio_unlock(true, true, true, 0, false, true) == VAYU_F42_AKS_OK,
	    "after first passcode unlock, vayu_bio_unlock_f41=1 unlocks cleanly");
	CHECK(vayu_f42_aks_eval_bio_unlock(true, true, true, 60, true, true) == VAYU_F42_AKS_BLOCKED,
	    "backoff delay always blocks biometric unlock");
}

static void test_i27_cam_bio_safety(void)
{
	struct vayu_f42_i27_safety_verdict v;

	/* Clean i27-f42 daily (no cam27 live, no bio27, within 3950 B) -> SAFE */
	vayu_f42_i27_eval_safety("vayu27=1 vayu_cell27=1 vayu_wifi27=1 vayu_bt27=1 vayu_bt=9", false, false, &v);
	CHECK(v.daily_safe && !v.cam27_live_risk && !v.bio27_useless_risk && v.cmdline_ok,
	    "clean i27-f42 daily without cam27/bio27 is safe");

	/* Read-only cam27 survey alone (no TLMM/step 6) does not trigger live contig/SMMU risk */
	vayu_f42_i27_eval_safety("vayu27=1 vayu_cam27=1", false, false, &v);
	CHECK(!v.cam27_live_risk && v.daily_safe, "read-only vayu_cam27=1 survey has no live DMA risk");

	/* Live cam27 without i27 Camera.app userland -> flagged unsafe for daily */
	vayu_f42_i27_eval_safety("vayu27=1 vayu_cam27=1 vayu_camera_xnu_tlmm=1", false, false, &v);
	CHECK(v.cam27_live_risk && !v.daily_safe, "live cam27 without userland bridge flagged unsafe for daily");

	/* bio27 / vayu_fp_real without i27 vayu_biod userland -> flagged unsafe for daily */
	vayu_f42_i27_eval_safety("vayu27=1 vayu_bio27=1 vayu_fp_real=3", false, false, &v);
	CHECK(v.bio27_useless_risk && !v.daily_safe, "bio27 without i27 vayu_biod flagged unsafe for daily");

	/* Cmdline budget boundary: 3595 + 355 = 3950 PASS, 3596 + 355 = 3951 FAIL */
	char big[3600];
	memset(big, 'a', 3595);
	big[3595] = '\0';
	vayu_f42_i27_eval_safety(big, false, false, &v);
	CHECK(v.cmdline_ok && v.daily_safe, "3595 B (+355 = 3950 B) fits exact budget");
	big[3595] = 'b';
	big[3596] = '\0';
	vayu_f42_i27_eval_safety(big, false, false, &v);
	CHECK(!v.cmdline_ok && !v.daily_safe, "3596 B (+355 = 3951 B) exceeds 3950 B budget");
}

int main(void)
{
	test_ruca_strict_mode2();
	test_i27_airdrop_awdl_bt();
	test_i16_touchid_bfu_hygiene();
	test_i27_cam_bio_safety();

	printf("test_f42_09: %llu PASS, %llu FAIL\n",
	    (unsigned long long)g_pass, (unsigned long long)g_fail);
	return g_fail == 0 ? 0 : 1;
}
