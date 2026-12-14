/*
 * c87.c - graphics memory: vitaGL's buffers in long sessions.
 *
 * Seen in a long session (Training -> Custom Battle -> campaign -> village x3 -> map -> snow field
 * battle): vitaGL's pools were near 0 at the battle start; in the melee the lod0 body buffers failed,
 * vitaGL bound them to its zeroed 256 KB stand-in and the bodies stayed invisible for the rest of the
 * battle (a static mesh buffer is never sent again) while the weapons floated. Parts here (warband.c
 * and memgov.c hold the rest: the lend limits D, the newlib gate F, the tableau size E, the [perf]/[mem]
 * text of A):
 *
 *  A measurement: vglAcctTextures (vitaGL framebuffers.c) on the GL owner thread every 10 s (texture
 *    and render target bytes), the vitaGL buffer/USSE counters (mem_utils.h vgl_acct_*); printed in
 *    the [mem] scene lines and, in test builds, the [perf] line (warband.c c87_acct_text). Off: noc87_acct.
 *  B GL buffers behave like a cache: at G2 (map/menu after a mission, after the early clear) and at G1
 *    (mission setup, old scene cleared) the VB/IB of resource meshes (rgl_rm +0x30/+0x34, every mesh
 *    the .brf files made) that were not drawn since the mission was left (G2) or in the last 64 vitaGL
 *    frames (G1) are released: the mesh's id and capacity are zeroed and its dirty byte set, and the id
 *    is deleted at the start of the GL thread's next render_all (c87_glfree_gl), before that frame's
 *    fill_buffers, so the battle's first frame sees the memory (ids beyond the list take gl_mt.c's
 *    deferred delete). The next fill_buffers that meets the mesh in a render record makes a new buffer
 *    from the CPU data (0x1ed674 IB: id 0 -> glGenBuffers, 0x1ed84c VB: same), after the lazymesh
 *    pre-scan reloaded data that is on the card. The only engine readers of the ids are fill_buffers,
 *    prepare_from_mesh (called only by fill_buffers' last pass, after the buffers are made) and
 *    ~rglMesh. A buffer is only released when its refill is provably complete: the data owner (own
 *    chain +0x191 / +0x190) has exactly the corner count the VB was made for (+0x21c) and vertices, or
 *    the face bytes / 2 the IB was made for (+0x23c), resident or on the card with those sizes (lazymesh
 *    cache entry). Buffers on the stand-in are left to C. At G1 only the oldest idle buffers go, up to
 *    what the pools need to reach 22 MB (memgov.c); G2 releases every idle one. An empty refill after a
 *    failed lazy reload is marked for another refill (c87_fb_after). Off: noc87_glfree.
 *  C no body lost for good: after every fill_buffers that bound a buffer to the stand-in (vitaGL
 *    vgl_standin_binds moved), the render records are scanned for VB/IB owners on the stand-in; they
 *    go into a retry table. Every 30 frames, when vitaGL's largest pool (or the lend) has room for one,
 *    up to 4 of them get their dirty byte back (VB +0x210, IB +0x230) so the next fill_buffers that
 *    draws them asks vitaGL again (the engine deletes the stand-in buffer and makes a new one). A buffer
 *    that keeps failing waits 60, 120, 240, 480, then 960 frames. A destroyed mesh leaves the table in
 *    ~rglMesh (lazymesh.c dtor_hook). Off: noc87_retry.
 *  D lend priority: the engine's glBufferData goes through c87_glBufferData (dynlib.c), which keeps r7,
 *    r8 and lr: from fill_buffers' VB call (lr 0x1ed994) r7 is the VB owner, from its IB call (lr
 *    0x1ed7bc) r8 the IB owner. A skinned mesh (data owner has skin data +0x160) or a mesh of a far LOD
 *    family (patch.c kept .lod3/.lod4: agent bodies, horses, items) may borrow past the mission lend
 *    cap (warband.c). Off: noc87_lendprio (and noc87_lendwide for the healthy-tier widening).
 * None of this changes what the game does: only where vitaGL's buffers live and when they are made.
 */
#include <stdint.h>
#include <string.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <so_util/so_util.h>
#include <vitaGL.h>
#include "portlock.h"

extern so_module so_mod;
int port_flag(const char *name);                         /* bootcuts.c */
extern void *vgl_oom_dummy;                              /* vitaGL mem_utils.c */
extern uint32_t vgl_framecount;                          /* vitaGL gxm.c */
extern volatile uint32_t vgl_standin_binds[2];
extern volatile int vgl_in_bufferdata;
extern volatile int memgov_in_mission;
extern volatile int port_in_setup;
unsigned gl_mt_pend_room(void);                          /* gl_mt.c */
int gl_mt_is_owner(void);
void glDeleteBuffers_mt(int n, const unsigned int *ids); /* gl_mt.c (the engine's glDeleteBuffers) */
int lazymesh_evicted_sizes(uint8_t *mesh, uint32_t sz[3]); /* lazymesh.c */
int lazymesh_dtor_hooked(void);
int gl_mt_enter_slow(const char *fn);
void gl_mt_leave_slow(void);
int c87_lend_room(size_t size);                          /* warband.c: would the lend serve this now? */

