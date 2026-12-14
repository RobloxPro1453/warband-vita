/* Host test of the installer step source/install/obb_check_place.c and the OBB manifest reader
 * source/install/obbman.c, on the real OBB files; source/obbio.c (OBBIO_HOST_TEST) is linked in to
 * compare the game's own index with the manifest.
 *
 * build: gcc -O2 -Wall -D_GNU_SOURCE -DOBBIO_HOST_TEST -Isource -Isource/install \
 *            source/install/obbman.c source/install/obb_check_place.c source/obbio.c \
 *            extras/scripts/obb_check_place_test.c -lz -o obb_check_place_test
 * usage: obb_check_place_test MAIN.obb PATCH.obb OBBS.zip META_DIR WORK_DIR [full]
 *   META_DIR: folder with obbman.txt (extras/scripts/make_obbman.py)
 *   WORK_DIR: an empty folder on the same file system as the OBBs. Each scenario builds a small
 *             fake card there (ux0/data/warband/...) from hard links to the OBBs (no copies; the
 *             step only ever renames inside the fake card) and sparse fake files; at the end the
 *             links and fakes are unlinked again (a name is unlinked only if it has another link
 *             or is one of the fakes made here), the folders stay.
 *   full:     also run OBB_PLACE_FULL (whole-file CRC32, 826 MB) and the full content cross-check
 *             (every file read through obbio and through the manifest, CRC32 compared).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/stat.h>
#include <zlib.h>
#include "inst.h"
#include "obbman.h"
#include "obb_check_place.h"
#include "obbio.h"

static const char *MAIN, *PATCH, *ZIP, *META, *WORK;
static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static obbman M;
static char made[256][512]; /* names created here, unlinked at the end */
static int nmade;

static void mkdirs(const char *p) {
    char b[512];
    snprintf(b, sizeof(b), "%s", p);
    for (char *s = b + 1; *s; s++)
        if (*s == '/') {
            *s = 0;
            mkdir(b, 0755);
            *s = '/';
        }
    mkdir(b, 0755);
}
static void remember(const char *p) { snprintf(made[nmade++], sizeof(made[0]), "%s", p); }
static void hlink(const char *src, const char *dst) {
    if (link(src, dst)) {
        printf("link %s -> %s: %s\n", src, dst, strerror(errno));
        exit(2);
    }
    remember(dst);
}
/* sparse file of size bytes; head/tail bytes copied from src (NULL: zeros) */
static void fake(const char *dst, uint64_t size, const char *src, uint32_t head, uint32_t tail, uint32_t tail_ver) {
    int fd = open(dst, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0 || ftruncate(fd, (off_t)size)) {
        printf("fake %s: %s\n", dst, strerror(errno));
        exit(2);
    }
    if (src) {
        int s = open(src, O_RDONLY);
        struct stat st;
        fstat(s, &st);
        static uint8_t b[1 << 20];
        if (head && pread(s, b, head, 0) == (ssize_t)head && pwrite(fd, b, head, 0) != (ssize_t)head)
            exit(2);
        if (tail && pread(s, b, tail, st.st_size - tail) == (ssize_t)tail) {
            if (tail_ver) /* footer: package version at footer start + 4 (footer_len 48 -> start = size-56) */
                memcpy(b + tail - 56 + 4, &tail_ver, 4);
            if (pwrite(fd, b, tail, (off_t)size - tail) != (ssize_t)tail)
                exit(2);
        }
        close(s);
    }
    close(fd);
    remember(dst);
}
static int exists(const char *p) { struct stat st; return !stat(p, &st); }
static uint64_t fsize(const char *p) { struct stat st; return stat(p, &st) ? 0 : (uint64_t)st.st_size; }

