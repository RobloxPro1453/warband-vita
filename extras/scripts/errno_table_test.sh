#!/bin/sh
# Host test of source/reimpl/errno.c (translation table is read-only, errno() per caller).
# Builds the real errno.c with a small stub sys/errno.h for hosts whose libc lacks some
# POSIX error names. No game files or device needed.
# Usage: extras/scripts/errno_table_test.sh
set -eu
REPO=$(cd "$(dirname "$0")/../.." && pwd)
CC=${CC:-cc}
DIR=$(mktemp -d "${TMPDIR:-/tmp}/errno_table_test.XXXXXX")
mkdir -p "$DIR/sys"
cat >"$DIR/sys/errno.h" <<'EOF'
#include_next <errno.h>
#include <stddef.h>
#include <string.h>
#ifndef __STDC_LIB_EXT1__
static inline size_t strlcpy(char *dst, const char *src, size_t size) {
    size_t n = strlen(src);
    if (size) {
        size_t c = n < size - 1 ? n : size - 1;
        memcpy(dst, src, c);
        dst[c] = '\0';
    }
    return n;
}
#endif
#ifndef ENOTBLK
#define ENOTBLK 9901
#endif
#ifndef EREMOTE
#define EREMOTE 9902
#endif
#ifndef EMULTIHOP
#define EMULTIHOP 9903
#endif
#ifndef EPFNOSUPPORT
#define EPFNOSUPPORT 9904
#endif
#ifndef ESHUTDOWN
#define ESHUTDOWN 9905
#endif
#ifndef EHOSTDOWN
#define EHOSTDOWN 9906
#endif
#ifndef ESOCKTNOSUPPORT
#define ESOCKTNOSUPPORT 9907
#endif
#ifndef ETOOMANYREFS
#define ETOOMANYREFS 9908
#endif
#ifndef EUSERS
#define EUSERS 9909
#endif
#ifndef EDQUOT
#define EDQUOT 9910
#endif
#ifndef ESTALE
#define ESTALE 9911
#endif
EOF
$CC -O2 -Wall -Wextra -std=gnu11 -I"$DIR" -I"$REPO/source" -o "$DIR/test" \
    "$REPO/extras/scripts/errno_table_test.c" "$REPO/source/reimpl/errno.c"
"$DIR/test"
