/* Lazy mesh data.
 *
 * Warband loads every mesh of every .brf at startup and keeps its corners
 * (72 B each), vertices (24 B) and faces (6 B) in RAM: ~170 MB for Native.
 * Most of it (interiors, castles, arenas...) is only needed in a few scenes.
 *
 * After rglMesh::read, large meshes are written to a cache file on ux0 and
 * their three vectors are emptied. The data comes back when the mesh is
 * looked up (get_mesh, search_mesh, get_meshes_with_base_name), copied
 * (create_copy) or about to be uploaded to a VBO (fill_buffers). Empty
 * vectors are safe for everything else: loops just run zero times, as with
 * the LOD meshes freed earlier.
 *
 * The cache is kept across launches and is content-addressed:
 * - meshcache.bin is append-only data. Each entry is the three vectors of a
 *   mesh, keyed by XXH3_128 of their bytes plus their three sizes. Evicting
 *   a mesh whose key is already there writes nothing.
 * - meshcache.idx lists the entries. lazymesh_commit() syncs the data file,
 *   then writes the index to .tmp and renames it, so a committed index only
 *   references synced data. Anything after its committed size is a leftover
 *   of a killed run and is overwritten.
 * - meshcache.bin starts with a 16 B header whose random tag the index must
 *   carry: an older build truncates the .bin but leaves the index behind.
 * - Init checks the index (magic, version, exact size, checksum, every entry
 *   inside the committed size, data tag) or starts fresh. Every reload hashes the data
 *   again; on a mismatch the mesh stays empty and the index is deleted, so
 *   wrong data is never installed.
 */
#include <kubridge.h>
#include "devflag.h" /* release build: switch files */
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <so_util/so_util.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "loadprof.h"
#include "portlock.h"

/* xxHash from vitaGL, all static here; optimized even in Debug builds. */
#pragma GCC push_options
#pragma GCC optimize("O2")
#define XXH_INLINE_ALL
#define XXH_NO_STDLIB
#include <utils/xxhash_utils.h> /* from ${VITAGL_DIR}/source (vitaGL target) */
#pragma GCC pop_options

extern so_module so_mod;
void *malloc_warband(size_t size);
void free_warband(void *p);
void *realloc_warband(void *p, size_t size);
void *warband_alloc_soft(size_t size);           /* prefetch buffers (warband.c): newlib only, never the spill */
void *warband_shrink_soft(void *p, size_t size);
int port_flag(const char *name);                 /* bootcuts.c */
void wd_register(const char *tag);               /* stallwd.c */

#ifndef DATA_PATH
#define DATA_PATH   "ux0:data/warband/"
#endif
#define CACHE_PATH  DATA_PATH "meshcache.bin"
#define INDEX_PATH  DATA_PATH "meshcache.idx"
#define INDEX_TMP   DATA_PATH "meshcache.idx.tmp"
#define LAZY_MIN    (8 * 1024)    /* smaller meshes stay in RAM */
#define TABLE_SIZE  16384         /* power of two, > number of meshes */
#define ENT_MAX     8192          /* cache entries (~2600 per run) */
#define ENT_LOAD_MAX (ENT_MAX / 2) /* bigger index on disk: start fresh */
#define EMAP_SIZE   16384         /* power of two, > ENT_MAX */
#define IDX_MAGIC   0x58495A4Cu   /* "LZIX" */
#define IDX_VER     2
#define DATA_MAGIC  0x54445A4Cu   /* "LZDT": meshcache.bin header */
#define QUIET_TICKS 3             /* commit after 3 commit calls with no evict */

#ifndef LZ_HOST_LAYOUT /* host test (extras/scripts/c48_test.c, 64-bit pointers) sets its own */
#define OFF_BASE    0xA0
#define OFF_VEC0    0x154         /* corners  */
#define OFF_VEC1    0x16C         /* vertices */
#define OFF_VEC2    0x184         /* faces    */
#define OFF_OWN_F   0x190
#define OFF_OWN_C   0x191
#endif

typedef struct {
    uint8_t *mesh;                /* NULL: free slot, (uint8_t *)1: deleted */
    uint16_t ent;                 /* index into ents */
    uint8_t gamma;
    uint8_t lod;                  /* far LOD mesh (.lod3/.lod4, patch.c): counted apart */
} lazy_rec;

typedef struct {                  /* on disk as is */
    uint64_t lo, hi;              /* XXH3_128 of the three vectors in order */
    uint32_t sz[3];
    uint32_t off;
} cache_ent;

typedef struct {                  /* meshcache.idx header, then n cache_ent */
    uint32_t magic, ver, n;
    uint32_t committed;           /* data bytes covered by this index */
    uint32_t ref;                 /* bytes referenced by the run that wrote it */
    uint32_t gen;                 /* must match the data file header */
    uint64_t chk;                 /* XXH3_64 of entries, seeded by the header */
} idx_hdr;

typedef struct {                  /* first bytes of meshcache.bin */
    uint32_t magic, ver, gen, zero;
} data_hdr;

#ifndef LZ_HOST_LAYOUT
_Static_assert(sizeof(lazy_rec) == 8, "lazy_rec size");
#endif
_Static_assert(sizeof(cache_ent) == 32, "cache_ent size");
_Static_assert(sizeof(idx_hdr) == 32, "idx_hdr size");

static void lz_gen_bump(void); /* pre-scan memo */
static void pf_init(void);
static void hot_flush(void);
void pg3_m2m_barrier(void); /* perfgame3.c: async merge queue */
void log_flush(unsigned max_ms); /* warband.c */
static lazy_rec table[TABLE_SIZE];
static int lazy_count;
static SceUID cache_fd = -1;
static uint32_t cache_end;        /* end of the last entry */
static SceKernelLwMutexWork lz_mutex;
/* serializes the index file operations (commit's remove + rename, index_drop) so that
 * commit no longer holds lz_mutex across card I/O. Order: lz_mutex -> lz_idx_mutex. */
static SceKernelLwMutexWork lz_idx_mutex;
static volatile int lz_commit_busy; /* lazymesh_commit running (commit thread or the exit path) */
static int lz_ready;
static uint32_t stat_evicted, stat_reloaded, stat_live; /* KB */
static uint32_t rel_kb;           /* reloaded data resident now (KB, approximate) */
static uint32_t rel_n;            /* live rel[] records (far LOD meshes < 1 KB add 0 to rel_kb) */
static uint32_t stat_reevicted;   /* KB re-evicted (memgov), cumulative */
/* far LOD meshes are mostly < 1 KB: bytes, not KB */
static uint32_t stat_lod_n, stat_lod_bytes, stat_lod_rel_n, stat_lod_rel_bytes;

static cache_ent ents[ENT_MAX];   /* append-only; [0, ent_n) never change */
static uint16_t emap[EMAP_SIZE];  /* entry index + 1, 0: empty */
static uint8_t ent_used[ENT_MAX / 8], ent_bad[ENT_MAX / 8];
static int ent_n;
static uint32_t ref_bytes, loaded_ref;
static volatile int lz_open;      /* init done: mutex and cache_fd valid */
static volatile int lz_settled;   /* fill_buffers has run (startup loading done) */
static int lz_dirty, lz_bad, settled_committed;
static uint32_t evict_seq;
static uint32_t stat_written, stat_reused; /* KB */
static uint32_t data_gen;         /* tag shared by meshcache.bin and its index */

/* Write-behind buffers for cache appends during boot (one pwrite per WB_SIZE instead of thousands of
 * small appends), written by a writer thread (lz_wb): a full buffer goes to the writer and the other one
 * fills meanwhile; the evicting thread waits only while the writer still has the previous one (two
 * buffers: the card is slower than the evictions, a third would only delay the first wait). All under
 * lz_mutex:
 *  - [0, wb_base) is on the card, entries [0, wb_ent0) lie below it; the index never covers more;
 *  - wb_fly, if set, is with the writer (or written, not yet taken back): [wb_base, + wb_fly_len),
 *    entries [wb_ent0, wb_fly_ent); nobody writes into it until wb_reap takes it back;
 *  - wb_buf is the one filling: [wb_abase, + wb_len), wb_abase = wb_base + (wb_fly ? wb_fly_len : 0);
 *    cache_end = wb_abase + wb_len. An entry never spans two buffers;
 *  - reads of entries at or past wb_base copy from whichever buffer holds them;
 *  - the writer takes no lock; whoever holds lz_mutex next takes its buffer back (wb_reap), so waiting
 *    for it under lz_mutex cannot deadlock;
 *  - the periodic commit never waits for the card: it commits what is below wb_base and hands the
 *    filling buffer to an idle writer; the exit path and boot done write everything first;
 *  - a failed write stops eviction and keeps the buffers (the only copy of those meshes); one retry at
 *    boot done, in order.
 * The first buffer comes at the first append before port_boot_done, the second one and the writer at
 * the first hand-over; all go at boot done. No RAM for the first: direct writes; no second buffer or no
 * thread: the filling buffer is written on the evicting thread. Entries larger than WB_SIZE are
 * written directly. */
#define WB_SIZE (4u << 20)
#define WB_PRIO 158 /* just above the engine threads (159): it only starts each card write, then waits */
enum { WB_IDLE, WB_BUSY, WB_OK, WB_ERR, WB_ERR_SEEN };
extern volatile int port_boot_done; /* bootload.c */
static uint8_t *volatile wb_buf;
static volatile uint32_t wb_base;
static uint32_t wb_len, wb_abase;
static int wb_ent0, wb_tried, wb_failed, wb_end_tried;
static uint8_t *wb_fly, *wb_spare;
static uint32_t wb_fly_base, wb_fly_len;
static int wb_fly_ent;
static volatile int wb_fly_st, wb_fly_ret, wb_quit;
static int wb_async, wb_async_tried;
static SceUID wb_go = -1, wb_done = -1;
static int idx_n_done; /* entries in the index on the card (loaded or last written) */

#define BIT_GET(a, i) ((a)[(i) >> 3] & (1u << ((i) & 7)))
#define BIT_SET(a, i) ((a)[(i) >> 3] |= (uint8_t)(1u << ((i) & 7)))

static const unsigned vec_off[3] = { OFF_VEC0, OFF_VEC1, OFF_VEC2 };

static lazy_rec *find(uint8_t *mesh, int insert) {
    uint32_t h = ((uintptr_t)mesh >> 4) * 2654435761u;
    lazy_rec *tomb = NULL;
    for (unsigned i = 0; i < TABLE_SIZE; i++) {
        lazy_rec *r = &table[(h + i) & (TABLE_SIZE - 1)];
        if (r->mesh == mesh)
            return r;
        if (r->mesh == (uint8_t *)1) {
            if (!tomb) tomb = r;
            continue;
        }
        if (!r->mesh)
            return insert ? (tomb ? tomb : r) : NULL;
    }
    return insert ? tomb : NULL;
}

static void hash_vecs(void *const p[3], const uint32_t sz[3], XXH128_hash_t *out) {
    XXH3_state_t st;
    XXH3_128bits_reset(&st);
    for (int i = 0; i < 3; i++)
        if (sz[i])
            XXH3_128bits_update(&st, p[i], sz[i]);
    *out = XXH3_128bits_digest(&st);
}

/* Entry with this key, skipping entries that failed a reload; -1 if none. */
static int ent_find(const XXH128_hash_t *h, const uint32_t sz[3]) {
    for (unsigned i = 0; i < EMAP_SIZE; i++) {
        unsigned k = emap[((uint32_t)h->low64 + i) & (EMAP_SIZE - 1)];
        if (!k)
            return -1;
        const cache_ent *e = &ents[k - 1];
        if (e->lo == h->low64 && e->hi == h->high64 && e->sz[0] == sz[0] &&
            e->sz[1] == sz[1] && e->sz[2] == sz[2] && !BIT_GET(ent_bad, k - 1))
            return k - 1;
    }
    return -1;
}

static void ent_map_add(int idx) {
    for (unsigned i = 0; i < EMAP_SIZE; i++) {
        uint16_t *s = &emap[((uint32_t)ents[idx].lo + i) & (EMAP_SIZE - 1)];
        if (!*s) {
            *s = (uint16_t)(idx + 1);
            return;
        }
    }
}

static uint64_t index_chk(const idx_hdr *h, const cache_ent *e, uint32_t n) {
    uint64_t seed = XXH3_64bits(h, offsetof(idx_hdr, chk));
    return XXH3_64bits_withSeed(e, (size_t)n * sizeof(cache_ent), seed);
}

/* Reads and checks one index file into ents. Returns the entry count, or -1
 * with *why set. */
static int index_load(const char *path, uint32_t data_size, idx_hdr *out, const char **why) {
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) {
        *why = "missing";
        return -1;
    }
    idx_hdr h;
    SceOff fsz = sceIoLseek(fd, 0, SCE_SEEK_END);
    int ok = fsz >= (SceOff)sizeof(h) && sceIoPread(fd, &h, sizeof(h), 0) == (int)sizeof(h);
    *why = "corrupt";
    if (ok && (h.magic != IDX_MAGIC || h.ver != IDX_VER)) {
        *why = "old format";
        ok = 0;
    } else if (ok && h.n > ENT_LOAD_MAX) {
        *why = "too many entries (compaction)";
        ok = 0;
    }
    if (ok) {
        uint32_t len = h.n * sizeof(cache_ent);
        ok = fsz == (SceOff)sizeof(h) + len && h.committed <= data_size &&
             h.committed >= sizeof(data_hdr) && h.ref <= h.committed &&
             (!len || sceIoPread(fd, ents, len, sizeof(h)) == (int)len);
    }
    sceIoClose(fd);
    if (!ok)
        return -1;
    if (index_chk(&h, ents, h.n) != h.chk)
        return -1;
    for (uint32_t i = 0; i < h.n; i++) {
        uint64_t end = ents[i].off;
        for (int j = 0; j < 3; j++)
            end += ents[i].sz[j];
        if (ents[i].off < sizeof(data_hdr) || end > h.committed)
            return -1;
    }
    if ((uint64_t)h.committed - sizeof(data_hdr) > 2ull * h.ref) {
        *why = "mostly unused (compaction)";
        return -1;
    }
    *out = h;
    return (int)h.n;
}

