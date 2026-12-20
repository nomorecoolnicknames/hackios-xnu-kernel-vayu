#!/usr/bin/env python3
"""
apply_f42_04_i27_kernel.py -- Brace-checked, 2-pass idempotent XNU-12377 kernel patcher
for Round F42-04 (POCO X3 Pro vayu, SM8150, iOS 27), applied on top of F41-06.

Fixes the two remaining kernel root causes behind iOS 27 launchd PID 1 111.8% CPU under
vayu_calm27=2 (while preserving default-0 opt-in and 100% Jetsam floor protection):
  1. bsd/sys/vayu_i27_perf_sleep_logic.h:
       - Adds vayu_calm27_classify_wait_status() + vayu_calm27_record_exit_status() to pace
         rapid non-zero WIFEXITED loops (>= 4 exits with WEXITSTATUS(rv) != 0 in 30s, e.g.
         exit(1) / exit(78) EX_CONFIG) in addition to fatal crash signals (WIFSIGNALED).
       - Raises VAYU_CALM27_MAX_SLEEPERS from 8 -> 32 (and VAYU_CALM27_SLOTS from 32 -> 64)
         so 9th..32nd concurrent loopers never bypass exit-pacing.
       - Expands vayu_calm27_is_protected() with all F42-04 protected core/media/USB/overlay
         daemons (WidgetRenderer*, ReplayKitAngel, vayu_lockdown_bridge, rapportd,
         mediaplaybackd, videocodecd, assetsd, photolibraryd, lockdownd, afcd, usbmuxd, etc.).
       - Updates preboot disable table to 16 verified loopers (removes 2 bogus .appex entries).
  2. bsd/dev/vayu_proclog.c:
       - Updates vayu_calm27_on_exit() in VAYU_CALM27_EXIT_PACE mode (vayu_calm27=2 or
         vayu_calm27_f41=1) to pass full wait status `rv` into vayu_calm27_record_exit_status()
         BEFORE rejecting !WIFSIGNALED(rv), pacing rapid non-zero WIFEXITED loops in the
         dying child's own thread (zero ENOEXEC spin, zero locks held during IOSleep).
       - Fixes TOCTOU race by incrementing vayu_calm_f41_sleepers inside vayu_calm_mtx.
       - Keeps legacy vayu_calm27=1 and default-0 behavior 100% unchanged.
  3. bsd/kern/kern_exit.c:
       - Verifies and hardens the proc_prepareexit() -> vayu_exit_note(p, rv) callsite
         (p != NULL && p != initproc && proc_getpid(p) > 1) so every non-PID0/1 exit
         (both WIFSIGNALED and WIFEXITED) reaches vayu_calm27_on_exit() before NOTE_EXIT/SIGCHLD.

Usage:
  python3 apply_f42_04_i27_kernel.py --xnu /path/to/vayu-shared [--check]
  python3 apply_f42_04_i27_kernel.py --self-test

SPDX-License-Identifier: MIT
"""

import argparse
import os
import pathlib
import py_compile
import re
import shutil
import sys
import tempfile


def strip_c_comments_and_strings(src: str) -> str:
    """Strip C/C++ comments and string/char literals for exact brace/paren balance verification."""
    out = []
    i = 0
    n = len(src)
    state = "code"
    while i < n:
        c = src[i]
        nxt = src[i + 1] if i + 1 < n else ""
        if state == "code":
            if c == "/" and nxt == "/":
                state = "line_comment"
                i += 2
                continue
            if c == "/" and nxt == "*":
                state = "block_comment"
                i += 2
                continue
            if c == '"':
                state = "string"
                i += 1
                continue
            if c == "'":
                state = "char"
                i += 1
                continue
            out.append(c)
            i += 1
        elif state == "line_comment":
            if c == "\n":
                state = "code"
                out.append("\n")
            i += 1
        elif state == "block_comment":
            if c == "*" and nxt == "/":
                state = "code"
                i += 2
            else:
                if c == "\n":
                    out.append("\n")
                i += 1
        elif state == "string":
            if c == "\\" and i + 1 < n:
                i += 2
            elif c == '"':
                state = "code"
                i += 1
            else:
                i += 1
        elif state == "char":
            if c == "\\" and i + 1 < n:
                i += 2
            elif c == "'":
                state = "code"
                i += 1
            else:
                i += 1
    return "".join(out)


