/*
 * perfgame2.c - finer game-thread probes and two scene-tick optimisations.
 *
 * Probes (three lines every 10 s after [gth], printed by perfgame_line on the GL thread):
 *   [gth2] simulation: the parts of Mission::tick and Agent::tick
 *   [gth3] rglScene::tick (mission scene): entity/skeleton tick, animation, grid re-plot, particles
 *   [gth4] display (rglWindow_manager::display) and the GL thread's rglRenderer::render_all
 * Format "name ms(calls)": ms per frame, inclusive (nested probes count in both), calls per frame.
 * Times are taken on 1 of 4 game frames (pg_sample, set in perfgame.c r3d_hook) and divided by
 * the sampled frames; calls are counted on every frame. "name n/fr" = count only (hot functions).
 * render_all is timed on every call (GL thread, a few calls per frame).
 *
 * Optimisations (both give the same values the engine computes):
 *  1. Grid re-plot (default on, A/B: ux0:data/warband/noreplot). rglStrategic_entity::re_plot_body
 *     always returns 1, so rglScene::tick unlinks every entity (props, trees, flora sets, terrain)
 *     from the scene grid and inserts it again every frame. The replacement computes the cells
 *     exactly as rglScene_map::insert_entity would and returns 0 when the entity's current cell
 *     list is already exactly that set (no skeleton, mission scene only). The set of entities in
 *     every cell stays identical; only the order inside a cell list can differ between skipped
 *     entities and re-plotted ones (agents and horses keep their order among themselves).
 *  2. Skeleton evaluation on a worker (default OFF, enable with ux0:data/warband/skelmt).
 *     Before the mission scene's rglScene::tick runs, every rglStrategic_entity skeleton that the
 *     tick would animate (not frozen, +0x70 == 0, no particle systems on its bones) gets the exact
 *     prefix of rglSkeleton::tick (tick_anim_channels, accumulate dt, setup_frames_dynamic),
 *     split between the game thread and one worker thread. These functions only write the
 *     skeleton's own bones/channels and read shared animation data; nothing else runs in that
 *     window. rglSkeleton::tick then returns at once for those skeletons (the remaining tail of the
 *     function only ticks bone particle systems, which these skeletons do not have).
 *
 * World map: the re-plot test and the idle particle skip also run in the world map scene's tick (off:
 * nomapreplot), and a one-entry fmodf memo sits at the particle tick's turbulence call (off: nopsfmod).
 * See pg2_mapscene_pre, pg2_psys_fmodf.
 *
 * Measurement only: ux0:data/warband/mtickspin busy-waits 3 ms at the end of Mission::tick
 * (perfgame.c). If fps stays the same and waitgl drops by ~3 ms, Mission::tick is not on the
 * critical path.
 */
#include <stdint.h>
#include "devflag.h" /* release build: switch files */
#include <string.h>
#include <stdlib.h>
#include <math.h> /* fmodf */
#include <malloc.h>
#include <pthread.h>
#include <psp2/kernel/threadmgr.h>
#include "hitch.h"
#include "strigspread.h"
#include "loadprof.h"
#include "nativescr.h"
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/clib.h>
#include <psp2/io/stat.h>
#include <psp2/io/fcntl.h>
#include <so_util/so_util.h>
#include "stallwd.h"
#include "bootcuts.h" /* port_flag */
#include <kubridge.h>  /* BL patch at the particle fmodf site */

/* number in a switch file (empty file or no digits = def); *exists = the file is there */
static int file_num(const char *path, int def, int *exists) {
#ifdef WARBAND_RELEASE
    (void)path; /* release: no switch files */
    *exists = 0;
    return def;
#endif
    SceIoStat st;
    *exists = sceIoGetstat(path, &st) >= 0;
    if (!*exists)
        return def;
    char b[16] = { 0 };
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0)
        return def;
    int n = sceIoRead(fd, b, sizeof(b) - 1);
    sceIoClose(fd);
    int v = 0, any = 0;
    for (int i = 0; i < n && b[i] >= '0' && b[i] <= '9'; i++) {
        v = v * 10 + (b[i] - '0');
        any = 1;
    }
    return any && v > 0 ? v : def;
}

/* the skeleton prefix and the cell test must round exactly like the engine (no fast-math) */
#pragma GCC optimize("no-fast-math")

extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);
void perfthr_wrap(void *(**start)(void *), void **param);

/* set by perfgame.c */
volatile int pg_sample;            /* this game frame is timed */
volatile uint32_t pg_sampled;      /* sampled frames so far */
volatile int pg_phase;             /* game thread: 0 other, 1 waitgl, 2 limiter, 3 Mission::tick, 4 display */
volatile uint32_t pg_disp_end;     /* sceKernelGetProcessTimeLow at the end of the last display() */
volatile uint32_t pg_mesh_render_n; /* lazymesh.c render_hook: rglMesh::render calls */

#define NOW() sceKernelGetProcessTimeLow()

/* TPIDRURO (user read-only thread register, the thread's TLS pointer); fmodf memo owner check */
static inline uint32_t read_tp(void) {
    uint32_t v;
    __asm__ volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(v));
    return v;
}
static volatile uint32_t psf_wk_tp; /* the skeleton worker's TPIDRURO (sk_worker) */

enum {
    /* [gth2] Mission::tick parts */
    P_TRIG, P_STRIG, P_RUNAUX, P_MISSILE, P_CLSN, P_MOBJ, P_TICK2, P_TCHAN, P_GROUPS, P_COUNTS, P_FADE,
    /* [gth2] Agent::tick parts */
    P_MOVE, P_COMBAT, P_MELEE, P_RANGED, P_BLOWS, P_AIINP, P_DYNAM, P_ORDER, P_CHANP, P_AIMERR, P_AIMOVE,
    /* [gth3] rglScene::tick */
    P_SCOTHER, P_SETICK, P_PRETICK, P_SKTICK, P_SFD_T, P_SFD_O, P_TAC, P_INSERT, P_GRIDINS, P_PSYS, P_EVALI,
    P_GQUAT, P_SKMT,
    /* [gth4] display, GL thread */
    P_WIDGET, P_SRENDER, P_SERENDER, P_SKRENDER, P_DEF_GPU, P_DEF_CPU, P_M2M, P_SHADOW, P_BSM, P_QUADS,
    P_MMR, P_ADDMESH, P_ENCL, P_RA,
    /* the same, counted only inside rglSkeleton::render */
    P_M2M_SK, P_MMR_SK, P_ADD_SK,
    P_N
};
volatile uint32_t pk_us[P_N], pk_n[P_N];
static uint32_t pk_us_last[P_N], pk_n_last[P_N];

/* ---- generic probes ------------------------------------------------------------------------
 * W12: forward 4 register words and 8 stack words as they are (functions with up to 12 argument
 * words; reading the caller's extra stack words is harmless). W4: functions with <= 4 words. */
#define W12P uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5, uint32_t a6, \
             uint32_t a7, uint32_t a8, uint32_t a9, uint32_t a10, uint32_t a11
#define W12A a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11
#define W4P uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3
#define W4A a0, a1, a2, a3

#ifdef WARBAND_RELEASE
/* release: the counting/timing-only probes are not installed */
#define PROBE_T(id)
#define PROBE_C4(id)
#define PROBE_C12(id)
#else
#define PROBE_T(id)                                                  \
    static uint64_t (*o_##id)(W12P);                                 \
    static uint64_t h_##id(W12P) {                                   \
        pk_n[id]++;                                                  \
        if (!pg_sample)                                              \
            return o_##id(W12A);                                     \
        uint32_t t0_ = NOW();                                        \
        uint64_t r_ = o_##id(W12A);                                  \
        pk_us[id] += NOW() - t0_;                                    \
        return r_;                                                   \
    }
#define PROBE_C4(id)                                                 \
    static uint64_t (*o_##id)(W4P);                                  \
    static uint64_t h_##id(W4P) {                                    \
        pk_n[id]++;                                                  \
        return o_##id(W4A);                                          \
    }
#define PROBE_C12(id)                                                \
    static uint64_t (*o_##id)(W12P);                                 \
    static uint64_t h_##id(W12P) {                                   \
        pk_n[id]++;                                                  \
        return o_##id(W12A);                                         \
    }
#endif

#ifndef WARBAND_RELEASE
/* Trigger::tick: [gth2] probe; the calls from Game::tick's loop over the module triggers
 * (triggers.txt, return 0x32ae40) are timed on every frame for the [hitch] line ("trig") */
static uintptr_t gtrig_ret;
static uint64_t (*o_P_TRIG)(W12P);
static uint64_t h_P_TRIG(W12P) {
    pk_n[P_TRIG]++;
    int g_ = (uintptr_t)__builtin_return_address(0) == gtrig_ret;
    if (lp_win) { /* [loadprof]: setup_battle_scene's two calls (0xd75d4, 0xdbbb0) apart */
        uintptr_t lr_ = (uintptr_t)__builtin_return_address(0) - so_mod.text_base;
        int lp_t = lp_enter(lr_ == 0xd75d8 ? LPB_TRIG_PRE : lr_ == 0xdbbb4 ? LPB_TRIG_END : LPB_TRIG);
        uint32_t t0_ = NOW();
        uint64_t r_ = o_P_TRIG(W12A);
        uint32_t d_ = NOW() - t0_;
        if (pg_sample)
            pk_us[P_TRIG] += d_;
        if (g_) {
            hz_us[HZ_TRIG] += d_;
            hz_n[HZ_TRIG]++;
        }
        lp_leave(lp_t);
        return r_;
    }
    if (!pg_sample && !g_)
        return o_P_TRIG(W12A);
    uint32_t t0_ = NOW();
    uint64_t r_ = o_P_TRIG(W12A);
    uint32_t d_ = NOW() - t0_;
    if (pg_sample)
        pk_us[P_TRIG] += d_;
    if (g_) {
        hz_us[HZ_TRIG] += d_;
        hz_n[HZ_TRIG]++;
    }
    return r_;
}
static int hz_strig_depth, hz_run_depth;
#endif
/* [hitch]: Simple_trigger_list::tick and Statement_block::run_aux are timed on every frame
 * (outermost call only; both nest), for hitch.c. The [gth2] sums stay 1-of-4-frame samples.
 * strigspread.c sees every Simple_trigger_list::tick and every run_aux called from it. */
static uint64_t (*o_P_STRIG)(W12P);
static uint64_t h_P_STRIG(W12P) {
#ifndef WARBAND_RELEASE
    pk_n[P_STRIG]++;
    uint32_t t0_ = NOW();
    hz_strig_depth++;
#endif
    int ss_ = ss_tick_enter((uint8_t *)a0, (int)a1, (uintptr_t)__builtin_return_address(0));
    uint64_t r_ = o_P_STRIG(W12A);
    ss_tick_leave(ss_);
#ifndef WARBAND_RELEASE
    hz_strig_depth--;
    uint32_t d_ = NOW() - t0_;
    if (pg_sample)
        pk_us[P_STRIG] += d_;
    if (!hz_strig_depth) {
        hz_us[HZ_STRIG] += d_;
        hz_n[HZ_STRIG]++;
    }
#endif
    return r_;
}
static uint64_t (*o_P_RUNAUX)(W12P);
static uint64_t h_P_RUNAUX(W12P) {
    uintptr_t ra_ = (uintptr_t)__builtin_return_address(0);
    /* a due simple trigger over the frame's budget is deferred (its stamp already restored) */
    if (ra_ == ss_ret_runaux && ss_ret_runaux && !ss_run_ok((uint8_t *)a0))
        return 0;
#ifndef WARBAND_RELEASE
    pk_n[P_RUNAUX]++;
#endif
    /* slow simple trigger profile (strigspread.c) */
    int sp_ = sp_on ? sp_enter((uint8_t *)a0, ra_) : 0;
    uint64_t r_;
    /* a call_script into a native module script runs as C (nativescr.c) */
    int ns_ = 0, nr_ = 0;
    if (nscr_ret_call && (ra_ == nscr_ret_call || ra_ == nscr_ret_game)) { /* + the engine's skill modifier call */
        ns_ = nscr_pre((uint8_t *)a0, (int)a1, (int)a2, (const int *)a3, (const int64_t *)a4, &nr_);
        if (ns_ == 1) {
            if (sp_)
                sp_leave(sp_);
            return (uint32_t)nr_;
        }
    }
#ifndef WARBAND_RELEASE
    if (hz_run_depth)
        r_ = o_P_RUNAUX(W12A);
    else {
        uint32_t t0_ = NOW();
        hz_run_depth = 1;
        r_ = o_P_RUNAUX(W12A);
        hz_run_depth = 0;
        hz_us[HZ_SCRIPT] += NOW() - t0_;
        hz_n[HZ_SCRIPT]++;
    }
#else
    r_ = o_P_RUNAUX(W12A); /* release: no [hitch] line, no script timing */
#endif
    if (ns_ == 2)
        nscr_post((int)(uint32_t)r_);
    if (sp_)
        sp_leave(sp_);
    return r_;
}
PROBE_T(P_MISSILE)
PROBE_T(P_CLSN)
PROBE_T(P_MOBJ)
/* Agent::tick2: probe; after each call from Mission::tick's tick2 loop the agent's skeleton may
 * be queued for the worker (skelearly, below) */
static void ske_after_tick2(uint8_t *ag);
static uintptr_t tick2_ret;
static uint64_t (*o_P_TICK2)(W12P);
#ifndef WARBAND_RELEASE
/* The release build has no skelearly (dev_file) and no [gth2] probe: the hook is not installed. */
static uint64_t h_P_TICK2(W12P) {
    pk_n[P_TICK2]++;
    uint64_t r;
    if (!pg_sample) {
        r = o_P_TICK2(W12A);
    } else {
        uint32_t t0_ = NOW();
        r = o_P_TICK2(W12A);
        pk_us[P_TICK2] += NOW() - t0_;
    }
    if ((uintptr_t)__builtin_return_address(0) == tick2_ret)
        ske_after_tick2((uint8_t *)a0);
    return r;
}
#endif
PROBE_T(P_TCHAN)
PROBE_T(P_GROUPS)
PROBE_T(P_COUNTS)
PROBE_T(P_FADE)
PROBE_T(P_MOVE)
PROBE_T(P_COMBAT)
PROBE_T(P_MELEE)
PROBE_T(P_RANGED)
PROBE_T(P_BLOWS)
PROBE_T(P_AIINP)
PROBE_T(P_DYNAM)
PROBE_T(P_ORDER)
PROBE_T(P_CHANP)
PROBE_T(P_AIMERR)
PROBE_T(P_AIMOVE)
PROBE_T(P_SETICK)
PROBE_C4(P_PRETICK)
PROBE_T(P_INSERT)
PROBE_C4(P_GRIDINS)
PROBE_C12(P_EVALI) /* has one stack argument */
PROBE_C4(P_GQUAT)
PROBE_T(P_WIDGET)
PROBE_T(P_SERENDER)
PROBE_T(P_SHADOW)
PROBE_T(P_BSM)
PROBE_T(P_QUADS)
PROBE_C4(P_ENCL)

/* game thread inside rglSkeleton::render (depth) */
volatile int pg_in_sk;
volatile uint32_t pg_mesh_render_sk_n; /* lazymesh.c render_hook, inside a skeleton */
static volatile uint32_t skb_skel, skb_bones, skb_att;
static uint32_t skb_skel_last, skb_bones_last, skb_att_last;

/* perfgame.c: rglMeta_mesh::render (already hooked there) and non-mission rglScene::tick */
void pg2_add(int which, uint32_t us) {
    int id = which ? P_SCOTHER : P_MMR;
    pk_us[id] += us;
    pk_n[id]++;
    if (!which && pg_in_sk) {
        pk_us[P_MMR_SK] += us;
        pk_n[P_MMR_SK]++;
    }
}
void pg2_count_mmr(void) {
    pk_n[P_MMR]++;
    if (pg_in_sk)
        pk_n[P_MMR_SK]++;
}

/* rglMesh::render_mesh_to_mesh (CPU batching). perfgame3.c does it in C (game thread part
 * only when the corner/face part is queued for the worker); the time here is the game thread's. */
int pg3_m2m(uint8_t *t, const uint8_t *src, const float *f);
static uint64_t (*o_P_M2M)(W12P);
#ifdef WARBAND_RELEASE
static uint64_t h_P_M2M(W12P) {
    if (!pg3_m2m((uint8_t *)a0, (const uint8_t *)a1, (const float *)a2))
        return o_P_M2M(W12A);
    return 0;
}
#else
static uint64_t h_P_M2M(W12P) {
    int in = pg_in_sk;
    pk_n[P_M2M]++;
    if (in)
        pk_n[P_M2M_SK]++;
    if (!pg_sample) {
        if (!pg3_m2m((uint8_t *)a0, (const uint8_t *)a1, (const float *)a2))
            return o_P_M2M(W12A);
        return 0;
    }
    uint32_t t0 = NOW();
    uint64_t r = 0;
    if (!pg3_m2m((uint8_t *)a0, (const uint8_t *)a1, (const float *)a2))
        r = o_P_M2M(W12A);
    uint32_t d = NOW() - t0;
    pk_us[P_M2M] += d;
    if (in)
        pk_us[P_M2M_SK] += d;
    return r;
}
/* rglRenderer::add_mesh_to_render ([gth4] count only) */
static uint64_t (*o_P_ADDMESH)(W4P);
static uint64_t h_P_ADDMESH(W4P) {
    pk_n[P_ADDMESH]++;
    if (pg_in_sk)
        pk_n[P_ADD_SK]++;
    return o_P_ADDMESH(W4A);
}
/* rglSkeleton::render(s, ctx, frame, q): in-skeleton accounting; on timed frames also the bones
 * that have something attached (the only ones whose transform_to_parent result is used) */
