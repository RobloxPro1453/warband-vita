/*
 * convshot.c - test capture of the frames around the first Talk (the "green boxes" flash).
 *
 * Armed only when ux0:data/warband/convshot exists at boot (port_flag, one listing). Missing:
 * convshot_state stays 0 and eglSwapBuffers_mt pays one compare per swap.
 * Armed: ~2.1 MB malloc once. Every swap (presenting thread, after the swap) copies the frame
 * the display shows next (sceDisplayGetFrameBuf NEXTFRAME, as shot.req) at every 4th pixel and
 * row into a ring of 16 (240x136 RGB565). The trigger is the first of
 *   - the first Conversation_window::activate (tapconfirm.c cact_hook), at that swap;
 *   - the engine's touch-zone debug meshes being created ([touchrect], tapconfirm.c tac_hook),
 *     at that swap + 3 (the queued mesh is drawn and shown a few swaps later).
 * After the trigger swap the next 4 swaps are copied at every 2nd pixel (480x272), then the
 * remote thread (main.c) writes ux0:data/warband/convshot_00..15.bmp (ring, oldest first),
 * convshot_16..19.bmp (after) and convshot.txt (swap, fb.base, pre/post per file, plus the
 * touchrect / tap / activate swaps), frees the buffers and disarms. One capture per launch.
 * A repeated fb.base in convshot.txt means the display showed the same buffer twice.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/kernel/clib.h>
#include <psp2/display.h>
#include <psp2/io/fcntl.h>

#include "bootcuts.h"

#ifdef WARBAND_RELEASE
/* Release: no test capture. Empty entry points for tapconfirm.c. */
void convshot_init(void) {}
void convshot_event(int what, uint32_t swap) { (void)what; (void)swap; }
#else
#define CS_RING 16
#define CS_POST 4
#define RW 240
#define RH 136
#define PW 480
#define PH 272

volatile int convshot_state; /* 0 off, 1 ring, 2 post, 3 ready to write, 4 done */
static uint16_t *ring, *post;
static struct { uint32_t swap; uint32_t base; } ring_meta[CS_RING], post_meta[CS_POST];
static unsigned head, n_post;
static volatile uint32_t trig_swap;
static volatile uint32_t touchrect_swap, tap_swap, act_swap;

void convshot_init(void) {
    if (!port_flag("convshot"))
        return;
    ring = malloc(sizeof(uint16_t) * RW * RH * CS_RING);
    post = malloc(sizeof(uint16_t) * PW * PH * CS_POST);
    if (!ring || !post) {
        free(ring);
        free(post);
        ring = post = NULL;
        sceClibPrintf("[convshot] no memory, not armed\n");
        return;
    }
    convshot_state = 1;
    sceClibPrintf("[convshot] armed: %u pre-frames %ux%u, %u post-frames %ux%u, %u KB\n", CS_RING, RW, RH, CS_POST,
                  PW, PH, (unsigned)((sizeof(uint16_t) * (RW * RH * CS_RING + PW * PH * CS_POST)) >> 10));
}

/* tapconfirm.c events (any thread); the trigger is the first one that asks for it. */
void convshot_event(int what, uint32_t swap) {
    if (what == 0 && !touchrect_swap)
        touchrect_swap = swap;
    else if (what == 1)
        tap_swap = swap;
    else if (what == 2 && !act_swap)
        act_swap = swap;
    if (convshot_state != 1 || trig_swap)
        return;
    if (what == 0)
        trig_swap = swap + 3;
    else if (what == 2)
        trig_swap = swap;
}

static int grab(uint16_t *dst, int step, int dw, int dh, uint32_t *base_out) {
    SceDisplayFrameBuf fb = { .size = sizeof(fb) };
    if (sceDisplayGetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME) < 0 || !fb.base || fb.width > 960 ||
        fb.pixelformat != SCE_DISPLAY_PIXELFORMAT_A8B8G8R8)
        return 0;
    *base_out = (uint32_t)(uintptr_t)fb.base;
    int w = (int)fb.width / step, h = (int)fb.height / step;
    if (w > dw) w = dw;
    if (h > dh) h = dh;
    const uint32_t *px = fb.base;
    for (int y = 0; y < dh; y++) {
        uint16_t *o = dst + y * dw;
        if (y >= h) {
            memset(o, 0, dw * 2);
            continue;
        }
        const uint32_t *line = px + (size_t)y * step * fb.pitch;
        for (int x = 0; x < dw; x++) {
            uint32_t c = x < w ? line[x * step] : 0; /* A8B8G8R8 */
            o[x] = (uint16_t)(((c >> 3) & 0x1f) << 11 | ((c >> 10) & 0x3f) << 5 | ((c >> 19) & 0x1f));
        }
    }
    return 1;
}

