#pragma once

// The requests that are more than one call to the psu service, for every source that makes them: the
// REST API (api_charge.cpp, api_run.cpp, where they are written) and Benchlink. The same parsing, the
// same checks, the same recording and the same sentences for both (C++ only).
//
// Each returns the HTTP status; on 200 (and on some refusals) *out holds the answer object, else err
// holds the sentence.

#include <cstddef>
#include <cstdint>

#include "cJSON.h"
#include "psu_service.h"

// POST /api/charge/check and /start: waits up to 2 s for a fresh reading of the battery. Never writes
// or reads the flash: a stack in PSRAM is fine, and it needs 9 KB. `generation`: psu_run_generation()
// when the request came in, so a stop from then on cancels the start.
int charge_request(const cJSON *body, uint32_t generation, bool start, cJSON **out, char *err, size_t err_len);

// GET /api/charge/profiles in short: id, name, family, chemistry, method and the voltages per cell.
int charge_profiles_brief(cJSON **out, char *err, size_t err_len);

// POST /api/run/check and /start: waits up to 2 s for fresh readings. `generation`:
// psu_run_generation() when the request came in, so a stop from then on cancels the start. A saved
// program is read from the flash: the caller's stack must be in internal RAM.
int run_request(const cJSON *body, uint32_t generation, bool start, cJSON **out, char *err, size_t err_len);

// GET /api/run/results through `write`. 200, a status with the sentence (nothing was written), or -1
// when the writer failed.
int run_results_write(psu_write_fn write, void *ctx, char *err, size_t err_len);
