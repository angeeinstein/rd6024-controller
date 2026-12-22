#include "automation.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace rdc {

namespace {

bool fresh(const std::optional<int64_t>& read_ms, int64_t now_ms, int64_t max_age_ms) {
  return read_ms && now_ms - *read_ms <= max_age_ms;
}

bool finite_opt(const std::optional<float>& v) { return v && std::isfinite(*v); }

}  // namespace

// ---- one look at the supply --------------------------------------------------------------------

std::optional<OutputMode> confirmed_mode(std::optional<OutputMode> flag, std::optional<float> v,
                                         std::optional<float> i, std::optional<float> v_set,
                                         std::optional<float> i_set) {
  if (!flag) return std::nullopt;
  // CC: the output holds the current limit, so the current measured is that limit; CV: likewise
  // the voltage. A flag the measurement does not back is no mode at all.
  const bool cc = *flag == OutputMode::cc;
  const std::optional<float> got = cc ? i : v;
  const std::optional<float> set = cc ? i_set : v_set;
  if (!got || !set) return std::nullopt;
  // At most half the setpoint: with a small limit (0.02 A, a usual LED compliance) the fixed part
  // alone would let 0.000 A count as CC again.
  const float slack = std::min(std::max(*set * kModeConfirmShortfall, cc ? kModeConfirmMinA : kModeConfirmMinV),
                               *set * kModeConfirmMaxShortfall);
  if (*got < *set - slack) return std::nullopt;
  return flag;
}

AutoReading make_auto_reading(const LinkSnapshot& snap, bool status_read, bool settled, const Freshness& f) {
  AutoReading r;
  r.now_ms = snap.now_ms;
  r.link_ok = snap.link == LinkState::ok;
  r.new_status = status_read;
  r.settled = settled;
  r.front_panel = snap.front_panel_change;
  if (snap.state == nullptr || !r.link_ok) return r;
  const SupplyState& st = *snap.state;
  if (fresh(snap.status_read_ms, snap.now_ms, f.status_max_age_ms)) {
    if (finite_opt(st.v_out)) r.v = st.v_out;
    if (finite_opt(st.i_out)) r.i = st.i_out;
    if (r.v && r.i) r.p = *r.v * *r.i;
    r.output_on = st.output;
    if (finite_opt(st.v_set)) r.v_set = st.v_set;
    if (finite_opt(st.i_set)) r.i_set = st.i_set;
    r.mode = confirmed_mode(st.mode, r.v, r.i, r.v_set, r.i_set);
    r.protection_tripped = st.protection && *st.protection != Protection::none;
    r.status_ms = snap.status_read_ms;
  }
  if (fresh(snap.battery_read_ms, snap.now_ms, kAutoTempMaxAgeMs) && finite_opt(st.temp_ext_c) &&
      *st.temp_ext_c >= kProbeMinC && *st.temp_ext_c <= kProbeMaxC)
  {
    r.temp_c = st.temp_ext_c;
    r.temp_ms = snap.battery_read_ms;
  }
  if (fresh(snap.temperature_read_ms, snap.now_ms, kAutoTempMaxAgeMs) && finite_opt(st.temp_int_c)) {
    r.temp_int_c = st.temp_int_c;
    r.temp_int_ms = snap.temperature_read_ms;
  }
  return r;
}

AutoReading shifted_reading(const AutoReading& r, int64_t origin) {
  AutoReading s = r;
  s.now_ms = r.now_ms - origin;
  if (s.status_ms) *s.status_ms -= origin;
  if (s.temp_ms) *s.temp_ms -= origin;
  if (s.temp_int_ms) *s.temp_int_ms -= origin;
  return s;
}

// ---- conditions ---------------------------------------------------------------------------------

const char* quantity_key(Quantity q) {
  switch (q) {
    case Quantity::v: return "v";
    case Quantity::i: return "i";
    case Quantity::p: return "p";
    case Quantity::temp: return "temp";
    case Quantity::temp_int: return "temp_int";
    case Quantity::ah: return "ah";
    case Quantity::wh: return "wh";
    case Quantity::mode: return "mode";
  }
  return "?";
}

std::optional<Quantity> quantity_from_key(const char* key) {
  if (key == nullptr) return std::nullopt;
  for (Quantity q : {Quantity::v, Quantity::i, Quantity::p, Quantity::temp, Quantity::temp_int, Quantity::ah,
                     Quantity::wh, Quantity::mode})
    if (std::strcmp(key, quantity_key(q)) == 0) return q;
  return std::nullopt;
}

namespace {

const char* quantity_words(Quantity q) {
  switch (q) {
    case Quantity::v: return "the voltage";
    case Quantity::i: return "the current";
    case Quantity::p: return "the power";
    case Quantity::temp: return "the probe temperature";
    case Quantity::temp_int: return "the supply's internal temperature";
    case Quantity::ah: return "the charge counted";
    case Quantity::wh: return "the energy counted";
    case Quantity::mode: return "the supply's mode";
  }
  return "?";
}

const char* quantity_unit(Quantity q) {
  switch (q) {
    case Quantity::v: return " V";
    case Quantity::i: return " A";
    case Quantity::p: return " W";
    case Quantity::temp:
    case Quantity::temp_int: return " \xC2\xB0" "C";
    case Quantity::ah: return " Ah";
    case Quantity::wh: return " Wh";
    case Quantity::mode: return "";
  }
  return "";
}

}  // namespace

