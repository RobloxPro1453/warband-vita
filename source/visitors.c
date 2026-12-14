/* Lazy visitor records.
 *
 * Game::load_module_data builds one Site per scene (~554 in Native) and
 * Site::Site constructs 128 Visitor_rec in each, at Site+0x3A0, 0x7C apart.
 * A Visitor_rec is three std::deque<int> (+0x00 troop, +0x28 team, +0x50
 * group; 40 bytes each) plus an int at +0x78. Every empty deque already holds
 * a 32 B map and a 512 B node: ~118 MB for all scenes, more than the Vita
 * heap can spare. Only a few sites ever get visitors.
 *
 * Site::Site is patched to zero Site+0x3A0..+0x41A0 instead of constructing
 * the records. A site's records are constructed (the engine's own
 * Visitor_rec::Visitor_rec on each of the 128 slots) the first time code that
 * is not safe on zeroed deques can reach them. Every accessor in the engine,
 * from a full scan of the binary:
 *
 *   zero-safe, left alone:
 *     Site::~Site / Visitor_rec::~Visitor_rec (skip a deque whose map is NULL),
 *     the pop-until-empty loops in Site::Site, Site::read,
 *     Mission::setup_battle_scene and op 1262 reset_visitors (start.cur ==
 *     finish.cur == 0 ends them at once; 1262 also stores +0x78, which the
 *     constructor does not touch), Game::load_module_data and
 *     Game::end_active_game (destroy only).
 *   materialized first:
 *     Mission::tick_entries, Mission::pump_number_to_entry (deque0 size,
 *       which is -128 on a zeroed deque), Mission::get_entry_troop (back and
 *       pop_back on all three deques): site = Mission+0xB3D4.
 *     Meta_mission::setup_conversation: hard-coded Site[1]. It rebuilds
 *       deque0 of every record by itself but pushes into deques 1 and 2.
 *     Operation::run ops 1263 set_visitor, 1264 set_visitors,
 *       1265 add_visitors_to_current_scene: site = the visitor-site global
 *       written by op 1261 modify_visitors_at_site. The case bodies start with
 *       pc-relative loads, so their jump-table entries are pointed at stubs.
 *   not touched at all: savegames (Game::save_state / load_state walk all
 *     sites but only for the slot vector at +0x4408), multiplayer map code,
 *     every other Site user. There is no Site copy or assignment.
 *
 * Marker: record 0's deque2 map (Site+0x3F0). Only the Visitor_rec
 * constructor creates it (setup_conversation builds deque0 only) and nothing
 * sets it back to NULL before ~Site. A reloaded module gets a new, zeroed
 * array, so no side table is needed.
 *
 * All engine logic that reaches these paths runs on the engine thread, so
 * there is no lock.
 */
#include <kubridge.h>
#include <psp2/kernel/clib.h>
#include <so_util/so_util.h>
#include <stdint.h>
#include <string.h>
#include "loadprof.h"

extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);

#ifdef VITA3K_BUILD
#define kuKernelCpuUnrestrictedMemcpy(d, s, n) sceClibMemcpy((d), (s), (n))
#endif

#define SITE_SIZE     0x44A8
#define VIS_OFF       0x3A0
#define REC_SIZE      0x7C
#define REC_N         128
#define DQ_SIZE       0x28
#define MARK_OFF      (VIS_OFF + 2 * DQ_SIZE)   /* record 0, deque2 _M_map */
#define GAME_SITES    0x14128                   /* Site *, new[] array */
#define GAME_NSITES   0x1412C
#define MISSION_SITE  0xB3D4

/* Engine offsets (text and data share the load address). */
#define F_SITE_CTOR     0x316F18
#define F_VIS_CTOR      0x3170F4
#define F_TICK_ENTRIES  0x0E4B50
#define F_PUMP_ENTRY    0x0E483C
#define F_ENTRY_TROOP   0x110364
#define F_SETUP_CONV    0x276D4C
#define OP_TABLE        0x155838                  /* target = table + entry */
#define OP_ENTRY(op)    (OP_TABLE + ((op) - 30) * 4)
#define VIS_SITE_VAR    0x3D9E40                  /* .bss, written by op 1261 */

