// The poll scheduler: priorities, coalescing, rate, back-off, Local mode and link states.
#include <algorithm>
#include <limits>
#include <vector>

#include "poll_scheduler.h"
#include "rd_models.h"
#include "testing.h"

using namespace rdc;
using modbus::Result;

namespace {

const Model* rd6024() { return model_by_name("RD6024"); }

// A scheduler that has read the identity and is in its normal rhythm at time `now`.
struct Started {
  PollScheduler s;
  int64_t now = 0;
  Started() {
    s.set_model(rd6024());
    PollTx tx = s.next(now);  // identity in place of the status
    s.on_result(tx, Result::ok, now);
  }
  // Runs every transaction due up to `until`, answering each with `r`, each taking `cost` ms.
  std::vector<PollTx> run(int64_t until, Result r = Result::ok, int64_t cost = 30) {
    std::vector<PollTx> out;
    while (now < until) {
      PollTx tx = s.next(now);
      if (tx.none()) {
        const int64_t due = s.next_due_ms(now);
        now = due > now ? (due < until ? due : until) : now + 1;
        continue;
      }
      now += cost;
      s.on_result(tx, r, now);
      out.push_back(tx);
    }
    return out;
  }
};

// The next write or STOP; reads in between are answered ok.
PollTx next_write(Started& t) {
  for (int k = 0; k < 10; ++k) {
    PollTx tx = t.s.next(t.now);
    if (tx.kind == PollKind::write || tx.kind == PollKind::stop) return tx;
    if (!tx.none()) t.s.on_result(tx, Result::ok, t.now);
  }
  return PollTx();
}

size_t count_group(const std::vector<PollTx>& txs, GroupId g) {
  size_t n = 0;
  for (const PollTx& t : txs)
    if (t.kind == PollKind::read && t.group == g) ++n;
  return n;
}

}  // namespace

TEST(starts_with_identity_then_status_then_slow_groups) {
  PollScheduler s;
  CHECK_EQ(s.link(0), LinkState::none);
  PollTx a = s.next(0);
  CHECK_EQ(a.kind, PollKind::read);
  CHECK_EQ(a.group, GroupId::identity);  // the model is not known yet
  CHECK_EQ(a.start, 0);
  CHECK_EQ(a.count, 4);
  s.on_result(a, Result::ok, 40);
  s.set_model(rd6024());
  CHECK(s.identity_known());
  PollTx b = s.next(40);
  CHECK_EQ(b.group, GroupId::status);
  CHECK_EQ(b.start, 8);
  CHECK_EQ(b.count, 11);
  s.on_result(b, Result::ok, 80);
  PollTx c = s.next(80);
  CHECK_EQ(c.kind, PollKind::read);
  CHECK_EQ(c.group, GroupId::settings);  // the first group of the start-up refresh
  s.on_result(c, Result::ok, 120);
  CHECK(s.next(120).none());  // one slow group per cycle
  CHECK_EQ(s.next_due_ms(120), 240);  // the next status: 40 + 200 ms
}

TEST(identity_is_read_until_it_answers) {
  PollScheduler s;
  int64_t now = 0;
  for (int k = 0; k < 3; ++k) {
    PollTx tx = s.next(now);
    CHECK_EQ(tx.group, GroupId::identity);
    now += 500;
    s.on_result(tx, Result::timeout, now);
    now = s.next_due_ms(now);
  }
  CHECK_EQ(s.link(now), LinkState::none);  // never answered since start
  CHECK(!s.identity_known());
}

TEST(status_rate_is_5_hz_by_default) {
  Started t;
  const auto txs = t.run(10000);
  const size_t status = count_group(txs, GroupId::status);
  CHECK(status >= 49 && status <= 51);
  CHECK_NEAR(t.s.effective_status_hz(), 5.0, 1e-3);
  // The start-up refresh read every slow group once, calibration included.
  CHECK(count_group(txs, GroupId::calibration) == 1);
  CHECK(count_group(txs, GroupId::presets) >= 2);
  CHECK(count_group(txs, GroupId::temperature) >= 2);
}

TEST(status_rate_is_configurable) {
  Started t;
  t.s.set_status_hz(2.0f);
  t.run(1000);  // settle into the new rhythm
  const auto txs = t.run(11000);
  const size_t status = count_group(txs, GroupId::status);
  CHECK(status >= 19 && status <= 21);
  t.s.set_status_hz(0.0f);  // clamped, not a division by zero
  CHECK_EQ(t.s.status_period_ms(), 10000);
}

TEST(slow_rotation_and_identity_occasionally) {
  Started t;
  const auto txs = t.run(60000);  // 300 cycles
  // After the refresh, the five rotation groups share the cycles; the identity comes every
  // tenth rotation (every 50 cycles), so about 6 times in 300 cycles.
  const size_t identity = count_group(txs, GroupId::identity);
  CHECK(identity >= 5 && identity <= 7);
  const size_t clock = count_group(txs, GroupId::clock);
  CHECK(clock >= 55 && clock <= 62);
}

TEST(writes_go_before_status_and_slow_groups) {
  Started t;
  t.run(1000);
  const int64_t now = t.s.next_due_ms(t.now);  // a status read is due
  const uint16_t v = 1234;
  CHECK_EQ(t.s.queue_write(8, &v, 1), QueueResult::queued);
  PollTx tx = t.s.next(now);
  CHECK_EQ(tx.kind, PollKind::write);
  CHECK_EQ(tx.start, 8);
  CHECK_EQ(tx.values[0], 1234);
  CHECK(tx.single());
  CHECK_EQ(t.s.on_result(tx, Result::ok, now + 30), TxOutcome::done);
  CHECK_EQ(t.s.next(now + 30).group, GroupId::status);
}

