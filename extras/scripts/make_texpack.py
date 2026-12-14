#!/usr/bin/env python3
"""Texture pack for the Vita port: one file instead of ~650 card lookups.

Usage: python3 -I make_texpack.py <game>/main/Textures <vtex dir> <boot order> <out>/texpack.bin

Measured in boot state 4: every texture open cost ~38 ms (name lookup in the 700-entry
main/Textures folder) and 88% of the bytes read were mip levels that are never
uploaded. Copy the pack to ux0:data/warband/texpack.bin; source/texpack.c
hooks rglDDS_loader::load_from_file and serves a texture with one sceIoPread.

Per main/Textures .dds file, the source is what the device reads today: the
vtex/ copy when io.c's vtex check accepts it (make_vtex.py output), else the
original. Stored: the 128-byte DDS header, then the tail of the file from the
first level the port can ever upload. That level comes from the TEX_MAX rule
of glCompressedTexImage2D_warband (warband.c) with engine skip p = 0; any
p > 0 only starts later, so the rule is safe for every texture_detail.
Stored whole: UI textures, files without mipmaps (the runtime downscales level
0), non-DXT, cube maps and anything odd. The levels before the tail are left
uninitialised in the engine's buffer; they are byte-shuffled (row flip) by
load_from_file_in_memory and never uploaded.

The device uses an entry only if the main/Textures listing shows the same
size as the stored original size; anything else reads the card as before.

Layout (little endian):
  header 32 B: 'WBTP', version 1, count, entry size 80, index offset 32,
               data offset, total size, 0
  entry 80 B:  name[56] (NUL padded), original size (main/Textures), source
               size, tail offset (in the source file, >= 128), pack offset,
               stored length (128 + source size - tail offset), flags
               (bit 0: source is the vtex copy)
  data: [header | tail] per entry, each at a 512-byte aligned offset, boot
        order first.
"""
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import make_vtex as mv  # noqa: E402

MAGIC = b'WBTP'
VERSION = 1
ENT = 80
NAME = 56
ALIGN = 512


def u32(b, o):
    return struct.unpack_from('<I', b, o)[0]


def dds_hdr(b):
    """io.c dds_hdr(): plain DDS with a FOURCC pixel format and no cube/volume."""
    if len(b) < 128 or b[:4] != b'DDS ' or u32(b, 4) != 124 or not (u32(b, 80) & 4) or u32(b, 112):
        return None
    return [u32(b, 4 * i) for i in range(32)]


def bpb_of(h):
    return {0x31545844: 8, 0x33545844: 16, 0x35545844: 16}.get(h[21], 0)


def dxt_chain(w, h, mips, bpb):
    return 128 + sum(mv.chain(w, h, mips, bpb))


def vtex_ok_listed(vb, osize):
    """io.c vtex_ok_listed(): 1 ok, 0 no, -1 undecided."""
    h = dds_hdr(vb)
    if h is None or not osize or len(vb) < 128:
        return -1
    bpb = bpb_of(h)
    w, hh, mips = h[4], h[3], h[7] or 1
    if not bpb or not (1 <= w <= 16384) or not (1 <= hh <= 16384) or mips > 16:
        return 0
    if dxt_chain(w, hh, mips, bpb) != len(vb):
        return 0
    mipped = (h[2] & 0x20000) and h[7] > 1
    for k in range(1, 8):
        if (w << k) <= 16384 and (hh << k) <= 16384 and \
                dxt_chain(w << k, hh << k, mips + k if mipped else 1, bpb) == osize:
            return 1
    return -1


def vtex_ok(vb, ob):
    """io.c vtex_ok(): full check against the original's header."""
    if len(vb) < 128 or len(vb) > 64 * 1024 * 1024:
        return False
    h, o = dds_hdr(vb), dds_hdr(ob)
    if h is None or o is None or h[21] != o[21]:
        return False
    bpb = bpb_of(h)
    w, hh, mips = h[4], h[3], h[7] or 1
    if not bpb or not (1 <= w <= 16384) or not (1 <= hh <= 16384) or mips > 16:
        return False
    mipped = bool((h[2] & 0x20000) and h[7] > 1)
    omipped = bool((o[2] & 0x20000) and o[7] > 1)
    if mipped != omipped:
        return False
    k = 1
    while k < 8 and ((o[4] >> k) != w or (o[3] >> k) != hh):
        k += 1
    if k >= 8 or (mipped and o[7] != h[7] + k):
        return False
    return dxt_chain(w, hh, mips, bpb) == len(vb)


