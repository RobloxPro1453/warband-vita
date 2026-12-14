/*
 * savefast.c - autosave: cheaper read-back check, [save] timing line, background save.
 *
 * save_current_game (0x260014) writes new_game.sav, opens it again and adds every byte into a 64-bit
 * sum, one byte per call (0x260648..0x26068c):
 *
 *     r6:r7 = 0
 *     loop: if (feof(f)) goto 0x2607a0;        f = [r9+0x268], r9 = sp+0x2c
 *           fread(sp+0x15f, 1, 1, f);
 *           r6:r7 += byte at sp+0x15f;          (= r9+0x133)
 *           goto loop
 *     0x2607a0: if (f) fclose(f); ...
 *
 * ~3.85 million locked feof + fread calls per autosave on the game thread. The fread that hits the
 * end reads nothing and leaves the buffer byte as it was, which the loop adds once more; with an
 * empty file the stack byte is added as it is. The replacement (0x260648: ldr pc to sv_stub) reads
 * the file in 128 KB blocks and returns the same sum (all bytes + the last byte again, or the stack
 * byte for an empty file), leaves the last byte in the buffer as the loop did, then continues at
 * 0x2607a0 with r3 = f, as the loop's exit does. A read error ends the sum (the engine loop would
 * spin forever on it). Off: ux0:data/warband/nosavefast (the engine loop, and the backup copy
 * on the game thread as before).
 *
 * [save] line per save_current_game call: total, check (KB and ms), card writes and renames in it.
 *
 * Background save (off: ux0:data/warband/nosaveasync; needs savefast).
 * The engine writes the save through one FILE with ~one fwrite per value
 * (rglOutput_binary_file_stream_auto_flush: fwrite of 4/8 bytes, fputc per byte, the running byte sum
 * at stream +0x140), closes it, reads it back for the sum check (sv_stub), then removes and renames.
 * With the switch on, on the world map with enough newlib headroom:
 *   - fopen("<...>/new_game.sav", "wb") inside save_current_game returns a newlib cookie FILE
 *     (unbuffered) whose bytes go into RAM chunks (saveasync.c sa_buf); fwrite_warband/fputc_warband
 *     copy straight into them (no newlib call per value);
 *   - the read-back fopen("<...>/new_game.sav", "rb") returns a cookie FILE over the same bytes, and
 *     sv_verify_sum computes the loop's value from RAM (sa_buf_check_sum: identical bytes, identical
 *     value; the engine compares it with the stream's sum exactly as before);
 *   - the engine's remove/rename calls in the save are queued (return 0) and a background thread
 *     (priority 165) writes new_game.sav, syncs, reads it back and compares, writes a journal, runs the
 *     queued calls in the engine's order and removes the journal (saveasync.c sa_job_run).
 *   - every open/stat/remove/rename of a save path (Savegames, *.sav) by any other thread waits for
 *     the job (savefast_gate), and so do the next save, mission setup and the exit paths.
 *   - anything unusual falls back to the engine's own path: no headroom or in a mission (synchronous
 *     from the start), a chunk allocation failing mid-save (the bytes so far go to the real file and
 *     the rest follows through newlib: the engine's path), a failed cookie open.
 *   - the job failing (write or verify twice, or the engine's last rename) leaves the old save; the
 *     engine's own error line ("Error: Unable to save game!!!!!", red) is posted on the next frame.
 *   - review: the job and the boot recovery use newlib's open/read/write/stat/remove/rename (as the
 *     engine's own calls do; they resolve the engine's ".../warband//Savegames/..." paths before
 *     sceIo; newlib's rename removes the target first). The journal carries the FNV-1a of the
 *     verified bytes and whether the slot existed; boot recovery renames only a new_game.sav with
 *     exactly those bytes and never moves the shared backup into a slot that was new.
 */
#define _GNU_SOURCE 1
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/types.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <so_util/so_util.h>
#include <kubridge.h>
#include <psp2/kernel/threadmgr.h>
#include "bootcuts.h"
#include "hitch.h"
#include "memgov.h"
#include "saveasync.h"

#ifdef VITA3K_BUILD
#define kuKernelCpuUnrestrictedMemcpy(d, s, n) sceClibMemcpy((d), (s), (n))
#endif

extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);

