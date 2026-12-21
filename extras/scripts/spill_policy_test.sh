#!/bin/sh
# Host test of spill arena selection rules (source/spill_policy.h).
# No game files or device needed. Usage: extras/scripts/spill_policy_test.sh
set -eu
REPO=$(cd "$(dirname "$0")/../.." && pwd)
CC=${CC:-cc}
OUT=${TMPDIR:-/tmp}/spill_policy_test
$CC -O2 -Wall -Wextra -I"$REPO/source" -o "$OUT" \
    "$REPO/extras/scripts/spill_policy_test.c"
"$OUT"
