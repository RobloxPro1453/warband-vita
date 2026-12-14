/*
 * ptick.c - Party::tick hot spots on the world map (device log: Party::tick 16-19 ms per frame
 * for ~630 parties while game time runs, 4-5 ms paused; the AI calls explain only ~6 ms of it).
 * Static map of Party::tick 0x1cabb0..0x1cd5bc and its callees from the engine's disassembly.
 *
 * Every change here keeps the simulation bit for bit: same engine functions on the same inputs, same
 * float operations in the same order, same random number calls (none of them is touched). Off files
 * (test builds; release builds always on) in ux0:data/warband/:
 *
 *  1. noptpf   Prefetch pipeline. Party::tick reads ~20 cold cache lines of its 23.8 KB Party, then
 *              the entity, its meshes and every bone of its skeleton (set_factor below): pointer
 *              chasing, one miss after the other. Game::tick ticks the party slots in slot order
 *              (0x32b3bc..0x32b5f4: pages [game+0x1409c], slot = page[i>>4] + (i&15)*0x5d10, count
 *              [game+0x1408c], active when [slot+4] == 1). Before each Party::tick (hitch.c's hook) the
 *              slot index of `this` is found from the previous one, and with PLD (a hint: no fault, no
 *              change to memory): slot i+4 its Party lines, slot i+3 its entity lines, slot i+2 its
 *              skeleton and mesh vector lines, slot i+1 its bone and mesh lines. Every pointer read
 *              comes from an active slot at that moment (an active party's entity is always valid:
 *              Party::tick 0x1cac38 writes it unconditionally). Reads and PLDs only.
 *  2. noptsf   rglStrategic_entity::set_factor_for_all_meshes 0x203f94 (from Party::tick 0x1ccea8 for
 *              every party, visible or not) and rglSkeleton::set_factor_for_all_meshes 0x2046b4 in C:
 *              the same stores in the same order (mesh+0x144 = factor; mesh+0x30d = 0 when the
 *              material's +0xa4 & 0x700 == 0x700), with PLDs for all bones and meshes first so the
 *              misses overlap instead of coming one by one.
 *  3. noptquad Game::get_quad_at_point 0x1b197c in C. Hint path: the same edge test (the same four
 *              single precision operations per edge, NaN counts as inside as in the engine) without
 *              __modsi3 per edge ((i+1) % n for 0 <= i < n is i+1 or 0). Miss path: the same grid cell
 *              (same divisions and conversions), the same body scan with the virtual box_min/box_max
 *              read straight from the body when the vtable entries are rglBody_part::box_min/max
 *              (0xae3ec: this+0x24, 0xae3f4: this+0x34), PLD 4 bodies ahead, the same first-match
 *              order. A cell with any other body class, or with more candidates than the local list
 *              holds, goes to the engine function untouched (only plain reads were done before).
 *  4. noptmemo libm results memoised on the input bits at Party::tick's call sites: sinf 0x1ccd18 and
 *              cosf 0x1ccd24 (entity rotation, every party every frame), atan2f 0x1cb744 (direction,
 *              also at dt 0), per party slot; fmodf 0x1cb1f8 (night check: the same input for every
 *              party in a frame), one entry. A hit returns the bits the same newlib function returned
 *              for the same input bits; only finite inputs are memoised (no errno case), fmodf only
 *              with y != 0, atan2f not for (0, 0).
 *  5. nofastl2f __aeabi_l2f for the engine (dynlib.c): when the 64-bit value fits in 32 bits,
 *              vcvt.f32.s32 (round to nearest even, like libgcc's correctly rounded conversion);
 *              otherwise libgcc's.
 *  6. noptlabel label rebuild budget (visual only, see section 6): label-only calls of
 *              check_update_params (0x255 set, 0x254 clear) go to the engine for at most 8 parties per
 *              Game::tick, nearest to the camera / longest waiting first; hidden parties wait.
 *  7. nogqidx  sub-cell index for get_quad_at_point's miss path (section 3b), same candidates and order.
 *  8. novisc   Party::get_visible_parties in C (section 7), same parties in the same order.
 */
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <kubridge.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <so_util/so_util.h>
#include "bootcuts.h"
#include "ptick.h"
#ifdef VITA3K_BUILD
#define kuKernelCpuUnrestrictedMemcpy(d, s, n) sceClibMemcpy((d), (s), (n))
#endif
#pragma GCC optimize("no-fast-math")

extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);

#define NOW() sceKernelGetProcessTimeLow()
#define PLD(a) __builtin_prefetch((const void *)(uintptr_t)(a))

/* engine offsets (libMBExpMobile.so disassembly) */
#define G_PAGES   0x1409c /* Game: party slot pages (pointer array) */
#define G_NSLOT   0x1408c /* Game: slot count */
#define SLOT_SZ   0x5d10
#define P_ENT     0x5368  /* Party: rglStrategic_entity* */
#define E_LODS    0xf4
#define E_MESHES  0x100
#define E_SKEL    0x2b8
#define SK_MESHES 0x30
#define SK_LODS   0x3c
#define BONE_SZ   0x214
#define BONE_MESH 0x1e0
#define BONE_LODS 0x1ec
#define M_MAT     0x134
#define M_FACTOR  0x144
#define M_FLAG    0x30d
#define BG_GRID   0x763c  /* basic_game: map grid */
#define OFF_BMIN  0xae3ec /* rglBody_part::box_min */
#define OFF_BMAX  0xae3f4 /* rglBody_part::box_max */
#define PT_MAX    2048    /* memo slots */

static inline uintptr_t rdp(uintptr_t a) { return *(volatile uintptr_t *)a; }
static inline uint32_t rd32(uintptr_t a) { return *(volatile uint32_t *)a; }
static inline int32_t rdi(uintptr_t a) { return *(volatile int32_t *)a; }
static inline float rdf(uintptr_t a) { return *(volatile float *)a; }
static inline uint32_t fb(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}
static inline float bf(uint32_t u) {
    float f;
    memcpy(&f, &u, 4);
    return f;
}
static inline int finite_bits(uint32_t u) { return (u & 0x7f800000u) != 0x7f800000u; }

static int pf_on, sf_on, gq_on, memo_on, l2f_on = -1, lb_on;
static uintptr_t tb, bmin_fn, bmax_fn, basic_game;
static void lb_tick(void); /* label budget, per Game::tick */
static int gx_builds;      /* gqidx (section 3b): cells indexed in this Game::tick */
static uint32_t gx_tp;     /* gqidx: TPIDRURO (TLS register) of the thread running Game::tick */
static inline uint32_t read_tp(void) {
    uint32_t v;
    __asm__ volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(v));
    return v;
}


/* ---- 1. slot index of the current party, prefetch pipeline ----------------------------------- */
static uintptr_t g_game;
static int g_cur = -1;
int ptk_cur_idx = -1;

void ptk_gtick(uintptr_t game) {
    g_game = game;
    g_cur = -1;
    gx_builds = 0; /* gqidx: cells indexed per Game::tick, used only on this thread */
    gx_tp = read_tp();
    if (lb_on)
        lb_tick();
}

static inline uintptr_t slot_at(const uintptr_t *pages, int i) {
    return pages[i >> 4] + (uintptr_t)(i & 15) * SLOT_SZ;
}

static int find_idx(uintptr_t p, const uintptr_t *pages, int n) {
    int i = g_cur + 1, lim = g_cur + 1 + 256;
    if (lim > n)
        lim = n;
    for (; i < lim; i++)
        if (slot_at(pages, i) == p) {
            return i;
        }
    for (i = 0; i < n && i < 16384; i++)
        if (slot_at(pages, i) == p) {
            return i;
        }
    return -1;
}

