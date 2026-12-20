#!/usr/bin/env python3
"""
apply_f42_01_afc_readdir.py -- 2-pass idempotent Round f42 (F42-01) patcher for:
  1. `vayu_lockdown_bridge.c` (both iOS 16.5 arm64 and iOS 27 arm64e -fno-ptrauth-returns):
     - Fixes Apple AFC v1 `AFC_OP_DATA` wire framing (`this_length == 40`,
       `entire_length == 40 + payload_len`, `separate_data_stage = true`) for:
       * `VAYU_AFC_OP_READ_DIR`
       * `VAYU_AFC_OP_GET_FILE_INFO`
       * `VAYU_AFC_OP_GET_DEV_INFO`
       (matching `VAYU_AFC_OP_FILE_READ`, real Apple `afcd`, `libimobiledevice`,
        and `apple_usb_sync_tool.py`).
     - Hardens `VAYU_AFC_OP_READ_DIR` large-directory buffer growth:
       * Caps payload at `VAYU_AFC_MAX_PACKET_SIZE - VAYU_AFC_HDR_SIZE` so
         `entire_length` can never exceed `VAYU_AFC_MAX_PACKET_SIZE`.
       * Returns `VAYU_AFC_E_NO_RESOURCES` on `realloc()` failure instead of
         sending a silently truncated directory listing.
  2. `apple_usb_sync_tool.py`:
     - Aligns `AFC_ERR_NAMES` and `afc_pull_file()` `END_OF_DATA` check (`code != 15`)
       with `vayu_lockdown_f39_logic.h:749-761` (`E_OBJECT_NOT_FOUND=8`,
       `E_OBJECT_IS_DIR=9`, `E_PERM_DENIED=10`, `E_OP_NOT_SUPPORTED=12`,
       `E_END_OF_DATA=15`, `E_IO_ERROR=22`).
     - Adds defensive fallback (`payload = data if data else hdr_pl`) in
       `afc_list_dir()` (for both `READ_DIR` and `GET_FILE_INFO`) and adds
       `AFC_OP_GET_DEV_INFO` + `afc_get_dev_info()` so both fixed and older
       images work cleanly.
     - Updates `_MockUSBMuxTransport` and `run_self_test()` to use aligned
       `OBJECT_NOT_FOUND=8`, test `GET_DEV_INFO`, `END_OF_DATA=15`, and verify
       both standard (`this_length=40`) and legacy (`this_length=entire_length`)
       fallback behavior.

Usage:
  python3 apply_f42_01_afc_readdir.py --bridge PATH [--sync-tool PATH] [--check]
  python3 apply_f42_01_afc_readdir.py --selftest
"""

from __future__ import annotations

import argparse
import shutil
import sys
import tempfile
from pathlib import Path
from typing import List, Tuple

DEFAULT_ORIG_BRIDGE = Path("/home/vlad/brawl2/f39-work/m02_lockdown_afc/vayu_lockdown_bridge.c")
DEFAULT_ORIG_SYNC = Path("/home/vlad/brawl2/f41-work/f41_07_i27_replay_venus_parity/apple_usb_sync_tool.py")


# ============================================================================
# Core Idempotent Edit Engine
# ============================================================================

def apply_edits(
    path: Path,
    edits: List[Tuple[str, str, str, str]],
    *,
    check_braces: bool = False,
    check_python: bool = False,
    check_only: bool = False,
) -> Tuple[int, int]:
    """Apply (tag, sentinel, old, new) edits idempotently. Returns (applied, skipped)."""
    if not path.is_file():
        raise SystemExit(f"ERROR: target file not found: {path}")
    orig = path.read_text(encoding="utf-8")
    cur = orig
    applied = 0
    skipped = 0

    for tag, sentinel, old, new in edits:
        if sentinel in cur:
            skipped += 1
            continue
        cnt = cur.count(old)
        if cnt != 1:
            raise SystemExit(
                f"ERROR: {path} [{tag}]: expected 1 anchor match, got {cnt}"
            )
        nxt = cur.replace(old, new, 1)
        if check_braces:
            ob = cur.count("{") - cur.count("}")
            nb = nxt.count("{") - nxt.count("}")
            if ob != nb:
                raise SystemExit(
                    f"ERROR: {path} [{tag}]: brace balance drift ({ob} -> {nb})"
                )
        cur = nxt
        applied += 1

    if check_python:
        compile(cur, str(path), "exec")

    if applied == 0:
        print(f"  [SKIP]  {path} ({skipped} edit(s) already applied)")
        return applied, skipped

    if check_only:
        print(f"  [CHECK] {path}: {applied} edit(s) ready, {skipped} already present")
        return applied, skipped

    path.write_text(cur, encoding="utf-8")
    print(f"  [OK]    {path}: {applied} edit(s) applied, {skipped} skipped")
    return applied, skipped


