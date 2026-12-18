// The charge engine: a pure state machine that the control task ticks at 1-2 Hz (PLAN 6.3,
// 6.4). It decides; the firmware writes. Every tick takes a Measurement and returns a
// ChargeCommand: the setpoints the supply should have, the supply's own backstop settings,
// the phase, a plain status sentence and the events of this tick.
//
//   check ──► precharge ──► cc (bulk) ──► cv (absorption) ──► done / float / storage done
//   nickel:   cc (voltage cap) ──► top-off ──► trickle / done
//   stages:   stage 1 ──► stage 2 ──► ... ──► done
//   every phase ──► aborted (output off, reason, sentence)
//
// Rules it keeps:
//  - The supply stays safe on its own: the voltage setpoint is never above the final voltage
//    of the session (cells x V/cell; for lead compensated for the probe temperature; for
//    equalize the equalize voltage). There is no "pushing". The exception is nickel: constant
//    current with a voltage cap does not stop by itself (PLAN 6.3), so it needs the probe for
//    fast charges, and the backstop sets the supply's cut-off temperature, OVP and OCP.
//  - Missing data is never 0: a missing voltage or current holds the session (no decisions, no
//    counting) and aborts it after options.link_timeout_ms.
//  - Every abort condition is checked on its own, every tick, and each has its own sentence.
//  - The termination current is raised to the supply's measurement floor when the profile's is
//    below it; then a timer and a current plateau end the charge, and the status says so.
//
// The firmware's part: pass every command's setpoints through the guard (Source::charger) and
// the write queue; write the backstop before the setpoints when both change; call stop() on
// STOP and abort() when the guard refuses a setpoint; store save() in NVS after phase changes
// and every few minutes; call resume() after a reboot.
//
// No clock is read: now_ms is any monotonic millisecond clock. Not thread-safe.
#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <type_traits>

#include "charge_profile.h"
#include "text_buf.h"
#include "guard.h"      // Setpoints
#include "rd_models.h"  // OutputMode

