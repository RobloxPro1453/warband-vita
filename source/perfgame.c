/*
 * perfgame.c - game thread split, frame limiter sleep, long usleeps, LOD histogram.
 *
 * [gth] line every 10 s (perfthr_tick): per game frame (Render3DEnvironment calls) the time in
 *   frame   CD3DApplication::Render3DEnvironment (whole game-thread frame, includes the rest)
 *   waitgl  neosmart::WaitForEvent at its two call sites in Render3DEnvironment (waiting for the
 *           GL thread to take the last frame's draw lists)
 *   lim     the frame limiter loop at 0xcbd4c (DXUtil_Timer calls from 0xcbd6c), sleep included
 *   mtick   Mission::tick (AI, physics, animation; contains agent/ai/dyn below)
 *   agent   Agent::tick, ai Agent::tick_ai, dyn Agent::do_dynamics_with_agents (agent collision)
 *   scene   rglScene::tick, disp rglWindow_manager::display (render traversal = draw recording)
 * Times are inclusive (nested calls are counted in both).
 * Then: usleep calls >= 50 ms (engine 100 ms polls: trylock loop 0xcbc58, wait_directx_operations)
 * by caller, and the cur_lod of every rglMeta_mesh::render (+0x74) as a histogram per frame.
 *
 * Limiter: the engine spins on clock_gettime until the minimum frame time (float [app+16],
 * 1/max_framerate) has passed. The hook sleeps for the remaining time minus 0.5 ms before the
 * spin's next timer call; the engine's own check still ends the loop, so pacing is unchanged.
 * Off with ux0:data/warband/nolimsleep (measured, no sleep).
 *
 * All prologues are push + vpush/sub (PC-independent), checked by make_trampoline.
 *
 * scene = the mission scene's rglScene::tick only (called from Mission::tick, lr 0xe5a84);
 * other scenes (tableaus, map, face windows) go to "other" in [gth3]. The [gth] line also gives
 * "excl" = mtick - scene - agent. Finer probes, the game-thread phase marker for the GL thread
 * and the scene-tick optimisations are in perfgame2.c. A/B (measurement only):
 * ux0:data/warband/mtickspin busy-waits 3 ms at the end of every Mission::tick.
 */
#include <stdint.h>
#include "devflag.h" /* release build: switch files */
#include <string.h>
#include <unistd.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/clib.h>
#include <psp2/io/stat.h>
#include <so_util/so_util.h>
#include "bootcuts.h"
#include "hitch.h"
#include "loadprof.h"

extern so_module so_mod, fmod_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);

enum { G_FRAME, G_WAITGL, G_LIM, G_MTICK, G_AGENT, G_AI, G_DYN, G_SCENE, G_DISP, G_N };
static const char *const g_name[G_N] = { "frame", "waitgl", "lim", "mtick", "agent", "ai", "dyn", "scene", "disp" };
/* monotonic (the printer keeps the previous values): game thread writes, GL thread reads */
static volatile uint32_t g_us[G_N], g_n[G_N];
static uint32_t g_us_last[G_N], g_n_last[G_N];

/* perfgame2.c */
extern volatile int pg_sample, pg_phase;
extern volatile uint32_t pg_sampled, pg_disp_end;
void pg2_add(int which, uint32_t us);
void pg2_count_mmr(void);
void pg2_scene_pre(uint8_t *scene, uint32_t dt_bits);
void pg2_scene_post(void);
void pg2_mapscene_pre(uint8_t *scene); /* world map scene tick */
void pg2_mapscene_post(void);
void pg2_mtick_begin(uint8_t *mission);
void pg2_mtick_end(void);
void pg2_ai_after(uint8_t *ag, uint32_t lo_before);
extern volatile uint32_t pg_agent_dt_bits;
void memgov_frame(void); /* memgov.c */
void savefast_frame(void); /* savefast.c */
void perfgame2_patch(void);
void perfgame2_line(unsigned fr, unsigned mtick_excl_us);
static int mtick_spin;
/* shadowauto.c: per-mission character shadows */
void shadowauto_tick(uint8_t *mission);
void shadowauto_frame(void);

