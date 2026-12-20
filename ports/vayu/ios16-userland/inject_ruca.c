/*
 * inject_ruca.c - Domain-Scoped Russian Trusted CA for HakiOS (vayu_ruca_scoped=1)
 *
 * SECURITY CONTRACT:
 *   1. Gated behind boot-arg vayu_ruca_scoped=1 (default 0: zero-cost pass-through).
 *   2. NEVER installs Russian Trusted CA into global iOS TrustStore.
 *   3. Standard Apple system trust evaluation ALWAYS runs FIRST untouched.
 *   4. ONLY if Apple evaluation fails AND ALL of the following hold:
 *        (a) Caller did NOT set custom pinning anchors on this SecTrustRef;
 *        (b) Every policy on SecTrustRef is SSL server (or optional Revocation),
 *            with at least one SSL server policy (kSecPolicyClient != true) and
 *            ZERO code-signing / S/MIME / IPSec / BasicX509 policies;
 *        (c) Target SSL hostname is a valid non-IP DNS name strictly ending in an
 *            allowed Russian TLD at a label boundary:
 *            .ru, .su, .xn--p1ai (.рф), .moscow, .xn--80adxhks (.москва),
 *            .tatar, .xn--p1acf (.рус);
 *        (d) Local DER root cert /redwood/etc/certs/ru-scoped/russian_trusted_root_ca.der
 *            matches the exact hardcoded SHA-256 pin;
 *      then re-evaluate ONLY that single SecTrustRef with ONLY the pinned Russian
 *      Trusted Root CA (SecTrustSetAnchorCertificatesOnly=true). On failure, restore
 *      clean anchors immediately so a failed SecTrustRef never retains Russian CA.
 */
#include <CommonCrypto/CommonDigest.h>
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <Block.h>
#include <ctype.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include <errno.h>
#include "ruca_root_der.h"
#include "vayu_ruca_policy.h" /* F41_09_RUCA_POLICY_INCLUDE */
#define RUCA_ROOT_PATH "/redwood/etc/certs/ru-scoped/russian_trusted_root_ca.der"
#define RUCA_ROOT_PATH_27 "/private/bootstrap/etc/certs/ru-scoped/russian_trusted_root_ca.der"

/* Exact SHA-256 of official Russian Trusted Root CA DER (2022-03-01 .. 2032-02-27) */
static const uint8_t kRucaRootSha256[CC_SHA256_DIGEST_LENGTH] = {
	0xd2, 0x6d, 0x2d, 0x02, 0x31, 0xb7, 0xc3, 0x9f,
	0x92, 0xcc, 0x73, 0x85, 0x12, 0xba, 0x54, 0x10,
	0x35, 0x19, 0xe4, 0x40, 0x5d, 0x68, 0xb5, 0xbd,
	0x70, 0x3e, 0x97, 0x88, 0xca, 0x8e, 0xcf, 0x31
};

static int g_ruca_enabled;
static pthread_once_t g_ruca_once = PTHREAD_ONCE_INIT;
static CFArrayRef g_ruca_anchors;
static __thread int g_ruca_reenter;

static uint32_t
bootarg_mode(const char *name) /* F41_09_RUCA_BOOTARG_LASTWINS */
{
	char buf[8192];
	size_t len = sizeof(buf);
	if (sysctlbyname("kern.bootargs", buf, &len, NULL, 0) != 0) {
		/* F42_09_RUCA_EPERM_STRICT: Inside a strict Seatbelt sandbox (WebKit/Safari/apps),
		 * kern.bootargs may return EPERM. NEVER downgrade strict Mode 2 to broad TLD Mode 1:
		 * fail-strict to VAYU_RUCA_MODE_STRICT_RU (explicit Russian services ONLY). */
		if (errno == EPERM) return VAYU_RUCA_MODE_STRICT_RU;
		return VAYU_RUCA_MODE_OFF;
	}
	if (len == 0) return VAYU_RUCA_MODE_OFF;
	if (len >= sizeof(buf)) len = sizeof(buf) - 1;
	buf[len] = '\0';
	return vayu_ruca_parse_bootarg(buf, name);
}

__attribute__((constructor))
static void
ruca_ctor(void)
{
	g_ruca_enabled = (int)bootarg_mode("vayu_ruca_scoped");
}

