#!/usr/bin/env python3
"""
apply_f42_03_kernel.py — Brace-checked, 2-pass idempotent kernel patcher for HakiOS iOS 16.5 (vayu / SM8150)
Track F42-03 (applied on top of f41 in i16-f12/tree):

  1. bsd/dev/vayu_ipa_data.c:
     - Replaces unconditional "runtime modem filter rules still fail closed; no internet claim"
       banner with runtime-truthful vayu_f42_ipa_format_banner() reporting filter_accept,
       vendor_acks, flt_lift, and filter_failed.
     - Resolves flt_lift via vayu_f42_ipa_resolve_flt_lift(): defaults to 1 when
       vayu_cell_failover=1 (opt-in, default 0) unless explicitly overridden with
       vayu_ipa_flt_lift=0, so unexpected optional vendor QMI filter messages never
       permanently poison ready=false.
     - Optional --ipa-only mode also patches i27 / mac13 vayu_ipa_data.c banners cleanly.
  2. bsd/dev/vayu_audio.c:
     - Verifies and routes vayu_voice_f41=1 wiring for call_mic_share, call_route_arg,
       call_route_fb, and call_audio_fast_stop through vayu_f42_audio_resolve_voice_flags()
       with explicit =0 override precedence + diagnostic confirmation log.
  3. bsd/dev/vayu_voice.c:
     - Upgrades audio path selection to vayu_f42_voice_select_audio_path(): never forces
       CS path 3 when call_type == VOICE_IP or genuine VoLTE is active on LTE (CONVERSATION/HOLD),
       while keeping CS path 3 for MegaFon CSFB.
     - Bumps voice.record_generation++ and voice.record_ms on VOICE_JOB_DIAL refusal
       (under vayu_voice_f41=1 && vayu_voice_real=1) so apphangd terminates failed dials
       immediately instead of waiting 12 s.
     - Wires voice.route_fix_arg default=1 under vayu_voice_f41=1 (explicit =0 wins).

Usage:
  python3 apply_f42_03_kernel.py --tree /path/to/i16-f12/tree [--dry-run]
  python3 apply_f42_03_kernel.py --ipa-file /path/to/vayu_ipa_data.c --headers-dir /path/to/sys [--dry-run]
"""
from __future__ import annotations

import argparse
import shutil
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent


def check_c_balance(text: str, label: str) -> None:
    """Verify balanced {}, (), [] ignoring C strings, char literals, and comments."""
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
            f"C balance check FAILED for {label}: braces={braces} parens={parens} brackets={brackets}"
        )


def apply_edits(path: Path, edits: list[tuple], dry_run: bool) -> tuple[int, int]:
    if not path.exists():
        raise FileNotFoundError(f"Missing target file: {path}")
    orig = path.read_text(encoding="utf-8")
    check_c_balance(orig, f"{path.name} (before)")
    cur = orig
    applied = 0
    skipped = 0
    for item in edits:
        name, marker, target, replacement = item[0], item[1], item[2], item[3]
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


def install_header(dst_dir: Path, dry_run: bool) -> tuple[int, int]:
    src = HERE / "vayu_f42_03_logic.h"
    dst = dst_dir / "vayu_f42_03_logic.h"
    if not src.exists():
        raise FileNotFoundError(f"Header missing next to patcher: {src}")
    want = src.read_text(encoding="utf-8")
    if dst.exists() and dst.read_text(encoding="utf-8") == want:
        print(f"  [SKIP]  {dst}: already up to date")
        return 0, 1
    if not dry_run:
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src, dst)
    print(f"  [APPLY] {dst}: installed")
    return 1, 0


