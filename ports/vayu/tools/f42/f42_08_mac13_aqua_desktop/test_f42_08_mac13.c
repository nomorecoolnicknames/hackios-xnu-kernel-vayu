/*
 * test_f42_08_mac13.c — C11 ASan+UBSan Host Verification Suite for F42-08
 * (macOS 13.4 Real Aqua Desktop Handover, VFS MNT_UNION getdirentries64 EOF Fix,
 * 64-byte Row Alignment, Apple USB 05ac:12a8 Quiesce Reset, Cmdline Integrity).
 *
 * Compile:
 *   gcc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -O2 -g \
 *       test_f42_08_mac13.c -o test_f42_08_mac13
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vayu_mac13_f42_logic.h"

static uint64_t g_checks = 0;
static uint64_t g_fails = 0;

#define CHECK(cond, msg) do { \
	g_checks++; \
	if (!(cond)) { \
		g_fails++; \
		fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, (msg)); \
	} \
} while (0)

static void
build_aqua_launchdaemons_stack(vayu_union_dir_ctx_t *ctx, bool fix_enabled)
{
	static const char *const aqua_daemons[] = {
		".", "..",
		"com.apple.WindowServer.plist",
		"com.apple.coreservices.launchservicesd.plist",
		"com.apple.loginwindow.plist",
		"com.apple.coreservicesd.plist",
		"com.apple.configd.plist",
		"com.apple.opendirectoryd.plist",
		"com.apple.audio.coreaudiod.plist",
		"com.apple.notifyd.plist",
		"com.apple.distnoted.xpc.daemon.plist",
		"com.apple.cfprefsd.xpc.daemon.plist",
		"com.apple.securityd.plist",
		"com.apple.trustd.plist",
		"com.apple.diskarbitrationd.plist",
		"com.apple.UserEventAgent-System.plist",
		"com.apple.hidd.plist",
		"com.apple.iohid.plist",
		"com.apple.CoreDisplay.NotificationServer.plist",
		"com.apple.systemstats.analysis.plist",
	};

	memset(ctx, 0, sizeof(*ctx));
	ctx->layer_count = 2u;
	ctx->fix_enabled = fix_enabled;

	/* Upper layer: macos_bt_jobs() bindfs MNT_UNION (/redwood/share/macos-jobs/bt/115200/LaunchDaemons) */
	ctx->layers[0].is_union = true;
	ctx->layers[0].entry_count = 3u;
	ctx->layers[0].entries[0] = ".";
	ctx->layers[0].entries[1] = "..";
	ctx->layers[0].entries[2] = "com.apple.bluetoothd.plist";

	/* Lower layer: macos_profile() bindfs (aqua-final/LaunchDaemons, non-union) */
	ctx->layers[1].is_union = false;
	ctx->layers[1].entry_count = (uint32_t)(sizeof(aqua_daemons) / sizeof(aqua_daemons[0]));
	for (uint32_t i = 0u; i < ctx->layers[1].entry_count; i++) {
		ctx->layers[1].entries[i] = aqua_daemons[i];
	}
}

static uint32_t
collect_all_readdir(vayu_union_dir_ctx_t *ctx, uint32_t buf_entries,
    bool *saw_ws, bool *saw_lsd, bool *saw_bt, bool *saw_login)
{
	uint32_t total = 0u;
	*saw_ws = *saw_lsd = *saw_bt = *saw_login = false;

	for (uint32_t call = 0u; call < 64u; call++) {
		vayu_union_readdir_res_t res;
		vayu_union_getdirentries64_step(ctx, buf_entries, &res);
		for (uint32_t i = 0u; i < res.returned_count; i++) {
			const char *name = res.returned[i];
			total++;
			if (strcmp(name, "com.apple.WindowServer.plist") == 0) *saw_ws = true;
			if (strcmp(name, "com.apple.coreservices.launchservicesd.plist") == 0) *saw_lsd = true;
			if (strcmp(name, "com.apple.bluetoothd.plist") == 0) *saw_bt = true;
			if (strcmp(name, "com.apple.loginwindow.plist") == 0) *saw_login = true;
		}
		/* Exact libSystem _readdir_unlocked() stop condition on GETDIRENTRIES64_EOF or 0 bytes */
		if (res.eof_flag || res.returned_count == 0u) {
			break;
		}
	}
	return total;
}

