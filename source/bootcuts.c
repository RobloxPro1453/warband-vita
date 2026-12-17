/*
 * bootcuts.c - boot time cuts, their off switches, and the boot phase summary.
 *
 * One listing of ux0:data/warband/ at the start of main() (instead of one card stat per
 * switch) records the switch files below; port_flag() answers from it.
 *
 * Cuts (all ON by default; ux0:data/warband/noboot_<name> turns one off for an A/B):
 *   epoll      FalsoNDK epoll_wait returns as soon as an event is ready for any timeout and
 *              waits at most the time left (fndk_epoll.cpp). Was: a positive timeout always ran
 *              out, so each Android lifecycle step at boot waited the engine's full 250 ms
 *              ALooper_pollAll, and every game frame's last 1 ms poll slept ~4.2 ms.
 *   dxwait     wait_directx_operations (0xcaf90) polls the directx queue with usleep(100 ms)
 *              (call at 0xcb1dc, lr 0xcb1e0): sleep in 1 ms steps instead and return once
 *              directx_calls is empty. The engine's own check (same condition, under its
 *              mutex) and its 100-iteration limit are unchanged (perfgame.c usleep_warband).
 *   obbsleep   CD3DApplication::Run's plain usleep(100 ms) after the OBB paths (lr 0xcb97c) is
 *              skipped.
 *   texbatch   boot state 4 queues 24 texture inits per frame instead of 8 (bootload.c).
 *   hirespart  a hiresgear texture read from the card (cap > 256, not in texpack.bin) reads
 *              only the header and the levels tex_upload keeps (texpack.c).
 *   listthread folder listings and pack indexes (texset_init, io.c) run on a thread while
 *              main() does gl_init and the splash; joined before ANativeActivity_onCreate.
 *   membench   the memory microbenchmark (warband.c) is skipped (noboot_membench runs it again).
 *
 * Test switches read through port_flag() as well: convshot, noflashfix, notouchstick (tapconfirm.c).
 * noboot_readahead (readahead.c, BRF read-ahead thread), nosavebak (io.c, sgNN.sav.bak copy).
 * noboot_ragate (read-ahead without the foreground gate, 512 KB chunks), noboot_raearly
 *      (read-ahead starts after the listings join instead of right after the spill init).
 * nohg_flora256, nohg_flora512, nohg_sky (hiresgear.c flora and sky groups).
 * nocheat (no Options "Cheats" row, no SELECT cheats: options_patch.c, cheat.c).
 * noshadowauto (no per-mission character shadows: rgl_config values untouched), shadowauto.txt
 *      (its thresholds, shadowauto.c), obbcard (extracted main/ patch/ files win over the OBBs, obbio.c).
 * nogov (memory governor off, memgov.c; nogov_music / nogov_lazy / nogov_edges one step),
 *      nosavefast (engine save check loop, backup copy on the game thread), nomusicfast (music start
 *      chance 1% per check as before), nohitch (no [hitch] lines), noctlcheat (no cheat list on the
 *      Options Controls tab).
 * nogov_mpbss (no multiplayer_data spill tier), gov_mpbcanary (canary run: tier unused, all 250
 *      records checked), gov_mpbss_broken (written when a canary changed: tier off at boot), nogov_tablow,
 *      nogov_tabfree, nogov_relief, nogov_lazymis, nogov_musichold, nogov_rescue, gov_terrain (opt-in
 *      terrain polygon size cap for oversized sieges/towns). memgov.c, warband.c.
 * nosaveasync (savefast.c: autosave written on the game thread, as before).
 * nostrigspread (due module simple triggers all run in the frame they come due, as before:
 *      strigspread.c), nostrigprof (no slow simple trigger profile lines, strigspread.c).
 * noboot_hgpack (hgpack.bin not used: flora512/sky textures from the card),
 *      noshotsync (shot.req captures from the remote thread while the game runs, the older way).
 * More cuts (all ON by default, noboot_<name> turns one off):
 *   mipcut     a d3dx texture whose first p levels the engine skips (texture_detail 0: p = 2) is
 *              handed to load_from_file_in_memory without them (texpack.c header rewrite; any other
 *              path: the loader's level table is shifted afterwards). Same GL calls as before;
 *              in_memory no longer copies and flips the levels that were never uploaded.
 *   hiresunbuf hiresgear files read by hires_partial (texpack.c) unbuffered: one card read for the
 *              header and one for the levels instead of 1 KB newlib refills.
 *   texstream  texpack.bin read ahead in file order from the end of state 2 to the end of state 5
 *              (packstream.c, 8 MB window); lff_hook copies its entry from it instead of a pread.
 *   sndstream  vsnd.pak read ahead in file order from the start of state 6 to do_load done
 *              (io.c sndpak_open; not earlier: state 5's hiresgear reads would queue behind it).
 *
 * Boot phases: boot_mark() stamps ms since process start; bootload.c prints the one-line
 * "[boot] phases" summary at do_load done.
 */
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/io/dirent.h>
#include <psp2/io/stat.h>