void lazymesh_init(void) {
    sceKernelCreateLwMutex(&lz_mutex, "lazymesh", SCE_KERNEL_MUTEX_ATTR_RECURSIVE, 0, NULL);
    sceKernelCreateLwMutex(&lz_idx_mutex, "lazymesh_idx", 0, 0, NULL);
    plk[PLK_LZ].work = &lz_mutex;
    plk[PLK_LZIDX].work = &lz_idx_mutex;
    cache_fd = sceIoOpen(CACHE_PATH, SCE_O_RDWR | SCE_O_CREAT, 0777);
    if (cache_fd < 0) {
        sceClibPrintf("[lazy] cannot open cache: 0x%08X\n", cache_fd);
        return;
    }
    SceOff dsz = sceIoLseek(cache_fd, 0, SCE_SEEK_END);
    uint32_t data_size = dsz < 0 ? 0 : dsz > 0xFFFFFFFFll ? 0xFFFFFFFFu : (uint32_t)dsz;

    idx_hdr h;
    const char *why = "missing";
    int n = index_load(INDEX_PATH, data_size, &h, &why), from_tmp = 0;
    if (n < 0 && !strcmp(why, "missing")) {
        /* Killed between remove and rename in a commit: .tmp is complete. */
        n = index_load(INDEX_TMP, data_size, &h, &why);
        from_tmp = n >= 0;
    }
    if (n >= 0) {
        /* An older build truncates and rewrites meshcache.bin but keeps the
         * index: the data header tells. */
        data_hdr d;
        if (sceIoPread(cache_fd, &d, sizeof(d), 0) != (int)sizeof(d) || d.magic != DATA_MAGIC ||
            d.ver != IDX_VER || d.gen != h.gen || d.zero != 0)
            n = -1, why = "does not match data file";
    }
    if (n >= 0 && from_tmp && sceIoRename(INDEX_TMP, INDEX_PATH) < 0)
        n = -1, why = "rename failed";
    if (n >= 0) {
        data_gen = h.gen;
        ent_n = n;
        cache_end = h.committed;
        loaded_ref = h.ref;
        for (int i = 0; i < n; i++)
            ent_map_add(i);
        sceClibPrintf("[lazy] cache index: %d entries, %u KB, %u KB used last run\n",
                      n, h.committed >> 10, h.ref >> 10);
    } else {
        sceClibPrintf("[lazy] cache index %s, starting fresh\n", why);
        /* Index first: no index may ever point into truncated data. */
        sceIoRemove(INDEX_PATH);
        sceIoRemove(INDEX_TMP);
        ent_n = 0;
        loaded_ref = 0;
        if (data_size) {
            sceIoClose(cache_fd);
            cache_fd = sceIoOpen(CACHE_PATH, SCE_O_RDWR | SCE_O_CREAT | SCE_O_TRUNC, 0777);
            if (cache_fd < 0) {
                sceClibPrintf("[lazy] cannot open cache: 0x%08X\n", cache_fd);
                return;
            }
        }
        SceInt64 t = sceKernelGetSystemTimeWide();
        data_gen = (uint32_t)XXH3_64bits(&t, sizeof(t)) | 1;
        data_hdr d = { DATA_MAGIC, IDX_VER, data_gen, 0 };
        int ret = sceIoPwrite(cache_fd, &d, sizeof(d), 0);
        if (ret != (int)sizeof(d)) {
            sceClibPrintf("[lazy] cannot open cache: 0x%08X\n", ret);
            sceIoClose(cache_fd);
            cache_fd = -1;
            return;
        }
        cache_end = sizeof(d);
    }
    idx_n_done = ent_n;
    __sync_synchronize();
    lz_ready = 1;
    lz_open = 1;
    pf_init();
}

static void log_stats(const char *why) {
    sceClibPrintf("[lazy] %s: %d meshes on card, evicted %u KB, reloaded %u KB, on card now %u KB; "
                  "far LOD %u meshes %u KB, reloaded %u (%u KB), cache entries %d; C37 reloaded resident %u KB, "
                  "re-evicted %u KB\n",
                  why, lazy_count, stat_evicted, stat_reloaded, stat_live,
                  stat_lod_n, stat_lod_bytes >> 10, stat_lod_rel_n, stat_lod_rel_bytes >> 10, ent_n, rel_kb,
                  stat_reevicted);
}

/* For the mission hooks in warband.c (reads without the lock: a log line only). */
void lazymesh_log_stats(const char *why) {
    log_stats(why);
}

/* [mem] line: mesh data on the card now, reloaded so far (KB, cumulative), lazy mesh count. */
void lazymesh_mem_stats(uint32_t *card_kb, uint32_t *reloaded_kb, uint32_t *lazy_n) {
    *card_kb = stat_live;
    *reloaded_kb = stat_reloaded;
    *lazy_n = (uint32_t)lazy_count;
}

/* A card write of the boot buffers failed (lz_mutex held): eviction stops. */
static void wb_fail(uint32_t len, uint32_t base, int ret) {
    sceClibPrintf("[lazy] cache write failed (%u KB at %u: 0x%08X), stopping eviction\n", len >> 10, (unsigned)base,
                  ret);
    wb_failed = 1;
    lz_ready = 0;
}

/* [wb_base, end) and the entries below ent_end are on the card now (lz_mutex held). */
static void wb_written(uint32_t end, int ent_end) {
    wb_base = end;
    wb_ent0 = ent_end;
    if (wb_failed) { /* the retry wrote them: the next commit may cover them */
        wb_failed = 0;
        lz_dirty = 1;
    }
}

/* lz_wb: writes the buffer it is given, takes no lock (the state is published before wb_go is
 * signalled and does not change while WB_BUSY). Ends at boot done. */
static int wb_thread(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    wd_register("lz_wb");
    for (;;) {
        if (sceKernelWaitSema(wb_go, 1, NULL) < 0) {
            sceKernelDelayThread(1000);
            continue;
        }
        __sync_synchronize();
        if (wb_quit)
            break;
        if (wb_fly_st != WB_BUSY)
            continue;
        int ret = sceIoPwrite(cache_fd, wb_fly, wb_fly_len, wb_fly_base);
        wb_fly_ret = ret;
        __sync_synchronize();
        wb_fly_st = ret == (int)wb_fly_len ? WB_OK : WB_ERR;
        sceKernelSignalSema(wb_done, 1);
    }
    /* wb_stop_writer: nothing is with this thread and nobody waits for it any more */
    sceKernelDeleteSema(wb_go);
    sceKernelDeleteSema(wb_done);
    return sceKernelExitDeleteThread(0);
}

static int wb_start_writer(void) {
    wb_go = sceKernelCreateSema("lz_wb", 0, 0, 2, NULL);
    wb_done = sceKernelCreateSema("lz_wb_done", 0, 0, 1, NULL);
    SceUID th = wb_go >= 0 && wb_done >= 0 ? sceKernelCreateThread("lz_wb", wb_thread, WB_PRIO, 0x4000, 0, 0, NULL)
                                           : -1;
    if (th >= 0 && sceKernelStartThread(th, 0, NULL) >= 0)
        return 1;
    if (th >= 0)
        sceKernelDeleteThread(th);
    if (wb_go >= 0)
        sceKernelDeleteSema(wb_go);
    if (wb_done >= 0)
        sceKernelDeleteSema(wb_done);
    wb_go = wb_done = -1;
    return 0;
}

/* lz_mutex held, nothing with the writer: the thread ends. */
static void wb_stop_writer(void) {
    if (!wb_async)
        return;
    wb_async = 0;
    wb_quit = 1;
    __sync_synchronize();
    sceKernelSignalSema(wb_go, 1);
}

/* Takes the buffer back from the writer once it is written (lz_mutex held). wait: until then.
 * 0 nothing with the writer any more, 1 still writing (!wait), -1 its write failed (it stays). */
static int wb_reap(int wait) {
    if (!wb_fly)
        return 0;
    if (wb_fly_st == WB_BUSY) {
        if (!wait)
            return 1;
        while (wb_fly_st == WB_BUSY) /* a stale count only means one more turn */
            if (sceKernelWaitSema(wb_done, 1, NULL) < 0)
                sceKernelDelayThread(1000);
    }
    __sync_synchronize();
    if (wb_fly_st == WB_ERR) {
        wb_fly_st = WB_ERR_SEEN;
        wb_fail(wb_fly_len, wb_fly_base, wb_fly_ret);
    }
    if (wb_fly_st != WB_OK)
        return -1;
    wb_written(wb_fly_base + wb_fly_len, wb_fly_ent);
    wb_spare = wb_fly;
    wb_fly = NULL;
    wb_fly_st = WB_IDLE;
    return 0;
}

/* Gives the filling buffer (not empty) to the writer and fills the spare (lz_mutex held, nothing with
 * the writer). 0 handed over, -1 no writer or no second buffer: the caller writes it itself. */
static int wb_handoff(void) {
    if (!wb_async_tried) {
        wb_async_tried = 1;
        wb_spare = warband_alloc_soft(WB_SIZE);
        if (wb_spare)
            wb_async = wb_start_writer();
        if (!wb_async && wb_spare) {
            free_warband(wb_spare);
            wb_spare = NULL;
        }
    }
    if (!wb_async || !wb_spare || wb_fly || !wb_len)
        return -1;
    wb_fly = wb_buf;
    wb_fly_base = wb_abase;
    wb_fly_len = wb_len;
    wb_fly_ent = ent_n;
    wb_fly_st = WB_BUSY;
    wb_buf = wb_spare;
    wb_spare = NULL;
    wb_abase += wb_len;
    wb_len = 0;
    __sync_synchronize();
    sceKernelSignalSema(wb_go, 1);
    return 0;
}

/* Everything in the buffers onto the card in file order, waiting here (lz_mutex held): the writer's
 * buffer first (a failed one is written again on this thread), then the filling one. 0 ok, -1 failed
 * (eviction stops, the buffers keep their data). */
static int wb_flush(void) {
    if (!wb_buf)
        return 0;
    if (wb_reap(1) < 0) { /* the writer's write failed (reported now if not yet): again, here */
        int ret = sceIoPwrite(cache_fd, wb_fly, wb_fly_len, wb_fly_base);
        wb_fly_ret = ret;
        wb_fly_st = ret == (int)wb_fly_len ? WB_OK : WB_ERR;
        if (wb_reap(0) < 0)
            return -1;
    }
    if (!wb_len)
        return 0;
    int ret = sceIoPwrite(cache_fd, wb_buf, wb_len, wb_abase);
    if (ret != (int)wb_len) {
        wb_fail(wb_len, wb_abase, ret);
        return -1;
    }
    wb_written(wb_abase + wb_len, ent_n);
    wb_abase = wb_base;
    wb_len = 0;
    return 0;
}

/* The filling buffer is full (lz_mutex held): to the writer once it has finished the previous one
 * (the only wait), or written here. 0 ok, -1 failed. */
static int wb_next(void) {
    if (wb_reap(1) < 0)
        return -1;
    if (wb_handoff() == 0)
        return 0;
    return wb_flush();
}

/* After port_boot_done (commit thread, or the next eviction): write everything, free the buffers, end
 * the writer. One try. */
static void wb_boot_done(void) {
    if (!wb_buf || !port_boot_done || wb_end_tried)
        return;
    plk_lock(&lz_mutex, PLK_LZ);
    void *b = NULL, *s = NULL;
    int tried = 0;
    uint32_t kept = 0;
    if (wb_buf && !wb_end_tried) {
        wb_end_tried = tried = 1;
        if (wb_flush() == 0) {
            b = wb_buf;
            wb_buf = NULL; /* readers check it under lz_mutex: nobody uses b after the unlock */
        }
        s = wb_spare; /* holds no data */
        wb_spare = NULL;
        wb_stop_writer(); /* wb_flush waited for it: nothing is with it */
        kept = (wb_fly ? wb_fly_len : 0) + wb_len;
    }
    plk_unlock(&lz_mutex, PLK_LZ);
    if (!tried)
        return;
    if (s)
        free_warband(s);
    if (b)
        free_warband(b);
    else if (wb_buf)
        sceClibPrintf("[lazy] write buffer kept (%u KB not on the card)\n", kept >> 10);
}

/* pread of cache bytes [off, off + len) inside one entry; an entry not on the card yet is copied from
 * the buffer that holds it. wait 0 (prefetch worker): never waits for lz_mutex, fails instead (the
 * worker runs in missions, after the buffers are gone). wb_buf and wb_base only change under lz_mutex
 * and wb_base only grows, so a stale unlocked look at worst takes the lock for nothing. The writer may
 * be reading wb_fly at the same time; nobody writes into it. */
static int cache_pread(void *dst, uint32_t len, uint32_t off, int wait) {
    if (wb_buf && off >= wb_base) {
        if (wait)
            plk_lock(&lz_mutex, PLK_LZ);
        else if (!plk_trylock(&lz_mutex, PLK_LZ))
            return -1;
        int got = -2;
        if (wb_buf && off >= wb_base) {
            const uint8_t *src = NULL;
            if (wb_fly && off >= wb_fly_base && off - wb_fly_base + (uint64_t)len <= wb_fly_len)
                src = wb_fly + (off - wb_fly_base);
            else if (off >= wb_abase && off - wb_abase + (uint64_t)len <= wb_len)
                src = wb_buf + (off - wb_abase);
            got = -1;
            if (src) {
                memcpy(dst, src, len);
                got = (int)len;
            }
        }
        plk_unlock(&lz_mutex, PLK_LZ);
        if (got != -2)
            return got;
    }
    return sceIoPread(cache_fd, dst, len, off);
}

