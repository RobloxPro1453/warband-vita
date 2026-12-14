/*
 * packstream.c - a pack file read ahead in file order on a low-priority thread.
 *
 * Before this, boot state 4 (11.4 s) read texpack.bin with 604 sceIoPreads of ~45 KB on the GL thread, one
 * texture after another, at ~7 MB/s, while the GL thread's CPU work (in_memory, upload) waited for
 * each read; state 6 read vsnd.pak (357 preads, 588 ms) between the engine's sounds.txt parsing.
 * Both packs are laid out in the order the boot asks for them. Here a thread reads the pack in
 * order in large preads into a ring of heap chunks; the reader (texpack.c lff_hook, io.c
 * sndpak_open) copies its entry's bytes out of the ring instead of a pread, and waits if the
 * range is still being read.
 *
 * Ring: chunks [tail, head) hold the bytes [lo, hi) of the file, contiguous. The thread reads the
 * next chunk at hi only while hi + chunk - lo <= window. A reader asking for [a, b) first drops
 * every chunk that ends at or before a (readers move forward; the packs are in request order),
 * then:
 *  - a < lo: behind the stream (bytes already dropped): not served, the caller preads.
 *  - a > hi + PS_JUMP: the reader skipped ahead (entries never asked for): the stream restarts at
 *    a (a read in flight for the old position is thrown away when it ends).
 *  - otherwise wait (1 ms sleeps) until hi >= b; no progress for PS_STALL_US (or PS_WAIT_MAX_US in
 *    all) or a stopped/failed stream: not served.
 *  - a range larger than the window allows (len + 2 chunks + PS_JUMP > window): not served.
 * The copy runs under the stream's lock (an entry is <= ~1 MB), so ps_stop cannot free a chunk
 * being copied. The struct and its LwMutex live for the whole process (static), so a reader that
 * races ps_stop only sees "stopped".
 *
 * Locks: one LwMutex per stream, never held across card I/O, malloc or a sleep. The thread needs
 * nothing a reader holds (libc, malloc_warband, its own fd pread), so a reader waiting for it
 * cannot deadlock; the timeouts bound the wait anyway.
 * Memory: at most window bytes per stream (malloc_warband chunks); ps_stop frees all of it.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/io/fcntl.h>

#include "packstream.h"
#include "stallwd.h"

void *malloc_warband(size_t size);
void free_warband(void *p);

#define PS_SLOTS       64
#define PS_JUMP        (1024u * 1024)
#define PS_STALL_US    (2ull * 1000 * 1000)
#define PS_WAIT_MAX_US (10ull * 1000 * 1000)
#define PS_PRIO        165 /* below the engine threads (159), as the BRF read-ahead */

struct pstream {
    const char *name;
    int used, mtx_ok;
    SceUID fd, tid;
    uint32_t end, window, chunk;
    SceKernelLwMutexWork mtx;
    struct { uint32_t off, len; char *buf; } ring[PS_SLOTS];
    uint32_t head, tail;  /* ring indexes (mod PS_SLOTS) of [tail, head) */
    uint32_t hi;          /* next byte the thread reads; the ring ends here */
    uint32_t gen;         /* +1 at each restart: a read for an older position is thrown away */
    volatile int stop, done, failed;
    uint32_t held, peak;
    /* stats */
    uint32_t n_served, kb_served, n_waited, n_behind, n_jump, n_big, n_timeout, n_stopped;
    uint64_t us_wait, us_read;
    uint32_t n_reads, kb_read, kb_wasted, t_start, t_last;
};

static struct pstream ps_all[3]; /* 0 tex, 1 snd, 2 hg */

static inline uint32_t now_ms(void) { return (uint32_t)(sceKernelGetProcessTimeWide() / 1000); }
static inline void lk(pstream *s) { sceKernelLockLwMutex(&s->mtx, 1, NULL); }
static inline void ulk(pstream *s) { sceKernelUnlockLwMutex(&s->mtx, 1); }
static inline uint32_t ring_lo(pstream *s) { return s->tail != s->head ? s->ring[s->tail % PS_SLOTS].off : s->hi; }

