/*
 * pthr_once.h - pthread_once state machine for the bionic pthread shim.
 *
 * once_control is 0 (untouched), 1 (initializer running) or 2 (finished).
 * Callers that lose the race wait until the initializer publishes 2 instead
 * of returning while the global state is still being built.
 * Kept free of Vita headers for the host test extras/scripts/pthread_once_test.sh.
 */
#ifndef WARBAND_PTHR_ONCE_H
#define WARBAND_PTHR_ONCE_H

/* Returns 1 if the caller must run the initializer, 0 if it already finished. */
static inline int pthr_once_claim(int *once_control, void (*idle)(void)) {
    for (;;) {
        int v = __atomic_load_n(once_control, __ATOMIC_ACQUIRE);
        if (v == 2)
            return 0;
        if (v == 0) {
            int expected = 0;
            if (__atomic_compare_exchange_n(once_control, &expected, 1, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                return 1;
            continue;
        }
        idle();
    }
}

/* Publish completion of the initializer. */
static inline void pthr_once_finish(int *once_control) {
    __atomic_store_n(once_control, 2, __ATOMIC_RELEASE);
}

#endif