/* Called right after rglMesh::read. min: smallest mesh (bytes) that goes to the card;
 * lod: far LOD mesh (patch.c keeps .lod3/.lod4 with min 1: on the card until an agent
 * item is created with it, see create_copy_hook / get_ref_meta_hook). */
void lazymesh_evict_ex(uint8_t *mesh, uint32_t min, int lod) {
    if (!lz_ready || !mesh[OFF_OWN_F] || !mesh[OFF_OWN_C])
        return;
    uint32_t sz[3], total = 0;
    void *p[3];
    for (int i = 0; i < 3; i++) {
        void **v = (void **)(mesh + vec_off[i]);
        p[i] = v[0];
        sz[i] = (uintptr_t)v[1] - (uintptr_t)v[0];
        total += sz[i];
    }
    if (total < min || !total)
        return;
    if (wb_buf && port_boot_done)
        wb_boot_done();
    /* Only this thread touches the mesh now; hash without the lock. */
    XXH128_hash_t h;
    hash_vecs(p, sz, &h);
    plk_lock(&lz_mutex, PLK_LZ);
    if (wb_fly)
        wb_reap(0); /* the writer's buffer back if written (a failed write stops eviction here) */
    lazy_rec *r = find(mesh, 1);
    if (!lz_ready || !r || (r->mesh == mesh)) { /* write failed meanwhile, table full, or already lazy */
        plk_unlock(&lz_mutex, PLK_LZ);
        return;
    }
    int e = ent_find(&h, sz);
    if (e < 0) {
        if (ent_n >= ENT_MAX) {
            static int warned;
            if (!warned++)
                sceClibPrintf("[lazy] cache index full, meshes stay in RAM\n");
            plk_unlock(&lz_mutex, PLK_LZ);
            return;
        }
        if (!wb_tried && !port_boot_done) {
            wb_tried = 1;
            wb_buf = warband_alloc_soft(WB_SIZE);
            wb_base = wb_abase = cache_end;
            wb_len = 0;
            wb_ent0 = ent_n;
        }
        uint32_t off = cache_end;
        int err = (uint64_t)off + total > 0xFFFFFFFFu;
        if (!err && wb_buf && total <= WB_SIZE) {
            /* whole entry into the buffer; if it does not fit, the buffer goes to the writer first */
            if (wb_len + total > WB_SIZE)
                err = wb_next() < 0;
            if (!err) {
                uint8_t *d = wb_buf + wb_len;
                for (int i = 0; i < 3; i++) {
                    if (sz[i])
                        memcpy(d, p[i], sz[i]);
                    d += sz[i];
                }
                wb_len += total;
                off += total;
            }
        } else if (!err) {
            if (wb_buf) /* entries below wb_base must be on the card (waits for the writer) */
                err = wb_flush() < 0;
            for (int i = 0; i < 3 && !err; i++) {
                if (sz[i] && sceIoPwrite(cache_fd, p[i], sz[i], off) != (int)sz[i])
                    err = 1;
                off += sz[i];
            }
            if (!err && wb_buf) {
                wb_base = wb_abase = off;
                wb_ent0 = ent_n + 1; /* this entry, added below */
            }
        }
        if (err) {
            sceClibPrintf("[lazy] cache write failed, stopping eviction\n");
            lz_ready = 0;
            plk_unlock(&lz_mutex, PLK_LZ);
            return;
        }
        e = ent_n;
        cache_ent *c = &ents[e];
        c->lo = h.low64;
        c->hi = h.high64;
        c->sz[0] = sz[0]; c->sz[1] = sz[1]; c->sz[2] = sz[2];
        c->off = cache_end;
        ent_map_add(e);
        ent_n++;
        cache_end = off;
        lz_dirty = 1;
        stat_written += total >> 10;
    } else {
        stat_reused += total >> 10;
    }
    if (!BIT_GET(ent_used, e)) {
        BIT_SET(ent_used, e);
        ref_bytes += total;
    }
    r->mesh = mesh;
    r->ent = (uint16_t)e;
    r->gamma = 0;
    r->lod = lod ? 1 : 0;
    if (lod) {
        stat_lod_n++;
        stat_lod_bytes += total;
    }
    for (int i = 0; i < 3; i++) {
        void **v = (void **)(mesh + vec_off[i]);
        if (v[0])
            free_warband(v[0]);
        v[0] = v[1] = v[2] = NULL;
    }
    lazy_count++;
    evict_seq++;
    lz_gen_bump();
    stat_evicted += total >> 10;
    stat_live += total >> 10;
    if ((lazy_count & 511) == 1)
        log_stats("evict");
    plk_unlock(&lz_mutex, PLK_LZ);
}

void lazymesh_evict(uint8_t *mesh) {
    lazymesh_evict_ex(mesh, LAZY_MIN, 0);
}

/* A cache entry failed its check: no index may be written this run, and the
 * one on disk goes now, so the next init starts fresh. Called under lz_mutex. */
static void index_drop(void) {
    lz_bad = 1;
    plk_lock(&lz_idx_mutex, PLK_LZIDX);
    sceIoRemove(INDEX_TMP);       /* first: init would promote a lone .tmp */
    sceIoRemove(INDEX_PATH);
    plk_unlock(&lz_idx_mutex, PLK_LZIDX);
}

/* Writes meshcache.idx once evictions have been quiet for QUIET_TICKS calls,
 * or right after startup loading is done. Call about once a second from a
 * thread that can block on I/O (main.c lz_commit thread; no longer the
 * remote-control thread). lz_mutex is held only for bookkeeping, never across I/O (except the
 * write-behind flush of the exit path during boot). full: write the boot buffers first (exit path). */
