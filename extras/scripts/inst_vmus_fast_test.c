/* Host test of the fast music install (source/install/audconv.c AUD_F_HALFRATE, vorbfast.c,
 * vmus.c). Built and driven by inst_vmus_fast_test.sh against a static libvorbis 1.3.7 built from
 * source with -Wl,--wrap=vorbis_book_decodevv_add (as on the Vita).
 *
 *   pcm META MAIN PATCH NAME CH RATE MODE OUT.s16
 *       decode main/<NAME> (a path in the OBB, e.g. music/x.ogg or Sounds/y.ogg) through
 *       aud_decode_pcm_ex; MODE: c35 (resampler, libvorbis' own residue decoder), fast (resampler,
 *       vorbfast), half (half rate + vorbfast, length = vmus_out_frames). Prints frames and stats.
 *   qual META MAIN PATCH NAME
 *       one music track: c35 chain vs half chain, PCM and after IMA ADPCM (see do_qual)
 *   bench META MAIN PATCH MODE NAME...
 *       decode + encode to a null sink, one thread (perf stat counts this)
 *   run META MAIN PATCH DATA_DIR THREADS [force|check|title|full|nofast|cancelN]...
 *       inst_vmus_ex; prints "rc=N ..." with the fast install statistics
 *   hdr A.wav B.wav     the 94-byte headers and sizes equal */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "audconv.h"
#include "inst.h"
#include "obbman.h"
#include "vmus.h"
#include "vorbfast.h"

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

/* ---- OBB track source ------------------------------------------------------------------------ */

typedef struct {
    obbman m;
    obbsrc src;
} obbin;

static int obb_open(obbin *o, const char *meta, const char *mainp, const char *patchp) {
    char mp[512], err[256];
    snprintf(mp, sizeof(mp), "%s%s", meta, OBBMAN_FILE);
    if (obbman_load(&o->m, mp, err, sizeof(err)) || obbsrc_open(&o->src, &o->m, mainp, patchp)) {
        fprintf(stderr, "cannot open the manifest/OBBs: %s\n", err);
        return -1;
    }
    return 0;
}

static int rd_cb(void *u, void *buf, uint32_t n) { return obbstream_read(u, buf, n); }

typedef struct {
    int16_t *p;
    size_t n, cap; /* frames */
    int ch;
} pcmbuf;

static int pcm_cb(void *u, const int16_t *pcm, uint32_t frames) {
    pcmbuf *b = u;
    if (b->n + frames > b->cap) {
        b->cap = (b->n + frames) * 2;
        b->p = realloc(b->p, b->cap * (size_t)b->ch * sizeof(int16_t));
        if (!b->p)
            return 1;
    }
    memcpy(b->p + b->n * (size_t)b->ch, pcm, frames * (size_t)b->ch * sizeof(int16_t));
    b->n += frames;
    return 0;
}

/* expected output frames of a track (the full-rate swr length) from a first decode pass is not needed:
 * vmus_out_frames on the last granule, as vmus.c's ogg_probe does; here from a c35 decode's
 * in_frames (the same number, checked by inst_vmus_test.sh) */
static int mode_opts(const char *mode, aud_opts *o, uint64_t want) {
    memset(o, 0, sizeof(*o));
    if (!strcmp(mode, "c35"))
        o->flags = AUD_F_NOFAST;
    else if (!strcmp(mode, "fast"))
        o->flags = 0;
    else if (!strcmp(mode, "half")) {
        o->flags = AUD_F_HALFRATE;
        o->want_frames = want;
    } else
        return -1;
    return 0;
}

