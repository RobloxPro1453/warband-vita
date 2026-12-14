/* obbman.c - see obbman.h. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <zlib.h>

#include "obbman.h"

#ifndef O_BINARY
#define O_BINARY 0
#endif
#define MAN_MAX (4u << 20) /* the real one is 237 KB */

static void set_err(char *err, size_t n, const char *fmt, const char *a, unsigned line) {
    if (err && n)
        snprintf(err, n, fmt, a, line);
}

int inst_pread_all(int fd, void *buf, uint32_t n, uint32_t off) {
    uint8_t *p = buf;
    while (n) {
        ssize_t r = pread(fd, p, n, (off_t)off);
        if (r <= 0)
            return INST_E_IO;
        p += r;
        off += (uint32_t)r;
        n -= (uint32_t)r;
    }
    return INST_OK;
}

/* ---- files kept in memory between steps (inst.h) -------------------------------------- */

const inst_memfile *inst_memfiles_find(const inst_memfiles *m, const char *name) {
    if (!m)
        return NULL;
    for (uint32_t i = 0; i < m->n; i++)
        if (!strcasecmp(m->e[i].name, name))
            return &m->e[i];
    return NULL;
}

int inst_memfiles_add(inst_memfiles *m, const char *name, uint8_t *data, uint32_t size) {
    if (!m)
        return -1;
    inst_memfile *old = (inst_memfile *)inst_memfiles_find(m, name);
    if (old) {
        m->bytes -= old->size;
        free(old->data);
        old->data = data;
        old->size = size;
        m->bytes += size;
        return 0;
    }
    if (m->n == m->cap) {
        uint32_t cap = m->cap ? m->cap * 2 : 512;
        inst_memfile *e = realloc(m->e, sizeof(*e) * cap);
        if (!e)
            return -1;
        m->e = e;
        m->cap = cap;
    }
    size_t l = strlen(name) + 1;
    char *n = malloc(l);
    if (!n)
        return -1;
    memcpy(n, name, l);
    m->e[m->n].name = n;
    m->e[m->n].data = data;
    m->e[m->n].size = size;
    m->n++;
    m->bytes += size;
    return 0;
}

void inst_memfiles_free(inst_memfiles *m) {
    if (!m)
        return;
    for (uint32_t i = 0; i < m->n; i++) {
        free(m->e[i].name);
        free(m->e[i].data);
    }
    free(m->e);
    memset(m, 0, sizeof(*m));
}

int inst_crc_range(int fd, uint32_t off, uint32_t len, uint32_t *crc, uint8_t *buf, uint32_t bufsz,
                   inst_crc_prog_fn prog, void *u) {
    uLong c = crc32(0L, Z_NULL, 0);
    uint32_t done = 0;
    while (done < len) {
        uint32_t n = len - done < bufsz ? len - done : bufsz;
        if (inst_pread_all(fd, buf, n, off + done) != INST_OK)
            return INST_E_IO;
        c = crc32(c, buf, n);
        done += n;
        if (prog && prog(u, done))
            return INST_E_CANCEL;
    }
    *crc = (uint32_t)c;
    return INST_OK;
}

/* ---- manifest ------------------------------------------------------------------------------ */

static int ci_cmp(const char *a, const char *b) { /* obbio.c's order: ASCII A-Z folded, bytes */
    for (;; a++, b++) {
        unsigned ca = (unsigned char)*a, cb = (unsigned char)*b;
        if (ca >= 'A' && ca <= 'Z')
            ca += 32;
        if (cb >= 'A' && cb <= 'Z')
            cb += 32;
        if (ca != cb || !ca)
            return (int)ca - (int)cb;
    }
}
static int cmp_file(const void *a, const void *b) {
    return ci_cmp(((const obbman_file *)a)->name, ((const obbman_file *)b)->name);
}
static int cmp_reg(const void *a, const void *b) {
    uint32_t x = ((const obbman_reg *)a)->off, y = ((const obbman_reg *)b)->off;
    return x < y ? -1 : x > y;
}

/* next space-separated field of *s (NUL-terminates it); the last field of a "file" row is the rest */
static char *field(char **s) {
    char *p = *s;
    if (!p || !*p)
        return NULL;
    char *e = strchr(p, ' ');
    if (e) {
        *e = 0;
        *s = e + 1;
    } else
        *s = p + strlen(p);
    return p;
}
static int num(const char *t, int base, uint32_t *v) {
    if (!t || !*t)
        return 0;
    char *e;
    unsigned long long x = strtoull(t, &e, base);
    if (*e || x > 0xFFFFFFFFull)
        return 0;
    *v = (uint32_t)x;
    return 1;
}
static int slot_of(const char *t) { return !t ? -1 : !strcmp(t, "main") ? OBB_MAIN : !strcmp(t, "patch") ? OBB_PATCH : -1; }

void obbman_free(obbman *m) {
    for (int w = 0; w < 2; w++) {
        free(m->obb[w].reg);
        free(m->obb[w].f);
    }
    free(m->text);
    memset(m, 0, sizeof(*m));
}

