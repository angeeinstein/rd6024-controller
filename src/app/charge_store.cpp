// NVS and history writes of the charge session, in a worker task (charge_store.h).

#include "charge_store.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <new>

#include "battery_lib.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mem.h"
#include "psu_service.h"
#include "store.h"

namespace {

const char *TAG = "chg_store";
constexpr const char *kNs = "charger";
constexpr const char *kKeyState = "state";
constexpr const char *kKeyMeta = "meta";

// Writes flash: the stack must be in internal RAM. Low priority: below the psu task (10), httpd
// (5) and the Wi-Fi tasks; a session save may wait a moment.
// 6 KB: cJSON and the stdio file calls of the history append; the high-water mark is logged once
// after the first job.
constexpr uint32_t kTaskStack = 6144;
constexpr UBaseType_t kTaskPriority = 2;
constexpr size_t kSessionQueue = 4;

enum class NvsOp : uint8_t { none, save, erase };

struct NvsRequest {
    NvsOp op = NvsOp::none;
    uint32_t seq = 0; // of a save
    rdc::SessionState state;
    ChargeMeta meta;
};

struct SessionJob {
    char battery_id[12];
    rdc::SessionSummary summary;
};

StaticSemaphore_t g_mtx_buf;
SemaphoreHandle_t g_mtx = nullptr;
NvsRequest *g_pending = nullptr; // the newest request (PSRAM), under g_mtx
NvsRequest *g_work = nullptr;    // the worker's copy (PSRAM)
QueueHandle_t g_sessions = nullptr;
TaskHandle_t g_task = nullptr;

void ensure_init() {
    if (g_mtx == nullptr) {
        g_mtx = xSemaphoreCreateMutexStatic(&g_mtx_buf);
    }
}

bool g_failure_reported = false; // worker only
std::atomic<uint32_t> g_save_seq{0};      // the newest save handed over
std::atomic<uint32_t> g_committed_seq{0}; // the newest save written to NVS
bool g_hwm_logged = false;

void run_nvs(const NvsRequest &r) {
    bool ok = true;
    if (r.op == NvsOp::save) {
        // State first, then meta: a reset between the two leaves a meta of the previous save,
        // whose saved_unix_ms is older; the resume then only errs towards "off for longer".
        ok = store_set_blob(kNs, kKeyState, &r.state, sizeof(r.state));
        ok = store_set_blob(kNs, kKeyMeta, &r.meta, sizeof(r.meta)) && ok;
        if (ok) {
            g_committed_seq.store(r.seq);
        }
    } else if (r.op == NvsOp::erase) {
        ok = store_erase(kNs, kKeyState);
        ok = store_erase(kNs, kKeyMeta) && ok;
    }
    if (!ok) {
        ESP_LOGW(TAG, "%s the session in NVS failed", r.op == NvsOp::save ? "saving" : "erasing");
        if (!g_failure_reported) {
            g_failure_reported = true; // once, until a write works again
            psu_service_event(PSU_EV_WARNING, "charge_warning",
                              r.op == NvsOp::save
                                  ? "The charge could not be saved in the controller's memory: it cannot resume after "
                                    "a reboot."
                                  : "A finished charge could not be removed from the controller's memory; after a "
                                    "reboot it is refused and the output is switched off.");
        }
    } else {
        g_failure_reported = false;
    }
}

void worker(void *arg) {
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        for (;;) {
            bool did = false;
            xSemaphoreTake(g_mtx, portMAX_DELAY);
            if (g_pending->op != NvsOp::none) {
                memcpy(static_cast<void *>(g_work), g_pending, sizeof(NvsRequest));
                g_pending->op = NvsOp::none;
                did = true;
            }
            xSemaphoreGive(g_mtx);
            if (did) {
                run_nvs(*g_work);
                if (!g_hwm_logged) {
                    g_hwm_logged = true;
                    ESP_LOGI(TAG, "stack high-water mark after the first save: %u bytes free of %u",
                             static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)),
                             static_cast<unsigned>(kTaskStack));
                }
            }
            SessionJob *job = nullptr;
            if (xQueueReceive(g_sessions, &job, 0) == pdTRUE && job != nullptr) {
                battery_lib_append_session(job->battery_id, job->summary);
                free(job);
                did = true;
            }
            if (!did) {
                break;
            }
        }
    }
}

void wake() {
    if (g_task != nullptr) {
        xTaskNotifyGive(g_task);
    }
}

} // namespace

