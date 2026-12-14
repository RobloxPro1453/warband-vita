/* install/sndpack.c - installer step "sndpack" (vsnd.pak), see sndpack.h.
 *
 * Port of extras/scripts/make_sndpack.py; the functions below name the Python lines they mirror.
 * Keep them in step. The device-side reader is reimpl/io.c sndpak_load / sndpak_find /
 * sndpak_open (and the boot sndstream over the entry range). */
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
#include "sndpack.h"

#ifndef O_BINARY
#define O_BINARY 0
#endif

#define STEP "sndpack"
#define VSND_DIR_ "vsnd/"
#define SND_PREFIX "main/Sounds/"
#define PATH_MAX_ 320
#define MAGIC "WBSP"
#define VERSION 1u
#define ENT 64u
#define NAME_LEN 48u
#define ALIGN 512u
#define MAX_ENT 4096u           /* io.c pack_index takes < 0x7FFF; today 391 */
#define SRC_MAX (16u << 20)     /* one sound file; the largest today is 0.4 MB */
#define META_MAX (512u << 10)   /* sndpack.txt is about 30 KB */
#define CBUF (64u << 10)

__attribute__((format(printf, 3, 4))) static void seterr(char *err, size_t len, const char *fmt, ...) {
    if (err && len) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, len, fmt, ap);
        va_end(ap);
    }
}

static void wr32(uint8_t *b, uint32_t v) {
    b[0] = (uint8_t)v;
    b[1] = (uint8_t)(v >> 8);
    b[2] = (uint8_t)(v >> 16);
    b[3] = (uint8_t)(v >> 24);
}

static uint32_t align_up(uint32_t v) { return (v + ALIGN - 1) / ALIGN * ALIGN; }