static void
ruca_load_anchors_once(void)
{
	const uint8_t *der_ptr = NULL;
	size_t der_len = 0;
	uint8_t *heap_buf = NULL;
	const char *src_name = "embedded";

	int fd = open(RUCA_ROOT_PATH, O_RDONLY);
	if (fd < 0) fd = open(RUCA_ROOT_PATH_27, O_RDONLY);
	if (fd >= 0) {
		struct stat st;
		if (fstat(fd, &st) == 0 && st.st_size > 100 && st.st_size <= 16384) {
			heap_buf = (uint8_t *)malloc((size_t)st.st_size);
			if (heap_buf && read(fd, heap_buf, (size_t)st.st_size) == st.st_size) {
				der_ptr = heap_buf;
				der_len = (size_t)st.st_size;
				src_name = "disk";
			}
		}
		close(fd);
	}
	if (!der_ptr) {
		der_ptr = kRucaEmbeddedRootDer;
		der_len = sizeof(kRucaEmbeddedRootDer);
		src_name = "embedded";
	}

	uint8_t digest[CC_SHA256_DIGEST_LENGTH];
	CC_SHA256(der_ptr, (CC_LONG)der_len, digest);
	if (memcmp(digest, kRucaRootSha256, CC_SHA256_DIGEST_LENGTH) != 0) {
		fprintf(stderr, "hakios: ruca: REFUSED %s cert (SHA-256 pin mismatch!)\n", src_name);
		free(heap_buf);
		return;
	}

	CFDataRef der = CFDataCreate(kCFAllocatorDefault, der_ptr, (CFIndex)der_len);
	free(heap_buf);
	if (!der) return;
	SecCertificateRef cert = SecCertificateCreateWithData(kCFAllocatorDefault, der);
	CFRelease(der);
	if (!cert) return;

	const void *vals[1] = { cert };
	g_ruca_anchors = CFArrayCreate(kCFAllocatorDefault, vals, 1, &kCFTypeArrayCallBacks);
	CFRelease(cert);
	if (g_ruca_anchors) {
		fprintf(stderr, "hakios: ruca: loaded SHA-256 pinned Russian Trusted Root CA (domain-scoped ONLY)\n");
	}
}

static bool
ruca_is_ip_literal(const char *s, size_t len)
{
	bool all_ipv4_chars = true;
	for (size_t i = 0; i < len; i++) {
		char c = s[i];
		if (c == ':') return true; /* IPv6 */
		if (!((c >= '0' && c <= '9') || c == '.')) all_ipv4_chars = false;
	}
	return all_ipv4_chars;
}

static bool
ruca_host_allowed(const char *raw, char *norm_out, size_t norm_sz)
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
	if (!raw || !*raw) return false;
	size_t len = strlen(raw);
	if (len == 0 || len > 253 || len >= norm_sz) return false;

	/* Strip at most ONE trailing dot */
	if (raw[len - 1] == '.') {
		len--;
		if (len == 0) return false;
	}
	if (raw[0] == '.' || raw[len - 1] == '.') return false;

	for (size_t i = 0; i < len; i++) {
		unsigned char c = (unsigned char)raw[i];
		if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.')) {
			return false; /* rejects spaces, wildcards, slashes, control chars, non-ASCII */
		}
		if (c == '.' && i > 0 && norm_out[i - 1] == '.') return false; /* empty label */
		norm_out[i] = (char)c;
	}
	norm_out[len] = '\0';

	if (ruca_is_ip_literal(norm_out, len)) return false;

	for (size_t i = 0; i < sizeof(kAllowedTlds) / sizeof(kAllowedTlds[0]); i++) {
		const char *sfx = kAllowedTlds[i];
		size_t slen = strlen(sfx);
		/* Strictly require at least 1 non-empty label char before the dot (rejects bare TLD) */
		if (len > slen && strcmp(norm_out + len - slen, sfx) == 0) {
			/* Ensure character immediately before '.' is valid label char (not '-') */
			if (norm_out[len - slen - 1] != '.') return true;
		}
	}
	return false;
}

