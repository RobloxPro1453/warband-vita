/*
 * nativescr.c - the hottest Native module scripts run as C, with the bytecode's exact results.
 *
 * Hand-written (below): party_calculate_and_set_nearby_friend_enemy_follower_strengths, process_alarms,
 * lord_get_home_center, troop_get_family_relation_to_troop, get_kingdom_lady_social_determinants.
 * Generated (by extras/scripts/nscr_gen.py into nativescr_gen.h, op by op from scripts.txt):
 * npc_decision_checklist_evaluate_enemy_center_for_attack, calculate_center_assailability_score,
 * find_total_prosperity_score, party_calculate_strength, party_count_fit_for_battle, party_get_ideal_size,
 * npc_decision_checklist_party_ai, find_center_to_defend, npc_decision_checklist_troop_follow_or_not,
 * troop_get_relation_with_troop, troop_get_player_relation, diplomacy_faction_get_diplomatic_status_with_faction,
 * npc_decision_checklist_peace_or_war. Device profile with the hand-written ones only: #38 recalculate_ais 423 ms (party_ai 32 %,
 * evaluate_enemy_center 28 %), #29 245 ms (party_ai 58 %), #25 723 ms (peace_or_war 99 %).
 * Also generated (device profile on the map with time running): search_troop_prisoner_of_party (3.7 ms a
 * call as bytecode, a burst of 115 calls from game_event_detect_party -> update_troop_location_notes),
 * get_information_about_troops_position with its callees get_closest_center and get_troop_attached_party,
 * calculate_castle_prosperities_by_using_its_villages (15 ms an hour), count_parties_of_faction_and_party_type,
 * faction_recalculate_strength with faction_get_number_of_armies and party_count_fit_regulars, and
 * game_get_skill_modifier_for_troop, which the engine calls itself (Game::troop_get_skill_level 0x70840,
 * not call_script; result in the trigger result basic_game + 0x770): perfgame2.c passes that call
 * (return address nscr_ret_game) to nscr_pre too. New native ops: party_count_companions_of_type /
 * party_count_prisoners_of_type, party_get_attached_to, set_trigger_result. process_alarms made
 * faster (see there). Not done: update_troop_location_notes (add_troop_note_from_sreg on its usual path:
 * not undoable, the write log would stop every run; its cost is in its callees, now native),
 * game_event_detect_party (engine-called, its cost is update_troop_location_notes), game_event_simulate_battle
 * (inflict_casualties_to_party_group, party_collect_attachments_to_party and other party-changing ops on
 * every run: not undoable, not reproducible from here).
 *
 * Hook: perfgame2.c's run_aux hook (Statement_block::run_aux 0x1ad754). run_aux has one call_script
 * call (bl 0x1ae1b8, return 0x1ae1bc): run_aux(script + 152, ctx, depth + 1, &nparams, params), script =
 * script_manager[0] + id * 308. For such a call into one of the scripts below, nscr_pre runs the C
 * version instead and returns its result (run_aux's: 1 = done, 0 = failed at top level).
 *
 * Engine facts used (engine disassembly, Operation::run 0x1555e0, jump table 0x155838 = opcode - 30):
 *  - params: hi < 0 raw; tag (hi >> 24) & 127: 0 raw, 1 register (basic_game + 0x818, int64),
 *    2 global (vector basic_game + 0x80c/0x810, read as int32, written sign-extended after
 *    Custom_data::ensure_size), 17 local (int64), else the low 56 bits.
 *  - conditions: result ^ neg; false -> run_op returns 0 (a failed op jumps to its try's next branch /
 *    the loop's next round / ends the script with 0 at top level). this_or_next: false passes, true sets
 *    the chain byte (0x3d9e38 + 1) and the next op without the flag is skipped. Ops that are not
 *    conditions always pass.
 *  - parties: id < game+0x140a8, table game+2000 {key, pool index} x 10007 (id % 10007, then +79 up to
 *    1000 probes), pool chunks game+0x1409c (16 x 23824 B), count game+0x1408c; party +4 active (1),
 *    +8 id, +304/308/312 position, +496 faction, slots int64 vector +21376/21380 (0 past the end),
 *    stacks +568 (32 B: +0 size, +4 troop, +8 flags bit 0 prisoner, +16 wounded), stack count +580.
 *    party_get_slot, _slot_eq, _set_slot, store_faction_of_party, store_distance_*, party_stack_* first
 *    validate the id (0x196858: known, pool index >= 0, active; else an error message); party_stack_*:
 *    0 <= index < count (int64). party_is_active only tests.
 *  - troops game+0x140d4 x 4040 B (count +0x140d8): +584 flags (troop_get_type = & 15, hero 0x10), +612
 *    faction, +712 level, slots +4024/4028. factions game+0x14120 x 3228 B (count +0x14124): +300 float
 *    relations, slots +840/844. Slot index must be < 2^20.
 *  - store_relation: v = rel * 100.0f, i = (int)floorf(v), +1 when v - floor > 0.5 (or unordered).
 *    store_distance_to_party_from_party: d = sqrtf((dx*dx + dy*dy) + dz*dz) (sqrtf_vfp), rounded the
 *    same way. store_current_hours = int32 game+0x14380. val_add/sub/mul int64; val_min/max/clamp int32
 *    (clamp: < lo -> lo, >= hi -> hi - 1); val_div/store_div int64, divisor 0 an error; store_mod an
 *    error for divisor <= 0.
 *  - try_for_range: var = lower; runs while the counter < (int32)upper (re-read each round); the var is
 *    set from the counter. try_for_range_backwards: from (int32)upper - 1 while >= (int32)lower.
 *    try_for_parties: pool order, active entries; var = id; next = the pool entry after the current id's
 *    entry; ends at an id >= game+0x140a8. run_aux does not clear the locals (stack garbage).
 *  - store_random_in_range (0x18141c): hi - lo < 2 -> lo, no random number; else vc_rand_seed =
 *    seed * 214013 + 2531011, lo + ((seed >> 16) & 0x7fff) % (hi - lo). The C versions let the engine run
 *    these ops (same calls, same order, same arguments).
 * Any op whose operands are unusual (unknown party, troop or faction id, slot >= 2^20, ...) and every
 * rarely run op is executed by the engine itself: Statement_block::run_op (0x1ae708) on that op of the
 * script with the C version's locals (X() below). That is the interpreter's own code for the op,
 * error messages included. call_script from these scripts: the C version when the target is native,
 * else run_aux like the engine's call_script (depth > 255 fails).
 *
 * Generated scripts always run with the write log on (see "write log"): a run that meets something it
 * cannot finish exactly (engine error path after a write, a local read before assignment, a message,
 * a bytecode script call) is undone (slots, globals, registers, string and position registers, the
 * random seed) and the bytecode runs the call. Their debug paths ($cheat_mode != 0) stay bytecode.
 *
 * Module check: at the first call (and when the script table changes) each script is found by name and
 * its in-memory ops (opcode, param count, params) hashed (FNV-1a); a different hash (a mod) leaves it
 * bytecode. Switches (ux0:data/warband/): nonativescr (all off), nonativescr_<key> (one off),
 * nativescr_verify (verify mode). Keys: see the nat[] table and NSCR_GEN_ROWS (prison, closest,
 * attached, trooppos, castprosp, countfp, fitreg, armies, facstr, skillmod).
 *
 * Verify mode: every intercepted call runs the C version first with its writes logged, records what it
 * changed and returned, undoes it, runs the bytecode and compares: "[nscr] MISMATCH <script> <what> c=<v>
 * bc=<v>" (result, registers, globals, position registers, random seed, string registers, written
 * cells, the trigger result). The bytecode's result stays. A C run that stops (see above) is undone and only the bytecode
 * runs ("unverifiable" count). Lines: per minute "[nscr] <script>: N calls, C x ms vs bytecode y ms".
 */
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "nativescr.h"

#ifdef NSCR_HOST
#include "nscr_host.h"
#else
#include <stdlib.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/io/fcntl.h>
#include <so_util/so_util.h>
#include "bootcuts.h"
extern so_module so_mod;
float sqrtf_vfp(float x); /* perfgame2.c: the engine's sqrtf */
#define LOG sceClibPrintf
#define SNPRINTF sceClibSnprintf
#define NOW() sceKernelGetProcessTimeLow()
#define EP(v) ((uint8_t *)(uintptr_t)(uint32_t)(v))
#define SQRTF sqrtf_vfp
#endif

#pragma GCC optimize("no-fast-math", "fp-contract=off")

/* ---- engine layout ---------------------------------------------------------------------------- */
#define G_PTAB 2000
#define G_PCOUNT 0x1408c
#define G_PCHUNK 0x1409c
#define G_PIDN 0x140a8
#define G_TROOPS 0x140d4
#define G_NTROOPS 0x140d8
#define G_FACS 0x14120
#define G_NFACS 0x14124
#define G_HOURS 0x14380
#define P_SZ 23824
#define P_ACTIVE 4
#define P_ID 8
#define P_POS 304
#define P_FAC 496
#define P_SLOTS 21376
#define P_STK 568
#define P_NSTK 580
#define STK_SZ 32
#define T_SZ 4040
#define T_FLAGS 584
#define T_FAC 612
#define T_LEVEL 712
#define T_SLOTS 4024
#define F_SZ 3228
#define F_REL 300
#define F_SLOTS 840
#define B_GLOB 0x80c
#define B_REGS 0x818
#define B_SREG 0x2c18
#define B_TRES 0x770 /* trigger result, int64 (set_trigger_result 0x1800c8: str [basic_game + 1904]) */
#define P_ATT 612    /* party_get_attached_to: int32 (0x173b60), -1 none */
#define SREG_SZ 144
#define SCR_SZ 308
#define SCR_BLK 152
#define OP_SZ 152

uintptr_t nscr_ret_call, nscr_ret_game;
static uint8_t *a_cur_game, *a_basic, *a_smgr, *a_flags;
typedef int (*run_op_t)(void *blk, int64_t *locals, const int *k, const int *ctx);
typedef int (*run_aux_t)(void *blk, int ctx, int depth, const int *np, const int64_t *p, int unused);
typedef void (*ensure_t)(void *vec, const int *n);
typedef const char *(*charp_t)(const void *s);
typedef void *(*sassign_t)(void *s, const char *t);
static run_op_t f_run_op;
static run_aux_t f_run_aux;
static ensure_t f_ensure;
static charp_t f_charp;
static sassign_t f_sassign;

static inline int32_t ld32(const uint8_t *p) {
    int32_t v;
    memcpy(&v, p, 4);
    return v;
}
static inline int64_t ld64(const uint8_t *p) {
    int64_t v;
    memcpy(&v, p, 8);
    return v;
}
static inline void st64(uint8_t *p, int64_t v) {
    memcpy(p, &v, 8);
}
static inline uint8_t *ldp(const uint8_t *p) {
    return EP((uint32_t)ld32(p));
}
static inline uint8_t *game(void) {
    return ldp(a_cur_game);
}

/* vector of int64 (begin, end): value or 0 past the end */
static inline int64_t vec_get(const uint8_t *vec, uint32_t i) {
    uint8_t *b = ldp(vec), *e = ldp(vec + 4);
    return i < (uint32_t)((e - b) >> 3) ? ld64(b + 8 * i) : 0;
}

/* ---- parties ---- */
static int plookup(const uint8_t *g, uint32_t id) { /* pool index, -1 unknown */
    const uint8_t *t = g + G_PTAB;
    uint32_t h = id % 10007u;
    if ((uint32_t)ld32(t + 8 * h) != id)
        for (int n = 1;; n++) {
            h = (h + 79) % 10007u;
            if ((uint32_t)ld32(t + 8 * h) == id) {
                if (n >= 1000)
                    return -1;
                break;
            }
            if (n >= 1000)
                return -1;
        }
    return ld32(t + 8 * h + 4);
}
static inline uint8_t *pat(const uint8_t *g, int idx) {
    return ldp(ldp(g + G_PCHUNK) + 4 * (idx >> 4)) + (idx & 15) * P_SZ;
}
/* the validation of party_get_slot & co: NULL where the engine posts an error */
static uint8_t *pvalid(const uint8_t *g, uint32_t id) {
    if (id >= (uint32_t)ld32(g + G_PIDN))
        return NULL;
    int idx = plookup(g, id);
    if (idx < 0)
        return NULL;
    uint8_t *p = pat(g, idx);
    return ld32(p + P_ACTIVE) == 1 ? p : NULL;
}
static inline int64_t pslot(const uint8_t *p, uint32_t s) {
    return vec_get(p + P_SLOTS, s);
}
static int32_t pfirst_from(const uint8_t *g, int idx) { /* next active id from pool index idx, or the sentinel */
    for (; idx < ld32(g + G_PCOUNT); idx++) {
        uint8_t *p = pat(g, idx);
        if (ld32(p + P_ACTIVE) == 1)
            return ld32(p + P_ID);
    }
    return ld32(g + G_PIDN);
}
static int32_t pnext(const uint8_t *g, int32_t cur) { /* do_end_try for try_for_parties */
    return pfirst_from(g, plookup(g, (uint32_t)cur) + 1);
}
/* troops / factions: NULL for an index the engine rejects with an error */
static inline uint8_t *tat(const uint8_t *g, int64_t t) {
    int32_t i = (int32_t)t;
    return i >= 0 && i < ld32(g + G_NTROOPS) ? ldp(g + G_TROOPS) + i * T_SZ : NULL;
}
static inline uint8_t *fat(const uint8_t *g, int64_t f) {
    int32_t i = (int32_t)f;
    return i >= 0 && i < ld32(g + G_NFACS) ? ldp(g + G_FACS) + i * F_SZ : NULL;
}
static inline int slot_ok(int64_t s) {
    return ((uint64_t)s >> 20) == 0;
}

/* registers, globals */
static inline int64_t REG(int n) {
    return ld64(a_basic + B_REGS + 8 * n);
}
static int64_t GLOB(int32_t n) {
    if (n < 0)
        return 0;
    uint8_t *b = ldp(a_basic + B_GLOB), *e = ldp(a_basic + B_GLOB + 4);
    return (uint32_t)n < (uint32_t)((e - b) >> 3) ? (int64_t)ld32(b + 8 * n) : 0;
}

