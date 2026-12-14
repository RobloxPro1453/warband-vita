/*
 * hiresgear.c -- sharper textures for what the camera sees up close
 *
 * Default ON: gear 512, trees 1024, heraldic tableaus /2 ('tab').
 * Off when Options > "High Quality Textures" is unchecked, i.e. rgl_config.txt has
 * use_pixel_shaders = 0 (options_patch.c). That field has no reader in the engine;
 * hiresgear_patch runs before the engine parses rgl_config, so the text file is read
 * here. A missing file or key counts as ON (engine default 1). Takes effect at boot.
 * Test override: ux0:data/warband/hiresgear, if present, wins and its words below
 * select the set (an empty file = gear 512 + trees, no tab, the first default).
 *
 * Why gear is blurry: rgl_config texture_detail is 0, so rglTexture::init_Imp
 * (0x2122e0) asks d3dx_create_texture_from_file (0x1dc0fc) to skip p = 2 mip
 * levels of every texture without brf flags &3. A 512 px shield or face is
 * uploaded at 128 px, a 1024 px one at 256, before the port's TEX_MAX (256)
 * check in glCompressedTexImage2D_warband even runs. Raising TEX_MAX alone
 * changes nothing for gear.
 *
 * What the switch does, per texture name (basename of the d3dx path):
 *  - d3dx trampoline: p (10th argument, the engine's level skip) becomes 0
 *    and a per-call cap is set for the upload (hiresgear_cap(), read by
 *    tex_upload in warband.c on the same thread, inside the same d3dx call).
 *  - texpack.bin stores only the levels from the 256 px one down. A name whose
 *    cap is above 256 skips the pack (texpack.c asks hiresgear_cap()) and is
 *    read whole from the card (main/Textures, or vtex/ for trees.dds).
 *    Caps of 256 still use the pack: the levels it lacks are exactly the ones
 *    tex_upload drops.
 *  - Optional 'tab': heraldic shield / armor tableaus render into half their
 *    base size instead of a quarter (Tableau_material::create_material_instance
 *    at 0x234828 divides by 4 when texture_detail < 25).
 *
 * File content (whitespace separated, any order, empty file = defaults):
 *   256 | 512 | 1024  cap for the gear set (default 512)
 *   armor             faces, hair, helmets, 512/256 px body armor at 256 (pack, no boot cost)
 *   tab               heraldic tableaus /2, their bases at 256, banners_* at the gear cap
 *   notrees           leave trees.dds (world map and scene trees) as it is
 *
 * Flora and sky (ON with hiresgear in either mode; each has its own off switch file in
 * ux0:data/warband/, read through port_flag()):
 *   flora256  nohg_flora256  bark, bushes and tree diffuse textures in the pack at 256
 *                            (14 textures, +456 KB, from the pack: no boot read)
 *   flora512  nohg_flora512  grass and bushes atlases (vtex 1024 copies) and tree_a/c/e/f at 512
 *                            (6 textures, +448 KB; from hgpack.bin, else the card like gear)
 *   sky       nohg_sky       the six skybox_* at 512 (+736 KB). Their vtex copies are 256x128, so
 *                            io.c tex_redirect serves main/Textures for a skybox while the cap is
 *                            above 256; skybox_clearday has no mips and goes through tex_upload's
 *                            mipless branch, which now takes the cap too.
 *   flora512 and sky come from ux0:data/warband/hgpack.bin (io.c, texpack.c hgpack_serve) when
 *   it is there and noboot_hgpack is not; the nohg_ switches still decide the cap, and so what is read.
 *   Exact names only: bark* or tree_* prefixes would catch normal maps (bark_palm_n).
 *
 * Log: "[tex] hiresgear on (options|file): ..." or "[tex] hiresgear off (options)" at start, a few per-texture lines, and
 * "[tex] hiresgear: N textures, +K KB" when boot loading ends (again for any
 * texture loaded later). K is the GPU size of the raised chains minus what the
 * same textures take with the switch off (DXT block bytes, full chain).
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <so_util/so_util.h>

#include "bootcuts.h"
#include "loadprof.h"

extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);
extern volatile int port_boot_done; /* bootload.c */
int texpack_mipcut_arm(unsigned p); /* texpack.c, mipcut */
void texpack_mipcut_disarm(void);

