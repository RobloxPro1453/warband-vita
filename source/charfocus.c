/*
 * charfocus.c - Character screen: when the last point of a group is spent, the engine moves the
 * gamepad focus away. At character creation it goes to the name box, so the next Cross opens the
 * keyboard; on the in-game screen it goes to Done. Here the focus goes to the nearest group
 * that still has points instead, or to Done when every group is empty. Done ignores clicks for a
 * short while after that, so a Cross meant for the last "+" does not leave the screen.
 * The skill list scrolls, and a focus written straight onto one of its "+" gets neither the
 * highlight nor the skill description (seen on the device). For skills the focus therefore goes to the
 * name box and the port presses D-pad down once (fndk_tap_*, about 100 ms): the game itself moves
 * to the first skill "+", as it does when the player presses down there.
 *
 * Character_window (libMBExpMobile.so 1.071, mb_full.dis, 2026-12-12):
 *   +0x14   troop index; troop = *(cur_game) +0x140d4 [index], 0xfc8 bytes each:
 *           +0x2bc skill points, +0x2c0 attribute points, +0x2c4 weapon points
 *   +0x140  rglWidget_gamepad_controller (clear() 0x129ce4): +0 focused widget; one
 *           std::map<rglWidget_base*, rglWidget_neighbours> per layer, root at +0x0c + layer*0x18
 *           (node: +8 left, +0xc right, +0x10 key); +0x4c + layer*4 first widget of the layer;
 *           +0x58 current layer (window +0x198). The controller only moves and highlights
 *           (rglWindow_manager::set_active_widget_to_highlight, 0x127e5c) inside the current
 *           layer's map, so a new focus must be in a map and the layer set to that map's.
 *   +0x190  layer 1 first widget (= +0x650, the name text box; activate 0x2b9b10)
 *   +0x30c  skill "+" buttons, count +0x45c (update_skill_levels 0x2bd628, shown if points >= 1)
 *   +0x5bc  Done (check 0x2bba40: enabled when attribute and skill points <= 0, weapon <= 5,
 *           name not empty)
 *   +0x5e8  attribute "+" buttons [4] (update_attribs 0x2be290)
 *   +0x620  weapon "+" buttons [7] (update_wps 0x2be7d8)
 *   widget +0x1bc flags (& 3 = hidden or disabled; the engine skips those), +0xd8 events
 *   (0x10000 = click, read by check through vtable +0x5c)
 * check() 0x2ba560: after a "+" click, a group whose points reach 0 sends the focus to the
 * default widget (0x2bae0c skills, 0x2bb298 weapons, 0x2bb68c attributes); if that one is hidden
 * (the in-game character screen), to the first shown widget, which is Done (seen on the device:
 * an extra Cross then closed the screen with points left). Only that case is changed: a
 * group's points went from > 0 to 0 during this check and the focus moved during this check.
 * Every other focus move is the engine's.
 * The hook checks the prologue first and stays off (one log line) on a mismatch.
 */
#include <stdint.h>
#include <psp2/ctrl.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <so_util/so_util.h>

extern so_module so_mod;
extern volatile uint32_t fndk_tap_mask;   /* fndk_controls.cpp: a short press made by the port */
extern volatile int fndk_tap_polls;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);

#define CW_TROOP     0x14
#define CW_FOCUS     0x140
#define CW_DEFAULT   0x190
#define CW_LAYER     0x198
#define CTL_ROOT     0x14c   /* layer 0 map root; + layer * 0x18 */
#define N_LAYERS     3
#define CW_SKILL_BTN 0x30c
#define CW_SKILL_N   0x45c
#define CW_SKILL_MAX 84      /* 0x30c..0x45c */
#define CW_DONE      0x5bc
#define CW_ATTR_BTN  0x5e8
#define CW_WPN_BTN   0x620
#define G_TROOPS     0x140d4
#define TROOP_SIZE   0xfc8
#define TR_POINTS    0x2bc   /* [0] skill, [1] attribute, [2] weapon */
#define WG_FLAGS     0x1bc
#define WD_EV        0xd8
#define EV_CLICK     0x10000u
#define GUARD_US     600000
#define TAP_POLLS    6       /* about 100 ms: one press, no key repeat */

enum { G_ATTR, G_SKILL, G_WPN, G_N };
static const char *const gname[G_N] = { "attributes", "skills", "weapons" };

