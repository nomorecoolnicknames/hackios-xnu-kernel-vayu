# Round f38 (n07) — iOS 27 Metal Planar NV12 / ReplayKit / Settings About & UI Cleanliness

All changes are **strictly opt-in** behind default-off (`=0`) boot-args (`vayu_i27_f38=1` + individual flags), use native iOS 27 / Metal / VideoToolbox / UIKit mechanisms, and leave `ctx/` untouched.

---

## Blocker 1 — Native Screen Recording from Control Center (`replayd` -> `DCIM`)

### 1A. Root Causes in Metal (`HakiosMetalCA.m` + `hakios-metal` core)
When iOS 27's `replayd` / `FigScreenCaptureController` starts recording from Control Center, it allocates bi-planar NV12 `'420f'` / `'420v'` `IOSurface`s (`planeCount == 2`) and calls `-[MTLDevice newTextureWithDescriptor:iosurface:plane:]` for:
- **Plane 0 (Y luma)**: `MTLPixelFormatR8Unorm` (`10`), `usage = MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget` (`0x2 | 0x4`, or `0x1|0x2|0x4`), `plane = 0`.
- **Plane 1 (CbCr chroma)**: `MTLPixelFormatRG8Unorm` (`30`), `usage = 0x2 | 0x4`, `plane = 1`.

Previously, **four separate gates rejected or failed to write back these textures**:
1. `HakiosMetalCA.m:4273` only handled private read-only formats `500`/`540` on `plane == 0`.
2. `metal_plugin/src/c_api.cpp:521` (`textureOverSurface`) rejected `plane != 0` unconditionally.
3. `metal_plugin/src/texture.cpp:931` (`Texture::wrapSurface`) rejected `s.planes > 1` for non-`twoPlane` formats, and `kFourCCs[]` lacked `'420f'`/`'420v'`.
4. `HakiosMetalCA.m:4320` (shadow fallback) required `IOSurfaceGetPlaneCount(surface) <= 1 && IOSurfaceGetBytesPerRow(surface) % 64 != 0 && plane == 0`, rejecting both planes.
5. `HakiosMetalCA.m:4898-5055` (`hakiosShadow:`, `hakiosRefreshShadow`, `hakiosWriteBackShadow`) used plane-0-only `IOSurfaceGetBaseAddress`/`IOSurfaceGetBytesPerRow`/`IOSurfaceGetHeight` instead of `IOSurfaceGet*OfPlane`, and `HakiosMetalBlitCommandEncoder` (`7271`, `7392`, `7505`) + `hm_shadow_targets` (`6109`) never synced shadow blit/resolve targets.
6. `HakiosGPUUserClient::gemSubmit()` (`hakios.gpu.cpp:1240`) flushes CPU->RAM (`hakios_gpu_for_device`) before GPU run, **not** RAM->CPU cache invalidate after GPU run, so a CPU consumer like software `VCPHEVC` reading a GPU-written surface plane needs coherent CPU writeback + `IOSurfaceLock`/`Unlock` seed increment.

### 1A. Fix (`vayu_i27_f38=1 vayu_metal27_planar=1` or `=2`)
- **`metal_plugin`** (`texture.hpp`, `hakios_metal.h`, `texture.cpp`, `c_api.cpp`): added `Texture::wrapSurfacePlane()` and C API `hakios_metal_texture_new_iosurface_plane()` supporting bi-planar `'420f'`/`'420v'` (`R8Unorm`/`RG8Unorm`) and 10-bit `'x420'`/`'xf20'`/`'p420'` (`R16Unorm`/`RG16Unorm`) plane 0/1 with strict 64-byte alignment, FourCC/bpp, and bounds validation.
- **`HakiosMetalCA.m`**:
  - Behind `vayu_i27_f38=1 vayu_metal27_planar=1` (default mode): creates a GPU-backed linear `R8Unorm`/`RG8Unorm` texture and attaches plane-aware shadow state (`-hakiosShadow:plane:`), reading back directly row-by-row from write-combined GPU memory into locked `IOSurfaceGetBaseAddressOfPlane(s, plane)` on `hakiosCompletedNow` (before signals, completion handlers, and `waitUntilCompleted` return) — zero per-frame `malloc`/diff overhead, works for any aligned or unaligned `bytesPerRowOfPlane`, guarantees CPU cache coherency for software `VCPHEVC`, and bumps the `IOSurface` seed on `IOSurfaceUnlock`.
  - Behind `vayu_i27_f38=1 vayu_metal27_planar=2` (A/B mode): tries `hakios_metal_texture_new_iosurface_plane()` direct zero-copy first when 64B-aligned and falls back to plane-aware shadow if unaligned.
  - Skips unnecessary CPU->GPU refresh on `MTLLoadActionClear` / `MTLLoadActionDontCare` planar render passes (`hm_shadow_targets`), and wires Blit encoder (`copyFromTexture:toTexture:`, `copyFromBuffer:toTexture:`, `copyFromTexture:toBuffer:`) + `resolveTexture` shadow sync.
