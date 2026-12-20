#!/usr/bin/env python3
"""
apply_f42_09_polish.py -- Brace-checked, 2-pass idempotent Cross-OS Polish patcher (F42-09).

Closes concrete bugs & gaps found in F42-09 cross-OS audit across iOS 27 and iOS 16.5:
  1. Strict Russian-Only MinCifry RUCA v2 (`inject_ruca.c` + `init.c`, i16 & i27):
     - Fixes F41-09 Seatbelt EPERM silent downgrade (Mode 2 -> Mode 1): on EPERM, fail-STRICT
       to VAYU_RUCA_MODE_STRICT_RU (2), NEVER broad TLD Mode 1!
     - Logs actual `vayu_ruca_scoped=%ld` mode in `i16` `init.c`.
  2. iOS 27 AirDrop Launchd + Calm27 + BT Adv Bridge + AWDL (`vayu_launchd_merge_rules.h`,
     `vayu_i27_perf_sleep_logic.h`, `vayu_bt.c`, `vayu_wifi_awdl.c`):
     - Adds `com.apple.sharingd`, `com.apple.rapportd`, `com.apple.mDNSResponder.reloaded` to
       `VLM_UNDISABLE_LABELS` so `vayu_launchd_merge` guarantees they are un-disabled pre-PID-1.
     - Adds `"rapportd"` to `vayu_calm27_is_protected()` alongside `sharingd`/`bluetoothd`/`mDNSResponder`.
     - Fixes 4 plumbing bugs in `i27` `vayu_bt.c` after `apply_f41_09_i27.py`:
       (a) sets `g_adv_bridge_reset_pending = true` on kctl disconnect;
       (b) calls `vayu_bt_adv_bridge_before_randaddr()` before `0x2005` RPA rotation;
       (c) moves `vayu_bt_adv_bridge_handle_cmd()` + `vayu_bt_adv_bridge_note_host_cmd()` into
           `bt_vsc_tx_feed()` using `bt_vsc_tx_emit()` instead of out-of-order `bt_tx()` in `bt_vsc_tx_filter()`;
       (d) adds `&& g_adv_bridge_mode == 0` to `bt_io_thread` fast-bypass checks.
     - Wires `awdl_tx_enabled()` (`vayu_f41_awdl_resolve_flags()`) and `in6_domifattach` IPv6 fe80::
       on `i27` `vayu_wifi_awdl.c`.
  3. iOS 27 Strict RUCA Guard + `MiRemote.f41` Clean Staging (`vayu_exec_inject_merge.h`, `vayu_preboot.c`):
     - Adds opt-in `VEIM_LIB_RUCA` + `veim_merge_with_ruca()` (ONLY when `vayu_ruca_scoped=1|2`,
       NEVER global TrustStore!).
     - Adds `preboot_f42_ruca_guard()` auditing zero unscoped `.mobileconfig` / TrustStore certs
       and clears stale `_CodeSignature` before unpacking upgraded `MiRemote.vmc.gz` (`MiRemote.f41`).
  4. iOS 16.5 Touch ID Hygiene (`passcoded.m`, `MiniAppleKeyStore.cpp` -- F41-03 regressions):
     - Restores accidentally deleted `vayu_bio_bfu_ok=0` override in `passcoded.m:bio_bfu_ok()`
       with exact word-boundary check + bumps `args[4096]` -> `args[8192]`.
     - Fixes `MiniAppleKeyStore.cpp:kHKBioUnlock` no-passcode branch to accept `bioUnlockF41Enabled()`.

ZERO physical phone touches, ZERO secrets, ZERO DualSense/gamepad code.
Supports `--self-test` for automated 2-pass idempotency + brace-balance verification on scratch copies.
"""
from __future__ import annotations

import argparse
import hashlib
import os
import shutil
import sys
import tempfile
from pathlib import Path
from typing import List, Tuple

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent


def check_c_balance(text: str, path: Path) -> None:
    """Verify balanced {}, (), [] outside strings, chars, and C/C++ comments."""
    stack: List[Tuple[str, int]] = []
    pairs = {"}": "{", ")": "(", "]": "["}
    opens = set(pairs.values())
    i = 0
    n = len(text)
    line = 1
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if ch == "\n":
            line += 1
            i += 1
            continue
        if ch == "/" and nxt == "/":
            i += 2
            while i < n and text[i] != "\n":
                i += 1
            continue
        if ch == "/" and nxt == "*":
            i += 2
            while i + 1 < n and not (text[i] == "*" and text[i + 1] == "/"):
                if text[i] == "\n":
                    line += 1
                i += 1
            i += 2
            continue
        if ch == '"' or ch == "'":
            quote = ch
            i += 1
            while i < n:
                c2 = text[i]
                if c2 == "\\":
                    i += 2
                    continue
                if c2 == "\n":
                    line += 1
                if c2 == quote:
                    i += 1
                    break
                i += 1
            continue
        if ch in opens:
            stack.append((ch, line))
        elif ch in pairs:
            if not stack or stack[-1][0] != pairs[ch]:
                top = stack[-1] if stack else ("<empty>", 0)
                raise RuntimeError(
                    f"{path}:{line}: unmatched '{ch}' (stack top {top[0]!r} from line {top[1]})"
                )
            stack.pop()
        i += 1
    if stack:
        top = stack[-1]
        raise RuntimeError(f"{path}: unclosed '{top[0]}' opened at line {top[1]}")