static inline int slot_active(uintptr_t q) { return rdi(q + 4) == 1; }

static void prefetch_ahead(const uintptr_t *pages, int i, int n) {
    uintptr_t q;
    /* i+4: the Party lines Party::tick reads (0x0, 0x120..0x160, 0x1e0..0x320, 0x5320..0x53a0) */
    if (i + 4 < n) {
        q = slot_at(pages, i + 4);
        PLD(q);
        for (uintptr_t o = 0x120; o < 0x160; o += 32)
            PLD(q + o);
        for (uintptr_t o = 0x1e0; o < 0x320; o += 32)
            PLD(q + o);
        for (uintptr_t o = 0x5320; o < 0x53a0; o += 32)
            PLD(q + o);
    }
    /* i+3: entity lines (matrix 0x58..0x98, vectors 0xf4..0x104, visible 0x120, 0x29c, skeleton 0x2b8) */
    if (i + 3 < n) {
        q = slot_at(pages, i + 3);
        if (slot_active(q)) {
            uintptr_t e = rdp(q + P_ENT);
            if (e) {
                PLD(e);
                PLD(e + 0x40);
                PLD(e + 0x60);
                PLD(e + 0x80);
                PLD(e + 0xe0);
                PLD(e + 0x100);
                PLD(e + 0x120);
                PLD(e + 0x280);
                PLD(e + 0x2a0);
            }
        }
    }
    /* i+2: skeleton head, entity mesh vector */
    if (i + 2 < n) {
        q = slot_at(pages, i + 2);
        if (slot_active(q)) {
            uintptr_t e = rdp(q + P_ENT);
            if (e) {
                uintptr_t s = rdp(e + E_SKEL);
                if (s) {
                    PLD(s);
                    PLD(s + 0x20);
                    PLD(s + 0x40);
                }
                PLD(rdp(e + E_MESHES));
                PLD(rdp(e + E_LODS));
            }
        }
    }
    /* i+1: bones and meshes */
    if (i + 1 < n) {
        q = slot_at(pages, i + 1);
        if (slot_active(q)) {
            uintptr_t e = rdp(q + P_ENT);
            if (e) {
                uintptr_t mb = rdp(e + E_MESHES), me = rdp(e + E_MESHES + 4);
                for (int k = 0; mb < me && k < 16; mb += 4, k++) {
                    uintptr_t m = rdp(mb);
                    PLD(m + M_MAT);
                    PLD(m + M_FACTOR);
                }
                uintptr_t s = rdp(e + E_SKEL);
                if (s) {
                    int nb = rdi(s);
                    uintptr_t b = rdp(s + 4);
                    if (nb > 96)
                        nb = 96;
                    for (int k = 0; k < nb; k++, b += BONE_SZ) {
                        PLD(b + BONE_MESH);
                        PLD(b + BONE_MESH + 0x13);
                    }
                }
            }
        }
    }
}

void ptk_enter(uintptr_t party) {
    ptk_cur_idx = -1;
    uintptr_t g = g_game;
    if (!g || (!pf_on && !memo_on && !lb_on))
        return;
    int n = rdi(g + G_NSLOT);
    const uintptr_t *pages = (const uintptr_t *)rdp(g + G_PAGES);
    if (n <= 0 || !pages)
        return;
    int i = find_idx(party, pages, n);
    if (i < 0)
        return;
    g_cur = i;
    ptk_cur_idx = i;
    if (pf_on)
        prefetch_ahead(pages, i, n);
}

void ptk_leave(void) {
    ptk_cur_idx = -1;
}

int ptk_party_hook_wanted(void) {
    return pf_on || memo_on || lb_on;
}

/* ---- 6. label rebuild budget -------------------------------------------------------------------
 * Device log (world map, camera zoom/rotate): check_update_params 3.3-4.7 ms per frame with 45-65
 * slow paths, nearly all of them label rebuilds. Map_window::update_label_scale (0x333a94) sets
 * party+0x255 for every party with an entity, flag 0x400 (the centres) and not flag 0x80000
 * (0x333d78..0x333f14), on every zoom step; check_update_params then rebuilds each label:
 * get_total_counts_in_party_aux, rgl_snprintf, Game::set_info_mesh (rglFont::add_text) once or
 * twice, rglMesh::translate_vertices (0x1c9e70..0x1ca744), 50-60 us each.
 * Here, a call with only the label flag (0x255 set, 0x254 clear) is let through for at most LB_N
 * parties per Game::tick; the others return at once with the flag still set, so the engine rebuilds
 * them on a later tick. Parties with 0x254 set (compute_party_speed, 2 rand steps, then the label)
 * always go to the engine, so the speed path and the RNG sequence are unchanged.
 * Why the label path is visual only (engine disassembly):
 *  - its only store into the Party is 0x255 = 0 (0x1ca744); everything else goes to stack locals, the
 *    label mesh [party+0x538c] (set_info_mesh: vectors emptied, rglFont::add_text appends;
 *    translate_vertices: vertex/corner data, +0x191, dirty +0x210, bbox +0x2d8..) and heap blocks of
 *    temporary rglStrings;
 *  - its callees read game data only: get_total_counts_in_party_aux (0x1b0950) writes only through
 *    its 4 int& outputs (stack); Basic_game::subprocess_text_for_ru (0xb28d4) is `bx lr`;
 *  - no random numbers: the engine's rand is the inlined LCG (mla with 0x343fd, 0x269ec3); none of
 *    the 400 functions reachable from the label path (call closure of 0x1b0950, 0x76c44, 0x1b390c,
 *    0x11f068 and the rglString helpers) loads 0x343fd, and none calls the libc rand;
 *  - 0x255 is read only by check_update_params (0x1c9e64): its writers are Operation::run sites,
 *    Party::init, update_party_labels_of_faction, update_label_scale and check_update_params.
 * Order: a party whose opacity (+0x1e8, Party::tick's own visibility test 0x1cce2c: > 0.01) is 0
 * is not drawn, label included: it waits without taking budget (its flag stays set; once it fades
 * in it competes like the others). Visible ones: the slots picked at the start of this tick from
 * last tick's waiting list (nearest to the map camera, [[basic_game+0x763c]+0x324], the position
 * Party::tick 0x1cd440 compares its parties against; LB_OLD of the LB_N picks go to the longest
 * waiting, so a far label is never starved), then first come first served for what is left of
 * LB_N. With no waiting list (a single label change from a script or a menu) the first LB_N go at
 * once, as before. Off (test builds): noptlabel. */
#define LB_N     8
#define LB_OLD   2
#define LB_SLOTS 4096
#define LB_OLD_TICKS 30 /* a label waiting longer than this gets an LB_OLD pick */
static uint32_t lb_gen = 1;          /* Game::tick count (never 0) */
static uint32_t lb_sel[LB_SLOTS];    /* == lb_gen: picked for this tick */
static uint32_t lb_wait[LB_SLOTS];   /* tick its label started waiting (0: not waiting) */
static float lb_cd2[LB_SLOTS];       /* this tick's waiting list: camera distance^2 */
static uint16_t lb_ci[LB_SLOTS];     /* ... and slot index */
static int lb_nc, lb_nsel, lb_free_done;
static float lb_cam[3];
static int lb_cam_ok;

