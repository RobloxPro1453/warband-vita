/*
 * perfmap.c - world map: two exact replacements on the map's per-frame path (mraymerge, trkfast).
 * Static map from the engine's disassembly.
 *
 * Every hook here is a BL call-site patch (8-byte veneer in the so_mod patch arena, the target of the
 * original BL checked first, pg2_patch_bl in perfgame2.c).
 *
 * 1. mraymerge (off: nomapmerge). handle_mouse merges the body vector of
 *    every grid cell on the cursor ray into one sorted list (sp+0x8308, count sp+0x8304, zeroed at
 *    0x3268b4), one merge_body_parts_with_exclusion 0xae7f8 call per cell; each call copies the whole
 *    list through a 32 KB stack temp, so the loop costs cells x N. Engine merge (0xae828..0xae8a4):
 *    every element v of the cell with (v->flags(+8) & mask) == 0 is emitted; an equal list element is
 *    consumed one for one; smaller list elements are emitted first; the list tail is appended. When the
 *    list starts empty and every cell's filtered sequence is strictly increasing (unsigned), the result
 *    after the last cell is by induction the strictly increasing union of all filtered cell elements.
 *    Here calls 1..n-1 only record the node (n = the grid point count the loop runs over, read after
 *    get_grid_points_on_ray 0x3268a4, count at caller sp+0x1050c = its 5th argument), and the n-th call
 *    builds that union in one pass (heap merge of the cell cursors), checking monotonicity on the way.
 *    Nothing runs between the merge calls but the loop's own point/grid reads, so the flags read later
 *    are the same values. Any cell that is not strictly increasing, a union over 8000, more than
 *    MM_CELLS cells, a list/count address that changes or a count not 0 at the first call: the real
 *    merges run for all recorded nodes in order (the list still empty), exactly as the engine would
 *    have run them. Test builds compared the fast list with the real merges on every ray.
 *
 * 2. trkfast (off: notrkfast). Game::update_tracks 0x32d318, called from
 *    Game::tick only when the map dt > 1e-8 (bl 0x32b2c8). C transcription:
 *      party = main party (id game+0x6c8, pool via the hash table game+2000; the engine's rgl_error
 *      path (id >= game+0x140a8) and an unknown id go to the engine function);
 *      s = Party::get_skill_level(party, 16)   [three calls in the engine: 0x32d51c, 0x32d678 and
 *          max_track_life 0x32f6d8, back to back on the same party; game_get_skill_modifier_for_troop
 *          (Native) has no RNG and writes only the trigger result with the same value each time]
 *      r = base(module_ini_options+0xa4) * ((float)s * 0.125f + 1.0f)
 *      h = fmodf(l2f(rgl_cur_msec[1]) / 100000.0f, 24.0f); night (!(h >= 4) || !(h < 20)): r *= 0.3f
 *      r2 = r * r; s == 0: r2 = -0.1f;  maxlife = (float)s + 8.0f
 *      pass 1, every track (92 B): age(+20) += dt; bit 29 of +24 clear and
 *              ((x-px)^2 + (y-py)^2) + (z-pz)^2 < r2: set bit 29
 *      pass 2, i = 0, last = n - 1: thr = maxlife * ((float)(16 | (u16(+26) & 15)) * 0.03125f);
 *              age > thr: memcpy(v[i], v[last], 92), last-- (v[i] tested again); else i++
 *      end = begin + (last + 1) * 92 only when (unsigned)last < (unsigned)(n - 1) (the engine keeps the
 *      size when every track expired, last = -1; kept here too).
 *    The C version runs both passes in one walk: a track is aged/marked just before its first test,
 *    and the track moved in from the end is aged/marked in place before it is copied, so every byte of
 *    the old [begin, end) ends up as the engine leaves it. Same float operations in the same order
 *    (this file: no fast-math, no contraction, no vectorisation), PLD 6 tracks ahead. The skill level
 *    is computed once only when nativescr's hash check found Native's game_get_skill_modifier_for_troop
 *    (key skillmod); otherwise the three calls stay. Test builds ran the C path on a scratch copy, then
 *    the engine function on the real vector, and compared size and bytes (host test:
 *    extras/scripts/c81_trk_test.sh).
 */
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <malloc.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <so_util/so_util.h>
#include "bootcuts.h"
#include "nativescr.h"
#pragma GCC optimize("no-fast-math")