static uint8_t **cur_game_p;
static int dbg_left;          /* checks left to log the focus after a redirect */
static int (*check_orig)(uint8_t *w, float dt);
static uint8_t *guard_w;     /* window whose Done ignores clicks until guard_t + GUARD_US */
static uint32_t guard_t;

static int *points(uint8_t *w) {
    uint8_t *g = cur_game_p ? *cur_game_p : 0;
    uint8_t *troops = g ? *(uint8_t **)(g + G_TROOPS) : 0;
    int idx = *(int *)(w + CW_TROOP);
    if (!troops || idx < 0 || idx > 4096)
        return 0;
    return (int *)(troops + idx * TROOP_SIZE + TR_POINTS);
}

/* Level cap for the level cheat (cheat.c, SELECT + Triangle on the Character screen). The engine's
 * level table (0x3b2b80) has 64 entries, the last (level 63) at 2050460000 XP. The cheat adds XP until
 * the next level's entry; past level 63 the engine reads beyond the table and the level runs away (a
 * test reached 1743 with 2050462692 XP) and the Character screen later crashed (Data abort in
 * Character_window::check, 2026-12-16). cheat.c asks here and gives no level past CHAR_LEVEL_CAP.
 * Troop level: +0x2c8 (Character_window::check 0x2bc040). */
#define TR_LEVEL     0x2c8
#define CHAR_LEVEL_CAP 62
static uint8_t *last_w;      /* Character window seen by the last check() */
static uint32_t last_t;      /* sceKernelGetProcessTimeLow of that check() */
int charfocus_level_capped(int *level) {
    if (!last_w || sceKernelGetProcessTimeLow() - last_t > 500000)
        return 0; /* no Character screen open */
    int *p = points(last_w);
    if (!p)
        return 0;
    int lv = *(int *)((uint8_t *)p - TR_POINTS + TR_LEVEL);
    if (level)
        *level = lv;
    return lv >= CHAR_LEVEL_CAP;
}

/* points of group g: attribute, skill, weapon */
static int gpts(const int *p, int g) { return g == G_ATTR ? p[1] : g == G_SKILL ? p[0] : p[2]; }

static int shown(const uint8_t *b) { return b && !(b[WG_FLAGS] & 3); }

/* layer whose navigation map holds widget b, -1 if none */
static int layer_of(uint8_t *w, const uint8_t *b) {
    for (int l = 0; l < N_LAYERS; l++) {
        uint8_t *n = *(uint8_t **)(w + CTL_ROOT + l * 0x18);
        for (int depth = 0; n && depth < 64; depth++) {
            uint8_t *k = *(uint8_t **)(n + 0x10);
            if (k == b)
                return l;
            n = *(uint8_t **)(n + ((uintptr_t)b < (uintptr_t)k ? 0x08 : 0x0c));
        }
    }
    return -1;
}

/* first shown "+" of group g that the controller can navigate from; its layer in *layer */
static uint8_t *first_plus(uint8_t *w, int g, int *layer) {
    int off = g == G_ATTR ? CW_ATTR_BTN : g == G_SKILL ? CW_SKILL_BTN : CW_WPN_BTN;
    int n = g == G_ATTR ? 4 : g == G_SKILL ? *(int *)(w + CW_SKILL_N) : 7;
    if (n > CW_SKILL_MAX)
        n = CW_SKILL_MAX;
    for (int i = 0; i < n; i++) {
        uint8_t *b = ((uint8_t **)(w + off))[i];
        if (shown(b) && (*layer = layer_of(w, b)) >= 0)
            return b;
    }
    return 0;
}

/* what widget c is, for the log */
static void kind(uint8_t *w, const uint8_t *c, char *out, int n) {
    static const struct { int off, cnt; const char *name; } grp[] = {
        { CW_ATTR_BTN, 4, "attr" }, { CW_SKILL_BTN, -1, "skill" }, { CW_WPN_BTN, 7, "wpn" },
    };
    if (!c) { sceClibSnprintf(out, n, "none"); return; }
    if (c == *(uint8_t **)(w + CW_DEFAULT)) { sceClibSnprintf(out, n, "name box"); return; }
    if (c == *(uint8_t **)(w + CW_DONE)) { sceClibSnprintf(out, n, "Done"); return; }
    for (int g = 0; g < 3; g++) {
        int cnt = grp[g].cnt < 0 ? *(int *)(w + CW_SKILL_N) : grp[g].cnt;
        if (cnt > CW_SKILL_MAX)
            cnt = CW_SKILL_MAX;
        for (int i = 0; i < cnt; i++)
            if (((uint8_t **)(w + grp[g].off))[i] == c) {
                sceClibSnprintf(out, n, "%s %d +", grp[g].name, i);
                return;
            }
    }
    sceClibSnprintf(out, n, "other %p", c);
}

