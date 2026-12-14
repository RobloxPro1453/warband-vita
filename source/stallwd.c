/*
 * stallwd.c - stall watchdog.
 *
 * Two earlier builds (menu, battle) froze without a crash: the game thread, the GL thread and the
 * remote-control thread all stopped, log.txt stopped growing. The port's lock graph has no cycle;
 * every hold-and-wait chain ends in a card I/O call, and both logs show 1.6-1.9 s per log line
 * right before the stop. This thread does no I/O and takes no lock. Every 250 ms it checks the
 * game-thread frame counter (Render3DEnvironment) and the GL swap counter. When one of them has
 * not moved for 8 s (30 s while loading: inside setup_battle_scene, or the engine opened a file
 * in the last 8 s or since the counter stopped), it builds one report in RAM:
 *   - every thread the port knows (perfthr.c registrations, wd_register, lock owners/askers,
 *     threads inside a card I/O call): sceKernelGetThreadInfo status, waitType, waitId,
 *     priority, CPU, and CPU time used in the next 0.5 s (spinning vs. blocked);
 *   - every port lock (portlock.h): owner, depth, for how long, last thread that asked, and the
 *     raw LwMutex work words (owner/count as the kernel keeps them);
 *   - every card I/O call in flight (the sceIo* wrappers below): thread, call, fd, size, path, age;
 *   - the GL thread's sceGxm state, the log ring state, the last log lines.
 * The stall_wr thread writes it to ur0:data/warband_stall.txt (internal memory: still works when
 * the SD card is stuck) and to ux0:data/warband/stall.txt (first report of a run truncates, later
 * ones append). One report per stall; re-armed once both counters move again.
 *
 * Remote quit in a stall: main.c's remote thread only sets port_quit_requested. If the GL thread
 * has not swapped for 3 s after that, this thread exits the process, but only while the GL thread
 * is not inside a sceGxm call (exiting during one crashed the game before).
 *
 * ux0:data/warband/stallcore: after the report (or 3 s, if writing it blocks), crash on purpose
 * so the system writes a core dump with every thread's registers (the PC is not readable from user
 * mode). Test builds only.
 */
#include <stdint.h>
#include <string.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/clib.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <reent.h>
#include "portlock.h"
#include "stallwd.h"
#include "hitch.h"
#include "reimpl/io.h"
#include "readahead.h"
#include <psp2/io/dirent.h>

#ifndef DATA_PATH
#define DATA_PATH "ux0:data/warband/"
#endif

plk_t plk[PLK_N] = {
    [PLK_LZ] = { .name = "lazymesh (lz_mutex)" },
    [PLK_LZIDX] = { .name = "lazymesh_idx" },
    [PLK_SPILL] = { .name = "warband_spill" },
    [PLK_GL] = { .name = "gl_mt (gl_mtx)" },
    [PLK_PEND] = { .name = "gl_pend" },
    [PLK_PTHR] = { .name = "pthr_table (every engine pthread_mutex call)" },
    [PLK_MALLOC] = { .name = "newlib malloc" },
};
volatile uint32_t wd_tick;
extern volatile int port_boot_done; /* bootload.c */
int perfthr_get(int i, SceUID *uid, const char **tag); /* perfthr.c */
int savefast_wait(const char *why, uint32_t max_ms); /* savefast.c */

#define TICKS_PER_S 4
#define T_STALL (8 * TICKS_PER_S)
#define T_LOAD  (30 * TICKS_PER_S)
#define T_QUIT  (3 * TICKS_PER_S)

#ifdef WARBAND_RELEASE
/* Release: no watchdog or report thread, no stall.txt, nothing written to ur0:,
 * no stallcore, no remote quit from here. The sceIo* wrappers below stay: they are the read-ahead's
 * foreground gate (WARBAND_IO_GATE). plk[] and wd_tick stay for portlock.h (owner bookkeeping). */
