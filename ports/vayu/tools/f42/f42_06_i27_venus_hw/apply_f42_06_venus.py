#!/usr/bin/env python3
"""
Track F42-06 (iOS 27 SM8150 Venus Hardware Video Codec Step 4/15..15/15 Bring-Up)
Brace-checked, 2-pass idempotent patcher for XNU-12377 (vayu-shared) on top of f41.

Patches:
  1. bsd/sys/vayu_venus_pwr.h
     - Adds fine-grained power steps VAYU_VENUS_POWER_GCC_XO, GCC_AXIC, GCC_AXI0,
       GCC_AXI1, and MMCC_HANDSHAKE after VAYU_VENUS_POWER_RESETS.
     - Adds mode 4 (VAYU_VENUS_POWER_GDSC_THEN_REST, tolerant mmcc = 1) and bumps
       VAYU_VENUS_POWER_MODES to 5u, keeping modes 0..3 bit-for-bit intact.
     - Adds vayu_venus_mmcc_deferred() and vayu_venus_power_mode_name().
  2. bsd/dev/vayu_venus.c
     - Gates gcc video_axi0 (0x10b024) on (g_gdsc_mask & 2u) and gcc video_axi1
       (0x10b028) on (g_gdsc_mask & 4u) in BOTH gcc_video_rest_up() and venus_resets().
     - Defers wrapper MMCC handshake (0x94/0x90, 0x114/0x110) and GDSCR bit 1
       (HW_CONTROL) in gdsc_up() when mode 4 is active until VAYU_VENUS_POWER_MMCC_HANDSHAKE;
       on no-ack in tolerant mode, keeps mvs0/mvs1 SW-controlled (bit 1 = 0).
     - Adds mode 4 exact reverse teardown in venus_power_down() and vayu_venus_quiesce().
     - Makes vayu_venus_vt=1 auto-default to g_pwr = VAYU_VENUS_POWER_GDSC_THEN_REST (4)
       and g_voted = 1 (still overridable via vayu_venus_pwr=N / vayu_venus27_voted=0),
       with zero behavioral change when vayu_venus_vt=0 and vayu_venus27=0.
     - Verifies PAS ID 9 and pil_video_region == 0x97600000 (5 MiB, never 0x96e00000).
  3. bsd/dev/vayu_pas.c (conditional)
     - Verifies root_file() checks /fw, /private/bootstrap/fw, and /redwood/fw; patches
       idempotently if /private/bootstrap/fw is absent.

Usage:
  python3 apply_f42_06_venus.py --tree /path/to/vayu-shared [--check]
  python3 apply_f42_06_venus.py --venus-pwr-h ... --venus-c ... [--pas-c ...] [--check]
  python3 apply_f42_06_venus.py --self-test
"""

from __future__ import annotations

import argparse
import os
import shutil
import sys
import tempfile
from pathlib import Path
from typing import Tuple

MARKER_PWR_H = "/* F42_06_VENUS_PWR_MODE4 */"
MARKER_VENUS_C_GCC = "/* F42_06_VENUS_GCC_GATING */"
MARKER_VENUS_C_GDSC = "/* F42_06_VENUS_DEFERRED_MMCC */"
MARKER_VENUS_C_PLAN = "/* F42_06_VENUS_MODE4_EXEC */"
MARKER_VENUS_C_QUIESCE = "/* F42_06_VENUS_MODE4_QUIESCE */"
MARKER_VENUS_C_INIT = "/* F42_06_VENUS_VT_PWR4_DEFAULTS */"
MARKER_PAS_C = "/* F42_06_PAS_MULTI_FW_DIRS */"


def check_c_balance(src: str, label: str) -> None:
    """Lexer-aware C brace/paren/bracket balance check ignoring comments and literals."""
    i = 0
    n = len(src)
    curly = 0
    paren = 0
    square = 0
    line = 1
    while i < n:
        ch = src[i]
        if ch == "\n":
            line += 1
            i += 1
            continue
        # Line comment
        if ch == "/" and i + 1 < n and src[i + 1] == "/":
            i += 2
            while i < n and src[i] != "\n":
                i += 1
            continue
        # Block comment
        if ch == "/" and i + 1 < n and src[i + 1] == "*":
            i += 2
            while i + 1 < n and not (src[i] == "*" and src[i + 1] == "/"):
                if src[i] == "\n":
                    line += 1
                i += 1
            if i + 1 >= n:
                raise RuntimeError(f"{label}: unterminated /* comment")
            i += 2
            continue
        # String or char literal
        if ch in ('"', "'"):
            quote = ch
            i += 1
            while i < n:
                if src[i] == "\\" and i + 1 < n:
                    if src[i + 1] == "\n":
                        line += 1
                    i += 2
                    continue
                if src[i] == quote:
                    i += 1
                    break
                if src[i] == "\n":
                    line += 1
                i += 1
            continue
        if ch == "{":
            curly += 1
        elif ch == "}":
            curly -= 1
            if curly < 0:
                raise RuntimeError(f"{label}: unmatched '}}' at line {line}")
        elif ch == "(":
            paren += 1
        elif ch == ")":
            paren -= 1
            if paren < 0:
                raise RuntimeError(f"{label}: unmatched ')' at line {line}")
        elif ch == "[":
            square += 1
        elif ch == "]":
            square -= 1
            if square < 0:
                raise RuntimeError(f"{label}: unmatched ']' at line {line}")
        i += 1

    if curly != 0 or paren != 0 or square != 0:
        raise RuntimeError(
            f"{label}: unbalanced delimiters after patch "
            f"(curly={curly}, paren={paren}, square={square})"
        )


def atomic_write(path: Path, data: str) -> None:
    fd, tmp_name = tempfile.mkstemp(prefix=path.name + ".", dir=str(path.parent))
    try:
        with os.fdopen(fd, "w", encoding="utf-8", newline="") as f:
            f.write(data)
        os.replace(tmp_name, path)
    except Exception:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        raise


def replace_unique(src: str, anchor: str, replacement: str, label: str) -> str:
    cnt = src.count(anchor)
    if cnt != 1:
        raise RuntimeError(f"{label}: expected 1 occurrence of anchor, found {cnt}")
    return src.replace(anchor, replacement, 1)


# ---- Patch 1: bsd/sys/vayu_venus_pwr.h ------------------------------------------------------------

PWR_H_ANCHOR = """\tVAYU_VENUS_POWER_RESETS,        /* the four block resets, the interrupt mask, the ack */
\tVAYU_VENUS_POWER_STEPS
};

#define VAYU_VENUS_POWER_LEGACY         0u      /* k25: GDSCs first, MMCC CONTROL <- 0, fatal */
#define VAYU_VENUS_POWER_CLOCKS_FIRST_1 1u      /* clocks first, MMCC CONTROL <- 1, tolerant */
#define VAYU_VENUS_POWER_CLOCKS_FIRST_0 2u      /* clocks first, MMCC CONTROL <- 0, tolerant */
#define VAYU_VENUS_POWER_LEGACY_1       3u      /* k25 order, MMCC CONTROL <- 1, tolerant */
#define VAYU_VENUS_POWER_MODES          4u

/*
 * The value written to WRAPPER_VCODEC0_MMCC_POWER_CONTROL in this mode, or -1 for the k25
 * handshake (CONTROL <- 0, and a missing acknowledgement is a failure).
 */
static inline int
vayu_venus_mmcc_control(uint32_t mode)
{
\tswitch (mode) {
\tcase VAYU_VENUS_POWER_CLOCKS_FIRST_1:
\tcase VAYU_VENUS_POWER_LEGACY_1:
\t\treturn 1;
\tcase VAYU_VENUS_POWER_CLOCKS_FIRST_0:
\t\treturn 0;
\tdefault:
\t\treturn -1;
\t}
}

/* True for the modes whose order is clocks first; the k25 order is what everything else gets. */
static inline int
vayu_venus_clocks_first(uint32_t mode)
{
\treturn mode == VAYU_VENUS_POWER_CLOCKS_FIRST_1 || mode == VAYU_VENUS_POWER_CLOCKS_FIRST_0;
}

/*
 * Fill steps[0..count) with the order for `mode' and return the count, or 0 if the buffer is
 * too small.  Every step appears exactly once.  An unknown mode gets the k25 order: nothing
 * new is ever run by accident.
 */
static inline unsigned
vayu_venus_power_plan(uint32_t mode, uint8_t *steps, unsigned capacity)
{
\tstatic const uint8_t legacy[] = {
\t\tVAYU_VENUS_POWER_RAILS, VAYU_VENUS_POWER_BCM, VAYU_VENUS_POWER_GCC_AHB,
\t\tVAYU_VENUS_POWER_GDSC_MVSC, VAYU_VENUS_POWER_GDSC_MVS0, VAYU_VENUS_POWER_GDSC_MVS1,
\t\tVAYU_VENUS_POWER_GCC_REST, VAYU_VENUS_POWER_CC_XO, VAYU_VENUS_POWER_PLL0,
\t\tVAYU_VENUS_POWER_IRIS_RCG, VAYU_VENUS_POWER_IRIS_AHB, VAYU_VENUS_POWER_MVSC_CORE,
\t\tVAYU_VENUS_POWER_MVS0_CORE, VAYU_VENUS_POWER_MVS1_CORE, VAYU_VENUS_POWER_RESETS,
\t};
\tstatic const uint8_t clocks_first[] = {
\t\tVAYU_VENUS_POWER_RAILS, VAYU_VENUS_POWER_BCM, VAYU_VENUS_POWER_GCC_AHB,
\t\tVAYU_VENUS_POWER_GCC_REST, VAYU_VENUS_POWER_CC_XO, VAYU_VENUS_POWER_PLL0,
\t\tVAYU_VENUS_POWER_IRIS_RCG, VAYU_VENUS_POWER_IRIS_AHB, VAYU_VENUS_POWER_MVSC_CORE,
\t\tVAYU_VENUS_POWER_MVS0_CORE, VAYU_VENUS_POWER_MVS1_CORE, VAYU_VENUS_POWER_GDSC_MVSC,
\t\tVAYU_VENUS_POWER_GDSC_MVS0, VAYU_VENUS_POWER_GDSC_MVS1, VAYU_VENUS_POWER_RESETS,
\t};
\tconst uint8_t *from = vayu_venus_clocks_first(mode) ? clocks_first : legacy;
\tunsigned count = vayu_venus_clocks_first(mode) ?
\t    (unsigned)(sizeof(clocks_first) / sizeof(clocks_first[0])) :
\t    (unsigned)(sizeof(legacy) / sizeof(legacy[0]));

\tif (steps == 0 || capacity < count) {
\t\treturn 0;
\t}
\tfor (unsigned i = 0; i < count; i++) {
\t\tsteps[i] = from[i];
\t}
\treturn count;
}

static inline const char *
vayu_venus_power_step_name(uint32_t step)
{
\tswitch (step) {
\tcase VAYU_VENUS_POWER_RAILS: return "rails";
\tcase VAYU_VENUS_POWER_BCM: return "bcm";
\tcase VAYU_VENUS_POWER_GCC_AHB: return "gcc video_ahb";
\tcase VAYU_VENUS_POWER_GCC_REST: return "gcc video_xo/axic/axi0/axi1";
\tcase VAYU_VENUS_POWER_CC_XO: return "video_cc_xo";
\tcase VAYU_VENUS_POWER_PLL0: return "pll0";
\tcase VAYU_VENUS_POWER_IRIS_RCG: return "iris_clk_src";
\tcase VAYU_VENUS_POWER_IRIS_AHB: return "video_cc_iris_ahb";
\tcase VAYU_VENUS_POWER_MVSC_CORE: return "video_cc_mvsc_core";
\tcase VAYU_VENUS_POWER_MVS0_CORE: return "video_cc_mvs0_core";
\tcase VAYU_VENUS_POWER_MVS1_CORE: return "video_cc_mvs1_core";
\tcase VAYU_VENUS_POWER_GDSC_MVSC: return "GDSC mvsc";
\tcase VAYU_VENUS_POWER_GDSC_MVS0: return "GDSC mvs0";
\tcase VAYU_VENUS_POWER_GDSC_MVS1: return "GDSC mvs1";
\tcase VAYU_VENUS_POWER_RESETS: return "resets";
\tdefault: return "?";
\t}
}"""

