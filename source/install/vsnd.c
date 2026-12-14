/* vsnd.c - installer step "vsnd", see vsnd.h. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <pthread.h>
#include <time.h>
#include <sys/types.h>
#include <sys/stat.h>
#ifdef __vita__
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#endif

#include "inst.h"
#include "obbman.h"
#include "audconv.h"
#include "vsnd.h"

#ifndef O_BINARY
#define O_BINARY 0
#endif

#define STEP "vsnd"
#define SRC_PREFIX "main/Sounds/"
#define OUT_RATE 22050
#define OUT_CH 1
#define PATH_MAX_ 320
#define WORKER_STACK (256u << 10)
#define MEMBUF_FIRST (64u << 10) /* first size of a file's memory buffer (most are smaller) */

__attribute__((format(printf, 3, 4))) static void seterr(char *err, size_t len, const char *fmt, ...) {
    if (err && len) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, len, fmt, ap);
        va_end(ap);
    }
}

static void nap_ms(int ms) {
#ifdef __vita__
    sceKernelDelayThread((SceUInt)ms * 1000);
#else
    usleep((useconds_t)ms * 1000);
#endif
}

static uint64_t now_us(void) {
#ifdef __vita__
    return sceKernelGetProcessTimeWide();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
#endif
}

/* "main/Sounds/x.ogg" -> "x.ogg"; NULL if not a top-level .ogg of main/Sounds/ */
static const char *sound_name(const char *path) {
    size_t pl = sizeof(SRC_PREFIX) - 1;
    if (strncasecmp(path, SRC_PREFIX, pl))
        return NULL;
    const char *n = path + pl;
    size_t l = strlen(n);
    if (l < 5 || strchr(n, '/') || strcasecmp(n + l - 4, ".ogg"))
        return NULL;
    return n;
}

static int out_path(char *dst, const char *data_dir, const char *name, const char *ext) {
    int n = snprintf(dst, PATH_MAX_, "%s" VSND_DIR "%s%s", data_dir, name, ext);
    return n > 0 && n < PATH_MAX_;
}

static int stage_path(char *dst, const char *data_dir, const char *name, const char *ext) {
    int n = snprintf(dst, PATH_MAX_, "%s" VSND_STAGE_DIR "%s%s", data_dir, name, ext);
    return n > 0 && n < PATH_MAX_;
}

/* 1 if dir/vsnd/<name> is a complete 22050 Hz mono IMA WAV (ours or ffmpeg's) */
static int out_ok(const char *path) {
    int fd = open(path, O_RDONLY | O_BINARY);
    if (fd < 0)
        return 0;
    struct stat st;
    uint8_t h[AUD_HDR_SIZE];
    int ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && inst_pread_all(fd, h, AUD_HDR_SIZE, 0) == INST_OK &&
             aud_wav_check(h, (uint64_t)st.st_size, OUT_CH, OUT_RATE, NULL);
    close(fd);
    return ok;
}

typedef struct {
    const obbman_file *f;
    int dst_absent;           /* vsnd/<name> was not in the listing: rename without a remove */
} todo_t;

typedef struct {
    const inst_ctx *ctx;
    obbsrc src;
    todo_t *todo;
    int ntodo;
    int next;                 /* atomic: next todo index */
    volatile int stop;        /* cancel or first error */
    int err;                  /* first error (under lock) */
    char errmsg[160];
    pthread_mutex_t lock;
    uint64_t done_bytes;      /* atomic */
    int running;              /* atomic */
    int legacy;               /* the older file handling (ctx->legacy_io) */
    int stage;                /* .tmp files in vsnd.part/ */
    volatile int samedir;     /* the side folder was given up (under lock) */
    char samedir_why[48];
    inst_memfiles *mem;       /* ctx->mem (adds under lock) */
    /* counters (under lock) */
    uint32_t converted, in_mem;
    uint64_t mem_bytes, bytes_out;
    uint64_t us_convert, us_decode, us_read, us_file;
} job;

