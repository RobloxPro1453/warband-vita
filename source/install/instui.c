/* instui.c - see instui.h. */
#include "instui.h"
#include "instfont.h"
#include <string.h>
#include <psp2/display.h>
#include <psp2/kernel/sysmem.h>

#define FB_BYTES (UI_W * UI_H * 4)
#define FB_ALLOC ((FB_BYTES + 0x3FFFF) & ~0x3FFFF) /* 256 KB units */

static SceUID fb_blk = -1;
static uint32_t *fb[2];
static int back;

int ui_init(void) {
    if (fb_blk >= 0)
        return 0;
    fb_blk = sceKernelAllocMemBlock("inst_fb", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 2 * FB_ALLOC, NULL);
    if (fb_blk < 0)
        return -1;
    void *base = NULL;
    if (sceKernelGetMemBlockBase(fb_blk, &base) < 0 || !base) {
        sceKernelFreeMemBlock(fb_blk);
        fb_blk = -1;
        return -2;
    }
    fb[0] = base;
    fb[1] = (uint32_t *)((uint8_t *)base + FB_ALLOC);
    memset(base, 0, 2 * FB_ALLOC);
    back = 1;
    SceDisplayFrameBuf p = { sizeof(p), fb[0], UI_W, SCE_DISPLAY_PIXELFORMAT_A8B8G8R8, UI_W, UI_H };
    sceDisplaySetFrameBuf(&p, SCE_DISPLAY_SETBUF_NEXTFRAME);
    return 0;
}

static int fb_late; /* VITA3K_BUILD: freed by ui_release_late after vitaGL set its own buffers */

static void fb_free(void) {
    sceKernelFreeMemBlock(fb_blk);
    fb_blk = -1;
    fb[0] = fb[1] = NULL;
}

void ui_fini(void) {
    if (fb_blk < 0)
        return;
#ifdef VITA3K_BUILD
    /* Vita3K ignores a NULL framebuffer and goes on reading the old block: freeing it crashed the
     * emulator (host SIGSEGV in a test run). Keep it until vitaGL has set its own buffers. */
    fb_late = 1;
    return;
#endif
    /* black screen first: the display must not scan out a freed block (SDK: NULL blacks the output) */
    sceDisplaySetFrameBuf(NULL, SCE_DISPLAY_SETBUF_NEXTFRAME);
    sceDisplayWaitVblankStart();
    sceDisplayWaitVblankStart();
    fb_free();
}

void ui_release_late(void) {
    if (fb_late && fb_blk >= 0) {
        sceDisplayWaitVblankStart();
        sceDisplayWaitVblankStart();
        fb_free();
    }
    fb_late = 0;
}

void ui_present(void) {
    if (fb_blk < 0)
        return;
    SceDisplayFrameBuf p = { sizeof(p), fb[back], UI_W, SCE_DISPLAY_PIXELFORMAT_A8B8G8R8, UI_W, UI_H };
    sceDisplaySetFrameBuf(&p, SCE_DISPLAY_SETBUF_NEXTFRAME);
    sceDisplayWaitVblankStart();
    back ^= 1;
}

void ui_clear(uint32_t c) {
    ui_rect(0, 0, UI_W, UI_H, c);
}

void ui_rect(int x, int y, int w, int h, uint32_t c) {
    if (fb_blk < 0)
        return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > UI_W) w = UI_W - x;
    if (y + h > UI_H) h = UI_H - y;
    if (w <= 0 || h <= 0)
        return;
    uint32_t *d = fb[back] + (size_t)y * UI_W + x;
    for (int j = 0; j < h; j++, d += UI_W)
        for (int i = 0; i < w; i++)
            d[i] = c;
}

static const instfont *font_of(int f) {
    return f == UI_TITLE ? &instfont_title : &instfont_body;
}

int ui_line_h(int f) {
    const instfont *ft = font_of(f);
    return ft->asc + ft->desc + 4;
}

/* next code point of UTF-8 s (advances *s); '?' for anything malformed */
static uint32_t utf8_next(const char **s) {
    const uint8_t *p = (const uint8_t *)*s;
    uint32_t c = *p++;
    if (c >= 0x80) {
        int n = (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : 0;
        uint32_t v = n == 1 ? c & 0x1F : n == 2 ? c & 0x0F : c & 0x07;
        if (!n)
            v = '?';
        for (int i = 0; i < n; i++) {
            if ((*p & 0xC0) != 0x80) {
                v = '?';
                break;
            }
            v = (v << 6) | (*p++ & 0x3F);
        }
        c = v;
    }
    *s = (const char *)p;
    return c;
}

static const instfont_glyph *glyph(const instfont *f, uint32_t cp) {
    for (int i = 0; i < f->n; i++)
        if (f->g[i].cp == cp)
            return &f->g[i];
    return cp == '?' ? NULL : glyph(f, '?');
}

int ui_text_w(int f, const char *s) {
    const instfont *ft = font_of(f);
    int w = 0;
    while (*s) {
        const instfont_glyph *g = glyph(ft, utf8_next(&s));
        if (g)
            w += g->adv;
    }
    return w;
}

static inline uint32_t blend(uint32_t d, uint32_t c, unsigned a) { /* a 0..15 */
    if (a >= 15)
        return c;
    uint32_t out = 0xFF000000u;
    for (int sh = 0; sh < 24; sh += 8) {
        unsigned dv = (d >> sh) & 0xFF, cv = (c >> sh) & 0xFF;
        out |= ((dv * (15 - a) + cv * a) / 15) << sh;
    }
    return out;
}

int ui_text(int x, int y, int f, uint32_t c, const char *s) {
    const instfont *ft = font_of(f);
    int x0 = x;
    while (*s) {
        const instfont_glyph *g = glyph(ft, utf8_next(&s));
        if (!g)
            continue;
        if (fb_blk >= 0 && g->w) {
            const uint8_t *bits = ft->bits + g->off;
            for (int j = 0; j < g->h; j++) {
                int py = y + g->y + j;
                if (py < 0 || py >= UI_H)
                    continue;
                uint32_t *row = fb[back] + (size_t)py * UI_W;
                for (int i = 0; i < g->w; i++) {
                    int px = x + g->x + i;
                    unsigned k = (unsigned)(j * g->w + i);
                    unsigned a = (bits[k >> 1] >> ((k & 1) * 4)) & 15;
                    if (a && px >= 0 && px < UI_W)
                        row[px] = blend(row[px], c, a);
                }
            }
        }
        x += g->adv;
    }
    return x - x0;
}

int ui_text_wrap(int x, int y, int w, int f, uint32_t c, const char *s) {
    int lh = ui_line_h(f), h = 0;
    char line[256];
    while (*s) {
        if (*s == '\n') {
            s++;
            h += lh;
            continue;
        }
        /* longest run of whole words that fits */
        size_t best = 0, i = 0;
        for (;;) {
            size_t j = i;
            while (s[j] && s[j] != ' ' && s[j] != '\n')
                j++;
            if (j >= sizeof(line))
                break;
            memcpy(line, s, j);
            line[j] = 0;
            if (ui_text_w(f, line) > w && best)
                break;
            best = j;
            if (!s[j] || s[j] == '\n')
                break;
            i = j + 1;
        }
        if (!best) { /* one word longer than the line: cut it */
            best = strlen(s);
            if (best >= sizeof(line))
                best = sizeof(line) - 1;
        }
        memcpy(line, s, best);
        line[best] = 0;
        ui_text(x, y + h, f, c, line);
        h += lh;
        s += best;
        while (*s == ' ')
            s++;
        if (*s == '\n')
            s++;
    }
    return h;
}
