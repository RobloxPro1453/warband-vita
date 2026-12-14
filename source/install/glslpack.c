/* install/glslpack.c - see glslpack.h. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <zlib.h>

#include "inst.h"
#include "obbman.h"
#include "glslpack.h"

#ifndef O_BINARY
#define O_BINARY 0
#endif

#define STEP GLSLPACK_STEP
#define PREFIX "patch/GLShadersOptimized/"
#define PATH_MAX_ 320
#define RUN_MAX (256u << 10) /* one coalesced read */
#define GAP_MAX (64u << 10)  /* largest hole read through instead of starting a new pread */
#define WBUF_SIZE (64u << 10)

__attribute__((format(printf, 3, 4))) static void seterr(char *err, size_t len, const char *fmt, ...) {
    if (err && len) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, len, fmt, ap);
        va_end(ap);
    }
}

typedef struct {
    const obbman_file *f;
    const char *name;  /* basename, points into the manifest */
    uint32_t nl;       /* strlen(name) */
    uint32_t at;       /* offset of the raw file in the text arena */
    uint32_t tl;       /* text length after the NUL cut */
} ent;

static int cmp_off(const void *a, const void *b) {
    uint32_t x = ((const ent *)a)->f->off, y = ((const ent *)b)->f->off;
    return x < y ? -1 : x > y;
}
static int cmp_name(const void *a, const void *b) { /* Python str order of UTF-8 names = byte order */
    return strcmp(((const ent *)a)->name, ((const ent *)b)->name);
}

static int is_glsl(const char *n, size_t l) { return l >= 5 && !strcasecmp(n + l - 5, ".glsl"); }

/* The run starting at e[i] (sorted by offset, size > 0): files [i, *j) in [*start, *end) of the OBB.
 * A single file larger than RUN_MAX is its own run (read straight into the arena). */
static void next_run(const ent *e, uint32_t n, uint32_t i, uint32_t *j, uint32_t *start, uint32_t *end) {
    uint32_t s = e[i].f->off, t = s + e[i].f->size, k = i + 1;
    if (t - s <= RUN_MAX)
        for (; k < n; k++) {
            uint32_t o = e[k].f->off, z = o + e[k].f->size;
            if (o < t || o - t > GAP_MAX || z - s > RUN_MAX)
                break;
            t = z;
        }
    *j = k;
    *start = s;
    *end = t;
}

typedef struct {
    int fd;
    uint8_t *buf;
    uint32_t n, total;
    uLong crc;
    const inst_ctx *ctx;
    inst_progress_fn cb;
    uint64_t base, all;
    int err; /* INST_E_IO / INST_E_CANCEL once failed */
} writer;

static void w_flush(writer *w) {
    if (w->err || !w->n)
        return;
    for (uint32_t p = 0; p < w->n;) {
        ssize_t r = write(w->fd, w->buf + p, w->n - p);
        if (r <= 0) {
            w->err = INST_E_IO;
            return;
        }
        p += (uint32_t)r;
    }
    w->crc = crc32(w->crc, w->buf, w->n);
    w->total += w->n;
    w->n = 0;
    if (w->cb && w->cb(w->ctx, STEP, w->base + w->total, w->all))
        w->err = INST_E_CANCEL;
}
static void w_put(writer *w, const void *p, uint32_t n) {
    const uint8_t *s = p;
    while (n && !w->err) {
        uint32_t k = WBUF_SIZE - w->n < n ? WBUF_SIZE - w->n : n;
        memcpy(w->buf + w->n, s, k);
        w->n += k;
        s += k;
        n -= k;
        if (w->n == WBUF_SIZE)
            w_flush(w);
    }
}
static void w_u16(writer *w, uint32_t v) {
    uint8_t b[2] = { (uint8_t)v, (uint8_t)(v >> 8) };
    w_put(w, b, 2);
}
static void w_u32(writer *w, uint32_t v) {
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    w_put(w, b, 4);
}

/* 1: path holds the expected pack (size and CRC32), 0: missing, other, damaged or unreadable */
static int existing_ok(const char *path, uint8_t *buf, inst_glslpack_info *info) {
    int fd = open(path, O_RDONLY | O_BINARY);
    if (fd < 0)
        return 0;
    struct stat st;
    int ok = 0;
    uint32_t c = 0;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && (uint64_t)st.st_size == GLSLPACK_SIZE) {
        int r = inst_crc_range(fd, 0, GLSLPACK_SIZE, &c, buf, RUN_MAX, NULL, NULL);
        info->read_bytes = GLSLPACK_SIZE;
        ok = r == INST_OK && c == GLSLPACK_CRC32; /* a read error: treat as damaged and rebuild */
        if (ok) {
            info->total = GLSLPACK_SIZE;
            info->crc = c;
        }
    }
    close(fd);
    return ok;
}