static int commit_failures;
static void lazymesh_commit_impl(int full) {
    static uint32_t last_seq, quiet;
    if (!lz_open || commit_failures >= 3)
        return;
    /* Nothing to write and no eviction since the last call: no lock at all (stale reads only
     * delay a commit by one call; everything is checked again under the lock). */
    if ((!lz_dirty || lz_bad) && evict_seq == last_seq)
        return;
    idx_hdr h;
    plk_lock(&lz_mutex, PLK_LZ);
    if (evict_seq != last_seq) {
        last_seq = evict_seq;
        quiet = 0;
    } else if (quiet < QUIET_TICKS) {
        quiet++;
    }
    int settled = lz_settled;
    int go = lz_dirty && !lz_bad && (quiet >= QUIET_TICKS || (settled && !settled_committed));
    if (go && wb_buf) {
        /* The index covers only data on the card. The periodic call does not wait for the card: it
         * takes back a written buffer and gives the filling one to an idle writer (without a writer it
         * writes it here); the rest is committed by a later call. The exit path writes everything. */
        if (full)
            wb_flush();
        else if (wb_reap(0) == 0 && wb_len && wb_handoff() < 0)
            wb_flush();
        if (wb_ent0 == idx_n_done) { /* nothing new on the card yet */
            go = 0;
            if (wb_failed) /* nothing more until the retry at boot done (that sets lz_dirty again) */
                lz_dirty = 0;
        }
    }
    if (go) {
        memset(&h, 0, sizeof(h));
        h.magic = IDX_MAGIC;
        h.ver = IDX_VER;
        h.n = wb_buf ? wb_ent0 : ent_n;
        h.committed = wb_buf ? wb_base : cache_end;
        h.gen = data_gen;
        /* Before loading is done this run has not referenced everything yet. */
        h.ref = settled || ref_bytes > loaded_ref ? ref_bytes : loaded_ref;
        if (h.ref > h.committed)
            h.ref = h.committed;
        lz_dirty = wb_buf && !wb_failed && wb_ent0 < ent_n; /* write-behind: the rest later */
    }
    plk_unlock(&lz_mutex, PLK_LZ);
    if (!go)
        return;

    /* ents[0, h.n) do not change any more; evictions may append behind them. */
    const char *err = NULL;
    int ret = sceIoSyncByFd(cache_fd, 0);
    if (ret < 0) {
        err = "data sync";
    } else {
        h.chk = index_chk(&h, ents, h.n);
        SceUID fd = sceIoOpen(INDEX_TMP, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
        if (fd < 0) {
            err = "open";
            ret = fd;
        } else {
            int len = h.n * sizeof(cache_ent);
            if ((ret = sceIoWrite(fd, &h, sizeof(h))) != (int)sizeof(h) ||
                (len && (ret = sceIoWrite(fd, ents, len)) != len))
                err = "write";
            else if ((ret = sceIoSyncByFd(fd, 0)) < 0)
                err = "sync";
            int c = sceIoClose(fd);
            if (c < 0 && !err)
                err = "close", ret = c;
        }
    }
    /* index_drop sets lz_bad before it takes lz_idx_mutex, so a drop either sees the renamed
     * index and removes it, or this sees lz_bad and installs nothing. */
    plk_lock(&lz_idx_mutex, PLK_LZIDX);
    if (lz_bad) {
        sceIoRemove(INDEX_TMP);
        plk_unlock(&lz_idx_mutex, PLK_LZIDX);
        return;
    }
    if (!err) {
        sceIoRemove(INDEX_PATH);
        if ((ret = sceIoRename(INDEX_TMP, INDEX_PATH)) < 0)
            err = "rename";
    }
    if (err)
        sceIoRemove(INDEX_TMP);
    plk_unlock(&lz_idx_mutex, PLK_LZIDX);
    plk_lock(&lz_mutex, PLK_LZ);
    if (err) {
        lz_dirty = 1;
        commit_failures++;
    } else {
        idx_n_done = (int)h.n;
        if (settled)
            settled_committed = 1;
    }
    uint32_t written = stat_written, reused = stat_reused;
    plk_unlock(&lz_mutex, PLK_LZ);
    if (err)
        sceClibPrintf("[lazy] cache index commit failed (%s: 0x%08X)\n", err, ret);
    else
        sceClibPrintf("[lazy] cache index committed: %u entries, %u KB, %u KB used; this run wrote %u KB, reused %u KB\n",
                      h.n, h.committed >> 10, h.ref >> 10, written, reused);
}

/* Commit thread, once a second. Skipped while another commit runs. */
void lazymesh_commit(void) {
    if (__sync_lock_test_and_set(&lz_commit_busy, 1))
        return;
    wb_boot_done(); /* free the write buffers once boot is done */
    hot_flush(); /* the hot list saved at the last setup done */
    lazymesh_commit_impl(0);
    __sync_lock_release(&lz_commit_busy);
}

/* Exit path (GL thread, remote quit): waits up to max_ms for a running commit, then commits
 * once more (same conditions as the periodic call; during boot the write buffers go to the card
 * first). */
void lazymesh_commit_final(unsigned max_ms) {
    for (unsigned waited = 0; __sync_lock_test_and_set(&lz_commit_busy, 1); waited += 5) {
        if (waited >= max_ms)
            return;
        sceKernelDelayThread(5000);
    }
    lazymesh_commit_impl(1);
    __sync_lock_release(&lz_commit_busy);
}

static void (*remove_gamma_orig)(uint8_t *mesh);

/* fill_buffers' pre-scan memo. lazymesh_need takes the lock and probes the table for each of
 * the ~960 records a frame (1.3 us each at 53v53), although in battle nothing is lazy any more.
 * A mesh whose whole base chain was found resident is remembered with the generation lz_gen; the
 * next scan skips it while lz_gen is unchanged. lz_gen moves whenever residency can get worse:
 * every eviction (a mesh becomes lazy) and every destroyed mesh (a new mesh at the same address
 * may have another base chain). A reload only makes more meshes resident. Off: nolazymemo. */
#define LZM_N 2048
static int lzmemo_on;
static volatile uint32_t lz_gen = 1;
static struct { uint8_t *m; uint32_t g; } lzm[LZM_N]; /* 16 KB */
volatile uint32_t lz_memo_hit, lz_memo_miss, lz_memo_bump;
static void lz_gen_bump(void) {
    __sync_fetch_and_add(&lz_gen, 1);
    lz_memo_bump++;
}

/* ---- re-eviction (memgov.c G1) ----------------------------------------------------------------
 * A reloaded mesh used to stay in RAM for the rest of the session (measured: reloaded 4 -> 10.8 MB in
 * 15 min). rel[] remembers every reloaded mesh (its cache entry, and whether it was ever needed
 * outside a mission). At the next mission setup, right after clear_all freed the old scene,
 * lazymesh_reevict() empties those needed only inside missions again, when their data still hashes
 * to the cache entry (no card write; a mesh changed since the reload stays). Every reader of mesh
 * vectors reloads through the hooks above (create_copy, reference copies and meta meshes, merges,
 * render with an empty face owner, fill_buffers' chain walk); the mission's own copies died in
 * clear_all, and anything built outside a mission has stamped its meshes (lazymesh_need).
 * Under lz_mutex. */
#define REL_SIZE 16384
typedef struct {
    uint8_t *mesh;                /* NULL free, (uint8_t *)1 deleted */
    uint16_t ent;
    uint8_t lod;
    uint8_t map_used;             /* needed (reloaded or looked up) outside a mission */
} rel_rec;
static rel_rec rel[REL_SIZE];
extern volatile int memgov_in_mission;
#include "hitch.h"

/* ---- re-eviction of meshes changed only by the gamma pass ------------------------------
 * A mesh evicted at load whose rglMesh::remove_gamma_from_vertex_colors was deferred (lazy_rec
 * gamma) gets the pass right after its reload, so its data no longer hashes to its cache entry:
 * the re-eviction above counted it "changed" and it stayed in RAM for the rest of the session (one
 * session, castle_2 siege after two field battles: 76 such meshes, 2.5 MB). Here the reload also
 * keeps a 32-bit key of the data as it is right after the pass (rel_gh, same index as rel[]). At
 * re-eviction a mesh whose data still has exactly that key (same sizes, nothing written since) is
 * emptied with lazy_rec gamma = 1: its next reload reads the cache entry (the data before the pass,
 * checked by its XXH3_128 key as always) and runs the same pass again, i.e. the data the engine had.
 * The pass reads only the corner colours (byte flag +0x191, corners +0x154, stride 72, +60) and
 * powf with constant arguments. Off: ux0:data/warband/nolzgamma (the earlier behaviour). */
static uint32_t rel_gh[REL_SIZE]; /* 64 KB */
static int lz_gamma_on = -1;
static int gamma_re_on(void) {
    if (lz_gamma_on < 0)
        lz_gamma_on = !port_flag("nolzgamma");
    return lz_gamma_on;
}
static inline uint32_t gh_key(const XXH128_hash_t *h) {
    uint32_t k = (uint32_t)h->low64 ^ (uint32_t)(h->high64 >> 32);
    return k ? k : 1;
}
static uint32_t gamma_key_now(uint8_t *mesh, const uint32_t sz[3]) {
    void *p[3];
    for (int k = 0; k < 3; k++)
        p[k] = *(void **)(mesh + vec_off[k]);
    XXH128_hash_t h;
    hash_vecs(p, sz, &h);
    return gh_key(&h);
}

static rel_rec *rel_find(uint8_t *mesh, int insert) {
    uint32_t h = ((uintptr_t)mesh >> 4) * 2654435761u;
    rel_rec *tomb = NULL;
    for (unsigned i = 0; i < REL_SIZE; i++) {
        rel_rec *r = &rel[(h + i) & (REL_SIZE - 1)];
        if (r->mesh == mesh)
            return r;
        if (r->mesh == (uint8_t *)1) {
            if (!tomb) tomb = r;
            continue;
        }
        if (!r->mesh)
            return insert ? (tomb ? tomb : r) : NULL;
    }
    return insert ? tomb : NULL;
}

static void rel_drop(rel_rec *x) {
    const cache_ent *c = &ents[x->ent];
    uint32_t kb = (c->sz[0] + c->sz[1] + c->sz[2]) >> 10;
    rel_kb = rel_kb > kb ? rel_kb - kb : 0;
    if (rel_n)
        rel_n--;
    x->mesh = (uint8_t *)1;
    rel_gh[x - rel] = 0;
}

/* ---- one pread per mesh ------------------------------------------------------------------
 * An entry's three vectors lie back to back on the card (corners, vertices, faces, written in that
 * order at evict time). Measured: 732 preads for 244 meshes in a field load, 1.78 ms each, about
 * 0.75 ms of it per call whatever the size (fit over the size classes: ~0.75 ms + ~0.11 ms/KB).
 * Here the whole entry is read with one pread into one buffer, the same XXH3_128 key is checked over
 * it (XXH3 over the concatenation = the streamed hash of the three vectors, host test c48_test.c),
 * the vertex and face vectors get their own blocks (copied out), and the first non-empty vector keeps
 * the buffer, shrunk to its size (newlib splits a shrink in place). The engine gets three separate
 * blocks of the same sizes as before. Off: ux0:data/warband/nolzone (three preads, as before). */
static int lz_one_on = 1;
typedef struct {
    uint32_t us_m, us_p, n_p, us_h;
} lzr_t;
#define LZ_NOW() sceKernelGetProcessTimeLow()

/* Reads cache entry c into buf[3] (NULL for an empty vector) and checks its key. soft: blocks from
 * warband_alloc_soft (prefetch worker), else malloc_warband. timed: fills t. Returns 1 ok, 0 no
 * memory or read failed, -1 hash mismatch; on failure nothing stays allocated. Takes no lock (but
 * cache_pread takes lz_mutex for an entry still in the write buffer). */
static int entry_read(const cache_ent *c, void *buf[3], int soft, int timed, lzr_t *t) {
    buf[0] = buf[1] = buf[2] = NULL;
    uint32_t total = c->sz[0] + c->sz[1] + c->sz[2];
    if (!total)
        return 0;
    XXH128_hash_t h;
    if (lz_one_on) {
        int k = c->sz[0] ? 0 : c->sz[1] ? 1 : 2; /* first non-empty vector: its data starts the buffer */
        uint32_t a = timed ? LZ_NOW() : 0;
        uint8_t *big = soft ? warband_alloc_soft(total) : malloc_warband(total);
        uint32_t b = timed ? LZ_NOW() : 0;
        int got = big ? cache_pread(big, total, c->off, !soft) : -1;
        if (timed) {
            t->us_m += b - a;
            t->us_p += LZ_NOW() - b;
            t->n_p++;
        }
        if (!big || got != (int)total) {
            if (big)
                free_warband(big);
            return 0;
        }
        uint32_t h0 = timed ? LZ_NOW() : 0;
        h = XXH3_128bits(big, total);
        if (timed)
            t->us_h += LZ_NOW() - h0;
        if (h.low64 != c->lo || h.high64 != c->hi) {
            free_warband(big);
            return -1;
        }
        uint32_t off = c->sz[k];
        for (int i = k + 1; i < 3; i++) {
            if (!c->sz[i])
                continue;
            buf[i] = soft ? warband_alloc_soft(c->sz[i]) : malloc_warband(c->sz[i]);
            if (!buf[i]) {
                for (int j = 0; j < 3; j++)
                    if (buf[j])
                        free_warband(buf[j]);
                free_warband(big);
                buf[0] = buf[1] = buf[2] = NULL;
                return 0;
            }
            memcpy(buf[i], big + off, c->sz[i]);
            off += c->sz[i];
        }
        if (total > c->sz[k]) {
            if (soft) {
                big = warband_shrink_soft(big, c->sz[k]);
            } else {
                void *q = realloc_warband(big, c->sz[k]);
                if (q) /* NULL (spill mode, no room for the copy): the block keeps its slack */
                    big = q;
            }
        }
        buf[k] = big;
        return 1;
    }
    uint32_t off = c->off;
    for (int i = 0; i < 3; i++) {
        if (!c->sz[i])
            continue;
        uint32_t a = timed ? LZ_NOW() : 0;
        buf[i] = soft ? warband_alloc_soft(c->sz[i]) : malloc_warband(c->sz[i]);
        uint32_t b = timed ? LZ_NOW() : 0;
        int got = buf[i] ? cache_pread(buf[i], c->sz[i], off, !soft) : -1;
        if (timed) {
            t->us_m += b - a;
            t->us_p += LZ_NOW() - b;
            t->n_p++;
        }
        if (!buf[i] || got != (int)c->sz[i]) {
            for (int j = 0; j <= i; j++)
                if (buf[j])
                    free_warband(buf[j]);
            buf[0] = buf[1] = buf[2] = NULL;
            return 0;
        }
        off += c->sz[i];
    }
    uint32_t h0 = timed ? LZ_NOW() : 0;
    hash_vecs(buf, c->sz, &h);
    if (timed)
        t->us_h += LZ_NOW() - h0;
    if (h.low64 != c->lo || h.high64 != c->hi) {
        for (int j = 0; j < 3; j++)
            if (buf[j])
                free_warband(buf[j]);
        buf[0] = buf[1] = buf[2] = NULL;
        return -1;
    }
    return 1;
}

/* prefetch (below): a buffer set the worker read and checked for this entry, or 0 */
static int pf_take(unsigned ent, void *buf[3]);
static void hot_note(unsigned ent);
static volatile int hot_rec_on;
static volatile uint32_t pfs_hit, pfs_hit_b;

/* c87.c c87_fb_after: reloads that left a mesh empty (any thread) */
volatile uint32_t lz_reload_fail_n;

/* Brings the data of one mesh back. Returns 1 if the mesh was lazy. */
static int reload_one(uint8_t *mesh) {
    uint32_t hz_t0 = sceKernelGetProcessTimeLow();
    lazy_rec *r = find(mesh, 0);
    if (!r)
        return 0;
    const cache_ent *c = &ents[r->ent];
    if (BIT_GET(ent_bad, r->ent))  /* failed its check before: stays empty */
        return 0;
    uint32_t total = c->sz[0] + c->sz[1] + c->sz[2];
    void *buf[3] = { NULL, NULL, NULL };
    /* [loadprof]: inside the load window malloc, pread and hash are timed apart */
    int lpw = lp_win;
    lzr_t lt = { 0, 0, 0, 0 };
    int from_pf = pf_take(r->ent, buf);
    if (from_pf) {
        pfs_hit++;
        pfs_hit_b += total;
    } else {
        int rc = entry_read(c, buf, 0, lpw, &lt);
        if (rc == 0) {
            lz_reload_fail_n++;
            sceClibPrintf("[lazy] reload failed (%u bytes), mesh %p stays empty\n", total, mesh);
            return 0;
        }
        if (rc < 0) {
            lz_reload_fail_n++;
            sceClibPrintf("[lazy] cache entry %u hash mismatch, mesh %p stays empty, index dropped\n",
                          (unsigned)r->ent, mesh);
            BIT_SET(ent_bad, r->ent);
            index_drop();
            return 0;
        }
    }
    pg3_m2m_barrier(); /* no queued merge may be reading this mesh's vectors */
    for (int i = 0; i < 3; i++) {
        void **v = (void **)(mesh + vec_off[i]);
        v[0] = buf[i];
        v[1] = v[2] = buf[i] ? (uint8_t *)buf[i] + c->sz[i] : NULL;
    }
    int gamma = r->gamma;
    if (r->lod) {
        stat_lod_rel_n++;
        stat_lod_rel_bytes += total;
    }
    int ent = r->ent, lod = r->lod;
    r->mesh = (uint8_t *)1;
    lazy_count--;
    stat_reloaded += total >> 10;
    stat_live -= total >> 10;
    uint32_t gk = 0;
    if (gamma && remove_gamma_orig) {
        remove_gamma_orig(mesh);
        if (gamma_re_on()) /* the key of the data right after the pass */
            gk = gamma_key_now(mesh, c->sz);
    }
    {
        rel_rec *x = rel_find(mesh, 1);
        if (x) {
            if (x->mesh != mesh) {
                rel_kb += total >> 10;
                rel_n++;
            }
            x->mesh = mesh;
            x->ent = (uint16_t)ent;
            x->lod = (uint8_t)lod;
            x->map_used = !memgov_in_mission;
            rel_gh[x - rel] = gk;
        }
    }
    if (hot_rec_on)
        hot_note((unsigned)ent); /* learned for the next load of this site */
    uint32_t hz_d = sceKernelGetProcessTimeLow() - hz_t0;
    hz_us[HZ_LAZY] += hz_d;
    hz_n[HZ_LAZY] += total >> 10;
    if (lpw)
        lp_lazy_note(total, lod, hz_d, lt.us_m, lt.us_p, lt.n_p, lt.us_h);
    return 1;
}

/* Reloaded data resident now (KB). */
uint32_t lazymesh_resident_kb(void) {
    return rel_kb;
}

/* "seen" stamps for the in-mission re-eviction (memgov.c relief): every mesh the GL thread's
 * fill_buffers pre-scan or the game thread's rglMesh::render meets stamps itself and its base chain
 * with the current epoch (lock-free byte store into a 64 K hashed table; memgov_frame advances the
 * epoch every 64 game frames). A collision only keeps a mesh resident. */
static volatile uint8_t lz_seen[65536];
static volatile uint8_t lz_epoch = 1;
static inline void lz_stamp(uint8_t *m) {
    uint8_t e = lz_epoch;
    for (int d = 0; m && d < 8; d++) {
        lz_seen[(((uint32_t)(uintptr_t)m >> 4) * 2654435761u) >> 16] = e;
        if (m[OFF_OWN_F] && m[OFF_OWN_C])
            break;
        m = *(uint8_t **)(m + OFF_BASE);
    }
}
static inline int lz_recent(const uint8_t *m, unsigned ticks) {
    uint8_t s = lz_seen[(((uint32_t)(uintptr_t)m >> 4) * 2654435761u) >> 16];
    return s && (uint8_t)(lz_epoch - s) <= ticks;
}
void lazymesh_epoch_tick(void) {
    uint8_t e = (uint8_t)(lz_epoch + 1);
    lz_epoch = e ? e : 1;
}

#include "memgov.h"
/* mission bit 0 clear: G1; set: inside a mission (memgov relief), meshes seen in the last 2 epochs
 * stay. Bit 1 (LZ_REEVICT_KEEP_LOD): far LOD meshes (.lod3/.lod4) stay resident. */
int lazymesh_reevict(lazy_reevict_t *o, int flags) {
    int mission = flags & 1, keep_lod = flags & LZ_REEVICT_KEEP_LOD;
    memset(o, 0, sizeof(*o));
    if (!lz_ready || !lz_open)
        return 0;
    uint32_t t0 = sceKernelGetProcessTimeLow();
    plk_lock(&lz_mutex, PLK_LZ);
    for (unsigned i = 0; i < REL_SIZE; i++) {
        rel_rec *x = &rel[i];
        uint8_t *mesh = x->mesh;
        if (!mesh || mesh == (uint8_t *)1)
            continue;
        if (x->map_used) {
            o->map_used++;
            continue;
        }
        if (mission && lz_recent(mesh, 2)) {
            o->visible++;
            continue;
        }
        if (keep_lod && x->lod) {
            o->lod_kept++;
            continue;
        }
        if (!mesh[OFF_OWN_F] || !mesh[OFF_OWN_C]) { /* does not own its vectors any more */
            o->not_owner++;
            continue;
        }
        const cache_ent *c = &ents[x->ent];
        if (BIT_GET(ent_bad, x->ent)) {
            o->changed++;
            continue;
        }
        uint32_t sz[3];
        void *p[3];
        for (int k = 0; k < 3; k++) {
            void **v = (void **)(mesh + vec_off[k]);
            p[k] = v[0];
            sz[k] = (uintptr_t)v[1] - (uintptr_t)v[0];
        }
        if (sz[0] != c->sz[0] || sz[1] != c->sz[1] || sz[2] != c->sz[2] || !(sz[0] | sz[1] | sz[2])) {
            o->changed++;
            o->ch_size++;
            o->ch_kb += (sz[0] + sz[1] + sz[2]) >> 10;
            continue;
        }
        XXH128_hash_t h;
        hash_vecs(p, sz, &h);
        int regamma = 0;
        if (h.low64 != c->lo || h.high64 != c->hi) {
            /* changed only by the gamma pass at its reload: emptied, the next reload redoes it */
            uint32_t gk = rel_gh[x - rel];
            if (!gk || !gamma_re_on() || gh_key(&h) != gk) {
                o->changed++; /* changed since the reload (vertex colours...): stays in RAM */
                o->ch_gamma += gk != 0;
                o->ch_kb += (sz[0] + sz[1] + sz[2]) >> 10;
                continue;
            }
            regamma = 1;
        }
        lazy_rec *r = find(mesh, 1);
        if (!r || r->mesh == mesh) /* table full (or already lazy: cannot happen) */
            continue;
        r->mesh = mesh;
        r->ent = x->ent;
        r->gamma = (uint8_t)regamma;
        r->lod = x->lod;
        for (int k = 0; k < 3; k++) {
            void **v = (void **)(mesh + vec_off[k]);
            if (v[0])
                free_warband(v[0]);
            v[0] = v[1] = v[2] = NULL;
        }
        uint32_t kb = (sz[0] + sz[1] + sz[2]) >> 10;
        lazy_count++;
        stat_live += kb;
        stat_reevicted += kb;
        o->n++;
        o->kb += kb;
        if (x->lod)
            o->lod_n++;
        if (regamma) {
            o->gamma_n++;
            o->gamma_kb += kb;
        }
        rel_drop(x);
    }
    if (o->n)
        lz_gen_bump(); /* fill_buffers' memo: these meshes are lazy again */
    plk_unlock(&lz_mutex, PLK_LZ);
    o->hash_ms = (sceKernelGetProcessTimeLow() - t0) / 1000;
    return (int)o->n;
}

/* G2 (memgov.c): the epoch moves on by n, so stamps from before (the mission just left) are older
 * than the 2 epochs the recency bit keeps; the map frames until G2 stamp with the new epoch. */
void lazymesh_epoch_skip(int n) {
    while (n-- > 0)
        lazymesh_epoch_tick();
}

/* [mem] line: reloaded data resident now, split into needed outside a mission (map_used, never
 * re-evicted) and mission-only (G1, G2, relief candidates). KB from the cache entry sizes. */
void lazymesh_split_kb(uint32_t *map_kb, uint32_t *mis_kb, uint32_t *map_n, uint32_t *mis_n) {
    uint32_t mk = 0, sk = 0, mn = 0, sn = 0;
    if (lz_open) {
        plk_lock(&lz_mutex, PLK_LZ);
        for (unsigned i = 0; i < REL_SIZE; i++) {
            const rel_rec *x = &rel[i];
            if (!x->mesh || x->mesh == (uint8_t *)1)
                continue;
            const cache_ent *c = &ents[x->ent];
            uint32_t b = c->sz[0] + c->sz[1] + c->sz[2];
            if (x->map_used)
                mk += b, mn++;
            else
                sk += b, sn++;
        }
        plk_unlock(&lz_mutex, PLK_LZ);
    }
    *map_kb = mk >> 10;
    *mis_kb = sk >> 10;
    *map_n = mn;
    *mis_n = sn;
}

/* measurement only (no freeing yet): GPU buffers that
 * rglRenderer::fill_buffers keeps in the data-owner meshes (VB id +0x214, IB id +0x238; the GLuint is
 * vitaGL's vbo*: ptr, size, alloc_func, last_frame) for the meshes the lazy tables know: evicted now
 * (table[]) and reloaded (rel[]). Idle: last drawn more than idle_frames vitaGL frames ago. Reads only
 * (under lz_mutex, so no mesh in the tables is destroyed meanwhile). */
extern uint32_t vgl_framecount; /* vitaGL gxm.c */
static void glbuf_one(const uint8_t *m, int evicted, uint32_t idle_frames, lz_glbuf_t *o) {
    uint32_t now = vgl_framecount;
    for (int k = 0; k < 2; k++) {
        uintptr_t id = *(const uint32_t *)(m + (k ? 0x238 : 0x214));
        if (!id || (id & 3))
            continue;
        const uint32_t *b = (const uint32_t *)id; /* ptr, size, alloc_func, last_frame */
        int32_t sz = (int32_t)b[1];
        uint32_t lf = b[3];
        uint32_t by = sz > 0 && sz < (64 << 20) ? (uint32_t)sz : 0;
        o->n++;
        o->bytes += by;
        if (evicted) {
            o->ev_n++;
            o->ev_bytes += by;
        } else if (lf == 0xFFFFFFFFu || now - lf > idle_frames) {
            o->idle_n++;
            o->idle_bytes += by;
        }
    }
}
void lazymesh_glbuf_stats(lz_glbuf_t *o, uint32_t idle_frames) {
    memset(o, 0, sizeof(*o));
    if (!lz_open)
        return;
    plk_lock(&lz_mutex, PLK_LZ);
    for (unsigned i = 0; i < TABLE_SIZE; i++) {
        const uint8_t *m = table[i].mesh;
        if (m && m != (uint8_t *)1) {
            o->meshes++;
            glbuf_one(m, 1, idle_frames, o);
        }
    }
    for (unsigned i = 0; i < REL_SIZE; i++) {
        const uint8_t *m = rel[i].mesh;
        if (m && m != (uint8_t *)1) {
            o->meshes++;
            glbuf_one(m, 0, idle_frames, o);
        }
    }
    plk_unlock(&lz_mutex, PLK_LZ);
}

/* c87.c: is this mesh's data on the card now (lazy, reloaded by the fill_buffers pre-scan when
 * drawn)? Then sz = the three vector sizes the reload will install (cache entry). 0: resident (or not a
 * lazy mesh). Under lz_mutex. */
int lazymesh_evicted_sizes(uint8_t *mesh, uint32_t sz[3]) {
    if (!lz_open || !lazy_count || !mesh)
        return 0;
    int r = 0;
    plk_lock(&lz_mutex, PLK_LZ);
    lazy_rec *x = find(mesh, 0);
    if (x && x->mesh == mesh && !BIT_GET(ent_bad, x->ent)) {
        const cache_ent *c = &ents[x->ent];
        sz[0] = c->sz[0];
        sz[1] = c->sz[1];
        sz[2] = c->sz[2];
        r = 1;
    }
    plk_unlock(&lz_mutex, PLK_LZ);
    return r;
}

/* Reloads mesh and every base mesh it shares data with. */
void lazymesh_need(uint8_t *mesh) {
    if (!mesh || !lazy_count)
        return;
    plk_lock(&lz_mutex, PLK_LZ);
    int stamp = !memgov_in_mission; /* meshes needed outside a mission are never re-evicted */
    for (int depth = 0; mesh && depth < 8; depth++) {
        if (!reload_one(mesh) && hot_rec_on) { /* a reloaded mesh still resident counts too */
            rel_rec *x = rel_find(mesh, 0);
            if (x)
                hot_note(x->ent);
        }
        if (stamp) {
            rel_rec *x = rel_find(mesh, 0);
            if (x)
                x->map_used = 1;
        }
        if (mesh[OFF_OWN_F] && mesh[OFF_OWN_C])
            break;
        mesh = *(uint8_t **)(mesh + OFF_BASE);
    }
    static uint32_t last_logged;
    int log_now = 0;
    if (stat_reloaded > last_logged + 4096) {
        last_logged = stat_reloaded;
        log_now = 1;
    }
    plk_unlock(&lz_mutex, PLK_LZ);
    if (log_now)
        log_stats("reload"); /* after the unlock (reads without the lock, a log line only) */
}

/* lazymesh_need with the memo (fill_buffers pre-scan, GL thread) */
static void lazymesh_need_memo(uint8_t *mesh) {
    if (!mesh || !lazy_count)
        return;
    lz_stamp(mesh);
    uint32_t h = ((uint32_t)(uintptr_t)mesh >> 4) * 2654435761u >> 21; /* 11 bits */
    uint32_t g = lz_gen;
    __sync_synchronize();
    if (lzm[h].m == mesh && lzm[h].g == g) {
        lz_memo_hit++;
        return;
    }
    lz_memo_miss++;
    lazymesh_need(mesh);
    /* same walk as lazymesh_need: remember only if nothing on it is lazy now */
    int all = 1;
    plk_lock(&lz_mutex, PLK_LZ);
    uint8_t *x = mesh;
    for (int depth = 0; x && depth < 8; depth++) {
        if (find(x, 0)) {
            all = 0;
            break;
        }
        if (x[OFF_OWN_F] && x[OFF_OWN_C])
            break;
        x = *(uint8_t **)(x + OFF_BASE);
    }
    plk_unlock(&lz_mutex, PLK_LZ);
    if (all) {
        lzm[h].m = mesh;
        lzm[h].g = g; /* read before the walk: an eviction since then makes this entry stale */
    }
}

/* rglMesh destructor: forget the record so a new mesh at the same address
 * is not filled with stale data. */
void lazymesh_forget(uint8_t *mesh) {
    if (!lazy_count && !rel_n) /* review: rel_kb can be 0 with live records (meshes < 1 KB) */
        return;
    lz_gen_bump(); /* a new mesh at this address may have another base chain */
    plk_lock(&lz_mutex, PLK_LZ);
    lazy_rec *r = find(mesh, 0);
    if (r) {
        const cache_ent *c = &ents[r->ent];
        stat_live -= (c->sz[0] + c->sz[1] + c->sz[2]) >> 10;
        r->mesh = (uint8_t *)1;
        lazy_count--;
    }
    rel_rec *x = rel_find(mesh, 0); /* a destroyed mesh is no re-eviction candidate */
    if (x)
        rel_drop(x);
    plk_unlock(&lz_mutex, PLK_LZ);
}

/* ---- prefetch worker -------------------------------------------------------------------
 * Measured: during setup_battle_scene the game thread reads 227-244 lazy meshes back (5.5-6.3 MB,
 * 1.3-1.4 s), mostly in mob_entities, create_agent and equip_agent, while 2 of the 3 cores idle (no
 * frame is drawn during the setup). Terrain building comes first (1.3 s field, 5.8 s siege).
 *  - Hot list: every cache entry a mesh needed during a setup (reloaded, or reloaded earlier and still
 *    resident) is noted in first-need order (key lo64, at most HOT_CAP). At setup done the list is
 *    saved by the lz_commit thread to ux0:data/warband/lzhot.bin: a slot per site (HOT_SLOTS, least
 *    recently saved replaced) and slot 0 for "the last mission". Only XXH3 keys of the port's own
 *    mesh cache, no game data. A slot is checked by its XXH3_64 (a torn write is ignored).
 *  - Job: memgov G1 (old scene freed, re-eviction done) starts it with a byte budget. The worker
 *    (thread lz_prefetch, priority 165, below the engine's 159) reads the site's slot (else the last
 *    mission's, at half the budget), maps the keys to cache entries that are lazy now, and reads them
 *    in list order with entry_read (one pread, XXH3 check) into newlib blocks from
 *    warband_alloc_soft. The budget bounds the bytes read and not yet taken; memgov sets it from
 *    newlib free at G1 and from the terrain prediction at set_key (0 for sieges/towns until then).
 *  - Hand-over: reload_one (under lz_mutex, any thread) asks pf_take for its entry: a READY set is
 *    taken as is (the data was checked against the same key); an entry being read is waited for (200
 *    us sleeps, at most PF_WAIT_US, then the game thread reads it itself and the worker frees its
 *    copy); a queued one is skipped by the worker and read by the caller. Locks: pf_mutex (slots) is
 *    never held across I/O, malloc or a sleep; lz_mutex -> pf_mutex is the only nesting; the worker
 *    takes lz_mutex only to map keys, never while a read is in flight.
 *  - End: lazymesh_pf_end (setup done) stops the job; the worker frees every set not taken.
 * Off: ux0:data/warband/nolzpf (no thread, no prefetch; the hot list is still learned). */
#define PF_MAX       1024
#define PF_WAIT_US   1500000u
#define PF_PRIO      165
#define HOT_PATH     DATA_PATH "lzhot.bin"
#define HOT_MAGIC    0x54484C4Cu /* "LLHT" */
#define HOT_VER      1
#define HOT_SLOTS    48
#define HOT_CAP      1024
#define HOT_DIR_OFF  32
#define HOT_DATA_OFF 4096
#define HOT_EMPTY    (-2)
#define HOT_LAST     (-1)

typedef struct {
    int32_t site;
    uint32_t n, seq, pad;
    uint64_t chk;
} hot_dir_t;
typedef struct {
    uint32_t magic, ver, slots, cap, pad[4];
} hot_hdr_t;
_Static_assert(sizeof(hot_dir_t) == 24, "hot_dir_t size");
_Static_assert(sizeof(hot_hdr_t) == 32, "hot_hdr_t size");
_Static_assert(HOT_DIR_OFF + HOT_SLOTS * sizeof(hot_dir_t) <= HOT_DATA_OFF, "lzhot.bin directory");

enum { PF_NONE, PF_QUEUED, PF_READING, PF_READY, PF_TAKEN, PF_FAILED, PF_SKIPPED };
typedef struct {
    uint16_t ent;
    volatile uint8_t st;
    volatile uint8_t abandon;
    void *buf[3];
} pf_slot_t;
static pf_slot_t pf[PF_MAX];
static uint16_t pf_of_ent[ENT_MAX];      /* slot + 1 in the running job (pf_mutex) */
static int pf_n;
static volatile int pf_live, pf_stop, pf_busy;
static volatile uint32_t pf_budget, pf_held;
static SceKernelLwMutexWork pf_mutex, hot_io_mutex;
static SceUID pf_sema = -1;
static int pf_on = -1, pf_ok;
static int pf_site;
/* last job (the [lzpf] line, [loadprof] c48 line) */
static uint32_t pfs_listed, pfs_queued, pfs_read, pfs_read_b, pfs_read_us, pfs_wait, pfs_wait_us, pfs_skip,
    pfs_unused, pfs_unused_b, pfs_fail, pfs_bwait, pfs_budget_max, pfs_lazy_ms;
static const char *pfs_src = "none";
static int pfs_done;

/* hot list of the running setup (lz_mutex) and the one waiting to be saved (pf_mutex) */
static uint64_t hot_rec[HOT_CAP];
static int hot_rec_n, hot_rec_site;
static uint8_t hot_rec_seen[ENT_MAX / 8];
static uint64_t hot_save[HOT_CAP];
static int hot_save_n, hot_save_site;
static volatile int hot_save_pending;
/* lzhot.bin directory in RAM (hot_io_mutex) */
static hot_dir_t hot_dir[HOT_SLOTS];
static int hot_loaded;
static uint32_t hot_seq;
static uint64_t pf_keys[HOT_CAP];

static void hot_note(unsigned ent) {
    if (ent >= ENT_MAX || BIT_GET(hot_rec_seen, ent))
        return;
    BIT_SET(hot_rec_seen, ent);
    if (hot_rec_n < HOT_CAP)
        hot_rec[hot_rec_n++] = ents[ent].lo;
}

static uint64_t hot_chk(const uint64_t *k, uint32_t n, int32_t site) {
    return XXH3_64bits_withSeed(k, (size_t)n * 8, (uint64_t)(uint32_t)site * 0x9E3779B97F4A7C15ull + n);
}

/* hot_io_mutex held. Reads (or creates in RAM) the directory. */
static void hot_load_dir(void) {
    if (hot_loaded)
        return;
    hot_loaded = 1;
    for (int i = 0; i < HOT_SLOTS; i++)
        hot_dir[i].site = HOT_EMPTY, hot_dir[i].n = 0, hot_dir[i].seq = 0, hot_dir[i].chk = 0;
    SceUID fd = sceIoOpen(HOT_PATH, SCE_O_RDONLY, 0);
    if (fd < 0)
        return;
    hot_hdr_t h;
    hot_dir_t d[HOT_SLOTS];
    if (sceIoPread(fd, &h, sizeof(h), 0) == (int)sizeof(h) && h.magic == HOT_MAGIC && h.ver == HOT_VER &&
        h.slots == HOT_SLOTS && h.cap == HOT_CAP &&
        sceIoPread(fd, d, sizeof(d), HOT_DIR_OFF) == (int)sizeof(d)) {
        for (int i = 0; i < HOT_SLOTS; i++) {
            if (d[i].n > HOT_CAP)
                continue;
            hot_dir[i] = d[i];
            if (d[i].seq > hot_seq)
                hot_seq = d[i].seq;
        }
    }
    sceIoClose(fd);
}

/* hot_io_mutex held. Keys of the slot for site (n, 0 if none or damaged). */
static int hot_read_slot(int32_t site, uint64_t *out) {
    int s = -1;
    for (int i = 0; i < HOT_SLOTS; i++)
        if (hot_dir[i].site == site && hot_dir[i].n) {
            s = i;
            break;
        }
    if (s < 0)
        return 0;
    uint32_t n = hot_dir[s].n;
    SceUID fd = sceIoOpen(HOT_PATH, SCE_O_RDONLY, 0);
    if (fd < 0)
        return 0;
    int ok = sceIoPread(fd, out, n * 8, HOT_DATA_OFF + (SceOff)s * HOT_CAP * 8) == (int)(n * 8);
    sceIoClose(fd);
    if (!ok || hot_chk(out, n, site) != hot_dir[s].chk)
        return 0;
    return (int)n;
}

/* lz_commit thread (lazymesh_commit): writes a list saved at setup done. */
static void hot_flush(void) {
    if (!hot_save_pending)
        return;
    __sync_synchronize();
    sceKernelLockLwMutex(&hot_io_mutex, 1, NULL);
    hot_load_dir();
    SceUID fd = sceIoOpen(HOT_PATH, SCE_O_RDWR | SCE_O_CREAT, 0777);
    int ok = fd >= 0;
    if (ok) {
        hot_hdr_t h;
        SceOff sz = sceIoLseek(fd, 0, SCE_SEEK_END);
        if (sz < HOT_DATA_OFF || sceIoPread(fd, &h, sizeof(h), 0) != (int)sizeof(h) || h.magic != HOT_MAGIC ||
            h.ver != HOT_VER || h.slots != HOT_SLOTS || h.cap != HOT_CAP) {
            memset(&h, 0, sizeof(h));
            h.magic = HOT_MAGIC;
            h.ver = HOT_VER;
            h.slots = HOT_SLOTS;
            h.cap = HOT_CAP;
            for (int i = 0; i < HOT_SLOTS; i++)
                hot_dir[i].site = HOT_EMPTY, hot_dir[i].n = 0, hot_dir[i].seq = 0, hot_dir[i].chk = 0;
            ok = sceIoPwrite(fd, &h, sizeof(h), 0) == (int)sizeof(h) &&
                 sceIoPwrite(fd, hot_dir, sizeof(hot_dir), HOT_DIR_OFF) == (int)sizeof(hot_dir);
        }
    }
    /* the site's slot and slot 0 ("the last mission") */
    int32_t sites[2] = { hot_save_site, HOT_LAST };
    for (int w = 0; ok && w < 2; w++) {
        int32_t site = sites[w];
        if (w == 0 && site < 0)
            continue;
        int s = -1;
        if (site == HOT_LAST) {
            s = 0;
        } else {
            for (int i = 1; i < HOT_SLOTS && s < 0; i++)
                if (hot_dir[i].site == site)
                    s = i;
            for (int i = 1; i < HOT_SLOTS && s < 0; i++)
                if (hot_dir[i].site == HOT_EMPTY)
                    s = i;
            if (s < 0) {
                s = 1;
                for (int i = 2; i < HOT_SLOTS; i++)
                    if (hot_dir[i].seq < hot_dir[s].seq)
                        s = i;
            }
        }
        hot_dir_t d;
        d.site = site;
        d.n = (uint32_t)hot_save_n;
        d.seq = ++hot_seq;
        d.pad = 0;
        d.chk = hot_chk(hot_save, d.n, site);
        ok = sceIoPwrite(fd, hot_save, d.n * 8, HOT_DATA_OFF + (SceOff)s * HOT_CAP * 8) == (int)(d.n * 8) &&
             sceIoPwrite(fd, &d, sizeof(d), HOT_DIR_OFF + (SceOff)s * sizeof(d)) == (int)sizeof(d);
        if (ok)
            hot_dir[s] = d;
    }
    if (fd >= 0)
        sceIoClose(fd);
    sceKernelUnlockLwMutex(&hot_io_mutex, 1);
    __sync_synchronize();
    hot_save_pending = 0;
    if (!ok)
        sceClibPrintf("[lzpf] hot list save failed (fd 0x%08X)\n", fd);
}

/* lz_mutex held: first entry with this lo64 key that passed its checks so far */
static int ent_find_lo(uint64_t lo) {
    for (unsigned i = 0; i < EMAP_SIZE; i++) {
        unsigned k = emap[((uint32_t)lo + i) & (EMAP_SIZE - 1)];
        if (!k)
            return -1;
        if (ents[k - 1].lo == lo && !BIT_GET(ent_bad, k - 1))
            return (int)k - 1;
    }
    return -1;
}

static int pf_take(unsigned ent, void *buf[3]) {
    if (!pf_live || ent >= ENT_MAX)
        return 0;
    uint32_t t0 = 0;
    int waited = 0, got = 0;
    for (;;) {
        sceKernelLockLwMutex(&pf_mutex, 1, NULL);
        unsigned k = pf_of_ent[ent];
        pf_slot_t *s = k ? &pf[k - 1] : NULL;
        int st = s ? s->st : PF_NONE;
        if (st == PF_READY) {
            for (int i = 0; i < 3; i++)
                buf[i] = s->buf[i], s->buf[i] = NULL;
            s->st = PF_TAKEN;
            const cache_ent *c = &ents[ent];
            pf_held -= c->sz[0] + c->sz[1] + c->sz[2];
            got = 1;
        } else if (st == PF_QUEUED) {
            s->st = PF_SKIPPED; /* needed now: the caller reads it, the worker passes it */
            pfs_skip++;
        } else if (st == PF_READING) {
            if (!waited) {
                waited = 1;
                t0 = sceKernelGetProcessTimeLow();
            } else if (sceKernelGetProcessTimeLow() - t0 > PF_WAIT_US) {
                s->abandon = 1; /* the worker frees its copy */
                st = PF_NONE;
            }
        }
        sceKernelUnlockLwMutex(&pf_mutex, 1);
        if (st != PF_READING)
            break;
        sceKernelDelayThread(200);
    }
    if (waited) {
        pfs_wait++;
        pfs_wait_us += sceKernelGetProcessTimeLow() - t0;
    }
    return got;
}

static void pf_run(void) {
    uint32_t t_job = sceKernelGetProcessTimeLow();
    /* 1. the site's list, else the last mission's at half the budget */
    sceKernelLockLwMutex(&hot_io_mutex, 1, NULL);
    hot_load_dir();
    int n = pf_site >= 0 ? hot_read_slot(pf_site, pf_keys) : 0;
    pfs_src = n ? "site" : "none";
    int half = 0;
    if (!n && (n = hot_read_slot(HOT_LAST, pf_keys)) > 0)
        pfs_src = "last mission", half = 1;
    sceKernelUnlockLwMutex(&hot_io_mutex, 1);
    pfs_listed = (uint32_t)n;
    /* 2. keys -> lazy entries */
    static uint8_t lazyb[ENT_MAX / 8];
    plk_lock(&lz_mutex, PLK_LZ);
    memset(lazyb, 0, sizeof(lazyb));
    for (unsigned i = 0; i < TABLE_SIZE; i++)
        if ((uintptr_t)table[i].mesh > 1)
            BIT_SET(lazyb, table[i].ent);
    sceKernelLockLwMutex(&pf_mutex, 1, NULL);
    pf_n = 0;
    for (int i = 0; i < n && pf_n < PF_MAX && !pf_stop; i++) {
        int e = ent_find_lo(pf_keys[i]);
        if (e < 0 || !BIT_GET(lazyb, e) || pf_of_ent[e])
            continue;
        pf_slot_t *s = &pf[pf_n];
        s->ent = (uint16_t)e;
        s->abandon = 0;
        s->buf[0] = s->buf[1] = s->buf[2] = NULL;
        s->st = PF_QUEUED;
        pf_of_ent[e] = (uint16_t)(++pf_n);
    }
    pfs_queued = (uint32_t)pf_n;
    __sync_synchronize();
    pf_live = 1;
    sceKernelUnlockLwMutex(&pf_mutex, 1);
    plk_unlock(&lz_mutex, PLK_LZ);
    /* 3. read in list order within the budget */
    int stopped_mem = 0;
    for (int i = 0; i < pf_n && !pf_stop; i++) {
        pf_slot_t *s = &pf[i];
        const cache_ent *c = &ents[s->ent];
        uint32_t total = c->sz[0] + c->sz[1] + c->sz[2];
        sceKernelLockLwMutex(&pf_mutex, 1, NULL);
        if (s->st != PF_QUEUED) {
            sceKernelUnlockLwMutex(&pf_mutex, 1);
            continue;
        }
        uint32_t b = half ? pf_budget / 2 : pf_budget;
        if (b > pfs_budget_max)
            pfs_budget_max = b;
        if (!b || (pf_held && pf_held + total > b)) { /* one entry over the budget goes alone */
            sceKernelUnlockLwMutex(&pf_mutex, 1);
            pfs_bwait++;
            sceKernelDelayThread(5000);
            i--;
            continue;
        }
        s->st = PF_READING;
        pf_held += total;
        sceKernelUnlockLwMutex(&pf_mutex, 1);
        void *buf[3];
        uint32_t r0 = sceKernelGetProcessTimeLow();
        int rc = entry_read(c, buf, 1, 0, NULL);
        uint32_t r_us = sceKernelGetProcessTimeLow() - r0;
        void *drop[3] = { NULL, NULL, NULL };
        sceKernelLockLwMutex(&pf_mutex, 1, NULL);
        if (rc == 1 && !s->abandon && !pf_stop) {
            for (int k = 0; k < 3; k++)
                s->buf[k] = buf[k];
            s->st = PF_READY;
            pfs_read++;
            pfs_read_b += total;
            pfs_read_us += r_us;
        } else {
            if (rc == 1)
                for (int k = 0; k < 3; k++)
                    drop[k] = buf[k];
            s->st = PF_FAILED;
            pf_held -= total;
            if (rc != 1)
                pfs_fail++;
        }
        sceKernelUnlockLwMutex(&pf_mutex, 1);
        for (int k = 0; k < 3; k++)
            if (drop[k])
                free_warband(drop[k]);
        if (rc == 0) { /* no newlib room (or a read error): this job ends here */
            stopped_mem = 1;
            break;
        }
    }
    /* 4. until the setup is done, then give back what was not taken */
    while (!pf_stop)
        sceKernelDelayThread(10000);
    sceKernelLockLwMutex(&pf_mutex, 1, NULL);
    pf_live = 0;
    __sync_synchronize();
    sceKernelUnlockLwMutex(&pf_mutex, 1);
    /* reload_one checks pf_live under pf_mutex only through pf_take's first test; a caller that
     * passed it waits for pf_mutex and then finds pf_of_ent cleared below */
    sceKernelLockLwMutex(&pf_mutex, 1, NULL);
    for (int i = 0; i < pf_n; i++) {
        pf_slot_t *s = &pf[i];
        pf_of_ent[s->ent] = 0;
        if (s->st == PF_READY) {
            const cache_ent *c = &ents[s->ent];
            pfs_unused++;
            pfs_unused_b += c->sz[0] + c->sz[1] + c->sz[2];
            sceKernelUnlockLwMutex(&pf_mutex, 1);
            for (int k = 0; k < 3; k++)
                if (s->buf[k])
                    free_warband(s->buf[k]);
            sceKernelLockLwMutex(&pf_mutex, 1, NULL);
            s->buf[0] = s->buf[1] = s->buf[2] = NULL;
        }
        s->st = PF_NONE;
    }
    pf_n = 0;
    pf_held = 0;
    sceKernelUnlockLwMutex(&pf_mutex, 1);
    pfs_lazy_ms = (sceKernelGetProcessTimeLow() - t_job) / 1000;
    sceClibPrintf("[lzpf] site %d: list %s %u keys, %u lazy queued; read %u (%u KB, %u ms on this thread), "
                  "taken %u (%u KB), waited %u times %u ms, skipped %u, unused %u (%u KB), failed %u%s; budget max "
                  "%u KB, %u budget waits; job %u ms\n",
                  pf_site, pfs_src, pfs_listed, pfs_queued, pfs_read, pfs_read_b >> 10, pfs_read_us / 1000, pfs_hit,
                  pfs_hit_b >> 10, pfs_wait, pfs_wait_us / 1000, pfs_skip, pfs_unused, pfs_unused_b >> 10, pfs_fail,
                  stopped_mem ? " (stopped: no newlib room)" : "", pfs_budget_max >> 10, pfs_bwait, pfs_lazy_ms);
    pfs_done = 1;
}

static int pf_thread(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    wd_register("lz_prefetch");
    for (;;) {
        if (sceKernelWaitSema(pf_sema, 1, NULL) < 0) {
            sceKernelDelayThread(100000);
            continue;
        }
        pf_run();
        __sync_synchronize();
        pf_busy = 0;
    }
    return 0;
}

static void pf_init(void) {
    pf_on = !port_flag("nolzpf");
    lz_one_on = !port_flag("nolzone");
    sceKernelCreateLwMutex(&pf_mutex, "lz_prefetch", 0, 0, NULL);
    sceKernelCreateLwMutex(&hot_io_mutex, "lz_hot_io", 0, 0, NULL);
    if (pf_on) {
        pf_sema = sceKernelCreateSema("lz_prefetch", 0, 0, 1, NULL);
        SceUID th = pf_sema >= 0 ? sceKernelCreateThread("lz_prefetch", pf_thread, PF_PRIO, 0x4000, 0, 0, NULL) : -1;
        pf_ok = th >= 0 && sceKernelStartThread(th, 0, NULL) >= 0;
    }
    sceClibPrintf("[lzpf] C48: one pread per mesh %s, prefetch worker %s, far LOD kept at G1 %s; C48c: gamma "
                  "meshes re-evicted %s\n",
                  lz_one_on ? "on" : "off (nolzone)", pf_ok ? "on" : pf_on ? "FAILED" : "off (nolzpf)",
                  port_flag("nolodkeep") ? "off (nolodkeep)" : "on (field/village/interior, head >= 96 MB)",
                  gamma_re_on() ? "on" : "off (nolzgamma)");
}

int lazymesh_lodkeep_on(void) {
    static int v = -1;
    if (v < 0)
        v = !port_flag("nolodkeep");
    return v;
}

/* memgov G1 (game thread, inside the setup): hot list recording starts; the job too if the worker
 * is free. budget: bytes the worker may hold read and not yet taken. */
void lazymesh_pf_start(int site, uint32_t budget) {
    if (!lz_open)
        return;
    plk_lock(&lz_mutex, PLK_LZ);
    hot_rec_n = 0;
    hot_rec_site = site;
    memset(hot_rec_seen, 0, sizeof(hot_rec_seen));
    hot_rec_on = 1;
    plk_unlock(&lz_mutex, PLK_LZ);
    pfs_hit = pfs_hit_b = pfs_wait = pfs_wait_us = pfs_skip = 0;
    pfs_listed = pfs_queued = pfs_read = pfs_read_b = pfs_read_us = pfs_unused = pfs_unused_b = 0;
    pfs_fail = pfs_bwait = pfs_budget_max = pfs_lazy_ms = 0;
    pfs_src = "none";
    pfs_done = 0;
    if (!pf_ok || pf_busy) {
        if (pf_ok)
            sceClibPrintf("[lzpf] worker still busy with the last job, no prefetch this time\n");
        return;
    }
    pf_stop = 0;
    pf_site = site;
    pf_budget = budget;
    pf_busy = 1;
    __sync_synchronize();
    sceKernelSignalSema(pf_sema, 1);
}

void lazymesh_pf_budget(uint32_t budget) {
    pf_budget = budget;
}

/* warband.c setup_scene_hook, setup done (game thread) */
void lazymesh_pf_end(void) {
    if (!lz_open || !hot_rec_on)
        return;
    pf_stop = 1;
    plk_lock(&lz_mutex, PLK_LZ);
    hot_rec_on = 0;
    if (hot_rec_n >= 8 && !hot_save_pending) {
        memcpy(hot_save, hot_rec, (size_t)hot_rec_n * 8);
        hot_save_n = hot_rec_n;
        hot_save_site = hot_rec_site;
        __sync_synchronize();
        hot_save_pending = 1;
    }
    plk_unlock(&lz_mutex, PLK_LZ);
}

/* [loadprof] c48 line (loadprof.c lp_report, game thread) */
void lazymesh_c48_stats(uint32_t *listed, uint32_t *queued, uint32_t *read, uint32_t *read_kb, uint32_t *hit,
                        uint32_t *hit_kb, uint32_t *wait, uint32_t *wait_ms, uint32_t *skip, uint32_t *budget_kb,
                        const char **src, int *one_on, int *pf_state) {
    *listed = pfs_listed;
    *queued = pfs_queued;
    *read = pfs_read;
    *read_kb = pfs_read_b >> 10;
    *hit = pfs_hit;
    *hit_kb = pfs_hit_b >> 10;
    *wait = pfs_wait;
    *wait_ms = pfs_wait_us / 1000;
    *skip = pfs_skip;
    *budget_kb = pfs_budget_max >> 10;
    *src = pfs_src;
    *one_on = lz_one_on;
    *pf_state = pf_ok ? 1 : pf_on ? -1 : 0;
}

/* ------------------------------------------------------------------------ */
/* Hooks. Trampolines (first two original instructions + jump back) live in */
/* so_util's RWX patch arena; every hooked prologue is checked to be         */
/* PC-independent before it is copied.                                       */
/* ------------------------------------------------------------------------ */

uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]) {
    uint32_t *orig = (uint32_t *)fn;
    if (orig[0] != expect[0] || orig[1] != expect[1]) {
        sceClibPrintf("[lazy] prologue mismatch at %08X: %08X %08X\n", fn - so_mod.text_base, orig[0], orig[1]);
        return 0;
    }
    if (so_mod.patch_head + 16 > so_mod.patch_base + so_mod.patch_size)
        return 0;
    uint32_t *t = (uint32_t *)so_mod.patch_head;
    so_mod.patch_head += 16;
    t[0] = orig[0];
    t[1] = orig[1];
    t[2] = 0xE51FF004;            /* ldr pc, [pc, #-4] */
    t[3] = fn + 8;
    kuKernelFlushCaches(t, 16);
    hook_addr(fn, hook);
    return (uintptr_t)t;
}

