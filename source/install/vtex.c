/* vtex.c - installer step "vtex", see vtex.h. */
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
#include <zlib.h>
#ifdef __vita__
#include <psp2/kernel/processmgr.h>
#endif

#include "inst.h"
#include "obbman.h"
#include "vtex.h"

#ifndef O_BINARY
#define O_BINARY 0
#endif

/* source/dxtscale.c, linked unchanged */
int dxt_downscale(int fmt, const uint8_t *src, int w, int h, int s, uint8_t *dst, int dst_cap);

#define SRC_PREFIX "main/Textures/"
#define PATH_MAX_ 320
#define TABLE_MAX (1u << 20)   /* the real one is 5 KB */
#define TEX_MAX 256
#define BACKDROP_MAX 512
#define ENGINE_SKIP_MAX 2
#define DXT_BUF (256 * 1024)   /* warband.c dxt_buf = make_vtex.py DXT_BUF = dxt_downscale's dst_cap */
#define DDSD_MIPMAPCOUNT 0x20000u
#define DDPF_FOURCC 0x4u
#define FMT_DXT1_RGBA 0x83F1   /* the engine's GL format for DXT1 (make_vtex.py GL_FMT) */
#define FMT_DXT3 0x83F2
#define FMT_DXT5 0x83F3
#define CHUNK (64u << 10)      /* drop copies */
#define STRIP_BUF (256u << 10) /* scale: source rows per dxt_downscale call */
#define WORKER_STACK (128u << 10)

__attribute__((format(printf, 3, 4))) static void seterr(char *err, size_t len, const char *fmt, ...) {
    if (err && len) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, len, fmt, ap);
        va_end(ap);
    }
}

static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t ms_now(void) {
#ifdef __vita__
    return (uint32_t)(sceKernelGetProcessTimeWide() / 1000);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
#endif
}

/* ---- make_vtex.py plan(), the decision part --------------------------------------------------- */

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

static int starts_ci(const char *s, const char *p) {
    for (; *p; s++, p++)
        if (lower((unsigned char)*s) != *p)
            return 0;
    return 1;
}

static int is_ui_texture(const char *n) {
    static const char *const pre[] = { "font", "bg", "ui.", "ui_gadgets", "user_interface", "interface",
                                       "cursor", "button", "gamepad", "warrider_logo" };
    for (size_t i = 0; i < sizeof(pre) / sizeof(pre[0]); i++)
        if (starts_ci(n, pre[i]))
            return 1;
    return strstr(n, "_window") != NULL; /* case-sensitive, like the engine's strstr */
}

static int is_backdrop(const char *n) { return starts_ci(n, "main_menu") || starts_ci(n, "loadscreen"); }

static int shrink_steps(uint32_t w, uint32_t h, uint32_t mx) {
    int s = 0;
    while (((w >> s) > mx || (h >> s) > mx) && (w >> s) > 4 && (h >> s) > 4)
        s++;
    return s;
}

static uint32_t level_size(uint32_t w, uint32_t h, uint32_t bpb) {
    uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4;
    return (bw ? bw : 1) * (bh ? bh : 1) * bpb;
}

/* sum of the sizes of levels [from, to) of a w x h chain */
static uint64_t chain_sum(uint32_t w, uint32_t h, uint32_t bpb, uint32_t from, uint32_t to) {
    uint64_t s = 0;
    for (uint32_t i = 0; i < to; i++) {
        if (i >= from)
            s += level_size(w, h, bpb);
        w = w > 1 ? w >> 1 : 1;
        h = h > 1 ? h >> 1 : 1;
    }
    return s;
}

typedef struct {
    uint32_t w, h, mc, bpb;
    int fmt;
} dds_hdr;

/* the header checks of plan(); NULL if usable, else the reason */
static const char *dds_parse(const uint8_t *b, uint32_t size, dds_hdr *d) {
    if (size < 128 || memcmp(b, "DDS ", 4))
        return "not dds";
    uint32_t hsize = rd32(b + 4), pff = rd32(b + 80), caps2 = rd32(b + 112);
    d->h = rd32(b + 12);
    d->w = rd32(b + 16);
    d->mc = rd32(b + 28);
    const uint8_t *cc = b + 84;
    d->bpb = !memcmp(cc, "DXT1", 4) ? 8 : !memcmp(cc, "DXT3", 4) || !memcmp(cc, "DXT5", 4) ? 16 : 0;
    d->fmt = cc[3] == '1' ? FMT_DXT1_RGBA : cc[3] == '3' ? FMT_DXT3 : FMT_DXT5;
    if (hsize != 124 || !(pff & DDPF_FOURCC) || !d->bpb)
        return "not dxt";
    if (caps2 || !(d->w >= 1 && d->w <= 16384 && d->h >= 1 && d->h <= 16384) || d->mc > 16)
        return "odd header";
    if ((uint64_t)size != 128 + chain_sum(d->w, d->h, d->bpb, 0, d->mc ? d->mc : 1))
        return "size mismatch";
    return NULL;
}

