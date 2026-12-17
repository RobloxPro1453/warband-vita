#include "gl_mt.h"
#include <psp2/kernel/processmgr.h>
#include <psp2/display.h>
#include <psp2/ctrl.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <string.h>
#include <psp2/kernel/clib.h>
#include "utils/init.h"
#include "utils/glutil.h"

#include <psp2/kernel/threadmgr.h>

#include <falso_jni/FalsoJNI.h>
#include <so_util/so_util.h>
#include "utils/utils.h"
#include "stallwd.h"
#include "bootcuts.h"
#include "readahead.h"
#include "install/installer.h"
#include <psp2/power.h>

#ifndef NDK_PORT
#include "reimpl/controls.h"
#else
#include <falso_ndk/FalsoNDK.h>
#endif

#ifdef VITA3K_BUILD
/* Emulator only (its game partition is patched to 525 MB): a larger heap so the spill pools stay unused
   and the battle's real peak can be measured; spill use kills Vita3K's host GPU. */
int _newlib_heap_size_user = 320 * 1024 * 1024; /* battle load fills it (v23: 248 MB + 37 MB spill); 2 MB went to thread stacks */
#else
/* 254 MB (was 238). vitaGL's RAM pool (all user RAM left at vglInit minus 7.5 MB) shrinks by the
 * same 16 MB, and the spill's CDRAM tier gives 16 MB to vitaGL's VRAM pool (warband.c): vitaGL keeps
 * its total, the engine gets 16 MB more cached heap. */
int _newlib_heap_size_user = 254 * 1024 * 1024; /* battle load fills it (v23: 248 MB + 37 MB spill); 2 MB went to thread stacks */
#endif

#ifdef USE_SCELIBC_IO
int sceLibcHeapSize = 4 * 1024 * 1024;
#endif

so_module so_mod;
void java_init_gamepad(void);


void warband_spill_init(void);

#ifndef WARBAND_RELEASE
/* Remote control for device tests (shot.req, press.req, quit.req, heapmap.req, convshot, [pwr]):
 * not in the release build, up to the #endif after remote_thread. */
/* Remote screenshot: creating ux0:data/warband/shot.req (over FTP) makes the
 * game write the current frame to ux0:data/warband/shot.bmp within a second.
 * written in 64 KB blocks (25 writes instead of 545 row writes) from the low-priority
 * remote thread; both freezes came right after a screenshot, with every log line taking
 * 1.6-1.9 s on the card. */
#define SHOT_BLOCK (64 * 1024)
static uint8_t shot_buf[SHOT_BLOCK];

/* 24-bit BMP writer shared by shot.req and convshot.c. row(y, out) fills image row y
 * (top-down) as B,G,R bytes; rows go to the file bottom-up in 64 KB blocks. 1 if written. */
int bmp_write(const char *path, int w, int h, void (*row)(int y, uint8_t *bgr, void *ctx), void *ctx) {
    uint32_t rowb = (uint32_t)w * 3, pad = (4 - rowb % 4) % 4, stride = rowb + pad, img = stride * h;
    if (w <= 0 || h <= 0 || stride > SHOT_BLOCK)
        return 0;
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0)
        return 0;
    uint8_t hdr[54] = { 'B', 'M' };
    uint32_t v[] = { 54 + img, 0, 54, 40, (uint32_t)w, (uint32_t)h };
    memcpy(hdr + 2, v, sizeof(v));
    hdr[26] = 1; hdr[28] = 24;
    memcpy(hdr + 34, &img, 4);
    memcpy(shot_buf, hdr, sizeof(hdr));
    uint32_t used = sizeof(hdr);
    for (int y = h - 1; y >= 0; y--) {
        if (used + stride > SHOT_BLOCK) {
            sceIoWrite(fd, shot_buf, used);
            used = 0;
        }
        row(y, shot_buf + used, ctx);
        memset(shot_buf + used + rowb, 0, pad);
        used += stride;
    }
    if (used)
        sceIoWrite(fd, shot_buf, used);
    sceIoClose(fd);
    return 1;
}

