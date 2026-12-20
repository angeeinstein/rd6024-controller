// The program runner (sequencer.h) on its own: every step kind, condition and end, against an
// ideal supply with a resistive load (the setpoints apply at once, readings at 5 Hz).
#include <cmath>
#include <cstring>
#include <vector>

#include "auto_station.h"  // program_of
#include "sequencer.h"
#include "testing.h"

using namespace rdc;
using autotest::program_of;

namespace {

struct Rig {
  Sequencer seq;
  int64_t now = 1000;
  float v_set = 5, i_set = 1;  // what the knobs were left at
  bool on = false;
  float ohms = 10;
  bool link = true;      // readings come
  bool settled = true;   // nothing outstanding
  bool panel = false;
  bool protection = false;
  std::optional<float> temp = 25.0f;
  int64_t temp_age = 0;  // how long before the tick the probe value was read
  std::optional<float> v_force;  // a reading other than the load gives
  std::optional<OutputMode> mode_force;  // a mode other than the load gives (one reading)
  int64_t last_write = -1000000;
  std::vector<int64_t> writes;
  std::vector<AutoCommand> cmds;
  std::vector<AutoEvent> events;

  void start(const Program& p) {
    SupplyCaps c;
    seq.start(now, p, c);
    take(seq.last_command());
  }

  AutoReading reading(bool fresh) const {
    AutoReading r;
    r.now_ms = now;
    r.link_ok = link;
    r.new_status = fresh && link;
    r.settled = settled;
    r.front_panel = panel;
    if (!link) return r;
    float v = 0, i = 0;
    OutputMode mode = OutputMode::cv;
    if (on) {
      i = v_set / ohms;
      v = v_set;
      if (i > i_set) {
        i = i_set;
        v = i * ohms;
        mode = OutputMode::cc;
      }
    }
    r.v = v_force ? *v_force : v;
    r.i = i;
    r.p = *r.v * i;
    r.mode = mode_force ? *mode_force : mode;
    r.output_on = on;
    r.v_set = v_set;
    r.i_set = i_set;
    r.temp_c = temp;
    r.protection_tripped = protection;
    // Read times on the controller's clock, as make_auto_reading gives them.
    r.status_ms = now;
    if (temp) r.temp_ms = now - temp_age;
    return r;
  }

  void take(const AutoCommand& c) {
    cmds.push_back(c);
    for (size_t k = 0; k < c.event_count; ++k) events.push_back(c.events[k]);
    if (c.setpoints_changed && c.outcome == AutoOutcome::running) {
      if (c.setpoints.v_set) v_set = *c.setpoints.v_set;
      if (c.setpoints.i_set) i_set = *c.setpoints.i_set;
      if (c.setpoints.on) on = *c.setpoints.on;
      writes.push_back(now);
      last_write = now;
    }
    if (c.outcome != AutoOutcome::running && c.outcome != AutoOutcome::none) {
      if (c.end_off) {
        on = false;
      } else if (c.setpoints_changed) {
        if (c.setpoints.v_set) v_set = *c.setpoints.v_set;
        if (c.setpoints.i_set) i_set = *c.setpoints.i_set;
      }
    }
  }

  // One tick 200 ms later (a status read), with the session's write budget.
  AutoCommand step(int64_t dt = 200, bool fresh = true) {
    now += dt;
    const bool ready = settled && now - last_write >= kAutoWriteGapMs;
    const AutoCommand c = seq.tick(reading(fresh), ready);
    take(c);
    return c;
  }
  bool run(int64_t ms) {
    const int64_t until = now + ms;
    while (now < until && seq.active()) step();
    return !seq.active();
  }
  bool event_has(const char* s) const {
    for (const AutoEvent& e : events)
      if (std::strstr(e.text, s) != nullptr) return true;
    return false;
  }
};

Program P(const char* json) {
  Program p;
  if (!program_of(json, p)) std::printf("    (program refused)\n");
  return p;
}

}  // namespace

