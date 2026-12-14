#ifndef AUDCONV_H
#define AUDCONV_H
/* audconv.c - Ogg Vorbis -> IMA ADPCM WAV in the exact layout today's files have (host ffmpeg 8.0.1,
 * `ffmpeg -i X.ogg -ac C -ar R -c:a adpcm_ima_wav -f wav`). Used by the installer steps vsnd (sound
 * effects, mono 22050 Hz) and vmus (music, stereo 22050 Hz), and later by mods phase 1.
 *
 * Pipeline, a model of ffmpeg's path (libswresample with its defaults, float planar):
 *   libogg + libvorbis (float, ffmpeg's end-of-stream trimming rule, see aud_decode_pcm) ->
 *   [resample, rematrix] in swr's order -> lrintf(x*32768) with clipping -> ffmpeg's non-trellis
 *   adpcm_ima_wav encoder (block_align 1024) -> WAV writer.
 * - rematrix: stereo -> mono 0.5*L + 0.5*R, mono -> stereo (float)M_SQRT1_2 per channel.
 * - resampler: swr's polyphase FIR (filter_size 32, phase_shift 10, Kaiser beta 9, cutoff 0.97,
 *   exact_rational, linear_interp), the same filter bank in double stored as float, the same
 *   phase/index arithmetic, the same reflection of the first L and last (min(R,L)+1)/2 input samples,
 *   so the output length is ffmpeg's. Accumulation follows swr's plain C template (two partial sums);
 *   ffmpeg on x86 uses SSE/AVX kernels, so outputs differ from ffmpeg's in the last float bits.
 * - the encoder and the 94-byte header (fmt 0x11, 'fact', 'LIST' INFO/ISFT "Lavf62.3.100") are
 *   byte-exact: fed ffmpeg's s16 PCM they reproduce today's files.
 * The decoder is libvorbis, not ffmpeg's native Vorbis decoder, so the PCM differs by about 1 LSB;
 * see extras/scripts/inst_vsnd_test.sh for the measured tolerance.
 *
 * Compile without -ffast-math and with -ffp-contract=off (CMake COMPILE_OPTIONS of this file), so
 * the host test build and the Vita build compute the same samples.
 *
 * Portable C (newlib on the Vita, glibc on the host). Memory: about 40 KB per converter plus
 * libvorbis' decoder state (a few hundred KB at most) plus vorbfast.c's tables (2 KB per codebook,
 * about 100 KB per stream). Thread safe: one call per thread.
 *
 * Speed-ups that keep every output byte (host-checked, extras/scripts/inst_vmus_fast_test.sh):
 * vorbfast.c residue decoding, float -> s16 without lrintf (newlib's is a software routine), the
 * IMA quantiser without the division (the A9 has no divide instruction), 32 KB source reads.
 * The one that changes samples, AUD_F_HALFRATE, is opt-in (vmus uses it). */
#include <stddef.h>
#include <stdint.h>

#define AUD_BLOCK_ALIGN 1024
#define AUD_HDR_SIZE 94
#define AUD_MAX_CH 2

enum {
    AUD_OK = 0,
    AUD_E_IO = -1,       /* sink write failed */
    AUD_E_NOMEM = -2,
    AUD_E_INPUT = -4,    /* not Vorbis, damaged stream, or source read error */
    AUD_E_FORMAT = -5,   /* unsupported channel count or rate (or a chained stream changes them) */
    AUD_E_CANCEL = -8,
};

/* ---- IMA ADPCM (ffmpeg adpcm_ima_wav, non-trellis) ------------------------------------------- */

/* samples per channel in one 1024-byte block: 2041 (mono), 1017 (stereo) */
static inline uint32_t aud_ima_spb(int ch) { return (uint32_t)((AUD_BLOCK_ALIGN - 4 * ch) * 8 / (4 * ch) + 1); }
/* data bytes for n samples per channel (last block zero-padded) */
static inline uint32_t aud_ima_data_size(int ch, uint32_t n) {
    uint32_t spb = aud_ima_spb(ch);
    return (n + spb - 1) / spb * AUD_BLOCK_ALIGN;
}

/* The 94-byte header of a file with n samples per channel. */
void aud_wav_header(uint8_t hdr[AUD_HDR_SIZE], int ch, int rate, uint32_t n);
/* 1 if hdr (the first 94 bytes) + file_size is a complete file of ours or ffmpeg's with ch/rate:
 * every header byte equal to aud_wav_header's except the three lengths, and the lengths consistent
 * with file_size and the 'fact' sample count. *n_out (may be NULL) gets the sample count. */
int aud_wav_check(const uint8_t *hdr, uint64_t file_size, int ch, int rate, uint32_t *n_out);

typedef struct {
    int ch;
    uint32_t spb;
    int16_t prev[AUD_MAX_CH];
    uint8_t idx[AUD_MAX_CH];
} aud_ima;
void aud_ima_init(aud_ima *e, int ch);
/* Encodes one block: pcm = spb interleaved frames (zero-pad a short last block). out: 1024 bytes. */
void aud_ima_block(aud_ima *e, const int16_t *pcm, uint8_t *out);
/* Decoder for the checks (ffmpeg adpcm_ima_wav decode): one block -> spb interleaved frames. */
void aud_ima_decode_block(int ch, const uint8_t *in, int16_t *pcm);