/* ---- write log (verify mode; normal mode: every call of a generated script) ----------------------
 * Every write of a C run is logged with the old value: party / faction slots, globals, registers, the
 * party word +768, string registers (text copied), position registers (64 bytes copied), the engine's
 * random seed. The log is a stack: each running C script (frame) logs its own first write of a register /
 * string register / position register, so a frame's writes can be undone alone (back to its entry).
 * While the log is on, something the C run cannot finish exactly is handled so:
 *  - a frame that wrote nothing yet: it "bails", the bytecode runs that call instead;
 *  - normal mode, generated frame (engine error path, a local read before it was assigned): the frame's
 *    writes are undone and its call runs as bytecode inside the transaction: what that bytecode (with
 *    all its callees) can change is known (write sets from nscr_gen.py) and logged first;
 *  - otherwise (verify mode, messages, quest notes, a bytecode script without a write set, a full log):
 *    the whole C run stops, everything is undone and the engine's bytecode runs the top-level call. */
enum { K_P = 1, K_G, K_R, K_F, K_W, K_S, K_POS, K_SEED, K_T };
typedef struct {
    uint8_t kind;
    int32_t a, b;
    int64_t v;
} cell_t;
#define UNDO_MAX 8192
#define SPOOL 32768
#define NPOSR 128
#define POS_SZ 64
#define PPOOL 256
#define B_POSR 0xc18
#define NL 128 /* locals (npc_decision_checklist_party_ai uses 126) */
enum { W_NONE, W_LOG_FULL, W_STR_COPY, W_NOT_UNDOABLE, W_BYTECODE, W_ERROR, W_UNINIT, W_NWHY };
static const char *const why_txt[W_NWHY] = { "-", "write log full", "string copy full", "message / quest note",
                                             "bytecode script call", "engine error path", "local read before set" };

/* ---- running context --------------------------------------------------------------------------- */
typedef struct {
    uint8_t *blk; /* this script's Statement_block (for run_op) */
    int ctx;      /* run_aux's int argument (Operation::run's context) */
    int depth;    /* this script's run_aux depth */
    uint8_t *g;
    int hand;     /* hand-written script: can_bail below; generated: nothing written since entry */
    int can_bail; /* nothing done yet that the bytecode would not redo: on an engine error path, run the bytecode */
    int bail;     /* 1: bail (nothing written); 2: undo this frame, its call runs as bytecode */
    int why;
    uint32_t w0;  /* wseq at entry */
    int u0, sp0, pp0; /* log, string copies, position copies at entry */
    uint32_t lr[4], ls[4], lp[4]; /* registers, string / position registers logged by this frame */
    int lseed;
    int64_t L[NL];
} NC;

static cell_t *undo;
static int undo_n;
static int lg; /* writes are logged */
static int v_abort, v_abort_op, v_why;
static uint32_t wseq; /* counts writes: a frame that wrote nothing since its entry may still bail */
static NC *cur;       /* the frame that logs */
static char *spool;   /* string copies (K_S: v = offset) */
static int spool_n;
static uint8_t *ppool; /* position copies (K_POS: v = index) */
static int ppool_n;
static uint8_t *a_seed; /* vc_rand_seed */

static inline int bit_get(const uint32_t *m, int i) {
    return (m[i >> 5] >> (i & 31)) & 1;
}
static inline void bit_set(uint32_t *m, int i) {
    m[i >> 5] |= 1u << (i & 31);
}
static void stop(int k, int why) {
    if (!v_abort) {
        v_abort_op = k;
        v_why = why;
    }
    v_abort = 1;
}
static void lg_begin(void) {
    undo_n = 0;
    spool_n = 0;
    ppool_n = 0;
    v_abort = 0;
    v_abort_op = -1;
    v_why = W_NONE;
    lg = 1;
}
static int push(int kind, int32_t a, int32_t b, int64_t old) {
    if (undo_n >= UNDO_MAX) {
        stop(-1, W_LOG_FULL);
        return 0;
    }
    undo[undo_n++] = (cell_t){ (uint8_t)kind, a, b, old };
    return 1;
}
/* 0: the write must not happen (the log is full or the run already stops; all is undone) */
static int log_w(int kind, int32_t a, int32_t b, int64_t old) {
    wseq++;
    if (!lg)
        return 1;
    if (v_abort)
        return 0;
    if (kind == K_R && cur) {
        if (bit_get(cur->lr, a & 127))
            return 1;
        bit_set(cur->lr, a & 127);
    }
    return push(kind, a, b, old);
}
static void pset_raw(uint8_t *p, uint32_t s, int64_t v) {
    int n = (int)s + 1;
    f_ensure(p + P_SLOTS, &n);
    st64(ldp(p + P_SLOTS) + 8 * s, v);
}
static void fset_raw(uint8_t *f, uint32_t s, int64_t v) {
    int n = (int)s + 1;
    f_ensure(f + F_SLOTS, &n);
    st64(ldp(f + F_SLOTS) + 8 * s, v);
}
static void REG_SET(int n, int64_t v) {
    if (!log_w(K_R, n, 0, REG(n)))
        return;
    st64(a_basic + B_REGS + 8 * n, v);
}
static void GLOB_SET(int32_t n, int64_t v) { /* set_param for a global (n >= 0) */
    if (!log_w(K_G, n, 0, GLOB(n)))
        return;
    int k = n + 1;
    f_ensure(a_basic + B_GLOB, &k);
    st64(ldp(a_basic + B_GLOB) + 8 * n, (int64_t)(int32_t)v);
}
/* set_trigger_result (game_get_skill_modifier_for_troop, called by Game::troop_get_skill_level) */
static void TRES_SET(int64_t v) {
    if (!log_w(K_T, 0, 0, ld64(a_basic + B_TRES)))
        return;
    st64(a_basic + B_TRES, v);
}
static uint8_t *sreg_at(int i) {
    return a_basic + B_SREG + i * SREG_SZ;
}
/* copies before a frame's first write (log on) */
static void log_sreg(int k, int i) {
    if (!lg || v_abort || (cur && bit_get(cur->ls, i)))
        return;
    const char *s = f_charp(sreg_at(i));
    int n = s ? (int)strlen(s) : 0;
    if (spool_n + n + 1 > SPOOL) {
        stop(k, W_STR_COPY);
        return;
    }
    if (n)
        memcpy(spool + spool_n, s, n);
    spool[spool_n + n] = 0;
    if (!push(K_S, i, 0, spool_n))
        return;
    spool_n += n + 1;
    if (cur)
        bit_set(cur->ls, i);
}
static void log_pos(int k, int i) {
    if (!lg || v_abort || (cur && bit_get(cur->lp, i)))
        return;
    if (ppool_n >= PPOOL) {
        stop(k, W_LOG_FULL);
        return;
    }
    memcpy(ppool + ppool_n * POS_SZ, a_basic + B_POSR + i * POS_SZ, POS_SZ);
    if (!push(K_POS, i, 0, ppool_n))
        return;
    ppool_n++;
    if (cur)
        bit_set(cur->lp, i);
}
static void log_seed(void) {
    if (!lg || v_abort || (cur && cur->lseed))
        return;
    uint32_t s;
    memcpy(&s, a_seed, 4);
    if (push(K_SEED, 0, 0, s) && cur)
        cur->lseed = 1;
}
/* undo the log back to entry u (string / position copies back to sp / pp) */
static void undo_to(int u, int sp, int pp) {
    uint8_t *g = game();
    for (int i = undo_n - 1; i >= u; i--) {
        cell_t *e = &undo[i];
        switch (e->kind) {
        case K_P: {
            uint8_t *p = pvalid(g, (uint32_t)e->a);
            if (p)
                pset_raw(p, (uint32_t)e->b, e->v);
            break;
        }
        case K_F: {
            uint8_t *f = fat(g, e->a);
            if (f)
                fset_raw(f, (uint32_t)e->b, e->v);
            break;
        }
        case K_W: {
            uint8_t *p = pvalid(g, (uint32_t)e->a);
            int32_t w = (int32_t)e->v;
            if (p)
                memcpy(p + e->b, &w, 4);
            break;
        }
        case K_G: {
            int k = e->a + 1;
            f_ensure(a_basic + B_GLOB, &k);
            st64(ldp(a_basic + B_GLOB) + 8 * e->a, e->v);
            break;
        }
        case K_R:
            st64(a_basic + B_REGS + 8 * e->a, e->v);
            break;
        case K_S:
            if (strcmp(f_charp(sreg_at(e->a)), spool + e->v))
                f_sassign(sreg_at(e->a), spool + e->v);
            break;
        case K_POS:
            memcpy(a_basic + B_POSR + e->a * POS_SZ, ppool + e->v * POS_SZ, POS_SZ);
            break;
        case K_SEED: {
            uint32_t s = (uint32_t)e->v;
            memcpy(a_seed, &s, 4);
            break;
        }
        case K_T:
            st64(a_basic + B_TRES, e->v);
            break;
        }
    }
    undo_n = u;
    spool_n = sp;
    ppool_n = pp;
}
static void undo_all(void) {
    undo_to(0, 0, 0);
}

static inline const uint8_t *opat(const NC *c, int k) {
    return ldp(c->blk) + k * OP_SZ;
}
static inline int can_bail(const NC *c) {
    return c->hand ? c->can_bail : wseq == c->w0;
}
/* engine param evaluation (Operation::evaluate_param / call_script) */
static int64_t evalp(const NC *c, int64_t v) {
    int32_t hi = (int32_t)(v >> 32);
    uint32_t lo = (uint32_t)v;
    if (hi < 0)
        return v;
    int t = (hi >> 24) & 127;
    if (t == 0)
        return v;
    if (t == 1)
        return REG((int)(lo & 127));
    if (t == 17)
        return c->L[lo & (NL - 1)];
    if (t == 2)
        return GLOB((int32_t)lo);
    return v & 0x00ffffffffffffffLL;
}
/* before the engine runs op k: count it as a write, log / copy what it can change */
static void x_pre(NC *c, int k) {
    const uint8_t *op = opat(c, k);
    int b = ld32(op) & 0x0fffffff;
    if (ld32(op + 8) < 1)
        return;
    int64_t r0 = ld64(op + 16);
    if ((b >= 2318 && b <= 2345) || b == 2135 || b == 2136 || b == 1625 || b == 1639) {
        wseq++;
        if (b == 2135 || b == 2136) /* store_random, store_random_in_range */
            log_seed();
        else if (b == 1625) { /* party_get_position: position register */
            int64_t i = evalp(c, r0);
            if (i >= 0 && i < NPOSR)
                log_pos(k, (int)i);
        } else if (b == 1639) { /* party word +768 */
            int64_t id = evalp(c, r0);
            uint8_t *p = pvalid(c->g, (uint32_t)id);
            if (p)
                log_w(K_W, (int32_t)id, 768, ld32(p + 768));
        } else { /* str_*: param 0 is the string register */
            int64_t i = evalp(c, r0);
            if (i >= 0 && i < 128)
                log_sreg(k, (int)i);
        }
    }
    /* param 0 a register or global: the op may write it */
    int32_t hi = (int32_t)(r0 >> 32);
    if (hi >= 0) {
        int t = (hi >> 24) & 127;
        uint32_t lo = (uint32_t)r0;
        if (t == 1 && lo < 128)
            log_w(K_R, (int32_t)lo, 0, REG((int)lo));
        else if (t == 2 && (int32_t)lo >= 0)
            log_w(K_G, (int32_t)lo, 0, GLOB((int32_t)lo));
    }
}
static int cannot(NC *c, int k, int why);
/* the engine runs op k of this script with our locals */
static int X(NC *c, int k) {
    if (v_abort || c->bail) /* bail: the bytecode reruns the script, no engine op needed */
        return 0;
    x_pre(c, k);
    if (v_abort)
        return 0;
    if (c->hand || !lg)
        return f_run_op(c->blk, c->L, &k, &c->ctx);
    /* generated frame: an op the engine runs may take its error path (e.g. an unknown party: 0x196858 sets
     * the error byte 0x3d9e3a and leaves the destination unset, the bytecode would go on with stack
     * garbage there). Seen as the byte going 0 -> 1: the frame cannot finish exactly. */
    uint8_t e0 = a_flags[2];
    int r = f_run_op(c->blk, c->L, &k, &c->ctx);
    if (!e0 && a_flags[2]) {
        cannot(c, k, W_ERROR);
        return 0;
    }
    return r;
}
/* op k has effects the log cannot undo (messages, quest notes): with the log on, stop before it */
static int XI(NC *c, int k) {
    if (v_abort || c->bail)
        return 0;
    if (lg) {
        stop(k, W_NOT_UNDOABLE);
        return 0;
    }
    wseq++;
    return X(c, k);
}
/* truth of a condition op run by the engine (neg applied by the engine; this_or_next: the chain byte) */
static int xcond(NC *c, int k) {
    int r = X(c, k);
    if (ld32(opat(c, k)) & 0x40000000) {
        r = a_flags[1];
        a_flags[1] = 0;
    }
    return r;
}
static int verify;
/* the C run cannot go on exactly at op k (why) */
static int cannot(NC *c, int k, int why) {
    if (can_bail(c))
        c->bail = 1;
    else if (lg && !verify && !c->hand)
        c->bail = 2;
    else {
        stop(k, why);
        return 0;
    }
    c->why = why;
    return 0;
}
/* an op the engine would reject with an error (unknown id, slot >= 2^20, divisor 0, ...). The engine posts
 * an error and, depending on the op, writes 0 or leaves the destination unset (later reads would see what
 * the stack held before). Without the log (hand-written process_alarms in normal mode) the engine runs the op. */
static int FB(NC *c, int k) {
    if (!lg && !can_bail(c))
        return X(c, k);
    return cannot(c, k, W_ERROR);
}
/* FB for a condition of a generated script: the value before neg (the generated code applies neg) */
static int FBC(NC *c, int k) {
    if (lg || can_bail(c))
        return FB(c, k);
    int r = xcond(c, k);
    return ld32(opat(c, k)) < 0 ? !r : r;
}
/* generated scripts: a local that may be read before any assignment (the engine reads stack garbage) */
#define UNINIT(c, k) cannot(c, k, W_UNINIT)
#define CK                          \
    do {                            \
        if (c->bail | v_abort)      \
            return -1;              \
    } while (0)

