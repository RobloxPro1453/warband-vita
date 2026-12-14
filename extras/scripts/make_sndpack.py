#!/usr/bin/env python3
"""Sound effect pack for the Vita port: one file instead of ~360 card lookups.

Usage: python3 -I make_sndpack.py <vsnd dir> <game>/main/Sounds <sounds.txt> <out>/vsnd.pak

Every lookup by name in the 379-entry vsnd/ folder costs ~21 ms on the card
(measured, boot state 6: 7.5 s of stats + 4.1 s of reads for 345 samples). Copy the pak
to ux0:data/warband/vsnd.pak; source/reimpl/io.c then answers the engine's
stat() and FMOD's fopen() for these names from it (one sceIoPread per file).

Contents, in this order (sequential reads at boot):
- every sample of sounds.txt, in file order: the vsnd/ copy when one exists
  (what snd_redirect serves today), else the main/Sounds original;
- then the remaining vsnd/ files.
Names with a '/' and files missing from both folders are not packed.

The device uses an entry only if the folder listing still shows the same
source file with the same size (vsnd/ entries: name in vsnd/; main/Sounds
entries: name in main/Sounds and not in vsnd/). Anything else goes to the card
as before, so keep vsnd/ on the card.

Layout (little endian):
  header 32 B: 'WBSP', version 1, count, entry size 64, index offset 32,
               data offset, total size, 0
  entry 64 B:  name[48] (NUL padded), source (0 vsnd, 1 main/Sounds), size,
               offset, 0
  data: files, each at a 512-byte aligned offset.
"""
import os
import struct
import sys

MAGIC = b'WBSP'
VERSION = 1
ENT = 64
NAME = 48
ALIGN = 512


def listing(d):
    """lower name -> real name, files only."""
    return {f.lower(): f for f in os.listdir(d) if os.path.isfile(os.path.join(d, f))}


def write_atomic(path, data):
    tmp = path + '.tmp'
    with open(tmp, 'wb') as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, path)


def main(argv):
    if len(argv) != 4:
        print(__doc__)
        return 2
    vsnd, snd, sounds_txt, out = argv
    lines = open(sounds_txt, encoding='latin1').read().split('\n')
    if not lines[0].startswith('soundsfile'):
        print('not a sounds.txt: %s' % sounds_txt)
        return 1
    n = int(lines[1])
    samples = [l.split()[0] for l in lines[2:2 + n] if l.split()]
    vl, sl = listing(vsnd), listing(snd)

    order, seen = [], set()
    skipped = []
    for s in samples:
        k = s.lower()
        if k in seen:
            continue
        if '/' in s or '\\' in s:
            skipped.append(s)
            continue
        if k in vl:
            order.append((vl[k], 0, os.path.join(vsnd, vl[k])))
        elif k in sl:
            order.append((sl[k], 1, os.path.join(snd, sl[k])))
        else:
            skipped.append(s)
            continue
        seen.add(k)
    n_txt = len(order)
    for k in sorted(vl):
        if k not in seen:
            order.append((vl[k], 0, os.path.join(vsnd, vl[k])))
            seen.add(k)

    for name, _, _ in order:
        if len(name.encode('latin1')) >= NAME:
            print('name too long: %s' % name)
            return 1
        if name.lower().endswith('.dds'):
            print('unexpected .dds name: %s' % name)  # io.c shares one name table with textures
            return 1

    count = len(order)
    data_off = (32 + count * ENT + ALIGN - 1) // ALIGN * ALIGN
    index = bytearray()
    blobs = []
    off = data_off
    for name, src, path in order:
        b = open(path, 'rb').read()
        if not b:
            print('empty file skipped: %s' % path)
            continue
        index += struct.pack('<%dsIIII' % NAME, name.encode('latin1'), src, len(b), off, 0)
        blobs.append((off, b))
        off = (off + len(b) + ALIGN - 1) // ALIGN * ALIGN
    count = len(blobs)
    total = off
    pak = bytearray(total)
    pak[0:32] = struct.pack('<4s7I', MAGIC, VERSION, count, ENT, 32, data_off, total, 0)
    pak[32:32 + len(index)] = index
    for o, b in blobs:
        pak[o:o + len(b)] = b
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    write_atomic(out, bytes(pak))
    nb = sum(len(b) for _, b in blobs)
    main_only = sum(1 for _, s, _ in order if s == 1)
    print('%s: %d files (%d from sounds.txt order, %d main/Sounds only), %.1f KB data, %.1f KB total'
          % (out, count, n_txt, main_only, nb / 1024, total / 1024))
    if skipped:
        print('not packed (missing or in a sub folder): %d: %s' % (len(skipped), ' '.join(skipped[:12])))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
