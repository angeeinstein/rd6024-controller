#include "health.h"

#include <stdio.h>
#include <string.h>

#include "esp_core_dump.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mem.h"
#include "sdkconfig.h"
#include "store.h"

static const char *TAG = "health";

#define MAX_STAGES 16
#define MAX_TASKS 40

typedef struct {
    const char *name;
    uint32_t t_ms;
    uint32_t internal_free;
    uint32_t psram_free;
} stage_t;

static stage_t s_stages[MAX_STAGES];
static int s_stage_count = 0;
static uint32_t s_boot_count = 0;

static bool s_crash_valid = false;
static char s_crash_task[16];
static uint32_t s_crash_pc = 0;
static uint32_t s_crash_bt[16];
static uint32_t s_crash_depth = 0;

const char *health_reset_reason(void) {
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON: return "power_on";
        case ESP_RST_EXT: return "external";
        case ESP_RST_SW: return "software";
        case ESP_RST_PANIC: return "panic";
        case ESP_RST_INT_WDT: return "interrupt_watchdog";
        case ESP_RST_TASK_WDT: return "task_watchdog";
        case ESP_RST_WDT: return "watchdog";
        case ESP_RST_DEEPSLEEP: return "deep_sleep";
        case ESP_RST_BROWNOUT: return "brownout";
        case ESP_RST_SDIO: return "sdio";
        case ESP_RST_USB: return "usb";
        case ESP_RST_JTAG: return "jtag";
        default: return "unknown";
    }
}

static void read_coredump(void) {
#if CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH && CONFIG_ESP_COREDUMP_DATA_FORMAT_ELF
    if (esp_core_dump_image_check() != ESP_OK) {
        return; // no dump stored (or a damaged one)
    }
    esp_core_dump_summary_t *sum = mem_alloc_ext(sizeof(*sum));
    if (sum == NULL) {
        return;
    }
    if (esp_core_dump_get_summary(sum) == ESP_OK) {
        s_crash_valid = true;
        snprintf(s_crash_task, sizeof(s_crash_task), "%s", sum->exc_task);
        s_crash_pc = sum->exc_pc;
        s_crash_depth = sum->exc_bt_info.depth;
        if (s_crash_depth > 16) {
            s_crash_depth = 16;
        }
        memcpy(s_crash_bt, sum->exc_bt_info.bt, sizeof(uint32_t) * s_crash_depth);
        ESP_LOGW(TAG, "last crash: task %s, PC 0x%08lx", s_crash_task, (unsigned long)s_crash_pc);
    }
    free(sum);
#endif
}

void health_init(void) {
    s_boot_count = store_get_u32(STORE_NS_BOOT, "count", 0) + 1;
    store_set_u32(STORE_NS_BOOT, "count", s_boot_count);
    read_coredump();
    ESP_LOGI(TAG, "boot %lu, reset reason %s", (unsigned long)s_boot_count, health_reset_reason());
}

void health_mark(const char *stage) {
    uint32_t t = (uint32_t)(esp_timer_get_time() / 1000);
    uint32_t internal = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    uint32_t psram = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    if (s_stage_count < MAX_STAGES) {
        s_stages[s_stage_count++] = (stage_t){stage, t, internal, psram};
    }
    printf("boot: %-12s %6lu ms   internal free %7lu   psram free %8lu\n", stage, (unsigned long)t,
           (unsigned long)internal, (unsigned long)psram);
}

uint32_t health_boot_count(void) {
    return s_boot_count;
}

void health_add_heap_json(cJSON *obj, const char *name) {
    cJSON *h = cJSON_AddObjectToObject(obj, name);
    if (h == NULL) {
        return;
    }
    cJSON_AddNumberToObject(h, "internal_free",
                            (double)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    cJSON_AddNumberToObject(
        h, "internal_min", (double)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    cJSON_AddNumberToObject(
        h, "internal_largest",
        (double)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    cJSON_AddNumberToObject(h, "psram_free", (double)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

static const char *task_state(eTaskState s) {
    switch (s) {
        case eRunning: return "running";
        case eReady: return "ready";
        case eBlocked: return "blocked";
        case eSuspended: return "suspended";
        case eDeleted: return "deleted";
        default: return "unknown";
    }
}

static void add_tasks(cJSON *obj) {
    cJSON *arr = cJSON_AddArrayToObject(obj, "tasks");
    if (arr == NULL) {
        return;
    }
#if CONFIG_FREERTOS_USE_TRACE_FACILITY
    TaskStatus_t *tasks = mem_calloc_ext(MAX_TASKS, sizeof(TaskStatus_t));
    if (tasks == NULL) {
        return;
    }
    UBaseType_t n = uxTaskGetSystemState(tasks, MAX_TASKS, NULL);
    for (UBaseType_t i = 0; i < n; i++) {
        cJSON *t = cJSON_CreateObject();
        if (t == NULL) {
            break;
        }
        cJSON_AddStringToObject(t, "name", tasks[i].pcTaskName);
        cJSON_AddStringToObject(t, "state", task_state(tasks[i].eCurrentState));
        cJSON_AddNumberToObject(t, "priority", (double)tasks[i].uxCurrentPriority);
        // ESP-IDF stack sizes and high-water marks are in bytes.
        cJSON_AddNumberToObject(t, "stack_free_min", (double)tasks[i].usStackHighWaterMark);
#if CONFIG_FREERTOS_VTASKLIST_INCLUDE_COREID
        if (tasks[i].xCoreID == tskNO_AFFINITY) {
            cJSON_AddNullToObject(t, "core");
        } else {
            cJSON_AddNumberToObject(t, "core", (double)tasks[i].xCoreID);
        }
#endif
        cJSON_AddItemToArray(arr, t);
    }
    free(tasks);
#endif
}

void health_add_json(cJSON *obj) {
    cJSON_AddStringToObject(obj, "reset_reason", health_reset_reason());
    cJSON_AddNumberToObject(obj, "boot_count", (double)s_boot_count);
    if (s_crash_valid) {
        cJSON *c = cJSON_AddObjectToObject(obj, "last_crash");
        char hex[12];
        cJSON_AddStringToObject(c, "task", s_crash_task);
        snprintf(hex, sizeof(hex), "0x%08lx", (unsigned long)s_crash_pc);
        cJSON_AddStringToObject(c, "pc", hex);
        cJSON *bt = cJSON_AddArrayToObject(c, "backtrace");
        for (uint32_t i = 0; i < s_crash_depth; i++) {
            snprintf(hex, sizeof(hex), "0x%08lx", (unsigned long)s_crash_bt[i]);
            cJSON_AddItemToArray(bt, cJSON_CreateString(hex));
        }
    } else {
        cJSON_AddNullToObject(obj, "last_crash");
    }
    health_add_heap_json(obj, "heap");
    add_tasks(obj);
    cJSON *stages = cJSON_AddObjectToObject(obj, "boot_stages_ms");
    for (int i = 0; i < s_stage_count; i++) {
        cJSON_AddNumberToObject(stages, s_stages[i].name, (double)s_stages[i].t_ms);
    }
}
