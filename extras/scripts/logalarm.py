#!/usr/bin/env python3
"""Alarms from a Warband Vita log.txt (device or Vita3K), so problems are found without a player.

Reads one log.txt and prints one line per alarm, most severe first:
  1. hitches:  every [perf] window whose worst frame is over --hitch-ms (250), with the lines of
               that window that explain it ([io], [gth2] scripts, [lazy], [big], plus load, save,
               shot, spill, agent, stall lines) and a class: card read / scripts / alloc / gl.
  2. memory:   newlib free under --nfree-mb (12), spill phy or cdram over --spill-pct (90 %),
               vitaGL phy under 1.5 MB, headroom (newlib free + reserve + free spill) under 8 MB.
  3. trends:   FMOD, cold tier, lazy reloads, tableau render targets, vitaGL free and headroom
               over the session, in MB per 10 minutes (needs >= 5 minutes of log).
  4. errors:   GL errors (GL_INVALID_OPERATION, GL_OUT_OF_MEMORY, ...), spill full / out of memory,
               large fallbacks, mode spill, vgl oom, EMERGENCY, [oom], circular pool overruns.
  5. crash:    [stall] reports, stallcore, pthread table full, lazy reload failures, battery, and
               (with --final) a log that ends inside a mission setup or without a clean quit.

Levels: STOP (stop the soak test now: the game is out of memory, stuck, crashed or the device
needs care), WARN (record it, keep going), INFO. Exit status 2 = STOP, 1 = WARN, 0 = OK, 3 = no log.

Usage:
  logalarm.py log.txt                   whole log
  logalarm.py log.txt --state st.json   only hitches/events after the last call (soak test);
                                        memory/trend checks always use the whole session
  logalarm.py log.txt --final [--core]  the game is gone (quit, crash): also check how the log ends
Thresholds: --hitch-ms 250 --nfree-mb 12 --spill-pct 90 --head-mb 8 (see --help).
The log is written by source/warband.c, perfgame*.c, lazymesh.c, reimpl/io.c, stallwd.c.
"""
import argparse
import json
import os
import re
import sys

STAT_TAGS = {"[spill]", "[io]", "[thr]", "[glt]", "[gpu]", "[gth]", "[gth2]", "[gth3]", "[gth4]",
             "[gth5]", "[gth6]", "[gth7]"}
R_LINE = re.compile(r"^(\d{7}) (.*)$")
R_PERF = re.compile(r"\[perf\] fps=([\d.]+) worst=(\d+) ms slow=(\d+)/(\d+) swap=(\d+)/(\d+) ms heap=(\d+) KB "
                    r"nfree=(\d+) KB rsv=(\d+) KB spill=(\d+) KB sfail=(\d+) mode=(\w+) "
                    r"vgl ram=(\d+) vram=(\d+) phy=(\d+) KB")
R_MEM = re.compile(r"\[mem\] (.+?): heap (\d+)/(\d+) KB nfree (\d+) KB \(est \d+\) rsv (\d+) KB mode (\w+) \| "
                   r"spill phy (\d+)/(\d+) cdram (\d+)/(\d+) KB \(fmod (\d+), cold (\d+), emergency (\d+) KB in \d+\) \| "
                   r"vgl free ram (\d+) vram (\d+) phy (\d+) KB \| lazy on card (\d+) KB, reloaded (\d+) KB total"
                   r".*?vgl oom (\d+)")
R_IO = re.compile(r"\[io\] open (\d+)/(\d+) ms stat (\d+)/(\d+) ms read (\d+)/(\d+) KB/(\d+) ms")
R_GTH = re.compile(r"\[gth\] ms/frame \((\d+) frames\): frame ([\d.]+) waitgl ([\d.]+) lim ([\d.]+) "
                   r"mtick ([\d.]+).*? scene ([\d.]+) disp ([\d.]+).*?usleep>=50ms (\d+)")
R_GTH2 = re.compile(r"\[gth2\] .*?timed on (\d+) of (\d+) frames \| mission: excl ([\d.]+) trig ([\d.]+)\(([\d.]+)\) "
                    r"strig ([\d.]+)\(([\d.]+)\) scripts ([\d.]+)/fr")
R_GPU = re.compile(r"\[gpu\] .*?\| max ms begin (\d+) end (\d+) dq (\d+) finish (\d+)")
R_THR = re.compile(r"g24edd4=([\d.]+)")
R_GLT = re.compile(r"gl thread cpu ([\d.]+)")
R_SPILLCAP = re.compile(r"\[spill\] (\d+) MB (phycont|cdram|mpbss) at")
R_FMODCUR = re.compile(r"FMOD cur (\d+) max (\d+) KB")
R_TABLEAU = re.compile(r"\[tex\] tableau rt .*created (\d+), (\d+) KB created so far")
R_AGENT = re.compile(r"\[agent\] (\d+) added .*?(\d+) ms in add_troop")
R_SHOT = re.compile(r"\[shot\] swap \d+ fb \S+ \S+ held (\d+) ms")
R_PWR = re.compile(r"\[pwr\] battery ([\d.]+) C, (\d+)%, (not charging|charging)")
R_GLERR = re.compile(r"source/(\w+\.c):\d+: (\w+) set (GL_\w+)")
R_LOADM = re.compile(r"\[load\] mission (\S+) \(site (-?\d+)\) took (\d+) ms")
R_LOADMAP = re.compile(r"\[load\] map after mission took (\d+) ms")

