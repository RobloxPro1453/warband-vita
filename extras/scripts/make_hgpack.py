#!/usr/bin/env python3
"""Hiresgear pack: the hiresgear flora512 and sky textures in one file read at boot in order.

Usage: python3 -I make_hgpack.py <game>/main/Textures <vtex dir> <out>/hgpack.bin

Without the pack the port reads these 12 textures from the card through hires_partial (texpack.c): one open in the
700-entry main/Textures folder each (two for skybox_clearday, which hires_partial rejects and the
engine's loader opens again), then a header read and a level read. On the device that cost
~1.7 s of boot state 4 (30.3 s vs 28.6 s before these textures; opens 76/1106 ms vs 63/327 ms). texpack.bin
cannot hold them: it stores only the levels from 256 px down. Copy the output to
ux0:data/warband/hgpack.bin; io.c reads it in file order on a packstream thread from the end of
boot state 2 and texpack.c serves an entry instead of hires_partial.

Per entry the source is the file hires_partial opens today (fopen_warband after io.c
tex_redirect): skybox_* the main/Textures original (tex_redirect bypasses vtex while the cap is
above 256), the others the vtex copy when io.c's vtex check accepts it, else the original.
Stored: what the old path reads.
 - DXT1/3/5 2D file with mips: the 128-byte header, then the file from the first level that
   survives the cap (hires_partial's rule: halve while a side is above the cap and both sides
   are above 4; if that skips every level, nothing is skipped).
 - anything hires_partial rejects (skybox_clearday has no mips): the whole file, as the
   engine's own loader reads it; except a DXT file without mips that tex_upload's mipless branch
   (warband.c) would downscale under the cap: stored already downscaled (make_vtex.py's
   dxt_downscale, bit-exact with dxtscale.c, the same as the vtex 256x128 skybox_clearday),
   so the device neither reads nor converts the 1024x512 original.
The device uses an entry only if the main/Textures listing (and the vtex listing for a vtex
source) shows the sizes recorded here, the d3dx call's cap equals the entry's cap, tex_redirect
picks the same folder, and the stored header gives the same tail offset. Anything else: the
card path.

Layout (little endian), same header as texpack.bin / vsnd.pak (io.c pack_index):
  header 32 B: 'WBHG', version 1, count, entry size 64, index offset 32, data offset,
               total size, 0
  entry 64 B:  name[36] (NUL padded), cap, flags (bit 0: source is the vtex copy,
               bit 1: stored whole for the engine's loader, bit 2: and downscaled to the
               cap), original size (main/Textures), source size, tail offset (>= 128),
               pack offset, stored length (128 + source size - tail offset; the source size
               for a whole entry; the downscaled file's size with bit 2)
  data: [header | tail] per entry at 512-byte aligned offsets, in boot request order.
"""
import hashlib
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import make_texpack as mt  # noqa: E402
import make_vtex as mv  # noqa: E402

MAGIC = b'WBHG'
VERSION = 1
ENT = 64
NAME = 36
ALIGN = 512

# Boot request order (device log [tex] hires lines and the texpack.bin boot order), cap.
ENTRIES = [
    ('skybox_night_1.dds', 512), ('skybox_night_2.dds', 512), ('skybox_cloud_1.dds', 512),
    ('skybox_cloud_2.dds', 512), ('skybox_sunset_1.dds', 512), ('skybox_clearday.dds', 512),
    ('tree_a.dds', 512), ('tree_c.dds', 512), ('bushes.dds', 512), ('grass.dds', 512),
    ('tree_e.dds', 512), ('tree_f.dds', 512),
]


