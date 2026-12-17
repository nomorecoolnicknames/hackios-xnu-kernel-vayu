#!/usr/bin/env python3
"""Pack, verify and inspect an HKBOOT01 payload slot (the Tri-Boot's iOS 27 and macOS 13.4 ones).

A slot is one block (4096 bytes) at the partition's header LBA -- the HKBOOT01 header, 512 bytes used and the rest
zero -- and the "XNUP" payload behind it, padded to whole blocks. The loader reads it (xnuloader/hkboot.h,
hkboot_probe_slot / hkboot_load_slot in xnuloader/loader.c) and copies the payload over its own only once the
header's SHA-256 is the payload's.

  header: u64 magic "HKBOOT01" | u32 version 1 | u32 os_kind | u32 payload_size | u32 header_crc32
          u64 payload_blocks | u8 sha256[32] | char label[32] | char part_name[16] | u32 flags | u32 reserved
          char extra_cmdline[256] | u8 pad[136]          (little-endian, 512 bytes)

  usage: mkboot_slot.py pack   INPUT -o OUT [--os ios16|ios27|macos] [--label TEXT] [--part-name NAME]
                               [--extra-cmdline TEXT]
         mkboot_slot.py verify SLOT [--part-name NAME]
         mkboot_slot.py inspect SLOT

INPUT is a *-try.img (an Android boot image whose gzipped kernel carries the XNUP container, as mkxnuimg.py builds
them) or a raw "XNUP" container on its own. Without --os the os_kind follows the payload's own command line:
macos_ufs=1 is macOS, xnu=12377 or vayu27=1 is iOS 27, anything else iOS 16.5.

Nothing here writes a phone: a slot file is what an installer puts at the slot's LBA.
"""
import argparse
import hashlib
import struct
import sys
import zlib

MAGIC = 0x3130544F4F424B48            # "HKBOOT01", little-endian at offset 0
VERSION = 1
OS_IOS16, OS_IOS27, OS_MACOS = 1, 2, 3
FLAG_XNU12377 = 1 << 0
FLAG_MACOS_UFS = 1 << 1

HEADER_BYTES = 512
BLOCK_BYTES = 4096
PAYLOAD_MAX = 0x04000000             # the loader's PAYLOAD_MAX_SIZE: the RAM behind PAYLOAD_BASE

XNUP_MAGIC = b'XNUP'
ANDROID_MAGIC = b'ANDROID!'

# struct hkboot_header, field by field (hkboot.h). test_hkboot.py compares this with the C source, offsets included.
HEADER_FIELDS = [
    ('magic', 'Q'),
    ('version', 'I'),
    ('os_kind', 'I'),
    ('payload_size', 'I'),
    ('header_crc32', 'I'),
    ('payload_blocks', 'Q'),
    ('payload_sha256', '32s'),
    ('label', '32s'),
    ('part_name', '16s'),
    ('flags', 'I'),
    ('reserved', 'I'),
    ('extra_cmdline', '256s'),
    ('pad', '136s'),
]
HEADER_ST = struct.Struct('<' + ''.join(fmt for _name, fmt in HEADER_FIELDS))
assert HEADER_ST.size == HEADER_BYTES, HEADER_ST.size

OS_BY_NAME = {'ios16': OS_IOS16, 'ios27': OS_IOS27, 'macos': OS_MACOS}
OS_NAME = {OS_IOS16: 'ios16', OS_IOS27: 'ios27', OS_MACOS: 'macos'}
OS_LABEL = {OS_IOS16: 'iOS 16.5 (HakiOS)', OS_IOS27: 'iOS 27 (HakiOS)', OS_MACOS: 'macOS 13.4 (HakiOS)'}
OS_PART = {OS_IOS16: 'darwin', OS_IOS27: 'ios27', OS_MACOS: 'macos'}


class SlotError(Exception):
    """the input is not a payload, the slot is not right, or the request cannot be carried out"""


# --------------------------------------------------------------------------------------
# the "XNUP" container (xnuloader/mkpayload.py), where mkxnuimg.py puts it inside a boot image
# --------------------------------------------------------------------------------------

