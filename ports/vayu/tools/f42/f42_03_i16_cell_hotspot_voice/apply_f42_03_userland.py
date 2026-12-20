#!/usr/bin/env python3
"""
apply_f42_03_userland.py — Brace-checked, 2-pass idempotent userland patcher for HakiOS iOS 16.5 (vayu)
Track F42-03 (applied on top of f41 in i16-f12/ul/userland/src/):

  1. apphangd.m:
     - Wires actual native_dial() write-error flag, saw_modem_call flag, and pre-dial
       VAYU_VOICE_IOC_RECORD generation snapshot into vayu_f42_apphang_should_end_call()
       (replaces hardcoded explicit_dial_err=false from f41-04) so immediate dial write
       errors or modem rejections never stall 12 s in TU_CALL_STATUS_DIALING while real
       LTE->UMTS/GSM CSFB still keeps the full 12 s grace window.
  2. ctshimd.m:
     - Adds runtime bootpd / MobileInternetSharing re-enable state machine (strictly
       behind g_hotspot_fix: vayu_hotspot_fix=1 / vayu_f38=1 / vayu_f41_conn=1) that:
         * clears Disabled=<true/> -> <false/> in BOTH disabled.plist and disabled.501.plist
         * invokes launchctl enable on system/ and user/501/ domains for com.apple.bootpd
           and com.apple.MobileInternetSharing (fixes launchd runtime
           "user/501: Disabling service com.apple.bootpd")
         * ensures net.inet.ip.forwarding=1
         * kickstarts system/com.apple.bootpd via launchctl if bridge100/bridge0 is UP
           and bootpd is not running.

Usage:
  python3 apply_f42_03_userland.py --ul-src /path/to/i16-f12/ul/userland/src [--dry-run]
"""
from __future__ import annotations

import argparse
import shutil
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent


def check_c_balance(text: str, label: str) -> None:
    """Verify balanced {}, (), [] ignoring C/ObjC strings, char literals, and comments."""
    braces = 0
    parens = 0
    brackets = 0
    i = 0
    n = len(text)
    in_line_comment = False
    in_block_comment = False
    in_str = False
    in_chr = False
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if in_line_comment:
            if c == "\n":
                in_line_comment = False
            i += 1
            continue
        if in_block_comment:
            if c == "*" and nxt == "/":
                in_block_comment = False
                i += 2
                continue
            i += 1
            continue
        if in_str:
            if c == "\\":
                i += 2
                continue
            if c == '"':
                in_str = False
            i += 1
            continue
        if in_chr:
            if c == "\\":
                i += 2
                continue
            if c == "'":
                in_chr = False
            i += 1
            continue
        if c == "/" and nxt == "/":
            in_line_comment = True
            i += 2
            continue
        if c == "/" and nxt == "*":
            in_block_comment = True
            i += 2
            continue
        if c == '"':
            in_str = True
            i += 1
            continue
        if c == "'":
            in_chr = True
            i += 1
            continue
        if c == "{":
            braces += 1
        elif c == "}":
            braces -= 1
            if braces < 0:
                raise RuntimeError(f"Negative brace depth in {label} at offset {i}")
        elif c == "(":
            parens += 1
        elif c == ")":
            parens -= 1
            if parens < 0:
                raise RuntimeError(f"Negative paren depth in {label} at offset {i}")
        elif c == "[":
            brackets += 1
        elif c == "]":
            brackets -= 1
            if brackets < 0:
                raise RuntimeError(f"Negative bracket depth in {label} at offset {i}")
        i += 1
    if braces != 0 or parens != 0 or brackets != 0:
        raise RuntimeError(
            f"C/ObjC balance check FAILED for {label}: braces={braces} parens={parens} brackets={brackets}"
        )


