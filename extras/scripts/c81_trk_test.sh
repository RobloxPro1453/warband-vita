#!/bin/sh
# trkfast host test: source/trkcore.h against the literal two-pass engine transcription.
# Usage: extras/scripts/c81_trk_test.sh [rounds]
set -e
d=$(dirname "$0")
out=${TMPDIR:-/tmp}/c81_trk_test
gcc -O2 -fno-fast-math -ffp-contract=off -fno-tree-vectorize -Wall -Wextra -o "$out" "$d/c81_trk_test.c" -lm
"$out" "${1:-20000}"
