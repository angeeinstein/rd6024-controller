// The controller as a Benchlink device (docs/spec/benchlink.md): its description, its actions, its
// live values and its events, on top of the Benchlink library (D4, used from its own repository).
//
// Portable: no ESP-IDF here. Everything the actions do goes through `Backend`, which the firmware
// implements on the psu service (app/bench_service.cpp) and the PC test on a simulated controller
// (test_bench/). So the description and the answers are checked with Benchlink's own test tool.
//
// Threads: everything here belongs to the one task that calls tick(). Work that may take long or
// that writes the flash is handed to Backend::start() and comes back through done(), called from the
// same task. STOP never waits for any of it.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <optional>
#include <string>
#include <utility>

#include <Benchlink.h>

#include "bench_rules.h"
#include "events.h"
#include "mqtt_payloads.h"

namespace rdc::bench {

// What an action asks of the controller. "Quick": Backend::quick(), a few ms and never a flash
// write. The others: Backend::start().
enum class Op : uint8_t {
  // quick
  set_output, stop_release, protection_reset, protection_set, preset_recall, auto_off_get,
  auto_off_set, auto_off_clear, limits_get, charge_get, charge_stop, run_get, run_stop, info, health,
  presets_get, supply_settings, update_check, update_result, update_install,
  // later
  limits_set, preset_put,
  profiles, batteries, battery_create, battery_update, battery_delete, battery_history,
  charge_check, charge_start,
  programs, program_get, program_create, program_update, program_delete, run_check, run_start, run_results,
  recordings, recording_start, recording_stop, recording_marker, recording_delete, recording_data,
  recording_csv, history_recent, history_long,
};
bool is_quick(Op op);
const char* op_name(Op op);  // for logs and the test

struct Request {
  Op op = Op::info;
  int n = 0;           // the preset, or the minutes of a history
  std::string id;      // the battery, program or recording
  std::string body;    // the JSON body, in the form of docs/spec/api.md
  std::string query;   // "from_s=0&max_points=500" (recording data, CSV)
  std::string by;      // who asked: the AI agent's name, else the person's login; "" when not known
};

// A text that grows (a list, a CSV). Unlike std::string it says when there is no memory instead of
// ending the program: the firmware has no exceptions.
class Text {
 public:
  Text() = default;
  Text(Text&& o) noexcept : p_(std::exchange(o.p_, nullptr)), len_(std::exchange(o.len_, 0)),
                            cap_(std::exchange(o.cap_, 0)) {}
  Text& operator=(Text&& o) noexcept {
    std::swap(p_, o.p_);
    std::swap(len_, o.len_);
    std::swap(cap_, o.cap_);
    return *this;
  }
  Text(const Text&) = delete;
  Text& operator=(const Text&) = delete;
  ~Text() { std::free(p_); }

  bool append(const char* data, size_t len);  // false: no memory (the text stays as it was)
  void adopt(char* malloced);                 // takes over a NUL-terminated text from malloc
  const char* data() const { return p_ != nullptr ? p_ : ""; }
  size_t size() const { return len_; }

 private:
  char* p_ = nullptr;
  size_t len_ = 0, cap_ = 0;
};

struct Answer {
  int status = 200;    // as the REST API answers: 200, or 4xx/5xx with a sentence
  Text json;           // the answer's JSON (also with some refusals: {"error", "check"})
  std::string text;    // the sentence of a refusal, or a sentence to go with a 200
  bool csv = false;    // `json` holds CSV
  std::string file;    // and this is the file's name
};

// The supply as it is now. Nothing known is nullopt, never 0.
struct View {
  mqtt::State state;
  std::optional<float> v_bat;
  std::optional<float> ovp, ocp;      // in force
  // A tripped protection that nobody has reset yet: the supply itself forgets it at the next "output
  // off" (rdc::bench::TripLatch).
  Protection trip = Protection::none;
  bool simulated = false;  // no real supply: a simulation in the controller
  bool charge_active = false;
  bool charge_waiting = false;  // after a restart, a stored charge that may still resume (charge_active too)
  std::optional<float> soc;           // 0..1, of the running charge
  bool run_active = false;
  std::optional<float> run_progress;  // 0..1 of the longest time the running program may take
  std::array<char, 160> doing{};      // the sentence of the running charge or program
};

// The supply's ratings: the ranges in the description. Another supply means another BenchDevice.
struct Ratings {
  std::array<char, 16> model{};  // "RD6024"; "" while not known
  float v_max = 60, i_max = 24, ovp_max = 62, ocp_max = 25.2f;
  bool operator==(const Ratings& o) const {
    return model == o.model && v_max == o.v_max && i_max == o.i_max && ovp_max == o.ovp_max &&
           ocp_max == o.ocp_max;
  }
};

class Backend {
 public:
  virtual ~Backend() = default;
  virtual void view(View& out) = 0;
  virtual void stop(const std::string& by) = 0;  // STOP: at once, never waits, always accepted
  virtual void quick(const Request& r, Answer& a) = 0;
  // Takes the work; its answer comes through BenchDevice::done(ticket). False: another one is still
  // running, or no memory.
  virtual bool start(uint32_t ticket, Request&& r) = 0;
  // Every accepted setting has reached the supply and the state was read after it; with `presets`, the
  // presets and the OVP and OCP in force too.
  virtual bool settled(bool presets) = 0;
  // The same for the settings accepted before `mark` was taken, now or at some moment since (a program
  // that changes its setpoints all the time never leaves a quiet moment to be seen).
  virtual uint32_t settled_mark() = 0;
  virtual bool settled_since(uint32_t mark, bool presets) = 0;
  // Settings that did not reach the supply since the start: it did not take them, or a STOP or Local
  // mode dropped them on the way.
  virtual uint32_t write_failures() = 0;
  virtual bool update_check_done() = 0;
};

struct Identity {
  std::string hub, device_id, key;
  std::string firmware;       // "0.1.9"
  std::string local_url;      // the controller's own page, "http://192.0.2.10"; "" when not known
  uint32_t off_after_s = 0;   // for the description: what happens when the connection is lost
};

// "Benchlink (Claude)", for the controller's events; "Benchlink" when it is not known who asked. Without
// control characters and at most 44 bytes: the name comes from outside.
std::string who(const std::string& by);
// What a request has changed, in a few words, for the controller's event log ("charge started"). nullptr:
// nothing, or the controller's own event says who it was already.
const char* deed(const Request& q);

class BenchDevice {
 public:
  BenchDevice(benchlink::Platform& platform, Backend& backend, const Identity& id, const Ratings& ratings);
  BenchDevice(const BenchDevice&) = delete;
  BenchDevice& operator=(const BenchDevice&) = delete;

