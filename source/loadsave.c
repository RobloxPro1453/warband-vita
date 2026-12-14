/*
 * loadsave.c - Load Game: Cross or a tap on a save box loads that save at once (load mode only).
 *
 * Load_save_window (Game_windows 16, the same object for Load and Save; mb_full.dis, 2026-12-12):
 *   +0xd40 byte  1 = save mode (activate 0x299d18..0x299d34: opener id == 5), 0 = load. Only
 *                activate writes it. Save mode goes to the engine untouched.
 *   +0x140       rglWidget_gamepad_controller, +0 = focused widget
 *   +0x2d8 + i*0x130  save record i: word +0 != 0 = save exists; bytes +0xc/+0xd/+0xe != 0 =
 *                the engine refuses to load it (0x29ac24..0x29ac58)
 *   +0xc70       rglSimple_button *[9] save boxes; in load mode only boxes with a save exist
 *                (0x299d90..0x299dc8). Toggle buttons (+0x2d4 = 1, 0x29bd18): their click
 *                (0x10000 in widget +0xd8) is added on mouse DOWN (0x13a83c..0x13a898).
 *   +0xc94 Load/Save button, +0xc98 Cancel, +0xc9c Delete, +0xca4 selected box (-1 none),
 *   +0xca8 Delete yes/no result (-1 none, 0 yes, 1 no).
 * rglWindow_manager::tick (0x258948) runs before the window's check (0x258a90) and turns a touch
 * (rgl_keys +0xc05 set, 0x25e138) or a Cross press/release (rgl_keys cur[96] +0x180, prev +0x580;
 * 0x25e2c4..0x25e3d0) into mouse down/up on the widgets, so a box click is in its +0xd8 when
 * check() starts. check() 0x29aa38: box loop (0x29aa7c) sets ca4 = clicked box; then the Load
 * button's click (0x29ab1c) in load mode loads ca4 inline (0x29b128 -> set_active_window(3)
 * 0x29b260), which deactivates this window and frees its widgets inside check().
 * Fix, before the original check only (nothing touches the window afterwards):
 *   - tap on a loadable box: add the same click to the Load button -> engine's own Load path;
 *   - Cross on a loadable box: the engine selects it now; the Load click is added when Cross is
 *     up in both key frames (its mouse-up already went to this window) and the box is still
 *     selected and focused, so the release never reaches the next screen;
 *   - Square on the focused box: select it as the box loop does, without loading, so Delete and
 *     the Load button work as before. Focus moves never change the selection: the delete prompt
 *     ("ui_confirm_delete_game") does not name the save.
 * No load while a Delete "yes" waits (+0xca8 == 0): the engine deletes in that check.
 * Hook checks the prologue first and stays off (one log line) on a mismatch.
 */
#include <stdint.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <so_util/so_util.h>

extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);

#define LS_FOCUS       0x140   /* controller +0: focused widget */
#define LS_REC         0x2d8
#define LS_REC_SZ      0x130
#define LS_REC_BAD     0x0c    /* 3 bytes: +0x2e4..+0x2e6 of the window */
#define LS_BOX         0xc70
#define LS_NBOX        9
#define LS_LOAD        0xc94
#define LS_DELETE      0xc9c
#define LS_CANCEL      0xc98
#define LS_SEL         0xca4
#define LS_DELRES      0xca8
#define LS_SAVEMODE    0xd40
#define WD_EV          0xd8
#define EV_CLICK       0x10000u
#define VT_SET_VALUE_I 0x44
#define VT_ADD_EVENT   0x60
#define VT_DISABLE     0xe4
#define VT_UNDISABLE   0xe8
#define K_CROSS        0x180   /* rgl_keys cur[96] BUTTON_A */
#define K_SQUARE       0x18c   /* rgl_keys cur[99] BUTTON_X */
#define K_PREV         0x400   /* prev frame copy (rglKeys::tick 0x25e92c) */

static uint8_t *keys;
static void (*check_orig)(uint8_t *w, float dt);
static uint8_t *pend_w;        /* Cross went down on box pend_box of this window */
static int pend_box = -1;

static void vcall1(uint8_t *o, int off, uint32_t a) { ((void (*)(void *, uint32_t))(*(void ***)o)[off / 4])(o, a); }
static void vcall0(uint8_t *o, int off) { ((void (*)(void *))(*(void ***)o)[off / 4])(o); }
static uint8_t *box(uint8_t *w, int i) { return ((uint8_t **)(w + LS_BOX))[i]; }
static uint8_t *rec(uint8_t *w, int i) { return w + LS_REC + i * LS_REC_SZ; }
static int ival(const uint8_t *p, int off) { return *(const int *)(p + off); }
static int held(int k) { return ival(keys, k) || ival(keys, k + K_PREV); }

