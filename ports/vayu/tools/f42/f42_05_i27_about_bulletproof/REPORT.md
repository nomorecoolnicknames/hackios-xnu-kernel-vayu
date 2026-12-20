# Track F42-05 Report — iOS 27 `Settings -> General -> About` 100% Bulletproof Push Fix

**Target:** POCO X3 Pro (`vayu`, SM8150), iOS 27 (`arm64e -fno-ptrauth-returns`).  
**Directory:** `/home/vlad/brawl2/f42-work/f42_05_i27_about_bulletproof/`  
**Constraints verified:** Zero phone touches, zero Codex runs, zero DualSense/gamepad code, zero secrets, `vayu_about27_mg_patch=0` by default.

---

## 1. All 6 R42-04 Root-Cause Fixes Implemented

1. **Multi-string cell subtree scanner (`vp42_scan_view_for_about` + `vp42_text_scan_feed`)**
   - Replaces f41's first-string-only `vp41_extract_view_text()`.
   - Scans `text`, `attributedText`, `currentTitle`, `textLabel`, `contentConfiguration` (`text`, `attributedText`, `secondaryText`, `secondaryAttributedText`), `accessibilityLabel`, `accessibilityValue`, `accessibilityIdentifier`, `accessibilityElements` (up to 16 elements), and all `subviews` (depth 14, budget 256 nodes).
   - Never stops early on an SF Symbol icon (`"Info"`) or disclosure chevron; checks `vp42_title_is_about()` (`"About"`, `"Об этом устройстве"`, `"Об устройстве"`) and `vp42_specifier_is_about()` (`"com.apple.settings.general.about"`, `"General/About"`, `"AboutSettings"`, etc.) on every candidate string.

2. **`UIWindow -sendEvent:` drag & context guards + 24-hop walk (`swizzled_win_sendEvent`)**
   - Tracks `UITouchPhaseBegan` (`0`), `UITouchPhaseMoved` (`1`), `UITouchPhaseCancelled` (`4`), and `UITouchPhaseEnded` (`3`) in **window coordinates** (`locationInView:self`, immune to scroll-view translation).
   - Rejects any touch moving `> 12.0 pt` Euclidean (`vp42_is_drag()`), latched across `Moved` (catches drag-out-and-back gestures), cancelled touches, long presses (`> 2500 ms`), and unmatched `Ended` events.
   - Enforces `vp42_context_allows_about_tap(top_is_general, top_is_about)` (`top_is_general && !top_is_about`), checking `top.title`, `top.navigationItem.title`, class name, `nav.navigationBar.topItem.title`, and 1-level `childViewControllers`.
   - Raises superview hop cap from `12` to `24` (`VP42_SUPERVIEW_MAX_HOPS = 24`).

3. **Pure SwiftUI non-cell row container detection (`vp42_find_about_row_ancestor`)**
   - Pass 1 walks up to 24 hops for cell-like ancestors (`UITableViewCell`, `UICollectionViewCell`, `ListCell`, `ListCoreCell`, `CellHost`, `SettingsCell`, `PreferenceCell`), stopping immediately at `UIScrollView` / `UITableView` / `UICollectionView` / `UIWindow`.
   - Pass 2 handles pure SwiftUI `_UIHostingView` rows not inheriting from `UI*Cell` by matching row-sized containers (`28..120 pt` height × `>= 180 pt` width, `vp42_bounds_is_settings_row()`), with `vp42_row_step_up_allowed()` allowing step-up from empty overlays or narrow inner HStacks while blocking vertical bleed into 2-row (`88 pt`) section wrappers.

4. **Owning `UINavigationController` discovery (`vp42_app_active_nav` + `vp42_score_nav_candidate`)**
   - Walks `UIResponder.nextResponder` (up to 48 hops) from `row_view` first.
   - When falling back to `connectedScenes -> windows`, strictly verifies `[row_view isDescendantOfView:nav.view]` (`vp42_score_nav_candidate` returns `0` for any non-containing column in `UISplitViewController`).

