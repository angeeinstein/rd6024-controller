// The charge engine: pre-check refusals, full simulated charges against the battery model (1 s
// ticks through the simulated RD6024's registers), every abort condition, the smart parts
// (internal resistance, state of charge, "finish by", storage) and resume after a reboot.
#include <cmath>
#include <cstring>

#include "charge_bench.h"
#include "testing.h"

using namespace rdc;
using bench::battery;
using bench::Bench;
using bench::profile;

namespace {

Measurement rest(float v, std::optional<float> temp = std::nullopt) {
  Measurement m;
  m.link_ok = true;
  m.v = v;
  m.i = 0.0f;
  m.output_on = false;
  m.mode = OutputMode::cv;
  m.temp_c = temp;
  return m;
}

Measurement on(float v, float i, OutputMode mode = OutputMode::cc, std::optional<float> temp = std::nullopt) {
  Measurement m;
  m.link_ok = true;
  m.v = v;
  m.i = i;
  m.output_on = true;
  m.mode = mode;
  m.temp_c = temp;
  return m;
}

bool contains(const char* text, const char* fragment) {
  const bool ok = std::strstr(text, fragment) != nullptr;
  if (!ok) std::printf("  text was: %s\n", text);
  return ok;
}

bool note_contains(const CheckResult& r, const char* fragment) {
  for (size_t k = 0; k < r.note_count; ++k)
    if (std::strstr(r.notes[k].data(), fragment) != nullptr) return true;
  std::printf("  notes were:\n");
  for (size_t k = 0; k < r.note_count; ++k) std::printf("   - %s\n", r.notes[k].data());
  return false;
}

// A charge driven by hand-made measurements: 4S 10 Ah NMC with a BMS on the output terminal,
// no IR steps (they would change the current behind the test's back).
struct Syn {
  Charger ch;
  Profile p = profile("li-ion-nmc-4v20");
  Battery b = battery("li-ion-nmc-4v20", 4, 10.0f, true, false);
  ChargeOptions o;
  int64_t t = 0;
  CheckResult r;
  ChargeCommand c;

  explicit Syn(bool probe = false, Terminal terminal = Terminal::output) {
    b.temp_probe = probe;
    o.terminal = terminal;
    o.ir_interval_ms = -1;
  }
  bool start(float v = 14.8f, float temp = 25.0f) {
    r = ch.start(t, b, p, o, rest(v, b.temp_probe ? std::optional<float>(temp) : std::nullopt));
    return r.ok;
  }
  ChargeCommand& tick(const Measurement& m, int64_t dt = 1000) {
    t += dt;
    c = ch.tick(t, m);
    return c;
  }
  // Start and get into CC at 5 A.
  bool into_cc(float temp = 25.0f) {
    if (!start(14.8f, temp)) return false;
    tick(on(15.5f, 5.0f, OutputMode::cc, b.temp_probe ? std::optional<float>(temp) : std::nullopt));
    return ch.phase() == ChargePhase::cc;
  }
};

bool aborted_with(const ChargeCommand& c, AbortReason reason) {
  const bool ok = c.outcome == ChargeOutcome::aborted && c.abort == reason && c.setpoints.on == false &&
                  c.setpoints_changed && c.status[0] != '\0';
  if (!ok)
    std::printf("  outcome %d, abort %s, on %d: %s\n", static_cast<int>(c.outcome), abort_reason_name(c.abort),
                c.setpoints.on.value_or(true), c.status);
  return ok;
}

}  // namespace

// ------------------------------------------------------------------------------------------
// Pre-check
// ------------------------------------------------------------------------------------------

TEST(precheck_refuses_a_wrong_cell_count_and_names_the_plausible_ones) {
  Charger ch;
  const Profile li = profile("li-ion-nmc-4v20");
  const Battery b = battery("li-ion-nmc-4v20", 4, 10.0f, true, false);
  ChargeOptions o;
  CheckResult r = ch.precheck(0, b, li, o, rest(11.2f));
  CHECK(r.ok);
  r = ch.precheck(0, b, li, o, rest(7.4f));
  CHECK(!r.ok);
  CHECK(contains(r.message, "7.4 V is too low for 4 cells of NMC"));
  CHECK(contains(r.message, "It fits 2 to 3 cells."));
  CHECK_EQ(r.plausible.min, 2);
  CHECK_EQ(r.plausible.max, 3);
  r = ch.precheck(0, b, li, o, rest(16.9f));
  CHECK(!r.ok);
  CHECK(contains(r.message, "16.9 V is too high for 4 cells of NMC (at most 16.80 V at rest"));
  CHECK(contains(r.message, "It fits 5 to 8 cells."));
  CHECK(!ch.active());
}

TEST(precheck_refuses_batteries_above_60_volts) {
  Charger ch;
  const Battery b = battery("li-ion-nmc-4v20", 15, 10.0f, true, false);
  const CheckResult r = ch.precheck(0, b, profile("li-ion-nmc-4v20"), ChargeOptions{}, rest(55.5f));
  CHECK(!r.ok);
  CHECK(contains(r.message, "This battery can reach 63.00 V (15 cells of NMC), above the 60.0 V the supply allows."));
  // Lead: 24 cells x 2.51 V (cold compensation) = 60.24 V is above 60 V, too.
  const Battery lead = battery("lead-agm", 24, 20.0f, false, false);
  CHECK(!ch.precheck(0, lead, profile("lead-agm"), ChargeOptions{}, rest(50.0f)).ok);
}

TEST(precheck_refuses_multi_cell_lithium_without_bms) {
  Charger ch;
  Battery b = battery("li-ion-nmc-4v20", 4, 10.0f, false, false);
  CheckResult r = ch.precheck(0, b, profile("li-ion-nmc-4v20"), ChargeOptions{}, rest(14.8f));
  CHECK(!r.ok);
  CHECK(contains(r.message, "needs a BMS or a balancing circuit: this firmware cannot see single cells"));
  b.cells = 1;
  CHECK(ch.precheck(0, b, profile("li-ion-nmc-4v20"), ChargeOptions{}, rest(3.7f)).ok);
  // Supercapacitor strings need balancing, too.
  Battery cap = battery("supercap-edlc", 6, 0.075f, false, false);
  CHECK(!ch.precheck(0, cap, profile("supercap-edlc"), ChargeOptions{}, rest(1.0f)).ok);
}

TEST(precheck_nickel_fast_charge_needs_the_probe) {
  Charger ch;
  const Profile ni = profile("nimh");
  Battery b = battery("nimh", 8, 2.0f, false, false);
  ChargeOptions o;
  o.current_a = 1.0f;  // 0.5C asked for explicitly: refused
  CheckResult r = ch.precheck(0, b, ni, o, rest(10.2f));
  CHECK(!r.ok);
  CHECK(contains(r.message, "faster than C/10 (0.20 A) needs the temperature probe"));
  o.current_a.reset();  // the default: limited to C/10 with a note
  r = ch.precheck(0, b, ni, o, rest(10.2f));
  CHECK(r.ok);
  CHECK_NEAR(r.i_charge_a, 0.2, 1e-6);
  CHECK(note_contains(r, "No temperature probe"));
  b.temp_probe = true;
  r = ch.precheck(0, b, ni, o, rest(10.2f, 22.0f));
  CHECK(r.ok);
  CHECK_NEAR(r.i_charge_a, 1.0, 1e-6);
}

