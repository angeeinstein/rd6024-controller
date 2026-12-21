#include "rec_csv.h"

#include <cmath>
#include <cstring>

#include "text_buf.h"

namespace rdc {
namespace rec {

namespace {

// Appends into a fixed buffer; remembers when something did not fit.
struct Out {
  char* p;
  size_t size;
  size_t len = 0;
  bool ok = true;
  Out(char* buf, size_t sz) : p(buf), size(sz) {}
  void c(char ch) {
    if (len + 1 < size) {
      p[len++] = ch;
    } else {
      ok = false;
    }
  }
  void s(const char* text, size_t n) {
    for (size_t k = 0; k < n; ++k) c(text[k]);
  }
  void s(const char* text) { s(text, std::strlen(text)); }
  size_t done() {
    if (size > 0) p[len < size ? len : size - 1] = '\0';
    return ok ? len : 0;
  }
};

char delim(const CsvOptions& o) {
  switch (o.delimiter) {
    case CsvDelimiter::comma: return ',';
    case CsvDelimiter::semicolon: return ';';
    case CsvDelimiter::tab: return '\t';
  }
  return ',';
}
char decsep(const CsvOptions& o) { return o.decimal == CsvDecimal::comma ? ',' : '.'; }

void digits(Out& out, int64_t v, int width) {
  char tmp[24];
  int k = 0;
  uint64_t u = v < 0 ? static_cast<uint64_t>(-(v + 1)) + 1u : static_cast<uint64_t>(v);
  do {
    tmp[k++] = static_cast<char>('0' + u % 10);
    u /= 10;
  } while (u && k < 23);
  while (k < width && k < 23) tmp[k++] = '0';
  if (v < 0) out.c('-');
  while (k > 0) out.c(tmp[--k]);
}

int64_t floor_div(int64_t a, int64_t b) {
  int64_t q = a / b;
  if ((a % b != 0) && ((a < 0) != (b < 0))) --q;
  return q;
}

// Days since 1970-01-01 to year, month, day (proleptic Gregorian; H. Hinnant's civil_from_days).
void civil(int64_t days, int64_t& y, int& m, int& d) {
  days += 719468;
  const int64_t era = floor_div(days, 146097);
  const int64_t doe = days - era * 146097;
  const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  y = yoe + era * 400;
  const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const int64_t mp = (5 * doy + 2) / 153;
  d = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
  m = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
  if (m <= 2) ++y;
}

struct Civil {
  int64_t y;
  int mo, d, h, mi, s, ms;
};
Civil civil_ms(int64_t ms) {
  Civil c{};
  const int64_t days = floor_div(ms, 86400000);
  int64_t rest = ms - days * 86400000;
  civil(days, c.y, c.mo, c.d);
  c.h = static_cast<int>(rest / 3600000);
  rest %= 3600000;
  c.mi = static_cast<int>(rest / 60000);
  rest %= 60000;
  c.s = static_cast<int>(rest / 1000);
  c.ms = static_cast<int>(rest % 1000);
  return c;
}

void number_cell(Out& out, float v, int decimals, char sep) {
  char tmp[40];
  const size_t n = csv_number(v, decimals, sep, tmp, sizeof tmp);
  out.s(tmp, n);
}

// The time cell and the value cells of a row (no marker cell, no line end).
void row_cells(Out& out, const CsvOptions& o, const PartHeader& h, const CsvRowTime& t, const StepValue* v) {
  const char d = delim(o);
  const char sep = decsep(o);
  switch (o.time) {
    case CsvTime::utc:
    case CsvTime::local:
      if (t.has_unix) {
        char tmp[40];
        const bool utc = o.time == CsvTime::utc;
        const size_t n = csv_iso_time(t.unix_ms, utc ? 0 : o.tz_offset_min, utc, tmp, sizeof tmp);
        out.s(tmp, n);
      }
      break;
    case CsvTime::seconds: {
      const int64_t ms = t.since_start_ms;
      const int64_t a = ms < 0 ? -ms : ms;
      if (ms < 0) out.c('-');
      digits(out, a / 1000, 1);
      out.c(sep);
      digits(out, a % 1000, 3);
      break;
    }
  }
  const bool all = o.values == CsvValues::all && h.kind == Kind::steps;
  for (size_t c = 0; c < h.channel_count; ++c) {
    const int dec = h.channels[c].decimals;
    if (all) {
      out.c(d);
      number_cell(out, v[c].min, dec, sep);
      out.c(d);
      number_cell(out, v[c].mean, dec, sep);
      out.c(d);
      number_cell(out, v[c].max, dec, sep);
    } else {
      out.c(d);
      number_cell(out, v[c].mean, dec, sep);
    }
  }
}

void escaped(Out& out, const char* text) {
  for (const char* p = text; *p; ++p) {
    if (*p == '"') out.c('"');
    out.c(*p);
  }
}

bool word(const char* s, const char* w) { return s != nullptr && std::strcmp(s, w) == 0; }

}  // namespace

bool parse_csv_delimiter(const char* s, CsvDelimiter& out) {
  if (word(s, "comma")) {
    out = CsvDelimiter::comma;
    return true;
  }
  if (word(s, "semicolon")) {
    out = CsvDelimiter::semicolon;
    return true;
  }
  if (word(s, "tab")) {
    out = CsvDelimiter::tab;
    return true;
  }
  return false;
}
bool parse_csv_decimal(const char* s, CsvDecimal& out) {
  if (word(s, "point")) {
    out = CsvDecimal::point;
    return true;
  }
  if (word(s, "comma")) {
    out = CsvDecimal::comma;
    return true;
  }
  return false;
}
bool parse_csv_time(const char* s, CsvTime& out) {
  if (word(s, "utc")) {
    out = CsvTime::utc;
    return true;
  }
  if (word(s, "local")) {
    out = CsvTime::local;
    return true;
  }
  if (word(s, "seconds")) {
    out = CsvTime::seconds;
    return true;
  }
  return false;
}
bool parse_csv_values(const char* s, CsvValues& out) {
  if (word(s, "mean")) {
    out = CsvValues::mean;
    return true;
  }
  if (word(s, "all")) {
    out = CsvValues::all;
    return true;
  }
  return false;
}

bool csv_options_ok(const CsvOptions& o, char* err, size_t err_size) {
  TextBuf t(err, err != nullptr ? err_size : 0);
  if (o.decimal == CsvDecimal::comma && o.delimiter == CsvDelimiter::comma) {
    if (err) t.s("A decimal comma needs another delimiter than the comma (semicolon or tab).");
    return false;
  }
  if (o.tz_offset_min < kMinTzOffsetMin || o.tz_offset_min > kMaxTzOffsetMin) {
    if (err) t.s("The time zone offset must be between -720 and 840 minutes.");
    return false;
  }
  return true;
}

size_t csv_number(float value, int decimals, char separator, char* out, size_t size) {
  Out o(out, size);
  if (!std::isfinite(value)) return o.done();
  if (decimals < 0) decimals = 0;
  if (decimals > kMaxCsvDecimals) decimals = kMaxCsvDecimals;
  int64_t scale = 1;
  for (int k = 0; k < decimals; ++k) scale *= 10;
  const double x = static_cast<double>(value) * static_cast<double>(scale);
  if (!(x > -9e15 && x < 9e15)) return o.done();
  int64_t r = static_cast<int64_t>(x < 0 ? x - 0.5 : x + 0.5);  // half away from zero
  if (r < 0) {
    o.c('-');
    r = -r;
  }
  digits(o, r / scale, 1);
  if (decimals > 0) {
    o.c(separator);
    digits(o, r % scale, decimals);
  }
  return o.done();
}

size_t csv_iso_time(int64_t unix_ms, int32_t offset_min, bool zulu, char* out, size_t size) {
  Out o(out, size);
  const Civil c = civil_ms(unix_ms + static_cast<int64_t>(offset_min) * 60000);
  digits(o, c.y, 4);
  o.c('-');
  digits(o, c.mo, 2);
  o.c('-');
  digits(o, c.d, 2);
  o.c('T');
  digits(o, c.h, 2);
  o.c(':');
  digits(o, c.mi, 2);
  o.c(':');
  digits(o, c.s, 2);
  o.c('.');
  digits(o, c.ms, 3);
  if (zulu) {
    o.c('Z');
  } else {
    const int32_t a = offset_min < 0 ? -offset_min : offset_min;
    o.c(offset_min < 0 ? '-' : '+');
    digits(o, a / 60, 2);
    o.c(':');
    digits(o, a % 60, 2);
  }
  return o.done();
}

size_t csv_header(const CsvOptions& o, const PartHeader& h, char* out, size_t size) {
  Out w(out, size);
  const char d = delim(o);
  if (o.bom) w.s("\xEF\xBB\xBF");
  switch (o.time) {
    case CsvTime::utc: w.s("time_utc"); break;
    case CsvTime::local: w.s("time_local"); break;
    case CsvTime::seconds: w.s("time_s"); break;
  }
  const bool all = o.values == CsvValues::all && h.kind == Kind::steps;
  static const char* const kParts[3] = {"_min", "_mean", "_max"};
  for (size_t c = 0; c < h.channel_count; ++c) {
    const ChannelEntry& e = h.channels[c];
    for (int k = 0; k < (all ? 3 : 1); ++k) {
      w.c(d);
      w.s(e.name.data());
      if (all) w.s(kParts[k]);
      if (e.unit[0] != '\0') {
        w.c('_');
        w.s(e.unit.data());
      }
    }
  }
  if (o.markers) {
    w.c(d);
    w.s("marker");
  }
  w.s("\r\n");
  return w.done();
}

size_t csv_row(const CsvOptions& o, const PartHeader& h, const CsvRowTime& t, const StepValue* v,
               const char* const* markers, size_t marker_count, char* out, size_t size) {
  Out w(out, size);
  row_cells(w, o, h, t, v);
  if (o.markers) {
    w.c(delim(o));
    if (marker_count > 0) {
      w.c('"');
      for (size_t k = 0; k < marker_count; ++k) {
        if (k > 0) w.s(kMarkerJoin);
        escaped(w, markers[k] ? markers[k] : "");
      }
      w.c('"');
    }
  }
  w.s("\r\n");
  return w.done();
}

size_t csv_file_name(const char* name, int64_t start_unix_ms, const char* fallback, char* out, size_t size) {
  char stem[kCsvNameMax + 1];
  size_t n = 0;
  const char* p = name ? name : "";
  while (*p != '\0' && n < kCsvNameMax) {
    const unsigned char ch = static_cast<unsigned char>(*p);
    const bool keep = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
                      ch == '-' || ch == '.';
    ++p;
    if (keep) {
      stem[n++] = static_cast<char>(ch);
      continue;
    }
    // One UTF-8 character is one character: skip its continuation bytes.
    if (ch >= 0xC0)
      while ((static_cast<unsigned char>(*p) & 0xC0) == 0x80) ++p;
    if (n > 0 && stem[n - 1] != '_') stem[n++] = '_';
  }
  size_t a = 0;
  while (a < n && (stem[a] == '_' || stem[a] == '.')) ++a;
  while (n > a && (stem[n - 1] == '_' || stem[n - 1] == '.')) --n;
  Out w(out, size);
  if (n > a) {
    w.s(stem + a, n - a);
  } else {
    w.s(fallback ? fallback : "recording");
  }
  if (start_unix_ms > 0) {
    const Civil c = civil_ms(start_unix_ms);
    w.c('_');
    digits(w, c.y, 4);
    w.c('-');
    digits(w, c.mo, 2);
    w.c('-');
    digits(w, c.d, 2);
    w.c('_');
    digits(w, c.h, 2);
    digits(w, c.mi, 2);
    digits(w, c.s, 2);
  }
  w.s(".csv");
  const size_t len = w.done();
  if (len == 0 && size > 0) out[0] = '\0';
  return len;
}

// ---- marker index ------------------------------------------------------------------------------

size_t build_mark_index(ByteSource& marks, uint16_t part, MarkRef* out, size_t max, uint32_t* bad,
                        uint32_t* more) {
  if (bad) *bad = 0;
  if (more) *more = 0;
  const uint64_t count = marks.size() / kMarkerSize;
  uint8_t buf[kMarkerSize];
  size_t n = 0;
  for (uint64_t i = 0; i < count; ++i) {
    if (marks.read_at(i * kMarkerSize, buf, kMarkerSize) != kMarkerSize) break;
    Marker m;
    if (!decode_marker(buf, m)) {
      if (bad) ++*bad;
      continue;
    }
    if (m.part != part) continue;
    if (out == nullptr || n == max) {
      if (more) ++*more;
      continue;
    }
    // Insertion in time order; equal times keep the file order.
    size_t k = n;
    while (k > 0 && out[k - 1].t_ms > m.t_ms) {
      out[k] = out[k - 1];
      --k;
    }
    out[k] = MarkRef{m.t_ms, static_cast<uint32_t>(i)};
    ++n;
  }
  return n;
}

// ---- rows of a part ----------------------------------------------------------------------------

bool CsvPartRows::begin(const CsvOptions& o, RecReader& part, int64_t t0_ms, int64_t from_ms, int64_t to_ms,
                        ByteSource* marks, const MarkRef* refs, size_t ref_count, int64_t info_start_unix_ms) {
  state_ = State::done;
  r_ = nullptr;
  if (!part.is_open()) return false;
  o_ = o;
  r_ = &part;
  t0_ = t0_ms;
  unix0_ = part.header().start_unix_ms != 0 ? part.header().start_unix_ms
                                            : (info_start_unix_ms > 0 ? info_start_unix_ms : 0);
  from_ = from_ms;
  to_ = to_ms;
  marks_ = marks;
  refs_ = refs;
  ref_count_ = refs ? ref_count : 0;
  have_ahead_ = false;
  const bool all = to_ms == BucketCursor::kAll;
  const int64_t from_rel = from_ms - t0_ms;
  const int64_t to_rel = all ? BucketCursor::kAll : to_ms - t0_ms;
  const uint64_t count = part.record_count();
  if (part.kind() == Kind::steps) {
    const int64_t step = part.step_ms();
    uint64_t a = from_rel <= 0 ? 0 : static_cast<uint64_t>((from_rel + step - 1) / step);
    uint64_t e = all ? count : (to_rel <= 0 ? 0 : static_cast<uint64_t>((to_rel + step - 1) / step));
    if (a > count) a = count;
    if (e > count) e = count;
    pos_ = a;
    end_ = e < a ? a : e;
  } else {
    pos_ = part.seek(from_rel);
    uint64_t e = all ? count : (to_rel <= 0 ? 0 : part.seek(to_rel));
    end_ = e < pos_ ? pos_ : e;
  }
  // The markers in the range.
  mk_ = 0;
  while (mk_ < ref_count_ && t0_ + static_cast<int64_t>(refs_[mk_].t_ms) < from_) ++mk_;
  mk_end_ = mk_;
  while (mk_end_ < ref_count_ && (all || t0_ + static_cast<int64_t>(refs_[mk_end_].t_ms) < to_)) ++mk_end_;
  state_ = load_row() ? State::row : State::done;
  return true;
}

bool CsvPartRows::load_row() {
  int64_t next_t = 0;
  bool last = false;
  if (r_->kind() == Kind::steps) {
    if (pos_ >= end_) return false;
    r_->read(pos_, row_);  // a bad record is a row without values at its place
    ++pos_;
    last = pos_ >= end_;
    next_t = row_.t_ms + r_->step_ms();
  } else {
    if (have_ahead_) {
      row_ = ahead_;
      have_ahead_ = false;
    } else {
      bool found = false;
      while (pos_ < end_ && !found) found = r_->read(pos_++, row_);
      if (!found) return false;
    }
    while (pos_ < end_ && !have_ahead_) have_ahead_ = r_->read(pos_++, ahead_);
    last = !have_ahead_;
    next_t = have_ahead_ ? ahead_.t_ms : 0;
  }
  row_mk_end_ = mk_;
  while (row_mk_end_ < mk_end_ && (last || static_cast<int64_t>(refs_[row_mk_end_].t_ms) < next_t)) ++row_mk_end_;
  first_mark_ = true;
  return true;
}

size_t CsvPartRows::piece(char* out, size_t size) {
  Out w(out, size);
  if (state_ == State::row) {
    CsvRowTime t;
    const PartHeader& h = r_->header();
    t.has_unix = unix0_ != 0;
    t.unix_ms = unix0_ + row_.t_ms;
    t.since_start_ms = t0_ + row_.t_ms;
    row_cells(w, o_, h, t, row_.v.data());
    const bool marks = o_.markers && mk_ < row_mk_end_;
    if (o_.markers) w.c(delim(o_));
    if (marks) {
      w.c('"');
      state_ = State::marker;
      return w.done();
    }
    mk_ = row_mk_end_;
    w.s("\r\n");
    state_ = load_row() ? State::row : State::done;
    return w.done();
  }
  if (state_ == State::marker) {
    uint8_t buf[kMarkerSize];
    Marker m;
    const MarkRef& ref = refs_[mk_++];
    if (marks_ != nullptr && marks_->read_at(static_cast<uint64_t>(ref.index) * kMarkerSize, buf, kMarkerSize) == kMarkerSize &&
        decode_marker(buf, m)) {
      if (!first_mark_) w.s(kMarkerJoin);
      escaped(w, m.text.data());
      first_mark_ = false;
    }
    if (mk_ >= row_mk_end_) {
      w.s("\"\r\n");
      state_ = load_row() ? State::row : State::done;
    }
    return w.done();
  }
  return w.done();
}

size_t CsvPartRows::fill(char* out, size_t size) {
  if (out == nullptr || size < kCsvMaxPiece) return 0;
  size_t len = 0;
  while (state_ != State::done && size - len >= kCsvMaxPiece) len += piece(out + len, size - len);
  if (len < size) out[len] = '\0';
  return len;
}

}  // namespace rec
}  // namespace rdc
