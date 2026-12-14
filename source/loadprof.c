/*
 * loadprof.c - [loadprof] mission load profile (measurement only, changes nothing).
 *
 * Window: from the start of Mission::setup_battle_scene (warband.c setup_scene_hook) to the first
 * swap after it (the moment the [load] mission line is printed). Inside the window:
 *   - about 50 engine functions of the setup (terrain passes, manifold, AI mesh, flora, shading,
 *     agents, shadows; addresses and prologues checked against the engine's disassembly) and the existing hooks
 *     (clear_all, G1, set_key, recompute, Trigger::tick, tick_entries, pump_number_to_entry,
 *     Mission::tick, create_material_instance, display, Render3DEnvironment) are timed on the game
 *     thread with a frame stack: inclusive time, own ("self") time = inclusive minus timed children,
 *     calls. After 512 timed calls a function is timed on 1 call of 8 (the rest are counted and
 *     estimated with the mean), so per-face/per-object functions stay cheap.
 *   - the same functions on other threads (tableau callback, static shadow build, rglScene::clear_all
 *     from the GL thread's directx calls) only add inclusive time.
 *   - lazymesh reloads (any thread): preads, bytes, malloc / pread / hash time, far-LOD meshes, size
 *     classes, and the setup phase (innermost timed function) on the game thread.
 *   - allocator calls of the game thread (malloc/new/free: count, 1 of 16 timed, spill share),
 *     rglMesh destructor (port part: m2m barrier and lazymesh_forget, and the engine's part).
 *   - GL thread totals: render_all, fill_buffers (with the lazy pre-scan), glGenerateMipmap and its
 *     glFinish, memgov gate wait. Card totals (engine reads, preads, writes) and script time.
 * At the end, on the game thread at the end of the game frame, one block of "[loadprof]" lines.
 * The window also closes if no [load] line is due (printed at once) or 120 game frames after the
 * setup without a swap.
 * Off: ux0:data/warband/noloadprof (nothing hooked, the probes elsewhere are a flag test).
 * Cost: a timed call is two sceKernelGetProcessTimeLow (~0.42 us each) plus the stack; measured once
 * at start ("[loadprof] on" line) and estimated per load in the first line.
 */
#include <stdint.h>
#include <string.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <so_util/so_util.h>
#include "bootcuts.h"
#include "hitch.h"
#include "loadprof.h"
#include "reimpl/io.h"

extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);
const char *vis_mission_site_id(const void *mission, int *idx); /* visitors.c */
extern volatile uint32_t lz_fb_us, lz_fb_scan_us, lz_fb_n;    /* lazymesh.c (GL thread) */
extern volatile uint32_t gov_gl_parked_us;                       /* perfgame2.c */
void pg2_ra_totals(uint32_t *us, uint32_t *n);                   /* perfgame2.c */
/* [loadprof] c48 line */
void lazymesh_c48_stats(uint32_t *listed, uint32_t *queued, uint32_t *read, uint32_t *read_kb, uint32_t *hit,
                        uint32_t *hit_kb, uint32_t *wait, uint32_t *wait_ms, uint32_t *skip, uint32_t *budget_kb,
                        const char **src, int *one_on, int *pf_state);
void warband_qc_stats(int *on, uint32_t *hit, uint32_t *miss, uint32_t *put, uint32_t *full, uint32_t *peak_kb,
                      uint32_t *oomflush);

#define NOW() sceKernelGetProcessTimeLow()

volatile int lp_win;
volatile uint32_t lp_gl_fin_n, lp_gl_fin_us, lp_gl_mip_n, lp_gl_mip_us;
static int lp_on;
static volatile SceUID lp_tid = -1;

