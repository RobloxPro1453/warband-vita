#!/usr/bin/env python3
"""Offline texture shrink for the Vita port (like vsnd for sounds).

Usage: python3 -I make_vtex.py <game>/main/Textures <out> [--brf-root DIR]...

Writes <out>/<name> for every DDS the port would shrink at runtime anyway,
so the engine reads small files. Copy <out> to ux0:data/warband/vtex/;
reimpl/io.c tex_redirect then serves those files instead of main/Textures.

Rules mirror source/warband.c (glCompressedTexImage2D_warband) and
source/dxtscale.c:
- UI textures (is_ui_texture) are never written.
- Mipmapped DXT files: leading levels are dropped, the rest copied byte for
  byte. The engine itself skips up to ENGINE_SKIP_MAX levels when
  texture_detail < 100 (rglTexture::init_Imp 0x212400), except for textures
  whose brf flags have bit 0 or 1 set. A level dropped here adds to that
  skip, so we only drop what the runtime would still drop after the engine
  skip: max(0, s - p_max). Result: identical upload for any texture_detail.
- Mipless DXT files: same box filter + bounding-box encode as dxtscale.c,
  bit-exact, to 512 (main_menu*/loadscreen*) or TEX_MAX.
- Anything unusual (non-DXT, cubemap, odd size, extra bytes) is skipped and
  stays original. Every write is <name>.tmp + rename.
"""
import os
import struct
import sys

TEX_MAX = 256
BACKDROP_MAX = 512
ENGINE_SKIP_MAX = 2          # init_Imp: p is 0, 1 or 2
DXT_BUF = 256 * 1024         # warband.c dxt_buf
DDSD_MIPMAPCOUNT = 0x20000
DDPF_FOURCC = 0x4
BPB = {b'DXT1': 8, b'DXT3': 16, b'DXT5': 16}

UI_PREFIXES = ("font", "bg", "ui.", "ui_gadgets", "user_interface", "interface",
               "cursor", "button", "gamepad", "warrider_logo")


def is_ui_texture(n):
    nl = n.lower()
    if any(nl.startswith(p) for p in UI_PREFIXES):
        return True
    return "_window" in n          # strstr: case-sensitive


def is_backdrop(n):
    nl = n.lower()
    return nl.startswith("main_menu") or nl.startswith("loadscreen")


def shrink_steps(w, h, mx):
    s = 0
    while ((w >> s) > mx or (h >> s) > mx) and (w >> s) > 4 and (h >> s) > 4:
        s += 1
    return s


