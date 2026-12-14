/*
 * texpack.c -- textures from ux0:data/warband/texpack.bin
 *
 * rglDDS_loader::load_from_file(std::string) (0x1d70d8) opens the file with an
 * ifstream, new[]s size+1, reads it whole and returns
 * load_from_file_in_memory(this, copy of the name, buf, size) (0x1d7268),
 * after delete[] of the buffer. Its only caller, d3dx_create_texture_from_file
 * (0x1dc174), treats 1 as success.
 *
 * Before: each of the ~645 boot textures cost ~38 ms of name lookup in the
 * 700-entry main/Textures folder plus ~2 reads, and 88% of the bytes read were
 * levels that are never uploaded. Here a packed texture costs one sceIoPread
 * of [header | tail] (make_texpack.py) on an fd opened once (io.c).
 *
 * The buffer handed to in_memory has the original file's size and layout:
 * header at 0, the tail at its original offset. The levels before the tail are
 * not read: in_memory only copies and row-flips each level into its own
 * buffer (no decisions on the contents), d3dx skips levels below the engine's
 * p, and glCompressedTexImage2D_warband drops the levels above TEX_MAX
 * (tex_skip). The tail starts at the first level that survives that rule
 * with p = 0, so it covers every p.
 *
 * Anything else (no pack, name not packed, stale entry, glyphs, read error)
 * calls the original function: today's path.
 *
 * mipcut (bootcuts.c): d3dx_create_texture_from_file (0x1dc0fc) is the only user of the
 * global rglDDS_loader (0x9c bytes: level buffers [16] at +0, their sizes [16] at +0x40, width
 * +0x80, height +0x84, mip count +0x88 = DDS h[7]; in_memory fills levels 0..h[7]). It walks
 * r8 = 0..h[7] with w, h halved each step (w|h == 0 ends it; a 0 side becomes 1), and uploads level
 * r8 - p only for r8 >= p (p = its 10th argument, mipfilter). Nothing else reads the loader (only
 * the static ctor references it) and in_memory ignores its size argument and DDS h[2], h[5].
 * hiresgear.c's d3dx hook arms k = p for this thread and passes p = 0; here the first k levels are
 * removed before d3dx sees them, so it makes exactly the same GL calls:
 *  - pack entry, DXT1/3/5 with fourcc, k <= h[7] <= 15, (w >> k) and (h >> k) >= 1, level k inside
 *    the stored tail: a header with w >> k, h >> k, h[7] - k is written just before level k in the
 *    read buffer and in_memory starts there. It never touches the levels that were never uploaded
 *    (measured: ~86% of state 4's 4 s of in_memory).
 *  - anything else (other formats, level k not stored, card path): the old layout, then
 *    loader_trim() shifts the level table by k and sets w, h to d3dx's own value at step k.
 * last_dds_levels keeps the file's own count (tex_upload's no-mip path is decided on it).
 */
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/io/fcntl.h>
#include <so_util/so_util.h>

#include "reimpl/io.h"
#include "bootcuts.h"
#include "packstream.h"

extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);
/* The engine's operator new[] / delete[] (warband.c): same heap and spill rules as the original. */
void *new_warband(size_t size);
void free_warband(void *p);
/* warband.c: read by glCompressedTexImage2D_warband, set by fopen_warband for .dds opens. */
extern char last_dds[64];
extern int last_dds_levels;
int hiresgear_cap(void);          /* hiresgear.c */
void hiresgear_bypass_pack(void);

static int (*lff_orig)(void *self, void *name);
static int (*lff_in_memory)(void *self, void *name, const void *buf, unsigned size);

#define ADD(field, v) __sync_fetch_and_add(&io_stats.field, (uint32_t)(v))

