/*
 * obbio.c - game files straight from the original OBB files.
 *
 * The two Google Play OBBs (main.40 739 MB, patch.60 87 MB) are unencrypted jobb FAT images
 * (FAT32 / FAT16, a 56-byte footer with the package name). Every file in them is stored in one
 * contiguous cluster run (checked for both known files on the host: 2938 of 2938). So a file is
 * (offset, size) in the image and can be read with sceIoPread on one fd per OBB, no extraction.
 *
 * Index (obb_build, on the boot listing thread, overlapping gl_init and the splash): the boot sector,
 * the FAT pages the directory chains need and the directory clusters are read (a few dozen preads,
 * ~300 KB) and an in-RAM table "main/<path>" / "patch/<path>" -> (offset, size, FAT mtime) is
 * sorted case-insensitively (~3000 files, ~170 KB). Parsing on every boot instead of a cached
 * index file: no card writes, nothing to invalidate when an OBB is replaced, one code path, and
 * the cost is hidden on the listing thread (callers from other threads wait for it, counted in the
 * end line; only for main/ and patch/ paths, and without obbfirst only when the card lacks the file). File contiguity is checked against the FAT when it costs no extra reads (FAT up to 128 KB:
 * patch.60), for any OBB of an unknown size and with the obbcheck switch; fragmented files are
 * dropped (their opens go to the card). For main.40 of the known size it is trusted (checked on
 * the host: 0 fragmented), which saves reading its 1.4 MB FAT.
 *
 * Search: <DATA_PATH>, <DATA_PATH>obb/, ux0:android/obb/com.taleworlds.mbwarband/ for
 * main.40.com.taleworlds.mbwarband.obb and patch.60.com.taleworlds.mbwarband.obb; the footer must
 * hold "com.taleworlds.mbwarband".
 *
 * Precedence (read-only accesses to <DATA_PATH>main/... and <DATA_PATH>patch/...; everything else,
 * and every write, goes to newlib unchanged):
 *  - default, both OBBs usable: the OBB wins; the card only for paths the OBB does not have
 *    (device: boot 25.3 s from the OBBs vs 29.4-30.6 s from the extracted tree).
 *  - ux0:data/warband/obbcard (or only one OBB usable): a file on the card wins. If <DATA_PATH>main
 *    (patch) exists on the card the card is tried first and the OBB serves only what the card lacks;
 *    if the folder does not exist the card is not asked at all (the earlier default).
 *  - ux0:data/warband/obbfirst: the OBB wins even when only one OBB is usable (obbcard overrides it).
 *  - ux0:data/warband/noobb: OBBs not opened (the behaviour before OBB reading).
 *
 * Serving: a FILE from fopencookie whose _file is a virtual fd (VIO_FD_BASE + slot), so the
 * engine's libstdc++ filebuf (inline fileno, then read/lseek/fstat on the fd) and stdio share one
 * position. read/lseek/fstat/close/fdopen on virtual fds are served here (reimpl/io.c sends the
 * engine's imports through these). Thread safe: slots are taken with a CAS, the OBB fds are only
 * used with pread, the index is read-only once built.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include "obbio.h"

#ifndef DATA_PATH
#define DATA_PATH "ux0:data/warband/"
#endif

#ifdef OBBIO_HOST_TEST
#include <time.h>
#include <stdio.h>
typedef int pfd_t;
static char host_root[512];
static const char *host_obb[2];
static int host_noobb, host_obbfirst, host_obbcheck;
static const char *cmap(const char *p, char *b, size_t n) {
    size_t dl = strlen(DATA_PATH);
    if (p && !strncmp(p, DATA_PATH, dl)) {
        snprintf(b, n, "%s%s", host_root, p + dl);
        return b;
    }
    return p;
}
static pfd_t p_open(const char *p) { return open(p, O_RDONLY); }
static pfd_t p_open_card(const char *p) { char b[1024]; return open(cmap(p, b, sizeof(b)), O_RDONLY); }
static void p_close(pfd_t fd) { close(fd); }
static int p_pread(pfd_t fd, void *b, uint32_t n, uint64_t off) { return (int)pread(fd, b, n, (off_t)off); }
static int64_t p_size(pfd_t fd) { struct stat st; return fstat(fd, &st) ? -1 : (int64_t)st.st_size; }
static uint64_t p_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}
static void p_sleep(void) { usleep(1000); }
static const char *p_thread(char *b, size_t n) { snprintf(b, n, "host"); return b; }
#define p_log printf
static int p_isdir(const char *p) { char b[1024]; struct stat st; return !stat(cmap(p, b, sizeof(b)), &st) && S_ISDIR(st.st_mode); }
static FILE *c_fopen(const char *p, const char *m) { char b[1024]; return fopen(cmap(p, b, sizeof(b)), m); }
static int c_open(const char *p, int fl, int md) { char b[1024]; return open(cmap(p, b, sizeof(b)), fl, md); }
static int c_stat(const char *p, struct stat *st) { char b[1024]; return stat(cmap(p, b, sizeof(b)), st); }
/* host test modes: obbfirst 1 = the OBB wins, 0 = card files win (the device default is OBB first,
 * so the test's "default" mode is the obbcard switch) */