def level_size(w, h, bpb):
    return max(1, (w + 3) // 4) * max(1, (h + 3) // 4) * bpb


def chain(w, h, levels, bpb):
    """Byte sizes of 'levels' mip levels (dims halve, clamp to 1)."""
    out = []
    for _ in range(levels):
        out.append(level_size(w, h, bpb))
        w, h = max(1, w >> 1), max(1, h >> 1)
    return out


# ---------------------------------------------------------------- brf flags

def read_brf_flags(roots):
    """name.lower() -> list of brf texture flags (rglTexture +0xac)."""
    flags = {}
    bad = 0
    for root in roots:
        for dp, _, fn in os.walk(root):
            for f in fn:
                if not f.lower().endswith('.brf'):
                    continue
                try:
                    b = open(os.path.join(dp, f), 'rb').read()
                    got = parse_brf_textures(b)
                except (OSError, ValueError, struct.error):
                    bad += 1
                    continue
                for name, fl in got:
                    flags.setdefault(name.lower(), []).append(fl)
    return flags, bad


def parse_brf_textures(b):
    i = b.find(b'\x07\x00\x00\x00texture')
    if i < 0:
        return []
    o = i + 11
    n, = struct.unpack_from('<I', b, o)
    o += 4
    if n > 100000:
        raise ValueError('count')
    res = []
    for _ in range(n):
        ln, = struct.unpack_from('<I', b, o)
        if not 0 < ln < 256 or o + 4 + ln + 4 > len(b):
            raise ValueError('name')
        name = b[o + 4:o + 4 + ln].decode('latin1')
        o += 4 + ln
        fl, = struct.unpack_from('<I', b, o)
        o += 4
        if not name.isprintable():
            raise ValueError('name')
        res.append((name, fl))
    return res


# ------------------------------------------------- dxtscale.c, bit-exact

FMT_DXT1_RGBA, FMT_DXT3, FMT_DXT5 = 0x83F1, 0x83F2, 0x83F3
GL_FMT = {b'DXT1': FMT_DXT1_RGBA, b'DXT3': FMT_DXT3, b'DXT5': FMT_DXT5}  # engine 0x1d7584


def rgb565(c):
    return [((c >> 11) & 31) * 255 // 31, ((c >> 5) & 63) * 255 // 63, (c & 31) * 255 // 31]


def decode_block(blk, fmt):
    cb = blk if fmt == FMT_DXT1_RGBA else blk[8:16]
    c0 = cb[0] | cb[1] << 8
    c1 = cb[2] | cb[3] << 8
    p0, p1 = rgb565(c0), rgb565(c1)
    four = c0 > c1 or fmt != FMT_DXT1_RGBA
    if four:
        p2 = [(2 * p0[k] + p1[k]) // 3 for k in range(3)]
        p3 = [(p0[k] + 2 * p1[k]) // 3 for k in range(3)]
    else:
        p2 = [(p0[k] + p1[k]) // 2 for k in range(3)]
        p3 = [0, 0, 0]
    pal = [p0 + [255], p1 + [255], p2 + [255], p3 + [255 if four else 0]]
    idx = cb[4] | cb[5] << 8 | cb[6] << 16 | cb[7] << 24
    out = [list(pal[(idx >> (2 * i)) & 3]) for i in range(16)]
    if fmt == FMT_DXT3:
        for i in range(16):
            out[i][3] = ((blk[i // 2] >> (4 * (i & 1))) & 15) * 17
    elif fmt == FMT_DXT5:
        a = [blk[0], blk[1]] + [0] * 6
        if a[0] > a[1]:
            for k in range(1, 7):
                a[k + 1] = ((7 - k) * a[0] + k * a[1]) // 7
        else:
            for k in range(1, 5):
                a[k + 1] = ((5 - k) * a[0] + k * a[1]) // 5
            a[6], a[7] = 0, 255
        bits = int.from_bytes(blk[2:8], 'little')
        for i in range(16):
            out[i][3] = a[(bits >> (3 * i)) & 7]
    return out


def to565(r, g, b):
    return ((r * 31 + 127) // 255) << 11 | ((g * 63 + 127) // 255) << 5 | ((b * 31 + 127) // 255)


def encode_color(px, dxt1_alpha):
    mn, mx, any_t = [255, 255, 255], [0, 0, 0], False
    for p in px:
        if dxt1_alpha and p[3] < 128:
            any_t = True
            continue
        for k in range(3):
            if p[k] < mn[k]:
                mn[k] = p[k]
            if p[k] > mx[k]:
                mx[k] = p[k]
    if mn[0] > mx[0]:
        mn, mx = [0, 0, 0], [0, 0, 0]
    c0, c1 = to565(*mx), to565(*mn)
    three = any_t
    if three:
        if c0 > c1:
            c0, c1 = c1, c0
    elif c0 < c1:
        c0, c1 = c1, c0
    p0, p1 = rgb565(c0), rgb565(c1)
    if not three:
        pal = [p0, p1, [(2 * p0[k] + p1[k]) // 3 for k in range(3)],
               [(p0[k] + 2 * p1[k]) // 3 for k in range(3)]]
    else:
        pal = [p0, p1, [(p0[k] + p1[k]) // 2 for k in range(3)], [0, 0, 0]]
    idx = 0
    nj = 3 if three else 4
    for i, p in enumerate(px):
        if three and p[3] < 128:
            best = 3
        else:
            best, bd = 0, 1 << 30
            for j in range(nj):
                q = pal[j]
                d = (p[0] - q[0]) ** 2 + (p[1] - q[1]) ** 2 + (p[2] - q[2]) ** 2
                if d < bd:
                    bd, best = d, j
        idx |= best << (2 * i)
    return struct.pack('<HHI', c0, c1, idx)


def encode_block(px, fmt):
    if fmt == FMT_DXT1_RGBA:
        return encode_color(px, True)
    if fmt == FMT_DXT3:
        a = bytes(((px[2 * i][3] * 15 + 127) // 255) | (((px[2 * i + 1][3] * 15 + 127) // 255) << 4)
                  for i in range(8))
    else:
        mn = min(p[3] for p in px)
        mx = max(p[3] for p in px)
        al = [mx, mn] + [0] * 6
        for k in range(1, 7):
            al[k + 1] = ((7 - k) * al[0] + k * al[1]) // 7
        bits = 0
        for i, p in enumerate(px):
            best, bd = 0, 1 << 30
            for j in range(8):
                d = (p[3] - al[j]) ** 2
                if d < bd:
                    bd, best = d, j
            bits |= best << (3 * i)
        a = bytes([mx, mn]) + bits.to_bytes(6, 'little')
    return a + encode_color(px, False)


def dxt_downscale(fmt, src, w, h, s):
    """dxtscale.c dxt_downscale; returns bytes or None (runtime returns 0)."""
    bpb = 8 if fmt == FMT_DXT1_RGBA else 16
    f, nw, nh = 1 << s, w >> s, h >> s
    if s < 1 or s > 3 or (w & 3) or (h & 3) or (nw & 3) or (nh & 3) or nw < 4 or nh < 4:
        return None
    if (nw // 4) * (nh // 4) * bpb > DXT_BUF:
        return None
    sbw = w // 4
    n = f * f
    out = bytearray()
    for oby in range(nh // 4):
        for obx in range(nw // 4):
            acc = [[0, 0, 0, 0] for _ in range(16)]
            for sy in range(f):
                for sx in range(f):
                    bx, by = obx * f + sx, oby * f + sy
                    o = (by * sbw + bx) * bpb
                    px = decode_block(src[o:o + bpb], fmt)
                    for i in range(16):
                        ox = (sx * 4 + (i & 3)) // f
                        oy = (sy * 4 + (i >> 2)) // f
                        a = acc[oy * 4 + ox]
                        p = px[i]
                        a[0] += p[0]; a[1] += p[1]; a[2] += p[2]; a[3] += p[3]
            px = [[(a[k] + n // 2) // n for k in range(4)] for a in acc]
            out += encode_block(px, fmt)
    return bytes(out)


# ---------------------------------------------------------------- per file

def new_header(hdr, w, h, mc, old_l0, new_l0):
    hd = bytearray(hdr)
    struct.pack_into('<II', hd, 12, h, w)
    struct.pack_into('<I', hd, 28, mc)
    if struct.unpack_from('<I', hd, 20)[0] == old_l0:   # linear size
        struct.pack_into('<I', hd, 20, new_l0)
    return bytes(hd)


def plan(name, b, brf):
    """Return (new_bytes or None, reason)."""
    if is_ui_texture(name):
        return None, 'ui'
    if len(b) < 128 or b[:4] != b'DDS ':
        return None, 'not dds'
    hsize, fl, H, W = struct.unpack_from('<4I', b, 4)
    mc, = struct.unpack_from('<I', b, 28)
    pff, = struct.unpack_from('<I', b, 80)
    cc = b[84:88]
    caps2, = struct.unpack_from('<I', b, 112)
    if hsize != 124 or not (pff & DDPF_FOURCC) or cc not in BPB:
        return None, 'not dxt'
    if caps2 or not (1 <= W <= 16384 and 1 <= H <= 16384) or mc > 16:
        return None, 'odd header'
    bpb = BPB[cc]
    sizes = chain(W, H, max(mc, 1), bpb)
    if len(b) != 128 + sum(sizes):
        return None, 'size mismatch'
    levels = mc if (fl & DDSD_MIPMAPCOUNT) and mc > 1 else 1      # dds_levels()
    if levels == 1:
        if mc > 1:
            return None, 'mc without flag'
        mx = BACKDROP_MAX if is_backdrop(name) else TEX_MAX
        s = shrink_steps(W, H, mx)
        if not s:
            return None, 'small'
        data = dxt_downscale(GL_FMT[cc], b[128:], W, H, s)
        if data is None:
            return None, 'no downscale'
        nw, nh = W >> s, H >> s
        assert len(data) == level_size(nw, nh, bpb)
        return new_header(b[:128], nw, nh, mc, sizes[0], len(data)) + data, 'downscaled'
    s = shrink_steps(W, H, TEX_MAX)
    refs = brf.get(name.lower())
    pmax = 0 if refs and all(f & 3 for f in refs) else ENGINE_SKIP_MAX
    d = max(0, s - pmax)
    if not d:
        return None, 'small' if not s else 'engine skip'
    if mc - d < 2:
        return None, 'short chain'
    nw, nh = max(1, W >> d), max(1, H >> d)
    data = b[128 + sum(sizes[:d]):]
    assert len(data) == sum(chain(nw, nh, mc - d, bpb))
    return new_header(b[:128], nw, nh, mc - d, sizes[0], sizes[d]) + data, 'dropped %d' % d


def write_atomic(path, data):
    tmp = path + '.tmp'
    with open(tmp, 'wb') as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, path)


def main(argv):
    args, roots = [], []
    it = iter(argv)
    for a in it:
        if a == '--brf-root':
            roots.append(next(it))
        else:
            args.append(a)
    if len(args) != 2:
        print(__doc__)
        return 2
    src, out = args
    if not roots:
        # main/Textures -> game root (main/CommonRes, patch/Modules/*/Resource)
        roots = [os.path.dirname(os.path.dirname(os.path.abspath(src)))]
    brf, bad = read_brf_flags(roots)
    print('brf textures: %d names%s' % (len(brf), ', %d brf files unreadable' % bad if bad else ''))
    os.makedirs(out, exist_ok=True)

    reasons = {}
    n_in = b_in = n_out = b_out = b_after = 0
    written = set()
    for name in sorted(os.listdir(src)):
        if not name.lower().endswith('.dds'):
            continue
        b = open(os.path.join(src, name), 'rb').read()
        n_in += 1
        b_in += len(b)
        data, why = plan(name, b, brf)
        key = 'dropped' if why.startswith('dropped') else why
        reasons[key] = reasons.get(key, 0) + 1
        if data is None:
            b_after += len(b)
            continue
        write_atomic(os.path.join(out, name), data)
        written.add(name)
        n_out += 1
        b_out += len(data)
        b_after += len(data)

    stale = [f for f in os.listdir(out) if f.lower().endswith('.dds') and f not in written]
    print('read %d DDS, %.1f MB' % (n_in, b_in / 1048576))
    print('wrote %d files, %.1f MB (their originals: %.1f MB)' %
          (n_out, b_out / 1048576, (b_in - (b_after - b_out)) / 1048576))
    print('engine reads per launch: %.1f MB -> %.1f MB' % (b_in / 1048576, b_after / 1048576))
    print('by rule: ' + ', '.join('%s %d' % kv for kv in sorted(reasons.items())))
    if stale:
        print('WARNING: %d files in %s were not produced this run; delete them: %s' %
              (len(stale), out, ' '.join(stale[:10])))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
