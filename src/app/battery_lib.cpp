// The battery library on /data (battery_lib.h).

#include "battery_lib.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <new>
#include <sys/stat.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "fs.h"
#include "mem.h"
#include "psu_charge.h"
#include "psu_service.h"
#include "timeutil.h"

namespace {

const char *TAG = "batteries";
constexpr const char *kLibPath = FS_BASE "/batteries.json";
constexpr const char *kLibBadBase = FS_BASE "/batteries.bad";
constexpr const char *kSessionDir = FS_BASE "/sessions";
constexpr size_t kLibMaxBytes = 64 * 1024;
constexpr size_t kSessionsMaxBytes = 64 * 1024;
constexpr int kFormat = 1;

struct Library {
    BatteryRecord items[kMaxBatteries];
    size_t count = 0;
    uint32_t next_id = 1;
};

StaticSemaphore_t g_mtx_buf;
SemaphoreHandle_t g_mtx = nullptr;
Library *g_lib = nullptr; // PSRAM
bool g_ready = false;
const char *g_unavailable = nullptr; // the 503 sentence while not ready

class LibLock {
 public:
    LibLock() { xSemaphoreTake(g_mtx, portMAX_DELAY); }
    ~LibLock() { xSemaphoreGive(g_mtx); }
    LibLock(const LibLock &) = delete;
    LibLock &operator=(const LibLock &) = delete;
};

double round_to(double v, int decimals) {
    double m = 1.0;
    for (int k = 0; k < decimals; k++) {
        m *= 10.0;
    }
    return std::round(v * m) / m;
}

void add_num(cJSON *o, const char *key, std::optional<float> v, int decimals) {
    if (v && std::isfinite(*v)) {
        cJSON_AddNumberToObject(o, key, round_to(*v, decimals));
    } else {
        cJSON_AddNullToObject(o, key);
    }
}

// 6 significant digits: small values (0.001 Ah) are kept exactly, never rounded to 0.
void add_sig(cJSON *o, const char *key, std::optional<float> v) {
    if (v && std::isfinite(*v)) {
        char b[32];
        snprintf(b, sizeof(b), "%.6g", static_cast<double>(*v));
        cJSON_AddNumberToObject(o, key, strtod(b, nullptr));
    } else {
        cJSON_AddNullToObject(o, key);
    }
}

void add_utc(cJSON *o, const char *key, int64_t unix_ms) {
    char iso[32];
    if (unix_ms > 0 && time_format_iso(unix_ms, iso, sizeof(iso))) {
        cJSON_AddStringToObject(o, key, iso);
    } else {
        cJSON_AddNullToObject(o, key);
    }
}

bool has_control(const char *s, bool allow_newline) {
    for (; *s != '\0'; s++) {
        const unsigned char c = static_cast<unsigned char>(*s);
        if (c < 0x20 && !(allow_newline && (c == '\n' || c == '\r' || c == '\t'))) {
            return true;
        }
    }
    return false;
}

void session_path(const char *id, char *out, size_t len) {
    snprintf(out, len, "%s/%s.json", kSessionDir, id);
}

BatteryRecord *find_locked(const char *id) {
    if (g_lib == nullptr || id == nullptr) {
        return nullptr;
    }
    for (size_t k = 0; k < g_lib->count; k++) {
        if (strcmp(g_lib->items[k].id, id) == 0) {
            return &g_lib->items[k];
        }
    }
    return nullptr;
}

// Writes the whole library. Caller holds the lock.
bool save_locked() {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "format", kFormat);
    cJSON_AddNumberToObject(o, "next_id", g_lib->next_id);
    cJSON *arr = cJSON_AddArrayToObject(o, "batteries");
    for (size_t k = 0; k < g_lib->count; k++) {
        cJSON_AddItemToArray(arr, battery_json(g_lib->items[k]));
    }
    char *text = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (text == nullptr) {
        return false;
    }
    const bool ok = fs_write_atomic(kLibPath, text, strlen(text));
    cJSON_free(text);
    return ok;
}

bool unavailable(char *err, size_t err_len) {
    if (g_ready) {
        return false;
    }
    snprintf(err, err_len, "%s", battery_lib_unavailable_text());
    return true;
}

