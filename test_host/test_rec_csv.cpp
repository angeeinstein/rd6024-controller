// The CSV export (rec_csv.h): numbers, times, the header and rows in every choice combination,
// markers, UTF-8 cuts, file names, the streaming of a part, and the expected CSV files next to
// the golden recordings (tools/tests/test_rec2csv.py checks that rec2csv.py makes the same).
#include <cmath>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "rec_csv.h"
#include "rec_reader.h"
#include "rec_samples.h"
#include "testing.h"

using namespace rdc::rec;

namespace {

const float kNaN = std::numeric_limits<float>::quiet_NaN();

std::string num(float v, int d, char sep = '.') {
  char b[40];
  csv_number(v, d, sep, b, sizeof b);
  return b;
}

std::string iso(int64_t ms, int32_t off, bool zulu) {
  char b[40];
  csv_iso_time(ms, off, zulu, b, sizeof b);
  return b;
}

std::string fname(const char* name, int64_t unix_ms, size_t size = 96) {
  char b[128];
  csv_file_name(name, unix_ms, "recording", b, size);
  return b;
}

// The whole CSV of one or more parts, through CsvPartRows with a buffer of `buf_size`.
// info_starts: info.json's parts[].start_unix_ms, per part (missing: 0).
std::string export_csv(const CsvOptions& o, std::vector<const std::vector<uint8_t>*> parts,
                       const std::vector<uint8_t>* marks, size_t buf_size = 4096, int64_t from = 0,
                       int64_t to = BucketCursor::kAll, std::vector<int64_t> info_starts = {}) {
  std::string out;
  std::vector<char> buf(buf_size);
  int64_t t0 = 0, prev_len = 0, first_unix = 0;
  for (size_t k = 0; k < parts.size(); ++k) {
    MemorySource src(parts[k]->data(), parts[k]->size());
    RecReader r;
    if (!r.open(src)) return "(open failed)";
    const int64_t info_start = k < info_starts.size() ? info_starts[k] : 0;
    const int64_t unix0 = r.header().start_unix_ms != 0 ? r.header().start_unix_ms : info_start;
    if (k == 0) {
      first_unix = unix0;
      const size_t n = csv_header(o, r.header(), buf.data(), buf.size());
      out.append(buf.data(), n);
    }
    t0 = part_t0_ms(k == 0, first_unix, unix0, t0, prev_len);
    prev_len = r.length_ms();
    MarkRef refs[64];
    size_t nrefs = 0;
    MemorySource ms(marks ? marks->data() : nullptr, marks ? marks->size() : 0);
    if (marks) nrefs = build_mark_index(ms, static_cast<uint16_t>(r.header().part), refs, 64, nullptr, nullptr);
    CsvPartRows rows;
    rows.begin(o, r, t0, from, to, marks ? &ms : nullptr, refs, nrefs, info_start);
    while (size_t n = rows.fill(buf.data(), buf.size())) out.append(buf.data(), n);
    if (!rows.done()) return "(not done)";
  }
  return out;
}

size_t count_char(const std::string& s, char c) {
  size_t n = 0;
  for (char x : s) n += x == c;
  return n;
}

}  // namespace

TEST(numbers_round_half_away_from_zero) {
  CHECK_EQ(num(12.3456f, 3), "12.346");
  CHECK_EQ(num(12.3456f, 3, ','), "12,346");
  CHECK_EQ(num(12.5f, 0), "13");
  CHECK_EQ(num(-12.5f, 0), "-13");
  CHECK_EQ(num(0.125f, 2), "0.13");  // 0.125 is exact in binary: half, away from zero
  CHECK_EQ(num(-0.5f, 3), "-0.500");
  CHECK_EQ(num(-0.0001f, 3), "0.000");  // no "-0.000"
  CHECK_EQ(num(0.0f, 4), "0.0000");      // a real 0 is 0
  CHECK_EQ(num(1.0f, 0), "1");
  CHECK_EQ(num(5.0f, 9), "5.000000");    // decimals are capped at 6
  CHECK_EQ(num(kNaN, 3), "");             // missing: an empty cell
  CHECK_EQ(num(std::numeric_limits<float>::infinity(), 3), "");
  CHECK_EQ(num(1e20f, 3), "");
  CHECK_EQ(num(65535.0f, 2), "65535.00");
}

