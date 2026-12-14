/* obb_check_place.c - see obb_check_place.h. */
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
#include <zlib.h>

#include "obb_check_place.h"

#ifndef O_BINARY
#define O_BINARY 0
#endif

#define JOBB_SIG   0x01059983u
#define MAX_CAND   48
#define BUF_SZ     (256u << 10)
#define TAIL       256u

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

static uint64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

/* stat: 1 regular file (size), 2 folder, 0 nothing */
static int kind_of(const char *p, uint64_t *size) {
    struct stat st;
    if (stat(p, &st))
        return 0;
    if (S_ISDIR(st.st_mode))
        return 2;
    if (size)
        *size = (uint64_t)st.st_size;
    return S_ISREG(st.st_mode) ? 1 : 0;
}

static int ends_ci(const char *s, const char *suf) {
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && !strcasecmp(s + a - b, suf);
}

/* 1 if the file name holds "main.40" (w 0) / "patch.60" (w 1), any case: an incomplete copy of that
 * OBB has no footer yet, but the name tells which one it was meant to be */
static int name_tag(const obbman *m, const char *path, int w) {
    const char *b = strrchr(path, '/'), *c = m->obb[w].canon;
    b = b ? b + 1 : path;
    const char *dot = strchr(c, '.');
    dot = dot ? strchr(dot + 1, '.') : NULL; /* "main.40" */
    size_t tl = dot ? (size_t)(dot - c) : strlen(c);
    for (; *b; b++)
        if (!strncasecmp(b, c, tl))
            return 1;
    return 0;
}

/* ---- candidates ------------------------------------------------------------------------------ */

typedef struct {
    char path[256];
    uint64_t size;
    int slot;       /* footer names this slot's package + version, -1 otherwise */
    int warband;    /* footer has our package (any version) */
    uint32_t version;
    int zip;        /* a zip whose first entry looks like the OBB folder or an .obb */
    int obb_name;   /* name ends in .obb */
    int in_drop;    /* in <data_dir>install/ */
    int checked;    /* slot + 1 it was checked for (status in st), 0 not checked */
    obb_status st;
} cand;

typedef struct {
    const inst_ctx *ctx;
    inst_progress_fn cb;
    const obbman *m;
    unsigned flags;
    uint8_t *buf;
    uint64_t done, total;
    uint32_t base;  /* bytes of the current range already counted */
    int cancel;
    cand c[MAX_CAND];
    int nc;
} run_t;

/* jobb footer: ..., sigver u32, package version u32, flags u32, salt[8], name_len u32, name,
 * then footer_len u32 and the signature 0x01059983 as the last 8 bytes. */
static int footer(const uint8_t *tail, uint32_t tl, char *pkg, size_t pn, uint32_t *ver) {
    if (tl < 8 + 25)
        return 0;
    uint32_t flen = rd32(tail + tl - 8);
    if (rd32(tail + tl - 4) != JOBB_SIG || flen < 25 || flen > tl - 8)
        return 0;
    const uint8_t *f = tail + tl - 8 - flen;
    uint32_t nl = rd32(f + 20);
    if (rd32(f) != 1 || nl == 0 || nl > flen - 24 || nl >= pn)
        return 0;
    memcpy(pkg, f + 24, nl);
    pkg[nl] = 0;
    *ver = rd32(f + 4);
    return 1;
}

static void probe(run_t *r, cand *c) {
    int fd = open(c->path, O_RDONLY | O_BINARY);
    c->slot = -1;
    if (fd < 0)
        return;
    uint8_t b[TAIL];
    uint32_t tl = c->size < TAIL ? (uint32_t)c->size : TAIL;
    char pkg[64];
    if (tl >= 33 && c->size < 0x80000000ull && inst_pread_all(fd, b, tl, (uint32_t)(c->size - tl)) == INST_OK &&
        footer(b, tl, pkg, sizeof(pkg), &c->version) && !strcmp(pkg, r->m->obb[0].package)) {
        c->warband = 1;
        for (int w = 0; w < 2; w++)
            if (c->version == r->m->obb[w].version)
                c->slot = w;
    }
    /* zipped OBB (com.taleworlds.mbwarband.zip: first entry "com.taleworlds.mbwarband/") */
    if (c->size > (16u << 20) && inst_pread_all(fd, b, 30 + 64, 0) == INST_OK && rd32(b) == 0x04034b50u) {
        uint32_t nl = (uint32_t)(b[26] | b[27] << 8);
        if (nl > 64)
            nl = 64;
        char name[65];
        memcpy(name, b + 30, nl);
        name[nl] = 0;
        for (char *p = name; *p; p++)
            if (*p >= 'A' && *p <= 'Z')
                *p += 32;
        c->zip = strstr(name, OBB_PACKAGE) || strstr(name, ".obb");
    }
    close(fd);
}

