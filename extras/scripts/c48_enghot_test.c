/*
 * Enghot host test: source/enghot.c compiled on Linux (ENGHOT_HOST, c48_host/enghot_host.h).
 * c48_enghot_test.sh runs it twice: "floorf" (all 2^32 inputs, -O2, no sanitizers) and "flora"
 * (ASan + UBSan).
 *  floorf: enghot_floorf against a transcription of newlib's sf_floor.c (fdlibm, what the port
 *          links; its disassembly in the eboot at 0x81243f18 is this code), bit for bit, every input;
 *          and against the C library's floorf for every non-NaN input.
 *  flora:  a copy of add_flora's loops (the cell and triangle tests, the frame slots the hook reads,
 *          the argument setup of the call at 0x11c1a8) over random terrains, calling ft_hook as the
 *          patched BL does. The "engine" function is a pure stand-in (output bits a hash of the input
 *          bits, its calls counted). Every output must equal the stand-in's output for the same
 *          inputs. Cases: worker on / busy / off, a set with K > 16, K = 0, NaN and -0 offsets, NaN
 *          and -0.3 heights, kinds changed between two add_flora calls on the same set (with and
 *          without the veneer's ft_enter), a call whose inputs differ from add_flora's formula,
 *          failing allocation; no block left after enghot_setup_end.
 */
#include "c48_host/enghot_host.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

uint32_t enghot_floorf(uint32_t i0);
typedef void (*turb_fn)(uint32_t a, uint32_t b, int oct, int flag, const uint32_t *v, uint32_t *out);
void enghot_host_init(turb_fn orig, int mt);
void ft_hook(uint32_t a, uint32_t b, int oct, int flag, const uint32_t *v, uint32_t *out);
void ft_enter(void);
void enghot_setup_end(void);

static int fails;
#define CHECK(c, ...)                                  \
    do {                                               \
        if (!(c)) {                                    \
            fails++;                                   \
            if (fails < 20) {                          \
                printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                printf(__VA_ARGS__);                   \
                printf("\n");                          \
            }                                          \
        }                                              \
    } while (0)

/* ---- host side of enghot_host.h ---- */
int port_flag(const char *name) {
    (void)name;
    return 0;
}
static volatile long live_blocks;
static int alloc_fail;
void *warband_alloc_soft(size_t n) {
    if (alloc_fail)
        return NULL;
    void *p = malloc(n);
    if (p)
        __sync_fetch_and_add(&live_blocks, 1);
    return p;
}
void free_warband(void *p) {
    if (p) {
        __sync_fetch_and_sub(&live_blocks, 1);
        free(p);
    }
}
/* pg2_wk_split: a real second thread takes items with an atomic index, as perfgame2.c */
static pthread_t wk_th;
static pthread_mutex_t wk_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wk_c = PTHREAD_COND_INITIALIZER;
static void (*volatile wk_fn)(void *, int);
static void *volatile wk_ctx;
static volatile int wk_n, wk_next, wk_done, wk_go, wk_busy_mode;
static volatile long wk_items;
static void *wk_main(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&wk_m);
        while (!wk_go)
            pthread_cond_wait(&wk_c, &wk_m);
        pthread_mutex_unlock(&wk_m);
        for (;;) {
            int i = __sync_fetch_and_add(&wk_next, 1);
            if (i >= wk_n)
                break;
            wk_fn(wk_ctx, i);
            __sync_fetch_and_add(&wk_items, 1);
            __sync_fetch_and_add(&wk_done, 1);
        }
        pthread_mutex_lock(&wk_m);
        wk_go = 0;
        pthread_cond_broadcast(&wk_c);
        pthread_mutex_unlock(&wk_m);
    }
    return NULL;
}
int pg2_wk_split(int job, void (*fn)(void *ctx, int i), void *ctx, int n) {
    (void)job;
    if (n < 2 || wk_busy_mode)
        return 0;
    wk_fn = fn;
    wk_ctx = ctx;
    wk_n = n;
    wk_next = 0;
    wk_done = 0;
    __sync_synchronize();
    pthread_mutex_lock(&wk_m);
    wk_go = 1;
    pthread_cond_broadcast(&wk_c);
    pthread_mutex_unlock(&wk_m);
    for (;;) {
        int i = __sync_fetch_and_add(&wk_next, 1);
        if (i >= n)
            break;
        fn(ctx, i);
        __sync_fetch_and_add(&wk_done, 1);
    }
    pthread_mutex_lock(&wk_m);
    while (wk_go)
        pthread_cond_wait(&wk_c, &wk_m);
    pthread_mutex_unlock(&wk_m);
    __sync_synchronize();
    return 1;
}