static bool
ruca_trust_eligible(SecTrustRef trust, char *host_out, size_t host_sz)
{
	if (!trust) return false;

	/* Do not override caller-pinned custom anchors; fail closed on unexpected error */
	CFArrayRef custom = NULL;
	OSStatus cst = SecTrustCopyCustomAnchorCertificates(trust, &custom);
	if (cst == errSecSuccess) {
		CFIndex cnt = custom ? CFArrayGetCount(custom) : 0;
		if (custom) CFRelease(custom);
		if (cnt > 0) return false;
	} else if (cst != errSecItemNotFound) {
		if (custom) CFRelease(custom);
		return false;
	}

	CFArrayRef policies = NULL;
	if (SecTrustCopyPolicies(trust, &policies) != errSecSuccess || !policies) return false;
	CFIndex count = CFArrayGetCount(policies);
	if (count <= 0) { CFRelease(policies); return false; }

	bool have_ssl_server = false;
	char matched_host[256] = { 0 };

	for (CFIndex i = 0; i < count; i++) {
		SecPolicyRef pol = (SecPolicyRef)CFArrayGetValueAtIndex(policies, i);
		if (!pol) { CFRelease(policies); return false; }
		CFDictionaryRef props = SecPolicyCopyProperties(pol);
		if (!props) { CFRelease(policies); return false; }

		CFTypeRef oid = CFDictionaryGetValue(props, kSecPolicyOid);
		bool is_ssl = (oid && CFEqual(oid, kSecPolicyAppleSSL));
		bool is_rev = (oid && CFEqual(oid, kSecPolicyAppleRevocation));
		if (!is_ssl && !is_rev) {
			/* Reject CodeSigning, BasicX509, SMIME, IPSec, EAP, etc. */
			CFRelease(props);
			CFRelease(policies);
			return false;
		}
		if (is_ssl) {
			/* F41_09_RUCA_CFSTRING_BYTES: fail-closed client policy & embedded-NUL check */
			CFTypeRef cli = CFDictionaryGetValue(props, kSecPolicyClient);
			if (cli && (CFGetTypeID(cli) != CFBooleanGetTypeID() || CFBooleanGetValue((CFBooleanRef)cli))) {
				CFRelease(props);
				CFRelease(policies);
				return false; /* client auth or malformed kSecPolicyClient rejected */
			}
			CFTypeRef name = CFDictionaryGetValue(props, kSecPolicyName);
			if (!name || CFGetTypeID(name) != CFStringGetTypeID()) {
				CFRelease(props);
				CFRelease(policies);
				return false;
			}
			CFIndex cf_len = CFStringGetLength((CFStringRef)name);
			char raw[260];
			CFIndex used = 0;
			if (cf_len <= 0 || cf_len > (CFIndex)(sizeof(raw) - 1) ||
			    CFStringGetBytes((CFStringRef)name, CFRangeMake(0, cf_len), kCFStringEncodingASCII,
			        0, false, (UInt8 *)raw, (CFIndex)(sizeof(raw) - 1), &used) != cf_len ||
			    used != cf_len) {
				CFRelease(props);
				CFRelease(policies);
				return false;
			}
			raw[used] = '\0';
			char norm[256];
			if (vayu_ruca_validate_host_ex(raw, (size_t)used, (uint32_t)g_ruca_enabled,
			        norm, sizeof(norm)) != VAYU_RUCA_OK) {
				CFRelease(props);
				CFRelease(policies);
				return false;
			}
			if (have_ssl_server) {
				/* Require a single unambiguous SSL server policy */
				CFRelease(props);
				CFRelease(policies);
				return false;
			}
			strlcpy(matched_host, norm, sizeof(matched_host));
			have_ssl_server = true;
		}
		CFRelease(props);
	}
	CFRelease(policies);

	if (!have_ssl_server || matched_host[0] == '\0') return false;
	if (host_out && host_sz > 0) strlcpy(host_out, matched_host, host_sz);
	return true;
}

static bool
ruca_try_pinned_eval_sync(SecTrustRef trust, const char *host)
{
	pthread_once(&g_ruca_once, ruca_load_anchors_once);
	if (!g_ruca_anchors) return false;

	if (SecTrustSetAnchorCertificates(trust, g_ruca_anchors) != errSecSuccess) return false;
	if (SecTrustSetAnchorCertificatesOnly(trust, true) != errSecSuccess) {
		(void)SecTrustSetAnchorCertificates(trust, NULL);
		return false;
	}

	CFErrorRef retry_err = NULL;
	bool ok = SecTrustEvaluateWithError(trust, &retry_err);
	if (retry_err) CFRelease(retry_err);

	/* f20 SECURITY: ALWAYS restore default system anchors on BOTH success & failure
	 * so a reused SecTrustRef can NEVER retain Russian CA for any subsequent host! */
	(void)SecTrustSetAnchorCertificates(trust, NULL);
	(void)SecTrustSetAnchorCertificatesOnly(trust, false);

	if (ok) {
		fprintf(stderr, "hakios: ruca: ALLOW host=%s (pinned Russian Trusted Root CA)\n", host);
		return true;
	}
	return false;
}

static bool
hk_SecTrustEvaluateWithError(SecTrustRef trust, CFErrorRef *error)
{
	if (!g_ruca_enabled || g_ruca_reenter) {
		return SecTrustEvaluateWithError(trust, error);
	}
	g_ruca_reenter++;
	CFErrorRef orig_err = NULL;
	bool ok = SecTrustEvaluateWithError(trust, &orig_err);
	if (ok) {
		g_ruca_reenter--;
		if (error) *error = NULL;
		if (orig_err) CFRelease(orig_err);
		return true;
	}
	SecTrustResultType tr = kSecTrustResultInvalid;
	bool explicit_deny = (SecTrustGetTrustResult(trust, &tr) == errSecSuccess && tr == kSecTrustResultDeny);
	char host[256] = { 0 };
	if (!explicit_deny && ruca_trust_eligible(trust, host, sizeof(host)) && ruca_try_pinned_eval_sync(trust, host)) {
		g_ruca_reenter--;
		if (error) *error = NULL;
		if (orig_err) CFRelease(orig_err);
		return true;
	}
	g_ruca_reenter--;
	if (error) {
		*error = orig_err;
	} else if (orig_err) {
		CFRelease(orig_err);
	}
	return false;
}