static void (*visitor_ctor)(uint8_t *rec);
static void (*engine_delete)(void *p);
static uint8_t **cur_game_p;
static volatile int *vis_site_p;
static unsigned n_materialized, n_partial;

/* Site idx of the current game, or NULL. Bounded by the new[] cookie
 * (element size, count) in front of the array: every element of it went
 * through Site::Site. */
static uint8_t *site_at(int idx) {
    uint8_t *game = *cur_game_p;
    if (!game || idx < 0)
        return NULL;
    uint8_t *arr = *(uint8_t **)(game + GAME_SITES);
    if (!arr)
        return NULL;
    int n = ((int *)arr)[-1];
    if (((int *)arr)[-2] != SITE_SIZE) {
        static int warned;
        if (!warned++)
            sceClibPrintf("[vis] site array cookie mismatch: %08X %08X\n", ((int *)arr)[-2], n);
        n = *(int *)(game + GAME_NSITES);
    }
    return idx < n ? arr + idx * SITE_SIZE : NULL;
}

/* Frees what Visitor_rec::Visitor_rec allocated for one deque: nodes from
 * start.node to finish.node, then the map (as ~Visitor_rec does). */
static void deque_free(uint8_t *d) {
    void **first = *(void ***)(d + 0x14), **last = *(void ***)(d + 0x24);
    for (void **n = first; n <= last; n++)
        engine_delete(*n);
    engine_delete(*(void **)d);
}

/* Constructs one record. A deque that some path already built (only
 * setup_conversation could build deque0, and it is hooked to materialize
 * first) is kept: the constructor's fresh copy of it is freed again. */
static void rec_build(uint8_t *rec) {
    uint8_t keep[2][DQ_SIZE];
    int had[2];
    for (int j = 0; j < 2; j++) {
        had[j] = *(uint32_t *)(rec + j * DQ_SIZE) != 0;
        if (had[j])
            memcpy(keep[j], rec + j * DQ_SIZE, DQ_SIZE);
    }
    visitor_ctor(rec);
    for (int j = 0; j < 2; j++) {
        if (had[j]) {
            deque_free(rec + j * DQ_SIZE);
            memcpy(rec + j * DQ_SIZE, keep[j], DQ_SIZE);
            n_partial++;
        }
    }
}

static void vis_materialize(uint8_t *site, int idx) {
    if (*(uint32_t *)(site + MARK_OFF))
        return;
    unsigned partial = n_partial;
    /* Record 0 last: its deque2 map is the marker. */
    for (int i = REC_N - 1; i >= 0; i--) {
        uint8_t *rec = site + VIS_OFF + i * REC_SIZE;
        if (!*(uint32_t *)(rec + 2 * DQ_SIZE))
            rec_build(rec);
    }
    n_materialized++;
    if (n_materialized <= 64 || !(n_materialized & 255))
        sceClibPrintf("[vis] materialize site %d (%u sites)\n", idx, n_materialized);
    if (n_partial != partial)
        sceClibPrintf("[vis] site %d had %u partly built records\n", idx, n_partial - partial);
}

static void vis_need(int idx) {
    uint8_t *site = site_at(idx);
    if (site && !*(uint32_t *)(site + MARK_OFF))
        vis_materialize(site, idx);
}

/* ---- Mission side: site = Mission+0xB3D4 -------------------------------- */

/* [load] line (warband.c): the mission site's scene id ("scn_..."; Site::read fills the
 * rglString at +0x20 first, its buffer pointer is at +0x24), or NULL. *idx = the site index. */
const char *vis_mission_site_id(const void *mission, int *idx) {
    *idx = -1;
    if (!mission || !cur_game_p)
        return NULL;
    *idx = *(const int *)((const uint8_t *)mission + MISSION_SITE);
    uint8_t *site = site_at(*idx);
    return site ? *(const char **)(site + 0x24) : NULL;
}

