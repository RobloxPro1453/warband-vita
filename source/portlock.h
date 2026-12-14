/*
 * portlock.h - owner bookkeeping for the port's own locks (stall watchdog, stallwd.c).
 *
 * plk_lock/plk_unlock wrap sceKernelLock/UnlockLwMutex and record, for the stall report, which
 * thread holds the lock (thread UID, sceKernelGetThreadId: 31 ns on the device), how deep
 * (recursive locks), since which watchdog tick, and the last thread that asked for it.
 * No atomics and no time calls: only the owner writes owner/depth/since.
 */
#ifndef PORTLOCK_H
#define PORTLOCK_H
#include <stdint.h>
#include <psp2/kernel/threadmgr.h>

enum { PLK_LZ, PLK_LZIDX, PLK_SPILL, PLK_GL, PLK_PEND, PLK_PTHR, PLK_MALLOC, PLK_N };

typedef struct {
    const char *name;
    SceKernelLwMutexWork *work;   /* NULL for newlib's malloc lock */
    volatile SceUID owner;        /* holder, 0 = free */
    volatile uint32_t depth;
    volatile uint32_t since;      /* wd_tick when taken */
    volatile SceUID asked;        /* the last thread that called lock */
    volatile uint32_t asked_at;   /* wd_tick of that call */
} plk_t;

extern plk_t plk[PLK_N];
extern volatile uint32_t wd_tick; /* stallwd.c: +1 every 250 ms */

static inline SceUID plk_self(void) {
    return sceKernelGetThreadId();
}

static inline void plk_note_locked(int id, SceUID me) {
    plk_t *p = &plk[id];
    if (p->depth++ == 0) {
        p->since = wd_tick;
        p->owner = me;
    }
}

static inline void plk_note_unlock(int id) {
    plk_t *p = &plk[id];
    if (p->depth && --p->depth == 0)
        p->owner = 0;
}

static inline void plk_lock(SceKernelLwMutexWork *m, int id) {
    SceUID me = plk_self();
    plk[id].asked = me;
    plk[id].asked_at = wd_tick;
    sceKernelLockLwMutex(m, 1, NULL);
    plk_note_locked(id, me);
}

static inline int plk_trylock(SceKernelLwMutexWork *m, int id) {
    if (sceKernelTryLockLwMutex(m, 1) < 0)
        return 0;
    plk_note_locked(id, plk_self());
    return 1;
}

static inline void plk_unlock(SceKernelLwMutexWork *m, int id) {
    plk_note_unlock(id);
    sceKernelUnlockLwMutex(m, 1);
}

#endif
