/* Host test driver of source/install/so_libs.c + apkzip.c (installer step "so_libs").
 *
 * build (from the repo root):
 *   gcc -O2 -Wall -Wextra -Isource/install -Ilib source/install/so_libs.c source/install/apkzip.c \
 *       lib/sha1/sha1.c extras/scripts/inst_so_libs_test.c -lz -o inst_so_libs_test
 * usage:
 *   inst_so_libs_test probe APK            content check only, prints the result code
 *   inst_so_libs_test run APK OUT_DIR [force]
 *                                          runs the step into OUT_DIR/ (stands for ux0:data/warband/)
 *   inst_so_libs_test done OUT_DIR         inst_so_libs_done()
 *   inst_so_libs_test cancel APK OUT_DIR   cancels from the progress callback after the first call
 * Output: one "rc=<n> (<text>) err='<reason>' ms=<t> cb=<calls> last=<done>/<total>" line;
 * exit status 0 when rc is INST_OK or INST_SKIPPED. extras/scripts/inst_so_libs_test.sh runs the
 * whole suite (both APKs, re-run, damaged inputs, md5 against the reference .so). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "inst.h"
#include "so_libs.h"

static int calls, cancel_after = -1;
static uint64_t last_done, last_total;

static int prog(const inst_ctx *ctx, const char *step, uint64_t done, uint64_t total) {
    (void)ctx;
    (void)step;
    if (total && done > total)
        fprintf(stderr, "progress overflow %llu/%llu\n", (unsigned long long)done, (unsigned long long)total);
    calls++;
    last_done = done;
    last_total = total;
    return cancel_after >= 0 && calls > cancel_after;
}

static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s probe APK | run APK OUT_DIR [force] | done OUT_DIR | cancel APK OUT_DIR\n", argv[0]);
        return 2;
    }
    char err[512] = "";
    char dir[512];
    int rc;
    double t0 = now_ms();
    if (!strcmp(argv[1], "probe")) {
        rc = inst_so_libs_probe(argv[2], err, sizeof(err));
    } else if (!strcmp(argv[1], "done")) {
        snprintf(dir, sizeof(dir), "%s/", argv[2]);
        rc = inst_so_libs_done(dir) ? INST_OK : INST_E_MISSING;
    } else if ((!strcmp(argv[1], "run") || !strcmp(argv[1], "cancel")) && argc >= 4) {
        snprintf(dir, sizeof(dir), "%s/", argv[3]);
        inst_ctx ctx = { 0 };
        ctx.data_dir = dir;
        ctx.apk_path = argv[2];
        ctx.force = argc >= 5 && !strcmp(argv[4], "force");
        ctx.err = err;
        ctx.err_len = sizeof(err);
        if (!strcmp(argv[1], "cancel"))
            cancel_after = 1;
        rc = inst_so_libs(&ctx, prog);
    } else {
        fprintf(stderr, "bad arguments\n");
        return 2;
    }
    double ms = now_ms() - t0;
    printf("rc=%d (%s) err='%s' ms=%.1f cb=%d last=%llu/%llu\n", rc, inst_strerror(rc), err, ms, calls,
           (unsigned long long)last_done, (unsigned long long)last_total);
    return rc == INST_OK || rc == INST_SKIPPED ? 0 : 1;
}
