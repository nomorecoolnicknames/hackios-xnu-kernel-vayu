# macOS 13.4 HakiOS (f38) — Flagship Upgrade Report (POCO X3 Pro / vayu, SM8150)

All deliverables live under `/home/vlad/brawl2/f38-work/neon/n10_mac13_full/`. Every change is **strictly opt-in** behind default-off (`=0`) boot arguments (`vayu_mac_f38=1` umbrella + individual flags, where any explicit `flag=0` overrides the umbrella). Partition layout `sda35@3686399` is **untouched**, and PMIC writes (`vayu_chg_enable=1`) are **never** auto-enabled by the umbrella.

---

## 1. Critical Bugs Found During Audit of `mac13_k/`

1. **Camera instant session kill (`vayu_camera.c`):** `cam_fake_last_read` was stamped *before* `src->start(s, ...)`. On real hardware (IMX582/S5K3T2/OV8856), GDSC + camcc PLL0 + RPMh rails + 300+ I2C register writes take >1000 ms (`CAM_FAKE_IDLE_MS`). On the very first iteration of the capture loop, `cam_fake_ms() - cam_fake_last_read > 1000` fired immediately, producing the exact failure captured in `live_logs/live_cam_repro.txt` (`session stopped (nobody reads): 0 frames made, 0 frames given, 0 reads`).
   - **Fix (`vayu_cam_idle_fix=1`):** Refresh `cam_fake_last_read` under `cam_fake_lock` immediately *after* `src->start()` succeeds and on `open()`, plus guard against unsigned subtraction underflow (`now_ms > cam_fake_last_read`).
2. **Dead/recursive charger init (`hakios.battery.c`):** `vayu_chg_init()` (the safer USBIN-only charger with `hakios_battery_quiesce()` restore) was accidentally placed inside `chg_alarm_stage()` (dead code unless called, and recursive thread-spawn hazard if ever called), while `hakios_battery_init()` unconditionally started the older `charge_init()`.
   - **Fix (`vayu_chg_sdp_cap=1` with explicit `vayu_chg_enable=1`):** Removed `vayu_chg_init()` from `chg_alarm_stage()`, wired `hakios_battery_init()` to select `vayu_chg_init()` when `vayu_chg_sdp_cap=1`, and added a protective 500 mA cap on pure USB SDP ports (`(apsd & 0x01) != 0 && (apsd & 0x0c) == 0`) so USB CDC-ECM never browns out on PC hosts while DCP/CDP chargers still raise to `vayu_chg_max_ma` (default 900 mA).
3. **52× over-long touch CPU boost (`vayu_cpufreq.c`):** `hakios_touch_idle_abs()` returns 19.2 MHz `mach_absolute_time` ticks, which `governor_sample()` compared directly against nanoseconds (`300 * NSEC_PER_MSEC`), holding all clusters at max clocks for ~15.6 s per tap.
   - **Fix (`cpufreq_touch_boost_fix=1`):** Convert `touch_boost_ms * NSEC_PER_MSEC` via `nanoseconds_to_absolutetime()`.
