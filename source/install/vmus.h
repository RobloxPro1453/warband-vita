#ifndef VMUS_H
#define VMUS_H
/* vmus.c - installer step "vmus": the game's music as IMA ADPCM WAV, the files io.c's snd_redirect
 * opens instead of the OBB's Ogg Vorbis (main/music/X -> <data_dir>vmus/X, same file name):
 *   75 tracks from main.40 main/music/<name>.ogg (253.6 MB) -> 22050 Hz stereo IMA ADPCM WAV, 172,046,218 B,
 *   170,821,832 frames (7747.0 s). 73 sources are stereo 44100 Hz, blunt_hit_high_1.ogg is mono
 *   44100 Hz (upmixed (float)M_SQRT1_2 per channel), mount_and_blade_title_screen.ogg is stereo
 *   22050 Hz (not resampled).
 * Today's files were made on the host by ffmpeg 8.0.1:
 *   ffmpeg -i main/music/X.ogg -ac 2 -ar 22050 -c:a adpcm_ima_wav -f wav vmus/X.ogg
 * audconv.c models that chain (see audconv.h): header, length and size are ffmpeg's exactly, the
 * sample data differs by the Vorbis decoder (libvorbis here, ffmpeg's own decoder there) within the
 * tolerance measured by extras/scripts/inst_vmus_test.sh.
 * Without these files the engine opens the OBB ogg, FMOD fails to stream it and decodes the whole
 * track to PCM (about 19 MB): out of memory. So the game must not run with an incomplete vmus/
 * unless io.c keeps it away from the OBB music (deferred music phase).
 *
 * Order: mount_and_blade_title_screen.ogg first (the menu needs it), then the order of
 * Modules/Native/music.txt, then any other main/music/<name>.ogg of the manifest.
 * Per track: the expected length comes from the source's last Ogg granule position and rate (no
 * decode), a present vmus/X with exactly that header and size is kept (migration: older
 * ffmpeg-made files pass), otherwise vmus/X.tmp is written, the source's CRC32 is checked against
 * the OBB manifest, the length is checked, then the old file is removed and X.tmp renamed to X.
 * An interrupted run leaves at most X.tmp files (overwritten next time); finished tracks are never
 * converted again, so the step resumes per track.
 *
 * Threads: nthreads workers (pthreads) take tracks in order; the calling thread is worker 0 and the
 * only one that calls the progress callback (unit: output bytes still to write).
 * Memory: about 1.1 MB per worker (decoder, resampler, 512 KB write buffer, 256 KB read buffer).
 *
 * Fast music install: 73 of the 75 sources are 44100 Hz, so libvorbis decodes them at half
 * rate (audconv AUD_F_HALFRATE: no resampler, half the inverse MDCT) and the output is cut/padded to
 * the same swr length as before: every file keeps its full-rate size and header, so expect.txt, the
 * "existing set" check and out_present accept old and new files alike. The samples differ from the
 * full-rate chain by an 11 us delay and the 10.7..11 kHz band (see audconv.h). vorbfast.c decodes the
 * residue (bit-exact). Workers take the longest remaining track first (no lone long track at the
 * end). VMUS_FULLRATE / VMUS_NOFAST turn the two parts off (switches vmusfull, novorbfast).
 *
 * Card waits: on the device the workers above spent 127 s of 469 s thread time in 32 KB source
 * reads and 47 s in 256 KB writes (installer log). Now the source is read 256 KB at a time (the same
 * bytes in the same order to the decoder and the CRC32), the output written 512 KB at a time, and
 * the installer runs 4 workers on the 3 cores so a worker waiting on the card leaves its core to
 * another. Same output bytes. ctx->legacy_io (switch nofastinst): the older 32 KB reads, 256 KB
 * writes (the installer then also runs 3 workers). */
#include <stdint.h>
#include "inst.h"
#include "obbman.h"

#define VMUS_STEP "vmus"
#define VMUS_DIR "vmus/"           /* under ctx->data_dir */
#define VMUS_TITLE "mount_and_blade_title_screen.ogg"
#define VMUS_OUT_CH 2
#define VMUS_OUT_RATE 22050

#define VMUS_CHECKONLY 1u  /* check what is present, write nothing (res->done / res->todo) */
#define VMUS_TITLE_ONLY 2u /* only the title track (a short phase 1; the rest can follow later) */
#define VMUS_FULLRATE 4u   /* no half-rate decoding (the full-rate decoder + resampler chain) */
#define VMUS_NOFAST 8u     /* libvorbis' own residue decoder (no vorbfast.c) */

typedef struct {
    uint32_t tracks;       /* tracks considered (75, or 1 with VMUS_TITLE_ONLY) */
    uint32_t present;      /* already present and accepted, left as they are */
    uint32_t converted;    /* written by this run */
    uint32_t todo;         /* CHECKONLY: still to convert */
    uint64_t bytes_total;  /* output bytes of all considered tracks */
    uint64_t bytes_written;
    uint64_t in_frames;    /* decoded source frames of the converted tracks */
    uint64_t out_frames;
    uint32_t ms;           /* wall time of the step */
    char failed[64];       /* the track an error came from ("" = none) */
    /* fast music install, sums over the workers (thread time, not wall time) */
    int threads;
    uint32_t halfrate;     /* converted tracks decoded at half rate */
    uint64_t us_convert;   /* in aud_ogg_to_ima_wav_ex (everything below included) */
    uint64_t us_decode;    /* of it in libvorbis */
    uint64_t us_read;      /* of it reading the OBB */
    uint64_t us_write;     /* of it writing vmus/ */
    uint64_t vf_words, vf_slow; /* residue codewords through vorbfast.c / its exact slow path */
} vmus_result;

/* ctx: data_dir (vmus/ is created under it), meta_dir (<meta_dir>obbman.txt when m is NULL),
 * main_obb / patch_obb (the placed OBBs, e.g. obb_check_place's result), force, err.
 * Returns INST_OK (something was written), INST_SKIPPED (all present; CHECKONLY: nothing to do),
 * INST_E_MISSING (CHECKONLY: some tracks missing; or an input missing), INST_E_BADINPUT (source CRC
 * mismatch or not Vorbis), INST_E_VERIFY (our length differs from the expected one), INST_E_IO,
 * INST_E_NOMEM, INST_E_CANCEL. On an error the other workers stop at their next write and remove
 * their .tmp; finished tracks stay. */
int inst_vmus(const inst_ctx *ctx, inst_progress_fn cb);
/* m: a loaded manifest (NULL: load it); nthreads: 1..4 (0: 3); res may be NULL. */
int inst_vmus_ex(const inst_ctx *ctx, inst_progress_fn cb, const obbman *m, int nthreads, unsigned flags,
                 vmus_result *res);

/* Output frames of a source with in_frames frames at in_rate converted to out_rate by audconv
 * (libswresample's length: reflection padding at both ends). 0 if the rates are not supported. */
uint64_t vmus_out_frames(uint64_t in_frames, int in_rate, int out_rate);
#endif
