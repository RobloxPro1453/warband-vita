/*
 * strigspread.c - simple trigger spreading.
 *
 * Device evidence (world map, before this file): every 1-2 minutes one frame of 560-800 ms in which
 * Simple_trigger_list::tick ran 12-16 scripts for 537-707 ms. simple_triggers.txt (Native) has 110
 * triggers: 14 every hour, 30 every 24 h, 8 every 168 h, ... A trigger's last-run stamp is set to
 * the clock of the frame it fires, so triggers with the same interval stay in step and fire in the
 * same frame.
 *
 * Simple_trigger_list::tick(int ev) 0x1aab3c (list: +0 count, +4 array of 176 B entries; entry +0
 * float interval in game hours, +4 Statement_block, +160 clock index, +168 int64 last-run stamp):
 *   for i in 0..count-1:
 *     interval < -1.0: an event trigger; runs (no stamp) when round(interval) == ev.
 *     else: due when ev >= 0 and (clock[idx] - stamp) / 100000.0 >= interval
 *           (0x1aabe0-0x1aac24); then stamp = clock[idx] (stm at 0x1aac28) and the script runs
 *           (bl Statement_block::run_aux at 0x1aac4c, r0 = entry + 4).
 *     after each entry, when ev is odd and >= 1: stop if the game's request vector (game+0x79c/0x7a0)
 *     ends in a type 18 request; the triggers after it then fire in a later frame (unstamped).
 * The module list is game+0x140c8, ticked by Game::tick with ev 0x10001 (call 0x32ae08, return
 * 0x32ae0c). Map_window::check (-6, -8) and Map_event::simulate_battle (-5) tick it with events;
 * those only run event triggers. Other lists (items, scene props, party templates, presentations)
 * are ticked with negative events only.
 *
 * What this does (only for the Game::tick call, only for periodic entries):
 *  - At the call's start the stamps of all entries are copied (snap).
 *  - perfgame2.c's run_aux hook asks ss_run_ok() for every run_aux called from 0x1aac50. The
 *    engine has just written the new stamp. When the frame's budget (25 ms of managed tick time in
 *    this game frame) is used up, the trigger is deferred: its stamp goes back to the snapshot (as
 *    if it had not been checked yet) and the script is not run. It stays due (the clock only grows,
 *    the stamp is unchanged) and is offered again in the next Game::tick.
 *  - Order: while triggers are waiting, a newly due trigger waits behind them (first in, first
 *    out); waiting ones run while the frame's budget lasts.
 *  - Always run: the first trigger of a frame (the first waiting one when there is a backlog),
 *    triggers whose interval is not more than two clock steps (the game time the last frame
 *    covered; this includes intervals <= 0, due every frame, and an unknown step: such a trigger
 *    comes due again within a frame or two, holding it would fold two runs into one), a waiting
 *    trigger that has waited 30 map ticks or 3/4 of its interval in game time (the limit: when the
 *    load is larger than the budget the backlog cannot grow, it degrades to the old bunching a few
 *    frames later), event triggers, and anything outside the managed call (nested ticks of other
 *    lists from a script, event ticks). A waiting trigger does not run in the frame it was
 *    deferred in unless one of these forces it.
 *  - When a deferred trigger finally runs, its stamp is set to the value the engine wrote in the
 *    frame where it first came due (the clock of that frame), not the later one. Its next firing
 *    is then at the same game time as without spreading: no drift, no extra or missing runs. If a
 *    long frame pushed the wait past a whole interval, the original would have run it a second time
 *    in this frame: that second instance waits in turn (due since this frame's clock, the stamp it
 *    gets when it runs) and runs in a later frame.
 *  - Deferring never stamps, running stamps: over any stretch it runs as often as without
 *    spreading, minus the instances still waiting at that moment (host model, fixed and jittered
 *    game time per frame: per-trigger run counts equal to the engine loop's, except one run for
 *    each trigger waiting at the end; at most one instance per frame).
 *  - An entry that has not been offered for 120 map ticks while waiting (no longer due) is forgotten;
 *    if it is due later it is a fresh trigger.
 * Map paused / menus / missions: Game::tick returns before the trigger tick (0x32ad28, except the
 * game+0x14204 == 2 mode, which ticks it with event 1 from the same call); deferred triggers stay
 * due and run at the next map ticks (the engine's own type 18 stop does the same). Their wait is
 * counted in map ticks, so a menu does not force them all into the first tick after it.
 * Save: a deferred trigger is saved with its old stamp (due); after loading it fires as soon as the
 * map ticks. Load: Simple_trigger_list::load_state (0x314118, only caller Game::load_state) is
 * hooked; after it nothing is pending any more and the loaded stamps decide what is due. As a second
 * guard an entry is not treated as pending when its stamp is no longer the one it was deferred with,
 * or when the clock is now earlier than the clock of its first deferral.
 *
 * Lines: "[strig] spread from frame F: ..." when a backlog starts, "[strig] spread done ..." when it
 * is empty again (at most 20 lines per minute); hitch.c adds "defer N, backlog B, wait W fr".
 * Off: ux0:data/warband/nostrigspread (the hooks then behave as the engine does).
 *
 * Profile (log only, changes nothing the game does; off: ux0:data/warband/nostrigprof).
 * With spreading on, on the device: every 5-15 s a 540-960 ms frame in which one simple trigger run took 500-870 ms
 * by itself (nothing was deferred). This finds which one and what it does:
 *  - once, when Game::tick first ticks the module list: "[strig] N simple triggers by interval: ..."
 *    (trigger indices per interval, the same indices as simple_triggers.txt order).
 *  - every run of a module simple trigger called from Simple_trigger_list::tick (0x1aac50; the list
 *    Game::tick ticks, any event) is timed in perfgame2.c's run_aux hook. A run of >= 60 ms gives
 *    "[strig] slow trigger #I interval H h: T ms (O ops, C script calls)". ops = Operation runs
 *    (Statement_block::run_op 0x1ae708, hooked here: every op except the ones run_aux does itself:
 *    call_script, try_*, loops, store_script_param*), script calls = run_aux calls inside the run.
 *  - while such a run goes on, the run_op hook keeps the current opcode and perfgame2.c's run_aux
 *    hook the current script; a sampling thread (strig_prof, priority 64) reads them every 1 ms.
 *    A slow run then also gets (at most once a minute per trigger) "[strig]   #I time by op ..." (top
 *    8 opcodes by samples, with how often each ran; ctl = run_aux's own work: loops, try, call_script)
 *    and "[strig]   #I scripts ..." (top scripts by own time, and by time under the scripts the
 *    trigger itself calls). The game thread only stores a few words per op/script; no clock reads.
 *  At most 30 of these lines per minute.
 */
