/*
 * shim/fndk_controls_math.h - analog stick deadzone normalisation for pollPad().
 *
 * Kept free of Vita and Android headers so the same code can be built by a host test
 * (extras/scripts/fndk_controls_math_test.sh).
 */
#ifndef FNDK_CONTROLS_MATH_H
#define FNDK_CONTROLS_MATH_H

#include <math.h>

/* Linear interpolation: y at x=x2 on the segment (x1,y1)-(x3,y3). */
static inline float fndk_lerp(float x1, float y1, float x3, float y3, float x2) {
    return ((x2 - x1) * (y3 - y1) / (x3 - x1)) + y1;
}

/* Map an axis sample to [-1, 1]: 0 inside deadzone_min, 1 at deadzone_max.
 * Both endpoints must be symmetric and 0 < deadzone_min < deadzone_max <= 1. */
static inline float fndk_coord_normalize(float val, float deadzone_min, float deadzone_max) {
    float sign = (val < 0.0f) ? -1.0f : 1.0f;

    if (fabsf(val) < deadzone_min) return 0.0f;
    if (fabsf(val) > deadzone_max) return sign;
    return fndk_lerp(deadzone_min * sign, 0.0f, deadzone_max * sign, sign, val);
}

#endif
