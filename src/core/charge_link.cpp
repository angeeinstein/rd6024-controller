#include "charge_link.h"

#include <cmath>
#include <cstring>

#include "events.h"  // copy_text
#include "text_buf.h"

namespace rdc {

namespace {

bool fresh(const std::optional<int64_t>& read_ms, int64_t now_ms, int64_t max_age_ms) {
  return read_ms && now_ms - *read_ms <= max_age_ms;
}

bool finite_opt(const std::optional<float>& v) { return v && std::isfinite(*v); }

std::optional<float> opt_of(float x) { return std::isfinite(x) ? std::optional<float>(x) : std::nullopt; }

}  // namespace

// ---- the measurement --------------------------------------------------------------------------

Measurement make_measurement(const LinkSnapshot& in, Terminal terminal, const Freshness& f) {
  Measurement m;
  m.link_ok = in.link == LinkState::ok;
  m.front_panel_change = in.front_panel_change;
  if (in.state == nullptr) return m;
  const SupplyState& st = *in.state;
  const bool status_fresh = m.link_ok && fresh(in.status_read_ms, in.now_ms, f.status_max_age_ms);
  const bool battery_fresh = m.link_ok && fresh(in.battery_read_ms, in.now_ms, f.battery_max_age_ms);

  if (status_fresh) {
    if (finite_opt(st.i_out)) m.i = st.i_out;
    m.mode = st.mode;
    m.output_on = st.output;
    if (finite_opt(st.v_set)) m.v_set = st.v_set;
    if (finite_opt(st.i_set)) m.i_set = st.i_set;
    m.protection_tripped = st.protection && *st.protection != Protection::none;
    if (terminal == Terminal::output && finite_opt(st.v_out)) m.v = st.v_out;
  }
  if (battery_fresh) {
    if (terminal == Terminal::battery && st.battery_mode && *st.battery_mode && finite_opt(st.v_battery))
      m.v = st.v_battery;
    if (terminal == Terminal::battery && st.battery_mode && !*st.battery_mode) m.battery_mode_off = true;
    if (finite_opt(st.temp_ext_c) && *st.temp_ext_c >= kProbeMinC && *st.temp_ext_c <= kProbeMaxC)
      m.temp_c = st.temp_ext_c;
  }
  return m;
}

FrontPanel detect_front_panel(const SupplyState& prev, const SupplyState& now) {
  FrontPanel f;
  TextBuf t(f.text, sizeof f.text);
  if (prev.output && now.output && *prev.output != *now.output) {
    f.kind = *now.output ? PanelChange::output_on : PanelChange::output_off;
    t.s("The output was switched ").s(*now.output ? "on" : "off").s(" at the supply itself.");
  } else if (prev.v_set && now.v_set && std::fabs(*prev.v_set - *now.v_set) > 1e-4f) {
    f.kind = PanelChange::v_set;
    t.s("The voltage setpoint was changed to ").n(*now.v_set).s(" V at the supply itself.");
  } else if (prev.i_set && now.i_set && std::fabs(*prev.i_set - *now.i_set) > 1e-5f) {
    f.kind = PanelChange::i_set;
    t.s("The current setpoint was changed to ").n(*now.i_set).s(" A at the supply itself.");
  }
  return f;
}

bool front_panel_counts_for_engine(PanelChange kind) {
  return kind == PanelChange::output_on || kind == PanelChange::v_set || kind == PanelChange::i_set;
}

const char* rest_problem(const LinkSnapshot& in, Terminal terminal, const Freshness& f) {
  if (in.link == LinkState::local) return "Local mode is on: the front panel is in use. Switch to Remote first.";
  if (in.link != LinkState::ok || in.state == nullptr)
    return "The supply is not answering right now; try again when the link is back.";
  const SupplyState& st = *in.state;
  if (!fresh(in.status_read_ms, in.now_ms, f.status_max_age_ms))
    return "There is no fresh reading of the supply yet. Try again in a moment.";
  if (!st.output) return "The supply has not reported its output state yet. Try again in a moment.";
  if (terminal == Terminal::battery) {
    if (!fresh(in.battery_read_ms, in.now_ms, f.battery_max_age_ms))
      return "There is no fresh reading of the battery terminal yet. Try again in a moment.";
    if (!st.battery_mode || !*st.battery_mode)
      return "The supply does not see a battery on the green battery terminal (its battery mode is off). "
             "Check the connection and the polarity, or choose the red output terminal for a pack with a BMS.";
  }
  return nullptr;
}

// ---- the supply -------------------------------------------------------------------------------

SupplyCaps supply_caps(const Model& model, const Limits& limits, float power_cap_w) {
  SupplyCaps c;
  c.v_max = std::fmin(limits.v_max, model.v_max);
  c.i_max = std::fmin(limits.i_max, model.i_max);
  if (std::isfinite(power_cap_w) && power_cap_w > 0) c.p_available = power_cap_w;
  const uint16_t i_div = model.has_ranges() ? model.i_div_by_range[model.range_count - 1] : model.i_div;
  c.v_step = 1.0f / static_cast<float>(model.v_div);
  c.i_step = 1.0f / static_cast<float>(i_div);
  return c;
}

float ovp_ceiling(const Model& model) { return model.v_max * (62.0f / 60.0f); }
float ocp_ceiling(const Model& model) { return model.i_max * 1.05f; }

// ---- the backstop -----------------------------------------------------------------------------

BackstopWrite plan_backstop(const Backstop& b, float ovp_max_v, float ocp_max_a) {
  BackstopWrite w;
  if (std::isfinite(b.ovp_v) && b.ovp_v > 0) w.ovp_v = std::fmin(b.ovp_v, ovp_max_v);
  if (std::isfinite(b.ocp_a) && b.ocp_a > 0) w.ocp_a = std::fmin(b.ocp_a, ocp_max_a);
  w.not_set = kBackstopMaxPower | kBackstopCutoffCurrent;
  if (b.cutoff_temp_c) w.not_set |= kBackstopCutoffTemp;
  return w;
}

size_t backstop_not_set_names(uint8_t not_set, const char** out, size_t max) {
  static const struct {
    uint8_t bit;
    const char* name;
  } kNames[] = {{kBackstopMaxPower, "max_power_w"},
                {kBackstopCutoffCurrent, "cutoff_current_a"},
                {kBackstopCutoffTemp, "cutoff_temp_c"}};
  size_t n = 0;
  for (const auto& k : kNames)
    if ((not_set & k.bit) && n < max) out[n++] = k.name;
  return n;
}

// ---- applying a command ------------------------------------------------------------------------

Setpoints changed_setpoints(const Setpoints& want, const Setpoints& current, float v_step, float i_step) {
  Setpoints out;
  if (want.on && !*want.on) {
    if (!(current.on && !*current.on)) out.on = false;
    return out;
  }
  if (want.v_set && !(current.v_set && std::fabs(*want.v_set - *current.v_set) < 0.5f * v_step)) out.v_set = want.v_set;
  if (want.i_set && !(current.i_set && std::fabs(*want.i_set - *current.i_set) < 0.5f * i_step)) out.i_set = want.i_set;
  if (want.on && !(current.on && *current.on == *want.on)) out.on = want.on;
  return out;
}

bool off_only(const Setpoints& s) { return !s.v_set && !s.i_set && s.on && !*s.on; }

bool charge_relevant_write(uint16_t start, uint16_t count) {
  if (count == 0) return false;
  const uint32_t last = static_cast<uint32_t>(start) + count - 1;
  auto overlaps = [&](uint32_t a, uint32_t b) { return start <= b && last >= a; };
  return overlaps(reg::kVSet, reg::kPreset) || overlaps(reg::kPresetsFirst + 2u, reg::kPresetsFirst + 3u);
}

bool clock_only_write(uint16_t start, uint16_t count) {
  return count > 0 && start >= reg::kYear && static_cast<uint32_t>(start) + count <= reg::kYear + 6u;
}

bool limits_lowered(const Limits& before, const Limits& after) {
  return after.v_max < before.v_max || after.i_max < before.i_max || after.p_max < before.p_max;
}

// ---- API names --------------------------------------------------------------------------------

const char* phase_key(ChargePhase phase) {
  switch (phase) {
    case ChargePhase::idle: return "idle";
    case ChargePhase::check: return "check";
    case ChargePhase::precharge: return "precharge";
    case ChargePhase::cc: return "cc";
    case ChargePhase::cv: return "cv";
    case ChargePhase::equalize: return "equalize";
    case ChargePhase::float_charge: return "float";
    case ChargePhase::top_off: return "top_off";
    case ChargePhase::trickle: return "trickle";
    case ChargePhase::stage: return "stage";
    case ChargePhase::done: return "done";
    case ChargePhase::aborted: return "aborted";
  }
  return "idle";
}

const char* outcome_key(ChargeOutcome outcome) {
  switch (outcome) {
    case ChargeOutcome::none: return "none";
    case ChargeOutcome::running: return "running";
    case ChargeOutcome::done: return "done";
    case ChargeOutcome::aborted: return "aborted";
  }
  return "none";
}

// ---- the session summary ----------------------------------------------------------------------

void SessionTracker::begin(int64_t start_unix_ms, const char* profile_id, std::optional<float> v_start) {
  clear();
  active_ = true;
  start_unix_ms_ = start_unix_ms > 0 ? start_unix_ms : 0;
  copy_text(profile_id_, sizeof profile_id_, profile_id != nullptr ? profile_id : "");
  v_start_ = finite_opt(v_start) ? *v_start : NAN;
  v_end_ = v_start_;
}

void SessionTracker::observe(const Measurement& m) {
  if (!active_) return;
  if (finite_opt(m.v)) v_end_ = *m.v;
  if (finite_opt(m.temp_c) && (!std::isfinite(temp_max_) || *m.temp_c > temp_max_)) temp_max_ = *m.temp_c;
}

std::optional<float> SessionTracker::v_start() const { return opt_of(v_start_); }
std::optional<float> SessionTracker::v_end() const { return opt_of(v_end_); }
std::optional<float> SessionTracker::temp_max() const { return opt_of(temp_max_); }

SessionSummary SessionTracker::finish(const ChargeStatus& st, int64_t end_unix_ms) const {
  SessionSummary s;
  s.duration_ms = st.elapsed_ms > 0 ? st.elapsed_ms : 0;
  s.ended_unix_ms = end_unix_ms > 0 ? end_unix_ms : 0;
  s.started_unix_ms = start_unix_ms_;
  if (s.started_unix_ms == 0 && s.ended_unix_ms > 0) s.started_unix_ms = s.ended_unix_ms - s.duration_ms;
  copy_text(s.profile_id, sizeof s.profile_id, profile_id_);
  s.outcome = st.outcome;
  s.done = st.done;
  s.abort = st.abort;
  copy_text(s.text, sizeof s.text, st.text);
  s.ah = st.ah;
  s.wh = st.wh;
  s.v_start = v_start();
  s.v_end = v_end();
  s.soc_start = st.soc_start;
  s.ir_ohm = st.ir_ohm;
  s.ir_unc_ohm = st.ir_ohm ? st.ir_uncertainty_ohm : std::nullopt;
  s.i_charge = st.i_charge_a;
  s.v_final = st.v_final_v;
  s.temp_max = temp_max();
  return s;
}

ChargeStatus status_from_saved(const SessionState& saved, AbortReason reason, const char* text) {
  ChargeStatus st;
  st.phase = ChargePhase::aborted;
  st.outcome = ChargeOutcome::aborted;
  st.abort = reason;
  st.elapsed_ms = saved.elapsed_ms > 0 ? saved.elapsed_ms : 0;
  st.ah = std::isfinite(saved.ah) ? saved.ah : 0.0f;
  st.wh = std::isfinite(saved.wh) ? saved.wh : 0.0f;
  st.soc_start = opt_of(saved.soc_start);
  if (saved.ir_count > 0) {
    st.ir_ohm = opt_of(saved.ir_ohm);
    st.ir_uncertainty_ohm = opt_of(saved.ir_unc);
  }
  st.ir_count = saved.ir_count;
  st.v_final_v = saved.v_final;
  st.i_charge_a = saved.i_charge;
  st.term_a = saved.term_a;
  st.term_true_a = saved.term_true;
  st.term_raised = saved.term_raised;
  st.stage_index = saved.stage;
  st.charged = saved.charged;
  copy_text(st.text, sizeof st.text, text != nullptr ? text : "");
  return st;
}

// ---- resume after a reboot ----------------------------------------------------------------------

ResumeDecision decide_resume(const ResumeInputs& in) {
  ResumeDecision d;
  TextBuf t(d.text, sizeof d.text);
  t.s("The charge was not resumed: ");
  if (in.saved_unix_ms <= 0) {
    t.s("the clock was not set before the reboot, so the time the controller was off is not known.");
    d.step = ResumeStep::refuse;
    return d;
  }
  if (in.now_unix_ms <= 0) {
    if (in.uptime_ms < in.wait_ms) {
      d.step = ResumeStep::wait;
      d.text[0] = '\0';
      return d;
    }
    t.s("the clock was not set within ").dur_ms(in.wait_ms).s(" after the reboot, so the time the controller was off "
                                                               "is not known.");
    d.step = ResumeStep::refuse;
    return d;
  }
  const int64_t off = in.now_unix_ms - in.saved_unix_ms;
  if (off < 0) {
    t.s("the clock is earlier than when the session was saved, so the time the controller was off is not known.");
    d.step = ResumeStep::refuse;
    return d;
  }
  if (!in.readings_ready && in.uptime_ms < in.wait_ms) {
    d.step = ResumeStep::wait;
    d.text[0] = '\0';
    return d;
  }
  d.step = ResumeStep::resume;
  d.off_ms = off;
  d.text[0] = '\0';
  return d;
}

// ---- wall time ----------------------------------------------------------------------------------

namespace {

// Days since 1970-01-01 for a proleptic Gregorian date (Howard Hinnant's days_from_civil).
int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
  y -= m <= 2 ? 1 : 0;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

bool digits(const char*& p, int n, int& out) {
  out = 0;
  for (int k = 0; k < n; ++k) {
    if (p[k] < '0' || p[k] > '9') return false;
    out = out * 10 + (p[k] - '0');
  }
  p += n;
  return true;
}

bool expect(const char*& p, char c) {
  if (*p != c) return false;
  ++p;
  return true;
}

}  // namespace

std::optional<int64_t> parse_utc_iso8601(const char* text) {
  if (text == nullptr) return std::nullopt;
  const char* p = text;
  int y, mo, d, h, mi, s;
  if (!digits(p, 4, y) || !expect(p, '-') || !digits(p, 2, mo) || !expect(p, '-') || !digits(p, 2, d)) return std::nullopt;
  if (*p != 'T' && *p != 't' && *p != ' ') return std::nullopt;
  ++p;
  if (!digits(p, 2, h) || !expect(p, ':') || !digits(p, 2, mi) || !expect(p, ':') || !digits(p, 2, s)) return std::nullopt;
  int ms = 0;
  if (*p == '.') {
    ++p;
    int scale = 100;
    int n = 0;
    while (*p >= '0' && *p <= '9') {
      if (n < 3) ms += (*p - '0') * scale;
      scale /= 10;
      ++p;
      ++n;
    }
    if (n == 0) return std::nullopt;
  }
  int offset_min = 0;
  if (*p == 'Z' || *p == 'z') {
    ++p;
  } else if (*p == '+' || *p == '-') {
    const int sign = *p == '-' ? -1 : 1;
    ++p;
    int oh, om;
    if (!digits(p, 2, oh) || !expect(p, ':') || !digits(p, 2, om) || oh > 23 || om > 59) return std::nullopt;
    offset_min = sign * (oh * 60 + om);
  } else {
    return std::nullopt;
  }
  if (*p != '\0') return std::nullopt;
  static const int kDays[] = {31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (mo < 1 || mo > 12 || d < 1 || d > kDays[mo - 1] || h > 23 || mi > 59 || s > 60) return std::nullopt;
  const bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
  if (mo == 2 && d == 29 && !leap) return std::nullopt;
  const int64_t days = days_from_civil(y, static_cast<unsigned>(mo), static_cast<unsigned>(d));
  const int64_t secs = days * 86400 + h * 3600 + mi * 60 + s - static_cast<int64_t>(offset_min) * 60;
  return secs * 1000 + ms;
}

}  // namespace rdc