int c87_acct_on, c87_glfree_on, c87_retry_on, c87_lendprio_on, c87_lendwide_on, c87_tablow_on, c87_extgate_on,
    c87_lendwhy_on;

/* vitaGL's vbo (shared.h): ptr, size, alloc_func, last_frame, mapped, oom_short, acct */
typedef struct {
    void *ptr;
    int32_t size;
    void *alloc_func;
    uint32_t last_frame;
    uint8_t mapped, oom_short, acct, pad;
} c87_vbo;
_Static_assert(sizeof(c87_vbo) == 20, "vitaGL vbo layout");

static inline const c87_vbo *vbo_of(uint32_t id) {
    return id && !(id & 3) ? (const c87_vbo *)(uintptr_t)id : NULL;
}
static inline uint8_t *own_chain(uint8_t *m, unsigned flag_off) {
    for (int d = 0; m && !m[flag_off] && d < 8; d++)
        m = *(uint8_t **)(m + 0xa0);
    return m && m[flag_off] ? m : NULL;
}
#define U32(p, off) (*(uint32_t *)((uint8_t *)(p) + (off)))

/* ================================ D: lend priority ============================================== */
/* far LOD families: FNV-1a of the lower-case base name of every kept .lod3/.lod4 (patch.c, at read) */
#define LF_N 4096
static uint32_t lf_tab[LF_N];
static unsigned lf_n, lf_full;
static uint32_t lf_hash(const char *n, int len) {
    uint32_t h = 2166136261u;
    for (int i = 0; i < len; i++)
        h = (h ^ (uint8_t)(n[i] | ((n[i] >= 'A' && n[i] <= 'Z') ? 32 : 0))) * 16777619u;
    return h ? h : 1;
}
void c87_lod_family_add(const char *name, int len) {
    int i = 0;
    while (i + 4 < len && !(name[i] == '.' && (name[i + 1] | 32) == 'l' && (name[i + 2] | 32) == 'o' &&
                            (name[i + 3] | 32) == 'd'))
        i++;
    if (i + 4 >= len || i == 0)
        return;
    uint32_t h = lf_hash(name, i);
    if (lf_n >= LF_N / 4 * 3) {
        lf_full++;
        return;
    }
    for (uint32_t k = h & (LF_N - 1);; k = (k + 1) & (LF_N - 1)) {
        if (lf_tab[k] == h)
            return;
        if (!lf_tab[k]) {
            lf_tab[k] = h;
            lf_n++;
            return;
        }
    }
}
static int lf_has(const char *n, int len) {
    if (!lf_n)
        return 0;
    uint32_t h = lf_hash(n, len);
    for (uint32_t k = h & (LF_N - 1);; k = (k + 1) & (LF_N - 1)) {
        if (lf_tab[k] == h)
            return 1;
        if (!lf_tab[k])
            return 0;
    }
}

/* r7, r8, lr at every call of the engine's glBufferData import (dynlib.c maps it here) */
volatile uint32_t c87_bd_regs[3];
void glBufferData_mt(unsigned target, int size, const void *data, unsigned usage); /* gl_mt_gen.c */
__attribute__((naked, target("arm"))) void c87_glBufferData(void) {
    __asm__ volatile("movw ip, #:lower16:c87_bd_regs\n\t"
                     "movt ip, #:upper16:c87_bd_regs\n\t"
                     "stm ip, {r7, r8, lr}\n\t"
                     "b glBufferData_mt\n\t");
}

volatile uint32_t c87_prio_n, c87_prio_bytes; /* requests seen as priority by the lend (warband.c) */
static int mesh_is_prio(uint8_t *m) {
    if (!m || ((uintptr_t)m & 3))
        return 0;
    uint8_t *c = own_chain(m, 0x191);
    if (c && U32(c, 0x164) != U32(c, 0x160)) /* skin data: a skinned mesh (body, armour, horse, head) */
        return 1;
    const char *n = *(const char **)(m + 8);
    int len = *(const int *)(m + 16);
    return n && len > 0 && len < 128 && lf_has(n, len);
}
/* warband.c lend (vitaGL thread, inside glNamedBufferData): is this request fill_buffers' VB/IB of an
 * agent or item mesh? One buffer request can reach the lend twice (warband.c's newlib gate inside the pool
 * allocator, then vitaGL's own lend call): the gate only peeks, the final call or a successful lend
 * consumes the captured lr (c87_prio_done), so a later request from elsewhere is not taken for one. */