/* ---- engine functions hooked here (offset, first two words, name, also timed on other threads) -- */
#define HOOKS(X)                                                                                \
    X(RCLEAR, 0x202c04, 0xE92D48F0, 0xE1A04000, "rscene_clear", 1)    /* rglScene::clear_all */      \
    X(PHYS, 0x1e85c0, 0xE5901000, 0xE3A02000, "physics_init", 0)      /* rglPhysicsManager::init */  \
    X(SCENEOBJ, 0x232c68, 0xE92D4FF0, 0xE24DDFD7, "scene_objects", 0) /* Site::load_scene_objects */ \
    X(ATMO, 0xd59ac, 0xE92D4FF0, 0xED2D8B10, "atmosphere", 0)                                       \
    X(MANSETUP, 0xdc644, 0xE92D4FF0, 0xED2D8B0C, "scene_manifold", 0) /* setup_scene_manifold */     \
    X(LIGHTS, 0xdcbe8, 0xE92D4FF0, 0xED2D8B10, "lights", 0)                                         \
    X(PAINT, 0x120d60, 0xE92D4FF0, 0xED2D8B02, "paint_read", 0)       /* Ground_paint_layer::read */ \
    X(TERRAIN, 0xdd4bc, 0xE92D4FF0, 0xED2D8B04, "build_terrain", 0)                                 \
    X(THEIGHT, 0x118a9c, 0xE92D4FF0, 0xED2D8B10, "t_height", 0)                                     \
    X(TTRACKS, 0x119270, 0xE92D4FF0, 0xED2D8B06, "t_tracks", 0)                                     \
    X(TSMOOTH, 0x119ba0, 0xE92D4FF0, 0xE59069FC, "t_smooth", 0)                                     \
    X(TNORMALS, 0x119d58, 0xE92D4FF0, 0xED2D8B08, "t_normals1", 0)                                  \
    X(TGTYPES, 0x11a2b0, 0xE92D4FF0, 0xED2D8B10, "t_ground_types", 0)                               \
    X(TSPLIT, 0x11a4a8, 0xE92D4FF0, 0xE24DD028, "t_split_sq", 0)                                    \
    X(TMARK, 0x11a8bc, 0xE92D4FF0, 0xE24DD020, "t_mark_sq", 0)                                      \
    X(TPAINT, 0x11af88, 0xE92D47F0, 0xE3510000, "t_paint", 0)                                       \
    X(TGRASS, 0x11b2fc, 0xE92D4FF0, 0xE24DD014, "t_grassiness", 0)                                  \
    X(TBORDER, 0x11b4f4, 0xE92D4FF0, 0xED2D8B02, "t_border", 0)                                     \
    X(TFLSPEC, 0x11bb3c, 0xE92D4BF0, 0xE1A09000, "t_flora_spec", 0)                                 \
    X(TFLORA, 0x11bd94, 0xE92D4FF0, 0xED2D8B10, "t_flora1", 0)                                      \
    X(TENT, 0x11cb18, 0xE92D4FF0, 0xED2D8B02, "t_entities", 0)                                      \
    X(SHMINIT, 0xe5ee4, 0xE92D4070, 0xE1A04000, "shadowmap_init", 0)                                \
    X(TMANIF, 0x11ce40, 0xE92D4FF0, 0xED2D8B0A, "t_build_manifold", 0)                              \
    X(TSUN, 0x11db44, 0xE92D4830, 0xE24DD050, "t_sunlight", 0)                                      \
    X(SITEMESH, 0xde4e0, 0xE92D4FF0, 0xE24DD014, "site_mesh", 0)                                    \
    X(AIREAD, 0xde648, 0xE92D4FF0, 0xED2D8B04, "ai_read", 0)                                        \
    X(AINEIGH, 0xdebec, 0xE92D4830, 0xE5901044, "ai_neighbours", 0)                                 \
    X(AIBUILD, 0xded48, 0xE92D4FF0, 0xED2D8B10, "ai_from_terrain", 0)                               \
    X(AISLOPE, 0xdf7a0, 0xE92D47F0, 0xED2D8B10, "ai_edge_slopes", 0)                                \
    X(AIINS, 0x116b5c, 0xE92D4FF0, 0xE24DD02C, "ai_insert_face", 0)                                 \
    X(ENTRY, 0xdfb40, 0xE92D4FF0, 0xED2D8B10, "entry_points", 0)                                    \
    X(XFLORA, 0xe0684, 0xE92D4010, 0xE24DD010, "extra_flora", 0)                                    \
    X(MOB, 0xe0730, 0xE92D4FF0, 0xED2D8B10, "mob_entities", 0)                                      \
    X(FIXVIS, 0xe3f6c, 0xE92D4FF0, 0xE24DD010, "fix_visibility", 0)                                 \
    X(FINAL, 0xe41bc, 0xE92D47F0, 0xE1A04000, "finalize_terrain", 0)                                \
    X(FMESH, 0x112864, 0xE92D4FF0, 0xED2D8B10, "f_final_meshes", 0)                                 \
    X(FFLORA, 0x113568, 0xE92D4FF0, 0xED2D8B08, "f_flora_meshes", 0)                                \
    X(FGRASS, 0x114440, 0xE92D4FF0, 0xED2D8B04, "f_grass_entities", 0)                              \
    X(SHFLORA, 0x10e55c, 0xE92D4FF0, 0xED2D8B10, "shade_flora_fin", 0)                              \
    X(FBODIES, 0x112730, 0xE92D4FF0, 0xE24DD014, "f_flora_bodies", 0)                               \
    X(SHOBJ, 0xe44a8, 0xE92D4FF0, 0xE24DD05C, "shade_objects", 0)                                   \
    X(SHSUB, 0xe4730, 0xE92D48F0, 0xE1A06000, "shade_sub_meshes", 0)                                \
    X(ADDAG, 0xf3898, 0xE92D4FF0, 0xE24DDFA7, "add_agent", 0)                                       \
    X(ADDAUX, 0xf6120, 0xE92D4FF0, 0xED2D8B06, "add_agent_aux", 0)                                  \
    X(CREATE, 0x108d3c, 0xE92D4FF0, 0xED2D8B0E, "create_agent", 0)                                  \
    X(EQUIP, 0xe6180, 0xE92D4FF0, 0xE24DD0AC, "equip_agent", 0)                                     \
    X(BSHAD, 0xe5d48, 0xE92D48F0, 0xE1A07000, "build_shadows", 0)                                   \
    X(SHSTAT, 0xe6014, 0xE92D41F0, 0xE24DD0A8, "shadows_static", 0)                                 \
    X(SHIMP, 0x25a7b0, 0xE92D4830, 0xED2D8B10, "shadows_static_imp", 1)                             \
    X(TABCB, 0x233f84, 0xE92D4FF0, 0xED2D8B02, "tableau_cb", 1)

