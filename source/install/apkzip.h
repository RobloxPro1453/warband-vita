#ifndef APKZIP_H
#define APKZIP_H
/* apkzip.c - minimal zip reader for the installer: EOCD + central directory, one entry streamed
 * through zlib raw inflate. Reads only the last 64 KB, the central directory and the entries it is
 * asked for, so probing the 575 MB APKVISION wrapper costs a few hundred KB of reads.
 * No zip64, no encryption, no multi-disk (an APK never needs them; the zipped OBBs, obbzip.c, are
 * 513 MB). Methods: 0 (stored), 8 (deflate).
 * Portable C: VitaSDK newlib (zlib from the SDK) and the host (gcc + system zlib). */
#include <stddef.h>
#include <stdint.h>

typedef struct apkzip_entry {
    uint16_t method;   /* 0 stored, 8 deflate */
    uint16_t flags;    /* general purpose bits (bit 3 = data descriptor; ignored, the CD has the sizes) */
    uint32_t crc;      /* crc32 of the uncompressed bytes, from the central directory */
    uint32_t csize;    /* compressed size */
    uint32_t usize;    /* uncompressed size */
    uint32_t lho;      /* local header offset */
} apkzip_entry;

typedef struct apkzip {
    int fd;
    uint32_t file_size;
    uint32_t cd_off;   /* central directory offset (entry data must end before it) */
    uint8_t *cd;       /* central directory, malloc'd */
    uint32_t cd_size;
    uint32_t n_entries;
} apkzip;

/* INST_OK, INST_E_MISSING (cannot open), INST_E_BADINPUT (not a zip / damaged / zip64),
 * INST_E_NOMEM, INST_E_IO. On error nothing stays open. */
int apkzip_open(apkzip *z, const char *path);
void apkzip_close(apkzip *z);

/* Exact name lookup in the central directory. 1 found (e filled), 0 not found. */
int apkzip_find(const apkzip *z, const char *name, apkzip_entry *e);
/* First entry whose last path component equals base (ASCII case-insensitive, any folder depth:
 * "com.taleworlds.mbwarband/main.40...obb", "Android/obb/.../main.40...obb"). 1 found (e filled), 0 not. */
int apkzip_find_base(const apkzip *z, const char *base, apkzip_entry *e);
/* 1 if any entry name starts with prefix. */
int apkzip_has_prefix(const apkzip *z, const char *prefix);

/* Streams the uncompressed bytes of e to sink in chunks (up to 64 KB). The stream is checked
 * against e->usize and e->crc (zlib crc32). sink returns 0 to go on or an INST_E_* code to stop;
 * prog (may be NULL) gets the compressed bytes consumed so far and returns nonzero to cancel.
 * Returns INST_OK, the sink's code, INST_E_CANCEL, INST_E_BADINPUT (corrupt data, size or crc
 * mismatch), INST_E_IO or INST_E_NOMEM. Peak memory about 100 KB plus zlib's ~45 KB. */
typedef int (*apkzip_sink_fn)(void *u, const uint8_t *p, size_t n);
typedef int (*apkzip_prog_fn)(void *u, uint32_t cdone);
int apkzip_extract(const apkzip *z, const apkzip_entry *e, apkzip_sink_fn sink, apkzip_prog_fn prog, void *u);
/* The same with the buffer sizes given (each >= 4 KB): the sink gets full out_sz chunks (the last one
 * shorter), so a large out_sz means few large writes (obbzip single-thread: 256 KB in, 1 MB out). Stored entries
 * are read in out_sz chunks. Peak memory in_sz + out_sz plus zlib's ~45 KB. */
int apkzip_extract_ex(const apkzip *z, const apkzip_entry *e, apkzip_sink_fn sink, apkzip_prog_fn prog, void *u,
                      uint32_t in_sz, uint32_t out_sz);

/* The same with the caller's output buffers (obbzip: a writer thread writes one buffer while
 * the next one is inflated). swap(u, NULL, 0, &next) gives the first buffer (out_sz bytes); then
 * swap(u, full, n, &next) hands over each full one (n == out_sz except the last) and gives the next.
 * The extractor never frees them and drops the one it holds when it stops. swap returns 0 or an
 * INST_E_* code (stops the extraction); a NULL next with 0 means INST_E_NOMEM. xs (may be NULL)
 * gets the time spent in pread and in inflate + crc32 (added to what it holds). Peak memory in_sz
 * plus zlib's ~45 KB plus the caller's buffers. */
typedef int (*apkzip_swap_fn)(void *u, uint8_t *full, size_t n, uint8_t **next);
typedef struct apkzip_xstats {
    uint64_t us_read;    /* in pread (the zip on the card) */
    uint64_t us_inflate; /* inflate + crc32 */
} apkzip_xstats;
int apkzip_extract_swap(const apkzip *z, const apkzip_entry *e, apkzip_swap_fn swap, apkzip_prog_fn prog, void *u,
                        uint32_t in_sz, uint32_t out_sz, apkzip_xstats *xs);
#endif