static int (*tick_entries_orig)(uint8_t *mission);
static int tick_entries_hook(uint8_t *mission) {
    int lp_t = lp_enter(LPB_TICKENT); /* [loadprof] */
    vis_need(*(int *)(mission + MISSION_SITE));
    int r = tick_entries_orig(mission);
    lp_leave(lp_t);
    return r;
}

static int (*pump_entry_orig)(uint8_t *mission, int entry, int n);
static int pump_entry_hook(uint8_t *mission, int entry, int n) {
    int lp_t = lp_enter(LPB_PUMP); /* [loadprof] */
    vis_need(*(int *)(mission + MISSION_SITE));
    int r = pump_entry_orig(mission, entry, n);
    lp_leave(lp_t);
    return r;
}

/* Mission::get_entry_troop(int, int&, int&, int&, int&, int&, int&); the only
 * caller ignores the return value. */
static void (*entry_troop_orig)(uint8_t *mission, int entry, int *a, int *b, int *c, int *d, int *e, int *f);
static void entry_troop_hook(uint8_t *mission, int entry, int *a, int *b, int *c, int *d, int *e, int *f) {
    vis_need(*(int *)(mission + MISSION_SITE));
    entry_troop_orig(mission, entry, a, b, c, d, e, f);
}

/* Meta_mission::setup_conversation(int, int, int, int): r0 plus four ints,
 * the last on the stack. Works on Site[1]. */
static int (*setup_conv_orig)(void *self, int a, int b, int c, int d);
static int setup_conv_hook(void *self, int a, int b, int c, int d) {
    vis_need(1);
    return setup_conv_orig(self, a, b, c, d);
}

/* ---- Operation::run ops 1263-1265 ---------------------------------------- */
/* The dispatch is "ldr r7, [r7, r1]; add pc, r7, r1" with r1 = table. A stub
 * keeps every register, the flags and FPSCR (lr is a frame base in the case
 * bodies), materializes the visitor site and jumps to the original case. */

static uintptr_t op_target[3];

uintptr_t warband_vis_op_enter(unsigned k) __attribute__((noinline));
uintptr_t warband_vis_op_enter(unsigned k) {
    vis_need(*vis_site_p);
    return op_target[k];
}

#define OP_STUB(name, k)                                                       \
    __attribute__((naked, target("arm"))) static void name(void) {             \
        __asm__ volatile(                                                      \
            "sub sp, sp, #4\n\t"            /* slot for the jump target */     \
            "push {r0-r6, r12, lr}\n\t"                                        \
            "mrs r4, apsr\n\t"                                                 \
            "vmrs r5, fpscr\n\t"                                               \
            "mov r6, sp\n\t"                                                   \
            "bic sp, sp, #7\n\t"                                               \
            "vpush {d0-d7}\n\t"                                                \
            "vpush {d16-d31}\n\t"                                              \
            "mov r0, #" #k "\n\t"                                              \
            "ldr r12, 1f\n\t"                                                  \
            "blx r12\n\t"                                                      \
            "vpop {d16-d31}\n\t"                                               \
            "vpop {d0-d7}\n\t"                                                 \
            "mov sp, r6\n\t"                                                   \
            "str r0, [sp, #36]\n\t"                                            \
            "vmsr fpscr, r5\n\t"                                               \
            "msr apsr_nzcvq, r4\n\t"                                           \
            "pop {r0-r6, r12, lr}\n\t"                                         \
            "ldr pc, [sp], #4\n\t"                                             \
            "1: .word warband_vis_op_enter\n");                                \
    }

OP_STUB(op_stub_1263, 0)
OP_STUB(op_stub_1264, 1)
OP_STUB(op_stub_1265, 2)

/* ---- Install -------------------------------------------------------------- */

typedef struct {
    uint32_t off, want;
} word_chk;

