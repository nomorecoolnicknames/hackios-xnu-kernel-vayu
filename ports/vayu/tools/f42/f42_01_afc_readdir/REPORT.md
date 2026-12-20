# HakiOS Round f42 / F42-01 — `vayu_lockdown_bridge` AFC `READ_DIR` / `GET_FILE_INFO` / `GET_DEV_INFO` Framing Fix & `apple_usb_sync_tool.py` Alignment

Fixes the `AFC_OP_DATA` wire-framing bug on `vayu_lockdown_bridge` (for both **iOS 16.5 `arm64`** and **iOS 27 `arm64e -fno-ptrauth-returns`**) that caused `apple_usb_sync_tool.py --list` / `libimobiledevice` to see `0 items`, and aligns `apple_usb_sync_tool.py` AFC error codes (`OBJECT_NOT_FOUND=8` .. `END_OF_DATA=15` .. `IO_ERROR=22`) with backward-compatible fallback parsing.

---

## 1. Root Cause Summary

1. **Device-side (`vayu_lockdown_bridge.c`):**
   - `vayu_afc_send_data_pkt()` sets `h.this_length = separate_data_stage ? 40 : h.entire_length`.
   - `VAYU_AFC_OP_READ_DIR` (line 371), `VAYU_AFC_OP_GET_FILE_INFO` (line 418), and `VAYU_AFC_OP_GET_DEV_INFO` (line 440) passed `separate_data_stage = false` (`this_length == entire_length`), placing 100% of payload bytes into `hdr_pl` instead of the AFC data stage (`this_length == 40`, `entire_length == 40 + payload_len`).
   - Real Apple `afcd`, `libimobiledevice`, and `apple_usb_sync_tool.py` read `AFC_OP_DATA` payload from `r_body[r_this - 40:]` (`data`), so `READ_DIR` returned `data == b""` -> `0 items`.
   - Additionally, `VAYU_AFC_OP_READ_DIR` capped `cap` at `VAYU_AFC_MAX_PACKET_SIZE` rather than `VAYU_AFC_MAX_PACKET_SIZE - VAYU_AFC_HDR_SIZE` and silently truncated on `realloc()` failure.
2. **Host-side (`apple_usb_sync_tool.py`):**
   - `AFC_ERR_NAMES` and `afc_pull_file()` line 617 (`code != 13`) were off-by-1 vs `vayu_lockdown_f39_logic.h:749-761` (`E_OBJECT_NOT_FOUND=8`, `E_OBJECT_IS_DIR=9`, `E_PERM_DENIED=10`, `E_OP_NOT_SUPPORTED=12`, `E_END_OF_DATA=15`, `E_IO_ERROR=22`).
   - `afc_list_dir()` only read `data` without defensive fallback to `hdr_pl` for older images.

---

## 2. Deliverables (`/home/vlad/brawl2/f42-work/f42_01_afc_readdir/`)

| File | Description |
|---|---|
| `vayu_lockdown_bridge.f42.c` | Patched C11 Lockdown + AFC v1 daemon/shim ready for `i16` (`arm64`) and `i27` (`arm64e -fno-ptrauth-returns`). All four `AFC_OP_DATA` handlers (`READ_DIR`, `GET_FILE_INFO`, `GET_DEV_INFO`, `FILE_READ`) send `separate_data_stage = true` (`this_length == 40`, `entire_length == 40 + payload_len`). Hardens `READ_DIR` large-directory growth (`max_payload = VAYU_AFC_MAX_PACKET_SIZE - VAYU_AFC_HDR_SIZE`, `VAYU_AFC_E_NO_RESOURCES` on `realloc` OOM). |
| `vayu_lockdown_f39_logic.h` | Unchanged pure C11 protocol/policy/jail header copied locally so standalone compilation works cleanly. |
| `apple_usb_sync_tool.f42.py` | Patched host USBMux v2 -> Lockdown -> AFC tool: aligned `AFC_ERR_NAMES`, `END_OF_DATA=15` check in `afc_pull_file()`, defensive `payload = data if data else hdr_pl` fallback in `afc_list_dir()` (for both `READ_DIR` and `GET_FILE_INFO`) and new `afc_get_dev_info()`, plus updated mock `--self-test` covering both standard (`this_length=40`) and legacy (`this_length=entire_length`) servers. |
| `apply_f42_01_afc_readdir.py` | 2-pass idempotent Python patcher (`--bridge`, `--sync-tool`, `--check`, `--selftest`) with brace-balance and Python AST compile checks. |
| `test_f42_01_afc.c` | C11 `-Wall -Wextra -Werror -fsanitize=address,undefined` test suite verifying `ah.this_length == 40` and `ah.entire_length == 40 + payload_len` for `READ_DIR`, `GET_FILE_INFO`, `GET_DEV_INFO`, and `FILE_READ`, `.`/`..`/DCIM/symlink listing, 3,000-entry (>64 KiB `realloc`) directory listing, and error-code/jail security parity. |
| `test_e2e_f42_01.py` | Live end-to-end loopback test bridging the compiled `vayu_lockdown_bridge.f42` C binary to `apple_usb_sync_tool.f42.py` for both iOS 27 and iOS 16.5 profiles. |