TEST(iso_times) {
  CHECK_EQ(iso(1766239380000, 0, true), "2025-12-20T14:03:00.000Z");
  CHECK_EQ(iso(1766239380250, 60, false), "2025-12-20T15:03:00.250+01:00");
  CHECK_EQ(iso(1766239380000, -330, false), "2025-12-20T08:33:00.000-05:30");
  CHECK_EQ(iso(1767223800000, 60, false), "2026-01-01T00:30:00.000+01:00");  // 2025-12-31 23:30 UTC
  CHECK_EQ(iso(1709164800000, 0, true), "2024-02-29T00:00:00.000Z");
  CHECK_EQ(iso(0, 0, true), "1970-01-01T00:00:00.000Z");
}

TEST(option_words_and_checks) {
  CsvOptions o;
  CHECK(parse_csv_delimiter("semicolon", o.delimiter));
  CHECK(o.delimiter == CsvDelimiter::semicolon);
  CHECK(!parse_csv_delimiter("pipe", o.delimiter));
  CHECK(parse_csv_decimal("comma", o.decimal));
  CHECK(parse_csv_time("local", o.time));
  CHECK(parse_csv_values("all", o.values));
  CHECK(!parse_csv_values(nullptr, o.values));
  char err[160];
  CHECK(csv_options_ok(o, err, sizeof err));
  o.delimiter = CsvDelimiter::comma;
  CHECK(!csv_options_ok(o, err, sizeof err));
  CHECK(std::strstr(err, "decimal comma") != nullptr);
  o.decimal = CsvDecimal::point;
  o.tz_offset_min = 900;
  CHECK(!csv_options_ok(o, err, sizeof err));
  o.tz_offset_min = -720;
  CHECK(csv_options_ok(o, nullptr, 0));
}