/* hirespart (bootcuts.c): a hiresgear texture from the card reads only the header and the
 * levels tex_upload keeps under the cap (the same rule as tex_upload: halve while a side is
 * above the cap and both are above 4). The buffer has the file's size and layout like the
 * texpack path; the skipped levels stay unread memory that in_memory copies and d3dx hands to
 * tex_upload, which drops them. Opened through fopen_warband, the engine's own fopen: same
 * vtex redirect, last_dds and last_dds_levels as the original ifstream open.
 * A file with nothing to skip (already at or under the cap, e.g. 512 px gear at cap 512, or
 * vtex/trees.dds at 1024) is read whole here, as the original does: falling back after this
 * open would open and look it up in main/Textures a second time (review fix).
 * Returns -1 to use the original path (DXT1/3/5 2D files with mips only, or any error before
 * the buffer is handed over). */
FILE *fopen_warband(const char *fname, const char *mode); /* warband.c */
volatile uint32_t hp_n, hp_whole, hp_kb_read, hp_kb_skipped, hp_fallback;

static int hires_partial(void *self, void *name, const char *path, int cap) {
    if (!path)
        return -1;
    FILE *f = fopen_warband(path, "rb");
    if (!f)
        return -1;
    /* hiresunbuf: newlib's buffered fread refills its 1 KB buffer one card read at a time
     * (measured: 5169 reads for 5156 KB, 2.2 s). Unbuffered, each fread below is one read() into our
     * buffer. setvbuf drops what fopen_warband's header read left in the buffer, so seek to 0
     * after it (a real lseek: the stream has no buffer to seek in any more). */
#ifndef USE_SCELIBC_IO /* newlib FILEs only (the bridge's stdio has its own buffering) */
    if (bc_hiresunbuf && (setvbuf(f, NULL, _IONBF, 0) || fseek(f, 0, SEEK_SET))) {
        fclose(f);
        return -1;
    }
#endif
    uint32_t h[32];
    int ret = -1;
    uint8_t *buf = NULL;
    if (fread(h, 4, 32, f) != 32 || h[0] != 0x20534444 || h[1] != 124 || !(h[2] & 0x20000) || h[7] < 2 ||
        (h[28] & 0x200) || (h[28] & 0x200000)) /* DDSCAPS2 cubemap / volume */
        goto out;
    unsigned bpb = h[21] == 0x31545844 ? 8 : (h[21] == 0x33545844 || h[21] == 0x35545844) ? 16 : 0; /* DXT1/3/5 */
    if (!bpb || !(h[20] & 4)) /* DDPF_FOURCC */
        goto out;
    int w = (int)h[4], hh = (int)h[3], s = 0;
    while (((w >> s) > cap || (hh >> s) > cap) && (w >> s) > 4 && (hh >> s) > 4)
        s++;
    if (s >= (int)h[7]) /* every level above the cap: tex_upload drops them all, as before */
        s = 0;
    uint32_t off = 128;
    for (int l = 0; l < s; l++) {
        int lw = w >> l, lh = hh >> l;
        if (lw < 1) lw = 1;
        if (lh < 1) lh = 1;
        off += (uint32_t)((lw + 3) / 4) * ((lh + 3) / 4) * bpb;
    }
    if (fseek(f, 0, SEEK_END))
        goto out;
    long size = ftell(f);
    if (size <= (long)off || size > (64 << 20))
        goto out;
    buf = new_warband((size_t)size + 1);
    if (!buf)
        goto out;
    memcpy(buf, h, 128);
    if (fseek(f, off, SEEK_SET) || fread(buf + off, 1, (size_t)size - off, f) != (size_t)size - off)
        goto out;
    fclose(f);
    f = NULL;
    ret = lff_in_memory(self, name, buf, (unsigned)size);
    hp_n++;
    if (off == 128)
        hp_whole++;
    hp_kb_read += (uint32_t)(size - off + 128) >> 10;
    hp_kb_skipped += (off - 128) >> 10;
out:
    if (f)
        fclose(f);
    if (buf)
        free_warband(buf);
    return ret;
}

