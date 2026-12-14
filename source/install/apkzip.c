/* apkzip.c - see apkzip.h. */
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <time.h>
#include <zlib.h>

#include "inst.h"
#include "apkzip.h"

#ifndef O_BINARY
#define O_BINARY 0
#endif

#define ZIP_EOCD_SIG 0x06054b50u
#define ZIP_CDH_SIG  0x02014b50u
#define ZIP_LFH_SIG  0x04034b50u
#define ZIP_EOCD_LEN 22u
#define ZIP_CDH_LEN  46u
#define ZIP_LFH_LEN  30u
#define ZIP_TAIL_MAX (65535u + ZIP_EOCD_LEN) /* EOCD + the longest possible comment */
#define ZIP_CD_MAX   (16u << 20)             /* APKVISION: 2967 entries, ~250 KB */
#define ZIP_IN_BUF   (32u << 10)
#define ZIP_OUT_BUF  (64u << 10)

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* Full read of [off, off+n); 0 ok, -1 error or short file. */
static int pread_all(int fd, void *buf, uint32_t n, uint32_t off) {
    uint8_t *p = buf;
    while (n) {
        ssize_t r = pread(fd, p, n, (off_t)off);
        if (r <= 0)
            return -1;
        p += r;
        off += (uint32_t)r;
        n -= (uint32_t)r;
    }
    return 0;
}

void apkzip_close(apkzip *z) {
    if (z->fd >= 0)
        close(z->fd);
    free(z->cd);
    z->fd = -1;
    z->cd = NULL;
}

int apkzip_open(apkzip *z, const char *path) {
    memset(z, 0, sizeof(*z));
    z->fd = open(path, O_RDONLY | O_BINARY);
    if (z->fd < 0)
        return INST_E_MISSING;
    struct stat st;
    int rc = INST_E_BADINPUT;
    uint8_t *tail = NULL;
    if (fstat(z->fd, &st) != 0) {
        rc = INST_E_IO;
        goto fail;
    }
    /* 32-bit offsets everywhere (newlib's off_t on the Vita, and no zip64 here) */
    if (st.st_size < (off_t)ZIP_EOCD_LEN || (uint64_t)st.st_size > 0x7FFFFFFFu)
        goto fail;
    z->file_size = (uint32_t)st.st_size;

    uint32_t tn = z->file_size < ZIP_TAIL_MAX ? z->file_size : ZIP_TAIL_MAX;
    uint32_t toff = z->file_size - tn;
    tail = malloc(tn);
    if (!tail) {
        rc = INST_E_NOMEM;
        goto fail;
    }
    if (pread_all(z->fd, tail, tn, toff) != 0) {
        rc = INST_E_IO;
        goto fail;
    }
    /* Last EOCD whose comment length reaches exactly the end of the file. */
    const uint8_t *eocd = NULL;
    for (uint32_t i = tn - ZIP_EOCD_LEN + 1; i-- > 0;) {
        if (rd32(tail + i) == ZIP_EOCD_SIG && i + ZIP_EOCD_LEN + rd16(tail + i + 20) == tn) {
            eocd = tail + i;
            break;
        }
    }
    if (!eocd)
        goto fail;
    uint32_t eocd_pos = toff + (uint32_t)(eocd - tail);
    uint16_t disk = rd16(eocd + 4), cd_disk = rd16(eocd + 6);
    uint16_t n_disk = rd16(eocd + 8), n_all = rd16(eocd + 10);
    uint32_t cd_size = rd32(eocd + 12), cd_off = rd32(eocd + 16);
    if (disk != 0 || cd_disk != 0 || n_disk != n_all || n_all == 0xFFFF || cd_off == 0xFFFFFFFFu ||
        cd_size == 0xFFFFFFFFu)
        goto fail; /* multi-disk or zip64 */
    if (cd_size > ZIP_CD_MAX || cd_off > eocd_pos || cd_size > eocd_pos - cd_off)
        goto fail;
    free(tail);
    tail = NULL;

    z->cd = malloc(cd_size ? cd_size : 1);
    if (!z->cd) {
        rc = INST_E_NOMEM;
        goto fail;
    }
    if (pread_all(z->fd, z->cd, cd_size, cd_off) != 0) {
        rc = INST_E_IO;
        goto fail;
    }
    z->cd_off = cd_off;
    z->cd_size = cd_size;
    z->n_entries = n_all;
    /* Validate the record chain once, so lookups can walk it without bounds surprises. */
    uint32_t pos = 0;
    for (uint32_t i = 0; i < n_all; i++) {
        if (cd_size - pos < ZIP_CDH_LEN || rd32(z->cd + pos) != ZIP_CDH_SIG)
            goto fail;
        uint32_t len = ZIP_CDH_LEN + rd16(z->cd + pos + 28) + rd16(z->cd + pos + 30) + rd16(z->cd + pos + 32);
        if (len > cd_size - pos)
            goto fail;
        pos += len;
    }
    return INST_OK;
fail:
    free(tail);
    apkzip_close(z);
    return rc;
}