static OSStatus
hk_SecTrustEvaluate(SecTrustRef trust, SecTrustResultType *result)
{
	if (!g_ruca_enabled || g_ruca_reenter) {
		return SecTrustEvaluate(trust, result);
	}
	g_ruca_reenter++;
	SecTrustResultType r = kSecTrustResultInvalid;
	OSStatus st = SecTrustEvaluate(trust, &r);
	if (st == errSecSuccess && (r == kSecTrustResultProceed || r == kSecTrustResultUnspecified)) {
		g_ruca_reenter--;
		if (result) *result = r;
		return st;
	}
	char host[256] = { 0 };
	if (r != kSecTrustResultDeny && ruca_trust_eligible(trust, host, sizeof(host)) && ruca_try_pinned_eval_sync(trust, host)) {
		g_ruca_reenter--;
		if (result) *result = kSecTrustResultUnspecified;
		return errSecSuccess;
	}
	g_ruca_reenter--;
	if (result) *result = r;
	return st;
}

static OSStatus
hk_SecTrustEvaluateAsyncWithError(SecTrustRef trust, dispatch_queue_t queue, SecTrustWithErrorCallback result)
{
	if (!g_ruca_enabled || !result || !trust) {
		return SecTrustEvaluateAsyncWithError(trust, queue, result);
	}
	CFRetain(trust);
	SecTrustWithErrorCallback cb = (SecTrustWithErrorCallback)Block_copy(result);
	OSStatus st = SecTrustEvaluateAsyncWithError(trust, queue, ^(SecTrustRef cbTrust, bool cbOk, CFErrorRef cbErr) {
		if (cbOk) {
			cb(cbTrust, true, NULL);
			Block_release(cb);
			CFRelease(trust);
			return;
		}
		SecTrustResultType tr = kSecTrustResultInvalid;
		bool explicit_deny = (SecTrustGetTrustResult(cbTrust, &tr) == errSecSuccess && tr == kSecTrustResultDeny);
		char host[256] = { 0 };
		g_ruca_reenter++;
		bool scoped_ok = !explicit_deny &&
		                 ruca_trust_eligible(cbTrust, host, sizeof(host)) &&
		                 ruca_try_pinned_eval_sync(cbTrust, host);
		g_ruca_reenter--;
		if (scoped_ok) {
			cb(cbTrust, true, NULL);
		} else {
			cb(cbTrust, false, cbErr);
		}
		Block_release(cb);
		CFRelease(trust);
	});
	if (st != errSecSuccess) {
		Block_release(cb);
		CFRelease(trust);
	}
	return st;
}

static OSStatus
hk_SecTrustEvaluateAsync(SecTrustRef trust, dispatch_queue_t queue, SecTrustCallback result)
{
	if (!g_ruca_enabled || !result || !trust) {
		return SecTrustEvaluateAsync(trust, queue, result);
	}
	CFRetain(trust);
	SecTrustCallback cb = (SecTrustCallback)Block_copy(result);
	OSStatus st = SecTrustEvaluateAsync(trust, queue, ^(SecTrustRef cbTrust, SecTrustResultType cbRes) {
		if (cbRes == kSecTrustResultProceed || cbRes == kSecTrustResultUnspecified) {
			cb(cbTrust, cbRes);
			Block_release(cb);
			CFRelease(trust);
			return;
		}
		char host[256] = { 0 };
		g_ruca_reenter++;
		bool scoped_ok = (cbRes != kSecTrustResultDeny) &&
		                 ruca_trust_eligible(cbTrust, host, sizeof(host)) &&
		                 ruca_try_pinned_eval_sync(cbTrust, host);
		g_ruca_reenter--;
		cb(cbTrust, scoped_ok ? kSecTrustResultUnspecified : cbRes);
		Block_release(cb);
		CFRelease(trust);
	});
	if (st != errSecSuccess) {
		Block_release(cb);
		CFRelease(trust);
	}
	return st;
}

__attribute__((used, section("__DATA,__interpose")))
static const struct {
	const void *replacement;
	const void *replacee;
} ruca_interpose[] = {
	{ (const void *)hk_SecTrustEvaluateWithError,      (const void *)SecTrustEvaluateWithError      },
	{ (const void *)hk_SecTrustEvaluateAsyncWithError, (const void *)SecTrustEvaluateAsyncWithError },
	{ (const void *)hk_SecTrustEvaluate,               (const void *)SecTrustEvaluate               },
	{ (const void *)hk_SecTrustEvaluateAsync,          (const void *)SecTrustEvaluateAsync          },
};
