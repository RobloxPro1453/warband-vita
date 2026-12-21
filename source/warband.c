/*
 * warband.c -- Mount & Blade: Warband (Android 1.071) specific glue
 *
 * - loads libfmodex.so as a second module and exposes its symbols to the engine
 * - AStorageManager (OBB) on top of extracted folders
 * - fake dlopen/dlsym so FMOD finds OpenSL ES (libOpenSLES.a)
 * - small libc gaps
 *
 * This software may be modified and distributed under the terms
 * of the MIT license.
 */

#include <stdlib.h>
#include "devflag.h" /* release build: switch files */
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <unistd.h>

#include <SLES/OpenSLES.h>
#include <SLES/OpenSLES_Android.h>

#include <so_util/so_util.h>
#include <psp2/kernel/clib.h>
#include "utils/logger.h"
#include "utils/utils.h"
#include "warband.h"
#include "portlock.h"
#include "stallwd.h"
#include "loadprof.h"
#include "spill_policy.h"

so_module fmod_mod;

/* ------------------------------------------------------------------------ */
/* FMOD module                                                              */
/* ------------------------------------------------------------------------ */

int warband_load_fmod(void) {
    if (so_file_load(&fmod_mod, FMOD_SO_PATH, FMOD_LOAD_ADDRESS) < 0)
        return -1;
    so_relocate(&fmod_mod);
    resolve_imports(&fmod_mod);
    so_flush_caches(&fmod_mod);
    so_initialize(&fmod_mod);
    return 0;
}

/* Engine FMOD imports resolve automatically: so_util links DT_NEEDED
 * (libfmodex.so) against already-loaded modules. */

/* ------------------------------------------------------------------------ */
/* dlopen / dlsym: FMOD asks for libOpenSLES.so                             */
/* ------------------------------------------------------------------------ */

#define DL_HANDLE_OPENSLES ((void *)0x51E5)
#define DL_HANDLE_GENERIC  ((void *)0x1)

void *dlopen_warband(const char *filename, int flag) {
    l_info("dlopen(\"%s\")", filename ? filename : "(null)");
    if (filename && strstr(filename, "OpenSLES"))
        return DL_HANDLE_OPENSLES;
    return DL_HANDLE_GENERIC;
}

extern void *dlsym_soloader(void *handle, const char *symbol);

void *dlsym_warband(void *handle, const char *symbol) {
    if (handle == DL_HANDLE_OPENSLES) {
        if (!strcmp(symbol, "slCreateEngine")) return (void *)&slCreateEngine;
        if (!strcmp(symbol, "SL_IID_ENGINE")) return (void *)&SL_IID_ENGINE;
        if (!strcmp(symbol, "SL_IID_PLAY")) return (void *)&SL_IID_PLAY;
        if (!strcmp(symbol, "SL_IID_RECORD")) return (void *)&SL_IID_RECORD;
        if (!strcmp(symbol, "SL_IID_ANDROIDSIMPLEBUFFERQUEUE")) return (void *)&SL_IID_ANDROIDSIMPLEBUFFERQUEUE;
        if (!strcmp(symbol, "SL_IID_ANDROIDCONFIGURATION")) return (void *)&SL_IID_ANDROIDCONFIGURATION;
        l_error("dlsym(OpenSLES): unknown \"%s\"", symbol);
        return NULL;
    }
    return dlsym_soloader(handle, symbol);
}

int dlclose_warband(void *handle) { return 0; }

/* ------------------------------------------------------------------------ */
/* AStorageManager: OBBs are extracted to DATA_PATH "main/" and "patch/"     */
/* ------------------------------------------------------------------------ */

typedef void (*AStorageManager_obbCallbackFunc)(const char *filename, const int32_t state, void *data);
#define AOBB_STATE_MOUNTED 1
#define AOBB_STATE_UNMOUNTED 2

static const char *obb_dir_for(const char *filename) {
    if (filename && strstr(filename, "patch."))
        return OBB_PATCH_DIR;
    return OBB_MAIN_DIR;
}

void *AStorageManager_new(void) { return (void *)0x0BB0; }
void AStorageManager_delete(void *mgr) {}

void AStorageManager_mountObb(void *mgr, const char *filename, const char *key,
                              AStorageManager_obbCallbackFunc cb, void *data) {
    l_info("mountObb(\"%s\") -> %s", filename ? filename : "(null)", obb_dir_for(filename));
    if (cb) cb(filename, AOBB_STATE_MOUNTED, data);
}

void AStorageManager_unmountObb(void *mgr, const char *filename, const int force,
                                AStorageManager_obbCallbackFunc cb, void *data) {
    if (cb) cb(filename, AOBB_STATE_UNMOUNTED, data);
}

int AStorageManager_isObbMounted(void *mgr, const char *filename) { return 1; }

const char *AStorageManager_getMountedObbPath(void *mgr, const char *filename) {
    return obb_dir_for(filename);
}

/* ------------------------------------------------------------------------ */
/* libc gaps                                                                */
/* ------------------------------------------------------------------------ */

struct iovec { void *iov_base; size_t iov_len; };

ssize_t writev_warband(int fd, const struct iovec *iov, int iovcnt) {
    ssize_t total = 0;
    for (int i = 0; i < iovcnt; i++) {
        ssize_t r = write(fd, iov[i].iov_base, iov[i].iov_len);
        if (r < 0) return total ? total : r;
        total += r;
        if ((size_t)r < iov[i].iov_len) break;
    }
    return total;
}

/* sigsetjmp/siglongjmp map straight to setjmp/longjmp in dynlib (no wrapper:
 * setjmp must run in the caller's frame). bionic sigjmp_buf > newlib jmp_buf. */

void *getpwuid_warband(int uid) { return NULL; }
unsigned alarm_warband(unsigned s) { return 0; }
int nv_android_init_warband(void) { return 0; }
unsigned long inet_addr_warband(const char *cp) { return 0xFFFFFFFF; }

/* ------------------------------------------------------------------------ */
/* C++ exception unwinding across the loaded .so modules                    */
/* libgcc's ARM unwinder asks __gnu_Unwind_Find_exidx() for the EXIDX table  */
/* covering a PC; newlib's version only knows the eboot. The engine throws   */
/* and catches its own exceptions, so it must find the .so tables too.       */
/* ------------------------------------------------------------------------ */

extern so_module so_mod;
extern char __exidx_start[], __exidx_end[];

uintptr_t __gnu_Unwind_Find_exidx(uintptr_t pc, int *pcount) {
    const so_module *mods[] = { &so_mod, &fmod_mod };
    for (unsigned i = 0; i < sizeof(mods) / sizeof(*mods); i++) {
        const so_module *m = mods[i];
        if (m->exidx_base && pc >= m->text_base && pc < m->text_base + m->text_size) {
            *pcount = m->exidx_size / 8;
            return m->exidx_base;
        }
    }
    *pcount = (__exidx_end - __exidx_start) / 8;
    return (uintptr_t)__exidx_start;
}

/* ------------------------------------------------------------------------ */
/* bionic stdio: __sF is FILE[3] with 84-byte bionic FILEs, so the engine's  */
/* stderr is __sF + 0xA8. Give it a bionic-sized fake array and route        */
/* writes on those fake streams to the log; everything else goes through.    */
/* ------------------------------------------------------------------------ */

#include <stdarg.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>
#include <libc_bridge/libc_bridge.h>

#ifdef USE_SCELIBC_IO
#define LB(x) sceLibcBridge_##x
#else
#define LB(x) x
#endif

#define BIONIC_FILE_SIZE 84
uint8_t __sF_bionic[3][BIONIC_FILE_SIZE];

static int is_std_stream(void *f) {
    return (uint8_t *)f >= &__sF_bionic[0][0] && (uint8_t *)f < &__sF_bionic[3][0];
}

static void log_std(const char *s, size_t n) {
    char buf[512];
    while (n) {
        size_t c = n < sizeof(buf) - 1 ? n : sizeof(buf) - 1;
        sceClibMemcpy(buf, s, c);
        buf[c] = 0;
        sceClibPrintf("[stdio] %s", buf);
        s += c; n -= c;
    }
}

int fputs_warband(const char *s, void *f) {
    if (is_std_stream(f)) { log_std(s, strlen(s)); return 1; }
    return LB(fputs)(s, f);
}

#include "saveasync.h"
size_t fwrite_warband(const void *p, size_t sz, size_t n, void *f) {
    if (f && f == (void *)sv_wf) return savefast_fwrite(p, sz, n, f); /* the save capture, into RAM */
    if (is_std_stream(f)) { log_std(p, sz * n); return n; }
    return LB(fwrite)(p, sz, n, f);
}

int fputc_warband(int c, void *f) {
    if (f && f == (void *)sv_wf) return savefast_fputc(c, f);
    if (is_std_stream(f)) { char ch = c; log_std(&ch, 1); return c & 0xff; }
    return LB(fputc)(c, f);
}

int fflush_warband(void *f) {
    if (!f || is_std_stream(f)) return 0;
    return LB(fflush)(f);
}

int setvbuf_warband(void *f, char *buf, int mode, size_t size) {
    if (is_std_stream(f)) return 0;
    return LB(setvbuf)(f, buf, mode, size);
}

int fprintf_warband(void *f, const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (r < 0) return r;
    size_t len = (size_t)r < sizeof(buf) ? (size_t)r : sizeof(buf) - 1;
    if (is_std_stream(f)) { log_std(buf, len); return r; }
    return LB(fwrite)(buf, 1, len, f);
}

/* ------------------------------------------------------------------------ */
/* Memory probe: log newlib heap use whenever the engine opens a resource.   */
/* ------------------------------------------------------------------------ */

#include <malloc.h>
#include <psp2/kernel/sysmem.h>
#include <vitaGL.h>
extern int _newlib_heap_size_user;
#include "reimpl/io.h"

char last_dds[64];
int last_dds_levels;

static void site_reset(void);
extern volatile int port_boot_done; /* bootload.c */
void warband_mem_scene(const char *where, const void *mission);
FILE *fopen_warband(const char *fname, const char *mode) {
    if (sv_state) { /* savefast.c: new_game.sav inside a save goes to RAM (and its read-back) */
        FILE *c = savefast_fopen(fname, mode);
        if (c)
            return c;
    }
    /* Mission/game start re-reads module data: account its allocations separately. */
    if (fname && (strstr(fname, "Modules/Native/factions.txt") || strstr(fname, "Savegames/Native/sg08.sav")))
        site_reset();
    if (fname && mode && mode[0] == 'r' && port_boot_done && strstr(fname, "Savegames/Native/sg") && strstr(fname, ".sav"))
        warband_mem_scene("save opened", NULL);
    /* Boot timing: restore_module_data reads ~20 module files in one long frame. */
    if (!port_boot_done && fname) {
        const char *m = strstr(fname, "Modules/Native/");
        size_t l = m ? strlen(m) : 0;
        if (m && l > 4 && !strcasecmp(m + l - 4, ".txt") && !strchr(m + 15, '/'))
            sceClibPrintf("[boot] open %s\n", m);
    }
    if (fname && (strstr(fname, ".brf") || strstr(fname, ".dds") || strstr(fname, ".sco"))) {
        static int totals_logged = 0;
        if (!totals_logged) {
            totals_logged = 1;
            sceClibPrintf("[mem] vgl total ram=%u vram=%u phy=%u KB, newlib heap=%u KB\n",
                          (unsigned)(vglMemTotal(VGL_MEM_RAM) / 1024), (unsigned)(vglMemTotal(VGL_MEM_VRAM) / 1024),
                          (unsigned)(vglMemTotal(VGL_MEM_PHYCONT) / 1024), (unsigned)(_newlib_heap_size_user / 1024));
        }
#ifdef PERF_BUILD
        static unsigned mem_probe_n;
        if (mem_probe_n++ % 64 == 0)
#endif
        {
        struct mallinfo mi = mallinfo();
        SceKernelFreeMemorySizeInfo fm = { .size = sizeof(fm) };
        sceKernelGetFreeMemorySize(&fm);
        sceClibPrintf("[mem] used=%u KB arena=%u KB free main=%u cdram=%u phy=%u KB vgl ram=%u vram=%u KB before %s\n",
                      (unsigned)(mi.uordblks / 1024), (unsigned)(mi.arena / 1024),
                      (unsigned)(fm.size_user / 1024), (unsigned)(fm.size_cdram / 1024),
                      (unsigned)(fm.size_phycont / 1024),
                      (unsigned)(vglMemFree(VGL_MEM_RAM) / 1024), (unsigned)(vglMemFree(VGL_MEM_VRAM) / 1024), fname);
        }
    }
    if (fname && strstr(fname, ".dds")) {
        const char *b = strrchr(fname, '/');
        b = b ? b + 1 : fname;
        strncpy(last_dds, b, sizeof(last_dds) - 1);
        /* One open: read the header for the mip count, then rewind for the engine. */
        FILE *f = fopen_soloader(fname, mode);
        last_dds_levels = 0;
        if (f) {
            uint32_t h[8] = { 0 };
            if (fread(h, 4, 8, f) == 8 && h[0] == 0x20534444) /* "DDS " */
                last_dds_levels = (h[2] & 0x20000) && h[7] > 1 ? (int)h[7] : 1;
            fseek(f, 0, SEEK_SET);
        }
        return f;
    }
    return fopen_soloader(fname, mode);
}

/* ------------------------------------------------------------------------ */
/* Heap spill: the engine keeps every model of module.ini in RAM (~270 MB).  */
/* When the newlib heap runs out, engine allocations continue in a CDRAM     */
/* mspace reserved before vitaGL takes the rest of CDRAM. A newlib reserve   */
/* is released at that moment so libc internals (fopen buffers etc.) still   */
/* have room, and from then on the engine allocates from the spill first.    */
/* Each spill block carries a 16-byte header with its size (Vita3K lacks     */
/* sceClibMspaceMallocUsableSize).                                           */
/* ------------------------------------------------------------------------ */

#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/io/stat.h>
#include <psp2/io/fcntl.h>

#define RESERVE_SIZE (16 * 1024 * 1024)
#define SPILL_HDR    16
/* The reserve is 4 chunks: re-arming it later needs no 16 MB contiguous hole. */
#define RESERVE_CHUNKS 4
#define RESERVE_CHUNK  (RESERVE_SIZE / RESERVE_CHUNKS)
/* Back to newlib-first: checked after this much newlib memory was freed in spill mode,
 * done when newlib has the reserve plus this margin free (hysteresis). */
#define REARM_FREED   (24u * 1024 * 1024)
#define REARM_MARGIN  (32u * 1024 * 1024)
/* ...and no sooner than this long after the switch to spill-first (measured: newlib-first at 291 s,
 * spill-first again 3 s later). */
#define REARM_MIN_US  (15ull * 1000 * 1000)
#define BIG_BLOCK     (2u * 1024 * 1024)
/* A request this large that newlib refuses while newlib still has LARGE_KEEP_FREE beyond it free
 * is fragmentation, not a full heap: it goes to the spill alone, the mode stays newlib-first
 * (measured: 3.6 MB and 9.5 MB Game::load_module_data vectors failed with ~21 MB newlib free). */
#define LARGE_REQ       (1u * 1024 * 1024)
#define LARGE_KEEP_FREE (8u * 1024 * 1024)

typedef struct {
    const char *name;
    SceKernelMemBlockType type;
    SceSize size;
    SceClibMspace ms;
    uintptr_t lo, hi;
    size_t used; /* live bytes in this tier (spill_mutex) */
    int role;    /* spill_arena (spill_policy.h) */
} spill_pool;

/* PHYCONT is cached main RAM (fast); USER_CDRAM_RW is mapped non-cached (attribute nibble 8, like
 * USER_MAIN_NC_RW), so every CPU access to it bypasses L1 and L2.
 * The 12 MB cached PHYCONT tier is split into phymajor (11 MB, requests >= SPILL_LARGE_MIN only)
 * and phycont (1 MB, shared): small spill blocks used to scatter over the whole cached tier and
 * left no contiguous 7-8 MB block for a big mission setup allocation when newlib was fragmented.
 * [spill] lines and the [mem] line still report both PHYCONT arenas as one phy tier.
 * vitaGL never touched its 26 MB PHYCONT pool in any earlier device log (phy=26623 of 26624 KB);
 * it keeps the other 14 MB, sized at vglInit. Off with ux0:data/warband/nospillphy (the earlier
 * layout). ux0:data/warband/spillphy = total MB (4..22). */
static spill_pool spill_pools[] = {
#ifndef VITA3K_BUILD
    { "phymajor", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_RW, 11 * 1024 * 1024, NULL, 0, 0, 0, SPILL_ARENA_LARGE },
    { "phycont",  SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_RW,  1 * 1024 * 1024, NULL, 0, 0, 0, SPILL_ARENA_SHARED },
#endif
#ifdef VITA3K_BUILD
    /* Vita3K (memory-patched build): its Vulkan renderer crashes on CPU heap data in CDRAM. */
    { "user",     SCE_KERNEL_MEMBLOCK_TYPE_USER_RW,              64 * 1024 * 1024, NULL, 0, 0, 0, SPILL_ARENA_OTHER },
#else
    /* 44 MB (was 60): the other 16 MB become vitaGL VRAM (it takes the rest of CDRAM) while the
     * newlib heap grows by 16 MB (main.c) and vitaGL RAM shrinks by as much: vitaGL total unchanged.
     * ux0:data/warband/spillcdram = MB (16..60). */
    { "cdram",    SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,        44 * 1024 * 1024, NULL, 0, 0, 0, SPILL_ARENA_CDRAM },
#endif
};
#define SPILL_POOLS (sizeof(spill_pools) / sizeof(spill_pools[0]))
int port_flag(const char *name); /* bootcuts.c */
static void mpb_init(void);      /* multiplayer_data tier, below */

static int spill_ready;
static size_t spill_used, spill_logged;
/* sceClibMspace has no locking; the engine allocates from several threads. */
static SceKernelLwMutexWork spill_mutex;
static void *newlib_reserve[RESERVE_CHUNKS];
static volatile int spill_first;
/* Spill failures are counted, not printed one by one: a log line costs ~11 ms on the SD card. */
static unsigned spill_fail_n, spill_skip_n, spill_calls, spill_fail_at;
static size_t spill_fail_last, spill_fail_min = (size_t)-1;
static size_t newlib_freed, fallback_bytes;  /* approximate (racy adds are fine) */
static volatile int mode_busy;
static SceInt64 spill_since;                 /* process time (us) of the last switch to spill-first */
static unsigned large_fb_n, large_fb_fail_n; /* large requests sent to the spill in newlib-first mode */
static size_t large_fb_bytes;
static int rsv_early_on = 1; /* reserve_check: off with ux0:data/warband/norsvearly (the earlier behaviour) */

/* placement policy (an earlier device log: after the switch every engine allocation went to the uncached
 * CDRAM spill first while newlib held 16-22 MB free; per-agent costs were 1.4-3x the 25v25 ones).
 *  - newlib-first fails: release one reserve chunk and retry before switching (the earlier policy switched with all
 *    4 chunks = 16 MB still held, then sent the rest of the battle to CDRAM).
 *  - after the switch: newlib first as long as the estimated newlib free stays above size + nl_floor
 *    (default 4 MB, ux0:data/warband/nlfloor = MB), else the spill, else newlib.
 * ux0:data/warband/spillfirst restores the earlier policy (spill-first, no step release). */
static int pol_c19;
static size_t nl_floor = 4u * 1024 * 1024;
/* Cheap newlib-free estimate: mallinfo() walks every free chunk (newlib mallocr), so it is taken now
 * and then and the wrappers' own newlib allocs/frees are added in between (vitaGL/libc are not
 * seen; the refresh corrects that). */
static size_t nl_cached;
static volatile int nl_delta;
static volatile unsigned nl_tick;
static unsigned nl_refresh_n, nl_refresh_us, nl_refresh_max_us;
/* [spill] probe counters (approximate, racy adds are fine) */
static unsigned pol_nl_n, pol_spill_n, pol_floor_n, pol_nlfail_n, pol_step_n;
static uint64_t pol_nl_bytes, pol_spill_bytes;
/* FMOD sample/stream data: FMOD_Memory_Initialize callbacks put it in the spill. */
static int fmod_spill_on = 1, fmod_cb_on;
static unsigned fmod_spill_n, fmod_nl_n;
static volatile int fmod_spill_live, fmod_nl_live;

static void mem_bench(void);
static void fmod_mem_init(void);
static void vgl_lend_init(void); /* below warband_spare_free */

/* cold call sites: large engine arrays that are read rarely (scene setup, dialogs) go to the
 * spill (CDRAM first, like FMOD data) in every mode, so newlib keeps room for hot data. Measured
 * [big] lines (camp1/camp2): Game::load_module_data new[] of the Site table (554 x 17.2 KB, read at
 * scene setup, by visitor ops and Mission::tick_entries) and Conversation_manager::read (dialog
 * text, read when a dialog is shown). Off: ux0:data/warband/nocoldsite. */
static int coldsite_on = 1;
static const uint32_t cold_sites[] = {
    0x30B5C0, /* Game::load_module_data+0x8d8: Site table, 9508 KB */
    0x0C95A8, /* Conversation_manager::read+0x10c: 2047 KB */
};
static unsigned cold_n, cold_fail_n;
static volatile int cold_live;
static int is_cold_site(uintptr_t lr, size_t size) {
    if (!coldsite_on || size < 256 * 1024)
        return 0;
    uint32_t off = (uint32_t)(lr - so_mod.text_base);
    for (unsigned i = 0; i < sizeof(cold_sites) / sizeof(cold_sites[0]); i++)
        if (off == cold_sites[i])
            return 1;
    return 0;
}

/* emergency tier: when newlib, the reserve and both spill tiers have nothing left, an engine
 * request is served from vitaGL's own pools (PHYCONT, then VRAM, then RAM; each keeps 4 MB back for
 * vitaGL) instead of returning NULL (operator new without exceptions = NULL dereference). Same 16 B
 * header as the spill (word 0 size, word 1 lr, word 2 magic). Off: ux0:data/warband/noemergency. */
#define EMERG_MAGIC 0xE3E5C24Du
#define EMERG_KEEP  (4u * 1024 * 1024)
#define EMERG_KEEP_LAST (1u * 1024 * 1024) /* last pass (rescue_on) */
static int rescue_on = 1;             /* nogov_rescue / nogov turn it off */
static unsigned rescue_last_n;
vglMemType vgl_mem_get_type_by_addr(void *addr); /* vitaGL mem_utils.c (VGL_MEM_ALL = in no pool) */
static int emerg_on = 1;
static volatile int emerg_live_n;
static volatile int emerg_live;
static unsigned emerg_n, emerg_fail_n;
static size_t emerg_logged;
static inline int is_emerg(const void *p) {
    if (!emerg_live_n || !p)
        return 0;
    int t = vgl_mem_get_type_by_addr((void *)p);
    return t >= VGL_MEM_VRAM && t < VGL_MEM_EXTERNAL && ((const uint32_t *)p)[-2] == EMERG_MAGIC;
}
static void *emerg_alloc(size_t size, uintptr_t lr, size_t keep, int no_vram) {
    static const vglMemType order[] = { VGL_MEM_PHYCONT, VGL_MEM_VRAM, VGL_MEM_RAM };
    if (!emerg_on || size > (64u << 20))
        return NULL;
    for (unsigned i = 0; i < sizeof(order) / sizeof(order[0]); i++) {
        if ((no_vram && order[i] == VGL_MEM_VRAM) || vglMemFree(order[i]) < size + SPILL_HDR + keep)
            continue;
        uint32_t *b = vglAlloc((uint32_t)(size + SPILL_HDR), order[i]);
        if (!b)
            continue;
        b[0] = (uint32_t)size;
        b[1] = (uint32_t)lr;
        b[2] = EMERG_MAGIC;
        b[3] = order[i];
        __sync_fetch_and_add(&emerg_live_n, 1);
        int live = __sync_add_and_fetch(&emerg_live, (int)size);
        emerg_n++;
        if ((size_t)live > emerg_logged + (4u << 20) || emerg_n == 1) {
            emerg_logged = (size_t)live;
            sceClibPrintf("[mem] EMERGENCY alloc %u KB from vgl %s (lr %x), %u KB live in %d blocks\n",
                          (unsigned)(size >> 10), order[i] == VGL_MEM_PHYCONT ? "phy" : order[i] == VGL_MEM_VRAM ? "vram" : "ram",
                          (unsigned)(lr - so_mod.text_base), (unsigned)(live >> 10), emerg_live_n);
        }
        return (uint8_t *)b + SPILL_HDR;
    }
    emerg_fail_n++;
    return NULL;
}
static inline size_t emerg_size(const void *p) {
    return ((const uint32_t *)p)[-4];
}
static void emerg_free(void *p) {
    size_t sz = emerg_size(p);
    ((uint32_t *)p)[-2] = 0;
    __sync_fetch_and_sub(&emerg_live, (int)sz);
    vglFree((uint8_t *)p - SPILL_HDR);
    __sync_fetch_and_sub(&emerg_live_n, 1);
}

