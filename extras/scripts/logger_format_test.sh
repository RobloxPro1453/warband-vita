#!/bin/sh
# Host test of source/utils/logger.c: expanded log text is not re-formatted.
# Builds the real logger.c against small PSP stub headers. No game files/device needed.
# Usage: extras/scripts/logger_format_test.sh
set -eu
REPO=$(cd "$(dirname "$0")/../.." && pwd)
CC=${CC:-cc}
DIR=$(mktemp -d "${TMPDIR:-/tmp}/logger_format_test.XXXXXX")
mkdir -p "$DIR/psp2/kernel"
cat >"$DIR/psp2/kernel/clib.h" <<'EOF'
#ifndef TEST_CLIB_H
#define TEST_CLIB_H
#include <stdarg.h>
#include <stddef.h>
int sceClibSnprintf(char *buf, size_t n, const char *fmt, ...);
int sceClibVsnprintf(char *buf, size_t n, const char *fmt, va_list ap);
int sceClibPrintf(const char *fmt, ...);
#endif
EOF
cat >"$DIR/psp2/kernel/threadmgr.h" <<'EOF'
#ifndef TEST_THREADMGR_H
#define TEST_THREADMGR_H
typedef struct { int dummy; } SceKernelLwMutexWork;
int sceKernelCreateLwMutex(SceKernelLwMutexWork *w, const char *name, unsigned attr, int init, const void *opt);
int sceKernelLockLwMutex(SceKernelLwMutexWork *w, int count, unsigned *timeout);
int sceKernelUnlockLwMutex(SceKernelLwMutexWork *w, int count);
#endif
EOF
$CC -O2 -Wall -Wextra -I"$DIR" -I"$REPO/source" -o "$DIR/test" \
    "$REPO/extras/scripts/logger_format_test.c" "$REPO/source/utils/logger.c"
"$DIR/test"
