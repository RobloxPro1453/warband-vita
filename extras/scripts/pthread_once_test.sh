#!/bin/sh
# Host test of source/reimpl/pthr_once.h (pthread_once starts and waits correctly).
# No game files or device needed. Usage: extras/scripts/pthread_once_test.sh
set -eu
REPO=$(cd "$(dirname "$0")/../.." && pwd)
CC=${CC:-cc}
OUT=${TMPDIR:-/tmp}/pthread_once_test
$CC -O2 -Wall -Wextra -pthread -I"$REPO/source" -o "$OUT" \
    "$REPO/extras/scripts/pthread_once_test.c"
"$OUT"
