#!/bin/sh
# Host test of source/reimpl/pthr_sem_time.h (sem_timedwait deadline arithmetic).
# No game files or device needed. Usage: extras/scripts/pthr_sem_time_test.sh
set -eu
REPO=$(cd "$(dirname "$0")/../.." && pwd)
CC=${CC:-cc}
OUT=${TMPDIR:-/tmp}/pthr_sem_time_test
$CC -O2 -Wall -Wextra -I"$REPO/source" -o "$OUT" \
    "$REPO/extras/scripts/pthr_sem_time_test.c"
"$OUT"
