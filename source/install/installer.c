/* installer.c - first-run installer: decision, input search, checks, the two lanes of steps,
 * the music phase and the screens. See installer.h. */
#include "installer.h"
#include "inststamp.h"
#include <sha1/sha1.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <malloc.h>
#include <pthread.h>
#include <psp2/ctrl.h>
#include <psp2/power.h>
#include <psp2/apputil.h>
#include <psp2/system_param.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/clib.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/dirent.h>
#include <psp2/io/stat.h>
#include <psp2/io/devctl.h>

#include "instui.h"
#include "inst.h"
#include "obbman.h"
#include "obb_check_place.h"
#include "obbzip.h"
#include "so_libs.h"
#include "static_vpk_files.h"
#include "glslpack.h"
#include "vtex.h"
#include "texpack.h"
#include "hgpack.h"
#include "vsnd.h"
#include "sndpack.h"
#include "vmus.h"
#include "vorbfast.h"
#include "shprecomp.h"
#include "bootcuts.h"

#ifndef DATA_PATH
#define DATA_PATH "ux0:data/warband/"
#endif
#define DD DATA_PATH
#define META "app0:install/"
#define STAMP DD "install.ok"
#define RUNMARK DD "install.run"
#define ASKMARK DD "install.ask" /* the delete question is still to come: "<APK path>\n<zip path>\n" */
#define FIRST_RUN_MB 200u /* the first game run: meshcache ~152 MB, shader cache, vtext */

#define LOG(...) sceClibPrintf("[inst] " __VA_ARGS__)

extern volatile int port_quit_requested;
extern volatile uint32_t fndk_injected_buttons; /* press.req (main.c remote thread) */

/* ---------------------------------------------------------------------------------------------- */
/* text                                                                                           */
enum {
    T_TITLE, T_SUB, T_SUB_MUSIC, T_CHECKING,
    L_OBB, L_SO, L_GLYPH, L_GLSL, L_VTEX, L_TEXPACK, L_HGPACK, L_VSND, L_SNDPACK, L_TITLE, L_MUSIC, L_UNZIP,
    T_WAIT, T_DONE_STEP, T_SKIP_STEP, T_ELAPSED, T_LEFT, T_MUSIC_HINT, T_MUSIC_SKIPPED,
    E_APK_MISSING, E_APK_MISSING_B, E_APK_MOD, E_APK_MOD_B, E_APK_VER, E_APK_VER_B, E_APK_BAD, E_APK_BAD_B,
    E_OBB_MISSING, E_OBB_MISSING_B, E_OBB_ZIP_B, E_OBB_BAD, E_OBB_BAD_B, E_OBB_VER_B,
    E_SPACE, E_SPACE_B, E_BATT, E_BATT_B, E_FAIL, E_FAIL_B, E_VERIFY_B, E_META, E_META_B,
    E_SHACCCG, E_SHACCCG_B,
    K_RETRY_QUIT, K_CONT_QUIT, K_DEL_KEEP, Q_APK, Q_APK_B, Q_ZIP, Q_BOTH, Q_BOTH_B, T_DONE, T_DONE_B,
    L_SHADERS, T_SUB_SHADERS, T_SUB_MUSIC_SH, T_SHADER_HINT, T_PREP_HINT, T_N
};
static const char *const txt_en[T_N] = {
    "Mount & Blade: Warband - first start",
    "Preparing the game files from your APK and OBB files. This is done only once.",
    "Converting the music. This is done only once.",
    "Checking the files...",
    "Checking the OBB files", "Engine from the APK", "Button pictures", "Shader pack", "Textures",
    "Texture pack", "Sky and plant pack", "Sound effects", "Sound pack", "Menu music", "Music",
    "OBB files from the zip",
    "waiting", "done", "skipped", "Elapsed %s", "about %s left",
    "Press O (Circle) to skip: the game starts now and the rest of the music is converted at the next start.",
    "Music skipped: missing tracks stay silent until they are converted.",
    "APK not found",
    "The game needs your Mount & Blade: Warband 1.071 APK (Android, any file name ending in .apk) and the two OBB files or com.taleworlds.mbwarband.zip. Copy them to ux0:data/warband/install/.",
    "This APK is modified",
    "It has no armeabi-v7a libraries, only a patched engine (APKVISION). Use the original Mount & Blade: Warband 1.071 APK.",
    "Wrong APK version",
    "Only Mount & Blade: Warband 1.071 works with this port.",
    "The APK is damaged",
    "It is not a complete APK file. Copy it again.",
    "OBB files not found",
    "The game needs main.40.com.taleworlds.mbwarband.obb and patch.60.com.taleworlds.mbwarband.obb. Copy the two files, or com.taleworlds.mbwarband.zip without unzipping it, to ux0:data/warband/install/. Leave the OBB files as they are: the game reads them directly.",
    "The zip with the OBB files cannot be unpacked here: it is encrypted, incompletely downloaded, damaged or from another game version. Unzip it on a PC and copy the two .obb files.",
    "OBB file not usable",
    "The OBB is incomplete or modified. Copy the original file again.",
    "This OBB is from another game version. Only version 1.071 (main.40, patch.60) works.",
    "Not enough free space",
    "Needed on ux0: %u MB, free: %u MB.",
    "Battery low (%d%%)",
    "Connect the charger. The installation takes a few minutes.",
    "Installation failed",
    "Step: %s\n%s",
    "Files with a wrong size after the installation: %u (first: %s)",
    "VPK files missing",
    "app0:install/ is incomplete (%s). Reinstall the VPK.",
    "libshacccg.suprx is not installed",
    "The game compiles its shaders with it and does not start without it. Put it in ur0:data/ (ShaRKBR33D installs it quickly), then start the game again.",
    "X: try again    O: quit",
    "X: continue anyway    O: quit",
    "X: delete    O: keep",
    "Delete the APK?",
    "The game does not need %s any more (%u MB).",
    "Delete the zip file?",
    "Delete the APK and the zip file?",
    "The game does not need %s (%u MB) and %s (%u MB) any more.",
    "Done",
    "The first game start takes a few minutes.",
    "Shaders",
    "Preparing the shaders. This is done only once.",
    "Converting the music and preparing the shaders. This is done only once.",
    "Press O (Circle) to skip: the game starts now, its first start is slower and the rest is prepared at the next start.",
    "Press O (Circle) to skip: the game starts now, its first start is slower and the rest is done at the next start.",
};
static const char *const txt_tr[T_N] = {
    "Mount & Blade: Warband - ilk açılış",
    "Oyun dosyaları APK ve OBB dosyalarınızdan hazırlanıyor. Bu yalnız bir kez yapılır.",
    "Müzik dönüştürülüyor. Bu yalnız bir kez yapılır.",
    "Dosyalar denetleniyor...",
    "OBB dosyaları denetleniyor", "APK'dan oyun motoru", "Tuş resimleri", "Gölgelendirici paketi", "Dokular",
    "Doku paketi", "Gök ve bitki paketi", "Ses efektleri", "Ses paketi", "Menü müziği", "Müzik",
    "Zip'ten OBB dosyaları",
    "bekliyor", "bitti", "atlandı", "Geçen %s", "kalan yaklaşık %s",
    "Atlamak için O (Daire) tuşuna basın: oyun hemen başlar, kalan müzik sonraki açılışta dönüştürülür.",
    "Müzik atlandı: dönüştürülmemiş parçalar o zamana kadar sessiz.",
    "APK bulunamadı",
    "Oyun için Mount & Blade: Warband 1.071 APK dosyanız (Android, adı .apk ile bitsin) ve iki OBB dosyası ya da com.taleworlds.mbwarband.zip gerekir. Bunları ux0:data/warband/install/ klasörüne kopyalayın.",
    "Bu APK değiştirilmiş",
    "İçinde armeabi-v7a kütüphaneleri yok, yalnız yamalı bir motor var (APKVISION). Özgün Mount & Blade: Warband 1.071 APK dosyasını kullanın.",
    "APK sürümü yanlış",
    "Bu port yalnız Mount & Blade: Warband 1.071 ile çalışır.",
    "APK bozuk",
    "Dosya eksik ya da APK değil. Yeniden kopyalayın.",
    "OBB dosyaları bulunamadı",
    "Oyun için main.40.com.taleworlds.mbwarband.obb ve patch.60.com.taleworlds.mbwarband.obb gerekir. Bu iki dosyayı ya da com.taleworlds.mbwarband.zip dosyasını (açmadan) ux0:data/warband/install/ klasörüne kopyalayın. OBB dosyalarını olduğu gibi bırakın, oyun bunları doğrudan okur.",
    "OBB dosyalarının olduğu zip burada açılamıyor: şifreli, yarım inmiş, bozuk ya da başka bir oyun sürümüne ait. Zip'i bilgisayarda açıp iki .obb dosyasını kopyalayın.",
    "OBB dosyası kullanılamıyor",
    "OBB eksik kopyalanmış ya da değiştirilmiş. Özgün dosyayı yeniden kopyalayın.",
    "Bu OBB başka bir oyun sürümüne ait. Yalnız 1.071 (main.40, patch.60) çalışır.",
    "Yeterli boş yer yok",
    "ux0: üzerinde gereken: %u MB, boş: %u MB.",
    "Pil zayıf (%%%d)",
    "Şarj aletini takın. Kurulum birkaç dakika sürer.",
    "Kurulum başarısız",
    "Adım: %s\n%s",
    "Kurulumdan sonra boyutu yanlış dosya: %u (ilki: %s)",
    "VPK dosyaları eksik",
    "app0:install/ eksik (%s). VPK'yı yeniden kurun.",
    "libshacccg.suprx kurulu değil",
    "Oyun gölgelendiricilerini bununla derler, bu dosya olmadan açılmaz. Dosyayı ur0:data/ klasörüne koyun (ShaRKBR33D hızlıca kurar), sonra oyunu yeniden açın.",
    "X: yeniden dene    O: çık",
    "X: yine de devam et    O: çık",
    "X: sil    O: kalsın",
    "APK silinsin mi?",
    "Oyunun %s dosyasına artık ihtiyacı yok (%u MB).",
    "Zip dosyası silinsin mi?",
    "APK ve zip dosyası silinsin mi?",
    "Oyunun %s (%u MB) ve %s (%u MB) dosyalarına artık ihtiyacı yok.",
    "Bitti",
    "Oyunun ilk açılışı birkaç dakika sürer.",
    "Gölgelendiriciler",
    "Gölgelendiriciler hazırlanıyor. Bu yalnız bir kez yapılır.",
    "Müzik dönüştürülüyor ve gölgelendiriciler hazırlanıyor. Bu yalnız bir kez yapılır.",
    "Atlamak için O (Daire) tuşuna basın: oyun hemen başlar, ilk açılışı daha yavaş olur, kalanı sonraki açılışta hazırlanır.",
    "Atlamak için O (Daire) tuşuna basın: oyun hemen başlar, ilk açılışı daha yavaş olur, kalanı sonraki açılışta yapılır.",
};
static const char *const *txt = txt_en;
#define T(i) (txt[(i)])

