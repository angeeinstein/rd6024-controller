// What every engine that owns the output needs around it, whatever the engine is: the charge
// session (charge_session.h) and the automation session (automation_session.h) are both built on
// it, so the safety rules below exist once.
//
//  - OutputPort: the supply side as a session needs it (the psu service in the firmware, the
//    simulated supply in the tests). The port knows which Source its setpoints pass the guard as.
//  - SessionCore::send(): the part of a command that differs from what is in effect, through the
//    guard and the write queue (OutputPort::set_setpoints). The setpoints commanded are kept for
//    the read-back check.
//  - SessionCore::readback(): once no write is outstanding, the setpoints read back must be the
//    commanded ones within 1.5 register steps, else the session must stop: a lost write never
//    leaves the supply at a setpoint the engine did not mean.
//  - The front-panel latch: a change seen between two ticks counts at the next tick.
//  - The commit wait: the first "on" waits until the stored marker is in NVS, at most 2 s.
//  - The end: "output off" as the scheduler's STOP write (retried until the supply confirms it).
//    The output stays owned until a status read sent after that confirmation shows it off. An off
//    that a later read shows on again (switched on at the supply) is sent again. STOP from the
//    person (the output no longer owned) completes the end as soon as the STOP write is
//    confirmed. If the off is not read back within kEndConfirmMs (30 s), STOP is latched (the
//    output is never left on unwatched), an alarm says so, and whatever the session stored stays
//    until a status read shows the output off (poll_erase()). The deadline also holds when the
//    output is no longer owned but the STOP write is still unconfirmed (a dead link).
//
// Pure: no clock reads, no heap, no I/O of its own. Not thread-safe.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

#include "charge_link.h"  // LinkSnapshot, changed_setpoints
#include "events.h"
#include "guard.h"

namespace rdc {

// The supply side, as every session needs it. All calls come from one task (the firmware: under
// the service mutex).
class OutputPort {
 public:
  virtual ~OutputPort() = default;
  // The setpoints in effect: the last read, overlaid with accepted writes not read back yet.
  virtual Setpoints current() = 0;
  // Register steps of the model (V, A).
  virtual float v_step() = 0;
  virtual float i_step() = 0;
  // Writes accepted but not yet confirmed by a status read (queued, on the wire, or waiting for
  // the read-back).
  virtual bool writes_outstanding() = 0;
  // The guard (as the port's source: charger, sequence), then the write queue. 200, or the status
  // with a sentence in why.
  virtual int set_setpoints(const Setpoints& sp, char* why, size_t len) = 0;
  // Output off as the scheduler's STOP write: ahead of everything, retried until the supply
  // confirms it, without latching STOP in the guard.
  virtual void stop_write() = 0;
  virtual bool stop_write_pending() = 0;
  // STOP as the STOP button gives it: latched in the guard (the output goes back to manual), sent
  // ahead of everything. For an end whose "off" the supply never confirmed.
  virtual void latch_stop() = 0;
  // The output goes back to manual (if the port's source still owns it).
  virtual void release_output() = 0;
  virtual void event(EventLevel level, const char* name, const char* text) = 0;
  virtual int64_t unix_ms() = 0;  // the wall clock; 0 = not set
};

class SessionCore {
 public:
  static constexpr int64_t kEndConfirmMs = 30000;  // the off must be read back within this
  static constexpr int64_t kCommitWaitMs = 2000;   // the first "on" waits this long for the NVS commit

  // `off_unconfirmed_event`: the event name of the alarm when the off is not read back in time
  // ("charge_off_unconfirmed", "program_off_unconfirmed"). Not copied: a string literal.
  explicit SessionCore(const char* off_unconfirmed_event) : off_event_(off_unconfirmed_event) {}
  // Another name for that alarm (a session whose engine changes: "power_off_unconfirmed").
  void set_off_event(const char* off_unconfirmed_event) { off_event_ = off_unconfirmed_event; }

  // ---- setpoints
  // Sends what of `want` differs from what is in effect: 200, or the port's refusal with its
  // sentence in `why`. A `want` with both V and I becomes the commanded pair (also when nothing had
  // to be sent). all_fields = false: changed_setpoints(), where a command that switches the output
  // off sends only the off (the charger's end). all_fields = true: every field that differs, also
  // V and I with the output off (a program may set them before it switches on).
  int send(OutputPort& port, const Setpoints& want, char* why, size_t len, bool all_fields = false);
  void forget_commanded() {
    have_commanded_ = false;
    commanded_on_.reset();
  }
  bool have_commanded() const { return have_commanded_; }
  float commanded_v() const { return commanded_v_; }
  float commanded_i() const { return commanded_i_; }
  // The output state last commanded (nullopt before the first one).
  std::optional<bool> commanded_on() const { return commanded_on_; }

  struct Mismatch {
    float v_read = 0, i_read = 0;
    float v_cmd = 0, i_cmd = 0;
  };
  // The read-back check: a mismatch when no write is outstanding, both setpoints were read and
  // one of them is more than 1.5 register steps from the commanded value. Nothing while a
  // front-panel change is reported (the session stops for that, with its own sentence).
  std::optional<Mismatch> readback(OutputPort& port, std::optional<float> v_set, std::optional<float> i_set,
                                   bool front_panel) const;

  // ---- front panel: kept until the next tick (the caller clears its own flag after every poll)
  void note_front_panel(bool change) {
    if (change) panel_ = true;
  }
  bool take_front_panel() {
    const bool p = panel_;
    panel_ = false;
    return p;
  }

  // ---- the commit wait before the first "on"
  enum class Commit : uint8_t { wait, go, go_late };  // go_late: 2 s passed without the commit
  void begin_commit_wait(int64_t now) {
    await_commit_ = true;
    await_since_ = now;
  }
  void cancel_commit_wait() { await_commit_ = false; }
  bool awaiting_commit() const { return await_commit_; }
  Commit poll_commit(bool committed, int64_t now);

  // ---- the end
  void begin_ending(OutputPort& port, int64_t now);
  // The off again within the same end: the deadline of begin_ending() keeps running, so retries
  // can never postpone the STOP latch.
  void resend_off(OutputPort& port);
  enum class EndStep : uint8_t {
    waiting,      // keep the output owned, poll again
    confirmed,    // a status read after the confirmed STOP write shows the output off: release
    taken,        // not owned any more (STOP from the person), and the STOP write is confirmed: release
    unconfirmed,  // 30 s without the read-back: STOP latched, alarm sent, erase_pending set: release
  };
  EndStep poll_ending(OutputPort& port, const LinkSnapshot& snap, bool owner);
  int64_t ending_since() const { return ending_since_; }

  // ---- what the session stored, after an unconfirmed end
  bool erase_pending() const { return erase_pending_; }
  void clear_erase_pending() { erase_pending_ = false; }
  // True once (then cleared): the STOP write is confirmed and a later status read shows the
  // output off, so what the session stored can be erased now.
  bool poll_erase(OutputPort& port, const LinkSnapshot& snap);

 private:
  const char* off_event_;
  bool have_commanded_ = false;
  float commanded_v_ = 0, commanded_i_ = 0;
  std::optional<bool> commanded_on_;
  bool panel_ = false;
  bool await_commit_ = false;
  int64_t await_since_ = 0;
  int64_t ending_since_ = 0;
  int64_t stop_done_ms_ = -1;
  bool erase_pending_ = false;
  int64_t erase_stop_done_ms_ = -1;
};

}  // namespace rdc