def tail_offset(name, b):
    """First byte the port can upload (128 = store whole) and the rule used."""
    h = dds_hdr(b)
    if h is None:
        return 128, 'odd'
    bpb = bpb_of(h)
    W, H, mc = h[4], h[3], h[7]
    if not bpb or not (1 <= W <= 16384 and 1 <= H <= 16384) or mc > 16:
        return 128, 'odd'
    levels = mc if (h[2] & 0x20000) and mc > 1 else 1      # warband.c last_dds_levels
    if levels == 1:
        return 128, 'nomip'
    if mv.is_ui_texture(name):
        return 128, 'ui'
    sizes = mv.chain(W, H, levels, bpb)
    if 128 + sum(sizes) != len(b):
        return 128, 'odd'
    s0 = min(mv.shrink_steps(W, H, mv.TEX_MAX), levels - 1)
    if s0 <= 0:
        return 128, 'small'
    return 128 + sum(sizes[:s0]), 'tail'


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
    tex, vtex, seq_file, out = argv
    names = sorted(f for f in os.listdir(tex)
                   if f.lower().endswith('.dds') and os.path.isfile(os.path.join(tex, f)))
    byl = {n.lower(): n for n in names}
    order, seen = [], set()
    for line in open(seq_file):
        p = line.strip().replace('\\', '/')
        if not p.startswith('main/Textures/'):
            continue
        n = byl.get(p[14:].lower())
        if n and n not in seen:
            order.append(n)
            seen.add(n)
    n_boot = len(order)
    order += [n for n in names if n not in seen]
    vtex_names = {f.lower(): f for f in os.listdir(vtex)} if os.path.isdir(vtex) else {}

    index = bytearray()
    blobs = []
    count = len(order)
    data_off = (32 + count * ENT + ALIGN - 1) // ALIGN * ALIGN
    off = data_off
    rules = {}
    b_orig = b_src = b_stored = 0
    n_vtex = 0
    for n in order:
        if len(n.encode('latin1')) >= NAME:
            print('name too long, not packed: %s' % n)
            continue
        ob = open(os.path.join(tex, n), 'rb').read()
        src, flags = ob, 0
        v = vtex_names.get(n.lower())
        if v:
            vb = open(os.path.join(vtex, v), 'rb').read()
            ok = vtex_ok_listed(vb, len(ob))
            if ok < 0:
                ok = 1 if vtex_ok(vb, ob) else 0
            if ok:
                src, flags = vb, 1
                n_vtex += 1
        t, why = tail_offset(n, src)
        stored = src[:128] + src[t:] if t > 128 else src
        if len(src) < 128:
            stored, t = src, 128  # stored whole; the device checks sizes
        rules[why] = rules.get(why, 0) + 1
        index += struct.pack('<%dsIIIIII' % NAME, n.encode('latin1'), len(ob), len(src), t, off,
                             len(stored), flags)
        blobs.append((off, stored))
        off = (off + len(stored) + ALIGN - 1) // ALIGN * ALIGN
        b_orig += len(ob)
        b_src += len(src)
        b_stored += len(stored)
    count = len(blobs)
    total = off
    pack = bytearray(total)
    pack[0:32] = struct.pack('<4s7I', MAGIC, VERSION, count, ENT, 32, data_off, total, 0)
    pack[32:32 + len(index)] = index
    for o, b in blobs:
        pack[o:o + len(b)] = b
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    write_atomic(out, bytes(pack))
    print('%s: %d textures (%d in boot order first), %d from vtex' % (out, count, n_boot, n_vtex))
    print('originals %.1f MB, read today %.1f MB, stored %.1f MB, file %.1f MB' %
          (b_orig / 1e6, b_src / 1e6, b_stored / 1e6, total / 1e6))
    print('by rule: ' + ', '.join('%s %d' % kv for kv in sorted(rules.items())))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
