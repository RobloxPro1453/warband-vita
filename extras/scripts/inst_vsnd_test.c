/* Host test driver of the installer step "vsnd" (source/install/vsnd.c, audconv.c, obbman.c).
 * Built and run by inst_vsnd_test.sh; reads the real OBBs, writes only where it is told to.
 *
 *   list    META                          main/Sounds/<name>.ogg rows: name size
 *   extract META MAIN PATCH NAME OUT      the .ogg (CRC-checked) to OUT, for ffmpeg
 *   pcm     META MAIN PATCH NAME OUT.s16  our decoder + swr model, 22050 Hz mono s16 -> OUT
 *   enc     IN.s16 CH OUT.wav             the IMA encoder alone (22050 Hz)
 *   pcmcmp  A.s16 B.s16                   frames, max |diff|, SNR of B against A
 *   wavcmp  OURS.wav REF.wav FF.s16       header/size/fact compare, SNR of both decoded vs FF
 *   run     DATA META MAIN PATCH THREADS [force] [only NAME] [cancel]
 *   missing DATA META                     inst_vsnd_missing
 *   bank                                  filter sizes and CRC32 of the float filter banks
 */
#define _GNU_SOURCE
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>

#include "inst.h"
#include "obbman.h"
#include "audconv.h"
#include "vsnd.h"

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static void *slurp(const char *p, size_t *n) {
    FILE *f = fopen(p, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long l = ftell(f);
    fseek(f, 0, SEEK_SET);
    void *b = malloc(l + 1);
    if (b && fread(b, 1, l, f) != (size_t)l) {
        free(b);
        b = NULL;
    }
    fclose(f);
    *n = (size_t)l;
    return b;
}

static int load_man(const char *meta, obbman *m) {
    char p[512], e[200] = "";
    snprintf(p, sizeof(p), "%s%s", meta, OBBMAN_FILE);
    int r = obbman_load(m, p, e, sizeof(e));
    if (r)
        fprintf(stderr, "obbman_load %s: %d %s\n", p, r, e);
    return r;
}

static const obbman_file *find_sound(const obbman *m, const char *name) {
    char p[300];
    snprintf(p, sizeof(p), "main/Sounds/%s", name);
    return obbman_find(m, p);
}

typedef struct { obbstream st; } rsrc;
static int rd(void *u, void *buf, uint32_t n) { return obbstream_read(&((rsrc *)u)->st, buf, n); }

static int pcm_to_file(void *u, const int16_t *pcm, uint32_t frames) {
    return fwrite(pcm, 2, frames, u) != frames;
}

typedef struct { FILE *f; } fsink;
static int fs_write(void *u, const void *b, uint32_t n) { return fwrite(b, 1, n, ((fsink *)u)->f) != n; }
static int fs_hdr(void *u, const uint8_t *h) {
    FILE *f = ((fsink *)u)->f;
    return fseek(f, 0, SEEK_SET) || fwrite(h, 1, AUD_HDR_SIZE, f) != AUD_HDR_SIZE;
}

static double snr(const int16_t *a, const int16_t *b, size_t n, int *maxd) {
    double s = 0, e = 0;
    int md = 0;
    for (size_t i = 0; i < n; i++) {
        double d = (double)a[i] - b[i];
        s += (double)a[i] * a[i];
        e += d * d;
        int ad = abs(a[i] - b[i]);
        if (ad > md)
            md = ad;
    }
    if (maxd)
        *maxd = md;
    return e == 0 ? 999.0 : 10 * log10((s > 0 ? s : 1) / e);
}

/* decode a WAV of ours: returns malloc'd s16 (n frames from 'fact') or NULL */
static int16_t *wav_decode(const uint8_t *w, size_t len, int *ch, uint32_t *n) {
    if (len < AUD_HDR_SIZE)
        return NULL;
    int c = w[22];
    if (c < 1 || c > 2 || !aud_wav_check(w, len, c, 22050, n))
        return NULL;
    uint32_t spb = aud_ima_spb(c), nb = (uint32_t)(len - AUD_HDR_SIZE) / AUD_BLOCK_ALIGN;
    int16_t *o = malloc(sizeof(int16_t) * (size_t)nb * spb * c + 2);
    for (uint32_t b = 0; b < nb; b++)
        aud_ima_decode_block(c, w + AUD_HDR_SIZE + (size_t)b * AUD_BLOCK_ALIGN, o + (size_t)b * spb * c);
    *ch = c;
    return o;
}

static int prog_cancel_after = -1;
static int progress(const inst_ctx *ctx, const char *step, uint64_t done, uint64_t total) {
    (void)ctx;
    static int calls;
    calls++;
    if (getenv("VSND_VERBOSE"))
        fprintf(stderr, "  %s %llu/%llu\n", step, (unsigned long long)done, (unsigned long long)total);
    return prog_cancel_after >= 0 && calls > prog_cancel_after;
}

int main(int argc, char **argv) {
    if (argc < 2)
        return 2;
    const char *cmd = argv[1];
    if (!strcmp(cmd, "list") && argc == 3) {
        obbman m;
        if (load_man(argv[2], &m))
            return 1;
        const obbman_obb *o = &m.obb[OBB_MAIN];
        for (uint32_t i = 0; i < o->nf; i++) {
            const char *n = o->f[i].name;
            size_t l = strlen(n);
            if (!strncasecmp(n, "main/Sounds/", 12) && !strchr(n + 12, '/') && l > 16 && !strcasecmp(n + l - 4, ".ogg"))
                printf("%s %u\n", n + 12, o->f[i].size);
        }
        obbman_free(&m);
        return 0;
    }
    if ((!strcmp(cmd, "extract") || !strcmp(cmd, "pcm")) && argc == 7) {
        obbman m;
        if (load_man(argv[2], &m))
            return 1;
        obbsrc s;
        int r = obbsrc_open(&s, &m, argv[3], argv[4]);
        const obbman_file *f = find_sound(&m, argv[5]);
        if (r || !f) {
            fprintf(stderr, "open %d / %s not in manifest\n", r, argv[5]);
            return 1;
        }
        FILE *o = fopen(argv[6], "wb");
        if (!o)
            return 1;
        if (!strcmp(cmd, "extract")) {
            void *b;
            r = obbsrc_load(&s, f, &b);
            if (!r) {
                fwrite(b, 1, f->size, o);
                free(b);
            }
        } else {
            rsrc rs;
            obbstream_init(&rs.st, &s, f);
            aud_info info;
            double t0 = now();
            r = aud_decode_pcm(rd, &rs, 1, 22050, pcm_to_file, o, NULL, &info);
            double t1 = now();
            int v = obbstream_verify(&rs.st);
            printf("%s rc=%d crc=%d in=%d/%d frames %llu -> %llu rf=%d %.3f ms\n", argv[5], r, v, info.in_ch,
                   info.in_rate, (unsigned long long)info.in_frames, (unsigned long long)info.out_frames,
                   info.resample_first, (t1 - t0) * 1e3);
            r = r || v;
        }
        fclose(o);
        obbsrc_close(&s);
        obbman_free(&m);
        return r ? 1 : 0;
    }
    if (!strcmp(cmd, "enc") && argc == 5) {
        size_t n;
        int16_t *p = slurp(argv[2], &n);
        int ch = atoi(argv[3]);
        if (!p)
            return 1;
        fsink fs = { fopen(argv[4], "wb") };
        aud_sink sk = { fs_write, fs_hdr, &fs };
        aud_wavw *w = aud_wavw_new(ch, 22050, &sk);
        int r = aud_wavw_pcm(w, p, (uint32_t)(n / 2 / ch)) || aud_wavw_finish(w);
        aud_wavw_free(w);
        fclose(fs.f);
        free(p);
        return r;
    }
    if (!strcmp(cmd, "pcmcmp") && argc == 4) {
        size_t na, nb;
        int16_t *a = slurp(argv[2], &na), *b = slurp(argv[3], &nb);
        if (!a || !b)
            return 1;
        na /= 2;
        nb /= 2;
        int md;
        size_t n = na < nb ? na : nb;
        double s = snr(a, b, n, &md);
        size_t ndiff = 0;
        for (size_t i = 0; i < n; i++)
            ndiff += a[i] != b[i];
        printf("frames %zu %zu d=%ld maxdiff %d ndiff %zu snr %.2f\n", na, nb, (long)nb - (long)na, md, ndiff, s);
        return 0;
    }
    if (!strcmp(cmd, "wavcmp") && argc == 5) {
        size_t lo, lr, lf;
        uint8_t *o = slurp(argv[2], &lo), *r = slurp(argv[3], &lr);
        int16_t *f = slurp(argv[4], &lf);
        if (!o || !r || !f) {
            printf("missing\n");
            return 1;
        }
        lf /= 2;
        int hdr_eq = lo >= 94 && lr >= 94 && !memcmp(o + 8, r + 8, 40) && !memcmp(o + 52, r + 52, 38) && !memcmp(o, r, 4);
        int cho, chr;
        uint32_t no, nr;
        int16_t *po = wav_decode(o, lo, &cho, &no), *pr = wav_decode(r, lr, &chr, &nr);
        if (!po || !pr) {
            printf("bad wav\n");
            return 1;
        }
        size_t n = lf < no ? lf : no, n2 = lf < nr ? lf : nr;
        double so = snr(f, po, n, NULL), sr = snr(f, pr, n2, NULL);
        printf("hdr_eq %d size %zu %zu same %d fact %u %u d=%d bytes_eq %d snr_ours %.2f snr_ref %.2f dsnr %.2f\n", hdr_eq,
               lo, lr, lo == lr, no, nr, (int)no - (int)nr, lo == lr && !memcmp(o, r, lo), so, sr, so - sr);
        return 0;
    }
    if (!strcmp(cmd, "run") && argc >= 7) {
        char err[200] = "";
        inst_ctx c = { 0 };
        c.data_dir = argv[2];
        c.meta_dir = argv[3];
        c.main_obb = argv[4];
        c.patch_obb = argv[5];
        c.err = err;
        c.err_len = sizeof(err);
        int threads = atoi(argv[6]);
        const char *only = NULL;
        for (int i = 7; i < argc; i++) {
            if (!strcmp(argv[i], "force"))
                c.force = 1;
            else if (!strcmp(argv[i], "cancel"))
                prog_cancel_after = 2;
            else if (!strcmp(argv[i], "only") && i + 1 < argc)
                only = argv[++i];
        }
        double t0 = now();
        clock_t c0 = clock();
        int r = inst_vsnd_ex(&c, progress, threads, only);
        double t1 = now();
        printf("rc=%d (%s) threads=%d wall %.2f s cpu %.2f s err=\"%s\"\n", r, inst_strerror(r), threads, t1 - t0,
               (double)(clock() - c0) / CLOCKS_PER_SEC, err);
        return 0;
    }
    if (!strcmp(cmd, "missing") && argc == 4) {
        inst_ctx c = { 0 };
        c.data_dir = argv[2];
        c.meta_dir = argv[3];
        printf("missing=%d\n", inst_vsnd_missing(&c));
        return 0;
    }
    if (!strcmp(cmd, "bank")) {
        static const int rates[][2] = { { 44100, 22050 }, { 48000, 22050 }, { 32000, 22050 }, { 11025, 22050 }, { 22050, 44100 } };
        for (int i = 0; i < 5; i++) {
            aud_rs *r = aud_rs_new(rates[i][0], rates[i][1], 1);
            int t, p;
            aud_rs_info(r, &t, &p);
            printf("%d->%d taps %d phases %d bank crc %08x\n", rates[i][0], rates[i][1], t, p, aud_rs_bank_crc(r));
            aud_rs_free(r);
        }
        return 0;
    }
    fprintf(stderr, "bad command\n");
    return 2;
}