static int decode(obbin *o, const char *name, int ch, int rate, const char *mode, uint64_t want, pcmbuf *b,
                  aud_info *info) {
    char path[512];
    snprintf(path, sizeof(path), "main/%s", name);
    const obbman_file *f = obbman_find(&o->m, path);
    if (!f) {
        fprintf(stderr, "%s not in the manifest\n", path);
        return -100;
    }
    aud_opts opt;
    if (mode_opts(mode, &opt, want))
        return -101;
    obbstream st;
    obbstream_init(&st, &o->src, f);
    memset(b, 0, sizeof(*b));
    b->ch = ch;
    memset(info, 0, sizeof(*info));
    int rc = aud_decode_pcm_ex(rd_cb, &st, ch, rate, pcm_cb, b, NULL, info, &opt);
    if (rc == AUD_OK && obbstream_verify(&st) != INST_OK)
        rc = -102;
    return rc;
}

static int do_pcm(char **argv) {
    obbin o;
    if (obb_open(&o, argv[2], argv[3], argv[4]))
        return 2;
    int ch = atoi(argv[6]), rate = atoi(argv[7]);
    const char *mode = argv[8];
    pcmbuf b;
    aud_info info;
    uint64_t want = 0;
    if (!strcmp(mode, "half")) { /* the swr length, as vmus.c computes it */
        pcmbuf t;
        aud_info ti;
        if (decode(&o, argv[5], ch, rate, "fast", 0, &t, &ti))
            return 3;
        want = t.n;
        free(t.p);
    }
    int rc = decode(&o, argv[5], ch, rate, mode, want, &b, &info);
    if (rc) {
        printf("%s rc=%d\n", argv[5], rc);
        return 3;
    }
    FILE *f = fopen(argv[9], "wb");
    if (!f || fwrite(b.p, (size_t)b.ch * 2, b.n, f) != b.n)
        return 4;
    fclose(f);
    printf("%s %s frames=%zu in=%dch/%dHz in_frames=%llu half=%d vf_words=%llu vf_slow=%llu\n", argv[5], mode, b.n,
           info.in_ch, info.in_rate, (unsigned long long)info.in_frames, info.halfrate,
           (unsigned long long)info.vf_words, (unsigned long long)info.vf_slow);
    return 0;
}

/* ---- quality --------------------------------------------------------------------------------- */

/* windowed-sinc (Blackman) low-pass at fc (fraction of the rate) with a delay of d samples */
#define QL 255
static void make_lp(double *h, double fc, double d) {
    double sum = 0;
    for (int i = 0; i < QL; i++) {
        double x = i - (QL - 1) / 2.0 - d;
        double s = fabs(x) < 1e-12 ? 2 * fc : sin(2 * M_PI * fc * x) / (M_PI * x);
        double w = 0.42 - 0.5 * cos(2 * M_PI * i / (QL - 1)) + 0.08 * cos(4 * M_PI * i / (QL - 1));
        h[i] = s * w;
        sum += h[i];
    }
    for (int i = 0; i < QL; i++)
        h[i] /= sum;
}

/* SNR of y against x (both stereo s16, n frames) after the same low-pass, y also delayed by d */
static double snr_lp(const int16_t *x, const int16_t *y, size_t n, double fc, double d) {
    double hx[QL], hy[QL], se = 0, sp = 0;
    make_lp(hx, fc, 0);
    make_lp(hy, fc, d);
    for (size_t i = QL; i + QL < n; i += 7) /* a sample of the frames: enough for an SNR */
        for (int c = 0; c < 2; c++) {
            double a = 0, b = 0;
            for (int k = 0; k < QL; k++) {
                size_t j = i + k - (QL - 1) / 2;
                a += hx[k] * x[2 * j + c];
                b += hy[k] * y[2 * j + c];
            }
            se += (a - b) * (a - b);
            sp += a * a;
        }
    return se > 0 ? 10 * log10(sp / se) : 999;
}

/* Review addition (independent review): the same aligned, low-passed comparison per window of
 * SEGW frames, so a local artifact (a click at the start or end, a bad transient, a loop seam)
 * cannot hide in the whole-track figure. *mn: the worst window whose reference is above -60 dBFS
 * (quieter windows say nothing), *first / *last: the first and last window (999: silent). */