/* dxt_downscale's own refusals (it returns 0), checked before reading any pixel */
static int scale_ok(const dds_hdr *d, int s) {
    uint32_t nw = d->w >> s, nh = d->h >> s;
    if (s < 1 || s > 3 || (d->w & 3) || (d->h & 3) || (nw & 3) || (nh & 3) || nw < 4 || nh < 4)
        return 0;
    return (nw / 4) * (nh / 4) * d->bpb <= DXT_BUF;
}

static int decide(const char *name, const uint8_t *hdr, uint32_t size, int brf, dds_hdr *d, int *param,
                  uint32_t *out_size, const char **why) {
    const char *w = NULL;
    *param = 0;
    *out_size = 0;
    if (is_ui_texture(name)) {
        *why = "ui";
        return VTEX_NONE;
    }
    if ((w = dds_parse(hdr, size, d))) {
        *why = w;
        return VTEX_NONE;
    }
    uint32_t flags = rd32(hdr + 8);
    uint32_t levels = (flags & DDSD_MIPMAPCOUNT) && d->mc > 1 ? d->mc : 1;
    if (levels == 1) {
        if (d->mc > 1) {
            *why = "mc without flag";
            return VTEX_NONE;
        }
        int s = shrink_steps(d->w, d->h, is_backdrop(name) ? BACKDROP_MAX : TEX_MAX);
        if (!s) {
            *why = "small";
            return VTEX_NONE;
        }
        if (!scale_ok(d, s)) {
            *why = "no downscale";
            return VTEX_NONE;
        }
        *param = s;
        *out_size = 128 + level_size(d->w >> s, d->h >> s, d->bpb);
        *why = "downscaled";
        return VTEX_SCALE;
    }
    int s = shrink_steps(d->w, d->h, TEX_MAX);
    int pmax = brf == 1 ? 0 : ENGINE_SKIP_MAX;
    int dr = s - pmax > 0 ? s - pmax : 0;
    if (!dr) {
        *why = s ? "engine skip" : "small";
        return VTEX_NONE;
    }
    if ((int)d->mc - dr < 2) {
        *why = "short chain";
        return VTEX_NONE;
    }
    *param = dr;
    *out_size = (uint32_t)(128 + chain_sum(d->w, d->h, d->bpb, (uint32_t)dr, d->mc));
    *why = "dropped";
    return VTEX_DROP;
}

int vtex_decide(const char *name, const uint8_t *hdr, uint32_t size, int brf, int *param, uint32_t *out_size,
                const char **why) {
    dds_hdr d;
    return decide(name, hdr, size, brf, &d, param, out_size, why);
}

/* make_vtex.py new_header(): h, w at 12/16, mip count at 28, linear size at 20 if it was level 0's */
static void new_header(uint8_t *hd, uint32_t w, uint32_t h, uint32_t mc, uint32_t old_l0, uint32_t new_l0) {
    wr32(hd + 12, h);
    wr32(hd + 16, w);
    wr32(hd + 28, mc);
    if (rd32(hd + 20) == old_l0)
        wr32(hd + 20, new_l0);
}

/* ---- table ------------------------------------------------------------------------------------ */

void vtex_table_free(vtex_table *t) {
    free(t->r);
    free(t->text);
    memset(t, 0, sizeof(*t));
}

static int num(const char *s, uint32_t *v, int base) {
    if (!s || !*s)
        return 0;
    char *e;
    unsigned long x = strtoul(s, &e, base);
    if (*e || x > 0xFFFFFFFFul)
        return 0;
    *v = (uint32_t)x;
    return 1;
}