#define T0() uint32_t t0_ = sceKernelGetProcessTimeLow()
#define T1(i) do { g_us[i] += sceKernelGetProcessTimeLow() - t0_; g_n[i]++; } while (0)

/* ---- Render3DEnvironment: frame, and the app pointer for the limiter -------------------- */
static volatile uint8_t *app;
static uint32_t (*r3d_orig)(uint8_t *self);
static uint32_t r3d_frame_no;
volatile uint32_t pg_game_frames; /* stall watchdog: game-thread frames (Render3DEnvironment) */
static uint32_t r3d_hook(uint8_t *self) {
    app = self;
    pg_game_frames++;
    shadowauto_frame();
#ifndef WARBAND_RELEASE
    /* perfgame2.c probes time 1 of 4 frames */
    int smp = (++r3d_frame_no & 3) == 0;
    pg_sample = smp;
    if (smp)
        pg_sampled++;
#endif
    int lp_t = lp_enter(LPB_R3D); /* [loadprof]: game frames inside the load window */
#ifndef WARBAND_RELEASE
    T0();
#endif
    uint32_t r = r3d_orig(self);
#ifndef WARBAND_RELEASE
    uint32_t fr_us_ = sceKernelGetProcessTimeLow() - t0_;
#endif
    lp_leave(lp_t);
    loadprof_frame(); /* closes the setup's frame part, prints the block when due */
#ifndef WARBAND_RELEASE
    g_us[G_FRAME] += fr_us_;
    g_n[G_FRAME]++;
#endif
    pg_phase = 0;
#ifndef WARBAND_RELEASE
    hitch_frame(fr_us_); /* [hitch] */
#else
    hitch_frame(0);      /* release: no [hitch] line, only the game frame counter */
#endif
    memgov_frame();      /* relief, rescue re-arm, canaries (memgov.c) */
    savefast_frame();    /* a failed background save posts the engine's error line */
    return r;
}

#ifndef WARBAND_RELEASE
/* ---- WaitForEvent (event, uint64 timeout in r2:r3) ---------------------------------------- */
static uint32_t (*wait_orig)(void *ev, uint64_t timeout);
static uint32_t wait_hook(void *ev, uint64_t timeout) {
    uintptr_t lr = (uintptr_t)__builtin_return_address(0) - so_mod.text_base;
    if (lr != 0xcbbe0 && lr != 0xcbc0c)
        return wait_orig(ev, timeout);
    pg_phase = 1;
    T0();
    uint32_t r = wait_orig(ev, timeout);
    T1(G_WAITGL);
    pg_phase = 0;
    return r;
}
#endif

/* ---- DXUtil_Timer: the frame limiter -------------------------------------------------------- */
static int lim_sleep = 1;
static uint64_t (*timer_orig)(int cmd); /* double in r0:r1 (softfp) */
static SceInt64 lim_t_e0;               /* when 0xcbca8 returned this frame's elapsed time */
static double lim_e0;
static int lim_frame_seen;
static volatile uint32_t lim_frames, lim_sleep_us, lim_over_us, lim_over_max, lim_sleeps;
static uint32_t lim_frames_last, lim_sleep_us_last, lim_over_us_last, lim_sleeps_last;

