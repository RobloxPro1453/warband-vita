/*
 * shadowauto.c - character shadows switched per mission by the port.
 *
 * From the disassembly: rgl_config+0x28 (enable_character_shadows) and
 * +0x90 (character_shadow_detail) are read live every frame (rglStrategic_entity::render, Mission::
 * update_shadow_quality, rglScene::render); no shadow resource is created at load and nothing is
 * freed when the flag goes to 0, so the flag can change at any frame.
 * Device test: shadows on (detail 0.05) are free in 25v25 (30 fps) but cost 2-3 fps and ~4.6 MB
 * phy in 53v53. So:
 *   - mission start (Mission::setup_battle_scene, warband.c): OFF (= the user's values).
 *   - decision ~2 s after the first Mission::tick (custom battle agents spawn in the first ticks):
 *     "fits" if the scene is in the allow list (quick battle, random, village, training ground,
 *     tutorial; town/castle/siege/unknown: OFF) and alive agents (soldiers and horses with an
 *     entity) <= 80.
 *   - "fits" does not switch ON at once. The first 20-30 s of a field battle run at 22-28 fps with
 *     or without shadows (deployment, streaming); ON at 2 s put the shadow cost on the heaviest
 *     moment, and the fps guard (from 30 s) or the phy rule often took the shadows away again
 *     (a test log: ON at 2.0 s with 4240 KB phy free, OFF for phy at 5.0 s). ON only once
 *     fps >= fps_min + 1 (28) for on_calm_secs (3) and phy free >= phy_min_kb + on_margin_kb
 *     (3.5 + 2 MB, about what the shadows themselves take), OFF ("wait") until then. The same phy
 *     margin applies to a re-ON after a count OFF.
 *   - while ON, OFF when: alive >= 95 for 2 s (count), free PHYCONT < 3.5 MB for 2 s (phy),
 *     vgl_oom_events rose (oom), slow frames add up to 5 s (fps; only from 30 s after the first tick and
 *     10 s after the last switch). A sample below 27 fps adds its length to a counter, a faster one takes
 *     1/fps_decay (8) of its length off: 5 s in a row turns them off as before, and so do short dips that
 *     keep coming (a user's 25v25: shadows on dipped to 22-25 again and again, off stayed near 30).
 *     Why fps and not limiter sleep < 2 ms/fr: a 25v25 test battle ran 29.2-29.9 fps
 *     with shadows on but limiter sleep only 0.3-0.6 ms/fr the whole battle, and every 25v25 log
 *     (shadows off too) had 22-28 fps and < 1 ms sleep in the first ~20 s (deployment,
 *     streaming). A sleep rule would have turned shadows off for good in every 25v25.
 *     phy/oom/fps OFFs stay OFF for the mission; after a count OFF (or a count decision) shadows
 *     come back when alive <= 70, phy free >= 5.5 MB (phy_min_kb + on_margin_kb) and fps >= 28
 *     for 10 s and the last switch is >= 10 s ago.
 *   - ON = +0x28 1, +0x90 0.05. OFF = the user's values. Auto mode only when the user's +0x28 is 0
 *     (shipped default); a user 1 keeps the engine behaviour (always on, nothing written).
 *   - ON never outlives the mission: Mission::tick missing for 1.5 s (menus, map, loading) puts the
 *     user's values back until the next tick; mission end (Map_window::activate, end_active_game,
 *     the next setup_battle_scene, clear_all outside a setup) restores them and prints a summary.
 *   - rglConfig::write (Options close, exit, the engine's own saves) is wrapped: while ON the user's
 *     values are put back for the write, so rgl_config.txt never gets the forced values.
 *
 * Switches (ux0:data/warband/): noshadowauto = all off (rgl_config values untouched, the engine behaviour).
 * shadowauto.txt (optional, "key value" lines): on_max 80, off_min 95, off_secs 2, phy_min_kb 3584,
 * fps_min 27, fps_secs 5, fps_decay 8, fps_after_s 30, reon 1, reon_max 70, reon_secs 10, decide_ms 2000, detail 0.05,
 * allscenes 0 (1 = ignore the scene list), status_secs 10 (status line period in a mission, 0 off),
 * on_calm_secs 3, on_margin_kb 2048.
 *
 * Everything but the write hook runs on the game thread (Mission::tick, Render3DEnvironment and the
 * mission hooks); the GL thread only reads the two config words.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/io/fcntl.h>
#include <so_util/so_util.h>
#include <vitaGL.h>
#include "bootcuts.h"

extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);
const char *vis_mission_site_id(const void *mission, int *idx); /* visitors.c */
extern volatile uint32_t vgl_oom_events;                         /* vitaGL (patches/vitagl.patch) */
extern volatile uint32_t pg_game_frames;                         /* perfgame.c */
int perfgame_lim_sleep_total(uint32_t *us);                      /* perfgame.c */