bool charge_store_start(void) {
    ensure_init();
    if (g_pending == nullptr) {
        void *a = mem_calloc_ext(1, sizeof(NvsRequest));
        void *b = mem_calloc_ext(1, sizeof(NvsRequest));
        if (a == nullptr || b == nullptr) {
            free(a);
            free(b);
            ESP_LOGW(TAG, "no memory: charge sessions are not saved");
            return false;
        }
        g_pending = new (a) NvsRequest();
        g_work = new (b) NvsRequest();
    }
    g_sessions = xQueueCreate(kSessionQueue, sizeof(SessionJob *));
    if (g_sessions == nullptr ||
        xTaskCreate(worker, "chg_store", kTaskStack, nullptr, kTaskPriority, &g_task) != pdPASS) {
        ESP_LOGW(TAG, "worker could not start: charge sessions are not saved");
        g_task = nullptr;
        return false;
    }
    wake(); // anything requested before the start
    return true;
}

StoredSession charge_store_load(rdc::SessionState *state, ChargeMeta *meta, char *why, size_t why_len) {
    size_t a_size = 0, b_size = 0;
    const bool have_state = store_blob_size(kNs, kKeyState, &a_size);
    const bool have_meta = store_blob_size(kNs, kKeyMeta, &b_size);
    if (!have_state && !have_meta) {
        return StoredSession::none;
    }
    const char *problem = nullptr;
    if (!have_state || !have_meta) {
        problem = "The charge was not resumed: it was stored incompletely.";
    } else if (a_size != sizeof(*state) || b_size != sizeof(*meta)) {
        problem = "The charge was not resumed: it was stored by another firmware version.";
    } else {
        size_t a = sizeof(*state);
        size_t b = sizeof(*meta);
        if (!store_get_blob(kNs, kKeyState, state, &a) || !store_get_blob(kNs, kKeyMeta, meta, &b)) {
            problem = "The charge was not resumed: it could not be read from the controller's memory.";
        } else if (state->version != rdc::SessionState::kVersion || state->size != sizeof(*state) ||
                   meta->version != ChargeMeta::kVersion || meta->size != sizeof(*meta)) {
            problem = "The charge was not resumed: it was stored by another firmware version.";
        }
    }
    if (problem != nullptr) {
        ESP_LOGW(TAG, "a stored charge session cannot be resumed (state %u B, meta %u B)", static_cast<unsigned>(a_size),
                 static_cast<unsigned>(b_size));
        snprintf(why, why_len, "%s", problem);
        return StoredSession::invalid;
    }
    return StoredSession::valid;
}

void charge_store_save(const rdc::SessionState &state, const ChargeMeta &meta) {
    ensure_init();
    if (g_pending == nullptr) {
        return;
    }
    xSemaphoreTake(g_mtx, portMAX_DELAY);
    g_pending->op = NvsOp::save;
    g_pending->seq = g_save_seq.fetch_add(1) + 1;
    g_pending->state = state;
    g_pending->meta = meta;
    g_pending->meta.version = ChargeMeta::kVersion;
    g_pending->meta.size = static_cast<uint16_t>(sizeof(ChargeMeta));
    xSemaphoreGive(g_mtx);
    wake();
}

void charge_store_erase(void) {
    ensure_init();
    if (g_pending == nullptr) {
        return;
    }
    xSemaphoreTake(g_mtx, portMAX_DELAY);
    g_pending->op = NvsOp::erase;
    xSemaphoreGive(g_mtx);
    wake();
}

void charge_store_session(const char *battery_id, const rdc::SessionSummary &summary) {
    if (battery_id == nullptr || battery_id[0] == '\0' || g_sessions == nullptr) {
        return;
    }
    SessionJob *job = static_cast<SessionJob *>(mem_alloc_ext(sizeof(SessionJob)));
    if (job == nullptr) {
        ESP_LOGW(TAG, "no memory: the session of %s is not kept", battery_id);
        return;
    }
    new (job) SessionJob();
    snprintf(job->battery_id, sizeof(job->battery_id), "%s", battery_id);
    job->summary = summary;
    if (xQueueSend(g_sessions, &job, 0) != pdTRUE) {
        ESP_LOGW(TAG, "queue full: the session of %s is not kept", battery_id);
        free(job);
        return;
    }
    wake();
}

bool charge_store_committed(void) {
    return g_committed_seq.load() == g_save_seq.load();
}
