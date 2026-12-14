/* static_vpk_files.c - installer step "static_vpk_files", see static_vpk_files.h.
 *
 * Per row: read the VPK source whole (at most 262,272 B), check size and DDS header against the
 * table, CRC32 it. Then per row: is the copy already there with the same size, header and CRC32?
 * If not (or ctx->force): write <dst>.tmp, read it back and compare the CRC32, remove <dst>,
 * rename. Portable C: newlib open/read/write/rename on the device, glibc on the host; zlib crc32. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <zlib.h>

#include "inst.h"
#include "static_vpk_files.h"

#ifndef O_BINARY
#define O_BINARY 0
#endif

#define SV_STEP "static_vpk_files"
#define SV_PATH_MAX 256
#define SV_IO_BUF (64u << 10)
#define FOURCC(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)
#define DXT5 FOURCC('D', 'X', 'T', '5')

/* Size and header fields of the OBB originals (main.40, md5 f6559817...): DXT5, mip count 0,
 * 512x512 = 128 + 262,144 B and 256x256 = 128 + 65,536 B. extras/scripts/inst_static_vpk_files_test.sh
 * checks this table against the real OBBs. */
static const inst_static_file sv_files[] = {
    { "vglyph/gamepad_buttons.dds", "vglyph/gamepad_buttons.dds", "main/Textures/gamepad_buttons.dds",
      262272u, 512u, 512u, DXT5 },
    { "vglyph/gamepad_layout.dds", "vglyph/gamepad_layout.dds", "main/Textures/gamepad_layout.dds",
      262272u, 512u, 512u, DXT5 },
    { "vglyph/gamepad_layout_tr.dds", "vglyph/gamepad_layout_tr.dds", "main/Textures/gamepad_layout.dds",
      262272u, 512u, 512u, DXT5 },
    { "vglyph/mouse_icon.dds", "vglyph/mouse_icon.dds", "main/Textures/mouse_icon.dds",
      65664u, 256u, 256u, DXT5 },
};
#define SV_N ((int)(sizeof(sv_files) / sizeof(sv_files[0])))

const inst_static_file *inst_static_vpk_files_table(int *n) {
    if (n)
        *n = SV_N;
    return sv_files;
}

__attribute__((format(printf, 3, 4))) static void seterr(char *err, size_t len, const char *fmt, ...) {
    if (err && len) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, len, fmt, ap);
        va_end(ap);
    }
}

static int join(char *dst, const char *dir, const char *name, const char *ext) {
    int n = snprintf(dst, SV_PATH_MAX, "%s%s%s", dir, name, ext);
    return n > 0 && n < SV_PATH_MAX;
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* The fields glyph_redirect compares (fourcc = header word 21, height 3, width 4), plus what makes
 * the size consistent: 'DDS ' magic, header size 124, no mipmap chain. */
static int hdr_ok(const uint8_t *h, const inst_static_file *f) {
    if (!f->fourcc)
        return 1;
    return rd32(h) == FOURCC('D', 'D', 'S', ' ') && rd32(h + 4) == 124u && rd32(h + 12) == f->height &&
           rd32(h + 16) == f->width && rd32(h + 84) == f->fourcc && rd32(h + 28) <= 1u;
}

/* Whole file into buf (exactly f->size bytes). INST_OK, INST_E_MISSING (absent), INST_E_BADINPUT
 * (wrong size or header), INST_E_IO. */
static int load_exact(const char *path, const inst_static_file *f, uint8_t *buf) {
    struct stat st;
    if (stat(path, &st) != 0)
        return INST_E_MISSING;
    if (!S_ISREG(st.st_mode) || (uint64_t)st.st_size != f->size)
        return INST_E_BADINPUT;
    int fd = open(path, O_RDONLY | O_BINARY);
    if (fd < 0)
        return INST_E_IO;
    uint32_t got = 0;
    ssize_t r = 1;
    while (got < f->size && (r = read(fd, buf + got, f->size - got)) > 0)
        got += (uint32_t)r;
    uint8_t extra;
    if (got == f->size)
        r = read(fd, &extra, 1); /* must be at the end */
    close(fd);
    if (got != f->size || r != 0)
        return r < 0 ? INST_E_IO : INST_E_BADINPUT;
    if (f->fourcc && (f->size < 128 || !hdr_ok(buf, f)))
        return INST_E_BADINPUT;
    return INST_OK;
}

/* 1 if path has f's size and header and (want_crc) the CRC32 crc. buf: SV_IO_BUF bytes. */
static int copy_ok(const char *path, const inst_static_file *f, int want_crc, uint32_t crc, uint8_t *buf) {
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || (uint64_t)st.st_size != f->size)
        return 0;
    int fd = open(path, O_RDONLY | O_BINARY);
    if (fd < 0)
        return 0;
    uint32_t c = (uint32_t)crc32(0L, Z_NULL, 0), total = 0;
    int hdr = !f->fourcc;
    ssize_t r;
    while ((r = read(fd, buf, SV_IO_BUF)) > 0) {
        if (!total && f->fourcc)
            hdr = r >= 128 && hdr_ok(buf, f);
        c = (uint32_t)crc32(c, buf, (uInt)r);
        total += (uint32_t)r;
    }
    close(fd);
    return r == 0 && total == f->size && hdr && (!want_crc || c == crc);
}