int savefast_on;                     /* io.c: backup copy off the game thread */
volatile int port_in_save;           /* io.c: rename/remove times inside a save */
volatile uint32_t sv_rename_us, sv_rename_n;
static volatile uint32_t sv_verify_us, sv_verify_kb, sv_verify_n, sv_verify_ram;
uintptr_t sv_ret;                    /* text_base + 0x2607a0 (sv_stub) */

/* ---- capture state (game thread, inside save_current_game) ---- */
enum { SV_IDLE, SV_ARMED, SV_CAPT, SV_CLOSED, SV_PASS, SV_PASSDONE, SV_FAIL };
volatile int sv_state;               /* warband.c fopen_warband: nonzero only inside a save */
FILE *volatile sv_wf;                /* warband.c fwrite/fputc fast path: the capture FILE */
static FILE *sv_rf;                  /* the read-back FILE over the same bytes */
static FILE *sv_pass;                /* fallback: the real new_game.sav */
static sa_job *sv_job;               /* this save's job (handed to the thread at the end) */
static uintptr_t sv_gen;             /* cookie generation: a stale cookie FILE touches nothing */
static int sv_nofast;                /* a seek came: every write goes through newlib from then on */
static size_t sv_rpos;
static uint32_t sv_calls;
static SceUID sv_save_tid = -1;
static char sv_note[80];             /* why this save went the engine's way */
static size_t sv_last_len;           /* last save size (reserve estimate) */
int saveasync_on;
/* the background job */
static volatile int sv_busy;
static volatile SceUID sv_job_tid = -1;
static volatile int sv_fail_post;
static volatile uint32_t sv_job_seq;
#define SV_JOURNAL "ux0:data/warband/savejob.txt"
#define SV_KEEP    (8u * 1024 * 1024) /* newlib free left after the reserve (memgov's target) */
#define SV_FIRST   (4608u * 1024)     /* first save of the run: 4.5 MB reserved (a measured save: 3842 KB) */

/* f: the read-back FILE; buf: the engine's byte at sp+0x15f. Same 64-bit sum as the loop. */
uint64_t sv_verify_sum(FILE *f, uint8_t *buf) {
    uint32_t t0 = sceKernelGetProcessTimeLow();
    uint64_t s = 0;
    uint32_t total = 0;
    if (f && f == sv_rf && sv_job) {
        /* the file will hold exactly these bytes (the job compares it before any rename) */
        s = sa_buf_check_sum(&sv_job->buf, buf);
        total = (uint32_t)sv_job->buf.len;
        sv_verify_ram++;
    } else if (!feof(f)) {
        static uint8_t small[4096];
        size_t bs = 128 * 1024;
        uint8_t *b = malloc(bs);
        if (!b) {
            b = small;
            bs = sizeof(small);
        }
        uint8_t last = *buf;
        for (;;) {
            size_t n = fread(b, 1, bs, f);
            for (size_t i = 0; i < n; i++)
                s += b[i];
            if (n) {
                last = b[n - 1];
                total += (uint32_t)n;
            }
            if (n < bs)
                break; /* end (or error) */
        }
        /* the loop's last fread fails at the end and adds the byte left in the buffer once more */
        s += last;
        *buf = last;
        if (b != small)
            free(b);
    }
    uint32_t us = sceKernelGetProcessTimeLow() - t0;
    sv_verify_us += us;
    sv_verify_kb += total >> 10;
    sv_verify_n++;
    hz_us[HZ_VERIFY] += us;
    return s;
}

/* Entered from 0x260648 (ldr pc). Engine frame: r9 = sp + 0x2c, FILE * at [r9 + 0x268], byte buffer
 * at sp + 0x15f. Returns into the engine at 0x2607a0 with r3 = FILE *, r6:r7 = sum. r4, r5, r8-r11
 * and sp are preserved by the C call; r12 and lr are free at 0x2607a0. */
__attribute__((naked, target("arm"))) void sv_stub(void) {
    __asm__ volatile(
        "ldr r0, [r9, #0x268]\n\t"
        "add r1, sp, #0x15c\n\t"
        "add r1, r1, #3\n\t"
        "bl sv_verify_sum\n\t"
        "mov r6, r0\n\t"
        "mov r7, r1\n\t"
        "ldr r3, [r9, #0x268]\n\t"
        "ldr ip, 1f\n\t"
        "ldr ip, [ip]\n\t"
        "bx ip\n\t"
        "1: .word sv_ret\n\t");
}

