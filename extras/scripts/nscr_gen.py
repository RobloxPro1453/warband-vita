#!/usr/bin/env python3
# Compiles Native module scripts (scripts.txt) to C for source/nativescr.c.
#   python3 -I nscr_gen.py <Modules/Native> > source/nativescr_gen.h
# Each script becomes "static int g_<key>(NC *c, int np, const int64_t *p)" with the engine's semantics
# (Statement_block::run_aux / Operation::run, see nativescr.c): try/else_try/try_end, try_for_range
# (_backwards), try_for_parties, this_or_next chains, neg, call_script, failure targets. Hot ops are
# native, the rest run in the engine through run_op on the same op with the C locals (X/xcond).
# Also emits the op hash of each script (FNV-1a as nativescr.c's blk_hash) and, per script, the string
# registers it (or its native callees) can write, whether it uses the engine RNG, and the locals that can
# be read before any assignment (runtime-checked: the engine would read stack garbage there).
import sys, os

D = sys.argv[1]
SCRIPTS = [
    ('npc_decision_checklist_evaluate_enemy_center_for_attack', 'eval'),
    ('calculate_center_assailability_score', 'assail'),
    ('find_total_prosperity_score', 'prosp'),
    ('party_calculate_strength', 'strength'),
    ('party_count_fit_for_battle', 'fit'),
    ('party_get_ideal_size', 'ideal'),
    ('npc_decision_checklist_party_ai', 'partyai'),
    ('find_center_to_defend', 'defend'),
    ('npc_decision_checklist_troop_follow_or_not', 'follow'),
    ('troop_get_relation_with_troop', 'trel'),
    ('troop_get_player_relation', 'prel'),
    ('diplomacy_faction_get_diplomatic_status_with_faction', 'dipl'),
    ('npc_decision_checklist_peace_or_war', 'pow'),
    # map time (device profile on the world map, time running)
    ('search_troop_prisoner_of_party', 'prison'),
    ('get_closest_center', 'closest'),
    ('get_troop_attached_party', 'attached'),
    ('get_information_about_troops_position', 'trooppos'),
    ('calculate_castle_prosperities_by_using_its_villages', 'castprosp'),
    ('count_parties_of_faction_and_party_type', 'countfp'),
    ('party_count_fit_regulars', 'fitreg'),
    ('faction_get_number_of_armies', 'armies'),
    ('faction_recalculate_strength', 'facstr'),
    ('game_get_skill_modifier_for_troop', 'skillmod'),
    # AI recalculation (#38 profile: 25 ms subtree, 5.5 ms self)
    ('find_center_to_attack_alt', 'fcatk'),
    ('init_ai_calculation', 'initai'),  # runs with the pcsb table (nativescr.c n_initai)
]
# Hand-written scripts (native callees for the call graph)
C40 = {'party_calculate_and_set_nearby_friend_enemy_follower_strengths': 'pcs', 'process_alarms': 'alarms',
       'lord_get_home_center': 'home', 'troop_get_family_relation_to_troop': 'family',
       'get_kingdom_lady_social_determinants': 'lady'}

lines = open(os.path.join(D, 'scripts.txt'), encoding='latin-1').read().split('\n')
n = int(lines[1])
names, bodies = [], []
for i in range(n):
    names.append(lines[2 + 2 * i].split()[0])
    v = [int(x) for x in lines[3 + 2 * i].split()]
    k, j, ops = v[0], 1, []
    for _ in range(k):
        c = v[j]; m = v[j + 1]
        ops.append((c, v[j + 2:j + 2 + m])); j += 2 + m
    bodies.append(ops)
sid_of = {nm: i for i, nm in enumerate(names)}
gvars = [l.strip() for l in open(os.path.join(D, 'variables.txt'), encoding='latin-1') if l.strip()]

def fnv(h, w):
    for b in range(4):
        h ^= (w >> (8 * b)) & 0xff
        h = (h * 0x01000193) & 0xffffffff
    return h