int vtex_table_load(vtex_table *t, const char *path, char *err, size_t err_len) {
    memset(t, 0, sizeof(*t));
    int fd = open(path, O_RDONLY | O_BINARY);
    if (fd < 0) {
        seterr(err, err_len, "%s: not found", path);
        return INST_E_MISSING;
    }
    struct stat st;
    if (fstat(fd, &st) || st.st_size <= 0 || (uint64_t)st.st_size > TABLE_MAX) {
        close(fd);
        seterr(err, err_len, "%s: bad size", path);
        return INST_E_BADINPUT;
    }
    uint32_t len = (uint32_t)st.st_size;
    t->text = malloc(len + 1);
    if (!t->text) {
        close(fd);
        return INST_E_NOMEM;
    }
    int r = inst_pread_all(fd, t->text, len, 0);
    close(fd);
    if (r != INST_OK) {
        vtex_table_free(t);
        seterr(err, err_len, "%s: read error", path);
        return INST_E_IO;
    }
    t->text[len] = 0;
    uint32_t cap = 1;
    for (uint32_t i = 0; i < len; i++)
        cap += t->text[i] == '\n';
    t->r = calloc(cap, sizeof(*t->r));
    if (!t->r) {
        vtex_table_free(t);
        return INST_E_NOMEM;
    }
    unsigned line = 0;
    int head = 0, end = 0;
    char *p = t->text;
    while (p && *p) {
        char *nl = strchr(p, '\n');
        if (nl)
            *nl = 0;
        line++;
        size_t l = strlen(p);
        if (l && p[l - 1] == '\r')
            p[--l] = 0;
        char *next = nl ? nl + 1 : NULL;
        if (!l || p[0] == '#') {
            p = next;
            continue;
        }
        if (end)
            goto bad; /* nothing after "end" */
        if (!head) {
            if (strcmp(p, "WBVTEX 1"))
                goto bad;
            head = 1;
        } else if (!strncmp(p, "tex ", 4)) {
            char *f[7];
            char *q = p + 4;
            for (int k = 0; k < 6; k++) {
                f[k] = q;
                char *sp = strchr(q, ' ');
                if (!sp)
                    goto bad;
                *sp = 0;
                q = sp + 1;
            }
            f[6] = q; /* name: rest of the line */
            vtex_row *rw = &t->r[t->n];
            uint32_t prm;
            rw->mode = !strcmp(f[0], "drop") ? VTEX_DROP : !strcmp(f[0], "scale") ? VTEX_SCALE : VTEX_NONE;
            if (!rw->mode || !num(f[1], &prm, 10) || prm < 1 || prm > 15 || !num(f[2], &rw->src_size, 10) ||
                strlen(f[3]) != 8 || !num(f[3], &rw->src_crc, 16) || !num(f[4], &rw->out_size, 10) ||
                strlen(f[5]) != 8 || !num(f[5], &rw->out_crc, 16) || !*f[6] || strchr(f[6], '/') || rw->out_size < 128)
                goto bad;
            rw->param = (uint8_t)prm;
            rw->has_crc = 1;
            rw->name = f[6];
            t->out_bytes += rw->out_size;
            t->n++;
        } else if (!strncmp(p, "end ", 4)) {
            uint32_t n, lo;
            char *sp = strchr(p + 4, ' ');
            if (!sp)
                goto bad;
            *sp = 0;
            /* OUT_BYTES fits in 32 bits for this table; compare the low half and the count */
            if (!num(p + 4, &n, 10) || !num(sp + 1, &lo, 10) || n != t->n || lo != (uint32_t)t->out_bytes)
                goto bad;
            end = 1;
        } else {
            goto bad;
        }
        p = next;
    }
    if (!end || !t->n) {
        seterr(err, err_len, "%s: truncated (no end row)", path);
        vtex_table_free(t);
        return INST_E_BADINPUT;
    }
    return INST_OK;
bad:
    seterr(err, err_len, "%s: bad row %u", path, line);
    vtex_table_free(t);
    return INST_E_BADINPUT;
}

/* ---- BRF scan (vtex_table_scan) --------------------------------------------------------------- */

typedef struct {
    const obbman_file *f;
    const char *name;  /* after SRC_PREFIX */
    char *key;         /* lower-case name */
    uint8_t brf;       /* 0 none, 1 all refs flags & 3, 2 some ref without */
} tex_ent;

static int cmp_key(const void *a, const void *b) {
    return strcmp(((const tex_ent *)a)->key, ((const tex_ent *)b)->key);
}

static int py_printable(unsigned c) { /* str.isprintable() of a latin-1 decoded byte */
    return (c >= 0x20 && c < 0x7f) || (c >= 0xa1 && c != 0xad);
}

/* make_vtex.py parse_brf_textures + the flags update; a file that fails to parse adds nothing */
static int brf_apply(const uint8_t *b, uint32_t len, tex_ent *e, uint32_t ne, uint8_t *tmp_state) {
    static const uint8_t pat[11] = { 7, 0, 0, 0, 't', 'e', 'x', 't', 'u', 'r', 'e' };
    uint32_t i;
    for (i = 0; i + sizeof(pat) <= len; i++)
        if (b[i] == 7 && !memcmp(b + i, pat, sizeof(pat)))
            break;
    if (i + sizeof(pat) > len)
        return 0; /* no texture section: fine, no entries */
    uint64_t o = i + 11;
    if (o + 4 > len)
        return -1;
    uint32_t n = rd32(b + o);
    o += 4;
    if (n > 100000)
        return -1;
    for (uint32_t k = 0; k < ne; k++)
        tmp_state[k] = e[k].brf;
    for (uint32_t k = 0; k < n; k++) {
        if (o + 4 > len)
            return -1;
        uint32_t ln = rd32(b + o);
        if (!(ln > 0 && ln < 256) || o + 4 + ln + 4 > len)
            return -1;
        char key[256];
        for (uint32_t c = 0; c < ln; c++) {
            unsigned ch = b[o + 4 + c];
            if (!py_printable(ch))
                return -1;
            key[c] = (char)lower((int)ch);
        }
        key[ln] = 0;
        o += 4 + ln;
        uint32_t fl = rd32(b + o);
        o += 4;
        tex_ent q = { 0 };
        q.key = key;
        tex_ent *hit = bsearch(&q, e, ne, sizeof(*e), cmp_key);
        if (hit) {
            uint8_t *st = &tmp_state[hit - e];
            if (*st == 0)
                *st = (fl & 3) ? 1 : 2;
            else if (!(fl & 3))
                *st = 2;
        }
    }
    for (uint32_t k = 0; k < ne; k++)
        e[k].brf = tmp_state[k];
    return 0;
}

