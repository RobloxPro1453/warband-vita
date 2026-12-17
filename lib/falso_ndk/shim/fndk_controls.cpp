/*
 * shim/fndk_controls.cpp
 *
 * Copyright (C) 2023 Volodymyr Atamanenko
 * Copyright (C) 2026 Ellie J Turner
 * Modified for the Mount & Blade: Warband Vita port (2026).
 *
 * Licensed under the Apache License, Version 2.0.
 * See the LICENSE file for details.
 */

#include "shim/fndk_controls.h"

#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <stdio.h>
#include <cstring>
#include <psp2/kernel/clib.h>

#include "android/keycodes.h"
#include "android/AInput.h"

extern "C" {
    float L_INNER_DEADZONE __attribute__((weak)) = 0.20f;
    float R_INNER_DEADZONE __attribute__((weak)) = 0.20f;
    int fndk_button_event_source __attribute__((weak)) = AINPUT_SOURCE_GAMEPAD;
}

#define L_OUTER_DEADZONE 0.99f
#define R_OUTER_DEADZONE 0.99f

#define BACK_TOUCH_MARGIN 100

AInputQueue * inputQueue;
SceTouchPanelInfo panelInfoBack;

void pollTouch();
void pollPad();

float lerp(float x1, float y1, float x3, float y3, float x2) {
    return ((x2-x1)*(y3-y1) / (x3-x1)) + y1;
}

float coord_normalize(float val, float deadzone_min, float deadzone_max) {
    float sign = (val < 0) ? -1.0f : 1.0f;

    if (fabsf(val) < deadzone_min) return 0.f;
    if (fabsf(val) > deadzone_max) return 1.0f*sign;
    return lerp(0.f, deadzone_min * sign, 1.0f*sign, deadzone_max*sign, val);
}

void fndk_controls_init(AInputQueue * queue) {
    // Enable analog sticks and touchscreen
    sceCtrlSetSamplingModeExt(SCE_CTRL_MODE_ANALOG_WIDE);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, SCE_TOUCH_SAMPLING_STATE_START);

    sceTouchGetPanelInfo(SCE_TOUCH_PORT_BACK, &panelInfoBack);

    inputQueue = queue;

    SceUID t = sceKernelCreateThread("fndk_controls_poll", fndk_controls_poll, 64, 32*1024, 0, 0, nullptr);
    sceKernelStartThread(t, 0, nullptr);
}

int fndk_controls_poll(SceSize args, void * argp) {
    while (1) {
        pollPad();
        pollTouch();
        sceKernelDelayThread(16666);
    }
}

SceTouchData touch_old;
SceTouchData touch;
inputEvent ev;
int numPointersDown = 0;

int getIdxById(inputEvent * e, int id) {
    for (int i = 0; i < e->motion_ptrcount; ++i) {
        if (e->motion_ptridx[i] == id) {
            return i;
        }
    }
    return -1;
}

void removeById(inputEvent * e, int id) {
    int idx = getIdxById(e, id);

    inputEvent ev_backup = *e;
    memset(e->motion_ptridx, 0, sizeof(e->motion_ptridx));
    memset(e->motion_x, 0, sizeof(e->motion_x));
    memset(e->motion_y, 0, sizeof(e->motion_y));
    e->motion_ptrcount--;

    int u = 0;
    for (int i = 0; i < ev_backup.motion_ptrcount; ++i) {
        if (i == idx) continue;
        e->motion_ptridx[u] = ev_backup.motion_ptridx[i];
        e->motion_x[u] = ev_backup.motion_x[i];
        e->motion_y[u] = ev_backup.motion_y[i];
        u++;
    }
}

// Vita touch ids just keep incrementing from 0 to 127 and wrap but Android
// reuses the lowest free id and games might index arrays by it. So map every
// contact to a small "slot" and report that as the pointer id instead.
#define MAX_POINTERS 10
static int slot_hw_id[MAX_POINTERS] = {
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1
};

static int slotByHwId(int hw_id) {
    for (int i = 0; i < MAX_POINTERS; ++i) {
        if (slot_hw_id[i] == hw_id) return i;
    }
    return -1;
}