TEST(set_steps_in_a_row_go_out_as_one_write) {
  Rig r;
  r.start(P(R"({"format": 1, "name": "t", "max_duration_s": 60, "steps": [
      {"set": {"v": 3, "i": 0.5}}, {"set": {"on": true}}, {"set": {"v": 4}}, {"hold": {"time_s": 1}}]})"));
  r.step();
  REQUIRE(r.writes.size() == 1);
  CHECK_NEAR(r.v_set, 4, 1e-6);
  CHECK_NEAR(r.i_set, 0.5, 1e-6);
  CHECK(r.on);
  CHECK(r.run(3000));
  CHECK_EQ(r.seq.outcome(), AutoOutcome::done);
  CHECK_EQ(r.seq.status().end, AutoEnd::finished);
  CHECK(!r.on);  // "end": "off" (the default)
  CHECK(r.event_has("The program ran to its end. The output was switched off."));
}

TEST(a_set_waits_for_the_write_budget) {
  Rig r;
  r.start(P(R"({"format": 1, "name": "t", "max_duration_s": 60, "steps": [
      {"set": {"v": 3, "i": 0.5, "on": true}}, {"hold": {"time_s": 0.1}}, {"set": {"v": 4}}, {"hold": {"time_s": 2}}]})"));
  r.step();  // the first write
  r.step();  // 200 ms later: the hold is over, the second set waits
  r.step();  // 400 ms: still waits
  CHECK_EQ(r.writes.size(), 1u);
  r.step();  // 600 ms: goes out
  REQUIRE(r.writes.size() == 2u);
  CHECK(r.writes[1] - r.writes[0] >= kAutoWriteGapMs);
  // Nothing goes out while writes are outstanding.
  Rig q;
  q.start(P(R"({"format": 1, "name": "t", "max_duration_s": 60, "steps": [{"set": {"v": 3, "i": 0.5, "on": true}}, {"hold": {"time_s": 1}}]})"));
  q.settled = false;
  q.step();
  q.step();
  CHECK(q.writes.empty());
  q.settled = true;
  q.step();
  CHECK_EQ(q.writes.size(), 1u);
}

TEST(a_ramp_by_rate_moves_in_register_steps_at_most_twice_a_second) {
  Rig r;
  r.start(P(R"({"format": 1, "name": "t", "max_duration_s": 120, "steps": [
      {"set": {"v": 0, "i": 2, "on": true}}, {"ramp": {"v": 12, "rate": 0.5}}, {"hold": {"time_s": 1}}]})"));
  std::vector<float> vs;
  const int64_t t0 = r.now;
  float last = -1;
  bool monotone = true;
  int64_t reached = -1;
  while (r.seq.active() && r.now - t0 < 60000) {
    r.step();
    if (r.v_set < last - 1e-6f) monotone = false;
    if (r.v_set > 12.0001f) monotone = false;
    last = r.v_set;
    if (reached < 0 && std::fabs(r.v_set - 12) < 1e-4f) reached = r.now - t0;
    // Every value written is on the 10 mV grid.
    CHECK_NEAR(r.v_set * 100.0f, std::round(r.v_set * 100.0f), 1e-3);
  }
  CHECK(monotone);
  CHECK_EQ(r.seq.outcome(), AutoOutcome::done);
  // 12 V at 0.5 V/s: 24 s, plus up to one write gap.
  CHECK(reached >= 23500 && reached <= 25500);
  for (size_t k = 1; k < r.writes.size(); ++k) CHECK(r.writes[k] - r.writes[k - 1] >= kAutoWriteGapMs);
  // At 0.5 V/s and a write every 0.6 s (ticks every 200 ms): about 0.3 V per write.
  CHECK(r.writes.size() >= 35 && r.writes.size() <= 45);
}

