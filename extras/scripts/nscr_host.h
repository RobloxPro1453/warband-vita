/* host build of source/nativescr.c for extras/scripts/nativescr_test.c */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <math.h>
extern uint8_t *nh_arena;
extern uint32_t nh_now;
extern int nh_mismatches;
#define LOG(...) (nh_mismatches += !!strstr(#__VA_ARGS__, "MISMATCH"), printf(__VA_ARGS__))
#define SNPRINTF snprintf
#define NOW() (nh_now)
#define EP(v) (nh_arena + (uint32_t)(v))
#define SQRTF sqrtf
void nscr_host_setup(uint8_t *cur_game_var, uint8_t *basic, uint8_t *smgr, uint8_t *flags, uint8_t *seed, void *run_op,
                     void *run_aux, void *ensure, void *charp, void *sassign, int verify_on, const char *off_key);
