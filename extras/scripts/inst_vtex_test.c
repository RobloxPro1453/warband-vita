/* Host test driver of the installer step "vtex" (source/install/vtex.c, obbman.c, source/dxtscale.c).
 * Built and run by inst_vtex_test.sh; reads the real OBBs, writes only where it is told to.
 *
 *   table   META                         vtex.txt as parsed (same row format)
 *   plan    META MAIN PATCH              vtex_table_scan (BRF flags from the OBB): rows, OUT_CRC "--------"
 *   run     DATA META MAIN PATCH THREADS [force] [check] [scan] [cancel] [only NAME]
 *           scan: use vtex_table_scan's table (no output CRCs) instead of vtex.txt
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "inst.h"
#include "obbman.h"
#include "vtex.h"

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static int load_man(const char *meta, obbman *m) {
    char p[512], e[200] = "";
    snprintf(p, sizeof(p), "%s%s", meta, OBBMAN_FILE);
    int r = obbman_load(m, p, e, sizeof(e));
    if (r)
        fprintf(stderr, "obbman_load %s: %d %s\n", p, r, e);
    return r;
}

static void print_rows(const vtex_table *t) {
    for (uint32_t i = 0; i < t->n; i++) {
        const vtex_row *r = &t->r[i];
        char c[9] = "--------";
        if (r->has_crc)
            snprintf(c, sizeof(c), "%08x", r->out_crc);
        printf("tex %s %u %u %08x %u %s %s\n", r->mode == VTEX_DROP ? "drop" : "scale", r->param, r->src_size,
               r->src_crc, r->out_size, c, r->name);
    }
    printf("end %u %llu\n", t->n, (unsigned long long)t->out_bytes);
}

static int cancel_after;
static int calls;
static int prog(const inst_ctx *ctx, const char *step, uint64_t done, uint64_t total) {
    (void)ctx;
    (void)step;
    (void)done;
    (void)total;
    calls++;
    return cancel_after && calls >= cancel_after;
}

int main(int argc, char **argv) {
    if (argc >= 3 && !strcmp(argv[1], "table")) {
        char p[512], e[200] = "";
        vtex_table t;
        snprintf(p, sizeof(p), "%s%s", argv[2], VTEX_TABLE_FILE);
        int r = vtex_table_load(&t, p, e, sizeof(e));
        if (r) {
            printf("rc=%d %s\n", r, e);
            return 1;
        }
        print_rows(&t);
        vtex_table_free(&t);
        return 0;
    }
    if (argc >= 5 && !strcmp(argv[1], "plan")) {
        obbman m;
        if (load_man(argv[2], &m))
            return 2;
        obbsrc s;
        int r = obbsrc_open(&s, &m, argv[3], argv[4]);
        if (r) {
            printf("rc=%d obbsrc_open\n", r);
            return 1;
        }
        vtex_table t;
        uint32_t nb, bad;
        char e[200] = "";
        double t0 = now();
        r = vtex_table_scan(&t, &s, &nb, &bad, e, sizeof(e));
        double t1 = now();
        if (r) {
            printf("rc=%d %s\n", r, e);
            return 1;
        }
        print_rows(&t);
        fprintf(stderr, "scan: %u brf (%u unreadable), %u rows, %.2f s\n", nb, bad, t.n, t1 - t0);
        vtex_table_free(&t);
        obbsrc_close(&s);
        obbman_free(&m);
        return 0;
    }
    if (argc >= 7 && !strcmp(argv[1], "run")) {
        int force = 0, check = 0, scan = 0;
        const char *only = NULL;
        for (int i = 7; i < argc; i++) {
            if (!strcmp(argv[i], "force"))
                force = 1;
            else if (!strcmp(argv[i], "check"))
                check = 1;
            else if (!strcmp(argv[i], "scan"))
                scan = 1;
            else if (!strcmp(argv[i], "cancel"))
                cancel_after = 3;
            else if (!strcmp(argv[i], "only") && i + 1 < argc)
                only = argv[++i];
        }
        char err[300] = "";
        inst_ctx ctx = { 0 };
        ctx.data_dir = argv[2];
        ctx.meta_dir = argv[3];
        ctx.main_obb = argv[4];
        ctx.patch_obb = argv[5];
        ctx.force = force;
        ctx.err = err;
        ctx.err_len = sizeof(err);
        obbman m;
        vtex_table t;
        const vtex_table *tp = NULL;
        if (scan) {
            if (load_man(argv[3], &m))
                return 2;
            obbsrc s;
            if (obbsrc_open(&s, &m, argv[4], argv[5]))
                return 2;
            if (vtex_table_scan(&t, &s, NULL, NULL, err, sizeof(err))) {
                printf("scan failed: %s\n", err);
                return 2;
            }
            obbsrc_close(&s);
            tp = &t;
        }
        vtex_result res;
        double t0 = now();
        int r = inst_vtex_ex(&ctx, prog, scan ? &m : NULL, tp, atoi(argv[6]), check ? VTEX_CHECKONLY : 0, only, &res);
        double t1 = now();
        printf("rc=%d (%s) files=%u present=%u converted=%u todo=%u read=%llu written=%llu ms=%u wall=%.3f s "
               "cb=%d failed='%s' err='%s'\n",
               r, inst_strerror(r), res.files, res.present, res.converted, res.todo,
               (unsigned long long)res.bytes_read, (unsigned long long)res.bytes_written, res.ms, t1 - t0, calls,
               res.failed, err);
        if (scan) {
            vtex_table_free(&t);
            obbman_free(&m);
        }
        return 0;
    }
    fprintf(stderr, "usage: see the head of inst_vtex_test.c\n");
    return 2;
}