LEVELS = {"STOP": 2, "WARN": 1, "INFO": 0}


def ts(t):
    """process ms -> 'mm:ss (s)'"""
    s = t // 1000
    return f"{s // 60:02d}:{s % 60:02d} ({s} s)"


def short(s, n=170):
    s = s.replace("\x1b", "")
    s = re.sub(r"\[[0-9;]*m", "", s)
    return s if len(s) <= n else s[:n - 3] + "..."


def read_sessions(path):
    """Split the log into process runs (timestamps restart). Returns list of [(t, text, raw)]."""
    sessions, cur, last_t = [], [], -1
    with open(path, "rb") as f:
        data = f.read()
    text = data.decode("utf-8", errors="replace")
    lines = text.split("\n")
    ends_clean = text.endswith("\n")
    for i, raw in enumerate(lines):
        m = R_LINE.match(raw)
        if not m:
            if cur and raw.strip():
                cur.append((cur[-1][0], raw.strip(), raw))
            continue
        t = int(m.group(1))
        if t + 5000 < last_t or (m.group(2).startswith("[build]") and cur):
            sessions.append(cur)
            cur = []
        cur.append((t, m.group(2), raw))
        last_t = t
    if cur:
        sessions.append(cur)
    return sessions, ends_clean, (lines[-1] if not ends_clean else "")


class Window:
    def __init__(self, t0):
        self.t0, self.t1 = t0, None
        self.perf = None
        self.events = []        # (t, text) before the [perf] line
        self.stats = {}         # tag -> text, printed right after [perf]
        self.ctx = "?"


def parse(sess):
    """Cut a session into [perf] windows and collect memory samples and markers."""
    wins, cur = [], Window(0)
    mem, perfs, fmodcur, tableau = [], [], [], []
    caps = {"phycont": 0, "cdram": 0, "mpbss": 0}  # multiplayer_data tier
    ctx = "boot/menu"
    marks = []                  # (t, kind, text)
    last_perf_t = None
    for t, s, _ in sess:
        tag = s.split(" ", 1)[0] if s.startswith("[") else ""
        # stats block printed right after [perf] (same 10 s window)
        if last_perf_t is not None and tag in STAT_TAGS and t - last_perf_t <= 150 and wins:
            key = tag if tag != "[spill]" else ("[spill]floor" if "floor:" in s else "[spill]live" if "live by" in s else None)
            if key and key not in wins[-1].stats:
                wins[-1].stats[key] = s
                if key == "[spill]floor":
                    m = R_FMODCUR.search(s)
                    if m:
                        fmodcur.append((t, int(m.group(1))))
                continue
        if tag == "[perf]":
            m = R_PERF.search(s)
            if m:
                cur.t1, cur.perf, cur.ctx = t, m, ctx
                wins.append(cur)
                perfs.append((t, m, ctx))
                cur = Window(t)
                last_perf_t = t
                continue
        cur.events.append((t, s))
        m = R_SPILLCAP.search(s)
        if m:
            caps[m.group(2)] = int(m.group(1)) * 1024
        m = R_MEM.search(s)
        if m:
            what = m.group(1)
            mem.append((t, what, m, ctx))
            if what == "map":
                ctx = "map"
            elif what == "mission setup start":
                ctx = "mission setup"
            elif what.startswith("game ended"):
                ctx = "menu"
            elif what.startswith("save opened"):
                ctx = "loading save"
        m = R_LOADM.search(s)
        if m:
            ctx = m.group(1)
        if R_LOADMAP.search(s):
            ctx = "map"
        m = R_TABLEAU.search(s)
        if m:
            tableau.append((t, int(m.group(2))))
        for kind, rx in MARKERS:
            if rx.search(s):
                marks.append((t, kind, s))
                break
    cur.ctx = ctx
    return wins, cur, mem, perfs, fmodcur, tableau, caps, marks


# (kind, regex): markers worth an alarm of their own; the level is decided in check_markers
MARKERS = [
    ("oom", re.compile(r"\[oom\]|\[spill\] out of memory|EMERGENCY")),
    ("spillfull", re.compile(r"\[spill\] full:")),
    ("modespill", re.compile(r"\[spill\] mode spill")),
    ("fallback", re.compile(r"\[spill\] large fallback")),
    ("glerr", re.compile(r"source/\w+\.c:\d+: \w+ set GL_")),
    ("circ", re.compile(r"Circular pool overrun")),
    ("stall", re.compile(r"\[stall\] no game frame|\[stall\] quit requested but")),
    ("stallok", re.compile(r"\[stall\] frames moving again")),
    ("stallcore", re.compile(r"\[stall\] stallcore: a stall report is followed")),
    ("pthr", re.compile(r"\[pthr\] object table full")),
    ("lazyfail", re.compile(r"\[lazy\] (reload failed|cache entry \d+ hash mismatch|cache write failed|cannot open cache|cache index full)")),
    ("quit", re.compile(r"\[remote\] quit requested")),
    ("pwr", re.compile(r"\[pwr\] battery")),
    ("savefail", re.compile(r"\[save\] backup .*FAILED")),
]