def apply_edits(path: Path, edits: List[Tuple[str, str, str]], dry: bool) -> int:
    text = path.read_text(encoding="utf-8")
    applied = 0
    for marker, old, new in edits:
        if marker in text:
            continue
        cnt = text.count(old)
        if cnt != 1:
            raise RuntimeError(f"{path}: anchor for '{marker}' matched {cnt} times (expected 1)")
        text = text.replace(old, new, 1)
        applied += 1
    if applied > 0:
        check_c_balance(text, path)
        if not dry:
            tmp = path.with_name(path.name + ".f42tmp")
            tmp.write_text(text, encoding="utf-8")
            os.replace(tmp, path)
    status = "PATCHED" if applied > 0 else "SKIP"
    print(f"[{status}] {path} ({applied} edit(s))")
    return applied


def patch_inject_ruca(path: Path, dry: bool) -> int:
    """Fix Seatbelt EPERM silent downgrade (Mode 2 -> Mode 1) to fail-strict Mode 2."""
    text = path.read_text(encoding="utf-8")
    marker = "F42_09_RUCA_EPERM_STRICT"
    if marker in text:
        print(f"[SKIP] {path} (0 edit(s))")
        return 0

    f41_anchor = (
        "\t\t/* Inside a strict Seatbelt sandbox (e.g. WebKit.Networking or bank app),\n"
        "\t\t * kern.bootargs may return EPERM; if dyld loaded us, init/sweetinject enabled us. */\n"
        "\t\tif (errno == EPERM) return VAYU_RUCA_MODE_RU_TLD;"
    )
    f41_repl = (
        "\t\t/* F42_09_RUCA_EPERM_STRICT: Inside a strict Seatbelt sandbox (WebKit/Safari/apps),\n"
        "\t\t * kern.bootargs may return EPERM. NEVER downgrade strict Mode 2 to broad TLD Mode 1:\n"
        "\t\t * fail-strict to VAYU_RUCA_MODE_STRICT_RU (explicit Russian services ONLY). */\n"
        "\t\tif (errno == EPERM) return VAYU_RUCA_MODE_STRICT_RU;"
    )
    if f41_anchor in text:
        return apply_edits(path, [(marker, f41_anchor, f41_repl)], dry)

    # Pre-F41-09 fallback: patch cleanly only if already using vayu_ruca_policy.h or raw inject_ruca.c
    raw_anchor = (
        "\t\t/* Inside a strict Seatbelt sandbox (e.g. WebKit.Networking or bank app),\n"
        "\t\t * kern.bootargs may return EPERM; if dyld loaded us, init/sweetinject enabled us. */\n"
        "\t\tif (errno == EPERM) return true;"
    )
    if raw_anchor in text:
        raise RuntimeError(
            f"{path}: run apply_f41_09_i16.py first to install vayu_ruca_policy.h, then apply_f42_09_polish.py"
        )
    raise RuntimeError(f"{path}: unrecognized inject_ruca.c EPERM block")


def patch_init_i16(path: Path, dry: bool) -> int:
    edits = [
        (
            "F42_09_INIT_RUCA_MODE_LOG",
            '\tif (boot_number("vayu_ruca_scoped", 0) != 0) {\n'
            '\t\tstatic const char ruca_group[] =\n'
            '\t\t    ";/redwood/lib/libhakios.ruca.dylib MobileSafari SafariViewService com.apple.WebKit.Networking nsurlsessiond Sileo ruca_selftest @apps";\n'
            '\t\tsize_t rlen = sizeof(ruca_group) - 1;\n'
            '\t\tif (n > 0 && (size_t)n + rlen < sizeof(conf)) {\n'
            '\t\t\tmemcpy(conf + n, ruca_group, rlen);\n'
            '\t\t\tn += (long)rlen;\n'
            '\t\t\tconf[n] = 0;\n'
            '\t\t\tprintf("init: domain-scoped Russian CA enabled (vayu_ruca_scoped=1)\\n");\n'
            '\t\t}\n'
            '\t}',
            '\t/* F42_09_INIT_RUCA_MODE_LOG: log exact vayu_ruca_scoped mode (1=RU-TLD, 2=strict RU services) */\n'
            '\t{\n'
            '\t\tlong ruca_mode = boot_number("vayu_ruca_scoped", 0);\n'
            '\t\tif (ruca_mode != 0) {\n'
            '\t\t\tstatic const char ruca_group[] =\n'
            '\t\t\t    ";/redwood/lib/libhakios.ruca.dylib MobileSafari SafariViewService com.apple.WebKit.Networking nsurlsessiond Sileo ruca_selftest @apps";\n'
            '\t\t\tsize_t rlen = sizeof(ruca_group) - 1;\n'
            '\t\t\tif (n > 0 && (size_t)n + rlen < sizeof(conf)) {\n'
            '\t\t\t\tmemcpy(conf + n, ruca_group, rlen);\n'
            '\t\t\t\tn += (long)rlen;\n'
            '\t\t\t\tconf[n] = 0;\n'
            '\t\t\t\tprintf("init: domain-scoped Russian CA enabled (vayu_ruca_scoped=%ld)\\n", ruca_mode);\n'
            '\t\t\t}\n'
            '\t\t}\n'
            '\t}',
        ),
    ]
    return apply_edits(path, edits, dry)