/* Calls fn for each central directory record until it returns nonzero; returns that value. */
typedef int (*cd_walk_fn)(const uint8_t *rec, const char *name, uint16_t nlen, void *u);
static int cd_walk(const apkzip *z, cd_walk_fn fn, void *u) {
    uint32_t pos = 0;
    for (uint32_t i = 0; i < z->n_entries; i++) {
        const uint8_t *r = z->cd + pos;
        uint16_t nlen = rd16(r + 28);
        int v = fn(r, (const char *)r + ZIP_CDH_LEN, nlen, u);
        if (v)
            return v;
        pos += ZIP_CDH_LEN + nlen + rd16(r + 30) + rd16(r + 32);
    }
    return 0;
}

struct find_q {
    const char *s;
    size_t n;
    const uint8_t *rec;
};
static int find_cb(const uint8_t *rec, const char *name, uint16_t nlen, void *u) {
    struct find_q *q = u;
    if (nlen == q->n && memcmp(name, q->s, q->n) == 0) {
        q->rec = rec;
        return 1;
    }
    return 0;
}
static int prefix_cb(const uint8_t *rec, const char *name, uint16_t nlen, void *u) {
    (void)rec;
    struct find_q *q = u;
    return nlen >= q->n && memcmp(name, q->s, q->n) == 0;
}

int apkzip_find(const apkzip *z, const char *name, apkzip_entry *e) {
    struct find_q q = { name, strlen(name), NULL };
    if (!cd_walk(z, find_cb, &q))
        return 0;
    const uint8_t *r = q.rec;
    e->flags = rd16(r + 8);
    e->method = rd16(r + 10);
    e->crc = rd32(r + 16);
    e->csize = rd32(r + 20);
    e->usize = rd32(r + 24);
    e->lho = rd32(r + 42);
    return 1;
}

int apkzip_has_prefix(const apkzip *z, const char *prefix) {
    struct find_q q = { prefix, strlen(prefix), NULL };
    return cd_walk(z, prefix_cb, &q);
}

/* case-insensitive ASCII compare of the last path component of name (nlen bytes) with base */
struct base_q {
    const char *s;
    size_t n;
    const uint8_t *rec;
};
static int base_cb(const uint8_t *rec, const char *name, uint16_t nlen, void *u) {
    struct base_q *q = u;
    size_t b = nlen;
    while (b > 0 && name[b - 1] != '/' && name[b - 1] != '\\')
        b--;
    if (nlen - b != q->n)
        return 0;
    for (size_t i = 0; i < q->n; i++) {
        char a = name[b + i], c = q->s[i];
        if (a >= 'A' && a <= 'Z')
            a += 32;
        if (c >= 'A' && c <= 'Z')
            c += 32;
        if (a != c)
            return 0;
    }
    q->rec = rec;
    return 1;
}

