#ifndef WARBAND_HITCH_H
#define WARBAND_HITCH_H
/* hitch.c: per-frame cause counters for the [hitch] line (frames over 150 ms). Monotonic,
 * written by the threads named; hitch_frame() (game thread, end of each Render3DEnvironment)
 * takes the differences. Off: ux0:data/warband/nohitch (the counters stay, the line is not printed). */
#include <stdint.h>
enum {
    HZ_STRIG,   /* Simple_trigger_list::tick, outermost (game thread) */
    HZ_SCRIPT,  /* Statement_block::run_aux, outermost (game thread) */
    HZ_PARTY,   /* Party::tick, outermost (game thread) */
    HZ_GTICK,   /* Game::tick (game thread, world map) */
    HZ_SAVE,    /* save_current_game (savefast.c) */
    HZ_VERIFY,  /* its read-back check (savefast.c) */
    HZ_LAZY,    /* lazymesh reload_one: n = KB (any thread) */
    HZ_GOV,     /* memgov G1 (memgov.c) */
    HZ_TRIG,    /* Trigger::tick from Game::tick's loop (module triggers.txt, game thread) */
    HZ_N
};
extern volatile uint32_t hz_us[HZ_N], hz_n[HZ_N];
extern volatile int hz_on;
extern volatile uint32_t hz_frame_no; /* game frames so far (hitch_frame counts, also with nohitch) */
/* stallwd.c: card preads/writes (any thread): bytes and microseconds */
extern volatile uint32_t hz_pread_b, hz_pread_us, hz_write_b, hz_write_us;
void hitch_frame(uint32_t r3d_us); /* perfgame.c r3d_hook, after the frame */
#endif
