// Every built-in profile, charged once in the simulation: the simulated RD6024 with a battery
// model on its output, ticked once per simulated second (charge_bench.h). For each profile a
// sensible battery (it fits the supply's 60 V and 24 A) starts partly discharged, and the test
// checks that the pre-check passes, the charge ends as its method should (done, or float or
// trickle with "maintain" on), nothing aborts, the voltage setpoint never exceeds the final
// voltage of the session (nickel: its cap), the current never exceeds the profile's charge
// current, and the charge finishes within its time limit. Then one refusal per family.
//
// A new profile in profiles/ is picked up here automatically.
#include <cmath>
#include <cstring>

#include "charge_bench.h"
#include "testing.h"

using namespace rdc;
using bench::battery;
using bench::Bench;

namespace {

// The battery each profile is charged with.
struct Plan {
  uint16_t cells = 4;
  float capacity_ah = 10.0f;
  bool bms = false;
  bool probe = false;
  float soc = 0.3f;
};

bool is_nizn(const Profile& p) { return p.family == ChemFamily::nickel && p.method == ChargeMethod::cccv; }

Plan plan_for(const Profile& p) {
  Plan pl;
  switch (p.family) {
    case ChemFamily::lithium:
    case ChemFamily::sodium:
      pl.cells = 4;  // at most 4 x 4.40 V = 17.6 V
      pl.capacity_ah = 10.0f;
      pl.bms = true;  // multi-cell lithium and sodium need a BMS (output terminal)
      break;
    case ChemFamily::lead_acid:
      pl.cells = 6;  // 12 V
      pl.capacity_ah = 50.0f;
      pl.soc = 0.5f;
      break;
    case ChemFamily::nickel:
      if (is_nizn(p)) {
        pl.cells = 8;  // 15.2 V
        pl.capacity_ah = 10.0f;
      } else {
        pl.cells = 10;  // 12 V; -dV of 10 cells is well above the supply's 10 mV step
        pl.capacity_ah = 4.0f;
        pl.probe = true;  // the fast charge (above C/10) needs the probe
      }
      break;
    case ChemFamily::capacitor:
      pl.cells = 6;           // 16.2 V string with a balancing circuit
      pl.capacity_ah = 0.3f;  // 400 F x 2.7 V / 3600
      pl.bms = true;
      break;
    case ChemFamily::custom: {
      const float n = std::round(12.0f / p.cell.nominal_v);
      pl.cells = static_cast<uint16_t>(n < 1.0f ? 1.0f : n);
      pl.capacity_ah = 20.0f;
      pl.soc = 0.5f;
      break;
    }
  }
  return pl;
}

// The battery model for a profile. NiZn is charged like lithium (constant voltage, the current
// tapers off): the model's nickel behaviour (charge turned into heat near full, voltage falling
// with temperature: the -dV of NiMH and NiCd) does not apply to it.
BatteryModelParams model_for(const Profile& p, const Plan& pl) {
  BatteryModelParams mp = BatteryModelParams::for_profile(p, pl.cells, pl.capacity_ah, pl.soc);
  mp.probe = pl.probe;
  if (p.family == ChemFamily::custom) {
    // The model has no chemistry for "custom": give it the steep rise near full that every
    // battery has, so that the stages' voltages are reached (the custom example is lead).
    mp.top_rise_from = 0.75f;
    const float rise = final_v_cell(p) + 0.1f - ocv_voltage(p.ocv, 1.0f);
    mp.top_rise_v = rise > 0 ? rise : 0.0f;
    mp.coulomb_eff = p.limits.coulomb_eff;
  }
  if (is_nizn(p)) {
    mp.nickel = false;
    mp.temp_coeff_v_per_c = 0.0f;
    mp.coulomb_eff = p.limits.coulomb_eff;
    mp.top_rise_from = 0.9f;
    const float rise = p.cccv.v_cell + 0.1f - ocv_voltage(p.ocv, 1.0f);
    mp.top_rise_v = rise > 0 ? rise : 0.0f;
  }
  return mp;
}

// The time limit the engine applies (spec: limits.max_time_s, timer_factor).
double time_limit_ms(const Profile& p, float i_charge_a, float capacity_ah) {
  double tl = static_cast<double>(p.limits.max_time_s) * 1000.0;
  if (p.limits.timer_factor && i_charge_a > 0) {
    const double c_used = static_cast<double>(i_charge_a) / static_cast<double>(capacity_ah);
    tl = std::fmin(tl, static_cast<double>(*p.limits.timer_factor) * 3.6e6 / c_used);
  }
  return tl;
}

// The highest current the profile may ever ask for, as a C-rate.
float highest_c(const Profile& p) {
  float c = p.current.charge_c;
  if (p.method == ChargeMethod::stages)
    for (uint8_t k = 0; k < p.stages.count; ++k)
      if (p.stages.list[k].c) c = std::fmax(c, *p.stages.list[k].c);
  return c;
}

bool maintains(const Profile& p, float capacity_ah) {
  if (p.method == ChargeMethod::lead) return true;
  if (p.method == ChargeMethod::nickel && p.nickel.trickle_c)
    return *p.nickel.trickle_c * capacity_ah >= 0.01f - 1e-6f;  // at least the 10 mA step
  return false;
}

struct Run {
  bool started = false;
  ChargeOutcome outcome = ChargeOutcome::none;
  AbortReason abort = AbortReason::none;
  DoneReason done = DoneReason::none;
  ChargePhase phase = ChargePhase::idle;
  bool maintaining = false;
  int64_t charge_ms = 0;  // to done, or to the start of float or trickle
  float max_v_set = 0;      // every command, the start included
  float max_v_ticks = 0;    // the commands of the ticks (not the one of start())
  float max_i_set = 0;
  float i_charge_a = 0;
  float min_probe_c = 1000;
};

Run charge(const Profile& p, const Plan& pl, ChargeOptions opt = ChargeOptions{}) {
  Run out;
  const Battery bat = battery(p.id, pl.cells, pl.capacity_ah, pl.bms, pl.probe);
  Bench b(p, bat, model_for(p, pl));
  const Terminal terminal = b.opt.terminal;
  b.opt = opt;
  b.opt.terminal = terminal;
  const CheckResult r = b.start();
  if (!r.ok) {
    std::printf("  %s: refused: %s\n", p.id, r.message);
    return out;
  }
  out.started = true;
  out.i_charge_a = r.i_charge_a;
  const double tl = time_limit_ms(p, r.i_charge_a, pl.capacity_ah);
  const bool maintain = opt.maintain && maintains(p, pl.capacity_ah);
  const int64_t max_s = static_cast<int64_t>(tl / 1000.0) + 3600;
  b.run_until(max_s, [&] {
    out.max_i_set = std::fmax(out.max_i_set, b.last.setpoints.i_set.value_or(0.0f));
    out.max_v_ticks = std::fmax(out.max_v_ticks, b.last.setpoints.v_set.value_or(0.0f));
    if (b.ch.status().temp_c) out.min_probe_c = std::fmin(out.min_probe_c, *b.ch.status().temp_c);
    const ChargePhase ph = b.ch.phase();
    if (ph == ChargePhase::float_charge || ph == ChargePhase::trickle) {
      if (!out.maintaining) out.charge_ms = b.ch.status().elapsed_ms;
      out.maintaining = true;
      return maintain && b.ch.status().phase_ms >= 10 * 60 * 1000;  // ten minutes of it
    }
    return false;
  });
  out.max_v_set = b.max_v_set;
  out.outcome = b.ch.outcome();
  out.abort = b.ch.status().abort;
  out.done = b.ch.status().done;
  out.phase = b.ch.phase();
  if (out.outcome == ChargeOutcome::done) out.charge_ms = b.ch.status().elapsed_ms;
  if (out.outcome == ChargeOutcome::running && !(out.maintaining && maintain))
    std::printf("  %s: still %s after %lld s: %s\n", p.id, phase_name(out.phase, p.method),
                static_cast<long long>(max_s), b.last.status);
  if (out.outcome == ChargeOutcome::aborted)
    std::printf("  %s: aborted (%s): %s\n", p.id, abort_reason_name(out.abort), b.last.status);
  if (b.ch.active()) {
    const ChargeCommand s = b.ch.stop(b.now);
    if (s.abort != AbortReason::stop || s.setpoints.on != false) std::printf("  %s: STOP did not stop\n", p.id);
  }
  return out;
}

void check_profile(const Profile& p) {
  const int before = rdtest::failures();
  const Plan pl = plan_for(p);
  const float cap = pl.capacity_ah;
  ChargeOptions opt;
  const Run r = charge(p, pl, opt);
  REQUIRE(r.started);
  // The charge current: the profile's (no user choice), never exceeded.
  CHECK(r.i_charge_a <= p.current.charge_c * cap + 1e-4f);
  CHECK(r.max_i_set <= highest_c(p) * cap + 1e-4f);
  if (p.method != ChargeMethod::stages) CHECK(r.max_i_set <= r.i_charge_a + 1e-4f);
  // The voltage setpoint: never above the final voltage (no probe on lead: the reference
  // voltages; nickel: the cap; stages: the highest stage).
  const float v_final = pl.cells * final_v_cell(p);
  CHECK(r.max_v_set > 0);
  CHECK(r.max_v_set <= v_final + 1e-4f);
  // The end the method should reach.
  CHECK(r.abort == AbortReason::none);
  if (maintains(p, cap)) {
    CHECK(r.maintaining);
    CHECK(r.phase == (p.method == ChargeMethod::lead ? ChargePhase::float_charge : ChargePhase::trickle));
    CHECK(r.outcome == ChargeOutcome::running);
  } else {
    CHECK(r.outcome == ChargeOutcome::done);
    switch (p.method) {
      case ChargeMethod::cccv:
        CHECK(r.done == DoneReason::current || r.done == DoneReason::current_floor ||
              r.done == DoneReason::current_plateau);
        break;
      case ChargeMethod::nickel:
        CHECK(r.done == DoneReason::minus_dv || r.done == DoneReason::zero_dv || r.done == DoneReason::dtdt ||
              r.done == DoneReason::timer);
        break;
      case ChargeMethod::stages: CHECK(r.done == DoneReason::stages); break;
      case ChargeMethod::lead: CHECK(r.done == DoneReason::current); break;
    }
  }
  // Within the time limit.
  CHECK(r.charge_ms > 0);
  CHECK(static_cast<double>(r.charge_ms) <= time_limit_ms(p, r.i_charge_a, cap));
  if (rdtest::failures() != before)
    std::printf("  ^ profile %s (%u cells, %.1f Ah): charged %.2f h, Vset max %.3f V (final %.3f V), Iset max %.2f A\n",
                p.id, pl.cells, static_cast<double>(cap), static_cast<double>(r.charge_ms) / 3.6e6,
                static_cast<double>(r.max_v_set), static_cast<double>(v_final), static_cast<double>(r.max_i_set));
}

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

}  // namespace