// A free name for a damaged library file: batteries.bad.json, then batteries.bad2.json, ...
void bad_path(char *out, size_t len) {
    snprintf(out, len, "%s.json", kLibBadBase);
    for (int n = 2; n < 100 && fs_exists(out); n++) {
        snprintf(out, len, "%s%d.json", kLibBadBase, n);
    }
}

// The highest n of /data/sessions/b<n>.json: a history left behind still holds its id.
uint32_t highest_session_id() {
    uint32_t best = 0;
    DIR *d = opendir(kSessionDir);
    if (d == nullptr) {
        return 0;
    }
    while (const struct dirent *e = readdir(d)) {
        char *end = nullptr;
        if (e->d_name[0] != 'b') {
            continue;
        }
        const unsigned long n = strtoul(e->d_name + 1, &end, 10);
        if (end != e->d_name + 1 && strcmp(end, ".json") == 0 && n > best && n < 1000000000UL) {
            best = static_cast<uint32_t>(n);
        }
    }
    closedir(d);
    return best;
}

// Reads a record from its stored JSON (the same <battery> shape, with "id" and "created_utc").
bool record_from_json(const cJSON *o, BatteryRecord *rec) {
    char err[160];
    if (!battery_validate(o, false, rec, err, sizeof(err), true)) {
        ESP_LOGW(TAG, "a stored battery is not valid (%s): skipped", err);
        return false;
    }
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(o, "id");
    if (!cJSON_IsString(id) || id->valuestring[0] != 'b' || strlen(id->valuestring) >= sizeof(rec->id)) {
        return false;
    }
    snprintf(rec->id, sizeof(rec->id), "%s", id->valuestring);
    const cJSON *created = cJSON_GetObjectItemCaseSensitive(o, "created_utc");
    if (cJSON_IsString(created)) {
        rec->created_unix_ms = rdc::parse_utc_iso8601(created->valuestring).value_or(0);
    }
    return true;
}

} // namespace

rdc::Battery BatteryRecord::to_battery() const {
    rdc::Battery b;
    rdc::copy_text(b.name, sizeof(b.name), name);
    rdc::copy_text(b.profile_id, sizeof(b.profile_id), profile_id);
    b.cells = cells;
    b.capacity_ah = capacity_ah;
    b.max_charge_a = max_charge_a;
    b.has_bms = has_bms;
    b.temp_probe = temp_probe;
    return b;
}