static int ends_ci(const char *s, const char *suf) {
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && !strcasecmp(s + a - b, suf);
}

int vtex_table_scan(vtex_table *t, const obbsrc *s, uint32_t *nbrf, uint32_t *nbrf_bad, char *err, size_t err_len) {
    memset(t, 0, sizeof(*t));
    const obbman_obb *o = &s->m->obb[OBB_MAIN];
    size_t pl = sizeof(SRC_PREFIX) - 1;
    tex_ent *e = calloc(o->nf ? o->nf : 1, sizeof(*e));
    uint8_t *tmp = malloc(o->nf ? o->nf : 1);
    uint32_t ne = 0, nb = 0, bad = 0;
    int r = INST_OK;
    if (!e || !tmp) {
        r = INST_E_NOMEM;
        goto out;
    }
    for (uint32_t i = 0; i < o->nf; i++) {
        const char *p = o->f[i].name;
        if (strncmp(p, SRC_PREFIX, pl) || strchr(p + pl, '/') || !ends_ci(p + pl, ".dds"))
            continue;
        e[ne].f = &o->f[i];
        e[ne].name = p + pl;
        e[ne].key = strdup(p + pl);
        if (!e[ne].key) {
            r = INST_E_NOMEM;
            goto out;
        }
        for (char *c = e[ne].key; *c; c++)
            *c = (char)lower((unsigned char)*c);
        ne++;
    }
    qsort(e, ne, sizeof(*e), cmp_key);
    for (uint32_t i = 0; i < o->nf; i++) {
        if (!ends_ci(o->f[i].name, ".brf"))
            continue;
        nb++;
        void *b;
        r = obbsrc_load(s, &o->f[i], &b);
        if (r != INST_OK) {
            seterr(err, err_len, VTEX_STEP ": %s: %s", o->f[i].name,
                   r == INST_E_BADINPUT ? "CRC32 mismatch, the OBB is damaged" : inst_strerror(r));
            goto out;
        }
        if (brf_apply(b, o->f[i].size, e, ne, tmp))
            bad++;
        free(b);
    }
    t->r = calloc(ne ? ne : 1, sizeof(*t->r));
    if (!t->r) {
        r = INST_E_NOMEM;
        goto out;
    }
    /* rows in obbman's (case-insensitive) order, like vtex.txt */
    for (uint32_t i = 0; i < o->nf; i++) {
        const char *p = o->f[i].name;
        if (strncmp(p, SRC_PREFIX, pl) || strchr(p + pl, '/') || !ends_ci(p + pl, ".dds"))
            continue;
        char key[PATH_MAX_];
        size_t kl = strlen(p + pl);
        if (kl >= sizeof(key))
            continue; /* FAT names are at most 255 bytes */
        memcpy(key, p + pl, kl + 1);
        for (char *c = key; *c; c++)
            *c = (char)lower((unsigned char)*c);
        tex_ent q = { 0 };
        q.key = key;
        const tex_ent *hit = bsearch(&q, e, ne, sizeof(*e), cmp_key);
        uint8_t hdr[128];
        int got = obbsrc_read(s, &o->f[i], 0, hdr, sizeof(hdr));
        if (got < 0) {
            seterr(err, err_len, VTEX_STEP ": %s: OBB read error", p);
            r = INST_E_IO;
            goto out;
        }
        int prm;
        uint32_t osz;
        const char *why;
        int mode = vtex_decide(p + pl, hdr, o->f[i].size, hit ? hit->brf : 0, &prm, &osz, &why);
        if (mode == VTEX_NONE)
            continue;
        vtex_row *rw = &t->r[t->n++];
        rw->name = p + pl;
        rw->mode = (uint8_t)mode;
        rw->param = (uint8_t)prm;
        rw->src_size = o->f[i].size;
        rw->src_crc = o->f[i].crc;
        rw->out_size = osz;
        t->out_bytes += osz;
    }
out:
    if (e)
        for (uint32_t i = 0; i < ne; i++)
            free(e[i].key);
    free(e);
    free(tmp);
    if (nbrf)
        *nbrf = nb;
    if (nbrf_bad)
        *nbrf_bad = bad;
    if (r != INST_OK)
        vtex_table_free(t);
    return r;
}

/* ---- conversion ------------------------------------------------------------------------------- */

typedef struct {
    const inst_ctx *ctx;
    obbsrc src;
    const vtex_row **todo;
    const obbman_file **srcf;
    int ntodo;
    int next;              /* atomic */
    volatile int stop;
    int err;
    char errmsg[200];
    char failed[64];
    pthread_mutex_t lock;
    uint64_t done_bytes;   /* atomic, progress units (source bytes, a failed file counts whole) */
    uint64_t rd;           /* atomic, source bytes really read */
    uint64_t written;      /* atomic */
    uint64_t total;
    uint32_t converted;    /* atomic */
    inst_progress_fn cb;
} job;