#define CFG_ON 0x28
#define CFG_DETAIL 0x90

/* thresholds (shadowauto.txt) */
static int k_on_max = 80, k_off_min = 95, k_off_secs = 2, k_phy_min_kb = 3584, k_fps_min = 27,
           k_fps_secs = 5, k_fps_decay = 8, k_fps_after_s = 30, k_reon = 1, k_reon_max = 70, k_reon_secs = 10, k_decide_ms = 2000, k_allscenes = 0,
           k_status_secs = 10, k_on_calm_secs = 3, k_on_margin_kb = 2048;
static float k_detail = 0.05f;

static int sa_on;                 /* auto mode installed */
static uint8_t *cfg;              /* rgl_config */
static int user_on = -1;          /* the user's +0x28 / +0x90 (snapshot at each mission start) */
static float user_detail;
static volatile int applied_on;   /* cfg holds the forced ON values right now */

/* per mission */
enum { R_NONE, R_SCENE, R_COUNT, R_PHY, R_OOM, R_FPS, R_USER, R_WAIT };
static const char *const r_txt[] = { "fits", "scene", "count", "phy", "oom", "fps", "user", "wait" };
static struct {
    int active;          /* between setup_battle_scene and the end */
    int user_mode;       /* user's +0x28 was 1: always on, nothing written */
    uint8_t *mission;
    char scene[40];
    uint32_t t_first;    /* first Mission::tick, ms; 0 = not yet */
    uint32_t t_last_tick, f_last_tick;
    int decided, want_on; /* want_on: the auto state (applied unless suspended) */
    int last_reason, final_off;
    uint32_t t_switch;   /* last ON/OFF switch, ms */
    uint32_t t_sample, t_status;
    uint32_t oom0, sleep0, frames0, t_fr0; /* limiter sleep and game frames at t_fr0 */
    uint32_t c_count, c_phy, c_fps, c_reon; /* condition start, ms (0 = condition false) */
    uint32_t slow_ms; /* fps guard: slow sample time, decays on fast samples (shadows ON only) */
    uint32_t on_ms, t_on_since;
    int n_on, n_off, n_susp, max_alive, min_phy_kb;
    int suspended;
    int c87_held;        /* "ON held back" printed once per mission */
} m;
int c87_shadow_room(unsigned *vf_kb, unsigned *waiting); /* c87.c */

static uint32_t now_ms(void) { return (uint32_t)(sceKernelGetProcessTimeWide() / 1000); }
/* sceClibPrintf has no %f: hundredths as "%d.%02d" */
#define H2(f) (int)((f) * 100.0f + 0.5f) / 100, (int)((f) * 100.0f + 0.5f) % 100

static void write_cfg(int on) {
    if (on) {
        *(volatile float *)(cfg + CFG_DETAIL) = k_detail;
        *(volatile int *)(cfg + CFG_ON) = 1;
    } else {
        *(volatile int *)(cfg + CFG_ON) = user_on;
        *(volatile float *)(cfg + CFG_DETAIL) = user_detail;
    }
    applied_on = on;
}

/* ---- rglConfig::write: the user's values go to rgl_config.txt ---------------------------- */
static void (*cw_orig)(void *c, void *f);
static void cw_hook(void *c, void *f) {
    if (!applied_on || (uint8_t *)c != cfg) {
        cw_orig(c, f);
        return;
    }
    int on = *(volatile int *)(cfg + CFG_ON);
    float det = *(volatile float *)(cfg + CFG_DETAIL);
    *(volatile int *)(cfg + CFG_ON) = user_on;
    *(volatile float *)(cfg + CFG_DETAIL) = user_detail;
    cw_orig(c, f);
    *(volatile float *)(cfg + CFG_DETAIL) = det;
    *(volatile int *)(cfg + CFG_ON) = on;
    sceClibPrintf("[shadow] rgl_config written with the user's values (%d / %d.%02d), shadows stay on\n",
                  user_on, H2(user_detail));
}

