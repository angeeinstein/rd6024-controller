// Modbus RTU framing. Golden frames come from tools/rdlib.py, so C++ and Python agree.
#include <vector>

#include "modbus_rtu.h"
#include "testing.h"

using namespace rdc::modbus;

namespace {

bool same(const Frame& f, const std::vector<uint8_t>& want) {
  if (f.size() != want.size()) return false;
  for (size_t k = 0; k < want.size(); ++k)
    if (f[k] != want[k]) return false;
  return true;
}

Frame with_crc(const std::vector<uint8_t>& pdu) {
  Frame f;
  for (uint8_t b : pdu) f.push(b);
  f.append_crc();
  return f;
}

// Feeds a whole answer into a parser prepared for `request`.
ResponseParser parse(const Frame& request, const Frame& answer) {
  ResponseParser p;
  p.begin(request);
  p.feed(answer.data(), answer.size());
  return p;
}

}  // namespace

TEST(crc_of_the_well_known_frame) {
  // Read 1 holding register at 0 from address 1: 01 03 00 00 00 01 84 0A.
  CHECK(same(build_read(1, 0, 1), {0x01, 0x03, 0x00, 0x00, 0x00, 0x01, 0x84, 0x0A}));
  const uint8_t pdu[] = {0x01, 0x03, 0x00, 0x00, 0x00, 0x01};
  CHECK_EQ(crc16(pdu, sizeof(pdu)), 0x0A84);
}

TEST(frames_match_rdlib) {
  CHECK(same(build_read(1, 8, 11), {0x01, 0x03, 0x00, 0x08, 0x00, 0x0b, 0x85, 0xcf}));
  CHECK(same(build_write_single(1, 18, 0), {0x01, 0x06, 0x00, 0x12, 0x00, 0x00, 0x29, 0xcf}));
  const uint16_t clock[] = {2026, 12, 18, 9, 30, 0};
  CHECK(same(build_write_multiple(1, 48, clock, 6),
             {0x01, 0x10, 0x00, 0x30, 0x00, 0x06, 0x0c, 0x07, 0xea, 0x00, 0x0c, 0x00, 0x12, 0x00,
              0x09, 0x00, 0x1e, 0x00, 0x00, 0x46, 0x15}));
}

TEST(crc_ok_detects_corruption) {
  Frame f = build_read(1, 8, 11);
  CHECK(crc_ok(f.data(), f.size()));
  f.bytes[3] ^= 0x01;
  CHECK(!crc_ok(f.data(), f.size()));
  CHECK(!crc_ok(f.data(), 3));  // too short to hold a CRC
}

TEST(builders_refuse_bad_counts) {
  CHECK(build_read(1, 0, 0).empty());
  CHECK(build_read(1, 0, 126).empty());
  CHECK_EQ(build_read(1, 0, 125).size(), 8u);
  const uint16_t v[124] = {};
  CHECK(build_write_multiple(1, 0, v, 0).empty());
  CHECK(build_write_multiple(1, 0, v, 124).empty());
  CHECK_EQ(build_write_multiple(1, 0, v, 123).size(), 9u + 246u);
}

TEST(request_length_like_rd_sim_split_frame) {
  const Frame r = build_read(1, 0, 4);
  CHECK_EQ(request_length(r.data(), 1), 0u);
  CHECK_EQ(request_length(r.data(), 7), 0u);
  CHECK_EQ(request_length(r.data(), 8), 8u);
  const uint16_t v[] = {1, 2};
  const Frame m = build_write_multiple(1, 8, v, 2);
  CHECK_EQ(request_length(m.data(), m.size() - 1), 0u);
  CHECK_EQ(request_length(m.data(), m.size()), m.size());
}

TEST(parser_read_answer_byte_by_byte) {
  const Frame req = build_read(1, 8, 2);
  const Frame ans = with_crc({0x01, 0x03, 0x04, 0x04, 0xD2, 0x01, 0xF4});
  CHECK(same(ans, {0x01, 0x03, 0x04, 0x04, 0xd2, 0x01, 0xf4, 0x5b, 0x2d}));  // rdlib
  ResponseParser p;
  CHECK(p.begin(req));
  CHECK_EQ(p.bytes_wanted(), 2u);
  for (size_t k = 0; k < ans.size(); ++k) {
    CHECK(!p.done());
    CHECK_EQ(p.result(), Result::timeout);  // incomplete so far
    const bool done = p.feed(ans[k]);
    CHECK_EQ(done, k + 1 == ans.size());
    if (k == 1) CHECK_EQ(p.bytes_wanted(), 1u);   // the byte count comes next
    if (k == 2) CHECK_EQ(p.bytes_wanted(), 6u);   // 4 data bytes + CRC
  }
  CHECK_EQ(p.result(), Result::ok);
  REQUIRE(p.register_count() == 2);
  CHECK_EQ(p.register_at(0), 1234);
  CHECK_EQ(p.register_at(1), 500);
  CHECK_EQ(p.bytes_wanted(), 0u);
}