/* eglSwapBuffers_mt, after the swap, only while convshot_state is 1 or 2. */
void convshot_swap(uint32_t sw) {
    if (convshot_state == 1) {
        if (!trig_swap || sw <= trig_swap) {
            unsigned i = head++ % CS_RING;
            ring_meta[i].swap = sw;
            if (!grab(ring + (size_t)i * RW * RH, 4, RW, RH, &ring_meta[i].base))
                ring_meta[i].base = 0;
            return;
        }
        convshot_state = 2;
    }
    if (convshot_state == 2) {
        unsigned i = n_post++;
        post_meta[i].swap = sw;
        if (!grab(post + (size_t)i * PW * PH, 2, PW, PH, &post_meta[i].base))
            post_meta[i].base = 0;
        if (n_post >= CS_POST) {
            __sync_synchronize();
            convshot_state = 3;
        }
    }
}

/* main.c */
int bmp_write(const char *path, int w, int h, void (*row)(int y, uint8_t *bgr, void *ctx), void *ctx);

struct img565 { const uint16_t *px; int w; };
static void row565(int y, uint8_t *o, void *ctx) {
    const struct img565 *im = ctx;
    const uint16_t *l = im->px + (size_t)y * im->w;
    for (int x = 0; x < im->w; x++) {
        uint16_t c = l[x];
        uint8_t r = (c >> 11) & 0x1f, g = (c >> 5) & 0x3f, b = c & 0x1f;
        o[x * 3 + 0] = (uint8_t)(b << 3 | b >> 2); /* BMP: B, G, R */
        o[x * 3 + 1] = (uint8_t)(g << 2 | g >> 4);
        o[x * 3 + 2] = (uint8_t)(r << 3 | r >> 2);
    }
}

/* Remote thread: write and disarm once the capture is complete. */
void convshot_poll(void) {
    if (convshot_state != 3)
        return;
    __sync_synchronize();
    char path[64], txt[2048];
    int o = 0, files = 0;
    unsigned have = head < CS_RING ? head : CS_RING;
    o += sceClibSnprintf(txt + o, sizeof(txt) - o, "n swap fb_base kind size\n");
    for (unsigned k = 0; k < have; k++) {
        unsigned i = (head - have + k) % CS_RING;
        sceClibSnprintf(path, sizeof(path), "ux0:data/warband/convshot_%02u.bmp", k);
        struct img565 im = { ring + (size_t)i * RW * RH, RW };
        files += bmp_write(path, RW, RH, row565, &im);
        o += sceClibSnprintf(txt + o, sizeof(txt) - o, "%02u %u %08X pre %ux%u\n", k, (unsigned)ring_meta[i].swap,
                             (unsigned)ring_meta[i].base, RW, RH);
    }
    for (unsigned i = 0; i < n_post; i++) {
        sceClibSnprintf(path, sizeof(path), "ux0:data/warband/convshot_%02u.bmp", CS_RING + i);
        struct img565 im = { post + (size_t)i * PW * PH, PW };
        files += bmp_write(path, PW, PH, row565, &im);
        o += sceClibSnprintf(txt + o, sizeof(txt) - o, "%02u %u %08X post %ux%u\n", CS_RING + i,
                             (unsigned)post_meta[i].swap, (unsigned)post_meta[i].base, PW, PH);
    }
    o += sceClibSnprintf(txt + o, sizeof(txt) - o, "trigger %u touchrect %u tap %u activate %u\n",
                         (unsigned)trig_swap, (unsigned)touchrect_swap, (unsigned)tap_swap, (unsigned)act_swap);
    SceUID fd = sceIoOpen("ux0:data/warband/convshot.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd >= 0) {
        sceIoWrite(fd, txt, o);
        sceIoClose(fd);
    }
    free(ring);
    free(post);
    ring = post = NULL;
    convshot_state = 4;
    sceClibPrintf("[convshot] wrote %d files (trigger swap %u, touchrect %u, tap %u, activate %u)\n", files,
                  (unsigned)trig_swap, (unsigned)touchrect_swap, (unsigned)tap_swap, (unsigned)act_swap);
}
#endif /* !WARBAND_RELEASE */
