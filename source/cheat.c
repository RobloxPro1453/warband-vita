/*
 * cheat.c - the engine's own keyboard cheats on SELECT + a button.
 *
 * The engine has every cheat already; they only need Ctrl + a key while cheat_mode
 * (rgl_config+0xC4, Options > "Cheats", see options_patch.c) is on. Android input never
 * writes those key slots, so this file writes them into rgl_keys itself, on the game
 * thread, right after rglKeys::tick (tapconfirm.c tick_hook):
 *
 *   rgl_keys: cur[256] ints at +0, prev[256] at +0x400. rglKeys::tick copies cur -> prev,
 *   then applies the Android events (slots 4, 19-22, 66, 96-108 only). Window checks run in
 *   rglWindow_manager::tick, before rglKeys::tick of the same frame, and only for the top
 *   window. So a slot set here is seen by everything up to the next rglKeys::tick.
 *
 * A cheat is one pulse:
 *   tick A: modifiers cur = prev = 1 (held, no edge), the key cur = 1, prev = 0 (pressed);
 *   tick B: all of them cur = prev = 0 (no release edge either).
 * Ctrl is slot 0, which is also the left-mouse slot (a release of it is a click in
 * conversations, tapconfirm.c), hence never an edge. Only one pulse is live at a time;
 * two-step cheats (heal you, then your horse) queue.
 *
 * Context comes from tapconfirm.c's Map_window::check and Tactical_window::check hooks:
 * whichever ran since the last rglKeys::tick (MAP / BATTLE), else OTHER (inventory,
 * character, party, menus...).
 *
 * Mapping (cheats on, SELECT held; the buttons are kept from the game, fndk_controls.cpp):
 *   Square    BATTLE Ctrl+H, then Ctrl+Shift+H (heal you, heal your horse)
 *             OTHER  Ctrl+X (inventory +1000 gold, character +1000 XP, party +210 XP)
 *   Triangle  MAP    Ctrl+T (show all parties, toggles)
 *             BATTLE Ctrl+Alt+F4 (knock out all enemies)
 *             OTHER  Ctrl+L (character: next level)
 *   Circle    BATTLE Ctrl+Shift+F8 (all enemies flee)
 *             OTHER  Ctrl+W (character: +50 to every weapon proficiency)
 *   Right     BATTLE Ctrl+F4 (knock out one enemy)
 *   Left      BATTLE Ctrl+F9 (slow motion on/off)
 *   Cross     MAP    while held (+4 ticks after release; was 2): Ctrl held, Cross reaches the game,
 *                    Ctrl+click = teleport the party (Map_window::handle_mouse)
 * Never: Ctrl+F (34, recompiles every shader) and Ctrl+Shift+M (41).
 *
 * Engine checks (disassembly): Tactical_window::handle_user_input_cheat_mode 0x2e4338
 * (H 0x2e5300, F4 0x2e44cc, F8 0x2e4da4, F9 0x2e4374, Shift 0xec/0xf0, Alt 0xe4/0xe8),
 * Inventory_window::check 0x2ffff4 (X), Character_window::check 0x2bbeec (X), 0x2bbf90 (L),
 * 0x2bc0b8 (W), Party_window::check 0x2ebb78 (X), Game::tick 0x32b700 (T),
 * Map_window::handle_mouse 0x327d6c (Ctrl + cheat_mode).
 *
 * Off for good: ux0:data/warband/nocheat (no Options row, nothing injected).
 */
#include <stdint.h>
#include <psp2/ctrl.h>
#include <psp2/kernel/clib.h>
#include "bootcuts.h"
#include <so_util/so_util.h>
#include "lang.h"

extern so_module so_mod;

/* The engine's own message line (bottom left, game font, fades out by itself) when a
 * map or battle cheat fires. post_message_to_screen(rglString const&, int const& color)
 * = rglWindow_manager::post_message_line(text, color, false). Engine thread (rglKeys::tick).
 * Off: ux0:data/warband/nocheatmsg. */