/* ---- native ops (fallback: the engine runs the op) ---------------------------------------------- */
/* party_set_slot k: id, slot, value */
static void c_pset(NC *c, int k, int64_t id, int64_t s, int64_t v) {
    uint8_t *p = pvalid(c->g, (uint32_t)id);
    if (!p || !slot_ok(s)) {
        FB(c, k);
        return;
    }
    if (!log_w(K_P, (int32_t)id, (int32_t)s, lg ? pslot(p, (uint32_t)s) : 0))
        return;
    pset_raw(p, (uint32_t)s, v);
}
static void c_pget(NC *c, int k, int d, int64_t id, int64_t s) {
    uint8_t *p = pvalid(c->g, (uint32_t)id);
    if (!p || !slot_ok(s))
        FB(c, k);
    else
        c->L[d] = pslot(p, (uint32_t)s);
}
static int c_pslot_eq(NC *c, int k, int64_t id, int64_t s, int64_t v) {
    uint8_t *p = pvalid(c->g, (uint32_t)id);
    if (!p || !slot_ok(s))
        return FB(c, k);
    return pslot(p, (uint32_t)s) == v;
}
static void c_pfac(NC *c, int k, int d, int64_t id) {
    uint8_t *p = pvalid(c->g, (uint32_t)id);
    if (!p)
        FB(c, k);
    else
        c->L[d] = ld32(p + P_FAC);
}
static int pactive(const uint8_t *g, int64_t idv) {
    uint32_t id = (uint32_t)idv;
    if (id >= (uint32_t)ld32(g + G_PIDN))
        return 0;
    int idx = plookup(g, id);
    return idx >= 0 && ld32(pat(g, idx) + P_ACTIVE) == 1;
}
static int32_t round_half(float v) { /* (int)floorf(v), +1 when the rest is > 0.5 or unordered */
    float f = floorf(v);
    int32_t i = (int32_t)f;
    float r = v - f;
    if (!(r <= 0.5f))
        i++;
    return i;
}
static int32_t pdist(const uint8_t *a, const uint8_t *b) {
    float ax, ay, az, bx, by, bz;
    memcpy(&ax, a + P_POS, 4);
    memcpy(&ay, a + P_POS + 4, 4);
    memcpy(&az, a + P_POS + 8, 4);
    memcpy(&bx, b + P_POS, 4);
    memcpy(&by, b + P_POS + 4, 4);
    memcpy(&bz, b + P_POS + 8, 4);
    float dx = ax - bx, dy = ay - by, dz = az - bz;
    float s = dx * dx + dy * dy;
    s = s + dz * dz;
    return round_half(SQRTF(s));
}
/* store_distance_to_party_from_party k: d = distance(a, b) */
static void c_dist(NC *c, int k, int d, int64_t a, int64_t b) {
    uint8_t *pa = pvalid(c->g, (uint32_t)a), *pb = pa ? pvalid(c->g, (uint32_t)b) : NULL;
    if (!pb)
        FB(c, k);
    else
        c->L[d] = pdist(pa, pb);
}
/* store_relation k: d = relation of faction a to faction b */
static void c_rel(NC *c, int k, int d, int64_t a, int64_t b) {
    uint8_t *fa = fat(c->g, a);
    int32_t bi = (int32_t)b;
    if (!fa || bi < 0 || bi >= ld32(c->g + G_NFACS)) {
        FB(c, k);
        return;
    }
    float r;
    memcpy(&r, fa + F_REL + 4 * bi, 4);
    c->L[d] = round_half(r * 100.0f);
}
static void c_tget(NC *c, int k, int d, int64_t t, int64_t s) {
    uint8_t *tr = tat(c->g, t);
    if (!tr || !slot_ok(s))
        FB(c, k);
    else
        c->L[d] = vec_get(tr + T_SLOTS, (uint32_t)s);
}
static int c_tslot_eq(NC *c, int k, int64_t t, int64_t s, int64_t v) {
    uint8_t *tr = tat(c->g, t);
    if (!tr || !slot_ok(s))
        return FB(c, k);
    return vec_get(tr + T_SLOTS, (uint32_t)s) == v;
}
static int c_tslot_ge(NC *c, int k, int64_t t, int64_t s, int64_t v) {
    uint8_t *tr = tat(c->g, t);
    if (!tr || !slot_ok(s))
        return FB(c, k);
    return vec_get(tr + T_SLOTS, (uint32_t)s) >= v;
}
static void c_tfac(NC *c, int k, int d, int64_t t) {
    uint8_t *tr = tat(c->g, t);
    if (!tr)
        FB(c, k);
    else
        c->L[d] = ld32(tr + T_FAC);
}
static void c_ttype(NC *c, int k, int d, int64_t t) {
    uint8_t *tr = tat(c->g, t);
    if (!tr)
        FB(c, k);
    else
        c->L[d] = ld32(tr + T_FLAGS) & 15;
}
static void c_fget(NC *c, int k, int d, int64_t f, int64_t s) {
    uint8_t *fr = fat(c->g, f);
    if (!fr || !slot_ok(s))
        FB(c, k);
    else
        c->L[d] = vec_get(fr + F_SLOTS, (uint32_t)s);
}
static int c_fslot_eq(NC *c, int k, int64_t f, int64_t s, int64_t v) {
    uint8_t *fr = fat(c->g, f);
    if (!fr || !slot_ok(s))
        return FB(c, k);
    return vec_get(fr + F_SLOTS, (uint32_t)s) == v;
}
static inline int between(int64_t v, int64_t lo, int64_t hi) {
    return v >= lo && v < hi;
}

static int nscall(NC *c, int k);

/* ---- the scripts (op numbers = index in the script's op list, Native scripts.txt) ---------------- */

/* ---- pcsb: per-lord table for party_calculate_and_set_nearby_friend_enemy_follower_strengths inside
 * init_ai_calculation (#285, key initai). init_ai_calculation (ops 0-9) first runs every
 * party_calculate_strength (the only writer of party slot 56 there), then (ops 10-19) only pcs calls and
 * reads (troop slot 10, party active). pcs writes only slots 57/58/59 of its param party. So between the
 * first pcs call and the end of init, the per-lord values pcs reads do not change: occupation (troop slot
 * 2 == 2), the lord's party (troop slot 10, active), its faction, party slots 56/4/5 and position. n_initai
 * (the C version of init, generated g_initai) sets pcsb_active; the first pcs call builds the table, every
 * pcs call of this init loops over it in the same lord order with the same relation, distance (pdist,
 * same order of operands), rounding and int64 sums, and writes 59/57/58 through c_pset as before. A
 * table entry whose original path could take an engine error path (troop faction out of range), an
 * invalid param party or faction, the switch nonativescr_pcsb: the old per-call path. Test builds:
 * pcsbchk runs both paths for every pcs call inside init and compares L1/L2/L3. */
typedef struct {
    uint8_t ok;     /* occupation 2, party id >= 0, party active */
    uint8_t s4is11; /* party slot 4 == 11 */
    int64_t l8, l11, l12;
    int32_t l9;     /* troop faction */
    const uint8_t *pp;
} pcsb_e;
#define PCSB_N (342 - 194 + 1)
static pcsb_e pcsb_t[PCSB_N];
static int pcsb_off, pcsb_chk, pcsb_active, pcsb_built, pcsb_bad;
static uint32_t pcsb_calls, pcsb_runs, pcsb_mis, pcsb_old;

static void pcsb_build(const uint8_t *g) {
    pcsb_built = 1;
    pcsb_bad = 0;
    for (int32_t i = 194; i <= 342; i++) {
        pcsb_e *e = &pcsb_t[i - 194];
        int64_t l7 = i == 342 ? 0 : i;
        uint8_t *tr = tat(g, l7);
        e->ok = 0;
        if (!tr) {
            pcsb_bad = 1; /* c_tslot_eq would take the error path */
            return;
        }
        if (vec_get(tr + T_SLOTS, 2) != 2)
            continue;
        e->l8 = vec_get(tr + T_SLOTS, 10);
        if (!(e->l8 >= 0) || !pactive(g, e->l8))
            continue;
        e->l9 = ld32(tr + T_FAC);
        if (!fat(g, e->l9)) {
            pcsb_bad = 1; /* c_rel would take the error path */
            return;
        }
        const uint8_t *pp = pvalid(g, (uint32_t)e->l8);
        if (!pp) {
            pcsb_bad = 1;
            return;
        }
        e->pp = pp;
        e->l11 = pslot(pp, 56);
        e->s4is11 = pslot(pp, 4) == 11;
        e->l12 = pslot(pp, 5);
        e->ok = 1;
    }
}

/* the loop of n_pcs over the table: 1 = L[1..3] computed, 0 = use the per-call path */
static int pcsb_loop(NC *c, int64_t L0, int64_t *o) {
    const uint8_t *g = c->g;
    const uint8_t *pb = pvalid(g, (uint32_t)L0);
    if (!pb)
        return 0; /* c_pfac's error path */
    int64_t L4 = ld32(pb + P_FAC);
    int32_t bi = (int32_t)L4;
    if (bi < 0 || bi >= ld32(g + G_NFACS))
        return 0; /* c_rel's error path once a lord reaches it */
    if (!pcsb_built)
        pcsb_build(g);
    if (pcsb_bad)
        return 0;
    int64_t L1 = 0, L2 = 0, L3 = 0;
    for (int j = 0; j < PCSB_N; j++) {
        const pcsb_e *e = &pcsb_t[j];
        if (!e->ok)
            continue;
        int64_t L9 = e->l9;
        float r;
        memcpy(&r, fat(g, L9) + F_REL + 4 * bi, 4);
        int64_t L10 = round_half(r * 100.0f);
        if (!(L10 != 0 || L9 == L4))
            continue;
        if (!(L0 != e->l8))
            continue;
        int64_t L11 = e->l11;
        int done = 0;
        if (!between(L0, 21, 201) && e->s4is11) {
            if (e->l12 == L0) {
                L1 += L11;
                done = 1;
            }
        }
        if (!done) {
            int64_t L13 = pdist(e->pp, pb), L14;
            if (L13 < 20) {
                if (L13 < 5)
                    L14 = L11;
                else if (L13 < 10)
                    L14 = L11 / 2;
                else if (L13 < 15)
                    L14 = L11 / 4;
                else
                    L14 = L11 / 8;
                if (L9 == L4 || L10 > 0)
                    L2 += L14;
                else if (L10 < 0)
                    L3 += L14;
            }
        }
    }
    o[0] = L1;
    o[1] = L2;
    o[2] = L3;
    o[3] = L4;
    return 1;
}

/* party_calculate_and_set_nearby_friend_enemy_follower_strengths (Native #284): party slots 57/58/59 of
 * param 1 = strength of the lords' parties of its faction / its enemies within 20 (scaled by distance),
 * 59 = lords accompanying it (not centers). */
static int n_pcs(NC *c, int np, const int64_t *p) {
    (void)np;
    int64_t *L = c->L;
    int64_t bo[4];
    int bok = 0;
    if (pcsb_active && !pcsb_off) { /* pcsb: inside init_ai_calculation */
        pcsb_calls++;
        bok = pcsb_loop(c, p[0], bo);
        if (bok && !pcsb_chk) {
            L[0] = p[0];
            L[1] = bo[0];
            L[2] = bo[1];
            L[3] = bo[2];
            L[4] = bo[3];
            c_pset(c, 54, L[0], 59, L[1]);
            c_pset(c, 55, L[0], 57, L[2]);
            c_pset(c, 56, L[0], 58, L[3]);
            return 1;
        }
        if (!bok)
            pcsb_old++;
    }
    L[0] = p[0];
    L[1] = L[2] = L[3] = 0;
    c_pfac(c, 4, 4, L[0]);
    L[5] = 342 + 1;
    L[6] = 194;
    for (int32_t i = 194; i < (int32_t)L[5]; i++) { /* 6: try_for_range L6, trp_npc1, L5 */
        L[6] = i;
        L[7] = i == 342 ? 0 : i; /* 7-12: knight_1_1_wife stands for the player */
        if (!c_tslot_eq(c, 13, L[7], 2, 2))
            continue;
        c_tget(c, 14, 8, L[7], 10);
        if (!(L[8] >= 0))
            continue;
        if (!pactive(c->g, L[8]))
            continue;
        c_tfac(c, 17, 9, L[7]);
        c_rel(c, 18, 10, L[9], L[4]);
        if (!(L[10] != 0 || L[9] == L[4])) /* 19 neg|or|eq L10, 0; 20 eq L9, L4 */
            continue;
        if (!(L[0] != L[8]))
            continue;
        c_pget(c, 22, 11, L[8], 56);
        /* 23 try */
        int done = 0;
        if (!between(L[0], 21, 201) && c_pslot_eq(c, 25, L[8], 4, 11)) {
            c_pget(c, 26, 12, L[8], 5);
            if (L[12] == L[0]) {
                L[1] += L[11];
                done = 1;
            }
        }
        if (!done) { /* 29 else_try */
            c_dist(c, 30, 13, L[8], L[0]);
            if (L[13] < 20) {
                if (L[13] < 5)
                    L[14] = L[11];
                else if (L[13] < 10)
                    L[14] = L[11] / 2;
                else if (L[13] < 15)
                    L[14] = L[11] / 4;
                else
                    L[14] = L[11] / 8;
                if (L[9] == L[4] || L[10] > 0) /* 45 or|eq; 46 gt */
                    L[2] += L[14];
                else if (L[10] < 0)
                    L[3] += L[14];
            }
        }
    }
    if (c->bail)
        return -1;
    if (bok) { /* pcsbchk: the table path against the per-call path */
        pcsb_runs++;
        if (bo[0] != L[1] || bo[1] != L[2] || bo[2] != L[3]) {
            if (pcsb_mis++ < 8)
                LOG("[c81chk] pcsb MISMATCH party %d: table %lld %lld %lld, per call %lld %lld %lld\n", (int)L[0],
                    (long long)bo[0], (long long)bo[1], (long long)bo[2], (long long)L[1], (long long)L[2],
                    (long long)L[3]);
        }
    }
    c_pset(c, 54, L[0], 59, L[1]);
    c_pset(c, 55, L[0], 57, L[2]);
    c_pset(c, 56, L[0], 58, L[3]);
    return 1;
}

/* lord_get_home_center (#506): reg0 = the lord's town/castle, a village's bound center, the player
 * court, the faction leader's home center (recursive call) or the first center of its faction */
