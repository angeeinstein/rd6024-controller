// Decides which bus transaction comes next (PLAN 4.2). Pure logic: it sends nothing and reads
// no clock. The psu task asks it what to do, runs the transaction on the ModbusMaster and
// reports the result:
//
//   for (;;) {
//     PollTx tx = sched.next(now_ms);
//     if (tx.kind == PollKind::none) { wait until sched.next_due_ms(now_ms) or a new write; continue; }
//     Reply r = run(tx);                      // read_holding / write_single / write_multiple
//     sched.on_result(tx, r.result, now_ms);  // exactly once per transaction from next()
//   }
//
// Priorities, highest first:
//   1. STOP (output off). Always sent, also in Local mode (it ends Local mode), retried until
//      the supply confirms it.
//   2. Other writes, first in first out. A write to the same registers as the newest queued
//      write replaces its values, so a slider sends only its last value. Only the newest entry
//      is replaced: merging further back would change the order against writes queued in
//      between (e.g. a new voltage would overtake "output off"), and the order is a safety
//      property.
//   3. The status block (8..18, or 8..20 on range models) once per cycle, at the target rate
//      (default 5 Hz). Until the identity (model) is known, the identity block is read instead.
//   4. Battery fast mode only (set_battery_fast, while a charge runs): the battery group
//      (registers 32..41: battery mode and voltage, probe temperature, Ah, Wh) on its own timer,
//      once per battery_fast_ms (1 s), or with every status read when the back-off makes the
//      status slower than that. Its reads count as due reads, so writes cannot starve them, and
//      on a saturated but error-free bus (always status-due) a due battery read goes first once
//      after each status read, so status reads cannot starve them either.
//   5. One slow group per cycle, in rotation: temperature, battery (skipped in fast mode),
//      clock, settings, presets, and the identity every tenth rotation. Groups marked by
//      refresh_all() go first.
//
// Wide reads (config.wide, the firmware's normal way): the stock firmware answers about 9 requests
// a second whatever their length (docs/hardware/rd6024.md), so the status read takes the
// temperatures and the battery group along: registers 4..41 in one request. Then 4 has nothing
// left to do, and 5 reads only the clock, the settings, the presets and the identity: one at a time
// between two status reads, every slow_ms, or at once when refresh() asked for it. A supply that
// does not answer the long request but does answer the short one gets the short reads above, at
// narrow_hz: after kWideStrikes such pairs in a row, or at once when it refuses it (an exception).
// The wide read is tried again after a lost link.
//
// Adaptive: every timeout, CRC or frame error halves the rate (down to 1/8); ten good
// transactions in a row undo one step. Local mode: no traffic at all, so the supply's keypad
// unlocks within 3 s; only a pending STOP is sent.
//
// Not thread-safe: the firmware guards it with a mutex if several tasks queue writes.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "modbus_rtu.h"
#include "rd_models.h"

namespace rdc {

enum class LinkState : uint8_t {
  none,   // no answer since start ("no supply found")
  ok,     // a good answer within stale_after_ms
  stale,  // no good answer for more than stale_after_ms (1 s)
  lost,   // no good answer for more than lost_after_ms (5 s)
  local,  // Local mode: no traffic on purpose
};
const char* link_state_name(LinkState s);  // "none", "ok", "stale", "lost", "local"

enum class PollKind : uint8_t { none, read, write, stop };

constexpr size_t kMaxWriteRegs = 8;     // a write covers at most 8 registers (clock: 6, preset: 4)
constexpr size_t kWriteQueueSize = 16;  // writes waiting

// One transaction to run.
struct PollTx {
  PollKind kind = PollKind::none;
  GroupId group = GroupId::status;  // for reads
  uint16_t start = 0;               // first register
  uint16_t count = 0;               // registers to read or write
  std::array<uint16_t, kMaxWriteRegs> values{};  // for writes and STOP (STOP: register 18 = 0)
  uint32_t seq = 0;                 // identifies a write for on_result()
  uint32_t tag = 0;                 // the writer's tag from queue_write() (0: none)