static uint64_t (*o_P_SKRENDER)(W4P);
static uint64_t h_P_SKRENDER(W4P) {
    pk_n[P_SKRENDER]++;
    pg_in_sk++;
    uint64_t r;
    if (!pg_sample) {
        r = o_P_SKRENDER(W4A);
    } else {
        const uint8_t *s = (const uint8_t *)a0;
        int nb = *(const int *)s, att = 0;
        const uint8_t *bones = *(uint8_t *const *)(s + 4);
        for (int i = 0; i < nb; i++) {
            const uint32_t *b = (const uint32_t *)(bones + i * 0x214 + 0x1e0);
            if (b[0] != b[1] || b[3] != b[4]) /* +0x1e0/+0x1e4 meshes, +0x1ec/+0x1f0 meta meshes */
                att++;
        }
        skb_skel++;
        skb_bones += nb;
        skb_att += att;
        uint32_t t0 = NOW();
        r = o_P_SKRENDER(W4A);
        pk_us[P_SKRENDER] += NOW() - t0;
    }
    pg_in_sk--;
    return r;
}
#endif

/* ---- rglSkeleton::setup_frames_dynamic: from rglSkeleton::tick or on demand ---------------- */
static void (*sfd_o)(uint8_t *skel);
static inline void pal_bones_changed(void);
/* a bone writer on a skeleton the worker may be evaluating: finish the queue first */
static int sk_active;
static void sk_barrier(const uint8_t *s, int which);
static void sfd_h(uint8_t *skel) {
    if (sk_active)
        sk_barrier(skel, 0);
    pal_bones_changed();
#ifndef WARBAND_RELEASE
    uintptr_t lr = (uintptr_t)__builtin_return_address(0) - so_mod.text_base;
    int id = lr == 0x209838 ? P_SFD_T : P_SFD_O;
    pk_n[id]++;
    if (!pg_sample) {
        sfd_o(skel);
        return;
    }
    uint32_t t0 = NOW();
    sfd_o(skel);
    pk_us[id] += NOW() - t0;
#else
    sfd_o(skel);
#endif
}

/* ---- rglSkeleton::freeze (writes bone frames; Agent::tick2 / end_rag_doll) ------------------ */
static void (*frz_o)(uint8_t *skel, uint32_t b);
static void frz_h(uint8_t *skel, uint32_t b) {
    if (sk_active)
        sk_barrier(skel, 0);
    pal_bones_changed();
    frz_o(skel, b);
}

/* ---- rglSkeleton::tick_anim_channels ------------------------------------------------------- */
static void (*tac_o)(uint8_t *skel, const float *dt);
static void tac_h(uint8_t *skel, const float *dt) {
    if (sk_active)
        sk_barrier(skel, 0);
    pal_bones_changed();
#ifndef WARBAND_RELEASE
    pk_n[P_TAC]++;
    if (!pg_sample) {
        tac_o(skel, dt);
        return;
    }
    uint32_t t0 = NOW();
    tac_o(skel, dt);
    pk_us[P_TAC] += NOW() - t0;
#else
    tac_o(skel, dt);
#endif
}

/* ---- rglSkeleton::deform_mesh_Imp(skeleton, mesh): GPU (matrices only) or CPU skinning -------- */
static volatile uint32_t def_corners;
static uint32_t def_corners_last;
static void (*def_o)(uint8_t *skel, uint8_t *mesh);
static int pal_try(uint8_t *s, uint8_t *mesh);  /* palette cache, below */
static volatile int pal_active;
static int pal_on; /* below */
static void def_h(uint8_t *skel, uint8_t *mesh) {
    /* the engine's own test (0x20a6e8): material +0x134 -> shader +0x14c -> flags +0xa0 < 0 */
    const uint8_t *mat = *(uint8_t **)(mesh + 0x134);
    const uint8_t *sh = mat ? *(uint8_t **)(mat + 0x14c) : 0;
    int gpu = sh && *(const int32_t *)(sh + 0xa0) < 0;
#ifndef WARBAND_RELEASE
    int id = gpu ? P_DEF_GPU : P_DEF_CPU;
    pk_n[id]++;
    uint32_t t0 = pg_sample ? NOW() : 0;
#endif
    if (!(gpu && pal_active && pal_on && pal_try(skel, mesh)))
        def_o(skel, mesh);
#ifndef WARBAND_RELEASE
    if (pg_sample)
        pk_us[id] += NOW() - t0;
    if (!gpu)
        def_corners += (*(uint32_t *)(mesh + 0x158) - *(uint32_t *)(mesh + 0x154)) / 72;
#endif
}

/* ---- rglRenderer::render_all (GL thread): duration, lag after display, game phase ------------- */
static volatile uint32_t ra_lag_us, ra_lag_n, ra_ph0[5], ra_ph1[5];
static uint32_t gl_postspin_us, gl_serialspin_us; /* glpostspin / glserialspin */
static uint32_t ra_lag_us_last, ra_lag_n_last, ra_ph0_last[5], ra_ph1_last[5];
static uint64_t (*ra_o)(W4P);
static uint64_t ra_h_body(W4P);
/* memgov.c gate: while gov_gl_hold is set the GL thread does not enter render_all (the only
 * caller of fill_buffers, which reads mesh vectors), so the game thread may free resident mesh data.
 * Dekker style: GL thread writes gov_gl_in then reads gov_gl_hold, the game thread writes
 * gov_gl_hold then reads gov_gl_in, full barriers between. Nested calls do not re-check. The game
 * thread gives up after a timeout and clears the hold, so a parked GL thread always moves on. */
volatile int gov_gl_hold, gov_gl_in, gov_gl_hooked;
volatile uint32_t gov_gl_parked_us;
extern volatile int memgov_tab_req; /* memgov.c */
void memgov_tab_free_gl(void);
void c87_glfree_gl(void); /* c87.c */
static volatile int gov_gl_owner = -1; /* thread inside the outermost render_all */
static int gov_gl_depth;               /* its nesting depth (that thread only) */
static uint64_t ra_h(W4P) {
    int me = sceKernelGetThreadId();
    if (gov_gl_owner == me && gov_gl_depth) { /* nested (tableau materials): no gate */
        gov_gl_depth++;
        uint64_t r_ = ra_h_body(W4A);
        gov_gl_depth--;
        return r_;
    }
    for (;;) {
        __sync_add_and_fetch(&gov_gl_in, 1);
        __sync_synchronize();
        if (!gov_gl_hold)
            break;
        __sync_sub_and_fetch(&gov_gl_in, 1);
        __sync_synchronize();
        uint32_t w0 = NOW();
        while (gov_gl_hold)
            sceKernelDelayThread(500);
        gov_gl_parked_us += NOW() - w0;
    }
    gov_gl_owner = me;
    gov_gl_depth = 1;
    if (memgov_tab_req) /* idle tableau RTs deleted here, on the GL thread (memgov.c) */
        memgov_tab_free_gl();
    c87_glfree_gl(); /* mesh buffers released at G1/G2 (c87.c), before this frame's fill_buffers */
    uint64_t r_ = ra_h_body(W4A);
    if (gov_gl_owner == me) {
        gov_gl_depth = 0;
        gov_gl_owner = -1;
    }
    __sync_synchronize();
    __sync_sub_and_fetch(&gov_gl_in, 1);
    return r_;
}
/* loadprof.c: render_all totals (monotonic) */
void pg2_ra_totals(uint32_t *us, uint32_t *n) {
    *us = pk_us[P_RA];
    *n = pk_n[P_RA];
}
static uint64_t ra_h_body(W4P) {
    int p0 = pg_phase;
    uint32_t t0 = NOW(), de = pg_disp_end;
    if (de && t0 - de < 200000) {
        ra_lag_us += t0 - de;
        ra_lag_n++;
    }
    uint64_t r = ra_o(W4A);
    if (gl_postspin_us) { /* measurement: is the GL post-serial part on the critical path? */
        uint32_t s0 = NOW();
        while (NOW() - s0 < gl_postspin_us)
            ;
    }
    pk_us[P_RA] += NOW() - t0;
    pk_n[P_RA]++;
    int p1 = pg_phase;
    ra_ph0[(unsigned)p0 < 5 ? p0 : 0]++;
    ra_ph1[(unsigned)p1 < 5 ? p1 : 0]++;
    return r;
}

/* ---- render_all's serial section (GL thread, every call): copy_from_rc, prepare_render_contexts;
 * fill_buffers is timed in lazymesh.c's hook (record pre-scan and the engine function apart) ---------- */
static volatile uint32_t rs_cp_us, rs_cp_n, rs_pr_us, rs_pr_n;
static uint32_t rs_cp_us_last, rs_cp_n_last, rs_pr_us_last, rs_pr_n_last;
extern volatile uint32_t lz_fb_us, lz_fb_scan_us, lz_fb_n, lz_fb_recs;
static uint32_t lz_fb_us_last, lz_fb_scan_us_last, lz_fb_n_last, lz_fb_recs_last;
static uint64_t (*cprc_o)(W4P);
static uint64_t cprc_h(W4P) {
    uint32_t t0 = NOW();
    uint64_t r = cprc_o(W4A);
    rs_cp_us += NOW() - t0;
    rs_cp_n++;
    return r;
}
static uint64_t (*prc_o)(W4P);
static uint64_t prc_h(W4P) {
    uint32_t t0 = NOW();
    uint64_t r = prc_o(W4A);
    rs_pr_us += NOW() - t0;
    rs_pr_n++;
    return r;
}

/* ---- rglScene_map::get_entities_near_box scratch vectors ----------------------------------
 * Its two callers (Agent::do_dynamics_with_agents 0x92074, Agent::do_ai_movement 0x662cc) pass a
 * fresh std::vector<rglEntity*> (begin = end = cap = 0, stored at 0x9205c / 0x662ac) and delete
 * its buffer before returning (0x93800 / 0x66454, via _ZdlPv -> free_warband). push_back grew it
 * 1, 2, 4, 8 ... through _M_emplace_back_aux: ceil(log2 k)+1 malloc/free pairs per query, 107
 * queries a frame at 53v53. Here an empty vector gets a 512-entry static buffer (free_warband
 * ignores it and releases the slot); a longer result makes _M_emplace_back_aux allocate and
 * "free" the scratch as usual. Same entities, same sort and unique: identical result.
 * Off: ux0:data/warband/noentscratch. */
#define ES_N 4
#define ES_CAP 512
extern uint32_t ent_scratch[ES_N][ES_CAP];
extern volatile int ent_scratch_busy[ES_N];
static int es_on;
static volatile uint32_t es_hit, es_miss;
static uint32_t es_hit_last, es_miss_last;
static void (*gen_o)(const void *map, const void *mn, const void *mx, uint32_t *vec);
static void gen_h(const void *map, const void *mn, const void *mx, uint32_t *vec) {
    if (es_on && vec && !vec[0] && !vec[1] && !vec[2]) {
        int i;
        for (i = 0; i < ES_N; i++)
            if (!__sync_lock_test_and_set(&ent_scratch_busy[i], 1))
                break;
        if (i < ES_N) {
            uint32_t b = (uint32_t)(uintptr_t)ent_scratch[i];
            vec[0] = vec[1] = b;
            vec[2] = b + ES_CAP * 4;
            es_hit++;
        } else {
            es_miss++;
        }
    }
    gen_o(map, mn, mx, vec);
}

/* ---- grid re-plot ----------------------------------------------------------------------------- */
static int replot_on;
static uint8_t *volatile rp_scene; /* mission scene while its rglScene::tick runs */
static volatile uint32_t rp_calls, rp_skip;
static uint32_t rp_calls_last, rp_skip_last;

/* rglScene_map::insert_entity's cell index for one axis (0x201960..0x2019a8), bit for bit.
 * Returns -1 for NaN (the caller then re-plots, so the engine's own code handles it). */
static int cell_of(float v, float org, float size, int dim) {
    float s = (v - org) / size;
    if (s != s)
        return -1;
    if (s <= 0.0f)
        return 0;
    if (s < (float)(dim - 1))
        return (int)s + 1;
    return dim - 1;
}

/* replaces rglStrategic_entity::re_plot_body (8 bytes: mov r0,#1; bx lr) */
static uint32_t replot_h(uint8_t *e) {
    rp_calls++;
    uint8_t *map = rp_scene;
    if (!replot_on || !map || *(uint8_t **)(e + 4) != map || *(uint8_t **)(e + 0x2b8))
        return 1;
    uint8_t *node = *(uint8_t **)(e + 0x14);
    if (!node)
        return 1;
    const float *mn = (const float *)(e + 0x9c), *mx = (const float *)(e + 0xac); /* box_min, box_max */
    const float *org = (const float *)(map + 0x10), *sz = (const float *)(map + 0x20);
    const int *dim = (const int *)(map + 8);
    int x0 = cell_of(mn[0], org[0], sz[0], dim[0]), y0 = cell_of(mn[1], org[1], sz[1], dim[1]);
    int x1 = cell_of(mx[0], org[0], sz[0], dim[0]), y1 = cell_of(mx[1], org[1], sz[1], dim[1]);
    if (x0 < 0 || y0 < 0 || x1 < 0 || y1 < 0 || x0 > x1 || y0 > y1)
        return 1;
    int want = (x1 - x0 + 1) * (y1 - y0 + 1), have = 0;
    /* location list: [0] next, [4] grid node ([0] next, [4] prev, [8] entity), [8] x, [0xc] y.
     * insert_entity adds each cell of the range once, so count + range + owner = same set. */
    for (; node; node = *(uint8_t **)node) {
        int x = *(int *)(node + 8), y = *(int *)(node + 12);
        uint8_t *gn = *(uint8_t **)(node + 4);
        if (x < x0 || x > x1 || y < y0 || y > y1 || !gn || *(uint8_t **)(gn + 8) != e || ++have > want)
            return 1;
    }
    if (have != want)
        return 1;
    rp_skip++;
    return 0;
}

/* ---- skeleton evaluation on a worker ----------------------------------------------------------- */
static int skmt_on;
static uintptr_t strat_vptr, strat_tick_ret;
#define SK_MAX 512
#define HS 2048
static struct { uint8_t *p; uint32_t ep; } hs[HS];
static uint8_t hs_tag[HS]; /* what the frame's set knows about the skeleton (T_*) */
static uint32_t hs_ep = 1;
static int hs_count;
static uint8_t *sk_list[SK_MAX]; /* bit 0 set = skelfar item (animation channels only) */
static float sk_dt;
static uint32_t sk_fpscr;
static volatile int sk_n, sk_next, sk_done, sk_state, sk_wbusy;
static SceUID sk_sema = -1;
static volatile uint32_t sk_items, sk_skipped, sk_wait_us, sk_wait_max, sk_frames, sk_nofit;
static uint32_t sk_items_last, sk_skipped_last, sk_wait_us_last, sk_frames_last, sk_nofit_last;
static volatile uint32_t sk_long; /* waits over 20 ms (game thread) */
static uint32_t sk_long_last;
static uint32_t skt_bones, skt_ch, skt_frozen, skt_static;
static uint32_t skt_bones_last, skt_ch_last, skt_frozen_last, skt_static_last;

/* tags. CAND: listed at the first tick2 (one entity, not frozen/static); DUP: on two entities or
 * on a pending entity (never queued early); EARLY: queued after its agent's tick2 (skelearly);
 * ESEEN: early and found again by the pre-pass; PRE: queued by the pre-pass (skipped in the scene
 * tick only when sk_pre_ok); CHK: skchk sample (the engine ticks it); DEAD: destroyed this frame. */
enum { T_NONE, T_CAND, T_DUP, T_EARLY, T_ESEEN, T_PRE, T_CHK, T_DEAD };

static uint32_t hs_slot(const uint8_t *p) {
    return ((uint32_t)(uintptr_t)p >> 3) * 2654435761u >> 21; /* 11 bits */
}
static void hs_new_epoch(void) {
    hs_ep++;
    hs_count = 0;
}
static int hs_find(const uint8_t *p) {
    for (uint32_t h = hs_slot(p);; h = (h + 1) & (HS - 1)) {
        if (hs[h].ep != hs_ep)
            return -1;
        if (hs[h].p == p)
            return (int)h;
    }
}
/* slot of p; inserted with tag t when absent (*added = 1). -1: table half full (p left out) */
static int hs_ins(uint8_t *p, int t, int *added) {
    for (uint32_t h = hs_slot(p);; h = (h + 1) & (HS - 1)) {
        if (hs[h].ep != hs_ep) {
            if (hs_count >= HS / 2)
                return -1;
            hs[h].p = p;
            hs[h].ep = hs_ep;
            hs_tag[h] = (uint8_t)t;
            hs_count++;
            *added = 1;
            return (int)h;
        }
        if (hs[h].p == p) {
            *added = 0;
            return (int)h;
        }
    }
}
static int hs_tag_of(const uint8_t *p) {
    int h = hs_find(p);
    return h < 0 ? T_NONE : hs_tag[h];
}

/* rglSkeleton::tick's tail (0x209844..) ticks particle systems of bone meshes; skeletons with
 * any are left to the engine. Same tests as the tail. */
static int sk_has_particles(const uint8_t *s) {
    int nb = *(const int *)s;
    const uint8_t *bones = *(uint8_t *const *)(s + 4);
    for (int i = 0; i < nb; i++) {
        const uint8_t *b = bones + i * 0x214;
        for (uint8_t *const *m = *(uint8_t *const *const *)(b + 0x1e0); m < *(uint8_t *const *const *)(b + 0x1e4); m++)
            if (*(const uint32_t *)(*m + 0x198) != *(const uint32_t *)(*m + 0x19c))
                return 1;
        for (uint8_t *const *x = *(uint8_t *const *const *)(b + 0x1ec); x < *(uint8_t *const *const *)(b + 0x1f0); x++) {
            uint8_t *const *l0 = *(uint8_t *const *const *)(*x + 0x34), *const *l1 = *(uint8_t *const *const *)(*x + 0x38);
            if (l0 != l1 && *(const uint32_t *)(*l0 + 0x198) != *(const uint32_t *)(*l0 + 0x19c))
                return 1;
        }
    }
    return 0;
}