static size_t read_mb_file(const char *path, size_t def) {
#ifdef WARBAND_RELEASE
    (void)path; /* release: no switch files (nlfloor, spillphy, spillcdram, stagecap) */
    return def;
#endif
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0)
        return def;
    char b[16] = { 0 };
    sceIoRead(fd, b, sizeof(b) - 1);
    sceIoClose(fd);
    int v = 0;
    for (char *c = b; *c >= '0' && *c <= '9'; c++)
        v = v * 10 + (*c - '0');
    return v > 0 && v < 64 ? (size_t)v << 20 : def;
}

size_t warband_read_mb(const char *path, size_t def) {
    return read_mb_file(path, def);
}

void warband_spill_init(void) {
    sceKernelCreateLwMutex(&spill_mutex, "warband_spill", 0, 0, NULL);
    plk[PLK_SPILL].work = &spill_mutex;
    int nophy = dev_file(DATA_PATH "nospillphy");
    pol_c19 = dev_file(DATA_PATH "spillfirst");
    fmod_spill_on = !dev_file(DATA_PATH "nofmodspill");
    nl_floor = read_mb_file(DATA_PATH "nlfloor", nl_floor);
    coldsite_on = !dev_file(DATA_PATH "nocoldsite");
    emerg_on = !dev_file(DATA_PATH "noemergency");
    for (unsigned i = 0; i < SPILL_POOLS; i++) {
        spill_pool *sp = &spill_pools[i];
        /* tier sizes from files (MB), checked against what vitaGL needs to keep */
        if (sp->type == SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_RW) {
            /* spillphy is the total of both PHYCONT arenas: phymajor gets all but the small shared arena */
            size_t v = read_mb_file(DATA_PATH "spillphy", 12u << 20);
            v = v > (22u << 20) ? (22u << 20) : v < (4u << 20) ? (4u << 20) : v;
            size_t small = v >= (8u << 20) ? (1u << 20) : v / 4;
            sp->size = (SceSize)(sp->role == SPILL_ARENA_LARGE ? v - small : small);
        } else if (sp->type == SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW) {
            size_t v = read_mb_file(DATA_PATH "spillcdram", sp->size);
            sp->size = v > (60u << 20) ? (60u << 20) : v < (16u << 20) ? (16u << 20) : v;
        }
        if (nophy && sp->type == SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_RW) {
            sceClibPrintf("[spill] %s tier off (nospillphy)\n", sp->name);
            continue;
        }
        SceUID blk = sceKernelAllocMemBlock("warband_spill", sp->type, sp->size, NULL);
        if (blk < 0) {
            sceClibPrintf("[spill] %s block failed: 0x%08X\n", sp->name, blk);
            continue;
        }
        void *base;
        sceKernelGetMemBlockBase(blk, &base);
        sp->ms = sceClibMspaceCreate(base, sp->size);
        sp->lo = (uintptr_t)base;
        sp->hi = sp->lo + sp->size;
        spill_ready = 1;
        sceClibPrintf("[spill] %u MB %s at %p\n", (unsigned)(sp->size >> 20), sp->name, base);
    }
    for (unsigned i = 0; i < RESERVE_CHUNKS; i++)
        newlib_reserve[i] = malloc(RESERVE_CHUNK);
    rsv_early_on = !dev_file(DATA_PATH "norsvearly");
    rescue_on = !port_flag("nogov") && !port_flag("nogov_rescue");
    mpb_init(); /* after soloader_init_all, so the engine's constructors have run */
    sceClibPrintf("[gov] rescue path %s (reserve chunk, relief wait, emergency tier 1 MB keep)\n",
                  rescue_on ? "on" : "off (nogov_rescue)");
    sceClibPrintf("[spill] reserve %u x %u MB, early release for vitaGL %s\n", RESERVE_CHUNKS, RESERVE_CHUNK >> 20,
                  rsv_early_on ? "on" : "off (norsvearly)");
    sceClibPrintf("[spill] policy %s, newlib floor %u MB, FMOD sample data to spill %s\n",
                  pol_c19 ? "C19 spill-first (spillfirst)" : "newlib-first + floor, step reserve release",
                  (unsigned)(nl_floor >> 20), fmod_spill_on ? "on" : "off (nofmodspill)");
    unsigned phy_mb = 0, cd_mb = 0;
    for (unsigned i = 0; i < SPILL_POOLS; i++) {
        if (spill_pools[i].type == SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW)
            cd_mb += (unsigned)(spill_pools[i].size >> 20);
        else
            phy_mb += (unsigned)(spill_pools[i].size >> 20);
    }
    sceClibPrintf("[c24] newlib heap %u MB, spill phycont %u MB cdram %u MB, cold sites %s, emergency tier %s\n",
                  (unsigned)(_newlib_heap_size_user >> 20), phy_mb, cd_mb, coldsite_on ? "on" : "off (nocoldsite)",
                  emerg_on ? "on" : "off (noemergency)");
    extern int bc_membench; /* bootcuts.c: 1 = skip (~75 ms), noboot_membench runs it */
    if (!bc_membench)
        mem_bench();
    fmod_mem_init();
    vgl_lend_init();
}

/* ---- multiplayer_data tier --------------------------------------------------------------------
 * The engine's global multiplayer_data (16.5 MB .bss, 0x7bace0 in the .so) holds 250 Network_player
 * records of 0x101D8 bytes from +0x128. Each record is mostly two packet queues of 20 slots x 0x600
 * (a 1500 B MTU buffer plus count/capacity/pointer words), [+0x60, +0xF068). Only the network
 * protocol code touches them (Multiplayer_data / Network_player ctor, the mbnet send/receive paths);
 * the single player code that reads multiplayer_data (Mission::clear_scene, Agent::tick/become_dead,
 * update_agent_groups, add_event_to_send...) uses the record head (+0..+0x60) and tail (+0xF070..),
 * and so does ~Network_player. With no multiplayer on the Vita those queues are 15 MB of idle
 * cached RAM. Here they become an extra spill tier for requests up to MPB_MAXREQ:
 *  - at init (after the engine's constructors) every slot of every record must still hold exactly
 *    what the constructor wrote (count 0, capacity 12000, buffer pointer = slot + 8, queue counts 0):
 *    the layout is the one assumed and nothing has used a queue; otherwise the tier stays off.
 *  - records 0, 1, 248 and 249 are not used: they stay canaries (checksum at init, compared at every
 *    mission setup, mission end, map and every ~30 s). A change stops new blocks in the tier at once,
 *    is logged ("[gov] mpbss canary CHANGED") and written to ux0:data/warband/gov_mpbss_broken, which
 *    keeps the tier off at the next boots (delete the file to allow it again).
 *  - every block carries MPB_MAGIC in its header; a free that finds it changed leaks the block
 *    (logged) instead of handing a damaged block to the mspace.
 * Switches: nogov_mpbss (off), gov_mpbcanary (no blocks, all 250 records checked as canaries: the
 * pure canary run). nogov turns it off too. */
#define MPB_STRIDE   0x101D8u
#define MPB_PLAYERS  250
#define MPB_P0       0x128u
#define MPB_QLO      0x60u
#define MPB_QHI      0xF068u
#define MPB_SPAN     (MPB_QHI - MPB_QLO) /* 61448 */
#define MPB_FIRST    2
#define MPB_LAST     247
#define MPB_N        (MPB_LAST - MPB_FIRST + 1)
#define MPB_MAXREQ   (48u * 1024)
#define MPB_SMALL    (16u * 1024)          /* spill mode: requests up to this try the tier first */
#define MPB_MAGIC    0x4D504253u           /* "MPBS", header word 2 */
#define MPB_CANARY_N 4
static const int mpb_canary_rec[MPB_CANARY_N] = { 0, 1, 248, 249 };
static int mpb_state;                      /* 0 off, 1 tier on, 2 canary only */
static uintptr_t mpb_obj;                  /* multiplayer_data */
static SceClibMspace mpb_ms[MPB_N];
static uint32_t mpb_used_k[MPB_N];         /* bytes handed out per record, headers included */
static unsigned mpb_hint, mpb_blocks, mpb_bad_hdr, mpb_checks, mpb_fail_n;
static volatile int mpb_stop;              /* canary changed: no new blocks */
static uint32_t mpb_sum[MPB_PLAYERS];
static spill_pool mpb_pool = { "mpbss", 0, 0, NULL, 0, 0, 0, SPILL_ARENA_OTHER }; /* lo/hi: queue span of FIRST..LAST */
static char mpb_why[96];

static inline uintptr_t mpb_rec(int k) {
    return mpb_obj + MPB_P0 + (uintptr_t)k * MPB_STRIDE;
}
static uint32_t mpb_checksum(int k) {
    const uint32_t *w = (const uint32_t *)(mpb_rec(k) + MPB_QLO), *e = w + MPB_SPAN / 4;
    uint32_t h = 0x811C9DC5u;
    for (; w < e; w++)
        h = (h ^ *w) * 16777619u + (h >> 15);
    return h;
}
/* The constructor's state of one record's queues (Network_player::Network_player 0x140eac). */
static int mpb_pristine(int k) {
    uintptr_t r = mpb_rec(k);
    if (*(const uint32_t *)(r + 0x7860) || *(const uint32_t *)(r + MPB_QHI))
        return 0;
    for (int q = 0; q < 2; q++)
        for (int s = 0; s < 20; s++) {
            uintptr_t slot = r + (q ? 0x7868u : 0x60u) + (uintptr_t)s * 0x600u;
            const uint32_t *w = (const uint32_t *)slot;
            if (w[0] != 0 || w[1] != 12000 || *(const uint32_t *)(slot + 0x5E8) != slot + 8 ||
                *(const uint32_t *)(slot + 0x5E4) || *(const uint32_t *)(slot + 0x5EC) ||
                *(const uint32_t *)(slot + 0x5F0) || *(const uint32_t *)(slot + 0x5F8) || *(const uint32_t *)(slot + 0x5FC))
                return 0;
        }
    return 1;
}

static void mpb_init(void) {
    if (port_flag("nogov") || port_flag("nogov_mpbss")) {
        sceClibPrintf("[gov] mpbss tier off (%s)\n", port_flag("nogov") ? "nogov" : "nogov_mpbss");
        return;
    }
    if (port_flag("gov_mpbss_broken")) {
        sceClibPrintf("[gov] mpbss tier off: gov_mpbss_broken (an earlier canary changed; delete the file to retry)\n");
        return;
    }
    mpb_obj = so_symbol(&so_mod, "multiplayer_data");
    if (!mpb_obj || (mpb_obj & 7)) {
        sceClibPrintf("[gov] mpbss tier OFF: multiplayer_data not found\n");
        return;
    }
    for (int k = 0; k < MPB_PLAYERS; k++)
        if (!mpb_pristine(k)) {
            sceClibPrintf("[gov] mpbss tier OFF: record %d queues not in the constructor's state (layout or use)\n", k);
            return;
        }
    int canary_only = port_flag("gov_mpbcanary");
    for (int k = 0; k < MPB_PLAYERS; k++)
        mpb_sum[k] = mpb_checksum(k);
    if (canary_only) {
        mpb_state = 2;
        sceClibPrintf("[gov] mpbss canary run (gov_mpbcanary): %u records x %u B checked, no blocks\n", MPB_PLAYERS,
                      MPB_SPAN);
        return;
    }
    size_t cap = 0;
    for (int i = 0; i < MPB_N; i++) {
        mpb_ms[i] = sceClibMspaceCreate((void *)(mpb_rec(MPB_FIRST + i) + MPB_QLO), MPB_SPAN);
        if (!mpb_ms[i]) {
            sceClibPrintf("[gov] mpbss tier OFF: mspace %d failed\n", i);
            for (int j = 0; j < i; j++)
                sceClibMspaceDestroy(mpb_ms[j]);
            return;
        }
        cap += MPB_SPAN;
    }
    mpb_pool.size = cap;
    mpb_pool.lo = mpb_rec(MPB_FIRST) + MPB_QLO;
    mpb_pool.hi = mpb_rec(MPB_LAST) + MPB_QHI;
    mpb_state = 1;
    sceClibPrintf("[spill] %u MB mpbss at %p (multiplayer_data packet queues, records %d..%d, %u x %u B = %u KB, "
                  "requests <= %u KB; canaries 0 1 248 249)\n",
                  (unsigned)(cap >> 20), (void *)mpb_pool.lo, MPB_FIRST, MPB_LAST, MPB_N, MPB_SPAN,
                  (unsigned)(cap >> 10), MPB_MAXREQ >> 10);
}

static void mpb_mark_broken(const char *where, int k) {
    mpb_stop = 1;
    sceClibSnprintf(mpb_why, sizeof(mpb_why), "record %d changed (%s)", k, where);
    sceClibPrintf("[gov] mpbss canary CHANGED at %s: record %d (queue bytes differ from boot); no new blocks, "
                  "%u blocks / %u KB stay; written gov_mpbss_broken\n",
                  where, k, mpb_blocks, (unsigned)(mpb_pool.used >> 10));
    SceUID fd = sceIoOpen(DATA_PATH "gov_mpbss_broken", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd >= 0) {
        sceIoWrite(fd, mpb_why, strlen(mpb_why));
        sceIoClose(fd);
    }
}

/* Canary check (game thread: memgov.c checkpoints). Returns 1 when everything is unchanged. */
int warband_mpb_check(const char *where) {
    if (!mpb_state || mpb_stop)
        return !mpb_stop;
    mpb_checks++;
    if (mpb_state == 2) {
        for (int k = 0; k < MPB_PLAYERS; k++)
            if (mpb_checksum(k) != mpb_sum[k]) {
                mpb_mark_broken(where, k);
                return 0;
            }
        return 1;
    }
    for (int i = 0; i < MPB_CANARY_N; i++) {
        int k = mpb_canary_rec[i];
        if (mpb_checksum(k) != mpb_sum[k]) {
            mpb_mark_broken(where, k);
            return 0;
        }
    }
    return 1;
}

/* [gov] summary (memgov.c lines): state, KB used/total, blocks, checks. */
void warband_mpb_stats(unsigned *used_kb, unsigned *cap_kb, unsigned *blocks, const char **state) {
    *used_kb = (unsigned)(mpb_pool.used >> 10);
    *cap_kb = mpb_state == 1 ? (unsigned)(mpb_pool.size >> 10) : 0;
    *blocks = mpb_blocks;
    *state = !mpb_state ? "off" : mpb_stop ? "STOPPED (canary)" : mpb_state == 2 ? "canary run" : "on";
}

/* Under spill_mutex. */
static void *mpb_alloc_locked(size_t size) {
    if (mpb_state != 1 || mpb_stop || size > MPB_MAXREQ)
        return NULL;
    size_t need = size + SPILL_HDR + 16; /* + mspace chunk overhead */
    for (unsigned t = 0; t < MPB_N; t++) {
        unsigned i = (mpb_hint + t) % MPB_N;
        if (mpb_used_k[i] + need + 512 > MPB_SPAN)
            continue;
        uint8_t *b = sceClibMspaceMalloc(mpb_ms[i], size + SPILL_HDR);
        if (!b)
            continue;
        mpb_hint = i;
        *(size_t *)b = size;
        ((uint32_t *)b)[2] = MPB_MAGIC;
        ((uint32_t *)b)[3] = i;
        mpb_used_k[i] += (uint32_t)need;
        mpb_pool.used += size;
        mpb_blocks++;
        return b + SPILL_HDR;
    }
    mpb_fail_n++;
    return NULL;
}

/* Under spill_mutex; p is inside mpb_pool. Returns the size freed (0: header damaged, leaked). */
static size_t mpb_free_locked(void *p) {
    uint32_t *h = (uint32_t *)((uint8_t *)p - SPILL_HDR);
    unsigned i = (unsigned)(((uintptr_t)p - (mpb_obj + MPB_P0)) / MPB_STRIDE) - MPB_FIRST;
    if (h[2] != MPB_MAGIC || h[3] != i || i >= MPB_N) {
        mpb_bad_hdr++;
        return 0;
    }
    size_t sz = h[0];
    h[2] = 0;
    uint32_t need = (uint32_t)(sz + SPILL_HDR + 16);
    mpb_used_k[i] = mpb_used_k[i] > need ? mpb_used_k[i] - need : 0;
    mpb_pool.used -= sz;
    mpb_blocks--;
    sceClibMspaceFree(mpb_ms[i], h);
    return sz;
}

static inline spill_pool *spill_owner(const void *p) {
    for (unsigned i = 0; i < SPILL_POOLS; i++)
        if ((uintptr_t)p >= spill_pools[i].lo && (uintptr_t)p < spill_pools[i].hi)
            return &spill_pools[i];
    if (mpb_state == 1 && (uintptr_t)p >= mpb_pool.lo && (uintptr_t)p < mpb_pool.hi)
        return &mpb_pool;
    return NULL;
}

static inline int in_spill(const void *p) {
    return spill_owner(p) != NULL;
}

static inline size_t spill_size(const void *p) {
    return *(const size_t *)((const uint8_t *)p - SPILL_HDR);
}

static void *spill_alloc_locked(size_t size, size_t *log_kb, int cold);

/* [spill] site table: live spill bytes per caller (lr in the block header, word 1). Updated
 * under spill_mutex; spill allocations are rare outside a full newlib. FMOD callbacks use
 * 0xF0000000 | memory type. */
#define SS_MAX 128
static struct { uintptr_t lr; int live; unsigned n, live_n; } ss_tab[SS_MAX];
static unsigned ss_slot(uintptr_t lr) {
    unsigned h = ((uint32_t)lr >> 1) * 2654435761u >> 25; /* 7 bits */
    for (unsigned k = 0; k < SS_MAX; k++) {
        unsigned i = (h + k) & (SS_MAX - 1);
        if (ss_tab[i].lr == lr || !ss_tab[i].lr) {
            ss_tab[i].lr = lr;
            return i;
        }
    }
    return 0; /* full: lumped into slot 0 */
}

/* may_skip: the caller has a malloc() fallback, so a request at least as large as one that
 * failed within the last 1024 spill calls goes straight there without searching the mspace. */
static void *spill_alloc_lr_ex(size_t size, int may_skip, uintptr_t lr, int force_cold);
static void *spill_alloc_lr(size_t size, int may_skip, uintptr_t lr) {
    return spill_alloc_lr_ex(size, may_skip, lr, 0);
}
static void *spill_alloc_lr_ex(size_t size, int may_skip, uintptr_t lr, int force_cold) {
    if (!spill_ready)
        return NULL;
    unsigned call = ++spill_calls;
    if (spill_skip_ok(size, may_skip) && size >= spill_fail_min && call - spill_fail_at < 1024) {
        spill_skip_n++;
        return NULL;
    }
    unsigned fails = 0;
    size_t used = 0, in_use_kb = 0;
    /* FMOD sample/file data is cold: CDRAM first, so the cached PHYCONT tier stays for engine data.
     * Only the data tag 0xF0 (fmod_alloc_cb) and, without callbacks, the >= 16 KB requests from FMOD's
     * text (fmod_lr_route); FMOD's other memory (0xF1: channels, DSP state) is hot and keeps the
     * normal order (review fix: 0xF1 and small FMOD-text requests went to uncached CDRAM first). */
    int cold = force_cold ? force_cold : (lr >> 24) == 0xF0u ||
               (size >= 16 * 1024 && fmod_mod.text_base && lr >= fmod_mod.text_base &&
                lr < fmod_mod.text_base + fmod_mod.text_size);
    plk_lock(&spill_mutex, PLK_SPILL);
    void *p = spill_alloc_locked(size, &in_use_kb, cold);
    if (p) {
        ((uint32_t *)p)[-3] = (uint32_t)lr; /* header word 1 (word 0 = size) */
        unsigned i = ss_slot(lr);
        ss_tab[i].live += (int)size;
        ss_tab[i].n++;
        ss_tab[i].live_n++;
    } else {
        fails = ++spill_fail_n;
        spill_fail_last = size;
        if (size < spill_fail_min || call - spill_fail_at >= 1024)
            spill_fail_min = size;
        spill_fail_at = call;
        used = spill_used;
    }
    plk_unlock(&spill_mutex, PLK_SPILL);
    if (in_use_kb) /* printed after the unlock */
        sceClibPrintf("[spill] in use: %u KB\n", (unsigned)in_use_kb);
    if (fails && (fails <= 4 || (fails & 1023) == 0))
        sceClibPrintf("[spill] full: %u failures (%u skipped), last %u bytes, %u KB in use\n", fails, spill_skip_n,
                      (unsigned)size, (unsigned)(used / 1024));
    return p;
}

static void *spill_alloc_locked(size_t size, size_t *log_kb, int cold) {
    /* hot requests up to MPB_SMALL try the multiplayer_data tier first (cached RAM like the
     * PHYCONT tier, which keeps its contiguous room for the bigger ones); any other request up to
     * MPB_MAXREQ tries it after the regular tiers. Cold sites (cold == 2) stay CDRAM only. */
    int mpb_first = !cold && size <= MPB_SMALL;
    void *m = mpb_first ? mpb_alloc_locked(size) : NULL;
    if (!m) {
        for (unsigned k = 0; k < SPILL_POOLS; k++) {
            unsigned i = cold ? SPILL_POOLS - 1 - k : k;
            spill_pool *sp = &spill_pools[i];
            /* cold == 2 (cold sites): CDRAM/platform tier only; phymajor only gets large requests
             * in normal mode (see spill_policy.h) */
            if (!sp->ms || !spill_tier_allowed(sp->role, size, cold))
                continue;
            uint8_t *b = sceClibMspaceMalloc(sp->ms, size + SPILL_HDR);
            if (!b)
                continue;
            *(size_t *)b = size;
            spill_used += size;
            spill_pools[i].used += size;
            if (spill_used > spill_logged + 4 * 1024 * 1024) {
                spill_logged = spill_used;
                *log_kb = spill_used / 1024;
            }
            return b + SPILL_HDR;
        }
        if (mpb_first || cold == 2 || !(m = mpb_alloc_locked(size)))
            return NULL;
    }
    spill_used += size;
    if (spill_used > spill_logged + 4 * 1024 * 1024) {
        spill_logged = spill_used;
        *log_kb = spill_used / 1024;
    }
    return m;
}

static void spill_free(void *p) {
    spill_pool *sp = spill_owner(p);
    plk_lock(&spill_mutex, PLK_SPILL);
    size_t sz = spill_size(p);
    unsigned lr = ((const uint32_t *)p)[-3];
    if (sp == &mpb_pool) {
        /* the tier keeps its own counts; a damaged header is leaked, never freed */
        size_t f = mpb_free_locked(p);
        if (!f) {
            unsigned bad = mpb_bad_hdr;
            plk_unlock(&spill_mutex, PLK_SPILL);
            if (bad <= 4 || (bad & 255) == 0)
                sceClibPrintf("[gov] mpbss block header changed at %p (lr %x): leaked, %u so far\n", p, lr, bad);
            return;
        }
    } else {
        sp->used -= sz;
        sceClibMspaceFree(sp->ms, (uint8_t *)p - SPILL_HDR);
    }
    spill_used -= sz;
    {
        unsigned i = ss_slot((uintptr_t)lr);
        ss_tab[i].live -= (int)sz;
        ss_tab[i].live_n--;
    }
    if (sz >= spill_fail_min)
        spill_fail_min = (size_t)-1; /* a request of that size may fit again */
    plk_unlock(&spill_mutex, PLK_SPILL);
}

static size_t newlib_free_bytes(const struct mallinfo *mi) {
    size_t total = (size_t)_newlib_heap_size_user;
    return total > (size_t)mi->uordblks ? total - (size_t)mi->uordblks : 0;
}