/* ---- hgpack.bin (io.c, make_hgpack.py) ----------------------------------------------------
 * Without the pack the flora512 and sky textures (cap 512) came from the card through hires_partial: an open in
 * the 700-entry main/Textures folder each (two for skybox_clearday, which hires_partial rejects and
 * the engine's loader opens again) cost ~1.7 s of boot state 4. hgpack.bin holds exactly the bytes
 * that path read, read ahead in order by the hgstream thread. The buffer handed to in_memory is
 * the one hires_partial (or, for a whole entry, the engine's loader) would have built: the file's
 * size, the header at 0, the stored tail at its file offset. Before it is used, the stored header
 * is checked against hires_partial's rule with this call's cap: same tail offset, or (whole entry)
 * a file hires_partial rejects. A whole entry with flag 4 (skybox_clearday, no mips) is stored
 * already downscaled to the cap, bit-exact with what tex_upload's mipless branch (dxt_downscale)
 * makes of the original: in_memory gets that smaller file and tex_upload uploads it as is.
 * Anything else returns -1: the card path. */
static void set_last_dds(const char *path, const uint32_t *h);
volatile uint32_t hgp_served, hgp_stream, hgp_kb, hgp_us, hgp_no_ent, hgp_cap, hgp_src, hgp_hdr, hgp_rd;

/* hires_partial's tail offset for this header and cap; 0 when hires_partial falls back to the
 * engine's loader (not a 2D DXT1/3/5 file with mips, or nothing after the skipped levels). */
static uint32_t hp_tail(const uint32_t *h, uint32_t size, int cap) {
    if (h[0] != 0x20534444 || h[1] != 124 || !(h[2] & 0x20000) || h[7] < 2 || (h[28] & 0x200) || (h[28] & 0x200000))
        return 0;
    unsigned bpb = h[21] == 0x31545844 ? 8 : (h[21] == 0x33545844 || h[21] == 0x35545844) ? 16 : 0;
    if (!bpb || !(h[20] & 4))
        return 0;
    int w = (int)h[4], hh = (int)h[3], s = 0;
    while (((w >> s) > cap || (hh >> s) > cap) && (w >> s) > 4 && (hh >> s) > 4)
        s++;
    if (s >= (int)h[7])
        s = 0;
    uint32_t off = 128;
    for (int l = 0; l < s; l++) {
        int lw = w >> l, lh = hh >> l;
        if (lw < 1) lw = 1;
        if (lh < 1) lh = 1;
        off += (uint32_t)((lw + 3) / 4) * ((lh + 3) / 4) * bpb;
    }
    return size <= off || size > (64u << 20) ? 0 : off;
}

static int hgpack_serve(void *self, void *name, const char *path, int cap) {
    hgpack_ent_t e;
    int k = hgpack_lookup(path, cap, &e);
    if (k <= 0) {
        if (k == 0)
            hgp_no_ent++;
        else if (k == -1)
            hgp_cap++;
        else
            hgp_src++;
        return -1;
    }
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    int whole = (e.flags & 2) != 0, scaled = (e.flags & 4) != 0, fs = 0;
    uint32_t fsize = scaled ? e.len : e.src; /* the file in_memory gets */
    uint8_t *buf = new_warband(fsize + 1);
    if (!buf)
        return -1;
    uint8_t *dst = whole ? buf : buf + e.tail - 128;
    if (!hgpack_read(&e, dst, &fs)) {
        free_warband(buf);
        hgp_rd++;
        return -1;
    }
    if (dst != buf)
        memmove(buf, dst, 128);
    uint32_t h[32];
    memcpy(h, buf, sizeof(h));
    uint32_t t = hp_tail(h, fsize, cap);
    /* downscaled: a DXT1/3/5 level 0 without mips, already within the cap (tex_upload keeps it) */
    int sc_ok = !scaled || (h[0] == 0x20534444 && h[1] == 124 && (h[20] & 4) &&
                            (h[21] == 0x31545844 || h[21] == 0x33545844 || h[21] == 0x35545844) &&
                            !((h[2] & 0x20000) && h[7] > 1) && h[3] >= 4 && h[4] >= 4 && (int)h[3] <= cap &&
                            (int)h[4] <= cap);
    if ((whole ? t != 0 : t != e.tail) || !sc_ok) {
        free_warband(buf);
        hgp_hdr++;
        return -1;
    }
    set_last_dds(path, h);
    int ret = lff_in_memory(self, name, buf, fsize);
    free_warband(buf);
    hgp_served++;
    hgp_stream += fs;
    hgp_kb += e.len >> 10;
    hgp_us += (uint32_t)(sceKernelGetProcessTimeWide() - t0);
    return ret;
}

