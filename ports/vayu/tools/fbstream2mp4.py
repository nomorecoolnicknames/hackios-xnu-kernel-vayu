#!/usr/bin/env python3
"""
fbstream2mp4.py: the host's end of vayu_fbstream=1 (the phone's TCP 5144 on en2) as an MP4.

    ./fbstream2mp4.py --out run.mp4 --duration 30

talks the VSF1 protocol (sys/vayu_fbstream.h on the phone's side): it sends the one line of configuration the
phone waits 200 ms for, then reads frames -- a 24-byte header and a payload -- and turns them into RGB24 the way
ffmpeg wants it:

    ffmpeg -y -f rawvideo -pix_fmt rgb24 -s WxH -r 30 -i - -c:v libx264 -preset fast -crf 18 -pix_fmt yuv420p out.mp4

The output has the stream's own frame rate and the frames' own timestamps: a frame goes out when its ts_ms says it
should, a still screen is repeated for as long as it is still (the phone sends 24 bytes a frame for it, not a
picture), and a phone that sends faster than --fps has its extra frames folded into the next one. So the video plays
at 1.0x of what the phone did, whatever the phone's timestamps did.

The decode is pure Python over bytes and bytearray slices -- no numpy, no PIL -- because the phone's own delta and
RLE do the work: a frame of a scrolling list is some rows of tokens, and a row is one slice assignment. Rows are
cached by their contents (a status bar or a line of text converts once, then is copied), which is what makes a
keyframe of 360x800 fit in a frame's time rather than in a second.

    --host      10.11.0.2 (the phone's address on en2)
    --port      5144
    --div       3   (2..8; 3 gives 360x800 from a 1080x2400 phone)
    --fps       30  (1..60; also the output's frame rate, and what --duration is measured in)
    --duration  0   seconds of the stream to record (0: until it ends, or Ctrl-C)
    --out       out.mp4
    --save-raw  PATH  also write the RGB24 frames to a file (rawvideo, for ffmpeg to be pointed at later)
    --ffmpeg    ffmpeg  the binary to run; "" (with --save-raw) writes the frames and nothing else

Ctrl-C ends the recording cleanly: the frames so far are what the MP4 holds.
"""

import argparse
import errno
import os
import shutil
import socket
import struct
import subprocess
import sys
import time

MAGIC = 0x31465356                     # "VSF1"
HDR = struct.Struct("<IIIHHBBHI")      # 24 bytes, little-endian, no padding
HDR_SIZE = HDR.size
FMT_RGB565_ROWRLE = 1
FLAG_KEYFRAME = 0x01
FLAG_UNCHANGED = 0x02

assert HDR_SIZE == 24


def die(message):
    sys.stderr.write("fbstream2mp4: %s\n" % message)
    raise SystemExit(2)


class Reader:
    """exact reads from the socket, buffered: a frame is a header and a payload, and nothing else"""

    def __init__(self, sock, chunk=1 << 20):
        self.sock = sock
        self.chunk = chunk
        self.buf = bytearray()
        self.off = 0

    def _fill(self, need):
        while len(self.buf) - self.off < need:
            if self.off != 0:
                del self.buf[:self.off]
                self.off = 0
            data = self.sock.recv(max(self.chunk, need))
            if not data:
                return False
            self.buf += data
        return True

    def read(self, n):
        if not self._fill(n):
            raise EOFError("the stream ended")
        out = bytes(self.buf[self.off:self.off + n])
        self.off += n
        return out


def rgb565_lut():
    """the 65536 RGB565 words as three bytes each, by bit replication (31 -> 255, 0 -> 0)"""
    table = []
    for v in range(65536):
        r5 = (v >> 11) & 0x1f
        g6 = (v >> 5) & 0x3f
        b5 = v & 0x1f
        table.append(bytes(((r5 << 3) | (r5 >> 2), (g6 << 2) | (g6 >> 4), (b5 << 3) | (b5 >> 2))))
    return table