PWR_H_REPLACE = f"""\tVAYU_VENUS_POWER_RESETS,        /* the four block resets, the interrupt mask, the ack */
\t{MARKER_PWR_H}
\tVAYU_VENUS_POWER_GCC_XO,        /* gcc video_xo 0xb040 */
\tVAYU_VENUS_POWER_GCC_AXIC,      /* gcc video_axic 0xb02c (after GDSC_MVSC + MVSC_CORE) */
\tVAYU_VENUS_POWER_GCC_AXI0,      /* gcc video_axi0 0xb024 (after GDSC_MVS0 + MVS0_CORE, mask & 2) */
\tVAYU_VENUS_POWER_GCC_AXI1,      /* gcc video_axi1 0xb028 (after GDSC_MVS1 + MVS1_CORE, mask & 4) */
\tVAYU_VENUS_POWER_MMCC_HANDSHAKE,/* deferred wrapper MMCC 0x94/0x90 (+0x114/0x110) + HW_CONTROL */
\tVAYU_VENUS_POWER_STEPS
}};

#define VAYU_VENUS_POWER_LEGACY         0u      /* k25: GDSCs first, MMCC CONTROL <- 0, fatal */
#define VAYU_VENUS_POWER_CLOCKS_FIRST_1 1u      /* clocks first, MMCC CONTROL <- 1, tolerant */
#define VAYU_VENUS_POWER_CLOCKS_FIRST_0 2u      /* clocks first, MMCC CONTROL <- 0, tolerant */
#define VAYU_VENUS_POWER_LEGACY_1       3u      /* k25 order, MMCC CONTROL <- 1, tolerant */
#define VAYU_VENUS_POWER_GDSC_THEN_REST 4u      /* F42-06: base clks -> per-domain GDSC/core/AXI -> deferred MMCC -> resets */
#define VAYU_VENUS_POWER_MODES          5u

/*
 * The value written to WRAPPER_VCODEC0_MMCC_POWER_CONTROL in this mode, or -1 for the k25
 * handshake (CONTROL <- 0, and a missing acknowledgement is a failure).
 */
static inline int
vayu_venus_mmcc_control(uint32_t mode)
{{
\tswitch (mode) {{
\tcase VAYU_VENUS_POWER_CLOCKS_FIRST_1:
\tcase VAYU_VENUS_POWER_LEGACY_1:
\tcase VAYU_VENUS_POWER_GDSC_THEN_REST:
\t\treturn 1;
\tcase VAYU_VENUS_POWER_CLOCKS_FIRST_0:
\t\treturn 0;
\tdefault:
\t\treturn -1;
\t}}
}}

/* True for the modes whose order is clocks first; the k25 order is what everything else gets. */
static inline int
vayu_venus_clocks_first(uint32_t mode)
{{
\treturn mode == VAYU_VENUS_POWER_CLOCKS_FIRST_1 || mode == VAYU_VENUS_POWER_CLOCKS_FIRST_0;
}}

/* True when wrapper MMCC handshake and GDSC HW_CONTROL are deferred until after core+AXI clocks. */
static inline int
vayu_venus_mmcc_deferred(uint32_t mode)
{{
\treturn mode == VAYU_VENUS_POWER_GDSC_THEN_REST;
}}

static inline const char *
vayu_venus_power_mode_name(uint32_t mode)
{{
\tswitch (mode) {{
\tcase VAYU_VENUS_POWER_CLOCKS_FIRST_1:
\tcase VAYU_VENUS_POWER_CLOCKS_FIRST_0:
\t\treturn "clocks first";
\tcase VAYU_VENUS_POWER_LEGACY_1:
\t\treturn "the k25 order (tolerant)";
\tcase VAYU_VENUS_POWER_GDSC_THEN_REST:
\t\treturn "GDSC-then-AXI (deferred MMCC)";
\tdefault:
\t\treturn "the k25 order";
\t}}
}}

/*
 * Fill steps[0..count) with the order for `mode' and return the count, or 0 if the buffer is
 * too small.  An unknown mode gets the k25 order: nothing new is ever run by accident.
 */
static inline unsigned
vayu_venus_power_plan(uint32_t mode, uint8_t *steps, unsigned capacity)
{{
\tstatic const uint8_t legacy[] = {{
\t\tVAYU_VENUS_POWER_RAILS, VAYU_VENUS_POWER_BCM, VAYU_VENUS_POWER_GCC_AHB,
\t\tVAYU_VENUS_POWER_GDSC_MVSC, VAYU_VENUS_POWER_GDSC_MVS0, VAYU_VENUS_POWER_GDSC_MVS1,
\t\tVAYU_VENUS_POWER_GCC_REST, VAYU_VENUS_POWER_CC_XO, VAYU_VENUS_POWER_PLL0,
\t\tVAYU_VENUS_POWER_IRIS_RCG, VAYU_VENUS_POWER_IRIS_AHB, VAYU_VENUS_POWER_MVSC_CORE,
\t\tVAYU_VENUS_POWER_MVS0_CORE, VAYU_VENUS_POWER_MVS1_CORE, VAYU_VENUS_POWER_RESETS,
\t}};
\tstatic const uint8_t clocks_first[] = {{
\t\tVAYU_VENUS_POWER_RAILS, VAYU_VENUS_POWER_BCM, VAYU_VENUS_POWER_GCC_AHB,
\t\tVAYU_VENUS_POWER_GCC_REST, VAYU_VENUS_POWER_CC_XO, VAYU_VENUS_POWER_PLL0,
\t\tVAYU_VENUS_POWER_IRIS_RCG, VAYU_VENUS_POWER_IRIS_AHB, VAYU_VENUS_POWER_MVSC_CORE,
\t\tVAYU_VENUS_POWER_MVS0_CORE, VAYU_VENUS_POWER_MVS1_CORE, VAYU_VENUS_POWER_GDSC_MVSC,
\t\tVAYU_VENUS_POWER_GDSC_MVS0, VAYU_VENUS_POWER_GDSC_MVS1, VAYU_VENUS_POWER_RESETS,
\t}};
\tstatic const uint8_t gdsc_then_rest[] = {{
\t\tVAYU_VENUS_POWER_RAILS, VAYU_VENUS_POWER_BCM, VAYU_VENUS_POWER_GCC_AHB,
\t\tVAYU_VENUS_POWER_CC_XO, VAYU_VENUS_POWER_GCC_XO,
\t\tVAYU_VENUS_POWER_PLL0, VAYU_VENUS_POWER_IRIS_RCG, VAYU_VENUS_POWER_IRIS_AHB,
\t\tVAYU_VENUS_POWER_GDSC_MVSC, VAYU_VENUS_POWER_MVSC_CORE, VAYU_VENUS_POWER_GCC_AXIC,
\t\tVAYU_VENUS_POWER_GDSC_MVS0, VAYU_VENUS_POWER_MVS0_CORE, VAYU_VENUS_POWER_GCC_AXI0,
\t\tVAYU_VENUS_POWER_GDSC_MVS1, VAYU_VENUS_POWER_MVS1_CORE, VAYU_VENUS_POWER_GCC_AXI1,
\t\tVAYU_VENUS_POWER_MMCC_HANDSHAKE, VAYU_VENUS_POWER_RESETS,
\t}};
\tconst uint8_t *from;
\tunsigned count;

\tif (mode == VAYU_VENUS_POWER_GDSC_THEN_REST) {{
\t\tfrom = gdsc_then_rest;
\t\tcount = (unsigned)(sizeof(gdsc_then_rest) / sizeof(gdsc_then_rest[0]));
\t}} else if (vayu_venus_clocks_first(mode)) {{
\t\tfrom = clocks_first;
\t\tcount = (unsigned)(sizeof(clocks_first) / sizeof(clocks_first[0]));
\t}} else {{
\t\tfrom = legacy;
\t\tcount = (unsigned)(sizeof(legacy) / sizeof(legacy[0]));
\t}}

\tif (steps == 0 || capacity < count) {{
\t\treturn 0;
\t}}
\tfor (unsigned i = 0; i < count; i++) {{
\t\tsteps[i] = from[i];
\t}}
\treturn count;
}}

static inline const char *
vayu_venus_power_step_name(uint32_t step)
{{
\tswitch (step) {{
\tcase VAYU_VENUS_POWER_RAILS: return "rails";
\tcase VAYU_VENUS_POWER_BCM: return "bcm";
\tcase VAYU_VENUS_POWER_GCC_AHB: return "gcc video_ahb";
\tcase VAYU_VENUS_POWER_GCC_REST: return "gcc video_xo/axic/axi0/axi1";
\tcase VAYU_VENUS_POWER_CC_XO: return "video_cc_xo";
\tcase VAYU_VENUS_POWER_PLL0: return "pll0";
\tcase VAYU_VENUS_POWER_IRIS_RCG: return "iris_clk_src";
\tcase VAYU_VENUS_POWER_IRIS_AHB: return "video_cc_iris_ahb";
\tcase VAYU_VENUS_POWER_MVSC_CORE: return "video_cc_mvsc_core";
\tcase VAYU_VENUS_POWER_MVS0_CORE: return "video_cc_mvs0_core";
\tcase VAYU_VENUS_POWER_MVS1_CORE: return "video_cc_mvs1_core";
\tcase VAYU_VENUS_POWER_GDSC_MVSC: return "GDSC mvsc";
\tcase VAYU_VENUS_POWER_GDSC_MVS0: return "GDSC mvs0";
\tcase VAYU_VENUS_POWER_GDSC_MVS1: return "GDSC mvs1";
\tcase VAYU_VENUS_POWER_RESETS: return "resets";
\tcase VAYU_VENUS_POWER_GCC_XO: return "gcc video_xo";
\tcase VAYU_VENUS_POWER_GCC_AXIC: return "gcc video_axic";
\tcase VAYU_VENUS_POWER_GCC_AXI0: return "gcc video_axi0";
\tcase VAYU_VENUS_POWER_GCC_AXI1: return "gcc video_axi1";
\tcase VAYU_VENUS_POWER_MMCC_HANDSHAKE: return "wrapper MMCC handshake";
\tdefault: return "?";
\t}}
}}"""