/* ---- mipcut (see the top) ------------------------------------------------------------ */
static volatile SceUID mc_tid; /* thread with an armed d3dx call, 0 = none */
static volatile int mc_k;
volatile uint32_t mc_n_arm, mc_n_hdr, mc_n_post, mc_n_big, mc_kb_skip;

/* hiresgear.c d3dx hook: 1 = armed, pass p = 0 to d3dx; texpack_mipcut_disarm() after it returns. */
int texpack_mipcut_arm(unsigned p) {
    if (!bc_mipcut || !lff_orig || p < 1 || p > 8)
        return 0;
    SceUID me = sceKernelGetThreadId();
    if (!__sync_bool_compare_and_swap(&mc_tid, 0, me))
        return 0; /* another thread is inside an armed call: this one keeps its p */
    mc_k = (int)p;
    __sync_fetch_and_add(&mc_n_arm, 1);
    return 1;
}

void texpack_mipcut_disarm(void) {
    mc_k = 0;
    __sync_synchronize();
    mc_tid = 0;
}

static int mc_take(void) {
    if (!mc_tid || mc_tid != sceKernelGetThreadId())
        return 0;
    int k = mc_k;
    mc_k = 0;
    return k;
}

/* The loaded file minus its first k levels, as d3dx will see it with p = 0 (see the top). */
static void loader_trim(uint8_t *ld, int k) {
    void **pp = (void **)ld;
    int32_t *sz = (int32_t *)(ld + 0x40), *pw = (int32_t *)(ld + 0x80), *ph = (int32_t *)(ld + 0x84),
            *pn = (int32_t *)(ld + 0x88);
    int32_t n = *pn, w = *pw, h = *ph;
    if (n < 0)
        return; /* d3dx uploads nothing for this either way */
    for (int i = 0; i < k && (w | h); i++) { /* d3dx's own steps for r8 = 0..k-1 */
        if (!w)
            w = 1;
        else if (!h)
            h = 1;
        w /= 2;
        h /= 2;
    }
    /* Levels 0..k-1 are freed (engine new[] -> free_warband, like its delete[]) and the rest move
     * down; the top k slots become empty (in_memory allocates a slot whose size is too small, and
     * NULL is skipped by its delete[] and by the dtor). Rotating them to the top instead would park
     * the largest buffers in slots that later only ever hold 1x1 levels: never reallocated, so
     * never freed. */
    void *fr[16];
    for (int i = 0; i < k; i++)
        fr[i] = pp[i];
    for (int i = 0; i < 16; i++) {
        pp[i] = i + k < 16 ? pp[i + k] : NULL;
        sz[i] = i + k < 16 ? sz[i + k] : 0;
    }
    for (int i = 0; i < k; i++)
        if (fr[i])
            free_warband(fr[i]);
    if (k > n) { /* every level was below p: nothing was uploaded, and nothing will be */
        w = h = 0;
        n = k;
    }
    *pw = w;
    *ph = h;
    *pn = n - k;
    __sync_fetch_and_add(&mc_n_post, 1);
}

/* texstream: texpack.bin read ahead in file order (packstream.c). tp_next: the end of the
 * last entry read, where the stream starts. */
static pstream *volatile tp_ps;
static volatile uint32_t tp_next;