/* rglSkeleton::tick 0x2096f0..0x209834 for +0x64 == 0, +0x70 == 0 */
static void sk_eval(uint8_t *s, float dt) {
    float d = dt;
    tac_o(s, &d);
    float acc = d + *(float *)(s + 0x5c);
    *(float *)(s + 0x5c) = acc;
    if (!(acc > 0.0f))
        return;
    s[0x58] = 0;
    sfd_o(s);
}
/* skelfar item (default off): the same prefix without the pose update. +0x58 stays 1, so the
 * bones keep the last pose; +0x5c keeps accumulating and the next full update passes it to
 * setup_frames_dynamic (+0x60, used by compute_bones_angular_velocity). */
static void sk_eval_item(uint8_t *p, float dt) {
    if (!((uintptr_t)p & 1)) {
        sk_eval(p, dt);
        return;
    }
    uint8_t *s = (uint8_t *)((uintptr_t)p & ~(uintptr_t)1);
    float d = dt;
    tac_o(s, &d);
    float acc = d + *(float *)(s + 0x5c);
    *(float *)(s + 0x5c) = acc;
}

/* ---- the worker runs jobs from two threads -------------------------------------------------
 * The game thread posts skeleton evaluation (scene tick, JOB_SKEL) and bone palettes (display,
 * JOB_PAL); the GL thread posts fill_buffers' record copies (JOB_FILL). A poster first takes
 * wk_owner with a CAS; if another job holds the worker, the poster does its whole job alone (same
 * results, only slower). Items are claimed with an atomic index, so the poster and the worker
 * split the work; the poster waits for every item and for the worker to leave (sk_wbusy) before it
 * releases wk_owner. Every item runs with the poster's FPSCR. */
enum { JOB_NONE, JOB_SKEL, JOB_PAL, JOB_FILL, JOB_VB, JOB_FLORA, JOB_N }; /* JOB_VB = 4: perfgame3.c; JOB_FLORA = 5: enghot.c */
static volatile int wk_owner, wk_job;
static void (*volatile wk_fn)(int i);
static volatile uint32_t wk_witems[JOB_N], wk_busy[JOB_N];
static uint32_t wk_witems_last[JOB_N], wk_busy_last[JOB_N];

static void *sk_worker(void *arg) {
    (void)arg;
    wd_register("skelmt");
    psf_wk_tp = read_tp(); /* fmodf memo owner check */
    for (;;) {
        sceKernelWaitSema(sk_sema, 1, NULL);
        for (;;) {
            sk_wbusy = 1;
            __sync_synchronize();
            if (sk_state != 1) {
                sk_wbusy = 0;
                break;
            }
            int i = __sync_fetch_and_add(&sk_next, 1);
            if (i >= sk_n) {
                __sync_synchronize();
                sk_wbusy = 0;
                break;
            }
            __asm__ volatile("vmsr fpscr, %0" : : "r"(sk_fpscr));
            int job = wk_job;
            wk_fn(i);
            if ((unsigned)job < JOB_N)
                wk_witems[job]++;
            __sync_fetch_and_add(&sk_done, 1);
            sk_wbusy = 0;
        }
    }
    return NULL;
}

static void sk_wait(volatile int *v, int until_eq, int val);

/* takes the worker for job; 0: it is busy (or off), the caller works alone */
static int wk_take(int job) {
    if (sk_sema < 0)
        return 0;
    if (!__sync_bool_compare_and_swap(&wk_owner, 0, job)) {
        wk_busy[job]++;
        return 0;
    }
    return 1;
}
/* worker taken: publish fn over n items and wake it */
static void wk_post(int job, void (*fn)(int), int n) {
    uint32_t fpscr;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(fpscr));
    sk_fpscr = fpscr;
    wk_fn = fn;
    wk_job = job;
    sk_n = n;
    sk_next = 0;
    sk_done = 0;
    __sync_synchronize();
    sk_state = 1;
    __sync_synchronize();
    sceKernelSignalSema(sk_sema, 1);
}
/* stop handing out items, wait until the worker is out, give it back */
static void wk_release(void) {
    sk_state = 0;
    __sync_synchronize();
    sk_wait(&sk_wbusy, 0, 1);
    __sync_synchronize();
    wk_owner = 0;
    __sync_synchronize();
}
/* split fn over n items between the caller and the worker; returns when all are done */
static void wk_run(int job, void (*fn)(int), int n) {
    if (n <= 0)
        return;
    if (n == 1 || !wk_take(job)) {
        for (int i = 0; i < n; i++)
            fn(i);
        return;
    }
    wk_post(job, fn, n);
    for (;;) {
        int i = __sync_fetch_and_add(&sk_next, 1);
        if (i >= n)
            break;
        fn(i);
        __sync_fetch_and_add(&sk_done, 1);
    }
    sk_wait(&sk_done, 1, n);
    wk_release();
}

/* the same with a context pointer, for perfgame3.c. Returns 0 (nothing done) when the worker
 * is busy or off; the caller then does all items itself. */
static void (*volatile wk_cfn)(void *ctx, int i);
static void *volatile wk_ctx;
static void wk_ctx_item(int i) {
    wk_cfn(wk_ctx, i);
}
int pg2_wk_split(int job, void (*fn)(void *ctx, int i), void *ctx, int n) {
    if (n < 2 || !wk_take(job))
        return 0;
    wk_cfn = fn;
    wk_ctx = ctx;
    wk_post(job, wk_ctx_item, n);
    for (;;) {
        int i = __sync_fetch_and_add(&sk_next, 1);
        if (i >= n)
            break;
        fn(ctx, i);
        __sync_fetch_and_add(&sk_done, 1);
    }
    sk_wait(&sk_done, 1, n);
    wk_release();
    return 1;
}

/* ---- per-skeleton bone palette cache (display) -------------------------------------------
 * rglSkeleton::deform_mesh_Imp (GPU skinning: the material's shader has +0xa0 < 0) fills
 * mesh+0x2d0 with mesh+0x2d4 matrices; matrix i depends only on the skeleton's bone i (frame rows
 * +0x84..+0xb4, inverse bind +0x04..+0x24) and the model's bind offset (s+8 -> +0xac), never on the
 * mesh. 140 skeletons render 255 skinned meshes a frame at 53v53 (3.7 ms on the game thread).
 * At the start of the mission scene's rglScene::render the game thread copies the scene's two
 * entity vectors (pointers only) and wakes the worker, which hashes every non-frozen skeleton and
 * computes its palette into a pool slot by calling the engine's own deform_mesh_Imp on a fake mesh
 * (owner flag set, no skin data, buffer = the slot, count = min(bones, 28), a shader with +0xa0 < 0
 * so the function returns right after the palette loop): the same instructions on the same inputs
 * with the same FPSCR, so the same bits. The game thread's deform hook then copies the slot when
 * every test of the engine's GPU path agrees (owner walk, no generate_skin_data, buffer present,
 * count <= slot size); anything else, or a slot the worker is still computing, goes to the engine.
 * A slot nobody has computed yet is computed by the game thread itself. Bone writers in display
 * (setup_frames_dynamic, tick_anim_channels, rglSkeleton::tick; 0/frame in battle) switch the
 * cache off for the rest of the frame. Off: ux0:data/warband/nopalcache. Check: palchk (runs the
 * engine as well and compares; [gth5] "palchk mismatch" must stay 0). */
#define PAL_SLOTS 256
#define PAL_HS 512
#define PAL_MATS 3584  /* 224 KB pool: 140 skeletons x 22 bones = 3080 */
#define PAL_ENTS 2048
enum { PS_EMPTY, PS_WORKER, PS_GAME, PS_READY };
static int pal_on, pal_chk;
static uint8_t *pal_pool;
static struct pal_slot { uint8_t *s; uint32_t off; int n; volatile int st; } pal_slot[PAL_SLOTS];
static struct { uint8_t *p; uint32_t ep; int k; } pal_hs[PAL_HS];
static uint32_t pal_ep = 1;
static uint8_t *pal_ents[PAL_ENTS];
static int pal_nents;
static volatile int pal_ready, pal_abort;
static uint8_t *pg2_mscene; /* mission scene (pg2_scene_pre) */
static uint8_t fake_w[0x310] __attribute__((aligned(8))), fake_g[0x310] __attribute__((aligned(8)));
static uint8_t fake_mat[0x150] __attribute__((aligned(8))), fake_sh[0xa4] __attribute__((aligned(8)));
enum { PF_ABORT, PF_NOTREADY, PF_NOSLOT, PF_OTHER, PF_GEN, PF_ALLOC, PF_BIG, PF_CLAIMED, PF_N };
static volatile uint32_t pal_hit, pal_gcomp, pal_wcomp, pal_slots, pal_frames, pal_full, pal_chk_n, pal_chk_bad, pal_aborts;
static uint32_t pal_hit_last, pal_gcomp_last, pal_wcomp_last, pal_slots_last, pal_frames_last, pal_full_last,
    pal_chk_n_last, pal_chk_bad_last, pal_aborts_last;
static volatile uint32_t pal_fb[PF_N];
static uint32_t pal_fb_last[PF_N];

static uint32_t pal_hslot(const uint8_t *p) {
    return ((uint32_t)(uintptr_t)p >> 3) * 2654435761u >> 23; /* 9 bits */
}
static int pal_find(const uint8_t *s) {
    for (uint32_t h = pal_hslot(s);; h = (h + 1) & (PAL_HS - 1)) {
        if (pal_hs[h].ep != pal_ep)
            return -1;
        if (pal_hs[h].p == s)
            return pal_hs[h].k;
    }
}
static void pal_compute(struct pal_slot *sl, uint8_t *fake) {
    *(uint8_t **)(fake + 0x2d0) = pal_pool + sl->off * 64;
    *(int *)(fake + 0x2d4) = sl->n;
    def_o(sl->s, fake);
}

/* worker, item 0 of JOB_PAL: build the slots, publish them, then compute them in order.
 * then the m2m corner/face queue until the game thread closes it (perfgame3.c). */
void pg3_m2m_worker(void);
int pg3_m2m_open(void);
void pg3_m2m_close(void);
static int pal_m2m; /* this scene job also runs the m2m queue */
static void pal_palettes(void);
static void pal_work(int item) {
    (void)item;
    if (pal_on)
        pal_palettes();
    if (pal_m2m)
        pg3_m2m_worker();
}
static void pal_palettes(void) {
    uint32_t ep = pal_ep + 1;
    int ns = 0;
    uint32_t off = 0;
    for (int i = 0; i < pal_nents; i++) {
        uint8_t *ent = pal_ents[i];
        if (!ent || *(uintptr_t *)ent != strat_vptr)
            continue;
        uint8_t *s = *(uint8_t **)(ent + 0x2b8);
        if (!s || s[0x64])
            continue;
        int nb = *(int *)s;
        if (nb < 1)
            continue;
        int n = nb > 28 ? 28 : nb;
        if (ns >= PAL_SLOTS || off + n > PAL_MATS) {
            pal_full++;
            break;
        }
        uint32_t h = pal_hslot(s);
        int dup = 0;
        for (;; h = (h + 1) & (PAL_HS - 1)) {
            if (pal_hs[h].ep != ep)
                break;
            if (pal_hs[h].p == s) {
                dup = 1;
                break;
            }
        }
        if (dup)
            continue;
        pal_slot[ns].s = s;
        pal_slot[ns].off = off;
        pal_slot[ns].n = n;
        pal_slot[ns].st = PS_EMPTY;
        pal_hs[h].p = s;
        pal_hs[h].k = ns;
        pal_hs[h].ep = ep;
        ns++;
        off += n;
    }
    pal_ep = ep;
    pal_slots += ns;
    __sync_synchronize();
    pal_ready = 1;
    __sync_synchronize();
    for (int k = 0; k < ns; k++) {
        if (sk_state != 1)
            break;
        struct pal_slot *sl = &pal_slot[k];
        if (sl->st != PS_EMPTY || !__sync_bool_compare_and_swap(&sl->st, PS_EMPTY, PS_WORKER))
            continue;
        pal_compute(sl, fake_w);
        __sync_synchronize();
        sl->st = PS_READY;
        pal_wcomp++;
    }
}

/* game thread, rglScene::render entry; returns 1 if the cache runs for this call */
static int pal_m2m_want; /* m2m async is on (perfgame3.c accepted it at patch time) */
static int pal_begin(uint8_t *scene) {
    if ((!pal_on && !pal_m2m_want) || pal_active || !scene || scene != pg2_mscene)
        return 0;
    if (!wk_take(JOB_PAL))
        return 0;
    pal_m2m = pg3_m2m_open();
    int n = 0;
    for (int l = 0; l < 2; l++) {
        uint8_t **b = *(uint8_t ***)(scene + (l ? 0x9c : 0x90)), **e = *(uint8_t ***)(scene + (l ? 0xa0 : 0x94));
        if (!b || e < b)
            continue;
        int c = e - b;
        if (c > PAL_ENTS - n)
            c = PAL_ENTS - n;
        memcpy(pal_ents + n, b, c * 4);
        n += c;
    }
    pal_nents = n;
    pal_ready = 0;
    pal_abort = 0;
    if (pal_on)
        pal_frames++;
    wk_post(JOB_PAL, pal_work, 1);
    pal_active = 1;
    return 1;
}
static volatile uint32_t pal_wait_us, pal_wait_max;
static uint32_t pal_wait_us_last;
static void pal_end(void) {
    pal_active = 0;
    pal_ready = 0;
    if (pal_m2m) { /* before wk_release: the worker leaves its m2m loop only when the queue is closed */
        pg3_m2m_close();
        pal_m2m = 0;
    }
    uint32_t t0 = NOW();
    wk_release();
    uint32_t w = NOW() - t0;
    pal_wait_us += w;
    if (w > pal_wait_max)
        pal_wait_max = w;
}
/* a bone writer ran during display */
static inline void pal_bones_changed(void) {
    if (pal_active && !pal_abort) {
        pal_abort = 1;
        pal_aborts++;
    }
}

/* deform hook, GPU path already established by the caller; 1: palette written from the cache */
static int pal_try(uint8_t *s, uint8_t *mesh) {
    if (pal_abort) {
        pal_fb[PF_ABORT]++;
        return 0;
    }
    if (!pal_ready) {
        pal_fb[PF_NOTREADY]++;
        return 0;
    }
    __sync_synchronize();
    int k = pal_find(s);
    if (k < 0) {
        pal_fb[PF_NOSLOT]++;
        return 0;
    }
    /* 0x20a44c: owner = mesh, or the first base (+0xa0) with +0x191 set */
    uint8_t *o = mesh;
    for (int d = 0; !o[0x191]; d++) {
        o = *(uint8_t **)(o + 0xa0);
        if (!o || d >= 16) {
            pal_fb[PF_OTHER]++;
            return 0;
        }
    }
    /* 0x20a474..0x20a4b4: generate_skin_data when faces*... the engine's exact unsigned compare */
    int32_t d1 = (int32_t)(*(uint32_t *)(o + 0x158) - *(uint32_t *)(o + 0x154)) >> 3;
    int32_t d2 = (int32_t)(*(uint32_t *)(o + 0x164) - *(uint32_t *)(o + 0x160)) >> 2;
    if ((uint32_t)d2 * 0xCCCCCCCDu < (uint32_t)d1 * 0x38E38E39u) {
        pal_fb[PF_GEN]++;
        return 0;
    }
    uint8_t *buf = *(uint8_t **)(mesh + 0x2d0);
    if (!buf) {
        pal_fb[PF_ALLOC]++;
        return 0;
    }
    struct pal_slot *sl = &pal_slot[k];
    int m = *(int *)(mesh + 0x2d4);
    if (m < 1 || m > sl->n) {
        pal_fb[PF_BIG]++;
        return 0;
    }
    int st = sl->st;
    if (st == PS_EMPTY && __sync_bool_compare_and_swap(&sl->st, PS_EMPTY, PS_GAME)) {
        pal_compute(sl, fake_g);
        __sync_synchronize();
        sl->st = PS_READY;
        pal_gcomp++;
    } else if (sl->st != PS_READY) {
        pal_fb[PF_CLAIMED]++;
        return 0;
    }
    __sync_synchronize();
    const uint8_t *src = pal_pool + sl->off * 64;
    if (pal_chk) {
        def_o(s, mesh);
        pal_chk_n++;
        if (memcmp(buf, src, m * 64))
            pal_chk_bad++;
        return 1;
    }
    memcpy(buf, src, m * 64);
    pal_hit++;
    return 1;
}

/* rglScene::render: probe, and the palette job around the mission scene's call */
static uint64_t (*o_P_SRENDER)(W12P);
static uint64_t h_P_SRENDER(W12P) {
#ifndef WARBAND_RELEASE
    pk_n[P_SRENDER]++;
#endif
    int mine = pal_begin((uint8_t *)a0);
    uint64_t r;
#ifndef WARBAND_RELEASE
    if (!pg_sample) {
        r = o_P_SRENDER(W12A);
    } else {
        uint32_t t0 = NOW();
        r = o_P_SRENDER(W12A);
        pk_us[P_SRENDER] += NOW() - t0;
    }
#else
    r = o_P_SRENDER(W12A);
#endif
    if (mine)
        pal_end();
    return r;
}