static int slotAlloc(int hw_id) {
    for (int i = 0; i < MAX_POINTERS; ++i) {
        if (slot_hw_id[i] == -1) {
            slot_hw_id[i] = hw_id;
            return i;
        }
    }
    return -1;
}

// rgl_config.enable_gamepad_vibration (+0x150), repurposed as "front touch on/off"; null = always on.
extern "C" { volatile int *fndk_front_touch_ptr = nullptr; }

// Set while a system dialog (IME) owns the input; see pollPad().
extern "C" { volatile int fndk_input_suspended = 0; }
static bool input_blocked = false;

// Front-panel taps (one finger, short, barely moved): source/tapconfirm.c turns each
// one into "continue" in dialogs and on the map. Counted here, read by the game thread.
#define TAP_MAX_US    350000
#define TAP_MAX_MOVE  24.f
extern "C" { volatile uint32_t fndk_front_taps = 0; }
// polls left of an injected centre touch (remote test hook, see pollTouch).
extern "C" { volatile int fndk_injected_touch = 0; }
static uint32_t tap_t0 = 0;
static float tap_x0 = 0.f, tap_y0 = 0.f;
static int tap_ok = 0;

void pollTouch() {
    memcpy(&touch_old, &touch, sizeof(touch_old));

    int numPointersMoved = 0;

    sceTouchPeek(SCE_TOUCH_PORT_FRONT, &touch, 1);
    // Test hook (press.req "touch", source/main.c): a contact at the screen centre for that
    // many polls. Hardware ids are 0-127, so 200 never collides. Before the Options check below,
    // which still blocks it when the front panel is off.
    if (fndk_injected_touch > 0 && touch.reportNum == 0) {
        touch.reportNum = 1;
        touch.report[0].id = 200;
        touch.report[0].x = 960;
        touch.report[0].y = 544;
        fndk_injected_touch--;
    }
    // Options > "Front Touch Screen" (rgl_config+0x150, see patch.c) turns the front panel off.
    if (input_blocked || (fndk_front_touch_ptr && *fndk_front_touch_ptr == 0)) {
        touch.reportNum = 0; // lifts any finger still down
        tap_ok = 0;          // and that forced lift is not a tap
    }
    if (touch.reportNum > 0) {
        for (int i = 0; i < touch.reportNum; i++) {
            int finger_down = 0;

            if (touch_old.reportNum > 0) {
                for (int j = 0; j < touch_old.reportNum; j++) {
                    if (touch.report[i].id == touch_old.report[j].id) {
                        finger_down = 1;
                    }
                }
            }

            float x = ((float)touch.report[i].x * 960.f / 1920.0f);
            float y = ((float)touch.report[i].y * 544.f / 1088.0f);

            // Send touch down event only if finger wasn't already down before.
            // slotAlloc failing also keeps numPointersDown within ev's arrays.
            if (!finger_down) {
                int finger_id = slotAlloc(touch.report[i].id);
                if (finger_id == -1) continue;

                ev.source = AINPUT_SOURCE_TOUCHSCREEN;
                ev.motion_ptrcount = numPointersDown + 1;
                ev.motion_x[numPointersDown] = x;
                ev.motion_y[numPointersDown] = y;
                ev.motion_ptridx[numPointersDown] = finger_id;
                ev.type = AINPUT_EVENT_TYPE_MOTION;

                // Get global event state to have up-to-date indices and coordinates,
                // but send a copy to not send MOVE too early / too often
                inputEvent ev_ptrdown = ev;
                if (numPointersDown == 0) {
                    ev_ptrdown.motion_action = AMOTION_EVENT_ACTION_DOWN;
                    tap_t0 = sceKernelGetProcessTimeLow();
                    tap_x0 = x;
                    tap_y0 = y;
                    tap_ok = 1;
                } else {
                    tap_ok = 0; // a second finger: not a tap
                    // For Pointer* actions, we have to set pointer index in respective bits
                    ev_ptrdown.motion_action = AMOTION_EVENT_ACTION_POINTER_DOWN | (numPointersDown << AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT);
                }

                numPointersDown++;
                AInputEvent* aie = AInputEvent_create(&ev_ptrdown);
                AInputQueue_enqueueEvent(inputQueue, aie);
            }
            // Otherwise, send touch move, but only if it actually moved,
            // a held finger shouldn't spam MOVE every poll
            else {
                int finger_id = slotByHwId(touch.report[i].id);
                int idx = (finger_id == -1) ? -1 : getIdxById(&ev, finger_id);
                if (idx != -1 && (ev.motion_x[idx] != x || ev.motion_y[idx] != y)) {
                    ev.motion_x[idx] = x;
                    ev.motion_y[idx] = y;
                    numPointersMoved++;
                    if (fabsf(x - tap_x0) > TAP_MAX_MOVE || fabsf(y - tap_y0) > TAP_MAX_MOVE)
                        tap_ok = 0; // a drag (camera, scroll), not a tap
                }
            }
        }
    }

    if (numPointersMoved > 0) {
        ev.motion_action = AMOTION_EVENT_ACTION_MOVE;
        ev.type = AINPUT_EVENT_TYPE_MOTION;

        AInputEvent* aie = AInputEvent_create(&ev);
        AInputQueue_enqueueEvent(inputQueue, aie);
    }

    // some fingers might have been let go
    if (touch_old.reportNum > 0) {
        for (int i = 0; i < touch_old.reportNum; i++) {
            int finger_up = 1;
            if (touch.reportNum > 0) {
                for (int j = 0; j < touch.reportNum; j++) {
                    if (touch.report[j].id == touch_old.report[i].id) {
                        finger_up = 0;
                    }
                }
            }

            if (finger_up == 1) {
                float x = ((float)touch_old.report[i].x * 960.f / 1920.0f);
                float y = ((float)touch_old.report[i].y * 544.f / 1088.0f);

                int finger_id = slotByHwId(touch_old.report[i].id);
                if (finger_id == -1) continue;
                slot_hw_id[finger_id] = -1;

                int idx = getIdxById(&ev, finger_id);
                if (idx != -1) {
                    ev.motion_x[idx] = x;
                    ev.motion_y[idx] = y;

                    if (numPointersDown == 1) {
                        ev.motion_action = AMOTION_EVENT_ACTION_UP;
                        if (tap_ok && sceKernelGetProcessTimeLow() - tap_t0 < TAP_MAX_US)
                            fndk_front_taps++;
                        tap_ok = 0;
                    } else {
                        // For Pointer* actions, we have to set pointer index in respective bits
                        ev.motion_action = AMOTION_EVENT_ACTION_POINTER_UP | (idx << AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT);
                    }

                    numPointersDown--;

                    AInputEvent* aie = AInputEvent_create(&ev);
                    AInputQueue_enqueueEvent(inputQueue, aie);

                    removeById(&ev, finger_id);
                }
            }
        }
    }

    if (touch.reportNum == 0) {
        // nothing is touching the screen, so drop any stale state
        // left over from a missed lift
        if (numPointersDown != 0 || ev.motion_ptrcount != 0) {
            numPointersDown = 0;
            memset(&ev, 0, sizeof(ev));
        }
        for (int i = 0; i < MAX_POINTERS; ++i)
            slot_hw_id[i] = -1;
    }
}

