/* Host test: just enough of the Vita SDK on Linux (pthreads, POSIX I/O) to run lazymesh.c. */
#ifndef C48_VITA_STUB_H
#define C48_VITA_STUB_H
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <pthread.h>
#include <semaphore.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>

typedef int SceUID;
typedef unsigned int SceSize;
typedef int64_t SceOff;
typedef int64_t SceInt64;
typedef uint64_t SceUInt64;
typedef struct { pthread_mutex_t m; } SceKernelLwMutexWork;
typedef struct { int st_mode; } SceIoStat;
typedef int (*SceKernelThreadEntry)(SceSize args, void *argp);

#define SCE_O_RDONLY O_RDONLY
#define SCE_O_WRONLY O_WRONLY
#define SCE_O_RDWR O_RDWR
#define SCE_O_CREAT O_CREAT
#define SCE_O_TRUNC O_TRUNC
#define SCE_SEEK_END SEEK_END
#define SCE_KERNEL_MUTEX_ATTR_RECURSIVE 2

static inline int sceClibPrintf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vprintf(fmt, ap);
    va_end(ap);
    return n;
}
static inline int sceKernelCreateLwMutex(SceKernelLwMutexWork *w, const char *n, unsigned attr, int c, void *o) {
    (void)n; (void)c; (void)o; (void)attr;
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE); /* the port's non-recursive ones are never re-entered */
    pthread_mutex_init(&w->m, &a);
    return 0;
}
static inline int sceKernelLockLwMutex(SceKernelLwMutexWork *w, int n, void *t) { (void)n; (void)t; return pthread_mutex_lock(&w->m); }
static inline int sceKernelTryLockLwMutex(SceKernelLwMutexWork *w, int n) { (void)n; return pthread_mutex_trylock(&w->m) ? -1 : 0; }
static inline int sceKernelUnlockLwMutex(SceKernelLwMutexWork *w, int n) { (void)n; return pthread_mutex_unlock(&w->m); }
static inline uint32_t sceKernelGetProcessTimeLow(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000000ull + ts.tv_nsec / 1000);
}
static inline SceInt64 sceKernelGetProcessTimeWide(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (SceInt64)(ts.tv_sec * 1000000ll + ts.tv_nsec / 1000);
}
static inline SceInt64 sceKernelGetSystemTimeWide(void) { return sceKernelGetProcessTimeWide(); }
static inline int sceKernelDelayThread(unsigned us) { usleep(us); return 0; }
SceUID sceKernelGetThreadId(void);
SceUID sceKernelCreateThread(const char *name, SceKernelThreadEntry e, int prio, SceSize st, unsigned attr, int aff, void *opt);
int sceKernelStartThread(SceUID th, SceSize args, void *argp);
SceUID sceKernelCreateSema(const char *name, unsigned attr, int init, int max, void *opt);
int sceKernelWaitSema(SceUID s, int n, unsigned *timeout);
int sceKernelSignalSema(SceUID s, int n);
int sceKernelDeleteSema(SceUID s);
int sceKernelDeleteThread(SceUID th);
int sceKernelExitDeleteThread(int status);

/* I/O */
extern volatile uint32_t host_pread_calls;
static inline SceUID sceIoOpen(const char *p, int fl, int mode) { int fd = open(p, fl, mode); return fd < 0 ? -1 : fd; }
static inline int sceIoClose(SceUID fd) { return close(fd); }
static inline int sceIoPread(SceUID fd, void *b, SceSize n, SceOff off) {
    __sync_fetch_and_add(&host_pread_calls, 1);
    return (int)pread(fd, b, n, off);
}
static inline int sceIoPwrite(SceUID fd, const void *b, SceSize n, SceOff off) { return (int)pwrite(fd, b, n, off); }
static inline int sceIoWrite(SceUID fd, const void *b, SceSize n) { return (int)write(fd, b, n); }
static inline SceOff sceIoLseek(SceUID fd, SceOff off, int wh) { return lseek(fd, off, wh); }
static inline int sceIoRemove(const char *p) { return unlink(p); }
static inline int sceIoRename(const char *a, const char *b) { return rename(a, b); }
static inline int sceIoSyncByFd(SceUID fd, int f) { (void)f; return fsync(fd); }
static inline int sceIoGetstat(const char *p, SceIoStat *st) { struct stat s; (void)st; return stat(p, &s); }
static inline void kuKernelFlushCaches(void *p, size_t n) { (void)p; (void)n; }
#endif