#define HG_FILE "ux0:data/warband/hiresgear"
#define CFG_FILE "ux0:data/warband/rgl_config.txt"
#define CFG_KEY "use_pixel_shaders" /* Options "High Quality Textures", options_patch.c */
#define TEX_MAX_DEFAULT 256 /* warband.c TEX_MAX */

enum { G_GEAR = 1, G_TREES, G_ARMOR, G_TABBASE, G_BANNER, G_FLORA256, G_FLORA512, G_SKY, G_N };

/* Exact basenames without ".dds"; a trailing '*' is a prefix. Lists from the
 * texture analysis (brf materials of the item meshes). Normal and
 * specular maps are left out on purpose (+15 MB at 512). */
static const struct { const char *n; uint8_t g; } names[] = {
    /* shields (not heraldic), weapons, horses: +480 / +896 / +1760 KB at 512 */
    { "shields", G_GEAR }, { "shields_b", G_GEAR }, { "arena_shields", G_GEAR },
    { "weapons1", G_GEAR }, { "weapons2", G_GEAR }, { "weapons3", G_GEAR },
    { "crossbow_a", G_GEAR }, { "crossbow_b", G_GEAR }, { "missiles", G_GEAR },
    { "arabian_horse_a", G_GEAR }, { "arabian_horse_b", G_GEAR }, { "charger", G_GEAR },
    { "courser", G_GEAR }, { "horse_b", G_GEAR }, { "hunting_horse", G_GEAR },
    { "saddle_horse", G_GEAR }, { "steppe_horse", G_GEAR }, { "sumpter_horse", G_GEAR },
    { "warhorse_new", G_GEAR }, { "warhorse_sarranid", G_GEAR }, { "warhorse_steppe", G_GEAR },
    /* world map trees (map_tree_a..q) and scene trees share this 2048 atlas: +640 KB at 1024 */
    { "trees", G_TREES },
    /* 'armor': +2568 KB (512 px originals 128 -> 256, 256 px ones 64 -> 256) */
    { "arena_armor*", G_ARMOR }, { "arena_tunic*", G_ARMOR }, { "blue_dress", G_ARMOR },
    { "bride_dress", G_ARMOR }, { "costumes1", G_ARMOR }, { "costumes4", G_ARMOR },
    { "costumes5", G_ARMOR }, { "costumes8", G_ARMOR }, { "fur_coat", G_ARMOR },
    { "hauberk", G_ARMOR }, { "head_wrapping", G_ARMOR }, { "lamellar_armor_b", G_ARMOR },
    { "lamellar_armor_c", G_ARMOR }, { "lamellar_leather", G_ARMOR }, { "light_mail_and_plate", G_ARMOR },
    { "mail_and_plate", G_ARMOR }, { "nobleman_outfit_b", G_ARMOR }, { "peasant_dress_b", G_ARMOR },
    { "player_chest", G_ARMOR }, { "ragged_outfit_a", G_ARMOR }, { "sarranid_cloth_robe_b", G_ARMOR },
    { "tribal_warrior_outfit_a", G_ARMOR }, { "tulbent", G_ARMOR }, { "tulbent_b", G_ARMOR },
    { "helmets", G_ARMOR }, { "helmets_all", G_ARMOR }, { "helmets_d", G_ARMOR }, { "helmets_new_*", G_ARMOR },
    { "hair_blonde", G_ARMOR }, { "manface_*", G_ARMOR }, { "womanface_*", G_ARMOR },
    /* 'tab': +768 (bases) +296 (heraldic armor) +~1000 (banners at 512) KB, plus the larger RTs */
    { "tableau_shield_*", G_TABBASE }, { "heraldic_armor_*", G_TABBASE }, { "banners_*", G_BANNER },
    /* flora at 256 (pack): bark_c +40, bushes/vine/trees +320, bark +96 KB */
    { "bark_c", G_FLORA256 }, { "bushes_b", G_FLORA256 }, { "bush_a", G_FLORA256 }, { "bush_b", G_FLORA256 },
    { "bush_c", G_FLORA256 }, { "vine", G_FLORA256 }, { "desert_trees", G_FLORA256 }, { "tree_new_a", G_FLORA256 },
    { "tree_new_b", G_FLORA256 }, { "tree_new_c", G_FLORA256 }, { "tree_b", G_FLORA256 }, { "bark", G_FLORA256 },
    { "bark_b", G_FLORA256 }, { "bark_palm", G_FLORA256 },
    /* flora at 512: grass +64, bushes +128 (vtex 1024 copies), tree_a/c/e/f +256 KB (card) */
    { "grass", G_FLORA512 }, { "bushes", G_FLORA512 }, { "tree_a", G_FLORA512 }, { "tree_c", G_FLORA512 },
    { "tree_e", G_FLORA512 }, { "tree_f", G_FLORA512 },
    /* sky at 512: +736 KB (1024x512 DXT3, today 256x128 vtex copies) */
    { "skybox_clearday", G_SKY }, { "skybox_cloud_1", G_SKY }, { "skybox_cloud_2", G_SKY },
    { "skybox_night_1", G_SKY }, { "skybox_night_2", G_SKY }, { "skybox_sunset_1", G_SKY },
};