typedef struct {
    job *j;
    obbstream st;
    uint32_t read;
    uint64_t us_read;
} wsrc;

typedef struct {
    int fd;
    int err;
} wfile;

static int rd_cb(void *u, void *buf, uint32_t n) {
    wsrc *w = u;
    uint64_t t0 = now_us();
    int r = obbstream_read(&w->st, buf, n);
    w->us_read += now_us() - t0;
    if (r > 0) {
        w->read += (uint32_t)r;
        __atomic_fetch_add(&w->j->done_bytes, (uint64_t)r, __ATOMIC_RELAXED);
    }
    return r;
}

static int write_all(int fd, const void *buf, uint32_t n) {
    const uint8_t *p = buf;
    while (n) {
        ssize_t r = write(fd, p, n);
        if (r <= 0)
            return -1;
        p += r;
        n -= (uint32_t)r;
    }
    return 0;
}

static int wr_cb(void *u, const void *buf, uint32_t n) { return write_all(((wfile *)u)->fd, buf, n); }

static int hdr_cb(void *u, const uint8_t *hdr) {
    int fd = ((wfile *)u)->fd;
    return lseek(fd, 0, SEEK_SET) != 0 || write_all(fd, hdr, AUD_HDR_SIZE) ? -1 : 0;
}

/* the output file in memory (aud_sink) */
typedef struct {
    uint8_t *p;
    uint32_t n, cap;
    int nomem;
} membuf;

static int mb_write(void *u, const void *buf, uint32_t n) {
    membuf *m = u;
    if (n > m->cap - m->n) {
        uint32_t cap = m->cap ? m->cap : MEMBUF_FIRST;
        while (n > cap - m->n) {
            if (cap > (1u << 30)) {
                m->nomem = 1;
                return -1;
            }
            cap *= 2;
        }
        uint8_t *p = realloc(m->p, cap);
        if (!p) {
            m->nomem = 1;
            return -1;
        }
        m->p = p;
        m->cap = cap;
    }
    memcpy(m->p + m->n, buf, n);
    m->n += n;
    return 0;
}

static int mb_hdr(void *u, const uint8_t *hdr) {
    membuf *m = u;
    if (m->n < AUD_HDR_SIZE)
        return -1;
    memcpy(m->p, hdr, AUD_HDR_SIZE);
    return 0;
}

static void fail(job *j, int code, const char *name, const char *why) {
    pthread_mutex_lock(&j->lock);
    if (!j->err) {
        j->err = code;
        snprintf(j->errmsg, sizeof(j->errmsg), STEP ": %s: %s", name, why);
    }
    j->stop = 1;
    pthread_mutex_unlock(&j->lock);
}

/* the reason a decode ended without a file (the older code's texts) */
static int aud_code(job *j, int r, const char **why) {
    (void)j;
    *why = r == AUD_E_CANCEL ? "cancelled" : r == AUD_E_NOMEM ? "out of memory" : r == AUD_E_IO ? "write error (card full?)"
           : r == AUD_E_FORMAT ? "unsupported audio format" : "damaged Vorbis data or OBB read error";
    return r == AUD_E_CANCEL ? INST_E_CANCEL : r == AUD_E_NOMEM ? INST_E_NOMEM : r == AUD_E_IO ? INST_E_IO : INST_E_BADINPUT;
}

