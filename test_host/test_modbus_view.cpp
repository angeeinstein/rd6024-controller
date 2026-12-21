// The Modbus register view (instruments.md "Modbus TCP"): served ranges, staleness, forwarding,
// the write map, exceptions, and the proof that no request reaches 55..62 or 256.
#include <vector>

#include "fake_remote.h"
#include "modbus_view.h"
#include "testing.h"

using namespace rdc;
using namespace rdc::modbus;

namespace {

constexpr int64_t kNow = 100000;

// A copy as the psu task leaves it: an RD6024 (id 60241), every group read 100 ms ago.
RegisterCopy live_copy() {
  RegisterCopy c;
  c.link_ok = true;
  for (auto& t : c.read_ms) t = kNow - 100;
  c.regs[0] = 60241;
  c.regs[1] = 0;
  c.regs[2] = 12345;
  c.regs[3] = 136;
  c.regs[5] = 31;
  c.regs[8] = 1200;  // 12.00 V
  c.regs[9] = 150;   // 1.50 A
  c.regs[10] = 1198;
  c.regs[11] = 75;
  c.regs[18] = 1;
  for (uint16_t r = 55; r <= 62; ++r) c.regs[r] = static_cast<uint16_t>(1000 + r);
  c.regs[48] = 2026;
  c.regs[49] = 12;
  c.regs[50] = 21;
  c.regs[51] = 10;
  c.regs[52] = 30;
  c.regs[53] = 5;
  c.regs[69] = 1;
  c.regs[72] = 4;
  c.regs[80] = 1200;
  c.regs[81] = 150;
  c.regs[82] = 1300;
  c.regs[83] = 200;
  for (int n = 1; n <= 9; ++n) {
    c.regs[80 + 4 * n] = static_cast<uint16_t>(500 * n);
    c.regs[81 + 4 * n] = 100;
    c.regs[82 + 4 * n] = static_cast<uint16_t>(500 * n + 100);
    c.regs[83 + 4 * n] = 120;
  }
  return c;
}

std::vector<uint8_t> read_req(uint8_t fn, uint16_t start, uint16_t count) {
  return {fn, static_cast<uint8_t>(start >> 8), static_cast<uint8_t>(start), static_cast<uint8_t>(count >> 8),
          static_cast<uint8_t>(count)};
}
std::vector<uint8_t> write1(uint16_t reg, uint16_t v) {
  return {kWriteSingle, static_cast<uint8_t>(reg >> 8), static_cast<uint8_t>(reg), static_cast<uint8_t>(v >> 8),
          static_cast<uint8_t>(v)};
}
std::vector<uint8_t> writen(uint16_t start, const std::vector<uint16_t>& v) {
  std::vector<uint8_t> p = {kWriteMultiple, static_cast<uint8_t>(start >> 8), static_cast<uint8_t>(start),
                            static_cast<uint8_t>(v.size() >> 8), static_cast<uint8_t>(v.size()),
                            static_cast<uint8_t>(2 * v.size())};
  for (uint16_t x : v) {
    p.push_back(static_cast<uint8_t>(x >> 8));
    p.push_back(static_cast<uint8_t>(x));
  }
  return p;
}

struct Bench {
  FakeRemote supply;
  RegisterView view;
  RegisterCopy copy = live_copy();
  RemoteMode mode = RemoteMode::control;
  Pdu out;
  int64_t now = kNow;

  RegisterView::Step run(const std::vector<uint8_t>& pdu) {
    return view.handle(pdu.data(), pdu.size(), copy, mode, supply, now, out);
  }
  // The exception code of the answer, 0 for a normal answer.
  uint8_t ex(const std::vector<uint8_t>& pdu) {
    const RegisterView::Step s = run(pdu);
    CHECK(s == RegisterView::Step::reply);
    return (out.bytes[0] & 0x80) != 0 ? out.bytes[1] : 0;
  }
  uint16_t reg_at(size_t k) const { return get_u16(&out.bytes[2 + 2 * k]); }
};

}  // namespace

