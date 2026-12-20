/*
 * vayu_ruca_policy.h -- Strictly-Scoped Russian MinCifry Root CA Policy Engine (F41-09)
 *
 * SECURITY CONTRACT ("серты минцифры пусть ТОЛЬКО на российские сервисы работают"):
 *   1. Opt-in behind boot-arg `vayu_ruca_scoped=1` (Russian TLDs minus global-brand
 *      anti-MITM denylist) or `vayu_ruca_scoped=2` (strict Russian banking/gov/NSPK
 *      allowlist only). Default 0 = completely inert pass-through.
 *   2. NEVER installs Russian Trusted Root CA into global iOS TrustStore.
 *   3. Apple's standard system trust evaluation ALWAYS runs FIRST untouched.
 *   4. Re-evaluation with the SHA-256-pinned Russian Trusted Root CA runs ONLY when:
 *        (a) Apple evaluation failed and result is NOT explicit kSecTrustResultDeny;
 *        (b) Caller set ZERO custom pinning anchors on this SecTrustRef;
 *        (c) Every policy on SecTrustRef is strictly SSL server (kSecPolicyClient != true)
 *            or optional Revocation, with EXACTLY ONE SSL server policy and ZERO
 *            BasicX509 / CodeSigning / S/MIME / IPSec / EAP policies;
 *        (d) Target hostname (exact raw length checked against embedded NUL bytes!) is a
 *            strictly valid RFC 1035 ASCII LDH DNS name (no IPv4/IPv6, no wildcards,
 *            no ports/slashes/userinfo, labels 1..63 chars, no leading/trailing '-',
 *            at most one trailing '.', total <= 253 chars);
 *        (e) Mode 1: ends at a label boundary in an allowed Russian TLD
 *            (.ru, .su, .xn--p1ai, .moscow, .xn--80adxhks, .tatar, .xn--p1acf)
 *            AND is NOT on the global-brand anti-MITM denylist (e.g. google.ru,
 *            apple.ru, telegram.ru, github.ru, youtube.ru, icloud.ru, etc.);
 *            Mode 2: matches an explicitly allowlisted Russian gov/bank/NSPK/Mir domain
 *            or subdomain thereof;
 *        (f) Local DER root certificate matches the exact 32-byte SHA-256 pin.
 *   5. Anchors are ALWAYS restored (NULL + AnchorCertificatesOnly=false) on BOTH
 *      success and failure so a reused SecTrustRef can never retain Russian CA.
 *
 * Pure C11 freestanding header: zero libc/heap/CoreFoundation dependencies.
 * Safe for inject_ruca.c (iOS 16.5 + iOS 27) and host ASan+UBSan tests.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _VAYU_RUCA_POLICY_H_
#define _VAYU_RUCA_POLICY_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define VAYU_RUCA_MAX_HOST_LEN   253U
#define VAYU_RUCA_MAX_LABEL_LEN  63U

#define VAYU_RUCA_MODE_OFF       0U
#define VAYU_RUCA_MODE_RU_TLD    1U  /* Allowed RU TLDs minus global-brand anti-MITM denylist */
#define VAYU_RUCA_MODE_STRICT_RU 2U  /* Explicit RU gov/bank/NSPK/Mir service allowlist only */

/* Exact SHA-256 of official Russian Trusted Root CA DER (2022-03-01 .. 2032-02-27). */
static const uint8_t vayu_ruca_root_sha256[32] = {
	0xd2, 0x6d, 0x2d, 0x02, 0x31, 0xb7, 0xc3, 0x9f,
	0x92, 0xcc, 0x73, 0x85, 0x12, 0xba, 0x54, 0x10,
	0x35, 0x19, 0xe4, 0x40, 0x5d, 0x68, 0xb5, 0xbd,
	0x70, 0x3e, 0x97, 0x88, 0xca, 0x8e, 0xcf, 0x31
};

