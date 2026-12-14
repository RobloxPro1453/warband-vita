/* Host test driver of the installer step "hgpack" (source/install/hgpack.c, obbman.c, dxtscale.c).
 * Built and run by inst_hgpack_test.sh; reads the real OBBs, writes only where it is told to.
 *
 *   run DATA META MAIN PATCH [force] [cancel]
 *       DATA, META with trailing '/'. Prints one line: rc=N (text) and the counters.
 *   quick DATA META                          inst_hgpack_quick: prints quick=N
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "inst.h"
#include "hgpack.h"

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
    return cancel_at && done >= (512u << 10);
}

int main(int argc, char **argv) {
    if (argc == 4 && !strcmp(argv[1], "quick")) {
        inst_ctx q = { 0 };
        q.data_dir = argv[2];
        q.meta_dir = argv[3];
        printf("quick=%d\n", inst_hgpack_quick(&q));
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
            cancel_at = 1;
    }
    inst_hgpack_info in;
    double t0 = now();
    int rc = inst_hgpack_ex(&ctx, prog, &in);
    double t = now() - t0;
    printf("rc=%d (%s) err='%s' entries=%u vtex=%u whole=%u scaled=%u missing=%u | meta %u matched %u checked %u "
           "expect_known %d crc %08x expect %08x total %u read %llu B callbacks %u | %.4f s\n",
           rc, inst_strerror(rc), err, in.entries, in.from_vtex, in.whole, in.scaled, in.missing, in.meta_rows,
           in.matched, in.crc_checked, in.expect_known, in.crc, in.expect_crc, in.total,
           (unsigned long long)in.read_bytes, ncb, t);
    return rc < 0;
}
