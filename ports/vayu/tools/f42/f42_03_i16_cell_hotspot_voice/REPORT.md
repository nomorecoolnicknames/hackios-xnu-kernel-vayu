# Track F42-03 Report — iOS 16.5 Cellular Data / IPA Banner + Hotspot `bootpd` + Calls Edge Cases + `i16-f42` Cmdline Hygiene & `MiRemote.f41` Packaging

All deliverables live strictly inside `/home/vlad/brawl2/f42-work/f42_03_i16_cell_hotspot_voice/`. Zero physical devices (`gunwest`) or live trees were touched; zero DualSense/gamepad code; zero secrets. All new kernel/userland behavior stays strictly opt-in (default `0`) with explicit `=0` override precedence.

---

## Deliverables

1. [`vayu_f42_03_logic.h`](file:///home/vlad/brawl2/f42-work/f42_03_i16_cell_hotspot_voice/vayu_f42_03_logic.h) — Freestanding pure C11 logic (zero allocations, zero stdio/stdlib deps) for IPA runtime status banner + `flt_lift` policy, VoLTE vs MegaFon CSFB audio path selection + `vayu_voice_f41` audio/voice flag resolution, `apphangd` explicit dial error detection, and hotspot `bootpd` / `MobileInternetSharing` runtime re-enable FSM + XML `disabled.plist` sanitizer.
2. [`apply_f42_03_kernel.py`](file:///home/vlad/brawl2/f42-work/f42_03_i16_cell_hotspot_voice/apply_f42_03_kernel.py) — Brace-checked (`{}`, `()`, `[]`), 2-pass idempotent patcher for `i16-f12/tree` on top of `f41` (`bsd/dev/vayu_ipa_data.c`, `bsd/dev/vayu_audio.c`, `bsd/dev/vayu_voice.c` + `bsd/sys/vayu_f42_03_logic.h`; plus `--ipa-file` mode verified on `i27_k` and `mac13_k` `vayu_ipa_data.c`).
3. [`apply_f42_03_userland.py`](file:///home/vlad/brawl2/f42-work/f42_03_i16_cell_hotspot_voice/apply_f42_03_userland.py) — Brace-checked, 2-pass idempotent patcher for `i16-f12/ul/userland/src/` on top of `f41` (`apphangd.m`, `ctshimd.m` + `vayu_f42_03_logic.h`).
4. [`test_f42_03.c`](file:///home/vlad/brawl2/f42-work/f42_03_i16_cell_hotspot_voice/test_f42_03.c) + compiled binary `test_f42_03` — C11 `-Wall -Wextra -Werror -fsanitize=address,undefined` host test suite (**74 PASS, 0 FAIL**).
5. [`REPORT.md`](file:///home/vlad/brawl2/f42-work/f42_03_i16_cell_hotspot_voice/REPORT.md) — This report.

---

## Exact Root Causes & Fixes

### 1. IPA Runtime Status Banner & `vayu_ipa_flt_lift` Protection (`vayu_ipa_data.c`)
- **Root Cause:** `vayu_ipa_data.c:2627` (`i16`), `i27_k/vayu_ipa_data.c:1994`, and `mac13_k/vayu_ipa_data.c:2599` unconditionally printed `"vayu-ipa-data: GSI/tables READY; runtime modem filter rules still fail closed; no internet claim\n"` even when `vayu_ipa_filter_accept=1` and `vayu_ipa_qmi_vendor_acks=1` were active. In addition, an unexpected optional vendor QMI filter message could call `vayu_ipa_data_filter_error()` and permanently latch `filter_failed = true; ready = false` unless `vayu_ipa_flt_lift=1` was also passed.
- **Fix (`apply_f42_03_kernel.py` + `vayu_f42_03_logic.h`):**
  - `vayu_f42_ipa_resolve_flt_lift()` defaults `flt_lift=1` when `vayu_cell_failover=1` (opt-in, default `0`) so optional vendor QMI filter messages are counted/logged without poisoning `ready = false`. Explicit `vayu_ipa_flt_lift=0` always wins; default with both unset remains `0` (fail-closed).
  - `vayu_f42_ipa_format_banner()` formats an accurate runtime banner reporting `filter_accept`, `vendor_acks`, `flt_lift`, and `filter_failed` (`ACCEPTED` when `filter_accept=1 && vendor_acks=1`, `LIFTED` when `flt_lift=1`, `filter_failed=1` if closed, `fail closed` otherwise).
  - Verified on `i16_k`, `i27_k` (`--ipa-file`), and `mac13_k` (`--ipa-file`).

### 2. `ap1` Hotspot `bootpd` Runtime Re-Enable (`ctshimd.m`)
- **Root Cause:** Live log `cell_calls_hotspot_log.txt:100` showed `com.apple.xpc.launchd (user/501) <Notice>: Disabling service com.apple.bootpd` at runtime *after* `init.c` had already cleared `Disabled` in `/private/var/db/com.apple.xpc.launchd/disabled.plist` at boot. Because `launchd` tracks both `disabled.plist` (`system`) and `disabled.501.plist` (`user/501`) plus in-memory disabled state, a runtime disable prevented `misd` from starting DHCP (`bootpd`) when Personal Hotspot asserted.
- **Fix (`apply_f42_03_userland.py` + `vayu_f42_03_logic.h`):**
  - Strictly gated behind `g_hotspot_fix` (`vayu_hotspot_fix=1` / `vayu_f38=1` / `vayu_f41_conn=1`; explicit `vayu_hotspot_fix=0` disables it).
  - `tether_guard_bootpd_async()` runs on a dedicated serial background queue (never blocking XPC) on `tether_handle_set()` assert and during `poll_state` while asserted.
  - Driven by `vayu_f42_bootpd_guard_step()` (immediate on rising edges of `asserted`, `wan_ready`, or `bridge_up && !bootpd_running`; 10 s cooldown on steady-state recovery):
    1. Clears `<true/>` -> `<false/>` for `com.apple.bootpd` and `com.apple.MobileInternetSharing` in **both** `/private/var/db/com.apple.xpc.launchd/disabled.plist` and `/private/var/db/com.apple.xpc.launchd/disabled.501.plist` via freestanding `vayu_f42_plist_clear_disabled_buf()` (safely rejects binary `bplist00` and preserves all other keys such as `com.apple.dhcp6d`).
    2. Runs native `launchctl enable` on `system/com.apple.bootpd`, `user/501/com.apple.bootpd`, `system/com.apple.MobileInternetSharing`, and `user/501/com.apple.MobileInternetSharing`.
    3. Ensures `net.inet.ip.forwarding = 1`.
    4. Checks `bootpd` liveness via `sysctl(CTL_KERN, KERN_PROC, KERN_PROC_ALL)` and runs `launchctl kickstart -p system/com.apple.bootpd` if `bridge100`/`bridge0` is UP and `bootpd` is not running.

### 3. `apphangd` / `vayu_voice` / `vayu_audio` 3 Edge Cases
1. **`apphangd.m` hardcoded `explicit_dial_err=false` (`apply_f41_04_i16_userland.py:449-452`):**
   - **Fix:** Added `dial_write_err`, `saw_modem_call`, `dial_record_gen`, and `have_dial_gen` to `g_call`. `native_dial()` snapshots pre-dial `record.generation`, flags `dial_write_err = YES` on `voice_write_line()` failure, and clears flags on a clean new dial. `call_apply()` sets `saw_modem_call = YES` once the modem reports the call. On the kernel side (`vayu_voice.c`), `VOICE_JOB_DIAL` refusal bumps `voice.record_generation++` and `voice.record_ms = now_ms()` under `vayu_voice_f41=1 && vayu_voice_real=1`. `vayu_f42_apphang_should_end_call()` ends immediately on any of those 3 explicit signals (zero 12 s hang) while preserving the full 12,000 ms CSFB grace window during genuine LTE->UMTS/GSM fallback.
2. **VoLTE vs MegaFon CSFB audio path (`vayu_street_net_power_logic.h:489-505`):**
   - **Root Cause:** `vayu_f41_voice_select_audio_path()` had `if (voice_f41 && call_type_arg == 1U) return 3U;` which forced CS path `3` even when a genuine VoLTE call reached `CONVERSATION` or `HOLD` on `LTE` without `VOICE_IP` tagging.
   - **Fix:** `vayu_f42_voice_select_audio_path()` **always** returns VoLTE path `2` for `call_type == VOICE_IP (0x02)` OR genuine active VoLTE (`volte_active` / `mode == LTE && (state == CONVERSATION || state == HOLD)`) OR explicit VoLTE dial (`call_type_arg == 2`), while keeping CS path `3` for MegaFon CSFB (`mode != LTE`, or LTE setup/origination/alerting when `call_type != VOICE_IP && call_type_arg != 2`).
3. **`vayu_voice_f41=1` wiring in `vayu_audio.c:7218-7256` and `vayu_voice.c`:**
   - **Verified & reinforced:** `apply_f42_03_kernel.py` unifies all four `vayu_audio.c` flags (`call_mic_share=1`, `call_route_arg=1`, `call_route_fb=1`, `call_audio_fast_stop=1`) through `vayu_f42_audio_resolve_voice_flags()` (with explicit `=0` overrides always winning) and logs a single confirmation line when `vayu_voice_f41=1` is active. In `vayu_voice.c`, `vayu_voice_f41=1` also wires `voice.route_fix_arg=1` (overridable by `vayu_voice_route_fix=0`) alongside `nolist_arg=1` and `bind_fix_arg=1`.

---

## Verification Results

1. **Freestanding C11 check** (`python3 -m ziglang cc -std=c11 -ffreestanding -O2 -Wall -Wextra -Werror`):
   - `vayu_f42_03_logic.h`: **`FREESTANDING CHECK: PASS`** (0 warnings, 0 errors).
2. **Host C11 ASan + UBSan test suite** (`python3 -m ziglang cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined`):
   - `./test_f42_03`: **`test_f42_03: 74 PASS, 0 FAIL`** (0 warnings, 0 ASan/UBSan findings).
3. **2-Pass Idempotency & Brace-Balance Verification** (chained offline on temp copies of `i16_k` + `i16_ul` with `f38 n05` -> `f39 m08` -> `f41-04` -> `f41-09` -> `f42-03`):
   - `apply_f42_03_kernel.py --tree`: Pass 1 **`applied=11 skipped=0`**, Pass 2 **`applied=0 skipped=11`** (all `{}`/`()`/`[]` balanced).
   - `apply_f42_03_userland.py --ul-src`: Pass 1 **`applied=12 skipped=0`**, Pass 2 **`applied=0 skipped=12`** (all `{}`/`()`/`[]` balanced).
   - `apply_f42_03_kernel.py --ipa-file`:
     - `i27_k/vayu_ipa_data.c`: Pass 1 `applied=3 skipped=0`, Pass 2 `applied=0 skipped=3`.
     - `mac13_k/vayu_ipa_data.c`: Pass 1 `applied=5 skipped=0`, Pass 2 `applied=0 skipped=5`.

---

## `i16-f42` Boot-Args Hygiene (`3772 / 4095 B`, **323 B headroom**)

### Audit Findings
- **Keep `vayu_f37=1` (10 B):** Audited across all `i16_k` + `i16_ul` files — `vayu_f37=1` has **29** call sites including Touch ID (`vayu_fp.c`, `vayu_fp_ta.c` `ta_gf_min_tpl=18`, `MiniAppleKeyStore.cpp` `bioBfuOk=1`, `passcoded.m`, `vayu_biod.c`), Wi-Fi (`vayu_wifi_rsn.c`, `vayu_wifi_net.c`), and cellular watch (`vayu_cell_data.c`). Stripping it in `f40`/`f40c` caused regressions; keep it!
- **Keep `vayu_fp_gf_real=1` (17 B)** (directly checked by `vayu_scm.c:83` and `vayu_biod.c:1614`) and **`vayu_sdp_slow=0` (16 B)** (needed on USB camera testing <50% battery).
- **Exact source-verified redundant/diagnostic drops (0 behavioral regression):**

| Removed Token | Bytes Saved | Source-Verified Reason |
|---|---:|---|
| `vayu_ipa_dl_rules=1` | 20 B | Read-only diagnostic `[cell174]` (`vayu_ipa_data.c:2428`) |
| `vayu_ipa_dl_rules_relbase=1` | 28 B | Read-only diagnostic `[cell175]` (`vayu_ipa_data.c:2426`) |
| `vayu_fp_ta_no_assign=1` | 22 B | 100% implied by `vayu_f20=1` (`vayu_fp_ta.c:351`) |
| `vayu_hotspot=1` | 15 B | 100% implied by `vayu_net_f15=1` / `vayu_f38=1` / `vayu_f41_conn=1` (`init.c:3330`) |
| `vayu_wifi_ap=1` | 15 B | 100% implied by `vayu_f38=1` / `vayu_f41_conn=1` (`vayu_wifi.c:5156`, `vayu_wifi_ap.c:1808`) |
| `vayu_wifi_awdl=1` | 17 B | 100% implied by `vayu_f41_conn=1` (`vayu_wifi_awdl.c:230` via `f41-09`) |
| `vayu_blastdoor=1` | 17 B | 100% implied by `vayu_f38=1` (`kern_minimac.c` via `n05`) |
| `vayu_cell_lte=1` | 16 B | 100% subsumed by `vayu_wds=1` (`vayu_cell_data.c:1906`, `vayu_cell.c:1433`) |
| `vayu_voice_route_fix=1` | 23 B | 100% implied by `vayu_voice_f41=1` (`vayu_voice.c` via `f42-03`) |
| `usbnet_log=1` | 13 B | Debug-only USB ECM log thread (`vayu_usbnet_ecm.c:2072`) |
| *(also drop if present from f41)* `vayu_f39_net=1`, `vayu_airdrop_f38=1`, `vayu_hotspot_fix=1` | *(53 B)* | 100% subsumed by `vayu_f38=1` + `vayu_f41_conn=1` |
| **Total Reclaimed (from `f37` base)** | **186 B** | *(+53 B if deduplicating `f41` umbrella overlaps)* |

### Recommended `i16-f42` Cmdline Diff (applied to `i16-f37` base `3392 B` image / `3758 B` live)
```diff
- vayu_ipa_dl_rules=1 vayu_ipa_dl_rules_relbase=1 vayu_fp_ta_no_assign=1
- vayu_hotspot=1 vayu_wifi_ap=1 vayu_wifi_awdl=1 vayu_blastdoor=1
- vayu_cell_lte=1 vayu_voice_route_fix=1 usbnet_log=1
- vayu_ruca_scoped=1
+ vayu_ruca_scoped=2
+ vayu_f38=1 vayu_f41_conn=1 vayu_bt_airpods=1 vayu_usb_mux=1
+ vayu_fb_cap_sid=1 vayu_cam_05x_f41=1 vayu_bio_unlock_f41=1
+ vayu_wifi_linkloss=1 vayu_cell_failover=1 vayu_voice_f41=1 vayu_i16_power_save=1
```
- **Exact Byte Budget:**
  - Image cmdline: `3392 - 186 + 200 = 3406 B`
  - Live `kern.bootargs` (`+366 B` bootloader prefix): **`3772 / 4095 B`** (**`323 B` free headroom**, well below `< 4000/4095` and `171 B` shorter than `triboot-f41-i16-daily-flash.img`'s `3943/4095`!)
  - Note: `f42-03` adds **0** new mandatory boot-args — all fixes activate cleanly under `vayu_cell_failover=1`, `vayu_f38=1` + `vayu_f41_conn=1`, and `vayu_voice_f41=1`, while keeping every sub-flag individually overridable (`vayu_ipa_flt_lift=0`, `vayu_hotspot_fix=0`, `vayu_voice_route_fix=0`, `vayu_call_mic_share=0`, etc.).

---

## `MiRemote.f41` Packaging Check (`i16-f42` APFS Ramdisk + `jbreg`)

Verified from `pack_i16_f36_triboot.py` and `pack_i16_f37_triboot.py`:
1. **Ramdisk Staging Path (mounts at `/redwood`):**
   - Drop `MiRemote.f41` (`252 KB` signed arm64 Mach-O from `f41_macbuild_arts.tar.xz`) into the APFS ramdisk staging tree at:
     - `Applications/MiRemote.app/MiRemote` (mode `0755`, verified with `piu.macho_check(body, ..., require_signature=True)`)
     - `Applications/MiRemote.app/Info.plist` (ensure `CFBundleShortVersionString` matches `2.9.0` or keep `2.8.0` aligned with the pack invariant assertion — note `pack_i16_f37_triboot.py:147` previously asserted `b"2.8.0"`!).
2. **Critical `com.hakios.jbreg.plist` Upgrade Guard:**
   - The `f36`/`f37` ramdisk `LaunchDaemons/com.hakios.jbreg.plist` syncs `/redwood/Applications/MiRemote.app` -> `/private/preboot/jb-rw/Applications/MiRemote.app` (`jbreg: COPIED:`) before running `/var/jb/usr/bin/uicache -p`.
   - **Check during `pack_i16_f42`:** Inspect `LaunchDaemons/com.hakios.jbreg.plist` in the extracted ramdisk to ensure the copy condition is **NOT** `[ ! -d /private/preboot/jb-rw/Applications/MiRemote.app ]` alone (which would skip overwriting an older `v2.8.0` binary already on `/private/preboot/jb-rw/`!). Instead, compare binary equality before copying:
     ```sh
     if [ -d /redwood/Applications/MiRemote.app ] && ! cmp -s /redwood/Applications/MiRemote.app/MiRemote /private/preboot/jb-rw/Applications/MiRemote.app/MiRemote 2>/dev/null; then
       rm -rf /private/preboot/jb-rw/Applications/MiRemote.app && cp -Rp /redwood/Applications/MiRemote.app /private/preboot/jb-rw/Applications/MiRemote.app && echo "jbreg: COPIED: MiRemote.app"
     fi
     ```
   - This guarantees `MiRemote.f41` (`252 KB`) cleanly upgrades existing installs on boot and stays a no-op on subsequent boots (zero flash wear).
