/* audconv.c - Ogg Vorbis -> IMA ADPCM WAV, see audconv.h.
 *
 * The resampler and encoder follow FFmpeg 8 (libswresample/resample.c, resample_template.c,
 * swresample.c, rematrix.c, audioconvert.c; libavcodec/adpcmenc.c; libavformat/wavenc.c), LGPL 2.1+;
 * the build_filter / av_bessel_i0 arithmetic is reproduced operation for operation. */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <zlib.h>
#include <ogg/ogg.h>
#include <vorbis/codec.h>
#ifdef __vita__
#include <psp2/kernel/processmgr.h>
#endif

#include "audconv.h"
#include "vorbfast.h"

#ifdef __FAST_MATH__
#warning "audconv.c: build without -ffast-math (and with -ffp-contract=off) so device and host outputs match"
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#ifndef M_SQRT1_2
#define M_SQRT1_2 0.70710678118654752440
#endif

#define CHUNK 1024 /* frames per pipeline chunk */
#define SRC_READ 32768 /* bytes per source read (was 8192) */

static uint64_t now_us(void) {
#ifdef __vita__
    return sceKernelGetProcessTimeWide();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
#endif
}

static inline int16_t clip16(int v) { return (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v); }
static inline void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void put32(uint8_t *p, uint32_t v) { put16(p, v); put16(p + 2, v >> 16); }
static inline uint32_t get32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

/* ---- IMA ADPCM ------------------------------------------------------------------------------- */

static const int16_t ima_step[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73,
    80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494,
    544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499,
    2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487,
    12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
};
static const int8_t ima_index[16] = { -1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8 };
static const int8_t yamaha_diff[16] = { 1, 3, 5, 7, 9, 11, 13, 15, -1, -3, -5, -7, -9, -11, -13, -15 };

/* adpcmenc.c adpcm_ima_compress_sample */
static inline uint8_t ima_comp(int16_t *prev, uint8_t *idx, int16_t sample) {
    int step = ima_step[*idx];
    int delta = sample - *prev;
    int a4 = (delta < 0 ? -delta : delta) * 4;
    /* min(7, a4 / step) by comparisons (the A9 has no divide instruction) */
    int q = a4 >= step * 4 ? 4 : 0;
    if (a4 >= step * (q + 2))
        q += 2;
    if (a4 >= step * (q + 1))
        q += 1;
    int nib = q + (delta < 0) * 8;
    *prev = clip16(*prev + step * yamaha_diff[nib] / 8);
    int i = *idx + ima_index[nib];
    *idx = (uint8_t)(i < 0 ? 0 : i > 88 ? 88 : i);
    return (uint8_t)nib;
}

void aud_ima_init(aud_ima *e, int ch) {
    memset(e, 0, sizeof(*e));
    e->ch = ch;
    e->spb = aud_ima_spb(ch);
}

void aud_ima_block(aud_ima *e, const int16_t *pcm, uint8_t *out) {
    int ch = e->ch;
    uint8_t *d = out;
    for (int c = 0; c < ch; c++) {
        e->prev[c] = pcm[c];
        put16(d, (uint16_t)e->prev[c]);
        d[2] = e->idx[c];
        d[3] = 0;
        d += 4;
    }
    uint32_t groups = (e->spb - 1) / 8;
    /* the predictor state in locals (pcm and e->prev are both int16_t: every output byte would
     * otherwise store and reload it) */
    int16_t prev[AUD_MAX_CH];
    uint8_t idx[AUD_MAX_CH];
    for (int c = 0; c < ch; c++) {
        prev[c] = e->prev[c];
        idx[c] = e->idx[c];
    }
    for (uint32_t g = 0; g < groups; g++)
        for (int c = 0; c < ch; c++) {
            const int16_t *s = pcm + (1 + g * 8) * ch + c;
            int16_t p = prev[c];
            uint8_t x = idx[c];
            for (int j = 0; j < 8; j += 2) {
                uint8_t v = ima_comp(&p, &x, s[j * ch]);
                v |= (uint8_t)(ima_comp(&p, &x, s[(j + 1) * ch]) << 4);
                *d++ = v;
            }
            prev[c] = p;
            idx[c] = x;
        }
    for (int c = 0; c < ch; c++) {
        e->prev[c] = prev[c];
        e->idx[c] = idx[c];
    }
}

/* adpcm.c adpcm_ima_wav (4 bits) expansion */
static inline int16_t ima_expand(int16_t *pred, int *idx, int nib) {
    int step = ima_step[*idx];
    int diff = step >> 3;
    if (nib & 4) diff += step;
    if (nib & 2) diff += step >> 1;
    if (nib & 1) diff += step >> 2;
    int p = (nib & 8) ? *pred - diff : *pred + diff;
    *pred = clip16(p);
    int i = *idx + ima_index[nib];
    *idx = i < 0 ? 0 : i > 88 ? 88 : i;
    return *pred;
}

