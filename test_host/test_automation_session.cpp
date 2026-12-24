// An automation run (automation_session.h) through the same loop the firmware's psu task runs:
// scheduler -> Modbus master -> simulated RD6024 with a load -> state cache -> AutomationSession
// -> sequencer / regulator -> guard (Source::sequence) -> write queue, with the end read back.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

#include "auto_station.h"
#include "sim_loads.h"
#include "testing.h"

using namespace rdc;
using autotest::program_of;
using autotest::Station;

namespace {

Program P(const char* json) {
  Program p;
  if (!program_of(json, p)) std::printf("    (program refused)\n");
  return p;
}

Program example(const char* file) {
  std::ifstream in(std::string(RDC_PROGRAMS_DIR) + "/" + file);
  std::stringstream ss;
  ss << in.rdbuf();
  Program p;
  if (!program_of(ss.str().c_str(), p)) std::printf("    (%s refused)\n", file);
  return p;
}

const char* kLong = R"({"format": 1, "name": "long", "max_duration_s": 600, "steps": [
    {"set": {"v": 5, "i": 1, "on": true}}, {"hold": {"time_s": 300}}]})";

// A station with a long program running for 3 s.
struct Running {
  Station s;
  Running() {
    const AutoCheck r = s.start(P(kLong));
    if (!r.ok) std::printf("    start refused: %s\n", r.message);
    s.loop_for(3000);
  }
};

}  // namespace

// ---- whole programs -------------------------------------------------------------------------------

TEST(a_program_with_ramp_hold_wait_until_and_repeat_runs_to_its_end) {
  Station s;
  s.sim.internal_load().set_ohms(10.0f);
  const Program p = P(R"({"format": 1, "name": "mixed", "max_duration_s": 300, "steps": [
      {"set": {"v": 0, "i": 2, "on": true}},
      {"ramp": {"v": 10, "rate": 2}},
      {"wait_until": {"what": "i", "above": 0.95, "for_s": 1, "timeout_s": 10}},
      {"repeat": {"times": 3, "steps": [{"set": {"v": 6}}, {"hold": {"time_s": 2}}, {"set": {"v": 8}}, {"hold": {"time_s": 2}}]}},
      {"hold": {"time_s": 1}}]})");
  const AutoCheck r = s.start(p);
  REQUIRE(r.ok);
  CHECK(std::strstr(r.message, "\"mixed\": 9 steps, up to 10.0 V and 2.0 A, at most 5 min.") != nullptr);
  CHECK_EQ(s.guard.owner(), Source::sequence);
  CHECK_EQ(s.markers_saved, 1);  // stored before anything was written
  CHECK(s.wire.empty());
  REQUIRE(s.run_to_idle(60000));
  CHECK_EQ(s.session.status().outcome, AutoOutcome::done);
  CHECK_EQ(s.session.status().end, AutoEnd::finished);
  CHECK(!s.output());
  CHECK_EQ(s.guard.owner(), Source::manual);
  CHECK_EQ(s.markers_erased, 1);
  CHECK(s.saw_event("program_started", EventLevel::info));
  CHECK(s.saw_event("program_done", EventLevel::info));
  // On the wire: the ramp rose in 10 mV steps up to 10 V, at most 2 writes a second (5 on a fast
  // bus), then 6, 8 V three times.
  std::vector<uint16_t> v;
  std::vector<int64_t> t;
  for (const Station::Wire& w : s.wire)
    if (w.reg == reg::kVSet) {
      v.push_back(w.value);
      t.push_back(w.t);
    }
  REQUIRE(v.size() > 10);
  size_t k = 1;
  while (k < v.size() && v[k] > v[k - 1]) ++k;
  CHECK_EQ(v[k - 1], 1000);  // 10.00 V
  for (size_t j = 1; j < k; ++j) CHECK(t[j] - t[j - 1] >= (rdtest::wide_bench() ? kAutoWriteGapFastMs : kAutoWriteGapMs));
  const uint16_t tail[] = {600, 800, 600, 800, 600, 800};
  REQUIRE(v.size() - k == 6);
  for (size_t j = 0; j < 6; ++j) CHECK_EQ(v[k + j], tail[j]);
}

