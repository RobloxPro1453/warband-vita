/*
 * Copyright (C) 2021      Andy Nguyen
 * Copyright (C) 2022      Rinnegatamante
 * Copyright (C) 2022-2024 Volodymyr Atamanenko
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include "reimpl/io.h"
#include "devflag.h" /* release build: switch files */
#include "bootcuts.h"
#include "readahead.h"
#include "packstream.h"
#include "obbio.h" /* game files from the OBB files */
#include "saveasync.h" /* save paths wait for the background save (savefast_gate), queued calls */

#include <stdint.h>
#include <errno.h>
#include <psp2/kernel/clib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/unistd.h>
#include <stdlib.h>
#include <dirent.h>
#include <stdarg.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>

#ifdef USE_SCELIBC_IO
#include <libc_bridge/libc_bridge.h>
#endif

#include "utils/logger.h"
#include "utils/utils.h"

// Includes the following inline utilities:
// int oflags_musl_to_newlib(int flags);
// dirent64_bionic * dirent_newlib_to_bionic(struct dirent* dirent_newlib);
// void stat_newlib_to_bionic(struct stat * src, stat64_bionic * dst);
#include "reimpl/bits/_struct_converters.c"

/* Boot timing (read by bootload.c and perf_tick): card time spent in
 * fopen/stat/open/sceIoRead, and answers given from the folder listings
 * without touching the card. Racy-free adds; only differences are printed. */
io_stats_t io_stats;
#define IO_ADD(field, v) __sync_fetch_and_add(&io_stats.field, (uint32_t)(v))
static inline uint32_t io_us_since(SceInt64 t0) { return (uint32_t)(sceKernelGetProcessTimeWide() - t0); }

/* Listings (texset_init, read once before the engine runs): see below. */
enum { D_TEX, D_VTEX, D_VSND, D_VMUS, D_SND, D_PTEX, D_PRES, D_N };
static uint8_t dir_ok[D_N];
/* listthread: 1 while texset_init runs on its own thread; every listing/pack lookup
 * answers "unknown" (the card path) until it has finished. */
static volatile int texset_busy;
static int dir_listed(int d, const char *name);

/* a music track with no vmus/ file (the installer's music phase was skipped or is not
 * finished) plays app0:install/silence.wav (10 s of silence, vmus format), never the OBB's Ogg:
 * FMOD cannot stream that and decodes the whole track to PCM (~19 MB, out of memory). The engine
 * picks the next track when it ends. ux0:data/warband/oggmusic: the old fallback (the .ogg). */
#define MUS_SILENCE "app0:install/silence.wav"
static const char *mus_missing(const char *path, const char *name) {
    static int have = -1;
    static volatile uint32_t n_logged;
    if (have < 0) {
        SceIoStat st;
        have = !port_flag("oggmusic") && sceIoGetstat(MUS_SILENCE, &st) >= 0;
    }
    if (!have)
        return path;
    if (__sync_fetch_and_add(&n_logged, 1) < 8)
        sceClibPrintf("[io] music %s not converted yet: silence\n", name);
    return MUS_SILENCE;
}

/* Sound effects converted to 22 kHz mono IMA ADPCM (kept compressed by FMOD)
 * live in ux0:data/warband/vsnd/ under the original names; prefer them.     */
static const char *snd_redirect(const char *path, char *buf, size_t n) {
    /* Sound effects -> vsnd/, music -> vmus/ (IMA ADPCM WAV under the original names). */
    static int have_snd = -1, have_mus = -1;
    const char *dir;
    int *have, d;
    const char *p = strstr(path, "/main/Sounds/");
    if (p) {
        p += 13;
        dir = "ux0:data/warband/vsnd";
        have = &have_snd;
        d = D_VSND;
    } else if ((p = strstr(path, "/main/music/")) != NULL) {
        p += 12;
        dir = "ux0:data/warband/vmus";
        have = &have_mus;
        d = D_VMUS;
    } else
        return path;
    /* Listed folder: answer without a card lookup (names in sub folders still go to the card). */
    if (!texset_busy && dir_ok[d] && *p && !strchr(p, '/')) {
        if (!dir_listed(d, p))
            return d == D_VMUS ? mus_missing(path, p) : path;
        int len = snprintf(buf, n, "%s/%s", dir, p);
        if (len < 0 || (size_t)len >= n)
            return path;
        IO_ADD(list_hit, 1);
        return buf;
    }
    if (*have < 0) {
        struct stat st;
        *have = stat(dir, &st) == 0;
    }
    if (!*have)
        return d == D_VMUS && *p ? mus_missing(path, p) : path;
    snprintf(buf, n, "%s/%s", dir, p);
    struct stat st;
    if (stat(buf, &st) == 0)
        return buf;
    return d == D_VMUS && *p && !strchr(p, '/') ? mus_missing(path, p) : path;
}

/* Pre-shrunk textures (extras/scripts/make_vtex.py) live in
 * ux0:data/warband/vtex/ under the original names. One is used only if its
 * header is a plain DXT1/3/5 DDS, the file size matches its mip chain
 * exactly, and it is a strictly smaller version of the original in
 * main/Textures (same format and mip class, dims = original >> k, same chain
 * tail). Anything else (truncated copy, junk, stale file for a changed
 * original) falls back to main/Textures.                                    */
static int dds_hdr(const char *path, uint32_t h[32]) {
    /* the original may be in an OBB (vio_pread_path follows the same precedence as fopen) */
    int n = vio_pread_path(path, h, 128, 0);
    /* h[1] header size, h[2] flags, h[3] height, h[4] width, h[7] mips,
     * h[20] pf flags, h[21] fourcc, h[28] caps2 (cube/volume).           */
    return n == 128 && h[0] == 0x20534444 && h[1] == 124 && (h[20] & 4) && h[28] == 0;
}

static int vtex_ok(const char *path, const char *orig) {
    SceIoStat st;
    uint32_t h[32], o[32];
    if (sceIoGetstat(path, &st) < 0 || st.st_size < 128 || st.st_size > 64 * 1024 * 1024)
        return 0;
    if (!dds_hdr(path, h) || !dds_hdr(orig, o) || h[21] != o[21])
        return 0;
    uint32_t bpb = h[21] == 0x31545844 ? 8 : (h[21] == 0x33545844 || h[21] == 0x35545844) ? 16 : 0;
    uint32_t w = h[4], hh = h[3], mips = h[7] ? h[7] : 1;
    if (!bpb || w < 1 || w > 16384 || hh < 1 || hh > 16384 || mips > 16)
        return 0;
    /* Same rule as warband.c dds_levels(). */
    int mipped = (h[2] & 0x20000) && h[7] > 1, omipped = (o[2] & 0x20000) && o[7] > 1;
    if (mipped != omipped)
        return 0;
    uint32_t k = 1;
    while (k < 8 && ((o[4] >> k) != w || (o[3] >> k) != hh))
        k++;
    if (k >= 8 || (mipped && o[7] != h[7] + k))
        return 0;
    uint64_t sz = 128;
    for (uint32_t i = 0; i < mips; i++) {
        sz += (uint64_t)((w + 3) / 4) * ((hh + 3) / 4) * bpb;
        w = w > 1 ? w / 2 : 1;
        hh = hh > 1 ? hh / 2 : 1;
    }
    return (uint64_t)st.st_size == sz;
}

static uint64_t dxt_chain(uint32_t w, uint32_t h, uint32_t mips, uint32_t bpb) {
    uint64_t sz = 128;
    for (uint32_t i = 0; i < mips; i++) {
        sz += (uint64_t)((w + 3) / 4) * ((h + 3) / 4) * bpb;
        w = w > 1 ? w / 2 : 1;
        h = h > 1 ? h / 2 : 1;
    }
    return sz;
}

/* vtex_ok from the listings: only the vtex header is read (80-entry folder),
 * not the original's (700-entry folder). The vtex size must match its own
 * chain, and the listed original size must be the chain of the same format
 * at dims << k (k 1..7) with k more levels (or one level for no-mip files).
 * make_vtex.py keeps the format. 1 ok, 0 no, -1 undecided (use vtex_ok). */