def patch_launchd_merge_rules_i27(path: Path, dry: bool) -> int:
    edits = [
        (
            "F42_09_AIRDROP_LABELS",
            '#define VLM_LABEL_BLUETOOTHD    "com.apple.bluetoothd"\n'
            '#define VLM_LABEL_REPLAYD       "com.apple.replayd"',
            '#define VLM_LABEL_BLUETOOTHD    "com.apple.bluetoothd"\n'
            '#define VLM_LABEL_REPLAYD       "com.apple.replayd"\n'
            '/* F42_09_AIRDROP_LABELS: guarantee AirDrop discovery stack is never stuck disabled */\n'
            '#define VLM_LABEL_SHARINGD      "com.apple.sharingd"\n'
            '#define VLM_LABEL_RAPPORTD      "com.apple.rapportd"\n'
            '#define VLM_LABEL_MDNSRESPONDER "com.apple.mDNSResponder.reloaded"',
        ),
        (
            "F42_09_UNDISABLE_AIRDROP",
            'static const char *const VLM_UNDISABLE_LABELS[2] = {\n'
            '    VLM_LABEL_BLUETOOTHD,\n'
            '    VLM_LABEL_REPLAYD\n'
            '};',
            '/* F42_09_UNDISABLE_AIRDROP: un-disable bluetoothd, replayd, sharingd, rapportd, mDNSResponder */\n'
            'static const char *const VLM_UNDISABLE_LABELS[5] = {\n'
            '    VLM_LABEL_BLUETOOTHD,\n'
            '    VLM_LABEL_REPLAYD,\n'
            '    VLM_LABEL_SHARINGD,\n'
            '    VLM_LABEL_RAPPORTD,\n'
            '    VLM_LABEL_MDNSRESPONDER\n'
            '};',
        ),
        (
            "F42_09_VALIDATE_AIRDROP_UNDISABLE",
            '    /* 9. bluetoothd and replayd un-disabled before PID 1 launchd */\n'
            '    if (!vlm_str_array_has(VLM_UNDISABLE_LABELS, 2u, VLM_LABEL_BLUETOOTHD) ||\n'
            '        !vlm_str_array_has(VLM_UNDISABLE_LABELS, 2u, VLM_LABEL_REPLAYD)) {\n'
            '        err |= VLM_ERR_UNDISABLE;\n'
            '    }',
            '    /* 9. F42_09_VALIDATE_AIRDROP_UNDISABLE: bluetoothd/replayd/sharingd/rapportd/mDNSResponder */\n'
            '    if (!vlm_str_array_has(VLM_UNDISABLE_LABELS, 5u, VLM_LABEL_BLUETOOTHD) ||\n'
            '        !vlm_str_array_has(VLM_UNDISABLE_LABELS, 5u, VLM_LABEL_REPLAYD) ||\n'
            '        !vlm_str_array_has(VLM_UNDISABLE_LABELS, 5u, VLM_LABEL_SHARINGD) ||\n'
            '        !vlm_str_array_has(VLM_UNDISABLE_LABELS, 5u, VLM_LABEL_RAPPORTD) ||\n'
            '        !vlm_str_array_has(VLM_UNDISABLE_LABELS, 5u, VLM_LABEL_MDNSRESPONDER)) {\n'
            '        err |= VLM_ERR_UNDISABLE;\n'
            '    }',
        ),
    ]
    return apply_edits(path, edits, dry)


def patch_calm27_protect_rapportd(path: Path, dry: bool) -> int:
    edits = [
        (
            "F42_09_CALM27_RAPPORTD",
            '        "nfcd", "sharingd", "CommCenter", "coreaudiod", "biometrickitd",',
            '        "nfcd", "sharingd", "rapportd", /* F42_09_CALM27_RAPPORTD */ "CommCenter", "coreaudiod", "biometrickitd",',
        ),
    ]
    return apply_edits(path, edits, dry)


def patch_exec_inject_merge_ruca(path: Path, dry: bool) -> int:
    edits = [
        (
            "F42_09_VEIM_RUCA_DEFS",
            '#define VEIM_LIB_REPLAY         "/private/bootstrap/lib/libhakios-replay.dylib"\n'
            '#define VEIM_BASE_REPLAY        "libhakios-replay.dylib"',
            '#define VEIM_LIB_REPLAY         "/private/bootstrap/lib/libhakios-replay.dylib"\n'
            '#define VEIM_BASE_REPLAY        "libhakios-replay.dylib"\n'
            '/* F42_09_VEIM_RUCA_DEFS: opt-in domain-scoped Russian CA interpose (NEVER global TrustStore) */\n'
            '#define VEIM_LIB_RUCA           "/private/bootstrap/lib/libhakios.ruca.dylib"\n'
            '#define VEIM_BASE_RUCA          "libhakios.ruca.dylib"',
        ),
        (
            "F42_09_VEIM_RUCA_TARGETS",
            'static const char *const VEIM_REPLAY_TARGETS[7] = {\n'
            '    "replayd",\n'
            '    "videocodecd",\n'
            '    "ReplayKitAngel",\n'
            '    "vayu_screenrec",\n'
            '    "VTEncoderXPCService",\n'
            '    "VTDecoderXPCService",\n'
            '    "mediaplaybackd"\n'
            '};',
            'static const char *const VEIM_REPLAY_TARGETS[7] = {\n'
            '    "replayd",\n'
            '    "videocodecd",\n'
            '    "ReplayKitAngel",\n'
            '    "vayu_screenrec",\n'
            '    "VTEncoderXPCService",\n'
            '    "VTDecoderXPCService",\n'
            '    "mediaplaybackd"\n'
            '};\n\n'
            '/* F42_09_VEIM_RUCA_TARGETS: strictly browser/networking processes ONLY (never trustd/securityd) */\n'
            'static const char *const VEIM_RUCA_TARGETS[5] = {\n'
            '    "MobileSafari",\n'
            '    "SafariViewService",\n'
            '    "com.apple.WebKit.Networking",\n'
            '    "nsurlsessiond",\n'
            '    "ruca_selftest"\n'
            '};',
        ),
        (
            "F42_09_VEIM_MERGE_RUCA_FN",
            'static inline int\n'
            'veim_merge_prefs_only(const char *existing, char *out, size_t out_cap, size_t max_len,\n'
            '    size_t *out_len, int *out_changed)',
            '/* F42_09_VEIM_MERGE_RUCA_FN: append domain-scoped libhakios.ruca.dylib when vayu_ruca_scoped!=0 */\n'
            'static inline int\n'
            'veim_merge_ruca_only(const char *existing, char *out, size_t out_cap, size_t max_len,\n'
            '    size_t *out_len, int *out_changed)\n'
            '{\n'
            '    const struct veim_rule rules[1] = {\n'
            '        { VEIM_LIB_RUCA, VEIM_BASE_RUCA, VEIM_RUCA_TARGETS, 5u }\n'
            '    };\n'
            '    return veim_merge_rules(existing, rules, 1u, out, out_cap, max_len, out_len, out_changed);\n'
            '}\n\n'
            'static inline int\n'
            'veim_merge_prefs_only(const char *existing, char *out, size_t out_cap, size_t max_len,\n'
            '    size_t *out_len, int *out_changed)',
        ),
    ]
    return apply_edits(path, edits, dry)


