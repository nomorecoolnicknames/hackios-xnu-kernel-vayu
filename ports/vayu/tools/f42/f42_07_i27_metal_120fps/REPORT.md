# F42-07 Report — iOS 27 Adreno 640 Metal 115–120 FPS Turbo (`hm_gmem_draws=24` + 64B Linear `pitchalign` + LRZ `0x1f` + `ShaderL1Cache`)

**Target:** POCO X3 Pro (`vayu`, SM8150, Adreno 640 `0x06040001`, A6xx gen2), iOS 27 (`HakiosMetal.arm64e`, `pac_ret=0`)  
**Baseline:** Live `i27-f41` (with `vayu_metal_turbo=1` + `hm_gmem_draws=48` → `0.0` passes in GMEM) vs `i27-f41b` (turbo off → **85.6–107.6 FPS**, `140 µs`/frame, `240/240` on-time, still showing `25.30 ms` single-draw `1080x2400` sysmem passes and `surface copies on the processor: 3 taken from their surfaces in 56 ms`).  
**Safety Policy:** 100% opt-in behind `vayu_metal_turbo=1` / `HAKIOS_METAL_TURBO=1` (default `0` = stock `hm_gmem_draws=56`), `vayu_metal_rt_ubwc=0` strictly OFF, zero secrets, zero physical phone touches.

---

## Root-Cause Audit (Verified on Live `macbuild` F41-Patched `HakiosMetal` Tree)

1. **GMEM Eviction of 36-Draw Liquid Glass Passes (`HakiosMetalCA_f40.m:6916`, `hakios_turbo_logic.hpp:362`, `render.cpp:2948-2967, 3331-3343`):**
   - `f41-06` set `GmemAutotuner::kDefaultMinDraws = 48u` and `hm_gmem_draws() = 48` when `vayu_metal_turbo=1`.
   - At `openPass`, `peak < 48 / 2` (`< 24`) skipped dual-encoding, while iOS 27's **36-draw Liquid Glass UI passes** (`24 <= 36 < 48`) paid full **dual-encoding CPU cost** and were then evicted to SYSMEM at `closePass()` (`36 < 48` → `0.0` GMEM passes!).
   - **Fix (`VAYU_A640_GMEM_MIN_DRAWS_TURBO = 24u`):**
     - `1`-draw full-screen blits/copies hit `F41_06_RENDER_1DRAW_MINDRAWS` → immediate SYSMEM fast-path (zero dual-encode, zero binning).
     - `2..11`-draw simple passes (`peak < 24 / 2 = 12`) → immediate SYSMEM fast-path (zero dual-encode, zero binning).
     - `12..23`-draw passes dual-encode with clean hysteresis and settle to SYSMEM unless draw count grows `>= 24`.
     - **`24..36+`-draw Liquid Glass passes STAY in GMEM**!
2. **64-Byte Linear `pitchalign` / `FETCHSIZE` Audit (`texture.cpp:809, 1021-1030, 1081-1090`, `a6xx.hpp:1026-1037`, Mesa `fd6_layout.c:180-208`):**
   - On Adreno 640 (`A6XX_TEX_CONST_2_PITCHALIGN` bits `[3:0]` = `FETCHSIZE = log2(pitchalign / 64)`), `RB_MRT_PITCH` and `base_align` require **64-byte** row stride and offset alignment, and `TEX_CONST_2.PITCHALIGN` must satisfy `pitch % (64 << PITCHALIGN) == 0` with `0 <= PITCHALIGN <= min(ctz(pitch) - 6, log2(bpp), 15)`.
   - `texture.cpp::wrapSurface()` and `overBuffer()` duplicated ad-hoc `while` loops, and `sampledDescriptor()` fell back to `log2u(bpp)` whenever `pitchAlign_ == ~0u` without validating `pitch % (64 << pitchAlign) == 0`.
   - **Fix:** Unified `turbo::f42::computeLinearPitchAlign(rowBytes, bpp)` (`min(ctz(pitch) - 6, log2(bpp), 15)`) in `wrapSurface()` and `overBuffer()`, plus `turbo::f42::sanitizeDescriptorPitchAlign()` on **linear** (`!ubwc_ && !info_->depth`) descriptors in `sampledDescriptor()` (preserving tiled UBWC & `X32_Stencil8` `pitchAlign=1` untouched!).
   - **CPU Surface-Copy Root Cause (`56 ms` in `i27_f41b_run3.log`):**
     - Audited all callers of `hm_fps_shadow()` in `HakiosMetalCA_f40.m`:
       1. Single-plane `IOSurface`s whose `bytesPerRow % 64 != 0` (e.g., tight `1080 * 4 = 4320 B`, or App Library `4512 B`) cannot be imported directly into A640's 64-byte-granule `RB_MRT_PITCH`/`TEX_CONST_2` and fall back to `hakiosShadow:` (`HakiosMetalCA_f40.m:4769`). Padding `1080x2400` BGRA8 to `4352 B` (`alignUp(4320, 64)`, `ctz=8, pitchAlign=2`) or `2400x1080` BGRA8 at `9600 B` (`ctz=7, pitchAlign=1`) enables zero-copy GPU import AND satisfies GMEM 16x4 granule pitch (`alignUp(W, 16) * bpp`).
       2. 2-plane `'420f'`/`'420v'` format `500`/`540` photos/wallpapers (`1105x1160`) hit `hakiosShadowYCbCr:` (`HakiosMetalCA_f40.m:4691`) because A640 TP returns raw YCbCr without Apple's inline CSC.
     - Note for kernel follow-up: ensuring `SweetSurface.cpp` defaults single-plane `IOSurface` `bytesPerRow` to 64-byte alignment eliminates non-64B single-plane `hakiosShadow:` copies at the source.