/* ---- floorf ---- */
static float ref_floorf(float x) { /* newlib libm/math/sf_floor.c */
    static const float huge = 1.0e30f;
    int32_t i0, j0;
    uint32_t i, ix;
    memcpy(&i0, &x, 4);
    ix = (uint32_t)i0 & 0x7fffffff;
    j0 = (int32_t)(ix >> 23) - 0x7f;
    if (j0 < 23) {
        if (j0 < 0) {
            if (huge + x > (float)0.0) {
                if (i0 >= 0)
                    i0 = 0;
                else if (ix != 0)
                    i0 = (int32_t)0xbf800000u;
            }
        } else {
            i = (0x007fffff) >> j0;
            if (((uint32_t)i0 & i) == 0)
                return x;
            if (huge + x > (float)0.0) {
                if (i0 < 0)
                    i0 += (0x00800000) >> j0;
                i0 &= ~i;
            }
        }
    } else {
        if (!(ix < 0x7f800000u))
            return x + x;
        return x;
    }
    memcpy(&x, &i0, 4);
    return x;
}

static int test_floorf(void) {
    uint64_t bad = 0, badc = 0, nan = 0;
    for (uint64_t u = 0; u <= 0xffffffffull; u++) {
        uint32_t b = (uint32_t)u, r, m = enghot_floorf(b);
        float x, rf;
        memcpy(&x, &b, 4);
        rf = ref_floorf(x);
        memcpy(&r, &rf, 4);
        if (r != m && bad++ < 10)
            printf("floorf %08x: newlib %08x enghot %08x\n", b, r, m);
        if (isnan(x)) {
            nan++;
            continue;
        }
        float c = floorf(x);
        uint32_t cb;
        memcpy(&cb, &c, 4);
        if (cb != m && badc++ < 10)
            printf("floorf %08x: libc %08x enghot %08x\n", b, cb, m);
    }
    printf("floorf: 4294967296 inputs, %llu differ from sf_floor.c, %llu (non-NaN, %llu NaN skipped) from libc floorf\n",
           (unsigned long long)bad, (unsigned long long)badc, (unsigned long long)nan);
    return bad || badc;
}

/* ---- flora ---- */
/* offsets as in enghot.c / add_flora */
#define TG_NI 2552
#define TG_NO 2556
#define TG_H  2576
#define TG_HI 37148
#define TG_HJ 148
#define TG_T  0x8e5080
#define TG_TI 28000
#define TG_TJ 112
#define TG_SIZE (TG_T + 252 * TG_TI + 8)

static volatile long eng_calls;
static uint64_t mix64(uint64_t x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ull;
    return x ^ (x >> 33);
}
/* pure stand-in for rgl_recursive_turbulance: output bits from all input bits */
static void fake_turb(uint32_t a, uint32_t b, int oct, int flag, const uint32_t *v, uint32_t *out) {
    __sync_fetch_and_add(&eng_calls, 1);
    uint64_t h = mix64(((uint64_t)a << 32) ^ b ^ ((uint64_t)oct << 7) ^ (uint64_t)flag);
    h = mix64(h ^ v[0]);
    h = mix64(h ^ ((uint64_t)v[1] << 17));
    h = mix64(h ^ ((uint64_t)v[2] << 29));
    out[0] = (uint32_t)h;
    out[1] = (uint32_t)(h >> 32);
    out[2] = (uint32_t)mix64(h);
}

static uint64_t rng = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(void) {
    rng = rng * 6364136223846793005ull + 1442695040888963407ull;
    return (uint32_t)(rng >> 33);
}
static float rndf(float lo, float hi) {
    return lo + (hi - lo) * (float)(rnd() & 0xffffff) / 16777216.0f;
}
static void put_f(uint8_t *p, float f) {
    memcpy(p, &f, 4);
}
static void put_i(uint8_t *p, int32_t v) {
    memcpy(p, &v, 4);
}
static float get_f(const uint8_t *p) {
    float f;
    memcpy(&f, p, 4);
    return f;
}
static int32_t get_i(const uint8_t *p) {
    int32_t v;
    memcpy(&v, p, 4);
    return v;
}