static void pick_language(void) {
    char b[8] = { 0 };
    SceUID fd = sceIoOpen(DD "language.txt", SCE_O_RDONLY, 0);
    if (fd >= 0) {
        sceIoRead(fd, b, sizeof(b) - 1);
        sceIoClose(fd);
        if (!strncmp(b, "tr", 2)) { txt = txt_tr; return; }
        if (!strncmp(b, "en", 2)) { txt = txt_en; return; }
    }
    SceAppUtilInitParam ip;
    SceAppUtilBootParam bp;
    memset(&ip, 0, sizeof(ip));
    memset(&bp, 0, sizeof(bp));
    sceAppUtilInit(&ip, &bp); /* soloader_init_all calls it again later (harmless) */
    int lang = -1;
    if (sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_LANG, &lang) >= 0 && lang == SCE_SYSTEM_PARAM_LANG_TURKISH)
        txt = txt_tr;
}

/* ---------------------------------------------------------------------------------------------- */
/* small helpers                                                                                  */
static int64_t file_size(const char *p) {
    SceIoStat st;
    if (sceIoGetstat(p, &st) < 0 || SCE_S_ISDIR(st.st_mode))
        return -1;
    return st.st_size;
}

static void sha1_hex_buf(const void *data, size_t n, char hex[41]) {
    static const char hx[] = "0123456789abcdef";
    uint8_t h[20];
    SHA1_CTX c;
    sha1_init(&c);
    sha1_update(&c, (const uint8_t *)data, n);
    sha1_final(&c, h);
    for (int i = 0; i < 20; i++) {
        hex[i * 2] = hx[h[i] >> 4];
        hex[i * 2 + 1] = hx[h[i] & 15];
    }
    hex[40] = 0;
}

/* SHA-1 of a file as 40 lowercase hex characters, streamed in small blocks (the two libraries
 * are 4 MB + 1 MB and the installer heap should stay small). 0 ok, -1 open/read error. */
static int file_sha1_hex(const char *path, char hex[41]) {
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0)
        return -1;
    uint8_t buf[16384];
    uint8_t h[20];
    SHA1_CTX c;
    sha1_init(&c);
    for (;;) {
        int r = sceIoRead(fd, buf, sizeof(buf));
        if (r < 0) {
            sceIoClose(fd);
            return -1;
        }
        if (r == 0)
            break;
        sha1_update(&c, buf, (size_t)r);
    }
    sceIoClose(fd);
    sha1_final(&c, h);
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 20; i++) {
        hex[i * 2] = hx[h[i] >> 4];
        hex[i * 2 + 1] = hx[h[i] & 15];
    }
    hex[40] = 0;
    return 0;
}

static uint64_t now_us(void) { return sceKernelGetProcessTimeWide(); }

static void fmt_time(char *b, size_t n, uint32_t s) {
    snprintf(b, n, "%u:%02u", s / 60, s % 60);
}

static int write_text(const char *path, const char *s) {
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    SceUID fd = sceIoOpen(tmp, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0)
        return -1;
    int n = (int)strlen(s), w = sceIoWrite(fd, s, n);
    sceIoClose(fd);
    if (w != n) {
        sceIoRemove(tmp);
        return -1;
    }
    sceIoRemove(path); /* sceIoRename does not replace */
    return sceIoRename(tmp, path) < 0 ? -1 : 0;
}

/* buttons newly pressed since the last call (pad and press.req) */
static uint32_t pad_prev;
static uint32_t pad_now(void) {
    SceCtrlData c;
    memset(&c, 0, sizeof(c));
    sceCtrlPeekBufferPositive(0, &c, 1);
    return c.buttons | fndk_injected_buttons;
}
static uint32_t pad_edge(void) {
    uint32_t b = pad_now(), e = b & ~pad_prev;
    pad_prev = b;
    return e;
}

/* ---------------------------------------------------------------------------------------------- */
/* expect.txt: the generated files and their sizes (extras/scripts/make_inst_expect.py)           */
enum { C_SO, C_SND, C_MUS, C_TEX, C_PACK, C_GLYPH, C_N };
static const char *const cls_name[C_N] = { "so", "snd", "mus", "tex", "pack", "glyph" };
typedef struct { uint8_t cls; uint32_t size; const char *path; } exp_row;
static exp_row *ex;
static int ex_n;
static char *ex_text;
static char ex_sha1[41]; /* SHA-1 of the expect.txt bytes as shipped (set by exp_load) */

static int exp_load(void) {
    if (ex)
        return 0;
    SceUID fd = sceIoOpen(META "expect.txt", SCE_O_RDONLY, 0);
    if (fd < 0)
        return -1;
    SceOff sz = sceIoLseek(fd, 0, SCE_SEEK_END);
    sceIoLseek(fd, 0, SCE_SEEK_SET);
    if (sz <= 0 || sz > (1 << 20) || !(ex_text = malloc((size_t)sz + 1))) {
        sceIoClose(fd);
        return -1;
    }
    int r = sceIoRead(fd, ex_text, (SceSize)sz);
    sceIoClose(fd);
    if (r != sz)
        goto bad;
    ex_text[sz] = 0;
    sha1_hex_buf(ex_text, (size_t)sz, ex_sha1); /* before strtok_r modifies the text */
    int lines = 0;
    for (char *p = ex_text; *p; p++)
        lines += *p == '\n';
    ex = calloc(lines + 1, sizeof(*ex));
    if (!ex)
        goto bad;
    char *save = NULL, *ln = strtok_r(ex_text, "\n", &save);
    if (!ln || strcmp(ln, "WBEXPECT 1"))
        goto bad;
    int end = -1;
    while ((ln = strtok_r(NULL, "\n", &save))) {
        char *c = ln, *s = strchr(c, ' ');
        if (!s)
            goto bad;
        *s++ = 0;
        if (!strcmp(c, "end")) {
            end = atoi(s);
            break;
        }
        char *p = strchr(s, ' ');
        if (!p)
            goto bad;
        *p++ = 0;
        int k = 0;
        while (k < C_N && strcmp(cls_name[k], c))
            k++;
        if (k == C_N)
            goto bad;
        ex[ex_n].cls = (uint8_t)k;
        ex[ex_n].size = (uint32_t)strtoul(s, NULL, 10);
        ex[ex_n].path = p;
        ex_n++;
    }
    if (end != ex_n || !ex_n)
        goto bad;
    return 0;
bad:
    free(ex);
    free(ex_text);
    ex = NULL;
    ex_text = NULL;
    ex_n = 0;
    ex_sha1[0] = 0;
    return -2;
}

static void exp_free(void) {
    free(ex);
    free(ex_text);
    ex = NULL;
    ex_text = NULL;
    ex_n = 0;
    ex_sha1[0] = 0;
}

/* one folder listing: names and sizes, sorted case-insensitively */
typedef struct { char *name; uint32_t size; } dent;
typedef struct { char dir[16]; dent *e; int n; char *names; } dlist;

static int dent_cmp(const void *a, const void *b) {
    return strcasecmp(((const dent *)a)->name, ((const dent *)b)->name);
}

static void dlist_load(dlist *l, const char *sub) {
    memset(l, 0, sizeof(*l));
    snprintf(l->dir, sizeof(l->dir), "%s", sub);
    char path[96];
    snprintf(path, sizeof(path), DD "%s", sub);
    SceUID d = sceIoDopen(path);
    if (d < 0)
        return;
    int cap = 512, used = 0, ncap = 512 * 48;
    l->e = malloc(cap * sizeof(dent));
    l->names = malloc(ncap);
    SceIoDirent de;
    while (l->e && l->names) {
        memset(&de, 0, sizeof(de));
        if (sceIoDread(d, &de) <= 0)
            break;
        if (SCE_S_ISDIR(de.d_stat.st_mode))
            continue;
        size_t len = strlen(de.d_name) + 1;
        if (l->n == cap || used + (int)len > ncap)
            break; /* more than any expected folder holds */
        memcpy(l->names + used, de.d_name, len);
        l->e[l->n].name = (char *)(uintptr_t)used; /* offset until the block is final */
        l->e[l->n].size = (uint32_t)de.d_stat.st_size;
        l->n++;
        used += (int)len;
    }
    sceIoDclose(d);
    for (int i = 0; i < l->n; i++)
        l->e[i].name = l->names + (uintptr_t)l->e[i].name;
    if (l->n)
        qsort(l->e, l->n, sizeof(dent), dent_cmp);
}

static void dlist_free(dlist *l) {
    free(l->e);
    free(l->names);
    memset(l, 0, sizeof(*l));
}

typedef struct {
    uint32_t n[C_N], ok[C_N];
    uint64_t need[C_N];      /* bytes of the files that are missing or have another size */
    char first_bad[C_N][64]; /* first such file per class */
} exp_state;

static void exp_scan(exp_state *s) {
    memset(s, 0, sizeof(*s));
    dlist ls[4];
    static const char *const dirs[4] = { "vsnd", "vmus", "vtex", "vglyph" };
    for (int i = 0; i < 4; i++)
        dlist_load(&ls[i], dirs[i]);
    for (int i = 0; i < ex_n; i++) {
        const exp_row *r = &ex[i];
        int64_t have = -1;
        const char *sl = strchr(r->path, '/');
        if (sl) {
            for (int k = 0; k < 4; k++) {
                size_t dl = strlen(dirs[k]);
                if ((size_t)(sl - r->path) != dl || strncasecmp(r->path, dirs[k], dl))
                    continue;
                dent key = { (char *)(sl + 1), 0 };
                dent *e = ls[k].n ? bsearch(&key, ls[k].e, ls[k].n, sizeof(dent), dent_cmp) : NULL;
                if (e)
                    have = e->size;
            }
        } else {
            char p[128];
            snprintf(p, sizeof(p), DD "%s", r->path);
            have = file_size(p);
        }
        s->n[r->cls]++;
        if (have == (int64_t)r->size)
            s->ok[r->cls]++;
        else {
            s->need[r->cls] += r->size;
            if (!s->first_bad[r->cls][0])
                snprintf(s->first_bad[r->cls], sizeof(s->first_bad[r->cls]), "%s", r->path);
        }
    }
    for (int i = 0; i < 4; i++)
        dlist_free(&ls[i]);
}

static int cls_done(const exp_state *s, int c) { return s->n[c] && s->ok[c] == s->n[c]; }
static int essential_done(const exp_state *s) {
    return cls_done(s, C_SO) && cls_done(s, C_SND) && cls_done(s, C_MUS) && cls_done(s, C_TEX);
}

static void exp_log(const char *why, const exp_state *s) {
    LOG("%s: so %u/%u, vsnd %u/%u, vmus %u/%u, vtex %u/%u, packs %u/%u, vglyph %u/%u\n", why, s->ok[C_SO],
        s->n[C_SO], s->ok[C_SND], s->n[C_SND], s->ok[C_MUS], s->n[C_MUS], s->ok[C_TEX], s->n[C_TEX], s->ok[C_PACK],
        s->n[C_PACK], s->ok[C_GLYPH], s->n[C_GLYPH]);
}