static void (*msg_post)(void *str, const int *color);
static void *(*msg_str_ctor)(void *s, const char *c);
static void *(*msg_str_dtor)(void *s);
static int msg_off;

static void cheat_msg(const char *en, const char *tr) {
    if (msg_off || !msg_post || !en)
        return;
    const char *l = port_lang();
    const char *t = (l && l[0] == 't' && l[1] == 'r' && tr) ? tr : en;
    uint64_t str[0x100 / 8]; /* rglString is 0x90 bytes */
    int color = (int)0xFFFFFFFF;
    msg_str_ctor(str, t);
    msg_post(str, &color);
    msg_str_dtor(str);
    sceClibPrintf("[cheatmsg] %s\n", t);
}

int charfocus_level_capped(int *level); /* charfocus.c: Character screen at the level cap */
extern volatile int *fndk_cheat_ptr;       /* fndk_controls.cpp: rgl_config+0xC4, NULL = off */
extern volatile uint32_t fndk_cheat_req;   /* SCE_CTRL_* bits pressed with SELECT */
extern volatile int fndk_cheat_cross;      /* SELECT + Cross held */

enum { CX_OTHER = 0, CX_MAP = 1, CX_BATTLE = 2 };
static const char *const cx_name[] = { "other", "map", "battle" };

#define S_CTRL  0
#define S_F     34  /* never */
#define S_H     36
#define S_L     40
#define S_M     41  /* never (with Ctrl+Shift) */
#define S_T     48
#define S_W     51
#define S_X     52
#define S_ALT   57
#define S_SHIFT 59
#define S_F4    114
#define S_F8    118
#define S_F9    119

struct step {
    const char *what;
    const char *msg_en, *msg_tr; /* message line text, NULL = none */
    uint8_t mod[3];  /* Ctrl first; 0xff = none */
    uint8_t key;
};

static const struct step st_heal = { "Ctrl+H (heal you)", "Cheat: you are healed", "Hile: iyileştin", { S_CTRL, 0xff, 0xff }, S_H };
static const struct step st_heal_horse = { "Ctrl+Shift+H (heal your horse)", "Cheat: your horse is healed", "Hile: atın iyileşti", { S_CTRL, S_SHIFT, 0xff }, S_H };
static const struct step st_x = { "Ctrl+X (gold / XP)", NULL, NULL, { S_CTRL, 0xff, 0xff }, S_X };
static const struct step st_t = { "Ctrl+T (show all parties)", "Cheat: show all parties", "Hile: bütün birlikleri göster", { S_CTRL, 0xff, 0xff }, S_T };
static const struct step st_ko_all = { "Ctrl+Alt+F4 (knock out all enemies)", "Cheat: all enemies knocked out", "Hile: bütün düşmanlar yere serildi", { S_CTRL, S_ALT, 0xff }, S_F4 };
static const struct step st_l = { "Ctrl+L (next level)", NULL, NULL, { S_CTRL, 0xff, 0xff }, S_L };
static const struct step st_flee = { "Ctrl+Shift+F8 (all enemies flee)", "Cheat: enemies flee", "Hile: düşmanlar kaçıyor", { S_CTRL, S_SHIFT, 0xff }, S_F8 };
static const struct step st_w = { "Ctrl+W (+50 proficiencies)", NULL, NULL, { S_CTRL, 0xff, 0xff }, S_W };
static const struct step st_ko_one = { "Ctrl+F4 (knock out one enemy)", "Cheat: one enemy knocked out", "Hile: bir düşman yere serildi", { S_CTRL, 0xff, 0xff }, S_F4 };
static const struct step st_slowmo = { "Ctrl+F9 (slow motion)", "Cheat: slow motion on/off", "Hile: ağır çekim açıldı/kapandı", { S_CTRL, 0xff, 0xff }, S_F9 };

static int ctx_seen;                       /* CX_* bits stamped since the last rglKeys::tick */

#define QMAX 4
static const struct step *queue[QMAX];
static const char *queue_btn[QMAX];
static int q_n, q_wait;
static const struct step *live;            /* pulse set at the last tick, cleared at this one */