def build_ipa_edits(ipa_path: Path, include_str: str) -> list[tuple]:
    text = ipa_path.read_text(encoding="utf-8")
    has_flt_lift = "static uint32_t flt_lift;" in text
    edits: list[tuple] = [
        (
            "include_f42_03_logic",
            "vayu_f42_03_logic.h",
            "#include <kern/thread.h>\n",
            f"#include <kern/thread.h>\n#include {include_str}\n",
        ),
    ]
    if has_flt_lift:
        edits.extend([
            (
                "resolve_flt_lift_with_cell_failover",
                "vayu_f42_ipa_resolve_flt_lift",
                '\tPE_parse_boot_argn("vayu_ipa_flt_diag", &flt_diag, sizeof(flt_diag));\n'
                '\tPE_parse_boot_argn("vayu_ipa_flt_lift", &flt_lift, sizeof(flt_lift));\n'
                '\tif (flt_lift > 1) flt_lift = 0;\n'
                '\tif (flt_lift) {\n'
                '\t\tsay("vayu-ipa-data: vayu_ipa_flt_lift=1: a modem filter request this AP cannot answer is "\n'
                '\t\t    "counted and said, and it no longer closes the data path\\n");\n'
                '\t}\n',
                '\tPE_parse_boot_argn("vayu_ipa_flt_diag", &flt_diag, sizeof(flt_diag));\n'
                '\t{\n'
                '\t\tuint32_t cell_failover_f42 = 0, flt_lift_raw = 0;\n'
                '\t\tbool has_flt_lift = PE_parse_boot_argn("vayu_ipa_flt_lift", &flt_lift_raw, sizeof(flt_lift_raw));\n'
                '\t\t(void)PE_parse_boot_argn("vayu_cell_failover", &cell_failover_f42, sizeof(cell_failover_f42));\n'
                '\t\tflt_lift = vayu_f42_ipa_resolve_flt_lift(cell_failover_f42, has_flt_lift, flt_lift_raw);\n'
                '\t\tif (flt_lift != 0) {\n'
                '\t\t\tsay("vayu-ipa-data: vayu_ipa_flt_lift=1%s: a modem filter request this AP cannot answer is "\n'
                '\t\t\t    "counted and said, and it no longer closes the data path\\n",\n'
                '\t\t\t    (!has_flt_lift && cell_failover_f42 != 0) ? " (via vayu_cell_failover=1)" : "");\n'
                '\t\t}\n'
                '\t}\n',
            ),
            (
                "accurate_runtime_ready_banner",
                "vayu_f42_ipa_format_banner",
                '\tready = true;\n'
                '\tsay("vayu-ipa-data: GSI/tables READY; runtime modem filter rules still fail closed; no internet claim\\n");\n',
                '\tready = true;\n'
                '\t{\n'
                '\t\tuint32_t qmi_fa = 0, qmi_va = 0;\n'
                '\t\tchar ipa_banner[256];\n'
                '\t\tif (PE_parse_boot_argn("vayu_ipa_filter_accept", &qmi_fa, sizeof(qmi_fa)) && qmi_fa > 1) qmi_fa = 0;\n'
                '\t\tif (PE_parse_boot_argn("vayu_ipa_qmi_vendor_acks", &qmi_va, sizeof(qmi_va)) && qmi_va > 1) qmi_va = 0;\n'
                '\t\t(void)vayu_f42_ipa_format_banner(qmi_fa == 1, qmi_va == 1, flt_lift == 1, filter_failed,\n'
                '\t\t    ipa_banner, sizeof(ipa_banner));\n'
                '\t\tsay("%s", ipa_banner);\n'
                '\t}\n',
            ),
            (
                "filter_error_use_f42_guard",
                "vayu_f42_ipa_filter_error_should_poison",
                'void\n'
                'vayu_ipa_data_filter_error(void)\n'
                '{\n'
                '\tif (flt_lift == 1) {\n',
                'void\n'
                'vayu_ipa_data_filter_error(void)\n'
                '{\n'
                '\tif (!vayu_f42_ipa_filter_error_should_poison(flt_lift)) {\n',
            ),
        ])
    else:
        # i27 vayu_ipa_data.c (no flt_lift variable in base tree)
        edits.append((
            "accurate_runtime_ready_banner_no_flt_lift",
            "vayu_f42_ipa_format_banner",
            '\tready = true;\n'
            '\tsay("vayu-ipa-data: GSI/tables READY; runtime modem filter rules still fail closed; no internet claim\\n");\n',
            '\tready = true;\n'
            '\t{\n'
            '\t\tuint32_t qmi_fa = 0, qmi_va = 0;\n'
            '\t\tchar ipa_banner[256];\n'
            '\t\tif (PE_parse_boot_argn("vayu_ipa_filter_accept", &qmi_fa, sizeof(qmi_fa)) && qmi_fa > 1) qmi_fa = 0;\n'
            '\t\tif (PE_parse_boot_argn("vayu_ipa_qmi_vendor_acks", &qmi_va, sizeof(qmi_va)) && qmi_va > 1) qmi_va = 0;\n'
            '\t\t(void)vayu_f42_ipa_format_banner(qmi_fa == 1, qmi_va == 1, false, filter_failed,\n'
            '\t\t    ipa_banner, sizeof(ipa_banner));\n'
            '\t\tsay("%s", ipa_banner);\n'
            '\t}\n',
        ))
    return edits


