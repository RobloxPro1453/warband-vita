/*
 * saveasync.c - core of the background autosave (savefast.c has the engine glue).
 *
 * save_current_game (0x260014) streams the whole save through one FILE (new_game.sav, "wb",
 * rglOutput_binary_file_stream_auto_flush: one fwrite per value, fputc per byte), reads the file
 * back and sums it (0x260648), then removes last_savegame_backup.sav, renames sgNN.sav to it and
 * new_game.sav to sgNN.sav. Here the stream goes into RAM chunks (sa_buf), the read-back sum is
 * computed from them (sa_buf_check_sum, the loop's exact value), the engine's removes/renames are
 * queued, and a background job (sa_job_run) does what the engine would have done on the card, in
 * the same order, after the file is complete and verified:
 *
 *   1. new_game.sav: create, write all bytes, sync, close; open again, read back, compare.
 *      Two tries. On failure nothing else happens: sgNN.sav and the backup stay as they were.
 *   2. journal (ux0:data/warband/savejob.txt): tmp, slot, backup paths, size and FNV-1a of the bytes.
 *   3. the queued removes/renames, in the engine's order.
 *   4. journal removed.
 *
 * A power cut or crash before 2 leaves the old save (new_game.sav may be partial; the engine
 * overwrites it at the next save). Between 2 and 4, sa_recover at the next boot completes the
 * renames (new_game.sav still holds the journal's bytes: size and hash checked again) or, if not and
 * the slot is missing, puts the backup back. The engine's own sequence has the same window between its two
 * renames (no slot file, the save only in last_savegame_backup.sav) and nothing repairs it.
 *
 * Host build: -DSA_HOST (POSIX files), extras/scripts/saveasync_test.sh.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "saveasync.h"

/* File calls: newlib (POSIX) on the Vita as on the host. The engine's save paths look like
 * "ux0:data/warband//Savegames/Native/sg00.sav" (double slash, Vita3K log); newlib resolves them
 * (__realpath) before sceIo, exactly as the engine's own fopen/rename/remove do. Raw sceIo
 * calls on those strings were never tried on the device (review fix). */
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
typedef int sa_fd;
int fsync(int fd);
static sa_fd p_open_w(const char *p) { return open(p, O_WRONLY | O_CREAT | O_TRUNC, 0666); }
static sa_fd p_open_r(const char *p) { return open(p, O_RDONLY); }
static long p_write(sa_fd f, const void *b, size_t n) { return (long)write(f, b, n); }
static long p_read(sa_fd f, void *b, size_t n) { return (long)read(f, b, n); }
static int p_close(sa_fd f) { return close(f); }
static int p_sync(sa_fd f) { return fsync(f); }
static int p_remove(const char *p) { return unlink(p); }
long long sa_file_size(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 ? (long long)st.st_size : -1;
}
#ifdef SA_HOST
#include <time.h>
static uint32_t p_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000000ull + ts.tv_nsec / 1000);
}
#else
#include <psp2/kernel/processmgr.h>
static uint32_t p_now_us(void) { return sceKernelGetProcessTimeLow(); }
#endif

/* FNV-1a 32 of the file content: the journal names the exact bytes it vouches for, so boot
 * recovery never renames a file that only has the right size (a journal left behind, an engine
 * save cut later). */
#define SA_FNV0 2166136261u
static uint32_t sa_fnv(uint32_t h, const uint8_t *p, size_t n) {
    while (n--) {
        h ^= *p++;
        h *= 16777619u;
    }
    return h;
}

/* ---- the buffer ---------------------------------------------------------------------------- */

static void *sa_malloc(size_t n) {
    return malloc(n);
}
static void sa_free(void *p) {
    free(p);
}
void *(*sa_chunk_alloc)(size_t n) = sa_malloc;
void (*sa_chunk_free)(void *p) = sa_free;

int sa_buf_reserve(sa_buf *b, size_t bytes) {
    while ((size_t)b->n * SA_CHUNK < bytes) {
        if (b->n >= SA_MAX_CHUNKS)
            return -1;
        uint8_t *c = sa_chunk_alloc(SA_CHUNK);
        if (!c)
            return -1;
        b->chunk[b->n++] = c;
    }
    return 0;
}

