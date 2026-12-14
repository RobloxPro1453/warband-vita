/*
 * ctlcheat.c - the cheat buttons listed on the Options > Controls tab, under the Vita button
 * picture, while cheats are on (Options "Cheats", rgl_config+0xC4; cheat.c).
 *
 * Controls_window::activate (0x29c8b0) builds the tab every time it is opened: its container is at
 * this+0x1b8, the "gamepad_layout" picture (image widget at this+0x4a8) at (0.1, -0.01), size
 * (moved up to (0.1, 0.024) while cheats are on; text y 0.162, step 0.020)
 * 0.61 x 0.775; the drawn part of the picture ends at about 4/5 of its height, the band under it
 * stays empty. After the engine's activate, one text widget per line is added to the same container
 * with the engine's own widget_create_text (0x131d24: position, size, then set_text and add_child;
 * text without the "ui_" prefix is shown as it is), left aligned (set_text_flags 4, as the graphics
 * options labels). The engine deletes them with the window. Turkish when port_lang() is "tr",
 * English otherwise. Only this tab; nothing anywhere else.
 * Off: ux0:data/warband/noctlcheat (and nocheat, which removes the cheats themselves).
 */
#include <stdint.h>
#include <string.h>
#include <psp2/kernel/clib.h>
#include <so_util/so_util.h>
#include "bootcuts.h"
#include "lang.h"

extern so_module so_mod;
extern volatile int *fndk_cheat_ptr; /* fndk_controls.cpp: rgl_config+0xC4, NULL = off */
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);

static void *(*str_ctor)(void *s, const char *c);
static void *(*str_dtor)(void *s);
static void *(*create_text)(void *container, const void *name, const void *text, const float *x, const float *y,
                            const float *size);
static void (*set_position)(void *w, const float *xy); /* rglWidget_base::set_position(rglVec2 const&), 0x2150bc */
static uintptr_t widget_vptr;                          /* vtable for rglWidget_base + 8 (0x3d36a8) */

/* Widget units: x 0..1 over the 960 px width, y 0..0.75 over the 544 px height (725 px per unit), y up.
 * A text widget's y is the bottom of its line: at size s the glyphs reach about s above it (0.0165 = 12 px).
 * The window's bottom frame starts at y 0.033 (row 520). */
static int close_to(float a, float b) {
    float d = a - b;
    return d < 0.001f && d > -0.001f;
}

/* Moves the picture 0.034 (24 px) up, same size: its captions end at y 0.189 instead of 0.155. Only when it
 * is the plain rglWidget_base activate made at (0.1, -0.01), 0.61 x 0.775 (0x29d9d4..0x29dbd8). set_position
 * and set_size tell the container (update_child), the same path activate takes. */
static int move_picture(uint8_t *img) {
    const float *pos = (const float *)(img + 0x1a4), *sz = (const float *)(img + 0x1ac);
    if (!set_position || !widget_vptr || *(uintptr_t *)img != widget_vptr || !close_to(pos[0], 0.1f) ||
        !close_to(pos[1], -0.01f) || !close_to(sz[0], 0.61f) || !close_to(sz[1], 0.775f))
        return 0;
    static const float p[2] = { 0.1f, 0.024f }, sz2[2] = { 0.61f, 0.775f };
    set_position(img, p);
    void (**vt)(void *, const float *) = *(void (***)(void *, const float *))img;
    vt[0x78 / 4](img, sz2); /* rglWidget_base::set_size, as activate calls it (0x29dbcc) */
    return 1;
}

static const char *const lines_en[] = {
    "Cheats: hold SELECT and press",
    "Battle: Square heals you, then your horse | Triangle: all enemies down",
    "Circle: enemies flee | Right: one enemy down | Left: slow motion on/off",
    "Map: Triangle shows all parties",
    "Teleport: pan the camera to empty ground, then SELECT+Cross",
    "Inventory: Square +1000 gold | Party: Square +210 XP to the selected troops",
    "Character: Square +1000 XP | Triangle: next level | Circle: +50 to all weapon skills",
};
static const char *const lines_tr[] = {
    "Hileler: SELECT basılıyken",
    "Savaş: Kare seni, sonra atını iyileştirir | Üçgen: bütün düşmanlar yere",
    "Daire: düşmanlar kaçar | Sağ: bir düşman yere | Sol: ağır çekim aç/kapat",
    "Harita: Üçgen bütün birlikleri gösterir",
    "Işınlanma: kamerayı boş araziye kaydır, sonra SELECT+Çarpı",
    "Envanter: Kare +1000 altın | Birlik: Kare seçili askerlere +210 deneyim",
    "Karakter: Kare +1000 deneyim | Üçgen: sonraki seviye | Daire: bütün silah becerilerine +50",
};
#define N_LINES (sizeof(lines_en) / sizeof(lines_en[0]))