void stallwd_start(void) {}
void wd_register(const char *tag) { (void)tag; }
void wd_note_audio_thread(void) {}
int iof_begin(const char *op, SceUID fd, uint32_t size, const char *path) {
    (void)op; (void)fd; (void)size; (void)path;
    return -1;
}
void iof_end(int slot) { (void)slot; }
#else
/* ---- threads registered by name ----------------------------------------------------------- */
#define WX_N 64
static struct { volatile SceUID uid; const char *tag; } wx[WX_N];
static volatile int wx_n;

static void wd_register_uid(SceUID uid, const char *tag) {
    int i = __sync_fetch_and_add(&wx_n, 1);
    if (i >= WX_N)
        return;
    wx[i].tag = tag;
    __sync_synchronize();
    wx[i].uid = uid;
}

void wd_register(const char *tag) {
    wd_register_uid(sceKernelGetThreadId(), tag);
}

#ifdef WARBAND_FILE_LOG
/* Every thread created with sceKernelCreateThread by linked code (vitaGL's garbage collector,
 * OpenSL ES, newlib pthreads, the port's own): listed under its kernel name. */
SceUID __real_sceKernelCreateThread(const char *name, SceKernelThreadEntry entry, int initPriority, SceSize stackSize,
                                    SceUInt attr, int cpuAffinityMask, const SceKernelThreadOptParam *option);
SceUID __wrap_sceKernelCreateThread(const char *name, SceKernelThreadEntry entry, int initPriority, SceSize stackSize,
                                    SceUInt attr, int cpuAffinityMask, const SceKernelThreadOptParam *option) {
    static char names[WX_N][20];
    static volatile int names_n;
    SceUID r = __real_sceKernelCreateThread(name, entry, initPriority, stackSize, attr, cpuAffinityMask, option);
    if (r >= 0) {
        int i = __sync_fetch_and_add(&names_n, 1);
        if (i < WX_N) {
            sceClibSnprintf(names[i], sizeof(names[i]), "+%s", name ? name : "?");
            wd_register_uid(r, names[i]);
        }
    }
    return r;
}
#endif

void wd_note_audio_thread(void) {
    static volatile SceUID aud[4];
    SceUID me = sceKernelGetThreadId();
    for (int i = 0; i < 4; i++)
        if (aud[i] == me)
            return;
    for (int i = 0; i < 4; i++)
        if (!aud[i] && __sync_bool_compare_and_swap(&aud[i], 0, me)) {
            wd_register_uid(me, "audio_out");
            return;
        }
}

/* ---- card I/O in flight ------------------------------------------------------------------- */
#define IOF_N 32
typedef struct {
    volatile SceUID tid; /* 0: free */
    const char *op;
    SceUID fd;
    uint32_t size, t;
    char path[44];
} iof_t;
static iof_t iof[IOF_N];
static volatile uint32_t iof_full;

int iof_begin(const char *op, SceUID fd, uint32_t size, const char *path) {
    SceUID me = sceKernelGetThreadId();
    for (int i = 0; i < IOF_N; i++) {
        if (iof[i].tid || !__sync_bool_compare_and_swap(&iof[i].tid, 0, me))
            continue;
        iof_t *f = &iof[i];
        f->op = op;
        f->fd = fd;
        f->size = size;
        f->t = wd_tick;
        f->path[0] = 0;
        if (path) {
            size_t n = strlen(path), m = sizeof(f->path) - 1;
            const char *p = n > m ? path + n - m : path;
            size_t k = 0;
            for (; p[k] && k < m; k++)
                f->path[k] = p[k];
            f->path[k] = 0;
        }
        return i;
    }
    iof_full++;
    return -1;
}

void iof_end(int slot) {
    if (slot < 0)
        return;
    iof[slot].op = NULL;
    __sync_synchronize();
    iof[slot].tid = 0;
}
#endif /* !WARBAND_RELEASE */

