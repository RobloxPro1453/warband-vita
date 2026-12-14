#!/usr/bin/env python3
"""Manifest of vsnd.pak for the first-run installer.

Usage: python3 -I make_sndpack_meta.py vsnd.pak OUT/sndpack.txt [--any]

Reads a vsnd.pak made by make_sndpack.py from the md5-known OBBs and today's
ffmpeg-made vsnd/ (md5 ca3400aa47dec962e7c51f3f385b8704; --any skips that
check) and writes metadata only (no game data): the index in pack order with
each entry's source, size and offset and the CRC32 of its bytes, and the CRC32
of the whole file. The installer (source/install/sndpack.c) ships it as
app0:install/sndpack.txt; it computes the pack from sounds.txt and the vsnd/
listing and checks the result against these rows (inst_sndpack_quick compares
an existing pack's header+index with them).

Format (text, '#' comment, fields separated by one space):
  WBSPMETA 1
  pack COUNT DATA_OFF TOTAL CRC32 MD5
  ent SRC SIZE OFF CRC32 NAME          (SRC 0 vsnd/, 1 main/Sounds; NAME: rest of the line)
Numbers decimal, CRC32 8 lower-case hex digits (zlib crc32).
"""
import hashlib
import struct
import sys
import zlib

KNOWN_MD5 = 'ca3400aa47dec962e7c51f3f385b8704'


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
    if mag != b'WBSP' or ver != 1 or es != 64 or io != 32 or tot != len(p):
        print('%s: not a version 1 vsnd.pak' % src)
        return 1
    crc = zlib.crc32(p) & 0xFFFFFFFF
    lines = ['WBSPMETA 1',
             '# metadata only (names, sizes, offsets, CRC32s) of vsnd.pak, md5 %s' % md5,
             'pack %d %d %d %08x %s' % (cnt, do, tot, crc, md5)]
    for i in range(cnt):
        name, s, size, off, z = struct.unpack_from('<48s4I', p, io + i * es)
        name = name.rstrip(b'\0').decode('latin1')
        if not name or '\n' in name or '/' in name or name != name.strip() or len(name) >= 48 or s > 1 or z:
            print('bad entry %d' % i)
            return 1
        lines.append('ent %d %d %d %08x %s' % (s, size, off, zlib.crc32(p[off:off + size]) & 0xFFFFFFFF, name))
    with open(out, 'w', newline='\n') as f:
        f.write('\n'.join(lines) + '\n')
    print('%s: %d entries, pack %d B, crc32 %08x' % (out, cnt, tot, crc))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