TEST(precheck_other_refusals) {
  Charger ch;
  const Profile li = profile("li-ion-nmc-4v20");
  Battery b = battery("li-ion-nmc-4v20", 1, 2.5f, false, true);
  ChargeOptions o;
  // deep-discharged below the floor
  CHECK(contains(ch.precheck(0, b, li, o, rest(1.8f, 20.0f)).message, "deep-discharged cells are not charged"));
  // too warm, too cold, probe without a reading
  CHECK(contains(ch.precheck(0, b, li, o, rest(3.7f, 50.0f)).message, "this profile charges only from 0.0 to 45.0 °C"));
  CHECK(!ch.precheck(0, b, li, o, rest(3.7f, -3.0f)).ok);
  CHECK(contains(ch.precheck(0, b, li, o, rest(3.7f)).message, "reports no probe temperature"));
  b.temp_probe = false;
  // output on, no voltage
  Measurement m = rest(3.7f);
  m.output_on = true;
  CHECK(contains(ch.precheck(0, b, li, o, m).message, "The output is on"));
  m = rest(3.7f);
  m.v.reset();
  CHECK(contains(ch.precheck(0, b, li, o, m).message, "No battery voltage was measured"));
  m = rest(3.7f);
  m.link_ok = false;
  CHECK(!ch.precheck(0, b, li, o, m).ok);
  // a current above what the profile allows (1C of 2.5 Ah)
  o.current_a = 3.0f;
  CHECK(contains(ch.precheck(0, b, li, o, rest(3.7f)).message, "above what the profile and the battery allow (2.50 A)"));
  o.current_a = 2.0f;
  b.max_charge_a = 1.5f;  // the battery's own limit
  CHECK(!ch.precheck(0, b, li, o, rest(3.7f)).ok);
  o.current_a.reset();
  CHECK_NEAR(ch.precheck(0, b, li, o, rest(3.7f)).i_charge_a, 1.25, 1e-6);
  // equalize on a profile that does not allow it
  o.equalize = true;
  CHECK(contains(ch.precheck(0, battery("lead-agm", 6, 20, false, false), profile("lead-agm"), o, rest(12.4f)).message,
                 "does not allow equalizing"));
  o.equalize = false;
  // an invalid profile
  Profile bad = li;
  bad.cccv.v_cell = 4.5f;
  CHECK(contains(ch.precheck(0, b, bad, o, rest(3.7f)).message, "is not valid: cccv.v_cell"));
  // a battery too small for the supply's current measurement
  Battery tiny = battery("li-ion-nmc-4v20", 1, 0.4f, false, false);
  CHECK(contains(ch.precheck(0, tiny, li, o, rest(3.7f)).message, "too small for this supply"));
  // the power budget lowers the current, with a note
  o.supply.p_available = 50.0f;
  const CheckResult r = ch.precheck(0, battery("li-ion-nmc-4v20", 4, 10, true, false), li, o, rest(14.8f));
  CHECK(r.ok);
  CHECK_NEAR(r.i_charge_a, 2.97, 1e-6);  // 50 W / 16.8 V, rounded down to 10 mA
  CHECK(note_contains(r, "The input power (50.0 W) limits the charge current to 2.97 A."));
}

TEST(precheck_estimates_the_state_of_charge) {
  const Profile li = profile("li-ion-nmc-4v20");
  Bench b(li, battery("li-ion-nmc-4v20", 4, 10.0f, true, false), 0.4f);
  const CheckResult r = b.ch.precheck(0, b.bat, li, b.opt, b.read());
  REQUIRE(r.ok);
  REQUIRE(r.soc.has_value());
  CHECK_NEAR(*r.soc, 0.4, 0.02);
  CHECK(contains(r.message, "State of charge about 40 %."));
}

// ------------------------------------------------------------------------------------------
// Full simulated charges
// ------------------------------------------------------------------------------------------

TEST(li_ion_charge_cc_cv_done_at_the_end_current) {
  const Profile li = profile("li-ion-nmc-4v20");
  Bench b(li, battery("li-ion-nmc-4v20", 4, 10.0f, true, false), 0.2f);
  const CheckResult r = b.start();
  REQUIRE(r.ok);
  CHECK_NEAR(r.i_charge_a, 5.0, 1e-6);
  CHECK_NEAR(r.v_final_v, 16.8, 1e-5);
  CHECK_NEAR(r.term_a, 0.5, 1e-6);
  CHECK(!r.term_raised);
  float last_i = 0;
  b.run_until(6 * 3600, [&] {
    last_i = b.ch.status().phase == ChargePhase::cv ? b.model.current() : last_i;
    return false;
  });
  CHECK(b.ch.outcome() == ChargeOutcome::done);
  CHECK(b.ch.status().done == DoneReason::current);
  CHECK(b.saw(ChargePhase::check));
  CHECK(b.saw(ChargePhase::cc));
  CHECK(b.saw(ChargePhase::cv));
  CHECK(last_i < 0.5f + 0.06f);
  CHECK(last_i > 0.3f);
  CHECK(b.max_v_set <= 16.8f + 1e-4f);  // never above the final voltage
  CHECK(b.model.soc() > 0.95f);
  CHECK_NEAR(b.ch.status().ah, b.model.ah_in(), 0.02 * b.model.ah_in() + 0.02);
  CHECK(b.ch.status().wh > 14.0f * b.ch.status().ah);
  CHECK(b.ch.status().ir_count >= 1);
  CHECK_EQ(b.sim.reg(reg::kOutput), 0);  // the output is off at the end
  CHECK(b.event_contains("Phase: constant voltage."));
  CHECK(b.event_contains("Charged: the current fell below 0.50 A at 16.80 V."));
  CHECK_NEAR(*b.ch.status().soc, 1.0, 1e-6);
}

TEST(lifepo4_charge_done) {
  const Profile lfp = profile("lifepo4-3v60");
  Bench b(lfp, battery("lifepo4-3v60", 4, 20.0f, true, false), 0.3f);
  REQUIRE(b.start().ok);
  b.run(8 * 3600);
  CHECK(b.ch.outcome() == ChargeOutcome::done);
  CHECK(b.ch.status().done == DoneReason::current);
  CHECK(b.max_v_set <= 14.4f + 1e-4f);
  CHECK(b.model.soc() > 0.9f);
}

TEST(agm_bulk_absorption_float_with_temperature_compensation) {
  const Profile agm = profile("lead-agm");
  Bench b(agm, battery("lead-agm", 6, 20.0f, false, true), 0.5f, 30.0f);
  const CheckResult r = b.start();
  REQUIRE(r.ok);
  CHECK_NEAR(r.i_charge_a, 5.0, 1e-6);
  // Battery terminal, float follows: no supply cut-off current; cut-off temperature 50 °C.
  CHECK(!b.last.backstop.cutoff_current_a.has_value());
  CHECK_NEAR(*b.last.backstop.cutoff_temp_c, 50.0, 1e-6);
  CHECK(b.last.backstop.ovp_v >= 15.6f);
  CHECK(b.last.backstop.max_power_w >= 5.0f * 15.06f);
  float absorption_v = 0, float_v = 0, absorption_temp = 0, float_temp = 0;
  b.run_until(12 * 3600, [&] {
    if (b.ch.phase() == ChargePhase::cv && absorption_v == 0) {
      absorption_v = b.last.setpoints.v_set.value_or(0);
      absorption_temp = *b.ch.status().temp_c;
    }
    if (b.ch.phase() == ChargePhase::float_charge) {
      float_v = b.last.setpoints.v_set.value_or(0);
      float_temp = *b.ch.status().temp_c;
    }
    return b.ch.phase() == ChargePhase::float_charge && b.ch.status().phase_ms > 600000;
  });
  CHECK(b.saw(ChargePhase::cc));
  CHECK(b.saw(ChargePhase::cv));
  CHECK(b.ch.active());
  CHECK(b.ch.phase() == ChargePhase::float_charge);
  CHECK(b.ch.status().charged);
  // 6 x (2.45 - 0.003 x (T - 20)): 14.52 V at 30 °C; the battery warms a little while charging.
  CHECK(absorption_temp >= 30.0f && absorption_temp <= 34.0f);
  CHECK_NEAR(absorption_v, 6.0f * (2.45f - 0.003f * (absorption_temp - 20.0f)), 0.011);
  // 6 x (2.275 - 0.003 x (T - 20)): 13.47 V at 30 °C
  CHECK_NEAR(float_v, 6.0f * (2.275f - 0.003f * (float_temp - 20.0f)), 0.011);
  CHECK(contains(b.last.status, "Charged. Holding the float voltage of 13.4"));
  CHECK(b.event_contains("Phase: absorption."));
  CHECK(b.event_contains("Charged: absorption ended by the current."));
  const ChargeCommand s = b.ch.stop(b.now);
  CHECK(aborted_with(s, AbortReason::stop));
}

TEST(agm_cold_battery_gets_a_higher_voltage) {
  const Profile agm = profile("lead-agm");
  Bench b(agm, battery("lead-agm", 6, 20.0f, false, true), 0.5f, 10.0f);
  REQUIRE(b.start().ok);
  b.step();
  b.step();
  // 6 x (2.45 + 0.003 x 10) = 14.88 V
  CHECK_NEAR(b.last.setpoints.v_set.value_or(0), 14.88, 1e-3);
  // without the probe: no compensation (20 °C values), and a note says so
  Bench c(agm, battery("lead-agm", 6, 20.0f, false, false), 0.5f, 10.0f);
  const CheckResult r = c.start();
  CHECK(note_contains(r, "not temperature-compensated"));
  c.step();
  CHECK_NEAR(c.last.setpoints.v_set.value_or(0), 14.7, 1e-3);
}

TEST(lead_without_maintain_ends_as_done) {
  const Profile agm = profile("lead-agm");
  Bench b(agm, battery("lead-agm", 6, 20.0f, false, false), 0.7f);
  b.opt.maintain = false;
  REQUIRE(b.start().ok);
  CHECK(b.last.backstop.cutoff_current_a.has_value());  // the supply may end it by itself
  b.run(12 * 3600);
  CHECK(b.ch.outcome() == ChargeOutcome::done);
  CHECK(b.ch.status().done == DoneReason::current);
}

