/*
 * ime.c -- SceImeDialog for the engine's text boxes (character name etc.)
 *
 * Engine side (libMBExpMobile.so 1.071):
 *  - rglText_box::focus_obtained calls show_soft_keyboard, focus_released and
 *    the text box destructors call hide_soft_keyboard (JNI, ids 108/109).
 *  - Typed text never goes through get_unicode_char (no caller). The key
 *    handler stores one character in app+8; Application::FrameMove copies it
 *    to the window manager and resets it to -1; if >= 1 the focused widget gets
 *    event 0x1000. rglText_box appends code points >= 32 (UTF-8, BMP, up to
 *    its max length), 8 deletes the last code point, 13/27 release the focus.
 *
 * Here: show() only asks for the dialog. The render thread opens it once a
 * text box really has the focus (show may be followed at once by hide when
 * focus moves between boxes), drives it from the swap, and on OK types the
 * difference to the old text into app+8, one character per engine frame
 * (backspaces, new characters, then Enter). Cancel only sends Escape, which
 * drops the focus so a new tap opens the dialog again. Any failure leaves
 * things as before (no keyboard).
 *
 * Threads: ime_show/ime_hide on the engine thread, ime_frame on the render
 * thread. All state is under `lock`; sceImeDialog* is only called from
 * ime_frame, with the lock held.
 */

#include "ime.h"

#include <stdint.h>
#include <string.h>

#include <psp2/apputil.h>
#include <psp2/common_dialog.h>
#include <psp2/ctrl.h>
#include <psp2/ime_dialog.h>
#include <psp2/io/fcntl.h>
#include "warband.h"
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/system_param.h>

#include <so_util/so_util.h>
#include <vitaGL.h>

extern so_module so_mod;
extern volatile int fndk_input_suspended; // FalsoNDK: drop pad/touch input
extern GLboolean vgl_has_cdlg_support;    // vitaGL: does swap update common dialogs

// Engine object layout (v1.071)
#define APP_CHAR     0x8    // Application: typed char, -1 = none
#define WM_FOCUS     0xC    // rglWindow_manager: focused widget
#define TB_TEXT_PTR  0x1FC  // rglText_box: rglString at 0x1F8 (+4 buffer, +12 length)
#define TB_TEXT_LEN  0x204
#define TB_MAX_CHARS 0x2E4  // max code points
#define TB_NUMERIC   0x2E8  // byte: digits only

#define CH_BACKSPACE 8
#define CH_ENTER     13
#define CH_ESCAPE    27   // like Enter for the box: releases the focus

#define IME_SEND_ENTER 1     // finish with Enter, like "Done" on Android
// Cancel releases the focus (Escape) so a later tap on the box opens the
// dialog again; a tap on an already focused box does not call show.
#define IME_CANCEL_SENDS_ESC 1
#define IME_TEXT_TYPE  SCE_IME_TYPE_BASIC_LATIN
#define TEXT_MAX       256   // dialog length cap, UTF-16 units (box default is 256)
#define TEXT_DEFAULT   32    // when the box has no sane limit
#define NUM_MAX        9     // digits for number boxes (engine uses atoi)
#define OLD_MAX        TEXT_MAX // code points read from the box
#define OPS_MAX        (OLD_MAX + TEXT_MAX + 1)

#define WANT_TIMEOUT_US (1000 * 1000)  // show without a focused text box
#define FEED_TIMEOUT_US (3000 * 1000)  // engine stopped taking characters

enum { IME_IDLE, IME_WANTED, IME_RUNNING, IME_FEEDING };

static SceKernelLwMutexWork lock;
static int lock_ok;
static volatile int state;
static int abort_req;   // 1: hide while running, 2: abort sent
static int show_again;  // show while feeding or aborting
static SceUInt64 t_mark;

static uintptr_t box;   // text box the dialog belongs to
static int old_cp[OLD_MAX], n_old;
static int ops[OPS_MAX], n_ops, i_op;

static SceWChar16 title_buf[8];
static SceWChar16 initial_buf[TEXT_MAX + 1];
static SceWChar16 input_buf[TEXT_MAX + 1];

static volatile int *app_char;
static uintptr_t wm, vt_box, vt_box_simple;

__attribute__((constructor))
static void ime_init(void) {
    lock_ok = sceKernelCreateLwMutex(&lock, "ime", 0, 0, NULL) >= 0;
}

static SceUInt64 now_us(void) {
    return sceKernelGetProcessTimeWide();
}