static int n_home(NC *c, int np, const int64_t *p) {
    (void)np;
    int64_t *L = c->L;
    L[0] = p[0];
    L[1] = -1;
    L[2] = 21;
    for (int32_t i = 21; i < 91; i++) { /* 2 */
        L[2] = i;
        if (L[1] != -1 || !c_pslot_eq(c, 4, i, 7, L[0]))
            continue;
        L[1] = i;
    }
    if (L[1] == -1) { /* 7 try */
        L[2] = 21;
        for (int32_t i = 21; i < 201; i++) { /* 9 */
            L[2] = i;
            if (L[1] != -1 || !c_pslot_eq(c, 11, i, 7, L[0]))
                continue;
            if (!between(i, 21, 91)) { /* 12 try: neg|is_between */
                c_pget(c, 14, 3, i, 120);
                L[1] = L[3];
            }
        }
    }
    if (L[1] == -1) { /* 19 try */
        c_tfac(c, 21, 4, L[0]);
        int64_t pc = GLOB(413); /* $g_player_court */
        if (L[4] == 14 && between(pc, 21, 91)) {
            c_pfac(c, 24, 5, pc);
            if (L[5] == 14)
                L[1] = pc;
        }
    }
    if (L[1] == -1) { /* 28 try */
        c_tfac(c, 30, 4, L[0]);
        c_fget(c, 31, 6, L[4], 11);
        if (L[0] != L[6] && nscall(c, 33)) { /* call_script lord_get_home_center, L6 */
            int64_t r0 = REG(0);
            if (r0 > -1)
                L[1] = r0;
        }
    }
    if (L[1] == -1) { /* 37 try */
        c_tfac(c, 39, 4, L[0]);
        L[7] = 21;
        for (int32_t i = 21; i < 91; i++) { /* 40 */
            L[7] = i;
            if (L[1] != -1)
                continue;
            c_pfac(c, 42, 8, i);
            if (L[4] == L[8])
                L[1] = i;
        }
    }
    if (c->bail)
        return -1;
    REG_SET(0, L[1]);
    return 1;
}

/* troop_get_family_relation_to_troop (#329): reg0 = relation strength, reg4 = gender, s11 = name of the
 * relation (str_store_string: run by the engine) */
static int n_family(NC *c, int np, const int64_t *p) {
    (void)np;
    int64_t *L = c->L;
    L[0] = p[0];
    L[1] = p[1];
    c_ttype(c, 2, 2, L[0]);
    L[3] = 0;
    c_tget(c, 4, 4, L[0], 30);
    c_tget(c, 5, 5, L[1], 30);
    if (L[4] > -1)
        c_tget(c, 8, 6, L[4], 31);
    else
        L[6] = -1;
    if (L[5] > -1)
        c_tget(c, 14, 7, L[5], 31);
    else
        L[7] = -1;
    if (L[5] > -1)
        c_tget(c, 20, 8, L[5], 32);
    else
        L[8] = -1;
    c_tget(c, 24, 9, L[0], 31);
    c_tget(c, 25, 10, L[1], 31);
    c_tget(c, 26, 11, L[0], 32);
    c_tget(c, 27, 12, L[1], 32);
    if (between(L[9], 194, 463))
        c_tget(c, 30, 13, L[9], 31);
    else
        L[13] = -1;
    if (between(L[10], 194, 463))
        c_tget(c, 36, 14, L[10], 31);
    else
        L[14] = -1;
    c_tget(c, 40, 15, L[0], 33);
    c_tget(c, 41, 16, L[1], 33);
    X(c, 42);
    int fem = L[2] == 1;
    /* 43 try ... 183 try_end */
    if (L[0] == L[1]) {
    } else if (L[4] == L[1]) {
        L[3] = 20;
        X(c, fem ? 50 : 52);
    } else if (L[10] == L[0]) {
        L[3] = 15;
        X(c, 57);
    } else if (L[12] == L[0]) {
        L[3] = 15;
        X(c, 61);
    } else if (L[9] == L[1] || L[11] == L[1]) {
        L[3] = 15;
        X(c, fem ? 68 : 70);
    } else if (L[9] > -1 && L[9] == L[10]) {
        L[3] = 10;
        X(c, fem ? 78 : 80);
    } else if (L[16] == L[0]) {
        L[3] = 10;
        X(c, fem ? 87 : 89);
    } else if (L[15] == L[1]) {
        L[3] = 10;
        X(c, fem ? 96 : 98);
    } else if (L[13] > -1 && L[13] == L[10]) {
        L[3] = 4;
        X(c, fem ? 106 : 108);
    } else if (L[14] > -1 && L[14] == L[9]) {
        L[3] = 4;
        X(c, fem ? 116 : 118);
    } else if (L[13] > 0 && L[14] == L[13]) {
        L[3] = 2;
        X(c, 124);
    } else if (L[6] == L[1]) {
        L[3] = 5;
        X(c, fem ? 130 : 132);
    } else if (L[7] == L[0]) {
        L[3] = 5;
        X(c, 137);
    } else if (L[8] == L[0] && L[8] != 0) {
        L[3] = 5;
        X(c, 142);
    } else if (L[6] > -1 && L[6] == L[10]) {
        L[3] = 5;
        X(c, fem ? 149 : 151);
    } else if (L[7] > -1 && L[7] == L[9]) {
        L[3] = 5;
        X(c, fem ? 159 : 161);
    } else if (L[5] > -1 && c_tslot_eq(c, 165, L[5], 33, L[0])) {
        L[3] = 5;
        X(c, fem ? 169 : 171);
    } else if (L[4] > -1 && c_tslot_eq(c, 175, L[4], 33, L[1])) {
        L[3] = 5;
        X(c, fem ? 179 : 181);
    }
    if (c->bail)
        return -1;
    REG_SET(4, L[2]);
    REG_SET(0, L[3]);
    return 1;
}

/* get_kingdom_lady_social_determinants (#507): reg0 = her guardian, reg1 = the center she lives in */
static int n_lady(NC *c, int np, const int64_t *p) {
    (void)np;
    int64_t *L = c->L;
    L[0] = p[0];
    c_tfac(c, 1, 1, L[0]);
    L[2] = -1;
    L[3] = -1;
    L[4] = 0;
    if (c_tslot_ge(c, 6, L[0], 30, 0)) /* 5 try */
        c_tget(c, 7, 3, L[0], 30);
    else if (c_tslot_ge(c, 9, L[0], 31, 0))
        c_tget(c, 10, 3, L[0], 31);
    else if (c_tslot_ge(c, 12, L[0], 33, 0))
        c_tget(c, 13, 3, L[0], 33);
    int ok = 0; /* 15 try */
    if (c_fslot_eq(c, 16, L[1], 4, 6)) {
        c_fget(c, 17, 5, L[1], 5);
        if (L[3] > -1) {
            c_tget(c, 19, 6, L[3], 10);
            if (pactive(c->g, L[6])) {
                X(c, 21); /* party_get_attached_to L7, L6 */
                if (L[7] == L[5] && between(L[5], 21, 91)) {
                    L[2] = L[5];
                    ok = 1;
                }
            }
        }
    }
    if (!ok && c_tslot_eq(c, 26, 0, 30, L[0])) { /* 25 else_try */
        int64_t pc = GLOB(413);
        if (between(pc, 21, 91)) {
            L[2] = pc;
            ok = 1;
        }
    }
    if (!ok) { /* 29 else_try */
        L[8] = 21;
        for (int32_t i = 21; i < 91; i++) { /* 30 */
            L[8] = i;
            c_pfac(c, 31, 9, i);
            if (!(L[1] == L[9] || !between(L[1], 14, 21)))
                continue;
            c_pget(c, 34, 10, i, 7);
            if (!(L[10] > -1))
                continue;
            if (!nscall(c, 36)) /* call_script troop_get_family_relation_to_troop, L0, L10 */
                continue;
            if (c->bail)
                return -1;
            /* 37 try: (or|is_between L1, 14, 21; troop_slot_eq trp_player, 30, L0); faction_slot_eq */
            if ((between(L[1], 14, 21) || c_tslot_eq(c, 39, 0, 30, L[0])) && c_fslot_eq(c, 40, L[1], 11, L[10])) {
                int32_t a = (int32_t)REG(0);
                REG_SET(0, (int64_t)(a > 1 ? a : 1)); /* val_max reg0, 1 (int32) */
            }
            /* 43 try: eq $cheat_mode, 2 (not 2: checked before the C version runs) */
            if (!(REG(0) > L[4]))
                continue;
            L[4] = REG(0);
            L[2] = i;
        }
    }
    if (c->bail)
        return -1;
    REG_SET(0, L[3]);
    REG_SET(1, L[2]);
    return 1;
}

/* process_alarms (#256): each hour a third of the centers count the friendly and hostile lords' strength
 * near them (party slots 66, 67, 55 = enemy party seen, 350 + faction - 14 = hour an enemy was within
 * 10). The rare part (garrisons riding out, notifications, alarm messages) runs op by op in the engine.
 *
 * Device profile: still 16 ms a call as C, 178 ms as bytecode. The first C version walked the whole party
 * pool once per center (60 centers a call): parties are 23824 B apart, so every party costs its own cache
 * lines and TLB entries (base, the slot vector at +21376, the slots on the heap), 60 times over. Pass 1 now
 * makes the list of parties it looks at (kingdom hero parties and the main party: slot 0, faction,
 * position) once per call: pass 1 writes only slots 55, 66, 67 and 350 + faction - 14 (>= 336) of the
 * centers and runs no engine op that moves, creates or removes parties (is_currently_night is the only
 * one, also taken once: the time does not change), so the list, the order and every value read are the
 * same for each center; each center's loop then sets the same locals in the same order as before (L5 =
 * the last party id at the end). Pass 2's per-center ops 69-72 and 116-123 and the garrison loop's
 * 94-98 (one engine run_op each before, for every party in the loop) are native when the center (and
 * the loop's party) are valid ids; else the engine runs them as before. */
#ifndef AL_MAX /* (the host test also builds it small: the fallback loop) */
#define AL_MAX 512
#endif
typedef struct {
    int32_t id;
    int has_pv;  /* pvalid(id): the distance can be taken here, else c_dist (the engine's error path) */
    uint8_t *pp; /* the pool entry (slot 56 read when needed) */
    int64_t fac; /* L6 */
    float x, y, z; /* position of pvalid(id) (what store_distance reads) */
} al_t;
static al_t al_list[AL_MAX];
static int32_t pdist_pt(float ax, float ay, float az, const uint8_t *b) { /* pdist with a = (ax, ay, az) */
    float bx, by, bz;
    memcpy(&bx, b + P_POS, 4);
    memcpy(&by, b + P_POS + 4, 4);
    memcpy(&bz, b + P_POS + 8, 4);
    float dx = ax - bx, dy = ay - by, dz = az - bz;
    float s = dx * dx + dy * dy;
    s = s + dz * dz;
    return round_half(SQRTF(s));
}
/* pass 1, one lord party (L5 = id) of center i (pc = pvalid(i) or NULL) */
static void al_party(NC *c, int32_t i, const uint8_t *pc, const al_t *a) {
    int64_t *L = c->L;
    const uint8_t *g = c->g;
    int32_t id = a->id;
    L[5] = id;
    L[6] = a->fac;
    if (L[6] == L[4]) { /* 34 try */
        if (a->has_pv && pc)
            L[7] = pdist_pt(a->x, a->y, a->z, pc);
        else
            c_dist(c, 36, 7, id, i);
        if (!(L[7] > L[3])) {
            L[8] = pslot(a->pp, 56);
            c_pget(c, 39, 9, i, 66);
            L[9] += L[8];
            c_pset(c, 41, i, 66, L[9]);
        }
    } else { /* 42 else_try */
        if (a->has_pv && pc)
            L[7] = pdist_pt(a->x, a->y, a->z, pc);
        else
            c_dist(c, 44, 7, id, i);
        if (L[7] < 10) { /* 45 try */
            L[10] = ld32(g + G_HOURS);
            L[11] = L[6] - 14;
            L[11] += 350;
            c_pset(c, 50, i, L[11], L[10]);
        }
        c_rel(c, 52, 12, L[4], L[6]);
        if (L[12] < 0 && !(L[7] > L[3])) { /* 53; 54 try */
            L[8] = pslot(a->pp, 56);
            c_pget(c, 57, 13, i, 67);
            L[13] += L[8];
            c_pset(c, 59, i, 67, L[13]);
            c_pset(c, 60, i, 55, L[5]);
        }
    }
}
static int n_alarms(NC *c, int np, const int64_t *p) {
    (void)np;
    (void)p;
    int64_t *L = c->L;
    const uint8_t *g = c->g;
    L[0] = GLOB(951); /* $g_alarm_modula */
    GLOB_SET(951, GLOB(951) + 1);
    if (GLOB(951) == 3)
        GLOB_SET(951, 0);
    /* the parties of pass 1's try_for_parties (pool order, active, ids below the sentinel) */
    int nal = 0, al_ok = 1;
    int32_t l5_first = pfirst_from(g, 0), l5_end = l5_first;
    for (int idx = 0; idx < ld32(g + G_PCOUNT); idx++) {
        uint8_t *pp = pat(g, idx);
        if (ld32(pp + P_ACTIVE) != 1)
            continue;
        int32_t id = ld32(pp + P_ID);
        if (!(id < ld32(g + G_PIDN)))
            break;
        l5_end = id;
        if (!(pslot(pp, 0) == 13 || id == 0)) /* 27 or|party_slot_eq L5, 0, spt_kingdom_hero_party; 28 eq L5, 0 */
            continue;
        int64_t f = id == 0 ? GLOB(415) : (int64_t)ld32(pp + P_FAC); /* $players_kingdom */
        if (nal == AL_MAX || f - 14 + 350 == 0) { /* full / slot 0 would be written: the old loop */
            al_ok = 0;
            break;
        }
        al_t *a = &al_list[nal++];
        a->id = id;
        a->pp = pp;
        a->fac = f;
        uint8_t *pv = pvalid(g, (uint32_t)id);
        a->has_pv = pv != NULL;
        if (pv) {
            memcpy(&a->x, pv + P_POS, 4);
            memcpy(&a->y, pv + P_POS + 4, 4);
            memcpy(&a->z, pv + P_POS + 8, 4);
        }
    }
    int night = -1;
    L[1] = 21;
    for (int32_t i = 21; i < 201; i++) { /* 6 */
        L[1] = i;
        L[2] = (int64_t)i % 3;
        if (L[2] != L[0])
            continue;
        c_pset(c, 9, i, 55, -1);
        c_pset(c, 10, i, 66, 0);
        c_pset(c, 11, i, 67, 0);
        L[3] = 3;
        if (night < 0)
            night = X(c, 14) ? 1 : 0; /* is_currently_night */
        if (night)
            L[3] = 2;
        if (c_pslot_eq(c, 18, i, 132, 1))
            L[3] *= 2;
        else if (!between(i, 91, 201)) {
            L[3] += 1;
            L[3] *= 2;
        }
        c_pfac(c, 25, 4, i);
        /* 26 try_for_parties L5 */
        L[5] = l5_first;
        if (al_ok) {
            const uint8_t *pc = pvalid(g, (uint32_t)i);
            for (int k = 0; k < nal; k++)
                al_party(c, i, pc, &al_list[k]);
            L[5] = l5_end;
            continue;
        }
        for (int idx = 0; idx < ld32(g + G_PCOUNT); idx++) { /* the old loop */
            uint8_t *pp = pat(g, idx);
            if (ld32(pp + P_ACTIVE) != 1)
                continue;
            int32_t id = ld32(pp + P_ID);
            if (!(id < ld32(g + G_PIDN)))
                break;
            L[5] = id;
            if (!(pslot(pp, 0) == 13 || id == 0))
                continue;
            al_t a;
            a.id = id;
            a.pp = pp;
            a.fac = id == 0 ? GLOB(415) : (int64_t)ld32(pp + P_FAC);
            a.has_pv = 0; /* c_dist */
            al_party(c, i, NULL, &a);
        }
    }
    /* 65: second pass, mostly run op by op by the engine */
    L[1] = 21;
    for (int32_t i = 21; i < 201; i++) {
        L[1] = i;
        L[2] = (int64_t)i % 3;
        if (L[2] != L[0])
            continue;
        const uint8_t *pc = pvalid(g, (uint32_t)i);
        /* 68 try: 69 is_between L1, 21, 91; 70 party_slot_ge L1, 55, 0; 71, 72 party_get_slot L9 / L13 */
        int t68;
        if (pc) {
            t68 = between(i, 21, 91) && pslot(pc, 55) >= 0;
            if (t68) {
                L[9] = pslot(pc, 66);
                L[13] = pslot(pc, 67);
            }
        } else
            t68 = X(c, 69) && X(c, 70) && X(c, 71) && X(c, 72);
        if (t68 && X(c, 73)) {
            if (X(c, 75) && X(c, 76) && XI(c, 77) && XI(c, 78)) /* 74 try (cheat mode) */
                XI(c, 79);
            if (X(c, 81)) {
                if (X(c, 83) && XI(c, 84) && XI(c, 85) && XI(c, 86)) /* 82 try (cheat mode) */
                    XI(c, 87);
                if (X(c, 89) && X(c, 90) && X(c, 91) && X(c, 92)) {
                    /* 93 try_for_parties L17 */
                    int32_t cur = pfirst_from(c->g, 0);
                    L[17] = cur;
                    while (cur < ld32(c->g + G_PIDN)) {
                        L[17] = cur;
                        /* 94 party_get_attached_to L18, L17; 95 eq L18, L1; 96 party_slot_eq L17, 0, 13;
                         * 97 party_get_slot L8, L17, 56; 98 ge L8, 100 */
                        const uint8_t *q = pvalid(c->g, (uint32_t)cur);
                        int ok;
                        if (q) {
                            L[18] = ld32(q + P_ATT);
                            ok = L[18] == L[1] && pslot(q, 0) == 13;
                            if (ok) {
                                L[8] = pslot(q, 56);
                                ok = L[8] >= 100;
                            }
                        } else
                            ok = X(c, 94) && X(c, 95) && X(c, 96) && X(c, 97) && X(c, 98);
                        if (ok && XI(c, 99) && nscall(c, 100)) {
                            if (X(c, 102) && XI(c, 103)) /* 101 try (cheat mode) */
                                XI(c, 104);
                            if (X(c, 106))
                                X(c, 107);
                        }
                        if (v_abort)
                            break;
                        cur = pnext(c->g, cur);
                    }
                    if (X(c, 110) && X(c, 111) && X(c, 112)) /* 109 try */
                        nscall(c, 113);
                }
            }
        }
        if (v_abort)
            break;
        /* 116 store_faction_of_party L4, L1; 117 or|eq $cheat_mode, 1; 118 or|party_slot_eq L1, 7, trp_player;
         * 119 eq L4, $players_kingdom; 120 party_get_slot L19, L1, 55; 121 ge L19, 0;
         * 122 store_distance_to_party_from_party L20, p_main_party, L1; 123 assign L21, 0 */
        pc = pvalid(g, (uint32_t)i); /* (the garrison loop ran scripts) */
        if (pc) {
            L[4] = ld32(pc + P_FAC);
            if (!(GLOB(291) == 1 || pslot(pc, 7) == 0 || L[4] == GLOB(415)))
                continue;
            L[19] = pslot(pc, 55);
            if (!(L[19] >= 0))
                continue;
            c_dist(c, 122, 20, 0, i);
            L[21] = 0;
        } else if (!(X(c, 116) && X(c, 117) && X(c, 118) && X(c, 119) && X(c, 120) && X(c, 121) && X(c, 122) &&
                     X(c, 123)))
            continue;
        if (X(c, 125) && X(c, 126) && X(c, 127)) /* 124 try */
            X(c, 128);
        if (!(X(c, 130) && X(c, 131) && X(c, 132)))
            continue;
        XI(c, 133); /* str_store_party_name_link s1 */
        X(c, 134);
        if (X(c, 136)) /* 135 try: alarm message by enemy strength */
            XI(c, 137);
        else if (X(c, 139))
            XI(c, 140);
        else if (X(c, 142))
            XI(c, 143);
        else if (X(c, 145))
            XI(c, 146);
        else if (X(c, 148))
            XI(c, 149);
        else if (X(c, 151))
            XI(c, 152);
        else
            XI(c, 154);
        if (v_abort)
            break;
    }
    return 1;
}

