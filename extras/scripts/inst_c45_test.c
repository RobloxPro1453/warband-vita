/* Host test driver of the fast phase 1 (vsnd.c side folder, one write per file, listing,
 * memory hand-off to sndpack.c; vmus.c read-ahead and write size). Built and run by
 * inst_c45_test.sh; reads the real OBBs, writes only into the data folder it is given.
 *
 *   vsnd  DATA META MAIN PATCH THREADS [legacy] [force] [cancel BYTES] [pack] [nocheck]
 *         inst_vsnd_ex2 (ctx->mem set unless legacy); with "pack" then inst_sndpack_ex with the same
 *         ctx, as installer.c runs them. Prints the counters and checks every memory copy against
 *         the file on disk (memcmp) unless nocheck (strace counts).
 *   pack  DATA META MAIN PATCH [legacy]       inst_sndpack_ex alone (no memory copies)
 *   vmus  DATA META MAIN PATCH THREADS [legacy] [force] [cancel BYTES]
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>

#include "inst.h"
#include "obbman.h"
#include "audconv.h"
#include "vsnd.h"
#include "sndpack.h"
#include "vmus.h"

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static uint64_t cancel_at; /* 0: never */
extern unsigned vita_rename_refused; /* vita_rename_shim.c: renames refused because the name existed */
static int prog(const inst_ctx *c, const char *step, uint64_t done, uint64_t total) {
    (void)c;
    (void)step;
    (void)total;
    return cancel_at && done >= cancel_at;
}

static void *slurp(const char *p, size_t *n) {
    FILE *f = fopen(p, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long l = ftell(f);
    fseek(f, 0, SEEK_SET);
    void *b = malloc(l + 1);
    if (b && fread(b, 1, l, f) != (size_t)l) {
        free(b);
        b = NULL;
    }
    fclose(f);
    *n = (size_t)l;
    return b;
}

typedef struct {
    int legacy, force, pack, nocheck;
} opts;

static void parse(int argc, char **argv, int from, opts *o, inst_ctx *c) {
    memset(o, 0, sizeof(*o));
    for (int i = from; i < argc; i++) {
        if (!strcmp(argv[i], "legacy"))
            o->legacy = 1;
        else if (!strcmp(argv[i], "force"))
            o->force = 1;
        else if (!strcmp(argv[i], "pack"))
            o->pack = 1;
        else if (!strcmp(argv[i], "nocheck"))
            o->nocheck = 1;
        else if (!strcmp(argv[i], "cancel") && i + 1 < argc)
            cancel_at = strtoull(argv[++i], NULL, 10);
    }
    c->legacy_io = o->legacy;
    c->force = o->force;
}

int main(int argc, char **argv) {
    if (argc < 6)
        return 2;
    static char err[256];
    static inst_memfiles mem;
    inst_ctx c;
    memset(&c, 0, sizeof(c));
    c.data_dir = argv[2];
    c.meta_dir = argv[3];
    c.main_obb = argv[4];
    c.patch_obb = argv[5];
    c.err = err;
    c.err_len = sizeof(err);
    opts o;
    if (!strcmp(argv[1], "vsnd") && argc >= 7) {
        parse(argc, argv, 7, &o, &c);
        c.mem = o.legacy ? NULL : &mem;
        vsnd_result v;
        double t0 = now();
        int r = inst_vsnd_ex2(&c, prog, atoi(argv[6]), NULL, &v);
        double t1 = now();
        printf("vsnd rc=%d (%s) files=%u present=%u converted=%u threads=%d staged=%d fallback=%d why='%s' in_mem=%u "
               "mem_kb=%llu in_kb=%llu out_kb=%llu wall=%.2fs convert=%.2fs decode=%.2fs read=%.3fs file=%.3fs "
               "renames_refused=%u err='%s'\n",
               r, inst_strerror(r), v.files, v.present, v.converted, v.threads, v.staged, v.fallback, v.fallback_why,
               v.in_mem, (unsigned long long)(v.mem_bytes >> 10), (unsigned long long)(v.bytes_in >> 10),
               (unsigned long long)(v.bytes_out >> 10), t1 - t0, v.us_convert / 1e6, v.us_decode / 1e6, v.us_read / 1e6,
               v.us_file / 1e6, vita_rename_refused, err);
        /* every memory copy is the file's bytes */
        uint32_t same = 0;
        for (uint32_t i = 0; i < (o.nocheck ? 0 : mem.n); i++) {
            char p[512];
            snprintf(p, sizeof(p), "%s" VSND_DIR "%s", c.data_dir, mem.e[i].name);
            size_t n;
            uint8_t *b = slurp(p, &n);
            if (b && n == mem.e[i].size && !memcmp(b, mem.e[i].data, n))
                same++;
            free(b);
        }
        printf("mem entries=%u equal_to_file=%u bytes=%llu\n", mem.n, same, (unsigned long long)mem.bytes);
        if (o.pack && (r == INST_OK || r == INST_SKIPPED)) {
            inst_sndpack_info si;
            memset(&si, 0, sizeof(si));
            err[0] = 0;
            cancel_at = 0;
            t0 = now();
            int r2 = inst_sndpack_ex(&c, prog, &si);
            printf("pack rc=%d (%s) entries=%u from_vsnd=%u from_mem=%u from_obb=%u read_kb=%llu written_kb=%llu "
                   "wall=%.3fs err='%s'\n",
                   r2, inst_strerror(r2), si.entries, si.from_vsnd, si.from_mem, si.from_obb,
                   (unsigned long long)(si.read_bytes >> 10), (unsigned long long)(si.written >> 10), now() - t0, err);
        }
        inst_memfiles_free(&mem);
        return 0;
    }
    if (!strcmp(argv[1], "pack")) {
        parse(argc, argv, 6, &o, &c);
        inst_sndpack_info si;
        memset(&si, 0, sizeof(si));
        int r2 = inst_sndpack_ex(&c, prog, &si);
        printf("pack rc=%d (%s) entries=%u from_vsnd=%u from_mem=%u from_obb=%u err='%s'\n", r2, inst_strerror(r2),
               si.entries, si.from_vsnd, si.from_mem, si.from_obb, err);
        return 0;
    }
    if (!strcmp(argv[1], "vmus") && argc >= 7) {
        parse(argc, argv, 7, &o, &c);
        vmus_result v;
        double t0 = now();
        int r = inst_vmus_ex(&c, prog, NULL, atoi(argv[6]), 0, &v);
        double t1 = now();
        printf("vmus rc=%d (%s) tracks=%u present=%u converted=%u halfrate=%u threads=%d written=%llu wall=%.2fs "
               "convert=%.2fs decode=%.2fs read=%.3fs write=%.3fs renames_refused=%u err='%s'\n",
               r, inst_strerror(r), v.tracks, v.present, v.converted, v.halfrate, v.threads,
               (unsigned long long)v.bytes_written, t1 - t0, v.us_convert / 1e6, v.us_decode / 1e6, v.us_read / 1e6,
               v.us_write / 1e6, vita_rename_refused, err);
        return 0;
    }
    fprintf(stderr, "bad command\n");
    return 2;
}
