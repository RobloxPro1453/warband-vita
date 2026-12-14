/*
 * lang.c - English/Turkish selection (see lang.h).
 *
 * Engine facts (libMBExpMobile.so, Android 1.071):
 *  - initialize_stuff calls Language_Manager::set_language(rglString("en"), false)
 *    once (0x2562e0), the only call in the binary. Nothing reads language.txt,
 *    the locale or an Options entry, so the hook below is what picks the language.
 *  - set_language(this, rglString by value -> r1 = pointer to the caller's
 *    temporary, bool save). The caller destroys the temporary. With save = 1 it
 *    writes language.txt via open_personal_common_file and fputc's into the result
 *    without a NULL check (0x256614..0x25667c), so we pass save = 0 and write the
 *    file ourselves (port_lang_set).
 *  - Current language: rglString at language_manager + 0x1f6bc
 *    (rglString: +4 char *, +8 capacity, +12 length, +16 inline buffer[128]).
 *  - application_load_language_csv_files() (0x25a0a0): clears the text tables,
 *    reloads patch/ and mod_dir CSVs for the current language, then
 *    Game_screen::set_active_window(<top window id>) and posts
 *    "Language files are loaded...". The engine runs the same sequence itself in
 *    Game_window::handle_common_input (edit-mode reload, 0x25ed30).
 *  - set_active_window(id) on a full_screen() window deactivates every window on
 *    the stack, rglWindow_manager::clear_all(), then pushes and activates id only.
 *    With more than one window open that drops the lower ones (e.g. the battle under
 *    the pause menu); on a non-full-screen window (Yes_no, Selection, Group) it pushes
 *    a second copy. So the reload is done only with exactly one window open and that
 *    window in the list below; otherwise it waits.
 *  - Game_screen (global game_screen): window objects at +4 + id*4; window stack is a
 *    std::deque<int>: start {cur +0x8c, first +0x90, last +0x94, node +0x98},
 *    finish {cur +0x9c, first +0xa0, last +0xa4, node +0xa8}, 128 ints per node.
 */

#include "lang.h"

#include <stdint.h>
#include <string.h>

#include <psp2/io/fcntl.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>
#include <so_util/so_util.h>

#include "warband.h"

extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);

#define LANG_FILE DATA_PATH "language.txt"

volatile int port_lang_request;

/* 0 = en, 1 = tr. One int so a reader on another thread never sees half a code. */
static volatile int cur_tr;
static volatile int cur_loaded;
#define cur_lang (cur_tr ? "tr" : "en")
static volatile int pending;          /* engine language may differ from cur_lang */
static int engine_tid;                /* thread that runs CMyD3DApplication::FrameMove */
static int in_apply;
static int wait_logged;             /* "waits" already logged for this switch */

static int (*set_language_orig)(void *mgr, void *str, int save);
static int (*framemove_orig)(void *app);
static void (*reload_csv)(void);      /* application_load_language_csv_files */
static void *(*str_ctor)(void *s, const char *c);
static void *(*str_dtor)(void *s);
static void *(*str_assign)(void *s, const char *c);
static uint8_t *lang_mgr;
static uint8_t *game_screen;

#define N_SAFE 5
static uintptr_t safe_vptr[N_SAFE];   /* vtable + 8 of windows that may be rebuilt */
static const char *const safe_names[N_SAFE] = {
    "_ZTV14Initial_window",          /* main menu */
    "_ZTV14Options_window",
    "_ZTV15Controls_window",
    "_ZTV23Graphics_options_window",
    "_ZTV10Map_window",              /* world map */
};

static int is_code(const char *c) {
    return c && ((c[0] == 'e' && c[1] == 'n') || (c[0] == 't' && c[1] == 'r')) &&
           (c[2] == 0 || c[2] == '\n' || c[2] == '\r' || c[2] == ' ');
}

const char *port_lang(void) {
    if (!cur_loaded) {
        char b[8] = { 0 };
        SceUID fd = sceIoOpen(LANG_FILE, SCE_O_RDONLY, 0);
        if (fd >= 0) {
            sceIoRead(fd, b, sizeof(b) - 1);
            sceIoClose(fd);
        }
        cur_tr = is_code(b) && b[0] == 't';
        cur_loaded = 1;
    }
    return cur_lang;
}

