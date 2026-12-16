/*
 * pthr_sem_time.h - absolute Unix deadline arithmetic for sem_timedwait.
 * Kept free of Vita headers for the host test extras/scripts/pthr_sem_time_test.sh.
 */
#ifndef WARBAND_PTHR_SEM_TIME_H
#define WARBAND_PTHR_SEM_TIME_H

#include <stdint.h>

/* Remaining microseconds until an absolute deadline (tv_sec, tv_nsec); <= 0 expired. */
static inline int64_t pthr_sem_remaining_us(int64_t tv_sec, int64_t tv_nsec, int64_t now_us) {
    int64_t deadline_us = tv_sec * 1000000LL + tv_nsec / 1000;
    return deadline_us - now_us;
}

#endif
