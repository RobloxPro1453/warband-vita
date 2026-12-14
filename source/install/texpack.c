/* install/texpack.c - installer step "texpack", see texpack.h.
 *
 * Port of extras/scripts/make_texpack.py (rules from make_vtex.py and io.c's vtex checks); every
 * function below names the Python function it mirrors. Keep them in step. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <zlib.h>

#include "inst.h"
#include "obbman.h"
#include "texpack.h"

#ifndef O_BINARY
#define O_BINARY 0
#endif

#define STEP "texpack"
#define TEX_PREFIX "main/Textures/"
#define VTEX_DIR "vtex/"
#define PATH_MAX_ 320
#define ENT 80
#define NAME_LEN 56
#define ALIGN 512u
#define TEX_MAX 256
#define OBUF_SIZE (1u << 20)
#define OBUF_MIN (128u << 10)

__attribute__((format(printf, 3, 4))) static void seterr(char *err, size_t len, const char *fmt, ...) {
    if (err && len) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, len, fmt, ap);
        va_end(ap);
    }
}

static uint32_t rd32(const uint8_t *b, int o) {
    return (uint32_t)b[o] | (uint32_t)b[o + 1] << 8 | (uint32_t)b[o + 2] << 16 | (uint32_t)b[o + 3] << 24;
}

static void wr32(uint8_t *b, uint32_t v) {
    b[0] = (uint8_t)v;
    b[1] = (uint8_t)(v >> 8);
    b[2] = (uint8_t)(v >> 16);
    b[3] = (uint8_t)(v >> 24);
}

static uint32_t align_up(uint32_t v) { return (v + ALIGN - 1) / ALIGN * ALIGN; }

/* ---- DDS rules ------------------------------------------------------------------------------ */

/* make_texpack.dds_hdr (io.c dds_hdr): plain DDS with a FOURCC pixel format, no cube/volume.
 * h[i] = u32 at 4*i of the first 128 bytes. */
static int dds_hdr(const uint8_t *b, uint32_t len, uint32_t h[32]) {
    if (len < 128 || memcmp(b, "DDS ", 4) || rd32(b, 4) != 124 || !(rd32(b, 80) & 4) || rd32(b, 112))
        return 0;
    for (int i = 0; i < 32; i++)
        h[i] = rd32(b, 4 * i);
    return 1;
}

static uint32_t bpb_of(const uint32_t h[32]) {
    switch (h[21]) {
    case 0x31545844: return 8;  /* DXT1 */
    case 0x33545844: return 16; /* DXT3 */
    case 0x35545844: return 16; /* DXT5 */
    default: return 0;
    }
}

/* make_vtex.level_size / chain: byte size of level k of a w x h DXT image */
static uint64_t level_size(uint32_t w, uint32_t h, uint32_t bpb) {
    uint64_t bw = (w + 3) / 4, bh = (h + 3) / 4;
    return (bw ? bw : 1) * (bh ? bh : 1) * bpb;
}

/* sum of the first n of 'levels' levels (n <= levels) */
static uint64_t chain_sum(uint32_t w, uint32_t h, uint32_t n, uint32_t bpb) {
    uint64_t s = 0;
    for (uint32_t i = 0; i < n; i++) {
        s += level_size(w, h, bpb);
        w = w > 1 ? w >> 1 : 1;
        h = h > 1 ? h >> 1 : 1;
    }
    return s;
}

/* make_texpack.dxt_chain */
static uint64_t dxt_chain(uint32_t w, uint32_t h, uint32_t mips, uint32_t bpb) { return 128 + chain_sum(w, h, mips, bpb); }

/* make_vtex.shrink_steps */
static uint32_t shrink_steps(uint32_t w, uint32_t h, uint32_t mx) {
    uint32_t s = 0;
    while (s < 32 && ((w >> s) > mx || (h >> s) > mx) && (w >> s) > 4 && (h >> s) > 4)
        s++;
    return s;
}

/* make_vtex.is_ui_texture */
static int is_ui_texture(const char *n) {
    static const char *const pre[] = { "font", "bg", "ui.", "ui_gadgets", "user_interface", "interface",
                                       "cursor", "button", "gamepad", "warrider_logo" };
    for (size_t i = 0; i < sizeof(pre) / sizeof(pre[0]); i++)
        if (!strncasecmp(n, pre[i], strlen(pre[i])))
            return 1;
    return strstr(n, "_window") != NULL; /* case-sensitive, like the engine's strstr */
}

