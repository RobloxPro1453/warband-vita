/* Host test of source/spill_policy.h: which spill arena may serve a request.
 * Covers the arena split (phymajor only for large normal requests), cold/cold-site rules,
 * platform (Vita3K) pools and the stale-failure skip rule for large requests. */
#include <stdio.h>
#include "spill_policy.h"

static int fails;
#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                                     \
            fails++;                                                                                                   \
        }                                                                                                              \
    } while (0)

/* mirrors the tier loop in spill_alloc_locked(): device pools are ordered
 * { phymajor (LARGE), phycont (SHARED), cdram (CDRAM) }; cold requests walk them in reverse. */
static int first_device_arena(size_t size, int cold) {
    static const int roles[3] = { SPILL_ARENA_LARGE, SPILL_ARENA_SHARED, SPILL_ARENA_CDRAM };
    for (int k = 0; k < 3; k++) {
        int i = cold ? 2 - k : k;
        if (spill_tier_allowed(roles[i], size, cold))
            return roles[i];
    }
    return -1;
}

int main(void) {
    static const size_t small[] = { 0, 16, 4096, 48 * 1024, 512 * 1024, 1024 * 1024, SPILL_LARGE_MIN - 1 };
    static const size_t large[] = { SPILL_LARGE_MIN, 3 * 1024 * 1024, 6723 * 1024, 7899 * 1024, 12 * 1024 * 1024 };

    /* normal requests: the dedicated arena is only for requests >= SPILL_LARGE_MIN */
    for (unsigned i = 0; i < sizeof(small) / sizeof(small[0]); i++) {
        size_t s = small[i];
        CHECK(!spill_tier_allowed(SPILL_ARENA_LARGE, s, 0));
        CHECK(spill_tier_allowed(SPILL_ARENA_SHARED, s, 0));
        CHECK(spill_tier_allowed(SPILL_ARENA_CDRAM, s, 0));
        CHECK(spill_tier_allowed(SPILL_ARENA_OTHER, s, 0));
        CHECK(first_device_arena(s, 0) == SPILL_ARENA_SHARED);
    }
    for (unsigned i = 0; i < sizeof(large) / sizeof(large[0]); i++) {
        size_t s = large[i];
        CHECK(spill_tier_allowed(SPILL_ARENA_LARGE, s, 0));
        CHECK(spill_tier_allowed(SPILL_ARENA_SHARED, s, 0));
        CHECK(spill_tier_allowed(SPILL_ARENA_CDRAM, s, 0));
        CHECK(spill_tier_allowed(SPILL_ARENA_OTHER, s, 0));
        CHECK(first_device_arena(s, 0) == SPILL_ARENA_LARGE);
    }

    /* cold (FMOD / cold data): CDRAM first, shared cached arena as fallback, never the large arena */
    for (unsigned i = 0; i < sizeof(small) / sizeof(small[0]); i++) {
        CHECK(!spill_tier_allowed(SPILL_ARENA_LARGE, small[i], 1));
        CHECK(spill_tier_allowed(SPILL_ARENA_SHARED, small[i], 1));
        CHECK(first_device_arena(small[i], 1) == SPILL_ARENA_CDRAM);
    }
    for (unsigned i = 0; i < sizeof(large) / sizeof(large[0]); i++) {
        CHECK(!spill_tier_allowed(SPILL_ARENA_LARGE, large[i], 1));
        CHECK(spill_tier_allowed(SPILL_ARENA_SHARED, large[i], 1));
        CHECK(first_device_arena(large[i], 1) == SPILL_ARENA_CDRAM);
    }

    /* cold site (cold == 2): CDRAM / platform tier only, for every size */
    for (unsigned i = 0; i < sizeof(small) / sizeof(small[0]); i++) {
        CHECK(!spill_tier_allowed(SPILL_ARENA_SHARED, small[i], 2));
        CHECK(!spill_tier_allowed(SPILL_ARENA_LARGE, small[i], 2));
        CHECK(spill_tier_allowed(SPILL_ARENA_CDRAM, small[i], 2));
        CHECK(spill_tier_allowed(SPILL_ARENA_OTHER, small[i], 2));
        CHECK(first_device_arena(small[i], 2) == SPILL_ARENA_CDRAM);
    }
    for (unsigned i = 0; i < sizeof(large) / sizeof(large[0]); i++) {
        CHECK(!spill_tier_allowed(SPILL_ARENA_SHARED, large[i], 2));
        CHECK(!spill_tier_allowed(SPILL_ARENA_LARGE, large[i], 2));
        CHECK(spill_tier_allowed(SPILL_ARENA_CDRAM, large[i], 2));
        CHECK(first_device_arena(large[i], 2) == SPILL_ARENA_CDRAM);
    }

    /* stale-failure skip: small/medium requests may skip, large requests always search */
    for (unsigned i = 0; i < sizeof(small) / sizeof(small[0]); i++) {
        CHECK(spill_skip_ok(small[i], 0) == 0);
        CHECK(spill_skip_ok(small[i], 1) == 1);
    }
    for (unsigned i = 0; i < sizeof(large) / sizeof(large[0]); i++) {
        CHECK(spill_skip_ok(large[i], 0) == 0);
        CHECK(spill_skip_ok(large[i], 1) == 0);
    }

    if (fails) {
        printf("spill_policy_test: %d failure(s)\n", fails);
        return 1;
    }
    printf("spill_policy_test: all checks passed\n");
    return 0;
}