def patch_venus_pwr_h(path: Path, check_only: bool) -> str:
    src = path.read_text(encoding="utf-8")
    if MARKER_PWR_H in src:
        check_c_balance(src, str(path))
        return "ALREADY_APPLIED"
    dst = replace_unique(src, PWR_H_ANCHOR, PWR_H_REPLACE, f"{path} (mode 4 power plan)")
    check_c_balance(dst, str(path))
    if not check_only:
        atomic_write(path, dst)
    return "WOULD_PATCH" if check_only else "PATCHED"


# ---- Patch 2: bsd/dev/vayu_venus.c ----------------------------------------------------------------

VENUS_C_GCC_ANCHOR = """static bool
gcc_video_rest_up(void)
{
\tfor (unsigned i = 1; i < sizeof(g_gcc) / sizeof(g_gcc[0]); i++) {
\t\tif (!gcc_branch_up(&g_gcc[i])) {
\t\t\treturn false;
\t\t}
\t}
\treturn true;
}

static void
gcc_video_down(void)
{
\tfor (int i = (int)(sizeof(g_gcc) / sizeof(g_gcc[0])) - 1; i >= 0; i--) {
\t\tstruct venus_gcc_branch *b = &g_gcc[i];
\t\tuint32_t value;

\t\tif (!*b->ours) {
\t\t\tcontinue;
\t\t}
\t\tvalue = rd(gcc_va + b->cbcr);
\t\twr(gcc_va + b->cbcr, value & ~1u);
\t\tif (!b->delay) {
\t\t\t(void)wait_bits(gcc_va, b->cbcr, 1u << 31, true, 500, &value);
\t\t} else {
\t\t\tdelay(10);
\t\t\tvalue = rd(gcc_va + b->cbcr);
\t\t}
\t\tsay("vayu-venus: 1: %s off (cbcr %#x = %#x)\\n", b->name, b->cbcr, value);
\t\t*b->ours = false;
\t}
}"""

VENUS_C_GCC_REPLACE = f"""{MARKER_VENUS_C_GCC}
static void
gcc_branch_down(struct venus_gcc_branch *b)
{{
\tuint32_t value;

\tif (!*b->ours) {{
\t\treturn;
\t}}
\tvalue = rd(gcc_va + b->cbcr);
\twr(gcc_va + b->cbcr, value & ~1u);
\tif (!b->delay) {{
\t\t(void)wait_bits(gcc_va, b->cbcr, 1u << 31, true, 500, &value);
\t}} else {{
\t\tdelay(10);
\t\tvalue = rd(gcc_va + b->cbcr);
\t}}
\tsay("vayu-venus: 1: %s off (cbcr %#x = %#x)\\n", b->name, b->cbcr, value);
\t*b->ours = false;
}}

static bool
gcc_video_rest_up(void)
{{
\tfor (unsigned i = 1; i < sizeof(g_gcc) / sizeof(g_gcc[0]); i++) {{
\t\tif (g_gcc[i].cbcr == 0xb024 && (g_gdsc_mask & 2u) == 0) {{
\t\t\tsay("vayu-venus: 1: %s: not asked for (vayu_venus_gdsc %#x), left as found\\n",
\t\t\t    g_gcc[i].name, g_gdsc_mask);
\t\t\tcontinue;
\t\t}}
\t\tif (g_gcc[i].cbcr == 0xb028 && (g_gdsc_mask & 4u) == 0) {{
\t\t\tsay("vayu-venus: 1: %s: not asked for (vayu_venus_gdsc %#x), left as found\\n",
\t\t\t    g_gcc[i].name, g_gdsc_mask);
\t\t\tcontinue;
\t\t}}
\t\tif (!gcc_branch_up(&g_gcc[i])) {{
\t\t\treturn false;
\t\t}}
\t}}
\treturn true;
}}

static void
gcc_video_down(void)
{{
\tfor (int i = (int)(sizeof(g_gcc) / sizeof(g_gcc[0])) - 1; i >= 0; i--) {{
\t\tgcc_branch_down(&g_gcc[i]);
\t}}
}}"""

VENUS_C_GDSC_ANCHOR = """static bool
gdsc_up(struct venus_gdsc *g)
{
\tuint32_t value;
\tunsigned index = (unsigned)(g - g_gdsc);
\tint mmcc = vayu_venus_mmcc_control(g_pwr);
\tbool acked = false, turned_on = false;

\tif ((g_gdsc_mask & g->mask) == 0) {
\t\tsay("vayu-venus: 1: %s GDSC: not asked for (vayu_venus_gdsc %#x), left as found (%#x)\\n",
\t\t    g->name, g_gdsc_mask, rd(videoc_va + g->offset));
\t\treturn true;
\t}
\tvalue = rd(videoc_va + g->offset);
\tif ((value & (1u << 31)) != 0) {
\t\tsay("vayu-venus: 1: %s GDSC: on already (%#x), left on\\n", g->name, value);
\t} else {
\t\tg_gdsc_ours[index] = true;
\t\tturned_on = true;
\t\tif (g->hw_trigger) {
\t\t\tgdsc_hw_record(g, index);
\t\t}
\t\t/* SW_COLLAPSE cleared, and SW_OVERRIDE (bit 2) too: the hardware state machine sequences. */
\t\tvalue = rd(videoc_va + g->offset);
\t\twr(videoc_va + g->offset, value & ~(1u | 1u << 2));
\t\tif (!wait_bits(videoc_va, g->offset, 1u << 31, true, 5000, &value)) {
\t\t\tsay("vayu-venus: 1: FAILED: %s GDSC did not come on (%#x)\\n", g->name, value);
\t\t\treturn false;
\t\t}
\t\tsay("vayu-venus: 1: %s GDSC on (%#x)\\n", g->name, value);
\t\t/*
\t\t * The k25 order handed the domain back to the hardware trigger here.  With the MMCC
\t\t * handshake asked for (vayu_venus_pwr 1/3), the trigger is set only after the
\t\t * handshake acknowledged: a hardware-triggered domain whose MMCC has not asked for
\t\t * power is collapsed by the trigger again.
\t\t */
\t\tif (g->hw_trigger && mmcc < 0) {
\t\t\twr(videoc_va + g->offset, rd(videoc_va + g->offset) | (1u << 1));
\t\t\tdelay(1);
\t\t\tsay("vayu-venus: 1: %s GDSC hardware trigger on (gdscr %#x)\\n", g->name,
\t\t\t    rd(videoc_va + g->offset));
\t\t}
\t}
\tif (g->ctrl != 0) {
\t\tg_wrapper_old[index] = rd(venus_va + WRAPPER_BASE + g->ctrl);
\t\tg_wrapper_ours[index] = true;
\t\tsay("vayu-venus: 1: %s MMCC: status %#x, control %#x before; writing %d%s\\n", g->name,
\t\t    rd(venus_va + WRAPPER_BASE + g->status), g_wrapper_old[index],
\t\t    mmcc < 0 ? 0 : mmcc, mmcc < 0 ? " (the k25 handshake, a missing ack is fatal)" : "");
\t\twr(venus_va + WRAPPER_BASE + g->ctrl, mmcc < 0 ? 0 : (uint32_t)mmcc);
\t\tacked = wait_bits(venus_va + WRAPPER_BASE, g->status, 1u << 1, true,
\t\t    mmcc < 0 ? 1000 : 2000, &value);
\t\tif (!acked) {
\t\t\tif (mmcc < 0) {
\t\t\t\tsay("vayu-venus: 1: FAILED: %s MMCC handshake did not acknowledge (status %#x)\\n",
\t\t\t\t    g->name, value);
\t\t\t\treturn false;
\t\t\t}
\t\t\t/*
\t\t\t * The tolerant modes go on: PWR_ON is what the ARM9 and its AXI port need, and a
\t\t\t * wrong polarity guess must not hide the rest of the bring-up (VIDC_CTRL_INIT,
\t\t\t * SYS_INIT).  The domain is left under software control, never to the trigger.
\t\t\t */
\t\t\tsay("vayu-venus: 1: %s MMCC handshake: control %d, status %#x after 2 ms: NO ACK; "
\t\t\t    "the domain stays under software control (gdscr %#x)\\n", g->name,
\t\t\t    mmcc < 0 ? 0 : mmcc, value, rd(videoc_va + g->offset));
\t\t} else {
\t\t\tsay("vayu-venus: 1: %s MMCC handshake: control %#x -> %d, status %#x (acknowledged)\\n",
\t\t\t    g->name, g_wrapper_old[index], mmcc < 0 ? 0 : mmcc, value);
\t\t}
\t}
\tif (g->hw_trigger && mmcc >= 0 && acked && turned_on) {
\t\twr(videoc_va + g->offset, rd(videoc_va + g->offset) | (1u << 1));
\t\tdelay(1);
\t\tsay("vayu-venus: 1: %s GDSC hardware trigger on after the handshake (gdscr %#x)\\n", g->name,
\t\t    rd(videoc_va + g->offset));
\t}
\treturn true;
}

static void
gdsc_down(struct venus_gdsc *g)
{
\tuint32_t value;
\tunsigned index = (unsigned)(g - g_gdsc);

\tif (g_wrapper_ours[index] && g->ctrl != 0) {
\t\twr(venus_va + WRAPPER_BASE + g->ctrl, g_wrapper_old[index]);
\t\t(void)wait_bits(venus_va + WRAPPER_BASE, g->status, 1u << 1,
\t\t    g_wrapper_old[index] == 0, 1000, &value);
\t\tg_wrapper_ours[index] = false;
\t\tsay("vayu-venus: 1: %s MMCC handshake put back to %#x (status %#x)\\n",
\t\t    g->name, g_wrapper_old[index], value);
\t}"""

