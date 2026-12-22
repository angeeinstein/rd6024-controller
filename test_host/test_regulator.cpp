// Constant power (regulator.h): the configuration check, and the loop through the scheduler, the
// Modbus master and the simulated RD6024 on a resistor, a lamp (cold filament) and a Peltier
// element, in V mode and I mode.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#include "auto_station.h"
#include "regulator.h"
#include "sim_loads.h"
#include "testing.h"

using namespace rdc;
using autotest::Station;

namespace {

SupplyCaps caps60(std::optional<float> p = std::nullopt) {
  SupplyCaps c;
  c.v_max = 60;
  c.i_max = 24;
  c.p_available = p;
  return c;
}

RegulatorConfig cfg(float target, float v_max, float i_max, bool adjust_i = false) {
  RegulatorConfig c;
  c.target_w = target;
  c.v_max = v_max;
  c.i_max = i_max;
  c.adjust_i = adjust_i;
  return c;
}

// A run of constant power on a station, sampled every 200 ms: P measured, V set and I set.
struct Trace {
  std::vector<float> p, v_set, i_set;
  std::vector<int64_t> t;
};

Trace run(Station& s, int64_t ms) {
  Trace tr;
  const int64_t until = s.clock.now_ms() + ms;
  while (s.clock.now_ms() < until) {
    s.loop_for(200);
    if (s.state.v_out && s.state.i_out) {
      tr.p.push_back(*s.state.v_out * *s.state.i_out);
      tr.v_set.push_back(s.v_set());
      tr.i_set.push_back(s.i_set());
      tr.t.push_back(s.clock.now_ms());
    }
  }
  return tr;
}

// Direction changes of a setpoint in [from, end): a hunting loop changes direction all the time.
int reversals(const std::vector<float>& x, size_t from) {
  int n = 0, dir = 0;
  for (size_t k = from + 1; k < x.size(); ++k) {
    const float d = x[k] - x[k - 1];
    if (std::fabs(d) < 1e-6f) continue;
    const int nd = d > 0 ? 1 : -1;
    if (dir != 0 && nd != dir) ++n;
    dir = nd;
  }
  return n;
}

// The power stays within `tol` of the target from index `from` on.
bool settled_within(const Trace& tr, size_t from, float target, float tol) {
  if (tr.p.size() <= from) return false;
  for (size_t k = from; k < tr.p.size(); ++k)
    if (std::fabs(tr.p[k] - target) > tol * target) {
      std::printf("    at %zu: %.3f W\n", k, static_cast<double>(tr.p[k]));
      return false;
    }
  return true;
}

// Setpoint writes on the wire per second, at most.
int max_writes_per_s(const Station& s) {
  std::vector<int64_t> t;
  for (const Station::Wire& w : s.wire)
    if (w.reg == reg::kVSet || w.reg == reg::kISet) {
      if (t.empty() || t.back() != w.t) t.push_back(w.t);  // V and I in one write count once
    }
  int best = 0;
  for (size_t a = 0; a < t.size(); ++a) {
    size_t b = a;
    while (b < t.size() && t[b] - t[a] < 1000) ++b;
    best = std::max(best, static_cast<int>(b - a));
  }
  return best;
}

}  // namespace

// ---- the configuration ----------------------------------------------------------------------------

TEST(a_regulator_configuration_is_checked) {
  char why[200];
  CHECK(validate_regulator(cfg(25, 30, 3), caps60(), why, sizeof why));
  CHECK(!validate_regulator(cfg(0, 30, 3), caps60(), why, sizeof why));
  CHECK(!validate_regulator(cfg(25, 70, 3), caps60(), why, sizeof why));
  CHECK(std::strstr(why, "above the supply's limit of 60.0 V") != nullptr);
  CHECK(!validate_regulator(cfg(25, 30, 3), caps60(50.0f), why, sizeof why));  // 30 V x 3 A = 90 W
  CHECK(std::strstr(why, "is above the power limit of 50.0 W") != nullptr);
  CHECK(!validate_regulator(cfg(100, 30, 3), caps60(), why, sizeof why));
  CHECK(std::strstr(why, "cannot be reached") != nullptr);
  RegulatorConfig c = cfg(25, 30, 3);
  c.start = 40.0f;
  CHECK(!validate_regulator(c, caps60(), why, sizeof why));
  c.start.reset();
  c.duration_ms = 500;
  CHECK(!validate_regulator(c, caps60(), why, sizeof why));
  c.duration_ms = 0;
  c.tolerance = 0.5f;
  CHECK(!validate_regulator(c, caps60(), why, sizeof why));
}

// ---- the loop on three loads ----------------------------------------------------------------------

