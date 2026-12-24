// What the automation engines share (docs/spec/automation.md): the program runner (sequencer.h),
// the constant-power regulator (regulator.h) and the auto-off watcher (auto_off.h).
//
//  - AutoReading: one look at the supply, built from the state cache (make_auto_reading()). A
//    value that is stale or was never read stays empty: missing data is never 0.
//  - Condition and ConditionWatch: "the current below 0.05 A for 30 s", "the supply in constant
//    current". Missing data never makes a condition true.
//  - EnergyCounter: Ah and Wh with the charger's rule (trapezoids up to 3 s apart, the higher of
//    the two samples up to 10 s, nothing across longer gaps, which are added up instead).
//  - AutoWatch: the checks every engine that owns the output makes on every tick (front panel,
//    the supply's protection, missing readings, the output off without a command, abort_if, the
//    maximum duration), each with its own sentence.
//  - AutoCommand, AutoStatus, AutoEnd: what an engine returns and reports.
//
// Pure: no clock reads, no heap, no I/O. Not thread-safe.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "charge_link.h"  // LinkSnapshot, Freshness, kProbeMinC/kProbeMaxC
#include "guard.h"        // Setpoints
#include "rd_models.h"    // OutputMode
#include "text_buf.h"

namespace rdc {

// ---- the numbers (docs/spec/automation.md, "The numbers") ------------------------------------

// V, I or the output state missing this long stops an engine that owns the output (link_lost).
// The scheduler calls the link "lost" after 5 s too; a charge waits 10 s because it changes its
// setpoints slowly, a program may change them several times a second.
constexpr int64_t kAutoMissingMs = 5000;
// A temperature that an abort_if condition needs, missing this long, stops the engine
// (probe_lost). With short reads temperatures come only every 1-2 s.
constexpr int64_t kAutoTempMissingMs = 10000;
// A temperature reading is used up to this age (the battery and temperature groups are read in
// rotation, or the battery group at 1 Hz in fast mode).
constexpr int64_t kAutoTempMaxAgeMs = 5000;
// At most one setpoint write every 500 ms (2 per second): the stock firmware answers fewer than
// 10 requests per second, and the readings need most of them.
constexpr int64_t kAutoWriteGapMs = 500;
// A program on a supply that answers wide reads without errors (LinkSnapshot::fast_bus) writes sooner:
// as soon as the read-back confirmed the last write, so writes and status reads take turns. A write
// takes about 143 ms and a read 105 ms, so that is about 4 writes and 4 readings a second. The wide
// read brings the temperatures along, and the slow groups keep their turn, so nothing gets stale.
// Constant power keeps kAutoWriteGapMs: its steps are tuned to it.
constexpr int64_t kAutoWriteGapFastMs = 200;
// Samples further apart than this: Ah/Wh count the higher of the two instead of the trapezoid, and
// a condition's "for" time starts again.
constexpr int64_t kAutoGapMs = 3000;
// Samples further apart than this: nothing is counted across the gap (it is added to missed_ms).
constexpr int64_t kAutoGapMaxMs = 10000;

// ---- one look at the supply --------------------------------------------------------------------

struct AutoReading {
  int64_t now_ms = 0;
  bool link_ok = false;
  bool new_status = false;   // a status read arrived since the last tick: samples count it once
  bool settled = false;      // no write is outstanding: the setpoints read are the ones commanded
  bool front_panel = false;  // a setpoint or the output was changed at the supply itself
  std::optional<float> v, i, p;  // output voltage, current, and v x i
  std::optional<OutputMode> mode;  // the CV/CC flag when the measurement backs it (confirmed_mode)
  std::optional<bool> output_on;
  std::optional<float> v_set, i_set;
  std::optional<float> temp_c;      // the probe (registers 34/35), within kProbeMinC..kProbeMaxC
  std::optional<float> temp_int_c;  // the supply's internal temperature (registers 4/5)
  bool protection_tripped = false;   // the status block reports OVP, OCP or another protection
  // When each value was read (the read's send time; nullopt: unknown, now_ms is used). A cached
  // value seen again is the same sample: conditions judge gaps and "for" times by these.
  std::optional<int64_t> status_ms, temp_ms, temp_int_ms;
};

// The same reading on an engine's own clock (times minus `origin`): now_ms and every read time
// together, so conditions never compare times on two clocks.
AutoReading shifted_reading(const AutoReading& r, int64_t origin);

// The supply's CV/CC flag, kept only when the measurement backs it: CC only with the current
// measured at least the current limit less the slack below, CV only with the voltage at least the
// voltage set less it. Otherwise nullopt (no mode, which never makes a condition true). The RD6024
// (firmware 1.40) reports CC at 0 V with nothing connected and 0.000 A flowing; trusted alone, that
// ended a voltage sweep at its first point and would hold the constant-power regulator at 0 V.
// The slack is the larger of 10 % of the setpoint and 0.02 A / 0.05 V, but at most half the
// setpoint: wide enough for the supply's own reading error at small setpoints, far too narrow for
// a flag with almost nothing flowing, also at a 0.01-0.02 A LED compliance.
constexpr float kModeConfirmShortfall = 0.10f;
constexpr float kModeConfirmMaxShortfall = 0.50f;
constexpr float kModeConfirmMinA = 0.02f;
constexpr float kModeConfirmMinV = 0.05f;
std::optional<OutputMode> confirmed_mode(std::optional<OutputMode> flag, std::optional<float> v,
                                         std::optional<float> i, std::optional<float> v_set,
                                         std::optional<float> i_set);

// From the state cache: the status block when it is at most f.status_max_age_ms old (and the link
// is ok), the probe from the battery group and the internal temperature from the temperature group
// when at most kAutoTempMaxAgeMs old. Anything else stays empty.
AutoReading make_auto_reading(const LinkSnapshot& snap, bool status_read, bool settled,
                              const Freshness& f = Freshness());

// ---- conditions ---------------------------------------------------------------------------------

enum class Quantity : uint8_t { v, i, p, temp, temp_int, ah, wh, mode };
const char* quantity_key(Quantity q);  // "v", "i", "p", "temp", "temp_int", "ah", "wh", "mode"
std::optional<Quantity> quantity_from_key(const char* key);
// True for the temperatures (they come from the slow groups).
inline bool is_temperature(Quantity q) { return q == Quantity::temp || q == Quantity::temp_int; }

struct Condition {
  Quantity what = Quantity::v;
  bool above = true;   // above `value`, else below (not used for mode)
  float value = 0;
  OutputMode mode = OutputMode::cc;  // what == mode: the supply reports this mode (with the output on)
  int64_t for_ms = 0;  // it must hold this long without a break
};

// "the current above 0.05 A", "the supply in constant current" (+ " for 2 s").
void describe_condition(const Condition& c, TextBuf& out);
// The value of `q` in this reading: v, i, p, temperatures (when fresh), ah and wh (always: the
// counters). Mode has no number (nullopt).
std::optional<float> quantity_value(Quantity q, const AutoReading& r, float ah, float wh);
// "0.031 A", "61 °C", "4.012 Ah": a value with its unit.
void describe_value(Quantity q, float value, TextBuf& out);

// One condition over time.
class ConditionWatch {
 public:
  void reset() { *this = ConditionWatch(); }
  // True when the condition holds now and has held for its for_ms. Missing data never makes it
  // true; a gap of more than kAutoGapMs without the value starts the "for" time again. A mode
  // condition is false while the output is off.
  bool update(const Condition& c, const AutoReading& r, float ah, float wh);
  // How long the value has been missing: 0 while it is there, else the time since it was last
  // there (or since the first update when it never was).
  int64_t missing_ms(int64_t now_ms) const;
  // The last value seen (for the sentence).
  std::optional<float> last() const { return last_; }

