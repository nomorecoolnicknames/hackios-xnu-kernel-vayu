# Round F42-04 Report — iOS 27 `launchd` PID 1 `111.8%` CPU Killer + `vayu_calm27=2` Exit-Pacing Expansion

**Target:** POCO X3 Pro (`vayu`, SM8150), XNU-12377 / iOS 27  
**Safety Policy:** 100% opt-in (`nbdroot_launchd_merge=1`, `vayu_calm27=2`, default `0`), zero physical phone touches, zero Codex runs, zero secrets, zero protected-daemon mutations.

---

## 1. Root Causes Fixed (Verified by R42-04)

| # | Root Cause | F42-04 Fix |
|---|---|---|
| **1** | `vayu_launchd_merge.c` (`vlm_merge_disabled_daemons`) only patched `/System/Library/xpc/launchd.plist`, NOT `/private/var/db/com.apple.xpc.launchd/disabled.plist` or `disabled.501.plist`, and only stripped `KeepAlive` + `MachServices` (leaving `RunAtLoad`, `LaunchEvents`, and `EnableTransactions` triggering respawns). | `vayu_launchd_merge.f42.c` + `vayu_launchd_merge_rules.f42.h`: strips all **5** trigger keys (`KeepAlive`, `MachServices`, `RunAtLoad`, `LaunchEvents`, `EnableTransactions`) + sets `Disabled=true` and `ThrottleInterval=300` in `launchd.plist` (with Label-scan fallback for non-standard keys), AND updates **BOTH** `/private/var/db/com.apple.xpc.launchd/disabled.plist` AND `disabled.501.plist` (creating if missing, plus any other `disabled.<uid>.plist`) with `<key>label</key><true/>` for all 16 disabled daemons while strictly forcing `com.apple.bluetoothd` and `com.apple.replayd` to `<false/>` (enabled). |
| **2** | `VLM_DISABLE_RULES[11]` included 2 bogus `.appex` paths (`PodcastsWidget`, `BooksWidgetExtension` — silently skipped) while missing proven iOS 27 crash/jetsam/amplification loopers (`terminusd`, `aonsensed`, `deviceaccessd`, `IOMFB_FDR_Loader`, `ReportCrash*`). | Removed the 2 bogus `.appex` entries, retained the 9 valid background loopers (`fileindexerd`, `linkd`, `icloudmailagent`, `duetexpertd`, `suggestd`, `proactiveeventtrackerd`, `siriknowledged`, `parsec-fbf`, `triald`), and added all **7** verified loopers (`com.apple.terminusd`, `com.apple.aonsensed`, `com.apple.deviceaccessd`, `com.apple.IOMFB_FDR_Loader`, `com.apple.ReportCrash`, `com.apple.ReportCrash.Root`, `com.apple.ReportCrashService`) = **16** entries, compile/runtime-verified 100% disjoint from all **38+ F41 + F42-04** protected core/UI/media/USB/overlay daemons. |
| **3** | `vayu_calm27=2` in `vayu_proclog.c` / `vayu_i27_perf_sleep_logic.h` rejected `!WIFSIGNALED(rv)` early, letting rapid non-zero `WIFEXITED` loops (`exit(1)`, `exit(78)` `EX_CONFIG`) spin `launchd` at 100%+ CPU. | Added `vayu_calm27_classify_wait_status()` and `vayu_calm27_record_exit_status()` in `vayu_i27_perf_sleep_logic.h`, and updated `vayu_proclog.c` + `kern_exit.c` (`proc_prepareexit`) so `vayu_calm27=2` paces BOTH fatal signals AND rapid non-zero `WIFEXITED` loops (`>= 4` exits with `WEXITSTATUS(rv) != 0` in 30 s -> `5/10/15 s` sleep in dying child's thread, zero `ENOEXEC` spin), while never pacing `exit(0)`, `SIGKILL`/`SIGTERM`, stopped processes, or protected daemons. |
| **4** | `VAYU_CALM27_MAX_SLEEPERS = 8` capped out at 8 sleeping daemons and returned `0 ms` for the 9th+, allowing overflow loopers to hammer `launchd`. | Raised `VAYU_CALM27_MAX_SLEEPERS` from **`8` -> `32`** (and `VAYU_CALM27_SLOTS` from **`32` -> `64`**) and moved `vayu_calm_f41_sleepers` increment inside `vayu_calm_mtx` to eliminate any TOCTOU race. |

---

## 2. Deliverables (`/home/vlad/brawl2/f42-work/f42_04_i27_launchd_cpu/`)

| File | Description |
|---|---|
| [vayu_launchd_merge_rules.f42.h](file:///home/vlad/brawl2/f42-work/f42_04_i27_launchd_cpu/vayu_launchd_merge_rules.f42.h) | Pure C11 declarative rules (`VLM_DISABLE_RULES[16]`, 5 stripped keys, `disabled.plist` + `disabled.501.plist` targets, `bluetoothd` `mobile:mobile` + `replayd` preservation, 54-entry protected comm/label/key guards, and `vlm_validate_rules()` self-validator). |
| [vayu_launchd_merge.f42.c](file:///home/vlad/brawl2/f42-work/f42_04_i27_launchd_cpu/vayu_launchd_merge.f42.c) | Arm64e CoreFoundation pre-PID-1 merger for `/private/bootstrap/bin/vayu_launchd_merge`: atomically updates `launchd.plist` (preserving `.stock` backup, `bluetoothd` as `mobile`, `replayd`, and `libprefs27.dylib` / `libwall27.dylib` / `libhakios-replay.dylib` overlays) and atomically syncs BOTH `disabled.plist` and `disabled.501.plist` (idempotent on 2nd run). |
| [vayu_i27_perf_sleep_logic.h](file:///home/vlad/brawl2/f42-work/f42_04_i27_launchd_cpu/vayu_i27_perf_sleep_logic.h) | Updated F42-04 shared C11/C++17 kernel logic header (preserving all F41 `fb_flip`, sleep/wake, `vsync`, `cpufreq`, and Adreno 640 Turbo v2 invariants while adding non-zero `WIFEXITED` exit pacing, `VAYU_CALM27_MAX_SLEEPERS = 32`, `VAYU_CALM27_SLOTS = 64`, 16-entry disable list, and expanded protected daemon list). |
| [apply_f42_04_i27_kernel.py](file:///home/vlad/brawl2/f42-work/f42_04_i27_launchd_cpu/apply_f42_04_i27_kernel.py) | Brace-checked, 2-pass idempotent XNU-12377 kernel patcher on top of `f41` updating `bsd/sys/vayu_i27_perf_sleep_logic.h`, `bsd/dev/vayu_proclog.c`, and `bsd/kern/kern_exit.c` (with `--check` and `--self-test`). |
| [test_f42_04.c](file:///home/vlad/brawl2/f42-work/f42_04_i27_launchd_cpu/test_f42_04.c) | Host C11 ASan + UBSan test suite compiling and running `vayu_launchd_merge.f42.c` directly on real temp `launchd.plist`, `disabled.plist`, `disabled.501.plist`, and `disabled.0.plist` files via an in-process XML-plist CoreFoundation test shim, plus protected-list safety, non-zero exit pacing, and 32-sleeper tests. |
| [REPORT.md](file:///home/vlad/brawl2/f42-work/f42_04_i27_launchd_cpu/REPORT.md) | This report. |

---

## 3. Build & Apply Commands

```sh
# 1. Build /private/bootstrap/bin/vayu_launchd_merge on macbuild (arm64e PAC-safe)
SDK=$(xcrun --sdk iphoneos --show-sdk-path)
clang -arch arm64e -fno-ptrauth-returns -O2 -Wall -Wextra -Werror \
      -miphoneos-version-min=16.0 -isysroot "$SDK" \
      -framework CoreFoundation \
      -I . vayu_launchd_merge.f42.c -o vayu_launchd_merge
codesign -f -s - vayu_launchd_merge

# 2. Apply F42-04 kernel patcher to vayu-shared XNU-12377 (on top of F41-06)
python3 apply_f42_04_i27_kernel.py --xnu /path/to/vayu-shared
```

---

## 4. Verification Results

1. **Host C11 ASan + UBSan Unit Tests** (`python-zig cc -std=c11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -I . test_f42_04.c -o test_f42_04 && ./test_f42_04`):
   - **`[F42-04 TEST] 2191 PASS, 0 FAIL`** (0 compiler warnings, 0 ASan/UBSan leaks or errors).
   - Verified live 2-pass idempotency on `launchd.plist`, `disabled.plist`, `disabled.501.plist`, and `disabled.0.plist`; all 16 loopers disabled + 5 trigger keys stripped; `bluetoothd` (`mobile:mobile`) and `replayd` strictly `<false/>` (enabled); `libprefs27.dylib` / `libwall27.dylib` / `libhakios-replay.dylib` overlays preserved; `exit(1)` / `exit(78)` paced (`5/10/15 s`); `exit(0)` and all protected daemons untouched; 32 concurrent sleepers active, 33rd cleanly capped.
2. **Host C++17 Header Compilation Check** (`python-zig c++ -std=c++17 -O2 -Wall -Wextra -Werror` on `vayu_i27_perf_sleep_logic.h`):
   - **`PASS`** (0 warnings, 0 errors — safe for XNU C++ drivers `SweetFramebuffer.cpp` / `SweetPlatformExpert.cpp`).
3. **2-Pass Kernel Patcher Self-Test** (`python3 apply_f42_04_i27_kernel.py --self-test`):
   - **Pass 1:** `3/3 files updated` (`bsd/sys/vayu_i27_perf_sleep_logic.h`, `bsd/dev/vayu_proclog.c`, `bsd/kern/kern_exit.c`), all brace-checked (`delta == 0`).
   - **Pass 2:** `0/3 files changed` (byte-for-byte identical), `py_compile PASS`.
4. **Standalone Brace Balance & Safety Scan:**
   - All 4 C/H files brace-balanced (`delta == 0`); zero secrets / forbidden code; zero phone touches.