TEST(reads_from_the_copy_with_the_supplys_scaling) {
  Bench b;
  REQUIRE(b.ex(read_req(kReadHolding, 0, 4)) == 0);
  CHECK_EQ(b.out.bytes[1], 8);
  CHECK_EQ(b.reg_at(0), 60241);
  CHECK_EQ(b.reg_at(3), 136);
  REQUIRE(b.ex(read_req(kReadInput, 8, 11)) == 0);  // function 04: the same map
  CHECK_EQ(b.out.bytes[0], kReadInput);
  CHECK_EQ(b.reg_at(0), 1200);
  CHECK_EQ(b.reg_at(10), 1);
  REQUIRE(b.ex(read_req(kReadHolding, 80, 40)) == 0);
  CHECK_EQ(b.reg_at(2), 1300);
  REQUIRE(b.ex(read_req(kReadHolding, 55, 8)) == 0);  // calibration: read only, readable
  CHECK_EQ(b.reg_at(0), 1055);
  CHECK(b.supply.calls.empty());
  CHECK_EQ(b.supply.readings_calls, 0);
}

TEST(a_stale_copy_answers_0x0b_never_old_values) {
  Bench b;
  b.copy.read_ms[static_cast<size_t>(GroupId::status)] = kNow - kCopyStatusMaxAgeMs - 1;
  CHECK_EQ(b.ex(read_req(kReadHolding, 8, 2)), kExTargetFailed);
  CHECK_EQ(b.ex(read_req(kReadHolding, 0, 4)), 0);  // identity is still current
  b.copy.read_ms[static_cast<size_t>(GroupId::clock)] = kNow - kCopySlowMaxAgeMs - 1;
  CHECK_EQ(b.ex(read_req(kReadHolding, 48, 6)), kExTargetFailed);
  b.copy.read_ms[static_cast<size_t>(GroupId::settings)] = -1;  // never read
  CHECK_EQ(b.ex(read_req(kReadHolding, 66, 7)), kExTargetFailed);
  b.copy.link_ok = false;  // link not ok: nothing is current
  CHECK_EQ(b.ex(read_req(kReadHolding, 0, 4)), kExTargetFailed);
}

TEST(ranges_outside_the_copy_are_forwarded_as_one_read) {
  Bench b;
  CHECK(b.run(read_req(kReadHolding, 0, 20)) == RegisterView::Step::forward);  // 19 is in no group
  CHECK_EQ(b.view.forward_start(), 0);
  CHECK_EQ(b.view.forward_count(), 20);
  const uint16_t regs[20] = {60241, 0, 1, 136};
  b.view.forwarded(regs, 20, b.out);
  CHECK_EQ(b.out.bytes[0], kReadHolding);
  CHECK_EQ(b.out.bytes[1], 40);
  CHECK_EQ(b.reg_at(0), 60241);
  CHECK(b.run(read_req(kReadInput, 256, 1)) == RegisterView::Step::forward);  // reading is always fine
  b.view.forward_failed(kExBusy, b.out);
  CHECK_EQ(b.out.bytes[0], kReadInput | 0x80);
  CHECK_EQ(b.out.bytes[1], kExBusy);
  CHECK(b.run(read_req(kReadHolding, 63, 3)) == RegisterView::Step::forward);
  CHECK(b.run(read_req(kReadHolding, 100, 25)) == RegisterView::Step::forward);  // 120..124
  CHECK(b.supply.calls.empty());
}

TEST(read_count_and_function_checks) {
  Bench b;
  CHECK_EQ(b.ex(read_req(kReadHolding, 0, 0)), kExIllegalValue);
  CHECK_EQ(b.ex(read_req(kReadHolding, 0, 126)), kExIllegalValue);
  CHECK_EQ(b.ex(read_req(kReadHolding, 0xFFFF, 2)), kExIllegalAddress);
  CHECK_EQ(b.ex({0x01, 0, 0, 0, 1}), kExIllegalFunction);
  CHECK_EQ(b.ex({0x2B, 0x0E, 1, 0}), kExIllegalFunction);
  CHECK_EQ(b.ex({kReadHolding, 0, 0}), kExIllegalValue);  // cut short
}

