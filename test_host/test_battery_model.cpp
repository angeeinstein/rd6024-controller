// The battery model for the simulated supply, alone and plugged into SimRd60xx.
#include <cmath>

#include "battery_model.h"
#include "charge_bench.h"
#include "rd_models.h"
#include "sim_rd60xx.h"
#include "testing.h"

using namespace rdc;
using bench::profile;

TEST(resting_voltage_is_the_ocv_times_cells) {
  const Profile li = profile("li-ion-nmc-4v20");
  BatteryModel b(BatteryModelParams::for_profile(li, 4, 10.0f, 0.5f));
  CHECK_NEAR(b.idle_voltage(0), 4 * 3.8, 1e-4);
  CHECK_NEAR(b.soc(), 0.5, 1e-6);
  CHECK(b.has_own_voltage());
  CHECK(!b.probe_temp_c().has_value());  // no probe on it
}

TEST(constant_current_charges_by_ampere_hours) {
  const Profile li = profile("li-ion-nmc-4v20");
  BatteryModelParams mp = BatteryModelParams::for_profile(li, 4, 10.0f, 0.3f);
  BatteryModel b(mp);
  int64_t t = 0;
  OperatingPoint op = b.solve(20.0f, 5.0f, t);
  CHECK(op.cc);
  CHECK_NEAR(op.i, 5.0, 1e-6);
  // V = OCV + I x R0 (+ R1, still relaxed at the start)
  CHECK_NEAR(op.v, 4 * ocv_voltage(li.ocv, 0.3f) + 5.0f * mp.r0_ohm, 1e-3);
  for (int k = 0; k < 3600; ++k) op = b.solve(20.0f, 5.0f, t += 1000);
  // 1 h at 5 A = 5 Ah = 0.5 of 10 Ah (x 0.995 coulomb efficiency)
  CHECK_NEAR(b.soc(), 0.3 + 0.5 * 0.995, 2e-3);
  CHECK_NEAR(b.ah_in(), 5.0, 1e-2);
  // The polarisation has built up: about I x R1 above the ohmic voltage.
  CHECK_NEAR(op.v - (4 * ocv_voltage(li.ocv, b.soc()) + 5.0f * mp.r0_ohm), 5.0f * mp.r1_ohm, 0.01);
}

TEST(constant_voltage_current_tapers) {
  const Profile li = profile("li-ion-nmc-4v20");
  BatteryModel b(BatteryModelParams::for_profile(li, 1, 2.0f, 0.85f));
  int64_t t = 0;
  OperatingPoint op = b.solve(4.2f, 1.0f, t);
  for (int k = 0; k < 1800 && op.cc; ++k) op = b.solve(4.2f, 1.0f, t += 1000);
  CHECK(!op.cc);
  const float i1 = op.i;
  for (int k = 0; k < 1200; ++k) op = b.solve(4.2f, 1.0f, t += 1000);
  CHECK(op.i < 0.5f * i1);
  CHECK_NEAR(op.v, 4.2, 1e-6);
}

TEST(setpoint_below_the_battery_gives_no_current) {
  const Profile li = profile("li-ion-nmc-4v20");
  BatteryModel b(BatteryModelParams::for_profile(li, 4, 10.0f, 0.5f));
  const OperatingPoint op = b.solve(10.0f, 5.0f, 0);
  CHECK_NEAR(op.i, 0.0, 1e-9);
  CHECK_NEAR(op.v, 15.2, 1e-3);  // the battery holds its own voltage
}

TEST(current_step_shows_the_ohmic_resistance) {
  const Profile li = profile("li-ion-nmc-4v20");
  const BatteryModelParams mp = BatteryModelParams::for_profile(li, 10, 5.0f, 0.4f);
  BatteryModel b(mp);
  int64_t t = 0;
  OperatingPoint op;
  for (int k = 0; k < 300; ++k) op = b.solve(50.0f, 5.0f, t += 1000);
  const float v1 = op.v;
  op = b.solve(50.0f, 2.5f, t += 1);  // the step, immediately
  CHECK_NEAR((v1 - op.v) / 2.5f, mp.r0_ohm, 0.02 * mp.r0_ohm);
}

TEST(heating_and_cooling) {
  const Profile li = profile("li-ion-nmc-4v20");
  BatteryModelParams mp = BatteryModelParams::for_profile(li, 4, 10.0f, 0.2f);
  mp.probe = true;
  BatteryModel b(mp);
  int64_t t = 0;
  for (int k = 0; k < 1800; ++k) b.solve(20.0f, 10.0f, t += 1000);
  const float hot = b.temp_c();
  CHECK(hot > 25.5f);
  CHECK(hot < 40.0f);
  CHECK_NEAR(*b.probe_temp_c(), hot, 1e-6);
  for (int k = 0; k < 3600; ++k) b.idle_voltage(t += 1000);
  CHECK(b.temp_c() < hot - 0.5f * (hot - 25.0f));  // 1 h at 20 min time constant
}