def blk_hash(ops):
    h = fnv(0x811c9dc5, len(ops))
    for c, ps in ops:
        h = fnv(h, c & 0xffffffff)
        h = fnv(h, len(ps))
        for p in ps[:16]:
            h = fnv(h, p & 0xffffffff)
            h = fnv(h, (p >> 32) & 0xffffffff)
    return h

class P:
    def __init__(self, v):
        v &= (1 << 64) - 1
        self.raw = v
        hi = v >> 32
        if hi & 0x80000000:
            self.kind, self.x = 'c', v - (1 << 64)
        else:
            t = (hi >> 24) & 127
            lo = v & 0xffffffff
            if t == 0: self.kind, self.x = 'c', v
            elif t == 1: self.kind, self.x = 'r', lo
            elif t == 2: self.kind, self.x = 'g', lo
            elif t == 17: self.kind, self.x = 'l', lo
            else: self.kind, self.x = 'c', v & 0x00ffffffffffffff
    def e(self):  # int64 value
        if self.kind == 'l': return 'L[%d]' % self.x
        if self.kind == 'r': return 'REG(%d)' % self.x
        if self.kind == 'g': return 'GLOB(%d)' % self.x
        return lit(self.x)
    def e32(self):  # low word as int32 (loop bounds, try_for_range start)
        if self.kind == 'c':
            lo = self.raw & 0xffffffff
            return '%d' % (lo - (1 << 32) if lo & 0x80000000 else lo)
        return '(int32_t)' + self.e()
    def set(self, val):
        if self.kind == 'l': return 'L[%d] = %s;' % (self.x, val)
        if self.kind == 'r': return 'REG_SET(%d, %s);' % (self.x, val)
        if self.kind == 'g': return 'GLOB_SET(%d, %s);' % (self.x, val)
        raise Exception('bad destination %x' % self.raw)

def lit(x):
    if x == -(1 << 63): return 'INT64_MIN'
    if -2147483648 <= x <= 2147483647: return '%d' % x if x >= 0 else '(%d)' % x
    return '%dLL' % x if x >= 0 else '(%dLL)' % x

COND_NATIVE = {30, 31, 32, 33, 132, 540, 541, 542, 560, 561, 562, 1507}
COND_X = {130, 131, 200, 546, 1508}
LOOPS = {6, 7, 11}
X_PURE_LOCAL = {424, 526, 1602, 1609, 1665, 1680, 2170, 2172, 710, 2290, 2291}
X_STR = {2319, 2320, 2322, 2330, 2335, 2341, 2342}
X_RNG = {2136}
X_POS = {1625}
X_PWORD = {1639}  # party float at +768 (party_set_..., undone as a word in verify mode)
X_NOUNDO = {1106, 1113}
NATIVE = {2133, 2105, 2106, 2107, 2108, 2110, 2111, 2112, 2119, 2120, 2121, 2122, 2123, 2270, 2204, 2173, 1506,
          2190, 2281, 520, 521, 522, 501, 502, 1650, 1652, 1653, 1654, 2171,
          1631, 1632, 1694, 2075}  # party_count_companions/prisoners_of_type, party_get_attached_to, set_trigger_result
# destination param index of value ops (written), and whether the destination is also read
DEST = {2133: 0, 2105: 0, 2106: 0, 2107: 0, 2108: 0, 2110: 0, 2111: 0, 2112: 0, 2119: 0, 2120: 0, 2121: 0, 2122: 0,
        2123: 0, 2270: 0, 2204: 0, 2173: 0, 1506: 0, 2190: 0, 2281: 0, 520: 0, 521: 0, 522: 0, 1650: 0, 1652: 0,
        1653: 0, 1654: 0, 2171: 0, 424: 0, 526: 0, 1602: 0, 1609: 0, 1665: 0, 1680: 0, 1694: 0, 2170: 0, 2172: 0,
        710: 0, 2136: 0, 21: 0, 22: 0, 23: 0, 1631: 0, 1632: 0, 1694: 0, 2290: 0, 2291: 0}
DEST_READ = {2105, 2106, 2107, 2108, 2110, 2111, 2112}

def is_cond(b):
    return b in COND_NATIVE or b in COND_X

