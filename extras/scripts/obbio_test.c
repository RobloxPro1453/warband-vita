/* Host test of source/obbio.c against the real OBB files and an extracted tree.
 *
 * build: gcc -O2 -D_GNU_SOURCE -DOBBIO_HOST_TEST -Isource source/obbio.c extras/scripts/obbio_test.c \
 *            -lcrypto -lpthread -o obbio_test
 * usage: obbio_test MAIN.obb PATCH.obb EXTRACT_ROOT SCRATCH_DIR
 *   EXTRACT_ROOT: a folder with main/ and patch/ extracted (stands for ux0:data/warband/)
 *   SCRATCH_DIR:  empty folder for the precedence tests (a small fake card tree is made there)
 * Reads every file of both OBBs through the vio layer (stdio and fd paths, engine-like spellings,
 * 4 threads at the end) and compares md5 with the extracted copy.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>
#include <openssl/md5.h>
#include "obbio.h"

#define DP "ux0:data/warband/"
static const char *MAIN, *PATCH, *ROOT, *SCR;
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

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

/* every file of both OBBs, from a recursive listing through obb_list */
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

static int md5_host(const char *rel, unsigned char out[16], long *size) {
    char p[1024];
    snprintf(p, sizeof(p), "%s/%s", ROOT, rel);
    FILE *f = fopen(p, "rb");
    if (!f)
        return 0;
    MD5_CTX c;
    MD5_Init(&c);
    static __thread char b[1 << 16];
    size_t n;
    long t = 0;
    while ((n = fread(b, 1, sizeof(b), f)) > 0) {
        MD5_Update(&c, b, n);
        t += n;
    }
    fclose(f);
    MD5_Final(out, &c);
    *size = t;
    return 1;
}

static void spell(char *vp, size_t n, const char *rel, int var) {
    snprintf(vp, n, "%s" DP "%s", var == 3 ? "/" : "", rel);
    size_t o = strlen(DP) + (var == 3);
    if (var == 1)
        for (char *c = vp + o; *c; c++)
            *c = (*c >= 'a' && *c <= 'z') ? *c - 32 : *c;
    if (var == 2)
        for (char *c = vp + o; *c; c++)
            if (*c == '/')
                *c = '\\';
    if (var == 4) { /* "//" and "./" */
        char t[600];
        snprintf(t, sizeof(t), "ux0:data/warband//./%s", rel);
        snprintf(vp, n, "%s", t);
    }
}

/* read one file through the layer: stdio (random fread sizes, fseek/ftell), fd (read/lseek/fstat),
 * or the engine's filebuf way (fopen, fileno, read on the fd) */
static int read_vio(const char *vp, int how, unsigned seed, unsigned char out[16], long *got, uint32_t size, int want_vfd) {
    MD5_CTX c;
    MD5_Init(&c);
    static __thread char *buf;
    if (!buf)
        buf = malloc(1 << 20);
    *got = 0;
    if (how == 0) {
        FILE *f = vio_fopen(vp, "rb");
        if (!f)
            return 0;
        if (want_vfd >= 0 && (vio_is_vfd(fileno(f)) != want_vfd))
            return fclose(f), -2;
        char h[128];
        fread(h, 1, sizeof(h), f);
        if (fseek(f, 0, SEEK_END) || ftell(f) != (long)size)
            return fclose(f), -1;
        fseek(f, 0, SEEK_SET);
        if (seed % 8 == 0)
            setvbuf(f, NULL, _IONBF, 0);
        else if (seed % 8 == 1)
            setvbuf(f, NULL, _IOFBF, 64 * 1024);
        size_t r;
        while ((r = fread(buf, 1, 1 + rand_r(&seed) % (256 << 10), f)) > 0) {
            MD5_Update(&c, buf, r);
            *got += r;
        }
        fclose(f);
    } else if (how == 1) {
        int fd = vio_open(vp, O_RDONLY, 0);
        if (fd < 0)
            return 0;
        if (want_vfd >= 0 && vio_is_vfd(fd) != want_vfd)
            return vio_close(fd), -2;
        struct stat st;
        if (vio_fstat(fd, &st) || st.st_size != (off_t)size || vio_lseek(fd, 0, SEEK_END) != (off_t)size ||
            vio_lseek(fd, 0, SEEK_SET) != 0)
            return vio_close(fd), -1;
        ssize_t r;
        while ((r = vio_read(fd, buf, 4096 + rand_r(&seed) % (512 << 10))) > 0) {
            MD5_Update(&c, buf, r);
            *got += r;
        }
        vio_close(fd);
    } else {
        FILE *f = vio_fopen(vp, "rb");
        if (!f)
            return 0;
        int fd = fileno(f);
        if (want_vfd >= 0 && vio_is_vfd(fd) != want_vfd)
            return fclose(f), -2;
        uint32_t h[8];
        if (fread(h, 4, 8, f) != 8 && size >= 32) /* fopen_warband's header read, then rewind */
            return fclose(f), -1;
        fseek(f, 0, SEEK_SET);
        ssize_t r;
        while ((r = vio_read(fd, buf, 8192 + rand_r(&seed) % (128 << 10))) > 0) {
            MD5_Update(&c, buf, r);
            *got += r;
        }
        fclose(f);
    }
    MD5_Final(out, &c);
    return 1;
}

