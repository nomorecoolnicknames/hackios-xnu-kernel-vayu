# Track F42-06: iOS 27 SM8150 Venus Hardware Video Codec Bring-Up (Mode 4)

## Root Cause (Verified on `i27-f41b` + R42-01 Register Audit)

1. **Premature `gcc video_axi0` enable before GDSCs (`i27-f41b` failure):** With `vayu_venus_vt=1`, F41 auto-selected `g_pwr = VAYU_VENUS_POWER_CLOCKS_FIRST_1 (1)`, which called `gcc_video_rest_up()` at step 4/15 (`0x10b024 |= 1`) *before* `VIDEO_CC_MVSC_GDSC` (`0xab00814`) and `VIDEO_CC_MVS0_GDSC` (`0xab00874`) were powered at steps 12–14. On SM8150, `gcc video_axi0` remained stuck at `cbcr 0xb024 = 0x80004221` (`CLK_OFF=1`).
2. **Ungated `gcc video_axi0`/`gcc video_axi1` enable & reset:** `gcc_video_rest_up()` (`vayu_venus.c:586-594`) and `venus_resets()` (`vayu_venus.c:1141-1152`) enabled and reset-pulsed `0xb024` and `0xb028` unconditionally even when `g_gdsc_mask` (`0x3` for `vayu_venus_vt=1`) only powered `mvsc` (`1`) + `mvs0` (`2`) and left `mvs1` (`4`) collapsed.
3. **Teardown ordering hazard:** `venus_power_down()` disabled `video_cc_iris_ahb` / `iris_rcg` / `PLL0` and collapsed GDSCs *before* restoring wrapper MMCC (`0x94`/`0x114`) and disabling `gcc video_axi*`.

## Changes Implemented

### 1. New Power Plan Mode `4` (`VAYU_VENUS_POWER_GDSC_THEN_REST`, tolerant `mmcc = 1`)
- **`bsd/sys/vayu_venus_pwr.h`:**
  - Appended fine-grained steps after `VAYU_VENUS_POWER_RESETS` (`VAYU_VENUS_POWER_GCC_XO`, `GCC_AXIC`, `GCC_AXI0`, `GCC_AXI1`, `MMCC_HANDSHAKE`) without renumbering existing steps `1..15`.
  - Added `#define VAYU_VENUS_POWER_GDSC_THEN_REST 4u` and bumped `VAYU_VENUS_POWER_MODES` to `5u`. Modes `0..3` remain bit-for-bit unchanged.
  - `vayu_venus_mmcc_control(4)` returns `1` (tolerant); `vayu_venus_mmcc_deferred(4)` returns `1`.
  - Exact 12-stage (19 fine-grained step) forward sequence:
    1. `RAILS` (`mmcx.lvl`, `mx.lvl`)
    2. `BCM` (`MM3`, `SH0`, `MC0`, `ACV`)
    3. `GCC_AHB` (`0x10b004 |= 1`, delay)
    4. `CC_XO` (`0xab00984 |= 1`, wait bit 31=0) -> `GCC_XO` (`0x10b040 |= 1`, delay)
    5. `PLL0` (`0xab0042c`) -> `IRIS_RCG` (`0xab007f0/7f4`) -> `IRIS_AHB` (`0xab008f4 |= 1`, `g_voted=1`)
    6. `GDSC_MVSC` (`0xab00814 &= ~(1u | 1u<<2)`, wait bit 31 `PWR_ON=1`)
    7. `MVSC_CORE` (`0xab00850 |= 1`, wait bit 31=0) -> `GCC_AXIC` (`0x10b02c |= 1`, wait bit 31=0)
    8. `GDSC_MVS0` (`0xab00874`: clear bit 1 `HW_CONTROL`, clear bits 0 & 2, wait bit 31 `PWR_ON=1`; wrapper MMCC & `HW_CONTROL` deferred to stage 11)
    9. `MVS0_CORE` (`0xab00890 |= 1`, `g_voted=1`) -> `GCC_AXI0` (`0x10b024 |= 1`, wait bit 31=0) *(gated on `g_gdsc_mask & 2u`)*
    10. *(gated on `g_gdsc_mask & 4u`)* `GDSC_MVS1` (`0xab008b4`) -> `MVS1_CORE` (`0xab008d0`) -> `GCC_AXI1` (`0x10b028 |= 1`, wait bit 31=0)
    11. Deferred Wrapper MMCC handshake (`0xaa0e0094 <- 1`, poll `0xaa0e0090` bit 1; plus `0x114`/`0x110` if `mask & 4u`). On ACK, sets bit 1 `HW_CONTROL`; on NO ACK, logs and keeps domain SW-controlled (`HW_CONTROL=0`) without aborting bring-up.
    12. `RESETS` (bit 2 pulse on `0x10b02c`, `0xab00850`, `0x10b024` iff `mask & 2u`, `0x10b028` iff `mask & 4u`) + `WRAPPER_INTR_MASK <- 0` (keep polled!), `CPU_CS_A2HSOFTINTCLR <- 1`, `WRAPPER_INTR_CLEAR <- 0x1c`.