int obbman_load(obbman *m, const char *path, char *err, size_t err_len) {
    memset(m, 0, sizeof(*m));
    int fd = open(path, O_RDONLY | O_BINARY);
    if (fd < 0) {
        set_err(err, err_len, "installer manifest %s missing%.0u", path, 0);
        return INST_E_MISSING;
    }
    struct stat st;
    int rc = INST_E_BADINPUT;
    if (fstat(fd, &st) || st.st_size < 16 || (uint64_t)st.st_size > MAN_MAX) {
        close(fd);
        set_err(err, err_len, "installer manifest %s: bad size%.0u", path, 0);
        return INST_E_BADINPUT;
    }
    uint32_t len = (uint32_t)st.st_size;
    m->text = malloc(len + 1);
    if (!m->text) {
        close(fd);
        return INST_E_NOMEM;
    }
    if (inst_pread_all(fd, m->text, len, 0) != INST_OK) {
        close(fd);
        obbman_free(m);
        set_err(err, err_len, "installer manifest %s: read error%.0u", path, 0);
        return INST_E_IO;
    }
    close(fd);
    m->text[len] = 0;
    if (strncmp(m->text, "WBOBBMAN 1\n", 11)) {
        obbman_free(m);
        set_err(err, err_len, "installer manifest %s: not WBOBBMAN 1%.0u", path, 0);
        return INST_E_BADINPUT;
    }
    /* pass 1: row counts (rows of a slot before its "obb" row are fine) */
    uint32_t nreg[2] = { 0 }, nf[2] = { 0 };
    for (char *p = m->text; *p;) {
        char *e = strchr(p, '\n');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        uint32_t *cnt = l > 9 && !strncmp(p, "reg ", 4) ? nreg : l > 10 && !strncmp(p, "file ", 5) ? nf : NULL;
        if (cnt) {
            const char *t = p + (cnt == nreg ? 4 : 5);
            if (!strncmp(t, "main ", 5))
                cnt[0]++;
            else if (!strncmp(t, "patch ", 6))
                cnt[1]++;
        }
        p = e ? e + 1 : p + l;
    }
    for (int w = 0; w < 2; w++) {
        m->obb[w].reg = calloc(nreg[w] ? nreg[w] : 1, sizeof(obbman_reg));
        m->obb[w].f = calloc(nf[w] ? nf[w] : 1, sizeof(obbman_file));
        if (!m->obb[w].reg || !m->obb[w].f) {
            obbman_free(m);
            return INST_E_NOMEM;
        }
    }
    /* pass 2 */
    unsigned line = 0;
    int seen[2] = { 0, 0 };
    char *p = m->text;
    while (*p) {
        char *e = strchr(p, '\n');
        char *next = e ? e + 1 : p + strlen(p);
        if (!e)
            e = next; /* last line without '\n' */
        *e = 0;
        if (e > p && e[-1] == '\r')
            e[-1] = 0;
        line++;
        char *s = p;
        p = next;
        if (line == 1 || !*s || *s == '#')
            continue;
        char *kind = field(&s);
        int w = slot_of(field(&s));
        if (w < 0)
            goto bad;
        obbman_obb *o = &m->obb[w];
        if (!strcmp(kind, "obb")) {
            o->slot = w ? "patch" : "main";
            o->canon = field(&s);
            if (!o->canon || !num(field(&s), 10, &o->size) || !num(field(&s), 10, &o->version) ||
                !(o->package = field(&s)) || !(o->md5 = field(&s)) || !num(field(&s), 16, &o->crc) ||
                !num(field(&s), 10, &o->image) || !num(field(&s), 10, &o->bits) || !num(field(&s), 10, &o->nfiles) ||
                !num(field(&s), 10, &o->ndirs) || *s)
                goto bad;
            seen[w] = 1;
        } else if (!strcmp(kind, "reg")) {
            obbman_reg *r = &o->reg[o->nreg];
            if (o->nreg >= nreg[w] || !num(field(&s), 10, &r->off) || !num(field(&s), 10, &r->len) ||
                !num(field(&s), 16, &r->crc) || !(r->kind = field(&s)) || *s)
                goto bad;
            o->reg_bytes += r->len;
            o->nreg++;
        } else if (!strcmp(kind, "file")) {
            obbman_file *f = &o->f[o->nf];
            if (o->nf >= nf[w] || !num(field(&s), 10, &f->off) || !num(field(&s), 10, &f->size) ||
                !num(field(&s), 16, &f->crc) || !*s)
                goto bad;
            f->name = s; /* rest of the line */
            f->slot = (uint32_t)w;
            o->nf++;
        } else
            goto bad;
    }
    for (int w = 0; w < 2; w++) {
        obbman_obb *o = &m->obb[w];
        if (!seen[w] || o->nf != o->nfiles || !o->nreg || o->image > o->size) {
            line = 0;
            goto bad;
        }
        for (uint32_t i = 0; i < o->nf; i++)
            if ((uint64_t)o->f[i].off + o->f[i].size > o->image) {
                line = 0;
                goto bad;
            }
        for (uint32_t i = 0; i < o->nreg; i++)
            if ((uint64_t)o->reg[i].off + o->reg[i].len > o->size) {
                line = 0;
                goto bad;
            }
        qsort(o->f, o->nf, sizeof(*o->f), cmp_file);
        qsort(o->reg, o->nreg, sizeof(*o->reg), cmp_reg);
    }
    return INST_OK;
bad:
    set_err(err, err_len, "installer manifest %s: bad row %u", path, line);
    obbman_free(m);
    return rc;
}