def verify_brace_balance(src: str, label: str) -> None:
    """Verify standalone C/C++ source has zero unbalanced braces or parentheses."""
    clean = strip_c_comments_and_strings(src)
    for op, cl in [("{", "}"), ("(", ")")]:
        diff = clean.count(op) - clean.count(cl)
        if diff != 0:
            raise RuntimeError(
                f"[BRACE BALANCE FAILED] {label}: net {op}/{cl} = {diff}"
            )


def verify_brace_delta(before: str, after: str, label: str) -> None:
    """Ensure every patch hunk preserves exact net brace/paren balance (delta == 0)."""
    b = strip_c_comments_and_strings(before)
    a = strip_c_comments_and_strings(after)
    for op, cl in [("{", "}"), ("(", ")")]:
        db = b.count(op) - b.count(cl)
        da = a.count(op) - a.count(cl)
        if db != da:
            raise RuntimeError(
                f"[BRACE CHECK FAILED] {label}: delta({op}/{cl}) changed from {db} to {da}"
            )


def patch_once(path: pathlib.Path, sentinel: str, old: str, new: str, label: str, dry_run: bool) -> bool:
    text = path.read_text(encoding="utf-8")
    if sentinel in text:
        return False
    count = text.count(old)
    if count != 1:
        raise RuntimeError(f"[{label}] expected 1 match in {path}, found {count}")
    updated = text.replace(old, new, 1)
    verify_brace_delta(text, updated, f"{path.name}:{label}")
    if not dry_run:
        tmp = path.with_name(path.name + ".f42_04.tmp")
        tmp.write_text(updated, encoding="utf-8")
        os.replace(tmp, path)
    return True


def install_header(src_header: pathlib.Path, dst_header: pathlib.Path, dry_run: bool) -> bool:
    src_text = src_header.read_text(encoding="utf-8")
    verify_brace_balance(src_text, src_header.name)
    if "VAYU_CALM27_F42_04" not in src_text:
        raise RuntimeError(f"Header {src_header} is missing VAYU_CALM27_F42_04 marker")
    if dst_header.exists():
        old_text = dst_header.read_text(encoding="utf-8")
        if old_text == src_text:
            return False
        verify_brace_delta(old_text, src_text, f"{dst_header.name}:install_f42_04_header")
    if not dry_run:
        dst_header.parent.mkdir(parents=True, exist_ok=True)
        tmp = dst_header.with_name(dst_header.name + ".f42_04.tmp")
        tmp.write_text(src_text, encoding="utf-8")
        os.replace(tmp, dst_header)
    return True