extern "C" {
    ButtonMapping fndk_button_mapping[] __attribute__((weak)) = {
            { SCE_CTRL_UP,        AKEYCODE_DPAD_UP },
            { SCE_CTRL_DOWN,      AKEYCODE_DPAD_DOWN },
            { SCE_CTRL_LEFT,      AKEYCODE_DPAD_LEFT },
            { SCE_CTRL_RIGHT,     AKEYCODE_DPAD_RIGHT },
            { SCE_CTRL_CROSS,     AKEYCODE_BUTTON_A },
            { SCE_CTRL_CIRCLE,    AKEYCODE_BUTTON_B },
            { SCE_CTRL_SQUARE,    AKEYCODE_BUTTON_X },
            { SCE_CTRL_TRIANGLE,  AKEYCODE_BUTTON_Y },
            { SCE_CTRL_L1,        AKEYCODE_BUTTON_L1 },
            { SCE_CTRL_R1,        AKEYCODE_BUTTON_R1 },
            { SCE_CTRL_L2,        AKEYCODE_BUTTON_L2 },
            { SCE_CTRL_R2,        AKEYCODE_BUTTON_R2 },
            { SCE_CTRL_START,     AKEYCODE_BUTTON_START },
            { SCE_CTRL_SELECT,    AKEYCODE_BACK }, // Warband: BACK = leave location / retreat (BUTTON_SELECT does nothing)
            { SCE_CTRL_L3,        AKEYCODE_BUTTON_THUMBL },
            { SCE_CTRL_R3,        AKEYCODE_BUTTON_THUMBR },
    };
    int fndk_button_mapping_count __attribute__((weak)) = 16;
}