TEST(header_and_row_in_every_combination) {
  const PartHeader h = samples::sample_header();
  const StepValue v[3] = {{12.0f, 12.5f, 12.25f}, {kNaN, kNaN, kNaN}, {21.0f, 22.0f, 21.5f}};
  const char* marks[2] = {"a", "b"};
  CsvRowTime t;
  t.has_unix = true;
  t.unix_ms = h.start_unix_ms + 3000;
  t.since_start_ms = 3000;
  int combos = 0;
  for (int d = 0; d < 3; ++d)
    for (int dec = 0; dec < 2; ++dec)
      for (int tm = 0; tm < 3; ++tm)
        for (int val = 0; val < 2; ++val)
          for (int mk = 0; mk < 2; ++mk)
            for (int bom = 0; bom < 2; ++bom) {
              CsvOptions o;
              o.bom = bom == 1;
              o.delimiter = static_cast<CsvDelimiter>(d);
              o.decimal = static_cast<CsvDecimal>(dec);
              o.time = static_cast<CsvTime>(tm);
              o.tz_offset_min = 60;
              o.values = static_cast<CsvValues>(val);
              o.markers = mk == 1;
              const bool valid = csv_options_ok(o, nullptr, 0);
              CHECK_EQ(valid, !(dec == 1 && d == 0));
              if (!valid) continue;
              ++combos;
              char hb[1024], rb[1024];
              const std::string head(hb, csv_header(o, h, hb, sizeof hb));
              const std::string row(rb, csv_row(o, h, t, v, marks, 2, rb, sizeof rb));
              const char dc = d == 0 ? ',' : d == 1 ? ';' : '\t';
              const size_t cells = 1 + (val == 1 ? 9 : 3) + (mk == 1 ? 1 : 0);
              CHECK_EQ(count_char(head, dc), cells - 1);
              CHECK_EQ(count_char(row, dc), cells - 1);  // the marker text has no delimiter
              CHECK(head.size() > 2 && head.substr(head.size() - 2) == "\r\n");
              CHECK(row.substr(row.size() - 2) == "\r\n");
              const char* tname = tm == 0 ? "time_utc" : tm == 1 ? "time_local" : "time_s";
              const size_t skip = bom == 1 ? 3 : 0;
              CHECK_EQ(head.compare(0, 3, "\xEF\xBB\xBF") == 0, bom == 1);
              CHECK(head.compare(skip, std::strlen(tname), tname) == 0);
              CHECK(row.find("\xEF\xBB\xBF") == std::string::npos);  // the BOM is only before the header
              const std::string mean = dec == 1 ? "12,250" : "12.250";
              CHECK(row.find(mean) != std::string::npos);
              if (tm == 2) CHECK(row.compare(0, 5, dec == 1 ? "3,000" : "3.000") == 0);
              if (tm == 1) CHECK(row.compare(0, 29, "2025-12-20T15:03:03.000+01:00") == 0);
              if (val == 1) CHECK(head.find("out1.v_min_V") != std::string::npos);
              if (mk == 1) CHECK(row.find("\"a | b\"") != std::string::npos);
            }
  CHECK_EQ(combos, 120);
  // Exact lines for the defaults and for semicolon, decimal comma, all.
  CsvOptions o;
  char b[1024];
  csv_header(o, h, b, sizeof b);
  CHECK_EQ(b, "\xEF\xBB\xBF" "time_utc,out1.v_V,out1.i_A,temp.ext_\xC2\xB0" "C,marker\r\n");  // BOM by default
  csv_row(o, h, t, v, nullptr, 0, b, sizeof b);
  CHECK_EQ(b, "2025-12-20T14:03:03.000Z,12.250,,21.5,\r\n");
  o.delimiter = CsvDelimiter::semicolon;
  o.decimal = CsvDecimal::comma;
  o.values = CsvValues::all;
  o.markers = false;
  csv_header(o, h, b, sizeof b);
  o.bom = false;
  csv_header(o, h, b, sizeof b);
  CHECK_EQ(b, "time_utc;out1.v_min_V;out1.v_mean_V;out1.v_max_V;out1.i_min_A;out1.i_mean_A;out1.i_max_A;"
              "temp.ext_min_\xC2\xB0" "C;temp.ext_mean_\xC2\xB0" "C;temp.ext_max_\xC2\xB0" "C\r\n");
  csv_row(o, h, t, v, nullptr, 0, b, sizeof b);
  CHECK_EQ(b, "2025-12-20T14:03:03.000Z;12,000;12,250;12,500;;;;21,0;21,5;22,0\r\n");
  // No clock: the time cell is empty.
  t.has_unix = false;
  o = CsvOptions{};
  csv_row(o, h, t, v, nullptr, 0, b, sizeof b);
  CHECK_EQ(b, ",12.250,,21.5,\r\n");
  // Too small a buffer: 0, never half a line.
  CHECK_EQ(csv_row(o, h, t, v, nullptr, 0, b, 8), 0u);
}

TEST(marker_cells_are_quoted) {
  const PartHeader h = samples::sample_header();
  const StepValue v[3] = {{1, 1, 1}, {1, 1, 1}, {1, 1, 1}};
  CsvRowTime t;
  t.since_start_ms = 0;
  CsvOptions o;
  o.time = CsvTime::seconds;
  const char* m[2] = {"Start, \"load\" on", "Gr\xC3\xBC\xC3\x9F" "e"};
  char b[512];
  csv_row(o, h, t, v, m, 2, b, sizeof b);
  CHECK_EQ(b, "0.000,1.000,1.0000,1.0,\"Start, \"\"load\"\" on | Gr\xC3\xBC\xC3\x9F" "e\"\r\n");
}