def apply_edits(path: Path, edits: list[tuple[str, str, str, str]], dry_run: bool) -> tuple[int, int]:
    if not path.exists():
        raise FileNotFoundError(f"Missing target file: {path}")
    orig = path.read_text(encoding="utf-8")
    check_c_balance(orig, f"{path.name} (before)")
    cur = orig
    applied = 0
    skipped = 0
    for name, marker, target, replacement in edits:
        if marker in cur:
            skipped += 1
            print(f"  [SKIP]  {path.name}: {name}")
            continue
        cnt = cur.count(target)
        if cnt != 1:
            raise RuntimeError(
                f"Anchor mismatch in {path.name} [{name}]: expected 1 occurrence, found {cnt}"
            )
        cur = cur.replace(target, replacement, 1)
        applied += 1
        print(f"  [APPLY] {path.name}: {name}")
    check_c_balance(cur, f"{path.name} (after)")
    if applied > 0 and not dry_run:
        path.write_text(cur, encoding="utf-8")
    return applied, skipped


def install_header(ul_src: Path, dry_run: bool) -> tuple[int, int]:
    src = HERE / "vayu_f42_03_logic.h"
    dst = ul_src / "vayu_f42_03_logic.h"
    if not src.exists():
        raise FileNotFoundError(f"Header missing next to patcher: {src}")
    want = src.read_text(encoding="utf-8")
    if dst.exists() and dst.read_text(encoding="utf-8") == want:
        print(f"  [SKIP]  {dst.name}: already up to date")
        return 0, 1
    if not dry_run:
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src, dst)
    print(f"  [APPLY] {dst.name}: installed into userland/src/")
    return 1, 0