uint32_t old_buttons = 0, current_buttons = 0, pressed_buttons = 0, released_buttons = 0;
float lx = 0, ly = 0, rx = 0, ry = 0, lastLx = 0, lastLy = 0, lastRx = 0, lastRy = 0;

inputEvent stickInputEvent;
int sticksDown = 0;
float x_old = 0.0f, y_old = 0.0f, z_old = 0.0f, rz_old = 0.0f, hat_x_old = 0.0f, hat_y_old = 0.0f;
bool ltPressed_old = false, rtPressed_old = false;

void sendJoyEvent(float x, float y, float z, float rz, float hat_x, float hat_y, bool ltPressed, bool rtPressed) {
    if (x != x_old || y != y_old || z != z_old || rz != rz_old || hat_x != hat_x_old || hat_y != hat_y_old || ltPressed != ltPressed_old || rtPressed != rtPressed_old) {
        stickInputEvent.source = AINPUT_SOURCE_JOYSTICK;
        stickInputEvent.motion_ptrcount = sticksDown + 1;
        stickInputEvent.motion_x[0] = x;
        stickInputEvent.motion_y[0] = y;
        stickInputEvent.motion_z[0] = z;
        stickInputEvent.motion_rz[0] = rz;
        stickInputEvent.motion_hat_x[0] = hat_x;
        stickInputEvent.motion_hat_y[0] = hat_y;
        stickInputEvent.motion_lt[0] = ltPressed ? 1.0 : 0.0;
        stickInputEvent.motion_rt[0] = rtPressed ? 1.0 : 0.0;
        stickInputEvent.motion_ptridx[0] = 0;
        stickInputEvent.type = AINPUT_EVENT_TYPE_MOTION;

        stickInputEvent.motion_action = AMOTION_EVENT_ACTION_MOVE;
        AInputEvent* aie = AInputEvent_create(&stickInputEvent);
        AInputQueue_enqueueEvent(inputQueue, aie);

        x_old = x;
        y_old = y;
        z_old = z;
        rz_old = rz;
        hat_x_old = hat_x;
        hat_y_old = hat_y;
        ltPressed_old = ltPressed;
        rtPressed_old = rtPressed;
    }
}

// Buttons pressed remotely (see press.req in the port's main.c).
extern "C" { volatile uint32_t fndk_injected_buttons = 0; }
// A short press made by the port itself (charfocus.c: one D-pad down so the game moves the
// focus with its own code). Held for fndk_tap_polls polls, then released here.
extern "C" { volatile uint32_t fndk_tap_mask = 0; volatile int fndk_tap_polls = 0; }
// Remote presses that act like the physical buttons (go through the L/R and SELECT remap).
extern "C" { volatile uint32_t fndk_injected_phys = 0; }
// Warband rglKeys controller state (rgl_keys+0xC00, rglKeys::set_controller_state):
// 1 = gamepad drives a UI window, 2 = virtual cursor, 3 = player controls agent / map camera.
extern "C" { volatile int *fndk_ui_state_ptr = nullptr; }
// cheats (the port's source/cheat.c): rgl_config.cheat_mode (+0xC4); null = never.
// While it is on and SELECT is held, Square/Triangle/Circle/Left/Right are kept from the game and
// their presses posted in fndk_cheat_req (SCE_CTRL_* bits, taken by the game thread); Cross still
// reaches the game and fndk_cheat_cross tells cheat.c it is held (map teleport needs Ctrl + click).
extern "C" { volatile int *fndk_cheat_ptr = nullptr; }
extern "C" { volatile uint32_t fndk_cheat_req = 0; }
extern "C" { volatile int fndk_cheat_cross = 0; }
#define CHEAT_BUTTONS (SCE_CTRL_SQUARE | SCE_CTRL_TRIANGLE | SCE_CTRL_CIRCLE | SCE_CTRL_LEFT | SCE_CTRL_RIGHT)
// World map "find my party": SELECT + Circle while the map is the top window (fndk_map_seen_us,
// written by the port's Map_window::check hook, source/tapconfirm.c) counts in fndk_map_center_n;
// that hook then puts the map camera back on the party. Circle stays away from the game until it
// is released and no BACK follows SELECT's release. Elsewhere SELECT + Circle is unchanged.
extern "C" { volatile uint32_t fndk_map_seen_us = 0, fndk_map_center_n = 0; }
// tapconfirm.c: the game frame of the last map check, and the game frame counter
// (NULL: nolatchframes, the 250 ms test below).
extern "C" { volatile uint32_t fndk_map_seen_frame = 0; const volatile uint32_t *volatile fndk_game_frame_ptr = 0; }
// Remote stick input (press.req "lup", "rleft"...): 0 = not injected, else the raw 0..255 value.
extern "C" { volatile uint8_t fndk_injected_lx = 0, fndk_injected_ly = 0, fndk_injected_rx = 0, fndk_injected_ry = 0; }

