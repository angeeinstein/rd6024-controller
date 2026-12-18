// A charge session from start to the confirmed end: the engine (charger.h) plus everything the
// firmware does around it, so that it is tested on the PC (test_host/test_charge_session.cpp).
//
//   idle ──start()──► running ──(done, abort, STOP, a failed write)──► ending ──(off read back)──► idle
//   stored() at boot ──► resume_pending ──► running, or (refused) ──► ending / idle
//
//  - The supply side is a ChargePort: the psu service in the firmware, the simulated supply in the
//    tests. All calls come from one task (the firmware: under the service mutex).
//  - running: poll() ticks the engine at 1 Hz (right after a status read, at the latest 1.25 s
//    after the last tick). Each command: events, the backstop (M0 OVP/OCP; the rest is
//    not_set), then the setpoints through the guard (ChargePort::set_setpoints). A refused or
//    failed write aborts the session (AbortReason::external). Once no write is outstanding, the
//    setpoints read back must be the commanded ones (within 1.5 register steps), else the session
//    aborts: a lost write never leaves the supply at a setpoint the charger did not mean.
//  - STOP (the output no longer owned by the charger) ends the session at the next poll.
//  - ending: the "output off" goes out as a STOP write of the scheduler (retried until the supply
//    confirms it; STOP itself is not latched). The output stays owned by the charger and the
//    stored session (now saved as ended, so a reboot refuses it) stays until a status read sent
//    after the confirmation shows the output off. Then: ownership released, battery fast mode
//    off, NVS erased, M0 OVP/OCP put back. If that does not come within kEndConfirmMs, an alarm
//    says so and the session is released all the same (the STOP write keeps being sent).
//  - ending, more: an "off" that the supply confirmed but that a later status read shows on again
//    (someone switched it on at the supply) is sent again; abort() in ending sends it again too.
//    STOP from the person (the output no longer owned by the charger) completes the ending as soon
//    as the STOP write is confirmed: from then on STOP is in charge. If the off is not read back
//    within kEndConfirmMs, STOP is latched (the output is never left on unwatched), an alarm says
//    so, and the stored session stays until a status read shows the output off.
//  - NVS: saved before the first "on"; the first command waits until the save is committed (at
//    most kCommitWaitMs, then a warning: this charge cannot resume after a reboot). Then on every
//    phase change and every 5 minutes.
//
// Pure: no clock reads, no heap, no I/O of its own. Not thread-safe.
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <type_traits>

#include "charge_link.h"
#include "charger.h"
#include "events.h"
#include "guard.h"

namespace rdc {

// The options of a request as the person chose them (echoed in <charge>.options).
struct RequestEcho {
  Terminal terminal = Terminal::battery;
  std::optional<float> current_a;
  int64_t finish_by_unix_ms = 0;  // 0 = none
  bool storage = false;
  bool equalize = false;
  bool maintain = true;
};

// What the firmware stores next to the SessionState (NVS blob "meta"). Trivially copyable,
// versioned; a blob of another version or size is not resumed.
struct SessionMeta {
  static constexpr uint16_t kVersion = 1;
  uint16_t version = kVersion;
  uint16_t size = sizeof(SessionMeta);
  int64_t saved_unix_ms = 0;  // wall time of the save; 0 = the clock was not set
  char battery_id[12] = "";   // "" = a battery given inline (no library)
  char battery_name[128] = "";
  uint8_t terminal = 0;       // Terminal
  uint8_t storage = 0, equalize = 0, maintain = 1;
  float current_a = NAN;      // NaN = the profile's C-rate
  int64_t finish_by_unix_ms = 0;
  float prev_ovp = NAN;       // M0 OVP/OCP before the session; NaN = not known
  float prev_ocp = NAN;
  SessionTracker tracker;

