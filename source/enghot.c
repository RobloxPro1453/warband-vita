/*
 * enghot.c - engine CPU hot spots of mission setup that the port can
 * make cheaper without changing a single output bit.
 * Host test: extras/scripts/c48_enghot_test.c (c48_enghot_test.sh).
 *
 * 1. add_flora noise table (off: ux0:data/warband/noflturb; worker off: noflturbmt).
 *    Terrain_generator::add_flora (0x11bd94, [loadprof] t_flora1/t_flora2: 1.28 s each in a siege, 0.37 s
 *    each in the field) walks every terrain cell (outer index j < tg+2556, inner i < tg+2552). For
 *    a cell whose four corner heights are > -0.3 it runs its two triangles; for each triangle whose
 *    type is 1 or 2 it calls, for every flora kind k of the set (K = set+12, kind fields at
 *    set+32k+20/28/32/36), at 0x11c1a8:
 *        rgl_recursive_turbulance(scale_k, 0.6f, 3, 0, {i + ox_k, j + oy_k, oz_k + 0.0f}, out)
 *    The inputs do not depend on the triangle, so a cell with two such triangles computes the same
 *    noise twice; the call is ~95% of add_flora's time (4 rgl_turbulance with 3 vdiv and 3 floorf
 *    each). rgl_recursive_turbulance (0x1e83ec) and rgl_turbulance (0x1e7f14) write only `out` and
 *    their own stack; they read only their arguments, the permutation and gradient tables
 *    (0x3d840c, 0x3d850c, .data) and the word at 0x3d9fd8 (.bss). Only rgl_turbulance's GOT slots
 *    point at those three (static scan of every literal pool), nothing in the engine stores to
 *    them, and add_flora itself calls only powf, sqrtf, sinf, cosf, __modsi3 and this function.
 *    The engine never reads or writes FPSCR beyond the compare flags (no vmrs/vmsr to a core
 *    register in the whole .so).
 *    The BL at 0x11c1a8 goes to ft_hook. When the hook sees a row j that is not in the current
 *    table, it fills the table for rows j..j+w-1 (w from a 128 KB budget): for every cell that
 *    passes the same tests, every kind, rgl_recursive_turbulance itself with inputs taken from
 *    stored arrays (xs[i][k], ys[t][k], zz[k], sc[k]). The rows are split between the game thread
 *    and perfgame2's worker (pg2_wk_split, the poster's FPSCR). Every engine call is then answered
 *    from the table only if its own arguments are bit-equal to the stored inputs that entry was
 *    computed from (and b = 0.6f, 3, 0); anything else goes to the engine function as before. The
 *    table lives for one add_flora call: the four BLs to add_flora (0xde398..0xde3d4) go through a
 *    veneer that bumps ft_gen and jumps on with the original lr ([loadprof] buckets unchanged).
 *    Same instructions, same inputs, same FPSCR: the same output bits, so the same placed flora.
 *    Memory: one block from newlib (warband_alloc_soft) of at most ~140 KB, from the first table of
 *    a setup until the end of setup_battle_scene (enghot_setup_end).
 *
 * 2. floorf for the engine (off: ux0:data/warband/nofastfloor). The engine imports floorf (12 calls
 *    in every rgl_recursive_turbulance with 3 octaves; terrain colour, height map, flora, shadow
 *    rays). newlib's floorf (fdlibm sf_floor.c, disassembled in the eboot: 0x81243f18) adds 1e30 to
 *    x and compares the sum with 0 (vadd, vcmpe, vmrs: only to raise the inexact flag; for
 *    |x| < 2^23 the test is always true). enghot_floorf is the same integer code without it: the
 *    same bits for all 2^32 inputs (host test, against a transcription of sf_floor.c), only the
 *    sticky inexact flag in FPSCR is no longer set, and nothing reads it.
 */
#include <stdint.h>
#include <string.h>
#ifdef ENGHOT_HOST
#include "enghot_host.h"
#else
#include <kubridge.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <so_util/so_util.h>
#ifdef VITA3K_BUILD
#define kuKernelCpuUnrestrictedMemcpy(d, s, n) sceClibMemcpy((d), (s), (n))
#endif
extern so_module so_mod;
int port_flag(const char *name);                                           /* bootcuts.c */
int pg2_wk_split(int job, void (*fn)(void *ctx, int i), void *ctx, int n); /* perfgame2.c */
void *warband_alloc_soft(size_t size);                                     /* warband.c */
void free_warband(void *p);                                                /* warband.c */
#define NOW() sceKernelGetProcessTimeLow()
#define eh_tid() ((uintptr_t)sceKernelGetThreadId())
#endif