// Rear touch weapon switch, for L2/R2 grips that press the rear panel (README "L2/R2 grip support").
// fndk_rear_touch: the reartouch switch file (source/main.c, read once at start); 0 = the rear panel
// is never read. In battle only: Tactical_window::check ran in this or the previous game frame
// (fndk_tac_seen_*, stamped by the port's source/tapconfirm.c; no frame counter: 250 ms) and the
// player controls the agent (rglKeys state 3). A NEW contact (an id not on the panel at the last
// poll) whose down point is in the upper half, outside the left/right BACK_TOUCH_MARGIN, gives a
// short L1 (upper-left) or R1 (upper-right): what SELECT + L / R sends (LB / RB: next shield / next
// weapon). A resting finger never repeats, never holds a button and never blocks other input.
// Test hook (press.req "rearl" / "rearr", dev builds only): a contact for that many polls.
extern "C" { volatile int fndk_rear_touch = 0; volatile int fndk_injected_rear_l = 0, fndk_injected_rear_r = 0; }
extern "C" { volatile uint32_t fndk_tac_seen_us = 0, fndk_tac_seen_frame = 0; }
#define REAR_PULSE_POLLS 6 // ~100 ms, like SELECT's BACK pulse: the engine sees the edge

static uint32_t pollRear(bool blocked) {
    static int prev_n = 0, prev_id[SCE_TOUCH_MAX_REPORT];
    static int pulse_l = 0, pulse_r = 0;
    SceTouchData b;
    sceTouchPeek(SCE_TOUCH_PORT_BACK, &b, 1);
    int top = panelInfoBack.minAaY + (panelInfoBack.maxAaY - panelInfoBack.minAaY) / 4;
    if (fndk_injected_rear_l > 0 && b.reportNum < SCE_TOUCH_MAX_REPORT) {
        SceTouchReport &r = b.report[b.reportNum++];
        r.id = 200; // hardware ids are 0-127
        r.x = panelInfoBack.minAaX + (panelInfoBack.maxAaX - panelInfoBack.minAaX) / 4;
        r.y = top;
        fndk_injected_rear_l--;
    }
    if (fndk_injected_rear_r > 0 && b.reportNum < SCE_TOUCH_MAX_REPORT) {
        SceTouchReport &r = b.report[b.reportNum++];
        r.id = 201;
        r.x = panelInfoBack.minAaX + (panelInfoBack.maxAaX - panelInfoBack.minAaX) * 3 / 4;
        r.y = top;
        fndk_injected_rear_r--;
    }

    uint32_t now = sceKernelGetProcessTimeLow();
    const volatile uint32_t *gf = fndk_game_frame_ptr;
    uint32_t gfn = gf ? *gf : 0;
    bool battle = !blocked && fndk_tac_seen_us &&
                  (gfn ? (int32_t)(gfn - fndk_tac_seen_frame) <= 1 : now - fndk_tac_seen_us < 250000) &&
                  (!fndk_ui_state_ptr || *fndk_ui_state_ptr == 3);
    int midX = (panelInfoBack.minAaX + panelInfoBack.maxAaX) / 2;
    int midY = (panelInfoBack.minAaY + panelInfoBack.maxAaY) / 2;
    for (int i = 0; i < b.reportNum; i++) {
        int id = b.report[i].id, x = b.report[i].x, y = b.report[i].y, seen = 0;
        for (int j = 0; j < prev_n; j++)
            if (prev_id[j] == id) seen = 1;
        if (seen || !battle || y >= midY || x < BACK_TOUCH_MARGIN || x >= panelInfoBack.maxAaX - BACK_TOUCH_MARGIN)
            continue;
        if (x < midX) pulse_l = REAR_PULSE_POLLS; else pulse_r = REAR_PULSE_POLLS;
        sceClibPrintf("[reartouch] %s -> %s (x %d y %d)\n", x < midX ? "upper-left" : "upper-right",
                      x < midX ? "SELECT+L (LB)" : "SELECT+R (RB)", x, y);
    }
    prev_n = b.reportNum;
    for (int i = 0; i < b.reportNum; i++)
        prev_id[i] = b.report[i].id;

    uint32_t out = 0;
    if (pulse_l > 0) { out |= SCE_CTRL_L1; pulse_l--; }
    if (pulse_r > 0) { out |= SCE_CTRL_R1; pulse_r--; }
    return out;
}

