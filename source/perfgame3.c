/*
 * perfgame3.c - 53v53 critical path (display + GL serial part), GL post-serial probes,
 * three visible options (default OFF). Compiled without fast-math (CMakeLists.txt) so every
 * float operation rounds exactly like the engine's VFP code.
 *
 * Exact changes (default on, each with an off file in ux0:data/warband/):
 *  1. m2m in C (nom2mc). rglMesh::render_mesh_to_mesh 0x1df0a4 (CPU batching of small pieces into
 *     a per-material mesh, 411 calls/frame at 53v53, ~4.1 ms of display) as C: same vertex
 *     transform, same corner copy, same normal rotation and colour multiply (x/255 from a table
 *     filled with the same division, so the same bits), same appends. The vectors grow only through
 *     the engine's own helpers (0xaca1c vertices, 0xac614 corners, 0xac458 faces) and only when the
 *     capacity is used up, so contents and capacities are what the engine would have.
 *  2. m2m corners/faces on the worker (nom2masync). Inside the mission scene's rglScene::render the
 *     game thread does the vertex part (the 1000-vertex cap test in rglMesh::render reads only the
 *     target's vertex count) and queues the corner/face part (FIFO, one consumer at a time under a
 *     lock, so every target gets its appends in call order). The worker (taken for the palette job,
 *     perfgame2.c) consumes it; the game thread drains what is left at the end of the scene render,
 *     before rglRender_context::reset_rc, before a mesh destructor and before any engine fallback.
 *     The merged meshes are first read by the GL thread's render_all, after display.
 *  3. Index buffer upload straight from the faces vector (noibdirect). fill_buffers P1 copied every
 *     face halfword by halfword into the staging buffer (0x1ed754) and passed the staging buffer to
 *     glBufferData, which copies it again. The patch passes the faces vector itself: same bytes.
 *  4. rglMesh::set_vb_callback in C (novbc), the vertex buffer fill of P1: same words in the same
 *     places (pure copies, bytes -> float like the engine). Meshes with >= 256 corners (was
 *     512: the ~395-corner map party icons stayed on the GL thread) are split with the worker by
 *     corner ranges of 128 (novbmt); every output word is written by one thread. PLD prefetch
 *     of the corners ahead.
 *  5. World map morph cap (visible, test and release builds; off in test builds: nomorphcap).
 *     Every visible animated party icon was re-morphed on the CPU in rglMesh::check_deform_to_time
 *     (0x1de428, from rglMesh::render 0x1de058) and re-uploaded in fill_buffers on every frame, also
 *     with the map paused: Party::tick sets the deform time from rgl_cur_msec[0] (real time). Outside
 *     missions the hook leaves a mesh at its last pose (no deform, +0x1a8 and the dirty byte +0x210
 *     untouched, so no re-upload) when the map is paused (Game::tick ran, game time rgl_cur_msec[1]
 *     did not move), when less than 1 key has passed (never on a wrap, t < last), or when this
 *     frame's deform budget (12, test builds: file morphcap = N) is used up. Within the budget the
 *     icons with the largest (key time behind) / (distance to camera + 1) go first (threshold from
 *     the previous frame's candidates) and a stagger slot (period ~ 2 x candidates / budget) gives
 *     every icon a turn; slot turns may pass the budget (hard cap 2 x budget per frame), so no icon
 *     waits longer than one period. The cost per frame stays the same with 20 or 200 parties.
 *     Party icons are per-party reference copies (setup_party_icon: create_reference_copy), so the
 *     per-mesh times are the party's own. set_base_to_morph's call and render's call on the base
 *     mesh (0x1de050) always go to the engine.
 * Check files (measurement, delete after one battle): m2mchk (engine and C build the same merge
 * into two scratch meshes, compared byte for byte), vbchk (engine fills a scratch buffer, compared).
 *
 * Visible options (default OFF; file content = threshold):
 *  attfar  D   bone attachments (weapons, shields, quivers, scabbards) farther than D m are not drawn
 *  attsmall P  bone attachments smaller than ~P pixels on screen are not drawn
 *  attdry      with attfar/attsmall: only count what would be dropped ([gth6] att), draw everything
 *  m2mcap  N   CPU batching cap (engine 1000 vertices): fewer merges, more draws (or the reverse)
 * Attachments that carry a light or particle systems are always drawn.
 *
 * Measurement only: glpostspin N (perfgame2.c, busy wait N ms after render_all), glserialspin
 * (2 ms busy wait inside render_all's serial part).
 */
#include <stdint.h>
#include "devflag.h" /* release build: switch files */
#include <string.h>
#include <stdlib.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/clib.h>
#include <psp2/io/stat.h>
#include <psp2/io/fcntl.h>
#include <so_util/so_util.h>
#include <kubridge.h>
#include "hitch.h" /* hz_n[HZ_GTICK] (Game::tick calls) */
#ifdef VITA3K_BUILD
#define kuKernelCpuUnrestrictedMemcpy(d, s, n) sceClibMemcpy((d), (s), (n))
#endif
#pragma GCC optimize("no-fast-math")

extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);
void free_warband(void *p);
extern volatile int pg_sample;
int pg2_wk_split(int job, void (*fn)(void *ctx, int i), void *ctx, int n); /* perfgame2.c */

#define NOW() sceKernelGetProcessTimeLow()
#define W12P uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5, uint32_t a6, \
             uint32_t a7, uint32_t a8, uint32_t a9, uint32_t a10, uint32_t a11
#define W12A a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11
#define W4P uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3
#define W4A a0, a1, a2, a3

static uint32_t take(volatile uint32_t *v, uint32_t *last) {
    uint32_t x = *v, d = x - *last;
    *last = x;
    return d;
}
static int file_int(const char *path, int def, int *exists) {
#ifdef WARBAND_RELEASE
    (void)path; /* release: no switch files; attfar/attsmall/m2mcap stay off */
    *exists = 0;
    return def;
#endif
    SceIoStat st;
    *exists = sceIoGetstat(path, &st) >= 0;
    if (!*exists)
        return def;
    char b[16] = { 0 };
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0)
        return def;
    int n = sceIoRead(fd, b, sizeof(b) - 1);
    sceIoClose(fd);
    if (n <= 0)
        return def;
    int v = 0, any = 0;
    for (int i = 0; i < n && b[i] >= '0' && b[i] <= '9'; i++) {
        v = v * 10 + (b[i] - '0');
        any = 1;
    }
    return any ? v : def;
}

/* ============================== m2m ============================================================ */
typedef void (*eng_m2m_t)(uint8_t *t, const uint8_t *s, const float *f);
static eng_m2m_t m2m_eng;
static void (*v_vert_app)(uint8_t **vec, unsigned n);   /* vector<rglMesh_vertex>::_M_default_append */
static void (*v_corner_aux)(uint8_t **vec, const void *c); /* vector<rglCorner>::_M_emplace_back_aux */
static void (*v_face_app)(uint8_t **vec, unsigned n);   /* vector<rglMesh_face>::_M_default_append */
static float t255[256];
static int m2mc_on, m2ma_on, m2m_chk;

static volatile uint32_t mm_async, mm_sync, mm_eng, mm_eng_mat, mm_eng_self, mm_v, mm_c, mm_f;
static volatile uint32_t mm_full, mm_close_left, mm_close_us, mm_close_n, mm_w_items, mm_w_us;
static volatile uint32_t mm_drain_ext, mm_chk_n, mm_chk_bad;
static uint32_t mm_async_l, mm_sync_l, mm_eng_l, mm_eng_mat_l, mm_eng_self_l, mm_v_l, mm_c_l, mm_f_l;
static uint32_t mm_full_l, mm_close_left_l, mm_close_us_l, mm_close_n_l, mm_w_items_l, mm_w_us_l;
static uint32_t mm_drain_ext_l, mm_chk_n_l, mm_chk_bad_l;

