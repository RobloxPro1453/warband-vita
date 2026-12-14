#!/usr/bin/env python3
# Decode Native simple_triggers.txt / scripts.txt with a rough static cost estimate.
import sys, re, os
D = sys.argv[1]

def toks(path):
    return open(os.path.join(D, path), encoding='latin-1').read().split('\n')

# names
gvars = [l.strip() for l in toks('variables.txt') if l.strip()]
scr_lines = toks('scripts.txt')
nscr = int(scr_lines[1])
scripts = []
for i in range(nscr):
    name = scr_lines[2 + 2 * i].split()[0]
    ops = list(map(int, scr_lines[3 + 2 * i].split()))
    scripts.append((name, ops))
parties = {}
for l in toks('parties.txt'):
    m = re.match(r'\s*1 (\d+) \d+ (p_\S+)', l)
    if m:
        parties[int(m.group(1))] = m.group(2)
troops = [l.split()[0] for l in toks('troops.txt') if l.startswith('trp_')]
facs = [l.split()[1] if l.split()[0].isdigit() else l.split()[0] for l in toks('factions.txt') if 'fac_' in l]
facs = [re.search(r'fac_\S+', l).group(0) for l in toks('factions.txt') if re.search(r'fac_\S+', l)]

OPN = {
 1:'call_script',3:'try_end',4:'try_begin',5:'else_try',6:'try_for_range',7:'try_for_range_backwards',
 11:'try_for_parties',12:'try_for_agents',16:'try_for_prop_instances',17:'try_for_players',
 21:'store_script_param_1',22:'store_script_param_2',23:'store_script_param',
 30:'ge',31:'eq',32:'gt',33:'is_between',36:'entering_town',37:'map_free',
 130:'party_is_in_town',131:'party_is_in_any_town',132:'party_is_active',
 500:'troop_set_slot',501:'party_set_slot',502:'faction_set_slot',503:'scene_set_slot',
 520:'troop_get_slot',521:'party_get_slot',522:'faction_get_slot',523:'scene_get_slot',
 540:'troop_slot_eq',541:'party_slot_eq',542:'faction_slot_eq',
 560:'troop_slot_ge',561:'party_slot_ge',562:'faction_slot_ge',
 1230:'disable_party?',1231:'enable_party?',1232:'remove_party?',
 2105:'val_add',2106:'val_sub',2107:'val_mul',2108:'val_div',2109:'val_mod',2110:'val_min',2111:'val_max',
 2112:'val_clamp',2113:'val_abs',2119:'store_mod',2120:'store_add',2121:'store_sub',2122:'store_mul',
 2123:'store_div',2133:'assign',2135:'store_random',2136:'store_random_in_range',
 2190:'store_relation',2204:'store_faction_of_party',2270:'store_current_hours',2272:'store_current_day',
 2281:'store_distance_to_party_from_party',
}
TAG = {1:'reg',2:'$',3:'s',4:'itm',5:'trp',6:'fac',7:'qst',8:'pt',9:'p',10:'scn',11:'mt',12:'mnu',13:'script',
       15:'spr',17:'l',22:'qs'}

def pstr(v):
    t = v >> 56; x = v & ((1 << 56) - 1)
    if t == 0: return str(v)
    if t == 2: return '$' + (gvars[x] if x < len(gvars) else str(x))
    if t == 9: return parties.get(x, 'p%d' % x)
    if t == 5: return troops[x] if x < len(troops) else 'trp%d' % x
    if t == 6: return facs[x] if x < len(facs) else 'fac%d' % x
    if t == 13: return 'script_' + scripts[x][0]
    if t == 17: return ':l%d' % x
    if t == 1: return 'reg%d' % x
    return '%s%d' % (TAG.get(t, 't%d' % t), x)

def parse(ops):
    n = ops[0]; i = 1; out = []
    for _ in range(n):
        op = ops[i]; k = ops[i + 1]; ps = ops[i + 2:i + 2 + k]; i += 2 + k
        out.append((op, ps))
    return out

def opname(op):
    b = op & 0x0fffffff
    s = OPN.get(b, 'op%d' % b)
    if op & 0x80000000: s = 'neg|' + s
    if op & 0x40000000: s = 'or|' + s
    return s