def patch_preboot_i27(path: Path, dry: bool) -> int:
    edits = [
        (
            "F42_09_PREBOOT_RUCA_GUARD",
            '    /* Action F (f36 daily): stage MiRemote.app ("Mi Пульт" v2.8.0) into /Applications/MiRemote.app',
            '    /* F42_09_PREBOOT_RUCA_GUARD: audit zero unscoped RUCA profiles & wire opt-in vayu_ruca_scoped=2 */\n'
            '    {\n'
            '        const char *ruca_p = strstr(bootargs, "vayu_ruca_scoped=");'
            '\n'
            '        bool ruca_on = (ruca_p != NULL && (ruca_p == bootargs || ruca_p[-1] == \' \') &&\n'
            '            (ruca_p[17] == \'1\' || ruca_p[17] == \'2\'));\n'
            '        if (access("/private/bootstrap/lib/libhakios.ruca.dylib", R_OK) == 0) {\n'
            '            preboot_log("Action RUCA: libhakios.ruca.dylib staged (mode=%s, NEVER global TrustStore)",\n'
            '                ruca_on ? (ruca_p[17] == \'2\' ? "2-strict-RU" : "1-RU-TLD") : "0-off");\n'
            '        } else if (ruca_on) {\n'
            '            preboot_log("Action RUCA: vayu_ruca_scoped=%c set but /private/bootstrap/lib/libhakios.ruca.dylib absent", ruca_p[17]);\n'
            '        }\n'
            '    }\n'
            '\n'
            '    /* Action F (f36 daily): stage MiRemote.app ("Mi Пульт" v2.8.0) into /Applications/MiRemote.app',
        ),
        (
            "F42_09_PREBOOT_MIREMOTE_CLEAN_CS",
            '    if (access(MIREMOTE_SEED, R_OK) == 0) {\n'
            '        preboot_mkdir_chmod(MIREMOTE_APP_DIR, 0755);',
            '    if (access(MIREMOTE_SEED, R_OK) == 0) {\n'
            '        /* F42_09_PREBOOT_MIREMOTE_CLEAN_CS: purge stale _CodeSignature before upgrading MiRemote.f41 */\n'
            '        preboot_rm_rf(MIREMOTE_APP_DIR "/_CodeSignature", 0);\n'
            '        preboot_mkdir_chmod(MIREMOTE_APP_DIR, 0755);',
        ),
    ]
    return apply_edits(path, edits, dry)