/* ---------------------------------------------------------------------------------------------- */
/* install.ok (WBINST 2; format and matching rules in inststamp.h).
 * The stamp is only trusted after checking the shipped expect.txt hash and the actual SHA-1 of
 * both libraries, so a same-size byte change in either library, or an expect.txt from another
 * VPK, sends the boot through the repair path instead of being accepted. A WBINST 1 stamp (sizes
 * only) is reported as legacy and migrated by installer_boot() after the libraries and generated
 * files have been verified. */
enum { STAMP_NONE = 0, STAMP_OK = 1, STAMP_LEGACY = 2, STAMP_MISMATCH = 3 };

/* the SHA-1 of the shipped expect.txt, loading it if needed; 0 when it cannot be loaded. */
static int expect_file_sha1(char hex[41]) {
    if (exp_load() < 0 || !ex_sha1[0])
        return 0;
    memcpy(hex, ex_sha1, 41);
    return 1;
}

static int stamp_read(int *music) {
    char b[512] = { 0 };
    SceUID fd = sceIoOpen(STAMP, SCE_O_RDONLY, 0);
    if (fd < 0)
        return STAMP_NONE;
    int n = sceIoRead(fd, b, sizeof(b) - 1);
    char extra;
    int more = n > 0 ? sceIoRead(fd, &extra, 1) : 0;
    sceIoClose(fd);
    if (n <= 0 || more != 0) {
        LOG("install.ok: %s, verifying\n", n <= 0 ? "empty or unreadable" : "too large");
        return STAMP_MISMATCH;
    }
    inst_stamp st;
    if (inst_stamp_parse(b, &st) != st.version) {
        LOG("install.ok: malformed, verifying\n");
        return STAMP_MISMATCH;
    }
    long long sizes[2] = { file_size(DD "libMBExpMobile.so"), file_size(DD "libfmodex.so") };
    char hex[2][41] = { { 0 } };
    int have_hex = file_sha1_hex(DD "libMBExpMobile.so", hex[0]) == 0 && file_sha1_hex(DD "libfmodex.so", hex[1]) == 0;
    char exp[41] = { 0 };
    int have_exp = expect_file_sha1(exp);
    const char (*sh)[41] = (const char (*)[41])hex;
    int chk = (st.version == 1 ? have_hex : have_hex && have_exp) ? inst_stamp_check(&st, exp, sizes, sh)
                                                                  : INST_STAMP_MISMATCH;
    if (chk == INST_STAMP_MISMATCH) {
        if (st.version == 1)
            LOG("install.ok: WBINST 1 sizes differ from the libraries on the card, verifying\n");
        else if (!have_hex)
            LOG("install.ok: cannot read both libraries, verifying\n");
        else if (!have_exp)
            LOG("install.ok: expect.txt missing or unreadable, verifying\n");
        else if (st.so_size[0] != sizes[0] || st.so_size[1] != sizes[1])
            LOG("install.ok: library size differs, verifying\n");
        else if (!inst_stamp_hex_eq(st.expect_sha1, exp))
            LOG("install.ok: expect.txt differs from the stamped one, verifying\n");
        else
            LOG("install.ok: library SHA-1 differs, verifying\n");
        return STAMP_MISMATCH;
    }
    *music = st.music;
    if (chk == INST_STAMP_LEGACY)
        return STAMP_LEGACY;
    return STAMP_OK;
}

static int stamp_write(int music, const char *via) {
    inst_stamp st;
    memset(&st, 0, sizeof(st));
    st.version = 2;
    st.music = music;
    snprintf(st.via, sizeof(st.via), "%s", via ? via : "none");
    if (!expect_file_sha1(st.expect_sha1)) {
        LOG("cannot hash expect.txt for install.ok\n");
        return -1;
    }
    st.so_size[0] = file_size(DD "libMBExpMobile.so");
    st.so_size[1] = file_size(DD "libfmodex.so");
    if (st.so_size[0] < 0 || st.so_size[1] < 0 || file_sha1_hex(DD "libMBExpMobile.so", st.so_sha1[0]) < 0 ||
        file_sha1_hex(DD "libfmodex.so", st.so_sha1[1]) < 0) {
        LOG("cannot hash the libraries for install.ok\n");
        return -1;
    }
    char b[256];
    if (inst_stamp_format(b, sizeof(b), &st) < 0 || write_text(STAMP, b) < 0) {
        LOG("cannot write install.ok\n");
        return -1;
    }
    LOG("install.ok written (WBINST 2, music %d, %s)\n", music, st.via);
    return 0;
}

/* ---------------------------------------------------------------------------------------------- */
/* steps                                                                                          */
typedef struct step step;
typedef int (*step_fn)(step *s, inst_ctx *c, inst_progress_fn cb);
struct step {
    const char *id;
    int lab;
    float weight; /* estimated seconds on the Vita */
    step_fn fn;
    int need_obb;
    volatile int state; /* 0 waiting, 1 running, 2 done, 3 failed, 4 skipped (no input) */
    volatile uint64_t done, total;
    int rc;
    uint32_t ms;
    char err[200];
};

static obbman M;
static int M_loaded;
static char obb_path[2][256];
static int have_obb;
static char apk_path[256];
static int apk_used; /* the libraries were written from it this run */
static int apk_find_rc = INST_E_MISSING; /* find_apk's result (why no APK is usable) */
static volatile int g_stop;  /* cancel every running step */
static volatile int g_fail = -1;

static int s_so(step *s, inst_ctx *c, inst_progress_fn cb) {
    int r = inst_so_libs(c, cb);
    if (r == INST_OK)
        apk_used = 1;
    return r;
    (void)s;
}
static int s_glyph(step *s, inst_ctx *c, inst_progress_fn cb) { (void)s; return inst_static_vpk_files(c, cb); }
static int s_glsl(step *s, inst_ctx *c, inst_progress_fn cb) { (void)s; return inst_glslpack(c, cb); }
static int s_vtex(step *s, inst_ctx *c, inst_progress_fn cb) {
    (void)s;
    return inst_vtex_ex(c, cb, &M, NULL, 2, 0, NULL, NULL);
}
static int s_texpack(step *s, inst_ctx *c, inst_progress_fn cb) { (void)s; return inst_texpack(c, cb); }
static int s_hgpack(step *s, inst_ctx *c, inst_progress_fn cb) { (void)s; return inst_hgpack(c, cb); }
/* nofastinst -> the older file handling and thread counts (legacy_io, for A/B timing); vsnd's outputs stay in
 * memory for sndpack until phase 1 ends */
static int legacy_io;
static inst_memfiles vsnd_mem;

static int s_vsnd(step *s, inst_ctx *c, inst_progress_fn cb) {
    (void)s;
    vsnd_result v;
    int r = inst_vsnd_ex2(c, cb, legacy_io ? 3 : VSND_THREADS, NULL, &v);
    if (v.converted || v.fallback) {
        uint64_t rest = v.us_convert - v.us_decode - v.us_read;
        if (v.us_decode + v.us_read > v.us_convert)
            rest = 0;
        LOG("vsnd: %u files (%u present) by %d threads in %u ms, %s%s%s; thread time: convert %u ms = decode %u + read "
            "%u + encode %u, files %u ms; in %u KB, out %u KB, kept in memory %u (%u KB)\n",
            (unsigned)v.converted, (unsigned)v.present, v.threads, (unsigned)v.ms,
            legacy_io ? "C44 file handling" : v.staged ? "tmp in vsnd.part/" : "tmp in vsnd/",
            v.fallback ? ", side folder given up at " : "", v.fallback ? v.fallback_why : "",
            (unsigned)(v.us_convert / 1000), (unsigned)(v.us_decode / 1000), (unsigned)(v.us_read / 1000),
            (unsigned)(rest / 1000), (unsigned)(v.us_file / 1000), (unsigned)(v.bytes_in >> 10),
            (unsigned)(v.bytes_out >> 10), (unsigned)v.in_mem, (unsigned)(v.mem_bytes >> 10));
    }
    return r;
}
static int s_sndpack(step *s, inst_ctx *c, inst_progress_fn cb) {
    (void)s;
    inst_sndpack_info i;
    memset(&i, 0, sizeof(i));
    int r = inst_sndpack_ex(c, cb, &i);
    if (r == INST_OK)
        LOG("sndpack: %u entries, %u from vsnd/ (%u of them from memory), %u from the OBB\n", (unsigned)i.entries,
            (unsigned)i.from_vsnd, (unsigned)i.from_mem, (unsigned)i.from_obb);
    return r;
}
/* vmusfull -> VMUS_FULLRATE (the original full-rate resampler chain), novorbfast -> libvorbis' own residue
 * decoder (vf_enable, also for vsnd); vmus_redo (one-shot, removed when read) converts the music again */
static unsigned vmus_flags;
static int music_force;
static vmus_result title_res, music_res;

static void log_vmus(const char *id, const vmus_result *r) {
    if (!r->converted)
        return;
    uint64_t rest = r->us_convert - r->us_decode - r->us_read - r->us_write;
    if (r->us_decode + r->us_read + r->us_write > r->us_convert)
        rest = 0;
    LOG("%s: %u tracks (%u at half rate) by %d threads in %u ms; thread time: convert %u ms = decode %u + read %u "
        "+ write %u + resample/encode %u; residue words %llu, %llu on the slow path\n",
        id, (unsigned)r->converted, (unsigned)r->halfrate, r->threads, (unsigned)r->ms,
        (unsigned)(r->us_convert / 1000), (unsigned)(r->us_decode / 1000), (unsigned)(r->us_read / 1000),
        (unsigned)(r->us_write / 1000), (unsigned)(rest / 1000), (unsigned long long)r->vf_words,
        (unsigned long long)r->vf_slow);
}

static int s_title(step *s, inst_ctx *c, inst_progress_fn cb) {
    (void)s;
    int r = inst_vmus_ex(c, cb, &M, 1, VMUS_TITLE_ONLY | vmus_flags, &title_res);
    log_vmus("vmus_title", &title_res);
    return r;
}
static int s_music(step *s, inst_ctx *c, inst_progress_fn cb) {
    (void)s;
    int r = inst_vmus_ex(c, cb, &M, legacy_io ? 3 : 4, vmus_flags, &music_res); /* threads: 4 (legacy_io: 3) */
    log_vmus("vmus", &music_res);
    return r;
}