static const word_chk checks[] = {
    /* Site::Site: d8 = 0, then the Visitor_rec loop over +0x3A0..+0x41A0. */
    { 0x316F64, 0xF2808010 },  /* vmov.i32 d8, #0 */
    { 0x316F74, 0xE0880004 },  /* add r0, r8, r4 */
    { 0x316F78, 0xE2800E3A },  /* add r0, r0, #0x3A0 */
    { 0x316F7C, 0xEB00005C },  /* bl Visitor_rec::Visitor_rec */
    { 0x316F80, 0xE284407C },  /* add r4, r4, #0x7C */
    { 0x316F84, 0xE3540C3E },  /* cmp r4, #0x3E00 */
    { 0x316F88, 0x1AFFFFF9 },  /* bne 0x316F74 */
    { 0x317034, 0xED858B4E },  /* vstr d8, [r5, #0x138]: d8 still 0 after the loop */
    /* Operation::run dispatch and the three case entries. */
    { 0x155824, 0xE7977001 },  /* ldr r7, [r7, r1] */
    { 0x155834, 0xE087F001 },  /* add pc, r7, r1 */
    { OP_ENTRY(1263), 0x000145CC },
    { OP_ENTRY(1264), 0x00014650 },
    { OP_ENTRY(1265), 0x0001470C },
    /* Op 1261 stores the visitor site to GOT(0x3D7128) + 0x2D10 + 8. */
    { 0x169D94, 0xE5810008 },  /* str r0, [r1, #8] */
    { 0x16AD54, 0x0026D394 },  /* 0x169D94 + this = GOT */
    { 0x16AD58, 0x00002D10 },
    /* Mission site index field used by the hooked functions. */
    { 0x0E4BA8, 0xE30B13D4 },  /* tick_entries: movw r1, #0xB3D4 */
    { 0x0E48C4, 0xE30B23D4 },  /* pump_number_to_entry: movw r2, #0xB3D4 */
    { 0x110408, 0xE30B13D4 },  /* get_entry_troop: movw r1, #0xB3D4 */
    /* Visitor_rec::~Visitor_rec skips a NULL map (zeroed records). */
    { 0x1AFD78, 0xE3500000 }, { 0x1AFD7C, 0x0A00000B },
    { 0x1AFDB4, 0xE3500000 }, { 0x1AFDB8, 0x0A00000B },
    { 0x1AFDF0, 0xE3500000 }, { 0x1AFDF4, 0x0A00000B },
};

typedef struct {
    const char *sym;
    uint32_t off;
    uint32_t ex[2];
    uintptr_t hook;
    void *orig;                /* where the trampoline goes */
} hook_def;

static void put32(uintptr_t addr, uint32_t v) {
    kuKernelCpuUnrestrictedMemcpy((void *)addr, &v, 4);
}

static int sym_is(const char *sym, uint32_t off) {
    uintptr_t a = so_symbol(&so_mod, sym);
    if (a != so_mod.text_base + off) {
        sceClibPrintf("[vis] mismatch at %s: %08X, want %08X\n", sym,
                      a ? (unsigned)(a - so_mod.text_base) : 0u, off);
        return 0;
    }
    return 1;
}

/* Called once from so_patch, before the engine runs. All or nothing: every
 * word is checked before anything is written, and Site::Site is patched last,
 * so a failure leaves the engine constructing all records as before (the
 * hooks then always find sites built). */