TEST(nimh_fast_charge_ends_by_minus_dv_or_dtdt_then_top_off) {
  const Profile ni = profile("nimh");
  Bench b(ni, battery("nimh", 8, 2.0f, false, true), 0.3f);
  b.opt.current_a = 2.0f;  // 1C, with the probe
  const CheckResult r = b.start();
  REQUIRE(r.ok);
  float max_temp = 0;
  b.run_until(3 * 3600, [&] {
    max_temp = std::fmax(max_temp, b.model.temp_c());
    return false;
  });
  CHECK(b.ch.outcome() == ChargeOutcome::done);
  const DoneReason d = b.ch.status().done;
  CHECK(d == DoneReason::minus_dv || d == DoneReason::dtdt || d == DoneReason::zero_dv);
  CHECK(b.saw(ChargePhase::top_off));
  CHECK(b.model.soc() > 0.9f);
  CHECK(max_temp < 50.0f);
  CHECK(b.max_v_set <= 12.8f + 1e-4f);  // the voltage cap
  CHECK(b.event_contains("Top-off charge follows."));
}

TEST(nimh_dtdt_ends_the_charge_when_minus_dv_is_too_small_to_see) {
  Profile ni = profile("nimh");
  ni.nickel.plateau_v.reset();  // only dT/dt left
  Bench b(ni, battery("nimh", 4, 2.0f, false, true), 0.3f);
  b.opt.current_a = 2.0f;
  const CheckResult r = b.start();
  REQUIRE(r.ok);
  CHECK(note_contains(r, "is below what the supply resolves"));  // 4 x 4 mV = 16 mV < 2 x 10 mV
  b.run(3 * 3600);
  CHECK(b.ch.outcome() == ChargeOutcome::done);
  CHECK(b.ch.status().done == DoneReason::dtdt);
}

TEST(nimh_slow_charge_without_probe_ends_by_the_timer) {
  Profile ni = profile("nimh");
  ni.nickel.plateau_v.reset();
  Bench b(ni, battery("nimh", 4, 2.0f, false, false), 0.2f);
  const CheckResult r = b.start();
  REQUIRE(r.ok);
  CHECK_NEAR(r.i_charge_a, 0.2, 1e-6);
  b.run(20 * 3600);
  CHECK(b.ch.outcome() == ChargeOutcome::done);
  CHECK(b.ch.status().done == DoneReason::timer);
  // 1.5 / 0.1C = 15 h
  CHECK_NEAR(static_cast<double>(b.ch.status().elapsed_ms), 15.0 * 3600000.0, 5000.0);
  CHECK_NEAR(b.ch.status().ah, 3.0, 0.05);
}

TEST(supercap_charges_from_zero_volts) {
  const Profile cap = profile("supercap-edlc");
  Bench b(cap, battery("supercap-edlc", 1, 0.075f, false, false), 0.0f);
  const CheckResult r = b.start();
  REQUIRE(r.ok);
  CHECK_NEAR(r.i_charge_a, 0.9, 1e-6);
  CHECK(r.term_raised);
  b.run(3600);
  CHECK(b.ch.outcome() == ChargeOutcome::done);
  CHECK(b.ch.status().done == DoneReason::current_floor);
  CHECK(b.model.soc() > 0.97f);
  CHECK(b.max_v_set <= 2.7f + 1e-4f);
  CHECK(b.ch.status().elapsed_ms < 15 * 60 * 1000);
}

TEST(stage_list_runs_every_stage) {
  Profile p = profile("li-ion-nmc-4v20");
  copy_text(p.id, sizeof p.id, "test-stages");
  p.family = ChemFamily::custom;
  p.method = ChargeMethod::stages;
  Stage& a = p.stages.list[0];
  copy_text(a.name, sizeof a.name, "bulk");
  a.kind = StageKind::cc;
  a.v_cell = 4.2f;
  a.c = 0.5f;
  a.end_v = 4.0f;
  Stage& s2 = p.stages.list[1];
  copy_text(s2.name, sizeof s2.name, "absorb");
  s2.kind = StageKind::cccv;
  s2.v_cell = 4.1f;
  s2.a = 2.0f;
  s2.end_below_c = 0.05f;
  s2.end_time_s = 4 * 3600;
  p.stages.count = 2;
  Bench b(p, battery("test-stages", 3, 10.0f, false, false), 0.2f);
  const CheckResult r = b.start();
  REQUIRE(r.ok);
  CHECK(r.first_phase == ChargePhase::stage);
  float stage1_i = 0, stage2_i = 0;
  b.run_until(8 * 3600, [&] {
    if (b.ch.status().stage_index == 0) stage1_i = std::fmax(stage1_i, b.last.setpoints.i_set.value_or(0));
    if (b.ch.status().stage_index == 1) stage2_i = std::fmax(stage2_i, b.last.setpoints.i_set.value_or(0));
    return false;
  });
  CHECK(b.ch.outcome() == ChargeOutcome::done);
  CHECK(b.ch.status().done == DoneReason::stages);
  CHECK_NEAR(stage1_i, 5.0, 1e-6);
  CHECK_NEAR(stage2_i, 2.0, 1e-6);
  CHECK(b.event_contains("Stage 2 of 2 (absorb) started."));
  CHECK(b.max_v_set <= 12.6f + 1e-4f);
}

// ------------------------------------------------------------------------------------------
// The end current and the supply's measurement floor
// ------------------------------------------------------------------------------------------

TEST(end_current_below_the_floor_is_raised_with_a_timer) {
  const Profile li = profile("li-ion-nmc-4v20");
  Bench b(li, battery("li-ion-nmc-4v20", 1, 2.0f, false, false), 0.5f);
  const CheckResult r = b.start();
  REQUIRE(r.ok);
  CHECK(r.term_raised);
  CHECK_NEAR(r.term_a, 0.15, 1e-6);
  CHECK(note_contains(r, "cannot measure the profile's end current of 0.1 A reliably; the charge ends below 0.15 A"));
  CHECK(note_contains(r, "Small battery"));
  // Battery terminal: the supply's own cut-off is half the profile's end current.
  CHECK_NEAR(*b.last.backstop.cutoff_current_a, 0.05, 1e-6);
  b.run(5 * 3600);
  CHECK(b.ch.outcome() == ChargeOutcome::done);
  CHECK(b.ch.status().done == DoneReason::current_floor);
  CHECK(b.ch.status().term_raised);
  CHECK(b.event_contains("(estimated time to reach 0.1 A, which the supply cannot measure)"));
  // The model's current at the end is near the profile's 0.10 A.
  CHECK(b.model.current() < 0.15f);
}

TEST(current_plateau_ends_a_raised_end_current) {
  const Profile li = profile("li-ion-nmc-4v20");
  const Battery bat = battery("li-ion-nmc-4v20", 1, 2.0f, false, false);
  BatteryModelParams mp = BatteryModelParams::for_profile(li, 1, 2.0f, 0.5f);
  mp.load_a = 0.2f;  // a device stays connected: the current never falls below 0.2 A
  Bench b(li, bat, mp);
  b.opt.floor_extra_max_ms = 60 * 60 * 1000;
  REQUIRE(b.start().ok);
  b.run(6 * 3600);
  CHECK(b.ch.outcome() == ChargeOutcome::done);
  CHECK(b.ch.status().done == DoneReason::current_plateau);
  CHECK(contains(b.last.status, "the current stopped falling at 0.2"));
}

// ------------------------------------------------------------------------------------------
// Abort conditions, each on its own
// ------------------------------------------------------------------------------------------

TEST(abort_over_voltage) {
  Syn s;
  REQUIRE(s.into_cc());
  CHECK(aborted_with(s.tick(on(17.2f, 5.0f)), AbortReason::over_voltage));
  CHECK(contains(s.c.status, "above the limit of 17.08 V (4.25 V per cell)"));
}

TEST(abort_over_current) {
  Syn s;
  REQUIRE(s.into_cc());
  s.tick(on(15.5f, 5.5f));  // within 10 % + accuracy
  CHECK(s.ch.active());
  CHECK(aborted_with(s.tick(on(15.5f, 6.0f)), AbortReason::over_current));
}

TEST(abort_over_and_under_temperature) {
  Syn hot(true);
  REQUIRE(hot.into_cc());
  hot.tick(on(15.5f, 5.0f, OutputMode::cc, 45.0f));
  CHECK(hot.ch.active());
  CHECK(aborted_with(hot.tick(on(15.5f, 5.0f, OutputMode::cc, 46.0f)), AbortReason::over_temperature));
  Syn cold(true);
  REQUIRE(cold.into_cc(5.0f));
  CHECK(aborted_with(cold.tick(on(15.5f, 5.0f, OutputMode::cc, -1.0f)), AbortReason::under_temperature));
}