enum vayu_ruca_reject_reason {
	VAYU_RUCA_OK = 0,
	VAYU_RUCA_REJ_DISABLED = 1,
	VAYU_RUCA_REJ_NULL_OR_EMPTY = 2,
	VAYU_RUCA_REJ_EMBEDDED_NUL = 3,
	VAYU_RUCA_REJ_TOO_LONG = 4,
	VAYU_RUCA_REJ_BAD_CHAR = 5,
	VAYU_RUCA_REJ_BAD_LABEL = 6,
	VAYU_RUCA_REJ_IP_LITERAL = 7,
	VAYU_RUCA_REJ_NOT_RU_TLD = 8,
	VAYU_RUCA_REJ_GLOBAL_BRAND_DENY = 9,
	VAYU_RUCA_REJ_NOT_IN_STRICT_LIST = 10,
	VAYU_RUCA_REJ_EXPLICIT_DENY = 11,
	VAYU_RUCA_REJ_CUSTOM_ANCHOR = 12,
	VAYU_RUCA_REJ_BAD_POLICY = 13,
	VAYU_RUCA_REJ_NO_SSL_SERVER = 14,
	VAYU_RUCA_REJ_MULTI_SSL_POLICY = 15,
};

struct vayu_ruca_policy_ctx {
	uint32_t mode;                  /* 0=off, 1=RU TLD - global brands, 2=strict RU services */
	bool     apple_eval_ok;         /* true if standard Apple system trust succeeded */
	bool     explicit_deny;         /* true if kSecTrustResultDeny */
	bool     has_custom_anchors;    /* true if caller pinned anchors or query failed */
	uint32_t ssl_server_policies;   /* count of kSecPolicyAppleSSL server policies */
	bool     has_ssl_client_policy; /* true if any SSL policy has kSecPolicyClient=true or bad type */
	bool     has_non_ssl_policy;    /* true if any policy != SSL and != Revocation */
	bool     pin_sha256_valid;      /* true if loaded root DER matched vayu_ruca_root_sha256 */
};

static inline size_t
vayu_ruca_cstr_len(const char *s)
{
	size_t n = 0;
	if (s == NULL) return 0;
	while (s[n] != '\0') n++;
	return n;
}

static inline bool
vayu_ruca_mem_eq(const char *a, const char *b, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		if (a[i] != b[i]) return false;
	}
	return true;
}

/*
 * Check if normalized lowercase DNS name `host` (length `len`, no trailing dot)
 * equals `domain` or is a strict subdomain `*.<domain>`.
 */
static inline bool
vayu_ruca_host_matches_domain(const char *host, size_t len, const char *domain)
{
	size_t dlen = vayu_ruca_cstr_len(domain);
	if (dlen == 0 || len < dlen) return false;
	if (len == dlen) {
		return vayu_ruca_mem_eq(host, domain, dlen);
	}
	if (host[len - dlen - 1U] != '.') return false;
	return vayu_ruca_mem_eq(host + (len - dlen), domain, dlen);
}

/*
 * Extract the second-level label immediately preceding the matched TLD suffix.
 * For `mail.google.ru` with TLD `.ru` (slen=3), writes `google` (start=5, out_len=6).
 */
static inline bool
vayu_ruca_extract_sld(const char *norm, size_t len, size_t tld_len,
    const char **sld_out, size_t *sld_len_out)
{
	if (len <= tld_len) return false;
	size_t end = len - tld_len; /* index of '.' starting TLD */
	if (end == 0 || norm[end] != '.') return false;
	size_t start = end;
	while (start > 0 && norm[start - 1U] != '.') {
		start--;
	}
	if (end == start) return false;
	*sld_out = norm + start;
	*sld_len_out = end - start;
	return true;
}

/*
 * Global-brand anti-MITM denylist: even on Russian ccTLDs (.ru/.su/.рф/etc.),
 * MinCifry CA must NEVER be accepted as a fallback anchor for global tech,
 * messaging, Apple, Google, cloud, or developer brands (which use globally
 * trusted roots and pass Apple system trust on step 1 without Russian CA).
 */
