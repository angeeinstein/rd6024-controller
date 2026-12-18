// A battery for the simulated supply (PLAN 9.4): it plugs into SimRd60xx as a LoadModel, so
// the charger can be tested against something that behaves like a battery, through the same
// registers as the real supply.
//
// What it models (deliberately simple, but with the effects the charger has to see):
//  - the resting voltage from the profile's OCV table (per cell, x cells), plus, only while
//    charging, a steep extra voltage near full for chemistries whose charge voltage is above
//    their full resting voltage (LiFePO4, lead), so that a constant-voltage phase tapers off;
//  - an ohmic resistance R0 and one polarisation branch R1 || C (time constant tau1);
//  - state of charge by counting the stored charge (coulomb efficiency; nickel stores less and
//    less near full, the rest becomes heat);
//  - temperature: I^2 R and the unstored energy heat the battery, which cools towards the
//    ambient; nickel's voltage falls with temperature, which makes the -dV after full;
//  - lead: a small gassing current that grows with voltage and temperature;
//  - a constant load on the battery (load_a), so the current in constant voltage does not fall
//    to zero;
//  - removal (set_connected(false)): no load any more.
// Time is passed in; the model integrates between calls with the current of the last call.
#pragma once

#include <cstdint>
#include <optional>

#include "charge_profile.h"
#include "sim_rd60xx.h"

namespace rdc {

struct BatteryModelParams {
  uint16_t cells = 1;
  float capacity_ah = 1.0f;
  float soc = 0.5f;  // at the start, 0..1
  OcvTable ocv;      // per cell
  float r0_ohm = 0.05f;   // pack, ohmic
  float r1_ohm = 0.025f;  // pack, polarisation
  float tau1_s = 60.0f;
  float top_rise_v = 0.0f;     // per cell: extra voltage to charge at full charge ...
  float top_rise_from = 0.9f;  // ... rising (quadratically) from this state of charge
  float coulomb_eff = 1.0f;
  // nickel
  bool nickel = false;
  float nickel_knee = 0.85f;  // above this state of charge, the stored share falls to 0 at full
  float temp_coeff_v_per_c = 0.0f;  // per cell, around 25 °C
  // lead: gassing current = gas_a_per_ah x capacity x exp((V/cell - gas_ref_v) / gas_slope_v),
  // doubled every 10 °C above 25 °C
  float gas_a_per_ah = 0.0f;
  float gas_ref_v = 2.27f;
  float gas_slope_v = 0.09f;
  // A load on the battery (e.g. a device that stays connected), A at the terminals.
  float load_a = 0.0f;
  // thermal (pack)
  float heat_capacity_j_per_c = 100.0f;
  float cooling_w_per_c = 0.1f;
  float ambient_c = 25.0f;
  float temp_c = 25.0f;  // at the start
  bool probe = false;    // the supply's probe is on this battery

  // Typical values for a profile's chemistry: resistance by capacity, the OCV table of the
  // profile, the thermal mass, nickel and lead effects.
  static BatteryModelParams for_profile(const Profile& p, uint16_t cells, float capacity_ah, float soc);
};

class BatteryModel : public LoadModel {
 public:
  explicit BatteryModel(const BatteryModelParams& params);

  OperatingPoint solve(float v_set, float i_set, int64_t now_ms) override;
  bool has_own_voltage() const override { return true; }
  float idle_voltage(int64_t now_ms) override;
  std::optional<float> probe_temp_c() const override;

  // Removal: disconnected, the output sees no load (and the battery keeps its state).
  void set_connected(bool connected) { connected_ = connected; }
  bool connected() const { return connected_; }
  void set_ambient_c(float c) { p_.ambient_c = c; }
  void set_temp_c(float c) { temp_ = c; }

  float soc() const { return soc_; }
  float temp_c() const { return temp_; }
  float ah_in() const { return ah_; }  // charge into the terminals
  float current() const { return i_last_; }
  float voltage() const { return v_last_; }
  // The pack's internal voltage now (resting voltage + polarisation).
  float emf() const;
  const BatteryModelParams& params() const { return p_; }

 private:
  void advance(int64_t now_ms);
  float eq_cell() const;   // resting voltage per cell (OCV + temperature)
  float top_cell() const;  // extra voltage per cell needed to push charge in near full
  float gas_a(float v_pack) const;
  float battery_current(float v_pack) const;  // into the battery (negative: out of it)
  float supply_current(float v_pack) const;   // battery + load + gassing, at least 0
  float open_voltage() const;                 // the terminals with no supply current

  BatteryModelParams p_;
  bool connected_ = true;
  bool started_ = false;
  int64_t last_ms_ = 0;
  float soc_;
  float v1_ = 0;  // polarisation voltage (pack)
  float temp_;
  float ah_ = 0;
  float i_last_ = 0;
  float v_last_ = 0;
};

}  // namespace rdc