static int vtex_ok_listed(const char *path, uint32_t vsize, uint32_t osize) {
    uint32_t h[32];
    if (!vsize || !osize || vsize < 128 || !dds_hdr(path, h))
        return -1;
    uint32_t bpb = h[21] == 0x31545844 ? 8 : (h[21] == 0x33545844 || h[21] == 0x35545844) ? 16 : 0;
    uint32_t w = h[4], hh = h[3], mips = h[7] ? h[7] : 1;
    if (!bpb || w < 1 || w > 16384 || hh < 1 || hh > 16384 || mips > 16)
        return 0;
    if (dxt_chain(w, hh, mips, bpb) != vsize)
        return 0;
    int mipped = (h[2] & 0x20000) && h[7] > 1;
    for (uint32_t k = 1; k < 8; k++)
        if ((w << k) <= 16384 && (hh << k) <= 16384 &&
            dxt_chain(w << k, hh << k, mipped ? mips + k : 1, bpb) == osize)
            return 1;
    return -1;
}

/* Vita button glyphs (extras/scripts/make_vglyph.py -> ux0:data/warband/vglyph/): same
 * format and size as the originals they replace. Turkish gets its own layout picture. */
const char *port_lang(void);
static const char *glyph_redirect(const char *name, const char *orig, char *buf, size_t n) {
    const char *file;
    if (!strcasecmp(name, "gamepad_buttons.dds"))
        file = "gamepad_buttons.dds";
    else if (!strcasecmp(name, "gamepad_layout.dds"))
        file = port_lang()[0] == 't' ? "gamepad_layout_tr.dds" : "gamepad_layout.dds";
    else if (!strcasecmp(name, "mouse_icon.dds"))
        file = "mouse_icon.dds";
    else
        return NULL;
    int len = snprintf(buf, n, "ux0:data/warband/vglyph/%s", file);
    if (len < 0 || (size_t)len >= n)
        return NULL;
    SceIoStat a;
    uint32_t h[32], o[32], osize;
    if (sceIoGetstat(buf, &a) < 0 || vio_size(orig, &osize) < 0 || a.st_size != (SceOff)osize)
        return NULL;
    if (!dds_hdr(buf, h) || !dds_hdr(orig, o) || h[21] != o[21] || h[3] != o[3] || h[4] != o[4])
        return NULL;
    return buf;
}

/* Listings of data folders, read once at start (texset_init, single thread,
 * before the engine runs; read-only afterwards). A failed lookup in the
 * 700-entry Textures folder costs ~75 ms on the card and the engine asks for
 * ~70 missing textures at boot; every vtex verdict needed 3 more card reads.
 * Sounds: every effect cost 3 stats + 1 open (redirect check, engine stat,
 * redirect check again), every texture 1 stat in patch/Modules/Native/Textures.
 * Names with a '/' (sub folders) are not covered and go to the card.        */
static const char *const dir_rel[D_N] = {
    "main/Textures", "vtex", "vsnd", "vmus", "main/Sounds",
    "patch/Modules/Native/Textures", "patch/Modules/Native/Resource",
};
#define TEXSET_N 4096
/* size[]: listed size in main/Textures and vtex for textures; in vsnd and main/Sounds for
 * sounds (names never overlap: .dds vs .ogg/.wav). pk: texpack.bin entry + 1, or
 * SPK_BIT | vsnd.pak entry + 1 (0 = not packed). */
#define SPK_BIT 0x8000
static struct texent { char *name; uint32_t size[2]; uint8_t in; int8_t vtex; uint16_t pk; } texset[TEXSET_N];
static volatile int texset_state; /* 0 not built, 1 building, 2 ready, 3 failed */

static uint32_t texset_hash(const char *s) {
    uint32_t h = 2166136261u;
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c >= 'A' && c <= 'Z') c += 32;
        h = (h ^ c) * 16777619u;
    }
    return h;
}

static struct texent *texset_find(const char *name, int add) {
    uint32_t i = texset_hash(name) & (TEXSET_N - 1);
    for (int k = 0; k < TEXSET_N; k++, i = (i + 1) & (TEXSET_N - 1)) {
        if (!texset[i].name) {
            if (!add)
                return NULL;
            texset[i].name = strdup(name);
            texset[i].vtex = -1;
            return texset[i].name ? &texset[i] : NULL;
        }
        if (!strcasecmp(texset[i].name, name))
            return &texset[i];
    }
    return NULL;
}

/* One listed name (texset_scan). The first source of a folder wins: a name the folder already has
 * keeps the size from that source (OBB and card listings are merged). */
struct scan_ctx { int d, n, full; };
static void scan_add(struct scan_ctx *c, const char *name, uint32_t size, int isdir) {
    /* Sub folders (main/Sounds/languages) count as present in the
     * listed_absent folders, so a stat of the folder itself still works. */
    if (c->full || (isdir && c->d < D_VSND))
        return;
    struct texent *t = texset_find(name, 1);
    if (!t) {
        c->full = 1;
        return;
    }
    if (t->in & (1u << c->d))
        return;
    t->in |= 1u << c->d;
    if (c->d == D_TEX || c->d == D_VTEX)
        t->size[c->d] = size;
    else if ((c->d == D_VSND || c->d == D_SND) && !isdir && !(t->in & ((1u << D_TEX) | (1u << D_VTEX))))
        t->size[c->d == D_VSND ? 0 : 1] = size; /* vsnd.pak stale check */
    c->n += !isdir;
}
static void scan_obb_cb(void *ctx, const char *name, uint32_t size, int isdir) { scan_add(ctx, name, size, isdir); }

/* 0 listed, -1 no such folder on the card */
static int scan_card(struct scan_ctx *c, const char *dir) {
    SceUID fd = sceIoDopen(dir);
    if (fd < 0)
        return -1;
    SceIoDirent e;
    while (!c->full && sceIoDread(fd, &e) > 0)
        scan_add(c, e.d_name, (uint32_t)e.d_stat.st_size, SCE_S_ISDIR(e.d_stat.st_mode));
    sceIoDclose(fd);
    return 0;
}

/* files + 1 when listed, -1 folder missing, 0 table full (listing unusable).
 * folders under main/ and patch/ are the union of the card folder and the OBB folder; the
 * source that wins for reads (obbio.c precedence) is listed first and gives the sizes. */
static int texset_scan(int d, int quiet) {
    char dir[96];
    snprintf(dir, sizeof(dir), "%s%s", DATA_PATH, dir_rel[d]);
    struct scan_ctx c = { d, 0, 0 };
    int first = obb_list_first(dir_rel[d]), no, nc, n1;
    if (first) {
        no = obb_list(dir_rel[d], scan_obb_cb, &c);
        n1 = c.n;
        nc = scan_card(&c, dir);
    } else {
        nc = scan_card(&c, dir);
        n1 = c.n;
        no = obb_list(dir_rel[d], scan_obb_cb, &c);
    }
    if (c.full)
        return 0;
    if (no < 0 && nc < 0)
        return -1;
    dir_ok[d] = 1;
    if (!quiet) {
        if (no < 0)
            sceClibPrintf("[tex] %s: %d files\n", dir, c.n);
        else
            sceClibPrintf("[tex] %s: %d files (%s %d first, %s +%d)\n", dir, c.n, first ? "obb" : "card", n1,
                          first ? "card" : "obb", c.n - n1);
    }
    return c.n + 1;
}

static void texpack_load(void);
static void sndpak_load(void);
static void hgpack_load(void);

/* Called once from main before the engine runs (single thread). */
void texset_init(void) {
    obb_build(); /* OBB index first (the listings below merge it); other threads wait for it */
    texset_state = 1;
    int t = texset_scan(D_TEX, 0), v = texset_scan(D_VTEX, 0);
    /* no vtex folder is fine, no Textures folder is not */
    texset_state = t > 0 && v != 0 ? 2 : 3;
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    int n[D_N];
    for (int d = D_VSND; d < D_N; d++)
        n[d] = texset_scan(d, 1);
    sceClibPrintf("[io] listings in %u ms: vsnd %d, vmus %d, main/Sounds %d, patch Textures %d, patch Resource %d "
                  "(-1 = none, 0 = failed)\n", io_us_since(t0) / 1000,
                  n[D_VSND] > 0 ? n[D_VSND] - 1 : n[D_VSND], n[D_VMUS] > 0 ? n[D_VMUS] - 1 : n[D_VMUS],
                  n[D_SND] > 0 ? n[D_SND] - 1 : n[D_SND], n[D_PTEX] > 0 ? n[D_PTEX] - 1 : n[D_PTEX],
                  n[D_PRES] > 0 ? n[D_PRES] - 1 : n[D_PRES]);
    texpack_load();
    sndpak_load();
    hgpack_load();
    boot_mark(BM_LISTS);
}