/* legacy_io, one file: .ogg range of the OBB -> vsnd/<name>.tmp -> CRC check of the input -> rename. */
static void convert_one_c44(job *j, const todo_t *td) {
    const obbman_file *f = td->f;
    const char *name = sound_name(f->name);
    char tmp[PATH_MAX_], dst[PATH_MAX_];
    if (!out_path(tmp, j->ctx->data_dir, name, ".tmp") || !out_path(dst, j->ctx->data_dir, name, "")) {
        fail(j, INST_E_IO, name, "path too long");
        return;
    }
    uint64_t t0 = now_us();
    wsrc ws = { j, { 0 }, 0, 0 };
    obbstream_init(&ws.st, &j->src, f);
    wfile wf = { open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0666), 0 };
    if (wf.fd < 0) {
        fail(j, INST_E_IO, name, "cannot create the output file");
        return;
    }
    aud_sink sink = { wr_cb, hdr_cb, &wf };
    aud_info info;
    memset(&info, 0, sizeof(info));
    int r = aud_ogg_to_ima_wav(rd_cb, &ws, OUT_CH, OUT_RATE, &sink, &j->stop, &info);
    int code = INST_OK;
    const char *why = NULL;
    if (r == AUD_OK) {
        int v = obbstream_verify(&ws.st); /* reads whatever follows the EOS page */
        if (v != INST_OK) {
            code = v;
            why = v == INST_E_BADINPUT ? "CRC32 mismatch, the OBB is damaged" : "OBB read error";
        }
    } else {
        code = aud_code(j, r, &why);
        /* a CRC mismatch explains a decode error better */
        if (r == AUD_E_INPUT || r == AUD_E_FORMAT) {
            if (obbstream_verify(&ws.st) == INST_E_BADINPUT)
                why = "CRC32 mismatch, the OBB is damaged";
        }
    }
    uint64_t t1 = now_us();
    if (close(wf.fd) && code == INST_OK) {
        code = INST_E_IO;
        why = "write error (card full?)";
    }
    if (code == INST_OK) {
        remove(dst); /* sceIoRename does not replace */
        if (rename(tmp, dst)) {
            code = INST_E_IO;
            why = "rename failed";
        }
    }
    if (code != INST_OK) {
        remove(tmp);
        fail(j, code, name, why);
    }
    uint64_t t2 = now_us();
    pthread_mutex_lock(&j->lock);
    j->us_convert += t1 - t0;
    j->us_decode += info.us_decode;
    j->us_read += ws.us_read;
    j->us_file += t2 - t1;
    if (code == INST_OK) {
        j->converted++;
        j->bytes_out += AUD_HDR_SIZE + (uint64_t)aud_ima_data_size(OUT_CH, (uint32_t)info.out_frames);
    }
    pthread_mutex_unlock(&j->lock);
    if (ws.read < f->size)
        __atomic_fetch_add(&j->done_bytes, (uint64_t)(f->size - ws.read), __ATOMIC_RELAXED);
}

/* data -> a new file at path (one write). 0, -1 cannot create, -2 write/close failed (the
 * file is removed). */
static int write_new(const char *path, const uint8_t *p, uint32_t n) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0666);
    if (fd < 0)
        return -1;
    int bad = write_all(fd, p, n);
    if (close(fd))
        bad = -1;
    if (bad) {
        remove(path);
        return -2;
    }
    return 0;
}

/* tmp -> dst. A name the listing did not have is renamed at once (no lookup for a remove);
 * if that fails and the name exists after all, it is removed and the rename tried again. */
static int put_in_place(const char *tmp, const char *dst, int dst_absent) {
    if (!dst_absent)
        remove(dst); /* sceIoRename does not replace */
    if (!rename(tmp, dst))
        return 0;
    struct stat st;
    if (dst_absent && !stat(dst, &st)) {
        remove(dst);
        if (!rename(tmp, dst))
            return 0;
    }
    return -1;
}