---

## 3. Exact Diffs

### 3.1 `vayu_lockdown_bridge.c` -> `vayu_lockdown_bridge.f42.c`

```diff
--- a/vayu_lockdown_bridge.c
+++ b/vayu_lockdown_bridge.f42.c
@@ -339,6 +339,8 @@
                 ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_IO_ERROR);
                 break;
             }
+            const size_t max_payload =
+                (size_t)VAYU_AFC_MAX_PACKET_SIZE - (size_t)VAYU_AFC_HDR_SIZE;
             size_t cap = 65536U;
             size_t pos = 0U;
             uint8_t *out = (uint8_t *)malloc(cap);
@@ -347,19 +349,25 @@
                 ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_NO_RESOURCES);
                 break;
             }
+            bool oom = false;
             struct dirent *de;
             while ((de = readdir(dir)) != NULL) {
                 size_t nlen = strlen(de->d_name) + 1U;
+                if (nlen > max_payload - pos) {
+                    break;
+                }
                 if (pos + nlen > cap) {
-                    if (cap >= VAYU_AFC_MAX_PACKET_SIZE) {
-                        break;
-                    }
-                    size_t ncap = cap * 2U;
-                    if (ncap > VAYU_AFC_MAX_PACKET_SIZE) {
-                        ncap = VAYU_AFC_MAX_PACKET_SIZE;
+                    size_t ncap = cap;
+                    while (ncap < pos + nlen) {
+                        if (ncap >= max_payload / 2U) {
+                            ncap = max_payload;
+                            break;
+                        }
+                        ncap *= 2U;
                     }
                     uint8_t *tmp = (uint8_t *)realloc(out, ncap);
                     if (tmp == NULL) {
+                        oom = true;
                         break;
                     }
                     out = tmp;
@@ -368,7 +376,12 @@
                 (void)vayu_afc_dirent_append(out, cap, &pos, de->d_name);
             }
             closedir(dir);
-            ok = vayu_afc_send_data_pkt(fd, h.packet_num, out, pos, false);
+            if (oom) {
+                ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_NO_RESOURCES);
+            } else {
+                /* F42-01: Apple AFC READ_DIR uses separate data stage (this_length=40) */
+                ok = vayu_afc_send_data_pkt(fd, h.packet_num, out, pos, true);
+            }
             free(out);
             break;
         }
@@ -415,7 +428,8 @@
             snprintf(num, sizeof(num), "%llu", (unsigned long long)mtime_ns);
             (void)vayu_afc_kv_append(kv, sizeof(kv), &pos, "st_mtime", num);
             (void)vayu_afc_kv_append(kv, sizeof(kv), &pos, "st_birthtime", num);
-            ok = vayu_afc_send_data_pkt(fd, h.packet_num, kv, pos, false);
+            /* F42-01: Apple AFC GET_FILE_INFO uses separate data stage (this_length=40) */
+            ok = vayu_afc_send_data_pkt(fd, h.packet_num, kv, pos, true);
             break;
         }
 
@@ -437,7 +451,8 @@
             (void)vayu_afc_kv_append(kv, sizeof(kv), &pos, "FSTotalBytes", num);
             snprintf(num, sizeof(num), "%llu", (unsigned long long)bsz);
             (void)vayu_afc_kv_append(kv, sizeof(kv), &pos, "FSBlockSize", num);
-            ok = vayu_afc_send_data_pkt(fd, h.packet_num, kv, pos, false);
+            /* F42-01: Apple AFC GET_DEV_INFO uses separate data stage (this_length=40) */
+            ok = vayu_afc_send_data_pkt(fd, h.packet_num, kv, pos, true);
             break;
         }
```

### 3.2 `apple_usb_sync_tool.py` -> `apple_usb_sync_tool.f42.py` (Core Protocol Changes)

