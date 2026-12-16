#!/bin/sh
# Host test of the analog stick deadzone normalisation used by FalsoNDK's pollPad()
# (lib/falso_ndk/shim/fndk_controls_math.h). No game files or device needed.
# Usage: extras/scripts/fndk_controls_math_test.sh
set -eu
REPO=$(cd "$(dirname "$0")/../.." && pwd)
CC=${CC:-cc}
OUT=${TMPDIR:-/tmp}/fndk_controls_math_test
$CC -O2 -Wall -Wextra -I"$REPO/lib/falso_ndk" -o "$OUT" \
    "$REPO/extras/scripts/fndk_controls_math_test.c" -lm
"$OUT"