static void fb_row(int y, uint8_t *o, void *ctx) {
    const SceDisplayFrameBuf *fb = ctx;
    const uint32_t *line = (const uint32_t *)fb->base + (size_t)y * fb->pitch;
    for (uint32_t x = 0; x < fb->width; x++) {
        uint32_t c = line[x]; /* A8B8G8R8 */
        o[x * 3 + 0] = c >> 16;
        o[x * 3 + 1] = c >> 8;
        o[x * 3 + 2] = c;
    }
}

static void take_screenshot(void) {
    SceDisplayFrameBuf fb = { .size = sizeof(fb) };
    if (sceDisplayGetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME) < 0 || !fb.base || fb.width > 960)
        return;
    if (!bmp_write("ux0:data/warband/shot.tmp", fb.width, fb.height, fb_row, &fb))
        return;
    sceIoRemove("ux0:data/warband/shot.bmp");
    sceIoRename("ux0:data/warband/shot.tmp", "ux0:data/warband/shot.bmp");
}

/* shot sync (default on, ux0:data/warband/noshotsync = the capture above, from the remote
 * thread while the game runs). The capture above reads the live display buffer bottom-up in
 * 22-row blocks with a card write between them (0.3-1 s); vitaGL triple-buffers, so the blocks
 * came from different frames (face screen capture: straight breaks at block tops and 32 px tile
 * edges, "hair cut by a line"). Now the remote thread only sets shot_want = 1; the presenting
 * thread, right after its swap (eglSwapBuffers_mt, gl_mt_gen.c, GL lock held, glFinish done),
 * waits 3 vblanks so the display queue has flipped to the frame it just submitted, records that
 * buffer, sets shot_want = 2 and waits until the remote thread has written the BMP (shot_want back
 * to 0), at most 3 s. No frame starts and no GL work runs meanwhile, so the buffer cannot change.
 * The game freezes for the write (0.3-1 s); stallwd only reports after 8 s without a swap.
 * No swap within 2 s (a long loading frame, a hang): the old capture, with a log line. */
volatile int shot_want; /* 0 idle, 1 remote wants a frame, 2 presenting thread holds the frame */
static SceDisplayFrameBuf shot_fb;
static volatile uint32_t shot_sw, shot_vbl_ms;

/* gl_mt_gen.c eglSwapBuffers_mt, presenting thread, only when shot_want == 1. */
void shot_swap_hold(uint32_t sw) {
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    sceDisplayWaitVblankStartMulti(3); /* triple buffering: at most two flips still queued */
    SceDisplayFrameBuf fb = { .size = sizeof(fb) };
    if (sceDisplayGetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME) < 0)
        fb.base = NULL;
    shot_fb = fb;
    shot_sw = sw;
    SceInt64 t1 = sceKernelGetProcessTimeWide();
    shot_vbl_ms = (uint32_t)((t1 - t0) / 1000);
    __sync_synchronize();
    if (!__sync_bool_compare_and_swap(&shot_want, 1, 2))
        return; /* the remote thread gave up meanwhile (2 s) and took the old capture */
    while (shot_want == 2 && !port_quit_requested && sceKernelGetProcessTimeWide() - t1 < 3ll * 1000 * 1000)
        sceKernelDelayThread(1000);
    unsigned held = (unsigned)((sceKernelGetProcessTimeWide() - t1) / 1000);
    if (__sync_bool_compare_and_swap(&shot_want, 2, 0))
        sceClibPrintf("[shot] swap %u: hold released after %u ms (%s), the BMP may tear from here\n", (unsigned)sw,
                      held, port_quit_requested ? "quit" : "3 s limit");
    else
        sceClibPrintf("[shot] swap %u fb %p %ux%u held %u ms (vblank wait %u ms)\n", (unsigned)sw, fb.base,
                      (unsigned)fb.width, (unsigned)fb.height, held, (unsigned)shot_vbl_ms);
}