static int check_hook(uint8_t *w, float dt) {
    last_w = w;
    last_t = sceKernelGetProcessTimeLow();
    int *p = points(w);
    int before[G_N] = { 0, 0, 0 };
    uint8_t *f0 = *(uint8_t **)(w + CW_FOCUS);
    uint8_t *done = *(uint8_t **)(w + CW_DONE);
    int g, ret;

    if (p)
        for (g = 0; g < G_N; g++)
            before[g] = gpts(p, g);
    if (guard_w == w && done) {
        if (sceKernelGetProcessTimeLow() - guard_t < GUARD_US) {
            if (*(uint32_t *)(done + WD_EV) & EV_CLICK) {
                *(uint32_t *)(done + WD_EV) &= ~EV_CLICK;
                sceClibPrintf("[charfocus] Done click right after the last point ignored\n");
            }
        } else
            guard_w = 0;
    }

    ret = check_orig(w, dt);
    if (dbg_left > 0 && --dbg_left % 4 == 0) {
        char k[32];
        kind(w, *(uint8_t **)(w + CW_FOCUS), k, sizeof(k));
        sceClibPrintf("[charfocus] focus now: %s (layer %d)\n", k, *(int *)(w + CW_LAYER));
    }

    if (p && p == points(w)) {
        uint8_t *f1 = *(uint8_t **)(w + CW_FOCUS);
        int emptied = -1;
        for (g = 0; g < G_N; g++)
            if (before[g] > 0 && gpts(p, g) <= 0)
                emptied = g;
        if (emptied >= 0 && f1 && f1 != f0) {
            const char *was = f1 == *(uint8_t **)(w + CW_DEFAULT) ? "default widget" : f1 == done ? "Done" : "other widget";
            uint8_t *t = 0;
            int to = -1, d, layer = -1;
            /* nearest group with points left (left one first on a tie) */
            for (d = 1; d < G_N && !t; d++)
                for (g = emptied - d; g <= emptied + d && !t; g += 2 * d)
                    if (g >= 0 && g < G_N && gpts(p, g) > 0 && (t = first_plus(w, g, &layer)))
                        to = g;
            uint8_t *name = *(uint8_t **)(w + CW_DEFAULT);
            int nl;
            if (t && to == G_SKILL && shown(name) && (nl = layer_of(w, name)) >= 0) {
                /* The skill list scrolls: a focus written straight onto one of its "+" gets no
                 * highlight and no description (seen on the device). The game's own move does both, so
                 * start where the game would (the name box, top of the middle page) and press
                 * down once: the game moves to the first skill "+" with its own code. */
                *(uint8_t **)(w + CW_FOCUS) = name;
                *(int *)(w + CW_LAYER) = nl;
                fndk_tap_mask = SCE_CTRL_DOWN;
                fndk_tap_polls = TAP_POLLS;
                dbg_left = 13;
                sceClibPrintf("[charfocus] %s done (engine: %s): name box + one down -> skills\n", gname[emptied], was);
            } else if (t) {
                *(uint8_t **)(w + CW_FOCUS) = t;
                *(int *)(w + CW_LAYER) = layer;
                dbg_left = 5;
                sceClibPrintf("[charfocus] %s done (engine: %s): focus -> first %s \"+\" (layer %d)\n", gname[emptied], was, gname[to], layer);
            } else if (shown(done) && (layer = layer_of(w, done)) >= 0) {
                *(uint8_t **)(w + CW_FOCUS) = done;
                *(int *)(w + CW_LAYER) = layer;
                guard_w = w;
                guard_t = sceKernelGetProcessTimeLow();
                dbg_left = 5;
                sceClibPrintf("[charfocus] %s done, no points left (engine: %s): focus -> Done (layer %d)\n", gname[emptied], was, layer);
            } else
                sceClibPrintf("[charfocus] %s done, no points left, Done off or not navigable (name empty?): focus stays (%s)\n", gname[emptied], was);
        }
    }
    return ret;
}