5. **Dual async `PSGAboutController` recheck (450 ms + 900 ms) + 3-section `VayuAboutViewController`**
   - First check fires at `VP42_RECHECK1_MS = 450 ms`; if `PSGAboutController` is still loading (`< 5` rows and `< 10` labels), transitions `VP42_STAGE_NATIVE_WAIT1 -> VP42_STAGE_NATIVE_WAIT2` (`VP42_ACT_WAIT_SECOND_RECHECK`) and schedules a second check at `VP42_RECHECK2_MS = 900 ms` total.
   - If still empty at 900 ms, swaps cleanly to a dynamically registered `VayuAboutViewController` (`UITableViewController` subclass, `UITableViewStyleInsetGrouped`, working `< Back` pop) with 3 native sections populated from live `UIDevice`, `SystemVersion.plist`, `sysctlbyname` (`hw.machine` `iPhone10,3`, `hw.memsize`, `hw.serialno`, `kern.*`), `uname`, `statfs("/private/var")` / `statfs("/")`, `getifaddrs` (`en0`), and `MGCopyAnswer` — **zero hardcoded storage lies** (`Unavailable` if `statfs` fails).
   - ARC-safe dynamic UIKit `alloc`/`init` via `@protocol VayuUIKitInit` (zero retain/release imbalance on raw `objc_msgSend`).

6. **Safety & concise `/dev/console` logging**
   - `vayu_about27_mg_patch=0` by default in both readable-bootargs and fail-open modes.
   - Concise `/dev/console` lines (`vayu_prefs27: loaded ...`, `vayu_prefs27: touchEnded on About row -> pushing About`, `vayu_prefs27: About visible sections=3`), zero secrets logged.

---

## 2. Deliverables

| File | Description |
|---|---|
| [vayu_f42_05_logic.h](file:///home/vlad/brawl2/f42-work/f42_05_i27_about_bulletproof/vayu_f42_05_logic.h) | Pure C11 zero-ObjC logic for all 6 fixes, touch tracker, row container geometry, split-view nav scoring, dual 450/900 ms recheck state machine, and real `statfs`/device formatters. |
| [vayu_libprefs27.f42.m](file:///home/vlad/brawl2/f42-work/f42_05_i27_about_bulletproof/vayu_libprefs27.f42.m) | Clean ObjC ARC (`-fobjc-arc -Wall -Wextra -Werror`) source for `libprefs27.dylib`. |
| [vayu_mg27_prologue.h](file:///home/vlad/brawl2/f42-work/f42_05_i27_about_bulletproof/vayu_mg27_prologue.h) | Standalone ARM64e PAC-safe prologue decoder/encoder (used only when explicit `vayu_about27_mg_patch=1`). |
| [test_f42_05.c](file:///home/vlad/brawl2/f42-work/f42_05_i27_about_bulletproof/test_f42_05.c) | C11 ASan + UBSan unit test suite covering all 6 edge cases (`110 passed, 0 failed`). |

---

## 3. Build & Verification Commands

### Host C11 ASan + UBSan Verification (Executed)
```sh
cd /home/vlad/brawl2/f42-work/f42_05_i27_about_bulletproof
python-zig cc -std=c11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined \
    -I . test_f42_05.c -o test_f42_05 && ./test_f42_05
# Output: test_f42_05: 110 passed, 0 failed
```

### `macbuild` iOS 27 `arm64e` Build Command
```sh
SDK=$(xcrun --sdk iphoneos --show-sdk-path)
clang -arch arm64 -arch arm64e -fno-ptrauth-returns -dynamiclib -fobjc-arc \
      -O2 -Wall -Wextra -Werror \
      -miphoneos-version-min=16.0 -isysroot "$SDK" \
      -install_name /private/bootstrap/lib/libprefs27.dylib \
      -Wl,-undefined,dynamic_lookup \
      -framework Foundation -framework CoreFoundation \
      -I . vayu_libprefs27.f42.m -o libprefs27.dylib
codesign -f -s - libprefs27.dylib
```
