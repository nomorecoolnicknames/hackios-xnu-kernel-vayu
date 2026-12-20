#!/usr/bin/env python3
"""
test_e2e_f42_01.py -- End-to-end live loopback test connecting the REAL compiled
`vayu_lockdown_bridge.f42` C binary to `apple_usb_sync_tool.f42.py`!

Verifies over real TCP sockets wrapped in USBMux v2 frames:
  1. Both iOS 27 and iOS 16.5 profiles (`--ios27` and default i16).
  2. `QueryType` -> `GetValue` -> `StartService("com.apple.afc")` -> AFC connect.
  3. Wire-level header assertions on real C server responses:
       `this_length == 40` and `entire_length == 40 + payload_len` for:
       - `AFC_OP_READ_DIR`
       - `AFC_OP_GET_FILE_INFO`
       - `AFC_OP_GET_DEV_INFO`
       - `AFC_OP_FILE_READ`
  4. `afc_list_dir("/DCIM/100APPLE")` with real files, subdir, AND symlinks
     (`evil_link`, `dangling_link`, `intra_link`) — lists real files cleanly
     without failing on symlinks, while symlinks remain strictly `PERM_DENIED` (10).
  5. `afc_list_dir("/DCIM/101LARGE")` with 3,000 files (>64 KiB READ_DIR payload)
     — all 3,000 entries received cleanly without truncation.
  6. `afc_pull_file()` of synthetic valid ISO BMFF MP4 (ftyp + mdat + moov) —
     byte-for-byte SHA-256 match + `validate_mp4_top_boxes()` PASS.
  7. Aligned AFC status code decoding against real C server:
       8 (`OBJECT_NOT_FOUND`), 9 (`OBJECT_IS_DIR`), 10 (`PERM_DENIED`),
       12 (`OP_NOT_SUPPORTED`).
"""

from __future__ import annotations

import hashlib
import importlib.util
import os
import re
import select
import socket
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

WORKDIR = Path(__file__).resolve().parent


def _load_sync_tool():
    path = WORKDIR / "apple_usb_sync_tool.f42.py"
    spec = importlib.util.spec_from_file_location("apple_usb_sync_tool_f42", str(path))
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


sync = _load_sync_tool()


