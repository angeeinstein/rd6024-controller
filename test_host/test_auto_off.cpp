// The auto-off watcher for manual mode (auto_off.h) through the supply loop, and the counting and
// condition rules it shares with the engines (automation.h).
#include <cmath>
#include <cstring>

#include "auto_off.h"
#include "auto_station.h"
#include "automation.h"
#include "testing.h"

using namespace rdc;
using autotest::Station;

namespace {

// The person sets the supply by hand (manual) and switches the output on.
void manual_on(Station& s, float v, float i) {
  const uint16_t vi[] = {*encode_voltage(*s.model, v), *encode_current(*s.model, i)};
  s.sched.queue_write(reg::kVSet, vi, 2);
  s.sched.queue_write(reg::kOutput, 1);
  s.loop_for(600);
}

bool arm(Station& s, const AutoOffConfig& c) {
  char why[160];
  s.watcher_on = true;
  const bool ok = s.watcher.arm(c, s.unix_now, s.caps(), why, sizeof why);
  if (!ok) std::printf("    arm refused: %s\n", why);
  return ok;
}

}  // namespace

// ---- the shared rules -----------------------------------------------------------------------------

TEST(energy_counts_trapezoids_bridges_short_gaps_high_and_skips_long_ones) {
  EnergyCounter e;
  e.sample(0, true, 10, 1);
  e.sample(1000, true, 10, 3);  // trapezoid: 2 A for 1 s
  CHECK_NEAR(e.ah(), 2.0 / 3600, 1e-9);
  CHECK_NEAR(e.wh(), 20.0 / 3600, 1e-8);
  e.sample(6000, true, 10, 1);  // 5 s gap: the higher current, 3 A for 5 s
  CHECK_NEAR(e.ah(), (2.0 + 15.0) / 3600, 1e-8);
  e.sample(30000, true, 10, 1);  // 24 s: not counted, but known
  CHECK_NEAR(e.ah(), 17.0 / 3600, 1e-8);
  CHECK_EQ(e.missed_ms(), 24000);
  e.sample(31000, false, 0, 0);  // off: nothing up to it
  e.sample(40000, true, 10, 1);
  e.sample(41000, true, 10, 1);
  CHECK_NEAR(e.ah(), 18.0 / 3600, 1e-8);
}

TEST(a_condition_needs_its_value_and_a_gap_restarts_its_time) {
  Condition c;
  c.what = Quantity::i;
  c.above = false;
  c.value = 0.1f;
  c.for_ms = 2000;
  ConditionWatch w;
  AutoReading r;
  r.link_ok = true;
  r.output_on = true;
  r.i = 0.05f;
  for (int64_t t = 0; t <= 1800; t += 200) {
    r.now_ms = t;
    CHECK(!w.update(c, r, 0, 0));
  }
  // Missing for 4 s: no "below" without a value, and the time starts again.
  AutoReading none;
  none.link_ok = false;
  for (int64_t t = 2000; t <= 6000; t += 200) {
    none.now_ms = t;
    CHECK(!w.update(c, none, 0, 0));
  }
  CHECK(w.missing_ms(6000) >= 4000);
  r.now_ms = 6200;
  CHECK(!w.update(c, r, 0, 0));
  r.now_ms = 8200;
  CHECK(w.update(c, r, 0, 0));
  // A mode condition is false with the output off.
  Condition m;
  m.what = Quantity::mode;
  m.mode = OutputMode::cc;
  AutoReading off;
  off.link_ok = true;
  off.output_on = false;
  off.mode = OutputMode::cc;
  ConditionWatch mw;
  CHECK(!mw.update(m, off, 0, 0));
  off.output_on = true;
  CHECK(mw.update(m, off, 0, 0));
}

