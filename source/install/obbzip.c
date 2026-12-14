/* obbzip.c - see obbzip.h. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <time.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <pthread.h>

#include "obbzip.h"

#ifndef O_BINARY
#define O_BINARY 0
#endif

#define OZ_STEP    "obbzip"
#define OZ_IN_BUF  (256u << 10)
#define OZ_OUT_BUF (1u << 20)

static uint64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

__attribute__((format(printf, 3, 4))) static void seterr(char *err, size_t len, const char *fmt, ...) {
    if (err && len) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, len, fmt, ap);
        va_end(ap);
    }
}

/* stat: 1 regular file, 2 folder, 0 nothing */
static int kind_of(const char *p) {
    struct stat st;
    if (stat(p, &st))
        return 0;
    return S_ISDIR(st.st_mode) ? 2 : S_ISREG(st.st_mode) ? 1 : 0;
}

/* ---- find ------------------------------------------------------------------------------------ */

/* a zip apkzip cannot open: is it meant to be the OBB zip? (its first entry names the package
 * folder or an .obb, like a truncated com.taleworlds.mbwarband.zip download) */
static int looks_like_obb_zip(const char *path) {
    int fd = open(path, O_RDONLY | O_BINARY);
    if (fd < 0)
        return 0;
    uint8_t b[30 + 96];
    int ok = 0;
    ssize_t n = read(fd, b, sizeof(b));
    close(fd);
    if (n >= 30 && b[0] == 'P' && b[1] == 'K' && b[2] == 3 && b[3] == 4) {
        uint32_t nl = (uint32_t)(b[26] | b[27] << 8);
        if (nl > (uint32_t)n - 30)
            nl = (uint32_t)n - 30;
        char name[97];
        memcpy(name, b + 30, nl);
        name[nl] = 0;
        for (char *p = name; *p; p++)
            if (*p >= 'A' && *p <= 'Z')
                *p += 32;
        ok = strstr(name, OBB_PACKAGE) || strstr(name, ".obb");
    }
    return ok;
}

/* the most telling failure is kept */
static int st_rank(obbzip_status s) {
    static const int r[] = { 0, 9, 1, 2, 3, 4 };
    return r[s];
}

static void note(obbzip_find_result *f, int w, obbzip_status s, const char *zip, const apkzip_entry *e) {
    if (st_rank(s) <= st_rank(f->status[w]))
        return;
    f->status[w] = s;
    snprintf(f->zip[w], sizeof(f->zip[w]), "%s", zip);
    if (e)
        f->e[w] = *e;
}

static void look_at(obbzip_find_result *f, const obbman *m, const char *path) {
    apkzip z;
    f->nzip++;
    if (apkzip_open(&z, path) != INST_OK) {
        if (looks_like_obb_zip(path))
            for (int w = 0; w < 2; w++)
                note(f, w, OBBZIP_DAMAGED, path, NULL);
        return;
    }
    for (int w = 0; w < 2; w++) {
        const obbman_obb *o = &m->obb[w];
        apkzip_entry e;
        if (!apkzip_find_base(&z, o->canon, &e))
            continue;
        obbzip_status s = OBBZIP_OK;
        if (e.flags & 1)
            s = OBBZIP_ENCRYPTED;
        else if (e.method != 0 && e.method != 8)
            s = OBBZIP_METHOD;
        else if (e.usize != o->size || e.crc != o->crc || (e.method == 0 && e.csize != e.usize))
            s = OBBZIP_OTHER;
        note(f, w, s, path, &e);
    }
    apkzip_close(&z);
}

static void scan_dir(obbzip_find_result *f, const obbman *m, const char *dir) {
    DIR *d = opendir(dir);
    if (!d)
        return;
    struct dirent *e;
    while ((e = readdir(d))) {
        size_t n = strlen(e->d_name);
        if (e->d_name[0] == '.' || n < 4 || strcasecmp(e->d_name + n - 4, ".zip"))
            continue;
        char p[256];
        if ((size_t)snprintf(p, sizeof(p), "%s%s", dir, e->d_name) >= sizeof(p) || kind_of(p) != 1)
            continue;
        look_at(f, m, p);
    }
    closedir(d);
}

void obbzip_find(const inst_ctx *ctx, const obbman *m, obbzip_find_result *f) {
    memset(f, 0, sizeof(*f));
    char drop[256];
    snprintf(drop, sizeof(drop), "%sinstall/", ctx->data_dir);
    scan_dir(f, m, drop); /* the drop folder first: its zip wins */
    scan_dir(f, m, ctx->data_dir);
}