static void lb_tick(void) {
    uint32_t g = lb_gen + 1;
    lb_gen = g ? g : 1;
    lb_nsel = lb_free_done = 0;
    lb_cam_ok = 0;
    if (basic_game) {
        uintptr_t sc = rdp(basic_game + BG_GRID);
        if (sc) {
            lb_cam[0] = rdf(sc + 0x324);
            lb_cam[1] = rdf(sc + 0x328);
            lb_cam[2] = rdf(sc + 0x32c);
            lb_cam_ok = 1;
        }
    }
    int n = lb_nc;
    lb_nc = 0;
    if (!n)
        return;
    /* the longest waiting first (LB_OLD picks, only past LB_OLD_TICKS), then the nearest */
    for (int k = 0; k < LB_OLD && lb_nsel < LB_N; k++) {
        int best = -1;
        uint32_t bw = 0;
        for (int j = 0; j < n; j++) {
            uint32_t w = lb_wait[lb_ci[j]];
            if (lb_cd2[j] < 0.0f || !w || lb_gen - w <= LB_OLD_TICKS)
                continue;
            if (best < 0 || lb_gen - w > bw) {
                best = j;
                bw = lb_gen - w;
            }
        }
        if (best < 0)
            break;
        lb_sel[lb_ci[best]] = lb_gen;
        lb_cd2[best] = -1.0f;
        lb_nsel++;
    }
    while (lb_nsel < LB_N) {
        int best = -1;
        for (int j = 0; j < n; j++)
            if (lb_cd2[j] >= 0.0f && (best < 0 || lb_cd2[j] < lb_cd2[best]))
                best = j;
        if (best < 0)
            break;
        lb_sel[lb_ci[best]] = lb_gen;
        lb_cd2[best] = -1.0f;
        lb_nsel++;
    }
}

/* check_update_params with 0x254 clear and 0x255 set: 1 = rebuild now (engine), 0 = later */
static int lb_allow(uintptr_t p) {
    int i = ptk_cur_idx;
    if (!(rdf(p + 0x1e8) > bf(0x3c23d70a))) { /* 0.01f, the literal at 0x1cce8c; NaN: not drawn */
        return 0;
    }
    int ok_i = i >= 0 && i < LB_SLOTS;
    if (ok_i && lb_sel[i] == lb_gen) {
        lb_wait[i] = 0;
        return 1;
    }
    if (lb_free_done < LB_N - lb_nsel) {
        lb_free_done++;
        if (ok_i)
            lb_wait[i] = 0;
        return 1;
    }
    if (ok_i) {
        if (!lb_wait[i])
            lb_wait[i] = lb_gen;
        if (lb_nc < LB_SLOTS) {
            float d2 = 0.0f;
            if (lb_cam_ok) {
                float dx = lb_cam[0] - rdf(p + 0x130), dy = lb_cam[1] - rdf(p + 0x134), dz = lb_cam[2] - rdf(p + 0x138);
                d2 = dx * dx + dy * dy + dz * dz;
                if (!(d2 >= 0.0f) || d2 > 1e30f)
                    d2 = 1e30f;
            }
            lb_cd2[lb_nc] = d2;
            lb_ci[lb_nc] = (uint16_t)i;
            lb_nc++;
        }
    }
    return 0;
}

typedef void (*cup_fn)(uintptr_t);
static cup_fn cup_orig;
static int cup_depth;
/* Party::check_update_params 0x1c9cf4 (r0 = this, void): label budget */
static void cup_hook(uintptr_t p) {
    uint8_t f254 = *(volatile uint8_t *)(p + 0x254), f255 = *(volatile uint8_t *)(p + 0x255);
    if (!cup_depth && lb_on && !f254 && f255 && !lb_allow(p))
        return; /* label stays flagged: a later tick rebuilds it */
    cup_depth++;
    cup_orig(p);
    cup_depth--;
}

/* ---- 2. set_factor_for_all_meshes ------------------------------------------------------------ */
/* The factor is read from *f where the engine reads it: once per mesh in the entity,
 * entity LOD, skeleton and skeleton LOD loops (0x203fb4, 0x204028, 0x2046d4, 0x204748), once per
 * bone for that bone's meshes and LOD meshes (0x2047bc). So the result is the same even if f
 * pointed into a mesh this call writes. */
typedef const volatile uint32_t *sf_src;
static inline void sf_mesh(uintptr_t m, uint32_t f) {
    *(volatile uint32_t *)(m + M_FACTOR) = f;
    if ((rd32(rdp(m + M_MAT) + 0xa4) & 0x700) == 0x700)
        *(volatile uint8_t *)(m + M_FLAG) = 0;
}

/* a mesh vector [*vb, *(vb+4)): the end is read again after every mesh, as the engine does; the
 * factor is read from *src for every mesh */
static inline void sf_vec(uintptr_t vb, sf_src src) {
    uintptr_t p = rdp(vb);
    while (p < rdp(vb + 4)) {
        uintptr_t m = rdp(p);
        p += 4;
        sf_mesh(m, *src);
    }
}

/* a LOD group vector [*lb, *(lb+4)): group +0x70 count, mesh vector i at group + 12 i + 0x34 */
static inline void sf_lods(uintptr_t lb, sf_src src) {
    for (uintptr_t ip = rdp(lb); ip < rdp(lb + 4); ip += 4) {
        uintptr_t grp = rdp(ip);
        for (int i = 0; i < rdi(grp + 0x70); i++)
            sf_vec(grp + 12 * (uintptr_t)i + 0x34, src);
    }
}

static void sf_skel(uintptr_t s, sf_src f) {
    int nb = rdi(s);
    uintptr_t b = rdp(s + 4);
    for (int k = 0; k < nb && k < 128; k++, b += BONE_SZ) {
        PLD(b + BONE_MESH);
        PLD(b + BONE_MESH + 0x13);
    }
    sf_vec(s + SK_MESHES, f);
    sf_lods(s + SK_LODS, f);
    for (int k = 0; k < rdi(s); k++) {
        uintptr_t bone = rdp(s + 4) + (uintptr_t)k * BONE_SZ;
        const uint32_t fv = *f; /* 0x2047bc: once per bone */
        sf_vec(bone + BONE_MESH, &fv);
        sf_lods(bone + BONE_LODS, &fv);
    }
}

static void sf_c(uintptr_t e, sf_src f) {
    uintptr_t s = rdp(e + E_SKEL);
    if (s) {
        PLD(s);
        PLD(s + 0x20);
        PLD(s + 0x40);
    }
    for (uintptr_t p = rdp(e + E_MESHES), pe = rdp(e + E_MESHES + 4), k = 0; p < pe && k < 16; p += 4, k++) {
        uintptr_t m = rdp(p);
        PLD(m + M_MAT);
        PLD(m + M_FACTOR);
    }
    sf_vec(e + E_MESHES, f);
    sf_lods(e + E_LODS, f);
    s = rdp(e + E_SKEL);
    if (s)
        sf_skel(s, f);
}

static void (*sf_orig)(uintptr_t e, const uint32_t *f);
static void sf_hook(uintptr_t e, const uint32_t *f) {
    if (sf_on)
        sf_c(e, f);
    else
        sf_orig(e, f);
}

/* ---- 3. get_quad_at_point -------------------------------------------------------------------- */
#define GQ_NZ  0x3D23D70Au /* 0.04f, the engine's literal at 0x1b1be0 */
#define GQ_CAP 512

/* all edges i -> (i+1) % n: (b - a) x (p - a) < 0 means outside; the engine's operation order */
static int quad_inside(uintptr_t q, const float *p) {
    int n = rdi(q + 0x114);
    for (int i = 0; i < n; i++) {
        int j = i + 1 == n ? 0 : i + 1;
        float ax = rdf(q + 0x44 + 16 * (uintptr_t)i), ay = rdf(q + 0x48 + 16 * (uintptr_t)i);
        float bx = rdf(q + 0x44 + 16 * (uintptr_t)j), by = rdf(q + 0x48 + 16 * (uintptr_t)j);
        float px = p[0], py = p[1];
        float t1 = (bx - ax) * (py - ay);
        float t2 = (by - ay) * (px - ax);
        float c = t1 - t2;
        if (c < 0.0f)
            return 0;
    }
    return 1;
}