def hires_tail(b, cap):
    """texpack.c hires_partial: tail offset, or None when it falls back to the engine's loader."""
    if len(b) < 128:
        return None
    h = [mt.u32(b, 4 * i) for i in range(32)]
    if h[0] != 0x20534444 or h[1] != 124 or not (h[2] & 0x20000) or h[7] < 2 or (h[28] & 0x200) or \
            (h[28] & 0x200000):
        return None
    bpb = mt.bpb_of(h)
    if not bpb or not (h[20] & 4):
        return None
    w, hh, s = h[4], h[3], 0
    while ((w >> s) > cap or (hh >> s) > cap) and (w >> s) > 4 and (hh >> s) > 4:
        s += 1
    if s >= h[7]:
        s = 0
    off = 128
    for lv in range(s):
        lw, lh = max(1, w >> lv), max(1, hh >> lv)
        off += ((lw + 3) // 4) * ((lh + 3) // 4) * bpb
    if len(b) <= off or len(b) > (64 << 20):
        return None
    return off


def prescale(name, b, cap):
    """warband.c tex_upload, mipless branch with a hiresgear cap: the file the GPU gets, or None
    when it uploads the original as it is (or the runtime would not use the cap)."""
    if len(b) < 128 or b[:4] != b'DDS ':
        return None
    hsize, fl, H, W = struct.unpack_from('<4I', b, 4)
    mc, = struct.unpack_from('<I', b, 28)
    pff, = struct.unpack_from('<I', b, 80)
    cc = b[84:88]
    caps2, = struct.unpack_from('<I', b, 112)
    if hsize != 124 or not (pff & mv.DDPF_FOURCC) or cc not in mv.BPB or caps2 or mc > 16:
        return None
    if ((fl & mv.DDSD_MIPMAPCOUNT) and mc > 1) or mv.is_ui_texture(name):
        return None
    bpb = mv.BPB[cc]
    if not (1 <= W <= 16384 and 1 <= H <= 16384) or len(b) != 128 + mv.level_size(W, H, bpb):
        return None
    s = mv.shrink_steps(W, H, cap)
    if not s or mv.level_size(W >> s, H >> s, 16) > mv.DXT_BUF:  # tex_upload's 16 B/block check
        return None
    data = mv.dxt_downscale(mv.GL_FMT[cc], b[128:], W, H, s)
    if data is None:
        return None
    return mv.new_header(b[:128], W >> s, H >> s, mc, mv.level_size(W, H, bpb), len(data)) + data


def main(argv):
    if len(argv) != 3:
        print(__doc__)
        return 2
    tex, vtex, out = argv
    tex_names = {f.lower(): f for f in os.listdir(tex)}
    vtex_names = {f.lower(): f for f in os.listdir(vtex)} if os.path.isdir(vtex) else {}
    count = len(ENTRIES)
    data_off = (32 + count * ENT + ALIGN - 1) // ALIGN * ALIGN
    off = data_off
    index = bytearray()
    blobs = []
    for n, cap in ENTRIES:
        o = tex_names.get(n.lower())
        if not o:
            print('not in main/Textures, skipped: %s' % n)
            continue
        ob = open(os.path.join(tex, o), 'rb').read()
        src, flags = ob, 0
        v = vtex_names.get(n.lower())
        if v and not n.lower().startswith('skybox'):
            vb = open(os.path.join(vtex, v), 'rb').read()
            ok = mt.vtex_ok_listed(vb, len(ob))
            if ok < 0:
                ok = 1 if mt.vtex_ok(vb, ob) else 0
            if ok:
                src, flags = vb, 1
        t = hires_tail(src, cap)
        if t is None:
            t, flags = 128, flags | 2
            stored = src
            ps = prescale(o, src, cap)
            if ps is not None:
                stored, flags = ps, flags | 4
        else:
            stored = src[:128] + src[t:]
        index += struct.pack('<%ds7I' % NAME, o.encode('latin1'), cap, flags, len(ob), len(src), t, off,
                             len(stored))
        blobs.append((off, stored))
        print('%-22s cap %d %s%s%s src %7d tail %7d stored %7d at %d md5 %s' % (
            o, cap, 'vtex' if flags & 1 else 'main', ' whole' if flags & 2 else '',
            ' downscaled' if flags & 4 else '', len(src), t, len(stored), off,
            hashlib.md5(stored).hexdigest()))
        off = (off + len(stored) + ALIGN - 1) // ALIGN * ALIGN
    count = len(blobs)
    total = off
    pack = bytearray(total)
    pack[0:32] = struct.pack('<4s7I', MAGIC, VERSION, count, ENT, 32, data_off, total, 0)
    pack[32:32 + len(index)] = index
    for o, b in blobs:
        pack[o:o + len(b)] = b
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    mt.write_atomic(out, bytes(pack))
    print('%s: %d textures, %d bytes' % (out, count, total))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
