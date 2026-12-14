/* install/hgpack.c - installer step "hgpack", see hgpack.h.
 *
 * Port of extras/scripts/make_hgpack.py (with the rules it takes from make_texpack.py,
 * make_vtex.py and io.c's vtex checks); every function below names the Python function it
 * mirrors. Keep them in step. The device-side reader is reimpl/io.c hgpack_load and
 * source/texpack.c hgpack_serve / hp_tail. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <zlib.h>

#include "inst.h"
#include "obbman.h"
#include "hgpack.h"

#ifndef O_BINARY
#define O_BINARY 0
#endif

/* source/dxtscale.c, linked unchanged */
int dxt_downscale(int fmt, const uint8_t *src, int w, int h, int s, uint8_t *dst, int dst_cap);

#define STEP "hgpack"
#define TEX_PREFIX "main/Textures/"
#define VTEX_DIR "vtex/"
#define PATH_MAX_ 320
#define MAGIC "WBHG"
#define ENT 64
#define NAME_LEN 36
#define ALIGN 512u
#define MAX_ROWS 64             /* io.c HGP_MAX is 32 */
#define SRC_MAX (64u << 20)
#define DXT_BUF (256 * 1024)    /* warband.c dxt_buf = make_vtex.py DXT_BUF */
#define DDSD_MIPMAPCOUNT 0x20000u
#define DDPF_FOURCC 0x4u
#define FMT_DXT1_RGBA 0x83F1    /* make_vtex.py GL_FMT */
#define FMT_DXT3 0x83F2
#define FMT_DXT5 0x83F3
#define CBUF (256u << 10)       /* existing-pack check and zero fill */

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

/* ---- DDS rules (make_texpack.py / make_vtex.py / io.c) ----------------------------------------- */

/* make_texpack.dds_hdr (io.c dds_hdr): plain DDS with a FOURCC pixel format, no cube/volume */
static int dds_hdr(const uint8_t *b, uint32_t len, uint32_t h[32]) {
    if (len < 128 || memcmp(b, "DDS ", 4) || rd32(b, 4) != 124 || !(rd32(b, 80) & 4) || rd32(b, 112))
        return 0;
    for (int i = 0; i < 32; i++)
        h[i] = rd32(b, 4 * i);
    return 1;
}

/* make_texpack.bpb_of */
static uint32_t bpb_fourcc(uint32_t cc) {
    switch (cc) {
    case 0x31545844: return 8;  /* DXT1 */
    case 0x33545844: return 16; /* DXT3 */
    case 0x35545844: return 16; /* DXT5 */
    default: return 0;
    }
}

/* make_vtex.level_size */
static uint64_t level_size(uint32_t w, uint32_t h, uint32_t bpb) {
    uint64_t bw = (w + 3) / 4, bh = (h + 3) / 4;
    return (bw ? bw : 1) * (bh ? bh : 1) * bpb;
}

/* sum(make_vtex.chain(w, h, n, bpb)) */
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