#ifdef WARBAND_IO_GATE
/* linked with -Wl,--wrap for each (CMakeLists.txt); sceIoRead's wrapper is in io.c */
SceUID __real_sceIoOpen(const char *file, int flags, SceMode mode);
int __real_sceIoClose(SceUID fd);
SceSSize __real_sceIoWrite(SceUID fd, const void *buf, SceSize nbyte);
int __real_sceIoPread(SceUID fd, void *data, SceSize size, SceOff offset);
int __real_sceIoPwrite(SceUID fd, const void *data, SceSize size, SceOff offset);
int __real_sceIoGetstat(const char *file, SceIoStat *stat);
int __real_sceIoRemove(const char *file);
int __real_sceIoRename(const char *oldname, const char *newname);
int __real_sceIoSyncByFd(SceUID fd, int flag);
SceUID __real_sceIoDopen(const char *dirname);
int __real_sceIoDread(SceUID fd, SceIoDirent *dir);
int __real_sceIoGetstatByFd(SceUID fd, SceIoStat *stat);

/* Every card call below except sceIoClose also passes the read-ahead's foreground gate
 * (readahead.c ra_fg_begin/end; sceIoRead's is in io.c). */

SceUID __wrap_sceIoOpen(const char *file, int flags, SceMode mode) {
    int s = iof_begin("sceIoOpen", flags, 0, file);
    int g = ra_fg_begin();
    SceUID r = __real_sceIoOpen(file, flags, mode);
    ra_fg_end(g);
    iof_end(s);
    return r;
}
int __wrap_sceIoClose(SceUID fd) {
    int s = iof_begin("sceIoClose", fd, 0, NULL);
    int r = __real_sceIoClose(fd);
    iof_end(s);
    return r;
}
SceSSize __wrap_sceIoWrite(SceUID fd, const void *buf, SceSize nbyte) {
    int s = iof_begin("sceIoWrite", fd, nbyte, NULL);
    int g = ra_fg_begin();
    uint32_t t0 = sceKernelGetProcessTimeLow();
    SceSSize r = __real_sceIoWrite(fd, buf, nbyte);
    __sync_fetch_and_add(&hz_write_us, sceKernelGetProcessTimeLow() - t0);
    if (r > 0)
        __sync_fetch_and_add(&hz_write_b, (uint32_t)r);
    ra_fg_end(g);
    iof_end(s);
    return r;
}
/* [hitch] (hitch.h, defined in hitch.c): card preads and writes of every thread, bytes and time */
int __wrap_sceIoPread(SceUID fd, void *data, SceSize size, SceOff offset) {
    int s = iof_begin("sceIoPread", fd, size, NULL);
    int g = ra_fg_begin();
    uint32_t t0 = sceKernelGetProcessTimeLow();
    int r = __real_sceIoPread(fd, data, size, offset);
    __sync_fetch_and_add(&hz_pread_us, sceKernelGetProcessTimeLow() - t0);
    if (r > 0)
        __sync_fetch_and_add(&hz_pread_b, (uint32_t)r);
    ra_fg_end(g);
    iof_end(s);
    return r;
}
int __wrap_sceIoPwrite(SceUID fd, const void *data, SceSize size, SceOff offset) {
    int s = iof_begin("sceIoPwrite", fd, size, NULL);
    int g = ra_fg_begin();
    int r = __real_sceIoPwrite(fd, data, size, offset);
    ra_fg_end(g);
    iof_end(s);
    return r;
}
int __wrap_sceIoGetstat(const char *file, SceIoStat *stat) {
    int s = iof_begin("sceIoGetstat", 0, 0, file);
    int g = ra_fg_begin();
    int r = __real_sceIoGetstat(file, stat);
    ra_fg_end(g);
    iof_end(s);
    return r;
}
int __wrap_sceIoRemove(const char *file) {
    int s = iof_begin("sceIoRemove", 0, 0, file);
    int g = ra_fg_begin();
    int r = __real_sceIoRemove(file);
    ra_fg_end(g);
    iof_end(s);
    return r;
}
int __wrap_sceIoRename(const char *oldname, const char *newname) {
    int s = iof_begin("sceIoRename", 0, 0, newname);
    int g = ra_fg_begin();
    int r = __real_sceIoRename(oldname, newname);
    ra_fg_end(g);
    iof_end(s);
    return r;
}
int __wrap_sceIoSyncByFd(SceUID fd, int flag) {
    int s = iof_begin("sceIoSyncByFd", fd, 0, NULL);
    int g = ra_fg_begin();
    int r = __real_sceIoSyncByFd(fd, flag);
    ra_fg_end(g);
    iof_end(s);
    return r;
}