static inline const uint8_t *own_c(const uint8_t *m) { /* +0x191: owns corners/vertices */
    while (!m[0x191])
        m = *(const uint8_t *const *)(m + 0xa0);
    return m;
}
static inline const uint8_t *own_f(const uint8_t *m) { /* +0x190: owns faces */
    while (!m[0x190])
        m = *(const uint8_t *const *)(m + 0xa0);
    return m;
}

/* vertex loop 0x1df1d0..0x1df290 + add_vertex 0xf16b8 (its fast path is dead: always
 * _M_default_append(1), which constructs in place while capacity lasts) */
static void m2m_verts(uint8_t *t, const uint8_t *vo, const float *f) {
    uint8_t **vec = (uint8_t **)(t + 0x16c);
    for (unsigned i = 0;; i++) {
        const uint8_t *vb = *(uint8_t *const *)(vo + 0x16c), *ve = *(uint8_t *const *)(vo + 0x170);
        if (i >= (unsigned)(ve - vb) / 24)
            break;
        const float *p = (const float *)(vb + i * 24 + 12);
        float x = p[0], y = p[1], z = p[2];
        float o[3];
        o[0] = f[12] + ((f[0] * x + f[4] * y) + f[8] * z);
        o[1] = f[13] + ((f[1] * x + f[5] * y) + f[9] * z);
        o[2] = f[14] + ((f[2] * x + f[6] * y) + f[10] * z);
        uint8_t *end = vec[1];
        if ((uint32_t)(vec[2] - end) < 24) {
            unsigned cnt = (unsigned)(end - vec[0]) / 24;
            v_vert_app(vec, 1);
            end = vec[0] + cnt * 24;
        } else {
            vec[1] = end + 24;
        }
        memcpy(end, o, 12);
        memcpy(end + 12, o, 12);
    }
}

/* corner loop 0x1df320..0x1df4f0 and face loop 0x1df56c..0x1df664 */
static void m2m_cf(uint8_t *t, const uint8_t *co, const uint8_t *fo, uint32_t oldv, uint32_t col, const float *f) {
    uint8_t **cv = (uint8_t **)(t + 0x154), **fv = (uint8_t **)(t + 0x184);
    uint32_t oldc = (uint32_t)(cv[1] - cv[0]) / 72;
    unsigned nc = 0, nf = 0;
    if (*(uint8_t *const *)(co + 0x154) != *(uint8_t *const *)(co + 0x158)) {
        const float m0 = t255[col & 255], m1 = t255[(col >> 8) & 255], m2 = t255[(col >> 16) & 255], m3 = t255[col >> 24];
        for (unsigned i = 0;; i++) {
            const uint8_t *cb = *(uint8_t *const *)(co + 0x154), *ce = *(uint8_t *const *)(co + 0x158);
            if (i >= (unsigned)(ce - cb) / 72)
                break;
            const uint8_t *s = cb + i * 72;
            uint32_t c[18];
            memcpy(c, s, 72);
            uint16_t ix;
            memcpy(&ix, (uint8_t *)c + 0x38, 2);
            ix = (uint16_t)(ix + oldv);
            memcpy((uint8_t *)c + 0x38, &ix, 2);
            float n[3], r[3];
            memcpy(n, s + 0x24, 12);
            r[0] = (f[0] * n[0] + f[4] * n[1]) + f[8] * n[2];
            r[1] = (f[1] * n[0] + f[5] * n[1]) + f[9] * n[2];
            r[2] = (f[2] * n[0] + f[6] * n[1]) + f[10] * n[2];
            memcpy((uint8_t *)c + 0x24, r, 12);
            uint32_t cc = c[15];
            uint32_t u3 = (uint32_t)((m3 * t255[cc >> 24]) * 256.0f);
            uint32_t u2 = (uint32_t)((m2 * t255[(cc >> 16) & 255]) * 256.0f);
            uint32_t u1 = (uint32_t)((m1 * t255[(cc >> 8) & 255]) * 256.0f);
            uint32_t u0 = (uint32_t)((m0 * t255[cc & 255]) * 256.0f);
            c[15] = (u3 < 255 ? u3 << 24 : 0xff000000u) | (u2 < 255 ? u2 << 16 : 0xff0000u) |
                    (u1 < 255 ? u1 << 8 : 0xff00u) | (u0 < 255 ? u0 : 255u);
            uint8_t *end = cv[1];
            if (end == cv[2]) {
                v_corner_aux(cv, c);
            } else {
                memcpy(end, c, 72);
                cv[1] = end + 72;
            }
            nc++;
        }
    }
    for (unsigned k = 0;; k++) {
        const uint8_t *fb = *(uint8_t *const *)(fo + 0x184), *fe = *(uint8_t *const *)(fo + 0x188);
        if (k >= (unsigned)(fe - fb) / 6)
            break;
        const uint16_t *s = (const uint16_t *)(fb + k * 6);
        uint16_t w[3] = { (uint16_t)(s[0] + oldc), (uint16_t)(s[1] + oldc), (uint16_t)(s[2] + oldc) };
        uint8_t *end = fv[1];
        if ((uint32_t)(fv[2] - end) < 6) {
            unsigned cnt = (unsigned)(end - fv[0]) / 6;
            v_face_app(fv, 1);
            end = fv[0] + cnt * 6;
        } else {
            fv[1] = end + 6;
        }
        memcpy(end, w, 6);
        nf++;
    }
    mm_c += nc;
    mm_f += nf;
}

/* ---- async queue -------------------------------------------------------------------------------- */
#define MQ_N 512
struct mq_item {
    uint8_t *t;
    const uint8_t *co, *fo;
    uint32_t oldv, col;
    float f[11];
};
static struct mq_item mq[MQ_N];
static volatile uint32_t mq_head, mq_tail; /* consumer / producer counters */
static volatile int mq_lock, mq_open;
static uint32_t mq_fpscr;
/* the thread that opened the window (game thread, mission rglScene::render). The queue has one
 * producer: an m2m on any other thread inside the window (the GL thread renders tableau scenes
 * for a waiting game thread, then render_all reads those batch meshes at once) stays synchronous. */
static volatile SceUID mq_owner;

/* caller holds mq_lock */
static unsigned mq_consume(void) {
    unsigned k = 0;
    uint32_t old;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(old));
    __asm__ volatile("vmsr fpscr, %0" : : "r"(mq_fpscr));
    for (;;) {
        uint32_t h = mq_head;
        if (h == mq_tail)
            break;
        __sync_synchronize();
        struct mq_item *it = &mq[h & (MQ_N - 1)];
        m2m_cf(it->t, it->co, it->fo, it->oldv, it->col, it->f);
        __sync_synchronize();
        mq_head = h + 1;
        k++;
    }
    __asm__ volatile("vmsr fpscr, %0" : : "r"(old));
    return k;
}
/* any thread: process everything queued (waits while another consumer holds the lock) */
static void mq_drain(void) {
    if (mq_head == mq_tail)
        return;
    while (!__sync_bool_compare_and_swap(&mq_lock, 0, 1))
        ;
    mq_consume();
    __sync_synchronize();
    mq_lock = 0;
}

