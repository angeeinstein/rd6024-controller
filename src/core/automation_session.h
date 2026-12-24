// An automation run from start to the confirmed end: a program (sequencer.h) or constant power
// (regulator.h), plus everything the firmware does around it, tested on the PC
// (test_host/test_automation_session.cpp).
//
//   idle ──start_*()──► running ──(done, abort, STOP, a failed write)──► ending ──(off read back)──► idle
//                        running ──(done, "end": "hold")──► finishing ──(last setpoints read back)──► idle
//                                                           finishing ──(refused, failed, mismatch, 30 s)──► ending
//   stored() at boot ──► refuse_pending ──(first poll: alarm, output off)──► ending / idle
//
//  - The output is owned as Source::sequence (the caller takes it before start_*() and the port's
//    set_setpoints() passes the guard as that source). The same safety as a charge, from the same
//    code (SessionCore, session_core.h): a refused or failed write of the setpoints or the output
//    ends the run; once no write is outstanding the setpoints read back must be the commanded ones
//    (1.5 register steps); a front-panel change ends it; STOP (the output no longer owned) ends it;
//    the end's "off" is a STOP write retried until a status read shows the output off, with the
//    30 s deadline and the STOP latch.
//  - The engine is ticked on every status read (8 to 9 a second), and at the latest 250 ms after the
//    last tick (so time-outs run without readings). Setpoint writes: only when nothing is
//    outstanding, and at most one every 500 ms, or every 200 ms for a program on a fast bus
//    (write_ready; kAutoWriteGapMs, kAutoWriteGapFastMs).
//  - A program that ends as done with "end": "hold" leaves the output on: its last setpoints go out,
//    the output stays owned until they are read back (nothing outstanding, the read-back matches),
//    then it goes back to manual. A refused or failed last write, a mismatch, or no read-back
//    within 30 s ends it as aborted (external) with the STOP-write end instead.
//  - Events: program_started, program_info, program_warning, program_step, program_done,
//    program_aborted, program_off_unconfirmed, program_resume_refused; for constant power the
//    same with power_ (power_started, ...). setpoint_refused is the guard's, for both.
//  - Stored: a small marker (AutoMarker) is saved before the first "on" (the first command waits
//    for the commit, at most 2 s). After a reboot a stored marker is refused, never resumed: an
//    alarm, the output off (owned until read back), then the marker is erased.
//
// Pure: no clock reads, no heap, no I/O of its own. Not thread-safe.
#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "automation.h"
#include "charger.h"  // SupplyCaps
#include "program.h"
#include "regulator.h"
#include "sequencer.h"
#include "session_core.h"

namespace rdc {

// What the firmware stores while a run owns the output (NVS blob): just enough to know after a
// reboot that one was running. Trivially copyable, versioned; another version or size is refused
// the same way (it still means "something was running").
struct AutoMarker {
  static constexpr uint16_t kVersion = 1;
  uint16_t version = kVersion;
  uint16_t size = sizeof(AutoMarker);
  uint8_t kind = 0;  // AutoKind
  char name[kProgramNameSize] = {};
  int64_t started_unix_ms = 0;  // 0 = the clock was not set
};
static_assert(std::is_trivially_copyable<AutoMarker>::value, "AutoMarker is stored as a blob");

// The supply side, as an automation run needs it: the common part with the guard as
// Source::sequence, plus the marker and the probe's read rate.
class AutoPort : public OutputPort {
 public:
  // The battery group (the probe temperature) at 1 Hz while a condition needs it.
  virtual void probe_fast(bool on) = 0;
  virtual void save_marker(const AutoMarker& m) = 0;
  virtual bool marker_committed() = 0;
  virtual void erase_marker() = 0;
};

struct AutoCheck {
  bool ok = false;
  // Refused because a run already owns the output (running, finishing or ending): the caller must
  // NOT give the output back, it belongs to that run.
  bool busy = false;
  char message[200] = {};  // the refusal, or what will happen
};

class AutomationSession {
 public:
  enum class Mode : uint8_t { idle, running, finishing, ending, refuse_pending };

  static constexpr int64_t kTickLateMs = 250;  // tick without a status read after this
  static constexpr int64_t kEndConfirmMs = SessionCore::kEndConfirmMs;
  static constexpr int64_t kCommitWaitMs = SessionCore::kCommitWaitMs;
  // program_step events (a measure row, a repeat pass) at most this often: a sweep or a burn-in of
  // thousands of passes must not push everything else out of the event ring. The status and the
  // result table hold every row and pass; the event is a note now and then.
  static constexpr int64_t kStepEventGapMs = 30000;