/* ---- fill_buffers' last two passes (GL thread, inside render_all's serial section) ---------
 * After the engine's first pass (VB/IB uploads, 0x1ed59c..0x1ed9e0) the code at 0x1ed9e4 jumps
 * here: P2 = update_sorting_key (vtable slot 3) on each record's mesh for queues whose +0x814 bit 0
 * is clear, in engine order on the GL thread; P3 = rglRender_rec_copy_data::prepare_from_mesh(rec,
 * mesh) and rec+0x830 = rec for every record of every queue. prepare_from_mesh only reads the mesh
 * and writes its own record (and memcpy), so P3 is split between the GL thread and the worker by
 * an atomic index (8 records per item); every record is written by exactly one thread, after all
 * of P2. render_all continues only when all are done. Off: ux0:data/warband/nofillmt (P3 then runs
 * here on the GL thread alone, still timed). */
#define FB_MAX 4096
static int fillmt_on;
static void (*fb_prep)(uint8_t *rec, uint8_t *mesh);
static uint8_t **fb_recs;
static volatile int fb_n;
static volatile uint32_t fb_p2_us, fb_p3_us, fb_calls, fb_recs_n, fb_over;
static uint32_t fb_p2_us_last, fb_p3_us_last, fb_calls_last, fb_recs_n_last, fb_over_last;

static void fb_item(int i) {
    int a = i * 8, b = a + 8;
    if (b > fb_n)
        b = fb_n;
    for (int j = a; j < b; j++) {
        uint8_t *rec = fb_recs[j];
        if (j + 1 < b)
            __builtin_prefetch(*(uint8_t **)(fb_recs[j + 1] + 0x834) + 0x2c0);
        fb_prep(rec, *(uint8_t **)(rec + 0x834));
        *(uint8_t **)(rec + 0x830) = rec;
    }
}

void fb_tail_c(uint8_t *rend, const unsigned *count) {
    uint32_t t0 = NOW();
    /* P2, 0x1ed9f4..0x1eda5c */
    for (unsigned q = 0; q < *count; q++) {
        uint8_t *qb = rend + q * 676;
        if (qb[0x814] & 1)
            continue;
        for (unsigned i = 0;; i++) {
            uint8_t **b = *(uint8_t ***)(qb + 0x838), **e = *(uint8_t ***)(qb + 0x83c);
            if (i >= (unsigned)(e - b))
                break;
            uint8_t *mesh = *(uint8_t **)(b[i] + 0x834);
            void (*f)(uint8_t *) = *(void (**)(uint8_t *))(*(uint8_t **)mesh + 12);
            f(mesh);
        }
    }
    uint32_t t1 = NOW();
    /* P3, 0x1eda68..0x1edab4: same records, same calls; the order between records does not matter */
    unsigned n = 0, over = 0;
    for (unsigned q = 0; q < *count; q++) {
        uint8_t *qb = rend + q * 676;
        uint8_t **b = *(uint8_t ***)(qb + 0x838), **e = *(uint8_t ***)(qb + 0x83c);
        for (; b != e; b++) {
            if (n < FB_MAX)
                fb_recs[n++] = *b;
            else {
                over = 1;
                fb_prep(*b, *(uint8_t **)(*b + 0x834));
                *(uint8_t **)(*b + 0x830) = *b;
            }
        }
    }
    fb_n = n;
    if (fillmt_on)
        wk_run(JOB_FILL, fb_item, (n + 7) / 8);
    else
        for (unsigned i = 0; i < (n + 7) / 8; i++)
            fb_item(i);
    uint32_t t2 = NOW();
    fb_p2_us += t1 - t0;
    fb_p3_us += t2 - t1;
    fb_recs_n += n;
    fb_over += over;
    fb_calls++;
    if (gl_serialspin_us) { /* measurement: inside render_all's serial part */
        uint32_t s0 = NOW();
        while (NOW() - s0 < gl_serialspin_us)
            ;
    }
}

/* entered by a jump at 0x1ed9e4 inside fill_buffers' frame: r4 = renderer, [sp] = &count */
__attribute__((naked, target("arm"))) void fb_tail_stub(void) {
    __asm__ volatile("mov r0, r4\n\t"
                     "ldr r1, [sp]\n\t"
                     "bl fb_tail_c\n\t"
                     "mov r0, #1\n\t"
                     "add sp, sp, #36\n\t"
                     "pop {r4, r5, r6, r7, r8, r9, sl, fp, pc}\n\t");
}

static void sk_start_worker(void) {
    sk_sema = sceKernelCreateSema("pg_skel", 0, 0, 1, NULL);
    if (sk_sema < 0) {
        sceClibPrintf("[skel] worker semaphore failed, worker off\n");
        return;
    }
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 64 * 1024);
    void *(*start)(void *) = sk_worker;
    void *param = NULL;
    perfthr_wrap(&start, &param);
    pthread_t th;
    if (pthread_create(&th, &at, start, param) != 0) {
        sceKernelDeleteSema(sk_sema);
        sk_sema = -1; /* wk_take fails: every job runs on its poster alone */
        sceClibPrintf("[skel] worker not started, off\n");
    }
    pthread_attr_destroy(&at);
}

/* spin up to ~200 us, then let a worker on the same core run. No time limit (the handshake
 * was checked; an item the worker has taken must finish there), but waits over 20 ms are counted
 * for [gth3] and one over 2 s is logged once, so a stuck worker shows instead of a silent hang. */
static void sk_wait(volatile int *v, int until_eq, int val) {
    uint32_t t0 = NOW();
    int counted = 0, logged = 0;
    while (until_eq ? *v != val : *v == val) {
        uint32_t w = NOW() - t0;
        if (w > 200)
            sceKernelDelayThread(50);
        if (w > 20000 && !counted) {
            counted = 1;
            sk_long++;
        }
        if (w > 2000000 && !logged) {
            static int once;
            logged = 1;
            if (!once++)
                sceClibPrintf("[skel] game thread waiting for the worker over 2 s (done %d of %d, wbusy %d, state %d)\n",
                              sk_done, sk_n, sk_wbusy, sk_state);
        }
    }
}

/* ---- skeleton evaluation overlapped with the scene tick and the tick2 loop -----------------
 * skelasync (default on, off: noskelasync). The pre-pass lists the same skeletons as the synchronous split, posts them
 * to the worker and returns at once: the worker evaluates them while the game thread runs
 * rglScene::tick's passes (pending list, pre_tick, entity ticks, grid re-plot, scene particle
 * systems). None of these reads or writes a listed skeleton: rglStrategic_entity::tick only calls
 * rglSkeleton::tick on it (skipped here, as in the synchronous split), the rest uses the entity frame and bodies.
 * After rglScene::tick returns (pg2_scene_post) the game thread claims the items still queued and
 * waits for the worker. Same instructions, same inputs, same FPSCR: the same bits as the synchronous split.
 * skelearly (default OFF, on with ux0:data/warband/skelearly; skchk could not verify it). From the first Agent::tick2 of Mission::tick's loop
 * (lr 0xe5890) the scene's entity list is hashed (CAND: skeleton on exactly one main-list entity and
 * on no pending entity); after each agent's tick2 its skeleton is queued at once when it is a
 * candidate and the pre-pass conditions hold. tick2(j > i), the fading/corpse steps and
 * update_agent_groups never touch skeleton i (Agent::tick_action_channels reads only the mount's
 * Agent struct; update_entity_parameters writes the mount entity's +0x2a0), and the scene dt has the
 * same bits as the Agent::tick dt (r8 -> r9 -> r7 at 0xe5864/0xe59a8). The pre-pass checks that
 * every early skeleton is listed again and counts violations ([gth7] viol, expected 0).
 * Barriers: setup_frames_dynamic, tick_anim_channels, freeze and rglSkeleton::tick from elsewhere on
 * a queued skeleton, rglScene::do_remove and ~rglSkeleton finish the queue first (game thread only).
 * Check: skchk. Once a frame one skeleton that would be queued is cloned (header, bones, channels)
 * and the clone is evaluated at the point where the worker would have started it; the engine then
 * ticks the original itself, and after the scene tick the two are compared ([gth7] skchk). */
static int ska_on, ske_on;
static int sk_async;     /* game thread: a skeleton session holds the worker */
static int sk_pre_ok;    /* the pre-pass list (T_PRE) was posted: the scene tick skips those */
static int sk_built;     /* hs epoch belongs to this Mission::tick */
static int ske_state = 2; /* 0: not built yet, 1: queueing after tick2, 2: off for this frame */
static int sk_phase;     /* 0 outside, 1 tick2 window, 2 scene tick */
static uint8_t *sk_scene;
static uint8_t *volatile sk_mission;
static SceUID sk_gtid;
static uint32_t ske_dt_bits, sk_frame_no;
static int ske_n, ske_seen;
volatile uint32_t pg_agent_dt_bits; /* perfgame.c atick_hook */
static volatile int skq_n, skq_next, skq_done, skq_closed;
static volatile uint32_t skq_wi, skq_idle;
static volatile uint32_t sk_gi, skj_us, skj_max, skj_n, skj_wbefore, ske_items, sk_viol, sk_viol_first;
static uint32_t sk_gi_last, skj_us_last, skj_n_last, skj_wbefore_last, ske_items_last, sk_viol_last, skq_wi_last,
    skq_idle_last;
static volatile uint32_t skb_hit[3][4], skb_join, ske_off_fr, sk_pre_dup;
static uint32_t skb_hit_last[3][4], skb_join_last, ske_off_fr_last, sk_pre_dup_last;
static void sk_viol_note(int code) {
    sk_viol++;
    if (!sk_viol_first)
        sk_viol_first = code;
}

/* ---- viewer for the far options (default off) and their counters ------------------------------- */
extern float pg3_cam[3];
extern volatile int pg3_cam_ok;
static uintptr_t cur_mission_p;
static float vw_p[3][3];
static int vw_ok[3]; /* 0 scene +0x324 (the engine's burst LOD point), 1 render camera, 2 player */
static void viewer_update(uint8_t *scene) {
    memcpy(vw_p[0], scene + 0x324, 12);
    vw_ok[0] = 1;
    if (pg3_cam_ok) {
        memcpy(vw_p[1], pg3_cam, 12);
        vw_ok[1] = 1;
    }
    vw_ok[2] = 0;
    uint8_t *m = cur_mission_p ? *(uint8_t **)cur_mission_p : 0;
    if (!m)
        return;
    int idx = *(int *)(m + 0x78), cnt = *(int *)(m + 4);
    if (idx < 0 || idx >= cnt)
        return;
    uint8_t **chunks = *(uint8_t ***)(m + 0x18);
    if (!chunks || !chunks[idx >> 4])
        return;
    uint8_t *ag = chunks[idx >> 4] + (idx & 15) * 0x5eb0;
    if (!*(int *)(ag + 4))
        return;
    uint8_t *e = *(uint8_t **)(ag + 0x4f8);
    if (!e)
        return;
    memcpy(vw_p[2], e + 0x88, 12);
    vw_ok[2] = 1;
}
/* squared distance to the nearest viewer point, -1 if none */
static float viewer_d2(const float *p) {
    float best = -1.0f;
    for (int k = 0; k < 3; k++) {
        if (!vw_ok[k])
            continue;
        float dx = p[0] - vw_p[k][0], dy = p[1] - vw_p[k][1], dz = p[2] - vw_p[k][2];
        float d2 = dx * dx + dy * dy + dz * dz;
        if (best < 0.0f || d2 < best)
            best = d2;
    }
    return best;
}
static int skf_on, skf2_on, aif_on, aif2_on, skf_m, aif_m;
static float skf_d2 = 625.0f, skf2_d2 = 3600.0f, aif_d2 = 625.0f, aif2_d2 = 3600.0f;
static volatile uint32_t skf_band[3], skf_would, skf_root, skf_skipn, aif_runs[3], aif_scaled;
static uint32_t skf_band_last[3], skf_would_last, skf_root_last, skf_skipn_last, aif_runs_last[3], aif_scaled_last;

/* skelfar (default off): far skeletons update their pose on 1 of k frames (k = 2 beyond D, 4 beyond
 * D2 with skelfar2). Without the files only the counters run (bands use 25/60 m). */
static uint8_t *far_item(uint8_t *ent, uint8_t *s) {
    const float *o = (const float *)(ent + 0x88);
    float d2 = viewer_d2(o);
    if (d2 < 0.0f)
        return s;
    int c = d2 > skf2_d2 ? 2 : d2 > skf_d2 ? 1 : 0;
    skf_band[c]++;
    if (!c)
        return s;
    int k = (c == 2 && (skf2_on || !skf_on)) ? 4 : 2;
    int ph = ((int)(o[0] * 0.25f) + (int)(o[1] * 0.25f) + (int)sk_frame_no) & (k - 1);
    if (!ph || s[0x58] != 1 || !(*(float *)(s + 0x60) > 0.0f))
        return s;
    if (memcmp(s + 0xc, s + 0x1c, 16)) { /* root moved since the last pose: no skip */
        skf_root++;
        return s;
    }
    skf_would++;
    if (!skf_on)
        return s;
    skf_skipn++;
    return (uint8_t *)((uintptr_t)s | 1);
}

/* aifar (default off), perfgame.c ai_hook after Agent::tick_ai: when do_ai_movement ran in this call
 * (the think timer start +0x5c0 changed), a far agent's next think period (+0x5c8, just set by the
 * engine) is multiplied by k. Counts always. */
void pg2_ai_after(uint8_t *ag, uint32_t lo_before) {
    if (*(volatile uint32_t *)(ag + 0x5c0) == lo_before)
        return;
    uint8_t *ent = *(uint8_t **)(ag + 0x4f8);
    if (!ent)
        return;
    float d2 = viewer_d2((const float *)(ent + 0x88));
    if (d2 < 0.0f)
        return;
    int c = d2 > aif2_d2 ? 2 : d2 > aif_d2 ? 1 : 0;
    aif_runs[c]++;
    if (!aif_on || !c)
        return;
    *(float *)(ag + 0x5c8) *= (c == 2 && aif2_on) ? 4.0f : 2.0f;
    aif_scaled++;
}

/* ---- skchk ------------------------------------------------------------------------------------- */
#define SKC_HDR 0x100
#define SKC_MAXB 64
#define SKC_MAXC 16
#define SKC_SZ (SKC_HDR + SKC_MAXB * 0x214 + SKC_MAXC * 0xc8)
static int skc_on;
static uint8_t *skc_buf; /* clone, then the untouched copy */
static uint8_t *skc_s;
static int skc_nb, skc_nc, skc_ord, skc_target, skc_ph, skc_logged;
static uint32_t skc_frame;
static volatile uint32_t skc_n, skc_bad, skc_wrote, skc_skip, skc_rebased;
static uint32_t skc_n_last, skc_bad_last, skc_wrote_last, skc_skip_last;

static int skc_pick(void) {
    if (!skc_on || skc_s)
        return 0;
    return skc_ord++ == skc_target;
}
/* first differing byte of the evaluated state: header 0x0c..0x48 and 0x4c..0x78, bones, channels */
static int skc_diff(const uint8_t *s, const uint8_t *c, int nb, int nc, int *kind) {
    static const uint16_t hr[2][2] = { { 0x0c, 0x48 }, { 0x4c, 0x78 } };
    for (int r = 0; r < 2; r++)
        for (int o = hr[r][0]; o < hr[r][1]; o++)
            if (s[o] != c[o]) {
                *kind = 0;
                return o;
            }
    const uint8_t *sb = *(uint8_t *const *)(s + 4), *cb = c + SKC_HDR;
    const uint8_t *sc = *(uint8_t *const *)(s + 0x48), *cc = c + SKC_HDR + nb * 0x214;
    for (int k = 1; k <= 2; k++) {
        const uint32_t *a = (const uint32_t *)(k == 1 ? sb : sc), *b = (const uint32_t *)(k == 1 ? cb : cc);
        int n = (k == 1 ? nb * 0x214 : nc * 0xc8) / 4;
        for (int i = 0; i < n; i++) {
            if (a[i] == b[i]) continue;
            /* a pointer the clone rebased: equal if it maps to the same offset */
            uintptr_t va = a[i], vb = b[i];
            if (va >= (uintptr_t)sb && va < (uintptr_t)sb + nb * 0x214 && vb - (uintptr_t)cb == va - (uintptr_t)sb) continue;
            if (nc && va >= (uintptr_t)sc && va < (uintptr_t)sc + nc * 0xc8 && vb - (uintptr_t)cc == va - (uintptr_t)sc) continue;
            if (va >= (uintptr_t)s && va < (uintptr_t)s + SKC_HDR && vb - (uintptr_t)c == va - (uintptr_t)s) continue;
            *kind = k;
            return i * 4;
        }
    }
    return -1;
}
/* clone s and evaluate the clone now (where the worker would have started s) */
static int skc_take(uint8_t *s, float dt, int ph) {
    int nb = *(int *)s, nc = *(int *)(s + 0x4c);
    if (!skc_buf || nb < 1 || nb > SKC_MAXB || nc < 0 || nc > SKC_MAXC) {
        skc_skip++;
        return 0;
    }
    uint8_t *c = skc_buf, *p = skc_buf + SKC_SZ;
    int bn = nb * 0x214, cn = nc * 0xc8;
    memcpy(c, s, SKC_HDR);
    memcpy(c + SKC_HDR, *(uint8_t **)(s + 4), bn);
    if (cn)
        memcpy(c + SKC_HDR + bn, *(uint8_t **)(s + 0x48), cn);
    *(uint8_t **)(c + 4) = c + SKC_HDR;
    *(uint8_t **)(c + 0x48) = c + SKC_HDR + bn;
    /* bones/channels may point into the original arrays or header (parent bone, owner): rebase them */
    {
        uintptr_t ob = (uintptr_t) * (uint8_t **)(s + 4), oc = (uintptr_t) * (uint8_t **)(s + 0x48), os = (uintptr_t)s;
        uint32_t *w = (uint32_t *)(c + SKC_HDR);
        for (int i = 0; i < (bn + cn) / 4; i++) {
            uintptr_t v = w[i];
            if (v >= ob && v < ob + bn) w[i] = (uint32_t)(uintptr_t)(c + SKC_HDR + (v - ob)), skc_rebased++;
            else if (cn && v >= oc && v < oc + cn) w[i] = (uint32_t)(uintptr_t)(c + SKC_HDR + bn + (v - oc)), skc_rebased++;
            else if (v >= os && v < os + SKC_HDR) w[i] = (uint32_t)(uintptr_t)(c + (v - os)), skc_rebased++;
        }
    }
    memcpy(p, c, SKC_HDR + bn + cn);
    sk_eval(c, dt);
    int k;
    if (skc_diff(s, p, nb, nc, &k) >= 0)
        skc_wrote++; /* evaluating the clone changed the original: the clone is not independent */
    skc_s = s;
    skc_nb = nb;
    skc_nc = nc;
    skc_ph = ph;
    return 1;
}
static void skc_compare(void) {
    uint8_t *s = skc_s;
    if (!s)
        return;
    skc_s = 0;
    if (*(int *)s != skc_nb || *(int *)(s + 0x4c) != skc_nc) {
        skc_skip++;
        return;
    }
    int k, o = skc_diff(s, skc_buf, skc_nb, skc_nc, &k);
    skc_n++;
    if (o >= 0) {
        skc_bad++;
        if (skc_logged < 6) {
            const uint8_t *ab = k == 1 ? *(uint8_t *const *)(s + 4) : k == 2 ? *(uint8_t *const *)(s + 0x48) : s;
            const uint8_t *bb = k == 1 ? skc_buf + SKC_HDR : k == 2 ? skc_buf + SKC_HDR + skc_nb * 0x214 : skc_buf;
            int oo = o & ~3;
            float fa = *(const float *)(ab + oo), fb = *(const float *)(bb + oo);
            sceClibPrintf("[skchk] diff %d: off 0x%x orig %08X (%d.%06d) clone %08X (%d.%06d)\n", skc_logged, oo,
                          *(const uint32_t *)(ab + oo), (int)fa, (int)((fa - (int)fa) * 1e6f) , *(const uint32_t *)(bb + oo),
                          (int)fb, (int)((fb - (int)fb) * 1e6f));
        }
        if (!skc_logged++) {
            static const char *const kn[3] = { "header", "bones", "channels" };
            sceClibPrintf("[skchk] first MISMATCH: %s +0x%x (bone/channel %d +0x%x), %d bones %d channels, picked %s, rebased %u\n",
                          kn[k], o, k == 1 ? o / 0x214 : k == 2 ? o / 0xc8 : -1,
                          k == 1 ? o % 0x214 : k == 2 ? o % 0xc8 : o, skc_nb, skc_nc,
                          skc_ph == 1 ? "after tick2 (skelearly)" : "in the pre-pass", skc_rebased);
        }
    }
}

