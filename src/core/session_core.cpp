#include "session_core.h"

#include <cmath>

namespace rdc {

int SessionCore::send(OutputPort& port, const Setpoints& want, char* why, size_t len, bool all_fields) {
  Setpoints sp;
  if (all_fields) {
    // Field by field: V and I go out also when the output stays (or goes) off.
    Setpoints v_i = want;
    v_i.on.reset();
    sp = changed_setpoints(v_i, port.current(), port.v_step(), port.i_step());
    const Setpoints cur = port.current();
    if (want.on && !(cur.on && *cur.on == *want.on)) sp.on = want.on;
  } else {
    sp = changed_setpoints(want, port.current(), port.v_step(), port.i_step());
  }
  if (sp.v_set || sp.i_set || sp.on) {
    const int st = port.set_setpoints(sp, why, len);
    if (st != 200) return st;
  }
  if (want.v_set && want.i_set) {
    have_commanded_ = true;
    commanded_v_ = *want.v_set;
    commanded_i_ = *want.i_set;
  }
  if (want.on) commanded_on_ = want.on;
  return 200;
}

std::optional<SessionCore::Mismatch> SessionCore::readback(OutputPort& port, std::optional<float> v_set,
                                                           std::optional<float> i_set, bool front_panel) const {
  if (front_panel || !have_commanded_ || !v_set || !i_set || port.writes_outstanding()) return std::nullopt;
  const float tol_v = 1.5f * port.v_step(), tol_i = 1.5f * port.i_step();
  if (std::fabs(*v_set - commanded_v_) <= tol_v && std::fabs(*i_set - commanded_i_) <= tol_i) return std::nullopt;
  Mismatch m;
  m.v_read = *v_set;
  m.i_read = *i_set;
  m.v_cmd = commanded_v_;
  m.i_cmd = commanded_i_;
  return m;
}

SessionCore::Commit SessionCore::poll_commit(bool committed, int64_t now) {
  if (!await_commit_) return Commit::go;
  if (!committed && now - await_since_ < kCommitWaitMs) return Commit::wait;
  await_commit_ = false;
  return committed ? Commit::go : Commit::go_late;
}

void SessionCore::begin_ending(OutputPort& port, int64_t now) {
  port.stop_write();
  ending_since_ = now;
  stop_done_ms_ = -1;
}

void SessionCore::resend_off(OutputPort& port) {
  port.stop_write();
  stop_done_ms_ = -1;
}

SessionCore::EndStep SessionCore::poll_ending(OutputPort& port, const LinkSnapshot& snap, bool owner) {
  const int64_t now = snap.now_ms;
  if (port.stop_write_pending()) {
    stop_done_ms_ = -1;
  } else if (stop_done_ms_ < 0) {
    stop_done_ms_ = now;
  }
  // STOP from the person took the output: once its STOP write is confirmed, STOP is in charge (also
  // when it is released and the output is switched on by hand, or Local mode follows).
  if (!owner && stop_done_ms_ >= 0) return EndStep::taken;
  // Not owned any more, but the STOP write is still unconfirmed: the same deadline applies (the
  // output is never left on unwatched, whoever took it).
  if (!owner && now - ending_since_ < kEndConfirmMs) return EndStep::waiting;
  const bool read_after = owner && snap.state != nullptr && snap.state->output && snap.status_read_ms &&
                          stop_done_ms_ >= 0 && *snap.status_read_ms > stop_done_ms_;
  if (read_after && !*snap.state->output) return EndStep::confirmed;
  if (read_after && *snap.state->output) {
    // Confirmed, but on again (switched on at the supply): the off again, within the same deadline.
    resend_off(port);
  }
  if (now - ending_since_ >= kEndConfirmMs) {
    // Never left on unwatched: STOP is latched (the person releases it), and what the session
    // stored stays until a status read shows the output off.
    port.latch_stop();
    port.event(EventLevel::alarm, off_event_,
               "The supply did not confirm the output off within 30 s; STOP is now latched.");
    erase_pending_ = true;
    erase_stop_done_ms_ = -1;
    return EndStep::unconfirmed;
  }
  return EndStep::waiting;
}

bool SessionCore::poll_erase(OutputPort& port, const LinkSnapshot& snap) {
  if (!erase_pending_) return false;
  if (port.stop_write_pending()) {
    erase_stop_done_ms_ = -1;
    return false;
  }
  if (erase_stop_done_ms_ < 0) erase_stop_done_ms_ = snap.now_ms;
  if (snap.state != nullptr && snap.state->output && !*snap.state->output && snap.status_read_ms &&
      *snap.status_read_ms > erase_stop_done_ms_) {
    erase_pending_ = false;
    return true;
  }
  return false;
}

}  // namespace rdc