static int hg_on;          /* hiresgear wanted (options or file) and the d3dx hook is in */
static int hg_level = 512; /* gear cap */
static int hg_armor, hg_tab, hg_trees = 1;
static int hg_flora256 = 1, hg_flora512 = 1, hg_sky = 1; /* nohg_<name> turns one off */

/* Set for the duration of one d3dx call on one thread. */
static volatile int hg_cap;
static volatile SceUID hg_tid;
static unsigned hg_origp;
static int hg_seen;
static const char *hg_name;
static int hg_grp;

static unsigned hg_n, hg_reported, hg_bypass;
static uint64_t hg_extra; /* bytes */
static unsigned g_n[G_N];   /* per group: textures and extra bytes (flora/sky report) */
static uint32_t g_extra[G_N];
static unsigned tab_n, tab_kb;

static int (*d3dx_orig)(void *self, const char *name, unsigned w, unsigned h, unsigned mips, unsigned long usage,
                        int fmt, int pool, unsigned long filter, unsigned long mipfilter, unsigned colorkey,
                        unsigned *out);
static void *(*cmi_orig)(uint8_t *tm, const int *key);
static uintptr_t cfg; /* rgl_config: +0xa0 texture_detail */

static int texture_detail(void) {
    return cfg ? *(volatile int *)(cfg + 0xa0) : -1;
}

static int group_of(const char *b) {
    char n[64];
    size_t l = strlen(b);
    if (l >= sizeof(n))
        return 0;
    memcpy(n, b, l + 1);
    if (l > 4 && !strcasecmp(n + l - 4, ".dds"))
        n[l - 4] = 0;
    /* prefixes must not catch the normal/specular maps next to a diffuse */
    for (char *c = n; *c; c++)
        if (!strncasecmp(c, "normal", 6) || !strncasecmp(c, "specular", 8) || !strncasecmp(c, "_spec", 5) ||
            !strncasecmp(c, "bump", 4))
            return 0;
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        const char *p = names[i].n;
        size_t k = strlen(p);
        if (p[k - 1] == '*' ? !strncasecmp(n, p, k - 1) : !strcasecmp(n, p))
            return names[i].g;
    }
    return 0;
}

static int cap_for(int g) {
    switch (g) {
    case G_GEAR: return hg_level;
    case G_TREES: return hg_trees ? 1024 : 0;
    case G_ARMOR: return hg_armor ? 256 : 0;
    case G_TABBASE: return hg_tab ? 256 : 0;
    case G_BANNER: return hg_tab ? hg_level : 0;
    case G_FLORA256: return hg_flora256 ? 256 : 0;
    case G_FLORA512: return hg_flora512 ? 512 : 0;
    case G_SKY: return hg_sky ? 512 : 0;
    }
    return 0;
}

/* Called by tex_upload at level 0 and by the texpack hook: the cap for the
 * texture being created on this thread, 0 for "not a hiresgear texture". */
int hiresgear_cap(void) {
    if (!hg_on || !hg_cap)
        return 0;
    return hg_tid == sceKernelGetThreadId() ? hg_cap : 0;
}

/* io.c hgstream_start: the cap a d3dx call for this basename would get (0: none). */
int hiresgear_name_cap(const char *name) {
    int g = hg_on && name ? group_of(name) : 0;
    return g ? cap_for(g) : 0;
}

void hiresgear_bypass_pack(void) {
    hg_bypass++;
}

static int shrink(int w, int h, int mx) {
    int s = 0;
    while (((w >> s) > mx || (h >> s) > mx) && (w >> s) > 4 && (h >> s) > 4)
        s++;
    return s;
}