static void
test_union_eof_bug_and_fix(void)
{
	vayu_union_dir_ctx_t ctx;
	bool ws, lsd, bt, login;

	/* 1. Boot-arg precedence (strictly opt-in default=0; explicit override wins) */
	CHECK(!vayu_union_eof_precedence(false, 0, false, 0), "default0: union_eof_fix off");
	CHECK(vayu_union_eof_precedence(true, 1, false, 0), "vayu_mac_f42=1 arms union_eof_fix");
	CHECK(!vayu_union_eof_precedence(true, 1, true, 0), "explicit vayu_union_eof_fix=0 overrides f42=1");
	CHECK(vayu_union_eof_precedence(false, 0, true, 1), "explicit vayu_union_eof_fix=1 arms independently");

	/* 2. Reproduce exact mac13-f38..f41 bug (fix_enabled=false, standard 8KB+ buffer holding >=32 entries) */
	build_aqua_launchdaemons_stack(&ctx, false);
	uint32_t buggy_n = collect_all_readdir(&ctx, 32u, &ws, &lsd, &bt, &login);
	CHECK(buggy_n == 3u, "bug repro: stops after 3 entries (., .., bluetoothd.plist)");
	CHECK(bt && !ws && !lsd && !login, "bug repro: bluetoothd visible, WindowServer/launchservicesd/loginwindow HIDDEN");
	CHECK(ctx.stat_eof_clears == 0u && ctx.stat_traversals == 0u, "bug repro: 0 clears, 0 traversals");

	/* 3. Verify F42-08 fix (fix_enabled=true) across ALL buffer sizes 1..64! */
	for (uint32_t cap = 1u; cap <= 64u; cap++) {
		build_aqua_launchdaemons_stack(&ctx, true);
		uint32_t fixed_n = collect_all_readdir(&ctx, cap, &ws, &lsd, &bt, &login);
		CHECK(fixed_n == 23u, "fix: enumerates all 3 upper + 20 lower entries");
		CHECK(bt && ws && lsd && login, "fix: bluetoothd + WindowServer + launchservicesd + loginwindow ALL visible");
		CHECK(ctx.stat_traversals == 1u, "fix: traversed upper->lower exactly once");
		CHECK(ctx.stat_eof_clears >= 1u, "fix: cleared premature upper EOF");
	}

	/* 4. 3-layer union stack (e.g. wifi + cam over aqua-final/Data/LaunchDaemons) */
	for (uint32_t cap = 1u; cap <= 16u; cap++) {
		memset(&ctx, 0, sizeof(ctx));
		ctx.layer_count = 3u;
		ctx.fix_enabled = true;
		ctx.layers[0].is_union = true;
		ctx.layers[0].entry_count = 1u;
		ctx.layers[0].entries[0] = "com.apple.airportd.plist";
		ctx.layers[1].is_union = true;
		ctx.layers[1].entry_count = 2u;
		ctx.layers[1].entries[0] = "com.hakios.vayucamd.plist";
		ctx.layers[1].entries[1] = "com.apple.cmio.registerassistantservice.plist";
		ctx.layers[2].is_union = false;
		ctx.layers[2].entry_count = 4u;
		ctx.layers[2].entries[0] = "a.plist";
		ctx.layers[2].entries[1] = "b.plist";
		ctx.layers[2].entries[2] = "c.plist";
		ctx.layers[2].entries[3] = "d.plist";

		uint32_t got_total = 0u;
		for (uint32_t c = 0u; c < 32u; c++) {
			vayu_union_readdir_res_t res;
			vayu_union_getdirentries64_step(&ctx, cap, &res);
			got_total += res.returned_count;
			if (res.eof_flag || res.returned_count == 0u) break;
		}
		CHECK(got_total == 7u, "3-layer union stack enumerates all 1+2+4=7 entries");
		CHECK(ctx.stat_traversals == 2u, "3-layer union stack traverses twice");
	}

	/* 5. Empty upper union layer traverses immediately on call #1 without losing lower entries */
	memset(&ctx, 0, sizeof(ctx));
	ctx.layer_count = 2u;
	ctx.fix_enabled = true;
	ctx.layers[0].is_union = true;
	ctx.layers[0].entry_count = 0u;
	ctx.layers[1].is_union = false;
	ctx.layers[1].entry_count = 5u;
	for (uint32_t i = 0u; i < 5u; i++) ctx.layers[1].entries[i] = "x.plist";
	{
		uint32_t got_total = 0u;
		for (uint32_t c = 0u; c < 16u; c++) {
			vayu_union_readdir_res_t res;
			vayu_union_getdirentries64_step(&ctx, 2u, &res);
			got_total += res.returned_count;
			if (res.eof_flag || res.returned_count == 0u) break;
		}
		CHECK(got_total == 5u, "empty upper union layer + small lower buffer yields all 5 entries");
		CHECK(ctx.stat_traversals == 1u, "empty upper union traversed cleanly");
	}

	/* 6. Non-union directory is 100% untouched (0 clears, 0 traversals, immediate EOF) */
	memset(&ctx, 0, sizeof(ctx));
	ctx.layer_count = 1u;
	ctx.fix_enabled = true;
	ctx.layers[0].is_union = false;
	ctx.layers[0].entry_count = 3u;
	ctx.layers[0].entries[0] = ".";
	ctx.layers[0].entries[1] = "..";
	ctx.layers[0].entries[2] = "only.plist";
	{
		vayu_union_readdir_res_t res;
		vayu_union_getdirentries64_step(&ctx, 32u, &res);
		CHECK(res.returned_count == 3u && res.eof_flag, "non-union dir returns 3 entries + immediate EOF");
		CHECK(ctx.stat_eof_clears == 0u && ctx.stat_traversals == 0u, "non-union dir incurs 0 union counters");
	}
}