TEST(parser_exception_answer) {
  const Frame ans = with_crc({0x01, 0x83, 0x02});
  CHECK(same(ans, {0x01, 0x83, 0x02, 0xc0, 0xf1}));  // rdlib
  const ResponseParser p = parse(build_read(1, 8, 2), ans);
  CHECK_EQ(p.result(), Result::exception);
  CHECK_EQ(p.exception_code(), 2);
  CHECK_EQ(exception_name(2), "illegal data address");
}

TEST(parser_crc_error) {
  Frame ans = with_crc({0x01, 0x03, 0x04, 0x04, 0xD2, 0x01, 0xF4});
  ans.bytes[4] ^= 0x10;
  CHECK_EQ(parse(build_read(1, 8, 2), ans).result(), Result::crc);
  Frame exc = with_crc({0x01, 0x86, 0x04});
  exc.bytes[2] = 0x05;
  CHECK_EQ(parse(build_write_single(1, 8, 100), exc).result(), Result::crc);
}

TEST(parser_address_and_function_mismatch) {
  // Another device answers.
  CHECK_EQ(parse(build_read(1, 8, 2), with_crc({0x02, 0x03, 0x04, 0, 1, 0, 2})).result(), Result::frame);
  // An answer to a write when we asked for a read.
  CHECK_EQ(parse(build_read(1, 8, 1), with_crc({0x01, 0x06, 0, 8, 0, 1})).result(), Result::frame);
  // An exception from another address or for another function.
  CHECK_EQ(parse(build_read(1, 8, 1), with_crc({0x02, 0x83, 0x02})).result(), Result::frame);
  CHECK_EQ(parse(build_read(1, 8, 1), with_crc({0x01, 0x86, 0x02})).result(), Result::frame);
}

TEST(parser_byte_count_mismatch) {
  // Asked 2 registers, got 1.
  CHECK_EQ(parse(build_read(1, 8, 2), with_crc({0x01, 0x03, 0x02, 0x00, 0x01})).result(), Result::frame);
}

TEST(parser_unknown_function_ends_at_once) {
  ResponseParser p;
  p.begin(build_read(1, 8, 2));
  p.feed(0x01);
  CHECK(p.feed(0x2B));  // function 43: never asked for
  CHECK_EQ(p.result(), Result::frame);
}

TEST(parser_impossible_byte_count) {
  ResponseParser p;
  p.begin(build_read(1, 0, 125));
  p.feed(0x01);
  p.feed(0x03);
  CHECK(p.feed(0xFF));  // 255 bytes cannot be a read answer
  CHECK_EQ(p.result(), Result::frame);
}

TEST(parser_write_single_echo) {
  const Frame req = build_write_single(1, 8, 1234);
  CHECK_EQ(parse(req, req).result(), Result::ok);
  // An echo with another value: the write did not do what we asked.
  CHECK_EQ(parse(req, build_write_single(1, 8, 1235)).result(), Result::frame);
}

TEST(parser_write_multiple_answer) {
  const uint16_t v[] = {500, 100};
  const Frame req = build_write_multiple(1, 8, v, 2);
  CHECK_EQ(parse(req, with_crc({0x01, 0x10, 0x00, 0x08, 0x00, 0x02})).result(), Result::ok);
  CHECK_EQ(parse(req, with_crc({0x01, 0x10, 0x00, 0x08, 0x00, 0x01})).result(), Result::frame);
  CHECK_EQ(parse(req, with_crc({0x01, 0x10, 0x00, 0x09, 0x00, 0x02})).result(), Result::frame);
}

TEST(parser_cut_short_is_timeout) {
  const Frame ans = with_crc({0x01, 0x03, 0x04, 0x04, 0xD2, 0x01, 0xF4});
  ResponseParser p;
  p.begin(build_read(1, 8, 2));
  p.feed(ans.data(), ans.size() - 1);
  CHECK(!p.done());
  CHECK_EQ(p.result(), Result::timeout);
}

TEST(parser_ignores_bytes_after_the_frame) {
  const Frame req = build_write_single(1, 8, 1);
  Frame ans = req;
  ans.push(0xAA);
  ResponseParser p;
  p.begin(req);
  CHECK_EQ(p.feed(ans.data(), ans.size()), 8u);
  CHECK_EQ(p.result(), Result::ok);
}

TEST(parser_refuses_requests_it_cannot_parse) {
  ResponseParser p;
  const uint8_t odd[] = {1, 5, 0, 0, 0xFF, 0, 0, 0};  // function 5
  CHECK(!p.begin(odd, sizeof(odd)));
  CHECK(p.done());
  CHECK_EQ(p.result(), Result::frame);
}

TEST(result_names) {
  CHECK_EQ(result_name(Result::ok), "ok");
  CHECK_EQ(result_name(Result::timeout), "timeout");
  CHECK_EQ(result_name(Result::crc), "crc");
  CHECK_EQ(result_name(Result::exception), "exception");
  CHECK_EQ(result_name(Result::frame), "frame");
  CHECK_EQ(result_name(Result::refused), "refused");
}
