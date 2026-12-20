// More loads for the simulated supply (sim_rd60xx.h), for the automation tests and the firmware's
// simulated mode: a lamp (cold filament), a Peltier element and a diode (LED). Each is a LoadModel:
// the simulator asks for the operating point (CV or CC) whenever it updates its registers.
//
// The thermal ones integrate their state between calls. solve() is only called while the output is
// on, so a call more than kOffGapMs after the last one means the output was off (or the link was
// down) in between: the load cooled without power for that time.
#pragma once

#include <cstdint>

#include "sim_rd60xx.h"

namespace rdc {

// A filament lamp: its resistance rises about tenfold from cold to hot, with a thermal time
// constant. theta = 0 cold, 1 at the rated power; steady theta = (P / P_rated)^0.65 (a tungsten
// filament's resistance grows more slowly than its power); R = R_cold + (R_hot - R_cold) x theta.
class LampLoad : public LoadModel {
 public:
  static constexpr int64_t kOffGapMs = 500;
  // rated_v, rated_w: the lamp's rating (R_hot = V^2 / P); cold_ratio = R_hot / R_cold; tau_ms.
  LampLoad(float rated_v, float rated_w, float cold_ratio = 10.0f, int64_t tau_ms = 400);
  OperatingPoint solve(float v_set, float i_set, int64_t now_ms) override;
  float ohms() const;
  float theta() const { return theta_; }

 private:
  void advance(int64_t now_ms);
  float r_hot_, r_cold_, p_rated_;
  int64_t tau_ms_;
  float theta_ = 0;
  float p_last_ = 0;
  int64_t last_ms_ = -1;
};

// A Peltier element: V = I x R + S x dT, where the temperature difference dT follows g x I with a
// time constant (the back-EMF grows as the element pumps heat).
class PeltierLoad : public LoadModel {
 public:
  static constexpr int64_t kOffGapMs = 500;
  PeltierLoad(float ohms = 1.5f, float seebeck_v_per_k = 0.05f, float k_per_a = 10.0f, int64_t tau_ms = 20000);
  OperatingPoint solve(float v_set, float i_set, int64_t now_ms) override;
  float delta_t() const { return dt_k_; }
  float back_emf() const { return s_ * dt_k_; }

 private:
  void advance(int64_t now_ms);
  float r_, s_, g_;
  int64_t tau_ms_;
  float dt_k_ = 0;
  float i_last_ = 0;
  int64_t last_ms_ = -1;
};

// A diode with a series resistance: I = Is x (exp(Vd / (n Vt)) - 1), V = Vd + I x Rs. The
// defaults are a white LED: about 2.6 V at 20 mA.
class DiodeLoad : public LoadModel {
 public:
  DiodeLoad(double i_s = 6.8e-20, double n_vt = 0.0646, double r_series = 5.0);
  // A 1 W power LED: 350 mA at 3.1 V (1 ohm in series).
  static DiodeLoad power_led() { return DiodeLoad(1.1384e-19, 0.0646, 1.0); }
  OperatingPoint solve(float v_set, float i_set, int64_t now_ms) override;
  // The current at a terminal voltage (CV), and the voltage at a current (CC).
  double current_at(double v) const;
  double voltage_at(double i) const;

 private:
  double is_, nvt_, rs_;
};

}  // namespace rdc