#define JOB_FLORA 5 /* perfgame2.c wk job id */

/* ---- 2. floorf ---------------------------------------------------------------------------------- */
uint32_t enghot_floorf(uint32_t i0) {
    uint32_t ix = i0 & 0x7fffffffu;
    int j0 = (int)(ix >> 23) - 0x7f;
    if (j0 < 23) {
        if (j0 < 0) { /* |x| < 1: +0 for x >= +0, -1 for x < 0, -0 stays */
            if ((int32_t)i0 >= 0)
                i0 = 0;
            else if (ix != 0)
                i0 = 0xbf800000u;
            return i0;
        }
        uint32_t m = 0x007fffffu >> j0;
        if ((i0 & m) == 0)
            return i0; /* integral */
        if ((int32_t)i0 < 0)
            i0 += 0x00800000u >> j0;
        return i0 & ~m;
    }
    if (ix >= 0x7f800000u) { /* inf or NaN: x + x, as sf_floor.c */
        float x;
        memcpy(&x, &i0, 4);
        x = x + x;
        memcpy(&i0, &x, 4);
    }
    return i0;
}

static int ff_on = -1;
/* dynlib.c resolve_imports: the function for the engine's "floorf" import, 0 = keep newlib's */
uintptr_t enghot_floorf_addr(void) {
    if (ff_on < 0)
        ff_on = !port_flag("nofastfloor");
    return ff_on ? (uintptr_t)&enghot_floorf : 0;
}

/* ---- 1. add_flora noise table --------------------------------------------------------------------- */
#define FT_CALL    0x11c1a8u   /* bl rgl_recursive_turbulance in add_flora */
#define FT_TURB    0x1e83ecu   /* rgl_recursive_turbulance */
#define FT_FLORA   0x11bd94u   /* Terrain_generator::add_flora */
#define FT_B       0x3F19999Au /* 0.6f, add_flora's second argument */
#define FT_KMAX    16
#define FT_NIMAX   2048
#define FT_WMAX    16
#define FT_TAB_MAX (128u << 10) /* out + ok bytes of one table */
/* add_flora's frame (sp of add_flora = v - 192) */
#define FR_TG   20  /* Terrain_generator* (str r3, [sp, #20] at 0x11bef0) */
#define FR_K    64  /* kind index (0x11c150) */
#define FR_SET  100 /* Placed_flora_set* (0x11bdb4) */
#define FR_I    176 /* inner index (0x11c030) */
#define FR_J    180 /* outer index (0x11bf94) */
#define FR_V    192 /* the vec3 argument; out is at 208 */
/* Terrain_generator / Placed_flora_set fields */
#define TG_NI   2552
#define TG_NO   2556
#define TG_H    2576     /* height: tg + i*37148 + j*148 + 2576 */
#define TG_HI   37148
#define TG_HJ   148
#define TG_T    0x8e5080 /* triangle type: tg + i*28000 + j*112 + tri*4 + 0x8e5080 */
#define TG_TI   28000
#define TG_TJ   112
#define SET_K   12
#define KIND(k) (32 * (k))
#define K_SC    20
#define K_OX    28
#define K_OY    32
#define K_OZ    36

typedef void (*turb_fn)(uint32_t a, uint32_t b, int oct, int flag, const uint32_t *v, uint32_t *out);
static turb_fn ft_orig;
static int ft_on, ft_mt;
static volatile uint32_t ft_gen;
static uint32_t ft_fail_gen = ~0u;

static struct {
    int valid;
    uint32_t gen;
    uintptr_t tg, set;
    int r0, w, wmax, ni, nk;
    uint32_t sc[FT_KMAX], zz[FT_KMAX];
    uint32_t *xs;  /* [ni][nk] */
    uint32_t *ys;  /* [wmax][nk] */
    uint32_t *out; /* [wmax][ni][nk][3] */
    uint8_t *ok;   /* [wmax][ni] */
    void *mem;
    size_t cap;
} fb;

/* counters since the last [enghot] line */
static uint32_t st_calls, st_hit, st_nobatch, st_cell, st_key, st_pre, st_batch, st_rows, st_us, st_kb;
static volatile uint32_t st_rows_wk, st_cells;
static uintptr_t ft_owner_tid;

static inline uintptr_t rd_ptr(const uint8_t *p) {
    uintptr_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}