bool battery_lib_start(void) {
    if (g_mtx == nullptr) {
        g_mtx = xSemaphoreCreateMutexStatic(&g_mtx_buf);
    }
    void *mem = mem_calloc_ext(1, sizeof(Library));
    if (mem == nullptr) {
        ESP_LOGW(TAG, "no memory for the library");
        return false;
    }
    g_lib = new (mem) Library();
    if (!fs_ready()) {
        ESP_LOGW(TAG, "/data is not mounted: the battery library is not available");
        g_unavailable = fs_unavailable_text();
        return false;
    }
    mkdir(kSessionDir, 0775); // exists already after the first boot
    size_t len = 0;
    fs_read_t res;
    char *text = fs_read_all(kLibPath, kLibMaxBytes, &len, &res);
    if (res == FS_READ_ERROR) {
        // Not "empty": starting empty would overwrite the batteries on the first change.
        ESP_LOGW(TAG, "%s could not be read: the library is not available", kLibPath);
        g_unavailable = "The battery library could not be read from the controller's flash, so it is not available. "
                        "Charging still works.";
        return false;
    }
    if (text != nullptr) {
        cJSON *o = cJSON_Parse(text);
        free(text);
        const cJSON *arr = cJSON_GetObjectItemCaseSensitive(o, "batteries");
        const cJSON *next = cJSON_GetObjectItemCaseSensitive(o, "next_id");
        const cJSON *format = cJSON_GetObjectItemCaseSensitive(o, "format");
        if (cJSON_IsObject(o) && cJSON_IsNumber(format) && format->valuedouble > kFormat) {
            // Written by a newer firmware: never rewritten in an older format.
            const int stored_format = format->valueint; // before the delete frees it
            cJSON_Delete(o);
            ESP_LOGW(TAG, "%s has format %d, newer than %d: not used", kLibPath, stored_format, kFormat);
            g_unavailable = "The battery library was written by a newer firmware. Update the firmware to use it; this "
                            "one leaves it unchanged. Charging still works.";
            return false;
        }
        if (!cJSON_IsObject(o) || !cJSON_IsArray(arr)) {
            // Keep the damaged file for a person to look at; start empty rather than refusing.
            char bad[64];
            bad_path(bad, sizeof(bad));
            ESP_LOGW(TAG, "%s is damaged: kept as %s, starting with an empty library", kLibPath, bad);
            rename(kLibPath, bad);
            char msg[160];
            snprintf(msg, sizeof(msg), "The battery library file was damaged. It was kept as %s and the library "
                                       "starts empty.", bad + strlen(FS_BASE) + 1);
            psu_service_event(PSU_EV_WARNING, "batteries_damaged", msg);
        } else {
            const cJSON *item;
            cJSON_ArrayForEach(item, arr) {
                if (g_lib->count >= kMaxBatteries) {
                    break;
                }
                BatteryRecord rec;
                if (record_from_json(item, &rec)) {
                    g_lib->items[g_lib->count++] = rec;
                }
            }
            if (cJSON_IsNumber(next) && next->valuedouble >= 1 && next->valuedouble < 1e9) {
                g_lib->next_id = static_cast<uint32_t>(next->valuedouble);
            }
        }
        cJSON_Delete(o);
    }
    // Never reuse an id, even if next_id was lost: not one of a battery, nor of a history left on
    // the flash.
    for (size_t k = 0; k < g_lib->count; k++) {
        const uint32_t n = static_cast<uint32_t>(strtoul(g_lib->items[k].id + 1, nullptr, 10));
        if (n >= g_lib->next_id) {
            g_lib->next_id = n + 1;
        }
    }
    const uint32_t hs = highest_session_id();
    if (hs >= g_lib->next_id) {
        g_lib->next_id = hs + 1;
    }
    g_ready = true;
    ESP_LOGI(TAG, "%u batteries, next id b%lu", static_cast<unsigned>(g_lib->count),
             static_cast<unsigned long>(g_lib->next_id));
    return true;
}

bool battery_lib_ready(void) {
    return g_ready;
}

const char *battery_lib_unavailable_text(void) {
    return g_unavailable != nullptr ? g_unavailable : fs_unavailable_text();
}

