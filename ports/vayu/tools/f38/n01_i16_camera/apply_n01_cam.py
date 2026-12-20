#!/usr/bin/env python3
"""
apply_n01_cam.py — HakiOS iOS 16.5 (vayu, SM8150) f38 camera regression fix (N01).

All behavioral changes are strictly opt-in behind default-off (=0) boot-args,
also enabled via umbrella `vayu_f38=1` (with individual boot-args taking priority):

  Kernel (`bsd/dev/vayu_camera.c`, `bsd/dev/vayu_cpufreq.c`, `bsd/sys/vayu_cpufreq.h`):
    - `vayu_cam_session_fix=1` (default 0; =1 under `vayu_f38=1`):
        1. Reset `cam_fake_last_read` AFTER `src->start()` succeeds (so slow I2C/RPMh/SMMU
           bring-up never triggers immediate "nobody reads" / 0 frames made).
        2. Refresh `cam_fake_last_read` on entry and every wait tick in `cam_fake_dev_ioctl()`
           so active `HAKIOS_CAMERA_SWITCH` waiters are treated as live consumers.
        3. Detect premature clean session termination in `cam_fake_dev_ioctl()` instead of
           burning the entire switch timeout into `ETIMEDOUT`.
        4. Raise default idle timeout (1000 -> 3000 ms, overridable via `vayu_cam_idle_ms=N`)
           and switch timeout (5000 -> 8000 ms, overridable via `vayu_cam_switch_ms=N`).
    - `vayu_cam_ddr_hold=1` (default 0; =1 under `vayu_f38=1`):
        Export refcounted `vayu_cpufreq_camera_hold(bool active)` from `vayu_cpufreq.c`,
        scoped strictly to active real camera sessions in `cam_session()`. While held:
        1. Keeps DDR bandwidth at `active_vote` (16383) instead of `vayu_ddr_off_vote` (4096),
           raising it immediately under `vayu_rsc_tcs_lock()`.
        2. Suspends `governor.screen_hold` (300/710/825 MHz lock) and keeps L3 at `top`
           (bypassing `vayu_l3_hyst` 500 ms up-delay), while ALWAYS preserving `thermal.level`
           and `sdp_hold` caps.

  Userland (`ul/userland/src/inject_media.c`, `camera_device.c`, `camera_avtest.m`):
    - `vayu_cam_mic_lazy=1` (default 0; =1 under `vayu_f38=1`):
        Lazy-open + retry + stale-fd recovery for `/dev/hakios-mic` in `mediaserverd`
        (handles boot-order race where `mediaserverd` starts ~30 s before `vayu_audio`
        creates `/dev/hakios-mic`), even when `vayu_cam_audio_silence=0`.
    - `vayu_cam_fast_open=1` (default 0; =1 under `vayu_f38=1`):
        Pre-select target sensor/mode right after `open(/dev/hakios-camera)` in `camera_device.c`
        before the first `read()`, avoiding wasted bring-up of the previous sensor on switch.
    - `camera_avtest.m`:
        Diagnostic hint when run as uid 0 in `(system)` domain where `com.apple.mediaserverd`
        (`user/501`) is unreachable, plus `AVCaptureDeviceDiscoverySession` listing under
        `vayu_f38=1` / `vayu_cam_avtest_05x=1`.

Idempotent: safe to run multiple times on the same tree.
"""
import argparse
import os
import sys

DEFAULT_KERNEL = "/mnt/rb3/hakios-spill/i16-f12/tree"
DEFAULT_UL = "/mnt/rb3/hakios-spill/i16-f12/ul/userland/src"


def resolve_path(base, rel_candidates):
    for rel in rel_candidates:
        p = os.path.join(base, rel)
        if os.path.isfile(p):
            return p
    raise FileNotFoundError(f"None of {rel_candidates} found under {base}")


def patch_file(path, edits):
    with open(path, "r", encoding="utf-8") as f:
        src = f.read()

    applied = 0
    skipped = 0
    for tag, marker, old, new in edits:
        if marker in src:
            print(f"  [SKIP] {os.path.basename(path)} [{tag}]: already applied")
            skipped += 1
            continue
        cnt = src.count(old)
        if cnt != 1:
            raise AssertionError(
                f"{path} [{tag}]: expected 1 match for target block, got {cnt}"
            )
        new_src = src.replace(old, new, 1)
        old_balance = src.count("{") - src.count("}")
        new_balance = new_src.count("{") - new_src.count("}")
        if old_balance != new_balance:
            raise AssertionError(
                f"{path} [{tag}]: brace mismatch ({old_balance} -> {new_balance})"
            )
        src = new_src
        applied += 1
        print(f"  [OK]   {os.path.basename(path)} [{tag}]")

    if applied > 0:
        with open(path, "w", encoding="utf-8") as f:
            f.write(src)
    print(f"FILE {path}: {applied} applied, {skipped} skipped")


def patch_vayu_cpufreq_h(kdir):
    path = resolve_path(kdir, ["bsd/sys/vayu_cpufreq.h", "vayu_cpufreq.h"])
    patch_file(path, [
        (
            "declare_camera_hold",
            "vayu_cpufreq_camera_hold",
            "void vayu_cpufreq_display(bool on);     /* iOS's display power (MiniIOMobileFramebuffer): cpufreq_screen_off=1 */",
            "void vayu_cpufreq_display(bool on);     /* iOS's display power (MiniIOMobileFramebuffer): cpufreq_screen_off=1 */\n"
            "void vayu_cpufreq_camera_hold(bool active); /* f38 (vayu_cam_ddr_hold=1): keep DDR/L3/CPU above screen-off floor during camera */",
        ),
    ])


