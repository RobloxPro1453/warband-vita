#include <psp2/kernel/processmgr.h>
#include "devflag.h" /* release build: switch files */
/*
 * Copyright (C) 2023 Volodymyr Atamanenko
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

/**
 * @file  patch.c
 * @brief Patching some of the .so internal functions or bridging them to native
 *        for better compatibility.
 */

#include <kubridge.h>
#include <so_util/so_util.h>
#include "warband.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <vitasdk.h>

#ifdef __cplusplus
extern "C"
{
#endif
	extern so_module so_mod;
#ifdef __cplusplus
};
#endif

#define SCE_KERNEL_MEMBLOCK_TYPE_USER_RX (0x0C20D050)

#include "utils/logger.h"
#include "bootcuts.h"
#include "memgov.h"
#include "utils/dialog.h"
#include "reimpl/sys.h"
#include <stdbool.h>

/* Vita3K has no kubridge: the import resolves to nothing and code patches were
 * silently skipped. The .so text is still writable here (so_patch runs before
 * so_flush_caches; hook_arm also writes it directly), so copy directly there. */
#ifdef VITA3K_BUILD
#define kuKernelCpuUnrestrictedMemcpy(d, s, n) sceClibMemcpy((d), (s), (n))
#endif

void __kuser_memory_barrier(void) {
	__sync_synchronize();
}

// The engine occupies 0x98000000-0x9A800000 and FMOD 0x9B000000; keep the
// kuser page clear of both.
#define ATOMIC_BASE 0x9B800000

void kuser_patch(void) {
	SceKernelAllocMemBlockKernelOpt opt;
	memset(&opt, 0, sizeof(SceKernelAllocMemBlockKernelOpt));
	opt.size = sizeof(SceKernelAllocMemBlockKernelOpt);
	opt.attr = 0x1;
	opt.field_C = (SceUInt32)ATOMIC_BASE;
	if (kuKernelAllocMemBlock("atomic", SCE_KERNEL_MEMBLOCK_TYPE_USER_RX, 0x1000, &opt) < 0)
		fatal_error("Error could not allocate atomic block.");
	kuKernelMemProtect((void *)ATOMIC_BASE, (SceSize)0x1000, KU_KERNEL_PROT_EXEC | KU_KERNEL_PROT_READ | KU_KERNEL_PROT_WRITE);

	hook_addr((ATOMIC_BASE + 0xFA0), (uintptr_t)__kuser_memory_barrier);
	hook_addr((ATOMIC_BASE + 0xFC0), (uintptr_t)__atomic_cmpxchg);

	uint32_t patched_addr;
	for (uint32_t addr = so_mod.text_base; addr < so_mod.text_base + so_mod.text_size; addr += 4) {
		uint32_t *a = (uint32_t *)addr;
		if (*a == 0xFFFF0FC0) {
			l_debug("Patching 0x%x -> __kuser_cmpxchg", a);
			patched_addr = (ATOMIC_BASE + 0xFC0);
			kuKernelCpuUnrestrictedMemcpy((void *)(addr), &patched_addr, sizeof(uint32_t));
		}
		else if (*a == 0xFFFF0FA0) {
			l_debug("Patching 0x%x -> __kuser_memory_barrier", a);
			patched_addr = (ATOMIC_BASE + 0xFA0);
			kuKernelCpuUnrestrictedMemcpy((void *)(addr), &patched_addr, sizeof(uint32_t));
		}
	}
}

void *new_warband(unsigned size);
void free_warband(void *p);

/* ---- Memory: drop distance-LOD meshes (name "<base>.lodN") ---------------
 * The engine keeps every mesh's corners (72 B each), vertices and faces in CPU
 * memory; LOD copies are ~40% of that. We empty LOD meshes right after they are
 * read and stop get_meta_mesh_lods from attaching them, so the full mesh is used
 * at every distance. rglMesh: name rglString at +4 (chars +8, len +16),
 * corners vector +0x154, vertices +0x16C, faces +0x184.                      */
static so_hook mesh_read_hook;
static unsigned lod_dropped, lod_bytes;

static void vec_free(uint8_t *mesh, unsigned off) {
	void **v = (void **)(mesh + off);
	if (v[0]) {
		lod_bytes += (uintptr_t)v[2] - (uintptr_t)v[0];
		free_warband(v[0]);
	}
	v[0] = v[1] = v[2] = NULL;
}

/* Flora trees with LODs (tree_f.brf, the only ones in Native):
 * the engine builds the far-tree billboard batch from their LAST LOD, so emptying
 * them leaves distant trees as bare trunks, then nothing. They are kept (~0.36 MB). */
static const char *const flora_lod_bases[] = { "tree_a01", "tree_a02", "tree_b01", "tree_b02", "tree_c01", "palm_a" };

/* Far LOD: soldiers, horses and their items beyond ~30 m use Native's .lod3, beyond
 * ~60 m .lod4 (rglSkeleton::render patch in so_patch). Those two levels are kept (on the
 * card through lazymesh until an item using them is created); .lod1/.lod2 stay dropped and
 * are never selected. Off with ux0:data/warband/nolodfar (the engine behaviour: lod 0 everywhere). */
static int lodfar, lodfar_failed; /* 1: wanted (no nolodfar file), 2: render patch in */
/* These have a .lod4 but no .lod3: create_meta_mesh_copy fills slot 3 from slot 2, so their
 * .lod2 is kept too (Native brf data; 4 tiny meshes). */
static const char *const lod2_keep_bases[] = { "shield_round_f", "mace_a", "mace_b", "mace_c" };

