#!/usr/bin/env python3
"""OBB manifest for the first-run installer (obb_check_place).

Usage: python3 -I make_obbman.py MAIN.obb PATCH.obb OUT/obbman.txt

Reads the two original Google Play OBBs (jobb FAT images), refuses anything but
the md5-known files, and writes metadata only (no game data): sizes, footers,
whole-file CRC32s, the CRC32 of every metadata region the game's FAT parser
(source/obbio.c) reads, and one row per file (offset, size, CRC32, path). The
installer (source/install/obb_check_place.c, obbman.c) ships this file in the
VPK as app0:install/obbman.txt.

Format (text, one record per line, fields separated by one space, '#' comment):
  WBOBBMAN 1
  obb  SLOT CANON SIZE VERSION PACKAGE MD5 CRC32 IMAGE FATBITS NFILES NDIRS
  reg  SLOT OFFSET LENGTH CRC32 KIND        KIND: boot+fat1, root, dir, footer
  file SLOT OFFSET SIZE CRC32 PATH          PATH: "main/..." as obbio names it
                                            (rest of the line; 0-byte files
                                            have OFFSET 0)
Numbers are decimal, CRC32 is 8 lower-case hex digits (zlib crc32).

The "reg" rows cover exactly the bytes obbio's parser depends on: the boot
sector, the reserved sectors and the first FAT copy (obbio reads only FAT #1),
the FAT16 fixed root folder, every folder's cluster runs, and the footer. If
all of them match, obbio builds the same index as the "file" rows on any
device; the file contents are then checked by the installer per range read.

The folder walk is a separate implementation of obbio.c's walk() (LFN with
checksum, NT lower-case bits, '?' for non-ASCII), so the host test can compare
the two.
"""
import hashlib
import mmap
import os
import struct
import sys
import zlib

KNOWN = {
    'main': ('main.40.com.taleworlds.mbwarband.obb', 743735352, 40,
             'f6559817b01b54a2b5eaa0099da2a184'),
    'patch': ('patch.60.com.taleworlds.mbwarband.obb', 89301048, 60,
              '6588afa12d2db40b0a4d6ecc8a204567'),
}
PACKAGE = 'com.taleworlds.mbwarband'
JOBB_SIG = 0x01059983


def crc(b):
    return zlib.crc32(b) & 0xFFFFFFFF


def footer(data, fsize):
    """jobb footer: ..., u32 footer_len, u32 0x01059983 at the end; the footer
    is sigver u32, package version u32, flags u32, salt[8], name_len u32, name."""
    flen, sig = struct.unpack_from('<II', data, fsize - 8)
    if sig != JOBB_SIG or flen < 25 or flen + 8 > fsize:
        raise SystemExit('no jobb footer')
    fo = fsize - 8 - flen
    sigver, ver, flags = struct.unpack_from('<III', data, fo)
    nl = struct.unpack_from('<I', data, fo + 20)[0]
    name = bytes(data[fo + 24:fo + 24 + nl]).decode('ascii')
    return fo, sigver, ver, flags, name


