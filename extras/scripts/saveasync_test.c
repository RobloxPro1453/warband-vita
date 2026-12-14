/*
 * Host test of source/saveasync.c (saveasync_test.sh): the RAM capture buffer, the read-back
 * check value, the background job and the boot recovery, against files in a temp folder.
 *
 *  1. buffer: random writes (1..9000 bytes, values of 1/4/8 bytes, rare seeks) == reference bytes
 *  2. check value: for many random contents (0 bytes, 1-3 bytes, chunk edges, 3.8 MB) the value from
 *     RAM == the engine's byte loop (feof + fread 1 byte, as 0x260648) on the written file == the
 *     block-read sv_verify_sum; the engine's byte is left the same way
 *  3. job: old slot, old backup, new bytes; the engine's 3 calls -> slot = new, backup = old slot
 *  4. power cut at every step (inside the file write too), then boot recovery: the slot holds the
 *     old or the new save complete; after the journal step always the new one; no journal left
 *  5. a journal cut short at every length: removed, files untouched
 *  6. write/verify failures: one bad try -> second try OK; two bad tries -> no remove/rename at all
 *  7. (review) journal checks the bytes: a journal whose new_game.sav has the right size but other
 *     bytes renames nothing (slot kept; a missing slot gets the backup back); a slot that already
 *     holds the new bytes keeps the backup; the job's hash is the FNV-1a of the new bytes
 */
#define _GNU_SOURCE 1
#include <dirent.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "saveasync.h"

static unsigned fails, checks;
#define CHECK(c, ...)                                   \
    do {                                                \
        checks++;                                       \
        if (!(c)) {                                     \
            fails++;                                    \
            printf("FAIL %s:%d: ", __FILE__, __LINE__); \
            printf(__VA_ARGS__);                        \
            printf("\n");                               \
        }                                               \
    } while (0)

static uint64_t rng = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(void) {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (uint32_t)(rng >> 16);
}
static void fill(uint8_t *p, size_t n, int mode) {
    for (size_t i = 0; i < n; i++)
        p[i] = mode == 0 ? (uint8_t)rnd() : mode == 1 ? 0xff : (rnd() & 7) ? 0 : (uint8_t)rnd();
}

static char dir[128];
static void path(char *out, const char *name) { snprintf(out, 200, "%.128s/%.60s", dir, name); }