TEST(abort_temperature_rise) {
  Syn s(true);
  REQUIRE(s.into_cc(20.0f));
  // 2.5 °C per minute (limit 2.0): the 5-minute window sees it after about 6 minutes.
  for (int k = 0; k < 12 * 60 && s.ch.active(); ++k) {
    const float temp = 20.0f + 2.5f * static_cast<float>(s.t) / 60000.0f;
    s.tick(on(15.5f, 5.0f, OutputMode::cc, temp));
  }
  CHECK(aborted_with(s.c, AbortReason::temperature_rise));
  CHECK(s.t < 8 * 60000);
}

TEST(abort_max_time) {
  Syn s;
  s.p.limits.max_time_s = 120;
  s.p.limits.timer_factor.reset();
  REQUIRE(s.into_cc());
  for (int k = 0; k < 200 && s.ch.active(); ++k) s.tick(on(15.5f, 5.0f));
  CHECK(aborted_with(s.c, AbortReason::max_time));
  CHECK_EQ(s.t, 120000);
}

TEST(abort_max_ah) {
  Syn s;
  s.p.limits.max_ah_factor = 1.0f;
  REQUIRE(s.into_cc());
  for (int k = 0; k < 3 * 3600 && s.ch.active(); ++k) s.tick(on(15.5f, 5.0f));
  CHECK(aborted_with(s.c, AbortReason::max_ah));
  CHECK_NEAR(static_cast<double>(s.t), 7200000.0, 3000.0);  // 10 Ah at 5 A
}

TEST(abort_battery_removed_in_cc_and_in_cv) {
  Syn s;
  REQUIRE(s.into_cc());
  s.tick(on(15.5f, 5.0f));
  s.tick(on(15.5f, 5.0f));
  s.tick(on(15.5f, 5.0f));
  CHECK(aborted_with(s.tick(on(16.8f, 0.0f, OutputMode::cv)), AbortReason::battery_removed));

  Syn c;
  REQUIRE(c.into_cc());
  for (int k = 0; k < 6; ++k) c.tick(on(16.8f, 4.0f, OutputMode::cv));
  REQUIRE(c.ch.phase() == ChargePhase::cv);
  c.tick(on(16.8f, 3.9f, OutputMode::cv));
  CHECK(aborted_with(c.tick(on(16.8f, 0.0f, OutputMode::cv)), AbortReason::battery_removed));

  // With the simulator and the model: the battery is unplugged during CC.
  const Profile li = profile("li-ion-nmc-4v20");
  Bench b(li, battery("li-ion-nmc-4v20", 4, 10.0f, true, false), 0.3f);
  REQUIRE(b.start().ok);
  b.run(120);
  b.model.set_connected(false);
  b.run(10);
  CHECK(aborted_with(b.last, AbortReason::battery_removed));
}

TEST(abort_when_measurements_are_missing) {
  Syn s;
  REQUIRE(s.into_cc());
  Measurement m = on(15.5f, 5.0f);
  m.link_ok = false;
  for (int k = 0; k < 9; ++k) s.tick(m);
  CHECK(s.ch.active());  // held, not decided
  CHECK(contains(s.c.status, "Waiting for measurements"));
  CHECK(s.c.setpoints.on == true);
  s.tick(m);
  CHECK(s.ch.active());
  CHECK(aborted_with(s.tick(m), AbortReason::link_lost));
  // A missing current is missing data too, not 0.
  Syn t;
  REQUIRE(t.into_cc());
  Measurement n = on(15.5f, 5.0f);
  n.i.reset();
  for (int k = 0; k < 11; ++k) t.tick(n);
  CHECK(aborted_with(t.c, AbortReason::link_lost));
  CHECK_NEAR(t.ch.status().ah, 5.0 / 3600.0 * 0.0, 1e-3);  // nothing counted for the gap
}

TEST(abort_probe_lost) {
  Syn s(true);
  REQUIRE(s.into_cc());
  for (int k = 0; k < 11; ++k) s.tick(on(15.5f, 5.0f));  // no temperature
  CHECK(aborted_with(s.c, AbortReason::probe_lost));
}

TEST(abort_front_panel_and_protection) {
  Syn s;
  REQUIRE(s.into_cc());
  Measurement m = on(15.5f, 5.0f);
  m.front_panel_change = true;
  CHECK(aborted_with(s.tick(m), AbortReason::front_panel));
  Syn p;
  REQUIRE(p.into_cc());
  m = on(15.5f, 5.0f);
  m.protection_tripped = true;
  CHECK(aborted_with(p.tick(m), AbortReason::protection));
}

TEST(abort_output_off_without_command) {
  Syn s;
  REQUIRE(s.into_cc());
  Measurement m = on(15.0f, 0.0f);
  m.output_on = false;
  CHECK(aborted_with(s.tick(m), AbortReason::output_off));
  // The output never comes on.
  Syn n;
  REQUIRE(n.start());
  Measurement off = rest(14.8f);
  for (int k = 0; k < 4; ++k) n.tick(off);
  CHECK(n.ch.active());
  CHECK(n.ch.phase() == ChargePhase::check);
  CHECK(aborted_with(n.tick(off), AbortReason::output_off));
}

TEST(supply_cutoff_at_the_end_is_done_not_an_abort) {
  Syn s(false, Terminal::battery);
  REQUIRE(s.into_cc());
  CHECK_NEAR(*s.c.backstop.cutoff_current_a, 0.25, 1e-6);  // half of 0.5 A
  for (int k = 0; k < 120; ++k) s.tick(on(16.0f, 5.0f));  // 0.17 Ah: a real charge went in
  for (int k = 0; k < 6; ++k) s.tick(on(16.8f, 4.0f, OutputMode::cv));
  REQUIRE(s.ch.phase() == ChargePhase::cv);
  for (int k = 0; k < 20; ++k) s.tick(on(16.8f, 0.5f, OutputMode::cv));
  Measurement m = rest(16.6f);
  s.tick(m);
  CHECK(s.c.outcome == ChargeOutcome::done);
  CHECK(s.c.done == DoneReason::supply_cutoff);
}

TEST(abort_precharge_timeout) {
  Syn s;
  s.b.cells = 1;
  s.b.has_bms = false;
  s.b.capacity_ah = 2.0f;
  s.r = s.ch.start(0, s.b, s.p, s.o, rest(2.6f));
  REQUIRE(s.r.ok);
  CHECK(s.r.first_phase == ChargePhase::precharge);
  CHECK(note_contains(s.r, "precharge at 0.20 A"));
  for (int k = 0; k < 2000 && s.ch.active(); ++k) s.tick(on(2.65f, 0.2f));
  CHECK(aborted_with(s.c, AbortReason::precharge_timeout));
  CHECK_EQ(s.t, 1801000);
}

TEST(stop_always_works) {
  Syn s;
  REQUIRE(s.into_cc());
  CHECK(aborted_with(s.ch.stop(s.t), AbortReason::stop));
  CHECK(!s.ch.active());
  // After the end, ticks keep the output off.
  CHECK(s.ch.tick(s.t + 1000, on(15.5f, 0.0f)).setpoints.on == false);
  // STOP on an idle charger still says "output off".
  Charger idle;
  CHECK(idle.stop(0).setpoints.on == false);
  // The firmware aborts, e.g. when the guard refused a setpoint.
  Syn g;
  REQUIRE(g.into_cc());
  CHECK(aborted_with(g.ch.abort(g.t, AbortReason::external, "The guard refused 16.8 V."), AbortReason::external));
  CHECK(contains(g.ch.status().text, "The guard refused 16.8 V."));
}

TEST(precharge_then_normal_charge) {
  const Profile li = profile("li-ion-nmc-4v20");
  BatteryModelParams mp = BatteryModelParams::for_profile(li, 1, 2.0f, 0.0f);
  mp.ocv.points[0].v = 2.7f;  // a deeply discharged cell rests at 2.7 V
  Bench b(li, battery("li-ion-nmc-4v20", 1, 2.0f, false, false), mp);
  const CheckResult r = b.start();
  REQUIRE(r.ok);
  CHECK(r.first_phase == ChargePhase::precharge);
  b.run_until(3600, [&] { return b.ch.phase() == ChargePhase::cc; });
  CHECK(b.saw(ChargePhase::precharge));
  CHECK(b.ch.phase() == ChargePhase::cc);
  CHECK_NEAR(b.last.setpoints.i_set.value_or(0), 1.0, 1e-6);
}

// ------------------------------------------------------------------------------------------
// Smart parts
// ------------------------------------------------------------------------------------------

