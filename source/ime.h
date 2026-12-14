#ifndef WARBAND_IME_H
#define WARBAND_IME_H
// Soft keyboard for the engine's rglText_box: an SceImeDialog whose result is
// typed into the focused text box one character per frame, through the same
// slot the Android key handler writes (app+8). See source/ime.c.

// Engine thread (JNI show_soft_keyboard / hide_soft_keyboard).
void ime_show(void);
void ime_hide(void);

// Render thread, before every swap. Returns 1 while the dialog is open: the
// swap must then be vglSwapBuffers(GL_TRUE) so the dialog gets drawn/updated.
int ime_frame(void);

#endif
