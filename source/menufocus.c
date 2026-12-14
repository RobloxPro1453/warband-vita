/*
 * menufocus.c - the main menu opens with its first item highlighted for the gamepad.
 *
 * Initial_window (main menu, Game_windows 4) already prepares gamepad focus in activate():
 * rgl_keys.set_controller_state(1) (0x319044), controller layer-0 first widget = tutorial
 * button (+0x1f8 -> ctl +0x4c, 0x31a3c8) and, if that button is enabled, current widget =
 * it, layer 0 (0x31a424/0x31a428; otherwise the last enabled widget of the layer-0 map).
 * check() calls rglWidget_gamepad_controller::update(4) on window +0x140 first (0x31a73c).
 *
 * update() highlights the current widget only when rgl_keys +0xc05 == 0 and +0xc00 == 1
 * (0x127c70..0x127c9c -> 0x127e5c set_active_widget_to_highlight(cur)); otherwise it calls
 * set_active_widget_to_highlight(NULL) (0x127cb4). +0xc05 is the "touch pointer" flag:
 * android_handle_input sets it on a touchscreen ACTION_DOWN (0x254c94, source 0x1002) and
 * every rglKeys::add_android_input_event clears it (0x1dd1a8). activate() empties the event
 * queue (+0xc0c = +0xc08) but leaves +0xc05 alone, so after any touch the menu opens with no
 * highlight; the first D-pad press only then queues event 35 (0x127930, clears the flag) and
 * already moves on in the same frame (0x127e60 -> down neighbour).
 *
 * Fix: on the first check() after each activate() (boot, return from a game, language
 * rebuild) do what that first D-pad press does, before the original check runs:
 *   - current widget missing/hidden/disabled (+0x1bc bit0/1) -> layer-0 first widget, layer 0;
 *   - controller state not 1 -> rglKeys::set_controller_state(1), what activate() set;
 *   - +0xc05 set -> rglKeys::add_android_input_event(35), the engine's own clear.
 * update() in that check() then highlights the item exactly as after a direction press
 * (same set_active_widget_to_highlight call, virtual cursor at its centre, Cross activates).
 * A later touch sets +0xc05 again as before; mouse/touch handling is not touched.
 *
 * Controller (window +0x140): +0 current widget, +0x4c first widget of layer 0, +0x58 layer.
 * rgl_window_manager +0xad4 = highlighted widget (set_active_widget_to_highlight, 0x215060).
 * Addresses and words from the engine's disassembly; hooks check the prologue first and
 * stay off (one log line) on a mismatch.
 */
#include <stdint.h>
#include <psp2/kernel/clib.h>
#include <so_util/so_util.h>

extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);

#define W_CTL      0x140   /* Initial_window: rglWidget_gamepad_controller */
#define C_CUR      0x00
#define C_FIRST0   0x4c
#define C_LAYER    0x58
#define WD_FLAGS   0x1bc   /* bit0/1: hidden / disabled */
#define K_STATE    0xc00   /* rglController_state, 1 = gamepad drives a UI window */
#define K_POINTER  0xc05   /* touch pointer active */
#define WM_HILITE  0xad4
#define EV_PAD_NAV 35      /* read_android_input_events: clears +0xc05 */
#define VERIFY_AT  30      /* check() calls after opening: log whether the highlight held */

static uint8_t *keys, *wm;
static void (*add_event)(void *keys, int ev);
static void (*set_state)(void *keys, int state);
static void (*activate_orig)(uint8_t *w);
static void (*check_orig)(uint8_t *w, float dt);

static uint8_t *opened;    /* window whose first check() after activate() is due */
static uint8_t *verify;
static int verify_left;

static int usable(const uint8_t *wd) {
    return wd && !(wd[WD_FLAGS] & 3);
}

void warband_mission_release_arm(const char *where); /* warband.c early clear */
void warband_mission_release_poll(void);

static void activate_hook(uint8_t *w) {
    activate_orig(w);
    opened = w;
    warband_mission_release_arm("menu");
}

static void check_hook(uint8_t *w, float dt) {
    warband_mission_release_poll();
    if (opened == w) {
        uint8_t *c = w + W_CTL;
        uint8_t *cur = *(uint8_t **)(c + C_CUR), *first = *(uint8_t **)(c + C_FIRST0);
        int state = *(int *)(keys + K_STATE), ptr = keys[K_POINTER];
        opened = NULL;
        sceClibPrintf("[menu] open: state %d pointer %d cur %p first %p layer %d hl %p\n", state, ptr,
                      cur, first, *(int *)(c + C_LAYER), *(void **)(wm + WM_HILITE));
        if (!usable(cur) && usable(first)) {
            *(uint8_t **)(c + C_CUR) = first;
            *(int *)(c + C_LAYER) = 0;
            cur = first;
        }
        if (usable(cur)) {
            if (state != 1)
                set_state(keys, 1);
            if (keys[K_POINTER])
                add_event(keys, EV_PAD_NAV);
            verify = w;
            verify_left = VERIFY_AT;
        }
    }
    check_orig(w, dt);
    if (verify == w && --verify_left <= 0) {
        void *cur = *(void **)(w + W_CTL + C_CUR), *hl = *(void **)(wm + WM_HILITE);
        verify = NULL;
        sceClibPrintf("[menu] after %d frames: cur %p hl %p state %d pointer %d -> %s\n", VERIFY_AT, cur, hl,
                      *(int *)(keys + K_STATE), keys[K_POINTER], cur && hl == cur ? "highlighted" : "NOT highlighted");
    }
}

void menufocus_patch(void) {
    keys = (uint8_t *)so_symbol(&so_mod, "rgl_keys");                                                  /* 0x44faa8 */
    wm = (uint8_t *)so_symbol(&so_mod, "rgl_window_manager");                                          /* 0x3e6188 */
    add_event = (void *)so_symbol(&so_mod, "_ZN7rglKeys23add_android_input_eventE23rglAndroid_input_events"); /* 0x1dd0ac */
    set_state = (void *)so_symbol(&so_mod, "_ZN7rglKeys20set_controller_stateE19rglController_state");  /* 0x1dcf10 */
    uintptr_t act = so_symbol(&so_mod, "_ZN14Initial_window8activateEv");                              /* 0x318fdc */
    uintptr_t chk = so_symbol(&so_mod, "_ZN14Initial_window5checkEf");                                 /* 0x31a72c */
    if (!keys || !wm || !add_event || !set_state || !act || !chk) {
        sceClibPrintf("[menu] symbols missing, main menu focus off\n");
        return;
    }
    static const uint32_t ax[2] = { 0xE92D4FF0, 0xE24DD074 }; /* push {r4-fp,lr}; sub sp,sp,#0x74 */
    static const uint32_t cx[2] = { 0xE92D4010, 0xE1A04000 }; /* push {r4,lr}; mov r4,r0 */
    check_orig = (void *)make_trampoline(chk, (uintptr_t)&check_hook, cx);
    if (check_orig)
        activate_orig = (void *)make_trampoline(act, (uintptr_t)&activate_hook, ax);
    sceClibPrintf("[menu] main menu focus %s\n", check_orig && activate_orig ? "on" : "OFF");
}