// 1 to 5 V in 6 s, as in the test on the real supply (2026-12-23), where the voltage climbed 0.38 V
// every 0.57 s. With wide reads a write follows each confirmed one; the readings and the clock go on.
TEST(a_ramp_on_a_fast_bus_takes_fine_steps_and_the_readings_go_on) {
  Station s;
  REQUIRE(s.start(P(R"({"format": 1, "name": "ramp", "max_duration_s": 60, "steps": [
      {"set": {"v": 1, "i": 0.5, "on": true}}, {"hold": {"time_s": 1}},
      {"ramp": {"v": 5, "time_s": 6}}, {"hold": {"time_s": 1}}]})")).ok);
  int64_t oldest_status = 0, oldest_temp = 0, clock_was = -1;
  int clocks = 0;
  while (s.session.running() && s.clock.now_ms() < 60000) {
    s.loop_for(20);
    oldest_status = std::max(oldest_status, s.clock.now_ms() - *s.status_ms);
    oldest_temp = std::max(oldest_temp, s.clock.now_ms() - *s.temperature_ms);
    if (s.clock_ms != clock_was) clock_was = s.clock_ms, ++clocks;
  }
  REQUIRE(s.run_to_idle(5000));
  CHECK_EQ(s.session.status().outcome, AutoOutcome::done);
  std::vector<uint16_t> v;
  std::vector<int64_t> t;
  for (const Station::Wire& w : s.wire)
    if (w.reg == reg::kVSet) v.push_back(w.value), t.push_back(w.t);
  REQUIRE(v.size() > 5);
  CHECK_EQ(v.front(), 100);
  CHECK_EQ(v.back(), 500);
  int widest = 0;
  for (size_t k = 2; k < v.size(); ++k) widest = std::max(widest, v[k] - v[k - 1]);
  const int64_t took = t.back() - t[1];
  CHECK(took > 5000 && took < 7000);  // the ramp keeps its time
  if (rdtest::wide_bench()) {
    CHECK(v.size() >= 18);
    CHECK(widest <= 27);  // hundredths of a volt; the clock's or the settings' read makes one step longer
    CHECK(oldest_status < 700);
    CHECK(oldest_temp < 700);
    CHECK(clocks >= 2);  // 8 s: the clock is read every 3 s or a little more
  } else {
    CHECK(v.size() <= 14);  // short reads: the half second stays, the slow groups need the rest
  }
}

// The real supply's times: a write and a slow group's read together take about 250 ms, so a tick comes
// without a new reading, with a write on its way, about once a second. A stop condition's time goes on.
TEST(a_stop_condition_with_a_time_fires_during_a_ramp_at_every_answer_time) {
  for (const int64_t latency_us : {40'000, 95'000, 100'000, 105'000, 110'000, 120'000}) {
    for (const char* for_s : {"0.5", "1", "2"}) {
      Station s;
      s.transport.set_latency_us(latency_us);
      s.sim.internal_load().set_ohms(10.0f);
      const std::string json = std::string(R"({"format": 1, "name": "stop", "max_duration_s": 120, "steps": [
          {"set": {"v": 1, "i": 5, "on": true}}, {"ramp": {"v": 20, "rate": 0.5}}],
          "stop_if": [{"what": "i", "above": 0.5, "for_s": )") + for_s + "}]}";
      REQUIRE(s.start(P(json.c_str())).ok);
      REQUIRE(s.run_to_idle(60000));
      CHECK_EQ(s.session.status().end, AutoEnd::stop_condition);
      // 0.5 A is 5 V; then the time at 0.5 V/s, and at most a second for the readings and the ramp's steps.
      CHECK_NEAR(s.v_set(), 5.3 + 0.5 * std::atof(for_s), 0.5);
    }
  }
}

// Errors on the line (back-off): the half second between writes is back.
TEST(a_ramp_writes_less_often_while_the_line_has_errors) {
  Station s;
  REQUIRE(s.start(P(R"({"format": 1, "name": "ramp", "max_duration_s": 60, "steps": [
      {"set": {"v": 1, "i": 0.5, "on": true}}, {"ramp": {"v": 9, "time_s": 12}}]})")).ok);
  s.loop_for(3000);
  int64_t last = -1;
  size_t slow = 0;
  for (int k = 0; k < 6; ++k) {
    s.transport.corrupt_next(1);
    s.loop_for(150);
    const size_t from = s.wire.size();
    s.loop_for(650);
    if (s.sched.fast_bus()) continue;
    for (size_t w = from; w < s.wire.size(); ++w) {
      if (s.wire[w].reg != reg::kVSet) continue;
      if (last >= 0 && w > from) CHECK(s.wire[w].t - last >= kAutoWriteGapMs);
      last = s.wire[w].t;
      ++slow;
    }
  }
  CHECK(slow > 0);
  CHECK(s.session.running());
}

