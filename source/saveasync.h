#ifndef WARBAND_SAVEASYNC_H
#define WARBAND_SAVEASYNC_H
/* saveasync.c: the save file captured in RAM, written to the card by a background job.
 * The core (buffer, check sum, job, boot recovery) builds on the host too (-DSA_HOST,
 * extras/scripts/saveasync_test.sh); the engine glue is in savefast.c. */
#include <stddef.h>
#include <stdint.h>

#define SA_CHUNK      (256u * 1024u)
#define SA_MAX_CHUNKS 64 /* 16 MB; a bigger save goes through the engine's own file path */
#define SA_PATH       256
#define SA_MAX_OPS    8

typedef struct {
    uint8_t *chunk[SA_MAX_CHUNKS];
    unsigned n;  /* chunks allocated */
    size_t len;  /* file length */
    size_t pos;  /* write position */
    uint64_t sum; /* byte sum of an append-only file, kept while writing */
    int sum_bad;  /* a write went over earlier bytes; the check reads the chunks */
} sa_buf;

/* where the chunks come from. Default malloc/free; the engine glue (savefast.c) routes them
 * to the spare CDRAM tier so a save never needs newlib room after a long session. */
extern void *(*sa_chunk_alloc)(size_t n);
extern void (*sa_chunk_free)(void *p);

int sa_buf_reserve(sa_buf *b, size_t bytes);           /* 0: the chunks cover this many bytes */
int sa_buf_write(sa_buf *b, const void *p, size_t n);  /* 0 ok; -1 no memory, nothing written */
int sa_buf_seek(sa_buf *b, long off, int whence, size_t *out); /* 0 ok, -1 out of range */
size_t sa_buf_read(const sa_buf *b, size_t off, void *dst, size_t n);
/* The value of save_current_game's read-back loop (0x260648) on a file holding exactly these bytes:
 * every byte, plus the last byte once more (the fread that hits the end leaves it in the engine's
 * byte); an empty file gives the engine's byte as it was. *byte is left as the loop leaves it. */
uint64_t sa_buf_check_sum(const sa_buf *b, uint8_t *byte);
void sa_buf_free(sa_buf *b);

enum { SA_OP_REMOVE = 1, SA_OP_RENAME = 2 };
typedef struct {
    int kind;
    char a[SA_PATH], b[SA_PATH];
} sa_op;

typedef struct {
    int (*remove)(const char *path);
    int (*rename)(const char *from, const char *to);
    void (*log)(const char *fmt, ...);
    int (*cut)(const char *step); /* host tests: nonzero = the power goes off here */
} sa_env;

typedef struct {
    sa_buf buf;
    char tmp[SA_PATH]; /* the engine's new_game.sav */
    sa_op op[SA_MAX_OPS];
    int nop;
    /* results */
    int tries, ops_run, final_rename_failed;
    uint32_t hash; /* FNV-1a of the verified file (journal) */
    uint32_t write_us, verify_us, ops_us, total_us;
    char err[96];
} sa_job;

/* Write job->buf to job->tmp (create, write, sync, close), read it back and compare, up to two
 * tries; only then write the journal, run the queued removes/renames in order, remove the journal.
 * 0: done; -1: the file could not be written or verified (no remove/rename was run: the old save
 * is untouched); -2: written, but the engine's last rename (new_game.sav -> slot) failed;
 * -3: host test power cut. */
int sa_job_run(sa_job *j, const sa_env *e, const char *journal);

/* Boot: finish or undo what a job left (power cut or crash between its journal and its end).
 * Renames new_game.sav into the slot only if it holds exactly the journal's bytes (size + FNV-1a);
 * otherwise only puts the backup back into a missing slot.
 * 0: no journal; 1: journal handled (msg says what was done); -1: unreadable journal removed. */
int sa_recover(const char *journal, const sa_env *e, char *msg, size_t msgn);

/* Card helpers (host: POSIX). */
long long sa_file_size(const char *path); /* -1: missing */

#ifndef SA_HOST
/* savefast.c glue (Vita) */
#include <stdio.h>
extern volatile int sv_state;      /* nonzero only inside save_current_game with a capture armed */
extern FILE *volatile sv_wf;       /* the capture FILE */
FILE *savefast_fopen(const char *name, const char *mode);           /* warband.c fopen_warband */
size_t savefast_fwrite(const void *p, size_t sz, size_t n, FILE *f); /* warband.c fwrite_warband */
int savefast_fputc(int c, FILE *f);                                  /* warband.c fputc_warband */
int savefast_queue(int kind, const char *a, const char *b, int *ret); /* io.c remove/rename */
void savefast_gate(const char *path, const char *why);              /* io.c: save paths wait for the job */
int savefast_wait(const char *why, uint32_t max_ms);                /* 0 ms: no limit */
void savefast_frame(void);                                          /* perfgame.c, end of a game frame */
#endif
#endif