TEST(constant_power_settles_on_a_resistor_without_overshoot) {
  Station s;
  s.sim.internal_load().set_ohms(10.0f);
  REQUIRE(s.start(cfg(25, 30, 3)).ok);
  const Trace tr = run(s, 30000);
  REQUIRE(s.session.running());
  // 25 W on 10 ohm: 15.81 V, 1.58 A.
  const size_t from = tr.p.size() / 2;  // the last 15 s
  CHECK(settled_within(tr, from, 25.0f, 0.02f));
  CHECK(*std::max_element(tr.p.begin(), tr.p.end()) <= 25.0f * 1.03f);  // approached from below
  CHECK(reversals(tr.v_set, from) <= 1);
  CHECK_NEAR(tr.v_set.back(), 15.81, 0.15);
  CHECK(max_writes_per_s(s) <= 2);
  CHECK(std::strstr(s.session.status().text, "Holding 25") != nullptr);
  // The current limit stays the configured 3 A all the time (V mode).
  for (float i : tr.i_set) CHECK_NEAR(i, 3.0, 1e-4);
}

TEST(constant_power_settles_on_a_cold_filament_lamp) {
  Station s;
  LampLoad lamp(12.0f, 21.0f, 10.0f, 400);
  s.sim.set_load(&lamp);
  REQUIRE(s.start(cfg(15, 14, 3)).ok);
  const Trace tr = run(s, 40000);
  REQUIRE(s.session.running());
  const size_t from = tr.p.size() / 2;
  CHECK(settled_within(tr, from, 15.0f, 0.03f));
  CHECK(reversals(tr.v_set, from) <= 2);
  CHECK(*std::max_element(tr.p.begin(), tr.p.end()) <= 15.0f * 1.10f);
  CHECK(lamp.theta() > 0.5f);  // it is hot
  CHECK(max_writes_per_s(s) <= 2);
  // A slower filament (2 s) settles too.
  Station t;
  LampLoad slow(12.0f, 21.0f, 10.0f, 2000);
  t.sim.set_load(&slow);
  REQUIRE(t.start(cfg(15, 14, 3)).ok);
  const Trace tr2 = run(t, 60000);
  const size_t from2 = tr2.p.size() / 2;
  CHECK(settled_within(tr2, from2, 15.0f, 0.03f));
  CHECK(reversals(tr2.v_set, from2) <= 2);
  CHECK(*std::max_element(tr2.p.begin(), tr2.p.end()) <= 15.0f * 1.15f);
}

TEST(constant_power_follows_a_peltier_element_as_its_back_emf_grows) {
  // V mode: the back-EMF rises over 20 s, the current falls, the loop raises V.
  Station s;
  PeltierLoad pel(1.5f, 0.05f, 10.0f, 20000);
  s.sim.set_load(&pel);
  REQUIRE(s.start(cfg(12, 15, 6)).ok);
  const Trace tr = run(s, 150000);
  REQUIRE(s.session.running());
  // Steady state: e = 0.5 x I, V = 2 I, P = 2 I^2 = 12 W: I = 2.45 A, V = 4.90 V.
  const size_t from = tr.p.size() * 2 / 3;
  CHECK(settled_within(tr, from, 12.0f, 0.02f));
  CHECK(reversals(tr.v_set, from) <= 2);
  CHECK(*std::max_element(tr.p.begin(), tr.p.end()) <= 12.0f * 1.08f);
  CHECK_NEAR(tr.v_set.back(), 4.90, 0.15);
  CHECK(pel.back_emf() > 1.0f);
  // I mode on the same element.
  Station t;
  PeltierLoad pel2(1.5f, 0.05f, 10.0f, 20000);
  t.sim.set_load(&pel2);
  REQUIRE(t.start(cfg(12, 10, 5, true)).ok);
  const Trace tr2 = run(t, 150000);
  const size_t from2 = tr2.p.size() * 2 / 3;
  CHECK(settled_within(tr2, from2, 12.0f, 0.02f));
  CHECK(reversals(tr2.i_set, from2) <= 2);
  CHECK_NEAR(tr2.i_set.back(), 2.45, 0.05);
  for (float v : tr2.v_set) CHECK_NEAR(v, 10.0, 1e-4);  // the voltage limit stays fixed
}

TEST(constant_power_does_not_wind_up_against_the_current_limit) {
  Station s;
  s.sim.internal_load().set_ohms(10.0f);
  // 25 W on 10 ohm needs 1.58 A; the limit is 1 A (10 W at most).
  REQUIRE(s.start(cfg(25, 30, 1)).ok);
  run(s, 20000);
  REQUIRE(s.session.running());
  CHECK(std::strstr(s.session.status().text, "The current limit of 1.0 A holds the output") != nullptr);
  // V set stopped near where the limit took over (10 V), not at the 30 V ceiling.
  CHECK(s.v_set() < 13.0f);
}

