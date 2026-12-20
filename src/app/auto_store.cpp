// NVS records of the automation engines (auto_store.h), written by the store worker.

#include "auto_store.h"

#include <atomic>
#include <cstring>

#include "charge_store.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "psu_service.h"
#include "store.h"

namespace {

const char *TAG = "auto_store";
constexpr const char *kNs = "auto";
constexpr const char *kKeyRun = "run";
constexpr const char *kKeyAutoOff = "auto_off";

template <typename T>
struct Blob {
    static constexpr uint16_t kVersion = 1;
    uint16_t version = kVersion;
    uint16_t size = sizeof(Blob);
    uint32_t crc = 0; // CRC-32 of `data` as stored
    T data;
};
using RunBlob = Blob<rdc::AutoMarker>;
using AutoOffBlob = Blob<rdc::AutoOffSaved>;
static_assert(std::is_trivially_copyable<RunBlob>::value, "stored as bytes");
static_assert(std::is_trivially_copyable<AutoOffBlob>::value, "stored as bytes");

template <typename T>
uint32_t crc_of(const Blob<T> &b) {
    return esp_rom_crc32_le(0, reinterpret_cast<const uint8_t *>(&b.data), sizeof(b.data));
}

enum class Op : uint8_t { none, save, erase };

template <typename T>
struct Slot {
    Op op = Op::none;
    uint32_t seq = 0;
    Blob<T> blob;
};

StaticSemaphore_t g_mtx_buf;
SemaphoreHandle_t g_mtx = nullptr;
portMUX_TYPE g_init_mux = portMUX_INITIALIZER_UNLOCKED;
// Small (about 100 bytes each): static, internal RAM.
Slot<rdc::AutoMarker> g_run;
Slot<rdc::AutoOffSaved> g_auto_off;
std::atomic<uint32_t> g_run_seq{0};
std::atomic<uint32_t> g_run_committed{0};
// The auto-off record: every save and erase has a number; the worker says which one was written
// last and which one failed, so the caller marks the watcher saved only once NVS has it.
std::atomic<uint32_t> g_ao_seq{0};
std::atomic<uint32_t> g_ao_done{0};
std::atomic<uint32_t> g_ao_failed{0};
// One per key, worker only: a failure is reported once, until a write of that key works again.
bool g_run_failure_reported = false;
bool g_ao_failure_reported = false;

SemaphoreHandle_t mtx() {
    if (g_mtx == nullptr) {
        taskENTER_CRITICAL(&g_init_mux);
        if (g_mtx == nullptr) {
            g_mtx = xSemaphoreCreateMutexStatic(&g_mtx_buf);
        }
        taskEXIT_CRITICAL(&g_init_mux);
    }
    return g_mtx;
}

template <typename T>
StoredRecord load(const char *key, T *out) {
    size_t stored = 0;
    if (!store_blob_size(kNs, key, &stored)) {
        return StoredRecord::none;
    }
    Blob<T> b;
    size_t n = sizeof(b);
    if (stored != sizeof(b) || !store_get_blob(kNs, key, &b, &n) || n != sizeof(b) ||
        b.version != Blob<T>::kVersion || b.size != sizeof(b) || b.crc != crc_of(b)) {
        ESP_LOGW(TAG, "%s: stored record not usable (%u B stored, %u B expected)", key, static_cast<unsigned>(stored),
                 static_cast<unsigned>(sizeof(b)));
        return StoredRecord::invalid;
    }
    *out = b.data;
    return StoredRecord::valid;
}

template <typename T>
bool run_slot(Slot<T> &slot, const char *key, bool is_run) {
    Slot<T> work;
    xSemaphoreTake(mtx(), portMAX_DELAY);
    if (slot.op == Op::none) {
        xSemaphoreGive(mtx());
        return false;
    }
    work = slot;
    slot.op = Op::none;
    xSemaphoreGive(mtx());
    bool ok;
    if (work.op == Op::save) {
        ok = store_set_blob(kNs, key, &work.blob, sizeof(work.blob));
        if (ok && is_run) {
            g_run_committed.store(work.seq);
        }
    } else {
        ok = store_erase(kNs, key);
    }
    if (!is_run) {
        (ok ? g_ao_done : g_ao_failed).store(work.seq);
    }
    bool &reported = is_run ? g_run_failure_reported : g_ao_failure_reported;
    if (!ok) {
        ESP_LOGW(TAG, "%s %s in NVS failed", work.op == Op::save ? "saving" : "erasing", key);
        if (!reported) {
            reported = true; // once, until a write of this key works again
            psu_service_event(PSU_EV_WARNING, is_run ? "program_warning" : "autooff_warning",
                              is_run ? "The controller could not store that a run owns the output: after a reboot it "
                                       "might not know to switch the output off."
                                     : "The controller could not store the auto-off: after a reboot it may not be "
                                       "armed again.");
        }
    } else {
        reported = false;
    }
    return true;
}

} // namespace

StoredRecord auto_store_load_marker(rdc::AutoMarker *out) {
    return load(kKeyRun, out);
}

StoredRecord auto_store_load_auto_off(rdc::AutoOffSaved *out) {
    return load(kKeyAutoOff, out);
}

void auto_store_save_marker(const rdc::AutoMarker &m) {
    xSemaphoreTake(mtx(), portMAX_DELAY);
    g_run.op = Op::save;
    g_run.seq = g_run_seq.fetch_add(1) + 1;
    g_run.blob = RunBlob();
    g_run.blob.data = m;
    g_run.blob.crc = crc_of(g_run.blob);
    xSemaphoreGive(mtx());
    charge_store_wake();
}

bool auto_store_marker_committed(void) {
    return g_run_committed.load() == g_run_seq.load();
}

void auto_store_erase_marker(void) {
    xSemaphoreTake(mtx(), portMAX_DELAY);
    g_run.op = Op::erase;
    xSemaphoreGive(mtx());
    charge_store_wake();
}

uint32_t auto_store_save_auto_off(const rdc::AutoOffSaved &s) {
    xSemaphoreTake(mtx(), portMAX_DELAY);
    const uint32_t seq = g_ao_seq.fetch_add(1) + 1;
    g_auto_off.op = Op::save;
    g_auto_off.seq = seq;
    g_auto_off.blob = AutoOffBlob();
    g_auto_off.blob.data = s;
    g_auto_off.blob.crc = crc_of(g_auto_off.blob);
    xSemaphoreGive(mtx());
    charge_store_wake();
    return seq;
}

uint32_t auto_store_erase_auto_off(void) {
    xSemaphoreTake(mtx(), portMAX_DELAY);
    const uint32_t seq = g_ao_seq.fetch_add(1) + 1;
    g_auto_off.op = Op::erase;
    g_auto_off.seq = seq;
    xSemaphoreGive(mtx());
    charge_store_wake();
    return seq;
}

AutoStoreResult auto_store_auto_off_result(uint32_t seq) {
    if (g_ao_failed.load() == seq) {
        return AutoStoreResult::failed;
    }
    // A newer request written means this one was written or replaced by it (the caller has one at
    // a time in flight, so "replaced" does not happen).
    return g_ao_done.load() >= seq ? AutoStoreResult::done : AutoStoreResult::pending;
}

bool auto_store_run_pending(void) {
    bool did = run_slot(g_run, kKeyRun, true);
    did = run_slot(g_auto_off, kKeyAutoOff, false) || did;
    return did;
}