VENUS_C_GDSC_REPLACE = f"""{MARKER_VENUS_C_GDSC}
static bool
gdsc_mmcc_handshake(struct venus_gdsc *g)
{{
\tuint32_t value;
\tunsigned index = (unsigned)(g - g_gdsc);
\tint mmcc = vayu_venus_mmcc_control(g_pwr);
\tbool acked = false;

\tif ((g_gdsc_mask & g->mask) == 0 || g->ctrl == 0) {{
\t\treturn true;
\t}}
\tg_wrapper_old[index] = rd(venus_va + WRAPPER_BASE + g->ctrl);
\tg_wrapper_ours[index] = true;
\tsay("vayu-venus: 1: %s MMCC: status %#x, control %#x before; writing %d%s\\n", g->name,
\t    rd(venus_va + WRAPPER_BASE + g->status), g_wrapper_old[index],
\t    mmcc < 0 ? 0 : mmcc, mmcc < 0 ? " (the k25 handshake, a missing ack is fatal)" : "");
\twr(venus_va + WRAPPER_BASE + g->ctrl, mmcc < 0 ? 0 : (uint32_t)mmcc);
\tacked = wait_bits(venus_va + WRAPPER_BASE, g->status, 1u << 1, true,
\t    mmcc < 0 ? 1000 : 2000, &value);
\tif (!acked) {{
\t\tif (mmcc < 0) {{
\t\t\tsay("vayu-venus: 1: FAILED: %s MMCC handshake did not acknowledge (status %#x)\\n",
\t\t\t    g->name, value);
\t\t\treturn false;
\t\t}}
\t\t/*
\t\t * The tolerant modes go on: PWR_ON is what the ARM9 and its AXI port need, and a
\t\t * missing ack must not hide the rest of the bring-up (VIDC_CTRL_INIT, SYS_INIT).
\t\t * The domain stays under software control, never handed to HW_CONTROL (bit 1).
\t\t */
\t\tsay("vayu-venus: 1: %s MMCC handshake: control %d, status %#x after 2 ms: NO ACK; "
\t\t    "the domain stays under software control (gdscr %#x)\\n", g->name,
\t\t    mmcc < 0 ? 0 : mmcc, value, rd(videoc_va + g->offset));
\t\treturn true;
\t}}
\tsay("vayu-venus: 1: %s MMCC handshake: control %#x -> %d, status %#x (acknowledged)\\n",
\t    g->name, g_wrapper_old[index], mmcc < 0 ? 0 : mmcc, value);
\tif (g->hw_trigger && mmcc >= 0 && g_gdsc_ours[index]) {{
\t\twr(videoc_va + g->offset, rd(videoc_va + g->offset) | (1u << 1));
\t\tdelay(1);
\t\tsay("vayu-venus: 1: %s GDSC hardware trigger on after the handshake (gdscr %#x)\\n", g->name,
\t\t    rd(videoc_va + g->offset));
\t}}
\treturn true;
}}

static void
gdsc_mmcc_down(struct venus_gdsc *g)
{{
\tuint32_t value;
\tunsigned index = (unsigned)(g - g_gdsc);

\tif (g_wrapper_ours[index] && g->ctrl != 0) {{
\t\twr(venus_va + WRAPPER_BASE + g->ctrl, g_wrapper_old[index]);
\t\t(void)wait_bits(venus_va + WRAPPER_BASE, g->status, 1u << 1,
\t\t    g_wrapper_old[index] == 0, 1000, &value);
\t\tg_wrapper_ours[index] = false;
\t\tsay("vayu-venus: 1: %s MMCC handshake put back to %#x (status %#x)\\n",
\t\t    g->name, g_wrapper_old[index], value);
\t}}
}}

static bool
gdsc_up(struct venus_gdsc *g)
{{
\tuint32_t value;
\tunsigned index = (unsigned)(g - g_gdsc);
\tint mmcc = vayu_venus_mmcc_control(g_pwr);

\tif ((g_gdsc_mask & g->mask) == 0) {{
\t\tsay("vayu-venus: 1: %s GDSC: not asked for (vayu_venus_gdsc %#x), left as found (%#x)\\n",
\t\t    g->name, g_gdsc_mask, rd(videoc_va + g->offset));
\t\treturn true;
\t}}
\tvalue = rd(videoc_va + g->offset);
\tif ((value & (1u << 31)) != 0) {{
\t\tsay("vayu-venus: 1: %s GDSC: on already (%#x), left on\\n", g->name, value);
\t}} else {{
\t\tg_gdsc_ours[index] = true;
\t\tif (g->hw_trigger) {{
\t\t\tgdsc_hw_record(g, index);
\t\t}}
\t\t/* SW_COLLAPSE cleared, and SW_OVERRIDE (bit 2) too: the hardware state machine sequences. */
\t\tvalue = rd(videoc_va + g->offset);
\t\twr(videoc_va + g->offset, value & ~(1u | 1u << 2));
\t\tif (!wait_bits(videoc_va, g->offset, 1u << 31, true, 5000, &value)) {{
\t\t\tsay("vayu-venus: 1: FAILED: %s GDSC did not come on (%#x)\\n", g->name, value);
\t\t\treturn false;
\t\t}}
\t\tsay("vayu-venus: 1: %s GDSC on (%#x)\\n", g->name, value);
\t\t/*
\t\t * The k25 order handed the domain back to the hardware trigger here.  With tolerant
\t\t * modes (1..4), HW_CONTROL is only set after MMCC acknowledges (and in mode 4,
\t\t * MMCC itself is deferred until after core + AXI clocks are running).
\t\t */
\t\tif (g->hw_trigger && mmcc < 0) {{
\t\t\twr(videoc_va + g->offset, rd(videoc_va + g->offset) | (1u << 1));
\t\t\tdelay(1);
\t\t\tsay("vayu-venus: 1: %s GDSC hardware trigger on (gdscr %#x)\\n", g->name,
\t\t\t    rd(videoc_va + g->offset));
\t\t}}
\t}}
\tif (g->ctrl != 0 && vayu_venus_mmcc_deferred(g_pwr)) {{
\t\tsay("vayu-venus: 1: %s MMCC handshake and HW_CONTROL deferred until after core+AXI clocks\\n",
\t\t    g->name);
\t\treturn true;
\t}}
\treturn gdsc_mmcc_handshake(g);
}}

static void
gdsc_down(struct venus_gdsc *g)
{{
\tuint32_t value;
\tunsigned index = (unsigned)(g - g_gdsc);

\tgdsc_mmcc_down(g);"""

VENUS_C_PLAN_ANCHOR = """/* The four block resets, then the firmware's line masked and its leftovers acknowledged. */
static void
venus_resets(void)
{
\tvenus_reset_pulse(gcc_va, "gcc video_axic", 0xb02c);
\tvenus_reset_pulse(videoc_va, "video_cc mvsc_core", 0x850);
\tvenus_reset_pulse(gcc_va, "gcc video_axi0", 0xb024);
\tvenus_reset_pulse(gcc_va, "gcc video_axi1", 0xb028);
\twr(venus_va + WRAPPER_BASE + WRAPPER_INTR_MASK, 0);
\twr(venus_va + CPU_CS_BASE + CPU_CS_A2HSOFTINTCLR, 1);
\twr(venus_va + WRAPPER_BASE + WRAPPER_INTR_CLEAR, VENUS_INTR_ALL);
}

/* One step of vayu_venus_power_plan().  False stops the power-up; the teardown runs in reverse. */
static bool
venus_power_step(uint32_t step)
{
\tswitch (step) {
\tcase VAYU_VENUS_POWER_RAILS:
\t\treturn rails_up();
\tcase VAYU_VENUS_POWER_BCM:
\t\treturn bcm_up();
\tcase VAYU_VENUS_POWER_GCC_AHB:
\t\treturn gcc_video_ahb_up();
\tcase VAYU_VENUS_POWER_GCC_REST:
\t\treturn gcc_video_rest_up();
\tcase VAYU_VENUS_POWER_CC_XO:
\t\treturn cc_branch_up(&g_cc[0]);
\tcase VAYU_VENUS_POWER_PLL0:
\t\treturn pll0_up();
\tcase VAYU_VENUS_POWER_IRIS_RCG:
\t\treturn iris_rcg_up();
\tcase VAYU_VENUS_POWER_IRIS_AHB:
\t\treturn cc_branch_up(&g_cc[1]);
\tcase VAYU_VENUS_POWER_MVSC_CORE:
\t\treturn cc_branch_up(&g_cc[2]);
\tcase VAYU_VENUS_POWER_MVS0_CORE:
\t\tif ((g_gdsc_mask & 2u) == 0) {
\t\t\tsay("vayu-venus: 1: video_cc_mvs0_core: not asked for (vayu_venus_gdsc %#x), left as found\\n",
\t\t\t    g_gdsc_mask);
\t\t\treturn true;
\t\t}
\t\treturn cc_branch_up(&g_cc[3]);
\tcase VAYU_VENUS_POWER_MVS1_CORE:
\t\tif ((g_gdsc_mask & 4u) == 0) {
\t\t\tsay("vayu-venus: 1: video_cc_mvs1_core: not asked for (vayu_venus_gdsc %#x), left as found\\n",
\t\t\t    g_gdsc_mask);
\t\t\treturn true;
\t\t}
\t\treturn cc_branch_up(&g_cc[4]);
\tcase VAYU_VENUS_POWER_GDSC_MVSC:
\t\treturn gdsc_up(&g_gdsc[0]);
\tcase VAYU_VENUS_POWER_GDSC_MVS0:
\t\treturn gdsc_up(&g_gdsc[1]);
\tcase VAYU_VENUS_POWER_GDSC_MVS1:
\t\treturn gdsc_up(&g_gdsc[2]);
\tcase VAYU_VENUS_POWER_RESETS:
\t\tvenus_resets();
\t\treturn true;
\tdefault:
\t\tsay("vayu-venus: 1: FAILED: power step %u is not one of the plan's\\n", step);
\t\treturn false;
\t}
}

static bool
venus_power_up(void)
{
\tuint8_t plan[VAYU_VENUS_POWER_STEPS];
\tunsigned steps;

\tif (!blocks_map()) {
\t\treturn false;
\t}
\tg_power_started = true;
\tsteps = vayu_venus_power_plan(g_pwr, plan, sizeof(plan));
\tif (steps == 0) {
\t\tsay("vayu-venus: 1: FAILED: no power plan for vayu_venus_pwr=%u\\n", g_pwr);
\t\treturn false;
\t}
\tsay("vayu-venus: 1: power-up plan %u (%s, MMCC control %d): %u steps\\n", g_pwr,
\t    vayu_venus_clocks_first(g_pwr) ? "clocks first" : "the k25 order",
\t    vayu_venus_mmcc_control(g_pwr), steps);
\tfor (unsigned i = 0; i < steps; i++) {
\t\tsay("vayu-venus: 1: power step %u/%u: %s\\n", i + 1, steps,
\t\t    vayu_venus_power_step_name(plan[i]));
\t\tif (!venus_power_step(plan[i])) {
\t\t\tsay("vayu-venus: 1: FAILED: power step %u/%u (%s); the teardown runs in reverse\\n",
\t\t\t    i + 1, steps, vayu_venus_power_step_name(plan[i]));
\t\t\tvenus_regs_dump("the failed step");
\t\t\treturn false;
\t\t}
\t}
\tg_power_up = true;
\tif (g_regs) {
\t\tvenus_regs_dump("after power-up");
\t}
\tsay("vayu-venus: 1: powered: rails, BCM%s, GCC, GDSCs %#x, PLL0 %s, iris RCG, branches, %u-step "
\t    "plan %u; the firmware's interrupt is masked\\n", g_bcm_voted ? " (video NoC/DDR)" : "", g_gdsc_mask,
\t    g_xo ? "skipped" : "at 2 x the iris rate", steps, g_pwr);
\treturn true;
}

static void
venus_power_down(void)
{
\tfor (int i = (int)(sizeof(g_cc) / sizeof(g_cc[0])) - 1; i >= 0; i--) {
\t\tcc_branch_down(&g_cc[i]);
\t}
\tiris_rcg_down();
\tpll0_down();
\tfor (int i = (int)(sizeof(g_gdsc) / sizeof(g_gdsc[0])) - 1; i >= 0; i--) {
\t\tgdsc_down(&g_gdsc[i]);
\t}
\tgcc_video_down();
\tbcm_down();                             /* last: nothing above may touch DDR after this */"""