/* ---- state ------------------------------------------------------------------------------- */
static int count_alive(const uint8_t *mi, int *slots) {
    int cnt = *(const int *)(mi + 4), alive = 0;
    *slots = cnt;
    uint8_t *const *chunks = *(uint8_t *const *const *)(mi + 0x18);
    if (!chunks || cnt <= 0 || cnt > 4096)
        return 0;
    for (int i = 0; i < cnt; i++) {
        const uint8_t *c = chunks[i >> 4];
        if (!c)
            continue;
        const uint8_t *ag = c + (i & 15) * 0x5eb0;
        if (*(const int *)(ag + 4) && *(const int *)(ag + 0x28) == 0 && *(void *const *)(ag + 0x4f8))
            alive++;
    }
    return alive;
}

static int scene_allowed(const char *s) {
    static const char *const allow[] = { "scn_quick_battle_scene_", "scn_random_scene_", "scn_village_",
                                         "scn_training_ground", "scn_tutorial_" };
    if (k_allscenes)
        return 1;
    for (unsigned i = 0; i < sizeof(allow) / sizeof(allow[0]); i++)
        if (!strncmp(s, allow[i], strlen(allow[i])))
            return 1;
    return 0;
}

static int cur_fps10 = -1; /* game fps x10 over the last sample, -1 = no valid sample */
static void set_state(int on, int reason, uint32_t t, int alive, int slots, int phy_kb, uint32_t spf_us,
                      const char *why) {
    if (on && !m.want_on) {
        m.t_on_since = t;
        m.n_on++;
    } else if (!on && m.want_on) {
        m.on_ms += t - m.t_on_since;
        m.n_off++;
    }
    m.want_on = on;
    m.last_reason = reason;
    m.t_switch = t;
    m.c_count = m.c_phy = m.c_fps = m.c_reon = 0;
    m.slow_ms = 0;
    if (!m.suspended)
        write_cfg(on);
    sceClibPrintf("[shadow] mission %s agents %d: %s (%s) | slots %d, phy free %d KB, oom %u, fps %d.%d, lim sleep "
                  "%u.%u ms/fr, t %u.%u s\n",
                  m.scene, alive, on ? "ON" : "OFF", why, slots, phy_kb, (unsigned)(vgl_oom_events - m.oom0),
                  cur_fps10 < 0 ? 0 : cur_fps10 / 10, cur_fps10 < 0 ? 0 : cur_fps10 % 10,
                  (unsigned)(spf_us / 1000), (unsigned)(spf_us / 100 % 10), (unsigned)((t - m.t_first) / 1000),
                  (unsigned)((t - m.t_first) / 100 % 10));
}

static void mission_end(const char *why) {
    if (!m.active)
        return;
    uint32_t t = now_ms();
    if (m.want_on)
        m.on_ms += t - m.t_on_since;
    if (applied_on)
        write_cfg(0);
    uint32_t total = m.t_first ? t - m.t_first : 0;
    if (m.user_mode)
        sceClibPrintf("[shadow] mission %s end (%s): user value on, not driven\n", m.scene, why);
    else
        sceClibPrintf("[shadow] mission %s end (%s): on %u s, off %u s, switches %d (on %d, off %d), last %s (%s)%s, "
                      "max alive %d, min phy free %d KB, paused %d, user values restored (%d / %d.%02d)\n",
                      m.scene, why, (unsigned)(m.on_ms / 1000), (unsigned)((total - m.on_ms) / 1000), m.n_on + m.n_off,
                      m.n_on, m.n_off, m.want_on ? "ON" : "OFF", r_txt[m.last_reason], m.decided ? "" : " (no decision)", m.max_alive,
                      m.min_phy_kb < 0 ? 0 : m.min_phy_kb, m.n_susp, user_on, H2(user_detail));
    m.active = 0;
}

void shadowauto_mission_end(const char *why) {
    if (sa_on)
        mission_end(why);
}

