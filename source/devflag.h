#ifndef WARBAND_DEVFLAG_H
#define WARBAND_DEVFLAG_H
/* devflag.h - development switch files read with a direct getstat (ux0:data/warband/<name>).
 * Development builds: one sceIoGetstat, exactly as before. Release (WARBAND_RELEASE):
 * every such switch reads as "no file" at compile time, no card access, and the file
 * name does not end up in the binary. port_flag() (bootcuts.c) does the same for the listed ones. */
#include <psp2/io/stat.h>

#ifdef WARBAND_RELEASE
#define dev_file(path) 0
#else
static inline int dev_file(const char *path) {
    SceIoStat st_;
    return sceIoGetstat(path, &st_) >= 0;
}
#endif

#endif