VENUS_C_PLAN_REPLACE = f"""{MARKER_VENUS_C_PLAN}
/* The active block resets (gated on g_gdsc_mask), then the firmware's line masked and acked. */
static void
venus_resets(void)
{{
\tvenus_reset_pulse(gcc_va, "gcc video_axic", 0xb02c);
\tvenus_reset_pulse(videoc_va, "video_cc mvsc_core", 0x850);
\tif ((g_gdsc_mask & 2u) != 0) {{
\t\tvenus_reset_pulse(gcc_va, "gcc video_axi0", 0xb024);
\t}} else {{
\t\tsay("vayu-venus: 1: reset gcc video_axi0 (0xb024): skipped (vayu_venus_gdsc %#x)\\n",
\t\t    g_gdsc_mask);
\t}}
\tif ((g_gdsc_mask & 4u) != 0) {{
\t\tvenus_reset_pulse(gcc_va, "gcc video_axi1", 0xb028);
\t}} else {{
\t\tsay("vayu-venus: 1: reset gcc video_axi1 (0xb028): skipped (vayu_venus_gdsc %#x)\\n",
\t\t    g_gdsc_mask);
\t}}
\twr(venus_va + WRAPPER_BASE + WRAPPER_INTR_MASK, 0);
\twr(venus_va + CPU_CS_BASE + CPU_CS_A2HSOFTINTCLR, 1);
\twr(venus_va + WRAPPER_BASE + WRAPPER_INTR_CLEAR, VENUS_INTR_ALL);
}}

/* One step of vayu_venus_power_plan().  False stops the power-up; the teardown runs in reverse. */
static bool
venus_power_step(uint32_t step)
{{
\tswitch (step) {{
\tcase VAYU_VENUS_POWER_RAILS:
\t\treturn rails_up();
\tcase VAYU_VENUS_POWER_BCM:
\t\treturn bcm_up();
\tcase VAYU_VENUS_POWER_GCC_AHB:
\t\treturn gcc_video_ahb_up();
\tcase VAYU_VENUS_POWER_GCC_REST:
\t\treturn gcc_video_rest_up();
\tcase VAYU_VENUS_POWER_GCC_XO:
\t\treturn gcc_branch_up(&g_gcc[1]);
\tcase VAYU_VENUS_POWER_GCC_AXIC:
\t\treturn gcc_branch_up(&g_gcc[2]);
\tcase VAYU_VENUS_POWER_GCC_AXI0:
\t\tif ((g_gdsc_mask & 2u) == 0) {{
\t\t\tsay("vayu-venus: 1: gcc video_axi0: not asked for (vayu_venus_gdsc %#x), left as found\\n",
\t\t\t    g_gdsc_mask);
\t\t\treturn true;
\t\t}}
\t\treturn gcc_branch_up(&g_gcc[3]);
\tcase VAYU_VENUS_POWER_GCC_AXI1:
\t\tif ((g_gdsc_mask & 4u) == 0) {{
\t\t\tsay("vayu-venus: 1: gcc video_axi1: not asked for (vayu_venus_gdsc %#x), left as found\\n",
\t\t\t    g_gdsc_mask);
\t\t\treturn true;
\t\t}}
\t\treturn gcc_branch_up(&g_gcc[4]);
\tcase VAYU_VENUS_POWER_CC_XO:
\t\treturn cc_branch_up(&g_cc[0]);
\tcase VAYU_VENUS_POWER_PLL0:
\t\treturn pll0_up();
\tcase VAYU_VENUS_POWER_IRIS_RCG:
\t\treturn iris_rcg_up();
\tcase VAYU_VENUS_POWER_IRIS_AHB:
\t\treturn cc_branch_up(&g_cc[1]);
\tcase VAYU_VENUS_POWER_MVSC_CORE:
\t\treturn cc_branch_up(&g_cc[2]);
\tcase VAYU_VENUS_POWER_MVS0_CORE:
\t\tif ((g_gdsc_mask & 2u) == 0) {{
\t\t\tsay("vayu-venus: 1: video_cc_mvs0_core: not asked for (vayu_venus_gdsc %#x), left as found\\n",
\t\t\t    g_gdsc_mask);
\t\t\treturn true;
\t\t}}
\t\treturn cc_branch_up(&g_cc[3]);
\tcase VAYU_VENUS_POWER_MVS1_CORE:
\t\tif ((g_gdsc_mask & 4u) == 0) {{
\t\t\tsay("vayu-venus: 1: video_cc_mvs1_core: not asked for (vayu_venus_gdsc %#x), left as found\\n",
\t\t\t    g_gdsc_mask);
\t\t\treturn true;
\t\t}}
\t\treturn cc_branch_up(&g_cc[4]);
\tcase VAYU_VENUS_POWER_GDSC_MVSC:
\t\treturn gdsc_up(&g_gdsc[0]);
\tcase VAYU_VENUS_POWER_GDSC_MVS0:
\t\treturn gdsc_up(&g_gdsc[1]);
\tcase VAYU_VENUS_POWER_GDSC_MVS1:
\t\treturn gdsc_up(&g_gdsc[2]);
\tcase VAYU_VENUS_POWER_MMCC_HANDSHAKE:
\t\tif (!gdsc_mmcc_handshake(&g_gdsc[1])) {{
\t\t\treturn false;
\t\t}}
\t\treturn gdsc_mmcc_handshake(&g_gdsc[2]);
\tcase VAYU_VENUS_POWER_RESETS:
\t\tvenus_resets();
\t\treturn true;
\tdefault:
\t\tsay("vayu-venus: 1: FAILED: power step %u is not one of the plan's\\n", step);
\t\treturn false;
\t}}
}}

static bool
venus_power_up(void)
{{
\tuint8_t plan[VAYU_VENUS_POWER_STEPS];
\tunsigned steps;

\tif (!blocks_map()) {{
\t\treturn false;
\t}}
\tg_power_started = true;
\tsteps = vayu_venus_power_plan(g_pwr, plan, sizeof(plan));
\tif (steps == 0) {{
\t\tsay("vayu-venus: 1: FAILED: no power plan for vayu_venus_pwr=%u\\n", g_pwr);
\t\treturn false;
\t}}
\tsay("vayu-venus: 1: power-up plan %u (%s, MMCC control %d): %u steps\\n", g_pwr,
\t    vayu_venus_power_mode_name(g_pwr), vayu_venus_mmcc_control(g_pwr), steps);
\tfor (unsigned i = 0; i < steps; i++) {{
\t\tsay("vayu-venus: 1: power step %u/%u: %s\\n", i + 1, steps,
\t\t    vayu_venus_power_step_name(plan[i]));
\t\tif (!venus_power_step(plan[i])) {{
\t\t\tsay("vayu-venus: 1: FAILED: power step %u/%u (%s); the teardown runs in reverse\\n",
\t\t\t    i + 1, steps, vayu_venus_power_step_name(plan[i]));
\t\t\tvenus_regs_dump("the failed step");
\t\t\treturn false;
\t\t}}
\t}}
\tg_power_up = true;
\tif (g_regs) {{
\t\tvenus_regs_dump("after power-up");
\t}}
\tsay("vayu-venus: 1: powered: rails, BCM%s, GCC, GDSCs %#x, PLL0 %s, iris RCG, branches, %u-step "
\t    "plan %u; the firmware's interrupt is masked\\n", g_bcm_voted ? " (video NoC/DDR)" : "", g_gdsc_mask,
\t    g_xo ? "skipped" : "at 2 x the iris rate", steps, g_pwr);
\treturn true;
}}

static void
venus_power_down(void)
{{
\tif (vayu_venus_mmcc_deferred(g_pwr)) {{
\t\t/* Exact reverse teardown of mode 4 (steps 11 -> 1): wrapper MMCC -> per-domain AXI/core/GDSC -> base clks -> BCM */
\t\tgdsc_mmcc_down(&g_gdsc[2]);
\t\tgdsc_mmcc_down(&g_gdsc[1]);
\t\tgcc_branch_down(&g_gcc[4]);     /* gcc video_axi1 */
\t\tcc_branch_down(&g_cc[4]);       /* video_cc_mvs1_core */
\t\tgdsc_down(&g_gdsc[2]);          /* GDSC mvs1 */
\t\tgcc_branch_down(&g_gcc[3]);     /* gcc video_axi0 */
\t\tcc_branch_down(&g_cc[3]);       /* video_cc_mvs0_core */
\t\tgdsc_down(&g_gdsc[1]);          /* GDSC mvs0 */
\t\tgcc_branch_down(&g_gcc[2]);     /* gcc video_axic */
\t\tcc_branch_down(&g_cc[2]);       /* video_cc_mvsc_core */
\t\tgdsc_down(&g_gdsc[0]);          /* GDSC mvsc */
\t\tcc_branch_down(&g_cc[1]);       /* video_cc_iris_ahb */
\t\tiris_rcg_down();
\t\tpll0_down();
\t\tgcc_branch_down(&g_gcc[1]);     /* gcc video_xo */
\t\tcc_branch_down(&g_cc[0]);       /* video_cc_xo */
\t\tgcc_branch_down(&g_gcc[0]);     /* gcc video_ahb */
\t}} else {{
\t\tfor (int i = (int)(sizeof(g_cc) / sizeof(g_cc[0])) - 1; i >= 0; i--) {{
\t\t\tcc_branch_down(&g_cc[i]);
\t\t}}
\t\tiris_rcg_down();
\t\tpll0_down();
\t\tfor (int i = (int)(sizeof(g_gdsc) / sizeof(g_gdsc[0])) - 1; i >= 0; i--) {{
\t\t\tgdsc_down(&g_gdsc[i]);
\t\t}}
\t\tgcc_video_down();
\t}}
\tbcm_down();                             /* last: nothing above may touch DDR after this */"""