/* listthread (bootcuts.c): texset_init on a thread started from soloader_init_all, joined in
 * main() before the engine starts (ANativeActivity_onCreate), so it overlaps gl_init and the
 * splash. Nothing in between opens game files through the soloader paths; if anything does, it
 * takes the card path (texset_busy). */
static SceUID texset_tid = -1;
static int texset_thread(SceSize args, void *argp) {
    texset_init();
    __sync_synchronize();
    texset_busy = 0;
    return 0;
}
void texset_init_async(void) {
    texset_busy = 1;
    obb_prepare(); /* OBB lookups from other threads wait until the thread has built the index */
    __sync_synchronize();
    texset_tid = sceKernelCreateThread("texset", texset_thread, 0x40, 0x8000, 0, 0, NULL);
    if (texset_tid < 0 || sceKernelStartThread(texset_tid, 0, NULL) < 0) {
        sceClibPrintf("[io] listing thread failed (0x%08X), listing inline\n", texset_tid);
        if (texset_tid >= 0)
            sceKernelDeleteThread(texset_tid);
        texset_tid = -1;
        texset_init();
        texset_busy = 0;
    }
}
void texset_join(void) {
    if (texset_tid < 0)
        return;
    SceUInt timeout = 30 * 1000 * 1000;
    int r = sceKernelWaitThreadEnd(texset_tid, NULL, &timeout);
    if (r < 0)
        sceClibPrintf("[io] listing thread wait failed 0x%08X\n", r);
    else
        sceKernelDeleteThread(texset_tid);
    texset_tid = -1;
}

static int dir_listed(int d, const char *name) {
    struct texent *t = texset_find(name, 0);
    return t && (t->in & (1u << d));
}

/* 1 when a read-only access to DATA_PATH<listed folder>/<name> is known to
 * miss (sounds, music, the patch override folders). Only the exact prefix
 * counts; any other spelling goes to the card.                              */
static int listed_absent(const char *path) {
    static const size_t dl = sizeof(DATA_PATH) - 1;
    if (strncmp(path, DATA_PATH, dl))
        return 0;
    const char *r = path + dl;
    for (int d = D_VSND; d < D_N; d++) {
        size_t l = strlen(dir_rel[d]);
        if (texset_busy || !dir_ok[d] || strncmp(r, dir_rel[d], l) || r[l] != '/')
            continue;
        const char *name = r + l + 1;
        if (!*name || strchr(name, '/'))
            return 0;
        if (dir_listed(d, name))
            return 0;
        IO_ADD(list_miss, 1);
        return 1;
    }
    return 0;
}

static struct texent *texset_get(const char *path, const char **namep) {
    const char *p = strstr(path, "/main/Textures/");
    if (!p || texset_state != 2 || texset_busy)
        return NULL;
    p += 15;
    if (strchr(p, '/'))
        return NULL;
    if (namep)
        *namep = p;
    return texset_find(p, 0);
}

/* 1 when the path is a main/Textures file that is known not to exist. */
static int tex_missing(const char *path) {
    const char *name = NULL;
    struct texent *t = texset_get(path, &name);
    return name && (!t || !(t->in & (1u << D_TEX)));
}

int hiresgear_cap(void); /* hiresgear.c */

static const char *tex_redirect(const char *path, char *buf, size_t n) {
    static int have = -1;
    const char *p = strstr(path, "/main/Textures/");
    if (!p)
        return path;
    const char *g = glyph_redirect(p + 15, path, buf, n);
    if (g)
        return g;
    /* hiresgear sky: the vtex skybox copies are 256x128; with a cap above 256 (this
     * thread is inside a hiresgear d3dx call) read the 1024x512 original. Before the
     * cached t->vtex answer, which other threads and calls share. */
    if (!strncasecmp(p + 15, "skybox", 6) && hiresgear_cap() > 256)
        return path;
    const char *name = NULL;
    struct texent *t = texset_get(path, &name);
    if (name && (!t || !(t->in & (1u << D_VTEX))))
        return path; /* listing says there is no vtex copy */
    if (!name) {
        if (have < 0) {
            struct stat st;
            have = stat("ux0:data/warband/vtex", &st) == 0;
        }
        if (!have)
            return path;
    }
    int len = snprintf(buf, n, "ux0:data/warband/vtex/%s", p + 15);
    if (len < 0 || (size_t)len >= n)
        return path;
    if (t) {
        if (t->vtex < 0) {
            int ok = vtex_ok_listed(buf, t->size[D_VTEX], t->size[D_TEX]);
            if (ok < 0)
                ok = vtex_ok(buf, path);
            else
                IO_ADD(vtex_listed, 1);
            t->vtex = ok ? 1 : 0; /* same answer from any thread */
        }
        return t->vtex ? buf : path;
    }
    return vtex_ok(buf, path) ? buf : path;
}

/* The engine builds some paths with Windows separators ("%s%s\\sg%d%d.sav",
 * "Sounds\\Voiceovers\\..."): turn them into '/'. */
const char *fix_path(const char *path, char *buf, size_t n) {
    if (!path || !strchr(path, '\\'))
        return path;
    size_t i = 0;
    for (; path[i] && i + 1 < n; i++)
        buf[i] = path[i] == '\\' ? '/' : path[i];
    buf[i] = 0;
    return buf;
}

/* ------------------------------------------------------------------------ */
/* Packs: texpack.bin (make_texpack.py, served by texpack.c's          */
/* load_from_file hook) and vsnd.pak (make_sndpack.py, served here). Each    */
/* replaces hundreds of name lookups in large card folders (16-38 ms each)   */
/* with one sceIoPread on an fd opened once. An entry is used only if the    */
/* folder listing shows the same file with the same size as when the pack    */
/* was built; everything else goes to the card exactly as before. Resident:  */
/* 16 B per texture, 12 B per sound, two fds.                                */
/* ------------------------------------------------------------------------ */
static SceUID tpk_fd = -1, spk_fd = -1;
static uint32_t tpk_end, spk_lo, spk_hi; /* streams: pack file size; vsnd.pak entry byte range */
static texpack_ent_t *tpk_ent;
static struct spk_ent { uint32_t off, size, src; } *spk_ent;

/* Header: magic, version 1, count, entry size, index offset 32, data offset, total size, 0.
 * Returns the index (malloc, caller frees) or NULL. */
static uint8_t *pack_index(SceUID fd, const char *magic, uint32_t ent_size, uint32_t *count, SceOff *end) {
    uint32_t h[8];
    *end = sceIoLseek(fd, 0, SCE_SEEK_END);
    if (*end < 32 || sceIoPread(fd, h, 32, 0) != 32 || memcmp(h, magic, 4) || h[1] != 1 || h[3] != ent_size ||
        h[4] != 32 || (SceOff)h[6] != *end || !h[2] || h[2] >= 0x7FFF)
        return NULL;
    uint32_t len = h[2] * ent_size;
    if ((SceOff)(32 + len) > *end)
        return NULL;
    uint8_t *ix = malloc(len);
    if (ix && sceIoPread(fd, ix, len, 32) != (int)len) {
        free(ix);
        ix = NULL;
    }
    if (ix)
        *count = h[2];
    return ix;
}