/* mkdir of every folder in rel (the part before the last '/') under root. */
static int make_dirs(const char *root, const char *rel) {
    char p[SV_PATH_MAX];
    const char *s = rel;
    const char *slash;
    while ((slash = strchr(s, '/'))) {
        int n = snprintf(p, sizeof(p), "%s%.*s", root, (int)(slash - rel), rel);
        if (n <= 0 || n >= (int)sizeof(p))
            return 0;
        mkdir(p, 0777);
        struct stat st;
        if (stat(p, &st) != 0 || !S_ISDIR(st.st_mode))
            return 0;
        s = slash + 1;
    }
    return 1;
}

int inst_static_vpk_files_done(const char *data_dir, const char *meta_dir) {
    char p[SV_PATH_MAX];
    uint32_t big = 0;
    for (int i = 0; i < SV_N; i++)
        if (sv_files[i].size > big)
            big = sv_files[i].size;
    uint8_t *io = malloc(SV_IO_BUF);
    uint8_t *src = meta_dir ? malloc(big) : NULL;
    int ok = io && (!meta_dir || src);
    for (int i = 0; ok && i < SV_N; i++) {
        const inst_static_file *f = &sv_files[i];
        uint32_t crc = 0;
        if (meta_dir) {
            if (!join(p, meta_dir, f->src, "") || load_exact(p, f, src) != INST_OK) {
                ok = 0;
                break;
            }
            crc = (uint32_t)crc32(crc32(0L, Z_NULL, 0), src, f->size);
        }
        ok = join(p, data_dir, f->dst, "") && copy_ok(p, f, meta_dir != NULL, crc, io);
    }
    free(src);
    free(io);
    return ok;
}

/* One copy: buf (f->size bytes, CRC crc) -> <dst>.tmp -> read back -> <dst>. */
static int write_one(const inst_ctx *ctx, const inst_static_file *f, const uint8_t *buf, uint32_t crc,
                     uint8_t *io) {
    char out[SV_PATH_MAX], tmp[SV_PATH_MAX];
    if (!join(out, ctx->data_dir, f->dst, "") || !join(tmp, ctx->data_dir, f->dst, ".tmp")) {
        seterr(ctx->err, ctx->err_len, SV_STEP ": path too long: %s%s", ctx->data_dir, f->dst);
        return INST_E_IO;
    }
    if (!make_dirs(ctx->data_dir, f->dst)) {
        seterr(ctx->err, ctx->err_len, SV_STEP ": cannot create the folder of %s", out);
        return INST_E_IO;
    }
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0666);
    if (fd < 0) {
        seterr(ctx->err, ctx->err_len, SV_STEP ": cannot create %s", tmp);
        return INST_E_IO;
    }
    int rc = INST_OK;
    uint32_t put = 0;
    while (put < f->size) {
        ssize_t w = write(fd, buf + put, f->size - put);
        if (w <= 0) {
            rc = INST_E_IO;
            break;
        }
        put += (uint32_t)w;
    }
    if (rc == INST_OK)
        fsync(fd); /* best effort; the read-back below and the next launch check the bytes */
    if (close(fd) != 0)
        rc = INST_E_IO;
    if (rc != INST_OK) {
        seterr(ctx->err, ctx->err_len, SV_STEP ": write failed: %s (card full?)", tmp);
    } else if (!copy_ok(tmp, f, 1, crc, io)) {
        rc = INST_E_VERIFY;
        seterr(ctx->err, ctx->err_len, SV_STEP ": %s reads back different from what was written", tmp);
    } else {
        remove(out); /* sceIoRename does not replace an existing file */
        if (rename(tmp, out) != 0 || !copy_ok(out, f, 0, 0, io)) {
            rc = INST_E_IO;
            seterr(ctx->err, ctx->err_len, SV_STEP ": cannot rename %s to %s", tmp, out);
        }
    }
    if (rc != INST_OK)
        remove(tmp);
    return rc;
}