def patch_vayu_cpufreq_c(kdir):
    path = resolve_path(kdir, ["bsd/dev/vayu_cpufreq.c", "vayu_cpufreq.c"])
    patch_file(path, [
        (
            "cam_hold_state",
            "g_cam_ddr_hold_opt",
            "static uint32_t gL3Hyst;\nstatic bool gL3HystRead;",
            "static uint32_t gL3Hyst;\n"
            "static bool gL3HystRead;\n"
            "static int32_t g_cam_ddr_hold_opt = -1; /* f38 (vayu_cam_ddr_hold=1 / vayu_f38=1) */\n"
            "static volatile uint32_t g_cam_hold_refs;\n\n"
            "static bool\n"
            "cam_hold_enabled(void)\n"
            "{\n"
            "\tint32_t opt = __atomic_load_n(&g_cam_ddr_hold_opt, __ATOMIC_ACQUIRE);\n"
            "\tif (opt < 0) {\n"
            "\t\tuint32_t v = 0, f38 = 0;\n"
            "\t\tif (PE_parse_boot_argn(\"vayu_f38\", &f38, sizeof(f38)) && f38 != 0) {\n"
            "\t\t\tv = 1;\n"
            "\t\t}\n"
            "\t\tPE_parse_boot_argn(\"vayu_cam_ddr_hold\", &v, sizeof(v));\n"
            "\t\topt = v != 0 ? 1 : 0;\n"
            "\t\t__atomic_store_n(&g_cam_ddr_hold_opt, opt, __ATOMIC_RELEASE);\n"
            "\t}\n"
            "\treturn opt != 0;\n"
            "}\n\n"
            "static inline bool\n"
            "cam_hold_active(void)\n"
            "{\n"
            "\treturn __atomic_load_n(&g_cam_hold_refs, __ATOMIC_ACQUIRE) != 0 && cam_hold_enabled();\n"
            "}",
        ),
        (
            "l3_hyst_bypass_on_cam_hold",
            "!cam_hold_active()",
            "\tif (gL3Hyst != 0 && row == l3_raised.top) {",
            "\tif (gL3Hyst != 0 && row == l3_raised.top && !cam_hold_active()) {",
        ),
        (
            "ddr_apply_vote_threadsafe",
            "__atomic_load_n(&ddr_dyn.current_vote",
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
            "}",
            "static void\n"
            "ddr_apply_vote(uint32_t target)\n"
            "{\n"
            "\tuint32_t address[3], data[3], status[3] = { 0 };\n"
            "\tenum vayu_rsc_tcs_result held;\n"
            "\tbool done;\n"
            "\tif (!ddr_dyn.ready || target == __atomic_load_n(&ddr_dyn.current_vote, __ATOMIC_ACQUIRE) ||\n"
            "\t    target == 0 || target > 0x3fff) {\n"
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
            "\tif (target == __atomic_load_n(&ddr_dyn.current_vote, __ATOMIC_ACQUIRE)) {\n"
            "\t\tif (held == VAYU_RSC_TCS_HELD) {\n"
            "\t\t\tvayu_rsc_tcs_unlock();\n"
            "\t\t}\n"
            "\t\treturn;\n"
            "\t}\n"
            "\tdone = rpmh_vote(ddr_dyn.tcs, address, data, 3, status);\n"
            "\tif (done) {\n"
            "\t\t__atomic_store_n(&ddr_dyn.current_vote, target, __ATOMIC_RELEASE);\n"
            "\t}\n"
            "\tif (held == VAYU_RSC_TCS_HELD) {\n"
            "\t\tvayu_rsc_tcs_unlock();\n"
            "\t}\n"
            "\tif (done) {\n"
            "\t\ttell(\"cpufreq: vayu: ddr: dynamic vote -> %u\\n\", target);\n"
            "\t}\n"
            "}",
        ),
        (
            "effective_level_cam_hold",
            "governor.screen_hold && !cam_hold_active()",
            "\tif (thermal.sdp_hold || governor.screen_hold) {\n"
            "\t\tlevel = 2;\n"
            "\t}",
            "\tif (thermal.sdp_hold || (governor.screen_hold && !cam_hold_active())) {\n"
            "\t\tlevel = 2;\n"
            "\t}",
        ),
        (
            "applied_signature_cam_hold",
            "(cam_hold_active() ? 2u : 0u)",
            "\tuint32_t signature = (thermal.sdp_hold ? 1 : 0) + 1;",
            "\tuint32_t signature = (thermal.sdp_hold ? 1u : 0u) + (cam_hold_active() ? 2u : 0u) + 1u;",
        ),
        (
            "export_vayu_cpufreq_camera_hold",
            "vayu_cpufreq_camera_hold(bool active)",
            "bool\n"
            "vayu_cpufreq_display_is_off(void)\n"
            "{\n"
            "\treturn governor.display_off;\n"
            "}",
            "bool\n"
            "vayu_cpufreq_display_is_off(void)\n"
            "{\n"
            "\treturn governor.display_off;\n"
            "}\n\n"
            "void\n"
            "vayu_cpufreq_camera_hold(bool active)\n"
            "{\n"
            "\tif (!cam_hold_enabled()) {\n"
            "\t\treturn;\n"
            "\t}\n"
            "\tif (active) {\n"
            "\t\tuint32_t prev = __atomic_fetch_add(&g_cam_hold_refs, 1, __ATOMIC_ACQ_REL);\n"
            "\t\tif (prev == 0) {\n"
            "\t\t\ttell(\"cpufreq: vayu: camera hold ON (vayu_cam_ddr_hold=1: DDR active vote, L3 top, screen-off hold paused)\\n\");\n"
            "\t\t\tif (ddr_dyn.ready) {\n"
            "\t\t\t\tddr_apply_vote(ddr_dyn.active_vote);\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t} else {\n"
            "\t\tuint32_t cur = __atomic_load_n(&g_cam_hold_refs, __ATOMIC_ACQUIRE);\n"
            "\t\twhile (cur > 0) {\n"
            "\t\t\tif (__atomic_compare_exchange_n(&g_cam_hold_refs, &cur, cur - 1, 0,\n"
            "\t\t\t    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {\n"
            "\t\t\t\tif (cur == 1) {\n"
            "\t\t\t\t\ttell(\"cpufreq: vayu: camera hold off\\n\");\n"
            "\t\t\t\t}\n"
            "\t\t\t\tbreak;\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t}\n"
            "}",
        ),
        (
            "l3_top_during_cam_hold",
            "cam_hold_active() && thermal.level < 2",
            "\t\trow = level == 2 ? l3_raised.rest : l3_raised.top;",
            "\t\tif (cam_hold_active() && thermal.level < 2) {\n"
            "\t\t\trow = l3_raised.top;\n"
            "\t\t} else {\n"
            "\t\t\trow = level == 2 ? l3_raised.rest : l3_raised.top;\n"
            "\t\t}",
        ),
        (
            "ddr_off_and_tick_during_cam_hold",
            "bool ddr_off = governor.screen_hold && !cam_hold_active()",
            "\t\t\tif (ddr_dyn.ready) {\n"
            "\t\t\t\tbool ddr_off = governor.screen_hold && now_ns() >= 90ULL * NSEC_PER_SEC;\n"
            "\t\t\t\tddr_apply_vote(ddr_off ? ddr_dyn.off_vote : ddr_dyn.active_vote);\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t\t{\n"
            "\t\t\tuint32_t signature = applied_signature();\n"
            "\n"
            "\t\t\tif (signature != thermal.applied) {\n"
            "\t\t\t\t/* (cpufreq_gov_prop: its steps are in the summary; this line only when a level changed) */\n"
            "\t\t\t\tif (!(governor.on && governor.prop) || governor.log ||\n"
            "\t\t\t\t    signature / (OSM_ROWS * OSM_ROWS * OSM_ROWS) != thermal.applied / (OSM_ROWS * OSM_ROWS * OSM_ROWS)) {\n"
            "\t\t\t\t\ttell(\"thermal: vayu: rows: temperature level %u, SDP hold %s, governor %u/%u/%u\\n\", thermal.level,\n"
            "\t\t\t\t\t    thermal.sdp_hold ? \"on\" : \"off\", governor.level[0], governor.level[1], governor.level[2]);\n"
            "\t\t\t\t}\n"
            "\t\t\t\tthermal.applied = signature;\n"
            "\t\t\t\tthermal_apply();\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t\tpolls++;\n"
            "\t\t{\n"
            "\t\t\tuint32_t wait_ms = tick;\n"
            "\t\t\tif (thermal_idle_tick_ms != 0 && governor.display_off &&\n"
            "\t\t\t    thermal.have && thermal.temp < thermal.hot - thermal_idle_margin) {\n"
            "\t\t\t\twait_ms = thermal_idle_tick_ms;\n"
            "\t\t\t}",
            "\t\t\tif (ddr_dyn.ready) {\n"
            "\t\t\t\tbool ddr_off = governor.screen_hold && !cam_hold_active() && now_ns() >= 90ULL * NSEC_PER_SEC;\n"
            "\t\t\t\tddr_apply_vote(ddr_off ? ddr_dyn.off_vote : ddr_dyn.active_vote);\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t\t{\n"
            "\t\t\tuint32_t signature = applied_signature();\n"
            "\n"
            "\t\t\tif (signature != thermal.applied) {\n"
            "\t\t\t\t/* (cpufreq_gov_prop: its steps are in the summary; this line only when a level changed) */\n"
            "\t\t\t\tif (!(governor.on && governor.prop) || governor.log ||\n"
            "\t\t\t\t    signature / (OSM_ROWS * OSM_ROWS * OSM_ROWS) != thermal.applied / (OSM_ROWS * OSM_ROWS * OSM_ROWS)) {\n"
            "\t\t\t\t\ttell(\"thermal: vayu: rows: temperature level %u, SDP hold %s, governor %u/%u/%u\\n\", thermal.level,\n"
            "\t\t\t\t\t    thermal.sdp_hold ? \"on\" : \"off\", governor.level[0], governor.level[1], governor.level[2]);\n"
            "\t\t\t\t}\n"
            "\t\t\t\tthermal.applied = signature;\n"
            "\t\t\t\tthermal_apply();\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t\tpolls++;\n"
            "\t\t{\n"
            "\t\t\tuint32_t wait_ms = tick;\n"
            "\t\t\tif (thermal_idle_tick_ms != 0 && governor.display_off && !cam_hold_active() &&\n"
            "\t\t\t    thermal.have && thermal.temp < thermal.hot - thermal_idle_margin) {\n"
            "\t\t\t\twait_ms = thermal_idle_tick_ms;\n"
            "\t\t\t}",
        ),
    ])


