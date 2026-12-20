#!/usr/bin/env python3
"""
apply_n09_i27_core.py -- Idempotent Round f38 (n09) patcher for iOS 27 (xnu12377 + arm64e userland).

Modules (all strictly opt-in, default OFF = 0, umbrella `vayu_i27_f38=1`, individual flags override):
  1. Power / Thermal (f37b port to i27_k, compatible with vayu_cpufreq_f33_logic.h):
     - vayu_cpufreq.c: vayu_l3_low=1, vayu_l3_hyst=1, vayu_ddr_off_vote=4096
       (guarded by uptime >= 90s, idle_passes >= 100, !vayu_camera_is_streaming(), !cf33 override)
     - vayu_pas.h + vayu_pas.c: vayu_glink_idle_ms (10ms on / 25ms off after 90s + 100 idle passes)
     - vayu_battery.c: vayu_chg_sdp_cap=1 (caps pure USB 2.0 SDP at 500 mA under vayu_chg_enable=1)
  2. App Store + Apple ID + WeatherKit (arm64e PAC + 8192 B bootargs + i27 bootstrap paths):
     - vayu_libmescal.m, vayu_sapd_wrap.c, vayu_mescal_logic.h, vayu_shim_support.h,
       vayu_mescal_weather.m, vayu_preboot.c
  3. Camera + Torch + Mic:
     - vayu_camera.h + vayu_camera.c: cam_fake_last_read refresh after src->start(),
       vayu_camera_is_streaming() export, vayu_cam_uw_fix=1 (OV8856), vayu_cam_imx582_ghold=1
  4. Touch ID (f37b port):
     - vayu_fp.h + vayu_fp.c + vayu_buttons.c: vayu_fp_btn_guard=2, vayu_fp_auth_settle=2,
       vayu_fp_qual_retry=1, vayu_fp_auth_owner=1, side power button suppression during Touch ID
     - MiniAppleBiometric.cpp: vayu_fp_biometrickit VAYU_FP_INFO ABI bridge for libhakios.bio.dylib
     - MiniAppleKeyStore.cpp (if present): vayu_bio_bfu_ok=1 -> unlockedOnce + gAKSNotifyState

Supports both flat kernel snapshot layout (ctx/i27_k) and full XNU tree layout (bsd/dev, bsd/sys,
iokit/Kernel). 100% idempotent: re-running reports [SKIP] and makes zero file modifications.
"""
import argparse
import os
import sys


def resolve_file(root, candidates):
    for rel in candidates:
        p = os.path.join(root, rel)
        if os.path.isfile(p):
            return p
    return None


def apply_edits(path, edits, dry_run=False):
    if path is None or not os.path.isfile(path):
        return (0, 0)
    src = open(path, "r", encoding="utf-8").read()
    cur = src
    applied = 0
    skipped = 0
    for tag, marker, old, new in edits:
        if marker not in new:
            raise RuntimeError(f"{path} [{tag}]: internal error: marker {marker!r} missing from replacement")
        if marker in cur:
            print(f"  [SKIP] {os.path.basename(path)} :: {tag} (already applied)")
            skipped += 1
            continue
        cnt = cur.count(old)
        if cnt != 1:
            raise RuntimeError(f"{path} [{tag}]: expected 1 anchor match, got {cnt}")
        nxt = cur.replace(old, new, 1)
        if (nxt.count("{") - nxt.count("}")) != (cur.count("{") - cur.count("}")):
            raise RuntimeError(f"{path} [{tag}]: brace balance mismatch!")
        cur = nxt
        applied += 1
        print(f"  [ OK ] {os.path.basename(path)} :: {tag}")
    if applied > 0 and not dry_run:
        open(path, "w", encoding="utf-8").write(cur)
    return (applied, skipped)