static void (*activate_orig)(uint8_t *self);
static void activate_hook(uint8_t *self) {
    activate_orig(self);
    if (!fndk_cheat_ptr || !*fndk_cheat_ptr)
        return;
    void *cont = *(void **)(self + 0x1b8);
    uint8_t *img = *(uint8_t **)(self + 0x4a8);
    if (!cont || !img)
        return;
    int tr = port_lang()[0] == 't';
    const char *const *lines = tr ? lines_tr : lines_en;
    /* picture moved: 12 px text 14.5 px apart; not moved: smaller text under its captions */
    int moved = move_picture(img);
    float x = 0.1f, size = moved ? 0.0165f : 0.0135f;
    float y0 = moved ? 0.162f : 0.133f, step = moved ? 0.020f : 0.0158f;
    static const unsigned flags = 4; /* left aligned */
    unsigned made = 0;
    for (unsigned i = 0; i < N_LINES; i++) {
        float y = y0 - step * (float)i;
        char nm[24];
        sceClibSnprintf(nm, sizeof(nm), "port_cheat_%u", i);
        uint64_t name[0x100 / 8], text[0x100 / 8]; /* rglString is 0x90 bytes */
        str_ctor(name, nm);
        str_ctor(text, lines[i]);
        uint8_t *w = create_text(cont, name, text, &x, &y, &size);
        str_dtor(text);
        str_dtor(name);
        if (!w)
            continue;
        void (**vt)(void *, const void *) = *(void (***)(void *, const void *))w;
        vt[0x88 / 4](w, &flags); /* rglWidget_base::set_text_flags */
        made++;
    }
    sceClibPrintf("[cheat] Controls tab: %u lines of cheat buttons (%s, picture %s)\n", made, tr ? "tr" : "en",
                  moved ? "moved up" : "not moved, small text");
}

void ctlcheat_patch(void) {
    if (port_flag("nocheat") || port_flag("noctlcheat")) {
        sceClibPrintf("[cheat] Controls tab list off (%s)\n", port_flag("nocheat") ? "nocheat" : "noctlcheat");
        return;
    }
    str_ctor = (void *)so_symbol(&so_mod, "_ZN9rglStringC1EPKc");
    str_dtor = (void *)so_symbol(&so_mod, "_ZN9rglStringD1Ev");
    create_text = (void *)so_symbol(&so_mod, "_Z18widget_create_textP19rglContainer_widgetRK9rglStringS3_RKfS5_S5_");
    set_position = (void *)so_symbol(&so_mod, "_ZN14rglWidget_base12set_positionERK7rglVec2");
    if (set_position && ((uintptr_t)set_position != so_mod.text_base + 0x2150bc ||
                         *(uint32_t *)set_position != 0xE92D4010)) /* push {r4, lr} */
        set_position = NULL;
    uintptr_t wv = so_symbol(&so_mod, "_ZTV14rglWidget_base"); /* 0x3d36a0 */
    widget_vptr = wv ? wv + 8 : 0;
    uintptr_t a = so_symbol(&so_mod, "_ZN15Controls_window8activateEv");
    static const uint32_t ax[2] = { 0xE92D4FF0, 0xED2D8B06 }; /* push {r4-fp,lr}; vpush {d8-d10} */
    if (str_ctor && str_dtor && create_text && a == so_mod.text_base + 0x29c8b0 &&
        *(uint32_t *)(create_text) == 0xE92D4FF0)
        activate_orig = (void *)make_trampoline(a, (uintptr_t)&activate_hook, ax);
    sceClibPrintf("[cheat] Controls tab list %s\n", activate_orig ? "hooked" : "NOT hooked");
}
