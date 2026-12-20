# Round f38 — iOS 27 (`xnu-12377`) Network, USB, Wi-Fi/AWDL, Bluetooth/AirDrop & LTE Port

## 1. Executive Summary

This deliverable ports the proven Round `f37b` networking, USB self-heal, Wi-Fi roaming + AWDL (`awdl0`), Bluetooth + AirDrop BLE Continuity (`0xfce9` bridge), and SM8150 LTE mobile data (`pdp_ip0` IPv4) stack onto **iOS 27 (`xnu-12377`, POCO X3 Pro / `vayu` / SM8150)**.

Every behavioral change is **strictly opt-in and default-off (`=0`)**, gated behind the Round `f38` umbrella boot-arg `vayu_i27_f38=1` (with domain isolation for `vayu_cell27=1` and explicit opt-in for `vayu_wifi_awdl=1`) plus individual override flags (`=0` / `=N`) that always win over the umbrella.

### Deliverables
- Patch script (idempotent, supports flat `i27_k/` and full XNU tree): [apply_n08_i27_net.py](file:///home/vlad/brawl2/f38-work/neon/n08_i27_net_bt_lte/apply_n08_i27_net.py)
- C11 unit-test source: [test_n08_i27_net.c](file:///home/vlad/brawl2/f38-work/neon/n08_i27_net_bt_lte/test_n08_i27_net.c)
- Compiled C11 test binary (`-std=c11 -Wall -Wextra -Werror -O2`): [test_n08_i27_net](file:///home/vlad/brawl2/f38-work/neon/n08_i27_net_bt_lte/test_n08_i27_net)
- Technical report: [REPORT.md](file:///home/vlad/brawl2/f38-work/neon/n08_i27_net_bt_lte/REPORT.md)

---

## 2. Critical `xnu-12377` vs `i16_k` (`xnu-8796`) API Differences Caught

| Area | `i16_k` (`xnu-8796`) | `i27_k` (`xnu-12377`) | How `apply_n08_i27_net.py` handles it |
|---|---|---|---|
| Display-off power query | `vayu_cpufreq_display_is_off()` | `vayu_display_is_off()` in `<sys/vayu_display_power.h>` | All 5 callers (`vayu_wifi_sta.c`, `vayu_wifi_htc_connect.c`, `vayu_wifi_awdl.c`, `vayu_ipa_data.c`, `vayu_pas.c`) include `<sys/vayu_display_power.h>` and call `vayu_display_is_off()`. |
| USB DMA coherency | Uncacheable (`VM_WIMG_WCOMB`) + `vayu_usbnet_inval()` | Write-back 64B cache-line-isolated TRB slots (`vayu_usbnet_for_cpu` / `vayu_usbnet_trb_read`) | `vayu_usbnet_setup_arm()` inspects EP0 SETUP TRB via `vayu_usbnet_trb_read(USB_DMA_EP0_TRB, &ctrl, &sz)`. |
| AWDL contiguous DMA | `<vm/vm_kern.h>` | `kmem_alloc_contig()` via `<sys/vayu_dma_compat.h>` (`<vm/vm_kern_xnu.h>`) | `vayu_wifi_awdl.c` includes `<sys/vayu_dma_compat.h>`. |
| AWDL TX frame helper | `vayu_scan_tx_frame_vdev()` | Only `vayu_scan_tx_frame(f, len, clear)` (vdev 0) | `vayu_wifi_awdl.c` uses `vayu_scan_tx_frame()`. |
| AWDL IOKit hooks | `HakiosWLANAWDLStart/Stop` in `iokit/Kernel/hakios.wlan.cpp` | `hakios.wlan.cpp` absent on `12377` | `vayu_wifi_awdl.c` provides `__attribute__((weak))` stubs matching `hakios.net.c`. |
| Privacy BSSID helper | `vayu_net_bssid_tail_for_log()` | Absent in `i27_k` | Masked directly as `xx:xx:xx:xx:%02x:%02x`. |
| Cellular QMI NAS SSP | `vayu_cell_qmi.h` has `mode` (TLV `0x11`) & `acq_order` (TLV `0x1e`) | `i27_k/vayu_cell_qmi.h` only had `duration` (`0x17`) & `domain` (`0x18`) | Patched `bsd/sys/vayu_cell_qmi.h` with `VAYU_CELL_NAS_MODE_GSM_UMTS_LTE`/`LTE_ONLY`, `mode`, and `acq_order[4]`. |
| IPA header system cmd | `IPA_CMD_HDR_SYSTEM` (`10`) + `vayu_ipa_dl_fix5.inc` | `i27_k/vayu_ipa_data.c` stops at `IPA_CMD_HDR_LOCAL` (`9`) + `dl_fix3/4.inc` | Defined `IPA_CMD_HDR_SYSTEM 10` and embedded self-contained `dl_fix5_receive()` + `ap_wan_*` + `tx_nopad` without disturbing existing `dl_fix3.inc`/`dl_fix4.inc`. |

---

## 3. Domain-by-Domain Technical Summary

### 3.1 USB Self-Heal (`f37b` -> `i27_k/vayu_usbnet.{h,c}`, `vayu_usbnet_ecm.c`)
- **VBUS detection:** `usb_vbus_present()` reads PM8150B `USBIN_RT_STS` (`0x213:0x10` bit 4) via `hakios_spmi_peek()`, cached for 1 s and failing safe `true` on SPMI read error.
- **Polling invariants:**
  - Plugged (`vbus == true`): `usb_idle_ms = 5` (never stretched to 200 ms, preventing `SET_CONFIGURATION #1` timeouts).
  - Unplugged (`!usb_vbus_present()`): `usb_unplugged_ms = 200` (5 Hz) strictly when `count == 0 && quiet >= 1000 && !usb_recovery_armed`.
  - Active traffic or recovery armed: `1 ms` poll.
- **`SET_CONFIGURATION #1` error `-71` self-heal:**
  - `vayu_usbnet_ecm_is_configured()` exported from `vayu_usbnet_ecm.c`.
  - `usb_recovery_poll()` treats `addressed && configured` as healthy; if `addressed && !configured` (host assigned address but failed `SET_CONFIGURATION`), arms recovery (`3000 ms` grace -> 300 ms D+ detach + `DCTL.CSFTRST` + `vayu_usbnet_ecm_quiesce_soft()`, exponential backoff up to `30000 ms`, max 5 tries, cancelled immediately if `!usb_vbus_present()`).
- **SM8150 quirks (`vayu_usb_stable=1`):** clears `GUSB2PHYCFG0.SUSPHY/ENBLSLPM`, sets `GUCTL1.TX_IPGAP_LINECHECK_DIS`, clears `DCFG.LPMCAP` and `DCTL` HIRD/LPM/U1U2 bits, uses 310 ms EP command timeout, safe WB-DMA EP0 SETUP arming (`vayu_usbnet_setup_done()` + `vayu_usbnet_trb_read()`), and priority-92 thread (`kernel_thread_start_priority`).

### 3.2 Wi-Fi Roaming (`f37b`) + AWDL (`awdl0`)
- **Patched files:** `vayu_wifi_scan.{h,c}`, `vayu_wifi_sta.{h,c}`, `vayu_wifi_net.{h,c}`, `vayu_wifi_rsn.c`, `vayu_wifi_htc_connect.c`, `vayu_wifi_wmi.c`, plus new `bsd/sys/vayu_wifi_awdl.h` and `bsd/dev/vayu_wifi_awdl.c` (and `bsd/conf/files` in `--mode xnu`).
- **Roaming & fast link-loss (`vayu_wifi_roam_fix=1`):**
  - Tracks `tx_consec_fail` in `vayu_wifi_scan.c`; resets on ACKed HTT TX (`vayu_sta_note_tx_ok()`) or RX MSDU (`T2H_RX_IN_ORD_PADDR_IND` + `rc_heard()`).
  - Triggers `link_lost()` on `tx_consec_fail >= 8` with `>= 3 s` RX silence, or on `EV_ROAM(ROAM_REASON_BEACON_MISS)`, `EV_PEER_STA_KICKOUT`, or `EV_VDEV_STOPPED`.
  - Drops stale IPv4 address & default route cleanly (`vayu_net_lease_drop()`), notifies `hakios_sta_lost(0)`, and triggers LTE default-route failover (`vayu_cell_net_reassert_default()`).
  - Prunes stale BSSIDs (`seen_ms < scan_started_ms`) in `vayu_scan_again()`, parses DHCP Option 51 lease time for T1 renew, and honours `sta_power(0)` -> `vayu_sta_ask_leave()`.
- **Reconnect & power (`vayu_wifi_reconn=1`, `vayu_wifi_ps=1`, `vayu_wifi_out_save=1`, `vayu_wifi_poll_idle_ms=20`):**
  - Silent-loss watchdog (`rc_silence_ms` clamped `[6 s, 20 s]`) + exponential backoff (`2 s -> 60 s`, `180 s` when `vayu_display_is_off()`, instant wake on screen-on).
  - `vayu_wifi_ps=1`: static SM PS (`ht_cap_info = 0x0000`) and skips `ps_off()` on join.
  - `htcc_wait()` idle step `20 ms` (50 ms when display off and unlinked).
- **AWDL (`vayu_wifi_awdl=1`, explicit opt-in):**
  - Creates `awdl0` (`IFNET_FAMILY_ETHERNET`, `IFNET_SUBFAMILY_WIFI`, MTU 1484, locally-administered MAC derived from Wi-Fi MAC).
  - Periodic PSF/MIF Action Frames (`00:17:f2`, type `0x08`) on social channel 6/44/149 with election, 6 s peer expiry, `vayu_wifi_out_save=1` screen-off pause (`vayu_display_is_off()`), and AWDL LLC/SNAP (`aa:aa:03:00:17:f2:08:00`) TX/RX data path.
  - Exposes `kern.vayu.awdl_status` and `kern.vayu.awdl_ctl` sysctls.

### 3.3 Bluetooth + AirDrop BLE Continuity on iOS 27 (`vayu_bt.c` + `i27_ul`)
- **Kernel (`bsd/dev/vayu_bt.c`):**
  - Under `vayu_i27_f38=1` (with `vayu_bt27=1`): defaults `vayu_bt=9`, `vayu_bt_vsc=2`, `vayu_bt_vsc_dup=16`, `vayu_bt_keep=1`, `vayu_bt_dt=1`, `vayu_bt_wait=8`, and enables `vayu_bt_ble_fix=1`.
  - **`0xfce9` Continuity bridge:** refuses Broadcom `0xfce9` (`BD_VSC_LE_META_*` / ADV_PCF) and LE Extended Advertising opcodes `0x2036..0x2042` with HCI status `0x01` (`BT_VSC_UNKNOWN`), forcing `bluetoothd`/`sharingd` onto legacy HCI LE (`0x2005`/`0x2006`/`0x2008`/`0x200a`/`0x200b`/`0x200c`) supported by WCN3990.
  - Also enables `leinit=1`, `lelegacy=1` (hides ext/periodic adv bits `0x30` in `0x2003` LE Features once per session), `randaddr=1`, 64 KB kctl buffers (up from 16 KB), `ENOBUFS` backpressure up to 2000 ms, H4-safe synthetic reply injection (never flushes mid-packet), 1 ms RX poll, 64 B TX chunks, and clean session-reconnect state reset (`g_leinit_sent`, `g_sc_done`, `g_lf_done`, `g_ble_scan_on/adv_on/rand_set`).
  - Adds `vayu_bt_vsc_truth=1|2` for diagnostic testing.
- **Userland (`ctx/i27_ul/f33/ios27_bluetoothd_f33.py`, `f36/pack_f36_all.py`, `f36/pack_i27_f36_miremote_daily.py`):**
  - Audited `ios27_bluetoothd_f33.py` directly via `apply_n08_i27_net.py --uldir`: plist is already crash-free for iOS 27 (`UserName=mobile`, `GroupName=mobile`, `StandardOutPath=/dev/null`, `StandardErrorPath=/dev/null` avoiding `/dev/console` EACCES, `LaunchEvents` stripped, all 15 `MachServices` intact, `BT_HCI_TRANSPORT=H4:POSIX:com.vayu.bt.uart,115200`).
  - **Activation requirements on iOS 27 for full AirDrop (`bluetoothd` + `sharingd` + `awdl0`):**
    1. Keep patched `/xpc/launchd.plist` inside the HFSX bootstrap ramdisk (as `pack_f36_all.py` already builds) and ensure `com.apple.bluetoothd` is not disabled in `/private/var/db/com.apple.xpc.launchd/disabled.plist`.
    2. Boot with `vayu_i27_f38=1 vayu_radio27=1 vayu_bt27=1 vayu_wifi_awdl=1` (plus `vayu_bt_loader=2` in loader if not already set) so both `com.vayu.bt.uart` (with `0xfce9->0x01` bridge) and `awdl0` are live when `bluetoothd` and `sharingd` start.

### 3.4 LTE Mobile Data (`vayu_cell27=1` + `vayu_i27_f38=1`)
- **What `i27_k/` already had:** complete cellular transport (`vayu_pas.c`, `vayu_modem.c`, `vayu_rmtfs.c`), IPA 4.1 + GSI + QMI (`vayu_ipa.c`, `vayu_ipa_qmi.c`, `vayu_ipa_data.c`), UIM/NAS/DMS/DPM/WDA/WDS (`vayu_cell.c`, `vayu_cell_data.c`), and `pdp_ip0` ifnet (`vayu_cell_net.c`), all gated on `vayu_cell27=1`.
- **7 missing SM8150 LTE IPv4 pieces ported to `i27_k/`:**
  1. `vayu_ipa_data.c`: `vayu_ipa_tx_nopad=1` (`ENDP_HDR=0x44`, `ENDP_HDR_EXT=0x1`, `pad=0` on WAN_TX EP2).
  2. `vayu_ipa_data.c`: `vayu_ipa_ap_wan_route=1` (pre-MPSS 2 KiB DDR system header table + `IPA_CMD_HDR_SYSTEM` (`10`) + v4 route slot 8 `{dst_ep=11, sys=1, hdr_off=0, rid=0x101}`, preserving modem slots `0..7`).
  3. `vayu_ipa_data.c`: `vayu_ipa_dl_fix5=2` (self-contained EP11 receiver handling bare IPv4, 4 B zero-len QMAP prefix `{00, mux, 00, 00}`, QMAP v1 via `vayu_qmap_next()`, and optional 32 B EP11 status strip).
  4. `vayu_cell_data.c`: `vayu_cell_wda_dl_agg=0` (prevents SM8150 modem `DL max 16 x 0x3f` 63-byte truncation bug seen when requesting DL agg=5).
  5. `vayu_cell_data.c`: `vayu_cell_roam_fix=1` (resets `data.sub_done` on cleanup, handles WDS `0x22` `PKT_SRVC_STATUS_IND` `DISCONNECTED` auto-reconnect via self-contained `roam_wds_handlers`, and recovers `DATA_FAILED` via `WDS_GET_PACKET_SERVICE_STATUS`).
  6. `vayu_cell_qmi.h` + `vayu_cell.c`: `vayu_cell_lte_pref=1` (NAS SSP `LTE>UMTS>GSM` `CS+PS`), `vayu_cell_roam_fix=1` (CS reattach when `cs_attach_state == 2`), `vayu_cell_signal_fix=1` (rejects cross-RAT stale signal cache).
  7. `vayu_cell_net.{h,c}`: `vayu_cell_net_reassert_default()` (re-installs default route on `pdp_ip0` when Wi-Fi `en0` drops).
- **Power / stability defaults under `vayu_i27_f38=1 vayu_cell27=1`:** `vayu_ipa=1`, `vayu_gsi_mainline=1`, `vayu_ipa_uc_skip=1`, `vayu_ipa_excp_route=1`, `vayu_ipa_post_auth_ms=8000`, `vayu_ipa_qmi=4`, `vayu_ipa_seq=3`, `vayu_ipa_filter_accept=1`, `vayu_ipa_qmi_vendor_acks=1`, `vayu_ipa_data=1`, `vayu_wds=1`, `vayu_wds_default=1`, `vayu_cell_lte=1`, `vayu_ipv4_only=1`, `vayu_cell_data_watch=1`, `vayu_cell_start_retry=1`, `vayu_cell_start_timeout_ms=120000`, `vayu_cell_wds_sub=1`, `vayu_cell_online=1`, `vayu_cell_provision=1`, `vayu_cell_register=1`, `vayu_modem_listen=3600`, `vayu_modem_keep=1`, `vayu_modem_chan=1`, `vayu_modem_fw_wait=60`, `vayu_modem_delay=15`, `vayu_rmtfs=2`, `vayu_ipa_idle_ms=20` (50 ms display-off), `vayu_glink_idle_ms=10` (25 ms display-off, after 90 s boot warmup).

---

## 4. Boot-Args & Cmdline Length Budget (`cmdline + 355 <= 3950`)

### Recommended iOS 27 `f38` Networking Boot-Args
- **Base + USB + Wi-Fi + BT + AirDrop + LTE:**
  `vayu_i27_f38=1 vayu_radio27=1 vayu_bt27=1 vayu_cell27=1 vayu_cell_apn=internet vayu_wifi_awdl=1` (**94 B**)
- **Individual override flags (all default `=0` when `vayu_i27_f38=0`; explicit `=0`/`=N` always overrides umbrella):**
  - USB: `vayu_usb_stable=0|1`, `vayu_usb_idle_ms=5..200`, `vayu_usb_unplugged_ms=0..500`
  - Wi-Fi/AWDL: `vayu_wifi_roam_fix=0|1`, `vayu_wifi_reconn=0|1`, `vayu_wifi_ps=0|1`, `vayu_wifi_out_save=0|1`, `vayu_wifi_poll_idle_ms=0..100`, `vayu_wifi_awdl=0|1`, `vayu_wifi_var_persist=0|1`, `vayu_wifi_quietjoin=0|1`
  - Bluetooth: `vayu_bt_ble_fix=0|1`, `vayu_bt_vsc_truth=0|1|2`
  - LTE / IPA / GLINK: `vayu_ipa_tx_nopad=0|1`, `vayu_ipa_ap_wan_route=0|1`, `vayu_ipa_ap_wan_hdr=0|1`, `vayu_ipa_dl_fix5=0|1|2`, `vayu_cell_wda_dl_agg=0|5`, `vayu_cell_roam_fix=0|1`, `vayu_cell_lte_pref=0|1|2`, `vayu_cell_signal_fix=0|1`, `vayu_ipa_idle_ms=0..50`, `vayu_glink_idle_ms=0..50` (plus all existing `vayu_ipa*`/`vayu_wds*`/`vayu_cell*`/`vayu_modem*`/`vayu_rmtfs` flags)

### Cmdline Budget Verification
| Configuration | `len(cmdline)` | `len + 355` | Limit | Headroom |
|---|---:|---:|---:|---:|
| Minimal `f38` net/BT/LTE cmdline | 149 B | 504 B | 3950 B | **3446 B** |
| Full daily iOS 27 `f36` + `f38` net/BT/AirDrop/LTE | 470 B | 825 B | 3950 B | **3125 B** |
| Expanded raw net/BT/LTE flags *without* `vayu_i27_f38=1` | 1015 B (net only) | — | — | Umbrella saves **1001 B** |

---

## 5. Verification Results

1. **Idempotent patch test on flat copy (`/tmp/n08_test/i27_k/`):**
   - Run 1: `applied=127 created=2 skipped=0`, `bluetoothd` plist verified (`UserName=mobile`, `stdio=/dev/null`, 15 `MachServices`, no `LaunchEvents`), cmdline check passed.
   - Run 2: `applied=0 created=0 skipped=129`, `diff -ru` = **0 bytes (100% idempotent)**.
2. **Idempotent patch test in XNU tree mode (`/tmp/n08_test/xnu_mock/`, `--mode xnu`):**
   - Run 1: `applied=128 created=2 skipped=0` (including `bsd/conf/files` entry for `bsd/dev/vayu_wifi_awdl.c`).
   - Run 2: `applied=0 created=0 skipped=130`.
3. **Static `xnu-12377` API & syntax audit on patched `/tmp/n08_test/i27_k/`:**
   - 0 forbidden `i16`-only symbols in code (`vayu_cpufreq_display_is_off`, `vayu_usbnet_inval`, `vayu_scan_tx_frame_vdev`, `vayu_net_bssid_tail_for_log`).
   - All 15 cross-TU declarations verified present in `i27_k` headers.
   - All 19 modified/created C files have balanced braces and parentheses.
4. **C11 Unit Tests (`/home/vlad/rebench-tools/env/bin/gcc -std=c11 -Wall -Wextra -Werror -O2`):**
   - Compiled with **0 warnings / 0 errors**.
   - **ALL 9/9 TESTS PASSED**: `umbrella_default_off_and_overrides`, `usb_vbus_and_poll_interval`, `usb_recovery_set_config_minus71_and_ep0_wb_dma`, `wifi_roam_tx_fail_backoff_and_prune`, `awdl_mac_action_frame_election_and_snap`, `bt_ble_fix_0xfce9_bridge_and_h4_safety`, `lte_tx_nopad_ap_wan_route_and_dl_fix5`, `lte_signal_fix_and_glink_idle`, `cmdline_budget_with_umbrella`.