static int tp_hold, tp_tail;               /* map teleport: Ctrl held for Cross */

void cheat_ctx(int ctx) {
    ctx_seen |= ctx == CX_MAP ? 1 : 2;
}

static int *cur(uint8_t *k, int s) { return (int *)(k + s * 4); }
static int *prv(uint8_t *k, int s) { return (int *)(k + 0x400 + s * 4); }

static int slot_free(uint8_t *k, int s) {
    return *cur(k, s) == 0 && *prv(k, s) == 0;
}

static int step_free(uint8_t *k, const struct step *st) {
    for (int i = 0; i < 3; i++)
        if (st->mod[i] != 0xff && !slot_free(k, st->mod[i]))
            return 0;
    return slot_free(k, st->key);
}

static void step_write(uint8_t *k, const struct step *st, int on) {
    for (int i = 0; i < 3; i++)
        if (st->mod[i] != 0xff)
            *cur(k, st->mod[i]) = *prv(k, st->mod[i]) = on;
    *cur(k, st->key) = on;
    *prv(k, st->key) = 0;
}

static int step_banned(const struct step *st) {
    int shift = 0;
    for (int i = 0; i < 3; i++)
        if (st->mod[i] == S_SHIFT)
            shift = 1;
    return st->key == S_F || (st->key == S_M && shift);
}

static void push(const struct step *st, const char *btn) {
    if (q_n < QMAX) {
        queue[q_n] = st;
        queue_btn[q_n] = btn;
        q_n++;
    }
}

static void drop_all(uint8_t *k) {
    if (live) {
        step_write(k, live, 0);
        live = NULL;
    }
    if (tp_hold) {
        *cur(k, S_CTRL) = *prv(k, S_CTRL) = 0;
        tp_hold = 0;
    }
    q_n = 0;
    q_wait = 0;
}