#include <stdint.h>
#include <string.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <so_util/so_util.h>
#include "bootcuts.h"
#include "hitch.h"
#include "strigspread.h"

extern so_module so_mod;

#define SS_MAX 512          /* entries handled (Native: 110) */
#define SS_BUDGET_US 25000u /* managed tick time per game frame before due triggers wait */
#define SS_WAIT_MAX 30u     /* map ticks (managed calls, ~frames while the map runs) a deferred trigger waits at most */
#define SS_LATE_FRAC 0.75   /* ... and game time, as a part of its interval */
#define ST_SZ 176
#define ST_STAMP 168
/* the number the [hitch] line of the current game frame shows (hitch_frame counts at the frame end) */
#define FRAME() (hz_frame_no + 1)

volatile uint32_t ss_defer_total, ss_backlog, ss_wait_max;
uintptr_t ss_ret_gtick, ss_ret_runaux;

static int ss_on;
static int depth, m_level; /* Simple_trigger_list::tick nesting; nesting level of the managed call (0 none) */
static uint8_t *m_arr;     /* entries of the managed list (kept between calls) */
static uint8_t *m_list;
static int m_count;
static uint32_t m_t0;
static int m_runs, m_defers; /* this call */
static int m_backlog0;       /* triggers waiting when the call started */

/* per game frame */
static uint32_t f_no = ~0u, f_used_us;
static int f_runs, f_pend_runs;

static int64_t snap[SS_MAX];   /* stamps at the managed call's start */
static int64_t old_st[SS_MAX]; /* stamp kept while deferred (= snapshot at the first deferral) */
static int64_t due_st[SS_MAX]; /* stamp the engine wrote when it first came due */
static uint32_t pend_fr[SS_MAX];   /* frame of the deferral (stats, "not in the same frame") */
static uint32_t pend_call[SS_MAX]; /* managed call of the deferral: waits are counted in map ticks */
static uint8_t pend[SS_MAX];
static int pend_n;
/* review fix: the list's clock (one clock index per list, Simple_trigger_list::read) as the engine
 * wrote it into a due entry, per managed call; its advance since the last call it was seen in is the
 * game time one frame covers now (-1 = not known) */
static uint32_t call_no, clk_call;
static int64_t clk_seen, clk_step = -1;

/* backlog episode */
static int ep_on, ep_new;
static uint32_t ep_fr0, ep_trigs, ep_defers, ep_runs, ep_wait, ep_ticks, ep_tick_us, ep_stale, ep_first_us;
static uint32_t ep_first_runs, ep_first_defers, ep_forced;
static uint32_t ln_t, ln_n, ln_drop;
static volatile uint32_t load_gen; /* Simple_trigger_list::load_state calls (any thread) */
static uint32_t load_seen;

