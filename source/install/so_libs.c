/* so_libs.c - installer step "so_libs", see so_libs.h.
 *
 * APK (zip) -> EOCD in the last 64 KB -> central directory -> both lib/armeabi-v7a entries are
 * checked against the expected sizes and zip CRCs before anything is written (cheap reject of a
 * wrong APK) -> each entry is raw-inflated (zlib, window -15) into <data_dir><name>.tmp while
 * crc32 and SHA-1 run over the stream -> on a full match: remove the old file, rename .tmp.
 * The expected values below are metadata of the 1.071 Shield APK, not game data. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>

#include <sha1/sha1.h>
#include "inst.h"
#include "apkzip.h"
#include "so_libs.h"

#ifndef O_BINARY
#define O_BINARY 0
#endif

#define SO_STEP "so_libs"
#define SO_PATH_MAX 256
#define SO_IO_BUF (64u << 10)

static const struct so_spec {
    const char *entry; /* name inside the APK */
    const char *out;   /* name under data_dir (CMakeLists.txt SO_PATH / FMOD_SO_PATH) */
    uint32_t usize;    /* uncompressed size */
    uint32_t zcrc;     /* crc32 (zip central directory) */
    const char *sha1;  /* of the uncompressed bytes */
} so_specs[] = {
    { "lib/armeabi-v7a/libMBExpMobile.so", "libMBExpMobile.so", 4037868u, 0x6a2a451du,
      "52a98ca20bd1dd09f3ba5188a16d36a8a8e84b28" },
    { "lib/armeabi-v7a/libfmodex.so", "libfmodex.so", 1045372u, 0xb15e086au,
      "89bc541327a8d0e222a594cd10b789d0cef3113a" },
};
#define SO_N ((int)(sizeof(so_specs) / sizeof(so_specs[0])))

__attribute__((format(printf, 3, 4))) static void seterr(char *err, size_t len, const char *fmt, ...) {
    if (err && len) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, len, fmt, ap);
        va_end(ap);
    }
}

static void sha1_hex(SHA1_CTX *c, char hex[41]) {
    BYTE h[SHA1_BLOCK_SIZE];
    sha1_final(c, h);
    for (int i = 0; i < SHA1_BLOCK_SIZE; i++)
        snprintf(hex + 2 * i, 3, "%02x", h[i]);
}

static int join(char *dst, const char *dir, const char *name, const char *ext) {
    int n = snprintf(dst, SO_PATH_MAX, "%s%s%s", dir, name, ext);
    return n > 0 && n < SO_PATH_MAX;
}

/* 1 if path has spec's size and SHA-1. */
static int so_file_ok(const char *path, const struct so_spec *sp) {
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || (uint64_t)st.st_size != sp->usize)
        return 0;
    int fd = open(path, O_RDONLY | O_BINARY);
    if (fd < 0)
        return 0;
    uint8_t *buf = malloc(SO_IO_BUF);
    SHA1_CTX c;
    sha1_init(&c);
    uint32_t total = 0;
    ssize_t r = -1;
    while (buf && (r = read(fd, buf, SO_IO_BUF)) > 0) {
        sha1_update(&c, buf, (size_t)r);
        total += (uint32_t)r;
    }
    close(fd);
    free(buf);
    if (r != 0 || total != sp->usize)
        return 0;
    char hex[41];
    sha1_hex(&c, hex);
    return strcmp(hex, sp->sha1) == 0;
}

int inst_so_libs_done(const char *data_dir) {
    char p[SO_PATH_MAX];
    for (int i = 0; i < SO_N; i++)
        if (!join(p, data_dir, so_specs[i].out, "") || !so_file_ok(p, &so_specs[i]))
            return 0;
    return 1;
}

/* Open the APK and check both entries; on INST_OK z is open and ents filled. */
static int apk_check(const char *apk, apkzip *z, apkzip_entry *ents, char *err, size_t len) {
    int rc = apkzip_open(z, apk);
    if (rc == INST_E_MISSING) {
        seterr(err, len, "APK not found: %s", apk);
        return rc;
    }
    if (rc == INST_E_BADINPUT) {
        seterr(err, len, "not an APK (zip) or damaged: %s", apk);
        return rc;
    }
    if (rc != INST_OK) {
        seterr(err, len, "cannot read APK: %s", apk);
        return rc;
    }
    int found = 0;
    for (int i = 0; i < SO_N; i++)
        found += apkzip_find(z, so_specs[i].entry, &ents[i]);
    if (found < SO_N) {
        int v7 = apkzip_has_prefix(z, "lib/armeabi-v7a/");
        int guest = apkzip_has_prefix(z, "assets/guestlib/");
        if (guest && !v7) {
            rc = INST_E_MODIFIED;
            seterr(err, len, "APKVISION/modified APK (no lib/armeabi-v7a, patched engine in assets/guestlib): %s",
                   apk);
        } else if (!v7 && !apkzip_has_prefix(z, "AndroidManifest.xml")) {
            rc = INST_E_BADINPUT;
            seterr(err, len, "not an APK: %s", apk);
        } else {
            rc = INST_E_VERSION;
            seterr(err, len, "wrong version: %s has no 32-bit ARM %s", apk,
                   v7 ? "libMBExpMobile.so/libfmodex.so" : "libraries");
        }
        apkzip_close(z);
        return rc;
    }
    for (int i = 0; i < SO_N; i++) {
        const apkzip_entry *e = &ents[i];
        if (e->usize != so_specs[i].usize || e->crc != so_specs[i].zcrc) {
            seterr(err, len, "wrong version: %s differs in %s (need Warband 1.071)", so_specs[i].out, apk);
            apkzip_close(z);
            return INST_E_VERSION;
        }
    }
    return INST_OK;
}

