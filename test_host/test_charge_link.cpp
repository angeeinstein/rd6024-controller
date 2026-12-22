// The glue between the charge engine and the supply side (charge_link.h). A whole session through
// the psu loop is in test_charge_session.cpp.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <vector>

#include "battery_model.h"
#include "charge_link.h"
#include "charger.h"
#include "guard.h"
#include "modbus_master.h"
#include "poll_scheduler.h"
#include "rd_models.h"
#include "sim_rd60xx.h"
#include "testing.h"
#include "transport.h"

using namespace rdc;
using modbus::Result;

namespace {

const Model& rd6024() { return *model_by_name("RD6024"); }

SupplyState full_state() {
  SupplyState st;
  st.v_set = 16.8f;
  st.i_set = 2.5f;
  st.v_out = 15.9f;
  st.i_out = 2.49f;
  st.mode = OutputMode::cc;
  st.output = true;
  st.protection = Protection::none;
  st.battery_mode = true;
  st.v_battery = 15.85f;
  st.temp_ext_c = 27.0f;
  return st;
}

LinkSnapshot snap(const SupplyState& st, int64_t now = 10000) {
  LinkSnapshot s;
  s.state = &st;
  s.link = LinkState::ok;
  s.now_ms = now;
  s.status_read_ms = now - 200;
  s.battery_read_ms = now - 900;
  return s;
}

}  // namespace

// ---- make_measurement ----------------------------------------------------------------------------

TEST(measurement_on_the_battery_terminal_uses_register_33) {
  const SupplyState st = full_state();
  const Measurement m = make_measurement(snap(st), Terminal::battery);
  CHECK(m.link_ok);
  REQUIRE(m.v && m.i && m.mode && m.output_on && m.temp_c && m.v_set && m.i_set);
  CHECK_NEAR(*m.v, 15.85, 1e-5);  // the battery voltage, not the output voltage
  CHECK_NEAR(*m.i, 2.49, 1e-5);
  CHECK_EQ(*m.mode, OutputMode::cc);
  CHECK(*m.output_on);
  CHECK_NEAR(*m.temp_c, 27.0, 1e-5);
  CHECK_NEAR(*m.v_set, 16.8, 1e-5);
  CHECK(!m.protection_tripped);
  CHECK(!m.front_panel_change);
}

TEST(measurement_on_the_output_terminal_uses_the_output_voltage) {
  const SupplyState st = full_state();
  const Measurement m = make_measurement(snap(st), Terminal::output);
  REQUIRE(m.v);
  CHECK_NEAR(*m.v, 15.9, 1e-5);
  REQUIRE(m.temp_c);  // the probe is read on both terminals
}

TEST(stale_groups_leave_their_values_empty_never_zero) {
  const SupplyState st = full_state();
  LinkSnapshot s = snap(st);
  s.battery_read_ms = s.now_ms - 2600;  // one second past the battery limit
  Measurement m = make_measurement(s, Terminal::battery);
  CHECK(!m.v);
  CHECK(!m.temp_c);
  CHECK(m.i && m.output_on);  // the status block is still fresh
  s.status_read_ms = s.now_ms - 1600;
  m = make_measurement(s, Terminal::output);
  CHECK(!m.v && !m.i && !m.mode && !m.output_on && !m.v_set && !m.i_set);
  s.status_read_ms.reset();
  s.battery_read_ms.reset();  // never read
  m = make_measurement(s, Terminal::battery);
  CHECK(!m.v && !m.i && !m.temp_c);
}

TEST(no_link_means_no_values) {
  const SupplyState st = full_state();
  for (LinkState l : {LinkState::stale, LinkState::lost, LinkState::local, LinkState::none}) {
    LinkSnapshot s = snap(st);
    s.link = l;
    const Measurement m = make_measurement(s, Terminal::battery);
    CHECK(!m.link_ok);
    CHECK(!m.v && !m.i && !m.output_on);
  }
}