static int64_t ld64(const uint8_t *p) {
    int64_t v;
    memcpy(&v, p, 8);
    return v;
}
static void st64(uint8_t *p, int64_t v) {
    memcpy(p, &v, 8);
}

static int line_ok(void) {
    uint32_t now = sceKernelGetProcessTimeLow();
    if (now - ln_t > 60000000u) {
        if (ln_drop)
            sceClibPrintf("[strig] %u more lines not shown in the last minute\n", ln_drop);
        ln_t = now;
        ln_n = ln_drop = 0;
    }
    if (++ln_n > 20) {
        ln_drop++;
        return 0;
    }
    return 1;
}

static void unpend(int i) {
    pend[i] = 0;
    pend_n--;
}

uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);

/* ---- profile ------------------------------------------------------------------------------ */
#define SP_SLOW_US 60000u /* a run this long is logged */
#define SP_NS 2048        /* samples per run (1 ms apart: 2 s) */
#define SP_OPS 4096       /* opcodes counted (Native's highest is about 2400) */
#define SP_STK 64
#define SP_TOUCH 512

volatile int sp_on;
uintptr_t sp_ret_runaux;
static uintptr_t sp_ret_gtick;
static uint8_t *sp_arr; /* entries of the list Game::tick ticks */
static int sp_n;
static uint8_t *sp_said_arr;
static int sp_said_n;

static volatile int sp_act;           /* a profiled run is going on (game thread writes) */
static volatile uint32_t sp_gen;      /* profiled runs so far */
static volatile uint32_t sp_cur_op;   /* opcode + 1 of the innermost run_op, 0 = run_aux's own work */
static uint8_t *volatile sp_cur_blk;  /* innermost Statement_block */
static uint8_t *volatile sp_cur_top;  /* block of the script the trigger called (NULL: trigger body) */
static uint8_t *sp_trig_blk;
static int sp_idx, sp_d;
static uint8_t *sp_stk[SP_STK];
static uint32_t sp_t0, sp_ops, sp_calls;
static uint32_t sp_cnt[SP_OPS];
static uint16_t sp_touch[SP_TOUCH];
static int sp_ntouch;
/* samples (sampling thread writes, game thread reads after the run) */
static volatile uint32_t sp_ns;
static uint32_t sp_s_op[SP_NS];
static uint8_t *sp_s_blk[SP_NS], *sp_s_top[SP_NS];
static uint32_t sp_det_t[SS_MAX]; /* last detail lines per trigger (process time, 0 none) */
static uint32_t sp_ln_t, sp_ln_n, sp_ln_drop;

static int sp_line_room(int n) {
    uint32_t now = sceKernelGetProcessTimeLow();
    if (now - sp_ln_t > 60000000u) {
        if (sp_ln_drop)
            sceClibPrintf("[strig] %u slow trigger lines not shown in the last minute\n", sp_ln_drop);
        sp_ln_t = now;
        sp_ln_n = sp_ln_drop = 0;
    }
    return sp_ln_n + n <= 30;
}
static int sp_line_ok(int n) {
    if (!sp_line_room(n)) {
        sp_ln_drop += n;
        return 0;
    }
    sp_ln_n += n;
    return 1;
}

/* interval in tenths of an hour as text ("0", "0.1", "24", "event -6") */
static void iv_text(char *b, unsigned cap, float iv) {
    if (iv < -1.0f) {
        sceClibSnprintf(b, cap, "event %d", (int)(iv - 0.5f));
        return;
    }
    int t = (int)(iv * 10.0f + (iv < 0 ? -0.5f : 0.5f));
    if (t % 10)
        sceClibSnprintf(b, cap, "%s%d.%d", t < 0 ? "-" : "", (t < 0 ? -t : t) / 10, (t < 0 ? -t : t) % 10);
    else
        sceClibSnprintf(b, cap, "%d", t / 10);
}

static float entry_iv(const uint8_t *e) {
    float iv;
    memcpy(&iv, e, 4);
    return iv;
}

/* once per module list: trigger indices per interval */
static void sp_list_lines(void) {
    char b[600], ivt[24];
    int len = 0, groups = 0;
    static uint8_t done[SS_MAX];
    memset(done, 0, sizeof(done));
    len = sceClibSnprintf(b, sizeof(b), "[strig] %d simple triggers by interval (h: indices):", sp_n);
    for (int i = 0; i < sp_n && i < SS_MAX; i++) {
        if (done[i])
            continue;
        float iv = entry_iv(sp_arr + i * ST_SZ);
        iv_text(ivt, sizeof(ivt), iv);
        if (len > 440) {
            sceClibPrintf("%s\n", b);
            len = sceClibSnprintf(b, sizeof(b), "[strig]   ...");
        }
        len += sceClibSnprintf(b + len, sizeof(b) - len, "%s %s:", groups++ ? " |" : "", ivt);
        for (int j = i; j < sp_n && j < SS_MAX; j++)
            if (!done[j] && entry_iv(sp_arr + j * ST_SZ) == iv) {
                done[j] = 1;
                if (len > 560) {
                    sceClibPrintf("%s\n", b);
                    len = sceClibSnprintf(b, sizeof(b), "[strig]   ... %s:", ivt);
                }
                len += sceClibSnprintf(b + len, sizeof(b) - len, " %d", j);
            }
    }
    sceClibPrintf("%s\n", b);
}

