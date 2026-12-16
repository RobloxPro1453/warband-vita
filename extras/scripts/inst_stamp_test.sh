#!/bin/sh
# Host test of install.ok (WBINST) stamp parsing and matching (source/install/inststamp.h).
# No game files or device needed. Usage: extras/scripts/inst_stamp_test.sh
set -eu
REPO=$(cd "$(dirname "$0")/../.." && pwd)
CC=${CC:-cc}
OUT=${TMPDIR:-/tmp}/inst_stamp_test
$CC -O2 -Wall -Wextra -I"$REPO/source" -o "$OUT" \
    "$REPO/extras/scripts/inst_stamp_test.c"
"$OUT"
