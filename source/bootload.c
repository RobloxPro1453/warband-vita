/*
 * Boot loading steps: Starting_window::do_load (0x318278) does one step per
 * frame. Each frame also renders the loading screen and waits for the frame
 * limiter, so 296 ini steps (state 2) and 732 texture inits (state 4) paid one
 * frame each. Here several steps run per frame:
 *   state 2 (process_ini_file, one module.ini line each): until 100 ms passed;
 *   state 4 (init_resources, one texture queued per call): BOOT_TEX_BATCH calls.
 *     rglTexture::init only queues a directx_thread_call (vector, mutex), and
 *     directx_thread_step_inner drains the whole queue in one step.
 * Other states and any state change: back to the engine at once.
 * do_load returns r5 (0 while loading, 1 after the last state) at 0x31893c.
 *
 * Every state change logs one [boot] line with the time and the card I/O of
 * the finished state (io.c counters): the phase durations of the next boot.
 */
#include <stdint.h>
#include <string.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <so_util/so_util.h>

#include "reimpl/io.h"
#include "bootcuts.h"
#include "readahead.h"
#include "obbio.h"

extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);

#define BOOT_TEX_BATCH_OLD 8
#define BOOT_TEX_BATCH_C27 24 /* the loading screen frame was ~23 ms of state 4's GL-thread path */
static unsigned boot_tex_batch = BOOT_TEX_BATCH_OLD;
#define BOOT_INI_BUDGET_US 100000
#define OFF_STATE          0x258

/* 0 until the loading window has finished (read by fopen_warband). */
volatile int port_boot_done;
void hiresgear_boot_done(void); /* hiresgear.c */
void texstream_start(void);           /* texpack.c, texstream */
void texstream_stop(const char *why);
void hgstream_start(void);            /* io.c, hgpack.bin stream */
void hgstream_stop(const char *why);

static int (*do_load_orig)(uint8_t *win);

static int cur_state = -1;
static unsigned st_calls, st_frames;
static SceInt64 st_t0;
static io_stats_t st_io;

static void boot_state(int st) {
    if (st == cur_state)
        return;
    SceInt64 now = sceKernelGetProcessTimeWide();
    io_stats_t io, d;
    io_stats_get(&io);
    if (cur_state >= 0) {
        io_stats_delta(&d, &io, &st_io);
        sceClibPrintf("[boot] do_load state %d->%d at %u ms: %u ms, %u calls in %u frames; "
                      "open %u/%u ms stat %u/%u ms read %u/%u KB/%u ms; brf %u %u KB %u ms (open %u ms); "
                      "list hit %u miss %u; vtex listed %u; tex missing %u\n",
                      cur_state, st, (unsigned)(now / 1000), (unsigned)((now - st_t0) / 1000), st_calls, st_frames,
                      d.n_open, d.us_open / 1000, d.n_stat, d.us_stat / 1000, d.n_read, d.b_read >> 10,
                      d.us_read / 1000, d.n_brf, d.b_brf >> 10, d.us_brf / 1000, d.us_brf_open / 1000,
                      d.list_hit, d.list_miss, d.vtex_listed, d.n_tex_missing);
        /* Packs and texture upload: card read vs. engine copy vs. GPU upload. */
        if (d.n_tpk || d.n_tpk_miss || d.n_spk || d.n_up)
            sceClibPrintf("[boot] state %d packs: tex %u hits %u KB read %u ms in_memory %u ms, %u from card; "
                          "snd %u hits %u KB read %u ms; upload %u calls %u ms\n",
                          cur_state, d.n_tpk, d.b_tpk >> 10, d.us_tpk / 1000, d.us_tpk_mem / 1000, d.n_tpk_miss,
                          d.n_spk, d.b_spk >> 10, d.us_spk / 1000, d.n_up, d.us_up / 1000);
    } else
        sceClibPrintf("[boot] do_load first call, state %d at %u ms (batch: ini %u ms, textures %u)\n", st,
                      (unsigned)(now / 1000), BOOT_INI_BUDGET_US / 1000, boot_tex_batch);
    if (st >= 1 && st <= 7)
        boot_mark(BM_ST1 + st - 1);
    if (cur_state == 2) { /* the BRFs are done; free what the read-ahead still holds */
        readahead_finish("state 2 done");
        texstream_start(); /* state 4's textures, in pack order (the card is idle in state 3) */
        hgstream_start();  /* the flora512/sky textures state 4 asks for (~2 MB, done before state 4) */
    }
    if (cur_state == 5) { /* no more boot textures; free the stream's window */
        texstream_stop("state 5 done");
        hgstream_stop("state 5 done");
    }
    if (st == 6 && cur_state != 6)
        sndstream_start(); /* state 6 reads the sounds first, in pack order */
    cur_state = st;
    st_calls = st_frames = 0;
    st_t0 = now;
    st_io = io;
}

static int do_load_hook(uint8_t *win) {
    volatile int *state = (volatile int *)(win + OFF_STATE);
    int st = *state;
    boot_state(st);
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    int r = do_load_orig(win);
    unsigned calls = 1;
    while (r == 0 && *state == st && (st == 2 || st == 4)) {
        if (st == 2 && sceKernelGetProcessTimeWide() - t0 >= BOOT_INI_BUDGET_US)
            break;
        if (st == 4 && calls >= boot_tex_batch)
            break;
        r = do_load_orig(win);
        calls++;
    }
    st_calls += calls;
    st_frames++;
    boot_state(*state);
    if (r != 0 && !port_boot_done) {
        port_boot_done = 1;
        sceClibPrintf("[boot] do_load done at %u ms\n", (unsigned)(sceKernelGetProcessTimeWide() / 1000));
        hiresgear_boot_done();
        readahead_finish("do_load done"); /* no-op if state 2 already ended it */
        texstream_stop("do_load done");    /* no-op if already stopped */
        hgstream_stop("do_load done");     /* same */
        sndstream_stop("do_load done");
        obb_boot_line(); /* obbio.c summary */
        boot_mark(BM_DONE);
        boot_summary();
    }
    return r;
}

void texpack_patch(void); /* texpack.c */
void hiresgear_patch(void); /* hiresgear.c */

/* Called from so_patch. */
void bootload_patch(void) {
    texpack_patch();
    hiresgear_patch();
    readahead_patch(); /* BRF read-ahead (readahead.c) */
    boot_tex_batch = bc_texbatch ? BOOT_TEX_BATCH_C27 : BOOT_TEX_BATCH_OLD;
    static const uint32_t ex[2] = { 0xE92D4FF0, 0xE24DDFBD }; /* push {r4-fp,lr}; sub sp, sp, #0x2f4 */
    uintptr_t f = (uintptr_t)so_symbol(&so_mod, "_ZN15Starting_window7do_loadEv");
    do_load_orig = (void *)(f ? make_trampoline(f, (uintptr_t)&do_load_hook, ex) : 0);
    if (!do_load_orig)
        port_boot_done = 1; /* no hook, no end signal: no [boot] open lines */
    sceClibPrintf("[boot] do_load batching %s\n", do_load_orig ? "on" : "OFF");
}
