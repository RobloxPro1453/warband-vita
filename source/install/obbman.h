#ifndef OBBMAN_H
#define OBBMAN_H
/* obbman.c - the OBB manifest and checked reads of OBB files for the installer steps.
 *
 * The installer accepts only the two md5-known original OBBs, so their layout is fixed and ships in
 * the VPK as metadata (app0:install/obbman.txt, made on the host by extras/scripts/make_obbman.py
 * from the md5-verified files; no game data). It holds, per OBB, the size, footer fields, whole-file
 * CRC32, the CRC32 of every metadata region the game's FAT parser (source/obbio.c) reads, and one
 * row (path, offset, size, CRC32) per file. The installer steps take their file index from it (no
 * FAT parser on the device) and check the CRC32 of every file they read (obbsrc_load, obbstream).
 * obb_check_place.c checks the metadata regions, so obbio builds the same index at game boot.
 *
 * Portable C like the other installer steps: newlib open/pread on the device (pread is sceIoPread,
 * thread safe on one fd), glibc on the host; zlib crc32. OBB offsets fit in 32 bits (both < 2 GB). */
#include <stddef.h>
#include <stdint.h>
#include "inst.h"

#define OBBMAN_FILE    "obbman.txt"              /* in ctx->meta_dir */
#define OBB_PACKAGE    "com.taleworlds.mbwarband"
#define OBB_ANDROID_DIR "android/obb/com.taleworlds.mbwarband/" /* under the partition root ("ux0:") */
enum { OBB_MAIN = 0, OBB_PATCH = 1 };

typedef struct { uint32_t off, len, crc; const char *kind; } obbman_reg;
typedef struct { const char *name; uint32_t off, size, crc, slot; } obbman_file; /* name "main/..." */

typedef struct {
    const char *slot;      /* "main" / "patch" */
    const char *canon;     /* main.40.com.taleworlds.mbwarband.obb */
    const char *package;   /* com.taleworlds.mbwarband */
    const char *md5;       /* informational (the device checks CRC32s) */
    uint32_t size, version, crc, image, bits, nfiles, ndirs;
    obbman_reg *reg;       /* sorted by offset */
    uint32_t nreg;
    uint64_t reg_bytes;
    obbman_file *f;        /* sorted case-insensitively, like obbio's index */
    uint32_t nf;
} obbman_obb;

typedef struct {
    obbman_obb obb[2];
    char *text;            /* the file, tokenised in place; all strings point into it */
} obbman;

/* INST_OK, INST_E_MISSING (no file), INST_E_BADINPUT (not a version 1 manifest or a bad row),
 * INST_E_NOMEM. err (may be NULL) gets one English line. */
int obbman_load(obbman *m, const char *path, char *err, size_t err_len);
void obbman_free(obbman *m);
/* "main/Sounds/foo.ogg" (also "patch/..."), case-insensitive; NULL if the OBBs do not have it. */
const obbman_file *obbman_find(const obbman *m, const char *path);

/* Reads [off, off+n) of fd completely; INST_OK or INST_E_IO. */
int inst_pread_all(int fd, void *buf, uint32_t n, uint32_t off);
/* CRC32 (zlib) of [off, off+len) of fd, read in chunks through buf; INST_OK, INST_E_IO, or
 * INST_E_CANCEL when prog returns nonzero (prog gets bytes done in this range; may be NULL). */
typedef int (*inst_crc_prog_fn)(void *u, uint32_t done);
int inst_crc_range(int fd, uint32_t off, uint32_t len, uint32_t *crc, uint8_t *buf, uint32_t bufsz,
                   inst_crc_prog_fn prog, void *u);

/* The two placed OBBs, opened read-only (paths from obb_check_place's result or ctx->main_obb /
 * ctx->patch_obb). Each must have the manifest size. INST_OK, INST_E_MISSING, INST_E_VERSION. */
typedef struct { const obbman *m; int fd[2]; } obbsrc;
int obbsrc_open(obbsrc *s, const obbman *m, const char *main_path, const char *patch_path);
void obbsrc_close(obbsrc *s);
/* Raw bytes [off, off+n) of a file (clamped to its size): bytes read, or -1. No CRC check. */
int obbsrc_read(const obbsrc *s, const obbman_file *f, uint32_t off, void *buf, uint32_t n);
/* Whole file into a malloc'd buffer (+1 byte, NUL terminated), CRC-checked against the manifest.
 * INST_OK, INST_E_BADINPUT (CRC mismatch: the OBB is damaged), INST_E_IO, INST_E_NOMEM. */
int obbsrc_load(const obbsrc *s, const obbman_file *f, void **out);

/* A file as a seekable stream (for vorbisfile's ov_callbacks and the like). The CRC32 runs over
 * the prefix read in order; obbstream_verify reads whatever was not covered and compares the whole
 * file with the manifest, so a step calls it once after decoding (cheap if it read the file in
 * order). One stream per thread; streams on the same obbsrc can run in parallel. */
typedef struct {
    const obbsrc *s;
    const obbman_file *f;
    uint32_t pos, crc_pos, crc;
} obbstream;
void obbstream_init(obbstream *st, const obbsrc *s, const obbman_file *f);
/* bytes read (0 at the end) or -1 */
int obbstream_read(obbstream *st, void *buf, uint32_t n);
/* whence SEEK_SET/SEEK_CUR/SEEK_END; 0 ok, -1 out of range */
int obbstream_seek(obbstream *st, int64_t off, int whence);
uint32_t obbstream_tell(const obbstream *st);
/* INST_OK, INST_E_BADINPUT (CRC mismatch), INST_E_IO */
int obbstream_verify(obbstream *st);
#endif