/* Party_window (post-battle troops/prisoners, hiring, garrison): activate() makes Done (+0x1bc)
 * the first widget of layer 1, the middle column, so L/R into it always lands on Done. Point
 * that layer at the action button (+0x1dc: Take / Give / Hire ...) while it is shown and enabled,
 * else back at Done. The engine's own L/R code then moves there and highlights it. */
#define PW_L1_FIRST 0x190
#define PW_DONE     0x1bc
#define PW_ACTION   0x1dc
static int (*pcheck_orig)(uint8_t *w, float dt);
static uint8_t *p_last;
static uint8_t *pkeys;        /* rgl_keys: cur[256] ints, prev[256] at +0x400 */
#define PK_PREV     256
#define PK_Y        100
#define PW_SEL_SIDE 0x4274
#define PW_SEL_TYPE 0x4278
#define PW_SEL_ROW  0x427c

static int pcheck_hook(uint8_t *w, float dt) {
    uint8_t *act = *(uint8_t **)(w + PW_ACTION);
    uint8_t *done = *(uint8_t **)(w + PW_DONE);
    uint8_t *want = shown(act) ? act : done;
    if (want && *(uint8_t **)(w + PW_L1_FIRST) != want) {
        *(uint8_t **)(w + PW_L1_FIRST) = want;
        if (want != p_last)
            sceClibPrintf("[partyfocus] middle column starts at %s\n", want == act ? "action button" : "Done");
        p_last = want;
    }
    /* Triangle (rgl_keys slot 100, BUTTON_Y; Party_window has no use for it) = the action button
     * with Ctrl held, which the engine's own handler (0x2ebec8) turns into "the whole stack": it
     * still checks the party/prisoner limit, the game script and the hire cost per unit. Skipped
     * while Ctrl is already down (SELECT cheats). Ctrl is slot 0 = left mouse: set cur and prev
     * together and clear them together, so there is never a press or release edge. */
    int *k = (int *)pkeys;
    int whole = k && k[PK_Y] && !k[PK_PREV + PK_Y] && !k[0] && shown(act)
             && *(int *)(w + PW_SEL_ROW) >= 0;
    if (whole) {
        k[0] = k[PK_PREV] = 1;
        *(uint32_t *)(act + WD_EV) |= EV_CLICK;
        sceClibPrintf("[partyfocus] Triangle: whole stack (side %d, type %d, row %d)\n",
                      *(int *)(w + PW_SEL_SIDE), *(int *)(w + PW_SEL_TYPE), *(int *)(w + PW_SEL_ROW));
    }
    int ret = pcheck_orig(w, dt);
    if (whole)
        k[0] = k[PK_PREV] = 0;
    return ret;
}

/* Inventory_window (loot, trade, own inventory): Triangle on the loot screen takes all the loot.
 * The engine moves an item with two check_slot(Item&, side, slot) 0x304890 calls: the first picks
 * the item up (slot kind = -1, held item at +0xc38, +0xc34 = 1), the second drops it on an empty
 * slot (+0xc34 = 0). check_inventory_menu 0x301860 does exactly this for its own quick move
 * (0x302a90: first empty slot of the other side, then check_slot there), so the port does the same
 * for every loot slot and the engine keeps its own rules (horse in mode 3, trade gold, quest items).
 *   +0x04  mode: 2 = trade (merchant), 0 = own inventory (side 1 = *(cur_game+0x6e0), 9 slots)
 *   +0x14  side 1 troop; side 0 = *(cur_game+0x6dc) (the player)
 *   +0xaf8 number of sides shown (inventory columns)
 *   troop +0x2d0 inventory Item[slot] (8 bytes, kind -1 = empty); equipment is +0xf68 (sides 2/3),
 *   so slot 0 of side 0 is already the first inventory slot.
 *   Slot count per troop (the same code at 0x301898 and 0x302a0c): non-hero 90; hero by the
 *   Inventory Management level (troop +0x286 & 15, capped by skills +0x16e4) from the table at
 *   0x3b2db0 {30, 36, ... 84, 96}, 96 past 10.
 * Modes seen on the device: 1 = loot (also forced village supplies), 2 = trade. Only mode 1 is used.
 * The engine itself uses Triangle (slot 100, "Equip" on the screen): 0x301fbc equips the item under
 * the cursor when mode != 2. It finds that item by the cursor position, not by the gamepad focus:
 * rglWindow_manager::is_over_widget(rgl_window_manager, side panel *(window +0x1b8 + side*4),
 * rgl_window_manager +0x10) first, then the slot widgets of that side. The gamepad moves that
 * position with the focus, a touch puts it where the finger was. The port uses the same test:
 * Triangle takes all only while the cursor is over the loot panel (side 1) and the loot side has
 * items; then the press is hidden from the engine. Over the player's own inventory or equipment,
 * or with the loot side empty, Triangle reaches the engine unchanged (Equip). */