TEST(battery_mode_off_gives_no_battery_voltage) {
  SupplyState st = full_state();
  st.battery_mode = false;
  st.v_battery = 0.0f;  // what the register may hold without a battery: not a reading
  Measurement m = make_measurement(snap(st), Terminal::battery);
  CHECK(!m.v);
  st.battery_mode.reset();
  m = make_measurement(snap(st), Terminal::battery);
  CHECK(!m.v);
  st.battery_mode = true;
  st.v_battery.reset();  // the model was unknown when it was decoded
  m = make_measurement(snap(st), Terminal::battery);
  CHECK(!m.v);
}

TEST(protection_and_front_panel_flags) {
  SupplyState st = full_state();
  st.protection = Protection::ovp;
  LinkSnapshot s = snap(st);
  s.front_panel_change = true;
  Measurement m = make_measurement(s, Terminal::battery);
  CHECK(m.protection_tripped);
  CHECK(m.front_panel_change);
  st.protection = Protection::other;
  CHECK(make_measurement(snap(st), Terminal::battery).protection_tripped);
  st.protection.reset();  // not known: not a trip
  CHECK(!make_measurement(snap(st), Terminal::battery).protection_tripped);
}

TEST(nan_values_are_not_readings) {
  SupplyState st = full_state();
  st.v_battery = NAN;
  st.i_out = NAN;
  const Measurement m = make_measurement(snap(st), Terminal::battery);
  CHECK(!m.v);
  CHECK(!m.i);
}

// ---- rest_problem --------------------------------------------------------------------------------

TEST(rest_problem_names_what_is_missing) {
  SupplyState st = full_state();
  st.output = false;
  LinkSnapshot s = snap(st);
  CHECK(rest_problem(s, Terminal::battery) == nullptr);
  CHECK(rest_problem(s, Terminal::output) == nullptr);
  s.link = LinkState::local;
  CHECK(std::strstr(rest_problem(s, Terminal::battery), "Local mode") != nullptr);
  s.link = LinkState::lost;
  CHECK(std::strstr(rest_problem(s, Terminal::battery), "not answering") != nullptr);
  s = snap(st);
  s.battery_read_ms = s.now_ms - 5000;
  CHECK(std::strstr(rest_problem(s, Terminal::battery), "battery terminal") != nullptr);
  CHECK(rest_problem(s, Terminal::output) == nullptr);  // the output terminal needs no battery group
  s = snap(st);
  st.battery_mode = false;
  CHECK(std::strstr(rest_problem(s, Terminal::battery), "does not see a battery") != nullptr);
  st.battery_mode = true;
  st.output.reset();
  CHECK(std::strstr(rest_problem(s, Terminal::battery), "output state") != nullptr);
  s.status_read_ms.reset();
  CHECK(std::strstr(rest_problem(s, Terminal::battery), "fresh reading of the supply") != nullptr);
}

// ---- supply_caps, backstop ---------------------------------------------------------------------

TEST(supply_caps_from_the_model_and_the_limits) {
  Limits l;
  l.v_max = 30.0f;
  l.i_max = 30.0f;  // above the model: the model's rating applies
  l.p_max = 500.0f;
  const SupplyCaps c = supply_caps(rd6024(), l, 200.0f);
  CHECK_NEAR(c.v_max, 30.0, 1e-6);
  CHECK_NEAR(c.i_max, 24.0, 1e-6);
  REQUIRE(c.p_available);
  CHECK_NEAR(*c.p_available, 200.0, 1e-6);
  CHECK_NEAR(c.v_step, 0.01, 1e-7);
  CHECK_NEAR(c.i_step, 0.01, 1e-7);
  CHECK_NEAR(c.i_floor, 0.15, 1e-7);
  const SupplyCaps p = supply_caps(*model_by_name("RD6012P"), l, 0.0f);
  CHECK(!p.p_available);
  CHECK_NEAR(p.v_step, 0.001, 1e-7);
  CHECK_NEAR(p.i_step, 0.001, 1e-7);  // the coarser of the two current ranges
  CHECK_NEAR(ovp_ceiling(rd6024()), 62.0, 1e-4);
  CHECK_NEAR(ocp_ceiling(rd6024()), 25.2, 1e-4);
}