static void texpack_load(void) {
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    SceUID fd = sceIoOpen(DATA_PATH "texpack.bin", SCE_O_RDONLY, 0);
    if (fd < 0) {
        sceClibPrintf("[pack] texpack.bin: none, textures from main/Textures\n");
        return;
    }
    uint32_t n = 0, used = 0, stale = 0, unlisted = 0, bad = 0;
    SceOff end = 0;
    uint8_t *ix = texset_state == 2 ? pack_index(fd, "WBTP", 80, &n, &end) : NULL;
    if (ix)
        tpk_ent = malloc(n * sizeof(*tpk_ent));
    for (uint32_t i = 0; tpk_ent && i < n; i++) {
        const uint8_t *e = ix + i * 80;
        char name[57];
        uint32_t v[6]; /* original size, source size, tail offset, pack offset, stored length, flags */
        memcpy(name, e, 56);
        name[56] = 0;
        memcpy(v, e + 56, sizeof(v));
        struct texent *t = name[0] ? texset_find(name, 0) : NULL;
        if (!t || !(t->in & (1u << D_TEX))) {
            unlisted++;
            continue;
        }
        if (t->size[D_TEX] != v[0]) {
            stale++;
            continue;
        }
        if (t->pk || v[1] < 128 || v[2] < 128 || v[2] > v[1] || v[4] != 128 + v[1] - v[2] ||
            (SceOff)v[3] + v[4] > end) {
            bad++;
            continue;
        }
        tpk_ent[used] = (texpack_ent_t){ v[1], v[2], v[3], v[4] };
        t->pk = (uint16_t)++used;
    }
    free(ix);
    if (used) {
        tpk_fd = fd;
        tpk_end = (uint32_t)end;
    } else {
        free(tpk_ent);
        tpk_ent = NULL;
        sceIoClose(fd);
    }
    sceClibPrintf("[pack] texpack.bin: %s, %u entries, %u used, %u stale (size differs), %u not listed, %u bad, %u ms\n",
                  ix ? "ok" : "unusable", n, used, stale, unlisted, bad, io_us_since(t0) / 1000);
}

static void sndpak_load(void) {
#ifdef USE_SCELIBC_IO
    return; /* sndpak_open makes newlib fmemopen FILEs; the bridge's stdio cannot read them */
#endif
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    SceUID fd = sceIoOpen(DATA_PATH "vsnd.pak", SCE_O_RDONLY, 0);
    if (fd < 0) {
        sceClibPrintf("[pack] vsnd.pak: none, sounds from vsnd/ and main/Sounds\n");
        return;
    }
    uint32_t n = 0, used = 0, stale = 0, unlisted = 0, bad = 0;
    SceOff end = 0;
    /* snd_redirect answers from the vsnd listing only when it exists. */
    uint8_t *ix = dir_ok[D_VSND] && dir_ok[D_SND] ? pack_index(fd, "WBSP", 64, &n, &end) : NULL;
    if (ix)
        spk_ent = malloc(n * sizeof(*spk_ent));
    for (uint32_t i = 0; spk_ent && i < n; i++) {
        const uint8_t *e = ix + i * 64;
        char name[49];
        uint32_t v[4]; /* source (0 vsnd, 1 main/Sounds), size, offset, 0 */
        memcpy(name, e, 48);
        name[48] = 0;
        memcpy(v, e + 48, sizeof(v));
        struct texent *t = name[0] ? texset_find(name, 0) : NULL;
        int in_v = t && (t->in & (1u << D_VSND)), in_s = t && (t->in & (1u << D_SND));
        /* The file today's path reads: vsnd/<name> if listed there, else main/Sounds/<name>. */
        if (!t || (v[0] == 0 ? !in_v : (in_v || !in_s)) || (t->in & ((1u << D_TEX) | (1u << D_VTEX)))) {
            unlisted++;
            continue;
        }
        if (t->size[v[0] ? 1 : 0] != v[1]) {
            stale++;
            continue;
        }
        if (t->pk || v[0] > 1 || !v[1] || (SceOff)v[2] + v[1] > end) {
            bad++;
            continue;
        }
        spk_ent[used] = (struct spk_ent){ v[2], v[1], v[0] };
        t->pk = (uint16_t)(SPK_BIT | ++used);
        if (!spk_hi || v[2] < spk_lo)
            spk_lo = v[2];
        if (v[2] + v[1] > spk_hi)
            spk_hi = v[2] + v[1];
    }
    free(ix);
    if (used) {
        spk_fd = fd;
    } else {
        free(spk_ent);
        spk_ent = NULL;
        sceIoClose(fd);
    }
    sceClibPrintf("[pack] vsnd.pak: %s, %u entries, %u used, %u stale (size differs), %u not listed, %u bad, %u ms\n",
                  ix ? "ok" : "unusable", n, used, stale, unlisted, bad, io_us_since(t0) / 1000);
}

int texpack_lookup(const char *path, texpack_ent_t *e, int *fd) {
    char pbuf[256];
    if (tpk_fd < 0 || !path || texset_state != 2 || texset_busy)
        return 0;
    path = fix_path(path, pbuf, sizeof(pbuf));
    const char *p = strstr(path, "/main/Textures/");
    if (!p)
        return 0;
    p += 15;
    /* glyph_redirect's names go the usual way (vglyph/ copies). */
    if (!*p || strchr(p, '/') || !strcasecmp(p, "gamepad_buttons.dds") || !strcasecmp(p, "gamepad_layout.dds") ||
        !strcasecmp(p, "mouse_icon.dds"))
        return 0;
    struct texent *t = texset_find(p, 0);
    if (!t || !(t->in & (1u << D_TEX)))
        return -1; /* not in main/Textures: fopen answers ENOENT from the listing, no card access */
    if (!t->pk || (t->pk & SPK_BIT))
        return 0;
    *e = tpk_ent[t->pk - 1];
    *fd = tpk_fd;
    return 1;
}

/* Pack streams (packstream.c): texpack.bin and vsnd.pak read ahead in file order during boot. */
static pstream *volatile spk_ps;

int texpack_fd(uint32_t *end) {
    if (tpk_fd < 0 || texset_state != 2 || texset_busy)
        return -1;
    *end = tpk_end;
    return tpk_fd;
}

/* ------------------------------------------------------------------------ */
/* hgpack.bin (extras/scripts/make_hgpack.py): the hiresgear flora512    */
/* and sky textures (cap 512) as hires_partial / the engine's loader read    */
/* them from the card without the pack, one file, read in order on a stream */
/* thread from the end of boot state 2 (hgstream). Served by texpack.c       */
/* (hgpack_serve). An entry is used only if the listings show the sizes it  */
/* was built from, the cap matches and tex_redirect picks the same folder.  */
/* Off: ux0:data/warband/noboot_hgpack, or no hgpack.bin.                    */
/* ------------------------------------------------------------------------ */
#define HGP_MAX 32
_Static_assert(sizeof(hgpack_ent_t) == 64, "hgpack.bin entry");
static SceUID hgp_fd = -1;
static uint32_t hgp_end, hgp_n;
static hgpack_ent_t hgp_ent[HGP_MAX];
static pstream *volatile hgp_ps;
volatile uint32_t hgp_stale; /* entries refused at load (listing sizes differ, not listed, bad) */

static void hgpack_load(void) {
    if (!bc_hgpack) {
        sceClibPrintf("[pack] hgpack.bin: off (noboot_hgpack)\n");
        return;
    }
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    SceUID fd = sceIoOpen(DATA_PATH "hgpack.bin", SCE_O_RDONLY, 0);
    if (fd < 0) {
        sceClibPrintf("[pack] hgpack.bin: none, flora512/sky textures from the card (C31 path)\n");
        return;
    }
    uint32_t n = 0, stale = 0, unlisted = 0, bad = 0;
    SceOff end = 0;
    uint8_t *ix = texset_state == 2 ? pack_index(fd, "WBHG", 64, &n, &end) : NULL;
    for (uint32_t i = 0; ix && i < n; i++) {
        hgpack_ent_t e;
        memcpy(&e, ix + i * 64, 64);
        e.name[sizeof(e.name) - 1] = 0;
        struct texent *t = e.name[0] ? texset_find(e.name, 0) : NULL;
        int vt = e.flags & 1;
        if (!t || !(t->in & (1u << D_TEX)) || (vt && !(t->in & (1u << D_VTEX)))) {
            unlisted++;
            continue;
        }
        if (t->size[D_TEX] != e.orig || (vt ? t->size[D_VTEX] : t->size[D_TEX]) != e.src) {
            stale++;
            continue;
        }
        int whole = (e.flags & 2) != 0, scaled = (e.flags & 4) != 0; /* scaled: downscaled on the host */
        if (hgp_n >= HGP_MAX || e.src < 128 || e.tail < 128 || e.tail > e.src || e.cap < 256 || e.cap > 4096 ||
            (scaled ? !whole || e.len < 128 + 8 || e.len >= e.src : e.len != (whole ? e.src : 128 + e.src - e.tail)) ||
            (whole && e.tail != 128) || (SceOff)e.off + e.len > end) {
            bad++;
            continue;
        }
        hgp_ent[hgp_n++] = e;
    }
    free(ix);
    hgp_stale = stale + unlisted + bad;
    if (hgp_n) {
        hgp_fd = fd;
        hgp_end = (uint32_t)end;
    } else
        sceIoClose(fd);
    sceClibPrintf("[pack] hgpack.bin: %s, %u entries, %u used, %u stale (size differs), %u not listed, %u bad, %u ms\n",
                  ix ? "ok" : "unusable", n, hgp_n, stale, unlisted, bad, io_us_since(t0) / 1000);
}