/* warband.c setup_scene_hook, after Mission::setup_battle_scene */
void shadowauto_mission_start(void *mission) {
    if (!sa_on)
        return;
    mission_end("next mission");
    if (applied_on)
        write_cfg(0);
    memset(&m, 0, sizeof(m));
    m.active = 1;
    m.mission = mission;
    m.min_phy_kb = -1;
    user_on = *(volatile int *)(cfg + CFG_ON);
    user_detail = *(volatile float *)(cfg + CFG_DETAIL);
    int idx = -1;
    const char *id = vis_mission_site_id(mission, &idx);
    unsigned k = 0;
    for (; id && k < sizeof(m.scene) - 1 && id[k] > ' ' && id[k] < 127; k++)
        m.scene[k] = id[k];
    if (!k)
        sceClibSnprintf(m.scene, sizeof(m.scene), "?(site %d)", idx);
    m.user_mode = user_on != 0;
    sceClibPrintf("[shadow] mission %s start: %s (user values %d / %d.%02d)\n", m.scene,
                  m.user_mode ? "user has shadows on in rgl_config.txt: always on, auto mode idle"
                              : "OFF until the decision",
                  user_on, H2(user_detail));
}

/* perfgame.c r3d_hook, every game frame: no Mission::tick for 1.5 s -> the user's values */
void shadowauto_frame(void) {
    if (!applied_on || !m.active)
        return;
    if (pg_game_frames - m.f_last_tick < 20 || now_ms() - m.t_last_tick < 1500)
        return;
    write_cfg(0);
    m.suspended = 1;
    if (m.n_susp++ < 3)
        sceClibPrintf("[shadow] mission %s: no Mission::tick for 1.5 s, user values until it ticks again\n", m.scene);
}