  bool none() const { return kind == PollKind::none; }
  // The read brings every register of this group.
  bool covers(const Group& g) const {
    return kind == PollKind::read && g.start >= start && g.start + g.count <= start + count;
  }
  // Writes of one register use function 6, longer ones function 16.
  bool single() const { return count == 1; }
};

// One write of a group (PollScheduler::queue_writes): `count` registers from `start`.
struct WriteSpan {
  uint16_t start = 0;
  const uint16_t* values = nullptr;
  size_t count = 0;
};

struct SchedulerConfig {
  float status_hz = 5.0f;          // target rate of the status block
  int64_t stale_after_ms = 1000;
  int64_t lost_after_ms = 5000;
  uint8_t max_backoff = 3;         // the rate halves per step: at 5 Hz 2.5, 1.25, 0.625
  uint16_t ok_to_recover = 10;     // good transactions in a row to undo one step
  uint8_t identity_every = 10;     // identity in the slow rotation every n-th rotation
  uint8_t write_attempts = 3;      // tries per write after timeouts or CRC errors (not STOP)
  uint8_t writes_before_status = 2;  // writes in a row while the status read is overdue
  int64_t battery_fast_ms = 1000;  // battery group period in fast mode (set_battery_fast)
  bool wide = false;               // read 4..41 at once in place of the status block
  float narrow_hz = 5.0f;          // the status rate once a wide config fell back to short reads
  int64_t slow_ms = 1000;          // wide: one slow group per this time (3 groups: each every 3 s)
};

enum class QueueResult : uint8_t {
  queued,     // added at the end
  coalesced,  // replaced the values of the newest queued write to the same registers
  full,       // the queue is full: try again later (busy)
  refused,    // never-write register, empty or too long, or Local mode
};

enum class TxOutcome : uint8_t {
  done,   // the transaction did its job
  retry,  // a write or STOP failed and will be sent again
  failed, // a read failed, or a write was refused by the device or failed too often (dropped)
};

class PollScheduler {
 public:
  explicit PollScheduler(const SchedulerConfig& config = SchedulerConfig());

  // The model decides the length of the status block (nullptr: unknown, 8..18).
  void set_model(const Model* model) { model_ = model; }
  // Target status rate, clamped to 0.1..50 Hz.
  void set_status_hz(float hz);
  const SchedulerConfig& config() const { return config_; }
  // Status reads are wide now (configured, and the supply answers them).
  bool wide() const { return config_.wide && !wide_failed_; }
  static constexpr uint16_t kWideStart = 4;    // temperatures 4..7, status 8..20, battery 32..41
  static constexpr uint16_t kWideCount = 38;
  static constexpr uint8_t kWideStrikes = 3;   // long unanswered, short answered: this often in a row
  static constexpr uint8_t kRefusedReads = 3;  // a refresh the supply refuses this often is given up

  // `tag` names the writer (the firmware: an instrument-interface client), so a failure can be
  // reported to it alone; it comes back in the write's PollTx. A coalesced write takes the newest tag.
  QueueResult queue_write(uint16_t start, const uint16_t* values, size_t count, uint32_t tag = 0);
  QueueResult queue_write(uint16_t reg, uint16_t value) { return queue_write(reg, &value, 1); }
  // The writes of one request, all or none: a request must never change the supply in part. Every
  // write is checked first (refused: none is queued), then the slots they need, counted exactly
  // as queue_write() would take them (a write to the same registers as the one queued before it
  // coalesces and needs none); more than free_slots() is full, and none is queued. Otherwise all
  // are queued in order: queued, or coalesced when every one of them coalesced.
  QueueResult queue_writes(const WriteSpan* writes, size_t n, uint32_t tag = 0);
  // STOP: output off ahead of everything else. Drops every queued write (they belong to what
  // STOP aborts). Works in every state.
  void request_stop();
  bool stop_pending() const { return stop_pending_; }

  // Local mode on: no traffic, queued writes are dropped. Off: reads everything fresh.
  void set_local(bool on, int64_t now_ms);
  bool local() const { return local_; }
  // Read every slow group (and the identity) again soon, one per cycle, ahead of the rotation.
  void refresh_all();
  // Read one group again soon, ahead of the rotation (e.g. the battery group for a charge
  // pre-check that needs a fresh battery voltage).
  void refresh(GroupId group);
  // Battery fast mode: while a charge runs, the battery group is read once per
  // config.battery_fast_ms (at least once per status read when the back-off makes the status
  // slower), on its own timer, instead of once per rotation. Needs the identity and a live
  // link (no extra reads into a dead bus). STOP and writes keep their priority.
  void set_battery_fast(bool on, int64_t now_ms);
  bool battery_fast() const { return battery_fast_; }
  // The battery period in force in fast mode: max(battery_fast_ms, status period).
  int64_t battery_period_ms() const;
  // Drops every queued write (a pending STOP stays). For when a write failed: later writes were
  // checked on the assumption that it would apply (e.g. lower I, then raise V), so they must not
  // go out on their own. A write in flight is not put back after a failure.
  void cancel_writes();
  // The writers' tags of the queued writes that a cancel or a STOP dropped since the last call,
  // each once (0, "no tag", is never listed): those writes never reached the supply, so their
  // writers must hear of it like a failed write. Copies at most `max` into out; returns how many.
  size_t take_dropped_tags(uint32_t* out, size_t max);
  // How many queued writes a cancel, a STOP or Local mode dropped since the start, tagged or not.
  uint32_t dropped_writes() const { return dropped_writes_; }