def f2(m, i):
    return float(m.group(i))


def classify(w):
    """Return (class, scores dict, notes) for a hitch window.

    Scores are ms in the 10 s window that each part can account for. A single long frame (spike:
    worst >= 1 s, at most 3 slow frames) is matched against one-off evidence; a window with many
    slow frames (sustained) goes to the part with the most time."""
    frames = int(w.perf.group(4)) or 1
    worst, slow = int(w.perf.group(2)), int(w.perf.group(3))
    sc = {"card read": 0.0, "scripts": 0.0, "map sim (not probed)": 0.0, "gl": 0.0, "alloc": 0.0}
    notes = []
    autosave = False
    io = R_IO.search(w.stats.get("[io]", ""))
    if io:
        opens, open_ms, stats_n, stat_ms, reads, read_kb, read_ms = map(int, io.groups())
        sc["card read"] = open_ms + stat_ms + read_ms
        if opens <= 4 and 2500 <= read_kb <= 6000 and reads and 40 <= read_kb / reads <= 80:
            autosave = True
            notes.append(f"autosave pattern: {read_kb} KB in {reads} reads of ~64 KB (save_current_game verify)")
    g = R_GTH.search(w.stats.get("[gth]", ""))
    g2 = R_GTH2.search(w.stats.get("[gth2]", ""))
    if g2:
        timed = int(g2.group(1))
        sc["scripts"] = (f2(g2, 4) + f2(g2, 6)) * timed     # measured, on the timed frames (1 in 4)
        if f2(g2, 6) >= 2:
            notes.append(f"simple triggers {f2(g2, 6):.1f} ms per timed frame ({timed} timed), calm map ~0.1")
    usl = 0
    if g:
        gfr = int(g.group(1)) or frames
        frame, waitgl, lim, mtick, scene, disp = (f2(g, i) for i in range(2, 8))
        usl = int(g.group(8))
        sc["gl"] = waitgl * gfr + usl * 50
        unprobed = max(0.0, frame - lim - waitgl - mtick - scene - disp)
        if not w.ctx.startswith("scn_"):
            sc["map sim (not probed)"] = max(0.0, unprobed - 10) * gfr
        if unprobed > 15:
            notes.append(f"game thread {unprobed:.1f} ms/frame outside the probed parts (calm map ~6)")
    gp = R_GPU.search(w.stats.get("[gpu]", ""))
    gmax = max(int(x) for x in gp.groups()) if gp else 0
    sc["gl"] += gmax
    texn = sum(1 for _, s in w.events if s.startswith("[tex] tex t="))
    if texn:
        sc["gl"] += texn * 2
        notes.append(f"{texn} texture uploads")
    nbig = sum(1 for _, s in w.events if s.startswith("[big] lr="))
    agent_ms = sum(int(m.group(2)) for m in (R_AGENT.search(s) for _, s in w.events) if m)
    spill_ev = sum(1 for _, s in w.events if re.search(r"\[spill\] (mode spill|large fallback|full)", s))
    sc["alloc"] = nbig * 40 + agent_ms + spill_ev * 300
    for _, s in w.events:
        m = R_SHOT.search(s)
        if m and int(m.group(1)) * 2 >= worst:
            return "test screenshot (shot.req held the swap, not gameplay)", sc, notes
    if any("[cheat] map SELECT+Cross" in s for _, s in w.events):
        notes.append("cheat teleport in this window")
    if R_LOADMAP.search(" ".join(s for _, s in w.events)):
        notes.append("return to the map after a mission in this window")
    if autosave and worst >= 1500:
        return "card read (autosave)", sc, notes
    if worst >= 1000 and slow <= 3:
        # one long frame: what single thing in this window could take that long?
        if autosave or sc["card read"] >= 0.2 * worst:
            return "card read" + (" (autosave)" if autosave else ""), sc, notes
        if sc["alloc"] >= 300:
            return "alloc", sc, notes
        if gmax >= 0.3 * worst or usl:
            return "gl", sc, notes
        if sc["scripts"] >= 0.3 * worst:
            return "scripts", sc, notes
        return "single long frame, cause not in the log (not probed)", sc, notes
    cls = max(sc, key=sc.get)
    if sc[cls] < 50:
        cls = "unexplained"
    if cls == "map sim (not probed)":
        cls = "scripts (map simulation, not probed)"
    return cls, sc, notes


