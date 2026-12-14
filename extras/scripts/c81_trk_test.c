/* c81_trk_test.c - host test of source/trkcore.h (trkfast) against a literal transcription of the
 * two passes of Game::update_tracks (0x32d6a4..0x32d7e4, engine disassembly). Random track vectors: ages near
 * the expiry threshold, flags, positions on the tracking radius, NaN/inf, every track expiring, dt.
 * Build/run: extras/scripts/c81_trk_test.sh [rounds] */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../source/trkcore.h"

static uint32_t rs = 12345;
static uint32_t rnd(void) {
    rs ^= rs << 13;
    rs ^= rs >> 17;
    rs ^= rs << 5;
    return rs;
}
static float frand(float lo, float hi) { return lo + (hi - lo) * (float)(rnd() & 0xffffff) / 16777216.0f; }
static float fb(uint32_t u) {
    float f;
    memcpy(&f, &u, 4);
    return f;
}

/* the engine, literally: pass 1 over [b, e), then pass 2 with swap-with-last removal */
static void engine(uint8_t *b, uint8_t **pe, const trk_p *k, float maxlife) {
    for (uint8_t *t = b; t < *pe; t += 92) {
        float a = *(float *)(t + 20);
        a = a + k->dt;
        *(float *)(t + 20) = a;
        uint32_t f = *(uint32_t *)(t + 24);
        if (f & 0x20000000u)
            continue;
        float s0 = *(float *)(t + 0) - k->px, s4 = *(float *)(t + 4) - k->py, s2 = *(float *)(t + 8) - k->pz;
        s0 = s0 * s0;
        s4 = s4 * s4;
        s2 = s2 * s2;
        s0 = s0 + s4;
        s0 = s0 + s2;
        if (s0 < k->r2) /* vcmpe; orrmi/strmi */
            *(uint32_t *)(t + 24) = f | 0x20000000u;
    }
    int n = (int)((*pe - b) / 92);
    int last = n - 1;
    if (last >= 0) {
        int i = 0;
        for (;;) {
            uint8_t *t = b + i * 92;
            uint32_t r2 = *(uint16_t *)(t + 26);
            r2 = (r2 & 15) | 16; /* bfi r2, #1, #4, #28 */
            float s0 = (float)(int32_t)r2;
            s0 = s0 * 0.03125f;
            s0 = maxlife * s0;
            float age = *(float *)(t + 20);
            if (age > s0) { /* not ble */
                memcpy(t, b + last * 92, 92);
                last--;
                if (i <= last)
                    continue;
                break;
            }
            int old = i;
            i++;
            if (!(old < last))
                break;
        }
    }
    int nm1 = (int)((*pe - b) / 92) - 1;
    if ((uint32_t)last < (uint32_t)nm1) {
        uint8_t *ne = b + (last + 1) * 92 ;
        if (ne != *pe)
            *pe = ne;
    }
}

static float special(float v) {
    switch (rnd() % 64) {
    case 0: return NAN;
    case 1: return INFINITY;
    case 2: return -INFINITY;
    case 3: return fb(0x00000001u);
    case 4: return -0.0f;
    default: return v;
    }
}

int main(int argc, char **argv) {
    int rounds = argc > 1 ? atoi(argv[1]) : 20000;
    long tracks = 0, removed = 0, kept_all = 0, bad = 0;
    static uint8_t A[400 * 92], B[400 * 92];
    for (int r = 0; r < rounds; r++) {
        int n = (int)(rnd() % 6 == 0 ? rnd() % 4 : rnd() % 400);
        trk_p k;
        k.dt = rnd() % 8 ? frand(0.0f, 0.2f) : special(frand(-1.0f, 1.0f));
        k.px = frand(-200, 200);
        k.py = frand(-200, 200);
        k.pz = frand(-5, 5);
        float rad = frand(0, 20);
        k.r2 = rnd() % 10 ? rad * rad : (rnd() & 1 ? -0.1f : special(rad));
        int sk = (int)(rnd() % 12);
        float maxlife = (float)sk + 8.0f;
        int mode = (int)(rnd() % 4); /* 3: every track old */
        for (int i = 0; i < n; i++) {
            uint8_t *t = A + i * 92;
            for (int j = 0; j < 92; j++)
                t[j] = (uint8_t)rnd();
            float ang = frand(0, 6.2831853f), d = rad * (rnd() % 3 ? frand(0.9f, 1.1f) : frand(0, 3));
            *(float *)(t + 0) = special(k.px + d * cosf(ang));
            *(float *)(t + 4) = k.py + d * sinf(ang);
            *(float *)(t + 8) = k.pz + frand(-1, 1);
            uint32_t f = rnd();
            if (rnd() & 1)
                f &= ~0x20000000u;
            *(uint32_t *)(t + 24) = f;
            uint32_t h = *(uint16_t *)(t + 26);
            float thr = maxlife * ((float)(int32_t)((h & 15) | 16) * 0.03125f);
            float age = mode == 3 ? thr + 1.0f : thr + frand(-0.3f, 0.3f);
            if (rnd() % 20 == 0)
                age = nextafterf(thr - k.dt, rnd() & 1 ? 1e9f : -1e9f);
            *(float *)(t + 20) = special(age);
        }
        if (n && rnd() % 3 == 0) { /* the radius exactly at one track's distance (or 1 ulp above) */
            uint8_t *t = A + (rnd() % (uint32_t)n) * 92;
            float s0 = *(float *)(t + 0) - k.px, s4 = *(float *)(t + 4) - k.py, s2 = *(float *)(t + 8) - k.pz;
            float d = s0 * s0 + s4 * s4;
            d = d + s2 * s2;
            k.r2 = rnd() & 1 ? d : nextafterf(d, INFINITY);
            *(uint32_t *)(t + 24) &= ~0x20000000u;
        }
        memcpy(B, A, sizeof(A));
        uint8_t *ea = A + n * 92, *eb = B + n * 92;
        engine(A, &ea, &k, maxlife);
        trk_core(B, &eb, &k, maxlife);
        tracks += n;
        removed += n - (ea - A) / 92;
        if (n && ea == A + n * 92 && mode == 3)
            kept_all++;
        if ((ea - A) != (eb - B) || memcmp(A, B, (size_t)n * 92)) {
            if (bad++ < 5)
                printf("MISMATCH round %d: n %d, engine size %d, C size %d\n", r, n, (int)((ea - A) / 92),
                       (int)((eb - B) / 92));
        }
    }
    printf("c81 trk test: %d rounds, %ld tracks, %ld removed, %ld all-expired vectors kept their size, %ld MISMATCH\n",
           rounds, tracks, removed, kept_all, bad);
    return bad != 0;
}