static int dims_ok(uint32_t w, uint32_t h, uint32_t mips) {
    return w >= 1 && w <= 16384 && h >= 1 && h <= 16384 && mips <= 16;
}

/* make_texpack.vtex_ok_listed (io.c): 1 ok, 0 no, -1 undecided. vb: the first min(len,128) bytes */
static int vtex_ok_listed(const uint8_t *vb, uint32_t vlen, uint32_t osize) {
    uint32_t h[32];
    if (!dds_hdr(vb, vlen, h) || !osize)
        return -1;
    uint32_t bpb = bpb_of(h), w = h[4], hh = h[3], mips = h[7] ? h[7] : 1;
    if (!bpb || !dims_ok(w, hh, mips))
        return 0;
    if (dxt_chain(w, hh, mips, bpb) != vlen)
        return 0;
    int mipped = (h[2] & 0x20000) && h[7] > 1;
    for (uint32_t k = 1; k < 8; k++)
        if ((w << k) <= 16384 && (hh << k) <= 16384 && dxt_chain(w << k, hh << k, mipped ? mips + k : 1, bpb) == osize)
            return 1;
    return -1;
}

/* make_texpack.vtex_ok (io.c): full check against the original's header */
static int vtex_ok(const uint8_t *vb, uint32_t vlen, const uint8_t *ob, uint32_t olen) {
    uint32_t h[32], o[32];
    if (vlen < 128 || vlen > 64u * 1024 * 1024)
        return 0;
    if (!dds_hdr(vb, vlen, h) || !dds_hdr(ob, olen, o) || h[21] != o[21])
        return 0;
    uint32_t bpb = bpb_of(h), w = h[4], hh = h[3], mips = h[7] ? h[7] : 1;
    if (!bpb || !dims_ok(w, hh, mips))
        return 0;
    int mipped = (h[2] & 0x20000) && h[7] > 1;
    int omipped = (o[2] & 0x20000) && o[7] > 1;
    if (mipped != omipped)
        return 0;
    uint32_t k = 1;
    while (k < 8 && ((o[4] >> k) != w || (o[3] >> k) != hh))
        k++;
    if (k >= 8 || (mipped && o[7] != h[7] + k))
        return 0;
    return dxt_chain(w, hh, mips, bpb) == vlen;
}

/* make_texpack.tail_offset: first byte the port can upload (128 = stored whole) and the rule */
static uint32_t tail_offset(const char *name, const uint8_t *b, uint32_t len, int *rule) {
    uint32_t h[32];
    *rule = TEXPACK_R_ODD;
    if (!dds_hdr(b, len, h))
        return 128;
    uint32_t bpb = bpb_of(h), W = h[4], H = h[3], mc = h[7];
    if (!bpb || !dims_ok(W, H, mc))
        return 128;
    uint32_t levels = (h[2] & 0x20000) && mc > 1 ? mc : 1; /* warband.c last_dds_levels */
    if (levels == 1) {
        *rule = TEXPACK_R_NOMIP;
        return 128;
    }
    if (is_ui_texture(name)) {
        *rule = TEXPACK_R_UI;
        return 128;
    }
    if (128 + chain_sum(W, H, levels, bpb) != len) {
        *rule = TEXPACK_R_ODD;
        return 128;
    }
    uint32_t s0 = shrink_steps(W, H, TEX_MAX);
    if (s0 > levels - 1)
        s0 = levels - 1;
    if (!s0) {
        *rule = TEXPACK_R_SMALL;
        return 128;
    }
    *rule = TEXPACK_R_TAIL;
    return (uint32_t)(128 + chain_sum(W, H, s0, bpb));
}

/* ---- texpack.txt ----------------------------------------------------------------------------- */

typedef struct {
    const char *name;
    uint32_t orig, src_size, tail, off, stored, flags, crc;
} meta_row;

typedef struct {
    char *text;
    meta_row *row;
    uint32_t n, count, data_off, total, crc;
} meta;

static void meta_free(meta *m) {
    free(m->text);
    free(m->row);
    memset(m, 0, sizeof(*m));
}

static int parse_u32(char **p, uint32_t *v, int base) {
    while (**p == ' ')
        (*p)++;
    char *e;
    unsigned long x = strtoul(*p, &e, base);
    if (e == *p || (*e != ' ' && *e != 0) || x > 0xFFFFFFFFul)
        return 0;
    *v = (uint32_t)x;
    *p = e;
    return 1;
}

/* WBTPMETA 1
 * pack COUNT DATA_OFF TOTAL CRC32 MD5
 * ent ORIG SRC_SIZE TAIL OFF STORED FLAGS CRC32 NAME     (NAME: rest of the line)
 * '#' comments; numbers decimal, CRC32 8 hex digits. */