/* perfgame.c mtick_hook, before Mission::tick */
void shadowauto_tick(uint8_t *mission) {
    if (!sa_on || !m.active || m.user_mode)
        return;
    uint32_t t = now_ms();
    if (m.suspended) {
        m.suspended = 0;
        write_cfg(m.want_on);
        m.c_count = m.c_phy = m.c_fps = m.c_reon = 0; /* windows restart after a pause */
        m.t_sample = 0;
    }
    m.mission = mission;
    m.t_last_tick = t;
    m.f_last_tick = pg_game_frames;
    if (!m.t_first) {
        m.t_first = t;
        m.t_status = t;
        m.oom0 = vgl_oom_events;
        perfgame_lim_sleep_total(&m.sleep0);
        m.frames0 = pg_game_frames;
        m.t_fr0 = t;
        return;
    }
    if (m.t_sample && t - m.t_sample < 1000)
        return;
    if (m.decided && m.last_reason == R_SCENE) /* town, castle, siege, unknown: nothing to watch */
        return;
    if (!m.decided && t - m.t_first < (uint32_t)k_decide_ms)
        return;
    int gap = m.t_sample && t - m.t_sample > 3000; /* long frames: the "for N s" windows restart */
    m.t_sample = t;
    if (gap)
        m.c_count = m.c_phy = m.c_fps = m.c_reon = 0;

    int slots, alive = count_alive(mission, &slots);
    int phy_kb = (int)(vglMemFree(VGL_MEM_PHYCONT) >> 10);
    uint32_t sl, fr = pg_game_frames, dt = t - m.t_fr0;
    perfgame_lim_sleep_total(&sl);
    uint32_t dfr = fr - m.frames0, spf = dfr ? (sl - m.sleep0) / dfr : 0;
    /* game fps over the sample; none across a pause or a long frame (the windows restart there) */
    int fps10 = dt >= 500 && dt <= 3000 && dfr ? (int)(dfr * 10000u / dt) : -1;
    cur_fps10 = fps10;
    m.sleep0 = sl;
    m.frames0 = fr;
    m.t_fr0 = t;
    int oom = vgl_oom_events != m.oom0;
    if (alive > m.max_alive)
        m.max_alive = alive;
    if (m.min_phy_kb < 0 || phy_kb < m.min_phy_kb)
        m.min_phy_kb = phy_kb;
    char why[48];

    if (!m.decided) {
        m.decided = 1;
        m.want_on = 0;
        if (!scene_allowed(m.scene))
            m.final_off = 1, set_state(0, R_SCENE, t, alive, slots, phy_kb, spf, "scene not in the field list");
        else if (oom)
            m.final_off = 1, set_state(0, R_OOM, t, alive, slots, phy_kb, spf, "vgl oom");
        else if (phy_kb < k_phy_min_kb)
            m.final_off = 1, set_state(0, R_PHY, t, alive, slots, phy_kb, spf, "phy low");
        else if (alive > k_on_max) {
            sceClibSnprintf(why, sizeof(why), "count > %d", k_on_max);
            set_state(0, R_COUNT, t, alive, slots, phy_kb, spf, why);
        } else {
            /* fits, but ON only at a steady frame rate with phy headroom (OFF branch below) */
            sceClibSnprintf(why, sizeof(why), "fits <= %d, on at %d fps for %d s", k_on_max, k_fps_min + 1,
                            k_on_calm_secs);
            set_state(0, R_WAIT, t, alive, slots, phy_kb, spf, why);
        }
    } else if (m.want_on) {
        uint32_t need = (uint32_t)k_off_secs * 1000;
        m.c_count = alive >= k_off_min ? (m.c_count ? m.c_count : t) : 0;
        m.c_phy = phy_kb < k_phy_min_kb ? (m.c_phy ? m.c_phy : t) : 0;
        /* fps guard: not in the first fps_after_s of the mission (deployment and streaming are slow with
         * or without shadows) nor 10 s after a switch; a sample without fps restarts the window */
        int guard = t - m.t_first >= (uint32_t)k_fps_after_s * 1000 && t - m.t_switch >= 10000;
        if (guard && fps10 >= 0) {
            if (fps10 < k_fps_min * 10)
                m.slow_ms += dt;
            else {
                uint32_t dec = dt / (uint32_t)(k_fps_decay > 0 ? k_fps_decay : 1);
                m.slow_ms = m.slow_ms > dec ? m.slow_ms - dec : 0;
            }
        }
        if (oom)
            m.final_off = 1, set_state(0, R_OOM, t, alive, slots, phy_kb, spf, "vgl oom");
        else if (m.c_phy && t - m.c_phy >= need) {
            sceClibSnprintf(why, sizeof(why), "phy < %d KB for %d s", k_phy_min_kb, k_off_secs);
            m.final_off = 1, set_state(0, R_PHY, t, alive, slots, phy_kb, spf, why);
        } else if (m.slow_ms >= (uint32_t)k_fps_secs * 1000) {
            sceClibSnprintf(why, sizeof(why), "fps < %d for %d s (dips add up)", k_fps_min, k_fps_secs);
            m.final_off = 1, set_state(0, R_FPS, t, alive, slots, phy_kb, spf, why);
        } else if (m.c_count && t - m.c_count >= need) {
            sceClibSnprintf(why, sizeof(why), "count >= %d for %d s", k_off_min, k_off_secs);
            set_state(0, R_COUNT, t, alive, slots, phy_kb, spf, why);
        }
    } else {
        if (oom && !m.final_off) {
            m.final_off = 1;
            sceClibPrintf("[shadow] mission %s: vgl oom while off, stays OFF\n", m.scene);
        }
        int wait = m.last_reason == R_WAIT;
        if (!m.final_off && (wait || (k_reon && m.last_reason == R_COUNT))) {
            /* also not while the game is already slow (the fps guard would take it back for good), and
             * only with phy room for the shadows themselves (else the phy rule takes them back) */
            int fps_ok = fps10 >= (k_fps_min + 1) * 10;
            int max = wait ? k_on_max : k_reon_max;
            /* and only while c87.c waits for no stand-in buffer and vitaGL has >= 8 MB in all
             * (shadows take the pools the bodies' buffers come from) */
            unsigned c87_vf_kb, c87_wait;
            int c87_ok = c87_shadow_room(&c87_vf_kb, &c87_wait);
            if (!c87_ok && alive <= max && phy_kb >= k_phy_min_kb + k_on_margin_kb && fps_ok && !m.c87_held) {
                m.c87_held = 1;
                sceClibPrintf("[shadow] mission %s: ON held back by C87 (vgl free %u KB, need 8192; stand-in buffers "
                              "waiting %u)\n",
                              m.scene, c87_vf_kb, c87_wait);
            }
            m.c_reon = alive <= max && phy_kb >= k_phy_min_kb + k_on_margin_kb && fps_ok && c87_ok
                           ? (m.c_reon ? m.c_reon : t)
                           : 0;
            uint32_t need = (uint32_t)(wait ? k_on_calm_secs : k_reon_secs) * 1000;
            if (m.c_reon && t - m.c_reon >= need && (wait || t - m.t_switch >= need)) {
                if (wait)
                    sceClibSnprintf(why, sizeof(why), "steady: %d fps for %d s", k_fps_min + 1, k_on_calm_secs);
                else
                    sceClibSnprintf(why, sizeof(why), "re-on: count <= %d for %d s", k_reon_max, k_reon_secs);
                set_state(1, R_NONE, t, alive, slots, phy_kb, spf, why);
            }
        }
    }
    if (k_status_secs > 0 && t - m.t_status >= (uint32_t)k_status_secs * 1000) {
        m.t_status = t;
        sceClibPrintf("[shadow] status %s t %u s: %s, agents %d (slots %d), phy free %d KB, fps %d.%d, lim sleep %u.%u "
                      "ms/fr\n",
                      m.scene, (unsigned)((t - m.t_first) / 1000), m.want_on ? "ON" : m.final_off ? "OFF (final)" : "OFF",
                      alive, slots, phy_kb, fps10 < 0 ? 0 : fps10 / 10, fps10 < 0 ? 0 : fps10 % 10,
                      (unsigned)(spf / 1000), (unsigned)(spf / 100 % 10));
    }
}