static int flag(const char *n) {
    return !strcmp(n, "noobb") ? host_noobb : !strcmp(n, "obbfirst") ? host_obbfirst : !strcmp(n, "obbcard") ? !host_obbfirst
           : !strcmp(n, "obbcheck") ? host_obbcheck : 0;
}
#define SET_FILENO(f, fd) ((f)->_fileno = (fd))
typedef off64_t ck_off_t;
#else
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/clib.h>
#include "bootcuts.h"
typedef SceUID pfd_t;
static pfd_t p_open(const char *p) { return sceIoOpen(p, SCE_O_RDONLY, 0); }
static pfd_t p_open_card(const char *p) { return sceIoOpen(p, SCE_O_RDONLY, 0); }
static void p_close(pfd_t fd) { sceIoClose(fd); }
static int p_pread(pfd_t fd, void *b, uint32_t n, uint64_t off) { return sceIoPread(fd, b, n, (SceOff)off); }
static int64_t p_size(pfd_t fd) { return sceIoLseek(fd, 0, SCE_SEEK_END); }
static uint64_t p_us(void) { return (uint64_t)sceKernelGetProcessTimeWide(); }
static void p_sleep(void) { sceKernelDelayThread(1000); }
static const char *p_thread(char *b, size_t n) {
    SceKernelThreadInfo ti;
    ti.size = sizeof(ti);
    if (sceKernelGetThreadInfo(sceKernelGetThreadId(), &ti) < 0)
        snprintf(b, n, "0x%x", (unsigned)sceKernelGetThreadId());
    else
        snprintf(b, n, "%s", ti.name);
    return b;
}
#define p_log sceClibPrintf
static int p_isdir(const char *p) { SceIoStat st; return sceIoGetstat(p, &st) >= 0 && SCE_S_ISDIR(st.st_mode); }
#define c_fopen fopen
#define c_open open
#define c_stat stat
static int flag(const char *n) { return port_flag(n); }
#define SET_FILENO(f, fd) ((f)->_file = (short)(fd))
typedef off_t ck_off_t; /* newlib here: cookie seek takes off_t * (no __LARGE64_FILES; fcseeker passes a 32-bit slot) */
#endif

/* ---- index ------------------------------------------------------------------------------- */

typedef struct { uint32_t name, off, size, mtime; } oent; /* name: pool offset of "main/..." */

typedef struct {
    const char *top, *file;
    int64_t known_size;
    pfd_t fd;
    int loaded, card_root, checked, bits;
    char where[112];
    const char *why;
    oent *f;
    uint32_t nf, cap_f;
    uint32_t *d, nd, cap_d;
    char *pool;
    uint32_t pool_len, pool_cap;
    uint32_t nreads, rbytes, bad, frag, nonascii, us;
} obb_t;

static obb_t obbs[2] = {
    { "main", "main.40.com.taleworlds.mbwarband.obb", 743735352 },
    { "patch", "patch.60.com.taleworlds.mbwarband.obb", 89301048 },
};
static volatile int obb_state; /* 0 not prepared, 1 building, 2 ready */
static int obb_mode;           /* 0 off/none, 1 card files win (obbcard), 2 OBB first (default) */
static const char *mode_txt = "none";
/* Review fix: read in obb_prepare (switch files are listed once, no card access). 1 = obbcard (earlier: no obbfirst),
 * so a card file wins in every mode: while the index is built, main/ and patch/ calls try the card
 * first and wait for the index only if the card lacks the file (a first version: the main thread
 * waited 1168 ms in default mode with the extracted tree on the card). 0 obbfirst, -1 not prepared. */
static int pre_card_first = -1;

/* counters (racy-free adds) */
static volatile uint32_t s_fopen, s_open, s_stat, s_preads, s_bytes, s_us, s_card_won, s_miss, s_wait_n, s_wait_us;
static volatile uint32_t s_card_early, s_vfd_live, s_vfd_peak;
static volatile uint32_t s_cat[6]; /* brf, tex, snd, music, patch, other */
#define ADD(v, n) __sync_fetch_and_add(&(v), (uint32_t)(n))

static int obb_ready(void) {
    if (obb_state == 2)
        return 1;
    if (obb_state == 0)
        return 0;
    uint64_t t0 = p_us();
    while (obb_state == 1 && p_us() - t0 < 15000000u)
        p_sleep();
    uint32_t us = (uint32_t)(p_us() - t0);
    if (ADD(s_wait_n, 1) < 8) {
        char tn[32];
        p_log("[obb] thread %s waited %u ms for the index\n", p_thread(tn, sizeof(tn)), us / 1000);
    }
    ADD(s_wait_us, us);
    __sync_synchronize(); /* review fix: the index fields after seeing state 2 (pairs with obb_build) */
    return obb_state == 2;
}

static uint32_t pool_add(obb_t *o, const char *s, size_t n) {
    if (o->pool_len + n + 1 > o->pool_cap) {
        uint32_t c = o->pool_cap ? o->pool_cap * 2 : 64 * 1024;
        while (c < o->pool_len + n + 1)
            c *= 2;
        char *p = realloc(o->pool, c);
        if (!p)
            return UINT32_MAX;
        o->pool = p;
        o->pool_cap = c;
    }
    uint32_t off = o->pool_len;
    memcpy(o->pool + off, s, n);
    o->pool[off + n] = 0;
    o->pool_len += (uint32_t)n + 1;
    return off;
}

static int add_file(obb_t *o, const char *path, size_t n, uint32_t off, uint32_t size, uint32_t mtime) {
    if (o->nf == o->cap_f) {
        uint32_t c = o->cap_f ? o->cap_f * 2 : 1024;
        oent *p = realloc(o->f, c * sizeof(*p));
        if (!p)
            return 0;
        o->f = p;
        o->cap_f = c;
    }
    uint32_t s = pool_add(o, path, n);
    if (s == UINT32_MAX)
        return 0;
    o->f[o->nf++] = (oent){ s, off, size, mtime };
    return 1;
}

static int add_dir(obb_t *o, const char *path, size_t n) {
    if (o->nd == o->cap_d) {
        uint32_t c = o->cap_d ? o->cap_d * 2 : 64;
        uint32_t *p = realloc(o->d, c * sizeof(*p));
        if (!p)
            return 0;
        o->d = p;
        o->cap_d = c;
    }
    uint32_t s = pool_add(o, path, n);
    if (s == UINT32_MAX)
        return 0;
    o->d[o->nd++] = s;
    return 1;
}

/* ---- FAT image ---------------------------------------------------------------------------- */

static inline uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static inline uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

typedef struct {
    obb_t *o;
    uint32_t cs, bits, nclus;
    uint64_t fat_off, fat_bytes, data_off, image;
    uint32_t root_clus, root_len;
    uint64_t root_off;
    uint8_t *fat; /* whole FAT (layout check) or NULL */
    uint8_t pg[4096];
    int64_t pg_no;
    int err;
} fat_t;