/* perfgame2.c patch time: does the scene job need the worker for the queue */
int pg3_m2m_async_on(void) {
    return m2ma_on && m2mc_on;
}
/* perfgame2.c: the scene job starts (game thread, worker taken) */
int pg3_m2m_open(void) {
    if (!m2ma_on || !m2mc_on)
        return 0;
    uint32_t fp;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(fp));
    mq_fpscr = fp;
    mq_owner = sceKernelGetThreadId();
    __sync_synchronize();
    mq_open = 1;
    __sync_synchronize();
    return 1;
}
/* perfgame2.c pal_work, on the worker, after the palettes: consume until the game thread closes */
void pg3_m2m_worker(void) {
    unsigned idle = 0;
    while (mq_open) {
        unsigned k = 0;
        if (mq_head != mq_tail && __sync_bool_compare_and_swap(&mq_lock, 0, 1)) {
            uint32_t t0 = NOW();
            k = mq_consume();
            __sync_synchronize();
            mq_lock = 0;
            mm_w_us += NOW() - t0;
            mm_w_items += k;
        }
        if (k) {
            idle = 0;
        } else if (++idle > 64) {
            sceKernelDelayThread(30); /* FMOD threads share this core */
        }
    }
}
/* perfgame2.c pal_end (game thread): stop the async window and finish the queue here */
void pg3_m2m_close(void) {
    if (!mq_open)
        return;
    mq_open = 0;
    __sync_synchronize();
    uint32_t left = mq_tail - mq_head, t0 = NOW();
    mq_drain();
    mm_close_left += left;
    mm_close_us += NOW() - t0;
    mm_close_n++;
}
/* lazymesh.c mesh destructor, reset_rc hook: nothing may change under a queued merge */
void pg3_m2m_barrier(void) {
    if (mq_head != mq_tail) {
        mm_drain_ext++;
        mq_drain();
    }
}

static void m2m_push(uint8_t *t, const uint8_t *co, const uint8_t *fo, uint32_t oldv, uint32_t col, const float *f) {
    while (mq_tail - mq_head >= MQ_N) {
        mm_full++;
        if (__sync_bool_compare_and_swap(&mq_lock, 0, 1)) {
            mq_consume();
            __sync_synchronize();
            mq_lock = 0;
        }
    }
    struct mq_item *it = &mq[mq_tail & (MQ_N - 1)];
    it->t = t;
    it->co = co;
    it->fo = fo;
    it->oldv = oldv;
    it->col = col;
    memcpy(it->f, f, 11 * 4);
    __sync_synchronize();
    mq_tail = mq_tail + 1;
}

/* the whole function in C on target t (used by the sync path and by m2mchk) */
static void m2m_c_all(uint8_t *t, const uint8_t *src, const float *f) {
    const uint8_t *co = own_c(src);
    uint32_t oldv = (uint32_t)(*(uint8_t **)(t + 0x170) - *(uint8_t **)(t + 0x16c)) / 24;
    m2m_verts(t, co, f);
    m2m_cf(t, co, own_f(src), oldv, *(const uint32_t *)(src + 0x144), f);
    t[0x210] = 1;
    t[0x230] = 1;
}

/* m2mchk: engine and C on two scratch targets, compared */
static uint8_t chk_a[0x310] __attribute__((aligned(8))), chk_b[0x310] __attribute__((aligned(8)));
static uint32_t chk_seq;
static int chk_logged;
static int vec_eq(const uint8_t *a, const uint8_t *b, int off) {
    const uint8_t *ab = *(uint8_t *const *)(a + off), *ae = *(uint8_t *const *)(a + off + 4);
    const uint8_t *bb = *(uint8_t *const *)(b + off), *be = *(uint8_t *const *)(b + off + 4);
    return ae - ab == be - bb && (ae == ab || !memcmp(ab, bb, ae - ab));
}
static void chk_free(uint8_t *m) {
    static const int offs[] = { 0x154, 0x16c, 0x184 };
    for (int i = 0; i < 3; i++) {
        void *p = *(void **)(m + offs[i]);
        if (p)
            free_warband(p);
    }
}
static void m2m_check(const uint8_t *src, const float *f) {
    memset(chk_a, 0, sizeof(chk_a));
    memset(chk_b, 0, sizeof(chk_b));
    chk_a[0x190] = chk_a[0x191] = chk_b[0x190] = chk_b[0x191] = 1;
    m2m_eng(chk_a, src, f);
    m2m_c_all(chk_b, src, f);
    mm_chk_n++;
    int okv = vec_eq(chk_a, chk_b, 0x16c), okc = vec_eq(chk_a, chk_b, 0x154), okf = vec_eq(chk_a, chk_b, 0x184);
    if (!(okv && okc && okf)) {
        mm_chk_bad++;
        if (!chk_logged++)
            sceClibPrintf("[m2mchk] first mismatch: verts %s corners %s faces %s (src %p)\n", okv ? "ok" : "DIFF",
                          okc ? "ok" : "DIFF", okf ? "ok" : "DIFF", src);
    }
    chk_free(chk_a);
    chk_free(chk_b);
}

/* perfgame2.c h_P_M2M: 1 = done here */
int pg3_m2m(uint8_t *t, const uint8_t *src, const float *f) {
    if (!m2mc_on)
        return 0;
    if (m2m_chk && (++chk_seq % 50) == 0)
        m2m_check(src, f);
    const uint8_t *co = own_c(src), *fo = own_f(src);
    if (!t[0x190] || !t[0x191] || co == t || fo == t || src == t) {
        if (!t[0x190] || !t[0x191])
            mm_eng_mat++;
        else
            mm_eng_self++;
        mm_eng++;
        pg3_m2m_barrier();
        m2m_eng(t, src, f);
        return 1;
    }
    mm_v += (uint32_t)(*(uint8_t *const *)(co + 0x170) - *(uint8_t *const *)(co + 0x16c)) / 24;
    if (mq_open && sceKernelGetThreadId() == mq_owner) {
        uint32_t oldv = (uint32_t)(*(uint8_t **)(t + 0x170) - *(uint8_t **)(t + 0x16c)) / 24;
        m2m_verts(t, co, f);
        m2m_push(t, co, fo, oldv, *(const uint32_t *)(src + 0x144), f);
        t[0x210] = 1;
        t[0x230] = 1;
        mm_async++;
    } else {
        pg3_m2m_barrier(); /* another thread inside the window: queued merges first (cheap when empty) */
        m2m_c_all(t, src, f);
        mm_sync++;
    }
    return 1;
}

/* rglRender_context::reset_rc empties the batch meshes */
static void (*rrc_o)(uint8_t *rc);
static void rrc_h(uint8_t *rc) {
    pg3_m2m_barrier();
    rrc_o(rc);
}

