#ifndef WARBAND_H
#define WARBAND_H

#include <stdint.h>
#include <sys/types.h>
#include <so_util/so_util.h>

// Above the engine (0x98000000, ~40 MB). 0x90000000 is inside the newlib heap on hardware.
#define FMOD_LOAD_ADDRESS 0x9B000000
#define OBB_MAIN_DIR  DATA_PATH "main"
#define OBB_PATCH_DIR DATA_PATH "patch"

extern so_module fmod_mod;

void resolve_imports(so_module *mod);
int warband_load_fmod(void);

void *dlopen_warband(const char *filename, int flag);
void *dlsym_warband(void *handle, const char *symbol);
int dlclose_warband(void *handle);
uintptr_t __gnu_Unwind_Find_exidx(uintptr_t pc, int *pcount);

void *AStorageManager_new(void);
void AStorageManager_delete(void *mgr);
void AStorageManager_mountObb(void *mgr, const char *filename, const char *key, void (*cb)(const char *, const int32_t, void *), void *data);
void AStorageManager_unmountObb(void *mgr, const char *filename, const int force, void (*cb)(const char *, const int32_t, void *), void *data);
int AStorageManager_isObbMounted(void *mgr, const char *filename);
const char *AStorageManager_getMountedObbPath(void *mgr, const char *filename);

struct iovec;
ssize_t writev_warband(int fd, const struct iovec *iov, int iovcnt);
void *getpwuid_warband(int uid);
unsigned alarm_warband(unsigned s);
int nv_android_init_warband(void);
unsigned long inet_addr_warband(const char *cp);
int usleep_warband(unsigned int us); /* perfgame.c */

#endif