/* ---- install ----------------------------------------------------------------------------- */
static void read_keys(void) {
    if (!port_flag("shadowauto.txt"))
        return;
    SceUID fd = sceIoOpen(DATA_PATH "shadowauto.txt", SCE_O_RDONLY, 0);
    if (fd < 0)
        return;
    char b[512];
    int n = sceIoRead(fd, b, sizeof(b) - 1);
    sceIoClose(fd);
    if (n <= 0)
        return;
    b[n] = 0;
    static const struct { const char *k; int *v; } keys[] = {
        { "on_max", &k_on_max }, { "off_min", &k_off_min }, { "off_secs", &k_off_secs },
        { "phy_min_kb", &k_phy_min_kb }, { "fps_min", &k_fps_min }, { "fps_secs", &k_fps_secs }, { "fps_decay", &k_fps_decay },
        { "fps_after_s", &k_fps_after_s },
        { "reon", &k_reon }, { "reon_max", &k_reon_max }, { "reon_secs", &k_reon_secs },
        { "decide_ms", &k_decide_ms }, { "allscenes", &k_allscenes }, { "status_secs", &k_status_secs },
        { "on_calm_secs", &k_on_calm_secs }, { "on_margin_kb", &k_on_margin_kb },
    };
    int used = 0;
    for (char *line = b; line && *line;) {
        char *nl = strchr(line, '\n');
        if (nl)
            *nl++ = 0;
        char key[24];
        char val[24];
        if (sscanf(line, "%23s %23s", key, val) == 2 && key[0] != '#') {
            if (!strcmp(key, "detail")) {
                float f = strtof(val, NULL);
                if (f > 0.0f && f <= 1.0f)
                    k_detail = f, used++;
            } else
                for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
                    if (!strcmp(key, keys[i].k)) {
                        *keys[i].v = atoi(val);
                        used++;
                    }
        }
        line = nl;
    }
    sceClibPrintf("[shadow] shadowauto.txt: %d keys\n", used);
}

void shadowauto_patch(void) {
    if (port_flag("noshadowauto")) {
        sceClibPrintf("[shadow] auto off (noshadowauto): rgl_config values apply untouched\n");
        return;
    }
    cfg = (uint8_t *)so_symbol(&so_mod, "rgl_config");
    uintptr_t w = so_symbol(&so_mod, "_ZN9rglConfig5writeEP7__sFILE"); /* 0x2430e4 */
    static const uint32_t wx[2] = { 0xE92D4FF0, 0xE24DDF45 };         /* push {r4-fp,lr}; sub sp,sp,#0x114 */
    if (!cfg || !w || !(*(uintptr_t *)&cw_orig = make_trampoline(w, (uintptr_t)&cw_hook, wx))) {
        sceClibPrintf("[shadow] auto OFF: %s\n", !cfg ? "no rgl_config" : "rglConfig::write hook failed");
        return;
    }
    read_keys();
    sa_on = 1;
    sceClibPrintf("[shadow] auto on: on <= %d agents (off at >= %d for %d s), phy min %d KB, fps guard < %d fps "
                  "adding up to %d s (decay 1/%d, from %d s), re-on %s (<= %d for %d s), %s, detail %d.%02d, decide at %d ms, on once %d fps "
                  "for %d s and phy >= %d KB, write hook on\n",
                  k_on_max, k_off_min, k_off_secs, k_phy_min_kb, k_fps_min, k_fps_secs, k_fps_decay, k_fps_after_s, k_reon ? "on" : "off",
                  k_reon_max, k_reon_secs, k_allscenes ? "all scenes" : "field scenes", H2(k_detail), k_decide_ms,
                  k_fps_min + 1, k_on_calm_secs, k_phy_min_kb + k_on_margin_kb);
}