/* lane A: CPU (the Vorbis decoders), lane B: card (packs) */
enum { S_SO, S_GLYPH, S_GLSL, S_VTEX, S_TEXPACK, S_HGPACK, S_VSND, S_SNDPACK, S_TITLE, S_N1 };
static step steps[S_N1] = {
    [S_SO] = { .id = "so_libs", .lab = L_SO, .weight = 2.5f, .fn = s_so, .need_obb = 0 },
    [S_GLYPH] = { .id = "vglyph", .lab = L_GLYPH, .weight = 0.5f, .fn = s_glyph, .need_obb = 0 },
    [S_GLSL] = { .id = "glslpack", .lab = L_GLSL, .weight = 0.5f, .fn = s_glsl, .need_obb = 1 },
    [S_VTEX] = { .id = "vtex", .lab = L_VTEX, .weight = 8.f, .fn = s_vtex, .need_obb = 1 },
    [S_TEXPACK] = { .id = "texpack", .lab = L_TEXPACK, .weight = 12.f, .fn = s_texpack, .need_obb = 1 },
    [S_HGPACK] = { .id = "hgpack", .lab = L_HGPACK, .weight = 1.f, .fn = s_hgpack, .need_obb = 1 },
    [S_VSND] = { .id = "vsnd", .lab = L_VSND, .weight = 15.f, .fn = s_vsnd, .need_obb = 1 },
    [S_SNDPACK] = { .id = "sndpack", .lab = L_SNDPACK, .weight = 5.f, .fn = s_sndpack, .need_obb = 1 },
    [S_TITLE] = { .id = "vmus_title", .lab = L_TITLE, .weight = 15.f, .fn = s_title, .need_obb = 1 },
};
static step music_step = { .id = "vmus", .lab = L_MUSIC, .weight = 220.f, .fn = s_music, .need_obb = 1 };

/* the shader precompile (shprecomp.c): fills the game's shader cache on one thread. A full install
 * starts it beside phase 1 once glslpack.bin is verified, the music phase keeps waiting for that
 * thread; other paths start it in prep_phase. Own stop flag: only O or quit stop it, not a failed
 * lane (g_stop). At most one shader thread: sh_started is set and cleared on the main thread only,
 * and nothing else calls vitaGL while it is set (shaders_needed included). */
static volatile int sh_stop;
static volatile int sh_boost; /* raise the thread's priority (above the music threads) at its next pair */
static int sh_boosted;        /* the thread's own */
static int sh_started;        /* a shader thread was started and not joined yet */
static pthread_t sh_th;
static void shader_boost(void) {
    sh_boosted = 1;
    int prio = sceKernelGetThreadCurrentPriority();
    if (prio > 0)
        sceKernelChangeThreadPriority(0, prio - 4);
}
static int shader_cb(const inst_ctx *c, const char *name, uint64_t done, uint64_t total) {
    (void)name;
    step *s = c->user;
    s->total = total;
    s->done = done;
    if (sh_boost && !sh_boosted)
        shader_boost();
    return sh_stop || port_quit_requested;
}
static int s_shaders(step *s, inst_ctx *c, inst_progress_fn cb) {
    (void)s;
    (void)cb;
    return inst_shprecomp(c, shader_cb, NULL);
}
static step shader_step = { .id = SHPRECOMP_STEP, .lab = L_SHADERS, .weight = 210.f, .fn = s_shaders, .need_obb = 0 };

/* The OBBs from a zip (com.taleworlds.mbwarband.zip, the usual download), before phase 1.
 * unzip_done keeps the slots already written, so run_step's retries do not start them again. */
/* compressed MB per second on the Vita, for the time left before 3 % is done. Measured without overlap: 513 MB in
 * 300 s (1.7; 205 s write, 94 s read + inflate, one after the other). The pipeline overlaps inflate with the
 * card: ~250 s if the card stays at 3.9 MB/s out, less if fewer read/write switches help (not measured) */
#define UNZIP_CMB_S 2.f
static obbzip_find_result zipf;
static unsigned unzip_want, unzip_done;
static int zip_used; /* OBBs were written from the zip this run */

static int s_unzip(step *s, inst_ctx *c, inst_progress_fn cb) {
    (void)s;
    obbzip_result zr;
    int r = inst_obbzip_extract(c, cb, &M, &zipf, unzip_want & ~unzip_done, &zr);
    unzip_done |= zr.done;
    if (zr.ubytes) {
        LOG("obbzip: %u MB read, %u MB written in %u ms (%u ms in write, %u KB/s out)\n", (unsigned)(zr.cbytes >> 20),
            (unsigned)(zr.ubytes >> 20), (unsigned)zr.ms, (unsigned)zr.ms_write,
            zr.ms ? (unsigned)((zr.ubytes >> 10) * 1000u / zr.ms) : 0u);
        /* the parts; pipelined, read + inflate + write - total is the time they overlapped */
        uint32_t sum = zr.ms_read + zr.ms_inflate + zr.ms_write;
        LOG("obbzip: %s: read %u ms (%u KB/s), inflate+crc %u ms, write %u ms in %u writes (%u KB/s), "
            "writer waited %u ms for data, inflate waited %u ms for the writer, overlap %d ms\n",
            zr.pipelined ? "writer thread, 4 MB blocks" : "one thread, 256 KB reads, 1 MB writes",
            (unsigned)zr.ms_read, zr.ms_read ? (unsigned)((zr.cbytes >> 10) * 1000u / zr.ms_read) : 0u,
            (unsigned)zr.ms_inflate, (unsigned)zr.ms_write, (unsigned)zr.nwrite,
            zr.ms_write ? (unsigned)((zr.ubytes >> 10) * 1000u / zr.ms_write) : 0u, (unsigned)zr.ms_idle,
            (unsigned)zr.ms_wait, (int)sum - (int)zr.ms);
    }
    for (int w = 0; w < 2; w++) {
        if (zr.done & (1u << w))
            LOG("obbzip: %s from %s\n", zr.path[w], zipf.zip[w]);
        if (zr.aside[w][0])
            LOG("obbzip: the file in the way was renamed to %s\n", zr.aside[w]);
    }
    return r;
}
static step unzip_step = { .id = "obbzip", .lab = L_UNZIP, .weight = 75.f, .fn = s_unzip, .need_obb = 0 };

/* The title track has its own lane (it needs nothing from vsnd/sndpack and is the longest
 * single job); legacy_io: after sndpack in lane A */
static const int lane_a[] = { S_VSND, S_SNDPACK };
static const int lane_a_c44[] = { S_VSND, S_SNDPACK, S_TITLE };
/* glslpack first: the shader precompile starts beside phase 1 as soon as it is there */
static const int lane_b[] = { S_GLSL, S_SO, S_GLYPH, S_VTEX, S_TEXPACK, S_HGPACK };
static const int lane_c[] = { S_TITLE };
typedef struct { const int *idx; int n; step *list; volatile int finished; } lane;

static int prog_cb(const inst_ctx *c, const char *name, uint64_t done, uint64_t total) {
    (void)name;
    step *s = c->user;
    s->total = total;
    s->done = done;
    return g_stop || port_quit_requested;
}

static void run_step(step *s) {
    inst_ctx c;
    memset(&c, 0, sizeof(c));
    c.data_dir = DD;
    c.meta_dir = META;
    c.apk_path = apk_path[0] ? apk_path : NULL;
    c.main_obb = have_obb ? obb_path[0] : NULL;
    c.patch_obb = have_obb ? obb_path[1] : NULL;
    c.err = s->err;
    c.err_len = sizeof(s->err);
    c.force = s == &music_step && music_force;
    c.user = s;
    c.legacy_io = legacy_io;
    c.mem = &vsnd_mem;
    s->err[0] = 0;
    s->done = s->total = 0;
    if (s->need_obb && !have_obb) {
        s->state = 4;
        s->rc = INST_E_MISSING;
        LOG("%s: skipped (no OBB)\n", s->id);
        return;
    }
    s->state = 1;
    uint64_t t0 = now_us();
    int r = s->fn(s, &c, prog_cb);
    /* a card that slept (suspend; an SD2Vita can take seconds to come back) or a transient error:
     * the steps resume, two more tries */
    static const uint32_t retry_ms[2] = { 2000, 5000 };
    for (int tries = 0; r == INST_E_IO && tries < 2 && !g_stop && !port_quit_requested; tries++) {
        LOG("%s: %s (%s), retrying in %u s\n", s->id, inst_strerror(r), s->err, (unsigned)(retry_ms[tries] / 1000));
        sceKernelDelayThread(retry_ms[tries] * 1000);
        s->err[0] = 0;
        r = s->fn(s, &c, prog_cb);
    }
    s->ms = (uint32_t)((now_us() - t0) / 1000);
    s->rc = r;
    s->state = r >= 0 ? 2 : 3;
    LOG("%s: %s in %u ms%s%s\n", s->id, inst_strerror(r), (unsigned)s->ms, s->err[0] ? ": " : "", s->err);
}

static void *lane_thread(void *arg) {
    lane *l = arg;
    for (int i = 0; i < l->n && !g_stop && !port_quit_requested; i++) {
        step *s = &l->list[l->idx[i]];
        run_step(s);
        if (s->state == 3) {
            if (s->rc != INST_E_CANCEL && g_fail < 0)
                g_fail = (int)(s - l->list);
            if (s->rc != INST_E_CANCEL)
                g_stop = 1;
            break;
        }
    }
    l->finished = 1;
    return NULL;
}

static int start_thread(pthread_t *t, void *(*fn)(void *), void *arg) {
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 512 * 1024);
    int r = pthread_create(t, &a, fn, arg);
    pthread_attr_destroy(&a);
    return r;
}

static float step_frac(const step *s) {
    if (s->state == 2 || s->state == 3 || s->state == 4)
        return 1.f;
    if (s->state == 1 && s->total)
        return (float)((double)s->done / (double)s->total);
    return 0.f;
}

/* ---------------------------------------------------------------------------------------------- */
/* screens                                                                                        */
#define COL_BG UI_RGB(18, 16, 14)
#define COL_PANEL UI_RGB(34, 30, 26)
#define COL_TXT UI_RGB(230, 222, 205)
#define COL_DIM UI_RGB(130, 122, 110)
#define COL_OK UI_RGB(120, 200, 110)
#define COL_ACC UI_RGB(214, 170, 82)
#define COL_ERR UI_RGB(230, 90, 70)

static void power_tick(void) {
    static uint64_t last;
    uint64_t t = now_us();
    if (t - last > 1000 * 1000) {
        last = t;
        sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT); /* no sleep, the screen stays on */
    }
}

static void draw_header(int sub) {
    ui_clear(COL_BG);
    ui_rect(0, 0, UI_W, 64, COL_PANEL);
    ui_rect(0, 64, UI_W, 2, COL_ACC);
    ui_text(32, 16, UI_TITLE, COL_ACC, T(T_TITLE));
    if (sub >= 0)
        ui_text_wrap(32, 80, UI_W - 64, UI_BODY, COL_TXT, T(sub));
}

static void draw_bar(int y, float f, const char *left, const char *right) {
    if (f < 0) f = 0;
    if (f > 1) f = 1;
    ui_rect(32, y, UI_W - 64, 22, COL_PANEL);
    ui_rect(32, y, (int)((UI_W - 64) * f), 22, COL_ACC);
    char pc[8];
    snprintf(pc, sizeof(pc), "%d%%", (int)(f * 100.f + 0.5f));
    ui_text(UI_W / 2 - ui_text_w(UI_BODY, pc) / 2, y + 30, UI_BODY, COL_TXT, pc);
    if (left)
        ui_text(32, y + 30, UI_BODY, COL_DIM, left);
    if (right)
        ui_text(UI_W - 32 - ui_text_w(UI_BODY, right), y + 30, UI_BODY, COL_DIM, right);
}