namespace rdc {

enum class Terminal : uint8_t { battery, output };  // green battery terminal, red output terminal

// Accuracy of a reading: rel x |value| + abs.
struct Accuracy {
  float rel = 0;
  float abs = 0;
  float of(float value) const { return std::fabs(value) * rel + abs; }
};

// What the supply can do and how well it measures (RD6024 defaults, docs/hardware/rd6024.md).
struct SupplyCaps {
  float v_max = 60.0f;  // V; pass min(guard limit, model limit)
  float i_max = 24.0f;  // A; likewise
  std::optional<float> p_available;  // W, the input power budget (D10); none = no budget
  float i_floor = 0.15f;  // A: currents below this are not measured reliably
  float v_step = 0.01f;   // V per register step
  float i_step = 0.01f;   // A per register step
  Accuracy v_acc{0.003f, 0.03f};
  Accuracy i_acc{0.005f, 0.05f};
};

struct ChargeOptions {
  Terminal terminal = Terminal::battery;
  SupplyCaps supply;
  std::optional<float> current_a;  // the user's charge current (default: the profile's C-rate)
  bool storage = false;             // lithium storage mode: charge only to the storage voltage
  bool equalize = false;            // lead: equalize after absorption (profile must allow it)
  std::optional<int64_t> finish_by_ms;  // "finish by": end time on the now_ms clock
  int64_t ir_interval_ms = 10 * 60 * 1000;  // IR step every ...; 0 = only at the start of CC; <0 = never
  int64_t link_timeout_ms = 10000;  // missing measurements abort after this
  int64_t settle_ms = 5000;         // the output must be on this long after the request
  int64_t floor_extra_max_ms = 60 * 60 * 1000;  // longest timer after a raised termination
  int64_t resume_max_gap_ms = 10 * 60 * 1000;   // longest controller outage resume() accepts
  // After the charge: lead floats and nickel trickles (where the profile has it) until stopped.
  // false: the session ends as done instead.
  bool maintain = true;
};

// One reading of the supply, as the poll scheduler's state cache has it. Fields without a value
// were not read (or are stale); they are never taken as 0.
struct Measurement {
  std::optional<float> v;  // battery voltage at the terminals (battery terminal: register 33)
  std::optional<float> i;  // output current
  std::optional<OutputMode> mode;  // CV or CC as the supply reports it
  std::optional<bool> output_on;
  std::optional<float> temp_c;  // the probe on the battery
  std::optional<float> v_set;   // setpoints read back (resume() compares them)
  std::optional<float> i_set;
  bool link_ok = false;             // the supply answers
  bool front_panel_change = false;  // setpoints or output changed without our write
  bool protection_tripped = false;  // OVP/OCP/OTP in the supply
  // Battery terminal: the supply reports battery mode off, so there is no battery voltage. The
  // session holds as for any missing value, but ends with its own reason (battery_removed) and
  // sentence ("the supply left battery mode") instead of link_lost.
  bool battery_mode_off = false;
};

enum class ChargePhase : uint8_t {
  idle,          // no session
  check,         // pre-check passed, waiting for the output to come on
  precharge,     // deeply discharged: small current until the voltage recovers
  cc,            // constant current (lead: bulk; nickel: the main charge)
  cv,            // constant voltage (lead: absorption)
  equalize,      // lead, only when asked and allowed
  float_charge,  // lead: charged, held at the float voltage
  top_off,       // nickel, after a fast charge
  trickle,       // nickel: charged, a small current until stopped
  stage,         // stages: see ChargeStatus::stage_index
  done,
  aborted,
};
// "precharge", "constant current", "bulk", ... (method-dependent names for cc and cv)
const char* phase_name(ChargePhase phase, ChargeMethod method);

enum class ChargeOutcome : uint8_t { none, running, done, aborted };

enum class DoneReason : uint8_t {
  none,
  current,          // the current fell below the end current
  current_floor,    // below the raised end current, then the timer ran out
  current_plateau,  // the current stopped falling (raised end current)
  supply_cutoff,    // the supply's own cut-off switched the output off at the end
  minus_dv,         // nickel: -dV
  zero_dv,          // nickel: the voltage stopped rising
  dtdt,             // nickel: temperature rise
  voltage_cap,      // nickel: the voltage cap was reached
  timer,            // nickel: the slow charge ran its time
  stages,           // the last stage ended
};
enum class AbortReason : uint8_t {
  none,
  stop,               // STOP
  over_voltage,
  over_current,
  over_temperature,
  under_temperature,
  temperature_rise,   // faster than limits.temp_rise_abort_c_per_min
  max_time,
  max_ah,
  battery_removed,
  link_lost,          // measurements missing for link_timeout_ms
  probe_lost,         // the battery has a probe, but no temperature for link_timeout_ms
  front_panel,
  protection,         // the supply's OVP/OCP/OTP
  output_off,         // the output went off without a command
  precharge_timeout,
  resume_refused,
  external,           // abort() by the firmware (e.g. the guard refused a setpoint)
};
const char* done_reason_name(DoneReason r);    // "current", "minus_dv", ... (for the API)
const char* abort_reason_name(AbortReason r);  // "stop", "over_voltage", ...

enum class ChargeEventKind : uint8_t { phase, info, warning, ir, done, aborted };
struct ChargeEvent {
  ChargeEventKind kind = ChargeEventKind::info;
  char text[128] = {};
};

// Settings of the supply that act without the ESP32 (PLAN 6.3, 3). The firmware writes them
// when backstop_changed is true.
struct Backstop {
  // Battery terminal only: the supply's battery cut-off current. nullopt = set the supply's
  // lowest value (float, trickle, nickel, the output terminal).
  std::optional<float> cutoff_current_a;
  std::optional<float> cutoff_temp_c;  // battery terminal only: the profile's max temperature
  float max_power_w = 0;  // the supply's Max Power
  float ovp_v = 0;        // M0 OVP
  float ocp_a = 0;        // M0 OCP
};

struct ChargeCommand {
  Setpoints setpoints;  // v_set, i_set and on: always all three
  bool setpoints_changed = false;
  Backstop backstop;
  bool backstop_changed = false;
  ChargePhase phase = ChargePhase::idle;
  ChargeOutcome outcome = ChargeOutcome::none;
  DoneReason done = DoneReason::none;
  AbortReason abort = AbortReason::none;
  char status[160] = {};
  std::array<ChargeEvent, 4> events{};
  uint8_t event_count = 0;
};

// Plausible numbers of cells in series for a resting voltage (inclusive range). Empty
// (min > max) when no count fits.
struct CellCountRange {
  uint16_t min = 1;
  uint16_t max = 0;
  bool empty() const { return min > max; }
};
CellCountRange plausible_cell_counts(float v, const Profile& p, const SupplyCaps& supply = SupplyCaps{});

struct CheckResult {
  bool ok = false;
  char message[200] = {};  // the refusal, or what will happen
  CellCountRange plausible;  // for the measured voltage
  std::optional<float> soc;  // state of charge from the resting voltage
  ChargePhase first_phase = ChargePhase::idle;
  float i_charge_a = 0;   // the charge current
  float v_final_v = 0;    // the final voltage (lead: at the reference temperature)
  float term_a = 0;       // end current in effect
  bool term_raised = false;
  std::array<std::array<char, 160>, 4> notes{};  // things the user should know
  uint8_t note_count = 0;
};

struct ChargeStatus {
  ChargePhase phase = ChargePhase::idle;
  ChargePhase first_phase = ChargePhase::idle;  // the phase after check (precharge, cc, stage, ...)
  ChargePhase ended_in = ChargePhase::idle;     // once ended: the phase it was in at the end; idle while running
  ChargeOutcome outcome = ChargeOutcome::none;
  DoneReason done = DoneReason::none;
  AbortReason abort = AbortReason::none;
  int64_t elapsed_ms = 0;
  int64_t phase_ms = 0;
  float ah = 0;  // counted by the engine
  float wh = 0;
  std::optional<float> soc;  // estimate 0..1
  std::optional<float> soc_start;
  std::optional<float> ir_ohm;  // last internal resistance
  std::optional<float> ir_uncertainty_ohm;
  uint16_t ir_count = 0;
  std::optional<int64_t> remaining_ms;  // estimate
  float v_final_v = 0;  // in force now (lead: compensated)
  float i_charge_a = 0;
  float term_a = 0;       // end current in effect
  float term_true_a = 0;  // the profile's end current
  bool term_raised = false;
  uint8_t stage_index = 0;
  uint8_t stage_count = 0;
  std::optional<float> temp_c;
  bool charged = false;  // float or trickle reached, or done
  char text[160] = {};
};

// The session as a plain struct the firmware stores (NVS blob) for resume() after a reboot.
// Times are session-elapsed milliseconds, so they survive a restart of now_ms. Unknown floats
// are NaN. A blob with another version or size must not be resumed.
struct SessionState {
  static constexpr uint16_t kVersion = 2;
  uint16_t version = kVersion;
  uint16_t size = 0;  // sizeof(SessionState) when saved
  Battery battery;
  ChargeOptions options;  // finish_by_ms is stored as finish_by_elapsed_ms instead
  char profile_id[kProfileIdSize] = {};
  ChargePhase phase = ChargePhase::idle;
  ChargePhase first_phase = ChargePhase::idle;
  DoneReason nickel_reason = DoneReason::none;
  uint8_t stage = 0;
  bool on = false;
  bool charged = false;
  bool term_raised = false;
  int64_t elapsed_ms = 0;
  int64_t phase_start_ms = 0;
  int64_t finish_by_elapsed_ms = -1;
  int64_t next_ir_ms = -1;
  int64_t floor_reached_ms = -1;
  int64_t floor_extra_ms = 0;
  float ah = 0, wh = 0;
  float soc_start = NAN;
  float i_charge = 0, v_final = 0, term_a = 0, term_true = 0;
  float v_max_session = 0;  // the highest voltage the session may set (equalize, compensation)
  float v_set = 0, i_set = 0;
  float last_v = NAN, last_i = NAN;
  float ir_ohm = NAN, ir_unc = NAN;
  uint16_t ir_count = 0;
  float v_peak = NAN;
};

class Charger {
 public:
  // The pre-check alone (nothing starts): what start() would do, or why it refuses. `rest` is
  // a measurement with the output off.
  CheckResult precheck(int64_t now_ms, const Battery& battery, const Profile& profile,
                       const ChargeOptions& options, const Measurement& rest) const;

