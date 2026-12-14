#ifndef INST_SHPRECOMP_H
#define INST_SHPRECOMP_H
/* install/shprecomp.c - installer step "shaders": fills vitaGL's shader pair cache
 * (ux0:data/warband/shcache/v5/pairs.bin and p/<key>.vgp) before the first game start, so the engine's
 * boot finds its 164 shader pairs compiled instead of compiling them on its render thread.
 *
 * In:  ux0:data/warband/glslpack.bin (install/glslpack.c), the program list in shprecomp_list.h.
 * Each pair goes through the game's own path: glslpack_parse (the engine's pack loader), the port's
 * loop-counter fix (glsl_fix_uninit_loop_counters, utils/glutil.c), then vglPrecompileShaderPair,
 * which shares the key, compiler setup and file format with vitaGL's glLinkProgram.
 * Out: the cache entries, then ctx->data_dir/SHPRECOMP_STAMP with the cache tag, so the step runs
 * once per cache tag. Pairs already cached are skipped, so an interrupted run continues next time.
 * Not portable C like the other steps: Vita only (vitaGL, libshacccg), runs before vglInit.
 * One thread, nothing else may use GL meanwhile. A pair that fails is logged and left to the game. */
#include "inst.h"

#define SHPRECOMP_STEP  "shaders"
#define SHPRECOMP_STAMP "shcache.ok"

typedef struct inst_shprecomp_info {
    uint32_t programs;  /* programs looked at */
    uint32_t compiled;  /* pairs compiled and stored */
    uint32_t cached;    /* already in the cache (or a duplicate of an earlier program) */
    uint32_t failed;    /* translation/compile/store failed, or a name missing from the pack */
    uint32_t ms;        /* wall time of the step */
} inst_shprecomp_info;

/* 1: the step should run (no stamp for the current cache tag, glslpack.bin present, cache on). */
int inst_shprecomp_needed(const inst_ctx *ctx);
/* INST_OK (all programs looked at, stamp written), INST_E_MISSING (no usable glslpack.bin),
 * INST_E_VERIFY (no cache or no shader compiler), INST_E_NOMEM, INST_E_CANCEL.
 * Progress unit: programs. info may be NULL. */
int inst_shprecomp(const inst_ctx *ctx, inst_progress_fn cb, inst_shprecomp_info *info);
#endif
