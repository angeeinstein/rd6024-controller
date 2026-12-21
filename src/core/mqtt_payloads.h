// The MQTT payloads (docs/spec/mqtt-notify.md "Payloads") and when to publish them.
//
// The firmware fills a plain struct from what it already holds (its state snapshot, the charge
// and run views, the recorder status, an event) and calls the builder, which writes the JSON into
// a buffer. A value that is not known is null in the JSON, never 0. Every key is always present,
// so a Home Assistant value_template never meets an undefined key.
//
// The publish policy is a pure "is it due" function with time passed in (PublishTimer):
//   - state: every 2 s while something changes, else every 30 s (a heartbeat for a retained
//     topic); a change of a "major" field (output on, CV/CC, protection, STOP, Local, link,
//     owner, the limits) at once;
//   - charge, run, recording: on change, at most every 5 s; a major change (start, end, phase,
//     step, outcome) at once.
//
// Pure: no heap, no I/O.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

#include "events.h"
#include "guard.h"
#include "poll_scheduler.h"
#include "rd_models.h"

namespace rdc::mqtt {

// Buffer sizes that every payload fits in, with the longest texts even when every byte of them
// must be escaped as \u00XX (checked by the host tests): names of 48 bytes, sentences of 159.
constexpr size_t kStateMax = 512;
constexpr size_t kChargeMax = 2048;
constexpr size_t kRunMax = 1536;
constexpr size_t kRecordingMax = 768;
constexpr size_t kEventMax = 1280;

// ---- <root>/state ----------------------------------------------------------------------------
struct State {
  std::optional<bool> on;                 // output on
  std::optional<OutputMode> mode;         // CV or CC as the supply reports it
  std::optional<float> v_set, i_set;      // V, A
  std::optional<float> v, i, p;           // measured: V, A, W
  std::optional<float> v_in;              // V
  std::optional<float> temp_int, temp_ext;  // °C
  std::optional<float> ah, wh;
  std::optional<Protection> protection;
  LinkState link = LinkState::none;
  Source owner = Source::manual;
  bool stop_latched = false;
  bool local = false;
  std::optional<Limits> limits;  // the limits in force; nullopt while the model is not known
};

// The state from the supply's state and the guard's, as GET /api/status has them.
State state_from(const SupplyState& st, LinkState link, Source owner, bool stop_latched,
                 bool local, const Limits* limits_in_force);

// {"on":true,"mode":"CV","v_set":12,"i_set":2,"v":11.998,"i":1.2034,"p":14.44,"v_in":36.12,
//  "temp_int":31.5,"temp_ext":null,"ah":0.12,"wh":1.4,"protection":"none","link":"ok",
//  "owner":"manual","stop_latched":false,"local":false,
//  "limits":{"v_max":60,"i_max":24,"p_max":1440}}
// "mode" is "OFF" while the output is off, "CV"/"CC" while on, null when not known (as
// state.out.mode in the API). Decimals as in the API: v_set, v, p 3; i_set, i 4; v_in 2;
// temperatures 1; ah, wh 3; limits 3, 4, 2.
// Returns the length, or 0 when it did not fit (out then holds an empty string).
size_t build_state(const State& s, char* out, size_t size);
// What makes a state change publish at once.
uint32_t state_major(const State& s);

// ---- <root>/charge ---------------------------------------------------------------------------
// The running charge, or the last one since boot (as GET /api/charge). Strings are the API's
// (docs/spec/api.md <charge>); nullptr is null. The struct does not own them.
struct Charge {
  bool present = false;  // false: no session since boot; every field is then null
  bool active = false;   // the session owns the output (running or ending)
  const char* outcome = nullptr;     // "running", "done", "aborted"
  const char* phase = nullptr;       // "cc", "cv", ...
  const char* phase_name = nullptr;  // "constant current"
  const char* battery = nullptr;     // the battery's name
  const char* profile = nullptr;     // the profile's name
  const char* reason = nullptr;      // done_reason or abort_reason once it ended
  const char* text = nullptr;        // the session's sentence
  std::optional<float> soc;          // 0..1
  std::optional<float> v, i, temp, ah, wh;
  std::optional<int64_t> elapsed_ms, remaining_ms;
};
// {"active":true,"outcome":"running","phase":"cc","phase_name":"constant current",
//  "battery":"Drone pack 1","profile":"Li-ion NMC 4.20 V","reason":null,"text":"...",
//  "soc_pct":48,"v":15.9,"i":2.5,"temp":null,"ah":0.86,"wh":13.4,"elapsed_s":1234,
//  "remaining_s":3100}
// With no session since boot: "active":false and every other value null.
size_t build_charge(const Charge& c, char* out, size_t size);
uint32_t charge_major(const Charge& c);

// ---- <root>/run ------------------------------------------------------------------------------
struct Run {
  bool present = false;  // false: no run since boot; every field is then null
  bool active = false;   // running, finishing or ending (the run owns the output)
  std::optional<uint32_t> id;
  const char* kind = nullptr;     // "program", "power"
  const char* name = nullptr;
  const char* outcome = nullptr;  // "running", "finishing", "ending", "done", "aborted"
  const char* end = nullptr;      // the AutoEnd key once decided
  const char* text = nullptr;
  std::optional<int> step;        // counted from 1, as in messages
  std::optional<int> steps;
  const char* step_kind = nullptr;  // "hold", "ramp", ...
  std::optional<float> target_w;    // constant power
  std::optional<float> v_set, i_set, v, i, p, ah, wh;
  std::optional<int64_t> elapsed_ms;
};
// {"active":true,"id":2718281828,"kind":"program","name":"Burn-in cycle","outcome":"running",
//  "end":null,"text":"...","step":4,"steps":12,"step_kind":"hold","target_w":null,
//  "v_set":12,"i_set":2,"v":11.98,"i":1.2,"p":14.4,"ah":0.12,"wh":1.4,"elapsed_s":123}
size_t build_run(const Run& r, char* out, size_t size);
uint32_t run_major(const Run& r);

// ---- <root>/recording ------------------------------------------------------------------------
// state.recording of the API: null, or the running recording.
struct Recording {
  bool active = false;
  const char* id = nullptr;
  const char* name = nullptr;
  const char* source = nullptr;  // "manual", "charge", "run"
  double elapsed_s = 0;
  uint64_t bytes = 0;
  std::optional<int64_t> left_s;
  float step_s = 0;
};
// null, or {"id":"r12","name":"Bench test","source":"manual","elapsed_s":61.5,"bytes":4096,
// "left_s":23400,"step_s":1}
size_t build_recording(const Recording& r, char* out, size_t size);
uint32_t recording_major(const Recording& r);

// ---- <root>/event ----------------------------------------------------------------------------
// The API's <event>: {"id":17,"t_ms":1000,"utc":null,"level":"warning","name":"...","text":"..."}.
// `utc`: ISO 8601 when the clock is set, else nullptr (null).
size_t build_event(const Event& e, const char* utc, char* out, size_t size);

// ---- When to publish -------------------------------------------------------------------------
struct PublishRule {
  int32_t min_interval_ms;  // a change waits at least this long after the last publish
  int32_t max_interval_ms;  // published again after this long even without a change; 0: never
};
constexpr PublishRule kStateRule{2000, 30000};
constexpr PublishRule kSummaryRule{5000, 0};  // charge, run, recording

// The digest of a payload: its CRC-32 (crc32.h).
uint32_t payload_digest(const char* payload, size_t len);

class PublishTimer {
 public:
  explicit PublishTimer(PublishRule rule) : rule_(rule) {}

  // Is the payload with this digest (and this major digest) due now? Due when nothing was
  // published since reset(), when a major field changed, when the payload changed and
  // min_interval_ms passed, or when max_interval_ms passed. A clock that went back is due.
  bool due(int64_t now_ms, uint32_t digest, uint32_t major) const;
  // The payload was handed to the client.
  void published(int64_t now_ms, uint32_t digest, uint32_t major);
  // After a (re)connect: everything is due at once.
  void reset() { have_ = false; }
  // When to look again (for the task's wait), given the payload as it stands: now when due, else
  // the next moment a rule can make it due without a new change.
  int64_t next_check_ms(int64_t now_ms, uint32_t digest, uint32_t major) const;

 private:
  PublishRule rule_;
  bool have_ = false;
  int64_t last_ms_ = 0;
  uint32_t digest_ = 0;
  uint32_t major_ = 0;
};

}  // namespace rdc::mqtt