VENUS_C_QUIESCE_ANCHOR = """\tif (videoc_va != 0) {
\t\tif (g_rcg_set) {
\t\t\twr(videoc_va + VIDEOC_IRIS_CFG, g_rcg_old);
\t\t\twr(videoc_va + VIDEOC_IRIS_CMD, rd(videoc_va + VIDEOC_IRIS_CMD) | VIDEOC_CMD_UPDATE);
\t\t\tg_rcg_set = false;
\t\t}
\t\tif (g_pll0_ours) {
\t\t\twr(videoc_va + VIDEOC_PLL0 + PLL_MODE,
\t\t\t    rd(videoc_va + VIDEOC_PLL0 + PLL_MODE) & ~PLL_OUTCTRL);
\t\t\twr(videoc_va + VIDEOC_PLL0 + PLL_USER_CTL,
\t\t\t    rd(videoc_va + VIDEOC_PLL0 + PLL_USER_CTL) & ~PLL_OUT_MASK);
\t\t\twr(videoc_va + VIDEOC_PLL0 + PLL_OPMODE, PLL_STANDBY);
\t\t\tg_pll0_ours = false;
\t\t}
\t\tfor (int i = (int)(sizeof(g_cc) / sizeof(g_cc[0])) - 1; i >= 0; i--) {
\t\t\tif (*g_cc[i].ours) {
\t\t\t\twr(videoc_va + g_cc[i].cbcr, rd(videoc_va + g_cc[i].cbcr) & ~1u);
\t\t\t\t*g_cc[i].ours = false;
\t\t\t}
\t\t}
\t\tfor (int i = (int)(sizeof(g_gdsc) / sizeof(g_gdsc[0])) - 1; i >= 0; i--) {
\t\t\tif (g_wrapper_ours[i] && g_gdsc[i].ctrl != 0) {
\t\t\t\twr(venus_va + WRAPPER_BASE + g_gdsc[i].ctrl, g_wrapper_old[i]);
\t\t\t\tg_wrapper_ours[i] = false;
\t\t\t}
\t\t\tif (g_gdsc_ours[i]) {
\t\t\t\tif (g_gdsc[i].hw_trigger) {
\t\t\t\t\t/* HW_CONTROL first, or the switch ignores SW_COLLAPSE (gdsc.c:222-241) */
\t\t\t\t\twr(videoc_va + g_gdsc[i].offset,
\t\t\t\t\t    rd(videoc_va + g_gdsc[i].offset) & ~(1u << 1));
\t\t\t\t}
\t\t\t\twr(videoc_va + g_gdsc[i].offset, rd(videoc_va + g_gdsc[i].offset) | 1u);
\t\t\t\tg_gdsc_ours[i] = false;
\t\t\t}
\t\t}
\t\tloader_log_line("vayu-venus: quiesce: PLL0, RCG, branches and GDSCs cut (no poll); the shared rails stay");
\t}
\tif (gcc_va != 0) {
\t\tfor (int i = (int)(sizeof(g_gcc) / sizeof(g_gcc[0])) - 1; i >= 0; i--) {
\t\t\tif (*g_gcc[i].ours) {
\t\t\t\twr(gcc_va + g_gcc[i].cbcr, rd(gcc_va + g_gcc[i].cbcr) & ~1u);
\t\t\t\t*g_gcc[i].ours = false;
\t\t\t}
\t\t}
\t}"""

VENUS_C_QUIESCE_REPLACE = f"""\t{MARKER_VENUS_C_QUIESCE}
\tif (venus_va != 0) {{
\t\tfor (int i = (int)(sizeof(g_gdsc) / sizeof(g_gdsc[0])) - 1; i >= 0; i--) {{
\t\t\tif (g_wrapper_ours[i] && g_gdsc[i].ctrl != 0) {{
\t\t\t\twr(venus_va + WRAPPER_BASE + g_gdsc[i].ctrl, g_wrapper_old[i]);
\t\t\t\tg_wrapper_ours[i] = false;
\t\t\t}}
\t\t}}
\t}}
\tif (vayu_venus_mmcc_deferred(g_pwr)) {{
\t\t/* Mode 4 panic/quiesce cut in reverse domain order (no poll, no sleep): AXI -> core -> GDSC */
\t\tfor (int dom = 2; dom >= 0; dom--) {{
\t\t\tint gcc_idx = dom == 2 ? 4 : (dom == 1 ? 3 : 2);
\t\t\tint cc_idx = dom == 2 ? 4 : (dom == 1 ? 3 : 2);

\t\t\tif (gcc_va != 0 && *g_gcc[gcc_idx].ours) {{
\t\t\t\twr(gcc_va + g_gcc[gcc_idx].cbcr, rd(gcc_va + g_gcc[gcc_idx].cbcr) & ~1u);
\t\t\t\t*g_gcc[gcc_idx].ours = false;
\t\t\t}}
\t\t\tif (videoc_va != 0 && *g_cc[cc_idx].ours) {{
\t\t\t\twr(videoc_va + g_cc[cc_idx].cbcr, rd(videoc_va + g_cc[cc_idx].cbcr) & ~1u);
\t\t\t\t*g_cc[cc_idx].ours = false;
\t\t\t}}
\t\t\tif (videoc_va != 0 && g_gdsc_ours[dom]) {{
\t\t\t\tif (g_gdsc[dom].hw_trigger) {{
\t\t\t\t\twr(videoc_va + g_gdsc[dom].offset,
\t\t\t\t\t    rd(videoc_va + g_gdsc[dom].offset) & ~(1u << 1));
\t\t\t\t}}
\t\t\t\twr(videoc_va + g_gdsc[dom].offset, rd(videoc_va + g_gdsc[dom].offset) | 1u);
\t\t\t\tg_gdsc_ours[dom] = false;
\t\t\t}}
\t\t}}
\t\tif (videoc_va != 0) {{
\t\t\tif (*g_cc[1].ours) {{
\t\t\t\twr(videoc_va + g_cc[1].cbcr, rd(videoc_va + g_cc[1].cbcr) & ~1u);
\t\t\t\t*g_cc[1].ours = false;
\t\t\t}}
\t\t\tif (g_rcg_set) {{
\t\t\t\twr(videoc_va + VIDEOC_IRIS_CFG, g_rcg_old);
\t\t\t\twr(videoc_va + VIDEOC_IRIS_CMD, rd(videoc_va + VIDEOC_IRIS_CMD) | VIDEOC_CMD_UPDATE);
\t\t\t\tg_rcg_set = false;
\t\t\t}}
\t\t\tif (g_pll0_ours) {{
\t\t\t\twr(videoc_va + VIDEOC_PLL0 + PLL_MODE,
\t\t\t\t    rd(videoc_va + VIDEOC_PLL0 + PLL_MODE) & ~PLL_OUTCTRL);
\t\t\t\twr(videoc_va + VIDEOC_PLL0 + PLL_USER_CTL,
\t\t\t\t    rd(videoc_va + VIDEOC_PLL0 + PLL_USER_CTL) & ~PLL_OUT_MASK);
\t\t\t\twr(videoc_va + VIDEOC_PLL0 + PLL_OPMODE, PLL_STANDBY);
\t\t\t\tg_pll0_ours = false;
\t\t\t}}
\t\t}}
\t\tif (gcc_va != 0 && *g_gcc[1].ours) {{
\t\t\twr(gcc_va + g_gcc[1].cbcr, rd(gcc_va + g_gcc[1].cbcr) & ~1u);
\t\t\t*g_gcc[1].ours = false;
\t\t}}
\t\tif (videoc_va != 0 && *g_cc[0].ours) {{
\t\t\twr(videoc_va + g_cc[0].cbcr, rd(videoc_va + g_cc[0].cbcr) & ~1u);
\t\t\t*g_cc[0].ours = false;
\t\t}}
\t\tif (gcc_va != 0 && *g_gcc[0].ours) {{
\t\t\twr(gcc_va + g_gcc[0].cbcr, rd(gcc_va + g_gcc[0].cbcr) & ~1u);
\t\t\t*g_gcc[0].ours = false;
\t\t}}
\t\tloader_log_line("vayu-venus: quiesce: mode 4 AXI, cores, GDSCs, PLL0, RCG, AHB cut (no poll); shared rails stay");
\t}} else {{
\t\tif (videoc_va != 0) {{
\t\t\tif (g_rcg_set) {{
\t\t\t\twr(videoc_va + VIDEOC_IRIS_CFG, g_rcg_old);
\t\t\t\twr(videoc_va + VIDEOC_IRIS_CMD, rd(videoc_va + VIDEOC_IRIS_CMD) | VIDEOC_CMD_UPDATE);
\t\t\t\tg_rcg_set = false;
\t\t\t}}
\t\t\tif (g_pll0_ours) {{
\t\t\t\twr(videoc_va + VIDEOC_PLL0 + PLL_MODE,
\t\t\t\t    rd(videoc_va + VIDEOC_PLL0 + PLL_MODE) & ~PLL_OUTCTRL);
\t\t\t\twr(videoc_va + VIDEOC_PLL0 + PLL_USER_CTL,
\t\t\t\t    rd(videoc_va + VIDEOC_PLL0 + PLL_USER_CTL) & ~PLL_OUT_MASK);
\t\t\t\twr(videoc_va + VIDEOC_PLL0 + PLL_OPMODE, PLL_STANDBY);
\t\t\t\tg_pll0_ours = false;
\t\t\t}}
\t\t\tfor (int i = (int)(sizeof(g_cc) / sizeof(g_cc[0])) - 1; i >= 0; i--) {{
\t\t\t\tif (*g_cc[i].ours) {{
\t\t\t\t\twr(videoc_va + g_cc[i].cbcr, rd(videoc_va + g_cc[i].cbcr) & ~1u);
\t\t\t\t\t*g_cc[i].ours = false;
\t\t\t\t}}
\t\t\t}}
\t\t\tfor (int i = (int)(sizeof(g_gdsc) / sizeof(g_gdsc[0])) - 1; i >= 0; i--) {{
\t\t\t\tif (g_gdsc_ours[i]) {{
\t\t\t\t\tif (g_gdsc[i].hw_trigger) {{
\t\t\t\t\t\t/* HW_CONTROL first, or the switch ignores SW_COLLAPSE (gdsc.c:222-241) */
\t\t\t\t\t\twr(videoc_va + g_gdsc[i].offset,
\t\t\t\t\t\t    rd(videoc_va + g_gdsc[i].offset) & ~(1u << 1));
\t\t\t\t\t}}
\t\t\t\t\twr(videoc_va + g_gdsc[i].offset, rd(videoc_va + g_gdsc[i].offset) | 1u);
\t\t\t\t\tg_gdsc_ours[i] = false;
\t\t\t\t}}
\t\t\t}}
\t\t\tloader_log_line("vayu-venus: quiesce: PLL0, RCG, branches and GDSCs cut (no poll); the shared rails stay");
\t\t}}
\t\tif (gcc_va != 0) {{
\t\t\tfor (int i = (int)(sizeof(g_gcc) / sizeof(g_gcc[0])) - 1; i >= 0; i--) {{
\t\t\t\tif (*g_gcc[i].ours) {{
\t\t\t\t\twr(gcc_va + g_gcc[i].cbcr, rd(gcc_va + g_gcc[i].cbcr) & ~1u);
\t\t\t\t\t*g_gcc[i].ours = false;
\t\t\t\t}}
\t\t\t}}
\t\t}}
\t}}"""