def evidence(w):
    """The lines of a window that explain a hitch."""
    out = []
    io = w.stats.get("[io]")
    if io:
        out.append(short(io.split(";")[0] + ";" + io.split(";")[1] if ";" in io else io))
    g2 = w.stats.get("[gth2]")
    if g2:
        m = re.search(r"timed on .*?scripts [\d.]+/fr", g2)
        out.append("[gth2] " + (m.group(0) if m else short(g2, 120)))
    g = w.stats.get("[gth]")
    if g:
        m = re.search(r"\((\d+) frames\): (frame .*? disp [\d.]+)", g)
        u = re.search(r"usleep>=50ms (\d+)", g)
        if m:
            fr = re.sub(r" (agent|ai|dyn) [\d.]+ \([\d.]+/fr\)| \(excl [\d.]+\)", "", m.group(2))
            out.append(f"[gth] {fr}" + (f" usleep>=50ms {u.group(1)}" if u else ""))
    thr = R_THR.search(w.stats.get("[thr]", ""))
    if thr and float(thr.group(1)) > 0:
        out.append(f"[thr] game thread cpu {thr.group(1)} %")
    keep = re.compile(r"^\[(lazy|load|mission\] setup|save|agent|stall|shot\] swap|vis|conv)|^\[spill\] (mode|large|full|out)|"
                      r"^\[tex\] tableau|^\[mem\] (staging|EMERG)|^\[cheat\]|^\[heapmap\]|^\[strig\] spread")
    big = [s for _, s in w.events if s.startswith("[big] lr=")]
    if big:
        tot = sum(int(re.search(r" (\d+) KB", s).group(1)) for s in big)
        out.append(f"[big] {len(big)} allocations >= 2 MB, {tot} KB: " + "; ".join(short(s[6:], 40) for s in big[:3]))
    n = 0
    for t, s in w.events:
        if keep.search(s) and n < 6:
            out.append(f"{t / 1000:.1f}s " + short(s, 140))
            n += 1
    return out


def check_hitches(wins, since, hitch_ms, load_ms, first_game, alarms):
    pre = [w for w in wins if w.t1 < (first_game or 1 << 40) and int(w.perf.group(2)) > hitch_ms]
    if pre and first_game:
        alarms.append(("INFO", pre[-1].t1, "hitch", f"boot / menu / save load: {len(pre)} windows over {hitch_ms} ms "
                       f"before the game started at {ts(first_game)} (not counted)", []))
    for w in wins:
        if w.t1 <= since or first_game is None or w.t1 < first_game:
            continue
        worst = int(w.perf.group(2))
        if worst <= hitch_ms:
            continue
        fps = w.perf.group(1)
        # a mission scene load is one long frame: report it as a load, not as a hitch
        loads = [(t, s) for t, s in w.events if R_LOADM.search(s) or "[mission] setup_battle_scene" in s]
        if loads:
            st = next((t for t, s in w.events if "setup_battle_scene start" in s), None)
            dn = next((t for t, s in w.events if "setup_battle_scene done" in s), None)
            lm = next((R_LOADM.search(s) for t, s in w.events if R_LOADM.search(s)), None)
            took = int(lm.group(3)) if lm else (dn - st if st and dn else worst)
            scene = lm.group(1) if lm else "mission (scene name comes with the [load] line)"
            if worst <= took + 500:
                lvl = "WARN" if took > load_ms else "INFO"
                alarms.append((lvl, w.t1, "load", f"LOAD {ts(w.t1)} {scene} took {took} ms (worst frame {worst} ms)"
                               + (f", over {load_ms} ms" if took > load_ms else ""), []))
                continue
        cls, sc, notes = classify(w)
        score = " ".join(f"{k} {v:.0f}" for k, v in sorted(sc.items(), key=lambda kv: -kv[1]) if v >= 1)
        head = (f"HITCH {ts(w.t1)} worst {worst} ms, fps {fps}, slow {w.perf.group(3)}/{w.perf.group(4)}, "
                f"in {w.ctx}: {cls} (ms in the 10 s window, estimate: {score or 'nothing measured'})")
        body = [*notes, *evidence(w)]
        alarms.append(("WARN", w.t1, "hitch", head, body, cls))


def headroom_mem(m):
    nfree, rsv = int(m.group(4)), int(m.group(5))
    return nfree + rsv + (int(m.group(8)) - int(m.group(7))) + (int(m.group(10)) - int(m.group(9)))


def episodes(samples, bad):
    """samples: [(t, value, ctx)], bad(value)->bool. Return [(t0, t1, worst, ctx, n)]."""
    eps, cur = [], None
    for t, v, ctx in samples:
        if bad(v):
            if cur is None:
                cur = [t, t, v, ctx, 1]
            else:
                cur[1] = t
                cur[2] = min(cur[2], v)
                cur[4] += 1
        elif cur:
            eps.append(tuple(cur))
            cur = None
    if cur:
        eps.append(tuple(cur))
    return eps