/* ---- extract --------------------------------------------------------------------------------- */

/* Pipeline: the extracting thread reads the zip in 4 MB blocks and inflates into 4 MB buffers; a
 * writer thread writes the full ones in order, so the card writes while the next block is inflated
 * (the single-thread way, measured: read, inflate and write one after the other; 205 of 300 s in write, 94 s read + inflate).
 * Up to OZ_NBUF - 1 buffers wait for the writer. ctx->legacy_io (nofastinst) or no memory or no
 * thread: the single-thread way (256 KB reads, 1 MB writes, all in one thread). */
#define OZ_BLK  (4u << 20)
#define OZ_NBUF 5

struct oz_job {
    const inst_ctx *ctx;
    inst_progress_fn cb;
    int fd;
    uint64_t base, total; /* compressed bytes before this entry / of all wanted entries */
    uint64_t us_write, us_idle, us_wait;
    uint32_t nwrite;
    apkzip_xstats xs;
    /* output buffers: buf[i % nbuf] holds the i-th block of the entry; blocks [wdone, given) wait for
     * the writer, block `given` is being filled */
    uint8_t *buf[OZ_NBUF];
    size_t len[OZ_NBUF];
    int nbuf;       /* 1: no writer thread, each block is written at once (single-thread way) */
    int piped;      /* a writer thread ran */
    uint32_t given, wdone;
    int finish;     /* no more blocks for this entry */
    int stop;       /* the extraction failed: the writer stops too */
    int werr;       /* the writer's write failed (INST_E_IO) */
    pthread_mutex_t mtx;
    pthread_cond_t cv;
};

/* all of p to the card; 0 or INST_E_IO */
static int oz_write(struct oz_job *j, const uint8_t *p, size_t n) {
    uint64_t t0 = now_us();
    while (n) {
        ssize_t w = write(j->fd, p, n);
        if (w <= 0)
            return INST_E_IO;
        p += w;
        n -= (size_t)w;
    }
    j->us_write += now_us() - t0;
    j->nwrite++;
    return 0;
}

static void *oz_writer(void *u) {
    struct oz_job *j = u;
    pthread_mutex_lock(&j->mtx);
    for (;;) {
        uint64_t t0 = now_us();
        while (j->wdone == j->given && !j->finish && !j->stop)
            pthread_cond_wait(&j->cv, &j->mtx);
        if (j->wdone != j->given || !j->finish) /* not the wait after the last block */
            j->us_idle += now_us() - t0;
        if (j->stop || j->wdone == j->given)
            break;
        uint32_t i = j->wdone % (uint32_t)j->nbuf;
        pthread_mutex_unlock(&j->mtx);
        int r = oz_write(j, j->buf[i], j->len[i]);
        pthread_mutex_lock(&j->mtx);
        if (r) {
            j->werr = r;
            pthread_cond_broadcast(&j->cv);
            break;
        }
        j->wdone++;
        pthread_cond_broadcast(&j->cv);
    }
    pthread_mutex_unlock(&j->mtx);
    return NULL;
}

/* apkzip_swap_fn */
static int oz_swap(void *u, uint8_t *full, size_t n, uint8_t **next) {
    struct oz_job *j = u;
    if (j->nbuf == 1) { /* single-thread way: write it now, fill the same buffer again */
        int r = full ? oz_write(j, full, n) : 0;
        *next = j->buf[0];
        return r;
    }
    pthread_mutex_lock(&j->mtx);
    if (full) {
        j->len[j->given % (uint32_t)j->nbuf] = n;
        j->given++;
        pthread_cond_broadcast(&j->cv);
    }
    uint64_t t0 = now_us();
    while (j->given - j->wdone >= (uint32_t)j->nbuf && !j->werr) /* every other buffer waits for the writer */
        pthread_cond_wait(&j->cv, &j->mtx);
    j->us_wait += now_us() - t0;
    int r = j->werr;
    *next = j->buf[j->given % (uint32_t)j->nbuf];
    pthread_mutex_unlock(&j->mtx);
    return r;
}

static int oz_prog(void *u, uint32_t cdone) {
    struct oz_job *j = u;
    return j->cb ? j->cb(j->ctx, OZ_STEP, j->base + cdone, j->total) : 0;
}

/* the entry into j->fd: through the writer thread if there are buffers for it (falls back to the
 * single-thread way when the thread cannot be made) */
