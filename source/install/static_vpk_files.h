#ifndef STATIC_VPK_FILES_H
#define STATIC_VPK_FILES_H
/* static_vpk_files.c - installer step "static_vpk_files": files the VPK ships ready-made that the
 * game expects under ctx->data_dir. Nothing is converted; they are copied with a check.
 *
 * Today that is the Vita button art (our own, extras/scripts/make_vglyph.py, no game data):
 *   <meta_dir>vglyph/gamepad_buttons.dds    -> <data_dir>vglyph/gamepad_buttons.dds    262,272 B
 *   <meta_dir>vglyph/gamepad_layout.dds     -> <data_dir>vglyph/gamepad_layout.dds     262,272 B
 *   <meta_dir>vglyph/gamepad_layout_tr.dds  -> <data_dir>vglyph/gamepad_layout_tr.dds  262,272 B
 *   <meta_dir>vglyph/mouse_icon.dds         -> <data_dir>vglyph/mouse_icon.dds          65,664 B
 * i.e. app0:install/vglyph/ -> ux0:data/warband/vglyph/ on the device (852,480 B, the path
 * reimpl/io.c glyph_redirect reads). glyph_redirect only takes a copy whose size, DXT fourcc,
 * width and height equal the OBB original it replaces (main/Textures/<name>; gamepad_layout_tr
 * replaces gamepad_layout), else the game silently shows the Xbox art. So every source and every
 * copy is checked against those fixed values (taken from the md5-known OBBs: DXT5, no mipmaps,
 * 512x512 / 256x256) before it counts; a wrong VPK file is reported, never installed.
 *
 * Other app0 files (eboot.bin, cpuinfo/meminfo/urandom, rgl_config.txt, sce_sys/...) are read by
 * the game from app0: directly or copied by main.c; they need no installer step.
 *
 * Content hashes of the art are not built in: make_vglyph.py draws with system fonts, so a rebuild
 * on another machine may change the bytes. The copy is checked against the VPK source instead
 * (size + CRC32, read back after writing). */
#include "inst.h"

typedef struct inst_static_file {
    const char *src;      /* under ctx->meta_dir */
    const char *dst;      /* under ctx->data_dir */
    const char *obb_orig; /* the OBB file it replaces (its format must match), NULL: no check */
    uint32_t size;        /* exact size in bytes */
    uint32_t width, height, fourcc; /* DDS header fields glyph_redirect compares (0: not a DDS) */
} inst_static_file;

/* The table (for tests and the UI). *n gets the row count. */
const inst_static_file *inst_static_vpk_files_table(int *n);

/* Copies every file whose copy is missing, has the wrong size or format, or differs from the VPK
 * source (CRC32), unless ctx->force (then all). Each copy goes to <dst>.tmp, is read back and
 * CRC-checked, then replaces <dst> (old file removed first: sceIoRename does not overwrite).
 * Creates the target subfolders. All sources are checked before anything is written.
 * Returns INST_OK, INST_SKIPPED (all copies present and equal to the sources), or
 * INST_E_MISSING (a VPK file is missing; packaging error), INST_E_BADINPUT (a VPK file has the
 * wrong size/format), INST_E_IO, INST_E_VERIFY (read-back mismatch), INST_E_NOMEM, INST_E_CANCEL.
 * ctx->err gets one English line. Uses ctx->meta_dir, ctx->data_dir, ctx->force.
 * Progress unit: bytes written (total = bytes of the files that need a copy). Peak memory: the
 * files' sizes (852 KB) plus 64 KB. Nothing is converted, so the game sees exactly the bytes of the
 * VPK. Not fatal for the game: without the copies glyph_redirect falls back to the Xbox art. */
int inst_static_vpk_files(const inst_ctx *ctx, inst_progress_fn cb);

/* 1 if every copy is present under data_dir with the right size and format. With meta_dir
 * (may be NULL) also equal to the VPK source (CRC32). Reads at most 1.7 MB. */
int inst_static_vpk_files_done(const char *data_dir, const char *meta_dir);
#endif