static void fail(job *j, int code, const char *name, const char *why) {
    pthread_mutex_lock(&j->lock);
    if (!j->err) {
        j->err = code;
        snprintf(j->errmsg, sizeof(j->errmsg), VTEX_STEP ": %s: %s", name, why);
        snprintf(j->failed, sizeof(j->failed), "%s", name);
    }
    j->stop = 1;
    pthread_mutex_unlock(&j->lock);
}

static void progress(job *j, int is_main) {
    if (!is_main || !j->cb || j->stop)
        return;
    if (j->cb(j->ctx, VTEX_STEP, __atomic_load_n(&j->done_bytes, __ATOMIC_RELAXED), j->total))
        fail(j, INST_E_CANCEL, "-", "cancelled");
}

static int out_path(char *dst, const char *data_dir, const char *name, const char *ext) {
    int n = snprintf(dst, PATH_MAX_, "%s" VTEX_DIR "%s%s", data_dir, name, ext);
    return n > 0 && n < PATH_MAX_;
}

typedef struct {
    int fd;
    uint32_t crc, len;
} outf;

static int out_write(outf *o, const void *buf, uint32_t n) {
    const uint8_t *p = buf;
    o->crc = (uint32_t)crc32(o->crc, p, n);
    o->len += n;
    while (n) {
        ssize_t r = write(o->fd, p, n);
        if (r <= 0)
            return -1;
        p += r;
        n -= (uint32_t)r;
    }
    return 0;
}

/* 1 if path is a regular file with the row's size (and CRC32 when the row has one) */
static int out_ok(const char *path, const vtex_row *rw, uint8_t *buf, uint32_t bufsz) {
    int fd = open(path, O_RDONLY | O_BINARY);
    if (fd < 0)
        return 0;
    struct stat st;
    int ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && (uint64_t)st.st_size == rw->out_size;
    if (ok && rw->has_crc) {
        uint32_t c;
        ok = inst_crc_range(fd, 0, rw->out_size, &c, buf, bufsz, NULL, NULL) == INST_OK && c == rw->out_crc;
    }
    close(fd);
    return ok;
}

/* the source checks of a row: obbman entry, DDS header, and the mode a plan() could have chosen.
 * NULL if fine, else the reason. */
static const char *row_check(const vtex_row *rw, const obbman_file *f, const uint8_t *hdr, dds_hdr *d) {
    if (f->size != rw->src_size || f->crc != rw->src_crc)
        return "vtex.txt does not match obbman.txt (size or CRC32)";
    const char *w = dds_parse(hdr, f->size, d);
    if (w)
        return w;
    uint32_t levels = (rd32(hdr + 8) & DDSD_MIPMAPCOUNT) && d->mc > 1 ? d->mc : 1;
    if (rw->mode == VTEX_SCALE) {
        if (levels != 1 || d->mc > 1 || rw->param != shrink_steps(d->w, d->h, is_backdrop(rw->name) ? BACKDROP_MAX : TEX_MAX) ||
            !scale_ok(d, rw->param) || rw->out_size != 128 + level_size(d->w >> rw->param, d->h >> rw->param, d->bpb))
            return "table row does not fit the texture (scale)";
    } else {
        int s = shrink_steps(d->w, d->h, TEX_MAX);
        if (levels == 1 || (rw->param != s && rw->param != s - ENGINE_SKIP_MAX) || (int)d->mc - (int)rw->param < 2 ||
            (uint64_t)rw->out_size != 128 + chain_sum(d->w, d->h, d->bpb, rw->param, d->mc))
            return "table row does not fit the texture (drop)";
    }
    if (is_ui_texture(rw->name))
        return "table lists a UI texture";
    return NULL;
}

typedef struct {
    uint8_t *a, *b;        /* CHUNK / STRIP_BUF and the dxt_downscale output */
    uint32_t asz, bsz;
} wbuf;