TEST(stop_goes_first_and_drops_queued_writes) {
  Started t;
  t.s.queue_write(8, 1000);
  t.s.queue_write(18, 1);  // output on, queued before the STOP
  t.s.request_stop();
  CHECK_EQ(t.s.pending_writes(), 0u);
  PollTx tx = t.s.next(t.now);
  CHECK_EQ(tx.kind, PollKind::stop);
  CHECK_EQ(tx.start, 18);
  CHECK_EQ(tx.values[0], 0);
  CHECK(tx.single());
  // Not confirmed: sent again, before anything else.
  CHECK_EQ(t.s.on_result(tx, Result::timeout, t.now + 500), TxOutcome::retry);
  CHECK(t.s.stop_pending());
  t.s.queue_write(9, 100);
  CHECK_EQ(t.s.next(t.now + 500).kind, PollKind::stop);
  CHECK_EQ(t.s.on_result(tx, Result::ok, t.now + 540), TxOutcome::done);
  CHECK(!t.s.stop_pending());
  CHECK_EQ(t.s.next(t.now + 540).kind, PollKind::write);  // queued after the STOP
}

TEST(coalescing_keeps_only_the_last_slider_value) {
  Started t;
  for (uint16_t v = 100; v <= 1000; v += 100) t.s.queue_write(8, v);
  CHECK_EQ(t.s.pending_writes(), 1u);
  PollTx tx = t.s.next(t.now);
  CHECK_EQ(tx.values[0], 1000);
}

TEST(coalescing_never_reorders_across_other_writes) {
  Started t;
  CHECK_EQ(t.s.queue_write(8, 1200), QueueResult::queued);  // 12 V
  CHECK_EQ(t.s.queue_write(18, 0), QueueResult::queued);    // output off
  CHECK_EQ(t.s.queue_write(8, 3000), QueueResult::queued);  // 30 V: must stay after "off"
  CHECK_EQ(t.s.queue_write(8, 3100), QueueResult::coalesced);
  CHECK_EQ(t.s.pending_writes(), 3u);
  const uint16_t expect_reg[] = {8, 18, 8};
  const uint16_t expect_val[] = {1200, 0, 3100};
  for (int k = 0; k < 3; ++k) {
    PollTx tx = next_write(t);
    CHECK_EQ(tx.start, expect_reg[k]);
    CHECK_EQ(tx.values[0], expect_val[k]);
    t.s.on_result(tx, Result::ok, t.now);
  }
}

TEST(write_multiple_and_queue_limits) {
  Started t;
  const uint16_t vi[] = {1200, 250};
  CHECK_EQ(t.s.queue_write(8, vi, 2), QueueResult::queued);
  const uint16_t vi2[] = {1300, 250};
  CHECK_EQ(t.s.queue_write(8, vi2, 2), QueueResult::coalesced);
  CHECK_EQ(t.s.queue_write(8, vi, 1), QueueResult::queued);  // a different range: not merged
  CHECK_EQ(t.s.queue_write(56, 1), QueueResult::refused);    // calibration
  CHECK_EQ(t.s.queue_write(256, 1), QueueResult::refused);
  const uint16_t clock[] = {2026, 1, 1, 0, 0, 0};
  CHECK_EQ(t.s.queue_write(50, clock, 6), QueueResult::refused);  // 50..55 touches 55
  const uint16_t nine[9] = {};
  CHECK_EQ(t.s.queue_write(80, nine, 9), QueueResult::refused);  // too long
  CHECK_EQ(t.s.queue_write(80, nine, 0), QueueResult::refused);
  for (uint16_t r = 100; t.s.pending_writes() < kWriteQueueSize; ++r) t.s.queue_write(r, 1);
  CHECK_EQ(t.s.queue_write(200, 1), QueueResult::full);
  PollTx tx = t.s.next(t.now);
  CHECK_EQ(tx.count, 2);
  CHECK(!tx.single());
  CHECK_EQ(tx.values[0], 1300);
}

TEST(a_group_of_writes_is_queued_all_or_none) {
  // A request of several writes (the settings 66 and 67) must never change the supply in part:
  // with one free slot, neither is queued (they were queued one by one, and 66 went out alone).
  Started t;
  for (uint16_t r = 100; t.s.free_slots() > 1; ++r) t.s.queue_write(r, 1);
  const size_t before = t.s.pending_writes();
  const uint16_t on = 1, off = 0;
  const WriteSpan two[] = {{66, &on, 1}, {67, &off, 1}};
  CHECK_EQ(t.s.queue_writes(two, 2), QueueResult::full);
  CHECK_EQ(t.s.pending_writes(), before);
  // One write fits.
  CHECK_EQ(t.s.queue_writes(two, 1), QueueResult::queued);
  CHECK_EQ(t.s.pending_writes(), before + 1);
  CHECK_EQ(t.s.free_slots(), 0u);
  // A write that coalesces with the newest queued one needs no slot, also when the queue is full.
  const uint16_t on2 = 0;
  const WriteSpan again[] = {{66, &on2, 1}};
  CHECK_EQ(t.s.queue_writes(again, 1), QueueResult::coalesced);
  // Every write is checked before any is queued: one never-write register refuses the group.
  Started u;
  const uint16_t v = 1200;
  const WriteSpan bad[] = {{8, &v, 1}, {56, &v, 1}};
  CHECK_EQ(u.s.queue_writes(bad, 2), QueueResult::refused);
  CHECK_EQ(u.s.pending_writes(), 0u);
  const WriteSpan empty[] = {{8, nullptr, 1}};
  CHECK_EQ(u.s.queue_writes(empty, 1), QueueResult::refused);
  CHECK_EQ(u.s.queue_writes(nullptr, 0), QueueResult::refused);
  // Within the group, a write to the same registers as the one before it coalesces (counted
  // exactly, not one slot per write): two slots are enough for 8, 8, 18.
  for (uint16_t r = 100; u.s.free_slots() > 2; ++r) u.s.queue_write(r, 1);
  const uint16_t v2 = 1300;
  const WriteSpan three[] = {{8, &v, 1}, {8, &v2, 1}, {18, &on, 1}};
  CHECK_EQ(u.s.queue_writes(three, 3), QueueResult::queued);
  CHECK_EQ(u.s.free_slots(), 0u);
  // Local mode refuses the whole group.
  Started w;
  w.s.set_local(true, w.now);
  CHECK_EQ(w.s.queue_writes(two, 2), QueueResult::refused);
  CHECK_EQ(w.s.pending_writes(), 0u);
}