void aud_ima_decode_block(int ch, const uint8_t *in, int16_t *pcm) {
    uint32_t spb = aud_ima_spb(ch);
    int16_t pred[AUD_MAX_CH];
    int idx[AUD_MAX_CH];
    for (int c = 0; c < ch; c++) {
        pred[c] = (int16_t)(in[4 * c] | in[4 * c + 1] << 8);
        idx[c] = in[4 * c + 2] > 88 ? 88 : in[4 * c + 2];
        pcm[c] = pred[c];
    }
    const uint8_t *s = in + 4 * ch;
    for (uint32_t g = 0; g < (spb - 1) / 8; g++)
        for (int c = 0; c < ch; c++)
            for (int k = 0; k < 4; k++) {
                uint8_t b = *s++;
                uint32_t f = 1 + g * 8 + 2 * k;
                pcm[f * ch + c] = ima_expand(&pred[c], &idx[c], b & 15);
                pcm[(f + 1) * ch + c] = ima_expand(&pred[c], &idx[c], b >> 4);
            }
}

/* wavenc.c with -c:a adpcm_ima_wav: RIFF, fmt (WAVEFORMATEX, cbSize 2 + samples per block),
 * fact, LIST/INFO/ISFT "Lavf62.3.100", data. nAvgBytesPerSec is the encoder's default bit rate
 * (128 kb/s) / 8, as ffmpeg writes it. */
void aud_wav_header(uint8_t h[AUD_HDR_SIZE], int ch, int rate, uint32_t n) {
    uint32_t data = aud_ima_data_size(ch, n);
    memcpy(h, "RIFF", 4);
    put32(h + 4, AUD_HDR_SIZE - 8 + data);
    memcpy(h + 8, "WAVEfmt ", 8);
    put32(h + 16, 20);
    put16(h + 20, 0x0011);
    put16(h + 22, (uint32_t)ch);
    put32(h + 24, (uint32_t)rate);
    put32(h + 28, 16000);
    put16(h + 32, AUD_BLOCK_ALIGN);
    put16(h + 34, 4);
    put16(h + 36, 2);
    put16(h + 38, aud_ima_spb(ch));
    memcpy(h + 40, "fact", 4);
    put32(h + 44, 4);
    put32(h + 48, n);
    memcpy(h + 52, "LIST", 4);
    put32(h + 56, 26);
    memcpy(h + 60, "INFOISFT", 8);
    put32(h + 68, 13);
    memcpy(h + 72, "Lavf62.3.100\0\0", 14);
    memcpy(h + 86, "data", 4);
    put32(h + 90, data);
}

int aud_wav_check(const uint8_t *hdr, uint64_t file_size, int ch, int rate, uint32_t *n_out) {
    if (file_size < AUD_HDR_SIZE || file_size > 0x7fffffffu)
        return 0;
    uint32_t n = get32(hdr + 48);
    uint8_t ref[AUD_HDR_SIZE];
    aud_wav_header(ref, ch, rate, n);
    /* lengths: RIFF 4..7, fact 48..51 (taken from hdr), data 90..93 */
    if (memcmp(hdr, ref, 4) || memcmp(hdr + 8, ref + 8, 40) || memcmp(hdr + 52, ref + 52, 38))
        return 0;
    uint32_t data = (uint32_t)file_size - AUD_HDR_SIZE;
    if (get32(hdr + 4) != (uint32_t)file_size - 8 || get32(hdr + 90) != data || data != aud_ima_data_size(ch, n))
        return 0;
    if (n_out)
        *n_out = n;
    return 1;
}

/* ---- resampler --------------------------------------------------------------------------- */

static inline double eval_poly(const double *coeff, int size, double x) {
    double sum = coeff[size - 1];
    for (int i = size - 2; i >= 0; --i) {
        sum *= x;
        sum += coeff[i];
    }
    return sum;
}

/* libavutil/mathematics.c av_bessel_i0 */
static double bessel_i0(double x) {
    static const double p1[] = {
        -2.2335582639474375249e+15, -5.5050369673018427753e+14, -3.2940087627407749166e+13,
        -8.4925101247114157499e+11, -1.1912746104985237192e+10, -1.0313066708737980747e+08,
        -5.9545626019847898221e+05, -2.4125195876041896775e+03, -7.0935347449210549190e+00,
        -1.5453977791786851041e-02, -2.5172644670688975051e-05, -3.0517226450451067446e-08,
        -2.6843448573468483278e-11, -1.5982226675653184646e-14, -5.2487866627945699800e-18,
    };
    static const double q1[] = {
        -2.2335582639474375245e+15, 7.8858692566751002988e+12, -1.2207067397808979846e+10,
        1.0377081058062166144e+07,  -4.8527560179962773045e+03, 1.0,
    };
    static const double p2[] = {
        -2.2210262233306573296e-04, 1.3067392038106924055e-02, -4.4700805721174453923e-01,
        5.5674518371240761397e+00,  -2.3517945679239481621e+01, 3.1611322818701131207e+01,
        -9.6090021968656180000e+00,
    };
    static const double q2[] = {
        -5.5194330231005480228e-04, 3.2547697594819615062e-02, -1.1151759188741312645e+00,
        1.3982595353892851542e+01,  -6.0228002066743340583e+01, 8.5539563258012929600e+01,
        -3.1446690275135491500e+01, 1.0,
    };
    if (x == 0)
        return 1.0;
    x = fabs(x);
    if (x <= 15) {
        double y = x * x;
        return eval_poly(p1, 15, y) / eval_poly(q1, 6, y);
    } else {
        double y = 1 / x - 1.0 / 15;
        double r = eval_poly(p2, 7, y) / eval_poly(q2, 8, y);
        double factor = exp(x) / sqrt(x);
        return factor * r;
    }
}