void c87_prio_done(void) { c87_bd_regs[2] = 0; }
int c87_prio_request(void) {
    if (!c87_lendprio_on || !vgl_in_bufferdata)
        return 0;
    uint32_t lr = c87_bd_regs[2];
    uintptr_t tb = so_mod.text_base;
    uint8_t *m;
    if (lr == tb + 0x1ed994)
        m = (uint8_t *)(uintptr_t)c87_bd_regs[0]; /* VB: r7 = owner (0x1ed7d4..0x1ed990) */
    else if (lr == tb + 0x1ed7bc)
        m = (uint8_t *)(uintptr_t)c87_bd_regs[1]; /* IB: r8 = owner (0x1ed61c..0x1ed7b8) */
    else
        return 0;
    return mesh_is_prio(m);
}

/* ================================ C: stand-in retries =========================================== */
#define RT_N 512
#define RT_ROUND 30   /* vitaGL frames between retry rounds */
#define RT_GAP 60     /* frames between two tries of one buffer */
#define RT_PER_ROUND 4
#define RT_STALE 300u /* frames, about 10 s */
typedef struct {
    uint8_t *m;       /* VB owner (kind 0) or IB owner (kind 1) */
    uint32_t size, last;
    uint8_t kind, pend, tries, pad;
} rt_ent;
static rt_ent rt[RT_N];
static volatile unsigned rt_n;
static SceKernelLwMutexWork rt_mtx;
static uint32_t rt_round_frame;
volatile uint32_t c87_rt_added, c87_rt_tried, c87_rt_ok, c87_rt_fail, c87_rt_gone, c87_rt_self, c87_rt_full,
    c87_rt_ok_bytes, c87_rt_stale;
static int rt_stale_on;

static inline uint32_t id_off(int kind) { return kind ? 0x238 : 0x214; }
static inline uint32_t dirty_off(int kind) { return kind ? 0x230 : 0x210; }

void c87_mesh_gone(uint8_t *mesh) { /* ~rglMesh, any thread */
    if (!rt_n)
        return;
    sceKernelLockLwMutex(&rt_mtx, 1, NULL);
    for (unsigned i = 0; i < rt_n;) {
        if (rt[i].m == mesh) {
            rt[i] = rt[--rt_n];
            c87_rt_gone++;
        } else
            i++;
    }
    sceKernelUnlockLwMutex(&rt_mtx, 1);
}

static void rt_note(uint8_t *m, int kind, uint32_t size) { /* rt_mtx held */
    for (unsigned i = 0; i < rt_n; i++)
        if (rt[i].m == m && rt[i].kind == kind) {
            rt[i].pend = 0;
            rt[i].size = size;
            return;
        }
    if (rt_n >= RT_N) {
        c87_rt_full++;
        return;
    }
    rt_ent *e = &rt[rt_n++];
    e->m = m;
    e->kind = (uint8_t)kind;
    e->size = size;
    e->last = vgl_framecount;
    e->pend = 0;
    e->tries = 0;
    c87_rt_added++;
}

/* GL thread, fill_buffers_hook before the engine (render_all's serial part: the game thread is not
 * writing meshes). Returns the stand-in bind count for c87_fb_after. */
uint32_t c87_fb_before(uint8_t *rend, const unsigned *count) {
    (void)rend;
    (void)count;
    uint32_t tok = vgl_standin_binds[0];
    if (!c87_retry_on || !rt_n)
        return tok;
    uint32_t now = vgl_framecount;
    if (now - rt_round_frame < RT_ROUND)
        return tok;
    rt_round_frame = now;
    /* one buffer needs one block in one pool; the sum of the three pools says nothing about that.
     * The largest pool's free space is still only an upper bound (no largest-block query in sceClibMspace). */
    size_t pool_max = vglMemFree(VGL_MEM_RAM), f;
    if ((f = vglMemFree(VGL_MEM_VRAM)) > pool_max)
        pool_max = f;
    if ((f = vglMemFree(VGL_MEM_PHYCONT)) > pool_max)
        pool_max = f;
    int done = 0;
    sceKernelLockLwMutex(&rt_mtx, 1, NULL);
    for (unsigned i = 0; i < rt_n && done < RT_PER_ROUND;) {
        rt_ent *e = &rt[i];
        const c87_vbo *b = vbo_of(U32(e->m, id_off(e->kind)));
        if (!b || b->ptr != vgl_oom_dummy) { /* the engine re-sent it or deleted it: nothing to retry */
            rt[i] = rt[--rt_n];
            c87_rt_self++;
            continue;
        }
        /* A retry asked RT_STALE frames ago of a mesh that was not drawn since (a town left for its
         * menu) would stay pending for good: such entries filled the table over a long session, and a
         * full table notes no new stand-in buffer. Dropped instead: the dirty byte stays set, so the
         * next fill_buffers that draws the mesh asks vitaGL again, and c87_fb_after notes it again if
         * that lands on the stand-in. Off: noc87_stale. */
        if (rt_stale_on && e->pend && now - e->last >= RT_STALE) {
            rt[i] = rt[--rt_n];
            c87_rt_stale++;
            continue;
        }
        i++;
        /* a buffer that keeps failing waits longer (60, 120, 240, 480, then 960 frames) */
        uint32_t gap = (uint32_t)RT_GAP << (e->tries < 4 ? e->tries : 4);
        if (e->pend || now - e->last < gap)
            continue;
        size_t need = (size_t)e->size + (256u << 10);
        if (pool_max >= need)
            pool_max -= e->size;
        else if (!c87_lend_room(e->size))
            continue;
        e->m[dirty_off(e->kind)] = 1; /* the next fill_buffers that draws it asks vitaGL again */
        e->pend = 1;
        e->last = now;
        if (e->tries < 255)
            e->tries++;
        c87_rt_tried++;
        done++;
    }
    sceKernelUnlockLwMutex(&rt_mtx, 1);
    return tok;
}