TEST(nickel_voltage_peaks_and_drops_while_heating_after_full) {
  const Profile ni = profile("nimh");
  BatteryModelParams mp = BatteryModelParams::for_profile(ni, 8, 2.0f, 0.3f);
  BatteryModel b(mp);
  int64_t t = 0;
  float peak = 0, peak_soc = 0, peak_temp = 0, v = 0;
  for (int k = 0; k < 2 * 3600; ++k) {
    v = b.solve(13.0f, 2.0f, t += 1000).v;
    if (v > peak) {
      peak = v;
      peak_soc = b.soc();
      peak_temp = b.temp_c();
    }
  }
  CHECK(peak_soc > 0.85f);       // the peak comes near full
  CHECK(peak - v > 8 * 0.004f);  // then -dV of more than 4 mV per cell
  CHECK(b.temp_c() > peak_temp + 3.0f);
  CHECK(b.soc() > 0.97f);
}

TEST(lead_gassing_grows_with_voltage_and_temperature) {
  const Profile agm = profile("lead-agm");
  BatteryModelParams mp = BatteryModelParams::for_profile(agm, 6, 20.0f, 1.0f);
  BatteryModel cool(mp);
  // Full battery: at float, a small current flows (gassing).
  OperatingPoint f = cool.solve(6 * 2.275f, 5.0f, 0);
  CHECK(f.i > 0.005f);
  CHECK(f.i < 0.2f);
  OperatingPoint a = cool.solve(6 * 2.45f, 5.0f, 1);
  CHECK(a.i > 2.0f * f.i);
  mp.temp_c = 35.0f;
  BatteryModel warm(mp);
  OperatingPoint w = warm.solve(6 * 2.275f, 5.0f, 0);
  CHECK(w.i > 1.5f * f.i);
}

TEST(a_load_on_the_battery_keeps_the_cv_current_up) {
  const Profile li = profile("li-ion-nmc-4v20");
  BatteryModelParams mp = BatteryModelParams::for_profile(li, 1, 2.0f, 1.0f);
  mp.load_a = 0.2f;
  BatteryModel b(mp);
  const OperatingPoint op = b.solve(4.2f, 1.0f, 0);
  CHECK_NEAR(op.i, 0.2, 0.05);
}

TEST(disconnected_battery_is_no_load) {
  const Profile li = profile("li-ion-nmc-4v20");
  BatteryModel b(BatteryModelParams::for_profile(li, 4, 10.0f, 0.5f));
  b.set_connected(false);
  const OperatingPoint op = b.solve(16.8f, 5.0f, 0);
  CHECK_NEAR(op.v, 16.8, 1e-6);
  CHECK_NEAR(op.i, 0.0, 1e-9);
  CHECK_NEAR(b.idle_voltage(1000), 0.0, 1e-9);
}

TEST(simulator_shows_battery_and_probe_registers) {
  const Profile li = profile("li-ion-nmc-4v20");
  SimRd60xx sim(bench::rd6024());
  BatteryModelParams mp = BatteryModelParams::for_profile(li, 4, 10.0f, 0.5f);
  mp.probe = true;
  mp.temp_c = 31.4f;
  BatteryModel b(mp);
  sim.update(0);
  CHECK_EQ(sim.reg(reg::kBatteryMode), 0);  // the internal resistor has no voltage
  sim.set_load(&b);
  sim.update(1000);
  CHECK_EQ(sim.reg(reg::kBatteryMode), 1);
  CHECK_EQ(sim.reg(reg::kVBattery), 1520);  // 15.20 V, output off
  CHECK_EQ(sim.reg(reg::kVOut), 0);  // the output itself is off
  CHECK_EQ(sim.reg(reg::kExtTempC), 31);
  CHECK_EQ(sim.reg(reg::kExtTempF), 89);  // 88.5 °F
  sim.set_reg(reg::kVSet, 1680);
  sim.set_reg(reg::kISet, 500);
  sim.set_reg(reg::kOutput, 1);
  sim.update(2000);
  CHECK_EQ(sim.reg(reg::kIOut), 500);
  CHECK_EQ(sim.reg(reg::kCvCc), 1);  // CC
  CHECK_EQ(sim.reg(reg::kVBattery), sim.reg(reg::kVOut));
  sim.set_external_temp_c(-5.0f);
  CHECK_EQ(sim.reg(reg::kExtTempCSign), 1);
  CHECK_EQ(sim.reg(reg::kExtTempC), 5);
  CHECK_EQ(sim.reg(reg::kExtTempF), 23);
}