def build_patch_plan(ul_src: Path) -> list[tuple[Path, list[tuple[str, str, str, str]]]]:
    plan: list[tuple[Path, list[tuple[str, str, str, str]]]] = []

    # ------------------------------------------------------------------
    # 1. apphangd.m — wire explicit_dial_err, saw_modem_call & dial_record_gen
    # ------------------------------------------------------------------
    plan.append((
        ul_src / "apphangd.m",
        [
            (
                "include_f42_03_logic",
                "vayu_f42_03_logic.h",
                '#include "vayu_street_net_power_logic.h"\n',
                '#include "vayu_street_net_power_logic.h"\n'
                '#include "vayu_f42_03_logic.h"\n',
            ),
            (
                "add_explicit_dial_err_fields",
                "dial_write_err",
                '\tuint64_t dial_started_ms;       /* f41-04: CSFB dial grace timestamp */\n'
                '};\n',
                '\tuint64_t dial_started_ms;       /* f41-04: CSFB dial grace timestamp */\n'
                '\tBOOL dial_write_err;            /* f42-03: native_dial() write error flag */\n'
                '\tBOOL saw_modem_call;            /* f42-03: modem already reported >=1 call for this dial */\n'
                '\tuint32_t dial_record_gen;       /* f42-03: pre-dial VAYU_VOICE_IOC_RECORD generation */\n'
                '\tBOOL have_dial_gen;             /* f42-03: dial_record_gen valid */\n'
                '};\n',
            ),
            (
                "mark_saw_modem_call_on_new_call",
                "g_call.saw_modem_call = YES;",
                '\t\t\tg_call.proxy = tu_proxy_call(uid, g_call.number, g_call.outgoing, status);\n'
                '\t\t\tg_call.status = status;\n',
                '\t\t\tg_call.proxy = tu_proxy_call(uid, g_call.number, g_call.outgoing, status);\n'
                '\t\t\tg_call.status = status;\n'
                '\t\t\tg_call.saw_modem_call = YES;\n'
                '\t\t\tg_call.dial_write_err = NO;\n',
            ),
            (
                "mark_saw_modem_call_on_existing_call",
                "/* f42-03: modem reported active call */",
                '\t\tif (g_call.call_id != call->id) {\n'
                '\t\t\tif (g_call.outgoing && g_call.status == TU_CALL_STATUS_DIALING) {\n'
                '\t\t\t\tapphanglog("calls: adopting modem call_id %u (was %u while dialing)", call->id, g_call.call_id);\n'
                '\t\t\t\tg_call.call_id = call->id;\n'
                '\t\t\t} else {\n'
                '\t\t\t\treturn;\n'
                '\t\t\t}\n'
                '\t\t}\n',
                '\t\tif (g_call.call_id != call->id) {\n'
                '\t\t\tif (g_call.outgoing && g_call.status == TU_CALL_STATUS_DIALING) {\n'
                '\t\t\t\tapphanglog("calls: adopting modem call_id %u (was %u while dialing)", call->id, g_call.call_id);\n'
                '\t\t\t\tg_call.call_id = call->id;\n'
                '\t\t\t} else {\n'
                '\t\t\t\treturn;\n'
                '\t\t\t}\n'
                '\t\t}\n'
                '\t\t/* f42-03: modem reported active call */\n'
                '\t\tg_call.saw_modem_call = YES;\n',
            ),
            (
                "clear_f42_dial_fields_on_call_ended",
                "g_call.have_dial_gen = NO;",
                '\t\tg_call.call_id = 0;\n'
                '\t\tg_call.status = 0;\n'
                '\t}\n'
                '}\n',
                '\t\tg_call.call_id = 0;\n'
                '\t\tg_call.status = 0;\n'
                '\t\tg_call.dial_started_ms = 0;\n'
                '\t\tg_call.dial_write_err = NO;\n'
                '\t\tg_call.saw_modem_call = NO;\n'
                '\t\tg_call.dial_record_gen = 0;\n'
                '\t\tg_call.have_dial_gen = NO;\n'
                '\t}\n'
                '}\n',
            ),
            (
                "wire_explicit_dial_err_in_voice_poll",
                "vayu_f42_apphang_should_end_call",
                '\t\t\tif (record.calls == 0) {\n'
                '\t\t\t\t@synchronized ([AppHangServer class]) {\n'
                '\t\t\t\t\tif (vayu_f41_voice_poll_should_end_call(apphang_voice_f41_enabled() ? true : false,\n'
                '\t\t\t\t\t    g_call.up ? true : false, g_call.outgoing ? true : false,\n'
                '\t\t\t\t\t    g_call.status == TU_CALL_STATUS_DIALING,\n'
                '\t\t\t\t\t    apphang_uptime_ms(), g_call.dial_started_ms, 0U, false)) {\n'
                '\t\t\t\t\t\tcall_ended(0, "the modem reports no call");\n'
                '\t\t\t\t\t}\n'
                '\t\t\t\t}\n'
                '\t\t\t\tcontinue;\n'
                '\t\t\t}\n',
                '\t\t\tif (record.calls == 0) {\n'
                '\t\t\t\t@synchronized ([AppHangServer class]) {\n'
                '\t\t\t\t\tif (vayu_f42_apphang_should_end_call(apphang_voice_f41_enabled() ? true : false,\n'
                '\t\t\t\t\t    g_call.up ? true : false, g_call.outgoing ? true : false,\n'
                '\t\t\t\t\t    g_call.status == TU_CALL_STATUS_DIALING,\n'
                '\t\t\t\t\t    apphang_uptime_ms(), g_call.dial_started_ms, 0U,\n'
                '\t\t\t\t\t    g_call.dial_write_err ? true : false,\n'
                '\t\t\t\t\t    g_call.saw_modem_call ? true : false,\n'
                '\t\t\t\t\t    g_call.have_dial_gen ? true : false,\n'
                '\t\t\t\t\t    g_call.dial_record_gen, record.generation)) {\n'
                '\t\t\t\t\t\tcall_ended(0, g_call.dial_write_err ? "dial write failed" : "the modem reports no call");\n'
                '\t\t\t\t\t}\n'
                '\t\t\t\t}\n'
                '\t\t\t\tcontinue;\n'
                '\t\t\t}\n',
            ),
            (
                "wire_write_err_and_pre_dial_gen_in_native_dial",
                "pre_dial_rec",
                '\tif (!voice_write_line([NSString stringWithFormat:@"dial %@", number], &error)) {\n'
                '\t\tapphanglog("calls: dial: %s", error.UTF8String);\n'
                '\t\t*failure = error;\n'
                '\t\treturn nil;\n'
                '\t}\n'
                '\tapphanglog("calls: dial (%s) %lu digit(s): written to %s",\n'
                '\t    dial_any_enabled() ? "any number the kernel allows" : "0500 only",\n'
                '\t    (unsigned long)number.length, voice_device_path().UTF8String);\n'
                '\t@synchronized ([AppHangServer class]) {\n'
                '\t\tif (g_call.up && g_call.proxy != nil) {\n'
                '\t\t\t/* The modem takes one call; the previous one is hung up first. */\n'
                '\t\t\tcall_ended(g_call.call_id, "a second dial");\n'
                '\t\t}\n'
                '\t\tcall_id = voice_record_call_id(NO);\n'
                '\t\tg_call.up = YES;\n'
                '\t\tg_call.call_id = call_id;\n'
                '\t\tg_call.outgoing = YES;\n'
                '\t\tg_call.number = number;\n'
                '\t\tg_call.uid = [NSString stringWithFormat:@"%08X-0000-4000-8000-%012X",\n'
                '\t\t    (unsigned)(0x7A000000u | (call_id & 0xffu)), (unsigned long long)call_id];\n'
                '\t\tg_call.status = TU_CALL_STATUS_DIALING;\n'
                '\t\tg_call.dial_started_ms = apphang_uptime_ms();\n'
                '\t\tg_call.proxy = tu_proxy_call(g_call.uid, number, YES, TU_CALL_STATUS_DIALING);\n'
                '\t\tcall = g_call.proxy;\n'
                '\t}\n',
                '\tstruct vayu_voice_record pre_dial_rec;\n'
                '\tBOOL have_pre_gen = voice_read_record(&pre_dial_rec);\n'
                '\tif (!voice_write_line([NSString stringWithFormat:@"dial %@", number], &error)) {\n'
                '\t\tapphanglog("calls: dial: %s", error.UTF8String);\n'
                '\t\t@synchronized ([AppHangServer class]) {\n'
                '\t\t\tif (g_call.up) {\n'
                '\t\t\t\tg_call.dial_write_err = YES;\n'
                '\t\t\t}\n'
                '\t\t}\n'
                '\t\t*failure = error;\n'
                '\t\treturn nil;\n'
                '\t}\n'
                '\tapphanglog("calls: dial (%s) %lu digit(s): written to %s",\n'
                '\t    dial_any_enabled() ? "any number the kernel allows" : "0500 only",\n'
                '\t    (unsigned long)number.length, voice_device_path().UTF8String);\n'
                '\t@synchronized ([AppHangServer class]) {\n'
                '\t\tif (g_call.up && g_call.proxy != nil) {\n'
                '\t\t\t/* The modem takes one call; the previous one is hung up first. */\n'
                '\t\t\tcall_ended(g_call.call_id, "a second dial");\n'
                '\t\t}\n'
                '\t\tcall_id = voice_record_call_id(NO);\n'
                '\t\tg_call.up = YES;\n'
                '\t\tg_call.call_id = call_id;\n'
                '\t\tg_call.outgoing = YES;\n'
                '\t\tg_call.number = number;\n'
                '\t\tg_call.uid = [NSString stringWithFormat:@"%08X-0000-4000-8000-%012X",\n'
                '\t\t    (unsigned)(0x7A000000u | (call_id & 0xffu)), (unsigned long long)call_id];\n'
                '\t\tg_call.status = TU_CALL_STATUS_DIALING;\n'
                '\t\tg_call.dial_started_ms = apphang_uptime_ms();\n'
                '\t\tg_call.dial_write_err = NO;\n'
                '\t\tg_call.saw_modem_call = NO;\n'
                '\t\tg_call.have_dial_gen = have_pre_gen;\n'
                '\t\tg_call.dial_record_gen = have_pre_gen ? pre_dial_rec.generation : 0U;\n'
                '\t\tg_call.proxy = tu_proxy_call(g_call.uid, number, YES, TU_CALL_STATUS_DIALING);\n'
                '\t\tcall = g_call.proxy;\n'
                '\t}\n',
            ),
        ],
    ))

    # ------------------------------------------------------------------
    # 2. ctshimd.m — runtime bootpd / MobileInternetSharing re-enable FSM
    # ------------------------------------------------------------------
    plan.append((
        ul_src / "ctshimd.m",
        [
            (
                "include_f42_03_logic_and_spawn",
                "vayu_f42_03_logic.h",
                '#include "vayu_street_net_power_logic.h"\n',
                '#include <spawn.h>\n'
                '#include <sys/stat.h>\n'
                '#include <sys/wait.h>\n'
                '#include "vayu_street_net_power_logic.h"\n'
                '#include "vayu_f42_03_logic.h"\n'
                'extern char **environ;\n',
            ),
            (
                "add_bootpd_runtime_reenable_helpers",
                "tether_guard_bootpd_async",
                'static int\n'
                'tether_interface_up(void)\n',
                '/* f42-03: runtime bootpd / MobileInternetSharing re-enable state machine\n'
                ' * (fixes launchd "user/501: Disabling service com.apple.bootpd" after boot). */\n'
                'static struct vayu_f42_bootpd_guard g_bootpd_guard;\n'
                'static dispatch_queue_t g_bootpd_queue;\n'
                '\n'
                'static int\n'
                'tether_bootpd_is_running(void)\n'
                '{\n'
                '\tint mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };\n'
                '\tsize_t len = 0;\n'
                '\tstruct kinfo_proc *procs = NULL;\n'
                '\tint running = 0;\n'
                '\n'
                '\tif (sysctl(mib, 3, NULL, &len, NULL, 0) != 0 || len == 0) {\n'
                '\t\treturn 0;\n'
                '\t}\n'
                '\tlen += sizeof(struct kinfo_proc) * 8;\n'
                '\tprocs = (struct kinfo_proc *)malloc(len);\n'
                '\tif (procs == NULL) {\n'
                '\t\treturn 0;\n'
                '\t}\n'
                '\tif (sysctl(mib, 3, procs, &len, NULL, 0) == 0) {\n'
                '\t\tsize_t count = len / sizeof(struct kinfo_proc);\n'
                '\t\tfor (size_t i = 0; i < count; i++) {\n'
                '\t\t\tif (strcmp(procs[i].kp_proc.p_comm, "bootpd") == 0) {\n'
                '\t\t\t\trunning = 1;\n'
                '\t\t\t\tbreak;\n'
                '\t\t\t}\n'
                '\t\t}\n'
                '\t}\n'
                '\tfree(procs);\n'
                '\treturn running;\n'
                '}\n'
                '\n'
                'static int\n'
                'tether_clear_disabled_plist(const char *path, const char *label, bool dry_probe)\n'
                '{\n'
                '\tstatic char in_buf[16384], out_buf[16384];\n'
                '\tint fd = open(path, O_RDONLY);\n'
                '\tif (fd < 0) {\n'
                '\t\treturn 0;\n'
                '\t}\n'
                '\tssize_t got = read(fd, in_buf, sizeof(in_buf));\n'
                '\tclose(fd);\n'
                '\tif (got <= 0 || (size_t)got >= sizeof(in_buf)) {\n'
                '\t\treturn 0;\n'
                '\t}\n'
                '\tsize_t out_len = 0;\n'
                '\tint rc = vayu_f42_plist_clear_disabled_buf(in_buf, (size_t)got, label,\n'
                '\t    out_buf, sizeof(out_buf), &out_len);\n'
                '\tif (rc != VAYU_F42_PLIST_CLEARED) {\n'
                '\t\treturn 0;\n'
                '\t}\n'
                '\tif (dry_probe) {\n'
                '\t\treturn 1;\n'
                '\t}\n'
                '\tstruct stat st;\n'
                '\tmode_t mode = (stat(path, &st) == 0) ? (st.st_mode & 07777) : 0644;\n'
                '\tfd = open(path, O_WRONLY | O_TRUNC, 0);\n'
                '\tif (fd >= 0) {\n'
                '\t\tssize_t wrote = write(fd, out_buf, out_len);\n'
                '\t\tclose(fd);\n'
                '\t\t(void)chmod(path, mode);\n'
                '\t\tif (wrote == (ssize_t)out_len) {\n'
                '\t\t\tctlog("tethering: f42-03 cleared Disabled for %s in %s", label, path);\n'
                '\t\t\treturn 1;\n'
                '\t\t}\n'
                '\t}\n'
                '\treturn 0;\n'
                '}\n'
                '\n'
                'static const char *\n'
                'tether_find_launchctl(void)\n'
                '{\n'
                '\tstatic const char *const paths[] = {\n'
                '\t\t"/bin/launchctl", "/usr/bin/launchctl", "/var/jb/bin/launchctl"\n'
                '\t};\n'
                '\tfor (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {\n'
                '\t\tif (access(paths[i], X_OK) == 0) {\n'
                '\t\t\treturn paths[i];\n'
                '\t\t}\n'
                '\t}\n'
                '\treturn NULL;\n'
                '}\n'
                '\n'
                'static void\n'
                'tether_run_launchctl(const char *cmd, const char *arg1, const char *arg2)\n'
                '{\n'
                '\tconst char *bin = tether_find_launchctl();\n'
                '\tif (bin == NULL) {\n'
                '\t\treturn;\n'
                '\t}\n'
                '\tchar *argv[5];\n'
                '\tint idx = 0;\n'
                '\targv[idx++] = (char *)bin;\n'
                '\targv[idx++] = (char *)cmd;\n'
                '\tif (arg1 != NULL) argv[idx++] = (char *)arg1;\n'
                '\tif (arg2 != NULL) argv[idx++] = (char *)arg2;\n'
                '\targv[idx] = NULL;\n'
                '\tposix_spawn_file_actions_t fa;\n'
                '\tposix_spawn_file_actions_init(&fa);\n'
                '\tposix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);\n'
                '\tposix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);\n'
                '\tposix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);\n'
                '\tpid_t pid = 0;\n'
                '\tint err = posix_spawn(&pid, bin, &fa, NULL, argv, environ);\n'
                '\tposix_spawn_file_actions_destroy(&fa);\n'
                '\tif (err == 0 && pid > 0) {\n'
                '\t\tint status = 0;\n'
                '\t\t(void)waitpid(pid, &status, 0);\n'
                '\t}\n'
                '}\n'
                '\n'
                'static int tether_interface_up(void);\n'
                '\n'
                'static void\n'
                'tether_guard_bootpd_async(void)\n'
                '{\n'
                '\tif (!g_hotspot_fix) {\n'
                '\t\treturn;\n'
                '\t}\n'
                '\tstatic dispatch_once_t once;\n'
                '\tdispatch_once(&once, ^{\n'
                '\t\tvayu_f42_bootpd_guard_init(&g_bootpd_guard);\n'
                '\t\tg_bootpd_queue = dispatch_queue_create("com.vayu.ctshim.bootpd", DISPATCH_QUEUE_SERIAL);\n'
                '\t});\n'
                '\tdispatch_async(g_bootpd_queue, ^{\n'
                '\t\tstatic const char *const plists[] = {\n'
                '\t\t\t"/private/var/db/com.apple.xpc.launchd/disabled.plist",\n'
                '\t\t\t"/private/var/db/com.apple.xpc.launchd/disabled.501.plist",\n'
                '\t\t};\n'
                '\t\tstatic const char *const labels[] = {\n'
                '\t\t\t"com.apple.bootpd",\n'
                '\t\t\t"com.apple.MobileInternetSharing",\n'
                '\t\t};\n'
                '\t\tbool asserted = g_tether_asserted != 0;\n'
                '\t\tbool wan_ready = (tether_pdp_if_ready() != 0 || tether_data_call_up() != 0);\n'
                '\t\tbool bridge_up = tether_interface_up() != 0;\n'
                '\t\tbool bootpd_up = tether_bootpd_is_running() != 0;\n'
                '\t\tbool disabled_disk = false;\n'
                '\t\tif (asserted && wan_ready) {\n'
                '\t\t\tfor (size_t p = 0; p < 2 && !disabled_disk; p++) {\n'
                '\t\t\t\tfor (size_t l = 0; l < 2 && !disabled_disk; l++) {\n'
                '\t\t\t\t\tif (tether_clear_disabled_plist(plists[p], labels[l], true) != 0) {\n'
                '\t\t\t\t\t\tdisabled_disk = true;\n'
                '\t\t\t\t\t}\n'
                '\t\t\t\t}\n'
                '\t\t\t}\n'
                '\t\t}\n'
                '\t\tuint64_t now_ms = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000ULL;\n'
                '\t\tstruct vayu_f42_bootpd_actions act = vayu_f42_bootpd_guard_step(\n'
                '\t\t    &g_bootpd_guard, true, asserted, wan_ready, bridge_up, bootpd_up, disabled_disk, now_ms);\n'
                '\t\tif (act.clear_disabled_plists) {\n'
                '\t\t\tfor (size_t p = 0; p < 2; p++) {\n'
                '\t\t\t\tfor (size_t l = 0; l < 2; l++) {\n'
                '\t\t\t\t\t(void)tether_clear_disabled_plist(plists[p], labels[l], false);\n'
                '\t\t\t\t}\n'
                '\t\t\t}\n'
                '\t\t}\n'
                '\t\tif (act.ensure_ip_forwarding) {\n'
                '\t\t\tint fwd = 1;\n'
                '\t\t\t(void)sysctlbyname("net.inet.ip.forwarding", NULL, NULL, &fwd, sizeof(fwd));\n'
                '\t\t}\n'
                '\t\tif (act.enable_launchd_domains) {\n'
                '\t\t\ttether_run_launchctl("enable", "system/com.apple.bootpd", NULL);\n'
                '\t\t\ttether_run_launchctl("enable", "user/501/com.apple.bootpd", NULL);\n'
                '\t\t\ttether_run_launchctl("enable", "system/com.apple.MobileInternetSharing", NULL);\n'
                '\t\t\ttether_run_launchctl("enable", "user/501/com.apple.MobileInternetSharing", NULL);\n'
                '\t\t\tctlog("tethering: f42-03 re-enabled bootpd/MIS in launchd (asserted=%d wan=%d bridge=%d bootpd=%d)",\n'
                '\t\t\t    asserted ? 1 : 0, wan_ready ? 1 : 0, bridge_up ? 1 : 0, bootpd_up ? 1 : 0);\n'
                '\t\t}\n'
                '\t\tif (act.kickstart_bootpd) {\n'
                '\t\t\ttether_run_launchctl("kickstart", "-p", "system/com.apple.bootpd");\n'
                '\t\t\tctlog("tethering: f42-03 kickstarted system/com.apple.bootpd (bridge UP, DHCP absent)");\n'
                '\t\t}\n'
                '\t});\n'
                '}\n'
                '\n'
                'static int\n'
                'tether_interface_up(void)\n',
            ),
            (
                "hook_bootpd_guard_on_tether_assert",
                "/* f42-03: guard bootpd on tether assert */",
                '\tg_tether_asserted = wanted;\n'
                '\tnotify_tethering_clients();\n'
                '\treturn 1;\n',
                '\tg_tether_asserted = wanted;\n'
                '\t/* f42-03: guard bootpd on tether assert */\n'
                '\tif (g_hotspot_fix) {\n'
                '\t\ttether_guard_bootpd_async();\n'
                '\t}\n'
                '\tnotify_tethering_clients();\n'
                '\treturn 1;\n',
            ),
            (
                "hook_bootpd_guard_in_poll_state",
                "/* f42-03: keep bootpd enabled while hotspot asserted */",
                '\t\tif (tether_state != last_tether_state) {\n'
                '\t\t\tlast_tether_state = tether_state;\n'
                '\t\t\tnotify_tethering_clients();\n'
                '\t\t}\n'
                '\t}\n',
                '\t\tif (tether_state != last_tether_state) {\n'
                '\t\t\tlast_tether_state = tether_state;\n'
                '\t\t\tnotify_tethering_clients();\n'
                '\t\t}\n'
                '\t\t/* f42-03: keep bootpd enabled while hotspot asserted */\n'
                '\t\tif (g_hotspot_fix && tether_asserted_now()) {\n'
                '\t\t\ttether_guard_bootpd_async();\n'
                '\t\t}\n'
                '\t}\n',
            ),
        ],
    ))

    return plan


def main() -> int:
    ap = argparse.ArgumentParser(description="Apply F42-03 userland fixes (on top of f41) to i16 userland/src.")
    ap.add_argument("--ul-src", required=True, type=Path, help="Path to i16-f12/ul/userland/src (post-f41)")
    ap.add_argument("--dry-run", action="store_true", help="Validate anchors and brace balance without writing")
    args = ap.parse_args()

    total_applied = 0
    total_skipped = 0
    a, s = install_header(args.ul_src, args.dry_run)
    total_applied += a
    total_skipped += s

    for path, edits in build_patch_plan(args.ul_src):
        a, s = apply_edits(path, edits, args.dry_run)
        total_applied += a
        total_skipped += s

    print(f"\n[f42-03 userland] summary: applied={total_applied} skipped={total_skipped} dry_run={args.dry_run}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