def structure(ops):
    nops = len(ops)
    start, end = {}, {}
    st = []
    for k, (c, ps) in enumerate(ops):
        b = c & 0x0fffffff
        if b == 4 or b in LOOPS: st.append(k)
        elif b == 5:
            assert st, 'else_try outside try'
            start[k] = st[-1]
        elif b == 3:
            s = st.pop(); end[s] = k; start[k] = s
    assert not st
    for k, (c, ps) in enumerate(ops):
        if c & 0x0fffffff == 5: end[k] = end[start[k]]
    fail = {}
    for k in range(nops):
        d, t = 0, None
        for j in range(k + 1, nops):
            b = ops[j][0] & 0x0fffffff
            if b == 4 or b in LOOPS: d += 1
            elif b == 3:
                if d == 0: t = j; break
                d -= 1
            elif b == 5 and d == 0: t = j; break
        fail[k] = t
    return start, end, fail

def failgoto(ops, fail, k):
    t = fail[k]
    if t is None: return 'return 0;'
    if ops[t][0] & 0x0fffffff == 5: return 'goto o_%d;' % (t + 1)
    return 'goto o_%d;' % t

def reads_writes(c, ps):
    b = c & 0x0fffffff
    P_ = [P(v) for v in ps]
    rd, wr = set(), set()
    if b in (21, 22, 23):
        wr.add(P_[0].x) if P_[0].kind == 'l' else None
        return rd, wr
    if b == 1:
        for q in P_:
            if q.kind == 'l': rd.add(q.x)
        return rd, wr
    if b in LOOPS:
        if P_[0].kind == 'l': wr.add(P_[0].x)
        for q in P_[1:]:
            if q.kind == 'l': rd.add(q.x)
        return rd, wr
    for i, q in enumerate(P_):
        if q.kind != 'l': continue
        if b in DEST and i == DEST[b]:
            wr.add(q.x)
            if b in DEST_READ: rd.add(q.x)
        else:
            rd.add(q.x)
    return rd, wr

def uninit(ops):
    """locals possibly read before assignment: [(op, local)]"""
    nops = len(ops)
    start, end, fail = structure(ops)
    succ = {k: [] for k in range(nops)}
    k = 0
    chains = {}
    while k < nops:
        c = ops[k][0]
        if c & 0x40000000 and is_cond(c & 0x0fffffff):
            m = k
            while ops[m][0] & 0x40000000: m += 1
            for j in range(k, m): chains[j] = m
            k = m + 1
        else:
            k += 1
    for k, (c, ps) in enumerate(ops):
        b = c & 0x0fffffff
        nx = k + 1
        if b == 5:
            succ[k] = [end[k] + 1]
        elif b == 3:
            s = start[k]
            if ops[s][0] & 0x0fffffff in LOOPS: succ[k] = [s + 1, k + 1]
            else: succ[k] = [k + 1]
        elif b in LOOPS:
            succ[k] = [k + 1, end[k] + 1]
        elif b == 1 or is_cond(b):
            f = fail[k]
            ft = nops if f is None else (f + 1 if ops[f][0] & 0x0fffffff == 5 else f)
            succ[k] = [nx, ft]
            if k in chains: succ[k].append(chains[k] + 1)
        else:
            succ[k] = [nx]
    ALL = frozenset(range(256))
    IN = {k: ALL for k in range(nops + 1)}
    IN[0] = frozenset()
    changed = True
    while changed:
        changed = False
        for k in range(nops):
            rd, wr = reads_writes(*ops[k])
            out = IN[k] | wr
            for s in succ[k]:
                nv = IN[s] & out
                if nv != IN[s]:
                    IN[s] = nv; changed = True
    res = []
    for k in range(nops):
        rd, wr = reads_writes(*ops[k])
        for l in sorted(rd):
            if l not in IN[k]: res.append((k, l))
    return res

def name_of(c, ps):
    return '%s%s%d %s' % ('neg|' if c & 0x80000000 else '', 'or|' if c & 0x40000000 else '', c & 0x0fffffff,
                          ', '.join(P(v).e() for v in ps))