void cheat_tick(uint8_t *k) {
    int seen = ctx_seen;
    ctx_seen = 0;
    if (!k || !fndk_cheat_ptr)
        return;
    int ctx = (seen & 2) ? CX_BATTLE : (seen & 1) ? CX_MAP : CX_OTHER;
    int on = *fndk_cheat_ptr != 0;

    if (live) { /* tick B of the pulse set at the last tick */
        step_write(k, live, 0);
        live = NULL;
    }
    if (!on) {
        drop_all(k);
        __atomic_exchange_n(&fndk_cheat_req, 0, __ATOMIC_SEQ_CST);
        return;
    }

    /* map teleport: Ctrl held while Cross is held, and 2 ticks after */
    if (fndk_cheat_cross && ctx == CX_MAP) {
        if (!tp_hold && slot_free(k, S_CTRL)) {
            tp_hold = 1;
            sceClibPrintf("[cheat] map SELECT+Cross: Ctrl held for the click (teleport)\n");
            cheat_msg("Cheat: teleport", "Hile: ışınlanma");
        }
        if (tp_hold) {
            *cur(k, S_CTRL) = *prv(k, S_CTRL) = 1;
            tp_tail = 4; /* 2 -> 4 frames */
        }
    } else if (tp_hold) {
        if (ctx == CX_MAP && tp_tail-- > 0)
            *cur(k, S_CTRL) = *prv(k, S_CTRL) = 1;
        else {
            *cur(k, S_CTRL) = *prv(k, S_CTRL) = 0;
            tp_hold = 0;
        }
    }

    uint32_t req = __atomic_exchange_n(&fndk_cheat_req, 0, __ATOMIC_SEQ_CST);
    if (req) {
        static const struct { uint32_t bit; const char *name; } b[] = {
            { SCE_CTRL_SQUARE, "Square" }, { SCE_CTRL_TRIANGLE, "Triangle" }, { SCE_CTRL_CIRCLE, "Circle" },
            { SCE_CTRL_RIGHT, "Right" }, { SCE_CTRL_LEFT, "Left" },
        };
        for (unsigned i = 0; i < sizeof(b) / sizeof(b[0]); i++) {
            if (!(req & b[i].bit))
                continue;
            int n0 = q_n, cap_lv = 0;
            switch (b[i].bit) {
            case SCE_CTRL_SQUARE:
                if (ctx == CX_BATTLE) { push(&st_heal, b[i].name); push(&st_heal_horse, b[i].name); }
                else if (ctx == CX_OTHER) push(&st_x, b[i].name);
                break;
            case SCE_CTRL_TRIANGLE:
                if (ctx == CX_OTHER && charfocus_level_capped(&cap_lv)) {
                    /* past level 63 the engine runs off its level table (charfocus.c) */
                    sceClibPrintf("[cheat] other SELECT+%s: level %d, cap reached, no level up\n", b[i].name, cap_lv);
                    cheat_msg("Cheat: maximum level reached", "Hile: en yüksek seviyeye ulaşıldı");
                    break;
                }
                push(ctx == CX_MAP ? &st_t : ctx == CX_BATTLE ? &st_ko_all : &st_l, b[i].name);
                break;
            case SCE_CTRL_CIRCLE:
                if (ctx == CX_BATTLE) push(&st_flee, b[i].name);
                else if (ctx == CX_OTHER) push(&st_w, b[i].name);
                break;
            case SCE_CTRL_RIGHT:
                if (ctx == CX_BATTLE) push(&st_ko_one, b[i].name);
                break;
            case SCE_CTRL_LEFT:
                if (ctx == CX_BATTLE) push(&st_slowmo, b[i].name);
                break;
            }
            if (q_n == n0)
                sceClibPrintf("[cheat] %s SELECT+%s: nothing here\n", cx_name[ctx], b[i].name);
        }
    }

    /* start the next pulse when its slots are free (teleport hold or a real key may hold one) */
    if (q_n && !live) {
        const struct step *st = queue[0];
        const char *why = NULL;
        if (step_banned(st))
            why = "never injected";
        else if (step_free(k, st)) {
            step_write(k, st, 1);
            live = st;
            sceClibPrintf("[cheat] %s SELECT+%s: %s\n", cx_name[ctx], queue_btn[0], st->what);
            if (ctx != CX_OTHER)
                cheat_msg(st->msg_en, st->msg_tr);
        } else if (++q_wait > 30)
            why = "key busy";
        if (live || why) {
            if (why)
                sceClibPrintf("[cheat] %s SELECT+%s: %s dropped (%s)\n", cx_name[ctx], queue_btn[0], st->what, why);
            for (int i = 1; i < q_n; i++) {
                queue[i - 1] = queue[i];
                queue_btn[i - 1] = queue_btn[i];
            }
            q_n--;
            q_wait = 0;
        }
    }
}

/* main.c: cfg = rgl_config. Returns 1 when the cheat keys are wired. */
int cheat_init(uintptr_t cfg) {
    if (!cfg || port_flag("nocheat")) {
        sceClibPrintf("[cheat] off%s\n", cfg ? " (nocheat)" : " (no rgl_config)");
        return 0;
    }
    fndk_cheat_ptr = (volatile int *)(cfg + 0xC4);
    msg_off = port_flag("nocheatmsg");
    msg_str_ctor = (void *)so_symbol(&so_mod, "_ZN9rglStringC1EPKc");
    msg_str_dtor = (void *)so_symbol(&so_mod, "_ZN9rglStringD1Ev");
    msg_post = (void *)so_symbol(&so_mod, "_Z22post_message_to_screenRK9rglStringRKi");
    if (!msg_str_ctor || !msg_str_dtor || !msg_post)
        msg_post = NULL;
    sceClibPrintf("[cheatmsg] %s\n", msg_off ? "off (nocheatmsg)" : msg_post ? "on" : "off (symbol missing)");
    /* rgl_config.txt is parsed later by the engine: the value here is not the saved one yet */
    sceClibPrintf("[cheat] keys on SELECT (live while Options > Cheats is on)\n");
    return 1;
}