static int lc(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

/* Python's sorted() of the lower-cased names: code point order of the folded bytes */
static int lc_cmp(const char *a, const char *b) {
    for (;; a++, b++) {
        int x = lc((unsigned char)*a), y = lc((unsigned char)*b);
        if (x != y || !x)
            return x - y;
    }
}

/* str.isspace() of a latin1-decoded character (what str.split() splits on) */
static int py_space(unsigned char c) {
    return (c >= 9 && c <= 13) || (c >= 0x1C && c <= 0x20) || c == 0x85 || c == 0xA0;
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

/* ---- sndpack.txt (make_sndpack_meta.py) ----------------------------------------------------- */

typedef struct {
    const char *name;
    uint32_t src, size, off, crc;
} meta_row;

typedef struct {
    char *text;
    uint32_t count, data_off, total, crc;
    meta_row *row;
    uint32_t n;
} meta;

static void meta_free(meta *m) {
    free(m->text);
    free(m->row);
    memset(m, 0, sizeof(*m));
}

static int parse_u32(char **s, uint32_t *v, int base) {
    char *p = *s, *e;
    if (*p != ' ' || !p[1] || p[1] == ' ')
        return 0;
    unsigned long long x = strtoull(p + 1, &e, base);
    if (e == p + 1 || (*e && *e != ' ') || x > 0xFFFFFFFFull)
        return 0;
    *v = (uint32_t)x;
    *s = e;
    return 1;
}

static int meta_load(meta *m, const char *path, char *err, size_t err_len) {
    memset(m, 0, sizeof(*m));
    int fd = open(path, O_RDONLY | O_BINARY);
    if (fd < 0) {
        seterr(err, err_len, STEP ": cannot open %s", path);
        return INST_E_MISSING;
    }
    struct stat st;
    if (fstat(fd, &st) || st.st_size <= 0 || (uint64_t)st.st_size > META_MAX) {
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
            ok = !strcmp(p, "WBSPMETA 1");
            have_magic = ok;
        } else if (!strncmp(p, "pack", 4) && !have_pack) {
            char *q = p + 4;
            ok = parse_u32(&q, &m->count, 10) && parse_u32(&q, &m->data_off, 10) && parse_u32(&q, &m->total, 10) &&
                 parse_u32(&q, &m->crc, 16) && m->count && m->count < MAX_ENT;
            if (ok && !(m->row = calloc(m->count, sizeof(meta_row)))) {
                meta_free(m);
                return INST_E_NOMEM;
            }
            have_pack = ok;
        } else if (!strncmp(p, "ent", 3) && have_pack && m->n < m->count) {
            meta_row *e = &m->row[m->n];
            char *q = p + 3;
            ok = parse_u32(&q, &e->src, 10) && parse_u32(&q, &e->size, 10) && parse_u32(&q, &e->off, 10) &&
                 parse_u32(&q, &e->crc, 16) && *q == ' ' && q[1] && strlen(q + 1) < NAME_LEN && e->src <= 1;
            if (ok) {
                e->name = q + 1;
                m->n++;
            }
        } else {
            ok = 0;
        }
        if (!ok) {
            seterr(err, err_len, STEP ": %s line %u: not a version 1 sndpack manifest row", path, ln);
            meta_free(m);
            return INST_E_BADINPUT;
        }
        p = nl ? nl + 1 : NULL;
    }
    if (!have_magic || !have_pack || m->n != m->count) {
        seterr(err, err_len, STEP ": %s: incomplete manifest", path);
        meta_free(m);
        return INST_E_BADINPUT;
    }
    return INST_OK;
}

/* header + index the rows describe (data_off bytes), or NULL */
static uint8_t *meta_index(const meta *m) {
    if (m->data_off < 32 + m->count * ENT || m->data_off % ALIGN || m->total < m->data_off)
        return NULL;
    uint8_t *b = calloc(1, m->data_off);
    if (!b)
        return NULL;
    memcpy(b, MAGIC, 4);
    uint32_t h[7] = { VERSION, m->count, ENT, 32, m->data_off, m->total, 0 };
    for (int i = 0; i < 7; i++)
        wr32(b + 4 + 4 * i, h[i]);
    for (uint32_t i = 0; i < m->n; i++) {
        uint8_t *e = b + 32 + i * ENT;
        memcpy(e, m->row[i].name, strlen(m->row[i].name));
        wr32(e + 48, m->row[i].src);
        wr32(e + 52, m->row[i].size);
        wr32(e + 56, m->row[i].off);
    }
    return b;
}

/* ---- inputs ---------------------------------------------------------------------------------- */

typedef struct {
    char *name;
    uint32_t size;
} lent;

typedef struct {
    lent *e;
    uint32_t n, cap;
} listing;

static void listing_free(listing *l) {
    for (uint32_t i = 0; i < l->n; i++)
        free(l->e[i].name);
    free(l->e);
    memset(l, 0, sizeof(*l));
}

static int listing_add(listing *l, const char *name, uint32_t size) {
    /* {f.lower(): f ...}: a later name equal when folded replaces the earlier one */
    for (uint32_t i = 0; i < l->n; i++)
        if (!strcasecmp(l->e[i].name, name)) {
            char *d = strdup(name);
            if (!d)
                return INST_E_NOMEM;
            free(l->e[i].name);
            l->e[i].name = d;
            l->e[i].size = size;
            return INST_OK;
        }
    if (l->n == l->cap) {
        uint32_t nc = l->cap ? l->cap * 2 : 512;
        lent *nn = realloc(l->e, nc * sizeof(lent));
        if (!nn)
            return INST_E_NOMEM;
        l->e = nn;
        l->cap = nc;
    }
    if (!(l->e[l->n].name = strdup(name)))
        return INST_E_NOMEM;
    l->e[l->n++].size = size;
    return INST_OK;
}

static int listing_find(const listing *l, const char *name) {
    for (uint32_t i = 0; i < l->n; i++)
        if (!strcasecmp(l->e[i].name, name))
            return (int)i;
    return -1;
}

static int ends_tmp(const char *n) {
    size_t l = strlen(n);
    return l >= 4 && !strcasecmp(n + l - 4, ".tmp");
}

/* make_sndpack.listing(vsnd): regular files only. On the device the size comes with the directory
 * entry (no getstat per file). Missing folder: empty. */
static int vsnd_listing(listing *l, const char *dir, uint32_t *tmp_skipped) {
    DIR *d = opendir(dir);
    if (!d)
        return INST_OK;
    struct dirent *de;
    int r = INST_OK;
    while (r == INST_OK && (de = readdir(d))) {
        const char *n = de->d_name;
        if (n[0] == '.' && (!n[1] || (n[1] == '.' && !n[2])))
            continue;
        uint64_t size;
#ifdef __vita__
        if (!SCE_S_ISREG(de->d_stat.st_mode))
            continue;
        size = (uint64_t)de->d_stat.st_size;
#else
        char path[PATH_MAX_];
        struct stat st;
        if (snprintf(path, sizeof(path), "%s%s", dir, n) >= (int)sizeof(path) || stat(path, &st) ||
            !S_ISREG(st.st_mode))
            continue;
        size = (uint64_t)st.st_size;
#endif
        if (ends_tmp(n)) {
            (*tmp_skipped)++;
            continue;
        }
        if (size > SRC_MAX) {
            r = INST_E_BADINPUT;
            break;
        }
        r = listing_add(l, n, (uint32_t)size);
    }
    closedir(d);
    return r;
}

/* make_sndpack.listing(main/Sounds) from the manifest: files directly in main/Sounds/ */
static int snd_listing(listing *l, const obbman *om) {
    const obbman_obb *o = &om->obb[OBB_MAIN];
    for (uint32_t i = 0; i < o->nf; i++) {
        const char *n = o->f[i].name;
        if (strncasecmp(n, SND_PREFIX, sizeof(SND_PREFIX) - 1))
            continue;
        n += sizeof(SND_PREFIX) - 1;
        if (!*n || strchr(n, '/'))
            continue;
        int r = listing_add(l, n, o->f[i].size);
        if (r != INST_OK)
            return r;
    }
    return INST_OK;
}

/* ---- plan ------------------------------------------------------------------------------------ */

typedef struct {
    const char *name;           /* the listing's real name */
    uint32_t src, size, off;    /* off 0: empty, skipped */
    const obbman_file *f;       /* source 1 */
    uint32_t crc;               /* of the source bytes, filled while copying */
} pent;

typedef struct {
    const inst_ctx *ctx;
    inst_progress_fn cb;
    inst_sndpack_info *info;
    obbsrc src;
    listing vl, sl;
    pent *e;                   /* in index order, empties excluded */
    uint32_t n, data_off, total;
    uint8_t *hdr;              /* header + index, data_off bytes */
    uint8_t *buf, *cbuf;       /* CBUF each */
} job;

/* make_sndpack.main: the sample names of sounds.txt (the first token of lines 2..2+n) */
static int sounds_txt(job *j, const obbman *om, char **text, char ***tok, uint32_t *ntok) {
    const obbman_file *f = obbman_find(om, SNDPACK_SOUNDS_TXT);
    if (!f) {
        seterr(j->ctx->err, j->ctx->err_len, STEP ": %s is not in the OBB", SNDPACK_SOUNDS_TXT);
        return INST_E_MISSING;
    }
    void *b = NULL;
    int r = obbsrc_load(&j->src, f, &b);
    if (r != INST_OK) {
        seterr(j->ctx->err, j->ctx->err_len, STEP ": cannot read %s from the OBB (%s)", SNDPACK_SOUNDS_TXT,
               inst_strerror(r));
        return r;
    }
    j->info->read_bytes += f->size;
    char *t = b;
    *text = t;
    char *end = t + f->size; /* obbsrc_load NUL-terminates; split on '\n' only, like the Python */
    char *line[2] = { NULL, NULL };
    char *p = t;
    for (int k = 0; k < 2; k++) {
        if (p > end)
            break;
        line[k] = p;
        char *nl = memchr(p, '\n', (size_t)(end - p));
        if (nl)
            *nl = 0;
        p = nl ? nl + 1 : end + 1;
    }
    /* lines[0].startswith('soundsfile'), n = int(lines[1]) */
    if (!line[0] || strncmp(line[0], "soundsfile", 10) || !line[1]) {
        seterr(j->ctx->err, j->ctx->err_len, STEP ": %s is not a sounds.txt", SNDPACK_SOUNDS_TXT);
        return INST_E_BADINPUT;
    }
    char *q = line[1];
    while (py_space((unsigned char)*q))
        q++;
    if (*q == '+')
        q++;
    uint32_t n = 0;
    int digits = 0;
    while (*q >= '0' && *q <= '9' && n < 100000) {
        n = n * 10 + (uint32_t)(*q++ - '0');
        digits++;
    }
    while (py_space((unsigned char)*q))
        q++;
    if (!digits || *q || n >= 100000) {
        seterr(j->ctx->err, j->ctx->err_len, STEP ": %s: bad sample count", SNDPACK_SOUNDS_TXT);
        return INST_E_BADINPUT;
    }
    *tok = calloc(n ? n : 1, sizeof(char *));
    if (!*tok)
        return INST_E_NOMEM;
    *ntok = 0;
    j->info->txt_samples = 0;
    for (uint32_t k = 0; k < n && p <= end; k++) {
        char *nl = memchr(p, '\n', (size_t)(end - p));
        if (nl)
            *nl = 0;
        char *s = p;
        p = nl ? nl + 1 : end + 1;
        while (py_space((unsigned char)*s))
            s++;
        if (!*s)
            continue; /* "if l.split()" */
        char *e = s;
        while (*e && !py_space((unsigned char)*e))
            e++;
        *e = 0;
        (*tok)[(*ntok)++] = s;
    }
    j->info->txt_samples = *ntok;
    return INST_OK;
}

static int name_check(job *j, const char *name) {
    size_t l = strlen(name);
    if (l >= NAME_LEN) {
        seterr(j->ctx->err, j->ctx->err_len, STEP ": name too long: %s", name);
        return INST_E_BADINPUT;
    }
    if (l >= 4 && !strcasecmp(name + l - 4, ".dds")) { /* io.c shares one name table with textures */
        seterr(j->ctx->err, j->ctx->err_len, STEP ": unexpected .dds name: %s", name);
        return INST_E_BADINPUT;
    }
    return INST_OK;
}

static int cmp_lent(const void *a, const void *b) {
    return lc_cmp((*(const lent *const *)a)->name, (*(const lent *const *)b)->name);
}

/* make_sndpack.main: order, name checks, layout */
static int build_plan(job *j, const obbman *om, const meta *mt) {
    inst_sndpack_info *info = j->info;
    char *text = NULL, **tok = NULL;
    uint32_t ntok = 0;
    int r = sounds_txt(j, om, &text, &tok, &ntok);
    if (r != INST_OK) {
        free(text);
        free(tok);
        return r;
    }
    uint32_t cap = ntok + j->vl.n + 1;
    pent *o = calloc(cap, sizeof(pent));
    uint8_t *vseen = calloc(j->vl.n + 1, 1);   /* lower(name) of a vsnd entry is in `seen` */
    char **seen = calloc(cap, sizeof(char *)); /* every packed sounds.txt name */
    uint32_t no = 0, nseen = 0;
    if (!o || !vseen || !seen) {
        r = INST_E_NOMEM;
        goto out;
    }
    for (uint32_t i = 0; i < ntok; i++) {
        const char *s = tok[i];
        int dup = 0;
        for (uint32_t k = 0; k < nseen && !dup; k++)
            dup = !strcasecmp(seen[k], s);
        if (dup)
            continue;
        if (strchr(s, '/') || strchr(s, '\\')) {
            info->not_packed++;
            continue;
        }
        int v = listing_find(&j->vl, s);
        if (v >= 0) {
            o[no++] = (pent){ j->vl.e[v].name, 0, j->vl.e[v].size, 0, NULL, 0 };
            vseen[v] = 1;
        } else {
            int m = listing_find(&j->sl, s);
            if (m < 0) {
                info->not_packed++;
                continue;
            }
            char path[PATH_MAX_];
            snprintf(path, sizeof(path), SND_PREFIX "%s", j->sl.e[m].name);
            const obbman_file *f = obbman_find(om, path);
            if (!f) {
                r = INST_E_BADINPUT;
                goto out;
            }
            o[no++] = (pent){ j->sl.e[m].name, 1, f->size, 0, f, 0 };
            /* a vsnd name equal to it when folded cannot exist here (v < 0) */
        }
        seen[nseen++] = (char *)s;
    }
    info->txt_order = no;
    /* for k in sorted(vl): if k not in seen */
    const lent **vi = malloc((j->vl.n + 1) * sizeof(*vi));
    uint32_t nv = 0;
    if (!vi) {
        r = INST_E_NOMEM;
        goto out;
    }
    for (uint32_t i = 0; i < j->vl.n; i++)
        if (!vseen[i])
            vi[nv++] = &j->vl.e[i];
    qsort(vi, nv, sizeof(*vi), cmp_lent); /* names are unique when folded: no ties */
    for (uint32_t k = 0; k < nv; k++)
        o[no++] = (pent){ vi[k]->name, 0, vi[k]->size, 0, NULL, 0 };
    free(vi);

    for (uint32_t i = 0; i < no; i++)
        if ((r = name_check(j, o[i].name)) != INST_OK)
            goto out;
    if (no >= MAX_ENT) {
        seterr(j->ctx->err, j->ctx->err_len, STEP ": %u sounds, too many", no);
        r = INST_E_BADINPUT;
        goto out;
    }

    /* data_off from the count before empty files are dropped (as the Python does) */
    j->data_off = align_up(32 + no * ENT);
    uint32_t off = j->data_off, n = 0;
    for (uint32_t i = 0; i < no; i++) {
        if (!o[i].size) {
            info->empty++;
            continue;
        }
        if ((uint64_t)off + o[i].size + ALIGN > 0x7FFFFFFFu) {
            r = INST_E_BADINPUT;
            goto out;
        }
        o[i].off = off;
        o[n++] = o[i];
        off = align_up(off + o[i].size);
    }
    j->n = n;
    j->total = off;
    j->e = o;
    o = NULL;
    if (!n) {
        seterr(j->ctx->err, j->ctx->err_len, STEP ": no sound to pack (vsnd/ empty?)");
        r = INST_E_BADINPUT;
        goto out;
    }
    if (!(j->hdr = calloc(1, j->data_off))) {
        r = INST_E_NOMEM;
        goto out;
    }
    memcpy(j->hdr, MAGIC, 4);
    uint32_t h[7] = { VERSION, n, ENT, 32, j->data_off, j->total, 0 };
    for (int i = 0; i < 7; i++)
        wr32(j->hdr + 4 + 4 * i, h[i]);
    for (uint32_t i = 0; i < n; i++) {
        uint8_t *e = j->hdr + 32 + i * ENT;
        memcpy(e, j->e[i].name, strlen(j->e[i].name));
        wr32(e + 48, j->e[i].src);
        wr32(e + 52, j->e[i].size);
        wr32(e + 56, j->e[i].off);
        if (j->e[i].src)
            info->from_obb++;
        else
            info->from_vsnd++;
    }
    info->entries = n;
    info->total = j->total;

    /* the rows of the reference pack: is its CRC32 the expected one? */
    info->meta_rows = mt->n;
    for (uint32_t i = 0; i < n && i < mt->n; i++) {
        const meta_row *m = &mt->row[i];
        if (!strcmp(m->name, j->e[i].name) && m->src == j->e[i].src && m->size == j->e[i].size &&
            m->off == j->e[i].off)
            info->matched++;
    }
    r = INST_OK;
out:
    free(o);
    free(vseen);
    free(seen);
    free(tok);
    free(text);
    return r;
}

/* ---- emit: write the pack, or compare an existing one with it ------------------------------- */

typedef struct {
    int fd;
    int cmp;                   /* 0 write, 1 compare with fd */
    uint32_t pos;
    uLong crc;
    int differ;
    job *j;
} sink;

static int sink_put(sink *s, const uint8_t *b, uint32_t n) {
    s->crc = crc32(s->crc, b, n);
    if (!s->cmp) {
        if (write_all(s->fd, b, n))
            return INST_E_IO;
        s->j->info->written += n;
    } else {
        for (uint32_t d = 0; d < n && !s->differ;) {
            uint32_t k = n - d < CBUF ? n - d : CBUF;
            if (inst_pread_all(s->fd, s->j->cbuf, k, s->pos + d) != INST_OK)
                return INST_E_IO;
            s->j->info->read_bytes += k;
            if (memcmp(s->j->cbuf, b + d, k))
                s->differ = 1;
            d += k;
        }
    }
    s->pos += n;
    return INST_OK;
}

static int sink_zero(sink *s, uint32_t n) {
    memset(s->j->buf, 0, CBUF);
    while (n) {
        uint32_t k = n < CBUF ? n : CBUF;
        int r = sink_put(s, s->j->buf, k);
        if (r != INST_OK)
            return r;
        n -= k;
    }
    return INST_OK;
}

/* one entry's source bytes into the sink; e->crc gets their CRC32 */
static int put_entry(job *j, sink *s, pent *e) {
    const inst_ctx *ctx = j->ctx;
    uLong c = crc32(0L, Z_NULL, 0);
    uint32_t done = 0;
    int r = INST_OK;
    const inst_memfile *mf;
    if (e->src == 1) {
        obbstream st;
        obbstream_init(&st, &j->src, e->f);
        while (done < e->size) {
            uint32_t k = e->size - done < CBUF ? e->size - done : CBUF;
            int got = obbstream_read(&st, j->buf, k);
            if (got != (int)k) {
                r = INST_E_IO;
                break;
            }
            c = crc32(c, j->buf, k);
            if ((r = sink_put(s, j->buf, k)) != INST_OK)
                break;
            done += k;
        }
        if (r == INST_OK && (r = obbstream_verify(&st)) != INST_OK)
            seterr(ctx->err, ctx->err_len, STEP ": main/Sounds/%s: OBB data damaged (CRC32)", e->name);
        j->info->read_bytes += e->size;
    } else if ((mf = ctx->legacy_io ? NULL : inst_memfiles_find(ctx->mem, e->name)) && mf->size == e->size) {
        /* the bytes the vsnd step just wrote to this file, kept in memory (no reopen) */
        while (done < e->size) {
            uint32_t k = e->size - done < CBUF ? e->size - done : CBUF;
            c = crc32(c, mf->data + done, k);
            if ((r = sink_put(s, mf->data + done, k)) != INST_OK)
                break;
            done += k;
        }
        j->info->from_mem++;
    } else {
        char path[PATH_MAX_];
        if (snprintf(path, sizeof(path), "%s" VSND_DIR_ "%s", ctx->data_dir, e->name) >= (int)sizeof(path))
            return INST_E_IO;
        int fd = open(path, O_RDONLY | O_BINARY);
        struct stat st;
        if (fd < 0 || fstat(fd, &st) || (uint64_t)st.st_size != e->size) {
            if (fd >= 0)
                close(fd);
            seterr(ctx->err, ctx->err_len, STEP ": vsnd/%s changed while packing", e->name);
            return INST_E_BADINPUT;
        }
        while (done < e->size) {
            uint32_t k = e->size - done < CBUF ? e->size - done : CBUF;
            if (inst_pread_all(fd, j->buf, k, done) != INST_OK) {
                seterr(ctx->err, ctx->err_len, STEP ": cannot read vsnd/%s", e->name);
                r = INST_E_IO;
                break;
            }
            c = crc32(c, j->buf, k);
            if ((r = sink_put(s, j->buf, k)) != INST_OK)
                break;
            done += k;
        }
        close(fd);
        j->info->read_bytes += done;
    }
    e->crc = (uint32_t)c;
    return r;
}

/* data area: entries and zero fill from data_off to total (the header is handled by the caller) */
static int emit_data(job *j, sink *s) {
    int r = INST_OK;
    for (uint32_t i = 0; r == INST_OK && i < j->n; i++) {
        pent *e = &j->e[i];
        if (s->pos > e->off) {
            seterr(j->ctx->err, j->ctx->err_len, STEP ": internal layout error at %s", e->name);
            return INST_E_VERIFY;
        }
        if ((r = sink_zero(s, e->off - s->pos)) != INST_OK || (r = put_entry(j, s, e)) != INST_OK)
            break;
        if (s->cmp && s->differ)
            return INST_OK; /* the caller rebuilds */
        if (j->cb && j->cb(j->ctx, STEP, s->pos, j->total))
            r = INST_E_CANCEL;
    }
    if (r == INST_OK)
        r = sink_zero(s, j->total - s->pos);
    return r;
}

/* 1: the existing pack is byte for byte the one we would write, 0: not, <0: error */
static int existing_ok(job *j, const char *out) {
    int fd = open(out, O_RDONLY | O_BINARY);
    if (fd < 0)
        return 0;
    struct stat st;
    int r = 0;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || (uint64_t)st.st_size != j->total)
        goto done;
    sink s = { fd, 1, 0, crc32(0L, Z_NULL, 0), 0, j };
    if ((r = sink_put(&s, j->hdr, j->data_off)) != INST_OK || s.differ) {
        r = r < 0 ? r : 0;
        goto done;
    }
    r = emit_data(j, &s);
    if (r == INST_OK)
        r = !s.differ;
    if (r == 1)
        j->info->crc = (uint32_t)s.crc;
done:
    close(fd);
    return r;
}

