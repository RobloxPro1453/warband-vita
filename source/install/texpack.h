#ifndef INST_TEXPACK_H
#define INST_TEXPACK_H
/* install/texpack.c - installer step "texpack": ctx->data_dir/texpack.bin, the boot-order texture
 * pack read by reimpl/io.c texpack_load and served by source/texpack.c. A C port of
 * extras/scripts/make_texpack.py; same bytes (42,189,824 B, md5 de7cd915de958055f88a63c3a12e34c4
 * with today's vtex/).
 *
 * In:  - ctx->meta_dir/obbman.txt (file index of the OBBs) and ctx->meta_dir/texpack.txt
 *        (extras/scripts/make_texpack_meta.py: metadata only): the 697 names in boot order and,
 *        per entry, the values make_texpack.py wrote plus the CRC32 of the stored bytes, and the
 *        CRC32 of the whole pack.
 *      - main/Textures/<name>.dds of main.40 (header and the tail, never the skipped levels).
 *      - ctx->data_dir/vtex/<name> where io.c's vtex check (vtex_ok_listed, vtex_ok) accepts it,
 *        as make_texpack.py does; so run this after the vtex step.
 * Out: ctx->data_dir/texpack.bin, written to texpack.bin.tmp and renamed.
 *
 * Everything (source, tail offset, offsets) is computed here from the input headers with
 * make_texpack.py's rules; texpack.txt gives the order and the expected values. When every entry
 * agrees with it (the normal case), each entry's stored bytes are checked against its CRC32 while
 * copying (a mismatch means a damaged OBB or vtex file: INST_E_BADINPUT) and the whole file
 * against the pack CRC32 (INST_E_VERIFY). When an entry differs (a vtex file is missing or is
 * rejected, so the original is packed), the pack is still what make_texpack.py would write for
 * that card, valid for the game, but it can only be checked for its layout.
 *
 * An existing texpack.bin is kept (INST_SKIPPED) if its size and header+index are the ones
 * computed here and, when the expected CRC32 is known, its whole-file CRC32 matches (reads 42 MB).
 * Single thread, IO-bound: about 42 MB read, 42 MB written, about 1.2 MB of memory. */
#include "inst.h"

#define TEXPACK_FILE      "texpack.bin"
#define TEXPACK_META_FILE "texpack.txt"     /* in ctx->meta_dir */

enum { TEXPACK_R_TAIL, TEXPACK_R_SMALL, TEXPACK_R_NOMIP, TEXPACK_R_UI, TEXPACK_R_ODD, TEXPACK_R_N };

typedef struct inst_texpack_info {
    uint32_t entries;          /* written to the index */
    uint32_t from_vtex;        /* entries with flags bit 0 */
    uint32_t rules[TEXPACK_R_N];
    uint32_t meta_rows;        /* entries in texpack.txt */
    uint32_t matched;          /* computed entries equal to their texpack.txt row */
    uint32_t extra;            /* main/Textures .dds not in texpack.txt (appended sorted) */
    int expect_known;          /* every entry matched: pack CRC32 known */
    uint32_t expect_crc, crc;  /* expected and actual whole-file CRC32 (crc 0 if not computed) */
    uint32_t total;            /* pack size */
    uint64_t read_bytes;       /* input bytes read (headers + tails, or the existing pack) */
} inst_texpack_info;

/* INST_OK (written), INST_SKIPPED (present and verified), or INST_E_*: MISSING (manifest, OBB),
 * VERSION (OBB size), BADINPUT (manifest unreadable, OBB/vtex bytes differ from their CRC32), IO,
 * NOMEM, VERIFY, CANCEL. Progress unit: bytes of the pack (written, or checked when skipping). */
int inst_texpack(const inst_ctx *ctx, inst_progress_fn cb);
/* Same; info (may be NULL) gets the counters. */
int inst_texpack_ex(const inst_ctx *ctx, inst_progress_fn cb, inst_texpack_info *info);
/* Cheap launch-time check without OBB access: texpack.bin has the size and header+index that
 * texpack.txt lists (about 56 KB read). 1 yes, 0 no, or a negative INST_E_* (manifest). Use it to
 * decide whether the step needs to run at all; it does not check the data bytes. */
int inst_texpack_quick(const inst_ctx *ctx);
#endif