#include "bootcuts.h"

#define DIR_PATH "ux0:data/warband"
#define FLAG_MAX 32

static char flags[FLAG_MAX][32];
static int n_flags;
static int listed = -1; /* -1 not yet, 0 listing failed (stat per name), 1 listed */

int bc_epoll = 1, bc_dxwait = 1, bc_obbsleep = 1, bc_texbatch = 1, bc_hirespart = 1, bc_listthread = 1,
    bc_membench = 1;
int bc_mipcut = 1, bc_hiresunbuf = 1, bc_texstream = 1, bc_sndstream = 1;
int bc_hgpack = 1, bc_shotsync = 1;

static int interesting(const char *n) {
    return !strncasecmp(n, "noboot_", 7) || !strncasecmp(n, "nohg_", 5) || !strcasecmp(n, "convshot") ||
           !strcasecmp(n, "noflashfix") || !strcasecmp(n, "nocheat") || !strcasecmp(n, "nocheatmsg") || !strcasecmp(n, "noshotsync") ||
           !strcasecmp(n, "nosavebak") || !strcasecmp(n, "savebak") || !strcasecmp(n, "noobb") ||
           !strcasecmp(n, "obbfirst") || !strcasecmp(n, "obbcheck") ||
           /* installer (install/installer.c) and its music fallback (reimpl/io.c) */
           !strcasecmp(n, "noinstall") || !strcasecmp(n, "install_repair") || !strcasecmp(n, "oggmusic") ||
           /* shadowauto.c (noshadowauto, thresholds file), obbio.c (obbcard: card files win) */
           !strcasecmp(n, "noshadowauto") || !strcasecmp(n, "shadowauto.txt") || !strcasecmp(n, "obbcard") ||
           /* memgov.c (nogov, nogov_music, nogov_lazy, nogov_edges), savefast.c, patch.c music
            * start chance, hitch.c [hitch] line, ctlcheat.c Controls tab cheat list */
           !strncasecmp(n, "nogov", 5) || !strcasecmp(n, "nosavefast") || !strcasecmp(n, "nomusicfast") ||
           !strcasecmp(n, "nosaveasync") || /* savefast.c background save */
           !strcasecmp(n, "nohitch") || !strcasecmp(n, "noctlcheat") ||
           /* memgov.c / warband.c opt-ins and state (gov_mpbcanary, gov_terrain, gov_mpbss_broken);
            * their off switches are nogov_* (nogov_mpbss, nogov_tablow, nogov_tabfree, nogov_relief,
            * nogov_lazymis, nogov_musichold, nogov_rescue) */
           !strncasecmp(n, "gov_", 4) ||
           /* strigspread.c (nostrigprof, slow trigger profile) */
           !strcasecmp(n, "nostrigspread") || !strcasecmp(n, "nostrigprof") ||
           /* nativescr.c (nonativescr, nonativescr_<pcs|alarms|home|family|lady>, nativescr_verify) */
           !strncasecmp(n, "nonativescr", 11) || !strcasecmp(n, "nativescr_verify") ||
           /* install/vmus.c + vorbfast.c (vmusfull, novorbfast, one-shot vmus_redo) */
           !strcasecmp(n, "vmusfull") || !strcasecmp(n, "novorbfast") || !strcasecmp(n, "vmus_redo") ||
           /* menutex.c (nomenuhd: menu backgrounds stay at their boot size) */
           !strcasecmp(n, "nomenuhd") ||
           /* loadprof.c (noloadprof: no [loadprof] probes) */
           !strcasecmp(n, "noloadprof") ||
           /* fast mission load (lazymesh.c nolzone, nolzpf, nolodkeep; memgov.c nog1keep;
            * warband.c noqcache, nologhold) */
           !strcasecmp(n, "nolzone") || !strcasecmp(n, "nolzpf") || !strcasecmp(n, "nolodkeep") ||
           !strcasecmp(n, "nog1keep") || !strcasecmp(n, "noqcache") || !strcasecmp(n, "nologhold") ||
           /* enghot.c: add_flora noise table (noflturb, noflturbmt: no worker), floorf (nofastfloor) */
           !strcasecmp(n, "noflturb") || !strcasecmp(n, "noflturbmt") || !strcasecmp(n, "nofastfloor") ||
           /* lazymesh.c: meshes changed only by the gamma pass are re-evicted (nolzgamma: off) */
           !strcasecmp(n, "nolzgamma") ||
           /* patch.c: audio output thread keeps the default priority (noaudioprio); warband.c: no
            * vitaGL buffer lend from the CDRAM spill (novgllend) */
           !strcasecmp(n, "noaudioprio") || !strcasecmp(n, "novgllend") ||
           /* ptick.c (noptpf, noptsf, noptquad, noptmemo, noptlabel), nofastl2f */
           !strncasecmp(n, "nopt", 4) || !strcasecmp(n, "nofastl2f") ||
           /* perfgame2.c: map scene re-plot test (nomapreplot), particle fmodf memo (nopsfmod) */
           !strcasecmp(n, "nomapreplot") || !strcasecmp(n, "nopsfmod") ||
           /* perfmap.c: mraymerge (nomapmerge), trkfast (notrkfast); ptick.c: get_visible_parties in C
            * (novisc), get_quad sub-cell index (nogqidx); nativescr.c pcs table in init_ai_calculation
            * (nonativescr_pcsb via the prefix; pcsbchk: test builds run both paths and compare) */
           !strcasecmp(n, "nomapmerge") || !strcasecmp(n, "notrkfast") || !strcasecmp(n, "novisc") ||
           !strcasecmp(n, "nogqidx") || !strcasecmp(n, "pcsbchk") ||
           /* warband.c: OOM stand-in draw skip (nooomskip), lend inside missions (nolendmission);
            * tapconfirm.c: double-Circle latch on game frames (nolatchframes) */
           !strcasecmp(n, "nooomskip") || !strcasecmp(n, "nolendmission") || !strcasecmp(n, "nolatchframes") ||
           /* tapconfirm.c: touch sticks in missions back on (notouchstick) */
           !strcasecmp(n, "notouchstick") ||
           /* fndk_controls.cpp: rear touch weapon switch (reartouch, the player's switch) */
           !strcasecmp(n, "reartouch") ||
           /* c87.c / warband.c / memgov.c graphics memory: noc87_acct, noc87_lendwhy, noc87_glfree,
            * noc87_retry, noc87_lendprio, noc87_lendwide, noc87_tablow, noc87_extgate */
           !strncasecmp(n, "noc87_", 6);
}

