/*
 * tapconfirm.c - a tap on the front touch screen continues where the engine waits for a click.
 *
 * fndk_controls.cpp counts front-panel taps (one finger, < 350 ms, moved <= 24 px) in
 * fndk_front_taps, only while Options > "Front Touch Screen" is on (see options_patch.c).
 * rglKeys::tick turns a new count into tap_now for one frame; the first window below that
 * can use it consumes it:
 *
 *   Conversation_window::check  with fewer than 2 choices (+0x1320): the engine continues
 *       on a release of key slot 0 (cur +0, prev +0x400 of rgl_keys) -> fake that release.
 *   Yes_no_window::check        without a "no" button (+0x1d4 == NULL): it confirms on an
 *       ENTER press (slot 66: cur +0x108, prev +0x508) -> fake that press.
 *   Map_window::check           while the map's pause timer runs (cur_game +0x14330 > 0 and
 *       +0x14338 != 0): do what its own click branch does (timer = 0,
 *       rgl_keys.set_controller_state(0)) before the original check.
 *   Tactical_window::check      in a mission, when the focus prompt shows an action line
 *       (Talk/Use/Open/Equip/Mount: window +0x4ac != 0, set by update_focus_object) and the
 *       player controls the agent (rgl_keys +0xC00 == 3): fake a press of gk_action's pad
 *       slot (game_keys[4].pad = BUTTON_Y = 100, i.e. Triangle) for that check, then a
 *       release edge on the next frame, the same as a short Triangle tap. The keyboard slot
 *       (game_keys[4].key, F) is not used: handle_user_input rewrites it every frame.
 *
 * Faked key bytes are restored right after the original check, so nothing else sees them.
 *
 * rglKeys::tick also drives the SELECT cheats (cheat.c); the Map_window and
 * Tactical_window hooks tell it which of the two is the top window.
 *
 * World map "find my party" (SELECT + Circle, fndk_controls.cpp): cur_game +0x6d8 (byte) makes
 * Map_window::update_map_camera (0x3254c4) follow the party at +0x6d4. Panning with the stick
 * (get_map_camera_input 0x324498) writes 0 there and +0x6d4 = +0x6c8 (the player's party);
 * Map_window::activate (0x31dcc0) writes 1, which is why the camera comes back after a menu. The
 * hook does what activate does, before the original check: +0x6d4 = +0x6c8, +0x6d8 = 1. The map
 * hook also stamps fndk_map_seen_us so the pad thread only takes SELECT + Circle on the map.
 *
 * No touch sticks in missions: see touchstick_hook below (front touch no longer moves the player
 * or turns the camera in a mission; taps, menus and the map are unchanged).
 *
 * Diagnostics only: Conversation_window::activate is hooked to log "[conv] activate"
 * with the GL swap count and whether the Talk came from a tap (the "green flash on the
 * first Talk" report: tells a tap-only flash from a render-side one).
 * Addresses and words come from the engine's disassembly; every hook checks the original
 * prologue first and is skipped on a mismatch.
 */
#include <stdint.h>
#include <stdio.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <so_util/so_util.h>
#include <kubridge.h>
#include "bootcuts.h"

extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);

extern volatile uint32_t fndk_front_taps; /* fndk_controls.cpp */
extern volatile uint32_t fndk_map_seen_us, fndk_map_center_n; /* fndk_controls.cpp */
/* The double-Circle latch asks "map check in this or the previous game frame" instead of "in the
 * last 250 ms": a long map frame (weekly trade scripts 0.7-1.1 s) no longer ends it; leaving the map
 * still ends it after one frame without the check. Frames: perfgame.c pg_game_frames
 * (Render3DEnvironment). Off: nolatchframes (250 ms as before). */
extern volatile uint32_t fndk_map_seen_frame;
/* Rear touch weapon switch (fndk_controls.cpp pollRear): "in battle" = this hook ran in this or the
 * previous game frame. Stamped always; the pad thread reads it only with the reartouch switch. */
extern volatile uint32_t fndk_tac_seen_us, fndk_tac_seen_frame;
extern const volatile uint32_t *volatile fndk_game_frame_ptr;
extern volatile uint32_t pg_game_frames; /* perfgame.c */
int port_flag(const char *name);         /* bootcuts.c */

static uint8_t *keys;                     /* rgl_keys object */
static uint8_t **cur_game_p;              /* cur_game (pointer variable) */
static void (*set_ctrl_state)(void *keys, int state);

