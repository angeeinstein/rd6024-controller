#pragma once

// Health: reset reason, boot count, the last crash from the core dump partition, heap marks per
// boot stage and the task list (GET /api/health).

#include <stdbool.h>
#include <stdint.h>

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

// Call once right after nvs_flash_init(): counts the boot and reads the core dump summary.
void health_init(void);

// Records and prints a boot stage: time since boot and free internal/PSRAM heap.
void health_mark(const char *stage);

const char *health_reset_reason(void);
uint32_t health_boot_count(void);

// Adds reset_reason, boot_count, last_crash, heap, tasks, boot_stages_ms to obj.
void health_add_json(cJSON *obj);

// Adds {"internal_free", "internal_min", "internal_largest", "psram_free"} as obj[name].
void health_add_heap_json(cJSON *obj, const char *name);

#ifdef __cplusplus
}
#endif