static int write_pack(job *j, const char *tmp) {
    const inst_ctx *ctx = j->ctx;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0666);
    if (fd < 0) {
        seterr(ctx->err, ctx->err_len, STEP ": cannot create %s", tmp);
        return INST_E_IO;
    }
    /* header + index go in last; until then the area is zero, so a .tmp is never a valid pack.
     * The CRC32 runs in file order, over the real header bytes. */
    sink s = { fd, 0, 0, crc32(0L, Z_NULL, 0), 0, j };
    int r = sink_zero(&s, j->data_off);
    s.crc = crc32(crc32(0L, Z_NULL, 0), j->hdr, j->data_off);
    if (r == INST_OK)
        r = emit_data(j, &s);
    if (r == INST_OK && (lseek(fd, 0, SEEK_SET) != 0 || write_all(fd, j->hdr, j->data_off)))
        r = INST_E_IO;
    if (close(fd) && r == INST_OK)
        r = INST_E_IO;
    if (r == INST_E_IO)
        seterr(ctx->err, ctx->err_len, STEP ": write error (card full?)");
    j->info->crc = (uint32_t)s.crc;
    if (r != INST_OK)
        return r;

    /* read back: size and CRC32 of what is on the card */
    fd = open(tmp, O_RDONLY | O_BINARY);
    struct stat st;
    uint32_t c = 0;
    if (fd < 0 || fstat(fd, &st) || (uint64_t)st.st_size != j->total ||
        inst_crc_range(fd, 0, j->total, &c, j->buf, CBUF, NULL, NULL) != INST_OK || c != j->info->crc) {
        seterr(ctx->err, ctx->err_len, STEP ": %s reads back wrong (card error?)", tmp);
        r = INST_E_VERIFY;
    }
    if (fd >= 0)
        close(fd);
    j->info->read_bytes += j->total;
    if (r == INST_OK && j->cb && j->cb(ctx, STEP, j->total, j->total))
        r = INST_E_CANCEL;
    return r;
}

