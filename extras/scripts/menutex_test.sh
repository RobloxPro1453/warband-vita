#!/bin/sh
# Host test of source/menutex_dxt.h + the low copy (dxtscale.c): menutex_test.sh [Textures dir] [vtex dir] [preview dir]
# Args or env: WARBAND_TEXTURES (main/Textures of your extracted main OBB), WARBAND_REF_DIR/vtex_out (game data, never in the repo).
set -e
d=$(dirname "$0")
out=${TMPDIR:-/tmp}/menutex_test.bin
gcc -O2 -g -Wall -Wextra -Wno-unused-function -I"$d/../../source" "$d/menutex_test.c" -lm -o "$out"
"$out" "${1:-${WARBAND_TEXTURES:?main/Textures folder}}" "${2:-${WARBAND_REF_DIR:?reference folder}/vtex_out}" $3