#define X_ENUM(id, off, e0, e1, nm, oth) H_##id,
enum { HOOKS(X_ENUM) NH };
/* second call sites with their own bucket: return address (bl + 4) */
enum { A_NORMALS2, A_FLORA2, A_FLORA3, A_FLORA4, A_SHFLORA_SHD, NA };
#define BK_H(h) (LPB_EXT_N + (h))
#define BK_A(a) (LPB_EXT_N + NH + (a))
#define NB (LPB_EXT_N + NH + NA)

static const char *const ext_names[LPB_EXT_N] = {
    "setup_hook", "port_pre", "setup_battle_scene", "clear_hook", "mission_clear", "gov_g1", "trig_before",
    "set_key", "recompute1", "recompute2", "recompute", "gov_edges", "pump_entry", "tick_entries", "mtick_setup", "trig_after", "trigger",
    "matinst", "port_post", "rest_of_frame", "r3d_frame", "mtick", "display",
};
#define X_NAME(id, off, e0, e1, nm, oth) nm,
static const char *const h_names[NH] = { HOOKS(X_NAME) };
static const char *const a_names[NA] = { "t_normals2", "t_flora2", "t_flora3", "t_flora4", "shade_flora_shd" };
#define X_DEF(id, off, e0, e1, nm, oth) { off, { e0, e1 }, oth },
static const struct { uint32_t off; uint32_t ex[2]; uint8_t other; } hd[NH] = { HOOKS(X_DEF) };

static const char *bk_name(int b) {
    if (b < LPB_EXT_N)
        return ext_names[b];
    if (b < LPB_EXT_N + NH)
        return h_names[b - LPB_EXT_N];
    return a_names[b - LPB_EXT_N - NH];
}

/* ---- buckets and the game thread's frame stack --------------------------------------------- */
typedef struct {
    uint32_t n, timed, incl, self, active; /* incl/self: microseconds of the timed calls */
    uint32_t lz_n, lz_b, lz_us;            /* lazy reloads while this was the innermost frame */
    volatile uint32_t on, ous;             /* other threads: calls, inclusive microseconds */
} bk_t;
static bk_t bk[NB];

#define MAXD 48
#define TIMED_ALL 512 /* after this many timed calls: 1 of 8 */
typedef struct {
    uint16_t b, timed;
    uint32_t t0, child;
} fr_t;
static fr_t st[MAXD];
static int depth;
static uint32_t n_deep, n_tcalls, n_ucalls;

int lp_is_game(void) {
    return sceKernelGetThreadId() == lp_tid;
}

int lp_enter_slow(int b) {
    if (sceKernelGetThreadId() != lp_tid)
        return 0;
    if (depth >= MAXD) {
        n_deep++;
        return 0;
    }
    bk_t *k = &bk[b];
    k->n++;
    fr_t *f = &st[depth++];
    f->b = (uint16_t)b;
    f->child = 0;
    f->timed = k->timed < TIMED_ALL || (k->n & 7) == 0;
    k->active++;
    if (f->timed) {
        n_tcalls++;
        f->t0 = NOW();
    } else
        n_ucalls++;
    return depth;
}