TEST(status_is_not_starved_by_writes) {
  Started t;
  t.run(1000);
  int64_t now = t.s.next_due_ms(t.now);
  for (uint16_t r = 100; r < 110; ++r) t.s.queue_write(r, 1);
  // Two writes, then the overdue status, then the writes continue.
  for (int k = 0; k < 2; ++k) {
    PollTx w = t.s.next(now);
    CHECK_EQ(w.kind, PollKind::write);
    t.s.on_result(w, Result::ok, now);
  }
  PollTx st = t.s.next(now);
  CHECK_EQ(st.kind, PollKind::read);
  CHECK_EQ(st.group, GroupId::status);
  t.s.on_result(st, Result::ok, now);
  CHECK_EQ(t.s.next(now).kind, PollKind::write);
}

TEST(failed_writes_are_retried_then_dropped) {
  Started t;
  t.s.queue_write(8, 1234);
  PollTx tx = next_write(t);
  CHECK_EQ(t.s.on_result(tx, Result::timeout, t.now), TxOutcome::retry);
  tx = next_write(t);
  CHECK_EQ(tx.kind, PollKind::write);
  CHECK_EQ(t.s.on_result(tx, Result::crc, t.now), TxOutcome::retry);
  tx = next_write(t);
  CHECK_EQ(tx.kind, PollKind::write);
  CHECK_EQ(t.s.on_result(tx, Result::timeout, t.now), TxOutcome::failed);  // third attempt
  CHECK_EQ(t.s.pending_writes(), 0u);
  // A Modbus exception is the device's answer: no retry.
  t.s.queue_write(8, 1234);
  tx = next_write(t);
  CHECK_EQ(t.s.on_result(tx, Result::exception, t.now), TxOutcome::failed);
  CHECK_EQ(t.s.pending_writes(), 0u);
}

TEST(a_write_in_flight_is_not_retried_after_stop) {
  Started t;
  t.s.queue_write(18, 1);
  PollTx tx = t.s.next(t.now);
  t.s.request_stop();  // while the write is on the line
  CHECK_EQ(t.s.on_result(tx, Result::timeout, t.now), TxOutcome::failed);
  CHECK_EQ(t.s.pending_writes(), 0u);
  CHECK_EQ(t.s.next(t.now).kind, PollKind::stop);
}

TEST(retry_keeps_order_ahead_of_newer_writes) {
  Started t;
  t.s.queue_write(8, 1000);
  PollTx tx = t.s.next(t.now);
  t.s.queue_write(8, 2000);  // queued while the first is in flight: not merged into it
  CHECK_EQ(t.s.pending_writes(), 1u);
  CHECK_EQ(t.s.on_result(tx, Result::timeout, t.now), TxOutcome::retry);
  CHECK_EQ(t.s.next(t.now).values[0], 1000);
}

TEST(local_mode_stops_all_traffic) {
  Started t;
  t.run(1000);
  t.s.queue_write(8, 1234);
  t.s.set_local(true, t.now);
  CHECK(t.s.local());
  CHECK_EQ(t.s.pending_writes(), 0u);  // dropped
  CHECK_EQ(t.s.link(t.now), LinkState::local);
  CHECK_EQ(t.s.queue_write(8, 1), QueueResult::refused);
  for (int64_t k = 0; k < 20000; k += 100) CHECK(t.s.next(t.now + k).none());
  CHECK_EQ(t.s.next_due_ms(t.now), INT64_MAX);
  // Remote again: everything is read fresh, and the link is not "lost" from the pause.
  t.now += 20000;
  t.s.set_local(false, t.now);
  CHECK_EQ(t.s.link(t.now), LinkState::ok);
  const auto txs = t.run(t.now + 3000);
  CHECK(count_group(txs, GroupId::calibration) == 1);
  CHECK(count_group(txs, GroupId::identity) >= 1);
  CHECK(count_group(txs, GroupId::settings) >= 1);
}

TEST(stop_is_sent_in_local_mode_and_ends_it) {
  Started t;
  t.s.set_local(true, t.now);
  t.s.request_stop();
  CHECK_EQ(t.s.next_due_ms(t.now), t.now);
  PollTx tx = t.s.next(t.now);
  CHECK_EQ(tx.kind, PollKind::stop);
  CHECK(!t.s.local());
  t.s.on_result(tx, Result::ok, t.now + 30);
  CHECK_EQ(t.s.next(t.now + 30).group, GroupId::status);
}