static void spill_mode_log(const char *mode, const char *why, const char *reserve) {
    struct mallinfo mi = mallinfo();
    sceClibPrintf("[spill] mode %s (%s): heap used %u KB, newlib free %u KB, spill %u KB, %u failures, reserve %s\n",
                  mode, why, (unsigned)(mi.uordblks >> 10), (unsigned)(newlib_free_bytes(&mi) >> 10),
                  (unsigned)(spill_used >> 10), spill_fail_n, reserve);
}

static void site_dump_locked(void);
static size_t nl_refresh(void);
static void switch_to_spill(const char *why) {
    if (spill_first || !spill_ready)
        return;
    plk_lock(&spill_mutex, PLK_SPILL);
    void *reserve[RESERVE_CHUNKS] = { 0 };
    int switched = 0;
    if (!spill_first) {
        spill_first = 1;
        switched = 1;
        spill_logged = 0;
        for (unsigned i = 0; i < RESERVE_CHUNKS; i++) {
            reserve[i] = newlib_reserve[i];
            newlib_reserve[i] = NULL;
        }
    }
    plk_unlock(&spill_mutex, PLK_SPILL);
    if (switched) {
        newlib_freed = fallback_bytes = 0;
        spill_since = sceKernelGetProcessTimeWide();
        for (unsigned i = 0; i < RESERVE_CHUNKS; i++)
            free(reserve[i]);
        nl_refresh(); /* the floor policy starts from a real figure */
        spill_mode_log("spill", why, "released");
        site_dump_locked();
    }
}

/* After the engine frees enough newlib memory (a mission's teardown runs at the start of the next
 * one), go back to newlib-first and re-arm the reserve for vitaGL. Never runs inside spill_mutex. */
static void try_newlib_first(const char *why) {
    if (!spill_first || __sync_lock_test_and_set(&mode_busy, 1))
        return;
    /* Hysteresis 1: stay spill-first for REARM_MIN_US. The counters are kept, so the next free
     * after that re-checks without waiting for another REARM_FREED. */
    SceInt64 in_spill_us = sceKernelGetProcessTimeWide() - spill_since;
    if (in_spill_us < (SceInt64)REARM_MIN_US) {
        __sync_lock_release(&mode_busy);
        return;
    }
    size_t freed = newlib_freed, fb = fallback_bytes;
    newlib_freed = fallback_bytes = 0;
    struct mallinfo mi = mallinfo();
    size_t nfree = newlib_free_bytes(&mi);
    char reason[128];
    sceClibSnprintf(reason, sizeof(reason), "%s: %u KB freed, %u KB spill fallback, %u s in spill mode", why,
                    (unsigned)(freed >> 10), (unsigned)(fb >> 10), (unsigned)(in_spill_us / 1000000));
    why = reason;
    /* Hysteresis 2: the reserve plus REARM_MARGIN must be free. */
    if (nfree < RESERVE_SIZE + REARM_MARGIN) {
        static SceInt64 stays_logged;
        SceInt64 now = sceKernelGetProcessTimeWide();
        if (now - stays_logged >= 10ll * 1000 * 1000) {
            stays_logged = now;
            spill_mode_log("spill (stays)", why, "released, not enough headroom");
        }
    } else {
        void *r[RESERVE_CHUNKS] = { 0 };
        int ok = 1, took = 0;
        for (unsigned i = 0; ok && i < RESERVE_CHUNKS; i++)
            ok = (r[i] = malloc(RESERVE_CHUNK)) != NULL;
        if (ok) {
            plk_lock(&spill_mutex, PLK_SPILL);
            if (spill_first) {
                /* switch_to_spill emptied every slot; keep any chunk still held all the same */
                for (unsigned i = 0; i < RESERVE_CHUNKS; i++)
                    if (!newlib_reserve[i]) {
                        newlib_reserve[i] = r[i];
                        r[i] = NULL;
                    }
                spill_first = 0;
                took = 1;
            }
            plk_unlock(&spill_mutex, PLK_SPILL);
        }
        for (unsigned i = 0; i < RESERVE_CHUNKS; i++)
            free(r[i]); /* not taken (or spare) */
        if (took)
            spill_mode_log("newlib", why, "ok");
        else if (!ok)
            spill_mode_log("spill (stays)", why, "failed");
    }
    __sync_lock_release(&mode_busy);
}

/* vitaGL allocates textures/VBOs beyond its pools with plain malloc (VGL_MEM_EXTERNAL), which
 * never reaches malloc_warband_impl, so only an engine request can release the reserve. An earlier build ran a
 * whole battle with 2.4-8 MB newlib free while the 16 MB reserve sat unused. In newlib-first mode
 * one 4 MB chunk is released when newlib free drops below RSV_LOW (one chunk always stays for the
 * switch to spill-first), and taken back when newlib free is above RSV_HIGH again.
 * Checked from perf_tick (10 s), after setup_battle_scene and every 64th engine request >= 64 KB. */
#define RSV_LOW   (6u * 1024 * 1024)
#define RSV_HIGH  (RSV_LOW + RESERVE_CHUNK + 16u * 1024 * 1024)
static unsigned rsv_early, rsv_rearmed;
static unsigned reserve_held(void) {
    unsigned n = 0;
    for (unsigned i = 0; i < RESERVE_CHUNKS; i++)
        n += newlib_reserve[i] != NULL;
    return n;
}
static void reserve_check(const char *where) {
    if (!rsv_early_on || spill_first || !spill_ready || __sync_lock_test_and_set(&mode_busy, 1))
        return;
    struct mallinfo mi = mallinfo();
    size_t nfree = newlib_free_bytes(&mi);
    if (nfree < RSV_LOW) {
        void *c = NULL;
        unsigned held = 0;
        plk_lock(&spill_mutex, PLK_SPILL);
        held = reserve_held();
        if (!spill_first && held > 1)
            for (unsigned i = RESERVE_CHUNKS; i-- > 0;)
                if (newlib_reserve[i]) {
                    c = newlib_reserve[i];
                    newlib_reserve[i] = NULL;
                    break;
                }
        plk_unlock(&spill_mutex, PLK_SPILL);
        if (c) {
            free(c);
            rsv_early++;
            sceClibPrintf("[spill] reserve chunk released early (%s): newlib free %u KB -> %u KB, %u of %u chunks held\n",
                          where, (unsigned)(nfree >> 10), (unsigned)((nfree + RESERVE_CHUNK) >> 10), held - 1,
                          RESERVE_CHUNKS);
        }
    } else if (nfree > RSV_HIGH && reserve_held() < RESERVE_CHUNKS) {
        void *c = malloc(RESERVE_CHUNK);
        if (c) {
            plk_lock(&spill_mutex, PLK_SPILL);
            for (unsigned i = 0; !spill_first && i < RESERVE_CHUNKS; i++)
                if (!newlib_reserve[i]) {
                    newlib_reserve[i] = c;
                    c = NULL;
                    break;
                }
            plk_unlock(&spill_mutex, PLK_SPILL);
            if (c)
                free(c);
            else {
                rsv_rearmed++;
                sceClibPrintf("[spill] reserve chunk re-armed (%s): newlib free %u KB, %u of %u chunks held\n", where,
                              (unsigned)((nfree - RESERVE_CHUNK) >> 10), reserve_held(), RESERVE_CHUNKS);
            }
        }
    }
    __sync_lock_release(&mode_busy);
}

/* Allocation-site accounting (memory probe): cumulative bytes per engine caller. */
#define SITE_MAX 512
static struct { uintptr_t lr; uint32_t kb, n; uint64_t bytes; } sites[SITE_MAX];
static uint64_t site_total, site_next = 16ull << 20;
static SceKernelLwMutexWork site_mutex;
static int site_ready;

static void site_dump(void) {
    int idx[SITE_MAX], n = 0;
    for (int i = 0; i < SITE_MAX; i++) if (sites[i].lr) idx[n++] = i;
    for (int a = 0; a < n; a++) for (int b = a + 1; b < n; b++)
        if (sites[idx[b]].bytes > sites[idx[a]].bytes) { int t = idx[a]; idx[a] = idx[b]; idx[b] = t; }
    sceClibPrintf("[site] total %u KB\n", (unsigned)(site_total >> 10));
    for (int a = 0; a < n && a < 20; a++)
        sceClibPrintf("[site] off=%06X %u KB in %u allocs\n", (unsigned)(sites[idx[a]].lr - so_mod.text_base),
                      (unsigned)(sites[idx[a]].bytes >> 10), (unsigned)sites[idx[a]].n);
}

static void site_dump_locked(void) {
    if (!site_ready)
        return;
    sceKernelLockLwMutex(&site_mutex, 1, NULL);
    site_dump();
    sceKernelUnlockLwMutex(&site_mutex, 1);
}

/* Restart the per-site accounting (e.g. when a mission starts loading). */
static void site_reset(void) {
    if (!site_ready)
        return;
    sceKernelLockLwMutex(&site_mutex, 1, NULL);
    site_dump();
    sceClibMemset(sites, 0, sizeof(sites));
    {
        struct mallinfo mi = mallinfo();
        sceClibPrintf("[site] reset (heap used %u KB, spill %u KB)\n", (unsigned)(mi.uordblks / 1024),
                      (unsigned)(spill_used / 1024));
    }
    sceKernelUnlockLwMutex(&site_mutex, 1);
}

static void site_note(uintptr_t lr, size_t size) {
#ifdef PERF_BUILD
    /* Fast build: no per-allocation accounting, only the big ones. */
    if (size >= 2 * 1024 * 1024) {
        struct mallinfo mi = mallinfo();
        sceClibPrintf("[big] lr=%08X %u KB (heap used %u KB, spill %u KB)\n", (unsigned)lr, (unsigned)(size >> 10),
                      (unsigned)(mi.uordblks >> 10), (unsigned)(spill_used >> 10));
    }
    return;
#endif
    if (!site_ready) {
        site_ready = 1;
        sceKernelCreateLwMutex(&site_mutex, "warband_site", 2, 0, NULL);
    }
    sceKernelLockLwMutex(&site_mutex, 1, NULL);
    unsigned h = (lr >> 1) % SITE_MAX;
    for (unsigned k = 0; k < SITE_MAX; k++) {
        unsigned i = (h + k) % SITE_MAX;
        if (sites[i].lr == lr || !sites[i].lr) {
            sites[i].lr = lr;
            sites[i].bytes += size;
            sites[i].n++;
            break;
        }
    }
    site_total += size;
    if (size >= 2 * 1024 * 1024) {
        struct mallinfo mi = mallinfo();
        sceClibPrintf("[big] lr=%08X %u KB (heap used %u KB, spill %u KB)\n", (unsigned)lr, (unsigned)(size >> 10),
                      (unsigned)(mi.uordblks >> 10), (unsigned)(spill_used >> 10));
    }
    if (site_total >= site_next) {
        site_next += 16ull << 20;
        site_dump();
    }
    sceKernelUnlockLwMutex(&site_mutex, 1);
}

static void *alloc_impl(size_t size, uintptr_t lr);
static void oom_note(uintptr_t lr, size_t size) {
    struct mallinfo mi = mallinfo();
    sceClibPrintf("[oom] lr=%08X size=%u KB (heap used %u KB, spill %u KB) vgl ram=%u vram=%u KB\n",
                  (unsigned)(lr - so_mod.text_base), (unsigned)(size >> 10), (unsigned)(mi.uordblks >> 10),
                  (unsigned)(spill_used >> 10), (unsigned)(vglMemFree(VGL_MEM_RAM) >> 10),
                  (unsigned)(vglMemFree(VGL_MEM_VRAM) >> 10));
}
static int fmod_lr_route(uintptr_t lr, size_t size);
static void *malloc_warband_lr(size_t size, uintptr_t lr);
static void *new_warband_lr(size_t size, uintptr_t lr);
/* [loadprof]: the engine's malloc/new/free on the game thread inside the load window are counted
 * (1 of 16 timed); outside it one flag test */
void *malloc_warband(size_t size) {
    uintptr_t lr = (uintptr_t)__builtin_return_address(0);
    if (__builtin_expect(lp_win, 0)) {
        uint32_t t0 = 0;
        int s = lp_heap_begin(&t0);
        void *p = malloc_warband_lr(size, lr);
        lp_heap_end(s, t0, LPH_ALLOC, (uint32_t)size, p && in_spill(p));
        return p;
    }
    return malloc_warband_lr(size, lr);
}
void *new_warband(size_t size) {
    uintptr_t lr = (uintptr_t)__builtin_return_address(0);
    if (__builtin_expect(lp_win, 0)) {
        uint32_t t0 = 0;
        int s = lp_heap_begin(&t0);
        void *p = new_warband_lr(size, lr);
        lp_heap_end(s, t0, LPH_ALLOC, (uint32_t)size, p && in_spill(p));
        return p;
    }
    return new_warband_lr(size, lr);
}
static void *malloc_warband_lr(size_t size, uintptr_t lr) {
    site_note(lr, size);
    void *p;
    if (fmod_lr_route(lr, size) && (p = spill_alloc_lr(size, 1, lr))) {
        fmod_spill_n++;
        return p;
    }
    p = alloc_impl(size, lr);
    if (!p && size)
        oom_note(lr, size);
    return p;
}
static void *new_warband_lr(size_t size, uintptr_t lr) {
    site_note(lr, size);
    if (is_cold_site(lr, size)) {
        void *c = spill_alloc_lr_ex(size, 0, lr, 2);
        if (c) {
            cold_n++;
            __sync_fetch_and_add(&cold_live, (int)size);
            return c;
        }
        cold_fail_n++;
    }
    void *p = alloc_impl(size ? size : 1, lr);
    if (!p)
        oom_note(lr, size);
    return p;
}

/* ---- newlib-free estimate ---- */
static inline void nl_add(int bytes) {
    __sync_fetch_and_add(&nl_delta, bytes);
}
static size_t nl_refresh(void) {
    uint32_t t0 = sceKernelGetProcessTimeLow();
    struct mallinfo mi = mallinfo();
    size_t f = newlib_free_bytes(&mi);
    nl_cached = f;
    nl_delta = 0;
    uint32_t us = sceKernelGetProcessTimeLow() - t0;
    nl_refresh_n++;
    nl_refresh_us += us;
    if (us > nl_refresh_max_us)
        nl_refresh_max_us = us;
    return f;
}
static inline size_t nl_est(void) {
    long f = (long)nl_cached - (long)nl_delta;
    return f > 0 ? (size_t)f : 0;
}
/* Spill mode: may this request go to newlib? A refresh every 4096 decisions, every 256 when the
 * estimate is within 1 MB of the limit (the walk can take a while on a fragmented heap; its cost
 * is in the [spill] probe line). */
extern volatile int port_in_setup;
static int nl_ok(size_t size) {
    unsigned t = ++nl_tick;
    size_t need = size + nl_floor, est = nl_est();
    int near = est + (1u << 20) > need && est < need + (1u << 20);
    /* every 256 decisions while a scene loads too (vitaGL and libc newlib use is not seen) */
    if ((t & 4095) == 0 || ((near || port_in_setup) && (t & 255) == 0))
        est = nl_refresh();
    return est >= need;
}

/* Newlib-first mode found newlib full: give back one reserve chunk (one always stays for the switch
 * to spill-first) so the caller can retry. Returns 1 if a chunk was released. */
static int reserve_release_one(void) {
    void *c = NULL;
    unsigned held;
    plk_lock(&spill_mutex, PLK_SPILL);
    held = reserve_held();
    if (!spill_first && held > 1)
        for (unsigned i = RESERVE_CHUNKS; i-- > 0;)
            if (newlib_reserve[i]) {
                c = newlib_reserve[i];
                newlib_reserve[i] = NULL;
                break;
            }
    plk_unlock(&spill_mutex, PLK_SPILL);
    if (!c)
        return 0;
    free(c);
    nl_add(-(int)RESERVE_CHUNK);
    pol_step_n++;
    sceClibPrintf("[spill] reserve chunk released (newlib full): %u of %u chunks held\n", held - 1, RESERVE_CHUNKS);
    return 1;
}

/* ---- small-block cache on the game thread during a mission setup ------------------------
 * Measured: the game thread makes 191k (field) to 413k (siege) allocator calls in a mission setup,
 * ~1.7 us each including the probe (~318 / 715 ms), and 69k / 156k frees (~120 / 278 ms). The port's
 * own part of a call is a few flag tests (PERF_BUILD: no site accounting; newlib mode: no estimate,
 * no mallinfo; one atomic nl_add); the rest is newlib's _malloc_r/_free_r with its LwMutex (two
 * sceKernelLock/UnlockLwMutex calls per call) on a heap of ~800k chunks.
 * Here, only while setup_battle_scene runs, only on the thread that runs it and only in newlib-first
 * mode, a freed newlib chunk of at most QC_CHUNK bytes is kept on a per-size list (its newlib chunk
 * size, 8 B steps) instead of going back to newlib, and a request whose newlib chunk size
 * (request2size, checked against libc.a: max(16, (n + 11) & ~7)) has a kept chunk gets it without
 * newlib. The engine sees the same thing as from newlib: a chunk of exactly the size newlib would
 * carve for the request, usable_size unchanged, freed later by free_warband like any newlib chunk.
 * Bounds: at most QC_CAP bytes kept; a failed newlib request on the game thread first gives every
 * kept chunk back and retries; spill-first mode (newlib full) neither keeps nor serves; everything
 * goes back to newlib at setup end (warband_qc_end). The newlib-free estimate (nl_add) counts kept
 * chunks as in use, as newlib does. Off: ux0:data/warband/noqcache. */
#define QC_CHUNK 512u
#define QC_NCLS (QC_CHUNK / 8 + 1)
#define QC_CAP (768u * 1024)
static int qc_on = -1;
static volatile int qc_active;
static SceUID qc_tid = -1;
static void *qc_head[QC_NCLS];
static uint32_t qc_bytes, qc_peak;
static uint32_t qc_hit, qc_miss, qc_put, qc_full, qc_back, qc_back_bytes, qc_oomflush;
static inline uint32_t qc_req2chunk(size_t n) {
    return n + 11 <= 22 ? 16u : (uint32_t)((n + 11) & ~(size_t)7);
}
static inline int qc_owner(void) {
    return qc_active && sceKernelGetThreadId() == qc_tid;
}
static inline int qc_mine(void) {
    return !spill_first && qc_owner();
}
static void *qc_pop(size_t size) {
    if (size > QC_CHUNK - 4 || !qc_mine())
        return NULL;
    uint32_t c = qc_req2chunk(size);
    void *p = qc_head[c >> 3];
    if (!p) {
        qc_miss++;
        return NULL;
    }
    qc_head[c >> 3] = *(void **)p;
    qc_bytes -= c;
    qc_hit++;
    return p;
}
/* p: a newlib chunk (not spill, not emergency, not scratch). 1: kept. */
static int qc_push(void *p) {
    if (!qc_mine())
        return 0;
    uint32_t hdr = ((const uint32_t *)p)[-1];
    uint32_t c = hdr & ~3u;
    if ((hdr & 2) || c < 16 || c > QC_CHUNK || (c & 7))
        return 0;
    if (qc_bytes + c > QC_CAP) {
        qc_full++;
        return 0;
    }
    *(void **)p = qc_head[c >> 3];
    qc_head[c >> 3] = p;
    qc_bytes += c;
    if (qc_bytes > qc_peak)
        qc_peak = qc_bytes;
    qc_put++;
    return 1;
}
/* game thread (qc_tid) only */
static void qc_flush(void) {
    for (unsigned k = 0; k < QC_NCLS; k++) {
        void *p = qc_head[k];
        qc_head[k] = NULL;
        while (p) {
            void *nx = *(void **)p;
            size_t sz = malloc_usable_size(p);
            free(p);
            nl_add(-(int)sz);
            qc_back++;
            qc_back_bytes += (uint32_t)(sz + 4);
            p = nx;
        }
    }
    qc_bytes = 0;
}
/* warband.c setup_scene_hook (game thread) */
static void warband_qc_begin(void) {
    if (qc_on < 0)
        qc_on = !port_flag("noqcache");
    qc_hit = qc_miss = qc_put = qc_full = qc_back = qc_back_bytes = qc_oomflush = qc_peak = 0;
    if (!qc_on)
        return;
    qc_tid = sceKernelGetThreadId();
    __sync_synchronize();
    qc_active = 1;
}
static void warband_qc_end(void) {
    if (!qc_active)
        return;
    qc_active = 0;
    __sync_synchronize();
    qc_flush();
}
/* [loadprof] c48 line */
void warband_qc_stats(int *on, uint32_t *hit, uint32_t *miss, uint32_t *put, uint32_t *full, uint32_t *peak_kb,
                      uint32_t *oomflush) {
    *on = qc_on > 0;
    *hit = qc_hit;
    *miss = qc_miss;
    *put = qc_put;
    *full = qc_full;
    *peak_kb = qc_peak >> 10;
    *oomflush = qc_oomflush;
}

/* lazymesh prefetch worker buffers (any thread). newlib only, never the spill, the reserve,
 * the rescue path or the emergency tier: NULL in spill-first mode or when newlib has no room. The
 * caller (lazymesh.c) bounds the total by a budget memgov sets from mallinfo and the terrain
 * prediction. Freed by free_warband like any newlib block. */
void *warband_alloc_soft(size_t size) {
    if (spill_first || !size)
        return NULL;
    void *p = malloc(size);
    if (p)
        nl_add((int)malloc_usable_size(p));
    return p;
}
/* shrinks a block from warband_alloc_soft (newlib's realloc splits a shrink in place); returns the
 * block to use */
void *warband_shrink_soft(void *p, size_t size) {
    size_t old = malloc_usable_size(p);
    if (!size || size >= old)
        return p;
    void *q = realloc(p, size);
    if (!q)
        return p; /* cannot happen for a shrink; p is untouched then */
    nl_add((int)malloc_usable_size(q) - (int)old);
    return q;
}

/* newlib first, CDRAM spill only when newlib is full: since lazy meshes the heap
 * has room, and the CPU reads CDRAM slowly (the 16 MB render staging buffer and
 * per-frame data should stay in main RAM). */
static void *alloc_impl0(size_t size, uintptr_t lr);
static void *rescue_alloc(size_t size, uintptr_t lr);
static void *alloc_impl(size_t size, uintptr_t lr) {
    void *p = alloc_impl0(size, lr);
    if (!p && size)
        p = rescue_alloc(size, lr); /* rescue reserve chunk, the game thread's relief */
    if (!p && size)
        p = emerg_alloc(size, lr, EMERG_KEEP, 0);
    if (!p && size && rescue_on) {
        /* last pass: vitaGL PHYCONT/RAM down to 1 MB (a vitaGL allocation that fails later is
         * handled by vitaGL; a NULL here is a data abort in the engine) */
        p = emerg_alloc(size, lr, EMERG_KEEP_LAST, 1);
        if (p) {
            unsigned n = ++rescue_last_n;
            if (n <= 4 || (n & 63) == 0)
                sceClibPrintf("[gov] critical: %u KB request (lr %x) served by the emergency tier with a 1 MB keep, "
                              "%u times\n", (unsigned)(size >> 10), (unsigned)(lr - so_mod.text_base), n);
        }
    }
    return p;
}

/* ---- rescue -----------------------------------------------------------------------------------
 * Before an engine request falls through to the emergency tier (and NULL), in this order:
 *  1. any newlib reserve chunk still held is given back, the last one too and in spill mode as well
 *     (in spill mode the reserve was gone for good; memgov_frame now re-arms one chunk in spill
 *     mode when newlib has room again, warband_rescue_rearm), and the request is retried;
 *  2. the game thread is asked for relief (gov_oom_flag: memgov_frame frees caches at the end of the
 *     frame); a thread other than the game thread waits for it up to 300 ms and retries.
 * Off: nogov_rescue (then the older path: emergency tier, NULL). */