 private:
  int64_t since_ = -1;     // true without a break since
  int64_t seen_ms_ = -1;   // the value was last there at
  int64_t first_ms_ = -1;  // the first update (missing_ms before any value)
  bool present_ = false;   // the value was there at the last update
  std::optional<float> last_;
};

// ---- Ah and Wh ----------------------------------------------------------------------------------

class EnergyCounter {
 public:
  void reset() { *this = EnergyCounter(); }
  // A sample with the output on (v, i known) or off (on = false: nothing flows, nothing is
  // counted up to it). Up to kAutoGapMs from the last one: the trapezoid. Up to kAutoGapMaxMs: the
  // higher of the two (the count errs high, so a limit fires early rather than late). Further
  // apart: nothing, and the time goes to missed_ms().
  void sample(int64_t t_ms, bool on, float v, float i);
  float ah() const { return static_cast<float>(ah_); }
  float wh() const { return static_cast<float>(wh_); }
  int64_t missed_ms() const { return missed_ms_; }

 private:
  bool have_ = false;
  bool last_on_ = false;
  int64_t last_t_ = 0;
  float last_v_ = 0, last_i_ = 0;
  double ah_ = 0, wh_ = 0;
  int64_t missed_ms_ = 0;
};

// ---- ends, commands, status ---------------------------------------------------------------------

enum class AutoKind : uint8_t { none, program, power };
const char* auto_kind_key(AutoKind k);  // "none", "program", "constant_power"

enum class AutoOutcome : uint8_t { none, running, done, aborted };
const char* auto_outcome_key(AutoOutcome o);  // "none", "running", "done", "aborted"

enum class AutoEnd : uint8_t {
  none,
  finished,         // done: every step ran (the regulator: its duration ran out)
  stop_condition,   // done: a stop_if condition (a sweep's compliance)
  stop,             // STOP, or "output off" from the person
  abort_condition,  // an abort_if condition
  wait_timeout,     // a wait_until ran out and its on_timeout is "abort"
  max_duration,     // the program ran for its max_duration_s
  link_lost,        // V, I or the output state missing for kAutoMissingMs
  probe_lost,       // a temperature an abort_if needs, missing for kAutoTempMissingMs
  front_panel,      // a setpoint or the output changed at the supply itself
  output_off,       // the output went off without a command
  protection,       // the supply's own OVP/OCP/OTP
  external,         // the session: a write failed or was refused, a read-back mismatch, lowered limits
  reboot,           // it was running when the controller restarted (never resumed)
  no_load,          // constant power: below the measurement floor at the ceiling for 10 s
};
const char* auto_end_key(AutoEnd e);  // "finished", "stop_condition", "stop", ...
bool auto_end_is_done(AutoEnd e);     // finished, stop_condition

// step: a measure row or the start of a repeat pass (the session forwards these as program_step,
// at most one every AutomationSession::kStepEventGapMs, so a long run cannot flood the event ring).
enum class AutoEventKind : uint8_t { info, warning, done, aborted, step };
struct AutoEvent {
  AutoEventKind kind = AutoEventKind::info;
  char text[160] = {};
};

struct AutoCommand {
  Setpoints setpoints;  // every known field: v_set, i_set (once set) and on
  bool setpoints_changed = false;
  AutoOutcome outcome = AutoOutcome::none;
  AutoEnd end = AutoEnd::none;
  bool end_off = true;  // at the end: the output off (false: "end": "hold", left as it is)
  std::array<AutoEvent, 4> events{};
  uint8_t event_count = 0;
};

// For the API (GET /api/program): what runs and where it is.
constexpr int kMaxRepeatDepth = 4;
struct AutoStatus {
  AutoKind kind = AutoKind::none;
  AutoOutcome outcome = AutoOutcome::none;
  AutoEnd end = AutoEnd::none;
  int64_t elapsed_ms = 0;
  // program
  uint16_t step = 0;        // index into the flat step list (the step running, or where it ended)
  uint16_t step_count = 0;
  uint8_t depth = 0;        // repeats open
  std::array<uint16_t, kMaxRepeatDepth> pass{};   // pass[k] of times[k], 1-based, outermost first
  std::array<uint16_t, kMaxRepeatDepth> times{};
  uint16_t rows = 0;
  // regulator
  float target_w = 0;
  std::optional<float> p_w;  // the last power measured
  // both
  std::optional<float> v_cmd, i_cmd;  // the setpoints commanded
  bool on_cmd = false;
  float ah = 0, wh = 0;    // counted since the start (output on)
  int64_t missed_ms = 0;   // time without readings that Ah and Wh could not count
  char text[160] = {};     // a plain sentence: what happens now, or how it ended
};

// ---- the checks every owning engine makes --------------------------------------------------------

constexpr size_t kMaxConditions = 8;

struct ConditionList {
  std::array<Condition, kMaxConditions> list{};
  uint8_t count = 0;
};

class AutoWatch {
 public:
  // max_duration_ms: 0 = none. `what`: "the program", "constant power" (for the sentences).
  void begin(int64_t now_ms, const ConditionList& abort_if, int64_t max_duration_ms, const char* what);
  // In this order: front panel, the supply's protection, readings missing (kAutoMissingMs), the
  // output off without a command (commanded on, settled, a fresh reading shows it off), each
  // abort_if condition, a temperature an abort_if needs missing (kAutoTempMissingMs), the maximum
  // duration. Returns the end and writes its sentence into `text`; AutoEnd::none to go on.
  // commanded_on: the output state the engine last commanded (nullopt before its first write).
  AutoEnd check(const AutoReading& r, std::optional<bool> commanded_on, float ah, float wh, char* text, size_t len);
  int64_t started_ms() const { return t0_; }

 private:
  ConditionList abort_if_;
  std::array<ConditionWatch, kMaxConditions> watch_{};
  int64_t t0_ = 0;
  int64_t max_ms_ = 0;
  int64_t missing_since_ = -1;
  const char* what_ = "the program";
};

}  // namespace rdc
