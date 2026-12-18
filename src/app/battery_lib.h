#pragma once

// The battery library (C++ only; docs/spec/api.md "Battery library"):
//   /data/batteries.json            {"format": 1, "next_id": 4, "batteries": [<battery>...]}
//   /data/sessions/<id>.json        {"format": 1, "sessions": [<session>...]}, newest first, max 50
// At most 32 batteries; ids "b1", "b2", ... are never reused (next_id only grows). Every write
// replaces the whole file atomically (fs_write_atomic). The library is held in PSRAM and written
// through on every change.
//
// Thread safety: every function takes the library's own mutex. HTTP handlers (one httpd task) and
// the charge store's worker (session summaries) call in. Lock order: the library mutex may be
// held while the psu service's mutex is taken, never the other way round.

#include <cstddef>
#include <cstdint>
#include <optional>

#include "cJSON.h"
#include "charge_link.h"
#include "charge_profile.h"

constexpr size_t kMaxBatteries = 32;
constexpr size_t kMaxSessions = 50;

// One battery as the library keeps it.
struct BatteryRecord {
    char id[12] = "";
    char name[32] = "";    // 1..31 bytes of UTF-8 text
    char profile_id[rdc::kProfileIdSize] = "";
    uint16_t cells = 1;
    float capacity_ah = 0;
    std::optional<float> max_charge_a;
    bool has_bms = false;
    bool temp_probe = false;
    char notes[201] = "";  // at most 200 bytes of UTF-8 text
    int64_t created_unix_ms = 0;  // 0 = the clock was not set
    // Loaded from the file with a profile this firmware does not have (any more): kept and listed,
    // but a check or start with it is refused (422).
    bool profile_missing = false;

    rdc::Battery to_battery() const;
};

// Loads the library (after fs_start). Warns and continues without it.
bool battery_lib_start(void);
bool battery_lib_ready(void);

// Endpoints. Each returns the HTTP status; on 200 *out holds the answer object, otherwise err
// holds the sentence (503 when the file system is not available).
int battery_lib_list(cJSON **out, char *err, size_t err_len);
int battery_lib_create(const cJSON *body, cJSON **out, char *err, size_t err_len);
int battery_lib_update(const char *id, const cJSON *body, cJSON **out, char *err, size_t err_len);
int battery_lib_delete(const char *id, char *err, size_t err_len);
int battery_lib_sessions(const char *id, cJSON **out, char *err, size_t err_len);

// The 503 sentence while the library is not available (no file system, a read error, a newer format).
const char *battery_lib_unavailable_text(void);

// A battery by id, for a charge request. False when unknown (or the library is not available).
bool battery_lib_get(const char *id, BatteryRecord *out);

// Checks a <battery> object (api.md rules; sentences in plain words). partial = only the fields
// present are checked and applied (PUT); otherwise name, profile_id, cells and capacity_ah are
// required. lenient_profile (loading the file): a profile id that is not built in is kept and
// flagged (profile_missing). Applies the fields to *rec. Returns false with the 422 sentence.
bool battery_validate(const cJSON *body, bool partial, BatteryRecord *rec, char *err, size_t err_len,
                      bool lenient_profile = false);

// <battery> and <session> as JSON.
cJSON *battery_json(const BatteryRecord &b);
cJSON *session_summary_json(const rdc::SessionSummary &s);

// Adds a summary to the battery's history (charge store worker). False when the battery does not
// exist (any more) or the file could not be written.
bool battery_lib_append_session(const char *id, const rdc::SessionSummary &s);
