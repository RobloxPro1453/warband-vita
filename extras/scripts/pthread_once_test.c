/*
 * Host test of source/reimpl/pthr_once.h: pthread_once callers must all block until
 * the initializer has finished and the initializer must run exactly once.
 */
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <unistd.h>

#include "reimpl/pthr_once.h"

static int once_control;
static atomic_int init_calls;
static atomic_int init_done;
static atomic_int returned_before_done;
static pthread_barrier_t start_barrier;

static void idle(void) {
    usleep(1000);
}

static void init_routine(void) {
    atomic_fetch_add(&init_calls, 1);
    usleep(120 * 1000);
    atomic_store(&init_done, 1);
}

static void *worker(void *arg) {
    (void)arg;
    pthread_barrier_wait(&start_barrier);
    if (pthr_once_claim(&once_control, idle)) {
        init_routine();
        pthr_once_finish(&once_control);
    }
    if (!atomic_load(&init_done))
        atomic_fetch_add(&returned_before_done, 1);
    return NULL;
}

int main(void) {
    enum { N = 6 };
    pthread_t th[N];
    pthread_barrier_init(&start_barrier, NULL, N);
    once_control = 0;
    for (int i = 0; i < N; i++)
        pthread_create(&th[i], NULL, worker, NULL);
    for (int i = 0; i < N; i++)
        pthread_join(th[i], NULL);

    int fails = 0;
    if (atomic_load(&init_calls) != 1) {
        printf("FAIL init ran %d times\n", atomic_load(&init_calls));
        fails++;
    } else {
        printf("PASS init ran once\n");
    }
    if (atomic_load(&returned_before_done) != 0) {
        printf("FAIL %d callers returned before init finished\n", atomic_load(&returned_before_done));
        fails++;
    } else {
        printf("PASS callers waited for init\n");
    }

    /* A later call is a no-op. */
    if (pthr_once_claim(&once_control, idle)) {
        printf("FAIL completed once control ran init again\n");
        fails++;
    } else {
        printf("PASS completed once control is a no-op\n");
    }
    pthread_barrier_destroy(&start_barrier);
    return fails ? 1 : 0;
}