static int base_in(const char *n, int i, const char *const *list, unsigned cnt) {
	for (unsigned k = 0; k < cnt; k++)
		if ((int)strlen(list[k]) == i && !strncasecmp(n, list[k], i))
			return 1;
	return 0;
}

/* 0: not a dropped LOD name (or a kept flora LOD); else the LOD level (1-9).
 * *keep: the level is kept for the far LOD patch. */
static int lod_level(const char *n, int len, int *keep) {
	*keep = 0;
	for (int i = 0; i + 5 <= len; i++)
		if (n[i] == '.' && (n[i+1] | 32) == 'l' && (n[i+2] | 32) == 'o' && (n[i+3] | 32) == 'd' && n[i+4] >= '1' && n[i+4] <= '9') {
			if (base_in(n, i, flora_lod_bases, sizeof(flora_lod_bases) / sizeof(*flora_lod_bases)))
				return 0;
			int lv = n[i+4] - '0';
			if (lodfar && i + 5 == len &&
			    (lv == 3 || lv == 4 ||
			     (lv == 2 && base_in(n, i, lod2_keep_bases, sizeof(lod2_keep_bases) / sizeof(*lod2_keep_bases)))))
				*keep = 1;
			return lv;
		}
	return 0;
}

void lazymesh_init(void);
int lazymesh_patch(void);
void lazymesh_evict(uint8_t *mesh);
void lazymesh_evict_ex(uint8_t *mesh, uint32_t min, int lod);
static int lazy_on;
static unsigned lod_kept, lod_kept_bytes;

static unsigned mesh_bytes(uint8_t *mesh) {
	unsigned b = 0;
	for (unsigned off = 0x154; off <= 0x184; off += 0x18)
		b += (uintptr_t)((void **)(mesh + off))[1] - (uintptr_t)((void **)(mesh + off))[0];
	return b;
}

/* warband.c, at each setup_battle_scene: the LOD mesh counts of this boot. */
void lod_log_stats(void) {
	sceClibPrintf("[lod] far LOD %s: kept %u meshes (%u KB, to the card), dropped %u (%u KB freed)\n",
	              lodfar == 2 ? "on" : lodfar_failed ? "off (render patch site mismatch)" : "off (nolodfar)",
	              lod_kept, lod_kept_bytes >> 10, lod_dropped, lod_bytes >> 10);
}

/* Trampoline (make_trampoline) when the prologue matches; SO_CONTINUE
 * (unhook, call, rehook, two cache flushes per mesh) only as a fallback. */
static int (*mesh_read_orig)(uint8_t *mesh, void *stream, int ver);
void c87_lod_family_add(const char *name, int len); /* c87.c */

static int mesh_read_hooked(uint8_t *mesh, void *stream, int ver) {
	int r = mesh_read_orig ? mesh_read_orig(mesh, stream, ver) : SO_CONTINUE(int, mesh_read_hook, mesh, stream, ver);
	const char *name = *(const char **)(mesh + 8);
	int len = *(int *)(mesh + 16), keep = 0;
	int lv = (name && len > 0 && len < 256) ? lod_level(name, len, &keep) : 0;
	if (lv && keep) {
		c87_lod_family_add(name, len); /* lend priority for meshes with far LODs (agents, items) */
		lod_kept++;
		lod_kept_bytes += mesh_bytes(mesh);
		if (lazy_on)
			lazymesh_evict_ex(mesh, 1, 1); /* every size: most are under 1 KB */
	} else if (lv) {
		vec_free(mesh, 0x154);
		vec_free(mesh, 0x16C);
		vec_free(mesh, 0x184);
		if ((++lod_dropped & 255) == 1)
			sceClibPrintf("[lod] dropped %u LOD meshes, %u KB freed (%.*s)\n", lod_dropped, lod_bytes >> 10, len, name);
	} else if (lazy_on) {
		lazymesh_evict(mesh);
	}
	return r;
}

uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);
void visitors_patch(void);
void lang_patch(void);
void options_patch(void);
/* source/vtext.c (Vita button names in key lists). Weak: the build works without it. */
void vtext_patch(void) __attribute__((weak));

/* Music opens FMOD_NONBLOCKING again (as a compressed sample, not a stream): FMOD's own
 * nonblocking thread reads the 2.5-6.3 MB file while the game runs; check_music already polls
 * getOpenState until READY (the bne patches below). Measured before: 250-613 ms game-thread freezes
 * per track change with the blocking open. If the background open ever ends in ERROR, later
 * tracks fall back to the blocking open (music_nb = 0). */
static int music_nb = 1;          /* open music nonblocking */
static void *music_snd;           /* last music Sound opened nonblocking, until READY/ERROR */
static SceInt64 music_t0;

static int (*sound_release)(void *sound);
static void (*start_track_orig)(uint8_t *mgr, int track, const int *slot);
static uint8_t *music_mgr;        /* rglSound_manager, from the first start_track */
static int music_track_now = -1;  /* last track started on slot 0 (log only) */
/* A non-NULL handle at start_track entry is always an abandoned one: the normal
 * finished-track path releases it and stores NULL first. */
/* memgov.c relief: while set (critical memory in a mission) no new track starts on slot 0;
 * check_music sees an empty slot as after a fade and tries again later. */
volatile int gov_music_hold;
static unsigned music_held_n;
static unsigned music_room_n;
int memgov_music_room(void); /* memgov.c */
/* No room for a new track, and an abandoned sample is still in slot 0 (start_track_hook releases it
 * only when the start goes on): it stayed loaded through every refused start, 0.7-6.8 MB of the
 * room that is missing. Released the way the relief does it (port_music_drop: the manager is left
 * as after a fade), then the room is looked at once more. */