/* ============================== P1: vertex and index buffers ===================================== */
static int vbc_on, vbmt_on, vb_chk, ibd_on;
static void (*vb_o)(uint8_t *mesh, uint32_t *out, const uint32_t *flags);
static volatile uint32_t vb_us, vb_n, vb_corners, vb_split, vb_chk_n, vb_chk_bad;
static uint32_t vb_us_l, vb_n_l, vb_corners_l, vb_split_l, vb_chk_n_l, vb_chk_bad_l;
struct vbjob {
    const uint8_t *co;  /* corner/vertex/skin owner */
    uint32_t fl, coloff, stride;
    uint32_t *out;
    unsigned n;
};
static void vb_range(const struct vbjob *j, unsigned a, unsigned b) {
    const uint8_t *co = j->co;
    const uint8_t *cb = *(uint8_t *const *)(co + 0x154), *vb = *(uint8_t *const *)(co + 0x16c);
    const uint8_t *sk = *(uint8_t *const *)(co + 0x160);
    const uint32_t fl = j->fl;
    uint32_t *o = j->out + a * j->stride;
    for (unsigned i = a; i < b; i++) {
        const uint32_t *c = (const uint32_t *)(cb + i * 72);
        /* corners 4 ahead (72 bytes = 3 lines of 32); PLD never faults past the end */
        __builtin_prefetch(cb + (i + 4) * 72);
        __builtin_prefetch(cb + (i + 4) * 72 + 32);
        __builtin_prefetch(cb + (i + 4) * 72 + 64);
        if (fl & 0x3000000) {
            uint16_t ix = *(const uint16_t *)((const uint8_t *)c + 0x38);
            const uint32_t *v = (const uint32_t *)(vb + ix * 24) + ((fl & 0x2000000) ? 3 : 0);
            o[0] = v[0];
            o[1] = v[1];
            o[2] = v[2];
            o += 3;
        }
        if (fl & 1) {
            o[0] = c[9];
            o[1] = c[10];
            o[2] = c[11];
            o += 3;
        }
        if (fl & 2)
            *o++ = *(const uint32_t *)((const uint8_t *)c + j->coloff);
        if (fl & 0x40)
            *o++ = c[17];
        if (fl & 0x10) {
            o[0] = c[12];
            o[1] = c[13];
            o += 2;
        }
        if (fl & 0x100) {
            o[0] = c[3];
            o[1] = c[4];
            o[2] = c[5];
            o[3] = c[6];
            o[4] = c[7];
            o[5] = c[8];
            o += 6;
        }
        if (fl & 0x1000) {
            const uint8_t *s = sk + i * 20;
            memcpy(o, s, 16);
            float w[4] = { (float)s[16], (float)s[17], (float)s[18], (float)s[19] };
            memcpy(o + 4, w, 16);
            o += 8;
        }
    }
}
#define VB_CHUNK 128 /* was 256 (split from 512 corners); 395-corner map icons now split */
static void vb_item(void *ctx, int i) {
    const struct vbjob *j = ctx;
    unsigned a = (unsigned)i * VB_CHUNK, b = a + VB_CHUNK;
    if (b > j->n)
        b = j->n;
    vb_range(j, a, b);
}
/* rglMesh::set_vb_callback(mesh, out, flags) 0x1f160c */
static void vb_h(uint8_t *mesh, uint32_t *out, const uint32_t *flp) {
    uint32_t t0 = NOW();
    const uint8_t *co = own_c(mesh);
    const uint8_t *cb = *(uint8_t *const *)(co + 0x154), *ce = *(uint8_t *const *)(co + 0x158);
    unsigned n = (unsigned)(ce - cb) / 72;
    if (!vbc_on || !n) {
        vb_o(mesh, out, flp);
    } else {
        struct vbjob j;
        const uint8_t *sh = *(uint8_t *const *)(*(uint8_t *const *)(mesh + 0x134) + 0x14c);
        j.co = co;
        j.fl = *flp;
        j.coloff = (*(const uint32_t *)(sh + 0x2f4) & 31) == 24 ? 0x40 : 0x3c;
        j.stride = ((j.fl & 0x3000000) ? 3 : 0) + ((j.fl & 1) ? 3 : 0) + ((j.fl & 2) ? 1 : 0) + ((j.fl & 0x40) ? 1 : 0) +
                   ((j.fl & 0x10) ? 2 : 0) + ((j.fl & 0x100) ? 6 : 0) + ((j.fl & 0x1000) ? 8 : 0);
        j.out = out;
        j.n = n;
        if (vbmt_on && n >= 2 * VB_CHUNK && pg2_wk_split(4 /* JOB_VB */, vb_item, &j, (n + VB_CHUNK - 1) / VB_CHUNK))
            vb_split++;
        else
            vb_range(&j, 0, n);
        if (vb_chk && (vb_n & 15) == 0) {
            size_t sz = (size_t)n * j.stride * 4;
            uint32_t *tmp = sz ? malloc(sz) : NULL;
            if (tmp) {
                vb_o(mesh, tmp, flp);
                vb_chk_n++;
                if (memcmp(tmp, out, sz))
                    vb_chk_bad++;
                free(tmp);
            }
        }
    }
    vb_us += NOW() - t0;
    vb_n++;
    vb_corners += n;
}
/* ============================== world map morph cap (item 5) ===================================== */
extern volatile int memgov_in_mission; /* memgov.c: 1 from mission setup until the map comes back */
extern volatile uint32_t memgov_map_nfree_kb; /* memgov.c: newlib free outside missions (KB), 0 unknown */
/* lazymesh.c render_hook: the mesh rglMesh::render is drawing, its context (camera +0x170) and frame
 * (position [12..14]); valid while that render runs (game thread) */
const uint8_t *pg3_rm_mesh, *pg3_rm_ctx;
const float *pg3_rm_frame;
#define MC_HB 64
#define MC_HOFF 220 /* bucket 0 = 2^-17, half-octave buckets (exponent + top mantissa bit) */
static int mc_hooked, mc_on, mc_budget = 12;
static const float mc_q = 1.0f; /* key units (Party::tick: ~92 keys/s) */
static void (*cdt_o)(uint8_t *m);
static uintptr_t cdt_lr; /* text_base + 0x1de05c: rglMesh::render's call on the mesh itself */
static const volatile uint32_t *mc_gtime; /* rgl_cur_msec[1]: game time (int64), Game::tick 0x32addc */
/* this frame (game thread) */
static uint32_t mc_frame, mc_gt_lo, mc_gt_hi, mc_gtick, mc_period = 1;
static int mc_paused, mc_done_fr, mc_cand_fr, mc_forced_fr, mc_nf_fr, mc_nf_cap = 12;
static float mc_thr, mc_davg = 20.0f;
static uint16_t mc_hist[MC_HB];
/* monotonic counters */
volatile uint32_t pg3_mc_cand, pg3_mc_done, pg3_mc_forced, pg3_mc_wrap, pg3_mc_fresh, pg3_mc_corners;
volatile uint32_t pg3_mc_skip_pause, pg3_mc_skip_q, pg3_mc_skip_budget, pg3_mc_frames, pg3_mc_pframes;
/* Icon deform cap: the first deform of a party icon copy (+0x191 == 0,
 * still on its base's vectors) copies the base's corners, skin data, vertices, vertex groups and morph
 * keys into the copy (check_deform_to_time 0x1de508..0x1de550, ~58 KB per party plus its own VB), kept
 * for the life of the party: Ctrl+T (all ~627 parties visible) +36 MB, normal travel 2-5 MB per 10 min.
 * Here a fresh copy is not deformed while it is farther than dc_far from the camera, or while newlib
 * free outside missions (memgov_frame) is under 24 MB: it keeps drawing the base mesh (base pose, the
 * base's VB) and costs nothing; a near icon is deformed as before (within the morph budget). Copies
 * already deformed keep animating. Visual only (map icons). Off (test builds): nodeformcap; distance:
 * file deformfar = N (default 45, Party::tick's own sub-entity animation range sqrt(2000)). */
#define DC_NFREE_KB (24u * 1024)
static int dc_on;
static float dc_far = 45.0f;
volatile uint32_t pg3_dc_far, pg3_dc_low, pg3_dc_first_kb;

static inline int mc_bucket(float s) {
    union { float f; uint32_t u; } v = { .f = s };
    int b = (int)(v.u >> 22) - MC_HOFF;
    return b < 0 ? 0 : b >= MC_HB ? MC_HB - 1 : b;
}
static inline float mc_bucket_lo(int b) {
    union { uint32_t u; float f; } v = { .u = (uint32_t)(b + MC_HOFF) << 22 };
    return v.f;
}