def patch_vayu_proclog(path: pathlib.Path, dry_run: bool) -> int:
    """
    Patch bsd/dev/vayu_proclog.c on top of F41-06 so vayu_calm27=2 paces BOTH:
      - fatal signals (WIFSIGNALED && vayu_calm27_is_crash_signal)
      - rapid non-zero normal exits (WIFEXITED && WEXITSTATUS(rv) != 0)
    with up to VAYU_CALM27_MAX_SLEEPERS (32) concurrent sleepers and atomic race-free accounting.
    """
    text = path.read_text(encoding="utf-8")
    if "F42_04_CALM27_EXIT_PACE" in text:
        return 0

    old_f41 = (
        "\tenum vayu_calm27_mode cmode = vayu_calm27_mode_get();  /* F41_06_CALM27_EXIT_PACE */\n"
        "\tif (cmode == VAYU_CALM27_OFF || p == NULL || !WIFSIGNALED(rv)) {\n"
        "\t\treturn;\n"
        "\t}\n"
        "\tsig = WTERMSIG(rv);\n"
        "\tif (!vayu_calm27_is_crash_signal(sig)) {\n"
        "\t\treturn;\n"
        "\t}\n"
        "\tif (vayu_calm27_protected(p->p_comm) || vayu_calm27_is_protected(p->p_comm)) {\n"
        "\t\treturn;\n"
        "\t}\n"
        "\tif (cmode == VAYU_CALM27_EXIT_PACE) {\n"
        "\t\tuint32_t hold_ms = 0, bursts = 0;\n"
        "\t\tbool can_sleep = (get_preemption_level() == 0 && !ml_at_interrupt_context());\n"
        "\t\tabsolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);\n"
        "\t\tlck_mtx_lock(&vayu_calm_mtx);\n"
        "\t\tvayu_calm_f41_tr.active_sleepers = os_atomic_load(&vayu_calm_f41_sleepers, relaxed);\n"
        "\t\thold_ms = vayu_calm27_record_exit(&vayu_calm_f41_tr, cmode, p->p_comm, sig, now_ns, can_sleep, &bursts);\n"
        "\t\tlck_mtx_unlock(&vayu_calm_mtx);\n"
        "\t\tif (hold_ms > 0) {\n"
        "\t\t\tos_atomic_inc(&vayu_calm_f41_sleepers, relaxed);\n"
        "\t\t\tprintf(\"vayu-calm27: %s crashed %u times in 30s (sig=%d) -> exit-pace %u ms in child (burst %u, ZERO ENOEXEC)\\n\",\n"
        "\t\t\t    p->p_comm, VAYU_CALM27_THRESHOLD, sig, hold_ms, bursts);\n"
        "\t\t\tIOSleep(hold_ms);\n"
        "\t\t\tos_atomic_dec(&vayu_calm_f41_sleepers, relaxed);\n"
        "\t\t}\n"
        "\t\treturn;\n"
        "\t}"
    )

    new_f42 = (
        "\tenum vayu_calm27_mode cmode = vayu_calm27_mode_get();  /* F42_04_CALM27_EXIT_PACE */\n"
        "\tif (cmode == VAYU_CALM27_OFF || p == NULL) {\n"
        "\t\treturn;\n"
        "\t}\n"
        "\tif (vayu_calm27_protected(p->p_comm) || vayu_calm27_is_protected(p->p_comm)) {\n"
        "\t\treturn;\n"
        "\t}\n"
        "\tif (cmode == VAYU_CALM27_EXIT_PACE) {\n"
        "\t\tuint32_t hold_ms = 0, bursts = 0;\n"
        "\t\tenum vayu_calm27_exit_kind ekind = VAYU_CALM27_EXIT_IGNORE;\n"
        "\t\tint ecode = 0;\n"
        "\t\tbool can_sleep = (get_preemption_level() == 0 && !ml_at_interrupt_context());\n"
        "\t\tif (vayu_calm27_classify_wait_status(rv, &ecode) == VAYU_CALM27_EXIT_IGNORE) {\n"
        "\t\t\treturn;\n"
        "\t\t}\n"
        "\t\tabsolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);\n"
        "\t\tlck_mtx_lock(&vayu_calm_mtx);\n"
        "\t\tvayu_calm_f41_tr.active_sleepers = os_atomic_load(&vayu_calm_f41_sleepers, relaxed);\n"
        "\t\thold_ms = vayu_calm27_record_exit_status(&vayu_calm_f41_tr, cmode, p->p_comm, rv,\n"
        "\t\t    now_ns, can_sleep, &bursts, &ekind, &ecode);\n"
        "\t\tif (hold_ms > 0) {\n"
        "\t\t\tos_atomic_inc(&vayu_calm_f41_sleepers, relaxed);\n"
        "\t\t}\n"
        "\t\tlck_mtx_unlock(&vayu_calm_mtx);\n"
        "\t\tif (hold_ms > 0) {\n"
        "\t\t\tprintf(\"vayu-calm27: %s %s %u times in 30s (%s=%d) -> exit-pace %u ms in child (burst %u, sleepers=%u/%u, ZERO ENOEXEC)\\n\",\n"
        "\t\t\t    p->p_comm,\n"
        "\t\t\t    ekind == VAYU_CALM27_EXIT_NONZERO_CODE ? \"exited nonzero\" : \"crashed\",\n"
        "\t\t\t    VAYU_CALM27_THRESHOLD,\n"
        "\t\t\t    ekind == VAYU_CALM27_EXIT_NONZERO_CODE ? \"status\" : \"sig\",\n"
        "\t\t\t    ecode, hold_ms, bursts,\n"
        "\t\t\t    os_atomic_load(&vayu_calm_f41_sleepers, relaxed),\n"
        "\t\t\t    VAYU_CALM27_MAX_SLEEPERS);\n"
        "\t\t\tIOSleep(hold_ms);\n"
        "\t\t\tos_atomic_dec(&vayu_calm_f41_sleepers, relaxed);\n"
        "\t\t}\n"
        "\t\treturn;\n"
        "\t}\n"
        "\tif (!WIFSIGNALED(rv)) {\n"
        "\t\treturn;\n"
        "\t}\n"
        "\tsig = WTERMSIG(rv);\n"
        "\tif (!vayu_calm27_is_crash_signal(sig)) {\n"
        "\t\treturn;\n"
        "\t}"
    )

    if old_f41 in text:
        return int(patch_once(
            path,
            "F42_04_CALM27_EXIT_PACE",
            old_f41,
            new_f42,
            "vayu_proclog.c non-zero WIFEXITED + 32-sleeper exit-pace",
            dry_run,
        ))
    raise RuntimeError(
        f"[vayu_proclog.c] F41_06_CALM27_EXIT_PACE block not found in {path}; "
        f"apply apply_f41_06_kernel.py first"
    )


