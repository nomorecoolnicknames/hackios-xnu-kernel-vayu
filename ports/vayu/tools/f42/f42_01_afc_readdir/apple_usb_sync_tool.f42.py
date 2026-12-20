#!/usr/bin/env python3
"""Genuine Apple USB (05ac:12a8) USBMux v2 -> Lockdown -> AFC (CFA6LPAA) sync tool via libusb-1.0.

Round f41 (F41-07) fixes over f39/f40:
  1. Fixed NameError `st[buf]` -> `st["buf"]` (using clean local variables, zero broken f-string quotes).
  2. Proper ctypes argtypes/restype declarations for libusb-1.0, optional kernel driver detach,
     automatic EP3 bulk halt clear (LIBUSB_ERROR_PIPE = -9), and USB iSerialNumber read/check.
  3. Stream-reassembling USBMux v2 RX accumulator (`rx_accum`) so concatenated or split USB bulk IN
     frames are never dropped; VERSION v2 handshake ignores stale buffered packets.
  4. Robust Lockdown startup retry loop (`--wait-ready`, default 45s) handling the iOS 27 boot race
     where `vayu_usbnet_mux` enumerates 05ac:12a8 before `vayu_lockdown_bridge` binds 127.0.0.1:62078:
     cleanly resets dead TCP streams, retries `connect(62078)` + `QueryType` with bounded backoff,
     and re-handshakes USBMux if needed.
  5. AFC protocol hardening: full header bounds validation, AFC_OP_STATUS error decoding,
     `--pull-latest-mp4` convenience helper with MP4 ftyp/moov/mdat verification, and `--self-test`.
"""
import argparse
import ctypes
import ctypes.util
import hashlib
import os
import plistlib
import struct
import sys
import tempfile
import time

# libusb-1.0 error codes
LIBUSB_SUCCESS = 0
LIBUSB_ERROR_IO = -1
LIBUSB_ERROR_INVALID_PARAM = -2
LIBUSB_ERROR_ACCESS = -3
LIBUSB_ERROR_NO_DEVICE = -4
LIBUSB_ERROR_NOT_FOUND = -5
LIBUSB_ERROR_BUSY = -6
LIBUSB_ERROR_TIMEOUT = -7
LIBUSB_ERROR_OVERFLOW = -8
LIBUSB_ERROR_PIPE = -9
LIBUSB_ERROR_INTERRUPTED = -10

# USBMux v2 protocol constants
USBMUX_MAGIC = 0xFEEDFACE
USBMUX_PROTO_VERSION = 0
USBMUX_PROTO_CONTROL = 1
USBMUX_PROTO_SETUP = 2
USBMUX_PROTO_TCP = 6

# TCP flags
TCP_FIN = 0x01
TCP_SYN = 0x02
TCP_RST = 0x04
TCP_PSH = 0x08
TCP_ACK = 0x10

# Apple AFC v1 constants
AFC_MAGIC = b"CFA6LPAA"
AFC_HDR_LEN = 40
AFC_OP_STATUS = 0x01
AFC_OP_DATA = 0x02
AFC_OP_READ_DIR = 0x03
AFC_OP_GET_FILE_INFO = 0x0A
AFC_OP_GET_DEV_INFO = 0x0B
AFC_OP_FILE_OPEN = 0x0D
AFC_OP_FILE_OPEN_RES = 0x0E
AFC_OP_FILE_READ = 0x0F
AFC_OP_FILE_CLOSE = 0x14

AFC_ERR_NAMES = {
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
}


class LibUSBDeviceDescriptor(ctypes.Structure):
    _fields_ = [
        ("bLength", ctypes.c_uint8),
        ("bDescriptorType", ctypes.c_uint8),
        ("bcdUSB", ctypes.c_uint16),
        ("bDeviceClass", ctypes.c_uint8),
        ("bDeviceSubClass", ctypes.c_uint8),
        ("bDeviceProtocol", ctypes.c_uint8),
        ("bMaxPacketSize0", ctypes.c_uint8),
        ("idVendor", ctypes.c_uint16),
        ("idProduct", ctypes.c_uint16),
        ("bcdDevice", ctypes.c_uint16),
        ("iManufacturer", ctypes.c_uint8),
        ("iProduct", ctypes.c_uint8),
        ("iSerialNumber", ctypes.c_uint8),
        ("bNumConfigurations", ctypes.c_uint8),
    ]