TEST(a_slow_ramp_writes_one_register_step_at_a_time) {
  Rig r;
  r.start(P(R"({"format": 1, "name": "t", "max_duration_s": 120, "steps": [
      {"set": {"v": 1, "i": 2, "on": true}}, {"ramp": {"v": 1.1, "rate": 0.005}}]})"));
  r.run(30000);
  CHECK_EQ(r.seq.outcome(), AutoOutcome::done);
  // 0.1 V at 5 mV/s: 20 s; ten writes of 10 mV, one every 2 s.
  // The set + 9 steps while running; the 10th (1.10 V) ends the ramp and the program, so it goes
  // out with the end (the rig counts writes of running commands only).
  CHECK_EQ(r.writes.size(), 10u);
  CHECK_NEAR(*r.seq.status().v_cmd, 1.1, 1e-5);
  for (size_t k = 2; k < r.writes.size(); ++k) CHECK_NEAR(r.writes[k] - r.writes[k - 1], 2000, 250);
}

TEST(the_slowest_ramp_moves_at_a_high_setpoint) {
  // Found by Codex: at 12 V a float cannot add 0.0000002 V (1 uV/s over 200 ms), so the slowest
  // allowed ramp never moved and the program ran into its maximum duration.
  Rig r;
  r.start(P(R"({"format": 1, "name": "t", "max_duration_s": 20000, "steps": [
      {"set": {"v": 12, "i": 2, "on": true}}, {"ramp": {"v": 12.01, "rate": 0.000001}}]})"));
  r.ohms = 100;
  r.run(10500 * 1000LL);
  CHECK_EQ(r.seq.outcome(), AutoOutcome::done);  // 0.01 V at 1 uV/s: 10000 s
  CHECK_NEAR(*r.seq.status().v_cmd, 12.01, 1e-4);
}

TEST(a_required_temperature_missing_aborts_after_10_s_also_after_long_uptime) {
  // Found by Codex: the read times stayed on the controller's clock while the checks ran on the
  // program's own, so at 1 h uptime a missing probe stopped the run about 1 h too late.
  Rig r;
  r.now = 3600000;
  r.start(P(R"({"format": 1, "name": "t", "max_duration_s": 600,
      "abort_if": [{"what": "temp", "above": 80}],
      "steps": [{"set": {"v": 5, "i": 1, "on": true}}, {"hold": {"time_s": 300}}]})"));
  r.run(5000);
  REQUIRE(r.seq.active());
  r.temp.reset();  // the probe stops reading
  r.run(12000);
  CHECK(!r.seq.active());
  CHECK_EQ(r.seq.outcome(), AutoOutcome::aborted);
}

TEST(an_abort_threshold_already_passed_stops_the_program_before_the_output_goes_on) {
  // Found by Codex: the probe sample from just before the start (80 °C, abort above 70 °C) did not
  // count, and the output was switched on until the next probe sample.
  Rig r;
  r.now = 10000;
  r.temp = 80.0f;
  r.temp_age = 100;
  r.start(P(R"({"format": 1, "name": "t", "max_duration_s": 60,
      "abort_if": [{"what": "temp", "above": 70}],
      "steps": [{"set": {"v": 5, "i": 1, "on": true}}, {"hold": {"time_s": 30}}]})"));
  r.step();
  CHECK(!r.seq.active());
  CHECK_EQ(r.seq.status().end, AutoEnd::abort_condition);
  CHECK(r.writes.empty());  // nothing was sent: the output never went on
  CHECK(!r.on);
}

TEST(a_ramp_over_a_time_and_downwards) {
  Rig r;
  r.start(P(R"({"format": 1, "name": "t", "max_duration_s": 60, "steps": [
      {"set": {"v": 10, "i": 2, "on": true}}, {"ramp": {"v": 2, "time_s": 4}}, {"ramp": {"i": 0.5, "time_s": 2}}]})"));
  const int64_t t0 = r.now;
  r.run(20000);
  CHECK_EQ(r.seq.outcome(), AutoOutcome::done);
  CHECK(r.now - t0 >= 6000 && r.now - t0 <= 7500);
  // The last setpoints commanded (the end itself sends only the off).
  REQUIRE(r.seq.status().v_cmd && r.seq.status().i_cmd);
  CHECK_NEAR(*r.seq.status().v_cmd, 2, 1e-5);
  CHECK_NEAR(*r.seq.status().i_cmd, 0.5, 1e-5);
}