static int rd(fat_t *x, void *b, uint32_t n, uint64_t off) {
    x->o->nreads++;
    x->o->rbytes += n;
    return p_pread(x->o->fd, b, n, off) == (int)n;
}

static uint32_t fat_get(fat_t *x, uint32_t c) {
    uint32_t es = x->bits / 8;
    uint64_t byte = (uint64_t)c * es;
    if (byte + es > x->fat_bytes)
        return 0;
    const uint8_t *p;
    if (x->fat)
        p = x->fat + byte;
    else {
        int64_t pg = (int64_t)(byte / sizeof(x->pg));
        if (pg != x->pg_no) {
            uint64_t len = x->fat_bytes - (uint64_t)pg * sizeof(x->pg);
            if (len > sizeof(x->pg))
                len = sizeof(x->pg);
            if (!rd(x, x->pg, (uint32_t)len, x->fat_off + (uint64_t)pg * sizeof(x->pg))) {
                x->err = 1;
                return 0;
            }
            x->pg_no = pg;
        }
        p = x->pg + byte % sizeof(x->pg);
    }
    return x->bits == 32 ? rd32(p) & 0x0FFFFFFF : rd16(p);
}
static inline int clus_ok(const fat_t *x, uint32_t c) { return c >= 2 && c < x->nclus + 2; }
static inline int is_eoc(const fat_t *x, uint32_t v) { return x->bits == 32 ? v >= 0x0FFFFFF8 : v >= 0xFFF8; }

#define DIR_MAX (1u << 20)
/* A directory's bytes: the FAT16 fixed root (c == 0) or a cluster chain, read in contiguous runs. */
static uint8_t *read_dir(fat_t *x, uint32_t c, uint32_t *len) {
    uint8_t *buf;
    if (!c) {
        buf = malloc(x->root_len ? x->root_len : 1);
        if (!buf || !rd(x, buf, x->root_len, x->root_off)) {
            free(buf);
            return NULL;
        }
        *len = x->root_len;
        return buf;
    }
    uint32_t maxc = DIR_MAX / x->cs, n = 0;
    uint32_t *cl = malloc(maxc * sizeof(*cl));
    if (!cl)
        return NULL;
    for (;;) {
        if (!clus_ok(x, c) || n == maxc) {
            free(cl);
            return NULL; /* broken chain, loop or a huge folder */
        }
        cl[n++] = c;
        uint32_t nx = fat_get(x, c);
        if (x->err) {
            free(cl);
            return NULL;
        }
        if (is_eoc(x, nx))
            break;
        c = nx;
    }
    buf = malloc((size_t)n * x->cs);
    for (uint32_t i = 0; buf && i < n;) {
        uint32_t j = i + 1;
        while (j < n && cl[j] == cl[j - 1] + 1)
            j++;
        if (!rd(x, buf + (size_t)i * x->cs, (j - i) * x->cs, x->data_off + (uint64_t)(cl[i] - 2) * x->cs)) {
            free(buf);
            buf = NULL;
        }
        i = j;
    }
    free(cl);
    *len = n * x->cs;
    return buf;
}

static uint32_t fat_mtime(uint16_t d, uint16_t t) {
    int y = 1980 + (d >> 9), m = (d >> 5) & 15, dd = d & 31;
    if (m < 1 || m > 12)
        m = 1;
    if (dd < 1)
        dd = 1;
    /* days from civil (Howard Hinnant), 1970-01-01 = 0 */
    y -= m <= 2;
    int era = y / 400, yoe = y - era * 400, mp = (m + 9) % 12;
    int doy = (153 * mp + 2) / 5 + dd - 1, doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int days = era * 146097 + doe - 719468;
    return (uint32_t)days * 86400u + (uint32_t)(t >> 11) * 3600u + (uint32_t)((t >> 5) & 63) * 60u + (uint32_t)(t & 31) * 2u;
}

static uint8_t sfn_sum(const uint8_t *e) {
    uint8_t s = 0;
    for (int i = 0; i < 11; i++)
        s = (uint8_t)(((s & 1) << 7) + (s >> 1) + e[i]);
    return s;
}

