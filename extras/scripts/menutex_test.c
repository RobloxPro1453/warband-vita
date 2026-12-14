/*
 * Host test of source/menutex_dxt.h (and the low copy menutex.c makes with dxtscale.c).
 * menutex_test <Textures dir> <vtex dir> [preview dir]
 *  1. flip: mt_flip_level against a byte-for-byte copy of the engine's flip (rglDDS_loader
 *     in_memory 0x1d7370, written out from the disassembly), and flip twice = identity, for the
 *     two menu files and random DXT1/3/5 levels.
 *  2. DXT3 -> DXT1: every texel of the decoded DXT1 equals the decoded DXT3 (main_menu_nord and
 *     random opaque blocks, c0 < c1, c0 == c1 and c0 > c1).
 *  3. low copy: dxt_downscale of the flipped full level (what menutex.c keeps for missions)
 *     against the flipped vtex copy (what the engine uploads at boot today): bytes and PSNR.
 *  4. optional previews (PPM): full and low, unflipped, for a visual check.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "menutex_dxt.h"
#include "dxtscale.c" /* decode_block, dxt_downscale */

static uint8_t *load(const char *path, long *n) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        exit(2);
    }
    fseek(f, 0, SEEK_END);
    *n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(*n);
    if (fread(b, 1, *n, f) != (size_t)*n)
        exit(2);
    fclose(f);
    return b;
}

/* The engine's loop, transcribed: rows copied bottom-up (dst row = rows-1-y), then for each block of
 * the row the byte swaps of 0x1d782c (DXT1, block 8), 0x1d789c (DXT3 alpha/colour), 0x1d7944 (DXT5). */
static void engine_flip(const uint8_t *src, uint8_t *dst, int w, int h, int kind) {
    int bs = kind == MT_DXT1 ? 8 : 16, line = ((w + 3) / 4) * bs, rows = (h + 3) / 4;
    for (int y = 0; y < rows; y++) {
        uint8_t *r = dst + (rows - 1 - y) * line;
        memcpy(r, src + y * line, line);
        if (!(h >= 3 && line >= 8))
            continue;
        for (int b = 0; b < line / bs; b++) {
            uint8_t *o = r + b * bs, t;
#define SW(a, c) (t = o[a], o[a] = o[c], o[c] = t)
            if (kind == MT_DXT1) {
                SW(4, 7);
                SW(5, 6);
            } else if (kind == MT_DXT3) {
                SW(0, 6); SW(1, 7); SW(2, 4); SW(3, 5);
                SW(12, 15); SW(13, 14);
            } else {
                /* 0x1d7944: r6 = b6 | b7 << 8, r2 = b3 | b4 << 8 */
                unsigned r6 = o[6] | o[7] << 8, r2 = o[3] | o[4] << 8;
                unsigned n2 = (r6 >> 4) & 0xff;
                unsigned n3 = (((r6 >> 4) | (unsigned)o[5] << 12) >> 8) & 0xff;
                unsigned n4 = ((o[5] | r6 << 8) >> 4) & 0xff;
                unsigned n5 = (r2 >> 4) & 0xff;
                unsigned n6 = (((r2 >> 4) | (unsigned)o[2] << 12) >> 8) & 0xff;
                unsigned n7 = ((o[2] | r2 << 8) >> 4) & 0xff;
                o[2] = n2; o[3] = n3; o[4] = n4; o[5] = n5; o[6] = n6; o[7] = n7;
                SW(12, 15); SW(13, 14);
            }
#undef SW
        }
    }
}

static int kind_of(uint32_t fourcc) {
    return fourcc == 0x31545844 ? MT_DXT1 : fourcc == 0x33545844 ? MT_DXT3 : fourcc == 0x35545844 ? MT_DXT5 : 0;
}
static int gl_of(int kind) { return kind == MT_DXT1 ? FMT_DXT1_RGBA : kind == MT_DXT3 ? FMT_DXT3 : FMT_DXT5; }

static void decode_img(const uint8_t *d, int w, int h, int fmt, uint8_t *rgba) {
    int bpb = (fmt == FMT_DXT1_RGB || fmt == FMT_DXT1_RGBA) ? 8 : 16;
    for (int by = 0; by < h / 4; by++)
        for (int bx = 0; bx < w / 4; bx++) {
            uint8_t px[16][4];
            decode_block(d + (by * (w / 4) + bx) * bpb, fmt, px);
            for (int i = 0; i < 16; i++)
                memcpy(rgba + ((by * 4 + i / 4) * w + bx * 4 + i % 4) * 4, px[i], 4);
        }
}

static double psnr(const uint8_t *a, const uint8_t *b, int npx) {
    double se = 0;
    for (int i = 0; i < npx; i++)
        for (int k = 0; k < 3; k++) {
            double e = (double)a[i * 4 + k] - b[i * 4 + k];
            se += e * e;
        }
    if (se == 0)
        return INFINITY;
    return 10 * log10(255.0 * 255.0 / (se / (npx * 3.0)));
}