TEST(a_gap_between_samples_restarts_the_time_also_with_cached_values) {
  // Found by Codex: status reads through 1 s, then none until 5 s, while the cache still counts as
  // fresh. Each poll repeated the cached reading as if it were new, so a 5 s "current below" fired
  // at 5 s across a 4 s gap between real samples. The gap is judged by when the sample was read.
  Condition c;
  c.what = Quantity::i;
  c.above = false;
  c.value = 0.1f;
  c.for_ms = 5000;
  SupplyState st;
  st.v_out = 5.0f;
  st.i_out = 0.05f;
  st.output = true;
  st.mode = OutputMode::cv;
  LinkSnapshot snap;
  snap.state = &st;
  snap.link = LinkState::ok;
  Freshness f;
  f.status_max_age_ms = 10000;  // the cache stays usable through the gap
  ConditionWatch w;
  bool fired = false;
  for (int64_t t = 0; t <= 5000; t += 200) {
    snap.now_ms = t;
    const bool read = t <= 1000 || t == 5000;  // status reads until 1 s, then the next at 5 s
    if (read) snap.status_read_ms = t;
    fired = w.update(c, make_auto_reading(snap, read, true, f), 0, 0) || fired;
  }
  CHECK(!fired);  // the 4 s gap restarted the 5 s
  for (int64_t t = 5200; t <= 10000; t += 200) {
    snap.now_ms = t;
    snap.status_read_ms = t;
    fired = w.update(c, make_auto_reading(snap, true, true, f), 0, 0) || fired;
  }
  CHECK(fired);  // 5 s of real samples from 5 s on
}

TEST(a_condition_without_a_duration_fires_at_once_on_a_sample_from_before_the_watch) {
  // Found by Codex: the clamp of the "for" time to the watch's start made 0 >= 0 into a negative
  // difference, so an abort_if above 70 °C did not fire on an 80 °C probe sample read just before
  // the program started, and the output went on.
  Condition c;
  c.what = Quantity::temp;
  c.above = true;
  c.value = 70.0f;
  c.for_ms = 0;
  ConditionWatch w;
  AutoReading r;
  r.link_ok = true;
  r.temp_c = 80.0f;
  r.temp_ms = 9900;
  r.now_ms = 10000;
  CHECK(w.update(c, r, 0, 0));
}

TEST(a_condition_counts_its_time_only_from_when_it_started_watching) {
  // Found by Codex: a watch that began on a cached sample from before it started credited that
  // earlier time to its "for" duration (a 3 s wait ended after 2 s).
  Condition c;
  c.what = Quantity::temp;
  c.above = true;
  c.value = 30.0f;
  c.for_ms = 3000;
  ConditionWatch w;
  AutoReading r;
  r.link_ok = true;
  r.temp_c = 40.0f;
  r.temp_ms = 1000;  // read at 1 s
  r.now_ms = 2000;   // the watch starts at 2 s
  CHECK(!w.update(c, r, 0, 0));
  r.temp_ms = 4000;  // the next sample, 2 s after the start
  r.now_ms = 4000;
  CHECK(!w.update(c, r, 0, 0));
  r.temp_ms = 5000;  // 3 s after the start
  r.now_ms = 5000;
  CHECK(w.update(c, r, 0, 0));
}

// ---- the watcher ----------------------------------------------------------------------------------

TEST(auto_off_when_the_current_stays_low) {
  Station s;
  s.sim.internal_load().set_ohms(10.0f);
  AutoOffConfig c;
  c.i_below_a = 0.2f;
  c.i_below_for_ms = 5000;
  REQUIRE(arm(s, c));
  manual_on(s, 5, 1);  // 0.5 A
  s.loop_for(10000);
  CHECK(s.output());
  CHECK_EQ(s.watcher.state(), AutoOffWatcher::State::watching);
  s.sim.internal_load().set_ohms(100.0f);  // 0.05 A
  s.loop_for(4000);
  CHECK(s.output());
  s.loop_for(2000);
  CHECK(s.saw_event("autooff_fired", EventLevel::info));
  CHECK(s.saw_text("The current stayed below 0.2 A for 5 s (last 0.05 A); the output was switched off."));
  s.loop_for(1000);
  CHECK(!s.output());
  CHECK_EQ(s.watcher.state(), AutoOffWatcher::State::disarmed);
  CHECK(!s.guard.stop_latched());  // the person may switch on again
  CHECK_EQ(s.guard.owner(), Source::manual);
}