### 2. `bsd/dev/vayu_venus.c` Wiring & Teardown
- Gated `gcc video_axi0` (`0xb024`) on `(g_gdsc_mask & 2u)` and `gcc video_axi1` (`0xb028`) on `(g_gdsc_mask & 4u)` in both `gcc_video_rest_up()` and `venus_resets()`.
- Extracted `gdsc_mmcc_handshake()` / `gdsc_mmcc_down()` and `gcc_branch_down()`.
- Mode 4 `venus_power_down()` and `vayu_venus_quiesce()` tear down in exact reverse order: wrapper MMCC restore -> (`axi1 -> mvs1_core -> GDSC_MVS1`) -> (`axi0 -> mvs0_core -> GDSC_MVS0`) -> (`axic -> mvsc_core -> GDSC_MVSC`) -> `iris_ahb -> iris_rcg -> PLL0 -> gcc_xo -> cc_xo -> gcc_ahb -> BCM(MM3)`, leaving shared `mmcx.lvl`/`mx.lvl` and `SH0`/`MC0`/`ACV` untouched.
- `vayu_venus_init()`: when `vayu_venus_vt=1`, defaults to `g_pwr = VAYU_VENUS_POWER_GDSC_THEN_REST (4)` and `g_voted = 1` (overridable via `vayu_venus_pwr=N` and `vayu_venus27_voted=0`); zero impact when `vayu_venus_vt=0` and `vayu_venus27=0`.

### 3. Firmware Lookup & PIL Region Audit (`bsd/dev/vayu_pas.c` + `bsd/dev/vayu_venus.c`)
- Verified live `vayu-shared/bsd/dev/vayu_pas.c` (`root_file()` lines 2149-2169) and `f38-work/ctx/i27_k/vayu_pas.c` **already** search `{ "/fw", "/private/bootstrap/fw", "/redwood/fw" }` (and `image_file()` additionally falls back to `vayu_fw_part_file()`).
- Verified `vayu_venus.c` `venus_fw_probe()` probes all three paths and `struct vayu_rproc venus` keeps `.pas_id = 9`, `.memory = 0x97600000`, `.memory_size = 0x500000` (5 MiB; `0x96e00000` absent and asserted forbidden by `apply_f42_06_venus.py`).

## Deliverables

- [vayu_venus_f42_logic.h](file:///home/vlad/brawl2/f42-work/f42_06_i27_venus_hw/vayu_venus_f42_logic.h) — Pure C11 zero-float host-testable state machine for mode 4 forward/reverse plans, `g_gdsc_mask` gating, deferred tolerant MMCC handshake, boot-arg resolution, and PIL/FW checks.
- [apply_f42_06_venus.py](file:///home/vlad/brawl2/f42-work/f42_06_i27_venus_hw/apply_f42_06_venus.py) — Lexer-aware brace-checked, 2-pass idempotent patcher for `vayu-shared` (`--tree` or individual file flags, `--check`, `--self-test`).
- [test_f42_06_venus.c](file:///home/vlad/brawl2/f42-work/f42_06_i27_venus_hw/test_f42_06_venus.c) — C11 ASan+UBSan unit test suite (143 checks).

## Verification Results

1. **Patcher self-test:** `python3 apply_f42_06_venus.py --self-test` -> `ALL PASS (13/13 checks, 0 failures)`.
2. **2-pass idempotency on temp copies of live post-f41 `vayu-shared` (`vayu_venus_pwr.h`, `vayu_venus.c`, `vayu_pas.c`):**
   - Dry-run `--check`: `WOULD_PATCH` (`vayu_venus_pwr.h`, `vayu_venus.c`), `ALREADY_OK` (`vayu_pas.c`, untouched).
   - Pass 1: `PATCHED` (brace-balanced), `ALREADY_OK` (`vayu_pas.c`).
   - Pass 2: `ALREADY_APPLIED` / `ALREADY_OK`, `sha256sum -c` 100% byte-identical.
3. **Host C11 unit tests (`-std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined` on GCC 11.4 & Clang):**
   - `test_f42_06_venus`: **143 checks, 0 failures** (covers mode 4 steps 1..12 forward + 17-step reverse teardown, `i27-f41b` mode 1 failure reproduction, `mask=0x3` skipping `axi1`/`mvs1`, `mask=0x7` enabling `axi1`/`mvs1`, `mask=0x1` mvsc-only, MMCC ack vs no-ack SW fallback, legacy fatal MMCC, partial-failure rollback, boot-arg overrides, zero impact when `vayu_venus_vt=0`, and PIL `0x97600000` / 3 FW dirs).
   - Cross-compile parity check `#include`-ing the actual patched kernel `bsd/sys/vayu_venus_pwr.h` against `vayu_venus_f42_logic.h`: **100% MATCH** with `-Wall -Wextra -Werror`.

## How to Apply on `vayu-shared` (XNU-12377)

```bash
python3 /home/vlad/brawl2/f42-work/f42_06_i27_venus_hw/apply_f42_06_venus.py \
  --tree ~/hakios-build/vayu-shared
```

Boot-arg usage: `vayu_venus_vt=1` alone now selects mode `4` (`g_pwr=4`, `g_voted=1`, `g_gdsc_mask=0x3`); override with `vayu_venus_pwr=N` or `vayu_venus_gdsc=7` as needed.
