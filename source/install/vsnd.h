#ifndef INST_VSND_H
#define INST_VSND_H
/* vsnd.c - installer step "vsnd": the game's sound effects as 22050 Hz mono IMA ADPCM WAV.
 *
 * In:  the 379 main/Sounds/<name>.ogg of main.40 (Vorbis; 302 mono and 10 stereo 44100 Hz, 40 mono
 *      48000 Hz, 27 mono 22050 Hz), read straight from the OBB through the manifest
 *      (ctx->meta_dir/obbman.txt, every file CRC32-checked). languages/ and the .wav files are not
 *      converted (the game reads them from the OBB).
 * Out: ctx->data_dir/vsnd/<original name> (keeps ".ogg", content RIFF WAVE): 379 files, about
 *      6.45 MB; same layout and sizes as today's ffmpeg-made files (audconv.h). Consumers:
 *      reimpl/io.c snd_redirect and the vsnd.pak builder (which needs these files' sizes).
 *
 * Each file is written to <name>.tmp and renamed, so the folder never holds a half file; a file
 * already present with a valid header (ours or ffmpeg's: aud_wav_check) is kept unless ctx->force.
 * Workers: one file each, the longest source first; the calling thread only reports progress (unit:
 * bytes of .ogg input) and handles cancel. Peak memory about 0.3 MB per worker.
 *
 * Fast phase 1 (the outputs are the same bytes, only the file handling changed):
 * - the converted file is built in memory and written with one write() (older way: a 94-byte header,
 *   the data, a seek and the header again: partial-sector writes on the card);
 * - the .tmp lives in a small side folder, ctx->data_dir/vsnd.part/<name>.tmp, and is renamed into
 *   vsnd/ (older way: created in vsnd/, then a remove of the old name and a same-folder rename: about
 *   three lookups per file in a folder growing to 379 entries). If that folder cannot be made or
 *   the cross-folder rename is refused, the step goes on with vsnd/<name>.tmp (the older way);
 * - which outputs exist comes from one listing of vsnd/ (older way: one open per sound), and a name the
 *   listing did not have is renamed without the remove first (if the rename still fails because
 *   the name exists, it is removed and the rename tried again);
 * - 4 workers (older way: 3): they wait on the card for much of their time;
 * - with ctx->mem the written bytes stay in memory for sndpack (no 379 reopens).
 * ctx->legacy_io (switch nofastinst) restores the older file handling for A/B timing. */
#include "inst.h"

#define VSND_DIR "vsnd/"
#define VSND_STAGE_DIR "vsnd.part/" /* where the .tmp files are written */
#define VSND_THREADS 4             /* legacy_io: 3 */

/* INST_OK (converted at least one file), INST_SKIPPED (all present), or INST_E_*: MISSING (no
 * manifest / OBB), VERSION (OBB size), BADINPUT (CRC mismatch or undecodable .ogg), IO, NOMEM,
 * CANCEL. */
int inst_vsnd(const inst_ctx *ctx, inst_progress_fn cb);

/* Same, with a thread count (1..8) and an optional single file name ("punch_1.ogg"; NULL: all). */
int inst_vsnd_ex(const inst_ctx *ctx, inst_progress_fn cb, int threads, const char *only);

/* counters of one run (thread times are sums over the workers, not wall time) */
typedef struct {
    uint32_t files;        /* sounds in the manifest (379) */
    uint32_t present;      /* kept as they were */
    uint32_t converted;    /* written by this run */
    int threads;
    int staged;            /* 1: .tmp files in vsnd.part/ (0: in vsnd/, legacy_io or no side folder) */
    int fallback;          /* the side folder was given up during the run (why: fallback_why) */
    char fallback_why[48];
    uint32_t in_mem;       /* converted files kept in ctx->mem */
    uint64_t mem_bytes;
    uint64_t bytes_in, bytes_out;
    uint32_t ms;           /* wall time */
    uint64_t us_convert;   /* decode + encode + reads + CRC check, per file */
    uint64_t us_decode;    /* of it in libvorbis */
    uint64_t us_read;      /* of it reading the OBB */
    uint64_t us_file;      /* creating, writing, closing and renaming the output files */
} vsnd_result;
int inst_vsnd_ex2(const inst_ctx *ctx, inst_progress_fn cb, int threads, const char *only, vsnd_result *res);

/* Number of main/Sounds/<name>.ogg in the manifest whose vsnd/ file is missing or invalid (0: done),
 * or a negative INST_E_* code. Reads only the 94-byte headers. */
int inst_vsnd_missing(const inst_ctx *ctx);
#endif
