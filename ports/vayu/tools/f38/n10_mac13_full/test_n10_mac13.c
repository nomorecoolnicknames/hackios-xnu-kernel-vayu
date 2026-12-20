/*
 * test_n10_mac13.c -- C11 host unit tests for macOS 13.4 HakiOS (f38, vayu SM8150).
 *
 * Build & run:
 *   gcc -std=c11 -Wall -Wextra -Werror -O2 \
 *       -I/home/vlad/brawl2/f38-work/ctx/i16_f31_f37 \
 *       -o test_n10_mac13 test_n10_mac13.c
 *   ./test_n10_mac13
 */
#define _POSIX_C_SOURCE 200809L

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "vayu_mac_f38_logic.h"
#include "vayu_bt_adv_bridge.h"
#include "vayu_metal_neon_blur.h"
#include "vayu_gpu_fair.h"
#include "vayu_mac_cmio_bridge.c"

static unsigned long g_checks;
static unsigned long g_fails;

#define CHECK(expr) do { \
	g_checks++; \
	if (!(expr)) { \
		g_fails++; \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
	} \
} while (0)

static uint64_t
mono_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* ---- 1. Umbrella & boot-arg safety tests ------------------------------------------------------- */
static void
test_bootargs_and_safety(void)
{
	vayu_mac_f38_cfg cfg;

	/* Default (no flags): everything opt-in MUST be 0 */
	vayu_mac_f38_resolve("debug=0x8 macos_gpu=1", &cfg);
	CHECK(cfg.umbrella == 0);
	CHECK(cfg.usb_stable == 0);
	CHECK(cfg.usb_idle_ms == 5);
	CHECK(cfg.usb_unplugged_ms == 0);
	CHECK(cfg.l3_low == 0);
	CHECK(cfg.l3_hyst == 0);
	CHECK(cfg.ddr_off_vote == 0);
	CHECK(cfg.glink_idle_ms == 0);
	CHECK(cfg.touch_boost_fix == 0);
	CHECK(cfg.chg_enable == 0);
	CHECK(cfg.chg_sdp_cap == 0);
	CHECK(cfg.wifi_roam_fix == 0);
	CHECK(cfg.wifi_reconn == 0);
	CHECK(cfg.wifi_ps == 0);
	CHECK(cfg.wifi_awdl == 0);
	CHECK(cfg.bt_adv_bridge == 0);
	CHECK(cfg.gpu_fair_ms == 0);
	CHECK(cfg.gpu_sel_flush == 0);
	CHECK(cfg.metal_neon_blur == 0);
	CHECK(cfg.fps_fix2 == 0);
	CHECK(cfg.cam_idle_fix == 0);
	CHECK(cfg.mac_cmio == 0);

	/* Umbrella vayu_mac_f38=1: arms safe defaults, NEVER enables PMIC writes (vayu_chg_enable) */
	vayu_mac_f38_resolve("vayu_mac_f38=1 cpu_suspend=2", &cfg);
	CHECK(cfg.umbrella == 1);
	CHECK(cfg.usb_stable == 1);
	CHECK(cfg.usb_idle_ms == 5);
	CHECK(cfg.usb_unplugged_ms == 200);
	CHECK(cfg.cpu_suspend == 2);
	CHECK(cfg.l3_low == 1);
	CHECK(cfg.l3_hyst == 1);
	CHECK(cfg.ddr_off_vote == 4096);
	CHECK(cfg.glink_idle_ms == 10);
	CHECK(cfg.touch_boost_fix == 1);
	CHECK(cfg.chg_enable == 0);     /* CRITICAL HARDWARE SAFETY INVARIANT */
	CHECK(cfg.chg_sdp_cap == 1);
	CHECK(cfg.wifi_roam_fix == 1);
	CHECK(cfg.wifi_reconn == 1);
	CHECK(cfg.wifi_ps == 1);
	CHECK(cfg.wifi_awdl == 1);
	CHECK(cfg.bt_adv_bridge == 1);
	CHECK(cfg.gpu_fair_ms == 30);
	CHECK(cfg.gpu_sel_flush == 1);
	CHECK(cfg.metal_neon_blur == 1);
	CHECK(cfg.fps_fix2 == 1);
	CHECK(cfg.cam_idle_fix == 1);
	CHECK(cfg.mac_cmio == 1);

	/* Explicit =0 individual overrides beat umbrella; explicit vayu_chg_enable=1 enables charger */
	vayu_mac_f38_resolve(
	    "vayu_mac_f38=1 vayu_wifi_awdl=0 vayu_gpu_fair_ms=0 vayu_bt_adv_bridge=0 vayu_chg_enable=1",
	    &cfg);
	CHECK(cfg.wifi_awdl == 0);
	CHECK(cfg.gpu_fair_ms == 0);
	CHECK(cfg.bt_adv_bridge == 0);
	CHECK(cfg.chg_enable == 1);
	CHECK(cfg.chg_sdp_cap == 1);

	/* vayu_chg_enable=2 must be rejected (strict == 1) */
	vayu_mac_f38_resolve("vayu_mac_f38=1 vayu_chg_enable=2", &cfg);
	CHECK(cfg.chg_enable == 0);
}

