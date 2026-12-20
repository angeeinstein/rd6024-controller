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
//    it within 30 s, STOP is latched and an alarm says so, once; the watcher stays off_sent (its
//    record stays stored, so a reboot switches off again) and the off keeps going out until a
//    status read after a confirmed STOP write shows the output off. Then it is disarmed.
//  - Only while the output is in manual control: an engine that owns it has its own conditions,
//    and the watcher pauses (counting starts again when the output is manual and on).
//  - After a controller reboot (D15): the firmware stores what save() returns (an NVS blob) when
//    save_due() says so: on every change of the state, the configuration or the setpoints read,
//    and every kSaveEveryMs while watching; and keeps it while a fired off is unconfirmed (a record
//    of state off_sent switches the output off again at the first poll after the boot). At boot
//    it hands the stored record to stored(); the
//    watcher decides at its polls, within kRestoreWaitMs: it is armed again only when the record
//    was watching, the wall clock is set (before and now), the output reads on in manual control,
//    and the setpoints read are the stored ones within 1.5 register steps. The time conditions
//    keep their moments (on_for counts from the stored start, so the time off counts); Ah and Wh
//    go on from the stored count plus the time off at the last current and voltage (on the safe
//    side: a limit fires early rather than late). Otherwise it stays disarmed, and
//    autooff_not_rearmed says why.
//
// Pure: no clock reads, no heap. Not thread-safe.
#pragma once

#include <cstdint>
#include <optional>
#include <type_traits>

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

// What the firmware stores for D15 (an NVS blob): the configuration, flat, and where the watcher
// was. Trivially copyable, versioned; another version or size is not re-armed.
struct AutoOffSaved {
  static constexpr uint16_t kVersion = 1;
  enum : uint8_t {
    kHasIBelow = 1,
    kHasAh = 2,
    kHasWh = 4,
    kHasV = 8,
    kHasTemp = 16,
    kHasAt = 32,
    kHasOnFor = 64,
  };
  uint16_t version = kVersion;
  uint16_t size = sizeof(AutoOffSaved);
  uint8_t state = 0;  // AutoOffWatcher::State: armed (1), watching (2) or off_sent (3: fired, unconfirmed)
  uint8_t has = 0;    // which conditions are set (kHas...)
  uint16_t reserved = 0;
  float i_below_a = 0, ah_above = 0, wh_above = 0, v_above = 0, temp_above_c = 0;
  int64_t i_below_for_ms = 0, at_unix_ms = 0, on_for_ms = 0;
  int64_t on_since_unix_ms = 0;  // watching: the output read on since (wall clock); 0 = not known
  int64_t saved_unix_ms = 0;     // when this was saved (wall clock); 0 = the clock was not set
  float ah = 0, wh = 0;          // counted up to the save
  int64_t missed_ms = 0;
  float v_set = 0, i_set = 0;    // the setpoints read (NaN: not known)
  float v = 0, i = 0;            // the last reading with the output on (0: none)
};
static_assert(std::is_trivially_copyable<AutoOffSaved>::value, "AutoOffSaved is stored as a blob");

class AutoOffWatcher {
 public:
  static constexpr int64_t kConfirmMs = SessionCore::kEndConfirmMs;  // the off must be confirmed within this
  static constexpr int64_t kBlindWarnMs = 10000;  // no readings this long: a warning (once per gap)
  // D15: while watching, the stored record is renewed this often (Ah and Wh move); every change of
  // the state, the configuration or the setpoints is stored at once. 1440 small writes a day is
  // far within what NVS's wear levelling spreads over its pages.
  static constexpr int64_t kSaveEveryMs = 60000;
  // D15: after a reboot the decision waits this long for the clock and a reading of the supply.
  static constexpr int64_t kRestoreWaitMs = 60000;

