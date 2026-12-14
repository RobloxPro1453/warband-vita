/*
 * nativescr_test.c - host test of source/nativescr.c against a reference interpreter.
 *
 * The engine's memory is modelled in an arena with the device layout (32-bit "pointers" = arena
 * offsets): game (parties in 16-entry chunks of 23824 B, the 10007-entry id table, troops, factions),
 * basic_game (globals vector, registers, string registers), script_manager with every Native script
 * from scripts.txt as Statement_blocks of 152-byte ops. Random worlds; for each call the reference
 * interpreter (independent code: try/else/loops/call_script and the ops these scripts use) and
 * nativescr's C version run from the same state; all party/troop/faction slots, globals, registers,
 * s-registers, position registers, the random seed, the message/engine-call log and the result must be
 * equal. Then verify mode (nscr_pre -> reference bytecode -> nscr_post) must report no mismatch.
 * The generated scripts (nativescr_gen.h), party stacks, the engine RNG (store_random_in_range on
 * an arena seed), string / position register ops, try_for_range_backwards, locals read before they are
 * set (the reference fills its locals with 0x5a). Ops the C versions hand to the engine (X) run here in
 * models (deterministic functions of the arena state) for both sides.
 * Build/run: extras/scripts/nativescr_test.sh <Modules/Native>
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <unistd.h>
#include "../../source/nativescr.h"

uint8_t *nh_arena;
uint32_t nh_now;
int nh_mismatches;
void nscr_host_setup(uint8_t *cur_game_var, uint8_t *basic, uint8_t *smgr, uint8_t *flags, uint8_t *seed, void *run_op,
                     void *run_aux, void *ensure, void *charp, void *sassign, int verify_on, const char *off_key);
void nscr_host_report(void);

#define ARENA (64u << 20)
static uint32_t bump, world_end;
static uint32_t alloc(uint32_t n) {
    bump = (bump + 15) & ~15u;
    uint32_t r = bump;
    bump += n;
    if (bump > ARENA) {
        fprintf(stderr, "arena full\n");
        exit(2);
    }
    memset(nh_arena + r, 0, n);
    return r;
}
#define A(off) (nh_arena + (off))
static int32_t r32(uint32_t a) {
    int32_t v;
    memcpy(&v, A(a), 4);
    return v;
}
static void w32(uint32_t a, int32_t v) {
    memcpy(A(a), &v, 4);
}
static int64_t r64(uint32_t a) {
    int64_t v;
    memcpy(&v, A(a), 8);
    return v;
}
static void w64(uint32_t a, int64_t v) {
    memcpy(A(a), &v, 8);
}
static uint32_t off(const void *p) {
    return (uint32_t)((const uint8_t *)p - nh_arena);
}

/* layout (same numbers as nativescr.c, written out independently) */
static uint32_t gvar, game, basic, smgr, flags, seedv;
#define NPARTY 240
#define NTROOP 500
#define NFAC 30
#define NGLOB 1300
#define NSREG 128
#define TSL 200 /* troop / faction slots filled and compared */
#define MAXSL 400 /* party slots */

/* ---- engine helpers (host versions) ---- */
static void h_ensure(void *vec, const int *n) {
    uint32_t v = off(vec), b = (uint32_t)r32(v), e = (uint32_t)r32(v + 4);
    uint32_t size = (e - b) / 8;
    if ((uint32_t)*n <= size)
        return;
    uint32_t ns = 16;
    while (ns <= (uint32_t)*n)
        ns *= 2;
    uint32_t nb = alloc(ns * 8);
    if (size)
        memcpy(A(nb), A(b), size * 8);
    w32(v, (int32_t)nb);
    w32(v + 4, (int32_t)(nb + ns * 8));
}
static const char *h_charp(const void *s) {
    uint32_t p = (uint32_t)r32(off(s) + 4);
    return p ? (const char *)A(p) : (const char *)s + 4;
}
static void *h_sassign(void *s, const char *t) {
    uint32_t p = (uint32_t)r32(off(s) + 4);
    snprintf((char *)A(p), 128, "%s", t);
    return s;
}
static int64_t vget(uint32_t vec, int64_t i) {
    uint32_t b = (uint32_t)r32(vec), e = (uint32_t)r32(vec + 4);
    return i >= 0 && (uint64_t)i < (e - b) / 8 ? r64(b + 8 * (uint32_t)i) : 0;
}
static void vset(uint32_t vec, int64_t i, int64_t v) {
    int n = (int)i + 1;
    h_ensure(A(vec), &n);
    w64((uint32_t)r32(vec) + 8 * (uint32_t)i, v);
}

/* parties (reference lookup, written without the probing shortcut: linear over the table) */
static uint32_t ptab_idx_of(int32_t id) {
    for (uint32_t h = (uint32_t)id % 10007u, n = 0; n < 1000; n++, h = (h + 79) % 10007u)
        if (r32(game + 2000 + 8 * h) == id)
            return h;
    return ~0u;
}
static uint32_t party_ptr_idx(int idx) {
    uint32_t chunks = (uint32_t)r32(game + 0x1409c);
    return (uint32_t)r32(chunks + 4 * (idx / 16)) + (idx % 16) * 23824u;
}
static uint32_t ref_party(int64_t idv) { /* 0 = invalid (engine error) */
    uint32_t id = (uint32_t)idv;
    if (id >= (uint32_t)r32(game + 0x140a8))
        return 0;
    uint32_t h = ptab_idx_of((int32_t)id);
    if (h == ~0u)
        return 0;
    int32_t idx = r32(game + 2000 + 8 * h + 4);
    if (idx < 0)
        return 0;
    uint32_t p = party_ptr_idx(idx);
    return r32(p + 4) == 1 ? p : 0;
}
static uint32_t ref_troop(int64_t t) {
    int32_t i = (int32_t)t;
    return i >= 0 && i < NTROOP ? (uint32_t)r32(game + 0x140d4) + 4040u * i : 0;
}
static uint32_t ref_fac(int64_t f) {
    int32_t i = (int32_t)f;
    return i >= 0 && i < NFAC ? (uint32_t)r32(game + 0x14120) + 3228u * i : 0;
}
static int slotok(int64_t s) {
    return s >= 0 && s < (1 << 20);
}

/* event log: errors, messages, engine-side calls (compared between the two runs) */
static char evlog[1 << 16];
static int evlen;
static void ev(const char *fmt, long long a, long long b, long long c) {
    if (!strncmp(fmt, "err", 3)) /* the engine's error byte (0x3d9e3a; set by 0x196858 for an unknown party) */
        A(flags)[2] = 1;
    if (evlen < (int)sizeof(evlog) - 200)
        evlen += snprintf(evlog + evlen, sizeof(evlog) - evlen, fmt, a, b, c);
}