TEST(internal_resistance_within_15_percent_of_the_model) {
  const Profile li = profile("li-ion-nmc-4v20");
  Bench b(li, battery("li-ion-nmc-4v20", 10, 5.0f, true, false), 0.3f);
  b.opt.current_a = 5.0f;
  b.opt.ir_interval_ms = 5 * 60 * 1000;
  REQUIRE(b.start().ok);
  b.run_until(3600, [&] { return b.ch.status().ir_count >= 3; });
  REQUIRE(b.ch.status().ir_ohm.has_value());
  const float r0 = b.model.params().r0_ohm;
  CHECK_NEAR(*b.ch.status().ir_ohm, r0, 0.15 * r0);
  CHECK(*b.ch.status().ir_uncertainty_ohm < 0.15f * r0);
  CHECK(b.ch.status().ir_count >= 3);
  CHECK(b.event_contains("Internal resistance"));
  CHECK(b.ch.active());  // the step did not upset anything
}

TEST(state_of_charge_and_time_remaining_follow_the_charge) {
  const Profile li = profile("li-ion-nmc-4v20");
  Bench b(li, battery("li-ion-nmc-4v20", 4, 10.0f, true, false), 0.3f);
  REQUIRE(b.start().ok);
  b.run(3600);
  REQUIRE(b.ch.status().soc.has_value());
  CHECK_NEAR(*b.ch.status().soc, b.model.soc(), 0.05);
  REQUIRE(b.ch.status().remaining_ms.has_value());
  // Left: about 0.2 x 10 Ah / 5 A x 1.15 = 28 min
  CHECK(*b.ch.status().remaining_ms > 10 * 60000);
  CHECK(*b.ch.status().remaining_ms < 60 * 60000);
}

TEST(finish_by_chooses_the_current) {
  const Profile li = profile("li-ion-nmc-4v20");
  Bench b(li, battery("li-ion-nmc-4v20", 4, 10.0f, true, false), 0.2f);
  b.opt.finish_by_ms = b.now + 4 * 3600 * 1000;
  const CheckResult r = b.ch.precheck(b.now, b.bat, li, b.opt, b.read());
  REQUIRE(r.ok);
  REQUIRE(r.soc.has_value());
  const float want = (1.0f - *r.soc) * 10.0f / 0.99f * 1.25f / 4.0f;
  CHECK_NEAR(r.i_charge_a, std::floor(want * 100.0f + 1e-3f) / 100.0f, 1e-4);
  CHECK(note_contains(r, "To finish by then, the charge runs at"));
  // Too soon for the profile's maximum (1C = 10 A): it charges at 10 A and says it will be late.
  b.opt.finish_by_ms = b.now + 40 * 60 * 1000;
  const CheckResult late = b.ch.precheck(b.now, b.bat, li, b.opt, b.read());
  CHECK_NEAR(late.i_charge_a, 10.0, 1e-6);
  CHECK(note_contains(late, "cannot be charged by then"));
  b.opt.finish_by_ms = b.now + 5 * 60 * 1000;
  CHECK(contains(b.ch.precheck(b.now, b.bat, li, b.opt, b.read()).message, "less than 10 min away"));
  // A full charge then ends within the time.
  b.opt.finish_by_ms = b.now + 4 * 3600 * 1000;
  REQUIRE(b.start().ok);
  b.run(5 * 3600);
  CHECK(b.ch.outcome() == ChargeOutcome::done);
  CHECK(b.ch.status().elapsed_ms <= 4 * 3600 * 1000);
}

TEST(storage_mode_charges_only_to_the_storage_voltage) {
  const Profile li = profile("li-ion-nmc-4v20");
  Bench b(li, battery("li-ion-nmc-4v20", 4, 10.0f, true, false), 0.2f);
  b.opt.storage = true;
  const CheckResult r = b.start();
  REQUIRE(r.ok);
  CHECK_NEAR(r.v_final_v, 15.2, 1e-5);
  b.run(4 * 3600);
  CHECK(b.ch.outcome() == ChargeOutcome::done);
  CHECK(b.max_v_set <= 15.2f + 1e-4f);
  CHECK(contains(b.last.status, "Storage voltage reached"));
  CHECK(b.model.soc() < 0.6f);
  // Already above the storage voltage: refused, this supply cannot discharge.
  Bench full(li, battery("li-ion-nmc-4v20", 4, 10.0f, true, false), 0.7f);
  full.opt.storage = true;
  CHECK(contains(full.start().message, "This supply cannot discharge it."));
}

// ------------------------------------------------------------------------------------------
// Resume after a reboot
// ------------------------------------------------------------------------------------------

TEST(resume_continues_a_charge_after_a_short_reboot) {
  const Profile li = profile("li-ion-nmc-4v20");
  Bench b(li, battery("li-ion-nmc-4v20", 4, 10.0f, true, false), 0.3f);
  REQUIRE(b.start().ok);
  b.run(1200);
  REQUIRE(b.ch.phase() == ChargePhase::cc);
  const SessionState saved = b.ch.save(b.now);
  CHECK_EQ(saved.size, sizeof(SessionState));
  // The controller is off for 60 s; the supply keeps charging at its setpoints.
  b.now += 60000;
  const Measurement m = b.read();
  Charger fresh;
  const int64_t boot_clock = 5000;  // now_ms starts again after a reboot
  const CheckResult r = fresh.resume(boot_clock, saved, li, m, 60000);
  CHECK(r.ok);
  CHECK(contains(r.message, "Charge resumed in phase constant current after 60 s off."));
  CHECK(fresh.active());
  CHECK_NEAR(static_cast<double>(fresh.status().elapsed_ms), 1260000.0, 1.0);
  CHECK(fresh.status().ah > saved.ah + 5.0f * 60.0f / 3600.0f - 0.01f);  // the time off is counted
  // Continue on the same bench, with the clock offset of the new boot.
  b.ch = fresh;
  b.apply(b.ch.last_command());
  int64_t clock = boot_clock;
  for (int k = 0; k < 6 * 3600 && b.ch.active(); ++k) {
    b.now += 1000;  // the simulator's time
    clock += 1000;  // the controller's new clock
    b.apply(b.ch.tick(clock, b.read()));
  }
  CHECK(b.ch.outcome() == ChargeOutcome::done);
  CHECK_NEAR(b.ch.status().ah, b.model.ah_in(), 0.03 * b.model.ah_in());
}

TEST(resume_refuses_when_things_do_not_fit) {
  const Profile li = profile("li-ion-nmc-4v20");
  Bench b(li, battery("li-ion-nmc-4v20", 4, 10.0f, true, false), 0.3f);
  REQUIRE(b.start().ok);
  b.run(300);
  const SessionState saved = b.ch.save(b.now);
  const Measurement m = b.read();
  Charger c;
  CheckResult r = c.resume(0, saved, li, m, 20 * 60000);  // off for too long
  CHECK(!r.ok);
  CHECK(contains(r.message, "the controller was off for 20 min"));
  CHECK(c.last_command().setpoints.on == false);
  CHECK(c.outcome() == ChargeOutcome::aborted);
  CHECK(c.status().abort == AbortReason::resume_refused);

  CHECK(contains(c.resume(0, saved, li, m, std::nullopt).message, "the time the controller was off is not known"));
  Measurement other = m;
  other.v = *m.v + 2.0f;  // another battery
  CHECK(contains(c.resume(0, saved, li, other, 1000).message, "another battery?"));
  Measurement knob = m;
  knob.v_set = 15.0f;  // someone turned the knob
  CHECK(contains(c.resume(0, saved, li, knob, 1000).message, "the voltage setpoint is 15.00 V"));
  Measurement off = m;
  off.output_on = false;
  CHECK(contains(c.resume(0, saved, li, off, 1000).message, "the output is off"));
  SessionState old = saved;
  old.version = 0;
  CHECK(contains(c.resume(0, old, li, m, 1000).message, "another firmware version"));
  CHECK(contains(c.resume(0, saved, profile("lifepo4-3v60"), m, 1000).message, "not the one it was started with"));
  Profile changed = li;
  changed.current.charge_c = 0.3f;
  CHECK(contains(c.resume(0, saved, changed, m, 1000).message, "changed since the start"));
  // and the plain case works
  CHECK(c.resume(0, saved, li, m, 1000).ok);
}

// ------------------------------------------------------------------------------------------
// Found by the independent review of the engine (each was a reproduced failure)
// ------------------------------------------------------------------------------------------

TEST(review_no_profile_may_allow_nickel_faster_than_c10_without_the_probe) {
  // A profile that said "probe only above 1 C" let a 1 C NiMH charge run on the timer alone
  // (model battery at 62 °C). The format now caps the threshold at C/10.
  Profile ni = profile("nimh");
  ni.nickel.probe_required_above_c = 1.0f;
  ProfileProblem pp;
  CHECK(validate_profile(ni, &pp, 1) > 0);
  CHECK(contains(pp.text, "at most 0.1 C"));
  ni.nickel.probe_required_above_c = 0.1f;
  CHECK_EQ(validate_profile(ni, &pp, 1), 0u);
}