class Xnup:
    def __init__(self, payload, entries):
        self.payload = payload               # the container as it is: magic, size, the entries
        self.entries = entries               # [(name, bytes)]

    def get(self, name):
        for n, data in self.entries:
            if n == name:
                return data
        return None

    def cmdline(self):
        raw = self.get('cmdline')
        if raw is None:
            return ''
        return raw.split(b'\0')[0].decode('ascii', 'replace')


def parse_xnup(blob, at):
    """the container at blob[at:], or None when those bytes are not one (mkpayload.py's format)"""
    if blob[at:at + 4] != XNUP_MAGIC or at + 8 > len(blob):
        return None
    size, = struct.unpack_from('<I', blob, at + 4)
    end, p, entries = at + 8 + size, at + 8, []
    if size == 0 or end > len(blob):
        return None
    while p + 24 <= end:
        name, n, _reserved = struct.unpack_from('<16sII', blob, p)
        if name == bytes(16):
            return Xnup(blob[at:end], entries)
        if name[15] != 0 or p + 24 + n > end:
            return None
        entries.append((name.split(b'\0')[0].decode('ascii', 'replace'), blob[p + 24:p + 24 + n]))
        p += 24 + n + (-n % 16)
    return None


def find_xnup(blob):
    """the first container in blob (a whole payload file, or the kernel of a boot image once it is unpacked)"""
    at = blob.find(XNUP_MAGIC)
    while at >= 0:
        found = parse_xnup(blob, at)
        if found is not None:
            return found
        at = blob.find(XNUP_MAGIC, at + 1)
    return None


def android_kernel(data):
    """the kernel section of an Android boot image (*-try.img, header versions 0-2), or None"""
    if data[:8] != ANDROID_MAGIC or len(data) < 48:
        return None
    kernel_size, = struct.unpack_from('<I', data, 8)
    page_size, = struct.unpack_from('<I', data, 36)
    header_version, = struct.unpack_from('<I', data, 40)
    if header_version > 2 or page_size < 512 or page_size > 65536 or page_size & (page_size - 1):
        raise SlotError('an Android boot image with a header this tool does not know '
                        f'(version {header_version}, page size {page_size})')
    if kernel_size == 0 or page_size + kernel_size > len(data):
        raise SlotError('an Android boot image whose kernel is not where its header says')
    return data[page_size:page_size + kernel_size]


def extract(data):
    """the XNUP container of a *-try.img or of a raw payload file"""
    kernel = android_kernel(data)
    if kernel is not None:
        if kernel[:2] != b'\x1f\x8b':
            raise SlotError('the boot image\'s kernel is not gzipped: not an image of mkxnuimg.py')
        z = zlib.decompressobj(16 + zlib.MAX_WBITS)
        try:
            blob = z.decompress(kernel)
        except zlib.error as e:
            raise SlotError(f'the boot image\'s kernel gzip stream is broken: {e}')
        if not z.eof:
            raise SlotError('the boot image\'s kernel gzip stream is incomplete')
        found = find_xnup(blob)
        if found is None:
            raise SlotError('no "XNUP" payload in the boot image\'s kernel')
        return found
    found = find_xnup(data)
    if found is None:
        raise SlotError('no "XNUP" payload in the file: neither a *-try.img of mkxnuimg.py nor a payload of '
                        'mkpayload.py')
    return found


def os_of(payload):
    """the system a payload is, in the words its own command line carries (the loader\'s OS_GUARD, pack_probe_verify)"""
    words = payload.cmdline().split()
    if 'macos_ufs=1' in words:
        return OS_MACOS
    if 'xnu=12377' in words or 'vayu27=1' in words:
        return OS_IOS27
    return OS_IOS16


def flags_of(cmdline):
    """what the header's flags say about the payload, in the words its command line carries"""
    words = cmdline.split()
    flags = 0
    if 'xnu=12377' in words or 'vayu27=1' in words:
        flags |= FLAG_XNU12377
    if 'macos_ufs=1' in words:
        flags |= FLAG_MACOS_UFS
    return flags


