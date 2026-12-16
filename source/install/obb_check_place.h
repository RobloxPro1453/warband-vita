#ifndef OBB_CHECK_PLACE_H
#define OBB_CHECK_PLACE_H
/* obb_check_place.c - installer step: find the user's two OBB files, check them against the VPK
 * manifest (no extraction, no copy) and put them where the game (source/obbio.c) opens them.
 *
 * Inputs: raw .obb files under any name in <data_dir>install/ or <data_dir> (detected by content:
 * size and jobb footer; also one folder deep: install/<any folder>/ and
 * <data_dir>com.taleworlds.mbwarband/), or already under the canonical name in one of obbio's places:
 *   <data_dir>main.40.com.taleworlds.mbwarband.obb       (searched first)
 *   <data_dir>obb/main.40.com.taleworlds.mbwarband.obb
 *   ux0:android/obb/com.taleworlds.mbwarband/main.40.com.taleworlds.mbwarband.obb
 * (patch.60... the same). obbio opens the first of these that exists, so that one must be good.
 *
 * Check (manifest from extras/scripts/make_obbman.py): exact size, footer (package, version), and the
 * CRC32 of every metadata region obbio's FAT parser reads (boot sector, reserved sectors, FAT #1,
 * FAT16 root, every folder cluster run, footer: main 897 KB in 45 regions, patch 319 KB in 112).
 * With them equal, obbio builds the manifest's index on the device. File contents are checked by
 * the steps that read them (obbman.h). OBB_PLACE_FULL adds the whole-file CRC32 (826 MB, about
 * 30-60 s on the card); the installer's install and repair paths pass it, so corruption outside
 * the metadata regions is detected there. OBB_PLACE_DRYRUN checks and reports without moving.
 *
 * Placement: a good file already in obbio's first place stays (e.g. a device set up before the installer: OBBs in
 * ux0:data/warband/, extracted main/ and patch/ trees next to them; folders are never touched).
 * Otherwise the first good candidate is moved with rename() (sceIoRename: same partition, instant)
 * to <data_dir><canonical name>. A file in the way under that name that fails the check is renamed
 * to "<canonical name>.bad" (".bad2" ...), never deleted. Nothing is ever copied, extracted,
 * written or deleted. Re-running is safe: a finished move is found in place next time. */
#include <stdint.h>
#include "inst.h"
#include "obbman.h"

#define OBB_PLACE_FULL   1u /* also CRC32 the whole files (826 MB, ~30-60 s on the card) */
#define OBB_PLACE_DRYRUN 2u /* check and report, move nothing */

typedef enum {
    OBB_ST_NONE = 0,      /* no candidate at all */
    OBB_ST_OK,            /* the original file */
    OBB_ST_NOT_OBB,       /* named *.obb but no Warband jobb footer */
    OBB_ST_OTHER_VERSION, /* a Warband OBB of another game version (not main.40 / patch.60) */
    OBB_ST_WRONG_SIZE,    /* right footer, wrong size: an incomplete copy */
    OBB_ST_MODIFIED,      /* right size and footer, a metadata region differs */
    OBB_ST_DAMAGED,       /* metadata fine, whole-file CRC32 differs (OBB_PLACE_FULL only) */
    OBB_ST_IO,            /* could not read it */
} obb_status;

typedef struct {
    obb_status status[2];  /* per slot (OBB_MAIN, OBB_PATCH): OK, or why the best candidate failed */
    char path[2][256];     /* OK: the file obbio will open */
    char from[2][256];     /* moved from here ("" = already in place) */
    char aside[2][256];    /* a bad file under the canonical name, renamed to this */
    char bad[2][256];      /* not OK: the file that status[] describes ("" = nothing found) */
    uint32_t extra[2];     /* more files with the right size and footer, left where they are */
    char extra_path[2][256];
    char zip[256];         /* a zipped OBB that was seen (obbzip.c unpacks a usable one) */
    uint64_t bytes_read;   /* bytes CRC'd */
    uint32_t ms;
} obb_place_result;

/* Returns INST_OK (something was moved), INST_SKIPPED (both already in place and good) or:
 * INST_E_MISSING (no candidate for a slot), INST_E_BADINPUT (zipped OBB, incomplete copy, modified
 * or damaged file), INST_E_VERSION (other game version), INST_E_IO, INST_E_NOMEM, INST_E_CANCEL.
 * Both slots are always handled, so one good OBB is placed even if the other one fails.
 * ctx: data_dir and meta_dir (manifest <meta_dir>obbman.txt) are used, plus err. */
int inst_obb_check_place(const inst_ctx *ctx, inst_progress_fn cb);
/* m: an already loaded manifest (NULL: load it from ctx->meta_dir); res may be NULL. */
int inst_obb_check_place_ex(const inst_ctx *ctx, inst_progress_fn cb, unsigned flags, const obbman *m,
                            obb_place_result *res);

/* The k-th place obbio searches for slot w (k 0..2, see above), in buf. 0 ok, -1 no such place
 * (k 2 needs a data_dir ending in "data/warband/" to find the partition root). */
int obb_search_path(const inst_ctx *ctx, const obbman *m, int w, int k, char *buf, size_t n);
/* Where obbio will open slot w: the first search place that exists (buf), 0; -1 none. */
int obb_locate(const inst_ctx *ctx, const obbman *m, int w, char *buf, size_t n);
#endif