TEST(link_states_from_the_last_good_answer) {
  PollScheduler s;
  CHECK_EQ(s.link(100000), LinkState::none);
  CHECK(!s.last_answer_ms().has_value());
  PollTx tx = s.next(0);
  s.on_result(tx, Result::ok, 1000);
  CHECK_EQ(*s.last_answer_ms(), 1000);
  CHECK_EQ(s.link(1000), LinkState::ok);
  CHECK_EQ(s.link(2000), LinkState::ok);
  CHECK_EQ(s.link(2001), LinkState::stale);
  CHECK_EQ(s.link(6000), LinkState::stale);
  CHECK_EQ(s.link(6001), LinkState::lost);
  // A Modbus exception is an answer too: the supply is there.
  tx = s.next(7000);
  s.on_result(tx, Result::exception, 7000);
  CHECK_EQ(s.link(7000), LinkState::ok);
  // Errors are not answers.
  tx = s.next(7500);
  s.on_result(tx, Result::crc, 7500);
  CHECK_EQ(s.link(8500), LinkState::stale);
}

TEST(no_slow_groups_while_the_link_is_not_ok) {
  Started t;
  t.run(1000);
  t.run(t.now + 2000, Result::timeout, 500);  // the link becomes stale
  CHECK_EQ(t.s.link(t.now), LinkState::stale);
  const auto txs = t.run(t.now + 10000, Result::timeout, 500);
  CHECK(!txs.empty());
  for (const PollTx& tx : txs) CHECK(tx.group == GroupId::status);
}

TEST(back_off_on_errors_and_recovery) {
  Started t;
  t.run(1000);
  CHECK_EQ(t.s.status_period_ms(), 200);
  PollTx tx = t.s.next(t.s.next_due_ms(t.now));
  t.s.on_result(tx, Result::timeout, t.now);
  CHECK_EQ(t.s.backoff(), 1);
  CHECK_EQ(t.s.status_period_ms(), 400);
  for (int k = 0; k < 5; ++k) t.s.on_result(tx, Result::crc, t.now);
  CHECK_EQ(t.s.backoff(), 3);  // at most 1/8 of the rate
  CHECK_EQ(t.s.status_period_ms(), 1600);
  for (int k = 0; k < 10; ++k) t.s.on_result(tx, Result::ok, t.now);
  CHECK_EQ(t.s.backoff(), 2);
  for (int k = 0; k < 20; ++k) t.s.on_result(tx, Result::ok, t.now);
  CHECK_EQ(t.s.backoff(), 0);
  // Exceptions neither slow down nor speed up.
  t.s.on_result(tx, Result::exception, t.now);
  CHECK_EQ(t.s.backoff(), 0);
}

TEST(identity_is_read_again_after_a_lost_link) {
  Started t;
  t.run(1000);
  t.run(t.now + 6000, Result::timeout, 500);
  CHECK_EQ(t.s.link(t.now), LinkState::lost);
  t.now = t.s.next_due_ms(t.now);
  PollTx tx = t.s.next(t.now);
  t.now += 30;
  t.s.on_result(tx, Result::ok, t.now);  // the supply is back
  CHECK(!t.s.identity_known());          // it may have been swapped or restarted
  PollTx again = t.s.next(t.s.next_due_ms(t.now));
  CHECK_EQ(again.group, GroupId::identity);
}

TEST(range_model_reads_8_to_20) {
  PollScheduler s;
  s.set_model(model_by_name("RD6012P"));
  PollTx tx = s.next(0);
  s.on_result(tx, Result::ok, 10);
  PollTx st = s.next(10);
  CHECK_EQ(st.group, GroupId::status);
  CHECK_EQ(st.count, 13);
}

TEST(link_state_names) {
  CHECK_EQ(link_state_name(LinkState::none), "none");
  CHECK_EQ(link_state_name(LinkState::ok), "ok");
  CHECK_EQ(link_state_name(LinkState::stale), "stale");
  CHECK_EQ(link_state_name(LinkState::lost), "lost");
  CHECK_EQ(link_state_name(LinkState::local), "local");
}

// Review finding: from 30 V / 3 A with a 100 W limit, "1 A" then "60 V" are both accepted; if the
// 1 A write fails, the 60 V write must not go out on its own. The service cancels the queue.
TEST(cancel_writes_drops_dependent_writes_but_keeps_stop) {
  Started t;
  t.s.queue_write(9, 100);    // I = 1 A
  t.s.queue_write(8, 6000);   // V = 60 V, accepted only because of the 1 A
  PollTx tx = next_write(t);
  CHECK_EQ(tx.start, 9);
  CHECK_EQ(t.s.on_result(tx, Result::exception, t.now), TxOutcome::failed);
  t.s.cancel_writes();
  CHECK_EQ(t.s.pending_writes(), 0u);
  // Only reads come next, no write to register 8.
  for (int k = 0; k < 5; ++k) {
    PollTx n = t.s.next(t.now);
    CHECK(n.kind != PollKind::write);
    if (n.kind != PollKind::none) t.s.on_result(n, Result::ok, t.now);
    t.now += 50;
  }
  // A pending STOP survives a cancel.
  t.s.request_stop();
  t.s.cancel_writes();
  CHECK_EQ(t.s.next(t.now).kind, PollKind::stop);
}

// Review finding: a write on the wire has left the queue; new writes must not fill its slot, or
// its retry is pushed out silently (reported as "retry", so nothing that depends on it is cancelled).
TEST(a_write_in_flight_keeps_its_slot_for_a_retry) {
  Started t;
  t.s.queue_write(9, 100);  // I = 1 A
  PollTx tx = next_write(t);
  CHECK(t.s.write_in_flight());
  size_t queued = 0;
  for (uint16_t k = 0; k < kWriteQueueSize + 4; ++k) {
    // Different registers, so nothing coalesces (66..72 settings, 84+ presets).
    const uint16_t reg = static_cast<uint16_t>(k < 7 ? 66 + k : 84 + (k - 7) * 4);
    if (t.s.queue_write(reg, 1) == QueueResult::queued) ++queued;
  }
  CHECK_EQ(queued, kWriteQueueSize - 1);  // one slot stays reserved
  CHECK_EQ(t.s.free_slots(), 0u);
  CHECK_EQ(t.s.on_result(tx, Result::timeout, t.now), TxOutcome::retry);
  CHECK_EQ(next_write(t).start, 9);  // the retry comes first, nothing was lost
}

