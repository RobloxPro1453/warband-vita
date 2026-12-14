#ifndef INST_VTEX_H
#define INST_VTEX_H
/* vtex.c - installer step "vtex": the 80 pre-shrunk DDS textures of extras/scripts/make_vtex.py.
 *
 * Out: ctx->data_dir/vtex/<name>.dds, 80 files, 4,887,984 B, byte-identical to make_vtex.py's output
 *      (today's make_vtex.py output folder, aggregate md5 d608df82...). Consumers: reimpl/io.c
 *      tex_redirect / vtex_ok_listed, texpack.bin (80 entries with flag 1) and hgpack.bin (bushes,
 *      grass, tree_*; it needs the vtex/ listing).
 *   41 mipmapped DXT files: the first 1 or 2 mip levels are dropped (header patched, the rest of
 *      the chain copied byte for byte from the OBB).
 *   39 mipless DXT files: source/dxtscale.c dxt_downscale (unchanged) by 2^s to 256, or 512 for
 *      main_menu* / loadscreen*.
 * In:  main/Textures/<name>.dds of main.40, read straight from the OBB through obbman.txt.
 *      The decision per file (drop d / scale s) needs the BRF texture flags of all 216 main/ .brf
 *      files (139 MB); the OBB is md5-fixed, so the decision table ships in the VPK instead:
 *      ctx->meta_dir/vtex.txt, made on the host by extras/scripts/make_vtexman.py (metadata only):
 *          WBVTEX 1
 *          tex MODE PARAM SRC_SIZE SRC_CRC OUT_SIZE OUT_CRC NAME      (MODE drop | scale)
 *          end COUNT OUT_BYTES
 *      The device never reads a .brf. vtex_table_scan rebuilds the same table from the OBB
 *      (host test, and later mods); vtex_decide is the C port of make_vtex.py plan()'s decision.
 *
 * Checks: every output's size and CRC32 must equal the table (else INST_E_VERIFY and the .tmp is
 * removed); a scale source is CRC32-checked as a whole against obbman.txt (it is read in full
 * anyway), a drop source only through its output CRC (the dropped levels are never read). The
 * table rows are cross-checked with obbman.txt (size, CRC32) and with the DDS header (the mode
 * and parameter must be one make_vtex.py could have chosen).
 * Each file is written to <name>.tmp and renamed; a present file with the table's size and CRC32
 * is kept (make_vtex.py-made files pass), so the step resumes per file.
 * Threads: nthreads workers, the calling thread is worker 0 and the only one that calls the
 * progress callback (unit: source bytes read from the OBB). Memory: about 0.6 MB per worker
 * (sources are processed in strips of at most 256 KB). */
#include <stdint.h>
#include "inst.h"
#include "obbman.h"

#define VTEX_STEP "vtex"
#define VTEX_DIR "vtex/"            /* under ctx->data_dir */
#define VTEX_TABLE_FILE "vtex.txt"  /* in ctx->meta_dir */
#define VTEX_THREADS 3

enum { VTEX_NONE = 0, VTEX_DROP = 1, VTEX_SCALE = 2 };

typedef struct {
    const char *name;      /* file name in main/Textures/ */
    uint8_t mode, param;   /* VTEX_DROP: levels dropped; VTEX_SCALE: s */
    uint8_t has_crc;       /* 0: table from vtex_table_scan, out_crc unknown */
    uint32_t src_size, src_crc, out_size, out_crc;
} vtex_row;

typedef struct {
    vtex_row *r;
    uint32_t n;
    uint64_t out_bytes;
    char *text;            /* vtex_table_load: the file, names point into it */
} vtex_table;

/* INST_OK, INST_E_MISSING (no file), INST_E_BADINPUT (not WBVTEX 1, bad row, count mismatch),
 * INST_E_NOMEM. */
int vtex_table_load(vtex_table *t, const char *path, char *err, size_t err_len);
void vtex_table_free(vtex_table *t);

/* make_vtex.py's plan() on the OBB: BRF flags from every main/ .brf (all loaded and CRC-checked,
 * about 139 MB of reads), then the decision for every main/Textures/<name>.dds from its 128-byte
 * header. Rows have has_crc 0 and the predicted out_size; names point into s->m (keep it loaded).
 * nbrf / nbrf_bad (may be NULL): .brf files seen / skipped as unreadable (like make_vtex.py). */
int vtex_table_scan(vtex_table *t, const obbsrc *s, uint32_t *nbrf, uint32_t *nbrf_bad, char *err, size_t err_len);

/* The decision of make_vtex.py plan() for one file, from its name, first 128 bytes (hdr may be
 * shorter than 128 when size < 128) and size. brf: 0 no BRF reference, 1 every reference has
 * flags & 3, 2 some reference without. Returns VTEX_NONE (why gets make_vtex.py's reason),
 * VTEX_DROP or VTEX_SCALE with *param and *out_size. */
int vtex_decide(const char *name, const uint8_t *hdr, uint32_t size, int brf, int *param, uint32_t *out_size,
                const char **why);

#define VTEX_CHECKONLY 1u  /* check what is present, write nothing (res->todo) */

typedef struct {
    uint32_t files;        /* rows considered */
    uint32_t present;      /* already present with the right size and CRC32 */
    uint32_t converted;    /* written by this run */
    uint32_t todo;         /* CHECKONLY: still to write */
    uint64_t bytes_read;   /* from the OBB */
    uint64_t bytes_written;
    uint32_t ms;
    char failed[64];       /* the file an error came from ("" = none) */
} vtex_result;

/* ctx: data_dir (vtex/ is created under it), meta_dir (obbman.txt and vtex.txt, when m / t are
 * NULL), main_obb / patch_obb, force, err. m, t: loaded manifest / table (NULL: load them).
 * nthreads 1..8 (0: VTEX_THREADS). only: one file name, or NULL for all. res may be NULL.
 * Returns INST_OK (something written), INST_SKIPPED (all present; CHECKONLY: nothing to do),
 * INST_E_MISSING (CHECKONLY: some missing; or an input missing), INST_E_VERSION (OBB size),
 * INST_E_BADINPUT (source CRC mismatch, table does not match the OBB), INST_E_VERIFY (our output
 * differs from the table), INST_E_IO, INST_E_NOMEM, INST_E_CANCEL. */
int inst_vtex_ex(const inst_ctx *ctx, inst_progress_fn cb, const obbman *m, const vtex_table *t, int nthreads,
                 unsigned flags, const char *only, vtex_result *res);
int inst_vtex(const inst_ctx *ctx, inst_progress_fn cb);
#endif