TEST(review_fast_nickel_needs_an_end_it_can_see) {
  // 1 cell: -dV (5 mV) is below the supply's 10 mV step; without dT/dt and zero-dV the timer
  // would be the only end of a fast charge.
  Profile ni = profile("nimh");
  ni.nickel.plateau_v.reset();
  ni.nickel.dtdt_c_per_min.reset();
  Bench b(ni, battery("nimh", 1, 2.0f, false, true), 0.3f);
  b.opt.current_a = 1.0f;
  const CheckResult r = b.start();
  CHECK(!r.ok);
  CHECK(contains(r.message, "needs an end of charge the supply can see"));
  // At C/10 the timer is the intended end.
  Bench slow(ni, battery("nimh", 1, 2.0f, false, true), 0.3f);
  slow.opt.current_a = 0.2f;
  CHECK(slow.start().ok);
}

TEST(review_the_ir_step_is_not_read_as_minus_dv) {
  // 10 NiMH cells with 0.6 ohm in the leads and cells: the 2 s step at 50 % lowered the filtered
  // voltage by more than -dV, and the charge ended at about 50 %.
  const Profile ni = profile("nimh");
  BatteryModelParams mp = BatteryModelParams::for_profile(ni, 10, 2.0f, 0.3f);
  mp.probe = true;
  mp.r0_ohm = 0.6f;
  mp.r1_ohm = 0.3f;
  Bench b(ni, battery("nimh", 10, 2.0f, false, true), mp);
  b.opt.current_a = 2.0f;
  b.opt.ir_interval_ms = 10 * 60000;
  REQUIRE(b.start().ok);
  b.run(4 * 3600);
  CHECK(b.ch.outcome() == ChargeOutcome::done);
  CHECK(b.model.soc() > 0.9f);
}

TEST(review_charge_is_counted_across_missing_samples) {
  // Two good samples, three missing, for an hour at 1.5 A: the count must not lose the gaps.
  Syn s;
  REQUIRE(s.into_cc());
  const float ah0 = s.ch.status().ah;
  for (int k = 0; k < 3600; ++k) {
    Measurement m = on(15.5f, 5.0f);
    if (k % 5 >= 2) {
      m.v.reset();
      m.i.reset();
    }
    s.tick(m);
  }
  CHECK(s.ch.active());
  CHECK_NEAR(s.ch.status().ah - ah0, 5.0, 0.05);
}

TEST(review_missing_output_state_holds_and_then_aborts) {
  Syn s;
  REQUIRE(s.into_cc());
  Measurement m = on(15.5f, 9.0f);  // far above the 5 A setpoint
  m.output_on.reset();
  for (int k = 0; k < 10; ++k) {  // held for 10 s (the first missing sample starts the clock)
    s.tick(m);
    REQUIRE(s.ch.active());
  }
  CHECK(aborted_with(s.tick(m), AbortReason::link_lost));
  // The pre-check needs the output state, too.
  Syn p;
  Measurement rest_unknown = rest(14.8f);
  rest_unknown.output_on.reset();
  CHECK(!p.ch.start(0, p.b, p.p, p.o, rest_unknown).ok);
}

TEST(review_precharge_and_trickle_stay_within_the_charge_current) {
  // C/50 end current gives a C/10 precharge rule of 1 A on 10 Ah; the battery allows 0.8 A.
  Profile li = profile("li-ion-nmc-4v20");
  li.cccv.term_c = 0.02f;
  Battery bat = battery("li-ion-nmc-4v20", 1, 10.0f, false, false);
  bat.max_charge_a = 0.8f;
  Bench b(li, bat, 0.0f);
  b.model.set_connected(true);
  Charger ch;
  const CheckResult r = ch.start(0, bat, li, b.opt, rest(2.8f));
  REQUIRE(r.ok);
  REQUIRE(r.first_phase == ChargePhase::precharge);
  const ChargeCommand c = ch.tick(1000, on(2.9f, 0.5f));
  CHECK(c.phase == ChargePhase::precharge);
  CHECK(*c.setpoints.i_set <= 0.8f + 1e-6f);
  CHECK(*c.setpoints.i_set <= c.backstop.ocp_a);
}

TEST(review_over_temperature_at_the_supply_cutoff_is_not_charged) {
  // In CV near the end, the supply's own cut-off temperature switches the output off: that is
  // an over-temperature abort, not "charged".
  Syn s(true, Terminal::battery);
  REQUIRE(s.into_cc());
  for (int k = 0; k < 120; ++k) s.tick(on(16.0f, 5.0f, OutputMode::cc, 30.0f));
  for (int k = 0; k < 6; ++k) s.tick(on(16.8f, 4.0f, OutputMode::cv, 30.0f));
  REQUIRE(s.ch.phase() == ChargePhase::cv);
  for (int k = 0; k < 20; ++k) s.tick(on(16.8f, 0.5f, OutputMode::cv, 44.0f));
  Measurement m = rest(16.6f, 46.0f);
  CHECK(aborted_with(s.tick(m), AbortReason::over_temperature));
}

TEST(review_nothing_connected_is_not_charged) {
  // A supercapacitor's floor is 0 V, so an empty terminal passes the pre-check; the charge then
  // ends at once by current. That is "nothing connected", not "charged".
  const Profile sc = profile("supercap-edlc");
  Bench b(sc, battery("supercap-edlc", 1, 0.075f, false, false), 0.0f);
  b.model.set_connected(false);
  REQUIRE(b.start().ok);
  b.run(3600);
  CHECK(b.ch.outcome() == ChargeOutcome::aborted);
  CHECK(b.ch.status().abort == AbortReason::battery_removed);
}

TEST(review_resume_rechecks_the_profile) {
  const Profile li = profile("li-ion-nmc-4v20");
  for (bool finish_by : {false, true}) {
    Bench b(li, battery("li-ion-nmc-4v20", 1, 3.0f, false, false), 0.3f);
    if (finish_by) b.opt.finish_by_ms = b.now + 3 * 3600 * 1000LL;
    REQUIRE(b.start().ok);
    b.run(600);
    const SessionState st = b.ch.save(b.now);
    Profile hv = li;  // edited to 4.35 V in the meantime: still a valid profile
    hv.cccv.v_cell = 4.35f;
    hv.cell.full_v = 4.35f;
    hv.cell.abort_v = 4.40f;
    hv.ocv.points[hv.ocv.count - 1].v = 4.35f;
    ProfileProblem pp;
    REQUIRE(validate_profile(hv, &pp, 1) == 0);
    Charger c;
    const CheckResult r = c.resume(b.now, st, hv, b.read(), 60000);
    CHECK(!r.ok);
    CHECK(contains(r.message, "changed since the start"));
    CHECK(c.last_command().setpoints.on == false);
  }
  // A session in equalize, resumed with a profile that no longer has equalize: refused, no crash.
  const Profile lead = profile("lead-agm");
  Bench b(lead, battery("lead-agm", 6, 20.0f, false, false), 0.5f);
  REQUIRE(b.start().ok);
  b.run(120);
  SessionState st = b.ch.save(b.now);
  st.phase = ChargePhase::equalize;
  Charger c;
  CHECK(!c.resume(b.now, st, lead, b.read(), 60000).ok);
  // Missing setpoint read-backs: refused.
  Measurement m = b.read();
  m.v_set.reset();
  CHECK(contains(c.resume(b.now, b.ch.save(b.now), lead, m, 60000).message, "did not report"));
}

TEST(review_start_does_not_replace_a_running_charge) {
  Syn s;
  REQUIRE(s.into_cc());
  const CheckResult r = s.ch.start(s.t, s.b, s.p, s.o, rest(14.8f));
  CHECK(!r.ok);
  CHECK(contains(r.message, "A charge is running"));
  CHECK(s.ch.active());
}

TEST(review_finish_by_stays_within_the_battery_limit) {
  Battery bat = battery("nimh", 6, 2.0f, false, true);
  bat.max_charge_a = 0.08f;
  Bench b(profile("nimh"), bat, 0.3f);
  b.opt.finish_by_ms = b.now + 24LL * 3600 * 1000;
  const CheckResult r = b.start();
  REQUIRE(r.ok);
  CHECK(r.i_charge_a <= 0.08f + 1e-6f);
}

TEST(review_the_first_lead_setpoint_is_already_compensated) {
  // Found by the profiles work: start() used the reference voltage until the first tick.
  const Profile lead = profile("lead-agm");
  Battery bat = battery("lead-agm", 6, 20.0f, false, true);
  Charger ch;
  const CheckResult r = ch.start(0, bat, lead, ChargeOptions{}, rest(12.6f, 40.0f));
  REQUIRE(r.ok);
  const float tc = std::fmin(std::fmax(40.0f, lead.lead.tc_min_c), lead.lead.tc_max_c);
  const float v = 6 * (lead.lead.absorption_v + lead.lead.tc_v_per_c * (tc - lead.lead.tc_ref_c));
  CHECK(*ch.last_command().setpoints.v_set <= v + 1e-4f);
}

