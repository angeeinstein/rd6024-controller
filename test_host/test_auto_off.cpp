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

// ---- D15: an armed auto-off over a controller reboot ------------------------------------------------

namespace {

constexpr int64_t kUnix0 = 1'800'000'000'000LL;

// A station whose clock (wall and supply) runs together.
void run(Station& s, int64_t ms) {
  for (int64_t done = 0; done < ms; done += 500) {
    const int64_t from = s.clock.now_ms();
    s.loop_for(500);  // ends after the transaction under way, so a little later
    s.unix_now += s.clock.now_ms() - from;
  }
}

// The supply as it is after the controller restarted: it kept its setpoints and its output.
void rebooted_supply(Station& s, float v, float i, bool on) {
  s.sim.set_reg(reg::kVSet, static_cast<uint16_t>(std::lround(v * 100)));
  s.sim.set_reg(reg::kISet, static_cast<uint16_t>(std::lround(i * 100)));
  s.sim.set_reg(reg::kOutput, on ? 1 : 0);
  s.loop_for(600);  // read once (the firmware reads it fresh after the boot)
}

// Watching on for 40 s at 10 V / 1 A on 10 ohm, with on_for 100 s and Ah above 0.05; returns
// what the firmware would have stored at the reboot.
AutoOffSaved watched_then_saved(Station& a) {
  a.unix_now = kUnix0;
  a.sim.internal_load().set_ohms(10.0f);
  AutoOffConfig c;
  c.on_for_ms = 100'000;
  c.ah_above = 0.05f;
  CHECK(arm(a, c));
  manual_on(a, 10, 2);
  run(a, 40'000);
  CHECK(a.watcher.state() == AutoOffWatcher::State::watching);
  return a.watcher.save(a.clock.now_ms(), a.unix_now);
}

}  // namespace

TEST(the_auto_off_record_is_due_on_every_change_and_every_60_s_while_watching) {
  Station s;
  s.unix_now = kUnix0;
  s.sim.internal_load().set_ohms(10.0f);
  CHECK(!s.watcher.save_due(s.clock.now_ms()));  // nothing armed, nothing stored
  AutoOffConfig c;
  c.on_for_ms = 600'000;
  REQUIRE(arm(s, c));
  CHECK(s.watcher.save_due(s.clock.now_ms()));  // armed: stored at once
  s.watcher.mark_saved(s.clock.now_ms());
  CHECK(!s.watcher.save_due(s.clock.now_ms()));
  manual_on(s, 10, 2);  // the setpoints change and the output comes on: watching
  CHECK(s.watcher.save_due(s.clock.now_ms()));
  s.watcher.mark_saved(s.clock.now_ms());
  run(s, 30'000);
  CHECK(!s.watcher.save_due(s.clock.now_ms()));  // Ah moved, but only every 60 s
  run(s, 31'000);
  CHECK(s.watcher.save_due(s.clock.now_ms()));
  s.watcher.mark_saved(s.clock.now_ms());
  // A knob turned by the person: stored at once (a re-arm compares the setpoints).
  s.sim.set_reg(reg::kVSet, 1100);
  s.loop_for(1000);
  CHECK(s.watcher.save_due(s.clock.now_ms()));
  s.watcher.mark_saved(s.clock.now_ms());
  const AutoOffSaved sv = s.watcher.save(s.clock.now_ms(), s.unix_now);
  CHECK_NEAR(sv.v_set, 11.0, 1e-4);
  CHECK_NEAR(sv.i_set, 2.0, 1e-4);
  CHECK_EQ(sv.state, static_cast<uint8_t>(AutoOffWatcher::State::watching));
  CHECK(sv.has & AutoOffSaved::kHasOnFor);
  CHECK_EQ(sv.on_for_ms, 600'000);
  CHECK(sv.on_since_unix_ms > kUnix0 - 3000 && sv.on_since_unix_ms < kUnix0 + 3000);
  // Disarmed: due, so the firmware erases the record.
  s.watcher.disarm();
  CHECK(s.watcher.save_due(s.clock.now_ms()));
  CHECK(!s.watcher.armed());
}

TEST(an_armed_auto_off_is_rearmed_after_a_reboot_with_its_time_and_energy) {
  Station a;
  const AutoOffSaved sv = watched_then_saved(a);
  const float ah_before = a.watcher.ah();
  CHECK_NEAR(ah_before, 40.0 / 3600, 0.0008);
  // The controller is off for 20 s; the supply keeps 10 V / 2 A and its output on.
  Station b;
  b.sim.internal_load().set_ohms(10.0f);
  b.unix_now = a.unix_now + 20'000;
  rebooted_supply(b, 10, 2, true);
  b.watcher.stored(&sv);
  b.watcher_on = true;
  CHECK(b.watcher.restore_pending());
  CHECK(!b.watcher.save_due(b.clock.now_ms()));  // the record stays until it is decided
  run(b, 1000);
  REQUIRE(!b.watcher.restore_pending());
  CHECK_EQ(b.watcher.state(), AutoOffWatcher::State::watching);
  CHECK(b.watcher.rearmed());
  CHECK(b.saw_event("autooff_rearmed", EventLevel::info));
  CHECK(b.saw_text("armed again after the restart"));
  CHECK(b.watcher.save_due(b.clock.now_ms()));  // the new state is stored
  // Ah: the stored count plus 20 s at the last current (1 A).
  CHECK(b.watcher.ah() >= ah_before + 20.0f / 3600 - 0.0002f);
  // on_for 100 s counts the time off: 40 s before, 20 s off, so it fires about 40 s from here.
  // (Ah above 0.05 Ah at 1 A takes 180 s.)
  run(b, 35'000);
  CHECK(b.output());
  run(b, 8'000);
  if (!b.saw_text("The output was on for 100 s, the time set")) {
    b.dump_events();
    CHECK(false);
  }
  run(b, 2000);
  CHECK(!b.output());
  CHECK(!b.watcher.rearmed());  // fired: no longer the re-armed one
}

TEST(an_auto_off_is_not_rearmed_when_anything_changed) {
  Station a;
  const AutoOffSaved sv = watched_then_saved(a);
  struct Case {
    const char* what;
    float v, i;
    bool on;
    bool clock;
    const char* text;
  };
  const Case cases[] = {
      {"other setpoints", 12, 2, true, true, "the setpoints changed (10.00 V and 2.000 A before, 12.00 V and 2.000 A now)"},
      {"output off", 10, 2, false, true, "the output is off now"},
      {"no clock", 10, 2, true, false, "the controller's clock was not set within 60 s after the restart"},
  };
  for (const Case& k : cases) {
    std::printf("    case: %s\n", k.what);
    Station b;
    b.unix_now = k.clock ? a.unix_now + 5000 : 0;
    rebooted_supply(b, k.v, k.i, k.on);
    b.watcher.stored(&sv);
    b.watcher_on = true;
    for (int n = 0; n < 130 && b.watcher.restore_pending(); ++n) {
      b.loop_for(500);
      if (k.clock) b.unix_now += 500;
    }
    CHECK(!b.watcher.restore_pending());
    CHECK_EQ(b.watcher.state(), AutoOffWatcher::State::disarmed);
    CHECK(b.saw_event("autooff_not_rearmed", EventLevel::warning));
    if (!b.saw_text(k.text)) {
      std::printf("    expected \"%s\"\n", k.text);
      b.dump_events();
      CHECK(false);
    }
    CHECK(b.watcher.save_due(b.clock.now_ms()));  // the record is erased
    CHECK_EQ(b.output(), k.on);                   // nothing is switched
  }
  // No reading of the supply for 60 s.
  Station d;
  d.unix_now = a.unix_now;
  d.dead = true;
  d.watcher.stored(&sv);
  d.watcher_on = true;
  const int64_t t0 = d.clock.now_ms();
  while (d.clock.now_ms() - t0 < 55'000) d.loop_for(500);
  CHECK(d.watcher.restore_pending());
  d.loop_for(8000);
  CHECK(d.saw_text("there was no reading of the supply within 60 s after the restart"));
  // A record that could not be read, and one stored while not watching (the output off).
  Station e;
  e.unix_now = kUnix0;
  e.watcher.stored(nullptr);
  e.watcher_on = true;
  e.loop_for(500);
  CHECK(e.saw_text("what was stored could not be read"));
  AutoOffSaved armed_off = sv;
  armed_off.state = static_cast<uint8_t>(AutoOffWatcher::State::armed);
  Station f;
  f.unix_now = kUnix0;
  rebooted_supply(f, 10, 2, true);
  f.watcher.stored(&armed_off);
  f.watcher_on = true;
  f.loop_for(500);
  CHECK(f.saw_text("so it was not watching"));
  // Arming anew while the decision waits replaces the stored record.
  Station g;
  g.unix_now = 0;
  g.watcher.stored(&sv);
  g.watcher_on = true;
  g.loop_for(500);
  REQUIRE(g.watcher.restore_pending());
  AutoOffConfig c;
  c.on_for_ms = 5000;
  REQUIRE(arm(g, c));
  CHECK(!g.watcher.restore_pending());
  g.loop_for(70'000);
  CHECK(!g.saw("autooff_not_rearmed"));
}

TEST(a_clock_time_passed_during_the_reboot_fires_at_once_after_the_re_arm) {
  Station a;
  a.unix_now = kUnix0;
  a.sim.internal_load().set_ohms(10.0f);
  AutoOffConfig c;
  c.at_unix_ms = kUnix0 + 30'000;
  REQUIRE(arm(a, c));
  manual_on(a, 5, 1);
  run(a, 10'000);
  const AutoOffSaved sv = a.watcher.save(a.clock.now_ms(), a.unix_now);
  Station b;
  b.unix_now = kUnix0 + 60'000;  // the time passed while the controller was off
  rebooted_supply(b, 5, 1, true);
  b.watcher.stored(&sv);
  b.watcher_on = true;
  run(b, 2000);
  CHECK(b.saw("autooff_rearmed"));
  CHECK(b.saw_text("The switch-off time set was reached"));
  run(b, 1000);
  CHECK(!b.output());
}

// ---- review fixes: flash wear, the record after a re-arm, a fired off over a reboot ---------------

namespace {

// The firmware's save loop (run_poll_locked): every poll, a due record is written at once.
int loop_saving(Station& s, int64_t ms) {
  int saves = 0;
  const int64_t until = s.clock.now_ms() + ms;
  while (s.clock.now_ms() < until) {
    s.loop_for(50);
    s.unix_now += 50;
    if (s.watcher.save_due(s.clock.now_ms())) {
      ++saves;
      s.watcher.mark_saved(s.clock.now_ms());
    }
  }
  return saves;
}

}  // namespace

TEST(a_paused_watcher_does_not_save_on_every_setpoint_change_of_the_engine) {
  Station s;
  s.unix_now = kUnix0;
  s.sim.internal_load().set_ohms(10.0f);
  AutoOffConfig c;
  c.on_for_ms = 3'600'000;
  REQUIRE(arm(s, c));
  loop_saving(s, 2000);
  RegulatorConfig r;
  r.target_w = 10;
  r.v_max = 20;
  r.i_max = 2;
  REQUIRE(s.start(r).ok);
  int saves = 0;
  for (int k = 0; k < 60; ++k) {  // the load changes, so constant power keeps adjusting V
    s.sim.internal_load().set_ohms(k % 2 ? 10.0f : 12.0f);
    saves += loop_saving(s, 1000);
  }
  CHECK_EQ(s.watcher.state(), AutoOffWatcher::State::armed);  // paused
  CHECK(saves <= 2);
  // While watching in manual mode, a knob turned by the person is still stored at once.
  Station t;
  t.unix_now = kUnix0;
  t.sim.internal_load().set_ohms(10.0f);
  REQUIRE(arm(t, c));
  manual_on(t, 10, 2);
  loop_saving(t, 2000);
  t.sim.set_reg(reg::kVSet, 1100);
  CHECK(loop_saving(t, 1000) >= 1);
}

TEST(the_record_right_after_a_re_arm_keeps_the_last_current) {
  Station a;
  const AutoOffSaved sv = watched_then_saved(a);
  REQUIRE(sv.i > 0.5f);
  Station b;
  b.sim.internal_load().set_ohms(10.0f);
  b.unix_now = a.unix_now + 5000;
  rebooted_supply(b, 10, 2, true);
  b.watcher.stored(&sv);
  b.watcher_on = true;
  for (int k = 0; k < 40 && b.watcher.restore_pending(); ++k) {
    b.loop_for(50);
    b.unix_now += 50;
  }
  REQUIRE(b.watcher.rearmed());
  const AutoOffSaved first = b.watcher.save(b.clock.now_ms(), b.unix_now);
  CHECK(first.i > 0.5f);  // a second reboot within the minute counts Ah and Wh on at this current
  CHECK(first.v > 5.0f);
  // Arming anew forgets the last reading of the earlier watch.
  AutoOffConfig c;
  c.on_for_ms = 60'000;
  b.sim.set_reg(reg::kOutput, 0);
  b.loop_for(600);
  REQUIRE(arm(b, c));
  CHECK_EQ(b.watcher.save(b.clock.now_ms(), b.unix_now).i, 0.0f);
}

TEST(a_fired_auto_off_keeps_its_record_until_the_off_is_confirmed_and_a_reboot_switches_off_again) {
  Station s;
  s.unix_now = kUnix0;
  s.sim.internal_load().set_ohms(10.0f);
  AutoOffConfig c;
  c.on_for_ms = 5000;
  REQUIRE(arm(s, c));
  manual_on(s, 10, 1);
  s.swallow_stop_writes = 3;  // the supply acknowledges the first offs but ignores them
  bool erased_while_on = false;
  AutoOffSaved fired{};
  bool have_fired = false;
  for (int k = 0; k < 400; ++k) {
    s.loop_for(50);
    s.unix_now += 50;
    if (s.watcher.save_due(s.clock.now_ms())) {
      if (!s.watcher.should_store() && s.output()) erased_while_on = true;
      if (s.watcher.state() == AutoOffWatcher::State::off_sent && !have_fired) {
        fired = s.watcher.save(s.clock.now_ms(), s.unix_now);
        have_fired = true;
      }
      s.watcher.mark_saved(s.clock.now_ms());
    }
  }
  CHECK(!erased_while_on);
  REQUIRE(have_fired);
  CHECK_EQ(fired.state, static_cast<uint8_t>(AutoOffWatcher::State::off_sent));
  CHECK(!s.output());
  CHECK(!s.watcher.should_store());  // confirmed: now it goes
  // A reboot while that off was unconfirmed: the output goes off at once (no clock, no reading
  // needed), and it is confirmed like any off.
  Station b;
  b.unix_now = 0;
  rebooted_supply(b, 10, 1, true);
  b.watcher.stored(&fired);
  b.watcher_on = true;
  b.loop_for(100);
  CHECK(!b.watcher.restore_pending());
  CHECK_EQ(b.watcher.state(), AutoOffWatcher::State::off_sent);
  CHECK(b.saw_text("had switched the output off just before the controller restarted"));
  CHECK(b.watcher.should_store());
  b.loop_for(3000);
  CHECK(!b.output());
  CHECK_EQ(b.watcher.state(), AutoOffWatcher::State::disarmed);
}

TEST(a_record_marked_saved_for_an_older_revision_stays_due) {
  Station s;
  s.unix_now = kUnix0;
  AutoOffConfig c;
  c.on_for_ms = 600'000;
  REQUIRE(arm(s, c));
  REQUIRE(s.watcher.save_due(s.clock.now_ms()));
  const uint32_t handed_over = s.watcher.revision();  // queued for NVS
  s.watcher.disarm();                                // changed before the commit
  s.watcher.mark_saved(s.clock.now_ms(), handed_over);
  CHECK(s.watcher.save_due(s.clock.now_ms()));  // the erase must still be written
  s.watcher.mark_saved(s.clock.now_ms(), s.watcher.revision());
  CHECK(!s.watcher.save_due(s.clock.now_ms()));
}

TEST(changing_the_auto_off_while_it_watches_keeps_the_time_on_and_the_counts) {
  Station s;
  s.unix_now = kUnix0;
  s.sim.internal_load().set_ohms(10.0f);
  AutoOffConfig c;
  c.on_for_ms = 60'000;
  REQUIRE(arm(s, c));
  manual_on(s, 10, 2);  // 1 A
  const int64_t t_on = s.clock.now_ms();
  run(s, 40'000);
  REQUIRE(s.watcher.state() == AutoOffWatcher::State::watching);
  const float ah = s.watcher.ah();
  CHECK(ah > 0.01f);
  // The same time and an added condition: it still ends 60 s after the output came on.
  AutoOffConfig d = c;
  d.v_above = 30;
  REQUIRE(arm(s, d));
  CHECK_EQ(s.watcher.state(), AutoOffWatcher::State::watching);
  CHECK(std::strstr(s.watcher.text(), "the time on and the Ah and Wh counted since the output came on are kept") !=
        nullptr);
  CHECK(s.watcher.ah() >= ah);
  CHECK(s.watcher.on_ms(s.clock.now_ms()) >= 40'000);
  int64_t fired = -1;
  for (int k = 0; k < 600 && fired < 0; ++k) {
    s.loop_for(100);
    s.unix_now += 100;
    if (s.saw("autooff_fired")) fired = s.clock.now_ms();
  }
  REQUIRE(fired > 0);
  CHECK(fired - t_on <= 62'000);
  // Armed with the output off, it starts counting when the output comes on, as before.
  Station t;
  REQUIRE(arm(t, c));
  REQUIRE(arm(t, d));
  CHECK_EQ(t.watcher.state(), AutoOffWatcher::State::armed);
}

TEST(an_unconfirmed_auto_off_stays_off_sent_and_stored_until_the_supply_reads_off) {
  Station s;
  s.unix_now = kUnix0;
  s.sim.internal_load().set_ohms(10.0f);
  AutoOffConfig c;
  c.on_for_ms = 5000;
  REQUIRE(arm(s, c));
  manual_on(s, 10, 1);
  run(s, 3000);
  s.dead = true;  // the link is lost when it fires
  run(s, 3000);
  REQUIRE(s.watcher.state() == AutoOffWatcher::State::off_sent);
  run(s, AutoOffWatcher::kConfirmMs + 2000);
  CHECK_EQ(s.latched_stops, 1);
  CHECK(s.saw_event("autooff_unconfirmed", EventLevel::alarm));
  CHECK(s.saw_text("it is sent again until it reads off"));
  CHECK_EQ(s.watcher.state(), AutoOffWatcher::State::off_sent);  // the latch is only in RAM
  CHECK(s.watcher.should_store());                                 // so the record stays
  CHECK_EQ(s.watcher.save(s.clock.now_ms(), s.unix_now).state, static_cast<uint8_t>(AutoOffWatcher::State::off_sent));
  // The link comes back, and the supply acknowledges the first offs but ignores them: it reads on,
  // so the off goes out again; no second alarm, no second latch.
  s.swallow_stop_writes = 2;
  const int stops = s.stop_writes;
  s.dead = false;
  run(s, 2000);
  CHECK(s.stop_writes > stops);
  // Then it reads off: disarmed, and the record goes.
  run(s, 3000);
  CHECK(!s.output());
  CHECK_EQ(s.watcher.state(), AutoOffWatcher::State::disarmed);
  CHECK(!s.watcher.should_store());
  CHECK(s.watcher.save_due(s.clock.now_ms()));
  CHECK_EQ(s.latched_stops, 1);
  int alarms = 0;
  for (const autotest::Ev& e : s.events)
    if (e.name == "autooff_unconfirmed") ++alarms;
  CHECK_EQ(alarms, 1);
  // The boot path with an off_sent record still switches off and confirms.
  const AutoOffSaved fired = [] {
    AutoOffSaved f;
    f.state = static_cast<uint8_t>(AutoOffWatcher::State::off_sent);
    f.has = AutoOffSaved::kHasOnFor;
    f.on_for_ms = 5000;
    return f;
  }();
  Station b;
  rebooted_supply(b, 10, 1, true);
  b.watcher.stored(&fired);
  b.watcher_on = true;
  b.loop_for(3000);
  CHECK(!b.output());
  CHECK_EQ(b.watcher.state(), AutoOffWatcher::State::disarmed);
  CHECK(!b.watcher.should_store());
}

// Found on the owner's RD6024 (firmware 1.40): at 0 V with nothing connected it reports CC while
// 0.000 A flows. A voltage sweep with the default compliance ended at its first point, and the
// constant-power regulator's anti-windup would hold V at 0. The flag counts only when the
// measurement backs it.
TEST(the_cc_flag_counts_only_with_the_current_at_the_limit) {
  SupplyState st;
  st.output = true;
  st.mode = OutputMode::cc;
  st.v_out = 0.0f;
  st.i_out = 0.0f;
  st.v_set = 0.0f;
  st.i_set = 0.4f;
  LinkSnapshot snap;
  snap.state = &st;
  snap.link = LinkState::ok;
  snap.now_ms = 1000;
  snap.status_read_ms = 1000;
  CHECK(!make_auto_reading(snap, true, true).mode.has_value());  // CC flag, 0 A: no mode

  st.i_out = 0.395f;  // the device takes the limit (within the reading's error): CC
  REQUIRE(make_auto_reading(snap, true, true).mode);
  CHECK(*make_auto_reading(snap, true, true).mode == OutputMode::cc);

  // A "mode is cc" condition does not fire on the unbacked flag.
  Condition c;
  c.what = Quantity::mode;
  c.mode = OutputMode::cc;
  st.i_out = 0.0f;
  ConditionWatch w;
  bool fired = false;
  for (int64_t t = 1000; t <= 5000; t += 200) {
    snap.now_ms = t;
    snap.status_read_ms = t;
    fired = w.update(c, make_auto_reading(snap, true, true), 0, 0) || fired;
  }
  CHECK(!fired);

  // CV likewise: the flag counts with the voltage at its setpoint, not at 0 V.
  st.mode = OutputMode::cv;
  st.v_set = 5.0f;
  st.v_out = 0.0f;
  CHECK(!make_auto_reading(snap, true, true).mode.has_value());
  st.v_out = 4.98f;
  REQUIRE(make_auto_reading(snap, true, true).mode);
  CHECK(*make_auto_reading(snap, true, true).mode == OutputMode::cv);
  // At small setpoints the fixed slack applies: 0.05 A limit, 0.04 A read is still CC.
  st.mode = OutputMode::cc;
  st.i_set = 0.05f;
  st.i_out = 0.04f;
  REQUIRE(make_auto_reading(snap, true, true).mode);
  // But never more than half the limit (found in review): a 0.02 A LED compliance with 0.000 A
  // flowing is no CC; with the limit flowing it is.
  st.i_set = 0.02f;
  st.i_out = 0.0f;
  CHECK(!make_auto_reading(snap, true, true).mode.has_value());
  st.i_set = 0.01f;
  CHECK(!make_auto_reading(snap, true, true).mode.has_value());
  st.i_out = 0.01f;
  REQUIRE(make_auto_reading(snap, true, true).mode);
}

// Found in review: a flag the measurement contradicts counts as "not in that mode", so a "for"
// time restarts there instead of running on across it.
TEST(a_contradicted_mode_flag_restarts_the_for_time) {
  SupplyState st;
  st.output = true;
  st.mode = OutputMode::cc;
  st.v_set = 5.0f;
  st.v_out = 3.0f;
  st.i_set = 0.4f;
  st.i_out = 0.4f;  // confirmed CC
  LinkSnapshot snap;
  snap.state = &st;
  snap.link = LinkState::ok;
  Condition c;
  c.what = Quantity::mode;
  c.mode = OutputMode::cc;
  c.for_ms = 500;
  ConditionWatch w;
  bool fired = false;
  auto tick = [&](int64_t t) {
    snap.now_ms = t;
    snap.status_read_ms = t;
    fired = w.update(c, make_auto_reading(snap, true, true), 0, 0) || fired;
  };
  tick(0);
  tick(200);
  st.i_out = 0.0f;  // the CC flag with nothing flowing: contradicted
  tick(400);
  st.i_out = 0.4f;
  tick(600);
  tick(800);
  CHECK(!fired);  // 0.6..0.8 s is only 0.2 s of CC since the break
  tick(1000);
  tick(1100);
  CHECK(fired);   // 0.6..1.1 s: 0.5 s without a break
}