void lp_leave_slow(int tok) {
    if (tok > depth || tok <= 0)
        return; /* already closed */
    while (depth > tok) /* not expected: inner frames left open */
        depth--;
    fr_t *f = &st[--depth];
    bk_t *k = &bk[f->b];
    k->active--;
    uint32_t el;
    if (f->timed) {
        el = NOW() - f->t0;
        k->timed++;
        if (!k->active)
            k->incl += el;
        k->self += el > f->child ? el - f->child : 0;
    } else
        el = k->timed ? k->incl / k->timed : 0; /* the parent's own time stays right on average */
    if (depth)
        st[depth - 1].child += el;
}

/* ---- generic hooks: 4 register words and 16 stack words forwarded as they are ------------------
 * (add_agent_aux has 19 argument words; reading the caller's extra stack words is harmless) */
#define W20P uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5, uint32_t a6,    \
             uint32_t a7, uint32_t a8, uint32_t a9, uint32_t a10, uint32_t a11, uint32_t a12, uint32_t a13, \
             uint32_t a14, uint32_t a15, uint32_t a16, uint32_t a17, uint32_t a18, uint32_t a19
#define W20A a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15, a16, a17, a18, a19
typedef uint64_t (*w20_fn)(W20P);
static w20_fn ho[NH];

static int alt_bucket(int h, uint32_t lr) {
    switch (h) {
    case H_TNORMALS:
        return lr == 0xde370 ? BK_A(A_NORMALS2) : BK_H(h);
    case H_TFLORA:
        return lr == 0xde3b0 ? BK_A(A_FLORA2) : lr == 0xde3c4 ? BK_A(A_FLORA3) : lr == 0xde3d8 ? BK_A(A_FLORA4) : BK_H(h);
    case H_SHFLORA:
        return lr == 0xe5dcc || lr == 0xe5e0c ? BK_A(A_SHFLORA_SHD) : BK_H(h);
    default:
        return BK_H(h);
    }
}

__attribute__((noinline)) static uint64_t lp_call(int h, uintptr_t lr, W20P) {
    if (sceKernelGetThreadId() == lp_tid) {
        int t = lp_enter_slow(alt_bucket(h, (uint32_t)(lr - so_mod.text_base)));
        uint64_t r = ho[h](W20A);
        lp_leave(t);
        return r;
    }
    if (!hd[h].other)
        return ho[h](W20A);
    uint32_t t0 = NOW();
    uint64_t r = ho[h](W20A);
    bk_t *k = &bk[BK_H(h)];
    __sync_fetch_and_add(&k->ous, NOW() - t0);
    __sync_fetch_and_add(&k->on, 1);
    return r;
}