def build_patch_plan(tree: Path) -> list[tuple[Path, list[tuple]]]:
    dev = tree / "bsd/dev"
    plan: list[tuple[Path, list[tuple]]] = []

    # 1. bsd/dev/vayu_ipa_data.c
    ipa_path = dev / "vayu_ipa_data.c"
    plan.append((ipa_path, build_ipa_edits(ipa_path, "<sys/vayu_f42_03_logic.h>")))

    # 2. bsd/dev/vayu_audio.c (on top of f38 + f39 + f41-04)
    plan.append((
        dev / "vayu_audio.c",
        [
            (
                "include_f42_03_logic",
                "vayu_f42_03_logic.h",
                "#include <sys/vayu_jack.h>\n",
                "#include <sys/vayu_jack.h>\n"
                "#include <sys/vayu_f42_03_logic.h>\n",
            ),
            (
                "resolve_and_verify_voice_f41_audio_flags",
                "vayu_f42_audio_resolve_voice_flags",
                '\t\t/* f41-04: vayu_voice_f41 route + fast stop */\n'
                '\t\t{ uint32_t nf15 = 0, vf41 = 0; if ((PE_parse_boot_argn("vayu_net_f15", &nf15, sizeof(nf15)) && nf15 != 0) || (PE_parse_boot_argn("vayu_voice_f41", &vf41, sizeof(vf41)) && vf41 != 0)) { call_route_arg = 1; call_route_fb = 1; } }\n'
                '\t\tPE_parse_boot_argn("vayu_call_route", &call_route_arg, sizeof(call_route_arg));\n'
                '\t\tPE_parse_boot_argn("vayu_call_route_fb", &call_route_fb, sizeof(call_route_fb));\n'
                '\t\t/* f39 M08: call_mic_share resolved above for both vayu_call_audio and vayu_voice */\n'
                '\t\t{\n'
                '\t\t\tuint32_t f38 = 0, vf41 = 0;\n'
                '\t\t\tif ((PE_parse_boot_argn("vayu_f38", &f38, sizeof(f38)) && f38 != 0) ||\n'
                '\t\t\t    (PE_parse_boot_argn("vayu_voice_f41", &vf41, sizeof(vf41)) && vf41 != 0)) call_audio_fast_stop = 1;\n'
                '\t\t}\n'
                '\t\tPE_parse_boot_argn("vayu_calls_fix", &call_audio_fast_stop, sizeof(call_audio_fast_stop));\n',
                '\t\t/* f42-03: unified voice_f41 resolution for call_mic_share, call_route, call_route_fb, fast_stop */\n'
                '\t\t{\n'
                '\t\t\tuint32_t f37 = 0, f38 = 0, f39 = 0, nf15 = 0, cfix = 0, vf41 = 0;\n'
                '\t\t\tuint32_t exp_mic = 0, exp_route = 0, exp_fb = 0, exp_cfix = 0;\n'
                '\t\t\tbool has_mic, has_route, has_fb, has_cfix;\n'
                '\t\t\tstruct vayu_f42_audio_voice_flags vf;\n'
                '\t\t\t(void)PE_parse_boot_argn("vayu_f37", &f37, sizeof(f37));\n'
                '\t\t\t(void)PE_parse_boot_argn("vayu_f38", &f38, sizeof(f38));\n'
                '\t\t\t(void)PE_parse_boot_argn("vayu_f39_net", &f39, sizeof(f39));\n'
                '\t\t\t(void)PE_parse_boot_argn("vayu_net_f15", &nf15, sizeof(nf15));\n'
                '\t\t\t(void)PE_parse_boot_argn("vayu_voice_f41", &vf41, sizeof(vf41));\n'
                '\t\t\thas_mic = PE_parse_boot_argn("vayu_call_mic_share", &exp_mic, sizeof(exp_mic));\n'
                '\t\t\thas_route = PE_parse_boot_argn("vayu_call_route", &exp_route, sizeof(exp_route));\n'
                '\t\t\thas_fb = PE_parse_boot_argn("vayu_call_route_fb", &exp_fb, sizeof(exp_fb));\n'
                '\t\t\thas_cfix = PE_parse_boot_argn("vayu_calls_fix", &exp_cfix, sizeof(exp_cfix));\n'
                '\t\t\tcfix = has_cfix ? exp_cfix : 0u;\n'
                '\t\t\tvf = vayu_f42_audio_resolve_voice_flags(f37, f38, f39, nf15, cfix, vf41,\n'
                '\t\t\t    has_mic, exp_mic, has_route, exp_route, has_fb, exp_fb, has_cfix, exp_cfix);\n'
                '\t\t\tcall_mic_share = vf.call_mic_share;\n'
                '\t\t\tcall_route_arg = vf.call_route_arg;\n'
                '\t\t\tcall_route_fb = vf.call_route_fb;\n'
                '\t\t\tcall_audio_fast_stop = vf.call_audio_fast_stop;\n'
                '\t\t\tif (vf41 != 0) {\n'
                '\t\t\t\tsay("vayu-audio: f42-03 vayu_voice_f41=1: call_mic_share=%u call_route=%u "\n'
                '\t\t\t\t    "call_route_fb=%u call_audio_fast_stop=%u\\n",\n'
                '\t\t\t\t    call_mic_share, call_route_arg, call_route_fb, call_audio_fast_stop);\n'
                '\t\t\t}\n'
                '\t\t}\n',
            ),
        ],
    ))

    # 3. bsd/dev/vayu_voice.c (on top of f41-04)
    plan.append((
        dev / "vayu_voice.c",
        [
            (
                "include_f42_03_logic",
                "vayu_f42_03_logic.h",
                "#include <sys/vayu_street_net_power_logic.h>\n",
                "#include <sys/vayu_street_net_power_logic.h>\n"
                "#include <sys/vayu_f42_03_logic.h>\n",
            ),
            (
                "volte_vs_csfb_audio_path_f42",
                "vayu_f42_voice_select_audio_path",
                "\tfor (uint32_t i = 0; i < calls->count; i++) {\n"
                "\t\tuint32_t one = vayu_f41_voice_select_audio_path(voice.voice_f41_arg != 0,\n"
                "\t\t    calls->call[i].state, calls->call[i].mode, calls->call[i].type, voice.call_type_arg);\n",
                "\tfor (uint32_t i = 0; i < calls->count; i++) {\n"
                "\t\tbool volte_act = (calls->call[i].mode == VAYU_VOICE_MODE_LTE &&\n"
                "\t\t    (calls->call[i].state == VAYU_VOICE_STATE_CONVERSATION ||\n"
                "\t\t     calls->call[i].state == VAYU_VOICE_STATE_HOLD));\n"
                "\t\tuint32_t one = vayu_f42_voice_select_audio_path(voice.voice_f41_arg != 0,\n"
                "\t\t    calls->call[i].state, calls->call[i].mode, calls->call[i].type,\n"
                "\t\t    voice.call_type_arg, volte_act);\n",
            ),
            (
                "bump_record_gen_on_dial_refusal",
                "f42-03: bump record_generation on dial refusal",
                '\t\t\tvoice_line("ERR dial %s: the modem refused (%d)", tail, ret);\n'
                '\t\t\tlck_mtx_lock(&vayu_voice_lock);\n'
                '\t\t\tmemset(&voice.calls, 0, sizeof(voice.calls));\n'
                '\t\t\tlck_mtx_unlock(&vayu_voice_lock);\n',
                '\t\t\tvoice_line("ERR dial %s: the modem refused (%d)", tail, ret);\n'
                '\t\t\tlck_mtx_lock(&vayu_voice_lock);\n'
                '\t\t\tmemset(&voice.calls, 0, sizeof(voice.calls));\n'
                '\t\t\tif (voice.voice_f41_arg != 0 && voice.real != 0) {\n'
                '\t\t\t\t/* f42-03: bump record_generation on dial refusal so apphangd ends immediately */\n'
                '\t\t\t\tvoice.record_generation++;\n'
                '\t\t\t\tvoice.record_ms = now_ms();\n'
                '\t\t\t}\n'
                '\t\t\tlck_mtx_unlock(&vayu_voice_lock);\n',
            ),
            (
                "wire_route_fix_to_voice_f41",
                "vayu_f42_voice_resolve_route_fix",
                '\t(void)PE_parse_boot_argn("vayu_voice_route_fix", &voice.route_fix_arg, sizeof(voice.route_fix_arg));\n'
                '\tvoice.voice_f41_arg = 0;\n'
                '\t(void)PE_parse_boot_argn("vayu_voice_f41", &voice.voice_f41_arg, sizeof(voice.voice_f41_arg));\n',
                '\tvoice.voice_f41_arg = 0;\n'
                '\t(void)PE_parse_boot_argn("vayu_voice_f41", &voice.voice_f41_arg, sizeof(voice.voice_f41_arg));\n'
                '\t{\n'
                '\t\tuint32_t rf_raw = 0;\n'
                '\t\tbool has_rf = PE_parse_boot_argn("vayu_voice_route_fix", &rf_raw, sizeof(rf_raw));\n'
                '\t\tvoice.route_fix_arg = vayu_f42_voice_resolve_route_fix(voice.voice_f41_arg, has_rf, rf_raw);\n'
                '\t}\n',
            ),
        ],
    ))

    return plan