typedef struct { char root[512], data[512], drop[512], obbdir[512], android[512], err[300]; inst_ctx ctx; } scen;
static void scen_new(scen *s, const char *name) {
    snprintf(s->root, sizeof(s->root), "%s/%s", WORK, name);
    if (exists(s->root)) {
        printf("%s exists: give an empty WORK_DIR\n", s->root);
        exit(2);
    }
    snprintf(s->data, sizeof(s->data), "%s/ux0/data/warband/", s->root);
    snprintf(s->drop, sizeof(s->drop), "%sinstall/", s->data);
    snprintf(s->obbdir, sizeof(s->obbdir), "%sobb/", s->data);
    snprintf(s->android, sizeof(s->android), "%s/ux0/android/obb/com.taleworlds.mbwarband/", s->root);
    mkdirs(s->drop);
    mkdirs(s->obbdir);
    mkdirs(s->android);
    memset(&s->ctx, 0, sizeof(s->ctx));
    s->ctx.data_dir = s->data;
    s->ctx.meta_dir = META;
    s->ctx.err = s->err;
    s->ctx.err_len = sizeof(s->err);
    s->err[0] = 0;
}
static char *P(const char *dir, const char *name) {
    static char b[8][512];
    static int i;
    i = (i + 1) & 7;
    snprintf(b[i], sizeof(b[i]), "%s%s", dir, name);
    return b[i];
}
#define CANON(w) (M.obb[w].canon)

/* progress: monotonic, ends at total */
typedef struct { int calls, bad, cancel_after; uint64_t last, total; } progstat;
static progstat PS;
static int on_prog(const inst_ctx *ctx, const char *step, uint64_t done, uint64_t total) {
    (void)ctx;
    PS.calls++;
    if (strcmp(step, "obb") || done < PS.last || done > total)
        PS.bad++;
    PS.last = done;
    PS.total = total;
    return PS.cancel_after && PS.calls >= PS.cancel_after;
}

static int run(scen *s, unsigned flags, obb_place_result *r, const char *label) {
    memset(&PS, 0, sizeof(PS));
    double t = now();
    int rc = inst_obb_check_place_ex(&s->ctx, on_prog, flags, NULL, r);
    t = now() - t;
    printf("  [%s] rc %d (%s) %.3f s, %llu KB checked, progress calls %d%s%s\n", label, rc, inst_strerror(rc), t,
           (unsigned long long)(r->bytes_read >> 10), PS.calls, s->err[0] ? ", err: " : "", s->err);
    for (int w = 0; w < 2; w++)
        printf("     %s: status %d path '%s' from '%s' aside '%s' bad '%s' extra %u '%s'\n", w ? "patch" : "main ",
               r->status[w], r->path[w], r->from[w], r->aside[w], r->bad[w], r->extra[w], r->extra_path[w]);
    CHECK(!PS.bad, "%s: progress not monotonic or wrong step", label);
    if (rc >= 0)
        CHECK(PS.last == PS.total && PS.calls > 0, "%s: progress did not end at total", label);
    return rc;
}

/* ---- index cross-check: obbio's runtime index vs the manifest ---------------------------------- */

typedef struct { char **names; uint32_t *sizes; int n, cap; } list_t;
static void list_cb(void *ctx, const char *name, uint32_t size, int isdir) {
    list_t *l = ctx;
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 1024;
        l->names = realloc(l->names, l->cap * sizeof(char *));
        l->sizes = realloc(l->sizes, l->cap * sizeof(uint32_t));
    }
    l->names[l->n] = strdup(name);
    l->sizes[l->n++] = isdir ? 0xFFFFFFFFu : size;
}
static list_t all;
static void walk(const char *rel) {
    list_t l = { 0 };
    obb_list(rel, list_cb, &l);
    for (int i = 0; i < l.n; i++) {
        char p[512];
        snprintf(p, sizeof(p), "%s/%s", rel, l.names[i]);
        if (l.sizes[i] == 0xFFFFFFFFu)
            walk(p);
        else
            list_cb(&all, p, l.sizes[i], 0);
        free(l.names[i]);
    }
    free(l.names);
    free(l.sizes);
}