TEST(a_ramp_pauses_while_the_supply_is_not_seen) {
  Rig r;
  r.start(P(R"({"format": 1, "name": "t", "max_duration_s": 120, "steps": [
      {"set": {"v": 0, "i": 2, "on": true}}, {"ramp": {"v": 10, "rate": 1}}]})"));
  r.run(3000);
  const float before = r.v_set;
  r.link = false;
  for (int k = 0; k < 15; ++k) r.step(200, false);  // 3 s blind (link loss after 5 s)
  CHECK_NEAR(r.v_set, before, 1e-6);
  r.link = true;
  r.step();
  r.step();
  r.step();
  // It goes on from where it was, by at most 1 s of its rate per write, not by the 3 s missed.
  CHECK(r.v_set - before <= 1.0f + 1e-4f);
  CHECK(r.seq.active());
  // The supply is seen but writes stay outstanding for 3 s (a slow bus): the next write moves by at
  // most 1 s of the rate, so the ramp gets longer instead of jumping.
  const float b2 = r.v_set;
  r.settled = false;
  for (int k = 0; k < 15; ++k) r.step();
  CHECK_NEAR(r.v_set, b2, 1e-6);
  r.settled = true;
  r.step();
  CHECK(r.v_set > b2);
  CHECK(r.v_set - b2 <= 1.0f + 1e-4f);
}

TEST(hold_holds_its_time) {
  Rig r;
  r.start(P(R"({"format": 1, "name": "t", "max_duration_s": 60, "steps": [{"set": {"v": 1, "i": 1, "on": true}}, {"hold": {"time_s": 10}}]})"));
  const int64_t t0 = r.now;
  r.run(20000);
  CHECK(r.now - t0 >= 10000 && r.now - t0 <= 10400);
}

TEST(wait_until_goes_on_when_its_condition_holds_long_enough) {
  Rig r;
  r.ohms = 10;
  r.start(P(R"({"format": 1, "name": "t", "max_duration_s": 600, "steps": [
      {"set": {"v": 5, "i": 1, "on": true}},
      {"wait_until": {"what": "i", "below": 0.2, "for_s": 3, "timeout_s": 300}},
      {"set": {"v": 1}}, {"hold": {"time_s": 1}}]})"));
  r.run(5000);
  CHECK(r.seq.active());  // 0.5 A: not below 0.2 A
  r.ohms = 50;            // 0.1 A from now
  const int64_t t0 = r.now;
  while (r.seq.active() && std::fabs(r.v_set - 1) > 1e-4f && r.now - t0 < 10000) r.step();
  CHECK(r.now - t0 >= 3000 && r.now - t0 <= 3800);
  // A reading above in between starts the 3 s again.
  Rig q;
  q.start(P(R"({"format": 1, "name": "t", "max_duration_s": 600, "steps": [
      {"set": {"v": 5, "i": 1, "on": true}}, {"wait_until": {"what": "v", "below": 6, "for_s": 2, "timeout_s": 300}},
      {"set": {"v": 1}}, {"hold": {"time_s": 1}}]})"));
  q.step();
  q.run(1600);
  q.v_force = 7.0f;
  q.step();
  q.v_force.reset();
  q.run(1600);
  CHECK_NEAR(q.v_set, 5, 1e-5);  // not yet
  q.run(800);
  CHECK_NEAR(q.v_set, 1, 1e-5);
}

