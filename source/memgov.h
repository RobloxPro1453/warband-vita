#ifndef WARBAND_MEMGOV_H
#define WARBAND_MEMGOV_H
/* memgov.c: memory governor around mission setup. */
#include <stdint.h>
#include <stddef.h>

typedef struct {
    size_t nfree;      /* newlib free (mallinfo, real) */
    size_t rsv;        /* newlib reserve chunks held for vitaGL */
    size_t phy_free;   /* spill PHYCONT tier free */
    size_t cd_free;    /* spill CDRAM tier free */
    size_t mpb_free;   /* spill multiplayer_data tier free (requests <= 48 KB) */
    size_t fmod;       /* FMOD data live (spill + newlib) */
    size_t vgl_phy;    /* vitaGL PHYCONT pool free */
    int spill_mode;    /* 1: spill-first mode */
} gov_head_t;

/* warband.c */
void warband_mem_head(gov_head_t *h);
void *warband_spare_alloc(size_t size); /* CDRAM spill tier only, NULL when full */
void warband_spare_free(void *p);       /* spill or newlib block */
static inline size_t gov_head_bytes(const gov_head_t *h) {
    return h->nfree + h->rsv + h->phy_free + h->cd_free + h->mpb_free;
}

/* memgov.c, called from warband.c's mission hooks (game thread) */
void memgov_setup_begin(void *mission);
void memgov_g1(void *mission);        /* clear_all inside setup_battle_scene: old scene freed */
void memgov_setup_done(void *mission);
void memgov_left_mission(const char *why); /* world map / end of game: not in a mission any more */
void memgov_patch(void);              /* so_patch */
extern volatile int memgov_in_mission; /* 1 from setup until the map comes back (lazymesh.c stamps) */

/* perfgame2.c: rglRenderer::render_all gate (GL thread parks outside render_all while set) */
extern volatile int gov_gl_hold;
extern volatile int gov_gl_in;
extern volatile int gov_gl_hooked;

/* lazymesh.c */
typedef struct {
    unsigned n, kb, changed, map_used, not_owner, lod_n, hash_ms, visible, lod_kept;
    unsigned gamma_n, gamma_kb; /* of n/kb, meshes changed only by the gamma pass at reload */
    unsigned ch_size, ch_gamma, ch_kb; /* of changed: sizes differ; gamma pass at reload and written
                                        * since; KB of all changed (the rest: no pass, data written) */
} lazy_reevict_t;
/* caller holds the GL gate and ran the m2m barrier; flags bit 0: inside a mission, keep meshes
 * seen recently; LZ_REEVICT_KEEP_LOD: far LOD meshes stay resident */
#define LZ_REEVICT_KEEP_LOD 2
int lazymesh_reevict(lazy_reevict_t *out, int flags);
/* prefetch worker (lazymesh.c): start at G1 (game thread), budget bytes (0: wait for one);
 * lazymesh_pf_budget: new budget (set_key, from the terrain prediction); lazymesh_pf_end (warband.c,
 * setup done): stop, free what was not used, save the hot list */
void lazymesh_pf_start(int site, uint32_t budget);
void lazymesh_pf_budget(uint32_t budget);
void lazymesh_pf_end(void);
int lazymesh_lodkeep_on(void);             /* switch (nolodkeep) */
void lazymesh_epoch_tick(void);            /* memgov_frame, every 64 game frames */
uint32_t lazymesh_resident_kb(void);       /* reloaded meshes resident now (KB), candidates or not */
void lazymesh_epoch_skip(int n);           /* G2: stamps from before count as old */
void lazymesh_split_kb(uint32_t *map_kb, uint32_t *mis_kb, uint32_t *map_n, uint32_t *mis_n);
typedef struct {
    unsigned meshes;                       /* meshes in the lazy tables (evicted + reloaded) */
    unsigned n, bytes;                     /* VB/IB ids held by them, vbo->size total */
    unsigned idle_n, idle_bytes;           /* on reloaded meshes, not drawn for idle_frames */
    unsigned ev_n, ev_bytes;               /* on meshes evicted now (CPU data on the card) */
} lz_glbuf_t;
void lazymesh_glbuf_stats(lz_glbuf_t *o, uint32_t idle_frames); /* measurement only */
void memgov_g2(const char *where);         /* warband.c early clear: lazy re-eviction on the map/menu */
extern volatile uint32_t memgov_map_nfree_kb; /* newlib free outside missions (memgov_frame), 0 unknown */

/* patch.c: release the music sample now playing (game thread). Returns the track index or -1. */
int port_music_release(void);
int port_music_drop(void);                 /* same, no immediate restart (with gov_music_hold) */
extern volatile int gov_music_hold;        /* patch.c start_track: no new track on slot 0 */
extern volatile int gov_tab_low;           /* hiresgear.c: tableaus at the engine's /4 */
extern volatile int gov_oom_flag;          /* warband.c rescue: an engine request failed */
extern volatile unsigned gov_relief_seq;
extern volatile int gov_game_tid;
int warband_mpb_check(const char *where);  /* warband.c multiplayer_data tier canaries */
void warband_mpb_stats(unsigned *used_kb, unsigned *cap_kb, unsigned *blocks, const char **state);
int warband_rescue_rearm(void);
void warband_rescue_stats(unsigned *n, unsigned *chunk_ok, unsigned *wait_ok, unsigned *last);
void memgov_frame(void);                   /* perfgame.c r3d_hook, game thread, end of every frame */
#endif