static uint32_t taps_seen;
static int tap_now;                       /* a tap arrived since the last rglKeys::tick */
static uint32_t center_seen;
static int center_now;                    /* SELECT + Circle on the map since the last rglKeys::tick */

static void (*tick_orig)(void *k, float dt);
static void (*conv_orig)(uint8_t *w, float dt);
static void (*yesno_orig)(uint8_t *w, float dt);
static void (*map_orig)(uint8_t *w, float dt);
static int (*tac_orig)(uint8_t *w, float dt);

static uint8_t *gkeys;                    /* game_keys: {key, pad} x 52, gk_action = [4] */

extern volatile uint32_t gl_swap_count;   /* gl_mt_gen.c */
static void (*cact_orig)(void *w);
static uint32_t use_tap_swap = ~0u;       /* gl_swap_count at the last tap-Talk/Use */

void convshot_event(int what, uint32_t swap); /* convshot.c: 0 touchrect, 1 tap use, 2 activate */
void cheat_ctx(int ctx);                      /* cheat.c: 1 map, 2 battle */
void cheat_tick(uint8_t *keys);               /* cheat.c: key pulses, right after rglKeys::tick */

static void cact_hook(void *w) {
    static unsigned n;
    uint32_t sw = gl_swap_count;
    int tap = use_tap_swap != ~0u && sw - use_tap_swap < 8;
    sceClibPrintf("[conv] activate #%u at swap %u, %s\n", ++n, (unsigned)sw, tap ? "tap" : "button/other");
    convshot_event(2, sw);
    use_tap_swap = ~0u;
    cact_orig(w);
}
static int use_release = -1;              /* slot that gets a fake release edge next frame */

/* Engine bug fix: rglWindow_manager::tick (0x25e13c..0x25e2b4) sends a widget press
 * (msg 16) for a touch DOWN only while +0xe95 is set and a release (msg 8) for an UP only while
 * +0xe94 is set, clearing each flag after use; android_handle_input sets +0xe94 on DOWN and +0xe95
 * on UP. A tap whose DOWN and UP land in the same frame leaves both flags 0, so the next tap that
 * spans frames gets no press: no click, and its release hits a button that was never pressed (the
 * "light tap does nothing, firm tap works" on conversation choices). rglKeys::tick runs after the
 * wm tick and before FrameMove empties the queue (0x258f2c), so the queue is still readable here:
 * set both flags from this frame's last DOWN/UP of pointer 0, i.e. what a frame-spanning tap
 * would have left. Frames with only MOVE events or none are left alone. */
#define K_TQ_B   0xc28  /* pointer-0 touch event queue (vector<int>): 0 DOWN, 1 UP, 2 MOVE */
#define K_TQ_E   0xc2c
#define K_T_DOWN 0xe94  /* wm tick sends release (msg 8) for an UP only while set */
#define K_T_UP   0xe95  /* wm tick sends press (msg 16) for a DOWN only while set */

static void tick_hook(void *k, float dt) {
    static int init;
    tick_orig(k, dt);
    if (!init) {                          /* first touch after boot gets its press too */
        keys[K_T_UP] = 1;
        init = 1;
    }
    int *qb = *(int **)(keys + K_TQ_B), *qe = *(int **)(keys + K_TQ_E);
    if (qb && qe > qb && qe - qb < 4096)
        for (int *p = qe; p-- > qb;) {
            if (*p == 0) { keys[K_T_DOWN] = 1; keys[K_T_UP] = 0; break; } /* finger down: release owed */
            if (*p == 1) { keys[K_T_DOWN] = 0; keys[K_T_UP] = 1; break; } /* finger up: next DOWN presses */
        }
    uint32_t t = fndk_front_taps;
    tap_now = t != taps_seen;
    taps_seen = t;
    uint32_t c = fndk_map_center_n;
    center_now = c != center_seen;
    center_seen = c;
    cheat_tick(keys); /* SELECT cheats (no-op unless cheat_mode is on) */
}

static void conv_hook(uint8_t *w, float dt) {
    if (tap_now && *(int *)(w + 0x1320) < 2) {
        int cur = *(int *)(keys + 0x000), prev = *(int *)(keys + 0x400);
        *(int *)(keys + 0x000) = 0; /* slot 0 released this frame */
        *(int *)(keys + 0x400) = 1;
        conv_orig(w, dt);
        *(int *)(keys + 0x000) = cur;
        *(int *)(keys + 0x400) = prev;
        tap_now = 0;
        return;
    }
    conv_orig(w, dt);
}

