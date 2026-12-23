#pragma once

// The connection to a Benchlink hub (docs/spec/benchlink.md): AI agents and Benchlink's dashboard
// read and control the supply through it, as source PSU_SRC_BENCHLINK, which the guard checks as
// manual control, exactly as the web UI's requests.
//
// What the device offers and how it answers is src/bench/bench_device.cpp (portable, tested on a PC).
// Here: the settings (NVS bench/cfg, bench/key), the tasks and the link to the psu service, the
// libraries and the recorder.
//
// Tasks (all never write flash themselves, so their stacks are in PSRAM, except the job):
//  - "benchlink" owns the connection and everything of the library. Quick requests run on it.
//  - "bl_job", only while a request runs that waits for readings or uses the flash; one at a time.
//    Its stack is in internal RAM when the request uses the flash.
//  - "bl_pair", only while the controller is paired: it waits up to 15 s for the hub, then writes the flash.
//  - "bl_away" switches the output off when Benchlink has been away for the chosen time. A task of its
//    own: making a connection can block the first one for up to 15 s.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

// Loads the settings and starts the tasks (it connects only when Benchlink is on). Warns and returns
// false when a task cannot start: the firmware runs on without Benchlink (OTA rollback rule).
bool benchlink_start(void);

// GET /api/benchlink: the <benchlink> object (api.md). The key only as "key_set". NULL without memory.
cJSON *benchlink_json(void);

// PUT /api/benchlink (the caller checked admin): a partial <benchlink config>. 200; 422 with a sentence
// in err; 500 when NVS could not save it (nothing changed). Applied at once.
int benchlink_put(const cJSON *body, char *err, size_t err_len);

// POST /api/benchlink/pair (the caller checked admin): {"link": "..."} or {"code": "1234 5678", "hub":
// "benchlink.example.com"}. 202: the "pair" member of <benchlink> says how it goes; 422 with a sentence;
// 409 while one is running. The present connection stays as it is until the new one is stored.
int benchlink_pair(const cJSON *body, char *err, size_t err_len);

// True while a pairing runs: the settings do not change meanwhile.
bool benchlink_pairing(void);
// Before a restart: waits up to max_ms for a pairing to end, and lets no new one start. A link works only
// once, so a restart between Benchlink's answer and the saving would lose it.
void benchlink_hold_for_reboot(uint32_t max_ms);

// The settings for the /api/config backup (no key), and their restore: without a key for them the
// connection stays off instead of refusing the whole backup.
cJSON *benchlink_backup_json(void);
int benchlink_restore(const cJSON *body, char *err, size_t err_len);

#ifdef __cplusplus
}
#endif