void visitors_patch(void) {
    const uintptr_t base = so_mod.text_base;
    hook_def hooks[] = {
        { "_ZN7Mission12tick_entriesEv", F_TICK_ENTRIES, { 0xE92D4FF0, 0xE24DD01C },
          (uintptr_t)&tick_entries_hook, &tick_entries_orig },
        { "_ZN7Mission20pump_number_to_entryEii", F_PUMP_ENTRY, { 0xE92D47F0, 0xED2D8B02 },
          (uintptr_t)&pump_entry_hook, &pump_entry_orig },
        { "_ZN7Mission15get_entry_troopEiRiS0_S0_S0_S0_S0_", F_ENTRY_TROOP, { 0xE92D4FF0, 0xED2D8B06 },
          (uintptr_t)&entry_troop_hook, &entry_troop_orig },
        { "_ZN12Meta_mission18setup_conversationEiiii", F_SETUP_CONV, { 0xE92D4FF0, 0xE24DD03C },
          (uintptr_t)&setup_conv_hook, &setup_conv_orig },
    };
    const int n_hooks = sizeof(hooks) / sizeof(hooks[0]);
    static void (*const stubs[3])(void) = { op_stub_1263, op_stub_1264, op_stub_1265 };
    static const int ops[3] = { 1263, 1264, 1265 };

    int ok = sym_is("_ZN4SiteC2Ev", F_SITE_CTOR) && sym_is("_ZN11Visitor_recC2Ev", F_VIS_CTOR) &&
             sym_is("_ZN9Operation3runEPxRKiRi", 0x1555E0);
    for (int i = 0; ok && i < n_hooks; i++)
        ok = sym_is(hooks[i].sym, hooks[i].off);
    for (unsigned i = 0; ok && i < sizeof(checks) / sizeof(checks[0]); i++) {
        uint32_t have = *(uint32_t *)(base + checks[i].off);
        if (have != checks[i].want) {
            sceClibPrintf("[vis] mismatch at %08X: %08X, want %08X\n", checks[i].off, have, checks[i].want);
            ok = 0;
        }
    }
    for (int i = 0; ok && i < n_hooks; i++) {
        const uint32_t *p = (const uint32_t *)(base + hooks[i].off);
        if (p[0] != hooks[i].ex[0] || p[1] != hooks[i].ex[1]) {
            sceClibPrintf("[vis] mismatch at %08X: %08X %08X\n", hooks[i].off, p[0], p[1]);
            ok = 0;
        }
    }
    for (int i = 0; ok && i < 3; i++) {
        if ((uintptr_t)stubs[i] & 3) {
            sceClibPrintf("[vis] mismatch at op stub %d: not ARM (%p)\n", ops[i], stubs[i]);
            ok = 0;
        }
    }
    uintptr_t cg = so_symbol(&so_mod, "cur_game");
    uintptr_t del = so_symbol(&so_mod, "_ZdlPv");
    if (ok && (!cg || !del)) {
        sceClibPrintf("[vis] mismatch at symbols: cur_game %08X, _ZdlPv %08X\n", cg, del);
        ok = 0;
    }
    if (ok && so_mod.patch_head + 16 * n_hooks > so_mod.patch_base + so_mod.patch_size) {
        sceClibPrintf("[vis] patch arena full\n");
        ok = 0;
    }
    if (!ok) {
        sceClibPrintf("[vis] lazy visitors off\n");
        return;
    }

    visitor_ctor = (void *)(base + F_VIS_CTOR);
    engine_delete = (void *)del;
    cur_game_p = (uint8_t **)cg;
    vis_site_p = (volatile int *)(so_mod.load_addr + VIS_SITE_VAR);

    for (int i = 0; i < n_hooks; i++) {
        uintptr_t t = make_trampoline(base + hooks[i].off, hooks[i].hook, hooks[i].ex);
        if (!t) {
            /* Not reached (checked above). Hooks already in place only
             * materialize, which is a no-op while Site::Site builds all. */
            sceClibPrintf("[vis] hook failed: %s, lazy visitors off\n", hooks[i].sym);
            return;
        }
        *(uintptr_t *)hooks[i].orig = t;
    }
    for (int i = 0; i < 3; i++) {
        uintptr_t entry = base + OP_ENTRY(ops[i]);
        op_target[i] = base + OP_TABLE + *(uint32_t *)entry;
        put32(entry, (uint32_t)((uintptr_t)stubs[i] - (base + OP_TABLE)));
    }
    /* Site::Site: "bl Visitor_rec; add r4, #0x7C" -> "vstr d8, [r0]; add r4, #8":
     * the loop stores the zero d8 over +0x3A0..+0x41A0 (0x3E00 / 8 steps). r4
     * is reloaded at 0x316FA0 and d8 stays 0 for its later use. */
    put32(base + 0x316F7C, 0xED808B00);
    put32(base + 0x316F80, 0xE2844008);
    sceClibPrintf("[vis] lazy visitors on (%d hooks)\n", n_hooks + 3 + 1);
}