static void yesno_hook(uint8_t *w, float dt) {
    if (tap_now && *(void **)(w + 0x1d4) == NULL) {
        int cur = *(int *)(keys + 0x108), prev = *(int *)(keys + 0x508);
        *(int *)(keys + 0x108) = 1; /* ENTER pressed this frame */
        *(int *)(keys + 0x508) = 0;
        yesno_orig(w, dt);
        *(int *)(keys + 0x108) = cur;
        *(int *)(keys + 0x508) = prev;
        tap_now = 0;
        return;
    }
    yesno_orig(w, dt);
}

void warband_mission_release_poll(void); /* warband.c early clear */
static void map_hook(uint8_t *w, float dt) {
    uint8_t *g = *cur_game_p;
    warband_mission_release_poll();
    cheat_ctx(1);
    fndk_map_seen_frame = pg_game_frames; /* before the time stamp the pad thread tests first */
    fndk_map_seen_us = sceKernelGetProcessTimeLow();
    if (center_now && g) { /* as Map_window::activate does */
        *(int *)(g + 0x6d4) = *(int *)(g + 0x6c8);
        g[0x6d8] = 1;
        center_now = 0;
        sceClibPrintf("[map] SELECT+Circle: camera back on party %d\n", *(int *)(g + 0x6c8));
    }
    if (tap_now && g && *(float *)(g + 0x14330) > 0.f && *(int *)(g + 0x14338) != 0) {
        *(float *)(g + 0x14330) = 0.f;
        set_ctrl_state(keys, 0);
        tap_now = 0;
    }
    map_orig(w, dt);
}

static int use_slot(void) {
    int s = *(int *)(gkeys + 4 * 8 + 4);  /* game_keys[4].pad: BUTTON_Y = 100 (Triangle) */
    return (s < 0 || s > 255) ? -1 : s;
}

/* Green-boxes proof: rglTouch_screen_controller::update (called at the start of every
 * Tactical_window::check) creates two debug meshes of its virtual-stick touch zones on the first
 * frame a touch is down in a mission and queues them for that one frame (the "green flash on the
 * first Talk": lower-left and lower-right 30% x 50% of the screen, 0xAA00FF00). The mesh slots
 * are Tactical_window +0x2a8/+0x2ac (controller +0x14/+0x18). Logged once when the first one
 * appears; never with the fix (tapconfirm_patch). */
static int touchrect_seen;
static void touchrect_check(uint8_t *w) {
    if (touchrect_seen || !*(void *const *)(w + 0x2a8))
        return;
    touchrect_seen = 1;
    sceClibPrintf("[touchrect] debug rects created at swap %u (c05 %d)\n", (unsigned)gl_swap_count, keys[0xc05]);
    convshot_event(0, gl_swap_count);
}

static int tac_hook(uint8_t *w, float dt) {
    int s, r, *cur, *prev;
    cheat_ctx(2);
    fndk_tac_seen_frame = pg_game_frames; /* before the time stamp the pad thread tests first */
    fndk_tac_seen_us = sceKernelGetProcessTimeLow();
    if (use_release >= 0) {               /* frame after a tap: release edge (stops item use) */
        s = use_release;
        use_release = -1;
        cur = (int *)(keys + s * 4);
        prev = (int *)(keys + 0x400 + s * 4);
        if (*cur == 0 && *prev == 0) {
            *prev = 1;
            r = tac_orig(w, dt);
            *prev = 0;
            touchrect_check(w);
            return r;
        }
    }
    if (tap_now && *(int *)(keys + 0xC00) == 3 && *(int *)(w + 0x4ac) != 0 && (s = use_slot()) >= 0) {
        cur = (int *)(keys + s * 4);
        prev = (int *)(keys + 0x400 + s * 4);
        if (*cur == 0 && *prev == 0) {    /* Triangle not physically held */
            *cur = 1;                     /* pressed this frame */
            /* stamp before the call: the conversation may be activated inside it */
            use_tap_swap = gl_swap_count;
            convshot_event(1, use_tap_swap);
            r = tac_orig(w, dt);
            touchrect_check(w);
            *cur = 0;
            tap_now = 0;                  /* the window that opens must not see the same tap */
            use_release = s;
            sceClibPrintf("[tap] use (focus type %d)\n", *(int *)(w + 0x4a0));
            return r;
        }
    }
    r = tac_orig(w, dt);
    touchrect_check(w);
    return r;
}

