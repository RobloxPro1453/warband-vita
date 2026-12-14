/*
 * vtext.c - on-device text overrides: every control prompt names Vita buttons,
 * in English and Turkish, without shipping or editing game files.
 *
 * 1) vtext_redirect(): called from reimpl/io.c next to snd_redirect. When the engine opens
 *      <DATA_PATH>patch/languages/<lang>/ui.csv
 *      <DATA_PATH>patch/languages/<lang>/hints.csv
 *      <DATA_PATH>patch/Modules/<module>/languages/<lang>/ui.csv
 *    it returns <DATA_PATH>vtext/<same relative path>, a merged copy built from the original
 *    (streamed line by line) plus the rows in vtext_table.h. Anything unexpected returns the
 *    original path.
 *
 *    How the engine reads language files (libMBExpMobile.so, Android 1.071):
 *    - Language_Manager::load_csv_file(dir) opens exactly <dir>languages/<lang>/{hints,ui,uimain}.csv
 *      with fopen + fgets(5000). initialize_stuff calls it for patch/, then
 *      Application::OneTimeSceneInit for patch/Modules/Native/ (same order on hot reload).
 *    - Each line is "key|text": key = bytes before the first '|', text = up to len-1 (the
 *      last byte, normally '\n', is dropped; with CRLF the '\r' stays in the text, as it
 *      always has). One leading and one trailing '"' are stripped. No BOM handling. Lines
 *      without '|' are ignored. A key seen again overwrites the earlier text.
 *    - Game_string::get_text and Sentence::get_text look their id (str_..., dlga_...) up in
 *      the same table, so a module ui.csv row overrides strings.txt/conversation.txt text.
 *    - Nothing ever opens dialogs.csv, game_strings.csv etc. (no such names in the binary,
 *      no directory scan), so without help a non-English language shows English module text.
 *      The generated module ui.csv therefore also concatenates the module's translation csvs.
 *
 *    The merged file is rebuilt only when its stamp (<out>.stamp: hash of our rows and of the
 *    inputs' size/mtime, plus the output size) does not match. Writes go to <out>.tmp first.
 *
 * 2) vtext_patch(): hooks rglKeys::get_key_description(int) (Controls tab key list, battle
 *    order panel "<key> - <order>") to return Vita button names in the current language.
 *    so_patch() in patch.c calls it after lang_patch() (declared weak there). The engine
 *    stores LT in key slot 105 and RT in 104 (read_android_input_events: AKEYCODE_BUTTON_L2
 *    and AXIS_LTRIGGER both land in slot 105), so 105 = Vita L, 104 = Vita R.
 *
 * 3) vtext_lang(): the language chosen in DATA_PATH "language.txt" ("en" if missing).
 */

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>

#ifdef VTEXT_HOST_TEST
#include <unistd.h>
#define vt_log(...) printf(__VA_ARGS__)
#define vt_mkdir(p) mkdir((p), 0777)
#define vt_sleep() usleep(1000)
#else
#include <psp2/io/stat.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/clib.h>
#include <so_util/so_util.h>
#define vt_log(...) sceClibPrintf(__VA_ARGS__)
#define vt_mkdir(p) sceIoMkdir((p), 0777)
#define vt_sleep() sceKernelDelayThread(1000)
#endif

#include "vtext_table.h"

#ifdef VTEXT_HOST_TEST
#define vt_fopen fopen
#define vt_stat stat
#else
#include "obbio.h" /* the game's csvs may be in the OBB */
#define vt_fopen vio_fopen
#define vt_stat vio_stat
#endif
#ifdef VTEXT_HOST_TEST
#define port_flag(n) 0
#else
#include "bootcuts.h"
#endif

#ifndef DATA_PATH
#define DATA_PATH "ux0:data/warband/"
#endif

#define VT_FORMAT  3          /* bump when the output format/logic changes */
#define VT_LINE    8192       /* engine reads 5000 bytes per line */
#define VT_IOBUF   (32 * 1024)
#define VT_NROWS   (sizeof(vtext_rows) / sizeof(vtext_rows[0]))
#define VT_MAXIN   20
#define VT_PATH    256

/* Module translation csvs (the PC game's set); only existing ones are used. */
static const char *const vt_module_csvs[] = {
    "dialogs.csv", "factions.csv", "game_menus.csv", "game_strings.csv", "info_pages.csv",
    "item_kinds.csv", "item_modifiers.csv", "parties.csv", "party_templates.csv",
    "quests.csv", "quick_strings.csv", "skills.csv", "skins.csv", "troops.csv",
};

