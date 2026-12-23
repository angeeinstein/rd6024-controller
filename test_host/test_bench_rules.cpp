// The Benchlink connection's rules: the checks of its settings and the "output off while away" rule.
#include <cstring>
#include <string>

#include "bench_rules.h"
#include "testing.h"

using namespace rdc::bench;
using rdc::Protection;

namespace {

std::string hub(const char* typed) {
  char out[kHubMax + 1], err[200] = "";
  return normalize_hub(typed, out, sizeof(out), err, sizeof(err)) ? out : std::string("! ") + err;
}
bool refused(const char* typed) {
  const std::string s = hub(typed);
  return s.size() > 10 && s[0] == '!';
}

}  // namespace

TEST(hub_address_forms) {
  CHECK_EQ(hub("wss://benchlink.example.com"), "wss://benchlink.example.com");
  CHECK_EQ(hub("https://benchlink.example.com/"), "wss://benchlink.example.com");
  CHECK_EQ(hub("benchlink.example.com"), "wss://benchlink.example.com");
  CHECK_EQ(hub("wss://benchlink.example.com/device/connect"), "wss://benchlink.example.com/device/connect");
  CHECK_EQ(hub("http://192.168.1.20:8799"), "ws://192.168.1.20:8799");
  CHECK_EQ(hub("ws://[fd00::1]:8799"), "ws://[fd00::1]:8799");
  CHECK(hub_is_plain("ws://192.168.1.20"));
  CHECK(!hub_is_plain("wss://192.168.1.20"));
}

TEST(hub_address_refused) {
  CHECK(refused(""));
  CHECK(refused(nullptr));
  CHECK(refused("mqtt://host"));
  CHECK(refused("wss://"));
  CHECK(refused("wss:///path"));
  CHECK(refused("wss://user:pw@host"));
  CHECK(refused("wss://host/device/connect?device_id=x"));
  CHECK(refused("wss://host:0"));
  CHECK(refused("wss://host:65536"));
  CHECK(refused("wss://host:12x"));
  CHECK(refused("wss://ho st"));
  CHECK(refused("wss://h\r\nX-Header: 1"));  // it goes into an HTTP request
  CHECK(refused("wss://ho%st"));
  CHECK(refused("ws://[fd00::1"));
  CHECK(refused((std::string("wss://") + std::string(195, 'a')).c_str()));
  CHECK(!refused((std::string("wss://") + std::string(194, 'a')).c_str()));
  char small[10], err[80];
  CHECK(!normalize_hub("wss://benchlink.example.com", small, sizeof(small), err, sizeof(err)));
  CHECK_EQ(std::string(small), "");
}

TEST(device_id_and_key) {
  char err[200];
  CHECK(check_device_id("rd6024", err, sizeof(err)));
  CHECK(check_device_id("psu-1_a", err, sizeof(err)));
  CHECK(!check_device_id("", err, sizeof(err)));
  CHECK(!check_device_id("-psu", err, sizeof(err)));
  CHECK(!check_device_id("RD6024", err, sizeof(err)));
  CHECK(check_device_id(std::string(64, 'a').c_str(), err, sizeof(err)));
  CHECK(!check_device_id(std::string(65, 'a').c_str(), err, sizeof(err)));
  CHECK(check_key(std::string(43, 'k').c_str(), err, sizeof(err)));
  CHECK(!check_key("short", err, sizeof(err)));
  CHECK(!check_key("with a space in it", err, sizeof(err)));
  CHECK(!check_key("line\r\nbreak-in-it", err, sizeof(err)));
  CHECK(!check_key(std::string(129, 'k').c_str(), err, sizeof(err)));
  CHECK(!check_key(nullptr, nullptr, 0));
}

TEST(off_after_range) {
  CHECK(check_off_after(0, nullptr, 0));
  CHECK(!check_off_after(9, nullptr, 0));
  CHECK(check_off_after(10, nullptr, 0));
  CHECK(check_off_after(86400, nullptr, 0));
  CHECK(!check_off_after(86401, nullptr, 0));
}

TEST(away_rule_is_off_by_default) {
  AwayRule r;
  CHECK(!r.due(1000000000, false));
  r.configure(0, true, 0);
  CHECK(!r.due(1000000000, false));
  r.configure(0, false, 60);  // Benchlink itself is off
  CHECK(!r.due(1000000000, false));
}