TEST(a_voltage_sweep_of_a_resistor_gives_ohms_law) {
  Station s;
  s.sim.internal_load().set_ohms(10.0f);
  SweepSpec sw;
  sw.from = 1;
  sw.to = 10;
  sw.step = 1;
  sw.limit = 2;
  Program p;
  char why[160];
  REQUIRE(build_sweep(sw, p, why, sizeof why));
  REQUIRE(s.start(p).ok);
  REQUIRE(s.run_to_idle(120000));
  CHECK_EQ(s.session.status().end, AutoEnd::finished);
  const ResultTable& t = s.session.results();
  REQUIRE(t.count == 10);
  for (size_t k = 0; k < t.count; ++k) {
    const ResultRow& r = t.rows[k];
    const float v = 1.0f + static_cast<float>(k);
    CHECK_NEAR(r.v_set, v, 1e-5);
    CHECK_NEAR(r.i_set, 2.0, 1e-5);
    CHECK_NEAR(r.v, v, 0.011);
    CHECK_NEAR(r.i, v / 10.0f, 0.011);  // the RD6024's 10 mA resolution
    CHECK_NEAR(r.p, v * v / 10.0f, 0.15);
    CHECK_EQ(r.samples, 3);
    CHECK(!r.cc);
    CHECK(!r.at_stop);
  }
  CHECK(!s.output());
}

TEST(a_voltage_sweep_of_an_led_stops_at_compliance) {
  Station s;
  DiodeLoad led = DiodeLoad::power_led();
  s.sim.set_load(&led);
  const Program p = example("led-iv-sweep.json");
  REQUIRE(s.start(p).ok);
  REQUIRE(s.run_to_idle(120000));
  CHECK_EQ(s.session.status().outcome, AutoOutcome::done);
  CHECK_EQ(s.session.status().end, AutoEnd::stop_condition);
  const ResultTable& t = s.session.results();
  REQUIRE(t.count >= 5);
  // Every point follows the diode (within the 10 mA resolution); the current rises with V.
  for (size_t k = 0; k + 1 < t.count; ++k) {
    const ResultRow& r = t.rows[k];
    CHECK(!r.at_stop);
    CHECK_NEAR(r.i, led.current_at(r.v_set), 0.011);
    if (k > 0) CHECK(r.i >= t.rows[k - 1].i - 1e-6f);
  }
  // The last row is the reading that ended it: at the 0.4 A limit, or above 0.35 A.
  const ResultRow& last = t.rows[t.count - 1];
  CHECK(last.at_stop);
  CHECK(last.cc || last.i > 0.35f);
  CHECK(last.v_set < 3.4f);  // it stopped before the end of the sweep
  CHECK(led.current_at(last.v_set) > 0.35);
  CHECK(!s.output());
  CHECK(s.saw_text("Ended because of"));
}

TEST(the_lowest_start_voltage_example_finds_the_diode_knee) {
  Station s;
  DiodeLoad led = DiodeLoad::power_led();
  s.sim.set_load(&led);
  REQUIRE(s.start(example("lowest-start-voltage.json")).ok);
  REQUIRE(s.run_to_idle(120000));
  CHECK_EQ(s.session.status().end, AutoEnd::stop_condition);
  REQUIRE(s.session.results().count == 1);
  const ResultRow& r = s.session.results().rows[0];
  CHECK(r.at_stop);
  // The LED passes 0.2 A at about 2.92 V; the ramp's answer is at most about 0.2 V above.
  double knee = 0;
  for (double v = 2.0; v < 4.0; v += 0.001)
    if (led.current_at(v) > 0.2) {
      knee = v;
      break;
    }
  CHECK(r.v_set >= knee - 0.01);
  CHECK(r.v_set <= knee + 0.25);
}

TEST(the_soft_start_example_leaves_the_output_on_in_manual_control) {
  Station s;
  s.sim.internal_load().set_ohms(20.0f);
  REQUIRE(s.start(example("soft-start-12v.json")).ok);
  REQUIRE(s.run_to_idle(30000));
  CHECK_EQ(s.session.status().outcome, AutoOutcome::done);
  s.loop_for(1000);
  CHECK(s.output());
  CHECK_NEAR(s.v_set(), 12.0, 1e-4);
  CHECK_NEAR(s.i_set(), 2.0, 1e-4);
  CHECK_EQ(s.guard.owner(), Source::manual);
  CHECK_EQ(s.stop_writes, 0);  // no off at the end
  CHECK_EQ(s.markers_erased, 1);
}