// ---- battery fast mode (while a charge runs) ------------------------------------------------

namespace {

// Times of the battery-group reads in txs, which `run` answered at start + cost each.
std::vector<int64_t> battery_read_times(Started& t, int64_t until, int64_t cost = 30) {
  std::vector<int64_t> times;
  while (t.now < until) {
    PollTx tx = t.s.next(t.now);
    if (tx.none()) {
      const int64_t due = t.s.next_due_ms(t.now);
      t.now = due > t.now ? (due < until ? due : until) : t.now + 1;
      continue;
    }
    if (tx.kind == PollKind::read && tx.group == GroupId::battery) times.push_back(t.now);
    t.now += cost;
    t.s.on_result(tx, Result::ok, t.now);
  }
  return times;
}

int64_t max_gap(const std::vector<int64_t>& times) {
  int64_t g = 0;
  for (size_t k = 1; k < times.size(); ++k) g = std::max(g, times[k] - times[k - 1]);
  return g;
}

}  // namespace

TEST(battery_group_is_slow_without_fast_mode) {
  Started t;
  t.run(2000);  // past the start-up refresh
  const std::vector<int64_t> times = battery_read_times(t, 62000);
  // One slow slot per status cycle (5 Hz), five groups in rotation: once a second at best is
  // not what a charge needs; here it comes about once per 1.0-1.2 s only because nothing else
  // competes. With writes or a back-off it gets much rarer (next test).
  CHECK(!t.s.battery_fast());
  CHECK(times.size() >= 45 && times.size() <= 61);
}

TEST(battery_fast_mode_reads_the_battery_group_every_second) {
  Started t;
  t.run(2000);
  t.s.set_battery_fast(true, t.now);
  CHECK(t.s.battery_fast());
  CHECK_EQ(t.s.battery_period_ms(), 1000);
  const int64_t from = t.now;
  const std::vector<int64_t> times = battery_read_times(t, from + 60000);
  REQUIRE(!times.empty());
  CHECK(times.front() - from <= 30);  // at once when switched on
  CHECK(times.size() >= 60 && times.size() <= 61);
  // Keeps the rhythm: each read at most one bus transaction late.
  CHECK(max_gap(times) <= 1000 + 30);
  // The status rate is not reduced by it.
  Started u;
  u.run(2000);
  u.s.set_battery_fast(true, u.now);
  const auto txs = u.run(u.now + 10000);
  CHECK(count_group(txs, GroupId::status) >= 49);
  CHECK(count_group(txs, GroupId::battery) >= 10);
}

TEST(battery_fast_mode_skips_the_battery_rotation_slot) {
  Started t;
  t.run(2000);
  t.s.set_battery_fast(true, t.now);
  const auto txs = t.run(t.now + 30000);
  // 30 s: 30 timed battery reads, none extra from the rotation (which then covers the other
  // four groups more often).
  const size_t battery = count_group(txs, GroupId::battery);
  CHECK(battery >= 30 && battery <= 31);
  CHECK(count_group(txs, GroupId::clock) >= 30);
  t.s.set_battery_fast(false, t.now);
  CHECK(!t.s.battery_fast());
  const auto later = t.run(t.now + 10000);
  CHECK(count_group(later, GroupId::battery) >= 8);  // back in the rotation
}

TEST(battery_fast_mode_holds_on_a_saturated_bus) {
  // Status reads that take longer than the status period (e.g. 1200 baud, 350 ms each) leave
  // no spare time between them; the battery reads must still come (found by Codex).
  Started t;
  t.run(2000, Result::ok, 350);
  t.s.set_battery_fast(true, t.now);
  const auto txs = t.run(t.now + 30000, Result::ok, 350);
  const size_t battery = count_group(txs, GroupId::battery);
  const size_t status = count_group(txs, GroupId::status);
  CHECK(battery >= 25);  // about one per second
  CHECK(status >= 50);   // the status reads keep most of the bus
}

TEST(battery_fast_mode_holds_against_a_stream_of_writes) {
  Started t;
  t.run(2000);
  t.s.set_battery_fast(true, t.now);
  std::vector<int64_t> times;
  const int64_t until = t.now + 20000;
  uint16_t v = 100;
  while (t.now < until) {
    // A write queued before every transaction (a slider): writes are first, but at most two in
    // a row while a status or battery read is due.
    t.s.queue_write(9, v++);
    PollTx tx = t.s.next(t.now);
    REQUIRE(!tx.none());
    if (tx.kind == PollKind::read && tx.group == GroupId::battery) times.push_back(t.now);
    t.now += 30;
    t.s.on_result(tx, Result::ok, t.now);
  }
  CHECK(times.size() >= 19);
  CHECK(max_gap(times) <= 1000 + 3 * 30);
}

