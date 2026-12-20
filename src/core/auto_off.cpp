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
  state_ = State::armed;
  energy_.reset();
  i_watch_.reset();
  last_reading_ms_ = -1;
  blind_warned_ = false;
  copy_text(text_, sizeof text_, "Armed: it starts watching when the output is on.");
  return true;
}

void AutoOffWatcher::disarm() {
  if (state_ == State::off_sent) return;  // the off is on its way; it finishes by itself
  state_ = State::disarmed;
  copy_text(text_, sizeof text_, "");
}

void AutoOffWatcher::start_watching(int64_t now) {
  state_ = State::watching;
  on_since_ = now;
  energy_.reset();
  i_watch_.reset();
  last_reading_ms_ = now;
  blind_warned_ = false;
  copy_text(text_, sizeof text_, "Watching the output.");
}

void AutoOffWatcher::fire(OutputPort& port, int64_t now, const char* why) {
  char text[160];
  TextBuf(text, sizeof text).s(why).s("; the output was switched off.");
  port.stop_write();
  port.event(EventLevel::info, "autooff_fired", text);
  copy_text(text_, sizeof text_, text);
  state_ = State::off_sent;
  fired_ms_ = now;
  stop_done_ms_ = -1;
}

void AutoOffWatcher::poll(OutputPort& port, const LinkSnapshot& snap, bool manual, bool status_read) {
  const int64_t now = snap.now_ms;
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
        return;
      }
      port.stop_write();
      stop_done_ms_ = -1;
    }
    if (now - fired_ms_ >= kConfirmMs) {
      port.latch_stop();
      port.event(EventLevel::alarm, "autooff_unconfirmed",
                 "Auto-off: the supply did not confirm the output off within 30 s; STOP is now latched.");
      state_ = State::disarmed;
    }
    return;
  }
  if (!armed()) return;
  const AutoReading r = make_auto_reading(snap, status_read, true);
  if (!manual) {
    if (state_ == State::watching) {
      state_ = State::armed;
      copy_text(text_, sizeof text_, "Paused: an engine controls the output.");
    }
    return;
  }
  if (r.output_on) {
    if (*r.output_on && state_ == State::armed) start_watching(now);
    if (!*r.output_on && state_ == State::watching) {
      state_ = State::armed;
      copy_text(text_, sizeof text_, "Armed: it starts watching when the output is on.");
    }
  }
  if (state_ != State::watching) return;

  if (r.new_status && r.output_on) energy_.sample(now, *r.output_on, r.v.value_or(NAN), r.i.value_or(NAN));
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
  if (cfg_.ah_above && energy_.ah() > *cfg_.ah_above) {
    w.f(energy_.ah(), 3).s(" Ah went out since the output came on, more than the ").n(*cfg_.ah_above).s(" Ah set");
    fire(port, now, why);
    return;
  }
  if (cfg_.wh_above && energy_.wh() > *cfg_.wh_above) {
    w.f(energy_.wh(), 2).s(" Wh went out since the output came on, more than the ").n(*cfg_.wh_above).s(" Wh set");
    fire(port, now, why);
    return;
  }
  TextBuf st(text_, sizeof text_);
  st.s("Watching: on for ").dur_ms(now - on_since_).s(", ").f(energy_.ah(), 3).s(" Ah, ").f(energy_.wh(), 2).s(" Wh");
  if (energy_.missed_ms() > 0) st.s(" (").dur_ms(energy_.missed_ms()).s(" without readings not counted)");
  st.s(".");
}

}  // namespace rdc