static uint32_t chain(int w, int h, int bpb, int flat) {
    uint32_t sz = 0;
    for (;;) {
        sz += (uint32_t)((w + 3) / 4) * ((h + 3) / 4) * bpb;
        if (flat || (w <= 1 && h <= 1))
            break;
        w = w > 1 ? w / 2 : 1;
        h = h > 1 ? h / 2 : 1;
    }
    return sz;
}

static void report(void) {
    sceClibPrintf("[tex] hiresgear: %u textures, +%u KB (pack bypass %u, texture_detail %d)\n", hg_n,
                  (unsigned)(hg_extra >> 10), hg_bypass, texture_detail());
    if (hg_flora256 || hg_flora512 || hg_sky)
        sceClibPrintf("[tex] hiresgear C31: flora256 %u +%u KB, flora512 %u +%u KB, sky %u +%u KB\n", g_n[G_FLORA256],
                      g_extra[G_FLORA256] >> 10, g_n[G_FLORA512], g_extra[G_FLORA512] >> 10, g_n[G_SKY],
                      g_extra[G_SKY] >> 10);
    hg_reported = 1;
}

/* tex_upload, level 0 of a hiresgear texture: w,h is the file's level 0
 * (p = 0), s the halvings tex_upload chose with our cap. flat: a file without mips
 * (tex_upload's mipless branch, one level uploaded, e.g. skybox_clearday). */
void hiresgear_note(unsigned fmt, int w, int h, int s, int flat) {
    int bpb = (fmt == 0x83F0 || fmt == 0x83F1) ? 8 : 16;
    int p = (int)hg_origp, wd = w >> p, hd = h >> p;
    if (wd < 1) wd = 1;
    if (hd < 1) hd = 1;
    int sd = shrink(wd, hd, TEX_MAX_DEFAULT);
    uint32_t now = chain(w >> s, h >> s, bpb, flat), def = chain(wd >> sd, hd >> sd, bpb, flat);
    hg_seen = 1;
    hg_n++;
    if (now > def)
        hg_extra += now - def;
    if (hg_grp > 0 && hg_grp < G_N) {
        g_n[hg_grp]++;
        if (now > def)
            g_extra[hg_grp] += now - def;
    }
    if (hg_n <= 12)
        sceClibPrintf("[tex] hires %s p %u->0 %dx%d -> %dx%d (off %dx%d) +%u KB\n", hg_name ? hg_name : "?", hg_origp,
                      w, h, w >> s, h >> s, wd >> sd, hd >> sd, now > def ? (now - def) >> 10 : 0);
    if (port_boot_done && hg_reported)
        report(); /* loaded after boot: keep the total current */
}

void hiresgear_boot_done(void) {
    if (hg_on)
        report();
}

static int d3dx_hook(void *self, const char *name, unsigned w, unsigned h, unsigned mips, unsigned long usage, int fmt,
                     int pool, unsigned long filter, unsigned long mipfilter, unsigned colorkey, unsigned *out) {
    static unsigned calls;
    const char *b = name ? name : "";
    for (const char *c = b; *c; c++)
        if (*c == '/' || *c == '\\')
            b = c + 1;
    if (calls++ < 3)
        sceClibPrintf("[tex] d3dx p=%lu texture_detail=%d %s\n", mipfilter, texture_detail(), b);
    int grp = hg_on ? group_of(b) : 0;
    int cap = grp ? cap_for(grp) : 0;
    /* The hg_* state below is one set for one call: a second thread that comes here while another is
     * inside its hiresgear call (d3dx runs on several threads, see texpack.c mipcut) used to overwrite
     * it and clear it under the first. It now loads this texture the default way instead. */
    if (!cap || mipfilter > 8 || !__sync_bool_compare_and_swap(&hg_tid, 0, sceKernelGetThreadId())) {
        /* mipcut: the loader drops the first p levels itself (texpack.c), d3dx skips none */
        if (mipfilter >= 1 && mipfilter <= 8 && texpack_mipcut_arm((unsigned)mipfilter)) {
            int r = d3dx_orig(self, name, w, h, mips, usage, fmt, pool, filter, 0, colorkey, out);
            texpack_mipcut_disarm();
            return r;
        }
        return d3dx_orig(self, name, w, h, mips, usage, fmt, pool, filter, mipfilter, colorkey, out);
    }
    hg_origp = (unsigned)mipfilter;
    hg_name = b;
    hg_grp = grp;
    hg_seen = 0;
    hg_cap = cap;
    int r = d3dx_orig(self, name, w, h, mips, usage, fmt, pool, filter, 0, colorkey, out);
    hg_cap = 0;
    hg_name = NULL;
    hg_grp = 0;
    if (!hg_seen) {
        static int warned;
        if (warned++ < 4)
            sceClibPrintf("[tex] hiresgear: %s had no compressed level 0 (r=%d)\n", b, r);
    }
    __sync_synchronize();
    hg_tid = 0; /* last: the next thread starts from cleared state */
    return r;
}