static uint64_t timer_hook(int cmd) {
    uintptr_t lr = (uintptr_t)__builtin_return_address(0) - so_mod.text_base;
    if (lr == 0xcbcac) {
        uint64_t r = timer_orig(cmd);
        lim_t_e0 = sceKernelGetProcessTimeWide();
        memcpy(&lim_e0, &r, sizeof(r));
        lim_frame_seen = 0;
        return r;
    }
    if (lr != 0xcbd70)
        return timer_orig(cmd);
    pg_phase = 2;
#ifndef WARBAND_RELEASE
    T0();
#endif
    if (!lim_frame_seen) {
        lim_frame_seen = 1;
        lim_frames++;
    }
    const volatile uint8_t *a = app;
    if (lim_sleep && a) {
        float minft;
        memcpy(&minft, (const void *)(a + 16), sizeof(minft));
        SceInt64 now = sceKernelGetProcessTimeWide();
        double done = lim_e0 + (double)(now - lim_t_e0) * 1e-6;
        double rem = (double)minft - done;
        if (rem > 0.0007 && rem < 0.25) {
            uint32_t req = (uint32_t)(rem * 1e6) - 500;
            sceKernelDelayThread(req);
            uint32_t got = (uint32_t)(sceKernelGetProcessTimeWide() - now);
            lim_sleeps++;
            lim_sleep_us += got;
            if (got > req) {
                lim_over_us += got - req;
                if (got - req > lim_over_max)
                    lim_over_max = got - req;
            }
        }
    }
    uint64_t r = timer_orig(cmd);
#ifndef WARBAND_RELEASE
    T1(G_LIM);
#endif
    pg_phase = 0;
    return r;
}

/* shadowauto.c fps guard: limiter sleep so far (us); returns 0 when the limiter does not sleep */
int perfgame_lim_sleep_total(uint32_t *us) {
    *us = lim_sleep_us;
    return lim_sleep && timer_orig;
}

/* ---- simulation and render traversal (argument words forwarded as they are) ------------- */
static uint64_t (*mtick_orig)(uint32_t, uint32_t, uint32_t);
static uint64_t mtick_hook(uint32_t a0, uint32_t a1, uint32_t a2) {
    /* [loadprof]: the two calls at the end of setup_battle_scene (0xdb5bc, 0xdb5cc) apart */
    int lp_t = 0;
    if (lp_win) {
        uintptr_t lr_ = (uintptr_t)__builtin_return_address(0) - so_mod.text_base;
        lp_t = lp_enter(lr_ == 0xdb5c0 || lr_ == 0xdb5d0 ? LPB_MTICK_S : LPB_MTICK);
    }
    pg_phase = 3;
    shadowauto_tick((uint8_t *)a0);
#ifndef WARBAND_RELEASE
    T0();
#endif
    pg2_mtick_begin((uint8_t *)a0);
    uint64_t r = mtick_orig(a0, a1, a2);
    pg2_mtick_end();
    if (mtick_spin) { /* A/B: is Mission::tick on the critical path? */
        uint32_t s0 = sceKernelGetProcessTimeLow();
        while (sceKernelGetProcessTimeLow() - s0 < 3000)
            ;
    }
#ifndef WARBAND_RELEASE
    T1(G_MTICK);
#endif
    pg_phase = 0;
    lp_leave(lp_t);
    return r;
}
static uint64_t (*atick_orig)(uint32_t, uint32_t);
static uint64_t atick_hook(uint32_t a0, uint32_t a1) {
    pg_agent_dt_bits = a1; /* Agent::tick(float dt), the dt the scene tick gets too */
#ifndef WARBAND_RELEASE
    T0();
#endif
    uint64_t r = atick_orig(a0, a1);
#ifndef WARBAND_RELEASE
    T1(G_AGENT);
#endif
    return r;
}
static uint64_t (*ai_orig)(uint32_t, uint32_t);
static uint64_t ai_hook(uint32_t a0, uint32_t a1) {
    uint32_t lo = *(volatile uint32_t *)((uint8_t *)a0 + 0x5c0); /* think timer start */
#ifndef WARBAND_RELEASE
    T0();
#endif
    uint64_t r = ai_orig(a0, a1);
#ifndef WARBAND_RELEASE
    T1(G_AI);
#endif
    pg2_ai_after((uint8_t *)a0, lo);
    return r;
}
/* this, rglCapsule&, rglVec3&, float&, rglVec2 (2 words), rglMatrix_frame&, rglVec3&, bool& */
#ifndef WARBAND_RELEASE
static uint64_t (*dyn_orig)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
static uint64_t dyn_hook(uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5, uint32_t a6,
                         uint32_t a7, uint32_t a8) {
    T0();
    uint64_t r = dyn_orig(a0, a1, a2, a3, a4, a5, a6, a7, a8);
    T1(G_DYN);
    return r;
}
#endif
static uint64_t (*stick_orig)(uint32_t, uint32_t);
static uint64_t stick_hook(uint32_t a0, uint32_t a1) {
    uintptr_t lr = (uintptr_t)__builtin_return_address(0) - so_mod.text_base;
#ifndef WARBAND_RELEASE
    T0();
#endif
    if (lr != 0xe5a84) { /* not the mission scene: tableaus, map, face/character windows */
        int map = lr == 0x32b6f0; /* the world map scene, Game::tick 0x32b6ec */
        if (map)
            pg2_mapscene_pre((uint8_t *)a0);
        uint64_t r = stick_orig(a0, a1);
        if (map)
            pg2_mapscene_post();
#ifndef WARBAND_RELEASE
        pg2_add(1, sceKernelGetProcessTimeLow() - t0_);
#endif
        return r;
    }
    pg2_scene_pre((uint8_t *)a0, a1);
    uint64_t r = stick_orig(a0, a1);
    pg2_scene_post();
#ifndef WARBAND_RELEASE
    T1(G_SCENE);
#endif
    return r;
}
static uint64_t (*disp_orig)(uint32_t);
void pg3_morph_frame(void); /* perfgame3.c: map morph cap, per-frame budget and pause state */
static uint64_t disp_hook(uint32_t a0) {
    pg3_morph_frame();
    pg_phase = 4;
    int lp_t = lp_enter(LPB_DISPLAY); /* [loadprof] */
#ifndef WARBAND_RELEASE
    T0();
#endif
    uint64_t r = disp_orig(a0);
#ifndef WARBAND_RELEASE
    T1(G_DISP);
#endif
    lp_leave(lp_t);
#ifndef WARBAND_RELEASE
    pg_disp_end = sceKernelGetProcessTimeLow();
#endif
    pg_phase = 0;
    return r;
}