extern "C" { volatile uint32_t fndk_poll_n = 0, fndk_poll_blocked = 0, fndk_poll_btn = 0; }
void pollPad() {
    SceCtrlData pad;
    fndk_poll_n++;
    sceCtrlPeekBufferPositiveExt2(0, &pad, 1);
    if (fndk_injected_lx) pad.lx = fndk_injected_lx;
    if (fndk_injected_ly) pad.ly = fndk_injected_ly;
    if (fndk_injected_rx) pad.rx = fndk_injected_rx;
    if (fndk_injected_ry) pad.ry = fndk_injected_ry;

    // Blocked while suspended, and afterwards until everything is let go, so
    // the button that closed the dialog does not reach the game.
    if (fndk_input_suspended) {
        input_blocked = true;
    } else if (input_blocked) {
        SceTouchData f;
        sceTouchPeek(SCE_TOUCH_PORT_FRONT, &f, 1);
        // Only mapped buttons count: status bits (INTERCEPTED, HEADPHONE...)
        // could otherwise keep the pad blocked for good.
        uint32_t mask = 0;
        for (int i = 0; i < fndk_button_mapping_count; i++)
            mask |= fndk_button_mapping[i].sce_button;
        // Rear fingers resting on the panel (the usual grip) never keep input blocked: the rear
        // panel only gives short pulses on a new contact (pollRear), nothing that stays held.
        if ((pad.buttons & mask) == 0 && (f.reportNum == 0 || (fndk_front_touch_ptr && !*fndk_front_touch_ptr)))
            input_blocked = false;
    }
    if (input_blocked) {
        pad.buttons = 0;
        pad.lx = pad.ly = pad.rx = pad.ry = 128;
    }

    old_buttons = current_buttons;
    // Physical buttons -> Shield pad buttons (no touch needed):
    //  - L/R (Ext2 reports them as L1/R1): in a gamepad-driven UI window (rglKeys controller
    //    state 1) they are LB/RB (switch panels); everywhere else LT/RT (defend/attack).
    //    The choice is latched while the button is held, so a window change mid-press
    //    cannot leave a key stuck.
    //  - SELECT held + L / R      -> LB / RB in battle (next shield / next weapon)
    //    SELECT held + D-pad down -> L3 (first-person view), + D-pad up -> R3 (zoom)
    //    SELECT tapped alone      -> BACK (leave location / retreat), sent on release.
    //  - cheats on (fndk_cheat_ptr): SELECT held + Square/Triangle/Circle/Left/Right -> a cheat
    //    request (not sent to the game); SELECT held + Cross -> Cross, and fndk_cheat_cross.
    //  - world map: SELECT held + Circle -> fndk_map_center_n (camera back on the party).
    uint32_t phys = pad.buttons | fndk_injected_phys, extra = 0;
    static int sel_held = 0, sel_combo = 0, back_frames = 0;
    static uint32_t cheat_prev = 0; // raw cheat buttons at the last poll (a press is an edge here)
    // A button taken by SELECT (cheats on) stays away from the game until it is released,
    // so letting go of SELECT first does not hand the game a fresh press (inventory Square = sell).
    static uint32_t cheat_latch = 0;
    cheat_latch &= phys;
    uint32_t cheat_now = input_blocked ? 0 : (phys & (CHEAT_BUTTONS | SCE_CTRL_CROSS));
    int cheat_cross = 0;
    if (phys & SCE_CTRL_SELECT) {
        phys &= ~SCE_CTRL_SELECT;
        sel_held = 1;
        if (fndk_cheat_ptr && *fndk_cheat_ptr && !input_blocked) {
            uint32_t edge = cheat_now & ~cheat_prev & CHEAT_BUTTONS;
            if (edge)
                __atomic_fetch_or(&fndk_cheat_req, edge, __ATOMIC_SEQ_CST);
            if (phys & (CHEAT_BUTTONS | SCE_CTRL_CROSS))
                sel_combo = 1; // no BACK on SELECT's release
            cheat_cross = (phys & SCE_CTRL_CROSS) != 0;
            cheat_latch |= phys & CHEAT_BUTTONS;
        }
        // map camera: the map's own check (Map_window::check, top window only) ran in the last 250 ms
        if ((phys & SCE_CTRL_CIRCLE) && !input_blocked && fndk_map_seen_us &&
            sceKernelGetProcessTimeLow() - fndk_map_seen_us < 250000) {
            if (cheat_now & ~cheat_prev & SCE_CTRL_CIRCLE)
                __atomic_fetch_add(&fndk_map_center_n, 1, __ATOMIC_SEQ_CST);
            cheat_latch |= SCE_CTRL_CIRCLE;
            sel_combo = 1;
        }
        if (phys & SCE_CTRL_L1)   { extra |= SCE_CTRL_L1; sel_combo = 1; }
        if (phys & SCE_CTRL_R1)   { extra |= SCE_CTRL_R1; sel_combo = 1; }
        if (phys & SCE_CTRL_DOWN) { extra |= SCE_CTRL_L3; sel_combo = 1; }
        if (phys & SCE_CTRL_UP)   { extra |= SCE_CTRL_R3; sel_combo = 1; }
        phys &= ~(SCE_CTRL_L1 | SCE_CTRL_R1 | SCE_CTRL_UP | SCE_CTRL_DOWN);
    } else if (sel_held) {
        if (!sel_combo)
            back_frames = 6; // a short BACK press, a few frames so the engine sees the edge
        sel_held = sel_combo = 0;
    }
    phys &= ~cheat_latch;
    cheat_prev = cheat_now;
    // World map: holding Circle waits (time flows, the game's own B-held). A double tap on Circle
    // latches that hold, so time keeps flowing with the thumb free for the camera. Any new button
    // press, leaving the map (an event window, a menu) or blocked input ends it.
    {
        static int wl_on = 0;
        static uint32_t wl_tap = 0, wl_prev = 0;
        uint32_t now = sceKernelGetProcessTimeLow();
        // On the map = Map_window::check ran in this game frame or the one before. A long
        // frame keeps it (no new frame started); the first frame without the check (popup, menu,
        // encounter) ends it at the next frame start. No frame counter yet (or nolatchframes): 250 ms.
        const volatile uint32_t *gf = fndk_game_frame_ptr;
        uint32_t gfn = gf ? *gf : 0;
        bool on_map = fndk_map_seen_us &&
                      (gfn ? (int32_t)(gfn - fndk_map_seen_frame) <= 1 : now - fndk_map_seen_us < 250000);
        uint32_t edges = phys & ~wl_prev;
        wl_prev = phys;
        if (wl_on) {
            if (!on_map || input_blocked || edges)
                wl_on = 0;
            else
                phys |= SCE_CTRL_CIRCLE;
        } else if (on_map && !sel_held && !input_blocked && (edges & SCE_CTRL_CIRCLE)) {
            if (wl_tap && now - wl_tap < 450000) {
                wl_on = 1;
                wl_tap = 0;
            } else
                wl_tap = now;
        } else if (edges)
            wl_tap = 0;
    }
    fndk_cheat_cross = cheat_cross; // before this poll's key events are queued
    if (back_frames > 0) {
        extra |= SCE_CTRL_SELECT;
        back_frames--;
    }
    static uint32_t l_as = 0, r_as = 0; // what each shoulder is sent as while held
    bool ui = fndk_ui_state_ptr && *fndk_ui_state_ptr == 1;
    if (phys & SCE_CTRL_L1) {
        if (!l_as) l_as = ui ? SCE_CTRL_L1 : SCE_CTRL_L2;
        phys = (phys & ~SCE_CTRL_L1) | l_as;
    } else l_as = 0;
    if (phys & SCE_CTRL_R1) {
        if (!r_as) r_as = ui ? SCE_CTRL_R1 : SCE_CTRL_R2;
        phys = (phys & ~SCE_CTRL_R1) | r_as;
    } else r_as = 0;
    uint32_t tap = 0;
    if (fndk_tap_polls > 0) {
        tap = fndk_tap_mask;
        fndk_tap_polls--;
    }
    // Rear touch weapon switch (off unless the reartouch switch file exists: no rear polling then).
    if (fndk_rear_touch)
        extra |= pollRear(input_blocked);
    current_buttons = input_blocked ? 0 : (phys | extra | fndk_injected_buttons | tap);
    if (input_blocked) fndk_poll_blocked++;
    if (current_buttons) fndk_poll_btn++;

    pressed_buttons = current_buttons & ~old_buttons;
    released_buttons = ~current_buttons & old_buttons;

    for (int i = 0; i < fndk_button_mapping_count; i++) {
        ButtonMapping & m = fndk_button_mapping[i];
        if (pressed_buttons & m.sce_button) {
            inputEvent e;
            e.source = fndk_button_event_source; // Override fndk_button_event_source to change, e.g. to AINPUT_SOURCE_DPAD
            e.keycode = m.android_button;
            e.action = AKEY_EVENT_ACTION_DOWN;
            e.type = AINPUT_EVENT_TYPE_KEY;

            AInputEvent* aie = AInputEvent_create(&e);
            AInputQueue_enqueueEvent(inputQueue, aie);
        } else if (released_buttons & m.sce_button) {
            inputEvent e;
            e.source = fndk_button_event_source;
            e.keycode = m.android_button;
            e.action = AKEY_EVENT_ACTION_UP;
            e.type = AINPUT_EVENT_TYPE_KEY;

            AInputEvent *aie = AInputEvent_create(&e);
            AInputQueue_enqueueEvent(inputQueue, aie);
        }
    }

    lastLx = lx;
    lastLy = ly;
    lastRx = rx;
    lastRy = ry;

    lx = coord_normalize(((float)pad.lx - 128.0f) / 128.0f, L_INNER_DEADZONE, L_OUTER_DEADZONE);
    ly = coord_normalize(((float)pad.ly - 128.0f) / 128.0f, L_INNER_DEADZONE, L_OUTER_DEADZONE);
    rx = coord_normalize(((float)pad.rx - 128.0f) / 128.0f, R_INNER_DEADZONE, R_OUTER_DEADZONE);
    ry = coord_normalize(((float)pad.ry - 128.0f) / 128.0f, R_INNER_DEADZONE, R_OUTER_DEADZONE);
    // World map: the right stick turns the camera; at full tilt it turned so fast that 30 fps
    // looked jerky. Map top window seen in the last 250 ms (Map_window::check hook) -> slower turn.
    if (fndk_map_seen_us && sceKernelGetProcessTimeLow() - fndk_map_seen_us < 250000)
        rx *= 0.6f;

    stickInputEvent.motion_action = AMOTION_EVENT_ACTION_MOVE;
    stickInputEvent.type = AINPUT_EVENT_TYPE_MOTION;

    // The Shield pad reports the D-pad as a hat too; with hat 0 every stick move released a held D-pad.
    float hx = (current_buttons & SCE_CTRL_RIGHT) ? 1.f : (current_buttons & SCE_CTRL_LEFT) ? -1.f : 0.f;
    float hy = (current_buttons & SCE_CTRL_DOWN) ? 1.f : (current_buttons & SCE_CTRL_UP) ? -1.f : 0.f;
    sendJoyEvent(lx, ly, rx, ry, hx, hy, current_buttons & SCE_CTRL_L2, current_buttons & SCE_CTRL_R2);
}