/* ---- generated scripts (nativescr_gen.h): native ops ------------------------------------------- */
/* val_add/sub/mul: int64, wrapping */
#define ADD64(a, b) ((int64_t)((uint64_t)(a) + (uint64_t)(b)))
#define SUB64(a, b) ((int64_t)((uint64_t)(a) - (uint64_t)(b)))
#define MUL64(a, b) ((int64_t)((uint64_t)(a) * (uint64_t)(b)))
/* val_min / val_max / val_clamp: int32 (low words), written sign-extended */
static inline int64_t MIN32(int64_t a, int64_t b) {
    int32_t x = (int32_t)a, y = (int32_t)b;
    return x < y ? x : y;
}
static inline int64_t MAX32(int64_t a, int64_t b) {
    int32_t x = (int32_t)a, y = (int32_t)b;
    return x > y ? x : y;
}
static inline int64_t CLAMP32(int64_t d, int64_t lo, int64_t hi) {
    int32_t x = (int32_t)d, l = (int32_t)lo, h = (int32_t)hi;
    if (x < l)
        return l;
    if (x >= h)
        return (int32_t)((uint32_t)h - 1u);
    return x;
}
#define betw between

/* each returns 1 with *v set, or 0 when the engine's error path was taken (FB: bail / stop / engine) */
static int G_div(NC *c, int k, int64_t a, int64_t b, int64_t *v) { /* val_div, store_div */
    if (b == 0 || (b == -1 && a == INT64_MIN)) {
        FB(c, k);
        return 0;
    }
    *v = a / b;
    return 1;
}
static int G_mod(NC *c, int k, int64_t a, int64_t b, int64_t *v) { /* store_mod */
    if (b <= 0) {
        FB(c, k);
        return 0;
    }
    *v = a % b;
    return 1;
}
static void G_pset(NC *c, int k, int64_t id, int64_t s, int64_t v) { /* party_set_slot */
    uint8_t *p = pvalid(c->g, (uint32_t)id);
    if (!p || !slot_ok(s)) {
        FB(c, k);
        return;
    }
    if (!log_w(K_P, (int32_t)id, (int32_t)s, lg ? pslot(p, (uint32_t)s) : 0))
        return;
    pset_raw(p, (uint32_t)s, v);
}
static void G_fset(NC *c, int k, int64_t f, int64_t s, int64_t v) { /* faction_set_slot */
    uint8_t *fr = fat(c->g, f);
    if (!fr || !slot_ok(s)) {
        FB(c, k);
        return;
    }
    if (!log_w(K_F, (int32_t)f, (int32_t)s, lg ? vec_get(fr + F_SLOTS, (uint32_t)s) : 0))
        return;
    fset_raw(fr, (uint32_t)s, v);
}
static int G_pfac(NC *c, int k, int64_t id, int64_t *v) { /* store_faction_of_party */
    uint8_t *p = pvalid(c->g, (uint32_t)id);
    if (!p)
        return FB(c, k), 0;
    *v = ld32(p + P_FAC);
    return 1;
}
static int G_tfac(NC *c, int k, int64_t t, int64_t *v) { /* store_troop_faction */
    uint8_t *tr = tat(c->g, t);
    if (!tr)
        return FB(c, k), 0;
    *v = ld32(tr + T_FAC);
    return 1;
}
static int G_ttype(NC *c, int k, int64_t t, int64_t *v) { /* troop_get_type */
    uint8_t *tr = tat(c->g, t);
    if (!tr)
        return FB(c, k), 0;
    *v = ld32(tr + T_FLAGS) & 15;
    return 1;
}
static int G_level(NC *c, int k, int64_t t, int64_t *v) { /* store_character_level */
    uint8_t *tr = tat(c->g, t);
    if (!tr)
        return FB(c, k), 0;
    *v = ld32(tr + T_LEVEL);
    return 1;
}
static int G_rel(NC *c, int k, int64_t a, int64_t b, int64_t *v) { /* store_relation */
    uint8_t *fa = fat(c->g, a);
    int32_t bi = (int32_t)b;
    if (!fa || bi < 0 || bi >= ld32(c->g + G_NFACS))
        return FB(c, k), 0;
    float r;
    memcpy(&r, fa + F_REL + 4 * bi, 4);
    *v = round_half(r * 100.0f);
    return 1;
}
static int G_dist(NC *c, int k, int64_t a, int64_t b, int64_t *v) { /* store_distance_to_party_from_party */
    uint8_t *pa = pvalid(c->g, (uint32_t)a), *pb = pa ? pvalid(c->g, (uint32_t)b) : NULL;
    if (!pb)
        return FB(c, k), 0;
    *v = pdist(pa, pb);
    return 1;
}
static int G_tget(NC *c, int k, int64_t t, int64_t s, int64_t *v) {
    uint8_t *tr = tat(c->g, t);
    if (!tr || !slot_ok(s))
        return FB(c, k), 0;
    *v = vec_get(tr + T_SLOTS, (uint32_t)s);
    return 1;
}
static int G_pget(NC *c, int k, int64_t id, int64_t s, int64_t *v) {
    uint8_t *p = pvalid(c->g, (uint32_t)id);
    if (!p || !slot_ok(s))
        return FB(c, k), 0;
    *v = pslot(p, (uint32_t)s);
    return 1;
}
static int G_fget(NC *c, int k, int64_t f, int64_t s, int64_t *v) {
    uint8_t *fr = fat(c->g, f);
    if (!fr || !slot_ok(s))
        return FB(c, k), 0;
    *v = vec_get(fr + F_SLOTS, (uint32_t)s);
    return 1;
}
/* party_get_num_companion_stacks: stacks before the first prisoner stack (flags bit 0) */
static int G_ncomp(NC *c, int k, int64_t id, int64_t *v) {
    uint8_t *p = pvalid(c->g, (uint32_t)id);
    if (!p)
        return FB(c, k), 0;
    int32_t n = ld32(p + P_NSTK), i = 0;
    const uint8_t *st = ldp(p + P_STK);
    while (i < n && !(st[STK_SZ * i + 8] & 1))
        i++;
    *v = i;
    return 1;
}
/* party_stack_get_troop_id (+4) / _size (+0) / _num_wounded (+16): 0 <= index < stack count */
static int G_stack(NC *c, int k, int64_t id, int64_t i, int off, int64_t *v) {
    uint8_t *p = pvalid(c->g, (uint32_t)id);
    if (!p || i < 0 || i >= (int64_t)ld32(p + P_NSTK))
        return FB(c, k), 0;
    *v = ld32(ldp(p + P_STK) + STK_SZ * (uint32_t)i + off);
    return 1;
}
/* party_get_attached_to (0x173a50): the party validated (0x196858), int32 at +612 */
static int G_attached(NC *c, int k, int64_t id, int64_t *v) {
    uint8_t *p = pvalid(c->g, (uint32_t)id);
    if (!p)
        return FB(c, k), 0;
    *v = ld32(p + P_ATT);
    return 1;
}
/* party_count_companions_of_type (1631) / party_count_prisoners_of_type (1632), both 0x157d50: the
 * party validated (0x196858), 0 <= troop < troop count (int32), then Game::count_troops_in_party 0x1a7468:
 * int32 sum of the sizes of the stacks of that troop whose prisoner bit (flags bit 0) is (op == 1632) */
static int G_count(NC *c, int k, int64_t id, int64_t t, int pris, int64_t *v) {
    uint8_t *p = pvalid(c->g, (uint32_t)id);
    int32_t ti = (int32_t)t;
    if (!p || ti < 0 || ti >= ld32(c->g + G_NTROOPS))
        return FB(c, k), 0;
    int32_t n = ld32(p + P_NSTK);
    const uint8_t *st = ldp(p + P_STK);
    uint32_t sum = 0;
    for (int32_t i = 0; i < n; i++) {
        const uint8_t *e = st + STK_SZ * (uint32_t)i;
        if (ld32(e + 4) == ti && (e[8] & 1) == pris)
            sum += (uint32_t)ld32(e);
    }
    *v = (int32_t)sum;
    return 1;
}
#define G_stroop(c, k, id, i, v) G_stack(c, k, id, i, 4, v)
#define G_ssize(c, k, id, i, v) G_stack(c, k, id, i, 0, v)
#define G_swound(c, k, id, i, v) G_stack(c, k, id, i, 16, v)
/* conditions: the value before neg */
static int G_thero(NC *c, int k, int64_t t) { /* troop_is_hero */
    uint8_t *tr = tat(c->g, t);
    if (!tr)
        return FBC(c, k);
    return (tr[T_FLAGS] >> 4) & 1;
}
static int G_tslot_eq(NC *c, int k, int64_t t, int64_t s, int64_t v) {
    uint8_t *tr = tat(c->g, t);
    if (!tr || !slot_ok(s))
        return FBC(c, k);
    return vec_get(tr + T_SLOTS, (uint32_t)s) == v;
}
static int G_tslot_ge(NC *c, int k, int64_t t, int64_t s, int64_t v) {
    uint8_t *tr = tat(c->g, t);
    if (!tr || !slot_ok(s))
        return FBC(c, k);
    return vec_get(tr + T_SLOTS, (uint32_t)s) >= v;
}
static int G_pslot_eq(NC *c, int k, int64_t id, int64_t s, int64_t v) {
    uint8_t *p = pvalid(c->g, (uint32_t)id);
    if (!p || !slot_ok(s))
        return FBC(c, k);
    return pslot(p, (uint32_t)s) == v;
}
static int G_pslot_ge(NC *c, int k, int64_t id, int64_t s, int64_t v) {
    uint8_t *p = pvalid(c->g, (uint32_t)id);
    if (!p || !slot_ok(s))
        return FBC(c, k);
    return pslot(p, (uint32_t)s) >= v;
}
static int G_fslot_eq(NC *c, int k, int64_t f, int64_t s, int64_t v) {
    uint8_t *fr = fat(c->g, f);
    if (!fr || !slot_ok(s))
        return FBC(c, k);
    return vec_get(fr + F_SLOTS, (uint32_t)s) == v;
}
static int G_fslot_ge(NC *c, int k, int64_t f, int64_t s, int64_t v) {
    uint8_t *fr = fat(c->g, f);
    if (!fr || !slot_ok(s))
        return FBC(c, k);
    return vec_get(fr + F_SLOTS, (uint32_t)s) >= v;
}

