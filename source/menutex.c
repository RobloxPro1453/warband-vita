/*
 * menutex.c - full-resolution menu backgrounds, only while they are on screen.
 *
 * The Start menu (Escape_window::activate 0x307b2c: mesh load_menu_back_a with material escape_menu)
 * and the main menu (Initial_window, mesh_main_menu_background -> main_menu_nord) are 1024x512 DDS
 * files without mips. At boot they go up shrunk like every other mip-less texture (warband.c
 * tex_upload / dxtscale.c, or their vtex / texpack copies): escape_menu 256x128 DXT1 (16 KB),
 * main_menu_nord 512x256 DXT3 (128 KB), magnified 2-4x on the 960x544 screen. Every texture loads at
 * boot and stays for the whole run, so a bigger boot upload would also stay in every battle.
 *
 * Here the boot upload is left as it is (installer outputs, vtex, texpack unchanged) and only its GL
 * id is noted (menutex_note_upload from tex_upload). After each frame (eglSwapBuffers_mt, GL owner,
 * between frames, inside the gl_mt section) menutex_frame looks at vitaGL's last-use frame of each
 * noted texture (vglTexLastFrame: the frame a draw last sampled it):
 *  - drawn in the frame just shown and allowed (escape_menu: not in a mission, memgov_in_mission;
 *    main_menu_nord: only the main menu draws it) -> "up": level 0 of the original is read from
 *    main/Textures (card or OBB, vio_pread_path), flipped like the engine's DDS loader does
 *    (menutex_dxt.h), main_menu_nord's DXT3 with alpha 0xFF everywhere turned into DXT1 (same
 *    colours, half the size: 256 KB instead of 512 KB), and uploaded at full size into the same id
 *    (glCompressedTextureImage2D, no binding touched). The first time, a 256 px copy for the way
 *    back is made from it (dxt_downscale, the boot rule TEX_MAX 256) and kept in RAM (16 KB each).
 *  - hi and not drawn for 30 frames, or a mission started (escape_menu at once, main_menu_nord once it
 *    is not drawn) -> "down": the 256 px copy
 *    goes back into the id. vitaGL frees the big level once the GPU is done with it.
 * One upload per frame at most. The first frame a menu is shown still has the low version; the
 * full one is there from the next frame (~33 ms, one read of 256-512 KB on the GL thread).
 *
 * Memory: main menu +128 KB (256 KB DXT1 instead of 128 KB DXT3), Start menu on the world map or the
 * main menu +240 KB while it is open; in missions escape_menu 16 KB as before and main_menu_nord
 * 16 KB instead of 128 KB, plus the two 16 KB RAM copies (newlib). Nothing goes up while a mission
 * runs: escape_menu stays low in missions, and an "up" needs 1 MB free in vitaGL's pools past it
 * (the world map after an hour of play has ~2 MB: a device soak test).
 * Off: ux0:data/warband/nomenuhd (no notes, no uploads: the boot versions stay).
 * Log: "[menuhd] ..." lines (note, up, down, skip, fail).
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <vitaGL.h>

#include "bootcuts.h"
#include "memgov.h"
#include "obbio.h"
#include "menutex_dxt.h"

extern uint32_t vgl_framecount;           /* vitaGL: frames since start */
extern volatile uint32_t vgl_oom_events;  /* vitaGL (patches/vitagl.patch): failed GPU allocations */
uint32_t vglTexLastFrame(GLuint id);      /* vitaGL (patches/vitagl.patch): frame a draw last sampled it */
int dxt_downscale(int fmt, const uint8_t *src, int w, int h, int s, uint8_t *dst, int dst_cap);
void gl_mt_mip_forget(GLuint id);         /* gl_mt.c */

#define TEX_DIR "ux0:data/warband/main/Textures/"
#define LO_MAX 256                  /* the low copy: warband.c TEX_MAX */
#define HI_MAX 1024                 /* largest side uploaded here */
#define IDLE_FRAMES 30              /* not drawn this long: back to the low copy */
#define KEEP_KB 1024                /* vitaGL free (ram + vram + phy) that must stay after an up: the world
                                     * map after an hour has only ~2 MB (measured), the main menu ~25 MB */