/* ---- resampler (libswresample "swr" engine, float) ------------------------------------------ */

typedef struct aud_rs aud_rs;
/* NULL on bad rates or no memory. One instance resamples nch channels in lockstep. */
aud_rs *aud_rs_new(int in_rate, int out_rate, int nch);
void aud_rs_free(aud_rs *r);
/* filter length and phase count (66/1 for 44100->22050, 72/147 for 48000->22050) */
void aud_rs_info(const aud_rs *r, int *taps, int *phases);
/* CRC32 of the float filter bank (for comparing host and device builds). */
uint32_t aud_rs_bank_crc(const aud_rs *r);

/* ---- converter --------------------------------------------------------------------------- */

/* Byte source of the .ogg: returns bytes read (0 at the end) or -1 on error. Read in order only
 * (one pass, no seeks). */
typedef int (*aud_read_fn)(void *u, void *buf, uint32_t n);
/* Output: s16 interleaved frames at the output rate / channel count. Return nonzero to stop. */
typedef int (*aud_pcm_fn)(void *u, const int16_t *pcm, uint32_t frames);

typedef struct {
    int in_ch, in_rate;     /* of the Vorbis stream */
    int out_ch, out_rate;
    uint64_t in_frames;     /* decoded frames (halfrate: at the stream's rate, i.e. twice the output) */
    uint64_t out_frames;
    int resample_first;     /* swr's order: 1 = resample, then rematrix */
    int halfrate;           /* decoded by libvorbis at half rate, no resampler */
    uint64_t us_decode;     /* time in libvorbis (synthesis, blockin, pcmout) */
    uint64_t us_total;      /* the whole call (decode, conversion, encoder, sink, source reads) */
    uint64_t vf_words, vf_slow; /* residue codewords through vorbfast.c, of them the exact slow path */
} aud_info;

/* options (aud_decode_pcm_ex / aud_ogg_to_ima_wav_ex).
 * AUD_F_HALFRATE: when the stream's rate is exactly 2 * out_rate, libvorbis synthesises at half rate
 *   (vorbis_synthesis_halfrate: the inverse MDCT of the lower half of the spectrum, half-size
 *   windows) and the resampler is not used. Against the swr chain the output is the same signal
 *   a quarter output sample (11 us at 22050 Hz) later, band-limited at 11025 Hz instead of swr's
 *   ~10.7 kHz roll-off (measured on ambushed_by_khergit.ogg after aligning the 11 us: 77.8 dB SNR
 *   below 6.6 kHz, 67.9 dB below 9.9 kHz, 54 dB below 10.7 kHz). Cost: about half of the decode
 *   plus no resampler (the resampler was 42% of the work).
 *   want_frames (> 0): the exact output length (the swr length the size checks expect): the end is
 *   cut, or padded with silence if the stream is shorter. 0: as decoded (no end trim).
 * AUD_F_NOFAST: libvorbis' own residue decoder (vorbfast.c off for this call). */
#define AUD_F_HALFRATE 1u
#define AUD_F_NOFAST 2u
typedef struct {
    unsigned flags;
    uint64_t want_frames;
} aud_opts;

/* Decodes the whole stream and feeds s16 PCM to pcm_cb. cancel (may be NULL) is polled.
 * Returns AUD_OK or AUD_E_*. */
int aud_decode_pcm(aud_read_fn rd, void *ru, int out_ch, int out_rate, aud_pcm_fn pcm_cb, void *pu,
                   const volatile int *cancel, aud_info *info);
/* The same with options (opt may be NULL = aud_decode_pcm). */
int aud_decode_pcm_ex(aud_read_fn rd, void *ru, int out_ch, int out_rate, aud_pcm_fn pcm_cb, void *pu,
                      const volatile int *cancel, aud_info *info, const aud_opts *opt);

/* Write side of the WAV file: write(u, buf, n) appends, rewrite_header(u, hdr) puts the final
 * 94 bytes at offset 0. Both return 0 on success. */
typedef struct {
    int (*write)(void *u, const void *buf, uint32_t n);
    int (*rewrite_header)(void *u, const uint8_t *hdr);
    void *u;
} aud_sink;

/* Vorbis -> IMA ADPCM WAV (out_ch 1 or 2, out_rate e.g. 22050). Streams: header placeholder,
 * blocks in writes of up to 64 KB, then the final header. AUD_OK or AUD_E_*. */
int aud_ogg_to_ima_wav(aud_read_fn rd, void *ru, int out_ch, int out_rate, const aud_sink *sink,
                       const volatile int *cancel, aud_info *info);
int aud_ogg_to_ima_wav_ex(aud_read_fn rd, void *ru, int out_ch, int out_rate, const aud_sink *sink,
                          const volatile int *cancel, aud_info *info, const aud_opts *opt);

/* s16 PCM (interleaved, out_ch) -> IMA ADPCM WAV, the encoder alone (host test of byte-exactness). */
typedef struct aud_wavw aud_wavw;
aud_wavw *aud_wavw_new(int ch, int rate, const aud_sink *sink);
int aud_wavw_pcm(aud_wavw *w, const int16_t *pcm, uint32_t frames);   /* AUD_OK / AUD_E_IO */
int aud_wavw_finish(aud_wavw *w);                                      /* AUD_OK / AUD_E_IO */
void aud_wavw_free(aud_wavw *w);
#endif
