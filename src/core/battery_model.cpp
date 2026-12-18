#include "battery_model.h"

#include <cmath>

namespace rdc {

namespace {

constexpr int64_t kMaxStepMs = 1000;  // integration step

}  // namespace

BatteryModelParams BatteryModelParams::for_profile(const Profile& p, uint16_t cells, float capacity_ah, float soc) {
  BatteryModelParams b;
  b.cells = cells < 1 ? 1 : cells;
  b.capacity_ah = capacity_ah > 0 ? capacity_ah : 1.0f;
  b.soc = soc;
  b.ocv = p.ocv;
  // Resistance per cell ~ k / capacity (Ohm x Ah), and thermal mass per cell and Ah.
  float k = 0.05f;
  float heat_per_ah = 16.0f;  // J/°C per cell per Ah
  float r1_share = 0.5f;
  switch (p.family) {
    case ChemFamily::lithium:
    case ChemFamily::sodium:
      k = 0.05f;
      heat_per_ah = 16.0f;
      b.coulomb_eff = 0.995f;
      b.top_rise_from = 0.9f;
      break;
    case ChemFamily::lead_acid:
      k = 0.03f;
      heat_per_ah = 38.0f;
      r1_share = 1.0f;
      b.coulomb_eff = 0.95f;
      b.top_rise_from = 0.75f;
      b.gas_a_per_ah = 0.001f;
      break;
    case ChemFamily::nickel:
      k = 0.04f;
      heat_per_ah = 40.0f;
      b.nickel = true;
      b.temp_coeff_v_per_c = -0.002f;
      break;
    case ChemFamily::capacitor:
      k = 0.00075f;
      heat_per_ah = 300.0f;
      r1_share = 0.2f;
      b.tau1_s = 1.0f;
      break;
    case ChemFamily::custom: break;
  }
  const float r_cell = k / b.capacity_ah;
  b.r0_ohm = r_cell * b.cells;
  b.r1_ohm = b.r0_ohm * r1_share;
  // Chemistries whose charge voltage is above the full resting voltage get a steep rise near
  // full, so that a constant-voltage phase tapers off as in a real battery.
  if (p.family == ChemFamily::lithium || p.family == ChemFamily::sodium || p.family == ChemFamily::lead_acid) {
    const float full_ocv = ocv_voltage(p.ocv, 1.0f);
    const float rise = final_v_cell(p) + 0.1f - full_ocv;
    b.top_rise_v = rise > 0 ? rise : 0.0f;
  }
  b.heat_capacity_j_per_c = heat_per_ah * b.capacity_ah * b.cells;
  b.cooling_w_per_c = b.heat_capacity_j_per_c / 1200.0f;  // cools with a time constant of 20 min
  return b;
}

BatteryModel::BatteryModel(const BatteryModelParams& params)
    : p_(params), soc_(params.soc), temp_(params.temp_c) {
  v_last_ = emf();
}

float BatteryModel::eq_cell() const {
  return ocv_voltage(p_.ocv, soc_) + p_.temp_coeff_v_per_c * (temp_ - 25.0f);
}

float BatteryModel::top_cell() const {
  if (p_.top_rise_v <= 0 || soc_ <= p_.top_rise_from || p_.top_rise_from >= 1.0f) return 0.0f;
  const float x = (soc_ - p_.top_rise_from) / (1.0f - p_.top_rise_from);
  return p_.top_rise_v * x * x;
}

float BatteryModel::emf() const { return p_.cells * eq_cell() + v1_; }

float BatteryModel::gas_a(float v_pack) const {
  if (p_.gas_a_per_ah <= 0) return 0.0f;
  float x = (v_pack / p_.cells - p_.gas_ref_v) / p_.gas_slope_v;
  if (x > 20.0f) x = 20.0f;
  const float temp_factor = std::exp2((temp_ - 25.0f) / 10.0f);
  return p_.gas_a_per_ah * p_.capacity_ah * std::exp(x) * temp_factor;
}

float BatteryModel::battery_current(float v_pack) const {
  const float e_dis = emf();                      // below this, the battery gives current
  const float e_chg = e_dis + p_.cells * top_cell();  // above this, it takes current
  if (v_pack > e_chg) return (v_pack - e_chg) / p_.r0_ohm;
  if (v_pack < e_dis) return (v_pack - e_dis) / p_.r0_ohm;
  return 0.0f;
}

float BatteryModel::supply_current(float v_pack) const {
  const float i = battery_current(v_pack) + p_.load_a + gas_a(v_pack);
  return i > 0 ? i : 0.0f;
}

float BatteryModel::open_voltage() const { return emf() - p_.load_a * p_.r0_ohm; }

void BatteryModel::advance(int64_t now_ms) {
  if (!started_) {
    started_ = true;
    last_ms_ = now_ms;
    return;
  }
  int64_t left = now_ms - last_ms_;
  last_ms_ = now_ms;
  while (left > 0) {
    const int64_t step = left > kMaxStepMs ? kMaxStepMs : left;
    left -= step;
    const float dt = static_cast<float>(step) / 1000.0f;
    const float i = connected_ ? i_last_ : 0.0f;
    // Into the battery: the supply's current minus the load and the gassing current.
    float i_gas = gas_a(v_last_);
    if (i_gas > i) i_gas = i;
    const float i_batt = i - p_.load_a - i_gas;
    // Charge stored: nickel stores less and less near full; a discharge is all taken out.
    float stored_share = p_.coulomb_eff;
    if (p_.nickel && soc_ > p_.nickel_knee) stored_share *= (1.0f - soc_) / (1.0f - p_.nickel_knee);
    const float i_store = i_batt > 0 ? i_batt * stored_share : i_batt;
    const float e_eq = p_.cells * eq_cell();  // what the stored charge is worth
    soc_ += i_store * dt / (3600.0f * p_.capacity_ah);
    if (soc_ > 1.0f) soc_ = 1.0f;
    if (soc_ < 0.0f) soc_ = 0.0f;
    // Polarisation: relaxes towards i x R1.
    const float target = i * p_.r1_ohm;
    v1_ = target + (v1_ - target) * std::exp(-dt / p_.tau1_s);
    // Heat: the electrical power into the battery minus what is stored, plus the gassing.
    float heat = (i_batt > 0 ? v_last_ * i_batt - e_eq * i_store : 0.0f) + v_last_ * i_gas;
    if (heat < 0) heat = 0;
    temp_ += dt * (heat - p_.cooling_w_per_c * (temp_ - p_.ambient_c)) / p_.heat_capacity_j_per_c;
    ah_ += i * dt / 3600.0f;
  }
}

OperatingPoint BatteryModel::solve(float v_set, float i_set, int64_t now_ms) {
  advance(now_ms);
  OperatingPoint op;
  if (!connected_) {
    op.v = v_set;  // no load: the output sits at the setpoint
    op.i = 0;
    i_last_ = 0;
    v_last_ = v_set;
    return op;
  }
  const float v_open = open_voltage();
  if (v_set <= v_open) {
    // The battery is above the setpoint; the supply cannot take current back.
    op.v = v_open;
    op.i = 0;
  } else if (supply_current(v_set) <= i_set) {
    op.v = v_set;  // CV
    op.i = supply_current(v_set);
  } else {
    // CC: the voltage where the battery side takes exactly i_set (monotonic in V).
    float lo = v_open, hi = v_set;
    for (int k = 0; k < 40; ++k) {
      const float mid = 0.5f * (lo + hi);
      if (supply_current(mid) > i_set)
        hi = mid;
      else
        lo = mid;
    }
    op.v = 0.5f * (lo + hi);
    op.i = i_set;
    op.cc = true;
  }
  i_last_ = op.i;
  v_last_ = op.v;
  return op;
}

float BatteryModel::idle_voltage(int64_t now_ms) {
  advance(now_ms);
  i_last_ = 0;
  v_last_ = connected_ ? open_voltage() : 0.0f;
  return v_last_;
}

std::optional<float> BatteryModel::probe_temp_c() const {
  if (!p_.probe) return std::nullopt;
  return temp_;
}

}  // namespace rdc