def patch_kern_exit(path: pathlib.Path, dry_run: bool) -> int:
    """
    Verify and harden bsd/kern/kern_exit.c proc_prepareexit() -> vayu_exit_note(p, rv)
    so every exiting non-PID0/1 process (both WIFSIGNALED and WIFEXITED) reaches
    vayu_calm27_on_exit() before NOTE_EXIT/SIGCHLD is delivered to /sbin/launchd.
    """
    old_hook = (
        "\t\t/* vayu27=1 vayu_exitlog=1: how it ended, the reason's namespace, code and sender (bsd/dev/vayu_proclog.c) */\n"
        "\t\textern void vayu_exit_note(proc_t p, int rv);\n"
        "\t\tif (p != initproc) {\n"
        "\t\t\tvayu_exit_note(p, rv);\n"
        "\t\t}"
    )
    new_hook = (
        "\t\t/* F42_04_EXIT_HOOK: paces fatal signals AND non-zero WIFEXITED loops in dying child before NOTE_EXIT/SIGCHLD */\n"
        "\t\textern void vayu_exit_note(proc_t p, int rv);\n"
        "\t\tif (p != NULL && p != initproc && proc_getpid(p) > 1) {\n"
        "\t\t\tvayu_exit_note(p, rv);\n"
        "\t\t}"
    )
    return int(patch_once(
        path,
        "F42_04_EXIT_HOOK",
        old_hook,
        new_hook,
        "kern_exit.c proc_prepareexit vayu_exit_note guard",
        dry_run,
    ))


def apply_all(xnu: pathlib.Path, header: pathlib.Path, dry_run: bool) -> int:
    total = 0
    total += int(install_header(header, xnu / "bsd" / "sys" / "vayu_i27_perf_sleep_logic.h", dry_run))
    total += patch_vayu_proclog(xnu / "bsd" / "dev" / "vayu_proclog.c", dry_run)
    total += patch_kern_exit(xnu / "bsd" / "kern" / "kern_exit.c", dry_run)
    return total