/* B safety net: a lazy mesh whose reload failed (lazymesh.c reload_one: no memory, read
 * error, hash mismatch) is empty when fill_buffers meets it. With id 0 (B released it) or a dirty byte
 * set, fill_buffers makes a buffer of 0 corners / 0 faces: vitaGL skips glBufferData of size 0, the vbo
 * has no storage (ptr NULL), and the dirty byte is cleared (0x1ed998 / 0x1ed7c4). A later successful
 * reload would then never be uploaded, while prepare_from_mesh pairs that id with the real counts: a
 * draw from a NULL stream. So after every fill_buffers call in which a reload failed, the VB/IB owners
 * in the render records whose vbo has no storage get capacity 0 (+0x21c / +0x23c) and their dirty byte
 * back: the next fill_buffers that draws them (count > capacity 0) deletes that vbo and makes a new one
 * from the reloaded data (0x1ed858 / 0x1ed684). The id stays valid for this frame's prepare_from_mesh.
 * While the data is still empty, the same id is filled with 0 bytes again (count 0 <= capacity 0). */
extern volatile uint32_t lz_reload_fail_n; /* lazymesh.c */
static uint32_t fail_seen;
volatile uint32_t c87_fix_n, c87_fix_runs;

static int fix_empty(uint8_t *o, int kind) {
    const c87_vbo *b = o ? vbo_of(U32(o, id_off(kind))) : NULL;
    /* no storage (vitaGL skipped size 0) or, in a build without vitaGL's error checks, 0 bytes of it */
    if (!b || (b->ptr && b->size > 0) || b->ptr == vgl_oom_dummy || o[dirty_off(kind)])
        return 0;
    U32(o, kind ? 0x23c : 0x21c) = 0;
    o[dirty_off(kind)] = 1;
    return 1;
}

/* GL thread, after the engine's fill_buffers */
void c87_fb_after(uint8_t *rend, const unsigned *count, uint32_t tok) {
    uint32_t fails = lz_reload_fail_n;
    int repair = fails != fail_seen;
    fail_seen = fails;
    int fresh = c87_retry_on && vgl_standin_binds[0] != tok;
    if (!repair && !fresh && !(c87_retry_on && rt_n))
        return;
    if (c87_retry_on)
        sceKernelLockLwMutex(&rt_mtx, 1, NULL);
    for (unsigned i = 0; c87_retry_on && i < rt_n;) { /* retries this frame: made (ok), or drawn and failed again */
        rt_ent *e = &rt[i];
        if (e->pend) {
            const c87_vbo *b = vbo_of(U32(e->m, id_off(e->kind)));
            if (b && b->ptr && b->ptr != vgl_oom_dummy) {
                c87_rt_ok++;
                c87_rt_ok_bytes += e->size;
                rt[i] = rt[--rt_n];
                continue;
            }
            if (!e->m[dirty_off(e->kind)]) { /* fill_buffers ran for it: on the stand-in again */
                e->pend = 0;
                c87_rt_fail++;
            }
        }
        i++;
    }
    if ((fresh || repair) && count) { /* new stand-in binds / failed reloads in this call: which meshes */
        unsigned fixed = 0;
        for (unsigned q = 0; q < *count; q++) {
            uint8_t **pb = *(uint8_t ***)(rend + q * 676 + 0x838);
            uint8_t **pe = *(uint8_t ***)(rend + q * 676 + 0x83C);
            for (; pb && pb < pe; pb++) {
                if (!*pb)
                    continue;
                uint8_t *mesh = *(uint8_t **)(*pb + 0x834);
                if (!mesh)
                    continue;
                uint8_t *o = mesh[0x191] ? mesh : *(uint8_t **)(mesh + 0xa0); /* VB owner, as 0x1ed7d4 */
                uint8_t *f = mesh[0x190] ? mesh : *(uint8_t **)(mesh + 0xa0); /* IB owner, as 0x1ed61c */
                if (repair) {
                    fixed += fix_empty(o, 0);
                    fixed += fix_empty(f, 1);
                }
                if (!fresh)
                    continue;
                const c87_vbo *b = o ? vbo_of(U32(o, 0x214)) : NULL;
                if (b && b->ptr == vgl_oom_dummy)
                    rt_note(o, 0, (uint32_t)b->size);
                b = f ? vbo_of(U32(f, 0x238)) : NULL;
                if (b && b->ptr == vgl_oom_dummy)
                    rt_note(f, 1, (uint32_t)b->size);
            }
        }
        if (repair) {
            c87_fix_runs++;
            c87_fix_n += fixed;
            if (fixed && (c87_fix_runs <= 16 || (c87_fix_runs % 256) == 0))
                sceClibPrintf("[c87] lazy reload failed (%u so far): %u empty buffers marked for a refill at the next "
                              "draw (%u in all)\n",
                              (unsigned)fails, fixed, (unsigned)c87_fix_n);
        }
    }
    if (c87_retry_on)
        sceKernelUnlockLwMutex(&rt_mtx, 1);
}