/* ---- the queue ------------------------------------------------------------------------------- */
static int skq_claim(void) {
    for (;;) {
        int i = skq_next;
        __sync_synchronize();
        if (i >= skq_n)
            return -1;
        if (__sync_bool_compare_and_swap(&skq_next, i, i + 1))
            return i;
    }
}
/* worker, item 0 of JOB_SKEL: evaluate queued skeletons until the game thread closes the queue */
static void skq_work(int item) {
    (void)item;
    uint32_t idle0 = 0;
    for (;;) {
        int i = skq_claim();
        if (i >= 0) {
            sk_eval_item(sk_list[i], sk_dt);
            skq_wi++;
            __sync_fetch_and_add(&skq_done, 1);
            idle0 = 0;
            continue;
        }
        if (skq_closed) {
            __sync_synchronize();
            if (skq_next >= skq_n)
                break;
            continue;
        }
        if (sk_state != 1)
            break;
        if (!idle0)
            idle0 = NOW() | 1;
        else if (NOW() - idle0 > 50) {
            sceKernelDelayThread(50);
            skq_idle++;
        }
    }
}
/* game thread: sk_list[0..n) filled; 0 when the worker is busy (or off) */
static int skq_open(int n, float dt, int closed) {
    if (!wk_take(JOB_SKEL))
        return 0;
    sk_dt = dt;
    skq_next = 0;
    skq_done = 0;
    skq_closed = closed;
    skq_n = n;
    __sync_synchronize();
    wk_post(JOB_SKEL, skq_work, 1);
    sk_async = 1;
    return 1;
}
static void skq_push(uint8_t *item) {
    int n = skq_n;
    sk_list[n] = item;
    __sync_synchronize();
    skq_n = n + 1;
}
/* game thread: close the queue, evaluate what is left, wait for the worker, release it */
static void sk_join(void) {
    if (!sk_async)
        return;
    uint32_t t0 = NOW();
    skj_wbefore += skq_done;
    __sync_synchronize();
    skq_closed = 1;
    __sync_synchronize();
    int g = 0;
    for (;;) {
        int i = skq_claim();
        if (i < 0)
            break;
        sk_eval_item(sk_list[i], sk_dt);
        __sync_fetch_and_add(&skq_done, 1);
        g++;
    }
    uint32_t t1 = NOW();
    sk_wait(&skq_done, 1, skq_n);
    wk_release();
    sk_async = 0;
    if (sk_phase == 1 && ske_state == 1)
        ske_state = 2; /* barrier inside the tick2 window: no more early items this frame */
    uint32_t t2 = NOW(), w = t2 - t1;
    sk_gi += g;
    skj_us += t2 - t0;
    if (t2 - t0 > skj_max)
        skj_max = t2 - t0;
    skj_n++;
    sk_wait_us += w;
    if (w > sk_wait_max)
        sk_wait_max = w;
    pk_us[P_SKMT] += t2 - t0;
}
static int sk_evald(int t) {
    return t == T_EARLY || t == T_ESEEN || (t == T_PRE && sk_pre_ok);
}
/* which: 0 sfd/tac/freeze, 1 rglSkeleton::tick from elsewhere, 2 ~rglSkeleton, 3 do_remove */
static void sk_barrier(const uint8_t *s, int which) {
    if (!sk_evald(hs_tag_of(s)) || sceKernelGetThreadId() != sk_gtid)
        return;
    skb_hit[sk_phase][which]++;
    if (sk_phase == 1)
        sk_viol_note(7); /* touched between its early evaluation and the scene tick */
    if (sk_async) {
        sk_join();
        skb_join++;
    }
}

/* ---- skelearly: candidates at the first tick2, then one skeleton after each tick2 ---------------- */
static int ske_build(uint8_t *scene) {
    hs_new_epoch();
    for (uint8_t **b = *(uint8_t ***)(scene + 0x90), **e = *(uint8_t ***)(scene + 0x94); b < e; b++) {
        uint8_t *ent = *b;
        if (!ent || *(uintptr_t *)ent != strat_vptr)
            continue;
        uint8_t *s = *(uint8_t **)(ent + 0x2b8);
        if (!s || s[0x64] || *(int *)(s + 0x70))
            continue;
        int added, h = hs_ins(s, T_CAND, &added);
        if (h < 0)
            return 0;
        if (!added)
            hs_tag[h] = T_DUP;
    }
    for (uint8_t **p = *(uint8_t ***)(scene + 0x9c), **pe = *(uint8_t ***)(scene + 0xa0); p < pe; p++) {
        uint8_t *ent = *p;
        if (ent && *(uintptr_t *)ent == strat_vptr) {
            uint8_t *s = *(uint8_t **)(ent + 0x2b8);
            int h = s ? hs_find(s) : -1;
            if (h >= 0)
                hs_tag[h] = T_DUP;
        }
    }
    return 1;
}
static void ske_after_tick2(uint8_t *ag) {
    if (ske_state == 2)
        return;
    if (ske_state == 0) {
        uint8_t *m = sk_mission, *scene = m ? *(uint8_t **)m : 0;
        if (!scene || sk_async || !ske_build(scene)) {
            ske_state = 2;
            ske_off_fr++;
            return;
        }
        sk_built = 1;
        sk_scene = scene;
        sk_active = 1;
        sk_phase = 1;
        sk_pre_ok = 0;
        ske_n = ske_seen = 0;
        ske_dt_bits = pg_agent_dt_bits;
        ske_state = 1;
    }
    uint8_t *ent = *(uint8_t **)(ag + 0x4f8);
    if (!ent || *(uintptr_t *)ent != strat_vptr)
        return;
    uint8_t *s = *(uint8_t **)(ent + 0x2b8);
    if (!s || s[0x64] || *(int *)(s + 0x70))
        return;
    int h = hs_find(s);
    if (h < 0 || hs_tag[h] != T_CAND || sk_has_particles(s))
        return;
    float dt;
    memcpy(&dt, &ske_dt_bits, 4);
    if (skc_pick() && skc_take(s, dt, 1)) {
        hs_tag[h] = T_CHK;
        return;
    }
    uint8_t *item = far_item(ent, s);
    if (sk_async) {
        if (skq_n >= SK_MAX)
            return; /* stays a candidate: the pre-pass or the engine */
        skq_push(item);
    } else {
        sk_list[0] = item;
        if (!skq_open(1, dt, 0)) {
            ske_state = 2;
            ske_off_fr++;
            return;
        }
    }
    hs_tag[h] = T_EARLY;
    ske_n++;
    ske_items++;
}

/* ---- pre-pass (rglScene::tick entry) ------------------------------------------------------------ */
static void sk_prepass(uint8_t *scene, float dt) {
    uint32_t t0 = NOW(), dtb;
    memcpy(&dtb, &dt, 4);
    viewer_update(scene);
    sk_frame_no++;
    if (sk_built && scene != sk_scene)
        sk_viol_note(1);
    /* early items used another dt: cannot be undone (also when a barrier already closed the queue) */
    if (dtb != ske_dt_bits && (sk_async || (sk_built && ske_n))) {
        sk_viol_note(2);
        if (sk_async)
            sk_join();
    }
    if (!sk_built) {
        hs_new_epoch();
        sk_built = 1;
        sk_scene = scene;
        ske_n = ske_seen = 0;
    }
    ske_state = 2;
    sk_phase = 2;
    sk_active = 1;
    int base = sk_async ? skq_n : 0, n = base, dup = 0;
    for (uint8_t **b = *(uint8_t ***)(scene + 0x90), **e = *(uint8_t ***)(scene + 0x94); b < e; b++) {
        uint8_t *ent = *b;
        if (!ent || *(uintptr_t *)ent != strat_vptr)
            continue;
        uint8_t *s = *(uint8_t **)(ent + 0x2b8);
        if (!s || s[0x64] || *(int *)(s + 0x70))
            continue;
        int h = hs_find(s), added;
        if (h >= 0 && hs_tag[h] == T_EARLY) { /* queued after its tick2 (particles checked there) */
            hs_tag[h] = T_ESEEN;
            ske_seen++;
            if (skc_on && sk_has_particles(s)) /* check runs: particles appeared after its tick2 */
                sk_viol_note(9);
            continue;
        }
        if (sk_has_particles(s))
            continue;
        h = hs_ins(s, T_PRE, &added);
        if (h < 0) {
            sk_nofit++;
            break; /* the rest goes the engine's way */
        }
        if (!added) {
            int t = hs_tag[h];
            if (t == T_CHK)
                continue;
            if (t == T_CAND || t == T_DEAD) {
                hs_tag[h] = T_PRE;
            } else { /* one skeleton on two entities */
                if (t == T_ESEEN)
                    sk_viol_note(3);
                dup = 1;
                continue;
            }
        }
        if (n >= SK_MAX) {
            hs_tag[h] = T_CAND;
            sk_nofit++;
            continue;
        }
        if (skc_pick() && skc_take(s, dt, 2)) {
            hs_tag[h] = T_CHK;
            continue;
        }
        sk_list[n++] = far_item(ent, s);
    }
    /* entities added this frame (scene +0x9c..+0xa0) are appended to the list and ticked after
     * the pre-pass: if one of them shares a listed skeleton, leave the pre-pass items to the engine */
    for (uint8_t **p = *(uint8_t ***)(scene + 0x9c), **pe = *(uint8_t ***)(scene + 0xa0); p < pe; p++) {
        uint8_t *ent = *p;
        if (ent && *(uintptr_t *)ent == strat_vptr) {
            uint8_t *s = *(uint8_t **)(ent + 0x2b8);
            int t = s ? hs_tag_of(s) : T_NONE;
            if (t == T_PRE)
                dup = 1;
            else if (t == T_EARLY || t == T_ESEEN)
                sk_viol_note(4);
        }
    }
    if (ske_seen < ske_n) { /* early items no longer in the scene list */
        sk_viol += ske_n - ske_seen - 1;
        sk_viol_note(5);
    }
    if (dup) {
        sk_pre_dup++;
        n = base;
    }
    sk_pre_ok = !dup;
    int add = n - base;
    if (sk_async) {
        __sync_synchronize();
        skq_n = n;
        __sync_synchronize();
        skq_closed = 1;
    } else if (add > 0) {
        if (add > 1 && skq_open(add, dt, 1)) {
            if (!ska_on)
                sk_join(); /* synchronous split: split here, wait here */
        } else {
            for (int i = 0; i < add; i++)
                sk_eval_item(sk_list[i], dt);
            sk_gi += add;
        }
    }
    sk_items += ske_n + add;
    sk_frames++;
    pk_us[P_SKMT] += NOW() - t0;
    pk_n[P_SKMT]++;
}

/* perfgame.c mtick_hook, around Mission::tick */
void pg2_mtick_begin(uint8_t *mission) {
    if (!sk_gtid)
        sk_gtid = sceKernelGetThreadId();
    if (sk_async)
        sk_join();
    sk_mission = mission;
    sk_active = 0;
    sk_built = 0;
    sk_phase = 0;
    ske_state = ske_on ? 0 : 2;
    skc_s = 0;
    skc_ord = 0;
    skc_target = (int)((skc_frame++ * 7u) % 48u);
}
void pg2_mtick_end(void) {
    if (sk_async)
        sk_join();
    if (sk_built && sk_phase == 1 && ske_n) /* early items, but no mission scene tick followed */
        sk_viol_note(6);
    sk_active = 0;
    sk_built = 0;
    sk_phase = 0;
    ske_state = 2;
    skc_s = 0;
}

/* perfgame.c stick_hook, mission scene only (lr 0xe5a84), around the original rglScene::tick */
void pg2_scene_pre(uint8_t *scene, uint32_t dt_bits) {
    rp_scene = scene;
    pg2_mscene = scene;
    if (skmt_on && tac_o && sfd_o) {
        float dt;
        memcpy(&dt, &dt_bits, 4);
        sk_prepass(scene, dt);
    }
}
void pg2_scene_post(void) {
    sk_join();
    skc_compare();
    sk_active = 0;
    sk_built = 0;
    sk_phase = 0;
    rp_scene = 0;
}

/* ---- the world map scene's rglScene::tick (perfgame.c stick_hook, lr 0x32b6f0) ------------------
 * The grid re-plot test (replot_h) and, with it, the idle particle
 * skip (psys_h) also run for the map scene. Both are scene-generic: replot_h reads the scene's grid
 * dims/origin/size exactly like rglScene_map::insert_entity 0x201944 (the map scene's re-plot calls the
 * same function), no map entity has a skeleton, and nothing on the map reads the order inside a cell
 * list (get_entities_near_box, get_intersecting_entities and world_raycast_closest are mission-only;
 * rglScene::render walks the +0x90 vector). Each entity keeps the same set of cells. The simulation's
 * random stream is untouched: no particle system that would draw is ever skipped (psys_h skips only
 * systems with no particles and nothing to emit, which return before any draw).
 * Off: ux0:data/warband/nomapreplot (also off with noreplot). */
static int mrp_on;
void pg2_mapscene_pre(uint8_t *scene) {
    if (mrp_on)
        rp_scene = scene;
}
void pg2_mapscene_post(void) {
    rp_scene = 0;
}

/* ---- rglSkeleton::tick(skel, entity, float dt, frame&) ---------------------------------------- */
static void (*skt_o)(uint8_t *, uint8_t *, uint32_t, void *);
static void skt_h(uint8_t *s, uint8_t *ent, uint32_t dt, void *fr) {
    if (sk_active) {
        int t = hs_tag_of(s);
        if (sk_evald(t)) {
            if ((uintptr_t)__builtin_return_address(0) == strat_tick_ret) {
                sk_skipped++; /* evaluated by the queue; the tail has nothing to do */
                return;
            }
            sk_barrier(s, 1);
        }
    }
    pal_bones_changed();
#ifndef WARBAND_RELEASE
    pk_n[P_SKTICK]++;
    skt_bones += *(int *)s;
    skt_ch += *(int *)(s + 0x4c);
    if (s[0x64])
        skt_frozen++;
    else if (*(int *)(s + 0x70))
        skt_static++;
    if (!pg_sample) {
        skt_o(s, ent, dt, fr);
        return;
    }
    uint32_t t0 = NOW();
    skt_o(s, ent, dt, fr);
    pk_us[P_SKTICK] += NOW() - t0;
#else
    skt_o(s, ent, dt, fr);
#endif
}

/* ---- barriers: rglScene::do_remove(scene, id) and rglSkeleton::~rglSkeleton (D2) ------------ */
/* the removed entity is found by id (+8) like do_remove does; only one holding a queued skeleton
 * matters (its memory is covered by the destructor hook; this keeps the join before the removal) */