class Frame:
    """
    The client's picture: RGB565 as it comes off the wire, RGB24 as ffmpeg wants it.

    decode_payload() is the inverse of the phone's vayu_fbs_encode_frame(): a row that is one 0x00 byte is the row
    the previous frame had, a row of 0x01 is tokens until w pixels, and an UNCHANGED frame has no payload at all.
    Rows that were touched are re-made as RGB24; the rest of the picture stays as it was.
    """

    def __init__(self, w, h):
        self.w = w
        self.h = h
        self.rowbytes = w * 2
        self.frame = bytearray(w * h * 2)
        self.rgb = bytearray(w * h * 3)
        self.lut = rgb565_lut()
        self.cache = {}
        self.rows_decoded = 0
        self.rows_reused = 0

    def _row_rgb(self, row_bytes):
        cached = self.cache.get(row_bytes)
        if cached is not None:
            self.rows_reused += 1
            return cached
        vals = struct.unpack("<%dH" % self.w, row_bytes)
        rgb = b"".join(map(self.lut.__getitem__, vals))
        if len(self.cache) >= 8192:
            self.cache.clear()
        self.cache[row_bytes] = rgb
        self.rows_decoded += 1
        return rgb

    def _set_row(self, y):
        off2 = y * self.rowbytes
        off3 = y * self.w * 3
        self.rgb[off3:off3 + self.w * 3] = self._row_rgb(bytes(self.frame[off2:off2 + self.rowbytes]))

    def decode_payload(self, payload, flags):
        if flags & FLAG_UNCHANGED:
            if payload:
                raise ValueError("an UNCHANGED frame with %d bytes of payload" % len(payload))
            return
        w, h, rb = self.w, self.h, self.rowbytes
        frame = self.frame
        o = 0
        n = len(payload)
        for y in range(h):
            if o >= n:
                raise ValueError("the payload ended in row %d of %d" % (y, h))
            op = payload[o]
            o += 1
            if op == 0x00:
                continue
            if op != 0x01:
                raise ValueError("row %d: op 0x%02x" % (y, op))
            base = y * rb
            x = 0
            while x < w:
                if o >= n:
                    raise ValueError("row %d: the payload ended at pixel %d of %d" % (y, x, w))
                c = payload[o]
                o += 1
                count = (c & 0x7f) + 1
                if x + count > w:
                    raise ValueError("row %d: a token of %d past pixel %d of %d" % (y, count, x, w))
                if c & 0x80:
                    if o + 2 > n:
                        raise ValueError("row %d: a repeat token cut short" % y)
                    frame[base + x * 2:base + (x + count) * 2] = payload[o:o + 2] * count
                    o += 2
                else:
                    if o + count * 2 > n:
                        raise ValueError("row %d: a literal run cut short" % y)
                    frame[base + x * 2:base + (x + count) * 2] = payload[o:o + count * 2]
                    o += count * 2
                x += count
            self._set_row(y)
        if o != n:
            raise ValueError("%d bytes left over after %d rows" % (n - o, h))


def read_header(reader):
    wire = reader.read(HDR_SIZE)
    magic, seq, ts_ms, w, h, fmt, flags, _reserved, payload_len = HDR.unpack(wire)
    if magic != MAGIC:
        raise ValueError("not VSF1: magic 0x%08x" % magic)
    if fmt != FMT_RGB565_ROWRLE:
        raise ValueError("fmt %d is not RGB565_ROWRLE" % fmt)
    if w == 0 or h == 0 or payload_len > 64 << 20:
        raise ValueError("%dx%d with %d bytes of payload" % (w, h, payload_len))
    return seq, ts_ms, w, h, flags, payload_len