/* ---- 2. USB self-heal (f37b) tests ------------------------------------------------------------- */
static void
test_usb_self_heal(void)
{
	/* Plugged (VBUS present): NEVER uses 200ms unplugged poll */
	CHECK(vayu_mac_usb_poll_ms(0, 1000, true, false, true, 5, 200) == 5);
	/* Unplugged (VBUS absent) & quiet: drops to 200ms */
	CHECK(vayu_mac_usb_poll_ms(0, 1000, true, false, false, 5, 200) == 200);
	/* Recovery armed or recent activity: stays at 1ms */
	CHECK(vayu_mac_usb_poll_ms(0, 1000, true, true, false, 5, 200) == 1);
	CHECK(vayu_mac_usb_poll_ms(4, 1000, true, false, false, 5, 200) == 1);
	CHECK(vayu_mac_usb_poll_ms(0, 500, true, false, false, 5, 200) == 1);

	/* Recovery state machine: addressed && !configured (host -71) -> ARM -> RESET -> OK */
	CHECK(vayu_mac_usb_recovery_step(true, true, false, false, false, true, 0, 5) == VAYU_USB_REC_OK);
	CHECK(vayu_mac_usb_recovery_step(true, false, false, false, false, true, 0, 5) == VAYU_USB_REC_ARM);
	CHECK(vayu_mac_usb_recovery_step(true, false, false, true, false, true, 0, 5) == VAYU_USB_REC_WAIT);
	CHECK(vayu_mac_usb_recovery_step(true, false, false, true, true, true, 0, 5) == VAYU_USB_REC_RESET);
	/* Cable pulled during recovery -> disarm quietly */
	CHECK(vayu_mac_usb_recovery_step(true, false, false, true, true, false, 0, 5) == VAYU_USB_REC_DISARM_NO_VBUS);
	/* Max tries exhausted -> disarm quietly */
	CHECK(vayu_mac_usb_recovery_step(false, false, false, true, true, true, 5, 5) == VAYU_USB_REC_DISARM_NO_VBUS);
}

