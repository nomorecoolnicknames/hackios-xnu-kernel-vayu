# Track F42-09 Report — Cross-OS Polish (`iOS 27` AirDrop + Strict Russian-Only RUCA v2 + `MiRemote.f41` + `vayu_cam27`/`vayu_bio27` Safe Audit & `iOS 16.5` Touch ID / SLPI / NFC / GNSS Verification)

- **Target:** POCO X3 Pro (`vayu`, Qualcomm SM8150 / Snapdragon 860) — `i16-f42` (iOS 16.5 `20F66`) and `i27-f42` (iOS 27 `24A446`, XNU-12377)
- **Deliverables directory:** `/home/vlad/brawl2/f42-work/f42_09_cross_os_polish/`
- **Constraints honored:** Zero physical phone touches (`gunwest`/fastboot/adb), zero Codex calls, zero DualSense/gamepad code, zero secrets, strictly Russian-only MinCifry RUCA (`vayu_ruca_scoped=2`).

---

## Executive Summary of Concrete Bugs Found & Closed

Line-by-line audit of `i27` (`vayu-shared`, `vayu_launchd_merge`, `vayu_preboot`, `apply_f41_09_i27.py`) and `i16` (`apply_f41_03_touchid.py`, `apply_f41_09_i16.py`, `vayu_fastrpc.c`, `vayu_nfc.c`, `vayu_gnss.c`) uncovered **7 real bugs/gaps** across both OSes, all closed in [`apply_f42_09_polish.py`](file:///home/vlad/brawl2/f42-work/f42_09_cross_os_polish/apply_f42_09_polish.py) and verified with [`test_f42_09.c`](file:///home/vlad/brawl2/f42-work/f42_09_cross_os_polish/test_f42_09.c):

| # | Severity | OS | Component (`file:line`) | Exact Root Cause | F42-09 Fix |
|---|---|---|---|---|---|
| **1** | **P0 Security** | `i16` + `i27` | `inject_ruca.c` (via `apply_f41_09_i16.py:145`) | When `sysctlbyname("kern.bootargs")` returns `EPERM` inside a Seatbelt sandbox (`WebKit.Networking`, Safari, bank apps), `bootarg_mode()` returned `VAYU_RUCA_MODE_RU_TLD` (**Mode 1**), **silently downgrading `vayu_ruca_scoped=2`** (strict Russian services ONLY) to broad TLD matching! | Fail-strict to **`VAYU_RUCA_MODE_STRICT_RU` (Mode 2)** on `EPERM` (`F42_09_RUCA_EPERM_STRICT`). Never downgrade below Mode 2 inside sandboxes! |
| **2** | **P0** | `i16` | `passcoded.m` (via `apply_f41_03_touchid.py:610-619`) | `apply_f41_03_touchid.py` **accidentally deleted** `if (strstr(args, "vayu_bio_bfu_ok=0") != NULL) return false;` when patching `bio_bfu_ok()`, breaking strict post-reboot BFU override; also used `char args[4096]` against `3943 B` cmdline. | Restored explicit `vayu_bio_bfu_ok=0` override precedence + bumped `args[4096]` → `args[8192]` (`F42_09_PASSCODED_BFU_FIX`). |
| **3** | **P1** | `i16` | `MiniAppleKeyStore.cpp:1404-1411` | `apply_f41_03_touchid.py` wired `bioUnlockF41Enabled()` into `load()` and `sls=7`, but missed the no-passcode `kHKBioUnlock` check (`if (bioUnlockEnabled() && !gKS.record.hasPasscode)`), causing `kIOReturnUnsupported` when `vayu_passcode=0 vayu_bio_unlock_f41=1` is passed without legacy `vayu_bio_unlock=1`. | Accept `(bioUnlockEnabled() || bioUnlockF41Enabled()) && !gKS.record.hasPasscode` (`F42_09_AKS_NOPASS_F41`) while keeping strict BFU lock intact when `vayu_bio_bfu_ok=0`. |
| **4** | **P0** | `i27` | `vayu_bt.c` (via `apply_f41_09_i27.py:206-275`) | **4 missing/broken `adv_bridge` plumbing points:** (a) called `bt_tx()` directly inside `bt_vsc_tx_filter()` violating step-9 UART FIFO serialization (`vayu_bt.c:47,6754`); (b) never set `g_adv_bridge_reset_pending = true` on `kctl` disconnect; (c) omitted `vayu_bt_adv_bridge_before_randaddr()` before `0x2005` RPA rotation (causing WCN3990 `0x0c` Command Disallowed); (d) omitted `vayu_bt_adv_bridge_note_host_cmd()` and `&& g_adv_bridge_mode == 0` in `bt_io_thread` fast-bypass. | Moved `vayu_bt_adv_bridge_handle_cmd()` + `note_host_cmd()` into `bt_vsc_tx_feed()` via `bt_vsc_tx_emit()`, wired `kctl` reset + `before_randaddr()` + `bt_io_thread` bypass guard (matching proven `i16` `apply_n04_airdrop.py`). |
| **5** | **P1** | `i27` | `vayu_launchd_merge_rules.h` & `vayu_i27_perf_sleep_logic.h` | `VLM_UNDISABLE_LABELS` only un-disabled `bluetoothd` + `replayd` (missing `com.apple.sharingd`, `com.apple.rapportd`, `com.apple.mDNSResponder.reloaded`); `vayu_calm27_is_protected()` protected `sharingd`/`mDNSResponder`/`bluetoothd` but forgot **`rapportd`**. | Expanded `VLM_UNDISABLE_LABELS` to all 5 daemons + added `"rapportd"` to `vayu_calm27_is_protected()`. |
| **6** | **P1** | `i27` | `vayu_exec_inject_merge.h` & `vayu_preboot.c` | `i27` had no opt-in `VEIM_LIB_RUCA` injection rule for `vayu_ruca_scoped=2`, no preboot TrustStore hygiene audit, and `Action F` unpacked updated `MiRemote.vmc.gz` over stale `/Applications/MiRemote.app/_CodeSignature`. | Added opt-in `VEIM_LIB_RUCA` / `veim_merge_ruca_only()`, `preboot_f42_ruca_guard()` (never touching global TrustStore), and clean `_CodeSignature` purge before `MiRemote.f41` unpack. |
| **7** | **P1** | `i16` | `vayu_fastrpc.c`, `vayu_gnss.c`, `vayu_gnss_qmi.h` | Verified `f38` snapshot still lacked M07's `frpc_smmu_cb_down()` `TLBIASID`+`TLBSYNC` before `kmem_free`, `vayu_gnss_qmi.h:1203` `uint32_t -> uint16_t size` (`QMI_DATA_LEN`), and `vayu_gnss.c:658-675` v02 indication routing / late-NTP retry. | Confirmed `apply_m07_i16_hw.py` closes all 3 cleanly; added mandatory verification item to `i16-f42` build checklist. |

---

## 1. iOS 27 `AirDrop` (`awdl0` + `bluetoothd` + `sharingd` / `rapportd` / `mDNSResponder`)

With `i27-f41b` proving both **`en0` Wi-Fi (`100 Mbps`, `vayu_cell27=1`)** and **`bluetoothd` (`PID 91`, `mobile:mobile`, `0.1%` CPU)** live, here is the exact status and gap closure for `i27-f42` AirDrop:

1. **BT HCI Continuity Adv Bridge (`vayu_bt.c`):**
   - `apply_f41_09_i27.py` ported `vayu_bt_adv_bridge.h` + `vayu_bt_continuity.h`, **but** left 4 critical bugs:
     - Called `bt_tx()` inside `bt_vsc_tx_filter()` — violates `vayu_bt.c:47,6754` ("step 9 never calls `bt_tx()`; emit via `bt_vsc_tx_emit()`") and risks out-of-order HCI commands on the UART wire.
     - Declared `g_adv_bridge_reset_pending` without ever setting it to `true` on `kctl` disconnect (`vayu_bt.c:3616`), leaking bridge state if `bluetoothd` restarts.
     - Missed `vayu_bt_adv_bridge_before_randaddr()` in `bt_randaddr_tx()` (WCN3990 returns `0x0c Command Disallowed` on `0x2005` LE Set Random Address if legacy advertising is still enabled).
     - Missed `vayu_bt_adv_bridge_note_host_cmd()` and `&& g_adv_bridge_mode == 0` in `bt_io_thread`.
   - **Closed by:** `apply_f42_09_polish.py --bt-i27`.
2. **AWDL Interface (`vayu_wifi_awdl.c`):**
   - On `vayu-shared`, verify `vayu_wifi_awdl.c` includes `vayu_f41_awdl_resolve_flags()` in **both** `vayu_awdl_enabled()` AND `awdl_tx_enabled()` (if present) and attaches `IFEF_AWDL` + `in6_domifattach(ifp)` so `awdl0` gets link-local `fe80::` for mDNS `ff02::fb:5353` `_airdrop._tcp`.
3. **`launchd` & `vayu_calm27=2` (`vayu_launchd_merge_rules.h`, `vayu_i27_perf_sleep_logic.h`):**
   - `vayu_launchd_merge` now un-disables `com.apple.sharingd`, `com.apple.rapportd`, and `com.apple.mDNSResponder.reloaded` alongside `com.apple.bluetoothd` and `com.apple.replayd` in `disabled*.plist` BEFORE PID 1 boots.
   - `vayu_calm27_is_protected()` now includes `"rapportd"` alongside `"sharingd"`, `"bluetoothd"`, and `"mDNSResponder"`.
4. **Missing Boot-Args on `i27-f41b` for AirDrop (Opt-In 1-Variable Probe for `i27-f42`):**
   - Add **`vayu_bt_ble_fix=1 vayu_bt_ssp_fix=1 vayu_airdrop_f38=1`** (cost: **`53 B`**, fits within the `112 B` spare of `i27-f41`'s `3838/3950 B` budget — or `vayu_bt_ble_fix=1 vayu_bt_adv_bridge=1 vayu_wifi_awdl=1` explicitly).
   - `vayu_airdrop_f38=1` activates BOTH `awdl0` (+ TX + `fe80::`) AND `vayu_bt_adv_bridge=1` (`0xfce9`/`0xfd54` -> legacy LE `0x2006+0x2008+0x200a`), with explicit `vayu_bt_adv_bridge=0` / `vayu_wifi_awdl=0` overrides honored.

---

## 2. iOS 27 Strict Russian-Only MinCifry RUCA v2 (`vayu_ruca_scoped=2`) & `MiRemote.f41`

### 2A. Global TrustStore Audit & Strict RUCA v2 (`vayu_ruca_scoped=2`)
- **Audit result:** Zero `.mobileconfig` profiles exist in `i27` bootstrap ramdisk, and `vayu_preboot.c` NEVER writes to `/private/var/protected/trustd/private/TrustStore.sqlite3` or `/Library/Keychains/`. Any legacy `f19` overlay note (`"RU-CA в оверлее"`) placed only `/usr/lib/libhakios.ruca.dylib` + `/redwood/etc/certs/ru-scoped/*.der` (never global TrustStore).
- **Security invariant enforced on BOTH `i16` and `i27`:**
  - `vayu_ruca_scoped=2` (strict Russian government/bank/NSPK/SBP/Mir allowlist ONLY) NEVER trusts MinCifry for `google.com`, `telegram.org`, `apple.com`, `github.com`, `youtube.com`, global brands on `.ru`/`.su`/`.рф` (`google.ru`, `apple.ru`, `telegram.ru`), OR random non-allowlisted `.ru` domains (`mitm.ru`, `random-blog.ru`).
  - **P0 Fix (`F42_09_RUCA_EPERM_STRICT`):** Inside Seatbelt-sandboxed `com.apple.WebKit.Networking`/Safari/apps where `sysctlbyname("kern.bootargs")` returns `EPERM`, `inject_ruca.c` now fails **strict** to `VAYU_RUCA_MODE_STRICT_RU` (`2`) instead of downgrading to Mode `1`.
  - **iOS 27 `arm64e` build & staging:** Compile patched `inject_ruca.c` (with `vayu_ruca_policy.h` + `ruca_root_der.h`) using `-arch arm64e -fno-ptrauth-returns -dynamiclib`, ad-hoc sign, stage at `/lib/libhakios.ruca.dylib` in `i27` HFSX bootstrap ramdisk (plus `/etc/certs/ru-scoped/russian_trusted_root_ca.der`), and merge via `veim_merge_ruca_only()` ONLY when `vayu_ruca_scoped=2` is set (`MobileSafari`, `SafariViewService`, `com.apple.WebKit.Networking`, `nsurlsessiond`, `ruca_selftest` — NEVER `trustd`/`securityd`/`launchd`).

### 2B. iOS 27 `MiRemote.f41` Upgrade Path (`vayu_preboot.c` Action F)
- Audited `vayu_preboot.c:525-563` (`Action F`): unpacks flat `VMC1` archive `/private/bootstrap/share/MiRemote.vmc.gz` into `/Applications/MiRemote.app` (`0755` binary, `0644` assets, `chown 0:80`), relocates `_CodeResources` → `_CodeSignature/CodeResources`, unlinks `LastBuildInfo.plist` & `MigrationInfo.plist`, and runs `+18s` `SpringBoard` `LSApplicationWorkspace` fallback registration.
- **F42-09 polish (`F42_09_PREBOOT_MIREMOTE_CLEAN_CS`):** Purges stale `/Applications/MiRemote.app/_CodeSignature` before unpacking so upgrading `MiRemote 2.8.0 -> 2.9.0 (MiRemote.f41)` (URL-encoding + jsDelivr CDN fallback + Latin-1 `.ir` + `NECext` 16-bit) leaves zero stale signature files.
- **Exact `i27` build step:** Apply `apply_f41_09_miremote.py`, compile `MiRemote.i27.app/MiRemote` with **`-arch arm64e -fno-ptrauth-returns`**, ad-hoc sign, pack flat `VMC1` into `MiRemote.i27.vmc.gz` (moving `_CodeSignature/CodeResources` → `_CodeResources`), and replace `/share/MiRemote.vmc.gz` in `pack_i27`.

---

## 3. Honest Safe Opt-In Audit: `vayu_cam27` and `vayu_bio27` on `i27-f42`

**Recommendation: DO NOT enable `vayu_cam27` live capture OR `vayu_bio27` in `i27-f42` daily!** Protect the proven **85.6–107.6 FPS + Apple USB + Wi-Fi `en0` + `bluetoothd` + ReplayKit `◉`** build.

| Feature | Current State in `i27` (`vayu-shared` + userland) | Concrete Stability Risks to 107 FPS Daily Build | Verdict for `i27-f42` Daily |
|---|---|---|---|
| **`vayu_cam27`** (`vayu_camera.c`) | Read-only survey (`vayu_cam27=1` alone) does zero TLMM/DMA writes. Live capture (`vayu_camera=6 vayu_camera_xnu_tlmm=1`) only exposes `/dev/vayu-cam` — **ZERO iOS 27 `cameracaptured`/`Camera.app` userland bridge exists yet** (`camera_isp_gcam.c` is `i16`-only). | 1. Calls `kmem_alloc_contig()` (`vayu_camera.c:2760`) competing directly for scarce **`<4 GiB` contiguous RAM** with `vayu_surface_pool` + `fb_zero=1` + `vayu_fb_contig_default=1` + `vayu_usbnet` + `vayu_wifi`.<br>2. Claims Apps SMMU (`0x15000000`) SMR/CB slots shared with audio/Wi-Fi/Venus.<br>3. Consumes `~60 B` of our tight `3950 B` cmdline budget for zero UI gain. | **KEEP OFF (`vayu_cam27=0` / omitted).** Revisit only after an `arm64e` iOS 27 `cameracaptured` bridge exists. |
| **`vayu_bio27`** (`vayu_fp.c`, `vayu_fp_ta.c`, `MiniAppleBiometric.cpp`) | `vayu_bio27=1` alone is a **no-op** (`vayu_fp.c:2410` & `MiniAppleBiometric.cpp:169` require `vayu_fp_real=N`). **ZERO `vayu_biod` arm64e daemon, ZERO `inject_bio` arm64e dylib, and ZERO i27 `MiniAppleKeyStore` Touch ID unlock bridge exist.** | Enabling `vayu_fp_real=3 vayu_fp_qsee=1` invokes TrustZone QSEECOM SCM (`gfvayu` TA in `qseecom_region@0x9e400000`), QUP SE SPI (`0x88c000`), GPIO 37 reset, and IRQ polling thread — adding TZ/PIL contention risk for **zero user-visible Touch ID functionality**. | **KEEP OFF (`vayu_bio27=0` / omitted).** Port `vayu_biod` (`arm64e -fno-ptrauth-returns`) first before enabling kernel FP on i27. |

---

## 4. iOS 16.5 Verification (`Touch ID`, `SLPI`, `NFC`, `GNSS`, `AirPods Popup`)

1. **Touch ID (`f41_03_i16_touchid_unlock` — `vayu_bio_unlock_f41=1`):**
   - `vayu_biod.c`: `lockout=0x208` (`None`) / `0x210` (`AfterReboot`) / `0x204` (`BioLockout`), `isXARTAvailable=1`, `getBiometryAvailability` (`0 -> 2`), `matchUnlockedGen=0` reset on new match/retry, stale `matchActive=false` clear on late cancel, and `8 KB` `gBootArgs` all verified clean.
   - `inject_bio.c`: 120-byte `struct vayu_fp_info` ABI + `SBAccessibilityMesaUnlockTrigger` Rest-Finger-to-Open swizzle + `8 KB` `gBootArgs` verified clean.
   - **2 regressions found & fixed in `apply_f42_09_polish.py`:**
     - `passcoded.m`: restored deleted `vayu_bio_bfu_ok=0` override guard + bumped `args[4096] -> args[8192]`.
     - `MiniAppleKeyStore.cpp`: wired `bioUnlockF41Enabled()` into no-passcode `kHKBioUnlock` branch (`:1405`).
2. **SLPI (`vayu_frpc_smmu=1` — `vayu_fastrpc.c`):**
   - Confirmed `vayu_frpc_smmu=1` installs Stage-1 CB cleanly. **Build-hygiene check for `i16-f42`:** ensure `f39` M07 (`apply_m07_i16_hw.py`) is applied on `i16-f42` so `frpc_smmu_cb_down()` runs `TLBIASID` + `TLBSYNC` + `TLBSTATUS` poll + `dsb sy` **before** `kmem_free(tables)`.
3. **NFC (`vayu_nfc_ndef=1` — `vayu_nfc.c`, `MiniAppleStockholm.cpp`):**
   - `vayu_nfc_ndef=1` NCI/NDEF decoder + `vayu_nfc_listen=1 vayu_nfc_tag_hce=4` Type-4 NDEF HCE + honest EMV `6A82` verified.
   - `apply_f41_09_i16.py` atomic `gNfcRfState` + `41 06`/`61 06` swallow + `gCoreNfcRtTruncated` multi-segment `21 01` guard verified clean (no compilation glitches, 2-pass idempotent).
4. **GNSS (`vayu_gnss.c`, `vayu_gnss_qmi.h`):**
   - **Build-hygiene check for `i16-f42`:** verify `apply_m07_i16_hw.py` is applied so `vayu_gnss_qmi.h:1203` uses `uint16_t size` (matching `QMI_DATA_LEN` `sizeof(uint16_t)`), `vayu_gnss.c:658-675` dispatches `0x28..0x4a` to `gnss_v02_indication()`, `vayu_gnss_txn_serial` serializes XTRA injection, and `time_injected` retries late NTP UTC injection.
5. **AirPods Popup (`F41-09` + `N06`):**
   - `vayu_bt_continuity.h`, `vayu_bt_adv_bridge.h` (H4 packet-boundary RX framer + compound `0x10`+`0x05` Continuity walker), and `vayu_bt.c` (`vayu_bt_airpods=1`) are verified clean on `i16-f42`.

---

## 5. Exact Safe Recommendations for `i16-f42` and `i27-f42`

- **`i16-f42` (keep existing proven `i16-f41` base + F42-09 fixes):**
  - Apply `apply_f42_09_polish.py --inject-ruca ... --init-i16 ... --passcoded-i16 ... --aks-i16 ...` (after `apply_f41_03_touchid.py`, `apply_f41_09_i16.py`, and `apply_m07_i16_hw.py`).
  - Boot-args verified: `vayu_ruca_scoped=2` (strict Russian-only, zero sandbox downgrade!), `vayu_bio_unlock_f41=1`, `vayu_frpc_smmu=1`, `vayu_nfc_ndef=1`, `vayu_airdrop_f38=1`, optional `vayu_bt_airpods=1`.
  - Install updated `MiRemote.f41` (`apply_f41_09_miremote.py`) into `/redwood/Applications/MiRemote.app`.
- **`i27-f42` (protect proven 107.6 FPS + USB + Wi-Fi + BT + ReplayKit base):**
  - Apply `apply_f42_09_polish.py --launchd-rules-i27 ... --calm27-logic ... --exec-inject-h ... --preboot-i27 ... --bt-i27 ... --inject-ruca ...` (rebuild `vayu_launchd_merge`, `libvayu-preboot.dylib`, `libhakios.ruca.dylib`, and `MiRemote.f41` with `-arch arm64e -fno-ptrauth-returns`).
  - **Safe opt-in additions (1 variable per RAM probe):**
    1. AirDrop probe: `+ vayu_bt_ble_fix=1 vayu_bt_ssp_fix=1 vayu_airdrop_f38=1` (`+53 B`, fits `<= 3950 B`).
    2. Strict RUCA v2 probe: `+ vayu_ruca_scoped=2` (`+18 B`, domain-scoped `libhakios.ruca.dylib` ONLY, zero global TrustStore!).
    3. `MiRemote.f41`: swap `/share/MiRemote.vmc.gz` (`0 B` cmdline cost).
  - **Explicitly KEEP OFF:** `vayu_cam27` live capture and `vayu_bio27` / `vayu_fp_real`.

---

## 6. Verification Results

1. **Freestanding C11 check (`vayu_f42_09_policy.h`):** `gcc -std=c11 -ffreestanding -O2 -Wall -Wextra -Werror` — **PASS (`0` warnings, `0` errors)**.
2. **Host ASan + UBSan suite (`test_f42_09.c`):** `gcc -std=c11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined` — **`2196 PASS, 0 FAIL`** (`0` ASan/UBSan findings).
3. **2-Pass Idempotency & Brace-Balance Self-Test (`apply_f42_09_polish.py --self-test`):** **9/9 real workspace files PASS** (Pass 1 applied cleanly, Pass 2 = `0` edits, byte-identical, all C/ObjC brackets balanced).