class LibUSBTransport:
    """Direct libusb-1.0 bulk transport for Apple USBMux Interface 2 (ff/fe/02, EP 0x03/0x83)."""

    def __init__(self, vid=0x05AC, pid=0x12A8, interface=2, ep_out=0x03, ep_in=0x83):
        libname = ctypes.util.find_library("usb-1.0")
        if not libname:
            raise RuntimeError("libusb-1.0 shared library not found")
        self.lib = ctypes.CDLL(libname)
        self._bind_ctypes()

        self.vid = vid
        self.pid = pid
        self.interface = interface
        self.ep_out = ep_out
        self.ep_in = ep_in
        self.ctx = ctypes.c_void_p()
        self.dev = None
        self.claimed = False
        self.usb_serial = None

        rc = self.lib.libusb_init(ctypes.byref(self.ctx))
        if rc != LIBUSB_SUCCESS:
            raise RuntimeError(f"libusb_init failed rc={rc}")

        self.dev = self.lib.libusb_open_device_with_vid_pid(self.ctx, vid, pid)
        if not self.dev:
            self.lib.libusb_exit(self.ctx)
            self.ctx = ctypes.c_void_p()
            raise RuntimeError(f"Apple USB device {vid:04x}:{pid:04x} not found")

        # Read iSerialNumber if accessible (non-fatal if kernel/device denies EP0 string)
        self.usb_serial = self._read_serial()

        # Detach kernel driver on interface 2 if Linux grabbed it
        try:
            active = self.lib.libusb_kernel_driver_active(self.dev, self.interface)
            if active == 1:
                self.lib.libusb_detach_kernel_driver(self.dev, self.interface)
        except Exception:
            pass

        rc = self.lib.libusb_claim_interface(self.dev, self.interface)
        if rc != LIBUSB_SUCCESS:
            self.close()
            raise RuntimeError(f"claim_interface({self.interface}) failed rc={rc}")
        self.claimed = True

    def _bind_ctypes(self):
        c_vp = ctypes.c_void_p
        c_int = ctypes.c_int
        c_u8 = ctypes.c_uint8
        c_u16 = ctypes.c_uint16
        c_u32 = ctypes.c_uint32
        c_p_u8 = ctypes.POINTER(ctypes.c_ubyte)
        c_p_int = ctypes.POINTER(c_int)

        self.lib.libusb_init.argtypes = [ctypes.POINTER(c_vp)]
        self.lib.libusb_init.restype = c_int
        self.lib.libusb_exit.argtypes = [c_vp]
        self.lib.libusb_exit.restype = None
        self.lib.libusb_open_device_with_vid_pid.argtypes = [c_vp, c_u16, c_u16]
        self.lib.libusb_open_device_with_vid_pid.restype = c_vp
        self.lib.libusb_close.argtypes = [c_vp]
        self.lib.libusb_close.restype = None
        self.lib.libusb_claim_interface.argtypes = [c_vp, c_int]
        self.lib.libusb_claim_interface.restype = c_int
        self.lib.libusb_release_interface.argtypes = [c_vp, c_int]
        self.lib.libusb_release_interface.restype = c_int
        self.lib.libusb_kernel_driver_active.argtypes = [c_vp, c_int]
        self.lib.libusb_kernel_driver_active.restype = c_int
        self.lib.libusb_detach_kernel_driver.argtypes = [c_vp, c_int]
        self.lib.libusb_detach_kernel_driver.restype = c_int
        self.lib.libusb_clear_halt.argtypes = [c_vp, c_u8]
        self.lib.libusb_clear_halt.restype = c_int
        self.lib.libusb_bulk_transfer.argtypes = [c_vp, c_u8, c_p_u8, c_int, c_p_int, c_u32]
        self.lib.libusb_bulk_transfer.restype = c_int
        self.lib.libusb_get_device.argtypes = [c_vp]
        self.lib.libusb_get_device.restype = c_vp
        self.lib.libusb_get_device_descriptor.argtypes = [c_vp, ctypes.POINTER(LibUSBDeviceDescriptor)]
        self.lib.libusb_get_device_descriptor.restype = c_int
        self.lib.libusb_get_string_descriptor_ascii.argtypes = [c_vp, c_u8, c_p_u8, c_int]
        self.lib.libusb_get_string_descriptor_ascii.restype = c_int

    def _read_serial(self):
        try:
            usb_dev = self.lib.libusb_get_device(self.dev)
            if not usb_dev:
                return None
            desc = LibUSBDeviceDescriptor()
            if self.lib.libusb_get_device_descriptor(usb_dev, ctypes.byref(desc)) != 0:
                return None
            if desc.iSerialNumber == 0:
                return None
            buf = (ctypes.c_ubyte * 128)()
            n = self.lib.libusb_get_string_descriptor_ascii(self.dev, desc.iSerialNumber, buf, 128)
            if n > 0:
                return bytes(buf[:n]).decode("ascii", errors="replace").strip()
        except Exception:
            pass
        return None

    def bulk_out(self, data: bytes, timeout_ms: int = 5000):
        arr = (ctypes.c_ubyte * len(data)).from_buffer_copy(data)
        for attempt in range(2):
            xfer = ctypes.c_int(0)
            rc = self.lib.libusb_bulk_transfer(
                self.dev, self.ep_out, arr, len(data), ctypes.byref(xfer), timeout_ms
            )
            if rc == LIBUSB_SUCCESS:
                if xfer.value != len(data):
                    raise RuntimeError(f"short bulk_out({len(data)}) sent={xfer.value}")
                return
            if rc == LIBUSB_ERROR_PIPE and attempt == 0:
                self.lib.libusb_clear_halt(self.dev, self.ep_out)
                continue
            if rc == LIBUSB_ERROR_INTERRUPTED and attempt == 0:
                continue
            raise RuntimeError(f"bulk_out({len(data)}) failed rc={rc}")

    def bulk_in(self, max_len: int = 16384, timeout_ms: int = 1000):
        buf = (ctypes.c_ubyte * max_len)()
        for attempt in range(2):
            xfer = ctypes.c_int(0)
            rc = self.lib.libusb_bulk_transfer(
                self.dev, self.ep_in, buf, max_len, ctypes.byref(xfer), timeout_ms
            )
            if rc == LIBUSB_SUCCESS:
                return LIBUSB_SUCCESS, bytes(buf[: xfer.value])
            if rc == LIBUSB_ERROR_PIPE and attempt == 0:
                self.lib.libusb_clear_halt(self.dev, self.ep_in)
                continue
            if rc == LIBUSB_ERROR_INTERRUPTED and attempt == 0:
                continue
            return rc, b""
        return LIBUSB_ERROR_IO, b""

    def close(self):
        if self.dev and self.claimed:
            try:
                self.lib.libusb_release_interface(self.dev, self.interface)
            except Exception:
                pass
            self.claimed = False
        if self.dev:
            try:
                self.lib.libusb_close(self.dev)
            except Exception:
                pass
            self.dev = None
        if self.ctx:
            try:
                self.lib.libusb_exit(self.ctx)
            except Exception:
                pass
            self.ctx = ctypes.c_void_p()