static inline bool
vayu_ruca_is_denied_global_brand(const char *sld, size_t sld_len)
{
	static const char *const kDeniedBrands[] = {
		"google", "googleapis", "gstatic", "googleusercontent", "gmail",
		"youtube", "youtu", "android", "chromium",
		"apple", "icloud", "me", "mzstatic", "cdn-apple", "aaplimg",
		"telegram", "t", "tdesktop",
		"github", "githubusercontent", "gitlab", "bitbucket",
		"whatsapp", "signal", "viber", "discord", "slack", "zoom",
		"proton", "protonmail", "tutanota",
		"cloudflare", "akamai", "fastly", "cloudfront",
		"openai", "chatgpt", "anthropic", "claude",
		"mozilla", "firefox", "wikipedia", "wikimedia",
		"microsoft", "live", "outlook", "office", "azure", "xbox",
		"amazon", "amazonaws", "aws",
		"facebook", "fb", "instagram", "meta", "threads", "twitter", "x",
		"netflix", "spotify", "reddit", "dropbox", "steam", "steampowered",
		"paypal", "stripe", "visa", "mastercard",
		"debian", "ubuntu", "archlinux", "kernel", "docker", "npmjs", "pypi",
	};
	for (size_t i = 0; i < sizeof(kDeniedBrands) / sizeof(kDeniedBrands[0]); i++) {
		size_t blen = vayu_ruca_cstr_len(kDeniedBrands[i]);
		if (sld_len == blen && vayu_ruca_mem_eq(sld, kDeniedBrands[i], blen)) {
			return true;
		}
	}
	return false;
}

/*
 * Strict Mode (vayu_ruca_scoped=2) allowlist: Russian government, banks,
 * NSPK / SBP / Mir payment infrastructure, and critical domestic services.
 */
static inline bool
vayu_ruca_is_strict_ru_service(const char *norm, size_t len)
{
	static const char *const kStrictDomains[] = {
		/* Government & state portals */
		"gosuslugi.ru", "gosuslugi.xn--p1ai", "gov.ru", "nalog.ru",
		"mos.ru", "cbr.ru", "pochta.ru", "rzd.ru", "esia.gosuslugi.ru",
		"xn--d1abbgf6aiiy.xn--p1ai",   /* президент.рф */
		"xn--c1aaceme9acfqh.xn--p1ai", /* госуслуги.рф */
		"xn--80aesfpebagmfblc0a.xn--p1ai", /* объясняем.рф */
		/* NSPK / SBP / Mir */
		"nspk.ru", "mirpayonline.ru", "mironline.ru", "privetmir.ru",
		/* Major Russian banks */
		"sberbank.ru", "sber.ru", "sberdevices.ru",
		"tbank.ru", "tinkoff.ru",
		"vtb.ru", "vtb24.ru",
		"alfabank.ru", "alfa-bank.ru",
		"gazprombank.ru", "psbank.ru", "rshb.ru", "pochtabank.ru",
		"sovcombank.ru", "open.ru", "raiffeisen.ru", "mkb.ru",
		"rosbank.ru", "uralsib.ru", "akbars.ru", "mtsbank.ru",
		"ozon.ru", "wildberries.ru", "wb.ru",
		/* Major Russian domestic platforms */
		"yandex.ru", "ya.ru", "vk.ru", "mail.ru", "rbc.ru",
		"megafon.ru", "mts.ru", "beeline.ru", "tele2.ru", "t2.ru", "rt.ru",
	};
	for (size_t i = 0; i < sizeof(kStrictDomains) / sizeof(kStrictDomains[0]); i++) {
		if (vayu_ruca_host_matches_domain(norm, len, kStrictDomains[i])) {
			return true;
		}
	}
	return false;
}

/*
 * Validate and normalize `raw[0..raw_len)` for Russian MinCifry CA eligibility.
 * Explicitly takes `raw_len` so embedded NUL bytes from CFStringGetBytes() are caught!
 */