# --------------------------------------------------------------------------------------
# the header
# --------------------------------------------------------------------------------------

def crc32(data):
    """CRC-32 IEEE 802.3, reflected, 0xedb88320: hkboot_crc32() in hkboot.h, ufs_crc32() in loader.c, zlib's"""
    return zlib.crc32(data) & 0xffffffff


def build_header(payload_bytes, os_kind, label, part_name, extra_cmdline, flags=None, cmdline=''):
    if not 0 < len(payload_bytes) <= PAYLOAD_MAX:
        raise SlotError(f'the payload is {len(payload_bytes)} bytes: it must be 1 .. {PAYLOAD_MAX}')
    if payload_bytes[:4] != XNUP_MAGIC:
        raise SlotError('the payload does not begin with "XNUP"')
    if os_kind not in OS_NAME:
        raise SlotError(f'no such os kind: {os_kind}')
    if flags is None:
        flags = flags_of(cmdline)
    text = label.encode('ascii', 'replace')
    if not text or b'\0' in text or len(text) > 31:
        raise SlotError('the label is empty, holds a NUL, or is longer than 31 bytes')
    part = part_name.encode('ascii', 'replace')
    if not part or b'\0' in part or len(part) > 15:
        raise SlotError('the partition name is empty, holds a NUL, or is longer than 15 bytes')
    extra = (extra_cmdline or '').encode('ascii', 'replace')
    if b'\0' in extra or len(extra) > 255:
        raise SlotError('the extra command line holds a NUL, or is longer than 255 bytes')
    blocks = -(-len(payload_bytes) // BLOCK_BYTES)
    header = HEADER_ST.pack(
        MAGIC, VERSION, os_kind, len(payload_bytes), 0, blocks, hashlib.sha256(payload_bytes).digest(),
        text, part, flags, 0, extra, bytes(136))
    first = bytearray(header[:HEADER_BYTES])
    first[20:24] = bytes(4)                     # the CRC is of the header with its own field zero
    crc = crc32(bytes(first))
    return HEADER_ST.pack(
        MAGIC, VERSION, os_kind, len(payload_bytes), crc, blocks, hashlib.sha256(payload_bytes).digest(),
        text, part, flags, 0, extra, bytes(136)), blocks


def read_header(block):
    """what a 512-byte header says, as a dict; its CRC is checked by verify_header()"""
    if len(block) < HEADER_BYTES:
        raise SlotError('the header is shorter than 512 bytes')
    values = HEADER_ST.unpack(block[:HEADER_BYTES])
    out = {name: value for (name, _fmt), value in zip(HEADER_FIELDS, values)}
    out['label'] = out['label'].split(b'\0')[0].decode('ascii', 'replace')
    out['part_name'] = out['part_name'].split(b'\0')[0].decode('ascii', 'replace')
    out['extra_cmdline'] = out['extra_cmdline'].split(b'\0')[0].decode('ascii', 'replace')
    return out


def verify_header(block, part_name=None, max_payload_blocks=None):
    """what is wrong with this header block, as a list of lines (empty: it is right).

    The same checks as hkboot_header_parse() in hkboot.h: the magic, the CRC-32 with the field zeroed, the version,
    the partition's name, and the payload's size and blocks.
    """
    problems = []
    if len(block) < HEADER_BYTES:
        return [f'the header is {len(block)} bytes, not {HEADER_BYTES}']
    head = read_header(block)
    if head['magic'] != MAGIC:
        problems.append(f'no HKBOOT01 magic (0x{head["magic"]:016x})')
        return problems                     # (nothing else in the block can be believed)
    zeroed = bytearray(block[:HEADER_BYTES])
    zeroed[20:24] = bytes(4)
    if crc32(bytes(zeroed)) != head['header_crc32']:
        problems.append(f'its CRC-32 is 0x{crc32(bytes(zeroed)):08x}, and the header says '
                        f'0x{head["header_crc32"]:08x}')
    if head['version'] != VERSION:
        problems.append(f'its version is {head["version"]}, not {VERSION}')
    if part_name is not None and head['part_name'] != part_name:
        problems.append(f'it is for "{head["part_name"]}", not "{part_name}"')
    if not 0 < head['payload_size'] <= PAYLOAD_MAX:
        problems.append(f'its payload size is {head["payload_size"]}: 1 .. {PAYLOAD_MAX} is what the loader takes')
    if head['payload_blocks'] == 0:
        problems.append('its payload blocks are 0')
    if max_payload_blocks is not None and head['payload_blocks'] > max_payload_blocks:
        problems.append(f'its payload is {head["payload_blocks"]} blocks, and the slot has room for '
                        f'{max_payload_blocks}')
    if head['payload_blocks'] * BLOCK_BYTES < head['payload_size']:
        problems.append(f'its {head["payload_blocks"]} blocks hold {head["payload_blocks"] * BLOCK_BYTES} bytes, '
                        f'fewer than its payload size {head["payload_size"]}')
    return problems


def verify_slot(data, part_name=None, max_payload_blocks=None):
    """what is wrong with this slot file, as a list of lines (empty: it is right)"""
    problems = verify_header(data, part_name, max_payload_blocks)
    if len(data) < HEADER_BYTES or data[:8] != struct.pack('<Q', MAGIC):
        return problems                     # (no header there: nothing behind it means anything)
    head = read_header(data)
    need = head['payload_blocks'] * BLOCK_BYTES
    payload = data[BLOCK_BYTES:BLOCK_BYTES + need]
    if need == 0:
        return problems                     # (no payload said: nothing to check)
    if len(payload) < need:
        problems.append(f'the file holds {len(payload)} bytes behind the header block, and the payload needs {need}')
    elif payload[:4] != XNUP_MAGIC:
        problems.append('what is behind the header is not an "XNUP" payload')
    elif not 0 < head['payload_size'] <= len(payload):
        problems.append(f'its payload size {head["payload_size"]} does not fit in its {len(payload)} bytes')
    else:
        digest = hashlib.sha256(payload[:head['payload_size']]).digest()
        if digest != head['payload_sha256']:
            problems.append('the payload is not the one the header names (SHA-256 differs): '
                            f'{digest.hex()[:16]}... against {head["payload_sha256"].hex()[:16]}...')
        found = parse_xnup(payload, 0)
        if found is None:
            problems.append('the payload does not parse as an XNUP container')
        elif len(found.payload) != head['payload_size']:
            problems.append(f'the XNUP container is {len(found.payload)} bytes, and the header says '
                            f'{head["payload_size"]}')
    if len(data) % BLOCK_BYTES:
        problems.append(f'the file is {len(data)} bytes, not whole blocks of {BLOCK_BYTES}')
    return problems


def describe(head):
    lines = [
        f'magic 0x{head["magic"]:016x} ("HKBOOT01")',
        f'version {head["version"]}',
        f'os kind {head["os_kind"]} ({OS_NAME.get(head["os_kind"], "?")})',
        f'payload {head["payload_size"]} bytes in {head["payload_blocks"]} blocks',
        f'sha256 {head["payload_sha256"].hex()}',
        f'label "{head["label"]}"',
        f'part_name "{head["part_name"]}"',
        f'flags 0x{head["flags"]:x}' + (' (xnu=12377)' if head['flags'] & FLAG_XNU12377 else '') +
        (' (macos_ufs)' if head['flags'] & FLAG_MACOS_UFS else ''),
        f'header crc32 0x{head["header_crc32"]:08x}',
    ]
    if head['extra_cmdline']:
        lines.append(f'extra command line "{head["extra_cmdline"]}"')
    return lines


# --------------------------------------------------------------------------------------

def cmd_pack(args):
    with open(args.input, 'rb') as f:
        data = f.read()
    payload = extract(data)
    os_kind = OS_BY_NAME[args.os] if args.os else os_of(payload)
    label = args.label if args.label else OS_LABEL[os_kind]
    part_name = args.part_name if args.part_name else OS_PART[os_kind]
    header, blocks = build_header(payload.payload, os_kind, label, part_name, args.extra_cmdline,
                                  cmdline=payload.cmdline())
    out = bytearray(header)
    out += bytes(BLOCK_BYTES - len(out))
    out += payload.payload
    out += bytes(blocks * BLOCK_BYTES - len(payload.payload))
    problems = verify_slot(bytes(out), part_name, None)
    if problems:
        raise SlotError('the slot this tool would write is not right: ' + '; '.join(problems))
    with open(args.output, 'wb') as f:
        f.write(out)
    print(f'{args.output}: {len(out)} bytes: "{label}" for {part_name}, {len(payload.payload)} bytes of payload '
          f'in {blocks} blocks, sha256 {hashlib.sha256(payload.payload).hexdigest()[:16]}...')
    if payload.cmdline():
        print(f'  its own command line: {payload.cmdline()}')
    if args.extra_cmdline:
        print(f'  and the extra arguments this header adds: {args.extra_cmdline}')
    return 0


def cmd_verify(args):
    with open(args.slot, 'rb') as f:
        data = f.read()
    problems = verify_slot(data, args.part_name, args.max_payload_blocks)
    if problems:
        for p in problems:
            print(f'{args.slot}: {p}')
        return 1
    head = read_header(data)
    print(f'{args.slot}: OK: "{head["label"]}" for "{head["part_name"]}", os {OS_NAME.get(head["os_kind"], "?")}, '
          f'{head["payload_size"]} bytes in {head["payload_blocks"]} blocks, sha256 '
          f'{head["payload_sha256"].hex()[:16]}..., flags 0x{head["flags"]:x}')
    return 0


def cmd_inspect(args):
    with open(args.slot, 'rb') as f:
        data = f.read()
    head = read_header(data)
    for line in describe(head):
        print(line)
    print(f'file {len(data)} bytes ({len(data) / BLOCK_BYTES:.2f} blocks of {BLOCK_BYTES})')
    problems = verify_slot(data, args.part_name, args.max_payload_blocks)
    if problems:
        print('NOT right:')
        for p in problems:
            print(f'  {p}')
    else:
        print('right, as the loader checks it (hkboot_header_parse, hkboot_load_slot)')
    return 1 if problems else 0


def main(argv):
    ap = argparse.ArgumentParser(description='Pack, verify and inspect an HKBOOT01 payload slot (xor: the Tri-Boot).')
    sub = ap.add_subparsers(dest='command', required=True)

    p = sub.add_parser('pack', help='a *-try.img, or a raw XNUP payload, into a slot file')
    p.add_argument('input', metavar='INPUT')
    p.add_argument('-o', '--output', required=True)
    p.add_argument('--os', choices=sorted(OS_BY_NAME), help='the system it is (default: from its own command line)')
    p.add_argument('--label', help='the menu\'s label (default: the system\'s, as the Tri-Boot\'s menu has it)')
    p.add_argument('--part-name', help='the partition it belongs to (default: darwin / ios27 / macos)')
    p.add_argument('--extra-cmdline', help='boot-args the slot adds behind the payload\'s own')
    p.set_defaults(func=cmd_pack)

    for name, help_text in (('verify', 'check a slot file as the loader would'),
                            ('inspect', 'say what a slot file holds')):
        p = sub.add_parser(name, help=help_text)
        p.add_argument('slot', metavar='SLOT')
        p.add_argument('--part-name', help='the partition it must be for (default: any)')
        p.add_argument('--max-payload-blocks', type=int, default=None,
                       help='the slot\'s room, as the loader knows it (ios27 16383, macos 16382)')
        p.set_defaults(func=cmd_verify if name == 'verify' else cmd_inspect)

    args = ap.parse_args(argv)
    try:
        return args.func(args)
    except (SlotError, OSError) as e:
        print(f'mkboot_slot.py: {e}', file=sys.stderr)
        return 2


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
