#!/usr/bin/env python3
"""PS Vita button art for the Warband port, drawn from scratch.

Usage: python3 -I make_vglyph.py <outdir>

Writes into <outdir>:
  gamepad_buttons.dds    glyph atlas with the cell layout of
                         main/Textures/gamepad_buttons.dds (meshes in
                         CommonRes/gamepad_buttons.brf)
  gamepad_layout.dds     PS Vita controls picture, English labels
  gamepad_layout_tr.dds  the same picture with Turkish labels
  mouse_icon.dds         training hint icons (main/Textures/mouse_icon.dds,
                         meshes mouse_* in CommonRes): R / L slabs in place
                         of the Xbox RT / LT boxes, right stick discs
  <name>.png             preview: the decoded DDS over grey, full size
  <name>_400.png         the same preview at 400 px (about the size the
                         game shows it on the Vita screen; 512 px files only)

The DDS files have the format of the originals: DXT5, no mipmaps; the
gamepad_* files are 512x512 (262272 bytes), mouse_icon is 256x256 (65664
bytes). Nothing is read from the game data; every pixel comes from this
script (Pillow shapes, system fonts, seeded noise), so the output is the
port's own art and the same on every run.

Atlas cells (from the u/v of each g_buttons_* mesh):
  a=Cross  b=Circle  x=Square  y=Triangle   lb/lt=L  rb/rt=R
  start=START  back=SELECT  ls/rs=left/right stick
  dpad, dpu, dpl, dpr, dpd = D-pad (none / up / left / right / down lit)
  home=plain disc  nv, sound=empty
"""
import os
import random
import struct
import subprocess
import sys

from PIL import (Image, ImageChops, ImageDraw, ImageFilter, ImageFont,
                 ImageMath, ImageOps)

S = 4                       # supersampling factor for shapes
SIZE = 512

# mesh name -> (u0, u1, v0, v1); pixel x = u*512, y = (1-v)*512
CELLS = {
    "a":     (.0286, .2125, .7837, .9648),
    "x":     (.2200, .4039, .7837, .9648),
    "y":     (.4074, .5913, .7837, .9648),
    "b":     (.6016, .7855, .7837, .9648),
    "dpad":  (.7895, .9734, .7837, .9648),
    "ls":    (.0280, .2119, .5883, .7694),
    "rs":    (.2183, .4022, .5883, .7694),
    "start": (.4080, .5919, .5883, .7694),
    "sound": (.6018, .7857, .5883, .7694),
    "back":  (.7910, .9750, .5883, .7694),
    "home":  (.0266, .2105, .3964, .5775),
    "nv":    (.2177, .4016, .3964, .5775),
    "lb":    (.4094, .5933, .4277, .5457),
    "rb":    (.6016, .7855, .4277, .5457),
    "dpu":   (.7893, .9732, .3967, .5778),
    "lt":    (.4317, .5933, .1774, .4179),
    "rt":    (.6009, .7625, .1766, .4171),
    "dpl":   (.2171, .4010, .2016, .3827),
    "dpr":   (.7898, .9737, .2052, .3863),
    "dpd":   (.7895, .9734, .0140, .1951),
}
MARGIN = 2.0                # transparent px inside each rect (DXT blocks)

LABELS = {
    "en": {
        "next_shield": "Next Shield", "defend": "Defend",
        "next_weapon": "Next Weapon", "attack": "Attack",
        "quests": "Quests", "troops": "Select Troops",
        "weapon_mode": "Weapon Mode", "orders": "Orders",
        "talk": "Talk / Use", "drop": "Drop Weapon", "jump": "Jump",
        "kick": "Kick", "start": "Start", "leave": "Leave",
        "move": "Movement", "move2": "SELECT+Down: FPS Mode",
        "look": "Look", "look2": "SELECT+Up: Zoom",
    },
    "tr": {
        "next_shield": "Sonraki Kalkan", "defend": "Savun",
        "next_weapon": "Sonraki Silah", "attack": "Saldır",
        "quests": "Görevler", "troops": "Birlik Seç",
        "weapon_mode": "Silah Modu", "orders": "Emirler",
        "talk": "Konuş / Kullan", "drop": "Silahı Bırak", "jump": "Zıpla",
        "kick": "Tekme", "start": "Başlat", "leave": "Ayrıl",
        "move": "Hareket", "move2": "SELECT+Aşağı: FPS Modu",
        "look": "Bakış", "look2": "SELECT+Yukarı: Yakınlaştır",
    },
}


# ---------------------------------------------------------------- fonts

def find_font(cands, fallback):
    for fam, style in cands:
        try:
            out = subprocess.run(
                ["fc-list", "-f", "%{file}\n", ":family=%s:style=%s" % (fam, style)],
                capture_output=True, text=True, timeout=20).stdout.split()
        except (OSError, subprocess.SubprocessError):
            out = []
        if out:
            return sorted(out)[0]
    for p in fallback:
        if os.path.exists(p):
            return p
    sys.exit("no usable font found: " + ", ".join(f for f, _ in cands))


