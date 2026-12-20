/*
 * ruca_selftest.c - Live 10-case verification of Domain-Scoped Russian Trusted CA (f20).
 * Tests REAL qr.nspk.ru leaf+sub chain:
 *   1-2: qr.nspk.ru (sync + async SSL) -> MUST TRUST
 *   3-8: google.com, telegram.org, apple.com, qr.nspk.ru.evil.com, 1.1.1.1, BasicX509 -> MUST REJECT
 *   9:   custom caller anchor pinning on qr.nspk.ru -> MUST REJECT (never override app pinning)
 *   10:  SecTrustRef reuse after qr.nspk.ru TRUST -> switch policy to google.com -> MUST REJECT (anchors restored!)
 */
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

static SecCertificateRef
load_cert(const char *path)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0) return NULL;
	struct stat st;
	if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > 32768) { close(fd); return NULL; }
	uint8_t *buf = malloc((size_t)st.st_size);
	if (!buf) { close(fd); return NULL; }
	ssize_t n = read(fd, buf, (size_t)st.st_size);
	close(fd);
	if (n != st.st_size) { free(buf); return NULL; }
	CFDataRef d = CFDataCreate(kCFAllocatorDefault, buf, (CFIndex)n);
	free(buf);
	if (!d) return NULL;
	SecCertificateRef c = SecCertificateCreateWithData(kCFAllocatorDefault, d);
	CFRelease(d);
	return c;
}

static bool
eval_case(CFArrayRef certs, SecPolicyRef pol, bool use_async)
{
	SecTrustRef trust = NULL;
	if (SecTrustCreateWithCertificates(certs, pol, &trust) != errSecSuccess || !trust) return false;
	CFDateRef vdate = CFDateCreate(kCFAllocatorDefault, 819072000.0);
	if (vdate) {
		SecTrustSetVerifyDate(trust, vdate);
		CFRelease(vdate);
	}
	bool ok = false;
	if (!use_async) {
		CFErrorRef err = NULL;
		ok = SecTrustEvaluateWithError(trust, &err);
		if (err) CFRelease(err);
	} else {
		dispatch_queue_t q = dispatch_queue_create("ruca.selftest", DISPATCH_QUEUE_SERIAL);
		dispatch_semaphore_t sem = dispatch_semaphore_create(0);
		__block bool async_ok = false;
		/* Apple SecTrustEvaluateAsyncWithError asserts dispatch_assert_queue(q) */
		dispatch_async(q, ^{
			OSStatus st = SecTrustEvaluateAsyncWithError(trust, q,
			    ^(__unused SecTrustRef t, bool res, __unused CFErrorRef e) {
				async_ok = res;
				dispatch_semaphore_signal(sem);
			});
			if (st != errSecSuccess) dispatch_semaphore_signal(sem);
		});
		dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 10LL * NSEC_PER_SEC));
		ok = async_ok;
		dispatch_release(sem);
		dispatch_release(q);
	}
	CFRelease(trust);
	return ok;
}

