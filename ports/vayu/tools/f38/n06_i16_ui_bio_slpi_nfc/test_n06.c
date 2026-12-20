/*
 * test_n06.c -- C11 host unit tests for f38 Track n06 (UI 120 Hz/Metal + Touch ID + SLPI SMMU + NFC).
 *
 * Build & run (with real ARM64 NEON on aarch64):
 *   gcc -std=c11 -Wall -Wextra -Werror -O2 \
 *       -I/tmp/n06_test/k -I/home/vlad/brawl2/f38-work/ctx/i16_k \
 *       -o test_n06 test_n06.c -lm && ./test_n06
 */
#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "vayu_ui_blur_neon.h"
#include "vayu_n06_logic.h"
#include "vayu_gpu_fair.h"
#include "vayu_nfc_ndef.h"

static unsigned g_checks;
static unsigned g_fails;

#define CHECK(cond, msg) do { \
	g_checks++; \
	if (!(cond)) { \
		g_fails++; \
		fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
	} \
} while (0)

static uint64_t
now_ns_mono(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* =========================================================================
 * Track 1 Tests: NEON Separable Gaussian Blur, Downscale/Cache, Shadow Merge,
 *                CABackdropLayer.scale clamp, and vayu_gpu_fair.h
 * ========================================================================= */

static uint64_t g_fake_now = 1000000000ULL;
static uint32_t g_fake_done_fence = 0;

static uint64_t fake_now_fn(void *ctx) { (void)ctx; return g_fake_now; }
static int fake_done_fn(uint32_t fence, void *ctx) { (void)ctx; return (int32_t)(g_fake_done_fence - fence) >= 0; }

static void
test_track1_ui_metal(void)
{
	/* 1a. Kernel weights Q15 sum == 32768 and symmetry */
	for (unsigned r = 1; r <= 16; r++) {
		uint16_t w[VAYU_BLUR_MAX_TAPS];
		unsigned taps = vayu_blur_build_kernel_q15(r, (double)r * 0.5, w, VAYU_BLUR_MAX_TAPS);
		CHECK(taps == 2u * r + 1u, "blur kernel tap count");
		uint32_t sum = 0;
		for (unsigned i = 0; i < taps; i++) sum += w[i];
		CHECK(sum == VAYU_BLUR_Q_SCALE, "blur kernel Q15 exact sum == 32768");
		for (unsigned k = 1; k <= r; k++) {
			CHECK(w[r - k] == w[r + k], "blur kernel symmetric weights");
		}
	}

	/* 1b. Separable NEON Gaussian blur accuracy vs naive 2D reference (<= 1 LSB error) */
	const unsigned w = 96, h = 72;
	const size_t nbytes = (size_t)w * h * 4u;
	uint8_t *src = (uint8_t *)malloc(nbytes);
	uint8_t *sep = (uint8_t *)malloc(nbytes);
	uint8_t *tmp = (uint8_t *)malloc(nbytes);
	uint8_t *ref = (uint8_t *)malloc(nbytes);
	CHECK(src && sep && tmp && ref, "alloc blur test buffers");

	for (unsigned y = 0; y < h; y++) {
		for (unsigned x = 0; x < w; x++) {
			size_t idx = ((size_t)y * w + x) * 4u;
			src[idx + 0] = (uint8_t)((x * 7u + y * 3u) & 0xffu);
			src[idx + 1] = (uint8_t)((((x / 8u) + (y / 8u)) & 1u) ? 235u : 20u);
			src[idx + 2] = (uint8_t)((x * y + 19u) & 0xffu);
			src[idx + 3] = 255u;
		}
	}

	const unsigned radii[] = { 1, 3, 6, 10 };
	for (unsigned ri = 0; ri < sizeof(radii) / sizeof(radii[0]); ri++) {
		unsigned rad = radii[ri];
		CHECK(vayu_blur_gauss_rgba8_sep(src, sep, tmp, w, h, rad, (double)rad * 0.5), "sep blur ok");
		CHECK(vayu_blur_gauss_rgba8_2d_ref(src, ref, w, h, rad, (double)rad * 0.5), "2d ref blur ok");
		unsigned max_err = 0;
		for (size_t i = 0; i < nbytes; i++) {
			unsigned diff = sep[i] > ref[i] ? (unsigned)(sep[i] - ref[i]) : (unsigned)(ref[i] - sep[i]);
			if (diff > max_err) max_err = diff;
		}
		CHECK(max_err <= 1u, "separable NEON blur matches 2D reference within 1 LSB");
	}

	/* 1c. Constant image preservation (zero DC drift) */
	memset(src, 173, nbytes);
	CHECK(vayu_blur_gauss_rgba8_sep(src, sep, tmp, w, h, 8, 4.0), "constant image blur");
	bool const_exact = true;
	for (size_t i = 0; i < nbytes; i++) {
		if (sep[i] != 173u) { const_exact = false; break; }
	}
	CHECK(const_exact, "constant image preserved with zero DC drift");

	/* 1d. Speedup benchmark: NEON separable vs naive 2D at radius 8 (96x72) */
	for (size_t i = 0; i < nbytes; i++) src[i] = (uint8_t)(i * 37u + 11u);
	uint64_t t0 = now_ns_mono();
	for (int it = 0; it < 20; it++) {
		(void)vayu_blur_gauss_rgba8_sep(src, sep, tmp, w, h, 8, 4.0);
	}
	uint64_t dt_sep = (now_ns_mono() - t0) / 20u;
	uint64_t t1 = now_ns_mono();
	(void)vayu_blur_gauss_rgba8_2d_ref(src, ref, w, h, 8, 4.0);
	uint64_t dt_2d = now_ns_mono() - t1;
	double speedup = dt_sep > 0 ? (double)dt_2d / (double)dt_sep : 0.0;
	printf("  [BENCH] Track 1 blur (96x72, R=8, NEON=%d): sep=%llu us vs 2D=%llu us -> %.1fx speedup\n",
	    VAYU_BLUR_HAS_NEON, (unsigned long long)(dt_sep / 1000u),
	    (unsigned long long)(dt_2d / 1000u), speedup);
	CHECK(speedup >= 8.0, "separable NEON blur speedup >= 8x vs naive 2D");

	/* 1e. 2x downscale + bilinear upscale roundtrip on smooth gradient */
	unsigned dw = 0, dh = 0;
	uint8_t *down = (uint8_t *)malloc(((w + 1u) / 2u) * ((h + 1u) / 2u) * 4u);
	uint8_t *up = (uint8_t *)malloc(nbytes);
	CHECK(down && up, "alloc downscale/upscale buffers");
	for (unsigned y = 0; y < h; y++) {
		for (unsigned x = 0; x < w; x++) {
			size_t idx = ((size_t)y * w + x) * 4u;
			src[idx + 0] = (uint8_t)(x * 2u);
			src[idx + 1] = (uint8_t)(y * 3u);
			src[idx + 2] = 128u;
			src[idx + 3] = 255u;
		}
	}
	vayu_blur_downscale2x_rgba8(src, w, h, down, &dw, &dh);
	CHECK(dw == 48u && dh == 36u, "downscale2x dimensions");
	vayu_blur_upscale_bilinear_rgba8(down, dw, dh, up, w, h);
	CHECK(up[((size_t)(h / 2) * w + (w / 2)) * 4u + 2] == 128u, "downscale+upscale preserves constant channel");
	CHECK(up[((size_t)(h / 2) * w + (w / 2)) * 4u + 3] == 255u, "downscale+upscale preserves alpha");
	free(down);
	free(up);

	/* 1f. 8-slot LRU backdrop cache: hit, seed invalidation, eviction */
	struct vayu_backdrop_cache bcache;
	vayu_backdrop_cache_init(&bcache);
	struct vayu_backdrop_cache_key k1 = { 101, 1, 270, 600, 2048, 0 };
	CHECK(vayu_backdrop_cache_lookup(&bcache, &k1) == NULL, "backdrop cache initial miss");
	CHECK(vayu_backdrop_cache_store(&bcache, &k1, sep, 64, 0xaaa1), "backdrop cache store k1");
	const struct vayu_backdrop_cache_slot *hit = vayu_backdrop_cache_lookup(&bcache, &k1);
	CHECK(hit != NULL && hit->payload_tag == 0xaaa1 && memcmp(hit->pixels, sep, 64) == 0, "backdrop cache hit k1");
	struct vayu_backdrop_cache_key k1_new_seed = { 101, 2, 270, 600, 2048, 0 };
	CHECK(vayu_backdrop_cache_lookup(&bcache, &k1_new_seed) == NULL, "backdrop cache misses on new IOSurface seed");
	CHECK(vayu_backdrop_cache_store(&bcache, &k1_new_seed, ref, 64, 0xaaa2), "backdrop cache update on new seed");
	CHECK(bcache.evictions == 0, "in-place seed update does not evict another slot");
	for (uint32_t sid = 200; sid < 210; sid++) {
		struct vayu_backdrop_cache_key ks = { sid, 1, 270, 600, 2048, 0 };
		CHECK(vayu_backdrop_cache_store(&bcache, &ks, sep, 32, sid), "fill & evict LRU cache");
	}
	CHECK(bcache.evictions >= 2, "LRU cache evicts oldest slots cleanly");
	vayu_backdrop_cache_destroy(&bcache);

	/* 1g. NEON shadow diff-merge bit-exact vs scalar across unaligned lengths */
	const size_t lens[] = { 1, 7, 15, 16, 17, 31, 32, 33, 1027, 4099 };
	for (unsigned li = 0; li < sizeof(lens) / sizeof(lens[0]); li++) {
		size_t n = lens[li];
		uint8_t *base = (uint8_t *)malloc(n);
		uint8_t *nowb = (uint8_t *)malloc(n);
		uint8_t *dst_neon = (uint8_t *)malloc(n);
		uint8_t *dst_ref = (uint8_t *)malloc(n);
		for (size_t i = 0; i < n; i++) {
			base[i] = (uint8_t)(i * 13u + 5u);
			nowb[i] = ((i % 19u) == 0u) ? (uint8_t)(base[i] ^ 0x5au) : base[i];
			dst_neon[i] = dst_ref[i] = (uint8_t)(i * 7u + 3u);
		}
		vayu_shadow_merge_bytes(dst_neon, nowb, base, n);
		for (size_t i = 0; i < n; i++) {
			if (nowb[i] != base[i]) dst_ref[i] = nowb[i];
		}
		CHECK(memcmp(dst_neon, dst_ref, n) == 0, "NEON shadow diff-merge matches scalar bit-for-bit");
		free(base); free(nowb); free(dst_neon); free(dst_ref);
	}

	/* 1h. CABackdropLayer.scale clamp policy */
	CHECK(fabs(vayu_backdrop_clamp_scale(1.0, 25) - 0.25) < 1e-9, "backdrop scale 1.0 -> 0.25");
	CHECK(fabs(vayu_backdrop_clamp_scale(0.5, 25) - 0.25) < 1e-9, "backdrop scale 0.5 -> 0.25");
	CHECK(fabs(vayu_backdrop_clamp_scale(0.15, 25) - 0.15) < 1e-9, "backdrop scale 0.15 untouched");
	CHECK(fabs(vayu_backdrop_clamp_scale(0.0, 25) - 0.0) < 1e-9, "backdrop scale 0.0 untouched");
	CHECK(fabs(vayu_backdrop_clamp_scale(1.0, 0) - 1.0) < 1e-9, "backdrop clamp off preserves 1.0");

	/* 1i. vayu_gpu_fair.h: compositor exemption, fair_ms=30 pacing, guarded sel_flush */
	vayu_gpu_fair fair;
	vayu_gpu_fair_client comp, widget;
	vayu_gpu_fair_flush fl;
	uint32_t wf = 0;
	vayu_gpu_fair_init(&fair, 30, 0, fake_now_fn, fake_done_fn, NULL);
	vayu_gpu_fair_client_init(&comp, "backboardd");
	vayu_gpu_fair_client_init(&widget, "ChronoWidget");
	CHECK(comp.yields == 0 && widget.yields == 1, "gpu_fair compositor exempt, widget yields");
	g_fake_done_fence = 10;
	vayu_gpu_fair_submitted(&fair, &comp, 11, 100);
	vayu_gpu_fair_submitted(&fair, &widget, 12, 100);
	CHECK(vayu_gpu_fair_wait_ms(&fair, &comp, &wf) == 0, "backboardd never waits");
	CHECK(vayu_gpu_fair_wait_ms(&fair, &widget, &wf) == 30 && wf == 12, "widget waits up to 30ms for fence 12");
	g_fake_done_fence = 12;
	CHECK(vayu_gpu_fair_wait_ms(&fair, &widget, &wf) == 0, "widget does not wait once fence done");

	/* Guarded sel_flush: off when sel_flush < 2, never skips cmdbuf or CPU-mapped or moved seed */
	vayu_gpu_fair_flush_reset(&fl);
	CHECK(vayu_gpu_fair_skip_flush_guarded(&fair, &fl, 0, 0, 0, 1, NULL, 1, 4096) == 0, "guarded flush off when sel_flush=0");
	fair.sel_flush = 2;
	uint32_t last_seed = 0;
	/* First import pushes; second read-only unchanged surface skips; seed move forces push; cmdbuf forces push */
	CHECK(vayu_gpu_fair_skip_flush_guarded(&fair, &fl, 0, 1, 0, 5, &last_seed, 1, 65536) == 0, "guarded flush: first seed pushes");
	CHECK(vayu_gpu_fair_skip_flush_guarded(&fair, &fl, 0, 1, 0, 5, &last_seed, 1, 65536) == 1, "guarded flush: unchanged RO surface skips");
	CHECK(vayu_gpu_fair_skip_flush_guarded(&fair, &fl, 0, 1, 0, 6, &last_seed, 1, 65536) == 0, "guarded flush: moved seed pushes");
	CHECK(vayu_gpu_fair_skip_flush_guarded(&fair, &fl, 1, 0, 0, 6, &last_seed, 1, 4096) == 0, "guarded flush: cmdbuf NEVER skips");
	CHECK(vayu_gpu_fair_skip_flush_guarded(&fair, &fl, 0, 1, 1, 6, &last_seed, 1, 65536) == 0, "guarded flush: cpu_mapped NEVER skips");

	free(src); free(sep); free(tmp); free(ref);
}

/* =========================================================================
 * Track 2 Tests: Touch ID Long-Sleep & Unlock State Machine
 * ========================================================================= */

static void
test_track2_touchid(void)
{
	/* 2a. Goodix TA error classification */
	CHECK(vayu_bio_classify_ta_rc(0, 1, 2, 0, 6) == VAYU_BIO_ACTION_MATCH, "TA rc=0 fid=1 -> MATCH");
	CHECK(vayu_bio_classify_ta_rc(1064, 0, 2, 0, 6) == VAYU_BIO_ACTION_MISMATCH, "TA 1064 -> real MISMATCH");
	for (int32_t rc = 1094; rc <= 1099; rc++) {
		CHECK(vayu_bio_classify_ta_rc(rc, 0, 2, 0, 6) == VAYU_BIO_ACTION_RETRY_INT, "TA 1094..1099 -> internal retry under qual_retry=2");
	}
	CHECK(vayu_bio_classify_ta_rc(1095, 0, 2, 6, 6) == VAYU_BIO_ACTION_FAULT, "TA 1095 past cap -> fault (-EAGAIN in kernel, never -ENOENT)");

	/* 2b. Sleep-aware GPIO 120 poll interval */
	CHECK(vayu_bio_irq_poll_us(true, false, 2000) == 2000u, "sleep_fix=0 keeps 2000 us");
	CHECK(vayu_bio_irq_poll_us(true, true, 2000) == 15000u, "sleep_fix=1 screen-off -> 15000 us");
	CHECK(vayu_bio_irq_poll_us(false, true, 2000) == 2000u, "sleep_fix=1 screen-on -> 2000 us");

	/* 2c. Cancel generation race prevention */
	uint32_t cancel_gen = 5;
	uint32_t auth1_start = cancel_gen;
	cancel_gen++; /* old screen-off cancel fires -> aborts auth1 */
	CHECK(vayu_bio_cancel_triggered(auth1_start, cancel_gen), "cancel aborts active auth1");
	uint32_t auth2_start = cancel_gen; /* new auth2 starts after cancel */
	CHECK(!vayu_bio_cancel_triggered(auth2_start, cancel_gen), "stale cancel does NOT abort new auth2");

	/* 2d. vayu_biod silent wake retry vs real mismatch */
	CHECK(vayu_biod_should_retry_silently(-5, true, 0, 4), "EIO retries silently under sleep_fix");
	CHECK(vayu_biod_should_retry_silently(-16, true, 3, 4), "EBUSY retries silently up to cap");
	CHECK(!vayu_biod_should_retry_silently(-16, true, 4, 4), "EBUSY stops silent retry at cap");
	CHECK(!vayu_biod_should_retry_silently(-2, true, 0, 4), "ENOENT (real mismatch) NEVER silently swallowed");
	CHECK(!vayu_biod_should_retry_silently(-5, false, 0, 4), "sleep_fix=0 disables silent retry");

	/* 2e. MiniAppleKeyStore BFU + gAKSNotifyState invariants across long sleep */
	struct vayu_aks_f38_state aks;
	vayu_aks_f38_boot(&aks, true, true, true);
	CHECK(aks.locked && aks.unlocked_once && aks.notify_state_set, "BFU boot sets unlockedOnce + gAKSNotifyState");
	vayu_aks_f38_lock(&aks);
	CHECK(aks.locked && aks.unlocked_once && aks.notify_state_set, "lock/sleep preserves unlockedOnce + gAKSNotifyState");
	CHECK(vayu_aks_f38_bio_unlock(&aks) && !aks.locked && aks.notify_state_set, "bio unlock succeeds after sleep");

	/* Without BFU, first bio_unlock or passcode unlock must also sync gAKSNotifyState */
	vayu_aks_f38_boot(&aks, true, true, false);
	CHECK(aks.locked && !aks.unlocked_once && !aks.notify_state_set, "strict boot starts not unlockedOnce");
	CHECK(vayu_aks_f38_bio_unlock(&aks) && aks.unlocked_once && aks.notify_state_set, "bio unlock syncs gAKSNotifyState=true");
	vayu_aks_f38_lock(&aks);
	aks.blocked_sec = 60;
	CHECK(!vayu_aks_f38_bio_unlock(&aks) && aks.locked, "lockout delay still blocks bio unlock");
}

/* =========================================================================
 * Track 3 Tests: SLPI Apps SMMU (0x15000000) Non-Conflict Allocation
 * ========================================================================= */

static void
test_track3_slpi_smmu(void)
{
	/* 3a. Disjoint SID verification across all Apps SMMU clients */
	CHECK(!vayu_smmu_sid_overlaps(0x5a0, 0x3, 0x640, 0x1), "SLPI 0x5a0/3 disjoint from Wi-Fi 0x640/1");
	CHECK(!vayu_smmu_sid_overlaps(0x5a0, 0x3, 0x840, 0x620), "SLPI 0x5a0/3 disjoint from Camera 0x840/620");
	CHECK(!vayu_smmu_sid_overlaps(0x5a0, 0x3, 0x520, 0x0), "SLPI 0x5a0/3 disjoint from IPA 0x520");
	CHECK(!vayu_smmu_sid_overlaps(0x5a0, 0x3, 0x521, 0x0), "SLPI 0x5a0/3 disjoint from IPA 0x521");
	CHECK(!vayu_smmu_sid_overlaps(0x5a0, 0x3, 0x522, 0x0), "SLPI 0x5a0/3 disjoint from IPA 0x522");
	CHECK(!vayu_smmu_sid_overlaps(0x5a0, 0x3, 0x1820, 0x0), "SLPI 0x5a0/3 disjoint from Audio 0x1820");
	CHECK(vayu_smmu_sid_overlaps(0x5a0, 0x3, 0x5a1, 0x0), "SLPI 0x5a0/3 covers 0x5a1");
	CHECK(vayu_smmu_sid_overlaps(0x5a0, 0x3, 0x5a3, 0x0), "SLPI 0x5a0/3 covers 0x5a3");
	CHECK(vayu_smmu_sid_needs_anoc2_tbu(0x5a1), "SLPI 0x5a1 is inside ANOC2 TBU range 0x400..0x7ff");
	CHECK(vayu_smmu_sid_needs_anoc2_tbu(0x640), "Wi-Fi 0x640 is inside ANOC2 TBU range 0x400..0x7ff");
	CHECK(!vayu_smmu_sid_needs_anoc2_tbu(0x840), "Camera 0x840 is outside ANOC2 TBU range");

	/* 3b. Exact-SID fallback safety */
	CHECK(vayu_smmu_frpc_exact_sid(0x5a0, 1) == 0x5a1, "frpc_cb=1 -> exact SID 0x5a1");
	CHECK(vayu_smmu_frpc_exact_sid(0x5a0, 2) == 0x5a2, "frpc_cb=2 -> exact SID 0x5a2");
	CHECK(vayu_smmu_frpc_exact_sid(0x5a0, 0) == 0x5a1, "frpc_cb=0 safely falls back to 0x5a1 (never 0x5a0)");

	/* 3c. Full multi-subsystem Apps SMMU allocation simulation */
	struct vayu_smmu_sim smmu;
	memset(&smmu, 0, sizeof(smmu));
	smmu.matches = 64;
	smmu.contexts = 64;
	/* Pre-populate SMR 0 as a BYPASS entry (type=1, cb field=0) to prove TRANSLATE-only CB marking */
	smmu.smr[0] = (1u << 31) | 0x0100u;
	smmu.s2cr[0] = (1u << 16) | 0u; /* BYPASS */

	uint32_t smr_wifi = 99, cb_wifi = 99;
	uint32_t smr_cam = 99, cb_cam = 99;
	uint32_t smr_ipa0 = 99, cb_ipa0 = 99;
	uint32_t smr_slpi = 99, cb_slpi = 99;
	CHECK(vayu_smmu_sim_alloc(&smmu, 0x640, 0x1, 0x80100000ULL, &smr_wifi, &cb_wifi), "alloc Wi-Fi SMR/CB");
	CHECK(vayu_smmu_sim_alloc(&smmu, 0x840, 0x620, 0x80200000ULL, &smr_cam, &cb_cam), "alloc Camera SMR/CB");
	CHECK(vayu_smmu_sim_alloc(&smmu, 0x520, 0x0, 0x80300000ULL, &smr_ipa0, &cb_ipa0), "alloc IPA SMR/CB");
	CHECK(vayu_smmu_sim_alloc(&smmu, 0x5a0, 0x3, 0x80400000ULL, &smr_slpi, &cb_slpi), "alloc SLPI FastRPC SMR/CB");

	/* Prove all 4 SMRs and all 4 CBs are distinct and CB 0 was NOT falsely skipped by bypass SMR 0 */
	CHECK(cb_wifi == 0, "BYPASS SMR does not burn CB 0");
	CHECK(smr_slpi != smr_wifi && smr_slpi != smr_cam && smr_slpi != smr_ipa0, "SLPI SMR unique");
	CHECK(cb_slpi != cb_wifi && cb_slpi != cb_cam && cb_slpi != cb_ipa0, "SLPI CB unique");

	/* Duplicate allocation of overlapping SLPI SID must be rejected cleanly */
	CHECK(!vayu_smmu_sim_alloc(&smmu, 0x5a1, 0x0, 0x80500000ULL, NULL, NULL), "duplicate SLPI 0x5a1 rejected");

	/* Invalid / unaligned TTBR0 PA must be rejected */
	CHECK(!vayu_smmu_sim_alloc(&smmu, 0x700, 0x0, 0x80500001ULL, NULL, NULL), "unaligned TTBR0 PA rejected");
	CHECK(!vayu_smmu_ttbr0_valid(0x80400000ULL, cb_slpi, 0x80400000ULL), "missing ASID in high 32 bits fails readback");
	CHECK(vayu_smmu_ttbr0_valid(0x80400000ULL, cb_slpi, 0x80400000ULL | ((uint64_t)cb_slpi << 48)), "full 64-bit TTBR0 readback passes");
}

/* =========================================================================
 * Track 4 Tests: NFC CoreNFC, RF Discovery Guard, Routing Cache, NDEF, Transit HCE
 * ========================================================================= */

static void
test_track4_nfc(void)
{
	/* 4a. RF Discovery state tracker & anti-hang pre-deactivation */
	struct vayu_nfc_rf_tracker rf;
	vayu_nfc_rf_init(&rf);
	CHECK(rf.state == VNFC_RF_IDLE && !vayu_nfc_rf_needs_fast_irq(&rf), "RF starts IDLE");

	const uint8_t disc_poll[6] = { 0x21, 0x03, 0x03, 0x01, 0x00, 0x01 }; /* Poll-A only */
	CHECK(!vayu_nfc_rf_on_tx(&rf, disc_poll, sizeof(disc_poll)), "first RF_DISCOVER needs no pre-deact");
	CHECK(rf.state == VNFC_RF_DISCOVERY && !vayu_nfc_rf_needs_fast_irq(&rf), "Poll-only discovery can idle-poll");

	/* Duplicate RF_DISCOVER while already in DISCOVERY must trigger pre-deactivate! */
	const uint8_t disc_listen[8] = { 0x21, 0x03, 0x05, 0x02, 0x00, 0x01, 0x80, 0x01 }; /* Poll-A + Listen-A */
	CHECK(vayu_nfc_rf_on_tx(&rf, disc_listen, sizeof(disc_listen)), "duplicate RF_DISCOVER triggers pre-deactivate");
	CHECK(rf.predeact_count == 1 && rf.listen_configured && vayu_nfc_rf_needs_fast_irq(&rf), "Listen-A discovery keeps fast IRQ");

	/* RF_INTF_ACTIVATED_NTF (61 05) in Listen-A */
	const uint8_t act_listen[10] = { 0x61, 0x05, 0x07, 0x01, 0x02, 0x04, 0x80, 0xff, 0x01, 0x00 };
	vayu_nfc_rf_on_rx(&rf, act_listen, sizeof(act_listen));
	CHECK(rf.state == VNFC_RF_LISTEN_ACTIVE && vayu_nfc_rf_needs_fast_irq(&rf), "Listen-A active keeps fast IRQ");

	/* Disconnect while active must trigger 21 06 01 00 RF_DEACTIVATE(IDLE) */
	CHECK(vayu_nfc_rf_on_disconnect(&rf), "disconnect while active emits RF_DEACTIVATE(IDLE)");
	CHECK(rf.state == VNFC_RF_IDLE && !vayu_nfc_rf_needs_fast_irq(&rf), "disconnect returns RF to IDLE");
	CHECK(!vayu_nfc_rf_on_disconnect(&rf), "disconnect while IDLE emits nothing");

	/* 4b. Multi-segment RF_SET_LISTEN_MODE_ROUTING (21 01) cache -> 61 02 readback */
	struct vayu_nfc_rt_cache rtc;
	vayu_nfc_rt_reset(&rtc);
	const uint8_t seg1[7] = { 0x01, 0x01, 0x00, 0x03, 0x00, 0x01, 0x00 }; /* more=1, 1 entry (5 B) */
	const uint8_t seg2[7] = { 0x00, 0x01, 0x01, 0x03, 0x00, 0x01, 0x04 }; /* more=0, 1 entry (5 B) */
	CHECK(vayu_nfc_rt_ingest(&rtc, seg1, sizeof(seg1)) && !rtc.valid, "segment 1 buffered");
	CHECK(vayu_nfc_rt_ingest(&rtc, seg2, sizeof(seg2)) && rtc.valid, "segment 2 completes table");
	uint8_t ntf[64];
	unsigned ntf_len = vayu_nfc_rt_build_ntf(&rtc, ntf, sizeof(ntf));
	CHECK(ntf_len == 15u && ntf[0] == 0x61 && ntf[1] == 0x02 && ntf[2] == 12u && ntf[3] == 0x00 && ntf[4] == 2u,
	    "61 02 merges both segments with count=2");

	/* 4c. Shared vayu_nfc_ndef.h decoders: 61 03 (valid), 61 04 (refused), NCI 2.0 CORE_RESET_NTF */
	const uint8_t disc_ntf_6103[] = { 0x61, 0x03, 0x07, 0x01, 0x02, 0x00, 0x02, 0x44, 0x00, 0x00 };
	const uint8_t bad_6104[]      = { 0x61, 0x04, 0x07, 0x01, 0x02, 0x00, 0x02, 0x44, 0x00, 0x00 };
	struct vndef_discover disc;
	CHECK(vndef_parse_rf_discover_ntf(disc_ntf_6103, (unsigned)sizeof(disc_ntf_6103), &disc) == 1 && disc.rf_disc_id == 1,
	    "vayu_nfc_ndef parses 61 03 RF_DISCOVER_NTF");
	CHECK(vndef_parse_rf_discover_ntf(bad_6104, (unsigned)sizeof(bad_6104), &disc) == 0,
	    "vayu_nfc_ndef refuses invalid 61 04");

	/* NCI 2.0 CORE_RESET_NTF: [60 00 0a][status 00][trig 02][cfg 01][ver 20][mfr 04][len 04][4 B info] */
	const uint8_t reset_nci2[] = { 0x60, 0x00, 0x0a, 0x00, 0x02, 0x01, 0x20, 0x04, 0x04, 0x01, 0x02, 0x03, 0x04 };
	struct vndef_core_reset cr;
	CHECK(vndef_parse_core_reset_ntf(reset_nci2, (unsigned)sizeof(reset_nci2), VNDEF_LAYOUT_NCI2, &cr) == 1 &&
	    cr.version == 0x20 && cr.manufacturer == 0x04 && cr.info_length == 4,
	    "vayu_nfc_ndef parses NCI 2.0 CORE_RESET_NTF accurately");

	/* 4d. HCE Transit ISO-DEP SELECT + READ BINARY */
	struct vayu_nfc_transit_state tr;
	memset(&tr, 0, sizeof(tr));
	uint8_t apdu_rsp[64];
	unsigned apdu_rlen = 0;
	const uint8_t sel_troika[] = { 0x00, 0xa4, 0x04, 0x00, 0x07, 0xf0, 0x54, 0x52, 0x4f, 0x49, 0x4b, 0x41, 0x00 };
	const uint8_t read_bin[]   = { 0x00, 0xb0, 0x00, 0x00, 0x10 };
	CHECK(vayu_nfc_transit_apdu(&tr, read_bin, sizeof(read_bin), apdu_rsp, sizeof(apdu_rsp), &apdu_rlen) == VNFC_SW_CONDITIONS,
	    "READ BINARY before SELECT returns 6985");
	CHECK(vayu_nfc_transit_apdu(&tr, sel_troika, sizeof(sel_troika), apdu_rsp, sizeof(apdu_rsp), &apdu_rlen) == VNFC_SW_OK &&
	    apdu_rlen == 14u && tr.selected_aid == 2u, "SELECT Troika AID returns FCI + 9000");
	CHECK(vayu_nfc_transit_apdu(&tr, read_bin, sizeof(read_bin), apdu_rsp, sizeof(apdu_rsp), &apdu_rlen) == VNFC_SW_OK &&
	    apdu_rlen == 16u && memcmp(apdu_rsp, "HKTR", 4) == 0, "READ BINARY returns 16-byte transit record + 9000");
}

int
main(void)
{
	printf("n06 f38 unit tests (UI 120Hz/Metal + Touch ID + SLPI SMMU + NFC)\n");
	test_track1_ui_metal();
	test_track2_touchid();
	test_track3_slpi_smmu();
	test_track4_nfc();
	printf("RESULT: %u checks, %u failures\n", g_checks, g_fails);
	return g_fails == 0 ? 0 : 1;
}