def check_memory(perfs, mem, caps, a, since, alarms):
    spill_cap = caps["phycont"] + caps["cdram"] + caps["mpbss"] or 57344
    # newlib free
    samples = sorted([(t, int(m.group(8)), ctx) for t, m, ctx in perfs] +
                     [(t, int(m.group(4)), what) for t, what, m, _ in mem])
    for t0, t1, worst, ctx, n in episodes(samples, lambda v: v < a.nfree_mb * 1024):
        if t1 <= since:
            continue
        lvl = "WARN"
        alarms.append((lvl, t0, "nfree", f"MEM newlib free under {a.nfree_mb:g} MB from {ts(t0)} to {ts(t1)}: "
                       f"lowest {worst / 1024:.1f} MB ({n} samples, {ctx})", []))
    # spill tiers from [mem], total from [perf]
    for name, ui, ci in (("phy", 7, 8), ("cdram", 9, 10)):
        s2 = [(t, 100.0 * int(m.group(ui)) / max(1, int(m.group(ci))), m.group(1)) for t, _, m, _ in mem]
        for t0, t1, worst, ctx, n in episodes(s2, lambda v: v > a.spill_pct):
            if t1 <= since:
                continue
            mx = max(v for t, v, _ in s2 if t0 <= t <= t1)
            alarms.append(("WARN", t0, "spill", f"MEM spill {name} over {a.spill_pct:g} % from {ts(t0)} to {ts(t1)}: "
                           f"up to {mx:.0f} % ({ctx})", []))
    s3 = [(t, 100.0 * int(m.group(10)) / spill_cap, ctx) for t, m, ctx in perfs]
    for t0, t1, worst, ctx, n in episodes(s3, lambda v: v > a.spill_pct):
        if t1 <= since:
            continue
        mx = max(v for t, v, _ in s3 if t0 <= t <= t1)
        alarms.append(("WARN", t0, "spill", f"MEM spill total over {a.spill_pct:g} % of {spill_cap // 1024} MB "
                       f"from {ts(t0)} to {ts(t1)}: up to {mx:.0f} % ({ctx})", []))
    # vitaGL phy (vitaGL falls back to newlib, never to the spill)
    s4 = [(t, int(m.group(15)), ctx) for t, m, ctx in perfs]
    for t0, t1, worst, ctx, n in episodes(s4, lambda v: v < 1536):
        if t1 <= since:
            continue
        alarms.append(("WARN", t0, "vglphy", f"MEM vitaGL phy free under 1.5 MB from {ts(t0)} to {ts(t1)}: "
                       f"lowest {worst / 1024:.1f} MB ({ctx})", []))
    # on the map: is there room for the next big scene? (measured: castle_24 setup took ~65 MB,
    # the governor target is need + 12 MB; a big siege needs ~75-80 MB)
    maps = [(t, headroom_mem(m)) for t, what, m, _ in mem if what == "map"]
    low = [(t, h) for t, h in maps if h < a.map_head_mb * 1024]
    if low and low[-1][0] > since:
        t0 = low[0][0]
        t, h = maps[-1]
        alarms.append(("WARN", t0, "maphead", f"MEM headroom on the world map under {a.map_head_mb:g} MB since {ts(t0)} "
                       f"(now {h / 1024:.1f} MB, first map {maps[0][1] / 1024:.1f} MB): a big siege or town "
                       f"(castle_24 took ~65 MB) may not fit", []))
    # headroom: what an engine request can still get
    s5 = [(t, int(m.group(8)) + int(m.group(9)) + max(0, spill_cap - int(m.group(10))), ctx) for t, m, ctx in perfs]
    for t0, t1, worst, ctx, n in episodes(s5, lambda v: v < a.head_mb * 1024):
        if t1 <= since:
            continue
        mode_spill = any(m.group(12) == "spill" for t, m, _ in perfs if t0 <= t <= t1)
        lvl = "STOP" if (worst < 4096 or mode_spill) else "WARN"
        alarms.append((lvl, t0, "headroom", f"MEM headroom (newlib free + reserve + free spill) under {a.head_mb:g} MB "
                       f"from {ts(t0)} to {ts(t1)}: lowest {worst / 1024:.1f} MB"
                       f"{', allocator in spill mode' if mode_spill else ''} ({ctx})", []))


def slope(points):
    """least squares slope of [(t_ms, kb)] in MB per 10 min"""
    n = len(points)
    if n < 3:
        return None
    mt = sum(p[0] for p in points) / n
    mv = sum(p[1] for p in points) / n
    den = sum((p[0] - mt) ** 2 for p in points)
    if den == 0:
        return None
    k = sum((p[0] - mt) * (p[1] - mv) for p in points) / den     # KB per ms
    return k * 600000 / 1024