VENUS_C_INIT_F41_ANCHOR = """\t/* F41_07_VENUS_VT_DEFAULTS */
\t{
\t\tbool have_pwr = PE_parse_boot_argn("vayu_venus_pwr", &g_pwr, sizeof(g_pwr));
\t\tif (!have_pwr && g_vt_mode != 0) {
\t\t\tg_pwr = VAYU_VENUS_POWER_CLOCKS_FIRST_1;
\t\t}
\t}
\tif (g_pwr >= VAYU_VENUS_POWER_MODES) {
\t\tsay("vayu-venus: vayu_venus_pwr=%u is not one of 0/1/2/3; 0 (the k25 order) is used\\n", g_pwr);
\t\tg_pwr = VAYU_VENUS_POWER_LEGACY;
\t}
\tPE_parse_boot_argn("vayu_venus_memprot", &g_memprot, sizeof(g_memprot));
\tif (g_memprot > 2) {
\t\tsay("vayu-venus: vayu_venus_memprot=%u is not 0/1/2; 0 (no call) is used\\n", g_memprot);
\t\tg_memprot = 0;
\t}
\tPE_parse_boot_argn("vayu_venus_regs", &g_regs, sizeof(g_regs));
\t{
\t\tbool have_voted = PE_parse_boot_argn("vayu_venus27_voted", &g_voted, sizeof(g_voted));
\t\tif (!have_voted && g_vt_mode != 0) {
\t\t\tg_voted = 1u;
\t\t}
\t}"""

VENUS_C_INIT_PRE_F41_ANCHOR = """\tPE_parse_boot_argn("vayu_venus_pwr", &g_pwr, sizeof(g_pwr));
\tif (g_pwr >= VAYU_VENUS_POWER_MODES) {
\t\tsay("vayu-venus: vayu_venus_pwr=%u is not one of 0/1/2/3; 0 (the k25 order) is used\\n", g_pwr);
\t\tg_pwr = VAYU_VENUS_POWER_LEGACY;
\t}
\tPE_parse_boot_argn("vayu_venus_memprot", &g_memprot, sizeof(g_memprot));
\tif (g_memprot > 2) {
\t\tsay("vayu-venus: vayu_venus_memprot=%u is not 0/1/2; 0 (no call) is used\\n", g_memprot);
\t\tg_memprot = 0;
\t}
\tPE_parse_boot_argn("vayu_venus_regs", &g_regs, sizeof(g_regs));
\tPE_parse_boot_argn("vayu_venus27_voted", &g_voted, sizeof(g_voted));"""

VENUS_C_INIT_F38_ANCHOR = """\tPE_parse_boot_argn("vayu_venus_pwr", &g_pwr, sizeof(g_pwr));
\tif (g_pwr >= VAYU_VENUS_POWER_MODES) {
\t\tsay("vayu-venus: vayu_venus_pwr=%u is not one of 0/1/2/3; 0 (the k25 order) is used\\n", g_pwr);
\t\tg_pwr = VAYU_VENUS_POWER_LEGACY;
\t}"""

VENUS_C_INIT_REPLACE = f"""\t{MARKER_VENUS_C_INIT}
\t{{
\t\tbool have_pwr = PE_parse_boot_argn("vayu_venus_pwr", &g_pwr, sizeof(g_pwr));
\t\tif (!have_pwr && g_vt_mode != 0) {{
\t\t\tg_pwr = VAYU_VENUS_POWER_GDSC_THEN_REST;
\t\t}}
\t}}
\tif (g_pwr >= VAYU_VENUS_POWER_MODES) {{
\t\tsay("vayu-venus: vayu_venus_pwr=%u is not one of 0..4; 0 (the k25 order) is used\\n", g_pwr);
\t\tg_pwr = VAYU_VENUS_POWER_LEGACY;
\t}}
\tPE_parse_boot_argn("vayu_venus_memprot", &g_memprot, sizeof(g_memprot));
\tif (g_memprot > 2) {{
\t\tsay("vayu-venus: vayu_venus_memprot=%u is not 0/1/2; 0 (no call) is used\\n", g_memprot);
\t\tg_memprot = 0;
\t}}
\tPE_parse_boot_argn("vayu_venus_regs", &g_regs, sizeof(g_regs));
\t{{
\t\tbool have_voted = PE_parse_boot_argn("vayu_venus27_voted", &g_voted, sizeof(g_voted));
\t\tif (!have_voted && (g_vt_mode != 0 || g_pwr == VAYU_VENUS_POWER_GDSC_THEN_REST)) {{
\t\t\tg_voted = 1u;
\t\t}}
\t}}"""

VENUS_C_INIT_F38_REPLACE = f"""\t{MARKER_VENUS_C_INIT}
\tPE_parse_boot_argn("vayu_venus_pwr", &g_pwr, sizeof(g_pwr));
\tif (g_pwr >= VAYU_VENUS_POWER_MODES) {{
\t\tsay("vayu-venus: vayu_venus_pwr=%u is not one of 0..4; 0 (the k25 order) is used\\n", g_pwr);
\t\tg_pwr = VAYU_VENUS_POWER_LEGACY;
\t}}"""


def verify_venus_pil_invariant(src: str, label: str) -> None:
    if ".pas_id = 9," not in src:
        raise RuntimeError(f"{label}: missing expected .pas_id = 9")
    if ".memory = 0x97600000, .memory_size = 0x500000," not in src:
        raise RuntimeError(f"{label}: pil_video_region MUST be 0x97600000 / 0x500000 (5 MiB)")
    if "0x96e00000" in src:
        raise RuntimeError(f"{label}: forbidden pil_video_region 0x96e00000 found!")


def patch_venus_c(path: Path, check_only: bool) -> str:
    src = path.read_text(encoding="utf-8")
    verify_venus_pil_invariant(src, str(path))

    all_markers = (
        MARKER_VENUS_C_GCC,
        MARKER_VENUS_C_GDSC,
        MARKER_VENUS_C_PLAN,
        MARKER_VENUS_C_QUIESCE,
        MARKER_VENUS_C_INIT,
    )
    present = [m for m in all_markers if m in src]
    if len(present) == len(all_markers):
        check_c_balance(src, str(path))
        return "ALREADY_APPLIED"
    if len(present) > 0:
        missing = [m for m in all_markers if m not in src]
        raise RuntimeError(f"{path}: partially patched; missing markers: {missing}")

    dst = src
    dst = replace_unique(dst, VENUS_C_GCC_ANCHOR, VENUS_C_GCC_REPLACE, f"{path} (gcc_video_rest_up)")
    dst = replace_unique(dst, VENUS_C_GDSC_ANCHOR, VENUS_C_GDSC_REPLACE, f"{path} (gdsc deferred MMCC)")
    dst = replace_unique(dst, VENUS_C_PLAN_ANCHOR, VENUS_C_PLAN_REPLACE, f"{path} (mode 4 plan+resets+teardown)")
    dst = replace_unique(dst, VENUS_C_QUIESCE_ANCHOR, VENUS_C_QUIESCE_REPLACE, f"{path} (mode 4 quiesce)")

    if VENUS_C_INIT_F41_ANCHOR in dst:
        dst = replace_unique(dst, VENUS_C_INIT_F41_ANCHOR, VENUS_C_INIT_REPLACE, f"{path} (f41 init defaults)")
    elif VENUS_C_INIT_PRE_F41_ANCHOR in dst:
        dst = replace_unique(dst, VENUS_C_INIT_PRE_F41_ANCHOR, VENUS_C_INIT_REPLACE, f"{path} (pre-f41 init defaults)")
    elif VENUS_C_INIT_F38_ANCHOR in dst:
        dst = replace_unique(dst, VENUS_C_INIT_F38_ANCHOR, VENUS_C_INIT_F38_REPLACE, f"{path} (f38 init defaults)")
    else:
        raise RuntimeError(f"{path}: cannot locate vayu_venus_pwr init anchor")

    verify_venus_pil_invariant(dst, str(path))
    check_c_balance(dst, str(path))
    if not check_only:
        atomic_write(path, dst)
    return "WOULD_PATCH" if check_only else "PATCHED"


