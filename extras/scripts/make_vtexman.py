#!/usr/bin/env python3
"""vtex decision table for the first-run installer.

Usage: python3 -I make_vtexman.py OBBMAN.txt MAIN.obb OUT/vtex.txt [--check DIR]

Runs make_vtex.py's plan() on the md5-known main.40 OBB (files located through
obbman.txt, extras/scripts/make_obbman.py, every file CRC32-checked) and writes
metadata only (no game data): one row per DDS that make_vtex writes. The
installer (source/install/vtex.c) ships it as app0:install/vtex.txt, so the
device never scans the 139 MB of BRF data: it only reads the texture ranges and
checks every output against the row's size and CRC32.

The BRF flag search walks every main/**/*.brf of the OBB, the same set as
`make_vtex.py <main>/Textures OUT --brf-root <main>` (<main>: the extracted main OBB; patch.60 has no .brf).

Format (text, fields separated by one space, '#' comment):
  WBVTEX 1
  tex MODE PARAM SRC_SIZE SRC_CRC OUT_SIZE OUT_CRC NAME
      MODE drop:  PARAM = number of leading mip levels dropped (1 or 2)
      MODE scale: PARAM = s, dxt_downscale by 2^s (mipless file)
      NAME: file name in main/Textures/ (rest of the line)
  end COUNT OUT_BYTES
Numbers decimal, CRC32 8 lower-case hex digits (zlib crc32). Rows in the
case-insensitive order of obbio/obbman.

--check DIR: also compare every output with DIR/<name> (e.g. today's vtex_out)
and report files of DIR the table does not produce.
"""
import importlib.util
import mmap
import os
import sys
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))


def load_make_vtex():
    spec = importlib.util.spec_from_file_location('make_vtex', os.path.join(HERE, 'make_vtex.py'))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def read_obbman(path):
    files = []
    head = None
    for line in open(path, encoding='utf-8'):
        line = line.rstrip('\n')
        if not line or line.startswith('#'):
            continue
        if head is None:
            head = line
            if line != 'WBOBBMAN 1':
                raise SystemExit('not a WBOBBMAN 1 manifest')
            continue
        if line.startswith('file '):
            p = line.split(' ', 5)
            files.append((p[1], int(p[2]), int(p[3]), int(p[4], 16), p[5]))
        elif line.startswith('obb main '):
            p = line.split(' ')
            main_size = int(p[3])
    return files, main_size


def crc(b):
    return zlib.crc32(b) & 0xFFFFFFFF


def ci_key(s):  # obbio/obbman order: ASCII A-Z folded, then bytes
    return bytes(c + 32 if 65 <= c <= 90 else c for c in s.encode('latin1'))


def main(argv):
    check = None
    if '--check' in argv:
        i = argv.index('--check')
        check = argv[i + 1]
        argv = argv[:i] + argv[i + 2:]
    if len(argv) != 3:
        print(__doc__)
        return 2
    man, obb, out = argv
    mv = load_make_vtex()
    files, main_size = read_obbman(man)
    if os.path.getsize(obb) != main_size:
        raise SystemExit('%s: size %d, manifest says %d' % (obb, os.path.getsize(obb), main_size))
    f = open(obb, 'rb')
    data = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)

    def get(row):
        _, off, size, c, path = row
        b = bytes(data[off:off + size]) if size else b''
        if crc(b) != c:
            raise SystemExit('%s: CRC32 mismatch with the manifest' % path)
        return b

    main_rows = [r for r in files if r[0] == 'main']
    # BRF flags, like read_brf_flags(): unreadable files are skipped whole
    flags, nbrf, bad = {}, 0, 0
    for r in main_rows:
        if not r[4].lower().endswith('.brf'):
            continue
        nbrf += 1
        try:
            got = mv.parse_brf_textures(get(r))
        except (ValueError, mv.struct.error):
            bad += 1
            continue
        for name, fl in got:
            flags.setdefault(name.lower(), []).append(fl)
    print('brf: %d files (%d unreadable), %d texture names' % (nbrf, bad, len(flags)))

    pre = 'main/Textures/'
    tex = [r for r in main_rows if r[4].startswith(pre) and '/' not in r[4][len(pre):]
           and r[4].lower().endswith('.dds')]
    tex.sort(key=lambda r: ci_key(r[4]))
    rows, nbytes, mism = [], 0, 0
    reasons = {}
    for r in tex:
        name = r[4][len(pre):]
        b = get(r)
        res, why = mv.plan(name, b, flags)
        key = 'dropped' if why.startswith('dropped') else why
        reasons[key] = reasons.get(key, 0) + 1
        if res is None:
            if check and os.path.exists(os.path.join(check, name)):
                print('CHECK: %s is in %s but not produced (%s)' % (name, check, why))
                mism += 1
            continue
        if why.startswith('dropped'):
            mode, param = 'drop', int(why.split()[1])
        else:
            mode, param = 'scale', mv.shrink_steps(*reversed(mv.struct.unpack_from('<II', b, 12)),
                                                     mv.BACKDROP_MAX if mv.is_backdrop(name) else mv.TEX_MAX)
        rows.append('tex %s %d %d %08x %d %08x %s' % (mode, param, len(b), r[3], len(res), crc(res), name))
        nbytes += len(res)
        if check:
            p = os.path.join(check, name)
            if not os.path.exists(p):
                print('CHECK: %s missing in %s' % (name, check))
                mism += 1
            elif open(p, 'rb').read() != res:
                print('CHECK: %s differs from %s' % (name, p))
                mism += 1
    if check:
        made = set(x.rsplit(' ', 1)[-1] for x in rows)
        extra = [n for n in os.listdir(check) if n.lower().endswith('.dds') and n not in made]
        for n in extra:
            print('CHECK: %s/%s is not produced by the table' % (check, n))
        mism += len(extra)
        print('check against %s: %d mismatches' % (check, mism))

    tmp = out + '.tmp'
    with open(tmp, 'w', encoding='utf-8', newline='\n') as o:
        o.write('WBVTEX 1\n')
        o.write('# metadata only: make_vtex.py plan() on the md5-known main.40 (tex MODE PARAM SRC_SIZE SRC_CRC OUT_SIZE OUT_CRC NAME)\n')
        for x in rows:
            o.write(x + '\n')
        o.write('end %d %d\n' % (len(rows), nbytes))
    os.replace(tmp, out)
    print('textures %d, rows %d (%s), out bytes %d' % (
        len(tex), len(rows), ', '.join('%s %d' % kv for kv in sorted(reasons.items())), nbytes))
    return 1 if check and mism else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