static void take_screenshot_sync(void) {
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    shot_want = 1;
    while (shot_want == 1 && sceKernelGetProcessTimeWide() - t0 < 2ll * 1000 * 1000)
        sceKernelDelayThread(2000);
    if (__sync_bool_compare_and_swap(&shot_want, 1, 0)) {
        sceClibPrintf("[shot] no swap in 2 s, old (tearing) capture\n");
        take_screenshot();
        return;
    }
    if (shot_want != 2) /* the hold already ended (quit): nothing safe to read */
        return;
    SceDisplayFrameBuf fb = shot_fb;
    int ok = fb.base && fb.width <= 960 && bmp_write("ux0:data/warband/shot.tmp", fb.width, fb.height, fb_row, &fb);
    int clean = shot_want == 2; /* still held: every row came from the same frame */
    shot_want = 0;              /* the presenting thread goes on */
    if (ok) {
        sceIoRemove("ux0:data/warband/shot.bmp");
        sceIoRename("ux0:data/warband/shot.tmp", "ux0:data/warband/shot.bmp");
    }
    sceClibPrintf("[shot] %s from swap %u in %u ms%s\n", ok ? "written" : "NOT written", (unsigned)shot_sw,
                  (unsigned)((sceKernelGetProcessTimeWide() - t0) / 1000),
                  clean ? "" : " (hold ended during the write: may tear)");
}

/* Remote button presses: ux0:data/warband/press.req holds button names
 * ("down down cross"), pressed one after another, then the file is removed. */
extern volatile uint32_t fndk_injected_buttons, fndk_injected_phys;
extern volatile uint8_t fndk_injected_lx, fndk_injected_ly, fndk_injected_rx, fndk_injected_ry;