void describe_value(Quantity q, float value, TextBuf& out) { out.n(value).s(quantity_unit(q)); }

void describe_condition(const Condition& c, TextBuf& out) {
  if (c.what == Quantity::mode) {
    out.s(c.mode == OutputMode::cc ? "the supply in constant current (CC)" : "the supply in constant voltage (CV)");
  } else {
    out.s(quantity_words(c.what)).s(c.above ? " above " : " below ");
    describe_value(c.what, c.value, out);
  }
  if (c.for_ms > 0) out.s(" for ").dur_ms(c.for_ms);
}

std::optional<float> quantity_value(Quantity q, const AutoReading& r, float ah, float wh) {
  switch (q) {
    case Quantity::v: return r.v;
    case Quantity::i: return r.i;
    case Quantity::p: return r.p;
    case Quantity::temp: return r.temp_c;
    case Quantity::temp_int: return r.temp_int_c;
    case Quantity::ah: return ah;
    case Quantity::wh: return wh;
    case Quantity::mode: return std::nullopt;
  }
  return std::nullopt;
}

bool ConditionWatch::update(const Condition& c, const AutoReading& r, float ah, float wh) {
  const int64_t now = r.now_ms;
  // The time the value was read: a cached value seen again is not a new sample, so gaps and the
  // "for" time are measured between real samples.
  const std::optional<int64_t>& read_at =
      c.what == Quantity::temp ? r.temp_ms : (c.what == Quantity::temp_int ? r.temp_int_ms : r.status_ms);
  const int64_t sample = read_at.value_or(now);
  if (first_ms_ < 0) first_ms_ = now;
  bool present = false, holds = false;
  if (c.what == Quantity::mode) {
    // Only with the output on: an output that is off is in no mode that counts.
    if (r.output_on && !*r.output_on) {
      present = true;
    } else if (r.output_on && r.mode) {
      present = true;
      holds = *r.mode == c.mode;
    } else if (r.output_on && r.v && r.i) {
      // A fresh status whose flag the measurement contradicts (confirmed_mode): in no mode that
      // counts, so a "for" time restarts here instead of running on across it.
      present = true;
    }
  } else if (const std::optional<float> v = quantity_value(c.what, r, ah, wh)) {
    present = true;
    last_ = v;
    holds = c.above ? *v > c.value : *v < c.value;
  }
  // A gap of more than kAutoGapMs between samples (or without a value): the "for" time starts again.
  if (seen_ms_ >= 0 && (present ? sample : now) - seen_ms_ > kAutoGapMs) since_ = -1;
  present_ = present;
  if (!present) return false;
  seen_ms_ = sample;
  if (!holds) {
    since_ = -1;
    return false;
  }
  // The "for" time counts from when this watch began at the earliest: a cached sample from before
  // it started proves nothing about the time since (gaps still use the real sample times).
  if (since_ < 0) since_ = std::max(sample, first_ms_);
  // Without a duration a present, matching sample is enough at once (also one read just before
  // the watch began: an abort threshold already passed must stop a run before its output goes on).
  if (c.for_ms <= 0) return true;
  return sample - since_ >= c.for_ms;
}

int64_t ConditionWatch::missing_ms(int64_t now_ms) const {
  if (present_ || first_ms_ < 0) return 0;
  return now_ms - (seen_ms_ >= 0 ? seen_ms_ : first_ms_);
}

// ---- Ah and Wh ----------------------------------------------------------------------------------

void EnergyCounter::sample(int64_t t, bool on, float v, float i) {
  if (on && !(std::isfinite(v) && std::isfinite(i))) return;  // not a sample
  if (have_ && on && last_on_) {
    const int64_t dt = t - last_t_;
    if (dt > 0) {
      const double h = static_cast<double>(dt) / 3.6e6;
      const double p0 = static_cast<double>(last_v_) * last_i_, p1 = static_cast<double>(v) * i;
      if (dt <= kAutoGapMs) {  // the trapezoid between neighbouring samples
        ah_ += (static_cast<double>(last_i_) + i) * 0.5 * h;
        wh_ += (p0 + p1) * 0.5 * h;
      } else if (dt <= kAutoGapMaxMs) {  // across missing samples: the higher one (errs high)
        ah_ += std::fmax(static_cast<double>(last_i_), static_cast<double>(i)) * h;
        wh_ += std::fmax(p0, p1) * h;
      } else {  // too long to bridge: not counted, but known
        missed_ms_ += dt;
      }
    }
  }
  if (have_ && t <= last_t_ && on == last_on_) return;  // the same moment again
  have_ = true;
  last_on_ = on;
  last_t_ = t;
  if (on) {
    last_v_ = v;
    last_i_ = i;
  }
}

// ---- ends ---------------------------------------------------------------------------------------