#include "nativescr_gen.h"

/* init_ai_calculation (generated g_initai) with the pcs table of pcsb (see pcsb_build) */
static int n_initai(NC *c, int np, const int64_t *p) {
    int prev = pcsb_active, prev_built = pcsb_built;
    pcsb_active = 1;
    pcsb_built = 0;
    int r = g_initai(c, np, p);
    pcsb_active = prev;
    pcsb_built = prev_built && prev;
    return r;
}

typedef struct {
    const char *name;
    uint32_t regs[4], sm[4], pm[4];
    int rng, unk;
    int32_t glob[WSL], fs[WSL], ps[WSL];
} wset_t;
static const wset_t wsets[] = { NSCR_W_ROWS };
static int rr_why; /* why the last C frame could not finish */

/* ---- table ------------------------------------------------------------------------------------- */
typedef int (*natfn_t)(NC *c, int np, const int64_t *p);
typedef struct {
    const char *name, *key;
    uint32_t hash;
    int need;  /* params */
    natfn_t fn;
    int nloc;  /* locals used */
    uint64_t smask; /* string registers it (or its native callees) can write */
    uint32_t pmask; /* position registers (information) */
    int rng, cheat; /* uses the engine RNG; reads $cheat_mode (then: runs only with $cheat_mode 0) */
    int gen;   /* generated (log always on) */
    int sid;   /* index in the module's script table, -1 not found / differs */
    int off;   /* switch */
    /* stats */
    uint32_t n, us, n_win, us_win;
    uint32_t vn, v_c_us, v_bc_us, v_mis, v_unv; /* verify mode (this session) */
    uint32_t vn_win, v_mis_win, v_unv_win;
    uint32_t f_n, f_c, f_bc; /* saved verify averages (us x 100) */
    uint32_t bails;          /* engine error path met before any write: bytecode ran instead */
    uint32_t ab_win, ab_us_win, ab[W_NWHY]; /* normal mode: C run stopped and undone, bytecode ran */
    uint32_t rer_win, rer[W_NWHY]; /* called from C: could not finish, ran as bytecode inside the log */
    const wset_t *w; /* what its bytecode can change */
} nat_t;
#define NAT(nm, k, h, np, f) { .name = nm, .key = k, .hash = h, .need = np, .fn = f, .nloc = 32, .sid = -1 }
#define NATG(nm, k, h, np, f, nl, sm, pm, r, ch) \
    { .name = nm, .key = k, .hash = h, .need = np, .fn = f, .nloc = nl, .smask = sm, .pmask = pm, .rng = r, .cheat = ch, .gen = 1, .sid = -1 }
static nat_t nat[] = {
    NAT("party_calculate_and_set_nearby_friend_enemy_follower_strengths", "pcs", 0x2e622d92u, 1, n_pcs),
    NAT("process_alarms", "alarms", 0x7b9b263cu, 0, n_alarms),
    NAT("lord_get_home_center", "home", 0xb12984aeu, 1, n_home),
    NAT("troop_get_family_relation_to_troop", "family", 0xdd174163u, 2, n_family),
    NAT("get_kingdom_lady_social_determinants", "lady", 0x4315a164u, 1, n_lady),
    NSCR_GEN_ROWS
};
#define NNAT ((int)(sizeof(nat) / sizeof(nat[0])))
/* init_ai_calculation runs with the pcsb table (n_initai around the generated g_initai) */
static void nat_fixup(void) {
    for (int i = 0; i < NNAT; i++)
        if (nat[i].fn == g_initai)
            nat[i].fn = n_initai;
}

static int on;
static uint8_t *tab_scripts; /* script table the ids were found in */
static int tab_count;
#define SIDMAX 4096
static int8_t sid_nat[SIDMAX]; /* script id -> nat index + 1 (0: none) */

static uint32_t fnv(uint32_t h, uint32_t w) {
    for (int b = 0; b < 4; b++) {
        h ^= (w >> (8 * b)) & 0xff;
        h *= 0x01000193u;
    }
    return h;
}
static uint32_t blk_hash(const uint8_t *blk) {
    const uint8_t *ops = ldp(blk);
    int n = ld32(blk + 4);
    uint32_t h = fnv(0x811c9dc5u, (uint32_t)n);
    for (int i = 0; i < n; i++) {
        const uint8_t *op = ops + i * OP_SZ;
        int k = ld32(op + 8);
        h = fnv(h, (uint32_t)ld32(op));
        h = fnv(h, (uint32_t)k);
        for (int j = 0; j < k && j < 16; j++) {
            h = fnv(h, (uint32_t)ld32(op + 16 + 8 * j));
            h = fnv(h, (uint32_t)ld32(op + 20 + 8 * j));
        }
    }
    return h;
}
static inline uint8_t *sc_blk(uint8_t *scripts, int sid) {
    return scripts + sid * SCR_SZ + SCR_BLK;
}

static void module_check(uint8_t *scripts, int count) {
    char b[2000];
    int len = SNPRINTF(b, sizeof(b), "[nscr] module scripts (%d):", count);
    tab_scripts = scripts;
    tab_count = count;
    memset(sid_nat, 0, sizeof(sid_nat));
    for (int k = 0; k < NNAT; k++) {
        nat_t *t = &nat[k];
        t->sid = -1;
        t->w = NULL;
        for (unsigned j = 0; j < sizeof(wsets) / sizeof(wsets[0]); j++)
            if (!strcmp(wsets[j].name, t->name))
                t->w = &wsets[j];
        int found = -1;
        for (int i = 0; i < count && found < 0; i++) {
            const char *nm = f_charp(scripts + i * SCR_SZ + 4);
            if (nm && !strcmp(nm, t->name))
                found = i;
        }
        if (found < 0 || found >= SIDMAX) {
            len += SNPRINTF(b + len, sizeof(b) - len, " %s missing;", t->key);
            continue;
        }
        uint32_t h = blk_hash(sc_blk(scripts, found));
        if (h != t->hash) {
            len += SNPRINTF(b + len, sizeof(b) - len, " %s #%d hash %08X, written for %08X: bytecode;", t->key, found,
                            (unsigned)h, (unsigned)t->hash);
            continue;
        }
        t->sid = found;
        sid_nat[found] = (int8_t)(k + 1);
        len += SNPRINTF(b + len, sizeof(b) - len, " %s #%d ok%s;", t->key, found, t->off ? " (switched off)" : "");
    }
    LOG("%s\n", b);
}

/* perfmap.c trkfast: 1 = the module script of that key was found and its op hash is the one the
 * C version was written for (Native's), 0 = not (missing, modded, nativescr off), -1 = not checked yet */
int nscr_hash_ok(const char *key) {
    if (!on)
        return 0;
    if (!tab_scripts)
        return -1;
    for (int k = 0; k < NNAT; k++)
        if (!strcmp(nat[k].key, key))
            return nat[k].sid >= 0;
    return 0;
}

static nat_t *nat_sid(int sid) {
    if (sid < 0 || sid >= SIDMAX || !sid_nat[sid])
        return NULL;
    nat_t *t = &nat[sid_nat[sid] - 1];
    return t->off ? NULL : t;
}
/* conditions the C version needs at entry, else the bytecode runs */
static int pre_ok(const nat_t *t, int np) {
    if (np < t->need)
        return 0;
    if (t->fn == n_alarms && GLOB(291) != 0) /* $cheat_mode: debug messages */
        return 0;
    if (t->fn == n_lady && GLOB(291) == 2)
        return 0;
    if (t->cheat && GLOB(GV_cheat_mode) != 0) /* generated: debug paths */
        return 0;
    return 1;
}
static int run_nat(nat_t *t, uint8_t *blk, int ctx, int depth, int np, const int64_t *p) {
    NC c;
    c.blk = blk;
    c.ctx = ctx;
    c.depth = depth;
    c.g = game();
    memset(c.L, 0, sizeof(int64_t) * (unsigned)t->nloc);
    c.hand = !t->gen;
    c.can_bail = t->fn != n_alarms;
    c.bail = 0;
    c.why = W_NONE;
    c.w0 = wseq;
    c.u0 = undo_n;
    c.sp0 = spool_n;
    c.pp0 = ppool_n;
    memset(c.lr, 0, sizeof(c.lr));
    memset(c.ls, 0, sizeof(c.ls));
    memset(c.lp, 0, sizeof(c.lp));
    c.lseed = 0;
    /* run_aux's start: no pending this_or_next chain, no error */
    a_flags[1] = 0;
    a_flags[2] = 0;
    NC *prev = cur;
    cur = &c;
    int r = t->fn(&c, np, p);
    cur = prev;
    if (r < 0 && !v_abort) {
        rr_why = c.why;
        if (lg) /* the frame's own writes (a bail may follow a write the bytecode redoes, e.g. s11) */
            undo_to(c.u0, c.sp0, c.pp0);
        return c.bail == 2 ? -2 : -1;
    }
    return r;
}
/* log what the bytecode of t (with all its callees) can change: then it can run inside the log */
static void prelog(const nat_t *t, const int64_t *a, int np) {
    const wset_t *w = t->w;
    (void)a;
    (void)np;
    for (int i = 0; i < 128; i++) {
        if (bit_get(w->regs, i))
            log_w(K_R, i, 0, REG(i));
        if (bit_get(w->sm, i))
            log_sreg(-1, i);
        if (bit_get(w->pm, i))
            log_pos(-1, i);
    }
    if (w->rng)
        log_seed();
    for (int j = 0; j < WSL && w->glob[j] >= 0; j++)
        log_w(K_G, w->glob[j], 0, GLOB(w->glob[j]));
    uint8_t *g = game();
    if (w->fs[0] >= 0) {
        int nf = ld32(g + G_NFACS);
        for (int f = 0; f < nf; f++) {
            uint8_t *fr = fat(g, f);
            for (int j = 0; j < WSL && w->fs[j] >= 0; j++)
                log_w(K_F, f, w->fs[j], vec_get(fr + F_SLOTS, (uint32_t)w->fs[j]));
        }
    }
    if (w->ps[0] >= 0)
        for (int idx = 0; idx < ld32(g + G_PCOUNT); idx++) {
            uint8_t *pp = pat(g, idx);
            if (ld32(pp + P_ACTIVE) != 1)
                continue;
            for (int j = 0; j < WSL && w->ps[j] >= 0; j++)
                log_w(K_P, ld32(pp + P_ID), w->ps[j], pslot(pp, (uint32_t)w->ps[j]));
        }
}
/* call_script op k of this script (engine: param 0 the script, depth > 255 fails) */
static int nscall(NC *c, int k) {
    if (v_abort || c->bail)
        return 0;
    const uint8_t *op = opat(c, k);
    int n = ld32(op + 8);
    int32_t sid = (int32_t)(uint32_t)evalp(c, ld64(op + 16));
    if (sid < 0 || sid >= tab_count || c->depth > 255 || n > 16)
        return 0;
    int64_t a[16];
    int np = n - 1;
    for (int j = 1; j < n; j++)
        a[j - 1] = evalp(c, ld64(op + 16 + 8 * j));
    nat_t *t = nat_sid(sid);
    if (t && pre_ok(t, np)) {
        int r = run_nat(t, sc_blk(tab_scripts, sid), c->ctx, c->depth + 1, np, a);
        if (v_abort)
            return 0;
        if (r >= 0)
            return r;
        /* the callee could not finish exactly; its writes are undone */
        if (lg && !verify && t->w && !t->w->unk) { /* its bytecode runs inside the log */
            prelog(t, a, np);
            if (v_abort)
                return 0;
            t->rer[rr_why]++;
            t->rer_win++;
            wseq++;
            return f_run_aux(sc_blk(tab_scripts, sid), c->ctx, c->depth + 1, &np, a, 0);
        }
        if (can_bail(c)) {
            c->bail = 1;
            c->why = rr_why;
            return 0;
        }
        if (lg) {
            stop(k, rr_why);
            return 0;
        }
        t->bails++; /* hand-written, log off: the callee runs as bytecode (it wrote nothing) */
    }
    if (lg) { /* a bytecode script: not undoable */
        stop(k, W_BYTECODE);
        return 0;
    }
    wseq++;
    return f_run_aux(sc_blk(tab_scripts, sid), c->ctx, c->depth + 1, &np, a, 0);
}

/* ---- verify: what a call changed ---------------------------------------------------------------
 * Compared after both runs: the result, all 128 registers, all globals, all 128 position registers,
 * the random seed, the string registers the script can write (and any the C run wrote), the cells the
 * C run wrote (party / faction slots, party word) and the cells declared below (written by the
 * bytecode on paths the C run may have missed). */
#define DECL_MAX 4096
#define NGLOBMAX 8192
static cell_t decl[DECL_MAX];
static int64_t decl_c[DECL_MAX];
static int ndecl;
static nat_t *v_t;
static int v_res_c;
static uint32_t v_t0, v_c_us;
static int64_t *glob_old, *glob_c; /* NGLOBMAX */
static int nglob_old, nglob_c;
static int64_t regs_old[128], regs_c[128];
static uint8_t *posr_old, *posr_c; /* NPOSR x POS_SZ */
static uint32_t seed_v_old, seed_c, v_smask[4];
static int64_t tres_old, tres_c; /* trigger result */
static char *spool_c;
static uint16_t sc_off[128];

