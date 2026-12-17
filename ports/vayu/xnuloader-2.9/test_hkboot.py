#!/usr/bin/env python3
"""The host tests of the HKBOOT01 slot format (hkboot.h, mkboot_slot.py): offsets, checksums, packing, damage.

Nothing here needs a phone and nothing here writes one: a slot file is made, read back, damaged on purpose and
checked again. Run it from xnuloader/ with `python3 test_hkboot.py` (PASS on the last line, status 0).

What is checked, and why each matters:

  * struct hkboot_header, parsed out of hkboot.h itself, field by field against struct.Struct: the loader and the
    tools must agree on the bytes, and a field added in one place only would be a slot the loader refuses (or, worse,
    one it takes wrongly). sizeof == 512 is what the header's block says.
  * CRC-32 against zlib's (the field the loader checks first) and SHA-256 against hashlib's (the one it will not do
    without: nothing reaches PAYLOAD_BASE before it matches).
  * pack -> verify -> inspect, for each of the three systems, and the flags and os_kind that follow the payload's own
    command line.
  * one damaged byte in the payload, in the header, in the payload's size, and a slot for another partition: each
    must be refused, and the header's CRC-32 must catch its own field before anything else.
  * mkboot_slot.py's exit status: 0 for a slot that is right, 1 for one that is not, 2 for a request it cannot carry
    out.
"""
import hashlib
import os
import re
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import mkboot_slot as M  # noqa: E402  (the tool and the tests share the format on purpose)


def read(path):
    with open(os.path.join(HERE, path), 'r', encoding='ascii', errors='replace') as f:
        return f.read()


def c_struct_fields(path, name):
    """[(field, python format, count)] of `struct name { ... };` in a C header, and its total size (natural alignment)"""
    text = read(path)
    m = re.search(r'struct\s+' + re.escape(name) + r'\s*\{(.*?)\n\};', text, re.S)
    if m is None:
        raise AssertionError(f'{path}: struct {name} not found')
    body = re.sub(r'/\*.*?\*/', '', m.group(1), flags=re.S)
    builtin = {'uint64_t': ('Q', 8), 'uint32_t': ('I', 4), 'uint16_t': ('H', 2), 'uint8_t': ('B', 1), 'char': ('c', 1)}
    fields, offset = [], 0
    for line in body.split(';'):
        line = line.strip()
        if not line:
            continue
        mm = re.match(r'([A-Za-z_][A-Za-z0-9_]*)\s+([A-Za-z_][A-Za-z0-9_]*)\s*(?:\[\s*(\d+)\s*\])?$', line)
        if mm is None:
            raise AssertionError(f'{path}: a line of struct {name} this parser does not know: {line!r}')
        ctype, field, count = mm.group(1), mm.group(2), int(mm.group(3) or 1)
        if ctype not in builtin:
            raise AssertionError(f'{path}: {ctype} is not a type the C struct parser knows')
        fmt, size = builtin[ctype]
        offset += -offset % size                       # natural alignment, as any compiler lays it out
        fields.append((field, fmt, count, offset))
        offset += size * count
    offset += -offset % 8                               # the struct's own alignment: its widest member
    return fields, offset


class StructTest(unittest.TestCase):
    def test_offsets_match_the_python_struct(self):
        fields, size = c_struct_fields('hkboot.h', 'hkboot_header')
        self.assertEqual(size, 512, 'sizeof(struct hkboot_header) must be 512 (hkboot.h, the header block)')
        self.assertEqual([name for name, _f, _c, _o in fields], [name for name, _f in M.HEADER_FIELDS])
        python = '<' + ''.join(fmt * count for _n, fmt, count, _o in fields)
        self.assertEqual(struct.calcsize(python), 512)
        for name, fmt, count, offset in fields:
            prefix = '<' + ''.join(f * c for _n, f, c, _o in fields if _o < offset)
            self.assertEqual(struct.calcsize(prefix), offset, f'{name} is not at offset {offset}')
        # the contract's own table of offsets (hkboot.h, the header comment)
        self.assertEqual([offset for _n, _f, _c, offset in fields],
                         [0, 8, 12, 16, 20, 24, 32, 64, 96, 112, 116, 120, 376])

    def test_python_struct_is_the_header(self):
        self.assertEqual(M.HEADER_ST.size, 512)
        fields, _size = c_struct_fields('hkboot.h', 'hkboot_header')
        self.assertEqual(len(fields), len(M.HEADER_FIELDS))
        for (cname, cfmt, ccount, _o), (pname, pfmt) in zip(fields, M.HEADER_FIELDS):
            self.assertEqual(cname, pname)
            ctype = struct.calcsize('<' + cfmt)
            if pfmt.endswith('s'):
                self.assertEqual(ccount * ctype, int(pfmt[:-1]), f'{cname}: {ccount} x {ctype} bytes against {pfmt}')
            else:
                self.assertEqual(ccount, 1, f'{cname}: one value in the C struct against {pfmt}')
                self.assertEqual(ctype, struct.calcsize('<' + pfmt), f'{cname}: {cfmt} against {pfmt}')

    def test_magic_is_the_text(self):
        self.assertEqual(struct.pack('<Q', M.MAGIC), b'HKBOOT01')