TEST(the_burn_in_example_cycles_and_aborts_when_the_probe_gets_hot) {
  Station s;
  s.sim.internal_load().set_ohms(10.0f);
  s.sim.set_external_temp_c(30.0f);
  s.loop_for(3000);  // a fresh probe reading
  const AutoCheck r = s.start(example("burn-in-cycle.json"));
  REQUIRE(r.ok);
  CHECK(s.probe_fast_on);  // the probe is read at 1 Hz while a condition needs it
  // The first on/off cycles: on for 50 s, off for 10 s.
  s.loop_for(30000);
  CHECK(s.output());
  s.loop_for(30000);
  CHECK(!s.output());
  s.loop_for(10000);
  CHECK(s.output());
  CHECK(s.session.running());
  s.sim.set_external_temp_c(75.0f);
  s.loop_for(5000);
  CHECK_EQ(s.session.status().end, AutoEnd::abort_condition);
  CHECK(s.saw_event("program_aborted", EventLevel::alarm));
  CHECK(s.saw_text("the probe temperature above 70.0"));
  s.loop_for(2000);
  CHECK(!s.output());
  CHECK(!s.probe_fast_on);
}

// ---- STOP, the front panel, the link, writes -------------------------------------------------------

TEST(stop_ends_a_program_and_the_off_is_read_back) {
  Running r;
  Station& s = r.s;
  REQUIRE(s.session.running());
  REQUIRE(s.output());
  s.guard.stop();  // as psu_service_stop() leaves it
  s.sched.request_stop();
  s.loop_for(2000);
  CHECK_EQ(s.session.status().end, AutoEnd::stop);
  CHECK_EQ(s.session.mode(), AutomationSession::Mode::idle);
  CHECK(!s.output());
  CHECK(s.saw_event("program_aborted", EventLevel::warning));  // a stop is a warning
}

TEST(output_off_from_the_web_ends_a_program) {
  Running r;
  Station& s = r.s;
  s.session.abort(s, s.clock.now_ms(), AutoEnd::stop, "Stopped from the web.");
  s.loop_for(2000);
  CHECK_EQ(s.session.mode(), AutomationSession::Mode::idle);
  CHECK(!s.output());
  CHECK_EQ(s.guard.owner(), Source::manual);
  CHECK(!s.guard.stop_latched());
}

TEST(a_front_panel_change_ends_a_program) {
  Running r;
  Station& s = r.s;
  s.sim.set_reg(reg::kVSet, 300);  // someone turned the voltage knob to 3 V
  s.loop_for(2000);
  CHECK_EQ(s.session.status().end, AutoEnd::front_panel);
  CHECK(s.saw_event("program_aborted", EventLevel::alarm));
  s.loop_for(2000);
  CHECK(!s.output());
  CHECK_EQ(s.session.mode(), AutomationSession::Mode::idle);
}

TEST(the_output_switched_off_at_the_supply_ends_a_program) {
  Running r;
  Station& s = r.s;
  s.sim.set_reg(reg::kOutput, 0);
  s.loop_for(2000);
  CHECK_EQ(s.session.status().end, AutoEnd::output_off);
}

TEST(link_loss_ends_a_program_after_5_s_and_the_off_waits_for_the_link) {
  Running r;
  Station& s = r.s;
  s.dead = true;
  s.loop_for(4000);
  CHECK(s.session.running());  // not yet
  s.loop_for(4000);
  CHECK_EQ(s.session.status().end, AutoEnd::link_lost);
  CHECK_EQ(s.session.mode(), AutomationSession::Mode::ending);
  CHECK(s.sched.stop_pending());
  CHECK_EQ(s.guard.owner(), Source::sequence);  // still owned
  CHECK_EQ(s.markers_erased, 0);
  CHECK(s.output());  // the supply has not got it yet
  s.dead = false;
  s.loop_for(3000);
  CHECK(!s.output());
  CHECK_EQ(s.session.mode(), AutomationSession::Mode::idle);
  CHECK_EQ(s.markers_erased, 1);
}

TEST(an_off_never_confirmed_latches_stop_and_keeps_the_marker) {
  Running r;
  Station& s = r.s;
  s.dead = true;
  s.loop_for(6000 + AutomationSession::kEndConfirmMs + 2000);
  CHECK(s.saw_event("program_off_unconfirmed", EventLevel::alarm));
  CHECK(s.guard.stop_latched());
  CHECK_EQ(s.session.mode(), AutomationSession::Mode::idle);
  CHECK_EQ(s.markers_erased, 0);  // a reboot would still find it and switch off
  s.dead = false;
  s.loop_for(2000);
  CHECK(!s.output());
  CHECK_EQ(s.markers_erased, 1);
}