int inst_so_libs_probe(const char *apk_path, char *err, size_t err_len) {
    apkzip z;
    apkzip_entry ents[SO_N];
    int rc = apk_check(apk_path, &z, ents, err, err_len);
    if (rc == INST_OK)
        apkzip_close(&z);
    return rc;
}

struct so_job {
    const inst_ctx *ctx;
    inst_progress_fn cb;
    int fd;
    SHA1_CTX sha;
    uint64_t base, total; /* compressed bytes before this entry / of all entries */
};

static int so_sink(void *u, const uint8_t *p, size_t n) {
    struct so_job *j = u;
    sha1_update(&j->sha, p, n);
    while (n) {
        ssize_t w = write(j->fd, p, n);
        if (w <= 0)
            return INST_E_IO;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static int so_prog(void *u, uint32_t cdone) {
    struct so_job *j = u;
    return j->cb ? j->cb(j->ctx, SO_STEP, j->base + cdone, j->total) : 0;
}

static int so_extract(struct so_job *j, const apkzip *z, const apkzip_entry *e, const struct so_spec *sp) {
    const inst_ctx *ctx = j->ctx;
    char out[SO_PATH_MAX], tmp[SO_PATH_MAX];
    if (!join(out, ctx->data_dir, sp->out, "") || !join(tmp, ctx->data_dir, sp->out, ".tmp")) {
        seterr(ctx->err, ctx->err_len, "path too long: %s%s", ctx->data_dir, sp->out);
        return INST_E_IO;
    }
    j->fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0666);
    if (j->fd < 0) {
        seterr(ctx->err, ctx->err_len, "cannot create %s", tmp);
        return INST_E_IO;
    }
    sha1_init(&j->sha);
    int rc = apkzip_extract(z, e, so_sink, so_prog, j);
    if (rc == INST_OK)
        fsync(j->fd); /* best effort; the next launch re-verifies the SHA-1 anyway */
    if (close(j->fd) != 0 && rc == INST_OK)
        rc = INST_E_IO;
    j->fd = -1;
    if (rc == INST_OK) {
        char hex[41];
        sha1_hex(&j->sha, hex);
        if (strcmp(hex, sp->sha1) != 0) { /* zip CRC matched but the bytes are not ours */
            rc = INST_E_VERSION;
            seterr(ctx->err, ctx->err_len, "wrong version: %s SHA-1 %s", sp->out, hex);
        }
    } else if (rc == INST_E_BADINPUT) {
        seterr(ctx->err, ctx->err_len, "APK damaged: %s in %s", sp->out, ctx->apk_path);
    } else if (rc == INST_E_IO) {
        seterr(ctx->err, ctx->err_len, "read/write failed: %s (card full?)", tmp);
    }
    if (rc == INST_OK) {
        struct stat st;
        remove(out); /* sceIoRename does not replace an existing file */
        if (rename(tmp, out) != 0 || stat(out, &st) != 0 || (uint64_t)st.st_size != sp->usize) {
            rc = INST_E_IO;
            seterr(ctx->err, ctx->err_len, "cannot rename %s to %s", tmp, out);
        }
    }
    if (rc != INST_OK)
        remove(tmp);
    return rc;
}

int inst_so_libs(const inst_ctx *ctx, inst_progress_fn cb) {
    int need[SO_N], nneed = 0;
    char p[SO_PATH_MAX];
    if (ctx->err && ctx->err_len)
        ctx->err[0] = 0;
    for (int i = 0; i < SO_N; i++) {
        need[i] = ctx->force || !join(p, ctx->data_dir, so_specs[i].out, "") || !so_file_ok(p, &so_specs[i]);
        nneed += need[i];
    }
    if (!nneed) {
        if (cb)
            cb(ctx, SO_STEP, 1, 1);
        return INST_SKIPPED;
    }
    if (!ctx->apk_path) {
        seterr(ctx->err, ctx->err_len, "no APK given");
        return INST_E_MISSING;
    }
    apkzip z;
    apkzip_entry ents[SO_N];
    int rc = apk_check(ctx->apk_path, &z, ents, ctx->err, ctx->err_len);
    if (rc != INST_OK)
        return rc;
    struct so_job j;
    memset(&j, 0, sizeof(j));
    j.ctx = ctx;
    j.cb = cb;
    j.fd = -1;
    for (int i = 0; i < SO_N; i++)
        if (need[i])
            j.total += ents[i].csize;
    for (int i = 0; i < SO_N && rc == INST_OK; i++) {
        if (!need[i])
            continue;
        rc = so_extract(&j, &z, &ents[i], &so_specs[i]);
        j.base += ents[i].csize;
    }
    apkzip_close(&z);
    if (rc == INST_E_CANCEL)
        seterr(ctx->err, ctx->err_len, "cancelled");
    return rc;
}
