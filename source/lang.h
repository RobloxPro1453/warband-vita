#ifndef WARBAND_LANG_H
#define WARBAND_LANG_H
/*
 * lang.c - English/Turkish selection for the port.
 *
 * The choice lives in DATA_PATH "language.txt" ("en" or "tr", the engine's own
 * format: no newline; a trailing newline/space is accepted). Missing or unknown
 * -> "en". The set_language hook makes the engine start in that language.
 *
 * Switching while the game runs:
 *   any thread:    port_lang_request = PORT_LANG_REQ_TOGGLE;   (or _EN / _TR)
 *   engine thread: port_lang_poll() runs once per frame (CMyD3DApplication::FrameMove
 *                  hook, installed by lang_patch) and does the rest.
 * The file is written at once. The engine reloads its text only when that is safe
 * (one window open and it is the main menu, the options/controls screens or the
 * world map); otherwise the switch waits until such a window is reached. Until then
 * (or until restart) the old language stays on screen.
 */

enum {
    PORT_LANG_REQ_NONE = 0,
    PORT_LANG_REQ_TOGGLE = 1,
    PORT_LANG_REQ_EN = 2,
    PORT_LANG_REQ_TR = 3,
};

/* Set from the input/power thread; read and cleared by port_lang_poll. */
extern volatile int port_lang_request;

/* "en" or "tr": the chosen language (language.txt, cached). */
const char *port_lang(void);

/* Chooses "en" or "tr" (anything else is ignored) and writes language.txt.
 * Does not touch the engine; the new language is used from the next start or
 * after port_lang_apply_now. Any thread. */
void port_lang_set(const char *code);

/* Engine thread only. Puts port_lang() into the engine and reloads its text
 * (application_load_language_csv_files). If called from another thread, or the
 * current window is not safe to rebuild, it only marks the switch as pending and
 * port_lang_poll finishes it later. Returns 1 when applied (or nothing to do),
 * 0 when pending, -1 when the engine hooks are missing. */
int port_lang_apply_now(void);

/* Once per engine frame (called by the FrameMove hook). */
void port_lang_poll(void);

/* Called from so_patch: installs the set_language and FrameMove hooks. */
void lang_patch(void);

#endif