TEST(constant_power_searches_up_while_the_current_is_not_measurable_and_stops_on_lost_readings) {
  Station s;
  s.sim.internal_load().set_ohms(100.0f);  // 0.5 V: 5 mA, below the floor
  RegulatorConfig c = cfg(4, 30, 1);
  REQUIRE(s.start(c).ok);
  s.loop_for(1500);
  CHECK(std::strstr(s.session.status().text, "Searching") != nullptr);
  const Trace tr = run(s, 30000);
  CHECK(settled_within(tr, tr.p.size() / 2, 4.0f, 0.03f));  // 20 V, 0.2 A
  // The supply stops answering: after 5 s the run ends, and the off goes out as a STOP write.
  s.dead = true;
  s.loop_for(8000);
  CHECK_EQ(s.session.status().end, AutoEnd::link_lost);
  CHECK_EQ(s.session.mode(), AutomationSession::Mode::ending);
  s.dead = false;
  s.loop_for(3000);
  CHECK_EQ(s.session.mode(), AutomationSession::Mode::idle);
  CHECK(!s.output());
}

TEST(constant_power_with_a_duration_ends_as_done) {
  Station s;
  RegulatorConfig c = cfg(10, 20, 2);
  c.duration_ms = 10000;
  REQUIRE(s.start(c).ok);
  REQUIRE(s.run_to_idle(20000));
  CHECK_EQ(s.session.status().outcome, AutoOutcome::done);
  CHECK_EQ(s.session.status().end, AutoEnd::finished);
  CHECK(!s.output());
  CHECK(s.saw_event("power_done", EventLevel::info));  // constant power: power_ events
  CHECK(s.saw_event("power_started", EventLevel::info));
  CHECK(!s.saw("program_done"));
  // It starts at 0.5 V and rises by at most x 1.25 per step (a write, then a settled reading):
  // most of the 10 s go to the soft start on 10 ohm.
  CHECK(s.session.status().wh > 10.0f * 0.5f / 3600.0f);
  CHECK(s.session.status().wh < 10.0f * 10.0f / 3600.0f);
}

// ---- review fixes ---------------------------------------------------------------------------------

TEST(constant_power_on_a_lamp_in_i_mode_settles_without_overshoot) {
  for (int64_t tau : {400, 2000, 4000}) {
    Station s;
    LampLoad lamp(12.0f, 21.0f, 10.0f, tau);
    s.sim.set_load(&lamp);
    REQUIRE(s.start(cfg(15, 14, 3, true)).ok);
    const Trace tr = run(s, 90000);
    REQUIRE(s.session.running());
    const size_t from = tr.p.size() * 2 / 3;
    // One register step of I changes a hot lamp's power by about 5.7 x 10 mA / 1.6 A = 3.5 %.
    CHECK(settled_within(tr, from, 15.0f, 0.04f));
    CHECK(reversals(tr.i_set, from) <= 2);
    CHECK(*std::max_element(tr.p.begin(), tr.p.end()) <= 15.0f * 1.045f);
  }
}

TEST(constant_power_on_a_lamp_does_not_depend_on_when_the_reads_come) {
  // The clock, the settings and the presets are read in between, so the readings are not evenly spaced.
  for (int64_t tau : {1000, 3000})
    for (float w : {8.0f, 18.0f})
      for (int64_t phase : {1, 390, 650}) {
        Station s;
        LampLoad lamp(12.0f, 21.0f, 10.0f, tau);
        s.sim.set_load(&lamp);
        s.loop_for(phase);
        REQUIRE(s.start(cfg(w, 14, 3, true)).ok);
        const Trace tr = run(s, 45000);
        CHECK(*std::max_element(tr.p.begin(), tr.p.end()) <= w * 1.045f);
        CHECK(settled_within(tr, tr.p.size() - 20, w, 0.045f));
      }
}

TEST(constant_power_never_raises_above_the_target_below_the_measurement_floor) {
  // 1 W on 1 kOhm needs 32 mA, far below the 0.15 A floor: it must not climb to 60 V (3.6 W).
  Station s;
  s.sim.internal_load().set_ohms(1000.0f);
  REQUIRE(s.start(cfg(1, 60, 1)).ok);
  const Trace tr = run(s, 30000);
  CHECK(*std::max_element(tr.p.begin(), tr.p.end()) <= 1.2f);
  CHECK(s.v_set() < 40.0f);
  CHECK(std::strstr(s.session.status().text, "approximate") != nullptr);
  // 2 W on 100 ohm (0.14 A, just below the floor): no swinging between the two rules.
  Station t;
  t.sim.internal_load().set_ohms(100.0f);
  REQUIRE(t.start(cfg(2, 30, 1)).ok);
  const Trace t2 = run(t, 60000);
  const size_t from = t2.p.size() / 2;
  CHECK(settled_within(t2, from, 2.0f, 0.05f));
  CHECK(*std::max_element(t2.p.begin(), t2.p.end()) <= 2.2f);
  CHECK(reversals(t2.v_set, from) <= 1);
}

