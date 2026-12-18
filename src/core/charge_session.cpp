#include "charge_session.h"

#include <cmath>
#include <cstring>

#include "text_buf.h"

namespace rdc {

RequestEcho SessionMeta::echo() const {
  RequestEcho e;
  e.terminal = terminal == static_cast<uint8_t>(Terminal::output) ? Terminal::output : Terminal::battery;
  e.storage = storage != 0;
  e.equalize = equalize != 0;
  e.maintain = maintain != 0;
  if (std::isfinite(current_a)) e.current_a = current_a;
  e.finish_by_unix_ms = finish_by_unix_ms;
  return e;
}

void SessionMeta::set_echo(const RequestEcho& e) {
  terminal = static_cast<uint8_t>(e.terminal);
  storage = e.storage ? 1 : 0;
  equalize = e.equalize ? 1 : 0;
  maintain = e.maintain ? 1 : 0;
  current_a = e.current_a ? *e.current_a : NAN;
  finish_by_unix_ms = e.finish_by_unix_ms;
}

Terminal ChargeSession::terminal() const { return meta_.echo().terminal; }

bool ChargeSession::busy_battery(const char* id) const {
  return id != nullptr && id[0] != '\0' && mode_ != Mode::idle && std::strcmp(meta_.battery_id, id) == 0;
}

// ---- start ----------------------------------------------------------------------------------------

CheckResult ChargeSession::start(ChargePort& port, int64_t now, const Battery& b, const Profile& p,
                                 const ChargeOptions& o, const Measurement& rest, const SessionIdentity& id) {
  if (mode_ != Mode::idle) {
    CheckResult busy;
    TextBuf(busy.message, sizeof busy.message).s("A charge is running. Stop it first.");
    return busy;
  }
  CheckResult r = ch_.start(now, b, p, o, rest);
  if (!r.ok) return r;
  mode_ = Mode::running;
  any_ = true;
  meta_ = SessionMeta();
  copy_text(meta_.battery_id, sizeof meta_.battery_id, id.battery_id);
  copy_text(meta_.battery_name, sizeof meta_.battery_name, id.battery_name);
  meta_.set_echo(id.echo);
  // M0 before the session: what an earlier session still has to put back counts as "before".
  if (restore_pending_) {
    meta_.prev_ovp = restore_ovp_;
    meta_.prev_ocp = restore_ocp_;
    restore_pending_ = false;
  } else {
    meta_.prev_ovp = id.prev_ovp ? *id.prev_ovp : NAN;
    meta_.prev_ocp = id.prev_ocp ? *id.prev_ocp : NAN;
  }
  start_unix_ms_ = port.unix_ms();
  meta_.tracker.begin(start_unix_ms_, p.id, rest.v);
  last_v_ = rest.v;
  last_i_.reset();
  have_backstop_ = false;
  not_set_ = 0;
  wrote_protection_ = false;
  have_commanded_ = false;
  last_tick_ms_ = now;
  panel_latch_ = false;
  erase_pending_ = false;  // this session's saves replace what an earlier one left
  // Stored before the output goes on: a reboot from here on finds the session. The first command
  // (backstop, setpoints, "on") waits until the save is committed (poll()).
  save(port, now);
  port.battery_fast(true);
  await_commit_ = true;
  await_since_ = now;
  if (port.save_committed()) {
    await_commit_ = false;
    apply(port, ch_.last_command(), Call::start, now);
  }
  return r;
}

// ---- applying commands ------------------------------------------------------------------------------

void ChargeSession::events(ChargePort& port, const ChargeCommand& c, Call call) {
  for (size_t k = 0; k < c.event_count; ++k) {
    const ChargeEvent& e = c.events[k];
    const char* name = "charge_info";
    EventLevel level = EventLevel::info;
    switch (e.kind) {
      case ChargeEventKind::phase: name = "charge_phase"; break;
      case ChargeEventKind::ir: name = "charge_ir"; break;
      case ChargeEventKind::warning:
        name = "charge_warning";
        level = EventLevel::warning;
        break;
      case ChargeEventKind::done: name = "charge_done"; break;
      case ChargeEventKind::aborted:
        name = "charge_aborted";
        level = c.abort == AbortReason::stop ? EventLevel::warning : EventLevel::alarm;
        break;
      case ChargeEventKind::info:
        name = call == Call::start ? "charge_started" : call == Call::resume ? "charge_resumed" : "charge_info";
        break;
    }
    port.event(level, name, e.text);
  }
}

void ChargeSession::apply(ChargePort& port, const ChargeCommand& c, Call call, int64_t now, int depth) {
  events(port, c, call);
  const bool running = c.outcome == ChargeOutcome::running;
  char why[120] = "";
  char text[160];
  if (c.backstop_changed && call != Call::stop) {
    backstop_ = c.backstop;
    have_backstop_ = true;
    const BackstopWrite w = port.model_known() ? plan_backstop(c.backstop, port.ovp_ceiling(), port.ocp_ceiling())
                                               : BackstopWrite();
    not_set_ = w.not_set;
    if (running && (w.ovp_v || w.ocp_a)) {
      // OVP must cover the new voltage, OCP the new current (they are written first).
      Setpoints against = port.current();
      if (c.setpoints.v_set) against.v_set = c.setpoints.v_set;
      if (c.setpoints.i_set) against.i_set = c.setpoints.i_set;
      const int st = port.model_known() ? port.set_protection(w.ovp_v, w.ocp_a, against, why, sizeof why) : 409;
      if (st == 200) {
        wrote_protection_ = true;
      } else if (depth == 0) {
        TextBuf(text, sizeof text).s("The supply's OVP and OCP could not be set as a backstop: ")
            .s(port.model_known() ? why : "the model is not known.");
        apply(port, ch_.abort(now, AbortReason::external, text), call, now, 1);
        return;
      }
    }
  }
  if (c.setpoints_changed && call != Call::stop && running) {
    const Setpoints sp = changed_setpoints(c.setpoints, port.current(), port.v_step(), port.i_step());
    if (sp.v_set || sp.i_set || sp.on) {
      const int st = port.set_setpoints(sp, why, sizeof why);
      if (st != 200) {
        if (depth == 0) {
          port.event(EventLevel::warning, "setpoint_refused", why);
          apply(port, ch_.abort(now, AbortReason::external, why), call, now, 1);
          return;
        }
      }
    }
    if (c.setpoints.v_set && c.setpoints.i_set) {
      have_commanded_ = true;
      commanded_v_ = *c.setpoints.v_set;
      commanded_i_ = *c.setpoints.i_set;
    }
  }
  if (!running && c.outcome != ChargeOutcome::none) {
    end(port, now);
    return;
  }
  if (running && call != Call::start) {
    const bool phase_changed = ch_.phase() != saved_phase_ || ch_.status().stage_index != saved_stage_;
    if (call == Call::resume || phase_changed || now - last_save_ms_ >= kSaveMs) save(port, now);
  }
}

void ChargeSession::save(ChargePort& port, int64_t now) {
  meta_.saved_unix_ms = port.unix_ms();
  meta_.version = SessionMeta::kVersion;
  meta_.size = sizeof(SessionMeta);
  port.save(ch_.save(now), meta_);
  last_save_ms_ = now;
  saved_phase_ = ch_.phase();
  saved_stage_ = ch_.status().stage_index;
}

// ---- the end ----------------------------------------------------------------------------------------

void ChargeSession::end(ChargePort& port, int64_t now) {
  const SessionSummary sum = meta_.tracker.finish(ch_.status(), port.unix_ms());
  start_unix_ms_ = sum.started_unix_ms;
  port.history(meta_.battery_id, sum);
  // Stored as ended: a reboot before the off is confirmed refuses it (and switches off).
  save(port, now);
  restore_ovp_ = meta_.prev_ovp;
  restore_ocp_ = meta_.prev_ocp;
  begin_ending(port, now);
}

void ChargeSession::begin_ending(ChargePort& port, int64_t now) {
  port.stop_write();
  mode_ = Mode::ending;
  ending_since_ = now;
  stop_done_ms_ = -1;
}

void ChargeSession::resend_off(ChargePort& port) {
  // The off again, within the same end: the 30 s deadline of begin_ending() keeps running, so
  // retries can never postpone the STOP latch.
  port.stop_write();
  stop_done_ms_ = -1;
}

void ChargeSession::release(ChargePort& port) {
  port.release_output();
  port.battery_fast(false);
  if (!erase_pending_) port.erase();  // else: once the output reads off (poll_erase)
  mode_ = Mode::idle;
  meta_.tracker.clear();
  if (wrote_protection_) {
    if (std::isfinite(restore_ovp_) && std::isfinite(restore_ocp_)) {
      restore_pending_ = true;
      restore_protection(port);
    } else {
      port.event(EventLevel::warning, "charge_warning",
                 "The supply's OVP and OCP keep the charger's values: their values from before the charge were not "
                 "known. Set them again if you need others.");
    }
  }
  wrote_protection_ = false;
}

void ChargeSession::restore_protection(ChargePort& port) {
  if (!restore_pending_ || !port.model_known()) return;  // tried again at the next poll
  restore_pending_ = false;
  char why[120];
  if (port.set_protection(restore_ovp_, restore_ocp_, port.current(), why, sizeof why) != 200) {
    char text[200];
    TextBuf(text, sizeof text).s("The supply's OVP and OCP keep the charger's values; the ones from before the charge "
                                 "could not be put back: ").s(why);
    port.event(EventLevel::warning, "charge_warning", text);
  }
}

void ChargeSession::poll_ending(ChargePort& port, const LinkSnapshot& snap, bool owner_is_charger) {
  const int64_t now = snap.now_ms;
  if (port.stop_write_pending()) {
    stop_done_ms_ = -1;
  } else if (stop_done_ms_ < 0) {
    stop_done_ms_ = now;
  }
  // STOP from the person took the output: once its STOP write is confirmed, STOP is in charge (also
  // when it is released and the output is switched on by hand, or Local mode follows).
  if (!owner_is_charger) {
    if (stop_done_ms_ >= 0) release(port);
    return;
  }
  const bool read_after = snap.state != nullptr && snap.state->output && snap.status_read_ms && stop_done_ms_ >= 0 &&
                          *snap.status_read_ms > stop_done_ms_;
  if (read_after && !*snap.state->output) {
    release(port);
    return;
  }
  if (read_after && *snap.state->output) {
    // Confirmed, but on again (switched on at the supply): the off again, within the same deadline.
    resend_off(port);
  }
  if (now - ending_since_ >= kEndConfirmMs) {
    // Never left on unwatched: STOP is latched (the person releases it), and the stored session
    // stays until a status read shows the output off.
    port.latch_stop();
    port.event(EventLevel::alarm, "charge_off_unconfirmed",
               "The supply did not confirm the output off within 30 s; STOP is now latched.");
    erase_pending_ = true;
    erase_stop_done_ms_ = -1;
    release(port);
  }
}

void ChargeSession::poll_erase(ChargePort& port, const LinkSnapshot& snap) {
  if (!erase_pending_) return;
  if (port.stop_write_pending()) {
    erase_stop_done_ms_ = -1;
    return;
  }
  if (erase_stop_done_ms_ < 0) erase_stop_done_ms_ = snap.now_ms;
  if (snap.state != nullptr && snap.state->output && !*snap.state->output && snap.status_read_ms &&
      *snap.status_read_ms > erase_stop_done_ms_) {
    erase_pending_ = false;
    port.erase();
  }
}

// ---- STOP, failures, aborts -----------------------------------------------------------------------

void ChargeSession::write_failed(ChargePort& port, int64_t now) {
  if (mode_ != Mode::running) return;
  apply(port, ch_.abort(now, AbortReason::external, "A write to the supply failed; the charge stopped."), Call::tick,
        now);
}

void ChargeSession::abort(ChargePort& port, int64_t now, AbortReason reason, const char* text) {
  if (mode_ == Mode::ending) {
    // The off again (e.g. "output off" or "stop" while the end waits for its read-back), within
    // the same deadline.
    resend_off(port);
    return;
  }
  if (mode_ == Mode::running && await_commit_) {
    // Nothing was sent yet: end without a first "on".
    await_commit_ = false;
  }
  if (mode_ == Mode::running) {
    apply(port, ch_.abort(now, reason, text), Call::tick, now);
  } else if (mode_ == Mode::resume_pending) {
    char t[160];
    TextBuf(t, sizeof t).s("The charge was not resumed: ").s(text);
    refuse(port, now, t, true);
  }
}

bool ChargeSession::verify_setpoints(ChargePort& port, const Measurement& m, int64_t now) {
  // A front-panel change is the engine's own abort (with its own reason and sentence).
  if (m.front_panel_change || !have_commanded_ || !m.v_set || !m.i_set || port.writes_outstanding()) return true;
  const float tol_v = 1.5f * port.v_step(), tol_i = 1.5f * port.i_step();
  if (std::fabs(*m.v_set - commanded_v_) <= tol_v && std::fabs(*m.i_set - commanded_i_) <= tol_i) return true;
  char text[160];
  TextBuf(text, sizeof text).s("The supply holds ").f(*m.v_set, 2).s(" V and ").f(*m.i_set, 2).s(" A, not the ")
      .f(commanded_v_, 2).s(" V and ").f(commanded_i_, 2).s(" A the charger set; the charge stopped.");
  apply(port, ch_.abort(now, AbortReason::external, text), Call::tick, now);
  return false;
}

// ---- resume ---------------------------------------------------------------------------------------

void ChargeSession::stored(const SessionState* state, const SessionMeta* meta, const char* invalid_text) {
  mode_ = Mode::resume_pending;
  have_saved_ = state != nullptr;
  have_meta_ = meta != nullptr;
  if (state != nullptr) saved_ = *state;
  meta_ = meta != nullptr ? *meta : SessionMeta();
  invalid_[0] = '\0';
  if (invalid_text != nullptr && invalid_text[0] != '\0') {
    copy_text(invalid_, sizeof invalid_, invalid_text);
  } else if (!have_saved_ || !have_meta_) {
    copy_text(invalid_, sizeof invalid_, "The charge was not resumed: it was stored incompletely.");
  }
  restore_ovp_ = meta_.prev_ovp;
  restore_ocp_ = meta_.prev_ocp;
  // The session may have set OVP/OCP before the reboot.
  wrote_protection_ = have_meta_;
  resume_poll_ms_ = -kResumePollMs;
}

void ChargeSession::refuse(ChargePort& port, int64_t now, const char* text, bool switch_off) {
  port.event(EventLevel::alarm, "charge_resume_refused", text);
  if (have_saved_ && have_meta_) {
    const ChargeStatus st = status_from_saved(saved_, AbortReason::resume_refused, text);
    port.history(meta_.battery_id, meta_.tracker.finish(st, port.unix_ms()));
  }
  const Setpoints cur = port.current();
  if (switch_off && (!cur.on || *cur.on)) {
    // Owned until the off is read back; the stored session stays until then, marked as ended, so
    // a reboot meanwhile refuses it again (and switches off) instead of resuming it.
    if (have_saved_ && have_meta_) {
      SessionState ended = saved_;
      ended.phase = ChargePhase::aborted;
      port.save(ended, meta_);
    }
    begin_ending(port, now);
  } else {
    release(port);
  }
}

void ChargeSession::resume_step(ChargePort& port, const LinkSnapshot& snap) {
  const int64_t now = snap.now_ms;
  if (now - resume_poll_ms_ < kResumePollMs) return;
  resume_poll_ms_ = now;
  if (invalid_[0] != '\0') {
    refuse(port, now, invalid_, true);
    return;
  }
  const Terminal term = terminal();
  const Measurement m = make_measurement(snap, term);
  ResumeInputs in;
  in.saved_unix_ms = meta_.saved_unix_ms;
  in.now_unix_ms = port.unix_ms();
  in.uptime_ms = now;
  in.readings_ready = port.model_known() && m.link_ok && m.v && m.i && m.output_on && m.v_set && m.i_set;
  const ResumeDecision d = decide_resume(in);
  if (d.step == ResumeStep::wait) return;
  if (d.step == ResumeStep::refuse) {
    refuse(port, now, d.text, true);
    return;
  }
  Profile p;
  if (!find_builtin_profile(saved_.profile_id, p)) {
    refuse(port, now, "The charge was not resumed: its profile is not built in any more.", true);
    return;
  }
  const CheckResult r = ch_.resume(now, saved_, p, m, d.off_ms);
  if (!r.ok) {
    refuse(port, now, r.message, true);
    return;
  }
  mode_ = Mode::running;
  any_ = true;
  start_unix_ms_ = meta_.tracker.start_unix_ms();
  last_v_ = m.v;
  last_i_ = m.i;
  have_backstop_ = false;
  have_commanded_ = false;
  last_tick_ms_ = now;
  port.battery_fast(true);
  apply(port, ch_.last_command(), Call::resume, now);
}

// ---- the loop -------------------------------------------------------------------------------------

void ChargeSession::poll(ChargePort& port, const LinkSnapshot& snap, bool owner_is_charger, bool status_read) {
  const int64_t now = snap.now_ms;
  switch (mode_) {
    case Mode::idle:
      restore_protection(port);
      poll_erase(port, snap);
      return;

    case Mode::resume_pending:
      if (!owner_is_charger) {
        refuse(port, now, "The charge was not resumed: STOP was pressed.", false);  // STOP switched off
      } else {
        resume_step(port, snap);
      }
      return;

    case Mode::ending:
      poll_ending(port, snap, owner_is_charger);
      return;

    case Mode::running:
      break;
  }

  // A front-panel change counts at the next tick, whenever that is: the caller clears its flag
  // after every poll.
  if (snap.front_panel_change) panel_latch_ = true;
  if (await_commit_) {
    if (!owner_is_charger) {  // STOP before anything was sent
      await_commit_ = false;
      apply(port, ch_.stop(now), Call::stop, now);
      return;
    }
    const bool committed = port.save_committed();
    if (!committed && now - await_since_ < kCommitWaitMs) return;
    await_commit_ = false;
    if (!committed)
      port.event(EventLevel::warning, "charge_warning",
                 "The charge could not be saved in the controller's memory in time: this charge cannot resume after "
                 "a reboot.");
    last_tick_ms_ = now;
    apply(port, ch_.last_command(), Call::start, now);
    return;
  }
  // STOP (or anything else that took the output from the charger) ends the session.
  if (!owner_is_charger) {
    apply(port, ch_.stop(now), Call::stop, now);
    return;
  }
  const int64_t since = now - last_tick_ms_;
  if (since < kTickMs || (!status_read && since < kTickLateMs)) return;
  last_tick_ms_ = now;
  Measurement m = make_measurement(snap, terminal());
  m.front_panel_change = panel_latch_;
  panel_latch_ = false;
  meta_.tracker.observe(m);
  if (m.v) last_v_ = m.v;
  if (m.i) last_i_ = m.i;
  if (!verify_setpoints(port, m, now)) return;
  apply(port, ch_.tick(now, m), Call::tick, now);
}

}  // namespace rdc