TEST(backstop_writes_ovp_and_ocp_and_lists_the_rest) {
  Backstop b;
  b.ovp_v = 17.1f;
  b.ocp_a = 2.8f;
  b.max_power_w = 46.0f;
  b.cutoff_current_a = 0.12f;
  b.cutoff_temp_c = 45.0f;
  BackstopWrite w = plan_backstop(b, 62.0f, 25.2f);
  REQUIRE(w.ovp_v && w.ocp_a);
  CHECK_NEAR(*w.ovp_v, 17.1, 1e-5);
  CHECK_NEAR(*w.ocp_a, 2.8, 1e-5);
  const char* names[3] = {};
  REQUIRE(backstop_not_set_names(w.not_set, names, 3) == 3);
  CHECK_EQ(names[0], "max_power_w");
  CHECK_EQ(names[1], "cutoff_current_a");
  CHECK_EQ(names[2], "cutoff_temp_c");
  // Output terminal: no cut-off temperature wanted; the cut-off current ("lowest") still is.
  b.cutoff_temp_c.reset();
  b.cutoff_current_a.reset();
  w = plan_backstop(b, 62.0f, 25.2f);
  CHECK_EQ(backstop_not_set_names(w.not_set, names, 3), 2u);
  CHECK_EQ(names[1], "cutoff_current_a");
  // Above the ceilings: clamped down (stricter), never above.
  b.ovp_v = 64.0f;
  b.ocp_a = 30.0f;
  w = plan_backstop(b, 62.0f, 25.2f);
  CHECK_NEAR(*w.ovp_v, 62.0, 1e-5);
  CHECK_NEAR(*w.ocp_a, 25.2, 1e-5);
  // Nothing to write without values.
  b.ovp_v = 0;
  b.ocp_a = NAN;
  w = plan_backstop(b, 62.0f, 25.2f);
  CHECK(!w.ovp_v && !w.ocp_a);
  CHECK_EQ(backstop_not_set_names(w.not_set, names, 1), 1u);  // respects max
}

TEST(changed_setpoints_drops_what_is_already_in_effect) {
  Setpoints want;
  want.v_set = 16.8f;
  want.i_set = 2.5f;
  want.on = true;
  Setpoints cur;
  cur.v_set = 16.8f;
  cur.i_set = 1.25f;
  cur.on = true;
  Setpoints d = changed_setpoints(want, cur, 0.01f, 0.01f);
  CHECK(!d.v_set);
  REQUIRE(d.i_set);
  CHECK_NEAR(*d.i_set, 2.5, 1e-6);
  CHECK(!d.on);
  cur.v_set.reset();  // not known: written
  cur.on = false;
  d = changed_setpoints(want, cur, 0.01f, 0.01f);
  CHECK(d.v_set && d.on && *d.on);
  CHECK(!off_only(d));
  // Switching off: only "off", whatever the voltage and current say.
  Setpoints end = want;
  end.on = false;
  end.i_set = 9.0f;
  cur.on = true;
  d = changed_setpoints(end, cur, 0.01f, 0.01f);
  CHECK(off_only(d));
  cur.on = false;  // already off: nothing to write
  d = changed_setpoints(end, cur, 0.01f, 0.01f);
  CHECK(!d.v_set && !d.i_set && !d.on);
  Setpoints off;
  off.on = false;
  CHECK(off_only(off));
  off.v_set = 1.0f;
  CHECK(!off_only(off));
}

TEST(api_names) {
  CHECK_EQ(phase_key(ChargePhase::float_charge), "float");
  CHECK_EQ(phase_key(ChargePhase::top_off), "top_off");
  CHECK_EQ(phase_key(ChargePhase::cc), "cc");
  CHECK_EQ(phase_key(ChargePhase::aborted), "aborted");
  CHECK_EQ(outcome_key(ChargeOutcome::running), "running");
  CHECK_EQ(outcome_key(ChargeOutcome::done), "done");
}

// ---- SessionTracker ------------------------------------------------------------------------------