/* ---- reference interpreter ---- */
static int64_t greg(int n) {
    return r64(basic + 0x818 + 8 * n);
}
static int64_t gglob(int32_t n) {
    uint32_t b = (uint32_t)r32(basic + 0x80c), e = (uint32_t)r32(basic + 0x810);
    return n >= 0 && (uint32_t)n < (e - b) / 8 ? (int64_t)r32(b + 8 * n) : 0;
}
static int64_t peval(int64_t v, const int64_t *L) {
    int32_t hi = (int32_t)(v >> 32);
    uint32_t lo = (uint32_t)v;
    if (hi < 0)
        return v;
    int t = (hi >> 24) & 127;
    if (t == 0)
        return v;
    if (t == 1)
        return greg((int)lo);
    if (t == 2)
        return gglob((int32_t)lo);
    if (t == 17)
        return L[lo];
    return v & 0x00ffffffffffffffLL;
}
static void pset(int64_t dst, int64_t v, int64_t *L) {
    int t = (int)((dst >> 56) & 127);
    uint32_t i = (uint32_t)dst;
    if (t == 17)
        L[i] = v;
    else if (t == 1)
        w64(basic + 0x818 + 8 * i, v);
    else if (t == 2) {
        int n = (int)i + 1;
        h_ensure(A(basic + 0x80c), &n);
        w64((uint32_t)r32(basic + 0x80c) + 8 * i, (int64_t)(int32_t)v);
    } else
        ev("bad dst %lld%lld%lld\n", dst, 0, 0);
}
static int night;
static uint32_t sreg(int n) {
    return basic + 0x2c18 + 144u * n;
}
static int32_t rnd_half(float v) {
    float f = floorf(v);
    int32_t i = (int32_t)f;
    if (!((v - f) <= 0.5f))
        i++;
    return i;
}

static uint32_t pos_at(int64_t i) {
    return basic + 0xc18 + 64u * (uint32_t)i;
}
static int nstacks(uint32_t p) {
    return r32(p + 580);
}
static uint32_t stack_at(uint32_t p, int i) {
    return (uint32_t)r32(p + 568) + 32u * (uint32_t)i;
}
static void sput(int64_t i, const char *fmt, long long a, long long b) {
    if (i < 0 || i >= NSREG) {
        ev("err sreg %lld%lld%lld\n", i, 0, 0);
        return;
    }
    snprintf((char *)A((uint32_t)r32(sreg((int)i) + 4)), 128, fmt, a, b);
}
#define QFLAGS 0x14400 /* model: quest flags (64 x int32), quest slots (64 x 32 x int64) at game + 0x14500 */
#define QSLOTS 0x14500