int sa_buf_write(sa_buf *b, const void *p, size_t n) {
    size_t co = b->pos % SA_CHUNK;
    if (b->pos < b->len)
        b->sum_bad = 1;
    else
        for (size_t i = 0; i < n; i++)
            b->sum += ((const uint8_t *)p)[i];
    if (n <= SA_CHUNK - co && b->pos / SA_CHUNK < b->n) { /* the usual 1-8 bytes, inside one chunk */
        memcpy(b->chunk[b->pos / SA_CHUNK] + co, p, n);
        b->pos += n;
        if (b->pos > b->len)
            b->len = b->pos;
        return 0;
    }
    if (!n)
        return 0;
    if (b->pos + n < b->pos || sa_buf_reserve(b, b->pos + n)) {
        b->sum_bad = 1; /* the bytes were counted but not written */
        return -1;
    }
    const uint8_t *s = p;
    size_t at = b->pos;
    while (n) {
        size_t ci = at / SA_CHUNK, co = at % SA_CHUNK, k = SA_CHUNK - co;
        if (k > n)
            k = n;
        memcpy(b->chunk[ci] + co, s, k);
        s += k;
        at += k;
        n -= k;
    }
    b->pos = at;
    if (at > b->len)
        b->len = at;
    return 0;
}

int sa_buf_seek(sa_buf *b, long off, int whence, size_t *out) {
    long long base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? (long long)b->pos : (long long)b->len;
    long long np = base + off;
    if (np < 0 || np > (long long)b->len)
        return -1; /* no holes: the engine never seeks this file at all */
    b->pos = (size_t)np;
    if (out)
        *out = b->pos;
    return 0;
}

size_t sa_buf_read(const sa_buf *b, size_t off, void *dst, size_t n) {
    if (off >= b->len)
        return 0;
    if (n > b->len - off)
        n = b->len - off;
    uint8_t *d = dst;
    size_t done = 0;
    while (done < n) {
        size_t at = off + done, ci = at / SA_CHUNK, co = at % SA_CHUNK, k = SA_CHUNK - co;
        if (k > n - done)
            k = n - done;
        memcpy(d + done, b->chunk[ci] + co, k);
        done += k;
    }
    return n;
}

/* Byte sum of n bytes: four at a time in two 16-bit lanes, folded every 128 words. */
static uint64_t sum_bytes(const uint8_t *p, size_t n) {
    uint64_t s = 0;
    while (n && ((uintptr_t)p & 3)) {
        s += *p++;
        n--;
    }
    size_t nw = n / 4;
    while (nw) {
        size_t k = nw < 128 ? nw : 128;
        uint32_t acc = 0;
        for (size_t i = 0; i < k; i++) {
            uint32_t v;
            memcpy(&v, p + 4 * i, 4); /* an aligned load; no aliasing question with -O3 */
            acc += (v & 0x00ff00ffu) + ((v >> 8) & 0x00ff00ffu);
        }
        s += (acc & 0xffffu) + (acc >> 16);
        p += 4 * k;
        nw -= k;
    }
    for (size_t i = 0; i < (n & 3); i++)
        s += p[i];
    return s;
}

uint64_t sa_buf_check_sum(const sa_buf *b, uint8_t *byte) {
    if (!b->len)
        return *byte; /* the loop's one failed fread adds the byte as it was */
    uint64_t s = 0;
    if (!b->sum_bad) { /* kept while writing; the chunks may be uncached CDRAM (slow to read back) */
        size_t l = b->len - 1;
        uint8_t last = b->chunk[l / SA_CHUNK][l % SA_CHUNK];
        *byte = last;
        return b->sum + last;
    }
    for (size_t off = 0; off < b->len; off += SA_CHUNK) {
        size_t k = b->len - off < SA_CHUNK ? b->len - off : SA_CHUNK;
        s += sum_bytes(b->chunk[off / SA_CHUNK], k);
    }
    size_t l = b->len - 1;
    uint8_t last = b->chunk[l / SA_CHUNK][l % SA_CHUNK];
    *byte = last;
    return s + last;
}

void sa_buf_free(sa_buf *b) {
    for (unsigned i = 0; i < b->n; i++)
        sa_chunk_free(b->chunk[i]);
    memset(b, 0, sizeof(*b));
}

/* ---- the job ------------------------------------------------------------------------------- */

#define LOG(...)                    \
    do {                            \
        if (e->log)                 \
            e->log(__VA_ARGS__);    \
    } while (0)
#define CUT(step) (e->cut && e->cut(step))

static uint8_t vbuf_small[16 * 1024];