#define SEGW 8192
static void snr_seg(const int16_t *x, const int16_t *y, size_t n, double fc, double d, double *mn, double *first,
                    double *last, size_t *mn_at) {
    double hx[QL], hy[QL];
    make_lp(hx, fc, 0);
    make_lp(hy, fc, d);
    *mn = *first = *last = 999;
    *mn_at = 0;
    size_t lo = QL, hi = n > QL ? n - QL : 0;
    for (size_t w0 = lo; w0 < hi; w0 += SEGW) {
        size_t w1 = w0 + SEGW < hi ? w0 + SEGW : hi;
        double se = 0, sp = 0, cnt = 0;
        for (size_t i = w0; i < w1; i += 3)
            for (int c = 0; c < 2; c++) {
                double a = 0, b = 0;
                for (int k = 0; k < QL; k++) {
                    size_t j = i + k - (QL - 1) / 2;
                    a += hx[k] * x[2 * j + c];
                    b += hy[k] * y[2 * j + c];
                }
                se += (a - b) * (a - b);
                sp += a * a;
                cnt += 1;
            }
        double s = se > 0 ? 10 * log10(sp / se) : 999;
        double lvl = cnt > 0 && sp > 0 ? 10 * log10(sp / cnt / (32768.0 * 32768.0)) : -999;
        if (w0 == lo)
            *first = lvl > -60 ? s : 999;
        if (w1 == hi)
            *last = lvl > -60 ? s : 999;
        if (lvl > -60 && s < *mn) {
            *mn = s;
            *mn_at = w0;
        }
    }
}

static double snr_plain(const int16_t *x, const int16_t *y, size_t n) {
    double se = 0, sp = 0;
    for (size_t i = 0; i < 2 * n; i++) {
        double d = (double)x[i] - y[i];
        se += d * d;
        sp += (double)x[i] * x[i];
    }
    return se > 0 ? 10 * log10(sp / se) : 999;
}

/* IMA ADPCM round trip of stereo PCM with the installer's encoder and the ffmpeg-model decoder */
static int16_t *ima_roundtrip(const int16_t *pcm, size_t n) {
    aud_ima e;
    aud_ima_init(&e, 2);
    uint32_t spb = e.spb;
    int16_t *out = malloc((n + spb) * 2 * sizeof(int16_t));
    int16_t *blk = malloc(spb * 2 * sizeof(int16_t));
    uint8_t enc[AUD_BLOCK_ALIGN];
    for (size_t off = 0; off < n; off += spb) {
        size_t m = n - off < spb ? n - off : spb;
        memset(blk, 0, spb * 2 * sizeof(int16_t));
        memcpy(blk, pcm + off * 2, m * 2 * sizeof(int16_t));
        aud_ima_block(&e, blk, enc);
        aud_ima_decode_block(2, enc, out + off * 2);
    }
    free(blk);
    return out;
}

/* c35 = the full-rate chain (resampler); half = the half-rate chain. Reports: lengths; half vs c35 PCM, plain and after
 * aligning half by -1/4 sample, low-passed at 6.6 / 9.9 / 10.7 kHz; then each through IMA ADPCM
 * against c35 PCM (the old file's input): the ADPCM noise of the old file and of the new one.
 * "fast" (vorbfast) must equal "c35" (libvorbis' own residue decoder) bit for bit. */