/* perfgame.c disp_hook, before rglWindow_manager::display (game thread, once per frame) */
void pg3_morph_frame(void) {
    if (!mc_hooked)
        return;
    /* threshold: the highest score buckets of last frame's candidates that fit the part of the
     * budget the stagger slots do not take; the top bucket alone over it: the cap clips it */
    int target = mc_budget - mc_forced_fr;
    if (target < 1)
        target = 1;
    int cum = 0, ti = -1, all = 1;
    for (int b = MC_HB - 1; b >= 0; b--) {
        if (!mc_hist[b])
            continue;
        if (cum + mc_hist[b] > target && ti >= 0) {
            all = 0;
            break;
        }
        cum += mc_hist[b];
        ti = b;
        if (cum > target) {
            all = 0;
            break;
        }
    }
    mc_thr = all ? 0.0f : mc_bucket_lo(ti);
    mc_nf_cap = target; /* deforms without a stagger slot this frame (score order); slot turns come on top */
    /* stagger: about budget/2 slot turns per frame, every candidate at least once per period */
    mc_period = (uint32_t)((2 * mc_cand_fr + mc_budget - 1) / mc_budget);
    if (mc_period < 1)
        mc_period = 1;
    if (mc_cand_fr)
        pg3_mc_frames++;
    memset(mc_hist, 0, sizeof(mc_hist));
    mc_done_fr = mc_cand_fr = mc_forced_fr = mc_nf_fr = 0;
    mc_frame++;
    /* paused: Game::tick ran since the last frame but the game time did not move (paused path
     * 0x32c3d4: dt 0 -> rgl_cur_msec[1] += 0) */
    uint32_t lo = mc_gtime[0], hi = mc_gtime[1], gk = hz_n[HZ_GTICK];
    mc_paused = gk != mc_gtick && lo == mc_gt_lo && hi == mc_gt_hi;
    mc_gt_lo = lo;
    mc_gt_hi = hi;
    mc_gtick = gk;
    if (mc_paused && !memgov_in_mission)
        pg3_mc_pframes++;
}

/* rglMesh::check_deform_to_time(this) 0x1de428 */
static void cdt_h(uint8_t *m) {
    if ((uintptr_t)__builtin_return_address(0) != cdt_lr || memgov_in_mission) {
        cdt_o(m);
        return;
    }
    float t = *(const float *)(m + 0x1ac), last = *(const float *)(m + 0x1a8);
    if (t == last)
        return; /* the engine's first test (0x1de448): nothing to do */
    const uint8_t *own = own_c(m);
    int nk = *(const int *)(own + 0x1b8);
    if (nk < 1) { /* no keys: the engine only stores the time (0x1de95c) */
        cdt_o(m);
        return;
    }
    const int *keys = *(const int *const *)(own + 0x1b4);
    float span = (float)(keys[nk - 1] - keys[0]);
    if (!(span > 0.0f))
        span = 1.0f;
    int fresh = !m[0x191]; /* still on its base's corners: never deformed */
    int wrap = t < last;
    float dk = wrap ? t - last + span : t - last;
    if (!(dk > 0.0f) || fresh)
        dk = dk > span ? dk : span;
    if (mc_on) {
        if (!wrap && !fresh && dk < mc_q) {
            pg3_mc_skip_q++;
            return;
        }
        if (mc_paused && !fresh) {
            pg3_mc_skip_pause++;
            return;
        }
    }
    /* score: key time behind / (distance to the camera + 1) */
    float d = mc_davg;
    int d_known = 0;
    if (pg3_rm_mesh == m && pg3_rm_ctx && pg3_rm_frame) {
        const float *cam = (const float *)(pg3_rm_ctx + 0x170), *f = pg3_rm_frame;
        float dx = f[12] - cam[0], dy = f[13] - cam[1], dz = f[14] - cam[2];
        float d2 = dx * dx + dy * dy + dz * dz;
        if (d2 >= 0.0f && d2 < 1e10f) {
            d = __builtin_sqrtf(d2);
            d_known = 1;
            mc_davg += (d - mc_davg) * (1.0f / 64.0f);
        }
    }
    /* deform cap: a fresh copy stays on its base while far or while newlib is low */
    if (fresh && dc_on) {
        uint32_t nf = memgov_map_nfree_kb;
        if (nf && nf < DC_NFREE_KB) {
            pg3_dc_low++;
            return;
        }
        if (d_known && d > dc_far) {
            pg3_dc_far++;
            return;
        }
    }
    float s = dk / (d + 1.0f);
    mc_hist[mc_bucket(s)]++;
    mc_cand_fr++;
    pg3_mc_cand++;
    uint32_t h = ((uint32_t)(uintptr_t)m >> 4) * 2654435761u;
    int forced = mc_period <= 1 || ((h >> 8) + mc_frame) % mc_period == 0;
    if (forced)
        mc_forced_fr++;
    /* a stagger slot is never lost to the score order (an icon drawn late in the frame would wait a
     * whole period again and again): slot turns may go past the budget up to 2 x budget per frame;
     * deforms without a slot stop at budget minus last frame's slot turns, so the average stays at
     * about the budget and the worst case is fixed, whatever the number of parties */
    if (mc_on && (forced ? mc_done_fr >= 2 * mc_budget
                         : mc_done_fr >= mc_budget || mc_nf_fr >= mc_nf_cap || (!fresh && s < mc_thr))) {
        pg3_mc_skip_budget++;
        return;
    }
    if (!forced)
        mc_nf_fr++;
    mc_done_fr++;
    pg3_mc_done++;
    if (forced)
        pg3_mc_forced++;
    if (wrap)
        pg3_mc_wrap++;
    if (fresh)
        pg3_mc_fresh++;
    cdt_o(m);
    const uint8_t *co = own_c(m);
    pg3_mc_corners += (uint32_t)(*(uint8_t *const *)(co + 0x158) - *(uint8_t *const *)(co + 0x154)) / 72;
    if (fresh && co == m) /* the copy's own corners + vertices now (lower bound: keys, skin, groups on top) */
        pg3_dc_first_kb += ((uint32_t)(*(uint8_t *const *)(co + 0x158) - *(uint8_t *const *)(co + 0x154)) +
                            (uint32_t)(*(uint8_t *const *)(co + 0x170) - *(uint8_t *const *)(co + 0x16c))) >> 10;
}

/* ============================== GL post-serial probes ([gth6]) ================================== */
#ifndef WARBAND_RELEASE /* measurement only, not in release */
enum { Q_SORT, Q_RCH, Q_PRRM, Q_COMMIT, Q_VDECL, Q_WORLDM, Q_N };
static volatile uint32_t q_us[Q_N], q_n[Q_N];
static uint32_t q_us_l[Q_N], q_n_l[Q_N];
static const uint32_t q_mask[Q_N] = { 0, 0, 15, 15, 15, 15 };
static int sort_depth;

#define PROBE_S12(id)                                                \
    static uint64_t (*o_##id)(W12P);                                 \
    static uint64_t h_##id(W12P) {                                   \
        uint32_t n_ = q_n[id]++;                                     \
        if (n_ & q_mask[id])                                         \
            return o_##id(W12A);                                     \
        uint32_t t0_ = NOW();                                        \
        uint64_t r_ = o_##id(W12A);                                  \
        q_us[id] += NOW() - t0_;                                     \
        return r_;                                                   \
    }
#define PROBE_S4(id)                                                 \
    static uint64_t (*o_##id)(W4P);                                  \
    static uint64_t h_##id(W4P) {                                    \
        uint32_t n_ = q_n[id]++;                                     \
        if (n_ & q_mask[id])                                         \
            return o_##id(W4A);                                      \
        uint32_t t0_ = NOW();                                        \
        uint64_t r_ = o_##id(W4A);                                   \
        q_us[id] += NOW() - t0_;                                     \
        return r_;                                                   \
    }