#ifdef WARBAND_RELEASE
/* Release: no listing and no card access. Every switch reads as "no file" (the
 * default tried on the device), except:
 *   install_repair  the user's installer repair (same as holding L+R), one getstat when asked;
 *   gov_mpbss_broken  not a switch but state: written by the game itself when an mpbss canary
 *                   changed (warband.c mpb_mark_broken), keeps that spill tier off on later boots;
 *   noloadprof, nohitch, nostrigprof  measurement-only parts, off in release: their tested off path;
 *   noshadowauto  the player's "shadows never on" switch (README), one getstat at start;
 *   reartouch     the player's rear touch weapon switch (README), one getstat at start. */
int port_flag(const char *name) {
    SceIoStat st;
    if (!strcasecmp(name, "install_repair"))
        return sceIoGetstat(DIR_PATH "/install_repair", &st) >= 0;
    if (!strcasecmp(name, "gov_mpbss_broken"))
        return sceIoGetstat(DIR_PATH "/gov_mpbss_broken", &st) >= 0;
    if (!strcasecmp(name, "noshadowauto"))
        return sceIoGetstat(DIR_PATH "/noshadowauto", &st) >= 0;
    if (!strcasecmp(name, "reartouch"))
        return sceIoGetstat(DIR_PATH "/reartouch", &st) >= 0;
    return !strcasecmp(name, "noloadprof") || !strcasecmp(name, "nohitch") || !strcasecmp(name, "nostrigprof");
}
#else
int port_flag(const char *name) {
    if (listed == 1) {
        for (int i = 0; i < n_flags; i++)
            if (!strcasecmp(flags[i], name))
                return 1;
        return 0;
    }
    char p[96];
    SceIoStat st;
    sceClibSnprintf(p, sizeof(p), DIR_PATH "/%s", name);
    return sceIoGetstat(p, &st) >= 0;
}
#endif