static int resolve(void) {
    static int done; // 1 ok, -1 failed
    if (done)
        return done > 0;
    uintptr_t app = so_symbol(&so_mod, "app");
    uintptr_t w = so_symbol(&so_mod, "rgl_window_manager");
    uintptr_t v1 = so_symbol(&so_mod, "_ZTV11rglText_box");
    uintptr_t v2 = so_symbol(&so_mod, "_ZTV18rglText_box_simple");
    if (!app || !w || !v1 || !v2) {
        sceClibPrintf("[ime] engine symbols missing, keyboard disabled\n");
        done = -1;
        return 0;
    }
    app_char = (volatile int *)(app + APP_CHAR);
    wm = w;
    vt_box = v1 + 8; // vtable pointer in objects skips offset-to-top and RTTI
    vt_box_simple = v2 + 8;
    done = 1;
    return 1;
}

static uintptr_t focused(void) {
    return *(volatile uintptr_t *)(wm + WM_FOCUS);
}

// Focused widget if it is a text box, else 0.
static uintptr_t focused_box(void) {
    uintptr_t b = focused();
    if (!b || (b & 3))
        return 0;
    uintptr_t vt = *(volatile uintptr_t *)b;
    return (vt == vt_box || vt == vt_box_simple) ? b : 0;
}

static int utf8_decode(const uint8_t *s, int len, int *out, int max) {
    int n = 0, i = 0;
    while (i < len && s[i] && n < max) {
        uint32_t c = s[i++];
        int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
        if (extra)
            c &= 0x3F >> extra;
        for (; extra > 0 && i < len && (s[i] & 0xC0) == 0x80; extra--, i++)
            c = (c << 6) | (s[i] & 0x3F);
        out[n++] = (int)c;
    }
    return n;
}

// Returns 0 if the text is longer than OLD_MAX code points.
static int read_old_text(uintptr_t b) {
    const uint8_t *p = *(const uint8_t *const *)(b + TB_TEXT_PTR);
    int len = *(const int *)(b + TB_TEXT_LEN);
    n_old = 0;
    if (!p || len <= 0)
        return 1;
    if (len > (OLD_MAX + 1) * 4)
        len = (OLD_MAX + 1) * 4;
    static int tmp[OLD_MAX + 1];
    int n = utf8_decode(p, len, tmp, OLD_MAX + 1);
    if (n > OLD_MAX)
        return 0;
    memcpy(old_cp, tmp, n * sizeof(int));
    n_old = n;
    return 1;
}

static void config_once(void) {
    static int done;
    if (done)
        return;
    done = 1;
    SceCommonDialogConfigParam c;
    sceCommonDialogConfigParamInit(&c);
    int v;
    if (sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_LANG, &v) >= 0)
        c.language = v;
    if (sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_ENTER_BUTTON, &v) >= 0)
        c.enterButtonAssign = v;
    sceCommonDialogSetConfigParam(&c);
}

static int dialog_init(int numeric, int maxc, int fancy) {
    SceImeDialogParam p;
    sceImeDialogParamInit(&p);
    p.supportedLanguages = 0; // system setting
    p.languagesForced = SCE_FALSE;
    p.type = numeric ? SCE_IME_TYPE_NUMBER : IME_TEXT_TYPE;
    p.option = 0;
    p.dialogMode = fancy ? SCE_IME_DIALOG_DIALOG_MODE_WITH_CANCEL : SCE_IME_DIALOG_DIALOG_MODE_DEFAULT;
    p.textBoxMode = fancy ? SCE_IME_DIALOG_TEXTBOX_MODE_WITH_CLEAR : SCE_IME_DIALOG_TEXTBOX_MODE_DEFAULT;
    // Fallback: plain modes and a non-empty title.
    static const char fallback_title[] = "Text";
    for (int i = 0; i < 5; i++)
        title_buf[i] = fancy ? 0 : (SceWChar16)fallback_title[i];
    p.title = title_buf;
    p.maxTextLength = maxc;
    p.initialText = initial_buf;
    p.inputTextBuffer = input_buf;
    return sceImeDialogInit(&p);
}