static int h_run_op(void *blkp, int64_t *L, const int *kp, const int *ctx) {
    (void)ctx;
    uint32_t blk = off(blkp);
    uint32_t op = (uint32_t)r32(blk) + 152u * (uint32_t)*kp;
    uint32_t raw = (uint32_t)r32(op);
    int code = raw & 0x0fffffff, neg = raw >> 31, orf = (raw >> 30) & 1;
    if (A(flags)[1]) {
        if (!orf)
            A(flags)[1] = 0;
        return 1;
    }
    int np = r32(op + 8);
    int64_t P[16], R[16];
    for (int j = 0; j < np; j++) {
        R[j] = r64(op + 16 + 8 * j);
        P[j] = peval(R[j], L);
    }
    int cond = -1;
    uint32_t pp, tt, ff;
    switch (code) {
    case 30: cond = P[0] >= P[1]; break;
    case 31: cond = P[0] == P[1]; break;
    case 32: cond = P[0] > P[1]; break;
    case 33: cond = P[1] <= P[0] && P[0] < P[2]; break;
    case 2133: pset(R[0], P[1], L); break;
    case 2105: pset(R[0], P[0] + P[1], L); break;
    case 2106: pset(R[0], P[0] - P[1], L); break;
    case 2107: pset(R[0], P[0] * P[1], L); break;
    case 2108: if (P[1]) pset(R[0], P[0] / P[1], L); else { ev("err div0%lld%lld%lld\n", 0, 0, 0); pset(R[0], 40000000, L); } break;
    case 2111: pset(R[0], (int64_t)((int32_t)P[0] > (int32_t)P[1] ? (int32_t)P[0] : (int32_t)P[1]), L); break;
    case 2110: pset(R[0], (int64_t)((int32_t)P[0] < (int32_t)P[1] ? (int32_t)P[0] : (int32_t)P[1]), L); break;
    case 2112: {
        int32_t x = (int32_t)P[0], lo = (int32_t)P[1], hi = (int32_t)P[2];
        pset(R[0], x < lo ? lo : x >= hi ? hi - 1 : x, L);
        break;
    }
    case 2119: if (P[2] > 0) pset(R[0], P[1] % P[2], L); else ev("err mod%lld%lld%lld\n", 0, 0, 0); break;
    case 2120: pset(R[0], P[1] + P[2], L); break;
    case 2121: pset(R[0], P[1] - P[2], L); break;
    case 2122: pset(R[0], P[1] * P[2], L); break;
    case 2123: if (P[2]) pset(R[0], P[1] / P[2], L); else { ev("err div0%lld%lld%lld\n", 0, 0, 0); pset(R[0], 40000000, L); } break;
    case 2270: pset(R[0], (int64_t)r32(game + 0x14380), L); break;
    case 2273: cond = night; break;
    case 2204:
        if ((pp = ref_party(P[1]))) pset(R[0], (int64_t)r32(pp + 496), L);
        else ev("err 2204 %lld%lld%lld\n", P[1], 0, 0);
        break;
    case 2173:
        if ((tt = ref_troop(P[1]))) pset(R[0], (int64_t)r32(tt + 612), L);
        else ev("err 2173 %lld%lld%lld\n", P[1], 0, 0);
        break;
    case 1506:
        if ((tt = ref_troop(P[1]))) pset(R[0], (int64_t)(r32(tt + 584) & 15), L);
        else ev("err 1506 %lld%lld%lld\n", P[1], 0, 0);
        break;
    case 2190: {
        uint32_t fa = ref_fac(P[1]), fb = ref_fac(P[2]);
        if (fa && fb) {
            float r;
            memcpy(&r, A(fa + 300 + 4 * (uint32_t)P[2]), 4);
            pset(R[0], rnd_half(r * 100.0f), L);
        } else
            ev("err 2190 %lld %lld%lld\n", P[1], P[2], 0);
        break;
    }
    case 2281: {
        uint32_t a = ref_party(P[1]), b = ref_party(P[2]);
        if (a && b) {
            float v[6];
            memcpy(v, A(a + 304), 12);
            memcpy(v + 3, A(b + 304), 12);
            float dx = v[0] - v[3], dy = v[1] - v[4], dz = v[2] - v[5];
            volatile float s = dx * dx;
            s = s + dy * dy;
            s = s + dz * dz;
            pset(R[0], rnd_half(sqrtf(s)), L);
        } else
            ev("err 2281 %lld %lld%lld\n", P[1], P[2], 0);
        break;
    }
    case 520: case 540: case 560:
        tt = ref_troop(code == 520 ? P[1] : P[0]);
        if (!tt || !slotok(code == 520 ? P[2] : P[1])) {
            ev("err %lld troop %lld%lld\n", code, P[code == 520], 0);
            if (code != 520) cond = 0;
            break;
        }
        if (code == 520) pset(R[0], vget(tt + 4024, P[2]), L);
        else cond = code == 540 ? vget(tt + 4024, P[1]) == P[2] : vget(tt + 4024, P[1]) >= P[2];
        break;
    case 521: case 541: case 561: case 501:
        pp = ref_party(code == 521 ? P[1] : P[0]);
        if (!pp || !slotok(code == 521 ? P[2] : P[1])) {
            ev("err %lld party %lld%lld\n", code, P[code == 521], 0);
            if (code == 541 || code == 561) cond = 0;
            break;
        }
        if (code == 521) pset(R[0], vget(pp + 21376, P[2]), L);
        else if (code == 501) vset(pp + 21376, P[1], P[2]);
        else cond = code == 541 ? vget(pp + 21376, P[1]) == P[2] : vget(pp + 21376, P[1]) >= P[2];
        break;
    case 522: case 542: case 562: case 502:
        ff = ref_fac(code == 522 ? P[1] : P[0]);
        if (!ff || !slotok(code == 522 ? P[2] : P[1])) {
            ev("err %lld fac %lld%lld\n", code, P[code == 522], 0);
            if (code == 542 || code == 562) cond = 0;
            break;
        }
        if (code == 522) pset(R[0], vget(ff + 840, P[2]), L);
        else if (code == 502) vset(ff + 840, P[1], P[2]);
        else cond = code == 542 ? vget(ff + 840, P[1]) == P[2] : vget(ff + 840, P[1]) >= P[2];
        break;
    case 1507: case 1508:
        tt = ref_troop(P[0]);
        if (!tt) { ev("err %lld troop %lld%lld\n", code, P[0], 0); cond = 0; break; }
        cond = code == 1507 ? (r32(tt + 584) & 0x10) != 0 : r32(tt + 716) < 30;
        break;
    case 2171: case 2170: case 2172: {
        int64_t ti = code == 2170 ? P[2] : P[1];
        tt = ref_troop(ti);
        if (!tt) { ev("err %lld troop %lld%lld\n", code, ti, 0); break; }
        int32_t lv = r32(tt + 712);
        pset(R[0], code == 2171 ? lv : code == 2170 ? (lv * 3 + P[1]) % 10 : (lv + 2 * P[2]) % 30, L);
        break;
    }
    case 1650: case 1602: {
        pp = ref_party(P[1]);
        if (!pp) { ev("err %lld party %lld%lld\n", code, P[1], 0); break; }
        int n = 0, cnt = nstacks(pp), sum = 0;
        while (n < cnt && !(r32(stack_at(pp, n) + 8) & 1))
            n++;
        for (int i = 0; i < cnt; i++)
            if (r32(stack_at(pp, i) + 8) & 1) sum += r32(stack_at(pp, i));
        pset(R[0], code == 1650 ? n : sum, L);
        break;
    }
    case 1652: case 1653: case 1654:
        pp = ref_party(P[1]);
        if (!pp || P[2] < 0 || P[2] >= nstacks(pp)) { ev("err %lld stack %lld %lld\n", code, P[1], P[2]); break; }
        pset(R[0], r32(stack_at(pp, (int)P[2]) + (code == 1652 ? 4 : code == 1653 ? 0 : 16)), L);
        break;
    case 1609: case 1665:
        if ((pp = ref_party(P[1]))) pset(R[0], (int64_t)r32(pp + (code == 1609 ? 28 : 24)), L);
        else ev("err %lld %lld%lld\n", code, P[1], 0);
        break;
    case 131: cond = (pp = ref_party(P[0])) && r32(pp + 24) >= 0; break;
    case 1625:
        if (P[0] < 0 || P[0] >= 128) { ev("err pos%lld%lld%lld\n", P[0], 0, 0); break; }
        {
            float m[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0 };
            memcpy(A(pos_at(P[0])), m, 64);
            if ((pp = ref_party(P[1]))) memcpy(A(pos_at(P[0]) + 48), A(pp + 304), 12);
            else ev("err 1625 %lld%lld%lld\n", P[1], 0, 0);
        }
        break;
    case 710: {
        float a[3], b[3];
        memcpy(a, A(pos_at(P[1] & 127) + 48), 12);
        memcpy(b, A(pos_at(P[2] & 127) + 48), 12);
        float dx = a[0] - b[0], dy = a[1] - b[1];
        pset(R[0], (int64_t)(sqrtf(dx * dx + dy * dy) * 100.0f), L);
        break;
    }
    case 1639:
        if ((pp = ref_party(P[0]))) {
            float f = (float)(P[1] < 0 ? 0 : P[1] > 100 ? 100 : P[1]) / 100.0f;
            memcpy(A(pp + 768), &f, 4);
        } else
            ev("err 1639 %lld%lld%lld\n", P[0], 0, 0);
        break;
    case 424: pset(R[0], r32(game + 0x14390), L); break;
    case 200: cond = P[0] >= 0 && P[0] < 64 && (r32(game + QFLAGS + 4 * (uint32_t)P[0]) & 1); break;
    case 526: case 546:
        if (P[code == 526] < 0 || P[code == 526] >= 64 || P[1 + (code == 526)] < 0 || P[1 + (code == 526)] >= 32) {
            ev("err %lld quest %lld%lld\n", code, P[code == 526], 0);
            if (code == 546) cond = 0;
            break;
        }
        if (code == 526) pset(R[0], r64(game + QSLOTS + 8u * (uint32_t)(P[1] * 32 + P[2])), L);
        else cond = r64(game + QSLOTS + 8u * (uint32_t)(P[0] * 32 + P[1])) == P[2];
        break;
    case 2136: {
        int32_t d = (int32_t)P[2] - (int32_t)P[1], v = 0;
        if (d >= 2) {
            uint32_t sd = (uint32_t)r32(seedv) * 214013u + 2531011u;
            w32(seedv, (int32_t)sd);
            v = (int32_t)((sd >> 16) & 0x7fff) % d;
        }
        pset(R[0], P[1] + (int64_t)(uint32_t)v, L);
        break;
    }
    case 132: {
        uint32_t id = (uint32_t)P[0];
        cond = 0;
        if (id < (uint32_t)r32(game + 0x140a8)) {
            uint32_t h = ptab_idx_of((int32_t)id);
            if (h != ~0u && r32(game + 2000 + 8 * h + 4) >= 0)
                cond = r32(party_ptr_idx(r32(game + 2000 + 8 * h + 4)) + 4) == 1;
        }
        break;
    }
    case 1680: case 1694:
        /* party_get_attached_to is native now: its real offset +612 (0x173b60); 1680 a model */
        if ((pp = ref_party(P[1]))) pset(R[0], (int64_t)r32(pp + (code == 1680 ? 16 : 612)), L);
        else ev("err %lld %lld%lld\n", code, P[1], 0);
        break;
    case 1661:
        if ((pp = ref_party(P[0]))) w32(pp + 612, -1);
        ev("detach %lld%lld%lld\n", P[0], 0, 0);
        break;
    case 130: cond = (pp = ref_party(P[0])) && r32(pp + 24) == (int32_t)P[1]; break;
    case 1631: case 1632: { /* party_count_companions / prisoners_of_type (Game::count_troops_in_party) */
        pp = ref_party(P[1]);
        int32_t t = (int32_t)P[2];
        if (!pp || t < 0 || t >= NTROOP) { ev("err %lld count %lld %lld\n", code, P[1], P[2]); break; }
        int32_t sum = 0;
        for (int i = 0; i < nstacks(pp); i++)
            if (r32(stack_at(pp, i) + 4) == t && (r32(stack_at(pp, i) + 8) & 1) == (code == 1632))
                sum += r32(stack_at(pp, i));
        pset(R[0], sum, L);
        break;
    }
    case 2290: case 2291: /* model: get_party_ai_behavior / _object */
        if ((pp = ref_party(P[1]))) pset(R[0], (int64_t)r32(pp + (code == 2290 ? 32 : 36)), L);
        else ev("err %lld %lld%lld\n", code, P[1], 0);
        break;
    case 2075: w64(basic + 0x770, P[0]); break; /* set_trigger_result */
    case 2319: sput(P[0], "", 0, 0); break;
    case 2320: { /* like "{s15}, ...": the new text depends on the old one (an s-register not restored shows) */
        char old[24];
        snprintf(old, sizeof(old), "%s", P[0] >= 0 && P[0] < NSREG ? h_charp(A(sreg((int)P[0]))) : "");
        sput(P[0], "str%lld<%s", (long long)(R[1] & 0xffffff), 0);
        if (P[0] >= 0 && P[0] < NSREG)
            snprintf((char *)A((uint32_t)r32(sreg((int)P[0]) + 4)), 128, "str%lld<%s", (long long)(R[1] & 0xffffff), old);
        break;
    }
    case 2322: case 2330: case 2335: case 2341: case 2342: sput(P[0], "op%lld:%lld", code, np > 1 ? P[1] : 0); break;
    case 1106: case 1113:
        ev("op %lld %lld %lld\n", code, P[0], np > 1 ? P[1] : 0);
        break;
    default:
        ev("UNKNOWN op %lld%lld%lld\n", code, 0, 0);
    }
    if (cond < 0)
        return 1;
    if (!(cond ^ neg))
        return orf;
    if (orf)
        A(flags)[1] = 1;
    return 1;
}