# ============================================================================
# 1. vayu_lockdown_bridge.c Edits (F42-01)
# ============================================================================

BRIDGE_EDITS: List[Tuple[str, str, str, str]] = [
    (
        "bridge_read_dir_data_stage_and_cap",
        "/* F42-01: Apple AFC READ_DIR uses separate data stage (this_length=40) */",
        """            size_t cap = 65536U;
            size_t pos = 0U;
            uint8_t *out = (uint8_t *)malloc(cap);
            if (out == NULL) {
                closedir(dir);
                ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_NO_RESOURCES);
                break;
            }
            struct dirent *de;
            while ((de = readdir(dir)) != NULL) {
                size_t nlen = strlen(de->d_name) + 1U;
                if (pos + nlen > cap) {
                    if (cap >= VAYU_AFC_MAX_PACKET_SIZE) {
                        break;
                    }
                    size_t ncap = cap * 2U;
                    if (ncap > VAYU_AFC_MAX_PACKET_SIZE) {
                        ncap = VAYU_AFC_MAX_PACKET_SIZE;
                    }
                    uint8_t *tmp = (uint8_t *)realloc(out, ncap);
                    if (tmp == NULL) {
                        break;
                    }
                    out = tmp;
                    cap = ncap;
                }
                (void)vayu_afc_dirent_append(out, cap, &pos, de->d_name);
            }
            closedir(dir);
            ok = vayu_afc_send_data_pkt(fd, h.packet_num, out, pos, false);
            free(out);""",
        """            const size_t max_payload =
                (size_t)VAYU_AFC_MAX_PACKET_SIZE - (size_t)VAYU_AFC_HDR_SIZE;
            size_t cap = 65536U;
            size_t pos = 0U;
            uint8_t *out = (uint8_t *)malloc(cap);
            if (out == NULL) {
                closedir(dir);
                ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_NO_RESOURCES);
                break;
            }
            bool oom = false;
            struct dirent *de;
            while ((de = readdir(dir)) != NULL) {
                size_t nlen = strlen(de->d_name) + 1U;
                if (nlen > max_payload - pos) {
                    break;
                }
                if (pos + nlen > cap) {
                    size_t ncap = cap;
                    while (ncap < pos + nlen) {
                        if (ncap >= max_payload / 2U) {
                            ncap = max_payload;
                            break;
                        }
                        ncap *= 2U;
                    }
                    uint8_t *tmp = (uint8_t *)realloc(out, ncap);
                    if (tmp == NULL) {
                        oom = true;
                        break;
                    }
                    out = tmp;
                    cap = ncap;
                }
                (void)vayu_afc_dirent_append(out, cap, &pos, de->d_name);
            }
            closedir(dir);
            if (oom) {
                ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_NO_RESOURCES);
            } else {
                /* F42-01: Apple AFC READ_DIR uses separate data stage (this_length=40) */
                ok = vayu_afc_send_data_pkt(fd, h.packet_num, out, pos, true);
            }
            free(out);""",
    ),
    (
        "bridge_get_file_info_data_stage",
        "/* F42-01: Apple AFC GET_FILE_INFO uses separate data stage (this_length=40) */",
        """            (void)vayu_afc_kv_append(kv, sizeof(kv), &pos, "st_birthtime", num);
            ok = vayu_afc_send_data_pkt(fd, h.packet_num, kv, pos, false);""",
        """            (void)vayu_afc_kv_append(kv, sizeof(kv), &pos, "st_birthtime", num);
            /* F42-01: Apple AFC GET_FILE_INFO uses separate data stage (this_length=40) */
            ok = vayu_afc_send_data_pkt(fd, h.packet_num, kv, pos, true);""",
    ),
    (
        "bridge_get_dev_info_data_stage",
        "/* F42-01: Apple AFC GET_DEV_INFO uses separate data stage (this_length=40) */",
        """            (void)vayu_afc_kv_append(kv, sizeof(kv), &pos, "FSBlockSize", num);
            ok = vayu_afc_send_data_pkt(fd, h.packet_num, kv, pos, false);""",
        """            (void)vayu_afc_kv_append(kv, sizeof(kv), &pos, "FSBlockSize", num);
            /* F42-01: Apple AFC GET_DEV_INFO uses separate data stage (this_length=40) */
            ok = vayu_afc_send_data_pkt(fd, h.packet_num, kv, pos, true);""",
    ),
]