static uint8_t *tg;
static uint8_t set[1040];
static void make_terrain(int ni, int no, int bad_pct) {
    put_i(tg + TG_NI, ni);
    put_i(tg + TG_NO, no);
    for (int i = 0; i <= ni; i++)
        for (int j = 0; j <= no; j++) {
            float h = rndf(-0.2f, 30.0f);
            int r = (int)(rnd() % 100);
            if (r < bad_pct)
                h = (r & 3) == 0 ? NAN : (r & 3) == 1 ? -0.3f : rndf(-5.0f, -0.31f);
            put_f(tg + TG_H + (size_t)i * TG_HI + (size_t)j * TG_HJ, h);
        }
    for (int i = 0; i < ni; i++)
        for (int j = 0; j < no; j++)
            for (int tri = 0; tri < 2; tri++)
                put_i(tg + TG_T + (size_t)i * TG_TI + (size_t)j * TG_TJ + tri * 4, (int32_t)(rnd() % 4) - (rnd() % 8 == 0));
}
static void make_set(int k_n, int odd) {
    put_i(set + 12, k_n);
    for (int k = 0; k < k_n && 32 * k + 40 <= (int)sizeof(set); k++) {
        uint8_t *kd = set + 32 * k;
        put_f(kd + 20, rndf(5.0f, 40.0f));
        put_f(kd + 28, rndf(-500.0f, 500.0f));
        put_f(kd + 32, rndf(-500.0f, 500.0f));
        put_f(kd + 36, (rnd() & 3) == 0 ? -0.0f : rndf(-500.0f, 500.0f));
        if (odd && k == 1)
            put_f(kd + 28, NAN);
    }
}

/* add_flora's loops; every turbulence output checked against the stand-in. inputs_odd: the engine
 * adds 1 ulp to z for one kind (a call whose inputs differ from the formula) */
static long n_calls;
static void run_add_flora(int inputs_odd) {
    uint8_t fr[232] __attribute__((aligned(8)));
    memset(fr, 0, sizeof(fr));
    uintptr_t tgp = (uintptr_t)tg, setp = (uintptr_t)set;
    memcpy(fr + 20, &tgp, sizeof(tgp));
    memcpy(fr + 100, &setp, sizeof(setp));
    int ni = get_i(tg + TG_NI), no = get_i(tg + TG_NO);
    for (int j = 0; j < no; j++) {
        put_i(fr + 180, j);
        float fj = (float)j;
        for (int i = 0; i < ni; i++) {
            const uint8_t *h = tg + TG_H + (size_t)i * TG_HI + (size_t)j * TG_HJ;
            /* vcmpe + ble skip: skip when h <= -0.3 or unordered */
            if (!(get_f(h) > -0.3f) || !(get_f(h + TG_HI) > -0.3f) || !(get_f(h + TG_HJ) > -0.3f) ||
                !(get_f(h + TG_HI + TG_HJ) > -0.3f))
                continue;
            put_i(fr + 176, i);
            float fi = (float)i;
            for (int tri = 0; tri < 2; tri++) {
                put_i(fr + 132, tri);
                int kn = get_i(set + 12);
                if (kn == 0)
                    continue;
                uint32_t ty = (uint32_t)get_i(tg + TG_T + (size_t)i * TG_TI + (size_t)j * TG_TJ + tri * 4);
                if (ty - 1u > 1u)
                    continue;
                for (int k = 0; k < kn; k++) {
                    put_i(fr + 64, k);
                    const uint8_t *kd = set + 32 * k;
                    float x = fi + get_f(kd + 28), y = fj + get_f(kd + 32);
                    volatile float s30 = 0.0f;
                    float z = get_f(kd + 36) + s30;
                    uint32_t *v = (uint32_t *)(fr + 192), *out = (uint32_t *)(fr + 208);
                    memcpy(&v[0], &x, 4);
                    memcpy(&v[1], &y, 4);
                    memcpy(&v[2], &z, 4);
                    if (inputs_odd && k == 0 && ((i + j) & 7) == 3)
                        v[2] += 1;
                    uint32_t a = (uint32_t)get_i(kd + 20), want[3];
                    out[0] = out[1] = out[2] = 0xdeadbeef;
                    ft_hook(a, 0x3F19999Au, 3, 0, v, out);
                    long e0 = eng_calls;
                    fake_turb(a, 0x3F19999Au, 3, 0, v, want);
                    eng_calls = e0; /* the check's own call is not the engine's */
                    CHECK(!memcmp(out, want, 12), "cell %d,%d tri %d kind %d: %08x %08x %08x want %08x %08x %08x", i, j,
                          tri, k, out[0], out[1], out[2], want[0], want[1], want[2]);
                    n_calls++;
                }
            }
        }
    }
}

static long table_calls(long e0) {
    return eng_calls - e0;
}