TEST(writes_map_to_the_requests_with_the_supplys_scaling) {
  Bench b;
  CHECK_EQ(b.ex(write1(8, 1234)), 0);
  CHECK_EQ(b.out.len, 5u);  // function 6 echoes
  CHECK_EQ(get_u16(&b.out.bytes[3]), 1234);
  CHECK_EQ(b.ex(writen(8, {500, 250})), 0);
  CHECK_EQ(get_u16(&b.out.bytes[3]), 2);  // function 16: the count
  CHECK_EQ(b.ex(write1(18, 1)), 0);
  CHECK_EQ(b.ex(write1(19, 4)), 0);
  CHECK_EQ(b.ex(writen(66, {1, 0, 0, 1, 0, 2, 3})), 0);
  CHECK_EQ(b.ex(writen(82, {1500, 300})), 0);
  REQUIRE(b.supply.calls.size() == 6u);
  CHECK_NEAR(*b.supply.calls[0].sp.v_set, 12.34, 1e-4);
  CHECK(!b.supply.calls[0].sp.i_set && !b.supply.calls[0].sp.on);
  CHECK_NEAR(*b.supply.calls[1].sp.v_set, 5.0, 1e-4);
  CHECK_NEAR(*b.supply.calls[1].sp.i_set, 2.5, 1e-4);
  CHECK(*b.supply.calls[2].sp.on);
  CHECK_EQ(b.supply.calls[3].n, 4);
  CHECK_EQ(*b.supply.calls[4].settings.value[5], 2);
  CHECK_EQ(*b.supply.calls[4].settings.value[6], 3);
  CHECK_NEAR(*b.supply.calls[5].ovp, 15.0, 1e-4);
  CHECK_NEAR(*b.supply.calls[5].ocp, 3.0, 1e-4);
}

TEST(the_clock_is_written_as_a_whole_at_register_53) {
  Bench b;
  CHECK_EQ(b.ex(write1(48, 2027)), 0);
  CHECK_EQ(b.ex(writen(49, {1, 2})), 0);
  CHECK(b.supply.calls.empty());  // kept, not written yet
  CHECK_EQ(b.ex(write1(53, 7)), 0);
  REQUIRE(b.supply.calls.size() == 1u);
  const ClockValue& c = b.supply.calls[0].clock;
  CHECK_EQ(c.year, 2027);
  CHECK_EQ(c.month, 1);
  CHECK_EQ(c.day, 2);
  CHECK_EQ(c.hour, 10);  // from the copy
  CHECK_EQ(c.minute, 30);
  CHECK_EQ(c.second, 7);
  // All six at once.
  CHECK_EQ(b.ex(writen(48, {2028, 3, 4, 5, 6, 7})), 0);
  REQUIRE(b.supply.calls.size() == 2u);
  CHECK_EQ(b.supply.calls[1].clock.year, 2028);
  // A month 13 is refused, nothing written.
  CHECK_EQ(b.ex(writen(48, {2028, 13, 4, 5, 6, 7})), kExIllegalValue);
  CHECK_EQ(b.supply.calls.size(), 2u);
}

TEST(kept_parts_expire_and_a_stale_copy_cannot_fill_them) {
  Bench b;
  CHECK_EQ(b.ex(write1(48, 2030)), 0);
  b.now += RegisterView::kStageMaxAgeMs + 1;
  for (auto& t : b.copy.read_ms) t = b.now - 100;
  CHECK_EQ(b.ex(write1(53, 0)), 0);
  REQUIRE(b.supply.calls.size() == 1u);
  CHECK_EQ(b.supply.calls[0].clock.year, 2026);  // the old part expired: the copy's year
  // That write fills in the parts for 10 s (ClockMemo); after that, a stale copy cannot.
  b.now += ClockMemo::kMaxAgeMs + 1;
  b.copy.read_ms[static_cast<size_t>(GroupId::clock)] = -1;
  CHECK_EQ(b.ex(write1(53, 0)), kExTargetFailed);
  CHECK_EQ(b.supply.calls.size(), 1u);
}

