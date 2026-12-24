#include "poll_scheduler.h"

#include <algorithm>
#include <cstdint>
#include <limits>

namespace rdc {

using modbus::Result;

namespace {

// The slow rotation. Identity is added every config.identity_every rotations; calibration
// only through refresh_all() (it never changes by itself).
constexpr GroupId kRotation[] = {GroupId::temperature, GroupId::battery, GroupId::clock,
                                 GroupId::settings, GroupId::presets};
constexpr size_t kRotationLength = sizeof(kRotation) / sizeof(kRotation[0]);

// These come with every wide status read.
constexpr bool in_wide(GroupId g) { return g == GroupId::temperature || g == GroupId::battery; }

// Order in which groups marked by refresh_all() are read.
constexpr GroupId kRefreshOrder[] = {GroupId::identity, GroupId::settings, GroupId::presets,
                                     GroupId::temperature, GroupId::battery, GroupId::clock,
                                     GroupId::calibration};

constexpr uint32_t bit(GroupId g) { return 1u << static_cast<unsigned>(g); }

constexpr uint32_t kAllSlow = bit(GroupId::identity) | bit(GroupId::temperature) |
                              bit(GroupId::battery) | bit(GroupId::clock) |
                              bit(GroupId::calibration) | bit(GroupId::settings) |
                              bit(GroupId::presets);

}  // namespace

const char* link_state_name(LinkState s) {
  switch (s) {
    case LinkState::none: return "none";
    case LinkState::ok: return "ok";
    case LinkState::stale: return "stale";
    case LinkState::lost: return "lost";
    case LinkState::local: return "local";
  }
  return "none";
}

PollScheduler::PollScheduler(const SchedulerConfig& config)
    : config_(config), status_hz_(config.status_hz) {
  set_status_hz(config.status_hz);
  due_mask_ = kAllSlow;  // after start, read everything once
}

void PollScheduler::set_status_hz(float hz) {
  if (!(hz >= 0.1f)) hz = 0.1f;  // also catches NaN
  if (hz > 50.0f) hz = 50.0f;
  status_hz_ = hz;
}

int64_t PollScheduler::status_period_ms() const {
  const int64_t base = static_cast<int64_t>(1000.0f / status_hz_ + 0.5f);
  return std::max<int64_t>(1, base) << backoff_;
}

// ------------------------------------------------------------------------------------------
// Writes and STOP
// ------------------------------------------------------------------------------------------

QueueResult PollScheduler::queue_write(uint16_t start, const uint16_t* values, size_t count, uint32_t tag) {
  if (values == nullptr || count == 0 || count > kMaxWriteRegs) return QueueResult::refused;
  if (touches_never_write(start, count)) return QueueResult::refused;
  if (local_) return QueueResult::refused;
  if (size_ > 0) {
    Entry& tail = at(size_ - 1);
    if (tail.start == start && tail.count == count) {
      for (size_t k = 0; k < count; ++k) tail.values[k] = values[k];
      tail.attempts = 0;
      tail.tag = tag;  // the newest writer's values go out: its failure, if it fails
      return QueueResult::coalesced;
    }
  }
  // A write on the wire has left the queue but may need its slot back for a retry: count it, so
  // new writes can never fill the queue and push a retry out.
  if (size_ + (in_flight_ ? 1u : 0u) >= kWriteQueueSize) return QueueResult::full;
  Entry& e = at(size_);
  e.start = start;
  e.count = static_cast<uint16_t>(count);
  e.tag = tag;
  for (size_t k = 0; k < count; ++k) e.values[k] = values[k];
  e.attempts = 0;
  ++size_;
  return QueueResult::queued;
}

QueueResult PollScheduler::queue_writes(const WriteSpan* writes, size_t n, uint32_t tag) {
  if (writes == nullptr || n == 0) return QueueResult::refused;
  if (local_) return QueueResult::refused;
  size_t needed = 0;
  // The newest queued write, as queue_write() sees it after each write of the group.
  bool have_tail = size_ > 0;
  uint16_t tail_start = have_tail ? at(size_ - 1).start : 0;
  size_t tail_count = have_tail ? at(size_ - 1).count : 0;
  for (size_t k = 0; k < n; ++k) {
    const WriteSpan& w = writes[k];
    if (w.values == nullptr || w.count == 0 || w.count > kMaxWriteRegs) return QueueResult::refused;
    if (touches_never_write(w.start, w.count)) return QueueResult::refused;
    if (!(have_tail && tail_start == w.start && tail_count == w.count)) ++needed;
    have_tail = true;
    tail_start = w.start;
    tail_count = w.count;
  }
  if (needed > free_slots()) return QueueResult::full;
  bool all_coalesced = true;
  for (size_t k = 0; k < n; ++k) {
    // Cannot fail now: every write was checked and the slots counted.
    if (queue_write(writes[k].start, writes[k].values, writes[k].count, tag) != QueueResult::coalesced) {
      all_coalesced = false;
    }
  }
  return all_coalesced ? QueueResult::coalesced : QueueResult::queued;
}

void PollScheduler::note_dropped(uint32_t tag) {
  if (tag == 0) return;
  for (size_t k = 0; k < dropped_count_; ++k)
    if (dropped_tags_[k] == tag) return;
  // At most kWriteQueueSize distinct tags can be dropped before they are taken (each dropped write
  // was a queued entry); a full list keeps the first ones rather than overwrite.
  if (dropped_count_ < dropped_tags_.size()) dropped_tags_[dropped_count_++] = tag;
}

size_t PollScheduler::take_dropped_tags(uint32_t* out, size_t max) {
  size_t n = 0;
  for (size_t k = 0; k < dropped_count_ && n < max; ++k) out[n++] = dropped_tags_[k];
  dropped_count_ = 0;
  return n;
}

void PollScheduler::clear_queue() {
  // The writes dropped here never reach the supply: remember whose they were.
  for (size_t k = 0; k < size_; ++k) note_dropped(at(k).tag);
  dropped_writes_ += static_cast<uint32_t>(size_);
  head_ = 0;
  size_ = 0;
  ++generation_;  // a write in flight is not put back after a failure
}

bool PollScheduler::push_front(const Entry& e) {
  if (size_ >= kWriteQueueSize) return false;  // cannot happen: its slot stays reserved
  head_ = (head_ + kWriteQueueSize - 1) % kWriteQueueSize;
  queue_[head_] = e;
  ++size_;
  return true;
}

void PollScheduler::cancel_writes() { clear_queue(); }

bool PollScheduler::write_waiting(uint16_t first, uint16_t last) const {
  const auto touches = [&](const Entry& e) { return e.start <= last && e.start + e.count > first; };
  if (in_flight_ && touches(in_flight_entry_)) return true;
  for (size_t k = 0; k < size_; ++k)
    if (touches(queue_[(head_ + k) % kWriteQueueSize])) return true;
  return false;
}

void PollScheduler::request_stop() {
  stop_pending_ = true;
  clear_queue();
}

void PollScheduler::set_local(bool on, int64_t now_ms) {
  if (on == local_) return;
  local_ = on;
  if (on) {
    clear_queue();
    return;
  }
  // Back to Remote: the front panel may have changed anything, so read everything fresh, and
  // give the supply a full stale period before the link counts as stale again.
  remote_since_set_ = true;
  remote_since_ms_ = now_ms;
  next_status_ms_ = now_ms;
  refresh_all();
}

void PollScheduler::refresh_all() {
  due_mask_ |= kAllSlow;
  retry_mask_ = 0;
  refused_.fill(0);
}

void PollScheduler::refresh(GroupId g) {
  due_mask_ |= bit(g);
  retry_mask_ &= ~bit(g);  // asked for: read until it is answered
}

void PollScheduler::set_battery_fast(bool on, int64_t now_ms) {
  if (on == battery_fast_) return;
  battery_fast_ = on;
  next_battery_ms_ = now_ms;  // read it at once when switched on
}

int64_t PollScheduler::battery_period_ms() const {
  return std::max<int64_t>(std::max<int64_t>(1, config_.battery_fast_ms), status_period_ms());
}

bool PollScheduler::battery_due(int64_t now_ms) const {
  return battery_fast_ && !wide() && identity_ok_ && now_ms >= next_battery_ms_ && link(now_ms) == LinkState::ok;
}

// A slow group is due in wide mode: its time has come, or refresh() asked for one. Not on a bus with
// errors (back-off) unless its time has come, and never into a dead link.
bool PollScheduler::wide_slow_due(int64_t now_ms) const {
  if (!wide() || !identity_ok_ || link(now_ms) != LinkState::ok) return false;
  const uint32_t asked = due_mask_ & ~(bit(GroupId::temperature) | bit(GroupId::battery));  // these come with the status
  return now_ms >= next_slow_ms_ || (asked != 0 && backoff_ == 0);
}

void PollScheduler::reset_wide() {
  if (wide_failed_) set_status_hz(config_.status_hz);
  wide_failed_ = false;
  try_narrow_ = false;
  wide_strikes_ = 0;
}

PollTx PollScheduler::battery_tx(int64_t now_ms) {
  const int64_t period = battery_period_ms();
  next_battery_ms_ += period;  // keep the rhythm, but do not try to catch up
  if (next_battery_ms_ <= now_ms) next_battery_ms_ = now_ms + period;
  return read_tx(GroupId::battery);
}

// ------------------------------------------------------------------------------------------
// Choosing the next transaction
// ------------------------------------------------------------------------------------------

PollTx PollScheduler::read_tx(GroupId g) const {
  const Group grp = group(g, model_);
  PollTx tx;
  tx.kind = PollKind::read;
  tx.group = g;
  tx.start = grp.start;
  tx.count = grp.count;
  if (g == GroupId::status && wide() && !try_narrow_) {
    tx.start = kWideStart;
    tx.count = kWideCount;
  }
  return tx;
}

GroupId PollScheduler::pick_slow(bool timed) {
  // Wide: the timed turns belong to the rotation, so groups asked for again and again (the presets
  // after each OVP write, one that never answers) cannot keep the others from being read. Groups
  // asked for have the turns between; on a bus with errors there are none, so they get every other
  // timed one.
  const bool rotation_turn = wide() && timed && (backoff_ == 0 || asked_turn_);
  if (!rotation_turn) {
    for (GroupId g : kRefreshOrder) {
      if ((due_mask_ & bit(g)) && !(wide() && in_wide(g))) {
        if (timed) asked_turn_ = true;
        return g;  // its bit is cleared when the read succeeds
      }
    }
  }
  asked_turn_ = false;
  for (;;) {
    const GroupId g = kRotation[rotation_pos_];
    rotation_pos_ = (rotation_pos_ + 1) % kRotationLength;
    if (rotation_pos_ == 0) {
      ++rotations_;
      if (config_.identity_every > 0 && rotations_ % config_.identity_every == 0)
        due_mask_ |= bit(GroupId::identity);
    }
    if (wide() && in_wide(g)) continue;
    // In fast mode the battery group has its own timer: its rotation slot goes to the next group.
    if (!(battery_fast_ && g == GroupId::battery)) return g;
  }
}

PollTx PollScheduler::next(int64_t now_ms) {
  if (stop_pending_) {
    if (local_) set_local(false, now_ms);  // a STOP ends Local mode
    PollTx tx;
    tx.kind = PollKind::stop;
    tx.start = reg::kOutput;
    tx.count = 1;
    tx.values[0] = 0;
    return tx;
  }
  if (local_) return PollTx();

  const bool status_due = !status_started_ || now_ms >= next_status_ms_;
  const bool battery_now = battery_due(now_ms);

  if (size_ > 0 && !((status_due || battery_now) && writes_in_a_row_ >= config_.writes_before_status)) {
    in_flight_entry_ = at(0);
    head_ = (head_ + 1) % kWriteQueueSize;
    --size_;
    in_flight_ = true;
    in_flight_seq_ = ++seq_;
    in_flight_generation_ = generation_;
    ++writes_in_a_row_;
    PollTx tx;
    tx.kind = PollKind::write;
    tx.start = in_flight_entry_.start;
    tx.count = in_flight_entry_.count;
    tx.values = in_flight_entry_.values;
    tx.seq = in_flight_seq_;
    tx.tag = in_flight_entry_.tag;
    return tx;
  }

  // A saturated but healthy bus (status reads that take longer than their period, no errors) is
  // always status-due. A due battery read then goes first once after each status read, so it is
  // never starved; it is due at most once per battery period, so the status reads keep nearly
  // all of the bus. A bus with errors (back-off) gets no extra traffic.
  if (battery_now && status_due && last_read_status_ && backoff_ == 0) {
    writes_in_a_row_ = 0;
    last_read_status_ = false;
    return battery_tx(now_ms);
  }

  // Wide: the bus is always status-due (the supply answers more slowly than asked), so a slow group
  // takes its turn after a status read, never two in a row.
  if (wide_slow_due(now_ms) && (!status_due || last_read_status_)) {
    writes_in_a_row_ = 0;
    last_read_status_ = false;
    // A read that refresh() asked for comes on top: it does not use up the rotation's time.
    const bool timed = now_ms >= next_slow_ms_;
    if (timed) next_slow_ms_ = now_ms + config_.slow_ms;
    return read_tx(pick_slow(timed));
  }

  if (status_due) {
    writes_in_a_row_ = 0;
    last_read_status_ = true;
    const int64_t period = status_period_ms();
    if (!status_started_) {
      status_started_ = true;
      next_status_ms_ = now_ms + period;
    } else {
      next_status_ms_ += period;  // keep the rhythm, but do not try to catch up
      if (next_status_ms_ <= now_ms) next_status_ms_ = now_ms + period;
    }
    slow_allowed_ = true;
    // Without the model the status block cannot be decoded: read the identity instead.
    return read_tx(identity_ok_ ? GroupId::status : GroupId::identity);
  }

  if (battery_now) {
    writes_in_a_row_ = 0;
    last_read_status_ = false;
    return battery_tx(now_ms);
  }

  if (!wide() && slow_allowed_ && link(now_ms) == LinkState::ok) {
    slow_allowed_ = false;
    return read_tx(pick_slow(false));
  }
  return PollTx();
}

int64_t PollScheduler::next_due_ms(int64_t now_ms) const {
  if (stop_pending_) return now_ms;
  if (local_) return std::numeric_limits<int64_t>::max();
  if (size_ > 0 || !status_started_) return now_ms;
  int64_t due = next_status_ms_;
  if (wide()) {
    if (wide_slow_due(now_ms)) return now_ms;
    if (identity_ok_ && link(now_ms) == LinkState::ok) due = std::min(due, next_slow_ms_);
    return std::max(now_ms, due);
  }
  if (slow_allowed_ && link(now_ms) == LinkState::ok) return now_ms;
  if (battery_fast_ && identity_ok_ && link(now_ms) == LinkState::ok) due = std::min(due, next_battery_ms_);
  return std::max(now_ms, due);
}

// ------------------------------------------------------------------------------------------
// Results
// ------------------------------------------------------------------------------------------

TxOutcome PollScheduler::on_result(const PollTx& tx, Result result, int64_t now_ms) {
  const bool answered = result == Result::ok || result == Result::exception;
  const bool bus_error = result == Result::timeout || result == Result::crc || result == Result::frame;

  if (answered) {
    // Back after a lost link: the supply may have restarted or been swapped. Read the identity
    // and everything else again.
    if (ever_answered_ && link(now_ms) == LinkState::lost) {
      identity_ok_ = false;
      reset_wide();  // perhaps another supply
      refresh_all();
    }
    ever_answered_ = true;
    last_answer_ms_ = now_ms;
  }

  if (bus_error) {
    if (backoff_ < config_.max_backoff) ++backoff_;
    ok_streak_ = 0;
  } else if (result == Result::ok) {
    if (++ok_streak_ >= config_.ok_to_recover && backoff_ > 0) {
      --backoff_;
      ok_streak_ = 0;
    }
  }

  // Does the supply answer the long request? Only a short one that is answered right after an
  // unanswered long one says no: a pulled cable or a disturbed line fails both.
  if (tx.kind == PollKind::read && tx.group == GroupId::status && wide()) {
    if (tx.count == kWideCount) {
      if (result == Result::ok) {
        wide_strikes_ = 0;
      } else if (result == Result::exception) {
        wide_failed_ = true;
      } else {
        try_narrow_ = true;
      }
    } else if (try_narrow_) {
      try_narrow_ = false;
      if (result == Result::ok && ++wide_strikes_ >= kWideStrikes) wide_failed_ = true;
    }
    if (wide_failed_) {
      try_narrow_ = false;
      backoff_ = 0;  // the missing answers were to the long request only
      ok_streak_ = 0;
      set_status_hz(config_.narrow_hz);
      refresh_all();
    }
  }

  switch (tx.kind) {
    case PollKind::none:
      return TxOutcome::done;

    case PollKind::stop:
      if (result == Result::ok) {
        stop_pending_ = false;
        return TxOutcome::done;
      }
      return TxOutcome::retry;  // STOP is sent until the supply confirms it

    case PollKind::write: {
      const bool ours = in_flight_ && tx.seq == in_flight_seq_;
      const bool still_wanted = ours && in_flight_generation_ == generation_;
      if (ours) in_flight_ = false;
      if (result == Result::ok) return TxOutcome::done;
      if (bus_error && still_wanted) {
        Entry e = in_flight_entry_;
        // A retry that cannot be queued counts as failed, so the caller cancels what depends on it.
        if (++e.attempts < config_.write_attempts && push_front(e)) {
          return TxOutcome::retry;
        }
      }
      return TxOutcome::failed;  // refused by the device, dropped by STOP/Local, or too many tries
    }

    case PollKind::read:
      if (result != Result::ok) {
        const uint32_t b = bit(tx.group);
        uint8_t& refused = refused_[static_cast<size_t>(tx.group)];
        if (result == Result::exception && (kAllSlow & b)) {
          // The supply does not have it: do not ask for it at every turn.
          if (refused < kRefusedReads) ++refused;
          if (refused >= kRefusedReads) due_mask_ &= ~b;
        } else if (bus_error && wide() && (kAllSlow & b)) {
          // A rotation read that got lost is repeated once, not a whole rotation later.
          if (retry_mask_ & b) {
            retry_mask_ &= ~b;
            due_mask_ &= ~b;
          } else if (!(due_mask_ & b)) {
            retry_mask_ |= b;
            due_mask_ |= b;
            next_slow_ms_ = now_ms;
            asked_turn_ = false;
          }
        }
        return TxOutcome::failed;
      }
      refused_[static_cast<size_t>(tx.group)] = 0;
      retry_mask_ &= ~bit(tx.group);
      due_mask_ &= ~bit(tx.group);
      for (GroupId g : {GroupId::temperature, GroupId::battery})
        if (tx.covers(group(g, model_))) due_mask_ &= ~bit(g);
      if (tx.group == GroupId::identity && !identity_ok_) {
        identity_ok_ = true;
        next_status_ms_ = now_ms;  // the model is known now: read the status at once
      }
      return TxOutcome::done;
  }
  return TxOutcome::done;
}

LinkState PollScheduler::link(int64_t now_ms) const {
  if (local_) return LinkState::local;
  if (!ever_answered_) return LinkState::none;
  int64_t ref = last_answer_ms_;
  if (remote_since_set_ && remote_since_ms_ > ref) ref = remote_since_ms_;
  const int64_t age = now_ms - ref;
  if (age > config_.lost_after_ms) return LinkState::lost;
  if (age > config_.stale_after_ms) return LinkState::stale;
  return LinkState::ok;
}

std::optional<int64_t> PollScheduler::last_answer_ms() const {
  if (!ever_answered_) return std::nullopt;
  return last_answer_ms_;
}

}  // namespace rdc
