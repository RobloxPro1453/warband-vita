/* install/shprecomp.c - see shprecomp.h. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <vitaGL.h>

#include "inst.h"
#include "glslpack.h"
#include "shprecomp.h"
#include "shprecomp_list.h"
#include "utils/glutil.h"

#define STEP SHPRECOMP_STEP
#define STAMP_FMT "WBSHC 1" /* bump when the list or glsl_fix_uninit_loop_counters changes (the tag does not see them) */
/* set once the pack is read and the compiler is loaded (or the step gave up): the music may start */
volatile int shprecomp_ready = 1;
#define LOG(...) sceClibPrintf("[inst] " __VA_ARGS__)

/* the engine's pack loader (source/glslpack.c) */
char *glslpack_read(int *size);
int glslpack_parse(char *buf, int n, void (*cb)(void *arg, const char *name, char *text, uint32_t len), void *arg);

typedef struct { const char *name; char *text; uint32_t len; } ent;
typedef struct { ent *e; uint32_t n, cap; } ents;

static void ent_add(void *arg, const char *name, char *text, uint32_t len) {
    ents *l = arg;
    if (l->n < l->cap) {
        l->e[l->n].name = name;
        l->e[l->n].text = text;
        l->e[l->n].len = len;
        l->n++;
    }
}

/* the engine's lookup: the pack entry whose name matches case-insensitively */
static const ent *ent_find(const ents *l, const char *name) {
    for (uint32_t i = 0; i < l->n; i++)
        if (!strcasecmp(l->e[i].name, name))
            return &l->e[i];
    return NULL;
}

static uint64_t cache_tag(void) {
    gl_shader_setup(); /* the game's cache path and binding mode, before vitaGL computes the tag */
    return vglPrecompileTag();
}

static void stamp_path(const inst_ctx *ctx, char *p, size_t n) {
    snprintf(p, n, "%s" SHPRECOMP_STAMP, ctx->data_dir);
}

static int stamp_ok(const inst_ctx *ctx, uint64_t tag) {
    char p[256], b[128] = { 0 }, want[64];
    stamp_path(ctx, p, sizeof(p));
    SceUID fd = sceIoOpen(p, SCE_O_RDONLY, 0);
    if (fd < 0)
        return 0;
    sceIoRead(fd, b, sizeof(b) - 1);
    sceIoClose(fd);
    snprintf(want, sizeof(want), STAMP_FMT "\ntag %016llX\n", (unsigned long long)tag);
    return !strncmp(b, want, strlen(want));
}

static void stamp_write(const inst_ctx *ctx, uint64_t tag, const inst_shprecomp_info *i) {
    char p[256], tmp[272], b[192];
    stamp_path(ctx, p, sizeof(p));
    snprintf(tmp, sizeof(tmp), "%s.tmp", p);
    int n = snprintf(b, sizeof(b), STAMP_FMT "\ntag %016llX\nprograms %u compiled %u cached %u failed %u\n",
                     (unsigned long long)tag, (unsigned)i->programs, (unsigned)i->compiled, (unsigned)i->cached,
                     (unsigned)i->failed);
    SceUID fd = sceIoOpen(tmp, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0 || sceIoWrite(fd, b, n) != n) {
        if (fd >= 0)
            sceIoClose(fd);
        LOG("%s: cannot write the stamp\n", STEP);
        return;
    }
    sceIoClose(fd);
    sceIoRemove(p); /* sceIoRename does not replace */
    if (sceIoRename(tmp, p) < 0)
        LOG("%s: cannot write the stamp\n", STEP);
}

int inst_shprecomp_needed(const inst_ctx *ctx) {
    uint64_t tag = cache_tag();
    if (!tag)
        return 0; /* no pair cache (noshadercache switch, or another binding mode) */
    if (stamp_ok(ctx, tag))
        return 0;
    return inst_glslpack_quick(ctx);
}