/* control flow: computed once per block */
typedef struct {
    int n;
    int *fail; /* where a failing op k goes: next else_try + 1 / loop end / -1 (script fails) */
    int *end;  /* try_begin / loops / else_try: their try_end */
    int *start;
} cf_t;
static cf_t cfs[4096];
static int is_loop(int c) {
    return c == 6 || c == 7 || c == 11;
}
static cf_t *cf_of(int sid, uint32_t blk) {
    cf_t *c = &cfs[sid];
    if (c->fail)
        return c;
    int n = r32(blk + 4);
    uint32_t ops = (uint32_t)r32(blk);
    c->n = n;
    c->fail = calloc(n + 1, sizeof(int));
    c->end = calloc(n + 1, sizeof(int));
    c->start = calloc(n + 1, sizeof(int));
    int stk[128], sp = 0;
    for (int k = 0; k < n; k++) {
        int code = r32(ops + 152u * k) & 0x0fffffff;
        if (code == 4 || is_loop(code))
            stk[sp++] = k;
        else if (code == 5 && sp)
            c->start[k] = stk[sp - 1]; /* else_try: its try */
        else if (code == 3 && sp) {
            int s = stk[--sp];
            c->end[s] = k;
            c->start[k] = s;
        }
    }
    for (int k = 0; k < n; k++)
        if ((r32(ops + 152u * k) & 0x0fffffff) == 5)
            c->end[k] = c->end[c->start[k]];
    /* fail targets */
    for (int k = 0; k < n; k++) {
        int depth = 0, t = -1;
        for (int j = k + 1; j < n; j++) {
            int code = r32(ops + 152u * j) & 0x0fffffff;
            if (code == 4 || is_loop(code))
                depth++;
            else if (code == 3) {
                if (depth == 0) {
                    t = j; /* end of the enclosing block: try_end (also for loops: next round) */
                    break;
                }
                depth--;
            } else if (code == 5 && depth == 0) {
                t = j;
                break;
            }
        }
        c->fail[k] = t;
    }
    return c;
}
static int h_run_aux(void *blkp, int ctx, int depth, const int *npp, const int64_t *params, int unused);
static int sid_ai_state, sid_notif, sid_date;
static uint32_t sc_scripts;
static int sc_count;
static int stub_sid(int sid);

typedef struct {
    int k;         /* loop op */
    int type;
    int64_t cnt;   /* counter / current party id */
} lf_t;