def patch_vayu_camera_c(kdir):
    path = resolve_path(kdir, ["bsd/dev/vayu_camera.c", "vayu_camera.c"])
    patch_file(path, [
        (
            "include_vayu_cpufreq",
            "#include <sys/vayu_cpufreq.h>",
            "#include <sys/vayu_camera.h>",
            "#include <sys/vayu_camera.h>\n"
            "#include <sys/vayu_cpufreq.h>",
        ),
        (
            "f38_camera_globals_and_helpers",
            "g_cam_session_fix",
            "static uint32_t g_fast_still;            /* vayu_cam_fast_still=1: warm same-sensor mode switch */",
            "static uint32_t g_fast_still;            /* vayu_cam_fast_still=1: warm same-sensor mode switch */\n"
            "static uint32_t g_cam_session_fix;       /* f38 (vayu_cam_session_fix=1): post-start idle reset + ioctl heartbeat */\n"
            "static uint32_t g_cam_ddr_hold;          /* f38 (vayu_cam_ddr_hold=1): hold DDR/L3/CPU during active camera session */\n"
            "static uint32_t g_cam_idle_ms;           /* f38 (vayu_cam_idle_ms=N): idle timeout ms (default 3000 when session_fix=1) */\n"
            "static uint32_t g_cam_switch_ms;         /* f38 (vayu_cam_switch_ms=N): ioctl switch timeout ms (default 8000 when session_fix=1) */\n\n"
            "static inline uint32_t\n"
            "cam_effective_idle_ms(void)\n"
            "{\n"
            "\tif (g_cam_idle_ms != 0) {\n"
            "\t\treturn g_cam_idle_ms;\n"
            "\t}\n"
            "\treturn g_cam_session_fix != 0 ? 3000u : CAM_FAKE_IDLE_MS;\n"
            "}\n\n"
            "static inline void\n"
            "cam_touch_last_read_locked(void)\n"
            "{\n"
            "\tuint64_t now = cam_fake_ms();\n"
            "\tif (now > cam_fake_last_read) {\n"
            "\t\tcam_fake_last_read = now;\n"
            "\t}\n"
            "}",
        ),
        (
            "cam_session_post_start_reset_and_ddr_hold",
            "idle clock reset after start",
            "\tuint64_t made, given, reads;\n"
            "\tbool failed = false, broken_now, fell_back = false;",
            "\tuint64_t made, given, reads, start_t0 = 0;\n"
            "\tbool failed = false, broken_now, fell_back = false, ddr_held = false;",
        ),
        (
            "cam_session_start_and_idle_loop",
            "cam_effective_idle_ms()",
            "\tcam_fake_last_read = cam_fake_ms();\n"
            "\tlck_mtx_unlock(&cam_fake_lock);\n"
            "\n"
            "\tif (!src->start(s, lines, gain, frame_lines)) {\n"
            "\t\tfailed = true;\n"
            "\t\tcam_fake_failed_why = \"the bring-up failed\";\n"
            "\t}\n"
            "\n"
            "\twhile (!failed && cam_fake_open && cam_fake_switch_to == 0 && !cam_fake_broken) {\n"
            "\t\tstruct cam_frame_out out;\n"
            "\t\tint p = -1, rc;\n"
            "\n"
            "\t\tlck_mtx_lock(&cam_fake_lock);\n"
            "\t\tif (cam_fake_ms() - cam_fake_last_read > CAM_FAKE_IDLE_MS) {\n"
            "\t\t\tlck_mtx_unlock(&cam_fake_lock);\n"
            "\t\t\tbreak;\n"
            "\t\t}",
            "\tcam_fake_last_read = cam_fake_ms();\n"
            "\tlck_mtx_unlock(&cam_fake_lock);\n"
            "\n"
            "\tif (g_cam_ddr_hold != 0 && src == &cam_fake_real) {\n"
            "\t\tvayu_cpufreq_camera_hold(true);\n"
            "\t\tddr_held = true;\n"
            "\t}\n"
            "\tstart_t0 = cam_fake_ms();\n"
            "\tif (!src->start(s, lines, gain, frame_lines)) {\n"
            "\t\tfailed = true;\n"
            "\t\tcam_fake_failed_why = \"the bring-up failed\";\n"
            "\t} else if (g_cam_session_fix != 0) {\n"
            "\t\tuint64_t start_elapsed = cam_fake_ms() - start_t0;\n"
            "\t\tlck_mtx_lock(&cam_fake_lock);\n"
            "\t\tcam_touch_last_read_locked();\n"
            "\t\tlck_mtx_unlock(&cam_fake_lock);\n"
            "\t\tif (start_elapsed >= 500) {\n"
            "\t\t\tprintf(\"vayu-camera: %s: bring-up took %llu ms (idle clock reset after start)\\n\",\n"
            "\t\t\t    src->step, (unsigned long long)start_elapsed);\n"
            "\t\t}\n"
            "\t}\n"
            "\n"
            "\twhile (!failed && cam_fake_open && cam_fake_switch_to == 0 && !cam_fake_broken) {\n"
            "\t\tstruct cam_frame_out out;\n"
            "\t\tint p = -1, rc;\n"
            "\t\tuint32_t idle_limit = cam_effective_idle_ms();\n"
            "\n"
            "\t\tlck_mtx_lock(&cam_fake_lock);\n"
            "\t\t{\n"
            "\t\t\tuint64_t now_ms = cam_fake_ms();\n"
            "\t\t\tif (now_ms > cam_fake_last_read && now_ms - cam_fake_last_read > idle_limit) {\n"
            "\t\t\t\tlck_mtx_unlock(&cam_fake_lock);\n"
            "\t\t\t\tbreak;\n"
            "\t\t\t}\n"
            "\t\t}",
        ),
        (
            "cam_session_release_ddr_hold",
            "if (ddr_held) {\n\t\tvayu_cpufreq_camera_hold(false);",
            "\tsrc->stop();\n"
            "\tlck_mtx_lock(&cam_fake_lock);",
            "\tsrc->stop();\n"
            "\tif (ddr_held) {\n"
            "\t\tvayu_cpufreq_camera_hold(false);\n"
            "\t\tddr_held = false;\n"
            "\t}\n"
            "\tlck_mtx_lock(&cam_fake_lock);",
        ),
        (
            "cam_ioctl_heartbeat_and_clean_exit",
            "cam_effective_switch_ms()",
            "#define CAM_SWITCH_MS           5000\n"
            "\n"
            "static int\n"
            "cam_fake_dev_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int fflag, __unused struct proc *p)\n"
            "{\n"
            "\tstruct hakios_camera_switch *want = (struct hakios_camera_switch *)data;\n"
            "\tconst struct cam_abi_sensor *row;\n"
            "\tuint32_t entries = 0, wanted_frames, generation;\n"
            "\tuint64_t start;\n"
            "\n"
            "\tif (cmd != HAKIOS_CAMERA_SWITCH) {\n"
            "\t\treturn ENOTTY;\n"
            "\t}\n"
            "\tif (cam_fake_source != &cam_fake_real) {\n"
            "\t\treturn ENOTTY;\n"
            "\t}\n"
            "\tif (cam_fake_broken) {\n"
            "\t\treturn EIO;\n"
            "\t}\n"
            "\tif (want->mode != 0 && want->mode != 1) {\n"
            "\t\treturn EINVAL;\n"
            "\t}\n"
            "\trow = cam_real_find(want->sensor, want->mode);\n"
            "\tif (row == NULL || !cam_real_mode_available(row, &entries)) {\n"
            "\t\treturn EINVAL;\n"
            "\t}\n"
            "\twanted_frames = want->frames != 0 ? want->frames : 1;\n"
            "\tstart = cam_fake_ms();\n"
            "\tlck_mtx_lock(&cam_fake_lock);\n"
            "\tif (cam_fake_streaming && cam_fake_now == row && cam_fake_switch_to == 0 &&\n"
            "\t    cam_fake_frames_done >= wanted_frames) {\n"
            "\t\twant->waited_ms = 0;\n"
            "\t\twant->started = 1;\n"
            "\t\tlck_mtx_unlock(&cam_fake_lock);\n"
            "\t\treturn 0;\n"
            "\t}\n"
            "\t/*\n"
            "\t * The switch itself is the write's: the session thread takes it from here. `wanted' makes it\n"
            "\t * bring the camera up without waiting for a read (the caller's next read is that camera's\n"
            "\t * header), and the generation says which session is the new one -- an earlier session's\n"
            "\t * failure is not this switch's.\n"
            "\t */\n"
            "\tcam_fake_switch_to = CAM_SWITCH(want->sensor, want->mode);\n"
            "\tcam_fake_wanted = true;\n"
            "\tgeneration = cam_fake_generation;\n"
            "\tlck_mtx_unlock(&cam_fake_lock);\n"
            "\twakeup(&cam_fake_open);\n"
            "\tprintf(\"vayu-camera: step 6: ioctl: sensor %u mode %u (%ux%u) asked, waited for\\n\",\n"
            "\t    want->sensor, want->mode, row->width, row->height);\n"
            "\tfor (;;) {\n"
            "\t\tbool up, failed;\n"
            "\t\tuint32_t waited;\n"
            "\n"
            "\t\tlck_mtx_lock(&cam_fake_lock);\n"
            "\t\tup = cam_fake_generation != generation && cam_fake_now == row && cam_fake_switch_to == 0 &&\n"
            "\t\t    cam_fake_streaming && cam_fake_frames_done >= wanted_frames;\n"
            "\t\tfailed = cam_fake_generation != generation && cam_fake_failed;\n"
            "\t\tlck_mtx_unlock(&cam_fake_lock);\n"
            "\t\twaited = (uint32_t)(cam_fake_ms() - start);\n"
            "\t\twant->waited_ms = waited;\n"
            "\t\tif (up) {\n"
            "\t\t\twant->started = 1;\n"
            "\t\t\tprintf(\"vayu-camera: step 6: ioctl: sensor %u mode %u is up after %u ms\\n\",\n"
            "\t\t\t    want->sensor, want->mode, waited);\n"
            "\t\t\treturn 0;\n"
            "\t\t}\n"
            "\t\tif (failed) {\n"
            "\t\t\twant->started = 0;\n"
            "\t\t\tprintf(\"vayu-camera: step 6: ioctl: sensor %u mode %u: the bring-up failed\\n\",\n"
            "\t\t\t    want->sensor, want->mode);\n"
            "\t\t\treturn EIO;\n"
            "\t\t}\n"
            "\t\tif (waited >= CAM_SWITCH_MS) {\n"
            "\t\t\twant->started = 0;\n"
            "\t\t\tprintf(\"vayu-camera: step 6: ioctl: sensor %u mode %u did not come up in %u ms\\n\",\n"
            "\t\t\t    want->sensor, want->mode, CAM_SWITCH_MS);\n"
            "\t\t\treturn ETIMEDOUT;\n"
            "\t\t}",
            "#define CAM_SWITCH_MS           5000\n"
            "\n"
            "static inline uint32_t\n"
            "cam_effective_switch_ms(void)\n"
            "{\n"
            "\tif (g_cam_switch_ms != 0) {\n"
            "\t\treturn g_cam_switch_ms;\n"
            "\t}\n"
            "\treturn g_cam_session_fix != 0 ? 8000u : CAM_SWITCH_MS;\n"
            "}\n"
            "\n"
            "static int\n"
            "cam_fake_dev_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int fflag, __unused struct proc *p)\n"
            "{\n"
            "\tstruct hakios_camera_switch *want = (struct hakios_camera_switch *)data;\n"
            "\tconst struct cam_abi_sensor *row;\n"
            "\tuint32_t entries = 0, wanted_frames, generation, switch_limit;\n"
            "\tuint64_t start;\n"
            "\n"
            "\tif (cmd != HAKIOS_CAMERA_SWITCH) {\n"
            "\t\treturn ENOTTY;\n"
            "\t}\n"
            "\tif (cam_fake_source != &cam_fake_real) {\n"
            "\t\treturn ENOTTY;\n"
            "\t}\n"
            "\tif (cam_fake_broken) {\n"
            "\t\treturn EIO;\n"
            "\t}\n"
            "\tif (want->mode != 0 && want->mode != 1) {\n"
            "\t\treturn EINVAL;\n"
            "\t}\n"
            "\trow = cam_real_find(want->sensor, want->mode);\n"
            "\tif (row == NULL || !cam_real_mode_available(row, &entries)) {\n"
            "\t\treturn EINVAL;\n"
            "\t}\n"
            "\twanted_frames = want->frames != 0 ? want->frames : 1;\n"
            "\tswitch_limit = cam_effective_switch_ms();\n"
            "\tstart = cam_fake_ms();\n"
            "\tlck_mtx_lock(&cam_fake_lock);\n"
            "\tif (cam_fake_streaming && cam_fake_now == row && cam_fake_switch_to == 0 &&\n"
            "\t    cam_fake_frames_done >= wanted_frames) {\n"
            "\t\tif (g_cam_session_fix != 0) {\n"
            "\t\t\tcam_touch_last_read_locked();\n"
            "\t\t}\n"
            "\t\twant->waited_ms = 0;\n"
            "\t\twant->started = 1;\n"
            "\t\tlck_mtx_unlock(&cam_fake_lock);\n"
            "\t\treturn 0;\n"
            "\t}\n"
            "\t/*\n"
            "\t * The switch itself is the write's: the session thread takes it from here. `wanted' makes it\n"
            "\t * bring the camera up without waiting for a read (the caller's next read is that camera's\n"
            "\t * header), and the generation says which session is the new one -- an earlier session's\n"
            "\t * failure is not this switch's.\n"
            "\t */\n"
            "\tcam_fake_switch_to = CAM_SWITCH(want->sensor, want->mode);\n"
            "\tcam_fake_wanted = true;\n"
            "\tif (g_cam_session_fix != 0) {\n"
            "\t\tcam_touch_last_read_locked();\n"
            "\t}\n"
            "\tgeneration = cam_fake_generation;\n"
            "\tlck_mtx_unlock(&cam_fake_lock);\n"
            "\twakeup(&cam_fake_open);\n"
            "\tprintf(\"vayu-camera: step 6: ioctl: sensor %u mode %u (%ux%u) asked, waited for\\n\",\n"
            "\t    want->sensor, want->mode, row->width, row->height);\n"
            "\tfor (;;) {\n"
            "\t\tbool up, failed, ended = false;\n"
            "\t\tuint32_t waited;\n"
            "\n"
            "\t\tlck_mtx_lock(&cam_fake_lock);\n"
            "\t\tif (g_cam_session_fix != 0) {\n"
            "\t\t\tcam_touch_last_read_locked();\n"
            "\t\t}\n"
            "\t\tup = cam_fake_generation != generation && cam_fake_now == row && cam_fake_switch_to == 0 &&\n"
            "\t\t    cam_fake_streaming && cam_fake_frames_done >= wanted_frames;\n"
            "\t\tfailed = cam_fake_generation != generation && cam_fake_failed;\n"
            "\t\tif (g_cam_session_fix != 0) {\n"
            "\t\t\tended = !up && !failed && cam_fake_generation != generation &&\n"
            "\t\t\t    !cam_fake_streaming && !cam_fake_wanted && cam_fake_switch_to == 0;\n"
            "\t\t}\n"
            "\t\tlck_mtx_unlock(&cam_fake_lock);\n"
            "\t\twaited = (uint32_t)(cam_fake_ms() - start);\n"
            "\t\twant->waited_ms = waited;\n"
            "\t\tif (up) {\n"
            "\t\t\twant->started = 1;\n"
            "\t\t\tprintf(\"vayu-camera: step 6: ioctl: sensor %u mode %u is up after %u ms\\n\",\n"
            "\t\t\t    want->sensor, want->mode, waited);\n"
            "\t\t\treturn 0;\n"
            "\t\t}\n"
            "\t\tif (failed) {\n"
            "\t\t\twant->started = 0;\n"
            "\t\t\tprintf(\"vayu-camera: step 6: ioctl: sensor %u mode %u: the bring-up failed\\n\",\n"
            "\t\t\t    want->sensor, want->mode);\n"
            "\t\t\treturn EIO;\n"
            "\t\t}\n"
            "\t\tif (ended) {\n"
            "\t\t\twant->started = 0;\n"
            "\t\t\tprintf(\"vayu-camera: step 6: ioctl: sensor %u mode %u: session ended before %u frame(s) (%u ms)\\n\",\n"
            "\t\t\t    want->sensor, want->mode, wanted_frames, waited);\n"
            "\t\t\treturn EIO;\n"
            "\t\t}\n"
            "\t\tif (waited >= switch_limit) {\n"
            "\t\t\twant->started = 0;\n"
            "\t\t\tprintf(\"vayu-camera: step 6: ioctl: sensor %u mode %u did not come up in %u ms\\n\",\n"
            "\t\t\t    want->sensor, want->mode, switch_limit);\n"
            "\t\t\treturn ETIMEDOUT;\n"
            "\t\t}",
        ),
        (
            "parse_f38_camera_bootargs",
            "PE_parse_boot_argn(\"vayu_cam_session_fix\"",
            "\tPE_parse_boot_argn(\"vayu_cam_fast_still\", &g_fast_still, sizeof(g_fast_still));\n"
            "\tif (g_fast_still != 0) {\n"
            "\t\tprintf(\"vayu-camera: vayu_cam_fast_still=%u: warm same-sensor mode switch enabled\\n\", g_fast_still);\n"
            "\t}",
            "\tPE_parse_boot_argn(\"vayu_cam_fast_still\", &g_fast_still, sizeof(g_fast_still));\n"
            "\tif (g_fast_still != 0) {\n"
            "\t\tprintf(\"vayu-camera: vayu_cam_fast_still=%u: warm same-sensor mode switch enabled\\n\", g_fast_still);\n"
            "\t}\n"
            "\t{\n"
            "\t\tuint32_t f38 = 0;\n"
            "\t\tif (PE_parse_boot_argn(\"vayu_f38\", &f38, sizeof(f38)) && f38 != 0) {\n"
            "\t\t\tg_cam_session_fix = 1;\n"
            "\t\t\tg_cam_ddr_hold = 1;\n"
            "\t\t}\n"
            "\t\tPE_parse_boot_argn(\"vayu_cam_session_fix\", &g_cam_session_fix, sizeof(g_cam_session_fix));\n"
            "\t\tPE_parse_boot_argn(\"vayu_cam_ddr_hold\", &g_cam_ddr_hold, sizeof(g_cam_ddr_hold));\n"
            "\t\tPE_parse_boot_argn(\"vayu_cam_idle_ms\", &g_cam_idle_ms, sizeof(g_cam_idle_ms));\n"
            "\t\tif (g_cam_idle_ms != 0) {\n"
            "\t\t\tif (g_cam_idle_ms < 500) g_cam_idle_ms = 500;\n"
            "\t\t\tif (g_cam_idle_ms > 30000) g_cam_idle_ms = 30000;\n"
            "\t\t}\n"
            "\t\tPE_parse_boot_argn(\"vayu_cam_switch_ms\", &g_cam_switch_ms, sizeof(g_cam_switch_ms));\n"
            "\t\tif (g_cam_switch_ms != 0) {\n"
            "\t\t\tif (g_cam_switch_ms < 1000) g_cam_switch_ms = 1000;\n"
            "\t\t\tif (g_cam_switch_ms > 30000) g_cam_switch_ms = 30000;\n"
            "\t\t}\n"
            "\t\tif (g_cam_session_fix != 0 || g_cam_ddr_hold != 0 || g_cam_idle_ms != 0 || g_cam_switch_ms != 0) {\n"
            "\t\t\tprintf(\"vayu-camera: f38: session_fix=%u ddr_hold=%u idle_ms=%u switch_ms=%u\\n\",\n"
            "\t\t\t    g_cam_session_fix, g_cam_ddr_hold, cam_effective_idle_ms(), cam_effective_switch_ms());\n"
            "\t\t}\n"
            "\t}",
        ),
    ])