TEST(wait_until_timeout_aborts_or_goes_on) {
  Rig r;
  r.start(P(R"({"format": 1, "name": "t", "max_duration_s": 600, "steps": [
      {"set": {"v": 5, "i": 1, "on": true}}, {"wait_until": {"what": "i", "below": 0.1, "timeout_s": 5}}, {"hold": {"time_s": 1}}]})"));
  r.run(10000);
  CHECK_EQ(r.seq.outcome(), AutoOutcome::aborted);
  CHECK_EQ(r.seq.status().end, AutoEnd::wait_timeout);
  CHECK(r.event_has("Step 2: the current below 0.1 A did not happen within 5 s; the program stopped."));
  CHECK(!r.on);
  Rig q;
  q.start(P(R"({"format": 1, "name": "t", "max_duration_s": 600, "steps": [
      {"set": {"v": 5, "i": 1, "on": true}}, {"wait_until": {"what": "i", "below": 0.1, "timeout_s": 5, "on_timeout": "next"}},
      {"hold": {"time_s": 1}}]})"));
  q.run(10000);
  CHECK_EQ(q.seq.outcome(), AutoOutcome::done);
  CHECK(q.event_has("the program goes on"));
}

TEST(missing_readings_never_make_a_condition_true) {
  // "the current below 0.1 A": without readings there is no current, but that is no "below".
  Rig r;
  r.start(P(R"({"format": 1, "name": "t", "max_duration_s": 600, "steps": [
      {"set": {"v": 5, "i": 1, "on": true}}, {"wait_until": {"what": "i", "below": 0.1, "timeout_s": 60}},
      {"set": {"v": 1}}, {"hold": {"time_s": 1}}]})"));
  r.step();
  r.link = false;
  for (int k = 0; k < 20; ++k) r.step(200, false);  // 4 s without readings
  CHECK_NEAR(r.v_set, 5, 1e-5);
  CHECK(r.seq.active());
  // And after 5 s the program stops: it cannot watch its supply.
  for (int k = 0; k < 6; ++k) r.step(200, false);
  CHECK_EQ(r.seq.status().end, AutoEnd::link_lost);
  CHECK(r.event_has("No readings from the supply for 5 s; the program stopped."));
}

TEST(repeat_runs_its_block_n_times_also_nested) {
  Rig r;
  r.start(P(R"({"format": 1, "name": "t", "max_duration_s": 600, "steps": [
      {"set": {"v": 1, "i": 1, "on": true}},
      {"repeat": {"times": 3, "steps": [
         {"set": {"v": 2}}, {"hold": {"time_s": 1}},
         {"repeat": {"times": 2, "steps": [{"set": {"v": 3}}, {"hold": {"time_s": 1}}, {"set": {"v": 4}}, {"hold": {"time_s": 1}}]}}]}},
      {"set": {"v": 5}}, {"hold": {"time_s": 1}}]})"));
  std::vector<float> seen;
  bool saw_pass = false;
  while (r.seq.active() && r.now < 60000) {
    r.step();
    if (seen.empty() || std::fabs(seen.back() - r.v_set) > 1e-4f) seen.push_back(r.v_set);
    if (std::strstr(r.seq.status().text, "Pass 3 of 3. Pass 2 of 2.") != nullptr) saw_pass = true;
  }
  // The first set (1 V) and the repeat's first set (2 V) take no time: one write of 2 V.
  const float want[] = {2, 3, 4, 3, 4, 2, 3, 4, 3, 4, 2, 3, 4, 3, 4, 5};
  REQUIRE(seen.size() == sizeof want / sizeof want[0]);
  for (size_t k = 0; k < seen.size(); ++k) CHECK_NEAR(seen[k], want[k], 1e-5);
  CHECK(saw_pass);
}