class AppleUSBMuxClient:
    """USBMux v2 -> TCP-over-USB -> Apple Lockdown + AFC v1 client."""

    def __init__(self, vid=0x05AC, pid=0x12A8, transport=None, verbose=False):
        self.verbose = verbose
        self.transport = transport if transport is not None else LibUSBTransport(vid=vid, pid=pid)
        self.usb_serial = getattr(self.transport, "usb_serial", None)
        self.tx_seq = 0
        self.rx_seq = 0xFFFF
        self.rx_accum = bytearray()
        self.streams = {}  # sport -> dict(dport, cseq, cack, buf, syn_ack, closed, rst)
        self.next_sport = 15000 + (os.getpid() % 20000)
        self._handshake()

    def close(self):
        # Best-effort FIN/RST for active streams so device loopback sockets close cleanly
        for sport in list(self.streams.keys()):
            try:
                self.disconnect(sport, reset=True)
            except Exception:
                pass
        try:
            self.transport.close()
        except Exception:
            pass

    def _log(self, msg: str):
        if self.verbose:
            sys.stderr.write(f"[apple_usb_sync] {msg}\n")

    def _bulk_out(self, data: bytes, timeout_ms: int = 5000):
        self.transport.bulk_out(data, timeout_ms=timeout_ms)

    def _bulk_in(self, max_len: int = 16384, timeout_ms: int = 1000):
        return self.transport.bulk_in(max_len=max_len, timeout_ms=timeout_ms)

    def _mux_v2(self, proto: int, payload: bytes) -> bytes:
        pkt = struct.pack(">IIIHH", proto, 16 + len(payload), USBMUX_MAGIC, self.tx_seq, self.rx_seq) + payload
        self.tx_seq = (self.tx_seq + 1) & 0xFFFF
        return pkt

    def _handshake(self, max_attempts: int = 3):
        self.rx_accum.clear()
        # Drain any stale packets left on EP3 IN from a previous session
        for _ in range(8):
            rc, d = self._bulk_in(timeout_ms=60)
            if rc == LIBUSB_ERROR_NO_DEVICE:
                raise RuntimeError("Apple USB device disconnected during drain")
            if rc != LIBUSB_SUCCESS or not d:
                break

        last_err = "no VERSION reply"
        for attempt in range(1, max_attempts + 1):
            self._bulk_out(struct.pack(">IIIII", USBMUX_PROTO_VERSION, 20, 2, 0, 0))
            deadline = time.monotonic() + 3.0
            got_version = False
            while time.monotonic() < deadline:
                rem_ms = max(50, int((deadline - time.monotonic()) * 1000))
                rc, rx = self._bulk_in(timeout_ms=min(rem_ms, 500))
                if rc == LIBUSB_ERROR_NO_DEVICE:
                    raise RuntimeError("Apple USB device disconnected during VERSION handshake")
                if rc != LIBUSB_SUCCESS or not rx:
                    continue
                if len(rx) >= 20:
                    proto, length, major, minor, _pad = struct.unpack_from(">IIIII", rx, 0)
                    if proto == USBMUX_PROTO_VERSION and length >= 20 and major == 2:
                        got_version = True
                        self._log(f"USBMux v{major}.{minor} VERSION OK (attempt {attempt})")
                        # Preserve any trailing frames concatenated after the VERSION packet
                        if len(rx) > length:
                            self.rx_accum.extend(rx[length:])
                        break
                    last_err = f"unexpected packet proto={proto} len={length} major={major}"
            if got_version:
                self.tx_seq = 0
                self.rx_seq = 0xFFFF
                self._bulk_out(self._mux_v2(USBMUX_PROTO_SETUP, b"\x07"))
                return
            time.sleep(0.15)
        raise RuntimeError(f"USBMux v2 VERSION handshake failed: {last_err}")

    def _dispatch_mux_frame(self, proto: int, d_tx: int, body: bytes):
        self.rx_seq = d_tx
        if proto != USBMUX_PROTO_TCP or len(body) < 20:
            return
        rs, rd, sseq, _sack, doff, flg, _swin, _, _ = struct.unpack_from(">HHIIBBHHH", body, 0)
        st = self.streams.get(rd)
        if not st or st["dport"] != rs:
            return
        if flg & TCP_RST:
            st["rst"] = True
            st["closed"] = True
            return
        if (flg & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK) and not st["syn_ack"]:
            st["syn_ack"] = True
            st["cseq"] = (st["cseq"] + 1) & 0xFFFFFFFF
            st["cack"] = (sseq + 1) & 0xFFFFFFFF
            self._send_tcp(rd, TCP_ACK, b"")
            return
        hdr_len = (doff >> 4) * 4
        if hdr_len < 20 or hdr_len > len(body):
            return
        pl = body[hdr_len:]
        if pl:
            if sseq == st["cack"]:
                st["buf"].extend(pl)
                st["cack"] = (sseq + len(pl)) & 0xFFFFFFFF
            self._send_tcp(rd, TCP_ACK, b"")
        if flg & TCP_FIN:
            st["cack"] = (st["cack"] + 1) & 0xFFFFFFFF
            self._send_tcp(rd, TCP_ACK, b"")
            st["closed"] = True

    def _drain_accum(self) -> int:
        """Parse all complete USBMux v2 frames currently in self.rx_accum."""
        frames = 0
        while len(self.rx_accum) >= 16:
            proto, length, magic, d_tx, _d_rx = struct.unpack_from(">IIIHH", self.rx_accum, 0)
            if magic != USBMUX_MAGIC:
                # Could be a 20-byte VERSION packet or resync needed
                if proto == USBMUX_PROTO_VERSION and length == 20 and len(self.rx_accum) >= 20:
                    del self.rx_accum[:20]
                    frames += 1
                    continue
                # Search for next 0xfeedface magic (offset +8 inside header)
                pos = self.rx_accum.find(b"\xfe\xed\xfa\xce", 1)
                if pos >= 8:
                    del self.rx_accum[: pos - 8]
                    continue
                # Discard garbage
                self.rx_accum.clear()
                break
            if length < 16 or length > 262144:
                self.rx_accum.clear()
                break
            if len(self.rx_accum) < length:
                # Wait for remaining bytes in next USB bulk IN transfer
                break
            body = bytes(self.rx_accum[16:length])
            del self.rx_accum[:length]
            self._dispatch_mux_frame(proto, d_tx, body)
            frames += 1
        return frames

    def _pump_in(self, timeout_ms: int = 500) -> bool:
        if self._drain_accum() > 0:
            return True
        rc, d = self._bulk_in(timeout_ms=timeout_ms)
        if rc == LIBUSB_ERROR_NO_DEVICE:
            raise RuntimeError("Apple USB device disconnected (LIBUSB_ERROR_NO_DEVICE)")
        if rc != LIBUSB_SUCCESS or not d:
            return False
        self.rx_accum.extend(d)
        self._drain_accum()
        return True

    def _send_tcp(self, sport: int, flags: int, payload: bytes):
        st = self.streams[sport]
        hdr = struct.pack(
            ">HHIIBBHHH",
            sport,
            st["dport"],
            st["cseq"],
            st["cack"],
            0x50,
            flags,
            0x0400,
            0,
            0,
        )
        self._bulk_out(self._mux_v2(USBMUX_PROTO_TCP, hdr + payload))
        if payload:
            st["cseq"] = (st["cseq"] + len(payload)) & 0xFFFFFFFF

    def connect(self, dport: int, timeout: float = 5.0) -> int:
        sport = self.next_sport
        self.next_sport = 15000 + ((self.next_sport - 15000 + 1) % 45000)
        st = {
            "dport": dport,
            "cseq": 1000,
            "cack": 0,
            "buf": bytearray(),
            "syn_ack": False,
            "closed": False,
            "rst": False,
        }
        self.streams[sport] = st
        self._send_tcp(sport, TCP_SYN, b"")
        deadline = time.monotonic() + timeout
        while not st["syn_ack"] and not st["closed"] and time.monotonic() < deadline:
            rem_ms = max(50, int((deadline - time.monotonic()) * 1000))
            self._pump_in(timeout_ms=min(rem_ms, 250))
        if not st["syn_ack"]:
            was_rst = st["rst"]
            self.streams.pop(sport, None)
            reason = "connection reset (service not listening yet)" if was_rst else "timed out"
            raise ConnectionError(f"TCP connect to device:{dport} failed: {reason}")
        return sport

    def disconnect(self, sport: int, reset: bool = False):
        st = self.streams.get(sport)
        if not st:
            return
        try:
            if not st["closed"]:
                self._send_tcp(sport, TCP_RST if reset else (TCP_FIN | TCP_ACK), b"")
        finally:
            self.streams.pop(sport, None)

    def send(self, sport: int, data: bytes):
        mv = memoryview(data)
        off = 0
        while off < len(data):
            chunk = bytes(mv[off : off + 1400])
            self._send_tcp(sport, TCP_PSH | TCP_ACK, chunk)
            off += len(chunk)

    def recv_exact(self, sport: int, n: int, timeout: float = 15.0) -> bytes:
        st = self.streams[sport]
        deadline = time.monotonic() + timeout
        while len(st["buf"]) < n:
            have = len(st["buf"])
            if st["closed"]:
                raise EOFError(f"stream closed with {have}/{n} bytes")
            if time.monotonic() > deadline:
                raise TimeoutError(f"timeout waiting {n} B (have {have} B)")
            rem_ms = max(50, int((deadline - time.monotonic()) * 1000))
            self._pump_in(timeout_ms=min(rem_ms, 500))
        out = bytes(st["buf"][:n])
        del st["buf"][:n]
        return out

    def ld_rpc(self, ld_sport: int, req: dict, timeout: float = 10.0) -> dict:
        qxml = plistlib.dumps(req, fmt=plistlib.FMT_XML)
        self.send(ld_sport, struct.pack(">I", len(qxml)) + qxml)
        hdr = self.recv_exact(ld_sport, 4, timeout=timeout)
        n = struct.unpack(">I", hdr)[0]
        if n == 0 or n > 4 * 1024 * 1024:
            raise ValueError(f"invalid Lockdown plist length {n}")
        body = self.recv_exact(ld_sport, n, timeout=timeout)
        return plistlib.loads(body)

    def connect_lockdown_with_retry(
        self,
        wait_ready: float = 45.0,
        connect_timeout: float = 3.0,
        rpc_timeout: float = 4.0,
    ):
        """Connect to device:62078 and execute QueryType with clean retries while bridge starts up."""
        deadline = time.monotonic() + max(wait_ready, rpc_timeout)
        attempt = 0
        last_err = None
        backoff = 0.4
        while True:
            attempt += 1
            ld = None
            try:
                rem = max(0.5, deadline - time.monotonic())
                ld = self.connect(62078, timeout=min(connect_timeout, rem))
                rem = max(0.5, deadline - time.monotonic())
                qt = self.ld_rpc(ld, {"Request": "QueryType"}, timeout=min(rpc_timeout, rem))
                if not isinstance(qt, dict):
                    raise ValueError(f"unexpected QueryType response: {qt!r}")
                self._log(f"Lockdown QueryType OK on attempt {attempt}: {qt}")
                return ld, qt
            except Exception as exc:
                last_err = exc
                if ld is not None:
                    try:
                        self.disconnect(ld, reset=True)
                    except Exception:
                        pass
                now = time.monotonic()
                if now >= deadline:
                    raise TimeoutError(
                        f"Lockdown QueryType failed after {attempt} attempt(s) over {wait_ready:.1f}s: {last_err}"
                    ) from last_err
                self._log(f"Lockdown not ready (attempt {attempt}: {exc}); retrying in {backoff:.1f}s")
                time.sleep(min(backoff, max(0.05, deadline - now)))
                backoff = min(backoff * 1.5, 2.0)
                # If we hit a non-RST timeout, re-handshake USBMux every 3rd failure to clear stale state
                if isinstance(exc, TimeoutError) and (attempt % 3 == 0):
                    try:
                        self._handshake()
                    except Exception:
                        pass

    def afc_req(self, afc_sport: int, pkt_num: int, op: int, payload: bytes = b"", data: bytes = b"", timeout: float = 15.0):
        this_len = AFC_HDR_LEN + len(payload)
        entire_len = this_len + len(data)
        hdr = struct.pack("<8sQQQQ", AFC_MAGIC, entire_len, this_len, pkt_num, op)
        self.send(afc_sport, hdr + payload + data)
        rh = self.recv_exact(afc_sport, AFC_HDR_LEN, timeout=timeout)
        magic, r_entire, r_this, r_num, r_op = struct.unpack("<8sQQQQ", rh)
        if magic != AFC_MAGIC:
            raise ValueError(f"bad AFC magic {magic!r}")
        if r_this < AFC_HDR_LEN or r_entire < r_this or r_entire > 32 * 1024 * 1024:
            raise ValueError(f"bad AFC lengths entire={r_entire} this={r_this}")
        body_len = r_entire - AFC_HDR_LEN
        r_body = self.recv_exact(afc_sport, body_len, timeout=timeout) if body_len > 0 else b""
        hdr_pl_len = r_this - AFC_HDR_LEN
        return r_op, r_body[:hdr_pl_len], r_body[hdr_pl_len:]

    def afc_list_dir(self, afc_sport: int, path: str, pnum_start: int = 1):
        pnum = pnum_start
        op, hdr_pl, data = self.afc_req(afc_sport, pnum, AFC_OP_READ_DIR, path.encode("utf-8") + b"\x00")
        pnum += 1
        if op == AFC_OP_STATUS:
            code = struct.unpack("<Q", hdr_pl[:8])[0] if len(hdr_pl) >= 8 else -1
            raise RuntimeError(f"AFC READ_DIR {path} failed status={code} ({AFC_ERR_NAMES.get(code, '?')})")
        # F42-01: prefer separate data stage (this_length=40), fallback to hdr_pl for older images
        payload = data if data else hdr_pl
        entries = [x.decode("utf-8", errors="replace") for x in payload.split(b"\x00") if x and x not in (b".", b"..")]
        detailed = []
        for e in entries:
            full = path.rstrip("/") + "/" + e
            op2, hdr_pl2, d2 = self.afc_req(afc_sport, pnum, AFC_OP_GET_FILE_INFO, full.encode("utf-8") + b"\x00")
            pnum += 1
            info = {}
            if op2 == AFC_OP_DATA:
                info_payload = d2 if d2 else hdr_pl2
                kv = [x.decode("utf-8", errors="replace") for x in info_payload.split(b"\x00") if x]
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
        kv = [x.decode("utf-8", errors="replace") for x in payload.split(b"\x00") if x]
        return dict(zip(kv[0::2], kv[1::2])), pnum

    def afc_pull_file(self, afc_sport: int, remote: str, local: str, pnum_start: int = 1):
        pnum = pnum_start
        op, header_pl, _ = self.afc_req(
            afc_sport, pnum, AFC_OP_FILE_OPEN, struct.pack("<Q", 1) + remote.encode("utf-8") + b"\x00"
        )
        pnum += 1
        if op != AFC_OP_FILE_OPEN_RES or len(header_pl) < 8:
            code = struct.unpack("<Q", header_pl[:8])[0] if (op == AFC_OP_STATUS and len(header_pl) >= 8) else -1
            raise RuntimeError(
                f"AFC FILE_OPEN {remote} failed op={op} status={code} ({AFC_ERR_NAMES.get(code, '?')})"
            )
        handle = struct.unpack("<Q", header_pl[:8])[0]
        h = hashlib.sha256()
        total = 0
        t0 = time.monotonic()
        os.makedirs(os.path.dirname(os.path.abspath(local)), exist_ok=True)
        tmp_local = local + f".tmp.{os.getpid()}"
        try:
            with open(tmp_local, "wb") as f:
                while True:
                    rop, r_pl, chunk = self.afc_req(afc_sport, pnum, AFC_OP_FILE_READ, struct.pack("<QQ", handle, 65536))
                    pnum += 1
                    if rop == AFC_OP_STATUS:
                        code = struct.unpack("<Q", r_pl[:8])[0] if len(r_pl) >= 8 else 0
                        if code != 0 and code != 15:  # 0=SUCCESS, 15=END_OF_DATA
                            raise RuntimeError(
                                f"AFC FILE_READ {remote} failed status={code} ({AFC_ERR_NAMES.get(code, '?')})"
                            )
                        break
                    if rop != AFC_OP_DATA or not chunk:
                        break
                    f.write(chunk)
                    h.update(chunk)
                    total += len(chunk)
            os.replace(tmp_local, local)
        except Exception:
            if os.path.exists(tmp_local):
                try:
                    os.unlink(tmp_local)
                except OSError:
                    pass
            raise
        finally:
            try:
                self.afc_req(afc_sport, pnum, AFC_OP_FILE_CLOSE, struct.pack("<Q", handle))
                pnum += 1
            except Exception:
                pass
        dt = max(time.monotonic() - t0, 0.001)
        return total, h.hexdigest(), dt, pnum