# ---- Patch 3: bsd/dev/vayu_pas.c (conditional: only if root_file lacks /private/bootstrap/fw) -----

PAS_SINGLE_DIR_ANCHOR = """\tsnprintf(path, sizeof(path), "/fw/%s", name);
\tif (vnode_lookup(path, 0, &vnode, context) != 0) {
\t\treturn NULL;
\t}"""

PAS_MULTI_DIR_REPLACE = f"""\t{MARKER_PAS_C}
\t{{
\t\tstatic const char *const dirs[] = {{ "/fw", "/private/bootstrap/fw", "/redwood/fw" }};
\t\tfor (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {{
\t\t\tsnprintf(path, sizeof(path), "%s/%s", dirs[i], name);
\t\t\tif (vnode_lookup(path, 0, &vnode, context) == 0) {{
\t\t\t\tbreak;
\t\t\t}}
\t\t\tvnode = NULLVP;
\t\t}}
\t\tif (vnode == NULLVP) {{
\t\t\treturn NULL;
\t\t}}
\t}}"""


def patch_pas_c(path: Path, check_only: bool) -> str:
    src = path.read_text(encoding="utf-8")
    idx = src.find("\nroot_file(")
    if idx < 0:
        raise RuntimeError(f"{path}: cannot locate root_file()")
    end_idx = src.find("\n}\n", idx)
    if end_idx < 0:
        raise RuntimeError(f"{path}: cannot locate end of root_file()")
    body = src[idx : end_idx + 3]

    if all(d in body for d in ('"/fw"', '"/private/bootstrap/fw"', '"/redwood/fw"')):
        check_c_balance(src, str(path))
        return "ALREADY_OK" if MARKER_PAS_C not in body else "ALREADY_APPLIED"

    if PAS_SINGLE_DIR_ANCHOR not in body:
        raise RuntimeError(f"{path}: root_file() lacks /private/bootstrap/fw and anchor did not match")

    new_body = replace_unique(body, PAS_SINGLE_DIR_ANCHOR, PAS_MULTI_DIR_REPLACE, f"{path} (root_file dirs)")
    dst = src[:idx] + new_body + src[end_idx + 3 :]
    check_c_balance(dst, str(path))
    if not check_only:
        atomic_write(path, dst)
    return "WOULD_PATCH" if check_only else "PATCHED"


def run_self_test() -> int:
    repo = Path(__file__).resolve().parents[2]
    f38_dir = repo / "f38-work" / "ctx" / "i27_k"
    checks = 0

    with tempfile.TemporaryDirectory() as td:
        tdir = Path(td)

        # 1. Test real vayu_venus_pwr.h 2-pass idempotency
        pwr_h = tdir / "vayu_venus_pwr.h"
        shutil.copyfile(f38_dir / "vayu_venus_pwr.h", pwr_h)
        assert patch_venus_pwr_h(pwr_h, check_only=True) == "WOULD_PATCH"
        assert patch_venus_pwr_h(pwr_h, check_only=False) == "PATCHED"
        p1 = pwr_h.read_bytes()
        assert b"VAYU_VENUS_POWER_GDSC_THEN_REST" in p1
        assert b"VAYU_VENUS_POWER_MODES          5u" in p1
        assert b"VAYU_VENUS_POWER_MMCC_HANDSHAKE" in p1
        assert patch_venus_pwr_h(pwr_h, check_only=False) == "ALREADY_APPLIED"
        assert pwr_h.read_bytes() == p1
        checks += 3

        # 2. Test real f38 vayu_venus.c 2-pass idempotency
        vc_f38 = tdir / "vayu_venus_f38.c"
        shutil.copyfile(f38_dir / "vayu_venus.c", vc_f38)
        assert patch_venus_c(vc_f38, check_only=False) == "PATCHED"
        p1 = vc_f38.read_bytes()
        assert b"F42_06_VENUS_GCC_GATING" in p1
        assert b"F42_06_VENUS_DEFERRED_MMCC" in p1
        assert b"F42_06_VENUS_MODE4_EXEC" in p1
        assert patch_venus_c(vc_f38, check_only=False) == "ALREADY_APPLIED"
        assert vc_f38.read_bytes() == p1
        checks += 3

        # 3. Test post-f41 synthetic vayu_venus.c (exact f41 anchor on top of f38)
        vc_f41 = tdir / "vayu_venus_f41.c"
        src = (f38_dir / "vayu_venus.c").read_text(encoding="utf-8")
        f38_full_init = (
            '\tPE_parse_boot_argn("vayu_venus_pwr", &g_pwr, sizeof(g_pwr));\n'
            '\tif (g_pwr >= VAYU_VENUS_POWER_MODES) {\n'
            '\t\tsay("vayu-venus: vayu_venus_pwr=%u is not one of 0/1/2/3; 0 (the k25 order) is used\\n", g_pwr);\n'
            '\t\tg_pwr = VAYU_VENUS_POWER_LEGACY;\n'
            '\t}\n'
            '\tPE_parse_boot_argn("vayu_venus_memprot", &g_memprot, sizeof(g_memprot));\n'
            '\tif (g_memprot > 2) {\n'
            '\t\tsay("vayu-venus: vayu_venus_memprot=%u is not 0/1/2; 0 (no call) is used\\n", g_memprot);\n'
            '\t\tg_memprot = 0;\n'
            '\t}\n'
            '\tPE_parse_boot_argn("vayu_venus_regs", &g_regs, sizeof(g_regs));'
        )
        assert f38_full_init in src
        src = src.replace(f38_full_init, VENUS_C_INIT_F41_ANCHOR, 1)
        vc_f41.write_text(src, encoding="utf-8")
        assert patch_venus_c(vc_f41, check_only=False) == "PATCHED"
        p1 = vc_f41.read_bytes()
        assert b"g_pwr = VAYU_VENUS_POWER_GDSC_THEN_REST;" in p1
        assert b"VAYU_VENUS_POWER_CLOCKS_FIRST_1" not in p1
        assert patch_venus_c(vc_f41, check_only=False) == "ALREADY_APPLIED"
        assert vc_f41.read_bytes() == p1
        checks += 3

        # 4. Test real vayu_pas.c (already has /private/bootstrap/fw -> ALREADY_OK)
        pas_c = tdir / "vayu_pas.c"
        shutil.copyfile(f38_dir / "vayu_pas.c", pas_c)
        orig_pas = pas_c.read_bytes()
        assert patch_pas_c(pas_c, check_only=False) == "ALREADY_OK"
        assert pas_c.read_bytes() == orig_pas
        checks += 2

        # 5. Test older single-dir vayu_pas.c (patched to 3 dirs + 2-pass idempotent)
        pas_old = tdir / "vayu_pas_old.c"
        pas_old.write_text(
            "static const uint8_t *\n"
            "root_file(const struct vayu_rproc *rp, const char *name, uint64_t *size)\n"
            "{\n"
            "\tchar path[128];\n"
            "\tvnode_t vnode = NULLVP;\n"
            "\tsnprintf(path, sizeof(path), \"/fw/%s\", name);\n"
            "\tif (vnode_lookup(path, 0, &vnode, context) != 0) {\n"
            "\t\treturn NULL;\n"
            "\t}\n"
            "\treturn NULL;\n"
            "}\n",
            encoding="utf-8",
        )
        assert patch_pas_c(pas_old, check_only=False) == "PATCHED"
        p1 = pas_old.read_bytes()
        assert b'"/private/bootstrap/fw"' in p1
        assert b'"/redwood/fw"' in p1
        assert patch_pas_c(pas_old, check_only=False) == "ALREADY_APPLIED"
        assert pas_old.read_bytes() == p1
        checks += 2

    print(
        f"apply_f42_06_venus.py --self-test: ALL PASS ({checks}/{checks} checks, 0 failures)"
    )
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(
        description="F42-06 brace-checked, 2-pass idempotent patcher for iOS 27 SM8150 Venus"
    )
    ap.add_argument("--tree", type=Path, help="Path to vayu-shared XNU-12377 root")
    ap.add_argument("--venus-pwr-h", type=Path, help="Path to bsd/sys/vayu_venus_pwr.h")
    ap.add_argument("--venus-c", type=Path, help="Path to bsd/dev/vayu_venus.c")
    ap.add_argument("--pas-c", type=Path, help="Path to bsd/dev/vayu_pas.c (optional)")
    ap.add_argument("--check", action="store_true", help="Dry-run without modifying files")
    ap.add_argument("--self-test", action="store_true", help="Run 2-pass idempotency self-test")
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()

    pwr_h = args.venus_pwr_h or (args.tree / "bsd" / "sys" / "vayu_venus_pwr.h" if args.tree else None)
    venus_c = args.venus_c or (args.tree / "bsd" / "dev" / "vayu_venus.c" if args.tree else None)
    pas_c = args.pas_c or (args.tree / "bsd" / "dev" / "vayu_pas.c" if args.tree else None)

    if not any((pwr_h, venus_c, pas_c)):
        ap.print_help()
        return 2

    tag = "CHECK" if args.check else "APPLY"
    if pwr_h:
        print(f"[{tag}] {pwr_h}: {patch_venus_pwr_h(pwr_h, args.check)}")
    if venus_c:
        print(f"[{tag}] {venus_c}: {patch_venus_c(venus_c, args.check)}")
    if pas_c:
        print(f"[{tag}] {pas_c}: {patch_pas_c(pas_c, args.check)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