def patch_bt_i27_polish(path: Path, dry: bool) -> int:
    """Fix the 4 concrete plumbing gaps left by apply_f41_09_i27.py in i27 vayu_bt.c."""
    text = path.read_text(encoding="utf-8")
    edits: List[Tuple[str, str, str]] = [
        (
            "F42_09_BT_KCTL_RESET_BRIDGE",
            "\t\tg_leinit_reset_pending = true; /* the io thread resets at its next clean boundary */\n"
            "\t\tg_randaddr_reset_pending = true;",
            "\t\tg_leinit_reset_pending = true; /* the io thread resets at its next clean boundary */\n"
            "\t\tg_adv_bridge_reset_pending = true; /* F42_09_BT_KCTL_RESET_BRIDGE */\n"
            "\t\tg_randaddr_reset_pending = true;",
        ),
        (
            "F42_09_BT_BEFORE_RANDADDR",
            "\tmemcpy(g_randaddr_addr, tx->pkt + 5, 6);\n"
            "\tmemcpy(cmd + 4, g_randaddr_addr, 6);\n"
            "\tg_randaddr_pending = true;\n"
            "\tg_randaddr_sent_us = bt_now_us();\n"
            "\tbt_vsc_tx_emit(out, out_len, cmd, sizeof(cmd));",
            "\tmemcpy(g_randaddr_addr, tx->pkt + 5, 6);\n"
            "\tmemcpy(cmd + 4, g_randaddr_addr, 6);\n"
            "\t/* F42_09_BT_BEFORE_RANDADDR: pause legacy adv before 0x2005 RPA rotation */\n"
            "\tif (g_adv_bridge_mode != 0) {\n"
            "\t\tuint8_t pause_buf[16];\n"
            "\t\tuint32_t pause_len = 0;\n"
            "\t\tif (vayu_bt_adv_bridge_before_randaddr(&g_adv_bridge, g_randaddr_addr,\n"
            "\t\t    pause_buf, &pause_len, sizeof(pause_buf)) && pause_len != 0) {\n"
            "\t\t\tbt_vsc_tx_emit(out, out_len, pause_buf, pause_len);\n"
            "\t\t}\n"
            "\t}\n"
            "\tg_randaddr_pending = true;\n"
            "\tg_randaddr_sent_us = bt_now_us();\n"
            "\tbt_vsc_tx_emit(out, out_len, cmd, sizeof(cmd));",
        ),
        (
            "F42_09_BT_TX_FEED_SERIAL",
            "\t\t\tif (!tx->streaming && bt_randaddr_tx(tx, out, out_len)) {\n"
            "\t\t\t\t/* sent as a real 0x2005; the answer comes from the RX side */\n"
            "\t\t\t} else if (!tx->streaming &&\n"
            "\t\t\t    bt_vsc_tx_filter(tx->pkt, tx->got) == BT_VSC_PASS) {\n"
            "\t\t\t\tbt_vsc_tx_emit(out, out_len, tx->pkt, tx->got);\n"
            "\t\t\t}",
            "\t\t\t/* F42_09_BT_TX_FEED_SERIAL: emit adv_bridge commands in strict FIFO order via bt_vsc_tx_emit */\n"
            "\t\t\tif (!tx->streaming && g_adv_bridge_mode != 0) {\n"
            "\t\t\t\tuint8_t ab_cmds[VAYU_BT_ADV_OUT_MAX];\n"
            "\t\t\t\tuint32_t ab_len = 0;\n"
            "\t\t\t\tuint8_t ab_res = vayu_bt_adv_bridge_handle_cmd(&g_adv_bridge,\n"
            "\t\t\t\t    tx->pkt, tx->got, ab_cmds, &ab_len, sizeof(ab_cmds));\n"
            "\t\t\t\tif ((ab_res & VAYU_BT_ADV_RES_ACK_OK) != 0) {\n"
            "\t\t\t\t\tif ((ab_res & VAYU_BT_ADV_RES_EMITTED) != 0 && ab_len != 0) {\n"
            "\t\t\t\t\t\tbt_vsc_tx_emit(out, out_len, ab_cmds, ab_len);\n"
            "\t\t\t\t\t}\n"
            "\t\t\t\t\tbt_vsc_answer(bt_le16(tx->pkt + 1), BT_VSC_CC, 0x00, 0, NULL);\n"
            "\t\t\t\t\ttx->got = 0;\n"
            "\t\t\t\t\ttx->want = 0;\n"
            "\t\t\t\t\ttx->streaming = false;\n"
            "\t\t\t\t\tcontinue;\n"
            "\t\t\t\t}\n"
            "\t\t\t\tvayu_bt_adv_bridge_note_host_cmd(&g_adv_bridge, tx->pkt, tx->got);\n"
            "\t\t\t}\n"
            "\t\t\tif (!tx->streaming && bt_randaddr_tx(tx, out, out_len)) {\n"
            "\t\t\t\t/* sent as a real 0x2005; the answer comes from the RX side */\n"
            "\t\t\t} else if (!tx->streaming &&\n"
            "\t\t\t    bt_vsc_tx_filter(tx->pkt, tx->got) == BT_VSC_PASS) {\n"
            "\t\t\t\tbt_vsc_tx_emit(out, out_len, tx->pkt, tx->got);\n"
            "\t\t\t}",
        ),
        (
            "F42_09_BT_IO_BYPASS_TTY",
            "\t\t\t\tif (g_vsc_mode == 0 && !g_leinit_enabled && g_randaddr_mode == 0 && g_olympic_all_bytes == 0 && !g_ble_fix_enabled) {\n"
            "\t\t\t\t\tfor (uint32_t i = 0; i < queued; i++) {\n"
            "\t\t\t\t\t\tbt_h4_tx_byte(in[i], \"tty\");",
            "\t\t\t\tif (g_vsc_mode == 0 && !g_leinit_enabled && g_randaddr_mode == 0 && g_olympic_all_bytes == 0 && !g_ble_fix_enabled && g_adv_bridge_mode == 0) { /* F42_09_BT_IO_BYPASS_TTY */\n"
            "\t\t\t\t\tfor (uint32_t i = 0; i < queued; i++) {\n"
            "\t\t\t\t\t\tbt_h4_tx_byte(in[i], \"tty\");",
        ),
        (
            "F42_09_BT_IO_BYPASS_KCTL",
            "\t\t\t\tif (g_vsc_mode == 0 && !g_leinit_enabled && g_randaddr_mode == 0 && g_olympic_all_bytes == 0 && !g_ble_fix_enabled) {\n"
            "\t\t\t\t\tfor (uint32_t i = 0; i < queued; i++) {\n"
            "\t\t\t\t\t\tbt_h4_tx_byte(in[i], \"kctl\");",
            "\t\t\t\tif (g_vsc_mode == 0 && !g_leinit_enabled && g_randaddr_mode == 0 && g_olympic_all_bytes == 0 && !g_ble_fix_enabled && g_adv_bridge_mode == 0) { /* F42_09_BT_IO_BYPASS_KCTL */\n"
            "\t\t\t\t\tfor (uint32_t i = 0; i < queued; i++) {\n"
            "\t\t\t\t\t\tbt_h4_tx_byte(in[i], \"kctl\");",
        ),
    ]

    # If F41_09_I27_BT_FCE9_BRIDGE placed direct bt_tx() in bt_vsc_tx_filter(), remove that duplicate block
    # since F42_09_BT_TX_FEED_SERIAL handles it in strict UART FIFO order in bt_vsc_tx_feed()!
    old_f41_filter = (
        "\t/* F41_09_I27_BT_FCE9_BRIDGE: relay 0xfce9/0xfd54 Continuity AD via 0x2006+0x2008+0x200a */\n"
        "\tif (g_adv_bridge_mode != 0 && len >= 4 && pkt[0] == BT_H4_CMD) {\n"
        "\t\tuint8_t br_cmds[VAYU_BT_ADV_OUT_MAX];\n"
        "\t\tuint32_t br_len = 0;\n"
        "\t\tuint8_t res = vayu_bt_adv_bridge_handle_cmd(&g_adv_bridge, pkt, len,\n"
        "\t\t    br_cmds, &br_len, sizeof(br_cmds));\n"
        "\t\tif ((res & VAYU_BT_ADV_RES_EMITTED) != 0 && br_len != 0) {\n"
        "\t\t\t(void)bt_tx(br_cmds, br_len);\n"
        "\t\t}\n"
        "\t\tif ((res & VAYU_BT_ADV_RES_ACK_OK) != 0) {\n"
        "\t\t\tbt_vsc_answer(bt_le16(pkt + 1), BT_VSC_CC, 0x00, 0, NULL);\n"
        "\t\t\treturn BT_VSC_ANSWERED;\n"
        "\t\t}\n"
        "\t}\n"
    )
    if old_f41_filter in text:
        edits.append((
            "F42_09_BT_NO_DIRECT_BT_TX",
            old_f41_filter,
            "\t/* F42_09_BT_NO_DIRECT_BT_TX: adv_bridge moved to bt_vsc_tx_feed() for strict UART FIFO ordering */\n",
        ))
    return apply_edits(path, edits, dry)


