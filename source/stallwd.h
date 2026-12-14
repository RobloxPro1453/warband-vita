/* stallwd.h - stall watchdog (stallwd.c) and the lock-free log ring (warband.c). */
#ifndef STALLWD_H
#define STALLWD_H
#include <stdint.h>
#include <psp2/types.h>

extern volatile uint32_t wd_tick;            /* +1 every 250 ms (watchdog thread) */
extern volatile uint32_t gl_swap_count;      /* gl_mt_gen.c: eglSwapBuffers_mt calls */
extern volatile uint32_t pg_game_frames;     /* perfgame.c: Render3DEnvironment calls */
extern volatile int gxm_inside;              /* perfgpu.c: GL thread inside a wrapped sceGxm call */
extern volatile const char *gxm_last;        /* perfgpu.c: that call's name */
extern volatile int port_in_setup;           /* warband.c: inside Mission::setup_battle_scene */
extern volatile int port_quit_requested;     /* gl_mt_gen.c */

void stallwd_start(void);                    /* main.c, first thing (release: empty) */
void wd_register(const char *tag);           /* on the thread itself: listed in stall reports */
void wd_note_audio_thread(void);             /* __wrap_sceAudioOutOutput */

/* card I/O in flight (sceIo* wrappers), for the stall report */
int iof_begin(const char *op, SceUID fd, uint32_t size, const char *path);
void iof_end(int slot);

/* warband.c log ring */
void log_flush(unsigned max_ms);
void log_flush_ex(unsigned max_ms, int self_drain);
uint32_t log_tail_snapshot(char *out, uint32_t cap);
void log_ring_state(uint32_t *pending, uint32_t *dropped);
extern volatile uint32_t log_wr_busy_since, log_wr_bytes, log_wr_max_ms;
#ifdef WARBAND_RELEASE
void log_release_init(void);                 /* main.c, first thing: log.txt off with ux0:data/warband/log_off */
#endif

#endif