static void sp_tick(uint8_t *list) {
    int n = *(int *)list;
    uint8_t *arr = *(uint8_t **)(list + 4);
    if (n <= 0 || !arr)
        return;
    sp_arr = arr;
    sp_n = n;
    if (arr != sp_said_arr || n != sp_said_n) {
        sp_said_arr = arr;
        sp_said_n = n;
        memset(sp_det_t, 0, sizeof(sp_det_t));
        sp_list_lines();
    }
}

/* a Statement_block's name (rglString at +12: +4 char pointer, 0 = empty); scripts: "script: x" */
static const char *blk_name(const uint8_t *blk, char *tmp, unsigned cap) {
    if (!blk)
        return "(trigger body)";
    if (blk == sp_trig_blk) {
        sceClibSnprintf(tmp, cap, "trigger #%d", sp_idx);
        return tmp;
    }
    const char *p = *(const char *const *)(blk + 16);
    if (!p || !*p) {
        sceClibSnprintf(tmp, cap, "block %p", (const void *)blk);
        return tmp;
    }
    if (!strncmp(p, "script: ", 8))
        p += 8;
    /* copied and cut (no %.Ns in the log printf) */
    unsigned k = 0;
    while (p[k] && k + 1 < cap) {
        tmp[k] = p[k];
        k++;
    }
    tmp[k] = 0;
    return tmp;
}

typedef struct {
    uintptr_t key;
    uint32_t n;
} sp_kv;

static int kv_add(sp_kv *t, int n, int cap, uintptr_t key) {
    for (int i = 0; i < n; i++)
        if (t[i].key == key) {
            t[i].n++;
            return n;
        }
    if (n < cap) {
        t[n].key = key;
        t[n].n = 1;
        return n + 1;
    }
    return n;
}
static void kv_sort(sp_kv *t, int n) {
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && t[j].n > t[j - 1].n; j--) {
            sp_kv x = t[j];
            t[j] = t[j - 1];
            t[j - 1] = x;
        }
}

static void sp_report(uint32_t us) {
    char ivt[24], b[900], tmp[52];
    float iv = entry_iv(sp_trig_blk - 4);
    iv_text(ivt, sizeof(ivt), iv);
    uint32_t now = sceKernelGetProcessTimeLow();
    int det = sp_idx < SS_MAX && (!sp_det_t[sp_idx] || now - sp_det_t[sp_idx] > 60000000u);
    if (det && !sp_line_room(3))
        det = 0; /* the headline still fits: details next time */
    if (!sp_line_ok(det ? 3 : 1))
        return;
    sceClibPrintf("[strig] slow trigger #%d interval %s h: %u ms (%u ops, %u script calls)\n", sp_idx, ivt, us / 1000,
                  sp_ops, sp_calls);
    if (!det)
        return;
    sp_det_t[sp_idx] = now ? now : 1;
    uint32_t ns = sp_ns;
    if (ns > SP_NS)
        ns = SP_NS;
    static sp_kv ko[256], ks[256], kt[256];
    int no = 0, nsc = 0, nt = 0;
    for (uint32_t k = 0; k < ns; k++) {
        no = kv_add(ko, no, 256, sp_s_op[k]);
        nsc = kv_add(ks, nsc, 256, (uintptr_t)sp_s_blk[k]);
        nt = kv_add(kt, nt, 256, (uintptr_t)sp_s_top[k]);
    }
    int len;
    if (ns) {
        kv_sort(ko, no);
        len = sceClibSnprintf(b, sizeof(b), "[strig]   #%d time by op (%u samples; op: %% of time, runs):", sp_idx, ns);
        for (int i = 0; i < no && i < 8; i++) {
            uint32_t op = ko[i].key;
            if (op)
                len += sceClibSnprintf(b + len, sizeof(b) - len, " %u: %u%%, %u;", op - 1, ko[i].n * 100 / ns,
                                       op - 1 < SP_OPS ? sp_cnt[op - 1] : 0);
            else
                len += sceClibSnprintf(b + len, sizeof(b) - len, " ctl: %u%%;", ko[i].n * 100 / ns);
        }
    } else {
        /* no samples (thread not running): opcodes by runs */
        static sp_kv kc[SP_TOUCH];
        int nc = 0;
        for (int i = 0; i < sp_ntouch; i++) {
            kc[nc].key = sp_touch[i];
            kc[nc++].n = sp_cnt[sp_touch[i]];
        }
        kv_sort(kc, nc);
        len = sceClibSnprintf(b, sizeof(b), "[strig]   #%d no samples; ops by runs:", sp_idx);
        for (int i = 0; i < nc && i < 8; i++)
            len += sceClibSnprintf(b + len, sizeof(b) - len, " %u: %u;", (unsigned)kc[i].key, kc[i].n);
    }
    sceClibPrintf("%s\n", b);
    if (!ns) {
        sceClibPrintf("[strig]   #%d scripts: no samples\n", sp_idx);
        return;
    }
    kv_sort(ks, nsc);
    kv_sort(kt, nt);
    len = sceClibSnprintf(b, sizeof(b), "[strig]   #%d scripts, own time:", sp_idx);
    for (int i = 0; i < nsc && i < 4; i++)
        len += sceClibSnprintf(b + len, sizeof(b) - len, " %s %u%%;",
                               blk_name((const uint8_t *)ks[i].key, tmp, sizeof(tmp)), ks[i].n * 100 / ns);
    len += sceClibSnprintf(b + len, sizeof(b) - len, " | under the trigger's calls:");
    for (int i = 0; i < nt && i < 4; i++)
        len += sceClibSnprintf(b + len, sizeof(b) - len, " %s %u%%;",
                               blk_name((const uint8_t *)kt[i].key, tmp, sizeof(tmp)), kt[i].n * 100 / ns);
    sceClibPrintf("%s\n", b);
}

