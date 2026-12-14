/* Host test driver of source/install/static_vpk_files.c (installer step "static_vpk_files").
 *
 * build (from the repo root):
 *   gcc -O2 -Wall -Wextra -Isource/install source/install/static_vpk_files.c source/install/obbman.c \
 *       extras/scripts/inst_static_vpk_files_test.c -lz -o inst_static_vpk_files_test
 * usage (DATA stands for ux0:data/warband/, META for app0:install/; both without trailing '/'):
 *   inst_static_vpk_files_test run DATA META [force]
 *   inst_static_vpk_files_test cancel DATA META   cancels from the progress callback after the first file
 *   inst_static_vpk_files_test done DATA [META]   inst_static_vpk_files_done (without META: format only)
 *   inst_static_vpk_files_test obbcheck OBBMAN_DIR MAIN_OBB PATCH_OBB
 *       compares the built-in table with the OBB originals (size and the header words glyph_redirect
 *       compares: 3 height, 4 width, 21 fourcc), read through obbman.c from the real OBBs
 * Output: one "rc=<n> (<text>) err='<reason>' ms=<t> cb=<calls> last=<done>/<total> monotone=<0|1>"
 * line; exit status 0 when rc is INST_OK or INST_SKIPPED. inst_static_vpk_files_test.sh runs the
 * whole suite. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "inst.h"
#include "obbman.h"
#include "static_vpk_files.h"

static int calls, cancel_after = -1, monotone = 1;
static uint64_t last_done, last_total;

static int prog(const inst_ctx *ctx, const char *step, uint64_t done, uint64_t total) {
    (void)ctx;
    if (strcmp(step, "static_vpk_files"))
        monotone = 0;
    if ((total && done > total) || (calls && done < last_done))
        monotone = 0;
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

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static int obbcheck(const char *metadir, const char *mainp, const char *patchp) {
    char path[512], err[256] = "";
    snprintf(path, sizeof(path), "%s/%s", metadir, OBBMAN_FILE);
    obbman m;
    int rc = obbman_load(&m, path, err, sizeof(err));
    if (rc != INST_OK) {
        printf("obbman_load rc=%d %s\n", rc, err);
        return 1;
    }
    obbsrc s;
    if ((rc = obbsrc_open(&s, &m, mainp, patchp)) != INST_OK) {
        printf("obbsrc_open rc=%d\n", rc);
        obbman_free(&m);
        return 1;
    }
    int n, bad = 0;
    const inst_static_file *t = inst_static_vpk_files_table(&n);
    for (int i = 0; i < n; i++) {
        const obbman_file *f = obbman_find(&m, t[i].obb_orig);
        uint8_t h[128];
        if (!f || obbsrc_read(&s, f, 0, h, sizeof(h)) != (int)sizeof(h)) {
            printf("  %-28s original %s not found/readable\n", t[i].dst, t[i].obb_orig);
            bad++;
            continue;
        }
        /* glyph_redirect: a.st_size == osize, h[21] == o[21], h[3] == o[3], h[4] == o[4] */
        int ok = f->size == t[i].size && rd32(h + 84) == t[i].fourcc && rd32(h + 12) == t[i].height &&
                 rd32(h + 16) == t[i].width;
        printf("  %-28s <- %s (%s, off %u) size %u/%u %ux%u/%ux%u fourcc %.4s mips %u: %s\n", t[i].dst,
               t[i].obb_orig, f->slot ? "patch" : "main", f->off, f->size, t[i].size, rd32(h + 16),
               rd32(h + 12), t[i].width, t[i].height, (const char *)h + 84, rd32(h + 28), ok ? "same" : "DIFFERENT");
        bad += !ok;
        /* the patch OBB must not carry its own copy (the game reads main/Textures/<name>) */
        char pp[128];
        snprintf(pp, sizeof(pp), "patch/%s", t[i].obb_orig + 5);
        if (obbman_find(&m, pp)) {
            printf("  %s also in the patch OBB\n", pp);
            bad++;
        }
    }
    obbsrc_close(&s);
    obbman_free(&m);
    printf("obbcheck bad=%d\n", bad);
    return bad != 0;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s run|cancel DATA META [force] | done DATA [META] | obbcheck DIR MAIN PATCH\n", argv[0]);
        return 2;
    }
    if (!strcmp(argv[1], "obbcheck") && argc >= 5)
        return obbcheck(argv[2], argv[3], argv[4]);
    char err[512] = "", data[512], meta[512];
    int rc;
    double t0 = now_ms();
    snprintf(data, sizeof(data), "%s/", argv[2]);
    if (argc >= 4)
        snprintf(meta, sizeof(meta), "%s/", argv[3]);
    if (!strcmp(argv[1], "done")) {
        rc = inst_static_vpk_files_done(data, argc >= 4 ? meta : NULL) ? INST_OK : INST_E_MISSING;
    } else if ((!strcmp(argv[1], "run") || !strcmp(argv[1], "cancel")) && argc >= 4) {
        inst_ctx ctx = { 0 };
        ctx.data_dir = data;
        ctx.meta_dir = meta;
        ctx.force = argc >= 5 && !strcmp(argv[4], "force");
        ctx.err = err;
        ctx.err_len = sizeof(err);
        if (!strcmp(argv[1], "cancel"))
            cancel_after = 1;
        rc = inst_static_vpk_files(&ctx, prog);
    } else {
        fprintf(stderr, "bad arguments\n");
        return 2;
    }
    double ms = now_ms() - t0;
    printf("rc=%d (%s) err='%s' ms=%.2f cb=%d last=%llu/%llu monotone=%d\n", rc, inst_strerror(rc), err, ms, calls,
           (unsigned long long)last_done, (unsigned long long)last_total, monotone);
    return rc == INST_OK || rc == INST_SKIPPED ? 0 : 1;
}