def patch_kernel(kroot, dry_run=False, aks_path=None):
    total_applied = 0
    total_skipped = 0

    def run(candidates, edits, required=True):
        nonlocal total_applied, total_skipped
        p = resolve_file(kroot, candidates)
        if p is None:
            if required:
                raise FileNotFoundError(f"Required file not found under {kroot}: {candidates}")
            print(f"  [INFO] optional file not present: {candidates[0]}")
            return
        a, s = apply_edits(p, edits, dry_run=dry_run)
        total_applied += a
        total_skipped += s

    print("== Module 1: Power / Thermal (i27_k) ==")
    # 1a. vayu_cpufreq.c
    run(["bsd/dev/vayu_cpufreq.c", "vayu_cpufreq.c"], [
        ("l3_hyst_struct_and_helpers",
         "/* n09-i27: l3_hyst */",
         "static struct {\n"
         "\tvm_offset_t base;\n"
         "\tuint32_t was, top;\n"
         "\tuint32_t rest;                          /* level 2's row: the firmware's, or the slowest if that was the top */\n"
         "\tuint32_t written;                       /* the row thermal_apply() last wrote */\n"
         "\tbool wrote, managed;\n"
         "} l3_raised;",
         "/* n09-i27: l3_hyst */\n"
         "static struct {\n"
         "\tvm_offset_t base;\n"
         "\tuint32_t was, top;\n"
         "\tuint32_t rest;                          /* level 2's row: the firmware's, or the slowest if that was the top */\n"
         "\tuint32_t written;                       /* the row thermal_apply() last wrote */\n"
         "\tbool wrote, managed;\n"
         "\tuint32_t pending_row;                   /* vayu_l3_hyst: row waiting to raise back to top */\n"
         "\tuint64_t pending_since_ns;\n"
         "\tbool pending_valid;\n"
         "} l3_raised;\n\n"
         "#define VAYU_L3_UP_HYST_MS 500\n"
         "static uint32_t gL3Hyst;\n"
         "static bool gL3HystRead;\n\n"
         "static void\n"
         "l3_hyst_configure(void)\n"
         "{\n"
         "\tuint32_t v = 0, f38 = 0;\n"
         "\tif (gL3HystRead) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tif (PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0) {\n"
         "\t\tv = 1;\n"
         "\t}\n"
         "\t(void)PE_parse_boot_argn(\"vayu_l3_hyst\", &v, sizeof(v));\n"
         "\tgL3Hyst = v;\n"
         "\tgL3HystRead = true;\n"
         "\tif (gL3Hyst != 0) {\n"
         "\t\ttell(\"cpufreq: vayu: L3 hysteresis on: down at once, up after %u ms (vayu_l3_hyst=1)\\n\",\n"
         "\t\t    VAYU_L3_UP_HYST_MS);\n"
         "\t}\n"
         "}\n\n"
         "static bool\n"
         "l3_should_write(uint32_t row)\n"
         "{\n"
         "\tuint64_t ns;\n"
         "\tif (l3_raised.base == 0) {\n"
         "\t\treturn false;\n"
         "\t}\n"
         "\tl3_hyst_configure();\n"
         "\tif (row == l3_raised.written) {\n"
         "\t\tl3_raised.pending_valid = false;\n"
         "\t\treturn false;\n"
         "\t}\n"
         "\tif (gL3Hyst != 0 && row == l3_raised.top) {\n"
         "\t\tabsolutetime_to_nanoseconds(mach_absolute_time(), &ns);\n"
         "\t\tif (!l3_raised.pending_valid || l3_raised.pending_row != row) {\n"
         "\t\t\tl3_raised.pending_row = row;\n"
         "\t\t\tl3_raised.pending_since_ns = ns;\n"
         "\t\t\tl3_raised.pending_valid = true;\n"
         "\t\t\treturn false;\n"
         "\t\t}\n"
         "\t\tif (ns - l3_raised.pending_since_ns < (uint64_t)VAYU_L3_UP_HYST_MS * NSEC_PER_MSEC) {\n"
         "\t\t\treturn false;\n"
         "\t\t}\n"
         "\t}\n"
         "\tl3_raised.wrote = true;\n"
         "\t*(volatile uint32_t *)(l3_raised.base + OSM_PERF_STATE) = row;\n"
         "\t__asm__ volatile (\"dsb sy\" ::: \"memory\");\n"
         "\tl3_raised.written = row;\n"
         "\tl3_raised.pending_valid = false;\n"
         "\treturn true;\n"
         "}"),

        ("raise_l3_low",
         "/* n09-i27: l3_low */",
         "\tl3_raised.base = base;\n"
         "\tl3_raised.was = l3_raised.rest = state;\n"
         "\tl3_raised.top = top.index;",
         "\t/* n09-i27: l3_low */\n"
         "\tl3_hyst_configure();\n"
         "\t{\n"
         "\t\tuint32_t l3_low = 0, f38 = 0;\n"
         "\t\tuint32_t l3_rest = state;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0) {\n"
         "\t\t\tl3_low = 1;\n"
         "\t\t}\n"
         "\t\t(void)PE_parse_boot_argn(\"vayu_l3_low\", &l3_low, sizeof(l3_low));\n"
         "\t\tif (l3_low != 0) {\n"
         "\t\t\tuint32_t l3_row[3], l3_khz[3];\n"
         "\t\t\tthermal_rows(base, rows, true, &top, l3_row, l3_khz);\n"
         "\t\t\tl3_rest = l3_row[2];\n"
         "\t\t\ttell(\"cpufreq: vayu: L3: vayu_l3_low=1: idle/rest row %u (%u MHz) instead of boot row %u (%u MHz)\\n\",\n"
         "\t\t\t    l3_rest, l3_khz[2] / 1000, state, now.khz / 1000);\n"
         "\t\t}\n"
         "\t\tl3_raised.base = base;\n"
         "\t\tl3_raised.was = state;\n"
         "\t\tl3_raised.rest = l3_rest;\n"
         "\t\tl3_raised.top = top.index;\n"
         "\t}"),

        ("ddr_dyn_struct",
         "/* n09-i27: ddr_dyn */",
         "#define VAYU_CMD_DB_PHYS        0x85f20000UL    /* mainline sm8150.dtsi; boot-arg vayu_cmd_db */",
         "#define VAYU_CMD_DB_PHYS        0x85f20000UL    /* mainline sm8150.dtsi; boot-arg vayu_cmd_db */\n\n"
         "/* n09-i27: ddr_dyn */\n"
         "extern bool vayu_camera_is_streaming(void) __attribute__((weak));\n"
         "extern bool vayu_cpufreq_f33_screen_overridden(void) __attribute__((weak));\n\n"
         "static struct {\n"
         "\tbool ready;\n"
         "\tvm_offset_t tcs;\n"
         "\tuint32_t mc0, sh0, acv;\n"
         "\tuint32_t active_vote;\n"
         "\tuint32_t off_vote;\n"
         "\tuint32_t current_vote;\n"
         "\tuint32_t idle_passes;\n"
         "} ddr_dyn;"),

        ("ddr_vote_and_helper",
         "/* n09-i27: ddr_apply_vote */",
         "\ttell(\"cpufreq: vayu: ddr: bandwidth vote %u on MC0/SH0 + ACV 0x8: %s\\n\", vote, done ? \"done\" : \"NO ANSWER\");\n"
         "\ttell(\"cpufreq: vayu: ddr: CMD_STATUS %#x %#x %#x\\n\", status[0], status[1], status[2]);\n}",
         "\ttell(\"cpufreq: vayu: ddr: bandwidth vote %u on MC0/SH0 + ACV 0x8: %s\\n\", vote, done ? \"done\" : \"NO ANSWER\");\n"
         "\ttell(\"cpufreq: vayu: ddr: CMD_STATUS %#x %#x %#x\\n\", status[0], status[1], status[2]);\n"
         "\t/* n09-i27: ddr_apply_vote */\n"
         "\tif (done) {\n"
         "\t\tuint32_t off_vote = 0, f38 = 0;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0) {\n"
         "\t\t\toff_vote = 4096;\n"
         "\t\t}\n"
         "\t\t(void)PE_parse_boot_argn(\"vayu_ddr_off_vote\", &off_vote, sizeof(off_vote));\n"
         "\t\tif (off_vote > 0 && off_vote < vote) {\n"
         "\t\t\tddr_dyn.tcs = tcs;\n"
         "\t\t\tddr_dyn.mc0 = mc0;\n"
         "\t\t\tddr_dyn.sh0 = sh0;\n"
         "\t\t\tddr_dyn.acv = acv;\n"
         "\t\t\tddr_dyn.active_vote = vote;\n"
         "\t\t\tddr_dyn.off_vote = off_vote;\n"
         "\t\t\tddr_dyn.current_vote = vote;\n"
         "\t\t\tddr_dyn.idle_passes = 0;\n"
         "\t\t\tddr_dyn.ready = true;\n"
         "\t\t\ttell(\"cpufreq: vayu: ddr: vayu_ddr_off_vote=%u armed (screen-off drops %u -> %u after 90s + 100 idle passes, camera-safe)\\n\",\n"
         "\t\t\t    off_vote, vote, off_vote);\n"
         "\t\t}\n"
         "\t}\n"
         "}\n\n"
         "static void\n"
         "ddr_apply_vote(uint32_t target)\n"
         "{\n"
         "\tuint32_t address[3], data[3], status[3] = { 0 };\n"
         "\tenum vayu_rsc_tcs_result held;\n"
         "\tbool done;\n"
         "\tif (!ddr_dyn.ready || target == ddr_dyn.current_vote || target == 0 || target > 0x3fff) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\taddress[0] = ddr_dyn.mc0;\n"
         "\taddress[1] = ddr_dyn.sh0;\n"
         "\taddress[2] = ddr_dyn.acv;\n"
         "\tdata[0] = BCM_VOTE(target, target);\n"
         "\tdata[1] = BCM_VOTE(target, target);\n"
         "\tdata[2] = BCM_VOTE(0, BCM_ACV_APPS);\n"
         "\theld = vayu_rsc_tcs_lock(\"cpufreq\");\n"
         "\tif (held == VAYU_RSC_TCS_FAILED) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tdone = rpmh_vote(ddr_dyn.tcs, address, data, 3, status);\n"
         "\tif (held == VAYU_RSC_TCS_HELD) {\n"
         "\t\tvayu_rsc_tcs_unlock();\n"
         "\t}\n"
         "\tif (done) {\n"
         "\t\tddr_dyn.current_vote = target;\n"
         "\t\ttell(\"cpufreq: vayu: ddr: dynamic vote -> %u\\n\", target);\n"
         "\t}\n"
         "}"),

        ("export_display_is_off",
         "/* n09-i27: vayu_cpufreq_display_is_off */",
         "static void\ndisplay_note(bool on)\n{\n"
         "\tif (!on && !governor.display_off) {\n"
         "\t\tgovernor.display_off_at = now_ns();\n"
         "\t}\n"
         "\tgovernor.display_off = !on;\n}",
         "/* n09-i27: vayu_cpufreq_display_is_off */\n"
         "static void\ndisplay_note(bool on)\n{\n"
         "\tif (!on && !governor.display_off) {\n"
         "\t\tgovernor.display_off_at = now_ns();\n"
         "\t}\n"
         "\tgovernor.display_off = !on;\n"
         "}\n\n"
         "bool\nvayu_cpufreq_display_is_off(void)\n{\n"
         "\treturn governor.display_off || vayu_display_is_off();\n"
         "}"),

        ("thermal_apply_l3_hyst",
         "/* n09-i27: l3_should_write */",
         "\t\trow = level == 2 ? l3_raised.rest : l3_raised.top;\n"
         "\t\tif (row != l3_raised.written) {\n"
         "\t\t\tl3_raised.wrote = true;\n"
         "\t\t\t*(volatile uint32_t *)(l3_raised.base + OSM_PERF_STATE) = row;\n"
         "\t\t\tl3_raised.written = row;\n"
         "\t\t\ttell(\"thermal: vayu: L3 -> row %u\\n\", row);\n"
         "\t\t}",
         "\t\t/* n09-i27: l3_should_write */\n"
         "\t\trow = level == 2 ? l3_raised.rest : l3_raised.top;\n"
         "\t\tif (l3_should_write(row)) {\n"
         "\t\t\ttell(\"thermal: vayu: L3 -> row %u\\n\", row);\n"
         "\t\t}"),

        ("screen_hold_ddr_safe_drop",
         "/* n09-i27: ddr_safe_drop */",
         "\t\t\tif (hold != governor.screen_hold) {\n"
         "\t\t\t\tgovernor.screen_hold = hold;\n"
         "\t\t\t\ttell(\"cpufreq: vayu: screen off hold %s\\n\", hold ? \"ON: the slowest rows while iOS has the display off\" :\n"
         "\t\t\t\t    \"off: the display is back\");\n"
         "\t\t\t}",
         "\t\t\tif (hold != governor.screen_hold) {\n"
         "\t\t\t\tgovernor.screen_hold = hold;\n"
         "\t\t\t\ttell(\"cpufreq: vayu: screen off hold %s\\n\", hold ? \"ON: the slowest rows while iOS has the display off\" :\n"
         "\t\t\t\t    \"off: the display is back\");\n"
         "\t\t\t}\n"
         "\t\t\t/* n09-i27: ddr_safe_drop */\n"
         "\t\t\tif (ddr_dyn.ready) {\n"
         "\t\t\t\tbool cam_busy = (vayu_camera_is_streaming != NULL && vayu_camera_is_streaming());\n"
         "\t\t\t\tbool f33_busy = (vayu_cpufreq_f33_screen_overridden != NULL && vayu_cpufreq_f33_screen_overridden());\n"
         "\t\t\t\tif (governor.screen_hold && !cam_busy && !f33_busy) {\n"
         "\t\t\t\t\tif (ddr_dyn.idle_passes < 1000) {\n"
         "\t\t\t\t\t\tddr_dyn.idle_passes++;\n"
         "\t\t\t\t\t}\n"
         "\t\t\t\t} else {\n"
         "\t\t\t\t\tddr_dyn.idle_passes = 0;\n"
         "\t\t\t\t}\n"
         "\t\t\t\tbool ddr_off = governor.screen_hold && !cam_busy && !f33_busy &&\n"
         "\t\t\t\t    now_ns() >= 90ULL * NSEC_PER_SEC && ddr_dyn.idle_passes >= 100;\n"
         "\t\t\t\tddr_apply_vote(ddr_off ? ddr_dyn.off_vote : ddr_dyn.active_vote);\n"
         "\t\t\t}"),
    ])

    # 1b. vayu_pas.h + vayu_pas.c (vayu_glink_idle_ms)
    run(["bsd/sys/vayu_pas.h", "vayu_pas.h"], [
        ("glink_tx_seq",
         "/* n09-i27: glink_tx_seq */",
         "\tvolatile bool thread_wanted, thread_runs;\n};",
         "\tvolatile bool thread_wanted, thread_runs;\n"
         "\tvolatile uint32_t tx_seq; /* n09-i27: glink_tx_seq */\n};"),
    ])

    run(["bsd/dev/vayu_pas.c", "vayu_pas.c"], [
        ("glink_put_tx_seq",
         "/* n09-i27: glink_put_tx_seq */",
         "\tvayu_smem_poke(g->descriptor + GLINK_OUR_HEAD, (head + padded) % g->ours_size);\n"
         "\tsettle();",
         "\tvayu_smem_poke(g->descriptor + GLINK_OUR_HEAD, (head + padded) % g->ours_size);\n"
         "\t__atomic_add_fetch(&g->tx_seq, 1, __ATOMIC_RELEASE); /* n09-i27: glink_put_tx_seq */\n"
         "\tsettle();"),

        ("glink_thread_idle_backoff",
         "/* n09-i27: glink_idle_backoff */",
         "static void\nglink_thread(void *parameter, __unused wait_result_t result)\n{\n"
         "\tstruct vayu_glink *g = parameter;\n"
         "\tstruct smp2p last;\n"
         "\tbool gave_up = false;\n\n"
         "\tbzero(&last, sizeof(last));\n"
         "\ttheir_words(g->rp, &last);\n"
         "\twhile (g->thread_wanted) {\n"
         "\t\tsleep_us(1000);\n"
         "\t\tsmp2p_poll(g->rp, &last, &gave_up);\n"
         "\t\tfor (;;) {",
         "/* n09-i27: glink_idle_backoff */\n"
         "extern bool vayu_cpufreq_display_is_off(void) __attribute__((weak));\n"
         "static int32_t glink_idle_ms_arg = -1;\n\n"
         "static void\nglink_thread(void *parameter, __unused wait_result_t result)\n{\n"
         "\tstruct vayu_glink *g = parameter;\n"
         "\tstruct smp2p last, prev;\n"
         "\tbool gave_up = false;\n"
         "\tuint32_t idle_passes = 0;\n"
         "\tuint32_t last_tx = __atomic_load_n(&g->tx_seq, __ATOMIC_ACQUIRE);\n\n"
         "\tif (glink_idle_ms_arg < 0) {\n"
         "\t\tuint32_t v = 0, f38 = 0;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0) {\n"
         "\t\t\tv = 10;\n"
         "\t\t}\n"
         "\t\t(void)PE_parse_boot_argn(\"vayu_glink_idle_ms\", &v, sizeof(v));\n"
         "\t\tif (v > 50) v = 50;\n"
         "\t\tglink_idle_ms_arg = (int32_t)v;\n"
         "\t}\n"
         "\tbzero(&last, sizeof(last));\n"
         "\ttheir_words(g->rp, &last);\n"
         "\twhile (g->thread_wanted) {\n"
         "\t\tuint32_t us = 1000;\n"
         "\t\tif (glink_idle_ms_arg > 1 && idle_passes >= 100 && now_us() >= 90ULL * 1000000ULL) {\n"
         "\t\t\tuint32_t ms = (uint32_t)glink_idle_ms_arg;\n"
         "\t\t\tbool disp_off = (vayu_cpufreq_display_is_off != NULL && vayu_cpufreq_display_is_off());\n"
         "\t\t\tif (disp_off && ms < 25) ms = 25;\n"
         "\t\t\tus = ms * 1000u;\n"
         "\t\t}\n"
         "\t\tsleep_us(us);\n"
         "\t\tprev = last;\n"
         "\t\tsmp2p_poll(g->rp, &last, &gave_up);\n"
         "\t\tbool active = (memcmp(&prev, &last, sizeof(last)) != 0);\n"
         "\t\tuint32_t cur_tx = __atomic_load_n(&g->tx_seq, __ATOMIC_ACQUIRE);\n"
         "\t\tif (cur_tx != last_tx) {\n"
         "\t\t\tlast_tx = cur_tx;\n"
         "\t\t\tactive = true;\n"
         "\t\t}\n"
         "\t\tfor (;;) {"),

        ("glink_thread_mark_active",
         "/* n09-i27: glink_rx_active */",
         "\t\t\tif (packet == NULL) {\n"
         "\t\t\t\tbreak;\n"
         "\t\t\t}\n"
         "\t\t\tif (from->input != NULL) {",
         "\t\t\tif (packet == NULL) {\n"
         "\t\t\t\tbreak;\n"
         "\t\t\t}\n"
         "\t\t\tactive = true; /* n09-i27: glink_rx_active */\n"
         "\t\t\tif (from->input != NULL) {"),

        ("glink_thread_update_idle",
         "/* n09-i27: glink_idle_count */",
         "\t\tif (g->tick != NULL) {\n"
         "\t\t\tg->tick(g->tick_context);\n"
         "\t\t}\n"
         "\t}",
         "\t\tif (g->tick != NULL) {\n"
         "\t\t\tg->tick(g->tick_context);\n"
         "\t\t}\n"
         "\t\t/* n09-i27: glink_idle_count */\n"
         "\t\tif (active) {\n"
         "\t\t\tidle_passes = 0;\n"
         "\t\t} else if (idle_passes < 1000) {\n"
         "\t\t\tidle_passes++;\n"
         "\t\t}\n"
         "\t}"),
    ])

    # 1c. vayu_battery.c (vayu_chg_sdp_cap=1)
    run(["bsd/dev/vayu_battery.c", "vayu_battery.c"], [
        ("chg_sdp_cap_field",
         "/* n09-i27: chg_sdp_cap_field */",
         "\tbool owner_said;                        /* the \"not ours\" line said */\n"
         "\tint smb_temp, conn_temp;                /* the last raw 0x160a / 0x1609 (-1: not read) */\n"
         "} chg;",
         "\tbool owner_said;                        /* the \"not ours\" line said */\n"
         "\tbool sdp_cap;                           /* n09-i27: chg_sdp_cap_field */\n"
         "\tint smb_temp, conn_temp;                /* the last raw 0x160a / 0x1609 (-1: not read) */\n"
         "} chg;"),

        ("chg_sdp_cap_gate",
         "/* n09-i27: chg_sdp_cap_gate */",
         "\tif (!plugged) {\n"
         "\t\twhy = \"no cable\";\n"
         "\t} else if (!charging) {\n"
         "\t\twhy = \"the charger is not in a charge phase\";\n"
         "\t} else {\n"
         "\t\twhy = chg_blocked();\n"
         "\t}",
         "\tif (!plugged) {\n"
         "\t\twhy = \"no cable\";\n"
         "\t} else if (!charging) {\n"
         "\t\twhy = \"the charger is not in a charge phase\";\n"
         "\t} else if (chg.sdp_cap && (apsd & 0x01) != 0 && (apsd & 0x0c) == 0) {\n"
         "\t\t/* n09-i27: chg_sdp_cap_gate */\n"
         "\t\twhy = \"pure USB SDP port capped at 500 mA (vayu_chg_sdp_cap=1)\";\n"
         "\t} else {\n"
         "\t\twhy = chg_blocked();\n"
         "\t}"),

        ("chg_sdp_cap_parse",
         "/* n09-i27: chg_sdp_cap_parse */",
         "\tchg.max_ma = (int)(((max_ma + CHG_STEP_MA / 2) / CHG_STEP_MA) * CHG_STEP_MA);\n"
         "\tchg.smb_temp = chg.conn_temp = -1;",
         "\tchg.max_ma = (int)(((max_ma + CHG_STEP_MA / 2) / CHG_STEP_MA) * CHG_STEP_MA);\n"
         "\t/* n09-i27: chg_sdp_cap_parse */\n"
         "\t{\n"
         "\t\tuint32_t sdp_cap = 0, f38 = 0;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0) {\n"
         "\t\t\tsdp_cap = 1;\n"
         "\t\t}\n"
         "\t\t(void)PE_parse_boot_argn(\"vayu_chg_sdp_cap\", &sdp_cap, sizeof(sdp_cap));\n"
         "\t\tchg.sdp_cap = (sdp_cap != 0);\n"
         "\t}\n"
         "\tchg.smb_temp = chg.conn_temp = -1;"),
    ])

    print("== Module 3: Camera + Torch + Mic (i27_k) ==")
    # 3a. vayu_camera.h
    run(["bsd/sys/vayu_camera.h", "vayu_camera.h"], [
        ("cam_is_streaming_decl",
         "/* n09-i27: vayu_camera_is_streaming */",
         "void vayu_camera_init(void);\nvoid vayu_camera_quiesce(void);",
         "void vayu_camera_init(void);\nvoid vayu_camera_quiesce(void);\n"
         "bool vayu_camera_is_streaming(void); /* n09-i27: vayu_camera_is_streaming */"),
    ])

    # 3b. vayu_camera.c
    run(["bsd/dev/vayu_camera.c", "vayu_camera.c"], [
        ("cam_n09_vars",
         "/* n09-i27: cam_vars */",
         "static uint32_t g_front_fix;            /* vayu_cam_front_fix=1: the front S5K3T2's own PLL and frame lengths */",
         "static uint32_t g_front_fix;            /* vayu_cam_front_fix=1: the front S5K3T2's own PLL and frame lengths */\n"
         "/* n09-i27: cam_vars */\n"
         "static uint32_t g_uw_fix;               /* vayu_cam_uw_fix=1: OV8856 exposure 0x3500..0x3502 + gain 0x3508..0x3509 */\n"
         "static uint32_t g_imx582_ghold;         /* vayu_cam_imx582_ghold=1: IMX582 0x0104 group-hold bank */\n"
         "static uint32_t g_start_idle_fix;       /* vayu_cam_start_idle_fix=1: refresh cam_fake_last_read after src->start() */\n"
         "static bool cam_ov_written;"),

        ("cam_ov_write_helper",
         "/* n09-i27: cam_ov_exposure */",
         "static void\ncam_front_fix(struct cam_bus *bus, const struct cam_sensor *s)",
         "/* n09-i27: cam_ov_exposure */\n"
         "static bool\n"
         "cam_ov_write_exposure(struct cam_bus *bus, const struct cam_sensor *s, uint32_t lines, uint32_t gain)\n"
         "{\n"
         "\tuint32_t exp20 = (lines << 4) & 0xfffffu;\n"
         "\tif (gain < 0x100u) gain = 0x100u;\n"
         "\tif (gain > 0x400u) gain = 0x400u;\n"
         "\treturn cam_i2c_write_reg(bus, s->addr7, 0x3500, 2, (uint16_t)((exp20 >> 16) & 0xffu), 1) &&\n"
         "\t    cam_i2c_write_reg(bus, s->addr7, 0x3501, 2, (uint16_t)((exp20 >> 8) & 0xffu), 1) &&\n"
         "\t    cam_i2c_write_reg(bus, s->addr7, 0x3502, 2, (uint16_t)(exp20 & 0xffu), 1) &&\n"
         "\t    cam_i2c_write_reg(bus, s->addr7, 0x3508, 2, (uint16_t)((gain >> 8) & 0x1fu), 1) &&\n"
         "\t    cam_i2c_write_reg(bus, s->addr7, 0x3509, 2, (uint16_t)(gain & 0xffu), 1);\n"
         "}\n\n"
         "static void\ncam_front_fix(struct cam_bus *bus, const struct cam_sensor *s)"),

        ("cam_uw_fix_session_start",
         "/* n09-i27: cam_uw_fix_start */",
         "\tif (real && !full && cfg->fixed_exposure) {\n"
         "\t\t/*\n"
         "\t\t * The ultrawide: its mode block set 0x3501/0x3502 (the exposure) and 0x3508/0x3509 (the\n"
         "\t\t * gain) itself, addresses the other two sensors do not use. Writing the SMIA pair here\n"
         "\t\t * would land on registers the OV8856 uses for something else, so nothing is written and\n"
         "\t\t * the log says what the frames carry.\n"
         "\t\t */\n"
         "\t\tprintf(\"vayu-camera: %s: exposure and gain are the mode block's own (0x3501/0x3508): \"\n"
         "\t\t    \"no 0x0202/0x0204 write for this sensor\\n\", s->name);",
         "\t/* n09-i27: cam_uw_fix_start */\n"
         "\tcam_ov_written = false;\n"
         "\tif (real && !full && cfg->fixed_exposure && g_uw_fix != 0) {\n"
         "\t\tuint16_t vts16 = 0;\n"
         "\t\tuint32_t vts = (cam_tab_reg16(&cam_tab[CAM_TAB_MODE], 0x380e, &vts16) && vts16 != 0) ? vts16 : 1246u;\n"
         "\t\tuint32_t lines = vts > 16u ? vts - 16u : vts;\n"
         "\t\tuint32_t gain = 0x400u;\n"
         "\t\tbool ok = cam_ov_write_exposure(&st->bus, s, lines, gain);\n"
         "\t\tprintf(\"vayu-camera: %s: vayu_cam_uw_fix=1: 0x3500..0x3502 <- %u lines, 0x3508..0x3509 <- %#x (vts %u): %s\\n\",\n"
         "\t\t    s->name, lines, gain, vts, ok ? \"acknowledged\" : \"NOT ACKNOWLEDGED\");\n"
         "\t\tif (ok) {\n"
         "\t\t\tcam_ov_written = true;\n"
         "\t\t}\n"
         "\t} else if (real && !full && cfg->fixed_exposure) {\n"
         "\t\tprintf(\"vayu-camera: %s: exposure and gain are the mode block's own (0x3501/0x3508): \"\n"
         "\t\t    \"no 0x0202/0x0204 write for this sensor\\n\", s->name);"),

        ("cam_real_ae_uw_and_ghold",
         "/* n09-i27: cam_real_ae_uw_ghold */",
         "\tif (cfg->fixed_exposure) {\n"
         "\t\t/* (the OV8856's exposure and gain are its mode block's: see cam_stream_up()) */\n"
         "\t\tlck_mtx_lock(&cam_fake_lock);\n"
         "\t\tcam_real_ask.pending = false;\n"
         "\t\tlck_mtx_unlock(&cam_fake_lock);\n"
         "\t\tif (!cam_fake_exposure_said) {\n"
         "\t\t\tprintf(\"vayu-camera: step 6: %s: exposure commands ignored: the mode block's own \"\n"
         "\t\t\t    \"0x3501/0x3508\\n\", s->name);\n"
         "\t\t\tcam_fake_exposure_said = true;\n"
         "\t\t}\n"
         "\t\treturn;\n"
         "\t}",
         "\t/* n09-i27: cam_real_ae_uw_ghold */\n"
         "\tif (cfg->fixed_exposure && g_uw_fix == 0) {\n"
         "\t\tlck_mtx_lock(&cam_fake_lock);\n"
         "\t\tcam_real_ask.pending = false;\n"
         "\t\tlck_mtx_unlock(&cam_fake_lock);\n"
         "\t\tif (!cam_fake_exposure_said) {\n"
         "\t\t\tprintf(\"vayu-camera: step 6: %s: exposure commands ignored: the mode block's own \"\n"
         "\t\t\t    \"0x3501/0x3508\\n\", s->name);\n"
         "\t\t\tcam_fake_exposure_said = true;\n"
         "\t\t}\n"
         "\t\treturn;\n"
         "\t}"),

        ("cam_real_ae_write_path",
         "/* n09-i27: cam_real_ae_write */",
         "\tcode = cam_real_gain_code(cfg, s, gain);\n"
         "\tok = cam_i2c_write_reg(&cam_real_stream.bus, cam_real_stream.s->addr7, 0x0202, 2, (uint16_t)lines, 2) &&\n"
         "\t    cam_i2c_write_reg(&cam_real_stream.bus, cam_real_stream.s->addr7, 0x0204, 2, (uint16_t)code, 2);",
         "\t/* n09-i27: cam_real_ae_write */\n"
         "\tif (cfg->fixed_exposure && g_uw_fix != 0) {\n"
         "\t\tcode = gain;\n"
         "\t\tok = cam_ov_write_exposure(&cam_real_stream.bus, cam_real_stream.s, lines, gain);\n"
         "\t\tif (ok) {\n"
         "\t\t\tcam_ov_written = true;\n"
         "\t\t}\n"
         "\t} else {\n"
         "\t\tbool ghold = (g_imx582_ghold != 0 && cfg == &cam_streams[0]);\n"
         "\t\tcode = cam_real_gain_code(cfg, s, gain);\n"
         "\t\tok = !ghold || cam_i2c_write_reg(&cam_real_stream.bus, cam_real_stream.s->addr7, 0x0104, 1, 1, 1);\n"
         "\t\tok = ok && cam_i2c_write_reg(&cam_real_stream.bus, cam_real_stream.s->addr7, 0x0202, 2, (uint16_t)lines, 2) &&\n"
         "\t\t    cam_i2c_write_reg(&cam_real_stream.bus, cam_real_stream.s->addr7, 0x0204, 2, (uint16_t)code, 2);\n"
         "\t\tif (ghold) {\n"
         "\t\t\tok = cam_i2c_write_reg(&cam_real_stream.bus, cam_real_stream.s->addr7, 0x0104, 1, 0, 1) && ok;\n"
         "\t\t}\n"
         "\t}"),

        ("cam_fake_last_read_after_start_and_export",
         "/* n09-i27: cam_start_idle_fix */",
         "\tif (!src->start(s, lines, gain, frame_lines)) {\n"
         "\t\tfailed = true;\n"
         "\t\tcam_fake_failed_why = \"the bring-up failed\";\n"
         "\t}\n\n"
         "\twhile (!failed && cam_fake_open && cam_fake_switch_to == 0 && !cam_fake_broken) {",
         "\tif (!src->start(s, lines, gain, frame_lines)) {\n"
         "\t\tfailed = true;\n"
         "\t\tcam_fake_failed_why = \"the bring-up failed\";\n"
         "\t} else if (g_start_idle_fix != 0) {\n"
         "\t\t/* n09-i27: cam_start_idle_fix */ /* refresh idle timer AFTER slow sensor bring-up */\n"
         "\t\tlck_mtx_lock(&cam_fake_lock);\n"
         "\t\tcam_fake_last_read = cam_fake_ms();\n"
         "\t\tlck_mtx_unlock(&cam_fake_lock);\n"
         "\t}\n\n"
         "\twhile (!failed && cam_fake_open && cam_fake_switch_to == 0 && !cam_fake_broken) {"),

        ("cam_is_streaming_fn",
         "/* n09-i27: cam_is_streaming_fn */",
         "static uint64_t\ncam_fake_ms(void)",
         "/* n09-i27: cam_is_streaming_fn */\n"
         "bool\n"
         "vayu_camera_is_streaming(void)\n"
         "{\n"
         "\treturn cam_fake_streaming;\n"
         "}\n\n"
         "static uint64_t\ncam_fake_ms(void)"),

        ("cam_parse_n09_args",
         "/* n09-i27: cam_parse_args */",
         "\tPE_parse_boot_argn(\"vayu_cam_front_fix\", &g_front_fix, sizeof(g_front_fix));\n"
         "\tPE_parse_boot_argn(\"vayu_cam_front_orient\", &g_front_orient, sizeof(g_front_orient));",
         "\t/* n09-i27: cam_parse_args */\n"
         "\t{\n"
         "\t\tuint32_t f38 = 0;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0) {\n"
         "\t\t\tg_start_idle_fix = 1;\n"
         "\t\t\tg_uw_fix = 1;\n"
         "\t\t\tg_front_fix = 1;\n"
         "\t\t\tg_imx582_ghold = 1;\n"
         "\t\t}\n"
         "\t}\n"
         "\tPE_parse_boot_argn(\"vayu_cam_start_idle_fix\", &g_start_idle_fix, sizeof(g_start_idle_fix));\n"
         "\tPE_parse_boot_argn(\"vayu_cam_uw_fix\", &g_uw_fix, sizeof(g_uw_fix));\n"
         "\tPE_parse_boot_argn(\"vayu_cam_imx582_ghold\", &g_imx582_ghold, sizeof(g_imx582_ghold));\n"
         "\tPE_parse_boot_argn(\"vayu_cam_front_fix\", &g_front_fix, sizeof(g_front_fix));\n"
         "\tPE_parse_boot_argn(\"vayu_cam_front_orient\", &g_front_orient, sizeof(g_front_orient));"),
    ])

    print("== Module 4: Touch ID (i27_k) ==")
    # 4a. vayu_fp.h
    run(["bsd/sys/vayu_fp.h", "vayu_fp.h"], [
        ("fp_btn_guard_decl",
         "/* n09-i27: vayu_fp_btn_guard_active */",
         "extern int vayu_fp_get_status(struct vayu_fp_status *out);",
         "extern int vayu_fp_get_status(struct vayu_fp_status *out);\n"
         "extern bool vayu_fp_btn_guard_active(void); /* n09-i27: vayu_fp_btn_guard_active */"),
    ])

    # 4b. vayu_fp.c
    run(["bsd/dev/vayu_fp.c", "vayu_fp.c"], [
        ("fp_irq_stamp_guard",
         "/* n09-i27: fp_btn_guard */",
         "static void\nfp_irq_thread(__unused void *parameter, __unused wait_result_t result)\n{\n"
         "\twhile (!fp_irq_stop) {\n"
         "\t\tbool level = (*(volatile uint32_t *)(fp_irq_pin + TLMM_IO_OFF) & TLMM_IO_IN) != 0;\n\n"
         "\t\tif (level != fp_irq_level) {\n"
         "\t\t\tfp_irq_level = level;\n"
         "\t\t\tnote(\"interrupt line is now %s\\n\", level ? \"high\" : \"low\");\n"
         "\t\t\tfp_event_post(VAYU_FP_EVENT_IRQ, level ? 1 : 0, NULL, 0);\n"
         "\t\t}\n"
         "\t\tdelay_for_interval(fp_irq_poll, NSEC_PER_MSEC);\n"
         "\t}\n}",
         "/* n09-i27: fp_btn_guard */\n"
         "static uint32_t fp_btn_guard;\n"
         "static uint32_t fp_auth_settle;\n"
         "static uint32_t fp_qual_retry;\n"
         "static uint32_t fp_auth_owner_on;\n"
         "static volatile uint64_t fp_enroll_guard_until_us;\n"
         "static volatile uint64_t fp_auth_guard_until_us;\n\n"
         "static uint64_t\n"
         "fp_guard_now_us(void)\n"
         "{\n"
         "\tuint64_t ns = 0;\n"
         "\tabsolutetime_to_nanoseconds(mach_absolute_time(), &ns);\n"
         "\treturn ns / 1000ULL;\n"
         "}\n\n"
         "bool\n"
         "vayu_fp_btn_guard_active(void)\n"
         "{\n"
         "\tuint64_t now;\n"
         "\tif (fp_btn_guard == 0) {\n"
         "\t\treturn false;\n"
         "\t}\n"
         "\tnow = fp_guard_now_us();\n"
         "\tif (fp_enroll_guard_until_us != 0 && now < fp_enroll_guard_until_us) {\n"
         "\t\treturn true;\n"
         "\t}\n"
         "\tif (fp_btn_guard >= 2 && fp_auth_guard_until_us != 0 && now < fp_auth_guard_until_us) {\n"
         "\t\treturn true;\n"
         "\t}\n"
         "\treturn false;\n"
         "}\n\n"
         "static void\nfp_irq_thread(__unused void *parameter, __unused wait_result_t result)\n{\n"
         "\twhile (!fp_irq_stop) {\n"
         "\t\tbool level = (*(volatile uint32_t *)(fp_irq_pin + TLMM_IO_OFF) & TLMM_IO_IN) != 0;\n\n"
         "\t\tif (level != fp_irq_level) {\n"
         "\t\t\tfp_irq_level = level;\n"
         "\t\t\tif (level && fp_btn_guard >= 2) {\n"
         "\t\t\t\tfp_auth_guard_until_us = fp_guard_now_us() + 700000ULL;\n"
         "\t\t\t}\n"
         "\t\t\tnote(\"interrupt line is now %s\\n\", level ? \"high\" : \"low\");\n"
         "\t\t\tfp_event_post(VAYU_FP_EVENT_IRQ, level ? 1 : 0, NULL, 0);\n"
         "\t\t}\n"
         "\t\tdelay_for_interval(fp_irq_poll, NSEC_PER_MSEC);\n"
         "\t}\n}"),

        ("fp_parse_f38_args",
         "/* n09-i27: fp_parse_args */",
         "\t(void)PE_parse_boot_argn(\"vayu_fp_dummy\", &fp_dummy, sizeof(fp_dummy));",
         "\t(void)PE_parse_boot_argn(\"vayu_fp_dummy\", &fp_dummy, sizeof(fp_dummy));\n"
         "\t/* n09-i27: fp_parse_args */\n"
         "\t{\n"
         "\t\tuint32_t f38 = 0;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0) {\n"
         "\t\t\tfp_auth_settle = 2;\n"
         "\t\t\tfp_auth_owner_on = 1;\n"
         "\t\t\tfp_btn_guard = 2;\n"
         "\t\t\tfp_qual_retry = 1;\n"
         "\t\t}\n"
         "\t}\n"
         "\t(void)PE_parse_boot_argn(\"vayu_fp_auth_settle\", &fp_auth_settle, sizeof(fp_auth_settle));\n"
         "\t(void)PE_parse_boot_argn(\"vayu_fp_auth_owner\", &fp_auth_owner_on, sizeof(fp_auth_owner_on));\n"
         "\t(void)PE_parse_boot_argn(\"vayu_fp_btn_guard\", &fp_btn_guard, sizeof(fp_btn_guard));\n"
         "\t(void)PE_parse_boot_argn(\"vayu_fp_qual_retry\", &fp_qual_retry, sizeof(fp_qual_retry));"),
    ])

    # 4c. vayu_buttons.c (suppress side power button during Touch ID enroll/auth guard window)
    run(["bsd/dev/vayu_buttons.c", "vayu_buttons.c"], [
        ("buttons_fp_guard",
         "/* n09-i27: buttons_fp_guard */",
         "extern bool (*hakios_display_power)(bool on);    /* vayu_wled.c's (vayu_wled=2), for buttons_wake */",
         "extern bool (*hakios_display_power)(bool on);    /* vayu_wled.c's (vayu_wled=2), for buttons_wake */\n"
         "extern bool vayu_fp_btn_guard_active(void) __attribute__((weak)); /* n09-i27: buttons_fp_guard */"),

        ("buttons_fp_guard_check",
         "/* n09-i27: buttons_fp_guard_check */",
         "\tvayu_touch_post(pressed ? VAYU_BUTTON_DOWN : VAYU_BUTTON_UP, b->record, 0, 0, now);",
         "\t/* n09-i27: buttons_fp_guard_check */\n"
         "\tif (b == &power && vayu_fp_btn_guard_active != NULL && vayu_fp_btn_guard_active()) {\n"
         "\t\tprintf(\"VAYU BUTTONS: %s %s suppressed by vayu_fp_btn_guard\\n\", b->name, pressed ? \"press\" : \"release\");\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tvayu_touch_post(pressed ? VAYU_BUTTON_DOWN : VAYU_BUTTON_UP, b->record, 0, 0, now);"),
    ])

    # 4d. MiniAppleBiometric.cpp (VAYU_FP_INFO ABI bridge for libhakios.bio.dylib)
    run(["iokit/Kernel/arm/MiniAppleBiometric.cpp", "iokit/Kernel/MiniAppleBiometric.cpp", "MiniAppleBiometric.cpp"], [
        ("bio_vfp1_abi_bridge",
         "/* n09-i27: bio_vfp1_abi */",
         "\tcase kABSGetStatus:\n"
         "\t\tif (vayu_fp_get_status(&status) != 0) {\n"
         "\t\t\tresult = kIOReturnNotReady;\n"
         "\t\t\tbreak;\n"
         "\t\t}\n"
         "\t\tif (args->structureOutputDescriptor != NULL ?\n"
         "\t\t    args->structureOutputDescriptor->getLength() != sizeof(status) :\n"
         "\t\t    args->structureOutputSize != sizeof(status)) {\n"
         "\t\t\t/* Apple's own layout is not in this tree: another size is refused, not guessed at */\n"
         "\t\t\tresult = kIOReturnBadArgument;\n"
         "\t\t\tbreak;\n"
         "\t\t}\n"
         "\t\targs->scalarOutputCount = 0;\n"
         "\t\tresult = abs_struct_out(args, &status, sizeof(status));\n"
         "\t\tbreak;",
         "\tcase kABSGetStatus: {\n"
         "\t\t/* n09-i27: bio_vfp1_abi */ /* optional VFP1 vayu_fp_info bridge for libhakios.bio.dylib */\n"
         "\t\tstruct vayu_fp_info_vfp1 {\n"
         "\t\t\tuint32_t magic, version, level, ready, flags, max_fingers, enrolled, sample_bytes;\n"
         "\t\t\tuint64_t transfers, faults;\n"
         "\t\t\tuint32_t chip_id, ta_version;\n"
         "\t\t\tchar     detail[64];\n"
         "\t\t};\n"
         "\t\tuint64_t out_len = abs_struct_out_length(args);\n"
         "\t\tuint32_t bk = 0, f38 = 0;\n"
         "\t\tif (vayu_fp_get_status(&status) != 0) {\n"
         "\t\t\tresult = kIOReturnNotReady;\n"
         "\t\t\tbreak;\n"
         "\t\t}\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0) {\n"
         "\t\t\tbk = 2;\n"
         "\t\t}\n"
         "\t\t(void)PE_parse_boot_argn(\"vayu_fp_biometrickit\", &bk, sizeof(bk));\n"
         "\t\tif (bk != 0 && out_len == sizeof(struct vayu_fp_info_vfp1)) {\n"
         "\t\t\tstruct vayu_fp_info_vfp1 info;\n"
         "\t\t\tmemset(&info, 0, sizeof(info));\n"
         "\t\t\tinfo.magic = 0x31504656u;\n"
         "\t\t\tinfo.version = 1u;\n"
         "\t\t\tinfo.level = status.level;\n"
         "\t\t\tinfo.ready = (status.flags & VAYU_FP_FLAG_SE_READY) != 0 ? 1u : 0u;\n"
         "\t\t\tinfo.flags = ((status.flags & VAYU_FP_FLAG_SE_READY) != 0 ? 0x1u : 0u) |\n"
         "\t\t\t    ((status.flags & VAYU_FP_FLAG_QSEE) != 0 ? 0x6u : 0u) |\n"
         "\t\t\t    ((status.flags & VAYU_FP_FLAG_IRQ_POLL) != 0 ? 0x8u : 0u);\n"
         "\t\t\tinfo.max_fingers = 5u;\n"
         "\t\t\tinfo.transfers = status.xfers;\n"
         "\t\t\tsnprintf(info.detail, sizeof(info.detail), \"i27-vfp1 level=%u\", status.level);\n"
         "\t\t\targs->scalarOutputCount = 0;\n"
         "\t\t\tresult = abs_struct_out(args, &info, sizeof(info));\n"
         "\t\t\tbreak;\n"
         "\t\t}\n"
         "\t\tif (out_len != sizeof(status)) {\n"
         "\t\t\tresult = kIOReturnBadArgument;\n"
         "\t\t\tbreak;\n"
         "\t\t}\n"
         "\t\targs->scalarOutputCount = 0;\n"
         "\t\tresult = abs_struct_out(args, &status, sizeof(status));\n"
         "\t\tbreak;\n"
         "\t}"),
    ])

    # 4e. MiniAppleKeyStore.cpp (optional -- in iokit/Kernel/MiniAppleKeyStore.cpp on XNU tree)
    aks_candidates = [aks_path] if aks_path else [
        "iokit/Kernel/MiniAppleKeyStore.cpp",
        "MiniAppleKeyStore.cpp",
    ]
    aks_file = aks_path if (aks_path and os.path.isfile(aks_path)) else resolve_file(kroot, aks_candidates)
    if aks_file:
        src = open(aks_file, "r", encoding="utf-8").read()
        if "/* n09-i27: aks_bfu_ok */" in src:
            print(f"  [SKIP] {os.path.basename(aks_file)} :: aks_bfu_ok (already applied)")
            total_skipped += 1
        elif 'PE_parse_boot_argn("vayu_f37"' in src and "gAKSNotifyState = true;" in src:
            # Already has f37b pattern; extend umbrella to also accept vayu_i27_f38=1
            a, s = apply_edits(aks_file, [
                ("aks_bfu_f38_umbrella",
                 "/* n09-i27: aks_bfu_ok */",
                 '\t\tuint32_t bioBfuOk = 0, f37 = 0;\n'
                 '\t\tif (PE_parse_boot_argn("vayu_f37", &f37, sizeof(f37)) && f37 != 0) bioBfuOk = 1;\n'
                 '\t\tPE_parse_boot_argn("vayu_bio_bfu_ok", &bioBfuOk, sizeof(bioBfuOk));',
                 '\t\t/* n09-i27: aks_bfu_ok */\n'
                 '\t\tuint32_t bioBfuOk = 0, f37 = 0, f38 = 0;\n'
                 '\t\tif ((PE_parse_boot_argn("vayu_f37", &f37, sizeof(f37)) && f37 != 0) ||\n'
                 '\t\t    (PE_parse_boot_argn("vayu_i27_f38", &f38, sizeof(f38)) && f38 != 0)) bioBfuOk = 1;\n'
                 '\t\tPE_parse_boot_argn("vayu_bio_bfu_ok", &bioBfuOk, sizeof(bioBfuOk));'),
            ], dry_run=dry_run)
            total_applied += a
            total_skipped += s
        elif "\t\tgKS.locked = true;\n\t\tgKS.unlockedOnce = false;" in src:
            a, s = apply_edits(aks_file, [
                ("aks_bfu_fresh",
                 "/* n09-i27: aks_bfu_ok */",
                 "\t\tgKS.locked = true;\n"
                 "\t\tgKS.unlockedOnce = false;",
                 "\t\t/* n09-i27: aks_bfu_ok */\n"
                 "\t\tgKS.locked = true;\n"
                 "\t\tuint32_t bioBfuOk = 0, f38 = 0;\n"
                 "\t\tif (PE_parse_boot_argn(\"vayu_i27_f38\", &f38, sizeof(f38)) && f38 != 0) bioBfuOk = 1;\n"
                 "\t\tPE_parse_boot_argn(\"vayu_bio_bfu_ok\", &bioBfuOk, sizeof(bioBfuOk));\n"
                 "\t\tgKS.unlockedOnce = (bioBfuOk != 0 && bioUnlockEnabled());\n"
                 "\t\tif (gKS.unlockedOnce) {\n"
                 "\t\t\tgAKSNotifyState = true;\n"
                 "\t\t}"),
            ], dry_run=dry_run)
            total_applied += a
            total_skipped += s
        else:
            print(f"  [INFO] {aks_file}: unexpected MiniAppleKeyStore layout (no matching anchor)")
    else:
        print("  [INFO] MiniAppleKeyStore.cpp not present in kernel root (pass --aks-file to patch)")

    return (total_applied, total_skipped)