TEST(a_time_written_after_a_whole_clock_keeps_its_date) {
  // The whole clock is only queued; the copy still shows the old one. The time written next must
  // build on the clock just written, or it would set the old date back (and the scheduler,
  // coalescing the two writes into the second, would lose the date).
  Bench b;
  CHECK_EQ(b.ex(writen(48, {2027, 1, 2, 23, 59, 58})), 0);
  b.now += 1000;
  CHECK_EQ(b.ex(writen(51, {1, 2, 3})), 0);
  REQUIRE(b.supply.calls.size() == 2u);
  const ClockValue& c = b.supply.calls[1].clock;
  CHECK_EQ(c.year, 2027);
  CHECK_EQ(c.month, 1);
  CHECK_EQ(c.day, 2);
  CHECK_EQ(c.hour, 1);
  CHECK_EQ(c.second, 3);
  REQUIRE(b.supply.queued_clock.has_value());
  CHECK_EQ(b.supply.queued_clock->year, 2027);
  CHECK_EQ(b.supply.queued_clock->day, 2);
  // A date alone 2 s later keeps the time just written, advanced: 01:02:05.
  b.now += 2000;
  CHECK_EQ(b.ex(writen(48, {2028, 3, 4})), 0);
  CHECK_EQ(b.ex(write1(53, 5)), 0);  // completes the clock; 51 and 52 from the last write
  REQUIRE(b.supply.calls.size() == 3u);
  CHECK_EQ(b.supply.calls[2].clock.year, 2028);
  CHECK_EQ(b.supply.calls[2].clock.hour, 1);
  CHECK_EQ(b.supply.calls[2].clock.minute, 2);
  CHECK_EQ(b.supply.calls[2].clock.second, 5);
}

TEST(the_copy_counts_again_once_it_shows_the_written_clock) {
  Bench b;
  CHECK_EQ(b.ex(writen(48, {2027, 1, 2, 23, 59, 58})), 0);
  // A clock read sent 500 ms after the write shows it (within 2 s: the supply's clock went over
  // midnight 1 s earlier than the controller counts). From then on the copy counts: its date.
  b.now += 1000;
  b.copy.regs[48] = 2027;
  b.copy.regs[49] = 1;
  b.copy.regs[50] = 3;
  b.copy.regs[51] = 0;
  b.copy.regs[52] = 0;
  b.copy.regs[53] = 0;
  b.copy.read_ms[static_cast<size_t>(GroupId::clock)] = b.now - 500;
  CHECK_EQ(b.ex(writen(51, {1, 2, 3})), 0);
  REQUIRE(b.supply.calls.size() == 2u);
  CHECK_EQ(b.supply.calls[1].clock.day, 3);
}

TEST(a_preset_is_written_as_a_whole_at_its_fourth_register) {
  Bench b;
  CHECK_EQ(b.ex(writen(88, {1000, 200})), 0);  // M2 V, I
  CHECK(b.supply.calls.empty());
  CHECK_EQ(b.ex(write1(91, 250)), 0);  // M2 OCP: completes it, OVP from the copy
  REQUIRE(b.supply.calls.size() == 1u);
  const auto& c = b.supply.calls[0];
  CHECK_EQ(c.n, 2);
  CHECK_NEAR(c.preset.v, 10.0, 1e-4);
  CHECK_NEAR(c.preset.i, 2.0, 1e-4);
  CHECK_NEAR(c.preset.ovp, 11.0, 1e-4);
  CHECK_NEAR(c.preset.ocp, 2.5, 1e-4);
  CHECK_EQ(b.ex(writen(116, {100, 200, 300, 400})), 0);  // M9 in one write
  REQUIRE(b.supply.calls.size() == 2u);
  CHECK_EQ(b.supply.calls[1].n, 9);
}

TEST(writes_spanning_two_requests_or_unknown_registers_answer_0x02) {
  Bench b;
  CHECK_EQ(b.ex(writen(8, {1, 2, 3})), kExIllegalAddress);  // 10 is a measurement
  CHECK_EQ(b.ex(writen(18, {0, 1})), kExIllegalAddress);    // output and recall
  CHECK_EQ(b.ex(writen(86, {1, 2, 3, 4})), kExIllegalAddress);  // M1 and M2
  CHECK_EQ(b.ex(writen(83, {1, 2})), kExIllegalAddress);  // M0 OCP and M1 V
  CHECK_EQ(b.ex(write1(80, 1)), kExIllegalAddress);         // M0 V: not writable
  CHECK_EQ(b.ex(write1(0, 1)), kExIllegalAddress);
  CHECK_EQ(b.ex(write1(15, 1)), kExIllegalAddress);  // keypad lock
  CHECK_EQ(b.ex(write1(73, 1)), kExIllegalAddress);  // settings beyond 72: phase 0
  CHECK_EQ(b.ex(write1(120, 1)), kExIllegalAddress);
  CHECK(b.supply.calls.empty());
}

