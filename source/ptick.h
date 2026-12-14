#ifndef WARBAND_PTICK_H
#define WARBAND_PTICK_H
/* ptick.c: exact Party::tick speedups on the world map (prefetch, set_factor and
 * get_quad_at_point in C, libm memo, fast l2f, label rebuild budget). */
#include <stdint.h>
void ptk_patch(int gtick_ok);      /* hitch_patch: install hooks and call-site patches (gtick_ok: Game::tick hooked) */
int ptk_party_hook_wanted(void);   /* Party::tick hook needed (prefetch, memo or label budget on) */
void ptk_gtick(uintptr_t game);    /* Game::tick start (outermost), game = this */
void ptk_enter(uintptr_t party);   /* before Party::tick */
void ptk_leave(void);              /* after Party::tick */
uintptr_t ptk_l2f_addr(void);      /* dynlib.c: the engine's __aeabi_l2f, 0 = keep libgcc's */
void ptick_gqidx_release(void);    /* memgov_setup_begin: frees the get_quad sub-cell index (map only) */
#endif
