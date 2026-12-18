# POCO X3 Pro (`vayu`, Qualcomm SM8150) — 3-OS HakiOS Port Sources

This directory consolidates the complete, clean, open-source POCO X3 Pro (`vayu`) port
sources and patches through round **`f30`** (no Apple IPSW files, no vendor firmware blobs,
no secrets):

| Directory | Target | Highlights (through `f30`) |
| --- | --- | --- |
| `ios16-xnu8796/` | iOS 16.5 & macOS 13.4 (`XNU 8796`) | 131 SM8150 drivers/kernel files: 120 Hz VSYNC, NT36672C SPI touch, Adreno 640, UFS 3.1, ADSP audio/mic, PM8150B 900 mA charge + LRA haptic, WCN3990 Wi-Fi/BT/AWDL, MPSS LTE/IPA v4, IMX582/S5K3T2/OV8856 cameras, `/dev/vayu-ir` 1.92 MHz SPI IR blaster, SLPI Stage-1 SMMU CB (`vayu_frpc_smmu=1`), CoreNFC NCI 1.0 routing cache + `0x0e` length fix (`vayu_nfc_corenfc=3 vayu_nfc_fwver=2`). |
| `ios27-xnu12377/` | iOS 27 (`XNU 12377`) | `i27-xnu12377-f16-to-f27.patch`, `i27-vayu-calm27-f27.patch` (`vayu_calm27=1`), `i27-f30-surfpool-early-boot.patch` & `osfmk/arm64/vayu_mem.c` (`STARTUP(EARLY_BOOT)` fix for `_g_boot_waitq` panic). |
| `ios27-metal/` | iOS 27 Metal (Adreno 640) | `HakiosMetalCA_f26.m` (11.3x ARM64 NEON shadow merge, zero-alloc), `air-f25.patch` & `air-f26.patch` (100% A640-capable across 14 iOS 27 `.metallib`s). |
| `ios27-userland/` | iOS 27 Userland Shims | `vayu_libprefs27.m` (`f30`: 8192B bootargs buffer fix, `PSSimStatusCache`/`PSUICoreTelephonySubscriberCache`, VC + `NSBundle` + `NSException` diagnostics) & `vayu_prefs27_logic.h`. |
| `xnuloader-2.9/` | Tri-Boot 2.9 UEFI Loader | Boot menu & SHA-256 verified slots for iOS 16.5 (`sde49`), iOS 27 (`sda34`), and macOS 13.4 (`sda35`). |

Companion device package (DTS, UEFI, MiRemote.app v2.8.0, userland shims, full 3-OS hardware matrix):
**https://github.com/nomorecoolnicknames/hakios-sm8150**