static int music_room_after_drop(uint8_t *mgr) {
	void **s = (void **)(mgr + 0xFD8);
	if (!*s)
		return 0;
	sceClibPrintf("[music] release abandoned %p slot 0 (no room for a new track)\n", *s);
	port_music_drop();
	return memgov_music_room();
}
static void start_track_hook(uint8_t *mgr, int track, const int *slot) {
	music_mgr = mgr;
	if (*slot == 0 && !gov_music_hold && !memgov_music_room() && !music_room_after_drop(mgr)) {
		if (++music_room_n <= 4 || (music_room_n & 63) == 0)
			sceClibPrintf("[gov] music: track %d not started yet (no room for a track in this mission), %u waits\n",
			              track, music_room_n);
		return;
	}
	if (gov_music_hold && *slot == 0) {
		if (++music_held_n <= 4 || (music_held_n & 63) == 0)
			sceClibPrintf("[gov] music: track %d not started (memory critical), %u held\n", track, music_held_n);
		return;
	}
	if (*slot == 0)
		music_track_now = track;
	void **s = (void **)(mgr + 0xFD8 + *slot * 4);
	if (*s) {
		sceClibPrintf("[music] release abandoned %p slot %d\n", *s, *slot);
		if (*s == music_snd)
			music_snd = NULL;
		sound_release(*s);
		*s = NULL;
	}
	sceClibPrintf("[music] start_track %d slot %d\n", track, *slot);
	start_track_orig(mgr, track, slot);
}

/* Memory governor (memgov.c, G1 = clear_all inside setup_battle_scene, game thread like
 * check_music): drop the music sample of slot 0 before the new scene is built. A track is one
 * compressed sample in FMOD's CDRAM spill (0.7-6.8 MB). This does what rglSound_manager::tick
 * does when a 5 s fade ends (0x20c304: Sound::release, +0xFD8 = 0, active +0x102C = 0, channel
 * +0xFE0 = 0, fading +0x1048 = 0) and keeps +0x1070 = 1 as the fade start sets it (0x20c728), so
 * check_music starts the track of the new situation at once instead of after its 1%-per-call roll
 * (0x20cce0). With no situation (+0x1C = 0) it stays silent until a script sets one, as after a
 * fade. Returns the released track index, -1 when nothing was playing. */
/* Relief inside a mission: the same release without the immediate restart flag (+0x1070),
 * together with gov_music_hold. Returns the released track index, -1 when nothing was playing. */
int port_music_drop(void) {
	uint8_t *m = music_mgr;
	if (!m || !sound_release)
		return -1;
	void **s = (void **)(m + 0xFD8);
	if (!*s)
		return -1;
	if (*s == music_snd)
		music_snd = NULL;
	sound_release(*s);
	*s = NULL;
	m[0x102C] = 0;
	*(uint32_t *)(m + 0xFE0) = 0;
	m[0x1048] = 0;
	return music_track_now;
}

int port_music_release(void) {
	uint8_t *m = music_mgr;
	if (!m || !sound_release)
		return -1;
	void **s = (void **)(m + 0xFD8);
	if (!*s)
		return -1;
	if (*s == music_snd)
		music_snd = NULL;
	sound_release(*s);
	*s = NULL;
	m[0x102C] = 0;
	*(uint32_t *)(m + 0xFE0) = 0;
	m[0x1048] = 0;
	m[0x1070] = 1;
	return music_track_now;
}

/* Music diagnostics: log FMOD results for music streams (state changes only). */
static int (*get_open_state_orig)(void *snd, int *state, unsigned *pct, uint8_t *starving, uint8_t *busy);
static int get_open_state_hook(void *snd, int *state, unsigned *pct, uint8_t *starving, uint8_t *busy) {
	static int last_r = -1, last_s = -1;
	int r = get_open_state_orig(snd, state, pct, starving, busy);
	if (r != 0 && state)
		*state = 2; /* FMOD_OPENSTATE_ERROR: FMOD leaves *state unwritten on a bad handle; let the engine take its error path */
	int st = state ? *state : -1;
	if (r != last_r || st != last_s) {
		sceClibPrintf("[music] getOpenState %p -> r=%d state=%d\n", snd, r, st);
		last_r = r;
		last_s = st;
	}
	if (snd && snd == music_snd && st != 1) { /* 1 = LOADING */
		unsigned ms = (unsigned)((sceKernelGetProcessTimeWide() - music_t0) / 1000);
		if (st == 0)
			sceClibPrintf("[music] background open ready in %u ms\n", ms);
		else {
			sceClibPrintf("[music] background open failed (r=%d state=%d after %u ms), blocking open from now on\n",
			              r, st, ms);
			music_nb = 0;
		}
		music_snd = NULL;
	}
	return r;
}
static int (*create_sound_orig)(void *sys, const char *name, unsigned mode, void *ex, void **out);
static int create_sound_hook(void *sys, const char *name, unsigned mode, void *ex, void **out) {
	/* Music is requested FMOD_NONBLOCKING (0x10000). Streams failed in the port either way (below);
	   as a compressed sample the nonblocking open is kept unless it failed once (music_nb). */
	int music = name && strstr(name, "/music/");
	if (music && !music_nb)
		mode &= ~0x10000u;
	/* Streams always fail with FMOD_ERR_INTERNAL here (samples decode fine), so open music
	   directly as a compressed sample: the Vorbis data (~3 MB per track) stays in memory and
	   is decoded while playing. The failed stream open cost a read of the file header for nothing. */
	if (music && (mode & 0x80u))
		mode = (mode & ~0x80u) | 0x200u;
	SceInt64 t0 = sceKernelGetProcessTimeWide();
	int r = create_sound_orig(sys, name, mode, ex, out);
	if (music) {
		music_snd = (r == 0 && out && (mode & 0x10000u)) ? *out : NULL;
		music_t0 = t0;
	}
	if (music)
		sceClibPrintf("[music] createSound %s mode=%X -> r=%d sound=%p in %u ms\n", name, mode, r, out ? *out : NULL,
		              (unsigned)((sceKernelGetProcessTimeWide() - t0) / 1000));
	return r;
}

