"""Reports what a Speed.exe is: version-1.4 layout, copy protection, disc-check imports, and how its code differs
from the executable the recompilation is generated from.

Usage: python -I tools/exe_report.py <Speed.exe> [--reference <the Speed.exe of tools/recompiler/generate.py>]

Nothing is written or changed. Python 3 standard library only; run it with -I on files from a disc or a download.

What the answers mean for the port (docs/PORTMASTER_PLAN.md, "Running without a patched executable"):
- no copy-protection wrapper and readable code: the original executable can be recompiled as it is, with its disc
  check, and the runtime satisfies the check with the player's own disc image (a virtual CD drive);
- a wrapper (SafeDisc, SecuROM, ...): its code is encrypted on disc and its check reads the physical disc, so an
  image cannot satisfy it; the port cannot use that executable.
"""

import argparse
import hashlib
import math
import struct
import sys

PINNED_SHA256 = 'c0fad450912952f53809a54690d235aa8b4e25b9f46650693c7cbee1b4c074b7'
IMAGE_BASE = 0x400000

# Section names and byte strings left by copy-protection wrappers.
WRAPPER_SECTIONS = {
    'stxt774': 'SafeDisc 2', 'stxt371': 'SafeDisc 2', '.txt': 'SafeDisc 1 (with .txx)', '.txx': 'SafeDisc 1',
    '.securom': 'SecuROM', '.cms_t': 'SecuROM 4', '.cms_d': 'SecuROM 4', '.laserlo': 'LaserLock',
    '.tages': 'TAGES', '.starforce': 'StarForce', '.sforce': 'StarForce', '.bind': 'Steam/other binder',
}
WRAPPER_STRINGS = [
    (b'BoG_ *90.0&!!  Yy>', 'SafeDisc signature'),
    (b'~DF394B.tmp', 'SafeDisc loader file'),
    (b'secdrv', 'SafeDisc driver name'),
    (b'AddD\x03\x00\x00\x00', 'SecuROM data marker'),
    (b'.securom', 'SecuROM section name'),
    (b'protect.dll', 'StarForce helper'),
]
# Imports a disc check uses.
DISC_IMPORTS = {'GetDriveTypeA', 'GetDriveTypeW', 'GetVolumeInformationA', 'GetVolumeInformationW',
                'GetLogicalDrives', 'GetLogicalDriveStringsA', 'DeviceIoControl', 'mciSendStringA',
                'mciSendCommandA', 'QueryDosDeviceA'}


def u16(b, o):
    return struct.unpack_from('<H', b, o)[0]


def u32(b, o):
    return struct.unpack_from('<I', b, o)[0]


def entropy(data):
    if not data:
        return 0.0
    counts = [0] * 256
    for byte in data:
        counts[byte] += 1
    n = float(len(data))
    return -sum(c / n * math.log2(c / n) for c in counts if c)


class Pe:
    def __init__(self, path):
        with open(path, 'rb') as f:
            self.data = f.read()
        b = self.data
        if len(b) < 0x40 or b[:2] != b'MZ':
            raise ValueError('not an MZ executable')
        pe = u32(b, 0x3c)
        if b[pe:pe + 4] != b'PE\0\0':
            raise ValueError('not a PE executable')
        self.sha256 = hashlib.sha256(b).hexdigest()
        count = u16(b, pe + 6)
        opt = pe + 24
        self.base = u32(b, opt + 28)
        self.entry = u32(b, opt + 16)
        self.import_rva = u32(b, opt + 104)
        table = opt + u16(b, pe + 20)
        self.sections = []
        for i in range(count):
            e = table + 40 * i
            name = b[e:e + 8].rstrip(b'\0').decode('latin-1')
            vsize, rva, rsize, raw, flags = u32(b, e + 8), u32(b, e + 12), u32(b, e + 16), u32(b, e + 20), u32(b, e + 36)
            self.sections.append((name, rva, vsize, raw, rsize, flags, b[raw:raw + rsize]))

    def section_at(self, rva):
        for s in self.sections:
            if s[1] <= rva < s[1] + max(s[2], s[4]):
                return s
        return None

    def offset(self, rva):
        s = self.section_at(rva)
        return None if s is None else s[3] + rva - s[1]

    def cstring(self, rva):
        o = self.offset(rva)
        if o is None:
            return '?'
        end = self.data.find(b'\0', o)
        return self.data[o:end].decode('latin-1')

    def imports(self):
        result = []
        o = self.offset(self.import_rva) if self.import_rva else None
        while o is not None and o + 20 <= len(self.data):
            thunk, name_rva, first = u32(self.data, o), u32(self.data, o + 12), u32(self.data, o + 16)
            if not name_rva:
                break
            dll = self.cstring(name_rva)
            t = self.offset(thunk or first)
            while t is not None and t + 4 <= len(self.data):
                v = u32(self.data, t)
                if not v:
                    break
                result.append((dll, '#%d' % (v & 0xffff) if v & 0x80000000 else self.cstring(v + 2)))
                t += 4
            o += 20
        return result