/* 0 ok, -1 failed (j->err), -3 cut */
static int write_file(sa_job *j, const sa_env *e) {
    const sa_buf *b = &j->buf;
    sa_fd f = p_open_w(j->tmp);
    if (f < 0) {
        snprintf(j->err, sizeof(j->err), "create: errno %d", errno);
        return -1;
    }
    size_t off = 0;
    while (off < b->len) {
        size_t k = b->len - off < SA_CHUNK ? b->len - off : SA_CHUNK;
        long r = p_write(f, b->chunk[off / SA_CHUNK], k);
        if (r != (long)k) {
            snprintf(j->err, sizeof(j->err), "write at %u KB: %ld, errno %d", (unsigned)(off >> 10), r, errno);
            p_close(f);
            return -1;
        }
        off += k;
        if (CUT("write:chunk")) {
            p_close(f); /* the kernel closes it at a crash; the file holds what was written */
            return -3;
        }
    }
    int s = p_sync(f);
    if (s < 0)
        LOG("[save] background: sync failed, errno %d (ignored, close and the read-back decide)\n", errno);
    int c = p_close(f);
    if (c < 0) {
        snprintf(j->err, sizeof(j->err), "close: errno %d", errno);
        return -1;
    }
    return CUT("write:closed") ? -3 : 0;
}

static int verify_file(sa_job *j, const sa_env *e) {
    (void)e;
    const sa_buf *b = &j->buf;
    long long sz = sa_file_size(j->tmp);
    if (sz != (long long)b->len) {
        snprintf(j->err, sizeof(j->err), "size %lld, expected %u", sz, (unsigned)b->len);
        return -1;
    }
    size_t bs = 128 * 1024;
    uint8_t *v = malloc(bs);
    if (!v) {
        v = vbuf_small;
        bs = sizeof(vbuf_small);
    }
    int rc = 0;
    uint32_t h = SA_FNV0;
    sa_fd f = p_open_r(j->tmp);
    if (f < 0) {
        snprintf(j->err, sizeof(j->err), "reopen: errno %d", errno);
        rc = -1;
    }
    size_t off = 0;
    while (!rc) {
        long r = p_read(f, v, bs);
        if (r < 0) {
            snprintf(j->err, sizeof(j->err), "read at %u KB: errno %d", (unsigned)(off >> 10), errno);
            rc = -1;
            break;
        }
        if (r == 0)
            break;
        if (off + (size_t)r > b->len) {
            snprintf(j->err, sizeof(j->err), "file longer than %u bytes", (unsigned)b->len);
            rc = -1;
            break;
        }
        /* compare chunk by chunk (a read block may straddle two chunks) */
        size_t done = 0;
        while (done < (size_t)r) {
            size_t at = off + done, ci = at / SA_CHUNK, co = at % SA_CHUNK, k = SA_CHUNK - co;
            if (k > (size_t)r - done)
                k = (size_t)r - done;
            if (memcmp(v + done, b->chunk[ci] + co, k)) {
                snprintf(j->err, sizeof(j->err), "content differs near %u KB", (unsigned)(at >> 10));
                rc = -1;
                break;
            }
            done += k;
        }
        h = sa_fnv(h, v, (size_t)r);
        off += (size_t)r;
    }
    if (!rc && off != b->len) {
        snprintf(j->err, sizeof(j->err), "read %u of %u bytes", (unsigned)off, (unsigned)b->len);
        rc = -1;
    }
    if (f >= 0)
        p_close(f);
    if (v != vbuf_small)
        free(v);
    j->hash = h; /* of the bytes read back from the card (== the RAM bytes when rc is 0) */
    return rc;
}

static const char *find_rename_to(const sa_job *j, const char *from) {
    for (int i = 0; i < j->nop; i++)
        if (j->op[i].kind == SA_OP_RENAME && !strcmp(j->op[i].a, from))
            return j->op[i].b;
    return NULL;
}

#define J_MAGIC "C42 savejob 2"

static int journal_write(const sa_job *j, const char *journal, const char *slot, const char *bak, int slot_was) {
    char t[4 * SA_PATH + 128];
    /* slotwas: did the slot exist before the renames? A new slot (Load_save_window, first save) is
     * never given the shared backup file at boot (it would be another slot's old save). */
    int n = snprintf(t, sizeof(t), J_MAGIC "\ntmp %s\nslot %s\nbak %s\nsize %u\nhash %08x\nslotwas %d\nend\n",
                     j->tmp, slot, bak ? bak : "-", (unsigned)j->buf.len, (unsigned)j->hash, slot_was);
    if (n <= 0 || n >= (int)sizeof(t))
        return -1;
    sa_fd f = p_open_w(journal);
    if (f < 0)
        return -1;
    long w = p_write(f, t, (size_t)n);
    p_sync(f);
    int c = p_close(f);
    return w == n && c >= 0 ? 0 : -1;
}