static int do_qual(char **argv) {
    obbin o;
    if (obb_open(&o, argv[2], argv[3], argv[4]))
        return 2;
    const char *name = argv[5];
    pcmbuf a, f, h;
    aud_info ia, iff, ih;
    if (decode(&o, name, 2, 22050, "c35", 0, &a, &ia) || decode(&o, name, 2, 22050, "fast", 0, &f, &iff) ||
        decode(&o, name, 2, 22050, "half", a.n, &h, &ih)) {
        printf("%s decode error\n", name);
        return 3;
    }
    int exact = f.n == a.n && !memcmp(f.p, a.p, a.n * 4);
    size_t n = a.n < h.n ? a.n : h.n;
    double plain = snr_plain(a.p, h.p, n);
    double l66 = snr_lp(a.p, h.p, n, 0.30, -0.25), l99 = snr_lp(a.p, h.p, n, 0.45, -0.25),
           l107 = snr_lp(a.p, h.p, n, 0.485, -0.25);
    int16_t *ra = ima_roundtrip(a.p, a.n), *rh = ima_roundtrip(h.p, h.n);
    double old_ima = snr_plain(a.p, ra, n), new_ima = snr_plain(h.p, rh, n);
    double new_vs_old_input = snr_lp(a.p, rh, n, 0.485, -0.25);
    size_t clip = 0;
    for (size_t i = 0; i < 2 * h.n; i++)
        clip += h.p[i] == 32767 || h.p[i] == -32768;
    size_t clipa = 0;
    for (size_t i = 0; i < 2 * a.n; i++)
        clipa += a.p[i] == 32767 || a.p[i] == -32768;
    double smin, sfirst, slast;
    size_t sat;
    snr_seg(a.p, h.p, n, 0.45, -0.25, &smin, &sfirst, &slast, &sat);
    /* the old file's own ADPCM noise in that window (same low-pass, no delay): the yardstick */
    double sima = 999;
    if (smin < 999) {
        size_t e = sat + SEGW < n - QL ? sat + SEGW : n - QL;
        double hx[QL], se = 0, sp = 0;
        make_lp(hx, 0.45, 0);
        for (size_t i = sat; i < e; i += 3)
            for (int c = 0; c < 2; c++) {
                double u = 0, v = 0;
                for (int k = 0; k < QL; k++) {
                    size_t j = i + k - (QL - 1) / 2;
                    u += hx[k] * a.p[2 * j + c];
                    v += hx[k] * ra[2 * j + c];
                }
                se += (u - v) * (u - v);
                sp += u * u;
            }
        sima = se > 0 ? 10 * log10(sp / se) : 999;
    }
    printf("%s in=%dch/%dHz frames c35=%zu half=%zu fast==c35:%s | half vs c35: plain %.1f dB, aligned "
           "LP6.6k %.1f LP9.9k %.1f LP10.7k %.1f dB | IMA noise: old %.2f dB, new %.2f dB (delta %+.2f); "
           "new file vs old input (aligned, LP10.7k) %.2f dB | clipped samples c35 %zu half %zu | "
           "seg9.9k min %.1f dB at %zu (old IMA noise there %.1f dB) first %.1f last %.1f\n",
           name, ia.in_ch, ia.in_rate, a.n, h.n, exact ? "yes" : "NO", plain, l66, l99, l107, old_ima, new_ima,
           new_ima - old_ima, new_vs_old_input, clipa, clip, smin, sat, sima, sfirst, slast);
    return exact && a.n == h.n ? 0 : 1;
}

/* ---- bench ----------------------------------------------------------------------------------- */

static int null_write(void *u, const void *b, uint32_t n) { (void)u; (void)b; (void)n; return 0; }
static int null_hdr(void *u, const uint8_t *h) { (void)u; (void)h; return 0; }

static int do_bench(int argc, char **argv) {
    obbin o;
    if (obb_open(&o, argv[2], argv[3], argv[4]))
        return 2;
    const char *mode = argv[5];
    double t0 = now_s(), audio = 0;
    for (int i = 6; i < argc; i++) {
        char path[512];
        snprintf(path, sizeof(path), "main/%s", argv[i]);
        const obbman_file *f = obbman_find(&o.m, path);
        if (!f)
            return 3;
        /* want: the c35 length, cheaply from vmus' model is not exported; decode length check is
         * done elsewhere, here a generous upper bound is fine (cut at the decoded end) */
        aud_opts opt;
        mode_opts(mode, &opt, 0);
        obbstream st;
        obbstream_init(&st, &o.src, f);
        aud_sink sink = { null_write, null_hdr, NULL };
        aud_info info;
        int rc = aud_ogg_to_ima_wav_ex(rd_cb, &st, 2, 22050, &sink, NULL, &info, &opt);
        if (rc)
            return 4;
        audio += info.out_frames / 22050.0;
    }
    double t = now_s() - t0;
    printf("bench %s: %.1f s of audio in %.3f s (%.1fx)\n", mode, audio, t, audio / t);
    return 0;
}

