/*
 * readahead.c - the module.ini BRFs are read ahead on a low-priority thread.
 *
 * Boot state 2 (device log) was 20.8 s: 14.3 s of card reads of 211 BRFs (140 MB) and about
 * 6 s of engine CPU (parse, LOD drop, lazymesh), one after the other, while the card was mostly
 * idle from 1.5 s to 5.5 s. Here a thread started right after the spill init reads the same files
 * in module.ini order into heap buffers, and the engine's rglString::read_file (0x20df40) takes the
 * buffer instead of reading the card.
 *
 * File list: module.ini (patch/Modules/Native, else main/Modules/Native) "load_resource" and
 * "load_resource_nofast" lines; rglResource_manager::process_stream (0x1f42e4) opens those as
 * <obb>main/CommonRes/<name>.brf (device log: "before ux0:data/warband/main/CommonRes/castle_b.brf").
 * load_mod_resource (module Resource folder) is not read ahead (Native has none).
 *
 * Reads: 512 KB per sceIoRead (another card request waits at most one chunk, ~45 ms); at most
 * RA_WINDOW bytes read and not yet taken (a file starts only if it fits, or nothing is held).
 * Buffers come from malloc_warband with the size rglString::read_file would allocate for an empty
 * string (size + 2 rounded up to 8), so the engine frees them like its own.
 *
 * Serving (read_file hook, engine thread): only a FILE the engine opened through fopen_soloader for
 * exactly the listed path (ra_note_open), at position 0, whose fstat size and mtime and the engine's
 * size argument all equal what the thread read. A file the thread is reading is waited for (1 ms
 * sleeps, the thread keeps the card) as long as its chunks keep coming: after 10 s without a
 * finished chunk (or 60 s in all) it is abandoned and the engine reads the card. A slow card
 * therefore costs no second read of a file that is still moving.
 * A file not yet started is left to the engine (the thread skips it). Anything else: the engine's
 * own read, unchanged. Zero-copy: the buffer becomes the string's buffer (+4 ptr, +8 capacity,
 * +12 length, NUL at [len]); the old one is freed as read_file would. If the string already had
 * room (read_file would not reallocate), the bytes are copied into it instead.
 *
 * Locks: one LwMutex for the table, never held across card I/O, malloc or a sleep. The engine
 * thread holds no port lock while it waits, and the thread needs nothing the engine holds
 * (libc and malloc_warband only), so the two cannot wait on each other.
 *
 * End: readahead_finish (end of do_load state 2, again at do_load done) stops the thread, frees
 * every buffer not taken and the table, and logs the "[ra]" summary. Nothing stays allocated.
 * Off switch: ux0:data/warband/noboot_readahead (no hook, no thread).
 *
 * Foreground gate: without it every other card request (listings, splash, the engine's small
 * reads before frame 1, the engine's fopen of each BRF) queued behind a 512 KB chunk. Now every
 * sceIo card call of any other thread (the stallwd.c / io.c sceIo wrappers: open, read, pread,
 * getstat, getstat by fd, dopen, dread, write, pwrite, remove, rename, sync; not lseek or close)
 * counts itself in ra_fg_n while it runs and stamps ra_fg_last when it ends (ra_fg_begin/end: two
 * atomics and a time read, no lock). Exempt: this thread and the log writer. Before each card
 * request this thread waits (1 ms sleeps) until no foreground call runs and none ended in the last
 * RA_QUIET_US, so a burst of small requests is not split. After RA_STARVE_US of continuous waiting
 * it reads one small chunk anyway. Chunk size: 128 KB while the card was busy in the last 50 ms,
 * 256 KB after 50 ms idle, 512 KB after 200 ms idle once the engine has asked for its first BRF
 * (before that 256 KB at most: frame 1 is near); 512 KB while the engine waits in read_file
 * for this thread or has already opened the file being read (its next card request is after the
 * parse); 128 KB for the file the engine opens next (its fopen comes during the read). A listed
 * BRF open by the engine waives the quiet time (its next step is read_file, served here).
 * Switches: noboot_ragate (no gate, 512 KB chunks), noboot_raearly (start after the listings
 * join instead of right after the spill init).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/io/fcntl.h>
#include <so_util/so_util.h>

#include "readahead.h"
#include "bootcuts.h"
#include "stallwd.h"
#include "obbio.h" /* module.ini and the BRFs may come from the OBB (virtual fds) */

extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);
void *malloc_warband(size_t size);
void free_warband(void *p);
extern volatile int port_boot_done; /* bootload.c: 1 here = no do_load hook, no end signal */

#define RA_INI_PATCH   DATA_PATH "patch/Modules/Native/module.ini"
#define RA_INI_MAIN    DATA_PATH "main/Modules/Native/module.ini"
#define RA_RES         DATA_PATH "main/CommonRes/"
#define RA_MAX_FILES   400
#define RA_MAX_NAME    96
#define RA_MAX_FILE    (64u * 1024 * 1024)
#define RA_CHUNK       (512u * 1024) /* largest chunk; the only one with noboot_ragate */
#define RA_CHUNK_MID   (256u * 1024)
#define RA_CHUNK_MIN   (128u * 1024)
#define RA_QUIET_US    3000u   /* a foreground call ended less than this ago: wait */
#define RA_IDLE_MID_US 50000u  /* card idle this long: 256 KB chunks */
#define RA_IDLE_MAX_US 200000u /* ...this long: 512 KB */
#define RA_STARVE_US   200000  /* waited this long without a gap: read one 128 KB chunk anyway */
#define RA_POLL_US     1000
#define RA_WINDOW      (48u * 1024 * 1024)
#define RA_PRIO        165 /* below the engine threads (159) and the remote thread (160) */
#define RA_STALL_US    (10ull * 1000 * 1000) /* engine gives up after this long without a finished chunk */
#define RA_WAIT_MAX_US (60ull * 1000 * 1000) /* ...or after this long in all */
#define RA_DROP_GAP    8   /* the engine went past at most this many unrequested files: drop them */
#define RA_SLOTS       8

#define F_READ_FILE    0x20df40 /* rglString::read_file(FILE *, unsigned) */

enum { E_PENDING, E_READING, E_READY, E_TAKEN, E_SKIPPED, E_FAILED };

typedef struct {
    const char *path;
    volatile int state;
    volatile int abandon; /* engine gave up waiting: the thread frees the buffer when its read ends */
    volatile uint32_t done; /* bytes read so far (progress for the engine's wait) */
    uint32_t size, cap, read_us;
    time_t mtime;
    char *buf;
} ra_ent;

static ra_ent *ents;
static char *pool;
static int n_ents, n_mod;
static const char *ini_used = "none";
static volatile int ra_live;   /* table valid, hook serves (ra_mtx) */
static volatile int ra_stop;   /* thread: stop after the current chunk */
static volatile int ra_thread_done;
static int ra_hooked, ra_started, ra_finished;
static SceUID ra_tid = -1;
static SceKernelLwMutexWork ra_mtx;
static uint32_t outstanding, peak;
static int cursor, last_idx = -1;
static struct { FILE *f; int idx; } slot[RA_SLOTS];

/* stats (ra_mtx, or the thread's own) */
static uint32_t s_served, s_served_kb, s_zero, s_copy, s_wait_n;
static uint64_t s_wait_us, s_saved_read_us;
static uint32_t s_miss_pending, s_miss_mismatch, s_miss_timeout, s_miss_state, s_unlisted, s_dirdiff;
static uint32_t s_dropped, s_dropped_kb, s_left, s_left_kb, s_failed;
static uint32_t s_rd_files, s_rd_kb, s_rd_us;
static uint32_t t_start_ms, t_list_ms, t_done_ms;

/* ---- foreground gate (see the top) ---------------------------------------------------- */
static int ra_gate_cfg = 1;              /* 0: noboot_ragate */
static int ra_early;                     /* started right after the spill init */
static volatile int ra_gate_on;          /* the thread runs: foreground calls are counted */
static volatile int ra_fg_n;             /* foreground card calls in progress */
static volatile uint32_t ra_fg_last;     /* process time (us, low 32 bits) the last one ended */
static volatile uint32_t ra_fg_waived;   /* == ra_fg_last: that call needs no quiet time */
static volatile int ra_in_io;            /* this thread is in a card call */
static volatile int ra_eng_wait;         /* engine threads inside ra_serve (count) */
static volatile int ra_eng_blocked;      /* engine threads sleeping in ra_serve for the file this thread reads */
static volatile int ra_eng_open = -1;    /* entry the engine opened last */
static volatile int ra_last_req = -1;    /* entry the engine asked for last (copy of last_idx) */
static volatile SceUID ra_gate_tid = -1; /* this thread */
static volatile SceUID ra_log_tid = -1;  /* the log writer (warband.c) */
static volatile uint32_t s_fg_ops, s_fg_overlap;
static uint32_t s_gate_waits, s_gate_sleeps, s_forced, s_n_min, s_n_mid, s_n_max, s_chunk_max_us;
static uint64_t s_gate_us;