volatile int gov_oom_flag;            /* set here, cleared by memgov_frame after its relief */
volatile unsigned gov_relief_seq;     /* memgov_frame: +1 after every relief */
volatile int gov_game_tid;            /* memgov_frame: the game thread */
static unsigned rescue_n, rescue_chunk_ok, rescue_wait_ok, rescue_wait_fail;
static void *reserve_take_any(void) {
    void *c = NULL;
    plk_lock(&spill_mutex, PLK_SPILL);
    for (unsigned i = RESERVE_CHUNKS; i-- > 0;)
        if (newlib_reserve[i]) {
            c = newlib_reserve[i];
            newlib_reserve[i] = NULL;
            break;
        }
    plk_unlock(&spill_mutex, PLK_SPILL);
    return c;
}
static void *rescue_alloc(size_t size, uintptr_t lr) {
    if (!rescue_on)
        return NULL;
    gov_oom_flag = 1;
    unsigned n = ++rescue_n;
    void *c = reserve_take_any();
    if (c) {
        free(c);
        nl_add(-(int)RESERVE_CHUNK);
        void *p = malloc(size);
        if (p) {
            nl_add((int)size);
            rescue_chunk_ok++;
            sceClibPrintf("[gov] rescue: %u KB request (lr %x) failed everywhere; reserve chunk given back, served "
                          "from newlib (%u rescues)\n", (unsigned)(size >> 10), (unsigned)(lr - so_mod.text_base), n);
            return p;
        }
    }
    int me = sceKernelGetThreadId();
    if (gov_game_tid && me != gov_game_tid) {
        unsigned seq = gov_relief_seq;
        for (int i = 0; i < 15 && gov_relief_seq == seq; i++)
            sceKernelDelayThread(20000);
        if (gov_relief_seq != seq) {
            void *p = alloc_impl0(size, lr);
            if (p) {
                rescue_wait_ok++;
                if (rescue_wait_ok <= 4 || (rescue_wait_ok & 63) == 0)
                    sceClibPrintf("[gov] rescue: %u KB request (lr %x) served after the game thread's relief "
                                  "(%u times)\n", (unsigned)(size >> 10), (unsigned)(lr - so_mod.text_base),
                                  rescue_wait_ok);
                return p;
            }
        }
        rescue_wait_fail++;
    }
    if (n <= 8 || (n & 63) == 0)
        sceClibPrintf("[gov] rescue: %u KB request (lr %x) still failing (reserve %s, %s); %u rescues\n",
                      (unsigned)(size >> 10), (unsigned)(lr - so_mod.text_base), c ? "chunk did not help" : "empty",
                      gov_game_tid && me != gov_game_tid ? "no relief in 300 ms" : "game thread: relief at frame end", n);
    return NULL;
}

/* memgov_frame (game thread), memory back: keep one 4 MB chunk as the rescue reserve in spill mode
 * when newlib has 14 MB free (newlib-first mode has its own re-arm, reserve_check). Returns 1 if armed. */
int warband_rescue_rearm(void) {
    if (!rescue_on || !spill_first || reserve_held() || __sync_lock_test_and_set(&mode_busy, 1))
        return 0;
    struct mallinfo mi = mallinfo();
    size_t nfree = newlib_free_bytes(&mi);
    int armed = 0;
    if (nfree > RESERVE_CHUNK + 10u * 1024 * 1024) {
        void *c = malloc(RESERVE_CHUNK);
        if (c) {
            plk_lock(&spill_mutex, PLK_SPILL);
            if (spill_first && !reserve_held()) {
                newlib_reserve[0] = c;
                c = NULL;
                armed = 1;
            }
            plk_unlock(&spill_mutex, PLK_SPILL);
            if (c)
                free(c);
            else
                nl_add((int)RESERVE_CHUNK);
        }
    }
    __sync_lock_release(&mode_busy);
    if (armed)
        sceClibPrintf("[gov] rescue reserve re-armed in spill mode: 4 MB held, newlib free %u -> %u KB\n",
                      (unsigned)(nfree >> 10), (unsigned)((nfree - RESERVE_CHUNK) >> 10));
    return armed;
}

void warband_rescue_stats(unsigned *n, unsigned *chunk_ok, unsigned *wait_ok, unsigned *last) {
    *n = rescue_n;
    *chunk_ok = rescue_chunk_ok;
    *wait_ok = rescue_wait_ok;
    *last = rescue_last_n;
}
static void *alloc_impl0(size_t size, uintptr_t lr) {
    void *p;
    if (spill_first) {
        if (qc_bytes && qc_owner()) { /* spill mode now: kept chunks go back to newlib */
            qc_oomflush++;
            qc_flush();
        }
        /* newlib first while it has size + nl_floor free (vitaGL's last resort, after its own
         * pools and PHYCONT, is newlib too; the floor keeps that room). */
        if (!pol_c19 && nl_ok(size)) {
            p = malloc(size);
            if (p) {
                nl_add((int)size);
                pol_nl_n++;
                pol_nl_bytes += size;
                return p;
            }
            /* the estimate was wrong (or the heap is fragmented): re-read it, at most every 64 decisions */
            static unsigned fail_tick;
            pol_nlfail_n++;
            if (nl_tick - fail_tick >= 64) {
                fail_tick = nl_tick;
                nl_refresh();
            }
        } else if (!pol_c19) {
            pol_floor_n++;
        }
        /* Spill-first (spillfirst): the spill first for everything; the reserve freed at the switch plus
         * anything the engine frees later stays for vitaGL. try_newlib_first() ends this mode once
         * newlib has room again (a mission's memory comes back only at the next setup_battle_scene). */
        p = spill_alloc_lr(size, 1, lr);
        if (p) {
            pol_spill_n++;
            pol_spill_bytes += size;
            return p;
        }
        p = malloc(size);
        /* The spill is full but newlib still had room: check now and then whether to switch back. */
        if (p) {
            nl_add((int)size);
            if ((fallback_bytes += size) >= 4u * 1024 * 1024)
                try_newlib_first("spill full, newlib has room");
        }
        return p;
    }
    if (qc_active && (p = qc_pop(size))) /* a kept chunk of the same newlib size */
        return p;
    p = malloc(size);
    if (!p && qc_bytes && qc_owner()) { /* newlib full: kept chunks go back first */
        qc_oomflush++;
        qc_flush();
        p = malloc(size);
    }
    if (p) {
        static unsigned big_n;
        nl_add((int)size);
        if (size >= 64 * 1024 && (++big_n & 63) == 0)
            reserve_check("alloc");
        return p;
    }
    struct mallinfo mi = mallinfo();
    size_t nfree = newlib_free_bytes(&mi);
    /* One reserve chunk at a time before the switch (the spill-first policy switched holding all 16 MB). A request
     * of 1 MB or more that only fragmentation refuses keeps the older path below. */
    if (!pol_c19 && (size < LARGE_REQ || nfree < size + LARGE_KEEP_FREE)) {
        int released = 0;
        while (reserve_release_one()) {
            released = 1;
            if ((p = malloc(size))) {
                nl_add((int)size);
                return p;
            }
        }
        if (released) {
            mi = mallinfo();
            nfree = newlib_free_bytes(&mi);
        }
    }
    char why[96];
    int large_tried = 0;
    if (size >= LARGE_REQ && nfree >= size + LARGE_KEEP_FREE && spill_ready) {
        large_tried = 1;
        /* Fragmentation, not a full heap: this one request goes to the spill, mode stays newlib-first.
         * No may_skip: spill_fail_min can be stale from an earlier spill-full episode (spill_calls
         * barely advance in newlib-first mode), and a skip here would flip the mode for nothing. */
        p = spill_alloc_lr(size, 0, lr);
        unsigned n;
        if (p) {
            n = ++large_fb_n;
            large_fb_bytes += size;
        } else {
            n = ++large_fb_fail_n;
        }
        if (n <= 4 || (n & 63) == 0)
            sceClibPrintf("[spill] large fallback %s: %u KB request, newlib free %u KB, spill %u KB, "
                          "%u to spill (%u KB), %u spill full\n", p ? "to spill" : "failed", (unsigned)(size >> 10),
                          (unsigned)(nfree >> 10), (unsigned)(spill_used >> 10), large_fb_n,
                          (unsigned)(large_fb_bytes >> 10), large_fb_fail_n);
        if (p)
            return p;
        sceClibSnprintf(why, sizeof(why), "newlib heap full: %u KB request failed, spill has no room either",
                        (unsigned)(size >> 10));
    } else {
        sceClibSnprintf(why, sizeof(why), "newlib heap full: %u byte request failed", (unsigned)size);
    }
    /* Really full (or the spill had no room for a large one): spill mode. */
    switch_to_spill(why);
    p = large_tried ? NULL : spill_alloc_lr(size, 0, lr); /* a large one was just searched for in the spill */
    if (!p && (p = malloc(size))) /* the reserve released by the switch */
        nl_add((int)size);
    if (!p && large_tried)
        p = spill_alloc_lr(size, 0, lr); /* another thread may have freed spill memory meanwhile */
    return p;
}

void *malloc_warband_impl(size_t size) {
    return alloc_impl(size, (uintptr_t)__builtin_return_address(0));
}

void *calloc_warband(size_t n, size_t size) {
    uintptr_t lr = (uintptr_t)__builtin_return_address(0);
    if (size && n > SIZE_MAX / size) /* n * size would wrap: calloc must fail, not return a small block */
        return NULL;
    size_t total = n * size;
    site_note(lr, total);
    void *p = alloc_impl(total, lr);
    if (p)
        sceClibMemset(p, 0, total);
    else if (total)
        oom_note(lr, total);
    return p;
}

/* [big] free: pairs the >= 2 MB allocations (lr = engine caller; operator delete is a tail call). */
static void big_free_note(uintptr_t lr, size_t size, const char *where) {
    struct mallinfo mi = mallinfo();
    sceClibPrintf("[big] free lr=%08X %u KB %s (heap used %u KB, spill %u KB)\n", (unsigned)lr,
                  (unsigned)(size >> 10), where, (unsigned)(mi.uordblks >> 10), (unsigned)(spill_used >> 10));
}

/* perfgame2.c's scratch buffers for get_entities_near_box (never in a heap). */
#define ES_N 4
#define ES_CAP 512
uint32_t ent_scratch[ES_N][ES_CAP] __attribute__((aligned(64)));
volatile int ent_scratch_busy[ES_N];

static void free_warband_lr(void *p, uintptr_t lr) {
    if (!p)
        return;
    if ((uintptr_t)p - (uintptr_t)ent_scratch < sizeof(ent_scratch)) {
        __sync_synchronize();
        ent_scratch_busy[((uintptr_t)p - (uintptr_t)ent_scratch) / sizeof(ent_scratch[0])] = 0;
        return;
    }
    if (in_spill(p)) {
        size_t sz = spill_size(p);
        if (cold_live && is_cold_site(((const uint32_t *)p)[-3], sz))
            __sync_fetch_and_sub(&cold_live, (int)sz);
        spill_free(p);
        if (sz >= BIG_BLOCK)
            big_free_note(lr, sz, "spill");
        return;
    }
    if (is_emerg(p)) {
        emerg_free(p);
        return;
    }
    if (qc_active && qc_push(p)) /* kept for the next request of this newlib size */
        return;
    size_t sz = malloc_usable_size(p);
    free(p);
    nl_add(-(int)sz);
    if (sz >= BIG_BLOCK)
        big_free_note(lr, sz, "newlib");
    if (spill_first && (newlib_freed += sz) >= REARM_FREED)
        try_newlib_first("newlib memory freed");
}

void free_warband(void *p) {
    if (__builtin_expect(lp_win, 0) && p) {
        uint32_t t0 = 0;
        int s = lp_heap_begin(&t0);
        int sp = s && in_spill(p);
        free_warband_lr(p, (uintptr_t)__builtin_return_address(0));
        lp_heap_end(s, t0, LPH_FREE, 0, sp);
        return;
    }
    free_warband_lr(p, (uintptr_t)__builtin_return_address(0));
}

static void *realloc_lr(void *p, size_t size, uintptr_t lr) {
    if (!p) {
        void *q = alloc_impl(size, lr);
        if (!q && size)
            oom_note(lr, size);
        return q;
    }
    if (!size) {
        free_warband_lr(p, lr);
        return NULL;
    }
    size_t old;
    if ((uintptr_t)p - (uintptr_t)ent_scratch < sizeof(ent_scratch)) {
        old = sizeof(ent_scratch[0]) - ((uintptr_t)p - (uintptr_t)ent_scratch) % sizeof(ent_scratch[0]);
    } else if (in_spill(p)) {
        old = spill_size(p);
    } else if (is_emerg(p)) {
        old = emerg_size(p);
    } else {
        old = malloc_usable_size(p);
        /* Spill mode: spill-first kept only shrink/in-place reallocs in newlib; this policy also grows there while
         * newlib has the room (same rule as alloc_impl). */
        if (!spill_first || size <= old || (!pol_c19 && nl_ok(size - old))) {
            void *q = realloc(p, size);
            if (q) {
                nl_add((int)malloc_usable_size(q) - (int)old);
                return q;
            }
        }
    }
    void *q = alloc_impl(size, lr);
    if (!q) {
        oom_note(lr, size);
        return NULL;
    }
    sceClibMemcpy(q, p, old < size ? old : size);
    free_warband_lr(p, lr);
    return q;
}

void *realloc_warband(void *p, size_t size) {
    uintptr_t lr = (uintptr_t)__builtin_return_address(0);
    site_note(lr, size);
    return realloc_lr(p, size, lr);
}

/* ---- FMOD memory callbacks (FMOD_Memory_Initialize, FMOD Ex 4.x) ----
 * FMOD calls its alloc callback as (size, type & memtypeflags, sourcestr); by default the callback
 * is libc malloc (GOT import, FMOD_Memory_Initialize 0x172c4..0x172f4), i.e. malloc_warband without
 * the type. With these callbacks sample data and stream file buffers (FMOD_MEMORY_STREAM_FILE 1,
 * SAMPLEDATA 4; 0x400000 SECONDARY is tested at 0xa8b9c, same header) go to the
 * spill: cold data read by the mixer at audio rate, ~10 MB of newlib freed for the battle. Music
 * already lived in the CDRAM spill in earlier builds without audio problems. Off: nofmodspill. */
/* Review fix: STREAM_DECODE (2) left out. Those buffers are written by the decoder and read by the
 * mixer for every output sample (hot, a few tens of KB); only file buffers (1) and sample data (4,
 * the engine's IMA ADPCM kept compressed via FMOD_CREATECOMPRESSEDSAMPLE) are cold. */
#define FMOD_SPILL_TYPES 0x5u
static int fmod_to_spill(size_t size, unsigned type) {
    return fmod_spill_on && (type & FMOD_SPILL_TYPES) && size >= 1024;
}
static void *fmod_alloc_cb(unsigned size, unsigned type, const char *src) {
    (void)src;
    void *p = NULL;
    if (fmod_to_spill(size, type) && (p = spill_alloc_lr(size, 1, 0xF0000000u | (type & 0xff)))) {
        fmod_spill_n++;
        __sync_fetch_and_add(&fmod_spill_live, (int)size);
        return p;
    }
    p = alloc_impl(size, 0xF1000000u | (type & 0xff));
    if (p && !in_spill(p) && !is_emerg(p)) {
        fmod_nl_n++;
        __sync_fetch_and_add(&fmod_nl_live, (int)malloc_usable_size(p));
    }
    if (!p)
        oom_note(0xF1000000u, size);
    return p;
}
static void fmod_free_cb(void *p, unsigned type, const char *src) {
    (void)type;
    (void)src;
    if (!p)
        return;
    if (in_spill(p)) {
        if (((const uint32_t *)p)[-3] >> 24 == 0xF0)
            __sync_fetch_and_sub(&fmod_spill_live, (int)spill_size(p));
    } else if (!is_emerg(p)) {
        __sync_fetch_and_sub(&fmod_nl_live, (int)malloc_usable_size(p));
    }
    free_warband_lr(p, 0xF2000000u);
}
static void *fmod_realloc_cb(void *p, unsigned size, unsigned type, const char *src) {
    if (!p)
        return fmod_alloc_cb(size, type, src);
    if (!size) {
        fmod_free_cb(p, type, src);
        return NULL;
    }
    int sp = in_spill(p), em = !sp && is_emerg(p);
    size_t old = sp ? spill_size(p) : em ? emerg_size(p) : malloc_usable_size(p);
    if (!sp && !em && !fmod_to_spill(size, type) && size <= old)
        return p; /* shrink in place */
    void *q = fmod_alloc_cb(size, type, src);
    if (!q)
        return NULL;
    sceClibMemcpy(q, p, old < size ? old : size);
    fmod_free_cb(p, type, src);
    return q;
}

/* Fallback when FMOD_Memory_Initialize was refused: FMOD's default callback is malloc itself
 * (malloc_warband, lr in FMOD's text); requests of 16 KB and more from there go to the spill. */
static int fmod_lr_route(uintptr_t lr, size_t size) {
    return !fmod_cb_on && fmod_spill_on && size >= 16 * 1024 && fmod_mod.text_base && lr >= fmod_mod.text_base &&
           lr < fmod_mod.text_base + fmod_mod.text_size;
}

static int (*fmod_get_stats)(int *cur, int *max, int blocking);
static void fmod_mem_init(void) {
    int (*init)(void *, int, void *, void *, void *, unsigned) =
        (void *)so_symbol(&fmod_mod, "FMOD_Memory_Initialize");
    fmod_get_stats = (void *)so_symbol(&fmod_mod, "FMOD_Memory_GetStats");
    if (!init || !spill_ready) {
        sceClibPrintf("[fmodmem] FMOD_Memory_Initialize not used (%s)\n", init ? "no spill" : "symbol missing");
        return;
    }
    /* checked against libfmodex.so 0x171fc: poolmem NULL + poollen 0 + all three callbacks -> 0x172fc
     * stores alloc/realloc/free at +0x28/+0x2c/+0x30 and memtypeflags at +0x14; 32 = something
     * was already allocated through the old callbacks (then FMOD keeps malloc). */
    int r = init(NULL, 0, (void *)fmod_alloc_cb, (void *)fmod_realloc_cb, (void *)fmod_free_cb, 0xFFFFFFFFu);
    fmod_cb_on = r == 0;
    sceClibPrintf("[fmodmem] FMOD_Memory_Initialize -> %d, sample/stream data to spill %s\n", r,
                  !fmod_cb_on ? "no (callbacks not set)" : fmod_spill_on ? "on" : "off (nofmodspill)");
}

/* ---- boot microbenchmark: CPU cost of each memory the engine can land in ----
 * 4 MB region (beyond the L2): dependent loads over a full-period LCG permutation of 64-byte slots
 * (ns per load), then a 1 MB streaming read (MB/s). Printed once; ~50-150 ms in all. */
static void bench_one(const char *name, uint8_t *buf, size_t bytes) {
    if (!buf)
        return;
    const unsigned n = (unsigned)(bytes / 64);
    for (unsigned i = 0; i < n; i++) {
        unsigned nx = (i * 1664525u + 1013904223u) & (n - 1); /* full period: c odd, a = 1 mod 4 */
        *(uint8_t **)(buf + (size_t)i * 64) = buf + (size_t)nx * 64;
    }
    uint8_t *q = buf;
    const unsigned steps = 32768;
    uint32_t t0 = sceKernelGetProcessTimeLow();
    for (unsigned i = 0; i < steps; i++)
        q = *(uint8_t **)q;
    uint32_t t1 = sceKernelGetProcessTimeLow();
    volatile uint32_t sum = 0;
    const uint32_t *w = (const uint32_t *)buf;
    uint32_t acc = (uint32_t)(uintptr_t)q;
    for (unsigned i = 0; i < (1u << 20) / 4; i += 4)
        acc += w[i] + w[i + 1] + w[i + 2] + w[i + 3];
    sum = acc;
    (void)sum;
    uint32_t t2 = sceKernelGetProcessTimeLow();
    sceClibPrintf("[membench] %-8s chase %u ns/load, stream read %u MB/s\n", name,
                  (unsigned)((uint64_t)(t1 - t0) * 1000 / steps), t2 > t1 ? (unsigned)((1u << 20) / (t2 - t1)) : 0);
}
static void mem_bench(void) {
    const size_t sz = 4u << 20;
    uint8_t *nl = malloc(sz);
    bench_one("newlib", nl, sz);
    free(nl);
    for (unsigned i = 0; i < SPILL_POOLS; i++) {
        if (!spill_pools[i].ms)
            continue;
        uint8_t *b = sceClibMspaceMalloc(spill_pools[i].ms, sz);
        bench_one(spill_pools[i].name, b, sz);
        if (b)
            sceClibMspaceFree(spill_pools[i].ms, b);
    }
}

/* [spill] probe line (perf_tick, every 10 s). */
static void spill_perf_line(unsigned frames, size_t nfree_real) {
#ifdef WARBAND_RELEASE
    /* release: no 10 s probe line ("newlib fails" in it passed the log.txt filter: ~300 bytes every 10 s,
     * written in battles too) and no spill_mutex walk for the live-site list */
    (void)frames; (void)nfree_real;
    return;
#endif
    static unsigned l_nl, l_sp, l_fl, l_nf, l_calls;
    static uint64_t l_nlb, l_spb;
    unsigned f = frames ? frames : 1;
    unsigned nl = pol_nl_n - l_nl, sp = pol_spill_n - l_sp, fl = pol_floor_n - l_fl, nf = pol_nlfail_n - l_nf;
    unsigned calls = spill_calls - l_calls;
    unsigned nlkb = (unsigned)((pol_nl_bytes - l_nlb) >> 10), spkb = (unsigned)((pol_spill_bytes - l_spb) >> 10);
    l_nl = pol_nl_n, l_sp = pol_spill_n, l_fl = pol_floor_n, l_nf = pol_nlfail_n, l_calls = spill_calls;
    l_nlb = pol_nl_bytes, l_spb = pol_spill_bytes;
    int fcur = 0, fmax = 0;
    if (fmod_get_stats)
        fmod_get_stats(&fcur, &fmax, 0);
    sceClibPrintf("[spill] %s: spill calls %u.%u/fr, spill-mode allocs to newlib %u.%u/fr (%u KB) to spill %u.%u/fr "
                  "(%u KB), floor refusals %u, newlib fails %u, step releases %u | newlib free est %u KB real %u KB "
                  "(%u refreshes, avg %u max %u us) | fmod spill %u KB (%u) newlib %u KB (%u), FMOD cur %u max %u KB\n",
                  pol_c19 ? "C19" : "floor", calls / f, (calls * 10 / f) % 10, nl / f, (nl * 10 / f) % 10, nlkb,
                  sp / f, (sp * 10 / f) % 10, spkb, fl, nf, pol_step_n, (unsigned)(nl_est() >> 10),
                  (unsigned)(nfree_real >> 10), nl_refresh_n, nl_refresh_n ? nl_refresh_us / nl_refresh_n : 0,
                  nl_refresh_max_us, (unsigned)(fmod_spill_live >> 10), fmod_spill_n, (unsigned)(fmod_nl_live >> 10),
                  fmod_nl_n, (unsigned)(fcur >> 10), (unsigned)(fmax >> 10));
    nl_refresh_max_us = 0;
    if (spill_used < (1u << 20) || !spill_ready)
        return;
    /* top live spill sites */
    int idx[SS_MAX], k = 0;
    plk_lock(&spill_mutex, PLK_SPILL);
    for (int i = 0; i < SS_MAX; i++)
        if (ss_tab[i].lr && ss_tab[i].live > 0)
            idx[k++] = i;
    for (int a = 0; a < k && a < 12; a++)
        for (int c = a + 1; c < k; c++)
            if (ss_tab[idx[c]].live > ss_tab[idx[a]].live) {
                int t = idx[a];
                idx[a] = idx[c];
                idx[c] = t;
            }
    char b[512];
    int len = sceClibSnprintf(b, sizeof(b), "[spill] live by site:");
    for (int j = 0; j < k && j < 12 && len < (int)sizeof(b) - 48; j++) {
        uintptr_t lr = ss_tab[idx[j]].lr;
        char nm[16];
        if (lr >= so_mod.text_base && lr < so_mod.text_base + so_mod.text_size)
            sceClibSnprintf(nm, sizeof(nm), "%x", (unsigned)(lr - so_mod.text_base));
        else if (fmod_mod.text_base && lr >= fmod_mod.text_base && lr < fmod_mod.text_base + fmod_mod.text_size)
            sceClibSnprintf(nm, sizeof(nm), "f%x", (unsigned)(lr - fmod_mod.text_base));
        else
            sceClibSnprintf(nm, sizeof(nm), "x%x", (unsigned)lr);
        len += sceClibSnprintf(b + len, sizeof(b) - len, " %s=%uKB/%u", nm, (unsigned)(ss_tab[idx[j]].live >> 10),
                               ss_tab[idx[j]].live_n);
    }
    plk_unlock(&spill_mutex, PLK_SPILL);
    sceClibPrintf("%s\n", b);
}

volatile uint32_t log_wr_busy_since;         /* wd_tick + 1 when the log writer entered sceIoWrite, 0 outside */
volatile uint32_t log_wr_bytes, log_wr_max_ms;

