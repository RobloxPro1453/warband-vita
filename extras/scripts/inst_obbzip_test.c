/* Host test driver of source/install/obbzip.c (+ apkzip.c, obbman.c, obb_check_place.c): the OBB
 * files from a zip, the way installer.c runs it (check/place, find, extract, check/place again).
 *
 * build (from the repo root):
 *   gcc -O2 -Wall -Wextra -Isource/install source/install/obbzip.c source/install/apkzip.c \
 *       source/install/obbman.c source/install/obb_check_place.c extras/scripts/inst_obbzip_test.c \
 *       -pthread -lz -o inst_obbzip_test
 * usage:
 *   inst_obbzip_test find META_DIR DATA_DIR
 *   inst_obbzip_test install META_DIR DATA_DIR [CANCEL_AFTER]
 *     DATA_DIR stands for ux0:data/warband/ (zips in DATA_DIR/install/ or DATA_DIR/).
 *     CANCEL_AFTER: the progress callback cancels after that many calls.
 *     OBBZIP_LEGACY=1 in the environment: ctx.legacy_io (nofastinst, the one-thread way).
 * Output: one line "rc=<n> place1=<rc> want=<mask> find=<main>,<patch> unzip=<rc> done=<mask>
 * place2=<rc> st=<main>,<patch> ms=<t> write_ms=<t> pipe=<0|1> writes=<n> cb=<calls> last=<done>/<total>
 * err='...'";
 * extras/scripts/inst_obbzip_test.sh runs the suite. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "inst.h"
#include "obbman.h"
#include "obb_check_place.h"
#include "obbzip.h"

static int calls, cancel_after = -1;
static uint64_t last_done, last_total;

static int prog(const inst_ctx *ctx, const char *step, uint64_t done, uint64_t total) {
    (void)ctx;
    (void)step;
    if (total && done > total)
        fprintf(stderr, "progress overflow %llu/%llu\n", (unsigned long long)done, (unsigned long long)total);
    if (done < last_done)
        fprintf(stderr, "progress went back %llu -> %llu\n", (unsigned long long)last_done, (unsigned long long)done);
    calls++;
    last_done = done;
    last_total = total;
    return cancel_after >= 0 && calls > cancel_after;
}

static const char *zst(obbzip_status s) {
    static const char *const n[] = { "none", "ok", "damaged", "method", "encrypted", "other" };
    return (unsigned)s < 6 ? n[s] : "?";
}

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: %s find|install META_DIR DATA_DIR [CANCEL_AFTER]\n", argv[0]);
        return 2;
    }
    char meta[512], data[512], err[512] = "", p[600];
    snprintf(meta, sizeof(meta), "%s/", argv[2]);
    snprintf(data, sizeof(data), "%s/", argv[3]);
    if (argc > 4)
        cancel_after = atoi(argv[4]);
    obbman m;
    snprintf(p, sizeof(p), "%s%s", meta, OBBMAN_FILE);
    int rc = obbman_load(&m, p, err, sizeof(err));
    if (rc) {
        printf("rc=%d manifest err='%s'\n", rc, err);
        return 1;
    }
    inst_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.data_dir = data;
    ctx.meta_dir = meta;
    ctx.err = err;
    ctx.err_len = sizeof(err);
    const char *lg = getenv("OBBZIP_LEGACY");
    ctx.legacy_io = lg && lg[0] == '1';
    obbzip_find_result f;
    if (!strcmp(argv[1], "find")) {
        obbzip_find(&ctx, &m, &f);
        printf("rc=0 zips=%u main=%s:%s patch=%s:%s\n", (unsigned)f.nzip, zst(f.status[0]), f.zip[0],
               zst(f.status[1]), f.zip[1]);
        for (int w = 0; w < 2; w++)
            if (f.status[w] == OBBZIP_OK)
                fprintf(stderr, "  %s: method %u csize %u usize %u crc %08x\n", m.obb[w].canon, f.e[w].method,
                        (unsigned)f.e[w].csize, (unsigned)f.e[w].usize, (unsigned)f.e[w].crc);
        obbman_free(&m);
        return 0;
    }
    /* installer.c: check/place, then the zip for the slots that are not OK, then check/place again */
    obb_place_result r1, r2;
    int p1 = inst_obb_check_place_ex(&ctx, NULL, 0, &m, &r1);
    unsigned want = 0;
    for (int w = 0; w < 2; w++)
        if (r1.status[w] != OBB_ST_OK)
            want |= 1u << w;
    obbzip_find(&ctx, &m, &f);
    int uz = 1, p2 = 99;
    obbzip_result ur;
    memset(&ur, 0, sizeof(ur));
    memset(&r2, 0, sizeof(r2));
    rc = p1 < 0 ? p1 : INST_OK;
    if (want) {
        unsigned cover = 0;
        for (int w = 0; w < 2; w++)
            if ((want & (1u << w)) && f.status[w] == OBBZIP_OK)
                cover |= 1u << w;
        if (cover == want) {
            err[0] = 0;
            uz = inst_obbzip_extract(&ctx, prog, &m, &f, want, &ur);
            rc = uz;
            if (uz == INST_OK) {
                char e2[512] = "";
                ctx.err = e2;
                p2 = inst_obb_check_place_ex(&ctx, NULL, 0, &m, &r2);
                ctx.err = err;
                rc = p2 < 0 ? p2 : INST_OK;
                if (e2[0])
                    snprintf(err, sizeof(err), "%s", e2);
            }
        } else
            rc = INST_E_MISSING;
    }
    printf("rc=%d place1=%d want=%u find=%s,%s unzip=%d done=%u place2=%d st=%d,%d ms=%u write_ms=%u pipe=%d "
           "writes=%u cb=%d last=%llu/%llu err='%s'\n",
           rc, p1, want, zst(f.status[0]), zst(f.status[1]), uz, ur.done, p2, r2.status[0], r2.status[1],
           (unsigned)ur.ms, (unsigned)ur.ms_write, ur.pipelined, (unsigned)ur.nwrite, calls,
           (unsigned long long)last_done, (unsigned long long)last_total, err);
    if (ur.ubytes && ur.ms)
        fprintf(stderr, "  %llu MB read, %llu MB written in %u ms (%.1f MB/s out, write %u ms); read %u ms, "
                "inflate+crc %u ms, writer waited %u ms, inflate waited %u ms, overlap %d ms\n",
                (unsigned long long)(ur.cbytes >> 20), (unsigned long long)(ur.ubytes >> 20), (unsigned)ur.ms,
                (double)ur.ubytes / 1048576.0 / (ur.ms / 1000.0), (unsigned)ur.ms_write, (unsigned)ur.ms_read,
                (unsigned)ur.ms_inflate, (unsigned)ur.ms_idle, (unsigned)ur.ms_wait,
                (int)(ur.ms_read + ur.ms_inflate + ur.ms_write) - (int)ur.ms);
    for (int w = 0; w < 2; w++)
        if (ur.aside[w][0])
            fprintf(stderr, "  aside: %s\n", ur.aside[w]);
    obbman_free(&m);
    return rc < 0;
}