4. **`mac13_k` ABI & link-safety fixes:**
   - `vayu_rsc_tcs_lock("cpufreq")` in `mac13_k/vayu_pas.h` returns `bool` (unlike `i16_k`'s enum) — preserved exact `mac13_k` ABI in `ddr_apply_vote()`.
   - `vayu_wifi_awdl.c` ported from `i16_k` called `vayu_scan_tx_frame_vdev(..., 0)` — adapted to `mac13_k`'s `vayu_scan_tx_frame(..., true)`.
   - `vayu_vsync_grid()` added directly in `mac13_k/vayu_vsync.c` so `vayu_nvt.c` (`vayu_fps_fix2=1`) locks onto the hardware INTF1 120 Hz grid without requiring an external `hakios_fb_vsync_grid()` symbol from `MiniIOMobileFramebuffer.cpp`.

---

## 2. Five Flagship Pillars Implemented

### A. USB Self-Heal (`f37b`) — `vayu_usbnet.h`, `vayu_usbnet.c`, `vayu_usbnet_ecm.c`
- `vayu_usb_stable=1`: SM8150 DWC3 quirks (`GUCTL1.TX_IPGAP_LINECHECK_DIS`, permanent clear of `SUSPHY`/`ENBLSLPM`, `DCFG.LPMCAP=0`, `DCTL` HIRD/LPM/U1U2 cleared), priority 92 thread (`BASEPRI_PREEMPT`), safe EP0 SETUP arming (never overwrites live `CONTROL_SETUP` TRB or issues `ENDTRANSFER(rsc=0)`).
- `usb_idle_ms=5` strictly maintained while plugged (`vbus=1`) so host `SET_CONFIGURATION #1` never times out.
- `usb_unplugged_ms=200` strictly gated on `!usb_vbus_present()` (PM8150B SPMI `0x213:0x10` bit 4 == 0) to drop idle wakeups to 5 Hz outdoors.
- `vayu_usbnet_ecm_is_configured()` exported and required alongside `DCFG.DEVADDR != 0` in `usb_recovery_poll()`: if `SET_ADDRESS` succeeds but `SET_CONFIGURATION #1` fails (`error -71`), DWC3 automatically performs a 300 ms D+ detach + `CSFTRST` + exponential backoff (3 s -> 16 s, max 5 tries, disarmed immediately if cable removed).

### B. Power & Thermal (`f37b`) — `vayu_cpufreq.h/.c`, `vayu_display_power.c`, `vayu_pas.h/.c`, `hakios.battery.c`, `vayu_adreno.c`
- `cpu_suspend=2` (recommended on macOS 13.4 cmdline for PSCI deep core idle, already verified in `live_logs/live_cam_repro.txt`).
- `vayu_l3_low=1` (rests L3 at row 0 / 300 MHz instead of boot row 13 / 1536 MHz) + `vayu_l3_hyst=1` (drops immediately, 500 ms hysteresis before raising back to top).
- `vayu_ddr_off_vote=4096` (screen-off DDR vote 16383 -> 4096, deferred until `uptime >= 90 s` so boot/modem bring-up stays full-speed).
- `vayu_glink_idle_ms=10` (25 ms when display off; strictly deferred until `uptime >= 90 s` and `idle_passes >= 100`, with atomic `tx_seq` instant wakeup).
- `vayu_cpufreq_display()` wired automatically via `vayu_display_power.c` (`vayu_display_power_state` + `vayu_display_power_wake`).
- `cpufreq_touch_boost_fix=1`, `vayu_gpu_idle=1`, and `vayu_chg_sdp_cap=1` (protective 500 mA cap on pure SDP when `vayu_chg_enable=1` is explicitly passed).

### C. Wi-Fi Roaming + AWDL (`awdl0`) + Bluetooth AirDrop Bridge
- **Wi-Fi (`vayu_wifi_scan/sta/net/wmi/htc_connect`):** `vayu_wifi_roam_fix=1` (stale BSSID pruning on re-scan, `EV_ROAM` beacon-miss / `EV_VDEV_STOPPED` / `EV_PEER_STA_KICKOUT` handling, `>= 8` consecutive HTT TX failures with `>= 3000 ms` no RX triggers link-down, `sta_power(0)` leaves active link), `vayu_wifi_reconn=1` (auto-rejoin saved SSID with `vayu_wifi_out_save=1` 180 s screen-off backoff + instant wake on display-on), `vayu_wifi_ps=1`, `vayu_wifi_poll_idle_ms=20`.
- **AWDL (`vayu_wifi_awdl.h/.c` + `hakios.wlan.cpp`):** Software `awdl0` virtual interface (MTU 1484, IPv6 link-local `fe80::`, PSF/MIF Action Frames on social channels 6/44/149, master election up to 16 peers, AWDL LLC/SNAP data encap/decap) + `IO80211P2PInterface` (`IO80211InterfaceRole = "AWDL"`) in IORegistry for macOS `sharingd` / Finder AirDrop.
- **Bluetooth `0xfce9` -> Legacy LE Adv Bridge (`vayu_bt_adv_bridge.h` + `vayu_bt.c`):** `vayu_bt_adv_bridge=1` intercepts Broadcom `0xfce9` (standard sub-opcodes `0x01`..`0x05` + live-captured Apple Continuity/AirDrop sub-opcodes `0x32`, `0x35`, `0x1e`), extracts Apple Manufacturer Specific AD (`0xFF 0x4C 0x00`), emits real HCI 4.0 legacy commands (`0x2005`, `0x2006`, `0x2008`, `0x2009`, `0x200a`) to WCN3990, hides their controller Command Completes on RX, and replies to `bluetoothd` with a status-0 empty-body CC. Wired in `mkjobs-macos.py` (`aqua-f38` profile) alongside `libbt_mac_kc.dylib`, `BT_HCI_TRANSPORT=H4:POSIX:com.apple.uart.sk.bluetooth,115200`, `sharingd`, and `mDNSResponder`.

### D. Metal / 120 Hz Smoothness & Touch-Trackpad UX Audit
- **Kernel GPU fairness & selective cache flush (`hakios.gpu.cpp` + `vayu_gpu_fair.h`):** `vayu_gpu_fair_ms=30` caps background Metal apps to 1 in-flight submission while `WindowServer` / `backboardd` / `SpringBoard` never wait; `vayu_gpu_sel_flush=1` skips redundant `dc cvac` flushes on unchanged read-only buffers (`MSM_BO_GPU_READONLY` or `MSM_SUBMIT_BO_READ`-only).
- **ARM64 NEON separable blur (`vayu_metal_neon_blur.h` + `HakiosMetalCA.m`):** `vayu_metal_neon_blur=1` intercepts shared-storage RGBA8/BGRA8 CoreAnimation/MPS blur compute dispatches and runs an O(1)-per-pixel 3-pass separable NEON box blur (`uint32x4_t` horizontal + 4-pixel-wide `uint16x8_t` vertical). Measured on aarch64 host (`640x360`, `r=4`): **1.32 ms for 3 passes** vs **14.16 ms for 1-pass naive 2D** (**10.7×** vs 1-pass / **~32×** vs 3-pass naive 2D), bit-exact with scalar reference.
- **120 Hz & Touch-Trackpad UX Audit:**
  - `fb_120=1` + `fb_120_idle=1` (already tracked via `hakios_touch_idle_abs()` in `hakios.input.c`) gives 120 Hz active refresh and drops to idle cadence when untouched.
  - `vayu_fps_fix2=1` (ported to `mac13_k/vayu_nvt.c` + `vayu_vsync.c`) aligns 240 Hz Novatek touch reads onto the hardware INTF1 120 Hz grid (`frame / 8` = 1.04 ms phase offset), eliminating touch-vs-scanout beat jitter.
  - `hakios.input.c` delivers touch coordinates through `vayu_hid_post()` (cropped accurately under `fb_fit=1` via `hakios_display_crop[6]`) to `VayuHID`, and `HAKIOS_KEY_DOWN`/`UP` directly to `VayuHIDKeyboard` (`macos_app_compat=1`). Recommended cmdline pair: `fb_120=1 fb_120_idle=1 vayu_fps_fix2=1 touch_hz=240 fb_threads=4 fb_queue=3 metal_ubwc_rt=1`.

### E. Native Camera (CoreMediaIO / `VDCAssistant`) & App Store (`sapd=2`)
- **Camera:** `vayu_cam_idle_fix=1` fixes `/dev/hakios-camera` streaming; `vayu_mac_cmio_bridge.c` provides the opt-in (`vayu_mac_cmio=1`) CoreMediaIO DAL plugin (`/Library/CoreMediaIO/Plug-Ins/DAL/HakiosCamera.plugin`) publishing all 3 vayu sensors (IMX582 Rear, S5K3T2 Front, OV8856 Ultrawide) directly to macOS `AVFoundation` / `VDCAssistant` / Photo Booth / FaceTime / Safari WebRTC without requiring signed System Extension entitlements.
- **App Store (`sapd=2`):** Patched `i16_sapd/f11b_store/build-store.sh` to emit native `arm64-apple-macos13.4` slices (`out/macos13/vayu_sapd_wrap` + `libhakios-mescal-full.dylib`), patched `vayu_mescal_logic.h` so `TARGET_OS_OSX` defaults `sapd_compat=0` (preventing iOS-16 `externalVersionId` downgrades on macOS 13.4 apps), and wired `com.hakios.sapd` + `DYLD_INSERT_LIBRARIES=/redwood/lib/libhakios-mescal-full.dylib` for `appstored`, `storeaccountd`, `akd`, and `amsaccountsd` in `mkjobs-macos.py` (`aqua-f38`).

---

## 3. Boot-Args Reference (All Default `=0` / Opt-In)

| Boot-arg | Default | Under `vayu_mac_f38=1` | Scope / Effect |
| --- | --- | --- | --- |
| `vayu_mac_f38=1` | `0` | Master umbrella | Enables all safe software f38 features below (never enables PMIC writes) |
| `vayu_usb_stable=1` | `0` | `1` | SM8150 DWC3 quirks, safe EP0, prio 92, auto detach+CSFTRST on `DEVADDR && !cfg` |
| `vayu_usb_idle_ms=N` | `5` | `5` | Plugged USB poll interval (5..200 ms; stays 5 ms while plugged) |
| `vayu_usb_unplugged_ms=N` | `0` | `200` | Unplugged USB poll interval strictly when `!usb_vbus_present()` |
| `cpu_suspend=2` | `0` | *(cmdline)* | PSCI deep idle on secondary cores (explicit cmdline flag) |
| `vayu_l3_low=1` | `0` | `1` | L3 rest row 0 (300 MHz) instead of boot row 13 (1536 MHz) |
| `vayu_l3_hyst=1` | `0` | `1` | L3 immediate drop, 500 ms upward hysteresis |
| `vayu_ddr_off_vote=N` | `0` | `4096` | Screen-off DDR bandwidth vote (armed only after `uptime >= 90 s`) |
| `vayu_glink_idle_ms=N` | `0` | `10` | GLINK idle sleep (10 ms on / 25 ms off; guarded by `uptime >= 90 s && idle_passes >= 100`) |
| `cpufreq_touch_boost_fix=1` | `0` | `1` | Fix 19.2 MHz ticks vs ns bug in touch CPU boost hold |
| `vayu_chg_sdp_cap=1` | `0` | `1` | Protective 500 mA cap on pure USB SDP (only acts when explicit `vayu_chg_enable=1` is passed) |
| `vayu_gpu_idle=1` | `0` | `1` | Adreno idle clock down-vote after 500 ms inactivity |
| `vayu_wifi_roam_fix=1` | `0` | `1` | Stale BSSID prune, ROAM/kickout/VDEV_STOP handling, >=8 HTT TX fail dead-link detect |
| `vayu_wifi_reconn=1` | `0` | `1` | Auto-rejoin saved SSID after link loss |
| `vayu_wifi_ps=1` | `0` | `1` | WMI STA power-save mode |
| `vayu_wifi_out_save=1` | `0` | `1` | 180 s screen-off reconnect backoff + AWDL quiet when display off |
| `vayu_wifi_poll_idle_ms=N` | `0` | `20` | HTC idle poll step (20 ms on / 50 ms off unlinked) |
| `vayu_wifi_awdl=1` | `0` | `1` | Software `awdl0` interface + `IO80211P2PInterface` for Finder AirDrop |
| `vayu_bt_adv_bridge=1` | `0` | `1` | Translate Broadcom `0xfce9` -> legacy HCI `0x2005/0x2006/0x2008/0x2009/0x200a` |
| `vayu_gpu_fair_ms=N` | `0` | `30` | Adreno fair-share pacing (ms); `WindowServer` always exempt |
| `vayu_gpu_sel_flush=1` | `0` | `1` | Selective cache flush skipping unchanged read-only buffers |
| `vayu_metal_neon_blur=1` | `0` | `1` | ARM64 NEON separable 3-pass blur fast path in `HakiosMetalCA.m` |
| `vayu_fps_fix2=1` | `0` | `1` | Lock Novatek 240 Hz touch polling onto hardware INTF1 120 Hz grid |
| `vayu_cam_idle_fix=1` | `0` | `1` | Fix `cam_fake_last_read` timeout killing camera sessions during sensor bring-up |
| `vayu_mac_cmio=1` | `0` | `1` | Publish vayu cameras via macOS CoreMediaIO DAL plugin |
| `sapd=2` | `0` | *(cmdline)* | Enable on-device SAP signer + `libhakios-mescal-full.dylib` (macOS slice) |
| `macos_profile=aqua-f38` | `aqua` | *(cmdline)* | Opt-in launchd profile with `bluetoothd` (`libbt_mac_kc.dylib`), `sharingd`, `VDCAssistant`, `sapd` |

---

## 4. Verification Summary

1. **Patcher idempotency & syntax check on `/tmp/n10_test/`:**
   - Pass 1 applied cleanly across all 24 patched files + 5 newly installed files (zero brace mismatches, zero touches to `ctx/` or `sda35@3686399`).
   - Pass 2 skipped 100% of edits and SHA-256 checksums across `/tmp/n10_test` matched Pass 1 **byte-for-byte** (`diff -u` exit 0).
   - `python3 -m py_compile /tmp/n10_test/mac13_ul/mkjobs-macos.py` and `bash -n /tmp/n10_test/sapd/build-store.sh` passed.
   - Upstream `test_mescal_logic.c` compiled against patched `vayu_mescal_logic.h`: **269 checks, 0 failed**.
2. **Host C11 unit test (`test_n10_mac13.c`):**
   - Compiled cleanly on native `aarch64` with `gcc 16.2.0 -std=c11 -Wall -Wextra -Werror -O2`.
   - Result: **201 checks, 0 failures** (covering umbrella/override/PMIC safety, USB VBUS/recovery, GLINK/DDR 90 s warmup, L3 500 ms hysteresis, touch boost 19.2 MHz fix, SDP 500 mA cap, Wi-Fi TX dead-link, live `0xfce9` AirDrop hex vectors + RX CC hiding, `vayu_gpu_fair` + selective flush, bit-exact NEON vs scalar blur + 10.7×/32× benchmark, camera `cam_fake_last_read` + CMIO enumeration + macOS `sapd=2` policy).

---

## 5. Files Produced

- `/home/vlad/brawl2/f38-work/neon/n10_mac13_full/REPORT.md`
- `/home/vlad/brawl2/f38-work/neon/n10_mac13_full/apply_n10_mac13.py`
- `/home/vlad/brawl2/f38-work/neon/n10_mac13_full/test_n10_mac13.c`
- `/home/vlad/brawl2/f38-work/neon/n10_mac13_full/test_n10_mac13` (compiled aarch64 binary)
- `/home/vlad/brawl2/f38-work/neon/n10_mac13_full/vayu_mac_f38_logic.h`
- `/home/vlad/brawl2/f38-work/neon/n10_mac13_full/vayu_bt_adv_bridge.h`
- `/home/vlad/brawl2/f38-work/neon/n10_mac13_full/vayu_metal_neon_blur.h`
- `/home/vlad/brawl2/f38-work/neon/n10_mac13_full/vayu_mac_cmio_bridge.c`