#define NOT_USED 0xFFFFFFFFu        /* vitaGL OBJ_NOT_USED */

typedef struct {
    const char *name;   /* file in main/Textures, as last_dds has it */
    int menu_only;      /* never drawn in a mission: up whenever drawn */
    volatile GLuint id; /* 0: not noted (yet) */
    GLenum boot_fmt;
    int boot_w, boot_h;
    int hi;             /* our full-size level is in the id now */
    int dead;           /* format/size not handled: never again */
    unsigned fails, ups, downs;
    uint32_t up_frame;  /* vgl_framecount at the last upload into the id (boot's or ours) */
    SceInt64 retry_t;   /* no "up" before this (after a skip or a failure) */
    uint8_t *lo;        /* the 256 px copy (made at the first up) */
    int lo_size, lo_w, lo_h;
    GLenum lo_fmt;
    int hi_kb;
} mt_t;

static mt_t mt[] = {
    { "escape_menu.dds", 0 },
    { "main_menu_nord.dds", 1 },
};
#define MT_N ((int)(sizeof(mt) / sizeof(mt[0])))

static int mt_on = -1;           /* -1 undecided, 0 nomenuhd, 1 on */
static volatile int mt_any;      /* an id is noted */

/* sRGB enums to the plain ones dxtscale.c knows */
static int plain_fmt(GLenum f) {
    switch (f) {
    case GL_COMPRESSED_SRGB_S3TC_DXT1: return GL_COMPRESSED_RGB_S3TC_DXT1_EXT;
    case GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1: return GL_COMPRESSED_RGBA_S3TC_DXT1_EXT;
    case GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT3: return GL_COMPRESSED_RGBA_S3TC_DXT3_EXT;
    case GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5: return GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
    default: return (int)f;
    }
}

static int kind_of_fmt(GLenum f) {
    switch (plain_fmt(f)) {
    case GL_COMPRESSED_RGB_S3TC_DXT1_EXT:
    case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT: return MT_DXT1;
    case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT: return MT_DXT3;
    case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT: return MT_DXT5;
    default: return 0;
    }
}

static void vgl_free_kb(unsigned *r, unsigned *v, unsigned *p) {
    *r = (unsigned)(vglMemFree(VGL_MEM_RAM) / 1024);
    *v = (unsigned)(vglMemFree(VGL_MEM_VRAM) / 1024);
    *p = (unsigned)(vglMemFree(VGL_MEM_PHYCONT) / 1024);
}

/* warband.c tex_upload, level 0 of a GL_TEXTURE_2D compressed upload (the loading thread). */
void menutex_note_upload(GLuint id, const char *name, GLenum fmt, int w, int h) {
    if (mt_on < 0) {
        mt_on = !port_flag("nomenuhd");
        sceClibPrintf("[menuhd] %s\n", mt_on ? "on: escape_menu, main_menu_nord at full size while on screen"
                                             : "off (nomenuhd): boot versions only");
    }
    for (int i = 0; i < MT_N; i++) {
        mt_t *t = &mt[i];
        int same = !strcasecmp(name, t->name);
        if (!same && t->id == id && id) { /* the id now holds another texture */
            sceClibPrintf("[menuhd] %s: id %u reused by %s, not followed any more\n", t->name, id, name);
            t->id = 0;
            t->hi = 0;
            continue;
        }
        if (!same || !mt_on)
            continue;
        t->boot_fmt = fmt;
        t->boot_w = w;
        t->boot_h = h;
        t->hi = 0;
        t->up_frame = vgl_framecount;
        __sync_synchronize();
        t->id = id;
        mt_any = 1;
        sceClibPrintf("[menuhd] note %s: id %u, %dx%d fmt %x at boot\n", t->name, id, w, h, fmt);
    }
}