/* one texture -> vtex/<name>.tmp -> checks -> rename */
static void convert_one(job *j, const vtex_row *rw, const obbman_file *f, wbuf *wb, int is_main) {
    const char *name = rw->name;
    char tmp[PATH_MAX_], dst[PATH_MAX_];
    if (!out_path(tmp, j->ctx->data_dir, name, ".tmp") || !out_path(dst, j->ctx->data_dir, name, "")) {
        fail(j, INST_E_IO, name, "path too long");
        return;
    }
    uint8_t hdr[128];
    uint32_t got_bytes = 0;
    if (obbsrc_read(&j->src, f, 0, hdr, sizeof(hdr)) != (int)sizeof(hdr)) {
        fail(j, INST_E_IO, name, "OBB read error");
        return;
    }
    got_bytes += sizeof(hdr);
    __atomic_fetch_add(&j->done_bytes, sizeof(hdr), __ATOMIC_RELAXED);
    dds_hdr d;
    const char *why = row_check(rw, f, hdr, &d);
    if (why) {
        fail(j, INST_E_BADINPUT, name, why);
        return;
    }
    outf o = { open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0666), (uint32_t)crc32(0L, Z_NULL, 0), 0 };
    if (o.fd < 0) {
        fail(j, INST_E_IO, name, "cannot create the output file");
        return;
    }
    int code = INST_OK;
    uint32_t l0 = level_size(d.w, d.h, d.bpb);
    uint8_t nh[128];
    memcpy(nh, hdr, sizeof(nh));
    if (rw->mode == VTEX_DROP) {
        uint32_t dr = rw->param;
        uint32_t nw = d.w >> dr ? d.w >> dr : 1, nhh = d.h >> dr ? d.h >> dr : 1;
        new_header(nh, nw, nhh, d.mc - dr, l0, (uint32_t)chain_sum(d.w, d.h, d.bpb, dr, dr + 1));
        uint32_t off = (uint32_t)(128 + chain_sum(d.w, d.h, d.bpb, 0, dr));
        if (out_write(&o, nh, sizeof(nh))) {
            code = INST_E_IO;
            why = "write error (card full?)";
        }
        while (code == INST_OK && off < f->size) {
            if (j->stop) {
                code = INST_E_CANCEL;
                why = "cancelled";
                break;
            }
            uint32_t n = f->size - off < wb->asz ? f->size - off : wb->asz;
            if (obbsrc_read(&j->src, f, off, wb->a, n) != (int)n) {
                code = INST_E_IO;
                why = "OBB read error";
            } else if (out_write(&o, wb->a, n)) {
                code = INST_E_IO;
                why = "write error (card full?)";
            }
            off += n;
            got_bytes += n;
            __atomic_fetch_add(&j->done_bytes, n, __ATOMIC_RELAXED);
            progress(j, is_main);
        }
        /* the dropped levels are never read: the output CRC32 covers every byte used. A table
         * without CRCs (vtex_table_scan) gets the whole source checked instead. */
        if (code == INST_OK && !rw->has_crc) {
            uint32_t c;
            int r = inst_crc_range(j->src.fd[f->slot], f->off, f->size, &c, wb->a, wb->asz, NULL, NULL);
            if (r != INST_OK || c != f->crc) {
                code = r != INST_OK ? INST_E_IO : INST_E_BADINPUT;
                why = r != INST_OK ? "OBB read error" : "CRC32 mismatch, the OBB is damaged";
            }
        }
    } else {
        int s = rw->param, fct = 1 << s;
        uint32_t nw = d.w >> s, nhh = d.h >> s;
        uint32_t olen = level_size(nw, nhh, d.bpb);
        new_header(nh, nw, nhh, d.mc, l0, olen);
        /* level 0 in strips of fct block rows (one output block row each): dxt_downscale on a
         * strip gives the same bytes as on the whole image, every output block reads only its own
         * fct x fct source blocks. The source is read in order to its end, so its CRC32 is checked. */
        uint32_t srow = (d.w / 4) * d.bpb * (uint32_t)fct; /* source bytes per output block row */
        uint32_t orow = (nw / 4) * d.bpb;
        uint32_t per = wb->asz / srow;
        uint32_t rows = nhh / 4;
        uint32_t icrc = (uint32_t)crc32(crc32(0L, Z_NULL, 0), hdr, sizeof(hdr));
        uint32_t off = 128;
        if (!per || per * orow > wb->bsz) {
            code = INST_E_BADINPUT;
            why = "texture too wide";
        } else if (out_write(&o, nh, sizeof(nh))) {
            code = INST_E_IO;
            why = "write error (card full?)";
        }
        for (uint32_t r0 = 0; code == INST_OK && r0 < rows; r0 += per) {
            if (j->stop) {
                code = INST_E_CANCEL;
                why = "cancelled";
                break;
            }
            uint32_t k = rows - r0 < per ? rows - r0 : per;
            uint32_t n = k * srow;
            if (obbsrc_read(&j->src, f, off, wb->a, n) != (int)n) {
                code = INST_E_IO;
                why = "OBB read error";
                break;
            }
            icrc = (uint32_t)crc32(icrc, wb->a, n);
            off += n;
            got_bytes += n;
            __atomic_fetch_add(&j->done_bytes, n, __ATOMIC_RELAXED);
            int w = dxt_downscale(d.fmt, wb->a, (int)d.w, (int)(k * 4 * (uint32_t)fct), s, wb->b, (int)wb->bsz);
            if (w != (int)(k * orow)) {
                code = INST_E_BADINPUT;
                why = "dxt_downscale refused the texture";
            } else if (out_write(&o, wb->b, (uint32_t)w)) {
                code = INST_E_IO;
                why = "write error (card full?)";
            }
            progress(j, is_main);
        }
        /* rows below the last output block row (s = 3 only) are not used, only checked */
        while (code == INST_OK && off < f->size) {
            uint32_t n = f->size - off < wb->asz ? f->size - off : wb->asz;
            if (obbsrc_read(&j->src, f, off, wb->a, n) != (int)n) {
                code = INST_E_IO;
                why = "OBB read error";
                break;
            }
            icrc = (uint32_t)crc32(icrc, wb->a, n);
            off += n;
            got_bytes += n;
            __atomic_fetch_add(&j->done_bytes, n, __ATOMIC_RELAXED);
        }
        if (code == INST_OK && icrc != f->crc) {
            code = INST_E_BADINPUT;
            why = "CRC32 mismatch, the OBB is damaged";
        }
    }
    if (close(o.fd) && code == INST_OK) {
        code = INST_E_IO;
        why = "write error (card full?)";
    }
    if (code == INST_OK && (o.len != rw->out_size || (rw->has_crc && o.crc != rw->out_crc))) {
        code = INST_E_VERIFY;
        why = o.len != rw->out_size ? "output size differs from vtex.txt" : "output CRC32 differs from vtex.txt";
    }
    if (code == INST_OK) {
        /* Rename first (a fresh install has no old file: no lookup for the remove); if the
         * name is taken, remove it and rename again. legacy_io: remove, then rename. */
        if (j->ctx->legacy_io)
            remove(dst); /* sceIoRename does not replace */
        if (rename(tmp, dst) && (j->ctx->legacy_io || (remove(dst), rename(tmp, dst)))) {
            code = INST_E_IO;
            why = "rename failed";
        }
    }
    if (code != INST_OK) {
        remove(tmp);
        fail(j, code, name, why);
    } else {
        __atomic_fetch_add(&j->written, (uint64_t)o.len, __ATOMIC_RELAXED);
        __atomic_fetch_add(&j->converted, 1, __ATOMIC_RELAXED);
    }
    __atomic_fetch_add(&j->rd, (uint64_t)got_bytes, __ATOMIC_RELAXED);
    uint32_t want = rw->mode == VTEX_DROP ? rw->out_size : f->size; /* the unit estimate of this file */
    if (got_bytes < want)
        __atomic_fetch_add(&j->done_bytes, (uint64_t)(want - got_bytes), __ATOMIC_RELAXED);
    progress(j, is_main);
}