static void remote_press(void) {
    static const struct { const char *name; uint32_t mask; } btn[] = {
        { "up", SCE_CTRL_UP }, { "down", SCE_CTRL_DOWN }, { "left", SCE_CTRL_LEFT }, { "right", SCE_CTRL_RIGHT },
        { "cross", SCE_CTRL_CROSS }, { "circle", SCE_CTRL_CIRCLE }, { "square", SCE_CTRL_SQUARE },
        { "triangle", SCE_CTRL_TRIANGLE }, { "l", SCE_CTRL_L2 }, { "r", SCE_CTRL_R2 }, /* the Vita's shoulder buttons */
        { "l1", SCE_CTRL_L1 }, { "r1", SCE_CTRL_R1 }, { "l3", SCE_CTRL_L3 }, { "r3", SCE_CTRL_R3 },
        { "start", SCE_CTRL_START }, { "select", SCE_CTRL_SELECT },
    };
    /* "pl" / "pr" / "psel": like the physical L, R and SELECT (context remap applies).
     * "psel+<name>" (any name of btn[] below, e.g. psel+square, psel+triangle, psel+circle,
     * psel+left, psel+right, psel+cross): SELECT held with that button for 200 ms, both from
     * the same poll, through the physical path: the SELECT cheats (cheat.c) when cheats are on. */
    static const struct { const char *name; uint32_t mask; } pbtn[] = {
        { "pl", SCE_CTRL_L1 }, { "pr", SCE_CTRL_R1 }, { "psel", SCE_CTRL_SELECT },
    };
    char buf[256] = { 0 };
    SceUID fd = sceIoOpen("ux0:data/warband/press.req", SCE_O_RDONLY, 0);
    if (fd < 0) return;
    sceIoRead(fd, buf, sizeof(buf) - 1);
    sceIoClose(fd);
    sceIoRemove("ux0:data/warband/press.req");
    char *save = NULL;
    for (char *t = strtok_r(buf, " \t\r\n,", &save); t; t = strtok_r(NULL, " \t\r\n,", &save)) {
        if (!strcmp(t, "wait")) { sceKernelDelayThread(1000 * 1000); continue; }
        /* "tap": a front-panel tap as fndk_controls.cpp counts it (see tapconfirm.c). */
        /* "touch": a real front-panel contact at the screen centre for 6 polls (~100 ms),
         * through the normal touch path (DOWN, UP, one tap count): like a finger tap on Talk. */
        if (!strcmp(t, "touch")) {
            extern volatile int fndk_injected_touch;
            fndk_injected_touch = 6;
            sceKernelDelayThread(600 * 1000);
            continue;
        }
        /* "rearl" / "rearr": a new rear-panel contact, upper-left / upper-right, for 6 polls
         * (only does something with the reartouch switch, in battle; fndk_controls.cpp pollRear). */
        if (!strcmp(t, "rearl") || !strcmp(t, "rearr")) {
            extern volatile int fndk_injected_rear_l, fndk_injected_rear_r;
            if (t[4] == 'l') fndk_injected_rear_l = 6; else fndk_injected_rear_r = 6;
            sceKernelDelayThread(600 * 1000);
            continue;
        }
        if (!strcmp(t, "tap")) {
            extern volatile uint32_t fndk_front_taps;
            fndk_front_taps++;
            sceKernelDelayThread(600 * 1000);
            continue;
        }
        /* Sticks: l/r + up/down/left/right, held 1 s (left) or 0.3 s (right, camera). */
        static const struct { const char *name; volatile uint8_t *axis; uint8_t v; int ms; } stk[] = {
            { "lup", &fndk_injected_ly, 1, 1000 }, { "ldown", &fndk_injected_ly, 255, 1000 },
            { "lleft", &fndk_injected_lx, 1, 1000 }, { "lright", &fndk_injected_lx, 255, 1000 },
            { "rup", &fndk_injected_ry, 1, 300 }, { "rdown", &fndk_injected_ry, 255, 300 },
            { "rleft", &fndk_injected_rx, 1, 300 }, { "rright", &fndk_injected_rx, 255, 300 },
            /* short left-stick nudges (map cursor/camera) */
            { "nup", &fndk_injected_ly, 1, 200 }, { "ndown", &fndk_injected_ly, 255, 200 },
            { "nleft", &fndk_injected_lx, 1, 200 }, { "nright", &fndk_injected_lx, 255, 200 },
            /* gentle half-deflection nudges for fine map aiming */
            { "sup", &fndk_injected_ly, 70, 150 }, { "sdown", &fndk_injected_ly, 186, 150 },
            { "sleft", &fndk_injected_lx, 70, 150 }, { "sright", &fndk_injected_lx, 186, 150 },
            { "tup", &fndk_injected_ly, 80, 70 }, { "tdown", &fndk_injected_ly, 176, 70 },
            { "tleft", &fndk_injected_lx, 80, 70 }, { "tright", &fndk_injected_lx, 176, 70 },
        };
        int done = 0;
        for (unsigned i = 0; i < sizeof(stk) / sizeof(stk[0]); i++) {
            if (strcmp(t, stk[i].name)) continue;
            *stk[i].axis = stk[i].v;
            sceKernelDelayThread(stk[i].ms * 1000);
            *stk[i].axis = 0;
            sceKernelDelayThread(200 * 1000);
            done = 1;
        }
        for (unsigned i = 0; i < sizeof(pbtn) / sizeof(pbtn[0]); i++) {
            if (strcmp(t, pbtn[i].name)) continue;
            fndk_injected_phys = pbtn[i].mask;
            sceKernelDelayThread(200 * 1000);
            fndk_injected_phys = 0;
            sceKernelDelayThread(400 * 1000);
            done = 1;
        }
        if (done) continue;
        if (!strncmp(t, "psel+", 5)) {
            for (unsigned i = 0; i < sizeof(btn) / sizeof(btn[0]); i++) {
                if (strcmp(t + 5, btn[i].name)) continue;
                fndk_injected_phys = SCE_CTRL_SELECT | btn[i].mask;
                sceKernelDelayThread(200 * 1000);
                fndk_injected_phys = 0;
                sceKernelDelayThread(400 * 1000);
            }
            continue;
        }
        for (unsigned i = 0; i < sizeof(btn) / sizeof(btn[0]); i++) {
            if (strcmp(t, btn[i].name)) continue;
            extern volatile uint32_t fndk_iq_enq, fndk_iq_deq, fndk_iq_pending, fndk_poll_n, fndk_poll_blocked, fndk_poll_btn;
            uint32_t p0 = fndk_poll_n, b0 = fndk_poll_blocked, k0 = fndk_poll_btn, e0 = fndk_iq_enq, d0 = fndk_iq_deq;
            fndk_injected_buttons = btn[i].mask;
            sceKernelDelayThread(200 * 1000);
            fndk_injected_buttons = 0;
            sceKernelDelayThread(400 * 1000);
            /* where a remote press gets lost (polls, blocked polls, polls with buttons, queue in/out) */
            sceClibPrintf("[remote] %s: polls +%u blocked +%u withbtn +%u | queue enq +%u deq +%u pending %u\n", t,
                          (unsigned)(fndk_poll_n - p0), (unsigned)(fndk_poll_blocked - b0), (unsigned)(fndk_poll_btn - k0),
                          (unsigned)(fndk_iq_enq - e0), (unsigned)(fndk_iq_deq - d0), (unsigned)fndk_iq_pending);
        }
    }
}