def patch_userland(uroot, dry_run=False):
    total_applied = 0
    total_skipped = 0

    def run(candidates, edits):
        nonlocal total_applied, total_skipped
        p = resolve_file(uroot, candidates)
        if p is None:
            print(f"  [INFO] userland file not present under {uroot}: {candidates[0]}")
            return
        a, s = apply_edits(p, edits, dry_run=dry_run)
        total_applied += a
        total_skipped += s

    print("== Module 2: App Store + Apple ID + WeatherKit + Preboot (arm64e userland) ==")
    # 2a. vayu_libmescal.m (8192 B bootargs + fairplayd.H2 guard + objc_lookUpClass)
    run(["f11b_store/vayu_libmescal.m", "vayu_libmescal.m"], [
        ("mescal_bootargs_8192_and_fairplay_guard",
         "/* n09-i27: mescal_arm64e_bootargs */",
         "\tchar bootargs[1024];\n"
         "\tvayu_read_bootargs(bootargs, sizeof(bootargs));\n"
         "\tg_policy = vayu_sapd_policy(bootargs);",
         "\t/* n09-i27: mescal_arm64e_bootargs */\n"
         "\tif (strcmp(g_prog, \"fairplayd.H2\") == 0 || strcmp(g_prog, \"fairplaydeviceidentityd\") == 0) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tchar bootargs[8192];\n"
         "\tvayu_read_bootargs(bootargs, sizeof(bootargs));\n"
         "\tg_policy = vayu_sapd_policy(bootargs);"),

        ("mescal_lookup_class_safe",
         "/* n09-i27: mescal_lookup_class */",
         "static IMP\nvayu_hook_method(const char *class_name, const char *selector, IMP replacement)\n{\n"
         "\tClass cls = objc_getClass(class_name);\n"
         "\tif (cls == Nil) {\n"
         "\t\treturn NULL;\n"
         "\t}\n"
         "\tMethod m = class_getInstanceMethod(cls, sel_registerName(selector));\n"
         "\tif (m == NULL) {\n"
         "\t\treturn NULL;\n"
         "\t}\n"
         "\treturn method_setImplementation(m, replacement);\n"
         "}\n\n"
         "static IMP\nvayu_hook_class_method(const char *class_name, const char *selector, IMP replacement)\n{\n"
         "\tClass cls = objc_getClass(class_name);",
         "/* n09-i27: mescal_lookup_class */\n"
         "static IMP\nvayu_hook_method(const char *class_name, const char *selector, IMP replacement)\n{\n"
         "\tClass cls = objc_lookUpClass(class_name);\n"
         "\tif (cls == Nil) {\n"
         "\t\treturn NULL;\n"
         "\t}\n"
         "\tMethod m = class_getInstanceMethod(cls, sel_registerName(selector));\n"
         "\tif (m == NULL) {\n"
         "\t\treturn NULL;\n"
         "\t}\n"
         "\treturn method_setImplementation(m, replacement);\n"
         "}\n\n"
         "static IMP\nvayu_hook_class_method(const char *class_name, const char *selector, IMP replacement)\n{\n"
         "\tClass cls = objc_lookUpClass(class_name);"),
    ])

    # 2b. vayu_sapd_wrap.c (8192 B bootargs)
    run(["f11b_store/vayu_sapd_wrap.c", "vayu_sapd_wrap.c"], [
        ("sapd_wrap_bootargs_8192",
         "/* n09-i27: sapd_wrap_8192 */",
         "\tchar bootargs[1024];\n"
         "\tvayu_bootargs(bootargs, sizeof(bootargs));",
         "\t/* n09-i27: sapd_wrap_8192 */\n"
         "\tchar bootargs[8192];\n"
         "\tvayu_bootargs(bootargs, sizeof(bootargs));"),
    ])

    # 2c. vayu_mescal_logic.h (/private/bootstrap/bin/sapd.real + /private/bootstrap/share/sapd)
    run(["f11b_store/vayu_mescal_logic.h", "vayu_mescal_logic.h"], [
        ("mescal_logic_i27_bootstrap_real",
         "/* n09-i27: bootstrap_sapd_real */",
         "\tstatic const char *fixed[] = {\n"
         "\t\t\"/redwood/bin/sapd.real\",\n"
         "\t\t\"/hakios/bin/sapd.real\",\n"
         "\t\t\"/var/local/sapd/sapd-ios.real\",\n"
         "\t};",
         "\t/* n09-i27: bootstrap_sapd_real */\n"
         "\tstatic const char *fixed[] = {\n"
         "\t\t\"/private/bootstrap/bin/sapd.real\",\n"
         "\t\t\"/redwood/bin/sapd.real\",\n"
         "\t\t\"/hakios/bin/sapd.real\",\n"
         "\t\t\"/var/local/sapd/sapd-ios.real\",\n"
         "\t};"),

        ("mescal_logic_i27_bootstrap_home",
         "/* n09-i27: bootstrap_sapd_home */",
         "\tstatic const char *fixed[] = {\n"
         "\t\t\"/redwood/share/sapd\",\n"
         "\t\t\"/hakios/share/sapd\",\n"
         "\t\t\"/private/var/sapd-home\",\n"
         "\t\t\"/var/local/sapd/sapd-home\",\n"
         "\t};",
         "\t/* n09-i27: bootstrap_sapd_home */\n"
         "\tstatic const char *fixed[] = {\n"
         "\t\t\"/private/bootstrap/share/sapd\",\n"
         "\t\t\"/redwood/share/sapd\",\n"
         "\t\t\"/hakios/share/sapd\",\n"
         "\t\t\"/private/var/sapd-home\",\n"
         "\t\t\"/var/local/sapd/sapd-home\",\n"
         "\t};"),
    ])

    # 2d. vayu_shim_support.h (8192 B bootargs)
    run(["f11b_compat/vayu_shim_support.h", "vayu_shim_support.h"], [
        ("shim_support_bootargs_8192",
         "/* n09-i27: shim_8192 */",
         "\tchar bootargs[4096];\n"
         "\tsize_t size = sizeof(bootargs) - 1;",
         "\t/* n09-i27: shim_8192 */\n"
         "\tchar bootargs[8192];\n"
         "\tsize_t size = sizeof(bootargs) - 1;"),
    ])

    # 2e. vayu_mescal_weather.m (arm64e PAC-safe AMSPromise call + fairplayd.H2 guard + objc_lookUpClass)
    run(["vayu_mescal_weather.m"], [
        ("weather_pac_safe_promise",
         "/* n09-i27: weather_pac_promise */",
         "\tClass promise_class = objc_getClass(\"AMSPromise\");\n"
         "\tSEL make = sel_registerName(\"promiseWithResult:\");\n"
         "\t/*\n"
         "\t * (AMSPromise is nobody's declared class here: it is soft, looked up and sent to through its own\n"
         "\t * IMP, so that this library loads -- and does nothing -- in a process without it.)\n"
         "\t */\n"
         "\tIMP make_imp = promise_class != Nil ? class_getMethodImplementation(object_getClass((id)promise_class), make) : NULL;\n\n"
         "\tif (signature.length > 0 && make_imp != NULL) {\n"
         "\t\tid promise = ((id (*)(id, SEL, id))make_imp)((id)promise_class, make, signature);",
         "\t/* n09-i27: weather_pac_promise */ /* PAC-safe objc_msgSend + respondsToSelector check */\n"
         "\tClass promise_class = objc_lookUpClass(\"AMSPromise\");\n"
         "\tSEL make = sel_registerName(\"promiseWithResult:\");\n\n"
         "\tif (signature.length > 0 && promise_class != Nil && [promise_class respondsToSelector:make]) {\n"
         "\t\tid promise = ((id (*)(id, SEL, id))objc_msgSend)((id)promise_class, make, signature);"),

        ("weather_fairplay_guard",
         "/* n09-i27: weather_fairplay_guard */",
         "\tif (!boot_arg(\"vayu_weather_mescal\")) {\n"
         "\t\treturn;                 /* (default 0: nothing of this is on) */\n"
         "\t}",
         "\t/* n09-i27: weather_fairplay_guard */\n"
         "\tif (name != NULL && (strcmp(name, \"fairplayd.H2\") == 0 || strcmp(name, \"fairplaydeviceidentityd\") == 0)) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tif (!boot_arg(\"vayu_weather_mescal\")) {\n"
         "\t\treturn;                 /* (default 0: nothing of this is on) */\n"
         "\t}"),
    ])

    # 2f. vayu_preboot.c (optional root spawner for /private/bootstrap/bin/sapd behind vayu_sapd27=1)
    run(["f33/vayu_preboot.c", "vayu_preboot.c"], [
        ("preboot_sapd_defines",
         "/* n09-i27: preboot_sapd */",
         "#define SWEETD_MARKER_PATH  \"/tmp/.sweetd_started\"\n"
         "#define SWEETD_BIN_PATH     \"/private/bootstrap/bin/sweetd\"",
         "#define SWEETD_MARKER_PATH  \"/tmp/.sweetd_started\"\n"
         "#define SWEETD_BIN_PATH     \"/private/bootstrap/bin/sweetd\"\n"
         "/* n09-i27: preboot_sapd */\n"
         "#define SAPD_MARKER_PATH    \"/tmp/.sapd_started\"\n"
         "#define SAPD_BIN_PATH       \"/private/bootstrap/bin/sapd\""),

        ("preboot_spawn_sapd_fn",
         "/* n09-i27: preboot_maybe_spawn_sapd */",
         "static void preboot_mkdir_chmod(const char *path, mode_t mode)",
         "/* n09-i27: preboot_maybe_spawn_sapd */\n"
         "static void preboot_maybe_spawn_sapd(const char *bootargs)\n"
         "{\n"
         "    if (!vmc_bootarg_on(bootargs, \"vayu_sapd27\") && !vmc_bootarg_on(bootargs, \"vayu_i27_f38\")) return;\n"
         "    if (geteuid() != 0) return;\n"
         "    int mfd = open(SAPD_MARKER_PATH, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);\n"
         "    if (mfd < 0) return;\n"
         "    if (access(SAPD_BIN_PATH, X_OK) != 0) {\n"
         "        close(mfd);\n"
         "        unlink(SAPD_MARKER_PATH);\n"
         "        return;\n"
         "    }\n"
         "    pid_t pid = fork();\n"
         "    if (pid < 0) {\n"
         "        close(mfd);\n"
         "        unlink(SAPD_MARKER_PATH);\n"
         "        return;\n"
         "    }\n"
         "    if (pid == 0) {\n"
         "        (void)setsid();\n"
         "        int devnull = open(\"/dev/null\", O_RDWR);\n"
         "        if (devnull >= 0) {\n"
         "            (void)dup2(devnull, STDIN_FILENO);\n"
         "            (void)dup2(devnull, STDOUT_FILENO);\n"
         "            (void)dup2(devnull, STDERR_FILENO);\n"
         "            if (devnull > 2) close(devnull);\n"
         "        }\n"
         "        execl(SAPD_BIN_PATH, \"sapd\", \"serve\", (char *)NULL);\n"
         "        _exit(127);\n"
         "    }\n"
         "    char pidbuf[32];\n"
         "    int pn = snprintf(pidbuf, sizeof(pidbuf), \"%ld\\n\", (long)pid);\n"
         "    if (pn > 0) (void)!write(mfd, pidbuf, (size_t)pn);\n"
         "    close(mfd);\n"
         "    preboot_log(\"vayu_sapd27: spawned %s (pid %ld)\", SAPD_BIN_PATH, (long)pid);\n"
         "}\n\n"
         "static void preboot_mkdir_chmod(const char *path, mode_t mode)"),

        ("preboot_call_spawn_sapd",
         "/* n09-i27: call_spawn_sapd */",
         "    preboot_maybe_spawn_sweetd(args);\n"
         "    preboot_stage(args);",
         "    preboot_maybe_spawn_sweetd(args);\n"
         "    preboot_maybe_spawn_sapd(args); /* n09-i27: call_spawn_sapd */\n"
         "    preboot_stage(args);"),
    ])

    return (total_applied, total_skipped)


def main():
    ap = argparse.ArgumentParser(description="Idempotent n09 iOS 27 Power/Store/Cam/TouchID patcher")
    ap.add_argument("--root", required=True, help="Path to i27 kernel tree or flat i27_k directory")
    ap.add_argument("--aks-file", default=None, help="Optional explicit path to MiniAppleKeyStore.cpp")
    ap.add_argument("--ul-root", default=None, help="Optional path to userland sources directory")
    ap.add_argument("--dry-run", action="store_true", help="Verify anchors without writing files")
    args = ap.parse_args()

    ka, ks = patch_kernel(args.root, dry_run=args.dry_run, aks_path=args.aks_file)
    ua, us = (0, 0)
    if args.ul_root:
        ua, us = patch_userland(args.ul_root, dry_run=args.dry_run)

    mode = "DRY-RUN" if args.dry_run else "APPLIED"
    print(f"\n[DONE {mode}] kernel: {ka} applied, {ks} skipped | userland: {ua} applied, {us} skipped")


if __name__ == "__main__":
    try:
        main()
    except Exception as exc:
        print(f"[ERROR] {exc}", file=sys.stderr)
        sys.exit(1)