static void index_check(const char *main_path, const char *patch_path, int full) {
    printf("index cross-check (obbio host build vs manifest)%s\n", full ? ", full content" : "");
    char card[512];
    snprintf(card, sizeof(card), "%s/emptycard/", WORK);
    mkdirs(card);
    obb_host_setup(main_path, patch_path, card, 0, 1, 1); /* obbfirst, obbcheck (whole FAT layout check) */
    obb_prepare();
    obb_build();
    all.n = 0;
    walk("main");
    walk("patch");
    CHECK(all.n == (int)(M.obb[0].nf + M.obb[1].nf), "obbio lists %d files, manifest %u", all.n, M.obb[0].nf + M.obb[1].nf);
    int miss = 0, size_bad = 0;
    for (int i = 0; i < all.n; i++) {
        const obbman_file *f = obbman_find(&M, all.names[i]);
        if (!f)
            miss++;
        else if (f->size != all.sizes[i])
            size_bad++;
    }
    CHECK(!miss && !size_bad, "obbio names missing from the manifest %d, size differs %d", miss, size_bad);
    printf("  obbio: %d files listed; in the manifest with the same size: %d\n", all.n, all.n - miss - size_bad);

    obbsrc src;
    CHECK(obbsrc_open(&src, &M, main_path, patch_path) == INST_OK, "obbsrc_open");
    /* every file through obbio (vio_pread_path) and through the manifest offsets (obbsrc_load),
     * CRC32 against the manifest; without 'full' only the first 64 KB through obbio, whole files
     * through obbsrc for files up to 256 KB */
    uint32_t nok = 0, nbad = 0, nload = 0;
    uint64_t bytes = 0;
    static uint8_t buf[1 << 20];
    double t = now();
    for (int w = 0; w < 2; w++)
        for (uint32_t i = 0; i < M.obb[w].nf; i++) {
            const obbman_file *f = &M.obb[w].f[i];
            char vp[600];
            snprintf(vp, sizeof(vp), "ux0:data/warband/%s", f->name);
            uint32_t lim = full ? f->size : (f->size < 65536 ? f->size : 65536);
            uLong c1 = crc32(0, Z_NULL, 0), c2 = crc32(0, Z_NULL, 0);
            int ok = 1;
            for (uint32_t off = 0; off < lim && ok;) {
                uint32_t n = lim - off < sizeof(buf) ? lim - off : sizeof(buf);
                int g = vio_pread_path(vp, buf, n, off);
                if (g != (int)n)
                    ok = 0;
                else {
                    c1 = crc32(c1, buf, n);
                    int g2 = obbsrc_read(&src, f, off, buf, n);
                    if (g2 != (int)n)
                        ok = 0;
                    else
                        c2 = crc32(c2, buf, n);
                }
                off += n;
            }
            bytes += lim;
            if (ok && c1 != c2)
                ok = 0;
            if (ok && lim == f->size && (uint32_t)c1 != f->crc)
                ok = 0;
            if (ok && (full || f->size <= 256 * 1024)) {
                void *b = NULL;
                int e = obbsrc_load(&src, f, &b);
                if (e != INST_OK)
                    ok = 0;
                free(b);
                nload++;
            }
            if (ok)
                nok++;
            else if (nbad++ < 5)
                printf("  differs: %s\n", f->name);
        }
    t = now() - t;
    CHECK(!nbad, "%u files differ between obbio, the manifest offsets and the manifest CRC32", nbad);
    printf("  %u files equal (obbio bytes == manifest-offset bytes%s), %u whole-file loads CRC OK, %.1f MB in %.1f s\n",
           nok, full ? " == manifest CRC32" : ", CRC32 checked where read whole", nload, bytes / 1048576.0, t);

    /* obbstream: out-of-order reads, then verify covers the rest; a damaged CRC is caught */
    const obbman_file *f = obbman_find(&M, "main/Sounds/../Sounds/x"); /* not normalised: must miss */
    CHECK(!f, "obbman_find normalises paths");
    f = NULL;
    for (uint32_t i = 0; i < M.obb[0].nf && !f; i++)
        if (M.obb[0].f[i].size > 3 * 1024 * 1024)
            f = &M.obb[0].f[i];
    if (f) {
        char up[512];
        snprintf(up, sizeof(up), "%s", f->name);
        for (char *p = up; *p; p++)
            if (*p >= 'a' && *p <= 'z')
                *p -= 32;
        CHECK(obbman_find(&M, up) == f, "case-insensitive find %s", up);
        obbstream st;
        obbstream_init(&st, &src, f);
        int r1 = obbstream_read(&st, buf, 100000);
        obbstream_seek(&st, -4096, SEEK_END);
        int r2 = obbstream_read(&st, buf, 8192);
        obbstream_seek(&st, 100000, SEEK_SET);
        int r3 = obbstream_read(&st, buf, 50000);
        CHECK(r1 == 100000 && r2 == 4096 && r3 == 50000 && st.crc_pos == 150000, "obbstream reads %d %d %d pos %u", r1, r2, r3, st.crc_pos);
        CHECK(obbstream_verify(&st) == INST_OK, "obbstream_verify %s", f->name);
        obbman_file g = *f;
        g.crc ^= 1;
        obbstream_init(&st, &src, &g);
        CHECK(obbstream_verify(&st) == INST_E_BADINPUT, "obbstream_verify does not catch a CRC mismatch");
        void *b = NULL;
        CHECK(obbsrc_load(&src, &g, &b) == INST_E_BADINPUT && !b, "obbsrc_load does not catch a CRC mismatch");
        printf("  obbstream on %s (%u B): out-of-order reads + verify OK, CRC mismatch caught\n", f->name, f->size);
    }
    obbsrc_close(&src);
}