/* depth 0: the folder itself. The OBBs often come in a com.taleworlds.mbwarband folder, so one level
 * of folders is looked at too: in install/ any folder, in the data root only that one. */
static void scan(run_t *r, const char *dir, int drop, int depth) {
    DIR *d = opendir(dir);
    if (!d)
        return;
    struct dirent *e;
    while ((e = readdir(d)) && r->nc < MAX_CAND) {
        if (e->d_name[0] == '.')
            continue;
        cand *c = &r->c[r->nc];
        memset(c, 0, sizeof(*c));
        if ((size_t)snprintf(c->path, sizeof(c->path), "%s%s", dir, e->d_name) >= sizeof(c->path))
            continue;
        int k = kind_of(c->path, &c->size);
        if (k == 2 && !depth && (drop || !strcasecmp(e->d_name, OBB_PACKAGE))) {
            char sub[256];
            if ((size_t)snprintf(sub, sizeof(sub), "%s/", c->path) < sizeof(sub))
                scan(r, sub, drop, 1);
            continue;
        }
        if (k != 1)
            continue;
        c->obb_name = ends_ci(e->d_name, ".obb");
        int known = c->size == r->m->obb[0].size || c->size == r->m->obb[1].size;
        /* data root: only what can be an OBB (its other files are the port's own); a subfolder: only
         * .obb files and files with an OBB's size */
        if (depth ? !known && !c->obb_name : !drop && !known && !c->obb_name && !ends_ci(e->d_name, ".zip"))
            continue;
        c->in_drop = drop;
        probe(r, c);
        r->nc++;
    }
    closedir(d);
}

/* ---- check ----------------------------------------------------------------------------------- */

static int prog(void *u, uint32_t done) {
    run_t *r = u;
    if (!r->cb || r->cancel)
        return r->cancel;
    uint64_t d = r->done + done;
    if (d > r->total)
        d = r->total;
    if (r->cb(r->ctx, "obb", d, r->total))
        r->cancel = 1;
    return r->cancel;
}

/* status of path for slot w; r->cancel set when the callback asked to stop */
static obb_status check(run_t *r, int w, const char *path, uint64_t *bytes) {
    const obbman_obb *o = &r->m->obb[w];
    int fd = open(path, O_RDONLY | O_BINARY);
    if (fd < 0)
        return OBB_ST_IO;
    obb_status st = OBB_ST_OK;
    struct stat s;
    uint8_t tail[TAIL];
    char pkg[64];
    uint32_t ver = 0;
    if (fstat(fd, &s)) {
        st = OBB_ST_IO;
        goto out;
    }
    uint64_t size = (uint64_t)s.st_size;
    uint32_t tl = size < TAIL ? (uint32_t)size : TAIL;
    int ft = size < 0x80000000ull && tl >= 33 && inst_pread_all(fd, tail, tl, (uint32_t)(size - tl)) == INST_OK &&
             footer(tail, tl, pkg, sizeof(pkg), &ver);
    if (!ft || strcmp(pkg, o->package)) {
        st = size == o->size ? OBB_ST_MODIFIED : name_tag(r->m, path, w) ? OBB_ST_WRONG_SIZE : OBB_ST_NOT_OBB;
        goto out;
    }
    if (ver != o->version) {
        st = ver == r->m->obb[!w].version ? OBB_ST_NOT_OBB : OBB_ST_OTHER_VERSION;
        goto out;
    }
    if (size != o->size) {
        st = OBB_ST_WRONG_SIZE;
        goto out;
    }
    for (uint32_t i = 0; i < o->nreg && st == OBB_ST_OK; i++) {
        uint32_t c;
        int e = inst_crc_range(fd, o->reg[i].off, o->reg[i].len, &c, r->buf, BUF_SZ, prog, r);
        r->done += o->reg[i].len;
        *bytes += o->reg[i].len;
        if (e) /* INST_E_IO, or INST_E_CANCEL (r->cancel is set, the caller stops) */
            st = OBB_ST_IO;
        else if (c != o->reg[i].crc)
            st = OBB_ST_MODIFIED;
    }
    if (st == OBB_ST_OK && !r->cancel && (r->flags & OBB_PLACE_FULL)) {
        uint32_t c;
        int e = inst_crc_range(fd, 0, o->size, &c, r->buf, BUF_SZ, prog, r);
        r->done += o->size;
        *bytes += o->size;
        st = e ? OBB_ST_IO : c != o->crc ? OBB_ST_DAMAGED : OBB_ST_OK;
    }
out:
    close(fd);
    return st;
}