/* Base size (+0x98/+0x9c) doubled around the call: the /4 rule then gives
 * base/2 in +0xa0/+0xa4 and the RT request. Restored right after. Only for
 * bases up to 512 (shields, heraldic armor, banners), not portraits. */
/* memgov.c: in sieges, towns and under memory pressure new tableau render targets keep the
 * engine's own /4 size (a quarter of the /2 memory). Off: nogov_tablow (memgov.c never sets it). */
volatile int gov_tab_low;
static unsigned tab_low_n, tab_low_kb;
void memgov_tab_created(void *mat); /* memgov.c: tableau RT materials it may free when pooled */
static void *cmi_body(uint8_t *tm, const int *key);
static void *cmi_hook(uint8_t *tm, const int *key) {
    int lp_t = lp_enter(LPB_MATINST); /* [loadprof] */
    void *r = cmi_body(tm, key);
    lp_leave(lp_t);
    return r;
}
static void *cmi_body(uint8_t *tm, const int *key) {
    int *bw = (int *)(tm + 0x98), *bh = (int *)(tm + 0x9c);
    int w = *bw, h = *bh, td = texture_detail();
    if (td < 0 || td >= 25 || w <= 0 || h <= 0 || w > 512 || h > 512)
        return cmi_orig(tm, key);
    if (gov_tab_low) {
        void *r = cmi_orig(tm, key);
        memgov_tab_created(r);
        int rw = *(int *)(tm + 0xa0), rh = *(int *)(tm + 0xa4);
        tab_low_n++;
        tab_low_kb += (unsigned)(rw * rh * 4) >> 10;
        if (tab_low_n <= 4 || (tab_low_n & 31) == 0)
            sceClibPrintf("[gov] tableau rt %dx%d (base %dx%d, low-res), %u low-res so far, %u KB\n", rw, rh, w, h,
                          tab_low_n, tab_low_kb);
        return r;
    }
    *bw = w * 2;
    *bh = h * 2;
    void *r = cmi_orig(tm, key);
    *bw = w;
    *bh = h;
    memgov_tab_created(r);
    int rw = *(int *)(tm + 0xa0), rh = *(int *)(tm + 0xa4);
    tab_n++;
    tab_kb += (unsigned)(rw * rh * 4) >> 10;
    if (tab_n <= 8 || (tab_n & 31) == 0)
        sceClibPrintf("[tex] tableau rt %dx%d (base %dx%d), created %u, %u KB created so far\n", rw, rh, w, h, tab_n,
                      tab_kb);
    return r;
}