static int loadable(uint8_t *w, int i) {
    uint8_t *r = rec(w, i);
    return box(w, i) && *(uint32_t *)r && !r[LS_REC_BAD] && !r[LS_REC_BAD + 1] && !r[LS_REC_BAD + 2];
}

/* the box loop's selection (0x29aaa0..0x29ab0c), without a click */
static void select_box(uint8_t *w, int j) {
    int old = ival(w, LS_SEL);
    if (old >= 0 && old < LS_NBOX && box(w, old))
        vcall1(box(w, old), VT_SET_VALUE_I, 0);
    *(int *)(w + LS_SEL) = j;
    vcall1(box(w, j), VT_SET_VALUE_I, 1);
    vcall0(*(uint8_t **)(w + LS_LOAD), VT_UNDISABLE);
    vcall0(*(uint8_t **)(w + LS_DELETE), *(uint32_t *)rec(w, j) ? VT_UNDISABLE : VT_DISABLE);
}

static void load(uint8_t *w, int i, const char *how) {
    vcall1(*(uint8_t **)(w + LS_LOAD), VT_ADD_EVENT, EV_CLICK);
    sceClibPrintf("[lsw] box %d -> Load (%s)\n", i, how);
}

static void check_hook(uint8_t *w, float dt) {
    uint8_t *focus;
    int i, tap = -1, busy = 0;
    if (w[LS_SAVEMODE] || !*(uint8_t **)(w + LS_LOAD) || !*(uint8_t **)(w + LS_DELETE)) {
        check_orig(w, dt);                       /* save mode: engine as is */
        return;
    }
    /* First check after the window opens (no check for 0.5 s): put the gamepad focus on the
     * first save box instead of Cancel (activate 0x29a90c), so Cross loads it right away. */
    {
        static uint32_t last_us;
        uint32_t now = sceKernelGetProcessTimeLow();
        if (now - last_us > 500000 && ival(w, LS_SEL) == -1 && *(uint8_t **)(w + LS_FOCUS) == *(uint8_t **)(w + LS_CANCEL))
            for (i = 0; i < LS_NBOX; i++)
                if (loadable(w, i)) {
                    *(uint8_t **)(w + LS_FOCUS) = box(w, i);
                    sceClibPrintf("[lsw] focus -> box %d\n", i);
                    break;
                }
        last_us = now;
    }
    focus = *(uint8_t **)(w + LS_FOCUS);
    for (i = 0; i < LS_NBOX; i++)
        if (box(w, i) && (*(uint32_t *)(box(w, i) + WD_EV) & EV_CLICK))
            tap = i;                             /* the box loop also ends on the last one */
    if (tap >= 0) {
        busy = 1;
        pend_w = NULL;
        if (!loadable(w, tap) || ival(w, LS_DELRES) == 0)
            sceClibPrintf("[lsw] box %d: not loadable or delete pending, left to the engine\n", tap);
        else if (held(K_CROSS)) {
            pend_w = w;
            pend_box = tap;
            sceClibPrintf("[lsw] box %d: Cross down, loads on release\n", tap);
        } else
            load(w, tap, "tap");
    } else if (pend_w == w) {
        if (ival(w, LS_SEL) != pend_box || focus != box(w, pend_box) || !loadable(w, pend_box)
            || ival(w, LS_DELRES) == 0) {
            pend_w = NULL;
            sceClibPrintf("[lsw] box %d: selection/focus changed before release, no load\n", pend_box);
        } else {
            busy = 1;
            if (!held(K_CROSS)) {
                pend_w = NULL;
                load(w, pend_box, "Cross");
            }
        }
    }
    if (!busy && ival(keys, K_SQUARE) && !ival(keys, K_SQUARE + K_PREV))
        for (i = 0; i < LS_NBOX; i++)
            if (focus && focus == box(w, i)) {
                if (ival(w, LS_SEL) != i)
                    select_box(w, i);
                sceClibPrintf("[lsw] box %d: Square -> selected\n", i);
                break;
            }
    check_orig(w, dt);
}

void loadsave_patch(void) {
    keys = (uint8_t *)so_symbol(&so_mod, "rgl_keys");                       /* 0x44faa8 */
    uintptr_t chk = so_symbol(&so_mod, "_ZN16Load_save_window5checkEf");   /* 0x29aa38 */
    if (!keys || !chk) {
        sceClibPrintf("[lsw] symbols missing, load-on-press off\n");
        return;
    }
    static const uint32_t cx[2] = { 0xE92D4FF0, 0xE24DD024 }; /* push {r4-fp,lr}; sub sp,sp,#0x24 */
    check_orig = (void *)make_trampoline(chk, (uintptr_t)&check_hook, cx);
    sceClibPrintf("[lsw] load-on-press %s\n", check_orig ? "on" : "OFF");
}
