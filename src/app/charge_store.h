#pragma once

// Persistence of the charge session (C++ only):
//  - NVS namespace "charger" (store.h key table), key "session": ONE blob with the engine's
//    SessionState and the firmware's ChargeMeta (wall time of the save, battery, the request, the
//    summary tracker, OVP/OCP before the session) and a CRC over both, so a reset or a failed
//    write can never pair the state of one save with the meta of another. Saved before the
//    output goes on, on every phase change and every 5 minutes; erased once the end's "off" is
//    read back. Read once at boot for the resume.
//  - The session summaries of the battery library (battery_lib.h).
//
// Flash writes never run in the psu task (they would delay the bus and STOP) or under the
// service mutex: the callers hand the data over and a low-priority worker task writes it. NVS
// requests are coalesced (only the newest save or erase counts), so they cannot overflow.

#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "charge_link.h"
#include "charge_session.h"
#include "charger.h"

// The firmware's part of a stored session is rdc::SessionMeta (core/charge_session.h).
using ChargeMeta = rdc::SessionMeta;

enum class StoredSession : uint8_t {
    none,    // nothing stored
    valid,   // state and meta read, of this firmware's format, CRC correct
    invalid, // a session was stored but cannot be resumed (incomplete, another format or size,
             // larger than this firmware's): it is refused like any other resume
};

// Creates the worker task. Before it runs, saves are kept and written once it starts. The same
// worker writes the automation records (auto_store.h): it is the firmware's one NVS writer for
// running engines, so no second task stack in internal RAM is needed.
bool charge_store_start(void);

// Wakes the worker (auto_store.h hands its records over and calls this).
void charge_store_wake(void);

// Reads a stored session (boot). `invalid`: why_len bytes of the sentence for the refusal go to
// why. The blob stays until charge_store_erase() (the refused session's end erases it).
StoredSession charge_store_load(rdc::SessionState *state, ChargeMeta *meta, char *why, size_t why_len);

// True when a session is stored (in any format). Needs no memory: the low-memory boot path uses it,
// so a stored charge is still refused (output off) when it cannot be read.
bool charge_store_exists(void);

// Queue the newest session state for NVS (replaces an older save not yet written).
void charge_store_save(const rdc::SessionState &state, const ChargeMeta &meta);
// True when the newest charge_store_save() is written to NVS (false while it waits in the worker,
// or when the write failed).
bool charge_store_committed(void);

// Queue erasing the stored session (replaces a save not yet written).
void charge_store_erase(void);

// Queue a session summary for the battery's history (dropped, with a log line, if the battery
// no longer exists or the queue is full).
void charge_store_session(const char *battery_id, const rdc::SessionSummary &summary);