def validate_mp4_top_boxes(path: str):
    """Lightweight top-level ISO BMFF box check (ftyp + moov + mdat)."""
    data = open(path, "rb").read()
    off = 0
    seen = []
    while off + 8 <= len(data):
        sz, tag = struct.unpack_from(">I4s", data, off)
        if sz == 1:
            if off + 16 > len(data):
                return False, seen
            sz = struct.unpack_from(">Q", data, off + 8)[0]
        elif sz == 0:
            sz = len(data) - off
        if sz < 8 or off + sz > len(data):
            return False, seen
        seen.append(tag.decode("latin1"))
        off += sz
    ok = (off == len(data)) and ("ftyp" in seen) and ("moov" in seen) and ("mdat" in seen)
    return ok, seen


# ============================================================================
# Automated Self-Test (mock USBMux v2 + Lockdown + AFC server, zero real USB!)
# ============================================================================

class _MockUSBMuxTransport:
    """In-memory USBMux v2 + Lockdown + AFC device simulator for --self-test."""

    def __init__(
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
        self.eof_status_15 = eof_status_15
        self.usb_serial = "6552418b8ab740dd0f93ea50c2ed7134c7306d8e"
        self.in_queue = []  # list of bytes chunks
        self.d_tx = 0
        self.h_tx = 0
        self.ld_attempts = 0
        self.conns = {}  # sport -> dict(dport, sseq, sack, buf, afc_handles, next_handle)
        self.afc_port = 49152
        self.closed = False
        # Inject a stale garbage packet before VERSION to verify handshake drain!
        self.in_queue.append(b"\xde\xad\xbe\xef" * 6)

    def _enqueue_mux(self, proto: int, payload: bytes):
        pkt = struct.pack(">IIIHH", proto, 16 + len(payload), USBMUX_MAGIC, self.d_tx, self.h_tx) + payload
        self.d_tx = (self.d_tx + 1) & 0xFFFF
        if self.concat_frames and self.in_queue and len(self.in_queue[-1]) < 4096:
            self.in_queue[-1] = self.in_queue[-1] + pkt
        elif self.split_in_chunks and len(pkt) > 32:
            # Split into two USB bulk IN reads to verify RX stream reassembly
            mid = len(pkt) // 2
            self.in_queue.append(pkt[:mid])
            self.in_queue.append(pkt[mid:])
        else:
            self.in_queue.append(pkt)

    def _send_dev_tcp(self, sport: int, dport: int, sseq: int, sack: int, flags: int, payload: bytes):
        hdr = struct.pack(">HHIIBBHHH", dport, sport, sseq, sack, 0x50, flags, 0x0400, 0, 0)
        self._enqueue_mux(USBMUX_PROTO_TCP, hdr + payload)

    def bulk_out(self, data: bytes, timeout_ms: int = 5000):
        if len(data) == 20:
            proto, length, major, minor, _ = struct.unpack(">IIIII", data)
            if proto == USBMUX_PROTO_VERSION and length == 20:
                # Reply VERSION v2
                self.in_queue.append(struct.pack(">IIIII", USBMUX_PROTO_VERSION, 20, 2, 0, 0))
                return
        if len(data) < 16:
            return
        proto, length, magic, tx_seq, _rx_seq = struct.unpack_from(">IIIHH", data, 0)
        if magic != USBMUX_MAGIC:
            return
        self.h_tx = tx_seq
        body = data[16:length]
        if proto != USBMUX_PROTO_TCP or len(body) < 20:
            return
        sport, dport, cseq, _cack, doff, flg, _win, _, _ = struct.unpack_from(">HHIIBBHHH", body, 0)
        pl = body[(doff >> 4) * 4 :]

        if flg & TCP_RST:
            self.conns.pop(sport, None)
            return

        if flg & TCP_SYN:
            if dport == 62078:
                self.ld_attempts += 1
                if self.ld_attempts == 1 and self.delay_lockdown_attempts >= 1:
                    # Simulate service not bound yet -> immediate RST
                    self._send_dev_tcp(sport, dport, 0, (cseq + 1) & 0xFFFFFFFF, TCP_RST | TCP_ACK, b"")
                    return
                if self.ld_attempts == 2 and self.delay_lockdown_attempts >= 2:
                    # Simulate i27-f40c exact failure: SYN-ACK succeeds, QueryType unanswered -> timeout!
                    self.conns[sport] = {"dport": dport, "sseq": 5000, "sack": (cseq + 1) & 0xFFFFFFFF, "buf": bytearray(), "silent": True}
                    self._send_dev_tcp(sport, dport, 5000, (cseq + 1) & 0xFFFFFFFF, TCP_SYN | TCP_ACK, b"")
                    self.conns[sport]["sseq"] += 1
                    return
            self.conns[sport] = {
                "dport": dport,
                "sseq": 7000,
                "sack": (cseq + 1) & 0xFFFFFFFF,
                "buf": bytearray(),
                "silent": False,
                "handles": {},
                "next_h": 1,
            }
            self._send_dev_tcp(sport, dport, 7000, (cseq + 1) & 0xFFFFFFFF, TCP_SYN | TCP_ACK, b"")
            self.conns[sport]["sseq"] += 1
            return

        c = self.conns.get(sport)
        if not c or not pl:
            return
        c["sack"] = (c["sack"] + len(pl)) & 0xFFFFFFFF
        c["buf"].extend(pl)
        if c["silent"]:
            return

        if c["dport"] == 62078:
            self._handle_lockdown(sport, c)
        elif c["dport"] == self.afc_port:
            self._handle_afc(sport, c)

    def _emit_data(self, sport: int, c: dict, raw: bytes):
        off = 0
        while off < len(raw):
            chunk = raw[off : off + 1400]
            self._send_dev_tcp(sport, c["dport"], c["sseq"], c["sack"], TCP_PSH | TCP_ACK, chunk)
            c["sseq"] = (c["sseq"] + len(chunk)) & 0xFFFFFFFF
            off += len(chunk)

    def _handle_lockdown(self, sport: int, c: dict):
        while len(c["buf"]) >= 4:
            n = struct.unpack_from(">I", c["buf"], 0)[0]
            if len(c["buf"]) < 4 + n:
                break
            req = plistlib.loads(bytes(c["buf"][4 : 4 + n]))
            del c["buf"][: 4 + n]
            rname = req.get("Request")
            if rname == "QueryType":
                resp = {"Request": "QueryType", "Type": "com.apple.mobile.lockdown"}
            elif rname == "GetValue":
                resp = {
                    "Request": "GetValue",
                    "Value": {
                        "DeviceName": "vayu-i27",
                        "DeviceClass": "iPhone",
                        "ProductType": "iPhone16,2",
                        "ProductVersion": "27.0.1",
                        "UniqueDeviceID": self.usb_serial,
                    },
                }
            elif rname == "StartService" and req.get("Service") == "com.apple.afc":
                resp = {"Request": "StartService", "Service": "com.apple.afc", "Port": self.afc_port, "EnableServiceSSL": False}
            else:
                resp = {"Request": rname or "Unknown", "Error": "InvalidService"}
            xml = plistlib.dumps(resp, fmt=plistlib.FMT_XML)
            self._emit_data(sport, c, struct.pack(">I", len(xml)) + xml)

    def _handle_afc(self, sport: int, c: dict):
        while len(c["buf"]) >= AFC_HDR_LEN:
            magic, entire, this_len, pnum, op = struct.unpack_from("<8sQQQQ", c["buf"], 0)
            assert magic == AFC_MAGIC
            if len(c["buf"]) < entire:
                break
            pkt = bytes(c["buf"][:entire])
            del c["buf"][:entire]
            hdr_pl = pkt[AFC_HDR_LEN:this_len]

            if op == AFC_OP_READ_DIR:
                path = hdr_pl.rstrip(b"\x00").decode("utf-8").rstrip("/")
                names = [".", ".."]
                prefix = path + "/"
                for fp in sorted(self.files.keys()):
                    if fp.startswith(prefix):
                        rest = fp[len(prefix) :]
                        if "/" not in rest:
                            names.append(rest)
                data = b"".join(nm.encode("utf-8") + b"\x00" for nm in names)
                r_this = (AFC_HDR_LEN + len(data)) if self.legacy_inline_data else AFC_HDR_LEN
                resp = struct.pack("<8sQQQQ", AFC_MAGIC, AFC_HDR_LEN + len(data), r_this, pnum, AFC_OP_DATA) + data
                self._emit_data(sport, c, resp)
            elif op == AFC_OP_GET_FILE_INFO:
                path = hdr_pl.rstrip(b"\x00").decode("utf-8")
                if path in self.files:
                    kv = ["st_size", str(len(self.files[path])), "st_ifmt", "S_IFREG", "st_mtime", "1797792000000000000"]
                    data = b"".join(x.encode("utf-8") + b"\x00" for x in kv)
                    r_this = (AFC_HDR_LEN + len(data)) if self.legacy_inline_data else AFC_HDR_LEN
                    resp = struct.pack("<8sQQQQ", AFC_MAGIC, AFC_HDR_LEN + len(data), r_this, pnum, AFC_OP_DATA) + data
                else:
                    resp = struct.pack("<8sQQQQQ", AFC_MAGIC, 48, 48, pnum, AFC_OP_STATUS, 8)
                self._emit_data(sport, c, resp)
            elif op == AFC_OP_GET_DEV_INFO:
                kv = ["Model", "iPhone17,1", "FSBlockSize", "4096", "FSTotalBytes", "68719476736", "FSFreeBytes", "34359738368"]
                data = b"".join(x.encode("utf-8") + b"\x00" for x in kv)
                r_this = (AFC_HDR_LEN + len(data)) if self.legacy_inline_data else AFC_HDR_LEN
                resp = struct.pack("<8sQQQQ", AFC_MAGIC, AFC_HDR_LEN + len(data), r_this, pnum, AFC_OP_DATA) + data
                self._emit_data(sport, c, resp)
            elif op == AFC_OP_FILE_OPEN:
                path = hdr_pl[8:].rstrip(b"\x00").decode("utf-8")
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
                self._emit_data(sport, c, resp)
            elif op == AFC_OP_FILE_CLOSE:
                h = struct.unpack_from("<Q", hdr_pl, 0)[0]
                c["handles"].pop(h, None)
                resp = struct.pack("<8sQQQQQ", AFC_MAGIC, 48, 48, pnum, AFC_OP_STATUS, 0)
                self._emit_data(sport, c, resp)

    def bulk_in(self, max_len: int = 16384, timeout_ms: int = 1000):
        if self.in_queue:
            chunk = self.in_queue.pop(0)
            if len(chunk) > max_len:
                self.in_queue.insert(0, chunk[max_len:])
                chunk = chunk[:max_len]
            return LIBUSB_SUCCESS, chunk
        time.sleep(min(timeout_ms, 30) / 1000.0)
        return LIBUSB_ERROR_TIMEOUT, b""

    def close(self):
        self.closed = True


def _build_minimal_mp4_bytes() -> bytes:
    ftyp = struct.pack(">I4s4sI4s4s", 24, b"ftyp", b"mp42", 0, b"mp42", b"isom")
    mdat_payload = b"\x00\x00\x00\x04ABCD" * 2048  # 16 KiB payload to test multi-segment TCP & AFC
    mdat = struct.pack(">I4s", 8 + len(mdat_payload), b"mdat") + mdat_payload
    moov = struct.pack(">I4s", 16, b"moov") + struct.pack(">I4s", 8, b"free")
    return ftyp + mdat + moov


def run_self_test() -> int:
    mp4_bytes = _build_minimal_mp4_bytes()
    expected_sha = hashlib.sha256(mp4_bytes).hexdigest()
    files = {
        "/DCIM/100APPLE/IMG_0001.JPG": b"\xff\xd8\xff\xe0MOCKJPEG",
        "/DCIM/100APPLE/ScreenRecording_1797792000.MP4": mp4_bytes,
    }
    transport = _MockUSBMuxTransport(files=files, delay_lockdown_attempts=2, split_in_chunks=True, concat_frames=True)
    cli = AppleUSBMuxClient(transport=transport, verbose=False)
    checks = 0
    try:
        # 1. Verify exact f40c regression: recv_exact TimeoutError formats st["buf"] without NameError!
        dead = cli.connect(62078, timeout=2.0) if False else None
        _ = dead
        ld, qt = cli.connect_lockdown_with_retry(wait_ready=10.0, connect_timeout=1.0, rpc_timeout=0.3)
        assert qt.get("Type") == "com.apple.mobile.lockdown", f"bad qt: {qt}"
        assert transport.ld_attempts == 3, f"expected 3 attempts (RST + Timeout + OK), got {transport.ld_attempts}"
        checks += 2

        # 2. Verify explicit recv_exact TimeoutError path (proves st['buf'] NameError is impossible!)
        timed_out_cleanly = False
        try:
            cli.recv_exact(ld, 4, timeout=0.05)
        except TimeoutError as te:
            assert "have 0 B" in str(te), f"unexpected TimeoutError msg: {te}"
            timed_out_cleanly = True
        assert timed_out_cleanly, "expected clean TimeoutError"
        checks += 1

        # 3. Verify GetValue + USB iSerial == UniqueDeviceID
        gv = cli.ld_rpc(ld, {"Request": "GetValue"}).get("Value", {})
        assert gv.get("ProductVersion") == "27.0.1"
        assert gv.get("UniqueDeviceID") == cli.usb_serial
        checks += 2

        # 4. StartService("com.apple.afc") + READ_DIR + FILE_INFO
        sv = cli.ld_rpc(ld, {"Request": "StartService", "Service": "com.apple.afc"})
        afc = cli.connect(sv["Port"], timeout=3.0)
        entries, pnum = cli.afc_list_dir(afc, "/DCIM/100APPLE", pnum_start=1)
        names = [e[0] for e in entries]
        assert "ScreenRecording_1797792000.MP4" in names and "IMG_0001.JPG" in names
        checks += 2

        # 5. Pull MP4 + SHA-256 + ISO BMFF box validation
        with tempfile.TemporaryDirectory() as td:
            out_p = os.path.join(td, "pulled.MP4")
            total, got_sha, _dt, pnum = cli.afc_pull_file(
                afc, "/DCIM/100APPLE/ScreenRecording_1797792000.MP4", out_p, pnum_start=pnum
            )
            assert total == len(mp4_bytes), f"size mismatch {total} != {len(mp4_bytes)}"
            assert got_sha == expected_sha, f"sha mismatch {got_sha} != {expected_sha}"
            ok_mp4, boxes = validate_mp4_top_boxes(out_p)
            assert ok_mp4 and boxes == ["ftyp", "mdat", "moov"], f"bad boxes: {boxes}"
            checks += 3

            # 6. Verify GET_DEV_INFO + aligned error table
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
    checks += 1
    print(f"apple_usb_sync_tool.py --self-test: ALL PASS ({checks}/{checks} checks, 0 failures)")
    return 0


def main():
    ap = argparse.ArgumentParser(description="Apple USB (05ac:12a8) USBMux v2 -> Lockdown -> AFC sync tool")
    ap.add_argument("--info", action="store_true", help="Print Lockdown QueryType + GetValue + USB iSerial check")
    ap.add_argument("--list", default=None, help="List AFC directory (e.g. /DCIM/100APPLE)")
    ap.add_argument("--pull", nargs=2, metavar=("REMOTE", "LOCAL"), help="Pull remote AFC file to local path")
    ap.add_argument(
        "--pull-latest-mp4",
        nargs=2,
        metavar=("REMOTE_DIR", "LOCAL"),
        help="Find newest ScreenRecording_*.MP4 (or *.MP4) in REMOTE_DIR and pull + validate MP4 boxes",
    )
    ap.add_argument("--wait-ready", type=float, default=45.0, help="Seconds to wait/retry for Lockdown readiness (default 45)")
    ap.add_argument("--rpc-timeout", type=float, default=4.0, help="Per-attempt Lockdown QueryType timeout (default 4)")
    ap.add_argument("--verbose", action="store_true", help="Verbose retry & protocol logging to stderr")
    ap.add_argument("--self-test", action="store_true", help="Run automated mock USBMux v2/Lockdown/AFC self-test")
    args = ap.parse_args()

    if args.self_test:
        sys.exit(run_self_test())

    cli = AppleUSBMuxClient(verbose=args.verbose)
    try:
        ld, qt = cli.connect_lockdown_with_retry(wait_ready=args.wait_ready, rpc_timeout=args.rpc_timeout)
        gv = cli.ld_rpc(ld, {"Request": "GetValue"}, timeout=10.0).get("Value", {})
        if args.info:
            print("QueryType:", qt)
            for k in ("DeviceName", "DeviceClass", "ProductType", "ProductVersion", "UniqueDeviceID"):
                print(f"  {k}: {gv.get(k)}")
            if cli.usb_serial:
                match = (cli.usb_serial == gv.get("UniqueDeviceID"))
                print(f"  USB iSerialNumber: {cli.usb_serial} (UDID match={'YES' if match else 'NO'})")

        need_afc = (args.list is not None) or (args.pull is not None) or (args.pull_latest_mp4 is not None)
        if not need_afc:
            return

        sv = cli.ld_rpc(ld, {"Request": "StartService", "Service": "com.apple.afc"}, timeout=10.0)
        if "Port" not in sv:
            raise RuntimeError(f"StartService(com.apple.afc) failed: {sv}")
        afc = cli.connect(int(sv["Port"]), timeout=5.0)
        pnum = 1

        if args.list is not None:
            entries, pnum = cli.afc_list_dir(afc, args.list, pnum_start=pnum)
            print(f"AFC READ_DIR {args.list} ({len(entries)} items):")
            for name, info in entries:
                print(f"  {name:36s} size={info.get('st_size', '?'):>10s} ifmt={info.get('st_ifmt', '?')}")

        if args.pull:
            remote, local = args.pull
            total, sha, dt, pnum = cli.afc_pull_file(afc, remote, local, pnum_start=pnum)
            print(f"APPLE USB AFC PULL OK: {remote} -> {local} ({total} B, {total / 1024 / dt:.1f} KB/s, sha256={sha})")
            if local.lower().endswith(".mp4"):
                ok_mp4, boxes = validate_mp4_top_boxes(local)
                print(f"  MP4 boxes: {boxes} valid={'YES' if ok_mp4 else 'NO'}")

        if args.pull_latest_mp4:
            rdir, local = args.pull_latest_mp4
            entries, pnum = cli.afc_list_dir(afc, rdir, pnum_start=pnum)
            mp4s = [
                (name, int(info.get("st_mtime", "0") or "0"), int(info.get("st_size", "0") or "0"))
                for name, info in entries
                if name.lower().endswith(".mp4")
            ]
            if not mp4s:
                raise RuntimeError(f"no .MP4 files found in {rdir}")
            # Prefer ScreenRecording_*.MP4, newest mtime then lexicographical name
            mp4s.sort(key=lambda x: (1 if x[0].startswith("ScreenRecording_") else 0, x[1], x[0]))
            chosen = mp4s[-1][0]
            remote = rdir.rstrip("/") + "/" + chosen
            total, sha, dt, pnum = cli.afc_pull_file(afc, remote, local, pnum_start=pnum)
            ok_mp4, boxes = validate_mp4_top_boxes(local)
            print(
                f"APPLE USB AFC PULL LATEST OK: {remote} -> {local} "
                f"({total} B, {total / 1024 / dt:.1f} KB/s, sha256={sha}, mp4_valid={ok_mp4}, boxes={boxes})"
            )
    finally:
        cli.close()


if __name__ == "__main__":
    main()