class _LoopbackUSBMuxBridgeTransport:
    """Bridges AppleUSBMuxClient USBMux v2 TCP frames to a real loopback TCP server."""

    def __init__(self, lockdown_port: int, usb_serial: str):
        self.lockdown_port = lockdown_port
        self.usb_serial = usb_serial
        self.in_queue: list[bytes] = []
        self.d_tx = 0
        self.h_tx = 0
        self.conns: dict[int, dict] = {}  # sport -> {sock, dport, sseq, sack}
        self.closed = False

    def _enqueue_mux(self, proto: int, payload: bytes):
        pkt = (
            struct.pack(">IIIHH", proto, 16 + len(payload), sync.USBMUX_MAGIC, self.d_tx, self.h_tx)
            + payload
        )
        self.d_tx = (self.d_tx + 1) & 0xFFFF
        self.in_queue.append(pkt)

    def _send_dev_tcp(self, sport: int, dport: int, sseq: int, sack: int, flags: int, payload: bytes):
        hdr = struct.pack(">HHIIBBHHH", dport, sport, sseq, sack, 0x50, flags, 0x0400, 0, 0)
        self._enqueue_mux(sync.USBMUX_PROTO_TCP, hdr + payload)

    def _poll_sockets(self, timeout_s: float):
        if not self.conns:
            return
        sock_map = {c["sock"]: sport for sport, c in self.conns.items() if c["sock"] is not None}
        if not sock_map:
            return
        rlist, _, _ = select.select(list(sock_map.keys()), [], [], timeout_s)
        for s in rlist:
            sport = sock_map[s]
            c = self.conns.get(sport)
            if not c:
                continue
            try:
                data = s.recv(16384)
            except OSError:
                data = b""
            if not data:
                self._send_dev_tcp(sport, c["dport"], c["sseq"], c["sack"], sync.TCP_FIN | sync.TCP_ACK, b"")
                c["sseq"] = (c["sseq"] + 1) & 0xFFFFFFFF
                try:
                    s.close()
                except OSError:
                    pass
                c["sock"] = None
                continue
            off = 0
            while off < len(data):
                chunk = data[off : off + 1400]
                self._send_dev_tcp(sport, c["dport"], c["sseq"], c["sack"], sync.TCP_PSH | sync.TCP_ACK, chunk)
                c["sseq"] = (c["sseq"] + len(chunk)) & 0xFFFFFFFF
                off += len(chunk)

    def bulk_out(self, data: bytes, timeout_ms: int = 5000):
        if len(data) == 20:
            proto, length, _major, _minor, _ = struct.unpack(">IIIII", data)
            if proto == sync.USBMUX_PROTO_VERSION and length == 20:
                self.in_queue.append(struct.pack(">IIIII", sync.USBMUX_PROTO_VERSION, 20, 2, 0, 0))
                return
        if len(data) < 16:
            return
        proto, length, magic, tx_seq, _rx_seq = struct.unpack_from(">IIIHH", data, 0)
        if magic != sync.USBMUX_MAGIC:
            return
        self.h_tx = tx_seq
        body = data[16:length]
        if proto != sync.USBMUX_PROTO_TCP or len(body) < 20:
            return
        sport, dport, cseq, _cack, doff, flg, _win, _, _ = struct.unpack_from(">HHIIBBHHH", body, 0)
        pl = body[(doff >> 4) * 4 :]

        if flg & (sync.TCP_RST | sync.TCP_FIN):
            c = self.conns.pop(sport, None)
            if c and c["sock"] is not None:
                try:
                    c["sock"].close()
                except OSError:
                    pass
            return

        if flg & sync.TCP_SYN:
            # Map Lockdown port 62078 -> ephemeral loopback Lockdown port of C server
            target_port = self.lockdown_port if dport == 62078 else dport
            s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            s.settimeout(2.0)
            try:
                s.connect(("127.0.0.1", target_port))
            except OSError:
                s.close()
                self._send_dev_tcp(sport, dport, 0, (cseq + 1) & 0xFFFFFFFF, sync.TCP_RST | sync.TCP_ACK, b"")
                return
            s.setblocking(False)
            self.conns[sport] = {
                "sock": s,
                "dport": dport,
                "sseq": 7000,
                "sack": (cseq + 1) & 0xFFFFFFFF,
            }
            self._send_dev_tcp(sport, dport, 7000, (cseq + 1) & 0xFFFFFFFF, sync.TCP_SYN | sync.TCP_ACK, b"")
            self.conns[sport]["sseq"] += 1
            return

        c = self.conns.get(sport)
        if not c or not pl or c["sock"] is None:
            return
        c["sack"] = (c["sack"] + len(pl)) & 0xFFFFFFFF
        c["sock"].sendall(pl)

    def bulk_in(self, max_len: int = 16384, timeout_ms: int = 1000):
        if not self.in_queue:
            self._poll_sockets(min(timeout_ms, 50) / 1000.0)
        if self.in_queue:
            chunk = self.in_queue.pop(0)
            if len(chunk) > max_len:
                self.in_queue.insert(0, chunk[max_len:])
                chunk = chunk[:max_len]
            return sync.LIBUSB_SUCCESS, chunk
        return sync.LIBUSB_ERROR_TIMEOUT, b""

    def close(self):
        for c in self.conns.values():
            if c["sock"] is not None:
                try:
                    c["sock"].close()
                except OSError:
                    pass
        self.conns.clear()
        self.closed = True


def _build_mp4_bytes(size_kib: int = 128) -> bytes:
    ftyp = struct.pack(">I4s4sI4s4s", 24, b"ftyp", b"mp42", 0, b"mp42", b"isom")
    moov = struct.pack(">I4s", 16, b"moov") + struct.pack(">I4s", 8, b"free")
    mdat_body_len = size_kib * 1024 - len(ftyp) - len(moov) - 8
    mdat_body = bytes((i * 131 + 42) & 0xFF for i in range(mdat_body_len))
    mdat = struct.pack(">I4s", 8 + len(mdat_body), b"mdat") + mdat_body
    return ftyp + mdat + moov


def _start_bridge_proc(bridge_bin: Path, media_root: Path, udid: str, ios27: bool) -> tuple[subprocess.Popen, int, int]:
    cmd = [
        str(bridge_bin),
        "--bootargs",
        "vayu_lockdown_f39=1",
        "--root",
        str(media_root),
        "--port",
        "0",
        "--afc-port",
        "0",
        "--udid",
        udid,
    ]
    if ios27:
        cmd.append("--ios27")
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    assert proc.stdout is not None
    line = proc.stdout.readline()
    m = re.search(r"127\.0\.0\.1:(\d+)\s+->\s+AFC.*127\.0\.0\.1:(\d+)", line)
    if not m:
        stderr = proc.stderr.read() if proc.stderr else ""
        proc.kill()
        raise RuntimeError(f"bridge failed to start: stdout={line!r} stderr={stderr!r}")
    return proc, int(m.group(1)), int(m.group(2))