- Added `AFC_OP_GET_DEV_INFO = 0x0B` and `AppleUSBMuxClient.afc_get_dev_info()`.
- Aligned `AFC_ERR_NAMES` to `vayu_lockdown_f39_logic.h:749-761`: `7=OBJECT_EXISTS`, `8=OBJECT_NOT_FOUND`, `9=OBJECT_IS_DIR`, `10=PERM_DENIED`, `12=OP_NOT_SUPPORTED`, `15=END_OF_DATA`, `22=IO_ERROR`.
- Updated `afc_pull_file()` EOF status check: `if code != 0 and code != 15:` (was `code != 13`).
- Added defensive fallback in `afc_list_dir()`:
  - `READ_DIR`: `payload = data if data else hdr_pl`
  - `GET_FILE_INFO`: `info_payload = d2 if d2 else hdr_pl2`
- Updated `_MockUSBMuxTransport` (`OBJECT_NOT_FOUND=8`, `GET_DEV_INFO`, optional `legacy_inline_data` & `eof_status_15`) and expanded `--self-test` to 19 checks.

---

## 4. Build Commands (Target Device)

- **iOS 16.5 (`arm64`):**
  ```sh
  xcrun -sdk iphoneos clang -arch arm64 -std=c11 -O2 -Wall -Wextra -Werror -pthread \
    vayu_lockdown_bridge.f42.c -o vayu_lockdown_bridge
  ```
- **iOS 27 (`arm64e` without ptrauth return signing):**
  ```sh
  xcrun -sdk iphoneos clang -arch arm64e -fno-ptrauth-returns -std=c11 -O2 -Wall -Wextra -Werror -pthread \
    vayu_lockdown_bridge.f42.c -o vayu_lockdown_bridge
  ```

---

## 5. Verification Results (Host Clang 22.1.8 via `python3 -m ziglang cc`, Python 3.13.5)

| Test Suite | Command | Result |
|---|---|---|
| C11 ASan + UBSan (`test_f42_01_afc.c`) | `python3 -m ziglang cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -pthread test_f42_01_afc.c -o /tmp/test_f42_01_afc && /tmp/test_f42_01_afc` | **84/84 passed, 0 failed** (0 ASan/UBSan findings) |
| Standalone daemon compile (`-O2` & ASan+UBSan) | `python3 -m ziglang cc -std=c11 -O2 -Wall -Wextra -Werror -pthread vayu_lockdown_bridge.f42.c` | **0 warnings, 0 errors** |
| Regression check (`test_m02_lockdown_afc.c` vs `.f42.c`) | C11 ASan + UBSan against `vayu_lockdown_bridge.f42.c` | **141/141 passed, 0 failed** |
| 2-pass idempotent patcher (`apply_f42_01_afc_readdir.py --selftest`) | `python3 apply_f42_01_afc_readdir.py --selftest` | **PASS** (3 bridge edits + 7 sync-tool edits, Pass 2 = 0 drift, brace-balanced) |
| Python mock self-test (`apple_usb_sync_tool.f42.py --self-test`) | `python3 apple_usb_sync_tool.f42.py --self-test` | **19/19 checks passed, 0 failures** (standard `this_length=40` + legacy `hdr_pl` fallback + `END_OF_DATA=15` + `OBJECT_NOT_FOUND=8`) |
| Live E2E loopback (`vayu_lockdown_bridge.f42` <-> `apple_usb_sync_tool.f42.py`) | `python3 test_e2e_f42_01.py` (tested on both `-O2` and ASan+UBSan binaries, iOS 27 & iOS 16.5) | **54/54 checks passed, 0 failures** (27 iOS 27 + 27 iOS 16.5; raw `hdr_pl == b""` on `READ_DIR`/`GET_FILE_INFO`/`GET_DEV_INFO`, symlink-safe DCIM listing, 3,000-entry >64 KiB `READ_DIR`, 128 KiB MP4 SHA-256 + ISO BMFF box check, status codes 8/9/10/12) |

### `READ_DIR` Directory & Symlink Audit Notes
- `READ_DIR` includes `.` and `..` (from `readdir(dir)`) plus all real files, subdirectories, and symlink entries inside `/DCIM/100APPLE` without failing on broken, intra-jail, or escaping symlinks.
- `apple_usb_sync_tool.f42.py`'s `afc_list_dir()` filters `.` and `..`, retrieves metadata for regular files/subdirs, and tolerates `PERM_DENIED (10)` from `GET_FILE_INFO` on symlinks without aborting the listing.
- Symlink-escape and `..` traversal attacks remain 100% blocked (`VAYU_AFC_E_PERM_DENIED = 10`) on `GET_FILE_INFO`, `FILE_OPEN`, and `READ_DIR`.
- Large directories exceeding the initial 64 KiB buffer (tested with 3,000 entries / ~93 KiB payload) grow cleanly via `realloc()` up to `VAYU_AFC_MAX_PACKET_SIZE - VAYU_AFC_HDR_SIZE` without truncation or packet-size overflow.