static int meta_load(meta *m, const char *path, char *err, size_t err_len) {
    memset(m, 0, sizeof(*m));
    int fd = open(path, O_RDONLY | O_BINARY);
    if (fd < 0) {
        seterr(err, err_len, STEP ": cannot open %s", path);
        return INST_E_MISSING;
    }
    struct stat st;
    if (fstat(fd, &st) || st.st_size <= 0 || st.st_size > (4 << 20)) {
        close(fd);
        seterr(err, err_len, STEP ": bad size of %s", path);
        return INST_E_BADINPUT;
    }
    uint32_t sz = (uint32_t)st.st_size;
    m->text = malloc(sz + 1);
    if (!m->text) {
        close(fd);
        return INST_E_NOMEM;
    }
    int r = inst_pread_all(fd, m->text, sz, 0);
    close(fd);
    if (r != INST_OK) {
        meta_free(m);
        seterr(err, err_len, STEP ": cannot read %s", path);
        return INST_E_IO;
    }
    m->text[sz] = 0;
    uint32_t lines = 1;
    for (uint32_t i = 0; i < sz; i++)
        lines += m->text[i] == '\n';
    m->row = calloc(lines, sizeof(*m->row));
    if (!m->row) {
        meta_free(m);
        return INST_E_NOMEM;
    }
    int have_magic = 0, have_pack = 0;
    uint32_t ln = 0;
    for (char *p = m->text; p && *p;) {
        char *nl = strchr(p, '\n');
        if (nl)
            *nl = 0;
        size_t l = strlen(p);
        if (l && p[l - 1] == '\r')
            p[--l] = 0;
        ln++;
        int ok = 1;
        if (!*p || *p == '#') {
        } else if (!have_magic) {
            ok = !strcmp(p, "WBTPMETA 1");
            have_magic = ok;
        } else if (!strncmp(p, "pack ", 5)) {
            char *q = p + 5;
            ok = parse_u32(&q, &m->count, 10) && parse_u32(&q, &m->data_off, 10) && parse_u32(&q, &m->total, 10) &&
                 parse_u32(&q, &m->crc, 16);
            have_pack = ok;
        } else if (!strncmp(p, "ent ", 4)) {
            meta_row *e = &m->row[m->n];
            char *q = p + 4;
            ok = parse_u32(&q, &e->orig, 10) && parse_u32(&q, &e->src_size, 10) && parse_u32(&q, &e->tail, 10) &&
                 parse_u32(&q, &e->off, 10) && parse_u32(&q, &e->stored, 10) && parse_u32(&q, &e->flags, 10) &&
                 parse_u32(&q, &e->crc, 16) && *q == ' ' && q[1];
            if (ok) {
                e->name = q + 1;
                m->n++;
            }
        } else {
            ok = 0;
        }
        if (!ok) {
            seterr(err, err_len, STEP ": %s line %u: not a version 1 texpack manifest row", path, ln);
            meta_free(m);
            return INST_E_BADINPUT;
        }
        p = nl ? nl + 1 : NULL;
    }
    if (!have_magic || !have_pack || !m->n || m->n != m->count) {
        seterr(err, err_len, STEP ": %s: incomplete manifest", path);
        meta_free(m);
        return INST_E_BADINPUT;
    }
    return INST_OK;
}

/* ---- the plan --------------------------------------------------------------------------------- */

typedef struct {
    const obbman_file *f;     /* main/Textures/<name> */
    const char *name;         /* the OBB's spelling, as make_texpack.py's listdir */
    int vtex;                 /* index into the vtex listing, or -1 */
    uint32_t src_size, tail, off, stored, flags, crc_expect;
    int has_expect;
    uint8_t hdr[128];         /* first min(src_size,128) bytes of the source */
} plan_ent;

typedef struct {
    char **name;
    uint32_t n;
} listing;

static void listing_free(listing *l) {
    for (uint32_t i = 0; i < l->n; i++)
        free(l->name[i]);
    free(l->name);
    l->name = NULL;
    l->n = 0;
}