static void start_dialog(void) {
    uintptr_t b = focused_box();
    if (!b) {
        if (now_us() - t_mark > WANT_TIMEOUT_US)
            state = IME_IDLE;
        return;
    }
    state = IME_IDLE; // unless the dialog opens below
    if (!vgl_has_cdlg_support)
        return;

    int numeric = *(const uint8_t *)(b + TB_NUMERIC) != 0;
    int maxc = *(const int *)(b + TB_MAX_CHARS);
    if (maxc < 1)
        maxc = numeric ? NUM_MAX : TEXT_DEFAULT;
    if (maxc > TEXT_MAX)
        maxc = TEXT_MAX;
    if (numeric && maxc > NUM_MAX)
        maxc = NUM_MAX;

    // Initial text: the whole old text (UTF-16), else the OK diff would
    // delete what the dialog did not show. Too long: no dialog.
    int n = 0;
    int fits = read_old_text(b);
    for (int i = 0; fits && i < n_old; i++) {
        int c = old_cp[i];
        if (c >= 0x10000 && c <= 0x10FFFF && n + 2 <= TEXT_MAX) {
            initial_buf[n++] = (SceWChar16)(0xD800 + ((c - 0x10000) >> 10));
            initial_buf[n++] = (SceWChar16)(0xDC00 + ((c - 0x10000) & 0x3FF));
        } else if (c < 0x10000 && n + 1 <= TEXT_MAX) {
            initial_buf[n++] = (SceWChar16)c;
        } else {
            fits = 0;
        }
    }
    if (!fits) {
        sceClibPrintf("[ime] box text too long for the dialog, no keyboard\n");
        return;
    }
    initial_buf[n] = 0;
    if (maxc < n)
        maxc = n;
    memset(input_buf, 0, sizeof(input_buf));

    config_once();
    int r = dialog_init(numeric, maxc, 1);
    if (r < 0)
        r = dialog_init(numeric, maxc, 0);
    if (r < 0) {
        sceClibPrintf("[ime] sceImeDialogInit failed 0x%08X\n", r);
        return;
    }
    box = b;
    abort_req = 0;
    show_again = 0;
    fndk_input_suspended = 1;
    state = IME_RUNNING;
}