bool battery_validate(const cJSON *body, bool partial, BatteryRecord *rec, char *err, size_t err_len,
                      bool lenient_profile) {
    if (!cJSON_IsObject(body)) {
        snprintf(err, err_len, "The battery must be sent as a JSON object.");
        return false;
    }
    BatteryRecord r = *rec;
    const cJSON *v;

    v = cJSON_GetObjectItemCaseSensitive(body, "name");
    if (v != nullptr) {
        const size_t n = cJSON_IsString(v) ? strlen(v->valuestring) : 0;
        if (!cJSON_IsString(v) || n < 1 || n >= sizeof(r.name) || has_control(v->valuestring, false)) {
            snprintf(err, err_len, "The name must be 1 to 31 bytes of text (31 plain letters; letters with accents "
                                   "and other scripts take more than one byte).");
            return false;
        }
        snprintf(r.name, sizeof(r.name), "%s", v->valuestring);
    } else if (!partial) {
        snprintf(err, err_len, "The battery needs a name.");
        return false;
    }

    v = cJSON_GetObjectItemCaseSensitive(body, "profile_id");
    if (v != nullptr) {
        rdc::Profile p;
        const bool text = cJSON_IsString(v) && v->valuestring[0] != '\0' && strlen(v->valuestring) < sizeof(r.profile_id);
        const bool built_in = text && rdc::find_builtin_profile(v->valuestring, p);
        if (!built_in && !(lenient_profile && text)) {
            snprintf(err, err_len, "The charge profile must be one of the built-in profiles.");
            return false;
        }
        snprintf(r.profile_id, sizeof(r.profile_id), "%s", v->valuestring);
        r.profile_missing = !built_in;
    } else if (!partial) {
        snprintf(err, err_len, "The battery needs a charge profile.");
        return false;
    }

    v = cJSON_GetObjectItemCaseSensitive(body, "cells");
    if (v != nullptr) {
        if (!cJSON_IsNumber(v) || v->valuedouble != std::floor(v->valuedouble) || v->valuedouble < 1 ||
            v->valuedouble > 64) {
            snprintf(err, err_len, "The number of cells in series must be a whole number from 1 to 64.");
            return false;
        }
        r.cells = static_cast<uint16_t>(v->valuedouble);
    } else if (!partial) {
        snprintf(err, err_len, "The battery needs its number of cells in series.");
        return false;
    }

    v = cJSON_GetObjectItemCaseSensitive(body, "capacity_ah");
    if (v != nullptr) {
        if (!cJSON_IsNumber(v) || !(v->valuedouble >= 0.001) || v->valuedouble > 10000) {
            snprintf(err, err_len, "The capacity must be from 0.001 to 10000 Ah.");
            return false;
        }
        r.capacity_ah = static_cast<float>(v->valuedouble);
    } else if (!partial) {
        snprintf(err, err_len, "The battery needs its capacity in Ah.");
        return false;
    }

    v = cJSON_GetObjectItemCaseSensitive(body, "max_charge_a");
    if (v != nullptr) {
        if (cJSON_IsNull(v)) {
            r.max_charge_a.reset();
        } else if (!cJSON_IsNumber(v) || !(v->valuedouble >= 0.001) || v->valuedouble > 1000) {
            snprintf(err, err_len, "The battery's highest charge current must be empty (the profile decides) or from "
                                   "0.001 to 1000 A.");
            return false;
        } else {
            r.max_charge_a = static_cast<float>(v->valuedouble);
        }
    }

    v = cJSON_GetObjectItemCaseSensitive(body, "has_bms");
    if (v != nullptr) {
        if (!cJSON_IsBool(v)) {
            snprintf(err, err_len, "Whether the battery has a BMS must be yes or no (true or false).");
            return false;
        }
        r.has_bms = cJSON_IsTrue(v) != 0;
    }
    v = cJSON_GetObjectItemCaseSensitive(body, "temp_probe");
    if (v != nullptr) {
        if (!cJSON_IsBool(v)) {
            snprintf(err, err_len, "Whether the temperature probe is on the battery must be yes or no (true or false).");
            return false;
        }
        r.temp_probe = cJSON_IsTrue(v) != 0;
    }

    v = cJSON_GetObjectItemCaseSensitive(body, "notes");
    if (v != nullptr) {
        if (cJSON_IsNull(v)) {
            r.notes[0] = '\0';
        } else if (!cJSON_IsString(v) || strlen(v->valuestring) >= sizeof(r.notes) || has_control(v->valuestring, true)) {
            snprintf(err, err_len, "The notes must be text of at most 200 bytes (letters with accents and other "
                                   "scripts take more than one byte).");
            return false;
        } else {
            snprintf(r.notes, sizeof(r.notes), "%s", v->valuestring);
        }
    }
    *rec = r;
    return true;
}

cJSON *battery_json(const BatteryRecord &b) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "id", b.id);
    cJSON_AddStringToObject(o, "name", b.name);
    cJSON_AddStringToObject(o, "profile_id", b.profile_id);
    cJSON_AddNumberToObject(o, "cells", b.cells);
    add_sig(o, "capacity_ah", b.capacity_ah);
    add_sig(o, "max_charge_a", b.max_charge_a);
    cJSON_AddBoolToObject(o, "has_bms", b.has_bms);
    cJSON_AddBoolToObject(o, "temp_probe", b.temp_probe);
    cJSON_AddStringToObject(o, "notes", b.notes);
    add_utc(o, "created_utc", b.created_unix_ms);
    return o;
}