TEST(stop_goes_before_a_due_battery_read) {
  Started t;
  t.run(2000);
  t.s.set_battery_fast(true, t.now);
  t.s.request_stop();
  PollTx tx = t.s.next(t.now);
  CHECK_EQ(tx.kind, PollKind::stop);
  t.now += 30;
  t.s.on_result(tx, Result::ok, t.now);
  const uint16_t v = 500;
  t.s.queue_write(8, &v, 1);
  tx = t.s.next(t.now);
  CHECK_EQ(tx.kind, PollKind::write);  // a queued write also goes first
  t.now += 30;
  t.s.on_result(tx, Result::ok, t.now);
  tx = t.s.next(t.now);
  if (tx.group == GroupId::status) {  // a due status read goes before the battery read
    t.now += 30;
    t.s.on_result(tx, Result::ok, t.now);
    tx = t.s.next(t.now);
  }
  CHECK_EQ(tx.kind, PollKind::read);
  CHECK_EQ(tx.group, GroupId::battery);
}

TEST(battery_fast_mode_follows_the_back_off_and_the_link) {
  Started t;
  t.run(2000);
  t.s.set_battery_fast(true, t.now);
  // Errors slow the status down to 1.6 s: the battery read then comes with the status, no more
  // often (a struggling bus gets no extra traffic).
  for (int k = 0; k < 3; ++k) {
    PollTx tx = t.s.next(t.now);
    while (tx.none()) {
      t.now = t.s.next_due_ms(t.now);
      tx = t.s.next(t.now);
    }
    t.now += 30;
    t.s.on_result(tx, Result::crc, t.now);
  }
  CHECK_EQ(t.s.backoff(), 3);
  CHECK_EQ(t.s.battery_period_ms(), 1600);
  // No battery reads while the link is not ok: only the status keeps probing.
  PollScheduler dead;
  dead.set_model(rd6024());
  PollTx id = dead.next(0);
  dead.on_result(id, Result::ok, 30);
  dead.set_battery_fast(true, 30);
  int64_t now = 30;
  size_t battery = 0;
  for (int k = 0; k < 40; ++k) {
    PollTx tx = dead.next(now);
    if (tx.none()) {
      now = dead.next_due_ms(now);
      continue;
    }
    if (tx.group == GroupId::battery) ++battery;
    now += 500;
    dead.on_result(tx, Result::timeout, now);
  }
  CHECK(dead.link(now) != LinkState::ok);
  CHECK(battery <= 1);  // at most the one sent while the link was still ok
}

TEST(battery_fast_mode_needs_the_identity_and_stops_in_local_mode) {
  PollScheduler s;
  s.set_battery_fast(true, 0);
  PollTx tx = s.next(0);
  CHECK_EQ(tx.group, GroupId::identity);  // the model first
  s.on_result(tx, Result::ok, 30);
  s.set_model(rd6024());
  s.set_local(true, 30);
  CHECK(s.next(1000).none());
  CHECK_EQ(s.next_due_ms(1000), std::numeric_limits<int64_t>::max());
}

TEST(refresh_reads_one_group_ahead_of_the_rotation) {
  Started t;
  t.run(3000);
  t.s.refresh(GroupId::battery);
  for (int k = 0; k < 4; ++k) {
    PollTx tx = t.s.next(t.now);
    if (tx.none()) {
      t.now = t.s.next_due_ms(t.now);
      continue;
    }
    if (tx.group != GroupId::status) {
      CHECK_EQ(tx.group, GroupId::battery);
      break;
    }
    t.now += 30;
    t.s.on_result(tx, Result::ok, t.now);
  }
}

TEST(a_writes_tag_comes_back_with_it_through_retries_and_coalescing) {
  Started t;
  t.run(1000);
  const uint16_t v = 100;
  t.s.queue_write(8, &v, 1, 7);
  PollTx tx = next_write(t);
  CHECK_EQ(tx.tag, 7u);
  CHECK_EQ(t.s.on_result(tx, Result::timeout, t.now), TxOutcome::retry);
  tx = next_write(t);
  CHECK_EQ(tx.tag, 7u);  // the retry still names its writer
  t.s.on_result(tx, Result::ok, t.now);
  const uint16_t a = 1, b = 2;
  t.s.queue_write(9, &a, 1, 3);
  t.s.queue_write(9, &b, 1, 4);  // coalesced: the newest values, the newest writer
  tx = next_write(t);
  CHECK_EQ(tx.values[0], 2);
  CHECK_EQ(tx.tag, 4u);
  t.s.on_result(tx, Result::ok, t.now);
  t.s.queue_write(18, 0);  // no tag
  CHECK_EQ(next_write(t).tag, 0u);
}

TEST(the_tags_of_dropped_writes_are_reported_once_each) {
  // A cancel (after a failed write) or a STOP drops queued writes that never reach the supply:
  // their writers must be told, not only the writer of the write that failed.
  Started t;
  t.run(1000);
  const uint16_t a = 100, b = 200, c = 1;
  t.s.queue_write(8, &a, 1, 5);
  t.s.queue_write(9, &b, 1, 6);
  t.s.queue_write(66, &c, 1, 6);
  t.s.queue_write(67, &c, 1, 0);  // no tag: never listed
  t.s.cancel_writes();
  uint32_t tags[8] = {};
  CHECK_EQ(t.s.take_dropped_tags(tags, 8), 2u);
  CHECK_EQ(tags[0], 5u);
  CHECK_EQ(tags[1], 6u);
  CHECK_EQ(t.s.take_dropped_tags(tags, 8), 0u);  // taken once
  t.s.queue_write(8, &a, 1, 9);
  CHECK_EQ(t.s.dropped_writes(), 4u);  // this one counts those without a tag as well
  t.s.request_stop();  // a STOP drops queued writes too
  CHECK_EQ(t.s.dropped_writes(), 5u);
  t.s.request_stop();
  CHECK_EQ(t.s.dropped_writes(), 5u);
  CHECK_EQ(t.s.take_dropped_tags(tags, 8), 1u);
  CHECK_EQ(tags[0], 9u);
}

// --- wide reads -----------------------------------------------------------------------------------

