#ifndef INST_H
#define INST_H
/* First-run installer: shared types of the converter steps.
 *
 * Every step is portable C (VitaSDK newlib on the device, gcc/glibc for the host tests in
 * extras/scripts) with the shape
 *     int inst_<step>(const inst_ctx *ctx, inst_progress_fn cb);
 * It returns INST_OK when it wrote its outputs, INST_SKIPPED when they were already present and
 * verified, or a negative INST_E_* code. Outputs are written to "<name>.tmp" and renamed at the
 * end, so an interrupted step never leaves a half file under the final name; re-running a step is
 * always safe. */
#include <stddef.h>
#include <stdint.h>

enum {
    INST_OK = 0,
    INST_SKIPPED = 1,      /* outputs already present and verified, nothing written */
    INST_E_IO = -1,        /* read/write/rename failed (card full, removed, ...) */
    INST_E_NOMEM = -2,
    INST_E_MISSING = -3,   /* an input file is missing */
    INST_E_BADINPUT = -4,  /* input is not what it should be (not a zip, truncated, damaged) */
    INST_E_VERSION = -5,   /* wrong game version (size or hash mismatch) */
    INST_E_MODIFIED = -6,  /* modified APK (APKVISION wrapper and similar) */
    INST_E_VERIFY = -7,    /* our own output failed its check */
    INST_E_CANCEL = -8,    /* the progress callback asked to stop */
};

typedef struct inst_ctx {
    const char *data_dir;  /* output root with trailing '/', "ux0:data/warband/" on the device */
    const char *apk_path;  /* the user's APK (any name, detected by content) */
    const char *main_obb;  /* main.40.com.taleworlds.mbwarband.obb */
    const char *patch_obb; /* patch.60.com.taleworlds.mbwarband.obb */
    const char *meta_dir;  /* VPK metadata (manifest), "app0:install/" on the device */
    int force;             /* 1: rebuild outputs even if they are present and verify */
    char *err;             /* optional buffer for a one-line English reason of the last error */
    size_t err_len;
    void *user;            /* for the caller (UI state) */
    struct inst_memfiles *mem; /* vsnd's outputs kept in memory for sndpack (NULL: none) */
    int legacy_io;         /* 1 = the older file handling (switch nofastinst), for A/B timing */
} inst_ctx;

/* files one step wrote, kept in memory for a later step of the same run, so that step does
 * not open them again on the card (vsnd -> sndpack: 379 opens in a 379-entry folder). The bytes
 * are exactly the file's bytes. Owned by the caller of the steps (installer.c); the adding step
 * serialises its own threads. Best effort: no memory means no entry, the reader then uses the file. */
typedef struct inst_memfile {
    char *name;
    uint8_t *data;
    uint32_t size;
} inst_memfile;
typedef struct inst_memfiles {
    inst_memfile *e;
    uint32_t n, cap;
    uint64_t bytes;
} inst_memfiles;
/* takes data (malloc'd) on success (returns 0); on failure (-1) the caller still owns it. A name
 * already present is replaced. */
int inst_memfiles_add(inst_memfiles *m, const char *name, uint8_t *data, uint32_t size);
const inst_memfile *inst_memfiles_find(const inst_memfiles *m, const char *name);
void inst_memfiles_free(inst_memfiles *m);

/* Progress of one step: done / total in the step's own unit (bytes for most steps).
 * Called on the step's thread. Return nonzero to cancel (the step returns INST_E_CANCEL). */
typedef int (*inst_progress_fn)(const inst_ctx *ctx, const char *step, uint64_t done, uint64_t total);

static inline const char *inst_strerror(int code) {
    switch (code) {
    case INST_OK: return "ok";
    case INST_SKIPPED: return "already installed";
    case INST_E_IO: return "read/write error";
    case INST_E_NOMEM: return "out of memory";
    case INST_E_MISSING: return "file missing";
    case INST_E_BADINPUT: return "damaged or wrong file";
    case INST_E_VERSION: return "wrong version";
    case INST_E_MODIFIED: return "modified APK";
    case INST_E_VERIFY: return "verification failed";
    case INST_E_CANCEL: return "cancelled";
    default: return "error";
    }
}
#endif
