/*
 * cbnav.c - gamepad panels for the Custom Battle designer.
 *
 * The designer is module presentation 2 (prsnt_game_custom_battle_designer) in the generic
 * Presentation_window. Its gamepad navigation (Presentation_window::create_window) links a
 * widget to the nearest one whose other coordinate matches within 0.01, all in layer 0. The
 * designer has three columns (player x 0.175, middle 0.5, enemy 0.82), so up/down never leaves
 * a column, and left/right on combos and sliders changes their value. Only the middle column
 * was reachable.
 *
 * rglWidget_gamepad_controller already switches between layers 0..2 on L1/R1 (R +1, L -1,
 * wrapping; an empty layer is ignored). This file fills those layers for presentation 2:
 *   layer 2 = left panel (anchor x < 0.33), layer 0 = middle, layer 1 = right panel (x > 0.67).
 * From the middle R goes right and L goes left; from a side the other shoulder comes back.
 * Inside a layer every interactive widget gets all four neighbours by its centre.
 *
 * Controller (window + 0x140): +0 current widget, +4 + 24*L std::map<rglWidget_base*,
 * rglWidget_neighbours> of layer L (header +8), +0x4c + 4*L first widget of layer L, +0x58
 * current layer. Node: key +16, neighbours left/right/up/down at +20/+24/+28/+32 (y grows up).
 * Widget: +0x19c/+0x1a0 position (bottom left), +0x1ac/+0x1b0 size, +0x1bc bit0/1 hidden or
 * disabled, +0x29c justify (0x10 centre x, 0x8 right), vtable +0xec type.
 * Addresses and words from the engine's disassembly; hooks check the prologue first.
 *
 * The panels are OFF (CBNAV_PANELS 0). A crash dump showed that the Custom
 * Battle screen is Quick_battle_window (vtable 0x3d4790, Game_windows 29), not Presentation_window:
 * Quick_battle_window::create_window (0x2794ac, prologue E92D4BF0 E24DDE13) builds presentation 2
 * in its own Presentation_container at +0x1c0, and every value change restarts the presentation
 * inside Quick_battle_window::check (0x2753d8, Presentation_container::init) without calling
 * create_window. Same offsets as above (id +4, controller +0x140, vector +0x1c0/+0x1c4). To
 * retarget: hook that create_window and rebuild the panels after check() whenever the widget
 * vector changes, dropping mem[] and the layer nodes first.
 *
 * What stays on is qb_check_hook, a fix for an engine use-after-free on this screen (seen in that crash):
 * Quick_battle_window+0x200 caches the scrollable text's inner object (type-8 widget +0x73c). Only
 * create_window writes it (0x2796fc). The restart path in check() (0x27515c..0x2753d8) empties
 * the widget vector, deletes the widgets and re-inits the container without refreshing it, so the
 * right-stick scroll at the top of check() (0x275020) reads and writes freed memory.
 */
#include <stdint.h>
#include <string.h>
#include <psp2/kernel/clib.h>
#include <so_util/so_util.h>

extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);

#define CB_PRESENTATION 2
#define MAXW 128

#define W_ID       0x004
#define W_CTL      0x140
#define W_VEC_B    0x1c0
#define W_VEC_E    0x1c4
#define C_MAP(L)   (0x04 + 24 * (L))
#define C_FIRST(L) (0x4c + 4 * (L))
#define C_LAYER    0x58

#define F(p, o) (*(float *)((uint8_t *)(p) + (o)))

#define CBNAV_PANELS 0   /* Presentation_window panels: wrong window class, see the header */
#define QB_SCROLL  0x200

static int wtype(uint8_t *wd) {
    void **vt = *(void ***)wd;
    return ((int (*)(void *))vt[0xec / 4])(wd);
}

/* Before every Quick_battle_window::check, recompute +0x200 from the live widget vector with
 * create_window's rule (last type-8 widget's +0x73c), NULL if there is none: the engine skips the
 * stick scroll when it is 0. The vector is always live here: the end/restart path empties it
 * before clear_all deletes the widgets, and a restart re-fills it before check() returns. */
static void (*qb_check_orig)(uint8_t *w, float dt);