/* path[0..plen) is "main/..../" (with the trailing '/') */
static void walk(fat_t *x, uint32_t clus, char *path, size_t plen, int depth) {
    obb_t *o = x->o;
    uint32_t len = 0;
    uint8_t *d = depth > 16 ? NULL : read_dir(x, clus, &len);
    if (!d) {
        o->bad++;
        return;
    }
    uint16_t lfn[20 * 13 + 1];
    int lfn_seq = 0, lfn_ck = -1;
    for (uint32_t i = 0; i + 32 <= len; i += 32) {
        const uint8_t *e = d + i;
        if (e[0] == 0)
            break;
        if (e[0] == 0xE5) {
            lfn_seq = 0;
            continue;
        }
        if ((e[11] & 0x3F) == 0x0F) { /* long name part */
            int seq = e[0] & 0x1F;
            if (seq < 1 || seq > 20) {
                lfn_seq = 0;
                continue;
            }
            if (e[0] & 0x40) {
                memset(lfn, 0, sizeof(lfn));
                lfn_ck = e[13];
            } else if (seq != lfn_seq - 1 || e[13] != lfn_ck) {
                lfn_seq = 0;
                continue;
            }
            lfn_seq = seq;
            static const uint8_t at[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
            for (int k = 0; k < 13; k++)
                lfn[(seq - 1) * 13 + k] = rd16(e + at[k]);
            continue;
        }
        if (e[11] & 0x08) { /* volume label */
            lfn_seq = 0;
            continue;
        }
        char name[264];
        size_t nl = 0;
        if (lfn_seq == 1 && lfn_ck == sfn_sum(e)) {
            for (int k = 0; k < 20 * 13 && lfn[k] && lfn[k] != 0xFFFF; k++) {
                uint16_t ch = lfn[k];
                if (ch < 0x20 || ch > 0x7E) {
                    ch = '?';
                    o->nonascii++;
                }
                name[nl++] = (char)ch;
            }
        } else {
            int lb = e[12] & 0x08, le = e[12] & 0x10; /* NT lower-case bits */
            for (int k = 0; k < 8 && e[k] != ' '; k++) {
                char ch = (char)(k == 0 && e[0] == 0x05 ? 0xE5 : e[k]);
                name[nl++] = lb && ch >= 'A' && ch <= 'Z' ? ch + 32 : ch;
            }
            if (e[8] != ' ') {
                name[nl++] = '.';
                for (int k = 8; k < 11 && e[k] != ' '; k++)
                    name[nl++] = le && e[k] >= 'A' && e[k] <= 'Z' ? (char)(e[k] + 32) : (char)e[k];
            }
        }
        name[nl] = 0;
        lfn_seq = 0;
        if (!nl || !strcmp(name, ".") || !strcmp(name, ".."))
            continue;
        uint32_t c = (x->bits == 32 ? (uint32_t)rd16(e + 20) << 16 : 0) | rd16(e + 26);
        uint32_t size = rd32(e + 28);
        if (plen + nl + 2 >= 512 || memchr(name, '/', nl) || memchr(name, '\\', nl)) {
            o->bad++;
            continue;
        }
        memcpy(path + plen, name, nl + 1);
        if (e[11] & 0x10) {
            if (!add_dir(o, path, plen + nl))
                x->err = 1;
            path[plen + nl] = '/';
            if (clus_ok(x, c))
                walk(x, c, path, plen + nl + 1, depth + 1);
            else
                o->bad++;
            continue;
        }
        uint64_t off = 0;
        if (size) {
            uint32_t n = (uint32_t)((size + (uint64_t)x->cs - 1) / x->cs);
            off = x->data_off + (uint64_t)(c - 2) * x->cs;
            if (!clus_ok(x, c) || !clus_ok(x, c + n - 1) || off + size > x->image) {
                o->bad++;
                continue;
            }
            if (x->fat) { /* layout check: one contiguous run ending the chain */
                int ok = 1;
                for (uint32_t k = 0; k + 1 < n && ok; k++)
                    ok = fat_get(x, c + k) == c + k + 1;
                if (!ok || !is_eoc(x, fat_get(x, c + n - 1))) {
                    o->frag++;
                    continue;
                }
            }
        }
        if (!add_file(o, path, plen + nl, (uint32_t)off, size, fat_mtime(rd16(e + 24), rd16(e + 22))))
            x->err = 1;
    }
    free(d);
}

static const char *sort_pool;
static int ci_cmp(const char *a, const char *b) {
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
static int cmp_f(const void *a, const void *b) {
    return ci_cmp(sort_pool + ((const oent *)a)->name, sort_pool + ((const oent *)b)->name);
}
static int cmp_d(const void *a, const void *b) {
    return ci_cmp(sort_pool + *(const uint32_t *)a, sort_pool + *(const uint32_t *)b);
}

static void obb_free(obb_t *o) {
    free(o->f);
    free(o->d);
    free(o->pool);
    o->f = NULL;
    o->d = NULL;
    o->pool = NULL;
    o->nf = o->nd = o->cap_f = o->cap_d = o->pool_len = o->pool_cap = 0;
}

static void *memmem_(const void *h, size_t hl, const void *n, size_t nl) {
    for (size_t i = 0; nl && i + nl <= hl; i++)
        if (!memcmp((const char *)h + i, n, nl))
            return (void *)((const char *)h + i);
    return NULL;
}

/* 1 mounted; 0 not there; -1 there but unusable (o->why). */
static int obb_mount(obb_t *o, const char *path, int check) {
    pfd_t fd = p_open(path);
    if (fd < 0)
        return 0;
    uint64_t t0 = p_us();
    fat_t *x = calloc(1, sizeof(*x));
    if (!x) {
        p_close(fd);
        o->why = "no memory";
        return -1;
    }
    x->o = o;
    x->pg_no = -1;
    o->fd = fd;
    snprintf(o->where, sizeof(o->where), "%s", path);
    int64_t fsz = p_size(fd);
    uint8_t bs[512] = { 0 };
    o->why = NULL;
    if (fsz < 4096 || !rd(x, bs, 512, 0) || bs[510] != 0x55 || bs[511] != 0xAA)
        o->why = "no FAT boot sector";
    uint32_t bps = rd16(bs + 11), spc = bs[13], rsv = rd16(bs + 14), nfat = bs[16], rootent = rd16(bs + 17);
    uint32_t tot = rd16(bs + 19) ? rd16(bs + 19) : rd32(bs + 32), fatsz = rd16(bs + 22) ? rd16(bs + 22) : rd32(bs + 36);
    if (!o->why && ((bps != 512 && bps != 1024 && bps != 2048 && bps != 4096) || !spc || (spc & (spc - 1)) ||
                    bps * spc > 65536 || !rsv || !nfat || nfat > 4 || !fatsz || !tot))
        o->why = "bad FAT geometry";
    if (!o->why) {
        uint32_t rds = (rootent * 32 + bps - 1) / bps;
        uint64_t data_sec = (uint64_t)rsv + (uint64_t)nfat * fatsz + rds;
        if (data_sec >= tot)
            o->why = "bad FAT geometry";
        else {
            x->cs = bps * spc;
            x->nclus = (uint32_t)((tot - data_sec) / spc);
            x->bits = x->nclus < 4085 ? 12 : x->nclus < 65525 ? 16 : 32;
            x->fat_off = (uint64_t)rsv * bps;
            x->fat_bytes = (uint64_t)fatsz * bps;
            x->data_off = data_sec * bps;
            x->image = (uint64_t)tot * bps;
            x->root_off = ((uint64_t)rsv + (uint64_t)nfat * fatsz) * bps;
            x->root_len = rootent * 32;
            x->root_clus = x->bits == 32 ? rd32(bs + 44) : 0;
            o->bits = (int)x->bits;
            if (x->bits == 12)
                o->why = "FAT12 not handled";
            else if (x->image > (uint64_t)fsz || (uint64_t)fsz - x->image > 4096 || x->image >= 0xFFFFFFFFull)
                o->why = "image size does not match the file";
            else if (x->bits == 16 && !x->root_len)
                o->why = "bad FAT16 root";
        }
    }
    if (!o->why) { /* jobb footer: package name */
        uint8_t ft[256];
        uint32_t fl = (uint32_t)((uint64_t)fsz - x->image);
        if (fl > sizeof(ft))
            fl = sizeof(ft);
        if (fl < 24 || !rd(x, ft, fl, (uint64_t)fsz - fl) || !memmem_(ft, fl, "com.taleworlds.mbwarband", 24))
            o->why = "footer has no com.taleworlds.mbwarband (not a Warband OBB)";
    }
    /* layout check: switch obbcheck or an OBB of unknown size; a small FAT (FAT16 patch.60: 85 KB, one
     * read instead of ~20 page reads) is read whole anyway, and then checked for free */
    o->checked = check || fsz != o->known_size || x->fat_bytes <= 128 * 1024;
    if (!o->why && o->checked) {
        x->fat = malloc((size_t)x->fat_bytes);
        if (!x->fat || !rd(x, x->fat, (uint32_t)x->fat_bytes, x->fat_off))
            o->why = "cannot read the FAT for the layout check";
    }
    if (!o->why) {
        char path_buf[512];
        size_t tl = strlen(o->top);
        memcpy(path_buf, o->top, tl);
        path_buf[tl] = '/';
        if (!add_dir(o, o->top, tl))
            x->err = 1;
        walk(x, x->root_clus, path_buf, tl + 1, 0);
        if (x->err)
            o->why = "read error or no memory while indexing";
        else if (!o->nf)
            o->why = "no files";
    }
    free(x->fat);
    free(x);
    if (o->why) {
        obb_free(o);
        p_close(fd);
        o->fd = -1;
        o->us = (uint32_t)(p_us() - t0);
        return -1;
    }
    sort_pool = o->pool;
    qsort(o->f, o->nf, sizeof(*o->f), cmp_f);
    qsort(o->d, o->nd, sizeof(*o->d), cmp_d);
    o->loaded = 1;
    o->us = (uint32_t)(p_us() - t0);
    return 1;
}

void obb_prepare(void) {
    if (obb_state == 0) {
        /* OBB first unless obbcard (whether both OBBs are usable is known only after the index;
         * with one OBB or none the index is quick, the wait only covers its build) */
        pre_card_first = flag("obbcard");
        __sync_synchronize();
        obb_state = 1;
    }
}

void obb_build(void) {
    if (obb_state == 2)
        return;
    obb_state = 1;
    uint64_t t0 = p_us();
    int noobb = flag("noobb"), card = flag("obbcard"), first = flag("obbfirst"), check = flag("obbcheck");
    if (noobb) {
        mode_txt = "off (noobb)";
        p_log("[obb] off (noobb): game files from main/ and patch/ on the card\n");
        __sync_synchronize();
        obb_state = 2;
        return;
    }
#ifdef OBBIO_HOST_TEST
    for (int w = 0; w < 2; w++) {
        obbs[w].fd = -1;
        if (host_obb[w] && obb_mount(&obbs[w], host_obb[w], check) == 0)
            obbs[w].why = "not found";
    }
#else
    static const char *const dirs[] = { DATA_PATH, DATA_PATH "obb/", "ux0:android/obb/com.taleworlds.mbwarband/" };
    for (int w = 0; w < 2; w++) {
        obbs[w].fd = -1;
        int r = 0;
        char p[160];
        for (unsigned k = 0; k < sizeof(dirs) / sizeof(dirs[0]) && !r; k++) {
            snprintf(p, sizeof(p), "%s%s", dirs[k], obbs[w].file);
            r = obb_mount(&obbs[w], p, check);
        }
        if (!r)
            obbs[w].why = "not found";
    }
#endif
    char top[24];
    for (int w = 0; w < 2; w++) {
        snprintf(top, sizeof(top), "%s%s", DATA_PATH, obbs[w].top);
        obbs[w].card_root = p_isdir(top);
    }
    int any = obbs[0].loaded || obbs[1].loaded, both = obbs[0].loaded && obbs[1].loaded;
    /* OBB first by default when both OBBs are usable; obbcard restores "card files win" */
    first = !card && (both || first);
    obb_mode = !any ? 0 : first ? 2 : 1;
    mode_txt = !any ? "none (no usable OBB)"
               : first ? (both && !flag("obbfirst") ? "obbfirst (default with both OBBs: OBB wins over extracted files)"
                                                    : "obbfirst (OBB wins over extracted files)")
               : card  ? "obbcard (extracted files on the card win)"
                       : "card first (only one OBB usable: extracted files on the card win)";
    uint32_t ms = (uint32_t)((p_us() - t0) / 1000);
    p_log("[obb] main: %u files, patch: %u files, index %u ms, mode %s\n", obbs[0].nf, obbs[1].nf, ms, mode_txt);
    for (int w = 0; w < 2; w++) {
        obb_t *o = &obbs[w];
        if (o->loaded)
            p_log("[obb] %s: %s FAT%d, %u files %u dirs, %u reads %u KB in %u ms, %s, bad %u, fragmented %u, "
                  "non-ascii names %u; %s/ on the card: %s\n",
                  o->file, o->where, o->bits, o->nf, o->nd, o->nreads, o->rbytes >> 10, o->us / 1000,
                  o->checked ? "layout checked against the FAT" : "known layout (contiguity trusted)", o->bad, o->frag,
                  o->nonascii, o->top, o->card_root ? "yes" : "no");
        else
            p_log("[obb] %s: %s%s%s\n", o->file, o->why ? o->why : "not used", o->where[0] ? " at " : "", o->where);
    }
    __sync_synchronize();
    obb_state = 2;
}

int obb_active(void) {
    return obb_ready() && obb_mode != 0;
}

/* ---- paths ------------------------------------------------------------------------------- */

/* "<DATA_PATH>main/..." in any spelling (case, '\\', "//", "./", "..", leading '/', "ux0:/") ->
 * "main/..." in buf; NULL if not under DATA_PATH. */
static const char *rel_key(const char *in, char *buf, size_t n) {
    size_t j = 0;
    const char *s = in;
    while (*s == '/' || *s == '\\')
        s++;
    while (*s) {
        const char *e = s;
        while (*e && *e != '/' && *e != '\\')
            e++;
        size_t L = (size_t)(e - s);
        if (L == 1 && s[0] == '.') {
        } else if (L == 2 && s[0] == '.' && s[1] == '.') {
            while (j && buf[j - 1] != '/')
                j--;
            if (j)
                j--;
        } else {
            if (j) {
                if (j + 1 >= n)
                    return NULL;
                buf[j++] = '/';
            }
            if (j + L >= n)
                return NULL;
            memcpy(buf + j, s, L);
            j += L;
        }
        s = e;
        while (*s == '/' || *s == '\\')
            s++;
    }
    buf[j] = 0;
    static const char dp[] = DATA_PATH; /* "ux0:data/warband/" */
    size_t dl = sizeof(dp) - 1;
    if (dl && dp[dl - 1] == '/')
        dl--;
    const char *k = NULL;
    if (!strncasecmp(buf, dp, dl))
        k = buf + dl;
    else {
        const char *c = strchr(dp, ':');
        size_t pl = c ? (size_t)(c - dp) + 1 : 0;
        if (pl && pl < dl && dp[pl] != '/' && !strncasecmp(buf, dp, pl) && buf[pl] == '/' &&
            !strncasecmp(buf + pl + 1, dp + pl, dl - pl))
            k = buf + dl + 1;
    }
    if (!k || (*k && *k != '/'))
        return NULL;
    return *k ? k + 1 : k;
}

static int top_of(const char *k) {
    for (int w = 0; w < 2; w++) {
        size_t tl = strlen(obbs[w].top);
        if (!strncasecmp(k, obbs[w].top, tl) && (k[tl] == '/' || !k[tl]))
            return w;
    }
    return -1;
}

static const oent *find_file(const obb_t *o, const char *k) {
    uint32_t lo = 0, hi = o->nf;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        int c = ci_cmp(k, o->pool + o->f[mid].name);
        if (!c)
            return &o->f[mid];
        if (c < 0)
            hi = mid;
        else
            lo = mid + 1;
    }
    return NULL;
}

static int find_dir(const obb_t *o, const char *k) {
    uint32_t lo = 0, hi = o->nd;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        int c = ci_cmp(k, o->pool + o->d[mid]);
        if (!c)
            return 1;
        if (c < 0)
            hi = mid;
        else
            lo = mid + 1;
    }
    return 0;
}