  // Pre-check, then start: the next command switches the output on. A refusal leaves the
  // charger idle.
  CheckResult start(int64_t now_ms, const Battery& battery, const Profile& profile,
                    const ChargeOptions& options, const Measurement& rest);

  // One step. Call at 1-2 Hz while active() (and once more after it ends, which is harmless).
  ChargeCommand tick(int64_t now_ms, const Measurement& m);

  // STOP: aborts at once, output off. Always works.
  ChargeCommand stop(int64_t now_ms);
  // The firmware aborts (e.g. the guard refused a setpoint); `text` is the sentence.
  ChargeCommand abort(int64_t now_ms, AbortReason reason, const char* text);

  // The last command again (e.g. after a refused resume: output off).
  const ChargeCommand& last_command() const { return cmd_; }

  bool active() const { return outcome_ == ChargeOutcome::running; }
  ChargePhase phase() const { return phase_; }
  ChargeOutcome outcome() const { return outcome_; }
  const ChargeStatus& status() const { return status_; }
  const Battery& battery() const { return bat_; }
  const Profile& profile() const { return prof_; }
  const ChargeOptions& options() const { return opt_; }

  SessionState save(int64_t now_ms) const;
  // Continues a stored session after a reboot. off_ms: how long the controller was off (from
  // the wall clock; nullopt when unknown). Continues only when the stored session fits the
  // battery and the supply as they are now; otherwise the session is aborted and
  // last_command() switches the output off.
  CheckResult resume(int64_t now_ms, const SessionState& state, const Profile& profile,
                     const Measurement& m, std::optional<int64_t> off_ms);

