/*
 * hitch.c - [hitch] line: every game frame longer than
 * 150 ms (start to start of CD3DApplication::Render3DEnvironment, perfgame.c), outside scene setup,
 * gets one line with what took the time in that frame:
 *   strig   Simple_trigger_list::tick (module simple triggers, outermost; perfgame2.c)
 *   script  Statement_block::run_aux (any script, outermost; perfgame2.c)
 *   party   Party::tick (world map parties, outermost) and gtick Game::tick (here)
 *   strig also shows the simple trigger spreading of this frame (strigspread.c): "defer" =
 *   due triggers left for later frames, "backlog" = waiting after the frame, "wait" = most frames a
 *   deferred trigger that ran in this frame had waited. trig = Trigger::tick from Game::tick (module
 *   triggers.txt, perfgame2.c) with the number of calls.
 *   save    save_current_game, of it check = the read-back sum (savefast.c)
 *   lazy    mesh data reloaded from meshcache.bin (KB, ms; lazymesh.c, any thread)
 *   gov     memory governor G1 (memgov.c)
 *   card    sceIoRead (game files) / sceIoPread / sceIoWrite: KB and ms of all threads (io.c, stallwd.c)
 *   r3d     the game thread's own time in Render3DEnvironment; wait = the rest of the interval
 * Log only, changes nothing. Off: ux0:data/warband/nohitch. At most 30 lines per minute.
 * Game::tick is hooked in every build, also with nohitch (perfgame3.c map morph cap: "map ran
 *   this frame").
 * ptick.c (exact Party::tick speedups) needs the Party::tick hook in every build: it is installed
 *   when [hitch] is on or ptick.c wants it (prefetch / libm memo / label budget); the timing part
 *   only with [hitch]. Game::tick passes its `this` to ptick.c (party slot order).
 */
#include <stdint.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <so_util/so_util.h>
#include "bootcuts.h"
#include "hitch.h"
#include "strigspread.h"
#include "ptick.h"
#include "reimpl/io.h"

extern so_module so_mod;
extern volatile int port_in_setup;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);

volatile uint32_t hz_us[HZ_N], hz_n[HZ_N];
volatile int hz_on;
volatile uint32_t hz_frame_no;
volatile uint32_t hz_pread_b, hz_pread_us, hz_write_b, hz_write_us;

#define HITCH_US 150000u

typedef struct {
    uint32_t us[HZ_N], n[HZ_N];
    uint32_t pb, pu, wb, wu, rb, ru;
    uint32_t defer;
} snap_t;

static void take(snap_t *s) {
    for (int i = 0; i < HZ_N; i++) {
        s->us[i] = hz_us[i];
        s->n[i] = hz_n[i];
    }
    s->pb = hz_pread_b;
    s->pu = hz_pread_us;
    s->wb = hz_write_b;
    s->wu = hz_write_us;
    s->rb = io_stats.b_read;
    s->ru = io_stats.us_read;
    s->defer = ss_defer_total;
}

static snap_t prev;
static uint32_t prev_t, win_t, win_n, dropped;
static int have_prev;

void hitch_frame(uint32_t r3d_us) {
    uint32_t now = sceKernelGetProcessTimeLow();
    uint32_t frame_no = ++hz_frame_no;
    uint32_t ss_wait = ss_wait_max; /* per frame */
    ss_wait_max = 0;
    if (!hz_on)
        return;
    snap_t cur;
    take(&cur);
    uint32_t dt = now - prev_t;
    int was = have_prev;
    snap_t p = prev;
    prev = cur;
    prev_t = now;
    have_prev = 1;
    if (!was || dt < HITCH_US || port_in_setup)
        return;
    if (now - win_t > 60000000u) {
        if (dropped)
            sceClibPrintf("[hitch] %u more frames over 150 ms not shown in the last minute\n", dropped);
        win_t = now;
        win_n = dropped = 0;
    }
    if (++win_n > 30) {
        dropped++;
        return;
    }
#define D(i) ((cur.us[i] - p.us[i]) / 1000)
    static const char *const nm[HZ_N] = { "strig", "script", "party", "gtick", "save", "check", "lazy", "gov", "trig" };
    /* the largest named cause (script time includes the triggers' scripts; save includes the check) */
    uint32_t card_ms = ((cur.pu - p.pu) + (cur.wu - p.wu) + (cur.ru - p.ru)) / 1000;
    const char *top = "unnamed";
    uint32_t top_ms = 0;
    static const int order[] = { HZ_SAVE, HZ_STRIG, HZ_TRIG, HZ_SCRIPT, HZ_PARTY, HZ_GTICK, HZ_LAZY, HZ_GOV };
    for (unsigned k = 0; k < sizeof(order) / sizeof(order[0]); k++)
        if (D(order[k]) > top_ms) {
            top_ms = D(order[k]);
            top = nm[order[k]];
        }
    if (card_ms > top_ms) {
        top_ms = card_ms;
        top = "card";
    }
    sceClibPrintf("[hitch] frame %u: %u ms (r3d %u, wait %u) | strig %u (defer %u, backlog %u, wait %u fr) | trig %u (%u) | "
                  "script %u (%u runs) | party %u (%u) | gtick %u | "
                  "save %u (check %u) | lazy %u ms %u KB | gov %u | card read %u KB %u ms, pread %u KB %u ms, write %u KB "
                  "%u ms | top: %s %u ms\n",
                  frame_no, dt / 1000, r3d_us / 1000, dt > r3d_us ? (dt - r3d_us) / 1000 : 0, D(HZ_STRIG),
                  cur.defer - p.defer, ss_backlog, ss_wait, D(HZ_TRIG), cur.n[HZ_TRIG] - p.n[HZ_TRIG], D(HZ_SCRIPT),
                  cur.n[HZ_SCRIPT] - p.n[HZ_SCRIPT], D(HZ_PARTY), cur.n[HZ_PARTY] - p.n[HZ_PARTY], D(HZ_GTICK),
                  D(HZ_SAVE), D(HZ_VERIFY), D(HZ_LAZY), cur.n[HZ_LAZY] - p.n[HZ_LAZY], D(HZ_GOV),
                  (cur.rb - p.rb) >> 10, (cur.ru - p.ru) / 1000, (cur.pb - p.pb) >> 10, (cur.pu - p.pu) / 1000,
                  (cur.wb - p.wb) >> 10, (cur.wu - p.wu) / 1000, top, top_ms);
#undef D
}