static void parse(const char *s) {
    char tok[16];
    while (*s) {
        while (*s && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n' || *s == ','))
            s++;
        size_t n = 0;
        while (*s && !(*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n' || *s == ',')) {
            if (n + 1 < sizeof(tok))
                tok[n++] = *s;
            s++;
        }
        tok[n] = 0;
        if (!n)
            break;
        if (tok[0] >= '0' && tok[0] <= '9') {
            int v = 0;
            for (char *c = tok; *c >= '0' && *c <= '9'; c++)
                v = v * 10 + (*c - '0');
            hg_level = v <= 256 ? 256 : v <= 512 ? 512 : 1024;
        } else if (!strcasecmp(tok, "armor"))
            hg_armor = 1;
        else if (!strcasecmp(tok, "tab"))
            hg_tab = 1;
        else if (!strcasecmp(tok, "notrees"))
            hg_trees = 0;
        else
            sceClibPrintf("[tex] hiresgear: unknown word '%s'\n", tok);
    }
}

/* rgl_config.txt "use_pixel_shaders = N": 1 unless the key says 0. Like the engine,
 * the last occurrence wins and an empty value is 1. */
static int cfg_hq(void) {
    static char buf[4096]; /* the file is ~2 KB */
    SceUID fd = sceIoOpen(CFG_FILE, SCE_O_RDONLY, 0);
    if (fd < 0)
        return 0; /* first boot: main.c copies the shipped file later (off by default since R17) */
    int n = sceIoRead(fd, buf, sizeof(buf) - 1);
    sceIoClose(fd);
    if (n <= 0)
        return 0;
    buf[n] = 0;
    int on = 1;
    const size_t kl = strlen(CFG_KEY);
    for (const char *l = buf; *l;) {
        const char *p = l;
        while (*p == ' ' || *p == '\t')
            p++;
        if (!strncasecmp(p, CFG_KEY, kl) && (p[kl] == ' ' || p[kl] == '\t' || p[kl] == '=')) {
            p += kl;
            while (*p == ' ' || *p == '\t')
                p++;
            if (*p == '=')
                p++;
            while (*p == ' ' || *p == '\t')
                p++;
            on = (*p == 0 || *p == '\r' || *p == '\n') ? 1 : atoi(p) != 0;
        }
        while (*l && *l != '\n')
            l++;
        if (*l)
            l++;
    }
    return on;
}

/* The d3dx trampoline, once: hiresgear and/or mipcut (texpack.c) need it. */
static void d3dx_hook_install(void) {
    if (d3dx_orig)
        return;
    static const uint32_t dx[2] = { 0xE92D4FF0, 0xE24DDF9B }; /* push {r4-fp,lr}; sub sp, sp, #0x26c */
    uintptr_t f = (uintptr_t)so_symbol(&so_mod, "_ZN19rglGraphics_context29d3dx_create_texture_from_fileEPKcjjjm10_D3DFORMAT8_D3DPOOLmmjPj");
    d3dx_orig = (void *)(f ? make_trampoline(f, (uintptr_t)&d3dx_hook, dx) : 0);
}

/* Called from bootload_patch (so_patch), before the engine runs. */
void hiresgear_patch(void) {
    const char *src;
    cfg = (uintptr_t)so_symbol(&so_mod, "rgl_config");
    if (bc_mipcut) { /* the hook goes in with hiresgear off too (texpack_mipcut_arm) */
        d3dx_hook_install();
        sceClibPrintf("[tex] mipcut %s\n", d3dx_orig ? "on (d3dx hook)" : "OFF (d3dx prologue)");
    }
    SceUID fd = sceIoOpen(HG_FILE, SCE_O_RDONLY, 0);
    if (fd >= 0) { /* test override, words as above */
        char buf[64] = { 0 };
        sceIoRead(fd, buf, sizeof(buf) - 1);
        sceIoClose(fd);
        parse(buf);
        src = "file";
    } else if (cfg_hq()) {
        hg_tab = 1; /* default set: gear 512 + trees 1024 + tab */
        src = "options";
    } else {
        sceClibPrintf("[tex] hiresgear off (options)\n");
        return; /* hg_on 0: the d3dx hook (if mipcut put it in) passes hiresgear by */
    }
    hg_flora256 = !port_flag("nohg_flora256");
    hg_flora512 = !port_flag("nohg_flora512");
    hg_sky = !port_flag("nohg_sky");
    d3dx_hook_install();
    hg_on = d3dx_orig != NULL;
    const char *tab = "off";
    if (hg_tab) {
        static const uint32_t cx[2] = { 0xE92D4070, 0xE24DD008 }; /* push {r4-r6,lr}; sub sp, sp, #8 */
        uintptr_t c = (uintptr_t)so_symbol(&so_mod, "_ZN16Tableau_material24create_material_instanceERKi");
        cmi_orig = (void *)(c ? make_trampoline(c, (uintptr_t)&cmi_hook, cx) : 0);
        tab = cmi_orig ? "on" : "OFF (prologue)";
    }
    sceClibPrintf("[tex] hiresgear %s (%s): gear %d, trees %s, armor %s, tab %s, flora256 %s, flora512 %s, sky %s\n",
                  hg_on ? "on" : "OFF (d3dx prologue)", src, hg_level, hg_trees ? "1024" : "off", hg_armor ? "256" : "off", tab,
                  hg_flora256 ? "on" : "off", hg_flora512 ? "on" : "off", hg_sky ? "512" : "off");
}
