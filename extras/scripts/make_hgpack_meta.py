#!/usr/bin/env python3
"""Manifest of hgpack.bin for the first-run installer.

Usage: python3 -I make_hgpack_meta.py hgpack.bin OUT/hgpack.txt [--any]

Reads an hgpack.bin made by make_hgpack.py from the md5-known OBB and today's
vtex/ (md5 74e7863cd4a04deaa4085dd045833ff3; --any skips that check) and
writes metadata only (no game data): the index in pack order (the boot request
order, make_hgpack.py ENTRIES) with each entry's cap and values and the CRC32
of its stored bytes, and the CRC32 of the whole file. The installer
(source/install/hgpack.c) ships it as app0:install/hgpack.txt, takes the order
and caps from it, computes everything else from the input headers and checks
the result against these rows.

Format (text, '#' comment, fields separated by one space):
  WBHGMETA 1
  pack COUNT DATA_OFF TOTAL CRC32 MD5
  ent CAP FLAGS ORIG SRC_SIZE TAIL OFF STORED CRC32 NAME     (NAME: rest of the line)
Numbers decimal, CRC32 8 lower-case hex digits (zlib crc32).
"""
import hashlib
import struct
import sys
import zlib

KNOWN_MD5 = '74e7863cd4a04deaa4085dd045833ff3'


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
    if mag != b'WBHG' or ver != 1 or es != 64 or io != 32 or tot != len(p):
        print('%s: not a version 1 hgpack' % src)
        return 1
    crc = zlib.crc32(p) & 0xFFFFFFFF
    lines = ['WBHGMETA 1',
             '# metadata only (names, caps, sizes, offsets, CRC32s) of hgpack.bin, md5 %s' % md5,
             'pack %d %d %d %08x %s' % (cnt, do, tot, crc, md5)]
    for i in range(cnt):
        name, cap, fl, osz, ssz, toff, poff, slen = struct.unpack_from('<36s7I', p, io + i * es)
        name = name.rstrip(b'\0').decode('latin1')
        if not name or '\n' in name or '/' in name or name != name.strip() or len(name) >= 36:
            print('bad name in entry %d' % i)
            return 1
        lines.append('ent %d %d %d %d %d %d %d %08x %s' % (
            cap, fl, osz, ssz, toff, poff, slen, zlib.crc32(p[poff:poff + slen]) & 0xFFFFFFFF, name))
    with open(out, 'w', newline='\n') as f:
        f.write('\n'.join(lines) + '\n')
    print('%s: %d entries, pack %d B, crc32 %08x' % (out, cnt, tot, crc))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