 private:
  struct Plan;  // charge current, end current, voltages (charger.cpp)
  bool make_plan(int64_t now_ms, const Battery& b, const Profile& p, const ChargeOptions& o,
                 std::optional<float> soc, CheckResult& r, Plan& plan) const;
  void reset();
  void begin(int64_t now_ms, const Battery& b, const Profile& p, const ChargeOptions& o);
  void apply_plan(const Plan& plan);
  int64_t el(int64_t now_ms) const { return now_ms - origin_ms_; }

  void enter(int64_t t, ChargePhase phase);
  static bool session_rules(const Battery& b, const Profile& p, const ChargeOptions& o, TextBuf& msg);
  static bool phase_fits(const Profile& p, const ChargeOptions& o, ChargePhase phase, uint8_t stage);
  bool abort_if_nothing_connected(int64_t t);
  bool in_cv(const Measurement& m) const;
  void finish_done(int64_t t, DoneReason reason, const char* text);
  void finish_abort(int64_t t, AbortReason reason, const char* text);
  void event(ChargeEventKind kind, const char* text);
  bool check_aborts(int64_t t, const Measurement& m);
  void integrate(int64_t t, const Measurement& m);
  void minute_log(int64_t t, const Measurement& m);
  void run_phase(int64_t t, const Measurement& m);
  void run_ir(int64_t t, const Measurement& m);
  void set_targets(int64_t t);
  void update_status(int64_t t, const Measurement* m);
  void build_command();
  void run_nickel_cc(int64_t t, const Measurement& m);
  void nickel_full(int64_t t, DoneReason reason);
  void nickel_after_full(int64_t t, bool direct);
  float lead_comp_cell(float v_ref_cell) const;
  float i_c(float c) const { return c * bat_.capacity_ah; }
  bool charging_part() const;
  std::optional<float> tau_ms_cv() const;
  std::optional<float> minute_v(size_t ago) const;
  std::optional<float> minute_i(size_t ago) const;
  std::optional<float> minute_t(size_t ago) const;
  size_t minutes_in_phase() const;