SceUID __wrap_sceIoDopen(const char *dirname) {
    int s = iof_begin("sceIoDopen", 0, 0, dirname);
    int g = ra_fg_begin();
    SceUID r = __real_sceIoDopen(dirname);
    ra_fg_end(g);
    iof_end(s);
    return r;
}
int __wrap_sceIoDread(SceUID fd, SceIoDirent *dir) {
    int s = iof_begin("sceIoDread", fd, 0, NULL);
    int g = ra_fg_begin();
    int r = __real_sceIoDread(fd, dir);
    ra_fg_end(g);
    iof_end(s);
    return r;
}
int __wrap_sceIoGetstatByFd(SceUID fd, SceIoStat *stat) {
    int s = iof_begin("sceIoGetstatByFd", fd, 0, NULL);
    int g = ra_fg_begin();
    int r = __real_sceIoGetstatByFd(fd, stat);
    ra_fg_end(g);
    iof_end(s);
    return r;
}
#endif /* WARBAND_IO_GATE */

#if defined(WARBAND_IO_GATE) && !defined(WARBAND_RELEASE)
/* newlib's malloc lock (recursive): owner for the report */
void __real___malloc_lock(struct _reent *r);
void __real___malloc_unlock(struct _reent *r);
void __wrap___malloc_lock(struct _reent *r) {
    SceUID me = sceKernelGetThreadId();
    plk[PLK_MALLOC].asked = me;
    plk[PLK_MALLOC].asked_at = wd_tick;
    __real___malloc_lock(r);
    plk_note_locked(PLK_MALLOC, me);
}
void __wrap___malloc_unlock(struct _reent *r) {
    plk_note_unlock(PLK_MALLOC);
    __real___malloc_unlock(r);
}
#endif

#ifndef WARBAND_RELEASE
/* ---- report ------------------------------------------------------------------------------- */
#define REP_MAX (40 * 1024)
#define TAIL_MAX (12 * 1024)
static char rep[REP_MAX];
static volatile uint32_t rep_len;
static volatile int rep_written;     /* stall_wr finished the last report */
static int rep_count;
static SceUID wr_sema = -1;
static volatile int core_on;
static char tail_buf[TAIL_MAX];

#define TH_MAX 64
typedef struct {
    SceUID uid;
    char tags[48];
    SceKernelThreadInfo a, b;
    int ok_a, ok_b;
} th_t;
static th_t th[TH_MAX];
static int th_n;

static void th_add(SceUID uid, const char *tag) {
    if (uid <= 0)
        return;
    for (int i = 0; i < th_n; i++)
        if (th[i].uid == uid) {
            size_t l = strlen(th[i].tags);
            if (tag && !strstr(th[i].tags, tag) && l + strlen(tag) + 2 < sizeof(th[i].tags))
                sceClibSnprintf(th[i].tags + l, sizeof(th[i].tags) - l, ",%s", tag);
            return;
        }
    if (th_n >= TH_MAX)
        return;
    th_t *t = &th[th_n++];
    memset(t, 0, sizeof(*t));
    t->uid = uid;
    sceClibSnprintf(t->tags, sizeof(t->tags), "%s", tag ? tag : "?");
}

static const char *th_tag(SceUID uid) {
    for (int i = 0; i < th_n; i++)
        if (th[i].uid == uid)
            return th[i].tags;
    return "?";
}

static const char *status_name(SceUInt32 s) {
    switch (s) {
    case 1: return "RUNNING";
    case 2: return "READY";
    case 4: return "STANDBY";
    case 8: return "WAITING";
    case 16: return "DORMANT";
    case 32: return "DELETED";
    case 64: return "DEAD";
    case 128: return "STAGNANT";
    case 256: return "SUSPENDED";
    default: return "?";
    }
}