/* ---- capture, queue, background job --------------------------------------------------- */

/* io.c */
const char *fix_path(const char *path, char *buf, size_t n);
FILE *fopen_soloader(const char *filename, const char *mode);
int fclose_soloader(FILE *f);
int remove_soloader(const char *path);
int rename_soloader(const char *a, const char *b);

#ifdef __LARGE64_FILES
typedef _off64_t sv_off_t;
#else
typedef off_t sv_off_t;
#endif

static int ends_with_ci(const char *s, const char *suf) {
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && !strcasecmp(s + a - b, suf);
}
static int has_ci(const char *s, const char *w) {
    size_t n = strlen(w);
    for (; *s; s++)
        if (!strncasecmp(s, w, n))
            return 1;
    return 0;
}

static void sv_log(const char *fmt, ...) {
    char b[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    sceClibPrintf("%s", b);
}

/* fallback in the middle of a capture: the bytes so far go to the real new_game.sav, the rest follows
 * through newlib (the engine's own path from here: real read-back, renames on the game thread) */
static int sv_go_pass(const char *why) {
    sa_buf *b = &sv_job->buf;
    size_t len = b->len, pos = b->pos;
    sv_state = SV_PASSDONE; /* the opens below are not captured or queued */
    FILE *p = fopen_soloader(sv_job->tmp, "wb");
    int ok = p != NULL;
    for (size_t off = 0; ok && off < len; off += SA_CHUNK) {
        size_t k = len - off < SA_CHUNK ? len - off : SA_CHUNK;
        ok = fwrite(b->chunk[off / SA_CHUNK], 1, k, p) == k;
    }
    if (ok && pos != len)
        ok = fseek(p, (long)pos, SEEK_SET) == 0;
    sa_buf_free(b);
    snprintf(sv_note, sizeof(sv_note), "fell back mid-save (%s) at %u KB: %s", why, (unsigned)(len >> 10),
             ok ? "engine path" : "FAILED");
    sceClibPrintf("[save] async: %s\n", sv_note);
    if (!ok) {
        if (p)
            fclose_soloader(p);
        sv_state = SV_FAIL; /* writes fail, fclose returns EOF: the engine reports its own error */
        return -1;
    }
    sv_pass = p;
    sv_state = SV_PASS;
    return 0;
}

/* 0 ok, -1 failed */
static int sv_put(const void *p, size_t n) {
    if (sv_state == SV_CAPT) {
        if (!sa_buf_write(&sv_job->buf, p, n))
            return 0;
        if (sv_go_pass("chunk allocation"))
            return -1;
    }
    if (sv_state == SV_PASS)
        return fwrite(p, 1, n, sv_pass) == n ? 0 : -1;
    return -1;
}

/* warband.c fwrite_warband / fputc_warband, f == sv_wf */
size_t savefast_fwrite(const void *p, size_t sz, size_t n, FILE *f) {
    if (sv_nofast)
        return fwrite(p, sz, n, f); /* newlib, then cw_write */
    size_t t = sz * n;
    if (!t || (sz && t / sz != n))
        return 0;
    sv_calls++;
    return sv_put(p, t) ? 0 : n;
}
int savefast_fputc(int c, FILE *f) {
    if (sv_nofast)
        return fputc(c, f);
    unsigned char ch = (unsigned char)c;
    sv_calls++;
    return sv_put(&ch, 1) ? EOF : ch;
}

static ssize_t cw_write(void *c, const char *b, size_t n) {
    if ((uintptr_t)c != sv_gen)
        return -1;
    return sv_put(b, n) ? -1 : (ssize_t)n;
}
static int cw_seek(void *c, sv_off_t *off, int wh) {
    if ((uintptr_t)c != sv_gen)
        return -1;
    sv_nofast = 1; /* never seen (the engine's writer has no seek); newlib's offset stays exact */
    sceClibPrintf("[save] async: seek on the save file (%d, %lld), writes go through newlib now\n", wh,
                  (long long)*off);
    if (sv_state == SV_PASS) {
        if (fseek(sv_pass, (long)*off, wh))
            return -1;
        *off = ftell(sv_pass);
        return 0;
    }
    size_t np;
    if (sv_state != SV_CAPT || sa_buf_seek(&sv_job->buf, (long)*off, wh, &np))
        return -1;
    *off = (sv_off_t)np;
    return 0;
}
static int cw_close(void *c) {
    if ((uintptr_t)c != sv_gen)
        return 0;
    sv_wf = NULL;
    if (sv_state == SV_CAPT) {
        sv_state = SV_CLOSED;
        return 0;
    }
    if (sv_state == SV_PASS) {
        int r = fclose_soloader(sv_pass);
        sv_pass = NULL;
        sv_state = SV_PASSDONE;
        return r;
    }
    return -1; /* SV_FAIL: the engine sees its fclose fail */
}
static ssize_t cr_read(void *c, char *b, size_t n) {
    if ((uintptr_t)c != sv_gen || !sv_job)
        return -1;
    size_t k = sa_buf_read(&sv_job->buf, sv_rpos, b, n);
    sv_rpos += k;
    return (ssize_t)k;
}
static int cr_seek(void *c, sv_off_t *off, int wh) {
    if ((uintptr_t)c != sv_gen || !sv_job)
        return -1;
    long long base = wh == SEEK_SET ? 0 : wh == SEEK_CUR ? (long long)sv_rpos : (long long)sv_job->buf.len;
    long long np = base + *off;
    if (np < 0)
        return -1;
    sv_rpos = (size_t)np;
    *off = (sv_off_t)np;
    return 0;
}
static int cr_close(void *c) {
    if ((uintptr_t)c == sv_gen)
        sv_rf = NULL;
    return 0;
}

/* the job, on whatever thread runs it */
static void sv_job_body(sa_job *j, uint32_t game_ms, const char *where) {
    sa_env e = { remove_soloader, rename_soloader, sv_log, NULL };
    int r = sa_job_run(j, &e, SV_JOURNAL);
    const char *b = strrchr(j->tmp, '/');
    sceClibPrintf("[save] background save (%s): %s %u KB written in %u ms (try %d), verified in %u ms; "
                  "renames/removes %d in %u ms; total %u ms (game thread had %u ms): %s%s%s\n",
                  where, b ? b + 1 : j->tmp, (unsigned)(j->buf.len >> 10), j->write_us / 1000, j->tries,
                  j->verify_us / 1000, j->ops_run, j->ops_us / 1000, j->total_us / 1000, game_ms,
                  r == 0 ? "OK" : r == -2 ? "LAST RENAME FAILED" : "FAILED, old save kept: ", r == -1 ? j->err : "",
                  r ? " (engine error line posted)" : "");
    if (r)
        sv_fail_post = 1;
    if (r != -1)
        sv_last_len = j->buf.len;
    sa_buf_free(&j->buf);
    free(j);
}

static struct { sa_job *j; uint32_t game_ms; } sv_arg;
static int sv_job_thread(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    sv_job_body(sv_arg.j, sv_arg.game_ms, "thread");
    __sync_synchronize();
    sv_job_tid = -1;
    sv_busy = 0;
    return sceKernelExitDeleteThread(0);
}

/* Wait for the background job. max_ms 0: no limit. Not on the job thread. */
int savefast_wait(const char *why, uint32_t max_ms) {
    if (!sv_busy || sceKernelGetThreadId() == sv_job_tid)
        return 0;
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    while (sv_busy && (!max_ms || sceKernelGetProcessTimeWide() - t0 < (SceInt64)max_ms * 1000))
        sceKernelDelayThread(2000);
    sceClibPrintf("[save] waited %u ms for the background save (%s)%s\n",
                  (unsigned)((sceKernelGetProcessTimeWide() - t0) / 1000), why, sv_busy ? ", GAVE UP" : "");
    return 1;
}

/* io.c wrappers, before touching a path: save files wait for the job */
void savefast_gate(const char *path, const char *why) {
    if (!sv_busy || !path || sceKernelGetThreadId() == sv_job_tid)
        return;
    if (has_ci(path, "savegames") || ends_with_ci(path, ".sav") || has_ci(path, "savejob"))
        savefast_wait(why, 0);
}

/* the job on the game thread, now (queue full, read-back open failed, no thread) */
static void sv_run_inline(const char *why) {
    sa_job *j = sv_job;
    sv_job = NULL;
    sv_state = SV_PASSDONE; /* the job's removes/renames go to the card, not into a queue */
    snprintf(sv_note, sizeof(sv_note), "written on the game thread (%s)", why);
    sv_job_body(j, 0, why);
}

/* warband.c fopen_warband, while sv_state != SV_IDLE */
FILE *savefast_fopen(const char *name, const char *mode) {
    if (!port_in_save || !name || !mode || !sv_job || sceKernelGetThreadId() != sv_save_tid)
        return NULL;
    char fb[SA_PATH];
    const char *p = fix_path(name, fb, sizeof(fb));
    if (sv_state == SV_ARMED && mode[0] == 'w' && ends_with_ci(p, "/new_game.sav")) {
        FILE *f = NULL;
        if (strlen(p) < SA_PATH) {
            cookie_io_functions_t io = { NULL, cw_write, cw_seek, cw_close };
            f = fopencookie((void *)++sv_gen, "wb", io);
        }
        if (f) {
            setvbuf(f, NULL, _IONBF, 0);
            strcpy(sv_job->tmp, p);
            sv_calls = 0;
            sv_nofast = 0;
            sv_state = SV_CAPT;
            sv_wf = f;
            return f;
        }
        snprintf(sv_note, sizeof(sv_note), "capture not started (%s): engine path",
                 strlen(p) >= SA_PATH ? "path too long" : "fopencookie failed");
        sa_buf_free(&sv_job->buf);
        free(sv_job);
        sv_job = NULL;
        sv_state = SV_PASSDONE;
        return NULL;
    }
    if (sv_state == SV_CLOSED && mode[0] == 'r' && !strcmp(p, sv_job->tmp)) {
        cookie_io_functions_t io = { cr_read, NULL, cr_seek, cr_close };
        FILE *f = fopencookie((void *)sv_gen, "rb", io);
        if (f) {
            sv_rpos = 0;
            sv_rf = f;
            return f;
        }
        sv_run_inline("read-back open"); /* the file is on the card now: the engine opens it */
    }
    return NULL;
}

/* io.c remove_soloader / rename_soloader (fixed paths): 1 = queued for the job (*ret = 0) */
int savefast_queue(int kind, const char *a, const char *b, int *ret) {
    if ((sv_state != SV_CAPT && sv_state != SV_CLOSED) || !port_in_save || !sv_job ||
        sceKernelGetThreadId() != sv_save_tid)
        return 0;
    if (sv_state == SV_CAPT) {
        /* not expected (the engine's 3 calls come after the close): the file goes the engine's way
         * from here (bytes so far to the card, the rest through newlib) and this call runs now */
        sv_go_pass("remove/rename before close");
        return 0;
    }
    if (sv_job->nop >= SA_MAX_OPS || strlen(a) >= SA_PATH || (b && strlen(b) >= SA_PATH)) {
        sv_run_inline("queue full"); /* the file and the calls so far now, then this call as it is */
        return 0;
    }
    sa_op *o = &sv_job->op[sv_job->nop++];
    o->kind = kind;
    strcpy(o->a, a);
    if (b)
        strcpy(o->b, b);
    else
        o->b[0] = 0;
    *ret = 0;
    return 1;
}

/* perfgame.c r3d_hook (game thread, end of a frame): a failed job reports like the engine */
static void *(*sv_str_ctor)(void *s, const char *c);
static void (*sv_str_dtor)(void *s);
static void (*sv_post)(void *wm, const void *str, const int *color, const unsigned char *b);
static void *sv_wm;
static void sv_post_error(void) {
    sv_fail_post = 0;
    if (!sv_str_ctor || !sv_str_dtor || !sv_post || !sv_wm)
        return;
    uint64_t str[0x100 / 8]; /* rglString is 0x90 bytes */
    int color = (int)0xFFFF3333; /* 0x2606f8: the engine's failure colour */
    unsigned char no = 0;
    sv_str_ctor(str, "Error: Unable to save game!!!!!");
    sv_post(sv_wm, str, &color, &no);
    sv_str_dtor(str);
}
void savefast_frame(void) {
    if (sv_fail_post)
        sv_post_error();
}

/* Capture chunks from the spare CDRAM tier first; newlib only while it keeps SV_KEEP free.
 * After a long map session newlib sits near 6 MB free (caches fill it), which sent every autosave
 * back to the 1.3 s engine path; the CDRAM tier still had ~15 MB. */
#define SV_CD_KEEP (4u * 1024 * 1024) /* CDRAM spill free left after the capture (FMOD's cold data) */
static unsigned sv_spare_n, sv_newlib_n;
/* CDRAM the capture may still take: the tier's free at sv_arm minus SV_CD_KEEP. Counted down per
 * chunk, so the floor holds for every chunk without a heap walk (mallinfo) per 256 KB chunk. */
static size_t sv_cd_budget;
static void *sv_chunk_alloc(size_t n) {
    void *p = NULL;
    if (sv_cd_budget >= n) {
        p = warband_spare_alloc(n);
        if (p) {
            sv_cd_budget -= n;
            sv_spare_n++;
            return p;
        }
    }
    gov_head_t h;
    warband_mem_head(&h);
    if (h.nfree < n + SV_KEEP)
        return NULL;
    p = malloc(n);
    if (p)
        sv_newlib_n++;
    return p;
}

/* save_current_game start: may this save be captured? */
static void sv_arm(void) {
    sv_note[0] = 0;
    if (!saveasync_on) {
        snprintf(sv_note, sizeof(sv_note), "off");
        return;
    }
    if (memgov_in_mission) {
        snprintf(sv_note, sizeof(sv_note), "in a mission: engine path");
        return;
    }
    size_t est = sv_last_len ? sv_last_len + sv_last_len / 8 + SA_CHUNK : SV_FIRST;
    if (est > (size_t)SA_MAX_CHUNKS * SA_CHUNK)
        est = (size_t)SA_MAX_CHUNKS * SA_CHUNK;
    gov_head_t h;
    warband_mem_head(&h);
    sv_cd_budget = h.cd_free > SV_CD_KEEP ? h.cd_free - SV_CD_KEEP : 0;
    sa_chunk_alloc = sv_chunk_alloc;
    sa_chunk_free = warband_spare_free;
    sv_spare_n = sv_newlib_n = 0;
    if (h.cd_free < est + SV_CD_KEEP && h.nfree < est + SV_KEEP) {
        snprintf(sv_note, sizeof(sv_note), "newlib free %u KB < %u KB, cdram free %u KB < %u KB: engine path",
                 (unsigned)(h.nfree >> 10), (unsigned)((est + SV_KEEP) >> 10), (unsigned)(h.cd_free >> 10),
                 (unsigned)((est + SV_CD_KEEP) >> 10));
        return;
    }
    sa_job *j = calloc(1, sizeof(*j));
    if (!j || sa_buf_reserve(&j->buf, est)) {
        if (j) {
            sa_buf_free(&j->buf);
            free(j);
        }
        snprintf(sv_note, sizeof(sv_note), "no memory for %u KB: engine path", (unsigned)(est >> 10));
        return;
    }
    sv_job = j;
    sv_save_tid = sceKernelGetThreadId();
    sv_state = SV_ARMED;
}

/* save_current_game returned: hand the bytes to the job. Returns the number of queued calls. */
static int sv_finish(uint32_t game_ms, size_t *kb) {
    int nop = -1;
    *kb = 0;
    if (sv_rf) { /* the engine closes it at 0x2607ac; not reached means an engine path we did not see */
        FILE *f = sv_rf;
        fclose(f);
    }
    switch (sv_state) {
    case SV_CLOSED: {
        sa_job *j = sv_job;
        sv_job = NULL;
        nop = j->nop;
        *kb = j->buf.len >> 10;
        sv_state = SV_IDLE;
        sv_arg.j = j;
        sv_arg.game_ms = game_ms;
        sv_busy = 1;
        __sync_synchronize();
        sv_job_seq++;
        SceUID th = sceKernelCreateThread("saveasync", sv_job_thread, 165, 0x8000, 0, 0, NULL);
        if (th >= 0) {
            sv_job_tid = th;
            __sync_synchronize();
            if (sceKernelStartThread(th, 0, NULL) >= 0)
                break;
            sceKernelDeleteThread(th);
        }
        sv_job_tid = -1;
        sv_busy = 0;
        sv_job = j;
        sv_state = SV_CLOSED;
        sv_run_inline("no thread");
        nop = -1;
        break;
    }
    case SV_CAPT: /* the engine never closed it (not seen in 0x260014): nothing reaches the card */
        snprintf(sv_note, sizeof(sv_note), "capture left open by the engine: nothing written");
        sv_wf = NULL;
        sv_gen++; /* the stale FILE's callbacks do nothing */
        break;
    case SV_ARMED:
        snprintf(sv_note, sizeof(sv_note), "no new_game.sav opened");
        break;
    case SV_PASS:
        snprintf(sv_note, sizeof(sv_note), "fallback file left open by the engine");
        sv_gen++;
        break;
    default:
        break;
    }
    if (sv_job) {
        sa_buf_free(&sv_job->buf);
        free(sv_job);
        sv_job = NULL;
    }
    sv_state = SV_IDLE;
    sv_wf = NULL;
    return nop;
}

static int (*save_orig)(int slot, void *str);
static int save_hook(int slot, void *str) {
    savefast_wait("next save", 0);
    if (sv_fail_post)
        sv_post_error();
    uint32_t t0 = sceKernelGetProcessTimeLow();
    uint32_t v0 = sv_verify_us, vk0 = sv_verify_kb, vn0 = sv_verify_n, vr0 = sv_verify_ram, r0 = sv_rename_us,
             rn0 = sv_rename_n;
    uint32_t w0 = hz_write_b, wu0 = hz_write_us;
    sv_arm();
    port_in_save = 1;
    int r = save_orig(slot, str);
    port_in_save = 0;
    uint32_t us = sceKernelGetProcessTimeLow() - t0;
    size_t kb;
    uint32_t calls = sv_calls;
    int nop = sv_finish(us / 1000, &kb);
    us = sceKernelGetProcessTimeLow() - t0;
    hz_us[HZ_SAVE] += us;
    hz_n[HZ_SAVE]++;
    uint32_t vn = sv_verify_n - vn0;
    char tail[224];
    if (nop >= 0)
        snprintf(tail, sizeof(tail), "; async: %u KB in RAM (%u writes; chunks %u cdram %u newlib), %d removes/renames queued, background job %u started",
                 (unsigned)kb, (unsigned)calls, sv_spare_n, sv_newlib_n, nop, (unsigned)sv_job_seq);
    else
        snprintf(tail, sizeof(tail), "; async %s", sv_note[0] ? sv_note : "off");
    sceClibPrintf("[save] save_current_game slot %d -> %d: %u ms; check %s %u KB in %u ms; card writes %u KB in %u ms; "
                  "renames/removes %u in %u ms%s\n",
                  slot, r, us / 1000,
                  sv_verify_ram != vr0 ? "ram" : vn ? "fast" : savefast_on ? "not reached" : "engine loop (nosavefast)",
                  sv_verify_kb - vk0, (sv_verify_us - v0) / 1000, (hz_write_b - w0) >> 10, (hz_write_us - wu0) / 1000,
                  sv_rename_n - rn0, (sv_rename_us - r0) / 1000, tail);
    return r;
}

/* boot: a journal left by a job that did not finish */
/* newlib, as the engine's own calls: it resolves the engine's "...warband//Savegames/..." paths */
static int sv_io_remove(const char *p) { return remove(p) ? -1 : 0; }
static int sv_io_rename(const char *a, const char *b) { return rename(a, b) ? -1 : 0; }

void savefast_patch(void) {
    {
        sa_env e = { sv_io_remove, sv_io_rename, sv_log, NULL };
        char msg[128];
        int rr = sa_recover(SV_JOURNAL, &e, msg, sizeof(msg));
        if (rr)
            sceClibPrintf("[save] journal from an unfinished background save: %s\n", msg);
    }
    uintptr_t sg = so_symbol(&so_mod, "_Z17save_current_gameiP9rglString");
    static const uint32_t sx[2] = { 0xE92D4FF0, 0xE24DDFFF }; /* push {r4-fp,lr}; sub sp,sp,#1020 */
    save_orig = (void *)(sg ? make_trampoline(sg, (uintptr_t)&save_hook, sx) : 0);
    savefast_on = !port_flag("nosavefast");
    const char *how = "off (nosavefast)";
    if (savefast_on) {
        uintptr_t b = so_mod.text_base;
        static const struct { uint32_t off, w; } chk[] = {
            { 0x260638, 0xE5990268 }, /* ldr r0, [r9, #0x268] */
            { 0x260648, 0xE28DEC01 }, /* add lr, sp, #0x100 */
            { 0x26064c, 0xE3A07000 }, /* mov r7, #0 */
            { 0x260650, 0xE28E405F }, /* add r4, lr, #0x5f */
            { 0x260654, 0xEBF7C234 }, /* bl feof */
            { 0x260658, 0xE5993268 }, /* ldr r3, [r9, #0x268] */
            { 0x260670, 0xEBF7C20C }, /* bl fread */
            { 0x260674, 0xE5D91133 }, /* ldrb r1, [r9, #0x133] */
            { 0x26067c, 0xE0916006 }, /* adds r6, r1, r6 */
            { 0x260688, 0x1AFFFFF1 }, /* bne 0x260654 */
            { 0x26068c, 0xEA000047 }, /* b 0x2607b0 */
            { 0x2607a0, 0xE3530000 }, /* cmp r3, #0 */
            { 0x2607ac, 0xEBF7C48D }, /* bl fclose */
        };
        int ok = sg == b + 0x260014;
        for (unsigned i = 0; ok && i < sizeof(chk) / sizeof(chk[0]); i++)
            ok = *(uint32_t *)(b + chk[i].off) == chk[i].w;
        if (ok) {
            sv_ret = b + 0x2607a0;
            uint32_t jmp[2] = { 0xE51FF004, (uint32_t)(uintptr_t)&sv_stub }; /* ldr pc, [pc, #-4]; .word */
            kuKernelCpuUnrestrictedMemcpy((void *)(b + 0x260648), jmp, sizeof(jmp));
            how = "on (block read, same sum)";
        } else {
            savefast_on = 0;
            how = "OFF (verify loop site mismatch)";
        }
    }
    /* the calls the background save stands in for, as disassembled */
    const char *async = "off (nosaveasync)";
    if (!savefast_on || !save_orig)
        async = "OFF (needs savefast)";
    else if (!port_flag("nosaveasync")) {
        uintptr_t b = so_mod.text_base;
        static const struct { uint32_t off, w; } chk[] = {
            { 0x260280, 0xEBF7C533 }, /* bl fopen (new_game.sav, "wb") */
            { 0x260550, 0xEBF7C524 }, /* bl fclose */
            { 0x2607e8, 0x1A000063 }, /* bne 0x26097c: sum mismatch -> error, no renames */
            { 0x2608ac, 0xEBF7C43B }, /* bl remove (last_savegame_backup.sav) */
            { 0x2608d8, 0xEBF7C508 }, /* bl rename (sgNN.sav -> backup) */
            { 0x2608fc, 0xEBF7C4FF }, /* bl rename (new_game.sav -> sgNN.sav) */
            { 0x260910, 0x1AFFFF6B }, /* bne 0x2606c4: rename failed -> error */
            { 0x263514, 0xEBF7B87C }, /* auto_flush << int: bl fwrite */
            { 0x263480, 0xEBF7B6E5 }, /* auto_flush << uchar: bl fputc */
        };
        int ok = 1;
        for (unsigned i = 0; ok && i < sizeof(chk) / sizeof(chk[0]); i++)
            ok = *(uint32_t *)(b + chk[i].off) == chk[i].w;
        sv_str_ctor = (void *)so_symbol(&so_mod, "_ZN9rglStringC1EPKc");
        sv_str_dtor = (void *)so_symbol(&so_mod, "_ZN9rglStringD1Ev");
        sv_post = (void *)so_symbol(&so_mod, "_ZN17rglWindow_manager17post_message_lineERK9rglStringRKiRKb");
        sv_wm = (void *)so_symbol(&so_mod, "rgl_window_manager");
        saveasync_on = ok;
        async = ok ? (sv_post && sv_wm ? "ON (RAM capture, background write + verify + journal)"
                                       : "ON (no error line: post_message_line not found)")
                   : "OFF (save site mismatch)";
    }
    sceClibPrintf("[save] timing hook %s, read-back check %s, backup copy %s, async save %s\n", save_orig ? "on" : "OFF",
                  how, savefast_on ? "on a thread (with savebak)" : "on the game thread (with savebak)", async);
}