  // The checks before a start (nothing starts): the supply answers and a fresh reading exists,
  // the output is off, Local mode is off; the program is valid (validate_program) and fits the
  // supply (check_program_supply); a condition on a temperature has that temperature now.
  AutoCheck check_program(const Program& p, const SupplyCaps& caps, const LinkSnapshot& snap) const;
  AutoCheck check_regulator(const RegulatorConfig& c, const SupplyCaps& caps, const LinkSnapshot& snap) const;

  // Starts after the checks. The caller pattern (as charge_ready_locked in the firmware):
  //   1. refuse at once, touching nothing, while owns_output() or the guard's owner is not manual;
  //   2. take the output for Source::sequence;
  //   3. start_*(); on a refusal give the output back, unless the result says busy (the guard's
  //      take_ownership() is a no-op for the source that already owns it, so a second start while a
  //      run owns the output must never release it).
  // On success: the marker is saved; the first command follows at a poll once it is committed (at
  // most 2 s).
  AutoCheck start_program(AutoPort& port, const Program& p, const SupplyCaps& caps, const LinkSnapshot& snap);
  AutoCheck start_regulator(AutoPort& port, const RegulatorConfig& c, const SupplyCaps& caps, const LinkSnapshot& snap);

  // At boot: a stored marker (nullptr: one that could not be read; it is refused all the same). The
  // caller has taken the output for Source::sequence. Refused at the first poll.
  void stored(const AutoMarker* marker);

  // Every loop of the psu task. owner_is_sequence: the guard still gives the output to the
  // sequence source (STOP takes it). status_read: a status read just arrived.
  // snap.front_panel_change is kept until the next tick: the caller clears its flag after every poll.
  void poll(AutoPort& port, const LinkSnapshot& snap, bool owner_is_sequence, bool status_read);

  // A write of the setpoints or the output failed or was cancelled while the run owns the output.
  void write_failed(AutoPort& port, int64_t now_ms);
  // Ends a run with the output off: the stop button, "output off" from the web (AutoEnd::stop),
  // lowered limits (AutoEnd::external with a sentence). During the end: the off again.
  void abort(AutoPort& port, int64_t now_ms, AutoEnd reason, const char* text);

  Mode mode() const { return mode_; }
  bool running() const { return mode_ == Mode::running; }
  bool owns_output() const { return mode_ != Mode::idle; }
  bool any() const { return kind_ != AutoKind::none; }  // a run since boot (GET shows the last)
  AutoKind kind() const { return kind_; }
  const AutoStatus& status() const;
  const ResultTable& results() const { return seq_.results(); }
  const Program& program() const { return seq_.program(); }
  const RegulatorConfig& regulator() const { return reg_.config(); }
  const AutoMarker& marker() const { return marker_; }

 private:
  AutoCheck check_common(const SupplyCaps& caps, const LinkSnapshot& snap) const;
  void begin(AutoPort& port, const char* name, bool need_probe);
  AutoCommand engine_tick(const AutoReading& r, bool write_ready);
  AutoCommand engine_stop(int64_t now);
  AutoCommand engine_abort(int64_t now, AutoEnd reason, const char* text);
  void apply(AutoPort& port, const AutoCommand& c, int64_t now, int depth = 0);
  void events(AutoPort& port, const AutoCommand& c, int64_t now);
  void release(AutoPort& port);
  void refuse(AutoPort& port, int64_t now);
  void poll_finishing(AutoPort& port, const LinkSnapshot& snap, bool owner);
  const char* event_name(int which) const;

  Sequencer seq_;
  Regulator reg_;
  AutoKind kind_ = AutoKind::none;
  Mode mode_ = Mode::idle;
  AutoMarker marker_;
  bool marker_valid_ = false;
  bool probe_fast_ = false;
  int64_t last_tick_ms_ = -1;
  int64_t last_write_ms_ = -1;
  int64_t finishing_since_ = 0;
  int64_t last_step_event_ms_ = -1;
  bool refused_ = false;  // the last run is a refused one (after a reboot)
  AutoStatus refused_status_;
  SessionCore core_{"program_off_unconfirmed"};
};

}  // namespace rdc