/* texpack.c, inside a hiresgear d3dx call with cap > 256 (this thread): 1 and *e when the
 * engine path is served from hgpack.bin; 0 not packed; -1 cap differs; -2 the folder
 * tex_redirect picks today is not the entry's source. */
int hgpack_lookup(const char *path, int cap, hgpack_ent_t *e) {
    char pbuf[256], tbuf[256];
    if (hgp_fd < 0 || !path || texset_state != 2 || texset_busy)
        return 0;
    path = fix_path(path, pbuf, sizeof(pbuf));
    const char *p = strstr(path, "/main/Textures/");
    if (!p || !p[15] || strchr(p + 15, '/'))
        return 0;
    p += 15;
    const hgpack_ent_t *f = NULL;
    for (uint32_t i = 0; i < hgp_n && !f; i++)
        if (!strcasecmp(hgp_ent[i].name, p))
            f = &hgp_ent[i];
    if (!f)
        return 0;
    if ((int)f->cap != cap)
        return -1;
    /* What fopen_warband opens today (vtex copy or the original); answers from the listing
     * and the cached vtex verdict, as that open would. */
    const char *r = tex_redirect(path, tbuf, sizeof(tbuf));
    int vt = r != path && strstr(r, "/vtex/") != NULL;
    if (vt != (int)(f->flags & 1))
        return -2;
    *e = *f;
    return 1;
}

/* dst gets the entry's stored bytes: from the stream if it has them, else one pread. */
int hgpack_read(const hgpack_ent_t *e, void *dst, int *from_stream) {
    *from_stream = ps_read(hgp_ps, dst, e->off, e->len);
    if (*from_stream)
        return 1;
    return hgp_fd >= 0 && sceIoPread(hgp_fd, dst, e->len, e->off) == (int)e->len;
}

int hiresgear_name_cap(const char *name); /* hiresgear.c: the cap a d3dx call for this name gets */

/* bootload.c, with texstream_start (state 2 done): only the entries hiresgear will ask for
 * (nohg_sky / nohg_flora512 / hiresgear off leave theirs out of the range). */
void hgstream_start(void) {
    uint32_t lo = 0, hi = 0;
    unsigned k = 0;
    if (hgp_fd < 0 || hgp_ps || texset_busy)
        return;
    for (uint32_t i = 0; i < hgp_n; i++) {
        if (hiresgear_name_cap(hgp_ent[i].name) != (int)hgp_ent[i].cap)
            continue;
        if (!k++ || hgp_ent[i].off < lo)
            lo = hgp_ent[i].off;
        if (hgp_ent[i].off + hgp_ent[i].len > hi)
            hi = hgp_ent[i].off + hgp_ent[i].len;
    }
    if (!k) {
        sceClibPrintf("[ps] hgstream: not started (no entry wanted: hiresgear off or nohg_flora512 + nohg_sky)\n");
        return;
    }
    sceClibPrintf("[ps] hgstream: %u of %u entries wanted\n", k, hgp_n);
    hgp_ps = ps_start(2, "hgstream", hgp_fd, lo, hi, 4u << 20, 256u << 10);
}

void hgstream_stop(const char *why) {
    ps_stop(hgp_ps, why); /* no-op if never started or already stopped */
}

/* bootload.c: start of do_load state 6 (sounds.txt is its first file; the sounds come in pack order). */
void sndstream_start(void) {
    if (!bc_sndstream || spk_fd < 0 || texset_busy || spk_hi <= spk_lo)
        return;
    spk_ps = ps_start(1, "sndstream", spk_fd, spk_lo, spk_hi, 8u << 20, 256u << 10);
}

void sndstream_stop(const char *why) {
    pstream *s = spk_ps;
    ps_stop(s, why); /* the struct stays valid (static): a sndpak_open racing this sees "stopped" */
}

/* vsnd.pak entry for a path after snd_redirect: DATA_PATH "vsnd/<name>" or
 * DATA_PATH "main/Sounds/<name>" exactly (other spellings go to the card). */
static const struct spk_ent *sndpak_find(const char *path) {
    static const char vs[] = DATA_PATH "vsnd/", ms[] = DATA_PATH "main/Sounds/";
    uint32_t src;
    const char *name;
    if (spk_fd < 0 || !path || texset_busy)
        return NULL;
    if (!strncmp(path, vs, sizeof(vs) - 1)) {
        name = path + sizeof(vs) - 1;
        src = 0;
    } else if (!strncmp(path, ms, sizeof(ms) - 1)) {
        name = path + sizeof(ms) - 1;
        src = 1;
    } else
        return NULL;
    if (!*name || strchr(name, '/'))
        return NULL;
    struct texent *t = texset_find(name, 0);
    if (!t || !(t->pk & SPK_BIT))
        return NULL;
    const struct spk_ent *e = &spk_ent[(t->pk & ~SPK_BIT) - 1];
    return e->src == src ? e : NULL;
}

/* An open sound from the pak: an fmemopen FILE over a malloc'd copy, freed at fclose. */
#define SPK_SLOTS 16
static struct { FILE *volatile f; void *buf; } spk_slot[SPK_SLOTS];
static volatile int spk_open_n;

static FILE *sndpak_open(const struct spk_ent *e) {
    int i;
    for (i = 0; i < SPK_SLOTS; i++)
        if (!spk_slot[i].f && __sync_bool_compare_and_swap(&spk_slot[i].f, NULL, (FILE *)1))
            break;
    if (i == SPK_SLOTS)
        return NULL;
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    void *buf = malloc(e->size);
    /* sndstream: the bytes from the boot's vsnd.pak read-ahead when it has them */
    int r = !buf ? -1 : ps_read(spk_ps, buf, e->off, e->size) ? (int)e->size : sceIoPread(spk_fd, buf, e->size, e->off);
    IO_ADD(us_spk, io_us_since(t0));
    FILE *f = r == (int)e->size ? fmemopen(buf, e->size, "rb") : NULL;
    if (!f) {
        static int logged;
        if (!logged++)
            sceClibPrintf("[pack] vsnd.pak read failed (0x%08X), sounds from the card\n", r);
        free(buf);
        spk_slot[i].f = NULL;
        return NULL;
    }
    setvbuf(f, NULL, _IONBF, 0);
    spk_slot[i].buf = buf;
    __sync_synchronize();
    spk_slot[i].f = f;
    __sync_fetch_and_add(&spk_open_n, 1);
    IO_ADD(n_spk, 1);
    IO_ADD(b_spk, e->size);
    return f;
}

/* Before fclose: the pak copy behind f, if any (freed after fclose). */
static void *sndpak_take(FILE *f) {
    if (!spk_open_n)
        return NULL;
    for (int i = 0; i < SPK_SLOTS; i++)
        if (spk_slot[i].f == f) {
            void *buf = spk_slot[i].buf;
            spk_slot[i].buf = NULL;
            __sync_synchronize();
            spk_slot[i].f = NULL;
            __sync_fetch_and_sub(&spk_open_n, 1);
            return buf;
        }
    return NULL;
}