void texstream_start(void) {
    uint32_t end = 0;
    int fd;
    if (!bc_texstream || tp_ps || (fd = texpack_fd(&end)) < 0 || tp_next >= end)
        return;
    tp_ps = ps_start(0, "texstream", fd, tp_next, end, 8u << 20, 256u << 10);
}

void texstream_stop(const char *why) {
    ps_stop(tp_ps, why);
}

static int pack_read(int fd, void *dst, const texpack_ent_t *e) {
    int r = ps_read(tp_ps, dst, e->pack_off, e->stored_len) ? (int)e->stored_len
                                                             : sceIoPread(fd, dst, e->stored_len, e->pack_off);
    if (r == (int)e->stored_len)
        tp_next = e->pack_off + e->stored_len;
    return r;
}

static void set_last_dds(const char *path, const uint32_t *h) {
    /* What fopen_warband records for a .dds open (the engine's path, the header's mip count). */
    const char *b = strrchr(path, '/');
    b = b ? b + 1 : path;
    strncpy(last_dds, b, sizeof(last_dds) - 1);
    last_dds_levels = h[0] == 0x20534444 ? ((h[2] & 0x20000) && h[7] > 1 ? (int)h[7] : 1) : 0;
}

static void read_failed(int r, const char *path) {
    static int logged;
    if (!logged++)
        sceClibPrintf("[pack] texpack.bin read failed (0x%08X, %s), that texture from the card\n", r, path);
    ADD(n_tpk_miss, 1);
}

/* k > 0: a pack entry without its first k levels. *trimmed = 1 if in_memory got the shortened
 * file; otherwise the old layout went in and the caller shifts the loader. -2: not done (the
 * caller takes the card path). */
static int pack_mipcut(void *self, void *name, const char *path, const texpack_ent_t *e, int fd, int k,
                       int *trimmed) {
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    uint8_t *buf = new_warband(e->stored_len + 64); /* in_memory reads one block past the last level */
    if (!buf)
        return -2;
    int r = pack_read(fd, buf, e);
    if (r != (int)e->stored_len) {
        free_warband(buf);
        read_failed(r, path);
        return -2;
    }
    SceInt64 t1 = sceKernelGetProcessTimeWide();
    uint32_t h[32];
    memcpy(h, buf, sizeof(h));
    set_last_dds(path, h);
    unsigned bpb = h[21] == 0x31545844 ? 8 : (h[21] == 0x33545844 || h[21] == 0x35545844) ? 16 : 0; /* DXT1/3/5 */
    int32_t w = (int32_t)h[4], hh = (int32_t)h[3], n = (int32_t)h[7];
    uint32_t off = 128;
    int ok = h[0] == 0x20534444 && (h[20] & 4) && bpb && n >= k && n <= 15 && w > 0 && hh > 0 && (w >> k) >= 1 &&
             (hh >> k) >= 1;
    for (int l = 0; ok && l < k; l++) /* in_memory's level sizes: blocks of max(1, side >> l) */
        off += (uint32_t)(((w >> l) + 3) / 4) * (uint32_t)(((hh >> l) + 3) / 4) * bpb;
    int ret;
    if (ok && off >= e->tail_off && off - e->tail_off + 128 < e->stored_len) {
        uint8_t *p = buf + (off - e->tail_off); /* level k sits at p + 128 */
        h[3] = (uint32_t)(hh >> k);
        h[4] = (uint32_t)(w >> k);
        h[7] = (uint32_t)(n - k);
        memcpy(p, h, 128);
        ret = lff_in_memory(self, name, p, e->stored_len - (off - e->tail_off));
        *trimmed = 1;
        __sync_fetch_and_add(&mc_n_hdr, 1);
        __sync_fetch_and_add(&mc_kb_skip, (off - 128) >> 10);
    } else {
        /* the old layout: header at 0, tail at its file offset */
        uint8_t *big = new_warband(e->src_size + 1);
        if (!big) {
            free_warband(buf);
            return -2;
        }
        memcpy(big, buf, 128);
        memcpy(big + e->tail_off, buf + 128, e->stored_len - 128);
        free_warband(buf);
        buf = big;
        ret = lff_in_memory(self, name, buf, e->src_size);
        __sync_fetch_and_add(&mc_n_big, 1);
    }
    free_warband(buf);
    ADD(n_tpk, 1);
    ADD(b_tpk, e->stored_len);
    ADD(us_tpk, t1 - t0);
    ADD(us_tpk_mem, sceKernelGetProcessTimeWide() - t1);
    return ret;
}

