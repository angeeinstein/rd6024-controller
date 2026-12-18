// The poll scheduler: priorities, coalescing, rate, back-off, Local mode and link states.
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