/* ---- 3. Power / Thermal (f37b) tests ----------------------------------------------------------- */
static void
test_power_thermal(void)
{
	/* GLINK warmup: 90s + 100 passes */
	CHECK(vayu_mac_glink_sleep_us(10, 150, 89ULL * 1000000ULL, false) == 1000u);
	CHECK(vayu_mac_glink_sleep_us(10, 99, 120ULL * 1000000ULL, false) == 1000u);
	CHECK(vayu_mac_glink_sleep_us(10, 100, 90ULL * 1000000ULL, false) == 10000u);
	CHECK(vayu_mac_glink_sleep_us(10, 100, 90ULL * 1000000ULL, true) == 25000u);

	/* DDR off-vote=4096 with 90s warmup */
	CHECK(vayu_mac_ddr_target_vote(true, 89ULL * 1000000000ULL, 16383, 4096) == 16383);
	CHECK(vayu_mac_ddr_target_vote(true, 90ULL * 1000000000ULL, 16383, 4096) == 4096);
	CHECK(vayu_mac_ddr_target_vote(false, 120ULL * 1000000000ULL, 16383, 4096) == 16383);

	/* L3 hysteresis: immediate down, 500ms up */
	vayu_l3_hyst_state l3 = { .written = 14, .top = 14, .pending_row = 0, .pending_since_ns = 0, .pending_valid = false };
	CHECK(vayu_mac_l3_hyst_should_write(&l3, 0, true, 1000000000ULL) == true);
	CHECK(l3.written == 0);
	CHECK(vayu_mac_l3_hyst_should_write(&l3, 14, true, 1100000000ULL) == false);
	CHECK(vayu_mac_l3_hyst_should_write(&l3, 14, true, 1599000000ULL) == false);
	CHECK(vayu_mac_l3_hyst_should_write(&l3, 14, true, 1600000000ULL) == true);
	CHECK(l3.written == 14);

	/* Touch boost fix: 19.2 MHz ticks (500ms = 9,600,000 ticks) vs 300ms hold */
	const uint64_t hz192 = 19200000ULL;
	CHECK(vayu_mac_touch_boost_active(0, 300, true, hz192) == true);
	CHECK(vayu_mac_touch_boost_active(5000000ULL, 300, true, hz192) == true);       /* 260 ms < 300 ms */
	CHECK(vayu_mac_touch_boost_active(9600000ULL, 300, true, hz192) == false);      /* 500 ms >= 300 ms */
	CHECK(vayu_mac_touch_boost_active(9600000ULL, 300, false, hz192) == true);      /* legacy bug holds ~15.6s */

	/* Charger SDP cap */
	CHECK(vayu_mac_chg_target_ma(900, 0x01, true) == 500);   /* pure SDP capped */
	CHECK(vayu_mac_chg_target_ma(900, 0x08, true) == 900);   /* DCP uncapped */
	CHECK(vayu_mac_chg_target_ma(900, 0x04, true) == 900);   /* CDP uncapped */
	CHECK(vayu_mac_chg_target_ma(900, 0x01, false) == 900);  /* cap disabled */
}

