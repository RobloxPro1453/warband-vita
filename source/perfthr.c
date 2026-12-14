/*
 * perfthr.c - per-thread CPU and draw calls, one [thr] line every 10 s.
 *
 * The [perf] line shows frame times only. To see what grows with a crowd (game thread: AI,
 * collision, animation; GL thread: draw submission; FMOD mixer) pthread_create_soloader starts
 * every engine/FMOD thread through perfthr_entry, which records its UID and a tag (start offset
 * in so_mod "g......", in fmod_mod "f......", else "x......"). The GL owner (the thread that calls
 * eglSwapBuffers_mt) is "gl". CPU = runClocks delta / window, per thread; top 6 printed.
 * One sceClibPrintf per window (each log line costs ~11 ms on the card).
 */
#include <stdint.h>
#include <stdlib.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/clib.h>
#include <so_util/so_util.h>

extern so_module so_mod, fmod_mod;
unsigned gl_mt_take_draws(void); /* gl_mt.c */
void gl_mt_perf_line(unsigned frames, unsigned gl_cpu_us); /* gl_mt.c: [glt] line */
void perfgpu_line(unsigned frames); /* perfgpu.c: [gpu] line */
void perfgame_line(void);           /* perfgame.c: [gth] line */

#define PT_MAX 32
typedef struct {
    volatile SceUID uid;  /* 0 until the thread registered */
    uintptr_t tp;         /* TPIDRURO of the thread (gl_mt.c checks it is per thread) */
    char tag[12];
    SceUInt64 last;
    SceUInt32 preempt, moved; /* threadPreemptCount, changeCpuCount at the last window */
    int seen;
} pt_t;
static pt_t pt[PT_MAX];
static volatile int pt_n;

static void tag_for(char *out, uintptr_t fn) {
    if (fn >= so_mod.text_base && fn < so_mod.text_base + so_mod.text_size)
        sceClibSnprintf(out, 12, "g%x", (unsigned)(fn - so_mod.text_base));
    else if (fmod_mod.text_base && fn >= fmod_mod.text_base && fn < fmod_mod.text_base + fmod_mod.text_size)
        sceClibSnprintf(out, 12, "f%x", (unsigned)(fn - fmod_mod.text_base));
    else
        sceClibSnprintf(out, 12, "x%x", (unsigned)fn);
}

static void reg(SceUID uid, const char *tag) {
    int i = __sync_fetch_and_add(&pt_n, 1);
    if (i >= PT_MAX)
        return;
    uintptr_t tp;
    __asm__ volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(tp)); /* called on the thread itself */
    pt[i].tp = tp;
    for (int k = 0; k < 11 && tag[k]; k++)
        pt[i].tag[k] = tag[k];
    __sync_synchronize();
    pt[i].uid = uid;
}

typedef struct {
    void *(*start)(void *);
    void *param;
} pt_boot;

static void *perfthr_entry(void *p) {
    pt_boot b = *(pt_boot *)p;
    free(p);
    char tag[12];
    tag_for(tag, (uintptr_t)b.start);
    reg(sceKernelGetThreadId(), tag);
    return b.start(b.param);
}

/* stall watchdog: registered thread i (uid 0 / -1: not yet / exited). 0 past the end. */
int perfthr_get(int i, SceUID *uid, const char **tag) {
    int n = pt_n < PT_MAX ? pt_n : PT_MAX;
    if (i < 0 || i >= n)
        return 0;
    *uid = pt[i].uid;
    *tag = pt[i].tag;
    return 1;
}

/* gl_mt.c, before it identifies the GL owner by TPIDRURO: how many other registered (live)
 * threads have the same value. *others: how many other threads were compared. */
int perfthr_tp_clash(uintptr_t tp, SceUID self, int *others) {
    int n = pt_n < PT_MAX ? pt_n : PT_MAX, clash = 0, cmp = 0;
    for (int i = 0; i < n; i++) {
        if (pt[i].uid <= 0 || pt[i].uid == self)
            continue;
        cmp++;
        if (pt[i].tp == tp)
            clash++;
    }
    *others = cmp;
    return clash;
}

/* pthr.c: returns the start routine/argument to pass to pthread_create. */
void perfthr_wrap(void *(**start)(void *), void **param) {
    pt_boot *b = malloc(sizeof(*b));
    if (!b)
        return; /* unwrapped: the thread just is not listed */
    b->start = *start;
    b->param = *param;
    *start = perfthr_entry;
    *param = b;
}