int main(int argc, char **argv) {
    if (argc < 6) {
        fprintf(stderr, "usage: %s MAIN.obb PATCH.obb OBBS.zip META_DIR WORK_DIR [full]\n", argv[0]);
        return 2;
    }
    MAIN = argv[1];
    PATCH = argv[2];
    ZIP = argv[3];
    META = argv[4];
    WORK = argv[5];
    int full = argc > 6 && !strcmp(argv[6], "full");
    char err[256];
    char mp[512];
    snprintf(mp, sizeof(mp), "%s%s", META, OBBMAN_FILE);
    double t = now();
    int rc = obbman_load(&M, mp, err, sizeof(err));
    printf("manifest: rc %d, %.1f ms; main %u files %u regions %llu KB, patch %u files %u regions %llu KB\n", rc,
           (now() - t) * 1000, M.obb[0].nf, M.obb[0].nreg, (unsigned long long)(M.obb[0].reg_bytes >> 10), M.obb[1].nf,
           M.obb[1].nreg, (unsigned long long)(M.obb[1].reg_bytes >> 10));
    if (rc)
        return printf("%s\n", err), 1;
    CHECK(M.obb[0].nf == 1483 && M.obb[1].nf == 1455, "file counts");
    CHECK(M.obb[0].size == 743735352u && M.obb[1].size == 89301048u, "sizes");
    CHECK(M.obb[0].crc == 0x812e4d8du && M.obb[1].crc == 0xd5bb4507u, "whole-file CRC32s");
    CHECK(!strcmp(M.obb[0].md5, "f6559817b01b54a2b5eaa0099da2a184") && !strcmp(M.obb[1].md5, "6588afa12d2db40b0a4d6ecc8a204567"), "md5");
    mkdirs(WORK);

    /* a broken manifest is refused */
    {
        char bp[512], bd[512];
        snprintf(bd, sizeof(bd), "%s/badman/", WORK);
        mkdirs(bd);
        snprintf(bp, sizeof(bp), "%s%s", bd, OBBMAN_FILE);
        FILE *f = fopen(bp, "w");
        fputs("WBOBBMAN 1\nobb main x 1 40 com.taleworlds.mbwarband 0 0 0 32 1 1\nfile main 0 zz 0 main/a\n", f);
        fclose(f);
        remember(bp);
        obbman b;
        CHECK(obbman_load(&b, bp, err, sizeof(err)) == INST_E_BADINPUT, "bad manifest accepted");
        printf("bad manifest refused: %s\n", err);
    }

    scen s;
    obb_place_result r;

    printf("S1 drop folder, odd names, APK next to them; dry run, real run, second run\n");
    scen_new(&s, "s1");
    hlink(MAIN, P(s.drop, "Main Copy (1).obb"));
    hlink(PATCH, P(s.drop, "p60.OBB"));
    {
        const char *apk = getenv("WARBAND_APK"); /* optional: your APK, linked next to the OBBs */
        if (apk && exists(apk))
            hlink(apk, P(s.drop, "Mount _ Blade Warband v1.071.apk"));
    }
    rc = run(&s, OBB_PLACE_DRYRUN, &r, "dry run");
    CHECK(rc == INST_OK && r.status[0] == OBB_ST_OK && r.status[1] == OBB_ST_OK, "S1 dry");
    CHECK(exists(P(s.drop, "Main Copy (1).obb")) && !exists(P(s.data, CANON(0))), "S1 dry run moved something");
    rc = run(&s, 0, &r, "run");
    CHECK(rc == INST_OK, "S1 rc");
    CHECK(!strcmp(r.path[0], P(s.data, CANON(0))) && !strcmp(r.path[1], P(s.data, CANON(1))), "S1 paths");
    CHECK(!strcmp(r.from[0], P(s.drop, "Main Copy (1).obb")) && !strcmp(r.from[1], P(s.drop, "p60.OBB")), "S1 from");
    CHECK(fsize(P(s.data, CANON(0))) == M.obb[0].size && fsize(P(s.data, CANON(1))) == M.obb[1].size, "S1 placed sizes");
    CHECK(!exists(P(s.drop, "Main Copy (1).obb")) && !exists(P(s.drop, "p60.OBB")), "S1 sources still there");
    remember(P(s.data, CANON(0)));
    remember(P(s.data, CANON(1)));
    CHECK(r.bytes_read == M.obb[0].reg_bytes + M.obb[1].reg_bytes, "S1 bytes %llu", (unsigned long long)r.bytes_read);
    char where[256];
    CHECK(!obb_locate(&s.ctx, &M, 0, where, sizeof(where)) && !strcmp(where, P(s.data, CANON(0))), "S1 obb_locate");
    rc = run(&s, 0, &r, "second run");
    CHECK(rc == INST_SKIPPED && !r.from[0][0] && !r.from[1][0], "S1 second run");

    printf("S2 developer device: OBBs in ux0:data/warband/, extracted main/ and patch/ trees, port files\n");
    scen_new(&s, "s2");
    hlink(MAIN, P(s.data, CANON(0)));
    hlink(PATCH, P(s.data, CANON(1)));
    mkdirs(P(s.data, "main/Sounds"));
    mkdirs(P(s.data, "patch"));
    mkdirs(P(s.data, "vsnd"));
    fake(P(s.data, "main/Sounds/x.ogg"), 1000, NULL, 0, 0, 0);
    fake(P(s.data, "meshcache.bin"), 152499742, NULL, 0, 0, 0);
    fake(P(s.data, "libMBExpMobile.so"), 4037868, NULL, 0, 0, 0);
    rc = run(&s, 0, &r, "run");
    CHECK(rc == INST_SKIPPED && !strcmp(r.path[0], P(s.data, CANON(0))) && !r.extra[0] && !r.extra[1], "S2");
    CHECK(exists(P(s.data, "main/Sounds/x.ogg")), "S2 main/ tree touched");
    if (full) {
        rc = run(&s, OBB_PLACE_FULL, &r, "full CRC32");
        CHECK(rc == INST_SKIPPED && r.bytes_read == M.obb[0].reg_bytes + M.obb[1].reg_bytes + M.obb[0].size + M.obb[1].size,
              "S2 full");
    }
    PS.cancel_after = 0;
    {
        memset(&PS, 0, sizeof(PS));
        PS.cancel_after = 2;
        obb_place_result rr;
        rc = inst_obb_check_place_ex(&s.ctx, on_prog, 0, NULL, &rr);
        CHECK(rc == INST_E_CANCEL, "S2 cancel rc %d", rc);
        printf("  [cancel after 2 progress calls] rc %d (%s)\n", rc, inst_strerror(rc));
    }

    printf("S3 OBBs left in ux0:android/obb/com.taleworlds.mbwarband/ and ux0:data/warband/obb/\n");
    scen_new(&s, "s3");
    hlink(MAIN, P(s.android, CANON(0)));
    hlink(PATCH, P(s.obbdir, CANON(1)));
    rc = run(&s, 0, &r, "run");
    CHECK(rc == INST_SKIPPED && !strcmp(r.path[0], P(s.android, CANON(0))) && !strcmp(r.path[1], P(s.obbdir, CANON(1))), "S3");

    printf("S4 only the zipped OBBs\n");
    scen_new(&s, "s4");
    hlink(ZIP, P(s.drop, "com.taleworlds.mbwarband.zip"));
    rc = run(&s, 0, &r, "run");
    CHECK(rc == INST_E_BADINPUT && r.zip[0] && r.status[0] == OBB_ST_NONE && strstr(s.err, "zip"), "S4");

    printf("S5 nothing at all\n");
    scen_new(&s, "s5");
    rc = run(&s, 0, &r, "run");
    CHECK(rc == INST_E_MISSING && r.status[0] == OBB_ST_NONE && r.status[1] == OBB_ST_NONE, "S5");

    printf("S6 incomplete main (FTP cut short) + good patch\n");
    scen_new(&s, "s6");
    fake(P(s.drop, CANON(0)), 300u << 20, MAIN, 4096, 0, 0);
    hlink(PATCH, P(s.drop, "patch.obb"));
    rc = run(&s, 0, &r, "run");
    CHECK(rc == INST_E_BADINPUT && r.status[0] == OBB_ST_WRONG_SIZE && r.status[1] == OBB_ST_OK &&
              !strcmp(r.path[1], P(s.data, CANON(1))), "S6");
    remember(P(s.data, CANON(1)));

    printf("S7 modified main (exact size, real boot sector and footer, FAT differs) in the canonical place,"
           " good main in install/\n");
    scen_new(&s, "s7");
    fake(P(s.data, CANON(0)), M.obb[0].size, MAIN, 512, 56, 0);
    hlink(MAIN, P(s.drop, "m.obb"));
    hlink(PATCH, P(s.data, CANON(1)));
    rc = run(&s, 0, &r, "run");
    CHECK(rc == INST_OK && r.status[0] == OBB_ST_OK && !strcmp(r.aside[0], P(s.data, "main.40.com.taleworlds.mbwarband.obb.bad")) &&
              fsize(r.aside[0]) == M.obb[0].size && !strcmp(r.from[0], P(s.drop, "m.obb")), "S7");
    remember(P(s.data, CANON(0)));
    remember(r.aside[0]);
    printf("S7b only the modified main\n");
    scen_new(&s, "s7b");
    fake(P(s.data, CANON(0)), M.obb[0].size, MAIN, 512, 56, 0);
    hlink(PATCH, P(s.data, CANON(1)));
    rc = run(&s, 0, &r, "run");
    CHECK(rc == INST_E_BADINPUT && r.status[0] == OBB_ST_MODIFIED && exists(P(s.data, CANON(0))) && !r.aside[0][0], "S7b");

    printf("S8 another game version (main.41 footer)\n");
    scen_new(&s, "s8");
    fake(P(s.drop, "main.41.com.taleworlds.mbwarband.obb"), 50u << 20, MAIN, 512, 56, 41);
    hlink(PATCH, P(s.drop, CANON(1)));
    rc = run(&s, 0, &r, "run");
    CHECK(rc == INST_E_VERSION && r.status[0] == OBB_ST_OTHER_VERSION && r.status[1] == OBB_ST_OK, "S8");
    remember(P(s.data, CANON(1)));

    printf("S9 patch OBB under the main name in the canonical place, main in install/\n");
    scen_new(&s, "s9");
    hlink(PATCH, P(s.data, CANON(0)));
    hlink(MAIN, P(s.drop, "x.obb"));
    rc = run(&s, 0, &r, "run");
    CHECK(rc == INST_OK && r.status[0] == OBB_ST_OK && r.status[1] == OBB_ST_OK && r.aside[0][0] &&
              !strcmp(r.from[1], r.aside[0]) && fsize(P(s.data, CANON(1))) == M.obb[1].size, "S9");
    remember(P(s.data, CANON(0)));
    remember(P(s.data, CANON(1)));

    printf("S10 duplicates: good OBBs in place plus copies in install/\n");
    scen_new(&s, "s10");
    hlink(MAIN, P(s.data, CANON(0)));
    hlink(PATCH, P(s.data, CANON(1)));
    hlink(MAIN, P(s.drop, "again.obb"));
    rc = run(&s, 0, &r, "run");
    CHECK(rc == INST_SKIPPED && r.extra[0] == 1 && !strcmp(r.extra_path[0], P(s.drop, "again.obb")) &&
              exists(P(s.drop, "again.obb")), "S10");

    index_check(P(s.data, CANON(0)), P(s.data, CANON(1)), full);

    /* clean up: only names made here (hard links with another link, and our fakes) */
    int un = 0;
    for (int i = nmade - 1; i >= 0; i--) {
        struct stat st;
        if (lstat(made[i], &st) || !S_ISREG(st.st_mode))
            continue;
        int ours_fake = st.st_nlink == 1 && (st.st_blocks * 512 < (blkcnt_t)st.st_size || st.st_size < (64 << 20) ||
                                             strstr(made[i], ".bad"));
        if (st.st_nlink > 1 || ours_fake)
            un += !unlink(made[i]);
        else
            printf("left %s (single link, not a fake)\n", made[i]);
    }
    printf("cleanup: %d names unlinked\n", un);
    printf("%s: %d checks, %d failed\n", fails ? "FAILED" : "ALL OK", checks, fails);
    return fails != 0;
}