static uint64_t (*drm_o)(W4P);
static uint64_t drm_h(W4P) {
    uint8_t *scene = (uint8_t *)a0;
    if (sk_active && scene == sk_scene && sceKernelGetThreadId() == sk_gtid) {
        for (int l = 0; l < 2; l++) {
            uint8_t **b = *(uint8_t ***)(scene + (l ? 0x9c : 0x90)), **e = *(uint8_t ***)(scene + (l ? 0xa0 : 0x94));
            for (; b < e; b++) {
                uint8_t *ent = *b;
                if (!ent || *(uint32_t *)(ent + 8) != a1 || *(uintptr_t *)ent != strat_vptr)
                    continue;
                uint8_t *s = *(uint8_t **)(ent + 0x2b8);
                if (s && sk_evald(hs_tag_of(s))) {
                    skb_hit[sk_phase][3]++;
                    if (sk_phase == 1)
                        sk_viol_note(8);
                    if (sk_async) {
                        sk_join();
                        skb_join++;
                    }
                }
            }
        }
    }
    return drm_o(W4A);
}
static uint64_t (*skd_o)(W4P);
static uint64_t skd_h(W4P) {
    uint8_t *s = (uint8_t *)a0;
    if (sk_active && sceKernelGetThreadId() == sk_gtid) {
        int h = hs_find(s);
        if (h >= 0) {
            int t = hs_tag[h];
            if (sk_evald(t)) {
                skb_hit[sk_phase][2]++;
                if (sk_async) {
                    sk_join();
                    skb_join++;
                }
                if (t == T_EARLY || t == T_ESEEN) { /* evaluated and gone: not a violation */
                    ske_n--;
                    if (t == T_ESEEN)
                        ske_seen--;
                }
            }
            if (skc_s == s)
                skc_s = 0;
            hs_tag[h] = T_DEAD;
        }
    }
    return skd_o(W4A);
}

/* ---- rglParticle_system::tick(ps, const float &dt, const rglMatrix_frame &f) ----------------
 * A system with no particles (+0xc == +0x10) and nothing to emit (+0x198 < 1) only rebuilds its
 * world frame (+0xf0..+0x128 from f and its local frame) and stores +0x1a8 = sqrtf(0) = 0, then
 * returns at 0x1e7480 before any random number. That frame is read only by the next tick itself
 * (and start_up_particle, called from tick after rebuilding it); rglParticle_system::render and the
 * callers do not read it. So when +0x1a8 is already 0 and f is not the system's own +0xf0 (the scene
 * pass at 0x201894 passes ps+0xf0, which would make the frame depend on its previous value), the call
 * is skipped: every later result is the same. Mission scene tick and the world map scene tick. Off: nopsysidle. Check:
 * psyschk (1 of 32 skippable calls runs the engine and compares the whole object except the frame,
 * and vc_rand_seed). */
static int psi_on, psi_chk;
static uint32_t *psi_seed;
static uint64_t (*psys_o)(W4P);
static volatile uint32_t psi_n[4], psi_idle[4], psi_skip, psi_chk_n, psi_chk_bad;
static uint32_t psi_n_last[4], psi_idle_last[4], psi_skip_last, psi_chk_n_last, psi_chk_bad_last, psi_ctr;
static uint64_t psys_h(W4P) {
    uint8_t *ps = (uint8_t *)a0;
    uintptr_t lr = (uintptr_t)__builtin_return_address(0) - so_mod.text_base;
    int site = lr == 0x203838 ? 0 : lr == 0x201898 ? 1 : lr == 0x1dea30 ? 2 : 3;
    pk_n[P_PSYS]++;
    psi_n[site]++;
    if (rp_scene && (const uint8_t *)a2 != ps + 0xf0 && *(uint32_t *)(ps + 0xc) == *(uint32_t *)(ps + 0x10) &&
        *(int32_t *)(ps + 0x198) < 1 && *(uint32_t *)(ps + 0x1a8) == 0) {
        psi_idle[site]++;
        if (psi_on) {
            if (!psi_chk || (++psi_ctr & 31)) {
                psi_skip++;
                return 0;
            }
            uint8_t snap[0x1b8];
            memcpy(snap, ps, sizeof(snap));
            uint32_t seed = psi_seed ? *psi_seed : 0;
            psys_o(W4A);
            psi_chk_n++;
            int bad = memcmp(ps, snap, 0xf0) || memcmp(ps + 0x12c, snap + 0x12c, sizeof(snap) - 0x12c) ||
                      (psi_seed && *psi_seed != seed);
            if (bad) {
                psi_chk_bad++;
                static int once;
                if (!once++) {
                    int o = 0;
                    while (o < (int)sizeof(snap) && (ps[o] == snap[o] || (o >= 0xf0 && o < 0x12c)))
                        o++;
                    sceClibPrintf("[psyschk] MISMATCH: first byte +0x%x, seed %s\n", o,
                                  psi_seed && *psi_seed != seed ? "changed" : "same");
                }
            }
            return 0;
        }
    }
    if (!pg_sample)
        return psys_o(W4A);
    uint32_t t0 = NOW();
    uint64_t r = psys_o(W4A);
    pk_us[P_PSYS] += NOW() - t0;
    return r;
}

/* ---- sqrtf for the engine (dynlib.c): the operation newlib's wrapper performs, minus errno ----- */
__attribute__((naked, target("arm"))) float sqrtf_vfp(float x) {
    __asm__ volatile("vmov s0, r0\n\t"
                     "vsqrt.f32 s0, s0\n\t"
                     "vmov r0, s0\n\t"
                     "bx lr\n\t");
}

/* ---- one-entry fmodf memo at rglParticle_system::tick 0x1e7234 ------------------------------------
 * The call is fmodf(l2f(timer[+0x1b4]) / 1e5, 4000.0f), once per particle of a turbulent system
 * (+0x1c > 0.01): the same input for every particle of a system in a frame. newlib's fmodf is a pure
 * function of its two argument bit patterns (integer fdlibm e_fmodf.c; only a subnormal result goes
 * through a float multiply, so those are never kept), and with finite x and finite normal y its
 * wrapper touches no errno (its y == 0 test is a vcmp: under FPSCR flush-to-zero a subnormal y would
 * take the errno path, so subnormal y is excluded too). A hit returns the bits fmodf returned
 * for the same input bits; NaN/inf x and NaN/inf/zero/subnormal y always go to fmodf. Single owner: the memo is read and
 * written only by one thread (the first caller, told apart by TPIDRURO, the per-thread TLS register),
 * and only once another thread has been seen with a different TPIDRURO (boot thread or the skeleton
 * worker), so no entry is ever shared between threads; every other thread calls fmodf.
 * Off: ux0:data/warband/nopsfmod.
 * (The three floorf calls of rgl_turbulance 0x1e7f6c/80/9c already go to enghot_floorf through the
 * engine's floorf import (enghot.c): bit-exact, off with nofastfloor.) */
static int psf_on;
static volatile int psf_state; /* 0 undecided, 1 memo on (owner known), 2 deciding, -1 off */
static uint32_t psf_boot_tp, psf_owner_tp;
static SceUID psf_boot_tid;
static uint32_t psf_x, psf_y, psf_v, psf_has;
static float (*volatile psf_fn)(float, float) = fmodf; /* newlib's, the engine's fmodf import (dynlib.c) */
static inline uint32_t f2u(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}
static inline float u2f(uint32_t u) {
    float f;
    memcpy(&f, &u, 4);
    return f;
}
static void psf_decide(uint32_t tp) {
    if (!__sync_bool_compare_and_swap(&psf_state, 0, 2))
        return;
    SceUID tid = sceKernelGetThreadId();
    int st = 0;
    if (tid != psf_boot_tid)
        st = tp != psf_boot_tp && tp ? 1 : -1;
    else if (psf_wk_tp)
        st = tp != psf_wk_tp && tp ? 1 : -1;
    if (st == 1)
        psf_owner_tp = tp;
    __sync_synchronize();
    psf_state = st; /* 0 again: the boot thread called first and no worker yet, decide later */
}
float pg2_psys_fmodf(float x, float y) {
    uint32_t kx = f2u(x), ky = f2u(y);
    if ((kx & 0x7f800000u) == 0x7f800000u || (ky & 0x7f800000u) == 0x7f800000u || !(ky & 0x7f800000u))
        return psf_fn(x, y);
    uint32_t tp = read_tp();
    int st = psf_state;
    if (st != 1) {
        if (st == 0)
            psf_decide(tp);
        return psf_fn(x, y);
    }
    if (tp != psf_owner_tp)
        return psf_fn(x, y);
    if (psf_has && psf_x == kx && psf_y == ky)
        return u2f(psf_v);
    float r = psf_fn(x, y);
    uint32_t kr = f2u(r);
    if (!(kr & 0x7f800000u) && (kr & 0x7fffffu))
        return r; /* subnormal result: e_fmodf.c makes it with a multiply (FPSCR flush mode), not kept */
    psf_x = kx;
    psf_y = ky;
    psf_v = f2u(r);
    psf_has = 1;
    return r;
}
static uint32_t bl_word(uintptr_t at, uintptr_t to) {
    return 0xEB000000u | ((uint32_t)((int32_t)(to - (at + 8)) >> 2) & 0x00FFFFFFu);
}
/* the BL at text+site must call text+target; it then calls fn through an 8-byte veneer (ptick.c way).
 * Any target (a PLT stub or an engine function), used by perfmap.c too */
int pg2_patch_bl(uint32_t site, uint32_t target, uintptr_t fn) {
    uintptr_t at = so_mod.text_base + site;
    if (*(uint32_t *)at != bl_word(at, so_mod.text_base + target) ||
        so_mod.patch_head + 8 > so_mod.patch_base + so_mod.patch_size)
        return 0;
    uint32_t *vn = (uint32_t *)so_mod.patch_head;
    int32_t d = (int32_t)((uintptr_t)vn - (at + 8));
    if (d < -(32 << 20) || d >= (32 << 20) || (d & 3))
        return 0;
    so_mod.patch_head += 8;
    vn[0] = 0xE51FF004; /* ldr pc, [pc, #-4] */
    vn[1] = (uint32_t)fn;
    kuKernelFlushCaches(vn, 8);
    uint32_t w = bl_word(at, (uintptr_t)vn);
    kuKernelCpuUnrestrictedMemcpy((void *)at, &w, 4);
    kuKernelFlushCaches((void *)at, 4);
    return 1;
}
static int psf_patch_site(uint32_t site, uint32_t plt, uintptr_t fn) {
    return pg2_patch_bl(site, plt, fn);
}

/* ---- install --------------------------------------------------------------------------------- */
#define HOOKA(addr, hook, var, e0, e1) do {                                         \
        static const uint32_t ex_[2] = { e0, e1 };                                 \
        *(uintptr_t *)&var = make_trampoline(so_mod.text_base + (addr), (uintptr_t)&hook, ex_); \
        if (!var) failed++;                                                         \
    } while (0)
#define HP(addr, id, e0, e1) HOOKA(addr, h_##id, o_##id, e0, e1)