static int write_whole(const char *p, const uint8_t *b, size_t n) {
    FILE *f = fopen(p, "wb");
    if (!f)
        return -1;
    size_t w = n ? fwrite(b, 1, n, f) : 0;
    return fclose(f) == 0 && w == n ? 0 : -1;
}
static uint8_t *read_whole(const char *p, size_t *n) {
    FILE *f = fopen(p, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long l = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(l ? (size_t)l : 1);
    *n = fread(b, 1, (size_t)l, f);
    fclose(f);
    return b;
}
static int same_file(const char *p, const uint8_t *b, size_t n) {
    size_t m;
    uint8_t *x = read_whole(p, &m);
    int r = x && m == n && !memcmp(x, b, n);
    free(x);
    return r;
}
static uint32_t fnv(const uint8_t *p, size_t n) {
    uint32_t h = 2166136261u;
    while (n--) {
        h ^= *p++;
        h *= 16777619u;
    }
    return h;
}
static int exists(const char *p) {
    struct stat st;
    return stat(p, &st) == 0;
}

/* the engine's loop at 0x260648 on a file */
static uint64_t engine_loop(const char *p, uint8_t *byte) {
    FILE *f = fopen(p, "rb");
    uint64_t s = 0;
    while (!feof(f)) {
        size_t got = fread(byte, 1, 1, f); /* the engine ignores it: 0 at the end, byte unchanged */
        (void)got;
        s += *byte;
    }
    fclose(f);
    return s;
}
/* savefast.c sv_verify_sum (block reads) */
static uint64_t c37_sum(const char *p, uint8_t *buf) {
    FILE *f = fopen(p, "rb");
    uint64_t s = 0;
    if (!feof(f)) {
        size_t bs = 128 * 1024;
        uint8_t *b = malloc(bs);
        uint8_t last = *buf;
        for (;;) {
            size_t n = fread(b, 1, bs, f);
            for (size_t i = 0; i < n; i++)
                s += b[i];
            if (n)
                last = b[n - 1];
            if (n < bs)
                break;
        }
        s += last;
        *buf = last;
        free(b);
    }
    fclose(f);
    return s;
}

/* ---- 1. buffer ---- */
static void test_buffer(void) {
    for (int round = 0; round < 40; round++) {
        size_t cap = 3 * 1024 * 1024;
        uint8_t *ref = calloc(1, cap);
        size_t len = 0, pos = 0;
        sa_buf b;
        memset(&b, 0, sizeof(b));
        uint8_t tmp[9000];
        while (len < cap - 20000) {
            uint32_t k = rnd() % 100;
            if (k < 2 && len) { /* rare seek */
                size_t np = rnd() % (len + 1);
                size_t got;
                CHECK(!sa_buf_seek(&b, (long)np, SEEK_SET, &got) && got == np, "seek");
                pos = np;
                continue;
            }
            size_t n = k < 40 ? 4 : k < 60 ? 1 : k < 70 ? 8 : 1 + rnd() % 9000;
            fill(tmp, n, 0);
            CHECK(!sa_buf_write(&b, tmp, n), "write");
            memcpy(ref + pos, tmp, n);
            pos += n;
            if (pos > len)
                len = pos;
        }
        CHECK(b.len == len && b.pos == pos, "len %zu/%zu pos %zu/%zu", b.len, len, b.pos, pos);
        uint8_t *back = malloc(len);
        size_t off = 0;
        while (off < len) {
            size_t n = 1 + rnd() % 300000;
            off += sa_buf_read(&b, off, back + off, n);
        }
        CHECK(!memcmp(back, ref, len), "content");
        CHECK(sa_buf_read(&b, len, back, 10) == 0, "read past the end");
        size_t got;
        CHECK(sa_buf_seek(&b, 1, SEEK_END, &got) == -1, "seek past the end refused");
        free(back);
        free(ref);
        sa_buf_free(&b);
    }
}

/* ---- 2. check value ---- */
static void test_sum(void) {
    char p[200];
    path(p, "sum.bin");
    size_t sizes[200];
    int ns = 0;
    size_t fixed[] = { 0, 1, 2, 3, 4, 5, 7, 255, 256, 257, SA_CHUNK - 1, SA_CHUNK, SA_CHUNK + 1, 2 * SA_CHUNK + 3,
                       128 * 1024, 128 * 1024 + 1, 3842 * 1024, 3842 * 1024 + 3 };
    for (size_t i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++)
        sizes[ns++] = fixed[i];
    while (ns < 200)
        sizes[ns++] = rnd() % (900 * 1024);
    for (int i = 0; i < ns; i++) {
        size_t n = sizes[i];
        uint8_t *d = malloc(n ? n : 1);
        fill(d, n, i % 3);
        if (n && (i & 1))
            d[n - 1] = (uint8_t)(1 + rnd() % 255); /* a nonzero last byte (counted twice) */
        sa_buf b;
        memset(&b, 0, sizeof(b));
        /* in pieces, as the engine's fwrites */
        size_t off = 0;
        while (off < n) {
            size_t k = 1 + rnd() % 64;
            if (k > n - off)
                k = n - off;
            sa_buf_write(&b, d + off, k);
            off += k;
        }
        if (n > 16 && (n & 1)) { /* an overwrite turns the kept sum off; the check reads the chunks */
            size_t at = rnd() % (n - 8);
            for (int i = 0; i < 8; i++)
                d[at + i] = (uint8_t)rnd();
            size_t np;
            sa_buf_seek(&b, (long)at, SEEK_SET, &np);
            sa_buf_write(&b, d + at, 8);
            sa_buf_seek(&b, 0, SEEK_END, &np);
            CHECK(b.sum_bad == 1, "size %zu: overwrite not seen", n);
        }
        write_whole(p, d, n);
        uint8_t stack = (uint8_t)rnd();
        uint8_t b1 = stack, b2 = stack, b3 = stack;
        uint64_t ram = sa_buf_check_sum(&b, &b1);
        uint64_t eng = engine_loop(p, &b2);
        uint64_t c37 = c37_sum(p, &b3);
        CHECK(ram == eng && eng == c37, "size %zu: ram %llu engine %llu c37 %llu", n, (unsigned long long)ram,
              (unsigned long long)eng, (unsigned long long)c37);
        CHECK(b1 == b2 && b2 == b3, "size %zu: byte %u %u %u", n, b1, b2, b3);
        sa_buf_free(&b);
        free(d);
    }
    unlink(p);
}

/* ---- 3-6. job and recovery ---- */
static int cut_at, cut_n, corrupt_tries;
static char cut_step[32];
static char tmpp[200], slotp[200], bakp[200], jp[200];
static int cut_hook(const char *step) {
    if (corrupt_tries && !strcmp(step, "write:closed")) {
        corrupt_tries--;
        FILE *f = fopen(tmpp, "r+b");
        fseek(f, 1000, SEEK_SET);
        int c = fgetc(f);
        fseek(f, 1000, SEEK_SET);
        fputc(c ^ 0x5a, f);
        fclose(f);
    }
    if (++cut_n == cut_at) {
        snprintf(cut_step, sizeof(cut_step), "%s", step);
        return 1;
    }
    return 0;
}
static int h_remove(const char *p) { return unlink(p); }
static int fail_tmp_rename, fail_once;
static int h_rename(const char *a, const char *b) {
    if (fail_tmp_rename && !strcmp(a, tmpp)) {
        if (fail_once)
            fail_tmp_rename = 0;
        return -1;
    }
    /* vitasdk newlib _rename_r (what rename_soloader and the boot recovery call): sceIoRemove(to)
     * first, unconditionally (even when `from` is missing), then sceIoRename */
    unlink(b);
    return rename(a, b);
}
static void h_log(const char *fmt, ...) {
    (void)fmt;
}
static const sa_env env = { h_remove, h_rename, h_log, cut_hook };

static void clean(void) {
    unlink(tmpp);
    unlink(slotp);
    unlink(bakp);
    unlink(jp);
}

static sa_job *make_job(const uint8_t *nw, size_t n) {
    sa_job *j = calloc(1, sizeof(*j));
    sa_buf_write(&j->buf, nw, n);
    snprintf(j->tmp, sizeof(j->tmp), "%s", tmpp);
    j->op[0].kind = SA_OP_REMOVE;
    snprintf(j->op[0].a, SA_PATH, "%s", bakp);
    j->op[1].kind = SA_OP_RENAME;
    snprintf(j->op[1].a, SA_PATH, "%s", slotp);
    snprintf(j->op[1].b, SA_PATH, "%s", bakp);
    j->op[2].kind = SA_OP_RENAME;
    snprintf(j->op[2].a, SA_PATH, "%s", tmpp);
    snprintf(j->op[2].b, SA_PATH, "%s", slotp);
    j->nop = 3;
    return j;
}
static void free_job(sa_job *j) {
    sa_buf_free(&j->buf);
    free(j);
}

static void test_job(void) {
    path(tmpp, "new_game.sav");
    path(slotp, "sg00.sav");
    path(bakp, "last_savegame_backup.sav");
    path(jp, "savejob.txt");
    size_t on = 3300 * 1024 + 17, nn = 3842 * 1024 + 5, bn = 1000;
    uint8_t *old = malloc(on), *nw = malloc(nn), *older = malloc(bn);
    fill(old, on, 0);
    fill(nw, nn, 0);
    fill(older, bn, 0);

    /* 3. normal run */
    clean();
    write_whole(slotp, old, on);
    write_whole(bakp, older, bn);
    cut_at = -1;
    cut_n = 0;
    sa_job *j = make_job(nw, nn);
    int r = sa_job_run(j, &env, jp);
    CHECK(r == 0 && j->tries == 1 && j->ops_run == 3, "normal run r %d tries %d ops %d", r, j->tries, j->ops_run);
    CHECK(j->hash == fnv(nw, nn), "job hash %08x, expected %08x", j->hash, fnv(nw, nn));
    CHECK(same_file(slotp, nw, nn), "slot = new");
    CHECK(same_file(bakp, old, on), "backup = old slot");
    CHECK(!exists(tmpp) && !exists(jp), "no tmp, no journal");
    int steps = cut_n;
    free_job(j);
    printf("job: %d cut points per run\n", steps);

    /* 4. power cut at every step, then boot recovery */
    for (int k = 1; k <= steps; k++) {
        clean();
        write_whole(slotp, old, on);
        write_whole(bakp, older, bn);
        cut_at = k;
        cut_n = 0;
        j = make_job(nw, nn);
        r = sa_job_run(j, &env, jp);
        CHECK(r == -3, "cut %d: r %d", k, r);
        int after_journal = exists(jp);
        /* before recovery: some complete copy of the old or the new save exists */
        int any = same_file(slotp, old, on) || same_file(slotp, nw, nn) || same_file(bakp, old, on) ||
                  same_file(tmpp, nw, nn);
        CHECK(any, "cut %d (%s): no complete copy before recovery", k, cut_step);
        char msg[128];
        cut_at = -1;
        int rr = sa_recover(jp, &env, msg, sizeof(msg));
        int is_old = same_file(slotp, old, on), is_new = same_file(slotp, nw, nn);
        CHECK(is_old || is_new, "cut %d (%s): slot neither old nor new after recovery (%s)", k, cut_step, msg);
        if (after_journal)
            CHECK(is_new, "cut %d (%s): journal written but slot not new (%s)", k, cut_step, msg);
        CHECK(!exists(jp), "cut %d: journal left", k);
        printf("  cut %2d at %-12s journal %d -> slot %s%s%s\n", k, cut_step, after_journal,
               is_new ? "new" : is_old ? "old" : "BAD", rr ? ": " : "", rr ? msg : "");
        free_job(j);
    }

    /* 4b. power cut after each step, then a second cut during the recovery's own renames is not
     * modelled (recovery runs at boot before the game); recovery run twice is harmless: */
    clean();
    write_whole(slotp, old, on);
    write_whole(bakp, older, bn);
    cut_at = steps - 1; /* inside the renames */
    cut_n = 0;
    j = make_job(nw, nn);
    sa_job_run(j, &env, jp);
    char msg[128];
    cut_at = -1;
    sa_recover(jp, &env, msg, sizeof(msg));
    CHECK(sa_recover(jp, &env, msg, sizeof(msg)) == 0, "second recovery finds no journal");
    CHECK(same_file(slotp, nw, nn), "slot new after the repeat");
    free_job(j);

    /* 5. a journal cut short at every length: removed, nothing renamed */
    clean();
    write_whole(slotp, old, on);
    write_whole(bakp, older, bn);
    write_whole(tmpp, nw, nn);
    char full[2048];
    int fl = snprintf(full, sizeof(full), "C42 savejob 2\ntmp %s\nslot %s\nbak %s\nsize %u\nhash %08x\nslotwas 1\nend\n",
                      tmpp, slotp, bakp, (unsigned)nn, (unsigned)fnv(nw, nn));
    int bad_ok = 1;
    for (int l = 0; l < fl; l++) {
        write_whole(jp, (const uint8_t *)full, (size_t)l);
        int rr = sa_recover(jp, &env, msg, sizeof(msg));
        if (rr != -1 || exists(jp) || !same_file(slotp, old, on) || !same_file(tmpp, nw, nn) ||
            !same_file(bakp, older, bn))
            bad_ok = 0;
    }
    CHECK(bad_ok, "short journals");
    /* the full journal completes the save */
    write_whole(jp, (const uint8_t *)full, (size_t)fl);
    CHECK(sa_recover(jp, &env, msg, sizeof(msg)) == 1 && same_file(slotp, nw, nn) && same_file(bakp, old, on),
          "full journal: %s", msg);

    /* 6a. one bad try: the second writes it again */
    clean();
    write_whole(slotp, old, on);
    write_whole(bakp, older, bn);
    corrupt_tries = 1;
    cut_at = -1;
    j = make_job(nw, nn);
    r = sa_job_run(j, &env, jp);
    CHECK(r == 0 && j->tries == 2 && same_file(slotp, nw, nn), "one bad try: r %d tries %d", r, j->tries);
    free_job(j);
    /* 6b. two bad tries: nothing removed or renamed */
    clean();
    write_whole(slotp, old, on);
    write_whole(bakp, older, bn);
    corrupt_tries = 2;
    j = make_job(nw, nn);
    r = sa_job_run(j, &env, jp);
    CHECK(r == -1 && j->ops_run == 0, "two bad tries: r %d ops %d (%s)", r, j->ops_run, j->err);
    CHECK(same_file(slotp, old, on) && same_file(bakp, older, bn) && !exists(jp), "two bad tries: files untouched");
    free_job(j);
    corrupt_tries = 0;
    /* 6c. the file cannot be created: nothing removed or renamed */
    clean();
    write_whole(slotp, old, on);
    write_whole(bakp, older, bn);
    j = make_job(nw, nn);
    snprintf(j->tmp, sizeof(j->tmp), "%.200s/no_such_dir/new_game.sav", dir);
    snprintf(j->op[2].a, SA_PATH, "%s", j->tmp);
    r = sa_job_run(j, &env, jp);
    CHECK(r == -1 && j->ops_run == 0 && same_file(slotp, old, on) && same_file(bakp, older, bn),
          "create fails: r %d ops %d (%s)", r, j->ops_run, j->err);
    free_job(j);
    /* 6d. the engine's last rename fails: -2 (the engine's error line), backup holds the old slot */
    clean();
    write_whole(slotp, old, on);
    write_whole(bakp, older, bn);
    fail_tmp_rename = 1;
    j = make_job(nw, nn);
    r = sa_job_run(j, &env, jp);
    fail_tmp_rename = 0;
    /* review: the old save is put back into the slot (the engine would leave the slot missing) */
    CHECK(r == -2 && same_file(slotp, old, on) && !exists(bakp) && same_file(tmpp, nw, nn) && !exists(jp),
          "last rename fails: r %d", r);
    free_job(j);
    /* 6e. the last rename fails once: the second try in the job completes the save */
    clean();
    write_whole(slotp, old, on);
    write_whole(bakp, older, bn);
    fail_tmp_rename = 1;
    fail_once = 1;
    j = make_job(nw, nn);
    r = sa_job_run(j, &env, jp);
    fail_tmp_rename = fail_once = 0;
    CHECK(r == 0 && same_file(slotp, nw, nn) && same_file(bakp, old, on) && !exists(tmpp) && !exists(jp),
          "last rename fails once: r %d", r);
    free_job(j);
    /* 6f. a new slot and the last rename fails twice: the shared backup is not moved into it */
    clean();
    write_whole(bakp, older, bn);
    fail_tmp_rename = 1;
    j = make_job(nw, nn);
    r = sa_job_run(j, &env, jp);
    fail_tmp_rename = 0;
    CHECK(r == -2 && !exists(slotp) && !exists(bakp) && same_file(tmpp, nw, nn), "new slot, last rename fails: r %d", r);
    free_job(j);

    /* 7a. stale journal: new_game.sav has the journal's size but other bytes (an engine-path save
     * cut later, a journal that could not be removed): nothing renamed, slot and backup kept */
    uint8_t *other = malloc(nn);
    memcpy(other, nw, nn);
    other[nn / 2] ^= 0x01;
    clean();
    write_whole(slotp, old, on);
    write_whole(bakp, older, bn);
    write_whole(tmpp, other, nn);
    write_whole(jp, (const uint8_t *)full, (size_t)fl);
    int rr7 = sa_recover(jp, &env, msg, sizeof(msg));
    CHECK(rr7 == 1 && same_file(slotp, old, on) && same_file(bakp, older, bn) && same_file(tmpp, other, nn) &&
              !exists(jp),
          "stale journal, same size other bytes: %s", msg);
    /* 7b. the same with the slot missing (cut between the engine's own two renames): backup back */
    clean();
    write_whole(bakp, old, on);
    write_whole(tmpp, other, nn);
    write_whole(jp, (const uint8_t *)full, (size_t)fl);
    rr7 = sa_recover(jp, &env, msg, sizeof(msg));
    CHECK(rr7 == 1 && same_file(slotp, old, on) && !exists(jp), "stale journal, slot missing: %s", msg);
    /* 7c. new_game.sav shorter than the journal says: nothing renamed */
    clean();
    write_whole(slotp, old, on);
    write_whole(bakp, older, bn);
    write_whole(tmpp, nw, nn - 1);
    write_whole(jp, (const uint8_t *)full, (size_t)fl);
    rr7 = sa_recover(jp, &env, msg, sizeof(msg));
    CHECK(rr7 == 1 && same_file(slotp, old, on) && same_file(bakp, older, bn), "short tmp: %s", msg);
    /* 7d. the slot already holds the new bytes and new_game.sav is still there (a torn last rename):
     * the backup (the old slot) is not removed */
    clean();
    write_whole(slotp, nw, nn);
    write_whole(bakp, old, on);
    write_whole(tmpp, nw, nn);
    write_whole(jp, (const uint8_t *)full, (size_t)fl);
    rr7 = sa_recover(jp, &env, msg, sizeof(msg));
    CHECK(rr7 == 1 && same_file(slotp, nw, nn) && same_file(bakp, old, on) && !exists(jp), "slot already new: %s",
          msg);
    /* 7e. a bad hash field: unreadable journal, files untouched */
    clean();
    write_whole(slotp, old, on);
    write_whole(bakp, older, bn);
    write_whole(tmpp, nw, nn);
    {
        char badj[2048];
        int bl = snprintf(badj, sizeof(badj),
                          "C42 savejob 2\ntmp %s\nslot %s\nbak %s\nsize %u\nhash 12x45678\nslotwas 1\nend\n", tmpp, slotp,
                          bakp, (unsigned)nn);
        write_whole(jp, (const uint8_t *)badj, (size_t)bl);
    }
    rr7 = sa_recover(jp, &env, msg, sizeof(msg));
    CHECK(rr7 == -1 && same_file(slotp, old, on) && same_file(bakp, older, bn) && same_file(tmpp, nw, nn) &&
              !exists(jp),
          "bad hash field: %d %s", rr7, msg);
    /* 7f. old journal format (before the review): unreadable, files untouched */
    clean();
    write_whole(slotp, old, on);
    write_whole(bakp, older, bn);
    write_whole(tmpp, nw, nn);
    {
        char oldj[2048];
        int ol = snprintf(oldj, sizeof(oldj), "C42 savejob 1\ntmp %s\nslot %s\nbak %s\nsize %u\nend\n", tmpp, slotp,
                          bakp, (unsigned)nn);
        write_whole(jp, (const uint8_t *)oldj, (size_t)ol);
    }
    rr7 = sa_recover(jp, &env, msg, sizeof(msg));
    CHECK(rr7 == -1 && same_file(slotp, old, on) && same_file(tmpp, nw, nn), "old journal format: %d %s", rr7, msg);
    /* 7g. a new slot (it did not exist when the job wrote the journal), new_game.sav damaged after
     * the journal: the shared backup (another slot's old save) is not moved into it */
    clean();
    write_whole(bakp, older, bn);
    write_whole(tmpp, other, nn);
    {
        char nj[2048];
        int nl = snprintf(nj, sizeof(nj), "C42 savejob 2\ntmp %s\nslot %s\nbak %s\nsize %u\nhash %08x\nslotwas 0\nend\n",
                          tmpp, slotp, bakp, (unsigned)nn, (unsigned)fnv(nw, nn));
        write_whole(jp, (const uint8_t *)nj, (size_t)nl);
    }
    rr7 = sa_recover(jp, &env, msg, sizeof(msg));
    CHECK(rr7 == 1 && !exists(slotp) && same_file(bakp, older, bn) && !exists(jp), "new slot, bad tmp: %s", msg);
    /* 7h. a new slot through the job: power cut at every step after the journal -> slot = new */
    for (int k = 19; k <= steps; k++) {
        clean();
        write_whole(bakp, older, bn);
        cut_at = k;
        cut_n = 0;
        j = make_job(nw, nn);
        r = sa_job_run(j, &env, jp);
        cut_at = -1;
        int had_j = exists(jp);
        sa_recover(jp, &env, msg, sizeof(msg));
        CHECK(r == -3 && (!had_j || same_file(slotp, nw, nn)) && !exists(jp), "new slot cut %d: %s", k, msg);
        free_job(j);
    }
    free(other);
    clean();
    free(old);
    free(nw);
    free(older);
}

int main(int argc, char **argv) {
    if (argc > 1 && strlen(argv[1]) >= sizeof(dir)) {
        printf("work dir path too long\n");
        return 2;
    }
    snprintf(dir, sizeof(dir), "%s", argc > 1 ? argv[1] : "/tmp/saveasync_test");
    mkdir(dir, 0755);
    test_buffer();
    printf("buffer: done\n");
    test_sum();
    printf("check value: done\n");
    test_job();
    printf("%u checks, %u failed: %s\n", checks, fails, fails ? "FAIL" : "ALL OK");
    return fails ? 1 : 0;
}