/* L/R hint icons. Quick_battle_window::activate (0x274a68) builds two rglImage_widgets
 * ("g_buttons_lb"/"g_buttons_rb", pointers at +0x1f8/+0x1fc) after create_window and appends them
 * to the presentation container [+0x1ec] (add_child 0x274d38/0x274f90). The end/restart path of
 * check() calls clear_all (vtable +0xf4, 0x1355bc) on that container at 0x2751e0, which deletes
 * them, and Presentation_container::init (0x2753d8) makes a new container without them, so the
 * engine shows the hints only until the first value change.
 *
 * An earlier version moved them into the popup [+0x1b8] instead; on the device they were then never drawn.
 * Cause (from the disassembly): the popup is an rglContainer_widget too (same render 0x133bf0),
 * and container render gives every child the same start depth, the depth after the container's own
 * meshes (0x133d58..0x133d80, depth = mesh z, rglWidget_base::render 0x136b7c..0x136b94). init
 * gives the presentation container a depth step of 100.0 (+0x368, 0x275f88..0x275f94; the popup
 * keeps the constructor's 0) and the presentation background mesh as its own mesh slot 0
 * (0x275fd4..0x27600c). So a popup child sits at popup depth + 1, while the full-screen background
 * is drawn at popup depth + 101 on top of it. In the container the hints are at +102, above it.
 * Position and clipping were not the problem: the popup is at (0,0) size (1,0.75) (0x279524,
 * 0x279584) and the container sits at the popup's origin, so the coordinates are the same.
 *
 * Fix: keep the hints in the presentation container, as the engine does. While our check()
 * hook runs, a clear_all hook takes the two hints out of [+0x1ec] (remove_child without delete)
 * just before the container is emptied. When check() returns:
 *   - restart (0x2753d8 made a new container under the same popup, and +0x1f8/+0x1fc still name
 *     the stashed widgets): append them to the new container, the same add_child call activate
 *     makes, so they land last with the same position (update_child: abs = container + local)
 *     and depth as before;
 *   - anything else (end path, set_active_window 4/18, Meeting_redirector, init bailing out, the
 *     window re-activated with new hints): delete them through the virtual deleting destructor
 *     (vtable +4), the same call clear_all would have made. rglWidget_base::~ (0x214ae0) does not
 *     use the parent pointer, so deleting the orphaned widgets is safe even when the popup is gone.
 * On the non-restart side only the window object itself is read (the restart test, as before);
 * the popup and the old container are compared as pointers, never followed. */
#define QB_POPUP   0x1b8  /* rglPopup from create_window */
#define QB_PCONT   0x1ec  /* current presentation rglContainer_widget (Presentation_container +0x2c) */
#define QB_HINT    0x1f8  /* +0x1f8 g_buttons_lb, +0x1fc g_buttons_rb */
#define C_KIDS_B   0x35c  /* rglContainer_widget children vector */
#define C_KIDS_E   0x360
#define WB_PARENT  0x2a8  /* rglWidget_base parent, set by add_child */
static void (*add_child_fn)(void *c, void *wd);
static void (*remove_child_fn)(void *c, void *wd, const uint8_t *del);
static void (*clear_all_orig)(uint8_t *c);
static uint8_t *qb_cur;     /* window whose check() is running, else NULL */
static void *stash[2];      /* hints taken out of the container by clear_all_hook */

static int has_child(uint8_t *c, void *wd) {
    void **b = *(void ***)(c + C_KIDS_B), **e = *(void ***)(c + C_KIDS_E);
    for (int i = 0; b && b + i < e && i < 4096; i++)
        if (b[i] == wd)
            return 1;
    return 0;
}

static void clear_all_hook(uint8_t *c) {
    uint8_t *w = qb_cur;
    if (w && c == *(uint8_t **)(w + QB_PCONT))
        for (int k = 0; k < 2; k++) {
            void *h = *(void **)(w + QB_HINT + 4 * k);
            if (h && !stash[k] && has_child(c, h)) {
                uint8_t no = 0; /* do not delete */
                remove_child_fn(c, h, &no);
                stash[k] = h;
            }
        }
    clear_all_orig(c);
}

static void qb_check_hook(uint8_t *w, float dt) {
    uint8_t *pop = *(uint8_t **)(w + QB_POPUP), *c0 = *(uint8_t **)(w + QB_PCONT);

    uint8_t **b = *(uint8_t ***)(w + W_VEC_B), **e = *(uint8_t ***)(w + W_VEC_E);
    void *scroll = NULL;
    for (int i = 0; b && b + i < e && i < 4096; i++)
        if (b[i] && wtype(b[i]) == 8)
            scroll = *(void **)(b[i] + 0x73c);
    *(void **)(w + QB_SCROLL) = scroll;
    qb_cur = clear_all_orig ? w : NULL;
    qb_check_orig(w, dt);
    qb_cur = NULL;

    if (!stash[0] && !stash[1])
        return;
    uint8_t *c1 = *(uint8_t **)(w + QB_PCONT);
    int restart = pop && c1 && c1 != c0 && *(uint8_t **)(w + QB_POPUP) == pop &&
                  *(uint8_t **)(c1 + WB_PARENT) == pop;
    int kept = 0;
    for (int k = 0; k < 2; k++) {
        void *h = stash[k];
        stash[k] = NULL;
        if (!h)
            continue;
        if (restart && *(void **)(w + QB_HINT + 4 * k) == h) {
            add_child_fn(c1, h);
            kept++;
        } else {
            ((void (*)(void *))(*(void ***)h)[1])(h); /* deleting destructor, as clear_all */
        }
    }
    static int said;
    if (said < 3) {
        said++;
        sceClibPrintf("[cbnav] quick battle L/R hints %s (%d)\n", kept ? "kept after restart" : "deleted", kept);
    }
}