/* GL owner thread, after every swap (eglSwapBuffers_mt). */
void perfthr_tick(void) {
    static SceInt64 t_start;
    static int gl_registered;
    static unsigned frames, dsum, dmax;
    if (!gl_registered) {
        gl_registered = 1;
        reg(sceKernelGetThreadId(), "gl");
    }
    unsigned d = gl_mt_take_draws();
#ifdef WARBAND_RELEASE
    (void)d; (void)t_start; (void)frames; (void)dsum; (void)dmax;
    return; /* release: thread registry only, no 10 s [thr]/[glt]/[gpu]/[gth] lines */
#else
    frames++;
    dsum += d;
    if (d > dmax)
        dmax = d;
    SceInt64 now = sceKernelGetProcessTimeWide();
    if (!t_start)
        t_start = now;
    if (now - t_start < 10000000)
        return;
    unsigned span = (unsigned)(now - t_start);
    int n = pt_n < PT_MAX ? pt_n : PT_MAX;
    int idx[PT_MAX];
    unsigned pct10[PT_MAX];
    /* CPU the thread last ran on, priority, migrations and preemptions in the window */
    int cpu[PT_MAX], prio[PT_MAX];
    unsigned moved[PT_MAX], pre[PT_MAX], mask[PT_MAX];
    int m = 0;
    unsigned gl_cpu_us = 0;
    for (int i = 0; i < n; i++) {
        if (pt[i].uid <= 0)
            continue;
        SceKernelThreadInfo info;
        info.size = sizeof(info);
        if (sceKernelGetThreadInfo(pt[i].uid, &info) < 0) {
            pt[i].uid = -1; /* exited */
            continue;
        }
        SceUInt64 run = info.runClocks, dr = pt[i].seen ? run - pt[i].last : 0;
        if (pt[i].seen && pt[i].tag[0] == 'g' && pt[i].tag[1] == 'l' && !pt[i].tag[2])
            gl_cpu_us = (unsigned)dr;
        cpu[m] = info.lastExecutedCpuId;
        prio[m] = info.currentPriority;
        mask[m] = (unsigned)info.currentCpuAffinityMask;
        moved[m] = pt[i].seen ? info.changeCpuCount - pt[i].moved : 0;
        pre[m] = pt[i].seen ? info.threadPreemptCount - pt[i].preempt : 0;
        pt[i].moved = info.changeCpuCount;
        pt[i].preempt = info.threadPreemptCount;
        pt[i].last = run;
        pt[i].seen = 1;
        idx[m] = i;
        pct10[m] = (unsigned)(dr * 1000 / span);
        m++;
    }
    /* top 6 by CPU (selection, m <= 32) */
    char line[512];
    int len = sceClibSnprintf(line, sizeof(line), "[thr] draws/frame avg %u max %u, cpu%%:", frames ? dsum / frames : 0, dmax);
    for (int k = 0; k < 6 && k < m; k++) {
        int b = k;
        for (int j = k + 1; j < m; j++)
            if (pct10[j] > pct10[b])
                b = j;
        int ti = idx[b];
        unsigned tp = pct10[b];
        int tc = cpu[b], tpr = prio[b];
        unsigned tm = moved[b], tpre = pre[b], tmask = mask[b];
        idx[b] = idx[k], pct10[b] = pct10[k], cpu[b] = cpu[k], prio[b] = prio[k];
        moved[b] = moved[k], pre[b] = pre[k], mask[b] = mask[k];
        idx[k] = ti, pct10[k] = tp, cpu[k] = tc, prio[k] = tpr, moved[k] = tm, pre[k] = tpre, mask[k] = tmask;
        /* tag=cpu% (c<last cpu> p<priority> mv<cpu changes> pre<preemptions> [a<affinity mask>]) */
        if (len < (int)sizeof(line) - 64)
            len += sceClibSnprintf(line + len, sizeof(line) - len, tmask ? " %s=%u.%u(c%d p%d mv%u pre%u a%x)" :
                                   " %s=%u.%u(c%d p%d mv%u pre%u)", pt[ti].tag, tp / 10, tp % 10, tc, tpr, tm, tpre,
                                   tmask);
    }
    sceClibPrintf("%s\n", line);
    gl_mt_perf_line(frames, gl_cpu_us);
    perfgpu_line(frames);
    perfgame_line();
    t_start = now;
    frames = dsum = dmax = 0;
#endif
}
