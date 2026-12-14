/* Host test of the installer step "vmus" (source/install/vmus.c + audconv.c + obbman.c).
 * Built and driven by inst_vmus_test.sh. audconv.c is included directly so the test can feed
 * ffmpeg's decoded float PCM into the same rematrix/resample/s16 chain (mode "floatcmp").
 *
 *   run META_DIR MAIN PATCH DATA_DIR [threads] [force|title|check|cancelN]
 *       inst_vmus_ex; prints "rc=N ..." and the result (environment VMUS_TEST_MODE=full: full-rate chain)
 *   cmpenc REF.wav CH < s16le     encode ffmpeg's s16 PCM with our encoder, cmp with REF.wav
 *   pcmcmp META_DIR MAIN PATCH NAME < s16le
 *       our decoder chain (OBB -> s16 22050 stereo) against ffmpeg's s16 PCM of the same track
 *   floatcmp IN_CH IN_RATE F32LE_FILE < s16le
 *       ffmpeg's decoded float PCM through our rematrix/resample/s16, against ffmpeg's s16
 *   audit OUR.wav REF.wav < s16le
 *       both ADPCM files decoded, each against ffmpeg's s16 PCM (the encoder input): SNR
 *   frames META_DIR MAIN PATCH     probe: expected frames of every track (no decode) */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "../../source/install/audconv.c"
#include "inst.h"
#include "obbman.h"
#include "vmus.h"

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static uint8_t *slurp(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long l = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)l + 1);
    if (b && fread(b, 1, (size_t)l, f) != (size_t)l) {
        free(b);
        b = NULL;
    }
    fclose(f);
    *n = (size_t)l;
    return b;
}

/* all of stdin */
static int16_t *read_stdin_s16(size_t *nsamples) {
    size_t cap = 1 << 20, n = 0;
    uint8_t *b = malloc(cap);
    for (;;) {
        if (n == cap)
            b = realloc(b, cap *= 2);
        size_t r = fread(b + n, 1, cap - n, stdin);
        if (!r)
            break;
        n += r;
    }
    *nsamples = n / 2;
    return (int16_t *)b;
}

/* ---- run ------------------------------------------------------------------------------------- */

static long cancel_after = -1;
static uint64_t last_done, ncb;
static int prog(const inst_ctx *ctx, const char *step, uint64_t done, uint64_t total) {
    (void)ctx;
    if (done < last_done || strcmp(step, VMUS_STEP))
        fprintf(stderr, "progress went backwards or wrong step: %s %llu < %llu\n", step,
                (unsigned long long)done, (unsigned long long)last_done);
    last_done = done;
    ncb++;
    (void)total;
    return cancel_after >= 0 && done >= (uint64_t)cancel_after;
}

static int do_run(int argc, char **argv) {
    char err[256] = "";
    inst_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.meta_dir = argv[2];
    ctx.main_obb = argv[3];
    ctx.patch_obb = argv[4];
    ctx.data_dir = argv[5];
    ctx.err = err;
    ctx.err_len = sizeof(err);
    int threads = argc > 6 ? atoi(argv[6]) : 3;
    unsigned flags = 0;
    /* VMUS_TEST_MODE=full runs the full-rate chain (resampler); unset: the shipped half-rate chain */
    const char *mode = getenv("VMUS_TEST_MODE");
    if (mode && !strcmp(mode, "full"))
        flags |= VMUS_FULLRATE;
    if (argc > 7) {
        if (!strcmp(argv[7], "force"))
            ctx.force = 1;
        else if (!strcmp(argv[7], "title"))
            flags |= VMUS_TITLE_ONLY;
        else if (!strcmp(argv[7], "check"))
            flags |= VMUS_CHECKONLY;
        else if (!strncmp(argv[7], "cancel", 6))
            cancel_after = atol(argv[7] + 6);
    }
    vmus_result r;
    double t0 = now_s();
    int rc = inst_vmus_ex(&ctx, prog, NULL, threads, flags, &r);
    double t = now_s() - t0;
    printf("rc=%d (%s) tracks=%u present=%u converted=%u todo=%u bytes_total=%llu written=%llu in_frames=%llu "
           "out_frames=%llu ms=%u wall=%.2fs speed=%.1fx threads=%d callbacks=%llu failed='%s' err='%s'\n",
           rc, inst_strerror(rc), r.tracks, r.present, r.converted, r.todo, (unsigned long long)r.bytes_total,
           (unsigned long long)r.bytes_written, (unsigned long long)r.in_frames, (unsigned long long)r.out_frames,
           r.ms, t, t > 0 ? r.out_frames / 22050.0 / t : 0.0, threads, (unsigned long long)ncb, r.failed, err);
    return 0;
}

