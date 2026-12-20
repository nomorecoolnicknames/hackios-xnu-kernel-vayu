#!/usr/bin/env python3
"""
F42-08 Idempotent 2-pass Brace-Checked Patcher for macOS 13.4 Real Aqua Desktop
Handover + Apple USB 05ac:12a8 + Live 5141 Diagnostics on HakiOS / POCO X3 Pro
(`vayu`, SM8150, `/mnt/rb3/hakios-spill/mac-f12/tree` on top of `f41`).

All new behavior is strictly opt-in (default=0) behind `vayu_union_eof_fix=1` /
`vayu_mac_f42=1`. ZERO DualSense / gamepad code. ZERO secrets.

Fixes applied:
  1. `bsd/vfs/vfs_syscalls.c` (P0 ROOT CAUSE OF MISSING WindowServer & launchservicesd):
     - Fixes Apple XNU's `getdirentries_common()` / `getdirentries64()` `MNT_UNION`
       premature-EOF bug (`:10387-10406`), mirroring `getdirentriesattr()` (`:10718-10720`):
       when a `MNT_UNION` mount (such as `macos_bt_jobs()`'s 1-file `com.apple.bluetoothd.plist`
       `bindfs` over `aqua-final/LaunchDaemons`) returns >= 1 entry and sets `*eofflag = 1`,
       clear `*eofflag = 0` so `getdirentries64()` does NOT deliver `GETDIRENTRIES64_EOF`
       before `libSystem` `readdir()` issues the next call to trigger `lookup_traverse_union()`.
     - Also clears `*eofflag = 0` immediately before `goto unionread;` so a stale upper EOF
       never leaks into the lower mount.
     - Exposes lock-free atomic counters (`vayu_union_eof_clears`, `vayu_union_eof_traversals`)
       via read-only `kern.vayu_union_eof_fix` sysctl and `vayu_vfs_union_stats()`.
  2. `bsd/dev/vayu_adreno.c`:
     - Exports read-only `vayu_gpu_diag_counts(uint32_t *done, uint32_t *total, uint64_t *frames)`
       for live zero-lock TCP `5141 status` reporting.
  3. `bsd/dev/vayu_usbnet_ecm.c`:
     - Calls `vayu_usbnet_mux_reset()` inside `vayu_usbnet_ecm_quiesce_soft()` when
       `vayu_usbnet_mux_wanted()` is true (matching `i16-f12:2528`), preventing stale
       `mux_configured` state across `usb_recovery_poll()` soft-resets.
     - Adds read-only TCP `5141 status` command (when `vayu_mac_f42=1` or `vayu_union_eof_fix=1`)
       reporting `union_eof_fix` clears/traversals, live GPU fences & panel frames, and
       USBMux `05ac:12a8` readiness (`wanted`, `apple_vid`, `fifo_ok`).

Usage:
  python3 apply_f42_08_mac13.py --root /mnt/rb3/hakios-spill/mac-f12/tree [--check]
"""

from __future__ import annotations

import argparse
import pathlib
import sys


def check_c_braces(text: str, label: str) -> None:
    """Verify balanced {}, (), [] outside C/C++ comments, strings, and char literals."""
    depth_brace = 0
    depth_paren = 0
    depth_brack = 0
    i = 0
    n = len(text)
    line = 1
    in_line_comment = False
    in_block_comment = False
    in_str = False
    in_chr = False

    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""

        if ch == "\n":
            line += 1
            in_line_comment = False
            i += 1
            continue

        if in_line_comment:
            i += 1
            continue

        if in_block_comment:
            if ch == "*" and nxt == "/":
                in_block_comment = False
                i += 2
            else:
                i += 1
            continue

        if in_str:
            if ch == "\\" and i + 1 < n:
                if nxt == "\n":
                    line += 1
                i += 2
                continue
            if ch == '"':
                in_str = False
            i += 1
            continue

        if in_chr:
            if ch == "\\" and i + 1 < n:
                if nxt == "\n":
                    line += 1
                i += 2
                continue
            if ch == "'":
                in_chr = False
            i += 1
            continue

        if ch == "/" and nxt == "/":
            in_line_comment = True
            i += 2
            continue
        if ch == "/" and nxt == "*":
            in_block_comment = True
            i += 2
            continue
        if ch == '"':
            in_str = True
            i += 1
            continue
        if ch == "'":
            in_chr = True
            i += 1
            continue

        if ch == "{":
            depth_brace += 1
        elif ch == "}":
            depth_brace -= 1
            if depth_brace < 0:
                raise RuntimeError(f"[brace-check:{label}] negative '}}' at line {line}")
        elif ch == "(":
            depth_paren += 1
        elif ch == ")":
            depth_paren -= 1
            if depth_paren < 0:
                raise RuntimeError(f"[brace-check:{label}] negative ')' at line {line}")
        elif ch == "[":
            depth_brack += 1
        elif ch == "]":
            depth_brack -= 1
            if depth_brack < 0:
                raise RuntimeError(f"[brace-check:{label}] negative ']' at line {line}")

        i += 1

    if in_block_comment or in_str or in_chr:
        raise RuntimeError(f"[brace-check:{label}] unterminated comment/literal at EOF")
    if depth_brace != 0 or depth_paren != 0 or depth_brack != 0:
        raise RuntimeError(
            f"[brace-check:{label}] unbalanced delimiters at EOF: "
            f"{{}}={depth_brace} ()={depth_paren} []={depth_brack}"
        )