def primes(n):
    out, candidate = [], 2
    while len(out) < n:
        if all(candidate % p for p in out if p * p <= candidate):
            out.append(candidate)
        candidate += 1
    return out


def iroot(value, n):
    """floor(value ** (1/n)) in whole numbers (no float, so nothing rounds off)"""
    if value < 2:
        return value
    lo, hi = 0, 1
    while hi ** n <= value:
        hi <<= 1
    while hi - lo > 1:
        mid = (lo + hi) // 2
        if mid ** n <= value:
            lo = mid
        else:
            hi = mid
    return lo


def sha256_k():
    """FIPS 180-4 4.2.2: the first 32 bits of the fractional parts of the cube roots of the first 64 primes"""
    return [iroot(p << 96, 3) & 0xffffffff for p in primes(64)]


def sha256_h0():
    """FIPS 180-4 5.3.3: the first 32 bits of the fractional parts of the square roots of the first 8 primes"""
    return [iroot(p << 64, 2) & 0xffffffff for p in primes(8)]


class ChecksumTest(unittest.TestCase):
    def test_crc32_is_zlibs(self):
        for data in (b'', b'a', b'HKBOOT01', bytes(range(256)), bytes(4096)):
            self.assertEqual(M.crc32(data), zlib.crc32(data) & 0xffffffff)

    def test_the_header_carries_hashlibs_sha256(self):
        payload = mkpayload('xnu=12377 vayu27=1', kernel=b'\xcf\xfa\xed\xfe' + bytes(64))
        header, _blocks = M.build_header(payload, M.OS_IOS27, 'iOS 27 (HakiOS)', 'ios27', '',
                                         cmdline='xnu=12377 vayu27=1')
        self.assertEqual(M.read_header(header)['payload_sha256'], hashlib.sha256(payload).digest())

    def test_the_loaders_sha256_constants_are_the_standards(self):
        """
        hkboot.h's SHA-256, checked where a mistake is silent: its 64 round constants and its 8 starting words, here
        worked out from their definition (FIPS 180-4: the fractional parts of the cube and square roots of the first
        primes). A C compiler is not needed for that, and a wrong constant would be a digest the phone refuses.
        """
        text = read('hkboot.h')
        k = re.search(r'static const uint32_t k\[64\] = \{(.*?)\};', text, re.S)
        self.assertIsNotNone(k, 'hkboot.h: the SHA-256 round constants are not where this test looks for them')
        self.assertEqual([int(v, 16) for v in re.findall(r'0x([0-9a-fA-F]+)u', k.group(1))], sha256_k())
        h = re.search(r'uint32_t h\[8\] = \{([^;]*)\};', text, re.S)
        self.assertIsNotNone(h, 'hkboot.h: the SHA-256 starting words are not where this test looks for them')
        self.assertEqual([int(v, 16) for v in re.findall(r'0x([0-9a-fA-F]+)u', h.group(1))], sha256_h0())


def mkpayload(cmdline, kernel=b'\xcf\xfa\xed\xfe' + bytes(60), extra=()):
    """an "XNUP" container as mkpayload.py makes one (a payload file, without a boot image around it)"""
    body = b''

    def add(name, data):
        nonlocal body
        body += struct.pack('<16sII', name.encode(), len(data), 0) + data + b'\0' * (-len(data) % 16)

    add('kernel', kernel)
    add('cmdline', cmdline.encode() + b'\0')
    for name, data in extra:
        add(name, data)
    body += b'\0' * 24
    return struct.pack('<II', 0x50554E58, len(body)) + body


