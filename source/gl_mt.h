#ifndef WARBAND_GL_MT_H
#define WARBAND_GL_MT_H
// Warband calls GL from two threads: directx_thread draws, and
// Render3DEnvironment_thread destroys meshes (rglMesh::~rglMesh -> glDeleteBuffers)
// while it loads. On Android only directx_thread ever makes the EGL context
// current, so the loader's calls do nothing there (Android engine). In
// vitaGL they freed buffers the renderer was still drawing with (GXM invalid
// pointer errors). So: the thread that makes the context current owns GL,
// and calls from any other thread are dropped, exactly like on Android.
// The lock and per-thread bindings stay as a second line of defence (and for the
// time before the owner is known).
//
// There is no command queue: every wrapper runs vitaGL inline on the calling thread.
//
// Fast path: once boot is over and the owner has presented a frame, the owner
// skips the lock and the per-thread bookkeeping (gl_mt_fast()). Nothing else can reach
// vitaGL then: other threads are dropped before the lock. With the fast path on, the
// wrappers also drop calls that change nothing (same binding, same enable state, same
// uniform value, same texture parameter): vitaGL state is a pure function of the GL
// calls it got, so skipping a call that sets a value it already holds draws the same.
#include <stdint.h>
#include <vitaGL.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>

void gl_mt_init(void);
int gl_mt_enter_slow(const char *fn); /* 0: caller is not the GL owner, skip the call */
void gl_mt_leave_slow(void);
void gl_mt_claim(void);
void gl_mt_drain_deferred(void); /* owner thread, after the swap */
void gl_mt_frame_end(void);      /* owner thread, end of eglSwapBuffers_mt */
void gl_mt_note_upload(void); /* texture data uploaded: sync transfers before the next draw */

/* filter caches the generated wrappers must keep right */
void gl_mt_uniforms_forget(void);          /* program linked/deleted: uniform locations may be reused */
void gl_mt_tex_forget(GLuint id);          /* texture id (re)created, deleted or re-specified */
void gl_mt_tex_forget_bound(GLenum target);/* the texture bound on the active unit */
/* "this texture already has its vitaGL mip chain" (glGenerateMipmap_mt skips the glFinish) */
void gl_mt_mip_forget(GLuint id);
void gl_mt_mip_forget_bound(GLenum target); /* level 0 re-specified */
int gl_mt_mip_bound_has(GLenum target);
void gl_mt_mip_bound_mark(GLenum target);

/* 0: off, 1: owner by sceKernelGetThreadId, 2: owner by TPIDRURO (per-thread TLS register) */
extern volatile int gl_mt_fast_mode;
extern volatile uintptr_t gl_mt_owner_key;

static inline __attribute__((always_inline)) uintptr_t gl_mt_tp(void) {
    uintptr_t v;
    __asm__("mrc p15, 0, %0, c13, c0, 3" : "=r"(v));
    return v;
}

static inline __attribute__((always_inline)) int gl_mt_fast(void) {
    int m = gl_mt_fast_mode;
    if (__builtin_expect(m == 2, 1))
        return gl_mt_tp() == gl_mt_owner_key;
    if (m == 1)
        return (uintptr_t)sceKernelGetThreadId() == gl_mt_owner_key;
    return 0;
}

static inline __attribute__((always_inline)) int gl_mt_enter(const char *fn) {
    if (gl_mt_fast())
        return 1;
    return gl_mt_enter_slow(fn);
}

static inline __attribute__((always_inline)) void gl_mt_leave(void) {
    if (gl_mt_fast())
        return;
    gl_mt_leave_slow();
}

#ifdef WARBAND_RELEASE
/* release: no [glt] line, so no timing and no counters (a skipped call just returns) */
#define GLT_CALL(cat, mask, call) do { call; } while (0)
#define GLT_SKIP(cat) do { } while (0)
#else
/* GL-thread timing ([glt] line every 10 s, gl_mt_perf_line). Every (mask+1)-th call that
 * reaches vitaGL is timed with sceKernelGetProcessTimeLow; totals are scaled up. */
enum { GLT_DRAW, GLT_UNIF, GLT_STATE, GLT_MISC, GLT_N };
typedef struct {
    unsigned calls, skips, timed, us;
} glt_cat_t;
extern glt_cat_t glt[GLT_N];
#define GLT_MASK_DRAW 7
#define GLT_MASK_UNIF 31
#define GLT_MASK_STATE 31
#define GLT_MASK_MISC 0
#define GLT_CALL(cat, mask, call) do { \
        if ((++glt[cat].calls & (mask)) == 0) { \
            uint32_t _glt_t0 = sceKernelGetProcessTimeLow(); \
            call; \
            glt[cat].us += sceKernelGetProcessTimeLow() - _glt_t0; \
            glt[cat].timed++; \
        } else { \
            call; \
        } \
    } while (0)
#define GLT_SKIP(cat) (glt[cat].skips++)
#endif
#endif