int inst_glslpack_ex(const inst_ctx *ctx, inst_progress_fn cb, inst_glslpack_info *info) {
    inst_glslpack_info dummy;
    if (!info)
        info = &dummy;
    memset(info, 0, sizeof(*info));
    char path[PATH_MAX_], out[PATH_MAX_], tmp[PATH_MAX_];
    obbman om;
    obbsrc src = { NULL, { -1, -1 } };
    ent *e = NULL;
    uint8_t *arena = NULL, *rbuf = NULL, *wbuf = NULL;
    int fd = -1, r;
    memset(&om, 0, sizeof(om));

    if (snprintf(out, sizeof(out), "%s" GLSLPACK_FILE, ctx->data_dir) >= (int)sizeof(out) ||
        snprintf(tmp, sizeof(tmp), "%s" GLSLPACK_FILE ".tmp", ctx->data_dir) >= (int)sizeof(tmp) ||
        snprintf(path, sizeof(path), "%s" OBBMAN_FILE, ctx->meta_dir) >= (int)sizeof(path)) {
        seterr(ctx->err, ctx->err_len, STEP ": path too long");
        return INST_E_IO;
    }
    rbuf = malloc(RUN_MAX);
    wbuf = malloc(WBUF_SIZE);
    if (!rbuf || !wbuf) {
        r = INST_E_NOMEM;
        goto done;
    }
    if (!ctx->force) {
        int x = existing_ok(out, rbuf, info);
        if (x) {
            r = INST_SKIPPED;
            goto done;
        }
        memset(info, 0, sizeof(*info)); /* counters of this build only */
    }
    if ((r = obbman_load(&om, path, ctx->err, ctx->err_len)) != INST_OK)
        goto done;
    if ((r = obbsrc_open(&src, &om, ctx->main_obb, ctx->patch_obb)) != INST_OK) {
        seterr(ctx->err, ctx->err_len, STEP ": %s", r == INST_E_VERSION ? "OBB has the wrong size" : "cannot open the OBBs");
        goto done;
    }

    /* the folder's direct .glsl children; arena slots in manifest order */
    const obbman_obb *po = &om.obb[OBB_PATCH];
    const size_t pl = strlen(PREFIX);
    uint32_t n = 0, arena_len = 0;
    e = malloc(sizeof(*e) * (po->nf ? po->nf : 1));
    if (!e) {
        r = INST_E_NOMEM;
        goto done;
    }
    for (uint32_t i = 0; i < po->nf; i++) {
        const obbman_file *f = &po->f[i];
        if (strncasecmp(f->name, PREFIX, pl))
            continue;
        const char *b = f->name + pl;
        size_t l = strlen(b);
        if (!l || strchr(b, '/') || !is_glsl(b, l))
            continue;
        if (l > 0xFFFF || f->size > (64u << 20) - arena_len) {
            seterr(ctx->err, ctx->err_len, STEP ": %s: name or file too long", f->name);
            r = INST_E_BADINPUT;
            goto done;
        }
        e[n].f = f;
        e[n].name = b;
        e[n].nl = (uint32_t)l;
        e[n].at = arena_len;
        e[n].tl = 0;
        arena_len += f->size;
        n++;
    }
    if (!n) {
        seterr(ctx->err, ctx->err_len, STEP ": no " PREFIX "*.glsl in the OBB index");
        r = INST_E_MISSING;
        goto done;
    }
    arena = malloc(arena_len ? arena_len : 1);
    if (!arena) {
        r = INST_E_NOMEM;
        goto done;
    }

    /* read in offset order, coalesced; 0-byte files (offset 0) need no read */
    qsort(e, n, sizeof(*e), cmp_off);
    uint32_t first = 0;
    while (first < n && !e[first].f->size)
        first++;
    uint64_t read_total = 0;
    for (uint32_t i = first, j, s, t; i < n; i = j) {
        next_run(e, n, i, &j, &s, &t);
        read_total += t - s;
    }
    const uint64_t all = read_total + GLSLPACK_SIZE;
    for (uint32_t i = first, j, s, t; i < n; i = j) {
        next_run(e, n, i, &j, &s, &t);
        int fdw = src.fd[OBB_PATCH];
        if (j == i + 1 && t - s > RUN_MAX)
            r = inst_pread_all(fdw, arena + e[i].at, t - s, s);
        else {
            r = inst_pread_all(fdw, rbuf, t - s, s);
            for (uint32_t k = i; r == INST_OK && k < j; k++)
                memcpy(arena + e[k].at, rbuf + (e[k].f->off - s), e[k].f->size);
        }
        if (r != INST_OK) {
            seterr(ctx->err, ctx->err_len, STEP ": cannot read the patch OBB at %u", (unsigned)s);
            goto done;
        }
        info->reads++;
        info->read_bytes += t - s;
        if (cb && cb(ctx, STEP, info->read_bytes, all)) {
            r = INST_E_CANCEL;
            goto done;
        }
    }
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *d = arena + e[i].at;
        uint32_t sz = e[i].f->size;
        if ((uint32_t)crc32(crc32(0L, Z_NULL, 0), d, sz) != e[i].f->crc) {
            seterr(ctx->err, ctx->err_len, STEP ": %s is damaged in the OBB (CRC32)", e[i].f->name);
            r = INST_E_BADINPUT;
            goto done;
        }
        const uint8_t *z = memchr(d, 0, sz);
        e[i].tl = z ? (uint32_t)(z - d) : sz;
        info->cut += z != NULL;
        info->text_bytes += e[i].tl;
    }

    /* write in name order */
    qsort(e, n, sizeof(*e), cmp_name);
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0666);
    if (fd < 0) {
        seterr(ctx->err, ctx->err_len, STEP ": cannot create %s", tmp);
        r = INST_E_IO;
        goto done;
    }
    writer w = { fd, wbuf, 0, 0, crc32(0L, Z_NULL, 0), ctx, cb, read_total, all, 0 };
    w_put(&w, "GLPK", 4);
    w_u32(&w, 1);
    w_u32(&w, n);
    for (uint32_t i = 0; i < n && !w.err; i++) {
        w_u16(&w, e[i].nl);
        w_put(&w, e[i].name, e[i].nl);
        w_u32(&w, e[i].tl);
        w_put(&w, arena + e[i].at, e[i].tl);
        w_put(&w, "", 1);
    }
    w_flush(&w);
    int cr = close(fd);
    fd = -1;
    r = w.err ? w.err : cr ? INST_E_IO : INST_OK;
    info->files = n;
    info->total = w.total;
    info->crc = (uint32_t)w.crc;
    struct stat st;
    if (r == INST_E_IO)
        seterr(ctx->err, ctx->err_len, STEP ": cannot write %s (card full?)", tmp);
    else if (r == INST_OK && (stat(tmp, &st) || (uint64_t)st.st_size != w.total)) {
        seterr(ctx->err, ctx->err_len, STEP ": %s has the wrong size after writing", tmp);
        r = INST_E_VERIFY;
    } else if (r == INST_OK && (w.total != GLSLPACK_SIZE || info->crc != GLSLPACK_CRC32)) {
        seterr(ctx->err, ctx->err_len, STEP ": written pack %u B CRC32 %08x, expected %u B %08x", (unsigned)w.total,
               (unsigned)info->crc, GLSLPACK_SIZE, GLSLPACK_CRC32);
        r = INST_E_VERIFY;
    }
    if (r == INST_OK) {
        remove(out); /* sceIoRename does not replace */
        if (rename(tmp, out)) {
            seterr(ctx->err, ctx->err_len, STEP ": cannot rename %s", tmp);
            r = INST_E_IO;
        }
    }
    if (r != INST_OK)
        remove(tmp);