// ------------------------------------------------------------------------------------------
// A complete charge for every built-in profile
// ------------------------------------------------------------------------------------------

TEST(every_builtin_profile_charges_completely) {
  REQUIRE(builtin_profile_count() >= 23u);
  for (size_t k = 0; k < builtin_profile_count(); ++k) {
    Profile p;
    REQUIRE(builtin_profile(k, p));
    check_profile(p);
  }
}

TEST(every_lead_profile_compensates_with_the_probe_and_stays_below_its_limit) {
  for (size_t k = 0; k < builtin_profile_count(); ++k) {
    Profile p;
    REQUIRE(builtin_profile(k, p));
    if (p.method != ChargeMethod::lead) continue;
    Plan pl = plan_for(p);
    pl.probe = true;
    const Run r = charge(p, pl);
    REQUIRE(r.started);
    CHECK(r.abort == AbortReason::none);
    CHECK(r.maintaining);
    CHECK(r.min_probe_c < 100.0f);
    // The compensated absorption voltage at the coldest probe reading (clamped), never more,
    // from the command of start() on (it uses the pre-check's probe reading).
    const float t = std::fmin(std::fmax(r.min_probe_c, p.lead.tc_min_c), p.lead.tc_max_c);
    const float v = pl.cells * (p.lead.absorption_v + p.lead.tc_v_per_c * (t - p.lead.tc_ref_c));
    CHECK(r.max_v_ticks <= v + 0.011f);
    CHECK(r.max_v_set <= v + 0.011f);
    CHECK(r.max_v_set <= pl.cells * max_setpoint_v_cell(p) + 1e-4f);
    if (r.max_v_ticks > v + 0.011f)
      std::printf("  ^ profile %s: Vset max %.3f V, coldest probe %.1f °C, compensated %.3f V\n", p.id,
                  static_cast<double>(r.max_v_ticks), static_cast<double>(r.min_probe_c), static_cast<double>(v));
  }
}

