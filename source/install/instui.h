#ifndef INSTUI_H
#define INSTUI_H
/* instui.c - the installer's screen: two 960x544 A8B8G8R8 framebuffers in CDRAM, drawn by the CPU
 * (no GXM; the installer runs before vitaGL starts), text from the bitmap font in instfont.h
 * (UTF-8, ASCII plus the Turkish letters). ui_fini frees the buffers before the game starts. */
#include <stdint.h>

#define UI_W 960
#define UI_H 544
#define UI_RGB(r, g, b) (0xFF000000u | ((uint32_t)(b) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(r))

enum { UI_BODY = 0, UI_TITLE = 1 };

int ui_init(void); /* 0 ok, <0 no framebuffer (the installer still runs, without a picture) */
void ui_fini(void);
/* main.c after gl_init: frees the buffers if ui_fini had to keep them (VITA3K_BUILD only). */
void ui_release_late(void);
void ui_clear(uint32_t c);
void ui_rect(int x, int y, int w, int h, uint32_t c);
int ui_text_w(int font, const char *s);
int ui_text(int x, int y, int font, uint32_t c, const char *s); /* y = top of the line; returns width */
/* Word-wrapped text inside width w; returns the height used. */
int ui_text_wrap(int x, int y, int w, int font, uint32_t c, const char *s);
int ui_line_h(int font);
void ui_present(void); /* shows the buffer drawn since the last present (at the next vblank) */
#endif