/* ------------------------------------------------------------------------ */
/* Device builds: mirror every sceClibPrintf line to ux0:data/warband/log.txt */
/* (linked with -Wl,--wrap=sceClibPrintf).                                   */
/*                                                                          */
/* No thread waits for the card any more. A line is copied into a      */
/* lock-free RAM ring (multi-producer: CAS on the head; each record has a   */
/* 4-byte header written last, tagged with the ring lap so a stale header   */
/* from an older lap never looks committed). The low-priority log_writer    */
/* thread empties the ring to log.txt in blocks. A full ring drops lines    */
/* (counted, reported later). Before, a GL-thread line took 1.6-1.9 s */
/* in lock + 2 sceIoWrite just before the freezes.                          */
/* ------------------------------------------------------------------------ */

#ifdef WARBAND_FILE_LOG
#include <stdarg.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>

int __real_sceClibPrintf(const char *fmt, ...);

#define LR_SIZE (256 * 1024)      /* power of two */
#define LR_MASK (LR_SIZE - 1)
#define LR_OUT  (32 * 1024)       /* writer block */
#define LR_HIST 8192              /* text already written, for the stall report */
static uint8_t lr_buf[LR_SIZE] __attribute__((aligned(4)));
static volatile uint32_t lr_head, lr_tail;   /* byte positions, only grow */
static volatile uint32_t lr_dropped, lr_dropped_bytes;
static volatile int lr_state;                /* 0 none, 1 starting, 2 writer started */
static char lr_out[LR_OUT];
static char lr_hist[LR_HIST];
static volatile uint32_t lr_hist_pos;        /* bytes ever put in lr_hist */

static inline uint32_t lr_tag(uint32_t pos) {
    return 0x80000000u | (((pos / LR_SIZE) & 0x7FFFu) << 16);
}

static void lr_copy_in(uint32_t pos, const char *p, uint32_t n) {
    uint32_t o = pos & LR_MASK, first = LR_SIZE - o;
    if (first >= n) {
        sceClibMemcpy(lr_buf + o, p, n);
    } else {
        sceClibMemcpy(lr_buf + o, p, first);
        sceClibMemcpy(lr_buf, p + first, n - first);
    }
}

static void lr_copy_out(char *dst, uint32_t pos, uint32_t n) {
    uint32_t o = pos & LR_MASK, first = LR_SIZE - o;
    if (first >= n) {
        sceClibMemcpy(dst, lr_buf + o, n);
    } else {
        sceClibMemcpy(dst, lr_buf + o, first);
        sceClibMemcpy(dst + first, lr_buf, n - first);
    }
}

/* Any thread, any lock held: never blocks. */
static void lr_put(const char *a, uint32_t na, const char *b, uint32_t nb) {
    uint32_t n = na + nb, total = (4 + n + 3) & ~3u, pos;
    do {
        pos = lr_head;
        if (pos + total - lr_tail > LR_SIZE) {
            __sync_fetch_and_add(&lr_dropped, 1);
            __sync_fetch_and_add(&lr_dropped_bytes, n);
            return;
        }
    } while (!__sync_bool_compare_and_swap(&lr_head, pos, pos + total));
    lr_copy_in(pos + 4, a, na);
    lr_copy_in(pos + 4 + na, b, nb);
    __sync_synchronize();
    *(volatile uint32_t *)(lr_buf + (pos & LR_MASK)) = lr_tag(pos) | n;
}

/* One committed record at *pos: its payload length, or -1. */
static int lr_peek(uint32_t pos) {
    uint32_t h = *(volatile uint32_t *)(lr_buf + (pos & LR_MASK));
    if ((h & 0xFFFF0000u) != lr_tag(pos))
        return -1;
    __sync_synchronize();
    return (int)(h & 0xFFFF);
}

static void hist_add(const char *p, uint32_t n) {
    if (n > LR_HIST) {
        p += n - LR_HIST;
        n = LR_HIST;
    }
    uint32_t o = lr_hist_pos % LR_HIST, first = LR_HIST - o;
    if (first >= n) {
        sceClibMemcpy(lr_hist + o, p, n);
    } else {
        sceClibMemcpy(lr_hist + o, p, first);
        sceClibMemcpy(lr_hist, p + first, n - first);
    }
    lr_hist_pos += n;
}

static volatile int lr_draining; /* one consumer at a time (writer, or log_flush on exit) */
/* log_flush_ex callers waiting; the writer's setup hold is off meanwhile, so the
 * stall watchdog's flush (self_drain 0, 300/500 ms) is not outwaited by the 500 ms hold */
static volatile int lr_flush_wait;
static SceUID log_fd = -1;

/* Moves committed records to lr_out (writer side). Returns the byte count. */
static uint32_t lr_take(void) {
    uint32_t tail = lr_tail, len = 0;
    while (tail != lr_head) {
        int n = lr_peek(tail);
        if (n < 0 || len + (uint32_t)n > LR_OUT)
            break;
        lr_copy_out(lr_out + len, tail + 4, (uint32_t)n);
        len += (uint32_t)n;
        tail += (4 + (uint32_t)n + 3) & ~3u;
    }
    __sync_synchronize();
    lr_tail = tail;
    return len;
}

static void lr_write(uint32_t len) {
    hist_add(lr_out, len);
    if (log_fd < 0)
        return;
    log_wr_busy_since = wd_tick + 1;
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    sceIoWrite(log_fd, lr_out, len);
    unsigned ms = (unsigned)((sceKernelGetProcessTimeWide() - t0) / 1000);
    log_wr_busy_since = 0;
    log_wr_bytes += len;
    if (ms > log_wr_max_ms)
        log_wr_max_ms = ms;
    if (ms >= 500)
        sceClibPrintf("[log] card write of %u bytes took %u ms\n", (unsigned)len, ms);
}

static int log_writer_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    wd_register("log_writer");
    void ra_fg_exempt_self(void); /* readahead.c: log writes do not hold back the BRF read-ahead */
    ra_fg_exempt_self();
    /* the previous run's log.txt stays as log_prev.txt, so a crash log survives a relaunch
     * (once per run, before the first write; on failure log.txt is truncated as before) */
    sceIoRemove(DATA_PATH "log_prev.txt");
    sceIoRename(DATA_PATH "log.txt", DATA_PATH "log_prev.txt");
    log_fd = sceIoOpen(DATA_PATH "log.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    uint32_t drops_seen = 0;
    /* while a mission setup runs (port_in_setup) the lines are written at most every
     * LOGHOLD_US (or once a quarter of the ring is pending) instead of every 20 ms: a probe counted
     * 234 ms of card writes for 6 KB of log in a 4.7 s field load, each one holding the card the
     * lazy mesh reads wait for. A crash in a setup loses at most the last LOGHOLD_US of lines (the
     * stall watchdog's flush still drains everything). Off: ux0:data/warband/nologhold. */
    extern volatile int port_in_setup;
    int loghold = !port_flag("nologhold");
    SceInt64 last_wr = 0;
#define LOGHOLD_US 500000
    for (;;) {
        uint32_t len = 0;
        if (loghold && port_in_setup && !lr_flush_wait && lr_head - lr_tail < LR_SIZE / 4 &&
            sceKernelGetProcessTimeWide() - last_wr < LOGHOLD_US) {
            sceKernelDelayThread(20 * 1000);
            continue;
        }
        if (!__sync_lock_test_and_set(&lr_draining, 1)) {
            len = lr_take();
            if (len) {
                lr_write(len);
                last_wr = sceKernelGetProcessTimeWide();
            }
            __sync_lock_release(&lr_draining);
        }
        uint32_t d = lr_dropped;
        if (d != drops_seen) {
            sceClibPrintf("[log] ring full: %u lines (%u KB) dropped so far\n", (unsigned)d,
                          (unsigned)(lr_dropped_bytes >> 10));
            drops_seen = d;
        }
        if (len < LR_OUT / 2)
            sceKernelDelayThread(20 * 1000);
    }
    return 0;
}

/* Exit path: get the ring to log.txt, for at most about max_ms. self_drain 0: only wait for the
 * writer thread (the caller must not block in card I/O itself, e.g. the stall watchdog). */
void log_flush_ex(unsigned max_ms, int self_drain) {
    __sync_fetch_and_add(&lr_flush_wait, 1); /* no setup hold while someone waits */
    for (unsigned waited = 0; lr_tail != lr_head && waited < max_ms; waited += 2) {
        uint32_t len = 0;
        if (self_drain && !__sync_lock_test_and_set(&lr_draining, 1)) {
            len = lr_take();
            if (len)
                lr_write(len);
            __sync_lock_release(&lr_draining);
        }
        if (!len)
            sceKernelDelayThread(2000);
    }
    __sync_fetch_and_sub(&lr_flush_wait, 1);
}

void log_flush(unsigned max_ms) {
    log_flush_ex(max_ms, 1);
}

/* Stall report: the last written text, then the records not written yet. Racy reads, never blocks. */
uint32_t log_tail_snapshot(char *out, uint32_t cap) {
    uint32_t len = 0, hp = lr_hist_pos, hn = hp < LR_HIST ? hp : LR_HIST;
    if (hn > cap / 2)
        hn = cap / 2;
    for (uint32_t i = 0; i < hn; i++)
        out[len++] = lr_hist[(hp - hn + i) % LR_HIST];
    const char *mark = "\n----- not yet written to log.txt -----\n";
    for (const char *m = mark; *m && len < cap; m++)
        out[len++] = *m;
    uint32_t pos = lr_tail, head = lr_head, pend = 0;
    while (pos != head && (int32_t)(head - pos) > 0) {
        int n = lr_peek(pos);
        if (n < 0)
            break;
        pend += (uint32_t)n;
        pos += (4 + (uint32_t)n + 3) & ~3u;
    }
    /* only the last part that fits */
    uint32_t room = cap - len, skip = pend > room ? pend - room : 0;
    pos = lr_tail;
    while (pos != head && (int32_t)(head - pos) > 0) {
        int n = lr_peek(pos);
        if (n < 0)
            break;
        uint32_t un = (uint32_t)n, from = 0;
        if (skip >= un) {
            skip -= un;
            pos += (4 + un + 3) & ~3u;
            continue;
        }
        from = skip;
        skip = 0;
        if (len + un - from > cap)
            break;
        lr_copy_out(out + len, pos + 4 + from, un - from);
        len += un - from;
        pos += (4 + un + 3) & ~3u;
    }
    return len;
}

void log_ring_state(uint32_t *pending, uint32_t *dropped) {
    *pending = lr_head - lr_tail;
    *dropped = lr_dropped;
}

#ifdef WARBAND_RELEASE
/* Release: a small log.txt for bug reports, on by default. An empty ux0:data/warband/log_off turns
 * it off (one getstat in main, log_release_init; log_on still turns it on): then no log.txt, no
 * log_writer thread, and every sceClibPrintf returns at once (no formatting, no TTY call).
 * Kept lines: the build line, [boot] phases, [load] lines, the installer, [mem] scene lines and lines
 * that report an error or a failure; no per-frame or 10 s measurement lines. At most LR_REL_CAP
 * bytes per run; past it sceClibPrintf returns at once again. */
#define LR_REL_CAP (512 * 1024)
static int lr_rel_on;
static volatile uint32_t lr_rel_bytes;
void log_release_init(void) {
    SceIoStat st;
    lr_rel_on = sceIoGetstat(DATA_PATH "log_off", &st) < 0 || sceIoGetstat(DATA_PATH "log_on", &st) >= 0;
}
static int lr_rel_keep(const char *t) {
    static const char *const pre[] = { "[build]", "[boot]", "[load]", "[inst]", "[mem]", "[oom]", "[log]",
                                       "[reartouch]" };
    static const char *const kw[] = { "error", "Error", "ERROR", "fatal", "FATAL", "fail", "Fail", "FAIL",
                                      "mismatch", "MISMATCH", "not found", "missing", "warning", "out of memory" };
    for (unsigned i = 0; i < sizeof(pre) / sizeof(pre[0]); i++)
        if (!strncmp(t, pre[i], strlen(pre[i])))
            return 1;
    for (unsigned i = 0; i < sizeof(kw) / sizeof(kw[0]); i++)
        if (strstr(t, kw[i]))
            return 1;
    return 0;
}
#endif

/* vitaGL's own warnings ("source/<file>.c:<line> ...") can repeat hundreds of times (an exhausted
 * GPU pool on the world map: ~900 gpu_utils.c lines in three minutes, each one a card write). Per
 * source place: the first VLR_FIRST lines, then every VLR_EVERY-th with a count; the rest is dropped. */
#define VLR_SLOTS 32
#define VLR_FIRST 8
#define VLR_EVERY 256
static struct { volatile uint32_t key, n; } vlr[VLR_SLOTS];
static int vgl_log_limit(char *buf, int *n, int cap) {
    if (strncmp(buf, "source/", 7))
        return 1;
    uint32_t h = 2166136261u;
    for (const char *c = buf + 7; *c && *c != ' '; c++)
        h = (h ^ (uint8_t)*c) * 16777619u;
    if (!h)
        h = 1;
    unsigned i = h & (VLR_SLOTS - 1), k;
    for (k = 0; k < VLR_SLOTS; k++, i = (i + 1) & (VLR_SLOTS - 1))
        if (vlr[i].key == h || (!vlr[i].key && (__sync_bool_compare_and_swap(&vlr[i].key, 0, h) || vlr[i].key == h)))
            break;
    if (k == VLR_SLOTS)
        return 1; /* table full: keep the line */
    uint32_t cnt = __sync_add_and_fetch(&vlr[i].n, 1);
    if (cnt <= VLR_FIRST)
        return 1;
    if (cnt % VLR_EVERY)
        return 0;
    int m = *n;
    while (m > 0 && (buf[m - 1] == '\n' || buf[m - 1] == '\r'))
        m--;
    m += sceClibSnprintf(buf + m, (size_t)(cap - m), " [%u times from here, %u not shown since the last one]\n",
                         (unsigned)cnt, cnt == VLR_EVERY ? (unsigned)(VLR_EVERY - VLR_FIRST - 1) : (unsigned)(VLR_EVERY - 1));
    *n = m < cap ? m : cap - 1;
    return 1;
}

int __wrap_sceClibPrintf(const char *fmt, ...) {
#ifdef WARBAND_RELEASE
    if (!lr_rel_on || lr_rel_bytes > LR_REL_CAP)
        return 0;
#endif
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = sceClibVsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0)
        return n;
    if (n >= (int)sizeof(buf))
        n = sizeof(buf) - 1;
    buf[n] = 0;
    if (!vgl_log_limit(buf, &n, (int)sizeof(buf)))
        return n;
#ifdef WARBAND_RELEASE
    buf[n] = 0;
    if (!lr_rel_keep(buf))
        return n;
    uint32_t total = __sync_add_and_fetch(&lr_rel_bytes, (uint32_t)n);
    if (total > LR_REL_CAP) {
        if (total - (uint32_t)n <= LR_REL_CAP) { /* the line that crossed the cap: one note instead */
            static const char note[] = "[log] log.txt limit reached, no more lines this run\n";
            n = sceClibSnprintf(buf, sizeof(buf), "%s", note);
        } else
            return n;
    }
#endif

    if (lr_state != 2 && __sync_bool_compare_and_swap(&lr_state, 0, 1)) {
        /* below the engine threads (p159): the card write never takes their CPU */
        SceUID th = sceKernelCreateThread("log_writer", log_writer_thread, 170, 0x2000, 0, 0, NULL);
        if (th >= 0)
            sceKernelStartThread(th, 0, NULL);
        lr_state = 2;
    }
    /* milliseconds since the process started, to measure boot phases */
    char ts[16];
    int tn = sceClibSnprintf(ts, sizeof(ts), "%07u ", (unsigned)(sceKernelGetProcessTimeWide() / 1000));
    lr_put(ts, (uint32_t)tn, buf, (uint32_t)n);
#ifdef WARBAND_RELEASE
    return n; /* no TTY in release */
#else
    return __real_sceClibPrintf("%s", buf);
#endif
}
#else
void log_flush_ex(unsigned max_ms, int self_drain) { (void)max_ms; (void)self_drain; }
void log_flush(unsigned max_ms) { (void)max_ms; }
uint32_t log_tail_snapshot(char *out, uint32_t cap) { (void)out; (void)cap; return 0; }
void log_ring_state(uint32_t *pending, uint32_t *dropped) { *pending = *dropped = 0; }
#endif

/* ------------------------------------------------------------------------ */
/* Texture upload trace (debug): find the upload Vita3K's renderer dies on.  */
/* ------------------------------------------------------------------------ */

/* Textures above TEX_MAX are uploaded from a smaller mip: level L becomes L-skip.
 * Saves ~75% of GPU memory per halving; Vita's screen is 960x544.            */
#define TEX_MAX 256
static uint8_t tex_skip[16384];
extern char last_dds[64];

/* Font, loading background and core UI keep full resolution (story pictures,
 * multiplayer UI and banners do not: they filled GPU memory).               */
static int is_ui_texture(const char *n) {
    static const char *pre[] = { "font", "bg", "ui.", "ui_gadgets", "user_interface", "interface",
                                 "cursor", "button", "gamepad", "warrider_logo" };
    for (unsigned i = 0; i < sizeof(pre) / sizeof(pre[0]); i++)
        if (!strncasecmp(n, pre[i], strlen(pre[i])))
            return 1;
    return strstr(n, "_window") != NULL;
}

/* Files without mipmaps get a CPU downscale instead (dxtscale.c). Menu and
 * loading backgrounds go to 512, everything else to TEX_MAX.                */
int dxt_downscale(int fmt, const uint8_t *src, int w, int h, int s, uint8_t *dst, int dst_cap);
extern int last_dds_levels;
static uint8_t dxt_buf[256 * 1024];

static int is_backdrop(const char *n) {
    return !strncasecmp(n, "main_menu", 9) || !strncasecmp(n, "loadscreen", 10);
}

static void tex_upload(GLenum target, GLint level, GLenum fmt, GLsizei w, GLsizei h,
                       GLint border, GLsizei size, const void *data);
int hiresgear_cap(void);                                           /* hiresgear.c */
void hiresgear_note(unsigned fmt, int w, int h, int s, int flat);
void menutex_note_upload(GLuint id, const char *name, GLenum fmt, int w, int h); /* menutex.c */
/* Timed for the [boot] packs line (state 4: card read vs. engine copy vs. upload). */
void glCompressedTexImage2D_warband(GLenum target, GLint level, GLenum fmt, GLsizei w, GLsizei h,
                                    GLint border, GLsizei size, const void *data) {
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    tex_upload(target, level, fmt, w, h, border, size, data);
    __sync_fetch_and_add(&io_stats.n_up, 1);
    __sync_fetch_and_add(&io_stats.us_up, (uint32_t)(sceKernelGetProcessTimeWide() - t0));
}
static void tex_upload(GLenum target, GLint level, GLenum fmt, GLsizei w, GLsizei h,
                       GLint border, GLsizei size, const void *data) {
    if (target == GL_TEXTURE_2D) {
        GLint id = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &id);
        if (id > 0 && id < (GLint)sizeof(tex_skip)) {
            if (level == 0) /* escape_menu / main_menu_nord ids (full size while on screen) */
                menutex_note_upload((GLuint)id, last_dds, fmt, w, h);
            if (level == 0 && is_ui_texture(last_dds)) {
                tex_skip[id] = 0;
            } else if (level == 0 && last_dds_levels == 1) {
                tex_skip[id] = 0;
                /* a hiresgear cap applies here too (skybox_clearday has no mips). Only if the
                 * result fits dxt_buf (512x256 DXT3 = 128 KB): otherwise dxt_downscale would refuse
                 * and the full size would go up, so keep the old cap then. */
                int hc = hiresgear_cap(), old = is_backdrop(last_dds) ? 512 : TEX_MAX, max = hc ? hc : old, s = 0;
                while (((w >> s) > max || (h >> s) > max) && (w >> s) > 4 && (h >> s) > 4)
                    s++;
                if (hc && (((w >> s) + 3) / 4) * (((h >> s) + 3) / 4) * 16 > (int)sizeof(dxt_buf)) {
                    hc = 0;
                    max = old;
                    s = 0;
                    while (((w >> s) > max || (h >> s) > max) && (w >> s) > 4 && (h >> s) > 4)
                        s++;
                }
                int n = s ? dxt_downscale(fmt, data, w, h, s, dxt_buf, sizeof(dxt_buf)) : 0;
                if (hc && (n > 0 || !s))
                    hiresgear_note(fmt, w, h, s, 1);
                if (n > 0) {
                    glCompressedTexImage2D(target, 0, fmt, w >> s, h >> s, border, n, dxt_buf);
                    return;
                }
                if (s)
                    sceClibPrintf("[tex] no downscale for %s %dx%d fmt %x\n", last_dds, w, h, fmt);
            } else if (level == 0) {
                /* hiresgear: own cap for the chosen names (0 = not one of them / switch off) */
                int hc = hiresgear_cap(), max = hc ? hc : TEX_MAX, s = 0;
                while (((w >> s) > max || (h >> s) > max) && (w >> s) > 4 && (h >> s) > 4)
                    s++;
                tex_skip[id] = s;
                if (hc)
                    hiresgear_note(fmt, w, h, s, 0);
            }
            int s = tex_skip[id];
            if (level < s)
                return;
            level -= s;
        }
    }
    glCompressedTexImage2D(target, level, fmt, w, h, border, size, data);
}

void glTexImage2D_warband(GLenum target, GLint level, GLint ifmt, GLsizei w, GLsizei h, GLint border,
                          GLenum fmt, GLenum type, const void *data) {
    if (level == 0 || w <= 0 || h <= 0)
        sceClibPrintf("[tex] tex t=%x l=%d if=%x %dx%d f=%x ty=%x data=%p\n", target, level, ifmt, w, h, fmt, type, data);
    glTexImage2D(target, level, ifmt, w, h, border, fmt, type, data);
}

static void agent_mem_line(const char *what);
/* Frame timing for device tests: every 10 s one line with the average frame
 * rate, the slowest frame and memory. Called by the presenting thread.      */
#include <psp2/kernel/processmgr.h>
static unsigned swap_sum_us, swap_max_us;
void perf_swap(unsigned us) { /* time spent in eglSwapBuffers (GPU/display wait) */
    swap_sum_us += us;
    if (us > swap_max_us) swap_max_us = us;
}
static void load_swap(SceInt64 now);
static void oomskip_tick(void); /* below vgl_lend_alloc */
/* graphics memory (c87.c, and c87_acct_text below the lend) */
void c87_tex_census(void);
void c87_tick(void);
static void c87_acct_text(char *b, unsigned cap);
static volatile size_t lend_nfree_tick = 64u << 20; /* newlib free at the last perf_tick (mallinfo) */
void perf_tick(void) {
    static SceInt64 t_start, t_last;
    static unsigned frames, worst_us, slow;
    SceInt64 now = sceKernelGetProcessTimeWide();
    load_swap(now); /* [load] lines */
    if (!t_start) {
        t_start = t_last = now;
        return;
    }
    unsigned dt = (unsigned)(now - t_last);
    t_last = now;
    frames++;
    if (dt > worst_us) worst_us = dt;
    if (dt > 50000) slow++; /* under 20 fps */
    if (now - t_start < 10000000)
        return;
    struct mallinfo mi = mallinfo();
    lend_nfree_tick = newlib_free_bytes(&mi); /* the lend's newlib health input */
    c87_tex_census();                         /* texture bytes (GL owner thread, between frames) */
    unsigned span = (unsigned)(now - t_start);
    unsigned fps10 = (unsigned)((uint64_t)frames * 10000000u / span);
    /* heap includes the newlib reserve chunks still held (rsv): engine use = heap - rsv + spill */
    unsigned rsv_kb = reserve_held() * (RESERVE_CHUNK >> 10);
#ifdef WARBAND_RELEASE
    (void)fps10; (void)rsv_kb; /* release: no [perf] line; the rest of the 10 s work stays */
#else
    char c87t[320];
    c87_acct_text(c87t, sizeof(c87t));
    sceClibPrintf("[perf] fps=%u.%u worst=%u ms slow=%u/%u swap=%u/%u ms heap=%u KB nfree=%u KB rsv=%u KB spill=%u KB sfail=%u "
                  "mode=%s vgl ram=%u vram=%u phy=%u KB%s\n",
                  fps10 / 10, fps10 % 10, worst_us / 1000, slow, frames,
                  frames ? swap_sum_us / frames / 1000 : 0, swap_max_us / 1000,
                  (unsigned)(mi.uordblks >> 10), (unsigned)(newlib_free_bytes(&mi) >> 10), rsv_kb,
                  (unsigned)(spill_used >> 10), spill_fail_n, spill_first ? "spill" : "newlib",
                  (unsigned)(vglMemFree(VGL_MEM_RAM) >> 10), (unsigned)(vglMemFree(VGL_MEM_VRAM) >> 10),
                  (unsigned)(vglMemFree(VGL_MEM_PHYCONT) >> 10), c87t);
    c87_tick(); /* [c87] retry/release line while it changes (test builds: release has no 10 s lines) */
#endif
    if (spill_first) { /* this walk is paid anyway; it also corrects the floor estimate */
        nl_cached = newlib_free_bytes(&mi);
        nl_delta = 0;
    }
    spill_perf_line(frames, newlib_free_bytes(&mi));
    oomskip_tick(); /* [oomskip] / [lend] lines */
    io_perf_line(); /* card I/O of the same 10 s (io.c) */
    agent_mem_line("since last window");
    reserve_check("perf");
    t_start = now;
    frames = worst_us = slow = 0;
    swap_sum_us = swap_max_us = 0;
}

