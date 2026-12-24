#include "automation_session.h"

#include <cmath>

#include "events.h"  // copy_text
#include "text_buf.h"

namespace rdc {

// ---- event names ----------------------------------------------------------------------------------

namespace {

enum Ev : int { kStarted, kInfo, kWarning, kStep, kDone, kAborted, kOffUnconfirmed, kResumeRefused, kEvCount };

const char* const kProgramEvents[kEvCount] = {
    "program_started", "program_info",    "program_warning",         "program_step",
    "program_done",    "program_aborted", "program_off_unconfirmed", "program_resume_refused"};
const char* const kPowerEvents[kEvCount] = {
    "power_started", "power_info",    "power_warning",         "power_step",
    "power_done",    "power_aborted", "power_off_unconfirmed", "power_resume_refused"};

}  // namespace

const char* AutomationSession::event_name(int which) const {
  return (kind_ == AutoKind::power ? kPowerEvents : kProgramEvents)[which];
}

// ---- checks ---------------------------------------------------------------------------------------

AutoCheck AutomationSession::check_common(const SupplyCaps& caps, const LinkSnapshot& snap) const {
  AutoCheck r;
  TextBuf t(r.message, sizeof r.message);
  if (mode_ != Mode::idle) {
    r.busy = true;
    t.s(mode_ == Mode::ending      ? "The last run is still ending (waiting for the supply to confirm its output is off)."
        : mode_ == Mode::finishing ? "The last run is still ending (waiting for its last setpoints to be read back)."
                                   : "A program or constant power is running. Stop it first.");
    return r;
  }
  if (snap.link == LinkState::local) {
    t.s("Local mode is on: the front panel is in use. Switch to Remote first.");
    return r;
  }
  if (snap.link != LinkState::ok || snap.state == nullptr) {
    t.s("The supply is not answering right now; try again when the link is back.");
    return r;
  }
  const Freshness f;
  if (!snap.status_read_ms || snap.now_ms - *snap.status_read_ms > f.status_max_age_ms) {
    t.s("There is no fresh reading of the supply yet. Try again in a moment.");
    return r;
  }
  if (!snap.state->output) {
    t.s("The supply has not reported its output state yet. Try again in a moment.");
    return r;
  }
  if (*snap.state->output) {
    t.s("The output is on. Switch it off first: a program or constant power starts from the output off.");
    return r;
  }
  if (!(caps.v_max > 0 && caps.i_max > 0)) {
    t.s("The supply's model is not known yet, so its limits are not known.");
    return r;
  }
  r.ok = true;
  return r;
}

namespace {

// A temperature that a condition needs must be there at the start.
bool temps_present(bool uses_temp, bool uses_temp_int, const LinkSnapshot& snap, TextBuf& t) {
  const AutoReading r = make_auto_reading(snap, false, true);
  if (uses_temp && !r.temp_c) {
    t.s("A condition watches the probe temperature, but the supply reports no probe reading. Connect the probe, "
        "or remove the condition.");
    return false;
  }
  if (uses_temp_int && !r.temp_int_c) {
    t.s("A condition watches the supply's internal temperature, but there is no fresh reading of it yet. Try again "
        "in a moment.");
    return false;
  }
  return true;
}

void uses_temps(const ConditionList& l, bool& temp, bool& temp_int) {
  for (size_t k = 0; k < l.count && k < kMaxConditions; ++k) {
    if (l.list[k].what == Quantity::temp) temp = true;
    if (l.list[k].what == Quantity::temp_int) temp_int = true;
  }
}

}  // namespace

AutoCheck AutomationSession::check_program(const Program& p, const SupplyCaps& caps, const LinkSnapshot& snap) const {
  AutoCheck r = check_common(caps, snap);
  if (!r.ok) return r;
  r.ok = false;
  TextBuf t(r.message, sizeof r.message);
  ProgramProblem pr[1];
  size_t n = validate_program(p, pr, 1);
  if (n == 0) n = check_program_supply(p, caps, pr, 1);
  if (n > 0) {
    t.s(pr[0].text);
    if (n > 1) t.s(" (").i(static_cast<long long>(n - 1)).s(n == 2 ? " more problem)" : " more problems)");
    return r;
  }
  const ProgramFacts f = program_facts(p);
  if (!temps_present(f.uses_temp, f.uses_temp_int, snap, t)) return r;
  r.ok = true;
  t.s("\"").s(p.name).s("\": ").i(p.step_count).s(p.step_count == 1 ? " step" : " steps").s(", up to ").n(f.v_max)
      .s(" V and ").n(f.i_max).s(" A, at most ").dur_ms(p.max_duration_ms).s(". At the end the output ")
      .s(p.end == EndState::off ? "goes off." : "stays as the program leaves it.");
  return r;
}

AutoCheck AutomationSession::check_regulator(const RegulatorConfig& c, const SupplyCaps& caps,
                                             const LinkSnapshot& snap) const {
  AutoCheck r = check_common(caps, snap);
  if (!r.ok) return r;
  r.ok = false;
  TextBuf t(r.message, sizeof r.message);
  char why[200];
  if (!validate_regulator(c, caps, why, sizeof why)) {
    t.s(why);
    return r;
  }
  bool temp = false, temp_int = false;
  uses_temps(c.abort_if, temp, temp_int);
  if (!temps_present(temp, temp_int, snap, t)) return r;
  r.ok = true;
  t.s("Constant power: ").n(c.target_w).s(" W, ").s(c.adjust_i ? "I up to " : "V up to ")
      .n(c.adjust_i ? c.i_max : c.v_max).s(c.adjust_i ? " A with V at " : " V with I at ")
      .n(c.adjust_i ? c.v_max : c.i_max).s(c.adjust_i ? " V." : " A.");
  return r;
}

// ---- start ----------------------------------------------------------------------------------------

void AutomationSession::begin(AutoPort& port, const char* name, bool need_probe) {
  mode_ = Mode::running;
  marker_ = AutoMarker();
  marker_.kind = static_cast<uint8_t>(kind_);
  copy_text(marker_.name, sizeof marker_.name, name);
  marker_.started_unix_ms = port.unix_ms();
  marker_valid_ = true;
  core_.set_off_event(event_name(kOffUnconfirmed));
  last_step_event_ms_ = -1;
  core_.forget_commanded();
  core_.take_front_panel();
  core_.clear_erase_pending();  // this run's marker replaces what an earlier one left
  last_tick_ms_ = -1;
  last_write_ms_ = -1;
  // Stored before the output goes on: a reboot from here on finds it (and switches off).
  port.save_marker(marker_);
  probe_fast_ = need_probe;
  if (need_probe) port.probe_fast(true);
  const AutoCommand& c = kind_ == AutoKind::power ? reg_.last_command() : seq_.last_command();
  for (size_t k = 0; k < c.event_count; ++k) port.event(EventLevel::info, event_name(kStarted), c.events[k].text);
}

AutoCheck AutomationSession::start_program(AutoPort& port, const Program& p, const SupplyCaps& caps,
                                           const LinkSnapshot& snap) {
  AutoCheck r = check_program(p, caps, snap);
  if (!r.ok) return r;
  kind_ = AutoKind::program;
  refused_ = false;
  seq_.start(snap.now_ms, p, caps);
  const ProgramFacts f = program_facts(p);
  core_.begin_commit_wait(snap.now_ms);
  begin(port, p.name, f.uses_temp);
  return r;
}

AutoCheck AutomationSession::start_regulator(AutoPort& port, const RegulatorConfig& c, const SupplyCaps& caps,
                                             const LinkSnapshot& snap) {
  AutoCheck r = check_regulator(c, caps, snap);
  if (!r.ok) return r;
  kind_ = AutoKind::power;
  refused_ = false;
  reg_.start(snap.now_ms, c, caps);
  bool temp = false, temp_int = false;
  uses_temps(c.abort_if, temp, temp_int);
  core_.begin_commit_wait(snap.now_ms);
  begin(port, reg_.config().name, temp);
  return r;
}

// ---- the engines ----------------------------------------------------------------------------------

AutoCommand AutomationSession::engine_tick(const AutoReading& r, bool write_ready) {
  return kind_ == AutoKind::power ? reg_.tick(r, write_ready) : seq_.tick(r, write_ready);
}

AutoCommand AutomationSession::engine_stop(int64_t now) {
  return kind_ == AutoKind::power ? reg_.stop(now) : seq_.stop(now);
}

AutoCommand AutomationSession::engine_abort(int64_t now, AutoEnd reason, const char* text) {
  return kind_ == AutoKind::power ? reg_.abort(now, reason, text) : seq_.abort(now, reason, text);
}

const AutoStatus& AutomationSession::status() const {
  if (refused_) return refused_status_;
  return kind_ == AutoKind::power ? reg_.status() : seq_.status();
}

// ---- applying commands ------------------------------------------------------------------------------

void AutomationSession::events(AutoPort& port, const AutoCommand& c, int64_t now) {
  for (size_t k = 0; k < c.event_count; ++k) {
    const AutoEvent& e = c.events[k];
    switch (e.kind) {
      case AutoEventKind::info: port.event(EventLevel::info, event_name(kInfo), e.text); break;
      case AutoEventKind::warning: port.event(EventLevel::warning, event_name(kWarning), e.text); break;
      case AutoEventKind::step:
        // A note now and then (kStepEventGapMs): the status and the result table hold every one.
        if (last_step_event_ms_ < 0 || now - last_step_event_ms_ >= kStepEventGapMs) {
          last_step_event_ms_ = now;
          port.event(EventLevel::info, event_name(kStep), e.text);
        }
        break;
      case AutoEventKind::done: port.event(EventLevel::info, event_name(kDone), e.text); break;
      case AutoEventKind::aborted:
        port.event(c.end == AutoEnd::stop ? EventLevel::warning : EventLevel::alarm, event_name(kAborted), e.text);
        break;
    }
  }
}

void AutomationSession::apply(AutoPort& port, const AutoCommand& c, int64_t now, int depth) {
  events(port, c, now);
  const bool running = c.outcome == AutoOutcome::running;
  // The setpoints: while running, and the last ones of a run that ends with the output left on.
  const bool hold_end = c.outcome == AutoOutcome::done && !c.end_off;
  const bool send = c.setpoints_changed && (running || hold_end);
  if (send) {
    char why[160] = "";
    if (core_.send(port, c.setpoints, why, sizeof why, true) != 200) {
      if (depth == 0) {
        // Also for the last write of a "hold" end: the run is then aborted (the engine's abort works
        // from done too), and the output goes off with the STOP-write end.
        port.event(EventLevel::warning, "setpoint_refused", why);
        char text[160];
        TextBuf(text, sizeof text).s("A setpoint was refused: ").s(why);
        apply(port, engine_abort(now, AutoEnd::external, text), now, 1);
        return;
      }
    } else {
      last_write_ms_ = now;
    }
  }
  if (running || c.outcome == AutoOutcome::none) return;
  if (c.end_off) {
    core_.begin_ending(port, now);
    mode_ = Mode::ending;
  } else {
    // "end": "hold": owned until the last setpoints are read back (poll_finishing), then manual.
    mode_ = Mode::finishing;
    finishing_since_ = now;
  }
}

void AutomationSession::poll_finishing(AutoPort& port, const LinkSnapshot& snap, bool owner) {
  const int64_t now = snap.now_ms;
  if (!owner) {  // STOP took the output: the run ends as stopped
    apply(port, engine_abort(now, AutoEnd::stop, "Stopped by STOP or \"output off\"; the output is off."), now);
    return;
  }
  if (port.writes_outstanding() || !snap.status_read_ms || *snap.status_read_ms <= last_write_ms_) {
    if (now - finishing_since_ >= kEndConfirmMs)
      apply(port,
            engine_abort(now, AutoEnd::external,
                         "The supply did not confirm the program's last setpoints within 30 s; the run stopped."),
            now);
    return;
  }
  // A status read sent after the last write, nothing outstanding: it must show what was set,
  // the output state included (a pending overlay forgets an unconfirmed field after a few reads,
  // so V and I matching alone would release an "off" that the supply acknowledged but ignored).
  if (const std::optional<bool> want_on = core_.commanded_on()) {
    if (snap.state == nullptr || !snap.state->output) {
      if (now - finishing_since_ >= kEndConfirmMs)
        apply(port,
              engine_abort(now, AutoEnd::external,
                           "The supply did not confirm the program's last setpoints within 30 s; the run stopped."),
              now);
      return;  // not known yet: wait (within the 30 s)
    }
    if (*snap.state->output != *want_on) {
      apply(port,
            engine_abort(now, AutoEnd::external,
                         *want_on ? "The supply's output is off, not on as the program set it; the run stopped."
                                  : "The supply's output is still on, not off as the program set it; the run stopped."),
            now);
      return;
    }
  }
  if (snap.state != nullptr) {
    if (const std::optional<SessionCore::Mismatch> x = core_.readback(port, snap.state->v_set, snap.state->i_set, false)) {
      char text[160];
      TextBuf(text, sizeof text).s("The supply holds ").f(x->v_read, 2).s(" V and ").f(x->i_read, 2).s(" A, not the ")
          .f(x->v_cmd, 2).s(" V and ").f(x->i_cmd, 2).s(" A that were set; the run stopped.");
      apply(port, engine_abort(now, AutoEnd::external, text), now);
      return;
    }
  }
  release(port);
}

void AutomationSession::release(AutoPort& port) {
  port.release_output();
  if (probe_fast_) port.probe_fast(false);
  probe_fast_ = false;
  if (!core_.erase_pending()) port.erase_marker();  // else: once the output reads off (poll_erase)
  mode_ = Mode::idle;
}

// ---- STOP, failures, aborts -----------------------------------------------------------------------

void AutomationSession::write_failed(AutoPort& port, int64_t now) {
  if (mode_ != Mode::running && mode_ != Mode::finishing) return;
  core_.cancel_commit_wait();
  apply(port, engine_abort(now, AutoEnd::external, "A write to the supply failed; the run stopped."), now);
}

void AutomationSession::abort(AutoPort& port, int64_t now, AutoEnd reason, const char* text) {
  switch (mode_) {
    case Mode::ending: core_.resend_off(port); return;  // the off again, within the same deadline
    case Mode::running:
    case Mode::finishing:
      core_.cancel_commit_wait();  // nothing sent yet: end without a first "on"
      apply(port, engine_abort(now, reason, text), now);
      return;
    case Mode::refuse_pending: refuse(port, now); return;
    case Mode::idle: return;
  }
}

// ---- after a reboot -------------------------------------------------------------------------------

void AutomationSession::stored(const AutoMarker* marker) {
  mode_ = Mode::refuse_pending;
  marker_valid_ = marker != nullptr;
  marker_ = marker != nullptr ? *marker : AutoMarker();
  kind_ = marker != nullptr && marker->kind == static_cast<uint8_t>(AutoKind::power) ? AutoKind::power
                                                                                     : AutoKind::program;
  core_.set_off_event(event_name(kOffUnconfirmed));
}

void AutomationSession::refuse(AutoPort& port, int64_t now) {
  char text[160];
  TextBuf t(text, sizeof text);
  t.s("A ").s(kind_ == AutoKind::power ? "constant-power run" : "program");
  if (marker_valid_ && marker_.name[0] != '\0') t.s(" (\"").s(marker_.name).s("\")");
  t.s(" was running when the controller restarted. Runs do not resume after a restart; the output is switched off.");
  port.event(EventLevel::alarm, event_name(kResumeRefused), text);
  refused_ = true;
  refused_status_ = AutoStatus();
  refused_status_.kind = kind_;
  refused_status_.outcome = AutoOutcome::aborted;
  refused_status_.end = AutoEnd::reboot;
  copy_text(refused_status_.text, sizeof refused_status_.text, text);
  core_.clear_erase_pending();
  const Setpoints cur = port.current();
  if (!cur.on || *cur.on) {
    // Owned until the off is read back; the marker stays until then, so a reboot meanwhile
    // refuses it again.
    core_.begin_ending(port, now);
    mode_ = Mode::ending;
  } else {
    release(port);
  }
}

// ---- the loop -------------------------------------------------------------------------------------

void AutomationSession::poll(AutoPort& port, const LinkSnapshot& snap, bool owner_is_sequence, bool status_read) {
  const int64_t now = snap.now_ms;
  switch (mode_) {
    case Mode::idle:
      if (core_.poll_erase(port, snap)) port.erase_marker();
      return;
    case Mode::refuse_pending:
      // Also when STOP was pressed before the first poll: the off then completes as soon as the
      // STOP write is confirmed (SessionCore::poll_ending, "taken").
      (void)owner_is_sequence;
      refuse(port, now);
      return;
    case Mode::ending:
      if (core_.poll_ending(port, snap, owner_is_sequence) != SessionCore::EndStep::waiting) release(port);
      return;
    case Mode::finishing:
      poll_finishing(port, snap, owner_is_sequence);
      return;
    case Mode::running: break;
  }

  // A front-panel change counts at the next tick, whenever that is.
  core_.note_front_panel(snap.front_panel_change);
  if (core_.awaiting_commit()) {
    if (!owner_is_sequence) {  // STOP before anything was sent
      core_.cancel_commit_wait();
      apply(port, engine_stop(now), now);
      return;
    }
    const SessionCore::Commit commit = core_.poll_commit(port.marker_committed(), now);
    if (commit == SessionCore::Commit::wait) return;
    if (commit == SessionCore::Commit::go_late)
      port.event(EventLevel::warning, event_name(kWarning),
                 "The controller could not store in time that a run owns the output: after a reboot now it would not "
                 "know to switch the output off.");
  }
  // STOP (or anything else that took the output from the sequence source) ends the run.
  if (!owner_is_sequence) {
    apply(port, engine_stop(now), now);
    return;
  }
  if (!status_read && last_tick_ms_ >= 0 && now - last_tick_ms_ < kTickLateMs) return;
  last_tick_ms_ = now;
  const bool settled = !port.writes_outstanding();
  AutoReading r = make_auto_reading(snap, status_read, settled);
  r.front_panel = core_.take_front_panel();
  if (const std::optional<SessionCore::Mismatch> x = core_.readback(port, r.v_set, r.i_set, r.front_panel)) {
    char text[160];
    TextBuf(text, sizeof text).s("The supply holds ").f(x->v_read, 2).s(" V and ").f(x->i_read, 2).s(" A, not the ")
        .f(x->v_cmd, 2).s(" V and ").f(x->i_cmd, 2).s(" A that were set; the run stopped.");
    apply(port, engine_abort(now, AutoEnd::external, text), now);
    return;
  }
  const int64_t gap = kind_ == AutoKind::program && snap.fast_bus ? kAutoWriteGapFastMs : kAutoWriteGapMs;
  const bool write_ready = settled && (last_write_ms_ < 0 || now - last_write_ms_ >= gap);
  apply(port, engine_tick(r, write_ready), now);
}

}  // namespace rdc