/* ---- places ---------------------------------------------------------------------------------- */

int obb_search_path(const inst_ctx *ctx, const obbman *m, int w, int k, char *buf, size_t n) {
    const char *canon = m->obb[w].canon, *dd = ctx->data_dir;
    size_t dl = strlen(dd);
    int len;
    if (k == 0)
        len = snprintf(buf, n, "%s%s", dd, canon);
    else if (k == 1)
        len = snprintf(buf, n, "%sobb/%s", dd, canon);
    else if (k == 2) {
        static const char tail[] = "data/warband/"; /* ux0:data/warband/ -> ux0: */
        size_t tl = sizeof(tail) - 1;
        if (dl < tl || strcasecmp(dd + dl - tl, tail))
            return -1;
        len = snprintf(buf, n, "%.*s%s%s", (int)(dl - tl), dd, OBB_ANDROID_DIR, canon);
    } else
        return -1;
    return len > 0 && (size_t)len < n ? 0 : -1;
}

int obb_locate(const inst_ctx *ctx, const obbman *m, int w, char *buf, size_t n) {
    for (int k = 0; k < 3; k++)
        if (!obb_search_path(ctx, m, w, k, buf, n) && kind_of(buf, NULL) == 1)
            return 0;
    return -1;
}

/* rank of a failure: the most telling one is reported */
static int rank(obb_status s) {
    static const int r[] = { 0, 9, 1, 4, 5, 6, 7, 3 };
    return r[s];
}
static void note_bad(obb_place_result *res, int w, obb_status s, const char *path) {
    if (res->status[w] == OBB_ST_OK)
        return;
    if (rank(s) > rank(res->status[w])) {
        res->status[w] = s;
        snprintf(res->bad[w], sizeof(res->bad[w]), "%s", path);
    }
}

static int same_file(const char *a, const char *b) { return !strcasecmp(a, b); } /* the card is case-insensitive */

static void fail_text(const inst_ctx *ctx, const obb_place_result *res, const obbman *m, int w) {
    if (!ctx->err || !ctx->err_len)
        return;
    const char *canon = m->obb[w].canon, *bad = res->bad[w];
    obb_status s = res->status[w];
    if (res->zip[0] && s == OBB_ST_NOT_OBB)
        s = OBB_ST_NONE; /* the zip is the useful hint */
    switch (s) {
    case OBB_ST_NONE:
        if (res->zip[0])
            snprintf(ctx->err, ctx->err_len, "%s is a zip: the installer unpacks the OBBs from it (obbzip) if it can",
                     res->zip);
        else
            snprintf(ctx->err, ctx->err_len, "%s not found: copy it to %sinstall/", canon, ctx->data_dir);
        break;
    case OBB_ST_NOT_OBB:
        snprintf(ctx->err, ctx->err_len, "%s is not the Warband OBB %s", bad, canon);
        break;
    case OBB_ST_OTHER_VERSION:
        snprintf(ctx->err, ctx->err_len, "%s is from another game version; %s (v1.071 Shield) is needed", bad, canon);
        break;
    case OBB_ST_WRONG_SIZE:
        snprintf(ctx->err, ctx->err_len, "%s has the wrong size (incomplete copy?): %s must be %u bytes", bad, canon,
                 (unsigned)m->obb[w].size);
        break;
    case OBB_ST_MODIFIED:
        snprintf(ctx->err, ctx->err_len, "%s is not the original %s (modified or damaged)", bad, canon);
        break;
    case OBB_ST_DAMAGED:
        snprintf(ctx->err, ctx->err_len, "%s is damaged (checksum differs): copy %s again", bad, canon);
        break;
    case OBB_ST_IO:
        snprintf(ctx->err, ctx->err_len, "cannot read or move %s", bad[0] ? bad : canon);
        break;
    default:
        break;
    }
}