static int ps_thread(SceSize args, void *argp) {
    pstream *s = *(pstream **)argp;
    (void)args;
    wd_register(s->name);
    for (;;) {
        lk(s);
        if (s->stop || s->hi >= s->end) {
            ulk(s);
            break;
        }
        uint32_t off = s->hi, gen = s->gen;
        uint32_t len = s->end - off < s->chunk ? s->end - off : s->chunk;
        if (s->head - s->tail >= PS_SLOTS || off + len - ring_lo(s) > s->window) {
            ulk(s);
            sceKernelDelayThread(2000);
            continue;
        }
        ulk(s);
        char *b = malloc_warband(len);
        int r = -1;
        SceInt64 t0 = sceKernelGetProcessTimeWide();
        if (b)
            r = sceIoPread(s->fd, b, len, off);
        uint32_t us = (uint32_t)(sceKernelGetProcessTimeWide() - t0);
        lk(s);
        s->n_reads++;
        s->us_read += us;
        if (r != (int)len) {
            s->failed = 1;
            ulk(s);
            if (b)
                free_warband(b);
            sceClibPrintf("[ps] %s: read at %u failed (0x%08X%s), stream ends\n", s->name, (unsigned)off, r,
                          b ? "" : ", no memory");
            break;
        }
        s->kb_read += len >> 10;
        if (s->stop || gen != s->gen || off != s->hi) { /* restarted elsewhere (or stopped) meanwhile */
            s->kb_wasted += len >> 10;
            ulk(s);
            free_warband(b);
            continue;
        }
        s->ring[s->head % PS_SLOTS].off = off;
        s->ring[s->head % PS_SLOTS].len = len;
        s->ring[s->head % PS_SLOTS].buf = b;
        s->head++;
        s->hi = off + len;
        s->held += len;
        if (s->held > s->peak)
            s->peak = s->held;
        s->t_last = now_ms();
        ulk(s);
    }
    s->done = 1;
    return 0;
}

pstream *ps_start(int id, const char *name, SceUID fd, uint32_t start, uint32_t end, uint32_t window, uint32_t chunk) {
    if (id < 0 || id > 2 || fd < 0 || start >= end || !chunk || window < 4 * chunk)
        return NULL;
    pstream *s = &ps_all[id];
    if (s->used)
        return NULL; /* once per process */
    s->used = 1;
    s->name = name;
    s->fd = fd;
    s->end = end;
    s->window = window;
    s->chunk = chunk;
    s->hi = start;
    s->t_start = now_ms();
    if (sceKernelCreateLwMutex(&s->mtx, name, 0, 0, NULL) < 0) {
        sceClibPrintf("[ps] %s: off (mutex)\n", name);
        return NULL;
    }
    s->mtx_ok = 1;
    s->tid = sceKernelCreateThread(name, ps_thread, PS_PRIO, 0x4000, 0, 0, NULL);
    if (s->tid < 0 || sceKernelStartThread(s->tid, sizeof(s), &s) < 0) {
        sceClibPrintf("[ps] %s: off (thread 0x%08X)\n", name, s->tid);
        if (s->tid >= 0)
            sceKernelDeleteThread(s->tid);
        s->tid = -1;
        s->stop = 1; /* readers see a stopped stream */
        return s;    /* the mutex exists: ps_read/ps_stop stay safe */
    }
    sceClibPrintf("[ps] %s: stream on at %u ms: bytes %u..%u (%u KB), chunk %u KB, window %u KB, prio %d\n", name,
                  s->t_start, (unsigned)start, (unsigned)end, (unsigned)((end - start) >> 10), chunk >> 10,
                  window >> 10, PS_PRIO);
    return s;
}

/* Drops the chunks that end at or before a (stream lock held); returns how many buffers went to fr. */
static int drop_below(pstream *s, uint32_t a, char **fr, int nfr) {
    int k = 0;
    while (s->tail != s->head && k < nfr) {
        uint32_t i = s->tail % PS_SLOTS;
        if (s->ring[i].off + s->ring[i].len > a)
            break;
        fr[k++] = s->ring[i].buf;
        s->held -= s->ring[i].len;
        s->ring[i].buf = NULL;
        s->tail++;
    }
    return k;
}

