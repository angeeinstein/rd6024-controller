#pragma once

// The recorder (docs/spec/recording.md): named recordings in /data/rec/, and the long history in
// /data/hist/ (header.bin and one file per 78 slots of each tier, one LittleFS block each). The portable parts are in src/core (rec_session.h drives one recording,
// rec_writer/rec_reader/rec_csv the bytes, long_history the two rings); here are the task, the
// reading ring, LittleFS, the list of recordings and the boot continuation.
//
// Threads:
//  - The psu task hands each status read to recorder_push(): a copy into a ring of 64 readings in
//    PSRAM under a spinlock. It never blocks and never touches the flash; a full ring drops the
//    reading and counts it.
//  - The recorder task ("rec", priority 3, below httpd) does every flash write of a recording and
//    of the long history: it folds the readings, writes on the 4 KB / 30 s rule, turns the events
//    into markers, and runs the commands of the API (start, stop, notes, renames). Its stack is in
//    internal RAM: a task that writes the flash cannot have a PSRAM stack (the cache is off while
//    the flash is written).
//  - The API (httpd task, download worker) reads the list from RAM under the recorder's mutex and
//    reads finished files itself.
//  - recorder_status() is lock-free (a copy under a spinlock), so the psu task can put
//    state.recording into its snapshot without waiting for a flash write.
//
// Every init warns and continues: without /data, or without memory, nothing is recorded and the
// endpoints answer 503 with a sentence.

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Boot: before psu_service_start (the ring, the list of recordings from /data/rec).
bool recorder_init(void);
// Boot: after psu_service_start (the task; it continues a recording left "recording").
bool recorder_start(void);
// psu_service_start: whether a charge session was stored and waits to resume, so a charge's
// recording goes on after the reboot only if that charge does.
void recorder_boot_charge_pending(bool pending);

// The psu task, after each status read: t_ms since boot, the 9 channel values in api.md's order
// (out1.v, out1.i, out1.p, out1.v_set, out1.i_set, out1.on, in.v, temp.int, temp.ext) and a
// fresh flag per value. Never blocks.
void recorder_push(int64_t t_ms, const float *values, const bool *fresh);

// The psu task: a charge (source 1) or a run (source 2) ended (the output is manual again). Its
// recording ends 60 s later. Lock-free.
void recorder_session_ended(int source);
// The stop generation of a source, read before a session starts (recorder_start_for_session).
uint32_t recorder_session_seq(int source);

// A clean reboot (OTA, the Restart button): everything pending is written. Waits at most
// timeout_ms.
void recorder_flush_for_reboot(uint32_t timeout_ms);

// state.recording, lock-free.
typedef struct {
    bool active;
    char id[12];
    char name[200];
    int source; // 0 manual, 1 charge, 2 run
    double elapsed_s;
    uint64_t bytes;
    int64_t left_s; // -1 = not known
    double step_s;
} recorder_status_t;
void recorder_status(recorder_status_t *out);

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
#include "cJSON.h"
#include "psu_service.h"
#include "rec_format.h"
#include "rec_session.h"

// What a charge or a run asks for (options.record / record): channels, time step and name.
struct RecordRequest {
    bool on = false;
    uint8_t channels[rdc::rec::kChannelCount] = {};
    uint8_t channel_count = 0;
    uint32_t step_ms = 10000;
    char name[rdc::rec::kRecNameBytes] = ""; // "" = the session's default
};

// Parses a record option: false (off), null/missing (def), or {"channels", "step_s", "name"}.
// 200, or 422 with the sentence.
int recorder_parse_request(const cJSON *v, const RecordRequest &def, RecordRequest *out, char *err, size_t len);
// The object's missing fields come from def as well.
// The charge's default (on: out1.v, out1.i, out1.p, temp.ext at 10 s) and the run's (off; when asked
// for, out1.v, out1.i, out1.p, out1.on at 1 s, as a program may take only seconds).
RecordRequest recorder_charge_default(void);
RecordRequest recorder_run_default(void);