TEST(every_lead_profile_that_allows_it_equalizes_and_ends_in_float) {
  int seen = 0;
  for (size_t k = 0; k < builtin_profile_count(); ++k) {
    Profile p;
    REQUIRE(builtin_profile(k, p));
    if (p.method != ChargeMethod::lead || !p.lead.equalize_allowed || !p.lead.equalize) continue;
    ++seen;
    const Plan pl = plan_for(p);
    ChargeOptions opt;
    opt.equalize = true;
    const Run r = charge(p, pl, opt);
    REQUIRE(r.started);
    CHECK(r.abort == AbortReason::none);
    CHECK(r.maintaining);
    CHECK(r.max_v_set <= pl.cells * p.lead.equalize->v_cell + 1e-4f);
    CHECK(r.max_v_set > pl.cells * p.lead.absorption_v + 1e-4f);  // the equalize stage ran
    CHECK(r.max_i_set <= p.current.charge_c * pl.capacity_ah + 1e-4f);
  }
  CHECK(seen >= 2);  // lead-flooded and lead-deep-cycle-flooded
}

TEST(lead_without_maintain_and_nickel_without_trickle_end_as_done) {
  for (size_t k = 0; k < builtin_profile_count(); ++k) {
    Profile p;
    REQUIRE(builtin_profile(k, p));
    if (!maintains(p, plan_for(p).capacity_ah)) continue;
    ChargeOptions opt;
    opt.maintain = false;
    const Run r = charge(p, plan_for(p), opt);
    REQUIRE(r.started);
    CHECK(r.outcome == ChargeOutcome::done);
    if (r.outcome != ChargeOutcome::done) std::printf("  ^ profile %s\n", p.id);
  }
}