PROBE_S4(Q_RCH)
PROBE_S12(Q_PRRM)
PROBE_S4(Q_COMMIT)
PROBE_S4(Q_VDECL)
PROBE_S4(Q_WORLDM)
/* the sorts recurse: time only the outermost call */
static uint64_t (*o_sorta)(W12P);
static uint64_t h_sorta(W12P) {
    if (sort_depth++) {
        uint64_t r = o_sorta(W12A);
        sort_depth--;
        return r;
    }
    q_n[Q_SORT]++;
    uint32_t t0 = NOW();
    uint64_t r = o_sorta(W12A);
    q_us[Q_SORT] += NOW() - t0;
    sort_depth--;
    return r;
}
static uint64_t (*o_sorti)(W4P);
static uint64_t h_sorti(W4P) {
    if (sort_depth++) {
        uint64_t r = o_sorti(W4A);
        sort_depth--;
        return r;
    }
    q_n[Q_SORT]++;
    uint32_t t0 = NOW();
    uint64_t r = o_sorti(W4A);
    q_us[Q_SORT] += NOW() - t0;
    sort_depth--;
    return r;
}
#endif
volatile uint32_t pg3_trylock_retries; /* perfgame.c usleep_warband, caller 0x1ec6ec */
static uint32_t trylock_l;

/* ============================== visible options ================================================ */
static int att_far_m, att_small_px, att_dry, att_on;
static float att_far2;
static volatile uint32_t att_band[4], att_dfar, att_dsmall, att_keep_lp, att_n;
static uint32_t att_band_l[4], att_dfar_l, att_dsmall_l, att_keep_lp_l, att_n_l;
static int m2mcap_val;
#define FOCAL_PX 388.0f /* ~ 544 / (2 tan(35 deg)): approximate vertical field of view */

float pg3_cam[3];
volatile int pg3_cam_ok;
/* perfgame.c mmr_hook: 1 = do not draw this meta mesh */
int pg3_mmr_skip(const uint8_t *mm, const uint8_t *ctx, const float *frame, uintptr_t lr) {
    if (lr != so_mod.text_base + 0x1d87ac) /* bone attachments in rglSkeleton::render */
        return 0;
    att_n++;
    const float *cam = (const float *)(ctx + 0x170);
    pg3_cam[0] = cam[0]; /* last render camera, for the far options in perfgame2.c */
    pg3_cam[1] = cam[1];
    pg3_cam[2] = cam[2];
    pg3_cam_ok = 1;
    float dx = frame[12] - cam[0], dy = frame[13] - cam[1], dz = frame[14] - cam[2];
    float d2 = dx * dx + dy * dy + dz * dz;
    att_band[d2 < 225.0f ? 0 : d2 < 900.0f ? 1 : d2 < 3600.0f ? 2 : 3]++;
    if (!att_on)
        return 0;
    int far = att_far_m > 0 && d2 > att_far2;
    int small = 0;
    if (!far && att_small_px > 0) {
        const float *mn = (const float *)mm, *mx = (const float *)(mm + 0x10);
        float ex = mx[0] - mn[0], ey = mx[1] - mn[1], ez = mx[2] - mn[2];
        float g2 = ex * ex + ey * ey + ez * ez;
        /* a bounding box never computed (or reset to +-1e8) counts as "not small" */
        if (ex >= 0.0f && ey >= 0.0f && ez >= 0.0f && g2 > 1e-6f && g2 < 400.0f) {
            float px2 = g2 * (FOCAL_PX * FOCAL_PX);
            float lim = (float)att_small_px;
            small = px2 < lim * lim * d2;
        }
    }
    if (!far && !small)
        return 0;
    /* keep pieces with a light or particle systems (current LOD's meshes) */
    int lod = *(const int *)(mm + 0x74), n = *(const int *)(mm + 0x70);
    if (lod >= 0 && lod < n && lod < 8) {
        uint8_t *const *b = *(uint8_t *const *const *)(mm + 0x34 + lod * 12);
        uint8_t *const *e = *(uint8_t *const *const *)(mm + 0x38 + lod * 12);
        for (; b && b < e; b++)
            if (*(const uint32_t *)(*b + 0x1a4) || *(const uint32_t *)(*b + 0x198) != *(const uint32_t *)(*b + 0x19c)) {
                att_keep_lp++;
                return 0;
            }
    }
    if (far)
        att_dfar++;
    else
        att_dsmall++;
    return !att_dry;
}

/* ARM modified immediate: largest encodable value <= v */
static int arm_imm(uint32_t v, uint32_t *enc, uint32_t *got) {
    for (uint32_t x = v; x > 0; x--)
        for (uint32_t r = 0; r < 16; r++) {
            uint32_t imm = (x << (2 * r)) | (r ? x >> (32 - 2 * r) : 0); /* rotate left = undo ROR */
            if (imm < 256) {
                *enc = (r << 8) | imm;
                *got = x;
                return 1;
            }
        }
    return 0;
}

/* ============================== install / print ================================================ */
#define HOOKT(addr, hook, var, e0, e1) do {                                           \
        static const uint32_t ex_[2] = { e0, e1 };                                   \
        *(uintptr_t *)&var = make_trampoline(so_mod.text_base + (addr), (uintptr_t)&hook, ex_); \
        if (!var) failed++;                                                           \
    } while (0)