static int h_run_aux(void *blkp, int ctx, int depth, const int *npp, const int64_t *params, int unused) {
    (void)unused;
    uint32_t blk = off(blkp);
    int sid = (int)((blk - 152 - sc_scripts) / 308);
    if (stub_sid(sid)) {
        ev("call %lld np %lld p0 %lld\n", sid, *npp, *npp ? params[0] : 0);
        for (int j = 1; j < *npp; j++)
            ev(" %lld%lld%lld", params[j], 0, 0);
        ev("\n%lld%lld%lld", 0, 0, 0);
        if (sid == sid_date)
            sput(1, "date %lld%lld", *npp > 1 ? params[1] : 0, 0);
        return 1;
    }
    cf_t *cf = cf_of(sid, blk);
    uint32_t ops = (uint32_t)r32(blk);
    int64_t L[128];
    for (int i = 0; i < 128; i++) /* the engine's locals are not cleared: "garbage" (small, so loops end) */
        L[i] = 90 + 7 * i + depth;
    A(flags)[1] = 0;
    A(flags)[2] = 0;
    lf_t lf[64];
    int nlf = 0;
    int k = 0, n = cf->n;
    while (k < n) {
        uint32_t op = ops + 152u * k;
        int code = r32(op) & 0x0fffffff, np = r32(op + 8);
        int ok = 1, next = k + 1;
        if (code == 4) {
        } else if (code == 5) { /* reached after a successful branch: past the try_end */
            next = cf->end[k] + 1;
        } else if (code == 3) {
            int s = cf->start[k];
            int sc = r32(ops + 152u * s) & 0x0fffffff;
            if (is_loop(sc) && nlf && lf[nlf - 1].k == s) {
                lf_t *f = &lf[nlf - 1];
                uint32_t sop = ops + 152u * s;
                int more;
                if (sc == 11) {
                    /* next party after the current id's pool entry */
                    uint32_t h = ptab_idx_of((int32_t)f->cnt);
                    int idx = h == ~0u ? -1 : r32(game + 2000 + 8 * h + 4);
                    int32_t nid = r32(game + 0x140a8);
                    for (int j = idx + 1; j < r32(game + 0x1408c); j++)
                        if (r32(party_ptr_idx(j) + 4) == 1) {
                            nid = r32(party_ptr_idx(j) + 8);
                            break;
                        }
                    f->cnt = nid;
                    more = nid < r32(game + 0x140a8);
                } else if (sc == 7) {
                    f->cnt--;
                    more = (int32_t)f->cnt >= (int32_t)peval(r64(sop + 16 + 8 * 1), L);
                } else {
                    f->cnt++;
                    more = (int32_t)f->cnt < (int32_t)peval(r64(sop + 16 + 8 * 2), L);
                }
                if (more) {
                    pset(r64(sop + 16), (int64_t)(int32_t)f->cnt, L);
                    next = s + 1;
                } else
                    nlf--;
            }
        } else if (is_loop(code)) {
            lf_t *f = &lf[nlf++];
            f->k = k;
            f->type = code;
            int more;
            if (code == 11) {
                int32_t nid = r32(game + 0x140a8);
                for (int j = 0; j < r32(game + 0x1408c); j++)
                    if (r32(party_ptr_idx(j) + 4) == 1) {
                        nid = r32(party_ptr_idx(j) + 8);
                        break;
                    }
                f->cnt = nid;
                pset(r64(op + 16), nid, L);
                more = nid < r32(game + 0x140a8);
            } else if (code == 7) { /* try_for_range_backwards: upper - 1 down to lower */
                f->cnt = (int32_t)((int32_t)peval(r64(op + 32), L) - 1);
                pset(r64(op + 16), f->cnt, L);
                more = (int32_t)f->cnt >= (int32_t)peval(r64(op + 24), L);
            } else {
                f->cnt = (int32_t)peval(r64(op + 24), L);
                pset(r64(op + 16), f->cnt, L);
                more = (int32_t)f->cnt < (int32_t)peval(r64(op + 32), L);
            }
            if (!more) {
                nlf--;
                next = cf->end[k] + 1;
            }
        } else if (code == 1) {
            int32_t s = (int32_t)peval(r64(op + 16), L);
            if (s < 0 || s >= sc_count || depth > 255)
                ok = 0;
            else {
                int64_t a[16];
                int m = np - 1;
                for (int j = 1; j < np; j++)
                    a[j - 1] = peval(r64(op + 16 + 8 * j), L);
                ok = h_run_aux(A(sc_scripts + 308u * s + 152), ctx, depth + 1, &m, a, 0);
            }
        } else if (code == 21 || code == 22 || code == 23) {
            int64_t i = code == 21 ? 1 : code == 22 ? 2 : peval(r64(op + 24), L);
            if (i - 1 >= 0 && i - 1 < *npp)
                pset(r64(op + 16), params[i - 1], L);
            else
                ev("param error%lld%lld%lld\n", 0, 0, 0);
        } else
            ok = h_run_op(blkp, L, &k, &ctx);
        if (!ok) {
            int t = cf->fail[k];
            if (t < 0)
                return 0;
            int tc = r32(ops + 152u * t) & 0x0fffffff;
            if (tc == 5)
                next = t + 1;
            else
                next = t; /* try_end: ends the try / next loop round */
        }
        k = next;
    }
    return 1;
}

