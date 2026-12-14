/* Host test driver of the installer step "glslpack" (source/install/glslpack.c, obbman.c).
 * Built and run by inst_glslpack_test.sh; reads the real OBBs, writes only where it is told to.
 *
 *   run DATA META MAIN PATCH [force] [cancel]
 *       DATA, META with trailing '/'. Prints one line: rc=N (text) and the counters.
 *   quick DATA                               inst_glslpack_quick: prints quick=N
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "inst.h"
#include "glslpack.h"

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static int cancel_at_1mb;
static unsigned ncb;
static uint64_t last_done, last_total;
static int monotone = 1;

static int prog(const inst_ctx *ctx, const char *step, uint64_t done, uint64_t total) {
    (void)ctx;
    if (strcmp(step, GLSLPACK_STEP) || done < last_done || done > total || (last_total && total != last_total))
        monotone = 0;
    last_done = done;
    last_total = total;
    ncb++;
    return cancel_at_1mb && done >= (1u << 20);
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "quick")) {
        inst_ctx q = { 0 };
        q.data_dir = argv[2];
        printf("quick=%d\n", inst_glslpack_quick(&q));
        return 0;
    }
    if (argc < 6 || strcmp(argv[1], "run")) {
        fprintf(stderr, "usage: %s run DATA/ META/ MAIN PATCH [force] [cancel]\n       %s quick DATA/\n", argv[0], argv[0]);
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
            cancel_at_1mb = 1;
    }
    inst_glslpack_info in;
    double t0 = now();
    int rc = inst_glslpack_ex(&ctx, prog, &in);
    double t = now() - t0;
    printf("rc=%d (%s) err='%s' files=%u reads=%u read=%llu B text=%u B cut=%u total=%u crc=%08x | callbacks %u "
           "last %llu/%llu monotone %d | %.4f s\n",
           rc, inst_strerror(rc), err, in.files, in.reads, (unsigned long long)in.read_bytes, in.text_bytes, in.cut,
           in.total, in.crc, ncb, (unsigned long long)last_done, (unsigned long long)last_total, monotone, t);
    return rc < 0;
}