static int party_depth, gtick_depth;
static uint64_t (*party_orig)(uint32_t, uint32_t, uint32_t, uint32_t);
static uint64_t party_hook(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    if (party_depth)
        return party_orig(a, b, c, d);
    if (!hz_on) { /* hooked for ptick.c only */
        party_depth = 1;
        ptk_enter(a);
        uint64_t r = party_orig(a, b, c, d);
        ptk_leave();
        party_depth = 0;
        return r;
    }
    uint32_t t0 = sceKernelGetProcessTimeLow();
    party_depth = 1;
    ptk_enter(a); /* counted in the party time */
    uint64_t r = party_orig(a, b, c, d);
    ptk_leave();
    party_depth = 0;
    hz_us[HZ_PARTY] += sceKernelGetProcessTimeLow() - t0;
    hz_n[HZ_PARTY]++;
    return r;
}
static uint64_t (*gtick_orig)(uint32_t, uint32_t, uint32_t, uint32_t);
static uint64_t gtick_hook(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    if (gtick_depth)
        return gtick_orig(a, b, c, d);
    ptk_gtick(a); /* the Game whose party slots Party::tick walks */
    uint32_t t0 = sceKernelGetProcessTimeLow();
    gtick_depth = 1;
    uint64_t r = gtick_orig(a, b, c, d);
    gtick_depth = 0;
    hz_us[HZ_GTICK] += sceKernelGetProcessTimeLow() - t0;
    hz_n[HZ_GTICK]++;
    return r;
}

void hitch_patch(void) {
    hz_on = !port_flag("nohitch");
    /* Game::tick is counted in every build (also nohitch and release): perfgame3.c's map morph
     * cap reads "the world map ran this frame" from hz_n[HZ_GTICK] */
    static const uint32_t gx[2] = { 0xE92D4FF0, 0xED2D8B02 }; /* Game::tick 0x32ac88 */
    uintptr_t g = so_symbol(&so_mod, "_ZN4Game4tickEf");
    gtick_orig = (void *)(g ? make_trampoline(g, (uintptr_t)&gtick_hook, gx) : 0);
    ptk_patch(gtick_orig != NULL); /* the label budget needs ptk_gtick every Game::tick */
    static const uint32_t px[2] = { 0xE92D4FF0, 0xED2D8B08 }; /* Party::tick 0x1cabb0 */
    uintptr_t p = so_symbol(&so_mod, "_ZN5Party4tickEf");
    if (!hz_on) {
        if (ptk_party_hook_wanted() && gtick_orig)
            party_orig = (void *)(p ? make_trampoline(p, (uintptr_t)&party_hook, px) : 0);
        sceClibPrintf("[hitch] off (nohitch); Game::tick %s; Party::tick %s\n", gtick_orig ? "counted" : "NOT hooked",
                      party_orig ? "hooked for ptick.c" : "not hooked");
        return;
    }
    party_orig = (void *)(p ? make_trampoline(p, (uintptr_t)&party_hook, px) : 0);
    sceClibPrintf("[hitch] frames over 150 ms logged; Party::tick %s, Game::tick %s\n", party_orig ? "timed" : "NOT hooked",
                  gtick_orig ? "timed" : "NOT hooked");
}