def fmt(ops, ind=0):
    lines = []; d = ind
    for op, ps in parse(ops) if isinstance(ops[0], int) and not isinstance(ops, tuple) else ops:
        b = op & 0x0fffffff
        if b == 3: d -= 1
        if b == 5: d -= 1
        lines.append('  ' * d + opname(op) + ' ' + ', '.join(pstr(p) for p in ps))
        if b in (4, 5, 6, 7, 11, 12, 16, 17): d += 1
    return lines

# rough loop trip estimate: constant ranges exact, parties = 620, agents 0 on map, unknown 20
NPARTY = 620
def trips(op, ps):
    b = op & 0x0fffffff
    if b in (6, 7):
        lo, hi = (ps[1], ps[2]) if len(ps) >= 3 else (0, ps[1])
        def val(v):
            t = v >> 56; x = v & ((1 << 56) - 1)
            if t == 0: return v
            if t in (9, 5, 6, 8, 7, 4, 10): return x
            return None
        a, c = val(lo), val(hi)
        if a is not None and c is not None: return max(0, c - a), '%d' % max(0, c - a)
        return 20, '?'
    if b == 11: return NPARTY, 'parties'
    if b == 12: return 0, 'agents'
    return 1, ''

memo = {}
def cost(ops_parsed, stack=()):
    """ops executed estimate (each op counts 1, loops multiply their body, call_script adds callee)"""
    total = 0.0; mult = [1.0]
    for op, ps in ops_parsed:
        b = op & 0x0fffffff
        if b in (6, 7, 11, 12, 16, 17):
            total += mult[-1]
            t, _ = trips(op, ps)
            mult.append(mult[-1] * t)
            continue
        if b == 4:
            mult.append(mult[-1]); total += mult[-1]; continue
        if b == 3:
            if len(mult) > 1: mult.pop()
            total += mult[-1]; continue
        total += mult[-1]
        if b == 1 and ps:
            s = ps[0] & ((1 << 56) - 1)
            if s < len(scripts) and s not in stack:
                total += mult[-1] * script_cost(s, stack + (s,))
    return total

def script_cost(s, stack=()):
    if s in memo: return memo[s]
    c = cost(parse(scripts[s][1]), stack)
    memo[s] = c
    return c

def calls(ops_parsed):
    r = []
    for op, ps in ops_parsed:
        if op & 0x0fffffff == 1 and ps:
            r.append(scripts[ps[0] & ((1 << 56) - 1)][0])
    return r

def loops(ops_parsed):
    r = []
    for op, ps in ops_parsed:
        b = op & 0x0fffffff
        if b in (6, 7, 11, 12):
            r.append(opname(op) + '(' + ','.join(pstr(p) for p in ps) + ')')
    return r

st = toks('simple_triggers.txt')
n = int(st[1])
trig = []
for i in range(n):
    parts = st[2 + i].split()
    iv = float(parts[0]); ops = list(map(int, parts[1:]))
    trig.append((iv, parse(ops)))

mode = sys.argv[2] if len(sys.argv) > 2 else 'list'
if mode == 'list':
    rows = []
    for i, (iv, ops) in enumerate(trig):
        c = cost(ops)
        rows.append((i, iv, len(ops), c, calls(ops), loops(ops)))
    for r in rows:
        print('#%d iv %g ops %d est %.0f calls %s loops %s' % (r[0], r[1], r[2], r[3], ','.join(r[4]), ' '.join(r[5])))
elif mode == 'show':
    i = int(sys.argv[3])
    print('\n'.join(fmt(trig[i][1])))
elif mode == 'script':
    name = sys.argv[3]
    for k, (nm, ops) in enumerate(scripts):
        if nm == name:
            print('script %d %s est %.0f' % (k, nm, script_cost(k, (k,))))
            print('\n'.join(fmt(parse(ops))))
elif mode == 'scost':
    rows = sorted(((script_cost(k, (k,)), nm) for k, (nm, _) in enumerate(scripts)), reverse=True)
    for c, nm in rows[:60]:
        print('%10.0f %s' % (c, nm))