/* -1 not an OBB path (or that OBB not loaded / index not ready); 0 an OBB tree path the index lacks;
 * 1 file (*fe); 2 folder. */
static int lookup(const char *path, int *w, const oent **fe) {
    char b[512];
    if (!path || !obb_state)
        return -1;
    /* review fix: the key first, so only main/ and patch/ paths wait for the index (a first version:
     * every read-only fopen/open/stat, vtex/ and Savegames included, waited while it was built) */
    const char *k = rel_key(path, b, sizeof(b));
    if (!k || (*w = top_of(k)) < 0 || !obb_ready() || !obb_mode || !obbs[*w].loaded)
        return -1;
    const oent *f = find_file(&obbs[*w], k);
    if (f) {
        *fe = f;
        return 1;
    }
    return find_dir(&obbs[*w], k) ? 2 : 0;
}

/* Review fix: 1 when the index is still being built, obbfirst is off and the path is under main/ or
 * patch/: the caller tries the card now (a card file wins in that case whatever the index says) and
 * routes, waiting for the index, only if the card lacks it. */
static int card_now(const char *path) {
    char b[512];
    if (obb_state != 1 || pre_card_first != 1 || !path)
        return 0;
    const char *k = rel_key(path, b, sizeof(b));
    return k && top_of(k) >= 0;
}