  RequestEcho echo() const;
  void set_echo(const RequestEcho& e);
};
static_assert(std::is_trivially_copyable<SessionMeta>::value, "SessionMeta is stored as a blob");

// The supply side, as the session needs it.
class ChargePort {
 public:
  virtual ~ChargePort() = default;
  // The setpoints in effect: the last read, overlaid with accepted writes not read back yet.
  virtual Setpoints current() = 0;
  // Register steps of the model (V, A).
  virtual float v_step() = 0;
  virtual float i_step() = 0;
  // Writes accepted but not yet confirmed by a status read (queued, on the wire, or waiting for
  // the read-back).
  virtual bool writes_outstanding() = 0;
  // The guard (Source::charger), then the write queue. 200, or the status with a sentence in why.
  virtual int set_setpoints(const Setpoints& sp, char* why, size_t len) = 0;
  // M0 OVP/OCP (registers 82/83), checked against `against`. 200, or the status with a sentence.
  virtual int set_protection(std::optional<float> ovp, std::optional<float> ocp, const Setpoints& against, char* why,
                             size_t len) = 0;
  virtual bool model_known() = 0;
  virtual float ovp_ceiling() = 0;
  virtual float ocp_ceiling() = 0;
  // Output off as the scheduler's STOP write: ahead of everything, retried until the supply
  // confirms it, without latching STOP in the guard.
  virtual void stop_write() = 0;
  virtual bool stop_write_pending() = 0;
  // STOP as the STOP button gives it: latched in the guard (the output goes back to manual), sent
  // ahead of everything. For an end whose "off" the supply never confirmed.
  virtual void latch_stop() = 0;
  // The output goes back to manual (if the charger still owns it).
  virtual void release_output() = 0;
  virtual void battery_fast(bool on) = 0;
  virtual void event(EventLevel level, const char* name, const char* text) = 0;
  virtual void save(const SessionState& state, const SessionMeta& meta) = 0;
  // The newest save() is in NVS (the firmware writes it in a worker).
  virtual bool save_committed() = 0;
  virtual void erase() = 0;
  // A summary for the history of the battery `battery_id` ("" = none).
  virtual void history(const char* battery_id, const SessionSummary& summary) = 0;
  virtual int64_t unix_ms() = 0;  // the wall clock; 0 = not set
};

// Who the session is for (start()).
struct SessionIdentity {
  char battery_id[12] = "";
  char battery_name[128] = "";
  RequestEcho echo;
  std::optional<float> prev_ovp;  // M0 before the session (to put back at its end)
  std::optional<float> prev_ocp;
};

class ChargeSession {
 public:
  enum class Mode : uint8_t { idle, running, ending, resume_pending };

  static constexpr int64_t kTickMs = 1000;
  static constexpr int64_t kTickLateMs = 1250;      // tick without a status read after this
  static constexpr int64_t kSaveMs = 5 * 60 * 1000;
  static constexpr int64_t kEndConfirmMs = 30000;   // the off must be read back within this
  static constexpr int64_t kResumePollMs = 500;
  static constexpr int64_t kCommitWaitMs = 2000;    // the first "on" waits this long for the NVS commit

  CheckResult precheck(int64_t now_ms, const Battery& b, const Profile& p, const ChargeOptions& o,
                       const Measurement& rest) const {
    return ch_.precheck(now_ms, b, p, o, rest);
  }
  // Starts (Charger::start). On success: saved, battery fast mode on, the first command applied.
  // The caller has taken the output for the charger (guard) and gives it back on a refusal.
  CheckResult start(ChargePort& port, int64_t now_ms, const Battery& b, const Profile& p, const ChargeOptions& o,
                    const Measurement& rest, const SessionIdentity& id);

  // At boot: a stored session. `state`/`meta` null, or `invalid_text` set: a session existed but
  // cannot be resumed (another format, no memory, ...): it is refused at the first poll. The
  // caller has taken the output for the charger.
  void stored(const SessionState* state, const SessionMeta* meta, const char* invalid_text);