TEST(values_out_of_the_registers_range_answer_0x03) {
  Bench b;
  CHECK_EQ(b.ex(write1(18, 2)), kExIllegalValue);
  CHECK_EQ(b.ex(write1(19, 0)), kExIllegalValue);
  CHECK_EQ(b.ex(write1(19, 10)), kExIllegalValue);
  CHECK_EQ(b.ex(write1(72, 6)), kExIllegalValue);
  CHECK_EQ(b.ex(write1(69, 2)), kExIllegalValue);
  CHECK_EQ(b.ex(writen(66, {0, 0, 0, 0, 0, 16, 0})), kExIllegalValue);
  CHECK_EQ(b.ex({kWriteMultiple, 0, 8, 0, 2, 3, 0, 1, 0}), kExIllegalValue);  // byte count wrong
  CHECK(b.supply.calls.empty());
}

TEST(refusals_map_to_their_exceptions) {
  Bench b;
  b.supply.outcome = RemoteOutcome::refused;
  CHECK_EQ(b.ex(write1(8, 9999)), kExIllegalValue);
  b.supply.outcome = RemoteOutcome::conflict;
  CHECK_EQ(b.ex(write1(8, 100)), kExBusy);
  b.supply.outcome = RemoteOutcome::busy;
  CHECK_EQ(b.ex(write1(8, 100)), kExBusy);
  b.supply.outcome = RemoteOutcome::link;
  CHECK_EQ(b.ex(write1(18, 1)), kExTargetFailed);
}

TEST(a_write_of_several_settings_applies_all_or_nothing) {
  // FC16 to 66..67 needs two writes in the psu service's queue. With room for one, the request
  // answers 0x06 (busy) and nothing changes: not 66 alone (it was queued on its own once).
  Bench b;
  b.supply.free_slots = 1;
  CHECK_EQ(b.ex(writen(66, {1, 0})), kExBusy);
  CHECK(b.supply.written.empty());
  CHECK_EQ(*b.supply.free_slots, 1u);
  // One setting fits, and so does the pair once there is room for both.
  CHECK_EQ(b.ex(write1(66, 1)), 0);
  CHECK(b.supply.written == std::vector<uint16_t>({66}));
  b.supply.free_slots = 2;
  CHECK_EQ(b.ex(writen(66, {1, 0})), 0);
  CHECK(b.supply.written == std::vector<uint16_t>({66, 66, 67}));
  CHECK_EQ(*b.supply.free_slots, 0u);
  // V and I in one request are one write: it fits one slot.
  b.supply.free_slots = 1;
  CHECK_EQ(b.ex(writen(8, {500, 250})), 0);
}

TEST(read_mode_allows_only_output_off) {
  Bench b;
  b.mode = RemoteMode::read;
  CHECK_EQ(b.ex(write1(8, 100)), kExIllegalFunction);
  CHECK_EQ(b.ex(write1(18, 1)), kExIllegalFunction);
  CHECK_EQ(b.ex(write1(19, 1)), kExIllegalFunction);
  CHECK_EQ(b.ex(write1(48, 2026)), kExIllegalFunction);  // not even kept
  CHECK(b.supply.calls.empty());
  CHECK_EQ(b.ex(write1(18, 0)), 0);
  CHECK_EQ(b.ex(writen(18, {0})), 0);
  REQUIRE(b.supply.calls.size() == 2u);
  CHECK(!*b.supply.calls[0].sp.on);
  CHECK_EQ(b.ex(read_req(kReadHolding, 8, 2)), 0);  // reads work
  b.mode = RemoteMode::off;
  CHECK_EQ(b.ex(read_req(kReadHolding, 8, 2)), kExIllegalFunction);
  CHECK_EQ(b.ex(write1(18, 0)), kExIllegalFunction);
}

TEST(setpoint_writes_need_a_current_identity) {
  Bench b;
  b.copy.read_ms[static_cast<size_t>(GroupId::identity)] = -1;
  CHECK_EQ(b.ex(write1(8, 100)), kExTargetFailed);
  CHECK_EQ(b.ex(write1(82, 100)), kExTargetFailed);
  CHECK_EQ(b.ex(write1(18, 0)), 0);  // output off needs no scaling
  CHECK_EQ(b.supply.calls.size(), 1u);
}

