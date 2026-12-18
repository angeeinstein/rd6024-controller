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