#if CBNAV_PANELS
static void (*cw_orig)(uint8_t *w);
static void (*check_orig)(uint8_t *w, float dt);
static void (*ctl_clear)(uint8_t *ctl);
static uint8_t *(*map_emplace)(void *tree, void *hint, const void *pc, void *ktuple, void *empty);

static uint8_t *mem[3][MAXW];
static int nmem[3];
static int filled;          /* layers 1/2 hold our nodes: clear them before another presentation */
static int last_id = -1;
static int dumped;
/* Focus index seen by check(): a restart through Game_screen::set_active_window runs
 * Presentation_window::deactivate first, which clears the controller (current widget 0). */
static uint8_t *seen_cur;
static int seen_idx = -1;

/* Index of p in the window's widget vector, -1 if absent (pointer compare only). */
static int vec_index(uint8_t *w, const uint8_t *p) {
    uint8_t **b = *(uint8_t ***)(w + W_VEC_B), **e = *(uint8_t ***)(w + W_VEC_E);
    if (!p || !b)
        return -1;
    for (int i = 0; b + i < e && i < 4096; i++)
        if (b[i] == p)
            return i;
    return -1;
}

static float fabs_(float x) { return x < 0 ? -x : x; }

/* 0 text/container, 4 image/mesh, 8 scrollable area: never focused. */
static int interactive(int t) {
    switch (t) {
    case 1: case 2: case 3: case 5: case 6: case 7: case 9: case 10: case 11: case 12: case 14: case 15:
        return 1;
    }
    return 0;
}

static float cx(uint8_t *wd) { return F(wd, 0x19c) + F(wd, 0x1ac) * 0.5f; }
static float cy(uint8_t *wd) { return F(wd, 0x1a0) + F(wd, 0x1b0) * 0.5f; }

/* The x the module script gave (position_set_x), undoing the justification. */
static float anchor_x(uint8_t *wd) {
    uint32_t f = *(uint32_t *)(wd + 0x29c);
    float x = F(wd, 0x19c), w = F(wd, 0x1ac);
    return (f & 0x10) ? x + w * 0.5f : (f & 0x8) ? x + w : x;
}

static int layer_for(float ax) {
    return ax < 0.33f ? 2 : ax > 0.67f ? 1 : 0;
}

static int in_layer(int L, const uint8_t *wd) {
    for (int i = 0; i < nmem[L]; i++)
        if (mem[L][i] == wd)
            return 1;
    return 0;
}

static int layer_of(const uint8_t *wd) {
    for (int L = 0; L < 3; L++)
        if (wd && in_layer(L, wd))
            return L;
    return -1;
}

static void link_layer(uint8_t *ctl, int L) {
    uint8_t *top = NULL;
    for (int i = 0; i < nmem[L]; i++) {
        uint8_t *a = mem[L][i];
        void *key = a, *ktuple = &key;
        uint32_t dummy = 0;
        uint8_t *node = map_emplace(ctl + C_MAP(L), ctl + C_MAP(L) + 4, &dummy, &ktuple, &dummy);
        if (!node || *(uint8_t **)(node + 16) != a)
            continue;
        float ax = cx(a), ay = cy(a);
        uint8_t *best[4] = { 0 };          /* left, right, up, down */
        float score[4] = { 1e9f, 1e9f, 1e9f, 1e9f };
        for (int j = 0; j < nmem[L]; j++) {
            uint8_t *b = mem[L][j];
            if (b == a)
                continue;
            float dx = cx(b) - ax, dy = cy(b) - ay, adx = fabs_(dx), ady = fabs_(dy);
            int k = -1;
            float s = 0;
            if (dy > 0.005f)
                k = 2, s = dy + 2 * adx;
            else if (dy < -0.005f)
                k = 3, s = ady + 2 * adx;
            if (k >= 0 && s < score[k])
                score[k] = s, best[k] = b;
            if (ady < 0.03f && adx > 0.005f) {
                k = dx < 0 ? 0 : 1;
                if (adx < score[k])
                    score[k] = adx, best[k] = b;
            }
        }
        for (int k = 0; k < 4; k++)
            *(uint8_t **)(node + 20 + 4 * k) = best[k];
        if (!top || ay > cy(top))
            top = a;
    }
    if (top)
        *(uint8_t **)(ctl + C_FIRST(L)) = top;
}

