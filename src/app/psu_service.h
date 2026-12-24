#pragma once

// THE SEAM between the system layer (web server, API, button, LED, OTA) and the supply side
// (src/core: Modbus master, model table, poll scheduler, guard, history, events).
//
// The HTTP handlers, the /ws push task, the button and the LED know the supply only through these
// functions. psu_service_stub.cpp implements them with "no supply" answers (link "none", every
// value null) so the firmware runs end to end without src/core. Wiring the real supply means
// replacing that one file with an implementation on top of src/core; nothing else changes.
//
// Conventions:
// - All functions are C-callable and thread-safe (called from the httpd task, the ws push task,
//   the button task and the LED task at the same time).
// - None of them blocks on the supply: writes are queued for the psu task (STOP first) and
//   answers come from the state cache. Worst case a few ms.
// - JSON follows docs/spec/api.md: SI units, missing data is null (never 0).
// - "Writer" functions return a JSON document into a caller buffer and return its length, or a
//   negative number if the buffer was too small (the caller then answers 500).
// - "Command" functions return the HTTP status for the answer (200, 409, 422, ...). On a status
//   other than 200 they write a plain sentence for a person into err (api.md error format).
//   On 200, `resp` (if the command has one) holds the JSON body to send.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Who asked. Shown in events ("STOP from the button") and used by output ownership.
typedef enum {
    PSU_SRC_WEB = 0,   // web UI / REST / WebSocket
    PSU_SRC_BUTTON,    // the physical STOP button(s)
    PSU_SRC_BENCHLINK, // the Benchlink hub (benchlink_service.cpp)
    PSU_SRC_SYSTEM,    // the firmware itself (watchdogs, boot)
    PSU_SRC_REMOTE,    // an instrument interface (SCPI, Modbus TCP, the RTU bridge): named by
                       // psu_service_remote_name() right before the call ("SCPI 192.168.1.20")
    PSU_SRC_MQTT,      // a command from MQTT (docs/spec/mqtt-notify.md): one more screen of manual
                       // control, so the guard sees it as manual, as the web UI; events name it
                       // "MQTT" ("STOP from MQTT")
} psu_source_t;

typedef enum {
    PSU_LINK_NONE = 0, // no supply found since boot
    PSU_LINK_OK,       // answers
    PSU_LINK_STALE,    // no good answer for over 1 s
    PSU_LINK_LOST,     // none for over 5 s
    PSU_LINK_LOCAL,    // Local mode: no traffic on purpose
} psu_link_t;

typedef enum {
    PSU_EV_INFO = 0,
    PSU_EV_WARNING,
    PSU_EV_ALARM,
} psu_event_level_t;

// A small summary for the LED, the button and the Wi-Fi manager ("device in use").
typedef struct {
    psu_link_t link;
    bool output_on;     // false also when unknown
    bool output_known;  // it was read
    bool stop_latched;
    bool local;
    bool engine_active; // a charger or sequence owns the output
} psu_brief_t;

// Sink for long answers (history, events), so they can be streamed as chunks. Returns 0 on
// success; any other value aborts the write (the client went away).
typedef int (*psu_write_fn)(void *ctx, const char *data, size_t len);

// --- lifecycle --------------------------------------------------------------------------------

// Starts the supply side (UART, poll task, ...). Warns and returns false when no supply can be
// set up, but the firmware keeps running (CLAUDE.md: a missing supply never rolls back an update).
bool psu_service_start(void);

void psu_service_brief(psu_brief_t *out);

// --- reading --------------------------------------------------------------------------------------

// The supply part of GET /api/status: one JSON object with exactly the keys
// "psu", "out", "owner", "stop_latched", "local" (api.md). The web layer merges them in.
int psu_service_status_json(char *buf, size_t len);

// The full <state> object (api.md, WebSocket section), without a wrapper.
int psu_service_state_json(char *buf, size_t len);

// GET /api/supply.
int psu_service_supply_json(char *buf, size_t len);

// GET /api/limits.
int psu_service_limits_json(char *buf, size_t len);

// GET /api/history?since_ms=&channels=&max_points= . `channels` is the raw comma list (may be
// NULL = all), since_ms < 0 = from the oldest sample, max_points <= 0 = the default (2000).
// Streams {"t0_ms", "dt_ms", "ch", "buckets"} through `write`. Returns the HTTP status; on an
// error status nothing was written and err holds the sentence.
int psu_service_history(int64_t since_ms, const char *channels, int max_points, psu_write_fn write,
                        void *ctx, char *err, size_t err_len);

// GET /api/events?limit= : a JSON array of <event>, newest first, streamed through `write`.
// limit <= 0 means 100.
int psu_service_events(int limit, psu_write_fn write, void *ctx);

// --- commands -------------------------------------------------------------------------------------

// POST /api/output, body {"v_set"?, "i_set"?, "on"?}. 200 with resp = {"state": <state>}.
int psu_service_set_output(psu_source_t src, const char *body, char *resp, size_t resp_len,
                           char *err, size_t err_len);