TEST(session_summary_from_the_status_and_the_tracker) {
  SessionTracker t;
  t.begin(1'800'000'000'000LL, "li-ion-nmc-4v20", 14.8f);
  Measurement m;
  m.v = 15.5f;
  m.temp_c = 29.0f;
  t.observe(m);
  m.v.reset();  // a missing reading changes nothing
  m.temp_c = 31.0f;
  t.observe(m);
  m.v = 16.79f;
  m.temp_c = 30.0f;
  t.observe(m);
  ChargeStatus st;
  st.outcome = ChargeOutcome::done;
  st.done = DoneReason::current;
  st.elapsed_ms = 5'400'000;
  st.ah = 3.21f;
  st.wh = 52.1f;
  st.soc_start = 0.31f;
  st.ir_ohm = 0.042f;
  st.ir_uncertainty_ohm = 0.004f;
  st.i_charge_a = 2.5f;
  st.v_final_v = 16.8f;
  std::strcpy(st.text, "Charged.");
  const SessionSummary s = t.finish(st, 1'800'005'400'000LL);
  CHECK_EQ(s.started_unix_ms, 1'800'000'000'000LL);
  CHECK_EQ(s.ended_unix_ms, 1'800'005'400'000LL);
  CHECK_EQ(s.duration_ms, 5'400'000);
  CHECK_EQ(s.profile_id, "li-ion-nmc-4v20");
  CHECK_EQ(s.outcome, ChargeOutcome::done);
  CHECK_EQ(s.done, DoneReason::current);
  CHECK_EQ(s.text, "Charged.");
  REQUIRE(s.v_start && s.v_end && s.temp_max && s.soc_start && s.ir_ohm && s.ir_unc_ohm);
  CHECK_NEAR(*s.v_start, 14.8, 1e-5);
  CHECK_NEAR(*s.v_end, 16.79, 1e-5);
  CHECK_NEAR(*s.temp_max, 31.0, 1e-5);
  CHECK_NEAR(s.ah, 3.21, 1e-5);
  CHECK_NEAR(s.i_charge, 2.5, 1e-6);
}

TEST(session_summary_without_a_clock_or_readings) {
  SessionTracker t;
  t.begin(0, "lead-agm", std::nullopt);
  ChargeStatus st;
  st.outcome = ChargeOutcome::aborted;
  st.abort = AbortReason::stop;
  st.elapsed_ms = 60'000;
  SessionSummary s = t.finish(st, 0);
  CHECK_EQ(s.started_unix_ms, 0);
  CHECK_EQ(s.ended_unix_ms, 0);
  CHECK(!s.v_start && !s.v_end && !s.temp_max && !s.ir_ohm && !s.ir_unc_ohm && !s.soc_start);
  // The clock was set during the session: the start follows from the end and the length.
  s = t.finish(st, 1'800'000'060'000LL);
  CHECK_EQ(s.started_unix_ms, 1'800'000'000'000LL);
  // The tracker is a blob for NVS: a copy behaves the same.
  SessionTracker copy;
  std::memcpy(static_cast<void*>(&copy), &t, sizeof t);
  CHECK(copy.active());
  CHECK_EQ(copy.profile_id(), "lead-agm");
  t.clear();
  CHECK(!t.active());
}

// ---- decide_resume -----------------------------------------------------------------------------