def gen(key, sid):
    ops = bodies[sid]
    nops = len(ops)
    start, end, fail = structure(ops)
    targets = set()
    for k in range(nops):
        t = fail[k]
        if t is not None:
            targets.add(t + 1 if ops[t][0] & 0x0fffffff == 5 else t)
        b = ops[k][0] & 0x0fffffff
        if b == 5: targets.add(end[k] + 1)
        if b in LOOPS: targets.add(end[k] + 1); targets.add(k + 1)
    un = uninit(ops)
    risky = sorted(set(l for _, l in un))
    assert len(risky) <= 32, risky
    rbit = {l: 1 << i for i, l in enumerate(risky)}
    unread = set(un)
    sregs, rng, need = set(), False, 0
    posm, cheat, nloc = set(), False, 0
    calls = []
    out = []
    w = out.append
    w('/* %s (Native #%d, %d ops, hash %08X) */' % (names[sid], sid, nops, blk_hash(ops)))
    w('static int g_%s(NC *c, int np, const int64_t *p) {' % key)
    w('    int64_t *L = c->L, v_;')
    w('    uint32_t asg_ = 0;')
    w('    int t_;')
    loops = [k for k in range(nops) if ops[k][0] & 0x0fffffff in LOOPS]
    if loops: w('    int32_t ' + ', '.join('n%d' % k for k in loops) + ';')
    w('    (void)np; (void)p; (void)v_; (void)asg_; (void)t_;')

    def asg(l):
        return ' asg_ |= %du;' % rbit[l] if l in rbit else ''

    def setd(q, val):
        s = q.set(val)
        if q.kind == 'l' and q.x in rbit: s = '{ ' + s + asg(q.x) + ' }'
        return s

    def chk_reads(k):
        r = []
        for (kk, l) in un:
            if kk == k: r.append('if (!(asg_ & %du)) { UNINIT(c, %d); CK; }' % (rbit[l], k))
        return r

    def cexpr(k):
        """truth of a condition op (neg applied), may call helpers"""
        c, ps = ops[k]
        b = c & 0x0fffffff
        neg = bool(c & 0x80000000)
        Q = [P(v) for v in ps]
        if b in COND_X:
            return 'xcond(c, %d)' % k  # neg applied by the engine
        if b == 30: e = '(%s >= %s)' % (Q[0].e(), Q[1].e())
        elif b == 31: e = '(%s == %s)' % (Q[0].e(), Q[1].e())
        elif b == 32: e = '(%s > %s)' % (Q[0].e(), Q[1].e())
        elif b == 33: e = 'betw(%s, %s, %s)' % (Q[0].e(), Q[1].e(), Q[2].e())
        elif b == 132: e = 'pactive(c->g, %s)' % Q[0].e()
        elif b == 540: e = 'G_tslot_eq(c, %d, %s, %s, %s)' % (k, Q[0].e(), Q[1].e(), Q[2].e())
        elif b == 541: e = 'G_pslot_eq(c, %d, %s, %s, %s)' % (k, Q[0].e(), Q[1].e(), Q[2].e())
        elif b == 542: e = 'G_fslot_eq(c, %d, %s, %s, %s)' % (k, Q[0].e(), Q[1].e(), Q[2].e())
        elif b == 560: e = 'G_tslot_ge(c, %d, %s, %s, %s)' % (k, Q[0].e(), Q[1].e(), Q[2].e())
        elif b == 561: e = 'G_pslot_ge(c, %d, %s, %s, %s)' % (k, Q[0].e(), Q[1].e(), Q[2].e())
        elif b == 562: e = 'G_fslot_ge(c, %d, %s, %s, %s)' % (k, Q[0].e(), Q[1].e(), Q[2].e())
        elif b == 1507: e = 'G_thero(c, %d, %s)' % (k, Q[0].e())
        else: raise Exception('cond %d' % b)
        return '!' + e if neg else e

    k = 0
    while k < nops:
        c, ps = ops[k]
        b = c & 0x0fffffff
        Q = [P(v) for v in ps]
        for q in Q:
            if q.kind == 'g' and q.x == gvars.index('cheat_mode'): cheat = True
            if q.kind == 'l': nloc = max(nloc, q.x + 1)
            if q.kind == 'r': assert q.x < 128
        if k in targets: w('o_%d:' % k)
        w('    /* %d: %s */' % (k, name_of(c, ps)))
        for s in chk_reads(k): w('    ' + s)
        fg = failgoto(ops, fail, k)
        if b == 4:
            pass
        elif b == 5:
            w('    goto o_%d;' % (end[k] + 1))
        elif b == 3:
            s = start[k]
            sb = ops[s][0] & 0x0fffffff
            if sb == 6 or sb == 7:
                bound = P(ops[s][1][2] if sb == 6 else ops[s][1][1])
                op_ = '++' if sb == 6 else '--'
                cmpv = '<' if sb == 6 else '>='
                w('    n%d%s;' % (s, op_))
                w('    if (n%d %s %s) { %s goto o_%d; }' % (s, cmpv, bound.e32(), setd(P(ops[s][1][0]), '(int64_t)n%d' % s), s + 1))
            elif sb == 11:
                w('    n%d = pnext(c->g, n%d);' % (s, s))
                w('    if (n%d < ld32(c->g + G_PIDN)) { %s goto o_%d; }' % (s, setd(P(ops[s][1][0]), '(int64_t)n%d' % s), s + 1))
        elif b in (6, 7):
            assert len(Q) == 3, 'loop params'
            if b == 6:
                w('    n%d = %s;' % (k, Q[1].e32()))
                w('    %s' % setd(Q[0], '(int64_t)n%d' % k))
                w('    if (!(n%d < %s)) goto o_%d;' % (k, Q[2].e32(), end[k] + 1))
            else:
                w('    n%d = %s - 1;' % (k, Q[2].e32()))
                w('    %s' % setd(Q[0], '(int64_t)n%d' % k))
                w('    if (!(n%d >= %s)) goto o_%d;' % (k, Q[1].e32(), end[k] + 1))
        elif b == 11:
            w('    n%d = pfirst_from(c->g, 0);' % k)
            w('    %s' % setd(Q[0], '(int64_t)n%d' % k))
            w('    if (!(n%d < ld32(c->g + G_PIDN))) goto o_%d;' % (k, end[k] + 1))
        elif b in (21, 22, 23):
            idx = 1 if b == 21 else 2 if b == 22 else None
            if b == 23:
                assert Q[1].kind == 'c'
                idx = Q[1].x
            need = max(need, idx)
            w('    %s' % setd(Q[0], 'p[%d]' % (idx - 1)))
        elif b == 1:
            assert Q[0].kind == 'c'
            callee = names[Q[0].x]
            calls.append(callee)
            w('    t_ = nscall(c, %d); /* %s */' % (k, callee))
            w('    CK;')
            w('    if (!t_) %s' % fg)
        elif is_cond(b):
            if c & 0x40000000:
                m = k
                while ops[m][0] & 0x40000000:
                    assert is_cond(ops[m][0] & 0x0fffffff), 'or-chain of a non-condition op %d' % m
                    m += 1
                assert is_cond(ops[m][0] & 0x0fffffff), 'or-chain ends with a non-condition op %d' % m
                for j in range(k + 1, m + 1):
                    w('    /* %d: %s */' % (j, name_of(*ops[j])))
                    for s in chk_reads(j): w('    ' + s)
                    assert j not in targets
                w('    t_ = %s;' % ' || '.join(cexpr(j) for j in range(k, m + 1)))
                w('    CK;')
                w('    if (!t_) %s' % failgoto(ops, fail, m))
                k = m + 1
                continue
            ex = cexpr(k)
            if ex.startswith('(') or ex.startswith('!(') or ex.startswith('betw') or ex.startswith('!betw') or 'pactive' in ex:
                w('    if (!%s) %s' % (ex if ex.startswith('(') else '(' + ex + ')', fg))
            else:
                w('    t_ = %s;' % ex)
                w('    CK;')
                w('    if (!t_) %s' % fg)
        elif b in NATIVE:
            d = Q[0] if b not in (501, 502, 2075) else None
            if b == 2133: w('    %s' % setd(d, Q[1].e()))
            elif b == 2105: w('    %s' % setd(d, 'ADD64(%s, %s)' % (d.e(), Q[1].e())))
            elif b == 2106: w('    %s' % setd(d, 'SUB64(%s, %s)' % (d.e(), Q[1].e())))
            elif b == 2107: w('    %s' % setd(d, 'MUL64(%s, %s)' % (d.e(), Q[1].e())))
            elif b == 2108:
                w('    if (G_div(c, %d, %s, %s, &v_)) %s' % (k, d.e(), Q[1].e(), setd(d, 'v_')))
                w('    CK;')
            elif b == 2110: w('    %s' % setd(d, 'MIN32(%s, %s)' % (d.e(), Q[1].e())))
            elif b == 2111: w('    %s' % setd(d, 'MAX32(%s, %s)' % (d.e(), Q[1].e())))
            elif b == 2112: w('    %s' % setd(d, 'CLAMP32(%s, %s, %s)' % (d.e(), Q[1].e(), Q[2].e())))
            elif b == 2119:
                w('    if (G_mod(c, %d, %s, %s, &v_)) %s' % (k, Q[1].e(), Q[2].e(), setd(d, 'v_')))
                w('    CK;')
            elif b == 2120: w('    %s' % setd(d, 'ADD64(%s, %s)' % (Q[1].e(), Q[2].e())))
            elif b == 2121: w('    %s' % setd(d, 'SUB64(%s, %s)' % (Q[1].e(), Q[2].e())))
            elif b == 2122: w('    %s' % setd(d, 'MUL64(%s, %s)' % (Q[1].e(), Q[2].e())))
            elif b == 2123:
                w('    if (G_div(c, %d, %s, %s, &v_)) %s' % (k, Q[1].e(), Q[2].e(), setd(d, 'v_')))
                w('    CK;')
            elif b == 2270: w('    %s' % setd(d, '(int64_t)ld32(c->g + G_HOURS)'))
            elif b == 2075:  # set_trigger_result (basic_game + 0x770, int64)
                w('    TRES_SET(%s);' % Q[0].e())
                w('    CK;')
            elif b in (1631, 1632):  # party_count_companions_of_type / party_count_prisoners_of_type
                w('    if (G_count(c, %d, %s, %s, %d, &v_)) %s' % (k, Q[1].e(), Q[2].e(), 1 if b == 1632 else 0, setd(d, 'v_')))
                w('    CK;')
            elif b in (501, 502):
                fn = 'G_pset' if b == 501 else 'G_fset'
                w('    %s(c, %d, %s, %s, %s);' % (fn, k, Q[0].e(), Q[1].e(), Q[2].e()))
                w('    CK;')
            else:
                fn = {2204: 'G_pfac', 2173: 'G_tfac', 1506: 'G_ttype', 2190: 'G_rel', 2281: 'G_dist', 520: 'G_tget',
                      521: 'G_pget', 522: 'G_fget', 1650: 'G_ncomp', 1652: 'G_stroop', 1653: 'G_ssize',
                      1654: 'G_swound', 2171: 'G_level', 1694: 'G_attached'}[b]
                args = ', '.join(q.e() for q in Q[1:])
                w('    if (%s(c, %d, %s, &v_)) %s' % (fn, k, args, setd(d, 'v_')))
                w('    CK;')
        elif b in X_PURE_LOCAL:
            assert Q[0].kind == 'l', 'X op with a non-local destination at %d' % k
            w('    X(c, %d);%s' % (k, asg(Q[0].x)))
            w('    CK;')
        elif b in X_STR:
            assert Q[0].kind == 'c' and Q[0].x < 64
            sregs.add(Q[0].x)
            w('    X(c, %d); /* s%d (copied before the first write) */' % (k, Q[0].x))
            w('    CK;')
        elif b in X_RNG:
            assert Q[0].kind == 'l'
            rng = True
            w('    X(c, %d); /* engine RNG (seed copied before the first use) */%s' % (k, asg(Q[0].x)))
            w('    CK;')
        elif b in X_POS:
            assert Q[0].kind == 'c' and Q[0].x < 8
            posm.add(Q[0].x)
            w('    X(c, %d); /* position register %d (copied before the first write) */' % (k, Q[0].x))
            w('    CK;')
        elif b in X_PWORD:
            w('    X(c, %d); /* party float +768 (logged before the write) */' % k)
            w('    CK;')
        elif b in X_NOUNDO:
            w('    XI(c, %d); /* not undoable: verify mode stops here */' % k)
            w('    CK;')
        else:
            raise Exception('%s op %d: opcode %d not handled' % (key, k, b))
        k += 1
    w('o_%d:' % nops)
    w('    return 1;')
    w('}')
    import re
    used = set(re.findall(r'goto (o_\d+);', '\n'.join(out)))
    out = [l for l in out if not (re.fullmatch(r'o_\d+:', l) and l[:-1] not in used)]
    return out, sregs, rng, need, calls, un, posm, cheat, nloc

