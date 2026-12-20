#include "sim_loads.h"

#include <cmath>

namespace rdc {

// ---- lamp -----------------------------------------------------------------------------------------

LampLoad::LampLoad(float rated_v, float rated_w, float cold_ratio, int64_t tau_ms)
    : r_hot_(rated_v * rated_v / rated_w), r_cold_(r_hot_ / cold_ratio), p_rated_(rated_w), tau_ms_(tau_ms) {}

float LampLoad::ohms() const { return r_cold_ + (r_hot_ - r_cold_) * theta_; }

void LampLoad::advance(int64_t now_ms) {
  if (last_ms_ >= 0 && now_ms > last_ms_) {
    const int64_t dt = now_ms - last_ms_;
    const float p = dt > kOffGapMs ? 0.0f : p_last_;  // a long gap: the output was off
    const float target = p > 0 ? std::pow(std::fmin(p / p_rated_, 4.0f), 0.65f) : 0.0f;
    const float a = 1.0f - std::exp(-static_cast<float>(dt) / static_cast<float>(tau_ms_));
    theta_ += (target - theta_) * a;
  }
  last_ms_ = now_ms;
}

OperatingPoint LampLoad::solve(float v_set, float i_set, int64_t now_ms) {
  advance(now_ms);
  const float r = ohms();
  OperatingPoint op;
  const float i = v_set / r;
  if (i > i_set) {
    op.i = i_set;
    op.v = i_set * r;
    op.cc = true;
  } else {
    op.i = i;
    op.v = v_set;
  }
  p_last_ = op.v * op.i;
  return op;
}

// ---- Peltier --------------------------------------------------------------------------------------

PeltierLoad::PeltierLoad(float ohms, float seebeck_v_per_k, float k_per_a, int64_t tau_ms)
    : r_(ohms), s_(seebeck_v_per_k), g_(k_per_a), tau_ms_(tau_ms) {}

void PeltierLoad::advance(int64_t now_ms) {
  if (last_ms_ >= 0 && now_ms > last_ms_) {
    const int64_t dt = now_ms - last_ms_;
    const float i = dt > kOffGapMs ? 0.0f : i_last_;
    const float a = 1.0f - std::exp(-static_cast<float>(dt) / static_cast<float>(tau_ms_));
    dt_k_ += (g_ * i - dt_k_) * a;
  }
  last_ms_ = now_ms;
}

OperatingPoint PeltierLoad::solve(float v_set, float i_set, int64_t now_ms) {
  advance(now_ms);
  const float emf = s_ * dt_k_;
  OperatingPoint op;
  const float i = std::fmax(0.0f, (v_set - emf) / r_);
  if (i > i_set) {
    op.i = i_set;
    op.v = i_set * r_ + emf;
    op.cc = true;
  } else {
    op.i = i;
    op.v = v_set;
  }
  i_last_ = op.i;
  return op;
}

// ---- diode ----------------------------------------------------------------------------------------

DiodeLoad::DiodeLoad(double i_s, double n_vt, double r_series) : is_(i_s), nvt_(n_vt), rs_(r_series) {}

double DiodeLoad::voltage_at(double i) const { return nvt_ * std::log(i / is_ + 1.0) + i * rs_; }

double DiodeLoad::current_at(double v) const {
  if (v <= 0) return 0;
  // voltage_at() rises with the current: bisection.
  double lo = 0, hi = v / rs_ + 1e-9;
  for (int k = 0; k < 100; ++k) {
    const double mid = 0.5 * (lo + hi);
    if (voltage_at(mid) > v) {
      hi = mid;
    } else {
      lo = mid;
    }
  }
  return 0.5 * (lo + hi);
}

OperatingPoint DiodeLoad::solve(float v_set, float i_set, int64_t /*now_ms*/) {
  OperatingPoint op;
  const double i = current_at(v_set);
  if (i > i_set) {
    op.i = i_set;
    op.v = static_cast<float>(voltage_at(i_set));
    op.cc = true;
  } else {
    op.i = static_cast<float>(i);
    op.v = v_set;
  }
  return op;
}

}  // namespace rdc