static void decl_push(int kind, int32_t a, int32_t b) {
    if (ndecl < DECL_MAX)
        decl[ndecl++] = (cell_t){ (uint8_t)kind, a, b, 0 };
}
static void decl_add(int kind, int32_t a, int32_t b) { /* a cell the C run wrote, unless declared */
    for (int i = 0; i < ndecl; i++)
        if (decl[i].kind == kind && decl[i].a == a && decl[i].b == b)
            return;
    decl_push(kind, a, b);
}
static int64_t cell_get(const cell_t *d) {
    if (d->kind == K_P) {
        uint8_t *p = pvalid(game(), (uint32_t)d->a);
        return p ? pslot(p, (uint32_t)d->b) : INT64_MIN;
    }
    if (d->kind == K_F) {
        uint8_t *f = fat(game(), d->a);
        return f ? vec_get(f + F_SLOTS, (uint32_t)d->b) : INT64_MIN;
    }
    if (d->kind == K_W) {
        uint8_t *p = pvalid(game(), (uint32_t)d->a);
        return p ? ld32(p + d->b) : INT64_MIN;
    }
    if (d->kind == K_G)
        return GLOB(d->a);
    return REG(d->a);
}
static void declare(const nat_t *t, const int64_t *p) {
    ndecl = 0;
    if (t->fn == n_pcs) {
        decl_push(K_P, (int32_t)p[0], 57);
        decl_push(K_P, (int32_t)p[0], 58);
        decl_push(K_P, (int32_t)p[0], 59);
    } else if (t->fn == n_alarms) {
        int64_t m = GLOB(951);
        int nf = ld32(game() + G_NFACS);
        for (int i = 21; i < 201; i++)
            if (i % 3 == m) {
                decl_push(K_P, i, 55);
                decl_push(K_P, i, 66);
                decl_push(K_P, i, 67);
                for (int f = 0; f < nf; f++)
                    decl_push(K_P, i, 336 + f);
            }
    } else if (t->fn == g_strength)
        decl_push(K_P, (int32_t)p[0], 56);
    else if (t->fn == g_castprosp) /* castles' prosperity */
        for (int i = 43; i < 91; i++)
            decl_push(K_P, i, 50);
    else if (t->fn == g_facstr) {
        decl_push(K_F, (int32_t)p[0], 80);
        decl_push(K_F, (int32_t)p[0], 81);
        decl_push(K_F, (int32_t)p[0], 82);
    }
    if (t->gen) { /* faction slots the generated scripts write: 12 (peace_or_war), 85, 86 (assailability) */
        int nf = ld32(game() + G_NFACS);
        for (int f = 0; f < nf && f < 256; f++) {
            decl_push(K_F, f, 12);
            decl_push(K_F, f, 85);
            decl_push(K_F, f, 86);
        }
    }
}
static int glob_n(void) {
    int n = (int)((ldp(a_basic + B_GLOB + 4) - ldp(a_basic + B_GLOB)) >> 3);
    return n < NGLOBMAX ? n : NGLOBMAX;
}
static int64_t glob_raw(int i) {
    return i < (int)((ldp(a_basic + B_GLOB + 4) - ldp(a_basic + B_GLOB)) >> 3) ? ld64(ldp(a_basic + B_GLOB) + 8 * i) : 0;
}
static void glob_copy(int64_t *dst, int *n) {
    *n = glob_n();
    for (int i = 0; i < *n; i++)
        dst[i] = ld64(ldp(a_basic + B_GLOB) + 8 * i);
}

/* ---- lines ------------------------------------------------------------------------------------- */
static uint32_t ln_t, ln_n, ln_drop, rep_t;
static int line_ok(void) {
    uint32_t now = NOW();
    if (now - ln_t > 60000000u) {
        if (ln_drop)
            LOG("[nscr] %u more mismatch lines not shown in the last minute\n", (unsigned)ln_drop);
        ln_t = now;
        ln_n = ln_drop = 0;
    }
    if (++ln_n > 20) {
        ln_drop++;
        return 0;
    }
    return 1;
}
static void mismatch(const char *what, int64_t cv, int64_t bv) {
    v_t->v_mis++;
    v_t->v_mis_win++;
    if (line_ok())
        LOG("[nscr] MISMATCH %s %s c=%lld bc=%lld\n", v_t->key, what, (long long)cv, (long long)bv);
}

#ifndef NSCR_HOST
#define TIMES_PATH "ux0:data/warband/nativescr_times.txt"
static void times_load(void) {
    char b[1536];
    SceUID fd = sceIoOpen(TIMES_PATH, SCE_O_RDONLY, 0);
    if (fd < 0)
        return;
    int n = sceIoRead(fd, b, sizeof(b) - 1);
    sceIoClose(fd);
    if (n <= 0)
        return;
    b[n] = 0;
    char *s = b;
    while (*s) {
        char key[16];
        unsigned k = 0, v[3] = { 0, 0, 0 };
        while (*s == ' ' || *s == '\n' || *s == '\r')
            s++;
        while (*s && *s != ' ' && k + 1 < sizeof(key))
            key[k++] = *s++;
        key[k] = 0;
        for (int j = 0; j < 3; j++) {
            while (*s == ' ')
                s++;
            while (*s >= '0' && *s <= '9')
                v[j] = v[j] * 10 + (unsigned)(*s++ - '0');
        }
        while (*s && *s != '\n')
            s++;
        for (int i = 0; i < NNAT; i++)
            if (k && !strcmp(key, nat[i].key)) {
                nat[i].f_n = v[0];
                nat[i].f_c = v[1];
                nat[i].f_bc = v[2];
            }
    }
}
static void times_save(void) {
    char b[1536];
    int len = 0;
    for (int i = 0; i < NNAT; i++) {
        nat_t *t = &nat[i];
        uint32_t n = t->vn ? t->vn : t->f_n;
        uint32_t cc = t->vn ? (uint32_t)((uint64_t)t->v_c_us * 100 / t->vn) : t->f_c;
        uint32_t bc = t->vn ? (uint32_t)((uint64_t)t->v_bc_us * 100 / t->vn) : t->f_bc;
        len += SNPRINTF(b + len, sizeof(b) - len, "%s %u %u %u\n", t->key, (unsigned)n, (unsigned)cc, (unsigned)bc);
    }
    SceUID fd = sceIoOpen(TIMES_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd >= 0) {
        sceIoWrite(fd, b, len);
        sceIoClose(fd);
    }
}
#else
static void times_save(void) {
}
#endif

static void why_list(char *b, int sz, const uint32_t *ab) {
    int len = 0;
    b[0] = 0;
    for (int w = 1; w < W_NWHY; w++)
        if (ab[w] && len < sz)
            len += SNPRINTF(b + len, sz - len, "%s%s %u", len ? ", " : "", why_txt[w], (unsigned)ab[w]);
}
static void report(void) {
    uint32_t now = NOW();
    if (now - rep_t < 60000000u)
        return;
    rep_t = now;
    if (pcsb_calls) {
        /* a format variable: the host LOG counts a literal "MISMATCH" in its arguments as a failure */
        static const char chk_fmt[] =
            "[nscr] pcsb: %u calls in init_ai_calculation (%u per call path), [c81chk] pcsb MISMATCH %u / runs %u\n";
        if (pcsb_chk)
            LOG(chk_fmt, (unsigned)pcsb_calls, (unsigned)pcsb_old, (unsigned)pcsb_mis, (unsigned)pcsb_runs);
        else
            LOG("[nscr] pcsb: %u calls in init_ai_calculation from the table, %u per call path\n",
                (unsigned)(pcsb_calls - pcsb_old), (unsigned)pcsb_old);
        pcsb_calls = pcsb_old = pcsb_runs = 0;
    }
    int any = 0;
    for (int i = 0; i < NNAT; i++) {
        nat_t *t = &nat[i];
        if (verify) {
            if (!t->vn_win && !t->v_unv_win)
                continue;
            any = 1;
            LOG("[nscr] %s: %u calls verified (%u mismatches, %u unverifiable) in the last minute; session: %u calls, "
                "C %u ms vs bytecode %u ms (measured in verify mode), %u mismatches\n",
                t->key, (unsigned)t->vn_win, (unsigned)t->v_mis_win, (unsigned)t->v_unv_win, (unsigned)t->vn,
                (unsigned)(t->v_c_us / 1000), (unsigned)(t->v_bc_us / 1000), (unsigned)t->v_mis);
            if (t->v_unv_win) {
                char w[200];
                why_list(w, sizeof(w), t->ab);
                LOG("[nscr] %s: unverifiable so far: %s\n", t->key, w);
            }
            t->vn_win = t->v_mis_win = t->v_unv_win = 0;
        } else {
            if (!t->n_win && !t->ab_win && !t->rer_win)
                continue;
            uint32_t bc100 = t->vn ? (uint32_t)((uint64_t)t->v_bc_us * 100 / t->vn) : t->f_bc;
            if (bc100) {
                uint32_t bc_ms = (uint32_t)((uint64_t)t->n_win * bc100 / 100000);
                uint32_t c_ms = (t->us_win + t->ab_us_win) / 1000;
                LOG("[nscr] %s: %u calls, C %u ms vs bytecode %u ms (measured in verify mode: %u.%02u us a call, %u "
                    "calls), saved ~%d ms in the last minute\n",
                    t->key, (unsigned)t->n_win, (unsigned)c_ms, (unsigned)bc_ms, (unsigned)(bc100 / 100),
                    (unsigned)(bc100 % 100), (unsigned)(t->vn ? t->vn : t->f_n), (int)bc_ms - (int)c_ms);
            } else
                LOG("[nscr] %s: %u calls, C %u ms in the last minute (bytecode time not known: no verify run yet)\n",
                    t->key, (unsigned)t->n_win, (unsigned)((t->us_win + t->ab_us_win) / 1000));
            if (t->ab_win) {
                char w[200];
                why_list(w, sizeof(w), t->ab);
                LOG("[nscr] %s: %u calls in the last minute stopped and ran as bytecode (C time %u ms included above); "
                    "so far: %s\n",
                    t->key, (unsigned)t->ab_win, (unsigned)(t->ab_us_win / 1000), w);
            }
            if (t->rer_win) {
                char w[200];
                why_list(w, sizeof(w), t->rer);
                LOG("[nscr] %s: %u calls from C scripts in the last minute ran as bytecode inside the write log; so "
                    "far: %s\n",
                    t->key, (unsigned)t->rer_win, w);
            }
            if (t->bails)
                LOG("[nscr] %s: %u calls so far ran as bytecode (engine error path: invalid id in the data)\n", t->key,
                    (unsigned)t->bails);
            t->n_win = t->us_win = t->ab_win = t->ab_us_win = t->rer_win = 0;
            any = 1;
        }
    }
    if (any && verify)
        times_save();
}

/* ---- entry ------------------------------------------------------------------------------------- */
static int busy; /* a verified call's bytecode is running: calls inside it stay bytecode */

static void sregs_c_copy(void) { /* the C run's string registers (v_smask) into spool_c; 0 bits that do not fit */
    int n = 0;
    for (int i = 0; i < 128; i++)
        if (bit_get(v_smask, i)) {
            const char *s = f_charp(sreg_at(i));
            int l = s ? (int)strlen(s) : 0;
            if (n + l + 1 > SPOOL) {
                v_smask[i >> 5] &= ~(1u << (i & 31));
                continue;
            }
            if (l)
                memcpy(spool_c + n, s, l);
            spool_c[n + l] = 0;
            sc_off[i] = (uint16_t)n;
            n += l + 1;
        }
}

int nscr_pre(uint8_t *blk, int ctx, int depth, const int *npp, const int64_t *params, int *res) {
    if (!on || busy || lg) /* lg: bytecode run inside a C call's log (its calls stay bytecode) */
        return 0;
    uint8_t *scripts = ldp(a_smgr);
    int count = ld32(a_smgr + 4);
    if (scripts != tab_scripts || count != tab_count)
        module_check(scripts, count);
    static unsigned rep_k;
    if (!(++rep_k & 63))
        report();
    int32_t off = (int32_t)(blk - scripts - SCR_BLK);
    if (off < 0 || off % SCR_SZ || off / SCR_SZ >= count)
        return 0;
    nat_t *t = nat_sid(off / SCR_SZ);
    int np = *npp;
    if (!t || !pre_ok(t, np))
        return 0;
    /* cur: a hand-written script runs without the log (normal mode) and this call comes from a bytecode script it
     * called (process_alarms -> party_set_ai_state -> ... -> troop_get_relation_with_troop and others). A
     * generated script would start the log here and could leave v_abort set when it stops: the outer C
     * run would then stop half done and process_alarms would run again as bytecode (its writes are not
     * logged, twice applied). Such calls stay bytecode. */
    if (t->gen && cur)
        return 0;
    if (!verify) {
        if (t->gen)
            lg_begin();
        else {
            lg = 0;
            v_abort = 0;
        }
        uint32_t t0 = NOW();
        int r = run_nat(t, blk, ctx, depth, np, params);
        if (lg && (r < 0 || v_abort))
            undo_all();
        lg = 0;
        uint32_t us = NOW() - t0;
        if (v_abort || (r < 0 && t->gen)) { /* stopped, undone: the bytecode runs */
            t->ab_win++;
            t->ab_us_win += us;
            t->ab[v_abort ? v_why : rr_why]++;
            return 0;
        }
        if (r < 0) {
            t->bails++;
            return 0;
        }
        *res = r;
        t->n++;
        t->n_win++;
        t->us += us;
        t->us_win += us;
        return 1;
    }
    /* verify: snapshot, C run with its writes logged, its results kept aside, all undone */
    v_t = t;
    declare(t, params);
    memcpy(regs_old, a_basic + B_REGS, sizeof(regs_old));
    memcpy(posr_old, a_basic + B_POSR, NPOSR * POS_SZ);
    memcpy(&seed_v_old, a_seed, 4);
    tres_old = ld64(a_basic + B_TRES);
    glob_copy(glob_old, &nglob_old);
    lg_begin();
    uint32_t t0 = NOW();
    v_res_c = run_nat(t, blk, ctx, depth, np, params);
    v_c_us = NOW() - t0;
    lg = 0;
    if (v_res_c < 0) {
        t->bails++;
        stop(-1, rr_why > W_NONE && rr_why < W_NWHY ? rr_why : W_ERROR); /* uninit reads too, not only errors */
    }
    if (!v_abort) {
        for (int i = 0; i < undo_n; i++)
            if (undo[i].kind == K_P || undo[i].kind == K_F || undo[i].kind == K_W)
                decl_add(undo[i].kind, undo[i].a, undo[i].b);
        for (int i = 0; i < ndecl; i++)
            decl_c[i] = cell_get(&decl[i]);
        memcpy(regs_c, a_basic + B_REGS, sizeof(regs_c));
        memcpy(posr_c, a_basic + B_POSR, NPOSR * POS_SZ);
        memcpy(&seed_c, a_seed, 4);
        tres_c = ld64(a_basic + B_TRES);
        glob_copy(glob_c, &nglob_c);
        v_smask[0] = (uint32_t)t->smask;
        v_smask[1] = (uint32_t)(t->smask >> 32);
        v_smask[2] = v_smask[3] = 0;
        for (int i = 0; i < undo_n; i++)
            if (undo[i].kind == K_S)
                bit_set(v_smask, undo[i].a);
        if (t->fn == n_family || t->fn == n_lady)
            bit_set(v_smask, 11);
        sregs_c_copy();
    }
    undo_all();
    memcpy(a_basic + B_REGS, regs_old, sizeof(regs_old));
    memcpy(a_basic + B_POSR, posr_old, NPOSR * POS_SZ);
    memcpy(a_seed, &seed_v_old, 4);
    st64(a_basic + B_TRES, tres_old);
    for (int i = 0; i < nglob_old && i < glob_n(); i++)
        st64(ldp(a_basic + B_GLOB) + 8 * i, glob_old[i]);
    if (v_abort) {
        t->v_unv++;
        t->v_unv_win++;
        t->ab[v_why]++;
        static uint32_t said_t;
        if (NOW() - said_t > 60000000u) {
            said_t = NOW();
            LOG("[nscr] %s: C run stopped at op %d (%s), bytecode only\n", t->key, v_abort_op, why_txt[v_why]);
        }
        return 0;
    }
    busy = 1;
    v_t0 = NOW();
    return 2;
}

