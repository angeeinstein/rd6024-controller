// The program runner (docs/spec/automation.md, "Programs"): a pure state machine that the
// automation session ticks on every status read (8 to 9 a second). It decides; the session writes.
//
// Every tick takes an AutoReading and returns an AutoCommand: the setpoints the supply should have
// (always every known field), whether they changed, the outcome, and the events of this tick.
//
//  - Steps that take no time (set, the start of a repeat) run in the same tick as the step before
//    them, and their setpoints go out as one write.
//  - At most one setpoint write per tick, and only when the session says the write budget allows
//    it (write_ready: nothing outstanding and kAutoWriteGapMs since the last write). A set step
//    waits for that; a ramp moves on the next write.
//  - A ramp moves in register steps of the model, at its rate, while the supply is seen (fresh
//    readings). Its value is never more than 1 s of its rate (or one register step) ahead of the
//    value last written, so a slow bus lengthens the ramp instead of making it jump.
//  - The checks of every tick (AutoWatch: front panel, protection, missing readings, the output
//    off, abort_if, the maximum duration), then the stop_if conditions, then the steps.
//  - Missing data never makes a condition true; a measure counts only fresh status reads taken
//    after the setpoints were confirmed (settled).
//
// No clock is read: the reading carries now_ms. Not thread-safe.
#pragma once

#include <array>
#include <cstdint>
#include <optional>

#include "automation.h"
#include "charger.h"  // SupplyCaps
#include "program.h"

namespace rdc {

class Sequencer {
 public:
  // `p` must pass validate_program() and check_program_supply(); caps gives the register steps.
  void start(int64_t now_ms, const Program& p, const SupplyCaps& caps);
  // One step. write_ready: the session may send a setpoint write now.
  AutoCommand tick(const AutoReading& r, bool write_ready);
  // STOP or "output off" from the person: ends at once, output off.
  AutoCommand stop(int64_t now_ms);
  // The session ends it (a failed write, a read-back mismatch, lowered limits): output off. Works
  // from done too (a "hold" end whose last write did not land), which turns it into aborted.
  AutoCommand abort(int64_t now_ms, AutoEnd reason, const char* text);

  const AutoCommand& last_command() const { return cmd_; }
  bool active() const { return outcome_ == AutoOutcome::running; }
  AutoOutcome outcome() const { return outcome_; }
  const AutoStatus& status() const { return status_; }
  const ResultTable& results() const { return table_; }
  const Program& program() const { return prog_; }

 private:
  struct Loop {
    uint16_t at = 0;    // the repeat step
    uint16_t pass = 1;  // 1-based
    uint16_t times = 1;
  };

  void run_steps(const AutoReading& r, bool write_ready);
  void enter(const Step& s, int64_t t);
  void advance();
  bool ramp_tick(const Step& s, const AutoReading& r, int64_t t, bool write_ready, bool& writing);
  void finish_done(int64_t t, AutoEnd end, const char* text);
  void finish_abort(int64_t t, AutoEnd end, const char* text);
  void event(AutoEventKind kind, const char* text);
  void update_status(int64_t t, const AutoReading* r);
  void build();
  float step_of(bool current) const { return current ? i_step_ : v_step_; }

  Program prog_;
  float v_step_ = 0.01f, i_step_ = 0.01f;
  int64_t origin_ = 0;
  // where the program is
  uint16_t pc_ = 0;
  bool entered_ = false;
  int64_t step_start_ = 0;  // elapsed ms
  std::array<Loop, kMaxRepeatDepth> loops_{};
  uint8_t depth_ = 0;
  // what was commanded
  std::optional<float> v_cmd_, i_cmd_;
  bool on_cmd_ = false;
  bool dirty_ = false;
  int64_t last_write_t_ = -1;  // the tick (program time) of the last command with a write
  // ramp
  float ramp_target_ = 0, ramp_rate_ = 0, ramp_from_ = 0;
  // In double: the slowest ramp (1 uV/s, 0.2 uV per tick) must still move at 60 V, below a float's
  // resolution there.
  double ramp_pos_ = 0;
  int64_t ramp_t_ = 0;
  // wait_until
  ConditionWatch wait_watch_;
  // measure
  uint8_t n_ = 0;
  double sum_v_ = 0, sum_i_ = 0, sum_p_ = 0;
  bool cc_seen_ = false;
  // checks and counting
  AutoWatch watch_;
  std::array<ConditionWatch, kMaxConditions> stop_watch_{};
  EnergyCounter energy_;
  // outcome
  AutoOutcome outcome_ = AutoOutcome::none;
  AutoEnd end_ = AutoEnd::none;
  bool end_off_ = true;
  ResultTable table_;
  AutoStatus status_;
  AutoCommand cmd_;
  std::array<AutoEvent, 4> pending_{};
  uint8_t pending_count_ = 0;
};

}  // namespace rdc