/* vtex/ listing (make_texpack.py: {f.lower(): f for f in os.listdir(vtex)}); missing folder: empty */
static int listing_load(listing *l, const char *dir) {
    l->name = NULL;
    l->n = 0;
    DIR *d = opendir(dir);
    if (!d)
        return INST_OK;
    uint32_t cap = 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (de->d_name[0] == '.' && (!de->d_name[1] || (de->d_name[1] == '.' && !de->d_name[2])))
            continue;
        if (l->n == cap) {
            uint32_t nc = cap ? cap * 2 : 128;
            char **nn = realloc(l->name, nc * sizeof(char *));
            if (!nn) {
                closedir(d);
                listing_free(l);
                return INST_E_NOMEM;
            }
            l->name = nn;
            cap = nc;
        }
        if (!(l->name[l->n] = strdup(de->d_name))) {
            closedir(d);
            listing_free(l);
            return INST_E_NOMEM;
        }
        l->n++;
    }
    closedir(d);
    return INST_OK;
}

/* the last case-insensitive match wins, like the Python dict */
static int listing_find(const listing *l, const char *name) {
    int hit = -1;
    for (uint32_t i = 0; i < l->n; i++)
        if (!strcasecmp(l->name[i], name))
            hit = (int)i;
    return hit;
}

static int vtex_path(char *dst, const char *data_dir, const char *name) {
    int n = snprintf(dst, PATH_MAX_, "%s" VTEX_DIR "%s", data_dir, name);
    return n > 0 && n < PATH_MAX_;
}

static int is_tex_dds(const char *path) {
    size_t pl = sizeof(TEX_PREFIX) - 1;
    if (strncasecmp(path, TEX_PREFIX, pl))
        return 0;
    const char *n = path + pl;
    size_t l = strlen(n);
    return l > 4 && !strchr(n, '/') && !strcasecmp(n + l - 4, ".dds");
}

static int cmp_name(const void *a, const void *b) {
    return strcmp((*(const obbman_file *const *)a)->name, (*(const obbman_file *const *)b)->name);
}

typedef struct {
    const inst_ctx *ctx;
    inst_progress_fn cb;
    inst_texpack_info *info;
    obbsrc src;
    listing vt;
    plan_ent *e;
    uint32_t n, n_all, data_off, total;
    uint8_t *hdr;             /* header + index, data_off bytes */
    uint8_t *buf;
    uint32_t bufsz;
} job;

/* Source decision and tail of one entry (make_texpack.main's loop body) */
static int plan_one(job *j, plan_ent *p) {
    const obbsrc *s = &j->src;
    uint8_t ob[128];
    uint32_t osize = p->f->size, on = osize < 128 ? osize : 128;
    memset(ob, 0, sizeof(ob));
    if (on && obbsrc_read(s, p->f, 0, ob, on) != (int)on) {
        seterr(j->ctx->err, j->ctx->err_len, STEP ": OBB read error at %s", p->f->name);
        return INST_E_IO;
    }
    j->info->read_bytes += on;
    memcpy(p->hdr, ob, sizeof(ob));
    p->src_size = osize;
    p->flags = 0;
    p->vtex = -1;
    int v = listing_find(&j->vt, p->name);
    if (v >= 0) {
        char path[PATH_MAX_];
        uint8_t vb[128];
        memset(vb, 0, sizeof(vb));
        int fd = vtex_path(path, j->ctx->data_dir, j->vt.name[v]) ? open(path, O_RDONLY | O_BINARY) : -1;
        struct stat st;
        /* the Python would fail on an unreadable vtex entry; here it just is not used */
        if (fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode) && (uint64_t)st.st_size < 0x80000000ull) {
            uint32_t vlen = (uint32_t)st.st_size, vn = vlen < 128 ? vlen : 128;
            if (!vn || inst_pread_all(fd, vb, vn, 0) == INST_OK) {
                j->info->read_bytes += vn;
                int ok = vtex_ok_listed(vb, vlen, osize);
                if (ok < 0)
                    ok = vtex_ok(vb, vlen, ob, osize);
                if (ok) {
                    memcpy(p->hdr, vb, sizeof(vb));
                    p->src_size = vlen;
                    p->flags = 1;
                    p->vtex = v;
                }
            }
        }
        if (fd >= 0)
            close(fd);
    }
    int rule;
    p->tail = tail_offset(p->name, p->hdr, p->src_size, &rule);
    p->stored = p->tail > 128 ? 128 + p->src_size - p->tail : p->src_size;
    if (p->src_size < 128)
        p->tail = 128; /* stored whole; the device rejects it by its sizes */
    j->info->rules[rule]++;
    return INST_OK;
}