class Fat:
    def __init__(self, data, fsize):
        b = data
        self.d = data
        bps, spc, rsv, nfat, rootent = struct.unpack_from('<HBHBH', b, 11)
        tot = struct.unpack_from('<H', b, 19)[0] or struct.unpack_from('<I', b, 32)[0]
        fatsz = struct.unpack_from('<H', b, 22)[0] or struct.unpack_from('<I', b, 36)[0]
        rds = (rootent * 32 + bps - 1) // bps
        data_sec = rsv + nfat * fatsz + rds
        self.cs = bps * spc
        self.nclus = (tot - data_sec) // spc
        self.bits = 12 if self.nclus < 4085 else 16 if self.nclus < 65525 else 32
        if self.bits == 12:
            raise SystemExit('FAT12')
        self.fat_off = rsv * bps
        self.fat_bytes = fatsz * bps
        self.data_off = data_sec * bps
        self.image = tot * bps
        self.root_off = (rsv + nfat * fatsz) * bps
        self.root_len = rootent * 32
        self.root_clus = struct.unpack_from('<I', b, 44)[0] if self.bits == 32 else 0
        if self.image > fsize or fsize - self.image > 4096:
            raise SystemExit('image size does not match the file')
        self.regs = []      # (off, len, kind)
        self.files = []     # (path, off, size)
        self.dirs = []
        self.nonascii = 0

    def fat_get(self, c):
        es = self.bits // 8
        p = self.fat_off + c * es
        if c * es + es > self.fat_bytes:
            return 0
        if self.bits == 32:
            return struct.unpack_from('<I', self.d, p)[0] & 0x0FFFFFFF
        return struct.unpack_from('<H', self.d, p)[0]

    def eoc(self, v):
        return v >= (0x0FFFFFF8 if self.bits == 32 else 0xFFF8)

    def clus_ok(self, c):
        return 2 <= c < self.nclus + 2

    def read_dir(self, c):
        if c == 0:
            self.regs.append((self.root_off, self.root_len, 'root'))
            return bytes(self.d[self.root_off:self.root_off + self.root_len])
        cl = []
        while True:
            if not self.clus_ok(c) or len(cl) > (1 << 20) // self.cs:
                raise SystemExit('broken folder chain')
            cl.append(c)
            nx = self.fat_get(c)
            if self.eoc(nx):
                break
            c = nx
        out = b''
        i = 0
        while i < len(cl):
            j = i + 1
            while j < len(cl) and cl[j] == cl[j - 1] + 1:
                j += 1
            off = self.data_off + (cl[i] - 2) * self.cs
            n = (j - i) * self.cs
            self.regs.append((off, n, 'dir'))
            out += bytes(self.d[off:off + n])
            i = j
        return out

    def walk(self, clus, path, depth=0):
        if depth > 16:
            raise SystemExit('too deep')
        d = self.read_dir(clus)
        lfn = [0] * (20 * 13)
        lfn_seq, lfn_ck = 0, -1
        at = (1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30)
        for i in range(0, len(d) - 31, 32):
            e = d[i:i + 32]
            if e[0] == 0:
                break
            if e[0] == 0xE5:
                lfn_seq = 0
                continue
            if (e[11] & 0x3F) == 0x0F:
                seq = e[0] & 0x1F
                if seq < 1 or seq > 20:
                    lfn_seq = 0
                    continue
                if e[0] & 0x40:
                    lfn = [0] * (20 * 13)
                    lfn_ck = e[13]
                elif seq != lfn_seq - 1 or e[13] != lfn_ck:
                    lfn_seq = 0
                    continue
                lfn_seq = seq
                for k in range(13):
                    lfn[(seq - 1) * 13 + k] = struct.unpack_from('<H', e, at[k])[0]
                continue
            if e[11] & 0x08:
                lfn_seq = 0
                continue
            s = 0
            for k in range(11):
                s = (((s & 1) << 7) + (s >> 1) + e[k]) & 0xFF
            if lfn_seq == 1 and lfn_ck == s:
                name = ''
                for ch in lfn:
                    if ch == 0 or ch == 0xFFFF:
                        break
                    if ch < 0x20 or ch > 0x7E:
                        ch = ord('?')
                        self.nonascii += 1
                    name += chr(ch)
            else:
                lb, le = e[12] & 0x08, e[12] & 0x10
                name = ''
                for k in range(8):
                    if e[k] == 0x20:
                        break
                    ch = 0xE5 if (k == 0 and e[0] == 0x05) else e[k]
                    name += chr(ch + 32 if lb and 65 <= ch <= 90 else ch)
                if e[8] != 0x20:
                    name += '.'
                    for k in range(8, 11):
                        if e[k] == 0x20:
                            break
                        ch = e[k]
                        name += chr(ch + 32 if le and 65 <= ch <= 90 else ch)
            lfn_seq = 0
            if not name or name in ('.', '..'):
                continue
            c = (struct.unpack_from('<H', e, 20)[0] << 16 if self.bits == 32 else 0) | struct.unpack_from('<H', e, 26)[0]
            size = struct.unpack_from('<I', e, 28)[0]
            if '/' in name or '\\' in name:
                raise SystemExit('bad name ' + name)
            p = path + name
            if e[11] & 0x10:
                self.dirs.append(p)
                if not self.clus_ok(c):
                    raise SystemExit('bad folder cluster ' + p)
                self.walk(c, p + '/', depth + 1)
                continue
            off = 0
            if size:
                n = (size + self.cs - 1) // self.cs
                off = self.data_off + (c - 2) * self.cs
                if not self.clus_ok(c) or not self.clus_ok(c + n - 1) or off + size > self.image:
                    raise SystemExit('bad file range ' + p)
                for k in range(n - 1):
                    if self.fat_get(c + k) != c + k + 1:
                        raise SystemExit('fragmented ' + p)
                if not self.eoc(self.fat_get(c + n - 1)):
                    raise SystemExit('chain does not end ' + p)
            self.files.append((p, off, size))