/* FMOD mixes at 48 kHz (rglSound_manager::init_fmod sets the software format);
 * OpenSL ES converts buffer rates only by whole multiples of this value. */
int _opensles_user_freq = 48000;

#if defined(WARBAND_FILE_LOG) && !defined(WARBAND_RELEASE)
/* Audio output diagnostics (device only, not in release: diagnosis only): log every port open and the first
 * output call plus any output error, so a silent game shows why in log.txt. */
#include <psp2/audioout.h>
int __real_sceAudioOutOpenPort(SceAudioOutPortType type, int len, int freq, SceAudioOutMode mode);
int __real_sceAudioOutOutput(int port, const void *buf);
int __wrap_sceAudioOutOpenPort(SceAudioOutPortType type, int len, int freq, SceAudioOutMode mode) {
    int r = __real_sceAudioOutOpenPort(type, len, freq, mode);
    sceClibPrintf("[audio] open port type=%d len=%d freq=%d mode=%d -> 0x%X\n", type, len, freq, mode, r);
    return r;
}
int __wrap_sceAudioOutOutput(int port, const void *buf) {
    static int calls, errors, last_port = -1;
    wd_note_audio_thread(); /* the audio output threads are listed in stall reports */
    int r = __real_sceAudioOutOutput(port, buf);
    if (port != last_port) { last_port = port; calls = 0; }
    if (++calls == 1 || calls % 20000 == 0)
        sceClibPrintf("[audio] port 0x%X outputs=%d -> 0x%X\n", port, calls, r);
    if (r < 0 && errors++ < 5)
        sceClibPrintf("[audio] output error port=0x%X -> 0x%X\n", port, r);
    return r;
}
#endif

/* ------------------------------------------------------------------------ */
/* Mission memory probe: the engine frees a finished mission in              */
/* Mission::clear_all, which runs only from setup_battle_scene (next         */
/* mission), Mission::Mission and ~Mission. Log heap/spill around it, around */
/* setup_battle_scene and Game::end_active_game, to see where memory comes   */
/* back. Prologues checked by make_trampoline (engine disassembly).          */
/* ------------------------------------------------------------------------ */

uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);
void lazymesh_log_stats(const char *why);

static int (*setup_scene_orig)(void *mission);
static int (*clear_all_orig)(void *mission, int b);
static int (*end_game_orig)(void *game);

static void mission_note(const char *what, size_t heap0, size_t spill0) {
    struct mallinfo mi = mallinfo();
    sceClibPrintf("[mission] %s: heap used %u KB (delta %d KB), spill %u KB (delta %d KB), newlib free %u KB, mode %s\n", what,
                  (unsigned)(mi.uordblks >> 10), (int)((long)mi.uordblks - (long)heap0) / 1024,
                  (unsigned)(spill_used >> 10), (int)((long)spill_used - (long)spill0) / 1024,
                  (unsigned)(newlib_free_bytes(&mi) >> 10), spill_first ? "spill" : "newlib");
}

/* [agent]: memory per Mission::add_troop_or_horse_to_scene call (one per soldier or horse),
 * newlib heap, spill and vitaGL pools before/after. Other threads (GL uploads) add noise; two
 * battles of different size give the per-agent cost without the fixed scene cost. */
static uint64_t (*add_troop_orig)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                                  uint32_t, uint32_t, uint32_t);
static struct { unsigned n, us; int heap, spill, ram, vram, phy; } ag; /* game thread only, bytes */
static uint64_t add_troop_hook(uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5,
                               uint32_t a6, uint32_t a7, uint32_t a8, uint32_t a9, uint32_t a10) {
    struct mallinfo m0 = mallinfo();
    size_t s0 = spill_used, r0 = vglMemFree(VGL_MEM_RAM), v0 = vglMemFree(VGL_MEM_VRAM),
           p0 = vglMemFree(VGL_MEM_PHYCONT);
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    uint64_t r = add_troop_orig(a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10);
    struct mallinfo m1 = mallinfo();
    ag.n++;
    ag.us += (unsigned)(sceKernelGetProcessTimeWide() - t0);
    ag.heap += (int)m1.uordblks - (int)m0.uordblks;
    ag.spill += (int)spill_used - (int)s0;
    ag.ram += (int)r0 - (int)vglMemFree(VGL_MEM_RAM);
    ag.vram += (int)v0 - (int)vglMemFree(VGL_MEM_VRAM);
    ag.phy += (int)p0 - (int)vglMemFree(VGL_MEM_PHYCONT);
    return r;
}

static void agent_mem_line(const char *what) {
    unsigned n = ag.n;
    if (!n)
        return;
    sceClibPrintf("[agent] %u added (%s): heap %d KB (%d KB each), spill %d KB, vgl ram %d vram %d phy %d KB "
                  "(each %d/%d/%d KB), %u ms in add_troop_or_horse_to_scene\n",
                  n, what, ag.heap / 1024, ag.heap / (int)n / 1024, ag.spill / 1024, ag.ram / 1024, ag.vram / 1024,
                  ag.phy / 1024, ag.ram / (int)n / 1024, ag.vram / (int)n / 1024, ag.phy / (int)n / 1024, ag.us / 1000);
    memset(&ag, 0, sizeof(ag));
}

void lod_log_stats(void); /* patch.c */
void lazymesh_pf_end(void); /* lazymesh.c */
void enghot_setup_end(void); /* enghot.c */
volatile int port_in_setup; /* stall watchdog: a long frame here is loading */

/* memgov.c: the pools the governor counts as headroom (game thread, a few calls per setup) */
#include "memgov.h"
/* spare memory for a short-lived buffer (the async save capture): the CDRAM spill tier only,
 * so it never takes newlib or the cached PHYCONT room the engine lives on. warband_spare_free takes
 * either kind (falls back to free() for a newlib block). */
void *warband_spare_alloc(size_t size) {
    return spill_alloc_lr_ex(size, 0, 0xF2000000u, 2);
}
void warband_spare_free(void *p) {
    if (!p)
        return;
    if (in_spill(p))
        spill_free(p);
    else
        free(p);
}

/* ---- vitaGL buffer lend -------------------------------------------------------------------------
 * Every battle leaves GPU memory behind (the VBO/IB of each mesh drawn stays for the run, tableau
 * render targets, roughly 10 MB per 25 vs 25 custom battle). After two custom battles and a loaded
 * save, the campaign map started with vitaGL ram 1.4 / vram 0.3 / phy 3.9 MB free (a fresh campaign
 * map has ~5 / 5 / 14 MB), and the map takes ~5 MB more in its first minute: within a minute all
 * three pools were at 20-200 KB and ~480 buffer requests of 24-160 KB failed (dynamic meshes: text,
 * 4 corners x 40 B per glyph = multiples of 160 B, so the town popup text drew from the zeroed
 * stand-in = nothing), each with a glFinish + drain stall (map camera 15-20 fps). Meanwhile the
 * CDRAM spill tier had 14-18 MB free.
 * Here vitaGL's buffer storage (glBufferData / SubData / Map copies only, never textures; vitaGL
 * buffers.c vgl_buf_alloc) may borrow from the CDRAM spill tier when its own pools are out:
 *  - only outside missions (memgov_in_mission 0, not in setup): world map, menus, town menus.
 *    Battles and sieges never borrow; what was borrowed before stays until vitaGL frees it
 *    (dynamic buffers within frames, static ones with their mesh).
 *  - at most LEND_CAP live, and the tier keeps LEND_KEEP free after the request (CPU spill room).
 *  - the tier is GPU-mapped once (sceGxmMapMemory) at the first lend; CDRAM is uncached like
 *    vitaGL's own VRAM pool, so CPU writes need no cache flush.
 *  - blocks are ordinary spill blocks (lr tag LEND_TAG in "[spill] live by site", counted in the
 *    tier's use, so the governor's headroom sees them), the user pointer 16-aligned inside with a
 *    magic + back pointer in front; vgl_free of any address outside vitaGL's pools comes here.
 * Off: ux0:data/warband/novgllend. [mem] lines: "vgl lent ...".
 *
 * Missions too (last resort): in a long chain of battle waves (5th wave of one encounter, no map in
 * between, so no early clear and the vitaGL pools never came back: ram 316 / vram 75 KB, phy 4.6 MB
 * in pieces) one static buffer of 839040 B failed after vitaGL's drain; lend refused it (mission)
 * while the CDRAM tier had 20.5 MB free, and the buffer drew from the 256 KB stand-in: 2.2 fps.
 * Inside missions (memgov_in_mission or setup) lend now serves too, with its own limits: at most
 * LEND_MIS_CAP live (blocks lent in missions, wherever they are freed) and the tier keeps
 * LEND_MIS_KEEP free after the request (the CPU spill room battles live on). Blocks carry
 * LEND_MAGIC_MIS so the free knows them. They go back the same way as before: vgl_free when vitaGL
 * frees the buffer (scene meshes: clear_all at the next setup or the early clear); the
 * "[lend] mission" line at clear_all shows what is still out. Off: nolendmission (map only). */
#include <psp2/gxm.h>
#define LEND_TAG   0xF3000000u
#define LEND_MAGIC 0x4C454E44u /* "LEND" */
#define LEND_MAGIC_MIS 0x4C4E444Du /* "LNDM": lent inside a mission */
#define LEND_PAD   32u
#define LEND_CAP   (6u << 20)
#define LEND_KEEP  (8u << 20)
#define LEND_MIS_CAP  (3u << 20)
#define LEND_MIS_KEEP (12u << 20)
static spill_pool *lend_pool;
static int lend_on, lend_mapped, lend_mis_on;
static volatile size_t lend_live, lend_max;
static volatile unsigned lend_n, lend_live_n, lend_refused, lend_mission, lend_bad, lend_logged;
/* blocks lent inside missions */
static volatile size_t lend_mis_live, lend_mis_max, lend_mis_bytes;
static volatile unsigned lend_mis_n, lend_mis_live_n, lend_mis_refused;
/* returns (vgl_free -> vgl_ext_free_cb -> vgl_lend_free) */
static volatile size_t lend_free_bytes;
static volatile unsigned lend_free_ok, lend_free_mis;

/* ---- mission lend limits -------------------------------------------------------------------------
 * The mission cap (3 MB) and keep (12 MB) were set for a CDRAM tier the battle itself needs; in a
 * long session's snow battle the tier had 18-20 MB free the whole time while 264 requests were
 * refused. When the engine's other tiers are healthy (spill PHYCONT free and newlib free >= 3.5 MB)
 * the cap is 8 MB and the keep 8 MB (noc87_lendwide: always 3/12). fill_buffers' VB/IB of an
 * agent or item mesh (c87.c c87_prio_request) may go 4 MB past the cap (noc87_lendprio). Outside
 * missions nothing changed (6 MB cap, 8 MB keep).
 * Every refusal has a reason (cap: the mission/global cap; keep: the tier would keep less than
 * the keep; mspace: the tier's allocator found no block, fragmentation), counted and logged with the
 * size, rate-limited (first 8 per reason, then every 128th): "[lend] c87 refused ...". */
#define LEND_MIS_CAP_WIDE  (8u << 20)
#define LEND_MIS_KEEP_WIDE (8u << 20)
#define LEND_PRIO_EXTRA    (4u << 20)
#define LEND_HEALTHY       (3584u << 10) /* battles sit on the 4 MB newlib floor (nfree 4095 KB): 4 MB missed it by 1 KB */
extern int c87_lendprio_on, c87_lendwide_on, c87_lendwhy_on, c87_extgate_on, c87_acct_on;
int c87_prio_request(void);
void c87_prio_done(void);
extern volatile uint32_t c87_prio_n, c87_prio_bytes;
static volatile unsigned lend_why_n[4], lend_wide_n, lend_prio_ok;
static volatile unsigned gate_lent_n, gate_lend_ref, gate_ext_ok, gate_ext_ref;
static volatile size_t gate_lent_bytes, gate_ext_ref_bytes;
static const char *const lend_why_name[4] = { "cap", "total cap", "keep", "mspace" };

static size_t spill_phy_free_now(void) {
    size_t f = 0;
    for (unsigned i = 0; i < SPILL_POOLS; i++)
        if (spill_pools[i].ms && spill_pools[i].type == SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_RW)
            f += spill_pools[i].size > spill_pools[i].used ? spill_pools[i].size - spill_pools[i].used : 0;
    return f;
}
static size_t lend_nfree_now(void) {
    size_t t = lend_nfree_tick;
    if (spill_first) {
        size_t e = nl_est();
        return e < t ? e : t;
    }
    return t;
}
/* mission limits now (cap, keep); *wide: the healthy-tier values.
 * Review: with hysteresis. Battles sit on the 4 MB newlib floor (spill mode) and nfree moves between
 * 2 and 5 MB at peak demand, so a plain 4 MB test flipped the lend to 3 MB / 12 MB exactly then
 * Wide from PHYCONT and newlib >= 3.5 MB; back to narrow only under 2 MB. F keeps
 * vitaGL's buffers out of newlib, and the keep still guards the CDRAM tier itself. Switches are logged. */
#define LEND_HEALTHY_OFF (2u << 20)
static volatile int lend_wide_state;
static volatile unsigned lend_wide_flips;
static void lend_mis_limits(int prio, size_t *cap, size_t *keep, int *wide) {
    size_t phy = spill_phy_free_now(), nf = lend_nfree_now();
    size_t th = lend_wide_state ? LEND_HEALTHY_OFF : LEND_HEALTHY;
    int w = c87_lendwide_on && phy >= th && nf >= th;
    if (w != lend_wide_state) {
        lend_wide_state = w;
        unsigned k = ++lend_wide_flips;
        if (k <= 16 || (k % 64) == 0)
            sceClibPrintf("[lend] c87 mission lend %s (spill phy free %u KB, newlib free %u KB; wide from %u KB, narrow "
                          "under %u MB; %u switches)\n",
                          w ? "wide: 8 MB cap / 8 MB keep" : "narrow: 3 MB cap / 12 MB keep", (unsigned)(phy >> 10),
                          (unsigned)(nf >> 10), LEND_HEALTHY >> 10, LEND_HEALTHY_OFF >> 20, k);
    }
    *cap = w ? LEND_MIS_CAP_WIDE : LEND_MIS_CAP;
    *keep = w ? LEND_MIS_KEEP_WIDE : LEND_MIS_KEEP;
    if (prio)
        *cap += LEND_PRIO_EXTRA;
    *wide = w;
}

/* origin 0: vitaGL's buffer storage (vgl_ext_alloc_cb, counters and lines as before);
 * origin 1: the newlib gate below, vitaGL's newlib fallback inside missions (buffers and textures; own counters) */
static void *lend_alloc_impl(size_t size, int for_gpu, int origin) {
    if (!lend_on || !lend_pool)
        return NULL;
    int mis = memgov_in_mission || port_in_setup;
    int prio = mis && lend_mis_on && c87_prio_request();
    size_t cap = LEND_CAP, keep = LEND_KEEP;
    int wide = 0;
    if (mis)
        lend_mis_limits(prio, &cap, &keep, &wide);
    if (!mis && size > LEND_CAP)
        return NULL;
    int why = -1, early = 0;
    if (mis && (!lend_mis_on || size > cap)) {
        early = 1;
        if (!origin)
            lend_mission++;
        if (!lend_mis_on)
            return NULL;
        why = 0;
        if (!origin) {
            unsigned r = ++lend_mis_refused;
            if (r <= 10 || (r % 256) == 0)
                sceClibPrintf("[lend] mission: refused %u KB (%s buffer): larger than the %u KB mission cap (%u refused)\n",
                              (unsigned)(size >> 10), for_gpu ? "static" : "dynamic", (unsigned)(cap >> 10), r);
        }
    }
    if (why < 0 && !lend_mapped) {
        int r = sceGxmMapMemory((void *)lend_pool->lo, lend_pool->size,
                                (SceGxmMemoryAttribFlags)(SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE));
        lend_mapped = r < 0 ? -1 : 1;
        sceClibPrintf("[mem] vgl lend: CDRAM spill tier %u MB GPU-mapped: 0x%08X%s\n",
                      (unsigned)(lend_pool->size >> 20), r, r < 0 ? " (lend off)" : "");
        if (r < 0)
            lend_on = 0;
    }
    if (why < 0 && lend_mapped < 0)
        return NULL;
    size_t need = size + LEND_PAD;
    uint8_t *a = NULL;
    size_t live = 0, mis_live = 0, cd_used = 0;
    unsigned mis_n = 0, mis_live_n = 0, mis_ref = 0;
    if (why < 0) {
        plk_lock(&spill_mutex, PLK_SPILL);
        /* in missions the mission cap governs (the 6 MB global cap is for blocks lent outside) */
        if (!mis && lend_live + need > LEND_CAP)
            why = 1;
        else if (mis && lend_mis_live + need > cap)
            why = 0;
        else if (lend_pool->size <= lend_pool->used + need + keep)
            why = 2;
        else {
            uint8_t *b = sceClibMspaceMalloc(lend_pool->ms, need + SPILL_HDR);
            if (!b)
                why = 3;
            else {
                *(size_t *)b = need;
                uint8_t *u = b + SPILL_HDR; /* the spill block, header word 1 = lr tag (spill_alloc_lr_ex) */
                ((uint32_t *)u)[-3] = LEND_TAG;
                spill_used += need;
                lend_pool->used += need;
                unsigned i = ss_slot(LEND_TAG);
                ss_tab[i].live += (int)need;
                ss_tab[i].n++;
                ss_tab[i].live_n++;
                a = (uint8_t *)(((uintptr_t)u + 8 + 15) & ~(uintptr_t)15);
                ((uint32_t *)a)[-2] = mis ? LEND_MAGIC_MIS : LEND_MAGIC;
                ((uint32_t *)a)[-1] = (uint32_t)(uintptr_t)u;
                lend_live += need;
                lend_n++;
                lend_live_n++;
                if (lend_live > lend_max)
                    lend_max = lend_live;
                if (mis) {
                    lend_mis_live += need;
                    lend_mis_bytes += need;
                    lend_mis_n++;
                    lend_mis_live_n++;
                    if (lend_mis_live > lend_mis_max)
                        lend_mis_max = lend_mis_live;
                    if (wide)
                        lend_wide_n++;
                }
            }
        }
        if (!a && !origin) {
            lend_refused++;
            if (mis) {
                lend_mission++;
                lend_mis_refused++;
            }
        }
        live = lend_live;
        mis_live = lend_mis_live;
        mis_n = lend_mis_n;
        mis_live_n = lend_mis_live_n;
        mis_ref = lend_mis_refused;
        cd_used = lend_pool->used;
        plk_unlock(&spill_mutex, PLK_SPILL);
    } else {
        live = lend_live;
        mis_live = lend_mis_live;
        cd_used = lend_pool->used;
    }
    if (prio && (a || !origin))
        c87_prio_done();
    if (a && prio) {
        c87_prio_n++;
        c87_prio_bytes += (uint32_t)need;
    }
    if (origin) { /* newlib gate counters */
        if (a) {
            gate_lent_n++;
            gate_lent_bytes += need;
        } else
            gate_lend_ref++;
    }
    if (!a && why >= 0 && c87_lendwhy_on) { /* why */
        unsigned k = ++lend_why_n[why];
        if (k <= 8 || (k % 128) == 0)
            sceClibPrintf("[lend] c87 refused %u KB (%s %s%s%s, %s): %s (%u so far); mission live %u KB, cap %u KB%s, "
                          "CDRAM spill free %u KB, keep %u KB; all lent %u KB\n",
                          (unsigned)(size >> 10), for_gpu ? "static" : "dynamic", origin ? "newlib fallback" : "buffer",
                          prio ? ", agent/item" : "", wide ? ", wide" : "", mis ? "mission" : "outside missions",
                          lend_why_name[why], k, (unsigned)(mis_live >> 10), (unsigned)(cap >> 10),
                          prio ? " (priority)" : "", (unsigned)((lend_pool->size - cd_used) >> 10),
                          (unsigned)(keep >> 10), (unsigned)(live >> 10));
    }
    if (origin)
        return a;
    if (mis) {
        unsigned k = a ? mis_n : mis_ref;
        if (!early) /* an early cap refusal printed its own line above */
            if (k <= (a ? 16u : 10u) || (k % 256) == 0)
                sceClibPrintf("[lend] mission: %s %u KB (%s buffer%s); mission live %u KB in %u blocks (cap %u KB, %u lent, "
                              "%u refused); CDRAM spill free %u KB (keep %u KB)\n",
                              a ? "lent" : "refused", (unsigned)(size >> 10), for_gpu ? "static" : "dynamic",
                              prio ? ", agent/item" : "", (unsigned)(mis_live >> 10), mis_live_n, (unsigned)(cap >> 10),
                              mis_n, mis_ref, (unsigned)((lend_pool->size - cd_used) >> 10), (unsigned)(keep >> 10));
        return a;
    }
    if (a && (lend_n == 1 || live > (size_t)lend_logged + (1u << 20))) {
        lend_logged = (unsigned)live;
        sceClibPrintf("[mem] vgl lent %u KB (%s buffer), %u KB live in %u blocks; CDRAM spill %u/%u KB\n",
                      (unsigned)(size >> 10), for_gpu ? "static" : "dynamic", (unsigned)(live >> 10), lend_live_n,
                      (unsigned)(lend_pool->used >> 10), (unsigned)(lend_pool->size >> 10));
    }
    return a;
}

static void *vgl_lend_alloc(size_t size, int for_gpu) {
    return lend_alloc_impl(size, for_gpu, 0);
}

/* c87.c retry round: would a request of this size be lent now? (no allocation) */
int c87_lend_room(size_t size) {
    if (!lend_on || !lend_pool || lend_mapped < 0)
        return 0;
    int mis = memgov_in_mission || port_in_setup, wide = 0;
    size_t cap = LEND_CAP, keep = LEND_KEEP, need = size + LEND_PAD;
    if (mis) {
        if (!lend_mis_on)
            return 0;
        lend_mis_limits(0, &cap, &keep, &wide);
        return lend_mis_live + need <= cap && lend_pool->size > lend_pool->used + need + keep;
    }
    return lend_live + need <= LEND_CAP && lend_pool->size > lend_pool->used + need + keep;
}

/* ---- vitaGL memory by type ([perf] line every 10 s in test builds, [mem] scene lines) ---------------
 * " | vgl KB: used U = tex T (rt R in N FBOs, D depth) + vb static S + dyn Y + usse X + other O; outside the
 * pools: tex/vb Q (newlib fallback blocks n, KB cumulative), stand-in binds B (static b)". tex/rt/depth
 * come from the last census (perf_tick, GL owner thread); vb/usse are live counters in vitaGL (vbo
 * storage of its own, by the size asked); other = pool use not explained (GC-pending frees, uniform
 * and temp pools, palettes, render target driver memory). */
