/*
 * glslpack.c - the engine's GLSL sources from one file.
 *
 * rglOpenGL_effect::load_glsl_from_file(path) opens each vs_/fs_*.glsl of
 * patch/GLShadersOptimized (520 entries) with an ifstream and returns a new[]
 * copy that the engine never frees. On the card each of the ~460 lookups costs
 * tens of milliseconds (an early boot log: 22 s for the shader phase).
 *
 * ux0:data/warband/glslpack.bin (extras/scripts/make_glslpack.py) holds the same
 * files byte for byte. It is read once; the hook returns pointers into it. The
 * pack stays allocated: the engine keeps the returned pointers like before (it
 * leaked its copies), so memory use does not grow. A name the pack lacks, or no
 * pack at all, goes to the original function.
 */
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <psp2/kernel/clib.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <so_util/so_util.h>

extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);

#define PACK_PATH "ux0:data/warband/glslpack.bin"
#define PACK_MAX 1024

static char *(*load_orig)(void *self, const char *path);
static struct { const char *name; char *text; } pack[PACK_MAX];
static int pack_n, pack_state; /* 0 not loaded, 1 loaded, 2 unusable */
static unsigned hits, misses;

/* The whole pack in a malloc'd buffer (NULL: missing or unreadable); *size gets its length. */
char *glslpack_read(int *size) {
    SceUID fd = sceIoOpen(PACK_PATH, SCE_O_RDONLY, 0);
    if (fd < 0)
        return NULL;
    SceIoStat st;
    char *buf = NULL;
    if (sceIoGetstatByFd(fd, &st) >= 0 && st.st_size > 12 && st.st_size < 16 * 1024 * 1024)
        buf = malloc((size_t)st.st_size);
    int n = buf ? sceIoRead(fd, buf, (SceSize)st.st_size) : -1;
    sceIoClose(fd);
    if (n != (int)st.st_size || memcmp(buf, "GLPK", 4)) {
        free(buf);
        return NULL;
    }
    *size = n;
    return buf;
}

/* Walks a pack read by glslpack_read, in place: names get their NUL, cb gets each entry (text is
 * NUL-terminated at text[len]). 0 ok, -1 damaged. Shared with the installer's shader precompile
 * (install/shprecomp.c), so it compiles the very bytes the engine gets. */
int glslpack_parse(char *buf, int n, void (*cb)(void *arg, const char *name, char *text, uint32_t len), void *arg) {
    uint32_t ver, count;
    memcpy(&ver, buf + 4, 4);
    memcpy(&count, buf + 8, 4);
    char *p = buf + 12, *end = buf + n;
    if (ver != 1)
        return -1;
    for (uint32_t i = 0; i < count; i++) {
        uint16_t nl;
        uint32_t tl;
        if (p + 2 > end) return -1;
        memcpy(&nl, p, 2);
        p += 2;
        if (p + nl + 4 > end) return -1;
        char *name = p;
        p += nl;
        memcpy(&tl, p, 4);
        *p = 0; /* terminate the name over the length field (already read) */
        p += 4;
        if (p + tl + 1 > end || p[tl] != 0) return -1;
        cb(arg, name, p, tl);
        p += tl + 1;
    }
    return 0;
}

static void pack_add(void *arg, const char *name, char *text, uint32_t len) {
    (void)arg;
    (void)len;
    if (pack_n < PACK_MAX) {
        pack[pack_n].name = name;
        pack[pack_n].text = text;
        pack_n++;
    }
}

static void pack_load(void) {
    pack_state = 2;
    int n = 0;
    char *buf = glslpack_read(&n);
    if (!buf)
        return;
    if (glslpack_parse(buf, n, pack_add, NULL) < 0) {
        sceClibPrintf("[glsl] pack unreadable, using files\n");
        pack_n = 0;
        free(buf);
        return;
    }
    pack_state = 1;
    sceClibPrintf("[glsl] pack: %d files, %d KB\n", pack_n, n / 1024);
}

static char *load_hook(void *self, const char *path) {
    if (!pack_state)
        pack_load();
    if (pack_state == 1 && path) {
        const char *b = path, *s;
        for (s = path; *s; s++)
            if (*s == '/' || *s == '\\')
                b = s + 1;
        for (int i = 0; i < pack_n; i++)
            if (!strcasecmp(pack[i].name, b)) {
                hits++;
                return pack[i].text;
            }
    }
    misses++;
    if (misses <= 8)
        sceClibPrintf("[glsl] not in pack: %s\n", path ? path : "(null)");
    return load_orig(self, path);
}

void glslpack_report(void) {
    sceClibPrintf("[glsl] pack hits=%u misses=%u\n", hits, misses);
}

void glslpack_patch(void) {
    static const uint32_t ex[2] = { 0xE92D48F0, 0xE24DDE11 }; /* push {r4-r7,fp,lr}; sub sp, sp, #0x110 */
    uintptr_t fn = (uintptr_t)so_symbol(&so_mod, "_ZN16rglOpenGL_effect19load_glsl_from_fileEPKc");
    load_orig = (void *)(fn ? make_trampoline(fn, (uintptr_t)&load_hook, ex) : 0);
    sceClibPrintf("[glsl] load_glsl_from_file hook %s\n", load_orig ? "on" : "off");
}
