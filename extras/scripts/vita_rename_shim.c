/* Host tests of the installer steps: the Vita's rename (newlib -> sceIoRename) does not replace an
 * existing name, Linux rename does. Linked with -Wl,--wrap=rename, the step code sees the Vita
 * behaviour, so its "rename failed: remove, rename again" paths run on the host too.
 * vita_rename_refused counts the refused renames (the test prints it). */
#include <errno.h>
#include <stdio.h>
#include <sys/stat.h>

int __real_rename(const char *from, const char *to);
unsigned vita_rename_refused;

int __wrap_rename(const char *from, const char *to) {
    struct stat st;
    if (!lstat(to, &st)) {
        __atomic_fetch_add(&vita_rename_refused, 1u, __ATOMIC_RELAXED);
        errno = EEXIST;
        return -1;
    }
    return __real_rename(from, to);
}