void convshot_poll(void);
#endif /* !WARBAND_RELEASE (remote control part 1) */
void lazymesh_commit(void);
extern volatile int port_quit_requested;

/* Three threads instead of one power_tick that did everything. In earlier builds it stopped
 * with the game (shot.req and quit.req stayed on the card): it took lz_mutex every second
 * (lazymesh_commit) and the log lock, and wrote screenshots at priority 64.
 * power_tick: only sceKernelPowerTick, no I/O, no lock.
 * Keep the system awake: the first launch compiles shaders for minutes with no input, and
 * suspending mid-load breaks the game. Development builds: always (the Vita never sleeps, the
 * screen still dims). Release: only while a long load without
 * input runs, i.e. until do_load is done (port_boot_done, bootload.c: shaders, meshcache) and inside
 * Mission::setup_battle_scene (port_in_setup, warband.c); otherwise the system's own sleep setting
 * applies. The installer keeps its own tick (install/installer.c). */
#ifdef WARBAND_RELEASE
extern volatile int port_boot_done; /* bootload.c */
#endif
static int power_tick_thread(SceSize args, void *argp) {
    wd_register("power_tick");
    for (;;) {
#ifdef WARBAND_RELEASE
        if (!port_boot_done || port_in_setup > 0)
#endif
        sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND); // no sleep, but the OLED may dim and turn off
        sceKernelDelayThread(1 * 1000 * 1000);
    }
    return 0;
}

#ifndef WARBAND_RELEASE /* remote control part 2 */

/* [pwr]: battery temperature, charge and charger state every 60 s (remote thread: the
 * ScePower calls stay off the game and GL threads). scePowerGetBatteryTemp is degrees C * 100
 * (psp2/power.h); negative = error code, printed as n/a. */
static void pwr_line(void) {
    static SceInt64 last;
    SceInt64 now = sceKernelGetProcessTimeWide();
    if (last && now - last < 60ll * 1000 * 1000)
        return;
    last = now;
    int t = scePowerGetBatteryTemp(), pct = scePowerGetBatteryLifePercent();
    int chg = scePowerIsBatteryCharging(), ac = scePowerIsPowerOnline(), life = scePowerGetBatteryLifeTime();
    char ts[16];
    if (t < 0 || t > 10000)
        sceClibSnprintf(ts, sizeof(ts), "n/a");
    else
        sceClibSnprintf(ts, sizeof(ts), "%d.%d C", t / 100, (t % 100) / 10);
    sceClibPrintf("[pwr] battery %s, %d%%, %s, charger %s, %d min left\n", ts, pct,
                  chg > 0 ? "charging" : "not charging", ac > 0 ? "plugged" : "unplugged", life);
}

/* remote: the request files. Takes no lock (logging is lock-free); only its own card I/O can
 * hold it up. Quit only sets a flag: the GL thread exits at its next swap, or the stall
 * watchdog (stallwd.c) does when the GL thread has stopped outside sceGxm. */
static int remote_thread(SceSize args, void *argp) {
    wd_register("remote");
    for (;;) {
        SceIoStat st;
        /* Remote quit: vitacompanion cannot close a running game without a
         * system dialog, so the test scripts ask the game to exit itself. */
        if (!port_quit_requested && sceIoGetstat("ux0:data/warband/quit.req", &st) >= 0) {
            sceIoRemove("ux0:data/warband/quit.req");
            sceClibPrintf("[remote] quit requested\n");
            port_quit_requested = 1;
        }
        if (sceIoGetstat("ux0:data/warband/shot.req", &st) >= 0) {
            sceIoRemove("ux0:data/warband/shot.req");
            if (bc_shotsync)
                take_screenshot_sync();
            else
                take_screenshot();
        }
        if (sceIoGetstat("ux0:data/warband/press.req", &st) >= 0)
            remote_press();
        /* one newlib heap census ([heapmap] lines); holds the malloc lock for its walk */
        if (sceIoGetstat("ux0:data/warband/heapmap.req", &st) >= 0) {
            extern void warband_heapmap(const char *why);
            sceIoRemove("ux0:data/warband/heapmap.req");
            warband_heapmap("request");
        }
        convshot_poll(); /* writes the capture once it is complete (convshot.c) */
        pwr_line();
        sceKernelDelayThread(1 * 1000 * 1000);
    }
    return 0;
}
#endif /* !WARBAND_RELEASE (remote control part 2) */

