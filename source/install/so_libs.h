#ifndef SO_LIBS_H
#define SO_LIBS_H
/* so_libs.c - installer step "so_libs": the two ARMv7 libraries from the user's APK
 * (Mount & Blade Warband 1.071, Shield build) into ctx->data_dir:
 *   libMBExpMobile.so  4,037,868 B  sha1 52a98ca20bd1dd09f3ba5188a16d36a8a8e84b28  (engine, loaded at 0x98000000)
 *   libfmodex.so       1,045,372 B  sha1 89bc541327a8d0e222a594cd10b789d0cef3113a  (FMOD, loaded at 0x9B000000)
 * Byte-identical to lib/armeabi-v7a/<name> of the APK. The APKVISION wrapper (only arm64 libs and a
 * patched engine in assets/guestlib) is rejected with INST_E_MODIFIED. */
#include "inst.h"

/* Writes both libraries (each via <name>.tmp + rename), skipping a library that is already present
 * with the right size and SHA-1 (unless ctx->force). Returns INST_OK, INST_SKIPPED (both were
 * present) or INST_E_* (ctx->err gets a one-line reason). Progress unit: compressed APK bytes.
 * Uses ctx->data_dir (must exist) and ctx->apk_path. */
int inst_so_libs(const inst_ctx *ctx, inst_progress_fn cb);

/* Content check of an APK candidate without writing anything: INST_OK if apk_path is the right
 * APK (both entries with the expected sizes and zip CRCs), else INST_E_MISSING / INST_E_BADINPUT
 * (not a zip) / INST_E_MODIFIED (APKVISION) / INST_E_VERSION. Costs the last 64 KB plus the
 * central directory in reads. */
int inst_so_libs_probe(const char *apk_path, char *err, size_t err_len);

/* 1 if both libraries are present in data_dir with the right size and SHA-1. */
int inst_so_libs_done(const char *data_dir);
#endif
