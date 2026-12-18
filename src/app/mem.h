#pragma once

// Allocation helpers. Internal RAM is the scarce resource (CLAUDE.md); buffers that are never
// used by DMA or while the flash cache is off go to PSRAM when there is PSRAM.

#include <stddef.h>
#include <stdlib.h>

#include "esp_heap_caps.h"

#ifdef __cplusplus
extern "C" {
#endif

// PSRAM if available, else internal RAM. Free with free() (heap_caps memory is free()-able).
static inline void *mem_alloc_ext(size_t size) {
    void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p != NULL ? p : malloc(size);
}

static inline void *mem_calloc_ext(size_t n, size_t size) {
    void *p = heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p != NULL ? p : calloc(n, size);
}

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
#include <memory>
#include <new>
#include <utility>

// C++: an object in PSRAM (internal RAM if there is none), for objects of a few KB that live for one
// request (JSON snapshots, a charge request with its profile). Plain `new` would put anything below
// CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL (16 KB) into internal RAM. nullptr when out of memory.
struct ExtDeleter {
    template <typename T>
    void operator()(T *p) const {
        if (p != nullptr) {
            p->~T();
            free(p);
        }
    }
};
template <typename T>
using ext_ptr = std::unique_ptr<T, ExtDeleter>;
template <typename T, typename... Args>
ext_ptr<T> ext_new(Args &&...args) {
    void *mem = mem_alloc_ext(sizeof(T));
    if (mem == nullptr) {
        return ext_ptr<T>();
    }
    return ext_ptr<T>(new (mem) T(std::forward<Args>(args)...));
}
#endif