/* Fix for the green boxes: rglTouch_screen_controller::update+0x84c (0x2cab94)
 * "beq 0x2cae1c" (skip when rgl_keys+0xc05, the touch-pointer flag, is 0) becomes "b 0x2cae1c":
 * the mesh create/render block (0x2cab98-0x2cae18) never runs. 0x2cae1c is that block's own loop
 * step; r9 (set before the loop) is reloaded after it, nothing else live is set in the block.
 * The touch-zone tracking before it is unchanged. The slots stay NULL: no 2 x 0x310 B meshes.
 * so_patch runs before so_flush_caches. Off with ux0:data/warband/noflashfix (A/B). */
static void flashfix_patch(void) {
    uintptr_t tsu = so_symbol(&so_mod, "_ZN26rglTouch_screen_controller6updateEv"); /* 0x2ca348 */
    const char *how;
    if (port_flag("noflashfix"))
        how = "SHOWN (noflashfix)";
    else if (!tsu || *(uint32_t *)(tsu + 0x84c) != 0x0A0000A0)
        how = "SHOWN (patch site mismatch)";
    else {
        uint32_t b = 0xEA0000A0; /* b 0x2cae1c */
        kuKernelCpuUnrestrictedMemcpy((void *)(tsu + 0x84c), &b, 4);
        how = "off (fix)";
    }
    sceClibPrintf("[tap] touch rects %s\n", how);
}

/* No touch sticks in missions. The Android build has two invisible virtual sticks in every
 * mission: Tactical_window +0x294 is an rglTouch_screen_controller whose +0 / +4 point to the left
 * (move) and right (camera) stick state, +8..+10 a vector of 28-byte touch rects. Tactical_window::
 * activate (0x2c3db8..0x2c3e90) resets both sticks and adds rect type 0 (x 0-0.3, y 0.5-1: left) and
 * type 1 (x 0.7-1, y 0.5-1: right); check adds a type 2 rect (the action key) every frame.
 * rglTouch_screen_controller::update (0x2ca348, only caller Tactical_window::check 0x2c4010, before
 * handle_user_input 0x2c49ec) walks rgl_keys' 20 pointer records (32 bytes from +0xc14: +0 down
 * byte, +4/+8 x/y, +0x14 event queue) and keeps the down byte from this frame's DOWN/UP events. A
 * stick takes the first pointer that is down inside its rect (stick +0 = pointer, +16/+20 anchor,
 * +24/+28 current position, +32.. history) and lets go only when it sees that pointer's UP or the
 * pointer leaves the rect. handle_user_input turns current - anchor into movement (0x2cafbc: beyond
 * +-10 px = move key, OR'ed with the pad's left stick) and camera turn (0x2cbfc4, added to the pad's
 * right stick). The queue is emptied every frame (FrameMove 0x258f2c) and update only runs while a
 * mission window is checked, so an UP that arrives in a menu, conversation or loading frame is never
 * seen: the down byte stays 1 and the stick stays held (the player walked on by himself after
 * entering a village by tapping the menu; only a new tap in the stick's rect stopped it).
 * Fix: after the original update, both sticks are put back in the released state that update itself
 * writes on an UP (2ca8d4 / 2caa30: pointer -1, +4 = 0, +12 = -1, +16..+60 = -1.0f), so
 * handle_user_input always sees a zero offset and only the pad moves the player and the camera. The
 * pointer records, the action rect and everything else update does stay as they were: tap counting
 * (fndk_front_taps, tap-to-talk above), menus and the map do not go through this function. */
static void (*tsu_orig)(uint8_t *ctrl);

static void stick_release(uint8_t *s) {
    if (!s)
        return;
    *(int *)(s + 0) = -1;
    *(int *)(s + 4) = 0;
    *(int *)(s + 12) = -1;
    for (int o = 16; o < 64; o += 4)
        *(float *)(s + o) = -1.f;
}

static void touchstick_hook(uint8_t *ctrl) {
    tsu_orig(ctrl);
    stick_release(*(uint8_t **)(ctrl + 0));
    stick_release(*(uint8_t **)(ctrl + 4));
}

static void touchstick_patch(void) {
    uintptr_t tsu = so_symbol(&so_mod, "_ZN26rglTouch_screen_controller6updateEv"); /* 0x2ca348 */
    static const uint32_t ux[2] = { 0xE92D4FF0, 0xED2D8B10 }; /* push {r4-fp,lr}; vpush {d8-d15} */
    const char *how;
    if (port_flag("notouchstick"))
        how = "on (notouchstick)";
    else if (!tsu || !(tsu_orig = (void *)make_trampoline(tsu, (uintptr_t)&touchstick_hook, ux)))
        how = "on (hook failed)";
    else
        how = "off in missions (pad only)";
    sceClibPrintf("[tap] touch sticks %s\n", how);
}