static void ppm(const char *dir, const char *name, const uint8_t *rgba, int w, int h, int unflip) {
    if (!dir)
        return;
    char p[512];
    snprintf(p, sizeof(p), "%s/%s.ppm", dir, name);
    FILE *f = fopen(p, "wb");
    if (!f)
        return;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int y = 0; y < h; y++) {
        int sy = unflip ? h - 1 - y : y;
        for (int x = 0; x < w; x++)
            fwrite(rgba + (sy * w + x) * 4, 1, 3, f);
    }
    fclose(f);
}

static int fails;
#define CHECK(c, ...)                                                                                                  \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fails++;                                                                                                   \
            printf("FAIL: " __VA_ARGS__);                                                                              \
            printf("\n");                                                                                              \
        }                                                                                                              \
    } while (0)

static uint32_t rng = 12345;
static uint8_t rnd8(void) {
    rng = rng * 1103515245u + 12345u;
    return rng >> 16;
}

static void random_tests(void) {
    for (int kind = 1; kind <= 5; kind += 2) {
        if (kind != MT_DXT1 && kind != MT_DXT3 && kind != MT_DXT5)
            continue;
        int w = 64, h = 36, bs = kind == MT_DXT1 ? 8 : 16, n = (w / 4) * (h / 4) * bs; /* odd block-row count */
        uint8_t *a = malloc(n), *b = malloc(n), *c = malloc(n);
        for (int i = 0; i < n; i++)
            a[i] = rnd8();
        memcpy(b, a, n);
        mt_flip_level(b, w, h, kind);
        engine_flip(a, c, w, h, kind);
        CHECK(!memcmp(b, c, n), "random DXT%d flip differs from the engine's", kind);
        mt_flip_level(b, w, h, kind);
        CHECK(!memcmp(a, b, n), "random DXT%d flip twice is not identity", kind);
        free(a);
        free(b);
        free(c);
    }
    /* DXT3 -> DXT1 on random opaque blocks, with the three endpoint orders */
    int nb = 3000, cases[3] = { 0, 0, 0 };
    uint8_t *d = malloc(nb * 16), *o = malloc(nb * 16);
    for (int i = 0; i < nb; i++) {
        uint8_t *bk = d + i * 16;
        memset(bk, 0xFF, 8);
        for (int k = 8; k < 16; k++)
            bk[k] = rnd8();
        if (i % 3 == 1) { bk[10] = bk[8]; bk[11] = bk[9]; } /* c0 == c1 */
        uint16_t c0 = bk[8] | bk[9] << 8, c1 = bk[10] | bk[11] << 8;
        cases[c0 > c1 ? 0 : c0 == c1 ? 1 : 2]++;
    }
    memcpy(o, d, nb * 16);
    int got = mt_dxt3_to_dxt1(o, nb);
    CHECK(got == nb * 8, "transcode size");
    int bad = 0;
    for (int i = 0; i < nb; i++) {
        uint8_t p3[16][4], p1[16][4];
        decode_block(d + i * 16, FMT_DXT3, p3);
        decode_block(o + i * 8, FMT_DXT1_RGBA, p1);
        if (memcmp(p3, p1, sizeof(p3)))
            bad++;
    }
    CHECK(!bad, "random DXT3->DXT1: %d of %d blocks decode differently", bad, nb);
    printf("random: flip DXT1/3/5 = engine, twice = identity; DXT3->DXT1 %d blocks (c0>c1 %d, c0==c1 %d, c0<c1 %d), "
           "%d differ\n", nb, cases[0], cases[1], cases[2], bad);
    free(d);
    free(o);
}