/* ---- 4. Wi-Fi roaming + Bluetooth 0xfce9 -> legacy LE adv bridge tests ------------------------- */
static void
test_wifi_and_bt_bridge(void)
{
	/* Wi-Fi roaming & screen-off backoff */
	CHECK(vayu_mac_wifi_tx_dead(true, true, 8, 5000, 1999) == true);
	CHECK(vayu_mac_wifi_tx_dead(true, true, 7, 5000, 1000) == false);
	CHECK(vayu_mac_wifi_tx_dead(true, true, 12, 5000, 2500) == false);
	CHECK(vayu_mac_wifi_tx_dead(true, false, 20, 9000, 1000) == false);
	CHECK(vayu_mac_wifi_reconn_wait_ms(true, true) == 180000u);
	CHECK(vayu_mac_wifi_reconn_wait_ms(true, false) == 30000u);

	/* Bluetooth 0xfce9 bridge */
	vayu_bt_adv_bridge_t br;
	uint8_t out[VAYU_BT_ADV_OUT_MAX];
	uint32_t out_len = 0;

	vayu_bt_adv_bridge_init(&br);

	/* Snoop 0xfd48 random address (from live airdrop_bt_log.txt: 01 48 fd 07 01 47 3b c3 78 68 5a) */
	const uint8_t fd48[] = { 0x01, 0x48, 0xfd, 0x07, 0x01, 0x47, 0x3b, 0xc3, 0x78, 0x68, 0x5a };
	CHECK(vayu_bt_adv_bridge_tx(&br, fd48, sizeof(fd48), out, sizeof(out), &out_len) == false);
	CHECK(br.have_rand_addr == true);
	CHECK(br.own_addr_type == 0x01);

	/* Live 0xfce9 subop 0x01 (params: 01 e9 fc 05 01 27 10 15 00) */
	const uint8_t fce9_01[] = { 0x01, 0xe9, 0xfc, 0x05, 0x01, 0x27, 0x10, 0x15, 0x00 };
	CHECK(vayu_bt_adv_bridge_tx(&br, fce9_01, sizeof(fce9_01), out, sizeof(out), &out_len) == true);
	CHECK(out_len == 0);
	CHECK(br.min_interval == 0x1027u);

	/* Live 0xfce9 subop 0x32 with Apple AirDrop Continuity AD payload (02 01 1a + 14 ff 4c 00 05 ...) */
	uint8_t fce9_32[58];
	memset(fce9_32, 0, sizeof(fce9_32));
	fce9_32[0] = 0x01; fce9_32[1] = 0xe9; fce9_32[2] = 0xfc; fce9_32[3] = 54;
	fce9_32[4] = 0x32; fce9_32[5] = 0x02;
	/* Place Flags + Apple AirDrop Continuity payload inside body */
	const uint8_t airdrop_ad[] = {
		0x02, 0x01, 0x1a,
		0x11, 0xff, 0x4c, 0x00, 0x05, 0x12, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0xaa, 0xbb, 0xcc
	};
	memcpy(fce9_32 + 16, airdrop_ad, sizeof(airdrop_ad));
	CHECK(vayu_bt_adv_bridge_tx(&br, fce9_32, sizeof(fce9_32), out, sizeof(out), &out_len) == true);
	CHECK(br.adv_enabled == true);
	CHECK(br.adv_len == sizeof(airdrop_ad));
	/* Expect 0x2006 (19 B) + 0x2008 (36 B) + 0x200a (5 B) = 60 B */
	CHECK(out_len == 60u);
	CHECK(out[0] == 0x01 && out[1] == 0x06 && out[2] == 0x20 && out[3] == 0x0f);
	CHECK(out[4 + 5] == 0x01); /* own_addr_type == random */
	CHECK(out[19] == 0x01 && out[20] == 0x08 && out[21] == 0x20 && out[22] == 0x20);
	CHECK(out[23] == sizeof(airdrop_ad));
	CHECK(memcmp(out + 24, airdrop_ad, sizeof(airdrop_ad)) == 0);
	CHECK(out[55] == 0x01 && out[56] == 0x0a && out[57] == 0x20 && out[58] == 0x01 && out[59] == 0x01);
	CHECK(br.hide_count == 3u);

	/* Verify RX CC suppression hides our 3 CCs (0x2006, 0x2008, 0x200a) and passes LE Adv Report */
	const uint8_t rx_stream[] = {
		0x04, 0x0e, 0x04, 0x01, 0x06, 0x20, 0x00,       /* hidden */
		0x04, 0x3e, 0x05, 0x02, 0x01, 0x00, 0xaa, 0xbb, /* real LE Adv Report -> PASS */
		0x04, 0x0e, 0x04, 0x01, 0x08, 0x20, 0x00,       /* hidden */
		0x04, 0x0e, 0x04, 0x01, 0x0a, 0x20, 0x00,       /* hidden */
	};
	uint8_t rx_out[64];
	uint32_t rx_len = 0;
	for (uint32_t i = 0; i < sizeof(rx_stream); i++) {
		bool boundary = (i == 0 || i == 7 || i == 15 || i == 22);
		vayu_bt_adv_bridge_rx_byte(&br, rx_stream[i], boundary, rx_out, sizeof(rx_out), &rx_len);
	}
	CHECK(br.hide_count == 0u);
	CHECK(br.cc_hidden == 3u);
	CHECK(rx_len == 8u);
	CHECK(memcmp(rx_out, rx_stream + 7, 8) == 0);

	/* Subop 0x1e stops advertising */
	const uint8_t fce9_1e[] = { 0x01, 0xe9, 0xfc, 0x01, 0x1e };
	CHECK(vayu_bt_adv_bridge_tx(&br, fce9_1e, sizeof(fce9_1e), out, sizeof(out), &out_len) == true);
	CHECK(br.adv_enabled == false);
	CHECK(out_len == 5u && out[1] == 0x0a && out[2] == 0x20 && out[4] == 0x00);

	/* Standard Broadcom 0x04 (rand addr) -> real 0x2005 */
	const uint8_t fce9_04[] = { 0x01, 0xe9, 0xfc, 0x08, 0x04, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x01 };
	CHECK(vayu_bt_adv_bridge_tx(&br, fce9_04, sizeof(fce9_04), out, sizeof(out), &out_len) == true);
	CHECK(out_len == 10u && out[1] == 0x05 && out[2] == 0x20 && out[4] == 0x11 && out[9] == 0x66);
}