// STOP: output off, every engine stopped, stop_latched = true. Always accepted, no preconditions
// (CLAUDE.md), also in Local mode and without a supply link (it then latches and is sent as soon
// as the supply answers). Must return within microseconds: called from the button task.
void psu_service_stop(psu_source_t src);
// How many STOPs were asked for since boot (any source; lock-free). A command queued elsewhere (MQTT)
// takes it on arrival: when it differs at run time, a STOP came in between and the command must not
// undo it (core/mqtt_commands.h, check_stop_order).
uint32_t psu_service_stop_seq(void);

// POST /api/stop/release: clears the latch; the output stays off. 200, or 409 with err.
int psu_service_stop_release(psu_source_t src, char *err, size_t err_len);

// POST /api/local {"on"}. 409 when an engine owns the output.
int psu_service_set_local(psu_source_t src, bool on, char *err, size_t err_len);

// POST /api/protection/reset: clears OVP/OCP/OTP; the output stays off.
int psu_service_protection_reset(psu_source_t src, char *err, size_t err_len);

// PUT /api/protection {"ovp"?, "ocp"?}: M0's OVP and OCP (registers 82, 83). OVP from the voltage
// setpoint up to the model's ceiling (62 V on 60 V models), OCP from the current setpoint up to
// i_max x 1.05. 422 with a sentence otherwise.
int psu_service_protection_set(psu_source_t src, const char *body, char *err, size_t err_len);

// PUT /api/supply/settings (partial settings object).
int psu_service_supply_settings(psu_source_t src, const char *body, char *err, size_t err_len);

// PUT /api/supply/presets/<n> (n = 1..9), body {"v", "i", "ovp", "ocp", "name"?}.
int psu_service_preset_put(psu_source_t src, int n, const char *body, char *err, size_t err_len);

// POST /api/supply/presets/<n>/recall: applies preset n through the guard.
int psu_service_preset_recall(psu_source_t src, int n, char *err, size_t err_len);

// POST /api/supply/clock/sync: sets the supply's clock from the controller's.
int psu_service_clock_sync(psu_source_t src, char *err, size_t err_len);

// PUT /api/supply/clock {"zone"?, "tz"?, "auto"?}: the time zone (name and POSIX rule together) and
// whether the supply's clock is set by itself.
int psu_service_clock_put(psu_source_t src, const char *body, char *err, size_t err_len);

// PUT /api/limits {"v_max"?, "i_max"?, "p_max"?}. The caller checked admin.
int psu_service_limits_put(psu_source_t src, const char *body, char *err, size_t err_len);

// POST /api/sim {"enabled", "model"?, "load_ohms"?}. The caller checked admin.
int psu_service_sim(psu_source_t src, const char *body, char *err, size_t err_len);

// The supply's clock set to the given local time (SCPI SYSTem:DATE/TIME, Modbus 48..53),
// all six registers as one write. 422 for a date or time that does not exist.
int psu_service_clock_set(psu_source_t src, int year, int month, int day, int hour, int minute, int second,
                          char *err, size_t err_len);

// --- instrument interfaces (docs/spec/instruments.md) ---------------------------------------------

// The name events use for PSU_SRC_REMOTE ("SCPI 192.168.1.20") and the client's tag. Set by the
// instruments task right before each call it makes with PSU_SRC_REMOTE (it is the only caller with
// that source): the writes the call queues carry the tag (only writes queued from that task).
void psu_service_remote_name(const char *name, uint32_t tag);
// The name events use for PSU_SRC_BENCHLINK in the calls that this task makes from now on; NULL ends it.
void psu_service_bench_name(const char *name);
// STOP from an instrument interface or Benchlink (which never use psu_service_stop()), named in the event.
// Lock-free like psu_service_stop().
void psu_service_stop_named(psu_source_t src, const char *name);
// Writes with this tag that failed since boot (0 for tag 0).
uint32_t psu_service_write_failures_for(uint32_t tag);

// The controller's copy of the supply's registers 0..119 as the psu task last read them, with the
// time each group (rd_models.h GroupId order) was read (-1: not since the transport was set up).
#define PSU_COPY_REGS 120
#define PSU_COPY_GROUPS 8
typedef struct {
    uint16_t regs[PSU_COPY_REGS];
    int64_t read_ms[PSU_COPY_GROUPS];
    bool link_ok;
    uint16_t presets_unconfirmed; // bit n: Mn written, not read back yet
} psu_reg_copy_t;
void psu_service_register_copy(psu_reg_copy_t *out);

// The limits in force and the model's OVP/OCP ceilings (known = false before the model is known).
typedef struct {
    bool known;
    float v_max, i_max, p_max;
    float ovp_max, ocp_max;
    bool stop_latched;
} psu_limits_t;
void psu_service_limits_now(psu_limits_t *out);

// True when no write is queued or on the wire, no accepted setpoint waits for its read-back, and a
// status read sent after the last write has arrived (SCPI *OPC?).
bool psu_service_writes_settled(void);
// The same for the writes accepted before the mark was taken: true now, or at some moment since. A
// program's ramp queues its next write in the same step that confirms the last one, so "now" alone
// would not come true before the ramp ends.
uint32_t psu_service_settled_mark(void);
bool psu_service_settled_since(uint32_t mark);
// Writes to the supply that failed since boot (the write_failed event).
uint32_t psu_service_write_failures(void);
// The presets, and the OVP and OCP in force, were read after the last write that changed them.
bool psu_service_presets_settled(void);