#ifndef WARBAND_RELEASE
/* ---- rglMeta_mesh::render: LOD histogram and the far options' camera ----------------------- */
/* Release has no [gth] line and attfar/attsmall stay off (file_int), so the hook is not installed. */
static volatile uint32_t lodh[5], lod_capable; /* capable: meta mesh has >= 4 levels (a .lod3) */
static uint32_t lodh_last[5], lod_capable_last;
static uint64_t (*mmr_orig)(uint8_t *, uint32_t, uint32_t);
int pg3_mmr_skip(const uint8_t *mm, const uint8_t *ctx, const float *frame, uintptr_t lr); /* perfgame3.c */
static uint64_t mmr_hook(uint8_t *mm, uint32_t ctx, uint32_t frame) {
    /* visible options attfar/attsmall (default off; counts distance bands always) */
    if (pg3_mmr_skip(mm, (const uint8_t *)ctx, (const float *)frame, (uintptr_t)__builtin_return_address(0)))
        return 0;
    int lod = *(int *)(mm + 0x74), n = *(int *)(mm + 0x70);
    lodh[lod < 0 ? 0 : lod > 4 ? 4 : lod]++;
    if (n >= 4)
        lod_capable++;
    if (!pg_sample) {
        pg2_count_mmr();
        return mmr_orig(mm, ctx, frame);
    }
    uint32_t t0 = sceKernelGetProcessTimeLow();
    uint64_t r = mmr_orig(mm, ctx, frame);
    pg2_add(0, sceKernelGetProcessTimeLow() - t0);
    return r;
}
#endif