TEST(a_failed_setpoint_write_ends_a_program) {
  Station s;
  REQUIRE(s.start(P(R"({"format": 1, "name": "ramp", "max_duration_s": 120, "steps": [
      {"set": {"v": 0, "i": 1, "on": true}}, {"ramp": {"v": 10, "rate": 1}}]})")).ok);
  s.loop_for(3000);
  REQUIRE(s.session.running());
  s.refuse_setpoint_writes = 3;  // the next ramp write fails three times: the scheduler drops it
  s.loop_for(3000);
  CHECK_EQ(s.session.status().end, AutoEnd::external);
  CHECK(std::strstr(s.session.status().text, "A write to the supply failed") != nullptr);
  s.loop_for(3000);
  CHECK(!s.output());
  CHECK_EQ(s.session.mode(), AutomationSession::Mode::idle);
}

TEST(a_setpoint_the_program_did_not_command_ends_it) {
  Running r;
  Station& s = r.s;
  // The supply holds another current with no front-panel report (a write lost after the overlay
  // gave it up).
  s.sim.set_reg(reg::kISet, 50);
  s.wrote_since_read = true;
  s.loop_for(2000);
  CHECK_EQ(s.session.status().end, AutoEnd::external);
  CHECK(std::strstr(s.session.status().text, "The supply holds 5.00 V and 0.50 A, not the 5.00 V and 1.00 A") != nullptr);
}

TEST(a_lowered_limit_ends_a_program) {
  // The guard refuses the ramp's next write above the new limit.
  Station s;
  REQUIRE(s.start(P(R"({"format": 1, "name": "ramp", "max_duration_s": 120, "steps": [
      {"set": {"v": 0, "i": 1, "on": true}}, {"ramp": {"v": 20, "rate": 2}}]})")).ok);
  s.loop_for(3000);
  REQUIRE(s.session.running());
  s.guard.set_limits(8.0f, std::nullopt, std::nullopt, s.current());
  s.loop_for(6000);
  CHECK_EQ(s.session.status().end, AutoEnd::external);
  CHECK(s.saw_event("setpoint_refused", EventLevel::warning));
  CHECK(s.saw_text("A setpoint was refused"));
  s.loop_for(2000);
  CHECK(!s.output());
  // PUT /api/limits ends it at once, as for a charge (the firmware calls abort()).
  Running r;
  r.s.session.abort(r.s, r.s.clock.now_ms(), AutoEnd::external, "The limits were changed during the run; it stopped.");
  r.s.loop_for(2000);
  CHECK(!r.s.output());
  CHECK(r.s.saw_text("The limits were changed"));
}

TEST(a_program_above_the_limits_or_with_the_output_on_does_not_start) {
  Station s;
  s.guard.set_limits(10.0f, std::nullopt, std::nullopt, s.current());
  AutoCheck r = s.start(P(R"({"format": 1, "name": "x", "max_duration_s": 60, "steps": [{"set": {"v": 12, "i": 1, "on": true}}, {"hold": {"time_s": 1}}]})"));
  CHECK(!r.ok);
  CHECK(std::strstr(r.message, "12.0 V is above the voltage limit of 10.0 V") != nullptr);
  CHECK_EQ(s.guard.owner(), Source::manual);  // given back
  s.sim.set_reg(reg::kOutput, 1);
  s.loop_for(1000);
  r = s.start(P(kLong));
  CHECK(!r.ok);
  CHECK(std::strstr(r.message, "The output is on") != nullptr);
  // A probe condition without a probe reading.
  Station t;
  t.sim.set_reg(reg::kExtTempC, 200);  // out of the probe's range: no reading
  t.loop_for(3000);
  r = t.start(P(R"({"format": 1, "name": "x", "max_duration_s": 60, "abort_if": [{"what": "temp", "above": 50}],
      "steps": [{"set": {"v": 5, "i": 1, "on": true}}, {"hold": {"time_s": 1}}]})"));
  CHECK(!r.ok);
  CHECK(std::strstr(r.message, "no probe reading") != nullptr);
}

// ---- the stored marker ----------------------------------------------------------------------------

TEST(the_first_on_waits_for_the_marker_commit) {
  Station s;
  s.commit_delay_ms = 600;
  REQUIRE(s.start(P(kLong)).ok);
  const int64_t t0 = s.clock.now_ms();
  s.loop_for(3000);
  REQUIRE(!s.wire.empty());
  CHECK(s.wire.front().t >= t0 + 600);
  CHECK(!s.saw(("program_warning")));
  // Never committed: it goes on after 2 s with a warning.
  Station t;
  t.commit_ok = false;
  REQUIRE(t.start(P(kLong)).ok);
  const int64_t t1 = t.clock.now_ms();
  t.loop_for(4000);
  REQUIRE(!t.wire.empty());
  CHECK(t.wire.front().t >= t1 + AutomationSession::kCommitWaitMs);
  CHECK(t.saw_event("program_warning", EventLevel::warning));
  CHECK(t.output());
}