/* gl_mt.c glDeleteTextures_mt (owner thread) */
void menutex_forget(GLuint id) {
    if (!mt_any || !id)
        return;
    for (int i = 0; i < MT_N; i++)
        if (mt[i].id == id) {
            sceClibPrintf("[menuhd] %s: id %u deleted, not followed any more\n", mt[i].name, id);
            mt[i].id = 0;
            mt[i].hi = 0;
        }
}

static void fail(mt_t *t, const char *why, int dead) {
    t->fails++;
    if (dead || t->fails >= 5)
        t->dead = 1;
    t->retry_t = sceKernelGetProcessTimeWide() + 10 * 1000000LL;
    sceClibPrintf("[menuhd] %s: up failed (%s)%s\n", t->name, why, t->dead ? ", stays at the boot size" : ", retry in 10 s");
}

static void put_lo(mt_t *t) {
    glCompressedTextureImage2D(t->id, 0, t->lo_fmt, t->lo_w, t->lo_h, 0, t->lo_size, t->lo);
    gl_mt_mip_forget(t->id);
    t->up_frame = vgl_framecount;
    t->hi = 0;
}

static void mt_up(mt_t *t) {
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    char path[96];
    sceClibSnprintf(path, sizeof(path), TEX_DIR "%s", t->name);
    uint32_t h[32], size = 0;
    if (vio_size(path, &size) < 0 || size < 128 || vio_pread_path(path, h, 128, 0) != 128) {
        fail(t, "not readable", 0);
        return;
    }
    int kind = h[21] == 0x31545844 ? MT_DXT1 : h[21] == 0x33545844 ? MT_DXT3 : h[21] == 0x35545844 ? MT_DXT5 : 0;
    int w = (int)h[4], hh = (int)h[3];
    if (h[0] != 0x20534444 || h[1] != 124 || !(h[20] & 4) || h[28] || !kind) {
        fail(t, "not a DXT1/3/5 2D DDS", 1);
        return;
    }
    if (kind != kind_of_fmt(t->boot_fmt)) {
        fail(t, "format differs from the boot upload", 1);
        return;
    }
    if (w < 16 || hh < 16 || w > HI_MAX || hh > HI_MAX || (w & 15) || (hh & 15)) {
        fail(t, "size", 1);
        return;
    }
    int bpb = kind == MT_DXT1 ? 8 : 16, nblk = (w / 4) * (hh / 4), level0 = nblk * bpb;
    if (128u + (uint32_t)level0 > size) {
        fail(t, "short file", 1);
        return;
    }
    unsigned fr, fv, fp;
    vgl_free_kb(&fr, &fv, &fp);
    if (fr + fv + fp < (unsigned)(level0 / 1024) + KEEP_KB) {
        t->retry_t = t0 + 10 * 1000000LL;
        sceClibPrintf("[menuhd] %s: up skipped, vgl free ram %u vram %u phy %u KB (needs %u + %u KB)\n", t->name, fr,
                      fv, fp, level0 / 1024, KEEP_KB);
        return;
    }
    uint8_t *buf = malloc(level0);
    if (!buf) {
        fail(t, "no RAM for the read", 0);
        return;
    }
    if (vio_pread_path(path, buf, level0, 128) != level0) {
        free(buf);
        fail(t, "read", 0);
        return;
    }
    SceInt64 t1 = sceKernelGetProcessTimeWide();
    mt_flip_level(buf, w, hh, kind);
    GLenum fmt = t->boot_fmt;
    int n = level0, opaque3 = 0;
    if (kind == MT_DXT3 && mt_dxt3_opaque(buf, nblk)) {
        n = mt_dxt3_to_dxt1(buf, nblk);
        fmt = t->boot_fmt == GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT3 ? GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1
                                                                : GL_COMPRESSED_RGBA_S3TC_DXT1_EXT;
        opaque3 = 1;
    }
    if (!t->lo) {
        int s = 0;
        while ((w >> s) > LO_MAX || (hh >> s) > LO_MAX)
            s++;
        int lw = w >> s, lh = hh >> s, cap = (lw / 4) * (lh / 4) * (kind_of_fmt(fmt) == MT_DXT1 ? 8 : 16);
        uint8_t *lo = s ? malloc(cap) : NULL;
        int got = lo ? dxt_downscale(plain_fmt(fmt), buf, w, hh, s, lo, cap) : 0;
        if (!got) {
            free(lo);
            free(buf);
            fail(t, s ? "no low copy" : "already small", s == 0);
            return;
        }
        t->lo = lo;
        t->lo_size = got;
        t->lo_w = lw;
        t->lo_h = lh;
        t->lo_fmt = fmt;
    }
    SceInt64 t2 = sceKernelGetProcessTimeWide();
    uint32_t oom0 = vgl_oom_events;
    glCompressedTextureImage2D(t->id, 0, fmt, w, hh, 0, n, buf);
    free(buf);
    gl_mt_mip_forget(t->id);
    t->up_frame = vgl_framecount;
    SceInt64 t3 = sceKernelGetProcessTimeWide();
    if (vgl_oom_events != oom0) { /* the id now points at vitaGL's 8x8 stand-in: put the copy back */
        put_lo(t);
        fail(t, "vitaGL out of memory, low copy back", 0);
        return;
    }
    t->hi = 1;
    t->ups++;
    t->hi_kb = n / 1024;
    vgl_free_kb(&fr, &fv, &fp);
    sceClibPrintf("[menuhd] up %s (#%u): %dx%d %s %u KB, low copy %dx%d %u KB; read %u ms, prep %u ms, upload %u ms;"
                  " vgl free ram %u vram %u phy %u KB\n",
                  t->name, t->ups, w, hh, opaque3 ? "DXT1 (from opaque DXT3)" : kind == MT_DXT1 ? "DXT1" : "DXT3/5",
                  n / 1024, t->lo_w, t->lo_h, t->lo_size / 1024, (unsigned)((t1 - t0) / 1000),
                  (unsigned)((t2 - t1) / 1000), (unsigned)((t3 - t2) / 1000), fr, fv, fp);
}

