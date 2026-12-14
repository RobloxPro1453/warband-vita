#!/usr/bin/env python3
"""make_inst_expect.py - the installer's list of generated files with their sizes (metadata only).

Usage: python3 -I make_inst_expect.py REF_DIR SO_DIR OUT/expect.txt

REF_DIR is your reference folder (today's reference outputs: vsnd/, vmus/, vtex_out/,
texpack/texpack.bin, hgpack/hgpack.bin, glslpack.bin, sndpack/vsnd.pak, vglyph/*.dds), SO_DIR a
folder with the two .so files extracted from the APK. The installer (source/install/installer.c)
ships the result as app0:install/expect.txt and uses it

  - at boot without install.ok: an existing set (a device installed before the installer, the Vita3K data folder) whose
    essential files are all present with these sizes counts as installed (no conversion);
  - after the install: a size check of everything it wrote.

Format:
  WBEXPECT 1
  <class> <size> <path under ux0:data/warband/>
  end <count>
class: so (the two libraries), snd (vsnd/), mus (vmus/), tex (vtex/), pack (the four packs),
glyph (vglyph/). so, snd, mus and tex are essential; pack and glyph are optional for the game.
"""
import os
import sys


def rows(cls, folder, sub, names=None):
    out = []
    for n in sorted(names if names is not None else os.listdir(folder), key=str.lower):
        p = os.path.join(folder, n)
        if not os.path.isfile(p) or n.endswith('.tmp'):
            continue
        if ' ' in n:
            raise SystemExit('space in a file name: %r' % n)
        out.append('%s %d %s%s' % (cls, os.path.getsize(p), sub, n))
    return out


def main(argv):
    if len(argv) != 3:
        print(__doc__)
        return 2
    ref, sodir, outp = argv
    out = ['WBEXPECT 1']
    out += rows('so', sodir, '', ['libMBExpMobile.so', 'libfmodex.so'])
    out += rows('snd', os.path.join(ref, 'vsnd'), 'vsnd/')
    out += rows('mus', os.path.join(ref, 'vmus'), 'vmus/')
    out += rows('tex', os.path.join(ref, 'vtex_out'), 'vtex/')
    for p, n in (('texpack/texpack.bin', 'texpack.bin'), ('hgpack/hgpack.bin', 'hgpack.bin'),
                 ('glslpack.bin', 'glslpack.bin'), ('sndpack/vsnd.pak', 'vsnd.pak')):
        out.append('pack %d %s' % (os.path.getsize(os.path.join(ref, p)), n))
    out += rows('glyph', os.path.join(ref, 'vglyph'), 'vglyph/',
                [n for n in os.listdir(os.path.join(ref, 'vglyph')) if n.endswith('.dds')])
    n = len(out) - 1
    out.append('end %d' % n)
    counts = {}
    for r in out[1:-1]:
        counts[r.split()[0]] = counts.get(r.split()[0], 0) + 1
    want = {'so': 2, 'snd': 379, 'mus': 75, 'tex': 80, 'pack': 4, 'glyph': 4}
    if counts != want:
        raise SystemExit('unexpected counts %r' % counts)
    tmp = outp + '.tmp'
    with open(tmp, 'w') as f:
        f.write('\n'.join(out) + '\n')
    os.replace(tmp, outp)
    print('wrote %s: %d files %r' % (outp, n, counts))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