cJSON *session_summary_json(const rdc::SessionSummary &s) {
    cJSON *o = cJSON_CreateObject();
    add_utc(o, "started_utc", s.started_unix_ms);
    add_utc(o, "ended_utc", s.ended_unix_ms);
    cJSON_AddNumberToObject(o, "duration_ms", static_cast<double>(s.duration_ms));
    cJSON_AddStringToObject(o, "profile_id", s.profile_id);
    cJSON_AddStringToObject(o, "outcome", s.outcome == rdc::ChargeOutcome::done ? "done" : "aborted");
    if (s.done != rdc::DoneReason::none) {
        cJSON_AddStringToObject(o, "done_reason", rdc::done_reason_name(s.done));
    } else {
        cJSON_AddNullToObject(o, "done_reason");
    }
    if (s.abort != rdc::AbortReason::none) {
        cJSON_AddStringToObject(o, "abort_reason", rdc::abort_reason_name(s.abort));
    } else {
        cJSON_AddNullToObject(o, "abort_reason");
    }
    cJSON_AddStringToObject(o, "text", s.text);
    add_num(o, "ah", s.ah, 3);
    add_num(o, "wh", s.wh, 2);
    add_num(o, "v_start", s.v_start, 3);
    add_num(o, "v_end", s.v_end, 3);
    add_num(o, "soc_start", s.soc_start, 3);
    add_num(o, "ir_ohm", s.ir_ohm, 4);
    add_num(o, "ir_unc_ohm", s.ir_unc_ohm, 4);
    add_num(o, "i_charge", s.i_charge > 0 ? std::optional<float>(s.i_charge) : std::nullopt, 3);
    add_num(o, "v_final", s.v_final > 0 ? std::optional<float>(s.v_final) : std::nullopt, 3);
    add_num(o, "temp_max", s.temp_max, 1);
    return o;
}

int battery_lib_list(cJSON **out, char *err, size_t err_len) {
    if (unavailable(err, err_len)) {
        return 503;
    }
    LibLock lock;
    cJSON *o = cJSON_CreateObject();
    cJSON *arr = cJSON_AddArrayToObject(o, "batteries");
    for (size_t k = 0; k < g_lib->count; k++) {
        cJSON_AddItemToArray(arr, battery_json(g_lib->items[k]));
    }
    *out = o;
    return 200;
}

int battery_lib_create(const cJSON *body, cJSON **out, char *err, size_t err_len) {
    if (unavailable(err, err_len)) {
        return 503;
    }
    BatteryRecord rec;
    if (!battery_validate(body, false, &rec, err, err_len)) {
        return 422;
    }
    LibLock lock;
    if (g_lib->count >= kMaxBatteries) {
        snprintf(err, err_len, "The library is full (%u batteries). Delete one first.",
                 static_cast<unsigned>(kMaxBatteries));
        return 409;
    }
    snprintf(rec.id, sizeof(rec.id), "b%lu", static_cast<unsigned long>(g_lib->next_id));
    rec.created_unix_ms = time_unix_ms();
    g_lib->items[g_lib->count++] = rec;
    g_lib->next_id++;
    if (!save_locked()) {
        g_lib->count--;
        g_lib->next_id--;
        snprintf(err, err_len, "The battery could not be saved to the controller's flash.");
        return 500;
    }
    // A history left over under this id (cannot happen while ids are never reused) is not taken over.
    char path[64];
    session_path(rec.id, path, sizeof(path));
    fs_remove(path);
    *out = cJSON_CreateObject();
    cJSON_AddItemToObject(*out, "battery", battery_json(rec));
    return 200;
}

int battery_lib_update(const char *id, const cJSON *body, cJSON **out, char *err, size_t err_len) {
    if (unavailable(err, err_len)) {
        return 503;
    }
    LibLock lock;
    BatteryRecord *b = find_locked(id);
    if (b == nullptr) {
        snprintf(err, err_len, "There is no battery with this id in the library.");
        return 404;
    }
    if (psu_charge_battery_busy(id)) {
        snprintf(err, err_len, "This battery is charging. Stop the charge before changing it.");
        return 409;
    }
    BatteryRecord rec = *b;
    if (!battery_validate(body, true, &rec, err, err_len)) {
        return 422;
    }
    const BatteryRecord old = *b;
    *b = rec;
    if (!save_locked()) {
        *b = old;
        snprintf(err, err_len, "The battery could not be saved to the controller's flash.");
        return 500;
    }
    *out = cJSON_CreateObject();
    cJSON_AddItemToObject(*out, "battery", battery_json(rec));
    return 200;
}