/* the finished file (data, n) to vsnd/<name>; INST_OK or INST_E_IO with *why */
static int place_file(job *j, const char *name, const char *dst, int dst_absent, const uint8_t *data, uint32_t n,
                      const char **why) {
    char tmp[PATH_MAX_];
    if (j->stage && !j->samedir) {
        if (!stage_path(tmp, j->ctx->data_dir, name, ".tmp")) {
            *why = "path too long";
            return INST_E_IO;
        }
        int w = write_new(tmp, data, n);
        if (!w) {
            if (!put_in_place(tmp, dst, dst_absent))
                return INST_OK;
            remove(tmp);
        }
        /* side folder refused (or the card failed here): the older way from now on; a card that is
         * really failing fails there as well and reports it */
        pthread_mutex_lock(&j->lock);
        if (!j->samedir) {
            j->samedir = 1;
            snprintf(j->samedir_why, sizeof(j->samedir_why), "%s %s", w == -1 ? "create" : w ? "write" : "rename", name);
        }
        pthread_mutex_unlock(&j->lock);
    }
    if (!out_path(tmp, j->ctx->data_dir, name, ".tmp")) {
        *why = "path too long";
        return INST_E_IO;
    }
    int w = write_new(tmp, data, n);
    if (w) {
        *why = w == -1 ? "cannot create the output file" : "write error (card full?)";
        return INST_E_IO;
    }
    if (put_in_place(tmp, dst, dst_absent)) {
        remove(tmp);
        *why = "rename failed";
        return INST_E_IO;
    }
    return INST_OK;
}

/* one file: .ogg range of the OBB -> memory -> CRC check of the input -> one write to the
 * .tmp -> rename. Nothing is created on the card before the file is complete and checked. */
static void convert_one(job *j, const todo_t *td) {
    const obbman_file *f = td->f;
    const char *name = sound_name(f->name);
    char dst[PATH_MAX_];
    if (!out_path(dst, j->ctx->data_dir, name, "")) {
        fail(j, INST_E_IO, name, "path too long");
        return;
    }
    uint64_t t0 = now_us();
    wsrc ws = { j, { 0 }, 0, 0 };
    obbstream_init(&ws.st, &j->src, f);
    membuf mb = { NULL, 0, 0, 0 };
    aud_sink sink = { mb_write, mb_hdr, &mb };
    aud_info info;
    memset(&info, 0, sizeof(info));
    int r = aud_ogg_to_ima_wav(rd_cb, &ws, OUT_CH, OUT_RATE, &sink, &j->stop, &info);
    int code = INST_OK;
    const char *why = NULL;
    if (r == AUD_OK) {
        int v = obbstream_verify(&ws.st); /* reads whatever follows the EOS page */
        if (v != INST_OK) {
            code = v;
            why = v == INST_E_BADINPUT ? "CRC32 mismatch, the OBB is damaged" : "OBB read error";
        }
    } else {
        code = aud_code(j, r, &why);
        if (r == AUD_E_IO && mb.nomem) {
            code = INST_E_NOMEM;
            why = "out of memory";
        }
        if (r == AUD_E_INPUT || r == AUD_E_FORMAT) {
            if (obbstream_verify(&ws.st) == INST_E_BADINPUT)
                why = "CRC32 mismatch, the OBB is damaged";
        }
    }
    uint64_t t1 = now_us();
    if (code == INST_OK)
        code = place_file(j, name, dst, td->dst_absent, mb.p, mb.n, &why);
    uint64_t t2 = now_us();
    int kept = 0;
    pthread_mutex_lock(&j->lock);
    j->us_convert += t1 - t0;
    j->us_decode += info.us_decode;
    j->us_read += ws.us_read;
    j->us_file += t2 - t1;
    if (code == INST_OK) {
        j->converted++;
        j->bytes_out += mb.n;
        if (j->mem) {
            uint8_t *p = mb.n < mb.cap ? realloc(mb.p, mb.n ? mb.n : 1) : mb.p; /* shrink in place */
            if (p)
                mb.p = p;
            if (!inst_memfiles_add(j->mem, name, mb.p, mb.n)) {
                kept = 1;
                j->in_mem++;
                j->mem_bytes += mb.n;
            }
        }
    }
    pthread_mutex_unlock(&j->lock);
    if (!kept)
        free(mb.p);
    if (code != INST_OK && code != INST_E_CANCEL)
        fail(j, code, name, why);
    else if (code == INST_E_CANCEL) {
        pthread_mutex_lock(&j->lock);
        j->stop = 1;
        pthread_mutex_unlock(&j->lock);
    }
    if (ws.read < f->size)
        __atomic_fetch_add(&j->done_bytes, (uint64_t)(f->size - ws.read), __ATOMIC_RELAXED);
}

