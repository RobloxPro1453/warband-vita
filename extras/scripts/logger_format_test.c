/*
 * Host test of source/utils/logger.c: expanded log text must be printed via "%s",
 * not passed back as a format string (a '%' in a filename or message must stay literal).
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>
#include "utils/logger.h"

static char captured[1024];
static int double_format;

int sceClibSnprintf(char *buf, size_t n, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(buf, n, fmt, ap);
    va_end(ap);
    return r;
}

int sceClibVsnprintf(char *buf, size_t n, const char *fmt, va_list ap) {
    return vsnprintf(buf, n, fmt, ap);
}

int sceClibPrintf(const char *fmt, ...) {
    if (strcmp(fmt, "%s") == 0) {
        va_list ap;
        va_start(ap, fmt);
        const char *s = va_arg(ap, const char *);
        va_end(ap);
        snprintf(captured, sizeof(captured), "%s", s ? s : "(null)");
    } else {
        /* The old logger passed the already-expanded text here as the format. */
        double_format = 1;
        snprintf(captured, sizeof(captured), "%s", fmt);
    }
    return 0;
}

int sceKernelCreateLwMutex(SceKernelLwMutexWork *w, const char *name, unsigned attr, int init, const void *opt) {
    (void)w; (void)name; (void)attr; (void)init; (void)opt;
    return 0;
}
int sceKernelLockLwMutex(SceKernelLwMutexWork *w, int count, unsigned *timeout) {
    (void)w; (void)count; (void)timeout;
    return 0;
}
int sceKernelUnlockLwMutex(SceKernelLwMutexWork *w, int count) {
    (void)w; (void)count;
    return 0;
}

int main(void) {
    _log_print(LT_WARN, "fopen(%s): %s", "file%n", "100%n");
    if (double_format) {
        printf("FAIL expanded log text is formatted a second time: %s", captured);
        return 1;
    }
    if (!strstr(captured, "fopen(file%n): 100%n")) {
        printf("FAIL log text lost literal percent sequence: %s", captured);
        return 1;
    }
    printf("PASS logger keeps literal percent sequences\n");
    return 0;
}