/* fndk_epoll.cpp */
extern volatile int fndk_epoll_fix;

void bootcuts_init(void) {
    SceInt64 t0 = sceKernelGetProcessTimeWide();
#ifdef WARBAND_RELEASE
    SceUID d = -1; /* release: no switch files, nothing to list */
    (void)interesting;
#else
    SceUID d = sceIoDopen(DIR_PATH);
#endif
    if (d >= 0) {
        SceIoDirent e;
        while (sceIoDread(d, &e) > 0)
            if (n_flags < FLAG_MAX && interesting(e.d_name) && strlen(e.d_name) < sizeof(flags[0]))
                strcpy(flags[n_flags++], e.d_name);
        sceIoDclose(d);
        listed = 1;
    } else
        listed = 0;
    bc_epoll = !port_flag("noboot_epoll");
    bc_dxwait = !port_flag("noboot_dxwait");
    bc_obbsleep = !port_flag("noboot_obbsleep");
    bc_texbatch = !port_flag("noboot_texbatch");
    bc_hirespart = !port_flag("noboot_hirespart");
    bc_listthread = !port_flag("noboot_listthread");
    bc_membench = !port_flag("noboot_membench");
    fndk_epoll_fix = bc_epoll;
    bc_mipcut = !port_flag("noboot_mipcut");
    bc_hiresunbuf = !port_flag("noboot_hiresunbuf");
    bc_texstream = !port_flag("noboot_texstream");
    bc_sndstream = !port_flag("noboot_sndstream");
    bc_hgpack = !port_flag("noboot_hgpack");
    bc_shotsync = !port_flag("noshotsync");
    sceClibPrintf("[boot] c27 cuts: epoll %s, dxwait %s, obbsleep %s, texbatch %s, hirespart %s, listthread %s, "
                  "membench %s (%s in %u ms, %d switch files)\n",
                  bc_epoll ? "on" : "OFF", bc_dxwait ? "on" : "OFF", bc_obbsleep ? "on" : "OFF",
                  bc_texbatch ? "on" : "OFF", bc_hirespart ? "on" : "OFF", bc_listthread ? "on" : "OFF",
                  bc_membench ? "skipped" : "runs", listed ? "listed" : "stat per name",
                  (unsigned)((sceKernelGetProcessTimeWide() - t0) / 1000), n_flags);
    sceClibPrintf("[boot] c30 cuts: mipcut %s, hiresunbuf %s, texstream %s, sndstream %s\n", bc_mipcut ? "on" : "OFF",
                  bc_hiresunbuf ? "on" : "OFF", bc_texstream ? "on" : "OFF", bc_sndstream ? "on" : "OFF");
    sceClibPrintf("[boot] c32: hgpack %s, shot sync %s\n", bc_hgpack ? "on" : "OFF (noboot_hgpack)",
                  bc_shotsync ? "on" : "OFF (noshotsync)");
}