static inline enum vayu_ruca_reject_reason
vayu_ruca_validate_host_ex(const char *raw, size_t raw_len, uint32_t mode,
    char *norm_out, size_t norm_sz)
{
	static const char *const kAllowedTlds[] = {
		".ru",
		".su",
		".xn--p1ai",     /* .рф */
		".moscow",
		".xn--80adxhks", /* .москва */
		".tatar",
		".xn--p1acf",    /* .рус */
	};

	if (mode == VAYU_RUCA_MODE_OFF) {
		return VAYU_RUCA_REJ_DISABLED;
	}
	if (raw == NULL || raw_len == 0U || norm_out == NULL || norm_sz < 2U) {
		return VAYU_RUCA_REJ_NULL_OR_EMPTY;
	}

	/* Catch embedded NUL smuggling (e.g. "sberbank.ru\0.google.com") */
	for (size_t i = 0; i < raw_len; i++) {
		if (raw[i] == '\0') {
			return VAYU_RUCA_REJ_EMBEDDED_NUL;
		}
	}

	size_t len = raw_len;
	/* Allow at most ONE trailing DNS root dot */
	if (raw[len - 1U] == '.') {
		len--;
		if (len == 0U) {
			return VAYU_RUCA_REJ_BAD_LABEL;
		}
	}
	if (len > VAYU_RUCA_MAX_HOST_LEN || len >= norm_sz) {
		return VAYU_RUCA_REJ_TOO_LONG;
	}
	if (raw[0] == '.' || raw[len - 1U] == '.') {
		return VAYU_RUCA_REJ_BAD_LABEL;
	}

	/* Normalize ASCII lowercase and validate strict RFC 1035 LDH character set */
	bool has_colon = false;
	for (size_t i = 0; i < len; i++) {
		unsigned char c = (unsigned char)raw[i];
		if (c == ':') {
			has_colon = true;
			break;
		}
		if (c >= 'A' && c <= 'Z') {
			c = (unsigned char)(c - 'A' + 'a');
		}
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.')) {
			return VAYU_RUCA_REJ_BAD_CHAR;
		}
		norm_out[i] = (char)c;
	}
	if (has_colon) {
		return VAYU_RUCA_REJ_IP_LITERAL;
	}
	norm_out[len] = '\0';

	/* Validate every DNS label: length 1..63, no leading/trailing '-', reject all-numeric IPv4 */
	size_t label_start = 0;
	size_t label_count = 0;
	size_t all_digit_labels = 0;
	bool last_label_all_digits = false;

	for (size_t i = 0; i <= len; i++) {
		if (i == len || norm_out[i] == '.') {
			size_t llen = i - label_start;
			if (llen == 0U || llen > VAYU_RUCA_MAX_LABEL_LEN) {
				return VAYU_RUCA_REJ_BAD_LABEL;
			}
			if (norm_out[label_start] == '-' || norm_out[i - 1U] == '-') {
				return VAYU_RUCA_REJ_BAD_LABEL;
			}
			bool all_digits = true;
			for (size_t j = label_start; j < i; j++) {
				if (norm_out[j] < '0' || norm_out[j] > '9') {
					all_digits = false;
					break;
				}
			}
			label_count++;
			if (all_digits) {
				all_digit_labels++;
			}
			last_label_all_digits = all_digits;
			label_start = i + 1U;
		}
	}

	/* Reject IPv4 literals and numeric-only TLDs (RFC 1123/3696) */
	if (label_count < 2U) {
		return VAYU_RUCA_REJ_NOT_RU_TLD;
	}
	if (all_digit_labels == label_count || last_label_all_digits) {
		return VAYU_RUCA_REJ_IP_LITERAL;
	}

	/* Check allowed Russian TLD suffix at a strict label boundary */
	size_t matched_tld_len = 0;
	for (size_t i = 0; i < sizeof(kAllowedTlds) / sizeof(kAllowedTlds[0]); i++) {
		size_t slen = vayu_ruca_cstr_len(kAllowedTlds[i]);
		if (len > slen && vayu_ruca_mem_eq(norm_out + (len - slen), kAllowedTlds[i], slen)) {
			matched_tld_len = slen;
			break;
		}
	}
	if (matched_tld_len == 0U) {
		return VAYU_RUCA_REJ_NOT_RU_TLD;
	}

	/* Anti-MITM global-brand denylist (blocks google.ru, apple.ru, telegram.ru, github.ru, etc.) */
	const char *sld = NULL;
	size_t sld_len = 0;
	if (!vayu_ruca_extract_sld(norm_out, len, matched_tld_len, &sld, &sld_len)) {
		return VAYU_RUCA_REJ_BAD_LABEL;
	}
	if (vayu_ruca_is_denied_global_brand(sld, sld_len)) {
		return VAYU_RUCA_REJ_GLOBAL_BRAND_DENY;
	}

	/* Mode 2 (vayu_ruca_scoped=2): restrict further to explicit RU bank/gov/NSPK allowlist */
	if (mode >= VAYU_RUCA_MODE_STRICT_RU) {
		if (!vayu_ruca_is_strict_ru_service(norm_out, len)) {
			return VAYU_RUCA_REJ_NOT_IN_STRICT_LIST;
		}
	}

	return VAYU_RUCA_OK;
}