TEST(a_stored_run_is_refused_after_a_reboot_with_the_output_off) {
  Running r;
  Station& s = r.s;
  REQUIRE(s.output());
  const AutoMarker m = s.session.marker();
  // "Reboot": a new session; the supply kept its setpoints and its output on.
  s.session = AutomationSession();
  s.guard.release_ownership(Source::sequence);
  REQUIRE(s.guard.take_ownership(Source::sequence).ok());
  s.session.stored(&m);
  s.loop_for(500);
  CHECK(s.saw_event("program_resume_refused", EventLevel::alarm));
  CHECK(s.saw_text("A program (\"long\") was running when the controller restarted"));
  CHECK_EQ(s.session.status().end, AutoEnd::reboot);
  s.loop_for(3000);
  CHECK(!s.output());
  CHECK_EQ(s.session.mode(), AutomationSession::Mode::idle);
  CHECK_EQ(s.guard.owner(), Source::manual);
  CHECK(s.markers_erased >= 1);
  // A marker that could not be read is refused the same way.
  Running q;
  q.s.session = AutomationSession();
  q.s.session.stored(nullptr);
  q.s.loop_for(3000);
  CHECK(q.s.saw_event("program_resume_refused", EventLevel::alarm));
  CHECK(!q.s.output());
}

TEST(constant_power_runs_through_the_same_session) {
  Station s;
  s.sim.internal_load().set_ohms(10.0f);
  RegulatorConfig c;
  c.target_w = 10;
  c.v_max = 20;
  c.i_max = 2;
  REQUIRE(s.start(c).ok);
  s.loop_for(20000);
  REQUIRE(s.session.running());
  CHECK_EQ(s.session.kind(), AutoKind::power);
  REQUIRE(s.session.status().p_w);
  CHECK_NEAR(*s.session.status().p_w, 10.0, 0.3);
  // A front-panel change ends it like a program.
  s.sim.set_reg(reg::kISet, 100);
  s.loop_for(2000);
  CHECK_EQ(s.session.status().end, AutoEnd::front_panel);
  s.loop_for(2000);
  CHECK(!s.output());
}

// ---- review fixes: ownership, the "hold" end, the refused marker -----------------------------------

TEST(a_second_start_never_takes_the_output_from_a_running_run) {
  Running r;
  Station& s = r.s;
  REQUIRE(s.session.running());
  // A caller that skips the owner check (the guard's take_ownership() is a no-op for the owner):
  // the session says busy, and the output stays the run's.
  const AutoCheck a = s.start_any(P(kLong), false);
  CHECK(!a.ok);
  CHECK(a.busy);
  CHECK_EQ(s.guard.owner(), Source::sequence);
  s.loop_for(2000);
  CHECK(s.session.running());
  CHECK(s.output());
  // The caller pattern refuses before touching anything.
  const AutoCheck b = s.start(P(kLong));
  CHECK(!b.ok);
  CHECK(b.busy);
  CHECK_EQ(s.guard.owner(), Source::sequence);
}

TEST(a_second_start_while_ending_keeps_the_30_s_deadline) {
  Running r;
  Station& s = r.s;
  s.dead = true;
  s.loop_for(7000);
  REQUIRE(s.session.mode() == AutomationSession::Mode::ending);
  const AutoCheck a = s.start_any(P(kLong), false);
  CHECK(a.busy);
  CHECK_EQ(s.guard.owner(), Source::sequence);
  s.loop_for(AutomationSession::kEndConfirmMs + 2000);
  CHECK(s.saw_event("program_off_unconfirmed", EventLevel::alarm));
  CHECK(s.guard.stop_latched());
}

TEST(an_ending_whose_output_was_taken_still_latches_after_30_s_on_a_dead_link) {
  Running r;
  Station& s = r.s;
  s.dead = true;
  s.loop_for(7000);
  REQUIRE(s.session.mode() == AutomationSession::Mode::ending);
  // Ownership goes back to manual without a confirmed STOP write (e.g. a caller bug): the deadline
  // still applies.
  s.guard.release_ownership(Source::sequence);
  s.loop_for(AutomationSession::kEndConfirmMs + 2000);
  CHECK(s.saw_event("program_off_unconfirmed", EventLevel::alarm));
  CHECK(s.guard.stop_latched());
  CHECK_EQ(s.session.mode(), AutomationSession::Mode::idle);
  s.dead = false;
  s.loop_for(2000);
  CHECK(!s.output());
}