static void draw_step_row(const step *s, int y) {
    uint32_t col = s->state == 0 ? COL_DIM : s->state == 3 ? COL_ERR : s->state == 1 ? COL_TXT : COL_OK;
    ui_text(64, y, UI_BODY, col, T(s->lab));
    char r[32];
    if (s->state == 0)
        snprintf(r, sizeof(r), "%s", T(T_WAIT));
    else if (s->state == 1)
        snprintf(r, sizeof(r), "%d%%", (int)(step_frac(s) * 100.f));
    else if (s->state == 4)
        snprintf(r, sizeof(r), "%s", T(T_SKIP_STEP));
    else if (s->state == 3)
        snprintf(r, sizeof(r), "%s", inst_strerror(s->rc));
    else
        snprintf(r, sizeof(r), "%s", T(T_DONE_STEP));
    ui_text(UI_W / 2 + 120 - ui_text_w(UI_BODY, r), y, UI_BODY, col, r);
}

static void draw_steps(step *list, const int *order, int n, int y) {
    for (int i = 0; i < n; i++, y += 30)
        draw_step_row(&list[order[i]], y);
}

/* phase 1's list; the zip row above it when the OBBs came from a zip this run */
static void draw_all_steps(void) {
    static const int order[] = { S_SO, S_VSND, S_VTEX, S_TEXPACK, S_HGPACK, S_GLSL, S_GLYPH, S_SNDPACK, S_TITLE };
    int y = 140;
    if (unzip_step.state) {
        draw_step_row(&unzip_step, y);
        y += 30;
    }
    draw_steps(steps, order, sizeof(order) / sizeof(order[0]), y);
}

static void time_texts(uint64_t t0, float eta_s, char *l, size_t ln, char *r, size_t rn) {
    char a[16];
    fmt_time(a, sizeof(a), (uint32_t)((now_us() - t0) / 1000000));
    snprintf(l, ln, T(T_ELAPSED), a);
    r[0] = 0;
    if (eta_s >= 0) {
        fmt_time(a, sizeof(a), (uint32_t)(eta_s + 0.5f));
        snprintf(r, rn, T(T_LEFT), a);
    }
}

/* A message screen; returns the button pressed among want (SCE_CTRL_CROSS / SCE_CTRL_CIRCLE).
 * auto_ok: polled every 0.5 s, nonzero ends the wait with 0 (e.g. the charger was connected).
 * The screen is kept on for a minute after the last press, then the system may dim it and turn it
 * off (main.c's power_tick thread still keeps the Vita from sleeping). The first press after that
 * minute only lights the screen again, so a press meant to wake it does not answer the screen. */
#define WAIT_LIT_US (60u * 1000u * 1000u)
static uint32_t screen_wait(const char *head, uint32_t hcol, const char *body, const char *keys, uint32_t want,
                            int (*auto_ok)(void)) {
    pad_edge();
    uint64_t last = 0, lit = now_us();
    for (;;) {
        if (port_quit_requested)
            return SCE_CTRL_CIRCLE;
        uint64_t t = now_us();
        if (auto_ok && t - last > 500 * 1000) {
            last = t;
            if (auto_ok())
                return 0;
        }
        draw_header(-1);
        ui_text(32, 100, UI_TITLE, hcol, head);
        int h = ui_text_wrap(32, 150, UI_W - 64, UI_BODY, COL_TXT, body);
        if (keys)
            ui_text(32, 150 + h + 30, UI_BODY, COL_ACC, keys);
        ui_present();
        uint32_t e = pad_edge();
        if (now_us() - lit < WAIT_LIT_US) {
            power_tick();
            if (e)
                lit = now_us();
        } else if (e) {
            lit = now_us();
            sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
            e = 0;
        }
        e &= want;
        if (e & SCE_CTRL_CROSS)
            return SCE_CTRL_CROSS;
        if (e & SCE_CTRL_CIRCLE)
            return SCE_CTRL_CIRCLE;
        sceKernelDelayThread(50 * 1000);
    }
}

static void shader_join(void) {
    if (sh_started) {
        pthread_join(sh_th, NULL);
        sh_started = 0;
    }
}

static void quit_now(void) {
    LOG("quit from the installer\n");
    if (sh_started) { /* a cache write must not be cut off: it stops after its current pair */
        sh_stop = 1;
        g_stop = 1; /* and no card-error retry (run_step) */
        shader_join();
    }
    ui_fini();
    sceKernelDelayThread(300 * 1000); /* let the log line out */
    sceKernelExitProcess(0);
}

/* error screen: X retries (returns), O quits */
static void fail_screen(const char *head, const char *body) {
    LOG("error screen: %s / %s\n", head, body);
    if (screen_wait(head, COL_ERR, body, T(K_RETRY_QUIT), SCE_CTRL_CROSS | SCE_CTRL_CIRCLE, NULL) != SCE_CTRL_CROSS)
        quit_now();
}

/* ---------------------------------------------------------------------------------------------- */
/* inputs                                                                                         */
static int rc_rank(int rc) { /* which APK error to show when several candidates fail */
    return rc == INST_E_MODIFIED ? 4 : rc == INST_E_VERSION ? 3 : rc == INST_E_BADINPUT ? 2 : 1;
}

/* the first *.apk in install/ or the data folder that is the right APK (by content) */
static int find_apk(char *err, size_t errn) {
    static const char *const dirs[2] = { DD "install/", DD };
    int best = INST_E_MISSING;
    apk_path[0] = 0;
    err[0] = 0;
    for (int k = 0; k < 2 && !apk_path[0]; k++) {
        SceUID d = sceIoDopen(dirs[k]);
        if (d < 0)
            continue;
        SceIoDirent de;
        for (;;) {
            memset(&de, 0, sizeof(de));
            if (sceIoDread(d, &de) <= 0)
                break;
            size_t n = strlen(de.d_name);
            if (SCE_S_ISDIR(de.d_stat.st_mode) || n < 4 || strcasecmp(de.d_name + n - 4, ".apk"))
                continue;
            char p[256], e[160] = "";
            snprintf(p, sizeof(p), "%s%s", dirs[k], de.d_name);
            int r = inst_so_libs_probe(p, e, sizeof(e));
            LOG("APK candidate %s: %s%s%s\n", p, inst_strerror(r), e[0] ? ": " : "", e);
            if (r == INST_OK) {
                snprintf(apk_path, sizeof(apk_path), "%s", p);
                break;
            }
            if (rc_rank(r) > rc_rank(best)) {
                best = r;
                snprintf(err, errn, "%s", e);
            }
        }
        sceIoDclose(d);
    }
    return apk_path[0] ? INST_OK : best;
}

static int load_manifest(char *err, size_t n) {
    if (M_loaded)
        return INST_OK;
    int r = obbman_load(&M, META OBBMAN_FILE, err, n);
    if (r == INST_OK)
        M_loaded = 1;
    return r;
}

/* progress screen for the full OBB CRC32 pass (install/repair): the scan reads both OBBs
 * (826 MB, about 30-60 s on the card), so it redraws a bar while it runs. */
static int obb_prog_cb(const inst_ctx *ctx, const char *step, uint64_t done, uint64_t total) {
    (void)ctx;
    (void)step;
    static uint64_t last;
    uint64_t t = now_us();
    if (last && t - last < 250 * 1000 && done != total)
        return port_quit_requested;
    last = t;
    float f = total ? (float)((double)done / (double)total) : 0.f;
    draw_header(T_SUB);
    ui_text(32, 160, UI_BODY, COL_DIM, T(T_CHECKING));
    draw_bar(220, f, T(L_OBB), NULL);
    ui_present();
    power_tick();
    return port_quit_requested;
}

/* the OBBs: check and put them where obbio opens them; have_obb + obb_path[].
 * full: OBB_PLACE_FULL, the whole-file CRC32 of both OBBs (install and repair paths); the
 * extracted-from-zip path passes 0 because those bytes were just written and CRC-checked. */
static int place_obbs(obb_place_result *res, char *err, size_t errn, unsigned full) {
    inst_ctx c;
    memset(&c, 0, sizeof(c));
    c.data_dir = DD;
    c.meta_dir = META;
    c.err = err;
    c.err_len = errn;
    err[0] = 0;
    have_obb = 0;
    uint64_t t0 = now_us();
    unsigned flags = full ? OBB_PLACE_FULL : 0;
    int r = inst_obb_check_place_ex(&c, flags ? obb_prog_cb : NULL, flags, &M, res);
    LOG("OBB check%s: %s in %u ms (main %d, patch %d, %llu bytes read)%s%s\n", flags ? " (full CRC32)" : "",
        inst_strerror(r), (unsigned)((now_us() - t0) / 1000), res->status[0], res->status[1],
        (unsigned long long)res->bytes_read, err[0] ? ": " : "", err);
    if (r >= 0 && obb_locate(&c, &M, OBB_MAIN, obb_path[0], sizeof(obb_path[0])) == 0 &&
        obb_locate(&c, &M, OBB_PATCH, obb_path[1], sizeof(obb_path[1])) == 0) {
        have_obb = 1;
        LOG("OBBs: %s, %s\n", obb_path[0], obb_path[1]);
    }
    return r;
}

/* the extracted main/ and patch/ trees: obbio reads the card first, so the game runs without OBBs */
static int obb_trees(void) {
    SceIoStat st;
    return sceIoGetstat(DD "main", &st) >= 0 && SCE_S_ISDIR(st.st_mode) && sceIoGetstat(DD "patch", &st) >= 0 &&
           SCE_S_ISDIR(st.st_mode);
}

/* install.ok: both OBBs still where obbio opens them (obb_locate with the names from obbio.c, no
 * manifest load: one getstat each when they are in the data folder), or the trees */
static int obbs_present(void) {
    obbman m;
    memset(&m, 0, sizeof(m));
    m.obb[OBB_MAIN].canon = "main.40." OBB_PACKAGE ".obb";
    m.obb[OBB_PATCH].canon = "patch.60." OBB_PACKAGE ".obb";
    inst_ctx c;
    memset(&c, 0, sizeof(c));
    c.data_dir = DD;
    char p[256];
    return (obb_locate(&c, &m, OBB_MAIN, p, sizeof(p)) == 0 && obb_locate(&c, &m, OBB_PATCH, p, sizeof(p)) == 0) ||
           obb_trees();
}

/* the same places as gl_preload (utils/glutil.c), which runs only after the installer */
static int have_shacccg(void) {
    SceIoStat st;
    return sceIoGetstat("ur0:/data/libshacccg.suprx", &st) >= 0 ||
           sceIoGetstat("ur0:/data/external/libshacccg.suprx", &st) >= 0;
}

static int64_t free_bytes(void) {
    SceIoDevInfo i;
    memset(&i, 0, sizeof(i));
    if (sceIoDevctl("ux0:", 0x3001, NULL, 0, &i, sizeof(i)) < 0)
        return -1;
    return i.free_size;
}

