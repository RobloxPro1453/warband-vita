#!/usr/bin/env python3
"""Rank Warband scenes by terrain size: which sieges/towns/fields need the most memory
(memory planning). Reads Modules/Native/scenes.txt (game data, not in the repo).

Terrain code (hex, up to 192 bits), 32-bit words from the right: word 3 bits 0-9 = size x,
bits 10-19 = size y (metres). Checked against device logs: Terrain_generator::build_manifold
(0x11d014) face block = area x ~0.0169 KB/m2 for scn_random_scene_desert (420x420, 2984 KB) and
scn_castle_31_exterior (404x401, 2736 KB). scn_castle_24_exterior (458x456) gave 6218 KB =
~0.0298 KB/m2; its word 5 is 1, the other two have 2. So the density per word-5 value is a
guess from one point: --k1 / --k2 override it. The navmesh total (faces + vertices + edges)
was ~3x the face block in the castle_24 siege (18.8 MB).

Usage: scene_terrain_rank.py scenes.txt [--top 30] [--filter castle,town,village,random,field]
"""
import argparse


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("scenes")
    ap.add_argument("--top", type=int, default=30)
    ap.add_argument("--filter", default="", help="comma separated name parts (castle,town,...)")
    ap.add_argument("--k1", type=float, default=0.0298, help="face KB per m2 when word 5 == 1 (castle_24)")
    ap.add_argument("--k2", type=float, default=0.0169, help="face KB per m2 otherwise (desert, castle_31)")
    a = ap.parse_args()
    parts = [p for p in a.filter.split(",") if p]
    rows = []
    idx = -1
    with open(a.scenes, errors="replace") as f:
        for line in f:
            s = line.split()
            if not s or not s[0].startswith("scn_"):
                continue
            idx += 1
            if parts and not any(p in s[0] for p in parts):
                continue
            try:
                v = int(s[10], 16) if s[10].startswith("0x") else int(s[10])
            except (IndexError, ValueError):
                continue
            w = [(v >> (32 * k)) & 0xFFFFFFFF for k in range(6)]
            sx, sy = w[3] & 0x3FF, (w[3] >> 10) & 0x3FF
            if not sx or not sy:
                continue
            k = a.k1 if w[5] == 1 else a.k2
            faces_kb = sx * sy * k
            rows.append((faces_kb, idx, s[0], sx, sy, w[5]))
    rows.sort(reverse=True)
    print(f"{'site':>4} {'scene':34} {'size':>9} {'w5':>3} {'faces MB':>8} {'navmesh MB (~3x)':>16}")
    for faces_kb, idx, name, sx, sy, w5 in rows[: a.top]:
        print(f"{idx:>4} {name:34} {sx:>4}x{sy:<4} {w5:>3} {faces_kb / 1024:8.1f} {3 * faces_kb / 1024:16.1f}")


if __name__ == "__main__":
    main()