static int build_plan(job *j, const obbman *om, const meta *mt) {
    const obbman_obb *mo = &om->obb[OBB_MAIN];
    uint32_t ntex = 0;
    for (uint32_t i = 0; i < mo->nf; i++)
        ntex += is_tex_dds(mo->f[i].name);
    const obbman_file **extra = calloc(ntex ? ntex : 1, sizeof(*extra));
    uint8_t *used = calloc(mo->nf ? mo->nf : 1, 1);
    j->e = calloc(mt->n + ntex + 1, sizeof(*j->e));
    if (!extra || !used || !j->e) {
        free(extra);
        free(used);
        return INST_E_NOMEM;
    }
    /* boot order from the manifest (names the OBB does not have are dropped, like the Python's byl) */
    char path[PATH_MAX_];
    uint32_t n = 0;
    for (uint32_t i = 0; i < mt->n; i++) {
        if (snprintf(path, sizeof(path), TEX_PREFIX "%s", mt->row[i].name) >= (int)sizeof(path))
            continue;
        const obbman_file *f = obbman_find(om, path);
        if (!f || !is_tex_dds(f->name) || used[f - mo->f])
            continue;
        used[f - mo->f] = 1;
        j->e[n].f = f;
        j->e[n].name = f->name + sizeof(TEX_PREFIX) - 1;
        n++;
    }
    /* the rest, sorted by name (none with the original OBB) */
    uint32_t nx = 0;
    for (uint32_t i = 0; i < mo->nf; i++)
        if (is_tex_dds(mo->f[i].name) && !used[i])
            extra[nx++] = &mo->f[i];
    qsort(extra, nx, sizeof(*extra), cmp_name);
    for (uint32_t i = 0; i < nx; i++) {
        j->e[n].f = extra[i];
        j->e[n].name = extra[i]->name + sizeof(TEX_PREFIX) - 1;
        n++;
    }
    free(extra);
    free(used);
    j->info->extra = nx;
    j->n_all = n;

    /* sources, tails, offsets */
    j->data_off = align_up(32 + n * ENT);
    uint32_t off = j->data_off, w = 0;
    for (uint32_t i = 0; i < n; i++) {
        plan_ent *p = &j->e[i];
        if (strlen(p->name) >= NAME_LEN)
            continue; /* make_texpack.py: "name too long, not packed" */
        int r = plan_one(j, p);
        if (r != INST_OK)
            return r;
        if ((uint64_t)off + p->stored + ALIGN > 0xFFFFFFFFull) {
            seterr(j->ctx->err, j->ctx->err_len, STEP ": pack larger than 4 GB");
            return INST_E_BADINPUT;
        }
        p->off = off;
        off = align_up(off + p->stored);
        j->info->from_vtex += p->flags & 1;
        if (w != i)
            j->e[w] = *p;
        w++;
    }
    j->n = w;
    j->total = off;

    /* compare with the manifest */
    uint32_t matched = 0;
    for (uint32_t i = 0; i < j->n; i++) {
        plan_ent *p = &j->e[i];
        if (i < mt->n) {
            const meta_row *r = &mt->row[i];
            if (!strcmp(r->name, p->name) && r->orig == p->f->size && r->src_size == p->src_size && r->tail == p->tail &&
                r->off == p->off && r->stored == p->stored && r->flags == p->flags) {
                p->has_expect = 1;
                p->crc_expect = r->crc;
                matched++;
            }
        }
    }
    j->info->meta_rows = mt->n;
    j->info->matched = matched;
    j->info->entries = j->n;
    j->info->total = j->total;
    j->info->expect_known = matched == mt->n && j->n == mt->n && j->data_off == mt->data_off && j->total == mt->total;
    j->info->expect_crc = j->info->expect_known ? mt->crc : 0;

    /* header + index */
    j->hdr = calloc(1, j->data_off);
    if (!j->hdr)
        return INST_E_NOMEM;
    memcpy(j->hdr, "WBTP", 4);
    uint32_t hv[7] = { 1, j->n, ENT, 32, j->data_off, j->total, 0 };
    for (int i = 0; i < 7; i++)
        wr32(j->hdr + 4 + 4 * i, hv[i]);
    for (uint32_t i = 0; i < j->n; i++) {
        uint8_t *x = j->hdr + 32 + i * ENT;
        const plan_ent *p = &j->e[i];
        memcpy(x, p->name, strlen(p->name)); /* NUL padded by calloc */
        uint32_t v[6] = { p->f->size, p->src_size, p->tail, p->off, p->stored, p->flags };
        for (int k = 0; k < 6; k++)
            wr32(x + NAME_LEN + 4 * k, v[k]);
    }
    return INST_OK;
}

/* ---- existing output ------------------------------------------------------------------------- */

/* 1: out has the computed size and header+index, and (if known) the expected CRC32. 0: rebuild.
 * INST_E_CANCEL when the callback stops the check. */
