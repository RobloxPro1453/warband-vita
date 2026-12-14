#ifndef INST_SNDPACK_H
#define INST_SNDPACK_H
/* install/sndpack.c - installer step "sndpack": ctx->data_dir/vsnd.pak, the pack of the sound
 * effects read by reimpl/io.c sndpak_load / sndpak_open and the boot sndstream. A C port of
 * extras/scripts/make_sndpack.py; same bytes (6,770,688 B, md5 ca3400aa47dec962e7c51f3f385b8704
 * with today's ffmpeg-made vsnd/). Optional for the game (speed only).
 *
 * In:  - ctx->meta_dir/obbman.txt (file index of the OBBs) and ctx->meta_dir/sndpack.txt
 *        (extras/scripts/make_sndpack_meta.py: metadata only): the reference pack's index and,
 *        per entry, the CRC32 of its bytes, and the CRC32 of the whole pack.
 *      - patch/Modules/Native/sounds.txt of patch.60 (the order), read through the manifest and
 *        CRC-checked.
 *      - ctx->data_dir/vsnd/ (the vsnd step's outputs; run this after it) and the listing of
 *        main/Sounds/ from the manifest; the main/Sounds-only names (12 .wav today) are copied from
 *        the OBB, CRC-checked.
 * Out: ctx->data_dir/vsnd.pak, written to vsnd.pak.tmp (header and index last, so a .tmp is never
 *      a valid pack), read back and CRC-checked, then renamed.
 *
 * Layout and order are computed here with make_sndpack.py's rules (sounds.txt order, vsnd/ before
 * main/Sounds, then the other vsnd/ names by lower-case name; 512-byte alignment, zero fill).
 * One deviation: names ending in ".tmp" in vsnd/ (an interrupted vsnd step) are not packed; the
 * Python would pack them, the game never asks for them. sndpack.txt is the check: when every
 * computed entry equals its row (name, source, size, offset) and every source's CRC32 equals the
 * row's, the whole file must have the pack CRC32 (else INST_E_VERIFY). When the vsnd/ files differ
 * from the host reference but keep their sizes (the device's own vsnd step, see audconv.h), the
 * index still equals the rows and only the data differs; the pack is then checked against its
 * sources only (every entry's bytes are the bytes just read from vsnd/ or the OBB).
 *
 * An existing vsnd.pak is kept (INST_SKIPPED) if it is byte for byte the pack this step would
 * write now (size, header+index, then every entry against its source and the zero fill; reads the
 * sources and the pack, writes nothing).
 * Single thread; reads about 6.5 MB of vsnd/ (379 files) + 0.1 MB of the OBB, writes 6.8 MB and
 * reads it back; peak memory about 0.6 MB (obbman.txt included).
 * With ctx->mem (the vsnd step's outputs of this run, kept in memory) a vsnd/ entry whose
 * name and listed size match is taken from memory: the same bytes, without opening the file in a
 * 379-entry folder. Anything else (an earlier run's file, ctx->legacy_io) is read from the card. */
#include "inst.h"

#define SNDPACK_FILE      "vsnd.pak"
#define SNDPACK_META_FILE "sndpack.txt"   /* in ctx->meta_dir */
#define SNDPACK_SOUNDS_TXT "patch/Modules/Native/sounds.txt"

typedef struct inst_sndpack_info {
    uint32_t entries;          /* written to the index */
    uint32_t from_vsnd;        /* source 0 */
    uint32_t from_obb;         /* source 1 (main/Sounds only) */
    uint32_t txt_order;        /* entries placed by sounds.txt (the rest: remaining vsnd/ names) */
    uint32_t txt_samples;      /* sample lines of sounds.txt */
    uint32_t not_packed;       /* sounds.txt names skipped (sub folder or missing; make_sndpack.py's list) */
    uint32_t empty;            /* empty source files skipped (make_sndpack.py's rule) */
    uint32_t tmp_skipped;      /* vsnd/<name>.tmp files not packed */
    uint32_t meta_rows;        /* rows in sndpack.txt */
    uint32_t matched;          /* entries equal to their row (name, source, size, offset) */
    uint32_t crc_matched;      /* of those, entries whose source CRC32 equals the row's */
    int expect_known;          /* all entries and the layout matched: pack CRC32 known */
    uint32_t expect_crc, crc;  /* expected and actual whole-file CRC32 (crc 0 if not computed) */
    uint32_t total;            /* pack size */
    uint64_t read_bytes;       /* bytes read (sources, existing pack, read-back) */
    uint64_t written;          /* bytes written */
    uint32_t from_mem;         /* vsnd/ entries taken from ctx->mem instead of the card (per pass) */
} inst_sndpack_info;

/* INST_OK (written), INST_SKIPPED (present and identical), or INST_E_*: MISSING (manifest, OBB,
 * sounds.txt in the OBB, vsnd/ missing or empty), VERSION (OBB size), BADINPUT (manifest unreadable, OBB bytes differ from
 * their CRC32, a vsnd/ file changed while reading, bad sounds.txt, name too long or ".dds", no
 * entry at all), IO, NOMEM, VERIFY, CANCEL. Progress unit: bytes of the pack (written, or compared
 * when checking an existing one). */
int inst_sndpack(const inst_ctx *ctx, inst_progress_fn cb);
/* Same; info (may be NULL) gets the counters. */
int inst_sndpack_ex(const inst_ctx *ctx, inst_progress_fn cb, inst_sndpack_info *info);
/* Cheap launch-time check without OBB or vsnd/ access: vsnd.pak has the size and header+index that
 * sndpack.txt lists (25 KB read). 1 yes, 0 no, or a negative INST_E_* (manifest). It does not
 * check the data bytes. */
int inst_sndpack_quick(const inst_ctx *ctx);
#endif