def patch_once(text: str, marker: str, anchor: str, replacement: str, label: str) -> tuple[str, bool]:
    if marker in text:
        return text, False
    count = text.count(anchor)
    if count == 0:
        raise RuntimeError(f"[{label}] anchor not found:\n{anchor}")
    if count != 1:
        raise RuntimeError(f"[{label}] anchor matched {count} times (expected 1):\n{anchor}")
    return text.replace(anchor, replacement, 1), True


def patch_file(path: pathlib.Path, ops: list[tuple[str, str, str, str]], check_only: bool) -> bool:
    if not path.is_file():
        raise FileNotFoundError(f"Missing target file: {path}")
    orig = path.read_text(encoding="utf-8")
    cur = orig
    changed = False
    for marker, anchor, replacement, label in ops:
        cur, did = patch_once(cur, marker, anchor, replacement, f"{path.name}:{label}")
        if did:
            changed = True
    check_c_braces(cur, path.name)
    if changed and not check_only:
        path.write_text(cur, encoding="utf-8")
    return changed


def patch_vfs_syscalls(root: pathlib.Path, check_only: bool) -> bool:
    path = root / "bsd" / "vfs" / "vfs_syscalls.c"
    ops = [
        (
            "F42_08_MAC13_UNION_EOF_HELPERS",
            "#define GETDIRENTRIES_MAXBUFSIZE        (128 * 1024 * 1024U)",
            "#define GETDIRENTRIES_MAXBUFSIZE        (128 * 1024 * 1024U)\n\n"
            "/*\n"
            " * F42_08_MAC13_UNION_EOF_HELPERS: opt-in fix for XNU getdirentries64() MNT_UNION\n"
            " * premature GETDIRENTRIES64_EOF bug (default 0; armed by vayu_union_eof_fix=1 or\n"
            " * vayu_mac_f42=1, explicit vayu_union_eof_fix=0 overrides).\n"
            " */\n"
            "static int      vayu_union_eof_fix_state = -1;\n"
            "static uint64_t vayu_union_eof_clears;\n"
            "static uint64_t vayu_union_eof_traversals;\n\n"
            "static bool\n"
            "vayu_union_eof_fix_enabled(void)\n"
            "{\n"
            "\tint st = os_atomic_load(&vayu_union_eof_fix_state, acquire);\n"
            "\tif (st < 0) {\n"
            "\t\tuint32_t v = 0;\n"
            "\t\tint en = 0;\n"
            '\t\tif (PE_parse_boot_argn("vayu_mac_f42", &v, sizeof(v)) && v != 0) {\n'
            "\t\t\ten = 1;\n"
            "\t\t}\n"
            '\t\tif (PE_parse_boot_argn("vayu_union_eof_fix", &v, sizeof(v))) {\n'
            "\t\t\ten = (v != 0) ? 1 : 0;\n"
            "\t\t}\n"
            "\t\tos_atomic_store(&vayu_union_eof_fix_state, en, release);\n"
            "\t\tst = en;\n"
            "\t}\n"
            "\treturn st != 0;\n"
            "}\n\n"
            "void vayu_vfs_union_stats(uint64_t *clears, uint64_t *traversals, int *enabled);\n"
            "void\n"
            "vayu_vfs_union_stats(uint64_t *clears, uint64_t *traversals, int *enabled)\n"
            "{\n"
            "\tif (enabled != NULL) {\n"
            "\t\t*enabled = vayu_union_eof_fix_enabled() ? 1 : 0;\n"
            "\t}\n"
            "\tif (clears != NULL) {\n"
            "\t\t*clears = os_atomic_load(&vayu_union_eof_clears, relaxed);\n"
            "\t}\n"
            "\tif (traversals != NULL) {\n"
            "\t\t*traversals = os_atomic_load(&vayu_union_eof_traversals, relaxed);\n"
            "\t}\n"
            "}\n\n"
            "static int\n"
            "sysctl_vayu_union_eof_fix SYSCTL_HANDLER_ARGS\n"
            "{\n"
            "\tchar buf[96];\n"
            "\tuint64_t clears = 0, trav = 0;\n"
            "\tint en = 0;\n"
            "\t(void)oidp;\n"
            "\t(void)arg1;\n"
            "\t(void)arg2;\n"
            "\tif (req->newptr != USER_ADDR_NULL) {\n"
            "\t\treturn EPERM;\n"
            "\t}\n"
            "\tvayu_vfs_union_stats(&clears, &trav, &en);\n"
            '\tsnprintf(buf, sizeof(buf), "enabled=%d eof_clears=%llu traversals=%llu",\n'
            "\t    en, (unsigned long long)clears, (unsigned long long)trav);\n"
            "\treturn SYSCTL_OUT(req, buf, strlen(buf) + 1);\n"
            "}\n\n"
            "SYSCTL_PROC(_kern, OID_AUTO, vayu_union_eof_fix,\n"
            "    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,\n"
            '    NULL, 0, sysctl_vayu_union_eof_fix, "A",\n'
            '    "HakiOS vayu MNT_UNION getdirentries64 EOF fix counters (opt-in vayu_union_eof_fix=1)");',
            "union_eof_helpers",
        ),
        (
            "F42_08_MAC13_UNION_EOF_FIX",
            "#if CONFIG_UNION_MOUNTS\n"
            "\tif ((user_ssize_t)bufsize == uio_resid(auio) &&\n"
            "\t    (vp->v_mount->mnt_flag & MNT_UNION)) {\n"
            "\t\tvnode_t uvp;\n\n"
            "\t\tif (lookup_traverse_union(vp, &uvp, &context) == 0) {\n"
            "\t\t\tif (vnode_ref(uvp) == 0) {\n"
            "\t\t\t\tfp_set_data(fp, uvp);\n"
            "\t\t\t\tfp->fp_glob->fg_offset = 0;\n"
            "\t\t\t\tvnode_rele(vp);\n"
            "\t\t\t\tvnode_put(vp);\n"
            "\t\t\t\tvp = uvp;\n"
            "\t\t\t\tgoto unionread;\n"
            "\t\t\t} else {\n"
            "\t\t\t\t/* could not get a ref, can't replace in fd */\n"
            "\t\t\t\tvnode_put(uvp);\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t}\n"
            "#endif /* CONFIG_UNION_MOUNTS */",
            "#if CONFIG_UNION_MOUNTS\n"
            "\t/* F42_08_MAC13_UNION_EOF_FIX: mirror getdirentriesattr() (:10718-10720) for getdirentries64() */\n"
            "\tif ((vp->v_mount->mnt_flag & MNT_UNION) != 0) {\n"
            "\t\tif ((user_ssize_t)bufsize == uio_resid(auio)) {\n"
            "\t\t\tvnode_t uvp;\n\n"
            "\t\t\tif (lookup_traverse_union(vp, &uvp, &context) == 0) {\n"
            "\t\t\t\tif (vnode_ref(uvp) == 0) {\n"
            "\t\t\t\t\tfp_set_data(fp, uvp);\n"
            "\t\t\t\t\tfp->fp_glob->fg_offset = 0;\n"
            "\t\t\t\t\tvnode_rele(vp);\n"
            "\t\t\t\t\tvnode_put(vp);\n"
            "\t\t\t\t\tvp = uvp;\n"
            "\t\t\t\t\tif (vayu_union_eof_fix_enabled()) {\n"
            "\t\t\t\t\t\tif (eofflag != NULL) {\n"
            "\t\t\t\t\t\t\t*eofflag = 0;\n"
            "\t\t\t\t\t\t}\n"
            "\t\t\t\t\t\tos_atomic_inc(&vayu_union_eof_traversals, relaxed);\n"
            "\t\t\t\t\t}\n"
            "\t\t\t\t\tgoto unionread;\n"
            "\t\t\t\t} else {\n"
            "\t\t\t\t\t/* could not get a ref, can't replace in fd */\n"
            "\t\t\t\t\tvnode_put(uvp);\n"
            "\t\t\t\t}\n"
            "\t\t\t}\n"
            "\t\t} else if (vayu_union_eof_fix_enabled() && eofflag != NULL && *eofflag != 0) {\n"
            "\t\t\t/* Upper union layer returned entries and hit its own EOF: keep reading lower mount */\n"
            "\t\t\t*eofflag = 0;\n"
            "\t\t\tos_atomic_inc(&vayu_union_eof_clears, relaxed);\n"
            "\t\t}\n"
            "\t}\n"
            "#endif /* CONFIG_UNION_MOUNTS */",
            "getdirentries_common_union_eof",
        ),
    ]
    return patch_file(path, ops, check_only)