static void cw_hook(uint8_t *w) {
    int id = *(int *)(w + W_ID);
    uint8_t *ctl = w + W_CTL;
    if (id != CB_PRESENTATION) {
        if (filled) {
            ctl_clear(ctl); /* our layer 1/2 nodes and first widgets point at widgets about to die */
            filled = 0;
        }
        nmem[0] = nmem[1] = nmem[2] = 0;
        last_id = id;
        seen_cur = NULL;
        seen_idx = -1;
        cw_orig(w);
        return;
    }

    /* Focus index in the old widget vector (pointer compare only: the widgets die in the original).
     * If deactivate already cleared the controller, use the index check() last saw. */
    int idx = -1;
    if (last_id == id) {
        idx = vec_index(w, *(uint8_t **)ctl);
        if (idx < 0)
            idx = seen_idx;
    }

    /* The engine never clears the neighbour maps between runs: drop the stale nodes first. */
    ctl_clear(ctl);
    nmem[0] = nmem[1] = nmem[2] = 0;
    filled = 0;
    cw_orig(w);
    last_id = id;
    seen_cur = NULL; /* new widgets: check() recomputes seen_idx */

    uint8_t **b = *(uint8_t ***)(w + W_VEC_B), **e = *(uint8_t ***)(w + W_VEC_E);
    int n = (b && e > b) ? (int)(e - b) : 0;
    for (int i = 0; i < n; i++) {
        uint8_t *wd = b[i];
        if (!wd)
            continue;
        int t = wtype(wd);
        float ax = anchor_x(wd);
        int ok = interactive(t) && !(wd[0x1bc] & 3);
        int L = layer_for(ax);
        if (!dumped)
            sceClibPrintf("[cbnav] w%d type %d pos %d,%d size %d,%d anchor x %d (1/1000) just %X flags %X -> %s\n",
                          i, t, (int)(F(wd, 0x19c) * 1000), (int)(F(wd, 0x1a0) * 1000), (int)(F(wd, 0x1ac) * 1000),
                          (int)(F(wd, 0x1b0) * 1000), (int)(ax * 1000), *(uint32_t *)(wd + 0x29c), wd[0x1bc],
                          ok ? (L == 2 ? "left" : L == 1 ? "right" : "middle") : "-");
        if (ok && nmem[L] < MAXW)
            mem[L][nmem[L]++] = wd;
    }
    dumped = 1;
    for (int L = 0; L < 3; L++)
        if (nmem[L])
            link_layer(ctl, L);
    filled = nmem[1] || nmem[2];

    if (idx >= 0 && idx < n && layer_of(b[idx]) >= 0)
        *(uint8_t **)ctl = b[idx];   /* the presentation restarted after a value change: keep the place */
    int L = layer_of(*(uint8_t **)ctl);
    if (L >= 0)
        *(int *)(ctl + C_LAYER) = L;
    sceClibPrintf("[cbnav] designer: %d widgets, left %d, middle %d, right %d, focus w%d layer %d%s\n", n,
                  nmem[2], nmem[0], nmem[1], idx, L, idx >= 0 ? " (kept)" : "");
}

/* A panel switched back to returns to its last item: remember it as the layer's first widget. */
static void check_hook(uint8_t *w, float dt) {
    if (*(int *)(w + W_ID) == CB_PRESENTATION) {
        uint8_t *ctl = w + W_CTL, *cur = *(uint8_t **)ctl;
        int L = *(int *)(ctl + C_LAYER);
        if (filled && cur && L >= 0 && L < 3 && in_layer(L, cur))
            *(uint8_t **)(ctl + C_FIRST(L)) = cur;
        if (cur && cur != seen_cur) {
            seen_cur = cur;
            seen_idx = vec_index(w, cur);
        }
    }
    check_orig(w, dt);
}
#endif /* CBNAV_PANELS */