TEST(auto_off_counts_ah_and_wh_from_the_output_on) {
  Station s;
  s.sim.internal_load().set_ohms(10.0f);
  AutoOffConfig c;
  c.ah_above = 0.01f;  // 1 A for 36 s
  REQUIRE(arm(s, c));
  manual_on(s, 10, 2);
  s.loop_for(30000);
  CHECK(s.output());
  CHECK_NEAR(s.watcher.ah(), 1.0 * 30.0 / 3600, 0.0006);
  s.loop_for(8000);
  CHECK(s.saw_text("Ah went out since the output came on, more than the 0.01 Ah set"));
  s.loop_for(1000);
  CHECK(!s.output());
  // Wh.
  Station t;
  t.sim.internal_load().set_ohms(10.0f);
  AutoOffConfig w;
  w.wh_above = 0.05f;  // 10 W for 18 s
  REQUIRE(arm(t, w));
  manual_on(t, 10, 2);
  t.loop_for(16000);
  CHECK(t.output());
  t.loop_for(4000);
  CHECK(t.saw_text("Wh went out"));
}

TEST(auto_off_above_a_voltage_or_a_temperature) {
  Station s;
  AutoOffConfig c;
  c.v_above = 12.5f;
  REQUIRE(arm(s, c));
  manual_on(s, 12, 2);  // 10 ohm: 1.2 A, in CV
  s.loop_for(3000);
  CHECK(s.output());
  const uint16_t v = *encode_voltage(*s.model, 13.0f);
  s.sched.queue_write(reg::kVSet, &v, 1);
  s.loop_for(1500);
  CHECK(s.saw_text("The voltage was 13.0 V, above the 12.5 V set"));
  s.loop_for(1000);
  CHECK(!s.output());

  Station t;
  t.sim.set_external_temp_c(30.0f);
  AutoOffConfig k;
  k.temp_above_c = 50.0f;
  REQUIRE(arm(t, k));
  manual_on(t, 5, 1);
  t.loop_for(5000);
  CHECK(t.output());
  t.sim.set_external_temp_c(55.0f);
  t.loop_for(10000);  // the battery group comes in the slow rotation
  CHECK(t.saw_text("The probe read 55.0"));
  CHECK(!t.output());
}

TEST(auto_off_at_a_clock_time_and_after_a_time_on) {
  Station s;
  s.unix_now = 1'800'000'000'000LL;
  AutoOffConfig c;
  c.at_unix_ms = s.unix_now + 20'000;
  REQUIRE(arm(s, c));
  manual_on(s, 5, 1);
  for (int k = 0; k < 15; ++k) {
    s.loop_for(1000);
    s.unix_now += 1000;
  }
  CHECK(s.output());
  for (int k = 0; k < 7; ++k) {
    s.loop_for(1000);
    s.unix_now += 1000;
  }
  CHECK(s.saw_text("The switch-off time set was reached"));
  CHECK(!s.output());
  // On for 10 s (the timed output in manual mode): counted from the first reading that shows it on.
  Station t;
  AutoOffConfig o;
  o.on_for_ms = 10'000;
  REQUIRE(arm(t, o));
  t.loop_for(5000);  // armed, the output off: nothing counts
  CHECK_EQ(t.watcher.state(), AutoOffWatcher::State::armed);
  const int64_t t0 = t.clock.now_ms();
  manual_on(t, 5, 1);
  int64_t fired = -1;
  for (int k = 0; k < 150 && fired < 0; ++k) {
    t.loop_for(100);
    if (t.saw("autooff_fired")) fired = t.clock.now_ms();
  }
  REQUIRE(fired > 0);
  CHECK(fired - t0 >= 10'000 && fired - t0 <= 11'000);
  CHECK(t.saw_text("The output was on for 10 s, the time set; the output was switched off."));
}

TEST(auto_off_never_fires_on_missing_data_but_its_timer_does) {
  Station s;
  s.sim.internal_load().set_ohms(10.0f);
  AutoOffConfig c;
  c.i_below_a = 0.2f;
  c.i_below_for_ms = 2000;
  c.on_for_ms = 40'000;
  REQUIRE(arm(s, c));
  manual_on(s, 5, 1);
  s.loop_for(5000);
  // The supply stops answering: no current, but that is no "below 0.2 A".
  s.dead = true;
  s.loop_for(15000);
  CHECK(!s.saw("autooff_fired"));
  CHECK(s.saw_event("autooff_warning", EventLevel::warning));
  // The timer fires all the same (the STOP write waits for the link).
  s.loop_for(25000);
  CHECK(s.saw_text("The output was on for 40 s"));
  CHECK(s.sched.stop_pending());
  s.dead = false;
  s.loop_for(3000);
  CHECK(!s.output());
  // Ah across the gap: the 5 s before it and nothing during its 15 s+.
  CHECK(s.watcher.missed_ms() == 0 || s.watcher.missed_ms() > 10000);
}