/* ---- cmpenc ---------------------------------------------------------------------------------- */

typedef struct {
    uint8_t *b;
    size_t n, cap;
} membuf;
static int mem_write(void *u, const void *buf, uint32_t n) {
    membuf *m = u;
    if (m->n + n > m->cap) {
        m->cap = (m->n + n) * 2;
        m->b = realloc(m->b, m->cap);
    }
    memcpy(m->b + m->n, buf, n);
    m->n += n;
    return 0;
}
static int mem_header(void *u, const uint8_t *h) {
    memcpy(((membuf *)u)->b, h, AUD_HDR_SIZE);
    return 0;
}

static int do_cmpenc(char **argv) {
    size_t rn;
    uint8_t *ref = slurp(argv[2], &rn);
    int ch = atoi(argv[3]);
    size_t ns;
    int16_t *pcm = read_stdin_s16(&ns);
    if (!ref) {
        printf("cmpenc: no %s\n", argv[2]);
        return 1;
    }
    membuf m = { 0 };
    aud_sink s = { mem_write, mem_header, &m };
    aud_wavw *w = aud_wavw_new(ch, 22050, &s);
    aud_wavw_pcm(w, pcm, (uint32_t)(ns / (size_t)ch));
    aud_wavw_finish(w);
    aud_wavw_free(w);
    size_t diff = 0, first = (size_t)-1;
    size_t mn = m.n < rn ? m.n : rn;
    for (size_t i = 0; i < mn; i++)
        if (m.b[i] != ref[i]) {
            diff++;
            if (first == (size_t)-1)
                first = i;
        }
    int exact = m.n == rn && !diff;
    printf("%s ours=%zu ref=%zu frames=%zu differing_bytes=%zu first_diff=%zd\n", exact ? "EXACT" : "DIFF", m.n, rn,
           ns / (size_t)ch, diff, first == (size_t)-1 ? (ssize_t)-1 : (ssize_t)first);
    return !exact;
}

/* ---- PCM comparison ------------------------------------------------------------------------ */

typedef struct {
    const int16_t *ref;
    size_t nref, pos;   /* samples */
    uint64_t diff, n;
    int maxd;
    double sig, err;
    uint64_t hist[4];   /* |d| = 1, 2, 3, >3 */
} pcmstat;

static void pcm_acc(pcmstat *p, const int16_t *x, size_t n) {
    for (size_t i = 0; i < n; i++, p->pos++) {
        int r = p->pos < p->nref ? p->ref[p->pos] : 0;
        int d = x[i] - r;
        int ad = d < 0 ? -d : d;
        p->n++;
        p->sig += (double)r * r;
        p->err += (double)d * d;
        if (ad) {
            p->diff++;
            p->hist[ad > 3 ? 3 : ad - 1]++;
            if (ad > p->maxd)
                p->maxd = ad;
        }
    }
}
static void pcm_print(const char *tag, pcmstat *p) {
    double snr = p->err > 0 ? 10 * log10(p->sig / p->err) : INFINITY;
    printf("%s frames ours=%llu ffmpeg=%zu | samples differing %.4f%% (|d|=1:%llu 2:%llu 3:%llu >3:%llu) max|d|=%d "
           "SNR=%.1f dB\n",
           tag, (unsigned long long)(p->n / 2), p->nref / 2, p->n ? 100.0 * p->diff / p->n : 0,
           (unsigned long long)p->hist[0], (unsigned long long)p->hist[1], (unsigned long long)p->hist[2],
           (unsigned long long)p->hist[3], p->maxd, snr);
}
static int pcm_cb(void *u, const int16_t *pcm, uint32_t frames) {
    pcm_acc(u, pcm, (size_t)frames * 2);
    return 0;
}
static int src_rd(void *u, void *buf, uint32_t n) { return obbstream_read(u, buf, n); }

