#ifndef INST_HGPACK_H
#define INST_HGPACK_H
/* install/hgpack.c - installer step "hgpack": ctx->data_dir/hgpack.bin, the pack of the
 * hiresgear flora512 and sky textures (cap 512) read by reimpl/io.c hgpack_load and served by
 * source/texpack.c hgpack_serve. A C port of extras/scripts/make_hgpack.py; same bytes
 * (1,620,992 B, md5 74e7863cd4a04deaa4085dd045833ff3 with today's vtex/).
 *
 * In:  - ctx->meta_dir/obbman.txt (file index of the OBBs) and ctx->meta_dir/hgpack.txt
 *        (extras/scripts/make_hgpack_meta.py: metadata only): the 12 names and caps in boot
 *        request order (make_hgpack.py ENTRIES) and, per entry, the values make_hgpack.py wrote
 *        plus the CRC32 of the stored bytes, and the CRC32 of the whole pack.
 *      - main/Textures/<name>.dds of main.40: the header and the tail past hires_partial's
 *        skipped levels; skybox_clearday (no mips) whole, it is downscaled here.
 *      - ctx->data_dir/vtex/<name> for the non-skybox entries where io.c's vtex check accepts it
 *        (bushes, grass today), as make_hgpack.py does; so run this after the vtex step.
 * Out: ctx->data_dir/hgpack.bin, written to hgpack.bin.tmp and renamed.
 *
 * Sources, tails, flags and offsets are computed here from the input headers with
 * make_hgpack.py's rules; hgpack.txt gives the order, the caps and the expected values. An entry
 * whose computed values equal its row (all of them today) has its stored bytes checked against
 * the row's CRC32 (mismatch: damaged OBB or vtex file, INST_E_BADINPUT); an OBB entry without a
 * matching row is read whole and checked against obbman.txt instead. When every row matches,
 * the whole file is checked against the pack CRC32 (INST_E_VERIFY). When some row differs (a vtex
 * file missing or rejected, so the original is packed), the pack is what make_hgpack.py would
 * write for that card, valid for the game, but only its layout is known.
 *
 * An existing hgpack.bin is kept (INST_SKIPPED) if its size and header+index are the ones computed
 * here and the expected whole-file CRC32 is known and matches (reads 1.6 MB).
 * Single thread; about 1.6 MB read from the OBB (+0.5 MB for skybox_clearday) and the vtex
 * copies, 1.6 MB written, one dxt_downscale of 1024x512 DXT5; peak memory about 1.4 MB. */
#include "inst.h"

#define HGPACK_FILE      "hgpack.bin"
#define HGPACK_META_FILE "hgpack.txt"      /* in ctx->meta_dir */

typedef struct inst_hgpack_info {
    uint32_t entries;          /* written to the index */
    uint32_t from_vtex;        /* flags bit 0 */
    uint32_t whole;            /* flags bit 1 */
    uint32_t scaled;           /* flags bit 2 (downscaled here with dxt_downscale) */
    uint32_t missing;          /* manifest names the OBB does not have (skipped, like the Python) */
    uint32_t meta_rows;        /* rows in hgpack.txt */
    uint32_t matched;          /* entries equal to their row (all but the offset) */
    uint32_t crc_checked;      /* entries whose stored bytes were checked (row CRC32 or obbman.txt) */
    int expect_known;          /* every row matched with its offset: pack CRC32 known */
    uint32_t expect_crc, crc;  /* expected and actual whole-file CRC32 (crc 0 if not computed) */
    uint32_t total;            /* pack size */
    uint64_t read_bytes;       /* input bytes read (OBB, vtex, or the existing pack) */
} inst_hgpack_info;

/* INST_OK (written), INST_SKIPPED (present and verified), or INST_E_*: MISSING (manifest, OBB),
 * VERSION (OBB size), BADINPUT (manifest unreadable, OBB/vtex bytes differ from their CRC32,
 * no entry at all), IO, NOMEM, VERIFY, CANCEL. Progress unit: bytes of the pack (written, or
 * checked when skipping). */
int inst_hgpack(const inst_ctx *ctx, inst_progress_fn cb);
/* Same; info (may be NULL) gets the counters. */
int inst_hgpack_ex(const inst_ctx *ctx, inst_progress_fn cb, inst_hgpack_info *info);
/* Cheap launch-time check without OBB access: hgpack.bin has the size and header+index that
 * hgpack.txt lists (1 KB read). 1 yes, 0 no, or a negative INST_E_* (manifest). It does not
 * check the data bytes. */
int inst_hgpack_quick(const inst_ctx *ctx);
#endif
