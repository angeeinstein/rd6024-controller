// The recording format (recording-format.md): CRC test vectors and byte-exact layouts of the
// header, the records, the markers and the long history. The expected CRCs were computed apart
// from this code (Python: zlib.crc32 and a bitwise CRC-16/CCITT-FALSE over struct.pack bytes).
#include <cmath>
#include <cstring>
#include <limits>

#include "rec_format.h"
#include "testing.h"

using namespace rdc::rec;

namespace {

const float kNaN = std::numeric_limits<float>::quiet_NaN();

uint32_t u32_at(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}
uint16_t u16_at(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }

bool bytes_eq(const uint8_t* got, const uint8_t* want, size_t n) {
  for (size_t k = 0; k < n; ++k) {
    if (got[k] != want[k]) {
      std::printf("        byte %zu: got %02X, want %02X\n", k, got[k], want[k]);
      return false;
    }
  }
  return true;
}

bool all_zero(const uint8_t* p, size_t n) {
  for (size_t k = 0; k < n; ++k)
    if (p[k] != 0) return false;
  return true;
}

PartHeader sample_header() {
  PartHeader h;
  h.kind = Kind::steps;
  h.step_ms = 1000;
  h.part = 1;
  h.start_unix_ms = 1766239380000;
  h.start_boot_ms = 52000;
  set_text(h.id, "r12");
  set_text(h.name, "Bench test");
  set_text(h.device_id, "rdc-a1b2c3");
  set_text(h.firmware, "0.4.0");
  set_text(h.model, "RD6024");
  const uint8_t ch[3] = {kOutV, kOutI, kTempExt};
  set_channels(h, ch, 3);
  return h;
}

}  // namespace