int sa_job_run(sa_job *j, const sa_env *e, const char *journal) {
    uint32_t t0 = p_now_us();
    int rc = -1;
    j->err[0] = 0;
    j->ops_run = 0;
    j->final_rename_failed = 0;
    for (j->tries = 1; j->tries <= 2; j->tries++) {
        uint32_t tw = p_now_us();
        rc = write_file(j, e);
        j->write_us += p_now_us() - tw;
        if (rc == -3)
            return -3;
        if (rc == 0) {
            uint32_t tv = p_now_us();
            rc = verify_file(j, e);
            j->verify_us += p_now_us() - tv;
        }
        if (rc == 0)
            break;
        LOG("[save] background: try %d failed: %s\n", j->tries, j->err);
    }
    if (j->tries > 2)
        j->tries = 2;
    if (rc) {
        j->total_us = p_now_us() - t0;
        return -1; /* no remove/rename: the slot and the backup are as they were */
    }
    if (CUT("verified"))
        return -3;
    uint32_t to = p_now_us();
    const char *slot = find_rename_to(j, j->tmp);
    const char *bak = slot ? find_rename_to(j, slot) : NULL;
    int slot_was = slot && sa_file_size(slot) >= 0, slot_moved = 0;
    int jw = slot && journal ? journal_write(j, journal, slot, bak, slot_was) : -1;
    if (slot && journal && jw)
        LOG("[save] background: journal not written (renames go on as the engine's)\n");
    if (CUT("journal"))
        return -3;
    for (int i = 0; i < j->nop; i++) {
        const sa_op *o = &j->op[i];
        int r = o->kind == SA_OP_REMOVE ? e->remove(o->a) : e->rename(o->a, o->b);
        j->ops_run++;
        /* the engine checks only its last rename (new_game.sav -> slot) */
        if (r && o->kind == SA_OP_RENAME && !strcmp(o->a, j->tmp))
            j->final_rename_failed = 1;
        if (!r && o->kind == SA_OP_RENAME && slot && bak && !strcmp(o->a, slot) && !strcmp(o->b, bak))
            slot_moved = 1;
        if (CUT("op"))
            return -3;
    }
    if (j->final_rename_failed && slot && sa_file_size(slot) < 0) {
        /* only with the slot missing: newlib's rename removes the target first */
        /* review: the engine would leave the slot missing here (its save only in the backup file, gone
         * from the Load list until the next save). Try the rename once more; else put the old save
         * back if this job moved it to the backup. The engine's error line is posted either way
         * unless the retry worked. */
        if (e->rename(j->tmp, slot) == 0) {
            j->final_rename_failed = 0;
            LOG("[save] background: last rename failed once, second try OK\n");
        } else if (slot_moved && sa_file_size(slot) < 0 && sa_file_size(bak) >= 0 && e->rename(bak, slot) == 0) {
            LOG("[save] background: last rename failed twice: old save put back into the slot\n");
        } else {
            LOG("[save] background: last rename failed twice, slot missing (new save left in new_game.sav)\n");
        }
    }
    if (!jw && p_remove(journal))
        LOG("[save] background: journal not removed (errno %d); harmless, boot recovery checks the bytes\n", errno);
    j->ops_us = p_now_us() - to;
    j->total_us = p_now_us() - t0;
    return j->final_rename_failed ? -2 : 0;
}

/* ---- boot recovery --------------------------------------------------------------------------- */

static int take_line(char **s, const char *key, char *out, size_t outn) {
    char *nl = strchr(*s, '\n');
    if (!nl)
        return -1;
    *nl = 0;
    size_t kl = strlen(key);
    int ok = !strncmp(*s, key, kl) && (*s)[kl] == ' ' && strlen(*s + kl + 1) < outn && (*s)[kl + 1];
    if (ok)
        strcpy(out, *s + kl + 1);
    *s = nl + 1;
    return ok ? 0 : -1;
}

/* 0: *h is the FNV-1a of the file, which has exactly `size` bytes; -1: missing, other size, read error */
static int file_hash(const char *path, unsigned long size, uint32_t *h) {
    if (sa_file_size(path) != (long long)size)
        return -1;
    size_t bs = 128 * 1024;
    uint8_t *v = malloc(bs);
    if (!v) {
        v = vbuf_small;
        bs = sizeof(vbuf_small);
    }
    sa_fd f = p_open_r(path);
    int rc = f < 0 ? -1 : 0;
    unsigned long got = 0;
    uint32_t x = SA_FNV0;
    while (!rc) {
        long r = p_read(f, v, bs);
        if (r < 0)
            rc = -1;
        if (r <= 0)
            break;
        x = sa_fnv(x, v, (size_t)r);
        got += (unsigned long)r;
    }
    if (f >= 0)
        p_close(f);
    if (v != vbuf_small)
        free(v);
    if (rc || got != size)
        return -1;
    *h = x;
    return 0;
}

