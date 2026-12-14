/*
 * options_patch.c - two rows of the engine's Options window become port settings.
 *
 * The Options window is hardcoded C++ (Options_window::activate builds every row and
 * Options_window::check stores each changed value straight into the rglConfig object
 * `rgl_config`). Adding rows would mean new engine UI code, so two low-value checkboxes
 * are repurposed instead:
 *
 *   "Report Shot Difficulty" (rgl_config+0x5c)  -> "Front Touch Screen"
 *       now loads/stores +0x150 (enable_gamepad_vibration: parsed and saved by
 *       rglConfig, no native reader, no rumble on the Vita). fndk_controls.cpp drops
 *       front touches while it is 0 (main.c sets fndk_front_touch_ptr).
 *   "Report Experience" (rgl_config+0x80)       -> "Türkçe"
 *       now loads/stores +0x144 (enable_version_check: parsed and saved, no native
 *       reader). The box only carries the choice; language.txt (lang.c) is the truth.
 *   "Report Damage" (rgl_config+0x58)           -> "High Quality Textures"
 *       now loads/stores +0xd8 (use_pixel_shaders: parsed and saved, no native reader,
 *       engine default 1, shipped rgl_config.txt has 0). hiresgear.c reads the key from
 *       rgl_config.txt at the next boot (textures load at boot, before Options exist).
 *   "Report Casualties" (rgl_config+0x60)       -> "Cheats" / "Hileler"
 *       now loads/stores +0xC4 (cheat_mode: parsed by rglConfig::process_item 0x33486c,
 *       read live every frame, saved by rglConfig::write; shipped rgl_config.txt has 0).
 *       cheat.c puts the engine's Ctrl cheats on SELECT + a button while it is on.
 *       Not patched with ux0:data/warband/nocheat.
 *
 * The old fields keep their saved values (shot difficulty / experience / damage /
 * casualty messages stay on). Labels come from vtext_table.h (ui_report_shot_difficulty,
 * ui_report_experience, ui_report_damage, ui_report_casualties).
 *
 * Options_window::deactivate also saves rgl_config.txt: the engine itself only writes it
 * on a clean exit, so Options changes were lost when the game was closed from LiveArea.
 *
 * Addresses and words come from a static analysis of the engine; every
 * patch checks the original words first and is skipped on a mismatch.
 */
#include <stdint.h>
#include <stdio.h>
#include <psp2/kernel/clib.h>
#include <so_util/so_util.h>
#include <kubridge.h>
#include "lang.h"
#include "bootcuts.h"

/* Vita3K has no kubridge (see patch.c): the .so text is still writable here. */
#ifdef VITA3K_BUILD
#define kuKernelCpuUnrestrictedMemcpy(d, s, n) sceClibMemcpy((d), (s), (n))
#endif

extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);
int fclose_soloader(FILE *f);

static uintptr_t cfg;                                   /* rgl_config object */
static void *(*open_pcf)(void *bg, const char *name, const char *mode);
static void (*cfg_write)(void *cfg, FILE *f);
static void *basic_game;

static void (*opt_act_orig)(void *w);
static void (*opt_deact_orig)(void *w);
static int lang_row;                                    /* 1 when the language row patch is in */
static int hq_row;                                      /* 1 when the textures row patch is in */
static int cheat_row;                                   /* 1 when the cheats row patch is in */

static void opt_act_hook(void *w) {
    if (lang_row) /* show the current language before the widgets read the field */
        *(volatile int *)(cfg + 0x144) = port_lang()[0] == 't';
    opt_act_orig(w);
}

static void opt_deact_hook(void *w) {
    opt_deact_orig(w);
    if (open_pcf && cfg_write && basic_game) {
        FILE *f = open_pcf(basic_game, "rgl_config.txt", "w");
        if (f) {
            cfg_write((void *)cfg, f);
            fclose_soloader(f);
        }
    }
    if (hq_row) /* hiresgear.c reads it at the next boot */
        sceClibPrintf("[opts] high quality textures %s (next launch)\n", *(volatile int *)(cfg + 0xd8) ? "on" : "off");
    if (cheat_row)
        sceClibPrintf("[opts] cheats %s\n", *(volatile int *)(cfg + 0xC4) ? "on" : "off");
    if (lang_row) {
        int want_tr = *(volatile int *)(cfg + 0x144) != 0;
        if (want_tr != (port_lang()[0] == 't')) {
            sceClibPrintf("[opts] language -> %s\n", want_tr ? "tr" : "en");
            /* never reload here (the window stack is mid-change); lang.c applies it
             * from FrameMove once a safe window is the only one open */
            port_lang_request = want_tr ? PORT_LANG_REQ_TR : PORT_LANG_REQ_EN;
        }
    }
}