TEST(auto_off_pauses_while_an_engine_owns_the_output) {
  Station s;
  AutoOffConfig c;
  c.on_for_ms = 5000;
  REQUIRE(arm(s, c));
  Program p;
  char why[120];
  REQUIRE(build_timed_output(5, 1, 20000, p, why, sizeof why));
  REQUIRE(s.start(p).ok);
  s.loop_for(10000);
  CHECK(s.output());  // the program's output: not the watcher's
  CHECK(!s.saw("autooff_fired"));
  CHECK_EQ(s.watcher.state(), AutoOffWatcher::State::armed);
}

TEST(an_auto_off_that_the_supply_never_confirms_latches_stop) {
  Station s;
  AutoOffConfig c;
  c.on_for_ms = 3000;
  REQUIRE(arm(s, c));
  manual_on(s, 5, 1);
  s.dead = true;
  s.loop_for(3000 + AutoOffWatcher::kConfirmMs + 2000);
  CHECK(s.saw_event("autooff_unconfirmed", EventLevel::alarm));
  CHECK(s.guard.stop_latched());
  s.dead = false;
  s.loop_for(2000);
  CHECK(!s.output());
}

TEST(an_auto_off_that_the_supply_acknowledges_but_ignores_is_sent_again_then_latches) {
  // Found by Codex: the STOP write was acknowledged but not applied; the first status read after
  // it disarmed the watcher with the output still on. Only a read showing the output off counts.
  Station s;
  manual_on(s, 5.0f, 1.0f);
  AutoOffConfig c;
  c.on_for_ms = 2000;
  REQUIRE(arm(s, c));
  s.swallow_stop_writes = 1000;  // every STOP write acknowledged, none applied
  s.loop_for(6000);
  CHECK(s.stop_writes >= 2);  // sent again while it still reads on
  CHECK(s.output());          // the supply really ignores it
  s.loop_for(30000);
  CHECK_EQ(s.latched_stops, 1);  // after 30 s: STOP latched, with the alarm
  CHECK(s.saw_event("autooff_unconfirmed", EventLevel::alarm));
}

TEST(arming_again_while_the_off_is_unconfirmed_is_refused) {
  // Found by Codex: arm() during the off's confirmation reset the watcher, so the STOP retries and
  // the 30 s deadline were lost, with the output left on.
  Station s;
  manual_on(s, 5.0f, 1.0f);
  AutoOffConfig c;
  c.on_for_ms = 2000;
  REQUIRE(arm(s, c));
  s.swallow_stop_writes = 1000;
  s.loop_for(3000);  // fired, the off is not confirmed
  AutoOffConfig longer;
  longer.on_for_ms = 3600000;
  char why[160];
  CHECK(!s.watcher.arm(longer, s.unix_now, s.caps(), why, sizeof why));
  CHECK(std::strstr(why, "still being switched off") != nullptr);
  s.loop_for(32000);
  CHECK_EQ(s.latched_stops, 1);  // the original deadline still ends in the latch
}

TEST(auto_off_refuses_nonsense) {
  Station s;
  AutoOffWatcher w;
  char why[160];
  AutoOffConfig none;
  CHECK(!w.arm(none, 0, s.caps(), why, sizeof why));
  AutoOffConfig at;
  at.at_unix_ms = 1'800'000'000'000LL;
  CHECK(!w.arm(at, 0, s.caps(), why, sizeof why));  // the clock is not set
  CHECK(std::strstr(why, "clock is not set") != nullptr);
  CHECK(!w.arm(at, 1'900'000'000'000LL, s.caps(), why, sizeof why));  // in the past
  AutoOffConfig i;
  i.i_below_a = 0.1f;
  i.i_below_for_ms = 0;
  CHECK(!w.arm(i, 0, s.caps(), why, sizeof why));
  AutoOffConfig t;
  t.temp_above_c = 300;
  CHECK(!w.arm(t, 0, s.caps(), why, sizeof why));
  CHECK_EQ(w.state(), AutoOffWatcher::State::disarmed);
}