static void
test_row_stride_and_display_fix(void)
{
	/* 64-byte row alignment checks for all vayu panel / Aqua desktop dimensions */
	CHECK(vayu_fb_row_align64(1080u, 4u) == 4352u, "portrait 1080px BGRA aligns 4320 -> 4352 (68*64)");
	CHECK((4352u & 63u) == 0u, "4352 is 64-byte aligned");
	CHECK((4320u & 63u) == 32u, "raw UEFI scanout 4320 is NOT 64-byte aligned");
	CHECK(vayu_fb_row_align64(2400u, 4u) == 9600u, "landscape 2400px BGRA stays 9600 (150*64)");
	CHECK((9600u & 63u) == 0u, "9600 is 64-byte aligned");
	CHECK(vayu_fb_row_align64(540u, 4u) == 2176u, "2x points 540px BGRA aligns 2160 -> 2176 (34*64)");
	CHECK(vayu_fb_row_align64(1200u, 4u) == 4800u, "2x points 1200px BGRA stays 4800 (75*64)");

	/* gpuSurfaceWords() parity checks */
	CHECK(vayu_gpu_surface_check(1080u, 2400u, 4u, 4352u, 0u, 4352u * 2400u) == VAYU_GPU_SURF_OK_RT,
	    "WindowServer 1080x2400 rb=4352 is valid A6xx render target");
	CHECK(vayu_gpu_surface_check(2400u, 1080u, 4u, 9600u, 0u, 9600u * 1080u) == VAYU_GPU_SURF_OK_RT,
	    "Landscape 2400x1080 rb=9600 is valid A6xx render target");
	CHECK(vayu_gpu_surface_check(1080u, 2400u, 4u, 4320u, 0u, 4320u * 2400u) == VAYU_GPU_SURF_OK_TEXONLY,
	    "Unaligned 4320B portrait surface is texture-only (accepted, not refused)");
	CHECK(vayu_gpu_surface_check(1080u, 2400u, 4u, 4322u, 0u, 4322u * 2400u) == VAYU_GPU_SURF_ERR_WORD,
	    "Non-4B-aligned rowBytes refused");
	CHECK(vayu_gpu_surface_check(1080u, 2400u, 4u, 4352u, 2u, 4352u * 2400u + 64u) == VAYU_GPU_SURF_ERR_WORD,
	    "Non-4B-aligned offset refused");
	CHECK(vayu_gpu_surface_check(1080u, 2400u, 4u, 4352u, 0u, 4352u * 2399u) == VAYU_GPU_SURF_ERR_BOUNDS,
	    "Truncated allocSize refused");
	CHECK(vayu_gpu_surface_check(1080u, 2400u, 4u, 4096u, 0u, 4096u * 2400u) == VAYU_GPU_SURF_ERR_BOUNDS,
	    "Row narrower than width*bpe refused");

	/* Display config with macos_panel_native=1 + macos_display_fix=1 + fb_rf=1 + fb_surface_fence_only=1 */
	vayu_mac13_display_cfg_t dcfg;
	vayu_mac13_compute_display_cfg(true, true, true, true, &dcfg);
	CHECK(dcfg.width_px == 1080u && dcfg.height_px == 2400u, "panel_native 1080x2400");
	CHECK(dcfg.raw_panel_rowbytes == 4320u && dcfg.auto_iosurface_rowbytes == 4352u, "4320 raw vs 4352 aligned IOSurface");
	CHECK(dcfg.vtotal == 2465u, "macos_display_fix=1 publishes 2465 vTotal (65-line vblank)");
	CHECK(dcfg.max_horiz_cm == 7u && dcfg.max_vert_cm == 15u, "macos_display_fix=1 publishes 7x15 cm");
	CHECK(dcfg.dpi_x == 392u && dcfg.dpi_y == 396u, "macos_display_fix=1 computes 392x396 DPI");
	CHECK(dcfg.has_iomfb_display_refresh && dcfg.refresh_inv32 == 35791394u, "fb_rf=1 inv32 = floor(2^32 / 120)");
	CHECK(dcfg.surface_fence_only, "fb_surface_fence_only=1 prevents WebKit fence coupling");

	/* Baseline mac13-f41 (macos_display_fix=0, fb_rf=0) */
	vayu_mac13_compute_display_cfg(true, false, false, false, &dcfg);
	CHECK(dcfg.vtotal == 2400u && !dcfg.has_display_attrs_cm && !dcfg.has_iomfb_display_refresh,
	    "macos_display_fix=0 lacks vblank, cm dims, and IOMFBDisplayRefresh");
}

