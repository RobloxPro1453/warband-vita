#!/bin/sh
# Host test of install.ask parsing/path validation (source/install/askpath.h).
# No game files or device needed. Usage: extras/scripts/install_ask_path_test.sh
set -eu
REPO=$(cd "$(dirname "$0")/../.." && pwd)
CC=${CC:-cc}
OUT=${TMPDIR:-/tmp}/install_ask_path_test
$CC -O2 -Wall -Wextra -I"$REPO/source" -o "$OUT" \
    "$REPO/extras/scripts/install_ask_path_test.c"
"$OUT"
