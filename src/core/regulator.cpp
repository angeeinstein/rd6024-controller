#include "regulator.h"

#include <cmath>

#include "events.h"  // copy_text
#include "text_buf.h"

namespace rdc {

namespace {

long long units(float x, float step) { return std::llround(static_cast<double>(x) / step); }
// Whole register steps at or below x (a hair of float error forgiven).
long long units_down(float x, float step) {
  return static_cast<long long>(std::floor(static_cast<double>(x) / step + 1e-4));
}

}  // namespace

bool validate_regulator(const RegulatorConfig& c, const SupplyCaps& caps, char* why, size_t len) {
  TextBuf t(why, len);
  if (!(std::isfinite(c.target_w) && c.target_w > 0)) {
    t.s("The target power must be above 0 W.");
    return false;
  }
  if (!(std::isfinite(c.v_max) && c.v_max > 0) || !(std::isfinite(c.i_max) && c.i_max > 0)) {
    t.s("The voltage and current limits must be above 0.");
    return false;
  }
  if (c.v_max > caps.v_max + 1e-4f) {
    t.s("The voltage limit of ").n(c.v_max).s(" V is above the supply's limit of ").n(caps.v_max).s(" V.");
    return false;
  }
  if (c.i_max > caps.i_max + 1e-5f) {
    t.s("The current limit of ").n(c.i_max).s(" A is above the supply's limit of ").n(caps.i_max).s(" A.");
    return false;
  }
  // Both are used rounded DOWN to the register grid (start()); they must keep at least one step.
  const float vs = caps.v_step > 0 ? caps.v_step : 0.01f, is = caps.i_step > 0 ? caps.i_step : 0.01f;
  if (units_down(c.v_max, vs) < 1 || units_down(c.i_max, is) < 1) {
    t.s("The voltage and current limits must be at least one register step (").n(vs).s(" V, ").n(is).s(" A).");
    return false;
  }
  // The envelope from the unrounded values: the rounded-down ones are never above it.
  const float p_env = c.v_max * c.i_max;
  if (caps.p_available && p_env > *caps.p_available + 1e-3f) {
    t.s(c.adjust_i ? "I max" : "V max").s(" x ").s(c.adjust_i ? "V" : "I").s(" limit = ").n(c.v_max).s(" V x ")
        .n(c.i_max).s(" A = ").n(p_env).s(" W is above the power limit of ").n(*caps.p_available)
        .s(" W. If the controller stopped, the supply could deliver that much; lower one of them.");
    return false;
  }
  if (c.target_w > p_env) {
    t.s("The target of ").n(c.target_w).s(" W cannot be reached with ").n(c.v_max).s(" V and ").n(c.i_max)
        .s(" A (").n(p_env).s(" W at most).");
    return false;
  }
  const float max = c.adjust_i ? c.i_max : c.v_max;
  if (c.start && !(std::isfinite(*c.start) && *c.start > 0 && *c.start <= max)) {
    t.s("The start value must be above 0 and at most ").n(max).s(c.adjust_i ? " A." : " V.");
    return false;
  }
  if (c.duration_ms != 0 && (c.duration_ms < 1000 || c.duration_ms > 30LL * 24 * 3600 * 1000)) {
    t.s("The duration must be from 1 s to 30 days, or none.");
    return false;
  }
  if (!(c.tolerance >= 0.001f && c.tolerance <= 0.2f)) {
    t.s("The tolerance must be from 0.1 % to 20 %.");
    return false;
  }
  if (c.abort_if.count > kMaxConditions) {
    t.s("At most 8 abort conditions.");
    return false;
  }
  for (size_t k = 0; k < c.abort_if.count; ++k) {
    const Condition& cond = c.abort_if.list[k];
    const bool temp = is_temperature(cond.what);
    if (cond.what != Quantity::mode &&
        (!std::isfinite(cond.value) || (temp ? (cond.value < kProbeMinC || cond.value > kProbeMaxC) : cond.value < 0))) {
      t.s("abort_if[").i(static_cast<long long>(k)).s("]: the value is out of range.");
      return false;
    }
    if (cond.for_ms < 0 || cond.for_ms > 24LL * 3600 * 1000) {
      t.s("abort_if[").i(static_cast<long long>(k)).s("]: for_s must be 0 to 86400 s.");
      return false;
    }
  }
  return true;
}

// ---- the engine -----------------------------------------------------------------------------------

void Regulator::event(AutoEventKind kind, const char* text) {
  if (pending_count_ >= pending_.size()) pending_count_ = static_cast<uint8_t>(pending_.size() - 1);
  AutoEvent& e = pending_[pending_count_++];
  e.kind = kind;
  copy_text(e.text, sizeof e.text, text);
}

void Regulator::start(int64_t now_ms, const RegulatorConfig& c, const SupplyCaps& caps) {
  cfg_ = c;
  if (cfg_.name[0] == '\0') TextBuf(cfg_.name, sizeof cfg_.name).s("Constant power ").n(c.target_w).s(" W");
  caps_ = caps;
  if (!(caps_.v_step > 0)) caps_.v_step = 0.01f;
  if (!(caps_.i_step > 0)) caps_.i_step = 0.01f;
  origin_ = now_ms;
  const float step = c.adjust_i ? caps_.i_step : caps_.v_step;
  const float fstep = c.adjust_i ? caps_.v_step : caps_.i_step;
  const float max = c.adjust_i ? c.i_max : c.v_max;
  // The ceiling and the fixed setpoint are rounded DOWN to the register grid: rounding to the
  // nearest step could end above a limit or the power cap (20.006 V x 4.997 A under 100 W).
  x_max_units_ = units_down(max, step);
  if (x_max_units_ < 1) x_max_units_ = 1;
  float x = c.start ? *c.start : (c.adjust_i ? 0.1f : 0.5f);
  long long u0 = units_down(x, step);
  if (u0 > x_max_units_) u0 = x_max_units_;
  if (u0 < 1) u0 = 1;
  x_ = static_cast<float>(static_cast<double>(u0) * step);
  fixed_ = static_cast<float>(static_cast<double>(units_down(c.adjust_i ? c.v_max : c.i_max, fstep)) * fstep);
  measurable_ = false;
  last_used_t_ = -1;
  last_write_t_ = -1;
  no_load_since_ = -1;
  p_prev_.reset();
  dp_prev_.reset();
  have_before_ = false;
  n_est_ = c.adjust_i ? kStartNI : 2.0f;
  on_ = false;
  dirty_ = false;
  watch_.begin(0, c.abort_if, 0, "constant power");
  energy_.reset();
  p_last_.reset();
  outcome_ = AutoOutcome::running;
  end_ = AutoEnd::none;
  status_ = AutoStatus();
  pending_count_ = 0;
  char text[160];
  TextBuf t(text, sizeof text);
  t.s("Constant power started: ").n(c.target_w).s(" W, adjusting ").s(c.adjust_i ? "I up to " : "V up to ")
      .n(max).s(c.adjust_i ? " A with V at " : " V with I at ").n(fixed_).s(c.adjust_i ? " V." : " A.");
  event(AutoEventKind::info, text);
  fill_status(0);
  copy_text(status_.text, sizeof status_.text, "Starting.");
  build();
}

void Regulator::finish(int64_t t, AutoOutcome o, AutoEnd end, const char* text) {
  outcome_ = o;
  end_ = end;
  on_ = false;
  event(o == AutoOutcome::done ? AutoEventKind::done : AutoEventKind::aborted, text);
  fill_status(t);
  copy_text(status_.text, sizeof status_.text, text);
}

AutoCommand Regulator::stop(int64_t now_ms) {
  if (outcome_ == AutoOutcome::running)
    finish(now_ms - origin_, AutoOutcome::aborted, AutoEnd::stop, "Stopped by STOP or \"output off\"; the output is off.");
  build();
  return cmd_;
}

AutoCommand Regulator::abort(int64_t now_ms, AutoEnd reason, const char* text) {
  if (outcome_ == AutoOutcome::running) finish(now_ms - origin_, AutoOutcome::aborted, reason, text);
  build();
  return cmd_;
}

void Regulator::build() {
  AutoCommand c;
  c.setpoints.v_set = cfg_.adjust_i ? fixed_ : x_;
  c.setpoints.i_set = cfg_.adjust_i ? x_ : fixed_;
  c.setpoints.on = on_;
  c.setpoints_changed = dirty_;
  dirty_ = false;
  c.outcome = outcome_;
  c.end = end_;
  c.end_off = true;
  for (uint8_t k = 0; k < pending_count_; ++k) c.events[k] = pending_[k];
  c.event_count = pending_count_;
  pending_count_ = 0;
  cmd_ = c;
}

void Regulator::fill_status(int64_t t) {
  status_.kind = AutoKind::power;
  status_.outcome = outcome_;
  status_.end = end_;
  status_.elapsed_ms = t;
  status_.target_w = cfg_.target_w;
  status_.p_w = p_last_;
  status_.v_cmd = cfg_.adjust_i ? fixed_ : x_;
  status_.i_cmd = cfg_.adjust_i ? x_ : fixed_;
  status_.on_cmd = on_;
  status_.ah = energy_.ah();
  status_.wh = energy_.wh();
  status_.missed_ms = energy_.missed_ms();
}

AutoCommand Regulator::tick(const AutoReading& r, bool write_ready) {
  if (outcome_ != AutoOutcome::running) {
    build();
    return cmd_;
  }
  const int64_t t = r.now_ms - origin_;
  const AutoReading rel = shifted_reading(r, origin_);  // the regulator's own clock, read times too
  if (r.new_status && r.output_on) energy_.sample(t, *r.output_on, r.v.value_or(NAN), r.i.value_or(NAN));
  char text[160];
  // The commanded output state counts only from the first command (like the sequencer).
  const AutoEnd end =
      watch_.check(rel, on_ ? std::optional<bool>(true) : std::nullopt, energy_.ah(), energy_.wh(), text, sizeof text);
  if (end != AutoEnd::none) {
    finish(t, AutoOutcome::aborted, end, text);
    build();
    return cmd_;
  }
  if (cfg_.duration_ms > 0 && t >= cfg_.duration_ms) {
    TextBuf(text, sizeof text).s("Constant power ran its ").dur_ms(cfg_.duration_ms).s("; the output was switched off.");
    finish(t, AutoOutcome::done, AutoEnd::finished, text);
    build();
    return cmd_;
  }
  if (!on_) {  // the first command: the start value, the fixed limit, output on
    // Only while the supply is seen: never switch a load on after the link was already lost
    // (the watch stops the run after 5 s without readings).
    if (write_ready && r.link_ok && r.v && r.i && r.output_on) {
      on_ = true;
      dirty_ = true;
    }
    fill_status(t);
    build();
    return cmd_;
  }
  // Readings are used at a distance (kMinReadingGapMs), but one far above the target at once: too much
  // power is not waited out. After a step of our own the distance counts again, so the loop does
  // not step down twice on one response.
  const int64_t gap = cfg_.adjust_i ? kMinReadingGapIMs : kMinReadingGapMs;
  const bool too_much = r.v && r.i && *r.v * *r.i > kFarAbove * cfg_.target_w &&
                        (last_write_t_ < 0 || t - last_write_t_ >= gap);
  const bool usable = r.new_status && r.settled && write_ready && r.v && r.i && r.output_on && *r.output_on &&
                      (last_used_t_ < 0 || t - last_used_t_ >= gap || too_much);
  if (!usable) {
    fill_status(t);
    build();
    return cmd_;
  }
  const float dt = last_used_t_ < 0 ? kReadingMs : static_cast<float>(t - last_used_t_);
  last_used_t_ = t;
  const float v = *r.v, i = *r.i, p = v * i;
  p_last_ = p;
  const bool ai = cfg_.adjust_i;
  const float step = ai ? caps_.i_step : caps_.v_step;
  const float target = cfg_.target_w;
  const float floor_a = caps_.i_floor;
  const float n = ai ? n_est_ : 2.0f;  // how steeply P follows x (V mode: a resistor's 2)
  // The other limit holds the output: raising x would change nothing (anti-windup).
  const bool limited = r.mode && *r.mode == (ai ? OutputMode::cv : OutputMode::cc);
  const bool at_ceiling = units(x_, step) >= x_max_units_;
  // The measurement floor with a band: measurable from i_floor up, not any more below 0.8 x i_floor,
  // so a load near the floor does not switch between the two rules at every reading.
  if (measurable_ && i < 0.8f * floor_a) measurable_ = false;
  if (!measurable_ && i >= floor_a) measurable_ = true;
  // Still moving after the last write (a filament warming, a Peltier element's back-EMF): no step
  // up until it has settled, so the loop does not stack steps on a response still under way.
  // How much P still moves after the last write: more than the band (or what one register step of
  // the readings changes) between two readings is "moving". A response that slows down like an
  // exponential (a filament warming, a Peltier element's back-EMF) is extrapolated to where it is
  // going: p_pred = p + dp x q / (1 - q), q = dp / dp_before (q at most 0.95). The readings are not
  // equally far apart (a read of the settings may come between two), so the band counts per 200 ms and q
  // comes from the slopes: k = ln(slope before / slope) / time between their middles, q = e^(-k dt),
  // which is dp / dp_before for equal distances. Upward decisions use
  // p_pred, so the loop never stacks a step on a response still under way.
  const float band = ai ? kSettleBandI : kSettleBand;
  const float quant = std::fabs(p) * (caps_.v_step / std::fmax(v, caps_.v_step) + caps_.i_step / std::fmax(i, caps_.i_step));
  const float dp = p_prev_ ? p - *p_prev_ : 0.0f;
  const bool moving = !p_prev_ || std::fabs(dp) > std::fmax(band * std::fmin(1.0f, dt / kReadingMs) * std::fabs(p), quant);
  const bool first_after_write = !p_prev_;
  std::optional<float> p_pred;  // where a moving response is going (nullopt: not known yet)
  if (!moving) {
    p_pred = p;
  } else if (dp > 0 && dp_prev_ && *dp_prev_ > 0 && dp / dt < *dp_prev_ / dt_prev_) {
    // Still rising, more slowly: extrapolated. (A falling response, a lamp in V mode cooling its
    // inrush off, is waited out: where it ends is below the reading, so no step up yet.)
    const float k = std::log((*dp_prev_ / dt_prev_) / (dp / dt)) / (0.5f * (dt + dt_prev_));
    const float q = std::fmin(0.95f, std::exp(-k * dt));
    p_pred = p + dp * q / (1.0f - q);
  }
  dp_prev_ = p_prev_ ? std::optional<float>(dp) : std::nullopt;
  dt_prev_ = dt;
  p_prev_ = p;
  // I mode: learn n from the response to the last step, once it has settled.
  if (ai && !moving && !first_after_write && have_before_ && measurable_ && p_before_ > 0 && p > 0) {
    const double lx = std::log(static_cast<double>(x_) / x_before_);
    if (std::fabs(lx) >= 0.02) {
      const double nm = std::log(static_cast<double>(p) / p_before_) / lx;
      const float nc = static_cast<float>(std::fmax(kMinN, std::fmin(kMaxN, nm)));
      n_est_ = 0.5f * (n_est_ + nc);
    }
    have_before_ = false;
  }
  TextBuf st(status_.text, sizeof status_.text);
  float nx = x_;
  bool raising = false;
  const float ratio = p > 0 ? target / p : INFINITY;
  // One register step changes P by about n x step / x: closer than 1.25 steps cannot be held. That
  // wider band only applies where a step really would overshoot: near zero it can exceed 100 %,
  // and 0 W (or several times the target) must never count as "holding".
  float tol = std::fmax(cfg_.tolerance, 1.25f * n * step / std::fmax(x_, step));
  if (tol > cfg_.tolerance && x_ > step) {
    const float up = p * std::pow((x_ + step) / x_, n);    // one step up
    const float down = p * std::pow((x_ - step) / x_, n);  // one step down
    const bool below = p < target * (1.0f - cfg_.tolerance);
    const bool above = p > target * (1.0f + cfg_.tolerance);
    if ((below && up <= target * (1.0f + cfg_.tolerance)) || (above && down >= target * (1.0f - cfg_.tolerance)))
      tol = cfg_.tolerance;  // a step brings it nearer without passing: take it
  } else if (tol > cfg_.tolerance && p < target * (1.0f - cfg_.tolerance)) {
    tol = cfg_.tolerance;  // at one register step: up is the only way
  }
  if (p >= target * (1.0f + tol)) {
    // Above the target: down at once. Far above (more than 10 %, e.g. a load that came back after
    // an open circuit): one step to where a resistor would be at the target, from what the load
    // actually sees (in CC the output voltage is below V set). Else the normal gain.
    const float base = std::fmin(x_, ai ? i : v);
    if (ratio < 1.0f / kFarAbove) {
      nx = base * std::pow(ratio, 1.0f / n);
    } else {
      nx = x_ * std::exp(std::fmax(-std::log(kMaxStep), kGain * std::log(ratio) / n));
    }
    st.s("Adjusting down: ").f(p, 2).s(" W, target ").n(target).s(" W.");
  } else if (p >= target * (1.0f - tol)) {
    st.s("Holding ").n(target).s(" W: ").f(v, 2).s(" V x ").f(i, 3).s(" A = ").f(p, 2).s(" W");
    st.s(measurable_ ? "." : " (the current is below what the supply measures reliably, so this is approximate).");
  } else if (limited) {
    st.s(ai ? "The voltage limit of " : "The current limit of ").n(fixed_).s(ai ? " V" : " A")
        .s(" holds the output: ").f(p, 2).s(" W, below the target of ").n(target).s(" W.");
  } else if (at_ceiling) {
    st.s("At the ").s(ai ? "current" : "voltage").s(" ceiling of ").n(x_).s(ai ? " A: " : " V: ").f(p, 2)
        .s(" W, below the target of ").n(target).s(" W.");
  } else if (!measurable_) {
    // Below the floor the power is only roughly known: up by x 1.25 (at least 10 register steps),
    // but never past where a resistor would reach the target.
    nx = std::fmax(x_ * kMaxStep, x_ + 10.0f * step);
    if (p > 0) nx = std::fmin(nx, x_ * std::pow(ratio, 1.0f / n));
    nx = std::fmax(nx, x_ + step);
    raising = true;
    st.s("Searching: the current (").n(i).s(" A) is below the ").n(floor_a)
        .s(" A the supply measures reliably; raising ").s(ai ? "I." : "V.");
  } else if (!p_pred || *p_pred >= target * (1.0f - tol)) {
    st.s("Waiting for the load to settle: ").f(p, 2).s(" W, target ").n(target).s(" W.");
  } else {
    const float lim = std::log(ai ? kMaxStepI : kMaxStep);
    nx = x_ * std::exp(std::fmin(lim, kGain * std::log(target / *p_pred) / n));
    raising = true;
    st.s("Adjusting: ").f(p, 2).s(" W, target ").n(target).s(" W.");
  }
  // No load (or one that needs less current than the supply can measure) at the ceiling: the run
  // cannot do anything useful, and must not wait there with the ceiling voltage for a load to come.
  if (!measurable_ && (at_ceiling || limited) && p < target * (1.0f - tol)) {
    if (no_load_since_ < 0) no_load_since_ = t;
    if (t - no_load_since_ >= kNoLoadMs) {
      char why[160];
      TextBuf(why, sizeof why).s("No load, or the load needs less current than the supply measures (").n(floor_a)
          .s(" A); constant power stopped.");
      finish(t, AutoOutcome::aborted, AutoEnd::no_load, why);
      build();
      return cmd_;
    }
  } else {
    no_load_since_ = -1;
  }
  (void)raising;
  long long u = std::isfinite(nx) ? units(nx, step) : units(x_, step);
  if (u > x_max_units_) u = x_max_units_;
  if (u < 1) u = 1;
  // Never up while the power is at or above the target (whatever the floor says).
  if (u > units(x_, step) && p >= target) u = units(x_, step);
  if (u != units(x_, step)) {
    x_before_ = x_;
    p_before_ = p;
    have_before_ = true;
    x_ = static_cast<float>(static_cast<double>(u) * step);
    dirty_ = true;
    last_write_t_ = t;
    p_prev_.reset();  // the next reading is the first after this write
    dp_prev_.reset();
  }
  fill_status(t);  // (the sentence above stays)
  build();
  return cmd_;
}

}  // namespace rdc