static void *(*get_mesh_orig)(void *mgr, void *name);
static void *(*search_mesh_orig)(void *mgr, void *name);
static void *(*create_copy_orig)(uint8_t *mesh);
static void (*get_with_base_orig)(void **ret, void *mgr, void *name);
static int (*fill_buffers_orig)(uint8_t *rend, const unsigned *count, uint8_t *flag);
static void *(*dtor_orig)(uint8_t *mesh);

static void *get_mesh_hook(void *mgr, void *name) {
    void *m = get_mesh_orig(mgr, name);
    lazymesh_need(m);
    return m;
}

static void *search_mesh_hook(void *mgr, void *name) {
    void *m = search_mesh_orig(mgr, name);
    lazymesh_need(m);
    return m;
}

static void *create_copy_hook(uint8_t *mesh) {
    lazymesh_need(mesh);
    return create_copy_orig(mesh);
}

/* std::vector<rglMesh*> returned by value: r0 = result, r1 = this, r2 = name. */
static void get_with_base_hook(void **ret, void *mgr, void *name) {
    get_with_base_orig(ret, mgr, name);
    for (uint8_t **p = (uint8_t **)ret[0]; p && p < (uint8_t **)ret[1]; p++)
        lazymesh_need(*p);
}

/* ---- render staging buffer ----------------------------------------------------------------
 * fill_buffers allocates a 16.4 MB staging buffer at its first call (0x1ed558: new[] 0x1060000,
 * kept at rend+0x24 until ~rglRenderer) and fills one VB (set_vb_callback) or, without perfgame3.c's
 * ibdirect, one IB at a time into it; glBufferData copies it out at once. Each upload reloads
 * rend+0x24 (0x1ed938/0x1ed980, 0x1ed708/0x1ed7ac), nothing else reads it (static scan of every
 * rglRenderer method). Here rend+0x24 is set to a small buffer (stage_cap, 4 MB) before the engine's
 * first call, so the engine never allocates its own. Before each call the largest upload of the
 * call is bounded (corners x 96 B, the largest vertex stride; faces bytes for the IB); when it is
 * bigger than the small buffer a temporary one of that size takes its place for this call only.
 * Same bytes uploaded; ~12 MB newlib back for the whole run. Off: ux0:data/warband/nostagecap;
 * size: stagecap = MB. */
