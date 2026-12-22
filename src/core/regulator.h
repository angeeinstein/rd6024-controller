// Constant power (docs/spec/automation.md, "Constant power"): holds P = V x I at a target by
// adjusting V (or I, the user's choice), at most 2 writes per second, within the guard's limits.
//
//   V mode: I set = i_max (the current limit, fixed); V set moves between one register step and
//           v_max. For heaters, lamps, resistive loads.
//   I mode: V set = v_max (the voltage limit, fixed); I set moves between one register step and
//           i_max. For loads that are driven by current (Peltier elements, LEDs).
//
// The loop runs on a fresh status read taken after the last write was confirmed (settled), when
// the write budget allows a write. The power P is measured; x (the adjusted setpoint) is changed
// by a factor of (P_target / P)^(0.6 / n) and rounded to the register step, never above the
// ceiling rounded DOWN to the grid (the fixed setpoint likewise). n = dln P / dln x is how steeply
// the load's power follows x: 2 for a resistor (60 % of the error's logarithm per step); V mode
// assumes 2 (a lamp is lower, a Peltier element up to about 2.4, both stable); I mode learns n
// from each settled response (1.5 .. 8, starting at 6), because a lamp driven by current has n
// near 6 once its filament has warmed.
//  - Within the tolerance (1 %, or what 1.25 register steps change, n x 1.25 x step / x) nothing
//    is written: no hunting between two steps.
//  - Up: at most x 1.25 per step (I mode x 1.15), and only once the power has settled after the
//    last write (it moves less than 2 % between readings, 0.5 % in I mode), or, while it still
//    rises more slowly each reading, from where that rise is going (extrapolated). Never up while
//    P is at or above the target.
//  - Down: at once. More than 10 % above the target (a load that came back after an open circuit):
//    one step to where a resistor would be at the target, from the value the load actually sees
//    (the output voltage in CC); else the normal gain, at most / 1.25.
//  - The measurement floor (SupplyCaps::i_floor, 0.15 A) with a band: below it (and until the
//    current is back above it, once it fell below 0.8 x the floor) x is raised by x 1.25 (at least
//    10 register steps) but never past where a resistor would reach the target; holding there is
//    "approximate". Below the floor at the ceiling (or with the other limit holding the output)
//    for 10 s: the run ends (no_load).
//  - Anti-windup: in V mode with the supply in CC (the current limit holds the output), or in I
//    mode in CV, x is not raised further; the status says which limit holds it.
//  - The checks every owning engine makes (AutoWatch), and the end after duration_ms (done).
//
// If the controller stops, the supply holds the last V and I set: the power is then at most
// v_max x i_max (checked against the guard's power cap at the start), and on a resistive load it
// stays at the target.
//
// No clock is read. Not thread-safe.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

#include "automation.h"
#include "charger.h"  // SupplyCaps