def _apply_unified_diff_single(target: pathlib.Path, diff_lines: list[str]) -> None:
    """Minimal pure-Python unified diff applier for self-test fixture reconstruction."""
    lines = target.read_text(encoding="utf-8").splitlines(keepends=True)
    out: list[str] = []
    src_idx = 0
    i = 0
    while i < len(diff_lines):
        hdr = diff_lines[i]
        m = re.match(r"^@@ -(\d+)(?:,\d+)? \+\d+(?:,\d+)? @@", hdr)
        if not m:
            i += 1
            continue
        hunk_start = int(m.group(1)) - 1
        while src_idx < hunk_start:
            out.append(lines[src_idx])
            src_idx += 1
        i += 1
        while i < len(diff_lines) and not diff_lines[i].startswith(("@@ ", "--- ", "+++ ")):
            dl = diff_lines[i]
            if dl.startswith(" "):
                assert lines[src_idx] == dl[1:], f"context mismatch at line {src_idx + 1}"
                out.append(lines[src_idx])
                src_idx += 1
            elif dl.startswith("-"):
                assert lines[src_idx] == dl[1:], f"delete mismatch at line {src_idx + 1}"
                src_idx += 1
            elif dl.startswith("+"):
                out.append(dl[1:])
            i += 1
    out.extend(lines[src_idx:])
    target.write_text("".join(out), encoding="utf-8")