enum { RT_CARD, RT_OBB, RT_CARD_THEN_OBB, RT_NONE };
static int route(const char *path, int *w, const oent **fe, int *kind) {
    *kind = lookup(path, w, fe);
    if (*kind < 0)
        return RT_CARD;
    if (*kind == 0) {
        if (ADD(s_miss, 1) < 12) /* the first few, to tell engine probes from real gaps */
            p_log("[obb] miss %s\n", path);
        return obbs[*w].card_root ? RT_CARD : RT_NONE;
    }
    return obb_mode == 2 || !obbs[*w].card_root ? RT_OBB : RT_CARD_THEN_OBB;
}

static void count_open(int w, const oent *fe) {
    const char *k = obbs[w].pool + fe->name;
    int c = 5;
    if (w == 1)
        c = 4;
    else if (!strncasecmp(k, "main/CommonRes/", 15))
        c = 0;
    else if (!strncasecmp(k, "main/Textures/", 14))
        c = 1;
    else if (!strncasecmp(k, "main/Sounds/", 12))
        c = 2;
    else if (!strncasecmp(k, "main/music/", 11))
        c = 3;
    ADD(s_cat[c], 1);
}

/* ---- virtual fds -------------------------------------------------------------------------- */

typedef struct { volatile int used; int w; uint32_t base, size, mtime; int64_t pos; } vfile;
static vfile vt[VIO_FD_MAX];

static vfile *vget(int fd) {
    unsigned i = (unsigned)(fd - VIO_FD_BASE);
    return i < VIO_FD_MAX && vt[i].used ? &vt[i] : NULL;
}

int vio_is_vfd(int fd) { return vget(fd) != NULL; }

static int vfd_new(int w, const oent *fe) {
    for (int i = 0; i < VIO_FD_MAX; i++)
        if (!vt[i].used && __sync_bool_compare_and_swap(&vt[i].used, 0, 1)) {
            vt[i].w = w;
            vt[i].base = fe->off;
            vt[i].size = fe->size;
            vt[i].mtime = fe->mtime;
            vt[i].pos = 0;
            __sync_synchronize();
            count_open(w, fe);
            uint32_t live = ADD(s_vfd_live, 1) + 1, pk;
            while ((pk = s_vfd_peak) < live && !__sync_bool_compare_and_swap(&s_vfd_peak, pk, live))
                ;
            return VIO_FD_BASE + i;
        }
    errno = EMFILE;
    return -1;
}