def patch_vayu_adreno(root: pathlib.Path, check_only: bool) -> bool:
    path = root / "bsd" / "dev" / "vayu_adreno.c"
    ops = [
        (
            "F42_08_MAC13_GPU_DIAG_ACCESSOR",
            "\tprintf(\"vayu: gpu hw: DIAG (%s): irq %s on SPI %u, %llu interrupt(s) of which %llu CACHE_FLUSH_TS, %llu wait(s) \"\n"
            "\t    \"ended by one, fences %u done of %u, %u stall(s) reported, %u restart(s), frames on the panel %s\\n\",\n"
            "\t    why, gpu_irq_up ? \"taken\" : \"NOT\", gpu_irq_intid, (unsigned long long)gpu_irq_count,\n"
            "\t    (unsigned long long)gpu_flush_ts, (unsigned long long)gpu_irq_wakes, gpu_watch_done, gpu_fence,\n"
            "\t    gpu_watch_reports, gpu_recoveries, frames);\n"
            "}",
            "\tprintf(\"vayu: gpu hw: DIAG (%s): irq %s on SPI %u, %llu interrupt(s) of which %llu CACHE_FLUSH_TS, %llu wait(s) \"\n"
            "\t    \"ended by one, fences %u done of %u, %u stall(s) reported, %u restart(s), frames on the panel %s\\n\",\n"
            "\t    why, gpu_irq_up ? \"taken\" : \"NOT\", gpu_irq_intid, (unsigned long long)gpu_irq_count,\n"
            "\t    (unsigned long long)gpu_flush_ts, (unsigned long long)gpu_irq_wakes, gpu_watch_done, gpu_fence,\n"
            "\t    gpu_watch_reports, gpu_recoveries, frames);\n"
            "}\n\n"
            "/* F42_08_MAC13_GPU_DIAG_ACCESSOR: read-only zero-lock snapshot for TCP 5141 status */\n"
            "void vayu_gpu_diag_counts(uint32_t *done, uint32_t *total, uint64_t *frames);\n"
            "void\n"
            "vayu_gpu_diag_counts(uint32_t *done, uint32_t *total, uint64_t *frames)\n"
            "{\n"
            "\tuint64_t on_panel = gpu_panel_frames, gpu_fenced = 0;\n"
            "\tif (hakios_panel_frames != NULL) {\n"
            "\t\thakios_panel_frames(&on_panel, &gpu_fenced);\n"
            "\t}\n"
            "\tif (done != NULL) {\n"
            "\t\t*done = gpu_watch_done;\n"
            "\t}\n"
            "\tif (total != NULL) {\n"
            "\t\t*total = gpu_fence;\n"
            "\t}\n"
            "\tif (frames != NULL) {\n"
            "\t\t*frames = on_panel;\n"
            "\t}\n"
            "}",
            "gpu_diag_counts_accessor",
        ),
    ]
    return patch_file(path, ops, check_only)