TEST(codex_resume_keeps_the_finish_by_timer) {
  // NiMH 6S 10 Ah with the probe, 24 h deadline: "finish by" picks 0.5 A (slow, ends by its
  // timer). A resume must not fall back to the profile's default current's 3 h timer.
  const Profile ni = profile("nimh");
  Bench b(ni, battery("nimh", 6, 10.0f, false, true), 0.3f);
  b.opt.finish_by_ms = b.now + 24LL * 3600 * 1000;
  b.opt.ir_interval_ms = -1;
  const CheckResult r = b.start();
  REQUIRE(r.ok);
  REQUIRE(r.i_charge_a <= 0.5f + 1e-6f);
  b.run(600);
  REQUIRE(b.ch.active());
  const SessionState st = b.ch.save(b.now);
  Charger c;
  b.now += 60000;
  REQUIRE(c.resume(b.now, st, ni, b.read(), 60000).ok);
  // Three and a half hours on: still charging (no max_time abort).
  for (int k = 0; k < 3 * 3600 + 1800 && c.active(); ++k) {
    b.now += 1000;
    b.apply(c.tick(b.now, b.read()));
  }
  CHECK(c.status().abort != AbortReason::max_time);
  CHECK(c.active());
}

TEST(codex_nothing_connected_never_floats) {
  // AGM 6S 10 Ah measured at 12 V, then disconnected before the output comes on: the supply sits
  // at the setpoint with no current. That must not end in float as "charged".
  const Profile agm = profile("lead-agm");
  Syn s;
  s.p = agm;
  s.b = battery("lead-agm", 6, 10.0f, false, false);
  REQUIRE(s.start(12.0f));
  ChargeCommand c = s.tick(on(14.0f, 0.0f, OutputMode::cv));
  for (int k = 0; k < 600 && s.ch.active(); ++k) c = s.tick(on(*c.setpoints.v_set, 0.0f, OutputMode::cv));
  CHECK(!s.ch.active());
  CHECK(s.ch.phase() != ChargePhase::float_charge);
  CHECK(aborted_with(c, AbortReason::battery_removed));
}

TEST(codex_resume_during_an_ir_step_is_not_read_as_minus_dv) {
  // 10 NiMH cells, 2 Ah, 2 A, 0.6 ohm: a 10 s reboot during the second IR step (after the
  // hold-off). The voltage is still low from the step when the charge resumes; that is no -dV.
  const Profile ni = profile("nimh");
  BatteryModelParams mp = BatteryModelParams::for_profile(ni, 10, 2.0f, 0.3f);
  mp.probe = true;
  mp.r0_ohm = 0.6f;
  mp.r1_ohm = 0.3f;
  Bench b(ni, battery("nimh", 10, 2.0f, false, true), mp);
  b.opt.current_a = 2.0f;
  b.opt.ir_interval_ms = 10 * 60000;
  REQUIRE(b.start().ok);
  int steps = 0;
  bool low = false;
  REQUIRE(b.run_until(3600, [&] {
    const bool now_low = b.last.setpoints.i_set && *b.last.setpoints.i_set < 1.5f;
    if (now_low && !low) ++steps;
    low = now_low;
    return steps == 2 && low;
  }));
  REQUIRE(b.ch.active());
  b.step();  // one second into the step
  const SessionState st = b.ch.save(b.now);
  b.now += 10000;  // the reboot; the supply keeps the half current
  Charger c;
  REQUIRE(c.resume(b.now, st, ni, b.read(), 10000).ok);
  b.apply(c.last_command());
  for (int k = 0; k < 120; ++k) {
    b.now += 1000;
    b.apply(c.tick(b.now, b.read()));
  }
  CHECK(c.active());
  CHECK(c.phase() == ChargePhase::cc);
  CHECK(b.model.soc() < 0.8f);  // still mid-charge, so a -dV end here would have been false
}

TEST(codex_nickel_voltage_cap_without_the_mode_flag) {
  // NiMH 6S 10 Ah with the probe at 8.04 V, then 9.60 V at 0.20 A: at the cap. Without the CV/CC
  // flag the cap must still end the charge (from the voltage at the setpoint).
  const Profile ni = profile("nimh");
  Battery bat = battery("nimh", 6, 10.0f, false, true);
  for (bool with_mode : {true, false}) {
    Charger ch;
    REQUIRE(ch.start(0, bat, ni, ChargeOptions{}, rest(8.04f, 25.0f)).ok);
    ChargeCommand c;
    int64_t t = 0;
    for (int k = 0; k < 120 && ch.active(); ++k) {
      t += 1000;
      Measurement m = on(9.60f, 0.20f, OutputMode::cv, 25.0f);
      if (!with_mode) m.mode.reset();
      c = ch.tick(t, m);
    }
    CHECK(!ch.active());
    CHECK(c.outcome == ChargeOutcome::done);
    CHECK(c.done == DoneReason::voltage_cap);
    CHECK(c.setpoints.on == false);
  }
}

TEST(codex_a_distant_finish_by_deadline_still_starts) {
  // NMC 4S 10 Ah at about 20 %, 24 h ahead: the current from the deadline is below the lowest
  // useful one; the charge starts at that minimum and says it will finish early.
  const Profile li = profile("li-ion-nmc-4v20");
  Bench b(li, battery("li-ion-nmc-4v20", 4, 10.0f, true, false), 0.2f);
  b.opt.finish_by_ms = b.now + 24LL * 3600 * 1000;
  const CheckResult r = b.start();
  CHECK(r.ok);
  if (!r.ok) std::printf("  %s\n", r.message);
  CHECK(note_contains(r, "It will finish early"));
  CHECK(r.i_charge_a > 2.0f * r.term_a);
}

TEST(codex_a_stage_ends_by_current_only_in_cv) {
  // One CC/CV stage at 2.45 V/cell ending below C/50 (0.4 A on 20 Ah), but the supply gives only
  // 0.2 A: the current is below the end in CC, far below the voltage. That is no end.
  Profile p = profile("custom-example-lead-3stage");
  p.stages.list[0] = p.stages.list[1];  // the absorption stage alone
  p.stages.count = 1;
  ProfileProblem pp;
  REQUIRE(validate_profile(p, &pp, 1) == 0);
  const Battery b = battery("custom-example-lead-3stage", 6, 20.0f, false, false);
  ChargeOptions o;
  o.supply.i_max = 0.2f;
  Charger ch;
  REQUIRE(ch.start(0, b, p, o, rest(12.5f)).ok);
  int64_t t = 0;
  for (int k = 0; k < 120; ++k) {
    t += 1000;
    ch.tick(t, on(12.6f, 0.2f, OutputMode::cc));
  }
  CHECK(ch.active());
  CHECK(ch.phase() == ChargePhase::stage);
  // In CV, the same current ends it.
  for (int k = 0; k < 60 && ch.active(); ++k) {
    t += 1000;
    ch.tick(t, on(14.7f, 0.1f, OutputMode::cv));
  }
  CHECK(!ch.active());
}

TEST(codex_resume_in_check_validates_the_first_phase) {
  // 4S NMC at 10.4 V starts with a precharge; saved still in check. The profile loses its
  // precharge before the reboot: the resume must refuse (it would enter a precharge that no
  // longer exists).
  Syn s;
  REQUIRE(s.start(10.4f));
  REQUIRE(s.r.first_phase == ChargePhase::precharge);
  REQUIRE(s.ch.phase() == ChargePhase::check);
  const SessionState st = s.ch.save(s.t);
  Profile edited = s.p;
  edited.cccv.precharge.reset();
  ProfileProblem pp;
  REQUIRE(validate_profile(edited, &pp, 1) == 0);
  Measurement m = rest(10.4f);
  m.v_set = st.v_set;
  m.i_set = st.i_set;
  Charger c;
  const CheckResult r = c.resume(s.t + 5000, st, edited, m, 5000);
  CHECK(!r.ok);
  CHECK(contains(r.message, "no longer valid"));
  CHECK(c.last_command().setpoints.on == false);
  // The unchanged profile resumes.
  CHECK(c.resume(s.t + 5000, st, s.p, m, 5000).ok);
}