TEST(file_names) {
  CHECK_EQ(fname("Bench test", 1766239380000), "Bench_test_2025-12-20_140300.csv");
  CHECK_EQ(fname("B\xC3\xBCrotest: 5 A / 12 V", 1766239380000), "B_rotest_5_A_12_V_2025-12-20_140300.csv");
  CHECK_EQ(fname("NMC 4S 5Ah, 2026-12-20 14:03", 1766239380000), "NMC_4S_5Ah_2026-12-20_14_03_2025-12-20_140300.csv");
  CHECK_EQ(fname("..hidden..", 1766239380000), "hidden_2025-12-20_140300.csv");
  CHECK_EQ(fname("v1.2-test", 0), "v1.2-test.csv");  // no clock
  CHECK_EQ(fname("", 1766239380000), "recording_2025-12-20_140300.csv");
  CHECK_EQ(fname("\xE2\x82\xAC\xE2\x82\xAC", 0), "recording.csv");  // nothing kept
  // At most 48 bytes of the name.
  const std::string long_name(60, 'x');
  CHECK_EQ(fname(long_name.c_str(), 0), std::string(48, 'x') + ".csv");
  char b[16];
  CHECK_EQ(csv_file_name("Bench test", 1766239380000, "recording", b, sizeof b), 0u);
  CHECK_EQ(b, "");
}

TEST(mark_index_sorts_by_time_and_part) {
  const std::vector<uint8_t> marks = samples::sample_marks();
  MemorySource src(marks.data(), marks.size());
  MarkRef refs[8];
  uint32_t bad = 0, more = 0;
  const size_t n = build_mark_index(src, 1, refs, 8, &bad, &more);
  REQUIRE(n == 4u);
  CHECK_EQ(refs[0].t_ms, 1500u);
  CHECK_EQ(refs[1].t_ms, 3200u);
  CHECK_EQ(refs[2].t_ms, 3700u);
  CHECK_EQ(refs[2].index, 3u);
  CHECK_EQ(refs[3].t_ms, 9000u);
  CHECK_EQ(bad, 0u);
  CHECK_EQ(build_mark_index(src, 1, refs, 2, &bad, &more), 2u);
  CHECK_EQ(more, 2u);
  std::vector<uint8_t> damaged = marks;
  damaged[128 + 40] ^= 1;
  MemorySource s2(damaged.data(), damaged.size());
  CHECK_EQ(build_mark_index(s2, 1, refs, 8, &bad, &more), 3u);
  CHECK_EQ(bad, 1u);
}

