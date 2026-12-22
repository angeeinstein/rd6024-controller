#pragma once

// The programs library (C++ only; docs/spec/api.md "Programs"):
//   /data/programs/index.json      {"format": 1, "next_id": 4}
//   /data/programs/p<n>.json       {"format": 1, "id": "p3", "created_utc": ..., "program": <program>}
// Each program has a "revision": the CRC-32 of its stored file's bytes as 8 lowercase hex digits
// (a built-in one: of its built-in text). A start can name the revision it was checked with.
// At most 32 saved programs, each at most 32 KB of JSON; ids "p1", "p2", ... are never reused
// (next_id only grows, and the highest id on the flash counts too). Every write replaces a whole
// file atomically (fs_write_atomic). The stored <program> is the one the core wrote back
// (write_program_json: every default filled in) plus the person's "notes".
//
// The built-in examples (programs/*.json, core/program_builtin.h) come first, as
// "builtin:<file name>"; they cannot be changed or deleted.
//
// Loading is lenient: a file this firmware cannot read or validate is renamed to p<n>.bad.json
// (kept for a person to look at; its id stays used) and a warning says so; a file of a newer
// format is left alone and not listed.
//
// Program validation is the core's (parse_program, validate_program): the one authoritative check.
//
// Thread safety: every function takes the library's own mutex. Lock order: the library mutex may
// be held while the psu service's mutex is taken (psu_run_program_busy), never the other way round.
// Called from the httpd task (its stack is in internal RAM: LittleFS reads and writes need that).

#include <cstddef>
#include <cstdint>
#include <new>

#include "cJSON.h"
#include "program.h"
#include "psu_service.h"

constexpr size_t kMaxSavedPrograms = 32;
// What is saved and returned: the program with every default filled in (write_program_json) and its
// notes, as compact JSON, at most 32 KB. A request body may be larger (48 KB): the API's own output
// plus an editor's indentation must always be accepted again.
constexpr size_t kProgramMaxBytes = 32 * 1024;
constexpr size_t kProgramBodyMaxBytes = 48 * 1024;
constexpr size_t kProgramIdSize = 48; // "p123" or "builtin:<file name>"
constexpr const char *kBuiltinPrefix = "builtin:";
// The JSON reader's tokens: a value takes at least 2 bytes ("1,"), so len / 2 + a few is enough for
// any text. Whitespace (a 48 KB body) adds none: what counts is the program. A step takes at most
// about 20 tokens (a wait_until with its condition, timeout and on_timeout: object, key, object,
// 7 keys and values), so 256 steps need at most about 5,100, plus 16 conditions of up to 11 and a
// dozen at the top level: about 5,300. 8192 tokens (8192 x 20 B = 160 KB of PSRAM, for the time of
// one parse) cover every valid program; a text that needs more is refused with a sentence.
constexpr size_t kProgramMaxTokens = 8192;

// Problems of a program, as the core writes them (sentences, the JSON path first).
struct ProgramProblems {
    static constexpr size_t kMax = 16; // listed; `count` may be higher
    size_t count = 0;
    rdc::ProgramProblem list[kMax];
};

// Back to empty, in place: `p = ProgramProblems()` would put a second list (2.6 KB) on the stack.
inline void program_problems_clear(ProgramProblems &p) { ::new (static_cast<void *>(&p)) ProgramProblems(); }

// Parses and validates `json` with the core (the JSON reader's tokens in PSRAM). Returns the number
// of problems (0: `out` is a valid program). Without memory: one problem saying so.
size_t program_parse(const char *json, size_t len, rdc::Program &out, ProgramProblems &problems);
// A sentence for {"error"}: the first problem, and how many more there are.
void program_problems_sentence(const ProgramProblems &problems, char *out, size_t len);
// The problems as a JSON list of sentences.
cJSON *program_problems_json(const ProgramProblems &problems);
// <program> as JSON, with every default filled in (write_program_json), plus "notes" when given.
// nullptr when out of memory.
cJSON *program_json(const rdc::Program &p, const char *notes);

bool program_lib_start(void);

// GET /api/programs: {"programs": [<program info>...]}, streamed through `write`. 0, or the
// writer's error.
int program_lib_list(psu_write_fn write, void *ctx);

// The endpoints. Each returns the HTTP status; *out holds the answer object (also for a 422 with
// "problems"), or err holds the sentence and *out stays NULL.
int program_lib_get(const char *id, cJSON **out, char *err, size_t err_len);
int program_lib_create(const char *body, size_t len, cJSON **out, char *err, size_t err_len);
int program_lib_update(const char *id, const char *body, size_t len, cJSON **out, char *err, size_t err_len);
int program_lib_delete(const char *id, char *err, size_t err_len);

// A program by id for a run (saved or built in), parsed and validated, and its revision: the CRC-32
// of the very bytes parsed (read under the library mutex). `pending` (a start; NULL for a check):
// a saved program's start is registered as pending in the same critical section
// (psu_run_begin_pending; the caller ends it, RunRequest does). 200, or 409 (another start is on
// its way), 422 (no such program, or it does not validate with this firmware), 503.
int program_lib_load(const char *id, rdc::Program *out, uint32_t *revision, uint32_t *pending, char *err,
                     size_t err_len);