/* Convenience wrapper for NUL-terminated C strings. */
static inline bool
vayu_ruca_host_allowed(const char *raw, uint32_t mode, char *norm_out, size_t norm_sz)
{
	if (raw == NULL) return false;
	return vayu_ruca_validate_host_ex(raw, vayu_ruca_cstr_len(raw), mode, norm_out, norm_sz) == VAYU_RUCA_OK;
}

/*
 * Last-wins boot-arg parser matching XNU PE_parse_boot_argn semantics:
 * `vayu_ruca_scoped=1 ... vayu_ruca_scoped=0` evaluates to 0 (disabled).
 */
static inline uint32_t
vayu_ruca_parse_bootarg(const char *bootargs, const char *name)
{
	if (bootargs == NULL || name == NULL) return 0U;
	size_t nlen = vayu_ruca_cstr_len(name);
	if (nlen == 0U) return 0U;

	uint32_t result = 0U;
	const char *p = bootargs;
	while (*p != '\0') {
		while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
		if (*p == '\0') break;
		const char *e = p;
		while (*e != '\0' && *e != ' ' && *e != '\t' && *e != '\n' && *e != '\r') e++;
		size_t tlen = (size_t)(e - p);
		if (tlen > nlen + 1U && vayu_ruca_mem_eq(p, name, nlen) && p[nlen] == '=') {
			const char *q = p + nlen + 1U;
			uint32_t v = 0;
			bool any_digit = false;
			while (q < e && *q >= '0' && *q <= '9') {
				v = v * 10U + (uint32_t)(*q - '0');
				any_digit = true;
				q++;
			}
			if (any_digit && q == e) {
				result = v; /* last valid token wins */
			}
		}
		p = e;
	}
	return result;
}

/*
 * Full decision gate for SecTrust fallback eligibility (host-testable state machine).
 * Returns VAYU_RUCA_OK ONLY if pinned Russian CA fallback is strictly permitted.
 */
static inline enum vayu_ruca_reject_reason
vayu_ruca_should_try_fallback(const struct vayu_ruca_policy_ctx *ctx,
    const char *raw_host, size_t raw_host_len, char *norm_out, size_t norm_sz)
{
	if (ctx == NULL || ctx->mode == VAYU_RUCA_MODE_OFF) {
		return VAYU_RUCA_REJ_DISABLED;
	}
	if (ctx->apple_eval_ok) {
		return VAYU_RUCA_REJ_DISABLED; /* Never touch Apple-trusted connections */
	}
	if (ctx->explicit_deny) {
		return VAYU_RUCA_REJ_EXPLICIT_DENY;
	}
	if (ctx->has_custom_anchors) {
		return VAYU_RUCA_REJ_CUSTOM_ANCHOR;
	}
	if (ctx->has_non_ssl_policy || ctx->has_ssl_client_policy) {
		return VAYU_RUCA_REJ_BAD_POLICY;
	}
	if (ctx->ssl_server_policies == 0U) {
		return VAYU_RUCA_REJ_NO_SSL_SERVER;
	}
	if (ctx->ssl_server_policies > 1U) {
		return VAYU_RUCA_REJ_MULTI_SSL_POLICY;
	}
	if (!ctx->pin_sha256_valid) {
		return VAYU_RUCA_REJ_DISABLED;
	}
	return vayu_ruca_validate_host_ex(raw_host, raw_host_len, ctx->mode, norm_out, norm_sz);
}

#endif /* _VAYU_RUCA_POLICY_H_ */