static int do_pcmcmp(char **argv) {
    char mp[512], err[256] = "";
    snprintf(mp, sizeof(mp), "%s%s", argv[2], OBBMAN_FILE);
    obbman m;
    obbsrc src;
    if (obbman_load(&m, mp, err, sizeof(err)) || obbsrc_open(&src, &m, argv[3], argv[4])) {
        printf("pcmcmp: inputs: %s\n", err);
        return 1;
    }
    char path[512];
    snprintf(path, sizeof(path), "main/music/%s", argv[5]);
    const obbman_file *f = obbman_find(&m, path);
    if (!f) {
        printf("pcmcmp: no %s\n", path);
        return 1;
    }
    pcmstat p;
    memset(&p, 0, sizeof(p));
    p.ref = read_stdin_s16(&p.nref);
    obbstream st;
    obbstream_init(&st, &src, f);
    aud_info info;
    double t0 = now_s();
    int rc = aud_decode_pcm(src_rd, &st, 2, 22050, pcm_cb, &p, NULL, &info);
    double t = now_s() - t0;
    int v = obbstream_verify(&st);
    char tag[300];
    snprintf(tag, sizeof(tag), "%s rc=%d crc=%s in=%dch/%dHz in_frames=%llu %.2fs (%.0fx)", argv[5], rc,
             v == INST_OK ? "ok" : "BAD", info.in_ch, info.in_rate, (unsigned long long)info.in_frames, t,
             info.out_frames / 22050.0 / t);
    pcm_print(tag, &p);
    obbsrc_close(&src);
    obbman_free(&m);
    return rc != AUD_OK || p.n != p.nref;
}

/* ffmpeg's float decode -> the same post-decoder chain as aud_decode_pcm */
static int do_floatcmp(char **argv) {
    int in_ch = atoi(argv[2]), in_rate = atoi(argv[3]);
    size_t fn;
    float *fl = (float *)slurp(argv[4], &fn);
    if (!fl)
        return 1;
    size_t nfr = fn / sizeof(float) / (size_t)in_ch;
    pcmstat p;
    memset(&p, 0, sizeof(p));
    p.ref = read_stdin_s16(&p.nref);
    conv *k = calloc(1, sizeof(*k));
    k->pcm_cb = pcm_cb;
    k->pu = &p;
    k->out_ch = 2;
    k->in_ch = in_ch;
    k->rematrix = in_ch != 2;
    k->coef = in_ch == 2 ? 0.5f : (float)M_SQRT1_2;
    if (in_rate != 22050) {
        k->resample_first = 2 / in_ch - 1 < 22050 / (float)in_rate - 1.0;
        k->rs = aud_rs_new(in_rate, 22050, k->resample_first ? in_ch : 2);
    }
    for (int c = 0; c < 2; c++)
        k->mix[c] = malloc(sizeof(float) * CHUNK);
    float *pl[2] = { malloc(sizeof(float) * CHUNK), malloc(sizeof(float) * CHUNK) };
    for (size_t i = 0; i < nfr; i += CHUNK) {
        int n = (int)(nfr - i < CHUNK ? nfr - i : CHUNK);
        for (int j = 0; j < n; j++)
            for (int c = 0; c < in_ch; c++)
                pl[c][j] = fl[(i + (size_t)j) * (size_t)in_ch + (size_t)c];
        feed(k, pl, n);
    }
    if (k->rs)
        rs_flush(k->rs, after_rs, k);
    char tag[200];
    snprintf(tag, sizeof(tag), "floatcmp %dch/%dHz in_frames=%zu", in_ch, in_rate, nfr);
    pcm_print(tag, &p);
    return p.n != p.nref;
}

/* ---- audit ----------------------------------------------------------------------------------- */

static int16_t *decode_wav(const uint8_t *b, size_t n, uint32_t *frames) {
    uint32_t nf = get32(b + 48);
    size_t nb = (n - AUD_HDR_SIZE) / AUD_BLOCK_ALIGN;
    int16_t *pcm = malloc(sizeof(int16_t) * 2 * 1017 * (nb + 1));
    for (size_t i = 0; i < nb; i++)
        aud_ima_decode_block(2, b + AUD_HDR_SIZE + i * AUD_BLOCK_ALIGN, pcm + i * 2 * 1017);
    *frames = nf;
    return pcm;
}