int battery_lib_delete(const char *id, char *err, size_t err_len) {
    if (unavailable(err, err_len)) {
        return 503;
    }
    LibLock lock;
    BatteryRecord *b = find_locked(id);
    if (b == nullptr) {
        snprintf(err, err_len, "There is no battery with this id in the library.");
        return 404;
    }
    if (psu_charge_battery_busy(id)) {
        snprintf(err, err_len, "This battery is charging. Stop the charge before deleting it.");
        return 409;
    }
    const size_t k = static_cast<size_t>(b - g_lib->items);
    const BatteryRecord removed = *b;
    for (size_t j = k + 1; j < g_lib->count; j++) {
        g_lib->items[j - 1] = g_lib->items[j];
    }
    g_lib->count--;
    if (!save_locked()) {
        for (size_t j = g_lib->count; j > k; j--) {
            g_lib->items[j] = g_lib->items[j - 1];
        }
        g_lib->items[k] = removed;
        g_lib->count++;
        snprintf(err, err_len, "The library could not be saved to the controller's flash.");
        return 500;
    }
    char path[64];
    session_path(removed.id, path, sizeof(path));
    fs_remove(path);
    return 200;
}

int battery_lib_sessions(const char *id, cJSON **out, char *err, size_t err_len) {
    if (unavailable(err, err_len)) {
        return 503;
    }
    LibLock lock;
    if (find_locked(id) == nullptr) {
        snprintf(err, err_len, "There is no battery with this id in the library.");
        return 404;
    }
    char path[64];
    session_path(id, path, sizeof(path));
    cJSON *o = cJSON_CreateObject();
    cJSON *arr = nullptr;
    char *text = fs_read_all(path, kSessionsMaxBytes, nullptr, nullptr);
    if (text != nullptr) {
        cJSON *f = cJSON_Parse(text);
        free(text);
        cJSON *s = cJSON_DetachItemFromObjectCaseSensitive(f, "sessions");
        if (cJSON_IsArray(s)) {
            arr = s;
        } else {
            cJSON_Delete(s);
        }
        cJSON_Delete(f);
    }
    cJSON_AddItemToObject(o, "sessions", arr != nullptr ? arr : cJSON_CreateArray());
    *out = o;
    return 200;
}

bool battery_lib_get(const char *id, BatteryRecord *out) {
    if (!g_ready) {
        return false;
    }
    LibLock lock;
    const BatteryRecord *b = find_locked(id);
    if (b == nullptr) {
        return false;
    }
    *out = *b;
    return true;
}

bool battery_lib_append_session(const char *id, const rdc::SessionSummary &s) {
    if (!g_ready || id == nullptr || id[0] == '\0') {
        return false;
    }
    LibLock lock;
    if (find_locked(id) == nullptr) {
        ESP_LOGW(TAG, "session of %s dropped: the battery no longer exists", id);
        return false;
    }
    char path[64];
    session_path(id, path, sizeof(path));
    cJSON *arr = nullptr;
    fs_read_t res;
    char *text = fs_read_all(path, kSessionsMaxBytes, nullptr, &res);
    if (res == FS_READ_ERROR) {
        // The history exists but cannot be read: rewriting it would lose it.
        ESP_LOGW(TAG, "session of %s not kept: %s cannot be read", id, path);
        return false;
    }
    if (text != nullptr) {
        cJSON *f = cJSON_Parse(text);
        free(text);
        arr = cJSON_DetachItemFromObjectCaseSensitive(f, "sessions");
        cJSON_Delete(f);
        if (!cJSON_IsArray(arr)) {
            cJSON_Delete(arr);
            ESP_LOGW(TAG, "session of %s not kept: %s is damaged", id, path);
            return false;
        }
    }
    if (arr == nullptr) {
        arr = cJSON_CreateArray();
    }
    cJSON_InsertItemInArray(arr, 0, session_summary_json(s)); // newest first
    while (cJSON_GetArraySize(arr) > static_cast<int>(kMaxSessions)) {
        cJSON_DeleteItemFromArray(arr, cJSON_GetArraySize(arr) - 1);
    }
    cJSON *f = cJSON_CreateObject();
    cJSON_AddNumberToObject(f, "format", kFormat);
    cJSON_AddItemToObject(f, "sessions", arr);
    char *out = cJSON_PrintUnformatted(f);
    cJSON_Delete(f);
    if (out == nullptr) {
        return false;
    }
    const bool ok = fs_write_atomic(path, out, strlen(out));
    cJSON_free(out);
    if (!ok) {
        ESP_LOGW(TAG, "session of %s could not be written", id);
    }
    return ok;
}
