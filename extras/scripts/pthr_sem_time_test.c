/*
 * Host test of source/reimpl/pthr_sem_time.h: sem_timedwait deadlines are absolute
 * Unix times in microseconds; a future deadline must stay positive and a past one
 * must expire. Also checks the arithmetic does not wrap at 32 bits.
 */
#include <inttypes.h>
#include <stdio.h>

#include "reimpl/pthr_sem_time.h"

int main(void) {
    int fails = 0;
    int64_t now = 1797440000LL * 1000000LL + 123456LL;
    int64_t future = pthr_sem_remaining_us(1797440000LL, 123456000LL + 5000000LL, now);
    int64_t past = pthr_sem_remaining_us(1797440000LL, 123456000LL - 5000000LL, now);
    int64_t exact = pthr_sem_remaining_us(1797440000LL, 123456000LL, now);
    int64_t later = pthr_sem_remaining_us(1797440100LL, 0LL, now);

    if (future != 5000) {
        printf("FAIL future deadline: got %" PRId64 " us, want 5000\n", future);
        fails++;
    } else {
        printf("PASS future deadline is positive\n");
    }
    if (past != -5000) {
        printf("FAIL past deadline: got %" PRId64 " us, want -5000\n", past);
        fails++;
    } else {
        printf("PASS past deadline is expired\n");
    }
    if (exact != 0) {
        printf("FAIL exact deadline: got %" PRId64 " us, want 0\n", exact);
        fails++;
    } else {
        printf("PASS exact deadline is expired\n");
    }
    if (later != 100LL * 1000000LL - 123456LL) {
        printf("FAIL 100 s deadline: got %" PRId64 " us\n", later);
        fails++;
    } else {
        printf("PASS 100 s deadline does not wrap\n");
    }
    return fails ? 1 : 0;
}