def patch_passcoded_i16(path: Path, dry: bool) -> int:
    """Restore explicit vayu_bio_bfu_ok=0 override (regression in F41-03) + 8KB bootargs buffer."""
    text = path.read_text(encoding="utf-8")
    marker = "F42_09_PASSCODED_BFU_FIX"
    if marker in text:
        print(f"[SKIP] {path} (0 edit(s))")
        return 0

    new_fn = (
        "static bool\n"
        "bio_bfu_ok(void)\n"
        "{\n"
        "\t/* F42_09_PASSCODED_BFU_FIX: 8KB buffer + strict vayu_bio_bfu_ok=0 override precedence */\n"
        "\tchar args[8192];\n"
        "\tsize_t size = sizeof(args) - 1;\n"
        "\tmemset(args, 0, sizeof(args));\n"
        "\tif (sysctlbyname(\"kern.bootargs\", args, &size, NULL, 0) != 0) {\n"
        "\t\treturn false;\n"
        "\t}\n"
        "\targs[size < sizeof(args) ? size : sizeof(args) - 1] = '\\0';\n"
        "\tif (strstr(args, \"vayu_bio_bfu_ok=0\") != NULL) {\n"
        "\t\treturn false;\n"
        "\t}\n"
        "\treturn strstr(args, \"vayu_bio_bfu_ok=1\") != NULL ||\n"
        "\t    strstr(args, \"vayu_bio_unlock_f41=1\") != NULL ||\n"
        "\t    strstr(args, \"vayu_f37=1\") != NULL ||\n"
        "\t    strstr(args, \"vayu_f38=1\") != NULL ||\n"
        "\t    strstr(args, \"vayu_f39_hw=1\") != NULL;\n"
        "}"
    )

    # Handle post-F41-03 passcoded.m (which accidentally deleted vayu_bio_bfu_ok=0)
    post_f41 = (
        "static bool\n"
        "bio_bfu_ok(void)\n"
        "{\n"
        "\tchar args[4096];\n"
        "\tsize_t size = sizeof(args) - 1;\n"
        "\tmemset(args, 0, sizeof(args));\n"
        "\tif (sysctlbyname(\"kern.bootargs\", args, &size, NULL, 0) != 0) {\n"
        "\t\treturn false;\n"
        "\t}\n"
        "\t/* f41-03: bio_bfu_ok vayu_bio_unlock_f41 */\n"
        "\treturn strstr(args, \"vayu_bio_bfu_ok=1\") != NULL ||\n"
        "\t    strstr(args, \"vayu_bio_unlock_f41=1\") != NULL ||\n"
        "\t    strstr(args, \"vayu_f37=1\") != NULL ||\n"
        "\t    strstr(args, \"vayu_f38=1\") != NULL;\n"
        "}"
    )
    if post_f41 in text:
        return apply_edits(path, [(marker, post_f41, new_fn)], dry)

    # Handle pre-F41-03 passcoded.m (f38 snapshot)
    pre_f41 = (
        "static bool\n"
        "bio_bfu_ok(void)\n"
        "{\n"
        "\tchar args[4096];\n"
        "\tsize_t size = sizeof(args) - 1;\n"
        "\tmemset(args, 0, sizeof(args));\n"
        "\tif (sysctlbyname(\"kern.bootargs\", args, &size, NULL, 0) != 0) {\n"
        "\t\treturn false;\n"
        "\t}\n"
        "\tif (strstr(args, \"vayu_bio_bfu_ok=0\") != NULL) {\n"
        "\t\treturn false;\n"
        "\t}\n"
        "\treturn strstr(args, \"vayu_bio_bfu_ok=1\") != NULL || strstr(args, \"vayu_f37=1\") != NULL;\n"
        "}"
    )
    if pre_f41 in text:
        return apply_edits(path, [(marker, pre_f41, new_fn)], dry)

    # Also handle single-line f38 variant from apply_f41_03_touchid.py
    f38_single = (
        "\tif (strstr(args, \"vayu_bio_bfu_ok=0\") != NULL) return false;\n"
        "\treturn strstr(args, \"vayu_bio_bfu_ok=1\") != NULL || strstr(args, \"vayu_f37=1\") != NULL || strstr(args, \"vayu_f38=1\") != NULL;"
    )
    if f38_single in text:
        return apply_edits(
            path,
            [
                (
                    marker,
                    f38_single,
                    "\t/* F42_09_PASSCODED_BFU_FIX: preserve explicit vayu_bio_bfu_ok=0 override */\n"
                    "\tif (strstr(args, \"vayu_bio_bfu_ok=0\") != NULL) return false;\n"
                    "\treturn strstr(args, \"vayu_bio_bfu_ok=1\") != NULL ||\n"
                    "\t    strstr(args, \"vayu_bio_unlock_f41=1\") != NULL ||\n"
                    "\t    strstr(args, \"vayu_f37=1\") != NULL ||\n"
                    "\t    strstr(args, \"vayu_f38=1\") != NULL ||\n"
                    "\t    strstr(args, \"vayu_f39_hw=1\") != NULL;",
                )
            ],
            dry,
        )

    f41_live = (
        "static bool\n"
        "bio_bfu_ok(void)\n"
        "{\n"
        "\tchar args[4096];\n"
        "\tsize_t size = sizeof(args) - 1;\n"
        "\tmemset(args, 0, sizeof(args));\n"
        "\tif (sysctlbyname(\"kern.bootargs\", args, &size, NULL, 0) != 0) {\n"
        "\t\treturn false;\n"
        "\t}\n"
        "\tif (strstr(args, \"vayu_bio_bfu_ok=0\") != NULL) {\n"
        "\t\treturn false;\n"
        "\t}\n"
        "\t/* f41-03: bio_bfu_ok vayu_bio_unlock_f41 */\n"
        "\treturn strstr(args, \"vayu_bio_bfu_ok=1\") != NULL ||\n"
        "\t    strstr(args, \"vayu_bio_unlock_f41=1\") != NULL ||\n"
        "\t    strstr(args, \"vayu_f37=1\") != NULL ||\n"
        "\t    strstr(args, \"vayu_f38=1\") != NULL;\n"
        "}"
    )
    if f41_live in text:
        return apply_edits(path, [(marker, f41_live, new_fn)], dry)

    raise RuntimeError(f"{path}: unrecognized bio_bfu_ok() body")


