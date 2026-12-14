#ifndef OBBIO_H
#define OBBIO_H
/* obbio.c - game files read straight from the original OBB files (jobb FAT images).
 * See the top of obbio.c. */
#include <stdio.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/stat.h>

#define VIO_FD_BASE 0x4000 /* virtual fds: VIO_FD_BASE + slot (newlib's own fds are 1..255) */
#define VIO_FD_MAX  96

/* Boot (reimpl/io.c texset_init*): obb_prepare() before the listing thread starts (lookups from
 * other threads wait while the index is built), obb_build() first thing on that thread. */
void obb_prepare(void);
void obb_build(void);
/* do_load done (bootload.c): "[obb] served ..." counter line. */
void obb_boot_line(void);
/* 1 while any OBB serves files. */
int obb_active(void);

/* Folder listing for texset_scan (rel = "main/Textures"): cb per immediate child (files, then sub
 * folders). Returns the file count, or -1 when no loaded OBB has that folder. */
typedef void (*obb_list_cb)(void *ctx, const char *name, uint32_t size, int isdir);
int obb_list(const char *rel, obb_list_cb cb, void *ctx);
/* 1: the OBB wins for this folder (scan it first; the card only adds names it lacks). */
int obb_list_first(const char *rel);

/* Read-only path calls with the OBB precedence (main/ and patch/ only; everything else and every
 * write goes to newlib unchanged). Paths after the port's redirects. */
FILE *vio_fopen(const char *path, const char *mode);
int vio_open(const char *path, int newlib_flags, int mode);
int vio_stat(const char *path, struct stat *st);
/* fd calls: virtual fds are served here, anything else goes to newlib. */
int vio_is_vfd(int fd);
ssize_t vio_read(int fd, void *buf, size_t n);
off_t vio_lseek(int fd, off_t off, int whence);
int vio_fstat(int fd, struct stat *st);
int vio_close(int fd);
FILE *vio_fdopen(int fd, const char *mode); /* NULL with errno EBADF if fd is not virtual */
/* Bytes [off, off+n) of a file wherever the precedence finds it; returns bytes read or -1. */
int vio_pread_path(const char *path, void *buf, uint32_t n, uint32_t off);
/* File size (regular files only); 0 ok, -1 missing. */
int vio_size(const char *path, uint32_t *size);

#ifdef OBBIO_HOST_TEST
/* host test (obbio_test.c): OBB files, the folder that stands for ux0:data/warband/, switches */
void obb_host_setup(const char *main_obb, const char *patch_obb, const char *card_root, int noobb, int obbfirst,
                    int obbcheck);
#endif
#endif