int inst_static_vpk_files(const inst_ctx *ctx, inst_progress_fn cb) {
    uint8_t *src[SV_N] = { 0 };
    uint32_t crc[SV_N];
    int need[SV_N];
    uint64_t total = 0, done = 0;
    char p[SV_PATH_MAX];
    int rc = INST_OK;
    if (ctx->err && ctx->err_len)
        ctx->err[0] = 0;
    if (!ctx->data_dir || !ctx->meta_dir) {
        seterr(ctx->err, ctx->err_len, SV_STEP ": no %s folder given", ctx->data_dir ? "VPK" : "data");
        return INST_E_MISSING;
    }
    uint8_t *io = malloc(SV_IO_BUF);
    if (!io)
        return INST_E_NOMEM;
    /* 1. every VPK source, before anything is written */
    for (int i = 0; i < SV_N && rc == INST_OK; i++) {
        const inst_static_file *f = &sv_files[i];
        if (!join(p, ctx->meta_dir, f->src, "")) {
            seterr(ctx->err, ctx->err_len, SV_STEP ": path too long: %s%s", ctx->meta_dir, f->src);
            rc = INST_E_IO;
            break;
        }
        if (!(src[i] = malloc(f->size))) {
            rc = INST_E_NOMEM;
            break;
        }
        rc = load_exact(p, f, src[i]);
        if (rc == INST_E_MISSING)
            seterr(ctx->err, ctx->err_len, SV_STEP ": VPK file missing: %s", p);
        else if (rc == INST_E_BADINPUT)
            seterr(ctx->err, ctx->err_len, SV_STEP ": VPK file %s is not a %u B %ux%u DDS like %s", p,
                   (unsigned)f->size, (unsigned)f->width, (unsigned)f->height, f->obb_orig ? f->obb_orig : "?");
        else if (rc == INST_E_IO)
            seterr(ctx->err, ctx->err_len, SV_STEP ": cannot read %s", p);
        if (rc != INST_OK)
            break;
        crc[i] = (uint32_t)crc32(crc32(0L, Z_NULL, 0), src[i], f->size);
    }
    /* 2. which copies are missing or differ */
    int nneed = 0;
    for (int i = 0; i < SV_N && rc == INST_OK; i++) {
        need[i] = ctx->force || !join(p, ctx->data_dir, sv_files[i].dst, "") ||
                  !copy_ok(p, &sv_files[i], 1, crc[i], io);
        if (need[i]) {
            total += sv_files[i].size;
            nneed++;
        }
    }
    if (rc == INST_OK && !nneed) {
        if (cb)
            cb(ctx, SV_STEP, 1, 1);
        rc = INST_SKIPPED;
    }
    /* 3. copy */
    if (rc == INST_OK && cb && cb(ctx, SV_STEP, 0, total))
        rc = INST_E_CANCEL;
    for (int i = 0; i < SV_N && rc == INST_OK; i++) {
        if (!need[i])
            continue;
        rc = write_one(ctx, &sv_files[i], src[i], crc[i], io);
        done += sv_files[i].size;
        if (rc == INST_OK && cb && cb(ctx, SV_STEP, done, total))
            rc = INST_E_CANCEL;
    }
    if (rc == INST_E_CANCEL)
        seterr(ctx->err, ctx->err_len, "cancelled");
    for (int i = 0; i < SV_N; i++)
        free(src[i]);
    free(io);
    return rc;
}