def check_trends(perfs, mem, fmodcur, tableau, caps, a, alarms, final_t):
    spill_cap = caps["phycont"] + caps["cdram"] + caps["mpbss"] or 57344
    if not mem and not perfs:
        return []
    span_ms = (perfs[-1][0] - perfs[0][0]) if perfs else 0
    lines = []
    # samples after the save is loaded: the boot is not a trend
    first_game = next((t for t, what, m, ctx in mem if what in ("map", "mission setup start")), None)
    if first_game is None:
        return [f"trend: no world map or mission yet ({span_ms / 60000:.0f} min of log)"]
    gm = [(t, what, m) for t, what, m, ctx in mem if t >= first_game]
    gp = [(t, m, ctx) for t, m, ctx in perfs if t >= first_game]
    span = (max(x[0] for x in gm + [(final_t,)]) - first_game) / 60000.0
    rows = []

    def row(name, pts, limit, sign=+1, note=""):
        """sign +1: growth is bad, -1: a fall is bad"""
        if len(pts) < 3:
            return
        k = slope(pts)
        first, last = pts[0][1] / 1024, pts[-1][1] / 1024
        lo, hi = min(p[1] for p in pts) / 1024, max(p[1] for p in pts) / 1024
        bad = k is not None and span >= a.trend_min and sign * k > limit
        rate = f"{k:+.2f} MB/10 min" if k is not None and span >= a.trend_min else "rate after 5 min"
        rows.append((bad, f"  {name:26} {first:7.1f} -> {last:7.1f} MB (min {lo:.1f} max {hi:.1f}), "
                          f"{rate}{note}" + ("   <-- over " + f"{limit:g}" if bad else "")))
        if bad:
            alarms.append(("WARN", final_t, "trend", f"TREND {name} {'grows' if sign > 0 else 'falls'} "
                           f"{abs(k):.2f} MB/10 min over {span:.0f} min ({first:.1f} -> {last:.1f} MB)", []))

    row("fmod (cdram, [mem])", [(t, int(m.group(11))) for t, w, m in gm], a.fmod_rate)
    fm = [(t, v) for t, v in fmodcur if t >= first_game]
    row("fmod cur ([spill])", fm, a.fmod_rate)
    row("cold tier", [(t, int(m.group(12))) for t, w, m in gm], 0.5)
    row("lazy reloaded total", [(t, int(m.group(18))) for t, w, m in gm], a.lazy_rate)
    tb = [(t, kb) for t, kb in tableau if t >= first_game]
    if tb:
        tb = [(first_game, tb[0][1] if tb[0][0] == first_game else 0)] + tb
    row("tableau RTs created", tb, a.tableau_rate)
    mapm = [(t, m) for t, w, m in gm if w == "map"]
    row("newlib used on the map", [(t, int(m.group(2))) for t, m in mapm], a.heap_rate)
    row("vitaGL free (ram+vram+phy)", [(t, int(m.group(13)) + int(m.group(14)) + int(m.group(15))) for t, m, c in gp],
        a.vgl_rate, sign=-1)
    row("headroom on the map", [(t, headroom_mem(m)) for t, m in mapm], a.head_rate, sign=-1,
        note="  (newlib free + reserve + free spill)")
    rsv = [(t, int(m.group(5))) for t, w, m in gm]
    if rsv and rsv[-1][1] < rsv[0][1]:
        rows.append((False, f"  reserve                    {rsv[0][1] / 1024:7.1f} -> {rsv[-1][1] / 1024:7.1f} MB "
                            f"(chunks given to vitaGL are not re-armed)"))
    lines.append(f"trend over {span:.0f} min after the save/battle was loaded"
                 + ("" if span >= a.trend_min else f" (under {a.trend_min:g} min: no trend alarm)") + ":")
    lines += [r for _, r in rows]
    return lines


