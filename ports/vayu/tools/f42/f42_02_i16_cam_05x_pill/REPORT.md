# Track F42-02 — iOS 16.5 Camera `[0.5x | 1x]` Dual-Wide Zoom Pill + Preview Hygiene (`vayu`, SM8150)

## Root Causes Addressed

1. **Late `CAMCaptureCapabilities` ivar patching missed `AVGestalt` reads during `-[CAMCaptureCapabilities initWithHostProcess:]`:**
   - `initWithHostProcess:` queries `AVGestaltGetBoolAnswer` (`AVGQDeviceHasAggregateCamera`, `AVGQRearFacingCameraSuperWideCameraCapability`, `AVGQRearFacingTelephotoCameraCapability`) and `AVGestaltGetFloatAnswerWithDefault` (`AVGQSuperWideCameraToWideCameraRelativeZoomFactor`, default `1.0`) before returning, leaving derived capability state in `iPhone10,3` (D22 Wide+Tele) mode and opening single Wide (`sensor 1`).
2. **Unlogged `CAMCaptureCapabilities` hook misses & missing selectors in F41-02:**
   - F41 hooked `33/36` selectors silently and omitted `zoomControlSupported`, `significantZoomFactorsForMode:device:`, `zoomControlDisplayMode`, `defaultZoomFactorForMode:device:videoConfiguration:captureOrientation:`, `maximumZoomFactorForMode:device:videoConfiguration:shouldDisableZoom:`, `supportedSuperWideLogicalZoomFactor`, `backSuperWideLogicalZoomFactor`, and `isBackDualWideSupported`.
3. **Missing `BravoSwitchOverVideoZoomFactors` (`@[@2]`), `DeviceType=8`, and `SupportedConstituentDeviceTypes` (`@[@7,@2]`) for `built-in_video:6`:**
   - `camera_device.c` (`sg_copy_property`) only exposed `BaseZoomFactors` on `FigCaptureSynchronizedStreamsGroup`; `-[AVCaptureFigVideoDevice virtualDeviceSwitchOverVideoZoomFactors]` returned `@[]`, causing `CameraUI` to pass single-factor `[1.0]` to `CAMZoomControl`.
4. **No `CAMZoomControl` promotion / zero-freeze rear sensor handoff safety net:**
   - If `CameraUI` still passes `[1.0]` or opens single Wide (`built-in_video:0`), `CAMZoomControl` stayed a bare `1x` circle, and handing off to an unconfigured `stream[2]` with `out[0].handler == NULL` would freeze preview.
5. **Preview hygiene & dark-frame verification:**
   - Added explicit `isp->fast.preview_half` + bounds guard in `camera_isp.c` (`isp_render_nv12_half`) and first-3-preview-frame luma/AE telemetry (`st.mean[1]`, `exposure_lines`, `gain`, `y[0..3]`, `center`) in `camera_device.c` (`deliver()`).

---

## Deliverables (`/home/vlad/brawl2/f42-work/f42_02_i16_cam_05x_pill/`)