TEST(expected_csv_files_match) {
  const std::vector<uint8_t> rec = samples::sample_rec();
  const std::vector<uint8_t> r1 = samples::sample_r1();
  const std::vector<uint8_t> marks = samples::sample_marks();

  CsvOptions plain;
  plain.bom = false;
  const std::string a = export_csv(plain, {&rec}, &marks);
  CHECK_EQ(a.c_str(),
           "time_utc,out1.v_V,out1.i_A,temp.ext_\xC2\xB0" "C,marker\r\n"
           "2025-12-20T14:03:00.000Z,12.020,0.5020,,\r\n"
           "2025-12-20T14:03:01.000Z,12.070,0.5070,,\"Start, \"\"load\"\" on\"\r\n"
           "2025-12-20T14:03:02.000Z,12.120,0.5120,,\r\n"
           "2025-12-20T14:03:03.000Z,,,,\"The supply does not answer. | Link back.\"\r\n"
           "2025-12-20T14:03:04.000Z,12.220,0.5220,,\r\n"
           "2025-12-20T14:03:05.000Z,12.270,0.5270,21.7,\"After the end \xC3\xBC\"\r\n");
  CHECK(samples::golden("sample_expected.csv", a));
  // The defaults: the same with the byte order mark first.
  const std::string with_bom = export_csv(CsvOptions{}, {&rec}, &marks);
  CHECK(with_bom == "\xEF\xBB\xBF" + a);
  CHECK(samples::golden("sample_expected_bom.csv", with_bom));

  CsvOptions all;
  all.delimiter = CsvDelimiter::semicolon;
  all.decimal = CsvDecimal::comma;
  all.time = CsvTime::local;
  all.tz_offset_min = 60;
  all.values = CsvValues::all;
  all.bom = false;
  const std::string b = export_csv(all, {&rec}, &marks);
  CHECK(b.find("2025-12-20T15:03:05.000+01:00;12,250;12,270;12,290;0,5250;0,5270;0,5290;21,5;21,7;21,9;") !=
        std::string::npos);
  CHECK(samples::golden("sample_expected_all.csv", b));

  CsvOptions sec;
  sec.delimiter = CsvDelimiter::tab;
  sec.time = CsvTime::seconds;
  sec.values = CsvValues::all;  // kind 1: one column per channel all the same
  sec.markers = false;
  sec.bom = false;
  const std::string c = export_csv(sec, {&r1}, nullptr);
  CHECK_EQ(c.c_str(),
           "time_s\tout1.v_V\tout1.on\r\n"
           "0.020\t5.000\t0\r\n"
           "0.220\t5.500\t0\r\n"
           "0.420\t6.000\t0\r\n"
           "0.620\t\t1\r\n"
           "0.820\t7.000\t1\r\n"
           "1.020\t7.500\t1\r\n"
           "2.820\t8.000\t1\r\n"
           "3.020\t8.500\t1\r\n"
           "3.220\t9.000\t1\r\n"
           "3.420\t9.500\t1\r\n");
  CHECK(samples::golden("sample_r1_expected.csv", c));
}

TEST(a_bad_record_is_an_empty_row_in_kind2_and_no_row_in_kind1) {
  std::vector<uint8_t> rec = samples::sample_rec();
  rec[kHeaderSize + 4 * 40 + 39] ^= 0x10;  // step 4
  CsvOptions o;
  o.markers = false;
  const std::string a = export_csv(o, {&rec}, nullptr);
  CHECK(a.find("2025-12-20T14:03:04.000Z,,,\r\n") != std::string::npos);
  std::vector<uint8_t> r1 = samples::sample_r1();
  r1[kHeaderSize + 2 * 16 + 15] ^= 0x10;
  o.time = CsvTime::seconds;
  const std::string b = export_csv(o, {&r1}, nullptr);
  CHECK(b.find("0.420") == std::string::npos);
  CHECK_EQ(count_char(b, '\n'), 10u);  // header + 9 rows
}

TEST(rows_stream_in_bounded_pieces) {
  const std::vector<uint8_t> rec = samples::sample_rec();
  // 50 markers in one time step: many pieces, none larger than kCsvMaxPiece.
  std::vector<uint8_t> marks;
  for (int k = 0; k < 50; ++k) {
    Marker m;
    m.t_ms = 2000 + k;
    std::string text = "Marker number " + std::to_string(k) + " with some more words to be long, really";
    set_text(m.text, text.c_str());
    uint8_t b[kMarkerSize];
    encode_marker(m, b);
    marks.insert(marks.end(), b, b + kMarkerSize);
  }
  const std::string big = export_csv(CsvOptions{}, {&rec}, &marks, 8192);
  const std::string tiny = export_csv(CsvOptions{}, {&rec}, &marks, kCsvMaxPiece);
  CHECK(big == tiny);
  CHECK(big.find("Marker number 49 with") != std::string::npos);
  CHECK_EQ(count_char(big, '\n'), 7u);
  std::vector<char> small(kCsvMaxPiece - 1);
  MemorySource src(rec.data(), rec.size());
  RecReader r;
  REQUIRE(r.open(src));
  CsvPartRows rows;
  rows.begin(CsvOptions{}, r, 0, 0, BucketCursor::kAll, nullptr, nullptr, 0);
  CHECK_EQ(rows.fill(small.data(), small.size()), 0u);  // too small: nothing
  std::printf("  sizeof CsvPartRows %zu\n", sizeof(CsvPartRows));
}

