/* trkcore.h - trkfast core (perfmap.c), shared with the host test extras/scripts/c81_trk_test.c.
 * Game::update_tracks 0x32d6a4..0x32d7e4 for one track vector [b, *pe) of 92-byte tracks, both engine
 * passes in one walk (see perfmap.c section 3). Compile without fast-math and contraction. */
#ifndef WARBAND_TRKCORE_H
#define WARBAND_TRKCORE_H
#include <stdint.h>
#include <string.h>

#define TRK_SZ 92
typedef struct {
    float dt, px, py, pz, r2;
} trk_p;

/* pass 1 for one track: age += dt; discovery bit 29 when inside the tracking radius */
static inline void trk_age_mark(uint8_t *t, const trk_p *k) {
    float a = *(volatile float *)(t + 20) + k->dt;
    *(volatile float *)(t + 20) = a;
    uint32_t f = *(volatile uint32_t *)(t + 24);
    if (f & 0x20000000u)
        return;
    float dx = *(volatile float *)(t + 0) - k->px;
    float dy = *(volatile float *)(t + 4) - k->py;
    float dz = *(volatile float *)(t + 8) - k->pz;
    float d = dx * dx + dy * dy;
    d = d + dz * dz;
    if (d < k->r2)
        *(volatile uint32_t *)(t + 24) = f | 0x20000000u;
}

/* both passes; *pe moves as the engine moves the vector end */
static inline void trk_core(uint8_t *b, uint8_t **pe, const trk_p *k, float maxlife) {
    uint8_t *e = *pe;
    int n = (int)((e - b) / TRK_SZ);
    int last = n - 1, i = 0, proc = 0;
    while (i <= last) {
        uint8_t *t = b + i * TRK_SZ;
        __builtin_prefetch(t + 6 * TRK_SZ);
        __builtin_prefetch(t + 6 * TRK_SZ + 28);
        if (!proc)
            trk_age_mark(t, k);
        uint32_t h26 = *(const volatile uint16_t *)(t + 26);
        float thr = maxlife * ((float)(int32_t)(16u | (h26 & 15u)) * 0.03125f);
        if (*(const volatile float *)(t + 20) > thr) {
            uint8_t *src = b + last * TRK_SZ;
            if (src != t)
                trk_age_mark(src, k); /* the track moved in: aged/marked in place first, as pass 1 left it */
            memmove(t, src, TRK_SZ);
            last--;
            proc = 1;
        } else {
            i++;
            proc = 0;
        }
    }
    if ((uint32_t)last < (uint32_t)(n - 1)) { /* every track expired (last -1): the engine keeps the size */
        uint8_t *ne = b + (last + 1) * TRK_SZ;
        if (ne != e)
            *pe = ne;
    }
}
#endif