int ra_fg_begin(void) {
    if (!ra_gate_on)
        return 0;
    SceUID me = sceKernelGetThreadId();
    if (me == ra_gate_tid || me == ra_log_tid)
        return 0;
    __sync_fetch_and_add(&ra_fg_n, 1);
    __sync_fetch_and_add(&s_fg_ops, 1);
    if (ra_in_io) {
        __sync_fetch_and_add(&s_fg_overlap, 1);
        return 2;
    }
    return 1;
}

void ra_fg_end(int tok) {
    if (!tok)
        return;
    ra_fg_last = (uint32_t)sceKernelGetProcessTimeWide();
    __sync_synchronize();
    __sync_fetch_and_sub(&ra_fg_n, 1);
}

void ra_fg_exempt_self(void) {
    ra_log_tid = sceKernelGetThreadId();
}

/* This thread, before a card call: waits for a gap in the foreground I/O and returns the chunk
 * size for entry i (0 before an open). */
static uint32_t ra_gate(int i, int for_open) {
    if (!ra_gate_cfg)
        return RA_CHUNK;
    SceInt64 w0 = 0, t;
    int forced = 0;
    uint32_t idle;
    for (;;) {
        uint32_t last = ra_fg_last; /* before the clock: idle never comes out negative */
        t = sceKernelGetProcessTimeWide();
        idle = (uint32_t)t - last;
        /* review fix: the engine sleeping in ra_serve for this file is the critical path; other
         * threads' card calls (music, lazymesh, remote) wait one chunk, as without the gate, instead of the
         * engine waiting 200 ms per 128 KB chunk while they run */
        if (ra_eng_blocked)
            break;
        if (!ra_fg_n && (ra_eng_wait || last == ra_fg_waived || idle >= RA_QUIET_US))
            break;
        if (ra_stop)
            break;
        if (!w0)
            w0 = t;
        else if (t - w0 >= RA_STARVE_US) {
            forced = 1;
            break;
        }
        sceKernelDelayThread(RA_POLL_US);
        s_gate_sleeps++;
    }
    if (w0) {
        s_gate_waits++;
        s_gate_us += (uint64_t)(t - w0);
    }
    if (for_open)
        return 0;
    uint32_t c;
    if (forced) {
        s_forced++;
        c = RA_CHUNK_MIN;
    } else if (ra_eng_blocked || ra_eng_wait || ra_eng_open == i)
        c = RA_CHUNK; /* the engine waits for us, or has this file open: nothing of it comes before the parse */
    else if (ra_last_req >= 0 && i == ra_last_req + 1)
        c = RA_CHUNK_MIN; /* the engine opens this one next */
    else if (ra_fg_n)
        c = RA_CHUNK_MIN; /* a call started between the check and here */
    else if (idle >= RA_IDLE_MAX_US && ra_last_req >= 0)
        c = RA_CHUNK; /* only once the engine is in state 2: before that a new burst waits at most 256 KB */
    else
        c = idle >= RA_IDLE_MID_US ? RA_CHUNK_MID : RA_CHUNK_MIN;
    if (c == RA_CHUNK)
        s_n_max++;
    else if (c == RA_CHUNK_MID)
        s_n_mid++;
    else
        s_n_min++;
    return c;
}

static void (*rf_orig)(uint8_t *s, FILE *f, unsigned size);

static inline uint32_t now_ms(void) { return (uint32_t)(sceKernelGetProcessTimeWide() / 1000); }
static inline void lk(void) { sceKernelLockLwMutex(&ra_mtx, 1, NULL); }
static inline void ulk(void) { sceKernelUnlockLwMutex(&ra_mtx, 1); }