/* ---- world ---- */
static int script_id(const char *nm) {
    for (int i = 0; i < sc_count; i++)
        if (!strcmp(h_charp(A(sc_scripts + 308u * i + 4)), nm))
            return i;
    return -1;
}
static int stub_sid(int sid) {
    return sid == sid_ai_state || sid == sid_notif || sid == sid_date;
}
static int scripts_txt(const char *dir) {
    char path[512];
    snprintf(path, sizeof(path), "%s/scripts.txt", dir);
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    static char line[1 << 20];
    if (!fgets(line, sizeof(line), f) || !fgets(line, sizeof(line), f))
        return -1;
    sc_count = atoi(line);
    sc_scripts = alloc(308u * sc_count);
    for (int i = 0; i < sc_count; i++) {
        if (!fgets(line, sizeof(line), f))
            return -1;
        char nm[200];
        sscanf(line, "%199s", nm);
        uint32_t s = sc_scripts + 308u * i;
        uint32_t ns = alloc((uint32_t)strlen(nm) + 1);
        strcpy((char *)A(ns), nm);
        w32(s + 8, (int32_t)ns);
        if (!fgets(line, sizeof(line), f))
            return -1;
        char *p = line;
        int n = (int)strtol(p, &p, 10);
        uint32_t ops = alloc(152u * (n ? n : 1));
        w32(s + 152, (int32_t)ops);
        w32(s + 156, n);
        for (int k = 0; k < n; k++) {
            long long code = strtoll(p, &p, 10);
            int np = (int)strtol(p, &p, 10);
            w32(ops + 152u * k, (int32_t)(uint32_t)code);
            w32(ops + 152u * k + 8, np);
            for (int j = 0; j < np; j++) {
                unsigned long long v = strtoull(p, &p, 10);
                w64(ops + 152u * k + 16 + 8 * j, (int64_t)v);
            }
        }
    }
    fclose(f);
    return 0;
}
static uint64_t rs = 88172645463325252ull;
static uint32_t rnd(void) {
    rs ^= rs << 13;
    rs ^= rs >> 7;
    rs ^= rs << 17;
    return (uint32_t)(rs >> 11);
}
static int ri(int lo, int hi) { /* [lo, hi] */
    return lo + (int)(rnd() % (uint32_t)(hi - lo + 1));
}
static int64_t rare_bad(int64_t v, int bad) { /* now and then an id the engine rejects */
    return ri(0, 199) == 0 ? bad : v;
}
static int32_t pool_of_id[NPARTY + 16];
/* a slot / global value: small numbers, ids of parties, centers, troops, factions, -1 */
static int64_t val(void) {
    switch (ri(0, 25)) {
    case 16: case 17: case 18: case 19: return ri(0, 15);
    case 20: case 21: case 22: case 23: case 24: case 25: return ri(0, 8);
    case 0: return -1;
    case 1: return 0;
    case 2: return 1;
    case 3: return 2;
    case 4: return ri(0, 5);
    case 5: return ri(0, 20);
    case 6: return ri(0, 200);
    case 7: return ri(0, NPARTY - 1);
    case 8: return ri(21, 200);
    case 9: return ri(194, 470);
    case 10: return ri(0, NFAC - 1);
    case 11: return ri(-100, 100);
    case 12: return ri(0, 5000);
    case 13: return ri(0, 100000);
    case 14: return ri(0, 3);
    default: return ri(-5, 5);
    }
}
static int cheat_world;
static void build_world(void) {
    bump = world_end;
    game = alloc(0x19000); /* quest model up to 0x18500 */
    gvar = alloc(4);
    w32(gvar, (int32_t)game);
    seedv = alloc(4);
    w32(seedv, (int32_t)rnd());
    basic = alloc(0x2c18 + 144 * NSREG);
    flags = alloc(16);
    smgr = alloc(16);
    w32(smgr, (int32_t)sc_scripts);
    w32(smgr + 4, sc_count);
    for (int i = 0; i < NSREG; i++) {
        uint32_t b = alloc(128);
        w32(sreg(i) + 4, (int32_t)b);
        snprintf((char *)A(b), 128, "s%d", i);
    }
    for (int i = 0; i < 128; i++)
        w64(basic + 0x818 + 8 * i, i < 16 ? ri(-3, 400) : val());
    for (int i = 0; i < 128; i++)
        for (int j = 0; j < 16; j++) {
            float f = (float)ri(-1000, 1000) / 7.0f;
            memcpy(A(basic + 0xc18 + 64 * i + 4 * j), &f, 4);
        }
    int n = NGLOB;
    h_ensure(A(basic + 0x80c), &n);
    for (int i = 0; i < NGLOB; i++)
        w64((uint32_t)r32(basic + 0x80c) + 8 * i, ri(0, 2) ? ri(-2, 5) : val());
    w64((uint32_t)r32(basic + 0x80c) + 8 * 413, ri(0, 3) ? ri(15, 95) : -1); /* $g_player_court */
    w64((uint32_t)r32(basic + 0x80c) + 8 * 415, ri(0, 25));                  /* $players_kingdom */
    w64((uint32_t)r32(basic + 0x80c) + 8 * 951, ri(0, 2));                   /* $g_alarm_modula */
    cheat_world = ri(0, 15) == 0;
    w64((uint32_t)r32(basic + 0x80c) + 8 * 291, cheat_world ? ri(1, 2) : 0); /* $cheat_mode */
    w64((uint32_t)r32(basic + 0x80c) + 8 * 411, ri(0, 3) == 0);
    w64((uint32_t)r32(basic + 0x80c) + 8 * 115, ri(0, 3) ? ri(194, 360) : -1); /* $g_talk_troop */
    w64((uint32_t)r32(basic + 0x80c) + 8 * 1190, ri(0, 15));                  /* report_to_army notes */
    night = ri(0, 1);
    w32(game + 0x14380, ri(0, 100000));
    w32(game + 0x14390, ri(0, 30));
    w64(basic + 0x770, ri(-3, 3)); /* trigger result */
    for (int q = 0; q < 64; q++) {
        w32(game + QFLAGS + 4 * q, ri(0, 3) == 0);
        for (int k = 0; k < 32; k++)
            w64(game + QSLOTS + 8 * (q * 32 + k), ri(0, 1) ? ri(194, 360) : val());
    }
    /* factions */
    uint32_t facs = alloc(3228u * NFAC);
    w32(game + 0x14120, (int32_t)facs);
    w32(game + 0x14124, NFAC);
    for (int f = 0; f < NFAC; f++) {
        uint32_t fr = facs + 3228u * f;
        for (int g = 0; g < NFAC; g++) {
            static const float pick[] = { 0.0f, 0.005f, -0.005f, 0.015f, 0.5f, -0.5f, 1.0f, -1.0f, 0.004999f, -0.1f };
            float r = ri(0, 2) ? pick[ri(0, 9)] : (float)ri(-1000, 1000) / 997.0f;
            memcpy(A(fr + 300 + 4 * g), &r, 4);
        }
        for (int k = 0; k < TSL; k++)
            if (ri(0, 2))
                vset(fr + 840, k, val());
        vset(fr + 840, 4, ri(0, 3) ? 6 : ri(0, 7));
        vset(fr + 840, 5, ri(15, 100));
        vset(fr + 840, 8, ri(0, 3) ? ri(194, 360) : val());
        vset(fr + 840, 11, rare_bad(ri(190, 345), 9999));
    }
    /* troops */
    uint32_t tr = alloc(4040u * NTROOP);
    w32(game + 0x140d4, (int32_t)tr);
    w32(game + 0x140d8, NTROOP);
    for (int t = 0; t < NTROOP; t++) {
        uint32_t a = tr + 4040u * t;
        w32(a + 584, ri(0, 1) ? ri(0, 1) | (ri(0, 2) ? 0x10 : 0) : ri(0, 40));
        w32(a + 612, ri(0, 3) ? ri(14, 21) : ri(0, NFAC - 1));
        w32(a + 712, ri(0, 3) ? ri(1, 40) : ri(-5, 100));
        w32(a + 716, ri(0, 100));
        for (int k = 0; k < TSL; k++)
            if (ri(0, 1))
                vset(a + 4024, k, val());
        vset(a + 4024, 2, ri(0, 3) ? 2 : ri(0, 5));
        vset(a + 4024, 10, ri(0, 3) ? ri(0, NPARTY + 5) : -1);
        for (int s = 30; s <= 33; s++)
            vset(a + 4024, s, ri(0, 2) == 0 ? -1 : rare_bad(ri(0, 3) ? ri(194, 205) : ri(190, 470), 777)); /* dense families */
    }
    /* make some family links real */
    for (int k = 0; k < 300; k++) {
        int a = ri(194, 462), b = ri(194, 462);
        vset(tr + 4040u * a + 4024, ri(30, 33), b);
    }
    /* parties: ids 0..NPARTY-1, pool order shuffled, a few inactive / removed */
    uint32_t chunks = alloc(4 * (NPARTY / 16 + 2));
    w32(game + 0x1409c, (int32_t)chunks);
    for (int c = 0; c < NPARTY / 16 + 1; c++)
        w32(chunks + 4 * c, (int32_t)alloc(16 * 23824u));
    w32(game + 0x1408c, NPARTY);
    w32(game + 0x140a8, NPARTY);
    for (int h = 0; h < 10007; h++)
        w32(game + 2000 + 8 * h, -1);
    for (int i = 0; i < NPARTY; i++)
        pool_of_id[i] = i;
    for (int i = NPARTY - 1; i > 0; i--) {
        int j = ri(0, i), t = pool_of_id[i];
        pool_of_id[i] = pool_of_id[j];
        pool_of_id[j] = t;
    }
    for (int id = 0; id < NPARTY; id++) {
        int idx = pool_of_id[id];
        uint32_t p = party_ptr_idx(idx);
        int removed = id > 201 && ri(0, 30) == 0;
        w32(p + 4, removed ? 0 : (id > 201 && ri(0, 40) == 0 ? 0 : 1));
        w32(p + 8, id);
        w32(game + 2000 + 8 * id, id);
        w32(game + 2000 + 8 * id + 4, removed ? -1 : idx);
        float pos[3] = { (float)ri(0, 4000) / 100.0f, (float)ri(0, 4000) / 100.0f, (float)ri(0, 30) / 100.0f };
        memcpy(A(p + 304), pos, 12);
        w32(p + 496, ri(0, 3) ? ri(14, 21) : ri(0, NFAC - 1));
        w32(p + 16, ri(0, 3) ? -1 : ri(0, NPARTY - 1));
        w32(p + 612, ri(0, 3) ? -1 : ri(15, 205)); /* attached to */
        w32(p + 32, ri(0, 2) ? ri(0, 3) : ri(0, 12));                 /* model: ai behavior (2290) */
        w32(p + 36, ri(0, 2) ? ri(15, 205) : ri(-1, NPARTY + 3));     /* model: ai object (2291) */
        w32(p + 24, ri(0, 3) ? -1 : ri(15, 205));
        w32(p + 28, ri(0, 40));
        int ns = ri(0, 3) ? ri(0, 6) : ri(0, 12);
        uint32_t st = alloc(32u * (ns ? ns : 1));
        w32(p + 568, (int32_t)st);
        w32(p + 580, ns);
        for (int k = 0; k < ns; k++) {
            w32(st + 32 * k, ri(0, 3) ? ri(1, 60) : ri(0, 300));
            w32(st + 32 * k + 4, ri(0, 3) ? ri(194, 470) : ri(0, NTROOP - 1));
            w32(st + 32 * k + 8, (k >= ns - 2 && ri(0, 1)) || ri(0, 12) == 0);
            w32(st + 32 * k + 16, ri(0, 2) ? 0 : ri(0, 40));
        }
        for (int k = 0; k < MAXSL; k++)
            if (ri(0, 2) == 0)
                vset(p + 21376, k, val());
        vset(p + 21376, 0, id >= 201 && ri(0, 2) ? 13 : ri(0, 14));
        vset(p + 21376, 4, ri(0, 1) ? 11 : ri(0, 12));
        vset(p + 21376, 5, ri(0, 3) ? ri(0, NPARTY) : -1);
        vset(p + 21376, 7, ri(0, 3) ? ri(190, 345) : -1);
        vset(p + 21376, 120, id >= 91 && id < 201 && ri(0, 19) ? 43 + (id - 91) % 48 : ri(15, 95)); /* castles keep villages */
        vset(p + 21376, 132, ri(0, 1));
        vset(p + 21376, 134, ri(0, 1));
        vset(p + 21376, 55, ri(-1, 5));
        vset(p + 21376, 56, ri(0, 3) ? ri(0, 600) : -ri(0, 9));
        vset(p + 21376, 66, ri(0, 2000));
        vset(p + 21376, 67, ri(0, 20000));
    }
}

