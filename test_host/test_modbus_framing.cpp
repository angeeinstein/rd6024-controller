// Modbus TCP (MBAP) and RTU framing over a byte stream (modbus_tcp.h, rtu_frame.h).
#include <vector>

#include "modbus_rtu.h"
#include "modbus_stream.h"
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

// --- the request stream: output off never waits behind a forwarded read --------------------------

namespace {

std::vector<uint8_t> mbap(uint16_t tid, const std::vector<uint8_t>& pdu) {
  std::vector<uint8_t> f = {static_cast<uint8_t>(tid >> 8), static_cast<uint8_t>(tid), 0, 0,
                            0, static_cast<uint8_t>(pdu.size() + 1), 1};
  f.insert(f.end(), pdu.begin(), pdu.end());
  return f;
}
const std::vector<uint8_t> kRead19 = {0x03, 0, 19, 0, 1};  // forwarded: 19 is in no group
const std::vector<uint8_t> kRead8 = {0x03, 0, 8, 0, 2};
const std::vector<uint8_t> kVolt = {0x06, 0, 8, 0x01, 0xF4};
const std::vector<uint8_t> kOff = {0x06, 0, 18, 0, 0};
const std::vector<uint8_t> kOffMulti = {0x10, 0, 18, 0, 1, 2, 0, 0};

void append(std::vector<uint8_t>& to, const std::vector<uint8_t>& v) { to.insert(to.end(), v.begin(), v.end()); }

// What the firmware does with one pass (instruments.cpp, run_modbus): with a forwarded read on its
// way, only the requests next() gives run; without one, every request in order. Returns the
// transactions run, in order.
std::vector<uint16_t> pass(RequestStream& s, bool forwarding, int64_t now = 0) {
  std::vector<uint16_t> ran;
  Request r;
  while (s.next(forwarding, now, r) == RequestStream::Next::request) {
    ran.push_back(r.transaction);
    if (forwarding) CHECK(is_output_off_request(r.pdu.bytes.data(), r.pdu.len));
  }
  return ran;
}

}  // namespace

TEST(output_off_behind_a_forwarded_read_and_four_requests_runs_at_once) {
  // The review's case: a forwarded read, four ordinary requests, then output off, all in one
  // segment. The off must not wait for the forward (it did when only 4 requests were held).
  RequestStream s(RequestStream::Framing::tcp);
  std::vector<uint8_t> in;
  append(in, mbap(1, kRead19));
  append(in, mbap(2, kRead8));
  append(in, mbap(3, kVolt));
  append(in, mbap(4, kRead8));
  append(in, mbap(5, kRead8));
  append(in, mbap(6, kOff));
  append(in, mbap(7, kRead8));
  REQUIRE(s.feed(in.data(), in.size(), 0) == in.size());
  Request r;
  REQUIRE(s.next(false, 0, r) == RequestStream::Next::request);  // the read that is forwarded
  CHECK_EQ(r.transaction, 1);
  const std::vector<uint16_t> urgent = pass(s, true);
  REQUIRE(urgent.size() == 1u);
  CHECK_EQ(urgent[0], 6);
  CHECK(pass(s, true).empty());  // the others wait
  // The forward is done: the rest in order, the off not again.
  const std::vector<uint16_t> rest = pass(s, false);
  const std::vector<uint16_t> want = {2, 3, 4, 5, 7};
  CHECK(rest == want);
  CHECK_EQ(s.buffered(), 0u);
}

TEST(output_off_is_found_behind_a_kilobyte_of_waiting_requests) {
  RequestStream s(RequestStream::Framing::tcp);
  std::vector<uint8_t> in;
  append(in, mbap(1, kRead19));
  uint16_t tid = 2;
  while (in.size() + 2 * 12 + 15 < kRequestKeep + kMaxTcpFrame) append(in, mbap(tid++, kRead8));
  append(in, mbap(1000, kOffMulti));  // function 16 too
  REQUIRE(s.feed(in.data(), in.size(), 0) == in.size());
  Request r;
  REQUIRE(s.next(false, 0, r) == RequestStream::Next::request);
  // Arriving split over two segments: not before it is complete, then at once.
  const std::vector<uint8_t> off = mbap(1001, kOff);
  CHECK_EQ(s.feed(off.data(), 5, 0), 5u);
  const std::vector<uint16_t> first = pass(s, true);
  REQUIRE(first.size() == 1u);
  CHECK_EQ(first[0], 1000);
  CHECK_EQ(s.feed(off.data() + 5, off.size() - 5, 0), off.size() - 5);
  const std::vector<uint16_t> second = pass(s, true);
  REQUIRE(second.size() == 1u);
  CHECK_EQ(second[0], 1001);
  const std::vector<uint16_t> rest = pass(s, false);
  REQUIRE(rest.size() == static_cast<size_t>(tid - 2));
  CHECK_EQ(rest.front(), 2);
  CHECK_EQ(rest.back(), tid - 1);
}