TEST(constant_power_with_no_load_at_the_ceiling_stops_and_a_reconnect_sees_one_step) {
  Station s;
  s.sim.internal_load().set_ohms(10.0f);
  REQUIRE(s.start(cfg(10, 60, 1.6f)).ok);
  run(s, 20000);
  REQUIRE(s.session.running());
  s.sim.internal_load().set_ohms(1e7f);  // the load is disconnected
  run(s, 6000);
  CHECK(s.session.running());
  // The load comes back while V set is high: one reading above the target, then down in one step.
  s.sim.internal_load().set_ohms(10.0f);
  const Trace tr = run(s, 3000);
  int above = 0;
  for (float p : tr.p) above += p > 10.0f * 1.2f ? 1 : 0;
  CHECK(above <= 4);  // one write gap (500 ms) of readings at 5 Hz, at most
  CHECK(settled_within(tr, tr.p.size() - 3, 10.0f, 0.1f));
  // Disconnected for good: at the ceiling below the floor for 10 s, it stops with a sentence.
  s.sim.internal_load().set_ohms(1e7f);
  run(s, 25000);
  CHECK_EQ(s.session.status().end, AutoEnd::no_load);
  CHECK(std::strstr(s.session.status().text,
                    "No load, or the load needs less current than the supply measures (0.15 A)") != nullptr);
  run(s, 2000);
  CHECK(!s.output());
}

TEST(constant_power_rounds_its_limits_down_to_the_register_grid) {
  Station s;
  s.guard.set_budget(100.0f, Setpoints());
  s.sim.internal_load().set_ohms(4.0f);
  RegulatorConfig c = cfg(99, 20.006f, 4.997f);  // 99.97 W: within the cap, rounded up 100.05 W
  REQUIRE(s.start(c).ok);
  for (int k = 0; k < 150; ++k) {
    s.loop_for(200);
    CHECK(s.v_set() * s.i_set() <= 100.0f + 1e-3f);
    CHECK(s.v_set() <= 20.0f + 1e-4f);
  }
  CHECK_NEAR(s.i_set(), 4.99, 1e-4);  // the fixed current limit, rounded down
}

TEST(constant_power_from_a_tiny_start_value_does_not_hold_at_zero) {
  // Found by Codex: start at 0.01 V made the resolution allowance exceed 100 %, so 0 W counted
  // as "holding 10 W". The wide band may only apply where one register step would overshoot.
  Station s;
  s.sim.internal_load().set_ohms(10.0f);
  RegulatorConfig c = cfg(10, 20, 2);
  c.start = 0.01f;
  REQUIRE(s.start(c).ok);
  const Trace tr = run(s, 60000);
  REQUIRE(s.session.running());
  CHECK(settled_within(tr, tr.p.size() * 3 / 4, 10.0f, 0.03f));  // 10 W on 10 ohm: 10.0 V, 1.0 A
  CHECK(std::strstr(s.session.status().text, "Holding 10") != nullptr);
}

TEST(constant_power_sends_nothing_while_the_supply_is_not_seen) {
  // Found by Codex: the readings vanished during the marker commit wait, and the first command
  // (setpoints and output on) still went out. It now waits for a healthy link and valid readings.
  Station s;
  s.sim.internal_load().set_ohms(10.0f);
  s.commit_delay_ms = 1500;
  REQUIRE(s.start(cfg(10, 20, 2)).ok);
  s.dead = true;
  s.loop_for(4000);
  CHECK_EQ(s.setpoint_requests, 0);  // nothing was even queued while the supply was not seen
  CHECK(!s.output());
}


TEST(constant_power_uses_a_reading_far_above_the_target_at_once) {
  for (const bool ai : {false, true}) {
    Regulator g;
    RegulatorConfig c = cfg(10, 20, 2, ai);
    c.start = ai ? 0.5f : 5.0f;
    g.start(0, c, caps60());
    AutoReading r;
    r.link_ok = r.new_status = r.settled = true;
    r.output_on = true;
    r.v = 1.0f;
    r.i = 0.5f;
    int64_t t = 0;
    const auto at = [&](int64_t ms, float w) {
      t += ms;
      r.now_ms = t;
      r.v = w / 0.5f;
      const float before = g.value();
      g.tick(r, true);
      return g.value() < before;
    };
    at(108, 1.0f);  // the first command: output on
    at(600, 10.0f);  // used: holding
    CHECK(!at(108, 10.0f));
    CHECK(!at(600, 10.0f));
    CHECK(at(108, 15.0f));   // the load changed: down with the very next reading
    CHECK(!at(108, 15.0f));  // our own step needs its time to show
    CHECK(at(500, 15.0f));
  }
}