def diff_ranges(a, b, gap=16):
    """Ranges (start, end) of differing bytes, joined when closer than gap."""
    ranges = []
    for i in range(min(len(a), len(b))):
        if a[i] != b[i]:
            if ranges and i - ranges[-1][1] <= gap:
                ranges[-1][1] = i + 1
            else:
                ranges.append([i, i + 1])
    if len(a) != len(b):
        ranges.append([min(len(a), len(b)), max(len(a), len(b))])
    return ranges


def main():
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    parser.add_argument('exe')
    parser.add_argument('--reference', help='the Speed.exe the recompilation is generated from')
    args = parser.parse_args()

    exe = Pe(args.exe)
    print('file     %s' % args.exe)
    print('size     %d bytes, SHA-256 %s%s' % (len(exe.data), exe.sha256,
                                               '  (the one generate.py pins)' if exe.sha256 == PINNED_SHA256 else ''))
    print('base     0x%08x%s, entry 0x%08x' % (exe.base, '' if exe.base == IMAGE_BASE else '  (not 0x400000)',
                                                exe.base + exe.entry))
    entry_section = exe.section_at(exe.entry)
    print('entry in %s' % (entry_section[0] if entry_section else '(no section)'))
    print()
    print('%-9s %-10s %-9s %-9s %-8s %-7s %s' % ('section', 'address', 'vsize', 'rawsize', 'flags', 'entropy', 'sha256'))
    wrappers = []
    for name, rva, vsize, raw, rsize, flags, data in exe.sections:
        print('%-9s 0x%08x %-9x %-9x %08x %-7.2f %s' % (name, exe.base + rva, vsize, rsize, flags, entropy(data),
                                                      hashlib.sha256(data).hexdigest()[:16]))
        if name in WRAPPER_SECTIONS:
            wrappers.append('section %s: %s' % (name, WRAPPER_SECTIONS[name]))
    for needle, what in WRAPPER_STRINGS:
        at = exe.data.find(needle)
        if at >= 0:
            wrappers.append('bytes at file offset 0x%x: %s' % (at, what))
    print()
    if wrappers:
        print('copy protection: FOUND')
        for w in wrappers:
            print('  ' + w)
    else:
        print('copy protection: no known wrapper section or signature')
    text = next((s for s in exe.sections if s[0] == '.text'), None)
    if text is not None:
        e = entropy(text[6])
        print('.text entropy %.2f: %s' % (e, 'looks encrypted or packed (x86 code is usually 6.0-6.7)' if e > 7.2
                                          else 'readable x86 code'))

    disc = sorted({name for dll, name in exe.imports() if name in DISC_IMPORTS})
    print('disc-check imports: %s' % (', '.join(disc) if disc else 'none'))

    if args.reference:
        ref = Pe(args.reference)
        print()
        print('against %s (SHA-256 %s)' % (args.reference, ref.sha256))
        for name, rva, vsize, raw, rsize, flags, data in exe.sections:
            other = next((s for s in ref.sections if s[1] == rva), None)
            if other is None:
                print('  %-8s only here' % name)
                continue
            ranges = diff_ranges(data, other[6])
            if not ranges:
                print('  %-8s identical' % name)
                continue
            changed = sum(e - s for s, e in ranges)
            print('  %-8s %d bytes differ in %d ranges' % (name, changed, len(ranges)))
            for s, e in ranges[:24]:
                print('           0x%08x-0x%08x  %s -> %s' % (exe.base + rva + s, exe.base + rva + e,
                                                             data[s:min(e, s + 12)].hex(),
                                                             other[6][s:min(e, s + 12)].hex()))
            if len(ranges) > 24:
                print('           ... %d more ranges' % (len(ranges) - 24))
        for s in ref.sections:
            if not any(x[1] == s[1] for x in exe.sections):
                print('  %-8s only in the reference' % s[0])
    return 0


if __name__ == '__main__':
    sys.exit(main())