static inline int32_t rd_i32(uintptr_t p) {
    int32_t v;
    memcpy(&v, (const void *)p, 4);
    return v;
}
static inline uint32_t rd_u32(uintptr_t p) {
    uint32_t v;
    memcpy(&v, (const void *)p, 4);
    return v;
}
static inline float rd_f(uintptr_t p) {
    float v;
    memcpy(&v, (const void *)p, 4);
    return v;
}
static inline uint32_t fbits(float f) {
    uint32_t v;
    memcpy(&v, &f, 4);
    return v;
}

/* add_flora's cell tests: four corners > -0.3 (vcmpe + ble: NaN fails too), then a triangle of
 * type 1 or 2 */
static int ft_cell(uintptr_t tg, int i, int j) {
    uintptr_t h = tg + TG_H + (uintptr_t)i * TG_HI + (uintptr_t)j * TG_HJ;
    if (!(rd_f(h) > -0.3f) || !(rd_f(h + TG_HI) > -0.3f) || !(rd_f(h + TG_HJ) > -0.3f) ||
        !(rd_f(h + TG_HI + TG_HJ) > -0.3f))
        return 0;
    uintptr_t t = tg + TG_T + (uintptr_t)i * TG_TI + (uintptr_t)j * TG_TJ;
    return (uint32_t)rd_i32(t) - 1u <= 1u || (uint32_t)rd_i32(t + 4) - 1u <= 1u;
}

/* one table row (game thread or worker) */
static void ft_item(void *ctx, int t) {
    (void)ctx;
    int j = fb.r0 + t, ni = fb.ni, nk = fb.nk, cells = 0;
    uint8_t *ok = fb.ok + (size_t)t * ni;
    uint32_t *o = fb.out + (size_t)t * ni * nk * 3;
    const uint32_t *ys = fb.ys + (size_t)t * nk;
    for (int i = 0; i < ni; i++, o += nk * 3) {
        ok[i] = 0;
        if (!ft_cell(fb.tg, i, j))
            continue;
        const uint32_t *xs = fb.xs + (size_t)i * nk;
        for (int k = 0; k < nk; k++) {
            uint32_t v[3] = { xs[k], ys[k], fb.zz[k] };
            ft_orig(fb.sc[k], FT_B, 3, 0, v, o + k * 3);
        }
        ok[i] = 1;
        cells++;
    }
    if (eh_tid() != ft_owner_tid)
        __sync_fetch_and_add(&st_rows_wk, 1);
    __sync_fetch_and_add(&st_cells, (uint32_t)cells);
}

/* table for rows j.. of this call's set; 0: none (the engine computes) */
static int ft_make(uintptr_t tg, uintptr_t set, int j) {
    int nk = rd_i32(set + SET_K), ni = rd_i32(tg + TG_NI), no = rd_i32(tg + TG_NO);
    if (nk < 1 || nk > FT_KMAX || ni < 1 || ni > FT_NIMAX || j < 0 || j >= no)
        return 0;
    size_t row_b = (size_t)ni * nk * 12 + (size_t)ni;
    int wmax = (int)(FT_TAB_MAX / row_b);
    if (wmax < 1)
        wmax = 1;
    if (wmax > FT_WMAX)
        wmax = FT_WMAX;
    size_t need = (size_t)ni * nk * 4 + (size_t)wmax * nk * 4 + (size_t)wmax * row_b + 64;
    int same = fb.gen == ft_gen && fb.tg == tg && fb.set == set && fb.ni == ni && fb.nk == nk && fb.mem &&
               fb.wmax == wmax;
    fb.valid = 0;
    if (!same) {
        if (!fb.mem || fb.cap < need) {
            if (fb.mem)
                free_warband(fb.mem);
            fb.mem = warband_alloc_soft(need);
            fb.cap = fb.mem ? need : 0;
            if (!fb.mem)
                return 0;
            if ((uint32_t)(need >> 10) > st_kb)
                st_kb = (uint32_t)(need >> 10);
        }
        uint8_t *p = (uint8_t *)(((uintptr_t)fb.mem + 15) & ~(uintptr_t)15);
        fb.xs = (uint32_t *)p;
        p += (size_t)ni * nk * 4;
        fb.ys = (uint32_t *)p;
        p += (size_t)wmax * nk * 4;
        fb.out = (uint32_t *)p;
        p += (size_t)wmax * ni * nk * 12;
        fb.ok = p;
        fb.gen = ft_gen;
        fb.tg = tg;
        fb.set = set;
        fb.ni = ni;
        fb.nk = nk;
        fb.wmax = wmax;
        volatile float zero = 0.0f; /* oz + 0.0f as the engine adds s30 = 0 (-0 becomes +0) */
        for (int k = 0; k < nk; k++) {
            uintptr_t kd = set + KIND(k);
            fb.sc[k] = rd_u32(kd + K_SC);
            fb.zz[k] = fbits(rd_f(kd + K_OZ) + zero);
        }
        for (int i = 0; i < ni; i++)
            for (int k = 0; k < nk; k++)
                fb.xs[i * nk + k] = fbits((float)i + rd_f(set + KIND(k) + K_OX));
    }
    int w = wmax < no - j ? wmax : no - j;
    for (int t = 0; t < w; t++)
        for (int k = 0; k < nk; k++)
            fb.ys[t * nk + k] = fbits((float)(j + t) + rd_f(set + KIND(k) + K_OY));
    fb.r0 = j;
    fb.w = w;
    uint32_t t0 = NOW();
    if (!ft_mt || w < 2 || !pg2_wk_split(JOB_FLORA, ft_item, NULL, w))
        for (int t = 0; t < w; t++)
            ft_item(NULL, t);
    st_us += NOW() - t0;
    st_batch++;
    st_rows += (uint32_t)w;
    fb.valid = 1;
    return 1;
}