TEST(measure_averages_fresh_settled_readings_after_settling) {
  Rig r;
  r.start(P(R"({"format": 1, "name": "t", "max_duration_s": 600, "steps": [
      {"set": {"v": 5, "i": 1, "on": true}}, {"measure": {"settle_s": 1, "samples": 4}},
      {"set": {"v": 2}}, {"measure": {"settle_s": 0.5, "samples": 2}}]})"));
  r.step();
  // Readings that are not fresh or not settled do not count.
  r.settled = false;
  for (int k = 0; k < 8; ++k) r.step();
  CHECK_EQ(r.seq.results().count, 0);
  r.settled = true;
  for (int k = 0; k < 3; ++k) r.step(200, false);
  CHECK_EQ(r.seq.results().count, 0);
  r.run(5000);
  REQUIRE(r.seq.results().count == 2);
  const ResultRow& a = r.seq.results().rows[0];
  CHECK_NEAR(a.v_set, 5, 1e-6);
  CHECK_NEAR(a.v, 5, 1e-5);
  CHECK_NEAR(a.i, 0.5, 1e-5);
  CHECK_NEAR(a.p, 2.5, 1e-4);
  CHECK_EQ(a.samples, 4);
  CHECK(!a.cc);
  CHECK_EQ(a.step, 1);
  const ResultRow& b = r.seq.results().rows[1];
  CHECK_NEAR(b.v, 2, 1e-5);
  CHECK_NEAR(b.i, 0.2, 1e-5);
}

TEST(abort_if_stops_with_its_sentence) {
  Rig r;
  r.start(P(R"({"format": 1, "name": "t", "max_duration_s": 600, "abort_if": [{"what": "temp", "above": 60}, {"what": "p", "above": 3, "for_s": 2}],
      "steps": [{"set": {"v": 5, "i": 1, "on": true}}, {"hold": {"time_s": 100}}]})"));
  r.run(3000);
  CHECK(r.seq.active());
  r.temp = 61.0f;
  r.step();
  CHECK_EQ(r.seq.status().end, AutoEnd::abort_condition);
  CHECK(r.event_has("Stopped because of the probe temperature above 60.0 \xC2\xB0" "C (it was 61.0 \xC2\xB0" "C)."));
  CHECK(!r.on);
  // The power for 2 s.
  Rig q;
  q.start(P(R"({"format": 1, "name": "t", "max_duration_s": 600, "abort_if": [{"what": "p", "above": 3, "for_s": 2}],
      "steps": [{"set": {"v": 5, "i": 1, "on": true}}, {"hold": {"time_s": 100}}]})"));
  q.run(1000);
  q.ohms = 5;  // 5 W
  const int64_t t0 = q.now;
  q.run(5000);
  CHECK(q.now - t0 >= 2000 && q.now - t0 <= 2400);
  CHECK(q.event_has("the power above 3.0 W for 2 s (it was 5.0 W)"));
}

TEST(a_temperature_an_abort_needs_missing_for_10_s_stops_the_program) {
  Rig r;
  r.start(P(R"({"format": 1, "name": "t", "max_duration_s": 600, "abort_if": [{"what": "temp", "above": 60}],
      "steps": [{"set": {"v": 5, "i": 1, "on": true}}, {"hold": {"time_s": 100}}]})"));
  r.run(2000);
  r.temp.reset();  // the probe was unplugged
  const int64_t t0 = r.now;
  r.run(20000);
  CHECK_EQ(r.seq.status().end, AutoEnd::probe_lost);
  CHECK(r.now - t0 >= 10000 && r.now - t0 <= 10400);
  CHECK(r.event_has("cannot be watched"));
}

TEST(stop_if_ends_as_done_with_a_row_at_the_stop) {
  Rig r;
  r.start(P(R"({"format": 1, "name": "t", "max_duration_s": 600, "stop_if": [{"what": "i", "above": 0.3}],
      "steps": [{"set": {"v": 0, "i": 1, "on": true}}, {"ramp": {"v": 10, "rate": 1}}]})"));
  r.run(20000);
  CHECK_EQ(r.seq.outcome(), AutoOutcome::done);
  CHECK_EQ(r.seq.status().end, AutoEnd::stop_condition);
  REQUIRE(r.seq.results().count == 1);
  const ResultRow& row = r.seq.results().rows[0];
  CHECK(row.at_stop);
  CHECK(row.i > 0.3f);
  CHECK(row.v_set > 3.0f && row.v_set < 3.7f);  // 10 ohm: 3 V is 0.3 A
  CHECK(r.event_has("Ended because of the current above 0.3 A"));
  CHECK(!r.on);
}