/* ================================ B: release idle mesh buffers ================================== */
volatile uint32_t c87_gf_runs, c87_gf_kb_all;

/* Is a refill of this buffer from the CPU data exact? (see the header) */
static int refill_ok(uint8_t *m, int kind, int *lazy) {
    uint32_t sz[3];
    *lazy = 0;
    if (!kind) {
        uint8_t *c = own_chain(m, 0x191);
        uint32_t cap = U32(m, 0x21c);
        if (!c || !cap)
            return 0;
        uint32_t cb = U32(c, 0x158) - U32(c, 0x154), vb = U32(c, 0x170) - U32(c, 0x16c);
        if (cb)
            return cb % 72 == 0 && cb / 72 == cap && vb > 0;
        if (lazymesh_evicted_sizes(c, sz) && sz[0] % 72 == 0 && sz[0] / 72 == cap && sz[1] > 0) {
            *lazy = 1;
            return 1;
        }
        return 0;
    }
    uint8_t *c = own_chain(m, 0x190);
    uint32_t cap = U32(m, 0x23c);
    if (!c || !cap)
        return 0;
    uint32_t fb = U32(c, 0x188) - U32(c, 0x184);
    if (fb)
        return fb / 2 == cap;
    if (lazymesh_evicted_sizes(c, sz) && sz[2] / 2 == cap) {
        *lazy = 1;
        return 1;
    }
    return 0;
}

/* The released ids are deleted at the start of the GL thread's next render_all
 * (perfgame2.c ra_h -> c87_glfree_gl), before that frame's fill_buffers, instead of gl_mt's deferred
 * list (one swap + 1 later). No frame is presented during mission setup, so before this the G1 frees
 * came back only after the battle's first frame had uploaded all its buffers. The ids are safe to
 * delete there: their meshes no longer hold them (id 0) and render records take ids from the meshes
 * in fill_buffers' last pass every frame; vitaGL itself keeps the storage of a buffer drawn in the last
 * frames until the GPU is done (glDeleteBuffers: mark_as_dirty). Ids beyond the list (or while an
 * earlier list is still waiting) take the old deferred path. */
#define GF_MAX 8192
static unsigned int gf_ids[GF_MAX];
static volatile unsigned gf_n;
static volatile int gf_req;                  /* 1: gf_ids waits for c87_glfree_gl */
volatile uint32_t c87_gf_pend_bytes;         /* vitaGL pool storage of gf_ids (memgov.c: E, the B gate) */
static volatile uint32_t gf_gl_runs, gf_gl_ids;

/* GL thread, outermost render_all, before the engine (perfgame2.c ra_h) */
void c87_glfree_gl(void) {
    if (!gf_req)
        return;
    __sync_synchronize();
    unsigned n = gf_n;
    uint32_t kb = c87_gf_pend_bytes >> 10;
    int owner = gl_mt_is_owner();
    if (n && !owner && gl_mt_pend_room() < n + 1024)
        return; /* no room in gl_mt's deferred list: the list waits (gf_req stays set), no id is dropped */
    if (n) /* owner: unbind, forget, vitaGL glDeleteBuffers now; another thread: gl_mt's deferred list */
        glDeleteBuffers_mt((int)n, gf_ids);
    gf_gl_runs++;
    gf_gl_ids += n;
    sceClibPrintf("[c87] glfree: %u released buffers %s before frame %u (%u KB of pool storage); %u runs, %u ids "
                  "in all\n",
                  n, owner ? "deleted on the GL thread" : "queued (render_all not on the GL owner)",
                  (unsigned)vgl_framecount, (unsigned)kb, (unsigned)gf_gl_runs, (unsigned)gf_gl_ids);
    gf_n = 0;
    c87_gf_pend_bytes = 0;
    __sync_synchronize();
    gf_req = 0;
}