typedef uintptr_t (*gq_fn)(uintptr_t self, const float *p, uintptr_t hint);
static gq_fn gq_orig;

/* grid index: 0 when f <= 0, last when f >= last (ordered), else (int)f + 1 (NaN: vcvt gives 0) */
static inline int grid_ix(float f, int dims) {
    if (f <= 0.0f)
        return 0;
    int last = dims - 1;
    if (f >= (float)last)
        return last;
    if (f != f)
        return 1;
    return (int)f + 1;
}

/* the miss path's scan of one cell's body vector [b0, b1): 1 = answered in *res, 0 = engine */
static int gq_scan(uintptr_t b0, uintptr_t b1, const float *p, uintptr_t *res) {
    float px = p[0], py = p[1];
    uintptr_t cand[GQ_CAP];
    int nc = 0;
    if (b0 != b1) {
        uint32_t cnt = (uint32_t)((int32_t)(b1 - b0) >> 2);
        const uintptr_t *v = (const uintptr_t *)b0;
        for (uint32_t i = 0; i < cnt; i++) {
            if (i + 4 < cnt) {
                uintptr_t a = v[i + 4];
                PLD(a);
                PLD(a + 0x24);
                PLD(a + 0x3b);
            }
            uintptr_t b = v[i];
            if (rd32(b + 8) & 0x200100u)
                continue;
            uintptr_t vt = rdp(b);
            if (rdp(vt + 0x2c) != bmin_fn || rdp(vt + 0x30) != bmax_fn) {
                return 0;
            }
            float mnx = rdf(b + 0x24), mny = rdf(b + 0x28), mxx = rdf(b + 0x34), mxy = rdf(b + 0x38);
            if (mnx <= px && px <= mxx && mny <= py && py <= mxy) {
                if (nc == GQ_CAP) {
                    return 0;
                }
                cand[nc++] = b;
            }
        }
    }
    for (int k = 0; k < nc; k++) {
        uintptr_t c = cand[k];
        if (rdi(c + 4) < 0 || rdf(c + 0xcc) < bf(GQ_NZ))
            continue;
        if (quad_inside(c, p)) {
            *res = c;
            return 1;
        }
    }
    *res = 0;
    return 1;
}

/* ---- 3b. gqidx: order-preserving sub-cell index for the miss path -------------------------------
 * Device log: 20-25 misses per frame while time runs, each scanning the ~300 bodies of one grid cell
 * (box test on every body: one cache miss each), about 2.1-2.6 ms per frame. For a cell seen on a miss
 * (built lazily, at most GX_BUILDS per Game::tick) the bodies' boxes (+0x24/+0x34) are read once: the
 * union box [x0, x1] x [y0, y1] is split into GX_N x GX_N sub-rectangles with stored float bounds, and
 * each sub-rectangle gets the list of the vector indices (in vector order) of the bodies whose box
 * overlaps it (closed; a body is left out only when mxx < xs[sx] or mnx > xs[sx+1] or the same in y).
 * Query: the point is located in a sub-rectangle and confirmed with float compares against the stored
 * bounds (xs[sx] <= px <= xs[sx+1], the same in y; otherwise the full scan); a body left out has
 * mxx < xs[sx] <= px (or the like), so it fails the engine's box test (mnx <= px <= mxx, ...) at this
 * point; the bodies kept are scanned with exactly the full scan's tests (flags, vtable, box, then +4,
 * +0xcc, quad_inside) in the same order, so the candidate list and the first match are the same. A
 * point outside the union box is inside no body box: no candidate, result 0, as the full scan. A cell
 * is used only while its vector (begin, end and the sum of its body pointers) is the one indexed, all
 * its boxes were finite, every body had the rglQuad box functions (else the full scan, which then gives
 * the call to the engine as before) and it fits the arena; a new grid pointer drops the whole index.
 * Only on the thread that runs Game::tick (the index is plain game-thread state). Off: nogqidx. Test
 * builds ran the full scan too and compared. */
#define GX_N      8
#define GX_BUILDS 4
#define GX_ARENA  (192 * 1024) /* words: 768 KB, malloc'd at the first build */
#define GX_HDR    (4 + 2 * (GX_N + 1) + GX_N * GX_N + 1)
static int gx_on;
static uintptr_t gx_grid;
static int gx_nx, gx_ny, gx_builds;
static uint32_t *gx_map;   /* per cell ix * ny + iy: 0 not built, 1 not indexable, else arena word offset */
static uint32_t *gx_arena;
static uint32_t gx_used;

static uint32_t gx_sum(const uintptr_t *v, uint32_t cnt) {
    uint32_t h = cnt;
    for (uint32_t i = 0; i < cnt; i++)
        h = (h << 5 | h >> 27) ^ (uint32_t)v[i];
    return h;
}

static void gx_reset(uintptr_t grid) {
    free(gx_map);
    gx_map = NULL;
    gx_used = 0;
    gx_grid = grid;
    int nx = rdi(grid + 8), ny = rdi(grid + 0xc);
    if (nx <= 0 || ny <= 0 || nx > 1024 || ny > 1024 || nx * ny > 262144)
        return;
    gx_map = calloc((size_t)(nx * ny), sizeof(uint32_t));
    gx_nx = nx;
    gx_ny = ny;
}

/* mission setup (memgov_setup_begin, game thread): give the map index memory back for the
 * battle; the next map query rebuilds it (gx_grid 0 never matches a grid). */
void ptick_gqidx_release(void) {
    free(gx_map);
    gx_map = NULL;
    free(gx_arena);
    gx_arena = NULL;
    gx_used = 0;
    gx_grid = 0;
}

/* build the index of one cell; returns its arena word offset or GX_NONE (not indexable) */
#define GX_NONE 0xffffffffu
static uint32_t gx_build(uintptr_t b0, uintptr_t b1) {
    uint32_t cnt = (uint32_t)((int32_t)(b1 - b0) >> 2);
    const uintptr_t *v = (const uintptr_t *)b0;
    if (b1 < b0 || cnt == 0 || cnt > 65535)
        return GX_NONE;
    float x0 = 0, x1 = 0, y0 = 0, y1 = 0;
    for (uint32_t i = 0; i < cnt; i++) {
        uintptr_t b = v[i], vt = rdp(b);
        if (rdp(vt + 0x2c) != bmin_fn || rdp(vt + 0x30) != bmax_fn)
            return GX_NONE;
        float mnx = rdf(b + 0x24), mny = rdf(b + 0x28), mxx = rdf(b + 0x34), mxy = rdf(b + 0x38);
        if (!finite_bits(fb(mnx)) || !finite_bits(fb(mny)) || !finite_bits(fb(mxx)) || !finite_bits(fb(mxy)))
            return GX_NONE;
        if (!i || mnx < x0)
            x0 = mnx;
        if (!i || mxx > x1)
            x1 = mxx;
        if (!i || mny < y0)
            y0 = mny;
        if (!i || mxy > y1)
            y1 = mxy;
    }
    if (!(x0 <= x1) || !(y0 <= y1))
        return GX_NONE;
    if (!gx_arena) {
        gx_arena = malloc(GX_ARENA * sizeof(uint32_t));
        if (!gx_arena)
            return GX_NONE;
    }
    uint32_t off = gx_used, *r = gx_arena + off;
    if (off + GX_HDR + 64 > GX_ARENA)
        return GX_NONE;
    float *xs = (float *)(r + 4), *ys = xs + GX_N + 1;
    uint32_t *start = r + 4 + 2 * (GX_N + 1);
    uint16_t *list = (uint16_t *)(r + GX_HDR);
    uint32_t room = (GX_ARENA - off - GX_HDR) * 2, nl = 0;
    for (int k = 0; k <= GX_N; k++) {
        xs[k] = k == 0 ? x0 : k == GX_N ? x1 : x0 + (x1 - x0) * ((float)k / GX_N);
        ys[k] = k == 0 ? y0 : k == GX_N ? y1 : y0 + (y1 - y0) * ((float)k / GX_N);
    }
    for (int sx = 0; sx < GX_N; sx++)
        for (int sy = 0; sy < GX_N; sy++) {
            start[sx * GX_N + sy] = nl;
            float rx0 = xs[sx], rx1 = xs[sx + 1], ry0 = ys[sy], ry1 = ys[sy + 1];
            for (uint32_t i = 0; i < cnt; i++) {
                uintptr_t b = v[i];
                if (rdf(b + 0x34) < rx0 || rdf(b + 0x24) > rx1 || rdf(b + 0x38) < ry0 || rdf(b + 0x28) > ry1)
                    continue; /* cannot pass the box test at any point of this sub-rectangle */
                if (nl == room)
                    return GX_NONE;
                list[nl++] = (uint16_t)i;
            }
        }
    start[GX_N * GX_N] = nl;
    r[0] = (uint32_t)b0;
    r[1] = (uint32_t)b1;
    r[2] = gx_sum(v, cnt);
    r[3] = nl;
    gx_used = off + GX_HDR + (nl + 1) / 2;
    return off;
}

