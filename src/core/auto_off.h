// The auto-off watcher for manual mode (docs/spec/automation.md, "Auto-off"). It does not own the
// output: the person keeps the knobs (manual), and the watcher only ever switches the output off,
// once, when one of its conditions is met, with a sentence that says why.
//
// Conditions (each optional, any number of them):
//   i_below_a for i_below_for_ms   the current stayed below x for t (a charged battery, a stalled motor)
//   ah_above, wh_above             counted by the watcher from the moment the output reads on
//   v_above, temp_above_c          one fresh reading above (the probe for the temperature)
//   at_unix_ms                     a wall-clock time
//   on_for_ms                      the output was on this long (the timed output in manual mode)
//
//  - Counting starts at the first reading that shows the output on (or when armed while it is
//    on), and ends when the output goes off; the next "on" starts from zero again.
//  - Missing data never fires a condition: I, V and temperature conditions decide only on fresh
//    readings; a gap of more than 3 s starts the "for" time of i_below again; Ah and Wh bridge a
//    gap of up to 10 s with the higher of the two samples and count nothing across a longer one
//    (missed_ms() says how long). After 10 s without readings a warning says so, once per gap.
//    The timer and the clock time do not need readings: they fire whatever the link does.
//  - Firing: "output off" as the scheduler's STOP write, retried until the supply confirms it
//    (STOP itself is not latched, the person may switch on again). If the supply does not confirm
//    it within 30 s, STOP is latched and an alarm says so. Then the watcher is disarmed.
//  - Only while the output is in manual control: an engine that owns it has its own conditions,
//    and the watcher pauses (counting starts again when the output is manual and on).
//
// Pure: no clock reads, no heap. Not thread-safe.
#pragma once

#include <cstdint>
#include <optional>

#include "automation.h"
#include "charger.h"  // SupplyCaps
#include "session_core.h"

namespace rdc {

struct AutoOffConfig {
  std::optional<float> i_below_a;
  int64_t i_below_for_ms = 0;
  std::optional<float> ah_above;
  std::optional<float> wh_above;
  std::optional<float> v_above;
  std::optional<float> temp_above_c;
  std::optional<int64_t> at_unix_ms;
  std::optional<int64_t> on_for_ms;
  bool any() const {
    return i_below_a || ah_above || wh_above || v_above || temp_above_c || at_unix_ms || on_for_ms;
  }
};

class AutoOffWatcher {
 public:
  static constexpr int64_t kConfirmMs = SessionCore::kEndConfirmMs;  // the off must be confirmed within this
  static constexpr int64_t kBlindWarnMs = 10000;  // no readings this long: a warning (once per gap)

  enum class State : uint8_t {
    disarmed,
    armed,      // waiting for the output to be on (in manual control)
    watching,   // the output is on: counting and checking
    off_sent,   // fired: the STOP write goes out, waiting for its confirmation
  };

  // Arms (replacing what was armed). Refused with a sentence in `why`: no condition, a number out
  // of range, a clock time with the wall clock not set, or in the past.
  bool arm(const AutoOffConfig& c, int64_t now_unix_ms, const SupplyCaps& caps, char* why, size_t len);
  void disarm();

  // Every loop of the psu task. manual: the output is in manual control (the guard's owner).
  void poll(OutputPort& port, const LinkSnapshot& snap, bool manual, bool status_read);

  State state() const { return state_; }
  bool armed() const { return state_ == State::armed || state_ == State::watching; }
  const AutoOffConfig& config() const { return cfg_; }
  float ah() const { return energy_.ah(); }
  float wh() const { return energy_.wh(); }
  int64_t missed_ms() const { return energy_.missed_ms(); }
  // How long the output has been on (while watching).
  int64_t on_ms(int64_t now_ms) const { return state_ == State::watching ? now_ms - on_since_ : 0; }
  // Why it fired (empty before), or what it waits for.
  const char* text() const { return text_; }

 private:
  void fire(OutputPort& port, int64_t now, const char* why);
  void start_watching(int64_t now);

  AutoOffConfig cfg_;
  State state_ = State::disarmed;
  int64_t on_since_ = 0;
  EnergyCounter energy_;
  ConditionWatch i_watch_;
  int64_t last_reading_ms_ = -1;
  bool blind_warned_ = false;
  int64_t fired_ms_ = 0;
  int64_t stop_done_ms_ = -1;
  char text_[160] = {};
};

}  // namespace rdc