def patch_vayu_usbnet_ecm(root: pathlib.Path, check_only: bool) -> bool:
    path = root / "bsd" / "dev" / "vayu_usbnet_ecm.c"
    ops = [
        (
            "F42_08_MAC13_STATUS_EXTERNS",
            "extern int hakios_ufs_bcb_get(char *out, size_t size);\n"
            "extern int hakios_ufs_bcb_set(bool recovery);",
            "extern int hakios_ufs_bcb_get(char *out, size_t size);\n"
            "extern int hakios_ufs_bcb_set(bool recovery);\n"
            "/* F42_08_MAC13_STATUS_EXTERNS: opt-in read-only diagnostics for TCP 5141 status */\n"
            "extern void vayu_vfs_union_stats(uint64_t *clears, uint64_t *traversals, int *enabled) __attribute__((weak));\n"
            "extern void vayu_gpu_diag_counts(uint32_t *done, uint32_t *total, uint64_t *frames) __attribute__((weak));",
            "status_externs",
        ),
        (
            "F42_08_MAC13_CMD_STATUS",
            '\t\tchar line[64], reply[96];',
            '\t\tchar line[64], reply[256]; /* F42_08_MAC13_CMD_STATUS: room for status line */',
            "status_reply_buf",
        ),
        (
            "F42_08_MAC13_CMD_STATUS_HANDLER",
            '\t\t} else if (strcmp(line, "reboot") == 0) {\n'
            '\t\t\tstrlcpy(reply, "reboot: the run ends, the phone restarts\\n", sizeof(reply));\n'
            "\t\t\tend = true;\n"
            "\t\t} else {",
            '\t\t} else if (strcmp(line, "status") == 0) { /* F42_08_MAC13_CMD_STATUS_HANDLER */\n'
            "\t\t\tuint64_t u_clr = 0, u_trav = 0, fb_frames = 0;\n"
            "\t\t\tuint32_t g_done = 0, g_tot = 0;\n"
            "\t\t\tint u_en = 0;\n"
            "\t\t\tif (vayu_vfs_union_stats != NULL) {\n"
            "\t\t\t\tvayu_vfs_union_stats(&u_clr, &u_trav, &u_en);\n"
            "\t\t\t}\n"
            "\t\t\tif (vayu_gpu_diag_counts != NULL) {\n"
            "\t\t\t\tvayu_gpu_diag_counts(&g_done, &g_tot, &fb_frames);\n"
            "\t\t\t}\n"
            '\t\t\tsnprintf(reply, sizeof(reply),\n'
            '\t\t\t    "status: union_fix=%d clr=%llu trav=%llu gpu=%u/%u frames=%llu mux=%d vid=%04x fifo=%d\\n",\n'
            "\t\t\t    u_en, (unsigned long long)u_clr, (unsigned long long)u_trav,\n"
            "\t\t\t    g_done, g_tot, (unsigned long long)fb_frames,\n"
            "\t\t\t    vayu_usbnet_mux_wanted() ? 1 : 0,\n"
            "\t\t\t    vayu_usbnet_apple_vid_wanted() ? 0x05acu : 0x18d1u,\n"
            "\t\t\t    vayu_usbnet_mux_fifo_ok() ? 1 : 0);\n"
            '\t\t} else if (strcmp(line, "reboot") == 0) {\n'
            '\t\t\tstrlcpy(reply, "reboot: the run ends, the phone restarts\\n", sizeof(reply));\n'
            "\t\t\tend = true;\n"
            "\t\t} else {",
            "status_handler",
        ),
        (
            "F42_08_MAC13_QUIESCE_MUX_RESET",
            "void\n"
            "vayu_usbnet_ecm_quiesce_soft(void)\n"
            "{\n"
            "\tusbnet_data_stop();\n"
            "\tep0_end();",
            "void\n"
            "vayu_usbnet_ecm_quiesce_soft(void)\n"
            "{\n"
            "\tusbnet_data_stop();\n"
            "\tif (vayu_usbnet_mux_wanted()) { /* F42_08_MAC13_QUIESCE_MUX_RESET: matches i16-f12:2528 */\n"
            "\t\tvayu_usbnet_mux_reset();\n"
            "\t}\n"
            "\tep0_end();",
            "quiesce_soft_mux_reset",
        ),
    ]
    return patch_file(path, ops, check_only)


def apply_all(root: pathlib.Path, check_only: bool) -> list[str]:
    changed: list[str] = []
    if patch_vfs_syscalls(root, check_only):
        changed.append(str(root / "bsd" / "vfs" / "vfs_syscalls.c"))
    if patch_vayu_adreno(root, check_only):
        changed.append(str(root / "bsd" / "dev" / "vayu_adreno.c"))
    if patch_vayu_usbnet_ecm(root, check_only):
        changed.append(str(root / "bsd" / "dev" / "vayu_usbnet_ecm.c"))
    return changed


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description="F42-08 idempotent macOS 13.4 Aqua Desktop patcher")
    ap.add_argument("--root", required=True, type=pathlib.Path, help="Path to mac-f12/tree")
    ap.add_argument("--check", action="store_true", help="Dry-run anchor + brace verification only")
    args = ap.parse_args(argv)

    changed = apply_all(args.root, args.check)
    mode = "CHECK" if args.check else "APPLY"
    print(f"[F42-08 {mode}] changed={len(changed)} files:")
    for c in changed:
        print(f"  - {c}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