ssize_t vio_read(int fd, void *buf, size_t n) {
    vfile *v = vget(fd);
    if (!v)
        return read(fd, buf, n);
    if (v->pos >= v->size || !n)
        return 0;
    if ((int64_t)n > (int64_t)v->size - v->pos)
        n = (size_t)(v->size - v->pos);
    uint64_t t0 = p_us();
    int r = p_pread(obbs[v->w].fd, buf, (uint32_t)n, (uint64_t)v->base + (uint64_t)v->pos);
    ADD(s_us, p_us() - t0);
    ADD(s_preads, 1);
    if (r < 0) {
        errno = EIO;
        return -1;
    }
    v->pos += r;
    ADD(s_bytes, r);
    return r;
}

off_t vio_lseek(int fd, off_t off, int whence) {
    vfile *v = vget(fd);
    if (!v)
        return lseek(fd, off, whence);
    int64_t p = whence == SEEK_SET ? (int64_t)off : whence == SEEK_CUR ? v->pos + off : whence == SEEK_END ? (int64_t)v->size + off : -1;
    if (p < 0 || p > 0x7FFFFFFF) {
        errno = EINVAL;
        return (off_t)-1;
    }
    v->pos = p;
    return (off_t)p;
}

static void fill_stat(struct stat *st, int dir, uint32_t size, uint32_t mtime) {
    memset(st, 0, sizeof(*st));
    st->st_mode = dir ? S_IFDIR | 0555 : S_IFREG | 0444;
    st->st_nlink = 1;
    st->st_size = dir ? 0 : (off_t)size;
    st->st_mtime = st->st_atime = st->st_ctime = (time_t)mtime;
}

int vio_fstat(int fd, struct stat *st) {
    vfile *v = vget(fd);
    if (!v)
        return fstat(fd, st);
    fill_stat(st, 0, v->size, v->mtime);
    return 0;
}

int vio_close(int fd) {
    vfile *v = vget(fd);
    if (!v)
        return close(fd);
    __sync_synchronize();
    v->used = 0;
    __sync_fetch_and_sub(&s_vfd_live, 1);
    return 0;
}

static ssize_t ck_read(void *c, char *b, size_t n) { return vio_read((int)(intptr_t)c, b, n); }
static int ck_seek(void *c, ck_off_t *o, int wh) {
    off_t r = vio_lseek((int)(intptr_t)c, (off_t)*o, wh);
    if (r == (off_t)-1)
        return -1;
    *o = r;
    return 0;
}
static int ck_close(void *c) { return vio_close((int)(intptr_t)c); }

static FILE *vfd_file(int fd) {
    cookie_io_functions_t io = { ck_read, NULL, ck_seek, ck_close };
    FILE *f = fopencookie((void *)(intptr_t)fd, "rb", io);
    if (!f)
        return NULL;
    SET_FILENO(f, fd); /* the engine's filebuf reads fp->_file (inline fileno) and calls read() on it */
    return f;
}

FILE *vio_fdopen(int fd, const char *mode) {
    if (!vget(fd) || (mode && strpbrk(mode, "wa+"))) {
        errno = EBADF;
        return NULL;
    }
    return vfd_file(fd);
}

static FILE *obb_fopen(int w, const oent *fe) {
    int fd = vfd_new(w, fe);
    if (fd < 0)
        return NULL;
    FILE *f = vfd_file(fd);
    if (!f) {
        vio_close(fd);
        return NULL;
    }
    ADD(s_fopen, 1);
    return f;
}

/* ---- path calls --------------------------------------------------------------------------- */

FILE *vio_fopen(const char *path, const char *mode) {
    if (!path || !mode || strpbrk(mode, "wa+"))
        return c_fopen(path, mode);
    int w = -1, kind, tried = card_now(path);
    if (tried) {
        FILE *f = c_fopen(path, mode);
        if (f) {
            ADD(s_card_early, 1);
            return f;
        }
    }
    const oent *fe = NULL;
    switch (route(path, &w, &fe, &kind)) {
    case RT_NONE:
        errno = ENOENT;
        return NULL;
    case RT_CARD_THEN_OBB: {
        FILE *f = tried ? NULL : c_fopen(path, mode);
        if (f) {
            ADD(s_card_won, 1);
            return f;
        }
        break;
    }
    case RT_OBB:
        break;
    default:
        return c_fopen(path, mode);
    }
    if (kind == 2) {
        errno = EISDIR;
        return NULL;
    }
    return obb_fopen(w, fe);
}

int vio_open(const char *path, int flags, int mode) {
    if (!path || (flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC | O_APPEND)))
        return c_open(path, flags, mode);
    int w = -1, kind, tried = card_now(path);
    if (tried) {
        int fd = c_open(path, flags, mode);
        if (fd >= 0) {
            ADD(s_card_early, 1);
            return fd;
        }
    }
    const oent *fe = NULL;
    switch (route(path, &w, &fe, &kind)) {
    case RT_NONE:
        errno = ENOENT;
        return -1;
    case RT_CARD_THEN_OBB: {
        int fd = tried ? -1 : c_open(path, flags, mode);
        if (fd >= 0) {
            ADD(s_card_won, 1);
            return fd;
        }
        break;
    }
    case RT_OBB:
        break;
    default:
        return c_open(path, flags, mode);
    }
    if (kind == 2) {
        errno = EISDIR;
        return -1;
    }
    int fd = vfd_new(w, fe);
    if (fd >= 0)
        ADD(s_open, 1);
    return fd;
}