/* keeps len < REP_MAX - 2 (room for the final two newlines) */
#define P(...) do { \
        if (len < REP_MAX - 2) len += sceClibSnprintf(rep + len, REP_MAX - 2 - len, __VA_ARGS__); \
        if (len > REP_MAX - 3) len = REP_MAX - 3; \
    } while (0)

static void build_report(uint32_t t, uint32_t age_g, uint32_t age_s, int loading, uint32_t age_open, int setup) {
    uint32_t len = 0;
    th_n = 0;
    for (int i = 0; i < WX_N && i < wx_n; i++)
        th_add(wx[i].uid, wx[i].tag);
    SceUID uid;
    const char *tag;
    for (int i = 0; perfthr_get(i, &uid, &tag); i++)
        th_add(uid, tag);
    for (int i = 0; i < PLK_N; i++) {
        th_add(plk[i].owner, "lock owner");
        th_add(plk[i].asked, "lock asker");
    }
    for (int i = 0; i < IOF_N; i++)
        th_add(iof[i].tid, "in card I/O");
    th_add(sceKernelGetThreadId(), "watchdog");

    for (int i = 0; i < th_n; i++) {
        th[i].a.size = sizeof(th[i].a);
        th[i].ok_a = sceKernelGetThreadInfo(th[i].uid, &th[i].a) >= 0;
    }
    sceKernelDelayThread(500 * 1000);
    for (int i = 0; i < th_n; i++) {
        th[i].b.size = sizeof(th[i].b);
        th[i].ok_b = sceKernelGetThreadInfo(th[i].uid, &th[i].b) >= 0;
    }

    uint32_t pend, drop;
    log_ring_state(&pend, &drop);
    uint32_t busy = log_wr_busy_since;
    P("===== stall report %d at %u.%02u s (wd tick %u) =====\n", rep_count,
      (unsigned)(sceKernelGetProcessTimeWide() / 1000000), (unsigned)(sceKernelGetProcessTimeWide() / 10000 % 100),
      (unsigned)t);
    P("game frames %u, no change for %u.%u s; GL swaps %u, no change for %u.%u s\n", (unsigned)pg_game_frames,
      age_g / TICKS_PER_S, age_g % TICKS_PER_S * 25 / 10, (unsigned)gl_swap_count, age_s / TICKS_PER_S,
      age_s % TICKS_PER_S * 25 / 10);
    P("loading %d (in setup_battle_scene %d, last engine file open %u s ago), quit requested %d\n", loading, setup,
      age_open / TICKS_PER_S, port_quit_requested);
    P("GL thread in sceGxm: %d (last call %s)\n", gxm_inside, gxm_last ? (const char *)gxm_last : "-");
    P("log ring: %u bytes not written, %u lines dropped; %u KB written, slowest write %u ms; ", (unsigned)pend,
      (unsigned)drop, (unsigned)(log_wr_bytes >> 10), (unsigned)log_wr_max_ms);
    if (busy)
        P("writer inside sceIoWrite for %u.%u s\n", (t + 1 - busy) / TICKS_PER_S, (t + 1 - busy) % TICKS_PER_S * 25 / 10);
    else
        P("writer not in sceIoWrite\n");

    P("\n-- threads: uid tags name | status waitType waitId | prio cpu | cpu time in the next 0.5 s --\n");
    for (int i = 0; i < th_n; i++) {
        th_t *x = &th[i];
        if (!x->ok_a) {
            P("0x%08X %s: no info (exited?)\n", x->uid, x->tags);
            continue;
        }
        SceKernelThreadInfo *a = &x->a, *b = &x->b;
        unsigned run_us = x->ok_b ? (unsigned)(b->runClocks - a->runClocks) : 0;
        P("0x%08X %-16s \"%s\" | %s(0x%X)%s%s waitType 0x%X waitId 0x%08X | p%d c%d | +%u us\n", x->uid, x->tags,
          a->name, status_name(a->status), (unsigned)a->status, x->ok_b && b->status != a->status ? " -> " : "",
          x->ok_b && b->status != a->status ? status_name(b->status) : "", (unsigned)a->waitType,
          (unsigned)a->waitId, (int)a->currentPriority, (int)a->lastExecutedCpuId, run_us);
    }

    P("\n-- port locks: owner depth held | last asked | LwMutex work words --\n");
    for (int i = 0; i < PLK_N; i++) {
        plk_t *k = &plk[i];
        SceUID o = k->owner, q = k->asked;
        uint32_t since = k->since, at = k->asked_at;
        P("%-28s ", k->name);
        if (o)
            P("owner 0x%08X (%s) depth %u for %u.%u s", o, th_tag(o), (unsigned)k->depth, (t - since) / TICKS_PER_S,
              (t - since) % TICKS_PER_S * 25 / 10);
        else
            P("free");
        if (q)
            P(" | asked by 0x%08X (%s) %u.%u s ago", q, th_tag(q), (t - at) / TICKS_PER_S,
              (t - at) % TICKS_PER_S * 25 / 10);
        if (k->work) {
            const uint32_t *w = (const uint32_t *)k->work;
            P(" | %08X %08X %08X %08X %08X %08X %08X %08X", w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
        }
        P("\n");
    }

    P("\n-- card I/O in flight (%u calls found no slot) --\n", (unsigned)iof_full);
    int any = 0;
    for (int i = 0; i < IOF_N; i++) {
        iof_t *f = &iof[i];
        SceUID tid = f->tid;
        const char *op = f->op;
        if (!tid || !op)
            continue;
        any = 1;
        P("0x%08X (%s) %s fd/flags 0x%X size %u for %u.%u s %s\n", tid, th_tag(tid), op, (unsigned)f->fd,
          (unsigned)f->size, (t - f->t) / TICKS_PER_S, (t - f->t) % TICKS_PER_S * 25 / 10, f->path);
    }
    if (!any)
        P("none\n");

    P("\n-- last log lines --\n");
    uint32_t n = log_tail_snapshot(tail_buf, sizeof(tail_buf));
    if (len + n + 2 > REP_MAX)
        n = REP_MAX - 2 - len; /* len <= REP_MAX - 3 */
    memcpy(rep + len, tail_buf, n);
    len += n;
    rep[len++] = '\n';
    rep[len++] = '\n';
    rep_len = len;
}

static void write_file(const char *path, int append) {
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | (append ? SCE_O_APPEND : SCE_O_TRUNC), 0666);
    if (fd < 0)
        return;
    sceIoWrite(fd, rep, rep_len);
    sceIoClose(fd);
}