  enum class State : uint8_t {
    disarmed,
    armed,      // waiting for the output to be on (in manual control)
    watching,   // the output is on: counting and checking
    off_sent,   // fired: the STOP write goes out, waiting for its confirmation
  };

  // Arms (replacing what was armed). Refused with a sentence in `why`: no condition, a number out
  // of range, a clock time with the wall clock not set, or in the past. While watching, only the
  // conditions change: the time on, Ah and Wh go on (text() says so); otherwise it starts armed.
  bool arm(const AutoOffConfig& c, int64_t now_unix_ms, const SupplyCaps& caps, char* why, size_t len);
  void disarm();

  // ---- D15: stored over a reboot
  // At boot: the stored record (nullptr: one was stored but could not be read). Decided at the
  // polls (see above). arm() and disarm() replace it.
  void stored(const AutoOffSaved* saved);
  bool restore_pending() const { return restore_pending_; }
  // True from a re-arm after a reboot until it fires or is changed.
  bool rearmed() const { return rearmed_; }
  // The firmware stores save() (when should_store()) or erases the record (when not) once this is
  // true, and calls mark_saved() once that is committed to NVS (a failed write stays due and is
  // tried again). The record is kept while the off of a fired auto-off is unconfirmed: a reboot
  // then switches the output off again (stored() with state off_sent).
  bool save_due(int64_t now_ms) const;
  bool should_store() const { return armed() || state_ == State::off_sent; }
  uint32_t revision() const { return revision_; }
  // The record of `revision` (revision() when it was handed over) is in NVS.
  void mark_saved(int64_t now_ms, uint32_t revision);
  void mark_saved(int64_t now_ms);  // the current revision (a store that writes at once)
  AutoOffSaved save(int64_t now_ms, int64_t now_unix_ms) const;

  // Every loop of the psu task. manual: the output is in manual control (the guard's owner).
  void poll(OutputPort& port, const LinkSnapshot& snap, bool manual, bool status_read);

  State state() const { return state_; }
  bool armed() const { return state_ == State::armed || state_ == State::watching; }
  const AutoOffConfig& config() const { return cfg_; }
  float ah() const { return base_ah_ + energy_.ah(); }
  float wh() const { return base_wh_ + energy_.wh(); }
  int64_t missed_ms() const { return base_missed_ms_ + energy_.missed_ms(); }
  // How long the output has been on (while watching).
  int64_t on_ms(int64_t now_ms) const { return state_ == State::watching ? now_ms - on_since_ : 0; }
  // Why it fired (empty before), or what it waits for.
  const char* text() const { return text_; }

 private:
  void fire(OutputPort& port, int64_t now, const char* why);
  void start_watching(int64_t now);
  void changed() { ++revision_; }
  void poll_restore(OutputPort& port, const LinkSnapshot& snap, bool manual, bool status_read);
  void not_rearmed(OutputPort& port, const char* why);

  AutoOffConfig cfg_;
  State state_ = State::disarmed;
  int64_t on_since_ = 0;
  EnergyCounter energy_;
  ConditionWatch i_watch_;
  int64_t last_reading_ms_ = -1;
  bool blind_warned_ = false;
  int64_t fired_ms_ = 0;
  int64_t stop_done_ms_ = -1;
  bool unconfirmed_ = false;  // the 30 s passed: STOP latched (once); the off still goes out
  char text_[160] = {};
  // D15
  float base_ah_ = 0, base_wh_ = 0;  // counted before a reboot (and across it)
  int64_t base_missed_ms_ = 0;
  std::optional<float> last_v_set_, last_i_set_;  // the setpoints last read
  float last_v_ = 0, last_i_ = 0;                 // the last reading with the output on
  uint32_t revision_ = 0, saved_revision_ = 0;
  int64_t saved_ms_ = -1;
  bool restore_pending_ = false;
  bool have_saved_ = false;
  AutoOffSaved saved_;
  int64_t restore_since_ = -1;
  bool rearmed_ = false;
};

}  // namespace rdc