// The length the space allows at this rate, in seconds (record_estimate_s); -1 when there is no
// space information (no file system).
int64_t recorder_estimate_s(const RecordRequest &r);

// Starts the recording of a session that just started (charge or run), named name (a default
// from source_name and the start when empty). Fills id (or "") and, when none started, note with
// the sentence (one already runs, no space for 10 minutes, no file system). session_seq: from
// recorder_session_seq() before the session started.
void recorder_start_for_session(const RecordRequest &r, rdc::rec::Source source, const char *source_name,
                                uint32_t session_seq, uint32_t events_from, char *id, size_t id_len, char *note,
                                size_t note_len);
// The newest event id now: a session's worker reads it before the start, so the recording's markers
// begin with the session's own first events.
uint32_t recorder_events_mark(void);

// The record part of a check or start answer (api.md "Recording with a session"):
//  - a check (*out = {"check": {...}}): check.record_estimate_s (null when the session records
//    nothing), and below 10 minutes the sentence in check.record_note (a warning, never a
//    refusal);
//  - a start that answered 200: the recording starts (recorder_start_for_session) and the answer
//    gets "recording": id | null and, when none started, "record_note".
// Runs on the charge or run worker (a PSRAM stack: it never touches the flash; the recording is
// started by the recorder task).
void recorder_annotate(cJSON *out, bool start, int status, const RecordRequest &r, rdc::rec::Source source,
                       const char *source_name, uint32_t session_seq, uint32_t events_from);

// ---- the API (api_rec.cpp) -------------------------------------------------------------------------

// GET /api/recordings, streamed through write. 200, 503 (err; nothing written) without /data, or
// -1 when the writer failed.
int recorder_list(psu_write_fn write, void *ctx, char *err, size_t len);
// GET /api/recordings/<id>: 200 *out = {"recording"}, or 404.
int recorder_get(const char *id, cJSON **out, char *err, size_t len);
int recorder_rename(const char *id, const cJSON *body, cJSON **out, char *err, size_t len);
int recorder_delete(const char *id, char *err, size_t len);
// POST /api/recordings/start <recording request>.
int recorder_start_manual(const cJSON *body, cJSON **out, char *err, size_t len);
// POST /api/recordings/stop: always 200; {"recording": <recording> | null}.
cJSON *recorder_stop_manual(void);
// POST /api/recordings/<id>/markers {"text", "t_s"?}.
int recorder_add_marker(const char *id, const cJSON *body, char *err, size_t len);

// The download worker (an internal-RAM stack: it reads the flash) streams these.
int recorder_markers(const char *id, psu_write_fn write, void *ctx, char *err, size_t len);
// The chart data. from_s/to_s < 0: all; channels: a comma list or NULL; max_points.
int recorder_data(const char *id, double from_s, double to_s, const char *channels, int max_points,
                  psu_write_fn write, void *ctx, char *err, size_t len);
// The chart data from the raw query (from_s, to_s, channels, max_points): every number checked
// (finite, in range) before use; 422 with a sentence otherwise.
int recorder_data_query(const char *id, const char *query, psu_write_fn write, void *ctx, char *err, size_t len);
// The CSV: query holds the raw query string (the choices). *filename gets the file name first;
// headers_fn is called once with it before the first byte (a non-200 answer is sent instead
// when this returns non-200 before that).
typedef void (*recorder_headers_fn)(void *ctx, const char *filename);
int recorder_csv(const char *id, const char *query, recorder_headers_fn headers, psu_write_fn write, void *ctx,
                 char *err, size_t len);
// The raw part file.
int recorder_part(const char *id, int k, recorder_headers_fn headers, psu_write_fn write, void *ctx, char *err,
                  size_t len);
// GET /api/history/long.
int recorder_long_history(const char *query, psu_write_fn write, void *ctx, char *err, size_t len);
#endif