/* 1/0 like gq_scan, -1 = use the full scan */
static int gx_query(uintptr_t grid, int ix, int iy, uintptr_t b0, uintptr_t b1, const float *p, uintptr_t *res) {
    if (grid != gx_grid)
        gx_reset(grid);
    if (!gx_map || ix >= gx_nx || iy >= gx_ny || ix < 0 || iy < 0)
        return -1;
    uint32_t *m = &gx_map[ix * gx_ny + iy];
    uint32_t off = *m;
    if (off == 1)
        return -1;
    uint32_t cnt = (uint32_t)((int32_t)(b1 - b0) >> 2);
    const uintptr_t *v = (const uintptr_t *)b0;
    if (off) {
        uint32_t *r = gx_arena + off - 2; /* offsets are stored +2 so that 0 and 1 stay free */
        if (r[0] != (uint32_t)b0 || r[1] != (uint32_t)b1 || r[2] != gx_sum(v, cnt))
            off = 0; /* the cell changed: build again (the old record stays unused in the arena) */
    }
    if (!off) {
        if (gx_builds >= GX_BUILDS)
            return -1;
        gx_builds++;
        uint32_t o = gx_build(b0, b1);
        if (o == GX_NONE) {
            *m = 1;
            return -1;
        }
        off = o + 2;
        *m = off;
    }
    const uint32_t *r = gx_arena + off - 2;
    const float *xs = (const float *)(r + 4), *ys = xs + GX_N + 1;
    const uint32_t *start = r + 4 + 2 * (GX_N + 1);
    const uint16_t *list = (const uint16_t *)(r + GX_HDR);
    float px = p[0], py = p[1];
    if (!(px == px) || !(py == py))
        return -1;
    if (px < xs[0] || px > xs[GX_N] || py < ys[0] || py > ys[GX_N]) {
        *res = 0; /* inside no body box of this cell */
        return 1;
    }
    int sx = 0, sy = 0;
    float w = xs[GX_N] - xs[0], h = ys[GX_N] - ys[0];
    if (w > 0.0f) {
        float f = (px - xs[0]) / w * (float)GX_N;
        sx = f >= (float)(GX_N - 1) ? GX_N - 1 : f > 0.0f ? (int)f : 0;
    }
    if (h > 0.0f) {
        float f = (py - ys[0]) / h * (float)GX_N;
        sy = f >= (float)(GX_N - 1) ? GX_N - 1 : f > 0.0f ? (int)f : 0;
    }
    while (sx > 0 && px < xs[sx])
        sx--;
    while (sx < GX_N - 1 && px > xs[sx + 1])
        sx++;
    while (sy > 0 && py < ys[sy])
        sy--;
    while (sy < GX_N - 1 && py > ys[sy + 1])
        sy++;
    if (!(xs[sx] <= px && px <= xs[sx + 1] && ys[sy] <= py && py <= ys[sy + 1])) {
        return -1;
    }
    uint32_t k0 = start[sx * GX_N + sy], k1 = start[sx * GX_N + sy + 1];
    uintptr_t cand[GQ_CAP];
    int nc = 0;
    for (uint32_t k = k0; k < k1; k++) {
        if (k + 4 < k1) {
            uintptr_t a = v[list[k + 4]];
            PLD(a);
            PLD(a + 0x24);
            PLD(a + 0x3b);
        }
        uintptr_t b = v[list[k]];
        if (rd32(b + 8) & 0x200100u)
            continue;
        uintptr_t vt = rdp(b);
        if (rdp(vt + 0x2c) != bmin_fn || rdp(vt + 0x30) != bmax_fn)
            return -1; /* the full scan decides (engine) */
        float mnx = rdf(b + 0x24), mny = rdf(b + 0x28), mxx = rdf(b + 0x34), mxy = rdf(b + 0x38);
        if (mnx <= px && px <= mxx && mny <= py && py <= mxy) {
            if (nc == GQ_CAP)
                return -1;
            cand[nc++] = b;
        }
    }
    for (int k = 0; k < nc; k++) {
        uintptr_t c = cand[k];
        if (rdi(c + 4) < 0 || rdf(c + 0xcc) < bf(GQ_NZ))
            continue;
        if (quad_inside(c, p)) {
            *res = c;
            return 1;
        }
    }
    *res = 0;
    return 1;
}

/* 1 = answered in *res, 0 = give the call to the engine */
static int gq_c(const float *p, uintptr_t hint, uintptr_t *res) {
    if (hint && !(rdf(hint + 0xcc) < bf(GQ_NZ)) && quad_inside(hint, p)) {
        *res = hint;
        return 1;
    }
    uintptr_t grid = rdp(basic_game + BG_GRID);
    float px = p[0], py = p[1];
    int ix = grid_ix((px - rdf(grid + 0x10)) / rdf(grid + 0x20), rdi(grid + 8));
    int iy = grid_ix((py - rdf(grid + 0x14)) / rdf(grid + 0x24), rdi(grid + 0xc));
    uintptr_t node = rdp(rdp(grid + 0x28) + 4 * (uintptr_t)ix) + 36 * (uintptr_t)iy;
    uintptr_t b0 = rdp(node), b1 = rdp(node + 4);
    if (gx_on && gx_tp && read_tp() == gx_tp) {
        int r = gx_query(grid, ix, iy, b0, b1, p, res);
        if (r >= 0) {
            return r;
        }
    }
    return gq_scan(b0, b1, p, res);
}

static uintptr_t gq_hook(uintptr_t self, const float *p, uintptr_t hint) {
    uintptr_t r;
    if (!gq_on || !gq_c(p, hint, &r))
        r = gq_orig(self, p, hint);
    return r;
}