static int test_flora(void) {
    tg = calloc(1, TG_SIZE);
    if (!tg)
        return 1;
    pthread_create(&wk_th, NULL, wk_main, NULL);
    enghot_host_init(fake_turb, 1);

    struct { int ni, no, k, bad, worker, busy, odd, fail, enter; const char *what; } cs[] = {
        { 182, 184, 5, 10, 1, 0, 0, 0, 1, "siege-sized, worker" },
        { 182, 184, 5, 10, 1, 1, 0, 0, 1, "siege-sized, worker busy" },
        { 120, 130, 4, 0, 0, 0, 0, 0, 1, "field-sized, no worker" },
        { 60, 70, 3, 40, 1, 0, 0, 0, 1, "many invalid cells" },
        { 60, 70, 0, 10, 1, 0, 0, 0, 1, "K = 0" },
        { 40, 50, 20, 10, 1, 0, 0, 0, 1, "K = 20 (> 16): engine only" },
        { 200, 250, 16, 5, 1, 0, 0, 0, 1, "K = 16, big grid" },
        { 50, 60, 6, 10, 1, 0, 1, 0, 1, "NaN offset, odd inputs" },
        { 50, 60, 6, 10, 1, 0, 0, 1, 1, "allocation fails" },
        { 1, 1, 2, 0, 1, 0, 0, 0, 1, "1x1" },
    };
    for (unsigned c = 0; c < sizeof(cs) / sizeof(cs[0]); c++) {
        make_terrain(cs[c].ni, cs[c].no, cs[c].bad);
        make_set(cs[c].k, cs[c].odd);
        enghot_host_init(fake_turb, cs[c].worker);
        wk_busy_mode = cs[c].busy;
        alloc_fail = cs[c].fail;
        long e0 = eng_calls, c0 = n_calls, w0 = wk_items;
        ft_enter();
        run_add_flora(cs[c].odd);
        long calls = n_calls - c0, eng = table_calls(e0);
        printf("flora %-30s: %ld calls, engine stand-in ran %ld times, worker rows %ld\n", cs[c].what, calls, eng,
               wk_items - w0);
        if (cs[c].k > 16 || cs[c].fail)
            CHECK(eng == calls, "%s: engine %ld calls %ld", cs[c].what, eng, calls);
        else if (calls)
            CHECK(eng < calls || cs[c].odd, "%s: no saving (engine %ld of %ld)", cs[c].what, eng, calls);
        if (cs[c].worker && !cs[c].busy && !cs[c].fail && cs[c].k && cs[c].k <= 16 && cs[c].no > 2)
            CHECK(wk_items > w0, "%s: worker took no row", cs[c].what);
        enghot_setup_end();
        CHECK(live_blocks == 0, "%s: %ld blocks left", cs[c].what, live_blocks);
    }

    /* same set pointer, kinds changed between two add_flora calls */
    alloc_fail = 0;
    wk_busy_mode = 0;
    make_terrain(80, 90, 10);
    make_set(5, 0);
    for (int enter = 1; enter >= 0; enter--) {
        ft_enter();
        run_add_flora(0);
        make_set(5, 0); /* new offsets, same pointer */
        if (enter)
            ft_enter();
        long e0 = eng_calls, c0 = n_calls;
        run_add_flora(0);
        printf("flora kinds changed, %s ft_enter: %ld calls, engine stand-in %ld\n", enter ? "with" : "without",
               n_calls - c0, eng_calls - e0);
    }
    enghot_setup_end();
    CHECK(live_blocks == 0, "kinds changed: %ld blocks left", live_blocks);

    /* 30 random setups */
    for (int r = 0; r < 30; r++) {
        int ni = 1 + (int)(rnd() % 200), no = 1 + (int)(rnd() % 249), k = (int)(rnd() % 9);
        make_terrain(ni, no, (int)(rnd() % 60));
        make_set(k, (int)(rnd() & 1));
        enghot_host_init(fake_turb, (int)(rnd() & 1));
        wk_busy_mode = (rnd() % 4) == 0;
        alloc_fail = (rnd() % 10) == 0;
        for (int s = 0; s < 4; s++) {
            if (rnd() & 1)
                make_set((int)(rnd() % 9), (int)(rnd() & 1));
            ft_enter();
            run_add_flora((int)(rnd() % 3 == 0));
        }
        enghot_setup_end();
        CHECK(live_blocks == 0, "random %d: %ld blocks left", r, live_blocks);
    }
    alloc_fail = 0;
    printf("flora: %ld calls checked\n", n_calls);
    free(tg);
    return 0;
}

int main(int argc, char **argv) {
    int which = argc > 1 ? (strcmp(argv[1], "floorf") == 0 ? 1 : 2) : 3;
    if (which & 1)
        test_floorf() ? fails++ : 0;
    if (which & 2)
        test_flora();
    printf(fails ? "FAILED: %d\n" : "ALL OK (%d failures)\n", fails);
    return fails ? 1 : 0;
}