static int lff_hook2(void *self, void *name, int k, int *trimmed) {
    /* gnustl std::string by value: the object is one pointer to the characters. */
    const char *path = name ? *(const char *const *)name : NULL;
    texpack_ent_t e;
    int fd;
    /* hiresgear: the pack has no levels above 256 px; read the whole file from the card. */
    int hc = hiresgear_cap();
    if (hc > 256) {
        hiresgear_bypass_pack();
        int g = hgpack_serve(self, name, path, hc); /* -1: not packed (or off), the card path */
        if (g >= 0)
            return g;
        if (bc_hirespart) {
            int r = hires_partial(self, name, path, hc);
            if (r >= 0)
                return r;
            hp_fallback++;
        }
        return lff_orig(self, name);
    }
    int kp = texpack_lookup(path, &e, &fd);
    if (kp <= 0) {
        /* Only real card reads count; missing names fail in fopen without touching the card. */
        if (!kp && path && strstr(path, "/main/Textures/"))
            ADD(n_tpk_miss, 1);
        return lff_orig(self, name);
    }
    if (k > 0) {
        int r = pack_mipcut(self, name, path, &e, fd, k, trimmed);
        return r != -2 ? r : lff_orig(self, name);
    }
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    uint8_t *buf = new_warband(e.src_size + 1);
    if (!buf)
        return lff_orig(self, name);
    uint8_t *dst = buf + e.tail_off - 128;
    int r = pack_read(fd, dst, &e);
    if (r != (int)e.stored_len) {
        free_warband(buf);
        read_failed(r, path);
        return lff_orig(self, name);
    }
    if (dst != buf)
        memmove(buf, dst, 128);
    SceInt64 t1 = sceKernelGetProcessTimeWide();

    uint32_t h[8];
    memcpy(h, buf, sizeof(h));
    set_last_dds(path, h);

    int ret = lff_in_memory(self, name, buf, e.src_size);
    free_warband(buf);
    ADD(n_tpk, 1);
    ADD(b_tpk, e.stored_len);
    ADD(us_tpk, t1 - t0);
    ADD(us_tpk_mem, sceKernelGetProcessTimeWide() - t1);
    return ret;
}

static int lff_hook(void *self, void *name) {
    int k = mc_take(), trimmed = 0;
    int r = lff_hook2(self, name, k, &trimmed);
    if (k > 0 && !trimmed && r == 1) /* d3dx treats 1 as success; on failure it uploads nothing */
        loader_trim((uint8_t *)self, k);
    return r;
}

/* Called from bootload_patch (so_patch). The pack itself is opened by texset_init (io.c). */
void texpack_patch(void) {
    static const uint32_t ex[2] = { 0xE92D47F0, 0xE24DDE12 }; /* push {r4-sl,lr}; sub sp, sp, #0x120 */
    uintptr_t f = (uintptr_t)so_symbol(&so_mod, "_ZN13rglDDS_loader14load_from_fileESs");
    uintptr_t m = (uintptr_t)so_symbol(&so_mod, "_ZN13rglDDS_loader24load_from_file_in_memoryESsPKvj");
    lff_in_memory = (void *)m;
    lff_orig = (void *)(f && m ? make_trampoline(f, (uintptr_t)&lff_hook, ex) : 0);
    sceClibPrintf("[pack] load_from_file hook %s\n", lff_orig ? "on" : "OFF");
}