/* ---- 4. libm memo at Party::tick's call sites ------------------------------------------------- */
typedef struct {
    uint32_t sk, sv, ck, cv; /* sinf key/value, cosf key/value */
    uint32_t ay, ax, av;     /* atan2f keys/value */
    uint8_t has;             /* 1 sinf, 2 cosf, 4 atan2f */
    uint8_t pad[3];
} memo_t; /* 32 bytes, one cache line */
static memo_t memo[PT_MAX] __attribute__((aligned(32)));
static float (*volatile f_sinf)(float);
static float (*volatile f_cosf)(float);
static float (*volatile f_atan2f)(float, float);
static float (*volatile f_fmodf)(float, float);
static uint32_t fm_x, fm_y, fm_v;
static int fm_has;

#define MEMO_CHECK(got, expr) ((void)0)

float ptk_sinf(float x) {
    int i = ptk_cur_idx;
    uint32_t k = fb(x);
    if ((unsigned)i >= PT_MAX || !finite_bits(k))
        return f_sinf(x);
    memo_t *m = &memo[i];
    if ((m->has & 1) && m->sk == k) {
        MEMO_CHECK(m->sv, f_sinf(x));
        return bf(m->sv);
    }
    float r = f_sinf(x);
    m->sk = k;
    m->sv = fb(r);
    m->has |= 1;
    return r;
}

float ptk_cosf(float x) {
    int i = ptk_cur_idx;
    uint32_t k = fb(x);
    if ((unsigned)i >= PT_MAX || !finite_bits(k))
        return f_cosf(x);
    memo_t *m = &memo[i];
    if ((m->has & 2) && m->ck == k) {
        MEMO_CHECK(m->cv, f_cosf(x));
        return bf(m->cv);
    }
    float r = f_cosf(x);
    m->ck = k;
    m->cv = fb(r);
    m->has |= 2;
    return r;
}

float ptk_atan2f(float y, float x) {
    int i = ptk_cur_idx;
    uint32_t ky = fb(y), kx = fb(x);
    /* atan2f(+-0, +-0) may set errno in newlib's wrapper: never memoised */
    if ((unsigned)i >= PT_MAX || !finite_bits(ky) || !finite_bits(kx) || !((ky | kx) & 0x7fffffffu))
        return f_atan2f(y, x);
    memo_t *m = &memo[i];
    if ((m->has & 4) && m->ay == ky && m->ax == kx) {
        MEMO_CHECK(m->av, f_atan2f(y, x));
        return bf(m->av);
    }
    float r = f_atan2f(y, x);
    m->ay = ky;
    m->ax = kx;
    m->av = fb(r);
    m->has |= 4;
    return r;
}

float ptk_fmodf(float x, float y) {
    uint32_t kx = fb(x), ky = fb(y);
    if (!finite_bits(kx) || !finite_bits(ky) || !(ky & 0x7fffffffu))
        return f_fmodf(x, y);
    if (fm_has && fm_x == kx && fm_y == ky) {
        MEMO_CHECK(fm_v, f_fmodf(x, y));
        return bf(fm_v);
    }
    float r = f_fmodf(x, y);
    fm_x = kx;
    fm_y = ky;
    fm_v = fb(r);
    fm_has = 1;
    return r;
}

/* ---- 5. __aeabi_l2f ---------------------------------------------------------------------------- */
float ptk_l2f(long long v) {
    int32_t lo = (int32_t)v;
    if ((long long)lo == v) {
        return (float)lo; /* vcvt.f32.s32 */
    }
    return (float)v;
}

uintptr_t ptk_l2f_addr(void) {
    if (l2f_on < 0)
        l2f_on = !port_flag("nofastl2f");
    return l2f_on ? (uintptr_t)&ptk_l2f : 0;
}

/* ---- 7. Party::get_visible_parties in C (visc) ----------------------------------------------------
 * get_visible_parties(this, int *out, const int &max, int &count) 0x1c1e78..0x1c2744, called from
 * do_ai_behavior 0x1c3de4 (max 32), 0.45-0.5 ms a call, 6-9 calls a frame while time runs (device log:
 * 3.1-4.1 ms a frame). The engine (disassembly):
 *   count = 0; s = get_skill_level(this, 13);
 *   range = module_ini_options[+0xa0] * ((float)s * 0.1f + 1.0f);
 *   h = fmodf(l2f(rgl_cur_msec[1]) / 100000.0f, 24.0f); !(h >= 4) || !(h < 20): range *= 0.5f
 *   walk the party pool in slot order from the first active slot (next = lookup(id) + 1, the next active
 *   slot), stop at count >= max (loop head) or id >= game+0x140a8 (unsigned); per party skip when:
 *     +0x264 >= 0; flags +0x230 & 0x1080100; id == this id; class test (+0x5324, mask 0x83, below);
 *     id == main party (game+0x6c8) && game+0x14330 > 0.0f && game+0x14334 != 0; flags & 0x400;
 *     map event e = +0x208 >= 0: p = event table (game+0x7bc pages, 280 B) e +0xd8; when p < lim, p is
 *       found (lookup), its slot active and its +0x231 & 4: skip;
 *     +0x2c0 == 8; !(d < range) with d = sqrtf((dx*dx + dy*dy) + dz*dz), dx = party - this;
 *     factor = 1.0f unless +0x208 == -1: clamp(((float)foot + (float)(heroes + mounted) * 3.0f) * 0.02f
 *       + 0.4f) to [0, 1] over the stacks (+0x238, 32 B: +0 count, +4 troop; troop +584: 0x10 hero
 *       (counts 1), 0x400 mounted); !(d < range * factor);
 *   then the trigger result (basic_game+0x770, int64) = 1, script game_check_party_sees_party when its id
 *   (script_manager+0x80) is >= 0 (Native: -1, none), and with a nonzero trigger result out[count++] = id.
 * All of it reads only, except out, count and the trigger result. The C version walks the same slots in
 * the same order and tests the distance first (the other filters are pure reads, so the set that passes
 * is the same), with PLD 6 slots ahead. For every walked slot the hash table entry of its id must name
 * that slot (id <= 10006, game+2000+8*id = {id, slot}), so the engine's lookup walk is this walk; if not,
 * or the script id is >= 0, or max > 64, the engine function runs. Same float operations in the same
 * order, the engine's sqrtf (sqrtf_vfp), fmodf and l2f, get_skill_level called once as in the engine.
 * The trigger result is written once at the end when any party passed (same final value; nothing reads
 * it in between with no script). Off: novisc. Test builds ran the C version dry (local count and ids, no
 * trigger write), then the engine function (its result stays), and compared count, ids and the trigger
 * result. */
float sqrtf_vfp(float x); /* perfgame2.c: the engine's sqrtf import */
typedef void (*vis_fn)(uintptr_t self, int32_t *out, const int32_t *max, int32_t *count);
typedef int (*skill_fn)(uintptr_t party, int skill);
static vis_fn vis_orig;
static skill_fn vis_skill;
static int visc_on;
static uintptr_t vis_mio, vis_curgame, vis_smgr;
static const volatile int64_t *vis_time;
#define VIS_MAX 64

static int vis_plook(uintptr_t g, uint32_t id) { /* the engine's lookup: pool index, -1 unknown */
    uintptr_t t = g + 2000;
    if (id <= 10006u && rd32(t + 8 * id) == id)
        return rdi(t + 8 * id + 4);
    uint32_t h = id % 10007u;
    if (rd32(t + 8 * h) != id) {
        for (int n = 1;; n++) {
            h = (h + 79) % 10007u;
            if (rd32(t + 8 * h) == id) {
                if (n >= 1000)
                    return -1;
                break;
            }
            if (n >= 1000)
                return -1;
        }
    }
    return rdi(t + 8 * h + 4);
}

/* 1 = done: ids in out[0..*cnt), *any = a party passed (trigger result 1); 0 = give it to the engine
 * (then nothing was written; get_skill_level may have run, an engine call the engine repeats) */
