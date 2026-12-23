#pragma once

// Programs, constant power and auto-off in the psu service (C++ only; docs/spec/api.md
// "Automation", docs/spec/automation.md).
//
// The automation session (core/automation_session.h) and the auto-off watcher (core/auto_off.h)
// live in the psu service, in PSRAM, under the service's mutex, and the psu task polls them after
// every status read (8 to 9 a second, and at the latest every 200 ms). A run owns the output as Source::sequence;
// its setpoints pass the guard as that source. One owner at a time: a run is refused while a charge
// owns the output and the other way round. STOP from any source ends the run (psu_service_stop()
// stays lock-free; the psu task sees that the guard gave the output back to manual). A run is
// never resumed after a reboot: its marker (auto_store.h) makes the next boot switch the output
// off. The auto-off watcher is stored too and re-armed after a reboot only as D15 allows.

#include <cstddef>
#include <cstdint>

#include "cJSON.h"
#include "program.h"
#include "program_lib.h"
#include "psu_service.h"
#include "regulator.h"

uint32_t psu_run_begin_pending(const char *id); // below
void psu_run_end_pending(uint32_t token);

// A <run request>, parsed (api_run.cpp). Holds a whole Program: allocate it in PSRAM.
struct RunRequest {
    bool power = false;              // constant power (`regulator`), else a program (`program`)
    rdc::Program program;            // valid when problems.count == 0
    rdc::RegulatorConfig regulator;  // checked by the core's check (validate_regulator)
    char program_id[kProgramIdSize] = ""; // "p3", "builtin:...", or "" (inline, a builder, power)
    // What the request's own parsing found (an inline program that does not validate, a builder
    // that cannot build, conditions that do not read): the check answers with these.
    ProgramProblems problems;
    // psu_run_generation() when the request came in: a start is refused (409 "Stopped before it
    // started.") when a stop or a changed saved program came since.
    uint32_t generation = 0;
    // A saved or built-in program (program_id): its revision as loaded (the CRC-32 of the bytes
    // parsed), and whether the request named another one (it was checked with an older version:
    // a start answers 409 with the check of the current one).
    bool have_revision = false;
    uint32_t revision = 0;
    bool revision_changed = false;
    // The pending start's registration (psu_run_begin_pending), ended at the latest with the request.
    uint32_t pending = 0;
    RunRequest() = default;
    RunRequest(const RunRequest &) = delete;
    RunRequest &operator=(const RunRequest &) = delete;
    ~RunRequest() { psu_run_end_pending(pending); }
};

// The stop generation (see RunRequest::generation), bumped by STOP, "output off" and the
// stop of a run or a charge. Charge starts use it too (ChargeRequest::generation).
uint32_t psu_run_generation(void);

// A start of a saved program that is on its way (loaded, waiting for its fresh reading): its id
// counts as busy (psu_run_program_busy), so a PUT or DELETE cannot change the file between the load
// and the start. program_lib registers it while it holds its own mutex, in the same critical
// section that reads and parses the file. One at a time: 0 when another start is on its way (else
// a token). Ended when the start is decided (started, refused) or the request is dropped.
uint32_t psu_run_begin_pending(const char *id);
void psu_run_end_pending(uint32_t token);

// POST /api/run/check (start = false) and /api/run/start (start = true). Waits up to 2 s for a
// status read sent after the request (and the temperatures a condition needs) outside the lock:
// call it from a worker, not the httpd task. Returns the HTTP status:
//  - 200: *out = {"check": <run check>} or {"run": <run>};
//  - 422 (start only): the check refused: *out = {"error", "check"};
//  - 409: nothing could start now (err), or a stop came while it waited ("Stopped before it
//    started."); *out = {"error", "check"} with the request's own problems when there is memory.
int psu_run_check(const RunRequest &req, bool start, cJSON **out, char *err, size_t err_len);

// GET /api/run: {"run": <run> | null} (the running one, or the last one since boot).
cJSON *psu_run_get(void);

// POST /api/run/stop: always accepted; ends a run with the output off, without latching STOP.
cJSON *psu_run_stop(psu_source_t src);

// True while the saved program `id` runs (or its run is ending), or a start of it is on its way.
bool psu_run_program_busy(const char *id);

// GET /api/run/program: {"run_id", "program"}: the program the running or last run executes (its
// parsed copy in the session, a builder's too), as write_program_json writes it. 404 with the
// sentence for constant power, a run refused after a reboot, or no run since boot.
int psu_run_program(cJSON **out, char *err, size_t err_len);

// GET /api/run/results(.csv): a copy of the result table of the running or last run.
struct RunResults {
    bool power = false;
    char name[rdc::kProgramNameSize] = "";
    int64_t started_unix_ms = 0; // 0 = the clock was not set
    int64_t started_t_ms = 0;    // since boot
    uint32_t id = 0;             // <run>.id
    rdc::ResultTable table;
};
// 200, or 404 (no run since boot) with the sentence. `out` is large (~10 KB): PSRAM.
int psu_run_results(RunResults *out, char *err, size_t err_len);

// GET /api/auto_off: {"auto_off": <auto_off>}.
cJSON *psu_auto_off_get(void);
// PUT /api/auto_off <auto_off config>. 200 *out = {"auto_off"}; 422 with the sentence; 409 while
// the last auto-off's "off" is not read back yet.
int psu_auto_off_put(const cJSON *body, cJSON **out, char *err, size_t err_len);
// DELETE /api/auto_off: {"auto_off"}.
cJSON *psu_auto_off_delete(void);