size_t warband_read_mb(const char *path, size_t def); /* warband.c */
static int stage_on;
static uint32_t stage_cap = 4u << 20;
#define STG_N 4
static struct { uint8_t *rend; void *small; } stg[STG_N];
volatile uint32_t stage_need_max, stage_temp_n, stage_temp_max, stage_small_n;
static uint32_t stage_temp_logged;

static inline uint8_t *own_chain(uint8_t *m, unsigned flag_off) {
    for (int d = 0; m && !m[flag_off] && d < 8; d++)
        m = *(uint8_t **)(m + OFF_BASE);
    return m && m[flag_off] ? m : NULL;
}

/* Upper bound of the staging bytes one call of fill_buffers can write: same tests as its first pass. */
static size_t stage_need(uint8_t *rend, unsigned count) {
    size_t need = 0;
    for (unsigned q = 0; q < count; q++) {
        uint8_t **b = *(uint8_t ***)(rend + q * 676 + 0x838);
        uint8_t **e = *(uint8_t ***)(rend + q * 676 + 0x83C);
        for (; b && b < e; b++) {
            if (!*b)
                continue;
            uint8_t *mesh = *(uint8_t **)(*b + 0x834);
            if (!mesh)
                continue;
            /* IB (0x1ed61c..0x1ed7b8): mesh, or its base when +0x190 is clear */
            uint8_t *m = mesh[0x190] ? mesh : *(uint8_t **)(mesh + OFF_BASE);
            if (m && (m[0x230] || *(uint32_t *)(m + 0x228) != *(uint32_t *)(m + 0x22c))) {
                uint8_t *f = own_chain(m, 0x190);
                if (f) {
                    size_t ib = *(uint32_t *)(f + 0x188) - *(uint32_t *)(f + 0x184);
                    if (ib > need)
                        need = ib;
                }
            }
            /* VB (0x1ed7d4..0x1ed990): mesh, or its base when +0x191 is clear */
            uint8_t *o = mesh[0x191] ? mesh : *(uint8_t **)(mesh + OFF_BASE);
            if (o && (o[0x210] || *(uint32_t *)(o + 0x208) != *(uint32_t *)(o + 0x20c) ||
                      *(uint32_t *)(o + 0x200) != *(uint32_t *)(o + 0x204))) {
                uint8_t *c = own_chain(o, 0x191);
                if (c) {
                    size_t vb = (size_t)((*(uint32_t *)(c + 0x158) - *(uint32_t *)(c + 0x154)) / 72) * 96;
                    if (vb > need)
                        need = vb;
                }
            }
        }
    }
    return need;
}