int vio_stat(const char *path, struct stat *st) {
    int w = -1, kind, tried = card_now(path);
    if (tried && !c_stat(path, st)) {
        ADD(s_card_early, 1);
        return 0;
    }
    const oent *fe = NULL;
    switch (route(path, &w, &fe, &kind)) {
    case RT_NONE:
        errno = ENOENT;
        return -1;
    case RT_CARD_THEN_OBB:
        if (!tried && !c_stat(path, st)) {
            ADD(s_card_won, 1);
            return 0;
        }
        break;
    case RT_OBB:
        break;
    default:
        return c_stat(path, st);
    }
    ADD(s_stat, 1);
    fill_stat(st, kind == 2, kind == 1 ? fe->size : 0, kind == 1 ? fe->mtime : 0);
    return 0;
}

int vio_pread_path(const char *path, void *buf, uint32_t n, uint32_t off) {
    int w = -1, kind, tried = card_now(path);
    if (tried) {
        pfd_t fd = p_open_card(path);
        if (fd >= 0) {
            int got = p_pread(fd, buf, n, off);
            p_close(fd);
            ADD(s_card_early, 1);
            return got;
        }
    }
    const oent *fe = NULL;
    int r = route(path, &w, &fe, &kind);
    if (r == RT_NONE)
        return -1;
    if (r == RT_CARD || (r == RT_CARD_THEN_OBB && !tried)) {
        pfd_t fd = p_open_card(path);
        if (fd >= 0) {
            int got = p_pread(fd, buf, n, off);
            p_close(fd);
            if (r == RT_CARD_THEN_OBB)
                ADD(s_card_won, 1);
            return got;
        }
        if (r == RT_CARD)
            return -1;
    }
    if (kind != 1 || off >= fe->size)
        return kind == 1 ? 0 : -1;
    if (n > fe->size - off)
        n = fe->size - off;
    uint64_t t0 = p_us();
    int got = p_pread(obbs[w].fd, buf, n, (uint64_t)fe->off + off);
    ADD(s_us, p_us() - t0);
    ADD(s_preads, 1);
    if (got > 0)
        ADD(s_bytes, got);
    return got;
}

int vio_size(const char *path, uint32_t *size) {
    struct stat st;
    if (vio_stat(path, &st) || !S_ISREG(st.st_mode))
        return -1;
    *size = (uint32_t)st.st_size;
    return 0;
}

/* ---- listings ----------------------------------------------------------------------------- */

int obb_list_first(const char *rel) {
    if (!obb_ready() || !obb_mode)
        return 0;
    int w = top_of(rel);
    return w >= 0 && obbs[w].loaded && (obb_mode == 2 || !obbs[w].card_root);
}

int obb_list(const char *rel, obb_list_cb cb, void *ctx) {
    if (!obb_ready() || !obb_mode)
        return -1;
    int w = top_of(rel);
    if (w < 0 || !obbs[w].loaded || !find_dir(&obbs[w], rel))
        return -1;
    const obb_t *o = &obbs[w];
    char pre[256];
    size_t pl = (size_t)snprintf(pre, sizeof(pre), "%s/", rel);
    if (pl >= sizeof(pre))
        return -1;
    int nfile = 0;
    /* files: first entry >= prefix, then while the prefix matches */
    uint32_t lo = 0, hi = o->nf;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (ci_cmp(o->pool + o->f[mid].name, pre) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    for (uint32_t i = lo; i < o->nf && !strncasecmp(o->pool + o->f[i].name, pre, pl); i++) {
        const char *n = o->pool + o->f[i].name + pl;
        if (!strchr(n, '/')) {
            cb(ctx, n, o->f[i].size, 0);
            nfile++;
        }
    }
    lo = 0;
    hi = o->nd;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (ci_cmp(o->pool + o->d[mid], pre) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    for (uint32_t i = lo; i < o->nd && !strncasecmp(o->pool + o->d[i], pre, pl); i++) {
        const char *n = o->pool + o->d[i] + pl;
        if (*n && !strchr(n, '/'))
            cb(ctx, n, 0, 1);
    }
    return nfile;
}

/* ---- end of boot -------------------------------------------------------------------------- */

void obb_boot_line(void) {
    if (!obb_mode) {
        p_log("[obb] served nothing (%s)\n", mode_txt);
        return;
    }
    p_log("[obb] served opens %u (fopen %u, open %u; brf %u, tex %u, snd %u, music %u, patch %u, other %u), "
          "stats %u, reads %u KB in %u preads %u ms; card files won %u (+%u before the index), misses %u (path not "
          "in the OBB); callers waited for the index %u times, %u ms; open fds %u, peak %u of %u\n",
          s_fopen + s_open, s_fopen, s_open, s_cat[0], s_cat[1], s_cat[2], s_cat[3], s_cat[4], s_cat[5], s_stat,
          s_bytes >> 10, s_preads, s_us / 1000, s_card_won, s_card_early, s_miss, s_wait_n, s_wait_us / 1000,
          s_vfd_live, s_vfd_peak, VIO_FD_MAX);
}

#ifdef OBBIO_HOST_TEST
void obb_host_setup(const char *main_obb, const char *patch_obb, const char *card_root, int noobb, int obbfirst,
                    int obbcheck) {
    host_obb[0] = main_obb;
    host_obb[1] = patch_obb;
    snprintf(host_root, sizeof(host_root), "%s", card_root);
    host_noobb = noobb;
    host_obbfirst = obbfirst;
    host_obbcheck = obbcheck;
    for (int i = 0; i < VIO_FD_MAX; i++)
        vt[i].used = 0;
    for (int w = 0; w < 2; w++) {
        if (obbs[w].loaded)
            p_close(obbs[w].fd);
        obb_free(&obbs[w]);
        obbs[w].loaded = obbs[w].card_root = obbs[w].checked = 0;
        obbs[w].nreads = obbs[w].rbytes = obbs[w].bad = obbs[w].frag = obbs[w].nonascii = 0;
        obbs[w].where[0] = 0;
        obbs[w].why = NULL;
    }
    obb_mode = 0;
    obb_state = 0;
    s_fopen = s_open = s_stat = s_preads = s_bytes = s_us = s_card_won = s_miss = s_wait_n = s_wait_us = 0;
    s_card_early = s_vfd_live = s_vfd_peak = 0;
    pre_card_first = -1;
    memset((void *)s_cat, 0, sizeof(s_cat));
}
#endif