static void work(job *j, int is_main) {
    wbuf wb = { malloc(STRIP_BUF), malloc(STRIP_BUF), STRIP_BUF, STRIP_BUF };
    if (!wb.a || !wb.b) {
        fail(j, INST_E_NOMEM, "-", "out of memory");
    } else {
        for (;;) {
            if (j->stop)
                break;
            int i = __atomic_fetch_add(&j->next, 1, __ATOMIC_RELAXED);
            if (i >= j->ntodo)
                break;
            convert_one(j, j->todo[i], j->srcf[i], &wb, is_main);
        }
    }
    free(wb.a);
    free(wb.b);
}

static void *worker(void *arg) {
    work(arg, 0);
    return NULL;
}

/* bigger jobs first (better balance): a scale costs a decode + encode per source byte */
static uint64_t cost(const vtex_row *r) { return r->mode == VTEX_SCALE ? (uint64_t)r->src_size * 8 : r->out_size; }

int inst_vtex_ex(const inst_ctx *ctx, inst_progress_fn cb, const obbman *m, const vtex_table *t, int nthreads,
                 unsigned flags, const char *only, vtex_result *res) {
    uint32_t t0 = ms_now();
    vtex_result dummy;
    if (!res)
        res = &dummy;
    memset(res, 0, sizeof(*res));
    obbman own_m;
    vtex_table own_t;
    int have_m = 0, have_t = 0;
    int r = INST_OK;
    char p[PATH_MAX_], e[160] = "";
    job *j = NULL;
    uint8_t *cbuf = NULL;
    const vtex_row **todo = NULL;
    const obbman_file **srcf = NULL;
    if (nthreads <= 0)
        nthreads = VTEX_THREADS;
    if (nthreads > 8)
        nthreads = 8;
    if (!m) {
        snprintf(p, sizeof(p), "%s%s", ctx->meta_dir ? ctx->meta_dir : "", OBBMAN_FILE);
        r = obbman_load(&own_m, p, e, sizeof(e));
        if (r != INST_OK) {
            seterr(ctx->err, ctx->err_len, VTEX_STEP ": manifest: %s", e[0] ? e : inst_strerror(r));
            goto out;
        }
        have_m = 1;
        m = &own_m;
    }
    if (!t) {
        snprintf(p, sizeof(p), "%s%s", ctx->meta_dir ? ctx->meta_dir : "", VTEX_TABLE_FILE);
        r = vtex_table_load(&own_t, p, e, sizeof(e));
        if (r != INST_OK) {
            seterr(ctx->err, ctx->err_len, VTEX_STEP ": table: %s", e[0] ? e : inst_strerror(r));
            goto out;
        }
        have_t = 1;
        t = &own_t;
    }
    todo = malloc(sizeof(*todo) * t->n);
    srcf = malloc(sizeof(*srcf) * t->n);
    cbuf = malloc(CHUNK);
    if (!todo || !srcf || !cbuf) {
        r = INST_E_NOMEM;
        goto out;
    }
    snprintf(p, sizeof(p), "%svtex", ctx->data_dir);
    struct stat st;
    if (!(flags & VTEX_CHECKONLY))
        mkdir(p, 0777);
    int have_dir = !stat(p, &st) && S_ISDIR(st.st_mode);
    if (!have_dir && !(flags & VTEX_CHECKONLY)) {
        seterr(ctx->err, ctx->err_len, VTEX_STEP ": cannot create %s", p);
        r = INST_E_IO;
        goto out;
    }
    int k = 0;
    uint64_t total = 0;
    for (uint32_t i = 0; i < t->n; i++) {
        const vtex_row *rw = &t->r[i];
        if (only && strcasecmp(only, rw->name))
            continue;
        res->files++;
        char sp[PATH_MAX_ + 16];
        snprintf(sp, sizeof(sp), SRC_PREFIX "%s", rw->name);
        const obbman_file *f = obbman_find(m, sp);
        if (!f) {
            seterr(ctx->err, ctx->err_len, VTEX_STEP ": %s is not in the OBB manifest", sp);
            snprintf(res->failed, sizeof(res->failed), "%s", rw->name);
            r = INST_E_BADINPUT;
            goto out;
        }
        char dst[PATH_MAX_];
        if (!out_path(dst, ctx->data_dir, rw->name, "")) {
            seterr(ctx->err, ctx->err_len, VTEX_STEP ": path too long");
            r = INST_E_IO;
            goto out;
        }
        if (have_dir && !ctx->force && out_ok(dst, rw, cbuf, CHUNK)) {
            res->present++;
            continue;
        }
        todo[k] = rw;
        srcf[k] = f;
        k++;
        total += rw->mode == VTEX_DROP ? rw->out_size : rw->src_size;
    }
    /* largest first (insertion sort, 80 rows) */
    for (int a = 1; a < k; a++)
        for (int b = a; b > 0 && cost(todo[b]) > cost(todo[b - 1]); b--) {
            const vtex_row *x = todo[b];
            todo[b] = todo[b - 1];
            todo[b - 1] = x;
            const obbman_file *y = srcf[b];
            srcf[b] = srcf[b - 1];
            srcf[b - 1] = y;
        }
    if (flags & VTEX_CHECKONLY) {
        res->todo = (uint32_t)k;
        r = k ? INST_E_MISSING : INST_SKIPPED;
        goto out;
    }
    if (!k) {
        if (cb)
            cb(ctx, VTEX_STEP, 0, 0);
        r = INST_SKIPPED;
        goto out;
    }
    j = calloc(1, sizeof(*j));
    if (!j) {
        r = INST_E_NOMEM;
        goto out;
    }
    j->ctx = ctx;
    j->todo = todo;
    j->srcf = srcf;
    j->ntodo = k;
    j->total = total;
    j->cb = cb;
    pthread_mutex_init(&j->lock, NULL);
    r = obbsrc_open(&j->src, m, ctx->main_obb, ctx->patch_obb);
    if (r != INST_OK) {
        seterr(ctx->err, ctx->err_len, VTEX_STEP ": OBB %s", r == INST_E_VERSION ? "has the wrong size" : "not found");
        pthread_mutex_destroy(&j->lock);
        goto out;
    }
    if (nthreads > k)
        nthreads = k;
    pthread_t th[8];
    int started = 0;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, WORKER_STACK);
    for (int i = 1; i < nthreads; i++) {
        if (pthread_create(&th[started], &attr, worker, j))
            break;
        started++;
    }
    pthread_attr_destroy(&attr);
    work(j, 1);
    for (int i = 0; i < started; i++)
        pthread_join(th[i], NULL);
    obbsrc_close(&j->src);
    res->converted = j->converted;
    res->bytes_read = j->rd;
    res->bytes_written = j->written;
    if (j->err) {
        seterr(ctx->err, ctx->err_len, "%s", j->errmsg);
        snprintf(res->failed, sizeof(res->failed), "%s", j->failed);
        r = j->err;
    } else {
        if (cb)
            cb(ctx, VTEX_STEP, total, total);
        r = INST_OK;
    }
    pthread_mutex_destroy(&j->lock);
out:
    free(j);
    free(cbuf);
    free(todo);
    free(srcf);
    if (have_t)
        vtex_table_free(&own_t);
    if (have_m)
        obbman_free(&own_m);
    res->ms = ms_now() - t0;
    return r;
}

int inst_vtex(const inst_ctx *ctx, inst_progress_fn cb) {
    return inst_vtex_ex(ctx, cb, NULL, NULL, VTEX_THREADS, 0, NULL, NULL);
}