static void build_ops(void) {
    static int new_cp[TEXT_MAX];
    int n_new = 0;
    for (int i = 0; i < TEXT_MAX && input_buf[i]; i++) {
        int c = input_buf[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < TEXT_MAX
            && input_buf[i + 1] >= 0xDC00 && input_buf[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (input_buf[i + 1] - 0xDC00);
            i++;
        } else if (c < 32 || (c >= 0xD800 && c <= 0xDFFF)) {
            continue; // control chars, lone surrogates
        }
        new_cp[n_new++] = c;
    }
    int k = 0;
    while (k < n_old && k < n_new && old_cp[k] == new_cp[k])
        k++;
    n_ops = i_op = 0;
    for (int i = k; i < n_old; i++)
        ops[n_ops++] = CH_BACKSPACE;
    for (int i = k; i < n_new; i++) {
        int c = new_cp[i];
        // The engine appends BMP only and drops '<' '>'.
        if (c < 0x10000 && c != '<' && c != '>')
            ops[n_ops++] = c;
    }
#if IME_SEND_ENTER
    ops[n_ops++] = CH_ENTER;
#endif
}

/* Remote test input (device too). Vita3K's IME window takes no keys on the headless display, and
   on the device a remote test cannot type into the system dialog, so a line in
   ux0:data/warband/ime.txt is used as the typed text (then the file is removed). Compiled like the
   remote control in main.c (press.req, shot.req, quit.req), which has no build switch either: there
   is no TEST_HOOKS define in this port; a release build has to gate both. The file is looked for at
   most every IME_TEST_POLL_US and only while a dialog is open. */
#define IME_TEST_POLL_US   (500 * 1000)
#define IME_TEST_FINISH_US (3000 * 1000) /* after our Abort: wait this long for FINISHED, then Term */
static int ime_test_pending;             /* test text taken, Abort sent, waiting for the dialog to end */
static SceUInt64 ime_test_t;
/* The test text waits here, not in input_buf: input_buf is the running dialog's inputTextBuffer, which
   the system may write while it runs or when it finishes after our Abort. Copied in after Term. */
static SceWChar16 ime_test_buf[TEXT_MAX + 1];

static int ime_test_text(void) {
#ifdef WARBAND_RELEASE
    return 0; /* release: no remote test text */
#else
    SceUInt64 tn = now_us();
    if (tn - ime_test_t < IME_TEST_POLL_US)
        return 0;
    ime_test_t = tn;
    SceUID fd = sceIoOpen(DATA_PATH "ime.txt", SCE_O_RDONLY, 0);
    if (fd < 0)
        return 0;
    char t[TEXT_MAX];
    int n = sceIoRead(fd, t, sizeof(t) - 1);
    sceIoClose(fd);
    sceIoRemove(DATA_PATH "ime.txt");
    if (n < 0)
        n = 0;
    int k = 0;
    for (int i = 0; i < n && t[i] != '\n' && t[i] != '\r'; i++)
        ime_test_buf[k++] = (SceWChar16)(uint8_t)t[i];
    ime_test_buf[k] = 0;
    sceClibPrintf("[ime] test text (%d chars)\n", k);
    return 1;
#endif
}

// Returns 1 while the dialog still runs.
static int poll_dialog(void) {
    if (abort_req == 1) {
        sceImeDialogAbort();
        abort_req = 2;
    }
    SceCommonDialogStatus st = sceImeDialogGetStatus();
    int forced = 0;
    /* Test text: Abort, then Term only once the dialog reports FINISHED (on the device Term fails
       while it still runs and the next Init would find the dialog busy). ime_test_buf holds the text. */
    if (st == SCE_COMMON_DIALOG_STATUS_RUNNING && !abort_req && !ime_test_pending && ime_test_text()) {
        ime_test_pending = 1;
        t_mark = now_us();
        sceImeDialogAbort();
        return 1;
    }
    if (ime_test_pending) {
        if (st == SCE_COMMON_DIALOG_STATUS_RUNNING && now_us() - t_mark < IME_TEST_FINISH_US)
            return 1;
        ime_test_pending = 0;
        forced = !abort_req; /* the engine hid the box meanwhile: type nothing */
        if (st == SCE_COMMON_DIALOG_STATUS_RUNNING)
            sceClibPrintf("[ime] test text: dialog still running %u ms after abort, terminating\n",
                          IME_TEST_FINISH_US / 1000);
        else if (forced)
            sceClibPrintf("[ime] test text: dialog closed, typing it\n");
    } else if (st == SCE_COMMON_DIALOG_STATUS_RUNNING)
        return 1;

    int ok = forced;
    if (!forced && st == SCE_COMMON_DIALOG_STATUS_FINISHED) {
        SceImeDialogResult res;
        memset(&res, 0, sizeof(res));
        if (sceImeDialogGetResult(&res) >= 0)
            ok = res.result == SCE_COMMON_DIALOG_RESULT_OK
                 && res.button == SCE_IME_DIALOG_BUTTON_ENTER && !abort_req;
    }
    sceImeDialogTerm();
    sceCtrlSetSamplingModeExt(SCE_CTRL_MODE_ANALOG_WIDE); // analog sticks stop after IME otherwise
    fndk_input_suspended = 0; // FalsoNDK waits until buttons are released

    n_ops = i_op = 0;
    if (forced) /* the dialog is gone: nothing writes input_buf any more */
        memcpy(input_buf, ime_test_buf, sizeof(input_buf));
    if (ok) {
        build_ops();
    } else if (!abort_req && IME_CANCEL_SENDS_ESC) {
        ops[n_ops++] = CH_ESCAPE; // box still focused: let it go
    }
    if (n_ops) {
        state = IME_FEEDING;
        show_again = 0;
    } else {
        // Aborted by hide; a show after that hide opens a new dialog.
        state = show_again ? IME_WANTED : IME_IDLE;
        show_again = 0;
    }
    t_mark = now_us();
    return 0;
}

static void after_feed(void) {
    n_ops = i_op = 0;
    state = show_again ? IME_WANTED : IME_IDLE;
    show_again = 0;
    t_mark = now_us();
}

static void feed(void) {
    if (*app_char != -1) { // previous character not taken yet
        if (now_us() - t_mark > FEED_TIMEOUT_US) {
            sceClibPrintf("[ime] engine took no input, %d chars dropped\n", n_ops - i_op);
            after_feed();
        }
        return;
    }
    if (i_op >= n_ops || focused() != box) {
        after_feed();
        return;
    }
    *app_char = ops[i_op++];
    t_mark = now_us();
}

int ime_frame(void) {
    if (state == IME_IDLE || !lock_ok)
        return 0;
    int running = 0;
    sceKernelLockLwMutex(&lock, 1, NULL);
    if (!resolve()) {
        state = IME_IDLE;
    } else {
        switch (state) {
            case IME_WANTED: start_dialog(); running = state == IME_RUNNING; break;
            case IME_RUNNING: running = poll_dialog(); break;
            case IME_FEEDING: feed(); break;
        }
    }
    sceKernelUnlockLwMutex(&lock, 1);
    return running;
}

void ime_show(void) {
    if (!lock_ok)
        return;
    sceKernelLockLwMutex(&lock, 1, NULL);
    if (state == IME_IDLE) {
        state = IME_WANTED;
        t_mark = now_us();
    } else if (state == IME_FEEDING || (state == IME_RUNNING && abort_req)) {
        show_again = 1; // reopen once the current one is done
    }
    sceKernelUnlockLwMutex(&lock, 1);
}

void ime_hide(void) {
    if (!lock_ok)
        return;
    sceKernelLockLwMutex(&lock, 1, NULL);
    if (state == IME_WANTED) {
        state = IME_IDLE;
    } else if (state == IME_RUNNING) {
        if (!abort_req)
            abort_req = 1;
    } else if (state == IME_FEEDING) {
        n_ops = i_op = 0;
        state = IME_IDLE;
    }
    show_again = 0;
    sceKernelUnlockLwMutex(&lock, 1);
}
