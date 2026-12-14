/* Downscale a single-level DXT1/3/5 image by 2^s on the CPU (box filter,
 * simple bounding-box re-encode). Used for DDS files that ship without
 * mipmaps (menu backgrounds, story pictures, loading screens): the usual
 * "upload a smaller mip" trick has nothing to pick from for them.          */
#include <stdint.h>
#include <string.h>

#define FMT_DXT1_RGB  0x83F0
#define FMT_DXT1_RGBA 0x83F1
#define FMT_DXT3      0x83F2
#define FMT_DXT5      0x83F3

static void rgb565(uint16_t c, int *r, int *g, int *b) {
    *r = ((c >> 11) & 31) * 255 / 31;
    *g = ((c >> 5) & 63) * 255 / 63;
    *b = (c & 31) * 255 / 31;
}

static void decode_block(const uint8_t *blk, int fmt, uint8_t out[16][4]) {
    const uint8_t *cb = (fmt == FMT_DXT1_RGB || fmt == FMT_DXT1_RGBA) ? blk : blk + 8;
    uint16_t c0 = cb[0] | cb[1] << 8, c1 = cb[2] | cb[3] << 8;
    int pal[4][4];
    rgb565(c0, &pal[0][0], &pal[0][1], &pal[0][2]);
    rgb565(c1, &pal[1][0], &pal[1][1], &pal[1][2]);
    pal[0][3] = pal[1][3] = pal[2][3] = 255;
    int four = c0 > c1 || cb != blk;
    for (int k = 0; k < 3; k++) {
        if (four) {
            pal[2][k] = (2 * pal[0][k] + pal[1][k]) / 3;
            pal[3][k] = (pal[0][k] + 2 * pal[1][k]) / 3;
        } else {
            pal[2][k] = (pal[0][k] + pal[1][k]) / 2;
            pal[3][k] = 0;
        }
    }
    pal[3][3] = four ? 255 : 0;
    uint32_t idx = cb[4] | cb[5] << 8 | cb[6] << 16 | (uint32_t)cb[7] << 24;
    for (int i = 0; i < 16; i++) {
        int *p = pal[(idx >> (2 * i)) & 3];
        out[i][0] = p[0]; out[i][1] = p[1]; out[i][2] = p[2]; out[i][3] = p[3];
    }
    if (fmt == FMT_DXT3) {
        for (int i = 0; i < 16; i++) {
            int a = (blk[i / 2] >> (4 * (i & 1))) & 15;
            out[i][3] = a * 17;
        }
    } else if (fmt == FMT_DXT5) {
        int a[8];
        a[0] = blk[0]; a[1] = blk[1];
        if (a[0] > a[1]) {
            for (int k = 1; k < 7; k++) a[k + 1] = ((7 - k) * a[0] + k * a[1]) / 7;
        } else {
            for (int k = 1; k < 5; k++) a[k + 1] = ((5 - k) * a[0] + k * a[1]) / 5;
            a[6] = 0; a[7] = 255;
        }
        uint64_t bits = 0;
        for (int k = 0; k < 6; k++) bits |= (uint64_t)blk[2 + k] << (8 * k);
        for (int i = 0; i < 16; i++)
            out[i][3] = a[(bits >> (3 * i)) & 7];
    }
}

static uint16_t to565(int r, int g, int b) {
    return (uint16_t)(((r * 31 + 127) / 255) << 11 | ((g * 63 + 127) / 255) << 5 | ((b * 31 + 127) / 255));
}

static void encode_color(uint8_t px[16][4], int dxt1_alpha, uint8_t *o) {
    int mn[3] = { 255, 255, 255 }, mx[3] = { 0, 0, 0 }, any_t = 0;
    for (int i = 0; i < 16; i++) {
        if (dxt1_alpha && px[i][3] < 128) { any_t = 1; continue; }
        for (int k = 0; k < 3; k++) {
            if (px[i][k] < mn[k]) mn[k] = px[i][k];
            if (px[i][k] > mx[k]) mx[k] = px[i][k];
        }
    }
    if (mn[0] > mx[0]) { memset(mn, 0, sizeof(mn)); memset(mx, 0, sizeof(mx)); }
    uint16_t c0 = to565(mx[0], mx[1], mx[2]), c1 = to565(mn[0], mn[1], mn[2]);
    int three = any_t;
    if (three) { if (c0 > c1) { uint16_t t = c0; c0 = c1; c1 = t; } }
    else if (c0 < c1) { uint16_t t = c0; c0 = c1; c1 = t; }
    int pal[4][3];
    rgb565(c0, &pal[0][0], &pal[0][1], &pal[0][2]);
    rgb565(c1, &pal[1][0], &pal[1][1], &pal[1][2]);
    for (int k = 0; k < 3; k++) {
        if (!three) {
            pal[2][k] = (2 * pal[0][k] + pal[1][k]) / 3;
            pal[3][k] = (pal[0][k] + 2 * pal[1][k]) / 3;
        } else {
            pal[2][k] = (pal[0][k] + pal[1][k]) / 2;
            pal[3][k] = 0;
        }
    }
    uint32_t idx = 0;
    for (int i = 0; i < 16; i++) {
        int best = 0, bd = 1 << 30;
        if (three && px[i][3] < 128) { best = 3; }
        else {
            for (int j = 0; j < (three ? 3 : 4); j++) {
                int d = 0;
                for (int k = 0; k < 3; k++) { int e = px[i][k] - pal[j][k]; d += e * e; }
                if (d < bd) { bd = d; best = j; }
            }
        }
        idx |= (uint32_t)best << (2 * i);
    }
    o[0] = c0; o[1] = c0 >> 8; o[2] = c1; o[3] = c1 >> 8;
    o[4] = idx; o[5] = idx >> 8; o[6] = idx >> 16; o[7] = idx >> 24;
}

