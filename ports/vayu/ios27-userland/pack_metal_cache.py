#!/usr/bin/env python3
"""pack_metal_cache.py -- pack *.stage files into a deterministic VMC1 .gz archive (f33).

Format matches vayu_preboot_logic.h byte-for-byte:
    "VMC1" (4 bytes)
    u32 little-endian entry count
    for each entry (sorted by name):
        u16 little-endian name_len
        u32 little-endian data_len
        name bytes (safe basename, no '/', '\\', '..', NUL or control chars)
        data bytes
The raw VMC1 stream is compressed with zlib gzip wrapper (windowBits=31, level 6,
memLevel 8, default strategy) in one stream: mtime 0, deterministic bytes identical to
vmc_bundle_write_gz() in vayu_preboot_logic.h.

Usage:
    pack_metal_cache.py <input_dir> <output.gz>
    pack_metal_cache.py --unpack <archive.gz> <output_dir>
    pack_metal_cache.py --list <archive.gz>
    pack_metal_cache.py --verify <archive.gz> <input_dir>
"""
import os
import struct
import sys
import zlib

MAGIC = b"VMC1"
MAX_ENTRIES = 4096
MAX_NAME = 128
MAX_ENTRY = 64 * 1024 * 1024
MAX_TOTAL = 256 * 1024 * 1024


class VmcError(Exception):
    pass


def safe_name(name):
    if not isinstance(name, str):
        raise VmcError("name is not a string")
    raw = name.encode("utf-8")
    if len(raw) == 0 or len(raw) > MAX_NAME:
        raise VmcError("bad name length: %r" % (name,))
    if name in (".", "..") or ".." in name or "/" in name or "\\" in name:
        raise VmcError("unsafe path component: %r" % (name,))
    for b in raw:
        if b < 0x20 or b == 0x7F:
            raise VmcError("control character in name: %r" % (name,))
    return raw


def serialize(entries):
    if len(entries) > MAX_ENTRIES:
        raise VmcError("too many entries")
    total = 0
    for name, data in entries:
        total += len(data)
        if len(data) > MAX_ENTRY:
            raise VmcError("entry too large: %s" % name)
        if total > MAX_TOTAL:
            raise VmcError("bundle too large")
    out = bytearray()
    out += MAGIC
    out += struct.pack("<I", len(entries))
    for name, data in entries:
        nb = safe_name(name)
        if len(data) > MAX_ENTRY:
            raise VmcError("entry too large: %s" % name)
        out += struct.pack("<HI", len(nb), len(data))
        out += nb
        out += data
    return bytes(out)


def gzip_compress(raw):
    co = zlib.compressobj(6, zlib.DEFLATED, 31, 8, zlib.Z_DEFAULT_STRATEGY)
    return co.compress(raw) + co.flush()


def gzip_decompress(blob):
    try:
        do = zlib.decompressobj(31)
        out = do.decompress(blob) + do.flush()
        if not do.eof or do.unused_data:
            raise VmcError("truncated or trailing gzip data")
        return out
    except zlib.error as exc:
        raise VmcError("gzip error: %s" % exc)