TEST(the_maximum_duration_aborts) {
  Rig r;
  r.start(P(R"({"format": 1, "name": "t", "max_duration_s": 5, "steps": [
      {"set": {"v": 5, "i": 1, "on": true}}, {"wait_until": {"what": "i", "below": 0.1, "timeout_s": 60}}]})"));
  r.run(10000);
  CHECK_EQ(r.seq.status().end, AutoEnd::max_duration);
  CHECK(r.event_has("The maximum duration of 5 s is over; the program stopped."));
}

TEST(output_off_front_panel_and_protection_abort) {
  {
    Rig r;
    r.start(P(R"({"format": 1, "name": "t", "max_duration_s": 60, "steps": [{"set": {"v": 5, "i": 1, "on": true}}, {"hold": {"time_s": 30}}]})"));
    r.run(2000);
    // Not settled yet (the "on" has not been confirmed): no decision.
    r.on = false;
    r.settled = false;
    r.step();
    CHECK(r.seq.active());
    r.settled = true;
    r.step();
    CHECK_EQ(r.seq.status().end, AutoEnd::output_off);
  }
  {
    Rig r;
    r.start(P(R"({"format": 1, "name": "t", "max_duration_s": 60, "steps": [{"set": {"v": 5, "i": 1, "on": true}}, {"hold": {"time_s": 30}}]})"));
    r.run(2000);
    r.panel = true;
    r.step();
    CHECK_EQ(r.seq.status().end, AutoEnd::front_panel);
    CHECK(r.event_has("changed at the supply itself"));
  }
  {
    Rig r;
    r.start(P(R"({"format": 1, "name": "t", "max_duration_s": 60, "steps": [{"set": {"v": 5, "i": 1, "on": true}}, {"hold": {"time_s": 30}}]})"));
    r.run(2000);
    r.protection = true;
    r.step();
    CHECK_EQ(r.seq.status().end, AutoEnd::protection);
  }
}

TEST(end_hold_leaves_the_output_on_with_the_last_setpoints) {
  Rig r;
  Program p;
  char why[120];
  REQUIRE(build_soft_start(12, 2, 3000, p, why, sizeof why));
  r.start(p);
  r.run(10000);
  CHECK_EQ(r.seq.outcome(), AutoOutcome::done);
  const AutoCommand& c = r.seq.last_command();
  CHECK(!c.end_off);
  CHECK(r.on);
  CHECK_NEAR(r.v_set, 12, 1e-5);  // the last ramp write went out with the end
  CHECK(r.event_has("The output stays as the program left it."));
}

TEST(stop_and_abort_end_at_once_with_the_output_off) {
  Rig r;
  r.start(P(R"({"format": 1, "name": "t", "max_duration_s": 60, "steps": [{"set": {"v": 5, "i": 1, "on": true}}, {"hold": {"time_s": 30}}]})"));
  r.run(1000);
  const AutoCommand c = r.seq.stop(r.now);
  CHECK_EQ(c.outcome, AutoOutcome::aborted);
  CHECK_EQ(c.end, AutoEnd::stop);
  CHECK(c.end_off);
  CHECK(!*c.setpoints.on);
  // Once ended, ticks change nothing.
  const AutoCommand d = r.step();
  CHECK_EQ(d.outcome, AutoOutcome::aborted);
  CHECK(!d.setpoints_changed);
}

// ---- review fixes -----------------------------------------------------------------------------------

TEST(a_measure_without_settling_reads_after_its_own_write) {
  Rig r;
  r.start(P(R"({"format": 1, "name": "t", "max_duration_s": 600, "steps": [
      {"set": {"v": 5, "i": 1, "on": true}}, {"measure": {"settle_s": 1, "samples": 1}},
      {"set": {"v": 2}}, {"measure": {"settle_s": 0, "samples": 1}}]})"));
  r.run(5000);
  REQUIRE(r.seq.results().count == 2);
  const ResultRow& b = r.seq.results().rows[1];
  CHECK_NEAR(b.v_set, 2, 1e-5);
  CHECK_NEAR(b.v, 2, 1e-4);  // not the 5 V read before the write
}