static void stage_init(void) {
    static const struct { uint32_t at, w; } sw[] = {
        { 0x1ed54c, 0xe5950024 }, /* ldr r0, [r5, #36] */
        { 0x1ed554, 0x1a000003 }, /* bne 0x1ed568 (buffer already there) */
        { 0x1ed55c, 0xe3400106 }, /* movt r0, #0x106 */
        { 0x1ed564, 0xe5850024 }, /* str r0, [r5, #36] */
        { 0x1ed708, 0xe5942024 }, /* IB: ldr r2, [r4, #36] */
        { 0x1ed7ac, 0xe5942024 },
        { 0x1ed938, 0xe5941024 }, /* VB: ldr r1, [r4, #36] -> set_vb_callback */
        { 0x1ed980, 0xe5942024 }, /* VB: ldr r2, [r4, #36] -> glBufferData */
    };
    stage_on = !dev_file(DATA_PATH "nostagecap");
    for (unsigned i = 0; stage_on && i < sizeof(sw) / sizeof(sw[0]); i++)
        if (*(uint32_t *)(so_mod.text_base + sw[i].at) != sw[i].w) {
            sceClibPrintf("[c24] staging buffer site mismatch at %x\n", (unsigned)sw[i].at);
            stage_on = 0;
        }
    size_t cap = warband_read_mb(DATA_PATH "stagecap", stage_cap);
    stage_cap = cap > (16u << 20) ? (16u << 20) : (uint32_t)cap;
}