/* Audio output thread priority (device report: light crackle in the music after sleep/resume, gone
 * after the pause menu was opened). libOpenSLES (vitasdk, Vita.c) feeds the BGM port from its own
 * "OpenSLES Playback" thread: 128 frames (2.7 ms at 48 kHz) per sceAudioOutOutput, the next block mixed
 * from FMOD's buffer queue in between (IOutputMixExt_FillBuffer; the queue callback re-enqueues FMOD's
 * next ring block, which calloc's a resampled copy under newlib's malloc lock). That thread is created
 * at the default priority 160, below the engine and FMOD threads (159), so it only runs when a core
 * has nothing at 159, and any wait longer than about one 2.7 ms block is a gap in the sound. Fine
 * while its core happens to be quiet, crackle when it shares a busy one (after a resume the threads
 * may sit differently; a lighter frame, such as the pause menu, lets it catch up). Its own work per
 * block is small (a 512 B mix and the enqueue), so it now runs above the game: the first time FMOD's
 * enqueue helper (libfmodex 0xaeb40, called from the queue callback 0xaed74 on that thread) runs on a
 * thread named "OpenSLES Playback", that thread gets priority 96. Off: ux0:data/warband/noaudioprio. */
#define AUDIO_OUT_PRIO 96
static int (*sl_enqueue_orig)(void *out);
static volatile SceUID sl_seen_tid = -1;
static int sl_enqueue_hook(void *out) {
	SceUID me = sceKernelGetThreadId();
	if (me != sl_seen_tid) {
		sl_seen_tid = me;
		SceKernelThreadInfo ti;
		sceClibMemset(&ti, 0, sizeof(ti));
		ti.size = sizeof(ti);
		if (sceKernelGetThreadInfo(0, &ti) >= 0 && !strcmp(ti.name, "OpenSLES Playback") &&
		    ti.currentPriority > AUDIO_OUT_PRIO) {
			int r = sceKernelChangeThreadPriority(0, AUDIO_OUT_PRIO);
			sceClibPrintf("[audio] OpenSLES Playback 0x%08X priority %d -> %d (0x%X)\n", me, ti.currentPriority,
			              AUDIO_OUT_PRIO, r);
		}
	}
	return sl_enqueue_orig(out);
}