static void *worker(void *arg) {
    job *j = arg;
    for (;;) {
        if (j->stop)
            break;
        int i = __atomic_fetch_add(&j->next, 1, __ATOMIC_RELAXED);
        if (i >= j->ntodo)
            break;
        if (j->legacy)
            convert_one_c44(j, &j->todo[i]);
        else
            convert_one(j, &j->todo[i]);
    }
    __atomic_fetch_sub(&j->running, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* manifest + list of main/Sounds/<name>.ogg; INST_OK or INST_E_* (err set) */
static int load_list(const inst_ctx *ctx, obbman *m, const obbman_file ***list, int *n) {
    char p[PATH_MAX_];
    *list = NULL;
    *n = 0;
    if (snprintf(p, sizeof(p), "%s%s", ctx->meta_dir ? ctx->meta_dir : "", OBBMAN_FILE) >= (int)sizeof(p))
        return INST_E_MISSING;
    char e[120] = "";
    int r = obbman_load(m, p, e, sizeof(e));
    if (r != INST_OK) {
        seterr(ctx->err, ctx->err_len, STEP ": manifest: %s", e[0] ? e : inst_strerror(r));
        return r;
    }
    const obbman_obb *o = &m->obb[OBB_MAIN];
    const obbman_file **l = malloc(sizeof(*l) * (o->nf ? o->nf : 1));
    if (!l) {
        obbman_free(m);
        return INST_E_NOMEM;
    }
    int k = 0;
    for (uint32_t i = 0; i < o->nf; i++)
        if (sound_name(o->f[i].name))
            l[k++] = &o->f[i];
    if (!k) {
        free(l);
        obbman_free(m);
        seterr(ctx->err, ctx->err_len, STEP ": no main/Sounds/<name>.ogg in the manifest");
        return INST_E_BADINPUT;
    }
    *list = l;
    *n = k;
    return INST_OK;
}

/* ---- names in a folder (one listing instead of one open per sound) --------------------- */

typedef struct {
    char **name;
    int n, cap;
    int ok;       /* the folder could be listed */
} names_t;

static int cmp_name(const void *a, const void *b) { return strcasecmp(*(char *const *)a, *(char *const *)b); }

static void names_free(names_t *s) {
    for (int i = 0; i < s->n; i++)
        free(s->name[i]);
    free(s->name);
    memset(s, 0, sizeof(*s));
}

/* every entry of dir (files and anything else), sorted; ok 0 when the folder cannot be read */
static void names_load(names_t *s, const char *dir) {
    memset(s, 0, sizeof(*s));
    DIR *d = opendir(dir);
    if (!d)
        return;
    s->ok = 1;
    struct dirent *de;
    while ((de = readdir(d))) {
        const char *n = de->d_name;
        if (n[0] == '.' && (!n[1] || (n[1] == '.' && !n[2])))
            continue;
        if (s->n == s->cap) {
            int cap = s->cap ? s->cap * 2 : 512;
            char **p = realloc(s->name, sizeof(*p) * (size_t)cap);
            if (!p) {
                s->ok = 0;
                break;
            }
            s->name = p;
            s->cap = cap;
        }
        size_t l = strlen(n) + 1;
        char *c = malloc(l);
        if (!c) {
            s->ok = 0;
            break;
        }
        memcpy(c, n, l);
        s->name[s->n++] = c;
    }
    closedir(d);
    if (s->n)
        qsort(s->name, (size_t)s->n, sizeof(*s->name), cmp_name);
}

static int names_has(const names_t *s, const char *n) {
    return s->n && bsearch(&n, s->name, (size_t)s->n, sizeof(*s->name), cmp_name) != NULL;
}

/* leftover .tmp files of the side folder (a power cut), then the folder itself if empty */
static void stage_clean(const char *data_dir, int rm_dir) {
    char dir[PATH_MAX_], p[PATH_MAX_];
    snprintf(dir, sizeof(dir), "%s" VSND_STAGE_DIR, data_dir);
    names_t s;
    names_load(&s, dir);
    for (int i = 0; i < s.n; i++) {
        size_t l = strlen(s.name[i]);
        if (l > 4 && !strcasecmp(s.name[i] + l - 4, ".tmp") && stage_path(p, data_dir, s.name[i], ""))
            remove(p);
    }
    int had = s.ok;
    names_free(&s);
    if (rm_dir && had) {
        dir[strlen(dir) - 1] = 0;
        rmdir(dir);
    }
}

int inst_vsnd_missing(const inst_ctx *ctx) {
    obbman m;
    const obbman_file **l;
    int n, miss = 0;
    int r = load_list(ctx, &m, &l, &n);
    if (r != INST_OK)
        return r;
    for (int i = 0; i < n; i++) {
        char dst[PATH_MAX_];
        if (!out_path(dst, ctx->data_dir, sound_name(l[i]->name), "") || !out_ok(dst))
            miss++;
    }
    free(l);
    obbman_free(&m);
    return miss;
}

/* longest source first (ties: manifest order), so no long file is left for the end */
static int cmp_todo(const void *a, const void *b) {
    const todo_t *x = a, *y = b;
    if (x->f->size != y->f->size)
        return x->f->size > y->f->size ? -1 : 1;
    return x->f < y->f ? -1 : x->f > y->f;
}

int inst_vsnd_ex2(const inst_ctx *ctx, inst_progress_fn cb, int threads, const char *only, vsnd_result *res) {
    uint64_t t_start = now_us();
    vsnd_result dummy;
    if (!res)
        res = &dummy;
    memset(res, 0, sizeof(*res));
    obbman m;
    const obbman_file **l;
    int n;
    if (threads < 1)
        threads = 1;
    if (threads > 8)
        threads = 8;
    int r = load_list(ctx, &m, &l, &n);
    if (r != INST_OK)
        return r;
    res->files = (uint32_t)n;
    job *j = calloc(1, sizeof(*j));
    todo_t *todo = calloc((size_t)n, sizeof(*todo));
    names_t have;
    memset(&have, 0, sizeof(have));
    if (!j || !todo) {
        free(j);
        free(todo);
        free(l);
        obbman_free(&m);
        return INST_E_NOMEM;
    }
    j->ctx = ctx;
    j->todo = todo;
    j->legacy = ctx->legacy_io;
    j->mem = j->legacy ? NULL : ctx->mem;
    pthread_mutex_init(&j->lock, NULL);

    char dir[PATH_MAX_];
    snprintf(dir, sizeof(dir), "%svsnd", ctx->data_dir);
    mkdir(dir, 0777);
    struct stat st;
    if (stat(dir, &st) || !S_ISDIR(st.st_mode)) {
        seterr(ctx->err, ctx->err_len, STEP ": cannot create %s", dir);
        r = INST_E_IO;
        goto out;
    }
    /* what is there, from one listing; only listed names are opened for the header check */
    if (!j->legacy) {
        char d2[PATH_MAX_];
        snprintf(d2, sizeof(d2), "%s" VSND_DIR, ctx->data_dir);
        names_load(&have, d2);
    }

    /* keep the files that are already there and valid */
    uint64_t total = 0;
    int k = 0;
    for (int i = 0; i < n; i++) {
        const char *name = sound_name(l[i]->name);
        if (only && strcasecmp(only, name))
            continue;
        char dst[PATH_MAX_];
        if (!out_path(dst, ctx->data_dir, name, "")) {
            seterr(ctx->err, ctx->err_len, STEP ": path too long");
            r = INST_E_IO;
            goto out;
        }
        int absent = have.ok && !names_has(&have, name);
        if (!absent && !ctx->force && out_ok(dst)) {
            res->present++;
            continue;
        }
        todo[k].f = l[i];
        todo[k].dst_absent = absent;
        k++;
        total += l[i]->size;
    }
    j->ntodo = k;
    if (!k) {
        if (cb)
            cb(ctx, STEP, 0, 0);
        r = INST_SKIPPED;
        goto out;
    }
    if (!j->legacy)
        qsort(todo, (size_t)k, sizeof(*todo), cmp_todo);

    r = obbsrc_open(&j->src, &m, ctx->main_obb, ctx->patch_obb);
    if (r != INST_OK) {
        seterr(ctx->err, ctx->err_len, STEP ": OBB %s", r == INST_E_VERSION ? "has the wrong size" : "not found");
        goto out;
    }

    /* the side folder for the .tmp files (leftovers of a power cut removed first) */
    if (!j->legacy) {
        char sd[PATH_MAX_];
        snprintf(sd, sizeof(sd), "%s" VSND_STAGE_DIR, ctx->data_dir);
        sd[strlen(sd) - 1] = 0;
        mkdir(sd, 0777);
        j->stage = !stat(sd, &st) && S_ISDIR(st.st_mode);
        if (j->stage)
            stage_clean(ctx->data_dir, 0);
    }

    if (threads > k)
        threads = k;
    pthread_t th[8];
    int started = 0;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, WORKER_STACK);
    j->running = threads;
    for (int t = 0; t < threads; t++) {
        if (pthread_create(&th[t], &attr, worker, j)) {
            __atomic_fetch_sub(&j->running, threads - t, __ATOMIC_RELEASE);
            break;
        }
        started++;
    }
    pthread_attr_destroy(&attr);
    if (!started) {
        j->running = 1;
        worker(j); /* no threads: convert here, without progress reports in between */
    }
    res->threads = started ? started : 1;
    int cancelled = 0;
    while (__atomic_load_n(&j->running, __ATOMIC_ACQUIRE) > 0) {
        if (cb && !cancelled && cb(ctx, STEP, __atomic_load_n(&j->done_bytes, __ATOMIC_RELAXED), total)) {
            cancelled = 1;
            pthread_mutex_lock(&j->lock);
            if (!j->err) {
                j->err = INST_E_CANCEL;
                snprintf(j->errmsg, sizeof(j->errmsg), STEP ": cancelled");
            }
            j->stop = 1;
            pthread_mutex_unlock(&j->lock);
        }
        nap_ms(50);
    }
    for (int t = 0; t < started; t++)
        pthread_join(th[t], NULL);
    obbsrc_close(&j->src);
    if (j->stage)
        stage_clean(ctx->data_dir, 1);
    if (j->err) {
        seterr(ctx->err, ctx->err_len, "%s", j->errmsg);
        r = j->err;
    } else {
        if (cb)
            cb(ctx, STEP, total, total);
        r = INST_OK;
    }
    res->bytes_in = total;
out:
    res->staged = j->stage;
    res->fallback = j->samedir;
    snprintf(res->fallback_why, sizeof(res->fallback_why), "%s", j->samedir_why);
    res->converted = j->converted;
    res->in_mem = j->in_mem;
    res->mem_bytes = j->mem_bytes;
    res->bytes_out = j->bytes_out;
    res->us_convert = j->us_convert;
    res->us_decode = j->us_decode;
    res->us_read = j->us_read;
    res->us_file = j->us_file;
    res->ms = (uint32_t)((now_us() - t_start) / 1000);
    names_free(&have);
    pthread_mutex_destroy(&j->lock);
    free(j);
    free(todo);
    free(l);
    obbman_free(&m);
    return r;
}

int inst_vsnd_ex(const inst_ctx *ctx, inst_progress_fn cb, int threads, const char *only) {
    return inst_vsnd_ex2(ctx, cb, threads, only, NULL);
}

int inst_vsnd(const inst_ctx *ctx, inst_progress_fn cb) {
    return inst_vsnd_ex2(ctx, cb, ctx->legacy_io ? 3 : VSND_THREADS, NULL, NULL);
}