def parse(raw):
    if len(raw) < 4 or raw[:4] != MAGIC:
        raise VmcError("bad magic (expected VMC1)")
    if len(raw) == 4:
        return []
    entries = []

    def parse_form(counted):
        at = 4
        want = None
        if counted:
            if len(raw) < 8:
                raise VmcError("truncated count")
            want = struct.unpack_from("<I", raw, at)[0]
            at += 4
            if want > MAX_ENTRIES:
                raise VmcError("too many entries")
            if want == 0:
                if at != len(raw):
                    raise VmcError("trailing bytes after empty bundle")
                return []
        out = []
        total = 0
        while (not counted) or len(out) < want:
            if at == len(raw):
                if not counted:
                    break
                raise VmcError("truncated entry count")
            if len(raw) - at < 6:
                raise VmcError("truncated entry header")
            nlen, dlen = struct.unpack_from("<HI", raw, at)
            at += 6
            if nlen == 0 or nlen > MAX_NAME:
                raise VmcError("bad name length")
            if dlen > MAX_ENTRY:
                raise VmcError("entry too large")
            if total + dlen > MAX_TOTAL:
                raise VmcError("bundle too large")
            if len(raw) - at < nlen + dlen:
                raise VmcError("truncated entry data")
            nb = raw[at:at + nlen]
            at += nlen
            try:
                name = nb.decode("utf-8")
            except UnicodeDecodeError:
                raise VmcError("name is not UTF-8")
            safe_name(name)
            if any(n == name for n, _ in out):
                raise VmcError("duplicate entry: %s" % name)
            data = raw[at:at + dlen]
            at += dlen
            out.append((name, data))
            total += dlen
        if counted and len(out) != want:
            raise VmcError("truncated entry count")
        if counted and at != len(raw):
            raise VmcError("trailing bytes")
        return out

    try:
        return parse_form(True)
    except VmcError as first:
        if "unsafe path" in str(first):
            raise
        try:
            return parse_form(False)
        except VmcError:
            raise first


def atomic_write(path, data, mode=0o644):
    tmp = path + ".tmp"
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    try:
        view = memoryview(data)
        while view:
            n = os.write(fd, view)
            view = view[n:]
        os.fsync(fd)
        os.fchmod(fd, mode)
    finally:
        os.close(fd)
    os.replace(tmp, path)


def cmd_pack(in_dir, out_path):
    names = sorted(n for n in os.listdir(in_dir) if (n.endswith(".stage") or n.endswith(".kernel")) and os.path.isfile(os.path.join(in_dir, n)))
    entries = []
    for name in names:
        safe_name(name)
        with open(os.path.join(in_dir, name), "rb") as f:
            data = f.read()
        entries.append((name, data))
    raw = serialize(entries)
    gz = gzip_compress(raw)
    atomic_write(out_path, gz, 0o644)
    print("pack_metal_cache: packed %d stage(s), %d raw bytes, %d gz bytes -> %s" %
          (len(entries), len(raw), len(gz), out_path))


def cmd_unpack(arch_path, out_dir):
    with open(arch_path, "rb") as f:
        blob = f.read()
    raw = gzip_decompress(blob)
    entries = parse(raw)
    os.makedirs(out_dir, mode=0o1777, exist_ok=True)
    for name, data in entries:
        atomic_write(os.path.join(out_dir, name), data, 0o644)
    print("pack_metal_cache: unpacked %d stage(s) -> %s" % (len(entries), out_dir))


def cmd_list(arch_path):
    with open(arch_path, "rb") as f:
        blob = f.read()
    entries = parse(gzip_decompress(blob))
    for name, data in entries:
        print("%s %d" % (name, len(data)))
    return entries


def cmd_verify(arch_path, in_dir):
    with open(arch_path, "rb") as f:
        entries = parse(gzip_decompress(f.read()))
    names = sorted(n for n in os.listdir(in_dir) if (n.endswith(".stage") or n.endswith(".kernel")) and os.path.isfile(os.path.join(in_dir, n)))
    if [n for n, _ in entries] != names:
        raise VmcError("archive entries differ from directory")
    for name, data in entries:
        with open(os.path.join(in_dir, name), "rb") as f:
            if f.read() != data:
                raise VmcError("data mismatch for %s" % name)
    print("pack_metal_cache: verified %d stage(s)" % len(entries))


def main(argv):
    if len(argv) == 3 and argv[1] == "--list":
        cmd_list(argv[2])
        return 0
    if len(argv) == 4 and argv[1] == "--unpack":
        cmd_unpack(argv[2], argv[3])
        return 0
    if len(argv) == 4 and argv[1] == "--verify":
        cmd_verify(argv[2], argv[3])
        return 0
    if len(argv) == 3 and not argv[1].startswith("--"):
        cmd_pack(argv[1], argv[2])
        return 0
    sys.stderr.write(__doc__)
    return 2


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv))
    except (VmcError, OSError) as exc:
        sys.stderr.write("pack_metal_cache: error: %s\n" % exc)
        sys.exit(1)