3. **Unwired `ShaderL1Cache(256)` Found in Live `compiler.cpp` (`compiler_f35.cpp`):**
   - Live `macbuild` `hakios-metal/src/compiler.cpp` is based on `compiler_f35.cpp` (which has `stat()`+deserialize `gStageMemCache`/`gKernelMemCache`), so N04's `compiler.cpp` patch had never matched it — leaving `ShaderL1Cache` (256-entry zero-syscall LRU) unwired in `i27-f41`!
   - **Fix:** `apply_f42_07_metal.py` wires `turbo::ShaderL1Cache<CompiledStage/CompiledKernel>(256)` directly ahead of `stageCacheLookup()` / `kernelCacheLookup()` when `vayu_metal_turbo=1` (zero `stat()` syscall, zero deserialization, zero `gCompilerLock` contention on hot shader hits).
4. **Hard Safety Invariants Preserved & Asserted:**
   - **RT-UBWC strictly OFF (`vayu_metal_rt_ubwc=0`):** Verified `F41_06_UBWC_REJECT_RT`, `F41_06_TEX_NO_RT_UBWC`, `F41_06_TEX_CAND_RT`, and `F41_06_CA_NO_RT_UBWC` (read-only 4-BPP UBWC only).
   - **A640 gen2 LRZ `0x1f` mask:** Verified `F41_06_LRZ_GEN2_BITS` (`& 0x1fu`, ZERO gen3 `0x3fc0` bits) and `F41_06_RENDER_DEDUP_DEPTH`.
   - **Empirical `turboTuner_` EMA:** Verified `command.cpp` delegation to `turboTuner_` (now with `kDefaultMinDraws = 24u`).
   - **arm64e `pac_ret=0` buildability:** Pure C++17 `constexpr`/`inline` + standard ObjC, zero inline asm, zero new external link dependencies.

---

## Deliverables in `/home/vlad/brawl2/f42-work/f42_07_i27_metal_120fps/`

| File | Purpose |
|---|---|
| `vayu_a640_f42_logic.hpp` | Pure C++17 host-testable & installable header: `VAYU_A640_GMEM_MIN_DRAWS_TURBO=24`, open/close pass classifier, 64B linear `pitchalign`/`FETCHSIZE` calculator + descriptor sanitizer, A640 gen2 `0x1f` LRZ encoder/validator, and RT-UBWC=0 gate. |
| `apply_f42_07_metal.py` | Brace-checked, 2-pass idempotent patcher applying cleanly on top of the F41-patched `HakiosMetal` tree (`hakios_turbo_logic.hpp`, `texture.cpp`, `compiler.cpp`, `HakiosMetalCA_f40.m`) + invariant verification on `render.cpp` and `command.cpp`. |
| `test_f42_07_metal.cpp` | C++17 `-Wall -Wextra -Werror -fsanitize=address,undefined` unit test suite covering 36-draw Liquid Glass GMEM retention, 1..11-draw SYSMEM fast-path, `1080x2400`/`2400x1080`/arbitrary stride `pitchalign`/`FETCHSIZE`, A640 `0x1f` LRZ bit-safety, and RT-UBWC=0. |
| `REPORT.md` | This engineering report. |

---

## Verification Results

1. **Host C++17 ASan + UBSan Unit Tests** (`python-zig c++ -std=c++17 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined test_f42_07_metal.cpp -o test_f42_07_metal && ./test_f42_07_metal`):
   - **`106054 PASS, 0 FAIL`**, 0 warnings, 0 ASan/UBSan findings.
2. **2-Pass Idempotency + Brace Balance Against Live `macbuild` F41-Patched `HakiosMetal` Tree (on temp copy, read-only pull):**
   - `--check`: `12` hunks verified (header install: `1`, `hakios_turbo_logic.hpp`: `2`, `texture.cpp`: `3`, `compiler.cpp`: `4`, `HakiosMetalCA_f40.m`: `2`), all `{}`/`()` brace deltas `0`, all F41/F42 invariants verified.
   - **Pass 1 (`APPLY`):** `12` hunks changed.
   - **Pass 2 (`IDEMPOTENCY`):** **`0` hunks changed**, SHA-256 identical across all 5 files (`vayu_a640_f42_logic.hpp`, `hakios_turbo_logic.hpp`, `texture.cpp`, `compiler.cpp`, `HakiosMetalCA_f40.m`).
3. **Host Integration Compile Checks (`-std=c++17 -O2 -Wall -Wextra -Werror`):**
   - Patched `hakios_turbo_logic.hpp` + `vayu_a640_f42_logic.hpp` compiled & ran under ASan+UBSan (`INTEG CHECK PASS`).
   - Patched `hakios-metal/src/texture.cpp` compiled cleanly to `texture.o` with zero warnings.

---

## Recommended Next Step (macbuild + Single-Variable RAM Probe)

1. On `macbuild`, apply `apply_f42_07_metal.py --hakios-metal .../hakios-metal --ca-m .../HakiosMetalCA_f40.m` and rebuild `HakiosMetal.arm64e` via `build-native-metal-arm64e-f40.sh` (verifying `pac_ret == 0`).
2. Boot `i27-f42` RAM probe with **`vayu_metal_turbo=1`** (single new variable on top of `i27-f41b`'s `85.6–107.6 FPS` base) and confirm in `metal_fps` logs:
   - Init banner reports `hm_gmem_draws=24, rt_ubwc=0, LRZ gen2 0x1f, 64B linear pitchalign, L1-256+atomic shader cache`.
   - 36-draw Liquid Glass passes report `>0` GMEM passes (no longer `0.0`), 1..11-draw passes stay SYSMEM, and sustained FPS moves toward **115–120 FPS**.