int sp_enter(uint8_t *blk, uintptr_t ret) {
    if (sp_act) {
        sp_calls++;
        if (sp_d < SP_STK)
            sp_stk[sp_d] = blk;
        if (sp_d++ == 0)
            sp_cur_top = blk;
        sp_cur_blk = blk;
        return 2;
    }
    if (ret != sp_ret_runaux || !sp_arr)
        return 0;
    uint8_t *e = blk - 4;
    if (e < sp_arr || e >= sp_arr + sp_n * ST_SZ || (uint32_t)(e - sp_arr) % ST_SZ)
        return 0;
    sp_idx = (e - sp_arr) / ST_SZ;
    sp_trig_blk = blk;
    sp_d = 0;
    sp_ops = sp_calls = 0;
    for (int i = 0; i < sp_ntouch; i++)
        sp_cnt[sp_touch[i]] = 0;
    sp_ntouch = 0;
    sp_cur_op = 0;
    sp_cur_blk = blk;
    sp_cur_top = NULL;
    sp_ns = 0;
    sp_gen++;
    __sync_synchronize();
    sp_act = 1;
    sp_t0 = sceKernelGetProcessTimeLow();
    return 1;
}

void sp_leave(int tok) {
    if (tok == 2) {
        if (--sp_d > 0)
            sp_cur_blk = sp_d <= SP_STK ? sp_stk[sp_d - 1] : sp_cur_blk;
        else {
            sp_d = 0;
            sp_cur_blk = sp_trig_blk;
            sp_cur_top = NULL;
        }
        return;
    }
    uint32_t us = sceKernelGetProcessTimeLow() - sp_t0;
    sp_act = 0;
    __sync_synchronize();
    if (us >= SP_SLOW_US)
        sp_report(us);
}

/* Statement_block::run_op(this, locals, const int &op_index, const int &) 0x1ae708: the only caller
 * of Operation::run; the operation is this->ops + index * 152, its first word the opcode with the
 * neg / this_or_next flags in the top 4 bits */
static uint64_t (*rop_orig)(uint32_t, uint32_t, uint32_t, uint32_t);
static uint64_t rop_hook(uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    if (!sp_act)
        return rop_orig(a0, a1, a2, a3);
    const uint8_t *op = *(const uint8_t *const *)a0 + *(const int *)a2 * 152;
    uint32_t code = *(const uint32_t *)op & 0x0fffffffu;
    uint32_t prev = sp_cur_op;
    sp_ops++;
    if (code < SP_OPS && !sp_cnt[code]++ && sp_ntouch < SP_TOUCH)
        sp_touch[sp_ntouch++] = (uint16_t)code;
    sp_cur_op = code + 1;
    uint64_t r = rop_orig(a0, a1, a2, a3);
    sp_cur_op = prev;
    return r;
}