TEST(never_write_registers_are_not_writable_by_any_target) {
  for (uint32_t r = 0; r <= 0xFFFF; ++r) {
    const WriteTarget t = write_target(static_cast<uint16_t>(r));
    if (never_write(static_cast<uint16_t>(r))) CHECK(t.kind == WriteKind::none);
  }
  for (uint16_t r = 55; r <= 62; ++r) CHECK(write_target(r).kind == WriteKind::none);
  CHECK(write_target(256).kind == WriteKind::none);
}

TEST(no_write_of_any_address_or_range_reaches_55_to_62_or_256) {
  Bench b;
  // Every single-register write, with a few values each.
  for (uint32_t r = 0; r <= 0xFFFF; ++r) {
    for (uint16_t v : {0, 1, 5, 0xFFFF}) {
      const uint8_t e = b.ex(write1(static_cast<uint16_t>(r), v));
      if (never_write(static_cast<uint16_t>(r))) CHECK_EQ(e, kExIllegalAddress);
    }
  }
  // Every multi-register write from 0..300 of 1..123 registers (all values 1), so every range
  // that touches or spans 55..62 or 256 is tried, and a few ranges up to the top.
  for (uint32_t start = 0; start <= 300; ++start) {
    for (uint32_t count = 1; count <= 123; ++count) {
      const std::vector<uint16_t> v(count, 1);
      const uint8_t e = b.ex(writen(static_cast<uint16_t>(start), v));
      if (touches_never_write(static_cast<uint16_t>(start), count)) CHECK_EQ(e, kExIllegalAddress);
    }
  }
  for (uint32_t count = 1; count <= 123; ++count) {
    b.ex(writen(static_cast<uint16_t>(0x10000 - count), std::vector<uint16_t>(count, 0)));
  }
  CHECK(!b.supply.calls.empty());  // the fuzz did reach the requests
  CHECK(!b.supply.wrote_never_write());
  for (uint16_t r : b.supply.written) {
    CHECK(r == 8 || r == 9 || r == 18 || r == 19 || (r >= 48 && r <= 53) || (r >= 66 && r <= 72) ||
          (r >= 82 && r <= 119));
  }
}

TEST(clock_parts_not_written_come_from_the_copy_advanced_by_its_age) {
  Bench b;
  b.copy.regs[53] = 58;                                                // 10:30:58 ...
  b.copy.read_ms[static_cast<size_t>(GroupId::clock)] = kNow - 3000;  // ... read 3 s ago: 10:31:01 now
  CHECK_EQ(b.ex(write1(48, 2027)), 0);
  CHECK_EQ(b.ex(write1(53, 1)), 0);
  REQUIRE(b.supply.calls.size() == 1u);
  const ClockValue& c = b.supply.calls[0].clock;
  CHECK_EQ(c.year, 2027);
  CHECK_EQ(c.hour, 10);
  CHECK_EQ(c.minute, 31);  // not the copy's 30: a minute back
  CHECK_EQ(c.second, 1);
}

TEST(a_preset_written_in_parts_needs_its_copy_confirmed) {
  Bench b;
  b.copy.presets_unconfirmed = 1u << 2;
  CHECK_EQ(b.ex(write1(91, 250)), kExTargetFailed);  // M2's other parts from an old copy: no
  CHECK(b.supply.calls.empty());
  CHECK_EQ(b.ex(writen(88, {1000, 200, 1100, 250})), 0);  // a whole preset needs no copy
  CHECK_EQ(b.ex(write1(95, 250)), 0);                     // M3 is confirmed
  CHECK_EQ(b.supply.calls.size(), 2u);
}

TEST(output_off_requests_are_recognised) {
  CHECK(is_output_off_request(write1(18, 0).data(), 5));
  CHECK(!is_output_off_request(write1(18, 1).data(), 5));
  CHECK(!is_output_off_request(write1(8, 0).data(), 5));
  const auto m = writen(18, {0});
  CHECK(is_output_off_request(m.data(), m.size()));
  const auto m2 = writen(18, {1});
  CHECK(!is_output_off_request(m2.data(), m2.size()));
  CHECK(!is_output_off_request(read_req(kReadHolding, 18, 1).data(), 5));
}