extern so_module so_mod;
int pg2_patch_bl(uint32_t site, uint32_t target, uintptr_t fn); /* perfgame2.c */

#define PLD(a) __builtin_prefetch((const void *)(uintptr_t)(a))

static uintptr_t tb;

#define W12P uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5, uint32_t a6, \
             uint32_t a7, uint32_t a8, uint32_t a9, uint32_t a10, uint32_t a11
#define W12A a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11
typedef uint64_t (*w12_fn)(W12P);

static int mm_on, trk_on, trk_dedupe_ok;

/* ---- 1. handle_mouse terrain ray -------------------------------------------------------------- */
static w12_fn o_grid;
typedef void (*merge_fn)(const uint8_t *node, uint32_t mask, uint32_t *list, int32_t *n);
static merge_fn o_merge;

#define MM_CELLS 512
#define MM_MAX   8000
static int mm_state;       /* 1: the merges of this ray are being recorded */
static int mm_cnt, mm_k;   /* grid points (merge calls the loop makes), calls recorded */
static uint32_t mm_mask;
static uint32_t *mm_list;
static int32_t *mm_pn;
static const uint8_t *mm_node[MM_CELLS];

/* the real merges of the recorded nodes, in order (the list empty at the start, as the engine left it) */
static void mm_replay(int upto) {
    for (int k = 0; k < upto; k++)
        o_merge(mm_node[k], mm_mask, mm_list, mm_pn);
}

/* cursor over a cell's body vector: the next element with (flags & mask) == 0 */
typedef struct {
    const uint32_t *p, *e;
    uint32_t v;
} mm_cur;
static inline int mm_adv(mm_cur *c, uint32_t mask) {
    while (c->p < c->e) {
        uint32_t v = *c->p++;
        if (!(*(const volatile uint32_t *)(uintptr_t)(v + 8) & mask)) {
            c->v = v;
            return 1;
        }
    }
    return 0;
}

/* the union of all filtered cell elements, ascending, into out; -1 when a cell is not strictly
 * increasing or the union is over MM_MAX (then the engine's merges must run) */
static int mm_union(uint32_t *out) {
    static mm_cur cur[MM_CELLS];
    static uint16_t heap[MM_CELLS];
    int nh = 0;
    for (int k = 0; k < mm_cnt; k++) {
        const uint32_t *b = *(const uint32_t *const *)mm_node[k];
        const uint32_t *e = *(const uint32_t *const *)(mm_node[k] + 4);
        mm_cur *c = &cur[k];
        c->p = b;
        c->e = e;
        if (!mm_adv(c, mm_mask))
            continue;
        /* sift up */
        int i = nh++;
        while (i > 0) {
            int par = (i - 1) >> 1;
            if (cur[heap[par]].v <= c->v)
                break;
            heap[i] = heap[par];
            i = par;
        }
        heap[i] = (uint16_t)k;
    }
    int n = 0;
    uint32_t last = 0;
    while (nh) {
        mm_cur *c = &cur[heap[0]];
        uint32_t v = c->v;
        if (!n || v != last) {
            if (n == MM_MAX)
                return -1;
            out[n++] = v;
            last = v;
        }
        int top = heap[0];
        if (mm_adv(c, mm_mask)) {
            if (c->v <= v)
                return -1; /* cell not strictly increasing */
        } else {
            top = heap[--nh];
        }
        /* sift down from the root with element top */
        if (nh) {
            uint32_t tv = cur[top].v;
            int i = 0;
            for (;;) {
                int l = 2 * i + 1;
                if (l >= nh)
                    break;
                int r = l + 1, m = l;
                if (r < nh && cur[heap[r]].v < cur[heap[l]].v)
                    m = r;
                if (cur[heap[m]].v >= tv)
                    break;
                heap[i] = heap[m];
                i = m;
            }
            heap[i] = (uint16_t)top;
        }
    }
    return n;
}