static void mt_down(mt_t *t, const char *why, uint32_t idle) {
    put_lo(t);
    t->downs++;
    unsigned fr, fv, fp;
    vgl_free_kb(&fr, &fv, &fp);
    sceClibPrintf("[menuhd] down %s (#%u, %s, %u frames not drawn): %dx%d %u KB (-%u KB); vgl free ram %u vram %u phy "
                  "%u KB (before the GPU lets the big one go)\n",
                  t->name, t->downs, why, idle, t->lo_w, t->lo_h, t->lo_size / 1024, t->hi_kb - t->lo_size / 1024, fr,
                  fv, fp);
}

/* gl_mt_gen.c eglSwapBuffers_mt: GL owner, right after the swap, inside the gl_mt section. */
void menutex_frame(void) {
    if (!mt_any)
        return;
    uint32_t fc = vgl_framecount;
    SceInt64 now = 0;
    for (int i = 0; i < MT_N; i++) {
        mt_t *t = &mt[i];
        GLuint id = t->id;
        if (!id || t->dead)
            continue;
        __sync_synchronize();
        uint32_t lf = vglTexLastFrame(id);
        int drawn = lf != NOT_USED && fc - lf <= 2;
        uint32_t idle = lf == NOT_USED ? fc - t->up_frame : fc - lf;
        int mission = memgov_in_mission && !t->menu_only;
        if (!t->hi) {
            if (!drawn || mission)
                continue;
            if (!now)
                now = sceKernelGetProcessTimeWide();
            if (now < t->retry_t)
                continue;
            mt_up(t);
            return; /* one upload per frame */
        }
        /* in a mission also main_menu_nord as soon as it is not drawn (a quick start from the menu) */
        if (mission || idle >= IDLE_FRAMES || (memgov_in_mission && !drawn)) {
            mt_down(t, memgov_in_mission ? "mission" : "idle", idle);
            return;
        }
    }
}