static int oz_entry(struct oz_job *j, const apkzip *z, const apkzip_entry *e) {
    j->given = j->wdone = 0;
    j->finish = j->stop = j->werr = 0;
    if (j->nbuf == 1)
        return apkzip_extract_swap(z, e, oz_swap, oz_prog, j, OZ_IN_BUF, OZ_OUT_BUF, &j->xs);
    pthread_t th;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 64 * 1024);
    int okT = pthread_create(&th, &a, oz_writer, j) == 0;
    pthread_attr_destroy(&a);
    if (!okT) {
        j->nbuf = 1; /* the first buffer is at least OZ_OUT_BUF; the next entry tries no thread */
        return apkzip_extract_swap(z, e, oz_swap, oz_prog, j, OZ_IN_BUF, OZ_OUT_BUF, &j->xs);
    }
    j->piped = 1;
    int rc = apkzip_extract_swap(z, e, oz_swap, oz_prog, j, OZ_BLK, OZ_BLK, &j->xs);
    pthread_mutex_lock(&j->mtx);
    j->finish = 1;
    if (rc != INST_OK)
        j->stop = 1; /* the .part goes anyway */
    pthread_cond_broadcast(&j->cv);
    pthread_mutex_unlock(&j->mtx);
    pthread_join(th, NULL); /* the rest is written (a cancel waits for at most one 4 MB write) */
    if (rc == INST_OK && (j->werr || j->wdone != j->given))
        rc = INST_E_IO;
    return rc;
}

/* one slot: zip entry -> .part -> canonical name */
static int extract_one(struct oz_job *j, const obbman_obb *o, const char *zip_path, const apkzip_entry *e,
                       obbzip_result *res, int w) {
    const inst_ctx *ctx = j->ctx;
    char dst[256], part[256];
    if ((size_t)snprintf(dst, sizeof(dst), "%s%s", ctx->data_dir, o->canon) >= sizeof(dst) ||
        (size_t)snprintf(part, sizeof(part), "%s%s" OBBZIP_PART, ctx->data_dir, o->canon) >= sizeof(part)) {
        seterr(ctx->err, ctx->err_len, "path too long: %s%s", ctx->data_dir, o->canon);
        return INST_E_IO;
    }
    apkzip z;
    int rc = apkzip_open(&z, zip_path);
    if (rc != INST_OK) {
        seterr(ctx->err, ctx->err_len, "cannot open %s", zip_path);
        return rc == INST_E_MISSING ? INST_E_MISSING : rc == INST_E_BADINPUT ? INST_E_BADINPUT : INST_E_IO;
    }
    j->fd = open(part, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0666); /* an old .part starts again */
    if (j->fd < 0) {
        apkzip_close(&z);
        seterr(ctx->err, ctx->err_len, "cannot create %s", part);
        return INST_E_IO;
    }
    rc = oz_entry(j, &z, e);
    apkzip_close(&z);
    if (close(j->fd) != 0 && rc == INST_OK)
        rc = INST_E_IO;
    j->fd = -1;
    if (rc == INST_E_BADINPUT)
        seterr(ctx->err, ctx->err_len, "%s in %s is damaged (data or CRC32 error)", o->canon, zip_path);
    else if (rc == INST_E_IO)
        seterr(ctx->err, ctx->err_len, "read/write failed: %s from %s (card full?)", part, zip_path);
    else if (rc == INST_E_NOMEM)
        seterr(ctx->err, ctx->err_len, "out of memory");
    struct stat st;
    if (rc == INST_OK && (stat(part, &st) != 0 || (uint64_t)st.st_size != o->size)) {
        rc = INST_E_IO;
        seterr(ctx->err, ctx->err_len, "%s has %lld bytes after writing, %u expected", part,
               (long long)(stat(part, &st) ? -1 : st.st_size), (unsigned)o->size);
    }
    if (rc == INST_OK && kind_of(dst) != 0) {
        /* a file in the way (it failed obb_check_place): aside, never deleted */
        char aside[272];
        int moved = 0;
        for (int k = 1; k <= 9 && !moved; k++) {
            if (k == 1)
                snprintf(aside, sizeof(aside), "%s.bad", dst);
            else
                snprintf(aside, sizeof(aside), "%s.bad%d", dst, k);
            if (kind_of(aside) == 0 && !rename(dst, aside)) {
                moved = 1;
                if (res)
                    snprintf(res->aside[w], sizeof(res->aside[w]), "%.255s", aside);
            }
        }
        if (!moved) {
            rc = INST_E_IO;
            seterr(ctx->err, ctx->err_len, "cannot move %s aside", dst);
        }
    }
    if (rc == INST_OK && rename(part, dst) != 0) {
        rc = INST_E_IO;
        seterr(ctx->err, ctx->err_len, "cannot rename %s to %s", part, dst);
    }
    if (rc != INST_OK)
        remove(part); /* 700 MB: free it, the next try starts this entry again anyway */
    else if (res)
        snprintf(res->path[w], sizeof(res->path[w]), "%s", dst);
    return rc;
}