def check_markers(marks, mem, perfs, since, a, final, core, alarms, sess, ends_clean, tail):
    by = {}
    for t, k, s in marks:
        by.setdefault(k, []).append((t, s))

    def new(k):
        return [(t, s) for t, s in by.get(k, []) if t > since]

    for t, s in new("oom")[:3]:
        alarms.append(("STOP", t, "oom", f"OOM {ts(t)}: {short(s)}", []))
    sf = new("spillfull")
    if sf:
        alarms.append(("STOP", sf[0][0], "spill", f"SPILL FULL {ts(sf[0][0])}: {len(sf)} lines, last {short(sf[-1][1], 110)}", []))
    for t, s in new("modespill")[:3]:
        alarms.append(("WARN", t, "spill", f"SPILL MODE {ts(t)}: {short(s, 150)}", []))
    fb = new("fallback")
    if fb:
        alarms.append(("WARN", fb[0][0], "spill", f"LARGE FALLBACK to spill x{len(fb)} (newlib too fragmented for the "
                       f"request), first {ts(fb[0][0])}: {short(fb[0][1], 120)}", []))
    # vgl oom counter / EMERGENCY from [mem]
    prev = None
    for t, what, m, ctx in mem:
        v, em = int(m.group(19)), int(m.group(13))
        if prev is not None and v > prev and t > since:
            alarms.append(("STOP", t, "vgloom", f"VGL OOM {ts(t)}: vitaGL could not allocate ({prev} -> {v}), "
                           f"buffers are drawn empty ({what})", []))
        if em and t > since:
            alarms.append(("STOP", t, "oom", f"EMERGENCY tier used {ts(t)}: {em} KB ({what})", []))
            break
        prev = v
    # GL errors: GL_INVALID_OPERATION at framebuffers.c:391 is seen ~12 times per battle in healthy runs
    errs = {}
    for t, s in new("glerr"):
        m = R_GLERR.search(s)
        key = m.group(3) + " in " + m.group(2) if m else s
        errs.setdefault(key, []).append(t)
    for key, tl in errs.items():
        burst = max(sum(1 for x in tl if t <= x < t + 2000) for t in tl)
        low = [t for t in tl if any(abs(pt - t) < 10500 and (int(pm.group(13)) + int(pm.group(14)) + int(pm.group(15)) < 1024
                                                              or pm.group(12) == "spill") for pt, pm, _ in perfs)]
        if "OUT_OF_MEMORY" in key:
            lvl = "STOP"
        elif low or burst >= 10 or len(tl) > a.glerr_max:
            lvl = "WARN"
        else:
            lvl = "INFO"
        why = []
        if low:
            why.append(f"{len(low)} while vitaGL had < 1 MB free or the allocator was in spill mode")
        if burst >= 10:
            why.append(f"burst of {burst} in 2 s")
        alarms.append((lvl, tl[0], "glerr", f"GL ERROR {key}: {len(tl)} times, {ts(tl[0])} .. {ts(tl[-1])}"
                       + (f" ({'; '.join(why)})" if why else " (about 12 per battle is the known background)"), []))
    circ = new("circ")
    if circ:
        alarms.append(("INFO", circ[0][0], "circ", f"vitaGL circular pool overrun x{len(circ)}, first {ts(circ[0][0])}", []))
    # stalls
    stalls = new("stall")
    oks = by.get("stallok", [])
    for t, s in stalls:
        recovered = next((ot for ot, _ in oks if ot > t), None)
        if recovered:
            alarms.append(("WARN", t, "stall", f"STALL {ts(t)}: {short(s, 110)}; frames moving again at {ts(recovered)}", []))
        else:
            alarms.append(("STOP", t, "stall", f"STALL {ts(t)} and no recovery after it: {short(s, 120)}", []))
    for k, lvl, label in (("stallcore", "INFO", "stallcore armed"), ("pthr", "STOP", "PTHREAD TABLE FULL"),
                          ("lazyfail", "WARN", "LAZY MESH"), ("savefail", "WARN", "SAVE BACKUP")):
        for t, s in new(k)[:2]:
            alarms.append((lvl, t, k, f"{label} {ts(t)}: {short(s, 130)}", []))
    # battery / temperature (device care)
    pw = new("pwr")
    if pw:
        t, s = pw[-1]
        m = R_PWR.search(s)
        if m:
            temp, pct, chg = float(m.group(1)), int(m.group(2)), m.group(3)
            if temp >= a.temp_c:
                alarms.append(("STOP", t, "pwr", f"BATTERY {temp:.1f} C at {ts(t)} (limit {a.temp_c:g} C): let the Vita cool", []))
            if pct <= 15 and chg == "not charging" and "charger plugged" not in s:
                alarms.append(("STOP", t, "pwr", f"BATTERY {pct} % and not charging at {ts(t)}", []))
    # how the log ends
    last_t = sess[-1][0] if sess else 0
    quit_seen = bool(by.get("quit"))
    if core:
        alarms.append(("STOP", last_t, "crash", f"CRASH: a new psp2core dump exists; log ends at {ts(last_t)}: "
                       f"{short(sess[-1][1], 120)}", []))
    if final and not quit_seen and not core:
        alarms.append(("STOP", last_t, "crash", f"LOG ENDS without a quit request at {ts(last_t)} (crash or power off?): "
                       f"{short(sess[-1][1], 120)}", []))
    if final or core:
        starts = [t for t, w, m, c in mem if w == "mission setup start"]
        dones = [t for t, w, m, c in mem if w.startswith("mission setup done")]
        if starts and (not dones or dones[-1] < starts[-1]):
            alarms.append(("STOP", starts[-1], "crash", f"LOG ENDS INSIDE A MISSION SETUP started at {ts(starts[-1])}", []))
        if not ends_clean and tail.strip():
            alarms.append(("INFO", last_t, "crash", f"last line is cut: {short(tail, 100)}", []))