# ============================================================================
# 2. apple_usb_sync_tool.py Edits (F42-01)
# ============================================================================

SYNC_TOOL_EDITS: List[Tuple[str, str, str, str]] = [
    (
        "sync_afc_op_get_dev_info_const",
        "AFC_OP_GET_DEV_INFO = 0x0B",
        """AFC_OP_GET_FILE_INFO = 0x0A
AFC_OP_FILE_OPEN = 0x0D""",
        """AFC_OP_GET_FILE_INFO = 0x0A
AFC_OP_GET_DEV_INFO = 0x0B
AFC_OP_FILE_OPEN = 0x0D""",
    ),
    (
        "sync_afc_err_names_align",
        '8: "OBJECT_NOT_FOUND",',
        """AFC_ERR_NAMES = {
    0: "SUCCESS",
    1: "UNKNOWN_HEADER",
    2: "NO_RESOURCES",
    3: "READ_ERROR",
    4: "WRITE_ERROR",
    5: "UNKNOWN_PACKET_TYPE",
    6: "INVALID_ARG",
    7: "OBJECT_NOT_FOUND",
    8: "OBJECT_IS_DIR",
    9: "PERM_DENIED",
    10: "SERVICE_NOT_CONNECTED",
    11: "OP_TIMEOUT",
    12: "TOO_MUCH_DATA",
    13: "END_OF_DATA",
    14: "OP_NOT_SUPPORTED",
    15: "OBJECT_EXISTS",
    16: "OBJECT_BUSY",
    17: "NO_SPACE_LEFT",
    18: "OP_WOULD_BLOCK",
    19: "IO_ERROR",
    20: "OP_INTERRUPTED",
    21: "OP_IN_PROGRESS",
    22: "INTERNAL_ERROR",
}""",
        """AFC_ERR_NAMES = {
    0: "SUCCESS",
    1: "UNKNOWN_HEADER",
    2: "NO_RESOURCES",
    3: "READ_ERROR",
    4: "WRITE_ERROR",
    5: "UNKNOWN_PACKET_TYPE",
    6: "INVALID_ARG",
    7: "OBJECT_EXISTS",
    8: "OBJECT_NOT_FOUND",
    9: "OBJECT_IS_DIR",
    10: "PERM_DENIED",
    11: "SERVICE_NOT_CONNECTED",
    12: "OP_NOT_SUPPORTED",
    13: "OP_TIMEOUT",
    14: "TOO_MUCH_DATA",
    15: "END_OF_DATA",
    16: "OBJECT_BUSY",
    17: "NO_SPACE_LEFT",
    18: "OP_WOULD_BLOCK",
    19: "OP_INTERRUPTED",
    20: "OP_IN_PROGRESS",
    21: "INTERNAL_ERROR",
    22: "IO_ERROR",
}""",
    ),
    (
        "sync_afc_list_dir_fallback_and_dev_info",
        "payload = data if data else hdr_pl",
        """    def afc_list_dir(self, afc_sport: int, path: str, pnum_start: int = 1):
        pnum = pnum_start
        op, hdr_pl, data = self.afc_req(afc_sport, pnum, AFC_OP_READ_DIR, path.encode("utf-8") + b"\\x00")
        pnum += 1
        if op == AFC_OP_STATUS:
            code = struct.unpack("<Q", hdr_pl[:8])[0] if len(hdr_pl) >= 8 else -1
            raise RuntimeError(f"AFC READ_DIR {path} failed status={code} ({AFC_ERR_NAMES.get(code, '?')})")
        entries = [x.decode("utf-8", errors="replace") for x in data.split(b"\\x00") if x and x not in (b".", b"..")]
        detailed = []
        for e in entries:
            full = path.rstrip("/") + "/" + e
            op2, _, d2 = self.afc_req(afc_sport, pnum, AFC_OP_GET_FILE_INFO, full.encode("utf-8") + b"\\x00")
            pnum += 1
            info = {}
            if op2 == AFC_OP_DATA:
                kv = [x.decode("utf-8", errors="replace") for x in d2.split(b"\\x00") if x]
                info = dict(zip(kv[0::2], kv[1::2]))
            detailed.append((e, info))
        return detailed, pnum""",
        """    def afc_list_dir(self, afc_sport: int, path: str, pnum_start: int = 1):
        pnum = pnum_start
        op, hdr_pl, data = self.afc_req(afc_sport, pnum, AFC_OP_READ_DIR, path.encode("utf-8") + b"\\x00")
        pnum += 1
        if op == AFC_OP_STATUS:
            code = struct.unpack("<Q", hdr_pl[:8])[0] if len(hdr_pl) >= 8 else -1
            raise RuntimeError(f"AFC READ_DIR {path} failed status={code} ({AFC_ERR_NAMES.get(code, '?')})")
        # F42-01: prefer separate data stage (this_length=40), fallback to hdr_pl for older images
        payload = data if data else hdr_pl
        entries = [x.decode("utf-8", errors="replace") for x in payload.split(b"\\x00") if x and x not in (b".", b"..")]
        detailed = []
        for e in entries:
            full = path.rstrip("/") + "/" + e
            op2, hdr_pl2, d2 = self.afc_req(afc_sport, pnum, AFC_OP_GET_FILE_INFO, full.encode("utf-8") + b"\\x00")
            pnum += 1
            info = {}
            if op2 == AFC_OP_DATA:
                info_payload = d2 if d2 else hdr_pl2
                kv = [x.decode("utf-8", errors="replace") for x in info_payload.split(b"\\x00") if x]
                info = dict(zip(kv[0::2], kv[1::2]))
            detailed.append((e, info))
        return detailed, pnum

    def afc_get_dev_info(self, afc_sport: int, pnum_start: int = 1):
        pnum = pnum_start
        op, hdr_pl, data = self.afc_req(afc_sport, pnum, AFC_OP_GET_DEV_INFO)
        pnum += 1
        if op == AFC_OP_STATUS:
            code = struct.unpack("<Q", hdr_pl[:8])[0] if len(hdr_pl) >= 8 else -1
            raise RuntimeError(f"AFC GET_DEV_INFO failed status={code} ({AFC_ERR_NAMES.get(code, '?')})")
        payload = data if data else hdr_pl
        kv = [x.decode("utf-8", errors="replace") for x in payload.split(b"\\x00") if x]
        return dict(zip(kv[0::2], kv[1::2])), pnum""",
    ),
    (
        "sync_afc_end_of_data_15",
        "if code != 0 and code != 15:  # 0=SUCCESS, 15=END_OF_DATA",
        "                        if code != 0 and code != 13:  # 0=SUCCESS, 13=END_OF_DATA",
        "                        if code != 0 and code != 15:  # 0=SUCCESS, 15=END_OF_DATA",
    ),
    (
        "sync_mock_transport_f42_support",
        "legacy_inline_data: bool = False",
        """    def __init__(self, files: dict, delay_lockdown_attempts: int = 2, split_in_chunks: bool = True, concat_frames: bool = True):
        self.files = files  # "/DCIM/100APPLE/name" -> bytes
        self.delay_lockdown_attempts = delay_lockdown_attempts
        self.split_in_chunks = split_in_chunks
        self.concat_frames = concat_frames""",
        """    def __init__(
        self,
        files: dict,
        delay_lockdown_attempts: int = 2,
        split_in_chunks: bool = True,
        concat_frames: bool = True,
        legacy_inline_data: bool = False,
        eof_status_15: bool = False,
    ):
        self.files = files  # "/DCIM/100APPLE/name" -> bytes
        self.delay_lockdown_attempts = delay_lockdown_attempts
        self.split_in_chunks = split_in_chunks
        self.concat_frames = concat_frames
        self.legacy_inline_data = legacy_inline_data
        self.eof_status_15 = eof_status_15""",
    ),
    (
        "sync_mock_handle_afc_f42",
        "elif op == AFC_OP_GET_DEV_INFO:",
        """            if op == AFC_OP_READ_DIR:
                path = hdr_pl.rstrip(b"\\x00").decode("utf-8").rstrip("/")
                names = [".", ".."]
                prefix = path + "/"
                for fp in sorted(self.files.keys()):
                    if fp.startswith(prefix):
                        rest = fp[len(prefix) :]
                        if "/" not in rest:
                            names.append(rest)
                data = b"".join(nm.encode("utf-8") + b"\\x00" for nm in names)
                resp = struct.pack("<8sQQQQ", AFC_MAGIC, AFC_HDR_LEN + len(data), AFC_HDR_LEN, pnum, AFC_OP_DATA) + data
                self._emit_data(sport, c, resp)
            elif op == AFC_OP_GET_FILE_INFO:
                path = hdr_pl.rstrip(b"\\x00").decode("utf-8")
                if path in self.files:
                    kv = ["st_size", str(len(self.files[path])), "st_ifmt", "S_IFREG", "st_mtime", "1797792000000000000"]
                    data = b"".join(x.encode("utf-8") + b"\\x00" for x in kv)
                    resp = struct.pack("<8sQQQQ", AFC_MAGIC, AFC_HDR_LEN + len(data), AFC_HDR_LEN, pnum, AFC_OP_DATA) + data
                else:
                    resp = struct.pack("<8sQQQQQ", AFC_MAGIC, 48, 48, pnum, AFC_OP_STATUS, 7)
                self._emit_data(sport, c, resp)
            elif op == AFC_OP_FILE_OPEN:
                path = hdr_pl[8:].rstrip(b"\\x00").decode("utf-8")
                if path in self.files:
                    h = c["next_h"]
                    c["next_h"] += 1
                    c["handles"][h] = [self.files[path], 0]
                    resp = struct.pack("<8sQQQQQ", AFC_MAGIC, 48, 48, pnum, AFC_OP_FILE_OPEN_RES, h)
                else:
                    resp = struct.pack("<8sQQQQQ", AFC_MAGIC, 48, 48, pnum, AFC_OP_STATUS, 7)
                self._emit_data(sport, c, resp)
            elif op == AFC_OP_FILE_READ:
                h, want = struct.unpack_from("<QQ", hdr_pl, 0)
                st = c["handles"].get(h)
                if not st:
                    resp = struct.pack("<8sQQQQQ", AFC_MAGIC, 48, 48, pnum, AFC_OP_STATUS, 6)
                else:
                    blob, pos = st
                    chunk = blob[pos : pos + want]
                    st[1] = pos + len(chunk)
                    resp = struct.pack("<8sQQQQ", AFC_MAGIC, AFC_HDR_LEN + len(chunk), AFC_HDR_LEN, pnum, AFC_OP_DATA) + chunk
                self._emit_data(sport, c, resp)""",
        """            if op == AFC_OP_READ_DIR:
                path = hdr_pl.rstrip(b"\\x00").decode("utf-8").rstrip("/")
                names = [".", ".."]
                prefix = path + "/"
                for fp in sorted(self.files.keys()):
                    if fp.startswith(prefix):
                        rest = fp[len(prefix) :]
                        if "/" not in rest:
                            names.append(rest)
                data = b"".join(nm.encode("utf-8") + b"\\x00" for nm in names)
                r_this = (AFC_HDR_LEN + len(data)) if self.legacy_inline_data else AFC_HDR_LEN
                resp = struct.pack("<8sQQQQ", AFC_MAGIC, AFC_HDR_LEN + len(data), r_this, pnum, AFC_OP_DATA) + data
                self._emit_data(sport, c, resp)
            elif op == AFC_OP_GET_FILE_INFO:
                path = hdr_pl.rstrip(b"\\x00").decode("utf-8")
                if path in self.files:
                    kv = ["st_size", str(len(self.files[path])), "st_ifmt", "S_IFREG", "st_mtime", "1797792000000000000"]
                    data = b"".join(x.encode("utf-8") + b"\\x00" for x in kv)
                    r_this = (AFC_HDR_LEN + len(data)) if self.legacy_inline_data else AFC_HDR_LEN
                    resp = struct.pack("<8sQQQQ", AFC_MAGIC, AFC_HDR_LEN + len(data), r_this, pnum, AFC_OP_DATA) + data
                else:
                    resp = struct.pack("<8sQQQQQ", AFC_MAGIC, 48, 48, pnum, AFC_OP_STATUS, 8)
                self._emit_data(sport, c, resp)
            elif op == AFC_OP_GET_DEV_INFO:
                kv = ["Model", "iPhone17,1", "FSBlockSize", "4096", "FSTotalBytes", "68719476736", "FSFreeBytes", "34359738368"]
                data = b"".join(x.encode("utf-8") + b"\\x00" for x in kv)
                r_this = (AFC_HDR_LEN + len(data)) if self.legacy_inline_data else AFC_HDR_LEN
                resp = struct.pack("<8sQQQQ", AFC_MAGIC, AFC_HDR_LEN + len(data), r_this, pnum, AFC_OP_DATA) + data
                self._emit_data(sport, c, resp)
            elif op == AFC_OP_FILE_OPEN:
                path = hdr_pl[8:].rstrip(b"\\x00").decode("utf-8")
                if path in self.files:
                    h = c["next_h"]
                    c["next_h"] += 1
                    c["handles"][h] = [self.files[path], 0]
                    resp = struct.pack("<8sQQQQQ", AFC_MAGIC, 48, 48, pnum, AFC_OP_FILE_OPEN_RES, h)
                else:
                    resp = struct.pack("<8sQQQQQ", AFC_MAGIC, 48, 48, pnum, AFC_OP_STATUS, 8)
                self._emit_data(sport, c, resp)
            elif op == AFC_OP_FILE_READ:
                h, want = struct.unpack_from("<QQ", hdr_pl, 0)
                st = c["handles"].get(h)
                if not st:
                    resp = struct.pack("<8sQQQQQ", AFC_MAGIC, 48, 48, pnum, AFC_OP_STATUS, 6)
                else:
                    blob, pos = st
                    chunk = blob[pos : pos + want]
                    st[1] = pos + len(chunk)
                    if not chunk and self.eof_status_15:
                        resp = struct.pack("<8sQQQQQ", AFC_MAGIC, 48, 48, pnum, AFC_OP_STATUS, 15)
                    else:
                        resp = struct.pack("<8sQQQQ", AFC_MAGIC, AFC_HDR_LEN + len(chunk), AFC_HDR_LEN, pnum, AFC_OP_DATA) + chunk
                self._emit_data(sport, c, resp)""",
    ),
    (
        "sync_selftest_f42_checks",
        "legacy_transport = _MockUSBMuxTransport(",
        """            # 6. Verify ENOENT status error handling (does not hang or crash)
            got_err = False
            try:
                cli.afc_pull_file(afc, "/DCIM/100APPLE/DOES_NOT_EXIST.MP4", os.path.join(td, "x.mp4"), pnum_start=pnum)
            except RuntimeError as rexc:
                assert "OBJECT_NOT_FOUND" in str(rexc)
                got_err = True
            assert got_err
            checks += 1
    finally:
        cli.close()
    assert transport.closed
    checks += 1""",
        """            # 6. Verify GET_DEV_INFO + aligned error table
            dev_info, pnum = cli.afc_get_dev_info(afc, pnum_start=pnum)
            assert dev_info.get("Model") == "iPhone17,1" and dev_info.get("FSBlockSize") == "4096"
            assert AFC_ERR_NAMES[8] == "OBJECT_NOT_FOUND"
            assert AFC_ERR_NAMES[9] == "OBJECT_IS_DIR"
            assert AFC_ERR_NAMES[10] == "PERM_DENIED"
            assert AFC_ERR_NAMES[12] == "OP_NOT_SUPPORTED"
            assert AFC_ERR_NAMES[15] == "END_OF_DATA"
            assert AFC_ERR_NAMES[22] == "IO_ERROR"
            checks += 2

            # 7. Verify ENOENT (status=8) error handling (does not hang or crash)
            got_err = False
            try:
                cli.afc_pull_file(afc, "/DCIM/100APPLE/DOES_NOT_EXIST.MP4", os.path.join(td, "x.mp4"), pnum_start=pnum)
            except RuntimeError as rexc:
                assert "status=8 (OBJECT_NOT_FOUND)" in str(rexc), f"unexpected err: {rexc}"
                got_err = True
            assert got_err
            checks += 1
    finally:
        cli.close()
    assert transport.closed
    checks += 1

    # 8. Verify defensive fallback with legacy inline-header AFC (this_length == entire_length) + END_OF_DATA=15
    legacy_transport = _MockUSBMuxTransport(
        files=files,
        delay_lockdown_attempts=0,
        split_in_chunks=False,
        concat_frames=False,
        legacy_inline_data=True,
        eof_status_15=True,
    )
    lcli = AppleUSBMuxClient(transport=legacy_transport, verbose=False)
    try:
        lld, _ = lcli.connect_lockdown_with_retry(wait_ready=5.0)
        lsv = lcli.ld_rpc(lld, {"Request": "StartService", "Service": "com.apple.afc"})
        lafc = lcli.connect(lsv["Port"], timeout=3.0)
        lentries, lpnum = lcli.afc_list_dir(lafc, "/DCIM/100APPLE", pnum_start=1)
        lnames = [e[0] for e in lentries]
        assert "ScreenRecording_1797792000.MP4" in lnames and "IMG_0001.JPG" in lnames
        linfo = dict(lentries)["ScreenRecording_1797792000.MP4"]
        assert linfo.get("st_size") == str(len(mp4_bytes)) and linfo.get("st_ifmt") == "S_IFREG"
        ldev, lpnum = lcli.afc_get_dev_info(lafc, pnum_start=lpnum)
        assert ldev.get("Model") == "iPhone17,1"
        with tempfile.TemporaryDirectory() as td2:
            out_p2 = os.path.join(td2, "pulled_eof15.MP4")
            tot2, sha2, _, _ = lcli.afc_pull_file(
                lafc, "/DCIM/100APPLE/ScreenRecording_1797792000.MP4", out_p2, pnum_start=lpnum
            )
            assert tot2 == len(mp4_bytes) and sha2 == expected_sha
        checks += 4
    finally:
        lcli.close()
    assert legacy_transport.closed
    checks += 1""",
    ),
]


