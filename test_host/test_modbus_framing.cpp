// Modbus TCP (MBAP) and RTU framing over a byte stream (modbus_tcp.h, rtu_frame.h).
#include <vector>

#include "modbus_rtu.h"
#include "modbus_tcp.h"
#include "rtu_frame.h"
#include "testing.h"

using namespace rdc;
using namespace rdc::modbus;

TEST(mbap_frames_split_and_joined) {
  TcpDeframer d;
  // Two requests (read 8..9, write 18 = 0) in one segment, the second split.
  const uint8_t a[] = {0x12, 0x34, 0, 0, 0, 6, 0xFF, 0x03, 0, 8, 0, 2};
  const uint8_t b1[] = {0x00, 0x01, 0, 0, 0, 6, 1, 0x06};
  const uint8_t b2[] = {0, 18, 0, 0};
  d.feed(a, sizeof(a));
  d.feed(b1, sizeof(b1));
  TcpFrame f;
  REQUIRE(d.next(f) == TcpDeframer::Result::frame);
  CHECK_EQ(f.transaction, 0x1234);
  CHECK_EQ(f.unit, 0xFF);
  CHECK_EQ(f.pdu.len, 5u);
  CHECK_EQ(f.pdu.bytes[0], 0x03);
  CHECK(d.next(f) == TcpDeframer::Result::none);
  d.feed(b2, sizeof(b2));
  REQUIRE(d.next(f) == TcpDeframer::Result::frame);
  CHECK_EQ(f.transaction, 1);
  CHECK_EQ(f.pdu.bytes[0], 0x06);
  CHECK_EQ(f.pdu.bytes[2], 18);
  CHECK(d.next(f) == TcpDeframer::Result::none);
}

TEST(mbap_other_protocols_are_skipped_bad_lengths_close) {
  TcpDeframer d;
  const uint8_t other[] = {0, 1, 0, 7, 0, 3, 1, 0x03, 0};
  const uint8_t good[] = {0, 2, 0, 0, 0, 3, 1, 0x2B, 0x0E};
  d.feed(other, sizeof(other));
  d.feed(good, sizeof(good));
  TcpFrame f;
  REQUIRE(d.next(f) == TcpDeframer::Result::frame);
  CHECK_EQ(f.transaction, 2);
  TcpDeframer bad;
  const uint8_t zero_len[] = {0, 1, 0, 0, 0, 1, 1};
  bad.feed(zero_len, sizeof(zero_len));
  CHECK(bad.next(f) == TcpDeframer::Result::bad);
  TcpDeframer huge;
  const uint8_t long_len[] = {0, 1, 0, 0, 1, 0, 1};  // 256 > 254
  huge.feed(long_len, sizeof(long_len));
  CHECK(huge.next(f) == TcpDeframer::Result::bad);
}

TEST(mbap_answer_echoes_transaction_and_unit) {
  Pdu p;
  p.bytes[0] = 0x83;
  p.bytes[1] = 0x0B;
  p.len = 2;
  uint8_t out[16];
  const size_t n = build_tcp_frame(0xABCD, 7, p, out, sizeof(out));
  REQUIRE(n == 9u);
  const uint8_t want[] = {0xAB, 0xCD, 0, 0, 0, 3, 7, 0x83, 0x0B};
  CHECK(std::memcmp(out, want, n) == 0);
  CHECK_EQ(build_tcp_frame(1, 1, p, out, 8), 0u);
}

TEST(rtu_frames_by_length) {
  RtuDeframer d;
  const Frame r = build_read(1, 8, 2);
  const uint16_t vals[2] = {500, 100};
  const Frame w = build_write_multiple(1, 8, vals, 2);
  std::vector<uint8_t> stream(r.data(), r.data() + r.size());
  stream.insert(stream.end(), w.data(), w.data() + w.size());
  d.feed(stream.data(), 5, 0);
  Frame f;
  CHECK(d.next(f, 1) == RtuDeframer::Result::none);
  d.feed(stream.data() + 5, stream.size() - 5, 1);
  REQUIRE(d.next(f, 1) == RtuDeframer::Result::frame);
  CHECK_EQ(f.size(), 8u);
  REQUIRE(d.next(f, 1) == RtuDeframer::Result::frame);
  CHECK_EQ(f.size(), w.size());
  CHECK_EQ(f[1], 0x10);
  CHECK(d.next(f, 100) == RtuDeframer::Result::none);
}

TEST(rtu_bad_crc_and_cut_frames_are_dropped) {
  RtuDeframer d;
  Frame r = build_read(1, 0, 4);
  r.bytes[7] ^= 0xFF;
  d.feed(r.data(), r.size(), 0);
  Frame f;
  CHECK(d.next(f, 0) == RtuDeframer::Result::dropped);
  CHECK_EQ(d.buffered(), 0u);
  const Frame ok = build_read(1, 0, 4);
  d.feed(ok.data(), 6, 10);
  CHECK(d.next(f, 12) == RtuDeframer::Result::none);
  CHECK_EQ(d.gap_due_ms(), 10 + kRtuGapMs);
  CHECK(d.next(f, 10 + kRtuGapMs) == RtuDeframer::Result::dropped);  // cut short by the gap
  d.feed(ok.data(), ok.size(), 20);
  CHECK(d.next(f, 20) == RtuDeframer::Result::frame);
}

TEST(rtu_unknown_function_ends_at_the_gap) {
  RtuDeframer d;
  Frame u;
  u.push(1);
  u.push(0x2B);
  u.push(0x0E);
  u.push(0x01);
  u.push(0x00);
  u.append_crc();
  d.feed(u.data(), u.size(), 50);
  Frame f;
  CHECK(d.next(f, 52) == RtuDeframer::Result::none);
  REQUIRE(d.next(f, 54) == RtuDeframer::Result::frame);
  CHECK_EQ(f.size(), u.size());
}

TEST(rtu_answer_has_address_pdu_and_crc) {
  Pdu p;
  p.bytes[0] = 0x03;
  p.bytes[1] = 2;
  p.bytes[2] = 0x04;
  p.bytes[3] = 0xB0;
  p.len = 4;
  const Frame f = build_rtu_answer(1, p);
  CHECK_EQ(f.size(), 7u);
  CHECK(crc_ok(f.data(), f.size()));
  ResponseParser rp;
  rp.begin(build_read(1, 8, 1));
  rp.feed(f.data(), f.size());
  CHECK(rp.result() == Result::ok);
  CHECK_EQ(rp.register_at(0), 1200);
}
