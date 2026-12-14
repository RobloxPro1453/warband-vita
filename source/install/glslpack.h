#ifndef INST_GLSLPACK_H
#define INST_GLSLPACK_H
/* install/glslpack.c - installer step "glslpack": ctx->data_dir/glslpack.bin, the engine's GLSL
 * sources in one file, read at boot by source/glslpack.c ("[glsl] pack: 520 files, 1264 KB").
 * A C port of extras/scripts/make_glslpack.py; same bytes (1,295,046 B,
 * md5 7e521b4e18f5071e1ae9c8e6e820c6e9, CRC32 e8a27541).
 *
 * In:  ctx->meta_dir/obbman.txt (file index of the OBBs, see obbman.h) and the files
 *      patch/GLShadersOptimized/<name> of patch.60 whose lower-cased name ends in ".glsl"
 *      (520 files, 1.27 MB), read straight from the OBB. Only direct children of the folder, like
 *      make_glslpack.py's os.listdir + isfile. Every file is CRC32-checked against obbman.txt.
 * Out: ctx->data_dir/glslpack.bin, written to glslpack.bin.tmp and renamed.
 *      "GLPK", u32 version 1, u32 count, then per file in byte order of the names (strcmp, equal
 *      to Python's str order): u16 name length, name, u32 text length, text (cut at its first NUL,
 *      like the engine's strcpy), NUL.
 *
 * The OBBs are md5-fixed and obbman.txt pins every input byte, so the output is fixed too: the
 * written file must have GLSLPACK_SIZE and GLSLPACK_CRC32 (else INST_E_VERIFY, the old file stays).
 * An existing glslpack.bin with that size and CRC32 is kept (INST_SKIPPED, reads 1.3 MB).
 * Single thread. Reads are coalesced by OBB offset (about 2 MB span in a handful of reads);
 * memory about 1.6 MB (the texts, a 256 KB read buffer, a 64 KB write buffer). */
#include "inst.h"

#define GLSLPACK_STEP    "glslpack"
#define GLSLPACK_FILE    "glslpack.bin"
#define GLSLPACK_SIZE    1295046u
#define GLSLPACK_CRC32   0xe8a27541u
#define GLSLPACK_COUNT   520u

typedef struct inst_glslpack_info {
    uint32_t files;        /* entries written */
    uint32_t reads;        /* preads on the OBB (coalesced runs) */
    uint64_t read_bytes;   /* OBB bytes read (with the gaps inside runs), or the existing pack */
    uint32_t text_bytes;   /* sum of the texts after the NUL cut */
    uint32_t cut;          /* files that had a NUL before their end */
    uint32_t total, crc;   /* written (or checked) pack size and CRC32 */
} inst_glslpack_info;

/* INST_OK (written), INST_SKIPPED (present and verified), or INST_E_*: MISSING (manifest, OBB,
 * no .glsl in the folder), VERSION (OBB size), BADINPUT (manifest unreadable, OBB bytes differ from
 * their CRC32), IO, NOMEM, VERIFY (written pack is not the expected one), CANCEL.
 * Progress unit: bytes (OBB bytes read, then pack bytes written). */
int inst_glslpack(const inst_ctx *ctx, inst_progress_fn cb);
/* Same; info (may be NULL) gets the counters. */
int inst_glslpack_ex(const inst_ctx *ctx, inst_progress_fn cb, inst_glslpack_info *info);
/* Cheap launch-time check without OBB access: glslpack.bin has GLSLPACK_SIZE and the header
 * "GLPK", 1, GLSLPACK_COUNT (12 bytes read). 1 yes, 0 no. Data bytes are not checked. */
int inst_glslpack_quick(const inst_ctx *ctx);
#endif
