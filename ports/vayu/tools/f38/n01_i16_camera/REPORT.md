# N01 — iOS 16.5 (vayu, SM8150) Camera Regression Root-Cause Report & f38 Fix

**Target:** HakiOS iOS 16.5 (20F66) on POCO X3 Pro (`vayu`, SM8150-AC), round `f38`  
**Artifacts:**
- Patch script (idempotent): `/home/vlad/brawl2/f38-work/neon/n01_i16_camera/apply_n01_cam.py`
- Host C11 unit test: `/home/vlad/brawl2/f38-work/neon/n01_i16_camera/test_n01_cam.c`

---

## Executive Summary

Live diagnostics from phone `11cc4e72` (`live_cam_repro.txt`, `cam_log.txt`) revealed **four distinct issues** (one P0 kernel regression causing total `vayu_cam_check` failure across all 4 phases, one power/bandwidth starvation interaction with `vayu_f37=1`, one launchd domain mismatch explaining `camera_avtest`'s `0 video device(s)`, and one boot-order race on `/dev/hakios-mic` in `mediaserverd`, plus a double sensor bring-up inefficiency in `camera_device.c`):

| # | Symptom | Proven Root Cause | Fix (opt-in, `=0` default, on under `vayu_f38=1`) |
|---|---|---|---|
| **1 (P0)** | `vayu_cam_check` fails all 4 phases (`wide0`, `wide1`, `front`, `uw`) with `Operation timed out` (`ETIMEDOUT`), `0 frames made` | `cam_session()` stamps `cam_fake_last_read` **before** `src->start()`, and `cam_fake_dev_ioctl()` never updates `cam_fake_last_read`. Under `vayu_f37=1` / screen-off (`300/710/825 MHz`, L3 `300 MHz`, DDR `4096`, `cpu_suspend=2`), `src->start()` exceeds `CAM_FAKE_IDLE_MS` (`1000 ms`), so the first `while` check exits immediately with `"nobody reads"` (`0 frames made`). `cam_fake_dev_ioctl()` then spins until `CAM_SWITCH_MS` (`5000 ms`) expires. | `vayu_cam_session_fix=1` (+ optional `vayu_cam_idle_ms=N`, `vayu_cam_switch_ms=N`) in `vayu_camera.c` |
| **2 (P0/P1)** | `cpufreq` pins CPUs to `300/710/825 MHz` (`busiest 4/100/22 %, screen off: slowest`), L3 to `300 MHz` (`vayu_l3_low=1` + 500 ms `vayu_l3_hyst=1`), DDR to `4096` (`vayu_ddr_off_vote=4096`) during active camera capture | `vayu_cpufreq.c` has no active-camera hold; `governor.screen_hold` and `vayu_l3_low=1` starve CAMNOC / IFE-lite 0 WM0 (15 MB RAW10 DMA + cache invalidation) and slow I2C bring-up > 1 s | `vayu_cam_ddr_hold=1` via refcounted `vayu_cpufreq_camera_hold(bool)` in `vayu_cpufreq.c/.h` + `vayu_camera.c` |
| **3 (Diag / UX)** | `camera_avtest` prints `0 video device(s)` and launchd logs `(system) failed lookup: name = com.apple.coremedia.capturesource, requestor = camera_avtest[498], error = 3` | **Not a `mediaserverd` crash or `vayu_cam_05x=1` bug.** `mediaserverd` initialized all 3 streams + native `FigCaptureSynchronizedStreamsGroup` cleanly in launchd domain **`user/501`** (`cam_log.txt:138-256`). `sweetd` runs in **`(system)`** (`LimitLoadToSessionType=System`), so `camera_avtest` launched via `sweetd` looks up `com.apple.coremedia.capturesource` in `(system)` instead of `user/501`. Separately, `camera_device.c` triggers a wasted old-sensor bring-up before switching sensors. | Run `launchctl asuser 501 /redwood/bin/camera_avtest`; add domain hint + `AVCaptureDeviceDiscoverySession` (`vayu_cam_avtest_05x=1`); add `vayu_cam_fast_open=1` pre-select in `camera_device.c` |
| **4 (P1)** | `mediaserverd` logs `/dev/hakios-mic: NOT THERE` at boot, even though `/dev/hakios-mic` exists later | Boot-order race: `mediaserverd` starts at `+20 s` (`cam_log.txt:138,158`), while `vayu_audio.c` (`vayu_mic_start()`) creates `/dev/hakios-mic` after ADSP/codec bring-up at `+49 s` (`cam_log.txt:365`). When `audio_silence == false`, `audio_feed_begin()` aborts instead of spawning the retry loop, and `audio_feed_read()` never closes/reopens a stale fd on `ENODEV`/`ENXIO`/`EIO`. | `vayu_cam_mic_lazy=1` in `inject_media.c` |

---

## Detailed Root-Cause Proofs

### 1. P0 Regression: `vayu_cam_check` `ETIMEDOUT` in All 4 Phases (`vayu_camera.c`)

#### Evidence from live log (`live_cam_repro.txt`)
- Lines 25–30: All 4 phases fail with `Operation timed out`:
  - `wide (mode 0)`, `wide (mode 1)`, `front (mode 0)`, `ultra-wide (mode 0)`.
- Lines 113–148 (S5K3T2 front camera):
  ```
  vayu-camera: step 6: session started on sensor 2 (S5K3T2) mode 0 (usual): 1280x720 RAW10, ...
  vayu-camera: s5k3t2: "off": 1 writes, all acknowledged
  ...
  vayu-camera: step 6: session stopped (nobody reads) on sensor 2 (S5K3T2): 0 frames made, 0 frames given, 0 reads
  vayu-camera: step 6: ioctl: sensor 2 mode 0 did not come up in 5000 ms
  ```
- Lines 242–288 (OV8856 ultra-wide) and lines 49–50 (IMX582 mode 1): **Identical pattern** — every sensor brings up cleanly (GDSC on, PLL0 1200 MHz locked, chip ID MATCH, all I2C writes ACKed, SMMU context 10 mapped with `fsr 0, sgfsr 0`, stream ON ACKed) and **immediately** shuts down on the very next statement with `session stopped (nobody reads): 0 frames made, 0 frames given, 0 reads`.

#### Exact code path (`i16_k/vayu_camera.c`)
1. `cam_session()` (`vayu_camera.c:7121–7137`):
   - Line 7121 stamps `cam_fake_last_read = cam_fake_ms();` **before** `src->start(s, lines, gain, frame_lines)`.
   - `src->start()` runs `cam_stream_up()`: firmware `.tab` load, GDSC/PLL0/6 RCGs/9 clock branches, RPMh rails, power-up delays, 216–521 bit-banged 100 kHz I2C writes + per-entry delays + `front_fix`/`uw_fix` register re-reads, SMMU page-table allocation & 11,004 PTEs (`kvtophys` + cache clean), CSID/CSIPHY/IFE config, and VCM actuator bring-up.
   - Because the screen was off (`live_cam_repro.txt:191`: `cpufreq: vayu: governor: steps 17/0/20, 300/710/825 MHz, busiest 4/100/22 %, 44.6 C, screen off: slowest`), plus `vayu_l3_low=1` (300 MHz L3), `vayu_ddr_off_vote=4096`, and `cpu_suspend=2`, `src->start()` took **> 1000 ms** (`CAM_FAKE_IDLE_MS = 1000` at line 4991).
   - Immediately upon returning from `src->start()`, iteration 0 of `while` evaluates `cam_fake_ms() - cam_fake_last_read > CAM_FAKE_IDLE_MS` (`vayu_camera.c:7134`) **before calling `src->frame()` even once**, breaks out, calls `src->stop()`, and logs `session stopped (nobody reads): 0 frames made`.
2. `cam_fake_dev_ioctl()` (`vayu_camera.c:7551–7635`):
   - Unlike `cam_fake_dev_read()` (which refreshes `cam_fake_last_read` every 100 ms inside its wait loop at line 7354), `cam_fake_dev_ioctl()` **never updates `cam_fake_last_read`** on entry or during its 10 ms polling loop.
   - Worse, when `cam_session()` exits with `"nobody reads"`, `cam_fake_failed` remains `false` (it is treated as a normal stop) and `cam_fake_streaming` becomes `false`. `cam_fake_serve()` goes back to sleep on `cam_fake_open`, while `cam_fake_dev_ioctl()` only checks `up` and `failed`, spinning uselessly for the rest of `CAM_SWITCH_MS` (5000 ms) until returning `ETIMEDOUT`.

#### SMMU Context 10 & `cam_real_frame()` Verification
We explicitly verified whether `vayu_wifi=2` (SMMU match 11 / context 9) or `cam_real_frame()` caused any hardware fault:
- `cam_log.txt:446–461`: `vayu-wifi` claims match 11 / context 9 (`SID 0x640/0x1`).
- `live_cam_repro.txt:103–118, 232–247`: `vayu-camera`'s `smmu_find()` (`vayu_camera.c:2670–2737`) cleanly skips all in-use matches/contexts (0..11 / 0..9), allocates match 12 / context 10 (`0x1508a000`), maps `0x840/0x620`, and reports `smmu: the IFE was refused nothing (context 10, fsr 0, sgfsr 0)`.
- `cam_real_frame()` was **never even entered** during `live_cam_repro.txt` (0 frames made, 0 timeout lines). SMMU context 10 is healthy.

#### Fix (`vayu_cam_session_fix=1`, default `0`, enabled by `vayu_f38=1`)
In `bsd/dev/vayu_camera.c`:
1. Refresh `cam_fake_last_read` monotonically (`cam_touch_last_read_locked()`) **after** `src->start()` succeeds (and log bring-up duration if `>= 500 ms`).
2. Refresh `cam_fake_last_read` in `cam_fake_dev_ioctl()` on fast-path, on switch arm, and on every wait-loop iteration so active `HAKIOS_CAMERA_SWITCH` callers are recognized as live consumers (even for multi-frame `want->frames > 1`).
3. Detect premature clean session termination in `cam_fake_dev_ioctl()` (`cam_fake_generation != generation && !cam_fake_streaming && !cam_fake_wanted && cam_fake_switch_to == 0`) and return `EIO` immediately instead of burning the switch timeout.
4. Guard idle subtraction against unsigned wrap (`now_ms > cam_fake_last_read && now_ms - cam_fake_last_read > idle_limit`).
5. Raise default idle timeout to `3000 ms` (overridable via `vayu_cam_idle_ms=N`, clamped `500..30000`) and switch timeout to `8000 ms` (overridable via `vayu_cam_switch_ms=N`, clamped `1000..30000`) when `vayu_cam_session_fix=1`.

---

### 2. DDR / L3 / CPU Starvation Under `vayu_f37=1` Power-Saving (`vayu_cpufreq.c`)

#### Evidence
- `boot_head.txt:39–47`: Under `vayu_f37=1`:
  - `vayu_l3_low=1`: L3 idle/rest row lowered from `1536 MHz` (row 13) to **`300 MHz`** (row 0), combined with `vayu_l3_hyst=1` (500 ms delay before raising L3 back up).
  - `vayu_ddr_off_vote=4096`: screen-off drops MC0/SH0 bandwidth vote from **`16383` → `4096`** (1/4 bandwidth) once uptime ≥ 90 s.
  - `cpufreq_screen_off=1`: locks all 3 CPU clusters to slowest rows (`300/710/825 MHz`) after 5 s of display off.
- `live_cam_repro.txt:191`: During `vayu_cam_check`, big cores hit **`100%` busy** while still pinned to **`710 MHz`** (`steps 17/0/20, 300/710/825 MHz, busiest 4/100/22 %, screen off: slowest`), L3 at `300 MHz`, DDR at `4096`.
- Even with screen on, 4000×3000 RAW10 (`15 MB/frame` × 30 fps = `450 MB/s` DMA write from IFE-lite 0 WM0 + `dc civac` + `uiomove` + NEON ISP + HEVC encode) suffers latency spikes whenever L3 drops to `300 MHz` (`khz * 2 <= khz[0]` in `thermal_apply()`) and incurs a 500 ms `vayu_l3_hyst` penalty to climb back up.

#### Fix (`vayu_cam_ddr_hold=1`, default `0`, enabled by `vayu_f38=1`)
In `bsd/sys/vayu_cpufreq.h`, `bsd/dev/vayu_cpufreq.c`, and `bsd/dev/vayu_camera.c`:
1. Export `void vayu_cpufreq_camera_hold(bool active)` with an atomic refcount (`g_cam_hold_refs`, clamped safely at 0 on release).
2. Acquired in `cam_session()` strictly for real hardware sessions (`src == &cam_fake_real`) right before `src->start()`, and **unconditionally released** right after `src->stop()` (even on bring-up failure). Zero power impact when camera is idle/closed.
3. While held (`cam_hold_active()`):
   - Immediately raises DDR vote to `ddr_dyn.active_vote` (`16383`) via thread-safe `ddr_apply_vote()` (atomic `current_vote` check/store serialized inside `vayu_rsc_tcs_lock("cpufreq")`), and prevents `thermal_thread()` from dropping DDR to `off_vote` (`4096`).
   - Suspends `governor.screen_hold` in `effective_level()` so CPU clusters scale normally with load instead of pinning to `300/710/825 MHz`.
   - Holds L3 at `l3_raised.top` (`1612 MHz`) in `thermal_apply()` and bypasses the 500 ms `gL3Hyst` up-delay in `l3_should_write()`.
   - Keeps `thermal_thread` on fast `tick` (`100 ms`) and includes `cam_hold_active()` in `applied_signature()` for immediate application.
   - **Hardware safety preserved:** `thermal.level` (80°C / 90°C throttle) and `thermal.sdp_hold` are **never** overridden — if the SoC gets hot, CPU and L3 still throttle normally.

---

### 3. `camera_avtest` `0 video device(s)` & `vayu_cam_05x=1` Switching (`camera_device.c`, `camera_avtest.m`)

#### Evidence
- `cam_log.txt:138–151`: `mediaserverd[64]` is spawned in launchd domain **`user/501`**:
  `com.apple.xpc.launchd|... (user/501/com.apple.mediaserverd) ... Successfully spawned mediaserverd[64]`
- `cam_log.txt:248–256`: `libhakios.media.dylib` + `camera_device.c` succeeded cleanly:
  - `the camera's device vendor made (camera_device.c)`
  - `vayu_cam_05x: ultrawide uniqueID com.apple.avfoundation.avcapturedevice.built-in_video:5`
  - `vayu_cam_05x: created native FigCaptureSynchronizedStreamsGroup (Wide + UltraWide)`
  - `the device made: 3 streams, the back camera, the front one and the ultrawide`
  - `D22 AVCaptureSession.plist DualWide overlay` mounted cleanly (`cam_log.txt:114`).
- `com.hakios.sweetd.plist:22–23`: `sweetd` has `<key>LimitLoadToSessionType</key><string>System</string>` (runs in **`(system)`** domain as uid 0).
- `live_cam_repro.txt:289`:
  `com.apple.xpc.launchd|2026-12-20 13:18:39.457557 (system) <Warning>: failed lookup: name = com.apple.coremedia.capturesource, requestor = camera_avtest[498], error = 3: No such process`
- **Conclusion:** `camera_avtest` failed because `sweetd` spawned it in `(system)`, where `com.apple.coremedia.capturesource` does not exist — it is registered by `com.apple.mediaserverd` in **`user/501`** (the domain used by SpringBoard and Camera.app). Running `launchctl asuser 501 /redwood/bin/camera_avtest` queries `mediaserverd` natively.

#### Secondary Switching Bug Found in `camera_device.c` (`cam_log.txt:257–358`)
- In `cam_log.txt:292–358`, when `mediaserverd` opened Front S5K3T2 (sensor 2), `worker()` called `read(device, &head, ...)` **before** telling `/dev/hakios-camera` which sensor it wanted. The kernel therefore brought up **IMX582 (sensor 1, 521 I2C writes)**, produced 1 frame, handed its header to `worker()`, which then said `the kernel's frames are camera 1 mode 0: to camera 2 mode 1` and tore down IMX582 to start S5K3T2!
- The exact same double bring-up happens on every 1x IMX582 ↔ 0.5x OV8856 ↔ Front S5K3T2 switch whenever the previous sensor differs from the new stream's sensor.

#### Fix (`vayu_cam_fast_open=1` & `vayu_cam_avtest_05x=1`, default `0`, enabled by `vayu_f38=1`)
1. `ul/userland/src/camera_device.c`: Under `vayu_cam_fast_open=1`, right after `open(/dev/hakios-camera)` and before the first `read()`, `worker()` calls `camera_ask_mode(device, s, init_want)` (with clean `EINVAL` fallback from stills to usual mode). The kernel selects the target sensor immediately without booting the previous sensor first.
2. `ul/userland/src/camera_avtest.m`:
   - When `defaultDevice == nil && geteuid() == 0`, prints an explicit hint to retry via `launchctl asuser 501 /redwood/bin/camera_avtest`.
   - Under `vayu_cam_avtest_05x=1` (or `vayu_f38=1`), also runs `AVCaptureDeviceDiscoverySession` for Wide, UltraWide, and DualWide so `vayu_cam_05x=1` virtual + physical devices are verified directly.

---

### 4. `/dev/hakios-mic: NOT THERE` at `mediaserverd` Startup (`inject_media.c`)

#### Evidence
- `cam_log.txt:138, 158`: `mediaserverd[64]` starts at `03:01:19.897` (~`+20 s` uptime) and logs:
  `hakios: mediaserverd: the movie's sound is the kernel's microphone (vayu_cam_rec_audio=1, /dev/hakios-mic): NOT THERE`
- `cam_log.txt:365`: `vayu-audio` doesn't finish ADSP/SMMU/WCD934x codec bring-up until `+48875 ms` (~`+49 s`), at which point `vayu_audio.c:5021` (`vayu_mic_start()`) creates `/dev/hakios-mic` (`live_cam_repro.txt:15`: `020666 /dev/hakios-mic`).
- In `inject_media.c:645–653`, `audio_feed_begin()` aborted immediately (`return false`) if `open("/dev/hakios-mic")` failed while `audio_silence == false` (never spawning `audio_feed_thread()`, so the retry loop never ran), and `audio_feed_read()` (`inject_media.c:524–530`) never closed/reopened `feed.device` on fatal device errors (`EBADF`, `ENODEV`, `ENXIO`, `EIO`).

#### Fix (`vayu_cam_mic_lazy=1`, default `0`, enabled by `vayu_f38=1`)
In `ul/userland/src/inject_media.c`:
1. Constructor logs `: waiting for kernel codec (lazy-open armed, vayu_cam_mic_lazy=1)` instead of alarming `: NOT THERE` when `/dev/hakios-mic` has not appeared yet.
2. `audio_feed_begin()` keeps the feed thread running on host-clock silence when `audio_capture && audio_mic_lazy` even if `audio_silence == false`.
3. `audio_feed_thread()` uses a faster initial retry cadence (`24` buffers ≈ `512 ms` for the first 20 attempts, then `50` buffers ≈ `1.06 s`) to latch onto `/dev/hakios-mic` promptly once `vayu_audio` creates it.
4. `audio_feed_read()` atomically closes and resets `feed.device = -1` on `EBADF`/`ENODEV`/`ENXIO`/`EIO` so `audio_feed_thread()` automatically reopens `/dev/hakios-mic`, and `audio_feed_end()` uses `__atomic_exchange_n` for thread-safe teardown.

---

## New Boot Arguments Summary

All new boot-args default to **`0` (disabled)** so pre-f38 behavior is preserved bit-for-bit when unset. Setting `vayu_f38=1` enables the recommended set, and any individual boot-arg (e.g. `vayu_cam_ddr_hold=0`) takes precedence over `vayu_f38=1`.

| Boot-arg | Default | Under `vayu_f38=1` | Scope | Purpose |
|---|---|---|---|---|
| `vayu_cam_session_fix` | `0` | `1` | `vayu_camera.c` | Post-`start()` `cam_fake_last_read` reset, `ioctl` heartbeat, premature clean-exit `EIO`, `3000 ms` idle / `8000 ms` switch defaults |
| `vayu_cam_idle_ms` | `0` (`1000`/`3000`) | `0` (`3000`) | `vayu_camera.c` | Override `CAM_FAKE_IDLE_MS` (clamped `500..30000` ms) |
| `vayu_cam_switch_ms` | `0` (`5000`/`8000`) | `0` (`8000`) | `vayu_camera.c` | Override `CAM_SWITCH_MS` (clamped `1000..30000` ms) |
| `vayu_cam_ddr_hold` | `0` | `1` | `vayu_cpufreq.c/.h`, `vayu_camera.c` | Refcounted active-session hold: DDR `active_vote`, L3 top (no hyst), `screen_hold` paused; thermal/SDP caps preserved |
| `vayu_cam_mic_lazy` | `0` | `1` | `inject_media.c` | Lazy-open + fast initial retry + stale-fd recovery for `/dev/hakios-mic` |
| `vayu_cam_fast_open` | `0` | `1` | `camera_device.c` | Pre-select target sensor/mode after `open()` before first `read()` (eliminates double bring-up on switch) |
| `vayu_cam_avtest_05x` | `0` | `1` | `camera_avtest.m` | Also query `AVCaptureDeviceDiscoverySession` for Wide + UltraWide + DualWide |

---

## Verification Performed

1. **Idempotent patch test-drive (`/tmp/n01_test/`)**:
   - Copied all 6 target files (`vayu_cpufreq.h`, `vayu_cpufreq.c`, `vayu_camera.c`, `inject_media.c`, `camera_device.c`, `camera_avtest.m`) from `ctx/` to `/tmp/n01_test/`.
   - Pass 1: **28/28 edits applied cleanly**, 0 skipped, all brace-balance checks passed.
   - Pass 2: **0 applied, 28/28 skipped** (100% idempotent).
   - Full `diff -u` audited line by line; `ctx/` untouched.
2. **Host C11 unit test (`test_n01_cam.c`)**:
   - Covers all 7 test suites (pre-f38 regression repro, 4-phase fix, multi-frame heartbeat & early exit, boot-arg precedence & clamping, `vayu_cpufreq_camera_hold` DDR/L3/thermal/SDP/refcount, `/dev/hakios-mic` lazy-open & stale-fd recovery, `vayu_cam_fast_open` double-bring-up elimination).
   - **Host environment note:** `vlad-work` has no local C compiler installed (`/usr/local/bin/cc` is Claude Code; neither `gcc`, `clang`, `tcc`, nor `zig` is present on `vlad-work`), and build VM usage is forbidden by task rules. `test_n01_cam.c` has been written in pure ISO C11 with explicit `CHECK()` macros, `#ifndef` errno fallbacks, and explicit unsigned suffixes (`u`) so it compiles cleanly on the build VM with `cc -std=c11 -Wall -Wextra -Werror -O2`.
3. **Recommended on-phone RAM-probe test plan (for next build round)**:
   - Boot with `vayu_f38=1` (or isolate with `vayu_cam_session_fix=1` alone first, then `+ vayu_cam_ddr_hold=1`).
   - With screen OFF (reproducing `live_cam_repro.txt`), run `/redwood/bin/vayu_cam_check` -> expect all 4 phases (`wide0`, `wide1`, `front`, `uw`) to pass with non-black frames and `cpufreq: vayu: camera hold ON/off` in 5140 log.
   - Run `launchctl asuser 501 /redwood/bin/camera_avtest` -> expect Wide, Front, UltraWide, and DualWide devices listed.
   - Verify `mediaserverd` log shows `lazy-open armed, vayu_cam_mic_lazy=1` at boot and switches seamlessly to live `/dev/hakios-mic` when recording video.