/* ---- usleep (dynlib.c import for the engine and FMOD) ------------------------------------- */
#ifndef WARBAND_RELEASE
#define US_SITES 4
static volatile uint32_t us_long_n;
static uint32_t us_long_last;
static struct { char tag[12]; uint32_t n; } us_site[US_SITES];
static void tag_of(char *out, uintptr_t lr) {
    if (lr >= so_mod.text_base && lr < so_mod.text_base + so_mod.text_size)
        sceClibSnprintf(out, 12, "g%x", (unsigned)(lr - so_mod.text_base));
    else if (fmod_mod.text_base && lr >= fmod_mod.text_base && lr < fmod_mod.text_base + fmod_mod.text_size)
        sceClibSnprintf(out, 12, "f%x", (unsigned)(lr - fmod_mod.text_base));
    else
        sceClibSnprintf(out, 12, "x%x", (unsigned)lr);
}
#endif
extern volatile uint32_t pg3_trylock_retries; /* perfgame3.c [gth6] */
/* directx_calls (vector<directx_thread_call>: begin, end, cap; 0x27859f0), the queue
 * wait_directx_operations waits on (GOT+0xe3c at 0xcb14c, empty = begin == end at 0xcb18c). */
static volatile uintptr_t *dx_calls;
volatile uint32_t dxw_n, dxw_us, dxw_max_us, dxw_obb_skipped;
extern volatile int port_boot_done; /* bootload.c */
int usleep_warband(unsigned int us) {
#ifndef WARBAND_RELEASE
    if (us == 1000 && (uintptr_t)__builtin_return_address(0) == so_mod.text_base + 0x1ec6ec)
        pg3_trylock_retries++; /* render_all's trylock loop (GL thread waiting for the game's lists) */
    if (us >= 50000) {
        char tag[12] = { 0 }; /* zero tail: a racy copy still ends in a NUL */
        tag_of(tag, (uintptr_t)__builtin_return_address(0));
        us_long_n++;
        for (int i = 0; i < US_SITES; i++) {
            if (!us_site[i].tag[0])
                memcpy(us_site[i].tag, tag, sizeof(tag));
            if (!strcmp(us_site[i].tag, tag)) {
                us_site[i].n++;
                break;
            }
        }
    }
#endif
    /* boot cuts (bootcuts.c): wait_directx_operations' 100 ms queue polls, Run's OBB sleep */
    if (us == 100000 && so_mod.text_base) {
        uintptr_t lr = (uintptr_t)__builtin_return_address(0) - so_mod.text_base;
        if (lr == 0xcb1e0 && dx_calls) {
            SceInt64 t0 = sceKernelGetProcessTimeWide();
            if (bc_dxwait) {
                /* the engine re-checks the same condition under its mutex after we return */
                for (int i = 0; i < 100; i++) {
                    usleep(1000);
                    if (dx_calls[0] == dx_calls[1])
                        break;
                }
            } else
                usleep(us);
            uint32_t w = (uint32_t)(sceKernelGetProcessTimeWide() - t0);
            dxw_n++;
            dxw_us += w;
            if (w > dxw_max_us)
                dxw_max_us = w;
            if (!port_boot_done && dxw_n <= 40) /* where the sleeps are (analysis A5: not confirmed) */
                sceClibPrintf("[dxwait] at %u ms waited %u us\n", (unsigned)(t0 / 1000), (unsigned)w);
            return 0;
        }
        if (lr == 0xcb97c && bc_obbsleep) {
            dxw_obb_skipped = 1;
            return 0;
        }
    }
    return usleep(us);
}

/* ---- install / print ------------------------------------------------------------------------ */
#define HOOK(sym, hook, var, e0, e1) do {                                         \
        static const uint32_t ex_[2] = { e0, e1 };                               \
        uintptr_t f_ = so_symbol(&so_mod, sym);                                   \
        *(uintptr_t *)&var = f_ ? make_trampoline(f_, (uintptr_t)&hook, ex_) : 0; \
        if (!var) failed++;                                                       \
    } while (0)

