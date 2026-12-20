# n03 (f38) — iOS 16.5 App Store, FairPlay, Mescal, Apple ID & System Container Audit and Fixes

All new behaviors are strictly opt-in behind default-off (`=0`) boot arguments (`vayu_store_f38=1` umbrella + individual override flags), use native iOS mechanisms, and leave `ctx/` untouched.

---

## 1. Root-Cause Findings (from `live_logs/appstore_log.txt` & Source Audit)

### 1.1 Silent Total-Noop Bug: `kern.bootargs` 1024-byte `ENOMEM` Truncation (CRITICAL)
- On iOS 16.5 (`pack_i16_f37_triboot.py:63`), `kern.bootargs` is **~3,765 bytes** (near the 4095-byte limit).
- XNU `sysctl_string()` returns `-1` (`ENOMEM`) whenever the caller's buffer is smaller than the boot-arg string.
- Affected binaries:
  1. **`libhakios-mescal-full.dylib` (`f11b_store/vayu_libmescal.m:1844-1869`):** passed `char bootargs[1024]` to `sysctlbyname("kern.bootargs", ...)` -> `ENOMEM` -> wiped `bootargs[0] = '\0'` -> `g_policy.sapd == 0` -> **returned before installing a single hook in all 35 injected processes** (`appstored`, `AppStore`, `akd`, `accountsd`, `amsaccountsd`, `Weather`, etc.). Confirmed by zero `vayu-mescal[...]` log lines in `appstore_log.txt`.
  2. **`vayu_sapd_wrap` (`f11b_store/vayu_sapd_wrap.c:125`):** also used `char bootargs[1024]` -> `vayu_sapd_memlimit_mb()` returned `0` -> **never raised `sapd`'s jetsam limit from launchd's 6 MB InactiveHard default to 256 MB**, so jetsam kills `sapd` while mapping the 38 MB CoreFP assets.
  3. **`libhakios-appleid.dylib` / `libhakios-activation.dylib` (`f11b_compat/vayu_shim_support.h:39`):** used `char bootargs[4096]` (`size = 4095`), right on the 4095-byte cmdline cliff.
  4. **`init.c:63` (`boot_arg()`):** used `static char args[4096]`.
- **Additional compile/UB bug in `vayu_libmescal.m:1456`:** `vayu_hook_set_storefront_mt` was declared `static id` without a `return` statement while calling `void` `g_orig_set_storefront_mt` (fails `-Werror=return-type`). Fixed to `static void`.

### 1.2 FairPlay Dual-Injection Conflict & MIG 1200 / 1203 Analysis
- Live `kern.exec_inject` (`appstore_log.txt:20`, 1,864 B) injected **both**:
  - Group `[7]`: `/redwood/lib/libhakios.fairplay.dylib fairplayd.H2 mobileactivationd` (from `etc/inject.conf`)
  - Group `[14]`: `/redwood/lib/libhakios-fairplay.dylib fairplayd.H2 mobileactivationd appstored` (from `etc/inject.sapd.conf`)
- **What actually happened in `appstore_log.txt:87-112`:**
  - `libhakios.fairplay.dylib` loaded first in `fairplayd.H2`, entered legacy serve mode (`taking over the FairPlay service (serve mode)`), checked in to `com.apple.fairplayd` and `com.apple.fairplayd.versioned`, and blocked in its constructor loop — preventing `libhakios-fairplay.dylib` from running.
  - **What MIG 1200 and 1203 are:** Apple's FairPlay MIG subsystem (base 1200):
    - **MIG 1200** (complex message with OOL VM descriptors): FairPlay session/context/device-type/SAP call (triggered when `AppStore[336]` calls `_AMSFairPlayGetDeviceType` / FairPlay SAP).
    - **MIG 1203**: versioned FairPlay query (`com.apple.fairplayd.versioned` / `akd` / `amsaccountsd`).
  - **Why fast-fail `KERN_FAILURE` is intentional on `vayu`, and what was broken in the old serve loop:**
    - `vayu` has no `com_apple_driver_FairPlayIOKit` hardware; stock `fairplayd.H2` exits 0 in ~10 ms without replying, causing launchd to queue client Mach messages forever and hang `appstored`/`AppStore`/`akd` (`inject_store.c:106-113`, `refs/fairplay_serve.c:1-23`).
    - Fast-failing MIG 1200/1202/1203 with `KERN_FAILURE` unblocks AMS so `libhakios-mescal-full.dylib` + `libhakios-appleid.dylib` handle signing and device-type fallback cleanly.
    - However, the old serve loop (a) collided with `libhakios-fairplay.dylib`, (b) leaked complex OOL VM descriptors on MIG 1200/1202 by not calling `mach_msg_destroy(&req.Head)`, (c) did not fast-fail `com.apple.fairplayd.xpc`, and (d) risked Protobox trap 20 denial if using port sets.