extern volatile int32_t vgl_acct_vb[4], vgl_acct_usse;
extern volatile uint32_t vgl_acct_vb_n[2], vgl_acct_ext_n, vgl_acct_ext_bytes, vgl_standin_binds[2];
extern volatile uint32_t c87_tex_kb, c87_rt_kb, c87_texout_kb, c87_tex_n, c87_rtn, c87_fbdepth_kb;
static void c87_acct_text(char *b, unsigned cap) {
    b[0] = 0;
    if (!c87_acct_on)
        return;
    long used = 0;
    static const int ty[3] = { VGL_MEM_RAM, VGL_MEM_VRAM, VGL_MEM_PHYCONT };
    for (int i = 0; i < 3; i++)
        used += (long)(vglMemTotal(ty[i]) >> 10) - (long)(vglMemFree(ty[i]) >> 10);
    long vs = vgl_acct_vb[0] >> 10, vd = vgl_acct_vb[1] >> 10, os = vgl_acct_vb[2] >> 10, od = vgl_acct_vb[3] >> 10;
    long us = vgl_acct_usse >> 10, tin = (long)c87_tex_kb - (long)c87_texout_kb;
    long other = used - tin - (long)c87_fbdepth_kb - vs - vd - us;
    sceClibSnprintf(b, cap,
                    " | vgl KB: used %ld = tex %ld (rt %u in %u, of %u textures) + fb depth %u + vb static %ld + dyn %ld + "
                    "usse %ld + other %ld; outside the pools: tex %u, vb %ld/%ld (newlib fallback %u blocks %u KB); "
                    "stand-in binds %u (static %u); vb made %u/%u",
                    used, tin, c87_rt_kb, c87_rtn, c87_tex_n, c87_fbdepth_kb, vs, vd, us, other, c87_texout_kb, os, od,
                    vgl_acct_ext_n, vgl_acct_ext_bytes >> 10, vgl_standin_binds[0], vgl_standin_binds[1],
                    vgl_acct_vb_n[0], vgl_acct_vb_n[1]);
}

/* ---- vitaGL's newlib fallback inside missions -------------------------------------------------------
 * A long session's snow battle: vitaGL's pools were empty and its last resort
 * (gpu_alloc_mapped_aligned_*, plain memalign = newlib) took 3.6 MB from the engine's heap below its
 * 4 MB floor (nfree 4096 -> 492 KB): the next engine request would have gone to the rescue/emergency
 * path. vitaGL now asks first (vgl_extern_gate_cb). Inside missions and their setup, a buffer storage
 * request (only those, vgl_in_bufferdata; textures, RTs, depth surfaces and USSE keep the old
 * fallback) with 16-byte alignment or less is lent from the CDRAM tier first (same limits as the
 * buffer lend); refused there, newlib is used only while it keeps size + the floor free (nl_floor,
 * 4 MB); else the request fails (the buffer goes to the stand-in and c87.c retries it). Per-draw temp
 * data (vitaGL's circular pool overflow) keeps the old fallback (vgl_extern_exempt). Outside missions:
 * as before. Off: noc87_extgate. Counters in the [lend] 10 s line. */
static size_t gate_nl_since;
static uint32_t gate_nl_t;
static size_t gate_nl_cached;
extern volatile int vgl_in_bufferdata; /* vitaGL buffers.c: 1 inside glNamedBufferData's storage request */
static volatile unsigned gate_nonbuf;
static int vgl_extern_gate(size_t alignment, size_t size, int for_gpu, void **out) {
    if (!c87_extgate_on || !(memgov_in_mission || port_in_setup))
        return 1;
    /* only buffer storage. Textures, tableau RT colour surfaces, FBO depth/stencil surfaces and
     * USSE keep the old fallback: their failure paths are much weaker than a buffer's (a level-0
     * texture on vgl_oom_dummy becomes a render target writing into the stand-in every stand-in
     * buffer reads; a depth surface has no NULL check), and they are long-lived, so they are not lent
     * against the mission cap either. */
    if (!vgl_in_bufferdata) {
        gate_nonbuf++;
        return 1;
    }
    if (alignment <= 16 && lend_on) {
        void *p = lend_alloc_impl(size, for_gpu, 1);
        if (p) {
            *out = p;
            return 0;
        }
    }
    uint32_t now = sceKernelGetProcessTimeLow();
    size_t need = size + nl_floor, est;
    if (spill_first) {
        est = nl_est();
        if (est < need && now - gate_nl_t > 250000) { /* vitaGL's own frees are not in the estimate */
            gate_nl_t = now;
            est = nl_refresh();
        }
    } else {
        if (!gate_nl_t || now - gate_nl_t > 500000) {
            struct mallinfo mi = mallinfo();
            gate_nl_cached = newlib_free_bytes(&mi);
            gate_nl_since = 0;
            gate_nl_t = now;
        }
        est = gate_nl_cached > gate_nl_since ? gate_nl_cached - gate_nl_since : 0;
    }
    if (est >= need) {
        if (spill_first)
            nl_add((int)size);
        else
            gate_nl_since += size;
        gate_ext_ok++;
        return 1;
    }
    unsigned k = ++gate_ext_ref;
    gate_ext_ref_bytes += size;
    if (k <= 8 || (k % 128) == 0)
        sceClibPrintf("[lend] c87 newlib fallback refused: %u KB (%s, align %u) would leave newlib under its %u MB floor "
                      "(free ~%u KB, mode %s); %u refused (%u KB) in all\n",
                      (unsigned)(size >> 10), for_gpu ? "gpu" : "cpu", (unsigned)alignment, (unsigned)(nl_floor >> 20),
                      (unsigned)(est >> 10), spill_first ? "spill" : "newlib", k, (unsigned)(gate_ext_ref_bytes >> 10));
    *out = NULL;
    return 0;
}

static int vgl_lend_free(void *p) {
    if (!lend_pool || (uintptr_t)p < lend_pool->lo + SPILL_HDR + 8 || (uintptr_t)p >= lend_pool->hi)
        return 0;
    uint32_t *a = (uint32_t *)p;
    uint8_t *u = (uint8_t *)(uintptr_t)a[-1];
    uint32_t magic = a[-2];
    if ((magic != LEND_MAGIC && magic != LEND_MAGIC_MIS) || u >= (uint8_t *)p || (uint8_t *)p - u > 24 ||
        (uintptr_t)u < lend_pool->lo + SPILL_HDR) {
        unsigned b = __sync_add_and_fetch(&lend_bad, 1); /* not a lent block: left alone (leaked) */
        if (b <= 8 || (b % 256) == 0)
            sceClibPrintf("[lend] bad free %p in the CDRAM spill tier: magic %08X back %p, left alone (%u bad so far)\n",
                          p, (unsigned)magic, u, b);
        return 0;
    }
    a[-2] = 0;
    size_t sz = spill_size(u);
    plk_lock(&spill_mutex, PLK_SPILL);
    lend_live = lend_live > sz ? lend_live - sz : 0;
    if (lend_live_n)
        lend_live_n--;
    if (magic == LEND_MAGIC_MIS) {
        lend_mis_live = lend_mis_live > sz ? lend_mis_live - sz : 0;
        if (lend_mis_live_n)
            lend_mis_live_n--;
        lend_free_mis++;
    }
    unsigned ok = ++lend_free_ok;
    lend_free_bytes += sz;
    size_t live = lend_live;
    unsigned live_n = lend_live_n;
    plk_unlock(&spill_mutex, PLK_SPILL);
    spill_free(u);
    if (ok == 1) /* once per boot, the first time the ext free path runs */
        sceClibPrintf("[lend] c84 ext free path ran: first lent block returned (%u KB, %s), %u KB still lent in %u\n",
                      (unsigned)(sz >> 10), magic == LEND_MAGIC_MIS ? "lent in a mission" : "lent outside missions",
                      (unsigned)(live >> 10), live_n);
    return 1;
}

/* vgl_malloc_usable_size of a lent block (vitaGL vgl_ext_size_cb; vglRealloc's copy size) */
static size_t vgl_lend_size(void *p) {
    if (!lend_pool || (uintptr_t)p < lend_pool->lo + SPILL_HDR + 8 || (uintptr_t)p >= lend_pool->hi)
        return 0;
    const uint32_t *a = (const uint32_t *)p;
    const uint8_t *u = (const uint8_t *)(uintptr_t)a[-1];
    if ((a[-2] != LEND_MAGIC && a[-2] != LEND_MAGIC_MIS) || u >= (const uint8_t *)p || (const uint8_t *)p - u > 24)
        return 0;
    size_t sz = spill_size((void *)u), off = (size_t)((const uint8_t *)p - u);
    return sz > off ? sz - off : 0;
}

/* "[lend] mission" state line (clear_all, the 10 s tick when it changed) */
static void lend_mission_line(const char *where) {
    if (!lend_mis_on || (!lend_mis_n && !lend_mis_refused && !gate_lent_n && !gate_lend_ref && !gate_ext_ref))
        return;
    sceClibPrintf("[lend] mission %s: %u KB in %u blocks still lent (max %u KB, cap %u KB); %u lent (%u KB) and %u "
                  "refused in all; all lent %u KB in %u; returned %u (%u lent in missions), bad %u\n",
                  where, (unsigned)(lend_mis_live >> 10), lend_mis_live_n, (unsigned)(lend_mis_max >> 10),
                  LEND_MIS_CAP >> 10, lend_mis_n, (unsigned)(lend_mis_bytes >> 10), lend_mis_refused,
                  (unsigned)(lend_live >> 10), lend_live_n, lend_free_ok, lend_free_mis, lend_bad);
    sceClibPrintf("[lend] c87 %s: refusals by reason cap %u, total cap %u, keep %u, mspace %u; lent while wide %u, "
                  "agent/item %u (%u KB); wide/narrow switches %u (now %s); newlib fallback of buffers: lent %u (%u "
                  "KB), lend refused %u, newlib allowed %u, refused %u (%u KB); not buffers (old fallback) %u\n",
                  where, lend_why_n[0], lend_why_n[1], lend_why_n[2], lend_why_n[3], lend_wide_n, c87_prio_n,
                  (unsigned)(c87_prio_bytes >> 10), lend_wide_flips, lend_wide_state ? "wide" : "narrow", gate_lent_n,
                  (unsigned)(gate_lent_bytes >> 10), gate_lend_ref, gate_ext_ok, gate_ext_ref,
                  (unsigned)(gate_ext_ref_bytes >> 10), gate_nonbuf);
}

/* ---- draws that would read past vitaGL's OOM stand-in are skipped --------------------------------
 * vitaGL (buffers.c) points a buffer it found no memory for at one zeroed 256 KB block. A buffer
 * larger than that block made the GPU read past it (an 839040 B buffer: other VRAM read as indices /
 * vertices, 400 ms per frame, and a fault risk). vitaGL now flags such buffers (vbo oom_short) and
 * skips every draw that reads one (draw.c VGL_OOM_SHORT_SKIP): that mesh is missing until the buffer
 * gets memory or is deleted. Textures: the texture stand-in is an 8x8 texture on the same block (at most
 * 1 KB read), nothing to skip; a TexSubImage on it is now dropped (it wrote to address 0).
 * Off: nooomskip (draws read past the stand-in as before). Lines: "[oomskip] buffer ..." once per
 * buffer each way, "[oomskip] n draws skipped ..." in the 10 s tick while it changes. */
extern volatile uint32_t vgl_oom_short_live, vgl_oom_short_total, vgl_oom_skipped_draws;
extern volatile uint32_t vgl_ext_free_calls, vgl_oom_subdata_drops, vgl_oom_map_inplace, vgl_oom_texsub_drops;
extern int vgl_oom_skip_draws;
extern void (*vgl_oom_short_cb)(const void *buf, uint32_t size, int on);
static volatile unsigned oomskip_lines;
static void vgl_oom_short_log(const void *buf, uint32_t size, int on) {
    unsigned n = ++oomskip_lines;
    if (n > 64 && (n % 128) != 0)
        return;
    static const char *const how[4] = { "got memory", "flagged", "deleted", "re-requested at stand-in size" };
    sceClibPrintf("[oomskip] buffer %p %u KB %s%s (%s; %u short now, %u flagged in all, %u draws skipped so far)\n",
                  buf, (unsigned)(size >> 10), how[on & 3],
                  on == 1 ? (vgl_oom_skip_draws ? ": larger than the 256 KB stand-in, draws using it are skipped"
                                                : ": larger than the 256 KB stand-in, nooomskip: drawn anyway")
                          : "",
                  memgov_in_mission || port_in_setup ? "mission" : "outside missions", (unsigned)vgl_oom_short_live,
                  (unsigned)vgl_oom_short_total, (unsigned)vgl_oom_skipped_draws);
}
static void oomskip_tick(void) { /* perf_tick, every 10 s */
    static uint32_t sk_last, live_last;
    uint32_t sk = vgl_oom_skipped_draws, live = vgl_oom_short_live;
    if (sk != sk_last || live != live_last)
        sceClibPrintf("[oomskip] %u draws skipped in the last 10 s (%u in all); %u buffers short now, %u flagged in all\n",
                      (unsigned)(sk - sk_last), (unsigned)sk, (unsigned)live, (unsigned)vgl_oom_short_total);
    sk_last = sk;
    live_last = live;
    static unsigned mis_last_n, mis_last_ref;
    static size_t mis_last_live;
    static unsigned c87_last;
    unsigned c87_now = gate_lent_n + gate_lend_ref + gate_ext_ref + lend_why_n[0] + lend_why_n[1] + lend_why_n[2] +
                       lend_why_n[3]; /* the newlib gate and refusals move the line too */
    if (lend_mis_n != mis_last_n || lend_mis_refused != mis_last_ref || lend_mis_live != mis_last_live ||
        c87_now != c87_last) {
        c87_last = c87_now;
        mis_last_n = lend_mis_n;
        mis_last_ref = lend_mis_refused;
        mis_last_live = lend_mis_live;
        lend_mission_line("10 s");
    }
    /* lend returns (vitaGL vgl_free of addresses outside its pools) and the GL out-of-memory guards */
    static unsigned ok_last, bad_last, ext_last, oomg_last;
    unsigned ok = lend_free_ok, bad = lend_bad, ext = (unsigned)vgl_ext_free_calls;
    unsigned oomg = (unsigned)(vgl_oom_subdata_drops + vgl_oom_map_inplace + vgl_oom_texsub_drops);
    if (ok != ok_last || bad != bad_last || ext != ext_last)
        sceClibPrintf("[lend] 10 s: free ok %u (+%u, %u KB returned in all, %u lent in missions), bad %u (+%u); "
                      "vgl_free outside vitaGL pools %u; live %u KB in %u\n",
                      ok, ok - ok_last, (unsigned)(lend_free_bytes >> 10), lend_free_mis, bad, bad - bad_last, ext,
                      (unsigned)(lend_live >> 10), lend_live_n);
    if (oomg != oomg_last)
        sceClibPrintf("[oomguard] c84 GL out of memory on a busy block: SubData dropped %u, Map in place %u, "
                      "TexSubImage dropped %u (in all)\n",
                      (unsigned)vgl_oom_subdata_drops, (unsigned)vgl_oom_map_inplace, (unsigned)vgl_oom_texsub_drops);
    ok_last = ok;
    bad_last = bad;
    ext_last = ext;
    oomg_last = oomg;
}

extern void *(*vgl_ext_alloc_cb)(size_t size, int for_gpu); /* vitaGL (port patch, mem_utils.h) */
extern int (*vgl_extern_gate_cb)(size_t alignment, size_t size, int for_gpu, void **out); /* vitaGL (port patch) */
void c87_init(void);
extern int (*vgl_ext_free_cb)(void *ptr);
extern size_t (*vgl_ext_size_cb)(void *ptr);
extern volatile uint32_t vgl_drain_runs, vgl_drain_skips;
static void vgl_lend_init(void) {
    for (unsigned i = 0; i < SPILL_POOLS; i++)
        if (spill_pools[i].ms && spill_pools[i].type == SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW)
            lend_pool = &spill_pools[i];
    lend_on = lend_pool && !port_flag("novgllend");
    lend_mis_on = lend_on && !port_flag("nolendmission");
    vgl_ext_free_cb = vgl_lend_free; /* always: frees blocks lent before a switch, ignores the rest */
    vgl_ext_size_cb = vgl_lend_size;
    vgl_ext_alloc_cb = lend_on ? vgl_lend_alloc : NULL;
    c87_init(); /* graphics memory switches and the [c87] line */
    if (c87_extgate_on)
        vgl_extern_gate_cb = vgl_extern_gate; /* the newlib gate */
    sceClibPrintf("[mem] vgl lend %s: vitaGL buffers may borrow up to %u MB of the CDRAM spill outside missions "
                  "(keep %u MB free)\n",
                  lend_on ? "on" : lend_pool ? "off (novgllend)" : "off (no CDRAM tier)", LEND_CAP >> 20,
                  LEND_KEEP >> 20);
    sceClibPrintf("[lend] c83 mission lend %s: up to %u KB live inside missions, CDRAM spill keeps %u MB free; c87: "
                  "%u KB / keep %u MB while spill phy and newlib have %u KB each (%s), agent/item buffers +%u KB (%s)\n",
                  lend_mis_on ? "on" : !lend_on ? "off (no lend)" : "off (nolendmission)", LEND_MIS_CAP >> 10,
                  LEND_MIS_KEEP >> 20, LEND_MIS_CAP_WIDE >> 10, LEND_MIS_KEEP_WIDE >> 20, LEND_HEALTHY >> 10,
                  c87_lendwide_on ? "on" : "off", LEND_PRIO_EXTRA >> 10, c87_lendprio_on ? "on" : "off");
    vgl_oom_skip_draws = !port_flag("nooomskip");
    vgl_oom_short_cb = vgl_oom_short_log;
    sceClibPrintf("[oomskip] c83: draws reading a buffer larger than the OOM stand-in %s\n",
                  vgl_oom_skip_draws ? "are skipped" : "are drawn (nooomskip)");
}


void warband_mem_head(gov_head_t *h) {
    struct mallinfo mi = mallinfo();
    h->nfree = newlib_free_bytes(&mi);
    h->rsv = (size_t)reserve_held() * RESERVE_CHUNK;
    h->phy_free = h->cd_free = 0;
    for (unsigned i = 0; i < SPILL_POOLS; i++) {
        if (!spill_pools[i].ms)
            continue;
        size_t f = spill_pools[i].size > spill_pools[i].used ? spill_pools[i].size - spill_pools[i].used : 0;
        if (spill_pools[i].type == SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_RW)
            h->phy_free += f; /* phymajor + phycont */
        else
            h->cd_free += f;
    }
    /* multiplayer_data tier: what is left of it (small requests only) */
    h->mpb_free = mpb_state == 1 && !mpb_stop && mpb_pool.size > mpb_pool.used ? mpb_pool.size - mpb_pool.used : 0;
    h->fmod = (size_t)fmod_spill_live + (size_t)fmod_nl_live;
    h->vgl_phy = vglMemFree(VGL_MEM_PHYCONT);
    h->spill_mode = spill_first;
}

/* ------------------------------------------------------------------------ */
/* [mem] scene line: one line at every scene change (mission setup start */
/* and done, world map entry, mission cleanup, end of game, save opened):   */
/* newlib, reserve, spill by tier, cold sites, emergency, vitaGL pools,      */
/* lazy mesh data, render staging. heapmap (file) adds a heap census there.  */
/* ------------------------------------------------------------------------ */
void lazymesh_mem_stats(uint32_t *card_kb, uint32_t *reloaded_kb, uint32_t *lazy_n);
void lazymesh_stage_stats(uint32_t *cap_kb, uint32_t *need_max_kb, uint32_t *temps, uint32_t *temp_max_kb);
#ifndef WARBAND_RELEASE
static int heapmap_auto = -1;
#endif
extern volatile uint32_t vgl_oom_events; /* vitaGL (patches/vitagl.patch): failed allocations handled without a crash */
void warband_heapmap(const char *why);

/* Mission+0xB3D4 = current Site (visitors.c); Site+0x20 = scene id read first by Site::read. */
static void site_name(const uint8_t *mission, char *out, unsigned cap) {
    out[0] = 0;
    if (!mission)
        return;
    uintptr_t site = *(const uintptr_t *)(mission + 0xB3D4);
    extern char *__malloc_sbrk_base;
    uintptr_t hb = (uintptr_t)__malloc_sbrk_base, he = hb + (uintptr_t)_newlib_heap_size_user;
    if ((site & 3) || !((site >= hb && site < he) || in_spill((void *)site)))
        return;
    const char *n = (const char *)site + 0x20;
    unsigned i = 0;
    for (; i + 1 < cap && n[i] > 0x20 && n[i] < 0x7f; i++)
        out[i] = n[i];
    out[i] = 0;
}

void warband_mem_scene(const char *where, const void *mission) {
    static SceInt64 last;
    static const char *last_where;
    SceInt64 now = sceKernelGetProcessTimeWide();
    if (where == last_where && now - last < 2000000)
        return; /* repeated activations of the same window */
    last = now;
    last_where = where;
    struct mallinfo mi = mallinfo();
    size_t nfree = newlib_free_bytes(&mi);
    unsigned phy_u = 0, phy_t = 0, cd_u = 0, cd_t = 0;
    for (unsigned i = 0; i < SPILL_POOLS; i++) {
        unsigned u = (unsigned)(spill_pools[i].used >> 10), t = spill_pools[i].ms ? (unsigned)(spill_pools[i].size >> 10) : 0;
        if (spill_pools[i].type == SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_RW)
            phy_u += u, phy_t += t; /* phymajor + phycont */
        else
            cd_u += u, cd_t += t;
    }
    uint32_t card = 0, rel = 0, lzn = 0, scap = 0, smax = 0, stemps = 0, stmax = 0;
    lazymesh_mem_stats(&card, &rel, &lzn);
    lazymesh_stage_stats(&scap, &smax, &stemps, &stmax);
    char sn[32];
    site_name(mission, sn, sizeof(sn));
    /* free space in holes vs the top chunk (+ heap never reached), and the
     * reloaded lazy data split into map_used (kept for good) and mission-only (G1/G2/relief) */
    uint32_t lz_mkb = 0, lz_skb = 0, lz_mn = 0, lz_sn = 0;
    lazymesh_split_kb(&lz_mkb, &lz_skb, &lz_mn, &lz_sn);
    size_t holes = mi.fordblks > mi.keepcost ? (size_t)(mi.fordblks - mi.keepcost) : 0;
    size_t tail = (size_t)_newlib_heap_size_user > (size_t)mi.arena ? (size_t)_newlib_heap_size_user - (size_t)mi.arena : 0;
    sceClibPrintf("[mem] %s%s%s: holes %u KB, top %u KB (+%u KB never reached) | lazy resident %u KB (map_used %u KB in "
                  "%u, mission-only %u KB in %u)\n",
                  where, sn[0] ? " " : "", sn, (unsigned)(holes >> 10), (unsigned)(mi.keepcost >> 10),
                  (unsigned)(tail >> 10), (unsigned)lazymesh_resident_kb(), (unsigned)lz_mkb, (unsigned)lz_mn,
                  (unsigned)lz_skb, (unsigned)lz_sn);
    sceClibPrintf("[mem] %s%s%s: heap %u/%u KB nfree %u KB (est %u) rsv %u KB mode %s | spill phy %u/%u cdram %u/%u KB "
                  "(fmod %u, cold %u, emergency %u KB in %d) | vgl free ram %u vram %u phy %u KB | lazy on card %u KB, "
                  "reloaded %u KB total | staging %u KB, max need %u KB, %u temps (max %u KB) | vgl oom %u | "
                  "vgl lent %u KB in %u (max %u KB, %u refused, %u in missions) | drains %u skipped %u\n",
                  where, sn[0] ? " " : "", sn, (unsigned)(mi.uordblks >> 10), (unsigned)(_newlib_heap_size_user >> 10),
                  (unsigned)(nfree >> 10), (unsigned)(nl_est() >> 10), reserve_held() * (RESERVE_CHUNK >> 10),
                  spill_first ? "spill" : "newlib", phy_u, phy_t, cd_u, cd_t, (unsigned)(fmod_spill_live >> 10),
                  (unsigned)(cold_live >> 10), (unsigned)(emerg_live >> 10), emerg_live_n,
                  (unsigned)(vglMemFree(VGL_MEM_RAM) >> 10), (unsigned)(vglMemFree(VGL_MEM_VRAM) >> 10),
                  (unsigned)(vglMemFree(VGL_MEM_PHYCONT) >> 10), card, rel, scap, smax, stemps, stmax,
                  (unsigned)vgl_oom_events, (unsigned)(lend_live >> 10), lend_live_n, (unsigned)(lend_max >> 10),
                  lend_refused, lend_mission, (unsigned)vgl_drain_runs, (unsigned)vgl_drain_skips);
    {
        char c87t[320]; /* vitaGL memory by type (texture figures from the last 10 s census) */
        c87_acct_text(c87t, sizeof(c87t));
        if (c87t[0])
            sceClibPrintf("[mem] %s%s%s: by type, %s; lend refused: cap %u, total cap %u, keep %u, mspace %u\n", where,
                          sn[0] ? " " : "", sn, c87t + 3, lend_why_n[0], lend_why_n[1], lend_why_n[2], lend_why_n[3]);
    }
    if (spill_first)
        nl_refresh(); /* the floor estimate cannot see vitaGL/libc newlib use: correct it here */
#ifndef WARBAND_RELEASE /* release: no heap census */
    if (heapmap_auto < 0) {
        heapmap_auto = dev_file(DATA_PATH "heapmap");
    }
    if (heapmap_auto)
        warband_heapmap(where);
#endif
}