/* ------------------------------------------------------------------------- */

static volatile int vt_lock_word;
static void vt_lock(void) { while (__sync_lock_test_and_set(&vt_lock_word, 1)) vt_sleep(); }
static void vt_unlock(void) { __sync_lock_release(&vt_lock_word); }

static uint32_t fnv(uint32_t h, const void *p, size_t n) {
    const unsigned char *c = p;
    while (n--) { h ^= *c++; h *= 16777619u; }
    return h;
}
static uint32_t fnv_s(uint32_t h, const char *s) { return fnv(h, s, strlen(s) + 1); }

/* Per-launch memo: output path -> 1 (use it) / -1 (failed, use the original). */
static struct { char out[VT_PATH]; int state; } vt_memo[8];

static int memo_get(const char *out) {
    for (int i = 0; i < 8; i++)
        if (vt_memo[i].state && strcmp(vt_memo[i].out, out) == 0)
            return vt_memo[i].state;
    return 0;
}
static void memo_set(const char *out, int st) {
    for (int i = 0; i < 8; i++)
        if (!vt_memo[i].state) {
            snprintf(vt_memo[i].out, sizeof(vt_memo[i].out), "%s", out);
            vt_memo[i].state = st;
            return;
        }
}

/* ------------------------------------------------------------------------- */
/* Request parsing                                                           */

struct vt_req {
    int kind;
    char lang[4];
    const char *rel;  /* path relative to DATA_PATH */
};

static int vt_parse(const char *path, struct vt_req *rq) {
    size_t dl = strlen(DATA_PATH);
    if (strncmp(path, DATA_PATH, dl) != 0)
        return 0;
    const char *r = path + dl;
    if (strncmp(r, "patch/", 6) != 0)
        return 0;
    const char *l = strstr(r, "languages/");
    if (!l)
        return 0;
    const char *lg = l + 10;
    int i = 0;
    while (i < 3 && lg[i] >= 'a' && lg[i] <= 'z')
        i++;
    if (i < 2 || lg[i] != '/')
        return 0;
    const char *name = lg + i + 1;
    if (l == r + 6) {                                   /* patch/languages/<lang>/ */
        if (strcmp(name, "ui.csv") == 0)
            rq->kind = VT_UI;
        else if (strcmp(name, "hints.csv") == 0)
            rq->kind = VT_HINT;
        else
            return 0;
    } else if (strncmp(r + 6, "Modules/", 8) == 0) {    /* patch/Modules/<m>/languages/<lang>/ */
        const char *m = r + 14, *sl = strchr(m, '/');
        if (!sl || sl == m || sl + 1 != l || strcmp(name, "ui.csv") != 0)
            return 0;
        rq->kind = VT_MOD;
    } else
        return 0;
    memcpy(rq->lang, lg, i);
    rq->lang[i] = 0;
    rq->rel = r;
    return 1;
}

static int is_cjk(const char *lang) {
    return !strcmp(lang, "cns") || !strcmp(lang, "cnt") || !strcmp(lang, "ja");
}

/* ------------------------------------------------------------------------- */
/* Building                                                                  */

static char vt_line[VT_LINE];
static char vt_conv[VT_LINE + 8];
static unsigned char vt_used[VT_NROWS ? VT_NROWS : 1];

struct vt_job {
    const struct vt_req *rq;
    int sel[VT_NROWS ? VT_NROWS : 1];   /* indexes into vtext_rows */
    int nsel;
    int typo;                           /* replace typographic punctuation */
    const char *eol;                    /* line ending for lines we add */
};

static int find_row(const struct vt_job *jb, const char *key, size_t klen) {
    for (int i = 0; i < jb->nsel; i++) {
        const char *k = vtext_rows[jb->sel[i]].key;
        if (k[0] == key[0] && strlen(k) == klen && memcmp(k, key, klen) == 0)
            return i;
    }
    return -1;
}

/* Replace – — ‘ ’ “ ” … (the default font has none of them). A quote created at the start
 * of the text (or at its end when the line ends in a bare '\n') is doubled, because the
 * engine strips one there.                                                              */