- **Fix:**
  - `init.c` (`vayu_store_dedup=1`): when `sapd>=1` and `libhakios-fairplay.dylib` is loaded (and neither `vayu_fairplay_trace=1` nor `vayu_fairplay_env=1` is set), strip legacy `/redwood/lib/libhakios.fairplay.dylib` and narrow `libhakios-fairplay.dylib` targets to `fairplayd.H2` only.
  - `inject_fairplay.c` (`vayu_fairplay_serve=1`): clean direct per-port `mach_msg` worker threads (no port sets), `mach_msg_destroy(&req.Head)` OOL cleanup after clearing `msgh_local_port`/`msgh_remote_port`, `com.apple.fairplayd.xpc` fast-fail listener, and native passthrough if `com_apple_driver_FairPlayIOKit`/`AvpFairPlayDriver` is present.

### 1.3 SQLite `Error=10 (disk I/O error)` in `akd[238]` on `/private/var/containers/Data/System/<UUID>/Library/Caches/Cache.db`
- Live log (`appstore_log.txt:56-63, 95-96, 113-114`): `akd[238]` runs in `user/501` (`mobile`, uid `501`), while its container lives under `/private/var/containers/Data/System/<UUID>/` (created by `containermanagerd_system` running as `root`, uid `0`).
- **Root cause (exact same POSIX DAC mechanism as `bluetoothd` in `init.c:760-770` and `iconservicesagent` in `init.c:2557`):**
  - HakiOS uses `kern_minimac.c` (no enforcing MAC sandbox), so XNU applies standard POSIX DAC.
  - `containermanagerd_system` leaves `/private/var/containers/Data`, `/private/var/containers/Data/System`, `<UUID>`, `<UUID>/Library`, `<UUID>/Library/Caches`, `<UUID>/tmp` owned by `root:wheel` (`0:0`) or `nobody` (`-2`) with restrictive modes (`0700`/`0711`/`0000` or `0755 0:0`).
  - When `akd` (uid `501`) opens/creates `Cache.db`, `Cache.db-wal`, `Cache.db-shm`, `access()`/`open()` fails with `EACCES` (13), which SQLite maps to `SQLITE_IOERR_ACCESS` (`3338`, primary code **`10` = `SQLITE_IOERR` / "disk I/O error"**).
  - `init.c`'s existing `repair_system_groups()` only walked `/private/var/containers/Shared/SystemGroup/*/{Library,Library/Database}` and never touched `/private/var/containers/Data/System/*`, `Library/Caches`, `tmp`, or `/private/var/tmp`.
- **Two-layer native fix (`vayu_container_dac_fix=1`):**
  1. **Boot-time (`init.c` `repair_system_data_containers_f38()`):** repairs `/private/var/tmp` (`01777 0:0`), parent directories (`0755`), `/private/var/containers/Data/System/<UUID>` and `/private/var/containers/Shared/SystemGroup/<UUID>` (`Library`, `Library/Caches`, `Library/Preferences`, `Library/Database`, `tmp`, plus stale root/nobody `Cache.db{,-wal,-shm,-journal}`). **Strictly preserves** dedicated non-root/non-nobody system daemon UIDs (`_iconservices=276`, `_nsurlsessiond=242`, etc.) and leaves Apple's `0711` `com.apple.IconsCache` untouched.
  2. **Runtime (`inject.c` inside `containermanagerd` / `containermanagerd_system`):** opt-in `__DATA,__interpose` wrappers on `mkdir`, `chmod`, `chown` ensure newly created system/group container subdirs remain traversable/writable by `mobile` (`501:501 0755`) while keeping container root ownership and dedicated system UIDs intact.