def main() -> int:
    ap = argparse.ArgumentParser(description="Apply F42-03 kernel fixes (on top of f41) to i16-f12/tree.")
    ap.add_argument("--tree", type=Path, help="Path to i16-f12/tree (post-f41)")
    ap.add_argument("--ipa-file", type=Path, help="Optional single-file mode to patch i27/mac13 vayu_ipa_data.c")
    ap.add_argument("--headers-dir", type=Path, help="Destination dir for vayu_f42_03_logic.h in --ipa-file mode")
    ap.add_argument("--dry-run", action="store_true", help="Validate anchors and brace balance without writing")
    args = ap.parse_args()

    total_applied = 0
    total_skipped = 0

    if args.ipa_file is not None:
        hdr_dir = args.headers_dir if args.headers_dir is not None else args.ipa_file.parent
        a, s = install_header(hdr_dir, args.dry_run)
        total_applied += a
        total_skipped += s
        inc = "<sys/vayu_f42_03_logic.h>" if hdr_dir.name == "sys" else '"vayu_f42_03_logic.h"'
        a, s = apply_edits(args.ipa_file, build_ipa_edits(args.ipa_file, inc), args.dry_run)
        total_applied += a
        total_skipped += s
        print(f"\n[f42-03 kernel --ipa-file] summary: applied={total_applied} skipped={total_skipped} dry_run={args.dry_run}")
        return 0

    if args.tree is None:
        ap.error("Specify --tree /path/to/i16-f12/tree (or --ipa-file)")

    a, s = install_header(args.tree / "bsd/sys", args.dry_run)
    total_applied += a
    total_skipped += s

    for path, edits in build_patch_plan(args.tree):
        a, s = apply_edits(path, edits, args.dry_run)
        total_applied += a
        total_skipped += s

    print(f"\n[f42-03 kernel] summary: applied={total_applied} skipped={total_skipped} dry_run={args.dry_run}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