int access_soloader(const char *path, int mode) { char b[256]; savefast_gate(path, "access"); return access(fix_path(path, b, sizeof(b)), mode); }
int lstat_soloader(const char *path, struct stat *st) { char b[256]; savefast_gate(path, "lstat"); return lstat(fix_path(path, b, sizeof(b)), st); }
int mkdir_soloader(const char *path, mode_t mode) {
    char b[256];
    savefast_gate(path, "mkdir");
    const char *p = fix_path(path, b, sizeof(b));
    /* "/ux0:data/..." : newlib mkdir does not strip the leading slash before a device name */
    const char *c = strchr(p, ':'), *sl = strchr(p + 1, '/');
    if (p[0] == '/' && c && (!sl || c < sl))
        p++;
    return mkdir(p, mode);
}
static int is_engine_backup(const char *p);
static void bak_wait(const char *why);
extern volatile int port_in_save;
extern volatile uint32_t sv_rename_us, sv_rename_n;
int remove_soloader(const char *path) {
    char b[256];
    const char *p = fix_path(path, b, sizeof(b));
    int qr;
    if (sv_state && savefast_queue(SA_OP_REMOVE, p, NULL, &qr))
        return qr; /* inside a captured save, run by the background job in this order */
    savefast_gate(p, "remove");
    uint32_t t0 = sceKernelGetProcessTimeLow();
    if (is_engine_backup(p))
        bak_wait("remove");
    int r = remove(p);
    if (port_in_save) {
        sv_rename_us += sceKernelGetProcessTimeLow() - t0;
        sv_rename_n++;
    }
    return r;
}
int rmdir_soloader(const char *path) { char b[256]; savefast_gate(path, "rmdir"); return rmdir(fix_path(path, b, sizeof(b))); }
int unlink_soloader(const char *path) {
    char b[256];
    const char *p = fix_path(path, b, sizeof(b));
    savefast_gate(p, "unlink");
    if (is_engine_backup(p))
        bak_wait("unlink");
    return unlink(p);
}
/* Save backup. save_current_game (0x260014) writes new_game.sav, checks it, removes
 * last_savegame_backup.sav, renames sgNN.sav -> last_savegame_backup.sav, then new_game.sav ->
 * sgNN.sav. The engine never opens sgNN.sav for writing. Before the first rename, sgNN.sav is
 * copied to sgNN.sav.bak (one generation per slot; through sgNN.sav.bak.tmp, so a failed copy
 * leaves the previous .bak). The engine's own backup file and renames are unchanged. The engine
 * finds saves by fixed name (sg%d%d.sav, no folder listing), so .bak files are never offered as
 * saves. Off switch: ux0:data/warband/nosavebak. */
static int ends_with_ci(const char *s, const char *suf);
static int is_slot_save(const char *p) {
    const char *b = strrchr(p, '/');
    b = b ? b + 1 : p;
    size_t n = strlen(b);
    return n >= 7 && !strncasecmp(b, "sg", 2) && !strcasecmp(b + n - 4, ".sav") && b[2] >= '0' && b[2] <= '9';
}

/* src: file to read (the slot save, or last_savegame_backup.sav holding the same bytes after the
 * engine's rename); slot: the slot save path the .bak is named after. */
static void save_backup_copy(const char *src, const char *slot, const char *how) {
    SceIoStat st;
    if (sceIoGetstat(src, &st) < 0 || st.st_size <= 0)
        return;
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    char bak[272], tmp[280];
    const char *b = strrchr(slot, '/');
    b = b ? b + 1 : slot;
    if (snprintf(bak, sizeof(bak), "%s.bak", slot) >= (int)sizeof(bak) ||
        snprintf(tmp, sizeof(tmp), "%s.bak.tmp", slot) >= (int)sizeof(tmp))
        return;
    size_t bs = 256 * 1024;
    char *buf = malloc(bs);
    if (!buf) {
        bs = 32 * 1024;
        buf = malloc(bs);
    }
    int nomem = !buf;
    SceUID in = buf ? sceIoOpen(src, SCE_O_RDONLY, 0) : -1;
    SceUID out = in >= 0 ? sceIoOpen(tmp, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777) : -1;
    SceOff total = 0;
    int ok = out >= 0;
    while (ok) {
        int r = sceIoRead(in, buf, bs);
        if (r <= 0) {
            ok = r == 0;
            break;
        }
        ok = sceIoWrite(out, buf, r) == r;
        total += r;
    }
    if (out >= 0)
        sceIoClose(out);
    if (in >= 0)
        sceIoClose(in);
    free(buf);
    ok = ok && total == st.st_size;
    int kept_tmp = 0;
    if (ok) {
        sceIoRemove(bak);
        if (sceIoRename(tmp, bak) < 0)
            kept_tmp = 1; /* the old .bak is gone already: the complete copy stays as .bak.tmp */
    } else if (out >= 0)
        sceIoRemove(tmp);
    uint32_t ms = io_us_since(t0) / 1000;
    if (kept_tmp)
        sceClibPrintf("[save] backup %s -> %s.bak.tmp %u KB in %u ms (rename to .bak failed)\n", b, b,
                      (unsigned)(total >> 10), ms);
    else if (ok)
        sceClibPrintf("[save] backup %s -> %s.bak %u KB in %u ms (%s)\n", b, b, (unsigned)(total >> 10), ms, how);
    else
        sceClibPrintf("[save] backup %s FAILED after %u ms (%s, %u of %u KB), save goes on\n", b, ms,
                      nomem ? "no memory" : in < 0 ? "open" : out < 0 ? "create" : "copy",
                      (unsigned)(total >> 10), (unsigned)(st.st_size >> 10));
}

/* savefast.c (off with nosavefast): the copy runs on a low priority thread after the engine's
 * rename sgNN.sav -> last_savegame_backup.sav, reading last_savegame_backup.sav (the same bytes).
 * The engine's next remove or rename of last_savegame_backup.sav waits for the copy to finish. */
extern int savefast_on;
extern volatile int port_in_save;
extern volatile uint32_t sv_rename_us, sv_rename_n;
static volatile int bak_busy;
static char bak_src[256], bak_slot[256];
static int bak_thread(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    save_backup_copy(bak_src, bak_slot, "background thread");
    __sync_synchronize();
    bak_busy = 0;
    return sceKernelExitDeleteThread(0);
}
static void bak_wait(const char *why) {
    if (!bak_busy)
        return;
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    while (bak_busy)
        sceKernelDelayThread(2000);
    sceClibPrintf("[save] waited %u ms for the backup copy (%s)\n", (unsigned)(io_us_since(t0) / 1000), why);
}
static int is_engine_backup(const char *p) {
    return p && ends_with_ci(p, "/last_savegame_backup.sav");
}

int rename_soloader(const char *a, const char *b2) {
    char x[256], y[256];
    const char *from = fix_path(a, x, sizeof(x)), *to = fix_path(b2, y, sizeof(y));
    int qr;
    if (from && to && sv_state && savefast_queue(SA_OP_RENAME, from, to, &qr))
        return qr; /* inside a captured save, run by the background job in this order */
    savefast_gate(from, "rename");
    savefast_gate(to, "rename");
    uint32_t t0 = sceKernelGetProcessTimeLow();
    int bg = 0;
    if (is_engine_backup(from) || is_engine_backup(to))
        bak_wait("rename");
    if (from && to && is_engine_backup(to) && is_slot_save(from) && port_flag("savebak")) {
        if (savefast_on && strlen(to) < sizeof(bak_src) && strlen(from) < sizeof(bak_slot))
            bg = 1;
        else
            save_backup_copy(from, from, "game thread");
    }
    int r = rename(from, to);
    if (bg && r == 0) {
        strcpy(bak_src, to);
        strcpy(bak_slot, from);
        bak_busy = 1;
        __sync_synchronize();
        SceUID th = sceKernelCreateThread("savebak", bak_thread, 165, 0x4000, 0, 0, NULL);
        /* review: 165 as readahead/packstream; 0x10000100 + 60 was outside the relative range (-32..+31) */
        if (th < 0 || sceKernelStartThread(th, 0, NULL) < 0) {
            if (th >= 0)
                sceKernelDeleteThread(th);
            bak_busy = 0;
            save_backup_copy(bak_src, bak_slot, "game thread, no thread");
        }
    }
    if (port_in_save) {
        sv_rename_us += sceKernelGetProcessTimeLow() - t0;
        sv_rename_n++;
    }
    return r;
}

/* source/vtext.c: language csvs -> merged copies with Vita button names. */
const char *vtext_redirect(const char *path, char *buf, size_t n);

static int ends_with_ci(const char *s, const char *suf) {
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && !strcasecmp(s + a - b, suf);
}