int inst_shprecomp(const inst_ctx *ctx, inst_progress_fn cb, inst_shprecomp_info *info) {
    inst_shprecomp_info dummy;
    if (!info)
        info = &dummy;
    memset(info, 0, sizeof(*info));
    uint64_t t0 = sceKernelGetProcessTimeWide();
    shprecomp_ready = 0;
    uint64_t tag = cache_tag();
    if (!tag) {
        shprecomp_ready = 1;
        snprintf(ctx->err, ctx->err_len, STEP ": shader cache off");
        return INST_E_VERIFY;
    }
    int size = 0, r = INST_OK;
    char *pack = glslpack_read(&size);
    ents l = { NULL, 0, GLSLPACK_COUNT + 16 };
    if (!pack) {
        shprecomp_ready = 1;
        snprintf(ctx->err, ctx->err_len, STEP ": " GLSLPACK_FILE " missing or unreadable");
        return INST_E_MISSING;
    }
    l.e = malloc(l.cap * sizeof(ent));
    if (!l.e) {
        shprecomp_ready = 1;
        free(pack);
        return INST_E_NOMEM;
    }
    if (glslpack_parse(pack, size, ent_add, &l) < 0) {
        snprintf(ctx->err, ctx->err_len, STEP ": " GLSLPACK_FILE " damaged");
        r = INST_E_MISSING;
        goto done;
    }
    int begun = vglPrecompileBegin();
    shprecomp_ready = 1;
    if (begun < 0) {
        snprintf(ctx->err, ctx->err_len, STEP ": no shader cache or no shader compiler");
        r = INST_E_VERIFY;
        goto done;
    }
    for (uint32_t i = 0; i < SHPRECOMP_PROGRAMS; i++) {
        if (cb && cb(ctx, STEP, i, SHPRECOMP_PROGRAMS)) {
            r = INST_E_CANCEL;
            break;
        }
        const char *vn = shprecomp_names[2 * i], *fn = shprecomp_names[2 * i + 1];
        const ent *v = ent_find(&l, vn), *f = ent_find(&l, fn);
        info->programs++;
        if (!v || !f) {
            info->failed++;
            LOG("%s: %s not in the pack\n", STEP, v ? fn : vn);
            continue;
        }
        /* the text the game hands to vitaGL: glShaderSource_soloader's fix of the pack text */
        size_t vl = v->len, fl = f->len;
        char *vx = glsl_fix_uninit_loop_counters(v->text, &vl);
        char *fx = glsl_fix_uninit_loop_counters(f->text, &fl);
        if (!vx)
            vl = v->len;
        if (!fx)
            fl = f->len;
        int k = vglPrecompileShaderPair(vx ? vx : v->text, (int)vl, fx ? fx : f->text, (int)fl);
        free(vx);
        free(fx);
        if (k > 0)
            info->compiled++;
        else if (k == 0)
            info->cached++;
        else {
            info->failed++;
            LOG("%s: %s + %s failed (%d), the game compiles them\n", STEP, vn, fn, k);
        }
    }
    if (vglPrecompileEnd() < 0 && r == INST_OK) { /* records lost: no stamp, run_step tries again */
        snprintf(ctx->err, ctx->err_len, STEP ": shader cache write failed");
        r = INST_E_IO;
    }
    if (r == INST_OK && cb)
        cb(ctx, STEP, SHPRECOMP_PROGRAMS, SHPRECOMP_PROGRAMS);
done:
    shprecomp_ready = 1;
    free(l.e);
    free(pack);
    info->ms = (uint32_t)((sceKernelGetProcessTimeWide() - t0) / 1000);
    LOG("%s: %u programs: %u compiled, %u already cached, %u failed, %u ms%s\n", STEP, (unsigned)info->programs,
        (unsigned)info->compiled, (unsigned)info->cached, (unsigned)info->failed, (unsigned)info->ms,
        r == INST_E_CANCEL ? " (stopped, continues next time)" : "");
    if (r == INST_OK)
        stamp_write(ctx, tag, info);
    return r;
}