void nscr_post(int bc_res) {
    uint32_t bc_us = NOW() - v_t0;
    busy = 0;
    nat_t *t = v_t;
    t->vn++;
    t->vn_win++;
    t->v_c_us += v_c_us;
    t->v_bc_us += bc_us;
    char w[64];
    if (bc_res != v_res_c)
        mismatch("result", v_res_c, bc_res);
    for (int i = 0; i < ndecl; i++) {
        int64_t b = cell_get(&decl[i]);
        if (b != decl_c[i]) {
            const cell_t *d = &decl[i];
            SNPRINTF(w, sizeof(w), "%s %d %s %d", d->kind == K_F ? "faction" : "party", (int)d->a,
                     d->kind == K_W ? "word +" : "slot", (int)d->b);
            mismatch(w, decl_c[i], b);
        }
    }
    for (int i = 0; i < 128; i++)
        if (REG(i) != regs_c[i]) {
            SNPRINTF(w, sizeof(w), "reg%d", i);
            mismatch(w, regs_c[i], REG(i));
        }
    int ng = glob_n();
    for (int i = 0; i < (ng > nglob_c ? ng : nglob_c); i++) {
        int64_t cv = i < nglob_c ? glob_c[i] : 0, bv = glob_raw(i);
        if (cv != bv) {
            SNPRINTF(w, sizeof(w), "global %d", i);
            mismatch(w, cv, bv);
        }
    }
    for (int i = 0; i < NPOSR; i++)
        if (memcmp(posr_c + i * POS_SZ, a_basic + B_POSR + i * POS_SZ, POS_SZ)) {
            SNPRINTF(w, sizeof(w), "pos%d (bytes)", i);
            mismatch(w, 0, 0);
        }
    uint32_t sd;
    memcpy(&sd, a_seed, 4);
    if (sd != seed_c)
        mismatch("random seed", seed_c, sd);
    if (ld64(a_basic + B_TRES) != tres_c)
        mismatch("trigger result", tres_c, ld64(a_basic + B_TRES));
    for (int i = 0; i < 128; i++)
        if (bit_get(v_smask, i)) {
            const char *s = f_charp(sreg_at(i));
            if (strcmp(spool_c + sc_off[i], s ? s : "")) {
                SNPRINTF(w, sizeof(w), "s%d (length)", i);
                mismatch(w, (int64_t)strlen(spool_c + sc_off[i]), s ? (int64_t)strlen(s) : -1);
                if (line_ok())
                    LOG("[nscr]   s%d c=\"%.200s\" bc=\"%.200s\"\n", i, spool_c + sc_off[i], s ? s : "");
            }
        }
}

static int bufs(void) { /* 0: no memory */
    if (!undo)
        undo = malloc(UNDO_MAX * sizeof(cell_t));
    if (!spool)
        spool = malloc(SPOOL);
    if (!ppool)
        ppool = malloc(PPOOL * POS_SZ);
    if (verify) {
        if (!glob_old)
            glob_old = malloc(NGLOBMAX * sizeof(int64_t));
        if (!glob_c)
            glob_c = malloc(NGLOBMAX * sizeof(int64_t));
        if (!posr_old)
            posr_old = malloc(NPOSR * POS_SZ);
        if (!posr_c)
            posr_c = malloc(NPOSR * POS_SZ);
        if (!spool_c)
            spool_c = malloc(SPOOL);
        if (!glob_old || !glob_c || !posr_old || !posr_c || !spool_c)
            return 0;
    }
    return undo && spool && ppool;
}

#ifdef NSCR_HOST
void nscr_host_setup(uint8_t *cur_game_var, uint8_t *basic, uint8_t *smgr, uint8_t *flags, uint8_t *seed, void *run_op,
                     void *run_aux, void *ensure, void *charp, void *sassign, int verify_on, const char *off_key) {
    a_cur_game = cur_game_var;
    a_basic = basic;
    a_smgr = smgr;
    a_flags = flags;
    a_seed = seed;
    f_run_op = (run_op_t)run_op;
    f_run_aux = (run_aux_t)run_aux;
    f_ensure = (ensure_t)ensure;
    f_charp = (charp_t)charp;
    f_sassign = (sassign_t)sassign;
    verify = verify_on;
    for (int i = 0; i < NNAT; i++)
        nat[i].off = off_key && !strcmp(off_key, nat[i].key);
    nat_fixup();
    pcsb_off = off_key && !strcmp(off_key, "pcsb");
    pcsb_chk = getenv("NSCR_PCSBCHK") != NULL;
    bufs();
    tab_scripts = NULL;
    tab_count = 0;
    on = 1;
}
void nscr_host_report(void) {
    rep_t = NOW() - 60000001u;
    report();
}
#else
void nscr_init(int hooked) {
    if (port_flag("nonativescr")) {
        LOG("[nscr] native module scripts off (nonativescr)\n");
        return;
    }
    const uint32_t *t = (const uint32_t *)so_mod.text_base;
    /* call_script in run_aux and the engine code the layout above comes from, word for word */
    static const struct {
        uint32_t off, word;
    } chk[] = {
        { 0x1ae1b8, 0xEBFFFD65 }, /* bl Statement_block::run_aux (call_script) */
        { 0x1ae158, 0xE3A02F4D }, /* mov r2, #308 (script size) */
        { 0x1ae17c, 0xE2807098 }, /* add r7, r0, #152 (script's block) */
        { 0x1ae168, 0xE58A2099 }, /* str r2, [sl, #153] (param count - 1) */
        { 0x1ad9e8, 0xEB000346 }, /* run_aux: bl run_op */
        { 0x1ae750, 0xEBFE9BA2 }, /* run_op: bl Operation::run */
        { 0x155838, 0x00002670 }, /* jump table entry for opcode 30 */
        { 0x15ecec, 0xE3003FC8 }, /* troop size 4040 */
        { 0x15ecf8, 0xE5920FB8 }, /* troop slots +4024 */
        { 0x192a00, 0xE3052D10 }, /* party size 23824 */
        { 0x192a08, 0xE3052380 }, /* party slots +21376 */
        { 0x182a3c, 0xE59001F0 }, /* party faction +496 */
        { 0x181f20, 0xE5900264 }, /* troop faction +612 */
        { 0x16af70, 0xE5901248 }, /* troop flags +584 */
        { 0x1919ec, 0xE3003C9C }, /* faction size 3228 */
        { 0x191a04, 0xED901A4B }, /* relation +300 */
        { 0x15ee78, 0xE5920348 }, /* faction slots +840 */
        { 0x191c70, 0xED900A4C }, /* party position +304 */
        { 0x191cac, 0xEBFAFE81 }, /* bl sqrtf */
        { 0x18352c, 0xE3041380 }, /* hours game+0x14380 */
        { 0x1adddc, 0xE3520001 }, /* try_for_parties start: pool count */
        { 0x155244, 0xE3A01000 }, /* set_param */
        /* party stacks */
        { 0x170568, 0xE5927244 }, /* party_get_num_companion_stacks: stack count +580 */
        { 0x170574, 0xE5920238 }, /* stacks +568 */
        { 0x170580, 0xE7D23280 }, /* ldrb flags (stack + 8), 32-byte stacks */
        { 0x170970, 0xE5900004 }, /* party_stack_get_troop_id: +4 */
        { 0x170bd8, 0xE790028A }, /* party_stack_get_size: +0 */
        { 0x170e40, 0xE5900010 }, /* party_stack_get_num_wounded: +16 */
        { 0x181e1c, 0xE59002C8 }, /* store_character_level: troop +712 */
        { 0x16afd8, 0xE5D00248 }, /* troop_is_hero: flags byte +584 */
        { 0x16afdc, 0xE2000010 }, /* & 0x10 */
        { 0x15e754, 0xE2850FD2 }, /* faction_set_slot: slots +840 */
        { 0x191048, 0xE30473FD }, /* store_random_in_range: seed * 214013 */
        { 0x191060, 0xE0223792 }, /* mla (seed) */
        { 0x16e7ec, 0xE081830A }, /* party_get_position: 64-byte position registers */
        { 0x16e800, 0xE5881C18 }, /* at basic_game + 0xc18 */
        { 0x18d0b8, 0xED800AC0 }, /* 1639: party float +768 */
        /* companions/prisoners count, attached party, trigger result, skill modifier */
        { 0x155838 + 4 * (1631 - 30), 0x00002518 }, /* jump table: 1631 -> 0x157d50 */
        { 0x155838 + 4 * (1632 - 30), 0x00002518 }, /* 1632 -> 0x157d50 */
        { 0x157da4, 0xE35B0E66 }, /* cmp fp, #1632 (prisoners flag) */
        { 0x157db0, 0xEB013DAC }, /* bl Game::count_troops_in_party */
        { 0x1a75e4, 0xE5900244 }, /* stack count +580 */
        { 0x1a76b4, 0xE5900004 }, /* stack troop +4 */
        { 0x1a77c0, 0xE5D00008 }, /* ldrb flags +8 */
        { 0x1a7920, 0xE7900284 }, /* stack size +0, 32-byte stacks */
        { 0x155838 + 4 * (1694 - 30), 0x0001E218 }, /* 1694 -> 0x173a50 */
        { 0x173b60, 0xE5901264 }, /* party_get_attached_to: +612 */
        { 0x155838 + 4 * (2075 - 30), 0x0002A890 }, /* 2075 -> 0x1800c8 */
        { 0x1800e0, 0xE5801770 }, /* set_trigger_result: [basic_game + 1904] */
        { 0x70840, 0xEB04F3C3 },  /* Game::troop_get_skill_level: bl run_aux (game_get_skill_modifier_for_troop) */
        { 0x70854, 0xE5900770 },  /* reads the trigger result back */
    };
    unsigned bad = 0;
    for (unsigned k = 0; k < sizeof(chk) / sizeof(chk[0]) && !bad; k++)
        if (t[chk[k].off / 4] != chk[k].word)
            bad = k + 1;
    a_cur_game = (uint8_t *)so_symbol(&so_mod, "cur_game");
    a_basic = (uint8_t *)so_symbol(&so_mod, "basic_game");
    a_smgr = (uint8_t *)so_symbol(&so_mod, "script_manager");
    a_seed = (uint8_t *)so_symbol(&so_mod, "vc_rand_seed");
    uint8_t *cbn = (uint8_t *)so_symbol(&so_mod, "current_block_no");
    a_flags = cbn ? cbn + 4 : NULL; /* 0x3d9e38: +1 this_or_next chain, +2 error */
    f_ensure = (ensure_t)so_symbol(&so_mod, "_ZN11Custom_data11ensure_sizeERKi");
    f_charp = (charp_t)so_symbol(&so_mod, "_ZNK9rglString6char_pEv");
    f_sassign = (sassign_t)so_symbol(&so_mod, "_ZN9rglStringaSEPKc");
    f_run_op = (run_op_t)(so_mod.text_base + 0x1ae708);  /* (strigspread.c profile hook, if on) */
    f_run_aux = (run_aux_t)(so_mod.text_base + 0x1ad754); /* through perfgame2.c's hook */
    const char *why = NULL;
    if (bad) {
        static char w[64];
        sceClibSnprintf(w, sizeof(w), "%06X is %08X, expected %08X", (unsigned)chk[bad - 1].off,
                        (unsigned)t[chk[bad - 1].off / 4], (unsigned)chk[bad - 1].word);
        why = w;
    } else if (!hooked)
        why = "run_aux not hooked";
    else if (!a_cur_game || !a_basic || !a_smgr || !a_flags || !a_seed || !f_ensure || !f_charp || !f_sassign)
        why = "engine symbols missing";
    if (why) {
        LOG("[nscr] native module scripts off: %s\n", why);
        return;
    }
    verify = port_flag("nativescr_verify");
    if (!bufs()) {
        LOG("[nscr] native module scripts off: no memory for the write log\n");
        return;
    }
    char b[700];
    int len = 0, n = 0;
    for (int i = 0; i < NNAT; i++) {
        char sw[40];
        sceClibSnprintf(sw, sizeof(sw), "nonativescr_%s", nat[i].key);
        nat[i].off = port_flag(sw);
        if (!nat[i].off)
            n++;
        len += sceClibSnprintf(b + len, sizeof(b) - len, " %s%s", nat[i].key, nat[i].off ? " (off)" : "");
    }
    nat_fixup();
    pcsb_off = port_flag("nonativescr_pcsb");
#ifndef WARBAND_RELEASE
    pcsb_chk = port_flag("pcsbchk");
#endif
    len += sceClibSnprintf(b + len, sizeof(b) - len, "; C81 pcs table in init %s%s", pcsb_off ? "off" : "on",
                           pcsb_chk ? " + pcsbchk" : "");
    times_load();
    nscr_ret_call = so_mod.text_base + 0x1ae1bc;
    nscr_ret_game = so_mod.text_base + 0x70844; /* the engine's call of game_get_skill_modifier_for_troop */
    on = n > 0;
    LOG("[nscr] native module scripts %s:%s; %s (switches nonativescr, nonativescr_<key>, nativescr_verify); the "
        "module's scripts are checked at the first call\n",
        on ? "on" : "all off", b, verify ? "VERIFY mode: C and bytecode both run, bytecode result kept" : "normal mode");
}
#endif