TEST(wait_until_ignores_a_late_tick_without_a_new_reading) {
  Rig r;
  r.start(P(R"({"format": 1, "name": "t", "max_duration_s": 600, "steps": [
      {"set": {"v": 5, "i": 1, "on": true}}, {"hold": {"time_s": 1}},
      {"set": {"v": 1}}, {"wait_until": {"what": "v", "above": 4, "timeout_s": 10}}, {"hold": {"time_s": 100}}]})"));
  while (r.seq.active() && !(r.v_set < 2)) r.step();
  r.step();             // the first fresh reading after the write
  r.v_force = 5.0f;     // an old value in the cache
  r.step(250, false);   // a late tick: no new status read
  CHECK_EQ(r.seq.status().step, 3);  // still waiting
}

TEST(stop_if_is_not_judged_with_the_output_off_or_before_a_write_is_read_back) {
  Rig r;
  r.start(P(R"({"format": 1, "name": "t", "max_duration_s": 600, "stop_if": [{"what": "i", "below": 0.05, "for_s": 2}], "steps": [
      {"set": {"v": 5, "i": 1, "on": false}}, {"hold": {"time_s": 10}}, {"set": {"on": true}}, {"hold": {"time_s": 100}}]})"));
  r.run(15000);
  CHECK(r.seq.active());  // 0 A with the output off is no reason to stop
  // Not settled: not judged either.
  r.ohms = 1000;  // 5 mA
  r.settled = false;
  for (int k = 0; k < 20; ++k) r.step();
  CHECK(r.seq.active());
  r.settled = true;
  r.run(3000);
  CHECK_EQ(r.seq.status().end, AutoEnd::stop_condition);
  CHECK(r.event_has("at 5.00 V and 0.005 A measured"));  // the measured values, not the setpoints
}

TEST(a_sweep_ignores_a_brief_cc_at_switch_on_and_after_a_step) {
  SweepSpec sw;
  sw.from = 1;
  sw.to = 5;
  sw.step = 1;
  sw.limit = 1;
  Program p;
  char why[160];
  REQUIRE(build_sweep(sw, p, why, sizeof why));
  CHECK_EQ(p.stop_if.list[0].for_ms, 500);
  Rig r;
  r.start(p);
  r.step();                            // switch-on
  r.mode_force = OutputMode::cc;       // a capacitive load: CC for one reading
  r.step();
  r.mode_force.reset();
  r.run(2000);
  r.mode_force = OutputMode::cc;       // again after a step
  r.step();
  r.mode_force.reset();
  r.run(30000);
  CHECK_EQ(r.seq.status().end, AutoEnd::finished);
  CHECK_EQ(r.seq.results().count, 5);
  // A real compliance (2 ohm: 1 A at 2 V) still stops it.
  Rig q;
  q.ohms = 2;
  q.start(p);
  q.run(30000);
  CHECK_EQ(q.seq.status().end, AutoEnd::stop_condition);
  CHECK(q.seq.results().count <= 3);
}

TEST(the_row_of_the_stop_is_kept_when_the_table_is_full) {
  Rig r;
  r.start(P(R"({"format": 1, "name": "t", "max_duration_s": 3600, "stop_if": [{"what": "v", "above": 4}], "steps": [
      {"set": {"v": 1, "i": 1, "on": true}}, {"repeat": {"times": 256, "steps": [{"measure": {"settle_s": 0, "samples": 1}}]}},
      {"hold": {"time_s": 100}}]})"));
  while (r.seq.active() && r.seq.results().count < kMaxRows && r.now < 200000) r.step();
  r.step();
  REQUIRE(r.seq.active());
  REQUIRE(r.seq.results().count == kMaxRows);
  r.v_force = 5.0f;
  r.step();
  CHECK_EQ(r.seq.status().end, AutoEnd::stop_condition);
  REQUIRE(r.seq.results().count == kMaxRows + 1);
  CHECK(r.seq.results().rows[kMaxRows].at_stop);
}