SERIF = find_font([("P052", "Roman"), ("C059", "Roman"), ("DejaVu Serif", "Book")],
                  ["/usr/share/fonts/truetype/dejavu/DejaVuSerif.ttf"])
SANS_B = find_font([("Liberation Sans", "Bold"), ("Nimbus Sans", "Bold"),
                    ("DejaVu Sans", "Bold")],
                   ["/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"])


def font(path, px):
    return ImageFont.truetype(path, max(1, int(round(px))))


# -------------------------------------------------------------- helpers

def noise(size, seed, cell, blur=0.0):
    """Smooth value noise, 0..255, stretched to full range."""
    w, h = size
    sw, sh = max(2, int(w // cell)), max(2, int(h // cell))
    rnd = random.Random(seed)
    im = Image.frombytes("L", (sw, sh), rnd.randbytes(sw * sh))
    im = im.resize((w, h), Image.BICUBIC)
    if blur:
        im = im.filter(ImageFilter.GaussianBlur(blur))
    return ImageOps.autocontrast(im, cutoff=1)


def stone_noise(size, seed):
    big = noise(size, seed, 14 * S, 2 * S)
    mid = noise(size, seed + 1, 4 * S, S)
    fine = noise(size, seed + 2, S)
    return Image.blend(Image.blend(big, mid, 0.45), fine, 0.3)


def solid(size, rgb):
    return Image.new("RGB", size, rgb)


def lerp_img(size, c0, c1, mask):
    """c0 where mask is 0, c1 where mask is 255."""
    return Image.composite(solid(size, c1), solid(size, c0), mask)


def scale_l(im, f):
    return im.point(lambda v: min(255, int(v * f)))


def emboss(h, d, gain):
    """128 = flat; brighter on slopes facing the top-left light."""
    a = ImageChops.offset(h, d, d)       # h(x-d, y-d)
    b = ImageChops.offset(h, -d, -d)     # h(x+d, y+d)
    return ImageMath.lambda_eval(
        lambda e: e["convert"](e["min"](e["max"](
            (e["float"](e["b"]) - e["a"]) * gain + 128, 0), 255), "L"), a=a, b=b)


def light(rgb, shade):
    return ImageChops.hard_light(rgb, Image.merge("RGB", (shade, shade, shade)))


def blur(im, r):
    return im.filter(ImageFilter.GaussianBlur(r))


def mix(*parts):
    """Weighted sum of L images: mix((im, w), ...) + offset as (None, c)."""
    kw = {}
    terms = []
    for i, (im, w) in enumerate(parts):
        if im is None:
            terms.append((None, w))
        else:
            kw["i%d" % i] = im
            terms.append(("i%d" % i, w))

    def f(e):
        acc = 0.0
        for k, w in terms:
            acc = acc + (w if k is None else e["float"](e[k]) * w)
        return e["convert"](e["min"](e["max"](acc, 0), 255), "L")
    return ImageMath.lambda_eval(f, **kw)


def rot(pts, cx, cy, ang):
    """Rotate points given relative to the centre by ang*90 degrees."""
    out = []
    for x, y in pts:
        for _ in range(ang % 4):
            x, y = -y, x
        out.append((cx + x, cy + y))
    return out


def bleed(img):
    """Fill RGB of fully transparent pixels from their neighbours (DXT)."""
    a = img.getchannel("A")
    hole = a.point(lambda v: 255 if v == 0 else 0)
    fill = Image.new("RGB", img.size, (64, 60, 54))
    for rad in (40, 12, 4, 1.5):
        bl = img.convert("RGBa").filter(ImageFilter.GaussianBlur(rad)).convert("RGBA")
        fill.paste(bl.convert("RGB"), mask=bl.getchannel("A").point(lambda v: 255 if v else 0))
    rgb = img.convert("RGB")
    rgb.paste(fill, mask=hole)
    rgb.putalpha(a)
    return rgb


def save_dds(img, path, size=SIZE):
    """DXT5, size x size, no mipmaps: 128 + size*size bytes."""
    tmp = path + ".tmp"
    bleed(img).save(tmp, format="DDS", pixel_format="DXT5")
    with open(tmp, "rb") as f:
        head = f.read(128)
    nbytes = os.path.getsize(tmp)
    if img.size != (size, size) or nbytes != 128 + size * size or head[84:88] != b"DXT5" or int.from_bytes(head[28:32], "little") > 1:
        os.remove(tmp)
        sys.exit("unexpected DDS output for %s (%d bytes)" % (path, nbytes))
    # Header as in the game's files: linear size = whole top level,
    # RGBBitCount 0 (Pillow writes 2060 and 32 there).
    with open(tmp, "r+b") as f:
        f.seek(20)
        f.write(struct.pack("<I", size * size))
        f.seek(88)
        f.write(struct.pack("<I", 0))
    os.replace(tmp, path)


def previews(path):
    im = Image.open(path).convert("RGBA")
    bg = Image.new("RGBA", im.size, (128, 128, 128, 255))
    bg.alpha_composite(im)
    base = os.path.splitext(path)[0]
    bg.convert("RGB").save(base + ".png")
    if im.width > 400:
        bg.convert("RGB").resize((400, 400), Image.LANCZOS).save(base + "_400.png")


# ------------------------------------------------------------ atlas cells

class Cell:
    """One atlas cell drawn at S times the final size."""

    def __init__(self, name):
        u0, u1, v0, v1 = CELLS[name]
        self.l, self.r = u0 * SIZE, u1 * SIZE
        self.t, self.b = (1 - v1) * SIZE, (1 - v0) * SIZE
        self.x0, self.y0 = int(self.l), int(self.t)
        self.w = int(-(-self.r // 1)) - self.x0
        self.h = int(-(-self.b // 1)) - self.y0
        self.size = (self.w * S, self.h * S)
        # centre and usable half extents, in cell pixels (1x)
        self.cx = (self.l + self.r) / 2 - self.x0
        self.cy = (self.t + self.b) / 2 - self.y0
        self.hw = (self.r - self.l) / 2 - MARGIN
        self.hh = (self.b - self.t) / 2 - MARGIN
        self.masks = {k: Image.new("L", self.size, 0) for k in ("base", "hi", "lo", "cut")}
        self.d = {k: ImageDraw.Draw(m) for k, m in self.masks.items()}

    def p(self, x, y):
        """Cell-centre relative 1x coords -> supersampled pixel coords."""
        return ((self.cx + x) * S, (self.cy + y) * S)

    def circle(self, layer, r, x=0.0, y=0.0, fill=255):
        (px, py) = self.p(x, y)
        self.d[layer].ellipse((px - r * S, py - r * S, px + r * S, py + r * S), fill=fill)

    def ring(self, layer, r, t, x=0.0, y=0.0):
        self.circle(layer, r + t / 2, x, y)
        self.circle(layer, r - t / 2, x, y, fill=0)

    def poly(self, layer, pts, fill=255):
        self.d[layer].polygon([self.p(x, y) for x, y in pts], fill=fill)

    def rect(self, layer, x0, y0, x1, y1, rad=0.0, fill=255):
        a, b = self.p(x0, y0)
        c, d = self.p(x1, y1)
        self.d[layer].rounded_rectangle((a, b, c, d), radius=rad * S, fill=fill)

    def text(self, layer, s, px, x=0.0, y=0.0, fill=255, fnt=None):
        self.d[layer].text(self.p(x, y), s, font=font(fnt or SANS_B, px * S),
                           fill=fill, anchor="mm")

    def fit_text(self, s, width, px):
        while px > 6 and font(SANS_B, px * S).getlength(s) > width * S:
            px -= 0.5
        return px

    def disc(self):
        r = min(self.hw, self.hh)
        self.circle("base", r)
        return r

    def slab(self):
        self.rect("base", -self.hw, -self.hh, self.hw, self.hh, rad=6)

    def render(self, seed):
        m = self.masks
        base = m["base"]
        if not base.getbbox():
            return Image.new("RGBA", (self.w, self.h), (64, 60, 54, 0))
        hi = ImageChops.multiply(m["hi"], base)
        lo = ImageChops.multiply(m["lo"], base)
        cut = ImageChops.multiply(m["cut"], ImageChops.lighter(hi, lo))
        raised = ImageChops.lighter(hi, lo)
        n = stone_noise(self.size, seed)
        nf = noise(self.size, seed + 7, S)
        # height: bevelled slab + raised symbols - engraved marks + grain
        h = mix((blur(base, 2.6 * S), 0.55), (blur(raised, 0.7 * S), 0.38),
                (blur(cut, 0.5 * S), -0.3), (n, 0.12), (nf, 0.06), (None, -10))
        shade = emboss(h, S, 2.4)
        col = lerp_img(self.size, (52, 51, 47), (104, 102, 94), n)
        # symbol shadow on the slab
        sh = ImageChops.offset(blur(raised, 1.4 * S), int(1.4 * S), int(1.6 * S))
        sh = scale_l(ImageChops.subtract(sh, raised), 0.55)
        col = Image.composite(solid(self.size, (18, 17, 15)), col, sh)
        col = Image.composite(lerp_img(self.size, (70, 68, 62), (90, 88, 80), n), col, lo)
        col = Image.composite(lerp_img(self.size, (184, 181, 168), (226, 223, 210), n), col, hi)
        col = Image.composite(solid(self.size, (40, 38, 34)), col, cut)
        # thin dark edge
        edge = ImageChops.subtract(base, base.filter(ImageFilter.MinFilter(2 * S + 1)))
        col = Image.composite(solid(self.size, (26, 25, 22)), col, scale_l(edge, 0.6))
        col = light(col, shade)
        col.putalpha(base)
        return col.resize((self.w, self.h), Image.BOX)


def sym_cross(c, k=1.0):
    a, t = 21 * k, 9 * k
    for ang in (0, 1):
        # bar along the diagonal
        pts = [(-a, -a + t * 0.7), (-a + t * 0.7, -a), (a, a - t * 0.7), (a - t * 0.7, a)]
        if ang:
            pts = [(-x, y) for x, y in pts]
        c.poly("hi", pts)


def sym_circle(c, k=1.0):
    c.ring("hi", 21 * k, 8.5 * k)


def sym_square(c, k=1.0):
    s, t = 20 * k, 8.5 * k
    c.rect("hi", -s - t / 2, -s - t / 2, s + t / 2, s + t / 2)
    c.rect("hi", -s + t / 2, -s + t / 2, s - t / 2, s - t / 2, fill=0)


def tri(rin, dy):
    rc = 2 * rin           # circumradius of an equilateral triangle
    return [(0, -rc + dy), (rc * 0.8660254, rin + dy), (-rc * 0.8660254, rin + dy)]


def sym_triangle(c, k=1.0):
    t = 8.5 * k
    rc = 12.5 * k
    dy = (rc + t / 2) * 2 / 4 * 0.9      # centre the bounding box, not the centroid
    c.poly("hi", tri(rc + t / 2, dy))
    c.poly("hi", tri(rc - t / 2, dy), fill=0)


def sym_dpad(c, lit):
    g, e, w = 5.0, 36.0, 21.0
    arm = [(0, -g), (w / 2, -g - w / 2), (w / 2, -e), (-w / 2, -e), (-w / 2, -g - w / 2)]
    for ang, name in ((0, "up"), (1, "right"), (2, "down"), (3, "left")):
        layer = "hi" if lit is None or lit == name else "lo"
        c.poly(layer, rot(arm, 0, 0, ang))


def sym_stick(c, letter):
    c.ring("hi", 32, 5)
    c.circle("hi", 20)
    c.text("cut", letter, 26, y=0.5)


def sym_word(c, word):
    px = c.fit_text(word, 68, 20)
    c.text("hi", word, px, y=0.5)
    c.rect("hi", -31, -19, 31, -14.5, rad=2)
    c.rect("hi", -31, 15.5, 31, 20, rad=2)


def cell_seed(name):
    return 100 + 11 * list(CELLS).index(name)


def draw_cell(name):
    """The atlas cell `name` with its shapes drawn, not yet rendered."""
    c = Cell(name)
    if name in ("nv", "sound"):
        pass
    elif name in ("lb", "rb", "lt", "rt"):
        c.slab()
        letter = "L" if name[0] == "l" else "R"
        px = 40 if name in ("lb", "rb") else 56
        c.text("hi", letter, px, y=1)
    else:
        c.disc()
        if name == "a":
            sym_cross(c)
        elif name == "b":
            sym_circle(c)
        elif name == "x":
            sym_square(c)
        elif name == "y":
            sym_triangle(c)
        elif name.startswith("dp"):
            sym_dpad(c, {"dpad": None, "dpu": "up", "dpd": "down",
                         "dpl": "left", "dpr": "right"}[name])
        elif name in ("ls", "rs"):
            sym_stick(c, "L" if name == "ls" else "R")
        elif name == "start":
            sym_word(c, "START")
        elif name == "back":
            sym_word(c, "SELECT")
        # home: plain disc
    return c


def build_atlas():
    atlas = Image.new("RGBA", (SIZE, SIZE), (64, 60, 54, 0))
    for name in CELLS:
        c = draw_cell(name)
        atlas.alpha_composite(c.render(cell_seed(name)), (c.x0, c.y0))
    return atlas


# --------------------------------------------------------- layout picture

def P(x, y):
    return (x * S, y * S)


def box(x0, y0, x1, y1):
    return (x0 * S, y0 * S, x1 * S, y1 * S)


def cbox(cx, cy, r):
    return box(cx - r, cy - r, cx + r, cy + r)


class Pic:
    # device geometry, 1x pixels
    # Leader lines are 4 px wide and run along x or y = 4k+2, so each one
    # fills whole 4x4 DXT blocks (dark, red, red, dark) and survives the
    # compression; button centres sit on those lines.
    BX0, BY0, BX1, BY1, BR = 102, 190, 410, 342, 46
    DPAD = (142, 230)
    FACE = (370, 230)
    FR, FO = 8.0, 20.0            # face button radius / offset
    SR = 13.0                     # stick well radius
    LSTICK = (162, 300)
    RSTICK = (350, 300)
    SELECT = (370, 314)           # lower right, clear of the right stick
    START = (390, 314)
    PSB = (124, 318)
    SCREEN = (181, 224, 331, 308)

    def __init__(self):
        self.size = (SIZE * S, SIZE * S)
        self.img = Image.new("RGBA", self.size, (0, 0, 0, 0))
        self.n = stone_noise(self.size, 7)

    def new(self):
        m = Image.new("L", self.size, 0)
        return m, ImageDraw.Draw(m)

    def material(self, m, c0, c1, alpha, bevel=2.0, gain=2.4, nmix=None):
        n = self.n if nmix is None else nmix
        col = lerp_img(self.size, c0, c1, n)
        if bevel:
            h = mix((blur(m, bevel * S), 0.8), (n, 0.05))
            col = light(col, emboss(h, S, gain))
        col.putalpha(scale_l(m, alpha / 255.0))
        self.img.alpha_composite(col)

    def flat(self, m, rgba):
        layer = Image.new("RGBA", self.size, rgba[:3] + (0,))
        layer.putalpha(scale_l(m, rgba[3] / 255.0))
        self.img.alpha_composite(layer)

    def body(self):
        x0, y0, x1, y1, r = self.BX0, self.BY0, self.BX1, self.BY1, self.BR
        # shoulder buttons along the upper corners
        m, d = self.new()
        # long enough that the SELECT+L / SELECT+R leaders also land on them
        for cx, a0, a1 in ((x0 + r, 192, 276), (x1 - r, 264, 348)):
            d.arc(cbox(cx, y0 + r, r + 3.5), a0, a1, fill=255, width=int(7 * S))
        self.material(m, (64, 56, 46), (84, 74, 60), 245, bevel=1.0, gain=4.0)
        # shell
        m, d = self.new()
        d.rounded_rectangle(box(x0, y0, x1, y1), radius=r * S, fill=255)
        self.material(m, (84, 72, 56), (112, 98, 80), 230, bevel=2.2, gain=3.2)
        # black glass front
        m, d = self.new()
        d.rounded_rectangle(box(x0 + 5, y0 + 5, x1 - 5, y1 - 5), radius=(r - 5) * S, fill=255)
        self.material(m, (40, 32, 22), (54, 45, 33), 232, bevel=1.0, gain=-1.5)
        # screen
        sx0, sy0, sx1, sy1 = self.SCREEN
        m, d = self.new()
        d.rounded_rectangle(box(sx0 - 1.5, sy0 - 1.5, sx1 + 1.5, sy1 + 1.5), radius=3 * S, fill=255)
        self.flat(m, (74, 63, 48, 255))
        m, d = self.new()
        d.rectangle(box(sx0, sy0, sx1, sy1), fill=255)
        self.flat(m, (12, 9, 6, 245))
        sheen, d = self.new()
        d.polygon([P(sx0, sy1 - 20), P(sx1 - 50, sy0), P(sx1 - 20, sy0), P(sx0, sy1 + 10)], fill=255)
        clip, d2 = self.new()
        d2.rectangle(box(sx0, sy0, sx1, sy1), fill=255)
        self.flat(ImageChops.multiply(blur(sheen, 3 * S), clip), (255, 240, 215, 16))
        # small round marks: PS button, speaker dots, camera
        m, d = self.new()
        d.ellipse(cbox(*self.PSB, 5.5), fill=255)
        self.material(m, (96, 86, 72), (124, 112, 96), 240, bevel=1.0, gain=3.0)
        m, d = self.new()
        d.ellipse(cbox(self.BX1 - 34, self.BY0 + 15, 1.8), fill=255)     # camera
        self.flat(m, (4, 3, 2, 230))

    def dpad(self):
        cx, cy = self.DPAD
        m, d = self.new()
        d.ellipse(cbox(cx, cy, 23.5), fill=255)
        self.flat(blur(m, 1.5 * S), (8, 6, 3, 150))
        g, e, w = 3.0, 20.5, 12.0
        arm = [(0, -g), (w / 2, -g - w / 2), (w / 2, -e), (-w / 2, -e), (-w / 2, -g - w / 2)]
        arrow = [(0, -e + 3.2), (2.8, -e + 7.2), (-2.8, -e + 7.2)]
        m, d = self.new()
        a, da = self.new()
        for ang in range(4):
            d.polygon([P(x, y) for x, y in rot(arm, cx, cy, ang)], fill=255)
            da.polygon([P(x, y) for x, y in rot(arrow, cx, cy, ang)], fill=255)
        self.material(m, (150, 138, 118), (178, 166, 144), 250, bevel=0.9, gain=3.5)
        self.flat(a, (40, 32, 22, 230))

    def face(self):
        cx, cy = self.FACE
        fo, fr = self.FO, self.FR
        m, d = self.new()
        for dx, dy in ((0, -fo), (fo, 0), (0, fo), (-fo, 0)):
            d.ellipse(cbox(cx + dx, cy + dy, fr), fill=255)
        self.material(m, (78, 70, 62), (102, 94, 84), 245, bevel=1.0, gain=3.5)
        s, d = self.new()
        t = 1.7
        # triangle (top)
        x, y = cx, cy - fo + 0.6
        for rin, fill in ((3.0 + t / 2, 255), (3.0 - t / 2, 0)):
            d.polygon([P(px + x, py + y) for px, py in tri(rin, 0)], fill=fill)
        # circle (right)
        x, y = cx + fo, cy
        d.ellipse(cbox(x, y, 4.5 + t / 2), fill=255)
        d.ellipse(cbox(x, y, 4.5 - t / 2), fill=0)
        # cross (bottom)
        x, y = cx, cy + fo
        a = 3.9
        for sgn in (1, -1):
            d.line([P(x - a, y - a * sgn), P(x + a, y + a * sgn)], fill=255, width=int(t * S))
        # square (left)
        x, y = cx - fo, cy
        a = 3.6
        d.rectangle(box(x - a - t / 2, y - a - t / 2, x + a + t / 2, y + a + t / 2), fill=255)
        d.rectangle(box(x - a + t / 2, y - a + t / 2, x + a - t / 2, y + a - t / 2), fill=0)
        self.flat(s, (236, 230, 214, 250))

    def sticks(self):
        for cx, cy in (self.LSTICK, self.RSTICK):
            m, d = self.new()
            d.ellipse(cbox(cx, cy, self.SR), fill=255)
            self.flat(m, (16, 12, 7, 235))
            m, d = self.new()
            d.ellipse(cbox(cx, cy, self.SR - 3), fill=255)
            self.material(m, (124, 112, 94), (152, 140, 120), 250, bevel=2.0, gain=3.0)
            m, d = self.new()
            d.ellipse(cbox(cx, cy, self.SR - 6), outline=255, width=int(1.1 * S))
            self.flat(m, (38, 30, 20, 170))
        m, d = self.new()
        for cx, cy in (self.SELECT, self.START):
            d.rounded_rectangle(box(cx - 7.5, cy - 3.3, cx + 7.5, cy + 3.3), radius=3.3 * S, fill=255)
        self.material(m, (150, 138, 118), (178, 166, 144), 250, bevel=0.8, gain=3.0)

    def leaders(self, lines):
        dark, dd = self.new()
        red, dr = self.new()
        for pts in lines:
            for (xa, ya), (xb, yb) in zip(pts, pts[1:]):
                if xa != xb and ya != yb:
                    raise ValueError("leader segments must be horizontal or vertical")
                if (xa, ya) != (xb, yb) and (ya if ya == yb else xa) % 4 != 2:
                    raise ValueError("leader off the 4k+2 grid: %r" % ((xa, ya, xb, yb),))
                xa, xb = sorted((xa, xb))
                ya, yb = sorted((ya, yb))
                dd.rectangle(box(xa - 2, ya - 2, xb + 2, yb + 2), fill=255)
                dr.rectangle(box(xa - 1, ya - 1, xb + 1, yb + 1), fill=255)
        self.flat(dark, (20, 4, 0, 255))
        self.flat(red, (178, 12, 6, 255))

    def badges(self, discs, pills):
        m, d = self.new()
        for cx, cy, r in discs:
            d.ellipse(cbox(cx, cy, r), fill=255)
        for x0, y0, x1, y1 in pills:
            d.rounded_rectangle(box(x0, y0, x1, y1), radius=(y1 - y0) / 2 * S, fill=255)
        self.material(m, (92, 70, 58), (112, 88, 74), 255, bevel=1.0, gain=2.5)

    def final(self):
        return self.img.resize((SIZE, SIZE), Image.BOX)


def build_layout(lang):
    L = LABELS[lang]
    pic = Pic()
    pic.body()
    pic.dpad()
    pic.face()
    pic.sticks()

    fl = font(SERIF, 15)
    fs = font(SERIF, 11.5)
    fb = font(SANS_B, 10)
    fbl = font(SANS_B, 12)

    def fit(s, f, path, px, width):
        while f.getlength(s) > width and px > 8:
            px -= 0.5
            f = font(path, px)
        return f

    texts = []      # (xy, text, font, anchor, fill)
    lines = []      # leader polylines, horizontal/vertical segments only
    LX, RX = 97, 415          # label anchors (right / left aligned)
    lw, rw = LX - 2, SIZE - RX - 2

    # D-pad arms, left column: up, left, down from outside, right from below
    cx, cy = pic.DPAD
    tip = 20.5
    rows = [
        (cy - 24, "quests", [(LX + 3, cy - 24), (cx, cy - 24), (cx, cy - tip + 1)]),
        (cy, "troops", [(LX + 3, cy), (cx - tip + 1, cy)]),
        (cy + 24, "weapon_mode", [(LX + 3, cy + 24), (cx, cy + 24), (cx, cy + tip - 1)]),
        (cy + 44, "orders", [(LX + 3, cy + 44), (cx + 28, cy + 44), (cx + 28, cy), (cx + tip - 1, cy)]),
    ]
    for y, key, pts in rows:
        texts.append(((LX, y), L[key], fit(L[key], fl, SERIF, 15, lw), "rm", None))
        lines.append(pts)

    # face buttons, START, SELECT: right column
    fx, fy = pic.FACE
    fo, fr = pic.FO, pic.FR
    sx, sy = pic.START
    ex, ey = pic.SELECT
    rows = [
        (fy - fo, "talk", [(RX - 3, fy - fo), (fx + fr, fy - fo)]),
        (fy, "drop", [(RX - 3, fy), (fx + fo + fr, fy)]),
        (fy + fo, "jump", [(RX - 3, fy + fo), (fx + fr, fy + fo)]),
        (fy + 44, "kick", [(RX - 3, fy + 44), (fx - fo, fy + 44), (fx - fo, fy + fr)]),
        (ey - 16, "leave", [(RX - 3, ey - 16), (ex, ey - 16), (ex, ey - 3)]),
        (pic.BY1 + 12, "start", [(RX - 3, pic.BY1 + 12), (sx, pic.BY1 + 12), (sx, sy + 3)]),
    ]
    for y, key, pts in rows:
        texts.append(((RX, y), L[key], fit(L[key], fl, SERIF, 15, rw), "lm", None))
        lines.append(pts)

    # shoulders: badge rows above each corner, lines straight down to L / R
    def corner_y(x, ccx):
        r = pic.BR + 3.5
        return pic.BY0 + pic.BR - (r * r - (x - ccx) ** 2) ** 0.5
    discs, pills = [], []
    for side in ("l", "r"):
        left = side == "l"
        ccx = pic.BX0 + pic.BR if left else pic.BX1 - pic.BR
        mirror = (lambda x: x) if left else (lambda x: SIZE - x)
        letter = "L" if left else "R"
        # SELECT+L / SELECT+R pill, upper row
        px_, py_ = mirror(146), 146
        pw = fb.getlength("SELECT+" + letter) + 12
        pills.append((px_ - pw / 2, py_ - 8, px_ + pw / 2, py_ + 8))
        texts.append(((px_, py_ + 0.5), "SELECT+" + letter, fb, "mm", (236, 226, 210, 255)))
        lines.append([(px_, py_ + 8), (px_, corner_y(px_, ccx))])
        key = "next_shield" if left else "next_weapon"
        tx = px_ - pw / 2 - 5 if left else px_ + pw / 2 + 5
        avail = tx - 2 if left else SIZE - tx - 2
        texts.append(((tx, py_), L[key], fit(L[key], fl, SERIF, 15, avail),
                      "rm" if left else "lm", None))
        # L / R disc, lower row
        dx_, dy_ = mirror(126), 170
        discs.append((dx_, dy_, 9.5))
        texts.append(((dx_, dy_ + 0.5), letter, fbl, "mm", (236, 226, 210, 255)))
        lines.append([(dx_, dy_ + 9.5), (dx_, corner_y(dx_, ccx))])
        key = "defend" if left else "attack"
        texts.append(((dx_ - 14 if left else dx_ + 14, dy_), L[key], fl,
                      "rm" if left else "lm", None))

    # sticks: labels below
    for (scx, scy), k1, k2 in ((pic.LSTICK, "move", "move2"), (pic.RSTICK, "look", "look2")):
        ty = 382
        lines.append([(scx, scy + pic.SR), (scx, ty - 12)])
        texts.append(((scx, ty), L[k1], fl, "mm", None))
        texts.append(((scx, ty + 17), L[k2], fit(L[k2], fs, SERIF, 11.5, 170), "mm", None))

    pic.leaders(lines)
    pic.badges(discs, pills)
    img = pic.final()

    # text at 1x for crisp hinting, on its own layer
    tl = Image.new("RGBA", img.size, (0, 0, 0, 0))
    td = ImageDraw.Draw(tl)
    for (x, y), s, f, anchor, fill in texts:
        if fill is None:
            # leader runs through the middle of the capitals
            cap = -f.getbbox("H", anchor="ls")[1]
            td.text((x, round(y + cap / 2)), s, font=f, fill=(0, 0, 0, 255), anchor=anchor[0] + "s")
        else:
            td.text((x, y), s, font=f, fill=fill, anchor=anchor)
    img.alpha_composite(tl)
    return img


# ------------------------------------------------------------ mouse icons

MOUSE_SIZE = 256

# Texel extents of the mouse_* quads (CommonRes), 1x pixels.
MOUSE_RT = (186, 29, 237, 110)          # mouse_left_click
MOUSE_LT = (186, 137, 237, 218)         # mouse_right_click
# Right stick discs, (x0, y0, x1, y1) pixel edges; stretched like the
# original ones so they look round once the quads are drawn on screen.
MOUSE_DISCS = [(45, 13, 82, 62),        # mouse_arrow_left
               (123, 35, 159, 84),      # mouse_arrow_down, arrow below
               (123, 158, 159, 207),    # mouse_arrow_up, arrow above
               (26, 174, 62, 223)]      # mouse_arrow_right
# Arrows: tip, direction, head length, head half width, shaft half width,
# length from the tip to the end of the shaft (under the disc centre).
MOUSE_ARROWS = [((14, 37.5), (-1, 0), 22, 22.5, 14.5, 49.5),
                ((141, 117), (0, 1), 29, 16, 10.5, 56),
                ((141, 124), (0, -1), 29, 16, 10.5, 58),
                ((93, 197), (1, 0), 22, 21, 13.5, 49)]


def arrow_pts(tip, d, head, head_half, shaft_half, length):
    tx, ty = tip
    dx, dy = d
    # u along the arrow (0 at the tip, negative towards the tail), v across;
    # the tip is blunted a little like the original art
    local = [(0, 1.2), (-head, head_half), (-head, shaft_half), (-length, shaft_half),
             (-length, -shaft_half), (-head, -shaft_half), (-head, -head_half), (0, -1.2)]
    return [P(tx + u * dx - v * dy, ty + u * dy + v * dx) for u, v in local]


def premul_resize(im, size):
    return im.convert("RGBa").resize(size, Image.LANCZOS).convert("RGBA")


def cell_image(name):
    im = draw_cell(name).render(cell_seed(name))
    return im.crop(im.getchannel("A").getbbox())


def build_mouse_icon():
    n = MOUSE_SIZE
    big = (n * S, n * S)
    img = Image.new("RGBA", big, (0, 0, 0, 0))

    def flat(m, rgba):
        layer = Image.new("RGBA", big, rgba[:3] + (0,))
        layer.putalpha(scale_l(m, rgba[3] / 255.0))
        img.alpha_composite(layer)

    # arrows: flat black, translucent, partly under the discs
    m = Image.new("L", big, 0)
    d = ImageDraw.Draw(m)
    for a in MOUSE_ARROWS:
        d.polygon(arrow_pts(*a), fill=255)
    flat(m, (10, 9, 8, 179))
    # plus: white with a thin dark rim (the engine tints it with white)
    vert, horz = (64, 112, 71, 135), (57, 120, 78, 127)
    for grow, rgba in ((1, (24, 22, 20, 220)), (0, (246, 244, 238, 255))):
        m = Image.new("L", big, 0)
        d = ImageDraw.Draw(m)
        for x0, y0, x1, y1 in (vert, horz):
            d.rectangle(box(x0 - grow, y0 - grow, x1 + grow, y1 + grow), fill=255)
        flat(m, rgba)
    img = img.resize((n, n), Image.BOX)

    # right stick discs from the atlas cell
    disc = cell_image("rs")
    for x0, y0, x1, y1 in MOUSE_DISCS:
        img.alpha_composite(premul_resize(disc, (x1 - x0, y1 - y0)), (x0, y0))
    # R / L slabs from the atlas trigger cells, aspect kept, 3 px margin
    for name, (x0, y0, x1, y1) in (("rt", MOUSE_RT), ("lt", MOUSE_LT)):
        slab = cell_image(name)
        k = min((x1 - x0 - 6) / slab.width, (y1 - y0 - 6) / slab.height)
        w, h = int(slab.width * k), int(slab.height * k)
        img.alpha_composite(premul_resize(slab, (w, h)),
                            (round((x0 + x1 - w) / 2), round((y0 + y1 - h) / 2)))
    return img


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    jobs = [("gamepad_buttons.dds", build_atlas, SIZE),
            ("gamepad_layout.dds", lambda: build_layout("en"), SIZE),
            ("gamepad_layout_tr.dds", lambda: build_layout("tr"), SIZE),
            ("mouse_icon.dds", build_mouse_icon, MOUSE_SIZE)]
    for name, fn, size in jobs:
        path = os.path.join(out, name)
        save_dds(fn(), path, size)
        previews(path)
        print(path)
    print("fonts:", SERIF, SANS_B)


if __name__ == "__main__":
    main()