# ============================================================================
# Public Entrypoints & 2-Pass Idempotency Self-Test
# ============================================================================

def patch_bridge(path: Path, check_only: bool = False) -> Tuple[int, int]:
    return apply_edits(path, BRIDGE_EDITS, check_braces=True, check_only=check_only)


def patch_sync_tool(path: Path, check_only: bool = False) -> Tuple[int, int]:
    return apply_edits(path, SYNC_TOOL_EDITS, check_python=True, check_only=check_only)


def run_selftest(orig_bridge: Path, orig_sync: Path) -> int:
    print("=== F42-01 2-Pass Idempotency Self-Test ===")
    with tempfile.TemporaryDirectory(prefix="f42_01_patch_test_") as td:
        root = Path(td)
        b_dst = root / "vayu_lockdown_bridge.c"
        s_dst = root / "apple_usb_sync_tool.py"
        shutil.copyfile(orig_bridge, b_dst)
        shutil.copyfile(orig_sync, s_dst)

        # Dry-run check before Pass 1
        ba0, bs0 = patch_bridge(b_dst, check_only=True)
        sa0, ss0 = patch_sync_tool(s_dst, check_only=True)
        assert ba0 == len(BRIDGE_EDITS) and bs0 == 0, f"unexpected bridge check: {ba0}, {bs0}"
        assert sa0 == len(SYNC_TOOL_EDITS) and ss0 == 0, f"unexpected sync check: {sa0}, {ss0}"

        # Pass 1: apply
        ba1, bs1 = patch_bridge(b_dst, check_only=False)
        sa1, ss1 = patch_sync_tool(s_dst, check_only=False)
        assert ba1 == len(BRIDGE_EDITS) and bs1 == 0
        assert sa1 == len(SYNC_TOOL_EDITS) and ss1 == 0

        snap_b = b_dst.read_text(encoding="utf-8")
        snap_s = s_dst.read_text(encoding="utf-8")

        # Verify no remaining separate_data_stage=false callers in bridge
        assert "vayu_afc_send_data_pkt(fd, h.packet_num, out, pos, false)" not in snap_b
        assert "vayu_afc_send_data_pkt(fd, h.packet_num, kv, pos, false)" not in snap_b
        assert snap_b.count("vayu_afc_send_data_pkt(") == 5  # 1 def + 4 calls (all true)

        # Pass 2: idempotent no-op
        ba2, bs2 = patch_bridge(b_dst, check_only=False)
        sa2, ss2 = patch_sync_tool(s_dst, check_only=False)
        assert ba2 == 0 and bs2 == len(BRIDGE_EDITS), f"bridge pass 2 not idempotent: {ba2}, {bs2}"
        assert sa2 == 0 and ss2 == len(SYNC_TOOL_EDITS), f"sync pass 2 not idempotent: {sa2}, {ss2}"
        assert b_dst.read_text(encoding="utf-8") == snap_b
        assert s_dst.read_text(encoding="utf-8") == snap_s

    print(
        f"[SELFTEST PASS] 2-pass idempotency verified "
        f"(bridge: {len(BRIDGE_EDITS)} edits, sync_tool: {len(SYNC_TOOL_EDITS)} edits, 0 drift on Pass 2)."
    )
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Idempotent F42-01 patcher for vayu_lockdown_bridge.c and apple_usb_sync_tool.py."
    )
    ap.add_argument("--bridge", action="append", default=[], help="Path to vayu_lockdown_bridge.c (repeatable)")
    ap.add_argument("--sync-tool", action="append", default=[], help="Path to apple_usb_sync_tool.py (repeatable)")
    ap.add_argument("--check", action="store_true", help="Verify anchors without writing")
    ap.add_argument("--selftest", action="store_true", help="Run 2-pass idempotency self-test in temp dir")
    ap.add_argument("--orig-bridge", default=str(DEFAULT_ORIG_BRIDGE), help="Original bridge path for --selftest")
    ap.add_argument("--orig-sync", default=str(DEFAULT_ORIG_SYNC), help="Original sync tool path for --selftest")
    args = ap.parse_args()

    if args.selftest:
        return run_selftest(Path(args.orig_bridge), Path(args.orig_sync))

    if not args.bridge and not args.sync_tool:
        ap.error("specify at least one --bridge, --sync-tool, or --selftest")

    for bp in args.bridge:
        patch_bridge(Path(bp), check_only=args.check)
    for sp in args.sync_tool:
        patch_sync_tool(Path(sp), check_only=args.check)
    return 0


if __name__ == "__main__":
    sys.exit(main())