int apkzip_find_base(const apkzip *z, const char *base, apkzip_entry *e) {
    struct base_q q = { base, strlen(base), NULL };
    if (!q.n || !cd_walk(z, base_cb, &q))
        return 0;
    const uint8_t *r = q.rec;
    e->flags = rd16(r + 8);
    e->method = rd16(r + 10);
    e->crc = rd32(r + 16);
    e->csize = rd32(r + 20);
    e->usize = rd32(r + 24);
    e->lho = rd32(r + 42);
    return 1;
}

int apkzip_extract(const apkzip *z, const apkzip_entry *e, apkzip_sink_fn sink, apkzip_prog_fn prog, void *u) {
    return apkzip_extract_ex(z, e, sink, prog, u, ZIP_IN_BUF, ZIP_OUT_BUF);
}

static uint64_t xs_now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

/* One entry through zlib. Output either into an own buffer handed to sink in out_sz chunks
 * (swap == NULL) or into the caller's buffers (swap: the first one from swap(u, NULL, 0, &out), each
 * full one handed back with the next one returned). xs (may be NULL): time in pread / inflate + crc32. */
static int extract_core(const apkzip *z, const apkzip_entry *e, apkzip_sink_fn sink, apkzip_swap_fn swap,
                        apkzip_prog_fn prog, void *u, uint32_t in_sz, uint32_t out_sz, apkzip_xstats *xs) {
    if ((e->flags & 1) || (e->method != 0 && e->method != 8))
        return INST_E_BADINPUT; /* encrypted or an unknown method */
    if (e->method == 0 && e->csize != e->usize)
        return INST_E_BADINPUT;
    if (in_sz < 4096 || out_sz < 4096)
        return INST_E_NOMEM;
    uint8_t lfh[ZIP_LFH_LEN];
    if (e->lho > z->cd_off || z->cd_off - e->lho < ZIP_LFH_LEN)
        return INST_E_BADINPUT;
    if (pread_all(z->fd, lfh, ZIP_LFH_LEN, e->lho) != 0)
        return INST_E_IO;
    if (rd32(lfh) != ZIP_LFH_SIG)
        return INST_E_BADINPUT;
    /* data starts after the local name and extra field (their lengths may differ from the CD's) */
    uint32_t data = e->lho + ZIP_LFH_LEN + rd16(lfh + 26) + rd16(lfh + 28);
    if (data > z->cd_off || e->csize > z->cd_off - data)
        return INST_E_BADINPUT;

    int rc = INST_OK;
    uint64_t t0 = 0;
    /* stored entries are read straight into the output buffer */
    uint8_t *in = e->method == 8 ? malloc(in_sz) : NULL, *own = swap ? NULL : malloc(out_sz), *out = own;
    z_stream s;
    int zinit = 0;
    memset(&s, 0, sizeof(s));
    if ((e->method == 8 && !in) || (!swap && !own)) {
        rc = INST_E_NOMEM;
        goto done;
    }
    if (swap && ((rc = swap(u, NULL, 0, &out)) != 0 || !out)) {
        rc = rc ? rc : INST_E_NOMEM;
        goto done;
    }
    if (e->method == 8) {
        if (inflateInit2(&s, -15) != Z_OK) {
            rc = INST_E_NOMEM;
            goto done;
        }
        zinit = 1;
    }
    uLong crc = crc32(0L, Z_NULL, 0);
    uint32_t cdone = 0, udone = 0, have = 0; /* have: bytes waiting in out */
    int ended = 0;
/* the output buffer goes on only when it is full (or at the end): few large writes */
#define EMIT(n)                                                                    \
    do {                                                                           \
        if (swap) {                                                                \
            uint8_t *nx_ = NULL;                                                   \
            if ((rc = swap(u, out, (n), &nx_)) == 0 && !nx_)                       \
                rc = INST_E_NOMEM;                                                 \
            out = nx_;                                                             \
        } else                                                                     \
            rc = sink(u, out, (n));                                                \
    } while (0)
    while (!ended) {
        if (prog && prog(u, cdone)) {
            rc = INST_E_CANCEL;
            goto done;
        }
        if (e->method == 0) {
            uint32_t n = e->csize - cdone < out_sz ? e->csize - cdone : out_sz;
            if (n) {
                if (xs)
                    t0 = xs_now_us();
                if (pread_all(z->fd, out, n, data + cdone) != 0) {
                    rc = INST_E_IO;
                    goto done;
                }
                if (xs)
                    xs->us_read += xs_now_us() - t0, t0 = xs_now_us();
                cdone += n;
                crc = crc32(crc, out, n);
                udone += n;
                if (xs)
                    xs->us_inflate += xs_now_us() - t0;
                EMIT(n);
                if (rc)
                    goto done;
            }
            ended = cdone == e->csize;
            continue;
        }
        uint32_t n = e->csize - cdone < in_sz ? e->csize - cdone : in_sz;
        if (xs)
            t0 = xs_now_us();
        if (n && pread_all(z->fd, in, n, data + cdone) != 0) {
            rc = INST_E_IO;
            goto done;
        }
        if (xs)
            xs->us_read += xs_now_us() - t0;
        cdone += n;
        s.next_in = in;
        s.avail_in = n;
        for (;;) {
            if (xs)
                t0 = xs_now_us();
            s.next_out = out + have;
            s.avail_out = out_sz - have;
            int zr = inflate(&s, Z_NO_FLUSH);
            uint32_t got = out_sz - have - s.avail_out;
            if (zr == Z_NEED_DICT || zr == Z_DATA_ERROR || zr == Z_MEM_ERROR || zr == Z_STREAM_ERROR) {
                rc = zr == Z_MEM_ERROR ? INST_E_NOMEM : INST_E_BADINPUT;
                goto done;
            }
            if (got) {
                if (got > e->usize - udone) { /* more data than the directory says */
                    rc = INST_E_BADINPUT;
                    goto done;
                }
                crc = crc32(crc, out + have, got);
                udone += got;
                have += got;
            }
            if (xs)
                xs->us_inflate += xs_now_us() - t0;
            if (have && (have == out_sz || zr == Z_STREAM_END)) {
                EMIT(have);
                if (rc)
                    goto done;
                have = 0;
            }
            if (zr == Z_STREAM_END) {
                ended = 1;
                break;
            }
            if (s.avail_in == 0 && s.avail_out != 0)
                break; /* needs more input */
            if (zr == Z_BUF_ERROR && got == 0)
                break;
        }
        if (!ended && cdone == e->csize) {
            /* all input given and the stream did not end: truncated or corrupt */
            rc = INST_E_BADINPUT;
            goto done;
        }
    }
#undef EMIT
    if (zinit && (s.avail_in || cdone != e->csize))
        rc = INST_E_BADINPUT; /* stream ended before its compressed size */
    else if (udone != e->usize || (uint32_t)crc != e->crc)
        rc = INST_E_BADINPUT;
    if (rc == INST_OK && prog && prog(u, cdone))
        rc = INST_E_CANCEL;
done:
    if (zinit)
        inflateEnd(&s);
    free(in);
    free(own);
    return rc;
}

int apkzip_extract_ex(const apkzip *z, const apkzip_entry *e, apkzip_sink_fn sink, apkzip_prog_fn prog, void *u,
                      uint32_t in_sz, uint32_t out_sz) {
    return extract_core(z, e, sink, NULL, prog, u, in_sz, out_sz, NULL);
}

int apkzip_extract_swap(const apkzip *z, const apkzip_entry *e, apkzip_swap_fn swap, apkzip_prog_fn prog, void *u,
                        uint32_t in_sz, uint32_t out_sz, apkzip_xstats *xs) {
    return extract_core(z, e, NULL, swap, prog, u, in_sz, out_sz, xs);
}