static uint64_t pm_grid(W12P) {
    uint64_t r = o_grid(W12A);
    int32_t cnt = *(const int32_t *)a4;
    mm_state = mm_on && cnt >= 1 && cnt <= MM_CELLS;
    mm_cnt = cnt;
    mm_k = 0;
    return r;
}

/* the last cell's call: the union in one pass (or the engine's merges when it cannot be used) */
static void mm_finish(void) {
    int n = mm_union(mm_list);
    if (n >= 0)
        *mm_pn = n;
    else
        mm_replay(mm_cnt); /* the list is rewritten from index 0, *pn still 0: as the engine runs it */
}

static void pm_merge(const uint8_t *node, uint32_t mask, uint32_t *list, int32_t *pn) {
    if (mm_state) {
        if (mm_k == 0 && *pn != 0) {
            mm_state = 0; /* the engine zeroes it before the loop: not the expected state */
        } else if (mm_k > 0 && (mask != mm_mask || list != mm_list || pn != mm_pn)) {
            mm_state = 0; /* unexpected: the recorded merges run now, in order, then this one */
            mm_replay(mm_k);
        }
    }
    if (mm_state) {
        if (mm_k == 0) {
            mm_mask = mask;
            mm_list = list;
            mm_pn = pn;
        }
        mm_node[mm_k++] = node;
        if (mm_k < mm_cnt)
            return; /* deferred: nothing reads the list before the last cell */
        mm_state = 0;
        mm_finish();
    } else {
        o_merge(node, mask, list, pn);
    }
}

/* ---- 2. Game::update_tracks --------------------------------------------------------------------- */
#define G_PTAB  2000    /* party hash table: 10007 x {id, pool index} */
#define G_PAGES 0x1409c /* party slot pages */
#define G_PIDN  0x140a8 /* next party id (ids below it exist) */
#define G_MAINP 0x6c8   /* main party id */
#define G_TRK   0x14144 /* track vector begin/end */
#define SLOT_SZ 0x5d10

typedef int (*skill_fn)(const uint8_t *party, int skill);
typedef void (*trk_fn)(uint8_t *game, float dt);
static skill_fn f_skill;
static trk_fn f_trk;
static const uint8_t *trk_mio;          /* module_ini_options */
static const volatile int64_t *trk_time; /* rgl_cur_msec[1]: game time */

static inline uint32_t fbits(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}
static inline float bitsf(uint32_t u) {
    float f;
    memcpy(&f, &u, 4);
    return f;
}

/* the engine's id -> pool index lookup (Game::update_tracks 0x32d36c..0x32d3f8) */
static int plook(const uint8_t *g, uint32_t id) {
    const uint8_t *t = g + G_PTAB;
    if (id <= 10006u && *(const uint32_t *)(t + 8 * id) == id)
        return *(const int32_t *)(t + 8 * id + 4);
    uint32_t h = id % 10007u;
    if (*(const uint32_t *)(t + 8 * h) != id) {
        for (int n = 1;; n++) {
            h = (h + 79) % 10007u;
            if (*(const uint32_t *)(t + 8 * h) == id) {
                if (n >= 1000)
                    return -1;
                break;
            }
            if (n >= 1000)
                return -1;
        }
    }
    return *(const int32_t *)(t + 8 * h + 4);
}
static inline uint8_t *pat(const uint8_t *g, int idx) {
    const uintptr_t *pages = *(const uintptr_t *const *)(g + G_PAGES);
    return (uint8_t *)(pages[idx >> 4] + (uintptr_t)(idx & 15) * SLOT_SZ);
}

