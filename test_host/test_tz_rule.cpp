// The time zone rule and when the supply's clock is set (tz_rule.h). The offsets of real zones come
// from the browser's zone database (data/zones.txt, written by web/test/zone.test.ts).
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>

#include "testing.h"
#include "tz_rule.h"

using namespace rdc;

namespace {

TzRule rule(const char* text) {
  TzRule r;
  CHECK(tz_parse(text, &r));
  return r;
}

}  // namespace

TEST(the_browsers_rules_give_the_browsers_offsets) {
  std::ifstream f(RDC_ZONES_FILE);
  std::string line;
  int zones = 0, checked = 0;
  while (std::getline(f, line)) {
    if (line.empty() || line[0] == '#') continue;
    std::istringstream in(line);
    std::string zone, tz, at;
    in >> zone >> tz;
    TzRule r;
    if (!tz_parse(tz.c_str(), &r)) {
      std::printf("  %s %s\n", zone.c_str(), tz.c_str());
      CHECK(false);
      continue;
    }
    ++zones;
    while (in >> at) {
      const size_t colon = at.find(':');
      const long long t = std::atoll(at.c_str());
      const long long want = std::atoll(at.c_str() + colon + 1);
      if (tz_offset_s(r, t) != want) std::printf("  %s at %lld\n", zone.c_str(), t);
      CHECK_EQ(static_cast<long long>(tz_offset_s(r, t)), want);
      ++checked;
    }
  }
  CHECK(zones >= 15);
  CHECK(checked > 2000);
}

TEST(rules_that_are_refused) {
  TzRule r;
  r.std_s = 77;
  for (const char* bad : {"", "S", "UTC", "ST0", "STD", "STD25", "STD1:60", "STD-1DST", "STD-1DST,M3.5.0", "STD-1DST,M3.5.0,",
                          "STD-1DST,M3.5.0,M10.5.0/3x", "STD-1DST,M13.5.0,M10.5.0", "STD-1DST,M3.6.0,M10.5.0",
                          "STD-1DST,M3.5.7,M10.5.0", "STD-1DST,M3.5.0/200,M10.5.0", "STD-1DST,J60,J300", "<STD-1",
                          "STD-1DST,M3.0.0,M10.5.0", "STD1 ", "STD0001", "STD-1DST,M3", "STD-1DST,M", "STD-1DST,",
                          "ABCDEFGHIJKLMNOPQRSTUVWXYZABCDEFGHIJKLMNOPQRSTUVWXYZABCDEFGHIJKLMNOPQRSTUVWXYZ0"}) {
    if (tz_parse(bad, &r)) std::printf("  taken: %s\n", bad);
    CHECK(!tz_parse(bad, &r));
  }
  CHECK(!tz_parse(nullptr, &r));
  CHECK_EQ(r.std_s, 77);  // untouched
  CHECK(tz_parse("<+0330>-3:30", &r));
  CHECK_EQ(r.std_s, 12600);
}

TEST(local_time_of_a_moment) {
  const TzRule vienna = rule("STD-1DST,M3.5.0,M10.5.0/3");
  ClockValue c = tz_local_time(vienna, 1798757999);  // 2026-12-31 22:59:59 UTC
  CHECK_EQ(c.year, 2026);
  CHECK_EQ(c.month, 12);
  CHECK_EQ(c.day, 31);
  CHECK_EQ(c.hour, 23);
  CHECK_EQ(c.minute, 59);
  CHECK_EQ(c.second, 59);
  c = tz_local_time(vienna, 1798758000);
  CHECK_EQ(c.year, 2027);
  CHECK_EQ(c.month, 1);
  CHECK_EQ(c.day, 1);
  CHECK_EQ(c.hour, 0);
  REQUIRE(clock_seconds(c).has_value());
  CHECK_EQ(static_cast<long long>(*clock_seconds(c)), 1798758000LL + 3600);
}

TEST(a_clock_value_that_does_not_exist) {
  ClockValue c;
  CHECK(!clock_seconds(c));  // all zero
  c.year = 2027, c.month = 2, c.day = 29;
  CHECK(!clock_seconds(c));
  c.year = 2028;
  CHECK(clock_seconds(c).has_value());
  c.hour = 24;
  CHECK(!clock_seconds(c));
}

TEST(the_supply_clock_is_set_when_it_is_off_and_then_left_alone) {
  ClockKeeper k;
  const int64_t local = 1000000;
  CHECK(!k.due(local + 3, 1000, local, 1000));       // within 3 s: fine
  CHECK(!k.due(local, 1000, local + 4, 5000));       // read 4 s ago, both ran on
  CHECK(k.due(local - 3600, 10000, local, 10000));   // an hour off
  CHECK(!k.due(local - 3600, 10000, local, 10100));  // the same old reading
  CHECK(!k.due(local + 3, 13000, local + 3, 13000));
  CHECK(!k.take_gave_up());
  // daylight saving time
  CHECK(k.due(local + 100, 110000, local + 3700, 110000));
}

TEST(a_supply_that_does_not_take_its_clock_is_not_written_forever) {
  ClockKeeper k;
  int64_t t = 1000;
  int writes = 0, reports = 0;
  for (; t < 3600 * 1000; t += 1000) {
    if (k.due(5, t, 1000000 + t / 1000, t)) ++writes;
    if (k.take_gave_up()) ++reports;
  }
  CHECK_EQ(writes, ClockKeeper::kMaxTries);
  CHECK_EQ(reports, 1);
  k.reset();  // e.g. the zone was changed
  CHECK(k.due(5, t, 1000000 + t / 1000, t));
}