/* ---- 5. Metal GPU fair + selective flush + ARM64 NEON blur tests ------------------------------- */
static uint64_t g_fake_gpu_ns;
static uint32_t g_fake_gpu_done_fence;

static uint64_t fake_now(void *ctx) { (void)ctx; return g_fake_gpu_ns; }
static int fake_done(uint32_t fence, void *ctx) { (void)ctx; return fence <= g_fake_gpu_done_fence ? 1 : 0; }

static void
naive_2d_box_blur_ref(const uint8_t *src, uint8_t *dst, uint32_t w, uint32_t h, uint32_t r)
{
	uint32_t stride = w * 4u;
	uint32_t side = 2u * r + 1u;
	uint32_t area = side * side;
	for (uint32_t y = 0; y < h; y++) {
		for (uint32_t x = 0; x < w; x++) {
			uint32_t s[4] = { 0, 0, 0, 0 };
			for (int32_t dy = -(int32_t)r; dy <= (int32_t)r; dy++) {
				uint32_t cy = vayu_blur_clamp_i32((int32_t)y + dy, 0, (int32_t)h - 1);
				for (int32_t dx = -(int32_t)r; dx <= (int32_t)r; dx++) {
					uint32_t cx = vayu_blur_clamp_i32((int32_t)x + dx, 0, (int32_t)w - 1);
					const uint8_t *p = src + (size_t)cy * stride + (size_t)cx * 4u;
					s[0] += p[0]; s[1] += p[1]; s[2] += p[2]; s[3] += p[3];
				}
			}
			uint8_t *d = dst + (size_t)y * stride + (size_t)x * 4u;
			for (int c = 0; c < 4; c++) d[c] = (uint8_t)((s[c] + area / 2u) / area);
		}
	}
}