def pack(payload, os_kind=M.OS_IOS27, label='iOS 27 (HakiOS)', part='ios27', extra=''):
    header, _blocks = M.build_header(payload, os_kind, label, part, extra,
                                     cmdline=M.parse_xnup(payload, 0).cmdline())
    return bytes(header) + bytes(M.BLOCK_BYTES - len(header)) + payload + bytes(-len(payload) % M.BLOCK_BYTES)


class PackTest(unittest.TestCase):
    def test_each_system_round_trips(self):
        cases = [(M.OS_IOS27, 'xnu=12377 vayu27=1', 'ios27', M.FLAG_XNU12377),
                 (M.OS_MACOS, 'macos_ufs=1 ufs=2 ufs_write=1', 'macos', M.FLAG_MACOS_UFS),
                 (M.OS_IOS16, 'ufs=2 root_apfs=ufs_darwin', 'darwin', 0)]
        for os_kind, cmdline, part, flags in cases:
            payload = mkpayload(cmdline)
            slot = pack(payload, os_kind, M.OS_LABEL[os_kind], part)
            self.assertEqual(M.verify_slot(slot, part), [], f'{part}: a slot of this tool must verify')
            head = M.read_header(slot)
            self.assertEqual(head['parts' if False else 'part_name'], part)
            self.assertEqual(head['os_kind'], os_kind)
            self.assertEqual(head['flags'], flags)
            self.assertEqual(head['payload_size'], len(payload))
            self.assertEqual(head['payload_blocks'], -(-len(payload) // M.BLOCK_BYTES))
            self.assertEqual(head['payload_sha256'], hashlib.sha256(payload).digest())
            self.assertEqual(head['label'], M.OS_LABEL[os_kind])

    def test_os_and_flags_follow_the_payload(self):
        self.assertEqual(M.os_of(M.parse_xnup(mkpayload('macos_ufs=1 ufs=2'), 0)), M.OS_MACOS)
        self.assertEqual(M.os_of(M.parse_xnup(mkpayload('xnu=12377 vayu27=1 ufs=2'), 0)), M.OS_IOS27)
        self.assertEqual(M.os_of(M.parse_xnup(mkpayload('ufs=2 root_apfs=ufs_darwin'), 0)), M.OS_IOS16)
        self.assertEqual(M.flags_of('xnu=12377 macos_ufs=1'), M.FLAG_XNU12377 | M.FLAG_MACOS_UFS)
        self.assertEqual(M.flags_of('macos_ufs=10'), 0)          # only the whole word counts (aud_word)

    def test_extra_cmdline_is_kept(self):
        payload = mkpayload('macos_ufs=1 ufs=2')
        slot = pack(payload, M.OS_MACOS, 'macOS 13.4 (HakiOS)', 'macos', 'ufs_write=1 macos_ufs_cow=1')
        self.assertEqual(M.verify_slot(slot, 'macos'), [])
        self.assertEqual(M.read_header(slot)['extra_cmdline'], 'ufs_write=1 macos_ufs_cow=1')

    def test_the_block_behind_the_header_is_zero(self):
        slot = pack(mkpayload('xnu=12377'))
        self.assertEqual(slot[512:M.BLOCK_BYTES], bytes(M.BLOCK_BYTES - 512))

    def test_a_boot_image_around_the_payload_is_unwrapped(self):
        import gzip
        payload = mkpayload('macos_ufs=1 ufs=2')
        page = 4096
        kernel = gzip.compress(b'\x00' * 4096 + payload, mtime=0)
        header = bytearray(1660)
        header[0:8] = b'ANDROID!'
        struct.pack_into('<I', header, 8, len(kernel))
        struct.pack_into('<I', header, 36, page)
        struct.pack_into('<I', header, 40, 2)
        image = bytes(header) + bytes(page - len(header)) + kernel + bytes(-len(kernel) % page)
        found = M.extract(image)
        self.assertEqual(found.payload, payload)
        self.assertEqual(M.os_of(found), M.OS_MACOS)


class DamageTest(unittest.TestCase):
    def setUp(self):
        self.payload = mkpayload('xnu=12377 vayu27=1 ufs=2')
        self.slot = pack(self.payload)

    def test_a_right_slot_verifies(self):
        self.assertEqual(M.verify_slot(self.slot, 'ios27', 16383), [])

    def test_one_byte_of_the_payload(self):
        damaged = bytearray(self.slot)
        damaged[M.BLOCK_BYTES + 40] ^= 0x01        # (inside the kernel entry: the container still parses)
        problems = M.verify_slot(bytes(damaged), 'ios27')
        self.assertTrue(problems)
        self.assertTrue(any('SHA-256' in p for p in problems), problems)
        # and the loader's own check, which is the same one: nothing reaches PAYLOAD_BASE before it matches
        self.assertNotEqual(hashlib.sha256(bytes(damaged)[M.BLOCK_BYTES:][:M.read_header(self.slot)['payload_size']])
                            .digest(), M.read_header(self.slot)['payload_sha256'])

    def test_one_byte_of_the_header_is_the_crc(self):
        damaged = bytearray(self.slot)
        damaged[64] ^= 0x20              # the label's first letter
        problems = M.verify_slot(bytes(damaged), 'ios27')
        self.assertTrue(any('CRC-32' in p for p in problems), problems)

    def test_a_slot_of_another_partition(self):
        problems = M.verify_slot(self.slot, 'macos')
        self.assertTrue(any('not "macos"' in p or 'for "ios27"' in p for p in problems), problems)

    def test_payload_blocks_beyond_the_slot(self):
        blocks = M.read_header(self.slot)['payload_blocks']
        self.assertGreaterEqual(blocks, 1)
        problems = M.verify_slot(self.slot, 'ios27', blocks - 1)
        self.assertTrue(any('room for' in p for p in problems), problems)

    def test_a_header_with_a_lie_about_its_size(self):
        payload = mkpayload('xnu=12377')
        header, _blocks = M.build_header(payload, M.OS_IOS27, 'iOS 27 (HakiOS)', 'ios27', '')
        values = list(M.HEADER_ST.unpack(header))
        values[3] = len(payload) + 4096                         # payload_size: more than there is
        forged = bytearray(M.HEADER_ST.pack(*values))
        forged[20:24] = bytes(4)
        forged[20:24] = struct.pack('<I', M.crc32(bytes(forged)))   # (and a CRC-32 that is right for the lie)
        slot = bytes(forged) + bytes(-len(forged) % M.BLOCK_BYTES) + payload + bytes(-len(payload) % M.BLOCK_BYTES)
        problems = M.verify_slot(slot)
        self.assertTrue(problems, 'a payload_size past the payload must be refused')
        self.assertTrue(any('SHA-256' in p or 'does not fit' in p or 'holds' in p for p in problems), problems)

    def test_no_magic_no_slot(self):
        self.assertTrue(M.verify_header(bytes(512)))
        self.assertTrue(M.verify_slot(bytes(4096)))


class CommandLineTest(unittest.TestCase):
    """mkboot_slot.py's own exit status, from the outside: 0 right, 1 not right, 2 cannot be done"""

    def run_tool(self, *args):
        return subprocess.run([sys.executable, os.path.join(HERE, 'mkboot_slot.py')] + list(args),
                              capture_output=True, text=True)

    def test_pack_verify_inspect_and_damage(self):
        with tempfile.TemporaryDirectory() as tmp:
            payload_path = os.path.join(tmp, 'payload.bin')
            with open(payload_path, 'wb') as f:
                f.write(mkpayload('macos_ufs=1 ufs=2 ufs_write=1'))
            slot_path = os.path.join(tmp, 'macos.slot')
            r = self.run_tool('pack', payload_path, '-o', slot_path, '--extra-cmdline', 'macos_ufs_fast=1')
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn('macOS 13.4 (HakiOS)', r.stdout)
            r = self.run_tool('verify', slot_path, '--part-name', 'macos', '--max-payload-blocks', '16382')
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn('OK', r.stdout)
            r = self.run_tool('inspect', slot_path)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn('part_name "macos"', r.stdout)
            self.assertIn('macos_ufs_fast=1', r.stdout)
            with open(slot_path, 'rb') as f:
                data = bytearray(f.read())
            data[M.BLOCK_BYTES + 16] ^= 0xff
            with open(slot_path, 'wb') as f:
                f.write(data)
            r = self.run_tool('verify', slot_path)
            self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
            r = self.run_tool('verify', os.path.join(tmp, 'no-such-file'))
            self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
            r = self.run_tool('pack', __file__, '-o', os.path.join(tmp, 'x.slot'))
            self.assertEqual(r.returncode, 2, 'a file that is no payload cannot be packed: ' + r.stdout + r.stderr)


class CSourceTest(unittest.TestCase):
    """the loader's side: hkboot.h's checks are the ones mkboot_slot.py makes, and the slots' places are the contract's"""

    def test_slot_places_are_the_contract(self):
        text = read('hkboot.h')
        self.assertIn('#define HKBOOT_SLOT_IOS27_LBA 6275072ULL', text)
        self.assertIn('#define HKBOOT_SLOT_IOS27_MAX 16383u', text)
        self.assertIn('#define HKBOOT_SLOT_MACOS_LBA 3670016ULL', text)
        self.assertIn('#define HKBOOT_SLOT_MACOS_MAX 16382u', text)

    def test_the_constants_are_the_tools(self):
        text = read('hkboot.h')
        magic = re.search(r'#define HKBOOT_MAGIC\s+0x([0-9a-fA-F]+)ULL', text)
        self.assertIsNotNone(magic)
        self.assertEqual(int(magic.group(1), 16), M.MAGIC)
        self.assertEqual(M.MAGIC, 0x3130544F4F424B48)
        for name, value in (('HKBOOT_VERSION', M.VERSION), ('HKBOOT_OS_IOS16', M.OS_IOS16),
                            ('HKBOOT_OS_IOS27', M.OS_IOS27), ('HKBOOT_OS_MACOS', M.OS_MACOS)):
            m = re.search(r'#define ' + name + r'\s+(\d+)u?\b', text)
            self.assertIsNotNone(m, f'hkboot.h must define {name}')
            self.assertEqual(int(m.group(1)), value, name)
        for name, value in (('HKBOOT_FLAG_XNU12377', M.FLAG_XNU12377), ('HKBOOT_FLAG_MACOS_UFS', M.FLAG_MACOS_UFS)):
            m = re.search(r'#define ' + name + r'\s+\(1u << (\d+)\)', text)
            self.assertIsNotNone(m, f'hkboot.h must define {name}')
            self.assertEqual(1 << int(m.group(1)), value, name)
        m = re.search(r'#define HKBOOT_PAYLOAD_MAX\s+0x([0-9a-fA-F]+)u', text)
        self.assertIsNotNone(m)
        self.assertEqual(int(m.group(1), 16), M.PAYLOAD_MAX)
        self.assertEqual(int(m.group(1), 16), 0x04000000)
        m = re.search(r'#define PAYLOAD_MAX_SIZE\s+0x([0-9a-fA-F]+)ULL', read('loader.c'))
        self.assertIsNotNone(m, 'loader.c: PAYLOAD_MAX_SIZE is not where this test looks for it')
        self.assertEqual(int(m.group(1), 16), M.PAYLOAD_MAX, 'the payload RAM of the loader and of the header differ')

    def test_the_loader_uses_the_header(self):
        text = read('loader.c')
        for needle in ('hkboot_probe_slot(', 'hkboot_load_slot(', 'macos_layout_load(', 'block_write_allowed(',
                       'macos_ufs=1', 'ufs_macos_first=0x', 'ufs_macos_data_blocks=0x'):
            self.assertIn(needle, text, f'loader.c must hold {needle}')
        self.assertIn('#include "hkboot.h"', text)

    def test_the_menu_is_opt_in(self):
        text = read('boot_menu.c')
        self.assertIn('boot_menu_multi=1', text)
        self.assertIn('HKBOOT_SLOT_IOS27_LBA', text)
        self.assertIn('HKBOOT_SLOT_MACOS_LBA', text)
        self.assertIn('Recovery (PBRP)', text)
        self.assertIn('macos_layout.state', text)

    def test_the_macos_identity_is_the_contract(self):
        text = read('loader.c')
        self.assertIn('.first_lba = 41191168, .last_lba = 49579775, .write_first = 3686400', text)
        self.assertIn('.uniq = { 0x8a4e6c10, 0x5641, 0x4955, { 0xad, 0x35, 0x4d, 0x41, 0x43, 0x4f, 0x53, 0x31 } }',
                      text)
        self.assertIn('.layout_block = 3686399', text)


if __name__ == '__main__':
    result = unittest.main(verbosity=2, exit=False)
    ok = result.result.wasSuccessful()
    print('PASS' if ok else 'FAIL')
    sys.exit(0 if ok else 1)