| File | Description |
|---|---|
| [`cam_05x_f42_logic.h`](file:///home/vlad/brawl2/f42-work/f42_02_i16_cam_05x_pill/cam_05x_f42_logic.h) | Pure C11 host-testable logic (co-includable with `cam_05x_ui_logic.h`): token-boundary-safe boot-arg parser, 4-key `AVGQ*` matcher, safe ARM64 4-insn prologue validator & relocating trampoline builder (`ADRP`/`ADR`/`BL`/`B`/`CBZ`/`CBNZ`/`TBZ`/`TBNZ`/`B.cond` + `<16B` thunk rejection), `FigCaptureSource`/`AVCaptureFigVideoDevice` matching, extended `CAMCaptureCapabilities` policy, `CAMZoomControl` `[0.5x \| 1x]` promotion, OV8856 (`s3`) <-> IMX582 (`s1`) sensor/zoom mapping, lens IPC serializer/parser, zero-freeze worker sensor resolver, and first-3-frame preview diagnostics policy. |
| [`apply_f42_02_camera.py`](file:///home/vlad/brawl2/f42-work/f42_02_i16_cam_05x_pill/apply_f42_02_camera.py) | Brace-checked, 2-pass idempotent patcher applying cleanly on top of F41-02-patched `i16-f12/ul/userland/src/` (`inject_app.c`, `camera_device.c`, `inject_media.c`, `camera_isp.c`). |
| [`test_f42_02_cam.c`](file:///home/vlad/brawl2/f42-work/f42_02_i16_cam_05x_pill/test_f42_02_cam.c) | Host C11 ASan+UBSan unit test suite (`128 PASS, 0 FAIL` on both NEON and scalar builds). |

---

## Summary of Patch Changes (All Opt-In, Default `0`)

Enabled under `vayu_cam_05x=1` + (`vayu_cam_05x_f41=1` or `vayu_cam_05x_f42=1`), with per-feature overrides `vayu_cam_05x_avgq=0|1`, `vayu_cam_05x_avdev=0|1`, `vayu_cam_05x_zoomctl=0|1`, `vayu_cam_05x_fcs=0|1`, `vayu_cam_preview_diag=0|1`:

- **`inject_app.c`:**
  - **(a) `AVGestalt` dynamic hook (zero private framework link deps, dyld4-safe):** resolves `AVGQ*` symbols and `AVGestaltGetBoolAnswer` / `AVGestaltGetBoolAnswerWithDefault` / `AVGestaltGetFloatAnswerWithDefault` via `dlsym`, rebinds `CameraUI`/`Camera` GOT slots via `vm_protect(VM_PROT_COPY)`, AND installs safe ARM64 relocating inline detours using an isolated 16 KB page-aligned signed `__TEXT` trampoline page (`vayu_f42_tramp_page`, `naked`, `4095 nop + ret`).
  - **(b) Verbose `CAMCaptureCapabilities` hooks & ivars:** logs every `HIT`/`MISS`/`SKIP` selector and ivar offset, and adds `zoomControlSupported`, `isBackDualWideSupported`/`backDualWideSupported`/`isDualWideSupported`/`isDualWideSupportedForDevicePosition:`, `isZoomAllowedForMode:device:videoConfiguration:`, `isContinuousZoomSupportedForMode:device:videoConfiguration:`, `zoomControlDisplayMode`, `supportedSuperWideLogicalZoomFactor`, `backSuperWideLogicalZoomFactor`, `significantZoomFactorsForMode:device:`, `defaultZoomFactorForMode:device:videoConfiguration:captureOrientation:`, and `maximumZoomFactorForMode:device:videoConfiguration:shouldDisableZoom:`.
  - **(c) `AVCaptureFigVideoDevice` & `AVCaptureDeviceDiscoverySession` hooks:** ensures Back DualWide (`built-in_video:6` / `DualWide`, never Front) returns `@[@2]` from `virtualDeviceSwitchOverVideoZoomFactors`, `1.0` from `minAvailableVideoZoomFactor`, and `0.5` from `displayVideoZoomFactorMultiplier`; logs discovered devices on first calls.
  - **(d) `CAMZoomControl` & `CAMViewfinderViewController` hooks:** promotes single-factor `[1.0]` / D22 `[1x|2x]` configs to `[0.5x | 1x]` (`min=1.0, dispMin=0.5, sw=2.0, dispSw=1.0, max=10.0/6.0, z=2.0` — never Front or zoom-disabled modes), resets `/private/var/tmp/vayu_cam_05x_lens` to `1 1.000` on Camera launch, and writes `(sensor, digital_zoom)` on `didChangeSelectedButtonIndex:displayZoomFactor:` / `didChangeZoomFactor:interactionType:` / `toggleBetweenZoomFactorsForZoomControl:`.
- **`camera_device.c`:**
  - **(c)** Adds `BravoSwitchOverVideoZoomFactors` (`@[@2]`), `SupportedConstituentDeviceTypes` / `ConstituentDeviceTypes` (`@[@7, @2]`), and `DeviceType` (`@(8)`) to `sg_props[]` and `sg_copy_property()`.
  - **(d)** Guards `vayu_select_sensor()` against handing off to a rear stream with `out[0].handler == NULL`, and adds mtime-cached zero-freeze in-stream `OV8856 (3) <-> IMX582 (1)` sensor switching in `worker()` when `!vayu_dualwide_session`.
  - **(e)** Logs `st.mean[1]`, `exposure_lines`, `gain`, `y[0..3]`, and center luma on the first 3 rendered preview frames in `deliver()`.
- **`inject_media.c`:**
  - **(c)** Hooks `-[FigCaptureSourceBackings sourceInfoDictionaries]` (opt-in) to populate `DeviceType=8`, `BravoSwitchOverVideoZoomFactors=@[@2]`, and `SupportedConstituentDeviceTypes=@[@7,@2]` on `built-in_video:6`.
- **`camera_isp.c`:**
  - **(e)** Adds explicit `isp->fast.preview_half` and input/output bounds guard around `vayu_f41_preview_downscale_nv12()` in `isp_render_nv12_half()`.

---

## Verification

1. **Host C11 ASan + UBSan unit tests (`aarch64`, `clang 22.1.8` via `python-zig cc`, `-std=c11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined`):**
   - NEON (`test_f42_02_cam`): **`128 PASS, 0 FAIL`** (0 warnings, 0 ASan/UBSan issues)
   - Scalar (`-DCAMERA_ISP_NO_NEON`): **`128 PASS, 0 FAIL`**
2. **2-pass idempotency on temp copy of F41-patched `i16-f12/ul/userland/src/` (reconstructed from `f38-work/ctx/i16_ul` + `n02` + `n05` + `f41_02`):**
   - `--dry-run`: all 5 files (`cam_05x_f42_logic.h`, `inject_app.c`, `camera_device.c`, `inject_media.c`, `camera_isp.c`) matched uniquely and passed lexical C brace check.
   - Pass 1: `[APPLIED] ...=True` on all 5 files.
   - Pass 2: `[APPLIED] ...=False` on all 5 files, `sha256sum -c`: **5/5 OK (0 byte diffs)**.
3. **ARM64 object-file compilation check (`-std=c11 -O2 -Wall -Wextra -Werror`):**
   - Extracted F42 blocks from patched `inject_app.c` (including naked 16 KB `vayu_f42_tramp_page` inline asm, Mach-O GOT walk, ObjC/CF calls), `inject_media.c`, and `camera_device.c` all compiled to `aarch64` `.o` with **`rc=0` and 0 warnings**.
