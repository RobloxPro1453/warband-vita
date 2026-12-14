#!/usr/bin/env python3
"""Manifest of texpack.bin for the first-run installer.

Usage: python3 -I make_texpack_meta.py texpack.bin OUT/texpack.txt [--any]

Reads a texpack.bin made by make_texpack.py from the md5-known OBB and
today's vtex/ (md5 de7cd915de958055f88a63c3a12e34c4; --any skips that check)
and writes metadata only (no game data): the index in pack order (the boot
order) with each entry's values and the CRC32 of its stored bytes, and the
CRC32 of the whole file. The installer (source/install/texpack.c) ships it as
app0:install/texpack.txt, takes the order from it, computes everything else
from the input headers and checks the result against these rows.

Format (text, '#' comment, fields separated by one space):
  WBTPMETA 1
  pack COUNT DATA_OFF TOTAL CRC32 MD5
  ent ORIG SRC_SIZE TAIL OFF STORED FLAGS CRC32 NAME     (NAME: rest of the line)
Numbers decimal, CRC32 8 lower-case hex digits (zlib crc32).
"""
import hashlib
import struct
import sys
import zlib

KNOWN_MD5 = 'de7cd915de958055f88a63c3a12e34c4'


def main(argv):
    args = [a for a in argv if a != '--any']
    if len(args) != 2:
        print(__doc__)
        return 2
    src, out = args
    p = open(src, 'rb').read()
    md5 = hashlib.md5(p).hexdigest()
    if md5 != KNOWN_MD5 and '--any' not in argv:
        print('%s: md5 %s, not the known pack %s' % (src, md5, KNOWN_MD5))
        return 1
    mag, ver, cnt, es, io, do, tot, _ = struct.unpack_from('<4s7I', p, 0)
    if mag != b'WBTP' or ver != 1 or es != 80 or io != 32 or tot != len(p):
        print('%s: not a version 1 texpack' % src)
        return 1
    lines = ['WBTPMETA 1',
             '# metadata only (names, sizes, offsets, CRC32s) of texpack.bin, md5 %s' % md5,
             'pack %d %d %d %08x %s' % (cnt, do, tot, zlib.crc32(p) & 0xFFFFFFFF, md5)]
    for i in range(cnt):
        name, osz, ssz, toff, poff, slen, fl = struct.unpack_from('<56sIIIIII', p, io + i * es)
        name = name.rstrip(b'\0').decode('latin1')
        if not name or '\n' in name or name != name.strip():
            print('bad name in entry %d' % i)
            return 1
        lines.append('ent %d %d %d %d %d %d %08x %s' % (osz, ssz, toff, poff, slen, fl,
                                                       zlib.crc32(p[poff:poff + slen]) & 0xFFFFFFFF, name))
    with open(out, 'w', newline='\n') as f:
        f.write('\n'.join(lines) + '\n')
    print('%s: %d entries, pack %d B, crc32 %08x' % (out, cnt, tot, zlib.crc32(p) & 0xFFFFFFFF))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