static int vis_c(uintptr_t self, int32_t *out, const volatile int32_t *maxp, int32_t *cnt) {
    uintptr_t g = rdp(vis_curgame);
    if (rdi(vis_smgr + 0x80) >= 0 || *maxp > VIS_MAX)
        return 0;
    int s = vis_skill(self, 13);
    float hours = (float)*vis_time / 100000.0f;
    float range = rdf(vis_mio + 0xa0) * ((float)s * bf(0x3dcccccdu) + 1.0f);
    float h = fmodf(hours, 24.0f);
    if (!(h >= 4.0f) || !(h < 20.0f))
        range = range * 0.5f;
    int n = rdi(g + G_NSLOT);
    const uintptr_t *pages = (const uintptr_t *)rdp(g + G_PAGES);
    uint32_t lim = rd32(g + 0x140a8), main_id = rd32(g + 0x6c8);
    int hide = rdf(g + 0x14330) > 0.0f && rdi(g + 0x14334) != 0;
    uint32_t self_id = rd32(self + 8);
    int32_t tv = rdi(self + 0x5324);
    int t_in = (0x83 >> (tv & 7)) & 1, t7 = tv == 7;
    float tx = rdf(self + 0x130), ty = rdf(self + 0x134), tz = rdf(self + 0x138);
    uintptr_t ptab = g + 2000, evp = rdp(g + 0x7bc), troops = rdp(g + 0x140d4);
    int c = 0;
    for (int j = 0; j < n; j++) {
        if (j + 6 < n) {
            uintptr_t q = slot_at(pages, j + 6);
            PLD(q);
            PLD(q + 0x120);
        }
        uintptr_t p = slot_at(pages, j);
        if (rdi(p + 4) != 1)
            continue;
        uint32_t id = rd32(p + 8);
        if (id >= lim)
            break;
        if (id > 10006u || rd32(ptab + 8 * id) != id || rdi(ptab + 8 * id + 4) != j)
            return 0; /* the engine's id walk might not be this slot walk */
        if (c >= *maxp)
            break;
        float dx = rdf(p + 0x130) - tx, dy = rdf(p + 0x134) - ty, dz = rdf(p + 0x138) - tz;
        float d2 = dx * dx + dy * dy;
        d2 = d2 + dz * dz;
        float d = sqrtf_vfp(d2);
        if (!(d < range))
            continue;
        if (rdi(p + 0x264) >= 0)
            continue;
        uint32_t fl = rd32(p + 0x230);
        if (fl & 0x1080100u)
            continue;
        if (id == self_id)
            continue;
        int32_t v = rdi(p + 0x5324);
        int a = ((0x83 >> (v & 7)) & 1) ? v == 7 : 1;
        if (t_in ? a != t7 : !a)
            continue;
        if (id == main_id && hide)
            continue;
        if (fl & 0x400u)
            continue;
        int32_t e = rdi(p + 0x208);
        if (e >= 0) {
            uintptr_t ev = rdp(evp + 4 * (uintptr_t)(e >> 4)) + (uintptr_t)(e & 15) * 280;
            uint32_t q = rd32(ev + 0xd8);
            if (q < lim) {
                int qi = vis_plook(g, q);
                if (qi >= 0 && rdi(slot_at(pages, qi) + 4) == 1 && (*(volatile uint8_t *)(slot_at(pages, qi) + 0x231) & 4))
                    continue;
            }
        }
        if (rdi(p + 0x2c0) == 8)
            continue;
        float f = 1.0f;
        if (e == -1) {
            int ns = rdi(p + 0x244), hm = 0, foot = 0;
            uintptr_t st = rdp(p + 0x238);
            for (int k = 0; k < ns; k++, st += 32) {
                uint32_t tf = rd32(troops + (uintptr_t)rdi(st + 4) * 4040 + 584);
                if (tf & 0x10)
                    hm++;
                else if (tf & 0x400)
                    hm += rdi(st);
                else
                    foot += rdi(st);
            }
            f = (float)foot + (float)hm * 3.0f;
            f = f * bf(0x3ca3d70au); /* 0.02f */
            f = f + bf(0x3ecccccdu); /* 0.4f */
            if (f < 0.0f)
                f = 0.0f;
            else if (f >= 1.0f)
                f = 1.0f;
        }
        if (!(d < range * f))
            continue;
        out[c++] = (int32_t)id;
    }
    *cnt = c;
    return 1;
}

static void vis_main(uintptr_t self, int32_t *out, const int32_t *max, int32_t *count) {
    int32_t loc[VIS_MAX], lc = 0;
    if (visc_on && vis_c(self, loc, max, &lc)) {
        for (int i = 0; i < lc; i++)
            out[i] = loc[i];
        *count = lc;
        if (lc > 0)
            *(volatile int64_t *)(basic_game + 0x770) = 1;
        return;
    }
    vis_orig(self, out, max, count);
}

/* install: the literals and branches the transcription above relies on (engine disassembly) */
static int vis_install(void) {
    static const uint32_t w[][2] = {
        { 0x1c1e90, 0xe3a0100d }, { 0x1c1ea0, 0xebfffcec }, { 0x1c2198, 0x47c35000 }, { 0x1c219c, 0x3dcccccd },
        { 0x1c1ef4, 0xed911a28 }, { 0x1c1f18, 0xba000003 }, { 0x1c1f28, 0x4a000001 }, { 0x1c1f2c, 0xeeb60a00 },
        { 0x1c20f8, 0xe59b1264 }, { 0x1c210c, 0xe3401108 }, { 0x1c2108, 0xe3001100 }, { 0x1c2144, 0xe3a05083 },
        { 0x1c21a8, 0xe59016c8 }, { 0x1c21b8, 0xe3041330 }, { 0x1c21e8, 0xe3170b01 }, { 0x1c21f4, 0xe5b71208 },
        { 0x1c2200, 0xe59067bc }, { 0x1c220c, 0xe3a03f46 }, { 0x1c2218, 0xe59140d8 }, { 0x1c237c, 0xe5d00231 },
        { 0x1c2388, 0xe59b02c0 }, { 0x1c23d4, 0xebfa3cb7 }, { 0x1c23e4, 0x5a00008b }, { 0x1c23f8, 0xe3700001 },
        { 0x1c2450, 0xe5964248 }, { 0x1c2454, 0xe3140010 }, { 0x1c2460, 0xe3140b01 }, { 0x1c275c, 0x3ca3d70a },
        { 0x1c2760, 0x3ecccccd }, { 0x1c24c4, 0xaeb01a48 }, { 0x1c24d4, 0x5a00004f }, { 0x1c24fc, 0xe5802770 },
        { 0x1c2598, 0xe5900080 }, { 0x1c2744, 0x00215270 }, { 0x1c2748, 0x00000c10 }, { 0x1c274c, 0x00000a20 },
        { 0x1c2754, 0x00000e20 }, { 0x1c276c, 0x0000069c }, { 0x1c2774, 0x00000c38 }, { 0x1c2038, 0xaa0001be },
        { 0x1c2734, 0x3afffe3a }, { 0x1c26e8, 0xe1530002 }, { 0x1c1ff4, 0x2a0001cf },
    };
    uintptr_t got = tb + 0x3d7128, cm = so_symbol(&so_mod, "rgl_cur_msec");
    vis_mio = so_symbol(&so_mod, "module_ini_options");
    vis_curgame = so_symbol(&so_mod, "cur_game");
    vis_smgr = so_symbol(&so_mod, "script_manager");
    vis_time = cm ? (const volatile int64_t *)(cm + 8) : NULL;
    vis_skill = (skill_fn)(tb + 0x1c1258);
    int ok = vis_mio && vis_curgame && vis_smgr && cm && basic_game;
    for (unsigned i = 0; ok && i < sizeof(w) / sizeof(w[0]); i++)
        ok = rd32(tb + w[i][0]) == w[i][1];
    ok = ok && rdp(got + 0xc10) == cm && rdp(got + 0xa20) == vis_mio && rdp(got + 0xe20) == vis_curgame &&
         rdp(got + 0x69c) == basic_game && rdp(got + 0xc38) == vis_smgr;
    if (visc_on && !ok) {
        sceClibPrintf("[ptick] C81 visc off: get_visible_parties code / symbols differ\n");
        visc_on = 0;
    }
    if (!visc_on)
        return 0;
    static const uint32_t vx[2] = { 0xE92D4FF0, 0xED2D8B06 };
    vis_orig = (vis_fn)make_trampoline(tb + 0x1c1e78, (uintptr_t)&vis_main, vx);
    if (!vis_orig)
        visc_on = 0;
    return vis_orig != 0;
}