# write set of a script's bytecode with all its callees (bytecode or native): what running it can change.
# Used when a C frame cannot finish exactly inside the write log: its call then runs as bytecode with
# these cells logged first. unk: something not loggable (messages, quest notes, unknown ops, variable slots).
WSL = 16
def wset(sid, memo, stack=()):
    if sid in memo: return memo[sid]
    if sid in stack: return None  # recursion: handled by the caller's merge (same ops)
    W = {'regs': set(), 'globs': set(), 's': set(), 'pos': set(), 'rng': False, 'fs': set(), 'ps': set(), 'unk': []}
    for k, (c, ps) in enumerate(bodies[sid]):
        b = c & 0x0fffffff
        Q = [P(x) for x in ps]
        def dst(q):
            if q.kind == 'r': W['regs'].add(q.x)
            elif q.kind == 'g': W['globs'].add(q.x)
            elif q.kind != 'l': W['unk'].append('op%d dest' % k)
        if b in (3, 4, 5): continue
        if b == 1:
            if Q[0].kind != 'c': W['unk'].append('op%d call' % k); continue
            sub = wset(Q[0].x, memo, stack + (sid,))
            if sub is None: continue
            for f in ('regs', 'globs', 's', 'pos', 'fs', 'ps'): W[f] |= sub[f]
            W['rng'] = W['rng'] or sub['rng']
            W['unk'] += sub['unk']
        elif b in LOOPS or b in DEST: dst(Q[0])
        elif b in COND_NATIVE or b in COND_X: continue
        elif b in X_STR:
            if Q[0].kind == 'c' and 0 <= Q[0].x < 128: W['s'].add(Q[0].x)
            else: W['unk'].append('op%d sreg' % k)
        elif b in X_POS:
            if Q[0].kind == 'c' and 0 <= Q[0].x < 128: W['pos'].add(Q[0].x)
            else: W['unk'].append('op%d pos' % k)
        elif b in (501, 502):
            if Q[1].kind == 'c' and 0 <= Q[1].x < (1 << 20): W['ps' if b == 501 else 'fs'].add(Q[1].x)
            else: W['unk'].append('op%d slot' % k)
        elif b == 2075: W['unk'].append('op%d trigger result' % k)
        else: W['unk'].append('op%d opcode %d' % (k, b))
    for c, ps in bodies[sid]:
        if c & 0x0fffffff in X_RNG: W['rng'] = True
    if len(W['globs']) >= WSL or len(W['fs']) >= WSL or len(W['ps']) >= WSL: W['unk'].append('lists')
    memo[sid] = W
    return W