def run_self_test() -> int:
    """
    Build a realistic post-F41 mock vayu-shared XNU tree from local repository sources,
    run Pass 1 (apply) + Pass 2 (idempotency check) + brace verification + py_compile.
    """
    print("=== apply_f42_04_i27_kernel.py --self-test ===")
    here = pathlib.Path(__file__).resolve().parent
    repo = pathlib.Path("/home/vlad/brawl2")
    f42_header = here / "vayu_i27_perf_sleep_logic.h"
    f41_header = repo / "f41-work" / "f41_06_i27_60fps_turbo_sleep" / "vayu_i27_perf_sleep_logic.h"
    f41_patcher = repo / "f41-work" / "f41_06_i27_60fps_turbo_sleep" / "apply_f41_06_kernel.py"
    base_proclog = repo / "f38-work" / "ctx" / "i27_k" / "vayu_proclog.c"
    calm27_patch = repo / "work" / "gh-export" / "unpacked" / "vayu-f28-export" / "i27-vayu-calm27-f27.patch"

    py_compile.compile(str(pathlib.Path(__file__).resolve()), doraise=True)

    with tempfile.TemporaryDirectory(prefix="f42_04_ktest_") as tmpdir:
        xnu = pathlib.Path(tmpdir) / "vayu-shared"
        (xnu / "bsd" / "sys").mkdir(parents=True)
        (xnu / "bsd" / "dev").mkdir(parents=True)
        (xnu / "bsd" / "kern").mkdir(parents=True)

        # 1. Start from f41 header
        shutil.copy2(f41_header, xnu / "bsd" / "sys" / "vayu_i27_perf_sleep_logic.h")

        # 2. Reconstruct exact post-f27 -> post-f41 bsd/dev/vayu_proclog.c
        proclog_dst = xnu / "bsd" / "dev" / "vayu_proclog.c"
        shutil.copy2(base_proclog, proclog_dst)
        patch_lines = calm27_patch.read_text(encoding="utf-8").splitlines(keepends=True)
        start = next(i for i, l in enumerate(patch_lines) if l.startswith("--- a/bsd/dev/vayu_proclog.c"))
        _apply_unified_diff_single(proclog_dst, patch_lines[start:])

        # Apply F41-06's patch_vayu_proclog on top to match live post-f41 vayu-shared!
        sys.path.insert(0, str(f41_patcher.parent))
        import apply_f41_06_kernel  # type: ignore
        c_f41 = apply_f41_06_kernel.patch_vayu_proclog(proclog_dst, False)
        assert c_f41 == 4, f"expected 4 F41 hunks on vayu_proclog.c, got {c_f41}"

        # 3. Reconstruct exact kern_exit.c proc_prepareexit excerpt from vm-base.patch
        kern_exit_dst = xnu / "bsd" / "kern" / "kern_exit.c"
        kern_exit_dst.write_text(
            "void\nproc_prepareexit(proc_t p, int rv, boolean_t perf_notify)\n{\n"
            "\t(void)perf_notify;\n"
            "#if defined(ARM64_BOARD_CONFIG_VAYU)\n"
            "\t{\n"
            "\t\t/* vayu27=1 vayu_exitlog=1: how it ended, the reason's namespace, code and sender (bsd/dev/vayu_proclog.c) */\n"
            "\t\textern void vayu_exit_note(proc_t p, int rv);\n"
            "\t\tif (p != initproc) {\n"
            "\t\t\tvayu_exit_note(p, rv);\n"
            "\t\t}\n"
            "\t}\n"
            "#endif\n"
            "}\n",
            encoding="utf-8",
        )

        # Dry-run check before applying
        c_check = apply_all(xnu, f42_header, True)
        assert c_check == 3, f"expected 3 changes in --check, got {c_check}"

        # Pass 1: apply
        c1 = apply_all(xnu, f42_header, False)
        assert c1 == 3, f"expected 3 changes in Pass 1, got {c1}"
        print(f"  Pass 1: {c1}/3 files updated (all brace-checked)")

        # Verify standalone brace balance on every patched file
        for rel in [
            "bsd/sys/vayu_i27_perf_sleep_logic.h",
            "bsd/dev/vayu_proclog.c",
            "bsd/kern/kern_exit.c",
        ]:
            verify_brace_balance((xnu / rel).read_text(encoding="utf-8"), rel)

        # Verify key F42-04 invariants exist in patched outputs
        hdr_txt = (xnu / "bsd" / "sys" / "vayu_i27_perf_sleep_logic.h").read_text(encoding="utf-8")
        assert "#define VAYU_CALM27_MAX_SLEEPERS    32u" in hdr_txt
        assert "vayu_calm27_record_exit_status" in hdr_txt
        pl_txt = proclog_dst.read_text(encoding="utf-8")
        assert "F42_04_CALM27_EXIT_PACE" in pl_txt
        assert "vayu_calm27_record_exit_status" in pl_txt
        assert "vayu_calm27_classify_wait_status" in pl_txt
        ke_txt = kern_exit_dst.read_text(encoding="utf-8")
        assert "F42_04_EXIT_HOOK" in ke_txt

        # Snapshot bytes after Pass 1
        snap = {
            rel: (xnu / rel).read_bytes()
            for rel in [
                "bsd/sys/vayu_i27_perf_sleep_logic.h",
                "bsd/dev/vayu_proclog.c",
                "bsd/kern/kern_exit.c",
            ]
        }

        # Pass 2: idempotency check
        c2 = apply_all(xnu, f42_header, False)
        assert c2 == 0, f"expected 0 changes in Pass 2, got {c2}"
        for rel, before in snap.items():
            assert (xnu / rel).read_bytes() == before, f"non-idempotent diff in {rel}"
        print("  Pass 2: 0/3 files changed (byte-for-byte identical)")
        print("[PASS] apply_f42_04_i27_kernel.py 2-pass idempotency + brace check + py_compile PASS")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Idempotent F42-04 XNU-12377 kernel patcher on top of F41")
    ap.add_argument("--xnu", type=pathlib.Path, help="Path to vayu-shared XNU tree (post-F41)")
    ap.add_argument("--header", type=pathlib.Path,
                    default=pathlib.Path(__file__).resolve().parent / "vayu_i27_perf_sleep_logic.h",
                    help="Path to F42-04 vayu_i27_perf_sleep_logic.h")
    ap.add_argument("--check", action="store_true", help="Dry-run verification without writing files")
    ap.add_argument("--self-test", action="store_true", help="Run 2-pass idempotency + brace self-test")
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()

    if args.xnu is None:
        ap.error("--xnu is required unless --self-test is set")

    total = apply_all(args.xnu, args.header, args.check)
    mode = "CHECK" if args.check else "APPLY"
    print(f"[F42-04 KERNEL {mode}] total files updated: {total}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
