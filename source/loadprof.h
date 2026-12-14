#ifndef WARBAND_LOADPROF_H
#define WARBAND_LOADPROF_H
/* loadprof.c: [loadprof] mission load profile. A window opens when Mission::setup_battle_scene
 * starts and closes at the first swap after it (the [load] line). While it is open, engine functions
 * of the setup are timed on the game thread (inclusive and own time, calls) and the port counts its
 * share (lazy mesh reloads, allocator, mesh destructors, GL thread). One summary block at the end.
 * Off: ux0:data/warband/noloadprof (nothing is hooked, every probe below stays a flag test). */
#include <stdint.h>

extern volatile int lp_win; /* window open (any thread may read it) */

/* Buckets timed from hooks that already exist elsewhere (the order is the print order) */
enum {
    LPB_SETUP,      /* setup_scene_hook, whole (warband.c) */
    LPB_PORT_PRE,   /* port work ahead of the engine's setup (savefast wait, mem lines, gov) */
    LPB_SBS,        /* Mission::setup_battle_scene itself; own time = engine code between the probes */
    LPB_CLRHOOK,    /* warband.c clear_all_hook, whole; own time = its mem lines (mallinfo) */
    LPB_MCLEAR,     /* Mission::clear_all inside the setup */
    LPB_G1,         /* memgov G1 after it (lazy re-evict, music) */
    LPB_TRIG_PRE,   /* Trigger::tick at 0xd75d4 (before-start triggers) */
    LPB_SETKEY,     /* Terrain_generator::set_key (memgov hook) */
    LPB_RECOMP1,    /* rglManifold::recompute from build_manifold (memgov hook) */
    LPB_RECOMP2,    /* rglManifold::recompute at 0xd9b6c */
    LPB_RECOMP,     /* rglManifold::recompute, other callers */
    LPB_GOVEDGE,    /* memgov's edge reservation ahead of recompute (corner count, one new[]) */
    LPB_PUMP,       /* Mission::pump_number_to_entry (visitors.c) */
    LPB_TICKENT,    /* Mission::tick_entries (visitors.c): agent spawn */
    LPB_MTICK_S,    /* Mission::tick at 0xdb5bc/0xdb5cc (inside the setup) */
    LPB_TRIG_END,   /* Trigger::tick at 0xdbbb0 */
    LPB_TRIG,       /* Trigger::tick, other callers */
    LPB_MATINST,    /* Tableau_material::create_material_instance (hiresgear.c) */
    LPB_PORT_POST,  /* port work after the engine's setup (mem lines, gov done, shadowauto) */
    LPB_REST,       /* game thread from the setup's end to the end of that game frame */
    LPB_R3D,        /* later whole game frames before the first swap */
    LPB_MTICK,      /* Mission::tick, other callers (perfgame.c) */
    LPB_DISPLAY,    /* rglWindow_manager::display (perfgame.c) */
    LPB_EXT_N
};

int lp_enter_slow(int b);
void lp_leave_slow(int tok);
/* game thread only (other threads get 0); tok 0 = nothing to close */
static inline int lp_enter(int b) {
    return lp_win ? lp_enter_slow(b) : 0;
}
static inline void lp_leave(int tok) {
    if (tok)
        lp_leave_slow(tok);
}

/* warband.c setup_scene_hook */
void lp_setup_begin(void *mission);  /* opens the window and the LPB_SETUP frame */
void lp_setup_end(int load_line);    /* closes LPB_SETUP; load_line 0: no [load] line comes, print now */
void lp_swap(void);                  /* presenting thread, at the [load] mission line: window closes */
void loadprof_frame(void);           /* perfgame.c r3d_hook, end of every game frame: prints */
int lp_is_game(void);                /* the calling thread is the one that runs the setup */

/* lazymesh.c reload_one (under lz_mutex, any thread) */
void lp_lazy_note(uint32_t bytes, int lod, uint32_t us, uint32_t us_malloc, uint32_t us_pread, uint32_t n_pread,
                  uint32_t us_hash);
/* lazymesh.c dtor_hook: port part (m2m barrier, lazymesh_forget) and the engine's destructor */
void lp_dtor_note(int timed, uint32_t us_barrier, uint32_t us_forget, uint32_t us_engine);

/* warband.c allocator entry points (game thread only, 1 of 16 calls timed) */
enum { LPH_ALLOC, LPH_FREE, LPH_N };
int lp_heap_begin(uint32_t *t0);
void lp_heap_end(int s, uint32_t t0, int kind, uint32_t bytes, int spill);

/* gl_mt_gen.c glGenerateMipmap_mt (GL thread) */
extern volatile uint32_t lp_gl_fin_n, lp_gl_fin_us, lp_gl_mip_n, lp_gl_mip_us;
#endif
