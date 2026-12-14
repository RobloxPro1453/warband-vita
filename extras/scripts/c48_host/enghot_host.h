/* Enghot host test: what source/enghot.c needs from the Vita side (extras/scripts/c48_enghot_test.c
 * provides the functions). */
#ifndef C48_ENGHOT_HOST_H
#define C48_ENGHOT_HOST_H
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <pthread.h>
#include <time.h>

#define sceClibPrintf printf
int port_flag(const char *name);
int pg2_wk_split(int job, void (*fn)(void *ctx, int i), void *ctx, int n);
void *warband_alloc_soft(size_t size);
void free_warband(void *p);
static inline uint32_t host_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000000ull + ts.tv_nsec / 1000);
}
#define NOW() host_now_us()
#define eh_tid() ((uintptr_t)pthread_self())
#endif