const char* auto_kind_key(AutoKind k) {
  switch (k) {
    case AutoKind::none: return "none";
    case AutoKind::program: return "program";
    case AutoKind::power: return "constant_power";
  }
  return "none";
}

const char* auto_outcome_key(AutoOutcome o) {
  switch (o) {
    case AutoOutcome::none: return "none";
    case AutoOutcome::running: return "running";
    case AutoOutcome::done: return "done";
    case AutoOutcome::aborted: return "aborted";
  }
  return "none";
}

const char* auto_end_key(AutoEnd e) {
  switch (e) {
    case AutoEnd::none: return "none";
    case AutoEnd::finished: return "finished";
    case AutoEnd::stop_condition: return "stop_condition";
    case AutoEnd::stop: return "stop";
    case AutoEnd::abort_condition: return "abort_condition";
    case AutoEnd::wait_timeout: return "wait_timeout";
    case AutoEnd::max_duration: return "max_duration";
    case AutoEnd::link_lost: return "link_lost";
    case AutoEnd::probe_lost: return "probe_lost";
    case AutoEnd::front_panel: return "front_panel";
    case AutoEnd::output_off: return "output_off";
    case AutoEnd::protection: return "protection";
    case AutoEnd::external: return "external";
    case AutoEnd::reboot: return "reboot";
    case AutoEnd::no_load: return "no_load";
  }
  return "none";
}

bool auto_end_is_done(AutoEnd e) { return e == AutoEnd::finished || e == AutoEnd::stop_condition; }

// ---- the checks every owning engine makes --------------------------------------------------------

void AutoWatch::begin(int64_t now_ms, const ConditionList& abort_if, int64_t max_duration_ms, const char* what) {
  abort_if_ = abort_if;
  for (ConditionWatch& w : watch_) w.reset();
  t0_ = now_ms;
  max_ms_ = max_duration_ms;
  missing_since_ = -1;
  what_ = what != nullptr ? what : "the program";
}

AutoEnd AutoWatch::check(const AutoReading& r, std::optional<bool> commanded_on, float ah, float wh, char* text,
                         size_t len) {
  const int64_t now = r.now_ms;
  TextBuf t(text, len);
  if (r.front_panel) {
    t.s("A setpoint or the output was changed at the supply itself; ").s(what_).s(" stopped.");
    return AutoEnd::front_panel;
  }
  if (r.protection_tripped) {
    t.s("The supply's own protection (OVP, OCP or temperature) switched the output off; ").s(what_).s(" stopped.");
    return AutoEnd::protection;
  }
  const bool valid = r.link_ok && r.v && r.i && r.output_on;
  if (!valid) {
    if (missing_since_ < 0) missing_since_ = now;
    if (now - missing_since_ >= kAutoMissingMs) {
      t.s("No readings from the supply for ").dur_ms(now - missing_since_).s("; ").s(what_)
          .s(" stopped. The supply keeps its last setpoints; switch it off at the supply if it does not answer.");
      return AutoEnd::link_lost;
    }
  } else {
    missing_since_ = -1;
  }
  if (valid && commanded_on && *commanded_on && r.settled && r.new_status && !*r.output_on) {
    t.s("The output went off without a command (at the supply, or by its own cut-off); ").s(what_).s(" stopped.");
    return AutoEnd::output_off;
  }
  // The other way round: commanded off, confirmed (nothing outstanding), and a fresh read still on.
  // An "off" the supply acknowledged but ignored must not leave the output on through the run's
  // off time: the run ends, and its end sends the off as a retried STOP write until read back.
  if (valid && commanded_on && !*commanded_on && r.settled && r.new_status && *r.output_on) {
    t.s("The supply's output is still on, not off as ").s(what_).s(" set it; ").s(what_).s(" stopped.");
    return AutoEnd::external;
  }
  for (size_t k = 0; k < abort_if_.count; ++k) {
    const Condition& c = abort_if_.list[k];
    if (watch_[k].update(c, r, ah, wh)) {
      t.s("Stopped because of ");
      describe_condition(c, t);
      if (c.what != Quantity::mode && watch_[k].last()) {
        t.s(" (it was ");
        describe_value(c.what, *watch_[k].last(), t);
        t.s(")");
      }
      t.s(".");
      return AutoEnd::abort_condition;
    }
    if (is_temperature(c.what) && watch_[k].missing_ms(now) >= kAutoTempMissingMs) {
      t.s("No reading of ").s(c.what == Quantity::temp ? "the probe temperature" : "the supply's internal temperature")
          .s(" for ").dur_ms(watch_[k].missing_ms(now)).s(", so \"");
      describe_condition(c, t);
      t.s("\" cannot be watched; ").s(what_).s(" stopped.");
      return AutoEnd::probe_lost;
    }
  }
  if (max_ms_ > 0 && now - t0_ >= max_ms_) {
    t.s("The maximum duration of ").dur_ms(max_ms_).s(" is over; ").s(what_).s(" stopped.");
    return AutoEnd::max_duration;
  }
  return AutoEnd::none;
}

}  // namespace rdc