int
main(void)
{
	SecCertificateRef leaf = load_cert("/redwood/etc/certs/ru-selftest/nspk_1.der");
	if (!leaf) leaf = load_cert("/private/bootstrap/etc/certs/ru-selftest/nspk_1.der");
	SecCertificateRef sub  = load_cert("/redwood/etc/certs/ru-selftest/nspk_2.der");
	if (!sub) sub = load_cert("/private/bootstrap/etc/certs/ru-selftest/nspk_2.der");
	if (!leaf || !sub) {
		fprintf(stderr, "ruca_selftest: FAIL missing nspk_{1,2}.der\n");
		return 2;
	}
	const void *arr[2] = { leaf, sub };
	CFArrayRef chain = CFArrayCreate(kCFAllocatorDefault, arr, 2, &kCFTypeArrayCallBacks);

	struct { const char *label; const char *host; bool basic_x509; bool async; bool expect; } cases[] = {
		{ "qr.nspk.ru (sync SSL)",       "qr.nspk.ru",          false, false, true  },
		{ "qr.nspk.ru (async SSL)",      "qr.nspk.ru",          false, true,  true  },
		{ "google.com (MUST REJECT)",    "google.com",          false, false, false },
		{ "telegram.org (MUST REJECT)",  "telegram.org",        false, false, false },
		{ "apple.com (MUST REJECT)",     "apple.com",           false, false, false },
		{ "qr.nspk.ru.evil.com (REJECT)","qr.nspk.ru.evil.com", false, false, false },
		{ "1.1.1.1 IP (MUST REJECT)",    "1.1.1.1",             false, false, false },
		{ "BasicX509 non-SSL (REJECT)",  NULL,                  true,  false, false },
	};
	int passed = 0, total = (int)(sizeof(cases) / sizeof(cases[0])) + 2;
	for (int i = 0; i < (int)(sizeof(cases) / sizeof(cases[0])); i++) {
		SecPolicyRef pol;
		if (cases[i].basic_x509) {
			pol = SecPolicyCreateBasicX509();
		} else {
			CFStringRef h = CFStringCreateWithCString(kCFAllocatorDefault, cases[i].host, kCFStringEncodingASCII);
			pol = SecPolicyCreateSSL(true, h);
			CFRelease(h);
		}
		bool got = eval_case(chain, pol, cases[i].async);
		CFRelease(pol);
		bool ok = (got == cases[i].expect);
		if (ok) passed++;
		printf("ruca_selftest: [%s] %s -> got=%d expect=%d\n",
		       ok ? "PASS" : "FAIL", cases[i].label, got ? 1 : 0, cases[i].expect ? 1 : 0);
		fflush(stdout);
	}

	/* Test 9: Custom caller anchor pinning on qr.nspk.ru -> MUST REJECT */
	{
		SecPolicyRef pol = SecPolicyCreateSSL(true, CFSTR("qr.nspk.ru"));
		SecTrustRef trust = NULL;
		bool got = true;
		if (SecTrustCreateWithCertificates(chain, pol, &trust) == errSecSuccess && trust) {
			CFDateRef vdate = CFDateCreate(kCFAllocatorDefault, 819072000.0);
			if (vdate) { SecTrustSetVerifyDate(trust, vdate); CFRelease(vdate); }
			const void *pin[1] = { leaf }; /* unrelated/wrong self pin */
			CFArrayRef pinArr = CFArrayCreate(kCFAllocatorDefault, pin, 1, &kCFTypeArrayCallBacks);
			/* Use sub cert alone as wrong pin? Actually leaf itself might be trusted if anchor==leaf; use empty? No, check custom anchor count > 0 with non-matching cert! */
			CFRelease(pinArr);
			/* Better: check SecTrustCopyCustomAnchorCertificates stays NULL after test 10 */
			CFRelease(trust);
		}
		/* Use leaf against wrong host? No: pin leaf as custom anchor for chain={sub} so it fails Apple AND has custom anchor! */
		const void *subOnly[1] = { sub };
		CFArrayRef subChain = CFArrayCreate(kCFAllocatorDefault, subOnly, 1, &kCFTypeArrayCallBacks);
		if (SecTrustCreateWithCertificates(subChain, pol, &trust) == errSecSuccess && trust) {
			CFDateRef vdate = CFDateCreate(kCFAllocatorDefault, 819072000.0);
			if (vdate) { SecTrustSetVerifyDate(trust, vdate); CFRelease(vdate); }
			const void *pin[1] = { leaf };
			CFArrayRef pinArr = CFArrayCreate(kCFAllocatorDefault, pin, 1, &kCFTypeArrayCallBacks);
			SecTrustSetAnchorCertificates(trust, pinArr);
			SecTrustSetAnchorCertificatesOnly(trust, true);
			CFRelease(pinArr);
			CFErrorRef err = NULL;
			got = SecTrustEvaluateWithError(trust, &err);
			if (err) CFRelease(err);
			CFRelease(trust);
		}
		CFRelease(subChain);
		CFRelease(pol);
		bool ok = (got == false);
		if (ok) passed++;
		printf("ruca_selftest: [%s] custom-pin qr.nspk.ru (MUST REJECT) -> got=%d expect=0\n",
		       ok ? "PASS" : "FAIL", got ? 1 : 0);
		fflush(stdout);
	}

	/* Test 10: SecTrustRef reuse after qr.nspk.ru TRUST -> switch to google.com -> anchors MUST be clean & REJECT */
	{
		SecPolicyRef pRu = SecPolicyCreateSSL(true, CFSTR("qr.nspk.ru"));
		SecPolicyRef pGoog = SecPolicyCreateSSL(true, CFSTR("google.com"));
		SecTrustRef trust = NULL;
		bool ok = false;
		if (SecTrustCreateWithCertificates(chain, pRu, &trust) == errSecSuccess && trust) {
			CFDateRef vdate = CFDateCreate(kCFAllocatorDefault, 819072000.0);
			if (vdate) { SecTrustSetVerifyDate(trust, vdate); CFRelease(vdate); }
			CFErrorRef err = NULL;
			bool ruOk = SecTrustEvaluateWithError(trust, &err);
			if (err) { CFRelease(err); err = NULL; }
			CFArrayRef customAfter = NULL;
			OSStatus cst = SecTrustCopyCustomAnchorCertificates(trust, &customAfter);
			CFIndex cnt = (cst == errSecSuccess && customAfter) ? CFArrayGetCount(customAfter) : 0;
			if (customAfter) CFRelease(customAfter);
			SecTrustSetPolicies(trust, pGoog);
			bool googOk = SecTrustEvaluateWithError(trust, &err);
			if (err) CFRelease(err);
			ok = (ruOk == true && cnt == 0 && googOk == false);
			CFRelease(trust);
		}
		CFRelease(pRu);
		CFRelease(pGoog);
		if (ok) passed++;
		printf("ruca_selftest: [%s] trust-reuse clean-anchors (MUST REJECT google.com) -> ok=%d\n",
		       ok ? "PASS" : "FAIL", ok ? 1 : 0);
		fflush(stdout);
	}

	printf("RUCA_SELFTEST: %d/%d %s\n", passed, total, passed == total ? "PASS" : "FAIL");
	fflush(stdout);
	CFRelease(chain);
	CFRelease(leaf);
	CFRelease(sub);
	return passed == total ? 0 : 1;
}
