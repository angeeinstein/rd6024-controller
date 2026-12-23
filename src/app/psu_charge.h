#pragma once

// The charge session in the psu service (C++ only; docs/spec/api.md "Battery charging").
//
// The charge engine (core/charger.h) lives in the psu service, in PSRAM, under the service's
// mutex. The psu task ticks it at 1 Hz after a status read, writes its backstop (M0 OVP/OCP) and
// passes its setpoints through the guard as Source::charger. STOP from any source ends the
// session: psu_service_stop() stays lock-free; the psu task sees that the guard gave the output
// back to manual and stops the engine. Session state goes to NVS (charge_store.h) after the start,
// on every phase change and every 5 minutes; a reboot resumes it when docs/spec/charging.md
// allows it.

#include <cstddef>
#include <cstdint>
#include <optional>

#include "cJSON.h"
#include "charge_profile.h"
#include "charge_session.h"
#include "charger.h"
#include "psu_service.h"

// The options of a <charge request> as the person chose them (echoed in <charge>.options).
using ChargeRequestOptions = rdc::RequestEcho;

struct ChargeRequest {
    char battery_id[12] = "";     // "" for a battery given inline (no library)
    char battery_name[128] = "";  // the full name (rdc::Battery keeps 31 bytes of it)
    rdc::Battery battery;
    rdc::Profile profile;
    ChargeRequestOptions options;
    // psu_run_generation() when the request came in: a start is refused (409 "Stopped before it
    // started.") after a STOP, a stop or "output off" from then on.
    uint32_t generation = 0;
};

// POST /api/charge/check (start = false) and /api/charge/start (start = true). Waits up to 2 s for
// a fresh reading of the battery (outside the lock): call it from a worker, not the httpd task
// (api_charge.cpp), so STOP stays served meanwhile. Returns the HTTP status:
//  - 200: *out = {"check": <check>} or {"charge": <charge>};
//  - 422 (start only): the check refused: *out = {"error": "...", "check": <check>};
//  - 409: not now (err holds the sentence; *out stays NULL).
int psu_charge_check(const ChargeRequest &req, bool start, cJSON **out, char *err, size_t err_len);

// GET /api/charge: {"charge": <charge> | null} (the running session, or the last one since boot).
cJSON *psu_charge_get(void);

// POST /api/charge/stop: always accepted; ends a running session (or a resume still waiting) with
// the output off, without latching STOP. {"charge": <charge> | null}.
cJSON *psu_charge_stop(psu_source_t src);

// True while the battery `id` is charging, its session ends, or waits to resume.
bool psu_charge_battery_busy(const char *id);