static int existing_ok(job *j, const char *out) {
    int fd = open(out, O_RDONLY | O_BINARY);
    if (fd < 0)
        return 0;
    struct stat st;
    int ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && (uint64_t)st.st_size == j->total && j->info->expect_known;
    uint32_t c = 0;
    if (ok) {
        uLong crc = crc32(0L, Z_NULL, 0);
        uint32_t pos = 0;
        while (ok && pos < j->total) {
            uint32_t n = j->total - pos < j->bufsz ? j->total - pos : j->bufsz;
            if (inst_pread_all(fd, j->buf, n, pos) != INST_OK) {
                ok = 0;
                break;
            }
            /* header + index first: a stale pack is rejected after one read */
            if (pos < j->data_off) {
                uint32_t m = j->data_off - pos < n ? j->data_off - pos : n;
                if (memcmp(j->buf, j->hdr + pos, m)) {
                    ok = 0;
                    break;
                }
            }
            crc = crc32(crc, j->buf, n);
            pos += n;
            j->info->read_bytes += n;
            if (j->cb && j->cb(j->ctx, STEP, pos, j->total)) {
                close(fd);
                return INST_E_CANCEL;
            }
        }
        c = (uint32_t)crc;
        ok = ok && c == j->info->expect_crc;
    }
    close(fd);
    if (ok)
        j->info->crc = c;
    return ok;
}

/* ---- writer ---------------------------------------------------------------------------------- */

typedef struct {
    int fd;
    uint32_t fill, pos;       /* bytes in buf; file bytes written */
    uLong crc;                /* whole file, in file order (header+index known in advance) */
} wstate;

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

static int flush(job *j, wstate *w) {
    if (!w->fill)
        return INST_OK;
    if (write_all(w->fd, j->buf, w->fill)) {
        seterr(j->ctx->err, j->ctx->err_len, STEP ": write error (card full?)");
        return INST_E_IO;
    }
    /* CRC32 in file order: the header+index area is zero here and written last, so take its bytes */
    uint32_t h = w->pos < j->data_off ? j->data_off - w->pos : 0;
    if (h > w->fill)
        h = w->fill;
    if (h)
        w->crc = crc32(w->crc, j->hdr + w->pos, h);
    w->crc = crc32(w->crc, j->buf + h, w->fill - h);
    w->pos += w->fill;
    w->fill = 0;
    if (j->cb && j->cb(j->ctx, STEP, w->pos, j->total))
        return INST_E_CANCEL;
    return INST_OK;
}

/* n zero bytes (the area the index goes into, alignment gaps) */
static int put_zero(job *j, wstate *w, uint32_t n) {
    while (n) {
        uint32_t k = j->bufsz - w->fill < n ? j->bufsz - w->fill : n;
        memset(j->buf + w->fill, 0, k);
        w->fill += k;
        n -= k;
        if (w->fill == j->bufsz) {
            int r = flush(j, w);
            if (r)
                return r;
        }
    }
    return INST_OK;
}

/* [off, off+n) of the source straight into the write buffer; *ecrc runs over the entry */
static int put_src(job *j, wstate *w, const plan_ent *p, int vfd, uint32_t off, uint32_t n, uLong *ecrc) {
    while (n) {
        uint32_t k = j->bufsz - w->fill < n ? j->bufsz - w->fill : n;
        uint8_t *d = j->buf + w->fill;
        int bad = vfd >= 0 ? inst_pread_all(vfd, d, k, off) != INST_OK : obbsrc_read(&j->src, p->f, off, d, k) != (int)k;
        if (bad) {
            seterr(j->ctx->err, j->ctx->err_len, STEP ": read error at %s%s", vfd >= 0 ? VTEX_DIR : "", vfd >= 0 ? p->name : p->f->name);
            return INST_E_IO;
        }
        *ecrc = crc32(*ecrc, d, k);
        j->info->read_bytes += k;
        w->fill += k;
        off += k;
        n -= k;
        if (w->fill == j->bufsz) {
            int r = flush(j, w);
            if (r)
                return r;
        }
    }
    return INST_OK;
}