void perfgame_patch(void) {
    int failed = 0;
    lim_sleep = !dev_file(DATA_PATH "nolimsleep");
    {
        /* dxwait: check the code we time against (usleep(100000) loop at 0xcb1dc) */
        uintptr_t w = so_symbol(&so_mod, "_Z23wait_directx_operationsv"); /* 0xcaf90 */
        uintptr_t q = so_symbol(&so_mod, "directx_calls");
        if (w == so_mod.text_base + 0xcaf90 && q && *(uint32_t *)(w + 0x24c) == 0xEBFE182D &&
            *(uint32_t *)(w + 0x1fc) == 0xE8940003)
            dx_calls = (volatile uintptr_t *)q;
        else
            sceClibPrintf("[boot] dxwait: wait_directx_operations not as expected, 100 ms sleeps stay\n");
    }
    mtick_spin = dev_file(DATA_PATH "mtickspin");
    HOOK("_ZN15CD3DApplication19Render3DEnvironmentEv", r3d_hook, r3d_orig, 0xE92D41F0, 0xED2D8B04);
#ifndef WARBAND_RELEASE /* measurement only ([gth] waitgl), not in release */
    HOOK("_ZN8neosmart12WaitForEventEPNS_17neosmart_event_t_Ey", wait_hook, wait_orig, 0xE92D41F0, 0xE1A07000);
#endif
    /* the limiter sleep needs the app pointer from Render3DEnvironment */
    if (r3d_orig)
        HOOK("_Z12DXUtil_Timer13TIMER_COMMAND", timer_hook, timer_orig, 0xE92D4830, 0xE24DD008);
    HOOK("_ZN7Mission4tickEfb", mtick_hook, mtick_orig, 0xE92D4FF0, 0xED2D8B06);
    HOOK("_ZN5Agent4tickEf", atick_hook, atick_orig, 0xE92D4FF0, 0xED2D8B04);
    HOOK("_ZN5Agent7tick_aiERKf", ai_hook, ai_orig, 0xE92D4FF0, 0xED2D8B02);
#ifndef WARBAND_RELEASE /* measurement only ([gth] dyn) */
    HOOK("_ZN5Agent23do_dynamics_with_agentsER10rglCapsuleR7rglVec3Rf7rglVec2R15rglMatrix_frameS3_Rb", dyn_hook,
         dyn_orig, 0xE92D4FF0, 0xED2D8B10);
#endif
    HOOK("_ZN8rglScene4tickEf", stick_hook, stick_orig, 0xE92D4FF0, 0xE24DD00C);
    HOOK("_ZN17rglWindow_manager7displayEv", disp_hook, disp_orig, 0xE92D4FF0, 0xED2D8B0E);
#ifndef WARBAND_RELEASE /* measurement only: [gth] LOD histogram, attfar/attsmall counts and camera */
    HOOK("_ZN12rglMeta_mesh6renderEP17rglRender_contextRK15rglMatrix_frame", mmr_hook, mmr_orig, 0xE92D48F0,
         0xE24DD040);
#endif
#ifdef WARBAND_RELEASE
    if (failed)
        sceClibPrintf("[perfgame] %d engine hooks failed\n", failed);
#else
    sceClibPrintf("[gth] game thread probes on, %d failed; limiter %s%s\n", failed,
                  !timer_orig ? "not hooked" : lim_sleep ? "sleeps" : "spins (nolimsleep)",
                  mtick_spin ? "; mtickspin: +3 ms busy wait in Mission::tick" : "");
#endif
    perfgame2_patch();
}