/* make_texpack.vtex_ok_listed (io.c): 1 ok, 0 no, -1 undecided. vb: the first min(vlen,128) bytes */
static int vtex_ok_listed(const uint8_t *vb, uint32_t vlen, uint32_t osize) {
    uint32_t h[32];
    if (!dds_hdr(vb, vlen, h) || !osize)
        return -1;
    uint32_t bpb = bpb_fourcc(h[21]), w = h[4], hh = h[3], mips = h[7] ? h[7] : 1;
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
    if (vlen < 128 || vlen > SRC_MAX)
        return 0;
    if (!dds_hdr(vb, vlen, h) || !dds_hdr(ob, olen, o) || h[21] != o[21])
        return 0;
    uint32_t bpb = bpb_fourcc(h[21]), w = h[4], hh = h[3], mips = h[7] ? h[7] : 1;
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

/* make_hgpack.hires_tail (texpack.c hires_partial / hp_tail): tail offset, or 0 when
 * hires_partial falls back to the engine's loader. b: first min(len,128) bytes. */
static uint32_t hires_tail(const uint8_t *b, uint32_t len, uint32_t cap) {
    if (len < 128)
        return 0;
    uint32_t h[32];
    for (int i = 0; i < 32; i++)
        h[i] = rd32(b, 4 * i);
    if (h[0] != 0x20534444 || h[1] != 124 || !(h[2] & 0x20000) || h[7] < 2 || (h[28] & 0x200) || (h[28] & 0x200000))
        return 0;
    uint32_t bpb = bpb_fourcc(h[21]);
    if (!bpb || !(h[20] & 4))
        return 0;
    uint32_t w = h[4], hh = h[3], s = 0;
    while (s < 32 && ((w >> s) > cap || (hh >> s) > cap) && (w >> s) > 4 && (hh >> s) > 4)
        s++;
    if (s >= h[7])
        s = 0;
    uint64_t off = 128;
    for (uint32_t lv = 0; lv < s; lv++) {
        uint32_t lw = w >> lv, lh = hh >> lv;
        off += level_size(lw ? lw : 1, lh ? lh : 1, bpb);
    }
    if (len <= off || len > SRC_MAX)
        return 0;
    return (uint32_t)off;
}

/* make_hgpack.prescale, decided from the header alone: 1 when tex_upload's mipless branch would
 * downscale this file under the cap (and dxt_downscale accepts it), with what the call needs and
 * the stored length; 0 when the file is stored as it is. */
typedef struct { uint32_t w, h, s, bpb, out_len; int fmt; } prescale_t;

static int prescale_plan(const char *name, const uint8_t *b, uint32_t len, uint32_t cap, prescale_t *p) {
    if (len < 128 || memcmp(b, "DDS ", 4))
        return 0;
    uint32_t hsize = rd32(b, 4), fl = rd32(b, 8), H = rd32(b, 12), W = rd32(b, 16), mc = rd32(b, 28);
    uint32_t pff = rd32(b, 80), cc = rd32(b, 84), caps2 = rd32(b, 112);
    uint32_t bpb = bpb_fourcc(cc);
    if (hsize != 124 || !(pff & DDPF_FOURCC) || !bpb || caps2 || mc > 16)
        return 0;
    if (((fl & DDSD_MIPMAPCOUNT) && mc > 1) || is_ui_texture(name))
        return 0;
    if (!(W >= 1 && W <= 16384 && H >= 1 && H <= 16384) || len != 128 + level_size(W, H, bpb))
        return 0;
    uint32_t s = shrink_steps(W, H, cap);
    if (!s || level_size(W >> s, H >> s, 16) > DXT_BUF) /* tex_upload's 16 B/block check */
        return 0;
    /* make_vtex.dxt_downscale / dxtscale.c refusals (the Python returns None, prescale too) */
    uint32_t nw = W >> s, nh = H >> s;
    if (s > 3 || (W & 3) || (H & 3) || (nw & 3) || (nh & 3) || nw < 4 || nh < 4 || (nw / 4) * (nh / 4) * bpb > DXT_BUF)
        return 0;
    p->w = W;
    p->h = H;
    p->s = s;
    p->bpb = bpb;
    p->fmt = bpb == 8 ? FMT_DXT1_RGBA : cc == 0x33545844 ? FMT_DXT3 : FMT_DXT5;
    p->out_len = 128 + (nw / 4) * (nh / 4) * bpb;
    return 1;
}

/* ---- hgpack.txt -------------------------------------------------------------------------------- */

typedef struct {
    const char *name;
    uint32_t cap, flags, orig, src_size, tail, off, stored, crc;
} meta_row;

typedef struct {
    char *text;
    meta_row row[MAX_ROWS];
    uint32_t n, count, data_off, total, crc;
} meta;

static void meta_free(meta *m) {
    free(m->text);
    m->text = NULL;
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

/* WBHGMETA 1
 * pack COUNT DATA_OFF TOTAL CRC32 MD5
 * ent CAP FLAGS ORIG SRC_SIZE TAIL OFF STORED CRC32 NAME     (NAME: rest of the line)
 * '#' comments; numbers decimal, CRC32 8 hex digits. */
static int meta_load(meta *m, const char *path, char *err, size_t err_len) {
    memset(m, 0, sizeof(*m));
    int fd = open(path, O_RDONLY | O_BINARY);
    if (fd < 0) {
        seterr(err, err_len, STEP ": cannot open %s", path);
        return INST_E_MISSING;
    }
    struct stat st;
    if (fstat(fd, &st) || st.st_size <= 0 || st.st_size > (64 << 10)) {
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
            ok = !strcmp(p, "WBHGMETA 1");
            have_magic = ok;
        } else if (!strncmp(p, "pack ", 5)) {
            char *q = p + 5;
            ok = parse_u32(&q, &m->count, 10) && parse_u32(&q, &m->data_off, 10) && parse_u32(&q, &m->total, 10) &&
                 parse_u32(&q, &m->crc, 16);
            have_pack = ok;
        } else if (!strncmp(p, "ent ", 4) && m->n < MAX_ROWS) {
            meta_row *e = &m->row[m->n];
            char *q = p + 4;
            ok = parse_u32(&q, &e->cap, 10) && parse_u32(&q, &e->flags, 10) && parse_u32(&q, &e->orig, 10) &&
                 parse_u32(&q, &e->src_size, 10) && parse_u32(&q, &e->tail, 10) && parse_u32(&q, &e->off, 10) &&
                 parse_u32(&q, &e->stored, 10) && parse_u32(&q, &e->crc, 16) && *q == ' ' && q[1] &&
                 strlen(q + 1) < NAME_LEN && !strchr(q + 1, '/') && e->cap >= 4 && e->cap <= 16384;
            if (ok) {
                e->name = q + 1;
                m->n++;
            }
        } else {
            ok = 0;
        }
        if (!ok) {
            seterr(err, err_len, STEP ": %s line %u: not a version 1 hgpack manifest row", path, ln);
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

/* header + index as the manifest lists them (inst_hgpack_quick), data_off bytes */
static uint8_t *meta_index(const meta *m) {
    if (m->data_off < 32 + m->n * ENT || m->data_off > (64u << 10))
        return NULL;
    uint8_t *x = calloc(1, m->data_off);
    if (!x)
        return NULL;
    memcpy(x, MAGIC, 4);
    uint32_t hv[7] = { 1, m->n, ENT, 32, m->data_off, m->total, 0 };
    for (int i = 0; i < 7; i++)
        wr32(x + 4 + 4 * i, hv[i]);
    for (uint32_t i = 0; i < m->n; i++) {
        const meta_row *e = &m->row[i];
        uint8_t *d = x + 32 + i * ENT;
        memcpy(d, e->name, strlen(e->name));
        uint32_t v[7] = { e->cap, e->flags, e->orig, e->src_size, e->tail, e->off, e->stored };
        for (int k = 0; k < 7; k++)
            wr32(d + NAME_LEN + 4 * k, v[k]);
    }
    return x;
}

/* ---- the plan ---------------------------------------------------------------------------------- */

typedef struct {
    const obbman_file *f;     /* main/Textures/<name> */
    const char *name;         /* the OBB's spelling (make_hgpack.py: the listdir name) */
    char vname[NAME_LEN + 64];/* vtex/ file name when flags & 1 */
    uint32_t cap, flags, src_size, tail, off, stored, crc_expect;
    int has_expect, off_match;
    prescale_t ps;
    uint8_t hdr[128];         /* first min(src_size,128) bytes of the source */
} plan_ent;

typedef struct {
    const inst_ctx *ctx;
    inst_progress_fn cb;
    inst_hgpack_info *info;
    obbsrc src;
    char **vt;                /* vtex/ listing */
    uint32_t nvt;
    plan_ent e[MAX_ROWS];
    uint32_t n, data_off, total;
    uint8_t *hdr;             /* header + index, data_off bytes */
    uint8_t *cbuf;            /* CBUF */
} job;

static void listing_free(job *j) {
    for (uint32_t i = 0; i < j->nvt; i++)
        free(j->vt[i]);
    free(j->vt);
    j->vt = NULL;
    j->nvt = 0;
}

/* vtex/ listing (make_hgpack.py: {f.lower(): f for f in os.listdir(vtex)}); missing folder: empty */
static int listing_load(job *j, const char *dir) {
    DIR *d = opendir(dir);
    if (!d)
        return INST_OK;
    uint32_t cap = 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (de->d_name[0] == '.' && (!de->d_name[1] || (de->d_name[1] == '.' && !de->d_name[2])))
            continue;
        if (j->nvt == cap) {
            uint32_t nc = cap ? cap * 2 : 128;
            char **nn = realloc(j->vt, nc * sizeof(char *));
            if (!nn) {
                closedir(d);
                listing_free(j);
                return INST_E_NOMEM;
            }
            j->vt = nn;
            cap = nc;
        }
        if (!(j->vt[j->nvt] = strdup(de->d_name))) {
            closedir(d);
            listing_free(j);
            return INST_E_NOMEM;
        }
        j->nvt++;
    }
    closedir(d);
    return INST_OK;
}

/* the last case-insensitive match wins, like the Python dict */
static const char *listing_find(const job *j, const char *name) {
    const char *hit = NULL;
    for (uint32_t i = 0; i < j->nvt; i++)
        if (!strcasecmp(j->vt[i], name))
            hit = j->vt[i];
    return hit;
}

static int open_vtex(const job *j, const char *vname, uint32_t *len) {
    char path[PATH_MAX_];
    int n = snprintf(path, sizeof(path), "%s" VTEX_DIR "%s", j->ctx->data_dir, vname);
    if (n <= 0 || n >= (int)sizeof(path))
        return -1;
    int fd = open(path, O_RDONLY | O_BINARY);
    struct stat st;
    if (fd >= 0 && (fstat(fd, &st) || !S_ISREG(st.st_mode) || (uint64_t)st.st_size > SRC_MAX)) {
        close(fd);
        fd = -1;
    }
    if (fd >= 0)
        *len = (uint32_t)st.st_size;
    return fd;
}

/* Source, tail, flags, stored length of one entry (make_hgpack.main's loop body) */
static int plan_one(job *j, plan_ent *p) {
    uint8_t ob[128];
    uint32_t osize = p->f->size, on = osize < 128 ? osize : 128;
    memset(ob, 0, sizeof(ob));
    if (on && obbsrc_read(&j->src, p->f, 0, ob, on) != (int)on) {
        seterr(j->ctx->err, j->ctx->err_len, STEP ": OBB read error at %s", p->f->name);
        return INST_E_IO;
    }
    j->info->read_bytes += on;
    memcpy(p->hdr, ob, sizeof(ob));
    p->src_size = osize;
    p->flags = 0;
    const char *v = strncasecmp(p->name, "skybox", 6) ? listing_find(j, p->name) : NULL;
    if (v) {
        uint8_t vb[128];
        uint32_t vlen = 0;
        memset(vb, 0, sizeof(vb));
        int fd = open_vtex(j, v, &vlen);
        /* the Python would fail on an unreadable vtex entry; here it just is not used */
        if (fd >= 0) {
            uint32_t vn = vlen < 128 ? vlen : 128;
            if (!vn || inst_pread_all(fd, vb, vn, 0) == INST_OK) {
                j->info->read_bytes += vn;
                int ok = vtex_ok_listed(vb, vlen, osize);
                if (ok < 0)
                    ok = vtex_ok(vb, vlen, ob, osize);
                if (ok) {
                    memcpy(p->hdr, vb, sizeof(vb));
                    p->src_size = vlen;
                    p->flags = 1;
                    snprintf(p->vname, sizeof(p->vname), "%s", v);
                }
            }
            close(fd);
        }
    }
    p->tail = hires_tail(p->hdr, p->src_size, p->cap);
    if (!p->tail) {
        p->tail = 128;
        p->flags |= 2;
        p->stored = p->src_size;
        if (prescale_plan(p->name, p->hdr, p->src_size, p->cap, &p->ps)) {
            p->flags |= 4;
            p->stored = p->ps.out_len;
        }
    } else {
        p->stored = 128 + p->src_size - p->tail;
    }
    return INST_OK;
}

static int build_plan(job *j, const obbman *om, const meta *mt) {
    char path[PATH_MAX_];
    uint32_t n = 0;
    for (uint32_t i = 0; i < mt->n; i++) {
        snprintf(path, sizeof(path), TEX_PREFIX "%s", mt->row[i].name);
        const obbman_file *f = obbman_find(om, path);
        if (!f || f->slot != OBB_MAIN || strchr(f->name + sizeof(TEX_PREFIX) - 1, '/')) {
            j->info->missing++; /* make_hgpack.py: "not in main/Textures, skipped" */
            continue;
        }
        plan_ent *p = &j->e[n];
        memset(p, 0, sizeof(*p));
        p->f = f;
        p->name = f->name + sizeof(TEX_PREFIX) - 1;
        p->cap = mt->row[i].cap;
        if (strlen(p->name) >= NAME_LEN) {
            seterr(j->ctx->err, j->ctx->err_len, STEP ": name too long: %s", p->name);
            return INST_E_BADINPUT;
        }
        int r = plan_one(j, p);
        if (r != INST_OK)
            return r;
        n++;
    }
    j->n = n;
    j->data_off = align_up(32 + n * ENT);
    uint32_t off = j->data_off;
    for (uint32_t i = 0; i < n; i++) {
        plan_ent *p = &j->e[i];
        if ((uint64_t)off + p->stored + ALIGN > 0x7FFFFFFFull) {
            seterr(j->ctx->err, j->ctx->err_len, STEP ": pack larger than 2 GB");
            return INST_E_BADINPUT;
        }
        p->off = off;
        off = align_up(off + p->stored);
        j->info->from_vtex += p->flags & 1;
        j->info->whole += (p->flags >> 1) & 1;
        j->info->scaled += (p->flags >> 2) & 1;
    }
    j->total = off;

    /* compare with the manifest: the entry's own values (its CRC32 holds wherever it sits), then
     * the offsets (the pack CRC32 holds only if everything matches) */
    uint32_t matched = 0, at_off = 0;
    for (uint32_t i = 0; i < n; i++) {
        plan_ent *p = &j->e[i];
        for (uint32_t k = 0; k < mt->n; k++) {
            const meta_row *r = &mt->row[k];
            if (!strcmp(r->name, p->name) && r->cap == p->cap && r->flags == p->flags && r->orig == p->f->size &&
                r->src_size == p->src_size && r->tail == p->tail && r->stored == p->stored) {
                p->has_expect = 1;
                p->crc_expect = r->crc;
                p->off_match = k == i && r->off == p->off;
                matched++;
                at_off += p->off_match;
                break;
            }
        }
    }
    j->info->meta_rows = mt->n;
    j->info->matched = matched;
    j->info->entries = n;
    j->info->total = j->total;
    j->info->expect_known = at_off == mt->n && n == mt->n && j->data_off == mt->data_off && j->total == mt->total;
    j->info->expect_crc = j->info->expect_known ? mt->crc : 0;

    /* header + index */
    j->hdr = calloc(1, j->data_off);
    if (!j->hdr)
        return INST_E_NOMEM;
    memcpy(j->hdr, MAGIC, 4);
    uint32_t hv[7] = { 1, n, ENT, 32, j->data_off, j->total, 0 };
    for (int i = 0; i < 7; i++)
        wr32(j->hdr + 4 + 4 * i, hv[i]);
    for (uint32_t i = 0; i < n; i++) {
        uint8_t *x = j->hdr + 32 + i * ENT;
        const plan_ent *p = &j->e[i];
        memcpy(x, p->name, strlen(p->name)); /* NUL padded by calloc */
        uint32_t v[7] = { p->cap, p->flags, p->f->size, p->src_size, p->tail, p->off, p->stored };
        for (int k = 0; k < 7; k++)
            wr32(x + NAME_LEN + 4 * k, v[k]);
    }
    return INST_OK;
}

/* ---- existing output --------------------------------------------------------------------------- */

/* 1: out has the computed size and header+index and the expected CRC32. 0: rebuild.
 * INST_E_CANCEL when the callback stops the check. */
static int existing_ok(job *j, const char *out) {
    if (!j->info->expect_known)
        return 0;
    int fd = open(out, O_RDONLY | O_BINARY);
    if (fd < 0)
        return 0;
    struct stat st;
    int ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && (uint64_t)st.st_size == j->total;
    uLong crc = crc32(0L, Z_NULL, 0);
    for (uint32_t pos = 0; ok && pos < j->total;) {
        uint32_t n = j->total - pos < CBUF ? j->total - pos : CBUF;
        if (inst_pread_all(fd, j->cbuf, n, pos) != INST_OK) {
            ok = 0;
            break;
        }
        if (pos < j->data_off) { /* header + index first: a stale pack is rejected after one read */
            uint32_t m = j->data_off - pos < n ? j->data_off - pos : n;
            if (memcmp(j->cbuf, j->hdr + pos, m)) {
                ok = 0;
                break;
            }
        }
        crc = crc32(crc, j->cbuf, n);
        pos += n;
        j->info->read_bytes += n;
        if (j->cb && j->cb(j->ctx, STEP, pos, j->total)) {
            close(fd);
            return INST_E_CANCEL;
        }
    }
    close(fd);
    ok = ok && (uint32_t)crc == j->info->expect_crc;
    if (ok)
        j->info->crc = (uint32_t)crc;
    return ok;
}

/* ---- writer ------------------------------------------------------------------------------------ */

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

/* The stored bytes of one entry into a malloc'd buffer of p->stored bytes, checked:
 * row CRC32 if the entry matched its row, else (OBB source) the whole file against obbman.txt. */
static int entry_bytes(job *j, const plan_ent *p, uint8_t **outp) {
    const inst_ctx *ctx = j->ctx;
    *outp = NULL;
    uint8_t *src = NULL, *out = NULL;
    int vfd = -1, r = INST_OK;
    uint32_t vlen = 0;
    int whole_src = (p->flags & 4) || !p->has_expect; /* read the source whole (and, OBB, CRC-check it) */
    if (p->flags & 1) {
        vfd = open_vtex(j, p->vname, &vlen);
        if (vfd < 0 || vlen != p->src_size) {
            seterr(ctx->err, ctx->err_len, STEP ": " VTEX_DIR "%s changed while packing", p->vname);
            r = INST_E_BADINPUT;
            goto out;
        }
    }
    if (whole_src) {
        if (vfd >= 0) {
            if (!(src = malloc(p->src_size + 1))) {
                r = INST_E_NOMEM;
                goto out;
            }
            if (inst_pread_all(vfd, src, p->src_size, 0) != INST_OK) {
                seterr(ctx->err, ctx->err_len, STEP ": read error at " VTEX_DIR "%s", p->vname);
                r = INST_E_IO;
                goto out;
            }
        } else {
            r = obbsrc_load(&j->src, p->f, (void **)&src);
            if (r != INST_OK) {
                if (r == INST_E_BADINPUT)
                    seterr(ctx->err, ctx->err_len, STEP ": CRC32 mismatch in %s, the OBB is damaged", p->f->name);
                else
                    seterr(ctx->err, ctx->err_len, STEP ": OBB read error at %s", p->f->name);
                goto out;
            }
            j->info->crc_checked += !p->has_expect;
        }
        j->info->read_bytes += p->src_size;
        if (memcmp(src, p->hdr, p->src_size < 128 ? p->src_size : 128)) {
            seterr(ctx->err, ctx->err_len, STEP ": %s changed while packing", p->name);
            r = INST_E_BADINPUT;
            goto out;
        }
    }
    if (!(out = malloc(p->stored ? p->stored : 1))) {
        r = INST_E_NOMEM;
        goto out;
    }
    if (p->flags & 4) {
        /* make_hgpack.prescale: new_header(b[:128], W>>s, H>>s, mc, level_size(W,H,bpb), len(data)) + data */
        const prescale_t *s = &p->ps;
        uint32_t dl = p->stored - 128;
        int got = dxt_downscale(s->fmt, src + 128, (int)s->w, (int)s->h, (int)s->s, out + 128, (int)dl);
        if (got != (int)dl) {
            seterr(ctx->err, ctx->err_len, STEP ": dxt_downscale refused %s", p->name);
            r = INST_E_VERIFY;
            goto out;
        }
        memcpy(out, src, 128);
        wr32(out + 12, s->h >> s->s);
        wr32(out + 16, s->w >> s->s);
        /* mip count at 28 unchanged; linear size at 20 if it was level 0's */
        if (rd32(out, 20) == (uint32_t)level_size(s->w, s->h, s->bpb))
            wr32(out + 20, dl);
    } else if (src) {
        if (p->flags & 2)
            memcpy(out, src, p->stored);
        else {
            memcpy(out, src, 128);
            memcpy(out + 128, src + p->tail, p->src_size - p->tail);
        }
    } else {
        /* the header and the tail only (the skipped levels are never read) */
        uint32_t parts[2][3] = { { 0, 0, p->flags & 2 ? p->src_size : 128 }, { 128, p->tail, p->src_size - p->tail } };
        int np = p->flags & 2 ? 1 : 2;
        for (int k = 0; k < np; k++) {
            uint32_t dst = parts[k][0], off = parts[k][1], len = parts[k][2];
            int bad = vfd >= 0 ? inst_pread_all(vfd, out + dst, len, off) != INST_OK
                               : obbsrc_read(&j->src, p->f, off, out + dst, len) != (int)len;
            if (bad) {
                seterr(ctx->err, ctx->err_len, STEP ": read error at %s%s", vfd >= 0 ? VTEX_DIR : "",
                       vfd >= 0 ? p->vname : p->f->name);
                r = INST_E_IO;
                goto out;
            }
            j->info->read_bytes += len;
        }
    }
    if (p->has_expect) {
        uint32_t c = (uint32_t)crc32(crc32(0L, Z_NULL, 0), out, p->stored);
        if (c != p->crc_expect) {
            if (p->flags & 4)
                seterr(ctx->err, ctx->err_len, STEP ": downscaled %s has CRC32 %08x, expected %08x", p->name, c,
                       p->crc_expect);
            else if (p->flags & 1)
                seterr(ctx->err, ctx->err_len, STEP ": " VTEX_DIR "%s is damaged (CRC32 mismatch)", p->vname);
            else
                seterr(ctx->err, ctx->err_len, STEP ": CRC32 mismatch in %s, the OBB is damaged", p->f->name);
            r = p->flags & 4 ? INST_E_VERIFY : INST_E_BADINPUT;
            goto out;
        }
        j->info->crc_checked++;
    }
out:
    if (vfd >= 0)
        close(vfd);
    free(src);
    if (r != INST_OK)
        free(out);
    else
        *outp = out;
    return r;
}

static int put_zero(job *j, int fd, uint32_t n, uLong *crc) {
    memset(j->cbuf, 0, CBUF);
    while (n) {
        uint32_t k = n < CBUF ? n : CBUF;
        if (write_all(fd, j->cbuf, k))
            return INST_E_IO;
        *crc = crc32(*crc, j->cbuf, k);
        n -= k;
    }
    return INST_OK;
}

static int write_pack(job *j, const char *tmp, uint32_t *crc_out) {
    const inst_ctx *ctx = j->ctx;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0666);
    if (fd < 0) {
        seterr(ctx->err, ctx->err_len, STEP ": cannot create %s", tmp);
        return INST_E_IO;
    }
    /* header + index go in last; until then the area is zero, so a .tmp is never a valid pack.
     * The CRC32 runs in file order, over the real header bytes. */
    uLong crc = crc32(crc32(0L, Z_NULL, 0), j->hdr, j->data_off);
    uLong dummy = 0;
    uint32_t pos = j->data_off;
    int r = put_zero(j, fd, j->data_off, &dummy);
    for (uint32_t i = 0; !r && i < j->n; i++) {
        const plan_ent *p = &j->e[i];
        if (pos > p->off) {
            seterr(ctx->err, ctx->err_len, STEP ": internal layout error at %s", p->name);
            r = INST_E_VERIFY;
            break;
        }
        if ((r = put_zero(j, fd, p->off - pos, &crc)) != INST_OK)
            break;
        uint8_t *b;
        if ((r = entry_bytes(j, p, &b)) != INST_OK)
            break;
        if (write_all(fd, b, p->stored))
            r = INST_E_IO;
        crc = crc32(crc, b, p->stored);
        free(b);
        pos = p->off + p->stored;
        if (!r && j->cb && j->cb(ctx, STEP, pos, j->total))
            r = INST_E_CANCEL;
    }
    if (!r)
        r = put_zero(j, fd, j->total - pos, &crc);
    if (!r && (lseek(fd, 0, SEEK_SET) != 0 || write_all(fd, j->hdr, j->data_off)))
        r = INST_E_IO;
    if (close(fd) && !r)
        r = INST_E_IO;
    if (r == INST_E_IO)
        seterr(ctx->err, ctx->err_len, STEP ": write error (card full?)");
    struct stat st;
    if (!r && (stat(tmp, &st) || (uint64_t)st.st_size != j->total)) {
        seterr(ctx->err, ctx->err_len, STEP ": %s has the wrong size after writing", tmp);
        r = INST_E_VERIFY;
    }
    if (!r && j->cb && j->cb(ctx, STEP, j->total, j->total))
        r = INST_E_CANCEL;
    *crc_out = (uint32_t)crc;
    return r;
}

/* ---- the step ---------------------------------------------------------------------------------- */

int inst_hgpack_ex(const inst_ctx *ctx, inst_progress_fn cb, inst_hgpack_info *info) {
    inst_hgpack_info dummy;
    if (!info)
        info = &dummy;
    memset(info, 0, sizeof(*info));
    job *j = calloc(1, sizeof(*j));
    if (!j)
        return INST_E_NOMEM;
    j->ctx = ctx;
    j->cb = cb;
    j->info = info;
    j->src.fd[0] = j->src.fd[1] = -1;
    obbman om;
    meta *mt = calloc(1, sizeof(*mt));
    memset(&om, 0, sizeof(om));
    char path[PATH_MAX_], out[PATH_MAX_], tmp[PATH_MAX_];
    int r;

    if (!mt) {
        free(j);
        return INST_E_NOMEM;
    }
    if (snprintf(out, sizeof(out), "%s" HGPACK_FILE, ctx->data_dir) >= (int)sizeof(out) ||
        snprintf(tmp, sizeof(tmp), "%s" HGPACK_FILE ".tmp", ctx->data_dir) >= (int)sizeof(tmp)) {
        seterr(ctx->err, ctx->err_len, STEP ": path too long");
        free(mt);
        free(j);
        return INST_E_IO;
    }
    snprintf(path, sizeof(path), "%s" OBBMAN_FILE, ctx->meta_dir);
    if ((r = obbman_load(&om, path, ctx->err, ctx->err_len)) != INST_OK) {
        free(mt);
        free(j);
        return r;
    }
    snprintf(path, sizeof(path), "%s" HGPACK_META_FILE, ctx->meta_dir);
    if ((r = meta_load(mt, path, ctx->err, ctx->err_len)) != INST_OK)
        goto done;
    if ((r = obbsrc_open(&j->src, &om, ctx->main_obb, ctx->patch_obb)) != INST_OK) {
        seterr(ctx->err, ctx->err_len, STEP ": %s", r == INST_E_VERSION ? "OBB has the wrong size" : "cannot open the OBBs");
        goto done;
    }
    snprintf(path, sizeof(path), "%s" VTEX_DIR, ctx->data_dir);
    if ((r = listing_load(j, path)) != INST_OK)
        goto done;
    if (!(j->cbuf = malloc(CBUF))) {
        r = INST_E_NOMEM;
        goto done;
    }
    if ((r = build_plan(j, &om, mt)) != INST_OK)
        goto done;
    if (!j->n) {
        seterr(ctx->err, ctx->err_len, STEP ": none of the textures is in the OBB");
        r = INST_E_BADINPUT;
        goto done;
    }

    if (!ctx->force) {
        int e = existing_ok(j, out);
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
    r = write_pack(j, tmp, &c);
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
    if (j->src.fd[0] >= 0 || j->src.fd[1] >= 0)
        obbsrc_close(&j->src);
    listing_free(j);
    free(j->hdr);
    free(j->cbuf);
    meta_free(mt);
    free(mt);
    free(j);
    obbman_free(&om);
    return r;
}

int inst_hgpack(const inst_ctx *ctx, inst_progress_fn cb) { return inst_hgpack_ex(ctx, cb, NULL); }

int inst_hgpack_quick(const inst_ctx *ctx) {
    meta *mt = calloc(1, sizeof(*mt));
    if (!mt)
        return INST_E_NOMEM;
    char path[PATH_MAX_];
    snprintf(path, sizeof(path), "%s" HGPACK_META_FILE, ctx->meta_dir);
    int r = meta_load(mt, path, ctx->err, ctx->err_len);
    if (r != INST_OK) {
        free(mt);
        return r;
    }
    uint8_t *want = meta_index(mt);
    uint8_t *got = want ? malloc(mt->data_off) : NULL;
    int ok = 0;
    if (want && got) {
        snprintf(path, sizeof(path), "%s" HGPACK_FILE, ctx->data_dir);
        int fd = open(path, O_RDONLY | O_BINARY);
        struct stat st;
        ok = fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode) && (uint64_t)st.st_size == mt->total &&
             inst_pread_all(fd, got, mt->data_off, 0) == INST_OK && !memcmp(got, want, mt->data_off);
        if (fd >= 0)
            close(fd);
    } else {
        ok = want ? INST_E_NOMEM : INST_E_BADINPUT;
    }
    free(want);
    free(got);
    meta_free(mt);
    free(mt);
    return ok;
}