/* acct 1/2: storage in vitaGL's own pools (vbo_acct_add), the part vglMemFree will see again */
static inline uint32_t pool_bytes(const c87_vbo *v) {
    return v->acct == 1 || v->acct == 2 ? (uint32_t)v->size : 0;
}
/* age class of an idle buffer: 32 never drawn, else log2 of the frames since its last draw */
static inline unsigned age_bucket(const c87_vbo *v, uint32_t keep_since) {
    if (v->last_frame == 0xFFFFFFFFu)
        return 32;
    uint32_t age = keep_since - v->last_frame;
    return 31u - (unsigned)__builtin_clz(age | 1u);
}

/* Game thread with the GL thread kept out of render_all (memgov.c gate) and the merge queue drained.
 * keep_since: buffers drawn at or after this vitaGL frame stay. want: 0 releases every idle buffer that
 * can be refilled (G2); otherwise (G1) the oldest first until about want bytes of pool
 * storage are released (whole age classes), so the newest idle buffers stay warm. Fills a one-line
 * summary. */
int c87_glfree(const char *where, uint32_t keep_since, uint32_t want, char *out, unsigned cap) {
    out[0] = 0;
    if (!c87_glfree_on)
        return 0;
    static uint8_t *rm;
    if (!rm)
        rm = (uint8_t *)so_symbol(&so_mod, "rgl_rm");
    uint8_t **b = rm ? *(uint8_t ***)(rm + 0x30) : NULL, **e = rm ? *(uint8_t ***)(rm + 0x34) : NULL;
    if (!b || ((uintptr_t)b & 3) || e < b || e - b > 65536) {
        sceClibSnprintf(out, cap, "resource mesh list unreadable");
        return 0;
    }
    uint32_t t0 = sceKernelGetProcessTimeLow();
    /* pass 1 (want > 0): pool bytes per age class of the releasable buffers; the cut is the youngest class
     * that, with every older one, reaches want */
    unsigned cut = 0;
    uint32_t cand_bytes = 0;
    if (want) {
        uint32_t ab[33];
        memset(ab, 0, sizeof(ab));
        for (uint8_t **p = b; p < e; p++) {
            uint8_t *m = *p;
            if (!m || ((uintptr_t)m & 3))
                continue;
            for (int k = 0; k < 2; k++) {
                const c87_vbo *v = vbo_of(U32(m, id_off(k)));
                int lz;
                if (!v || v->ptr == vgl_oom_dummy || !v->ptr || v->size <= 0)
                    continue;
                if (v->last_frame != 0xFFFFFFFFu && (int32_t)(v->last_frame - keep_since) >= 0)
                    continue;
                if (!refill_ok(m, k, &lz))
                    continue;
                ab[age_bucket(v, keep_since)] += pool_bytes(v);
            }
        }
        uint32_t acc = 0;
        int c = 32;
        for (; c >= 0; c--) {
            acc += ab[c];
            if (acc >= want)
                break;
        }
        cut = c < 0 ? 0 : (unsigned)c;
        for (unsigned i = 0; i < 33; i++)
            cand_bytes += ab[i];
    }
    int direct = !gf_req; /* an earlier list not yet deleted: this run uses the deferred path */
    if (direct)
        gf_n = 0;
    unsigned room = gl_mt_pend_room();
    unsigned budget = room > 2048 ? room - 1024 : 0;
    unsigned meshes = 0, n[2] = { 0, 0 }, kb[2] = { 0, 0 }, recent = 0, standin = 0, unsafe = 0, lazy_n = 0,
             unsafe_kb = 0, recent_kb = 0, never = 0, young = 0, deferred = 0;
    uint32_t bytes[2] = { 0, 0 }, rbytes = 0, ubytes = 0, ybytes = 0, pbytes = 0, gbytes = 0;
    for (uint8_t **p = b; p < e; p++) {
        uint8_t *m = *p;
        if (!m || ((uintptr_t)m & 3))
            continue;
        meshes++;
        for (int k = 0; k < 2; k++) {
            uint32_t id = U32(m, id_off(k));
            const c87_vbo *v = vbo_of(id);
            if (!v)
                continue;
            if (v->ptr == vgl_oom_dummy) {
                standin++; /* C retries these */
                continue;
            }
            if (!v->ptr || v->size <= 0)
                continue;
            if (v->last_frame == 0xFFFFFFFFu)
                never++;
            else if ((int32_t)(v->last_frame - keep_since) >= 0) {
                recent++;
                rbytes += (uint32_t)v->size;
                continue;
            }
            int lz;
            if (!refill_ok(m, k, &lz)) {
                unsafe++;
                ubytes += (uint32_t)v->size;
                continue;
            }
            if (want && age_bucket(v, keep_since) < cut) {
                young++;
                ybytes += (uint32_t)v->size;
                continue;
            }
            unsigned int idv = id;
            uint32_t pb = pool_bytes(v);
            if (direct && gf_n < GF_MAX) {
                gf_ids[gf_n++] = idv; /* deleted by c87_glfree_gl at the next render_all */
                gbytes += pb;
            } else if (budget) {
                budget--;
                deferred++;
                glDeleteBuffers_mt(1, &idv); /* game thread: queued, deleted on the GL thread after the next swap + 1 */
            } else
                continue;
            bytes[k] += (uint32_t)v->size;
            pbytes += pb;
            n[k]++;
            lazy_n += lz;
            U32(m, id_off(k)) = 0;
            U32(m, k ? 0x23c : 0x21c) = 0;
            m[dirty_off(k)] = 1;
        }
    }
    if (direct && gf_n) {
        c87_gf_pend_bytes = gbytes;
        __sync_synchronize();
        gf_req = 1;
    }
    kb[0] = bytes[0] >> 10;
    kb[1] = bytes[1] >> 10;
    recent_kb = rbytes >> 10;
    unsafe_kb = ubytes >> 10;
    c87_gf_runs++;
    c87_gf_kb_all += kb[0] + kb[1];
    char tgt[96] = "";
    if (want && cut >= 32)
        sceClibSnprintf(tgt, sizeof(tgt), "oldest first to %u KB of %u KB (never drawn only), ", want >> 10,
                        cand_bytes >> 10);
    else if (want)
        sceClibSnprintf(tgt, sizeof(tgt), "oldest first to %u KB of %u KB (idle >= %u frames), ", want >> 10,
                        cand_bytes >> 10, 1u << cut);
    sceClibSnprintf(out, cap,
                    "%s: %u resource meshes; %sreleased VB %u = %u KB, IB %u = %u KB (%u with data on the card; pool "
                    "storage %u KB, %u deleted at the next render_all, %u deferred%s); kept: drawn since frame %u %u = "
                    "%u KB, younger idle %u = %u KB, refill not provable %u = %u KB, on the stand-in %u; never drawn %u; "
                    "delete list room %u; %u ms",
                    where, meshes, tgt, n[0], kb[0], n[1], kb[1], lazy_n, pbytes >> 10, direct ? gf_n : 0, deferred,
                    direct ? "" : ", an earlier list was still waiting", (unsigned)keep_since, recent, recent_kb, young,
                    ybytes >> 10, unsafe, unsafe_kb, standin, never, room, (sceKernelGetProcessTimeLow() - t0) / 1000);
    return (int)(pbytes >> 10);
}