namespace {

SchedulerConfig wide_config() {
  SchedulerConfig c;
  c.wide = true;
  c.status_hz = 10.0f;
  return c;
}

// The real supply's rhythm: about 105 ms per answer, whatever the length.
struct Wide {
  PollScheduler s{wide_config()};
  int64_t now = 0;
  bool wide_answered = true;
  Result refused = Result::timeout;
  Wide() {
    s.set_model(rd6024());
    s.on_result(s.next(now), Result::ok, now);  // identity
  }
  std::vector<PollTx> run(int64_t until, int64_t cost = 105) {
    std::vector<PollTx> out;
    while (now < until) {
      PollTx tx = s.next(now);
      if (tx.none()) {
        const int64_t due = s.next_due_ms(now);
        now = due > now ? std::min(due, until) : now + 1;
        continue;
      }
      now += cost;
      const bool ok = wide_answered || tx.count != PollScheduler::kWideCount;
      s.on_result(tx, ok ? Result::ok : refused, now);
      out.push_back(tx);
    }
    return out;
  }
};

}  // namespace

TEST(a_wide_read_covers_temperature_status_and_battery) {
  Wide t;
  PollTx tx;
  do {
    tx = t.s.next(t.now);
    if (tx.group != GroupId::status) t.s.on_result(tx, Result::ok, t.now);
  } while (tx.group != GroupId::status);
  CHECK_EQ(tx.start, 4);
  CHECK_EQ(tx.count, 38);
  CHECK(tx.covers(group(GroupId::temperature)));
  CHECK(tx.covers(group(GroupId::status, rd6024())));
  CHECK(tx.covers(group(GroupId::status, model_by_name("RD6012P"))));
  CHECK(tx.covers(group(GroupId::battery)));
  CHECK(!tx.covers(group(GroupId::clock)));
  CHECK(!tx.covers(group(GroupId::identity)));
}

TEST(wide_reads_give_more_readings_and_everything_in_time) {
  Wide t;
  t.run(3000);  // the first round of everything
  t.s.set_battery_fast(true, t.now);  // changes nothing: the battery comes with every reading
  const auto txs = t.run(63000);
  CHECK(count_group(txs, GroupId::status) >= 60 * 8);  // 8 or more a second (5 before)
  CHECK_EQ(count_group(txs, GroupId::temperature), size_t{0});
  CHECK_EQ(count_group(txs, GroupId::battery), size_t{0});
  CHECK(count_group(txs, GroupId::clock) >= 14);  // each at least every 5 s (kCopySlowMaxAgeMs)
  CHECK(count_group(txs, GroupId::settings) >= 14);
  CHECK(count_group(txs, GroupId::presets) >= 14);
  CHECK(count_group(txs, GroupId::identity) >= 1);
  for (size_t k = 1; k < txs.size(); ++k)  // never two reads in a row without a status
    CHECK(txs[k].group == GroupId::status || txs[k - 1].group == GroupId::status);
}

TEST(wide_mode_reads_a_refreshed_group_at_once) {
  Wide t;
  t.run(5000);
  t.s.refresh(GroupId::battery);  // comes with the status
  t.s.refresh(GroupId::presets);
  int k = 0;
  while (true) {
    const PollTx tx = t.s.next(t.now);
    REQUIRE(tx.kind == PollKind::read);
    t.now += 105;
    t.s.on_result(tx, Result::ok, t.now);
    if (tx.group == GroupId::presets) break;
    CHECK(tx.group == GroupId::status);
    REQUIRE(++k < 3);
  }
}

TEST(stop_and_writes_go_before_wide_reads) {
  Wide t;
  t.run(5000);
  CHECK(t.s.queue_write(reg::kVSet, uint16_t{500}) == QueueResult::queued);
  CHECK(t.s.next(t.now).kind == PollKind::write);
  t.s.request_stop();
  CHECK(t.s.next(t.now).kind == PollKind::stop);
}

TEST(a_supply_that_does_not_answer_the_wide_read_gets_short_ones) {
  Wide t;
  t.wide_answered = false;
  t.run(6000);
  CHECK(!t.s.wide());
  const auto txs = t.run(16000);
  CHECK(count_group(txs, GroupId::status) >= 45);  // the 5 Hz of before
  CHECK(count_group(txs, GroupId::battery) >= 1);
  CHECK(count_group(txs, GroupId::temperature) >= 1);
  for (const PollTx& tx : txs) CHECK(tx.count != PollScheduler::kWideCount);
  CHECK(t.s.link(t.now) == LinkState::ok);
}

TEST(a_refused_wide_read_is_not_asked_again) {
  Wide t;
  t.wide_answered = false;
  t.refused = Result::exception;
  size_t wide = 0;
  for (const PollTx& tx : t.run(5000)) wide += tx.count == PollScheduler::kWideCount ? 1 : 0;
  CHECK_EQ(wide, size_t{1});
  CHECK(!t.s.wide());
}

TEST(a_lost_answer_or_a_pulled_cable_keeps_the_wide_reads) {
  Wide t;
  t.run(5000);
  for (int k = 0; k < 20; ++k) {  // one lost answer now and then
    t.wide_answered = false;
    PollTx tx;
    do {
      tx = t.s.next(t.now);
      t.now += 105;
      if (tx.none()) continue;
      t.s.on_result(tx, tx.count == PollScheduler::kWideCount ? Result::timeout : Result::ok, t.now);
    } while (tx.count != PollScheduler::kWideCount);
    t.wide_answered = true;
    t.run(t.now + 2000);
  }
  CHECK(t.s.wide());
  for (int k = 0; k < 200; ++k) {  // nothing answers at all
    const PollTx tx = t.s.next(t.now);
    t.now += 200;
    if (!tx.none()) t.s.on_result(tx, Result::timeout, t.now);
  }
  CHECK(t.s.link(t.now) == LinkState::lost);
  CHECK(t.s.wide());
  t.run(t.now + 5000);
  CHECK(t.s.link(t.now) == LinkState::ok);
  CHECK(t.s.wide());
}

