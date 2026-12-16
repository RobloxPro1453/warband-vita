/*
 * Host test of source/reimpl/errno.c: __errno_soloader() must not return a pointer into
 * the shared translation table, because Android code writes through errno (e.g. errno = 0).
 */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>

#include "reimpl/errno.h"
#include "reimpl/bits/_errno_bionic.h"

void _log_print(int t, const char *fmt, ...) {
    (void)t; (void)fmt;
}

int main(void) {
    int fails = 0;

    errno = ENOENT;
    int *p = __errno_soloader();
    if (!p || *p != ENOENT_BIONIC) {
        printf("FAIL ENOENT translates to bionic ENOENT\n");
        fails++;
    } else {
        printf("PASS ENOENT translates to bionic ENOENT\n");
    }

    if (p)
        *p = 555; /* game writes through errno */
    errno = ENOENT;
    int *q = __errno_soloader();
    if (!q || *q != ENOENT_BIONIC) {
        printf("FAIL writing errno changed later ENOENT translation (got %d)\n", q ? *q : -1);
        fails++;
    } else {
        printf("PASS writing errno does not corrupt translation\n");
    }

    errno = 0;
    int *z = __errno_soloader();
    if (!z || *z != 0) {
        printf("FAIL zero host errno translates to 0\n");
        fails++;
    } else {
        printf("PASS zero host errno translates to 0\n");
    }
    return fails ? 1 : 0;
}