void cbnav_patch(void) {
    uintptr_t qc = so_symbol(&so_mod, "_ZN19Quick_battle_window5checkEf");               /* 0x274fd4 */
    static const uint32_t qcx[2] = { 0xE92D4FF0, 0xE24DD00C }; /* push {r4-fp,lr}; sub sp,sp,#12 */
    add_child_fn = (void *)so_symbol(&so_mod, "_ZN19rglContainer_widget9add_childEP14rglWidget_base");          /* 0x135608 */
    remove_child_fn = (void *)so_symbol(&so_mod, "_ZN19rglContainer_widget12remove_childEP14rglWidget_baseRKb"); /* 0x135794 */
    uintptr_t ca = so_symbol(&so_mod, "_ZN19rglContainer_widget9clear_allEv");                                 /* 0x1355bc */
    static const uint32_t cax[2] = { 0xE92D4830, 0xE1A04000 }; /* push {r4,r5,fp,lr}; mov r4,r0 */
    static const uint32_t acx[2] = { 0xE92D47F0, 0xE1A05000 }; /* push {r4-sl,lr}; mov r5,r0 */
    static const uint32_t rcx[2] = { 0xE92D48F0, 0xE1A07000 }; /* push {r4-r7,fp,lr}; mov r7,r0 */
    if (ca && add_child_fn && remove_child_fn &&
        ((uint32_t *)add_child_fn)[0] == acx[0] && ((uint32_t *)add_child_fn)[1] == acx[1] &&
        ((uint32_t *)remove_child_fn)[0] == rcx[0] && ((uint32_t *)remove_child_fn)[1] == rcx[1])
        clear_all_orig = (void *)make_trampoline(ca, (uintptr_t)&clear_all_hook, cax);
    sceClibPrintf("[cbnav] quick battle L/R hint keep %s\n", clear_all_orig ? "on" : "OFF");
    qb_check_orig = (void *)(qc ? make_trampoline(qc, (uintptr_t)&qb_check_hook, qcx) : 0);
    sceClibPrintf("[cbnav] quick battle scroll fix %s\n", qb_check_orig ? "on" : "OFF");
#if !CBNAV_PANELS
    sceClibPrintf("[cbnav] designer panels off (wrong window class, see cbnav.c)\n");
#else
    uintptr_t cw = so_symbol(&so_mod, "_ZN19Presentation_window13create_windowEv");      /* 0x2806ac */
    uintptr_t ck = so_symbol(&so_mod, "_ZN19Presentation_window5checkEf");              /* 0x27ff78 */
    ctl_clear = (void *)so_symbol(&so_mod, "_ZN28rglWidget_gamepad_controller5clearEv"); /* 0x129ce4 */
    map_emplace = (void *)so_symbol(&so_mod,
        "_ZNSt8_Rb_treeIP14rglWidget_baseSt4pairIKS1_20rglWidget_neighboursESt10_Select1stIS5_ESt4lessIS1_ESaIS5_EE"
        "22_M_emplace_hint_uniqueIJRKSt21piecewise_construct_tSt5tupleIJRS3_EESG_IJEEEEESt17_Rb_tree_iteratorIS5_E"
        "St23_Rb_tree_const_iteratorIS5_EDpOT_");                                         /* 0x13e798 */
    /* Helper prologues too: a different build would mean different layouts. */
    static const uint32_t clx[2] = { 0xE92D4830, 0xE1A04000 }; /* push {r4,r5,fp,lr}; mov r4,r0 */
    static const uint32_t emx[2] = { 0xE92D48F0, 0xE24DD008 }; /* push {r4-r7,fp,lr}; sub sp,sp,#8 */
    if (!cw || !ck || !ctl_clear || !map_emplace ||
        ((uint32_t *)ctl_clear)[0] != clx[0] || ((uint32_t *)ctl_clear)[1] != clx[1] ||
        ((uint32_t *)map_emplace)[0] != emx[0] || ((uint32_t *)map_emplace)[1] != emx[1]) {
        sceClibPrintf("[cbnav] symbols or helper prologues do not match, designer panels off\n");
        return;
    }
    static const uint32_t cwx[2] = { 0xE92D4FF0, 0xE24DD0B4 }; /* push {r4-fp,lr}; sub sp,sp,#0xb4 */
    static const uint32_t ckx[2] = { 0xE92D4010, 0xE24DD008 }; /* push {r4,lr}; sub sp,sp,#8 */
    cw_orig = (void *)make_trampoline(cw, (uintptr_t)&cw_hook, cwx);
    if (cw_orig)
        check_orig = (void *)make_trampoline(ck, (uintptr_t)&check_hook, ckx);
    sceClibPrintf("[cbnav] designer panels %s, last-item memory %s\n", cw_orig ? "on" : "OFF",
                  check_orig ? "on" : "OFF");
#endif
}