void perfgame2_patch(void) {
    int failed = 0;
    replot_on = !dev_file(DATA_PATH "noreplot");
    skmt_on = !dev_file(DATA_PATH "noskelmt"); /* on by default */
    /* Mission::tick */
#ifndef WARBAND_RELEASE /* measurement only ([gth2] probe, [hitch] trig): not in release */
    HP(0xadec4, P_TRIG, 0xE92D4BF0, 0xED2D8B02);    /* Trigger::tick */
#endif
    HP(0x1aab3c, P_STRIG, 0xE92D4FF0, 0xED2D8B06);  /* Simple_trigger_list::tick */
    HP(0x1ad754, P_RUNAUX, 0xE92D4FF0, 0xE24DDFE9); /* Statement_block::run_aux */
#ifndef WARBAND_RELEASE /* measurement-only probes ([gth2]-[gth4]), not in release */
    HP(0xd15e4, P_MISSILE, 0xE92D4FF0, 0xED2D8B0E); /* Missile::tick */
    HP(0xfa740, P_CLSN, 0xE92D4FF0, 0xED2D8B10);    /* Mission::check_attack_clsn */
    HP(0x121890, P_MOBJ, 0xE92D4BF0, 0xED2D8B06);   /* Mission_object::tick */
#endif
#ifndef WARBAND_RELEASE /* measurement only (skelearly is off in release) */
    HP(0x9b918, P_TICK2, 0xE92D4FF0, 0xE24DD054);   /* Agent::tick2 */
#endif
#ifndef WARBAND_RELEASE /* measurement-only probes ([gth2]-[gth4]), not in release */
    HP(0x9bff0, P_TCHAN, 0xE92D4FF0, 0xED2D8B10);   /* Agent::tick_action_channels */
    HP(0x10eae0, P_GROUPS, 0xE92D4FF0, 0xED2D8B10); /* Mission::update_agent_groups */
    HP(0x10fee0, P_COUNTS, 0xE92D47F0, 0xE24DD0C0); /* Mission::update_agent_counts */
    HP(0xccb28, P_FADE, 0xE92D4FF0, 0xED2D8B02);    /* Fading_out_entity::tick */
#endif
    /* Agent::tick */
#ifndef WARBAND_RELEASE /* measurement-only probes ([gth2]-[gth4]), not in release */
    HP(0x7bb98, P_MOVE, 0xE92D4FF0, 0xED2D8B06);    /* handle_movement_actions */
    HP(0x8fac0, P_COMBAT, 0xE92D4FF0, 0xE24DD094);  /* handle_combat_actions */
    HP(0x8a2a0, P_MELEE, 0xE92D4FF0, 0xED2D8B04);   /* handle_combat_actions_melee */
    HP(0x8c3c0, P_RANGED, 0xE92D4FF0, 0xED2D8B04);  /* handle_combat_actions_ranged */
    HP(0x97dec, P_BLOWS, 0xE92D4FF0, 0xED2D8B10);   /* handle_blows */
    HP(0x905f4, P_AIINP, 0xE92D4FF0, 0xE24DD00C);   /* get_ai_input */
    HP(0x90dd8, P_DYNAM, 0xE92D4FF0, 0xED2D8B10);   /* do_dynamics */
    HP(0x79104, P_ORDER, 0xE92D4FF0, 0xED2D8B04);   /* handle_order_actions */
    HP(0x94e94, P_CHANP, 0xE92D4FF0, 0xED2D8B10);   /* handle_channel_progress */
    HP(0x86880, P_AIMERR, 0xE92D4FF0, 0xED2D8B10);  /* handle_aiming_error */
    HP(0x65324, P_AIMOVE, 0xE92D4FF0, 0xED2D8B10);  /* do_ai_movement */
#endif
    /* rglScene::tick */
#ifndef WARBAND_RELEASE /* measurement-only probes ([gth2]-[gth4]), not in release */
    HP(0x20363c, P_SETICK, 0xE92D41F0, 0xE24DD088);  /* rglStrategic_entity::tick */
    HP(0x203aa4, P_PRETICK, 0xE92D4830, 0xED2D8B0A); /* rglStrategic_entity::pre_tick */
#endif
    HOOKA(0x2096cc, skt_h, skt_o, 0xE92D4FF0, 0xE24DD0D4); /* rglSkeleton::tick */
    HOOKA(0x2086e0, sfd_h, sfd_o, 0xE92D4FF0, 0xED2D8B10); /* rglSkeleton::setup_frames_dynamic */
    HOOKA(0x209954, tac_h, tac_o, 0xE92D41F0, 0xED2D8B0A); /* rglSkeleton::tick_anim_channels */
    HOOKA(0x9f26c, frz_h, frz_o, 0xE92D47F0, 0xE24DD040);  /* rglSkeleton::freeze */
#ifndef WARBAND_RELEASE /* measurement-only probes ([gth2]-[gth4]), not in release */
    HP(0x201944, P_INSERT, 0xE92D47F0, 0xE1A09001);  /* rglScene_map::insert_entity */
    HP(0x20337c, P_GRIDINS, 0xE92D41F0, 0xE24DD008); /* rglScene_map::grid_insert_entity */
#endif
    HOOKA(0x1e6fa8, psys_h, psys_o, 0xE92D4FF0, 0xED2D8B10); /* rglParticle_system::tick (idle skip) */
    HOOKA(0x203004, drm_h, drm_o, 0xE92D4FF0, 0xE24DD014);   /* rglScene::do_remove (barrier) */
    HOOKA(0x206340, skd_h, skd_o, 0xE92D4BF0, 0xE1A08000);   /* rglSkeleton::~rglSkeleton (barrier) */
#ifndef WARBAND_RELEASE /* measurement-only probes ([gth2]-[gth4]), not in release */
    HP(0x20ac20, P_EVALI, 0xE92D4FF0, 0xE24DD00C);   /* rglSkeleton::evaluate_interval */
    HP(0x2095b0, P_GQUAT, 0xE92D41F0, 0xED2D8B02);   /* rglSkeleton::get_global_quat */
#endif
    /* display */
#ifndef WARBAND_RELEASE /* measurement-only probes ([gth2]-[gth4]), not in release */
    HP(0x274244, P_WIDGET, 0xE92D47F0, 0xED2D8B08);   /* rglScene_widget::render */
#endif
    HP(0x201e3c, P_SRENDER, 0xE92D4FF0, 0xED2D8B08);  /* rglScene::render */
#ifndef WARBAND_RELEASE /* measurement-only probes ([gth2]-[gth4]), not in release */
    HP(0x203db8, P_SERENDER, 0xE92D4070, 0xE1A04000); /* rglStrategic_entity::render */
#endif
#ifndef WARBAND_RELEASE /* measurement only ([gth4] in-skeleton counts) */
    HP(0x1d85f0, P_SKRENDER, 0xE92D4FF0, 0xE24DD08C); /* rglSkeleton::render */
#endif
    HOOKA(0x20a438, def_h, def_o, 0xE92D4FF0, 0xED2D8B10); /* rglSkeleton::deform_mesh_Imp */
    HP(0x1df0a4, P_M2M, 0xE92D4FF0, 0xED2D8B08);      /* rglMesh::render_mesh_to_mesh */
#ifndef WARBAND_RELEASE /* measurement-only probes ([gth2]-[gth4]), not in release */
    HP(0x20489c, P_SHADOW, 0xE92D47F0, 0xE24DDE12);   /* rglStrategic_entity::render_simple_shadow */
    HP(0x20539c, P_BSM, 0xE92D4FF0, 0xED2D8B10);      /* rglStrategic_entity::build_shadow_mesh */
    HP(0x204cc8, P_QUADS, 0xE92D4FF0, 0xED2D8B10);    /* rglStrategic_entity::get_shadow_quads */
#endif
#ifndef WARBAND_RELEASE /* measurement only ([gth4] count) */
    HP(0x1f08ac, P_ADDMESH, 0xE92D4FF0, 0xE24DD014);  /* rglRenderer::add_mesh_to_render */
#endif
#ifndef WARBAND_RELEASE /* measurement-only probes ([gth2]-[gth4]), not in release */
    HP(0x202588, P_ENCL, 0xE92D48F0, 0xED2D8B10);     /* rglFrustum::encloses_bounding_box */
#endif
    HOOKA(0x1ec694, ra_h, ra_o, 0xE92D4FF0, 0xE24DD074); /* rglRenderer::render_all (GL thread) */
    gov_gl_hooked = ra_o != NULL; /* memgov gate */
    HOOKA(0x1ed040, cprc_h, cprc_o, 0xE92D4070, 0xED2D8B10); /* rglRender_context::copy_from_rc */
    HOOKA(0x1ed334, prc_h, prc_o, 0xE92D4FF0, 0xE24DD01C);   /* rglRenderer::prepare_render_contexts */
    es_on = !dev_file(DATA_PATH "noentscratch");
    HOOKA(0xaebb4, gen_h, gen_o, 0xE92D4FF0, 0xE24DD014); /* rglScene_map::get_entities_near_box */
    if (!gen_o)
        es_on = 0;

    /* re_plot_body: 8 bytes, replaced whole (no trampoline needed) */
    uintptr_t rp = so_mod.text_base + 0x203f78;
    if (*(uint32_t *)rp == 0xE3A00001 && *(uint32_t *)(rp + 4) == 0xE12FFF1E)
        hook_addr(rp, (uintptr_t)&replot_h);
    else {
        replot_on = 0;
        failed++;
    }

    /* the re-plot test (and the idle particle skip) for the world map scene too */
    mrp_on = replot_on && !port_flag("nomapreplot");
    /* fmodf memo at the particle tick's turbulence call */
    psf_boot_tp = read_tp();
    psf_boot_tid = sceKernelGetThreadId();
    psf_on = !port_flag("nopsfmod");
    if (psf_on && !psf_patch_site(0x1e7234, 0x512b0, (uintptr_t)&pg2_psys_fmodf)) {
        psf_on = 0;
        failed++;
    }
    sceClibPrintf("[c80] map scene re-plot test + idle particle skip %s; particle fmodf memo %s\n",
                  mrp_on ? "on" : replot_on ? "off (nomapreplot)" : "off (noreplot)",
                  psf_on ? "on" : "off");
    void pmap_patch(void);
    pmap_patch(); /* perfmap.c: mraymerge, trkfast */

    uintptr_t vt = so_symbol(&so_mod, "_ZTV19rglStrategic_entity");
    strat_vptr = vt ? vt + 8 : 0;
    strat_tick_ret = so_mod.text_base + 0x2038a4;
    if (skmt_on && (!strat_vptr || !skt_o || !sfd_o || !tac_o))
        skmt_on = 0;

    /* Trigger::tick probe (test builds), simple trigger spreading (strigspread.c), native scripts (nativescr.c) */
#ifndef WARBAND_RELEASE
    gtrig_ret = so_mod.text_base + 0x32ae40; /* Game::tick: bl Trigger::tick at 0x32ae3c */
    if (*(uint32_t *)(gtrig_ret - 4) != 0xEBF60C20)
        gtrig_ret = 0;
#endif
    ss_init(o_P_STRIG && o_P_RUNAUX);
    nscr_init(o_P_RUNAUX != NULL);
    /* skeleton evaluation overlapped with the scene tick (skelasync, skelearly) */
    tick2_ret = so_mod.text_base + 0xe5890;
    ska_on = skmt_on && drm_o && skd_o && frz_o && !dev_file(DATA_PATH "noskelasync");
    ske_on = ska_on && o_P_TICK2 && dev_file(DATA_PATH "skelearly"); /* off by default, skchk could not verify it */
    skc_on = skmt_on && dev_file(DATA_PATH "skchk");
    if (skc_on) {
        skc_buf = memalign(64, 2 * SKC_SZ);
        if (!skc_buf)
            skc_on = 0;
    }
    cur_mission_p = so_symbol(&so_mod, "cur_mission");
    psi_seed = (uint32_t *)so_symbol(&so_mod, "vc_rand_seed");
    psi_on = psys_o && !dev_file(DATA_PATH "nopsysidle");
    psi_chk = psi_on && dev_file(DATA_PATH "psyschk");
    {
        int e1, e2, v;
        v = file_num(DATA_PATH "skelfar", 25, &e1);
        skf_m = v;
        skf_d2 = (float)(v * v);
        v = file_num(DATA_PATH "skelfar2", 60, &e2);
        skf2_d2 = (float)(v * v);
        skf_on = skmt_on && (e1 || e2);
        skf2_on = skf_on && e2;
        v = file_num(DATA_PATH "aifar", 25, &e1);
        aif_m = v;
        aif_d2 = (float)(v * v);
        v = file_num(DATA_PATH "aifar2", 60, &e2);
        aif2_d2 = (float)(v * v);
        aif_on = e1 || e2;
        aif2_on = e2;
    }
    sceClibPrintf("[c23] skeleton queue during the scene tick %s, from tick2 %s%s; idle particle skip %s%s;"
                  " skelfar %s, aifar %s\n",
                  ska_on ? "on" : "off (noskelasync)", ske_on ? "on (skelearly)" : "off",
                  skc_on ? " + skchk" : "", psi_on ? "on" : "off (nopsysidle)", psi_chk ? " + psyschk" : "",
                  !skf_on ? "off" : skf2_on ? "2 bands" : "1 band", !aif_on ? "off" : aif2_on ? "2 bands" : "1 band");
    if (skf_on)
        sceClibPrintf("[c23] skelfar: pose every 2nd frame beyond %d m%s (visible option)\n", skf_m,
                      skf2_on ? ", every 4th beyond skelfar2" : "");
    if (aif_on)
        sceClibPrintf("[c23] aifar: AI think period x2 beyond %d m%s (changes battles)\n", aif_m,
                      aif2_on ? ", x4 beyond aifar2" : "");

    /* palette cache */
    pal_on = !dev_file(DATA_PATH "nopalcache");
    pal_chk = dev_file(DATA_PATH "palchk");
    if (pal_on && (!strat_vptr || !def_o || !o_P_SRENDER || !sfd_o || !tac_o || !skt_o || !frz_o))
        pal_on = 0;
    if (pal_on) {
        pal_pool = memalign(64, PAL_MATS * 64);
        if (!pal_pool)
            pal_on = 0;
    }
    fake_w[0x191] = fake_g[0x191] = 1;
    *(uint8_t **)(fake_w + 0x134) = *(uint8_t **)(fake_g + 0x134) = fake_mat;
    *(uint8_t **)(fake_mat + 0x14c) = fake_sh;
    *(uint32_t *)(fake_sh + 0xa0) = 0x80000000u;

    /* fill_buffers tail: jump at 0x1ed9e4 (after the first pass) to fb_tail_stub */
    fillmt_on = !dev_file(DATA_PATH "nofillmt");
    int fbt = 0;
    {
        uintptr_t tb = so_mod.text_base;
        static const struct { uint32_t at, w; } fx[] = {
            { 0x1ed9e4, 0xE59D9000 }, { 0x1ed9e8, 0xE1A0A004 }, { 0x1ed9ec, 0xE3500000 },
            { 0x1eda00, 0xE5D61814 }, { 0x1eda28, 0xE5900834 }, { 0x1eda30, 0xE591100C },
            { 0x1eda34, 0xE12FFF31 }, { 0x1eda74, 0xE5B6183C }, { 0x1eda8c, 0xE5901834 },
            { 0x1eda90, 0xEB000FC2 }, { 0x1eda98, 0xE5800830 }, { 0x1edab8, 0xE3A00001 },
            { 0x1edabc, 0xE28DD024 }, { 0x1edac0, 0xE8BD8FF0 }, { 0x1ed53c, 0 /* hooked */ },
        };
        int ok = 1;
        for (unsigned i = 0; ok && i < sizeof(fx) / sizeof(fx[0]); i++)
            if (fx[i].w && *(uint32_t *)(tb + fx[i].at) != fx[i].w)
                ok = 0;
        fb_recs = ok ? malloc(FB_MAX * sizeof(uint8_t *)) : NULL;
        if (ok && fb_recs) {
            fb_prep = (void *)(tb + 0x1f19a0); /* rglRender_rec_copy_data::prepare_from_mesh */
            hook_addr(tb + 0x1ed9e4, (uintptr_t)&fb_tail_stub);
            fbt = 1;
        } else {
            sceClibPrintf("[fill] fill_buffers tail patch site mismatch, engine passes kept\n");
            failed++;
        }
    }
    if (!fbt)
        fillmt_on = 0;

    /* perfgame3.c: m2m in C / async, vertex buffer fill, index upload, GL post probes, options */
    void perfgame3_patch(void *m2m_engine_fn);
    perfgame3_patch((void *)o_P_M2M);
    int pg3_m2m_async_on(void);
    pal_m2m_want = o_P_SRENDER && pg3_m2m_async_on(); /* off files, site check and reset_rc hook */
#ifndef WARBAND_RELEASE /* measurement switches, not in release */
    {
        int fd = sceIoOpen(DATA_PATH "glpostspin", SCE_O_RDONLY, 0);
        if (fd >= 0) {
            char nb[8] = { 0 };
            int k = sceIoRead(fd, nb, sizeof(nb) - 1), v = 0;
            sceIoClose(fd);
            for (int i = 0; i < k && nb[i] >= '0' && nb[i] <= '9'; i++)
                v = v * 10 + nb[i] - '0';
            gl_postspin_us = (v ? v : 5) * 1000;
            sceClibPrintf("[c22] glpostspin: %u ms busy wait after every render_all (measurement)\n", gl_postspin_us / 1000);
        }
        if (dev_file(DATA_PATH "glserialspin")) {
            gl_serialspin_us = 2000;
            sceClibPrintf("[c22] glserialspin: 2 ms busy wait in render_all's serial part (measurement)\n");
        }
    }
#endif
    if (skmt_on || pal_on || fillmt_on || pal_m2m_want)
        sk_start_worker();
    sceClibPrintf(
#ifdef WARBAND_RELEASE
                  "[perfgame2] %d hooks failed; grid re-plot skip %s; skeleton worker %s; entity query scratch %s\n",
#else
                  "[gth2] probes on, %d failed; grid re-plot skip %s; skeleton worker %s; entity query scratch %s\n",
#endif
                  failed, replot_on ? "on" : "off (noreplot)", skmt_on ? "on" : "off (noskelmt)",
                  es_on ? "on" : "off (noentscratch)");
    sceClibPrintf("[c21] palette cache %s%s (pool %u KB); fill_buffers tail %s, records split with the worker %s;"
                  " worker %s\n",
                  pal_on ? "on" : "off (nopalcache)", pal_chk ? " + palchk" : "", pal_on ? PAL_MATS * 64 / 1024 : 0,
                  fbt ? "in C" : "engine", fillmt_on ? "on" : "off (nofillmt)", sk_sema >= 0 ? "running" : "none");
}

#ifndef WARBAND_RELEASE /* release: no 10 s lines (perfthr.c) */
/* ---- print ------------------------------------------------------------------------------------- */
static uint32_t dus[P_N], dn[P_N];
static unsigned g_fr, g_sfr;

static uint32_t take(volatile uint32_t *v, uint32_t *last) {
    uint32_t x = *v, d = x - *last;
    *last = x;
    return d;
}
/* " name ms(calls)" ms with 2 decimals per frame (sampled), calls per frame with 1 decimal */
static int put_t(char *b, int len, int cap, const char *name, int id) {
    unsigned us = dus[id] / g_sfr, c10 = dn[id] * 10 / g_fr;
    if (len >= cap - 40)
        return len;
    return len + sceClibSnprintf(b + len, cap - len, " %s %u.%02u(%u.%u)", name, us / 1000, (us / 10) % 100,
                                 c10 / 10, c10 % 10);
}
static int put_c(char *b, int len, int cap, const char *name, int id) {
    unsigned c10 = dn[id] * 10 / g_fr;
    if (len >= cap - 32)
        return len;
    return len + sceClibSnprintf(b + len, cap - len, " %s %u.%u/fr", name, c10 / 10, c10 % 10);
}

static uint32_t g_fill_us, g_scan_us; /* [gth4] window totals, reused by [gth5] */
extern volatile uint32_t lz_memo_hit, lz_memo_miss, lz_memo_bump;
static uint32_t lz_memo_hit_last, lz_memo_miss_last, lz_memo_bump_last;
static void put_ms(char *b, int *len, int cap, const char *name, uint32_t us_per_fr) {
    if (*len >= cap - 40)
        return;
    *len += sceClibSnprintf(b + *len, cap - *len, " %s %u.%02u", name, us_per_fr / 1000, (us_per_fr / 10) % 100);
}
static unsigned pfr10(uint32_t v) { return v * 10 / g_fr; } /* per frame x10 */

/* [gth5]: palette cache, inside-skeleton split, fill_buffers passes, lazy memo, worker */
static void perfgame2_line5(void) {
    char b[1000];
    const int cap = sizeof(b);
    int len = sceClibSnprintf(b, cap, "[gth5] pal:");
    if (pal_on) {
        uint32_t h = take(&pal_hit, &pal_hit_last), gc = take(&pal_gcomp, &pal_gcomp_last);
        uint32_t wc = take(&pal_wcomp, &pal_wcomp_last), sl = take(&pal_slots, &pal_slots_last);
        uint32_t fr = take(&pal_frames, &pal_frames_last), fu = take(&pal_full, &pal_full_last);
        uint32_t cn = take(&pal_chk_n, &pal_chk_n_last), cb = take(&pal_chk_bad, &pal_chk_bad_last);
        uint32_t ab = take(&pal_aborts, &pal_aborts_last), fb[PF_N];
        for (int i = 0; i < PF_N; i++)
            fb[i] = take(&pal_fb[i], &pal_fb_last[i]);
        unsigned v;
        v = pfr10(h);
        len += sceClibSnprintf(b + len, cap - len, " hit %u.%u/fr", v / 10, v % 10);
        v = pfr10(sl);
        len += sceClibSnprintf(b + len, cap - len, " slots %u.%u/fr (worker %u game %u) in %u of %u fr, full %u, abort fr %u",
                               v / 10, v % 10, wc / g_fr, gc / g_fr, fr, g_fr, fu, ab);
        static const char *const fn[PF_N] = { "abort", "notready", "noslot", "other", "gen", "alloc", "big", "claimed" };
        len += sceClibSnprintf(b + len, cap - len, " | engine:");
        for (int i = 0; i < PF_N; i++) {
            v = pfr10(fb[i]);
            len += sceClibSnprintf(b + len, cap - len, " %s %u.%u", fn[i], v / 10, v % 10);
        }
        uint32_t pw = take(&pal_wait_us, &pal_wait_us_last);
        len += sceClibSnprintf(b + len, cap - len, " | end wait avg %u max %u us", fr ? pw / fr : 0, (unsigned)pal_wait_max);
        pal_wait_max = 0;
        if (pal_chk)
            len += sceClibSnprintf(b + len, cap - len, " | palchk %u checked, %u MISMATCH", cn, cb);
    } else {
        len += sceClibSnprintf(b + len, cap - len, " off");
    }
    /* inside rglSkeleton::render */
    {
        static uint32_t mrs_last;
        uint32_t mrs = take(&pg_mesh_render_sk_n, &mrs_last);
        uint32_t ss = take(&skb_skel, &skb_skel_last), sb = take(&skb_bones, &skb_bones_last);
        uint32_t sa = take(&skb_att, &skb_att_last);
        len += sceClibSnprintf(b + len, cap - len, " | in skel:");
        len = put_t(b, len, cap, "m2m", P_M2M_SK);
        len = put_t(b, len, cap, "metamesh", P_MMR_SK);
        len += sceClibSnprintf(b + len, cap - len, " mesh %u/fr add %u/fr, bones %u.%u attached %u.%u per skel",
                               mrs / g_fr, dn[P_ADD_SK] / g_fr, ss ? sb * 10 / ss / 10 : 0, ss ? sb * 10 / ss % 10 : 0,
                               ss ? sa * 10 / ss / 10 : 0, ss ? sa * 10 / ss % 10 : 0);
    }
    /* fill_buffers: P1 = fill - pre-scan - P2 - P3 (every call, GL thread) */
    {
        uint32_t p2 = take(&fb_p2_us, &fb_p2_us_last), p3 = take(&fb_p3_us, &fb_p3_us_last);
        uint32_t fc = take(&fb_calls, &fb_calls_last), rn = take(&fb_recs_n, &fb_recs_n_last);
        uint32_t ov = take(&fb_over, &fb_over_last);
        uint32_t wi = take(&wk_witems[JOB_FILL], &wk_witems_last[JOB_FILL]);
        uint32_t p1 = g_fill_us - g_scan_us - p2 - p3;
        if ((int32_t)p1 < 0)
            p1 = 0;
        len += sceClibSnprintf(b + len, cap - len, " | fill:");
        put_ms(b, &len, cap, "scan", g_scan_us / g_fr);
        put_ms(b, &len, cap, "P1", p1 / g_fr);
        put_ms(b, &len, cap, "P2", p2 / g_fr);
        put_ms(b, &len, cap, "P3", p3 / g_fr);
        unsigned items = (rn + 7) / 8;
        len += sceClibSnprintf(b + len, cap - len, " (%u recs/fr, worker %u%%%s), tail calls %u, over %u",
                               rn / g_fr, items ? wi * 100 / items : 0, fillmt_on ? "" : ", nofillmt", fc, ov);
        uint32_t mh = take(&lz_memo_hit, &lz_memo_hit_last), mm = take(&lz_memo_miss, &lz_memo_miss_last);
        uint32_t mb = take(&lz_memo_bump, &lz_memo_bump_last);
        len += sceClibSnprintf(b + len, cap - len, " | lazy memo hit %u miss %u /fr, gen bumps %u", mh / g_fr, mm / g_fr, mb);
    }
    {
        uint32_t bz[JOB_N];
        for (int i = 0; i < JOB_N; i++)
            bz[i] = take(&wk_busy[i], &wk_busy_last[i]);
        uint32_t pw = take(&wk_witems[JOB_PAL], &wk_witems_last[JOB_PAL]);
        len += sceClibSnprintf(b + len, cap - len, " | worker busy: skel %u pal %u fill %u vb %u, pal jobs run %u",
                               bz[JOB_SKEL], bz[JOB_PAL], bz[JOB_FILL], bz[JOB_VB], pw);
    }
    sceClibSnprintf(b + len, cap - len, "\n");
    sceClibPrintf("%s", b);
}