TEST(the_stream_keeps_a_kilobyte_and_a_frame_then_takes_no_more) {
  RequestStream s(RequestStream::Framing::tcp);
  std::vector<uint8_t> big(kRequestKeep + kMaxTcpFrame + 10, 0);
  CHECK_EQ(s.feed(big.data(), big.size(), 0), kRequestKeep + kMaxTcpFrame);
}

TEST(only_output_off_bypasses_and_a_bad_frame_stops_the_scan) {
  RequestStream s(RequestStream::Framing::tcp);
  std::vector<uint8_t> in;
  append(in, mbap(2, {0x06, 0, 18, 0, 1}));  // output ON waits
  append(in, mbap(3, kRead8));
  const uint8_t bad[] = {0, 9, 0, 0, 0, 1, 1};  // length 1: cannot be framed
  in.insert(in.end(), bad, bad + sizeof(bad));
  append(in, mbap(4, kOff));  // behind the bad frame: the connection closes before it
  s.feed(in.data(), in.size(), 0);
  CHECK(pass(s, true).empty());
  Request r;
  REQUIRE(s.next(false, 0, r) == RequestStream::Next::request);
  CHECK_EQ(r.transaction, 2);
  REQUIRE(s.next(false, 0, r) == RequestStream::Next::request);
  CHECK_EQ(r.transaction, 3);
  CHECK(s.next(false, 0, r) == RequestStream::Next::bad);
}

TEST(rtu_output_off_behind_a_forwarded_read_runs_at_once) {
  RequestStream s(RequestStream::Framing::rtu);
  std::vector<uint8_t> in;
  auto add = [&in](const Frame& f) { in.insert(in.end(), f.data(), f.data() + f.size()); };
  add(build_read(1, 19, 1));
  for (int k = 0; k < 6; ++k) add(build_read(1, 8, 2));
  add(build_write_single(2, 18, 0));  // another address: not ours, not run
  add(build_write_single(1, 18, 0));
  add(build_read(1, 9, 1));
  REQUIRE(s.feed(in.data(), in.size(), 0) == in.size());
  Request r;
  REQUIRE(s.next(false, 0, r) == RequestStream::Next::request);
  CHECK_EQ(r.pdu.bytes[2], 19);
  REQUIRE(s.next(true, 0, r) == RequestStream::Next::request);
  CHECK_EQ(r.unit, 1);
  CHECK(is_output_off_request(r.pdu.bytes.data(), r.pdu.len));
  CHECK(s.next(true, 0, r) == RequestStream::Next::none);
  int reads = 0;
  while (s.next(false, 0, r) == RequestStream::Next::request) {
    CHECK_EQ(r.pdu.bytes[0], 0x03);
    ++reads;
  }
  CHECK_EQ(reads, 7);  // the six and the last; address 2 skipped
  CHECK_EQ(s.buffered(), 0u);
}

TEST(rtu_scan_stops_at_a_bad_crc_or_a_frame_the_gap_ends) {
  RequestStream s(RequestStream::Framing::rtu);
  Frame broken = build_read(1, 8, 2);
  broken.bytes[7] ^= 0xFF;
  const Frame off = build_write_single(1, 18, 0);
  std::vector<uint8_t> in(broken.data(), broken.data() + broken.size());
  in.insert(in.end(), off.data(), off.data() + off.size());
  s.feed(in.data(), in.size(), 0);
  Request r;
  // A serial device drops the broken frame with everything after it: so does the scan.
  CHECK(s.next(true, 0, r) == RequestStream::Next::none);
  CHECK(s.next(false, 0, r) == RequestStream::Next::none);
  CHECK_EQ(s.buffered(), 0u);
}