done:
    if (fd >= 0)
        close(fd);
    if (src.fd[0] >= 0 || src.fd[1] >= 0)
        obbsrc_close(&src);
    obbman_free(&om);
    free(e);
    free(arena);
    free(rbuf);
    free(wbuf);
    return r;
}

int inst_glslpack(const inst_ctx *ctx, inst_progress_fn cb) { return inst_glslpack_ex(ctx, cb, NULL); }

int inst_glslpack_quick(const inst_ctx *ctx) {
    char path[PATH_MAX_];
    if (snprintf(path, sizeof(path), "%s" GLSLPACK_FILE, ctx->data_dir) >= (int)sizeof(path))
        return 0;
    int fd = open(path, O_RDONLY | O_BINARY);
    if (fd < 0)
        return 0;
    struct stat st;
    uint8_t h[12];
    static const uint8_t want[12] = { 'G', 'L', 'P', 'K', 1, 0, 0, 0, GLSLPACK_COUNT & 0xFF, GLSLPACK_COUNT >> 8, 0, 0 };
    int ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && (uint64_t)st.st_size == GLSLPACK_SIZE &&
             inst_pread_all(fd, h, sizeof(h), 0) == INST_OK && !memcmp(h, want, sizeof(h));
    close(fd);
    return ok;
}