/* perfgame_line: fr = game frames in the window, mtick_excl_us = mtick - scene - agent per frame */
/* [gth7]: skeleton queue, skchk, far options (counted even when off), idle particle systems */
static void perfgame2_line7(void) {
    char b[1100];
    const int cap = sizeof(b);
    unsigned f = g_fr;
    uint32_t ei = take(&ske_items, &ske_items_last), gi = take(&sk_gi, &sk_gi_last), wb = take(&skj_wbefore, &skj_wbefore_last);
    uint32_t ju = take(&skj_us, &skj_us_last), jn = take(&skj_n, &skj_n_last), id = take(&skq_idle, &skq_idle_last);
    uint32_t wi = take(&skq_wi, &skq_wi_last), vi = take(&sk_viol, &sk_viol_last), of = take(&ske_off_fr, &ske_off_fr_last);
    uint32_t bj = take(&skb_join, &skb_join_last), pd = take(&sk_pre_dup, &sk_pre_dup_last);
    uint32_t h[3][4];
    for (int p = 0; p < 3; p++)
        for (int k = 0; k < 4; k++)
            h[p][k] = take(&skb_hit[p][k], &skb_hit_last[p][k]);
    (void)wi;
    int len = sceClibSnprintf(b, cap,
                              "[gth7] skel queue %s: early %u.%u/fr (B off %u fr), worker done before join %u.%u/fr,"
                              " game at join %u.%u/fr, join %u.%02u ms/fr max %u us, worker idle polls %u |"
                              " barrier joins %u, hits tick2 win sfd/tick/dtor/rm %u/%u/%u/%u scene %u/%u/%u/%u, viol %u (first %u), pre dup %u",
                              !ska_on ? "off" : ske_on ? "async+early" : "async", ei * 10 / f / 10, ei * 10 / f % 10, of,
                              wb * 10 / f / 10, wb * 10 / f % 10, gi * 10 / f / 10, gi * 10 / f % 10, ju / f / 1000,
                              (ju / f / 10) % 100, (unsigned)skj_max, id, bj, h[1][0], h[1][1], h[1][2], h[1][3], h[2][0],
                              h[2][1], h[2][2], h[2][3], vi, (unsigned)sk_viol_first, pd);
    skj_max = 0;
    (void)jn;
    if (skc_on) {
        uint32_t n = take(&skc_n, &skc_n_last), bad = take(&skc_bad, &skc_bad_last);
        uint32_t wr = take(&skc_wrote, &skc_wrote_last), sk = take(&skc_skip, &skc_skip_last);
        len += sceClibSnprintf(b + len, cap - len, " | skchk %u checked, %u MISMATCH, clone wrote original %u, skipped %u",
                               n, bad, wr, sk);
    }
    len += sceClibSnprintf(b + len, cap - len, " | viewer m: scene %d %d %d cam%s %d %d %d player%s %d %d %d",
                           (int)vw_p[0][0], (int)vw_p[0][1], (int)vw_p[0][2], vw_ok[1] ? "" : "(none)", (int)vw_p[1][0],
                           (int)vw_p[1][1], (int)vw_p[1][2], vw_ok[2] ? "" : "(none)", (int)vw_p[2][0], (int)vw_p[2][1],
                           (int)vw_p[2][2]);
    {
        uint32_t bd[3], ar[3];
        for (int i = 0; i < 3; i++) {
            bd[i] = take(&skf_band[i], &skf_band_last[i]);
            ar[i] = take(&aif_runs[i], &aif_runs_last[i]);
        }
        uint32_t wo = take(&skf_would, &skf_would_last), ro = take(&skf_root, &skf_root_last);
        uint32_t sn = take(&skf_skipn, &skf_skipn_last), as = take(&aif_scaled, &aif_scaled_last);
        len += sceClibSnprintf(b + len, cap - len,
                               " | skel near/mid/far %u/%u/%u /fr, would skip %u.%u/fr (root moved %u.%u), skelfar %s %u.%u/fr"
                               " | ai think near/mid/far %u.%u/%u.%u/%u.%u /fr, aifar %s %u.%u/fr",
                               bd[0] / f, bd[1] / f, bd[2] / f, wo * 10 / f / 10, wo * 10 / f % 10, ro * 10 / f / 10,
                               ro * 10 / f % 10, skf_on ? "skipped" : "off", sn * 10 / f / 10, sn * 10 / f % 10,
                               ar[0] * 10 / f / 10, ar[0] * 10 / f % 10, ar[1] * 10 / f / 10, ar[1] * 10 / f % 10,
                               ar[2] * 10 / f / 10, ar[2] * 10 / f % 10, aif_on ? "scaled" : "off", as * 10 / f / 10,
                               as * 10 / f % 10);
    }
    len = put_t(b, len, cap, "aimove", P_AIMOVE);
    {
        uint32_t pn[4], pi[4];
        for (int i = 0; i < 4; i++) {
            pn[i] = take(&psi_n[i], &psi_n_last[i]);
            pi[i] = take(&psi_idle[i], &psi_idle_last[i]);
        }
        uint32_t sk = take(&psi_skip, &psi_skip_last);
        len += sceClibSnprintf(b + len, cap - len,
                               " | psys calls/idle per fr: entity %u/%u scene %u/%u mesh %u/%u metamesh %u/%u, skipped %u/fr%s",
                               pn[0] / f, pi[0] / f, pn[1] / f, pi[1] / f, pn[2] / f, pi[2] / f, pn[3] / f, pi[3] / f, sk / f,
                               psi_on ? "" : " (nopsysidle)");
        if (psi_chk) {
            uint32_t cn = take(&psi_chk_n, &psi_chk_n_last), cb = take(&psi_chk_bad, &psi_chk_bad_last);
            len += sceClibSnprintf(b + len, cap - len, ", psyschk %u checked, %u MISMATCH", cn, cb);
        }
    }
    sceClibSnprintf(b + len, cap - len, "\n");
    sceClibPrintf("%s", b);
}

void perfgame2_line(unsigned fr, unsigned mtick_excl_us) {
    static uint32_t sampled_last;
    uint32_t sfr = take(&pg_sampled, &sampled_last);
    g_fr = fr ? fr : 1;
    g_sfr = sfr ? sfr : 1;
    for (int i = 0; i < P_N; i++) {
        dus[i] = take(&pk_us[i], &pk_us_last[i]);
        dn[i] = take(&pk_n[i], &pk_n_last[i]);
    }
    char b[1000];
    const int cap = sizeof(b);
    int len = sceClibSnprintf(b, cap, "[gth2] ms(calls)/frame, timed on %u of %u frames | mission: excl %u.%02u",
                              sfr, fr, mtick_excl_us / 1000, (mtick_excl_us / 10) % 100);
    len = put_t(b, len, cap, "trig", P_TRIG);
    len = put_t(b, len, cap, "strig", P_STRIG);
    len = put_c(b, len, cap, "scripts", P_RUNAUX);
    len = put_t(b, len, cap, "missile", P_MISSILE);
    len = put_t(b, len, cap, "clsn", P_CLSN);
    len = put_t(b, len, cap, "mobj", P_MOBJ);
    len = put_t(b, len, cap, "tick2", P_TICK2);
    len = put_t(b, len, cap, "actch", P_TCHAN);
    len = put_t(b, len, cap, "groups", P_GROUPS);
    len = put_t(b, len, cap, "counts", P_COUNTS);
    len = put_t(b, len, cap, "fade", P_FADE);
    len += sceClibSnprintf(b + len, cap - len, " | agent:");
    len = put_t(b, len, cap, "move", P_MOVE);
    len = put_t(b, len, cap, "combat", P_COMBAT);
    len = put_t(b, len, cap, "melee", P_MELEE);
    len = put_t(b, len, cap, "ranged", P_RANGED);
    len = put_t(b, len, cap, "blows", P_BLOWS);
    len = put_t(b, len, cap, "aiinput", P_AIINP);
    len = put_t(b, len, cap, "dynamics", P_DYNAM);
    len = put_t(b, len, cap, "orders", P_ORDER);
    len = put_t(b, len, cap, "chanprog", P_CHANP);
    len = put_t(b, len, cap, "aimerr", P_AIMERR);
    {
        uint32_t h = take(&es_hit, &es_hit_last), m = take(&es_miss, &es_miss_last);
        len += sceClibSnprintf(b + len, cap - len, " | entscratch %u.%u/fr miss %u%s", h * 10 / g_fr / 10,
                               h * 10 / g_fr % 10, m, es_on ? "" : " (off)");
    }
    sceClibSnprintf(b + len, cap - len, "\n");
    sceClibPrintf("%s", b);

    uint32_t bo = take((volatile uint32_t *)&skt_bones, &skt_bones_last), ch = take((volatile uint32_t *)&skt_ch, &skt_ch_last);
    uint32_t fz = take((volatile uint32_t *)&skt_frozen, &skt_frozen_last), stt = take((volatile uint32_t *)&skt_static, &skt_static_last);
    uint32_t rc = take(&rp_calls, &rp_calls_last), rs = take(&rp_skip, &rp_skip_last);
    unsigned skn = dn[P_SKTICK] ? dn[P_SKTICK] : 1;
    len = sceClibSnprintf(b, cap, "[gth3] scene: other %u.%02u(%u.%u)", dus[P_SCOTHER] / g_fr / 1000,
                          (dus[P_SCOTHER] / g_fr / 10) % 100, dn[P_SCOTHER] * 10 / g_fr / 10, dn[P_SCOTHER] * 10 / g_fr % 10);
    len = put_t(b, len, cap, "entity", P_SETICK);
    len = put_c(b, len, cap, "pretick", P_PRETICK);
    len = put_t(b, len, cap, "skel", P_SKTICK);
    len += sceClibSnprintf(b + len, cap - len, " [bones %u chan %u per skel, frozen %u.%u static %u.%u /fr]",
                           bo / skn, ch / skn, fz * 10 / g_fr / 10, fz * 10 / g_fr % 10, stt * 10 / g_fr / 10,
                           stt * 10 / g_fr % 10);
    len = put_t(b, len, cap, "sfd", P_SFD_T);
    len = put_t(b, len, cap, "sfd_ondemand", P_SFD_O);
    len = put_t(b, len, cap, "animch", P_TAC);
    len = put_c(b, len, cap, "evalint", P_EVALI);
    len = put_c(b, len, cap, "gquat", P_GQUAT);
    len = put_t(b, len, cap, "insert", P_INSERT);
    len = put_c(b, len, cap, "gridins", P_GRIDINS);
    len = put_t(b, len, cap, "psys", P_PSYS);
    len += sceClibSnprintf(b + len, cap - len, " | replot %u.%u/fr skipped %u.%u/fr%s", rc * 10 / g_fr / 10,
                           rc * 10 / g_fr % 10, rs * 10 / g_fr / 10, rs * 10 / g_fr % 10,
                           replot_on ? "" : " (noreplot)");
    if (skmt_on) {
        /* ms = game-thread time in the pre-pass plus the joins; worker % = items the worker ran */
        uint32_t it = take(&sk_items, &sk_items_last), wi = take(&skq_wi, &skq_wi_last);
        uint32_t sk = take(&sk_skipped, &sk_skipped_last), wu = take(&sk_wait_us, &sk_wait_us_last);
        uint32_t sf = take(&sk_frames, &sk_frames_last), nf = take(&sk_nofit, &sk_nofit_last);
        unsigned us = dus[P_SKMT] / g_fr;
        len += sceClibSnprintf(b + len, cap - len,
                               " | skelmt %u.%02u ms/fr, %u skel/fr (worker %u%%), tick skipped %u/fr, wait avg %u max %u us, full %u, long %u",
                               us / 1000, (us / 10) % 100, it / g_fr, it ? wi * 100 / it : 0, sk / g_fr,
                               sf ? wu / sf : 0, (unsigned)sk_wait_max, nf, (unsigned)take(&sk_long, &sk_long_last));
        sk_wait_max = 0;
    } else {
        len += sceClibSnprintf(b + len, cap - len, " | skelmt off");
    }
    sceClibSnprintf(b + len, cap - len, "\n");
    sceClibPrintf("%s", b);

    uint32_t cn = take(&def_corners, &def_corners_last);
    static uint32_t mr_last;
    uint32_t mr = take(&pg_mesh_render_n, &mr_last);
    len = sceClibSnprintf(b, cap, "[gth4] disp:");
    len = put_t(b, len, cap, "widget", P_WIDGET);
    len = put_t(b, len, cap, "scene", P_SRENDER);
    len = put_t(b, len, cap, "entity", P_SERENDER);
    len = put_t(b, len, cap, "skel", P_SKRENDER);
    len = put_t(b, len, cap, "deform_gpu", P_DEF_GPU);
    len = put_t(b, len, cap, "deform_cpu", P_DEF_CPU);
    len += sceClibSnprintf(b + len, cap - len, " [%u corners/fr]", cn / g_fr);
    len = put_t(b, len, cap, "mesh2mesh", P_M2M);
    len = put_t(b, len, cap, "shadow", P_SHADOW);
    len = put_t(b, len, cap, "shadowmesh", P_BSM);
    len = put_t(b, len, cap, "shadowquads", P_QUADS);
    len = put_t(b, len, cap, "metamesh", P_MMR);
    len += sceClibSnprintf(b + len, cap - len, " mesh %u/fr", mr / g_fr);
    len = put_c(b, len, cap, "addmesh", P_ADDMESH);
    len = put_c(b, len, cap, "frustum", P_ENCL);
    /* render_all: timed on every call, so per frame = total / frames */
    uint32_t ln = take(&ra_lag_n, &ra_lag_n_last), lu = take(&ra_lag_us, &ra_lag_us_last);
    unsigned ra = dus[P_RA] / g_fr;
    uint32_t p0[5], p1[5];
    for (int i = 0; i < 5; i++) {
        p0[i] = take(&ra_ph0[i], &ra_ph0_last[i]);
        p1[i] = take(&ra_ph1[i], &ra_ph1_last[i]);
    }
    unsigned rn = dn[P_RA] ? dn[P_RA] : 1;
    {
        uint32_t cu = take(&rs_cp_us, &rs_cp_us_last), cn2 = take(&rs_cp_n, &rs_cp_n_last);
        uint32_t pu = take(&rs_pr_us, &rs_pr_us_last), pn = take(&rs_pr_n, &rs_pr_n_last);
        uint32_t fu = take(&lz_fb_us, &lz_fb_us_last), su = take(&lz_fb_scan_us, &lz_fb_scan_us_last);
        g_fill_us = fu;
        g_scan_us = su;
        uint32_t fn = take(&lz_fb_n, &lz_fb_n_last), fr2 = take(&lz_fb_recs, &lz_fb_recs_last);
        len += sceClibSnprintf(b + len, cap - len,
                               " | gl serial: copy_rc %u.%02u(%u.%u) prep_rc %u.%02u(%u.%u) fill %u.%02u(%u.%u) [lazy scan %u.%02u, %u recs/fr]",
                               cu / g_fr / 1000, (cu / g_fr / 10) % 100, cn2 * 10 / g_fr / 10, cn2 * 10 / g_fr % 10,
                               pu / g_fr / 1000, (pu / g_fr / 10) % 100, pn * 10 / g_fr / 10, pn * 10 / g_fr % 10,
                               fu / g_fr / 1000, (fu / g_fr / 10) % 100, fn * 10 / g_fr / 10, fn * 10 / g_fr % 10,
                               su / g_fr / 1000, (su / g_fr / 10) % 100, fr2 / g_fr);
    }
    len += sceClibSnprintf(b + len, cap - len,
                           " | gl: render_all %u.%02u ms/fr (%u calls), starts %u us after display end; game at start"
                           " w%u l%u m%u d%u o%u%%, at end w%u l%u m%u d%u o%u%%\n",
                           ra / 1000, (ra / 10) % 100, dn[P_RA], ln ? lu / ln : 0,
                           p0[1] * 100 / rn, p0[2] * 100 / rn, p0[3] * 100 / rn, p0[4] * 100 / rn, p0[0] * 100 / rn,
                           p1[1] * 100 / rn, p1[2] * 100 / rn, p1[3] * 100 / rn, p1[4] * 100 / rn, p1[0] * 100 / rn);
    sceClibPrintf("%s", b);
    perfgame2_line5();
    void perfgame3_line(unsigned fr);
    perfgame3_line(g_fr);
    perfgame2_line7();
}
#endif /* !WARBAND_RELEASE */