void perfgame3_patch(void *m2m_engine_fn) {
    int failed = 0, ex;
    uintptr_t tb = so_mod.text_base;
    for (int i = 0; i < 256; i++)
        t255[i] = (float)i / 255.0f;
    m2m_eng = (eng_m2m_t)m2m_engine_fn;
    v_vert_app = (void *)(tb + 0xaca1c);
    v_corner_aux = (void *)(tb + 0xac614);
    v_face_app = (void *)(tb + 0xac458);
    /* the transcribed function: a few words of each part */
    static const struct { uint32_t at, w; } mw[] = {
        { 0x1df26c, 0xebfc4911 }, { 0x1df30c, 0xed9f1adc }, { 0x1df330, 0xebf9ca03 }, { 0x1df49c, 0xebfb345c },
        { 0x1df60c, 0xebfb3391 }, { 0x1df670, 0xe5c10210 }, { 0x1df674, 0xe5c10230 }, { 0x1df684, 0x437f0000 },
        { 0x1df688, 0x43800000 }, { 0xf1784, 0xebfeeca4 }, { 0x1df3c0, 0xe59d0054 }, { 0x1df4cc, 0xe3082e39 },
    };
    int mok = m2m_eng != NULL;
    for (unsigned i = 0; mok && i < sizeof(mw) / sizeof(mw[0]); i++)
        if (*(uint32_t *)(tb + mw[i].at) != mw[i].w)
            mok = 0;
    m2mc_on = mok && !dev_file(DATA_PATH "nom2mc");
    m2ma_on = m2mc_on && !dev_file(DATA_PATH "nom2masync");
    m2m_chk = m2mc_on && dev_file(DATA_PATH "m2mchk");
    HOOKT(0x1bd1ec, rrc_h, rrc_o, 0xE92D47F0, 0xE1A08000); /* rglRender_context::reset_rc */
    if (!rrc_o)
        m2ma_on = 0;

    /* P1 */
    vbc_on = !dev_file(DATA_PATH "novbc");
    vbmt_on = !dev_file(DATA_PATH "novbmt");
    vb_chk = dev_file(DATA_PATH "vbchk");
    {
        static const struct { uint32_t at, w; } vw[] = {
            { 0x1f1620, 0xe59362f4 }, { 0x1f1680, 0xe3150402 }, { 0x1f169c, 0xe1d663b8 }, { 0x1f17c0, 0x1595503c },
            { 0x1f17c4, 0x05955040 }, { 0x1f17e8, 0xe5955044 }, { 0x1f180c, 0xed960a0c }, { 0x1f1844, 0xed960a03 },
            { 0x1f18d0, 0xe5975160 }, { 0x1f1924, 0xe5d33010 }, { 0x1f199c, 0xe8bd8ff0 }, { 0x1ed948, 0xeb000f2f },
        };
        int ok = 1;
        for (unsigned i = 0; ok && i < sizeof(vw) / sizeof(vw[0]); i++)
            if (*(uint32_t *)(tb + vw[i].at) != vw[i].w)
                ok = 0;
        if (ok)
            HOOKT(0x1f160c, vb_h, vb_o, 0xE92D4FF0, 0xE5903134);
        if (!ok || !vb_o)
            vbc_on = 0;
    }
    ibd_on = 0;
    if (!dev_file(DATA_PATH "noibdirect")) {
        uint32_t *p = (uint32_t *)(tb + 0x1ed748);
        if (p[-1] == 0x0a000019 && p[0] == 0xe1a07004 && p[1] == 0xe3a01002 && p[2] == 0xe3a06000 &&
            *(uint32_t *)(tb + 0x1ed7b0) == 0xe3080893 && *(uint32_t *)(tb + 0x1ed7b4) == 0xe1a0100b &&
            *(uint32_t *)(tb + 0x1ed7b8) == 0xebf98e0e) {
            static const uint32_t nw[2] = { 0xe1a02005 /* mov r2, r5: faces begin */, 0xea000017 /* b 0x1ed7b0 */ };
            kuKernelCpuUnrestrictedMemcpy(p, nw, 8);
            ibd_on = 1;
        } else {
            sceClibPrintf("[c22] index buffer patch site mismatch\n");
        }
    }

    /* map morph cap (item 5) */
    {
        static const struct { uint32_t at, w; } cw[] = {
            { 0x1de058, 0xeb0000f2 }, /* rglMesh::render: bl check_deform_to_time (this) -> lr 0x1de05c */
            { 0x1de050, 0x0b0000f4 }, /* bleq check_deform_to_time (base), lr 0x1de054: not throttled */
            { 0x1de438, 0xed9a0a6b }, /* vldr s0, [sl, #0x1ac]  deform time */
            { 0x1de43c, 0xed9a1a6a }, /* vldr s2, [sl, #0x1a8]  last deformed time */
            { 0x1de448, 0x0a000144 }, /* beq return (equal) */
            { 0x1de44c, 0xe5da0191 }, /* ldrb +0x191 (owns corners) */
            { 0x1de470, 0xe59721b8 }, /* key count +0x1b8 of the owner */
            { 0x1de47c, 0xe59711b4 }, /* key times +0x1b4 */
            { 0x1de954, 0xe5ca0210 }, /* strb dirty +0x210 */
            { 0x1de95c, 0xed8a0a6a }, /* vstr +0x1a8 */
            { 0x32addc, 0xe5850008 }, /* Game::tick: rgl_cur_msec[1] += game dt * 1e5 (low) */
            { 0x32adf0, 0xe585100c }, /* (high) */
            { 0x32c3e4, 0xe78a1000 }, /* paused path: game dt 0 */
        };
        int ok = 1;
        for (unsigned i = 0; ok && i < sizeof(cw) / sizeof(cw[0]); i++)
            if (*(uint32_t *)(tb + cw[i].at) != cw[i].w)
                ok = 0;
        uintptr_t f = so_symbol(&so_mod, "_ZN7rglMesh20check_deform_to_timeEv");
        uintptr_t g = so_symbol(&so_mod, "rgl_cur_msec");
        if (ok && f == tb + 0x1de428 && g) { /* rgl_cur_msec: int64[5], 0x7b18b0 in the .so */
            mc_gtime = (const volatile uint32_t *)(g + 8);
            cdt_lr = tb + 0x1de05c;
            HOOKT(0x1de428, cdt_h, cdt_o, 0xE92D4FF0, 0xED2D8B0A);
            mc_hooked = cdt_o != NULL;
        } else {
            sceClibPrintf("[c77] morph cap: engine site mismatch (sites %d, fn %08X, clock %08X), off\n", ok,
                          (unsigned)(f - tb), (unsigned)(g - tb));
        }
        mc_on = mc_hooked && !dev_file(DATA_PATH "nomorphcap");
        int b = file_int(DATA_PATH "morphcap", 12, &ex);
        mc_budget = b >= 1 && b <= 200 ? b : 12;
        mc_nf_cap = mc_budget;
        dc_on = mc_hooked && !dev_file(DATA_PATH "nodeformcap");
        int dex = 0; /* own flag: ex still says whether the morphcap file exists (the [c77] line below) */
        int df = file_int(DATA_PATH "deformfar", 45, &dex);
        dc_far = df >= 1 && df <= 10000 ? (float)df : 45.0f;
        sceClibPrintf("[c79] icon deform cap %s: a new icon copy stays on its base mesh farther than %d from the "
                      "camera or under %u MB newlib free%s\n",
                      dc_on ? "on" : "off", (int)dc_far, DC_NFREE_KB >> 10, dex ? " (deformfar file)" : "");
        sceClibPrintf("[c77] map morph cap %s: budget %d deforms/frame (slot turns up to %d), quantum 1 key, frozen while "
                      "paused%s\n",
                      mc_on ? "on" : mc_hooked ? "off (nomorphcap: counts only)" : "off", mc_budget, 2 * mc_budget,
                      ex ? " (morphcap file)" : "");
    }

#ifndef WARBAND_RELEASE
    /* GL post-serial probes */
    HOOKT(0x1edfec, h_Q_RCH, o_Q_RCH, 0xE92D4FF0, 0xED2D8B10);    /* rglRenderer::render_rc_hlsl */
    HOOKT(0x1ef870, h_Q_PRRM, o_Q_PRRM, 0xE92D4FF0, 0xED2D8B08);  /* process_render_record_main */
    HOOKT(0x1e35a8, h_Q_COMMIT, o_Q_COMMIT, 0xE92D4830, 0xE1A04000); /* rglOpenGL_effect::CommitChanges */
    HOOKT(0x1eb544, h_Q_VDECL, o_Q_VDECL, 0xE92D4070, 0xE24DD008);  /* set_vertex_declaration */
    HOOKT(0x1f12ac, h_Q_WORLDM, o_Q_WORLDM, 0xE92D4070, 0xED2D8B06); /* get_world_matrix */
    HOOKT(0x1f1eb0, h_sorta, o_sorta, 0xE92D4FF0, 0xE24DD01C);      /* __stable_sort_adaptive */
    HOOKT(0x1f1d84, h_sorti, o_sorti, 0xE92D47F0, 0xE24DD008);      /* __inplace_stable_sort */
#endif

    /* visible options */
    att_far_m = file_int(DATA_PATH "attfar", 60, &ex);
    if (!ex)
        att_far_m = 0;
    att_small_px = file_int(DATA_PATH "attsmall", 4, &ex);
    if (!ex)
        att_small_px = 0;
    att_dry = dev_file(DATA_PATH "attdry");
    att_far2 = (float)att_far_m * (float)att_far_m;
    att_on = att_far_m > 0 || att_small_px > 0;
    m2mcap_val = 0;
    {
        int cap = file_int(DATA_PATH "m2mcap", 0, &ex);
        uint32_t *p = (uint32_t *)(tb + 0x1de104), enc, got;
        if (ex && cap > 0 && cap <= 8000 && p[0] == 0xe3510ffa && p[1] == 0x8a00002c && p[-1] == 0xe0010291 &&
            arm_imm((uint32_t)cap, &enc, &got)) {
            uint32_t w = 0xe3510000 | enc; /* cmp r1, #got */
            kuKernelCpuUnrestrictedMemcpy(p, &w, 4);
            m2mcap_val = (int)got;
        } else if (ex) {
            sceClibPrintf("[c22] m2mcap %d not applied (site %08X)\n", cap, p[0]);
        }
    }
    sceClibPrintf("[c22] %d hooks failed; m2m in C %s, async on worker %s%s; vb fill in C %s, split %s%s; index upload direct %s\n",
                  failed, m2mc_on ? "on" : mok ? "off (nom2mc)" : "off (site mismatch)",
                  m2ma_on ? "on" : "off (nom2masync)", m2m_chk ? " + m2mchk" : "", vbc_on ? "on" : "off (novbc)",
                  vbmt_on ? "on" : "off (novbmt)", vb_chk ? " + vbchk" : "", ibd_on ? "on" : "off (noibdirect)");
    if (att_on || m2mcap_val)
        sceClibPrintf("[c22] VISIBLE OPTIONS: attfar %d m, attsmall %d px%s, m2mcap %d\n", att_far_m, att_small_px,
                      att_dry ? " (attdry: count only)" : "", m2mcap_val ? m2mcap_val : 1000);
}