/* ================================ A: texture census (GL owner thread) =========================== */
volatile uint32_t c87_tex_kb, c87_rt_kb, c87_texout_kb, c87_tex_n, c87_rtn, c87_fbdepth_kb, c87_tex_stamp;
void vglAcctTextures(uint32_t *tex, uint32_t *rt, uint32_t *out, uint32_t *n_tex, uint32_t *n_rt, uint32_t *fb_depth);
void c87_tex_census(void) { /* perf_tick (presenting thread, after the swap) */
    if (!c87_acct_on || !gl_mt_enter_slow(__func__))
        return;
    uint32_t t, r, o, nt, nr, d;
    vglAcctTextures(&t, &r, &o, &nt, &nr, &d);
    gl_mt_leave_slow();
    c87_tex_kb = t >> 10;
    c87_rt_kb = r >> 10;
    c87_texout_kb = o >> 10;
    c87_tex_n = nt;
    c87_rtn = nr;
    c87_fbdepth_kb = d >> 10;
    c87_tex_stamp = vgl_framecount;
}

/* 10 s tick (perf_tick, test builds): retry/release state while it changes (every count in the line, so
 * "waiting 0" is printed when the last entry leaves through a re-send or a destroyed mesh) */
void c87_tick(void) {
    static uint32_t l[12];
    uint32_t c[12] = { c87_rt_added, c87_rt_tried, c87_rt_ok, c87_rt_fail, c87_gf_runs, rt_n, c87_rt_self,
                       c87_rt_gone, c87_rt_full, c87_prio_n, c87_fix_n, gf_gl_runs };
    if (!memcmp(c, l, sizeof(c)))
        return;
    memcpy(l, c, sizeof(c));
    sceClibPrintf("[c87] stand-in retries: %u buffers waiting, %u noted in all, %u tries, %u ok (%u KB), %u failed "
                  "again, %u re-sent by the engine, %u meshes destroyed, %u table full | lend priority %u (%u KB) | "
                  "released %u KB in %u runs (B), %u deleted at render_all | empty after a failed reload: %u marked | "
                  "%u retries dropped (mesh not drawn again)\n",
                  (unsigned)rt_n, c87_rt_added, c87_rt_tried, c87_rt_ok, c87_rt_ok_bytes >> 10, c87_rt_fail, c87_rt_self,
                  c87_rt_gone, c87_rt_full, c87_prio_n, c87_prio_bytes >> 10, c87_gf_kb_all, c87_gf_runs,
                  (unsigned)gf_gl_ids, (unsigned)c87_fix_n, c87_rt_stale);
}