/* ---- state capture ---- */
typedef struct {
    int64_t *v;
    int n;
    char s[NSREG][128];
    char ev[1 << 16];
    int evlen, nerr;
} st_t;
static st_t S1, S2;
static void capture(st_t *s) {
    int n = 0;
    if (!s->v)
        s->v = malloc(sizeof(int64_t) * (NPARTY * (MAXSL + 8) + NTROOP * TSL + NFAC * TSL + NGLOB + 64 + 128 + 128 * 16 + 9));
    for (int i = 0; i < r32(game + 0x1408c); i++) {
        uint32_t p = party_ptr_idx(i);
        for (int k = 0; k < MAXSL; k++)
            s->v[n++] = vget(p + 21376, k);
        s->v[n++] = r32(p + 4);
        s->v[n++] = r32(p + 612);
        s->v[n++] = r32(p + 768);
        uint32_t b = (uint32_t)r32(p + 21376), e = (uint32_t)r32(p + 21380);
        for (uint32_t k = MAXSL; k < (e - b) / 8; k++)
            if (r64(b + 8 * k)) {
                s->v[n++] = (int64_t)k << 32 | (uint32_t)r64(b + 8 * k);
                break;
            }
    }
    for (int t = 0; t < NTROOP; t++)
        for (int k = 0; k < TSL; k++)
            s->v[n++] = vget((uint32_t)r32(game + 0x140d4) + 4040u * t + 4024, k);
    for (int f = 0; f < NFAC; f++)
        for (int k = 0; k < TSL; k++)
            s->v[n++] = vget((uint32_t)r32(game + 0x14120) + 3228u * f + 840, k);
    uint32_t gb = (uint32_t)r32(basic + 0x80c), ge = (uint32_t)r32(basic + 0x810);
    for (int g = 0; g < NGLOB + 64; g++)
        s->v[n++] = g < (int)((ge - gb) / 8) ? r64(gb + 8 * g) : 0;
    for (int r = 0; r < 128; r++)
        s->v[n++] = greg(r);
    for (int r = 0; r < 128 * 16; r++)
        s->v[n++] = r32(basic + 0xc18 + 4 * r);
    s->v[n++] = r32(seedv);
    s->v[n++] = r64(basic + 0x770); /* trigger result */
    s->n = n;
    for (int i = 0; i < NSREG; i++)
        snprintf(s->s[i], 128, "%s", h_charp(A(sreg(i))));
    /* the event log without engine error lines (an error the C run met before it stopped is posted
     * again by the bytecode that runs instead: counted, native >= reference) */
    s->evlen = 0;
    s->nerr = 0;
    for (const char *l = evlog; l < evlog + evlen;) {
        const char *e = memchr(l, '\n', evlog + evlen - l);
        int len = e ? (int)(e - l) + 1 : (int)(evlog + evlen - l);
        if (!strncmp(l, "err", 3))
            s->nerr++;
        else {
            memcpy(s->ev + s->evlen, l, len);
            s->evlen += len;
        }
        l += len;
    }
    s->ev[s->evlen] = 0;
}
static int same(const st_t *a, const st_t *b, const char *what) {
    if (a->n != b->n) {
        printf("%s: state size differs\n", what);
        return 0;
    }
    for (int i = 0; i < a->n; i++)
        if (a->v[i] != b->v[i]) {
            printf("%s: state word %d: ref %lld native %lld\n", what, i, (long long)a->v[i], (long long)b->v[i]);
            return 0;
        }
    for (int i = 0; i < NSREG; i++)
        if (strcmp(a->s[i], b->s[i])) {
            printf("%s: s%d ref \"%s\" native \"%s\"\n", what, i, a->s[i], b->s[i]);
            return 0;
        }
    if (a->evlen != b->evlen || memcmp(a->ev, b->ev, a->evlen)) {
        int i = 0, ls = 0;
        while (i < a->evlen && i < b->evlen && a->ev[i] == b->ev[i]) {
            if (a->ev[i] == '\n')
                ls = i + 1;
            i++;
        }
        printf("%s: event log differs at byte %d (lengths %d/%d)\n  ref:    %.120s\n  native: %.120s\n", what, i, a->evlen,
               b->evlen, a->ev + ls, b->ev + ls);
        return 0;
    }
    if (b->nerr < a->nerr) {
        printf("%s: engine errors ref %d native %d\n", what, a->nerr, b->nerr);
        return 0;
    }
    return 1;
}

static uint8_t *snap;
static uint32_t snap_bump;
static void save(void) {
    memcpy(snap, nh_arena, bump);
    snap_bump = bump;
}
static void restore(void) {
    memcpy(nh_arena, snap, snap_bump);
    bump = snap_bump;
}