  // Every loop of the psu task. `owner_is_charger`: the guard still gives the output to the
  // charger (STOP takes it). `status_read`: a status read just arrived. snap.front_panel_change is
  // kept until the next tick: the caller clears its own flag after every poll.
  void poll(ChargePort& port, const LinkSnapshot& snap, bool owner_is_charger, bool status_read);

  // A write to the supply failed or was cancelled while the session runs.
  void write_failed(ChargePort& port, int64_t now_ms);
  // Ends a running session (or a resume still waiting) with the output off: the stop button,
  // "output off" from the web, changed limits.
  void abort(ChargePort& port, int64_t now_ms, AbortReason reason, const char* text);

  Mode mode() const { return mode_; }
  // The charger owns the output: running, ending, or a resume waiting.
  bool owns_output() const { return mode_ != Mode::idle; }
  bool running() const { return mode_ == Mode::running; }
  // A session ran since boot (GET /api/charge shows the last one).
  bool any() const { return any_; }
  // The battery `id` is charging, its session ends, or waits to resume.
  bool busy_battery(const char* id) const;

  const Charger& charger() const { return ch_; }
  const SessionMeta& meta() const { return meta_; }
  int64_t start_unix_ms() const { return start_unix_ms_; }
  std::optional<float> last_v() const { return mode_ == Mode::running ? last_v_ : std::nullopt; }
  std::optional<float> last_i() const { return mode_ == Mode::running ? last_i_ : std::nullopt; }
  bool have_backstop() const { return have_backstop_; }
  const Backstop& backstop() const { return backstop_; }
  uint8_t not_set() const { return not_set_; }

 private:
  enum class Call : uint8_t { start, tick, resume, stop };
  void apply(ChargePort& port, const ChargeCommand& c, Call call, int64_t now, int depth = 0);
  void events(ChargePort& port, const ChargeCommand& c, Call call);
  void save(ChargePort& port, int64_t now);
  void end(ChargePort& port, int64_t now);
  void begin_ending(ChargePort& port, int64_t now);
  void resend_off(ChargePort& port);
  void release(ChargePort& port);
  void refuse(ChargePort& port, int64_t now, const char* text, bool switch_off);
  void resume_step(ChargePort& port, const LinkSnapshot& snap);
  void restore_protection(ChargePort& port);
  void poll_ending(ChargePort& port, const LinkSnapshot& snap, bool owner_is_charger);
  void poll_erase(ChargePort& port, const LinkSnapshot& snap);
  bool verify_setpoints(ChargePort& port, const Measurement& m, int64_t now);
  Terminal terminal() const;

  Charger ch_;
  Mode mode_ = Mode::idle;
  bool any_ = false;
  SessionMeta meta_;
  int64_t start_unix_ms_ = 0;
  int64_t last_tick_ms_ = -1;
  int64_t last_save_ms_ = 0;
  ChargePhase saved_phase_ = ChargePhase::idle;
  uint8_t saved_stage_ = 0;
  std::optional<float> last_v_, last_i_;
  bool panel_latch_ = false;
  Backstop backstop_;
  bool have_backstop_ = false;
  uint8_t not_set_ = 0;
  bool wrote_protection_ = false;
  bool restore_pending_ = false;  // M0 to put back once the model is known
  float restore_ovp_ = NAN, restore_ocp_ = NAN;
  // The setpoints the charger commanded and that were accepted (compared with the read-back).
  bool have_commanded_ = false;
  float commanded_v_ = 0, commanded_i_ = 0;
  // ending
  int64_t ending_since_ = 0;
  int64_t stop_done_ms_ = -1;
  // After an unconfirmed end: the stored session is erased once a status read shows the output off.
  bool erase_pending_ = false;
  int64_t erase_stop_done_ms_ = -1;
  // start: the first command waits for the NVS commit
  bool await_commit_ = false;
  int64_t await_since_ = 0;
  // resume
  SessionState saved_;
  bool have_saved_ = false;
  bool have_meta_ = false;
  char invalid_[160] = {};
  int64_t resume_poll_ms_ = -kResumePollMs;
};

}  // namespace rdc