/* ---- module.ini ------------------------------------------------------------------------ */

static char *load_text(const char *path, uint32_t *len) {
    /* through obbio.c (card file, or the OBB copy with the same precedence as the engine's fopen) */
    int fd = vio_open(path, O_RDONLY, 0);
    if (fd < 0)
        return NULL;
    off_t end = vio_lseek(fd, 0, SEEK_END);
    char *t = NULL;
    if (end > 0 && end < 1024 * 1024 && vio_lseek(fd, 0, SEEK_SET) == 0 && (t = malloc((size_t)end + 1))) {
        if (vio_read(fd, t, (size_t)end) != (ssize_t)end) {
            free(t);
            t = NULL;
        } else {
            t[end] = 0;
            *len = (uint32_t)end;
        }
    }
    vio_close(fd);
    return t;
}

static int is_sp(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

/* One pass: count (names == NULL) or fill. "key = value", '#' lines are comments. */
static int ini_scan(char *text, const char **names, int max) {
    int n = 0;
    n_mod = 0;
    for (char *l = text; l && *l;) {
        char *nl = strchr(l, '\n');
        char *e = nl ? nl : l + strlen(l);
        char *b = l;
        while (b < e && is_sp(*b))
            b++;
        char *eq = b < e && *b != '#' ? memchr(b, '=', (size_t)(e - b)) : NULL;
        if (eq) {
            char *ke = eq;
            while (ke > b && is_sp(ke[-1]))
                ke--;
            char *v = eq + 1, *ve = e;
            while (v < ve && is_sp(*v))
                v++;
            while (ve > v && is_sp(ve[-1]))
                ve--;
            size_t kl = (size_t)(ke - b), vl = (size_t)(ve - v);
            int res = (kl == 13 && !strncmp(b, "load_resource", 13)) || (kl == 20 && !strncmp(b, "load_resource_nofast", 20));
            if (kl == 17 && !strncmp(b, "load_mod_resource", 17))
                n_mod++;
            if (res && vl && vl < RA_MAX_NAME && !memchr(v, '/', vl) && !memchr(v, '\\', vl) && n < max) {
                if (names) {
                    *ve = 0; /* the text buffer is ours */
                    int dup = 0;
                    for (int i = 0; i < n && !dup; i++)
                        dup = !strcmp(names[i], v);
                    if (!dup)
                        names[n++] = v;
                } else
                    n++;
            }
        }
        l = nl ? nl + 1 : NULL;
    }
    return n;
}

/* Builds the table. 1 if there is something to read. */
static int ra_list(void) {
    uint32_t len = 0;
    char *text = load_text(RA_INI_PATCH, &len);
    ini_used = "patch";
    if (!text) {
        text = load_text(RA_INI_MAIN, &len);
        ini_used = "main";
    }
    if (!text) {
        ini_used = "none";
        return 0;
    }
    const char **names = malloc(RA_MAX_FILES * sizeof(*names));
    int n = names ? ini_scan(text, names, RA_MAX_FILES) : 0;
    size_t pl = 0;
    for (int i = 0; i < n; i++)
        pl += sizeof(RA_RES) + strlen(names[i]) + 4;
    ra_ent *t = n ? calloc((size_t)n, sizeof(*t)) : NULL;
    char *p = t ? malloc(pl) : NULL;
    if (!p) {
        free(t);
        free(names);
        free(text);
        return 0;
    }
    char *o = p;
    for (int i = 0; i < n; i++) {
        int k = sceClibSnprintf(o, pl - (size_t)(o - p), "%s%s.brf", RA_RES, names[i]);
        t[i].path = o;
        t[i].state = E_PENDING;
        o += k + 1;
    }
    free(names);
    free(text);
    lk();
    ents = t;
    pool = p;
    n_ents = n;
    __sync_synchronize();
    ra_live = 1;
    ulk();
    return 1;
}

/* ---- thread ----------------------------------------------------------------------------- */

static void read_one(int i) {
    ra_ent *e = &ents[i];
    if (e->state != E_PENDING || ra_stop)
        return;
    ra_gate(i, 1);
    ra_in_io = 1;
    int fd = vio_open(e->path, O_RDONLY, 0); /* same file the engine's fopen will get (card or OBB) */
    struct stat st;
    int bad = fd < 0 || vio_fstat(fd, &st) < 0 || st.st_size <= 0 || (uint64_t)st.st_size > RA_MAX_FILE;
    ra_in_io = 0;
    if (bad) {
        if (fd >= 0)
            vio_close(fd);
        lk();
        if (e->state == E_PENDING) {
            e->state = E_FAILED;
            s_failed++;
        }
        ulk();
        return;
    }
    uint32_t size = (uint32_t)st.st_size;
    lk();
    for (;;) {
        if (e->state != E_PENDING || ra_stop) {
            ulk();
            vio_close(fd);
            return;
        }
        if (!outstanding || outstanding + size <= RA_WINDOW)
            break;
        ulk();
        sceKernelDelayThread(2000);
        lk();
    }
    e->state = E_READING;
    e->size = size;
    e->mtime = st.st_mtime;
    outstanding += size;
    if (outstanding > peak)
        peak = outstanding;
    ulk();

    uint32_t cap = (size + 2 + 7) & ~7u;
    char *buf = malloc_warband(cap);
    int ok = buf != NULL;
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    uint64_t g0 = s_gate_us;
    for (uint32_t off = 0; ok && off < size;) {
        uint32_t c = ra_gate(i, 0);
        if (e->abandon || ra_stop) {
            ok = 0;
            break;
        }
        uint32_t n = size - off < c ? size - off : c;
        SceInt64 c0 = sceKernelGetProcessTimeWide();
        ra_in_io = 1;
        ok = vio_read(fd, buf + off, n) == (ssize_t)n;
        ra_in_io = 0;
        uint32_t cus = (uint32_t)(sceKernelGetProcessTimeWide() - c0);
        if (cus > s_chunk_max_us)
            s_chunk_max_us = cus;
        off += n;
        e->done = off;
    }
    /* card time only: the gate's waits are not read time (they count in s_gate_us) */
    uint32_t us = (uint32_t)(sceKernelGetProcessTimeWide() - t0 - (SceInt64)(s_gate_us - g0));
    vio_close(fd);

    lk();
    if (ok && !e->abandon && !ra_stop) {
        e->buf = buf;
        e->cap = cap;
        e->read_us = us;
        e->state = E_READY;
        s_rd_files++;
        s_rd_kb += size >> 10;
        s_rd_us += us;
        buf = NULL;
    } else {
        outstanding -= size;
        if (e->abandon || ra_stop)
            e->state = E_SKIPPED;
        else {
            e->state = E_FAILED;
            s_failed++;
        }
    }
    ulk();
    if (buf)
        free_warband(buf);
}

static int ra_thread(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    wd_register("readahead");
    t_start_ms = now_ms();
    if (!ra_list()) {
        sceClibPrintf("[ra] read-ahead: no file list (module.ini %s), off\n", ini_used);
        ra_gate_on = 0;
        ra_thread_done = 1;
        return 0;
    }
    t_list_ms = now_ms();
    sceClibPrintf("[ra] read-ahead on at %u ms: %d files from %s module.ini (%d load_mod_resource not read ahead), "
                  "chunk %u KB, window %u MB, prio %d; start %s; gate %s\n",
                  t_list_ms, n_ents, ini_used, n_mod, RA_CHUNK >> 10, RA_WINDOW >> 20, RA_PRIO,
                  ra_early ? "early (after spill init)" : "after listjoin (noboot_raearly)",
                  ra_gate_cfg ? "on (quiet 3 ms, chunks 128/256/512 KB, starve 200 ms)" : "OFF (noboot_ragate)");
    for (int i = 0; i < n_ents && !ra_stop; i++)
        read_one(i);
    ra_gate_on = 0; /* nothing left to yield for: the sceIo wrappers stop counting */
    t_done_ms = now_ms();
    __sync_synchronize();
    ra_thread_done = 1;
    return 0;
}

/* ---- engine side ------------------------------------------------------------------------ */

static int find_path(const char *path) {
    for (int k = 0; k < n_ents; k++) {
        int i = (cursor + k) % n_ents;
        if (!strcmp(ents[i].path, path)) {
            cursor = i + 1 < n_ents ? i + 1 : 0;
            return i;
        }
    }
    return -1;
}

void ra_note_open(FILE *f, const char *path) {
    if (!ra_live || !f || !path)
        return;
    lk();
    if (ra_live) {
        for (int k = 0; k < RA_SLOTS; k++) /* a FILE address reused without our fclose: forget the old file */
            if (slot[k].f == f)
                slot[k].f = NULL;
        int i = find_path(path);
        if (i < 0) {
            const char *b = strrchr(path, '/');
            b = b ? b + 1 : path;
            int same_name = 0;
            for (int k = 0; k < n_ents && !same_name; k++) {
                const char *eb = strrchr(ents[k].path, '/');
                same_name = !strcasecmp(eb ? eb + 1 : ents[k].path, b);
            }
            if (same_name)
                s_dirdiff++;
            else
                s_unlisted++;
        } else {
            for (int k = 0; k < RA_SLOTS; k++)
                if (!slot[k].f) {
                    slot[k].f = f;
                    slot[k].idx = i;
                    break;
                }
            /* the engine's next step is read_file (served here): no quiet time after this open */
            ra_eng_open = i;
            if (!ra_fg_n)
                ra_fg_waived = ra_fg_last;
        }
    }
    ulk();
}

void ra_note_close(FILE *f) {
    if (!ra_live || !f) /* finish clears the slots */
        return;
    lk();
    for (int k = 0; k < RA_SLOTS; k++)
        if (slot[k].f == f)
            slot[k].f = NULL;
    ulk();
}

/* The engine passed entries it never asked for (missing file, failed open): free what they hold.
 * ra_mtx held; READY buffers are returned through *fr (freed by the caller after unlocking). */
static int drop_before(int idx, char **fr, int nfr) {
    int k = 0;
    if (idx <= last_idx || idx - last_idx > RA_DROP_GAP + 1) {
        if (idx > last_idx)
            last_idx = idx;
        return 0;
    }
    for (int i = last_idx + 1; i < idx; i++) {
        ra_ent *e = &ents[i];
        if (e->state == E_PENDING) {
            e->state = E_SKIPPED;
            s_dropped++;
        } else if (e->state == E_READING) {
            e->abandon = 1;
            s_dropped++;
        } else if (e->state == E_READY && k < nfr) {
            fr[k++] = e->buf;
            e->buf = NULL;
            e->state = E_SKIPPED;
            outstanding -= e->size;
            s_dropped++;
            s_dropped_kb += e->size >> 10;
        }
    }
    last_idx = idx;
    return k;
}

/* 1 if the string was filled from the read-ahead buffer. */
static int ra_serve(uint8_t *s, FILE *f, unsigned size) {
    int idx = -1;
    lk();
    for (int k = 0; k < RA_SLOTS && ra_live; k++)
        if (slot[k].f == f) {
            idx = slot[k].idx;
            break;
        }
    ulk();
    if (idx < 0)
        return 0;
    struct stat fs;
    int have = vio_fstat(fileno(f), &fs) == 0; /* fileno is a virtual fd for an OBB file */
    long pos = ftell(f);

    char *fr[RA_DROP_GAP + 1]; /* drop_before fills at most RA_DROP_GAP, a mismatch adds one */
    int nfr;
    lk();
    if (!ra_live || idx >= n_ents) {
        ulk();
        return 0;
    }
    ra_ent *e = &ents[idx];
    nfr = drop_before(idx, fr, RA_DROP_GAP);
    ra_last_req = last_idx;
    if (e->state == E_PENDING) {
        e->state = E_SKIPPED; /* the engine reads it now; the thread goes on with the next */
        s_miss_pending++;
        ulk();
        for (int k = 0; k < nfr; k++)
            free_warband(fr[k]);
        return 0;
    }
    SceInt64 w0 = sceKernelGetProcessTimeWide(), wp = w0;
    uint32_t seen = e->done;
    int waited = 0, ret = 0;
    char *buf = NULL;
    uint32_t cap = 0;
    int blk = e->state == E_READING;
    if (blk)
        __sync_fetch_and_add(&ra_eng_blocked, 1); /* the gate stops yielding (ra_gate) */
    while (ra_live && e->state == E_READING) { /* ra_live first: after finish the table is gone */
        SceInt64 t = sceKernelGetProcessTimeWide();
        if (e->done != seen) { /* a chunk finished: the read is moving */
            seen = e->done;
            wp = t;
        }
        if ((uint64_t)(t - wp) > RA_STALL_US || (uint64_t)(t - w0) > RA_WAIT_MAX_US) {
            e->abandon = 1;
            s_miss_timeout++;
            break;
        }
        ulk();
        sceKernelDelayThread(1000);
        waited = 1;
        lk();
    }
    if (blk)
        __sync_fetch_and_sub(&ra_eng_blocked, 1);
    uint32_t wus = waited ? (uint32_t)(sceKernelGetProcessTimeWide() - w0) : 0;
    if (!ra_live || e->state != E_READY) {
        if (ra_live && e->state != E_READING)
            s_miss_state++;
    } else if (!have || pos != 0 || size != e->size || (uint64_t)fs.st_size != e->size || fs.st_mtime != e->mtime) {
        fr[nfr++] = e->buf;
        e->buf = NULL;
        e->state = E_SKIPPED;
        outstanding -= e->size;
        s_miss_mismatch++;
    } else {
        buf = e->buf;
        cap = e->cap;
        e->buf = NULL;
        e->state = E_TAKEN;
        outstanding -= e->size;
        s_served++;
        s_served_kb += e->size >> 10;
        s_saved_read_us += e->read_us;
        s_wait_us += wus;
        if (waited)
            s_wait_n++;
        ret = 1;
    }
    ulk();
    for (int k = 0; k < nfr; k++)
        free_warband(fr[k]);
    if (!ret)
        return 0;

    /* What read_file(s, f, size) leaves behind, without the card read. */
    char **sp = (char **)(s + 4);
    uint32_t *scap = (uint32_t *)(s + 8), *slen = (uint32_t *)(s + 12);
    if (*scap >= size + 2 && *sp) { /* read_file keeps a buffer that is large enough */
        memcpy(*sp, buf, size);
        free_warband(buf);
        __sync_fetch_and_add(&s_copy, 1);
    } else {
        if (*sp != (char *)(s + 16))
            free_warband(*sp);
        *sp = buf;
        *scap = cap;
        __sync_fetch_and_add(&s_zero, 1);
    }
    (*sp)[size] = 0;
    *slen = size;
    fseek(f, (long)size, SEEK_SET); /* where the engine's fread would have left it */
    return 1;
}

static void rf_hook(uint8_t *s, FILE *f, unsigned size) {
    if (ra_live && f && size != 0xFFFFFFFFu) {
        /* the engine makes no card request until ra_serve returns (a count: two engine
         * threads in read_file must not clear each other's mark) */
        __sync_fetch_and_add(&ra_eng_wait, 1);
        int r = ra_serve(s, f, size);
        __sync_fetch_and_sub(&ra_eng_wait, 1);
        if (r)
            return;
    }
    rf_orig(s, f, size);
}

/* ---- setup and end ---------------------------------------------------------------------- */

void readahead_patch(void) {
    if (port_flag("noboot_readahead")) {
        sceClibPrintf("[ra] read-ahead OFF (noboot_readahead)\n");
        return;
    }
    static const uint32_t ex[2] = { 0xE92D41F0, 0xE1A06002 }; /* push {r4-r8,lr}; mov r6, r2 */
    uintptr_t fn = (uintptr_t)so_symbol(&so_mod, "_ZN9rglString9read_fileEP7__sFILEj");
    if (!fn)
        fn = so_mod.text_base + F_READ_FILE;
    rf_orig = (void *)make_trampoline(fn, (uintptr_t)&rf_hook, ex);
    ra_hooked = rf_orig != NULL;
    if (!ra_hooked)
        sceClibPrintf("[ra] read-ahead OFF (read_file hook failed)\n");
}

void readahead_start(int early) {
    static int tried;
    if (!ra_hooked || port_boot_done || tried)
        return;
    if (early && port_flag("noboot_raearly"))
        return; /* main() calls again after the listings join */
    tried = 1;
    ra_early = early;
    ra_gate_cfg = !port_flag("noboot_ragate");
    if (sceKernelCreateLwMutex(&ra_mtx, "readahead", 0, 0, NULL) < 0) {
        sceClibPrintf("[ra] read-ahead OFF (mutex)\n");
        return;
    }
    ra_tid = sceKernelCreateThread("readahead", ra_thread, RA_PRIO, 0x4000, 0, 0, NULL);
    if (ra_tid >= 0) {
        ra_gate_tid = ra_tid; /* before it runs: its own calls are never counted */
        __sync_synchronize();
        ra_gate_on = ra_gate_cfg;
    }
    if (ra_tid < 0 || sceKernelStartThread(ra_tid, 0, NULL) < 0) {
        ra_gate_on = 0;
        sceClibPrintf("[ra] read-ahead OFF (thread 0x%08X)\n", ra_tid);
        if (ra_tid >= 0)
            sceKernelDeleteThread(ra_tid);
        ra_tid = -1;
        return;
    }
    ra_started = 1;
}

void readahead_finish(const char *why) {
    if (!ra_started || ra_finished)
        return;
    ra_finished = 1;
    uint32_t t_fin = now_ms();
    ra_stop = 1;
    ra_gate_on = 0; /* tokens already handed out still end (ra_fg_end does not look at this) */
    lk();
    ra_live = 0;
    for (int k = 0; k < RA_SLOTS; k++)
        slot[k].f = NULL;
    ulk();
    SceUInt to = 3 * 1000 * 1000;
    int stuck = sceKernelWaitThreadEnd(ra_tid, NULL, &to) < 0 || !ra_thread_done;
    if (!stuck)
        sceKernelDeleteThread(ra_tid);
    lk();
    for (int i = 0; i < n_ents; i++) {
        ra_ent *e = &ents[i];
        if (e->state == E_READY) {
            free_warband(e->buf);
            e->buf = NULL;
            e->state = E_SKIPPED;
            outstanding -= e->size;
            s_left++;
            s_left_kb += e->size >> 10;
        } else if (e->state == E_READING)
            e->abandon = 1; /* only if the thread is stuck in a card read: it frees its buffer */
    }
    int n = n_ents;
    if (!stuck) {
        free(ents);
        free(pool);
        ents = NULL;
        pool = NULL;
        n_ents = 0;
    }
    ulk();
    int64_t saved = (int64_t)s_saved_read_us - (int64_t)s_wait_us;
    sceClibPrintf("[ra] read-ahead done (%s at %u ms): %d files listed (%s module.ini), served %u files %u KB "
                  "(zero-copy %u, copied %u), engine waited %u ms on %u files; misses: not started %u, "
                  "mismatch %u, wait timeout %u, other state %u, brf not listed %u (same name other folder %u), "
                  "dropped %u (%u KB), left at end %u (%u KB), failed %u\n",
                  why, t_fin, n, ini_used, s_served, s_served_kb, s_zero, s_copy, (unsigned)(s_wait_us / 1000), s_wait_n,
                  s_miss_pending, s_miss_mismatch, s_miss_timeout, s_miss_state, s_unlisted, s_dirdiff, s_dropped,
                  s_dropped_kb, s_left, s_left_kb, s_failed);
    sceClibPrintf("[ra] thread: start %u ms (%s), list %u ms, read %u files %u KB in %u ms (%u KB/s), last read done %u ms%s; "
                  "peak outstanding %u KB, still held %u KB; saved ~%d ms (served files' read time minus engine wait); "
                  "gate %s: yielded %u ms in %u waits (%u sleeps), forced %u, chunks 128K %u / 256K %u / 512K %u, "
                  "longest chunk %u ms; foreground calls %u (%u began during our card call)%s\n",
                  t_start_ms, ra_early ? "early" : "after listjoin", t_list_ms, s_rd_files, s_rd_kb, s_rd_us / 1000,
                  s_rd_us ? (unsigned)((uint64_t)s_rd_kb * 1000000 / s_rd_us) : 0, t_done_ms,
                  t_done_ms ? "" : " (not finished)", peak >> 10, outstanding >> 10,
                  (int)(saved > 0 ? saved / 1000 : 0), ra_gate_cfg ? "on" : "OFF", (unsigned)(s_gate_us / 1000),
                  s_gate_waits, s_gate_sleeps, s_forced, s_n_min, s_n_mid, s_n_max, s_chunk_max_us / 1000,
                  (unsigned)s_fg_ops, (unsigned)s_fg_overlap, stuck ? "; THREAD STILL IN A CARD READ, table kept" : "");
}
