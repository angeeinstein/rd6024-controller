// NVS and history writes of the charge session, in a worker task (charge_store.h).

#include "charge_store.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <new>

#include "auto_store.h"
#include "battery_lib.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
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
// One blob holds the engine's state and the firmware's meta together, with a CRC: NVS writes a
// blob as a whole (the old one stays valid until the new one is complete), so a reset or a failed
// write can never pair the state of one save with the meta (time, battery) of another.
constexpr const char *kKeySession = "session";

struct StoredBlob {
    static constexpr uint16_t kVersion = 1;
    uint16_t version = kVersion;
    uint16_t size = sizeof(StoredBlob);
    uint32_t crc = 0; // CRC-32 of state and meta, as stored
    rdc::SessionState state;
    ChargeMeta meta;
};
static_assert(std::is_trivially_copyable<StoredBlob>::value, "StoredBlob is stored as bytes");

uint32_t blob_crc(const StoredBlob &b) {
    uint32_t c = esp_rom_crc32_le(0, reinterpret_cast<const uint8_t *>(&b.state), sizeof(b.state));
    return esp_rom_crc32_le(c, reinterpret_cast<const uint8_t *>(&b.meta), sizeof(b.meta));
}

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
    StoredBlob blob;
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
        ok = store_set_blob(kNs, kKeySession, &r.blob, sizeof(r.blob)); // one write: all or nothing
        if (ok) {
            g_committed_seq.store(r.seq);
        }
    } else if (r.op == NvsOp::erase) {
        ok = store_erase(kNs, kKeySession);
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
            if (auto_store_run_pending()) { // the automation records (auto_store.h)
                did = true;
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

void charge_store_wake(void) {
    wake();
}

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
    size_t stored = 0;
    if (!store_blob_size(kNs, kKeySession, &stored)) {
        return StoredSession::none;
    }
    const char *problem = nullptr;
    StoredBlob *b = static_cast<StoredBlob *>(mem_calloc_ext(1, sizeof(StoredBlob)));
    if (b == nullptr) {
        problem = "The charge was not resumed: the controller had no memory to read it.";
    } else if (stored != sizeof(StoredBlob)) {
        problem = "The charge was not resumed: it was stored by another firmware version.";
    } else {
        size_t n = sizeof(StoredBlob);
        if (!store_get_blob(kNs, kKeySession, b, &n) || n != sizeof(StoredBlob)) {
            problem = "The charge was not resumed: it could not be read from the controller's memory.";
        } else if (b->version != StoredBlob::kVersion || b->size != sizeof(StoredBlob) ||
                   b->state.version != rdc::SessionState::kVersion || b->state.size != sizeof(rdc::SessionState) ||
                   b->meta.version != ChargeMeta::kVersion || b->meta.size != sizeof(ChargeMeta)) {
            problem = "The charge was not resumed: it was stored by another firmware version.";
        } else if (b->crc != blob_crc(*b)) {
            problem = "The charge was not resumed: its stored record is damaged.";
        } else {
            *state = b->state;
            *meta = b->meta;
        }
    }
    free(b);
    if (problem != nullptr) {
        ESP_LOGW(TAG, "a stored charge session cannot be resumed (%u B stored, %u B expected)",
                 static_cast<unsigned>(stored), static_cast<unsigned>(sizeof(StoredBlob)));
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
    StoredBlob &b = g_pending->blob;
    b = StoredBlob();
    b.state = state;
    b.meta = meta;
    b.meta.version = ChargeMeta::kVersion;
    b.meta.size = static_cast<uint16_t>(sizeof(ChargeMeta));
    b.crc = blob_crc(b);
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

bool charge_store_exists(void) {
    size_t n = 0;
    return store_blob_size(kNs, kKeySession, &n);
}

bool charge_store_committed(void) {
    return g_committed_seq.load() == g_save_seq.load();
}
