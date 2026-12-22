// The controller's time zone, for the one thing that needs local time on the device: the supply's
// own clock, which shows local time and has no idea of zones or daylight saving time. Everything
// else is UTC (the API, the recordings) or local time in the browser.
//
// The rule is a POSIX TZ string, e.g. Vienna: "STD-1DST,M3.5.0,M10.5.0/3". The web UI derives it from
// the browser's zone (web/src/lib/zone.ts), so the firmware needs no zone database. The offsets count
// west of UTC as positive (POSIX); the functions here use the usual sign, east positive.
//
// Accepted: "STD<offset>" or "STD<offset>DST[<offset>],M<m>.<w>.<d>[/<time>],M<m>.<w>.<d>[/<time>]".
// Names are 3 to 10 letters, or anything of that length in <>; offsets are [+-]h[h][:mm[:ss]]; times are
// the same with up to 167 h (they may be negative). The Julian-day rules (Jn, n) are not accepted.
#pragma once

#include <cstddef>
#include <cstdint>

#include "rd_models.h"

namespace rdc {

struct TzRule {
  struct Change {
    uint8_t month = 0;     // 1..12
    uint8_t week = 0;      // 1..5, 5: the last one
    uint8_t day = 0;       // 0 Sunday .. 6 Saturday
    int32_t time_s = 7200; // local time before the change, seconds after that day's midnight
  };
  int32_t std_s = 0;  // seconds east of UTC
  int32_t dst_s = 0;
  bool has_dst = false;
  Change start;  // into daylight saving time
  Change end;    // back
};

constexpr size_t kTzTextSize = 64;  // the longest rule text, with its NUL

// False (and `out` untouched) for a text that is not one of the forms above.
bool tz_parse(const char* text, TzRule* out);
// Seconds east of UTC at this time.
int32_t tz_offset_s(const TzRule& rule, int64_t unix_s);
// The date and time a clock in this zone shows.
ClockValue tz_local_time(const TzRule& rule, int64_t unix_s);
// Seconds since 1970 of a date and time taken as UTC; nullopt when it does not exist. For comparing
// two clocks of the same zone.
std::optional<int64_t> clock_seconds(const ClockValue& c);

// When to set the supply's clock by itself: after the start, a change to or from daylight saving
// time, a new time zone, and whenever it drifted more than kMaxOffS. The caller gives a clock value
// just read and writes the local time when this says so.
class ClockKeeper {
 public:
  static constexpr int64_t kMaxOffS = 3;          // the supply's clock has whole seconds
  static constexpr int64_t kAgainMs = 60 * 1000;  // between two writes
  static constexpr uint8_t kMaxTries = 3;         // writes that change nothing, then no more

  // Forget the tries: another supply, or the zone or the switch changed.
  void reset();
  // `shown`: the supply's clock as read at read_ms; `local`: what it should show now, at now_ms (both as
  // clock_seconds). True: write it now (counted as a try).
  bool due(int64_t shown, int64_t read_ms, int64_t local, int64_t now_ms);
  // The last write changed nothing kMaxTries times in a row: the supply does not take it. True once.
  bool take_gave_up();

 private:
  uint8_t tries_ = 0;
  bool gave_up_ = false;
  bool reported_ = false;
  bool written_ = false;
  int64_t written_ms_ = 0;
};

}  // namespace rdc