/* GL thread, before fill_buffers_orig. Returns a temporary buffer to give back afterwards. */
static void *stage_before(uint8_t *rend, unsigned count) {
    void **slot = (void **)(rend + 0x24);
    int k = -1;
    for (int i = 0; i < STG_N; i++)
        if (stg[i].rend == rend) {
            k = i;
            break;
        }
    if (!*slot) {
        if (k < 0)
            for (int i = 0; i < STG_N; i++)
                if (!stg[i].rend) {
                    k = i;
                    break;
                }
        if (k < 0)
            return NULL; /* engine allocates its own 16 MB */
        void *b = malloc_warband(stage_cap);
        if (!b)
            return NULL;
        stg[k].rend = rend;
        stg[k].small = b;
        *slot = b;
        stage_small_n++;
        sceClibPrintf("[c24] render staging buffer %u KB (engine: 16768 KB), larger uploads get a temporary one\n",
                      stage_cap >> 10);
    }
    if (k < 0 || *slot != stg[k].small)
        return NULL;
    pg3_m2m_barrier(); /* no queued merge may grow a batch mesh after the bound is taken */
    size_t need = stage_need(rend, count);
    if (need > stage_need_max)
        stage_need_max = (uint32_t)need;
    if (need <= stage_cap)
        return NULL;
    void *t = malloc_warband(need);
    if (!t) {
        sceClibPrintf("[mem] staging: %u KB temporary buffer failed, out of memory\n", (unsigned)(need >> 10));
        log_flush(500);
        __builtin_trap(); /* never upload past the small buffer */
    }
    *slot = t;
    stage_temp_n++;
    if (need > stage_temp_max)
        stage_temp_max = (uint32_t)need;
    if (need > stage_temp_logged) {
        stage_temp_logged = (uint32_t)need;
        sceClibPrintf("[mem] staging: temporary %u KB buffer (bound) for one upload, %u so far\n",
                      (unsigned)(need >> 10), stage_temp_n);
    }
    return t;
}

void lazymesh_stage_stats(uint32_t *cap_kb, uint32_t *need_max_kb, uint32_t *temps, uint32_t *temp_max_kb) {
    *cap_kb = stage_on && stage_small_n ? stage_cap >> 10 : 0;
    *need_max_kb = stage_need_max >> 10;
    *temps = stage_temp_n;
    *temp_max_kb = stage_temp_max >> 10;
}

/* rglRenderer::fill_buffers walks render queues q < *count: records at
 * rend + q*676 + 0x838 .. +0x83C, mesh at record + 0x834. It sizes the
 * vertex and index buffers from the mesh vectors, so reload first. */
/* [gth4] "gl serial": fill_buffers time (pre-scan included) and the pre-scan alone, GL thread */
volatile uint32_t lz_fb_us, lz_fb_scan_us, lz_fb_n, lz_fb_recs;
uint32_t c87_fb_before(uint8_t *rend, const unsigned *count);               /* c87.c: C stand-in retries */
void c87_fb_after(uint8_t *rend, const unsigned *count, uint32_t token);
static int fill_buffers_hook(uint8_t *rend, const unsigned *count, uint8_t *flag) {
    uint32_t t0 = sceKernelGetProcessTimeLow();
    if (!lz_settled)
        lz_settled = 1;            /* startup loading is done: commit the index now */
    /* buffers vitaGL bound to its zeroed stand-in get their dirty byte back (before the pre-scan,
     * so a lazy mesh is reloaded and the staging bound below sees the re-upload) */
    uint32_t c87_tok = c87_fb_before(rend, count);
    if (lazy_count && count) {
        unsigned n = 0;
        for (unsigned q = 0; q < *count; q++) {
            uint8_t **b = *(uint8_t ***)(rend + q * 676 + 0x838);
            uint8_t **e = *(uint8_t ***)(rend + q * 676 + 0x83C);
            for (; b && b < e; b++, n++)
                if (*b) {
                    if (!lzmemo_on)
                        lz_stamp(*(uint8_t **)(*b + 0x834)); /* seen stamp (the memo path stamps itself) */
                    if (lzmemo_on)
                        lazymesh_need_memo(*(uint8_t **)(*b + 0x834));
                    else
                        lazymesh_need(*(uint8_t **)(*b + 0x834));
                }
        }
        lz_fb_recs += n;
    }
    void *stage_tmp = stage_on && count ? stage_before(rend, *count) : NULL;
    uint32_t t1 = sceKernelGetProcessTimeLow();
    int r = fill_buffers_orig(rend, count, flag);
    c87_fb_after(rend, count, c87_tok); /* new stand-in binds noted, retries checked */
    if (stage_tmp) {
        for (int i = 0; i < STG_N; i++)
            if (stg[i].rend == rend)
                *(void **)(rend + 0x24) = stg[i].small;
        free_warband(stage_tmp);
    }
    lz_fb_scan_us += t1 - t0;
    lz_fb_us += sceKernelGetProcessTimeLow() - t0;
    lz_fb_n++;
    return r;
}

int lazymesh_dtor_hooked(void) { return dtor_orig != NULL; } /* c87.c: ~rglMesh is seen */
void c87_mesh_gone(uint8_t *mesh); /* c87.c: a destroyed mesh leaves the retry table */
static void *dtor_hook(uint8_t *mesh) {
    c87_mesh_gone(mesh); /* cheap when the table is empty */
    if (__builtin_expect(lp_win, 0)) { /* [loadprof]: port and engine part, 1 of 4 timed */
        static uint32_t lp_k;
        if ((++lp_k & 3) == 0) {
            uint32_t t0 = sceKernelGetProcessTimeLow();
            pg3_m2m_barrier();
            uint32_t t1 = sceKernelGetProcessTimeLow();
            lazymesh_forget(mesh);
            uint32_t t2 = sceKernelGetProcessTimeLow();
            void *r = dtor_orig(mesh);
            uint32_t t3 = sceKernelGetProcessTimeLow();
            lp_dtor_note(1, t1 - t0, t2 - t1, t3 - t2);
            return r;
        }
        lp_dtor_note(0, 0, 0, 0);
    }
    pg3_m2m_barrier(); /* finish queued merges before any mesh goes away */
    lazymesh_forget(mesh);
    return dtor_orig(mesh);
}

static void remove_gamma_hook(uint8_t *mesh) {
    if (lazy_count) {
        plk_lock(&lz_mutex, PLK_LZ);
        lazy_rec *r = find(mesh, 0);
        if (r) {
            r->gamma = 1;          /* applied after reload */
            plk_unlock(&lz_mutex, PLK_LZ);
            return;
        }
        plk_unlock(&lz_mutex, PLK_LZ);
    }
    remove_gamma_orig(mesh);
}

/* Reference meta meshes hold the resource meshes themselves (no copy), and
 * Face_instance::read builds deform keys from them at load time. Reload every
 * LOD mesh: count at +0x70, LOD l vector at +0x34 + l*12. */
static void *(*get_ref_meta_orig)(void *mgr, void *name);
static void *get_ref_meta_hook(void *mgr, void *name) {
    uint8_t *mm = get_ref_meta_orig(mgr, name);
    if (mm && lazy_count) {
        int n = *(int *)(mm + 0x70);
        if (n > 8)
            n = 8;
        for (int l = 0; l < n; l++) {
            uint8_t **b = *(uint8_t ***)(mm + 0x34 + l * 12);
            uint8_t **e = *(uint8_t ***)(mm + 0x38 + l * 12);
            for (; b && b < e; b++)
                lazymesh_need(*b);
        }
    }
    return mm;
}

/* Merges read the source mesh directly (equipment pieces, flora, grass). */
static void (*add_mesh_aux_orig)(void *d, uint8_t *s, void *f, int b, unsigned fl, int x);
static void add_mesh_aux_hook(void *d, uint8_t *s, void *f, int b, unsigned fl, int x) {
    lazymesh_need(s);
    add_mesh_aux_orig(d, s, f, b, fl, x);
}

static void (*add_point_up_orig)(void *d, uint8_t *s, void *f, unsigned fl);
static void add_point_up_hook(void *d, uint8_t *s, void *f, unsigned fl) {
    lazymesh_need(s);
    add_point_up_orig(d, s, f, fl);
}

static void *(*create_ref_copy_orig)(uint8_t *mesh);
static void *create_ref_copy_hook(uint8_t *mesh) {
    lazymesh_need(mesh);
    return create_ref_copy_orig(mesh);
}

/* rglMesh::render drops a mesh whose data owner has no faces before it is
 * queued, so a lazy mesh would stay invisible. Lock-free fast path: only
 * meshes whose owner is empty go to lazymesh_need. */
static void (*render_orig)(uint8_t *mesh, void *ctx, void *frame);
extern volatile uint32_t pg_mesh_render_n; /* perfgame2.c [gth4] */
extern volatile int pg_in_sk;
extern volatile uint32_t pg_mesh_render_sk_n;
extern const uint8_t *pg3_rm_mesh, *pg3_rm_ctx; /* perfgame3.c map morph cap */
extern const float *pg3_rm_frame;
/* First start with an empty shader cache: the loading screen can be drawn while the directx thread
 * is still compiling, before init_resources has bound the core materials (material +0x14c == 0).
 * rglMesh::render reads that shader without a check, so such meshes are skipped until bound. */
static uint8_t *render_rm;
static uint32_t render_unbound_n;
static int render_material_unbound(uint8_t *mesh) {
    uint8_t *base = *(uint8_t **)(mesh + OFF_BASE); /* render also reads the base mesh's material */
    uint8_t *bmat = base ? *(uint8_t **)(base + 0x134) : NULL;
    if (bmat && *(void **)(bmat + 0x14c) == NULL)
        return 1;
    uint8_t *mat = *(uint8_t **)(mesh + 0x134);
    if (mat)
        return *(void **)(mat + 0x14c) == NULL;
    if (!render_rm)
        render_rm = (uint8_t *)so_symbol(&so_mod, "rgl_rm");
    if (!render_rm || !*(void **)(render_rm + 0x4c0))
        return 1;
    mat = *(uint8_t **)(render_rm + 0x4c8); /* cached "default" material, 0 until first use */
    return mat && *(void **)(mat + 0x14c) == NULL;
}

static void render_hook(uint8_t *mesh, void *ctx, void *frame) {
    if (render_material_unbound(mesh)) {
        if ((render_unbound_n++ & 1023) == 0)
            sceClibPrintf("[boot] mesh drawn before its material has a shader: skipped (%u so far)\n", (unsigned)render_unbound_n);
        return;
    }
    pg_mesh_render_n++;
    if (pg_in_sk)
        pg_mesh_render_sk_n++;
    if (lazy_count) {
        lz_stamp(mesh); /* seen stamp (game thread) */
        uint8_t *o = mesh;
        for (int d = 0; o && !o[OFF_OWN_F] && d < 8; d++)
            o = *(uint8_t **)(o + OFF_BASE);
        if (o && *(uint32_t *)(o + 0x184) == *(uint32_t *)(o + 0x188))
            lazymesh_need(mesh);
    }
    /* perfgame3.c morph cap: camera and position for check_deform_to_time (called inside) */
    pg3_rm_mesh = mesh;
    pg3_rm_ctx = ctx;
    pg3_rm_frame = frame;
    render_orig(mesh, ctx, frame);
    pg3_rm_mesh = NULL;
}

#define HOOK(sym, hook, var, e0, e1) do {                                         \
        static const uint32_t ex[2] = { e0, e1 };                                \
        uintptr_t f = so_symbol(&so_mod, sym);                                    \
        uintptr_t t = f ? make_trampoline(f, (uintptr_t)&hook, ex) : 0;           \
        if (!t) { sceClibPrintf("[lazy] hook failed: %s\n", sym); ok = 0; }      \
        *(uintptr_t *)&var = t;                                                   \
    } while (0)

/* Called from so_patch. Returns 0 if any hook failed (eviction then stays off). */
int lazymesh_patch(void) {
    int ok = 1;
    {
        lzmemo_on = !dev_file(DATA_PATH "nolazymemo");
    }
    stage_init();
    HOOK("_ZN19rglResource_manager8get_meshERK9rglString", get_mesh_hook, get_mesh_orig,
         0xE92D4070, 0xE24DD098);
    HOOK("_ZN19rglResource_manager11search_meshERK9rglString", search_mesh_hook, search_mesh_orig,
         0xE92D47F0, 0xE1A09000);
    HOOK("_ZN7rglMesh11create_copyEv", create_copy_hook, create_copy_orig,
         0xE92D4070, 0xE1A05000);
    HOOK("_ZN19rglResource_manager25get_meshes_with_base_nameERK9rglString", get_with_base_hook, get_with_base_orig,
         0xE92D4FF0, 0xE24DD0BC);
    HOOK("_ZN11rglRenderer12fill_buffersERKjRb", fill_buffers_hook, fill_buffers_orig,
         0xE92D4FF0, 0xE24DD024);
    HOOK("_ZN7rglMeshD1Ev", dtor_hook, dtor_orig,
         0xE92D48F0, 0xE1A04000);
    HOOK("_ZN7rglMesh31remove_gamma_from_vertex_colorsEv", remove_gamma_hook, remove_gamma_orig,
         0xE92D47F0, 0xED2D8B08);
    HOOK("_ZN19rglResource_manager23get_reference_meta_meshERK9rglString", get_ref_meta_hook, get_ref_meta_orig,
         0xE92D47F0, 0xE1A04000);
    HOOK("_ZN7rglMesh12add_mesh_auxEPKS_RK15rglMatrix_frameijb", add_mesh_aux_hook, add_mesh_aux_orig,
         0xE92D4FF0, 0xED2D8B0C);
    HOOK("_ZN7rglMesh17add_point_up_meshEPKS_RK15rglMatrix_framej", add_point_up_hook, add_point_up_orig,
         0xE92D4FF0, 0xED2D8B10);
    HOOK("_ZN7rglMesh21create_reference_copyEv", create_ref_copy_hook, create_ref_copy_orig,
         0xE92D4830, 0xE1A04000);
    HOOK("_ZN7rglMesh6renderEP17rglRender_contextRK15rglMatrix_frame", render_hook, render_orig,
         0xE92D4BF0, 0xE24DD0D8);
    return ok;
}