static int charging(void) {
    return scePowerIsBatteryCharging() > 0 || scePowerIsPowerOnline() > 0;
}
static int batt_ok(void) {
    int p = scePowerGetBatteryLifePercent();
    return p < 0 || p >= 30 || charging();
}

/* ---------------------------------------------------------------------------------------------- */
/* the music phase: all tracks, skippable; with the shader precompile beside it                   */
static volatile int shader_finished = 1;
static void *shader_thread(void *arg) {
    (void)arg;
    /* above the music threads: the shaders are the longer job (one thread), the music fills the other
     * cores. Beside phase 1 it keeps the lanes' priority until prep_phase sets sh_boost. */
    if (sh_boost)
        shader_boost();
    run_step(&shader_step);
    shader_finished = 1;
    return NULL;
}

/* main thread only, with no shader thread running; 0: started */
static int shader_begin(int boost) {
    extern volatile int shprecomp_ready;
    if (sh_started)
        return 0;
    shader_step.state = 0;
    shader_step.rc = 0;
    shader_step.done = shader_step.total = 0;
    sh_stop = 0;
    sh_boost = boost;
    sh_boosted = 0;
    shprecomp_ready = 0;
    shader_finished = 0;
    if (start_thread(&sh_th, shader_thread, NULL)) {
        LOG("shaders: no thread\n");
        shader_finished = 1;
        shprecomp_ready = 1;
        return -1;
    }
    sh_started = 1;
    return 0;
}

/* the shader step is due: no stamp for the current cache tag (also for sets installed before it) */
static int shaders_needed(void) {
    if (port_flag("noshprecomp") || !have_shacccg()) /* no compiler: the cache tag would be wrong */
        return 0;
    inst_ctx c;
    memset(&c, 0, sizeof(c));
    c.data_dir = DD;
    c.meta_dir = META;
    return inst_shprecomp_needed(&c);
}

/* music 1: the music (4 threads) and, if due, the shaders (1 thread); music 0: the shaders alone.
 * O stops both; what is finished stays. Returns the music's result: 0 done, 1 skipped, -1 failed
 * (0 without music). */
static int prep_phase(int music) {
    extern volatile int shprecomp_ready;
    step *s = &music_step;
    s->state = 0;
    g_stop = 0;
    pthread_t th;
    lane l = { (const int[]){ 0 }, 1, s, !music };
    /* the thread started beside phase 1: still running, keep it (no second one); over, then a failed
     * run (e.g. short of memory beside phase 1) is tried once more here like any due step */
    if (sh_started && shader_finished) {
        shader_join();
        LOG("shaders: the run beside phase 1 ended (%s)\n", inst_strerror(shader_step.rc));
    }
    int sh = sh_started;
    if (sh) {
        sh_boost = 1;
        LOG("shaders: running since phase 1, %u of %u programs\n", (unsigned)shader_step.done,
            (unsigned)shader_step.total);
    } else if (shaders_needed())
        sh = shader_begin(1) == 0;
    float sh_f0 = sh ? step_frac(&shader_step) : 0.f; /* done before this phase: not in its time left */
    if (sh) {
        /* the shaders read their pack and load the compiler before the 4 music threads fill the card:
         * beside them that took ~60 s instead of ~2 s */
        for (int w = 0; w < 300 && !shprecomp_ready && !shader_finished; w++)
            sceKernelDelayThread(50 * 1000);
    }
    if (music && start_thread(&th, lane_thread, &l)) {
        LOG("music: no thread\n");
        if (sh) {
            sh_stop = 1;
            shader_join();
        }
        return -1;
    }
    if (!music && !sh)
        return 0;
    uint64_t t0 = now_us(), drawn = 0;
    int skipped = 0, redraw = 1;
    pad_edge();
    while (!l.finished || (sh && !shader_finished)) {
        /* the picture every 500 ms (the CPU draws it into uncached CDRAM, the three cores
         * convert), the buttons every 100 ms; at once after O */
        if (redraw || now_us() - drawn >= 500 * 1000) {
            /* the bar: the music while it runs, then the shaders (they started together) */
            int mus_on = music && !l.finished;
            const step *b = mus_on ? s : sh ? &shader_step : s;
            float f = step_frac(b), el = (float)((now_us() - t0) / 1e6);
            float df = f - (b == &shader_step ? sh_f0 : 0.f);
            float eta = df > 0.01f && el > 3.f ? el * (1.f - f) / df : -1.f;
            char lt[48], rt[48];
            time_texts(t0, eta, lt, sizeof(lt), rt, sizeof(rt));
            draw_header(music && sh ? T_SUB_MUSIC_SH : music ? T_SUB_MUSIC : T_SUB_SHADERS);
            ui_text(64, 160, UI_BODY, COL_TXT, T(b->lab));
            draw_bar(200, f, lt, rt);
            int y = 300;
            if (mus_on && sh) {
                draw_step_row(&shader_step, 270);
                y = 320;
            }
            const char *hint = skipped ? (music ? T(T_MUSIC_SKIPPED) : NULL)
                               : music && sh ? T(T_PREP_HINT) : music ? T(T_MUSIC_HINT) : T(T_SHADER_HINT);
            if (hint)
                ui_text_wrap(32, y, UI_W - 64, UI_BODY, skipped ? COL_DIM : COL_ACC, hint);
            ui_present();
            drawn = now_us();
            redraw = 0;
        }
        power_tick();
        if ((pad_edge() & SCE_CTRL_CIRCLE) && !skipped) {
            skipped = 1;
            redraw = 1;
            g_stop = 1; /* each worker stops at its next write (shaders: after the current pair); finished work stays */
            sh_stop = 1;
            LOG("%s: skipped by the user\n", music && sh ? "music and shaders" : music ? "music" : "shaders");
        }
        sceKernelDelayThread(100 * 1000);
    }
    if (music)
        pthread_join(th, NULL);
    shader_join();
    g_stop = 0;
    if (port_quit_requested)
        quit_now();
    if (!music)
        return 0;
    if (s->rc < 0 && s->rc != INST_E_CANCEL) {
        LOG("music: %s (%s); the game starts, missing tracks stay silent\n", inst_strerror(s->rc), s->err);
        return -1;
    }
    return s->rc == INST_E_CANCEL ? 1 : 0;
}

static void music_finish_stamp(const char *via) {
    exp_state st;
    exp_scan(&st);
    exp_log("after the music", &st);
    stamp_write(cls_done(&st, C_MUS), via);
}

/* The delete question (install.ask, written after phase 1): one question, X deletes both. The file
 * is removed before the question is shown, so it comes once, also at the next start when the game
 * was closed during the music phase. A file deleted in the meantime is left out. */
static void ask_delete(void) {
    char b[600] = { 0 }, body[640];
    SceUID fd = sceIoOpen(ASKMARK, SCE_O_RDONLY, 0);
    if (fd < 0)
        return;
    sceIoRead(fd, b, sizeof(b) - 1);
    sceIoClose(fd);
    sceIoRemove(ASKMARK);
    const char *ap = b, *zp = "";
    char *nl = strchr(b, '\n');
    if (nl) {
        *nl = 0;
        zp = nl + 1;
        if ((nl = strchr(nl + 1, '\n')))
            *nl = 0;
    }
    if (!ap[0] || file_size(ap) < 0)
        ap = NULL;
    if (!zp[0] || file_size(zp) < 0)
        zp = NULL;
    if (!ap && !zp)
        return;
    const char *an = ap ? strrchr(ap, '/') : NULL, *zn = zp ? strrchr(zp, '/') : NULL;
    an = an ? an + 1 : ap;
    zn = zn ? zn + 1 : zp;
    unsigned amb = ap ? (unsigned)((file_size(ap) + (1 << 19)) >> 20) : 0;
    unsigned zmb = zp ? (unsigned)((file_size(zp) + (1 << 19)) >> 20) : 0;
    int head = ap && zp ? Q_BOTH : ap ? Q_APK : Q_ZIP;
    if (ap && zp)
        snprintf(body, sizeof(body), T(Q_BOTH_B), an, amb, zn, zmb);
    else
        snprintf(body, sizeof(body), T(Q_APK_B), ap ? an : zn, ap ? amb : zmb);
    if (screen_wait(T(head), COL_ACC, body, T(K_DEL_KEEP), SCE_CTRL_CROSS | SCE_CTRL_CIRCLE, NULL) == SCE_CTRL_CROSS) {
        if (ap)
            LOG("APK %s deleted (0x%08X)\n", ap, sceIoRemove(ap));
        if (zp)
            LOG("zip %s deleted (0x%08X)\n", zp, sceIoRemove(zp));
    } else
        LOG("%s%s%s kept\n", ap ? "APK" : "", ap && zp ? " and " : "", zp ? "zip" : "");
}

/* ---------------------------------------------------------------------------------------------- */
/* the OBBs from a zip, before phase 1 (every other step that reads them waits for it)       */
/* 0: both OBBs are in place now (have_obb); 1: an error screen was shown, the caller tries again */
static int unzip_phase(obb_place_result *obbres, char *err, size_t errn) {
    step *s = &unzip_step;
    uint64_t cbytes = 0;
    for (int w = 0; w < 2; w++)
        if (unzip_want & (1u << w)) {
            cbytes += zipf.e[w].csize;
            LOG("obbzip: %s from %s (%s, %u MB in the zip)\n", M.obb[w].canon, zipf.zip[w],
                zipf.e[w].method ? "deflate" : "stored", (unsigned)(zipf.e[w].csize >> 20));
        }
    s->weight = (float)(cbytes >> 20) / UNZIP_CMB_S;
    s->state = 0;
    unzip_done = 0;
    for (int i = 0; i < S_N1; i++)
        steps[i].state = 0;
    g_stop = 0;
    g_fail = -1;
    pthread_t th;
    lane l = { (const int[]){ 0 }, 1, s, 0 };
    int okT = start_thread(&th, lane_thread, &l) == 0;
    if (!okT)
        lane_thread(&l);
    uint64_t t0 = now_us(), drawn = 0;
    while (!l.finished) {
        if (drawn && now_us() - drawn < 500u * 1000u) {
            power_tick();
            sceKernelDelayThread(100 * 1000);
            continue;
        }
        drawn = now_us();
        /* time left: the measured rate once 3 % and 3 s are done, the estimate before */
        float f = step_frac(s), el = (float)((now_us() - t0) / 1e6);
        float eta = f > 0.03f && el > 3.f ? el * (1.f - f) / f : s->weight * (1.f - f);
        char lt[48], rt[48];
        time_texts(t0, eta, lt, sizeof(lt), rt, sizeof(rt));
        draw_header(T_SUB);
        draw_all_steps();
        draw_bar(440, f, lt, rt);
        ui_present();
        power_tick();
        sceKernelDelayThread(100 * 1000);
    }
    if (okT)
        pthread_join(th, NULL);
    g_stop = 0;
    if (port_quit_requested)
        quit_now();
    if (s->rc < 0) {
        char body[512];
        if (s->rc == INST_E_BADINPUT || s->rc == INST_E_MISSING)
            fail_screen(T(E_OBB_BAD), T(E_OBB_ZIP_B));
        else {
            snprintf(body, sizeof(body), T(E_FAIL_B), T(s->lab), s->err[0] ? s->err : inst_strerror(s->rc));
            fail_screen(T(E_FAIL), body);
        }
        return 1;
    }
    zip_used = 1;
    memset(obbres, 0, sizeof(*obbres));
    place_obbs(obbres, err, errn, 0);
    if (!have_obb) { /* written with the right CRC32 but not usable: the card? */
        fail_screen(T(E_OBB_BAD), T(E_OBB_BAD_B));
        return 1;
    }
    return 0;
}