int inst_obbzip_extract(const inst_ctx *ctx, inst_progress_fn cb, const obbman *m, const obbzip_find_result *f,
                        unsigned want, obbzip_result *res_out) {
    uint64_t t0 = now_us();
    obbzip_result res_local, *res = res_out ? res_out : &res_local;
    memset(res, 0, sizeof(*res));
    if (ctx->err && ctx->err_len)
        ctx->err[0] = 0;
    struct oz_job j;
    memset(&j, 0, sizeof(j));
    j.ctx = ctx;
    j.cb = cb;
    j.fd = -1;
    pthread_mutex_init(&j.mtx, NULL);
    pthread_cond_init(&j.cv, NULL);
    for (int w = 0; w < 2; w++) {
        if (!(want & (1u << w)))
            continue;
        if (f->status[w] != OBBZIP_OK) {
            seterr(ctx->err, ctx->err_len, "%s is not in a usable zip", m->obb[w].canon);
            pthread_cond_destroy(&j.cv);
            pthread_mutex_destroy(&j.mtx);
            return INST_E_MISSING;
        }
        j.total += f->e[w].csize;
    }
    /* OZ_NBUF x 4 MB for the writer thread (20 MB plus the 4 MB read block; the installer runs
     * before the game, freed below); single-thread way with nofastinst or when they cannot be had */
    j.nbuf = ctx->legacy_io ? 0 : OZ_NBUF;
    for (int i = 0; i < j.nbuf; i++)
        if (!(j.buf[i] = malloc(OZ_BLK))) {
            for (int k = 0; k < i; k++) {
                free(j.buf[k]);
                j.buf[k] = NULL;
            }
            j.nbuf = 0;
            break;
        }
    void *probe = j.nbuf ? malloc(OZ_BLK) : NULL; /* the read block: room for it too? */
    if (j.nbuf && !probe) {
        for (int k = 0; k < j.nbuf; k++) {
            free(j.buf[k]);
            j.buf[k] = NULL;
        }
        j.nbuf = 0;
    }
    free(probe);
    if (!j.nbuf) {
        j.nbuf = 1;
        if (!(j.buf[0] = malloc(OZ_OUT_BUF))) {
            pthread_cond_destroy(&j.cv);
            pthread_mutex_destroy(&j.mtx);
            seterr(ctx->err, ctx->err_len, "out of memory");
            return INST_E_NOMEM;
        }
    }
    int rc = INST_OK;
    for (int w = 0; w < 2 && rc == INST_OK; w++) {
        if (!(want & (1u << w)))
            continue;
        rc = extract_one(&j, &m->obb[w], f->zip[w], &f->e[w], res, w);
        if (rc == INST_OK) {
            res->done |= 1u << w;
            res->cbytes += f->e[w].csize;
            res->ubytes += f->e[w].usize;
        }
        j.base += f->e[w].csize;
    }
    if (rc == INST_E_CANCEL)
        seterr(ctx->err, ctx->err_len, "cancelled");
    if (rc == INST_OK && cb)
        cb(ctx, OZ_STEP, j.total, j.total);
    for (int k = 0; k < OZ_NBUF; k++)
        free(j.buf[k]);
    pthread_cond_destroy(&j.cv);
    pthread_mutex_destroy(&j.mtx);
    res->ms = (uint32_t)((now_us() - t0) / 1000);
    res->ms_write = (uint32_t)(j.us_write / 1000);
    res->ms_read = (uint32_t)(j.xs.us_read / 1000);
    res->ms_inflate = (uint32_t)(j.xs.us_inflate / 1000);
    res->ms_wait = (uint32_t)(j.us_wait / 1000);
    res->ms_idle = (uint32_t)(j.us_idle / 1000);
    res->nwrite = j.nwrite;
    res->pipelined = j.nbuf > 1 && j.piped; /* the writer thread ran (for every entry) */
    return rc;
}