// ------------------------------------------------------------------------------------------
// Refusals, one or more per family
// ------------------------------------------------------------------------------------------

TEST(every_profile_refuses_a_battery_with_too_many_cells_for_its_count) {
  for (size_t k = 0; k < builtin_profile_count(); ++k) {
    Profile p;
    REQUIRE(builtin_profile(k, p));
    const Plan pl = plan_for(p);
    const Battery b = battery(p.id, pl.cells, pl.capacity_ah, pl.bms, false);
    Charger ch;
    // Twice the cells at their nominal voltage: too high for the battery's count.
    const float v = 2.0f * pl.cells * p.cell.nominal_v;
    const CheckResult r = ch.precheck(0, b, p, ChargeOptions{}, rest(v));
    CHECK(!r.ok);
    CHECK(std::strstr(r.message, "too high") != nullptr);
    CHECK(!ch.active());
    if (r.ok) std::printf("  ^ profile %s accepted %.2f V for %u cells\n", p.id, static_cast<double>(v), pl.cells);
    // Below the floor (where there is one): deep-discharged, refused.
    if (p.cell.floor_v > 0.5f) {
      const CheckResult low = ch.precheck(0, b, p, ChargeOptions{}, rest(pl.cells * p.cell.floor_v * 0.8f));
      CHECK(!low.ok);
    }
  }
}

