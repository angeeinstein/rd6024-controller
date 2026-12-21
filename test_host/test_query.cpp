// Query values for the firmware's GET endpoints (query.h) and the channel selection of the chart
// data (rec_format.h select_channels): what is refused, never cut or guessed.
#include <cmath>
#include <cstring>
#include <string>

#include "query.h"
#include "rec_format.h"
#include "testing.h"

using namespace rdc;

TEST(query_values_are_found_decoded_or_refused) {
  char v[16];
  CHECK_EQ(query_get("a=1&from_utc=2026-12-20T14%3A00%3A00Z&b=x+y", "b", v, sizeof v), QueryStatus::ok);
  CHECK_EQ(v, "x y");
  CHECK_EQ(query_get("a=1&b=2", "c", v, sizeof v), QueryStatus::absent);
  CHECK_EQ(query_get("ab=1", "a", v, sizeof v), QueryStatus::absent);  // a longer key is another key
  CHECK_EQ(query_get("a", "a", v, sizeof v), QueryStatus::absent);
  CHECK_EQ(query_get(nullptr, "a", v, sizeof v), QueryStatus::absent);
  CHECK_EQ(query_get("a=", "a", v, sizeof v), QueryStatus::ok);  // present and empty
  CHECK_EQ(v, "");
  double d = 0;
  CHECK_EQ(query_number("a=", "a", 0, 1, d), QueryStatus::bad);  // an empty number is no number
  // An over-long value is refused, never taken as absent or cut.
  CHECK_EQ(query_get("a=0123456789abcdef", "a", v, sizeof v), QueryStatus::too_long);
  CHECK_EQ(v, "");
  char t[40];
  CHECK_EQ(query_get("from_utc=2026-12-20T14%3A00%3A00Z", "from_utc", t, sizeof t), QueryStatus::ok);
  CHECK_EQ(t, "2026-12-20T14:00:00Z");
}

TEST(query_numbers_are_finite_and_in_range_before_any_cast) {
  double d = -7;
  CHECK_EQ(query_number("max_points=2000", "max_points", 1, 5000, d), QueryStatus::ok);
  CHECK_EQ(d, 2000.0);
  for (const char* q : {"max_points=nan", "max_points=inf", "max_points=1e20", "max_points=0", "max_points=12x",
                        "max_points=-5"}) {
    d = -7;
    CHECK_EQ(query_number(q, "max_points", 1, 5000, d), QueryStatus::bad);
    CHECK_EQ(d, -7.0);  // untouched
  }
  CHECK_EQ(query_number("to_s=1e300", "to_s", 0, 1e9, d), QueryStatus::bad);
  CHECK_EQ(query_number("x=1", "to_s", 0, 1e9, d), QueryStatus::absent);
  CHECK_EQ(query_number(("to_s=" + std::string(60, '1')).c_str(), "to_s", 0, 1e9, d), QueryStatus::too_long);
  CHECK_EQ(query_number("tz_offset_min=-60", "tz_offset_min", -720, 840, d), QueryStatus::ok);
  CHECK_EQ(d, -60.0);
}

TEST(chart_channels_are_the_recordings_own_once_each) {
  using namespace rdc::rec;
  const uint8_t rec[] = {kOutV, kOutI, kInV};
  uint8_t pos[kMaxChannels];
  size_t n = 99;
  char err[80];
  CHECK(select_channels(nullptr, rec, 3, pos, &n, err, sizeof err));
  CHECK_EQ(n, 3u);
  CHECK(select_channels("in.v,out1.v", rec, 3, pos, &n, err, sizeof err));
  CHECK_EQ(n, 2u);
  CHECK_EQ(pos[0], 2);
  CHECK_EQ(pos[1], 0);
  CHECK(!select_channels("in.v,in.v", rec, 3, pos, &n, err, sizeof err));  // twice
  CHECK(std::strstr(err, "named twice") != nullptr);
  CHECK_EQ(n, 0u);
  CHECK(!select_channels("temp.ext", rec, 3, pos, &n, err, sizeof err));  // not in this recording
  CHECK(std::strstr(err, "has no channel \"temp.ext\"") != nullptr);
  CHECK(!select_channels("nope", rec, 3, pos, &n, err, sizeof err));
  CHECK(!select_channels("out1.v,", rec, 3, pos, &n, err, sizeof err));  // an empty name
  CHECK(!select_channels(std::string(100, 'x').c_str(), rec, 3, pos, &n, err, sizeof err));
  // The review's overflow: "in.v" 32 times can never write past the table (the second is refused).
  std::string many;
  for (int k = 0; k < 32; ++k) many += k ? ",in.v" : "in.v";
  CHECK(!select_channels(many.c_str(), rec, 3, pos, &n, err, sizeof err));
  CHECK(n <= 3u);
}