#include "trkcore.h" /* trk_p, trk_core: the fused walk (host test: extras/scripts/c81_trk_test.sh) */

/* 1 = done on [*b, *pe) (*pe updated as the engine would), 0 = not handled (nothing called or written) */
static int trk_c(uint8_t *g, float dt, uint8_t *b, uint8_t **pe) {
    uint8_t *e = *pe;
    uint32_t lim = *(const uint32_t *)(g + G_PIDN), mid = *(const uint32_t *)(g + G_MAINP);
    if (!(lim > mid) || (uintptr_t)(e - b) % TRK_SZ || e < b)
        return 0;
    int idx = plook(g, mid);
    if (idx < 0)
        return 0;
    const uint8_t *party = pat(g, idx);
    trk_p k;
    k.dt = dt;
    k.px = *(const float *)(party + 0x130);
    k.py = *(const float *)(party + 0x134);
    k.pz = *(const float *)(party + 0x138);
    float base = *(const float *)(trk_mio + 0xa4);
    int s1 = f_skill(party, 16);
    float hours = (float)*trk_time / 100000.0f;
    float r = base * ((float)s1 * 0.125f + 1.0f);
    float h = fmodf(hours, 24.0f);
    if (!(h >= 4.0f) || !(h < 20.0f))
        r = r * bitsf(0x3e99999au); /* 0.3f */
    float r2 = r * r;
    int s2 = trk_dedupe_ok ? s1 : f_skill(party, 16);
    if (s2 == 0)
        r2 = bitsf(0xbdcccccdu); /* -0.1f */
    k.r2 = r2;
    int s3 = trk_dedupe_ok ? s1 : f_skill(party, 16); /* max_track_life 0x32f5ec */
    float maxlife = (float)s3 + 8.0f;
    trk_core(b, pe, &k, maxlife);
    return 1;
}

void pmap_gtick(void);
static void trk_hook(uint8_t *g, float dt) {
    pmap_gtick(); /* the skill dedupe decision, once */
    uint8_t **vb = (uint8_t **)(g + G_TRK), **ve = (uint8_t **)(g + G_TRK + 4);
    if (trk_on && trk_c(g, dt, *vb, ve))
        return;
    f_trk(g, dt);
}

/* ---- install ----------------------------------------------------------------------------------- */
static int words_ok(const uint32_t (*w)[2], int n) {
    for (int i = 0; i < n; i++)
        if (*(const volatile uint32_t *)(tb + w[i][0]) != w[i][1])
            return 0;
    return 1;
}

