#!/usr/bin/env python3
"""
mkadt_vayu.py: the device tree an xnu-12377 VAYU kernel (rb-k33 branch vayu/xnu-12377, Scion's SWEET layer) reads,
for the POCO X3 Pro (vayu, SM8150) and for QEMU virt, the two platforms of loader.c that start it (xnu=12377).

The loader writes the tree at run time (loader.c, "--- device tree ---": the window, the RAM disks, the cores the
firmware has left off and the framebuffer are known only then); this script is the contract it is held to, in one
place, with where in the kernel each node and property is read:

  mkadt_vayu.py spec                         the contract: node, property, what it must be, who reads it
  mkadt_vayu.py check LOG|FILE [--print]     a tree against it: a loader log with adt_dump=1 (QEMU), or a raw tree
                [--platform vayu|qemu-virt]  (default: told by /arm-io's device_type)
  mkadt_vayu.py build -o vayu12377.adt       the reference tree of the phone: what the loader writes there, with the
                [--print]                    run-time values of a typical start (core 7, the 1080 x 2400 panel at
                                             0x9C000000, a 6 GiB window); a test vector for check and for the ports
  mkadt_vayu.py dump FILE|LOG                the tree, as text

The format is Apple's flattened device tree (pexpert/gen/device_tree.c): a node is two u32 (properties, children),
its properties (name[32], u32 length with bit 31 a placeholder flag, the value padded to 4), then its children.
Every number here is a fact of the hardware or of the kernel's code: the SM8150's from vayu.dtb and the loader's
platform_vayu (loader.c), the kernel's from the file and line named in the table. Python 3, no other module.
"""
import argparse
import re
import struct
import sys

# ---------------------------------------------------------------------------------------------------------------------
# Apple's flattened device tree


class Node:
    def __init__(self, name, props=None, children=None):
        self.props = [('name', name.encode() + b'\0')]
        for k, v in (props or []):
            self.props.append((k, v))
        self.children = list(children or [])

    @property
    def name(self):
        return self.get('name', b'?\0').rstrip(b'\0').decode(errors='replace')

    def get(self, key, default=None):
        for k, v in self.props:
            if k == key:
                return v
        return default

    def child(self, name):
        for c in self.children:
            if c.name == name:
                return c
        return None

    def find(self, path):
        node = self
        for part in [p for p in path.split('/') if p]:
            node = node.child(part)
            if node is None:
                return None
        return node

    def walk(self, path=''):
        here = path + '/' + self.name if path or self.name != 'device-tree' else ''
        yield (here or '/'), self
        for c in self.children:
            yield from c.walk(here)


def decode(blob, off=0):
    nprops, nchildren = struct.unpack_from('<II', blob, off)
    off += 8
    node = Node('?')
    node.props = []
    for _ in range(nprops):
        name = blob[off:off + 32].split(b'\0', 1)[0].decode(errors='replace')
        length, = struct.unpack_from('<I', blob, off + 32)
        length &= 0x7fffffff
        value = blob[off + 36:off + 36 + length]
        node.props.append((name, value))
        off += 36 + ((length + 3) & ~3)
    for _ in range(nchildren):
        child, off = decode(blob, off)
        node.children.append(child)
    return node, off


def encode(node):
    out = struct.pack('<II', len(node.props), len(node.children))
    for k, v in node.props:
        assert len(k) < 32, k
        out += k.encode().ljust(32, b'\0') + struct.pack('<I', len(v)) + v + b'\0' * (-len(v) % 4)
    for c in node.children:
        out += encode(c)
    return out


def u32(v):
    return struct.pack('<I', v)


def u64(v):
    return struct.pack('<Q', v)


def strs(*items):
    return b''.join(s.encode() + b'\0' for s in items)