static void encode_block(uint8_t px[16][4], int fmt, uint8_t *o) {
    if (fmt == FMT_DXT1_RGB || fmt == FMT_DXT1_RGBA) {
        encode_color(px, fmt == FMT_DXT1_RGBA, o);
        return;
    }
    if (fmt == FMT_DXT3) {
        for (int i = 0; i < 8; i++)
            o[i] = (px[2 * i][3] * 15 + 127) / 255 | ((px[2 * i + 1][3] * 15 + 127) / 255) << 4;
    } else {
        int mn = 255, mx = 0;
        for (int i = 0; i < 16; i++) {
            if (px[i][3] < mn) mn = px[i][3];
            if (px[i][3] > mx) mx = px[i][3];
        }
        int a[8];
        a[0] = mx; a[1] = mn;
        for (int k = 1; k < 7; k++) a[k + 1] = ((7 - k) * a[0] + k * a[1]) / 7;
        uint64_t bits = 0;
        for (int i = 0; i < 16; i++) {
            int best = 0, bd = 1 << 30;
            for (int j = 0; j < 8; j++) {
                int d = px[i][3] - a[j]; d *= d;
                if (d < bd) { bd = d; best = j; }
            }
            bits |= (uint64_t)best << (3 * i);
        }
        o[0] = mx; o[1] = mn;
        for (int k = 0; k < 6; k++) o[2 + k] = bits >> (8 * k);
    }
    encode_color(px, 0, o + 8);
}

/* Source w x h (multiples of 4 << s), output (w >> s) x (h >> s) into dst.
 * Returns the output byte size, or 0 if the format/size is not supported. */
int dxt_downscale(int fmt, const uint8_t *src, int w, int h, int s, uint8_t *dst, int dst_cap) {
    int bpb = (fmt == FMT_DXT1_RGB || fmt == FMT_DXT1_RGBA) ? 8 : (fmt == FMT_DXT3 || fmt == FMT_DXT5) ? 16 : 0;
    int f = 1 << s, nw = w >> s, nh = h >> s;
    if (!bpb || s < 1 || s > 3 || (w & 3) || (h & 3) || (nw & 3) || (nh & 3) || nw < 4 || nh < 4)
        return 0;
    int out_size = (nw / 4) * (nh / 4) * bpb;
    if (out_size > dst_cap)
        return 0;
    int sbw = w / 4;
    uint8_t *o = dst;
    for (int oby = 0; oby < nh / 4; oby++) {
        for (int obx = 0; obx < nw / 4; obx++) {
            uint32_t acc[16][4];
            memset(acc, 0, sizeof(acc));
            /* Output block (obx, oby) covers f x f source blocks. */
            for (int sy = 0; sy < f; sy++) {
                for (int sx = 0; sx < f; sx++) {
                    int bx = obx * f + sx, by = oby * f + sy;
                    uint8_t px[16][4];
                    decode_block(src + (by * sbw + bx) * bpb, fmt, px);
                    for (int i = 0; i < 16; i++) {
                        /* Source pixel (bx*4 + i%4, by*4 + i/4) -> output pixel. */
                        int ox = ((sx * 4 + (i & 3)) / f), oy = ((sy * 4 + (i >> 2)) / f);
                        uint32_t *a = acc[oy * 4 + ox];
                        a[0] += px[i][0]; a[1] += px[i][1]; a[2] += px[i][2]; a[3] += px[i][3];
                    }
                }
            }
            uint8_t px[16][4];
            int n = f * f;
            for (int i = 0; i < 16; i++)
                for (int k = 0; k < 4; k++)
                    px[i][k] = (acc[i][k] + n / 2) / n;
            encode_block(px, fmt, o);
            o += bpb;
        }
    }
    return out_size;
}