  bool begin() { return dev_.begin(); }
  void end() { dev_.end(); }
  // Call every few ms. Blocks only while a connection is made (TLS).
  void tick(int64_t now_ms);
  void done(uint32_t ticket, Answer&& a);
  // The controller got another address.
  void local_url(const std::string& url);
  // One of the controller's events; utc (ISO 8601) or nullptr when the clock is not set.
  void event(const Event& e, const char* utc);

  bool online() const { return dev_.online(); }
  benchlink::Device& device() { return dev_; }

 private:
  using Args = benchlink::Args;
  using Reply = benchlink::Reply;

  enum class Wait : uint8_t { none, work, settle, update, stop, until };
  // What wait_until waits for: an end, or a reading.
  enum class Until : uint8_t { charge_end, program_end, output_off, voltage_v, current_a, power_w, battery_v, temp_probe_c };
  struct Open {
    Wait wait = Wait::none;
    Op op = Op::info;
    uint32_t ticket = 0;
    int64_t until_ms = 0;
    uint32_t failures = 0;
    uint32_t mark = 0;                     // Backend::settled_mark() once the setting was given
    std::string text;                      // a sentence to go with the answer
    std::optional<float> v_set, i_set;     // before new limits: which setpoints were lowered
    std::optional<bool> on;                // what set_output was asked for
    bool off_only = false;                 // and nothing but "off"
    Until until = Until::charge_end;       // wait_until
    WaitRule rule;
    int64_t since_ms = 0;
    bool stopped = false, tripped = false;  // was so when the waiting began
    Reply reply;
  };

  void add_output();
  void add_output_settings();
  void add_limits();
  void add_charging();
  void add_batteries();
  void add_programs();
  void add_program_runs();
  void add_waiting();
  void add_recording();
  void add_recording_data();
  void add_controller();
  void add_channels();

  void refresh(bool now);
  void run(Reply& r, Request&& q);
  void wait_settled(Reply& r, Op op, uint32_t failures, std::string text = "", std::optional<bool> on = {},
                    bool off_only = false);
  void respond(Op op, Reply& r, Answer& a);
  void finish_settled(Open& o, bool in_time);
  void quick(Reply& r, Request& q, Answer& a);
  void shaped(Op op, JsonDocument& d);
  static const char* program_of(Args& a, const JsonDocument& more, std::string& body);
  void start_waiting(Args& a, Reply& r);
  void step_waiting(Open& o, bool first);
  // The time now, also in the middle of a tick: sending a long answer takes seconds, with requests in between.
  int64_t now() const { return now_ms_ + static_cast<uint32_t>(net_.millis() - tick_ms_); }
  void finish_waiting(Open& o, bool reached, std::string text);
  void finish_stop(Open& o, bool in_time);
  void apply_limits();
  Open* open_slot();
  bool blocked(Reply& r, bool switches_on);
  void stop_running(Reply& r, Op op);
  void answer_limits(Reply& r, const Open& o, bool sure);
  std::string for_how_long(int64_t since_ms) const;
  void status_json(JsonObject o) const;
  void channel(const char* name, const char* unit, const char* label, std::function<double(const View&)> get);

  Backend& be_;
  Ratings rat_;
  benchlink::Platform& net_;
  uint32_t tick_ms_ = 0;
  benchlink::JsonMemory mem_;  // big documents go to the external memory
  benchlink::Device dev_;
  std::string local_url_;
  std::optional<Limits> ranges_;  // the limits that the description's ranges follow
  View view_;
  int64_t now_ms_ = 0, viewed_ms_ = -1;
  int64_t stop_since_ms_ = -1, trip_since_ms_ = -1;
  uint32_t next_ticket_ = 1;
  std::array<Open, 4> open_;  // as many as the library keeps
};

}  // namespace rdc::bench