int ps_read(pstream *s, void *dst, uint32_t off, uint32_t len) {
    if (!s || !s->mtx_ok || !len)
        return 0;
    uint32_t a = off, b = off + len;
    char *fr[PS_SLOTS];
    int nfr = 0, ret = 0, waited = 0;
    SceInt64 w0 = 0;
    lk(s);
    if (s->stop) {
        s->n_stopped++;
        goto out;
    }
    nfr = drop_below(s, a, fr, PS_SLOTS);
    if (a < ring_lo(s)) {
        s->n_behind++;
        goto out;
    }
    if (b < a || len + 2 * s->chunk + PS_JUMP > s->window || b > s->end) {
        s->n_big++;
        goto out;
    }
    if (a > s->hi + PS_JUMP) { /* every chunk ends at or before hi < a: the ring is empty now */
        s->gen++;
        s->hi = a;
        s->n_jump++;
    }
    w0 = sceKernelGetProcessTimeWide();
    SceInt64 wp = w0;
    uint32_t seen = s->hi;
    while (s->hi < b) {
        if (s->stop || s->done) {
            if (s->stop)
                s->n_stopped++;
            else
                s->n_timeout++; /* thread ended (read failed) before reaching b */
            goto out;
        }
        SceInt64 t = sceKernelGetProcessTimeWide();
        if (s->hi != seen) {
            seen = s->hi;
            wp = t;
        }
        if ((uint64_t)(t - wp) > PS_STALL_US || (uint64_t)(t - w0) > PS_WAIT_MAX_US) {
            s->n_timeout++;
            goto out;
        }
        ulk(s);
        sceKernelDelayThread(1000);
        waited = 1;
        lk(s);
        if (nfr < PS_SLOTS) /* keep the window moving while we wait */
            nfr += drop_below(s, a, fr + nfr, PS_SLOTS - nfr);
    }
    if (s->stop || a < ring_lo(s)) { /* stopped, or another reader dropped our bytes meanwhile */
        s->n_behind++;
        goto out;
    }
    for (uint32_t k = s->tail; k != s->head; k++) {
        uint32_t i = k % PS_SLOTS;
        uint32_t co = s->ring[i].off, ce = co + s->ring[i].len;
        if (ce <= a)
            continue;
        if (co >= b)
            break;
        uint32_t f = a > co ? a : co, e = b < ce ? b : ce;
        memcpy((uint8_t *)dst + (f - a), s->ring[i].buf + (f - co), e - f);
    }
    ret = 1;
    s->n_served++;
    s->kb_served += len >> 10;
    if (waited) {
        s->n_waited++;
        s->us_wait += (uint64_t)(sceKernelGetProcessTimeWide() - w0);
    }
out:
    ulk(s);
    for (int k = 0; k < nfr; k++)
        free_warband(fr[k]);
    return ret;
}

void ps_stop(pstream *s, const char *why) {
    if (!s || !s->mtx_ok)
        return;
    lk(s);
    if (s->stop && s->tid < 0) { /* already stopped (or never ran) */
        ulk(s);
        return;
    }
    s->stop = 1;
    ulk(s);
    int stuck = 0;
    if (s->tid >= 0) {
        SceUInt to = 3 * 1000 * 1000;
        stuck = sceKernelWaitThreadEnd(s->tid, NULL, &to) < 0 || !s->done;
        if (!stuck)
            sceKernelDeleteThread(s->tid);
        s->tid = -1;
    }
    char *fr[PS_SLOTS];
    lk(s);
    uint32_t left = s->held, n = 0;
    while (s->tail != s->head && n < PS_SLOTS) {
        uint32_t i = s->tail % PS_SLOTS;
        fr[n++] = s->ring[i].buf;
        s->ring[i].buf = NULL;
        s->tail++;
    }
    s->held = 0;
    ulk(s);
    for (uint32_t k = 0; k < n; k++)
        free_warband(fr[k]);
    uint32_t rd_ms = (uint32_t)(s->us_read / 1000);
    sceClibPrintf("[ps] %s: stop (%s at %u ms): read %u KB in %u preads, %u ms card (%u KB/s), last chunk at %u ms%s; "
                  "served %u (%u KB), waited %u ms on %u; not served: behind %u, jump %u, too big %u, timeout %u, "
                  "stopped %u; thrown away %u KB, left at stop %u KB, peak %u KB%s\n",
                  s->name, why, now_ms(), s->kb_read, s->n_reads, rd_ms,
                  rd_ms ? (unsigned)((uint64_t)s->kb_read * 1000 / rd_ms) : 0, s->t_last,
                  s->failed ? " (read failed)" : (s->hi >= s->end ? " (end reached)" : ""), s->n_served, s->kb_served,
                  (unsigned)(s->us_wait / 1000), s->n_waited, s->n_behind, s->n_jump, s->n_big, s->n_timeout,
                  s->n_stopped, s->kb_wasted, left >> 10, s->peak >> 10,
                  stuck ? "; THREAD STILL IN A CARD READ" : "");
}