def patch_inject_media_c(udir):
    path = resolve_path(udir, ["inject_media.c"])
    patch_file(path, [
        (
            "mic_lazy_flag",
            "static bool audio_mic_lazy;",
            "static bool audio_wanted;                       /* vayu_cam_rec_audio=1 or vayu_cam_iris=1 */",
            "static bool audio_wanted;                       /* vayu_cam_rec_audio=1 or vayu_cam_iris=1 */\n"
            "static bool audio_mic_lazy;                     /* f38 (vayu_cam_mic_lazy=1): lazy-open + retry /dev/hakios-mic */",
        ),
        (
            "mic_lazy_stale_fd_recovery",
            "audio_mic_lazy && n < 0",
            "\t\tif (n <= 0) {\n"
            "\t\t\tif (n < 0 && errno == EINTR) {\n"
            "\t\t\t\tcontinue;\n"
            "\t\t\t}\n"
            "\t\t\tbreak;\n"
            "\t\t}",
            "\t\tif (n <= 0) {\n"
            "\t\t\tif (n < 0 && errno == EINTR) {\n"
            "\t\t\t\tcontinue;\n"
            "\t\t\t}\n"
            "\t\t\tif (audio_mic_lazy && n < 0 &&\n"
            "\t\t\t    (errno == EBADF || errno == ENODEV || errno == ENXIO || errno == EIO)) {\n"
            "\t\t\t\tint old = __atomic_exchange_n(&feed.device, -1, __ATOMIC_ACQ_REL);\n"
            "\t\t\t\tif (old >= 0) {\n"
            "\t\t\t\t\tclose(old);\n"
            "\t\t\t\t}\n"
            "\t\t\t\tsay(\"hakios: mediaserverd: %s read error (%s): closing fd for lazy reopen\\n\",\n"
            "\t\t\t\t    MIC_DEVICE, strerror(errno));\n"
            "\t\t\t}\n"
            "\t\t\tbreak;\n"
            "\t\t}",
        ),
        (
            "mic_lazy_thread_backoff",
            "mic_lazy_tries",
            "\tint mic_retry = 0;",
            "\tint mic_retry = 0, mic_lazy_tries = 0;",
        ),
        (
            "mic_lazy_thread_retry_cadence",
            "(audio_mic_lazy && mic_lazy_tries < 20) ? 24 : 50",
            "\t\t\t\tmic_retry = 50;",
            "\t\t\t\tif (mic_lazy_tries < 100) mic_lazy_tries++;\n"
            "\t\t\t\tmic_retry = (audio_mic_lazy && mic_lazy_tries < 20) ? 24 : 50;",
        ),
        (
            "mic_lazy_begin_allow_deferred",
            "!(audio_capture && audio_mic_lazy)",
            "\tif (feed.device < 0) {\n"
            "\t\tif (!audio_silence) {\n"
            "\t\t\tfree(feed.stage);\n"
            "\t\t\tfree(feed.samples);\n"
            "\t\t\tfeed.stage = NULL;\n"
            "\t\t\tfeed.samples = NULL;\n"
            "\t\t\treturn false;\n"
            "\t\t}\n"
            "\t\t/*\n"
            "\t\t * vayu_cam_audio_silence=1: no microphone, and a movie still needs its sound track -- the iris graph\n"
            "\t\t * is built with an audio input, and a node that never gives a buffer is an input that never\n"
            "\t\t * fills. The track is silence: the microphone's format, the microphone's clock, and zeroes,\n"
            "\t\t * which is what a muted microphone gives. Nothing is invented and nothing is out of sync.\n"
            "\t\t */\n"
            "\t\tsay(\"hakios: mediaserverd: no %s: the movie's sound track is silence, %d Hz, one channel, on the \"\n"
            "\t\t    \"host clock\\n\", MIC_DEVICE, AUDIO_RATE);\n"
            "\t}",
            "\tif (feed.device < 0) {\n"
            "\t\tif (!audio_silence && !(audio_capture && audio_mic_lazy)) {\n"
            "\t\t\tfree(feed.stage);\n"
            "\t\t\tfree(feed.samples);\n"
            "\t\t\tfeed.stage = NULL;\n"
            "\t\t\tfeed.samples = NULL;\n"
            "\t\t\treturn false;\n"
            "\t\t}\n"
            "\t\t/*\n"
            "\t\t * vayu_cam_audio_silence=1 or vayu_cam_mic_lazy=1: no microphone yet, and a movie still needs\n"
            "\t\t * its sound track; emit silence on the host clock while audio_feed_thread retries open().\n"
            "\t\t */\n"
            "\t\tsay(\"hakios: mediaserverd: %s not ready yet (%s): silence on host clock until microphone appears\\n\",\n"
            "\t\t    MIC_DEVICE, audio_mic_lazy ? \"vayu_cam_mic_lazy=1\" : \"vayu_cam_audio_silence=1\");\n"
            "\t}",
        ),
        (
            "mic_lazy_end_atomic_close",
            "int old_fd = __atomic_exchange_n(&feed.device, -1, __ATOMIC_ACQ_REL);",
            "\tif (feed.device >= 0) {\n"
            "\t\tclose(feed.device);\n"
            "\t\tfeed.device = -1;\n"
            "\t}",
            "\t{\n"
            "\t\tint old_fd = __atomic_exchange_n(&feed.device, -1, __ATOMIC_ACQ_REL);\n"
            "\t\tif (old_fd >= 0) {\n"
            "\t\t\tclose(old_fd);\n"
            "\t\t}\n"
            "\t}",
        ),
        (
            "mic_lazy_bootarg_and_log",
            "audio_mic_lazy = strstr(arguments, \"vayu_cam_mic_lazy=1\")",
            "\t\tbool f15v = strstr(arguments, \"vayu_cam_f15=2\") != NULL;\n"
            "\t\taudio_capture = strstr(arguments, \"vayu_cam_rec_audio=1\") != NULL || (f15v && strstr(arguments, \"vayu_cam_rec_audio=0\") == NULL);\n"
            "\t\taudio_silence = strstr(arguments, \"vayu_cam_audio_silence=1\") != NULL || (f15v && strstr(arguments, \"vayu_cam_audio_silence=0\") == NULL);",
            "\t\tbool f15v = strstr(arguments, \"vayu_cam_f15=2\") != NULL;\n"
            "\t\tbool f38 = strstr(arguments, \"vayu_f38=1\") != NULL;\n"
            "\t\taudio_capture = strstr(arguments, \"vayu_cam_rec_audio=1\") != NULL || (f15v && strstr(arguments, \"vayu_cam_rec_audio=0\") == NULL);\n"
            "\t\taudio_silence = strstr(arguments, \"vayu_cam_audio_silence=1\") != NULL || (f15v && strstr(arguments, \"vayu_cam_audio_silence=0\") == NULL);\n"
            "\t\taudio_mic_lazy = strstr(arguments, \"vayu_cam_mic_lazy=1\") != NULL || (f38 && strstr(arguments, \"vayu_cam_mic_lazy=0\") == NULL);",
        ),
        (
            "mic_lazy_init_banner",
            "lazy-open armed",
            "\tif (audio_capture) {\n"
            "\t\tsay(\"hakios: mediaserverd: the movie's sound is the kernel's microphone (vayu_cam_rec_audio=1, %s)%s\\n\",\n"
            "\t\t    MIC_DEVICE, access(MIC_DEVICE, F_OK) == 0 ? \"\" : \": NOT THERE\");\n"
            "\t}",
            "\tif (audio_capture) {\n"
            "\t\tbool mic_present = access(MIC_DEVICE, F_OK) == 0;\n"
            "\t\tsay(\"hakios: mediaserverd: the movie's sound is the kernel's microphone (vayu_cam_rec_audio=1, %s)%s\\n\",\n"
            "\t\t    MIC_DEVICE, mic_present ? \"\" : (audio_mic_lazy ? \": waiting for kernel codec (lazy-open armed, vayu_cam_mic_lazy=1)\" : \": NOT THERE\"));\n"
            "\t}",
        ),
    ])