TEST(a_hold_end_whose_last_write_is_refused_ends_aborted_with_the_output_off) {
  Station s;
  REQUIRE(s.start(P(R"({"format": 1, "name": "h", "max_duration_s": 60, "end": "hold", "steps": [
      {"set": {"v": 5, "i": 1, "on": true}}, {"hold": {"time_s": 2}}, {"set": {"v": 9}}]})")).ok);
  s.loop_for(1500);
  s.guard.set_limits(8.0f, std::nullopt, std::nullopt, s.current());
  s.loop_for(4000);
  CHECK_EQ(s.session.status().outcome, AutoOutcome::aborted);
  CHECK_EQ(s.session.status().end, AutoEnd::external);
  CHECK(s.saw_event("setpoint_refused", EventLevel::warning));
  CHECK(!s.output());
  CHECK_EQ(s.session.mode(), AutomationSession::Mode::idle);
}

TEST(a_hold_end_whose_last_write_fails_ends_aborted_with_the_output_off) {
  Station s;
  REQUIRE(s.start(P(R"({"format": 1, "name": "h", "max_duration_s": 60, "end": "hold", "steps": [
      {"set": {"v": 5, "i": 1, "on": true}}, {"hold": {"time_s": 2}}, {"set": {"v": 7}}]})")).ok);
  s.loop_for(1500);
  s.refuse_setpoint_writes = 3;
  s.loop_for(5000);
  CHECK_EQ(s.session.status().outcome, AutoOutcome::aborted);
  CHECK(std::strstr(s.session.status().text, "A write to the supply failed") != nullptr);
  CHECK(!s.output());
  CHECK_EQ(s.guard.owner(), Source::manual);
}

TEST(a_hold_end_is_owned_until_its_last_setpoints_are_read_back) {
  Station s;
  REQUIRE(s.start(P(R"({"format": 1, "name": "h", "max_duration_s": 60, "end": "hold", "steps": [
      {"set": {"v": 5, "i": 1, "on": true}}, {"hold": {"time_s": 2}}, {"set": {"v": 7}}]})")).ok);
  bool saw_finishing = false;
  for (int k = 0; k < 100 && s.session.mode() != AutomationSession::Mode::idle; ++k) {
    s.loop_for(50);
    if (s.session.mode() == AutomationSession::Mode::finishing) {
      saw_finishing = true;
      CHECK_EQ(s.guard.owner(), Source::sequence);
    }
  }
  CHECK(saw_finishing);
  CHECK_EQ(s.session.status().outcome, AutoOutcome::done);
  CHECK(s.output());
  CHECK_NEAR(s.v_set(), 7.0, 1e-4);
  CHECK_EQ(s.guard.owner(), Source::manual);
}

TEST(a_hold_end_whose_final_off_is_acknowledged_but_ignored_is_not_released_on) {
  // Found by Codex: the last step switches the output off, the supply acknowledges the write
  // but stays on. V and I read back as set, so only the output state shows it: the run must not
  // be released with the output on; it ends aborted with the confirmed STOP-write end.
  Station s;
  REQUIRE(s.start(P(R"({"format": 1, "name": "h", "max_duration_s": 60, "end": "hold", "steps": [
      {"set": {"v": 5, "i": 1, "on": true}}, {"hold": {"time_s": 2}}, {"set": {"on": false}}]})")).ok);
  s.loop_for(1500);
  s.swallow_output_writes = 1;
  s.loop_for(8000);
  CHECK_EQ(s.session.status().outcome, AutoOutcome::aborted);
  CHECK_EQ(s.session.status().end, AutoEnd::external);
  CHECK(!s.output());
  CHECK_EQ(s.guard.owner(), Source::manual);
}

TEST(a_running_off_that_the_supply_ignores_aborts_the_program) {
  // Found by Codex: an "off" in the middle of a program, acknowledged but ignored, left the output
  // on through the program's off time once the pending overlay forgot the field. A read showing
  // the output on while the program has it off ends the run with the confirmed STOP-write end.
  Station s;
  REQUIRE(s.start(P(R"({"format": 1, "name": "h", "max_duration_s": 120, "steps": [
      {"set": {"v": 5, "i": 1, "on": true}}, {"hold": {"time_s": 2}},
      {"set": {"on": false}}, {"hold": {"time_s": 60}}]})")).ok);
  s.loop_for(1500);
  s.swallow_output_writes = 1;
  s.loop_for(8000);
  CHECK_EQ(s.session.status().outcome, AutoOutcome::aborted);
  CHECK_EQ(s.session.status().end, AutoEnd::external);
  CHECK(!s.output());
  CHECK_EQ(s.guard.owner(), Source::manual);
}

