/* Host test driver of the installer step "sndpack" (source/install/sndpack.c, obbman.c).
 * Built and run by inst_sndpack_test.sh; reads the real OBBs, writes only where it is told to.
 *
 *   run DATA META MAIN PATCH [force] [cancel]
 *       DATA, META with trailing '/'. Prints one line: rc=N (text) and the counters.
 *   quick DATA META                          inst_sndpack_quick: prints quick=N
 *   extract META MAIN PATCH OUT              main/Sounds/<name> (top level) and sounds.txt from the
 *                                            OBB (CRC-checked) into OUT/Sounds/ and OUT/sounds.txt,
 *                                            for the make_sndpack.py reference runs
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <sys/stat.h>

#include "inst.h"
#include "obbman.h"
#include "sndpack.h"

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static int cancel_at;
static unsigned ncb;

static int prog(const inst_ctx *ctx, const char *step, uint64_t done, uint64_t total) {
    (void)ctx;
    (void)step;
    (void)total;
    ncb++;
    return cancel_at && done >= (2u << 20);
}

static int save(const char *path, const void *b, uint32_t n) {
    FILE *f = fopen(path, "wb");
    if (!f)
        return -1;
    int ok = fwrite(b, 1, n, f) == n;
    return (fclose(f) || !ok) ? -1 : 0;
}

static int extract(const char *meta, const char *mainp, const char *patchp, const char *out) {
    char path[512], err[256] = "";
    obbman om;
    snprintf(path, sizeof(path), "%sobbman.txt", meta);
    int r = obbman_load(&om, path, err, sizeof(err));
    if (r) {
        fprintf(stderr, "obbman: %d %s\n", r, err);
        return 1;
    }
    obbsrc s;
    if ((r = obbsrc_open(&s, &om, mainp, patchp))) {
        fprintf(stderr, "obbsrc_open %d\n", r);
        return 1;
    }
    snprintf(path, sizeof(path), "%sSounds", out);
    mkdir(out, 0777);
    mkdir(path, 0777);
    unsigned n = 0;
    const obbman_obb *o = &om.obb[OBB_MAIN];
    for (uint32_t i = 0; i < o->nf; i++) {
        const char *nm = o->f[i].name;
        if (strncasecmp(nm, "main/Sounds/", 12) || strchr(nm + 12, '/') || !nm[12])
            continue;
        void *b;
        if ((r = obbsrc_load(&s, &o->f[i], &b))) {
            fprintf(stderr, "%s: %d\n", nm, r);
            return 1;
        }
        snprintf(path, sizeof(path), "%sSounds/%s", out, nm + 12);
        if (save(path, b, o->f[i].size))
            return 1;
        free(b);
        n++;
    }
    const obbman_file *f = obbman_find(&om, SNDPACK_SOUNDS_TXT);
    void *b;
    if (!f || obbsrc_load(&s, f, &b))
        return 1;
    snprintf(path, sizeof(path), "%ssounds.txt", out);
    if (save(path, b, f->size))
        return 1;
    free(b);
    printf("extracted %u main/Sounds files + sounds.txt\n", n);
    obbsrc_close(&s);
    obbman_free(&om);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 4 && !strcmp(argv[1], "quick")) {
        inst_ctx q = { 0 };
        q.data_dir = argv[2];
        q.meta_dir = argv[3];
        printf("quick=%d\n", inst_sndpack_quick(&q));
        return 0;
    }
    if (argc == 6 && !strcmp(argv[1], "extract"))
        return extract(argv[2], argv[3], argv[4], argv[5]);
    if (argc < 6 || strcmp(argv[1], "run")) {
        fprintf(stderr, "usage: %s run DATA/ META/ MAIN PATCH [force] [cancel] | quick DATA/ META/ | "
                        "extract META/ MAIN PATCH OUT/\n", argv[0]);
        return 2;
    }
    char err[256] = "";
    inst_ctx ctx = { 0 };
    ctx.data_dir = argv[2];
    ctx.meta_dir = argv[3];
    ctx.main_obb = argv[4];
    ctx.patch_obb = argv[5];
    ctx.err = err;
    ctx.err_len = sizeof(err);
    for (int i = 6; i < argc; i++) {
        if (!strcmp(argv[i], "force"))
            ctx.force = 1;
        else if (!strcmp(argv[i], "cancel"))
            cancel_at = 1;
    }
    inst_sndpack_info in;
    double t0 = now();
    int rc = inst_sndpack_ex(&ctx, prog, &in);
    double t = now() - t0;
    printf("rc=%d (%s) err='%s' entries=%u vsnd=%u obb=%u txt=%u/%u not_packed=%u empty=%u tmp=%u | meta %u "
           "matched %u crc_matched %u expect_known %d crc %08x expect %08x total %u read %llu B written %llu B "
           "callbacks %u | %.4f s\n",
           rc, inst_strerror(rc), err, in.entries, in.from_vsnd, in.from_obb, in.txt_order, in.txt_samples,
           in.not_packed, in.empty, in.tmp_skipped, in.meta_rows, in.matched, in.crc_matched, in.expect_known,
           in.crc, in.expect_crc, in.total, (unsigned long long)in.read_bytes, (unsigned long long)in.written,
           ncb, t);
    return rc < 0;
}