/* ---------------------------------------------------------------------------------------------- */
/* the full install                                                                               */
/* one pass; 1: the user asked to try again after an error (the steps resume) */
static int full_install_once(int repair) {
    char err[256], body[512];
    uint64_t tall = now_us();
    unzip_step.state = 0;
    unzip_want = 0;
    zip_used = 0;
    write_text(RUNMARK, "phase 1\n");
    if (exp_load() < 0 || load_manifest(err, sizeof(err)) != INST_OK) {
        snprintf(body, sizeof(body), T(E_META_B), ex ? err : "expect.txt");
        fail_screen(T(E_META), body);
        return 1;
    }
    exp_state st;
    obb_place_result obbres;
    for (;;) { /* inputs, space and battery; X retries after the user fixed something */
        draw_header(T_SUB);
        ui_text(32, 160, UI_BODY, COL_DIM, T(T_CHECKING));
        ui_present();
        exp_scan(&st);
        exp_log(repair ? "repair, present" : "present", &st);
        int need_apk = !cls_done(&st, C_SO);
        /* the OBBs are the game's data: needed also when every output is there (repair, or install.ok
         * with the OBBs gone), unless the extracted trees are on the card */
        int need_obb = !cls_done(&st, C_SND) || !cls_done(&st, C_MUS) || !cls_done(&st, C_TEX) || !obb_trees();
        /* Looked for even when both libraries have their sizes: so_libs also checks their SHA-1 and
         * needs the APK for a damaged one. Without an APK that check fails later (S_SO screen). */
        int r = find_apk(err, sizeof(err));
        apk_find_rc = r;
        if (r != INST_OK && !need_apk) {
            LOG("no usable APK (%s); the libraries have their sizes, so_libs checks them\n", inst_strerror(r));
            r = INST_OK;
        }
        if (r != INST_OK) {
            int h = r == INST_E_MODIFIED ? E_APK_MOD : r == INST_E_VERSION ? E_APK_VER : r == INST_E_BADINPUT ? E_APK_BAD : E_APK_MISSING;
            fail_screen(T(h), T(h + 1));
            continue;
        }
        memset(&obbres, 0, sizeof(obbres));
        /* full CRC32 of both OBBs on install/repair: detects corruption outside the manifest's
         * metadata regions, which only OBB_PLACE_FULL covers */
        r = place_obbs(&obbres, err, sizeof(err), 1);
        if (port_quit_requested)
            quit_now();
        /* an OBB that is not in place may come from a zip (only if every missing one does) */
        inst_ctx zc;
        memset(&zc, 0, sizeof(zc));
        zc.data_dir = DD;
        obbzip_find(&zc, &M, &zipf);
        unsigned missing = 0, cover = 0;
        for (int w = 0; w < 2; w++)
            if (obbres.status[w] != OBB_ST_OK) {
                missing |= 1u << w;
                if (zipf.status[w] == OBBZIP_OK)
                    cover |= 1u << w;
            }
        unzip_want = missing && cover == missing ? missing : 0;
        if (zipf.nzip)
            LOG("zips: %u looked at; main %d (%s), patch %d (%s)%s\n", (unsigned)zipf.nzip, zipf.status[0],
                zipf.zip[0], zipf.status[1], zipf.zip[1], unzip_want ? ": the OBBs come from the zip" : "");
        if (!have_obb && need_obb && !unzip_want) {
            int w = (missing & ~cover & 1u) ? 0 : 1;
            const char *head = T(E_OBB_BAD), *b = T(E_OBB_BAD_B);
            if (zipf.status[w] != OBBZIP_NONE)
                b = T(E_OBB_ZIP_B); /* a zip that cannot be used (encrypted, damaged, another version) */
            else if (obbres.status[w] == OBB_ST_OTHER_VERSION)
                b = T(E_OBB_VER_B);
            else if (obbres.status[w] == OBB_ST_NONE) {
                head = T(E_OBB_MISSING);
                b = T(E_OBB_MISSING_B);
            }
            fail_screen(head, b);
            continue;
        }
        if (!have_obb && !unzip_want)
            LOG("no OBB: the packs cannot be built, the essential files are complete\n");
        uint64_t need = 0, zneed = 0;
        for (int c = 0; c < C_N; c++)
            need += st.need[c];
        int64_t fr = free_bytes(), part = 0;
        for (int w = 0; w < 2; w++)
            if (unzip_want & (1u << w)) {
                /* the zip stays until the end (the user may delete it then); an old .part is rewritten */
                char pp[256];
                snprintf(pp, sizeof(pp), DD "%s" OBBZIP_PART, M.obb[w].canon);
                int64_t ps = file_size(pp);
                zneed += M.obb[w].size;
                part += ps > 0 ? ps : 0;
            }
        if (fr >= 0)
            fr += part;
        need += zneed + ((uint64_t)FIRST_RUN_MB << 20);
        LOG("space: need %u MB (outputs %u MB + OBBs from the zip %u MB + first run %u MB), free %d MB\n",
            (unsigned)(need >> 20), (unsigned)((need - zneed) >> 20) - FIRST_RUN_MB, (unsigned)(zneed >> 20),
            FIRST_RUN_MB, fr < 0 ? -1 : (int)(fr >> 20));
        if (fr >= 0 && (uint64_t)fr < need) {
            snprintf(body, sizeof(body), T(E_SPACE_B), (unsigned)(need >> 20), (unsigned)(fr >> 20));
            fail_screen(T(E_SPACE), body);
            continue;
        }
        if (!batt_ok()) {
            char head[64];
            snprintf(head, sizeof(head), T(E_BATT), scePowerGetBatteryLifePercent());
            LOG("battery %d%%, not charging\n", scePowerGetBatteryLifePercent());
            uint32_t k = screen_wait(head, COL_ERR, T(E_BATT_B), T(K_CONT_QUIT), SCE_CTRL_CROSS | SCE_CTRL_CIRCLE, charging);
            if (k == SCE_CTRL_CIRCLE)
                quit_now();
        }
        break;
    }

    /* phase 0: the OBBs from the zip */
    if (unzip_want && unzip_phase(&obbres, err, sizeof(err)))
        return 1;

    /* phase 1: three lanes (legacy_io: two, the title track at the end of lane A) */
    for (int i = 0; i < S_N1; i++)
        steps[i].state = 0;
    g_stop = 0;
    g_fail = -1;
    inst_memfiles_free(&vsnd_mem);
    lane la = { legacy_io ? lane_a_c44 : lane_a,
                legacy_io ? (int)(sizeof(lane_a_c44) / sizeof(lane_a_c44[0])) : (int)(sizeof(lane_a) / sizeof(lane_a[0])),
                steps, 0 };
    lane lb = { lane_b, sizeof(lane_b) / sizeof(lane_b[0]), steps, 0 };
    lane lc = { lane_c, legacy_io ? 0 : (int)(sizeof(lane_c) / sizeof(lane_c[0])), steps, legacy_io };
    pthread_t ta, tb, tc;
    uint64_t t0 = now_us(), drawn = 0;
    int okA = start_thread(&ta, lane_thread, &la) == 0, okB = start_thread(&tb, lane_thread, &lb) == 0;
    int okC = !legacy_io && start_thread(&tc, lane_thread, &lc) == 0;
    if (!okA)
        lane_thread(&la);
    if (!okB)
        lane_thread(&lb);
    if (!okC && !legacy_io)
        lane_thread(&lc);
    lane *lanes[3] = { &la, &lb, &lc };
    int sh_checked = 0;
    while (!la.finished || !lb.finished || !lc.finished) {
        /* glslpack.bin written or verified (size + CRC32): the shader precompile starts now, beside
         * the card-bound lanes, unless a thread from an earlier pass exists or the step is not due */
        if (!sh_checked && !sh_started && steps[S_GLSL].state == 2 && !g_stop && !port_quit_requested) {
            sh_checked = 1;
            if (shaders_needed() && shader_begin(0) == 0)
                LOG("shaders: started beside phase 1\n");
        }
        /* The picture every 500 ms like the music phase (legacy_io / nofastinst: every 100 ms; the
         * CPU draws it into uncached CDRAM while the lanes convert). Nothing to press in phase 1. */
        if (drawn && now_us() - drawn < (legacy_io ? 100u : 500u) * 1000u) {
            power_tick();
            sceKernelDelayThread(100 * 1000);
            continue;
        }
        drawn = now_us();
        float el = (float)((now_us() - t0) / 1e6), eta = -1.f, wsum = 0, wdone = 0;
        int known = 1;
        for (int k = 0; k < 3; k++) {
            if (!lanes[k]->n)
                continue;
            float lw = 0, ld = 0;
            for (int i = 0; i < lanes[k]->n; i++) {
                const step *s = &steps[lanes[k]->idx[i]];
                lw += s->weight;
                ld += s->weight * step_frac(s);
            }
            wsum += lw;
            wdone += ld;
            if (lanes[k]->finished)
                continue;
            if (ld / lw < 0.03f || el < 3.f)
                known = 0;
            else if (el * (lw - ld) / ld > eta)
                eta = el * (lw - ld) / ld;
        }
        if (!known)
            eta = -1.f;
        float f = eta >= 0 ? el / (el + eta) : wdone / wsum;
        char lt[48], rt[48];
        time_texts(t0, eta, lt, sizeof(lt), rt, sizeof(rt));
        draw_header(T_SUB);
        draw_all_steps();
        draw_bar(440, f, lt, rt);
        ui_present();
        power_tick();
        sceKernelDelayThread(100 * 1000);
    }
    if (okA)
        pthread_join(ta, NULL);
    if (okB)
        pthread_join(tb, NULL);
    if (okC)
        pthread_join(tc, NULL);
    inst_memfiles_free(&vsnd_mem); /* sndpack is done with it */
    if (port_quit_requested)
        quit_now();
    LOG("phase 1 in %u ms\n", (unsigned)((now_us() - t0) / 1000));
    if (g_fail >= 0) {
        const step *s = &steps[g_fail];
        if (g_fail == S_SO && (s->rc == INST_E_MISSING || s->rc == INST_E_MODIFIED || s->rc == INST_E_VERSION ||
                               s->rc == INST_E_BADINPUT)) {
            /* a library failed its SHA-1 check and no (good) APK was found: the APK screens, with
             * the reason find_apk saw (e.g. only the APKVISION APK is there) */
            int rc = s->rc == INST_E_MISSING && apk_find_rc < 0 ? apk_find_rc : s->rc;
            int h = rc == INST_E_MODIFIED ? E_APK_MOD : rc == INST_E_VERSION ? E_APK_VER
                    : rc == INST_E_BADINPUT ? E_APK_BAD : E_APK_MISSING;
            fail_screen(T(h), T(h + 1));
            return 1;
        }
        snprintf(body, sizeof(body), T(E_FAIL_B), T(s->lab), s->err[0] ? s->err : inst_strerror(s->rc));
        fail_screen(T(E_FAIL), body);
        return 1;
    }
    /* self-check: every file the lanes wrote has its expected size */
    exp_scan(&st);
    exp_log("after phase 1", &st);
    unsigned bad = 0;
    const char *first = "";
    static const int chk[] = { C_SO, C_SND, C_TEX, C_PACK, C_GLYPH };
    for (unsigned i = 0; i < sizeof(chk) / sizeof(chk[0]); i++) {
        int c = chk[i];
        if (c == C_PACK && !have_obb)
            continue;
        bad += st.n[c] - st.ok[c];
        if (!*first && st.first_bad[c][0])
            first = st.first_bad[c];
    }
    if (bad) {
        snprintf(body, sizeof(body), T(E_VERIFY_B), bad, first);
        fail_screen(T(E_FAIL), body);
        return 1;
    }
    /* the APK (the libraries were written from it) and the zip with the OBBs (they were
     * written from it, or it holds both and they are in place): asked after the music (ask_delete) */
    const char *zp = NULL;
    if (have_obb) {
        int both = zipf.status[0] == OBBZIP_OK && zipf.status[1] == OBBZIP_OK && !strcmp(zipf.zip[0], zipf.zip[1]);
        int w = zipf.status[0] == OBBZIP_OK ? 0 : 1;
        if ((both || zip_used) && zipf.status[w] == OBBZIP_OK && file_size(zipf.zip[w]) >= 0)
            zp = zipf.zip[w];
    }
    const char *ap = apk_used && apk_path[0] ? apk_path : NULL;
    if (ap || zp) {
        char ask[600];
        snprintf(ask, sizeof(ask), "%s\n%s\n", ap ? ap : "", zp ? zp : "");
        if (write_text(ASKMARK, ask) < 0)
            LOG("cannot write install.ask\n");
    }
    stamp_write(cls_done(&st, C_MUS), repair ? "repair" : "install");
    sceIoRemove(RUNMARK);

    /* phase 2: the rest of the music, and the shader cache (also when no music is left) */
    if (!cls_done(&st, C_MUS) && have_obb) {
        prep_phase(1);
        music_finish_stamp(repair ? "repair" : "install");
    } else
        prep_phase(0);
    ask_delete();
    LOG("install done in %u s\n", (unsigned)((now_us() - tall) / 1000000));
    for (int i = 0; i < 20; i++) { /* 2 s */
        draw_header(-1);
        ui_text(32, 100, UI_TITLE, COL_OK, T(T_DONE));
        ui_text_wrap(32, 150, UI_W - 64, UI_BODY, COL_TXT, T(T_DONE_B));
        ui_present();
        sceKernelDelayThread(100 * 1000);
    }
    return 0;
}