TEST(away_rule_counts_from_the_loss) {
  AwayRule r;
  r.configure(0, true, 60);
  CHECK(!r.due(50000, true));
  CHECK(!r.due(100000, true));
  CHECK(!r.due(100100, false));
  CHECK(!r.due(159999, false));
  CHECK(r.due(160000, false));
  CHECK(r.due(161000, false));  // not accepted yet: asked again
  r.done();
  CHECK(!r.due(162000, false));
  CHECK(!r.due(99999999, false));  // once per absence
  CHECK(!r.due(100000000, true));
  CHECK(!r.due(100000000 + 59999, false));
  CHECK(r.due(100000000 + 60000, false));
}

TEST(away_rule_counts_from_the_start_without_a_connection) {
  AwayRule r;
  r.configure(5000, true, 60);
  CHECK(!r.due(64999, false));
  CHECK(r.due(65000, false));
}

TEST(away_rule_switched_on_during_an_absence) {
  AwayRule r;
  r.configure(0, true, 0);
  CHECK(!r.due(1000, true));
  CHECK(!r.due(3600000, false));
  r.configure(3600000, true, 60);  // the absence before it does not count
  CHECK(!r.due(3600001, false));
  r.configure(3630000, true, 60);  // unchanged: the time goes on
  CHECK(r.due(3660000, false));
}

TEST(pairing_codes) {
  char d[kPairCodeLen + 1], err[100] = "";
  for (const char* typed : {"12345678", "1234 5678", " 1234-5678 ", "1 2 3 4 5 6 7 8"}) {
    CHECK(parse_pair_code(typed, d, err, sizeof(err)));
    CHECK_EQ(std::string(d), "12345678");
  }
  for (const char* typed : {"", "1234567", "123456789", "1234 567a", "https://x/#12345678"}) {
    CHECK(!parse_pair_code(typed, d, err, sizeof(err)));
    CHECK_EQ(std::string(d), "");
  }
  CHECK(std::strstr(err, "8 digits") != nullptr);
}

TEST(waiting_for_a_reading) {
  WaitRule w;
  w.above = 5.0f;
  CHECK(!w.step(0, 4.0f));
  CHECK(!w.step(100, std::nullopt));
  CHECK(!w.step(200, 5.0f));
  CHECK(w.step(300, 5.1f));
  w = WaitRule();
  w.below = 1.0f;
  w.for_ms = 1000;
  CHECK(!w.step(0, 0.5f));
  CHECK(!w.step(900, 0.5f));
  CHECK(!w.step(950, std::nullopt));  // not known: the time starts again
  CHECK(!w.step(1100, 0.5f));
  CHECK(!w.step(2000, 0.5f));
  CHECK(w.step(2100, 0.5f));
}

TEST(waiting_does_not_count_time_without_a_look) {
  WaitRule w;
  w.above = 1.0f;
  w.for_ms = 5000;
  CHECK(!w.step(0, 5.0f));
  CHECK(!w.step(20000, 5.0f));
  for (int64_t t = 21000; t < 25000; t += 1000) CHECK(!w.step(t, 5.0f));
  CHECK(w.step(25000, 5.0f));
}

TEST(waiting_until_a_reading_is_steady) {
  WaitRule w;
  w.within = 0.1f;
  w.for_ms = 1000;
  CHECK(!w.step(0, 1.00f));
  CHECK(!w.step(500, 1.08f));
  CHECK(!w.step(900, 1.15f));  // 0.15 apart: starts again here
  CHECK(!w.step(1500, 1.10f));
  CHECK(!w.step(1800, 1.18f));
  CHECK(w.step(1900, 1.12f));
}

TEST(away_off_is_given_until_the_output_reads_off) {
  using Act = AwayOff::Act;
  AwayOff a;
  a.configure(0, true, 60);
  AwayOff::Supply on;
  on.answers = on.settled = true;
  CHECK(a.step(1000, true, on) == Act::none);
  CHECK(a.step(60999, false, on) == Act::none);
  CHECK(a.step(61000, false, on) == Act::switch_off);
  AwayOff::Supply waiting = on;
  waiting.settled = false;
  CHECK(a.step(61500, false, waiting) == Act::none);
  CHECK(a.step(70000, false, on) == Act::none);  // the write was lost
  CHECK(a.step(71000, false, on) == Act::alarm);
  CHECK(a.step(71500, false, on) == Act::switch_off);
  CHECK(a.step(80000, false, on) == Act::none);
  CHECK(a.step(81500, false, on) == Act::switch_off);  // again and again, but told only once
  AwayOff::Supply off = on;
  off.off = true;
  CHECK(a.step(82000, false, off) == Act::confirmed);
  CHECK(a.step(82500, false, off) == Act::none);
  CHECK(a.step(99999999, false, on) == Act::none);  // switched on again by a person: it stays on
}