def summary_now(perfs, mem):
    if not perfs:
        return "now: no [perf] line yet"
    t, m, ctx = perfs[-1]
    return (f"now ({ts(t)}, {ctx}): fps {m.group(1)}, newlib free {int(m.group(8)) / 1024:.1f} MB, rsv "
            f"{int(m.group(9)) / 1024:.0f} MB, spill {int(m.group(10)) / 1024:.1f} MB, mode {m.group(12)}, "
            f"vgl ram/vram/phy {int(m.group(13)) / 1024:.1f}/{int(m.group(14)) / 1024:.1f}/{int(m.group(15)) / 1024:.1f} MB")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("log")
    ap.add_argument("--state", help="JSON file: remembers the last time seen, only newer hitches/events are reported")
    ap.add_argument("--since", type=float, default=None, help="only hitches/events after this many seconds")
    ap.add_argument("--final", action="store_true", help="the game has exited: check how the log ends")
    ap.add_argument("--core", action="store_true", help="a new psp2core dump was found (crash)")
    ap.add_argument("--hitch-ms", type=int, default=250)
    ap.add_argument("--load-ms", type=int, default=8000, help="mission load longer than this = WARN")
    ap.add_argument("--nfree-mb", type=float, default=12)
    ap.add_argument("--spill-pct", type=float, default=90)
    ap.add_argument("--head-mb", type=float, default=8, help="headroom alarm; STOP under 4 MB or in spill mode")
    ap.add_argument("--map-head-mb", type=float, default=80, help="headroom on the world map below this = WARN")
    ap.add_argument("--trend-min", type=float, default=5, help="minimum minutes of game time for a trend alarm")
    ap.add_argument("--fmod-rate", type=float, default=1.0, help="MB/10 min")
    ap.add_argument("--lazy-rate", type=float, default=2.0, help="MB/10 min")
    ap.add_argument("--tableau-rate", type=float, default=2.0, help="MB/10 min")
    ap.add_argument("--heap-rate", type=float, default=2.0, help="MB/10 min, newlib used on the map")
    ap.add_argument("--vgl-rate", type=float, default=2.0, help="MB/10 min, vitaGL free falling")
    ap.add_argument("--head-rate", type=float, default=3.0, help="MB/10 min, headroom falling")
    ap.add_argument("--glerr-max", type=int, default=40, help="GL errors per log before WARN")
    ap.add_argument("--temp-c", type=float, default=45.0)
    ap.add_argument("--all", action="store_true", help="also print INFO alarms")
    ap.add_argument("--brief", action="store_true", help="one line per alarm, no evidence lines")
    a = ap.parse_args()

    if not os.path.exists(a.log) or os.path.getsize(a.log) == 0:
        print(f"result: NOLOG ({a.log} missing or empty)")
        return 3
    sessions, ends_clean, tail = read_sessions(a.log)
    if not sessions:
        print(f"result: NOLOG ({a.log} has no timestamped log lines)")
        return 3
    sess = sessions[-1]
    state = {}
    if a.state and os.path.exists(a.state):
        try:
            state = json.load(open(a.state))
        except (OSError, ValueError):
            state = {}
    build = next((s for t, s, _ in sess if s.startswith("[build]")), "[build] ?")
    since = 0
    if a.since is not None:
        since = int(a.since * 1000)
    elif state.get("build") == build and state.get("first") == sess[0][1]:
        since = state.get("last_t", 0)

    wins, tailwin, mem, perfs, fmodcur, tableau, caps, marks = parse(sess)
    alarms = []
    first_game = next((t for t, what, m, ctx in mem if what in ("map", "mission setup start")), None)
    check_hitches(wins, since, a.hitch_ms, a.load_ms, first_game, alarms)
    check_memory(perfs, mem, caps, a, since, alarms)
    final_t = sess[-1][0]
    trend = check_trends(perfs, mem, fmodcur, tableau, caps, a, alarms, final_t)
    check_markers(marks, mem, perfs, since, a, a.final, a.core, alarms, sess, ends_clean, tail)

    print(f"log {a.log}: {short(build, 60)}, {len(sessions)} run(s) in the file, last run {ts(sess[-1][0])}, "
          f"{len(perfs)} [perf] windows" + (f", new since {ts(since)}" if since else ""))
    print(summary_now(perfs, mem))
    shown = [x for x in alarms if a.all or x[0] != "INFO"]
    shown.sort(key=lambda x: (-LEVELS[x[0]], x[1]))
    hc = {}
    for x in alarms:
        if x[2] == "hitch" and len(x) > 5:
            hc[x[5]] = hc.get(x[5], 0) + 1
    if hc:
        print("hitches by class: " + ", ".join(f"{k} {v}" for k, v in sorted(hc.items(), key=lambda kv: -kv[1])))
    for x in shown:
        lvl, t, kind, head, body = x[:5]
        print(f"{lvl:4} {head}")
        if not a.brief:
            for b in body:
                print(f"       {b}")
    for line in trend:
        print(line)
    worst = max((LEVELS[x[0]] for x in alarms), default=0)
    n = {k: sum(1 for x in alarms if x[0] == k) for k in LEVELS}
    hitches = sum(1 for x in alarms if x[2] == "hitch" and x[0] == "WARN")
    print(f"result: {['OK', 'WARN', 'STOP'][worst]} ({n['STOP']} stop, {n['WARN']} warn of which {hitches} hitches, "
          f"{n['INFO']} info)")
    if a.state:
        with open(a.state, "w") as f:
            json.dump({"build": build, "first": sess[0][1], "last_t": final_t}, f)
    return worst


if __name__ == "__main__":
    sys.exit(main())