namespace rdc {

constexpr size_t kRegulatorNameSize = 64;

struct RegulatorConfig {
  char name[kRegulatorNameSize] = {};  // "" = "Constant power <target> W"
  float target_w = 0;
  bool adjust_i = false;  // false: adjust V (I set = i_max); true: adjust I (V set = v_max)
  float v_max = 0;        // V mode: the highest V set; I mode: the V set
  float i_max = 0;        // V mode: the I set; I mode: the highest I set
  std::optional<float> start;  // the first value of the adjusted quantity (default 0.5 V or 0.1 A)
  int64_t duration_ms = 0;     // then done, output off; 0 = until stopped
  float tolerance = 0.01f;     // relative: no write while |P - target| is within this
  ConditionList abort_if;
};

// Checks a configuration against the supply. Returns true, or false with a sentence in why:
// target above 0 and reachable (at most v_max x i_max); v_max, i_max above 0 and within the
// supply's limits; v_max x i_max within the power cap (what the supply may deliver if the
// controller stops); start within (0, max]; duration 0 or 1 s .. 30 days; tolerance 0.1..20 %;
// conditions in range.
bool validate_regulator(const RegulatorConfig& c, const SupplyCaps& caps, char* why, size_t len);

class Regulator {
 public:
  static constexpr float kGain = 0.6f;       // of the error's logarithm removed per step (x n)
  static constexpr float kMaxStep = 1.25f;   // largest step of x up (V mode, and the search) or down
  static constexpr float kMaxStepI = 1.15f;  // largest step of x up in I mode
  static constexpr float kSettleBand = 0.02f;  // P moving more than this between readings: no step up
  static constexpr float kSettleBandI = 0.005f;  // the same in I mode (a lamp's n there is up to 6)
  static constexpr float kStartNI = 6.0f;    // I mode: n assumed before it is measured
  static constexpr float kMinN = 1.5f, kMaxN = 8.0f;  // the range n is learned in (I mode)
  // Readings closer together than this are left out: "moving" and the extrapolation compare two
  // neighbouring readings, so their distance must stay about what the bands were made for (5 Hz).
  static constexpr int64_t kMinReadingGapMs = 180;
  // I mode needs longer: a hot lamp's power follows I so steeply that one step of the current reading
  // hides a slow rise. Over 80 simulated runs (time constants 0.4 to 4 s, 8 to 18 W, reads at different
  // moments) the power went at most 4.1 % above the target with 500 ms, 6.4 % with 300 ms.
  static constexpr int64_t kMinReadingGapIMs = 500;
  static constexpr float kFarAbove = 1.1f;     // more than this times the target: used at once
  static constexpr float kReadingMs = 200.0f;  // the distance the settling bands are given for
  static constexpr int64_t kNoLoadMs = 10000;  // below the floor at the ceiling this long: no_load

  // `c` must pass validate_regulator().
  void start(int64_t now_ms, const RegulatorConfig& c, const SupplyCaps& caps);
  AutoCommand tick(const AutoReading& r, bool write_ready);
  AutoCommand stop(int64_t now_ms);
  AutoCommand abort(int64_t now_ms, AutoEnd reason, const char* text);

  const AutoCommand& last_command() const { return cmd_; }
  bool active() const { return outcome_ == AutoOutcome::running; }
  AutoOutcome outcome() const { return outcome_; }
  const AutoStatus& status() const { return status_; }
  const RegulatorConfig& config() const { return cfg_; }
  // The adjusted value commanded (V or A).
  float value() const { return x_; }

 private:
  void finish(int64_t t, AutoOutcome o, AutoEnd end, const char* text);
  void event(AutoEventKind kind, const char* text);
  void build();
  void fill_status(int64_t t);

  RegulatorConfig cfg_;
  SupplyCaps caps_;
  int64_t origin_ = 0;
  float x_ = 0;      // the adjusted setpoint
  float fixed_ = 0;  // the other setpoint
  bool on_ = false;
  bool dirty_ = false;
  AutoWatch watch_;
  EnergyCounter energy_;
  std::optional<float> p_last_;
  long long x_max_units_ = 1;    // the ceiling in register steps (rounded down)
  bool measurable_ = false;      // the current is above the floor (with a band below it)
  int64_t no_load_since_ = -1;
  std::optional<float> p_prev_;  // the last usable reading since the last write
  std::optional<float> dp_prev_;  // its change from the one before
  float dt_prev_ = kReadingMs;    // and the time that change took, ms
  int64_t last_used_t_ = -1;      // when a reading was used last (kMinReadingGapMs)
  int64_t last_write_t_ = -1;     // when the controlled setpoint was changed last
  float x_before_ = 0, p_before_ = 0;  // before the last step (I mode learns n from it)
  bool have_before_ = false;
  float n_est_ = 2.0f;
  AutoOutcome outcome_ = AutoOutcome::none;
  AutoEnd end_ = AutoEnd::none;
  AutoStatus status_;
  AutoCommand cmd_;
  std::array<AutoEvent, 4> pending_{};
  uint8_t pending_count_ = 0;
};

}  // namespace rdc