static int patch_pair(uintptr_t a, uint32_t a_old, uint32_t a_new, uintptr_t b, uint32_t b_old, uint32_t b_new) {
    if (*(uint32_t *)a != a_old || *(uint32_t *)b != b_old)
        return 0;
    kuKernelCpuUnrestrictedMemcpy((void *)a, &a_new, 4);
    kuKernelCpuUnrestrictedMemcpy((void *)b, &b_new, 4);
    return 1;
}

void options_patch(void) {
    cfg = so_symbol(&so_mod, "rgl_config");
    uintptr_t act = so_symbol(&so_mod, "_ZN14Options_window8activateEv");   /* 0x2a9a18 */
    uintptr_t chk = so_symbol(&so_mod, "_ZN14Options_window5checkEf");      /* 0x2aeaf0 */
    uintptr_t de = so_symbol(&so_mod, "_ZN14Options_window10deactivateEv"); /* 0x2a99e4 */
    open_pcf = (void *)so_symbol(&so_mod, "_ZN10Basic_game25open_personal_common_fileEPcS0_");
    cfg_write = (void *)so_symbol(&so_mod, "_ZN9rglConfig5writeEP7__sFILE");
    basic_game = (void *)so_symbol(&so_mod, "basic_game");
    if (!cfg || !act || !chk || !de) {
        sceClibPrintf("[opts] symbols missing, Options rows unchanged\n");
        return;
    }

    static const uint32_t dx[2] = { 0xE92D4800, 0xE3A01001 }; /* push {fp,lr}; mov r1,#1 */
    static const uint32_t ax[2] = { 0xE92D4FF0, 0xED2D8B0C }; /* push {r4-fp,lr}; vpush {d8-d13} */
    opt_deact_orig = (void *)make_trampoline(de, (uintptr_t)&opt_deact_hook, dx);
    if (!opt_deact_orig) {
        sceClibPrintf("[opts] deactivate hook failed, Options rows unchanged\n");
        return;
    }
    opt_act_orig = (void *)make_trampoline(act, (uintptr_t)&opt_act_hook, ax);

    /* Front touch: ldr r1,[r1,#0x5c] -> #0x150 ; str r0,[r1,#0x5c] -> #0x150 */
    int touch = patch_pair(act + 0x3AB8, 0xE591105C, 0xE5911150, chk + 0x798, 0xE581005C, 0xE5810150);
    /* Language: ldr r1,[sl,#0x80] -> #0x144 ; str r0,[r1,#0x80] -> #0x144 (needs the activate hook) */
    if (opt_act_orig)
        lang_row = patch_pair(act + 0x3C10, 0xE59A1080, 0xE59A1144, chk + 0x818, 0xE5810080, 0xE5810144);
    /* High quality textures: ldr r1,[r5,#0x58] -> #0xd8 ; str r0,[r1,#0x58] -> #0xd8 */
    hq_row = patch_pair(act + 0x39FC, 0xE5951058, 0xE59510D8, chk + 0x758, 0xE5810058, 0xE58100D8);
    /* Cheats: ldr r1,[sl,#0x60] -> #0xc4 ; str r0,[r1,#0x60] -> #0xc4 (rows at 0x2ad578 / 0x2af2c8) */
    if (!port_flag("nocheat"))
        cheat_row = patch_pair(act + 0x3B60, 0xE59A1060, 0xE59A10C4, chk + 0x7D8, 0xE5810060, 0xE58100C4);
    sceClibPrintf("[opts] touch row %s, language row %s, textures row %s, cheats row %s, config save on close\n",
                  touch ? "on" : "OFF", lang_row ? "on" : "OFF", hq_row ? "on" : "OFF",
                  cheat_row ? "on" : port_flag("nocheat") ? "off (nocheat)" : "OFF");
}
