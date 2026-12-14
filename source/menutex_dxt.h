/*
 * menutex_dxt.h - block helpers for menutex.c (plain C, no Vita headers: the host test
 * extras/scripts/menutex_test.c includes it too).
 *
 * mt_flip_level: what rglDDS_loader::load_from_file_in_memoryESsPKvj (0x1d7370) does to every
 * compressed level before the engine uploads it: block rows in reverse order (memcpy per row,
 * 0x1d7808) and, for levels at least 3 texels high and one block wide, the 4 texel rows inside
 * each block reversed: DXT1 index bytes 4<->7, 5<->6 (0x1d782c); DXT3 alpha rows 0<->6, 1<->7,
 * 2<->4, 3<->5 and colour 12<->15, 13<->14 (0x1d789c); DXT5 the four 12-bit alpha index rows of
 * bytes 2..7 and colour 12<->15, 13<->14 (0x1d7944). The data menutex.c reads from main/Textures
 * is the DDS layout, so it is flipped the same way before the upload.
 *
 * mt_dxt3_to_dxt1: a DXT3 level whose alpha is 0xFF everywhere, as DXT1 at half the size with the
 * same colours. A DXT3 colour block is always decoded with 4 colours; DXT1 uses 4 colours only when
 * c0 > c1. c0 < c1: the endpoints are swapped and every index flips its low bit (0<->1, 2<->3: the
 * 1/3 and 2/3 mixes swap with the endpoints). c0 == c1: every DXT3 colour is c0, so all indices 0
 * (index 3 would be transparent black in DXT1's 3-colour mode).
 */
#ifndef MENUTEX_DXT_H
#define MENUTEX_DXT_H
#include <stdint.h>
#include <string.h>

enum { MT_DXT1 = 1, MT_DXT3 = 3, MT_DXT5 = 5 };

static inline void mt_swap8(uint8_t *a, uint8_t *b) {
    uint8_t t = *a;
    *a = *b;
    *b = t;
}

static inline void mt_flip_block(uint8_t *b, int kind) {
    uint8_t *c = b;
    if (kind == MT_DXT3) {
        mt_swap8(b + 0, b + 6);
        mt_swap8(b + 1, b + 7);
        mt_swap8(b + 2, b + 4);
        mt_swap8(b + 3, b + 5);
        c = b + 8;
    } else if (kind == MT_DXT5) {
        uint64_t bits = 0;
        for (int k = 0; k < 6; k++)
            bits |= (uint64_t)b[2 + k] << (8 * k);
        uint64_t r0 = bits & 0xfff, r1 = (bits >> 12) & 0xfff, r2 = (bits >> 24) & 0xfff, r3 = (bits >> 36) & 0xfff;
        bits = r3 | r2 << 12 | r1 << 24 | r0 << 36;
        for (int k = 0; k < 6; k++)
            b[2 + k] = (uint8_t)(bits >> (8 * k));
        c = b + 8;
    }
    mt_swap8(c + 4, c + 7);
    mt_swap8(c + 5, c + 6);
}

/* In place, one level of w x h texels. */
static inline void mt_flip_level(uint8_t *d, int w, int h, int kind) {
    int bpb = kind == MT_DXT1 ? 8 : 16;
    int bw = (w + 3) / 4, bh = (h + 3) / 4, line = bw * bpb;
    int inner = h >= 3 && line >= 8;
    uint8_t tmp[16];
    for (int y = 0; y < bh / 2; y++) {
        uint8_t *top = d + y * line, *bot = d + (bh - 1 - y) * line;
        for (int x = 0; x < line; x += bpb) {
            memcpy(tmp, top + x, bpb);
            memcpy(top + x, bot + x, bpb);
            memcpy(bot + x, tmp, bpb);
        }
    }
    if (!inner)
        return;
    for (int i = 0; i < bw * bh; i++)
        mt_flip_block(d + i * bpb, kind);
}

/* 1 if every DXT3 alpha nibble of the level is 15. */
static inline int mt_dxt3_opaque(const uint8_t *d, int nblocks) {
    for (int i = 0; i < nblocks; i++) {
        const uint8_t *a = d + i * 16;
        for (int k = 0; k < 8; k++)
            if (a[k] != 0xFF)
                return 0;
    }
    return 1;
}

/* In place: block i (16 B at 16 i) becomes 8 B at 8 i. Returns the DXT1 byte size. */
static inline int mt_dxt3_to_dxt1(uint8_t *d, int nblocks) {
    for (int i = 0; i < nblocks; i++) {
        uint8_t c[8];
        memcpy(c, d + i * 16 + 8, 8);
        uint16_t c0 = (uint16_t)(c[0] | c[1] << 8), c1 = (uint16_t)(c[2] | c[3] << 8);
        uint32_t idx = c[4] | c[5] << 8 | c[6] << 16 | (uint32_t)c[7] << 24;
        if (c0 < c1) {
            uint16_t t = c0;
            c0 = c1;
            c1 = t;
            idx ^= 0x55555555u;
        } else if (c0 == c1) {
            idx = 0;
        }
        uint8_t *o = d + i * 8;
        o[0] = (uint8_t)c0;
        o[1] = (uint8_t)(c0 >> 8);
        o[2] = (uint8_t)c1;
        o[3] = (uint8_t)(c1 >> 8);
        o[4] = (uint8_t)idx;
        o[5] = (uint8_t)(idx >> 8);
        o[6] = (uint8_t)(idx >> 16);
        o[7] = (uint8_t)(idx >> 24);
    }
    return nblocks * 8;
}

#endif