static int64_t gcd64(int64_t a, int64_t b) {
    while (b) {
        int64_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}

struct aud_rs {
    int nch;
    int P, L, alloc;
    float *bank;                     /* (P + 1) * alloc, rows = phases (+ the linear-interp row) */
    int src_incr, dst_incr, div, mod;
    int index, frac;                 /* phase within the current input sample, fraction */
    int linear;
    double inv_src_incr;
    float *buf[AUD_MAX_CH];          /* E[b0 .. b0 + cnt): input extended by the reflections */
    int cap, cnt;
    int64_t b0, s, nx;               /* s: start of the next output's window; nx: real inputs */
    int started;
    float *out[AUD_MAX_CH];          /* output chunk */
    int nout;
};

/* resample.c build_filter, Kaiser, float bank, scale 1 */
static int build_filter(float *filter, double factor, int tap_count, int alloc, int phase_count, double kaiser_beta) {
    int ph_nb = phase_count % 2 ? phase_count : phase_count / 2 + 1;
    double *tab = malloc(sizeof(double) * (size_t)(tap_count + 1));
    double *sin_lut = malloc(sizeof(double) * (size_t)ph_nb);
    const int center = (tap_count - 1) / 2;
    double norm = 0;
    if (!tab || !sin_lut) {
        free(tab);
        free(sin_lut);
        return -1;
    }
    if (factor > 1.0)
        factor = 1.0;
    if (factor == 1.0)
        for (int ph = 0; ph < ph_nb; ph++)
            sin_lut[ph] = sin(M_PI * ph / phase_count) * (center & 1 ? 1 : -1);
    for (int ph = 0; ph < ph_nb; ph++) {
        double s = factor == 1.0 ? sin_lut[ph] : 0;
        for (int i = 0; i < tap_count; i++) {
            double x = M_PI * ((double)(i - center) - (double)ph / phase_count) * factor, y, w;
            if (x == 0)
                y = 1.0;
            else if (factor == 1.0)
                y = s / x;
            else
                y = sin(x) / x;
            w = 2.0 * x / (factor * tap_count * M_PI);
            y *= bessel_i0(kaiser_beta * sqrt(1 - w * w > 0 ? 1 - w * w : 0));
            tab[i] = y;
            s = -s;
            if (!ph)
                norm += y;
        }
        for (int i = 0; i < tap_count; i++)
            filter[ph * alloc + i] = (float)(tab[i] * 1 / norm);
        if (phase_count % 2)
            continue;
        for (int i = 0; i < tap_count; i++)
            filter[(phase_count - ph) * alloc + tap_count - 1 - i] = filter[ph * alloc + i];
    }
    free(tab);
    free(sin_lut);
    return 0;
}

aud_rs *aud_rs_new(int in_rate, int out_rate, int nch) {
    if (in_rate <= 0 || out_rate <= 0 || in_rate > 1000000 || out_rate > 1000000 || nch < 1 || nch > AUD_MAX_CH)
        return NULL;
    const int filter_size = 32, phase_shift = 10;
    const double cutoff = 0.97, kaiser_beta = 9;
    double factor = out_rate * cutoff / in_rate;
    if (factor > 1.0)
        factor = 1.0;
    int P = 1 << phase_shift;
    int L = (int)ceil(filter_size / factor);
    if (L < 1)
        L = 1;
    if (L > 1)
        L = (L + 1) & ~1;
    /* exact_rational */
    int64_t g = gcd64(out_rate, in_rate);
    if (out_rate / g <= P)
        P = (int)(out_rate / g);
    /* av_reduce(out_rate, in_rate * P), exact for these magnitudes */
    int64_t num = out_rate, den = (int64_t)in_rate * P;
    g = gcd64(num, den);
    num /= g;
    den /= g;
    if (num > 0x3fffffff || den > 0x3fffffff)
        return NULL;
    aud_rs *r = calloc(1, sizeof(*r));
    if (!r)
        return NULL;
    r->nch = nch;
    r->P = P;
    r->L = L;
    r->alloc = (L + 7) & ~7;
    r->src_incr = (int)num;
    r->dst_incr = (int)den;
    while (r->dst_incr < (1 << 20) && r->src_incr < (1 << 20)) {
        r->dst_incr *= 2;
        r->src_incr *= 2;
    }
    r->div = r->dst_incr / r->src_incr;
    r->mod = r->dst_incr % r->src_incr;
    r->linear = r->mod != 0; /* linear_interp=1; frac stays 0 when mod is 0 */
    r->inv_src_incr = 1.0 / r->src_incr;
    r->bank = calloc((size_t)r->alloc * (size_t)(P + 1), sizeof(float));
    r->cap = 2 * L + 2 + 2 * CHUNK;
    for (int c = 0; c < nch; c++) {
        r->buf[c] = malloc(sizeof(float) * (size_t)r->cap);
        r->out[c] = malloc(sizeof(float) * CHUNK);
    }
    int bad = !r->bank;
    for (int c = 0; c < nch; c++)
        bad |= !r->buf[c] || !r->out[c];
    if (bad || build_filter(r->bank, factor, L, r->alloc, P, kaiser_beta)) {
        aud_rs_free(r);
        return NULL;
    }
    /* the extra row for linear interpolation (resample_init's two memcpy) */
    memcpy(r->bank + r->alloc * P + 1, r->bank, sizeof(float) * (size_t)(r->alloc - 1));
    r->bank[r->alloc * P] = r->bank[r->alloc - 1];
    r->b0 = -L;
    r->cnt = L; /* L slots for the front reflection, filled when started */
    return r;
}

void aud_rs_free(aud_rs *r) {
    if (!r)
        return;
    free(r->bank);
    for (int c = 0; c < AUD_MAX_CH; c++) {
        free(r->buf[c]);
        free(r->out[c]);
    }
    free(r);
}

void aud_rs_info(const aud_rs *r, int *taps, int *phases) {
    if (taps)
        *taps = r->L;
    if (phases)
        *phases = r->P;
}

uint32_t aud_rs_bank_crc(const aud_rs *r) {
    return (uint32_t)crc32(crc32(0L, Z_NULL, 0), (const Bytef *)r->bank,
                           (uInt)(sizeof(float) * (size_t)r->alloc * (size_t)(r->P + 1)));
}

typedef int (*rs_emit_fn)(void *u, float *const *ch, int n);

static int rs_emit(aud_rs *r, rs_emit_fn emit, void *u) {
    int n = r->nout;
    r->nout = 0;
    return n ? emit(u, r->out, n) : 0;
}

/* All outputs whose window lies inside the buffer (resample_common / resample_linear). */
static int rs_run(aud_rs *r, rs_emit_fn emit, void *u) {
    const int L = r->L, P = r->P, alloc = r->alloc;
    int64_t end = r->b0 + r->cnt;
    while (r->s + L <= end) {
        int off = (int)(r->s - r->b0);
        const float *f = r->bank + (size_t)alloc * (size_t)r->index;
        for (int c = 0; c < r->nch; c++) {
            const float *x = r->buf[c] + off;
            float v;
            if (!r->linear) {
                float val = 0, val2 = 0;
                int i;
                for (i = 0; i + 1 < L; i += 2) {
                    val += x[i] * f[i];
                    val2 += x[i + 1] * f[i + 1];
                }
                if (i < L)
                    val += x[i] * f[i];
                v = val + val2;
            } else {
                float val = 0, v2 = 0;
                for (int i = 0; i < L; i++) {
                    val += x[i] * f[i];
                    v2 += x[i] * f[i + alloc];
                }
                val = (float)((double)val + (double)(float)(v2 - val) * r->inv_src_incr * r->frac);
                v = val;
            }
            r->out[c][r->nout] = v;
        }
        if (++r->nout == CHUNK) {
            int e = rs_emit(r, emit, u);
            if (e)
                return e;
        }
        r->frac += r->mod;
        r->index += r->div;
        if (r->frac >= r->src_incr) {
            r->frac -= r->src_incr;
            r->index++;
        }
        while (r->index >= P) {
            r->s++;
            r->index -= P;
        }
    }
    return rs_emit(r, emit, u);
}

static int rs_room(aud_rs *r, int n) {
    if (r->cnt + n <= r->cap)
        return 0;
    if (r->started && r->s > r->b0) {
        int drop = (int)(r->s - r->b0);
        if (drop > r->cnt)
            drop = r->cnt;
        for (int c = 0; c < r->nch; c++)
            memmove(r->buf[c], r->buf[c] + drop, sizeof(float) * (size_t)(r->cnt - drop));
        r->b0 += drop;
        r->cnt -= drop;
    }
    if (r->cnt + n <= r->cap)
        return 0;
    int cap = r->cnt + n + CHUNK;
    for (int c = 0; c < r->nch; c++) {
        float *b = realloc(r->buf[c], sizeof(float) * (size_t)cap);
        if (!b)
            return AUD_E_NOMEM;
        r->buf[c] = b;
    }
    r->cap = cap;
    return 0;
}

/* invert_initial_buffer: E[-k] = x[k] for k = 1..L; the first window starts at -(L-1)/2. */
static void rs_start(aud_rs *r) {
    for (int c = 0; c < r->nch; c++)
        for (int k = 1; k <= r->L; k++)
            r->buf[c][r->L - k] = r->buf[c][r->L + k];
    r->started = 1;
    r->s = -((r->L - 1) / 2);
    r->index = 0;
    r->frac = 0;
}

static int rs_push(aud_rs *r, float *const *in, int n, rs_emit_fn emit, void *u) {
    int e = rs_room(r, n);
    if (e)
        return e;
    for (int c = 0; c < r->nch; c++)
        memcpy(r->buf[c] + r->cnt, in[c], sizeof(float) * (size_t)n);
    r->cnt += n;
    r->nx += n;
    if (!r->started) {
        if (r->nx < r->L + 1)
            return 0;
        rs_start(r);
    }
    return rs_run(r, emit, u);
}

/* resample_flush: the last (min(R, L) + 1) / 2 samples mirrored after the end, R = samples from the
 * next window start on. (Inputs shorter than L + 1 samples: ffmpeg's handling differs; such short
 * sounds are not in the game.) */
static int rs_flush(aud_rs *r, rs_emit_fn emit, void *u) {
    int R = r->started ? (int)(r->b0 + r->cnt - r->s) : (int)r->nx;
    int refl = ((R < r->L ? R : r->L) + 1) / 2;
    if (R <= 0)
        return 0;
    int e = rs_room(r, refl);
    if (e)
        return e;
    for (int c = 0; c < r->nch; c++)
        for (int j = 0; j < refl; j++)
            r->buf[c][r->cnt + j] = r->buf[c][r->cnt - 1 - j];
    r->cnt += refl;
    if (!r->started) {
        if (r->nx + refl < r->L + 1)
            return 0;
        rs_start(r);
    }
    return rs_run(r, emit, u);
}

/* ---- converter --------------------------------------------------------------------------- */

typedef struct {
    aud_read_fn rd;
    void *ru;
    int in_ch, out_ch;
    int rematrix;          /* in_ch != out_ch */
    int resample_first;
    float coef;            /* 0.5 (2 -> 1) or (float)M_SQRT1_2 (1 -> 2) */
    aud_rs *rs;
    float *mix[AUD_MAX_CH];
    int16_t s16[CHUNK * AUD_MAX_CH];
    aud_pcm_fn pcm_cb;
    void *pu;
    uint64_t out_frames;
    const volatile int *cancel;
} conv;

/* audioconvert.c FLT -> S16: av_clip_int16(lrintf(x * (1 << 15))). The same result without
 * lrintf (a software routine in newlib): out of range clips first, inside it adding and subtracting
 * 1.5 * 2^23 rounds to nearest even in float, as lrintf does in the default rounding mode (this file
 * is built without -ffast-math, so the two operations stay). */
static inline int16_t f2s16(float x) {
    float v = x * (1 << 15);
    if (v >= 32767.0f)
        return 32767;
    if (v <= -32768.0f)
        return -32768;
    if (v != v)
        return 0;
    float r = (v + 12582912.0f) - 12582912.0f;
    return (int16_t)(int)r;
}

static int out_s16(conv *k, float *const *ch, int n) {
    int oc = k->out_ch;
    int16_t *o = k->s16;
    if (oc == 2) {
        const float *l = ch[0], *r = ch[1];
        for (int i = 0; i < n; i++) {
            o[2 * i] = f2s16(l[i]);
            o[2 * i + 1] = f2s16(r[i]);
        }
    } else
        for (int i = 0; i < n; i++)
            for (int c = 0; c < oc; c++)
                o[i * oc + c] = f2s16(ch[c][i]);
    k->out_frames += (uint64_t)n;
    if (k->cancel && *k->cancel)
        return AUD_E_CANCEL;
    return k->pcm_cb(k->pu, k->s16, (uint32_t)n) ? AUD_E_IO : 0;
}

/* rematrix.c: mix_2_1 (out = c*in1 + c*in2) and mix_1_1 (out = c*in) in float */
static void remix(conv *k, float *const *in, int n) {
    if (k->in_ch == 2) {
        float c = k->coef;
        for (int i = 0; i < n; i++)
            k->mix[0][i] = c * in[0][i] + c * in[1][i];
    } else {
        float c = k->coef;
        for (int i = 0; i < n; i++)
            k->mix[0][i] = k->mix[1][i] = c * in[0][i];
    }
}

static int after_rs(void *u, float *const *ch, int n) {
    conv *k = u;
    if (k->rematrix && k->resample_first) {
        remix(k, ch, n);
        return out_s16(k, k->mix, n);
    }
    return out_s16(k, ch, n);
}

static int feed(conv *k, float *const *in, int n) {
    float *const *x = in;
    if (k->rematrix && !(k->rs && k->resample_first)) {
        remix(k, in, n);
        x = k->mix;
    }
    if (!k->rs)
        return out_s16(k, x, n);
    return rs_push(k->rs, x, n, after_rs, k);
}

static int feed_all(conv *k, float **pcm, int n) {
    float *p[AUD_MAX_CH];
    for (int off = 0; off < n; off += CHUNK) {
        int m = n - off < CHUNK ? n - off : CHUNK;
        for (int c = 0; c < k->in_ch; c++)
            p[c] = pcm[c] + off;
        int e = feed(k, p, m);
        if (e)
            return e;
    }
    return 0;
}

static int conv_setup(conv *k, int in_ch, long in_rate, int out_rate) {
    if (in_ch < 1 || in_ch > AUD_MAX_CH || in_rate <= 0 || in_rate > 1000000)
        return AUD_E_FORMAT;
    k->in_ch = in_ch;
    k->rematrix = in_ch != k->out_ch;
    k->coef = in_ch == 2 ? 0.5f : (float)M_SQRT1_2;
    if (in_rate != out_rate) {
        /* swresample.c: resample_first = RSC*out_ch/in_ch - RSC < out_rate/(float)in_rate - 1.0 (RSC 1, int) */
        k->resample_first = k->out_ch / in_ch - 1 < out_rate / (float)in_rate - 1.0;
        k->rs = aud_rs_new((int)in_rate, out_rate, k->resample_first ? in_ch : k->out_ch);
        if (!k->rs)
            return AUD_E_NOMEM;
    }
    if (k->rematrix)
        for (int c = 0; c < k->out_ch; c++)
            if (!(k->mix[c] = malloc(sizeof(float) * CHUNK)))
                return AUD_E_NOMEM;
    return 0;
}

/* Decoding follows ffmpeg (libavformat/oggparsevorbis.c + libavcodec/vorbisdec.c + decode.c), not
 * libvorbisfile, so the sample count is today's:
 * - every audio packet's full output is used (packets go to libvorbis with granulepos -1, so
 *   libvorbis does no granule trimming of its own); the first packet yields nothing;
 * - at the end of stream, skip = G_first + (output of the packets completed after the first audio
 *   page) - G_last, where G_first / G_last are the granules of the first audio page and the EOS
 *   page; the last packet's output is cut by skip if 0 < skip <= its length (decode.c
 *   discard_padding), else kept whole;
 * - nothing is trimmed at the start.
 * libvorbisfile differs on 32 of the 379 game sounds (by -505..+256 samples). */
int aud_decode_pcm(aud_read_fn rd, void *ru, int out_ch, int out_rate, aud_pcm_fn pcm_cb, void *pu,
                   const volatile int *cancel, aud_info *info) {
    return aud_decode_pcm_ex(rd, ru, out_ch, out_rate, pcm_cb, pu, cancel, info, NULL);
}

/* halfrate: frames still allowed by want_frames (0 = no limit) */
static int half_take(uint64_t want, uint64_t fed, int n) {
    if (!want)
        return n;
    if (fed >= want)
        return 0;
    return want - fed < (uint64_t)n ? (int)(want - fed) : n;
}

/* halfrate: silence after a stream shorter than want_frames */
static int feed_silence(conv *k, uint64_t frames) {
    float *z = calloc(CHUNK, sizeof(float));
    if (!z)
        return AUD_E_NOMEM;
    float *p[AUD_MAX_CH] = { z, z };
    int e = 0;
    while (frames && !e) {
        int m = frames < CHUNK ? (int)frames : CHUNK;
        e = feed_all(k, p, m);
        frames -= (uint64_t)m;
    }
    free(z);
    return e;
}

int aud_decode_pcm_ex(aud_read_fn rd, void *ru, int out_ch, int out_rate, aud_pcm_fn pcm_cb, void *pu,
                      const volatile int *cancel, aud_info *info, const aud_opts *opt) {
    if (out_ch < 1 || out_ch > AUD_MAX_CH || out_rate <= 0)
        return AUD_E_FORMAT;
    unsigned flags = opt ? opt->flags : 0;
    uint64_t want = opt && (flags & AUD_F_HALFRATE) ? opt->want_frames : 0;
    uint64_t t_start = now_us(), us_dec = 0, fed = 0;
    int half = 0;
    conv *k = calloc(1, sizeof(*k));
    if (!k)
        return AUD_E_NOMEM;
    k->rd = rd;
    k->ru = ru;
    k->pcm_cb = pcm_cb;
    k->pu = pu;
    k->out_ch = out_ch;
    k->cancel = cancel;

    ogg_sync_state oy;
    ogg_stream_state os;
    ogg_page og;
    ogg_packet op;
    vorbis_info vi;
    vorbis_comment vc;
    vorbis_dsp_state vd;
    vorbis_block vb;
    ogg_sync_init(&oy);
    vorbis_info_init(&vi);
    vorbis_comment_init(&vc);
    int have_os = 0, nhdr = 0, have_dsp = 0, eos = 0, ret = AUD_OK;
    long serial = 0;
    uint64_t in_frames = 0;
    int64_t g_first = -1, after_first = 0, first_sum = 0;
    long page = 0, first_page = -1;
    int first_bs = 0;
    vf_stats vfs;
    memset(&vfs, 0, sizeof(vfs));
    vf_ctx *vf = flags & AUD_F_NOFAST ? NULL : vf_begin();

    while (!eos && ret == AUD_OK) {
        int pr = ogg_sync_pageout(&oy, &og);
        if (pr == 0) {
            char *b = ogg_sync_buffer(&oy, SRC_READ);
            int n = b ? rd(ru, b, SRC_READ) : -1;
            if (n < 0) {
                ret = AUD_E_INPUT;
                break;
            }
            if (n == 0)
                break; /* end of data without an EOS page: nothing is trimmed */
            ogg_sync_wrote(&oy, n);
            continue;
        }
        if (pr < 0)
            continue; /* skipped bytes before a page (the input is CRC-checked) */
        if (!have_os) {
            serial = ogg_page_serialno(&og);
            ogg_stream_init(&os, (int)serial);
            have_os = 1;
        } else if (ogg_page_serialno(&og) != serial) {
            if (ogg_page_bos(&og)) {
                ret = AUD_E_FORMAT; /* chained or multiplexed stream: not in the game, not supported */
                break;
            }
            continue;
        }
        if (ogg_stream_pagein(&os, &og) < 0)
            continue;
        page++;
        int page_eos = ogg_page_eos(&og);
        int64_t gp = ogg_page_granulepos(&og);
        int pk;
        while (ret == AUD_OK && (pk = ogg_stream_packetout(&os, &op)) != 0) {
            if (pk < 0)
                continue;
            if (nhdr < 3) {
                if (vorbis_synthesis_headerin(&vi, &vc, &op) < 0) {
                    ret = AUD_E_INPUT;
                    break;
                }
                if (++nhdr == 3) {
                    /* half-rate synthesis instead of the resampler (before vorbis_synthesis_init) */
                    if ((flags & AUD_F_HALFRATE) && vi.rate == 2L * out_rate && vorbis_synthesis_halfrate(&vi, 1) == 0)
                        half = 1;
                    if ((ret = conv_setup(k, vi.channels, half ? vi.rate / 2 : vi.rate, out_rate)) != 0)
                        break;
                    if (vorbis_synthesis_init(&vd, &vi) || vorbis_block_init(&vd, &vb)) {
                        ret = AUD_E_INPUT;
                        break;
                    }
                    have_dsp = 1;
                }
                continue;
            }
            int last = (int)op.e_o_s;
            if (first_page < 0) {
                first_page = page;
                first_bs = (int)vorbis_packet_blocksize(&vi, &op);
            }
            op.granulepos = -1;
            op.e_o_s = 0;
            uint64_t t0 = now_us();
            if (vorbis_synthesis(&vb, &op) == 0)
                vorbis_synthesis_blockin(&vd, &vb);
            float **pcm;
            int n = vorbis_synthesis_pcmout(&vd, &pcm);
            us_dec += now_us() - t0;
            if (n < 0)
                n = 0;
            if (half) {
                /* no ffmpeg end trim; the length is want_frames (0: as decoded) */
                in_frames += 2u * (uint64_t)n;
                if (last && page_eos)
                    eos = 1;
                int use = half_take(want, fed, n);
                if (use > 0) {
                    ret = feed_all(k, pcm, use);
                    fed += (uint64_t)use;
                }
                if (n > 0)
                    vorbis_synthesis_read(&vd, n);
                continue;
            }
            if (page == first_page)
                first_sum += n;
            else
                after_first += n;
            in_frames += (uint64_t)n;
            int use = n;
            if (last && page_eos) {
                int64_t skip;
                if (page != first_page)
                    skip = g_first + after_first - gp;
                else /* single audio page: ffmpeg's pts start at 0, first packet = (bs0 + bs)/4 */
                    skip = ((int64_t)vorbis_info_blocksize(&vi, 0) + first_bs) / 4 + first_sum - gp;
                if (skip > 0 && skip <= n)
                    use = n - (int)skip;
                eos = 1;
            }
            if (use > 0)
                ret = feed_all(k, pcm, use);
            if (n > 0)
                vorbis_synthesis_read(&vd, n);
        }
        if (first_page == page && g_first < 0)
            g_first = gp;
    }
    if (ret == AUD_OK && nhdr < 3)
        ret = AUD_E_INPUT;
    if (ret == AUD_OK && k->rs)
        ret = rs_flush(k->rs, after_rs, k);
    if (ret == AUD_OK && half && want > fed)
        ret = feed_silence(k, want - fed);
    vf_end(vf, &vfs);
    if (ret == AUD_OK && info) {
        info->in_ch = k->in_ch;
        info->in_rate = (int)vi.rate;
        info->out_ch = out_ch;
        info->out_rate = out_rate;
        info->in_frames = in_frames;
        info->out_frames = k->out_frames;
        info->resample_first = k->resample_first;
        info->halfrate = half;
        info->us_decode = us_dec;
        info->us_total = now_us() - t_start;
        info->vf_words = vfs.words;
        info->vf_slow = vfs.slow;
    }
    if (have_dsp) {
        vorbis_block_clear(&vb);
        vorbis_dsp_clear(&vd);
    }
    if (have_os)
        ogg_stream_clear(&os);
    vorbis_comment_clear(&vc);
    vorbis_info_clear(&vi);
    ogg_sync_clear(&oy);
    aud_rs_free(k->rs);
    for (int c = 0; c < AUD_MAX_CH; c++)
        free(k->mix[c]);
    free(k);
    return ret;
}

/* ---- WAV writer -------------------------------------------------------------------------- */

#define WBUF (64u << 10)

struct aud_wavw {
    aud_sink sink;
    int ch, rate;
    aud_ima ima;
    uint32_t fill;        /* frames in blk */
    uint64_t n;           /* frames in total */
    uint32_t wfill;
    int err;
    int16_t *blk;         /* spb * ch */
    uint8_t *wbuf;
};

aud_wavw *aud_wavw_new(int ch, int rate, const aud_sink *sink) {
    if (ch < 1 || ch > AUD_MAX_CH)
        return NULL;
    aud_wavw *w = calloc(1, sizeof(*w));
    if (!w)
        return NULL;
    w->sink = *sink;
    w->ch = ch;
    w->rate = rate;
    aud_ima_init(&w->ima, ch);
    w->blk = malloc(sizeof(int16_t) * w->ima.spb * (size_t)ch);
    w->wbuf = malloc(WBUF);
    if (!w->blk || !w->wbuf) {
        aud_wavw_free(w);
        return NULL;
    }
    uint8_t h[AUD_HDR_SIZE];
    aud_wav_header(h, ch, rate, 0);
    if (w->sink.write(w->sink.u, h, AUD_HDR_SIZE))
        w->err = 1;
    return w;
}

void aud_wavw_free(aud_wavw *w) {
    if (!w)
        return;
    free(w->blk);
    free(w->wbuf);
    free(w);
}

static void wavw_block(aud_wavw *w) {
    if (w->wfill + AUD_BLOCK_ALIGN > WBUF) {
        if (!w->err && w->sink.write(w->sink.u, w->wbuf, w->wfill))
            w->err = 1;
        w->wfill = 0;
    }
    aud_ima_block(&w->ima, w->blk, w->wbuf + w->wfill);
    w->wfill += AUD_BLOCK_ALIGN;
    w->fill = 0;
}

int aud_wavw_pcm(aud_wavw *w, const int16_t *pcm, uint32_t frames) {
    uint32_t spb = w->ima.spb;
    w->n += frames;
    while (frames) {
        uint32_t take = spb - w->fill;
        if (take > frames)
            take = frames;
        memcpy(w->blk + w->fill * w->ch, pcm, sizeof(int16_t) * take * (size_t)w->ch);
        w->fill += take;
        pcm += take * (uint32_t)w->ch;
        frames -= take;
        if (w->fill == spb)
            wavw_block(w);
    }
    return w->err ? AUD_E_IO : AUD_OK;
}

int aud_wavw_finish(aud_wavw *w) {
    if (w->fill) {
        memset(w->blk + w->fill * w->ch, 0, sizeof(int16_t) * (w->ima.spb - w->fill) * (size_t)w->ch);
        wavw_block(w);
    }
    if (w->wfill && !w->err && w->sink.write(w->sink.u, w->wbuf, w->wfill))
        w->err = 1;
    w->wfill = 0;
    if (w->n > 0xffffffffu)
        w->err = 1;
    uint8_t h[AUD_HDR_SIZE];
    aud_wav_header(h, w->ch, w->rate, (uint32_t)w->n);
    if (!w->err && w->sink.rewrite_header(w->sink.u, h))
        w->err = 1;
    return w->err ? AUD_E_IO : AUD_OK;
}

static int wavw_pcm_cb(void *u, const int16_t *pcm, uint32_t frames) {
    return aud_wavw_pcm(u, pcm, frames) != AUD_OK;
}

int aud_ogg_to_ima_wav(aud_read_fn rd, void *ru, int out_ch, int out_rate, const aud_sink *sink,
                       const volatile int *cancel, aud_info *info) {
    return aud_ogg_to_ima_wav_ex(rd, ru, out_ch, out_rate, sink, cancel, info, NULL);
}

int aud_ogg_to_ima_wav_ex(aud_read_fn rd, void *ru, int out_ch, int out_rate, const aud_sink *sink,
                          const volatile int *cancel, aud_info *info, const aud_opts *opt) {
    aud_wavw *w = aud_wavw_new(out_ch, out_rate, sink);
    if (!w)
        return AUD_E_NOMEM;
    int ret = aud_decode_pcm_ex(rd, ru, out_ch, out_rate, wavw_pcm_cb, w, cancel, info, opt);
    if (ret == AUD_OK)
        ret = aud_wavw_finish(w);
    else if (ret == AUD_E_IO && !w->err)
        ret = AUD_E_IO;
    aud_wavw_free(w);
    return ret;
}