const obbman_file *obbman_find(const obbman *m, const char *path) {
    int w = !strncasecmp(path, "main/", 5) ? 0 : !strncasecmp(path, "patch/", 6) ? 1 : -1;
    if (w < 0)
        return NULL;
    const obbman_obb *o = &m->obb[w];
    uint32_t lo = 0, hi = o->nf;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        int c = ci_cmp(path, o->f[mid].name);
        if (!c)
            return &o->f[mid];
        if (c < 0)
            hi = mid;
        else
            lo = mid + 1;
    }
    return NULL;
}

/* ---- reads ---------------------------------------------------------------------------------- */

void obbsrc_close(obbsrc *s) {
    for (int w = 0; w < 2; w++) {
        if (s->fd[w] >= 0)
            close(s->fd[w]);
        s->fd[w] = -1;
    }
}

int obbsrc_open(obbsrc *s, const obbman *m, const char *main_path, const char *patch_path) {
    s->m = m;
    s->fd[0] = s->fd[1] = -1;
    const char *p[2] = { main_path, patch_path };
    for (int w = 0; w < 2; w++) {
        s->fd[w] = p[w] ? open(p[w], O_RDONLY | O_BINARY) : -1;
        if (s->fd[w] < 0) {
            obbsrc_close(s);
            return INST_E_MISSING;
        }
        struct stat st;
        if (fstat(s->fd[w], &st) || (uint64_t)st.st_size != m->obb[w].size) {
            obbsrc_close(s);
            return INST_E_VERSION;
        }
    }
    return INST_OK;
}

int obbsrc_read(const obbsrc *s, const obbman_file *f, uint32_t off, void *buf, uint32_t n) {
    if (off >= f->size)
        return 0;
    if (n > f->size - off)
        n = f->size - off;
    return inst_pread_all(s->fd[f->slot], buf, n, f->off + off) == INST_OK ? (int)n : -1;
}

int obbsrc_load(const obbsrc *s, const obbman_file *f, void **out) {
    *out = NULL;
    uint8_t *b = malloc((size_t)f->size + 1);
    if (!b)
        return INST_E_NOMEM;
    if (f->size && inst_pread_all(s->fd[f->slot], b, f->size, f->off) != INST_OK) {
        free(b);
        return INST_E_IO;
    }
    b[f->size] = 0;
    if ((uint32_t)crc32(crc32(0L, Z_NULL, 0), b, f->size) != f->crc) {
        free(b);
        return INST_E_BADINPUT;
    }
    *out = b;
    return INST_OK;
}

void obbstream_init(obbstream *st, const obbsrc *s, const obbman_file *f) {
    st->s = s;
    st->f = f;
    st->pos = st->crc_pos = 0;
    st->crc = (uint32_t)crc32(0L, Z_NULL, 0);
}

int obbstream_read(obbstream *st, void *buf, uint32_t n) {
    uint32_t pos = st->pos;
    int r = obbsrc_read(st->s, st->f, pos, buf, n);
    if (r <= 0)
        return r;
    /* extend the CRC'd prefix with the part of this read that continues it */
    if (pos <= st->crc_pos && pos + (uint32_t)r > st->crc_pos) {
        uint32_t skip = st->crc_pos - pos;
        st->crc = (uint32_t)crc32(st->crc, (const uint8_t *)buf + skip, (uInt)((uint32_t)r - skip));
        st->crc_pos = pos + (uint32_t)r;
    }
    st->pos = pos + (uint32_t)r;
    return r;
}

int obbstream_seek(obbstream *st, int64_t off, int whence) {
    int64_t p = whence == SEEK_SET ? off : whence == SEEK_CUR ? (int64_t)st->pos + off
                                                           : whence == SEEK_END ? (int64_t)st->f->size + off : -1;
    if (p < 0 || p > (int64_t)st->f->size)
        return -1;
    st->pos = (uint32_t)p;
    return 0;
}

uint32_t obbstream_tell(const obbstream *st) { return st->pos; }

int obbstream_verify(obbstream *st) {
    uint8_t buf[16384];
    uint32_t c = st->crc;
    for (uint32_t p = st->crc_pos; p < st->f->size;) {
        int r = obbsrc_read(st->s, st->f, p, buf, sizeof(buf));
        if (r <= 0)
            return INST_E_IO;
        c = (uint32_t)crc32(c, buf, (uInt)r);
        p += (uint32_t)r;
    }
    st->crc = c;
    st->crc_pos = st->f->size;
    return c == st->f->crc ? INST_OK : INST_E_BADINPUT;
}