/* .brf opens: open time and size of each (one table entry per open FILE). */
#define BRF_SLOTS 8
static struct { FILE *volatile f; SceInt64 t0; uint32_t open_us; char name[48]; } brf_slot[BRF_SLOTS];
static volatile int brf_open_n;

static void brf_track(FILE *f, const char *path, SceInt64 t0) {
    for (int i = 0; i < BRF_SLOTS; i++)
        if (!brf_slot[i].f && __sync_bool_compare_and_swap(&brf_slot[i].f, NULL, f)) {
            const char *b = strrchr(path, '/');
            strncpy(brf_slot[i].name, b ? b + 1 : path, sizeof(brf_slot[i].name) - 1);
            brf_slot[i].name[sizeof(brf_slot[i].name) - 1] = 0;
            brf_slot[i].t0 = t0;
            brf_slot[i].open_us = io_us_since(t0);
            __sync_fetch_and_add(&brf_open_n, 1);
            return;
        }
}

/* Before fclose: the engine reads a .brf whole (rgl_file_size + one fread),
 * so open-to-close is the card time for the file and ftell is its size.   */
static void brf_close(FILE *f) {
    if (!brf_open_n)
        return;
    for (int i = 0; i < BRF_SLOTS; i++)
        if (brf_slot[i].f == f) {
            long size = ftell(f);
            uint32_t total = io_us_since(brf_slot[i].t0);
            IO_ADD(n_brf, 1);
            IO_ADD(us_brf, total);
            IO_ADD(us_brf_open, brf_slot[i].open_us);
            if (size > 0)
                IO_ADD(b_brf, size);
            if (size >= 2 * 1024 * 1024)
                sceClibPrintf("[brf] %s %ld KB open %u ms total %u ms (%u KB/s)\n", brf_slot[i].name, size >> 10,
                              brf_slot[i].open_us / 1000, total / 1000,
                              total ? (unsigned)((uint64_t)size * 1000000 / 1024 / total) : 0);
            __sync_fetch_and_sub(&brf_open_n, 1);
            brf_slot[i].f = NULL;
            return;
        }
}

static FILE *fopen_impl(const char * filename, const char * mode, SceInt64 t0) {
    char sbuf[256], pbuf[256], tbuf[256], vbuf[256];
    int ro = mode && !strpbrk(mode, "wa+");
    filename = fix_path(filename, pbuf, sizeof(pbuf));
    filename = snd_redirect(filename, sbuf, sizeof(sbuf));
    if (ro)
        filename = vtext_redirect(filename, vbuf, sizeof(vbuf));
    if (ro) {
        if (tex_missing(filename)) {
            /* ~45 of these at boot; a log line costs ~11 ms on the card. */
            uint32_t n = __sync_add_and_fetch(&io_stats.n_tex_missing, 1);
            if (n <= 4 || (n & 63) == 0)
                l_warn("fopen(%s, %s): missing (listing), %u so far", filename, mode, n);
            errno = ENOENT;
            return NULL;
        }
        if (listed_absent(filename)) {
            errno = ENOENT;
            return NULL;
        }
        const struct spk_ent *se = sndpak_find(filename);
        if (se) {
            FILE *f = sndpak_open(se);
            if (f)
                return f;
        }
        filename = tex_redirect(filename, tbuf, sizeof(tbuf));
    }
    if (strcmp(filename, "/proc/cpuinfo") == 0) {
        return fopen_soloader("app0:/cpuinfo", mode);
    } else if (strcmp(filename, "/proc/meminfo") == 0) {
        return fopen_soloader("app0:/meminfo", mode);
    }

#ifdef USE_SCELIBC_IO
    FILE* ret = sceLibcBridge_fopen(filename, mode);
#else
    /* main/ and patch/ read-only opens may be served from an OBB (vio_fopen: precedence,
     * writes untouched) */
    FILE* ret = vio_fopen(filename, mode);
#endif

    /* FMOD reads music through stdio in small chunks: one 128 KB buffer per track
     * turns thousands of card reads into a few dozen. */
    if (ret && (strstr(filename, "/vmus/") || strstr(filename, "/music/")))
        setvbuf(ret, NULL, _IOFBF, 128 * 1024);
#ifndef USE_SCELIBC_IO
    /* newlib's default buffer is 1 KB: a 6 MB .brf took 6000 card reads.
     * .brf: the engine reads the whole file with one fread (rglString::read_file
     * after rgl_file_size, ftell/fseek only), so no buffer: one sceIoRead.
     * Text, savegame, scene and sound files: 64 KB (fgets and single-value
     * freads need a buffer; freed at fclose). .dds goes through libstdc++ and
     * the fd and keeps the default.                                          */
    else if (ret && ro) {
        if (ends_with_ci(filename, ".brf")) {
            setvbuf(ret, NULL, _IONBF, 0);
            brf_track(ret, filename, t0);
            ra_note_open(ret, filename); /* a read-ahead buffer may serve it (readahead.c) */
        } else if (ends_with_ci(filename, ".txt") || ends_with_ci(filename, ".csv") ||
                   ends_with_ci(filename, ".ini") || ends_with_ci(filename, ".sav") ||
                   ends_with_ci(filename, ".sco") || ends_with_ci(filename, ".xml") ||
                   strstr(filename, "/vsnd/"))
            setvbuf(ret, NULL, _IOFBF, 64 * 1024);
    }
    /* Saves (sg*.sav, last_savegame_backup.sav, the temp file) were written through the
     * 1 KB default buffer: 3.3 MB = 3300 card writes, a 23 s freeze on a busy card
     * (measured on a village exit). One 256 KB buffer, freed at fclose. Off file: nosavebuf. */
    else if (ret && !ro && (ends_with_ci(filename, ".sav") || strstr(filename, "Savegames/"))) {
        if (!dev_file("ux0:data/warband/nosavebuf"))
            setvbuf(ret, NULL, _IOFBF, 256 * 1024);
    }
#endif
    if (ret)
        l_debug("fopen(%s, %s): %p", filename, mode, ret);
    else
        l_warn("fopen(%s, %s): %p", filename, mode, ret);

    return ret;
}

FILE * fopen_soloader(const char * filename, const char * mode) {
    savefast_gate(filename, "fopen");
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    FILE *ret = fopen_impl(filename, mode, t0);
    IO_ADD(n_open, 1);
    IO_ADD(us_open, io_us_since(t0));
    return ret;
}

int open_soloader(const char * path, int oflag, ...) {
    char sbuf[256], pbuf[256], tbuf[256], vbuf[256];
    savefast_gate(path, "open");
    path = fix_path(path, pbuf, sizeof(pbuf));
    path = snd_redirect(path, sbuf, sizeof(sbuf));
    if ((oflag & (BIONIC_O_WRONLY | BIONIC_O_RDWR)) == 0)
        path = vtext_redirect(path, vbuf, sizeof(vbuf));
    if ((oflag & (BIONIC_O_WRONLY | BIONIC_O_RDWR)) == 0) {
        if (tex_missing(path) || listed_absent(path)) {
            errno = ENOENT;
            return -1;
        }
        path = tex_redirect(path, tbuf, sizeof(tbuf));
    }
    if (strcmp(path, "/proc/cpuinfo") == 0) {
        return open_soloader("app0:/cpuinfo", oflag);
    } else if (strcmp(path, "/proc/meminfo") == 0) {
        return open_soloader("app0:/meminfo", oflag);
    } else if (strcmp(path, "/dev/urandom") == 0) {
        return open_soloader("app0:/urandom", oflag);
    }

    mode_t mode = 0666;
    if (((oflag & BIONIC_O_CREAT) == BIONIC_O_CREAT) ||
        ((oflag & BIONIC_O_TMPFILE) == BIONIC_O_TMPFILE)) {
        va_list args;
        va_start(args, oflag);
        mode = (mode_t)(va_arg(args, int));
        va_end(args);
    }

    oflag = oflags_bionic_to_newlib(oflag);
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    int ret = vio_open(path, oflag, mode); /* read-only main/ and patch/ opens may get a virtual fd */
    IO_ADD(n_open, 1);
    IO_ADD(us_open, io_us_since(t0));
    if (ret >= 0)
        l_debug("open(%s, %x): %i", path, oflag, ret);
    else
        l_warn("open(%s, %x): %i", path, oflag, ret);
    return ret;
}