/* lz_commit: meshcache index commits (can wait for lz_mutex and the card; nothing waits for it). */
static int lz_commit_thread(SceSize args, void *argp) {
    wd_register("lz_commit");
    for (;;) {
        lazymesh_commit();
        sceKernelDelayThread(1 * 1000 * 1000);
    }
    return 0;
}

void splash_show(void);

int main() {
#ifdef WARBAND_RELEASE
    log_release_init(); /* warband.c: small log.txt, off with ux0:data/warband/log_off */
    sceClibPrintf("[build] %s %s %s, version %s\n", WARBAND_BUILD_TAG, __DATE__, __TIME__, WARBAND_VERSION);
#else
    sceClibPrintf("[build] %s %s %s\n", WARBAND_BUILD_TAG, __DATE__, __TIME__);
#endif
    bootcuts_init(); /* switch files (one listing) before anything reads them */
#ifndef WARBAND_RELEASE
    sceIoRemove("ux0:data/warband/quit.req"); /* a stale request must not end this run */
    stallwd_start();
#endif
    SceUID tick = sceKernelCreateThread("power_tick", power_tick_thread, 64, 0x2000, 0, 0, NULL);
    if (tick >= 0)
        sceKernelStartThread(tick, 0, NULL);
#ifndef WARBAND_RELEASE
    /* just below the engine threads (p159) */
    SceUID rem = sceKernelCreateThread("remote", remote_thread, 160, 0x4000, 0, 0, NULL);
    if (rem >= 0)
        sceKernelStartThread(rem, 0, NULL);
#endif
    SceUID lzc = sceKernelCreateThread("lz_commit", lz_commit_thread, 180, 0x4000, 0, 0, NULL);
    if (lzc >= 0)
        sceKernelStartThread(lzc, 0, NULL);
    /* Save folders: the engine's own mkdir may run before they exist (failure is harmless if they do). */
    sceIoMkdir(DATA_PATH "Savegames", 0777);
    sceIoMkdir(DATA_PATH "Savegames/Native", 0777);
    /* first-run installer (source/install/installer.c): builds the .so, vsnd/vmus/vtex and the
     * packs from the user's APK and OBBs before anything big is loaded; returns at once when
     * install.ok is valid (two getstats) or with the noinstall switch file. */
    installer_boot();
    gl_mt_init();
    soloader_init_all();
    boot_mark(BM_SO);
    {
        /* L/R act as LB/RB while a UI window has the pad (see fndk_controls.cpp). */
        extern volatile int *fndk_ui_state_ptr;
        uintptr_t keys = so_symbol(&so_mod, "rgl_keys");
        uintptr_t scs = so_symbol(&so_mod, "_ZN7rglKeys20set_controller_stateE19rglController_state");
        if (keys && scs && ((const uint32_t *)scs)[1] == 0xE5801C00) /* str r1, [r0, #0xc00] */
            fndk_ui_state_ptr = (volatile int *)(keys + 0xC00);
        else
            sceClibPrintf("[pad] rgl_keys state not found, L/R stay LT/RT\n");
        /* Front touch on/off lives in rgl_config.enable_gamepad_vibration (+0x150, see patch.c). */
        extern volatile int *fndk_front_touch_ptr;
        uintptr_t cfg = so_symbol(&so_mod, "rgl_config");
        if (cfg)
            fndk_front_touch_ptr = (volatile int *)(cfg + 0x150);
        /* Rear touch weapon switch (fndk_controls.cpp pollRear): only with ux0:data/warband/reartouch. */
        extern volatile int fndk_rear_touch;
        fndk_rear_touch = port_flag("reartouch");
        sceClibPrintf("[reartouch] %s\n", fndk_rear_touch ? "on" : "off");
        /* SELECT cheats follow rgl_config.cheat_mode (+0xC4, Options "Cheats"; cheat.c). */
        int cheat_init(uintptr_t cfg);
        cheat_init(cfg);
    }
    // After the fixed-address .so loads, so the spill blocks cannot take their place.
    warband_spill_init();
    boot_mark(BM_SPILL);
    /* Read-ahead right here; its foreground gate keeps it out of the way of
     * the listings, gl_init, the splash and the engine. noboot_raearly: after the listings join. */
    readahead_start(1);
    java_init_gamepad();

    // Warband is a pure NativeActivity game: no JNI_OnLoad.
    int (*JNI_OnLoad)(void *jvm) = (void *)so_symbol(&so_mod, "JNI_OnLoad");
    if (JNI_OnLoad)
        JNI_OnLoad(&jvm);

    gl_init();
    boot_mark(BM_GLINIT);
    splash_show(); /* Warband picture until the engine's first frame */
    boot_mark(BM_SPLASH);
    void ui_release_late(void); /* installer screen (instui.c), Vita3K only: after vitaGL's swaps */
    ui_release_late();

    /* Ship a known-good rgl_config.txt; the engine keeps it current afterwards,
     * so only copy it when missing (player option changes survive). */
    if (!file_exists(DATA_PATH "rgl_config.txt")) {
        uint8_t *buf;
        size_t sz;
        if (file_load("app0:rgl_config.txt", &buf, &sz)) {
            file_save(DATA_PATH "rgl_config.txt", buf, sz);
            free(buf);
        }
    }

#ifndef NDK_PORT
    // ... do some initialization

    while (1) {
        // ... render call
        gl_swap();
    }
#else
    /* listthread: the listings must be complete before the engine runs */
    void texset_join(void);
    texset_join();
    boot_mark(BM_LISTJOIN);
    /* Late start (noboot_raearly): after the listings, gl_init and the splash: sharing the card with
     * them made those 4-5 s slower (measured: lists 2042 -> 7009 ms, frame1 5458 -> 9362).
     * No-op if it started after the spill init. */
    readahead_start(0);

    // Build a fake ANativeActivity that the game's onCreate will receive
    ANativeActivity *activity = malloc(sizeof(ANativeActivity));
    activity->callbacks = malloc(sizeof(ANativeActivityCallbacks));
    activity->env = &jni; // from FalsoJNI
    activity->vm = &jvm;  // from FalsoJNI
    activity->clazz = (jclass)0x42424242;
    activity->internalDataPath = DATA_PATH;
    activity->externalDataPath = DATA_PATH;
    activity->obbPath = DATA_PATH;
    activity->sdkVersion = 17;
    activity->instance = NULL;

    // Drive the activity lifecycle
    int (*ANativeActivity_onCreate)(ANativeActivity *, void *, size_t) =
        (void *)so_symbol(&so_mod, "ANativeActivity_onCreate");
    ANativeActivity_onCreate(activity, NULL, 0);

    activity->callbacks->onStart(activity);
    activity->callbacks->onResume(activity);

    // Wire up input and the native window
    AInputQueue *aInputQueue = AInputQueue_create();
    activity->callbacks->onInputQueueCreated(activity, aInputQueue);

    ANativeWindow *aNativeWindow = ANativeWindow_create();
    activity->callbacks->onNativeWindowCreated(activity, aNativeWindow);

    activity->callbacks->onWindowFocusChanged(activity, 1);
    boot_mark(BM_LIFECYCLE);
#endif

    sceKernelExitDeleteThread(0);
}

#ifndef NDK_PORT
void controls_handler_key(int32_t keycode, ControlsAction action) {
    // Call into the .so here
}

void controls_handler_touch(int32_t id, float x, float y, ControlsAction action) {
    // Call into the .so here
}

void controls_handler_analog(ControlsStickId which, float x, float y, ControlsAction action) {
    // Call into the .so here
}
#endif