#ifndef WARBAND_RELEASE /* release: no 10 s lines (perfthr.c) */
/* perfthr_tick (GL thread), once per 10 s window */
void perfgame_line(void) {
    uint32_t us[G_N], n[G_N];
    for (int i = 0; i < G_N; i++) {
        uint32_t u = g_us[i], c = g_n[i];
        us[i] = u - g_us_last[i];
        n[i] = c - g_n_last[i];
        g_us_last[i] = u;
        g_n_last[i] = c;
    }
    unsigned fr = n[G_FRAME] ? n[G_FRAME] : 1;
    char line[640];
    int len = sceClibSnprintf(line, sizeof(line), "[gth] ms/frame (%u frames):", n[G_FRAME]);
    for (int i = 0; i < G_N && len < (int)sizeof(line) - 40; i++) {
        unsigned x = us[i] / fr;
        if (i == G_FRAME || i == G_WAITGL || i == G_LIM || i == G_MTICK || i == G_SCENE || i == G_DISP)
        {
            len += sceClibSnprintf(line + len, sizeof(line) - len, " %s %u.%u", g_name[i], x / 1000, (x / 100) % 10);
            if (i == G_MTICK) { /* Mission::tick minus the scene tick and Agent::tick nested in it */
                unsigned ex = (us[G_MTICK] - us[G_SCENE] - us[G_AGENT]) / fr;
                if (us[G_SCENE] + us[G_AGENT] > us[G_MTICK])
                    ex = 0;
                len += sceClibSnprintf(line + len, sizeof(line) - len, " (excl %u.%u)", ex / 1000, (ex / 100) % 10);
            }
        }
        else /* per-agent functions: also calls per frame */
            len += sceClibSnprintf(line + len, sizeof(line) - len, " %s %u.%u (%u/fr)", g_name[i], x / 1000,
                                   (x / 100) % 10, n[i] / fr);
    }
    uint32_t lf = lim_frames, ls = lim_sleep_us, lo = lim_over_us, lsn = lim_sleeps;
    uint32_t dlf = lf - lim_frames_last, dls = ls - lim_sleep_us_last, dlo = lo - lim_over_us_last,
             dlsn = lsn - lim_sleeps_last;
    lim_frames_last = lf, lim_sleep_us_last = ls, lim_over_us_last = lo, lim_sleeps_last = lsn;
    len += sceClibSnprintf(line + len, sizeof(line) - len,
                           " | limiter in %u%% of frames, sleep %u.%u ms/fr, oversleep avg %u max %u us%s",
                           dlf * 100 / fr, dls / fr / 1000, (dls / fr / 100) % 10, dlsn ? dlo / dlsn : 0,
                           (unsigned)lim_over_max, lim_sleep ? "" : " (nolimsleep)");
    lim_over_max = 0;
    uint32_t ul = us_long_n, dul = ul - us_long_last;
    us_long_last = ul;
    len += sceClibSnprintf(line + len, sizeof(line) - len, " | usleep>=50ms %u", dul);
    for (int i = 0; i < US_SITES && us_site[i].tag[0] && len < (int)sizeof(line) - 24; i++)
        len += sceClibSnprintf(line + len, sizeof(line) - len, " %s:%u", us_site[i].tag, us_site[i].n);
    uint32_t h[5], cap = lod_capable, dcap = cap - lod_capable_last;
    lod_capable_last = cap;
    for (int i = 0; i < 5; i++) {
        uint32_t v = lodh[i];
        h[i] = v - lodh_last[i];
        lodh_last[i] = v;
    }
    sceClibSnprintf(line + len, sizeof(line) - len, " | meta mesh lod/fr: 0:%u 1:%u 2:%u 3:%u 4:%u (%u with lod3)\n",
                    h[0] / fr, h[1] / fr, h[2] / fr, h[3] / fr, h[4] / fr, dcap / fr);
    sceClibPrintf("%s", line);
    unsigned ex = us[G_SCENE] + us[G_AGENT] > us[G_MTICK] ? 0 : (us[G_MTICK] - us[G_SCENE] - us[G_AGENT]) / fr;
    perfgame2_line(n[G_FRAME], ex);
}
#endif /* !WARBAND_RELEASE */
