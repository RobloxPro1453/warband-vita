/* vmus.c - installer step "vmus", see vmus.h. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>
#include <time.h>
#include <sys/types.h>
#include <sys/stat.h>
#ifdef __vita__
#include <psp2/kernel/processmgr.h>
#endif

#include "inst.h"
#include "obbman.h"
#include "audconv.h"
#include "vmus.h"

#ifndef O_BINARY
#define O_BINARY 0
#endif

#define VMUS_SRC_DIR "main/music/"
#define VMUS_MUSIC_TXT_PATCH "patch/Modules/Native/music.txt"
#define VMUS_MUSIC_TXT_MAIN "main/Modules/Native/music.txt"
#define VMUS_WBUF (512u << 10) /* output write size (ctx->legacy_io: 256 KB) */
#define VMUS_WBUF_C44 (256u << 10)
#define VMUS_RBUF (256u << 10) /* source read size (legacy_io: audconv's 32 KB reads go to the card) */
#define VMUS_MAX_THREADS 4
#define VMUS_STACK (256u << 10) /* libvorbis uses alloca */
#define VMUS_PATH 320
#define VMUS_TAIL 8192u
#define OGG_PAGE_MAX 65307u /* 27 + 255 + 255 * 255 */

__attribute__((format(printf, 3, 4))) static void seterr(char *err, size_t len, const char *fmt, ...) {
    if (err && len) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, len, fmt, ap);
        va_end(ap);
    }
}

