/*
 * Host test of lib/falso_ndk/shim/fndk_controls_math.h (stick deadzone normalisation).
 * Values are the raw analog samples divided as in pollPad(): (sample - 128) / 128.
 */
#include <math.h>
#include <stdio.h>

#include "shim/fndk_controls_math.h"

static int fails;

static void check_near(const char *name, float got, float want) {
    if (fabsf(got - want) > 0.002f) {
        printf("FAIL %s: got %.6f, want %.6f\n", name, got, want);
        fails++;
    } else {
        printf("PASS %s\n", name);
    }
}

int main(void) {
    const float in = 0.20f, out = 0.99f;
    float at_edge = fndk_coord_normalize((154.0f - 128.0f) / 128.0f, in, out);
    float inside = fndk_coord_normalize((153.0f - 128.0f) / 128.0f, in, out);
    float mid = fndk_coord_normalize(0.595f, in, out);
    float neg_edge = fndk_coord_normalize(-(154.0f - 128.0f) / 128.0f, in, out);
    float neg_mid = fndk_coord_normalize(-0.595f, in, out);

    check_near("centre is 0", fndk_coord_normalize(0.0f, in, out), 0.0f);
    check_near("inside deadzone is 0", inside, 0.0f);
    check_near("positive edge starts near 0", at_edge, (0.203125f - in) / (out - in));
    check_near("midpoint is 0.5", mid, 0.5f);
    check_near("outer edge is 1", fndk_coord_normalize(out, in, out), 1.0f);
    check_near("full scale stays 1", fndk_coord_normalize(1.0f, in, out), 1.0f);
    check_near("negative edge starts near 0", neg_edge, -(0.203125f - in) / (out - in));
    check_near("negative midpoint is -0.5", neg_mid, -0.5f);
    check_near("negative outer edge is -1", fndk_coord_normalize(-out, in, out), -1.0f);

    /* Continuity at the deadzone edge: there is no jump to ~0.36. */
    float jump = fabsf(at_edge - inside);
    if (jump > 0.01f) {
        printf("FAIL deadzone edge continuity: jump %.6f\n", jump);
        fails++;
    } else {
        printf("PASS deadzone edge continuity: jump %.6f\n", jump);
    }

    /* Monotonic on the positive side. */
    float prev = -1.0f;
    int mono = 1;
    for (int i = 0; i <= 100; i++) {
        float v = fndk_coord_normalize(i / 100.0f, in, out);
        if (v + 1e-6f < prev)
            mono = 0;
        prev = v;
    }
    if (!mono) {
        printf("FAIL normalisation is not monotonic\n");
        fails++;
    } else {
        printf("PASS normalisation is monotonic\n");
    }

    return fails ? 1 : 0;
}