static void file_test(const char *tdir, const char *vdir, const char *pdir, const char *name) {
    char p[512];
    long n, vn;
    snprintf(p, sizeof(p), "%s/%s.dds", tdir, name);
    uint8_t *f = load(p, &n);
    uint32_t *h = (uint32_t *)f;
    int w = h[4], hh = h[3], kind = kind_of(h[21]), bs = kind == MT_DXT1 ? 8 : 16, nblk = (w / 4) * (hh / 4);
    int level0 = nblk * bs;
    CHECK(kind && 128 + level0 <= n, "%s header", name);
    uint8_t *orig = f + 128;
    uint8_t *mine = malloc(level0), *eng = malloc(level0);
    memcpy(mine, orig, level0);
    mt_flip_level(mine, w, hh, kind);
    engine_flip(orig, eng, w, hh, kind);
    CHECK(!memcmp(mine, eng, level0), "%s: flip differs from the engine's", name);

    /* what menutex.c uploads */
    int fmt = gl_of(kind), up = level0, opaque = 0;
    uint8_t *rgba_full = malloc(w * hh * 4), *rgba_up = malloc(w * hh * 4);
    decode_img(eng, w, hh, fmt, rgba_full);
    if (kind == MT_DXT3 && mt_dxt3_opaque(mine, nblk)) {
        opaque = 1;
        up = mt_dxt3_to_dxt1(mine, nblk);
        fmt = FMT_DXT1_RGBA;
    }
    decode_img(mine, w, hh, fmt, rgba_up);
    int diff = 0;
    for (int i = 0; i < w * hh; i++)
        if (memcmp(rgba_full + i * 4, rgba_up + i * 4, 4))
            diff++;
    CHECK(!diff, "%s: %d texels of the uploaded level differ from the engine's full level", name, diff);

    /* low copy (menutex.c: dxt_downscale to 256) vs. the boot upload (vtex copy, flipped by the engine) */
    int s = 0;
    while ((w >> s) > 256 || (hh >> s) > 256)
        s++;
    int lw = w >> s, lh = hh >> s, cap = (lw / 4) * (lh / 4) * (fmt == FMT_DXT1_RGBA ? 8 : 16);
    uint8_t *lo = malloc(cap);
    int lo_n = dxt_downscale(fmt, mine, w, hh, s, lo, cap);
    CHECK(lo_n == cap, "%s: low copy size %d (cap %d)", name, lo_n, cap);
    snprintf(p, sizeof(p), "%s/%s.dds", vdir, name);
    uint8_t *v = load(p, &vn);
    uint32_t *vh = (uint32_t *)v;
    int vw = vh[4], vhh = vh[3], vk = kind_of(vh[21]), vbs = vk == MT_DXT1 ? 8 : 16, vl0 = (vw / 4) * (vhh / 4) * vbs;
    uint8_t *vf = malloc(vl0), *rgba_v = malloc(vw * vhh * 4), *rgba_lo = malloc(lw * lh * 4);
    engine_flip(v + 128, vf, vw, vhh, vk);
    decode_img(vf, vw, vhh, gl_of(vk), rgba_v);
    decode_img(lo, lw, lh, fmt, rgba_lo);
    /* the same box filter on the full level, unencoded, as the reference */
    uint8_t *rgba_box = malloc(lw * lh * 4);
    int f2 = 1 << s;
    for (int y = 0; y < lh; y++)
        for (int x = 0; x < lw; x++)
            for (int k = 0; k < 4; k++) {
                unsigned acc = 0;
                for (int dy = 0; dy < f2; dy++)
                    for (int dx = 0; dx < f2; dx++)
                        acc += rgba_full[((y * f2 + dy) * w + x * f2 + dx) * 4 + k];
                rgba_box[(y * lw + x) * 4 + k] = (acc + f2 * f2 / 2) / (f2 * f2);
            }
    double p_lo = -1, p_v = -1;
    int same = -1;
    if (vw == lw && vhh == lh) {
        p_lo = psnr(rgba_lo, rgba_box, lw * lh);
        p_v = psnr(rgba_v, rgba_box, lw * lh);
        same = vk == kind_of(fmt == FMT_DXT1_RGBA ? 0x31545844 : h[21]) && !memcmp(vf, lo, lo_n);
    }
    /* full level magnified like the low one would be: what the upgrade buys on screen */
    uint8_t *rgba_lo_up = calloc(w * hh, 4);
    for (int y = 0; y < hh; y++)
        for (int x = 0; x < w; x++)
            memcpy(rgba_lo_up + (y * w + x) * 4, rgba_lo + ((y >> s) * lw + (x >> s)) * 4, 4);
    printf("%s: %dx%d DXT%d%s, flip = engine, uploaded %d KB (%s), texels differing from the original: %d; "
           "low copy %dx%d %d KB, boot copy %dx%d DXT%d %ld B; PSNR vs box filter: low copy %.2f dB, boot copy %.2f dB, "
           "low copy %s the boot copy; full vs low (nearest) %.2f dB\n",
           name, w, hh, kind, opaque ? " (alpha all 0xFF)" : "", up / 1024, opaque ? "DXT1" : "as is", diff, lw, lh,
           lo_n / 1024, vw, vhh, vk, vn, p_lo, p_v, same == 1 ? "byte-identical to" : "differs from",
           psnr(rgba_full, rgba_lo_up, w * hh));
    ppm(pdir, name, rgba_up, w, hh, 1);
    char nm[128];
    snprintf(nm, sizeof(nm), "%s_low", name);
    ppm(pdir, nm, rgba_lo, lw, lh, 1);
    free(f); free(v); free(mine); free(eng); free(lo); free(vf);
    free(rgba_full); free(rgba_up); free(rgba_v); free(rgba_lo); free(rgba_box); free(rgba_lo_up);
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s <Textures dir> <vtex dir> [preview dir]\n", argv[0]);
        return 2;
    }
    random_tests();
    file_test(argv[1], argv[2], argc > 3 ? argv[3] : NULL, "escape_menu");
    file_test(argv[1], argv[2], argc > 3 ? argv[3] : NULL, "main_menu_nord");
    printf("%s (%d failures)\n", fails ? "FAILED" : "OK", fails);
    return fails ? 1 : 0;
}