void pmap_patch(void) {
    tb = so_mod.text_base;
    o_grid = (w12_fn)(tb + 0xae52c);
    o_merge = (merge_fn)(tb + 0xae7f8);
    f_skill = (skill_fn)(tb + 0x1c1258);
    f_trk = (trk_fn)(tb + 0x32d318);
    int failed = 0;
    mm_on = !port_flag("nomapmerge");
    trk_on = !port_flag("notrkfast");

    /* the merge loop's shape: n zeroed at 0x3268b4 (str r3, [r8, #68]), count from [r7, #516],
     * list sp+0x8308 and &n sp+0x8304 passed as r2/r3 */
    static const uint32_t mw[][2] = {
        { 0x3268a8, 0xe5975204 }, { 0x3268b4, 0xe5883044 }, { 0x3268d4, 0xe28eafc2 }, { 0x3268d8, 0xe2807fc1 },
        { 0x3268fc, 0xe1a0200a }, { 0x3268f4, 0xe1a03007 }, { 0x326904, 0xe1a01004 }, { 0x326910, 0xe2555001 },
        { 0x326918, 0x1afffff1 },
        /* merge itself: the loop and the tail as read (0xae828, 0xae850, 0xae8b4, 0xae8e8) */
        { 0xae828, 0xe79a5103 }, { 0xae830, 0xe1100001 }, { 0xae850, 0xe7980107 }, { 0xae858, 0x3a000008 },
        { 0xae85c, 0x0a00000a }, { 0xae8b4, 0xe1570004 }, { 0xae8e8, 0xe5896000 },
    };
    int grid_need = mm_on;
    if (mm_on && !words_ok(mw, (int)(sizeof(mw) / sizeof(mw[0])))) {
        sceClibPrintf("[c81] mraymerge off: handle_mouse / merge code differs\n");
        mm_on = 0;
        grid_need = 0;
    }
    int grid_ok = 0, merge_ok = 0;
    if (grid_need) {
        grid_ok = pg2_patch_bl(0x3268a4, 0xae52c, (uintptr_t)&pm_grid);
        merge_ok = grid_ok && pg2_patch_bl(0x326908, 0xae7f8, (uintptr_t)&pm_merge);
        if (!merge_ok) {
            mm_on = 0;
            failed++;
        }
    }
    /* update_tracks: literals and calls as transcribed above */
    static const uint32_t tw[][2] = {
        { 0x32d7f8, 0x00000a20 }, { 0x32d808, 0x00000c10 }, { 0x32d80c, 0x47c35000 }, { 0x32d810, 0x3e99999a },
        { 0x32d818, 0xbdcccccd }, { 0x32d81c, 0x3d000000 }, { 0x32d51c, 0xebfa4f4d }, { 0x32d678, 0xebfa4ef6 },
        { 0x32d710, 0xeb0007b5 }, { 0x32f6d8, 0xebfa46de }, { 0x32d534, 0xe1c000d8 }, { 0x32d440, 0xed92ca29 },
        { 0x32d5a0, 0xe59456c8 }, { 0x32d6c4, 0xe3110202 }, { 0x32d700, 0x43811202 }, { 0x32d760, 0xe7df221a },
        { 0x32d77c, 0xda000008 }, { 0x32d7cc, 0x2a000004 }, { 0x32f6e0, 0xeeb21a00 }, { 0x32d554, 0xeeb41a00 },
        { 0x32d550, 0xe34411c0 }, { 0x32d584, 0xba000003 }, { 0x32d594, 0x4a000001 },
    };
    uintptr_t got = tb + 0x3d7128;
    trk_mio = (const uint8_t *)so_symbol(&so_mod, "module_ini_options");
    uintptr_t cm = so_symbol(&so_mod, "rgl_cur_msec");
    trk_time = cm ? (const volatile int64_t *)(cm + 8) : NULL;
    int trk_need = trk_on;
    if (trk_need && (!trk_mio || !cm || *(uintptr_t *)(got + 0xa20) != (uintptr_t)trk_mio ||
                     *(uintptr_t *)(got + 0xc10) != cm || !words_ok(tw, (int)(sizeof(tw) / sizeof(tw[0]))))) {
        sceClibPrintf("[c81] trkfast off: update_tracks code / symbols differ\n");
        trk_on = 0;
        trk_need = 0;
    }
    if (trk_need && !pg2_patch_bl(0x32b2c8, 0x32d318, (uintptr_t)&trk_hook)) {
        trk_on = 0;
        failed++;
    }
    sceClibPrintf("[c81] mraymerge %s; trkfast %s (skill level once: decided at the first call)%s\n",
                  mm_on ? "on" : "off", trk_on ? "on" : "off", failed ? " (some sites failed)" : "");
}

/* trkfast's skill dedupe needs nativescr's hash check of game_get_skill_modifier_for_troop; it runs
 * once the module script table is seen, so the decision is taken (and logged) on the first frame
 * after that; until then the three calls stay */
void pmap_gtick(void) {
    static int decided;
    if (decided || !trk_on)
        return;
    int r = nscr_hash_ok("skillmod");
    if (r < 0)
        return; /* not checked yet */
    decided = 1;
    trk_dedupe_ok = r == 1;
    sceClibPrintf("[c81] trkfast: tracking skill level %s\n",
                  trk_dedupe_ok ? "computed once (Native skill modifier script)" : "three calls (script differs / not checked)");
}