#ifndef WARBAND_RELEASE
/* ---- heap census (heapmap.req once, or the heapmap file at every [mem] scene line) ----
 * Walks newlib's chunks under the malloc lock (newlib mallocr: 8 B header, size at +4 with
 * PREV_INUSE in bit 0; a chunk is in use when the next chunk's PREV_INUSE is set; the heap is one
 * contiguous sbrk region from __malloc_sbrk_base up to the top chunk). Counts in-use bytes by chunk
 * size class and by first word when it points into the engine's data segments (a vtable: print
 * "v<offset>", nm -C gives "vtable for X" at offset - 8), free bytes and the largest free chunk.
 * ~800k chunks: tens of ms with every other allocation waiting. */
#include <sys/reent.h>
extern char *__malloc_sbrk_base;
extern void *__malloc_av_[];
#define HM_CLS 12
#define HM_VT 512
static struct { uint32_t vt, n; uint32_t bytes; } hm_vt[HM_VT];
void warband_heapmap(const char *why) {
    static const uint32_t lim[HM_CLS] = { 32, 64, 128, 256, 512, 1024, 4096, 16384, 65536, 262144, 1048576, 0xFFFFFFFF };
    uint32_t cls_n[HM_CLS] = { 0 }, cls_b[HM_CLS] = { 0 };
    uint32_t free_n = 0, free_b = 0, free_max = 0, used_n = 0, used_b = 0, n288 = 0, vt_other = 0, top_sz = 0;
    uintptr_t bad_at = 0;
    memset(hm_vt, 0, sizeof(hm_vt));
    uint32_t t0 = sceKernelGetProcessTimeLow();
    __malloc_lock(_REENT);
    uintptr_t base = (uintptr_t)__malloc_sbrk_base;
    uintptr_t top = (uintptr_t)__malloc_av_[2];
    uintptr_t p = base == (uintptr_t)-1 ? top : base + ((8 - ((base + 8) & 7)) & 7);
    while (p < top) {
        uint32_t sz = ((const uint32_t *)p)[1] & ~3u;
        if (sz < 16 || (sz & 7) || p + sz > top) {
            bad_at = p;
            break;
        }
        uintptr_t nx = p + sz;
        int inuse = ((const uint32_t *)nx)[1] & 1;
        if (!inuse) {
            free_n++;
            free_b += sz;
            if (sz > free_max)
                free_max = sz;
        } else {
            used_n++;
            used_b += sz;
            unsigned c = 0;
            while (sz > lim[c])
                c++;
            cls_n[c]++;
            cls_b[c] += sz;
            if (sz == 288)
                n288++;
            uint32_t w = ((const uint32_t *)p)[2];
            int in_data = 0;
            for (int d = 0; d < so_mod.n_data && d < MAX_DATA_SEG; d++)
                if (w >= so_mod.data_base[d] && w < so_mod.data_base[d] + so_mod.data_size[d])
                    in_data = 1;
            if (in_data && !(w & 3)) {
                unsigned h = (w >> 2) * 2654435761u >> 23; /* 9 bits */
                unsigned k = 0;
                for (; k < HM_VT; k++) {
                    unsigned i = (h + k) & (HM_VT - 1);
                    if (hm_vt[i].vt == w || !hm_vt[i].vt) {
                        hm_vt[i].vt = w;
                        hm_vt[i].n++;
                        hm_vt[i].bytes += sz;
                        break;
                    }
                }
                if (k == HM_VT)
                    vt_other += sz;
            }
        }
        p = nx;
    }
    if (p == top)
        top_sz = ((const uint32_t *)top)[1] & ~3u;
    __malloc_unlock(_REENT);
    uint32_t us = sceKernelGetProcessTimeLow() - t0;
    sceClibPrintf("[heapmap] %s: %u ms, in use %u KB in %u chunks, free %u KB in %u chunks (largest %u KB), top %u KB%s\n",
                  why, us / 1000, used_b >> 10, used_n, free_b >> 10, free_n, free_max >> 10, top_sz >> 10,
                  bad_at ? " WALK STOPPED (bad chunk)" : "");
    char b[512];
    int len = sceClibSnprintf(b, sizeof(b), "[heapmap] in use by chunk size (KB/count):");
    static const char *const lbl[HM_CLS] = { "32", "64", "128", "256", "512", "1K", "4K", "16K", "64K", "256K", "1M", "more" };
    for (unsigned c = 0; c < HM_CLS; c++)
        len += sceClibSnprintf(b + len, sizeof(b) - len, " %s %u/%u", lbl[c], cls_b[c] >> 10, cls_n[c]);
    sceClibPrintf("%s; 288 B chunks (284 B composite body parts) %u = %u KB\n", b, n288, (n288 * 288) >> 10);
    /* top 24 vtables by bytes */
    int idx[24], k = 0;
    for (int i = 0; i < HM_VT; i++) {
        if (!hm_vt[i].vt)
            continue;
        if (k < 24) {
            idx[k++] = i;
        } else {
            int m = 0;
            for (int j = 1; j < k; j++)
                if (hm_vt[idx[j]].bytes < hm_vt[idx[m]].bytes)
                    m = j;
            if (hm_vt[i].bytes > hm_vt[idx[m]].bytes)
                idx[m] = i;
        }
    }
    for (int a = 0; a < k; a++)
        for (int c = a + 1; c < k; c++)
            if (hm_vt[idx[c]].bytes > hm_vt[idx[a]].bytes) {
                int t = idx[a];
                idx[a] = idx[c];
                idx[c] = t;
            }
    len = sceClibSnprintf(b, sizeof(b), "[heapmap] by vtable (offset KB/count):");
    for (int a = 0; a < k && len < (int)sizeof(b) - 32; a++)
        len += sceClibSnprintf(b + len, sizeof(b) - len, " v%x %u/%u", (unsigned)(hm_vt[idx[a]].vt - so_mod.text_base),
                               hm_vt[idx[a]].bytes >> 10, hm_vt[idx[a]].n);
    sceClibPrintf("%s%s\n", b, vt_other ? " (table full, rest uncounted)" : "");
}
#endif /* !WARBAND_RELEASE */

/* [load]: scene load times, one line each.
 *   mission: from the last swap before Mission::setup_battle_scene to the first swap after it
 *            (the whole load runs inside that one game frame); setup = setup_battle_scene alone,
 *            before = the same frame's work ahead of it, first frame = after it until the swap.
 *   map after a mission: from the last swap before Map_window::activate to the first swap after.
 * Stamps are written on the game thread, the line is printed by the presenting thread (perf_tick). */
static volatile SceInt64 ld_last_swap;            /* presenting thread, every swap */
static SceInt64 ld_prev, ld_s0, ld_s1, ld_m0, ld_m1;
static volatile int ld_pending;                   /* 1 mission line, 2 map line */
static int ld_mission_seen;                       /* a mission since the last map activate */
static char ld_scene[48];
static int ld_site = -1;
const char *vis_mission_site_id(const void *mission, int *idx); /* visitors.c */
/* shadowauto.c: per-mission character shadows (mission start / end) */
void shadowauto_mission_start(void *mission);
void shadowauto_mission_end(const char *why);

static void load_swap(SceInt64 now) {
    int p = ld_pending;
    if (p) {
        __sync_synchronize();
        if (p == 1)
            lp_swap(); /* [loadprof] window closes (its block follows on the game thread) */
        if (p == 1)
            sceClibPrintf("[load] mission %s (site %d) took %u ms (setup %u ms, before %u ms, first frame +%u ms)\n",
                          ld_scene, ld_site, (unsigned)((now - ld_prev) / 1000), (unsigned)((ld_s1 - ld_s0) / 1000),
                          (unsigned)((ld_s0 - ld_prev) / 1000), (unsigned)((now - ld_s1) / 1000));
        else
            sceClibPrintf("[load] map after mission took %u ms (activate %u ms, before %u ms, first frame +%u ms)\n",
                          (unsigned)((now - ld_prev) / 1000), (unsigned)((ld_m1 - ld_m0) / 1000),
                          (unsigned)((ld_m0 - ld_prev) / 1000), (unsigned)((now - ld_m1) / 1000));
        ld_pending = 0;
    }
    ld_last_swap = now;
}

/* Map_window::activate (0x31daec): the world map comes up (after loading a save, after a battle,
 * after a town menu). */
void warband_mission_release_arm(const char *where); /* early clear, below */
static uint64_t (*map_act_orig)(void *w);
static uint64_t map_act_hook(void *w) {
    SceInt64 prev = ld_last_swap, m0 = sceKernelGetProcessTimeWide();
    shadowauto_mission_end("map");
    memgov_left_mission("map");
    warband_mission_release_arm("map"); /* early clear, 30 map frames later */
    uint64_t r = map_act_orig(w);
    warband_mem_scene("map", NULL);
    if (ld_mission_seen && !ld_pending && prev) {
        ld_prev = prev;
        ld_m0 = m0;
        ld_m1 = sceKernelGetProcessTimeWide();
        __sync_synchronize();
        ld_pending = 2;
    }
    ld_mission_seen = 0;
    return r;
}
/* Menu_window (0x290b2c activate, 0x291fa8 check): a game menu after a mission (town or castle menu
 * after the streets, battle results). The mission's memory used to stay until the world map came back:
 * late in a session the town menu after the streets had no room for its text. Now the menu counts as
 * leaving the mission: the lazy re-evict, the buffer release and the early clear run there too (30 menu
 * frames later, skipped if a new mission's setup starts first). A menu opened from the map changes
 * nothing (no mission in memory). Off: nomenuleave. */
extern volatile int memgov_in_mission;
void warband_mission_release_poll(void);
static int menu_leave_on = -1;
static void (*menu_act_orig)(void *w);
static void (*menu_chk_orig)(void *w, float dt);
static void menu_act_hook(void *w) {
    menu_act_orig(w);
    if (menu_leave_on < 0)
        menu_leave_on = !port_flag("nomenuleave");
    if (menu_leave_on && memgov_in_mission) {
        sceClibPrintf("[mem] game menu after a mission: leaving the mission now, not at the map\n");
        memgov_left_mission("game menu");
        warband_mission_release_arm("menu");
    }
}
static void menu_chk_hook(void *w, float dt) {
    warband_mission_release_poll();
    menu_chk_orig(w, dt);
}
/* early clear state (see warband_mission_release_poll) */
static void **cur_mission_p;
static int mr_armed, mr_frames, mr_on = -1, mr_menu_on = 1, mr_map_on = 1;
static const char *mr_where;
static int setup_scene_hook(void *mission) {
    SceInt64 ld_p = ld_last_swap, ld_t0 = sceKernelGetProcessTimeWide();
    mr_armed = 0; /* the setup's own clear_all does it now */
    lp_setup_begin(mission); /* [loadprof] window opens */
    int lp_t = lp_enter(LPB_PORT_PRE);
    shadowauto_mission_end("next mission");
    port_in_setup++;
    savefast_wait("mission setup", 0); /* the background save's RAM is back before the mission */
    memgov_setup_begin(mission); /* mission pointer for G1 / terrain prediction */
    struct mallinfo mi = mallinfo();
    size_t h0 = mi.uordblks, s0 = spill_used;
    mission_note("setup_battle_scene start", h0, s0);
    warband_mem_scene("mission setup start", NULL);
    lazymesh_log_stats("mission");
    lod_log_stats();
    agent_mem_line("before this setup");
    lp_leave(lp_t);
    warband_qc_begin(); /* small-block cache for this setup (game thread) */
    lp_t = lp_enter(LPB_SBS);
    int r = setup_scene_orig(mission);
    lp_leave(lp_t);
    lp_t = lp_enter(LPB_PORT_POST);
    warband_qc_end();   /* every kept chunk back to newlib before the [mem]/[gov] lines */
    lazymesh_pf_end();  /* prefetch stops, unused buffers freed, hot list saved */
    enghot_setup_end(); /* enghot.c: add_flora noise table freed, [enghot] line */
    mission_note("setup_battle_scene done", h0, s0);
    warband_mem_scene("mission setup done", mission);
    agent_mem_line("setup_battle_scene");
    lazymesh_log_stats("setup done");
    reserve_check("setup done");
    memgov_setup_done(mission); /* [gov] done line: predicted vs actual need */
    port_in_setup--;
    shadowauto_mission_start(mission);
    lp_leave(lp_t);
    lp_setup_end(!ld_pending && ld_p); /* before ld_pending: the swap may come at once */
    if (!ld_pending && ld_p) {
        int idx = -1;
        const char *id = vis_mission_site_id(mission, &idx);
        unsigned k = 0;
        for (; id && k < sizeof(ld_scene) - 1 && id[k] > ' ' && id[k] < 127; k++)
            ld_scene[k] = id[k];
        if (!k)
            k = (unsigned)sceClibSnprintf(ld_scene, sizeof(ld_scene), "?");
        ld_scene[k] = 0;
        ld_site = idx;
        ld_prev = ld_p;
        ld_s0 = ld_t0;
        ld_s1 = sceKernelGetProcessTimeWide();
        __sync_synchronize();
        ld_pending = 1;
    }
    ld_mission_seen = 1;
    return r;
}

static int clear_all_hook(void *mission, int b) {
    int lp_h = lp_enter(LPB_CLRHOOK); /* [loadprof] (only inside the load window) */
    struct mallinfo mi = mallinfo();
    size_t h0 = mi.uordblks, s0 = spill_used;
    /* clear_all also runs inside setup_battle_scene (before the new scene is built): not an end there */
    if (!port_in_setup)
        shadowauto_mission_end("clear_all");
    int lp_t = lp_enter(LPB_MCLEAR);
    int r = clear_all_orig(mission, b);
    lp_leave(lp_t);
    mission_note(b & 0xff ? "clear_all(1) done" : "clear_all(0) done", h0, s0);
    /* G1: inside setup_battle_scene the old scene is gone and the new one not built yet */
    if (port_in_setup) {
        lp_t = lp_enter(LPB_G1);
        memgov_g1(mission);
        lp_leave(lp_t);
    }
    lend_mission_line("at clear_all"); /* blocks lent in the last mission should be back */
    warband_mem_scene("mission cleared", NULL);
    lp_leave(lp_h);
    return r;
}

static int end_game_hook(void *game) {
    struct mallinfo mi = mallinfo();
    size_t h0 = mi.uordblks, s0 = spill_used;
    shadowauto_mission_end("end_active_game");
    memgov_left_mission("end_active_game");
    int r = end_game_orig(game);
    mission_note("end_active_game done", h0, s0);
    warband_mem_scene("game ended", NULL);
    return r;
}

/* Early clear: a finished mission's scene is freed on the world map or the main menu, not only at the
 * next setup_battle_scene. Measured: after one Custom Battle the main menu held 54 MB more than after
 * boot, and Mission::clear_all at the next setup freed 40.8 MB of it; in a campaign the map after a
 * field battle ran at 248-250 MB instead of 215, the next setup's clear_all freeing 29 MB there.
 * Loading a campaign after Custom Battles kept the dead battle scene for the whole campaign session.
 * Mission::clear_all(0) is what the Mission constructor and setup_battle_scene run first, so a cleared
 * Mission is the one a fresh boot has on the map, and the next setup's clear_all would reset the same
 * fields anyway. Not at activate(): the Custom Battle end operation deletes the game and activates the
 * main menu from inside Mission::tick (Operation::run 0x17fdac..0x17fde4, the script still running), and
 * change_screen_map can do the same for the map. So activate() only arms it and the clear runs on the
 * 30th check() of the map or the main menu after that (game thread; the mission's stack frames and its
 * last frames on the GL thread are long gone), only when cur_mission still holds a scene and no setup is
 * running. Nothing outside a mission reads the old mission: get_player_agent_kill_count (op 1701) is used
 * only by menu_custom_battle_end and game_get_statistics_line, both before the main menu.
 * Off: ux0:data/warband/noearlyclear (dev builds; also noearlyclear_menu / noearlyclear_map). */
/* measurement (NOT freed): the Mission's agent and missile arenas keep their peak size
 * after clear_all (it only marks the slots free). rglStable_vector<Agent> at Mission+4: chunk table at
 * +0x14/+0x18, each chunk a new[] with its element count at [chunk-4], 0x5eb0 bytes per Agent
 * (~rglStable_vector 0x265e80); missiles at Mission+0x38, chunk table +0x4c/+0x50, 0x2108 bytes each
 * (~Mission 0x265dc0). Releasing the agent arena through the engine's own ~rglStable_vector<Agent> was
 * dropped: Mission's rglProximity_map_point<Agent*> (+0x56608) is set up once in Mission::Mission
 * (init 0x265180), never cleared by clear_all, and loses an agent's entry only when the same Agent
 * object is started again (Agent::start_up 0x6ee84 relocate_object through the agent's own locator);
 * entries of agents the next mission does not reuse stay in the cells, and begin_search callers
 * (do_ai_movement, fix_movement_flags_for_allies_nearby, check_attack_clsn, handle_kick_land) would then
 * read freed Agents. */
static void arena_sum(const uint8_t *v, uint32_t stride, unsigned *slots, unsigned *chunks, unsigned *kb) {
    uint8_t *const *b = *(uint8_t *const *const *)(v + 0x14), *const *e = *(uint8_t *const *const *)(v + 0x18);
    *slots = *chunks = *kb = 0;
    if (!b || e < b || e - b > 4096 || ((uintptr_t)b & 3))
        return;
    uint64_t by = 0;
    for (; b < e; b++) {
        const uint8_t *c = *b;
        if (!c || ((uintptr_t)c & 3))
            continue;
        uint32_t n = *(const uint32_t *)(c - 4);
        if (n > 4096)
            continue;
        *slots += n;
        (*chunks)++;
        by += (uint64_t)n * stride;
    }
    *kb = (unsigned)(by >> 10);
}
static void mission_arena_line(const uint8_t *m, const char *where) {
    unsigned as, ac, ak, ms, mc, mk;
    arena_sum(m + 4, 0x5eb0, &as, &ac, &ak);
    arena_sum(m + 0x38, 0x2108, &ms, &mc, &mk);
    sceClibPrintf("[mem] mission arenas after the early clear (%s, kept): agents %u slots in %u chunks = %u KB, missiles "
                  "%u slots in %u chunks = %u KB\n",
                  where, as, ac, ak, ms, mc, mk);
}

void warband_mission_release_arm(const char *where) {
    mr_armed = 1;
    mr_frames = 0;
    mr_where = where;
}

void warband_mission_release_poll(void) {
    if (!mr_armed)
        return;
    if (port_in_setup) {
        mr_armed = 0;
        return;
    }
    if (++mr_frames < 30)
        return;
    mr_armed = 0;
    if (mr_on < 0) {
        mr_on = !port_flag("noearlyclear");
        mr_menu_on = !port_flag("noearlyclear_menu");
        mr_map_on = !port_flag("noearlyclear_map");
    }
    if (!mr_on || !cur_mission_p || !clear_all_orig)
        return;
    if ((mr_where[1] == 'e' && !mr_menu_on) || (mr_where[1] == 'a' && !mr_map_on))
        return;
    void *m = *cur_mission_p;
    if (!m || !*(void **)m) {
        memgov_g2(mr_where); /* no scene left to free; the reloads of the mission can go */
        return;
    }
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    struct mallinfo mi = mallinfo();
    size_t h0 = mi.uordblks;
    clear_all_hook(m, 0);
    mi = mallinfo();
    sceClibPrintf("[mem] early clear (%s): old mission scene freed, heap %u -> %u KB in %u ms\n", mr_where,
                  (unsigned)(h0 >> 10), (unsigned)(mi.uordblks >> 10),
                  (unsigned)((sceKernelGetProcessTimeWide() - t0) / 1000));
    mission_arena_line((const uint8_t *)m, mr_where);
    memgov_g2(mr_where); /* G2 (memgov.c): lazy meshes reloaded in the mission, after the scene is gone */
}

void warband_mission_patch(void) {
    static const uint32_t sx[2] = { 0xE92D4FF0, 0xED2D8B0A }; /* push {r4-fp,lr}; vpush {d8-d12} */
    static const uint32_t cx[2] = { 0xE92D4FF0, 0xED2D8B04 }; /* push {r4-fp,lr}; vpush {d8-d9} */
    static const uint32_t ex[2] = { 0xE92D4FF0, 0xE24DD00C }; /* push {r4-fp,lr}; sub sp,sp,#12 */
    uintptr_t s = so_symbol(&so_mod, "_ZN7Mission18setup_battle_sceneEv"); /* 0xd6e20 */
    uintptr_t c = so_symbol(&so_mod, "_ZN7Mission9clear_allEb");          /* 0xdbcb4 */
    uintptr_t e = so_symbol(&so_mod, "_ZN4Game15end_active_gameEv");      /* 0x1af1c8 */
    cur_mission_p = (void **)so_symbol(&so_mod, "cur_mission");             /* 0x7b9440, set by Application() */
    setup_scene_orig = (void *)(s ? make_trampoline(s, (uintptr_t)&setup_scene_hook, sx) : 0);
    {
        static const uint32_t ax[2] = { 0xE92D4FF0, 0xED2D8B04 }; /* push {r4-fp,lr}; vpush {d8-d9} (0xf2064) */
        uintptr_t a = so_symbol(&so_mod, "_ZN7Mission27add_troop_or_horse_to_sceneEP8rglSceneiiRK15rglMatrix_frameRKiS6_PP12rglMeta_meshiiPi");
        add_troop_orig = (void *)(a ? make_trampoline(a, (uintptr_t)&add_troop_hook, ax) : 0);
        sceClibPrintf("[mission] add_troop_or_horse_to_scene probe %s\n", add_troop_orig ? "on" : "OFF");
    }
    {
        static const uint32_t mx[2] = { 0xE92D4FF0, 0xED2D8B04 }; /* push {r4-fp,lr}; vpush {d8-d9} (0x31daec) */
        uintptr_t m = so_symbol(&so_mod, "_ZN10Map_window8activateEv");
        if (!m)
            m = so_mod.text_base + 0x31daec;
        map_act_orig = (void *)(m ? make_trampoline(m, (uintptr_t)&map_act_hook, mx) : 0);
        sceClibPrintf("[mem] scene line probes: map %s\n", map_act_orig ? "on" : "OFF");
    }
    {
        static const uint32_t ax[2] = { 0xE92D4FF0, 0xED2D8B06 }; /* push {r4-fp,lr}; vpush {d8-d10} (0x290b2c) */
        static const uint32_t kx[2] = { 0xE92D47F0, 0xE24DD010 }; /* push {r4-sl,lr}; sub sp,sp,#16 (0x291fa8) */
        uintptr_t a = so_symbol(&so_mod, "_ZN11Menu_window8activateEv");
        uintptr_t k = so_symbol(&so_mod, "_ZN11Menu_window5checkEf");
        menu_act_orig = (void *)(a ? make_trampoline(a, (uintptr_t)&menu_act_hook, ax) : 0);
        menu_chk_orig = (void *)(k ? make_trampoline(k, (uintptr_t)&menu_chk_hook, kx) : 0);
        sceClibPrintf("[mem] game menu leaves the mission: activate %s, check %s\n", menu_act_orig ? "on" : "OFF",
                      menu_chk_orig ? "on" : "OFF");
    }
    clear_all_orig = (void *)(c ? make_trampoline(c, (uintptr_t)&clear_all_hook, cx) : 0);
    end_game_orig = (void *)(e ? make_trampoline(e, (uintptr_t)&end_game_hook, ex) : 0);
    sceClibPrintf("[mission] probes: setup_battle_scene %s, clear_all %s, end_active_game %s\n",
                  setup_scene_orig ? "on" : "OFF", clear_all_orig ? "on" : "OFF", end_game_orig ? "on" : "OFF");
}