// A read of registers start..start+count-1 for an instrument interface ("forwarded"; Modbus TCP and
// the RTU bridge), run by the psu task as one transaction between its own (the bus has one owner).
// One at a time for the whole controller, at least PSU_XREAD_MIN_GAP_MS after the end of the
// previous one (PSU_XREAD_TIMEOUT_GAP_MS after one that got no answer); never while a charge or run
// owns the output, in Local mode, or without a live link. It goes after a pending STOP and the
// queued writes, so the psu task's own poll and STOP wait for at most one forwarded transaction.
#define PSU_XREAD_MIN_GAP_MS 500
#define PSU_XREAD_TIMEOUT_GAP_MS 5000
typedef enum {
    PSU_XREAD_QUEUED = 0, // poll with psu_service_ext_read_poll()
    PSU_XREAD_WAIT,       // another read is on its way, or the last one ended under 500 ms (5 s) ago
    PSU_XREAD_ENGINE,     // a charge or run owns the output (Modbus exception 0x06)
    PSU_XREAD_LOCAL,      // Local mode: no traffic (0x06)
    PSU_XREAD_LINK,       // the supply link is not ok (0x0B)
} psu_xread_t;
// On PSU_XREAD_QUEUED, *token identifies this read for the poll. An answer nobody fetched is kept
// for 1 s (WAIT meanwhile; its caller polls every few ms), and a poll with another token fails, so
// a result never goes to another caller.
psu_xread_t psu_service_ext_read_start(uint16_t start, uint16_t count, uint32_t *token);
// 0 while it runs; 1 when done (regs filled, `count` values); -1 when it failed: *exception is the
// supply's Modbus exception code, or 0x0B (no answer, or not this token's read), or 0x06 (refused
// once it was its turn).
int psu_service_ext_read_poll(uint32_t token, uint16_t *regs, size_t max, uint8_t *exception);

// The number of instrument-interface clients, for "remote": {"clients"} in <state> and /api/status.
void psu_service_set_remote_clients(int n);

// --- MQTT (docs/spec/mqtt-notify.md) ----------------------------------------------------------------

// For "mqtt": {"enabled", "connected"} in <state> and /api/status (the status bar). Set by the MQTT
// task when either changes; the ws push then sends the new state.
void psu_service_set_mqtt(bool enabled, bool connected);

// --- Benchlink (docs/spec/benchlink.md) ---------------------------------------------------------------

// The same for "benchlink": {"enabled", "connected"}. Set by the Benchlink task.
void psu_service_set_benchlink(bool enabled, bool connected);

// --- configuration backup (GET/PUT /api/config, "psu" part) --------------------------------------

// The supply side's settings as one JSON object (no secrets).
int psu_service_config_json(char *buf, size_t len);

// Restores what psu_service_config_json produced. The caller checked admin.
int psu_service_config_apply(const char *json, char *err, size_t err_len);

// --- OTA ------------------------------------------------------------------------------------------

// True while a charge or sequence owns the output; `why` gets a sentence for the OTA refusal
// ("A charge is running. Stop it first."). Registered as the OTA core's blocker hook.
bool psu_service_owns_output_engine(char *why, size_t why_len);

// True while the supply's output is on as last read (false when unknown or no supply). The OTA
// upload is refused then: network STOP cannot run while the httpd task receives the image.
bool psu_service_output_on(void);

// --- events (the one event ring of the firmware) ----------------------------------------------------

// Adds an event to the ring (api.md <event>). Used by the system layer too: Wi-Fi, OTA, admin,
// boot. `name` is a short snake_case key ("wifi_connected"), `text` a sentence for a person.
// Callable from any task, also before psu_service_start(). Never blocks.
void psu_service_event(psu_event_level_t level, const char *name, const char *text);

// --- WebSocket /ws ----------------------------------------------------------------------------------

// The broadcast position of the ws push task: which state, samples and events were already sent.
// Owned by that one task; zero-initialise it.
typedef struct {
    uint32_t state_seq;   // last state version sent
    int64_t state_t_ms;   // when the last state message was sent (t_ms)
    uint32_t event_id;    // last event id sent
    int64_t samples_t_ms; // end of the last samples message (t_ms)
    bool primed;          // false until the first call; the implementation then skips history
} psu_ws_cursor_t;

// The "snapshot" message sent to one client right after it connects:
// {"type":"snapshot","state":...,"channels":[...],"events":[last 20]}.
int psu_service_ws_snapshot(char *buf, size_t len);

// Called by the ws push task every 200 ms, repeatedly until it returns 0: writes the next
// complete message to broadcast ({"type":"state"|"samples"|"event", ...}) and advances the
// cursor. Returns the length, 0 when nothing is pending, < 0 if the buffer was too small (the
// message is then skipped).
int psu_service_ws_next(psu_ws_cursor_t *cursor, char *buf, size_t len);

#ifdef __cplusplus
}
#endif