/* scripts under test and their params: t troop, p party, c center, f faction, b 0/1 */
static const struct {
    const char *name, *ptypes;
    int calls;
} T[] = {
    { "party_calculate_and_set_nearby_friend_enemy_follower_strengths", "P", 25 },
    { "process_alarms", "", 3 },
    { "lord_get_home_center", "T", 25 },
    { "troop_get_family_relation_to_troop", "TT", 25 },
    { "get_kingdom_lady_social_determinants", "T", 25 },
    { "npc_decision_checklist_evaluate_enemy_center_for_attack", "tcfb", 25 },
    { "calculate_center_assailability_score", "tcf", 25 },
    { "find_total_prosperity_score", "c", 15 },
    { "party_calculate_strength", "pb", 25 },
    { "party_count_fit_for_battle", "p", 15 },
    { "party_get_ideal_size", "p", 15 },
    { "npc_decision_checklist_party_ai", "t", 30 },
    { "find_center_to_defend", "t", 15 },
    { "npc_decision_checklist_troop_follow_or_not", "t", 15 },
    { "troop_get_relation_with_troop", "tt", 15 },
    { "troop_get_player_relation", "t", 15 },
    { "diplomacy_faction_get_diplomatic_status_with_faction", "ff", 15 },
    { "npc_decision_checklist_peace_or_war", "fft", 25 },
    /* map time scripts */
    { "search_troop_prisoner_of_party", "S", 25 },
    { "get_closest_center", "p", 15 },
    { "get_troop_attached_party", "t", 15 },
    { "get_information_about_troops_position", "Sb", 25 },
    { "calculate_castle_prosperities_by_using_its_villages", "", 3 },
    { "count_parties_of_faction_and_party_type", "fy", 15 },
    { "party_count_fit_regulars", "p", 15 },
    { "faction_get_number_of_armies", "f", 15 },
    { "faction_recalculate_strength", "f", 15 },
    { "game_get_skill_modifier_for_troop", "tk", 25 },
    /* AI recalculation */
    { "find_center_to_attack_alt", "tfb", 6 },
    { "init_ai_calculation", "", 2 },
};
#define NT ((int)(sizeof(T) / sizeof(T[0])))
static int64_t param(char t) {
    switch (t) {
    case 'P': return rare_bad(ri(0, 3) ? ri(0, 230) : ri(15, 205), 100000);
    case 'T': return rare_bad(ri(0, 3) ? ri(194, 205) : ri(190, 470), -5);
    case 't':
        if (ri(0, 7) == 0)
            return gglob(115); /* $g_talk_troop */
        return rare_bad(ri(0, 3) ? ri(194, 360) : ri(0, 470), ri(0, 1) ? -1 : 600);
    case 'p': return rare_bad(ri(0, 2) ? ri(0, NPARTY - 1) : ri(21, 200), ri(0, 1) ? -1 : 100000);
    case 'c': return rare_bad(ri(21, 200), ri(0, 1) ? -1 : 300);
    case 'f': return rare_bad(ri(0, 3) ? ri(14, 21) : ri(0, NFAC - 1), 40);
    case 'S': { /* a troop of some party's stack (prisoner or not), now and then any troop */
        uint32_t pp = ref_party(ri(0, NPARTY - 1));
        if (pp && nstacks(pp) && ri(0, 4))
            return r32(stack_at(pp, ri(0, nstacks(pp) - 1)) + 4);
        return rare_bad(ri(0, 3) ? ri(194, 470) : ri(0, NTROOP - 1), ri(0, 1) ? -1 : 600);
    }
    case 'y': return ri(0, 3) ? 13 : ri(0, 14); /* party type (slot 0) */
    case 'k': return ri(0, 1) ? (int64_t)(ri(0, 2) == 0 ? 10 : ri(0, 1) ? 11 : 17) : ri(0, 41); /* skill */
    default: return ri(0, 1);
    }
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <Modules/Native> [rounds]\n", argv[0]);
        return 2;
    }
    int rounds = argc > 2 ? atoi(argv[2]) : 60;
    if (getenv("NSCR_ALARM")) /* debugging a hang under gdb */
        alarm((unsigned)atoi(getenv("NSCR_ALARM")));
    nh_arena = calloc(1, ARENA);
    snap = malloc(ARENA);
    bump = 64;
    if (scripts_txt(argv[1])) {
        fprintf(stderr, "cannot read scripts.txt\n");
        return 2;
    }
    world_end = bump;
    sid_ai_state = script_id("party_set_ai_state");
    sid_notif = script_id("add_notification_menu");
    sid_date = script_id("game_get_date_text");
    const char *only = getenv("NSCR_ONLY"); /* one script key prefix (test runs) */
    int fails = 0, runs = 0, natives = 0;
    long long per[NT] = { 0 }, nrun[NT] = { 0 };
    for (int round = 0; round < rounds; round++) {
        build_world();
        for (int vmode = 0; vmode < 2; vmode++) {
            nscr_host_setup(A(gvar), A(basic), A(smgr), A(flags), A(seedv), (void *)h_run_op, (void *)h_run_aux,
                            (void *)h_ensure, (void *)h_charp, (void *)h_sassign, vmode, NULL);
            for (int s = 0; s < NT; s++) {
                if (only && !strstr(T[s].name, only))
                    continue;
                int sid = script_id(T[s].name);
                if (getenv("NSCR_TRACE"))
                    fprintf(stderr, "round %d mode %d %s (arena %u KB)\n", round, vmode, T[s].name, bump >> 10);
                for (int c = 0; c < T[s].calls; c++) {
                    int64_t p[4];
                    int np = (int)strlen(T[s].ptypes);
                    for (int j = 0; j < np; j++)
                        p[j] = param(T[s].ptypes[j]);
                    uint8_t *blk = A(sc_scripts + 308u * sid + 152);
                    if (getenv("NSCR_TRACE"))
                        fprintf(stderr, "  call %d p %lld %lld %lld %lld\n", c, (long long)p[0], (long long)p[1],
                                (long long)p[2], (long long)p[3]);
                    save();
                    evlen = 0;
                    int depth = ri(1, 5), ctx = 0;
                    int r1 = h_run_aux(blk, ctx, depth, &np, p, 0);
                    if (getenv("NSCR_TRACE"))
                        fprintf(stderr, "  ref done\n");
                    capture(&S1);
                    restore();
                    evlen = 0;
                    int res = -1, r2;
                    nh_now += 1000;
                    int k = nscr_pre(blk, ctx, depth, &np, p, &res);
                    if (k == 1)
                        r2 = res;
                    else {
                        r2 = h_run_aux(blk, ctx, depth, &np, p, 0);
                        if (k == 2)
                            nscr_post(r2);
                    }
                    natives += k != 0;
                    per[s] += k != 0;
                    nrun[s]++;
                    capture(&S2);
                    runs++;
                    char what[200];
                    snprintf(what, sizeof(what), "round %d %s %s p %lld %lld %lld (pre %d)", round, vmode ? "verify" : "normal",
                             T[s].name, (long long)p[0], (long long)p[1], (long long)p[2], k);
                    if (r1 != r2) {
                        printf("%s: result ref %d native %d\n", what, r1, r2);
                        fails++;
                    } else if (!same(&S1, &S2, what))
                        fails++;
                    if (fails > 5)
                        goto out;
                    /* keep the state the run left (both equal): later calls see changed worlds */
                }
            }
            if (getenv("NSCR_REPORT")) {
                printf("-- round %d, %s mode:\n", round, vmode ? "verify" : "normal");
                nscr_host_report();
            }
        }
    }
out:
    nh_now += 61000000u;
    nscr_host_report(); /* the per-minute lines (stops, unverifiable reasons) */
    printf("nativescr_test: %d runs, %d intercepted, %d failures, %d verify mismatch lines\n", runs, natives, fails,
           nh_mismatches);
    for (int s = 0; s < NT; s++)
        if (nrun[s])
            printf("  %-56s %6lld calls, %6lld intercepted\n", T[s].name, nrun[s], per[s]);
    return fails || nh_mismatches ? 1 : 0;
}
