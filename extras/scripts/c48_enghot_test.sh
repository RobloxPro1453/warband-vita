#!/bin/sh
# Host test of source/enghot.c (floorf for the engine, add_flora noise table).
# Builds into a new empty temporary folder (mktemp -d; nothing is deleted) and runs:
#   floorf: every 2^32 input, -O2 without sanitizers (~1 min);  flora: ASan + UBSan.
set -e
d=$(dirname "$0")
dir=$(mktemp -d "${TMPDIR:-/tmp}/c48_enghot_test.XXXXXX")
src="$d/c48_enghot_test.c $d/../../source/enghot.c"
gcc -O2 -Wall -Wextra -DENGHOT_HOST -I"$d" -I"$d/c48_host" $src -lm -lpthread -o "$dir/floorf.bin"
gcc -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=undefined -DENGHOT_HOST \
    -I"$d" -I"$d/c48_host" $src -lm -lpthread -o "$dir/flora.bin"
"$dir/floorf.bin" floorf
"$dir/flora.bin" flora