void port_lang_set(const char *code) {
    if (!is_code(code)) {
        sceClibPrintf("[lang] set: ignored '%s'\n", code ? code : "(null)");
        return;
    }
    port_lang();
    const char *l = code[0] == 't' ? "tr" : "en";
    cur_tr = l[0] == 't';
    SceUID fd = sceIoOpen(LANG_FILE, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    int ok = 0;
    if (fd >= 0) {
        ok = sceIoWrite(fd, l, 2) == 2;
        sceIoClose(fd);
    }
    sceClibPrintf("[lang] chosen %s (language.txt %s)\n", l, ok ? "written" : "NOT written");
}

/* Engine's current language equals the chosen one? rglString text is c[start..len)
 * (start at +0; set_language itself measures len - start). */
static int engine_has_lang(const char *want) {
    const uint8_t *s = lang_mgr + 0x1f6bc;
    const char *c = *(const char *const *)(s + 4);
    int start = *(const int *)s;
    int len = *(const int *)(s + 12);
    return c && start >= 0 && len - start == 2 && c[start] == want[0] && c[start + 1] == want[1];
}

/* NULL if the window stack can be rebuilt now, else why not. */
static const char *unsafe_reason(void) {
    const uint8_t *gs = game_screen;
    uintptr_t scur = *(const uintptr_t *)(gs + 0x8c), slast = *(const uintptr_t *)(gs + 0x94);
    uintptr_t snode = *(const uintptr_t *)(gs + 0x98);
    uintptr_t fcur = *(const uintptr_t *)(gs + 0x9c), ffirst = *(const uintptr_t *)(gs + 0xa0);
    uintptr_t fnode = *(const uintptr_t *)(gs + 0xa8);
    if (!scur || !fcur)
        return "no window stack yet";
    long n = snode == fnode ? (long)(fcur - scur) / 4
                            : (long)(slast - scur) / 4 + (long)(fcur - ffirst) / 4 + ((long)(fnode - snode) / 4 - 1) * 128;
    if (n != 1)
        return n < 1 ? "no window open" : "more than one window open";
    int id = *(const int *)scur;
    if (id < 0 || id >= 32)   /* window pointers fill +4..+0x83; the deque starts at +0x84 */
        return "bad window id";
    const uint8_t *win = *(const uint8_t *const *)(gs + 4 + id * 4);
    if (!win)
        return "no window object";
    uintptr_t vp = *(const uintptr_t *)win;
    for (int i = 0; i < N_SAFE; i++)
        if (safe_vptr[i] && vp == safe_vptr[i])
            return NULL;
    return "window not on the safe list";
}

int port_lang_apply_now(void) {
    port_lang();
    if (!set_language_orig || !reload_csv || !str_ctor || !str_dtor || !lang_mgr || !game_screen)
        return -1;
    if (!engine_tid || sceKernelGetThreadId() != engine_tid || in_apply) {
        pending = 1;
        return 0;
    }
    const char *want = cur_lang;          /* read once: another thread may change it */
    if (engine_has_lang(want)) {
        pending = 0;
        return 1;
    }
    const char *why = unsafe_reason();
    if (why) {
        if (!wait_logged)
            sceClibPrintf("[lang] switch to %s waits: %s\n", want, why);
        wait_logged = 1;
        pending = 1;
        return 0;
    }
    in_apply = 1;
    uint32_t s[0x90 / 4];                 /* rglString, 144 bytes */
    str_ctor(s, want);
    set_language_orig(lang_mgr, s, 0);
    str_dtor(s);
    sceClibPrintf("[lang] engine -> %s, reloading text\n", want);
    reload_csv();
    in_apply = 0;
    pending = 0;
    return 1;
}

void port_lang_poll(void) {
    if (!engine_tid)
        engine_tid = sceKernelGetThreadId();
    int r = __sync_lock_test_and_set(&port_lang_request, 0);
    if (r) {
        const char *now = port_lang();
        const char *to = r == PORT_LANG_REQ_EN ? "en"
                       : r == PORT_LANG_REQ_TR ? "tr"
                       : (now[0] == 't' ? "en" : "tr");
        port_lang_set(to);
        pending = 1;
        wait_logged = 0;
    }
    if (pending && port_lang_apply_now() != 0)
        pending = 0;
}

static int set_language_hook(void *mgr, void *str, int save) {
    const char *l = port_lang();
    str_assign(str, l);
    sceClibPrintf("[lang] set_language -> %s (save %d)\n", l, save);
    return set_language_orig(mgr, str, save);
}

static int framemove_hook(void *app) {
    port_lang_poll();
    return framemove_orig(app);
}

void lang_patch(void) {
    port_lang();
    str_ctor = (void *)so_symbol(&so_mod, "_ZN9rglStringC1EPKc");
    str_dtor = (void *)so_symbol(&so_mod, "_ZN9rglStringD1Ev");
    str_assign = (void *)so_symbol(&so_mod, "_ZN9rglStringaSEPKc");
    reload_csv = (void *)so_symbol(&so_mod, "_Z35application_load_language_csv_filesv");
    lang_mgr = (uint8_t *)so_symbol(&so_mod, "language_manager");
    game_screen = (uint8_t *)so_symbol(&so_mod, "game_screen");
    for (int i = 0; i < N_SAFE; i++) {
        uintptr_t v = so_symbol(&so_mod, safe_names[i]);
        safe_vptr[i] = v ? v + 8 : 0;
    }

    /* push {r4-r9, fp, lr}; sub sp, sp, #0x128 */
    static const uint32_t sl_ex[2] = { 0xE92D4BF0, 0xE24DDF4A };
    uintptr_t sl = so_symbol(&so_mod, "_ZN16Language_Manager12set_languageE9rglStringb");
    if (sl && str_assign)
        set_language_orig = (void *)make_trampoline(sl, (uintptr_t)&set_language_hook, sl_ex);

    /* push {r4-r8, lr}; sub sp, sp, #0x138 */
    static const uint32_t fm_ex[2] = { 0xE92D41F0, 0xE24DDF4E };
    uintptr_t fm = so_symbol(&so_mod, "_ZN17CMyD3DApplication9FrameMoveEv");
    if (fm && set_language_orig)
        framemove_orig = (void *)make_trampoline(fm, (uintptr_t)&framemove_hook, fm_ex);

    sceClibPrintf("[lang] language %s, set_language hook %s, frame hook %s\n", cur_lang,
                  set_language_orig ? "on" : "OFF", framemove_orig ? "on" : "OFF");
}