TEST(crc_test_vectors) {
  const uint8_t s[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
  CHECK_EQ(crc16_ccitt(s, 9), 0x29B1);
  CHECK_EQ(crc32(s, 9), 0xCBF43926u);
  CHECK_EQ(crc32(s + 4, 5, crc32(s, 4)), 0xCBF43926u);  // continues
  CHECK_EQ(crc16_ccitt(s + 4, 5, crc16_ccitt(s, 4)), 0x29B1);
  CHECK_EQ(crc32(s, 0), 0u);
}

TEST(utf8_prefix_never_splits_a_character) {
  CHECK_EQ(utf8_prefix("abc", 8), 3u);
  CHECK_EQ(utf8_prefix("abc", 2), 2u);
  // "Grüße": G r [C3 BC] [C3 9F] e
  const char* g = "Gr\xC3\xBC\xC3\x9F" "e";
  CHECK_EQ(utf8_prefix(g, 3), 2u);  // would end inside ü
  CHECK_EQ(utf8_prefix(g, 4), 4u);
  CHECK_EQ(utf8_prefix(g, 5), 4u);
  CHECK_EQ(utf8_prefix("\xE2\x82\xAC", 2), 0u);  // € cut entirely
  CHECK_EQ(utf8_prefix(nullptr, 5), 0u);
}

TEST(channel_table) {
  CHECK_EQ(channel_index("out1.v"), 0);
  CHECK_EQ(channel_index("temp.ext"), 8);
  CHECK_EQ(channel_index("out1.x"), -1);
  CHECK_EQ(channel_def(kOutI).decimals, 4);
  CHECK_EQ(channel_def(kTempInt).unit, "\xC2\xB0" "C");
  CHECK_EQ(record_size(Kind::readings, 4), 24u);
  CHECK_EQ(record_size(Kind::steps, 4), 52u);  // 52 B/s at 1 s: recording.md's example
  CHECK_EQ(record_size(Kind::steps, 0), 0u);
  CHECK_EQ(record_size(Kind::steps, 15), 0u);
  CHECK_EQ(kMaxRecordSize, 172u);
}

TEST(header_layout_is_byte_exact) {
  uint8_t b[kHeaderSize];
  REQUIRE(encode_header(sample_header(), b));
  const uint8_t magic[8] = {0x52, 0x44, 0x43, 0x52, 0x45, 0x43, 0x0D, 0x0A};
  CHECK(bytes_eq(b, magic, 8));
  CHECK_EQ(u16_at(b + 8), 1);
  CHECK_EQ(u16_at(b + 10), 512);
  CHECK_EQ(u16_at(b + 12), 40);  // 4 + 12 x 3
  CHECK_EQ(b[14], 2);
  CHECK_EQ(b[15], 3);
  CHECK_EQ(u32_at(b + 16), 1000u);
  CHECK_EQ(u32_at(b + 20), 1u);
  const uint8_t unix_le[8] = {0x20, 0x22, 0x12, 0x3c, 0x9b, 0x01, 0x00, 0x00};  // 1766239380000
  CHECK(bytes_eq(b + 24, unix_le, 8));
  CHECK_EQ(u32_at(b + 32), 52000u);
  CHECK_EQ(u32_at(b + 36), 0u);
  CHECK(std::memcmp(b + 40, "r12\0\0\0\0\0", 8) == 0);
  CHECK(std::memcmp(b + 48, "Bench test", 10) == 0);
  CHECK(all_zero(b + 58, 54));
  CHECK_EQ(b[112], 0);
  CHECK(all_zero(b + 113, 3));
  CHECK(all_zero(b + 116, 64));  // source name empty
  CHECK(std::memcmp(b + 180, "rdc-a1b2c3", 10) == 0);
  CHECK(std::memcmp(b + 204, "0.4.0", 5) == 0);
  CHECK(std::memcmp(b + 228, "RD6024", 6) == 0);
  CHECK(all_zero(b + 244, 12));
  CHECK(std::memcmp(b + 256, "out1.v\0\0\0\0\0", 11) == 0);
  CHECK_EQ(b[267], 3);
  CHECK(std::memcmp(b + 268, "V\0\0\0", 4) == 0);
  CHECK(std::memcmp(b + 272, "out1.i", 6) == 0);
  CHECK_EQ(b[283], 4);
  CHECK(std::memcmp(b + 288, "temp.ext", 8) == 0);
  CHECK_EQ(b[299], 1);
  CHECK(std::memcmp(b + 300, "\xC2\xB0" "C\0", 4) == 0);
  CHECK(all_zero(b + 304, 508 - 304));  // the other 11 entries and the reserved bytes
  CHECK_EQ(u32_at(b + 508), 0xA3497D9Cu);
}

TEST(header_round_trip) {
  uint8_t b[kHeaderSize];
  PartHeader in = sample_header();
  in.source = Source::charge;
  set_text(in.source_name, "NMC 4S 5Ah");
  REQUIRE(encode_header(in, b));
  PartHeader out;
  char err[160];
  REQUIRE(decode_header(b, sizeof b, out, err, sizeof err));
  CHECK_EQ(err, "");
  CHECK(out.kind == Kind::steps);
  CHECK_EQ(out.channel_count, 3);
  CHECK_EQ(out.record_size, 40);
  CHECK_EQ(out.start_unix_ms, 1766239380000LL);
  CHECK_EQ(out.start_boot_ms, 52000);
  CHECK_EQ(out.id.data(), "r12");
  CHECK_EQ(out.name.data(), "Bench test");
  CHECK(out.source == Source::charge);
  CHECK_EQ(out.source_name.data(), "NMC 4S 5Ah");
  CHECK_EQ(out.model.data(), "RD6024");
  CHECK_EQ(out.channels[2].name.data(), "temp.ext");
  CHECK_EQ(out.channels[2].unit.data(), "\xC2\xB0" "C");
  CHECK_EQ(out.channels[1].decimals, 4);
}

TEST(header_text_fields_cut_at_a_character) {
  PartHeader h = sample_header();
  // 62 ASCII + "é" (2 bytes) = 64 bytes: fills the field exactly, without a terminator.
  char name[80];
  std::memset(name, 'a', 62);
  std::strcpy(name + 62, "\xC3\xA9");
  set_text(h.name, name);
  uint8_t b[kHeaderSize];
  REQUIRE(encode_header(h, b));
  CHECK_EQ(b[110], 0xC3);
  CHECK_EQ(b[111], 0xA9);
  CHECK_EQ(b[112], 0);  // the next field
  PartHeader out;
  REQUIRE(decode_header(b, sizeof b, out, nullptr, 0));
  CHECK_EQ(std::strlen(out.name.data()), 64u);
  // 63 ASCII + "é": 65 bytes, cut to 63 (never half of é).
  std::memset(name, 'a', 63);
  std::strcpy(name + 63, "\xC3\xA9");
  set_text(h.name, name);
  REQUIRE(encode_header(h, b));
  CHECK_EQ(b[110], 'a');
  CHECK_EQ(b[111], 0);
  // A channel unit of 4 bytes is full: "°C" is 3.
  CHECK_EQ(std::strlen(h.channels[2].unit.data()), 3u);
}

TEST(header_refusals_have_a_sentence) {
  uint8_t b[kHeaderSize];
  REQUIRE(encode_header(sample_header(), b));
  PartHeader out;
  char err[160];
  CHECK(!decode_header(b, 100, out, err, sizeof err));
  CHECK(std::strstr(err, "too short") != nullptr);

  uint8_t c[kHeaderSize];
  std::memcpy(c, b, sizeof c);
  c[0] = 'X';
  CHECK(!decode_header(c, sizeof c, out, err, sizeof err));
  CHECK(std::strstr(err, "not a recording part") != nullptr);

  std::memcpy(c, b, sizeof c);
  c[6] = '\n';  // a text-mode copy turned CR LF into LF
  CHECK(!decode_header(c, sizeof c, out, err, sizeof err));
  CHECK(std::strstr(err, "text-mode") != nullptr);

  std::memcpy(c, b, sizeof c);
  c[8] = 2;  // version 2
  CHECK(!decode_header(c, sizeof c, out, err, sizeof err));
  CHECK_EQ(err, "This part is in format version 2; this reader knows version 1 only.");

  std::memcpy(c, b, sizeof c);
  c[300] ^= 0x01;  // a damaged byte
  CHECK(!decode_header(c, sizeof c, out, err, sizeof err));
  CHECK(std::strstr(err, "CRC-32") != nullptr);

  std::memcpy(c, b, sizeof c);
  c[12] = 41;  // a record size that does not fit, with a good CRC
  const uint32_t crc = crc32(c, 508);
  for (int k = 0; k < 4; ++k) c[508 + k] = static_cast<uint8_t>(crc >> (8 * k));
  CHECK(!decode_header(c, sizeof c, out, err, sizeof err));
  CHECK(std::strstr(err, "record size") != nullptr);

  PartHeader bad = sample_header();
  bad.step_ms = 0;
  CHECK(!encode_header(bad, c));
  bad = sample_header();
  bad.kind = Kind::readings;  // step must be 0
  CHECK(!encode_header(bad, c));
  bad.channel_count = 0;
  CHECK(!encode_header(bad, c));
}

TEST(reading_record_is_byte_exact) {
  const float v[2] = {1.0f, kNaN};
  uint8_t b[16];
  CHECK_EQ(encode_reading(0x01020304u, v, 2, b), 16u);
  const uint8_t want[16] = {0x04, 0x03, 0x02, 0x01, 0x00, 0x00, 0xd2, 0x61,
                            0x00, 0x00, 0x80, 0x3f, 0x00, 0x00, 0xc0, 0x7f};
  CHECK(bytes_eq(b, want, 16));
  ReadingRecord r;
  REQUIRE(decode_reading(b, 2, r));
  CHECK_EQ(r.t_ms, 0x01020304u);
  CHECK_EQ(r.v[0], 1.0f);
  CHECK(std::isnan(r.v[1]));
  b[9] ^= 0x40;
  CHECK(!decode_reading(b, 2, r));
  CHECK(std::isnan(r.v[0]));
}

TEST(step_record_is_byte_exact) {
  StepRecord s;
  s.count = 5;
  s.v[0] = StepValue{1.0f, 2.0f, 1.5f};
  s.v[1] = StepValue{kNaN, kNaN, kNaN};
  uint8_t b[28];
  CHECK_EQ(encode_step(s, 2, b), 28u);
  const uint8_t want[28] = {0x05, 0x00, 0x75, 0xf6, 0x00, 0x00, 0x80, 0x3f, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00,
                            0xc0, 0x3f, 0x00, 0x00, 0xc0, 0x7f, 0x00, 0x00, 0xc0, 0x7f, 0x00, 0x00, 0xc0, 0x7f};
  CHECK(bytes_eq(b, want, 28));
  StepRecord r;
  REQUIRE(decode_step(b, 2, r));
  CHECK_EQ(r.count, 5);
  CHECK_EQ(r.v[0].mean, 1.5f);
  CHECK(std::isnan(r.v[1].min));
}

TEST(gap_and_non_finite_values_are_the_nan_bits) {
  StepRecord s;
  s.count = 0;  // a gap: values are written as NaN whatever they hold
  s.v[0] = StepValue{1.0f, 2.0f, 3.0f};
  uint8_t b[16];
  encode_step(s, 1, b);
  CHECK_EQ(u32_at(b + 4), kNaNBits);
  CHECK_EQ(u32_at(b + 12), kNaNBits);
  const float inf[1] = {std::numeric_limits<float>::infinity()};
  uint8_t r[12];
  encode_reading(0, inf, 1, r);
  CHECK_EQ(u32_at(r + 8), kNaNBits);
  // A gap read back is all NaN even when its bytes say otherwise.
  StepRecord g;
  s.count = 0;
  encode_step(s, 1, b);
  REQUIRE(decode_step(b, 1, g));
  CHECK_EQ(g.count, 0);
  CHECK(std::isnan(g.v[0].mean));
}

TEST(marker_layout_is_byte_exact) {
  CHECK_EQ(kMarkerSize, 256u);
  Marker m;
  m.part = 2;
  m.kind = MarkerKind::event;
  m.level = 1;
  m.t_ms = 123456;
  set_text(m.name, "recording_low_space");
  set_text(m.text, "The supply does not answer.");
  uint8_t b[kMarkerSize];
  encode_marker(m, b);
  CHECK_EQ(u16_at(b), 2);
  CHECK_EQ(b[2], 1);
  CHECK_EQ(b[3], 1);
  CHECK_EQ(u32_at(b + 4), 123456u);
  CHECK(std::memcmp(b + 8, "recording_low_space", 19) == 0);
  CHECK(all_zero(b + 27, 40 - 27));
  CHECK(std::memcmp(b + 40, "The supply does not answer.", 27) == 0);
  CHECK(all_zero(b + 67, 254 - 67));
  CHECK_EQ(u16_at(b + 254), 0x50F5);  // CRC-16 over bytes 0-253
  Marker r;
  REQUIRE(decode_marker(b, r));
  CHECK(r.kind == MarkerKind::event);
  CHECK_EQ(r.name.data(), "recording_low_space");
  CHECK_EQ(r.text.data(), "The supply does not answer.");
  b[100] ^= 1;
  CHECK(!decode_marker(b, r));
}

TEST(marker_holds_a_whole_event) {
  // The longest event (events.h): a 31-byte name and a 159-byte text are never cut.
  char name[32], text[160];
  std::memset(name, 'n', 31);
  name[31] = '\0';
  std::memset(text, 't', 159);
  text[159] = '\0';
  Marker m;
  set_text(m.name, name);
  set_text(m.text, text);
  uint8_t b[kMarkerSize];
  encode_marker(m, b);
  Marker r;
  REQUIRE(decode_marker(b, r));
  CHECK_EQ(std::strlen(r.name.data()), 31u);
  CHECK_EQ(std::strlen(r.text.data()), 159u);
  // A note of 214 bytes fills the field (not NUL-terminated); a longer one is cut at a character
  // boundary.
  char t[240];
  std::memset(t, 'x', 214);
  t[214] = '\0';
  set_text(m.text, t);
  encode_marker(m, b);
  CHECK_EQ(b[40 + 213], 'x');
  REQUIRE(decode_marker(b, r));
  CHECK_EQ(std::strlen(r.text.data()), 214u);
  std::memset(t, 'x', 213);
  std::strcpy(t + 213, "\xC3\xBC");  // 215 bytes
  set_text(m.text, t);
  encode_marker(m, b);
  CHECK_EQ(b[40 + 212], 'x');
  CHECK_EQ(b[40 + 213], 0);
  REQUIRE(decode_marker(b, r));
  CHECK_EQ(std::strlen(r.text.data()), 213u);
}

TEST(file_crc32_is_the_ieee_crc) {
  const uint8_t s[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
  CHECK_EQ(file_crc32(s, 9), 0xCBF43926u);
}

TEST(long_history_layout) {
  CHECK_EQ(kLongDataBytes, 374912u);
  uint8_t h[kLongHeaderSize];
  encode_long_header(h);
  CHECK(std::memcmp(h, "RDCLHI\r\n", 8) == 0);
  CHECK_EQ(u16_at(h + 8), 1);
  CHECK_EQ(u16_at(h + 10), 512);
  CHECK_EQ(u16_at(h + 12), 52);
  CHECK_EQ(u16_at(h + 14), 0);
  CHECK_EQ(u32_at(h + 16), 2880u);
  CHECK_EQ(u32_at(h + 20), 1u);
  CHECK_EQ(u32_at(h + 24), 4320u);
  CHECK_EQ(u32_at(h + 28), 10u);
  CHECK_EQ(u32_at(h + 32), 78u);  // slots per tier file
  CHECK(all_zero(h + 36, 472));
  CHECK_EQ(u32_at(h + 508), 0xBF154BDFu);
  char err[160];
  CHECK(decode_long_header(h, sizeof h, err, sizeof err));
  h[8] = 3;
  CHECK(!decode_long_header(h, sizeof h, err, sizeof err));
  CHECK_EQ(err, "The long history is in format version 3; this reader knows version 1 only.");
  h[8] = 1;
  h[100] = 1;
  CHECK(!decode_long_header(h, sizeof h, err, sizeof err));
  CHECK(std::strstr(err, "CRC-32") != nullptr);

  LongRecord r;
  r.unix_minute = 29437323;
  r.count = 300;
  for (size_t k = 0; k < kLongFields; ++k) r.f[k] = static_cast<float>(k + 1);
  uint8_t b[kLongRecordSize];
  encode_long_record(r, b);
  CHECK_EQ(u32_at(b), 29437323u);
  CHECK_EQ(u16_at(b + 4), 300);
  CHECK_EQ(u16_at(b + 6), 0x9F8B);  // over bytes 0-5 and 8-51
  CHECK_EQ(u32_at(b + 8), 0x3F800000u);  // 1.0
  CHECK_EQ(u32_at(b + 48), 0x41300000u); // 11.0
  LongRecord d;
  REQUIRE(decode_long_record(b, d));
  CHECK_EQ(d.f[kLTempExtMean], 11.0f);
  b[20] ^= 1;
  CHECK(!decode_long_record(b, d));
}

TEST(long_history_slots_wrap) {
  CHECK_EQ(long_slot(LongTier::fine, 0), 0u);
  CHECK_EQ(long_slot(LongTier::fine, 2879), 2879u);
  CHECK_EQ(long_slot(LongTier::fine, 2880), 0u);  // two days later: the same slot
  CHECK_EQ(long_slot(LongTier::fine, 29437323), 29437323u % 2880);
  CHECK_EQ(long_slot(LongTier::coarse, 29437320), (29437320u / 10) % 4320);
  CHECK_EQ(long_slot(LongTier::coarse, 43200), 0u);  // 30 days of 10 min
}

// Slot s is in file s / 78 at byte (s % 78) x 52; the last file of a tier holds the remainder.
TEST(long_history_files_and_offsets) {
  CHECK_EQ(long_files(LongTier::fine), 37u);
  CHECK_EQ(long_files(LongTier::coarse), 56u);
  CHECK_EQ(kLongFiles, 94u);
  auto at = [](LongTier t, uint32_t slot, uint32_t file, uint32_t offset) {
    const LongPos p = long_pos_of_slot(t, slot);
    CHECK(p.tier == t);
    CHECK_EQ(p.file, file);
    CHECK_EQ(p.offset, offset);
  };
  // fine: 36 files of 78 slots, then 72 (2,880 = 36 x 78 + 72)
  at(LongTier::fine, 0, 0, 0);
  at(LongTier::fine, 77, 0, 77 * 52);  // 4,004: the last slot of a full file
  at(LongTier::fine, 78, 1, 0);
  at(LongTier::fine, 2807, 35, 4004);
  at(LongTier::fine, 2808, 36, 0);     // the remainder file
  at(LongTier::fine, 2879, 36, 71 * 52);
  // coarse: 55 files of 78 slots, then 30 (4,320 = 55 x 78 + 30)
  at(LongTier::coarse, 0, 0, 0);
  at(LongTier::coarse, 4289, 54, 4004);
  at(LongTier::coarse, 4290, 55, 0);
  at(LongTier::coarse, 4319, 55, 29 * 52);
  // By minute: two days (fine) and 30 days (coarse) later the same place.
  CHECK_EQ(long_pos(LongTier::fine, 2879).file, 36u);
  CHECK_EQ(long_pos(LongTier::fine, 2880).file, 0u);
  CHECK_EQ(long_pos(LongTier::coarse, 43199).file, 55u);
  CHECK_EQ(long_pos(LongTier::coarse, 43199).offset, 29u * 52u);
  CHECK_EQ(long_pos(LongTier::coarse, 43200).offset, 0u);
  // File sizes.
  CHECK_EQ(long_file_records(LongTier::fine, 0), 78u);
  CHECK_EQ(long_file_records(LongTier::fine, 35), 78u);
  CHECK_EQ(long_file_records(LongTier::fine, 36), 72u);
  CHECK_EQ(long_file_records(LongTier::fine, 37), 0u);
  CHECK_EQ(long_file_records(LongTier::coarse, 54), 78u);
  CHECK_EQ(long_file_records(LongTier::coarse, 55), 30u);
  CHECK_EQ(long_file_records(LongTier::coarse, 56), 0u);
  CHECK_EQ(long_file_bytes(LongTier::fine, 0), 4056u);
  CHECK_EQ(long_file_bytes(LongTier::fine, 36), 3744u);
  CHECK_EQ(long_file_bytes(LongTier::coarse, 55), 1560u);
  size_t total = kLongHeaderSize;
  for (uint32_t k = 0; k < 37; ++k) total += long_file_bytes(LongTier::fine, k);
  for (uint32_t k = 0; k < 56; ++k) total += long_file_bytes(LongTier::coarse, k);
  CHECK_EQ(total, kLongDataBytes);
  // Names.
  char name[16];
  CHECK_EQ(long_file_name(LongTier::fine, 7, name, sizeof name), 11u);
  CHECK_EQ(name, "fine_07.bin");
  CHECK_EQ(long_file_name(LongTier::coarse, 55, name, sizeof name), 13u);
  CHECK_EQ(name, "coarse_55.bin");
  CHECK_EQ(long_file_name(LongTier::coarse, 55, name, 13), 0u);  // no room for the NUL
}