static int do_audit(char **argv) {
    size_t on, rn, ns;
    uint8_t *ob = slurp(argv[2], &on), *rb = slurp(argv[3], &rn);
    int16_t *ff = read_stdin_s16(&ns);
    if (!ob || !rb) {
        printf("audit: missing file\n");
        return 1;
    }
    uint32_t of, rf;
    int hdr_eq = on >= AUD_HDR_SIZE && rn >= AUD_HDR_SIZE && !memcmp(ob, rb, AUD_HDR_SIZE);
    size_t bytes_eq = 0, mn = on < rn ? on : rn;
    for (size_t i = AUD_HDR_SIZE; i < mn; i++)
        bytes_eq += ob[i] == rb[i];
    int16_t *od = decode_wav(ob, on, &of), *rd = decode_wav(rb, rn, &rf);
    double sig = 0, e_ref = 0, e_our = 0, e_or = 0;
    int maxd = 0;
    size_t n = (size_t)(of < rf ? of : rf) * 2;
    if (ns < n)
        n = ns;
    for (size_t i = 0; i < n; i++) {
        double x = ff[i], a = od[i], r = rd[i];
        sig += x * x;
        e_ref += (r - x) * (r - x);
        e_our += (a - x) * (a - x);
        e_or += (a - r) * (a - r);
        int d = abs(od[i] - rd[i]);
        if (d > maxd)
            maxd = d;
    }
    double s_ref = 10 * log10(sig / e_ref), s_our = 10 * log10(sig / e_our), s_or = 10 * log10(sig / e_or);
    printf("header=%s size ours=%zu ref=%zu frames ours=%u ref=%u ffpcm=%zu | data bytes equal %.2f%% | vs ffmpeg PCM: "
           "SNR ref %.2f dB, ours %.2f dB (delta %+.2f) | ours vs ref decoded: SNR %.1f dB, max|d| %d\n",
           hdr_eq ? "EQUAL" : "DIFF", on, rn, of, rf, ns / 2, mn > AUD_HDR_SIZE ? 100.0 * bytes_eq / (mn - AUD_HDR_SIZE) : 0,
           s_ref, s_our, s_our - s_ref, s_or, maxd);
    return !(hdr_eq && on == rn);
}

/* ---- frames ---------------------------------------------------------------------------------- */

static int do_frames(char **argv) {
    char mp[512], err[256] = "";
    snprintf(mp, sizeof(mp), "%s%s", argv[2], OBBMAN_FILE);
    obbman m;
    obbsrc src;
    if (obbman_load(&m, mp, err, sizeof(err)) || obbsrc_open(&src, &m, argv[3], argv[4])) {
        printf("frames: inputs: %s\n", err);
        return 1;
    }
    for (uint32_t i = 0; i < m.obb[0].nf; i++) {
        const obbman_file *f = &m.obb[0].f[i];
        if (strncmp(f->name, "main/music/", 11))
            continue;
        uint8_t tail[8192];
        uint32_t n = f->size < sizeof(tail) ? f->size : sizeof(tail);
        obbsrc_read(&src, f, f->size - n, tail, n);
        uint64_t g = 0;
        for (int64_t j = (int64_t)n - 27; j >= 0; j--)
            if (!memcmp(tail + j, "OggS", 4)) {
                for (int k = 7; k >= 0; k--)
                    g = g << 8 | tail[j + 6 + k];
                break;
            }
        uint8_t h[64];
        obbsrc_read(&src, f, 0, h, 64);
        int rate = (int)get32(h + 27 + h[26] + 12);
        printf("%s %d %llu %llu\n", f->name + 11, rate, (unsigned long long)g,
               (unsigned long long)vmus_out_frames(g, rate, 22050));
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 6 && !strcmp(argv[1], "run"))
        return do_run(argc, argv);
    if (argc >= 4 && !strcmp(argv[1], "cmpenc"))
        return do_cmpenc(argv);
    if (argc >= 6 && !strcmp(argv[1], "pcmcmp"))
        return do_pcmcmp(argv);
    if (argc >= 5 && !strcmp(argv[1], "floatcmp"))
        return do_floatcmp(argv);
    if (argc >= 4 && !strcmp(argv[1], "audit"))
        return do_audit(argv);
    if (argc >= 5 && !strcmp(argv[1], "frames"))
        return do_frames(argv);
    fprintf(stderr, "usage: see the comment at the top of inst_vmus_test.c\n");
    return 2;
}