/* ---- boot phases ---------------------------------------------------------------------- */
static volatile uint32_t marks[BM_N];
static const char *const mark_name[BM_N] = {
    "so", "lists", "listjoin", "spill", "glinit", "splash", "lifecycle", "frame1",
    "st1", "st2", "st3", "st4", "st5", "st6", "st7", "done",
};

void boot_mark(int id) {
    if (id >= 0 && id < BM_N && !marks[id])
        marks[id] = (uint32_t)(sceKernelGetProcessTimeWide() / 1000);
}

/* dxwait counters (perfgame.c), hirespart counters (texpack.c) */
extern volatile uint32_t dxw_n, dxw_us, dxw_max_us, dxw_obb_skipped;
extern volatile uint32_t hp_n, hp_whole, hp_kb_read, hp_kb_skipped, hp_fallback;
/* mipcut counters (texpack.c) */
extern volatile uint32_t mc_n_arm, mc_n_hdr, mc_n_post, mc_n_big, mc_kb_skip;
/* hgpack counters (texpack.c, io.c) */
extern volatile uint32_t hgp_served, hgp_stream, hgp_kb, hgp_us, hgp_no_ent, hgp_cap, hgp_src, hgp_hdr, hgp_rd,
    hgp_stale;

void boot_summary(void) {
    char line[400];
    int o = sceClibSnprintf(line, sizeof(line), "[boot] phases ms:");
    for (int i = 0; i < BM_N && o < (int)sizeof(line) - 24; i++)
        if (marks[i])
            o += sceClibSnprintf(line + o, sizeof(line) - o, " %s %u", mark_name[i], (unsigned)marks[i]);
    sceClibPrintf("%s\n", line);
    sceClibPrintf("[boot] c27: dxwait %u calls %u ms (max %u ms)%s, obb sleep %s; hirespart %u files (%u whole) read %u KB "
                  "skipped %u KB (fallback %u)\n",
                  (unsigned)dxw_n, (unsigned)(dxw_us / 1000), (unsigned)(dxw_max_us / 1000),
                  bc_dxwait ? "" : " (noboot_dxwait: 100 ms sleeps)",
                  dxw_obb_skipped ? "skipped" : "slept", (unsigned)hp_n, (unsigned)hp_whole, (unsigned)hp_kb_read,
                  (unsigned)hp_kb_skipped, (unsigned)hp_fallback);
    sceClibPrintf("[boot] c30: mipcut %s: %u d3dx calls with p > 0, %u header-trimmed (%u KB of levels not copied), "
                  "%u level table shifted, %u via full layout; hires reads %s\n",
                  bc_mipcut ? "on" : "OFF", (unsigned)mc_n_arm, (unsigned)mc_n_hdr, (unsigned)mc_kb_skip,
                  (unsigned)mc_n_post, (unsigned)mc_n_big, bc_hiresunbuf ? "unbuffered" : "buffered (noboot_hiresunbuf)");
    sceClibPrintf("[boot] c32: hgpack %u served (%u from the stream, %u pread) %u KB in %u ms; card path: not packed %u, "
                  "cap differs %u, other folder %u, header %u, read failed %u; entries refused at load %u\n",
                  (unsigned)hgp_served, (unsigned)hgp_stream, (unsigned)(hgp_served - hgp_stream), (unsigned)hgp_kb,
                  (unsigned)(hgp_us / 1000), (unsigned)hgp_no_ent, (unsigned)hgp_cap, (unsigned)hgp_src,
                  (unsigned)hgp_hdr, (unsigned)hgp_rd, (unsigned)hgp_stale);
}