def wrow(nm, W):
    def m4(st):
        v = [0, 0, 0, 0]
        for x in st: v[x >> 5] |= 1 << (x & 31)
        return '{ ' + ', '.join('0x%Xu' % x for x in v) + ' }'
    def lst(st):
        return '{ ' + ', '.join(str(x) for x in sorted(st)[:WSL - 1] + [-1]) + ' }'
    return '    { "%s", %s, %s, %s, %d, %d, %s, %s, %s }, /* %s */' % (
        nm, m4(W['regs']), m4(W['s']), m4(W['pos']), 1 if W['rng'] else 0, 1 if W['unk'] else 0,
        lst(W['globs']), lst(W['fs']), lst(W['ps']), ('not loggable: ' + ', '.join(W['unk'][:3])) if W['unk'] else 'loggable')

if __name__ == '__main__':
    keys = dict(SCRIPTS)
    res = {}
    for nm, key in SCRIPTS:
        res[nm] = gen(key, sid_of[nm])
    # what a call can change through its native callees (hand-written ones included: family/lady write s11)
    C40_SREG = {'troop_get_family_relation_to_troop': {11}, 'get_kingdom_lady_social_determinants': {11}}
    C40_CALLS = {'get_kingdom_lady_social_determinants': ['troop_get_family_relation_to_troop'],
                 'lord_get_home_center': ['lord_get_home_center']}
    nat = set(keys) | set(C40)
    def closure(nm, seen):
        if nm in seen: return set(), False, set(), False
        seen.add(nm)
        if nm not in res:
            s = set(C40_SREG.get(nm, ())); r = False; pm = set(); ch = False
            calls = C40_CALLS.get(nm, [])
        else:
            o, s, r, need, calls, un, pm, ch, nloc = res[nm]
            s = set(s); pm = set(pm)
        for cnm in calls:
            if cnm not in nat: continue
            cs, cr, cp, cc = closure(cnm, seen)
            s |= cs; r = r or cr; pm |= cp; ch = ch or cc
        return s, r, pm, ch
    print('/* nativescr_gen.h: generated by extras/scripts/nscr_gen.py from Native scripts.txt (C41). Do not edit. */')
    for nm, key in SCRIPTS:
        print('\n'.join(res[nm][0]))
        print()
    print('/* table rows: name, key, op hash, params needed, function, locals used, string registers written (own and')
    print(' * native callees), position registers written, engine RNG, reads $cheat_mode (then: bytecode unless it is 0) */')
    print('#define NSCR_GEN_ROWS \\')
    rows = []
    for nm, key in SCRIPTS:
        o, s, r, need, calls, un, pm, ch, nloc = res[nm]
        cs, cr, cp, cc = closure(nm, set())
        mask = sum(1 << x for x in cs)
        pmask = sum(1 << x for x in cp)
        nonnat = [cn for cn in calls if cn not in nat]
        rows.append('    NATG("%s", "%s", 0x%08XU, %d, g_%s, %d, 0x%XULL, 0x%XU, %d, %d), /* bytecode callees: %s; reads '
                    'before assignment possible: %s */'
                    % (nm, key, blk_hash(bodies[sid_of[nm]]), need, key, nloc, mask, pmask, 1 if cr else 0,
                       1 if cc else 0, ' '.join(sorted(set(nonnat))) or '-',
                       ' '.join('op%d:l%d' % x for x in un) or '-'))
    print(' \\\n'.join(rows))
    print()
    print('/* write sets (bytecode with all callees): name, registers, string registers, position registers, RNG, not')
    print(' * loggable, globals, faction slots, party slots (lists end with -1) */')
    print('#define WSL %d' % WSL)
    print('#define NSCR_W_ROWS \\')
    memo = {}
    print(' \\\n'.join(wrow(nm, wset(sid_of[nm], memo)) for nm in [n for n, _ in SCRIPTS] + list(C40)))
    print()
    for v in ('cheat_mode', 'g_talk_troop', 'g_concession_demanded', 'g_use_current_ai_object_as_s8',
              'number_of_report_to_army_quest_notes'):
        print('#define GV_%s %d' % (v, gvars.index(v)))
    # Hand-written script hashes (same function as blk_hash in nativescr.c): a check of this generator
    for nm, key in C40.items():
        print('/* C40 %s hash %08X */' % (key, blk_hash(bodies[sid_of[nm]])))