int fstat_soloader(int fd, stat64_bionic * buf) {
    struct stat st;
    int res = vio_fstat(fd, &st); /* virtual fds (OBB files) */

    if (res == 0)
        stat_newlib_to_bionic(&st, buf);

    l_debug("fstat(%i): %i", fd, res);
    return res;
}

static int stat_impl(const char * path, stat64_bionic * buf);
int stat_soloader(const char * path, stat64_bionic * buf) {
    savefast_gate(path, "stat");
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    int r = stat_impl(path, buf);
    IO_ADD(n_stat, 1);
    IO_ADD(us_stat, io_us_since(t0));
    return r;
}

static int stat_impl(const char * path, stat64_bionic * buf) {
    char sbuf[256], pbuf[256], tbuf[256], vbuf[256];
    path = fix_path(path, pbuf, sizeof(pbuf));
    path = snd_redirect(path, sbuf, sizeof(sbuf));
    path = vtext_redirect(path, vbuf, sizeof(vbuf));
    if (tex_missing(path) || listed_absent(path)) {
        errno = ENOENT;
        return -1;
    }
    const struct spk_ent *se = sndpak_find(path);
    if (se) {
        /* read_sound only checks the result; FMOD then opens the same path (pak). */
        struct stat st;
        memset(&st, 0, sizeof(st));
        st.st_mode = S_IFREG | 0444;
        st.st_nlink = 1;
        st.st_size = se->size;
        stat_newlib_to_bionic(&st, buf);
        IO_ADD(list_hit, 1);
        return 0;
    }
    path = tex_redirect(path, tbuf, sizeof(tbuf));
    if (strcmp(path, "/system/lib/libOpenSLES.so") == 0) {
        l_debug("stat(%s): returning 0 in case this is a check for OpenSLES support", path);
        return 0;
    }

    struct stat st;
    int res = vio_stat(path, &st); /* files and folders in an OBB */

    if (res == 0)
        stat_newlib_to_bionic(&st, buf);

    l_debug("stat(%s): %i", path, res);
    return res;
}

int fclose_soloader(FILE * f) {
    void *pak_buf = NULL;
    if (f) {
        brf_close(f);
        ra_note_close(f);
        pak_buf = sndpak_take(f);
    }
#ifdef USE_SCELIBC_IO
    int ret = sceLibcBridge_fclose(f);
#else
    int ret = fclose(f);
#endif
    free(pak_buf);

    l_debug("fclose(%p): %i", f, ret);
    return ret;
}

int close_soloader(int fd) {
    int ret = vio_close(fd);
    l_debug("close(%i): %i", fd, ret);
    return ret;
}

/* the engine's (and FMOD's) fd imports. Virtual fds (VIO_FD_BASE + slot, OBB files) are served
 * by obbio.c; everything else goes where it went before (FalsoNDK eventfds/pipes, newlib). */
#ifdef NDK_PORT
ssize_t fndk_read(int fd, void *buf, size_t count);
int fndk_close(int fd);
#endif
ssize_t read_warband(int fd, void *buf, size_t n) {
    if (vio_is_vfd(fd))
        return vio_read(fd, buf, n);
#ifdef NDK_PORT
    return fndk_read(fd, buf, n);
#else
    return read(fd, buf, n);
#endif
}
int close_warband(int fd) {
    if (vio_is_vfd(fd))
        return vio_close(fd);
#ifdef NDK_PORT
    return fndk_close(fd);
#else
    return close_soloader(fd);
#endif
}
off_t lseek_warband(int fd, off_t off, int whence) { return vio_lseek(fd, off, whence); }
long long lseek64_warband(int fd, long long off, int whence) {
    /* newlib's off_t is 32-bit on the Vita; reject offsets the underlying seek cannot represent. */
    if (off < (-2147483647LL - 1) || off > 2147483647LL) {
        errno = EOVERFLOW;
        return -1;
    }
    return (long long)lseek_warband(fd, (off_t)off, whence);
}
FILE *fdopen_warband(int fd, const char *mode) {
    if (vio_is_vfd(fd))
        return vio_fdopen(fd, mode);
    return fdopen(fd, mode);
}

DIR* opendir_soloader(char* _pathname) {
    char pbuf[256];
    _pathname = (char *)fix_path(_pathname, pbuf, sizeof(pbuf));
    savefast_gate(_pathname, "opendir");
    DIR* ret = opendir(_pathname);
    l_debug("opendir(\"%s\"): %p", _pathname, ret);
    return ret;
}

struct dirent64_bionic * readdir_soloader(DIR * dir) {
    static struct dirent64_bionic dirent_tmp;

    struct dirent* ret = readdir(dir);
    l_debug("readdir(%p): %p", dir, ret);

    if (ret) {
        dirent64_bionic* entry_tmp = dirent_newlib_to_bionic(ret);
        memcpy(&dirent_tmp, entry_tmp, sizeof(dirent64_bionic));
        free(entry_tmp);
        return &dirent_tmp;
    }

    return NULL;
}

int readdir_r_soloader(DIR * dirp, dirent64_bionic * entry,
                       dirent64_bionic ** result) {
    struct dirent dirent_tmp;
    struct dirent * pdirent_tmp;

    int ret = readdir_r(dirp, &dirent_tmp, &pdirent_tmp);

    if (ret == 0) {
        dirent64_bionic* entry_tmp = dirent_newlib_to_bionic(&dirent_tmp);
        memcpy(entry, entry_tmp, sizeof(dirent64_bionic));
        *result = (pdirent_tmp != NULL) ? entry : NULL;
        free(entry_tmp);
    }

    l_debug("readdir_r(%p, %p, %p): %i", dirp, entry, result, ret);
    return ret;
}

int closedir_soloader(DIR * dir) {
    int ret = closedir(dir);
    l_debug("closedir(%p): %i", dir, ret);
    return ret;
}

int fcntl_soloader(int fd, int cmd, ...) {
    l_warn("fcntl(%i, %i, ...): not implemented", fd, cmd);
    return 0;
}

int ioctl_soloader(int fd, int request, ...) {
    l_warn("ioctl(%i, %i, ...): not implemented", fd, request);
    return 0;
}

int fsync_soloader(int fd) {
    int ret = fsync(fd);
    l_debug("fsync(%i): %i", fd, ret);
    return ret;
}

#ifdef WARBAND_IO_GATE
/* Device build links with --wrap=sceIoRead: newlib's read(), and with it every
 * fread/ifstream read, is timed here for the [boot] and [io] lines. */
SceSSize __real_sceIoRead(SceUID fd, void *buf, SceSize nbyte);
int iof_begin(const char *op, SceUID fd, uint32_t size, const char *path); /* stallwd.c */
void iof_end(int slot);
SceSSize __wrap_sceIoRead(SceUID fd, void *buf, SceSize nbyte) {
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    int slot_ = iof_begin("sceIoRead", fd, nbyte, NULL);
    int g = ra_fg_begin(); /* foreground gate (readahead.c) */
    SceSSize r = __real_sceIoRead(fd, buf, nbyte);
    ra_fg_end(g);
    iof_end(slot_);
    IO_ADD(n_read, 1);
    IO_ADD(us_read, io_us_since(t0));
    if (r > 0)
        IO_ADD(b_read, r);
    return r;
}
#endif

void io_stats_get(io_stats_t *out) {
    *out = io_stats;
}

/* One line with the I/O since the previous call (perf_tick, every 10 s). */
void io_perf_line(void) {
    static io_stats_t last;
    io_stats_t now = io_stats, d;
    io_stats_delta(&d, &now, &last);
    last = now;
    if (!d.n_open && !d.n_stat && !d.n_read && !d.n_tpk)
        return;
    sceClibPrintf("[io] open %u/%u ms stat %u/%u ms read %u/%u KB/%u ms list hit %u miss %u; "
                  "pack tex %u/%u KB/%u ms (miss %u) snd %u/%u KB/%u ms\n",
                  d.n_open, d.us_open / 1000, d.n_stat, d.us_stat / 1000, d.n_read, d.b_read >> 10, d.us_read / 1000,
                  d.list_hit, d.list_miss, d.n_tpk, d.b_tpk >> 10, d.us_tpk / 1000, d.n_tpk_miss,
                  d.n_spk, d.b_spk >> 10, d.us_spk / 1000);
}