void so_patch(void) {
	kuser_patch();
	{
		lodfar = !dev_file(DATA_PATH "nolodfar");
	}
	// Engine's own operator new -> our allocator (spill pools + per-caller accounting).
	hook_addr((uintptr_t)so_symbol(&so_mod, "_Znwj"), (uintptr_t)&new_warband);
	hook_addr((uintptr_t)so_symbol(&so_mod, "_Znaj"), (uintptr_t)&new_warband);
	{
		static const uint32_t mx[2] = { 0xE92D4FF0, 0xED2D8B02 }; /* push {r4-fp,lr}; vpush {d8} (0x1dd1c8) */
		uintptr_t mr = (uintptr_t)so_symbol(&so_mod, "_ZN7rglMesh4readER12rglIO_Streami");
		mesh_read_orig = (void *)(mr ? make_trampoline(mr, (uintptr_t)&mesh_read_hooked, mx) : 0);
		if (!mesh_read_orig)
			mesh_read_hook = hook_addr(mr, (uintptr_t)&mesh_read_hooked);
		sceClibPrintf("[lod] rglMesh::read hook: %s\n", mesh_read_orig ? "trampoline" : "so_continue");
	}
	// Boot: several loading steps per frame (bootload.c).
	void bootload_patch(void);
	bootload_patch();
	// Mesh data of large meshes goes to a cache file until it is needed (lazymesh.c).
	if (lazymesh_patch()) {
		lazymesh_init();
		lazy_on = 1;
	}
	// Site visitor records are built on first use, not for every scene (visitors.c).
	visitors_patch();
	// English/Turkish: set_language hook + per-frame switch on the engine thread (lang.c).
	lang_patch();
	// Options: "Front Touch Screen" and "Türkçe" rows, config saved on close (options_patch.c).
	options_patch();
	// Front-touch tap continues conversations, yes/no boxes and map waits (tapconfirm.c).
	void tapconfirm_patch(void);
	tapconfirm_patch();
	// Custom Battle designer: gamepad panels on L/R (cbnav.c).
	void cbnav_patch(void);
	cbnav_patch();
	// Main menu opens with its first item highlighted for the gamepad (menufocus.c).
	void menufocus_patch(void);
	menufocus_patch();
	// Load Game: Cross / tap on a save box loads it; Square selects it for Delete (loadsave.c).
	void loadsave_patch(void);
	loadsave_patch();
	// Character screen: last point of a group spent -> focus the next group / Done, not the name box (charfocus.c).
	void charfocus_patch(void);
	charfocus_patch();
	// Memory probes around mission setup/teardown (warband.c).
	void warband_mission_patch(void);
	warband_mission_patch();
	// Memory governor hooks (terrain key, manifold edge reserve), autosave verify, [hitch] probes.
	memgov_patch();
	void savefast_patch(void);
	savefast_patch();
	void hitch_patch(void);
	hitch_patch();
	void ctlcheat_patch(void);
	ctlcheat_patch();
	// Character shadows on/off per mission, rgl_config.txt keeps the user's values (shadowauto.c).
	void shadowauto_patch(void);
	shadowauto_patch();
	// Game thread split, frame limiter sleep, LOD histogram ([gth] line, perfgame.c).
	void perfgame_patch(void);
	perfgame_patch();
	// GLSL sources from one pack file instead of ~460 card lookups (glslpack.c).
	void glslpack_patch(void);
	glslpack_patch();
	if (vtext_patch)
		vtext_patch();
	else
		sceClibPrintf("[vtext] not linked\n");
	// Mission::clear_scene / start_new_mission_aux reset 251 agent groups (multiplayer player groups);
	// single player clamps every group index to 0..7. Each group keeps 9 x 4280 B: 16 MB for nothing.
	{
		uintptr_t cs = (uintptr_t)so_symbol(&so_mod, "_ZN7Mission11clear_sceneEv") + 0x75C;
		uintptr_t sn = (uintptr_t)so_symbol(&so_mod, "_ZN7Mission21start_new_mission_auxEv") + 0x45C;
		uint32_t c8 = 0xE3500008; /* cmp r0, #8 (was cmp r0, #251) */
		if (*(uint32_t *)cs == 0xE35000FB && *(uint32_t *)sn == 0xE35000FB) {
			kuKernelCpuUnrestrictedMemcpy((void *)cs, &c8, 4);
			kuKernelCpuUnrestrictedMemcpy((void *)sn, &c8, 4);
		} else
			sceClibPrintf("[mem] agent group loop patch site mismatch\n");
	}
	// Terrain_generator grass pool (static ctor): 262144 x 164 B = 42 MB -> 32768 x 164 B = 5.2 MB.
	// Every append checks count < cap, so a full pool only places less grass.
	{
		uintptr_t tg = (uintptr_t)so_symbol(&so_mod, "_ZN17Terrain_generatorC2Ev");
		uint32_t cap = 0xE3A01902 /* mov r1, #0x8000 */, sz = 0xE3A00852 /* mov r0, #0x520000 */;
		if (*(uint32_t *)(tg + 0x120) == 0xE3A01701 && *(uint32_t *)(tg + 0x128) == 0xE3A00629) {
			kuKernelCpuUnrestrictedMemcpy((void *)(tg + 0x120), &cap, 4);
			kuKernelCpuUnrestrictedMemcpy((void *)(tg + 0x128), &sz, 4);
		} else
			sceClibPrintf("[mem] grass pool patch site mismatch\n");
	}
	// Sound effects: rglSound_manager::load_sound calls createSound with FMOD_2D|FMOD_CREATESAMPLE
	// (0x108), which decodes each Ogg to PCM (~10x). Use FMOD_CREATECOMPRESSEDSAMPLE (0x208).
	{
		uintptr_t ls = (uintptr_t)so_symbol(&so_mod, "_ZN16rglSound_manager10load_soundERK9rglStringb") + 0x40;
		uint32_t mode = 0xE3A02F82; /* mov r2, #0x208 */
		if (*(uint32_t *)ls == 0xE3A02F42)
			kuKernelCpuUnrestrictedMemcpy((void *)ls, &mode, 4);
		else
			sceClibPrintf("[snd] load_sound patch site mismatch: %08X\n", *(uint32_t *)ls);
	}
	// Audio output: FMOD's OpenSL output asks CreateAudioPlayer for
	// SL_IID_ANDROIDCONFIGURATION as a required interface and then calls
	// SetConfiguration on it. Our OpenSL ES has no Android interfaces, so every
	// attempt failed and the game fell back to FMOD's AudioTrack output, which
	// nothing pumps on Vita (no sound at all). Mark the interface optional and
	// skip the configuration block (straight to Realize).
	{
		uintptr_t req = (uintptr_t)fmod_mod.load_addr + 0xef718, br = (uintptr_t)fmod_mod.load_addr + 0xafa90;
		uint32_t zero = 0, b = 0xEA000015; /* b 0xafaec */
		if (*(uint32_t *)req == 1 && *(uint32_t *)br == 0xE595329C && *(uint32_t *)(br + 0x5C) == 0xE595329C) {
			kuKernelCpuUnrestrictedMemcpy((void *)req, &zero, 4);
			kuKernelCpuUnrestrictedMemcpy((void *)br, &b, 4);
			if (!port_flag("noaudioprio")) { /* see sl_enqueue_hook */
				static const uint32_t ex[2] = { 0xE59032A4, 0xE59022A8 }; /* ldr r3,[r0,#0x2a4]; ldr r2,[r0,#0x2a8] */
				uintptr_t enq = (uintptr_t)fmod_mod.load_addr + 0xaeb40;
				sl_enqueue_orig = (void *)make_trampoline(enq, (uintptr_t)&sl_enqueue_hook, ex);
			}
			so_flush_caches(&fmod_mod);
			sceClibPrintf("[audio] FMOD OpenSL patched (no Android config), output thread priority %s\n",
			              sl_enqueue_orig ? "raised on first use" : port_flag("noaudioprio") ? "default (noaudioprio)" : "default (hook failed)");
		} else
			sceClibPrintf("[audio] FMOD OpenSL patch site mismatch: %08X %08X\n", *(uint32_t *)req, *(uint32_t *)br);
	}
	// Music: check_music opens tracks as FMOD nonblocking streams and treats any
	// state other than READY/ERROR (i.e. LOADING) as a failure, without releasing
	// the Sound. start_track then reopens the file every poll: a leak until OOM.
	// Keep polling LOADING streams (branch past the failure path, flag kept set),
	// and release any abandoned handle before a new open.
	{
		uintptr_t cm = (uintptr_t)so_symbol(&so_mod, "_ZN16rglSound_manager11check_musicEv");
		uint32_t s0 = 0x1A0000A8, s1 = 0x1A000036; /* bne 0x20c9dc / bne 0x20cc20 */
		if (cm && *(uint32_t *)(cm + 0x288) == 0x1A00008E && *(uint32_t *)(cm + 0x694) == 0x1A00001C) {
			kuKernelCpuUnrestrictedMemcpy((void *)(cm + 0x288), &s0, 4);
			kuKernelCpuUnrestrictedMemcpy((void *)(cm + 0x694), &s1, 4);
			static const uint32_t ex[2] = { 0xE92D48F0, 0xE24DD008 };
			uintptr_t st = (uintptr_t)so_symbol(&so_mod, "_ZN16rglSound_manager11start_trackEiRKi");
			sound_release = (void *)so_symbol(&fmod_mod, "_ZN4FMOD5Sound7releaseEv");
			start_track_orig = (void *)(st && sound_release ? make_trampoline(st, (uintptr_t)&start_track_hook, ex) : 0);
			sceClibPrintf("[music] patched, start_track hook %s\n", start_track_orig ? "on" : "off");
			static const uint32_t gx[2] = { 0xE92D4070, 0xE24DD010 };
			uintptr_t go = (uintptr_t)so_symbol(&fmod_mod, "_ZN4FMOD5Sound12getOpenStateEP14FMOD_OPENSTATEPjPbS4_");
			get_open_state_orig = (void *)(go ? make_trampoline(go, (uintptr_t)&get_open_state_hook, gx) : 0);
			uintptr_t cs = (uintptr_t)so_symbol(&fmod_mod, "_ZN4FMOD6System11createSoundEPKcjP22FMOD_CREATESOUNDEXINFOPPNS_5SoundE");
			create_sound_orig = (void *)(cs ? make_trampoline(cs, (uintptr_t)&create_sound_hook, gx) : 0);
			so_flush_caches(&fmod_mod); /* FMOD text was flushed at load; we just wrote two hooks into it */
			/* Music gaps: with the slot free and a situation set, a track of the
			 * situation starts with a 1% chance per check_music call (~every 0.53 s): literal 0.01f at
			 * +0x88c, read only by the vldr at +0x82c (compare at +0x834). 0.05f: mean wait ~53 s ->
			 * ~11 s. Off: ux0:data/warband/nomusicfast. */
			{
				static const uint32_t p05 = 0x3D4CCCCD; /* 0.05f */
				if (port_flag("nomusicfast"))
					sceClibPrintf("[music] start chance 1%% per check (nomusicfast)\n");
				else if (*(uint32_t *)(cm + 0x88c) == 0x3C23D70A && *(uint32_t *)(cm + 0x82c) == 0xED9F1A16) {
					kuKernelCpuUnrestrictedMemcpy((void *)(cm + 0x88c), &p05, 4);
					sceClibPrintf("[music] start chance 5%% per check (was 1%%)\n");
				} else
					sceClibPrintf("[music] start chance patch site mismatch: %08X %08X\n", *(uint32_t *)(cm + 0x88c),
					              *(uint32_t *)(cm + 0x82c));
			}
		} else
			sceClibPrintf("[music] check_music patch site mismatch\n");
	}

	// No multiplayer on Vita: Initial_window::activate takes the engine's own has_multiplayer == 0
	// path (button not created, gamepad neighbour chain without it). Actions are keyed by widget
	// pointer in Initial_window::check, so the other entries are unaffected.
	// Button geometry comes from game_variables.txt under "initial_<widget name>_*" (the name arg of
	// widget_create_transparent_button is used only to build that key), so the empty MP slot (y 0.33)
	// would stay. Shift the names of the three buttons below it up by one slot: these are literal-pool
	// words (GOT 0x3d7128 + literal = string), each loaded by exactly one ldr. Labels keep their own
	// text keys (+0x14B4/+0x14BC/+0x14C4). Only valid together with the beq -> b patches.
	{
		uintptr_t ia = (uintptr_t)so_symbol(&so_mod, "_ZN14Initial_window8activateEv");
		uint32_t b1 = 0xEA00002B, b2 = 0xEA00007A; /* beq -> b */
		static const uint32_t names[3] = {
			0xFFFDB05A, /* +0x14B0: "custom_battle_button" -> "multiplayer_button"   (y 0.28 -> 0.33) */
			0xFFFDB06D, /* +0x14B8: "options_button"       -> "custom_battle_button" (y 0.23 -> 0.28) */
			0xFFFDA663, /* +0x14C0: "credits_button"       -> "options_button"       (y 0.18 -> 0.23) */
		};
		if (ia && *(uint32_t *)(ia + 0x3E8) == 0x0A00002B && *(uint32_t *)(ia + 0xF20) == 0x0A00007A &&
		    *(uint32_t *)(ia + 0x14B0) == 0xFFFDB06D && *(uint32_t *)(ia + 0x14B8) == 0xFFFDA663 &&
		    *(uint32_t *)(ia + 0x14C0) == 0xFFFDB093) {
			kuKernelCpuUnrestrictedMemcpy((void *)(ia + 0x3E8), &b1, 4);
			kuKernelCpuUnrestrictedMemcpy((void *)(ia + 0xF20), &b2, 4);
			kuKernelCpuUnrestrictedMemcpy((void *)(ia + 0x14B0), &names[0], 4);
			kuKernelCpuUnrestrictedMemcpy((void *)(ia + 0x14B8), &names[1], 4);
			kuKernelCpuUnrestrictedMemcpy((void *)(ia + 0x14C0), &names[2], 4);
		} else if (ia)
			sceClibPrintf("[mp] Initial_window patch site mismatch: %08X %08X %08X %08X %08X\n",
			              *(uint32_t *)(ia + 0x3E8), *(uint32_t *)(ia + 0xF20), *(uint32_t *)(ia + 0x14B0),
			              *(uint32_t *)(ia + 0x14B8), *(uint32_t *)(ia + 0x14C0));
		else
			sceClibPrintf("[mp] Initial_window::activate not found\n");
	}
	// The .lodN meshes are emptied when read (memory), but create_meta_mesh_copy
	// still attaches them and render picks LOD 1-4 a few metres away: distant
	// soldiers vanished, only weapons and banners stayed. Keep cur_lod at 0 (the
	// renderers write 0 first, then branch into the distance thresholds).
	//
	// Far LOD (lodfar): rglSkeleton::render steps cur_lod (+0x74) up while the quality q
	// (K / distance^2) is below 0.01 / 0.0025 / 0.000625 / 0.000156 and the meta mesh has that
	// many levels (+0x70). Thresholds 1 and 2 become 0.000625 too and the first level test asks
	// for 4 levels instead of 2: a meta mesh with a .lod3 goes from 0 straight to 3 (and 4
	// beyond 0.000156); one without stays at 0. Slots 1-2 (emptied .lod1/.lod2) are only
	// written transiently inside the function, never rendered. Props keep lod 0 (rglEntity).
	{
		uintptr_t sk = (uintptr_t)so_symbol(&so_mod, "_ZN11rglSkeleton6renderEP17rglRender_contextRK15rglMatrix_frameRKf");
		uintptr_t en = (uintptr_t)so_symbol(&so_mod, "_ZN9rglEntity6renderEP17rglRender_contextR23rglRender_prerequisites");
		struct { uintptr_t at; uint32_t old, new; } lp[3] = {
			{ sk + 0x10C, 0x5A000023, 0xEA000023 }, /* bone-attached items */
			{ sk + 0x280, 0x5A000021, 0xEA000021 }, /* skinned: body, armour, head, horse */
			{ en + 0x164, 0x5A00001F, 0xEA00001F }, /* scene props, items on the ground */
		};
		struct { uintptr_t at; uint32_t old, new; } fp[4] = {
			{ sk + 0x114, 0xE3510002, 0xE3510004 }, /* bone-attached: cmp count, #2 -> #4 */
			{ sk + 0x288, 0xE3510002, 0xE3510004 }, /* skinned:       cmp count, #2 -> #4 */
			{ sk + 0x39C, 0x3C23D70B, 0x3A23D70B }, /* literal 0.01   -> 0.000625 */
			{ sk + 0x3A0, 0x3B23D70B, 0x3A23D70B }, /* literal 0.0025 -> 0.000625 */
		};
		int ok = sk && en;
		for (int i = 0; ok && i < 3; i++)
			ok = *(uint32_t *)lp[i].at == lp[i].old;
		int far_ok = ok && lodfar && *(uint32_t *)(sk + 0x3A4) == 0x3A23D70B && *(uint32_t *)(sk + 0x3A8) == 0x3923D70B;
		for (int i = 0; far_ok && i < 4; i++)
			far_ok = *(uint32_t *)fp[i].at == fp[i].old;
		if (far_ok) {
			for (int i = 0; i < 4; i++)
				kuKernelCpuUnrestrictedMemcpy((void *)fp[i].at, &fp[i].new, 4);
			kuKernelCpuUnrestrictedMemcpy((void *)lp[2].at, &lp[2].new, 4);
			lodfar = 2;
			sceClibPrintf("[lod] far LOD on: agents lod 0, lod3 beyond ~30 m, lod4 beyond ~60 m; props lod 0\n");
		} else if (ok) {
			for (int i = 0; i < 3; i++)
				kuKernelCpuUnrestrictedMemcpy((void *)lp[i].at, &lp[i].new, 4);
			sceClibPrintf("[lod] render LOD fixed at 0%s\n", lodfar ? " (far LOD patch site mismatch)" : " (nolodfar)");
			lodfar_failed = lodfar != 0;
			lodfar = 0; /* mesh reads (after so_patch) drop every LOD again */
		} else
			sceClibPrintf("[lod] render LOD patch site mismatch\n");
		if (!ok) {
			lodfar_failed = lodfar != 0;
			lodfar = 0;
		}
	}
	// skelbone (default on, off: ux0:data/warband/noskelbone). rglSkeleton::render's bone loop
	// (0x1d862c..0x1d87d8) computes transform_to_parent(entity frame, bone frame) into sp+8 and
	// copies it to sp+72 for every bone (~22 per skeleton, ~3000 a frame at 53v53), but the result
	// is only passed to the bone's attached meshes (+0x1e0..+0x1e4) and meta meshes (+0x1ec..+0x1f0):
	// weapons, shields, scabbards, quivers. The loop head now skips bones with neither (straight to
	// the next-bone code at 0x1d87cc; r0 still holds the bones pointer there) and lets
	// transform_to_parent write sp+72 directly. transform_to_parent writes only its destination (the
	// 12 matrix floats; the 4 pad words were stack garbage before and still are) and its inputs do not
	// overlap sp+72, so the attached meshes get the same frame bytes in the same call order.
	{
		uintptr_t at = so_mod.text_base + 0x1d862c;
		static const uint32_t old_w[21] = {
			0xe0200698, 0xe28d5008, 0xe59d1004, 0xe2802084, 0xe1a00005, 0xebfa5877, 0xe2850010,
			0xf4652acf, 0xf4600acf, 0xe2850020, 0xf4604acf, 0xe2850030, 0xe3a05000, 0xf4606acf,
			0xe28a0030, 0xf4406acf, 0xe28a0020, 0xf4404acf, 0xe28a0010, 0xf4400acf, 0xf44a2acf,
		};
		static const uint32_t new_w[21] = {
			0xe0220698, /* mla   r2, r8, r6, r0      bone                          */
			0xe59211e0, /* ldr   r1, [r2, #0x1e0]    meshes begin                  */
			0xe59231e4, /* ldr   r3, [r2, #0x1e4]    meshes end                    */
			0xe1510003, /* cmp   r1, r3                                            */
			0x059211ec, /* ldreq r1, [r2, #0x1ec]    meta meshes begin             */
			0x059231f0, /* ldreq r3, [r2, #0x1f0]    meta meshes end               */
			0x01510003, /* cmpeq r1, r3                                            */
			0x0a00005f, /* beq   0x1d87cc            nothing attached: next bone   */
			0xe59d1004, /* ldr   r1, [sp, #4]        entity frame                  */
			0xe2822084, /* add   r2, r2, #0x84       bone frame                    */
			0xe1a0000a, /* mov   r0, sl              sp+72                         */
			0xebfa5871, /* bl    transform_to_parent (0x6e824)                     */
			0xe3a05000, /* mov   r5, #0                                            */
			0xea000006, /* b     0x1d8680            attachment loops              */
			0xe320f000, 0xe320f000, 0xe320f000, 0xe320f000, 0xe320f000, 0xe320f000, 0xe320f000,
		};
		int match = memcmp((void *)at, old_w, sizeof(old_w)) == 0;
		if (dev_file(DATA_PATH "noskelbone"))
			sceClibPrintf("[skelbone] off (noskelbone)\n");
		else if (match) {
			kuKernelCpuUnrestrictedMemcpy((void *)at, new_w, sizeof(new_w));
			sceClibPrintf("[skelbone] bone loop skips bones with nothing attached\n");
		} else
			sceClibPrintf("[skelbone] patch site mismatch: %08X %08X\n", *(uint32_t *)at, *(uint32_t *)(at + 0x14));
	}
	// nom2m (A/B, default OFF: ux0:data/warband/nom2m): rglMesh::render merges meshes whose
	// material has flag 0x40000 (or 0x80000 with few vertices) on the CPU into a per-material batch
	// mesh (get_lod_mesh_by_material + render_mesh_to_mesh, re-uploaded every frame in fill_buffers):
	// 412-432 merges/frame, 18-21 ms on the game thread at 53v53 ([gth4] mesh2mesh). The patch
	// sends both flags to the normal per-mesh path at 0x1de1c0, the path the engine itself takes
	// once a batch passes 1000 vertices (bhi at 0x1de108). Same geometry and material, drawn one by
	// one: the draw order among alpha-blended pieces can differ, so it stays behind the switch.
	{
		if (dev_file(DATA_PATH "nom2m")) {
			uintptr_t at = so_mod.text_base + 0x1de084;
			uint32_t b = 0xEA00004D; /* beq 0x1de120 -> b 0x1de1c0 */
			if (*(uint32_t *)at == 0x0A000025 && *(uint32_t *)(so_mod.text_base + 0x1de108) == 0x8A00002C &&
			    *(uint32_t *)(so_mod.text_base + 0x1de080) == 0xE3120701) {
				kuKernelCpuUnrestrictedMemcpy((void *)at, &b, 4);
				sceClibPrintf("[m2m] CPU mesh batching off (nom2m): every mesh drawn on its own\n");
			} else
				sceClibPrintf("[m2m] nom2m patch site mismatch: %08X\n", *(uint32_t *)at);
		}
	}
	// get_meta_mesh_lods: "cmp r2, #'.'" -> "cmp r2, #0xFF": never attach "<base>.lodN" meshes.
	uint32_t lod_patch = 0xE35200FF;
	uintptr_t lod_at = (uintptr_t)so_symbol(&so_mod, "_ZN19rglResource_manager18get_meta_mesh_lodsERK9rglStringP11rglMesh_lod") + 0xE8;
	if (*(uint32_t *)lod_at == 0xE352002E)
		kuKernelCpuUnrestrictedMemcpy((void *)lod_at, &lod_patch, 4);
	else
		sceClibPrintf("[lod] get_meta_mesh_lods patch site mismatch: %08X\n", *(uint32_t *)lod_at);
	// Sample hook with symbol name
	// hook_addr((uintptr_t)so_symbol(&so_mod, "_ZN6glitch2os7Printer5printEPKcz"), (uintptr_t)&hookedFunction);
	// Or with offset
	// hook_addr((uintptr_t)so_mod.text_base + 0xdeadbabe, (uintptr_t)&hookedFunction);
	// If you use SO_CONTINUE, define a so_hook before the function and assign to it
	// function_hook = hook_addr(...);
	// Engine hot spots (enghot.c): add_flora noise table (BL patches at 0x11c1a8 and the four
	// add_flora calls, no prologue hook). Off: ux0:data/warband/noflturb.
	void enghot_patch(void);
	enghot_patch();
	// [loadprof] mission load profile (loadprof.c). Last: its trampolines must not take a prologue
	// another module checks later. Off: ux0:data/warband/noloadprof.
	void loadprof_patch(void);
	loadprof_patch();
}