/* the BL at 0x11c1a8 lands here (stack arguments: v, out) */
void ft_hook(uint32_t a, uint32_t b, int oct, int flag, const uint32_t *v, uint32_t *out) {
    st_calls++;
    if (!ft_on || out != v + 4 || b != FT_B || oct != 3 || flag != 0) {
        st_pre++;
        goto engine;
    }
    const uint8_t *fr = (const uint8_t *)v - FR_V;
    uintptr_t tg = rd_ptr(fr + FR_TG), set = rd_ptr(fr + FR_SET);
    int j = rd_i32((uintptr_t)fr + FR_J), i = rd_i32((uintptr_t)fr + FR_I), k = rd_i32((uintptr_t)fr + FR_K);
    if (!fb.valid || fb.gen != ft_gen || fb.tg != tg || fb.set != set || j < fb.r0 || j >= fb.r0 + fb.w) {
        if (ft_fail_gen == ft_gen || !ft_make(tg, set, j)) {
            ft_fail_gen = ft_gen;
            st_nobatch++;
            goto engine;
        }
    }
    if ((unsigned)i >= (unsigned)fb.ni || (unsigned)k >= (unsigned)fb.nk) {
        st_pre++;
        goto engine;
    }
    int t = j - fb.r0;
    size_t c = (size_t)t * fb.ni + i;
    if (!fb.ok[c]) {
        st_cell++;
        goto engine;
    }
    if (a != fb.sc[k] || v[0] != fb.xs[i * fb.nk + k] || v[1] != fb.ys[t * fb.nk + k] || v[2] != fb.zz[k]) {
        st_key++;
        goto engine;
    }
    const uint32_t *o = fb.out + (c * fb.nk + k) * 3;
    out[0] = o[0];
    out[1] = o[1];
    out[2] = o[2];
    st_hit++;
    return;
engine:
    ft_orig(a, b, oct, flag, v, out);
}

/* the add_flora veneer calls this before jumping on (registers saved there) */
void ft_enter(void) {
    ft_gen++;
    fb.valid = 0;
    ft_owner_tid = eh_tid();
}

/* warband.c setup_scene_hook, after setup_battle_scene (game thread) */
void enghot_setup_end(void) {
    if (fb.mem) {
        free_warband(fb.mem);
        fb.mem = NULL;
        fb.cap = 0;
    }
    fb.valid = 0;
    ft_gen++;
    if (!st_calls)
        return;
    uint32_t eng = st_calls - st_hit;
    sceClibPrintf("[enghot] add_flora noise: %u calls, %u from the table, %u by the engine (no table %u, cell %u,"
                  " inputs %u, other %u) | %u tables %u rows (worker %u rows), %u cells, %u ms on the game thread,"
                  " %u KB | floorf %s\n",
                  st_calls, st_hit, eng, st_nobatch, st_cell, st_key, st_pre, st_batch, st_rows, st_rows_wk, st_cells,
                  st_us / 1000, st_kb, ff_on > 0 ? "fast" : "newlib");
    st_calls = st_hit = st_nobatch = st_cell = st_key = st_pre = st_batch = st_rows = st_us = st_kb = 0;
    st_rows_wk = st_cells = 0;
}

#ifndef ENGHOT_HOST
static uint32_t bl_to(uintptr_t at, uintptr_t to) {
    return 0xEB000000u | ((uint32_t)((int32_t)(to - (at + 8)) >> 2) & 0x00FFFFFFu);
}
static int bl_reach(uintptr_t at, uintptr_t to) {
    int32_t d = (int32_t)(to - (at + 8));
    return d >= -(32 << 20) && d < (32 << 20) && !(d & 3);
}
static void put32(uintptr_t at, uint32_t v) {
    kuKernelCpuUnrestrictedMemcpy((void *)at, &v, 4);
}