def patch_camera_device_c(udir):
    path = resolve_path(udir, ["camera_device.c"])
    patch_file(path, [
        (
            "fast_open_helper",
            "cam_fast_open_enabled",
            "static bool\n"
            "boot_arg(const char *want)\n"
            "{\n"
            "\tchar arguments[4096];\n"
            "\tsize_t size = sizeof(arguments);\n"
            "\n"
            "\treturn sysctlbyname(\"kern.bootargs\", arguments, &size, NULL, 0) == 0 && strstr(arguments, want) != NULL;\n"
            "}",
            "static bool\n"
            "boot_arg(const char *want)\n"
            "{\n"
            "\tchar arguments[4096];\n"
            "\tsize_t size = sizeof(arguments);\n"
            "\n"
            "\treturn sysctlbyname(\"kern.bootargs\", arguments, &size, NULL, 0) == 0 && strstr(arguments, want) != NULL;\n"
            "}\n\n"
            "static bool\n"
            "cam_fast_open_enabled(void)\n"
            "{\n"
            "\tstatic int cached = -1;\n"
            "\tif (cached < 0) {\n"
            "\t\tchar arguments[4096];\n"
            "\t\tsize_t size = sizeof(arguments) - 1;\n"
            "\t\tmemset(arguments, 0, sizeof(arguments));\n"
            "\t\tif (sysctlbyname(\"kern.bootargs\", arguments, &size, NULL, 0) == 0) {\n"
            "\t\t\tbool f38 = strstr(arguments, \"vayu_f38=1\") != NULL;\n"
            "\t\t\tbool on = strstr(arguments, \"vayu_cam_fast_open=1\") != NULL ||\n"
            "\t\t\t    (f38 && strstr(arguments, \"vayu_cam_fast_open=0\") == NULL);\n"
            "\t\t\tcached = on ? 1 : 0;\n"
            "\t\t} else {\n"
            "\t\t\tcached = 0;\n"
            "\t\t}\n"
            "\t}\n"
            "\treturn cached != 0;\n"
            "}",
        ),
        (
            "worker_preselect_sensor",
            "vayu_cam_fast_open=1: pre-selected",
            "\tisp_init(&isp);\n"
            "\tload_fast(&isp, s);\n"
            "\twhile (s->running && failures < 5) {",
            "\tisp_init(&isp);\n"
            "\tload_fast(&isp, s);\n"
            "\tif (cam_fast_open_enabled()) {\n"
            "\t\tint init_want = (s->still_keep && s->still_ok && s->still_preview) ? FRAME_MODE_STILLS : FRAME_MODE_USUAL;\n"
            "\t\tbool asked = camera_ask_mode(device, s, init_want);\n"
            "\t\tif (!asked && init_want == FRAME_MODE_STILLS && errno == EINVAL) {\n"
            "\t\t\ts->still_ok = false;\n"
            "\t\t\tinit_want = FRAME_MODE_USUAL;\n"
            "\t\t\tasked = camera_ask_mode(device, s, init_want);\n"
            "\t\t}\n"
            "\t\tif (asked) {\n"
            "\t\t\ts->mode_asked = init_want;\n"
            "\t\t\ts->asked_at = now_ms();\n"
            "\t\t\tsay(\"vayu_cam_fast_open=1: pre-selected sensor %u mode %d before first read\",\n"
            "\t\t\t    s->camera->sensor, init_want);\n"
            "\t\t}\n"
            "\t}\n"
            "\twhile (s->running && failures < 5) {",
        ),
    ])


