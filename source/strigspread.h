#ifndef WARBAND_STRIGSPREAD_H
#define WARBAND_STRIGSPREAD_H
/* strigspread.c: due module simple triggers spread over frames. Off: ux0:data/warband/nostrigspread. */
#include <stdint.h>
/* for hitch.c (game thread) */
extern volatile uint32_t ss_defer_total; /* deferrals so far (monotonic; one trigger deferred in 3 frames = 3) */
extern volatile uint32_t ss_backlog;     /* due triggers waiting now */
extern volatile uint32_t ss_wait_max;    /* largest wait (frames) of a deferred trigger that ran; hitch_frame resets it */
/* return addresses the perfgame2.c hooks compare against (0 while spreading is off) */
extern uintptr_t ss_ret_gtick;  /* Game::tick's Simple_trigger_list::tick call (0x32ae0c) */
extern uintptr_t ss_ret_runaux; /* Simple_trigger_list::tick's run_aux call (0x1aac50) */
/* perfgame2.c h_P_STRIG: around every Simple_trigger_list::tick; enter returns 1 for the managed call */
int ss_tick_enter(uint8_t *list, int ev, uintptr_t ret);
void ss_tick_leave(int managed);
/* perfgame2.c h_P_RUNAUX, only when the return address is ss_ret_runaux: 0 = deferred, do not run */
int ss_run_ok(uint8_t *blk);
void ss_init(int hooks_ok); /* perfgame2_patch, after its hooks are in */
/* Slow trigger profile (off: nostrigprof). perfgame2.c h_P_RUNAUX, around every run_aux that
 * runs, while sp_on: enter returns 1 for a profiled module simple trigger run (ret = run_aux's return
 * address, sp_ret_runaux), 2 for a script run inside one, 0 otherwise; leave(token) when nonzero */
extern volatile int sp_on;
int sp_enter(uint8_t *blk, uintptr_t ret);
void sp_leave(int tok);
#endif