TEST(lithium_sodium_and_capacitor_strings_need_a_bms) {
  for (size_t k = 0; k < builtin_profile_count(); ++k) {
    Profile p;
    REQUIRE(builtin_profile(k, p));
    if (p.family != ChemFamily::lithium && p.family != ChemFamily::sodium && p.family != ChemFamily::capacitor)
      continue;
    const Plan pl = plan_for(p);
    const Battery b = battery(p.id, pl.cells, pl.capacity_ah, false, false);
    Charger ch;
    const CheckResult r = ch.precheck(0, b, p, ChargeOptions{}, rest(pl.cells * ocv_voltage(p.ocv, 0.5f)));
    CHECK(!r.ok);
    CHECK(std::strstr(r.message, "needs a BMS") != nullptr);
  }
}

TEST(lead_refuses_equalize_where_the_maker_does_not_allow_it_and_24_cells_above_60_volts) {
  for (size_t k = 0; k < builtin_profile_count(); ++k) {
    Profile p;
    REQUIRE(builtin_profile(k, p));
    if (p.method != ChargeMethod::lead) continue;
    const Plan pl = plan_for(p);
    Charger ch;
    ChargeOptions o;
    o.equalize = true;
    const Battery b = battery(p.id, pl.cells, pl.capacity_ah, false, false);
    const CheckResult r = ch.precheck(0, b, p, o, rest(pl.cells * 2.05f));
    CHECK(r.ok == (p.lead.equalize_allowed && p.lead.equalize.has_value()));
    // 48 V lead (24 cells) can reach above 60 V when compensated cold, or when equalizing.
    o.equalize = false;
    const Battery big = battery(p.id, 24, pl.capacity_ah, false, false);
    const CheckResult r24 = ch.precheck(0, big, p, o, rest(24 * 2.05f));
    CHECK(r24.ok == (24.0f * max_setpoint_v_cell(p) <= 60.0f));
  }
}

TEST(nickel_fast_charge_without_the_probe_is_refused) {
  for (size_t k = 0; k < builtin_profile_count(); ++k) {
    Profile p;
    REQUIRE(builtin_profile(k, p));
    if (p.method != ChargeMethod::nickel) continue;
    const Plan pl = plan_for(p);
    const Battery b = battery(p.id, pl.cells, pl.capacity_ah, false, false);
    Charger ch;
    ChargeOptions o;
    o.current_a = p.current.charge_c * pl.capacity_ah;  // above C/10, asked for explicitly
    CheckResult r = ch.precheck(0, b, p, o, rest(pl.cells * ocv_voltage(p.ocv, 0.3f)));
    CHECK(!r.ok);
    CHECK(std::strstr(r.message, "needs the temperature probe") != nullptr);
    // The default without the probe: C/10 at most.
    o.current_a.reset();
    r = ch.precheck(0, b, p, o, rest(pl.cells * ocv_voltage(p.ocv, 0.3f)));
    CHECK(r.ok);
    CHECK(r.i_charge_a <= p.nickel.probe_required_above_c * pl.capacity_ah + 1e-4f);
  }
}

TEST(storage_mode_where_a_profile_has_it) {
  int seen = 0;
  for (size_t k = 0; k < builtin_profile_count(); ++k) {
    Profile p;
    REQUIRE(builtin_profile(k, p));
    if (p.method != ChargeMethod::cccv || !p.cccv.storage_v) continue;
    ++seen;
    Plan pl = plan_for(p);
    pl.soc = 0.1f;
    ChargeOptions opt;
    opt.storage = true;
    const Run r = charge(p, pl, opt);
    REQUIRE(r.started);
    CHECK(r.outcome == ChargeOutcome::done);
    CHECK(r.max_v_set <= pl.cells * *p.cccv.storage_v + 1e-4f);
    if (r.outcome != ChargeOutcome::done) std::printf("  ^ profile %s\n", p.id);
    // Already above the storage voltage: refused (the supply cannot discharge).
    const Battery b = battery(p.id, pl.cells, pl.capacity_ah, pl.bms, false);
    Charger ch;
    const float v = pl.cells * (*p.cccv.storage_v + 0.5f * (p.cell.full_v - *p.cccv.storage_v));
    CHECK(!ch.precheck(0, b, p, opt, rest(v)).ok);
  }
  CHECK(seen >= 8);
}