def patch_camera_avtest_m(udir):
    path = resolve_path(udir, ["camera_avtest.m"])
    patch_file(path, [
        (
            "avtest_includes",
            "#include <sys/sysctl.h>",
            "#import <AVFoundation/AVFoundation.h>\n#include <stdio.h>",
            "#import <AVFoundation/AVFoundation.h>\n"
            "#include <stdbool.h>\n"
            "#include <stdio.h>\n"
            "#include <string.h>\n"
            "#include <sys/sysctl.h>\n"
            "#include <unistd.h>",
        ),
        (
            "avtest_discovery_and_domain_hint",
            "launchctl asuser 501",
            "\t\tprintf(\"camera_avtest: %lu video device(s)\\n\", (unsigned long)devices.count);\n"
            "\t\tfor (AVCaptureDevice *d in devices) {\n"
            "\t\t\tprintf(\"camera_avtest:   %s (%s), position %ld, %lu formats\\n\", d.localizedName.UTF8String, d.uniqueID.UTF8String,\n"
            "\t\t\t    (long)d.position, (unsigned long)d.formats.count);\n"
            "\t\t}\n"
            "\t\tAVCaptureDevice *device = [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo];\n"
            "\t\tif (device == nil) {\n"
            "\t\t\tprintf(\"camera_avtest: no default video device\\n\");\n"
            "\t\t\treturn 1;\n"
            "\t\t}",
            "\t\tprintf(\"camera_avtest: %lu video device(s)\\n\", (unsigned long)devices.count);\n"
            "\t\tfor (AVCaptureDevice *d in devices) {\n"
            "\t\t\tprintf(\"camera_avtest:   %s (%s), position %ld, %lu formats\\n\", d.localizedName.UTF8String, d.uniqueID.UTF8String,\n"
            "\t\t\t    (long)d.position, (unsigned long)d.formats.count);\n"
            "\t\t}\n"
            "\t\t{\n"
            "\t\t\tchar args[4096] = \"\";\n"
            "\t\t\tsize_t sz = sizeof(args) - 1;\n"
            "\t\t\tbool list_05x = sysctlbyname(\"kern.bootargs\", args, &sz, NULL, 0) == 0 &&\n"
            "\t\t\t    (strstr(args, \"vayu_cam_avtest_05x=1\") != NULL ||\n"
            "\t\t\t     (strstr(args, \"vayu_f38=1\") != NULL && strstr(args, \"vayu_cam_avtest_05x=0\") == NULL));\n"
            "\t\t\tif (list_05x) {\n"
            "\t\t\t\tNSArray<AVCaptureDeviceType> *types = @[\n"
            "\t\t\t\t\tAVCaptureDeviceTypeBuiltInWideAngleCamera,\n"
            "\t\t\t\t\tAVCaptureDeviceTypeBuiltInUltraWideCamera,\n"
            "\t\t\t\t\tAVCaptureDeviceTypeBuiltInDualWideCamera,\n"
            "\t\t\t\t];\n"
            "\t\t\t\tAVCaptureDeviceDiscoverySession *ds = [AVCaptureDeviceDiscoverySession\n"
            "\t\t\t\t    discoverySessionWithDeviceTypes:types\n"
            "\t\t\t\t                          mediaType:AVMediaTypeVideo\n"
            "\t\t\t\t                           position:AVCaptureDevicePositionUnspecified];\n"
            "\t\t\t\tprintf(\"camera_avtest: discovery session: %lu device(s)\\n\", (unsigned long)ds.devices.count);\n"
            "\t\t\t\tfor (AVCaptureDevice *d in ds.devices) {\n"
            "\t\t\t\t\tprintf(\"camera_avtest:   [%s] %s (%s), pos %ld, %lu formats\\n\",\n"
            "\t\t\t\t\t    d.deviceType.UTF8String, d.localizedName.UTF8String, d.uniqueID.UTF8String,\n"
            "\t\t\t\t\t    (long)d.position, (unsigned long)d.formats.count);\n"
            "\t\t\t\t}\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t\tAVCaptureDevice *device = [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo];\n"
            "\t\tif (device == nil) {\n"
            "\t\t\tprintf(\"camera_avtest: no default video device\\n\");\n"
            "\t\t\tif (geteuid() == 0) {\n"
            "\t\t\t\tprintf(\"camera_avtest: hint: running as uid 0 in (system) domain; mediaserverd serves \"\n"
            "\t\t\t\t    \"com.apple.coremedia.capturesource in user/501 — retry via: \"\n"
            "\t\t\t\t    \"launchctl asuser 501 /redwood/bin/camera_avtest\\n\");\n"
            "\t\t\t}\n"
            "\t\t\treturn 1;\n"
            "\t\t}",
        ),
    ])


def main():
    ap = argparse.ArgumentParser(description="Apply N01 f38 iOS 16.5 camera fixes (idempotent)")
    ap.add_argument("--kernel-dir", default=DEFAULT_KERNEL, help="Kernel tree root (or flat dir)")
    ap.add_argument("--ul-dir", default=DEFAULT_UL, help="Userland src directory")
    ap.add_argument("--kernel-only", action="store_true", help="Patch kernel files only")
    ap.add_argument("--ul-only", action="store_true", help="Patch userland files only")
    args = ap.parse_args()

    if not args.ul_only:
        print(f"=== Patching kernel in {args.kernel_dir} ===")
        patch_vayu_cpufreq_h(args.kernel_dir)
        patch_vayu_cpufreq_c(args.kernel_dir)
        patch_vayu_camera_c(args.kernel_dir)

    if not args.kernel_only:
        print(f"=== Patching userland in {args.ul_dir} ===")
        patch_inject_media_c(args.ul_dir)
        patch_camera_device_c(args.ul_dir)
        patch_camera_avtest_m(args.ul_dir)

    print("[DONE] apply_n01_cam.py completed cleanly.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