TEST(resume_needs_the_clock_before_and_after_the_reboot) {
  ResumeInputs in;
  in.saved_unix_ms = 0;  // clock not set before the reboot
  in.now_unix_ms = 1'800'000'000'000LL;
  in.readings_ready = true;
  ResumeDecision d = decide_resume(in);
  CHECK_EQ(d.step, ResumeStep::refuse);
  CHECK(std::strstr(d.text, "not set before the reboot") != nullptr);

  in.saved_unix_ms = 1'800'000'000'000LL - 90'000;
  in.now_unix_ms = 0;  // not set yet
  in.uptime_ms = 30'000;
  CHECK_EQ(decide_resume(in).step, ResumeStep::wait);
  in.uptime_ms = 60'000;  // the 60 s are over
  d = decide_resume(in);
  CHECK_EQ(d.step, ResumeStep::refuse);
  CHECK(std::strstr(d.text, "within 60 s after the reboot") != nullptr);

  in.now_unix_ms = 1'800'000'000'000LL;
  in.uptime_ms = 20'000;
  d = decide_resume(in);
  CHECK_EQ(d.step, ResumeStep::resume);
  REQUIRE(d.off_ms);
  CHECK_EQ(*d.off_ms, 90'000);  // from the last save, on the wall clock

  in.now_unix_ms = in.saved_unix_ms - 1;  // the clock went backwards
  CHECK_EQ(decide_resume(in).step, ResumeStep::refuse);
}

TEST(resume_waits_for_the_readings_up_to_the_same_60_s) {
  ResumeInputs in;
  in.saved_unix_ms = 1'800'000'000'000LL;
  in.now_unix_ms = 1'800'000'030'000LL;
  in.uptime_ms = 5'000;
  in.readings_ready = false;
  CHECK_EQ(decide_resume(in).step, ResumeStep::wait);
  in.uptime_ms = 61'000;  // then the engine decides on what there is (and refuses without a link)
  const ResumeDecision d = decide_resume(in);
  CHECK_EQ(d.step, ResumeStep::resume);
  CHECK_EQ(*d.off_ms, 30'000);
}

TEST(status_of_a_stored_session_that_is_not_continued) {
  SessionState saved;
  saved.elapsed_ms = 1'800'000;
  saved.ah = 0.9f;
  saved.wh = 14.0f;
  saved.soc_start = 0.3f;
  saved.ir_count = 2;
  saved.ir_ohm = 0.05f;
  saved.ir_unc = 0.01f;
  saved.i_charge = 2.0f;
  saved.v_final = 16.8f;
  const ChargeStatus st = status_from_saved(saved, AbortReason::resume_refused, "The charge was not resumed: x.");
  CHECK_EQ(st.outcome, ChargeOutcome::aborted);
  CHECK_EQ(st.abort, AbortReason::resume_refused);
  CHECK_EQ(st.elapsed_ms, 1'800'000);
  CHECK_NEAR(st.ah, 0.9, 1e-6);
  REQUIRE(st.soc_start && st.ir_ohm && st.ir_uncertainty_ohm);
  CHECK_NEAR(*st.ir_ohm, 0.05, 1e-6);
  CHECK_EQ(st.text, "The charge was not resumed: x.");
  SessionState none;  // NaN = not known
  const ChargeStatus st2 = status_from_saved(none, AbortReason::resume_refused, nullptr);
  CHECK(!st2.soc_start && !st2.ir_ohm);
  CHECK_EQ(st2.text, "");
}

TEST(parse_utc_iso8601_as_browsers_send_it) {
  CHECK_EQ(*parse_utc_iso8601("1970-01-01T00:00:00Z"), 0);
  CHECK_EQ(*parse_utc_iso8601("2026-12-18T10:00:00Z"), 1797588000000LL);
  CHECK_EQ(*parse_utc_iso8601("2026-12-18T10:00:00.250Z"), 1797588000250LL);
  CHECK_EQ(*parse_utc_iso8601("2026-12-18T11:30:00+01:30"), 1797588000000LL);
  CHECK_EQ(*parse_utc_iso8601("2026-12-18T05:00:00-05:00"), 1797588000000LL);
  CHECK_EQ(*parse_utc_iso8601("2028-02-29T00:00:00Z"), 1835395200000LL);
  CHECK(!parse_utc_iso8601("2027-02-29T00:00:00Z"));  // not a leap year
  CHECK(!parse_utc_iso8601("2026-12-18T10:00:00"));   // no zone: ambiguous
  CHECK(!parse_utc_iso8601("2026-12-18"));
  CHECK(!parse_utc_iso8601("2026-13-01T00:00:00Z"));
  CHECK(!parse_utc_iso8601("2026-12-18T10:00:00Zjunk"));
  CHECK(!parse_utc_iso8601("tomorrow"));
  CHECK(!parse_utc_iso8601(nullptr));
}

// ---- probe range, battery mode, front panel ------------------------------------------------------

TEST(a_probe_value_the_supply_cannot_mean_is_missing) {
  SupplyState st = full_state();
  for (float bad : {-41.0f, 126.0f, 400.0f, -273.0f}) {
    st.temp_ext_c = bad;
    CHECK(!make_measurement(snap(st), Terminal::battery).temp_c);
  }
  for (float ok : {-40.0f, 0.0f, 125.0f}) {
    st.temp_ext_c = ok;
    REQUIRE(make_measurement(snap(st), Terminal::battery).temp_c);
  }
}

TEST(battery_mode_off_is_flagged_on_the_battery_terminal_only) {
  SupplyState st = full_state();
  CHECK(!make_measurement(snap(st), Terminal::battery).battery_mode_off);
  st.battery_mode = false;
  CHECK(make_measurement(snap(st), Terminal::battery).battery_mode_off);
  CHECK(!make_measurement(snap(st), Terminal::output).battery_mode_off);
  LinkSnapshot s = snap(st);
  s.battery_read_ms = s.now_ms - 5000;  // stale: not known, so not flagged
  CHECK(!make_measurement(s, Terminal::battery).battery_mode_off);
  st.battery_mode.reset();
  CHECK(!make_measurement(snap(st), Terminal::battery).battery_mode_off);
}

TEST(front_panel_changes_and_what_an_engine_sees) {
  SupplyState a = full_state();
  SupplyState b = a;
  CHECK_EQ(detect_front_panel(a, b).kind, PanelChange::none);
  b.output = false;
  FrontPanel f = detect_front_panel(a, b);
  CHECK_EQ(f.kind, PanelChange::output_off);
  CHECK_EQ(f.text, "The output was switched off at the supply itself.");
  // The supply's own cut-off switches the output off: the charger decides about that itself.
  CHECK(!front_panel_counts_for_engine(PanelChange::output_off));
  CHECK_EQ(detect_front_panel(b, a).kind, PanelChange::output_on);
  CHECK(front_panel_counts_for_engine(PanelChange::output_on));
  b = a;
  b.v_set = 12.0f;
  f = detect_front_panel(a, b);
  CHECK_EQ(f.kind, PanelChange::v_set);
  CHECK_EQ(f.text, "The voltage setpoint was changed to 12.0 V at the supply itself.");
  CHECK(front_panel_counts_for_engine(PanelChange::v_set));
  b = a;
  b.i_set = 1.0f;
  CHECK_EQ(detect_front_panel(a, b).kind, PanelChange::i_set);
  CHECK(front_panel_counts_for_engine(PanelChange::i_set));
  b.i_set.reset();  // not known in one read: no change
  CHECK_EQ(detect_front_panel(a, b).kind, PanelChange::none);
}

TEST(which_failed_writes_end_a_charge) {
  CHECK(charge_relevant_write(reg::kVSet, 2));
  CHECK(charge_relevant_write(reg::kISet, 1));
  CHECK(charge_relevant_write(reg::kOutput, 1));
  CHECK(charge_relevant_write(reg::kPreset, 1));
  CHECK(charge_relevant_write(reg::kPresetsFirst + 2, 2));
  CHECK(charge_relevant_write(reg::kPresetsFirst + 3, 1));
  CHECK(!charge_relevant_write(reg::kYear, 6));        // clock sync
  CHECK(!charge_relevant_write(reg::kTakeOk, 1));      // settings
  CHECK(!charge_relevant_write(reg::kBacklight, 1));
  CHECK(!charge_relevant_write(reg::kPresetsFirst + 4, 4));  // preset M1
  CHECK(!charge_relevant_write(reg::kPresetsFirst, 2));      // M0 V/I only
  CHECK(!charge_relevant_write(reg::kVSet, 0));
}

TEST(only_a_failed_clock_write_leaves_the_queue_alone) {
  CHECK(clock_only_write(reg::kYear, 6));
  CHECK(clock_only_write(reg::kYear + 5, 1));
  CHECK(!clock_only_write(reg::kYear, 7));
  CHECK(!clock_only_write(reg::kYear - 1, 2));
  CHECK(!clock_only_write(reg::kYear, 0));
  CHECK(!clock_only_write(reg::kOutput, 1));
  CHECK(!clock_only_write(reg::kPresetsFirst + 2, 2));
}

TEST(only_a_lowered_limit_counts) {
  Limits a{60.0f, 24.0f, 1440.0f};
  Limits b = a;
  CHECK(!limits_lowered(a, b));
  b.i_max = 30.0f;  // raised (or a removed limit)
  CHECK(!limits_lowered(a, b));
  b = a;
  b.p_max = 100.0f;
  CHECK(limits_lowered(a, b));
  b = a;
  b.v_max = 12.0f;
  CHECK(limits_lowered(a, b));
}
