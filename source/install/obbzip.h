#ifndef OBBZIP_H
#define OBBZIP_H
/* obbzip.c - installer step "obbzip": the two OBB files from a zip.
 *
 * The usual download is the APK plus com.taleworlds.mbwarband.zip, a zip of the folder
 * com.taleworlds.mbwarband/ with both OBBs (deflate, 513 MB). obbzip_find looks at every *.zip in
 * <data_dir>install/ and <data_dir> (any name) and takes, per OBB, the first entry whose file name
 * is the canonical one at any folder depth and whose central directory size and CRC32 are the
 * manifest's (obbman.h: the md5-known original). Only the central directory is read.
 *
 * inst_obbzip_extract streams each wanted entry through zlib (apkzip_extract_swap; 4 MB reads,
 * a writer thread writes 4 MB blocks while the next one is inflated, up to 4 blocks queued, 24 MB in
 * all; ctx->legacy_io or no memory: the single-thread way, 256 KB reads and 1 MB writes in one thread)
 * into <data_dir><canonical name>.part, checks the CRC32 of the whole stream (the
 * manifest's whole-file CRC32) and the written size, puts a file in the way under the canonical
 * name aside (".bad", ".bad2" ..., never deleted, like obb_check_place) and renames the .part.
 * The caller then runs obb_check_place, which checks the placed files as usual. An interrupted
 * entry starts again from zero (the .part is truncated); a failed one removes its .part. The zip
 * is never changed. Stored entries (method 0) work too; zip64 and encryption do not (apkzip.h). */
#include <stdint.h>
#include "inst.h"
#include "apkzip.h"
#include "obbman.h"

#define OBBZIP_PART ".part"

typedef enum {
    OBBZIP_NONE = 0,  /* no zip holds this OBB */
    OBBZIP_OK,        /* a zip holds it: stored or deflate, not encrypted, manifest size and CRC32 */
    OBBZIP_DAMAGED,   /* a zip that looks like the OBB zip cannot be read (incomplete download, > 2 GB) */
    OBBZIP_METHOD,    /* the entry uses another compression method */
    OBBZIP_ENCRYPTED, /* the entry is encrypted (password zip) */
    OBBZIP_OTHER,     /* an entry with the name but another size or CRC32 (other version, modified) */
} obbzip_status;

typedef struct {
    obbzip_status status[2]; /* per slot (OBB_MAIN, OBB_PATCH): OK, or the most telling failure seen */
    char zip[2][256];        /* the zip status[] is about ("" for OBBZIP_NONE) */
    apkzip_entry e[2];       /* OBBZIP_OK: its entry */
    uint32_t nzip;           /* *.zip files looked at */
} obbzip_find_result;

/* Fills f (always; no error code). ctx: data_dir. */
void obbzip_find(const inst_ctx *ctx, const obbman *m, obbzip_find_result *f);

typedef struct {
    unsigned done;         /* bit w: slot w was written and renamed this call */
    uint64_t cbytes, ubytes; /* read from the zip / written */
    uint32_t ms, ms_write; /* whole call / inside write() */
    /* the parts (they overlap when pipelined: read + inflate + write - ms is the overlap) */
    uint32_t ms_read;      /* pread of the zip */
    uint32_t ms_inflate;   /* inflate + crc32 */
    uint32_t ms_wait;      /* the extracting thread waited for the writer (all buffers full) */
    uint32_t ms_idle;      /* the writer thread waited for a full buffer */
    uint32_t nwrite;       /* write() calls */
    int pipelined;         /* 1: writer thread with 4 MB blocks; 0: the single-thread way (nofastinst, no memory) */
    char path[2][256];     /* written: the canonical file */
    char aside[2][256];    /* a file in the way under that name, renamed to this */
} obbzip_result;

/* Extracts the slots in want (bit w = slot w; each must be OBBZIP_OK in f). Progress: step "obbzip",
 * compressed bytes of the wanted entries. Returns INST_OK or INST_E_MISSING (a wanted slot is not in
 * a zip), INST_E_BADINPUT (zip data damaged, CRC32 or size mismatch), INST_E_IO (read, write, card
 * full, rename), INST_E_NOMEM, INST_E_CANCEL. Slots finished before an error stay (res->done).
 * ctx: data_dir, err, legacy_io. res may be NULL. */
int inst_obbzip_extract(const inst_ctx *ctx, inst_progress_fn cb, const obbman *m, const obbzip_find_result *f,
                        unsigned want, obbzip_result *res);
#endif
