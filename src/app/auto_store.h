#pragma once

// Persistence of the automation engines in NVS (C++ only), namespace "auto" (store.h key table):
//  - "run": the marker of a program or constant-power run that owns the output
//    (rdc::AutoMarker, core/automation_session.h). Saved before the first "on" (the run's first
//    command waits for the commit, at most 2 s), erased once the run's end is read back. A marker
//    found at boot is never resumed: the run is refused, with the output off
//    (program_resume_refused / power_resume_refused).
//  - "auto_off": the armed auto-off watcher (rdc::AutoOffSaved, core/auto_off.h) for D15: saved on
//    every change and every 60 s while watching, erased when it is disarmed or fired.
// Each is ONE blob with a version, its size and a CRC-32, so a reset or a failed write never
// leaves half a record that could be taken for a whole one.
//
// Flash writes never run in the psu task or under the service mutex: the callers hand the data
// over (a copy under this module's mutex, a few µs) and the store worker (charge_store.cpp's
// task) writes it. Requests are coalesced: only the newest save or erase of each key counts.

#include <cstdint>

#include "auto_off.h"
#include "automation_session.h"

enum class StoredRecord : uint8_t {
    none,    // nothing stored
    valid,   // read, of this firmware's format, CRC correct
    invalid, // something is stored but cannot be used (another format or size, damaged)
};

// Boot: read once.
StoredRecord auto_store_load_marker(rdc::AutoMarker *out);
StoredRecord auto_store_load_auto_off(rdc::AutoOffSaved *out);

void auto_store_save_marker(const rdc::AutoMarker &m);
// True when the newest auto_store_save_marker() is in NVS.
bool auto_store_marker_committed(void);
void auto_store_erase_marker(void);

// Each returns the request's number; auto_store_auto_off_result() says when NVS has it (the
// watcher is marked saved only then, and a failed one is tried again).
uint32_t auto_store_save_auto_off(const rdc::AutoOffSaved &s);
uint32_t auto_store_erase_auto_off(void);
enum class AutoStoreResult : uint8_t { pending, done, failed };
AutoStoreResult auto_store_auto_off_result(uint32_t seq);

// For the store worker: writes what is pending. True when it did something.
bool auto_store_run_pending(void);