def ci_key(s):
    return s.translate(str.maketrans('ABCDEFGHIJKLMNOPQRSTUVWXYZ', 'abcdefghijklmnopqrstuvwxyz')).encode('latin-1')


def one(slot, path, out):
    canon, size, ver, md5 = KNOWN[slot]
    fsize = os.path.getsize(path)
    if fsize != size:
        raise SystemExit('%s: size %d, expected %d' % (path, fsize, size))
    f = open(path, 'rb')
    mm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
    data = memoryview(mm)  # page cache, no 743 MB copy
    if hashlib.md5(data).hexdigest() != md5:
        raise SystemExit('%s: md5 is not the original' % path)
    fo, sigver, fver, flags, pkg = footer(data, fsize)
    if pkg != PACKAGE or fver != ver:
        raise SystemExit('%s: footer %s %d' % (path, pkg, fver))
    x = Fat(data, fsize)
    x.regs.append((0, x.fat_off + x.fat_bytes, 'boot+fat1'))
    x.dirs.append(slot)
    x.walk(x.root_clus, slot + '/')
    x.regs.append((x.image, fsize - x.image, 'footer'))
    if x.nonascii:
        print('%s: %d non-ASCII name characters (written as ?)' % (slot, x.nonascii))
    out.append('obb %s %s %d %d %s %s %08x %d %d %d %d' % (
        slot, canon, fsize, fver, pkg, md5, crc(data), x.image, x.bits, len(x.files), len(x.dirs)))
    for off, n, kind in sorted(x.regs):
        out.append('reg %s %d %d %08x %s' % (slot, off, n, crc(data[off:off + n]), kind))
    for p, off, sz in sorted(x.files, key=lambda r: ci_key(r[0])):
        if '\n' in p or '\r' in p or p != p.strip():
            raise SystemExit('name not representable: %r' % p)
        out.append('file %s %d %d %08x %s' % (slot, off, sz, crc(data[off:off + sz]), p))
    rb = sum(n for _, n, _ in x.regs)
    print('%s: FAT%d, %d files, %d folders, %d regions %d KB, crc32 %08x, footer at %d (sigver %d, flags %d)' % (
        slot, x.bits, len(x.files), len(x.dirs), len(x.regs), rb >> 10, crc(data), fo, sigver, flags))
    del x, data
    mm.close()
    f.close()


def main():
    if len(sys.argv) != 4:
        raise SystemExit(__doc__)
    out = ['WBOBBMAN 1', '# metadata only (names, offsets, sizes, CRC32s) of the md5-verified original OBBs']
    one('main', sys.argv[1], out)
    one('patch', sys.argv[2], out)
    tmp = sys.argv[3] + '.tmp'
    with open(tmp, 'w', encoding='ascii', newline='\n') as f:
        f.write('\n'.join(out) + '\n')
    os.replace(tmp, sys.argv[3])
    print('wrote %s (%d lines)' % (sys.argv[3], len(out)))


if __name__ == '__main__':
    main()