def show_value(key, v):
    if v and v[-1:] == b'\0' and all(32 <= c < 127 or c == 0 for c in v[:-1]) and v[:1] != b'\0':
        parts = v[:-1].split(b'\0')
        return ' | '.join(repr(p.decode()) for p in parts)
    if len(v) == 4:
        return '0x%x' % struct.unpack('<I', v)
    if len(v) == 8:
        return '0x%x' % struct.unpack('<Q', v)
    if len(v) in (16, 32) and key in ('reg', 'ranges', 'RAMDisk', 'RAMDisk1'):
        return ' '.join('0x%x' % x for x in struct.unpack('<%dQ' % (len(v) // 8), v))
    if len(v) > 24:
        return '<%d bytes>' % len(v)
    return v.hex()


def dump(root, out=sys.stdout):
    for path, node in root.walk():
        out.write('%s\n' % path)
        for k, v in node.props:
            if k != 'name':
                out.write('    %-34s %s\n' % (k, show_value(k, v)))


def load(path):
    """A raw tree, or the lines of a loader log with adt_dump=1 ("adt <offset>: <hex>")."""
    data = open(path, 'rb').read()
    if b'adt-dump: begin' not in data:
        return decode(data)[0]
    text = data.decode('latin-1')
    m = re.search(r'adt-dump: begin ([0-9a-f]+) bytes', text)
    total = int(m.group(1), 16)
    blob = bytearray(total)
    for off, hx in re.findall(r'^adt ([0-9a-f]+): ([0-9a-f]+)\s*$', text[m.end():].split('adt-dump: end')[0], re.M):
        chunk = bytes.fromhex(hx)
        blob[int(off, 16):int(off, 16) + len(chunk)] = chunk
    return decode(bytes(blob))[0]


# ---------------------------------------------------------------------------------------------------------------------
# The platforms. vayu: loader.c platform_vayu (vayu.dtb, vayuPkg's memory map; devices/poco-x3-pro/README.md);
# qemu-virt: QEMU 9.2 -M virt,gic-version=3 (hw/arm/virt.c's memory map).

PLATFORMS = {
    'vayu': dict(io_base=0x00400000, io_size=0x3FC00000, gic_dist=0x17A00000, gic_redist=0x17A60000, redist_size=0x100000,
                 vtimer=19, uart=None, psci='smc', core_shift=8, cores=8, small=0x0f,
                 cpu_compat=('qcom,kryo485', 'qcom,kryo470', 'arm,armv8'),
                 fb=(0x9C000000, 1080, 2400, 4320)),
    'qemu-virt': dict(io_base=0x08000000, io_size=0x08000000, gic_dist=0x08000000, gic_redist=0x080A0000,
                      redist_size=0x100000, vtimer=27, uart=0x09000000, psci='hvc', core_shift=0, cores=8, small=0,
                      cpu_compat=('arm,cortex-a76', 'qcom,kryo470', 'arm,armv8'), fb=None),
}
ADT_UART_PHANDLE = 0x5c10a000
SEED_BYTES = 256
BOARD_COMPAT = ('xiaomi,vayu', 'qcom,sm8150', 'xiaomi,sweet')

# ---------------------------------------------------------------------------------------------------------------------
# The contract: (node, property, rule, who reads it). Rules: 'node' (the node is there), 'present', 'len=N',
# 'u32=V' / 'u64=V' (V may be a platform key), 'str=S' (one of the strings is S), 'reg=...' (handled in code).
# Paths of the kernel: vayu/xnu-12377 (Scion's xnu c2f63b27 + VAYU, 94e4f19).

CONTRACT = [
    ('/', 'compatible', 'strs:xiaomi,sweet', 'iokit/KernelConfigTables.cpp:44 SweetPlatformExpert IONameMatch '
     '(else IOPanicPlatform: "Unable to find driver for this platform")'),
    ('/', '#address-cells', 'u32=2', 'pexpert/gen/device_tree.c (reg/ranges are 64-bit pairs)'),
    ('/', '#size-cells', 'u32=2', 'pexpert/gen/device_tree.c'),
    ('/chosen', 'random-seed', 'len=%d' % SEED_BYTES, 'osfmk/prng/prng_random.c:75 via pexpert/gen/pe_gen.c:178 '
     '("Expected 256 seed bytes from bootloader, but got 64")'),
    ('/chosen', 'dram-base', 'len=8', 'osfmk/arm/arm_init.c:917 (gDramBase)'),
    ('/chosen', 'dram-size', 'len=8', 'osfmk/arm/arm_init.c:921 (gDramSize)'),
    ('/chosen', 'embedded-panic-log-size', 'len=4', 'pexpert/arm/pe_init.c:169 (with /pram)'),
    ('/chosen', 'debug-enabled', 'u32=1', 'pexpert/arm/pe_init.c:483'),
    ('/chosen', 'firmware-version', 'present', 'pexpert/arm/pe_init.c:500 ("iBoot version")'),
    ('/chosen', 'unique-chip-id', 'len=8', 'pexpert/arm/pe_init.c:516, osfmk ECID in the panic log'),
    ('/chosen', 'effective-production-status-ap', 'len=4', 'osfmk/arm64/cpu.c:1272'),
    ('/chosen', 'psci-method', 'str=psci', 'the PSCI conduit (SweetCPU PSCI CPU_ON; VAYU.h: SMC on the phone)'),
    ('/chosen', 'hakios-bootargs', 'present', 'pexpert/arm/pe_bootargs.c (VAYU: the whole line, boot_args has 1023)'),
    ('/chosen', 'nvram-proxy-data', 'present', 'iokit/Kernel/IONVRAM.cpp:1566 (IOKit asserts without NVRAM)'),
    ('/chosen', 'nvram-bank-size', 'len=4', 'iokit/Kernel/IONVRAM.cpp'),
    ('/chosen/memory-map', '', 'node', 'iokit/bsddev/IOKitBSDInit.cpp:784 ("RAMDisk": md0, the root)'),
    ('/defaults', '', 'node', 'pexpert/arm/pe_serial.c:1098 (panics without it: "Unable to find the \'defaults\' node")'),
    ('/defaults', 'serial-device', 'uart-phandle', 'pexpert/arm/pe_serial.c:1101,1128 (where there is a UART; the '
     'phone has none)'),
    ('/product', '', 'node', 'pexpert/arm/pe_init.c:478,532'),
    ('/options', '', 'node', 'iokit (IODTNVRAM is published on it)'),
    ('/pram', 'reg', 'len=16', 'pexpert/arm/pe_init.c:157-161 (the panic log region)'),
    ('/cpus', '', 'cpus', 'pexpert/arm/pe_identify_machine.c:57, osfmk/arm64/machine_routines.c:1201 (reg = MPIDR, '
     'the first "running"; Aff1 on vayu)'),
    ('/arm-io', 'device_type', 'present', 'pexpert/arm/pe_identify_machine.c:172'),
    ('/arm-io', 'ranges', 'ranges', 'pexpert/arm/pe_identify_machine.c:176 (the SoC base: 0 = "no SoC", no serial)'),
    ('/arm-io/gic', 'compatible', 'str=arm,gic-v3', 'pexpert/arm/pe_fiq.c (GICv3 Group 1, SWEET)'),
    ('/arm-io/gic', 'reg', 'gic-reg', 'pexpert/arm/pe_fiq.c:90-98,416,578'),
    ('/arm-io/gic', 'virtual-timer-intid', 'u32=vtimer', 'pexpert/arm/pe_fiq.c:112 (overrides VAYU.h\'s 19)'),
    ('/arm-io/uart0', 'compatible', 'uart', 'pexpert/arm/pe_serial.c:1207 ("arm,pl011", PL011_UART in VAYU.h)'),
    ('/arm-io/disp0', 'compatible', 'fb:str=sweet,display', 'iokit/Kernel/arm/SweetFramebuffer.cpp (AppleCLCD, '
     'boot_args.Video\'s framebuffer)'),
    ('/arm-io/disp0', 'canvas-width', 'fb:u32=fbw', 'iokit/Kernel/arm/SweetFramebuffer.cpp:9'),
    ('/arm-io/disp0', 'canvas-height', 'fb:u32=fbh', 'iokit/Kernel/arm/SweetFramebuffer.cpp:9'),
    ('/sweet-fbcon', 'reg', 'fb:fbreg', 'pexpert/arm/pe_serial.c:984-986 (the framebuffer console)'),
    ('/sweet-fbcon', 'width', 'fb:u32=fbw', 'pexpert/arm/pe_serial.c:989'),
    ('/sweet-fbcon', 'height', 'fb:u32=fbh', 'pexpert/arm/pe_serial.c:992'),
    ('/sweet-fbcon', 'stride', 'fb:u32=fbs', 'pexpert/arm/pe_serial.c:995 (bytes; at least width * 4)'),
]


def check(root, platform, verbose=True):
    """The tree against CONTRACT on that platform; returns the list of failures."""
    p = PLATFORMS[platform]
    bad = []
    fb_node = root.find('/sweet-fbcon')
    has_fb = fb_node is not None
    say = (lambda *a: print(*a)) if verbose else (lambda *a: None)

    def fail(path, key, why, who):
        bad.append('%s %s: %s  [%s]' % (path, key, why, who))

    for path, key, rule, who in CONTRACT:
        if rule.startswith('fb:'):
            if not has_fb:
                say('  (no framebuffer: %s %s not required)' % (path, key))
                continue
            rule = rule[3:]
        node = root.find(path)
        if node is None:
            if rule == 'uart-phandle' or (rule == 'uart' and p['uart'] is None):
                continue
            fail(path, key or '(node)', 'missing', who)
            continue
        if rule == 'node':
            continue
        if rule == 'cpus':
            cpus = [c for c in node.children if c.get('device_type') == b'cpu\0']
            if not cpus:
                fail(path, '', 'no cpu nodes', who)
                continue
            if cpus[0].get('state') != b'running\0':
                fail(path, 'cpu0 state', 'the first processor must be "running"', who)
            for c in cpus:
                reg = c.get('reg')
                if reg is None or len(reg) != 4:
                    fail(path + '/' + c.name, 'reg', 'missing or not a u32', who)
                    continue
                mpidr = struct.unpack('<I', reg)[0]
                if mpidr & ~(0xff << p['core_shift']) or (mpidr >> p['core_shift']) >= p['cores']:
                    fail(path + '/' + c.name, 'reg', '0x%x is not a core of %s (Aff%d numbering)' % (
                        mpidr, platform, p['core_shift'] // 8), who)
                compat = (c.get('compatible') or b'').split(b'\0')
                if not any(x.decode() in ('qcom,kryo470', 'arm,armv9') for x in compat if x):
                    fail(path + '/' + c.name, 'compatible', 'none of SweetCPU\'s names (qcom,kryo470, arm,armv9)',
                         'iokit/KernelConfigTables.cpp:54')
                for f in ('timebase-frequency', 'fixed-frequency'):
                    if c.get(f) is None:
                        fail(path + '/' + c.name, f, 'missing', 'pexpert/arm/pe_identify_machine.c:70-124')
            continue
        v = node.get(key)
        if v is None:
            if rule == 'uart-phandle' and p['uart'] is None:
                continue
            fail(path, key, 'missing', who)
            continue
        if rule == 'present':
            continue
        if rule.startswith('len='):
            if len(v) != int(rule[4:]):
                fail(path, key, '%d bytes, not %s' % (len(v), rule[4:]), who)
        elif rule.startswith('u32='):
            want = rule[4:]
            want = {'vtimer': p['vtimer'], 'fbw': fb_w(fb_node), 'fbh': fb_h(fb_node), 'fbs': fb_s(fb_node)}.get(want, want)
            want = int(want, 0) if isinstance(want, str) else want
            if len(v) != 4 or struct.unpack('<I', v)[0] != want:
                fail(path, key, '%s, not %s' % (show_value(key, v), want), who)
        elif rule.startswith('str=') or rule.startswith('strs:'):
            want = rule.split('=', 1)[1] if rule.startswith('str=') else rule.split(':', 1)[1]
            if want == 'psci':
                ok = v.rstrip(b'\0').decode() == p['psci']
                if not ok:
                    fail(path, key, '%s, not %s' % (show_value(key, v), p['psci']), who)
                continue
            if want.encode() not in v.split(b'\0'):
                fail(path, key, '%s has no %r' % (show_value(key, v), want), who)
        elif rule == 'ranges':
            if len(v) != 24:
                fail(path, key, '%d bytes, not 24 (child, parent, size)' % len(v), who)
            else:
                c, par, size = struct.unpack('<3Q', v)
                if (c, par, size) != (0, p['io_base'], p['io_size']):
                    fail(path, key, '(0x%x 0x%x 0x%x), not (0 0x%x 0x%x)' % (c, par, size, p['io_base'], p['io_size']), who)
        elif rule == 'gic-reg':
            if len(v) != 32:
                fail(path, key, '%d bytes, not 32' % len(v), who)
            else:
                d, ds, r, rs = struct.unpack('<4Q', v)
                want = (p['gic_dist'] - p['io_base'], 0x10000, p['gic_redist'] - p['io_base'], p['redist_size'])
                if (d, ds, r, rs) != want:
                    fail(path, key, '%s, not %s' % (show_value(key, v), ' '.join(hex(x) for x in want)), who)
        elif rule == 'uart':
            if p['uart'] is None:
                fail(path, key, 'a UART node on a platform without one', who)
            elif b'arm,pl011' not in v.split(b'\0'):
                fail(path, key, show_value(key, v), who)
            elif node.get('AAPL,phandle') != u32(ADT_UART_PHANDLE):
                fail(path, 'AAPL,phandle', 'not 0x%x (/defaults serial-device)' % ADT_UART_PHANDLE, who)
        elif rule == 'uart-phandle':
            if p['uart'] is None:
                fail(path, key, 'names a UART on a platform without one', who)
            elif v != u32(ADT_UART_PHANDLE):
                fail(path, key, show_value(key, v), who)
        elif rule == 'fbreg':
            base, size = struct.unpack('<2Q', v) if len(v) == 16 else (0, 0)
            if len(v) != 16 or size < fb_s(fb_node) * fb_h(fb_node) or fb_s(fb_node) < fb_w(fb_node) * 4:
                fail(path, key, '%s: not stride * height bytes' % show_value(key, v), who)
            elif p['fb'] and base != p['fb'][0]:
                say('  note: the framebuffer is at 0x%x, not the usual 0x%x' % (base, p['fb'][0]))
        else:
            raise SystemExit('mkadt_vayu.py: unknown rule %s' % rule)
    return bad


def fb_w(n):
    return struct.unpack('<I', n.get('width'))[0] if n is not None and n.get('width') else 0


def fb_h(n):
    return struct.unpack('<I', n.get('height'))[0] if n is not None and n.get('height') else 0


def fb_s(n):
    return struct.unpack('<I', n.get('stride'))[0] if n is not None and n.get('stride') else 0


def platform_of(root):
    io = root.find('/arm-io')
    name = io.get('device_type', b'').rstrip(b'\0').decode() if io is not None else ''
    if name not in PLATFORMS:
        raise SystemExit('mkadt_vayu.py: /arm-io device_type %r is none of %s: say --platform' % (name, ', '.join(PLATFORMS)))
    return name


# ---------------------------------------------------------------------------------------------------------------------
# The reference tree of the phone (what loader.c writes for xnu=12377 on vayu), with a typical start's run-time values.

def reference(platform='vayu', window=(0xC0000000, 0x180000000), boot_core=7, loader_core=0):
    p = PLATFORMS[platform]
    timer_hz = 19200000 if platform == 'vayu' else 62500000
    cores = [boot_core] + [c for d in range(1, p['cores']) for c in (boot_core + d, boot_core - d)
                           if 0 <= c < p['cores'] and c != loader_core]
    cpus = []
    for i, core in enumerate(cores):
        props = [('device_type', strs('cpu')), ('compatible', strs(*p['cpu_compat'])),
                 ('state', strs('running' if i == 0 else 'waiting')), ('reg', u32(core << p['core_shift'])),
                 ('cpu-id', u32(i)), ('timebase-frequency', u64(timer_hz)), ('fixed-frequency', u64(timer_hz)),
                 ('clock-frequency', u64(1800000000)), ('bus-frequency', u64(100000000)),
                 ('memory-frequency', u64(100000000)), ('peripheral-frequency', u64(24000000))]
        if (p['small'] >> core) & 1:
            props.append(('small-core', u32(1)))
        cpus.append(Node('cpu%d' % i, props))
    arm_io = [Node('gic', [('device_type', strs('interrupt-controller')), ('compatible', strs('arm,gic-v3')),
                           ('reg', struct.pack('<4Q', p['gic_dist'] - p['io_base'], 0x10000, p['gic_redist'] - p['io_base'],
                                               p['redist_size'])),
                           ('virtual-timer-intid', u32(p['vtimer']))])]
    if p['uart']:
        arm_io.append(Node('uart0', [('device_type', strs('uart')), ('compatible', strs('arm,pl011')),
                                     ('reg', struct.pack('<2Q', p['uart'] - p['io_base'], 0x1000)), ('boot-console', u32(1)),
                                     ('AAPL,phandle', u32(ADT_UART_PHANDLE))]))
    top = []
    if p['fb']:
        base, w, h, stride = p['fb']
        arm_io.append(Node('disp0', [('device_type', strs('display-subsystem')), ('compatible', strs('sweet,display')),
                                     ('canvas-width', u32(w)), ('canvas-height', u32(h))]))
        top.append(Node('sweet-fbcon', [('reg', struct.pack('<2Q', base, stride * h)), ('width', u32(w)),
                                        ('height', u32(h)), ('stride', u32(stride))]))
    defaults = [('kern.vm_compressor', u32(2))]
    if p['uart']:
        defaults.append(('serial-device', u32(ADT_UART_PHANDLE)))
    chosen = Node('chosen', [
        ('random-seed', bytes((i * 37) & 0xff for i in range(SEED_BYTES))), ('dram-base', u64(window[0])),
        ('dram-size', u64(window[1])), ('debug-enabled', u32(1)), ('display-scale', u32(3)), ('display-rotation', u32(0)),
        ('psci-method', strs(p['psci'])), ('hakios-bootargs', strs('debug=0x8 cpus=1 rd=md0 xnu=12377')),
        ('unique-chip-id', u64(0x000052445730001)), ('chip-id', u32(0x8015)), ('board-id', u32(6)),
        ('firmware-version', strs('iBoot-8422.100.650')), ('effective-production-status-ap', u32(1)),
        ('effective-security-mode-ap', u32(1)), ('embedded-panic-log-size', u32(0x80000)),
        ('nvram-bank-size', u32(0x2000)), ('nvram-bank-count', u32(1)), ('nvram-current-bank', u32(0)),
        ('nvram-proxy-data', b'\0' * 0x2000)],
        [Node('memory-map', [('RAMDisk', struct.pack('<2Q', window[0] + 0x08000000, 0x02000000))])])
    root = Node('device-tree', [
        ('compatible', strs('D22AP', 'iPhone10,3', 'AppleARM', *BOARD_COMPAT)), ('model', strs('iPhone10,3')),
        ('target-type', strs('D22')), ('platform-name', strs('t8015')), ('#address-cells', u32(2)), ('#size-cells', u32(2))],
        [chosen, Node('defaults', defaults), Node('product'), Node('options'),
         Node('pram', [('reg', struct.pack('<2Q', 0xF3F00000, 0x80000))]),
         Node('cpus', [], cpus),
         Node('arm-io', [('device_type', strs(platform)), ('ranges', struct.pack('<3Q', 0, p['io_base'], p['io_size'])),
                         ('#address-cells', u32(2)), ('#size-cells', u32(2))], arm_io)] + top)
    return root


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0], formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    sub.add_parser('spec')
    c = sub.add_parser('check')
    c.add_argument('file')
    c.add_argument('--platform', choices=sorted(PLATFORMS))
    c.add_argument('--print', action='store_true')
    b = sub.add_parser('build')
    b.add_argument('-o', '--output', required=True)
    b.add_argument('--platform', default='vayu', choices=sorted(PLATFORMS))
    b.add_argument('--print', action='store_true')
    d = sub.add_parser('dump')
    d.add_argument('file')
    a = ap.parse_args()

    if a.cmd == 'spec':
        for path, key, rule, who in CONTRACT:
            print('%-16s %-30s %-24s %s' % (path, key or '(node)', rule, who))
        return 0
    if a.cmd == 'dump':
        dump(load(a.file))
        return 0
    if a.cmd == 'build':
        root = reference(a.platform)
        blob = encode(root)
        assert decode(blob)[0].find('/chosen').get('random-seed') is not None
        open(a.output, 'wb').write(blob)
        if a.print:
            dump(root)
        bad = check(decode(blob)[0], a.platform, verbose=False)
        print('%s: %d bytes, the %s tree for xnu=12377; check: %s' % (a.output, len(blob), a.platform,
                                                                     'PASS' if not bad else 'FAIL'))
        for x in bad:
            print('  FAIL ' + x)
        return 1 if bad else 0
    root = load(a.file)
    platform = a.platform or platform_of(root)
    if a.print:
        dump(root)
    bad = check(root, platform)
    for x in bad:
        print('FAIL ' + x)
    print('mkadt_vayu.py: %s tree, %d of %d rules: %s' % (platform, len(CONTRACT) - len(bad), len(CONTRACT),
                                                          'PASS' if not bad else 'FAIL'))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