/* ---- run ------------------------------------------------------------------------------------- */

static long cancel_after = -1;
static uint64_t last_done, ncb;
static int prog(const inst_ctx *ctx, const char *step, uint64_t done, uint64_t total) {
    (void)ctx;
    (void)total;
    if (done < last_done || strcmp(step, VMUS_STEP))
        fprintf(stderr, "progress went backwards or wrong step\n");
    last_done = done;
    ncb++;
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
    int threads = atoi(argv[6]);
    unsigned flags = 0;
    for (int i = 7; i < argc; i++) {
        if (!strcmp(argv[i], "force"))
            ctx.force = 1;
        else if (!strcmp(argv[i], "title"))
            flags |= VMUS_TITLE_ONLY;
        else if (!strcmp(argv[i], "check"))
            flags |= VMUS_CHECKONLY;
        else if (!strcmp(argv[i], "full"))
            flags |= VMUS_FULLRATE;
        else if (!strcmp(argv[i], "nofast"))
            flags |= VMUS_NOFAST;
        else if (!strncmp(argv[i], "cancel", 6))
            cancel_after = atol(argv[i] + 6);
    }
    vmus_result r;
    double t0 = now_s();
    int rc = inst_vmus_ex(&ctx, prog, NULL, threads, flags, &r);
    double t = now_s() - t0;
    printf("rc=%d (%s) tracks=%u present=%u converted=%u todo=%u halfrate=%u written=%llu wall=%.2fs "
           "threads=%d convert=%.1fs decode=%.1fs read=%.1fs write=%.1fs vf_words=%llu vf_slow=%llu failed='%s' "
           "err='%s'\n",
           rc, inst_strerror(rc), r.tracks, r.present, r.converted, r.todo, r.halfrate,
           (unsigned long long)r.bytes_written, t, r.threads, r.us_convert / 1e6, r.us_decode / 1e6, r.us_read / 1e6,
           r.us_write / 1e6, (unsigned long long)r.vf_words, (unsigned long long)r.vf_slow, r.failed, err);
    return 0;
}

/* ---- hdr ------------------------------------------------------------------------------------- */

static int do_hdr(char **argv) {
    FILE *a = fopen(argv[2], "rb"), *b = fopen(argv[3], "rb");
    if (!a || !b)
        return 2;
    uint8_t ha[AUD_HDR_SIZE], hb[AUD_HDR_SIZE];
    int ok = fread(ha, 1, AUD_HDR_SIZE, a) == AUD_HDR_SIZE && fread(hb, 1, AUD_HDR_SIZE, b) == AUD_HDR_SIZE &&
             !memcmp(ha, hb, AUD_HDR_SIZE);
    fseek(a, 0, SEEK_END);
    fseek(b, 0, SEEK_END);
    ok = ok && ftell(a) == ftell(b);
    fclose(a);
    fclose(b);
    return ok ? 0 : 1;
}

int main(int argc, char **argv) {
    if (argc >= 10 && !strcmp(argv[1], "pcm"))
        return do_pcm(argv);
    if (argc >= 6 && !strcmp(argv[1], "qual"))
        return do_qual(argv);
    if (argc >= 7 && !strcmp(argv[1], "bench"))
        return do_bench(argc, argv);
    if (argc >= 7 && !strcmp(argv[1], "run"))
        return do_run(argc, argv);
    if (argc >= 4 && !strcmp(argv[1], "hdr"))
        return do_hdr(argv);
    fprintf(stderr, "usage: see the comment at the top of inst_vmus_fast_test.c\n");
    return 2;
}