/* shadowauto.c: shadows go ON only while C waits for no stand-in buffer and vitaGL's pools
 * have room for them (they take up to ~4.6 MB of the same pools the bodies' buffers come from) */
int c87_shadow_room(unsigned *vf_kb, unsigned *waiting) {
    size_t vf = vglMemFree(VGL_MEM_RAM) + vglMemFree(VGL_MEM_VRAM) + vglMemFree(VGL_MEM_PHYCONT);
    *vf_kb = (unsigned)(vf >> 10);
    /* A retry asked of a mesh that is no longer drawn (a town left for its menu) stays
     * pending until c87_fb_before drops it; only entries still waiting for room, or asked in the last
     * RT_STALE frames, count */
    unsigned w = 0;
    if (c87_retry_on && rt_n) {
        uint32_t now = vgl_framecount;
        sceKernelLockLwMutex(&rt_mtx, 1, NULL);
        for (unsigned i = 0; i < rt_n; i++)
            if (!rt[i].pend || now - rt[i].last < RT_STALE)
                w++;
        sceKernelUnlockLwMutex(&rt_mtx, 1);
    }
    *waiting = w;
    if (!c87_glfree_on && !c87_retry_on)
        return 1; /* B and C off: the old rule alone */
    return *waiting == 0 && vf >= (8u << 20);
}

/* boot (warband.c vgl_lend_init, after the switch list is read) */
void c87_init(void) {
    c87_acct_on = !port_flag("noc87_acct");
    c87_lendwhy_on = !port_flag("noc87_lendwhy");
    c87_glfree_on = !port_flag("noc87_glfree");
    c87_retry_on = !port_flag("noc87_retry");
    rt_stale_on = !port_flag("noc87_stale");
    c87_lendprio_on = !port_flag("noc87_lendprio");
    c87_lendwide_on = !port_flag("noc87_lendwide");
    c87_tablow_on = !port_flag("noc87_tablow");
    c87_extgate_on = !port_flag("noc87_extgate");
    sceKernelCreateLwMutex(&rt_mtx, "c87_rt", 0, 0, NULL);
    if (c87_retry_on && !lazymesh_dtor_hooked()) {
        c87_retry_on = 0; /* no ~rglMesh hook: a destroyed mesh could stay in the table */
        sceClibPrintf("[c87] stand-in retries off: ~rglMesh not hooked\n");
    }
    if (c87_lendprio_on) {
        uintptr_t tb = so_mod.text_base;
        if (!tb || *(uint32_t *)(tb + 0x1ed990) != 0xebf98d98 || *(uint32_t *)(tb + 0x1ed7b8) != 0xebf98e0e) {
            c87_lendprio_on = 0; /* fill_buffers' glBufferData calls are not where the lr test expects */
            sceClibPrintf("[c87] lend priority off: fill_buffers call sites differ\n");
        }
    }
    sceClibPrintf("[c87] graphics memory: A counters %s, lend refusal reasons %s | B idle mesh buffers released at "
                  "G1/G2 %s | C stand-in retries %s | D lend priority for agents/items %s, mission lend widened when "
                  "the spill is healthy %s | E tableau /4 when vitaGL < 16 MB %s | F vitaGL newlib fallback gated "
                  "in missions %s\n",
                  c87_acct_on ? "on" : "off (noc87_acct)", c87_lendwhy_on ? "on" : "off (noc87_lendwhy)",
                  c87_glfree_on ? "on" : "off (noc87_glfree)", c87_retry_on ? "on" : "off (noc87_retry)",
                  c87_lendprio_on ? "on" : "off (noc87_lendprio)", c87_lendwide_on ? "on" : "off (noc87_lendwide)",
                  c87_tablow_on ? "on" : "off (noc87_tablow)", c87_extgate_on ? "on" : "off (noc87_extgate)");
}

/* patch.c's far LOD family count, for the boot line after the meshes were read (warband.c) */
void c87_lod_family_stats(unsigned *n, unsigned *full) {
    *n = lf_n;
    *full = lf_full;
}