TEST(a_stored_run_with_the_output_already_off_is_released_and_erased_at_once) {
  Station s;
  REQUIRE(!s.output());
  AutoMarker m;
  copy_text(m.name, sizeof m.name, "old");
  REQUIRE(s.guard.take_ownership(Source::sequence).ok());
  s.session.stored(&m);
  s.loop_for(300);
  CHECK(s.saw_event("program_resume_refused", EventLevel::alarm));
  CHECK_EQ(s.session.mode(), AutomationSession::Mode::idle);
  CHECK_EQ(s.guard.owner(), Source::manual);
  CHECK_EQ(s.markers_erased, 1);
  CHECK_EQ(s.stop_writes, 0);  // nothing to switch off
}

// ---- events: program_step, and power_ for constant power ------------------------------------------

namespace {

int count_events(const Station& s, const char* name) {
  int n = 0;
  for (const autotest::Ev& e : s.events)
    if (e.name == name) ++n;
  return n;
}

}  // namespace

TEST(measure_rows_and_repeat_passes_make_program_step_events_now_and_then) {
  // A sweep of 40 points on 10 ohm: a row about every 1.5 s, one note every 30 s at most.
  Station s;
  s.sim.internal_load().set_ohms(10.0f);
  SweepSpec sw;
  sw.from = 0.5f;
  sw.to = 20;
  sw.step = 0.5f;
  sw.limit = 2.5f;
  Program p;
  char why[160];
  REQUIRE(build_sweep(sw, p, why, sizeof why));
  const int64_t t0 = s.clock.now_ms();
  REQUIRE(s.start(p).ok);
  REQUIRE(s.run_to_idle(200000));
  CHECK_EQ(s.session.results().count, 40);
  const int64_t took = s.clock.now_ms() - t0;
  const int steps = count_events(s, "program_step");
  CHECK(steps >= 1);
  CHECK(steps <= 1 + static_cast<int>(took / AutomationSession::kStepEventGapMs));
  CHECK(s.saw_text("Step 2: row 1, "));  // the first row always makes a note
  // A repeat: the first pass that begins makes a note ("pass 2 of 3": pass 1 starts with the run).
  Station r;
  REQUIRE(r.start(P(R"({"format": 1, "name": "rep", "max_duration_s": 60, "steps": [
      {"set": {"v": 5, "i": 1, "on": true}},
      {"repeat": {"times": 3, "steps": [{"hold": {"time_s": 2}}]}}]})")).ok);
  REQUIRE(r.run_to_idle(20000));
  CHECK(r.saw_text("Step 2 (repeat): pass 2 of 3."));
  CHECK_EQ(count_events(r, "program_step"), 1);  // pass 3 came within 30 s of it
  CHECK(r.saw_event("program_done", EventLevel::info));
}

TEST(constant_power_reports_with_power_events) {
  Station s;
  s.sim.internal_load().set_ohms(10.0f);
  RegulatorConfig c;
  c.target_w = 5;
  c.v_max = 20;
  c.i_max = 2;
  REQUIRE(s.start(c).ok);
  s.loop_for(5000);
  CHECK(s.saw_event("power_started", EventLevel::info));
  s.guard.stop();  // STOP
  s.loop_for(2000);
  CHECK(s.saw_event("power_aborted", EventLevel::warning));
  CHECK(!s.saw("program_started"));
  CHECK(!s.saw("program_aborted"));
  // A stored constant-power run after a reboot: power_resume_refused.
  Station t;
  t.sim.internal_load().set_ohms(10.0f);
  REQUIRE(t.start(c).ok);
  t.loop_for(5000);
  const AutoMarker m = t.session.marker();
  CHECK_EQ(m.kind, static_cast<uint8_t>(AutoKind::power));
  t.session = AutomationSession();
  t.guard.release_ownership(Source::sequence);
  REQUIRE(t.guard.take_ownership(Source::sequence).ok());
  t.session.stored(&m);
  t.loop_for(3000);
  CHECK(t.saw_event("power_resume_refused", EventLevel::alarm));
  CHECK(t.saw_text("A constant-power run"));
  CHECK(!t.output());
  // An end the supply never confirms: power_off_unconfirmed.
  Station u;
  u.sim.internal_load().set_ohms(10.0f);
  REQUIRE(u.start(c).ok);
  u.loop_for(5000);
  u.dead = true;
  u.loop_for(7000 + AutomationSession::kEndConfirmMs + 2000);
  CHECK(u.saw_event("power_off_unconfirmed", EventLevel::alarm));
  CHECK(!u.saw("program_off_unconfirmed"));
}