static int sp_thread(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    for (;;) {
        if (!sp_act) {
            sceKernelDelayThread(4000);
            continue;
        }
        sceKernelDelayThread(1000);
        uint32_t g = sp_gen;
        if (!sp_act)
            continue;
        uint32_t o = sp_cur_op;
        uint8_t *b = sp_cur_blk, *t = sp_cur_top;
        uint32_t n = sp_ns;
        __sync_synchronize();
        /* a run that ended (or a new one) since the check: drop the sample */
        if (n < SP_NS && sp_act && sp_gen == g) {
            sp_s_op[n] = o;
            sp_s_blk[n] = b;
            sp_s_top[n] = t;
            sp_ns = n + 1;
        }
    }
    return 0;
}

static void sp_init(int hooks_ok, int code_ok) {
    if (port_flag("nostrigprof")) {
        sceClibPrintf("[strig] slow trigger profile off (nostrigprof)\n");
        return;
    }
    if (!hooks_ok || !code_ok) {
        sceClibPrintf("[strig] slow trigger profile off: %s\n", hooks_ok ? "code not as expected" : "not hooked");
        return;
    }
    static const uint32_t rx[2] = { 0xE92D47F0, 0xE24DDE2A }; /* Statement_block::run_op 0x1ae708 */
    const uint32_t *t = (const uint32_t *)so_mod.text_base;
    /* run_aux's only run_op call, run_op's only Operation::run call */
    if (t[0x1ad9e8 / 4] != 0xEB000346 || t[0x1ae750 / 4] != 0xEBFE9BA2) {
        sceClibPrintf("[strig] slow trigger profile off: run_op calls not as expected\n");
        return;
    }
    rop_orig = (void *)make_trampoline(so_mod.text_base + 0x1ae708, (uintptr_t)&rop_hook, rx);
    SceUID th = sceKernelCreateThread("strig_prof", sp_thread, 64, 0x1000, 0, 0, NULL);
    if (th >= 0)
        sceKernelStartThread(th, 0, NULL);
    sp_ret_gtick = so_mod.text_base + 0x32ae0c;
    sp_ret_runaux = so_mod.text_base + 0x1aac50;
    sp_on = 1;
    sceClibPrintf("[strig] slow trigger profile on: runs of %u ms and more logged, op counts %s, sampling %s "
                  "(nostrigprof)\n",
                  SP_SLOW_US / 1000, rop_orig ? "on" : "OFF (run_op not hooked)", th >= 0 ? "on" : "OFF");
}

int ss_tick_enter(uint8_t *list, int ev, uintptr_t ret) {
    if (sp_on && ret == sp_ret_gtick)
        sp_tick(list);
    if (!ss_on)
        return 0;
    depth++;
    if (ret != ss_ret_gtick || m_level || ev < 0)
        return 0;
    int n = *(int *)list;
    uint8_t *arr = *(uint8_t **)(list + 4);
    if (n <= 0 || !arr)
        return 0;
    if (n > SS_MAX) {
        static int said;
        if (!said++)
            sceClibPrintf("[strig] %d simple triggers, more than %d: not spread\n", n, SS_MAX);
        return 0;
    }
    if (list != m_list || arr != m_arr || n != m_count || load_gen != load_seen) {
        /* another module list or a loaded game: nothing pending carries over */
        if (pend_n && line_ok())
            sceClibPrintf("[strig] %d waiting triggers dropped: %s\n", pend_n,
                          load_gen != load_seen ? "game loaded, its stamps decide" : "trigger list changed");
        if (pend_n)
            ep_stale++;
        memset(pend, 0, sizeof(pend));
        pend_n = 0;
        clk_call = 0;
        clk_step = -1;
        load_seen = load_gen;
        m_list = list;
        m_arr = arr;
        m_count = n;
    }
    for (int i = 0; i < n; i++)
        snap[i] = ld64(arr + i * ST_SZ + ST_STAMP);
    uint32_t fr = FRAME();
    if (fr != f_no) {
        f_no = fr;
        f_used_us = 0;
        f_runs = f_pend_runs = 0;
    }
    call_no++;
    /* review fix: an entry that has not been offered for 4x the wait limit (in map ticks) is no
     * longer due (the clock went back without a load, or the engine's type 18 stop kept it out):
     * forget its first due clock. It is not skipped: if it is due it is offered as a fresh trigger.
     * Without this one such entry would keep every newly due trigger waiting (m_backlog0) for good. */
    for (int i = 0; i < n && pend_n > 0; i++)
        if (pend[i] && call_no - pend_call[i] > 4 * SS_WAIT_MAX) {
            unpend(i);
            ep_stale++;
        }
    m_level = depth;
    m_runs = m_defers = 0;
    m_backlog0 = pend_n;
    m_t0 = sceKernelGetProcessTimeLow();
    return 1;
}

