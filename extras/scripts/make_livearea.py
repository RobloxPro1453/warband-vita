#!/usr/bin/env python3
"""Build Vita LiveArea PNGs from the user's own Warband textures.
usage: make_livearea.py <Textures dir> <out dir>"""
import sys, os
from PIL import Image, ImageEnhance

tex, out = sys.argv[1], sys.argv[2]
os.makedirs(out, exist_ok=True)
nord = Image.open(os.path.join(tex, "main_menu_nord.dds")).convert("RGBA")   # 1024x512 DXT3
load = Image.open(os.path.join(tex, "loadscreen.dds")).convert("RGBA")       # 1024x1024 DXT1
logo = Image.open(os.path.join(tex, "warrider_logo.dds")).convert("RGBA")    # 1024x256 DXT5
logo = logo.crop(logo.getbbox())

def fit(im, box, size):
    return im.crop(box).resize(size, Image.LANCZOS)

def put_logo(im, width, y):
    h = round(logo.height * width / logo.width)
    l = logo.resize((width, h), Image.LANCZOS)
    im.alpha_composite(l, ((im.width - width) // 2, y))
    return im

def save8(im, name):
    # LiveArea wants 8-bit palette PNGs, no alpha
    p = im.convert("RGB").quantize(256, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.FLOYDSTEINBERG)
    path = os.path.join(out, name)
    p.save(path, optimize=True)
    print(name, p.size, p.mode, os.path.getsize(path), "B")

# icon0 128x128: the nord's head from the main menu art
save8(fit(nord, (640, 20, 880, 260), (128, 128)), "icon0.png")
# bg0 840x500: the loading screen riders, 1.68:1 band from the middle
save8(ImageEnhance.Brightness(fit(load, (16, 60, 1008, 650), (840, 500))).enhance(0.85), "bg0.png")
# startup 280x158: menu art (right of the parchment panel) + logo
s = ImageEnhance.Brightness(fit(nord, (300, 0, 1024, 408), (280, 158))).enhance(0.6)
save8(put_logo(s, 240, 40), "startup.png")
# pic0 960x544: shown by the shell while the app boots (was the "android" text)
p = fit(load, (16, 24, 1008, 582), (960, 544))
save8(put_logo(p, 520, 372), "pic0.png")