static void
test_metal_gpu_and_neon_blur(void)
{
	/* vayu_gpu_fair.h */
	vayu_gpu_fair fair;
	vayu_gpu_fair_client ws, safari;
	vayu_gpu_fair_flush ro_buf, rw_buf;
	uint32_t fence = 0;
	char line[VAYU_GPU_FAIR_LINE_MAX];

	g_fake_gpu_ns = 1000000000ULL;
	g_fake_gpu_done_fence = 0;
	vayu_gpu_fair_init(&fair, 30, 1, fake_now, fake_done, NULL);
	vayu_gpu_fair_client_init(&ws, "WindowServer");
	vayu_gpu_fair_client_init(&safari, "Safari");
	vayu_gpu_fair_flush_reset(&ro_buf);
	vayu_gpu_fair_flush_reset(&rw_buf);

	CHECK(ws.yields == 0);
	CHECK(safari.yields == 1);
	vayu_gpu_fair_submitted(&fair, &ws, 10, 400);
	vayu_gpu_fair_submitted(&fair, &safari, 11, 800);
	/* WindowServer never waits even if fence 10 not done */
	CHECK(vayu_gpu_fair_wait_ms(&fair, &ws, &fence) == 0);
	/* Safari waits 30 ms while fence 11 not done */
	CHECK(vayu_gpu_fair_wait_ms(&fair, &safari, &fence) == 30 && fence == 11);
	g_fake_gpu_done_fence = 11;
	CHECK(vayu_gpu_fair_wait_ms(&fair, &safari, &fence) == 0);

	/* Selective flush: first RO import flushes, second unchanged skips, changed flushes, RW always flushes */
	CHECK(vayu_gpu_fair_skip_flush(&fair, &ro_buf, 1, 0, 4096) == 0);
	CHECK(vayu_gpu_fair_skip_flush(&fair, &ro_buf, 1, 0, 4096) == 1);
	CHECK(vayu_gpu_fair_skip_flush(&fair, &ro_buf, 1, 1, 4096) == 0);
	CHECK(vayu_gpu_fair_skip_flush(&fair, &rw_buf, 0, 0, 4096) == 0);
	CHECK(vayu_gpu_fair_skip_flush(&fair, &rw_buf, 0, 0, 4096) == 0);
	CHECK(fair.stats.ro_skipped == 1);
	CHECK(fair.stats.rw_flushed == 4);

	CHECK(vayu_gpu_fair_log(&fair, line, sizeof(line)) == 0); /* arms since */
	g_fake_gpu_ns += VAYU_GPU_FAIR_LOG_NS;
	CHECK(vayu_gpu_fair_log(&fair, line, sizeof(line)) == 1);
	CHECK(strstr(line, "gpu-fair:") != NULL && strstr(line, "ro skipped") != NULL);

	/* Kernel matcher */
	CHECK(vayu_metal_is_blur_kernel("CA_GaussianBlur_H") == true);
	CHECK(vayu_metal_is_blur_kernel("mps_blur_3x3") == true);
	CHECK(vayu_metal_is_blur_kernel("blit_copy_rgba") == false);

	/* NEON vs scalar exact equivalence across odd dimensions & radii */
	const uint32_t dims[][2] = { { 17, 13 }, { 63, 47 }, { 128, 96 } };
	const uint32_t radii[] = { 0, 1, 4, 11 };
	for (size_t di = 0; di < sizeof(dims) / sizeof(dims[0]); di++) {
		uint32_t w = dims[di][0], h = dims[di][1], stride = w * 4u;
		size_t bytes = (size_t)stride * h;
		uint8_t *src = (uint8_t *)malloc(bytes);
		uint8_t *dst_neon = (uint8_t *)malloc(bytes);
		uint8_t *dst_scal = (uint8_t *)malloc(bytes);
		uint8_t *scratch = (uint8_t *)malloc(bytes);
		CHECK(src && dst_neon && dst_scal && scratch);

		/* 1. Constant image identity */
		for (size_t i = 0; i < bytes; i += 4) {
			src[i + 0] = 42; src[i + 1] = 137; src[i + 2] = 211; src[i + 3] = 255;
		}
		CHECK(vayu_neon_blur_rgba8(src, stride, dst_neon, stride, scratch, w, h, 5, 3, true) == 0);
		CHECK(memcmp(src, dst_neon, bytes) == 0);

		/* 2. Rich pseudo-random pattern: NEON == scalar bit-for-bit */
		uint32_t rng = 0x12345678u ^ (w * 31u + h);
		for (size_t i = 0; i < bytes; i++) {
			rng = rng * 1664525u + 1013904223u;
			src[i] = (uint8_t)(rng >> 24);
		}
		for (size_t ri = 0; ri < sizeof(radii) / sizeof(radii[0]); ri++) {
			CHECK(vayu_neon_blur_rgba8(src, stride, dst_neon, stride, scratch, w, h, radii[ri], 3, true) == 0);
			CHECK(vayu_neon_blur_rgba8(src, stride, dst_scal, stride, scratch, w, h, radii[ri], 3, false) == 0);
			CHECK(memcmp(dst_neon, dst_scal, bytes) == 0);
		}
		free(src); free(dst_neon); free(dst_scal); free(scratch);
	}

	/* 3. Performance benchmark on 640x360 RGBA8 (radius=4 -> 9x9 equivalent) */
	const uint32_t bw = 640, bh = 360, bstride = bw * 4u;
	size_t bbytes = (size_t)bstride * bh;
	uint8_t *bsrc = (uint8_t *)malloc(bbytes);
	uint8_t *bdst = (uint8_t *)malloc(bbytes);
	uint8_t *bref = (uint8_t *)malloc(bbytes);
	uint8_t *btmp = (uint8_t *)malloc(bbytes);
	for (size_t i = 0; i < bbytes; i++) bsrc[i] = (uint8_t)((i * 37u) & 0xffu);

	uint64_t t0 = mono_ns();
	naive_2d_box_blur_ref(bsrc, bref, bw, bh, 4);
	uint64_t t1 = mono_ns();
	for (int it = 0; it < 10; it++) {
		CHECK(vayu_neon_blur_rgba8(bsrc, bstride, bdst, bstride, btmp, bw, bh, 4, 3, true) == 0);
	}
	uint64_t t2 = mono_ns();
	double naive_ms = (double)(t1 - t0) / 1e6;
	double neon_ms = (double)(t2 - t1) / 1e7;
	double speedup = neon_ms > 0.0 ? (naive_ms / neon_ms) : 0.0;
	printf("  [BENCH] 640x360 RGBA8 blur (r=4, NEON=%d): naive2D=%.2f ms vs NEON 3-pass=%.2f ms (%.1fx speedup)\n",
	    VAYU_BLUR_HAVE_NEON, naive_ms, neon_ms, speedup);
	CHECK(speedup >= 5.0);
	free(bsrc); free(bdst); free(bref); free(btmp);
}