  // configuration
  Battery bat_;
  Profile prof_;
  ChargeOptions opt_;
  int64_t origin_ms_ = 0;
  int64_t finish_by_el_ = -1;
  ChargePhase first_phase_ = ChargePhase::idle;
  float i_charge_ = 0;
  float i_limit_ = 0;  // the highest current any phase may use
  float v_final_ = 0;  // pack, at the reference temperature
  float term_true_ = 0;
  float term_a_ = 0;
  bool term_raised_ = false;
  float v_abort_ = 0;
  float ah_limit_ = 0;
  int64_t time_limit_ms_ = 0;
  bool nickel_slow_ = false;
  bool minus_dv_usable_ = false;
  float v_max_session_ = 0;
  Backstop backstop_;

  // state
  ChargePhase phase_ = ChargePhase::idle;
  ChargeOutcome outcome_ = ChargeOutcome::none;
  DoneReason done_ = DoneReason::none;
  AbortReason abort_ = AbortReason::none;
  ChargePhase ended_in_ = ChargePhase::idle;
  uint8_t stage_ = 0;
  int64_t phase_start_ = 0;
  int64_t last_t_ = 0;
  bool on_ = false;
  bool output_seen_on_ = false;
  bool charged_ = false;
  float v_set_ = 0, i_set_ = 0;
  float i_set_prev_ = 0;
  int64_t i_set_changed_ = -1000000;
  bool setpoints_dirty_ = true;
  bool backstop_dirty_ = true;
  // last valid sample
  bool have_last_ = false;
  float last_v_ = NAN, last_i_ = NAN;
  int64_t last_sample_t_ = 0;
  bool last_on_ = false;
  bool last_cv_ = false;  // the last sample was in CV
  ChargePhase last_phase_ = ChargePhase::idle;
  float last_v_set_ = 0, last_i_set_ = 0;
  int64_t missing_since_ = -1;
  int64_t temp_missing_since_ = -1;
  std::optional<float> temp_c_;
  // counting
  float ah_ = 0, wh_ = 0;
  std::optional<float> soc_start_;
  // filters
  bool filt_init_ = false;
  bool v_filt_init_ = false;  // the voltage filter starts after the voltage has settled
  float i_filt_ = 0, v_filt_ = 0;
  int cv_ticks_ = 0;
  int64_t cv_since_ = -1;  // in the cv phase: in CV without a break since then
  float v_peak_ = NAN;
  int64_t cap_since_ = -1;
  int64_t floor_reached_ = -1;
  int64_t floor_extra_ms_ = 0;
  bool float_cc_warned_ = false;
  DoneReason nickel_reason_ = DoneReason::none;
  int64_t float_cc_since_ = -1;
  // IR
  int64_t next_ir_ = -1;
  bool ir_low_ = false;
  int64_t ir_recover_until_ = -1;  // the voltage settles after the step until then
  int64_t ir_t0_ = 0;
  float ir_v1_ = 0, ir_i1_ = 0;
  std::optional<float> ir_ohm_, ir_unc_;
  std::optional<float> ir_reported_;  // the last value sent as an event
  bool ir_failed_reported_ = false;
  uint16_t ir_count_ = 0;
  // minute log (averages of complete minutes, newest at head)
  static constexpr size_t kMinutes = 64;
  struct MinuteAvg {
    float v = NAN, i = NAN, t = NAN;
    ChargePhase phase = ChargePhase::idle;
    uint8_t stage = 0;
  };
  std::array<MinuteAvg, kMinutes> minutes_{};
  size_t minute_count_ = 0;
  size_t minute_head_ = 0;
  int64_t minute_index_ = -1;
  double sum_v_ = 0, sum_i_ = 0, sum_t_ = 0;
  int n_vi_ = 0, n_t_ = 0;
  bool minute_mixed_ = true;  // the minute being summed saw a phase change

  ChargeStatus status_;
  ChargeCommand cmd_;
  std::array<ChargeEvent, 4> pending_{};  // events since the last command
  uint8_t pending_count_ = 0;
};

static_assert(std::is_trivially_copyable<SessionState>::value, "SessionState is stored as a blob");

}  // namespace rdc