static int write_entry(job *j, wstate *w, const plan_ent *p) {
    int vfd = -1, r;
    if (p->flags & 1) {
        char path[PATH_MAX_];
        struct stat st;
        vfd = vtex_path(path, j->ctx->data_dir, j->vt.name[p->vtex]) ? open(path, O_RDONLY | O_BINARY) : -1;
        if (vfd < 0 || fstat(vfd, &st) || (uint64_t)st.st_size != p->src_size) {
            if (vfd >= 0)
                close(vfd);
            seterr(j->ctx->err, j->ctx->err_len, STEP ": " VTEX_DIR "%s changed while packing", p->name);
            return INST_E_BADINPUT;
        }
    }
    uLong ecrc = crc32(0L, Z_NULL, 0);
    if (p->src_size < 128 || p->tail == 128) {
        r = put_src(j, w, p, vfd, 0, p->src_size, &ecrc);
    } else {
        r = put_src(j, w, p, vfd, 0, 128, &ecrc);
        if (!r)
            r = put_src(j, w, p, vfd, p->tail, p->src_size - p->tail, &ecrc);
    }
    if (vfd >= 0)
        close(vfd);
    if (r)
        return r;
    if (p->has_expect && (uint32_t)ecrc != p->crc_expect) {
        if (p->flags & 1)
            seterr(j->ctx->err, j->ctx->err_len, STEP ": " VTEX_DIR "%s is damaged (CRC32 mismatch)", p->name);
        else
            seterr(j->ctx->err, j->ctx->err_len, STEP ": CRC32 mismatch in %s, the OBB is damaged", p->f->name);
        return INST_E_BADINPUT;
    }
    return INST_OK;
}

static int write_pack(job *j, const char *tmp, uint32_t *crc) {
    wstate w = { open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0666), 0, 0, crc32(0L, Z_NULL, 0) };
    if (w.fd < 0) {
        seterr(j->ctx->err, j->ctx->err_len, STEP ": cannot create %s", tmp);
        return INST_E_IO;
    }
    /* header + index go in last; until then the area is zero, so a .tmp is never a valid pack */
    int r = put_zero(j, &w, j->data_off);
    for (uint32_t i = 0; !r && i < j->n; i++) {
        const plan_ent *p = &j->e[i];
        uint32_t at = w.pos + w.fill;
        if (at > p->off) {
            seterr(j->ctx->err, j->ctx->err_len, STEP ": internal layout error at %s", p->name);
            r = INST_E_VERIFY;
            break;
        }
        r = put_zero(j, &w, p->off - at);
        if (!r)
            r = write_entry(j, &w, p);
    }
    if (!r)
        r = put_zero(j, &w, j->total - (w.pos + w.fill));
    if (!r)
        r = flush(j, &w);
    if (!r && (lseek(w.fd, 0, SEEK_SET) != 0 || write_all(w.fd, j->hdr, j->data_off))) {
        seterr(j->ctx->err, j->ctx->err_len, STEP ": write error (card full?)");
        r = INST_E_IO;
    }
    if (close(w.fd) && !r) {
        seterr(j->ctx->err, j->ctx->err_len, STEP ": write error (card full?)");
        r = INST_E_IO;
    }
    struct stat st;
    if (!r && (stat(tmp, &st) || (uint64_t)st.st_size != j->total)) {
        seterr(j->ctx->err, j->ctx->err_len, STEP ": %s has the wrong size after writing", tmp);
        r = INST_E_VERIFY;
    }
    *crc = (uint32_t)w.crc;
    return r;
}

/* ---- the step -------------------------------------------------------------------------------- */