### 1.4 Duplicate `libhakios-appleid.dylib`, Broken `mobileactivationd` Activation Injection, `sapd` Asset Path Mismatch, & `inject_store.c` Cookie Drop
1. **Duplicate `libhakios-appleid.dylib` (`appstore_log.txt:20`, groups `[16]` & `[18]`):** `etc/inject.sapd.conf` already listed `libhakios-appleid.dylib`, and `init.c:1854` (`inject_appleid_compat()`) appended it a second time without checking `inject_group_present()`. Fixed with `inject_group_present()` + full-table `vayu_inject_dedup_groups()`.
2. **False `libhakios-mad.dylib` conflict left `mobileactivationd` with NO activation shim (`appstore_log.txt:16, 19`):** `etc/inject.sapd.conf` only injected `libhakios-mad.dylib` into `appstored itunesstored AppStore` (NOT `mobileactivationd`), yet `init.c:1872` checked `inject_group_present(conf, "...libhakios-mad.dylib")` without checking its target list and therefore skipped `libhakios-activation.dylib`! Fixed via `vayu_inject_group_targets_prog(conf, ..., "mobileactivationd")`.
3. **`sapd` asset layout & jetsam mismatch (`init.c:2311-2365` vs `refs/src/main.rs:27` & `refs/src/assets.rs:87`):**
   - `i16` `init.c` `sapd_start()` only set `HOME=/private/var/hakios/share/sapd` without setting `SAPD_HOME`, without creating `Library/Caches/ipatool/sap/apple-assets-v2` symlinks, and without passing `VAYU_SAPD_MEMLIMIT_MB=256`.
   - Both Rust `sapd` (`cache_directory(Some(SAPD_HOME))`) and Go `ipatool` (`os.UserCacheDir()`) read `$SAPD_HOME/Library/Caches/ipatool/sap/apple-assets-v2/{CommerceCore,CommerceKit,CoreFP,CoreFP.icxs}`. Without `SAPD_HOME`, Rust `sapd` fell back to `$HOME/.cache/ipatool/sap/apple-assets-v2` (missing!).
   - Fixed in `init.c` (`sapd_start()`) and `vayu_sapd_wrap.c` under `vayu_sapd_home_fix=1`.
4. **`inject_store.c` cookie dropping (`inject_store.c:721, 1495`):** `new_addCookiesBlocking()` returned `NULL` (dropping signed-in Apple ID cookies) and `new_fpDeviceType()` returned `"REDWOOD-INJECTED-NOT-A-FAIRPLAY-DEVICE"`. Fixed under `vayu_store_native_cookies=1` to pass through cookies, return `nil` for FairPlay device type, and silence the 15s console-spam thread unless `vayu_store_debug=1`.

### 1.5 WeatherKit (`vayu_mescal_weather.m`) Compatibility with `libhakios-mescal-full.dylib`
- `vayu_mescal_weather.m` hooks class methods `+[AMSMescal signatureFromData:type:bag:error:]` and `+[AMSMescal signaturePromiseFromData:type:bag:]` (`long long type`), whereas `libhakios-mescal-full.dylib` previously hooked only instance methods (`AMSMescalSession`, `AMSMescalFairPlay`, `SSVFairPlaySAPSession`) — no selector collision, **but three real hazards**:
  1. On `sapd` HTTP 503 warm-up, `vayu_mescal_weather.m` waited 30s then fell back to Apple's implementation which entered `libhakios-mescal-full.dylib`'s `AMSMescalSession` for another 22s (52s stacked timeout).
  2. `vayu_mescal_weather.m` used `[NSURLSession sharedSession]` (proxy/cookie/cache deadlock risk), had no `_dyld_register_func_for_add_image` (missed lazy `AppleMediaServices` loads), and its `boot_arg()` lacked word-boundary checks (`no_vayu_weather_mescal=1` falsely matched) and last-wins semantics.
  3. `etc/inject.sapd.conf` omitted `weatherd` from `libhakios-mescal-full.dylib`.
- **Fix (`vayu_mescal_f38=1`):**
  - `vayu_libmescal.m` optionally hooks `+[AMSMescal signatureFromData:type:bag:error:]` and `+[AMSMescal signaturePromiseFromData:type:bag:]` (with `long long type`, thread-local `g_vayu_in_mescal_sign` reentrancy guard preventing stacked 22s retries, and `VAYU_MESCAL_F38_CLASS_HOOKED=1`).
  - `vayu_mescal_weather.m` switches to a dedicated ephemeral `NSURLSession`, adds `_dyld_register_func_for_add_image`, uses `vayu_f38_flag()` word-boundary parsing, and yields cleanly when `libhakios-mescal-full.dylib` already owns `+[AMSMescal ...]`.
  - `init.c` (`vayu_store_dedup=1`) ensures `weatherd` and `mobileactivationd` are present in `libhakios-mescal-full.dylib`'s targets.