/* ---- install ----------------------------------------------------------------------------------- */
static uint32_t bl_to(uintptr_t at, uintptr_t to) {
    return 0xEB000000u | ((uint32_t)((int32_t)(to - (at + 8)) >> 2) & 0x00FFFFFFu);
}
static int bl_reach(uintptr_t at, uintptr_t to) {
    int32_t d = (int32_t)(to - (at + 8));
    return d >= -(32 << 20) && d < (32 << 20) && !(d & 3);
}
static uintptr_t bl_target(uintptr_t at) {
    uint32_t w = *(uint32_t *)at;
    if ((w & 0xFF000000u) != 0xEB000000u)
        return 0;
    return at + 8 + (uintptr_t)((int32_t)(w << 8) >> 6);
}

/* the BL at text+site must call the PLT stub of `sym` (checked against the PLT the other sites of
 * the same function use); it then calls fn through an 8-byte veneer in the patch arena */
static int patch_site(uint32_t site, uint32_t plt, uintptr_t fn) {
    uintptr_t at = tb + site;
    if (bl_target(at) != tb + plt || so_mod.patch_head + 8 > so_mod.patch_base + so_mod.patch_size)
        return 0;
    uint32_t *vn = (uint32_t *)so_mod.patch_head;
    if (!bl_reach(at, (uintptr_t)vn))
        return 0;
    so_mod.patch_head += 8;
    vn[0] = 0xE51FF004; /* ldr pc, [pc, #-4] */
    vn[1] = (uint32_t)fn;
    kuKernelFlushCaches(vn, 8);
    uint32_t w = bl_to(at, (uintptr_t)vn);
    kuKernelCpuUnrestrictedMemcpy((void *)at, &w, 4);
    kuKernelFlushCaches((void *)at, 4);
    return 1;
}

/* hitch.c hitch_patch, before Party::tick's hook decision; gtick_ok: Game::tick is hooked (ptk_gtick
 * runs every tick: the label budget's per-tick reset depends on it) */
void ptk_patch(int gtick_ok) {
    tb = so_mod.text_base;
    bmin_fn = tb + OFF_BMIN;
    bmax_fn = tb + OFF_BMAX;
    basic_game = so_symbol(&so_mod, "basic_game");
    pf_on = !port_flag("noptpf");
    sf_on = !port_flag("noptsf");
    gq_on = !port_flag("noptquad") && basic_game;
    memo_on = !port_flag("noptmemo");
    lb_on = gtick_ok && !port_flag("noptlabel");
    if (l2f_on < 0)
        l2f_on = !port_flag("nofastl2f");
    /* set_factor: hook when the C version is on */
    int sf_ok = 0, gq_ok = 0, memo_ok = 0;
    if (sf_on) {
        static const uint32_t sx[2] = { 0xE92D48F0, 0xE5902100 };
        sf_orig = (void *)make_trampoline(tb + 0x203f94, (uintptr_t)&sf_hook, sx);
        sf_ok = sf_orig != 0;
        if (!sf_ok)
            sf_on = 0;
    }
    if (gq_on) {
        static const uint32_t gx[2] = { 0xE92D4FF0, 0xE24DD02C };
        /* the vtable slots the C scan compares against (rglQuad: _ZTV7rglQuad + 8 + 0x2c / 0x30) */
        uintptr_t vt = so_symbol(&so_mod, "_ZTV7rglQuad");
        if (!vt || rdp(vt + 8 + 0x2c) != bmin_fn || rdp(vt + 8 + 0x30) != bmax_fn ||
            rd32(bmin_fn) != 0xE2800024 || rd32(bmax_fn) != 0xE2800034) {
            sceClibPrintf("[ptick] get_quad_at_point C off: rglQuad vtable / box_min check failed\n");
            gq_on = 0;
        }
        gq_orig = (gq_fn)make_trampoline(tb + 0x1b197c, (uintptr_t)&gq_hook, gx);
        gq_ok = gq_orig != 0;
        if (!gq_ok)
            gq_on = 0;
    }
    gx_on = gq_on && !port_flag("nogqidx");
    if (memo_on) {
        f_sinf = sinf;
        f_cosf = cosf;
        f_atan2f = atan2f;
        f_fmodf = fmodf;
        /* the PLT stubs the original BLs call */
        memo_ok = patch_site(0x1ccd18, 0x50ec0, (uintptr_t)&ptk_sinf);
        memo_ok += patch_site(0x1ccd24, 0x5113c, (uintptr_t)&ptk_cosf);
        memo_ok += patch_site(0x1cb744, 0x51cac, (uintptr_t)&ptk_atan2f);
        memo_ok += patch_site(0x1cb1f8, 0x512b0, (uintptr_t)&ptk_fmodf);
        if (!memo_ok)
            memo_on = 0;
    }
    /* check_update_params, for the label budget */
    if (lb_on) {
        static const uint32_t cx[2] = { 0xE92D4FF0, 0xE24DDFA5 }; /* push {r4-fp,lr}; sub sp,sp,#0x294 */
        /* the label path's shape: 0x255 read at 0x1c9e64, cleared at 0x1ca744, set after the speed */
        int site_ok = rd32(tb + 0x1c9e64) == 0xE5D90255 && rd32(tb + 0x1ca744) == 0xE5C90255 &&
                      rd32(tb + 0x1c9e54) == 0xE5C90255 && rd32(tb + 0x1c9d18) == 0xE5D90254;
        if (!site_ok) {
            sceClibPrintf("[ptick] C79 label budget off: check_update_params site mismatch\n");
            lb_on = 0;
        }
        if (lb_on)
            cup_orig = (cup_fn)make_trampoline(tb + 0x1c9cf4, (uintptr_t)&cup_hook, cx);
        if (!cup_orig)
            lb_on = 0;
    }
    /* get_visible_parties in C */
    visc_on = !port_flag("novisc");
    vis_install();
    sceClibPrintf("[ptick] C78: prefetch %s, set_factor %s, get_quad %s, libm memo %s (%d sites), l2f %s; C79 label "
                  "budget %s\n",
                  pf_on ? "on" : "off", sf_on ? "C" : "engine",
                  gq_on ? "C" : "engine", memo_on ? "on" : "off", memo_ok,
                  l2f_on ? "fast" : "libgcc", lb_on ? "8 labels per Game::tick, nearest/oldest first" : "off");
    sceClibPrintf("[c81] gqidx (get_quad sub-cell index, %dx%d) %s\n", GX_N, GX_N, gx_on ? "on" : "off");
    sceClibPrintf("[c81] visc (get_visible_parties in C) %s\n", visc_on ? "on" : "off");
}