TEST(the_wide_read_is_tried_again_after_a_lost_link) {
  Wide t;
  t.wide_answered = false;
  t.run(6000);
  REQUIRE(!t.s.wide());
  for (int k = 0; k < 200; ++k) {
    const PollTx tx = t.s.next(t.now);
    t.now += 200;
    if (!tx.none()) t.s.on_result(tx, Result::timeout, t.now);
  }
  t.wide_answered = true;
  const int64_t from = t.now + 20000;  // the back-off takes a while to end
  t.run(from);
  CHECK(t.s.wide());
  const size_t again = count_group(t.run(from + 10000), GroupId::status);
  CHECK(again >= 80);  // the full rate again
}

namespace {

// The largest age of the clock, settings and presets while running, with every `lose`-th answer lost
// (0: none) and the presets asked for again every `ask_ms` (0: never).
int64_t max_slow_age(Wide& t, int64_t for_ms, int lose, int64_t ask_ms) {
  const GroupId slow[] = {GroupId::clock, GroupId::settings, GroupId::presets};
  int64_t read[3] = {t.now, t.now, t.now};
  int64_t worst = 0, next_ask = t.now;
  int n = 0;
  const int64_t until = t.now + for_ms;
  while (t.now < until) {
    if (ask_ms > 0 && t.now >= next_ask) {
      t.s.refresh(GroupId::presets);
      next_ask += ask_ms;
    }
    const PollTx tx = t.s.next(t.now);
    if (tx.none()) {
      t.now = std::max(t.now + 1, std::min(t.s.next_due_ms(t.now), until));
      continue;
    }
    const bool lost = lose > 0 && ++n % lose == 0;
    t.now += lost ? 500 : 108;
    t.s.on_result(tx, lost ? Result::timeout : Result::ok, t.now);
    for (int k = 0; k < 3; ++k) {
      if (!lost && tx.group == slow[k]) read[k] = t.now;
      worst = std::max(worst, t.now - read[k]);
    }
  }
  return worst;
}

}  // namespace

TEST(wide_mode_keeps_the_slow_groups_fresh) {
  // The instrument interfaces answer from copies at most 5 s old (kCopySlowMaxAgeMs).
  for (const int lose : {0, 200, 73, 50}) {
    Wide t;
    t.run(5000);
    const int64_t age = max_slow_age(t, 600000, lose, 0);
    if (age > 5000) std::printf("    every %d. answer lost: %lld ms\n", lose, static_cast<long long>(age));
    CHECK(age <= 5000);
  }
  for (const int64_t ask : {300, 800, 1000}) {  // OVP/OCP written again and again
    Wide t;
    t.run(5000);
    CHECK(max_slow_age(t, 60000, 0, ask) <= 5000);
  }
}

TEST(a_group_the_supply_refuses_is_given_up) {
  for (const bool wide : {true, false}) {
    SchedulerConfig c = wide_config();
    c.wide = wide;
    if (!wide) c.status_hz = 5.0f;
    Wide t;
    t.s = PollScheduler(c);
    t.s.set_model(rd6024());
    size_t calibration = 0, clock = 0;
    while (t.now < 60000) {
      const PollTx tx = t.s.next(t.now);
      if (tx.none()) {
        t.now = std::max(t.now + 1, t.s.next_due_ms(t.now));
        continue;
      }
      t.now += 105;
      const bool no = tx.group == GroupId::calibration;
      calibration += no ? 1 : 0;
      clock += tx.group == GroupId::clock ? 1 : 0;
      t.s.on_result(tx, no ? Result::exception : Result::ok, t.now);
    }
    CHECK_EQ(calibration, size_t{PollScheduler::kRefusedReads});
    CHECK(clock >= 10);
  }
}

// The presets count as confirmed only when no write that touches them is on its way: queued, on the
// wire, or put back for a retry. Other writes (a ramp's) do not matter.
TEST(write_waiting_sees_queued_sent_and_retried_writes) {
  PollScheduler s;
  const uint16_t vi[] = {500, 100};
  const uint16_t preset[] = {1, 2, 3, 4};
  CHECK(!s.write_waiting(0, 119));
  REQUIRE(s.queue_write(8, vi, 2) == QueueResult::queued);
  CHECK(!s.write_waiting(80, 119));
  CHECK(!s.write_waiting(0, 7));
  CHECK(!s.write_waiting(10, 18));
  CHECK(s.write_waiting(9, 18));  // only its second register
  CHECK(s.write_waiting(0, 8));   // only its first
  REQUIRE(s.queue_write(84, preset, 4) == QueueResult::queued);
  CHECK(s.write_waiting(80, 119));
  const PollTx first = s.next(0);
  REQUIRE(first.kind == PollKind::write);
  CHECK(s.write_waiting(8, 9));  // on the wire
  s.on_result(first, modbus::Result::ok, 100);
  CHECK(!s.write_waiting(8, 9));
  const PollTx second = s.next(100);
  REQUIRE(second.kind == PollKind::write && second.start == 84);
  CHECK(s.write_waiting(87, 87));
  CHECK(s.on_result(second, modbus::Result::timeout, 200) == TxOutcome::retry);
  CHECK(s.write_waiting(80, 119));  // back in the queue
  s.cancel_writes();
  CHECK(!s.write_waiting(0, 119));
}