void convshot_init(void); /* convshot.c */

void tapconfirm_patch(void) {
    keys = (uint8_t *)so_symbol(&so_mod, "rgl_keys");                                 /* 0x44faa8 */
    cur_game_p = (uint8_t **)so_symbol(&so_mod, "cur_game");                           /* 0x7b1904 */
    set_ctrl_state = (void *)so_symbol(&so_mod, "_ZN7rglKeys20set_controller_stateE19rglController_state"); /* 0x1dcf10 */
    uintptr_t tick = so_symbol(&so_mod, "_ZN7rglKeys4tickEf");                       /* 0x25e910 */
    uintptr_t conv = so_symbol(&so_mod, "_ZN19Conversation_window5checkEf");          /* 0x2b1940 */
    uintptr_t yesno = so_symbol(&so_mod, "_ZN13Yes_no_window5checkEf");              /* 0x31d050 */
    uintptr_t map = so_symbol(&so_mod, "_ZN10Map_window5checkEf");                   /* 0x31fe68 */
    uintptr_t tac = so_symbol(&so_mod, "_ZN15Tactical_window5checkEf");              /* 0x2c3f78 */
    uintptr_t cact = so_symbol(&so_mod, "_ZN19Conversation_window8activateEv");      /* 0x2af904 */
    gkeys = (uint8_t *)so_symbol(&so_mod, "game_keys");                               /* 0x7b9720 */
    touchstick_patch(); /* does not need the tap hooks below */
    if (!keys || !tick) {
        sceClibPrintf("[tap] symbols missing, tap to continue off\n");
        return;
    }

    static const uint32_t tx[2] = { 0xE92D4070, 0xED2D8B02 }; /* push {r4-r6,lr}; vpush {d8} */
    static const uint32_t cx[2] = { 0xE92D4FF0, 0xE24DD0CC }; /* push {r4-fp,lr}; sub sp,sp,#0xcc */
    static const uint32_t yx[2] = { 0xE92D48F0, 0xE1A04000 }; /* push {r4-r7,fp,lr}; mov r4,r0 */
    static const uint32_t mx[2] = { 0xE92D4FF0, 0xED2D8B06 }; /* push {r4-fp,lr}; vpush {d8-d10} */
    static const uint32_t wx[2] = { 0xE92D4FF0, 0xED2D8B08 }; /* push {r4-fp,lr}; vpush {d8-d11} */
    tick_orig = (void *)make_trampoline(tick, (uintptr_t)&tick_hook, tx);
    if (!tick_orig) {
        sceClibPrintf("[tap] rglKeys::tick hook failed, tap to continue off\n");
        return;
    }
    if (conv)
        conv_orig = (void *)make_trampoline(conv, (uintptr_t)&conv_hook, cx);
    if (yesno)
        yesno_orig = (void *)make_trampoline(yesno, (uintptr_t)&yesno_hook, yx);
    if (map && cur_game_p && set_ctrl_state)
        map_orig = (void *)make_trampoline(map, (uintptr_t)&map_hook, mx);
    if (tac && gkeys)
        tac_orig = (void *)make_trampoline(tac, (uintptr_t)&tac_hook, wx);
    static const uint32_t ax[2] = { 0xE92D4FF0, 0xED2D8B0A }; /* push {r4-fp,lr}; vpush {d8-d12} */
    if (cact)
        cact_orig = (void *)make_trampoline(cact, (uintptr_t)&cact_hook, ax);
    sceClibPrintf("[tap] conversation %s, yes/no %s, map %s, use %s, conv log %s\n",
                  conv_orig ? "on" : "OFF", yesno_orig ? "on" : "OFF", map_orig ? "on" : "OFF",
                  tac_orig ? "on" : "OFF", cact_orig ? "on" : "OFF");
    /* double-Circle latch on game frames */
    int lf = !port_flag("nolatchframes");
    fndk_game_frame_ptr = lf ? &pg_game_frames : NULL;
    sceClibPrintf("[tap] c83 double-Circle latch: %s\n",
                  lf ? "game frames (map check this or last frame)" : "250 ms (nolatchframes)");
    flashfix_patch();
    convshot_init();
}
