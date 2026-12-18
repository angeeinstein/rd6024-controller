// The master talking to the simulator through SimTransport: the whole Modbus path in-process.
#include "modbus_master.h"
#include "rd_models.h"
#include "sim_rd60xx.h"
#include "testing.h"
#include "transport.h"

using namespace rdc;
using modbus::Result;

namespace {

struct Rig {
  SimRd60xx sim{*model_by_name("RD6024")};
  ManualClock clock;
  SimTransport transport{sim, clock, 40000, 115200};
  ModbusMaster master{transport, clock};
};

// A transport that records what the master does, for the timing tests.
struct RecordingTransport : Transport {
  explicit RecordingTransport(Clock& c, uint32_t b) : clock(c), baud_rate(b) {}
  bool write(const uint8_t*, size_t) override {
    write_times_us[writes++ % 8] = clock.now_us();
    return true;
  }
  size_t read(uint8_t*, size_t, int64_t timeout_us) override {
    clock.sleep_us(timeout_us);
    return 0;
  }
  void flush_input() override { ++flushes; }
  uint32_t baud() const override { return baud_rate; }
  Clock& clock;
  uint32_t baud_rate;
  int writes = 0;
  int flushes = 0;
  int64_t write_times_us[8] = {};
};

}  // namespace

TEST(read_round_trip) {
  Rig r;
  const Reply rep = r.master.read_holding(0, 4);
  CHECK_EQ(rep.result, Result::ok);
  REQUIRE(rep.count == 4);
  CHECK_EQ(rep.regs[0], 60241);
  CHECK_EQ(rep.regs[3], 136);
  // 8 bytes out + 40 ms + 13 bytes back at 115200 baud (wire time counted from the end of sending).
  CHECK(rep.latency_us >= 40000);
  CHECK(rep.latency_us < 45000);
  CHECK_EQ(r.master.stats().count(Result::ok), 1u);
}

TEST(write_round_trips) {
  Rig r;
  CHECK(r.master.write_single(8, 1234).ok());
  CHECK_EQ(r.sim.reg(8), 1234);
  const uint16_t v[] = {1500, 300};
  CHECK(r.master.write_multiple(8, v, 2).ok());
  CHECK_EQ(r.sim.reg(8), 1500);
  CHECK_EQ(r.sim.reg(9), 300);
  const Reply st = r.master.read_holding(8, 11);
  REQUIRE(st.ok());
  SupplyState s;
  decode_block(model_by_name("RD6024"), 8, st.regs.data(), st.count, s);
  CHECK_NEAR(*s.v_set, 15.0, 1e-5);
  CHECK_NEAR(*s.i_set, 3.0, 1e-5);
}

TEST(exception_round_trip) {
  Rig r;
  r.sim.refuse_write_multiple = true;
  const uint16_t v[] = {1, 2};
  const Reply rep = r.master.write_multiple(8, v, 2);
  CHECK_EQ(rep.result, Result::exception);
  CHECK_EQ(rep.exception_code, 1);
  CHECK(rep.answered());
  const Reply bad = r.master.read_holding(290, 20);
  CHECK_EQ(bad.result, Result::exception);
  CHECK_EQ(bad.exception_code, 2);
  CHECK_EQ(r.master.stats().count(Result::exception), 2u);
}

TEST(timeout_when_the_address_does_not_answer) {
  Rig r;
  MasterConfig cfg;
  cfg.address = 7;  // the simulator is address 1: no answer at all
  cfg.timeout_us = 100000;
  r.master.set_config(cfg);
  const int64_t t0 = r.clock.now_us();
  const Reply rep = r.master.read_holding(0, 4);
  CHECK_EQ(rep.result, Result::timeout);
  CHECK(!rep.answered());
  // It waited the timeout (plus the request's wire time), no more, no retries.
  CHECK(r.clock.now_us() - t0 >= 100000);
  CHECK(r.clock.now_us() - t0 < 110000);
  CHECK_EQ(r.master.stats().count(Result::timeout), 1u);
  CHECK_EQ(r.master.stats().total(), 1u);
  CHECK_EQ(r.sim.answered(), 0u);
}