  // The next transaction, or kind none when nothing is due yet.
  PollTx next(int64_t now_ms);
  // The latest time at which next() has something to do (now_ms when it has something now;
  // INT64_MAX in Local mode without a STOP). A new write or STOP makes it "now".
  int64_t next_due_ms(int64_t now_ms) const;
  // Reports how the transaction from next() ended. Call it exactly once per transaction.
  TxOutcome on_result(const PollTx& tx, modbus::Result result, int64_t now_ms);

  LinkState link(int64_t now_ms) const;
  std::optional<int64_t> last_answer_ms() const;
  bool identity_known() const { return identity_ok_; }

  size_t pending_writes() const { return size_; }
  bool write_in_flight() const { return in_flight_; }
  // A write that touches one of the registers first..last is queued or on the wire.
  bool write_waiting(uint16_t first, uint16_t last) const;
  // Room for new writes: the queue size minus queued writes and a write on the wire (whose slot
  // stays reserved for a retry).
  size_t free_slots() const { return kWriteQueueSize - size_ - (in_flight_ ? 1u : 0u); }
  uint8_t backoff() const { return backoff_; }
  // Wide reads are answered and no error slowed the rate down: a program may write more often.
  bool fast_bus() const { return wide() && backoff_ == 0; }
  int64_t status_period_ms() const;  // with the back-off
  float effective_status_hz() const { return 1000.0f / static_cast<float>(status_period_ms()); }

 private:
  struct Entry {
    uint16_t start = 0;
    uint16_t count = 0;
    std::array<uint16_t, kMaxWriteRegs> values{};
    uint8_t attempts = 0;
    uint32_t tag = 0;
  };

  Entry& at(size_t k) { return queue_[(head_ + k) % kWriteQueueSize]; }
  void clear_queue();
  void note_dropped(uint32_t tag);
  PollTx read_tx(GroupId g) const;
  GroupId pick_slow(bool timed);
  bool push_front(const Entry& e);

  std::array<uint32_t, kWriteQueueSize> dropped_tags_{};
  size_t dropped_count_ = 0;
  uint32_t dropped_writes_ = 0;
  SchedulerConfig config_;
  const Model* model_ = nullptr;
  float status_hz_;

  std::array<Entry, kWriteQueueSize> queue_{};
  size_t head_ = 0;
  size_t size_ = 0;
  uint32_t seq_ = 0;
  uint32_t generation_ = 0;  // bumped when STOP or Local drop the queue
  bool in_flight_ = false;
  Entry in_flight_entry_{};
  uint32_t in_flight_seq_ = 0;
  uint32_t in_flight_generation_ = 0;
  uint8_t writes_in_a_row_ = 0;

  bool stop_pending_ = false;
  bool local_ = false;

  bool status_started_ = false;
  int64_t next_status_ms_ = 0;
  bool slow_allowed_ = false;
  uint32_t due_mask_ = 0;  // bit per GroupId: read again soon
  size_t rotation_pos_ = 0;
  uint32_t rotations_ = 0;
  bool identity_ok_ = false;
  bool battery_fast_ = false;
  bool last_read_status_ = false;  // the last read was the status block (saturated-bus fairness)
  int64_t next_battery_ms_ = 0;

  bool wide_failed_ = false;   // the supply does not answer the long request: short ones from now on
  bool try_narrow_ = false;    // the last wide read got no answer: the next one is short, to compare
  uint8_t wide_strikes_ = 0;
  int64_t next_slow_ms_ = 0;
  bool asked_turn_ = false;    // wide: the last timed turn went to a group refresh() asked for
  uint32_t retry_mask_ = 0;    // wide: rotation reads that got no answer, asked for once more
  std::array<uint8_t, kGroupCount> refused_{};  // exceptions in a row, per group

  bool wide_slow_due(int64_t now_ms) const;
  void reset_wide();
  bool battery_due(int64_t now_ms) const;
  PollTx battery_tx(int64_t now_ms);

  uint8_t backoff_ = 0;
  uint16_t ok_streak_ = 0;

  bool ever_answered_ = false;
  int64_t last_answer_ms_ = 0;
  bool remote_since_set_ = false;
  int64_t remote_since_ms_ = 0;
};

}  // namespace rdc