int ss_run_ok(uint8_t *blk) {
    if (!m_level || depth != m_level)
        return 1; /* a nested tick of another list (or the same address outside the managed call) */
    uint8_t *e = blk - 4;
    if (e < m_arr || e >= m_arr + m_count * ST_SZ || (uint32_t)(e - m_arr) % ST_SZ)
        return 1;
    int i = (e - m_arr) / ST_SZ;
    float iv;
    memcpy(&iv, e, 4);
    if (iv < -1.0f)
        return 1; /* event trigger (never stamped) */
    int64_t now_st = ld64(e + ST_STAMP); /* what the engine just wrote: this frame's clock */
    if (clk_call != call_no) {
        /* first due entry of this call: the clock's advance since the last call it was seen in (all
         * of them, not an average: a longer step only holds fewer triggers) */
        clk_step = clk_call && now_st >= clk_seen ? now_st - clk_seen : -1;
        clk_seen = now_st;
        clk_call = call_no;
    }
    int pending = pend[i] && old_st[i] == snap[i] && due_st[i] <= now_st;
    if (pend[i] && !pending) {
        unpend(i); /* stamp changed or clock went back since it was deferred: a fresh due trigger */
        ep_stale++;
    }
    uint32_t used = f_used_us + (sceKernelGetProcessTimeLow() - m_t0);
    double late = pending ? (double)(now_st - due_st[i]) : 0.0, ivc = (double)iv * 100000.0;
    /* review fix: only a trigger whose interval is more than two clock steps (one frame's game time)
     * may wait. A shorter one comes due again within a frame or two: holding it would fold two of
     * its runs into one (sim: 0.1 h trigger -23 % runs at 100 ms frames, 0.1/0.5 h -49 % at 300 ms).
     * Intervals <= 0 (due every frame) and an unknown step never wait. */
    int holdable = iv > 0.0f && clk_step >= 0 && ivc > 2.0 * (double)clk_step;
    /* never late by SS_LATE_FRAC of its interval (game time) or by SS_WAIT_MAX map ticks: the backlog
     * cannot grow without bound when the frame's budget is too small for the load */
    int force = !holdable;
    if (pending && !force)
        force = late >= ivc * SS_LATE_FRAC || call_no - pend_call[i] >= SS_WAIT_MAX;
    /* (review fix: the wait limit counts map ticks, not frames. A first version counted frames, so after a
     * town menu or a pause of 30+ frames every waiting trigger was forced in the first map tick:
     * the bunching came back on leaving the menu.) */
    /* a waiting trigger runs in a later frame than the one it was deferred in (two Game::tick calls
     * in one frame must not run two of its instances), unless forced */
    int ok = pending ? FRAME() != pend_fr[i] && (used < SS_BUDGET_US || f_pend_runs == 0)
                     : !m_backlog0 && (used < SS_BUDGET_US || f_runs == 0); /* older ones first */
    if (force || ok) {
        f_runs++;
        m_runs++;
        if (!ok && pending)
            ep_forced++;
        if (pending) {
            f_pend_runs++;
            uint32_t w = FRAME() - pend_fr[i];
            if (w > ss_wait_max)
                ss_wait_max = w;
            if (w > ep_wait)
                ep_wait = w;
            /* the stamp it would have got in its own frame: its next run is at the same game time
             * as without spreading */
            st64(e + ST_STAMP, due_st[i]);
            if (late >= ivc) {
                /* review fix: it waited a whole interval (a long frame after the deferral), so
                 * without spreading it would have run a second time in this frame. That instance
                 * waits now, due since this frame's clock: it runs in a later frame (at once if it
                 * is not holdable any more) and then gets this frame's clock as its stamp. A first version kept
                 * the engine's stamp here and that run was lost. The stamp stays the old due clock
                 * until then, so the engine keeps offering it. */
                old_st[i] = due_st[i];
                due_st[i] = now_st;
                pend_fr[i] = FRAME();
                pend_call[i] = call_no;
                ep_trigs++;
                return 1;
            }
            unpend(i);
        }
        return 1;
    }
    st64(e + ST_STAMP, snap[i]); /* not checked yet, still due */
    if (!pending) {
        pend[i] = 1;
        pend_n++;
        pend_fr[i] = FRAME();
        pend_call[i] = call_no;
        old_st[i] = snap[i];
        due_st[i] = now_st;
        if (!ep_on) {
            ep_on = ep_new = 1;
            ep_fr0 = FRAME();
            ep_trigs = ep_defers = ep_runs = ep_wait = ep_ticks = ep_tick_us = ep_stale = ep_forced = 0;
        }
        ep_trigs++;
    }
    m_defers++;
    ep_defers++;
    ss_defer_total++;
    return 0;
}

