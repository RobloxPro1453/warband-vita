/*
 * perfgpu.c - where the GL thread waits for the GPU, [gpu] line every 10 s.
 *
 * vitaGL's GXM calls are wrapped at link time (-Wl,--wrap, CMakeLists.txt). Per GL frame:
 *   scenes  sceGxmBeginScene calls (1 for the display + 1 per render-to-texture pass)
 *   begin   time in sceGxmBeginScene (waits for the target's previous fragment work)
 *   end     time in sceGxmEndScene (blocks when the vertex/fragment rings or the parameter
 *           buffer are full: GPU behind on this frame)
 *   dq      time in sceGxmDisplayQueueAddEntry (blocks while the display queue is full:
 *           GPU behind by whole frames)
 *   finish  sceGxmFinish / sceGxmNotificationWait (vitaGL syncs: glFinish, buffer reuse)
 * Then what the frames asked of the GPU (gl_mt.c): triangles per frame, split by program
 * (skinned = uses matWorldArray, discard = fragment shader with discard) and blend/FBO state.
 */
#include <stdint.h>
#include <psp2/gxm.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/clib.h>

int __real_sceGxmBeginScene(SceGxmContext *context, unsigned int flags, const SceGxmRenderTarget *renderTarget,
                            const SceGxmValidRegion *validRegion, SceGxmSyncObject *vertexSyncObject,
                            SceGxmSyncObject *fragmentSyncObject, const SceGxmColorSurface *colorSurface,
                            const SceGxmDepthStencilSurface *depthStencil);
int __real_sceGxmEndScene(SceGxmContext *context, const SceGxmNotification *vertexNotification,
                          const SceGxmNotification *fragmentNotification);
int __real_sceGxmDisplayQueueAddEntry(SceGxmSyncObject *oldBuffer, SceGxmSyncObject *newBuffer, const void *callbackData);
void __real_sceGxmFinish(SceGxmContext *context);
int __real_sceGxmNotificationWait(const SceGxmNotification *notification);

enum { W_BEGIN, W_END, W_DQ, W_FINISH, W_N };
/* stall watchdog: the GL thread is inside one of these calls (exit only when it is not) */
volatile int gxm_inside;
volatile const char *gxm_last;
static const char *const w_name[W_N] = { "sceGxmBeginScene", "sceGxmEndScene", "sceGxmDisplayQueueAddEntry",
                                         "sceGxmFinish/NotificationWait" };
static volatile uint32_t w_us[W_N], w_n[W_N], w_max[W_N];
static uint32_t w_us_last[W_N], w_n_last[W_N];

#define WRAP_T0() __sync_fetch_and_add(&gxm_inside, 1); uint32_t t0_ = sceKernelGetProcessTimeLow()
#define WRAP_T1(i) do { \
        uint32_t d_ = sceKernelGetProcessTimeLow() - t0_; \
        gxm_last = w_name[i]; __sync_fetch_and_sub(&gxm_inside, 1); \
        w_us[i] += d_; w_n[i]++; \
        if (d_ > w_max[i]) w_max[i] = d_; \
    } while (0)

int __wrap_sceGxmBeginScene(SceGxmContext *context, unsigned int flags, const SceGxmRenderTarget *renderTarget,
                            const SceGxmValidRegion *validRegion, SceGxmSyncObject *vertexSyncObject,
                            SceGxmSyncObject *fragmentSyncObject, const SceGxmColorSurface *colorSurface,
                            const SceGxmDepthStencilSurface *depthStencil) {
    WRAP_T0();
    int r = __real_sceGxmBeginScene(context, flags, renderTarget, validRegion, vertexSyncObject, fragmentSyncObject,
                                    colorSurface, depthStencil);
    WRAP_T1(W_BEGIN);
    return r;
}

int __wrap_sceGxmEndScene(SceGxmContext *context, const SceGxmNotification *vertexNotification,
                          const SceGxmNotification *fragmentNotification) {
    WRAP_T0();
    int r = __real_sceGxmEndScene(context, vertexNotification, fragmentNotification);
    WRAP_T1(W_END);
    return r;
}

int __wrap_sceGxmDisplayQueueAddEntry(SceGxmSyncObject *oldBuffer, SceGxmSyncObject *newBuffer, const void *callbackData) {
    WRAP_T0();
    int r = __real_sceGxmDisplayQueueAddEntry(oldBuffer, newBuffer, callbackData);
    WRAP_T1(W_DQ);
    return r;
}

void __wrap_sceGxmFinish(SceGxmContext *context) {
    WRAP_T0();
    __real_sceGxmFinish(context);
    WRAP_T1(W_FINISH);
}

int __wrap_sceGxmNotificationWait(const SceGxmNotification *notification) {
    WRAP_T0();
    int r = __real_sceGxmNotificationWait(notification);
    WRAP_T1(W_FINISH);
    return r;
}

typedef struct {
    uint32_t tri, tri_skin, tri_disc, tri_blend, tri_fbo;
    uint32_t draws, draws_skin, draws_disc, draws_blend, fbo_binds, skipped_test;
    int noskin, fragtest;
} gl_mt_tri_stats_t;
void gl_mt_take_tri_stats(gl_mt_tri_stats_t *out); /* gl_mt.c, resets */
extern unsigned shmip_fast_n, shmip_finished_n; /* gl_mt_gen.c: shadow-target glGenerateMipmap calls, totals */

/* perfthr_tick (GL thread), once per 10 s window */
void perfgpu_line(unsigned frames) {
    if (!frames)
        frames = 1;
    uint32_t us[W_N], n[W_N], mx[W_N];
    for (int i = 0; i < W_N; i++) {
        uint32_t u = w_us[i], c = w_n[i];
        us[i] = u - w_us_last[i];
        n[i] = c - w_n_last[i];
        w_us_last[i] = u;
        w_n_last[i] = c;
        mx[i] = w_max[i];
        w_max[i] = 0;
    }
    gl_mt_tri_stats_t t;
    gl_mt_take_tri_stats(&t);
#define MS(x) ((x) / frames / 1000), (((x) / frames / 100) % 10)
    sceClibPrintf("[gpu] wait ms/frame: begin %u.%u end %u.%u dq %u.%u finish %u.%u (%u calls) | max ms begin %u end %u "
                  "dq %u finish %u | scenes/fr %u.%u fbo binds/fr %u | tris K/fr %u (skin %u, discard %u, blend %u, "
                  "fbo %u) draws/fr %u (skin %u, discard %u, blend %u) | [shmip] fast %u, finished %u%s%s\n",
                  MS(us[W_BEGIN]), MS(us[W_END]), MS(us[W_DQ]), MS(us[W_FINISH]), n[W_FINISH],
                  mx[W_BEGIN] / 1000, mx[W_END] / 1000, mx[W_DQ] / 1000, mx[W_FINISH] / 1000,
                  n[W_BEGIN] / frames, (n[W_BEGIN] * 10 / frames) % 10, t.fbo_binds / frames,
                  t.tri / frames / 1000, t.tri_skin / frames / 1000, t.tri_disc / frames / 1000,
                  t.tri_blend / frames / 1000, t.tri_fbo / frames / 1000,
                  t.draws / frames, t.draws_skin / frames, t.draws_disc / frames, t.draws_blend / frames,
                  shmip_fast_n, shmip_finished_n, t.noskin ? " TEST gpu_noskin: skinned draws skipped" : "",
                  t.fragtest ? " TEST gpu_fragtest: 64x64 scissor" : "");
#undef MS
}