---

## 2. Boot Arguments (All Default `=0`)

| Boot Argument | Default | Scope / Effect |
| --- | --- | --- |
| `vayu_store_f38=1` | `0` | Master umbrella enabling all 6 f38 App Store / Apple ID / FairPlay / Mescal / DAC fixes below |
| `vayu_store_dedup=0\|1` | `vayu_store_f38` | `init.c`: dedup `libhakios-appleid.dylib`, strip conflicting `libhakios.fairplay.dylib` when `sapd>=1`, narrow `libhakios-fairplay.dylib` to `fairplayd.H2`, fix `libhakios-mad.dylib` target check for `mobileactivationd`, ensure `weatherd`/`mobileactivationd` in Mescal group |
| `vayu_container_dac_fix=0\|1` | `vayu_store_f38` | `init.c` + `inject.c` (`containermanagerd*`): boot + runtime DAC repair for `/private/var/containers/Data/System/*`, `Shared/SystemGroup/*`, `Cache.db*`, `/private/var/tmp` |
| `vayu_sapd_home_fix=0\|1` | `vayu_store_f38` | `init.c` + `vayu_sapd_wrap.c`: stage `/private/var/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2` symlinks, set `SAPD_HOME` + `VAYU_SAPD_MEMLIMIT_MB=256`, 8 KB `kern.bootargs` |
| `vayu_mescal_f38=0\|1` | `vayu_store_f38` | `vayu_libmescal.m` + `vayu_shim_support.h` + `vayu_mescal_weather.m`: 8 KB `kern.bootargs`, `+[AMSMescal ...]` hooks (`long long type` + reentrancy guard), WeatherKit compat |
| `vayu_fairplay_serve=0\|1` | `vayu_store_f38` | `inject_fairplay.c`: direct per-port fast-fail MIG + `mach_msg_destroy()` OOL cleanup + `com.apple.fairplayd.xpc` fast-fail |
| `vayu_store_native_cookies=0\|1` | `vayu_store_f38` | `inject_store.c`: pass through AMS cookies, return `nil` for FairPlay device type, disable 15s console spam (unless `vayu_store_debug=1`) |

Recommended RAM-probe command line addition (on top of `sapd=2 sapd_buy=1 appleid_compat=1`):
```text
vayu_store_f38=1
```
For single-variable isolation, pass `vayu_store_f38=1 <flag>=0` or individual `<flag>=1` alone.

---

## 3. Deliverables & Verification

Files in `/home/vlad/brawl2/f38-work/neon/n03_i16_appstore/`:
- `vayu_store_f38_logic.h` — Freestanding C11/C++17 shared decision & string/DAC/policy logic.
- `apply_n03_appstore.py` — Idempotent patcher for `init.c`, `inject.c`, `inject_fairplay.c`, `inject_store.c`, `vayu_libmescal.m`, `vayu_sapd_wrap.c`, `vayu_shim_support.h`, `vayu_mescal_weather.m`.
- `test_n03_appstore.c` + compiled binary `test_n03_appstore` — C11 host unit test.
- `REPORT.md` — This report.

### Verification Executed
1. **Patcher + Idempotency on `/tmp/n03_test/`:**
   - Pass 1: 37/37 hunks `[OK]`, balanced braces verified.
   - Pass 2: 37/37 hunks `[SKIP]`, SHA-256 across all `.c/.m/.mm/.h` files byte-identical between Pass 1 and Pass 2.
2. **Compilation & Unit Tests (clang 22.1.8 via `python-zig cc`):**
   - `test_n03_appstore.c` (`-std=c11 -Wall -Wextra -Werror -pedantic -O2`): **123 checks, 0 failed**.
   - Patched `init.c` full freestanding `libmini` compile (`-ffreestanding -fno-builtin -Wall -Wextra -Werror -Wno-comment -Wno-unused-function -std=c11 -c`): **0 errors, 0 warnings** -> `/tmp/n03_test/init.o`.
   - `vayu_store_f38_logic.h` C++17 compile (`-std=c++17 -Wall -Wextra -Werror -c`): **0 errors, 0 warnings**.
   - Existing `f11b_store/test_mescal_logic.c` on patched tree: **269 checks, 0 failed**.
   - Existing `f11b_compat/tests/test_vayu_compat_logic.c` on patched tree: **103 checks, 0 failed**.
3. **`ctx/` integrity:** read-only throughout; zero files modified in `/home/vlad/brawl2/f38-work/ctx/`.