void ss_tick_leave(int managed) {
    if (!ss_on)
        return;
    depth--;
    if (!managed)
        return;
    uint32_t us = sceKernelGetProcessTimeLow() - m_t0;
    f_used_us += us;
    m_level = 0;
    /* pending entries whose stamp changed under them (a game was loaded) are not pending any more */
    for (int i = 0; i < m_count && pend_n > 0; i++)
        if (pend[i] && ld64(m_arr + i * ST_SZ + ST_STAMP) != old_st[i]) {
            unpend(i);
            ep_stale++;
        }
    ss_backlog = pend_n;
    if (!ep_on)
        return;
    ep_ticks++;
    ep_runs += m_runs;
    if (us > ep_tick_us)
        ep_tick_us = us;
    if (ep_new) {
        ep_new = 0;
        ep_first_us = us;
        ep_first_runs = m_runs;
        ep_first_defers = m_defers;
        if (line_ok())
            sceClibPrintf("[strig] spread from frame %u: %u ran in %u ms, %u deferred\n", ep_fr0, ep_first_runs,
                          ep_first_us / 1000, ep_first_defers);
    }
    if (pend_n == 0) {
        ep_on = 0;
        if (line_ok())
            sceClibPrintf("[strig] spread done: %u triggers waited (%u deferrals) over %u frames, max wait %u frames, "
                          "%u ran in %u ticks, longest tick %u ms, %u run over budget at their limit%s\n",
                          ep_trigs, ep_defers, FRAME() - ep_fr0 + 1, ep_wait, ep_runs, ep_ticks, ep_tick_us / 1000,
                          ep_forced, ep_stale ? " (some dropped by a load)" : "");
    }
}

static uint64_t (*lst_orig)(void *list, void *stream);
static uint64_t lst_hook(void *list, void *stream) {
    uint64_t r = lst_orig(list, stream);
    load_gen++;
    return r;
}

void ss_init(int hooks_ok) {
    const uint32_t *t = (const uint32_t *)so_mod.text_base;
    /* the code described above, word for word */
    static const struct {
        uint32_t off, word;
    } chk[] = {
        { 0x1aab94, 0xED18AA28 }, /* vldr s20, [r8, #-160]   interval at +0 */
        { 0x1aabe0, 0xE7B03006 }, /* ldr r3, [r0, r6]!       clock index at +160 */
        { 0x1aabf0, 0xE5B92008 }, /* ldr r2, [r9, #8]!       stamp at +168 */
        { 0x1aac20, 0xE3540000 }, /* cmp r4, #0 (periodic only for ev >= 0) */
        { 0x1aac28, 0xE8890C00 }, /* stm r9, {sl, fp}        stamp = clock */
        { 0x1aac40, 0xE248009C }, /* sub r0, r8, #156        block = entry + 4 */
        { 0x1aac4c, 0xEB000AC0 }, /* bl Statement_block::run_aux */
        { 0x1aac90, 0xE28660B0 }, /* add r6, r6, #176 */
        { 0x32ae08, 0xEBF9FF4B }, /* Game::tick: bl Simple_trigger_list::tick */
        { 0x32ae00, 0xE28A00C8 }, /* add r0, sl, #200 (game+0x140c8) */
    };
    unsigned bad = 0;
    for (unsigned k = 0; k < sizeof(chk) / sizeof(chk[0]) && !bad; k++)
        if (t[chk[k].off / 4] != chk[k].word)
            bad = k + 1;
    /* the profile needs the same code and hooks, not the spreading */
    sp_init(hooks_ok, !bad);
    if (port_flag("nostrigspread")) {
        sceClibPrintf("[strig] spreading off (nostrigspread)\n");
        return;
    }
    if (bad) {
        bad--;
        sceClibPrintf("[strig] spreading off: %06X is %08X, expected %08X\n", chk[bad].off, t[chk[bad].off / 4],
                      chk[bad].word);
        return;
    }
    if (!hooks_ok) {
        sceClibPrintf("[strig] spreading off: Simple_trigger_list::tick / run_aux not hooked\n");
        return;
    }
    static const uint32_t lx[2] = { 0xE92D47F0, 0xE24DD0B8 }; /* Simple_trigger_list::load_state 0x314118 */
    lst_orig = (void *)make_trampoline(so_mod.text_base + 0x314118, (uintptr_t)&lst_hook, lx);
    if (!lst_orig) {
        sceClibPrintf("[strig] spreading off: Simple_trigger_list::load_state not hooked\n");
        return;
    }
    ss_ret_gtick = so_mod.text_base + 0x32ae0c;
    ss_ret_runaux = so_mod.text_base + 0x1aac50;
    ss_on = 1;
    sceClibPrintf("[strig] simple trigger spreading on: %u ms per frame, then due triggers wait (nostrigspread)\n",
                  SS_BUDGET_US / 1000);
}
