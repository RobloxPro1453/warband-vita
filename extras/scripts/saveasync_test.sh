#!/bin/sh
# Host test of source/saveasync.c (background save core): saveasync_test.sh [work dir]
# Work dir default: ${TMPDIR:-/tmp}/saveasync_test (files of ~4 MB are written there).
set -e
d=$(dirname "$0")
out=${TMPDIR:-/tmp}/saveasync_test.bin
gcc -O2 -g -Wall -Wextra -DSA_HOST -I"$d/../../source" "$d/saveasync_test.c" "$d/../../source/saveasync.c" -o "$out"
"$out" "${1:-${TMPDIR:-/tmp}/saveasync_test}"
