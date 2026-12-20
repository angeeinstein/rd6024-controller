#include "auto_off.h"

#include <cmath>

#include "events.h"  // copy_text
#include "text_buf.h"

namespace rdc {

namespace {

bool positive(const std::optional<float>& x) { return x && std::isfinite(*x) && *x > 0; }

}  // namespace

bool AutoOffWatcher::arm(const AutoOffConfig& c, int64_t now_unix_ms, const SupplyCaps& caps, char* why, size_t len) {
  TextBuf t(why, len);
  if (state_ == State::off_sent) {
    // The last auto-off is still being confirmed: its STOP retries and 30 s deadline must finish.
    t.s("The output is still being switched off by the last auto-off; try again once it reads off.");
    return false;
  }
  if (!c.any()) {
    t.s("Choose at least one condition for the auto-off.");
    return false;
  }
  if (c.i_below_a && (!positive(c.i_below_a) || *c.i_below_a > caps.i_max)) {
    t.s("The current must be above 0 and at most ").n(caps.i_max).s(" A.");
    return false;
  }
  if (c.i_below_a && (c.i_below_for_ms < 1000 || c.i_below_for_ms > 24LL * 3600 * 1000)) {
    t.s("\"For\" must be from 1 s to 24 h: the current is near 0 for a moment whenever the output comes on.");
    return false;
  }
  if ((c.ah_above && !positive(c.ah_above)) || (c.wh_above && !positive(c.wh_above))) {
    t.s("Ah and Wh must be above 0.");
    return false;
  }
  if (c.v_above && (!positive(c.v_above) || *c.v_above > caps.v_max * 1.1f)) {
    t.s("The voltage must be above 0 and at most ").n(caps.v_max * 1.1f).s(" V.");
    return false;
  }
  if (c.temp_above_c && !(std::isfinite(*c.temp_above_c) && *c.temp_above_c >= kProbeMinC && *c.temp_above_c <= kProbeMaxC)) {
    t.s("The temperature must be from -40 to 125 \xC2\xB0" "C (what the probe can read).");
    return false;
  }
  if (c.at_unix_ms && now_unix_ms <= 0) {
    t.s("The controller's clock is not set, so it cannot switch off at a time of day.");
    return false;
  }
  if (c.at_unix_ms && *c.at_unix_ms <= now_unix_ms) {
    t.s("That time has already passed.");
    return false;
  }
  if (c.on_for_ms && (*c.on_for_ms < 1000 || *c.on_for_ms > 30LL * 24 * 3600 * 1000)) {
    t.s("The time must be from 1 s to 30 days.");
    return false;
  }
  cfg_ = c;
  restore_pending_ = false;  // the person's new choice replaces what was stored before a reboot
  rearmed_ = false;
  i_watch_.reset();          // the current condition may be another one now: its time starts again
  changed();
  if (state_ == State::watching) {
    // Changed while it watches the output: only the conditions change. The time on and the counts
    // go on, so "off after 2 h" set again after 1 h 50 min means 10 more minutes, not 2 hours.
    copy_text(text_, sizeof text_,
              "Changed while watching: the time on and the Ah and Wh counted since the output came on are kept.");
    return true;
  }
  state_ = State::armed;
  energy_.reset();
  base_ah_ = base_wh_ = 0;
  base_missed_ms_ = 0;
  last_v_ = last_i_ = 0;
  last_reading_ms_ = -1;
  blind_warned_ = false;
  copy_text(text_, sizeof text_, "Armed: it starts watching when the output is on.");
  return true;
}

void AutoOffWatcher::disarm() {
  if (state_ == State::off_sent) return;  // the off is on its way; it finishes by itself
  if (state_ != State::disarmed || restore_pending_) changed();
  state_ = State::disarmed;
  restore_pending_ = false;
  rearmed_ = false;
  copy_text(text_, sizeof text_, "");
}

void AutoOffWatcher::start_watching(int64_t now) {
  state_ = State::watching;
  on_since_ = now;
  energy_.reset();
  base_ah_ = base_wh_ = 0;
  base_missed_ms_ = 0;
  last_v_ = last_i_ = 0;
  i_watch_.reset();
  last_reading_ms_ = now;
  blind_warned_ = false;
  changed();
  copy_text(text_, sizeof text_, "Watching the output.");
}

void AutoOffWatcher::fire(OutputPort& port, int64_t now, const char* why) {
  char text[160];
  TextBuf(text, sizeof text).s(why).s("; the output was switched off.");
  port.stop_write();
  port.event(EventLevel::info, "autooff_fired", text);
  copy_text(text_, sizeof text_, text);
  state_ = State::off_sent;
  rearmed_ = false;
  changed();
  fired_ms_ = now;
  stop_done_ms_ = -1;
  unconfirmed_ = false;
}

// ---- D15: stored over a reboot ------------------------------------------------------------------

namespace {

bool step_apart(const std::optional<float>& a, const std::optional<float>& b, float step, float steps) {
  if (!a || !b) return a.has_value() != b.has_value();
  return std::fabs(*a - *b) > steps * step;
}

AutoOffConfig config_of(const AutoOffSaved& sv) {
  AutoOffConfig c;
  if (sv.has & AutoOffSaved::kHasIBelow) c.i_below_a = sv.i_below_a;
  c.i_below_for_ms = sv.i_below_for_ms;
  if (sv.has & AutoOffSaved::kHasAh) c.ah_above = sv.ah_above;
  if (sv.has & AutoOffSaved::kHasWh) c.wh_above = sv.wh_above;
  if (sv.has & AutoOffSaved::kHasV) c.v_above = sv.v_above;
  if (sv.has & AutoOffSaved::kHasTemp) c.temp_above_c = sv.temp_above_c;
  if (sv.has & AutoOffSaved::kHasAt) c.at_unix_ms = sv.at_unix_ms;
  if (sv.has & AutoOffSaved::kHasOnFor) c.on_for_ms = sv.on_for_ms;
  return c;
}

}  // namespace

bool AutoOffWatcher::save_due(int64_t now_ms) const {
  if (restore_pending_) return false;  // the stored record stays until it is decided
  if (revision_ != saved_revision_) return true;
  return state_ == State::watching && (saved_ms_ < 0 || now_ms - saved_ms_ >= kSaveEveryMs);
}

void AutoOffWatcher::mark_saved(int64_t now_ms) { mark_saved(now_ms, revision_); }

void AutoOffWatcher::mark_saved(int64_t now_ms, uint32_t revision) {
  // A record handed over at `revision` is in NVS. A change since then keeps save_due() true.
  saved_revision_ = revision;
  saved_ms_ = now_ms;
}

AutoOffSaved AutoOffWatcher::save(int64_t now_ms, int64_t now_unix_ms) const {
  AutoOffSaved s;
  s.state = static_cast<uint8_t>(state_);
  if (cfg_.i_below_a) {
    s.has |= AutoOffSaved::kHasIBelow;
    s.i_below_a = *cfg_.i_below_a;
  }
  s.i_below_for_ms = cfg_.i_below_for_ms;
  if (cfg_.ah_above) {
    s.has |= AutoOffSaved::kHasAh;
    s.ah_above = *cfg_.ah_above;
  }
  if (cfg_.wh_above) {
    s.has |= AutoOffSaved::kHasWh;
    s.wh_above = *cfg_.wh_above;
  }
  if (cfg_.v_above) {
    s.has |= AutoOffSaved::kHasV;
    s.v_above = *cfg_.v_above;
  }
  if (cfg_.temp_above_c) {
    s.has |= AutoOffSaved::kHasTemp;
    s.temp_above_c = *cfg_.temp_above_c;
  }
  if (cfg_.at_unix_ms) {
    s.has |= AutoOffSaved::kHasAt;
    s.at_unix_ms = *cfg_.at_unix_ms;
  }
  if (cfg_.on_for_ms) {
    s.has |= AutoOffSaved::kHasOnFor;
    s.on_for_ms = *cfg_.on_for_ms;
  }
  if (now_unix_ms > 0) {
    s.saved_unix_ms = now_unix_ms;
    if (state_ == State::watching) s.on_since_unix_ms = now_unix_ms - (now_ms - on_since_);
  }
  s.ah = ah();
  s.wh = wh();
  s.missed_ms = missed_ms();
  s.v_set = last_v_set_.value_or(NAN);
  s.i_set = last_i_set_.value_or(NAN);
  s.v = last_v_;
  s.i = last_i_;
  return s;
}

void AutoOffWatcher::stored(const AutoOffSaved* saved) {
  restore_pending_ = true;
  have_saved_ = saved != nullptr && saved->version == AutoOffSaved::kVersion && saved->size == sizeof(AutoOffSaved);
  saved_ = have_saved_ ? *saved : AutoOffSaved();
  restore_since_ = -1;
  rearmed_ = false;
  state_ = State::disarmed;
  copy_text(text_, sizeof text_,
            "After the restart: deciding whether the auto-off is armed again (waiting for the clock and a reading of "
            "the supply).");
}

void AutoOffWatcher::not_rearmed(OutputPort& port, const char* why) {
  restore_pending_ = false;
  state_ = State::disarmed;
  changed();  // the stored record goes
  char text[160];
  TextBuf(text, sizeof text).s("The auto-off was not armed again after the restart: ").s(why).s(".");
  port.event(EventLevel::warning, "autooff_not_rearmed", text);
  copy_text(text_, sizeof text_, text);
}

void AutoOffWatcher::poll_restore(OutputPort& port, const LinkSnapshot& snap, bool manual, bool status_read) {
  const int64_t now = snap.now_ms;
  if (restore_since_ < 0) restore_since_ = now;
  const bool waited = now - restore_since_ >= kRestoreWaitMs;
  if (!have_saved_) {
    not_rearmed(port, "what was stored could not be read");
    return;
  }
  const AutoOffSaved& sv = saved_;
  if (sv.state == static_cast<uint8_t>(State::off_sent)) {
    // It had fired, and the off was not confirmed yet when the controller restarted: switch off
    // now, whatever the clock and the readings say, and confirm it as any off (30 s, then STOP).
    cfg_ = config_of(sv);
    restore_pending_ = false;
    const char* text =
        "The auto-off had switched the output off just before the controller restarted, but the supply had not "
        "confirmed it; the output is switched off again.";
    port.stop_write();
    port.event(EventLevel::info, "autooff_fired", text);
    copy_text(text_, sizeof text_, text);
    state_ = State::off_sent;
    fired_ms_ = now;
    stop_done_ms_ = -1;
    unconfirmed_ = false;
    changed();
    return;
  }
  if (sv.state != static_cast<uint8_t>(State::watching)) {
    not_rearmed(port, "the output was off or not in manual control at the restart, so it was not watching");
    return;
  }
  if (sv.on_since_unix_ms <= 0 || sv.saved_unix_ms <= 0) {
    not_rearmed(port, "the controller's clock was not set before the restart, so its times cannot go on");
    return;
  }
  const int64_t unix_now = port.unix_ms();
  const AutoReading r = make_auto_reading(snap, status_read, true);
  // A status read sent after the decision began (at boot every read is; this also never decides
  // on a value cached from before).
  const bool seen = r.output_on && r.v_set && r.i_set && snap.status_read_ms && *snap.status_read_ms > restore_since_;
  if (unix_now <= 0 || !seen) {
    if (!waited) return;
    not_rearmed(port, unix_now <= 0 ? "the controller's clock was not set within 60 s after the restart"
                                    : "there was no reading of the supply within 60 s after the restart");
    return;
  }
  if (!manual) {
    not_rearmed(port, "a program, constant power or a charge controls the output after the restart");
    return;
  }
  if (!*r.output_on) {
    not_rearmed(port, "the output is off now");
    return;
  }
  const std::optional<float> v_was = std::isfinite(sv.v_set) ? std::optional<float>(sv.v_set) : std::nullopt;
  const std::optional<float> i_was = std::isfinite(sv.i_set) ? std::optional<float>(sv.i_set) : std::nullopt;
  if (step_apart(v_was, r.v_set, port.v_step(), 1.5f) || step_apart(i_was, r.i_set, port.i_step(), 1.5f)) {
    char why[140];
    TextBuf w(why, sizeof why);
    w.s("the setpoints changed (");
    if (v_was && i_was) w.f(*v_was, 2).s(" V and ").f(*i_was, 3).s(" A before, ");
    w.f(*r.v_set, 2).s(" V and ").f(*r.i_set, 3).s(" A now)");
    not_rearmed(port, why);
    return;
  }
  // Armed again, where it was: the time off counts for on_for, and Ah and Wh go on at the last
  // current and voltage over the time since the save.
  cfg_ = config_of(sv);
  const int64_t gap = unix_now > sv.saved_unix_ms ? unix_now - sv.saved_unix_ms : 0;
  const int64_t on_for = unix_now > sv.on_since_unix_ms ? unix_now - sv.on_since_unix_ms : 0;
  const double i_last = std::isfinite(sv.i) && sv.i > 0 ? sv.i : 0.0;
  const double v_last = std::isfinite(sv.v) && sv.v > 0 ? sv.v : 0.0;
  state_ = State::watching;
  on_since_ = now - on_for;
  energy_.reset();
  base_ah_ = (std::isfinite(sv.ah) ? sv.ah : 0.0f) + static_cast<float>(i_last * static_cast<double>(gap) / 3.6e6);
  base_wh_ = (std::isfinite(sv.wh) ? sv.wh : 0.0f) +
             static_cast<float>(v_last * i_last * static_cast<double>(gap) / 3.6e6);
  base_missed_ms_ = sv.missed_ms > 0 ? sv.missed_ms : 0;
  i_watch_.reset();
  last_reading_ms_ = now;
  blind_warned_ = false;
  last_v_set_ = r.v_set;
  last_i_set_ = r.i_set;
  // The last reading: the deciding one when it has V and I, else what was stored, so a record
  // saved right after the re-arm (and a second reboot within the minute) counts on at that current.
  last_v_ = r.v && r.i ? *r.v : static_cast<float>(v_last);
  last_i_ = r.v && r.i ? *r.i : static_cast<float>(i_last);
  restore_pending_ = false;
  rearmed_ = true;
  changed();
  char text[160];
  TextBuf t(text, sizeof text);
  t.s("The auto-off was armed again after the restart: the output is still on at ").f(*r.v_set, 2).s(" V and ")
      .f(*r.i_set, 3).s(" A, on for ").dur_ms(on_for).s(", ").f(ah(), 3).s(" Ah and ").f(wh(), 2)
      .s(" Wh counted.");
  port.event(EventLevel::info, "autooff_rearmed", text);
  copy_text(text_, sizeof text_, text);
}

void AutoOffWatcher::poll(OutputPort& port, const LinkSnapshot& snap, bool manual, bool status_read) {
  const int64_t now = snap.now_ms;
  if (restore_pending_) {
    poll_restore(port, snap, manual, status_read);
    return;
  }
  if (state_ == State::off_sent) {
    if (port.stop_write_pending()) {
      stop_done_ms_ = -1;
    } else if (stop_done_ms_ < 0) {
      stop_done_ms_ = now;
    }
    // Done only once a status read sent after the confirmed STOP write shows the output off. An
    // acknowledged write the supply ignored still reads on: the off again (within the same 30 s).
    if (stop_done_ms_ >= 0 && snap.status_read_ms && *snap.status_read_ms > stop_done_ms_ && snap.state != nullptr &&
        snap.state->output) {
      if (!*snap.state->output) {
        state_ = State::disarmed;
        changed();
        return;
      }
      port.stop_write();
      stop_done_ms_ = -1;
    }
    if (now - fired_ms_ >= kConfirmMs && !unconfirmed_) {
      // Latched once, with one alarm. The latch is only in RAM, so the watcher stays off_sent and
      // its record stays stored: a reboot before the supply reads off switches it off again. The
      // off keeps going out (above) until a status read after a confirmed STOP write shows it off.
      unconfirmed_ = true;
      port.latch_stop();
      const char* text =
          "Auto-off: no confirmed off within 30 s, so STOP is now latched. The supply has not confirmed the off; it is "
          "sent again until it reads off.";
      port.event(EventLevel::alarm, "autooff_unconfirmed", text);
      copy_text(text_, sizeof text_, text);
    }
    return;
  }
  if (!armed()) return;
  const AutoReading r = make_auto_reading(snap, status_read, true);
  if (!manual) {
    if (state_ == State::watching) {
      state_ = State::armed;
      changed();
      copy_text(text_, sizeof text_, "Paused: an engine controls the output.");
    }
    return;
  }
  if (r.output_on) {
    if (*r.output_on && state_ == State::armed) start_watching(now);
    if (!*r.output_on && state_ == State::watching) {
      state_ = State::armed;
      changed();
      copy_text(text_, sizeof text_, "Armed: it starts watching when the output is on.");
    }
  }
  if (state_ != State::watching) return;

  // D15: the setpoints are part of what a re-arm compares, so a change the person makes while it
  // watches is stored at once. (Only then: while an engine owns the output the watcher is paused,
  // and the engine's own setpoint changes, up to two a second, must not wear the flash.)
  if (r.v_set && r.i_set) {
    if (step_apart(last_v_set_, r.v_set, port.v_step(), 0.5f) || step_apart(last_i_set_, r.i_set, port.i_step(), 0.5f))
      changed();
    last_v_set_ = r.v_set;
    last_i_set_ = r.i_set;
  }

  if (r.new_status && r.output_on) energy_.sample(now, *r.output_on, r.v.value_or(NAN), r.i.value_or(NAN));
  if (r.new_status && r.output_on && *r.output_on && r.v && r.i) {
    last_v_ = *r.v;
    last_i_ = *r.i;
  }
  if (r.v && r.i) {
    last_reading_ms_ = now;
    blind_warned_ = false;
  } else if (now - last_reading_ms_ >= kBlindWarnMs && !blind_warned_) {
    blind_warned_ = true;
    port.event(EventLevel::warning, "autooff_warning",
               "Auto-off has no readings from the supply. Its current, energy, voltage and temperature conditions "
               "wait for readings; its timer and clock time still switch off.");
  }

  char why[160];
  TextBuf w(why, sizeof why);
  if (cfg_.on_for_ms && now - on_since_ >= *cfg_.on_for_ms) {
    w.s("The output was on for ").dur_ms(*cfg_.on_for_ms).s(", the time set");
    fire(port, now, why);
    return;
  }
  if (cfg_.at_unix_ms) {
    const int64_t unix_now = port.unix_ms();
    if (unix_now > 0 && unix_now >= *cfg_.at_unix_ms) {
      w.s("The switch-off time set was reached");
      fire(port, now, why);
      return;
    }
  }
  if (cfg_.v_above && r.new_status && r.v && *r.v > *cfg_.v_above) {
    w.s("The voltage was ").n(*r.v).s(" V, above the ").n(*cfg_.v_above).s(" V set");
    fire(port, now, why);
    return;
  }
  if (cfg_.temp_above_c && r.temp_c && *r.temp_c > *cfg_.temp_above_c) {
    w.s("The probe read ").n(*r.temp_c).s(" \xC2\xB0" "C, above the ").n(*cfg_.temp_above_c).s(" \xC2\xB0" "C set");
    fire(port, now, why);
    return;
  }
  if (cfg_.i_below_a) {
    Condition c;
    c.what = Quantity::i;
    c.above = false;
    c.value = *cfg_.i_below_a;
    c.for_ms = cfg_.i_below_for_ms;
    if (i_watch_.update(c, r, 0, 0)) {
      w.s("The current stayed below ").n(*cfg_.i_below_a).s(" A for ").dur_ms(cfg_.i_below_for_ms);
      if (i_watch_.last()) w.s(" (last ").n(*i_watch_.last()).s(" A)");
      fire(port, now, why);
      return;
    }
  }
  if (cfg_.ah_above && ah() > *cfg_.ah_above) {
    w.f(ah(), 3).s(" Ah went out since the output came on, more than the ").n(*cfg_.ah_above).s(" Ah set");
    fire(port, now, why);
    return;
  }
  if (cfg_.wh_above && wh() > *cfg_.wh_above) {
    w.f(wh(), 2).s(" Wh went out since the output came on, more than the ").n(*cfg_.wh_above).s(" Wh set");
    fire(port, now, why);
    return;
  }
  TextBuf st(text_, sizeof text_);
  st.s("Watching: on for ").dur_ms(now - on_since_).s(", ").f(ah(), 3).s(" Ah, ").f(wh(), 2).s(" Wh");
  if (missed_ms() > 0) st.s(" (").dur_ms(missed_ms()).s(" without readings not counted)");
  st.s(".");
}

}  // namespace rdc