TEST(a_range_and_markers_inside_it) {
  const std::vector<uint8_t> rec = samples::sample_rec();
  const std::vector<uint8_t> marks = samples::sample_marks();
  CsvOptions o;
  o.time = CsvTime::seconds;
  o.bom = false;
  // [1.5 s, 4 s): steps 2 and 3. The marker at 1.5 s is in the range but before the first
  // row: it goes into that row. The one at 9 s is outside.
  const std::string a = export_csv(o, {&rec}, &marks, 4096, 1500, 4000);
  CHECK_EQ(a.c_str(),
           "time_s,out1.v_V,out1.i_A,temp.ext_\xC2\xB0" "C,marker\r\n"
           "2.000,12.120,0.5120,,\"Start, \"\"load\"\" on\"\r\n"
           "3.000,,,,\"The supply does not answer. | Link back.\"\r\n");
}

TEST(parts_follow_on_the_time_line) {
  const std::vector<uint8_t> p1 = samples::sample_r1();
  std::vector<uint8_t> p2 = p1;
  PartHeader h = samples::sample_r1_header();
  h.part = 2;
  encode_header(h, p2.data());
  CsvOptions o;
  o.time = CsvTime::seconds;
  o.markers = false;
  const std::string a = export_csv(o, {&p1, &p2}, nullptr);
  // Without a clock, part 2 follows part 1's length (3.42 s).
  CHECK(a.find("3.420,9.500,1\r\n3.440,5.000,0\r\n") != std::string::npos);
  CHECK_EQ(count_char(a, '\n'), 21u);
}

// A part that began before the clock was set: its header says 0, info.json has the start the
// recorder filled in later. The UTC times come from info.json (recording-format.md); the header's
// own time wins when it has one. tools/tests/test_rec2csv.py makes the same file from p1.rec and
// an info.json.
TEST(info_json_gives_the_clock_a_header_lacks) {
  const std::vector<uint8_t> r1 = samples::sample_r1();  // no clock in its header
  CsvOptions o;
  o.markers = false;
  o.bom = false;
  const std::string a = export_csv(o, {&r1}, nullptr, 4096, 0, BucketCursor::kAll, {1766239380000});
  CHECK_EQ(a.c_str(),
           "time_utc,out1.v_V,out1.on\r\n"
           "2025-12-20T14:03:00.020Z,5.000,0\r\n"
           "2025-12-20T14:03:00.220Z,5.500,0\r\n"
           "2025-12-20T14:03:00.420Z,6.000,0\r\n"
           "2025-12-20T14:03:00.620Z,,1\r\n"
           "2025-12-20T14:03:00.820Z,7.000,1\r\n"
           "2025-12-20T14:03:01.020Z,7.500,1\r\n"
           "2025-12-20T14:03:02.820Z,8.000,1\r\n"
           "2025-12-20T14:03:03.020Z,8.500,1\r\n"
           "2025-12-20T14:03:03.220Z,9.000,1\r\n"
           "2025-12-20T14:03:03.420Z,9.500,1\r\n");
  CHECK(samples::golden("sample_r1_info_expected.csv", a));
  // Without it: empty time cells.
  const std::string b = export_csv(o, {&r1}, nullptr);
  CHECK(b.find("\r\n,5.000,0\r\n") != std::string::npos);
  // A header with its own clock keeps it.
  const std::vector<uint8_t> rec = samples::sample_rec();
  const std::string c = export_csv(o, {&rec}, nullptr, 4096, 0, BucketCursor::kAll, {1000});
  CHECK(c.find("2025-12-20T14:03:00.000Z,12.020") != std::string::npos);
}