static size_t typo_fix(const char *s, size_t n, char *o, int lf_end) {
    size_t j = 0;
    int first_q = 0, last_q = 0;
    for (size_t i = 0; i < n;) {
        unsigned char c = s[i];
        if (c == 0xE2 && i + 2 < n && (unsigned char)s[i + 1] == 0x80) {
            unsigned char d = s[i + 2];
            const char *rep = NULL;
            if (d == 0x93 || d == 0x94) rep = "-";
            else if (d == 0x98 || d == 0x99) rep = "'";
            else if (d == 0x9C || d == 0x9D) rep = "\"";
            else if (d == 0xA6) rep = "...";
            if (rep) {
                if (rep[0] == '"') {
                    if (j == 0) first_q = 1;
                    if (i + 3 == n) last_q = 1;
                }
                size_t rl = strlen(rep);
                memcpy(o + j, rep, rl);
                j += rl;
                i += 3;
                continue;
            }
        }
        o[j++] = (char)c;
        i++;
    }
    if (first_q) {
        memmove(o + 1, o, j);
        o[0] = '"';
        j++;
    }
    if (last_q && lf_end)
        o[j++] = '"';
    return j;
}

/* Stream one csv into out. Returns 0 on error. */
static int vt_stream(FILE *out, const char *in, struct vt_job *jb) {
    FILE *f = vt_fopen(in, "rb");
    if (!f)
        return 0;
    setvbuf(f, NULL, _IOFBF, VT_IOBUF);
    int first = 1, cont = 0;
    while (fgets(vt_line, sizeof(vt_line), f)) {
        size_t len = strlen(vt_line);
        char *s = vt_line;
        if (first) {
            first = 0;
            if (len >= 3 && (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF) {
                s += 3;
                len -= 3;
            }
        }
        int complete = len > 0 && s[len - 1] == '\n';
        if (cont || (!complete && !feof(f))) {
            /* Part of an over-long line: copy as is (the engine would split it anyway). */
            fwrite(s, 1, len, out);
            cont = !complete;
            continue;
        }
        /* Split off the line ending; the last line may have none. */
        const char *eol = "";
        size_t n = len;
        if (n && s[n - 1] == '\n') {
            n--;
            eol = "\n";
            if (n && s[n - 1] == '\r') {
                n--;
                eol = "\r\n";
            }
        }
        if (!*eol)
            eol = jb->eol[0] ? jb->eol : "\n";   /* terminate it, or the engine drops its last byte */
        else if (jb->eol[0] == 0)
            jb->eol = eol;
        char *bar = memchr(s, '|', n);
        if (!bar) {
            fwrite(s, 1, n, out);
            fputs(eol, out);
            continue;
        }
        size_t klen = bar - s;
        int r = klen ? find_row(jb, s, klen) : -1;
        if (r >= 0) {
            const struct vtext_row *row = &vtext_rows[jb->sel[r]];
            vt_used[r] = 1;
            if (row->text) {
                fwrite(s, 1, klen + 1, out);
                fputs(row->text, out);
                fputs(eol, out);
            }
            continue;
        }
        if (jb->typo) {
            size_t tl = n - klen - 1;
            size_t cl = typo_fix(bar + 1, tl, vt_conv, eol[0] == '\n');
            fwrite(s, 1, klen + 1, out);
            fwrite(vt_conv, 1, cl, out);
            fputs(eol, out);
        } else {
            fwrite(s, 1, n, out);
            fputs(eol, out);
        }
    }
    int ok = !ferror(f);
    fclose(f);
    return ok;
}

static void vt_mkdirs(const char *path) {
    char d[VT_PATH];
    snprintf(d, sizeof(d), "%s", path);
    char *c = strchr(d, ':');
    for (char *p = c ? c + 1 : d; *p; p++) {
        if (*p == '/' && p > d && p[-1] != ':') {
            *p = 0;
            vt_mkdir(d);
            *p = '/';
        }
    }
}

static int file_stat(const char *p, long *size, long *mtime) {
    struct stat st;
    if (vt_stat(p, &st) != 0 || !S_ISREG(st.st_mode))
        return 0;
    *size = (long)st.st_size;
    *mtime = (long)st.st_mtime;
    return 1;
}

static int read_stamp(const char *sp, uint32_t *hash, long *size) {
    FILE *f = fopen(sp, "rb");
    if (!f)
        return 0;
    char b[64] = { 0 };
    size_t n = fread(b, 1, sizeof(b) - 1, f);
    fclose(f);
    b[n] = 0;
    unsigned long h;
    long sz;
    if (sscanf(b, "%lx %ld", &h, &sz) != 2)
        return 0;
    *hash = (uint32_t)h;
    *size = sz;
    return 1;
}

/* Returns 1 if out is ready, 0 to use the original. */
static int vt_make(const char *path, const struct vt_req *rq, const char *out) {
    static struct vt_job jb;
    memset(&jb, 0, sizeof(jb));
    jb.rq = rq;
    jb.typo = !is_cjk(rq->lang);
    jb.eol = "";
    /* with nocheat the Options row stays "Report Casualties" (options_patch.c), so keep its label */
    int nocheat = port_flag("nocheat");
    for (unsigned i = 0; i < VT_NROWS; i++)
        if (vtext_rows[i].kind == rq->kind && strcmp(vtext_rows[i].lang, rq->lang) == 0 &&
            !(nocheat && !strcmp(vtext_rows[i].key, "ui_report_casualties")))
            jb.sel[jb.nsel++] = (int)i;

    /* Inputs */
    static char inputs[VT_MAXIN][VT_PATH];
    int nin = 0;
    long sz, mt;
    uint32_t h = fnv(2166136261u, "vtext", 5);
    h = fnv(h, &(int){ VT_FORMAT }, sizeof(int));
    h = fnv_s(h, rq->rel);
    if (rq->kind == VT_MOD) {
        size_t dl = strlen(path) - 6; /* strip "ui.csv" */
        if (file_stat(path, &sz, &mt))
            snprintf(inputs[nin++], VT_PATH, "%s", path);
        for (unsigned i = 0; i < sizeof(vt_module_csvs) / sizeof(vt_module_csvs[0]) && nin < VT_MAXIN; i++) {
            if (dl + strlen(vt_module_csvs[i]) >= VT_PATH)
                return 0;
            snprintf(inputs[nin], VT_PATH, "%.*s%s", (int)dl, path, vt_module_csvs[i]);
            if (file_stat(inputs[nin], &sz, &mt))
                nin++;
        }
        if (jb.nsel == 0 && nin == 0)
            return 0;
    } else {
        if (jb.nsel == 0 || !file_stat(path, &sz, &mt))
            return 0;
        snprintf(inputs[nin++], VT_PATH, "%s", path);
    }
    for (int i = 0; i < nin; i++) {
        file_stat(inputs[i], &sz, &mt);
        h = fnv_s(h, inputs[i]);
        h = fnv(h, &sz, sizeof(sz));
        h = fnv(h, &mt, sizeof(mt));
    }
    for (int i = 0; i < jb.nsel; i++) {
        const struct vtext_row *r = &vtext_rows[jb.sel[i]];
        h = fnv_s(h, r->key);
        h = r->text ? fnv_s(h, r->text) : fnv(h, "\1", 1);
    }

    char sp[VT_PATH + 8], tmp[VT_PATH + 8];
    snprintf(sp, sizeof(sp), "%s.stamp", out);
    snprintf(tmp, sizeof(tmp), "%s.tmp", out);
    uint32_t oh;
    long osz;
    if (read_stamp(sp, &oh, &osz) && oh == h && file_stat(out, &sz, &mt) && sz == osz)
        return 1;

    /* Build */
    vt_mkdirs(out);
    remove(tmp);
    FILE *o = fopen(tmp, "wb");
    if (!o)
        return 0;
    setvbuf(o, NULL, _IOFBF, VT_IOBUF);
    /* A first line without '|' is ignored by the engine: say where this came from. */
    fputs("vtext: generated by the Vita port from the game's own files, rebuilt automatically\n", o);
    memset(vt_used, 0, sizeof(vt_used));
    int ok = 1;
    for (int i = 0; i < nin && ok; i++) {
        ok = vt_stream(o, inputs[i], &jb);
        if (!ok)
            vt_log("[vtext] read failed: %s\n", inputs[i]);
    }
    int appended = 0;
    for (int i = 0; i < jb.nsel && ok; i++) {
        const struct vtext_row *r = &vtext_rows[jb.sel[i]];
        if (vt_used[i] || !r->text)
            continue;
        fputs(r->key, o);
        fputc('|', o);
        fputs(r->text, o);
        fputc('\n', o);
        appended++;
    }
    if (ferror(o))
        ok = 0;
    if (fclose(o) != 0)
        ok = 0;
    if (!ok || !file_stat(tmp, &sz, &mt)) {
        remove(tmp);
        return 0;
    }
    remove(out);
    if (rename(tmp, out) != 0) {
        remove(tmp);
        return 0;
    }
    FILE *s = fopen(sp, "wb");
    if (s) {
        fprintf(s, "%08lx %ld\n", (unsigned long)h, sz);
        fclose(s);
    }
    int replaced = 0;
    for (int i = 0; i < jb.nsel; i++)
        replaced += vt_used[i];
    vt_log("[vtext] built %s: %d inputs, %d rows replaced, %d appended, %d bytes\n",
           out, nin, replaced, appended, (int)sz);
    return 1;
}

const char *vtext_redirect(const char *path, char *buf, size_t n) {
    struct vt_req rq;
    if (!path || !buf || !strstr(path, "languages/") || !vt_parse(path, &rq))
        return path;
    char out[VT_PATH];
    int len = snprintf(out, sizeof(out), "%svtext/%s", DATA_PATH, rq.rel);
    if (len < 0 || (size_t)len >= sizeof(out) || (size_t)len >= n)
        return path;
    vt_lock();
    int st = memo_get(out);
    if (!st) {
        st = vt_make(path, &rq, out) ? 1 : -1;
        memo_set(out, st);
    }
    vt_unlock();
    if (st != 1)
        return path;
    memcpy(buf, out, (size_t)len + 1);
    return buf;
}

/* ------------------------------------------------------------------------- */
/* Language                                                                  */

const char *vtext_lang(void) {
    static char lang[4];
    static volatile int done;
    if (!done) {
        char b[8] = { 0 };
        FILE *f = fopen(DATA_PATH "language.txt", "rb");
        size_t n = f ? fread(b, 1, sizeof(b) - 1, f) : 0;
        if (f)
            fclose(f);
        size_t i = 0;
        while (i < n && i < 3 && b[i] >= 'a' && b[i] <= 'z')
            i++;
        if (i >= 2 && (i == n || b[i] == '\r' || b[i] == '\n' || b[i] == ' ')) {
            memcpy(lang, b, i);
            lang[i] = 0;
        } else
            strcpy(lang, "en");
        done = 1;
    }
    return lang;
}

#ifndef VTEXT_HOST_TEST
/* ------------------------------------------------------------------------- */
/* rglKeys::get_key_description hook                                         */

extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);

