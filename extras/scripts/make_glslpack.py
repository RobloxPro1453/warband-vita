#!/usr/bin/env python3
"""Pack the engine's GLSL sources into one file read at boot (source/glslpack.c).

The engine opens ~460 separate .glsl files from patch/GLShadersOptimized (520
entries); each lookup on the card costs tens of milliseconds. The pack keeps
every file byte-identical (text up to its first NUL, like the engine's strcpy).

Usage: make_glslpack.py <game data dir>/patch/GLShadersOptimized <out>/glslpack.bin
Format: "GLPK" u32 version=1 u32 count, then per file:
        u16 name length, name bytes, u32 text length, text bytes, NUL.
"""
import os
import struct
import sys


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    src, out = sys.argv[1], sys.argv[2]
    names = sorted(f for f in os.listdir(src) if f.lower().endswith('.glsl') and os.path.isfile(os.path.join(src, f)))
    body = bytearray()
    for n in names:
        data = open(os.path.join(src, n), 'rb').read()
        data = data.split(b'\0', 1)[0]
        nb = n.encode('utf-8')
        body += struct.pack('<H', len(nb)) + nb + struct.pack('<I', len(data)) + data + b'\0'
    blob = b'GLPK' + struct.pack('<II', 1, len(names)) + bytes(body)
    tmp = out + '.tmp'
    with open(tmp, 'wb') as f:
        f.write(blob)
    os.replace(tmp, out)
    print(f'{out}: {len(names)} files, {len(blob)} bytes')


if __name__ == '__main__':
    main()