int sa_recover(const char *journal, const sa_env *e, char *msg, size_t msgn) {
    msg[0] = 0;
    long long jl = sa_file_size(journal);
    if (jl < 0)
        return 0;
    static char t[4 * SA_PATH + 256];
    char tmp[SA_PATH], slot[SA_PATH], bak[SA_PATH], size_s[32], hash_s[32], was_s[8];
    int bad = jl <= 0 || jl >= (long long)sizeof(t);
    if (!bad) {
        sa_fd f = p_open_r(journal);
        long r = f >= 0 ? p_read(f, t, (size_t)jl) : -1;
        if (f >= 0)
            p_close(f);
        bad = r != jl;
        if (!bad) {
            t[jl] = 0;
            char *s = t;
            char *nl = strchr(s, '\n');
            bad = !nl || (size_t)(nl - s) != strlen(J_MAGIC) || strncmp(s, J_MAGIC, strlen(J_MAGIC));
            if (!bad) {
                s = nl + 1;
                bad = take_line(&s, "tmp", tmp, sizeof(tmp)) || take_line(&s, "slot", slot, sizeof(slot)) ||
                      take_line(&s, "bak", bak, sizeof(bak)) || take_line(&s, "size", size_s, sizeof(size_s)) ||
                      take_line(&s, "hash", hash_s, sizeof(hash_s)) || take_line(&s, "slotwas", was_s, sizeof(was_s));
                bad = bad || strcmp(s, "end\n") != 0;
            }
        }
    }
    char *ep = NULL, *hp = NULL;
    unsigned long size = bad ? 0 : strtoul(size_s, &ep, 10);
    unsigned long hash = bad ? 0 : strtoul(hash_s, &hp, 16);
    if (!bad && (!ep || *ep || !size || !hp || *hp || strlen(hash_s) != 8 || (strcmp(was_s, "0") && strcmp(was_s, "1"))))
        bad = 1;
    if (bad) {
        p_remove(journal);
        snprintf(msg, msgn, "unreadable journal removed, files untouched");
        return -1;
    }
    /* the backup goes back into the slot only if the job may have moved that slot's save there */
    int has_bak = strcmp(bak, "-") != 0, bak_is_slot = has_bak && !strcmp(was_s, "1");
    uint32_t th = 0, sh = 0;
    /* new_game.sav holds exactly the bytes that were verified before the journal was written */
    int tmp_ok = file_hash(tmp, size, &th) == 0 && th == (uint32_t)hash;
    long long ss = sa_file_size(slot);
    if (tmp_ok) {
        if (ss >= 0) {
            if (file_hash(slot, size, &sh) == 0 && sh == (uint32_t)hash) {
                /* the slot already holds the new save (the last rename was done): the backup is
                 * the old slot, keep it; new_game.sav is overwritten by the next save */
                snprintf(msg, msgn, "new save already in the slot, backup kept");
                p_remove(journal);
                return 1;
            }
            if (!has_bak) {
                snprintf(msg, msgn, "slot present, no backup step: old save kept");
                p_remove(journal);
                return 1;
            }
            e->remove(bak);
            if (e->rename(slot, bak)) {
                snprintf(msg, msgn, "could not move the slot aside: old save kept");
                p_remove(journal);
                return 1;
            }
        }
        if (e->rename(tmp, slot) == 0)
            snprintf(msg, msgn, "new save completed (%lu KB)", size >> 10);
        else if (bak_is_slot && sa_file_size(slot) < 0 && sa_file_size(bak) >= 0 && e->rename(bak, slot) == 0)
            snprintf(msg, msgn, "rename of the new save failed: old save restored from the backup");
        else
            snprintf(msg, msgn, "rename of the new save failed");
    } else if (ss < 0) {
        if (bak_is_slot && sa_file_size(bak) >= 0 && e->rename(bak, slot) == 0)
            snprintf(msg, msgn, "slot missing: old save restored from the backup");
        else
            snprintf(msg, msgn, "slot missing and nothing to restore%s", bak_is_slot ? "" : " (new slot)");
    } else {
        snprintf(msg, msgn, "nothing to do (slot present, new_game.sav %s)",
                 sa_file_size(tmp) < 0 ? "gone" : "not the journal's bytes");
    }
    p_remove(journal);
    return 1;
}