- Pure C11 layout/validation/writeback helper header: `vayu_metal27_planar_logic.h`.

### 1B. Root Causes & Fixes in `libhakios-replay.f38.dylib` + `vayu_preboot.c`
Audit of `f32/vayu_replay_enc.m`, `f33/vayu_replay_policy.h`, and `f33/vayu_preboot.c` uncovered **5 real bugs**:
1. **Wrong `kVTPropertyNotSupportedErr` constant (`-12100` vs Apple's real `-12900`)**: `f32`/`f33` softened `-12100` instead of Apple's real `<VideoToolbox/VTErrors.h>` value `-12900`, so `VTSessionSetProperty` returning `-12900` on software sessions was NEVER softened! Fixed in `vayu_replay_policy_f38.h` (softens `-12900` and legacy `-12100` ONLY on software sessions for hw-only/codec-mismatch tuning keys; never softens `-12902`/`-12903`/`-12904`/`-12908`/`-12912`). Added `H264EntropyMode`, `BaseLayerFrameRate`, `Priority`, `PowerEfficient` so `'avc1' -> 'hvc1'` fallback never aborts on H.264-only keys.
2. **Stale `EnableHardwareAcceleratedVideoEncoder` handling in `f32/vayu_replay_enc.m`**: stripped the key instead of explicitly forcing `kCFBooleanFalse` (even when `encoder_specification == NULL`) and never captured the VideoToolbox-assigned software `EncoderID` (e.g. `"anon-5"`) for `-12912` retries. Fixed in `vayu_replay_enc.f38.m`.
3. **Missing arm64e PAC handling in `vayu_patch_install`**: `dlsym` target and `hook` were not stripped with `ptrauth_strip`, and trampoline `island` was returned unsigned (`blraa` PAC fault on arm64e!). Fixed with `VAYU_STRIP_FN` + `VAYU_SIGN_FN`.
4. **Unhooked `VTSessionSetProperties` (plural)**: iOS 27 `FigAssetWriter`/`replayd` batch-set properties via `VTSessionSetProperties`; one `-12900` key aborted the whole dictionary. Hooked in `vayu_replay_enc.f38.m` behind `vayu_i27_f38=1 vayu_replay_f38=1`.
5. **ReplayKit / DCIM directory ownership (`vayu_preboot.c`)**: ensured `/private/var/mobile/Library/ReplayKit`, `/private/var/mobile/Media`, `/private/var/mobile/Media/DCIM`, `/private/var/mobile/Media/DCIM/100APPLE` (`0755`, `501:501`) behind `vayu_i27_f38=1 vayu_replay_dirs=1` so `replayd` (mobile uid 501) never fails with `EACCES`/`ENOENT`. Also note: `pack_f36_all.py` should include `VTEncoderXPCService` in `sweetinject` alongside `replayd`.

---

## Blocker 2 — «Настройки → Основные → Об этом устройстве» (`libhakios-prefs27.f38.dylib`) & UI Cleanliness

### 2A. Root Causes of Settings → General → About Failure on iOS 27
1. **`NSBundle` lock-order inversion deadlock (`f32.m:816, 834, 863 -> 1495`)**: swizzling `NSBundle -load`/`-loadAndReturnError:` and calling `install_about_hooks()` (`hook_lock -> objc runtimeLock`) under `CFBundle`'s lock deadlocked launch. **Fix**: ZERO `NSBundle` swizzles, ZERO locks held across ObjC runtime calls; hooks installed lock-free on the main queue via `NSBundleDidLoadNotification`.
2. **Synchronous UIKit re-entrancy (`f32.m:998, 1044`)**: calling `[vc view]` and `setViewControllers:` inside `pushViewController:animated:`. **Fix**: push hook ONLY records metadata and schedules a 600 ms main-queue recheck (`VP38_ACT_WATCH`).
3. **Untitled iOS 27 SwiftUI / ExtensionKit host missed by `vp33_push_candidate()`**: on iOS 27, tapping «Об этом устройстве» inside «Основные» pushes a `_TtGC7SwiftUI19UIHostingController...` or `_EXHostViewController` whose `title` and `navigationItem.title` are `nil` at push time — `f33_logic.h:1066` returned `LEAVE` and never armed the recheck! **Fix**: `vp38_push_decide()` watches untitled `UIHostingController`/`EXHostViewController` pushes whose parent is `"General"`/`"Основные"`/`*General*` (while immediately leaving panes whose title settles to another screen like `"Software Update"`).
4. **Broken `PSDataSourceClassKey` literal (`f32.m:1119`) & `int` vs `NSInteger` ABI (`f32.m:1111`)**: `f32.m` passed the literal string `@"PSDataSourceClassKey"` instead of Apple's real constant value **`@"dataSourceClass"`**, so `PSGAboutController` loaded **0 specifiers**! Fixed via `dlsym(RTLD_DEFAULT, "PSDataSourceClassKey")` with fallback `@"dataSourceClass"`, plus `NSInteger` for `PSCellType` on arm64/arm64e.
5. **Broken once-per-process limit (`f32.m:1158`)**: `native_push_attempts >= 1` blocked re-opening About after Back. Replaced with per-VC instance ring `vp38_vc_ring`.
6. **Stage 2 native `UITableViewStyleInsetGrouped` fallback**: if `PSGAboutController` still yields 0 rows on iOS 27, populates a native inset-grouped table with real live Darwin/iOS facts (`UIDevice`, `SystemVersion.plist`, `sysctlbyname`, `statfs`, `getifaddrs`, `MGCopyAnswer`), localized for Russian/English.

### 2B. Remaining iOS 27 Visual Cleanliness Fixes (`vayu_i27_f38=1 vayu_metal27_ui_clean=1`)
1. **Blit & MSAA Resolve Shadow Sync (`HakiosMetalCA.m`)**: refreshes shadow sources and writes back shadow destinations in `copyFromTexture:toTexture:`, `copyFromBuffer:toTexture:`, `copyFromTexture:toBuffer:`, and `hm_shadow_targets` (`resolveTexture`) — fixes blank/stale Control Center & Notification sheet snapshots and scroll/app-switcher artifacts.
2. **BT.2020 Wallpaper Matrix + Plane-0 Bounds Clamping (`HakiosMetalCA.m:4956-4982`)**: detects `ITU_R_2020` (`kr=0.2627, kb=0.0593`) for wide-color P3/HDR iOS 27 wallpapers and clamps conversion width/height to plane 0 bounds.
3. **Descriptor Swizzle Support (`HakiosMetalCA.m:4147, 5307`)**: stops refusing non-identity `MTLTextureDescriptor.swizzle` (used by SF Symbols / Liquid Glass tint masks) by wrapping via `hakios_metal_texture_new_swizzled()` and returning a packed `swizzleKey`.

---

## Boot-Args Matrix (All Default `=0` / Inert)

| Boot-arg | Default | Requires | Effect |
|---|---|---|---|
| `vayu_i27_f38=1` | `0` | — | Umbrella gate for all Round f38 iOS 27 fixes |
| `vayu_metal27_planar=1` | `0` | `vayu_i27_f38=1` | Bi-planar NV12 (`420f`/`420v`) & 10-bit plane 0/1 shadow + GPU->CPU writeback on commit |
| `vayu_metal27_planar=2` | `0` | `vayu_i27_f38=1` | A/B mode: direct 64B-aligned `wrapSurfacePlane` first, shadow fallback |
| `vayu_metal27_ui_clean=1` | `0` | `vayu_i27_f38=1` | Blit/resolve shadow sync, BT.2020 YCbCr + bounds clamp, descriptor swizzle + `swizzleKey` |
| `vayu_replay_f38=1` | `0` | `vayu_i27_f38=1` | `-12900` softening, `VTSessionSetProperties` hook, `Enable=false` + `anon-5` retry, arm64e PAC-safe islands |
| `vayu_replay_dirs=1` | `0` | `vayu_i27_f38=1` | `vayu_preboot` ensures `ReplayKit` & `DCIM/100APPLE` (`0755`, `501:501`) |
| `vayu_prefs27_f38=1` | `0` | `vayu_i27_f38=1` | Lock-free, PAC-safe Settings About fix (`vayu_about27_native_push=0` disables fallback) |
| `vayu_about27_mg_patch=1` | `0` | `vayu_i27_f38=1` | arm64e PAC-safe `MGGetBoolAnswer` prologue patch |

---

## Files & Verification

Directory: `/home/vlad/brawl2/f38-work/neon/n07_i27_replay_about/`
- `REPORT.md` — this report
- `apply_n07_i27_replay_about.py` — idempotent patcher (tested on `/tmp/n07_test/`: 27/27 applied on Pass 1, 27/27 skipped on Pass 2; refuses `ctx/` with rc=2)
- `vayu_metal27_planar_logic.h` — pure C11 bi-planar NV12/10-bit layout, alignment, bounds, and row-copy logic
- `vayu_replay_policy_f38.h` + `vayu_replay_enc.f38.m` — `libhakios-replay.f38.dylib` source
- `vayu_prefs27_f38_logic.h` + `vayu_libprefs27.f38.m` — `libhakios-prefs27.f38.dylib` source
- `test_n07_i27.c` + compiled binary `test_n07_i27`:
  - `gcc -std=c11 -Wall -Wextra -Werror -Wpedantic -O2 -I . test_n07_i27.c -o test_n07_i27 && ./test_n07_i27` -> **`105 checks, 0 failed`**
  - `-fsanitize=address,undefined` -> **`105 checks, 0 failed`**