static void
test_usb_quiesce_reset(void)
{
	vayu_usb_quiesce_state_t st;

	memset(&st, 0, sizeof(st));
	st.mux_wanted = true;
	st.apple_vid = true;
	st.txfifo3_ok = true;
	st.ep_rsc_ok = true;
	st.ecm_configured = true;
	st.mux_configured = true;

	CHECK(vayu_usb_active_vid(&st) == 0x05acu && vayu_usb_active_pid(&st) == 0x12a8u, "Apple VID:PID 05ac:12a8");
	CHECK(vayu_usb_mux_fifo_ok(&st), "USBMux FIFO+RSC ready");

	/* Without F42 fix: quiesce_soft leaves stale mux_configured=true */
	vayu_usb_quiesce_soft(&st, false);
	CHECK(!st.ecm_configured && st.mux_configured, "pre-F42 quiesce_soft left mux_configured stale");

	/* With F42 fix: quiesce_soft cleanly resets USBMux */
	st.ecm_configured = true;
	vayu_usb_quiesce_soft(&st, true);
	CHECK(!st.ecm_configured && !st.mux_configured && st.mux_resets == 1u,
	    "F42 quiesce_soft resets mux_configured cleanly");

	/* Default-off CDC-ECM untouched */
	memset(&st, 0, sizeof(st));
	st.ecm_configured = true;
	CHECK(vayu_usb_active_vid(&st) == 0x18d1u && vayu_usb_active_pid(&st) == 0xd00eu, "default VID:PID 18d1:d00e");
	vayu_usb_quiesce_soft(&st, true);
	CHECK(!st.ecm_configured && st.mux_resets == 0u, "default-off quiesce_soft does not touch USBMux");
}

static void
test_cmdline_file(const char *path)
{
	FILE *fp = fopen(path, "rb");
	CHECK(fp != NULL, "open mac13_f42_cmdline.txt");
	if (fp == NULL) {
		return;
	}
	char buf[8192];
	size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
	fclose(fp);
	buf[n] = '\0';

	vayu_cmdline_audit_t aud;
	bool ok = vayu_cmdline_audit(buf, &aud);
	CHECK(ok, "mac13_f42_cmdline.txt passes full F42 audit");
	CHECK(aud.within_hard_limit, "cmdline + 355B loader prefix < 4095");
	CHECK(aud.within_safe_limit, "cmdline + 355B loader prefix <= 3950");
	CHECK(aud.duplicate_keys == 0u, "0 duplicate keys in cmdline");
	CHECK(aud.has_required_f42_tokens, "all 29 required Aqua/GPU/Display/HID/USB/BCB/F42 tokens present");
	CHECK(!aud.has_forbidden_tokens, "0 forbidden tokens / secrets / gamepad flags");

	printf("  [cmdline] payload=%zu B, +355=%zu/4095 B (safe <=3950, margin=%zu B), tokens=%u, dups=%u\n",
	    aud.payload_len, aud.total_with_prefix, 4095u - aud.total_with_prefix,
	    aud.token_count, aud.duplicate_keys);
}

int
main(int argc, char **argv)
{
	const char *cmd_path = (argc > 1) ? argv[1] :
	    "/home/vlad/brawl2/f42-work/f42_08_mac13_aqua_desktop/mac13_f42_cmdline.txt";

	test_union_eof_bug_and_fix();
	test_row_stride_and_display_fix();
	test_usb_quiesce_reset();
	test_cmdline_file(cmd_path);

	printf("[test_f42_08_mac13] %llu checks, %llu failures\n",
	    (unsigned long long)g_checks, (unsigned long long)g_fails);
	return g_fails == 0 ? 0 : 1;
}