int inst_texpack_ex(const inst_ctx *ctx, inst_progress_fn cb, inst_texpack_info *info) {
    inst_texpack_info dummy;
    if (!info)
        info = &dummy;
    memset(info, 0, sizeof(*info));
    job j;
    memset(&j, 0, sizeof(j));
    j.ctx = ctx;
    j.cb = cb;
    j.info = info;
    j.src.fd[0] = j.src.fd[1] = -1;
    obbman om;
    meta mt;
    memset(&om, 0, sizeof(om));
    memset(&mt, 0, sizeof(mt));
    char path[PATH_MAX_], out[PATH_MAX_], tmp[PATH_MAX_];
    int r;

    if (snprintf(out, sizeof(out), "%s" TEXPACK_FILE, ctx->data_dir) >= (int)sizeof(out) ||
        snprintf(tmp, sizeof(tmp), "%s" TEXPACK_FILE ".tmp", ctx->data_dir) >= (int)sizeof(tmp)) {
        seterr(ctx->err, ctx->err_len, STEP ": path too long");
        return INST_E_IO;
    }
    snprintf(path, sizeof(path), "%s" OBBMAN_FILE, ctx->meta_dir);
    if ((r = obbman_load(&om, path, ctx->err, ctx->err_len)) != INST_OK)
        return r;
    snprintf(path, sizeof(path), "%s" TEXPACK_META_FILE, ctx->meta_dir);
    if ((r = meta_load(&mt, path, ctx->err, ctx->err_len)) != INST_OK)
        goto done;
    if ((r = obbsrc_open(&j.src, &om, ctx->main_obb, ctx->patch_obb)) != INST_OK) {
        seterr(ctx->err, ctx->err_len, STEP ": %s", r == INST_E_VERSION ? "OBB has the wrong size" : "cannot open the OBBs");
        goto done;
    }
    snprintf(path, sizeof(path), "%s" VTEX_DIR, ctx->data_dir);
    if ((r = listing_load(&j.vt, path)) != INST_OK)
        goto done;
    j.bufsz = OBUF_SIZE;
    while (!(j.buf = malloc(j.bufsz)) && j.bufsz > OBUF_MIN)
        j.bufsz /= 2;
    if (!j.buf) {
        r = INST_E_NOMEM;
        goto done;
    }
    if ((r = build_plan(&j, &om, &mt)) != INST_OK)
        goto done;
    if (!j.n) {
        seterr(ctx->err, ctx->err_len, STEP ": no main/Textures .dds in the OBB");
        r = INST_E_BADINPUT;
        goto done;
    }

    if (!ctx->force) {
        int e = existing_ok(&j, out);
        if (e < 0) {
            r = e;
            goto done;
        }
        if (e) {
            r = INST_SKIPPED;
            goto done;
        }
    }

    uint32_t c = 0;
    r = write_pack(&j, tmp, &c);
    info->crc = c;
    if (r == INST_OK && info->expect_known && c != info->expect_crc) {
        seterr(ctx->err, ctx->err_len, STEP ": written pack CRC32 %08x, expected %08x", c, info->expect_crc);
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
    if (j.src.fd[0] >= 0 || j.src.fd[1] >= 0)
        obbsrc_close(&j.src);
    listing_free(&j.vt);
    free(j.e);
    free(j.hdr);
    free(j.buf);
    meta_free(&mt);
    obbman_free(&om);
    return r;
}

int inst_texpack(const inst_ctx *ctx, inst_progress_fn cb) { return inst_texpack_ex(ctx, cb, NULL); }

/* Cheap presence check, no OBB access: ctx->data_dir/texpack.bin has the manifest's size and
 * header+index (reads about 56 KB). 1 yes, 0 no (missing, other size, other index), or a negative
 * INST_E_* code for the manifest. Contents are not checked; inst_texpack does that. */
int inst_texpack_quick(const inst_ctx *ctx) {
    meta mt;
    char path[PATH_MAX_];
    snprintf(path, sizeof(path), "%s" TEXPACK_META_FILE, ctx->meta_dir);
    int r = meta_load(&mt, path, ctx->err, ctx->err_len);
    if (r != INST_OK)
        return r;
    uint8_t *want = mt.data_off >= 32 + mt.n * ENT ? calloc(1, mt.data_off) : NULL;
    uint8_t *got = want ? malloc(mt.data_off) : NULL;
    if (!want || !got) {
        free(want);
        free(got);
        r = mt.data_off >= 32 + mt.n * ENT ? INST_E_NOMEM : INST_E_BADINPUT;
        meta_free(&mt);
        return r;
    }
    memcpy(want, "WBTP", 4);
    uint32_t hv[7] = { 1, mt.n, ENT, 32, mt.data_off, mt.total, 0 };
    for (int i = 0; i < 7; i++)
        wr32(want + 4 + 4 * i, hv[i]);
    int ok = 1;
    for (uint32_t i = 0; i < mt.n; i++) {
        uint8_t *x = want + 32 + i * ENT;
        const meta_row *e = &mt.row[i];
        size_t l = strlen(e->name);
        if (l >= NAME_LEN) {
            ok = 0;
            break;
        }
        memcpy(x, e->name, l);
        uint32_t v[6] = { e->orig, e->src_size, e->tail, e->off, e->stored, e->flags };
        for (int k = 0; k < 6; k++)
            wr32(x + NAME_LEN + 4 * k, v[k]);
    }
    snprintf(path, sizeof(path), "%s" TEXPACK_FILE, ctx->data_dir);
    int fd = ok ? open(path, O_RDONLY | O_BINARY) : -1;
    struct stat st;
    ok = fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode) && (uint64_t)st.st_size == mt.total &&
         inst_pread_all(fd, got, mt.data_off, 0) == INST_OK && !memcmp(got, want, mt.data_off);
    if (fd >= 0)
        close(fd);
    free(want);
    free(got);
    meta_free(&mt);
    return ok;
}
