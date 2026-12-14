#!/usr/bin/env python3
"""Memory report from a Warband Vita log.txt.

Reads the [mem], [mission], [load], [perf], [big], [spill], [oom], [gov] lines and prints, per
mission: the scene, memory at setup start/done, what the setup took, the worst point during
the mission, and a verdict (OK / WARN / FAIL). Then the session trend on the world map (what
grows over a long session). Exit status 1 if any mission is FAIL, so a test script can stop.

Usage: mem_report.py log.txt [--syms syms.txt] [--warn-mb 12] [--fail-mb 4]
"""
import argparse
import bisect
import re
import sys

TEXT_BASE = 0x98000000

R_MEM = re.compile(
    r"^(\d+) \[mem\] (.+?): heap (\d+)/(\d+) KB nfree (\d+) KB \(est \d+\) rsv (\d+) KB mode (\w+) \| "
    r"spill phy (\d+)/(\d+) cdram (\d+)/(\d+) KB \(fmod (\d+), cold (\d+), emergency (\d+) KB in \d+\) \| "
    r"vgl free ram (\d+) vram (\d+) phy (\d+) KB \| lazy on card (\d+) KB, reloaded (\d+) KB total"
    r".*?vgl oom (\d+)")
R_PERF = re.compile(
    r"^(\d+) \[perf\] fps=([\d.]+) worst=(\d+) ms .*?heap=(\d+) KB nfree=(\d+) KB rsv=(\d+) KB "
    r"spill=(\d+) KB sfail=(\d+) mode=(\w+) vgl ram=(\d+) vram=(\d+) phy=(\d+) KB")
R_LOAD = re.compile(r"^(\d+) \[load\] mission (\S+) \(site (-?\d+)\) took (\d+) ms")
R_BIG = re.compile(r"^(\d+) \[big\] lr=([0-9A-Fa-f]{8}) (\d+) KB")
R_BAD = re.compile(r"\[oom\]|EMERGENCY|\[spill\] full|\[spill\] mode spill|large fallback|\[gov\] (critical|degrade|refuse)")


def mem_fields(m):
    g = m.groups()
    return dict(t=int(g[0]), what=g[1], heap=int(g[2]), total=int(g[3]), nfree=int(g[4]), rsv=int(g[5]),
                mode=g[6], sphy=int(g[7]), sphy_cap=int(g[8]), scd=int(g[9]), scd_cap=int(g[10]),
                fmod=int(g[11]), cold=int(g[12]), emerg=int(g[13]), vram_ram=int(g[14]), vram=int(g[15]),
                vphy=int(g[16]), lazy_card=int(g[17]), lazy_rel=int(g[18]), vgloom=int(g[19]))


def headroom(d):
    """KB an engine request can still get: newlib free + reserve + free spill (both tiers)."""
    return d["nfree"] + d["rsv"] + (d["sphy_cap"] - d["sphy"]) + (d["scd_cap"] - d["scd"])


def load_syms(path):
    if not path:
        return None
    addrs, names = [], []
    with open(path, errors="replace") as f:
        for line in f:
            p = line.split(None, 2)
            if len(p) == 3 and p[1] in "TtWw":
                try:
                    addrs.append(int(p[0], 16))
                    names.append(p[2].strip())
                except ValueError:
                    pass
    z = sorted(zip(addrs, names))
    return [a for a, _ in z], [n for _, n in z]


