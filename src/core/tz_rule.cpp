#include "tz_rule.h"

#include <cstdlib>
#include <cstring>

namespace rdc {

namespace {

constexpr int64_t kDay = 86400;

// Days since 1970-01-01 of a civil date (Howard Hinnant's algorithm).
int64_t days_from_civil(int64_t y, int m, int d) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const int64_t yoe = y - era * 400;
  const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + doe - 719468;
}

void civil_from_days(int64_t z, int64_t* year, int* month, int* day) {
  z += 719468;
  const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  const int64_t doe = z - era * 146097;
  const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const int64_t mp = (5 * doy + 2) / 153;
  *day = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
  *month = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
  *year = yoe + era * 400 + (*month <= 2 ? 1 : 0);
}

int64_t floor_div(int64_t a, int64_t b) { return a / b - ((a % b != 0 && (a < 0) != (b < 0)) ? 1 : 0); }

int days_in_month(int64_t y, int m) {
  return static_cast<int>((m == 12 ? days_from_civil(y + 1, 1, 1) : days_from_civil(y, m + 1, 1)) -
                          days_from_civil(y, m, 1));
}

bool letter(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
bool digit(char c) { return c >= '0' && c <= '9'; }

bool parse_name(const char** p) {
  const char* s = *p;
  size_t n = 0;
  if (*s == '<') {
    ++s;
    while (*s != '\0' && *s != '>') ++s, ++n;
    if (*s != '>') return false;
    ++s;
  } else {
    while (letter(*s)) ++s, ++n;
  }
  if (n < 3 || n > 10) return false;
  *p = s;
  return true;
}

bool parse_number(const char** p, int max, int* out) {
  if (!digit(**p)) return false;
  int v = 0;
  for (int k = 0; digit(**p); ++k, ++*p) {
    if (k == 3) return false;
    v = v * 10 + (**p - '0');
  }
  if (v > max) return false;
  *out = v;
  return true;
}

// [+-]h[:mm[:ss]] in seconds.
bool parse_time(const char** p, int max_h, int32_t* out) {
  int sign = 1;
  if (**p == '+' || **p == '-') sign = *(*p)++ == '-' ? -1 : 1;
  int h = 0, m = 0, s = 0;
  if (!parse_number(p, max_h, &h)) return false;
  if (**p == ':') {
    ++*p;
    if (!parse_number(p, 59, &m)) return false;
    if (**p == ':') {
      ++*p;
      if (!parse_number(p, 59, &s)) return false;
    }
  }
  *out = sign * (h * 3600 + m * 60 + s);
  return true;
}

bool parse_change(const char** p, TzRule::Change* out) {
  int m = 0, w = 0, d = 0;
  if (*(*p)++ != ',') return false;
  if (*(*p)++ != 'M') return false;
  if (!parse_number(p, 12, &m) || m < 1 || *(*p)++ != '.') return false;
  if (!parse_number(p, 5, &w) || w < 1 || *(*p)++ != '.') return false;
  if (!parse_number(p, 6, &d)) return false;
  TzRule::Change c;
  c.month = static_cast<uint8_t>(m);
  c.week = static_cast<uint8_t>(w);
  c.day = static_cast<uint8_t>(d);
  if (**p == '/') {
    ++*p;
    if (!parse_time(p, 167, &c.time_s)) return false;
  }
  *out = c;
  return true;
}

// The change in this year as local seconds since 1970 (in the time before the change).
int64_t change_local_s(const TzRule::Change& c, int64_t year) {
  const int64_t first = days_from_civil(year, c.month, 1);
  const int first_wd = static_cast<int>(((first % 7) + 7 + 4) % 7);  // 1970-01-01 was a Thursday
  int day = 1 + (c.day - first_wd + 7) % 7 + (c.week - 1) * 7;
  while (day > days_in_month(year, c.month)) day -= 7;
  return (first + day - 1) * kDay + c.time_s;
}

}  // namespace

bool tz_parse(const char* text, TzRule* out) {
  if (text == nullptr || out == nullptr || std::strlen(text) >= kTzTextSize) return false;
  const char* p = text;
  TzRule r;
  int32_t west = 0;
  if (!parse_name(&p) || !parse_time(&p, 24, &west)) return false;
  r.std_s = -west;
  r.dst_s = r.std_s;
  if (*p != '\0') {
    if (!parse_name(&p)) return false;
    r.has_dst = true;
    r.dst_s = r.std_s + 3600;
    if (*p != ',') {
      if (!parse_time(&p, 24, &west)) return false;
      r.dst_s = -west;
    }
    // Each check stops at the text's end, so *p++ above never passes it.
    if (*p != ',' || !parse_change(&p, &r.start)) return false;
    if (*p != ',' || !parse_change(&p, &r.end)) return false;
    if (*p != '\0') return false;
  }
  *out = r;
  return true;
}

int32_t tz_offset_s(const TzRule& rule, int64_t unix_s) {
  if (!rule.has_dst) return rule.std_s;
  int64_t year = 0;
  int month = 0, day = 0;
  civil_from_days(floor_div(unix_s + rule.std_s, kDay), &year, &month, &day);
  const int64_t start = change_local_s(rule.start, year) - rule.std_s;
  const int64_t end = change_local_s(rule.end, year) - rule.dst_s;
  // The southern half of the world has its summer across the new year: start is after end.
  const bool dst = start < end ? (unix_s >= start && unix_s < end) : (unix_s >= start || unix_s < end);
  return dst ? rule.dst_s : rule.std_s;
}

ClockValue tz_local_time(const TzRule& rule, int64_t unix_s) {
  const int64_t local = unix_s + tz_offset_s(rule, unix_s);
  const int64_t days = floor_div(local, kDay);
  const int64_t s = local - days * kDay;
  int64_t year = 0;
  int month = 0, day = 0;
  civil_from_days(days, &year, &month, &day);
  ClockValue c;
  c.year = static_cast<uint16_t>(year);
  c.month = static_cast<uint16_t>(month);
  c.day = static_cast<uint16_t>(day);
  c.hour = static_cast<uint16_t>(s / 3600);
  c.minute = static_cast<uint16_t>(s / 60 % 60);
  c.second = static_cast<uint16_t>(s % 60);
  return c;
}

std::optional<int64_t> clock_seconds(const ClockValue& c) {
  if (c.month < 1 || c.month > 12 || c.day < 1 || c.day > days_in_month(c.year, c.month) || c.hour > 23 ||
      c.minute > 59 || c.second > 59) {
    return std::nullopt;
  }
  return days_from_civil(c.year, c.month, c.day) * kDay + c.hour * 3600 + c.minute * 60 + c.second;
}

void ClockKeeper::reset() { *this = ClockKeeper(); }

bool ClockKeeper::due(int64_t shown, int64_t read_ms, int64_t local, int64_t now_ms) {
  const int64_t should = local - (now_ms - read_ms) / 1000;  // what it should have shown when it was read
  const int64_t off = shown > should ? shown - should : should - shown;
  if (written_ && read_ms <= written_ms_) return false;  // read before the last write took effect
  if (off <= kMaxOffS) {
    tries_ = 0;
    gave_up_ = false;
    reported_ = false;
    return false;
  }
  if (gave_up_ || (written_ && now_ms - written_ms_ < kAgainMs)) return false;
  if (tries_ >= kMaxTries) {
    gave_up_ = true;
    return false;
  }
  ++tries_;
  written_ = true;
  written_ms_ = now_ms;
  return true;
}

bool ClockKeeper::take_gave_up() {
  if (!gave_up_ || reported_) return false;
  reported_ = true;
  return true;
}

}  // namespace rdc