static int code_of(obb_status s, int zip) {
    switch (s) {
    case OBB_ST_OK: return INST_OK;
    case OBB_ST_NONE: return zip ? INST_E_BADINPUT : INST_E_MISSING;
    case OBB_ST_OTHER_VERSION: return INST_E_VERSION;
    case OBB_ST_IO: return INST_E_IO;
    default: return INST_E_BADINPUT;
    }
}

int inst_obb_check_place_ex(const inst_ctx *ctx, inst_progress_fn cb, unsigned flags, const obbman *m_in,
                            obb_place_result *res_out) {
    uint64_t t0 = now_us();
    obb_place_result res_local, *res = res_out ? res_out : &res_local;
    memset(res, 0, sizeof(*res));
    obbman man_local;
    const obbman *m = m_in;
    int rc = INST_OK;
    if (!m) {
        char p[256];
        snprintf(p, sizeof(p), "%s%s", ctx->meta_dir ? ctx->meta_dir : "", OBBMAN_FILE);
        rc = obbman_load(&man_local, p, ctx->err, ctx->err_len);
        if (rc)
            return rc;
        m = &man_local;
    }
    run_t *r = calloc(1, sizeof(*r));
    uint8_t *buf = malloc(BUF_SZ);
    if (!r || !buf) {
        free(r);
        free(buf);
        if (!m_in)
            obbman_free(&man_local);
        return INST_E_NOMEM;
    }
    r->ctx = ctx;
    r->cb = cb;
    r->m = m;
    r->flags = flags;
    r->buf = buf;
    r->total = m->obb[0].reg_bytes + m->obb[1].reg_bytes;
    if (flags & OBB_PLACE_FULL)
        r->total += (uint64_t)m->obb[0].size + m->obb[1].size;

    char drop[256];
    snprintf(drop, sizeof(drop), "%sinstall/", ctx->data_dir);
    scan(r, drop, 1, 0);
    scan(r, ctx->data_dir, 0, 0);
    for (int i = 0; i < r->nc; i++)
        if (r->c[i].zip && !res->zip[0])
            snprintf(res->zip, sizeof(res->zip), "%s", r->c[i].path);

    int moved = 0, first_fail = -1;
    for (int w = 0; w < 2 && !r->cancel; w++) {
        const obbman_obb *o = &m->obb[w];
        char loc[3][256];
        int first = -1;
        for (int k = 0; k < 3; k++) {
            if (obb_search_path(ctx, m, w, k, loc[k], sizeof(loc[k])))
                loc[k][0] = 0;
            else if (first < 0 && kind_of(loc[k], NULL) == 1)
                first = k;
        }
        obb_status fst = OBB_ST_NONE;
        if (first >= 0) {
            fst = check(r, w, loc[first], &res->bytes_read);
            for (int i = 0; i < r->nc; i++) /* the root listing has it too: do not check it twice */
                if (same_file(r->c[i].path, loc[first]))
                    r->c[i].checked = w + 1, r->c[i].st = fst;
            if (fst == OBB_ST_OK)
                snprintf(res->path[w], sizeof(res->path[w]), "%s", loc[first]);
            else
                note_bad(res, w, fst, loc[first]);
        }
        /* candidates: the drop folder first, then the data root */
        int chosen = -1;
        for (int pass = 1; pass >= 0 && fst != OBB_ST_OK && chosen < 0 && !r->cancel; pass--)
            for (int i = 0; i < r->nc && chosen < 0 && !r->cancel; i++) {
                cand *c = &r->c[i];
                if (c->in_drop != pass || c->checked == w + 1)
                    continue;
                if (c->slot != w) {
                    if (c->warband && c->slot < 0)
                        note_bad(res, w, OBB_ST_OTHER_VERSION, c->path);
                    else if (!c->warband && !c->zip && c->size == o->size)
                        note_bad(res, w, OBB_ST_MODIFIED, c->path); /* exact size, footer gone */
                    else if (!c->warband && !c->zip && name_tag(m, c->path, w))
                        note_bad(res, w, OBB_ST_WRONG_SIZE, c->path); /* "main.40..." cut short */
                    else if (c->obb_name && !c->warband && !c->zip)
                        note_bad(res, w, OBB_ST_NOT_OBB, c->path);
                    continue;
                }
                c->checked = w + 1;
                c->st = c->size == o->size ? check(r, w, c->path, &res->bytes_read) : OBB_ST_WRONG_SIZE;
                if (c->st == OBB_ST_OK)
                    chosen = i;
                else
                    note_bad(res, w, c->st, c->path);
            }
        /* copies left over (right size and footer, not used) */
        for (int i = 0; i < r->nc; i++) {
            cand *c = &r->c[i];
            if (c->slot == w && c->size == o->size && i != chosen && !(first >= 0 && same_file(c->path, loc[first])) &&
                !(c->checked == w + 1 && c->st != OBB_ST_OK)) {
                if (!res->extra[w]++)
                    snprintf(res->extra_path[w], sizeof(res->extra_path[w]), "%s", c->path);
            }
        }
        if (r->cancel)
            break;
        if (fst == OBB_ST_OK) {
            res->status[w] = OBB_ST_OK;
            res->bad[w][0] = 0;
            continue;
        }
        if (chosen < 0) {
            if (first_fail < 0)
                first_fail = w;
            continue;
        }
        /* move the good candidate to <data_dir><canon>; a bad file there goes aside first */
        const char *src = r->c[chosen].path, *dst = loc[0];
        int ok = 1;
        if (!(flags & OBB_PLACE_DRYRUN) && first == 0 && !same_file(src, dst)) {
            char aside[272];
            ok = 0;
            for (int k = 1; k <= 9 && !ok; k++) {
                if (k == 1)
                    snprintf(aside, sizeof(aside), "%s.bad", dst);
                else
                    snprintf(aside, sizeof(aside), "%s.bad%d", dst, k);
                if (kind_of(aside, NULL) == 0 && !rename(dst, aside)) {
                    ok = 1;
                    snprintf(res->aside[w], sizeof(res->aside[w]), "%.255s", aside);
                    for (int i = 0; i < r->nc; i++) /* it may be the other slot's OBB under a wrong name */
                        if (same_file(r->c[i].path, dst))
                            snprintf(r->c[i].path, sizeof(r->c[i].path), "%.255s", aside);
                }
            }
        }
        if (ok && !(flags & OBB_PLACE_DRYRUN) && !same_file(src, dst)) {
            if (kind_of(dst, NULL) != 0 || rename(src, dst))
                ok = 0;
        }
        if (!ok) {
            res->status[w] = OBB_ST_IO;
            snprintf(res->bad[w], sizeof(res->bad[w]), "%s", src);
            if (first_fail < 0)
                first_fail = w;
            continue;
        }
        res->status[w] = OBB_ST_OK;
        res->bad[w][0] = 0;
        snprintf(res->path[w], sizeof(res->path[w]), "%s", dst);
        snprintf(res->from[w], sizeof(res->from[w]), "%s", src);
        moved = 1;
    }
    if (r->cancel)
        rc = INST_E_CANCEL;
    else if (first_fail >= 0) {
        obb_status s = res->status[first_fail];
        rc = code_of(res->zip[0] && s == OBB_ST_NOT_OBB ? OBB_ST_NONE : s, res->zip[0] != 0);
        fail_text(ctx, res, m, first_fail);
    } else
        rc = moved ? INST_OK : INST_SKIPPED;
    if (cb && !r->cancel && rc >= 0)
        cb(ctx, "obb", r->total, r->total);
    free(buf);
    free(r);
    if (!m_in)
        obbman_free(&man_local);
    res->ms = (uint32_t)((now_us() - t0) / 1000);
    return rc;
}

int inst_obb_check_place(const inst_ctx *ctx, inst_progress_fn cb) {
    return inst_obb_check_place_ex(ctx, cb, 0, NULL, NULL);
}
