#ifndef C48_SO_UTIL_H
#define C48_SO_UTIL_H
#include "../vita_stub.h"
typedef struct {
    uintptr_t text_base, text_size, patch_base, patch_head, patch_size;
} so_module;
static inline void hook_addr(uintptr_t a, uintptr_t b) { (void)a; (void)b; }
static inline uintptr_t so_symbol(so_module *m, const char *s) { (void)m; (void)s; return 0; }
#endif