def main(argv=None):
    ap = argparse.ArgumentParser(description="record vayu_fbstream=1 (TCP 5144 on en2) into an MP4")
    ap.add_argument("--host", default="10.11.0.2", help="the phone (default 10.11.0.2)")
    ap.add_argument("--port", type=int, default=5144, help="the frame stream's port (default 5144)")
    ap.add_argument("--div", type=int, default=3, help="the shrink factor, 2..8 (default 3: 360x800)")
    ap.add_argument("--fps", type=int, default=30, help="frames a second, 1..60 (default 30)")
    ap.add_argument("--duration", type=float, default=0.0, help="seconds to record (0: until it ends)")
    ap.add_argument("--out", default="out.mp4", help="the MP4 (default out.mp4)")
    ap.add_argument("--save-raw", metavar="PATH", help="also write the RGB24 frames here")
    ap.add_argument("--ffmpeg", default="ffmpeg", help="the ffmpeg to run (default ffmpeg)")
    args = ap.parse_args(argv)

    if not 2 <= args.div <= 8:
        die("--div %d is outside 2..8 (the phone clamps, but say what you mean)" % args.div)
    if not 1 <= args.fps <= 60:
        die("--fps %d is outside 1..60" % args.fps)
    sink = None
    if args.ffmpeg == "":
        if not args.save_raw:
            die("--ffmpeg '' needs --save-raw PATH: there is nowhere else for the frames to go")
    elif args.ffmpeg == "ffmpeg":
        found = shutil.which("ffmpeg")
        if found is None:
            if not args.save_raw:
                die("no ffmpeg on PATH (--ffmpeg PATH, or --save-raw PATH to keep the frames and encode later)")
            sys.stderr.write("fbstream2mp4: no ffmpeg on PATH: the frames go to %s and no further\n" % args.save_raw)
            args.ffmpeg = ""
        else:
            args.ffmpeg = found

    # the connection: the one line the phone waits 200 ms for, then frames
    try:
        sock = socket.create_connection((args.host, args.port), timeout=10.0)
    except OSError as exc:
        die("cannot reach %s:%d (%s); is the cable in and vayu_fbstream=1?" % (args.host, args.port, exc))
    sock.settimeout(10.0)
    try:
        sock.sendall(("div=%d fps=%d\n" % (args.div, args.fps)).encode("ascii"))
    except OSError as exc:
        die("the configuration line did not go (%s)" % exc)

    reader = Reader(sock)
    try:
        seq, ts_ms, w, h, flags, payload_len = read_header(reader)
        first_payload = reader.read(payload_len)
    except (EOFError, ValueError, OSError) as exc:
        die("no first frame: %s" % exc)

    frame = Frame(w, h)
    try:
        frame.decode_payload(first_payload, flags)
    except ValueError as exc:
        die("the first frame is not one: %s" % exc)

    ffmpeg_cmd = [args.ffmpeg, "-y", "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", "%dx%d" % (w, h),
                  "-r", str(args.fps), "-i", "-", "-c:v", "libx264", "-preset", "fast", "-crf", "18",
                  "-pix_fmt", "yuv420p", args.out]
    sys.stderr.write("fbstream2mp4: %dx%d from %s:%d at %d fps, %s\n" % (w, h, args.host, args.port, args.fps,
        args.out if args.ffmpeg else args.save_raw))
    if args.ffmpeg:
        sys.stderr.write("fbstream2mp4: %s\n" % " ".join(ffmpeg_cmd))
        try:
            sink = subprocess.Popen(ffmpeg_cmd, stdin=subprocess.PIPE)
        except OSError as exc:
            die("ffmpeg did not start (%s)" % exc)
    raw = open(args.save_raw, "wb") if args.save_raw else None

    # the pacing: the output is the stream's fps, a frame goes out when ts_ms says it is due
    t0 = ts_ms
    emitted = 0
    received = 0
    keyframes = 0
    unchanged = 0
    payload_bytes = 0
    payload_bytes_frame = 0
    written_bytes = 0
    interrupted = False
    started = time.time()

    def emit(count):
        nonlocal emitted, written_bytes
        data = bytes(frame.rgb)
        for _ in range(count):
            if sink is not None:
                try:
                    sink.stdin.write(data)
                except (BrokenPipeError, OSError) as exc:
                    raise SystemExit("ffmpeg stopped taking frames (%s)" % exc)
            if raw is not None:
                raw.write(data)
            emitted += 1
            written_bytes += len(data)

    try:
        emit(1)                                    # the first frame, at once
        seq, ts_ms, flags, payload_len = seq, ts_ms, flags, payload_len
        payload = first_payload
        received = 1
        keyframes = 1 if flags & FLAG_KEYFRAME else 0
        unchanged = 1 if flags & FLAG_UNCHANGED else 0
        payload_bytes = len(first_payload)
        while True:
            seq, ts_ms, w2, h2, flags, payload_len = read_header(reader)
            payload = reader.read(payload_len)
            if w2 != w or h2 != h:
                sys.stderr.write("fbstream2mp4: the frame is now %dx%d (it was %dx%d): stopping\n" % (w2, h2, w, h))
                break
            received += 1
            payload_bytes += payload_len
            payload_bytes_frame = max(payload_bytes_frame, payload_len)
            if flags & FLAG_KEYFRAME:
                keyframes += 1
            if flags & FLAG_UNCHANGED:
                unchanged += 1
            frame.decode_payload(payload, flags)
            elapsed_ms = (ts_ms - t0) & 0xFFFFFFFF
            if args.duration > 0 and elapsed_ms >= args.duration * 1000.0:
                break
            due = int(elapsed_ms * args.fps / 1000.0 + 0.5)
            if due > emitted:
                emit(due - emitted)
    except EOFError:
        sys.stderr.write("fbstream2mp4: the phone closed the stream\n")
    except ValueError as exc:
        sys.stderr.write("fbstream2mp4: a frame did not decode (%s): stopping\n" % exc)
    except KeyboardInterrupt:
        interrupted = True
        sys.stderr.write("fbstream2mp4: Ctrl-C\n")
    except OSError as exc:
        if exc.errno not in (errno.ECONNRESET, errno.EPIPE):
            raise
        sys.stderr.write("fbstream2mp4: the cable went\n")

    if raw is not None:
        raw.close()
    rc = 0
    if sink is not None:
        try:
            if sink.stdin is not None:
                sink.stdin.close()
        except (BrokenPipeError, OSError):
            pass
        rc = sink.wait()

    seconds = (emitted / float(args.fps)) if args.fps else 0.0
    sys.stderr.write("fbstream2mp4: %d frames received (%d keyframes, %d unchanged), %d written, %.2f s of video,"
        " %.1f s of wall clock\n" % (received, keyframes, unchanged, emitted, seconds, time.time() - started))
    if received:
        where = "the video is %.1f MB" % (written_bytes / 1e6) if sink is not None else \
            "the frames are %.1f MB in %s" % (written_bytes / 1e6, args.save_raw)
        sys.stderr.write("fbstream2mp4: the payload was %.1f KB a frame on average, %d bytes at worst; %s\n"
            % (payload_bytes / 1024.0 / received, payload_bytes_frame, where))
    sys.stderr.write("fbstream2mp4: rows converted %d, rows reused %d (a still screen costs nothing)\n"
        % (frame.rows_decoded, frame.rows_reused))
    if rc != 0:
        sys.stderr.write("fbstream2mp4: ffmpeg ended with %d\n" % rc)
        return 1
    if emitted == 0:
        sys.stderr.write("fbstream2mp4: nothing was recorded\n")
        return 1
    sys.stderr.write("fbstream2mp4: %s: %d frames, %.2f s at %d fps\n"
        % (args.out if sink is not None else args.save_raw, emitted, seconds, args.fps))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except BrokenPipeError:
        sys.exit(1)
