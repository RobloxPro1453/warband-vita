/* Host test driver of the installer step "texpack" (source/install/texpack.c, obbman.c).
 * Built and run by inst_texpack_test.sh; reads the real OBBs, writes only where it is told to.
 *
 *   run DATA META MAIN PATCH [force] [cancel]
 *       DATA, META with trailing '/'. Prints one line: rc=N (text) and the counters.
 *   quick DATA META                          inst_texpack_quick: prints quick=N
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "inst.h"
#include "texpack.h"

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static int cancel_at_10mb;
static unsigned ncb;

static int prog(const inst_ctx *ctx, const char *step, uint64_t done, uint64_t total) {
    (void)ctx;
    (void)step;
    (void)total;
    ncb++;
    return cancel_at_10mb && done >= (10u << 20);
}

int main(int argc, char **argv) {
    if (argc == 4 && !strcmp(argv[1], "quick")) {
        inst_ctx q = { 0 };
        q.data_dir = argv[2];
        q.meta_dir = argv[3];
        printf("quick=%d\n", inst_texpack_quick(&q));
        return 0;
    }
    if (argc < 6 || strcmp(argv[1], "run")) {
        fprintf(stderr, "usage: %s run DATA/ META/ MAIN PATCH [force] [cancel]\n", argv[0]);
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
            cancel_at_10mb = 1;
    }
    inst_texpack_info in;
    double t0 = now();
    int rc = inst_texpack_ex(&ctx, prog, &in);
    double t = now() - t0;
    printf("rc=%d (%s) err='%s' entries=%u vtex=%u rules tail %u small %u nomip %u ui %u odd %u | meta %u matched %u "
           "extra %u expect_known %d crc %08x expect %08x total %u read %llu B callbacks %u | %.3f s\n",
           rc, inst_strerror(rc), err, in.entries, in.from_vtex, in.rules[TEXPACK_R_TAIL], in.rules[TEXPACK_R_SMALL],
           in.rules[TEXPACK_R_NOMIP], in.rules[TEXPACK_R_UI], in.rules[TEXPACK_R_ODD], in.meta_rows, in.matched,
           in.extra, in.expect_known, in.crc, in.expect_crc, in.total, (unsigned long long)in.read_bytes, ncb, t);
    return rc < 0;
}