/* ---- 6. Camera idle fix + CMIO + macOS 13.4 App Store (sapd=2) tests --------------------------- */
static void
test_camera_cmio_and_sapd(void)
{
	/* Camera cam_fake_last_read idle fix */
	/* Simulate src->start() taking 1250ms, then cam_fake_last_read refreshed at t=1250ms */
	CHECK(vayu_mac_cam_idle_expired(1250, 0, 1000, false) == true);     /* old bug: kills session immediately! */
	CHECK(vayu_mac_cam_idle_expired(1250, 1250, 1000, true) == false);  /* fixed: refreshed post-start */
	CHECK(vayu_mac_cam_idle_expired(2251, 1250, 1000, true) == true);   /* genuine idle still stops */
	/* Unsigned wrap-around guard (reader refreshed concurrently slightly ahead of local read) */
	CHECK(vayu_mac_cam_idle_expired(1000, 1005, 1000, true) == false);
	CHECK(vayu_mac_cam_idle_expired(1000, 1005, 1000, false) == true);  /* old bug wrapped to UINT64_MAX! */

	/* CMIO sensor enumeration */
	uint32_t ids[3] = { 0 };
	CHECK(vayu_cmio_enumerate_sensors("macos_gpu=1", ids) == 0);
	CHECK(vayu_cmio_enumerate_sensors("vayu_mac_f38=1", ids) == 2 && ids[0] == 1 && ids[1] == 2);
	CHECK(vayu_cmio_enumerate_sensors("vayu_mac_f38=1 vayu_cam_uw=1", ids) == 3 && ids[2] == 3);
	CHECK(vayu_cmio_enumerate_sensors("vayu_mac_f38=1 vayu_mac_cmio=0", ids) == 0);

	/* App Store sapd=2 policy on macOS 13.4 vs iOS 16 */
	vayu_mac_sapd_policy_t pmac = vayu_mac_sapd_policy("sapd=2", true);
	CHECK(pmac.sapd == 1 && pmac.buy == 1 && pmac.compat == 0 && pmac.keychain == 1 && pmac.stdq == 1);
	vayu_mac_sapd_policy_t pios = vayu_mac_sapd_policy("sapd=2", false);
	CHECK(pios.sapd == 1 && pios.buy == 1 && pios.compat == 1 && pios.keychain == 1 && pios.stdq == 1);
	vayu_mac_sapd_policy_t poff = vayu_mac_sapd_policy("sapd_buy=1", true);
	CHECK(poff.sapd == 0 && poff.buy == 0);
}

int
main(void)
{
	printf("test_n10_mac13: macOS 13.4 HakiOS f38 verification suite\n");
	test_bootargs_and_safety();
	test_usb_self_heal();
	test_power_thermal();
	test_wifi_and_bt_bridge();
	test_metal_gpu_and_neon_blur();
	test_camera_cmio_and_sapd();
	printf("test_n10_mac13: %lu checks, %lu failures\n", g_checks, g_fails);
	return g_fails == 0 ? 0 : 1;
}