static int stall_wr_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    wd_register("stall_wr");
    SceIoStat st;
    core_on = sceIoGetstat(DATA_PATH "stallcore", &st) >= 0;
    if (core_on)
        sceClibPrintf("[stall] stallcore: a stall report is followed by a deliberate crash (core dump)\n");
    for (int n = 0;; n++) {
        sceKernelWaitSema(wr_sema, 1, NULL);
        /* internal memory first: still works when the SD card is the stuck part */
        SceUID fd = sceIoOpen("ur0:data/warband_stall.txt", SCE_O_WRONLY | SCE_O_CREAT | (n ? SCE_O_APPEND : SCE_O_TRUNC), 0666);
        if (fd < 0)
            fd = sceIoOpen("ur0:temp/warband_stall.txt", SCE_O_WRONLY | SCE_O_CREAT | (n ? SCE_O_APPEND : SCE_O_TRUNC), 0666);
        if (fd >= 0) {
            sceIoWrite(fd, rep, rep_len);
            sceIoClose(fd);
        }
        write_file(DATA_PATH "stall.txt", n);
        rep_written = 1;
        sceClibPrintf("[stall] report %d written (%u bytes)\n", n, (unsigned)rep_len);
    }
    return 0;
}

static int wd_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    uint32_t g_last = pg_game_frames, s_last = gl_swap_count, o_last = io_stats.n_open;
    uint32_t g_at = 0, s_at = 0, o_at = 0, quit_at = 0, rep_at = 0;
    int g_seen = 0, s_seen = 0, reported = 0, quit_noted = 0, crashed = 0;
    for (;;) {
        sceKernelDelayThread(1000000 / TICKS_PER_S);
        uint32_t t = ++wd_tick;
        uint32_t g = pg_game_frames, s = gl_swap_count, o = io_stats.n_open;
        if (g != g_last) { g_last = g; g_at = t; g_seen = 1; }
        if (s != s_last) { s_last = s; s_at = t; s_seen = 1; }
        if (o != o_last) { o_last = o; o_at = t; }
        if (!port_boot_done) {
            g_at = s_at = t;
            continue;
        }
        /* a counter that never moved (hook missing) does not count */
        uint32_t age_g = g_seen ? t - g_at : 0, age_s = s_seen ? t - s_at : 0;
        int setup = port_in_setup > 0;
        /* loading: an engine file was opened in the last 8 s, or at any time since the stalled
         * counter last moved (a load that parses one file for over 8 s must not drop to the 8 s
         * limit with its age already past it) */
        uint32_t stop_at = age_g >= age_s ? g_at : s_at;
        int loading = setup || t - o_at < T_STALL || o_at > stop_at;
        uint32_t lim = loading ? T_LOAD : T_STALL;
        if (reported && age_g < TICKS_PER_S && age_s < TICKS_PER_S) {
            sceClibPrintf("[stall] frames moving again (%u s after the report)\n", (unsigned)((t - rep_at) / TICKS_PER_S));
            reported = 0;
        }
        if (!reported && (age_g >= lim || age_s >= lim)) {
            reported = 1;
            rep_at = t;
            rep_written = 0;
            build_report(t, age_g, age_s, loading, t - o_at, setup);
            rep_count++;
            sceClibPrintf("[stall] no game frame for %u s, no GL swap for %u s: report %d (stall.txt)\n",
                          (unsigned)(age_g / TICKS_PER_S), (unsigned)(age_s / TICKS_PER_S), rep_count - 1);
            if (wr_sema >= 0)
                sceKernelSignalSema(wr_sema, 1);
        }
        if (reported && core_on && !crashed && (rep_written || t - rep_at >= T_QUIT)) {
            crashed = 1;
            log_flush_ex(300, 0);
            *(volatile int *)0 = 0x5747A11; /* stallcore: core dump with every thread's registers */
        }
        if (port_quit_requested) {
            if (!quit_at)
                quit_at = t;
            if (t - quit_at >= T_QUIT && age_s >= T_QUIT) {
                if (!gxm_inside) {
                    sceClibPrintf("[stall] quit requested, no GL swap for %u s, GL thread not in sceGxm: exiting from the watchdog\n",
                                  (unsigned)(age_s / TICKS_PER_S));
                    savefast_wait("quit from the watchdog", 10000);
                    log_flush_ex(500, 0);
                    sceKernelExitProcess(0);
                } else if (!quit_noted) {
                    quit_noted = 1;
                    sceClibPrintf("[stall] quit requested but the GL thread is inside %s: not exiting\n",
                                  gxm_last ? (const char *)gxm_last : "sceGxm");
                }
            }
        }
    }
    return 0;
}

void stallwd_start(void) {
    wr_sema = sceKernelCreateSema("stall_wr", 0, 0, 1, NULL);
    /* highest user priority: it only reads counters and sleeps */
    SceUID w = sceKernelCreateThread("stall_wd", wd_thread, 64, 0x4000, 0, 0, NULL);
    if (w >= 0)
        sceKernelStartThread(w, 0, NULL);
    SceUID r = sceKernelCreateThread("stall_wr", stall_wr_thread, 160, 0x2000, 0, 0, NULL);
    if (r >= 0)
        sceKernelStartThread(r, 0, NULL);
    sceClibPrintf("[stall] watchdog %s: report after %u s without a game frame or GL swap (%u s while loading)\n",
                  w >= 0 && r >= 0 ? "on" : "FAILED", T_STALL / TICKS_PER_S, T_LOAD / TICKS_PER_S);
}
#endif /* !WARBAND_RELEASE */