#define IW_MODE      0x04
#define IW_OTHER     0x14
#define IW_SIDES     0xaf8
#define IW_HELD      0xc34
#define G_PLAYER     0x6dc
#define G_STASH      0x6e0
#define TR_ITEMS     0x2d0
#define TR_HERO      0x248   /* & 0x10 */
#define TR_INV_MGMT  0x286   /* & 15 */
#define SK_INV_MAX   0x16e4
#define INV_TABLE    0x3b2db0
#define INV_MAX      96      /* slot widgets per side (+0x1f8, 0x180 bytes) */
#define MODE_TRADE   2
#define MODE_LOOT    1
static int (*icheck_orig)(uint8_t *w, float dt);
static void (*icheck_slot)(uint8_t *w, int32_t *item, int side, int slot);
static void (*irefresh)(uint8_t *w);
static const int *inv_table;
static uint8_t *skills_p;
static uint8_t *wman;          /* rgl_window_manager 0x3e6188; +0x10 cursor position (rglVec2) */
static int (*is_over)(uint8_t *wm, const uint8_t *widget, const float *pos);
#define IW_PANEL     0x1b8   /* side panel widgets [side] */
static int i_last_mode = -9, i_last_other = -9;

static uint8_t *troop_at(int t) {
    uint8_t *g = cur_game_p ? *cur_game_p : 0;
    uint8_t *troops = g ? *(uint8_t **)(g + G_TROOPS) : 0;
    if (!troops || t < 0 || t > 4096)
        return 0;
    return troops + t * TROOP_SIZE;
}

/* the slot count the window uses for troop t */
static int inv_slots(uint8_t *w, int t) {
    uint8_t *g = *cur_game_p, *r = troop_at(t);
    int n;
    if (!r)
        return 0;
    if (t == *(int *)(g + G_STASH) && *(int *)(w + IW_MODE) == 0)
        return 9;
    if (!(r[TR_HERO] & 0x10))
        n = 90;
    else {
        int lv = *(uint16_t *)(r + TR_INV_MGMT) & 15, cap = *(int *)(skills_p + SK_INV_MAX);
        if (lv > cap)
            lv = cap;
        n = (unsigned)lv <= 10 ? inv_table[lv] : 96;
    }
    return n < 0 ? 0 : n > INV_MAX ? INV_MAX : n;
}

/* 0 when the loot side is empty (nothing done), else 1 */
static int take_all(uint8_t *w) {
    uint8_t *g = *cur_game_p;
    int pt = *(int *)(g + G_PLAYER), lt = *(int *)(w + IW_OTHER);
    uint8_t *pr = troop_at(pt), *lr = troop_at(lt);
    if (!pr || !lr || pt == lt)
        return 0;
    int32_t *pi = (int32_t *)(pr + TR_ITEMS), *li = (int32_t *)(lr + TR_ITEMS);
    int np = inv_slots(w, pt), nl = inv_slots(w, lt);
    int moved = 0, left = 0, j = 0, i;
    for (i = 0; i < nl && li[i * 2] == -1; i++)
        ;
    if (i == nl)
        return 0;
    for (i = 0; i < nl; i++) {
        if (li[i * 2] == -1)
            continue;
        while (j < np && pi[j * 2] != -1)
            j++;
        if (j >= np) {
            left++;
            continue;
        }
        icheck_slot(w, &li[i * 2], 1, i);           /* pick up */
        if (!*(int *)(w + IW_HELD)) {
            left++;                                  /* the engine kept it there */
            continue;
        }
        icheck_slot(w, &pi[j * 2], 0, j);            /* drop on the empty slot */
        if (*(int *)(w + IW_HELD)) {
            icheck_slot(w, &li[i * 2], 1, i);       /* refused: put it back */
            sceClibPrintf("[lootall] slot %d not taken (held %d after putting back)\n", i, *(int *)(w + IW_HELD));
            left++;
            if (*(int *)(w + IW_HELD))
                break;
            continue;
        }
        moved++;
    }
    for (i++; i < nl; i++)
        if (li[i * 2] != -1)
            left++;
    irefresh(w);
    sceClibPrintf("[lootall] moved %d items, %d left (slots: you %d, loot %d)\n", moved, left, np, nl);
    return 1;
}