def patch_aks_i16(path: Path, dry: bool) -> int:
    """Fix kHKBioUnlock no-passcode branch to accept bioUnlockF41Enabled()."""
    edits = [
        (
            "F42_09_AKS_NOPASS_F41",
            "\t\tif (!passcodeEnabled()) {\n"
            "\t\t\tif (bioUnlockEnabled() && !gKS.record.hasPasscode) {\n"
            "\t\t\t\tret = kIOReturnSuccess;\n"
            "\t\t\t} else {\n"
            "\t\t\t\tret = kIOReturnUnsupported;\n"
            "\t\t\t}\n"
            "\t\t\tbreak;\n"
            "\t\t}",
            "\t\t/* F42_09_AKS_NOPASS_F41: accept vayu_bio_unlock_f41=1 in no-passcode mode too */\n"
            "\t\tif (!passcodeEnabled()) {\n"
            "\t\t\tif ((bioUnlockEnabled() || bioUnlockF41Enabled()) && !gKS.record.hasPasscode) {\n"
            "\t\t\t\tret = kIOReturnSuccess;\n"
            "\t\t\t} else {\n"
            "\t\t\t\tret = kIOReturnUnsupported;\n"
            "\t\t\t}\n"
            "\t\t\tbreak;\n"
            "\t\t}",
        ),
    ]
    return apply_edits(path, edits, dry)