/* rglString: +4 char *, +8 capacity, +12 length, +16 inline buffer[128]. */
static void *(*rglstr_ctor)(void *s, const char *c);           /* _ZN9rglStringC1EPKc */
static void *(*gkd_orig)(void *out, void *self, int code);
static const uint8_t *lang_mgr;                                 /* language_manager */

static int lang_is_tr(void) {
    if (lang_mgr) {
        const uint8_t *s = lang_mgr + 0x1f6bc;                  /* Language_Manager language */
        const char *c = *(const char *const *)(s + 4);
        int l = *(const int *)(s + 12);
        if (c && l >= 2 && l <= 3)
            return c[0] == 't' && c[1] == 'r' && l == 2;
    }
    const char *v = vtext_lang();
    return v[0] == 't' && v[1] == 'r' && v[2] == 0;
}

/* rglString rglKeys::get_key_description(int): r0 = result, r1 = this, r2 = code. */
static void *gkd_hook(void *out, void *self, int code) {
    for (unsigned i = 0; i < sizeof(vtext_keys) / sizeof(vtext_keys[0]); i++)
        if (vtext_keys[i].code == code) {
            rglstr_ctor(out, lang_is_tr() ? vtext_keys[i].tr : vtext_keys[i].en);
            return out;
        }
    return gkd_orig(out, self, code);
}

void vtext_patch(void) {
    rglstr_ctor = (void *)so_symbol(&so_mod, "_ZN9rglStringC1EPKc");
    lang_mgr = (const uint8_t *)so_symbol(&so_mod, "language_manager");
    uintptr_t f = so_symbol(&so_mod, "_ZN7rglKeys19get_key_descriptionEi");
    /* push {r4, r5, fp, lr}; mov r4, r0 */
    static const uint32_t ex[2] = { 0xE92D4830, 0xE1A04000 };
    if (f && rglstr_ctor)
        gkd_orig = (void *)make_trampoline(f, (uintptr_t)&gkd_hook, ex);
    vt_log("[vtext] key names hook %s (lang file: %s)\n", gkd_orig ? "on" : "OFF", vtext_lang());
}
#endif