static void full_install(int repair) {
    while (full_install_once(repair))
        LOG("trying again\n");
}

/* ---------------------------------------------------------------------------------------------- */
void installer_boot(void) {
    uint64_t t0 = now_us();
    size_t heap0 = mallinfo().uordblks; /* newlib heap in use before (a near-empty heap: cheap) */
    if (port_flag("noinstall")) {
        LOG("off (noinstall)\n");
        return;
    }
    sceIoMkdir(DD, 0777); /* a fresh card: show the user where the files go */
    sceIoMkdir(DD "install", 0777);
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_DIGITAL);
    uint32_t held = pad_now();
    int repair = (held & (SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER)) == (SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER) ||
                 port_flag("install_repair");
    int music = -1;
    int sr = stamp_read(&music);
    int stamped = sr == STAMP_OK;
    int stale = sr == STAMP_MISMATCH; /* install.ok present but differs from the files on the card */
    /* WBINST 1 only recorded the library sizes. Verify the real libraries (expected SHA-1) and the
     * generated outputs (expect.txt sizes) before rewriting the stamp; if anything differs, take
     * the repair path so the libraries are checked against the APK and missing outputs rebuilt. */
    if (sr == STAMP_LEGACY) {
        exp_state lst;
        int exp_ok = exp_load() == 0;
        if (exp_ok)
            exp_scan(&lst);
        int libs_ok = inst_so_libs_done(DD);
        int obb_here = obbs_present();
        int out_ok = exp_ok && essential_done(&lst) && cls_done(&lst, C_GLYPH) &&
                     (!obb_here || cls_done(&lst, C_PACK)) && (!music || cls_done(&lst, C_MUS));
        if (libs_ok && out_ok) {
            LOG("install.ok: WBINST 1 verified (libraries and outputs), migrating\n");
            stamped = 1;
            stamp_write(music, "migrated"); /* a failed write leaves WBINST 1 valid for the next boot */
        } else {
            LOG("install.ok: WBINST 1 is stale (libraries %s, outputs %s), repairing\n", libs_ok ? "ok" : "differ",
                out_ok ? "ok" : "differ");
            stale = 1;
            repair = 1;
        }
    }
    if (stale && !repair)
        repair = 1;
    SceIoStat rst;
    int running = sceIoGetstat(RUNMARK, &rst) >= 0;
    /* test switch: an installed set converts all music again, once */
    int redo = stamped && !repair && !running && port_flag("vmus_redo");
    if (redo) {
        sceIoRemove(DD "vmus_redo");
        music_force = 1;
        LOG("vmus_redo: converting all music again (the switch file is removed)\n");
    }
    /* install.ok but the OBBs are gone (deleted to save space?): the install path, which shows
     * the "OBB files not found" screen and places them again */
    int obb_gone = stamped && !repair && !running && !obbs_present();
    if (obb_gone)
        LOG("install.ok, but no OBB where the game opens them\n");
    /* the shader cache step alone: an installed set without its stamp (installed before the step
     * existed, an interrupted or skipped run, or a new cache tag) */
    int shaders_only = 0;
    if (stamped && music == 1 && !repair && !running && !redo && !obb_gone) {
        if (!shaders_needed()) {
            LOG("installed (install.ok), %u ms\n", (unsigned)((now_us() - t0) / 1000));
            return;
        }
        shaders_only = 1;
    }
    if (!stamped && !repair && !running) {
        if (exp_load() < 0) {
            LOG("app0:install/expect.txt missing or bad: no check, the game starts as before\n");
            return;
        }
        exp_state st;
        exp_scan(&st);
        exp_log("no install.ok", &st);
        if (essential_done(&st)) {
            if (!inst_so_libs_done(DD)) {
                /* sizes alone do not make an installed set: let the full install check the
                 * libraries against the APK (so_libs rewrites a damaged one) */
                LOG("no install.ok: library SHA-1 differs from the expected engine, full install\n");
            } else {
                stamp_write(1, "existing");
                LOG("existing complete set accepted in %u ms (packs %u/%u, vglyph %u/%u: missing ones are optional)\n",
                    (unsigned)((now_us() - t0) / 1000), st.ok[C_PACK], st.n[C_PACK], st.ok[C_GLYPH], st.n[C_GLYPH]);
                exp_free();
                if (!shaders_needed())
                    return;
                shaders_only = 1;
            }
        }
    }
    scePowerSetArmClockFrequency(444);
    scePowerSetBusClockFrequency(222);
    vf_enable(!port_flag("novorbfast"));
    legacy_io = port_flag("nofastinst");
    LOG("C45 install: %s\n", legacy_io ? "C44 file handling and thread counts (nofastinst)"
                                         : "fast file handling on (vsnd.part/, one write per sound, vsnd kept in memory for "
                                           "sndpack, title lane, 256 KB music reads, 4 music threads)");
    vmus_flags = port_flag("vmusfull") ? VMUS_FULLRATE : 0;
    LOG("C43 audio: music at half rate %s, fast residue decoder %s\n", vmus_flags & VMUS_FULLRATE ? "off (vmusfull)" : "on",
        port_flag("novorbfast") ? "off (novorbfast)" : "on");
    pick_language();
    if (ui_init() < 0)
        LOG("no framebuffer: installing without a picture\n");
    /* the shader compiler: before any work, not after the whole install (gl_preload) */
    while (!have_shacccg())
        fail_screen(T(E_SHACCCG), T(E_SHACCCG_B));
    if (shaders_only) {
        LOG("installer: shader cache only\n");
        prep_phase(0);
    } else if (stamped && !repair && !running && !obb_gone) {
        /* music pending */
        char err[160];
        LOG("%s\n", redo ? "music again (vmus_redo)" : "music pending (install.ok music 0)");
        if (load_manifest(err, sizeof(err)) == INST_OK) {
            inst_ctx c;
            memset(&c, 0, sizeof(c));
            c.data_dir = DD;
            c.meta_dir = META;
            if (obb_locate(&c, &M, OBB_MAIN, obb_path[0], sizeof(obb_path[0])) == 0 &&
                obb_locate(&c, &M, OBB_PATCH, obb_path[1], sizeof(obb_path[1])) == 0)
                have_obb = 1;
        }
        int64_t fr = -1;
        exp_state st;
        memset(&st, 0, sizeof(st));
        if (have_obb && exp_load() == 0) {
            /* a card filled since phase 1: do not fail (and retry) at every start, the tracks stay silent */
            exp_scan(&st);
            fr = free_bytes();
        }
        if (fr >= 0 && (uint64_t)fr < st.need[C_MUS] + (16u << 20)) {
            LOG("music: needs %u MB, free %u MB: not now, the missing tracks stay silent\n",
                (unsigned)(st.need[C_MUS] >> 20), (unsigned)(fr >> 20));
            prep_phase(0);
        } else if (have_obb && ex) {
            prep_phase(1);
            music_finish_stamp("music");
        } else {
            LOG("music: no OBB or manifest (%s), the missing tracks stay silent\n",
                !M_loaded ? err : !have_obb ? "no OBB" : "expect.txt");
            prep_phase(0);
        }
        ask_delete(); /* the game was closed before the question came */
    } else {
        LOG("installer: %s\n", stale ? "repair (install.ok changed or invalid)" : repair ? "repair (L+R)"
                                 : running ? "resuming (install.run)"
                                 : obb_gone ? "OBBs missing (install.ok)" : "first install");
        full_install(repair);
    }
    shader_join(); /* prep_phase joined it already; the game's GL must not meet a running precompile */
    if (M_loaded) {
        obbman_free(&M);
        M_loaded = 0;
    }
    exp_free();
    ui_fini();
    /* everything the installer allocated is freed: the difference should be a few KB at most
     * (pthread records); anything bigger stays in the heap the battle load fills */
    size_t heap1 = mallinfo().uordblks;
    LOG("installer finished in %u s, newlib heap in use %u KB before, %u KB after\n",
        (unsigned)((now_us() - t0) / 1000000), (unsigned)(heap0 >> 10), (unsigned)(heap1 >> 10));
}