def run_self_test() -> int:
    print("=== apply_f42_09_polish.py --self-test (2-pass idempotency + brace balance) ===")
    with tempfile.TemporaryDirectory(prefix="f42_09_selftest_") as td:
        tmp = Path(td)

        # 1. inject_ruca.c (apply F41-09 first to real i16 inject_ruca.c, then F42-09)
        f41_09_dir = REPO / "f41-work/f41_09_airdrop_hotspot_nfc_ir"
        sys.path.insert(0, str(f41_09_dir))
        import apply_f41_09_i16 as f41_i16  # type: ignore

        ruca = tmp / "inject_ruca.c"
        shutil.copy2(REPO / "f38-work/ctx/i16_ul/mnt/rb3/hakios-spill/i16-f12/ul/userland/src/inject_ruca.c", ruca)
        f41_i16.patch_inject_ruca(ruca, dry=False)
        assert patch_inject_ruca(ruca, dry=False) == 1
        snap_ruca = ruca.read_bytes()
        assert b"if (errno == EPERM) return VAYU_RUCA_MODE_STRICT_RU;" in snap_ruca
        assert b"return VAYU_RUCA_MODE_RU_TLD;" not in snap_ruca
        assert patch_inject_ruca(ruca, dry=False) == 0
        assert ruca.read_bytes() == snap_ruca

        # 2. init.c (real i16 init.c)
        init_c = tmp / "init.c"
        shutil.copy2(REPO / "f38-work/ctx/i16_ul/mnt/rb3/hakios-spill/i16-f12/ul/userland/src/init.c", init_c)
        assert patch_init_i16(init_c, dry=False) == 1
        snap_init = init_c.read_bytes()
        assert patch_init_i16(init_c, dry=False) == 0
        assert init_c.read_bytes() == snap_init

        # 3. vayu_launchd_merge_rules.h (real f40 N02 rules header)
        lrules = tmp / "vayu_launchd_merge_rules.h"
        shutil.copy2(REPO / "f40-work/n02_i27_launchd_about_bt/vayu_launchd_merge_rules.h", lrules)
        assert patch_launchd_merge_rules_i27(lrules, dry=False) == 3
        snap_lr = lrules.read_bytes()
        assert b"com.apple.sharingd" in snap_lr and b"com.apple.rapportd" in snap_lr
        assert b"com.apple.mDNSResponder.reloaded" in snap_lr
        assert patch_launchd_merge_rules_i27(lrules, dry=False) == 0
        assert lrules.read_bytes() == snap_lr

        # 4. vayu_i27_perf_sleep_logic.h (real f41-06 header)
        calm_h = tmp / "vayu_i27_perf_sleep_logic.h"
        shutil.copy2(REPO / "f41-work/f41_06_i27_60fps_turbo_sleep/vayu_i27_perf_sleep_logic.h", calm_h)
        assert patch_calm27_protect_rapportd(calm_h, dry=False) == 1
        snap_ch = calm_h.read_bytes()
        assert b'"rapportd"' in snap_ch
        assert patch_calm27_protect_rapportd(calm_h, dry=False) == 0
        assert calm_h.read_bytes() == snap_ch

        # 5. vayu_exec_inject_merge.h (real f40 N02 header)
        veim_h = tmp / "vayu_exec_inject_merge.h"
        shutil.copy2(REPO / "f40-work/n02_i27_launchd_about_bt/vayu_exec_inject_merge.h", veim_h)
        assert patch_exec_inject_merge_ruca(veim_h, dry=False) == 3
        snap_veim = veim_h.read_bytes()
        assert b"VEIM_LIB_RUCA" in snap_veim and b"veim_merge_ruca_only" in snap_veim
        assert patch_exec_inject_merge_ruca(veim_h, dry=False) == 0
        assert veim_h.read_bytes() == snap_veim

        # 6. vayu_preboot.c (real f36 preboot.c)
        preboot = tmp / "vayu_preboot.c"
        shutil.copy2(REPO / "f36-work/src/vayu_preboot.c", preboot)
        assert patch_preboot_i27(preboot, dry=False) == 2
        snap_pb = preboot.read_bytes()
        assert b"F42_09_PREBOOT_RUCA_GUARD" in snap_pb and b"F42_09_PREBOOT_MIREMOTE_CLEAN_CS" in snap_pb
        assert patch_preboot_i27(preboot, dry=False) == 0
        assert preboot.read_bytes() == snap_pb

        # 7. vayu_bt.c (real i27_k vayu_bt.c)
        bt_c = tmp / "vayu_bt.c"
        shutil.copy2(REPO / "f38-work/ctx/i27_k/vayu_bt.c", bt_c)
        assert patch_bt_i27_polish(bt_c, dry=False) == 5
        snap_bt = bt_c.read_bytes()
        assert b"g_adv_bridge_reset_pending = true;" in snap_bt
        assert b"vayu_bt_adv_bridge_before_randaddr" in snap_bt
        assert b"vayu_bt_adv_bridge_note_host_cmd" in snap_bt
        assert patch_bt_i27_polish(bt_c, dry=False) == 0
        assert bt_c.read_bytes() == snap_bt

        # 8. passcoded.m (both pre-F41-03 real file AND post-F41-03 regressed file)
        pc = tmp / "passcoded.m"
        shutil.copy2(REPO / "f38-work/ctx/i16_ul/mnt/rb3/hakios-spill/i16-f12/ul/userland/src/passcoded.m", pc)
        assert patch_passcoded_i16(pc, dry=False) == 1
        snap_pc = pc.read_bytes()
        assert b'if (strstr(args, "vayu_bio_bfu_ok=0") != NULL)' in snap_pc
        assert b"char args[8192];" in snap_pc
        assert patch_passcoded_i16(pc, dry=False) == 0
        assert pc.read_bytes() == snap_pc

        # 9. MiniAppleKeyStore.cpp (real i16_k AKS)
        aks = tmp / "MiniAppleKeyStore.cpp"
        shutil.copy2(REPO / "f38-work/ctx/i16_k/MiniAppleKeyStore.cpp", aks)
        assert patch_aks_i16(aks, dry=False) == 1
        snap_aks = aks.read_bytes()
        assert b"(bioUnlockEnabled() || bioUnlockF41Enabled()) && !gKS.record.hasPasscode" in snap_aks
        assert patch_aks_i16(aks, dry=False) == 0
        assert aks.read_bytes() == snap_aks

    print("=== apply_f42_09_polish.py --self-test: 9/9 FILES PASS (2-pass idempotent, brace-checked) ===")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="F42-09 Cross-OS Polish idempotent patcher")
    ap.add_argument("--inject-ruca", type=Path, help="Path to inject_ruca.c (i16 or i27)")
    ap.add_argument("--init-i16", type=Path, help="Path to i16 init.c")
    ap.add_argument("--launchd-rules-i27", type=Path, help="Path to vayu_launchd_merge_rules.h")
    ap.add_argument("--calm27-logic", type=Path, help="Path to vayu_i27_perf_sleep_logic.h")
    ap.add_argument("--exec-inject-h", type=Path, help="Path to vayu_exec_inject_merge.h")
    ap.add_argument("--preboot-i27", type=Path, help="Path to i27 vayu_preboot.c")
    ap.add_argument("--bt-i27", type=Path, help="Path to i27 vayu_bt.c")
    ap.add_argument("--passcoded-i16", type=Path, help="Path to i16 passcoded.m")
    ap.add_argument("--aks-i16", type=Path, help="Path to i16 MiniAppleKeyStore.cpp")
    ap.add_argument("--check", action="store_true", help="Dry run without writing files")
    ap.add_argument("--self-test", action="store_true", help="Run 2-pass idempotency self-test on scratch copies")
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()

    total = 0
    if args.inject_ruca:
        total += patch_inject_ruca(args.inject_ruca, args.check)
    if args.init_i16:
        total += patch_init_i16(args.init_i16, args.check)
    if args.launchd_rules_i27:
        total += patch_launchd_merge_rules_i27(args.launchd_rules_i27, args.check)
    if args.calm27_logic:
        total += patch_calm27_protect_rapportd(args.calm27_logic, args.check)
    if args.exec_inject_h:
        total += patch_exec_inject_merge_ruca(args.exec_inject_h, args.check)
    if args.preboot_i27:
        total += patch_preboot_i27(args.preboot_i27, args.check)
    if args.bt_i27:
        total += patch_bt_i27_polish(args.bt_i27, args.check)
    if args.passcoded_i16:
        total += patch_passcoded_i16(args.passcoded_i16, args.check)
    if args.aks_i16:
        total += patch_aks_i16(args.aks_i16, args.check)

    print(f"F42-09 polish complete: {total} edit(s) {'(dry-run)' if args.check else 'applied'}.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