TEST(away_off_waits_for_a_supply_that_answers) {
  using Act = AwayOff::Act;
  AwayOff a;
  a.configure(0, true, 10);
  AwayOff::Supply gone;  // nothing is known: not taken as off
  gone.off = true;
  CHECK(a.step(10000, false, gone) == Act::none);
  CHECK(a.step(20000, false, gone) == Act::alarm);
  CHECK(a.step(30000, false, gone) == Act::none);
  AwayOff::Supply on;
  on.answers = on.settled = true;
  CHECK(a.step(40000, false, on) == Act::switch_off);
  on.off = true;
  on.engine = true;  // a charge between two pulses, or one that is ending
  CHECK(a.step(41000, false, on) == Act::none);
  on.engine = false;
  CHECK(a.step(42000, false, on) == Act::confirmed);
}

TEST(away_off_says_nothing_when_it_is_off_already) {
  using Act = AwayOff::Act;
  AwayOff a;
  a.configure(0, true, 10);
  AwayOff::Supply off;
  off.answers = off.settled = off.off = true;
  CHECK(a.step(10000, false, off) == Act::none);
  off.off = false;
  CHECK(a.step(30000, false, off) == Act::none);
}

TEST(away_off_starts_again_after_local_mode) {
  using Act = AwayOff::Act;
  AwayOff a;
  a.configure(0, true, 10);
  AwayOff::Supply s;
  s.local = true;
  CHECK(a.step(900000, false, s) == Act::none);
  s.local = false;
  s.answers = s.settled = true;
  CHECK(a.step(901000, false, s) == Act::none);
  CHECK(a.step(910000, false, s) == Act::switch_off);
}

TEST(a_trip_is_kept_until_it_is_reset) {
  TripLatch t;
  t.on_status(Protection::none, true, true);
  CHECK(t.latched() == Protection::none);
  t.on_status(Protection::ocp, false, true);
  CHECK(t.latched() == Protection::ocp);
  t.on_status(Protection::none, false, true);  // an "output off" made the supply forget it
  t.on_status(std::nullopt, std::nullopt, true);
  CHECK(t.latched() == Protection::ocp);
  t.reset();
  CHECK(t.latched() == Protection::ocp);  // not before the supply was read
  t.on_status(Protection::none, false, false);
  CHECK(t.latched() == Protection::ocp);
  t.on_status(Protection::none, false, true);
  CHECK(t.latched() == Protection::none);
  t.on_status(Protection::ovp, false, true);
  t.on_status(Protection::none, true, false);  // a person switched it on again
  CHECK(t.latched() == Protection::none);
}

TEST(a_reset_that_failed_leaves_the_trip) {
  TripLatch t;
  t.on_status(Protection::other, false, true);
  t.reset();
  t.on_status(Protection::other, false, false);
  t.on_status(Protection::other, false, true);  // still tripped after the write: this reset is over
  t.on_status(Protection::none, false, true);   // a later "off" is no reset
  CHECK(t.latched() == Protection::other);
  t.reset();
  t.on_status(Protection::none, false, true);
  CHECK(t.latched() == Protection::none);
}

TEST(steady_within_exactly_one_step) {
  for (float v : {1.0f, 3.3f, 5.0f, 12.0f, 24.0f, 59.99f})
    for (float step : {0.01f, 0.001f, 0.0001f}) {
      WaitRule r;
      r.within = step;
      r.for_ms = 1000;
      bool done = false;
      for (int k = 0; k <= 5; ++k) done = r.step(k * 250, k % 2 ? v + step : v);
      CHECK(done);
      WaitRule more;
      more.within = step;
      more.for_ms = 1000;
      for (int k = 0; k <= 5; ++k) CHECK(!more.step(k * 250, k % 2 ? v + 2 * step : v));
    }
}