#define X_HOOK(id, off, e0, e1, nm, oth)                                         \
    static uint64_t lph_##id(W20P) {                                             \
        if (!lp_win)                                                             \
            return ho[H_##id](W20A);                                             \
        return lp_call(H_##id, (uintptr_t)__builtin_return_address(0), W20A);    \
    }
HOOKS(X_HOOK)
#define X_FN(id, off, e0, e1, nm, oth) (uintptr_t)&lph_##id,
static const uintptr_t h_fn[NH] = { HOOKS(X_FN) };

/* ---- port counters ------------------------------------------------------------------------- */
typedef struct {
    uint32_t n, b, us;
} cnt_t;
static struct {
    cnt_t all, lod, other, sz[5];
    uint32_t pread_n, pread_us, malloc_us, hash_us;
} lz;
static struct {
    uint32_t n, kb_b, spill, timed, us;
} hp[LPH_N];
static uint32_t hp_calls;
static struct {
    uint32_t n, timed, bar_us, fgt_us, eng_us;
} dt;

void lp_lazy_note(uint32_t bytes, int lod, uint32_t us, uint32_t us_malloc, uint32_t us_pread, uint32_t n_pread,
                  uint32_t us_hash) {
    if (!lp_win)
        return;
    lz.all.n++;
    lz.all.b += bytes;
    lz.all.us += us;
    lz.pread_n += n_pread;
    lz.pread_us += us_pread;
    lz.malloc_us += us_malloc;
    lz.hash_us += us_hash;
    int s = bytes < 4096 ? 0 : bytes < 16384 ? 1 : bytes < 65536 ? 2 : bytes < 262144 ? 3 : 4;
    lz.sz[s].n++;
    lz.sz[s].b += bytes;
    lz.sz[s].us += us;
    if (lod) {
        lz.lod.n++;
        lz.lod.b += bytes;
        lz.lod.us += us;
    }
    if (!lp_is_game()) {
        lz.other.n++;
        lz.other.b += bytes;
        lz.other.us += us;
    } else if (depth > 0) {
        bk_t *k = &bk[st[depth - 1].b];
        k->lz_n++;
        k->lz_b += bytes;
        k->lz_us += us;
    }
}

void lp_dtor_note(int timed, uint32_t us_barrier, uint32_t us_forget, uint32_t us_engine) {
    if (!lp_win || !lp_is_game())
        return;
    dt.n++;
    if (timed) {
        dt.timed++;
        dt.bar_us += us_barrier;
        dt.fgt_us += us_forget;
        dt.eng_us += us_engine;
    }
}

int lp_heap_begin(uint32_t *t0) {
    if (!lp_win || sceKernelGetThreadId() != lp_tid)
        return 0;
    if ((++hp_calls & 15) == 0) {
        *t0 = NOW();
        return 2;
    }
    return 1;
}

void lp_heap_end(int s, uint32_t t0, int kind, uint32_t bytes, int spill) {
    if (!s)
        return;
    hp[kind].n++;
    hp[kind].kb_b += bytes;
    if (spill)
        hp[kind].spill++;
    if (s == 2) {
        hp[kind].timed++;
        hp[kind].us += NOW() - t0;
    }
}

/* ---- window --------------------------------------------------------------------------------- */
typedef struct {
    uint32_t rb, ru, pb, pu, wb, wu;
    uint32_t fb_us, fb_scan, fb_n, ra_us, ra_n, fin_n, fin_us, mip_n, mip_us, park_us;
    uint32_t sc_us, sc_n, st_us;
} snap_t;
static void take(snap_t *s) {
    s->rb = io_stats.b_read;
    s->ru = io_stats.us_read;
    s->pb = hz_pread_b;
    s->pu = hz_pread_us;
    s->wb = hz_write_b;
    s->wu = hz_write_us;
    s->fb_us = lz_fb_us;
    s->fb_scan = lz_fb_scan_us;
    s->fb_n = lz_fb_n;
    pg2_ra_totals(&s->ra_us, &s->ra_n);
    s->fin_n = lp_gl_fin_n;
    s->fin_us = lp_gl_fin_us;
    s->mip_n = lp_gl_mip_n;
    s->mip_us = lp_gl_mip_us;
    s->park_us = gov_gl_parked_us;
    s->sc_us = hz_us[HZ_SCRIPT];
    s->sc_n = hz_n[HZ_SCRIPT];
    s->st_us = hz_us[HZ_STRIG];
}
static snap_t s0, s1;
static SceInt64 t_open, t_setup_end, t_close;
static void *lp_mission;
static int root_tok, rest_tok, frames_after;
static volatile int setup_done, closing;
static volatile int lp_print; /* 1: window closed, block due */
static char close_why[24];
static unsigned pair_ns_t, pair_ns_u; /* bench: timed / counted-only probe call */
static unsigned n_hooked;
static uint32_t load_no;

static void lp_close(const char *why) {
    if (!lp_win || !__sync_bool_compare_and_swap(&closing, 0, 1))
        return;
    take(&s1);
    t_close = sceKernelGetProcessTimeWide();
    sceClibSnprintf(close_why, sizeof(close_why), "%s", why);
    __sync_synchronize();
    lp_win = 0;
    __sync_synchronize();
    lp_print = 1;
}

static void lp_report(void);
void lp_setup_begin(void *mission) {
    if (!lp_on)
        return;
    if (lp_win) /* a second setup before the first swap: the first block is printed now */
        lp_close("next setup");
    if (lp_print) {
        lp_print = 0;
        lp_report();
    }
    memset(bk, 0, sizeof(bk));
    memset(&lz, 0, sizeof(lz));
    memset(hp, 0, sizeof(hp));
    memset(&dt, 0, sizeof(dt));
    hp_calls = n_deep = n_tcalls = n_ucalls = 0;
    depth = 0;
    rest_tok = setup_done = frames_after = closing = 0;
    lp_print = 0;
    lp_mission = mission;
    lp_tid = sceKernelGetThreadId();
    take(&s0);
    t_open = sceKernelGetProcessTimeWide();
    __sync_synchronize();
    lp_win = 1;
    root_tok = lp_enter(LPB_SETUP);
}

void lp_setup_end(int load_line) {
    if (!lp_win)
        return;
    lp_leave(root_tok);
    root_tok = 0;
    t_setup_end = sceKernelGetProcessTimeWide();
    setup_done = 1;
    if (!load_line) {
        lp_close("no [load] line");
        return;
    }
    rest_tok = lp_enter(LPB_REST);
}

void lp_swap(void) {
    if (lp_win && setup_done)
        lp_close("first swap");
}

/* ---- printing ------------------------------------------------------------------------------- */
static uint32_t est(uint32_t us, uint32_t timed, uint32_t n) {
    return timed ? (uint32_t)((uint64_t)us * n / timed) : 0;
}
static uint32_t est_incl(const bk_t *k) {
    return est(k->incl, k->timed, k->n);
}
static uint32_t est_self(const bk_t *k) {
    return est(k->self, k->timed, k->n);
}

typedef struct {
    char b[900];
    int len;
    const char *head;
    int part;
} line_t;
static void ln_start(line_t *l, const char *head) {
    l->head = head;
    l->part = 0;
    l->len = sceClibSnprintf(l->b, sizeof(l->b), "[loadprof] %s:", head);
}
static void ln_flush(line_t *l) {
    sceClibPrintf("%s\n", l->b);
    l->part++;
    l->len = sceClibSnprintf(l->b, sizeof(l->b), "[loadprof] %s (%d):", l->head, l->part + 1);
}
static void ln_add(line_t *l, const char *item) {
    int n = (int)strlen(item);
    if (l->len + n + 2 >= (int)sizeof(l->b) - 8)
        ln_flush(l);
    l->len += sceClibSnprintf(l->b + l->len, sizeof(l->b) - l->len, " %s", item);
}

#define MS(us) ((unsigned)((us) + 500) / 1000)

static void lp_report(void) {
    char nm[48];
    int site = -1;
    const char *id = lp_mission ? vis_mission_site_id(lp_mission, &site) : NULL;
    unsigned k = 0;
    for (; id && k < sizeof(nm) - 1 && id[k] > ' ' && id[k] < 127; k++)
        nm[k] = id[k];
    if (!k)
        k = (unsigned)sceClibSnprintf(nm, sizeof(nm), "?");
    nm[k] = 0;
    load_no++;
    uint32_t setup_ms = (uint32_t)((t_setup_end - t_open) / 1000), win_ms = (uint32_t)((t_close - t_open) / 1000);
    uint32_t calls = 0;
    for (int b = 0; b < NB; b++)
        calls += bk[b].n;
    /* probe cost: frame stack calls + allocator probe (~60 ns a call, timed ones ~1 us) + destructor
     * and lazy timing (4 timer reads each) */
    uint64_t cost_ns = (uint64_t)n_tcalls * pair_ns_t + (uint64_t)n_ucalls * pair_ns_u +
                       (uint64_t)(hp[0].n + hp[1].n) * 60 + (uint64_t)(hp[0].timed + hp[1].timed) * 900 +
                       (uint64_t)dt.timed * 1700 + (uint64_t)lz.all.n * 5000;
    sceClibPrintf("[loadprof] #%u mission %s (site %d): %u ms = setup %u + first frame %u (closed at %s); game thread "
                  "%u probe calls (%u timed, %u too deep), probe cost ~%u ms; %u/%u hooks\n",
                  load_no, nm, site, win_ms, setup_ms, win_ms - setup_ms, close_why, calls, n_tcalls, n_deep,
                  (unsigned)(cost_ns / 1000000), n_hooked, (unsigned)NH);

    /* top own time */
    int idx[NB], m = 0;
    for (int b = 0; b < NB; b++)
        if (bk[b].n)
            idx[m++] = b;
    for (int a = 0; a < m; a++)
        for (int c = a + 1; c < m; c++)
            if (est_self(&bk[idx[c]]) > est_self(&bk[idx[a]])) {
                int t = idx[a];
                idx[a] = idx[c];
                idx[c] = t;
            }
    line_t l;
    char it[96];
    ln_start(&l, "top self ms (calls)");
    for (int a = 0; a < m && a < 18; a++) {
        const bk_t *q = &bk[idx[a]];
        sceClibSnprintf(it, sizeof(it), "%s %u (%u)%s", bk_name(idx[a]), MS(est_self(q)), q->n,
                        a + 1 < m && a < 17 ? " |" : "");
        ln_add(&l, it);
    }
    sceClibPrintf("%s\n", l.b);

    /* every bucket, in setup order: incl/self ms, calls (~ = sampled) */
    ln_start(&l, "all incl/self ms calls");
    for (int b = 0; b < NB; b++) {
        const bk_t *q = &bk[b];
        if (!q->n)
            continue;
        sceClibSnprintf(it, sizeof(it), "%s %u/%u %u%s,", bk_name(b), MS(est_incl(q)), MS(est_self(q)), q->n,
                        q->timed < q->n ? "~" : "");
        ln_add(&l, it);
    }
    sceClibPrintf("%s\n", l.b);

    /* lazy reloads */
    uint32_t rest = lz.all.us - lz.pread_us - lz.malloc_us - lz.hash_us;
    if ((int32_t)rest < 0)
        rest = 0;
    sceClibPrintf("[loadprof] lazy: %u meshes %u KB %u ms (pread %u calls %u ms = %u us each, malloc %u ms, hash %u ms, "
                  "rest %u ms) | far-LOD %u meshes %u KB %u ms | other threads %u meshes %u KB %u ms | size <4K %u/%u/%u, "
                  "<16K %u/%u/%u, <64K %u/%u/%u, <256K %u/%u/%u, >=256K %u/%u/%u (meshes/KB/ms)\n",
                  lz.all.n, lz.all.b >> 10, MS(lz.all.us), lz.pread_n, MS(lz.pread_us),
                  lz.pread_n ? lz.pread_us / lz.pread_n : 0, MS(lz.malloc_us), MS(lz.hash_us), MS(rest), lz.lod.n,
                  lz.lod.b >> 10, MS(lz.lod.us), lz.other.n, lz.other.b >> 10, MS(lz.other.us), lz.sz[0].n,
                  lz.sz[0].b >> 10, MS(lz.sz[0].us), lz.sz[1].n, lz.sz[1].b >> 10, MS(lz.sz[1].us), lz.sz[2].n,
                  lz.sz[2].b >> 10, MS(lz.sz[2].us), lz.sz[3].n, lz.sz[3].b >> 10, MS(lz.sz[3].us), lz.sz[4].n,
                  lz.sz[4].b >> 10, MS(lz.sz[4].us));
    if (lz.all.n) {
        m = 0;
        for (int b = 0; b < NB; b++)
            if (bk[b].lz_n)
                idx[m++] = b;
        for (int a = 0; a < m; a++)
            for (int c = a + 1; c < m; c++)
                if (bk[idx[c]].lz_us > bk[idx[a]].lz_us) {
                    int t = idx[a];
                    idx[a] = idx[c];
                    idx[c] = t;
                }
        ln_start(&l, "lazy by phase KB/ms/meshes");
        for (int a = 0; a < m && a < 14; a++) {
            const bk_t *q = &bk[idx[a]];
            sceClibSnprintf(it, sizeof(it), "%s %u/%u/%u%s", bk_name(idx[a]), q->lz_b >> 10, MS(q->lz_us), q->lz_n,
                            a + 1 < m && a < 13 ? " |" : "");
            ln_add(&l, it);
        }
        sceClibPrintf("%s\n", l.b);
    }

    /* allocator and mesh destructors (game thread) */
    sceClibPrintf("[loadprof] heap (game thread): alloc %u calls %u KB ~%u ms (%u in spill), free %u calls ~%u ms "
                  "(%u spill) | mesh dtor %u ~%u ms (m2m barrier ~%u, lazymesh_forget ~%u, engine ~%u)\n",
                  hp[LPH_ALLOC].n, hp[LPH_ALLOC].kb_b >> 10, MS(est(hp[LPH_ALLOC].us, hp[LPH_ALLOC].timed, hp[LPH_ALLOC].n)),
                  hp[LPH_ALLOC].spill, hp[LPH_FREE].n, MS(est(hp[LPH_FREE].us, hp[LPH_FREE].timed, hp[LPH_FREE].n)),
                  hp[LPH_FREE].spill, dt.n, MS(est(dt.bar_us + dt.fgt_us + dt.eng_us, dt.timed, dt.n)),
                  MS(est(dt.bar_us, dt.timed, dt.n)), MS(est(dt.fgt_us, dt.timed, dt.n)),
                  MS(est(dt.eng_us, dt.timed, dt.n)));

    /* one pread per mesh, prefetch worker (taken = reloads served without a read on the
     * calling thread), game thread small-block cache */
    {
        uint32_t li, qu, rd, rdk, hi, hik, wa, wams, sk, bkb, qh, qm, qp, qf, qpk, qo;
        const char *src;
        int one, pfs, qon;
        lazymesh_c48_stats(&li, &qu, &rd, &rdk, &hi, &hik, &wa, &wams, &sk, &bkb, &src, &one, &pfs);
        warband_qc_stats(&qon, &qh, &qm, &qp, &qf, &qpk, &qo);
        sceClibPrintf("[loadprof] c48: one pread per mesh %s | prefetch %s: list %s %u keys, %u lazy queued, read %u "
                      "(%u KB), taken %u (%u KB), waited %u times %u ms, skipped %u, budget max %u KB | qcache %s: "
                      "%u hits, %u misses, %u kept, %u full, peak %u KB, %u oom flushes\n",
                      one ? "on" : "off", pfs > 0 ? "on" : pfs < 0 ? "FAILED" : "off", src, li, qu, rd, rdk, hi, hik,
                      wa, wams, sk, bkb, qon ? "on" : "off", qh, qm, qp, qf, qpk, qo);
    }

    /* card, scripts, GL thread, other threads */
#define DL(f) (s1.f - s0.f)
    char oth[200];
    int ol = 0;
    oth[0] = 0;
    for (int b = 0; b < NB && ol < (int)sizeof(oth) - 48; b++)
        if (bk[b].on)
            ol += sceClibSnprintf(oth + ol, sizeof(oth) - ol, " %s %u ms (%u)", bk_name(b), MS(bk[b].ous), bk[b].on);
    sceClibPrintf("[loadprof] card: read %u KB %u ms, pread %u KB %u ms, write %u KB %u ms | script %u ms (%u runs), "
                  "simple triggers %u ms | GL thread: render_all %u ms (%u), fill_buffers %u ms (lazy scan %u, %u calls), "
                  "mipmap %u ms (%u, glFinish %u ms x%u), gov gate %u ms | other threads:%s\n",
                  DL(rb) >> 10, MS(DL(ru)), DL(pb) >> 10, MS(DL(pu)), DL(wb) >> 10, MS(DL(wu)), MS(DL(sc_us)), DL(sc_n),
                  MS(DL(st_us)), MS(DL(ra_us)), DL(ra_n), MS(DL(fb_us)), MS(DL(fb_scan)), DL(fb_n), MS(DL(mip_us)),
                  DL(mip_n), MS(DL(fin_us)), DL(fin_n), MS(DL(park_us)), ol ? oth : " none");
#undef DL
}

/* perfgame.c r3d_hook, end of every game frame (game thread) */
void loadprof_frame(void) {
    if (!lp_on)
        return;
    if (rest_tok && sceKernelGetThreadId() == lp_tid) {
        lp_leave(rest_tok);
        rest_tok = 0;
    }
    if (lp_win && setup_done && ++frames_after > 120)
        lp_close("120 frames, no swap");
    if (lp_print && !lp_win && depth == 0 && sceKernelGetThreadId() == lp_tid) {
        lp_print = 0;
        lp_report();
    }
}

/* ---- install (called last in so_patch, after every other hook) ------------------------------ */
void loadprof_patch(void) {
    if (port_flag("noloadprof")) {
        sceClibPrintf("[loadprof] off (noloadprof)\n");
        return;
    }
    for (int h = 0; h < NH; h++) {
        uintptr_t t = make_trampoline(so_mod.text_base + hd[h].off, h_fn[h], hd[h].ex);
        ho[h] = (w20_fn)t;
        if (t)
            n_hooked++;
        else
            sceClibPrintf("[loadprof] %s (0x%x) NOT hooked\n", h_names[h], (unsigned)hd[h].off);
    }
    /* what one probe call costs here (timed: two timer reads; counted only) */
    lp_tid = sceKernelGetThreadId();
    lp_win = 1;
    uint32_t t0 = NOW();
    for (int i = 0; i < 400; i++)
        lp_leave(lp_enter(LPB_R3D));
    uint32_t t1 = NOW();
    bk[LPB_R3D].timed = 1u << 30; /* from now 7 of 8 are counted only */
    for (int i = 0; i < 400; i++)
        lp_leave(lp_enter(LPB_R3D));
    uint32_t t2 = NOW();
    lp_win = 0;
    lp_tid = -1;
    pair_ns_t = (t1 - t0) * 1000 / 400;
    uint32_t mix = (t2 - t1) * 1000 / 400; /* 1/8 timed */
    pair_ns_u = mix > pair_ns_t / 8 ? (mix - pair_ns_t / 8) * 8 / 7 : 0;
    memset(bk, 0, sizeof(bk));
    depth = 0;
    n_tcalls = n_ucalls = 0;
    lp_on = 1;
    sceClibPrintf("[loadprof] on: %u/%u engine functions hooked; probe call %u ns timed, %u ns counted only\n",
                  n_hooked, (unsigned)NH, pair_ns_t, pair_ns_u);
}