typedef struct { int t, n, bad; } thr_t;
static void *thr(void *a) {
    thr_t *x = a;
    unsigned seed = 1234 + x->t;
    for (int k = 0; k < x->n; k++) {
        int i = rand_r(&seed) % all.n;
        char vp[600];
        spell(vp, sizeof(vp), all.names[i], k % 5);
        unsigned char a1[16], a2[16];
        long got, hs;
        int r = read_vio(vp, k % 3, seed, a1, &got, all.sizes[i], 1);
        if (r != 1 || !md5_host(all.names[i], a2, &hs) || got != hs || memcmp(a1, a2, 16))
            x->bad++;
    }
    return NULL;
}

static void put(const char *rel, const char *data, size_t n) {
    char p[1024];
    snprintf(p, sizeof(p), "%s/%s", SCR, rel);
    for (char *c = p + strlen(SCR) + 1; *c; c++)
        if (*c == '/') {
            *c = 0;
            mkdir(p, 0777);
            *c = '/';
        }
    FILE *f = fopen(p, "wb");
    fwrite(data, 1, n, f);
    fclose(f);
}

int main(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr, "usage: %s MAIN.obb PATCH.obb EXTRACT_ROOT SCRATCH_DIR\n", argv[0]);
        return 2;
    }
    MAIN = argv[1];
    PATCH = argv[2];
    ROOT = argv[3];
    SCR = argv[4];
    char root_slash[600];
    snprintf(root_slash, sizeof(root_slash), "%s/", ROOT);

    /* 1. obbfirst over the extracted tree: index, listings, every file */
    obb_host_setup(MAIN, PATCH, root_slash, 0, 1, 0);
    double t0 = now();
    obb_prepare();
    obb_build();
    printf("index build %.1f ms\n", (now() - t0) * 1000);
    CHECK(obb_active(), "not active");
    walk("main");
    walk("patch");
    printf("files listed: %d\n", all.n);
    CHECK(all.n == 1483 + 1455, "file count %d", all.n);
    list_t l = { 0 };
    int nt = obb_list("main/Textures", list_cb, &l);
    CHECK(nt == 699, "main/Textures files %d", nt);
    list_t s = { 0 };
    int ns = obb_list("main/Sounds", list_cb, &s);
    int nsd = s.n - ns;
    printf("main/Sounds: %d files, %d sub folders\n", ns, nsd);
    CHECK(ns == 393, "main/Sounds files %d", ns);
    CHECK(obb_list("main/nope", list_cb, &s) == -1, "missing folder listed");
    CHECK(obb_list("vtex", list_cb, &s) == -1, "vtex listed");
    CHECK(obb_list_first("main/Textures") == 1, "obbfirst not first");

    struct stat st;
    CHECK(!vio_stat(DP "main/Textures", &st) && S_ISDIR(st.st_mode), "dir stat");
    CHECK(!vio_stat(DP "main/Textures/", &st) && S_ISDIR(st.st_mode), "dir stat slash");
    CHECK(!vio_stat(DP "patch", &st) && S_ISDIR(st.st_mode), "top dir stat");
    CHECK(!vio_stat("/ux0:data/warband//main/./Textures/../Textures/LOADSCREEN.DDS", &st) && S_ISREG(st.st_mode) &&
              st.st_size > 0, "odd spelling");
    CHECK(!vio_stat("ux0:/data/warband/main/Textures/loadscreen.dds", &st) && S_ISREG(st.st_mode), "ux0:/ spelling");
    errno = 0;
    CHECK(vio_stat(DP "patch/Modules/Native/Data/item_modifiers.txt", &st) && errno == ENOENT, "miss is ENOENT");
    CHECK(!vio_fopen(DP "main/Textures", "rb") && errno == EISDIR, "fopen dir");

    int bad = 0, files = 0, lookfail = 0;
    long long bytes = 0;
    t0 = now();
    for (int i = 0; i < all.n; i++) {
        char vp[600];
        spell(vp, sizeof(vp), all.names[i], i % 5);
        unsigned char a[16], b[16];
        long got, hs;
        int r = read_vio(vp, i % 3, (unsigned)i, a, &got, all.sizes[i], 1);
        if (r == 0) {
            lookfail++;
            printf("lookup failed: %s\n", vp);
            continue;
        }
        if (r != 1 || !md5_host(all.names[i], b, &hs) || got != hs || memcmp(a, b, 16)) {
            bad++;
            if (bad < 5)
                printf("mismatch %s (r %d got %ld host %ld)\n", all.names[i], r, got, hs);
        }
        files++;
        bytes += all.sizes[i];
    }
    printf("read back: %d files %lld bytes, %d mismatches, %d lookup failures, %.1f s\n", files, bytes, bad,
           lookfail, now() - t0);
    CHECK(!bad && !lookfail, "read back");

    pthread_t th[4];
    thr_t tx[4];
    for (int i = 0; i < 4; i++) {
        tx[i] = (thr_t){ i, 150, 0 };
        pthread_create(&th[i], NULL, thr, &tx[i]);
    }
    int tbad = 0;
    for (int i = 0; i < 4; i++) {
        pthread_join(th[i], NULL);
        tbad += tx[i].bad;
    }
    printf("threads: 4 x 150 files, %d bad\n", tbad);
    CHECK(!tbad, "threads");
    /* writes never go to the OBB: a "w" open of an OBB path goes to the card (scratch root below) */
    obb_boot_line();

    /* 2. precedence with a small fake card tree: main/Textures/loadscreen.dds changed, no patch/ */
    char scr_slash[600];
    snprintf(scr_slash, sizeof(scr_slash), "%s/", SCR);
    put("main/Textures/loadscreen.dds", "CARDCOPY", 8);
    const char *lp = DP "main/Textures/loadscreen.dds", *other = DP "main/Textures/warrider_logo.dds",
               *pp = DP "patch/Data/flora_kinds.txt";
    for (int m = 0; m < 3; m++) { /* 0 default, 1 obbfirst, 2 noobb */
        obb_host_setup(MAIN, PATCH, scr_slash, m == 2, m == 1, 0);
        obb_prepare();
        /* review fix: while the index is being built (prepared, not built), paths outside main/ and
         * patch/ never wait, and without obbfirst a card file is served at once */
        double tq = now();
        CHECK(vio_stat(DP "vtex/none.dds", &st) != 0 && !vio_fopen(DP "Savegames/none.sav", "rb"),
              "mode %d non-OBB path before the index", m);
        if (m != 1) {
            FILE *e = vio_fopen(lp, "rb");
            char eb[8] = { 0 };
            CHECK(e && fread(eb, 1, 8, e) == 8 && !memcmp(eb, "CARDCOPY", 8) && !vio_is_vfd(fileno(e)),
                  "mode %d card file before the index", m);
            if (e)
                fclose(e);
            CHECK(!vio_stat(DP "main/Textures", &st) && S_ISDIR(st.st_mode), "mode %d card dir before the index", m);
        }
        CHECK(now() - tq < 0.5, "mode %d waited %.0f ms before the index", m, (now() - tq) * 1000);
        obb_build();
        FILE *f = vio_fopen(lp, "rb");
        char b[16] = { 0 };
        size_t n = f ? fread(b, 1, 8, f) : 0;
        int card = n == 8 && !memcmp(b, "CARDCOPY", 8);
        int vfd = f && vio_is_vfd(fileno(f));
        if (f)
            fclose(f);
        printf("mode %d: loadscreen from %s (vfd %d)\n", m, card ? "card" : "obb", vfd);
        CHECK(m == 1 ? !card && vfd : card && !vfd, "mode %d precedence (card copy)", m);
        f = vio_fopen(other, "rb");
        CHECK(m == 2 ? !f : f && vio_is_vfd(fileno(f)), "mode %d file missing on the card", m);
        if (f)
            fclose(f);
        int fd = vio_open(pp, O_RDONLY, 0);
        CHECK(m == 2 ? fd < 0 : vio_is_vfd(fd), "mode %d patch (no patch/ on the card)", m);
        if (fd >= 0)
            vio_close(fd);
        CHECK(m == 2 ? vio_stat(DP "main/Sounds", &st) != 0 : !vio_stat(DP "main/Sounds", &st) && S_ISDIR(st.st_mode),
              "mode %d dir only in the OBB", m);
        uint32_t sz = 0;
        CHECK(!vio_size(lp, &sz) && (m == 1 ? sz > 8 : sz == 8), "mode %d size %u", m, sz);
        unsigned char h4[4];
        CHECK(vio_pread_path(other, h4, 4, 0) == (m == 2 ? -1 : 4) && (m == 2 || !memcmp(h4, "DDS ", 4)),
              "mode %d pread_path", m);
        CHECK(obb_list_first("main/Textures") == (m == 1), "mode %d list first", m);
        /* a write to an OBB path lands on the card */
        FILE *w = vio_fopen(DP "main/Textures/written.txt", "wb");
        CHECK(w && !vio_is_vfd(fileno(w)), "mode %d write", m);
        if (w)
            fclose(w);
        obb_boot_line();
    }

    /* 3. layout check against the whole FAT */
    obb_host_setup(MAIN, PATCH, root_slash, 0, 1, 1);
    t0 = now();
    obb_prepare();
    obb_build();
    printf("index build with the layout check %.1f ms\n", (now() - t0) * 1000);
    list_t a2 = { 0 };
    CHECK(obb_list("main/Textures", list_cb, &a2) == 699, "checked listing");

    printf("%s (%d failures)\n", fails ? "FAILED" : "ALL OK", fails);
    return fails != 0;
}
