#ifndef WARBAND_NATIVESCR_H
#define WARBAND_NATIVESCR_H
/* nativescr.c: hot module scripts run as C when call_script targets them. Off: ux0:data/warband/nonativescr */
#include <stdint.h>
/* return address of run_aux's only call_script call (0x1ae1bc); 0 while off */
extern uintptr_t nscr_ret_call;
/* return address of Game::troop_get_skill_level's run_aux call (0x70844: game_get_skill_modifier_for_troop,
 * params troop, skill; result in the trigger result): handled like nscr_ret_call */
extern uintptr_t nscr_ret_game;
/* perfgame2.c h_P_RUNAUX, for a run_aux called from call_script (return address nscr_ret_call or nscr_ret_game):
 * 0 = not native, run the bytecode as usual; 1 = ran as C, *res is run_aux's result;
 * 2 = verify mode: the C result is recorded and undone, run the bytecode, then nscr_post(its result) */
int nscr_pre(uint8_t *blk, int ctx, int depth, const int *np, const int64_t *params, int *res);
void nscr_post(int bc_res);
void nscr_init(int hooked); /* perfgame2_patch, after its run_aux hook */
/* 1 = the script of that key has the op hash its C version was written for, 0 = not, -1 = not checked yet */
int nscr_hash_ok(const char *key);
#endif
