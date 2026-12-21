#ifndef WARBAND_SPILL_POLICY_H
#define WARBAND_SPILL_POLICY_H
/* spill_policy.h - which spill arena may serve a request (source/warband.c), host-testable.
 *
 * The cached PHYCONT memory (12 MB by default) is split into two arenas:
 *   phymajor (11 MB default): requests >= SPILL_LARGE_MIN only. Keeps one contiguous cached block
 *            for the large allocation a mission setup can ask for (manifold edge/face vectors,
 *            large lazy mesh reloads); a fragmented newlib heap cannot serve those blocks even
 *            when its total free memory is large enough.
 *   phycont  (1 MB default): shared arena for the smaller spill blocks.
 * CDRAM (uncached) remains the general-purpose tier. Cold sites (Game::load_module_data etc.)
 * stay CDRAM-only, and FMOD/cold data uses CDRAM before the shared cached arena, never phymajor.
 * The total PHYCONT size is still set by ux0:data/warband/spillphy (4..22 MB).
 *
 * This header has no platform dependencies: extras/scripts/spill_policy_test.sh tests it on the
 * host. */
#include <stddef.h>

#define SPILL_LARGE_MIN (2u * 1024 * 1024)

typedef enum {
    SPILL_ARENA_SHARED = 0, /* cached PHYCONT, shared arena */
    SPILL_ARENA_LARGE = 1,  /* cached PHYCONT, requests >= SPILL_LARGE_MIN */
    SPILL_ARENA_CDRAM = 2,  /* uncached CDRAM tier */
    SPILL_ARENA_OTHER = 3,  /* platform pool (Vita3K user tier) */
} spill_arena;

/* cold: 0 normal, 1 FMOD/cold data, 2 cold site (CDRAM/platform tier only). */
static inline int spill_tier_allowed(int role, size_t size, int cold) {
    if (cold == 2)
        return role == SPILL_ARENA_CDRAM || role == SPILL_ARENA_OTHER;
    if (role == SPILL_ARENA_LARGE)
        return cold == 0 && size >= SPILL_LARGE_MIN;
    return 1;
}

/* The stale-failure shortcut in spill_alloc_lr_ex() may skip small/medium requests, but a large
 * request (>= SPILL_LARGE_MIN) must always search the arenas: it is the request whose failure can
 * end a scene load, and the failure watermark can be stale after earlier spill-full episodes. */
static inline int spill_skip_ok(size_t size, int may_skip) {
    return may_skip && size < SPILL_LARGE_MIN;
}
#endif
