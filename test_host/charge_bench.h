// A charging bench for the host tests: the simulated RD6024 with a battery model on its
// output, and the charger ticked once per simulated second. Measurements come from the
// simulator's registers (so they have the supply's 10 mV / 10 mA steps), and the charger's
// setpoints are written back into the registers, as the firmware's write queue would.
#pragma once

#include <cstdio>
#include <cstring>
#include <vector>

#include "battery_model.h"
#include "charge_profile.h"
#include "charger.h"
#include "rd_models.h"
#include "sim_rd60xx.h"

namespace bench {

using namespace rdc;

inline const Model& rd6024() { return *model_by_name("RD6024"); }

inline Profile profile(const char* id) {
  Profile p;
  if (!find_builtin_profile(id, p)) std::printf("  (no built-in profile %s)\n", id);
  return p;
}

inline Battery battery(const char* profile_id, uint16_t cells, float capacity_ah, bool bms, bool probe) {
  Battery b;
  copy_text(b.name, sizeof b.name, "test battery");
  copy_text(b.profile_id, sizeof b.profile_id, profile_id);
  b.cells = cells;
  b.capacity_ah = capacity_ah;
  b.has_bms = bms;
  b.temp_probe = probe;
  return b;
}

struct Bench {
  SimRd60xx sim{rd6024()};
  Profile prof;
  Battery bat;
  BatteryModel model;
  Charger ch;
  ChargeOptions opt;
  int64_t now = 0;
  std::vector<ChargePhase> phases;  // every phase seen, in order (no repeats in a row)
  std::vector<ChargeEvent> events;
  float max_v_set = 0;
  ChargeCommand last;

  Bench(const Profile& p, const Battery& b, float soc, float temp_c = 25.0f)
      : prof(p), bat(b), model(make_params(p, b, soc, temp_c)) {
    sim.set_load(&model);
    sim.set_reg(reg::kOutput, 0);
    opt.terminal = b.has_bms ? Terminal::output : Terminal::battery;
  }

  Bench(const Profile& p, const Battery& b, const BatteryModelParams& mp) : prof(p), bat(b), model(mp) {
    sim.set_load(&model);
    sim.set_reg(reg::kOutput, 0);
    opt.terminal = b.has_bms ? Terminal::output : Terminal::battery;
  }

  static BatteryModelParams make_params(const Profile& p, const Battery& b, float soc, float temp_c) {
    BatteryModelParams mp = BatteryModelParams::for_profile(p, b.cells, b.capacity_ah, soc);
    mp.temp_c = temp_c;
    mp.ambient_c = temp_c;
    mp.probe = b.temp_probe;
    return mp;
  }

  Measurement read() {
    sim.update(now);
    Measurement m;
    m.link_ok = true;
    const bool on = sim.reg(reg::kOutput) != 0;
    m.v = static_cast<float>(sim.reg(reg::kVBattery)) / 100.0f;
    m.i = static_cast<float>(sim.reg(reg::kIOut)) / 100.0f;
    m.mode = sim.reg(reg::kCvCc) ? OutputMode::cc : OutputMode::cv;
    m.output_on = on;
    if (bat.temp_probe) {
      const float t = static_cast<float>(sim.reg(reg::kExtTempC));
      m.temp_c = sim.reg(reg::kExtTempCSign) ? -t : t;
    }
    m.v_set = static_cast<float>(sim.reg(reg::kVSet)) / 100.0f;
    m.i_set = static_cast<float>(sim.reg(reg::kISet)) / 100.0f;
    return m;
  }

  void apply(const ChargeCommand& c) {
    last = c;
    for (size_t k = 0; k < c.event_count; ++k) events.push_back(c.events[k]);
    if (phases.empty() || phases.back() != c.phase) phases.push_back(c.phase);
    if (!c.setpoints_changed) return;
    const float v = c.setpoints.v_set.value_or(0.0f);
    const float i = c.setpoints.i_set.value_or(0.0f);
    if (v > max_v_set) max_v_set = v;
    sim.set_reg(reg::kVSet, encode_voltage(rd6024(), v).value_or(0));
    sim.set_reg(reg::kISet, encode_current(rd6024(), i).value_or(0));
    sim.set_reg(reg::kOutput, c.setpoints.on.value_or(false) ? 1 : 0);
  }

  CheckResult start() {
    const Measurement rest = read();
    const CheckResult r = ch.start(now, bat, prof, opt, rest);
    if (r.ok) apply(ch.last_command());
    return r;
  }

  ChargeCommand step(int64_t dt_ms = 1000) {
    now += dt_ms;
    const Measurement m = read();
    const ChargeCommand c = ch.tick(now, m);
    apply(c);
    return c;
  }

  // Ticks until the session ends, `until` returns true, or max_s simulated seconds pass.
  template <typename F>
  bool run_until(int64_t max_s, F until) {
    for (int64_t k = 0; k < max_s; ++k) {
      step();
      if (!ch.active() || until()) return true;
    }
    return false;
  }
  bool run(int64_t max_s) {
    return run_until(max_s, [] { return false; });
  }

  bool saw(ChargePhase p) const {
    for (ChargePhase q : phases)
      if (q == p) return true;
    return false;
  }
  bool event_contains(const char* text) const {
    for (const ChargeEvent& e : events)
      if (std::strstr(e.text, text) != nullptr) return true;
    return false;
  }
};

}  // namespace bench