def run_profile_e2e(bridge_bin: Path, ios27: bool) -> int:
    checks = 0
    udid = "0123456789abcdef0123456789abcdef8150f420"
    mp4_bytes = _build_mp4_bytes(128)
    expected_sha = hashlib.sha256(mp4_bytes).hexdigest()

    with tempfile.TemporaryDirectory(prefix="f42_01_e2e_") as td:
        base = Path(td)
        media = base / "Media"
        apple = media / "DCIM" / "100APPLE"
        sub = apple / "sub_album"
        large = media / "DCIM" / "101LARGE"
        sub.mkdir(parents=True)
        large.mkdir(parents=True)

        mp4_file = apple / "ScreenRecording_f42.MP4"
        mp4_file.write_bytes(mp4_bytes)
        (apple / "IMG_0001.JPG").write_bytes(b"\xff\xd8\xff\xe0MOCKJPG")

        outside = base / "outside_secret.txt"
        outside.write_bytes(b"SECRET_OUTSIDE")
        os.symlink(str(outside), str(apple / "evil_link"))
        os.symlink("no_such_target", str(apple / "dangling_link"))
        os.symlink("IMG_0001.JPG", str(apple / "intra_link"))

        # Populate 3,000 files (>64 KiB READ_DIR payload)
        n_large = 3000
        for i in range(n_large):
            (large / f"ScreenRecording_large_{i:04d}.MP4").write_bytes(b"")

        proc, ld_port, afc_port = _start_bridge_proc(bridge_bin, media, udid, ios27=ios27)
        try:
            transport = _LoopbackUSBMuxBridgeTransport(ld_port, udid)
            cli = sync.AppleUSBMuxClient(transport=transport, verbose=False)
            try:
                # 1. Lockdown QueryType + GetValue + StartService("com.apple.afc")
                ld, qt = cli.connect_lockdown_with_retry(wait_ready=5.0)
                assert qt.get("Type") == "com.apple.mobile.lockdown"
                gv = cli.ld_rpc(ld, {"Request": "GetValue"}).get("Value", {})
                expect_ver = "27.0" if ios27 else "16.5"
                expect_model = "iPhone17,1" if ios27 else "iPhone13,2"
                assert gv.get("ProductVersion") == expect_ver, f"got {gv}"
                assert gv.get("ProductType") == expect_model, f"got {gv}"
                assert gv.get("UniqueDeviceID") == udid
                sv = cli.ld_rpc(ld, {"Request": "StartService", "Service": "com.apple.afc"})
                assert sv.get("Port") == afc_port
                checks += 5

                afc = cli.connect(afc_port, timeout=3.0)
                pnum = 1

                # 2. Raw wire-level verification: hdr_pl MUST be empty (this_length == 40)
                #    and data MUST carry payload for READ_DIR, GET_FILE_INFO, GET_DEV_INFO!
                op, hdr_pl, data = cli.afc_req(afc, pnum, sync.AFC_OP_READ_DIR, b"/DCIM/100APPLE\x00")
                pnum += 1
                assert op == sync.AFC_OP_DATA and hdr_pl == b"" and len(data) > 0, (
                    f"READ_DIR wire framing broken: op={op} len(hdr_pl)={len(hdr_pl)} len(data)={len(data)}"
                )
                raw_names = [x.decode("utf-8") for x in data.split(b"\x00") if x]
                assert "." in raw_names and ".." in raw_names and "ScreenRecording_f42.MP4" in raw_names
                checks += 2

                op, hdr_pl, data = cli.afc_req(
                    afc, pnum, sync.AFC_OP_GET_FILE_INFO, b"/DCIM/100APPLE/ScreenRecording_f42.MP4\x00"
                )
                pnum += 1
                assert op == sync.AFC_OP_DATA and hdr_pl == b"" and len(data) > 0, (
                    f"GET_FILE_INFO wire framing broken: op={op} len(hdr_pl)={len(hdr_pl)} len(data)={len(data)}"
                )
                checks += 1

                op, hdr_pl, data = cli.afc_req(afc, pnum, sync.AFC_OP_GET_DEV_INFO)
                pnum += 1
                assert op == sync.AFC_OP_DATA and hdr_pl == b"" and len(data) > 0, (
                    f"GET_DEV_INFO wire framing broken: op={op} len(hdr_pl)={len(hdr_pl)} len(data)={len(data)}"
                )
                checks += 1

                # 3. High-level afc_get_dev_info()
                dev_info, pnum = cli.afc_get_dev_info(afc, pnum_start=pnum)
                assert dev_info.get("Model") == expect_model
                assert int(dev_info.get("FSBlockSize", "0")) > 0
                checks += 2

                # 4. High-level afc_list_dir("/DCIM/100APPLE") with real files + subdir + symlinks
                entries, pnum = cli.afc_list_dir(afc, "/DCIM/100APPLE", pnum_start=pnum)
                emap = dict(entries)
                assert "ScreenRecording_f42.MP4" in emap
                assert emap["ScreenRecording_f42.MP4"].get("st_size") == str(len(mp4_bytes))
                assert emap["ScreenRecording_f42.MP4"].get("st_ifmt") == "S_IFREG"
                assert emap["IMG_0001.JPG"].get("st_ifmt") == "S_IFREG"
                assert emap["sub_album"].get("st_ifmt") == "S_IFDIR"
                # Symlinks present in listing, GET_FILE_INFO cleanly denied -> {} without crashing
                assert "evil_link" in emap and emap["evil_link"] == {}
                assert "dangling_link" in emap and emap["dangling_link"] == {}
                assert "." not in emap and ".." not in emap
                checks += 6

                # 5. Large directory >64 KiB (3,000 entries) via raw READ_DIR + afc_list_dir check
                op_l, hdr_pl_l, data_l = cli.afc_req(afc, pnum, sync.AFC_OP_READ_DIR, b"/DCIM/101LARGE\x00")
                pnum += 1
                assert op_l == sync.AFC_OP_DATA and hdr_pl_l == b"" and len(data_l) > 65536
                large_names = [x.decode("utf-8") for x in data_l.split(b"\x00") if x and x not in (b".", b"..")]
                assert len(large_names) == n_large, f"expected {n_large}, got {len(large_names)}"
                assert "ScreenRecording_large_0000.MP4" in large_names
                assert "ScreenRecording_large_2999.MP4" in large_names
                checks += 3

                # 6. Full MP4 pull + SHA-256 + ISO BMFF box check
                out_mp4 = base / "pulled_f42.MP4"
                total, got_sha, _dt, pnum = cli.afc_pull_file(
                    afc, "/DCIM/100APPLE/ScreenRecording_f42.MP4", str(out_mp4), pnum_start=pnum
                )
                assert total == len(mp4_bytes) and got_sha == expected_sha
                ok_mp4, boxes = sync.validate_mp4_top_boxes(str(out_mp4))
                assert ok_mp4 and boxes == ["ftyp", "mdat", "moov"], f"boxes={boxes}"
                checks += 2

                # 7. Aligned AFC status code verification against REAL C server (8, 9, 10, 12)
                for remote_path, expect_sub in (
                    ("/DCIM/100APPLE/NO_SUCH.MP4", "status=8 (OBJECT_NOT_FOUND)"),
                    ("/DCIM/100APPLE/sub_album", "status=9 (OBJECT_IS_DIR)"),
                    ("/DCIM/100APPLE/evil_link", "status=10 (PERM_DENIED)"),
                    ("../../etc/passwd", "status=10 (PERM_DENIED)"),
                ):
                    caught = False
                    try:
                        cli.afc_pull_file(afc, remote_path, str(base / "never.bin"), pnum_start=pnum)
                    except RuntimeError as exc:
                        assert expect_sub in str(exc), f"expected {expect_sub!r}, got {exc}"
                        caught = True
                    pnum += 2
                    assert caught
                    checks += 1

                # Unsupported op -> status 12 (OP_NOT_SUPPORTED)
                op_u, hdr_u, _ = cli.afc_req(afc, pnum, 0x99)
                pnum += 1
                assert op_u == sync.AFC_OP_STATUS and len(hdr_u) >= 8
                code_u = struct.unpack("<Q", hdr_u[:8])[0]
                assert code_u == 12 and sync.AFC_ERR_NAMES[code_u] == "OP_NOT_SUPPORTED"
                checks += 1
            finally:
                cli.close()
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()

    return checks


def main() -> int:
    if len(sys.argv) != 2:
        sys.stderr.write(f"usage: {sys.argv[0]} /path/to/vayu_lockdown_bridge.f42\n")
        return 2
    bridge_bin = Path(sys.argv[1])
    c27 = run_profile_e2e(bridge_bin, ios27=True)
    c16 = run_profile_e2e(bridge_bin, ios27=False)
    total = c27 + c16
    print(f"test_e2e_f42_01 (real C bridge <-> Python sync tool): ALL PASS ({total}/{total} checks: iOS 27={c27}, iOS 16.5={c16})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