/* patch.c so_patch, before loadprof_patch */
void enghot_patch(void) {
    if (ff_on < 0)
        ff_on = !port_flag("nofastfloor");
    if (port_flag("noflturb")) {
        sceClibPrintf("[enghot] add_flora noise table off (noflturb); floorf %s\n", ff_on ? "fast" : "newlib (nofastfloor)");
        return;
    }
    uintptr_t tb = so_mod.text_base;
    static const uint32_t af[4] = { 0xde398, 0xde3ac, 0xde3c0, 0xde3d4 };
    /* the frame slots ft_hook reads and the call's argument setup, as in the disassembly */
    static const struct { uint32_t off, w; } chk[] = {
        { 0x11bdb4, 0xE58D1064 }, { 0x11bef0, 0xE58D3014 }, { 0x11bf94, 0xE58D20B4 }, { 0x11c030, 0xE58D60B0 },
        { 0x11c150, 0xE58D1040 }, { 0x11c154, 0xE28D10C0 }, { 0x11c184, 0xE58D1000 }, { 0x11c188, 0xE28D10D0 },
        { 0x11c18c, 0xE58D1004 }, { 0x11c15c, 0xE3A02003 }, { 0x11c164, 0xE3A03000 }, { 0x11c190, 0xE309199A },
        { 0x11c194, 0xE3431F19 }, { 0x11c180, 0xE5940014 },
    };
    int bad = *(uint32_t *)(tb + FT_CALL) != bl_to(tb + FT_CALL, tb + FT_TURB);
    for (int n = 0; n < 4; n++)
        bad |= *(uint32_t *)(tb + af[n]) != bl_to(tb + af[n], tb + FT_FLORA);
    for (unsigned n = 0; n < sizeof(chk) / sizeof(chk[0]); n++)
        bad |= *(uint32_t *)(tb + chk[n].off) != chk[n].w;
    if (bad || so_mod.patch_head + 48 > so_mod.patch_base + so_mod.patch_size) {
        sceClibPrintf("[enghot] add_flora noise table NOT installed (%s)\n", bad ? "site mismatch" : "no patch room");
        return;
    }
    uint32_t *vn = (uint32_t *)so_mod.patch_head;
    if (!bl_reach(tb + FT_CALL, (uintptr_t)vn) || !bl_reach(tb + af[0], (uintptr_t)&vn[2]) ||
        !bl_reach(tb + af[3], (uintptr_t)&vn[2])) {
        sceClibPrintf("[enghot] add_flora noise table NOT installed (veneer out of BL range)\n");
        return;
    }
    so_mod.patch_head += 48;
    vn[0] = 0xE51FF004; /* ldr pc, [pc, #-4]           -> ft_hook (lr = 0x11c1ac) */
    vn[1] = (uint32_t)(uintptr_t)&ft_hook;
    vn[2] = 0xE92D500F; /* push {r0-r3, ip, lr}                                       */
    vn[3] = 0xE59FC008; /* ldr ip, [pc, #8]            = vn[7]                        */
    vn[4] = 0xE12FFF3C; /* blx ip                      ft_enter                       */
    vn[5] = 0xE8BD500F; /* pop {r0-r3, ip, lr}         lr = the original bl + 4       */
    vn[6] = 0xE59FF000; /* ldr pc, [pc, #0]            = vn[8]: add_flora (loadprof)  */
    vn[7] = (uint32_t)(uintptr_t)&ft_enter;
    vn[8] = (uint32_t)(tb + FT_FLORA);
    kuKernelFlushCaches(vn, 48);
    ft_orig = (turb_fn)(tb + FT_TURB);
    ft_mt = !port_flag("noflturbmt");
    ft_on = 1;
    for (int n = 0; n < 4; n++)
        put32(tb + af[n], bl_to(tb + af[n], (uintptr_t)&vn[2]));
    put32(tb + FT_CALL, bl_to(tb + FT_CALL, (uintptr_t)vn));
    sceClibPrintf("[enghot] add_flora noise table on (worker %s); floorf %s\n", ft_mt ? "on" : "off (noflturbmt)",
                  ff_on ? "fast" : "newlib (nofastfloor)");
}
#endif

#ifdef ENGHOT_HOST
/* host test: install without code patching */
void enghot_host_init(turb_fn orig, int mt) {
    ft_orig = orig;
    ft_mt = mt;
    ft_on = 1;
}
#endif
