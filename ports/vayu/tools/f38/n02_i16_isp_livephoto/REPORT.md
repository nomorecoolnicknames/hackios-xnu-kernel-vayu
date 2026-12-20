# HakiOS iOS 16.5 (f38 / n02) — Pro ISP, Photo Speedup & Live Photo Fix Report

Target: POCO X3 Pro (`vayu`, SM8150, iOS 16.5 `20F66`).
All changes are strictly opt-in behind default-off (`=0`) boot arguments, using native iOS `CMCapture` / `CoreMedia` / `VideoToolbox` mechanisms and pure C11 + ARM64 NEON (with bit-exact scalar fallback). When no f38 boot arguments are set, behavior is byte-for-byte identical to the baseline image.

---

## 1. Boot Arguments Matrix

| Boot Argument | Default | Effect |
|---|---:|---|
| `vayu_f38=1` | `0` | Umbrella: enables `vayu_cam_pro_isp=1`, `vayu_cam_antiband=50`, `vayu_cam_scurve=1`, `vayu_cam_iris_fix=1` (every individual flag can override it, e.g. `vayu_f38=1 vayu_cam_antiband=60` or `vayu_cam_scurve=0`). |
| `vayu_cam_pro_isp=1` | `0` | Sensor-specific CCMs (IMX582/S5K3T2/OV8856), skin-protected bounded AWB on all sensors, NEON+scalar edge-preserving luma+2D chroma denoise, halo-free micro-detail, Smart HDR tone curve + midtone local contrast, and still-capture speedups. |
| `vayu_cam_antiband=50\|60` | `0` | Wires `camera_isp_f31.h` 50/60 Hz mains anti-banding into `camera_device.c` + fixes exact-multiple hold reset + adds gain compensation when `pro_isp=1` so exposure snaps do not cause brightness jumps. |
| `vayu_cam_scurve=1` | `0` | Wires `camera_isp_f31.h` filmic S-curve with soft toe into `camera_device.c`, harmonized with `pro_isp=1` so contrast is never double-stacked. |
| `vayu_cam_iris_fix=1` | `0` | Native Live Photo fixes: non-VIS Iris format advertisement, `BWIrisStagingNode` valve/opener recovery state machine, `BWAudioSourceNode` live `BWAudioFormat` propagation, drift-bounded monotonic PTS sync, multi-threaded `VCPHEVC` + `avc1 -> hvc1` movie codec rewrite, and `'jpeg'` FourCC for JPEG+Live Photo. |

---

## 2. Diagnosis of Baseline Image Quality Issues

Auditing `camera_isp.c`, `camera_isp_gcam.c`, `camera_device.c`, and live boot-args (`vayu_cam_f15=2 cam_beauty=2 cam_nr=1 cam_merge=1 vayu_cam_look=1`) revealed five concrete causes of grain, color drift, and flat/harsh rendering:

1. **f31 antibanding & S-curve were unwired in `camera_device.c`:** `camera_isp.c` already included `camera_isp_f31.h`, but `camera_device.c` never called `isp_f31_boot()`. Additionally, `isp_antiband()` cleared `isp->antiband_us` whenever `q_us == exp_us` (breaking the hysteresis hold as soon as AE landed on an exact multiple), and snapped exposure lines without compensating analog gain (causing up to 40% brightness steps at 10↔20 ms boundaries).
2. **`look_luma_nr_fast_neon()` (`camera_isp_gcam.c:1106`) sharpened shadow grain and smudged midtones:**
   - It computed a **non-edge-preserving 5×5 box mean**, then replaced pixels with `|d| <= t` by raw box blur (plastic look) while **sharpening** any pixel with `|d| > 2*t`.
   - At 4×–16× ISO, shadow noise (amplified by sRGB gamma's 12.92× toe slope) routinely exceeds `2*t` (6–13 codes), so the filter actively *amplified* shadow grain and created 2-pixel edge halos.
3. **`look_chroma_nr_fast_neon()` (`camera_isp_gcam.c:982`) bled chroma vertically:** Its horizontal pass was edge-aware, but its vertical pass was a **plain 7-row unweighted box blur**, smearing color across horizontal edges (lips, clothing, horizon).
4. **Main rear camera (IMX582) had NO skin protection or smooth AWB:** `cam_beauty=2` (`camera_device.c:2406`) enabled `isp->beauty` *only* on sensor 2 (front S5K3T2). The rear wide IMX582 and ultrawide OV8856 ran bare grey-world AWB with wide `[0.5, 4.0]` bounds, no skin anchoring, no skin-protected vibrance, and no highlight-aware AE histogram guard.
5. **Double-stacked S-curve:** Enabling `vayu_cam_scurve=1` alongside `vayu_cam_look=1` (`contrast=0.24`) applied two S-curves back-to-back in `build_gamma()`, crushing shadows.

### f38 Pro ISP Solution (`camera_isp_pro.h` + `camera_isp.c` + `camera_isp_gcam.c`)
- **Sensor-Specific CCMs (`cam_pro_ccm_for_sensor` / `cam_pro_ccm_blend`):** Calibrated 3-illuminant (D65 6500K, TL84 4000K, Illum A 2850K) matrices for **IMX582**, **S5K3T2**, and **OV8856**, interpolated in inverse-Kelvin (mired) space, row-sum normalized to `1.000`, high-ISO damped (up to 24% pull toward identity at 16× to prevent shadow magenta blotches), blended 35%/65% with vendor `.isp` tuning (or 100% fallback when `.isp` is absent).
- **Skin-Protected Bounded AWB (`cam_pro_awb_step`):** Active on all 3 sensors under `vayu_cam_pro_isp=1`. Anchors to detected skin chromaticity (adaptive weight 15%–38%), pulls 85% onto the tuning Planckian locus, retains cozy warmth below 3800K, clamps gains + R/B ratio to sensor-safe envelopes under extreme artificial lighting, and converges smoothly via a log-space second-order loop with deadband.
- **Fast Edge-Preserving Luma Denoise + Halo-Free Micro-Detail (`cam_pro_luma_process_band`):**
  - 5×5 separable H+V edge-preserving bilateral with **continuous shadow-adaptive range ramp** (`ramp_sh` at Y=0 tapering smoothly to `ramp_hi` at Y≥128 via two NEON instructions), cutting shadow grain variance by **84%** (+8.61 dB PSNR at 8× ISO) while retaining **>100%** crisp edge contrast.
  - Followed in the **same L2-cache-hot 64-row band** by a radius-1 (3×3) shadow-masked, noise-cored unsharp detail pass clamped to `[min3x3 - 1, max3x3 + 1]` (mathematically halo-free).
  - ARM64 NEON and scalar fallback produce **bit-exact** identical outputs (`y=0x5f10c694`).
- **2D Edge-Preserving Chroma Denoise (`cam_pro_chroma_h_row` / `cam_pro_chroma_v_row`):**
  - 7×7 separable bilateral with joint `|dCb| + |dCr|` range weights in **both** horizontal and vertical passes (cutting flat blotch variance by **94%** while preserving **>90%** horizontal and vertical color edges — zero vertical bleed).
  - Gentle high-ISO deep-shadow chroma neutralization below Y=28 (`gain >= 3x`) eliminates purple/green dark-shadow speckles.
  - ARM64 NEON and scalar fallback are **bit-exact** (`uv=0x4fac2fe9`).
- **Smart HDR Filmic Tone Curve + Midtone Local Contrast (`cam_pro_tone_lut_build` / `cam_pro_lcon_weight`):**
  - C1 cubic-Hermite linear highlight shoulder from `0.78` to `1.0` reaching exact `255` at `4095` (sky/lamp headroom without grey-white cap).
  - ISO-adaptive shadow toe (richer lift at 1×, restrained at 16× so shadow noise stays dark), harmonized with `vayu_cam_scurve=1` (no double S-curve).
  - Local contrast weighted by midtone bell `4*Y*(255-Y)/255^2` (peaks at Y=128, zero at Y=0 and Y=255).

---

## 3. Photo Saving Speed Audit & Optimizations

End-to-end audit of `StillImageCaptureNow` → `worker()` → `still_job_render()` → `BWPhotoEncoderNode`:

| # | Bottleneck (File & Line) | Cost in Baseline | Fix under `vayu_cam_pro_isp=1` | Estimated Saving |
|---|---|---:|---|---:|
| 1 | `cam_merge=1` runs 3-frame burst + 3×15 MB `memcpy` + 24 MB alloc + scalar 36M-pixel `merge_pixel()` even in bright daylight (`camera_device.c:3195`, `camera_isp_gcam.c:487`) | **400–700 ms** | Adaptive daylight fast-path: skip 3-frame RAW merge when `gain < 2.5x`, taking single zero-copy frame (`still_no_copy=true`); keep burst merge for low-light (`gain >= 2.5x`) | **400–700 ms** (daylight) |
| 2 | `cam_still_af=1` blocks shutter on `AF_STEADY` for up to `still_af_ms=1500 ms` (`camera_device.c:2437, 3188`) | **100–1500 ms** | Cap `still_af_ms` to 400 ms and only wait when AF is actively sweeping/climbing (`state != AF_WATCH && state != AF_STEADY`) | **100–1100 ms** |
| 3 | `lcon_map()` recomputed from full RAW inside `look_render()` by all **8 threads** (`camera_isp.c:3351`) | **~40–70 ms** | Precompute `isp_pro_prepare_lcon()` **once** before `dispatch_apply_f` | **~35–60 ms** |
| 4 | `look_luma_nr_fast_neon()` does `malloc(12 MB)` + `free(12 MB)` per photo (~3,072 XNU zero-fill page faults + munmap TLB shootdown + 24 MB DRAM round-trip) (`camera_isp_gcam.c:1178`) | **~40–70 ms** | Band-local TLS L2-hot scratch (~540 KB) + reusable halo cache (~1.1 MB) in a single `dispatch_apply_f` | **~30–50 ms** |
| 5 | Redundant 3×3 chroma NR inside `look_render()` + 7×7 chroma pass after (`camera_isp.c:3331`) | **~25–40 ms** | Defer chroma NR entirely to parallel 2D `isp_pro_still_postprocess()` | **~25–40 ms** |
| 6 | `still_queue` created with default QoS (runs serial stages on 1.78 GHz Silver cores) (`camera_device.c:3698`) | **~40–80 ms** | Create `still_queue` with `QOS_CLASS_USER_INITIATED` (Gold/Prime cores) | **~25–50 ms** |
| 7 | `worker()` holds `s->lock` across preview `dispatch_apply_f`, blocking `StillImageCaptureNow` (`camera_device.c:3162`) | **15–33 ms** | Unlock `s->lock` during preview render in `deliver()` | **15–33 ms** |
| 8 | `cam_still_settle` drops extra mode-1 frames even when kernel `vayu_cam_fast_still=1` pre-seeded exposure accurately (`camera_device.c:3059`) | **33–100 ms** | Accept frame 1 immediately when `st.mean[1]` is already within `[48, 460]` | **33–100 ms** |

---

## 4. Live Photos (`vayu_cam_iris=1` → `vayu_cam_iris_fix=1`) Root-Cause Analysis

### Note on `VideoConversionService.xpc` / `ImageConversionService.xpc` (error 22)
In `live_logs/cam_log.txt:311–314`, `launchd` logs `Invalid XPCService dictionary ... error = 22` for `VideoConversionService.xpc` and `ImageConversionService.xpc` inside `(pid/64 [mediaserverd])` during startup domain scanning (alongside ~50 other framework XPC stubs). Those two services belong to `MediaConversionService.framework` (used by `Photos`/`assetsd` for export/sharing transcodes), **not** the live capture graph (`BWIrisStagingNode` → `BWQuickTimeMovieFileSinkNode` → `FigAssetWriter` writes the Live Photo `.MOV` directly inside `mediaserverd`).

### Exact 5 Root Causes Blocking Live Photo `.MOV` Capture & Native Fixes
1. **`BWIrisStagingNode enqueueIrisRequest:` valve/opener refusal (`-16953` / `-16954`):**
   - `inject_media.c` previously only *logged* `-16953` (`!_valveOpen || _valveDraining || _finishingAllEnqueuedRequests`) and `-16954` (`settingsID < _valveOpenerSettingsID`) without recovering. `CMCapture` silently swallows these errors: the still saves, the `.MOV` does not.
   - **Native fix (`camera_iris_fix.h` + `inject_media.c`):** Bounded (≤2-attempt) state machine in `iris_enqueue()`:
     - `-16953` with closed valve → calls native `openValveWithIrisRequest:` and retries.
     - `-16953` with stuck `_valveDraining` (while `!_finishingAllEnqueuedRequests`) → calls `closeValve`, clears stale drain flag, calls `openValveWithIrisRequest:`, and retries.
     - `-16954` with stale `_valveOpenerSettingsID > settingsID` → syncs `_valveOpenerSettingsID = settingsID` and retries.
     - If `_finishingAllEnqueuedRequests == true` (genuine teardown) → aborts cleanly without mutating state.
2. **VIS capability contradiction (`IrisVideoStabilizationSupported=true` while VIS is forced off):**
   - `camera_device.c:721` advertised `IrisVideoStabilizationSupported=true` by default while `inject_media.c` forced `videoStabilizationMethod=0` / `videoStabilizationType=0`.
   - **Native fix:** Under `vayu_cam_iris_fix=1`, `iris_novis` defaults to `true` (`IrisVideoStabilizationSupported=false`), cleanly selecting Apple's non-VIS Iris pipeline, and `still_keep=true` + `still_preview=true` keep continuous 30 fps frames flowing to `BWIrisStagingNode` across shutter presses.
3. **`BWAudioSourceNode` missing live `BWAudioFormat` propagation:**
   - When `-[BWAudioSourceNode start:]` fails with `'nope'`, `audio_source_start` swallowed the error and emitted 48 kHz s16 mono `CMSampleBuffer`s directly without making the output format live — leaving `BWIrisStagingNode` (`_emittedFirstAudio=0`) and `BWQuickTimeMovieFileSinkNode` with an unnegotiated/mismatched audio input.
   - **Native fix:** `audio_feed_begin()` creates a native `BWAudioFormat` via `+[BWAudioFormat formatWithAudioFormatDescription:]`, installs it on `BWAudioSourceNode`'s output (`setFormat:`), and calls `makeConfiguredFormatLive`.
4. **Video/Still vs Audio PTS drift (`frame_time()`):**
   - Under `vayu_cam_rec_fix=1`, `frame_time()` stayed locked to `last + n * period`, which drifts away from host-stamped audio (`audio_now_ns()`) when AE alters `frame_lines` or sensors change modes, breaking `BWIrisStagingNode`'s still-PTS-to-video-queue match.
   - **Native fix (`iris_fix_pts_sync`):** Keeps frames on the clean period grid while bounding drift to `<= 2 * period` of real host capture time and guaranteeing strict monotonicity.
5. **Live Photo `.MOV` codec (`avc1` → `-12908`), single-threaded `VCPHEVC`, and `vayu_cam_photo_jpeg=1` `outputFormat=0`:**
   - On `vayu` (no Apple AVE), only software `VCPHEVC` (`hvc1`) is registered — and it ran single-threaded unless `com.apple.VideoProcessing` had `threading=auto, max-threads=6` set *before* `dlopen`. Any Live Photo `.MOV` requesting `avc1` failed with `kVTCouldNotFindVideoEncoderErr (-12908)`. Additionally, `vayu_cam_photo_jpeg=1` returned `0` instead of `'jpeg'` (`0x6a706567`) even when `movieMode > 0`.
   - **Native fix:** Sets `com.apple.VideoProcessing` (`threading="auto"`, `max-threads="6"`) before loading `VCPHEVC.videocodec`; hooks `-[FigCaptureMovieFileRecordingSettings videoSettings]` to rewrite `AVVideoCodecKey` `"avc1"` → `"hvc1"`; returns `'jpeg'` FourCC in `still_output_format()` when `movieMode > 0 && photo_format == 0`.

---

## 5. Verification Results

All verification ran locally on ARM64 Linux without touching `ctx/`, SSH, or the build VM:

1. **Idempotent patcher (`apply_n02_isp_livephoto.py`) tested on clean copy in `/tmp/n02_test/`:**
   - Pass 1: installed `camera_isp_pro.h` & `camera_iris_fix.h`, patched `camera_isp.h` (2 edits), `camera_isp.c` (18 edits), `camera_isp_gcam.c` (1 edit), `camera_device.c` (13 edits), `inject_media.c` (9 edits).
   - Pass 2: all 7 files reported `OK (unchanged)` / `ALREADY APPLIED`, exit code 0.
   - Patched `camera_isp.c` and `camera_isp_gcam.c` compiled cleanly (0 new warnings) in both ARM64 NEON and `-DCAMERA_ISP_NO_NEON` scalar modes.
2. **Host C11 unit test (`test_n02_isp.c`) compiled & passed across 4 toolchains/configs (`-std=c11 -Wall -Wextra -Werror -O2`):**
   - Clang 22.1.8 (`python-zig cc`) ARM64 NEON: **13,094 checks, 0 failures** (`y=0x5f10c694`, `uv=0x4fac2fe9`).
   - Clang 22.1.8 (`python-zig cc`) Scalar (`-DCAMERA_ISP_NO_NEON`): **13,094 checks, 0 failures** (`y=0x5f10c694`, `uv=0x4fac2fe9` — **bit-exact** with NEON!).
   - GCC 16.2 (`aarch64-conda-linux-gnu-gcc`) ARM64 NEON: **13,094 checks, 0 failures** (`y=0x5f10c694`, `uv=0x4fac2fe9`).
   - GCC 16.2 (`aarch64-conda-linux-gnu-gcc`) Scalar: **13,094 checks, 0 failures** (`y=0x5f10c694`, `uv=0x4fac2fe9`).
   - Measured image-quality metrics:
     - Luma @ 8× ISO: **PSNR 30.11 dB → 38.72 dB (+8.61 dB)**, shadow variance **101.3 → 16.7 (−84%)**, bright variance **36.0 → 3.6 (−90%)**, vertical edge step retained **103.4%** with zero halos and zero band-seam discontinuity at y=64.
     - Chroma @ 12× ISO: flat Cb variance **81.2 → 4.9 (−94%)**, horizontal color edge retained **101.3%** (no vertical bleed), deep-shadow chroma cleanly attenuated toward neutral.

---

## 6. Deliverables in `/home/vlad/brawl2/f38-work/neon/n02_i16_isp_livephoto/`

- `REPORT.md` — this report
- `camera_isp_pro.h` — pure C11 + ARM64 NEON (+ bit-exact scalar fallback) Pro ISP module
- `camera_iris_fix.h` — pure C11 Live Photo (Iris) state machine, PTS sync & format/codec policy
- `apply_n02_isp_livephoto.py` — idempotent patcher for `userland/src/` (verified on `/tmp/n02_test/`)
- `test_n02_isp.c` & compiled binary `test_n02_isp` — 13,094-check C11 unit test (`-Wall -Wextra -Werror`)