def sym(syms, off):
    if not syms:
        return ""
    i = bisect.bisect_right(syms[0], off) - 1
    return syms[1][i].split("(")[0] if i >= 0 else ""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("--syms")
    ap.add_argument("--warn-mb", type=float, default=12.0, help="headroom below this = WARN (default 12)")
    ap.add_argument("--fail-mb", type=float, default=4.0, help="headroom below this = FAIL (default 4)")
    a = ap.parse_args()
    syms = load_syms(a.syms)
    warn_kb, fail_kb = a.warn_mb * 1024, a.fail_mb * 1024

    missions, maps, cur = [], [], None
    with open(a.log, errors="replace") as f:
        for line in f:
            m = R_MEM.match(line)
            if m:
                d = mem_fields(m)
                if d["what"] == "mission setup start":
                    cur = dict(start=d, done=None, scene="?", site=None, load_ms=None, worst=0, min_head=None,
                               min_nfree=None, min_vphy=None, max_spill=0, bad=[], big=[], fps=[])
                    missions.append(cur)
                elif d["what"].startswith("mission setup done") and cur:
                    cur["done"] = d
                    h = headroom(d)
                    cur["min_head"] = h if cur["min_head"] is None else min(cur["min_head"], h)
                elif d["what"] == "map":
                    maps.append(d)
                    cur = None
                continue
            m = R_LOAD.match(line)
            if m and missions:
                missions[-1]["scene"], missions[-1]["site"], missions[-1]["load_ms"] = m.group(2), int(m.group(3)), int(m.group(4))
                continue
            if cur is None:
                continue
            m = R_PERF.match(line)
            if m:
                g = m.groups()
                nfree, rsv, worst, vphy = int(g[4]), int(g[5]), int(g[2]), int(g[11])
                cur["worst"] = max(cur["worst"], worst)
                cur["fps"].append(float(g[1]))
                cur["min_nfree"] = nfree if cur["min_nfree"] is None else min(cur["min_nfree"], nfree)
                cur["min_vphy"] = vphy if cur["min_vphy"] is None else min(cur["min_vphy"], vphy)
                cur["max_spill"] = max(cur["max_spill"], int(g[6]))
                if cur["done"]:
                    d = cur["done"]
                    spill_cap = d["sphy_cap"] + d["scd_cap"]
                    h = nfree + rsv + max(0, spill_cap - int(g[6]))
                    cur["min_head"] = min(cur["min_head"], h)
                continue
            m = R_BIG.match(line)
            if m and cur["done"] is None:
                off = int(m.group(2), 16) - TEXT_BASE
                cur["big"].append((off, int(m.group(3))))
                continue
            if R_BAD.search(line) and len(cur["bad"]) < 6:
                cur["bad"].append(line.strip()[:160])

    worst_verdict = 0
    print(f"{'#':>2} {'scene':28} {'site':>4} {'load s':>6} | {'setup heap':>10} {'spill':>6} {'lazy':>5} {'vphy':>5} "
          f"| {'head@done':>9} {'min head':>8} {'min nfree':>9} {'min vphy':>8} {'worst ms':>8} | verdict")
    for i, ms in enumerate(missions):
        s, d = ms["start"], ms["done"]
        if not d:
            print(f"{i:>2} {ms['scene'][:28]:28} {'':>4} {'':>6} | setup never finished (crash or log cut)  | FAIL")
            for b in ms["bad"]:
                print("     ", b)
            worst_verdict = 2
            continue
        dh = d["heap"] - s["heap"]
        dsp = (d["sphy"] + d["scd"]) - (s["sphy"] + s["scd"])
        dlz = d["lazy_rel"] - s["lazy_rel"]
        dvp = s["vphy"] - d["vphy"]
        mh = ms["min_head"]
        v = 0
        if mh is not None and mh < warn_kb:
            v = 1
        # newlib and vitaGL have their own floors: vitaGL falls back to newlib, never to the spill
        if (ms["min_nfree"] is not None and ms["min_nfree"] < 6 * 1024) or \
                (ms["min_vphy"] is not None and ms["min_vphy"] < 1536):
            v = max(v, 1)
        if (mh is not None and mh < fail_kb) or ms["bad"] or d["emerg"] or d["vgloom"]:
            v = 2
        worst_verdict = max(worst_verdict, v)
        print(f"{i:>2} {ms['scene'][:28]:28} {str(ms['site'] if ms['site'] is not None else ''):>4} "
              f"{(ms['load_ms'] or 0) / 1000:6.1f} | {dh / 1024:+10.1f} {dsp / 1024:+6.1f} {dlz / 1024:+5.1f} {dvp / 1024:+5.1f} "
              f"| {headroom(d) / 1024:9.1f} {mh / 1024:8.1f} {(ms['min_nfree'] or 0) / 1024:9.1f} "
              f"{(ms['min_vphy'] if ms['min_vphy'] is not None else d['vphy']) / 1024:8.1f} {ms['worst']:8} | "
              f"{['OK', 'WARN', 'FAIL'][v]}")
        if v and ms["big"]:
            big = ", ".join(f"{o:x}{'=' + sym(syms, o) if syms else ''} {kb} KB" for o, kb in ms["big"][:6])
            print("      big at setup:", big)
        for b in ms["bad"]:
            print("     ", b)
    if maps:
        f0, f1 = maps[0], maps[-1]
        print(f"\nworld map, first -> last of {len(maps)} [mem] map lines (t {f0['t'] / 1000:.0f} -> {f1['t'] / 1000:.0f} s):")
        for k, label in (("heap", "newlib used"), ("lazy_rel", "lazy reloaded"), ("fmod", "fmod (cdram)"),
                         ("scd", "spill cdram"), ("vphy", "vgl phy free"), ("vram", "vgl vram free"),
                         ("vram_ram", "vgl ram free")):
            print(f"  {label:14} {f0[k] / 1024:7.1f} -> {f1[k] / 1024:7.1f} MB ({(f1[k] - f0[k]) / 1024:+.1f})")
        print(f"  headroom       {headroom(f0) / 1024:7.1f} -> {headroom(f1) / 1024:7.1f} MB")
    print(f"\nresult: {['OK', 'WARN', 'FAIL'][worst_verdict]} (WARN: headroom < {a.warn_mb} MB, newlib free < 6 MB "
          f"or vgl phy < 1.5 MB; FAIL: headroom < {a.fail_mb} MB, [oom]/EMERGENCY/spill full/mode spill, vgl oom, "
          f"setup not finished)")
    return 1 if worst_verdict == 2 else 0


if __name__ == "__main__":
    sys.exit(main())