/* expected whole-file CRC32: every entry and the layout equal the reference rows, and every
 * source's CRC32 equals its row's (vsnd/ files identical to the host reference) */
static void expect_check(job *j, const meta *mt) {
    inst_sndpack_info *info = j->info;
    info->crc_matched = 0;
    for (uint32_t i = 0; i < j->n && i < mt->n; i++) {
        const meta_row *m = &mt->row[i];
        if (!strcmp(m->name, j->e[i].name) && m->src == j->e[i].src && m->size == j->e[i].size &&
            m->off == j->e[i].off && m->crc == j->e[i].crc)
            info->crc_matched++;
    }
    info->expect_known = j->n == mt->n && info->crc_matched == mt->n && j->data_off == mt->data_off &&
                         j->total == mt->total;
    info->expect_crc = mt->crc;
}

/* ---- the step -------------------------------------------------------------------------------- */

int inst_sndpack_ex(const inst_ctx *ctx, inst_progress_fn cb, inst_sndpack_info *info) {
    inst_sndpack_info dummy;
    if (!info)
        info = &dummy;
    memset(info, 0, sizeof(*info));
    job *j = calloc(1, sizeof(*j));
    meta *mt = calloc(1, sizeof(*mt));
    if (!j || !mt) {
        free(j);
        free(mt);
        return INST_E_NOMEM;
    }
    j->ctx = ctx;
    j->cb = cb;
    j->info = info;
    j->src.fd[0] = j->src.fd[1] = -1;
    obbman om;
    memset(&om, 0, sizeof(om));
    char path[PATH_MAX_], out[PATH_MAX_], tmp[PATH_MAX_];
    int r;

    if (snprintf(out, sizeof(out), "%s" SNDPACK_FILE, ctx->data_dir) >= (int)sizeof(out) ||
        snprintf(tmp, sizeof(tmp), "%s" SNDPACK_FILE ".tmp", ctx->data_dir) >= (int)sizeof(tmp)) {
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
    snprintf(path, sizeof(path), "%s" SNDPACK_META_FILE, ctx->meta_dir);
    if ((r = meta_load(mt, path, ctx->err, ctx->err_len)) != INST_OK)
        goto done;
    if ((r = obbsrc_open(&j->src, &om, ctx->main_obb, ctx->patch_obb)) != INST_OK) {
        seterr(ctx->err, ctx->err_len, STEP ": %s", r == INST_E_VERSION ? "OBB has the wrong size" : "cannot open the OBBs");
        goto done;
    }
    if (!(j->buf = malloc(CBUF)) || !(j->cbuf = malloc(CBUF))) {
        r = INST_E_NOMEM;
        goto done;
    }
    snprintf(path, sizeof(path), "%s" VSND_DIR_, ctx->data_dir);
    if ((r = vsnd_listing(&j->vl, path, &info->tmp_skipped)) != INST_OK) {
        if (r == INST_E_BADINPUT)
            seterr(ctx->err, ctx->err_len, STEP ": a file in vsnd/ is too large");
        goto done;
    }
    if (!j->vl.n) { /* io.c uses the pack only with a vsnd/ listing; the vsnd step runs first */
        seterr(ctx->err, ctx->err_len, STEP ": vsnd/ is missing or empty");
        r = INST_E_MISSING;
        goto done;
    }
    if ((r = snd_listing(&j->sl, &om)) != INST_OK)
        goto done;
    if ((r = build_plan(j, &om, mt)) != INST_OK)
        goto done;

    if (!ctx->force) {
        int e = existing_ok(j, out);
        if (e < 0) {
            r = e;
            goto done;
        }
        if (e) {
            expect_check(j, mt);
            r = INST_SKIPPED;
            goto done;
        }
    }

    r = write_pack(j, tmp);
    if (r == INST_OK) {
        expect_check(j, mt);
        if (info->expect_known && info->crc != info->expect_crc) {
            seterr(ctx->err, ctx->err_len, STEP ": written pack CRC32 %08x, expected %08x", info->crc,
                   info->expect_crc);
            r = INST_E_VERIFY;
        }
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
    listing_free(&j->vl);
    listing_free(&j->sl);
    free(j->e);
    free(j->hdr);
    free(j->buf);
    free(j->cbuf);
    meta_free(mt);
    free(mt);
    free(j);
    obbman_free(&om);
    return r;
}

int inst_sndpack(const inst_ctx *ctx, inst_progress_fn cb) { return inst_sndpack_ex(ctx, cb, NULL); }

int inst_sndpack_quick(const inst_ctx *ctx) {
    meta *mt = calloc(1, sizeof(*mt));
    if (!mt)
        return INST_E_NOMEM;
    char path[PATH_MAX_];
    snprintf(path, sizeof(path), "%s" SNDPACK_META_FILE, ctx->meta_dir);
    int r = meta_load(mt, path, ctx->err, ctx->err_len);
    if (r != INST_OK) {
        free(mt);
        return r;
    }
    uint8_t *want = meta_index(mt);
    uint8_t *got = want ? malloc(mt->data_off) : NULL;
    int ok;
    if (want && got) {
        snprintf(path, sizeof(path), "%s" SNDPACK_FILE, ctx->data_dir);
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