static uint32_t now_ms(void) {
#ifdef __vita__
    return (uint32_t)(sceKernelGetProcessTimeWide() / 1000);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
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

static int join(char *dst, size_t n, const char *a, const char *b, const char *c) {
    int r = snprintf(dst, n, "%s%s%s", a, b, c ? c : "");
    return r > 0 && (size_t)r < n ? 0 : -1;
}

static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

/* ---- expected length without decoding ------------------------------------------------------ */

static uint64_t gcd_u64(uint64_t a, uint64_t b) {
    while (b) {
        uint64_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}

/* audconv's resampler (libswresample): with exact rational phases (out_rate / gcd <= 1024) the
 * window of output k starts at floor(k * in / out) - (L - 1) / 2 (input mirrored before 0).
 * Without flushing, an output is made when its window fits in the input. The flush mirrors
 * (min(R, L) + 1) / 2 more samples after the end, R = samples from the next window start on, and
 * the outputs whose windows fit then are made too. */
uint64_t vmus_out_frames(uint64_t N, int in_rate, int out_rate) {
    if (in_rate <= 0 || out_rate <= 0)
        return 0;
    if (in_rate == out_rate)
        return N;
    uint64_t in = (uint64_t)in_rate, out = (uint64_t)out_rate;
    if (out / gcd_u64(in, out) > 1024)
        return 0; /* inexact phases (linear interpolation): not modelled here */
    aud_rs *rs = aud_rs_new(in_rate, out_rate, 1);
    if (!rs)
        return 0;
    int taps = 0;
    aud_rs_info(rs, &taps, NULL);
    aud_rs_free(rs);
    int64_t L = taps, half = (L - 1) / 2, n = (int64_t)N;
    if (n < L + 1)
        return 0; /* audconv.c: ffmpeg's handling of such short inputs is not modelled */
    /* first k whose window start floor(k*in/out) - half exceeds n - L */
    int64_t T = n - L + half + 1;
    int64_t k_next = T <= 0 ? 0 : (int64_t)(((uint64_t)T * out + in - 1) / in);
    int64_t s_next = (int64_t)((uint64_t)k_next * in / out) - half;
    int64_t R = n - s_next;
    int64_t refl = ((R < L ? R : L) + 1) / 2;
    /* outputs with floor(k*in/out) - half + L <= n + refl */
    int64_t U = n + refl - L + half;
    if (U < 0)
        return 0;
    return ((uint64_t)(U + 1) * out + in - 1) / in;
}

/* Channels, rate (Vorbis identification header on the first page) and the last granule position
 * (= decoded frames for these single-stream files) of an .ogg in the OBB. INST_OK / BADINPUT / IO. */
static int ogg_probe(const obbsrc *src, const obbman_file *f, int *ch, int *rate, uint64_t *frames) {
    uint8_t h[64];
    if (f->size < 64 || obbsrc_read(src, f, 0, h, sizeof(h)) != (int)sizeof(h))
        return INST_E_IO;
    if (memcmp(h, "OggS", 4) || h[4] != 0)
        return INST_E_BADINPUT;
    uint32_t p = 27u + h[26];
    if (p + 16 > sizeof(h) || memcmp(h + p, "\x01vorbis", 7))
        return INST_E_BADINPUT;
    *ch = h[p + 11];
    *rate = (int)rd32(h + p + 12);
    /* last page: an "OggS" whose page ends exactly at the end of the file */
    uint32_t want = f->size < VMUS_TAIL ? f->size : VMUS_TAIL;
    for (;;) {
        uint8_t *b = malloc(want);
        if (!b)
            return INST_E_NOMEM;
        uint32_t base = f->size - want;
        if (obbsrc_read(src, f, base, b, want) != (int)want) {
            free(b);
            return INST_E_IO;
        }
        for (int64_t i = (int64_t)want - 27; i >= 0; i--) {
            const uint8_t *q = b + i;
            if (q[0] != 'O' || q[1] != 'g' || q[2] != 'g' || q[3] != 'S' || q[4] != 0)
                continue;
            uint32_t ns = q[26], len = 27 + ns;
            if ((uint64_t)i + len > want)
                continue;
            for (uint32_t s = 0; s < ns; s++)
                len += q[27 + s];
            if ((uint64_t)i + len != want)
                continue;
            uint64_t g = 0;
            for (int k = 7; k >= 0; k--)
                g = g << 8 | q[6 + k];
            free(b);
            if (g == ~(uint64_t)0)
                return INST_E_BADINPUT;
            *frames = g;
            return INST_OK;
        }
        free(b);
        if (want == f->size || want >= OGG_PAGE_MAX + 27)
            return INST_E_BADINPUT;
        want = f->size < OGG_PAGE_MAX + 27 ? f->size : OGG_PAGE_MAX + 27;
    }
}

/* ---- track list ---------------------------------------------------------------------------- */

typedef struct {
    const obbman_file *f;
    const char *name;       /* basename, as in the OBB (the output name) */
    int in_ch, in_rate;
    uint64_t in_frames;     /* expected (last granule) */
    uint32_t out_frames;
    uint32_t out_size;
    int present;
} track;

static int add_track(track *t, uint32_t *n, uint32_t cap, const obbman_file *f) {
    for (uint32_t i = 0; i < *n; i++)
        if (t[i].f == f)
            return 0;
    if (*n >= cap)
        return -1;
    memset(&t[*n], 0, sizeof(t[0]));
    t[*n].f = f;
    t[*n].name = f->name + strlen(VMUS_SRC_DIR);
    (*n)++;
    return 0;
}

/* Title, then music.txt order, then the rest of main/music/<name>.ogg in manifest order. */
static int list_tracks(const obbsrc *src, const obbman *m, unsigned flags, track **out, uint32_t *nout) {
    const obbman_obb *o = &m->obb[OBB_MAIN];
    size_t dl = strlen(VMUS_SRC_DIR);
    uint32_t cap = 0;
    for (uint32_t i = 0; i < o->nf; i++) {
        const char *nm = o->f[i].name;
        size_t l = strlen(nm);
        if (!strncasecmp(nm, VMUS_SRC_DIR, dl) && !strchr(nm + dl, '/') && l > dl + 4 && !strcasecmp(nm + l - 4, ".ogg"))
            cap++;
    }
    track *t = calloc(cap ? cap : 1, sizeof(*t));
    if (!t)
        return INST_E_NOMEM;
    uint32_t n = 0;
    const obbman_file *title = obbman_find(m, VMUS_SRC_DIR VMUS_TITLE);
    if (title && add_track(t, &n, cap, title)) {
        free(t);
        return INST_E_BADINPUT;
    }
    if (!(flags & VMUS_TITLE_ONLY)) {
        const obbman_file *mt = obbman_find(m, VMUS_MUSIC_TXT_PATCH);
        if (!mt)
            mt = obbman_find(m, VMUS_MUSIC_TXT_MAIN);
        char *txt = NULL;
        if (mt) {
            int rc = obbsrc_load(src, mt, (void **)&txt);
            if (rc != INST_OK) {
                free(t);
                return rc;
            }
        }
        /* "74\nname flags flags\n...": the first token of every line after the first */
        char *p = txt ? strchr(txt, '\n') : NULL;
        while (p && *p) {
            while (*p == '\n' || *p == '\r' || *p == ' ' || *p == '\t')
                p++;
            char *e = p;
            while (*e && *e != ' ' && *e != '\t' && *e != '\r' && *e != '\n')
                e++;
            char c = *e;
            *e = 0;
            char path[VMUS_PATH];
            if (*p && !join(path, sizeof(path), VMUS_SRC_DIR, p, NULL)) {
                const obbman_file *f = obbman_find(m, path);
                if (f && add_track(t, &n, cap, f)) {
                    free(txt);
                    free(t);
                    return INST_E_BADINPUT;
                }
            }
            *e = c;
            p = strchr(e, '\n');
        }
        free(txt);
        for (uint32_t i = 0; i < o->nf; i++) {
            const char *nm = o->f[i].name;
            size_t l = strlen(nm);
            if (!strncasecmp(nm, VMUS_SRC_DIR, dl) && !strchr(nm + dl, '/') && l > dl + 4 &&
                !strcasecmp(nm + l - 4, ".ogg") && add_track(t, &n, cap, &o->f[i])) {
                free(t);
                return INST_E_BADINPUT;
            }
        }
    }
    *out = t;
    *nout = n;
    return INST_OK;
}

/* 1 if path holds a complete file of exactly the expected header and size */
static int out_present(const char *path, const track *t) {
    struct stat st;
    if (stat(path, &st) || (uint64_t)st.st_size != t->out_size)
        return 0;
    int fd = open(path, O_RDONLY | O_BINARY);
    if (fd < 0)
        return 0;
    uint8_t h[AUD_HDR_SIZE];
    int ok = inst_pread_all(fd, h, AUD_HDR_SIZE, 0) == INST_OK;
    close(fd);
    uint32_t n = 0;
    return ok && aud_wav_check(h, (uint64_t)st.st_size, VMUS_OUT_CH, VMUS_OUT_RATE, &n) && n == t->out_frames;
}

/* ---- workers ------------------------------------------------------------------------------- */

typedef struct shared shared;

typedef struct {
    shared *sh;
    int wid;
    int fd;
    uint8_t *buf;
    uint32_t fill, wcap;      /* wcap: flush size (512 KB, legacy_io 256 KB) */
    uint64_t written;
    obbstream st;
    uint8_t *rbuf;            /* VMUS_RBUF read-ahead of the source (NULL: legacy_io, direct reads) */
    uint32_t rpos, rlen;
    uint64_t us_read, us_write; /* time in source reads and card writes */
} worker;

struct shared {
    const inst_ctx *ctx;
    inst_progress_fn cb;
    const obbsrc *src;
    track *t;
    uint32_t *order;          /* track indices, longest first */
    uint32_t nt, next;
    unsigned flags;
    pthread_mutex_t mtx;
    pthread_cond_t cv;
    int running;              /* workers 1.. still running */
    volatile int stop;        /* error or cancel: all workers stop */
    int rc;                   /* first error */
    char failed[64];
    char err[200];
    uint64_t total, done;     /* output bytes to write / written */
    uint32_t converted;
    uint64_t in_frames, out_frames;
    uint32_t halfrate;        /* statistics (sums over the workers) */
    uint64_t us_convert, us_decode, us_read, us_write, vf_words, vf_slow;
};

static void fail(shared *sh, int rc, const char *track, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static void fail(shared *sh, int rc, const char *track, const char *fmt, ...) {
    pthread_mutex_lock(&sh->mtx);
    if (!sh->rc) {
        sh->rc = rc;
        snprintf(sh->failed, sizeof(sh->failed), "%s", track ? track : "");
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(sh->err, sizeof(sh->err), fmt, ap);
        va_end(ap);
    }
    sh->stop = 1;
    pthread_cond_broadcast(&sh->cv);
    pthread_mutex_unlock(&sh->mtx);
}

/* progress from worker 0 = the calling thread only */
static void report(shared *sh) {
    if (!sh->cb)
        return;
    pthread_mutex_lock(&sh->mtx);
    uint64_t d = sh->done, t = sh->total;
    pthread_mutex_unlock(&sh->mtx);
    if (sh->cb(sh->ctx, VMUS_STEP, d, t))
        fail(sh, INST_E_CANCEL, NULL, "cancelled");
}

static int flush_buf(worker *w) {
    uint32_t off = 0;
    uint64_t t0 = now_us();
    while (off < w->fill) {
        ssize_t r = write(w->fd, w->buf + off, w->fill - off);
        if (r <= 0)
            return -1;
        off += (uint32_t)r;
    }
    w->us_write += now_us() - t0;
    shared *sh = w->sh;
    pthread_mutex_lock(&sh->mtx);
    sh->done += w->fill;
    pthread_cond_broadcast(&sh->cv);
    pthread_mutex_unlock(&sh->mtx);
    w->written += w->fill;
    w->fill = 0;
    if (w->wid == 0)
        report(sh);
    return 0;
}

static int sink_write(void *u, const void *buf, uint32_t n) {
    worker *w = u;
    const uint8_t *p = buf;
    while (n) {
        uint32_t take = w->wcap - w->fill;
        if (take > n)
            take = n;
        memcpy(w->buf + w->fill, p, take);
        w->fill += take;
        p += take;
        n -= take;
        if (w->fill == w->wcap && flush_buf(w))
            return -1;
    }
    return w->sh->stop ? -1 : 0;
}

static int sink_header(void *u, const uint8_t *hdr) {
    worker *w = u;
    if (w->written == 0 && w->fill >= AUD_HDR_SIZE) { /* still in the buffer */
        memcpy(w->buf, hdr, AUD_HDR_SIZE);
        return flush_buf(w);
    }
    if (flush_buf(w))
        return -1;
    uint64_t t0 = now_us();
    int r = pwrite(w->fd, hdr, AUD_HDR_SIZE, 0) == AUD_HDR_SIZE ? 0 : -1;
    w->us_write += now_us() - t0;
    return r;
}

static int src_read(void *u, void *buf, uint32_t n) {
    worker *w = u;
    if (!w->rbuf) { /* every request is a card read */
        uint64_t t0 = now_us();
        int r = obbstream_read(&w->st, buf, n);
        w->us_read += now_us() - t0;
        return r;
    }
    /* one card read per VMUS_RBUF (the same bytes in the same order, CRC32 included) */
    if (w->rpos == w->rlen) {
        uint64_t t0 = now_us();
        int r = obbstream_read(&w->st, w->rbuf, VMUS_RBUF);
        w->us_read += now_us() - t0;
        if (r <= 0)
            return r;
        w->rpos = 0;
        w->rlen = (uint32_t)r;
    }
    uint32_t k = w->rlen - w->rpos < n ? w->rlen - w->rpos : n;
    memcpy(buf, w->rbuf + w->rpos, k);
    w->rpos += k;
    return (int)k;
}

static int aud_to_inst(int a) {
    switch (a) {
    case AUD_OK: return INST_OK;
    case AUD_E_IO: return INST_E_IO;
    case AUD_E_NOMEM: return INST_E_NOMEM;
    case AUD_E_CANCEL: return INST_E_CANCEL;
    default: return INST_E_BADINPUT;
    }
}

static void convert_track(worker *w, track *t) {
    shared *sh = w->sh;
    const inst_ctx *ctx = sh->ctx;
    char out[VMUS_PATH], tmp[VMUS_PATH];
    if (join(out, sizeof(out), ctx->data_dir, VMUS_DIR, t->name) || join(tmp, sizeof(tmp), out, ".tmp", NULL)) {
        fail(sh, INST_E_IO, t->name, "vmus: path too long for %s", t->name);
        return;
    }
    w->fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0666);
    if (w->fd < 0) {
        fail(sh, INST_E_IO, t->name, "vmus: cannot create %s", tmp);
        return;
    }
    w->fill = 0;
    w->written = 0;
    w->rpos = w->rlen = 0;
    obbstream_init(&w->st, sh->src, t->f);
    aud_sink sink = { sink_write, sink_header, w };
    aud_info info;
    memset(&info, 0, sizeof(info));
    aud_opts opt;
    memset(&opt, 0, sizeof(opt));
    if (!(sh->flags & VMUS_FULLRATE)) {
        opt.flags |= AUD_F_HALFRATE;
        opt.want_frames = t->out_frames; /* the full-rate (swr) length: same file size and header */
    }
    if (sh->flags & VMUS_NOFAST)
        opt.flags |= AUD_F_NOFAST;
    uint64_t r0 = w->us_read, w0 = w->us_write;
    int a = aud_ogg_to_ima_wav_ex(src_read, w, VMUS_OUT_CH, VMUS_OUT_RATE, &sink, &sh->stop, &info, &opt);
    int rc = aud_to_inst(a);
    if (a == AUD_E_IO && sh->stop)
        rc = INST_E_CANCEL; /* our sink refused because another worker failed */
    if (rc == INST_OK) {
        int v = obbstream_verify(&w->st);
        if (v != INST_OK) {
            rc = v;
            fail(sh, rc, t->name, "vmus: %s%s is damaged in the OBB (CRC32 mismatch)", VMUS_SRC_DIR, t->name);
        } else if (info.out_frames != t->out_frames || w->written != t->out_size) {
            rc = INST_E_VERIFY;
            fail(sh, rc, t->name, "vmus: %s: %llu frames / %llu B, expected %u / %u", t->name,
                 (unsigned long long)info.out_frames, (unsigned long long)w->written, t->out_frames, t->out_size);
        }
    } else if (rc != INST_E_CANCEL) {
        fail(sh, rc, t->name, "vmus: %s%s: %s", VMUS_SRC_DIR, t->name,
             a == AUD_E_IO ? "write error (card full?)" : a == AUD_E_FORMAT ? "unsupported audio format"
                                                         : "not a valid Ogg Vorbis file");
    }
    if (close(w->fd) && rc == INST_OK) {
        rc = INST_E_IO;
        fail(sh, rc, t->name, "vmus: write error on %s", tmp);
    }
    w->fd = -1;
    if (rc == INST_OK) {
        struct stat st;
        if (!stat(out, &st))
            remove(out); /* our own old output (wrong length or damaged); rename does not replace */
        if (rename(tmp, out)) {
            rc = INST_E_IO;
            fail(sh, rc, t->name, "vmus: cannot rename %s", tmp);
        }
    }
    if (rc != INST_OK) {
        remove(tmp);
        return;
    }
    pthread_mutex_lock(&sh->mtx);
    sh->converted++;
    sh->in_frames += info.in_frames;
    sh->out_frames += info.out_frames;
    sh->halfrate += info.halfrate ? 1u : 0u;
    sh->us_convert += info.us_total;
    sh->us_decode += info.us_decode;
    sh->us_read += w->us_read - r0;
    sh->us_write += w->us_write - w0;
    sh->vf_words += info.vf_words;
    sh->vf_slow += info.vf_slow;
    pthread_mutex_unlock(&sh->mtx);
}

static void worker_loop(worker *w) {
    shared *sh = w->sh;
    for (;;) {
        pthread_mutex_lock(&sh->mtx);
        uint32_t k = sh->next;
        while (k < sh->nt && sh->t[sh->order[k]].present)
            k++;
        sh->next = k + 1;
        int stop = sh->stop;
        pthread_mutex_unlock(&sh->mtx);
        if (stop || k >= sh->nt)
            return;
        convert_track(w, &sh->t[sh->order[k]]);
    }
}

static void *worker_main(void *u) {
    worker *w = u;
    worker_loop(w);
    shared *sh = w->sh;
    pthread_mutex_lock(&sh->mtx);
    sh->running--;
    pthread_cond_broadcast(&sh->cv);
    pthread_mutex_unlock(&sh->mtx);
    return NULL;
}

/* ---- step ---------------------------------------------------------------------------------- */

int inst_vmus(const inst_ctx *ctx, inst_progress_fn cb) { return inst_vmus_ex(ctx, cb, NULL, 0, 0, NULL); }

int inst_vmus_ex(const inst_ctx *ctx, inst_progress_fn cb, const obbman *m, int nthreads, unsigned flags,
                 vmus_result *res) {
    uint32_t t0 = now_ms();
    vmus_result dummy;
    if (!res)
        res = &dummy;
    memset(res, 0, sizeof(*res));
    if (nthreads <= 0)
        nthreads = 3;
    if (nthreads > VMUS_MAX_THREADS)
        nthreads = VMUS_MAX_THREADS;

    obbman own;
    int rc;
    if (!m) {
        char mp[VMUS_PATH];
        if (!ctx->meta_dir || join(mp, sizeof(mp), ctx->meta_dir, OBBMAN_FILE, NULL))
            return INST_E_MISSING;
        if ((rc = obbman_load(&own, mp, ctx->err, ctx->err_len)) != INST_OK)
            return rc;
        m = &own;
    }
    obbsrc src;
    track *t = NULL;
    uint32_t nt = 0;
    if ((rc = obbsrc_open(&src, m, ctx->main_obb, ctx->patch_obb)) != INST_OK) {
        seterr(ctx->err, ctx->err_len, "vmus: cannot open the OBBs (%s)", inst_strerror(rc));
        goto done_nosrc;
    }
    if ((rc = list_tracks(&src, m, flags, &t, &nt)) != INST_OK) {
        seterr(ctx->err, ctx->err_len, "vmus: cannot read the music list (%s)", inst_strerror(rc));
        goto done;
    }
    if (!nt) {
        rc = INST_E_MISSING;
        seterr(ctx->err, ctx->err_len, "vmus: no %s*.ogg in the OBB manifest", VMUS_SRC_DIR);
        goto done;
    }

    /* expected lengths, and what is already there */
    char dir[VMUS_PATH];
    if (join(dir, sizeof(dir), ctx->data_dir, VMUS_DIR, NULL)) {
        rc = INST_E_IO;
        goto done;
    }
    uint64_t total = 0;
    uint32_t todo = 0;
    for (uint32_t i = 0; i < nt; i++) {
        track *k = &t[i];
        rc = ogg_probe(&src, k->f, &k->in_ch, &k->in_rate, &k->in_frames);
        uint64_t of = rc == INST_OK && k->in_ch >= 1 && k->in_ch <= 2
                          ? vmus_out_frames(k->in_frames, k->in_rate, VMUS_OUT_RATE) : 0;
        if (rc == INST_OK && (!of || of > 0x7fff0000u))
            rc = INST_E_BADINPUT;
        if (rc != INST_OK) {
            seterr(ctx->err, ctx->err_len, "vmus: %s: not a supported Ogg Vorbis file (%s)", k->f->name, inst_strerror(rc));
            snprintf(res->failed, sizeof(res->failed), "%s", k->name);
            goto done;
        }
        k->out_frames = (uint32_t)of;
        k->out_size = AUD_HDR_SIZE + aud_ima_data_size(VMUS_OUT_CH, k->out_frames);
        char path[VMUS_PATH];
        if (join(path, sizeof(path), dir, k->name, NULL)) {
            rc = INST_E_IO;
            goto done;
        }
        k->present = !ctx->force && out_present(path, k);
        res->bytes_total += k->out_size;
        if (k->present)
            res->present++;
        else {
            todo++;
            total += k->out_size;
        }
    }
    res->tracks = nt;
    res->todo = todo;
    if (!todo) {
        rc = INST_SKIPPED;
        goto done;
    }
    if (flags & VMUS_CHECKONLY) {
        rc = INST_E_MISSING;
        goto done;
    }
    struct stat st;
    char dirn[VMUS_PATH]; /* without the trailing '/' for stat/mkdir */
    snprintf(dirn, sizeof(dirn), "%s", dir);
    dirn[strlen(dirn) - 1] = 0;
    if (stat(dirn, &st) && mkdir(dirn, 0777) && stat(dirn, &st)) {
        rc = INST_E_IO;
        seterr(ctx->err, ctx->err_len, "vmus: cannot create %s", dirn);
        goto done;
    }

    /* longest first (stable), so the last minutes do not wait for one long track on one core */
    uint32_t *order = malloc(sizeof(*order) * nt);
    if (!order) {
        rc = INST_E_NOMEM;
        goto done;
    }
    for (uint32_t i = 0; i < nt; i++) {
        uint32_t j = i;
        while (j > 0 && t[order[j - 1]].out_frames < t[i].out_frames) {
            order[j] = order[j - 1];
            j--;
        }
        order[j] = i;
    }
    shared sh;
    memset(&sh, 0, sizeof(sh));
    sh.ctx = ctx;
    sh.cb = cb;
    sh.src = &src;
    sh.t = t;
    sh.order = order;
    sh.nt = nt;
    sh.flags = flags;
    sh.total = total;
    pthread_mutex_init(&sh.mtx, NULL);
    pthread_cond_init(&sh.cv, NULL);
    if ((uint32_t)nthreads > todo)
        nthreads = (int)todo;
    worker w[VMUS_MAX_THREADS];
    pthread_t th[VMUS_MAX_THREADS];
    int started = 0;
    memset(w, 0, sizeof(w));
    for (int i = 0; i < nthreads; i++) {
        w[i].sh = &sh;
        w[i].wid = i;
        w[i].fd = -1;
        w[i].wcap = ctx->legacy_io ? VMUS_WBUF_C44 : VMUS_WBUF;
        if (!(w[i].buf = malloc(w[i].wcap)) || (!ctx->legacy_io && !(w[i].rbuf = malloc(VMUS_RBUF)))) {
            free(w[i].buf);
            w[i].buf = NULL;
            nthreads = i;
            break;
        }
    }
    if (!nthreads) {
        rc = INST_E_NOMEM;
        goto threads_done;
    }
    report(&sh);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, VMUS_STACK);
    for (int i = 1; i < nthreads; i++) {
        pthread_mutex_lock(&sh.mtx);
        sh.running++;
        pthread_mutex_unlock(&sh.mtx);
        if (pthread_create(&th[i], &attr, worker_main, &w[i])) {
            pthread_mutex_lock(&sh.mtx);
            sh.running--;
            pthread_mutex_unlock(&sh.mtx);
            break; /* fewer workers */
        }
        started = i;
    }
    pthread_attr_destroy(&attr);
    worker_loop(&w[0]);
    /* the calling thread reports progress until the other workers are done */
    pthread_mutex_lock(&sh.mtx);
    while (sh.running > 0) {
        uint64_t d = sh.done;
        pthread_mutex_unlock(&sh.mtx);
        report(&sh);
        pthread_mutex_lock(&sh.mtx);
        if (sh.running > 0 && sh.done == d)
            pthread_cond_wait(&sh.cv, &sh.mtx);
    }
    pthread_mutex_unlock(&sh.mtx);
    for (int i = 1; i <= started; i++)
        pthread_join(th[i], NULL);
    if (!sh.rc)
        report(&sh);
    rc = sh.rc ? sh.rc : sh.converted ? INST_OK : INST_SKIPPED;
    if (sh.rc) {
        seterr(ctx->err, ctx->err_len, "%s", sh.err);
        snprintf(res->failed, sizeof(res->failed), "%s", sh.failed);
    }
    res->converted = sh.converted;
    res->bytes_written = sh.done;
    res->in_frames = sh.in_frames;
    res->out_frames = sh.out_frames;
    res->threads = started + 1;
    res->halfrate = sh.halfrate;
    res->us_convert = sh.us_convert;
    res->us_decode = sh.us_decode;
    res->us_read = sh.us_read;
    res->us_write = sh.us_write;
    res->vf_words = sh.vf_words;
    res->vf_slow = sh.vf_slow;
threads_done:
    for (int i = 0; i < VMUS_MAX_THREADS; i++) {
        free(w[i].buf);
        free(w[i].rbuf);
    }
    free(order);
    pthread_cond_destroy(&sh.cv);
    pthread_mutex_destroy(&sh.mtx);
done:
    obbsrc_close(&src);
done_nosrc:
    free(t);
    if (m == &own)
        obbman_free(&own);
    res->ms = now_ms() - t0;
    return rc;
}