static int icheck_hook(uint8_t *w, float dt) {
    int mode = *(int *)(w + IW_MODE);
    if (mode != i_last_mode || *(int *)(w + IW_OTHER) != i_last_other) {
        i_last_mode = mode;
        i_last_other = *(int *)(w + IW_OTHER);
        sceClibPrintf("[lootall] inventory window: mode %d, sides %d, other troop %d\n",
                      mode, *(int *)(w + IW_SIDES), *(int *)(w + IW_OTHER));
    }
    int *k = (int *)pkeys;
    int take = k && k[PK_Y] && !k[PK_PREV + PK_Y] && !k[0] && mode == MODE_LOOT
            && *(int *)(w + IW_SIDES) >= 2 && !*(int *)(w + IW_HELD)
            && *(uint8_t **)(w + IW_PANEL + 4)
            && is_over(wman, *(uint8_t **)(w + IW_PANEL + 4), (const float *)(wman + 0x10)) == 1;
    if (take && (take = take_all(w)))
        k[PK_PREV + PK_Y] = 1;   /* no Triangle edge for the engine's equip (0x301fbc) */
    int ret = icheck_orig(w, dt);
    if (take)
        k[PK_PREV + PK_Y] = 0;
    return ret;
}

void charfocus_patch(void) {
    cur_game_p = (uint8_t **)so_symbol(&so_mod, "cur_game");                  /* 0x7b1904 */
    uintptr_t chk = so_symbol(&so_mod, "_ZN16Character_window5checkEf");      /* 0x2ba560 */
    if (!cur_game_p || !chk) {
        sceClibPrintf("[charfocus] symbols missing, off\n");
        return;
    }
    static const uint32_t cx[2] = { 0xE92D4FF0, 0xED2D8B02 }; /* push {r4-fp,lr}; vpush {d8} */
    check_orig = (void *)make_trampoline(chk, (uintptr_t)&check_hook, cx);
    sceClibPrintf("[charfocus] %s\n", check_orig ? "on" : "OFF");
    uintptr_t pchk = so_symbol(&so_mod, "_ZN12Party_window5checkEf");          /* 0x2eb778 */
    pkeys = (uint8_t *)so_symbol(&so_mod, "rgl_keys");                         /* 0x44faa8 */
    static const uint32_t px[2] = { 0xE92D4FF0, 0xE24DDF65 }; /* push {r4-fp,lr}; sub sp, #0x194 */
    if (pchk)
        pcheck_orig = (void *)make_trampoline(pchk, (uintptr_t)&pcheck_hook, px);
    sceClibPrintf("[partyfocus] %s\n", pcheck_orig ? "on" : "OFF");
    uintptr_t ichk = so_symbol(&so_mod, "_ZN16Inventory_window5checkEf");      /* 0x2ff8b8 */
    icheck_slot = (void *)so_symbol(&so_mod, "_ZN16Inventory_window10check_slotER4Itemii"); /* 0x304890 */
    irefresh = (void *)so_symbol(&so_mod, "_ZN16Inventory_window13refresh_menusEv");       /* 0x302ea4 */
    skills_p = (uint8_t *)so_symbol(&so_mod, "skills");                        /* 0x2780db0 */
    wman = (uint8_t *)so_symbol(&so_mod, "rgl_window_manager");                /* 0x3e6188 */
    is_over = (void *)so_symbol(&so_mod, "_ZN17rglWindow_manager14is_over_widgetEPK14rglWidget_baseRK7rglVec2"); /* 0x2156c0 */
    inv_table = (const int *)(so_mod.text_base + INV_TABLE);
    static const uint32_t ix[2] = { 0xE92D4FF0, 0xE24DDFD3 }; /* push {r4-fp,lr}; sub sp, #0x34c */
    if (ichk && icheck_slot && irefresh && skills_p && pkeys && wman && is_over && inv_table[0] == 30 && inv_table[10] == 96)
        icheck_orig = (void *)make_trampoline(ichk, (uintptr_t)&icheck_hook, ix);
    sceClibPrintf("[lootall] %s\n", icheck_orig ? "on" : "OFF");
}