TEST(timeout_when_the_answer_is_too_late) {
  Rig r;
  r.transport.set_latency_us(600000);  // longer than the 500 ms timeout
  CHECK_EQ(r.master.read_holding(0, 4).result, Result::timeout);
  // The late answer arrives during the next transaction's gap and is flushed, not misread.
  r.transport.set_latency_us(40000);
  r.clock.advance_ms(200);
  const Reply rep = r.master.read_holding(8, 2);
  CHECK_EQ(rep.result, Result::ok);
  CHECK_EQ(rep.count, 2);
}

TEST(crc_error_and_dropped_answer) {
  Rig r;
  r.transport.corrupt_next(1);
  CHECK_EQ(r.master.read_holding(0, 4).result, Result::crc);
  r.transport.drop_next(1);
  CHECK_EQ(r.master.read_holding(0, 4).result, Result::timeout);
  CHECK(r.master.read_holding(0, 4).ok());
  CHECK_EQ(r.master.stats().count(Result::crc), 1u);
  CHECK_EQ(r.master.stats().count(Result::timeout), 1u);
  CHECK_EQ(r.master.stats().count(Result::ok), 1u);
}

TEST(noise_before_the_request_is_flushed) {
  Rig r;
  const uint8_t noise[] = {0x41, 0x54};  // "AT": address 0x41, function 0x54
  r.transport.inject_noise(noise, sizeof(noise));
  // The noise arrives before the request is sent, so the master's flush drops it.
  CHECK(r.master.read_holding(0, 4).ok());
}

TEST(never_write_registers_are_not_sent) {
  Rig r;
  CHECK_EQ(r.master.write_single(56, 1).result, Result::refused);
  CHECK_EQ(r.master.write_single(256, 1).result, Result::refused);
  const uint16_t v[] = {1, 2, 3};
  CHECK_EQ(r.master.write_multiple(53, v, 3).result, Result::refused);
  CHECK_EQ(r.sim.answered(), 0u);  // nothing reached the line
  CHECK_EQ(r.sim.refused_writes(), 0u);
  CHECK_EQ(r.master.stats().count(Result::refused), 3u);
}

TEST(inter_frame_gap) {
  ManualClock clock;
  RecordingTransport slow(clock, 9600);
  ModbusMaster m9600(slow, clock);
  CHECK_EQ(m9600.gap_us(), 3645);  // 3.5 characters of 10 bits at 9600 baud
  RecordingTransport fast(clock, 115200);
  ModbusMaster m115(fast, clock);
  CHECK_EQ(m115.gap_us(), 1750);  // fixed above 19200 baud
  MasterConfig cfg;
  cfg.min_gap_us = 5000;
  cfg.timeout_us = 1000;
  m115.set_config(cfg);
  CHECK_EQ(m115.gap_us(), 5000);
  // Two transactions: the second request starts at least one gap after the first ended.
  m115.read_holding(0, 1);
  const int64_t end_first = clock.now_us();
  m115.read_holding(0, 1);
  CHECK(fast.write_times_us[1] - end_first >= 5000);
  CHECK_EQ(fast.flushes, 2);  // stray input is dropped before every request
}

TEST(latency_statistics) {
  Rig r;
  for (int k = 0; k < 20; ++k) {
    r.transport.set_latency_us(10000 + 1000 * k);  // 10..29 ms
    REQUIRE(r.master.read_holding(8, 1).ok());
  }
  const auto med = r.master.stats().latency_ms_median();
  const auto p95 = r.master.stats().latency_ms_p95();
  REQUIRE(med && p95);
  // 19.5 ms plus the wire time of request and answer (8 + 7 bytes at 115200 baud: 1.3 ms).
  CHECK_NEAR(*med, 19.5 + 1.301, 0.01);
  CHECK(*p95 > *med);
  CHECK(*p95 < 30.0f);
  MasterStats empty;
  CHECK(!empty.latency_ms_median().has_value());
}

TEST(latency_window_is_fixed) {
  MasterStats s;
  for (int k = 0; k < 100; ++k) s.record(Result::ok, k < 36 ? 1000000 : 1000);
  // Only the last 64 count: all of them 1 ms.
  CHECK_NEAR(*s.latency_ms_median(), 1.0, 1e-6);
  CHECK_NEAR(*s.latency_ms_p95(), 1.0, 1e-6);
  CHECK_EQ(s.count(Result::ok), 100u);
}