TEST(codex_the_finishing_timer_restarts_when_the_current_rises) {
  // NMC 4S 2 Ah: the end current (C/20 = 0.1 A) is raised to the 0.15 A floor, so a timer runs
  // after the current falls below it. A load then pulls the supply into CC at 1 A: no "charged".
  Syn s;
  s.b = battery("li-ion-nmc-4v20", 4, 2.0f, true, false);
  REQUIRE(s.start(14.8f));
  REQUIRE(s.r.term_raised);
  for (int k = 0; k < 600; ++k) s.tick(on(16.0f, 1.0f));  // 0.17 Ah in CC
  for (int k = 0; k < 6; ++k) s.tick(on(16.8f, 0.9f, OutputMode::cv));
  REQUIRE(s.ch.phase() == ChargePhase::cv);
  bool timer = false;  // until the finishing timer starts
  float i_cv = 0.9f;  // falls gradually, as a real battery's (a sudden drop reads as removal)
  for (int k = 0; k < 600 && s.ch.active() && !timer; ++k) {
    i_cv = std::fmax(0.14f, i_cv * 0.97f);
    const ChargeCommand& c = s.tick(on(16.8f, i_cv, OutputMode::cv));
    for (size_t e = 0; e < c.event_count; ++e)
      if (std::strstr(c.events[e].text, "more (estimated")) timer = true;
  }
  REQUIRE(timer);
  REQUIRE(s.ch.active());
  for (int k = 0; k < 3600 && s.ch.active(); ++k) s.tick(on(15.8f, 1.0f, OutputMode::cc));
  CHECK(s.ch.status().done != DoneReason::current_floor);
  CHECK(s.ch.outcome() != ChargeOutcome::done);
}

TEST(codex_the_cv_phase_ends_by_current_only_in_cv) {
  // NMC 4S 10 Ah at about 85 %: into CV, then the supply falls back to CC at 0.20 A (an input
  // power limit), 15.80 V. That current is below the end current, but no end.
  Syn s;
  REQUIRE(s.start(16.3f));
  s.tick(on(16.4f, 5.0f));
  for (int k = 0; k < 6; ++k) s.tick(on(16.8f, 1.0f, OutputMode::cv));
  REQUIRE(s.ch.phase() == ChargePhase::cv);
  for (int k = 0; k < 120; ++k) s.tick(on(15.8f, 0.20f, OutputMode::cc));
  CHECK(s.ch.active());
  CHECK(s.ch.outcome() != ChargeOutcome::done);
}

TEST(codex_a_current_plateau_counts_only_in_cv) {
  // NMC 4S 2 Ah (raised end current): into CV at 0.20 A, then the supply falls back to CC at the
  // same 0.20 A, 15.80 V (an input limit). A flat current in CC is no plateau end.
  Syn s;
  s.b = battery("li-ion-nmc-4v20", 4, 2.0f, true, false);
  REQUIRE(s.start(14.8f));
  REQUIRE(s.r.term_raised);
  for (int k = 0; k < 600; ++k) s.tick(on(16.0f, 1.0f));
  float i_cv = 1.0f;
  for (int k = 0; k < 120; ++k) {
    i_cv = std::fmax(0.20f, i_cv * 0.97f);
    s.tick(on(16.8f, i_cv, OutputMode::cv));
  }
  REQUIRE(s.ch.phase() == ChargePhase::cv);
  for (int k = 0; k < 1800 && s.ch.active(); ++k) s.tick(on(15.8f, 0.20f, OutputMode::cc));
  CHECK(s.ch.active());
  CHECK(s.ch.status().done != DoneReason::current_plateau);
  // The same flat current in CV ends it as a plateau.
  for (int k = 0; k < 1800 && s.ch.active(); ++k) s.tick(on(16.8f, 0.20f, OutputMode::cv));
  CHECK(!s.ch.active());
  CHECK(s.ch.status().done == DoneReason::current_plateau);
}

TEST(codex_a_current_plateau_checks_the_live_current) {
  // NMC 4S 2 Ah: a flat 0.20 A in CV, then a load raises the current to 0.90 A (still CV) just
  // before the plateau window qualifies. The minute averages lag; the live current says no.
  Syn s;
  s.b = battery("li-ion-nmc-4v20", 4, 2.0f, true, false);
  REQUIRE(s.start(14.8f));
  for (int k = 0; k < 600; ++k) s.tick(on(16.0f, 1.0f));
  float i_cv = 1.0f;
  for (int k = 0; k < 120; ++k) {
    i_cv = std::fmax(0.20f, i_cv * 0.97f);
    s.tick(on(16.8f, i_cv, OutputMode::cv));
  }
  REQUIRE(s.ch.phase() == ChargePhase::cv);
  // Hold 0.20 A until one tick before the plateau would end the charge (found by a dry run).
  Syn dry = s;
  int ticks = 0;
  while (dry.ch.active() && ticks < 3600) {
    dry.tick(on(16.8f, 0.20f, OutputMode::cv));
    ++ticks;
  }
  REQUIRE(dry.ch.status().done == DoneReason::current_plateau);
  for (int k = 0; k < ticks - 5; ++k) s.tick(on(16.8f, 0.20f, OutputMode::cv));
  REQUIRE(s.ch.active());
  for (int k = 0; k < 10 && s.ch.active(); ++k) s.tick(on(16.8f, 0.90f, OutputMode::cv));
  CHECK(s.ch.active());
  CHECK(s.ch.status().done != DoneReason::current_plateau);
}

TEST(codex_the_supply_cutoff_counts_only_after_cv) {
  // Green terminal: into CV at 16.80 V, then the supply falls back to CC at 0.20 A, 15.80 V (an
  // input limit), then the output goes off. That is no "charged" by the supply's cut-off.
  Syn s(false, Terminal::battery);
  REQUIRE(s.into_cc());
  for (int k = 0; k < 120; ++k) s.tick(on(16.0f, 5.0f));
  for (int k = 0; k < 6; ++k) s.tick(on(16.8f, 1.0f, OutputMode::cv));
  REQUIRE(s.ch.phase() == ChargePhase::cv);
  s.tick(on(15.8f, 0.20f, OutputMode::cc));
  CHECK(aborted_with(s.tick(rest(15.7f)), AbortReason::output_off));
}

TEST(phase_names_depend_on_the_method) {
  CHECK_EQ(phase_name(ChargePhase::cc, ChargeMethod::lead), "bulk");
  CHECK_EQ(phase_name(ChargePhase::cv, ChargeMethod::lead), "absorption");
  CHECK_EQ(phase_name(ChargePhase::cv, ChargeMethod::cccv), "constant voltage");
  CHECK_EQ(abort_reason_name(AbortReason::battery_removed), "battery_removed");
  CHECK_EQ(done_reason_name(DoneReason::minus_dv), "minus_dv");
}

// ------------------------------------------------------------------------------------------
// Status for the API: first_phase, ended_in; battery mode off
// ------------------------------------------------------------------------------------------

TEST(status_names_the_first_phase_and_where_the_session_ended) {
  Syn s;
  REQUIRE(s.start());
  CHECK_EQ(s.ch.status().first_phase, ChargePhase::cc);
  CHECK_EQ(s.ch.status().ended_in, ChargePhase::idle);  // while it runs
  s.tick(on(15.5f, 5.0f));
  REQUIRE(s.ch.phase() == ChargePhase::cc);
  CHECK_EQ(s.ch.status().ended_in, ChargePhase::idle);
  s.ch.stop(s.t + 1000);
  CHECK_EQ(s.ch.status().phase, ChargePhase::aborted);
  CHECK_EQ(s.ch.status().ended_in, ChargePhase::cc);
  CHECK_EQ(s.ch.status().first_phase, ChargePhase::cc);
  // A deeply discharged battery starts with a precharge.
  Syn d;
  REQUIRE(d.start(4 * 2.9f));
  CHECK_EQ(d.ch.status().first_phase, ChargePhase::precharge);
  // Done: where it was when it ended.
  const Profile li = profile("li-ion-nmc-4v20");
  Bench b(li, battery("li-ion-nmc-4v20", 1, 1.0f, false, false), 0.8f);
  REQUIRE(b.start().ok);
  b.run(4 * 3600);
  REQUIRE(b.ch.outcome() == ChargeOutcome::done);
  CHECK_EQ(b.ch.status().ended_in, ChargePhase::cv);
}

TEST(battery_mode_off_ends_with_its_own_sentence) {
  Syn s(false, Terminal::battery);
  REQUIRE(s.into_cc());
  Measurement m = on(15.5f, 5.0f);
  m.v.reset();
  m.battery_mode_off = true;
  for (int k = 0; k < 9; ++k) s.tick(m);
  CHECK(s.ch.active());  // held, as for any missing value
  CHECK(contains(s.c.status, "left battery mode"));
  s.tick(m);
  s.tick(m);
  CHECK(aborted_with(s.c, AbortReason::battery_removed));
  CHECK(contains(s.c.status, "The supply left battery mode"));
  CHECK(!contains(s.c.status, "No measurements"));
  CHECK_EQ(s.ch.status().ended_in, ChargePhase::cc);
}