#ifndef WARBAND_RELEASE /* release: no 10 s lines (perfthr.c) */
static unsigned per10(uint32_t v, unsigned fr) { return v * 10 / fr; }

void perfgame3_line(unsigned fr) {
    if (!fr)
        fr = 1;
    char b[1100];
    const int cap = sizeof(b);
    unsigned v;
    int len = sceClibSnprintf(b, cap, "[gth6] m2m:");
    {
        uint32_t as = take(&mm_async, &mm_async_l), sy = take(&mm_sync, &mm_sync_l), en = take(&mm_eng, &mm_eng_l);
        uint32_t em = take(&mm_eng_mat, &mm_eng_mat_l), es = take(&mm_eng_self, &mm_eng_self_l);
        uint32_t vv = take(&mm_v, &mm_v_l), cc = take(&mm_c, &mm_c_l), ff = take(&mm_f, &mm_f_l);
        uint32_t fu = take(&mm_full, &mm_full_l), cl = take(&mm_close_left, &mm_close_left_l);
        uint32_t cu = take(&mm_close_us, &mm_close_us_l), cn = take(&mm_close_n, &mm_close_n_l);
        uint32_t wi = take(&mm_w_items, &mm_w_items_l), wu = take(&mm_w_us, &mm_w_us_l);
        uint32_t de = take(&mm_drain_ext, &mm_drain_ext_l);
        uint32_t kn = take(&mm_chk_n, &mm_chk_n_l), kb = take(&mm_chk_bad, &mm_chk_bad_l);
        len += sceClibSnprintf(b + len, cap - len, "%s%s async %u sync %u engine %u (mat %u self %u) /fr",
                               m2mc_on ? " C" : " engine (nom2mc)", m2ma_on ? "" : " noasync", as / fr, sy / fr, en / fr,
                               em / fr, es / fr);
        len += sceClibSnprintf(b + len, cap - len, " | src verts %u corners %u faces %u /fr", vv / fr, cc / fr, ff / fr);
        v = cn ? cu * 10 / cn : 0;
        len += sceClibSnprintf(b + len, cap - len,
                               " | queue full %u, left at close %u/fr (%u.%u us), barrier drains %u | worker %u items/fr %u.%02u ms/fr",
                               fu, cn ? cl / cn : 0, v / 10, v % 10, de, wi / fr, wu / fr / 1000, (wu / fr / 10) % 100);
        if (m2m_chk)
            len += sceClibSnprintf(b + len, cap - len, " | m2mchk %u checked, %u MISMATCH", kn, kb);
    }
    {
        uint32_t u = take(&vb_us, &vb_us_l), n = take(&vb_n, &vb_n_l), c = take(&vb_corners, &vb_corners_l);
        uint32_t s = take(&vb_split, &vb_split_l), kn = take(&vb_chk_n, &vb_chk_n_l), kb = take(&vb_chk_bad, &vb_chk_bad_l);
        len += sceClibSnprintf(b + len, cap - len, " | P1 vb %s %u.%02u ms/fr (%u.%u calls, %u corners /fr, split %u)%s",
                               vbc_on ? "C" : "engine", u / fr / 1000, (u / fr / 10) % 100, per10(n, fr) / 10,
                               per10(n, fr) % 10, c / fr, s, ibd_on ? ", ib direct" : ", ib copy");
        if (vb_chk)
            len += sceClibSnprintf(b + len, cap - len, " vbchk %u checked, %u MISMATCH", kn, kb);
    }
    {
        uint32_t us[Q_N], n[Q_N];
        for (int i = 0; i < Q_N; i++) {
            us[i] = take(&q_us[i], &q_us_l[i]);
            n[i] = take(&q_n[i], &q_n_l[i]);
        }
        uint32_t tr = take(&pg3_trylock_retries, &trylock_l);
        len += sceClibSnprintf(b + len, cap - len, " | gl post: sort %u.%02u(%u.%u) rc_hlsl %u.%02u(%u.%u)", us[Q_SORT] / fr / 1000,
                               (us[Q_SORT] / fr / 10) % 100, per10(n[Q_SORT], fr) / 10, per10(n[Q_SORT], fr) % 10,
                               us[Q_RCH] / fr / 1000, (us[Q_RCH] / fr / 10) % 100, per10(n[Q_RCH], fr) / 10,
                               per10(n[Q_RCH], fr) % 10);
        /* sampled 1 in 16: per call = us / sampled calls */
        static const char *const nm[] = { "prrm", "commit", "vdecl", "worldm" };
        len += sceClibSnprintf(b + len, cap - len, " | us/call (calls/fr):");
        for (int i = Q_PRRM; i <= Q_WORLDM && len < cap - 48; i++) {
            uint32_t smp = (n[i] + q_mask[i]) / (q_mask[i] + 1);
            unsigned x = smp ? us[i] * 10 / smp : 0;
            len += sceClibSnprintf(b + len, cap - len, " %s %u.%u (%u)", nm[i - Q_PRRM], x / 10, x % 10, n[i] / fr);
        }
        len += sceClibSnprintf(b + len, cap - len, " | trylock retries %u", tr);
    }
    {
        uint32_t bd[4];
        for (int i = 0; i < 4; i++)
            bd[i] = take(&att_band[i], &att_band_l[i]);
        uint32_t df = take(&att_dfar, &att_dfar_l), ds = take(&att_dsmall, &att_dsmall_l);
        uint32_t kl = take(&att_keep_lp, &att_keep_lp_l), an = take(&att_n, &att_n_l);
        if (len < cap - 160)
            len += sceClibSnprintf(b + len, cap - len,
                                   " | att %u/fr: <15m %u 15-30 %u 30-60 %u >60 %u; %s far %u small %u /fr, kept (light/psys) %u",
                                   an / fr, bd[0] / fr, bd[1] / fr, bd[2] / fr, bd[3] / fr,
                                   !att_on ? "off" : att_dry ? "dry run" : "dropped", df / fr, ds / fr, kl / fr);
    }
    sceClibSnprintf(b + len, cap - len, "\n");
    sceClibPrintf("%s", b);
}
#endif /* !WARBAND_RELEASE */
