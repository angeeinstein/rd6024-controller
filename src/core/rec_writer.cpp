#include "rec_writer.h"

#include <cmath>
#include <cstring>
#include <limits>

#include "lfs_layout.h"

namespace rdc {
namespace rec {

namespace {
const float kNaN = std::numeric_limits<float>::quiet_NaN();
constexpr uint32_t kMaxCount = 0xFFFF;  // the record's u16
}  // namespace

RecWriter::RecWriter(uint8_t* buffer, size_t capacity) : buf_(buffer), cap_(buffer ? capacity : 0) {}

bool RecWriter::begin(const Config& cfg) {
  started_ = false;
  if (buf_ == nullptr || cap_ < kMinWriterBuffer) return false;
  if (cfg.kind != Kind::readings && cfg.kind != Kind::steps) return false;
  if (cfg.kind == Kind::steps && cfg.step_ms == 0) return false;
  if (cfg.channels == nullptr || cfg.channel_count == 0 || cfg.channel_count > kMaxChannels) return false;
  for (size_t c = 0; c < cfg.channel_count; ++c)
    if (cfg.channels[c] >= kChannelCount) return false;
  cfg_ = cfg;
  n_ = cfg.channel_count;
  for (size_t c = 0; c < n_; ++c) channels_[c] = cfg.channels[c];
  cfg_.channels = channels_;
  rec_size_ = record_size(cfg.kind, n_);
  len_ = 0;
  closing_ = false;
  next_ = 0;
  cur_ = 0;
  cur_open_ = true;
  end_ = 0;
  reset_step();
  last_t_rel_ = -1;
  last_t_ms_ = cfg.start_boot_ms;
  first_pending_ms_ = cfg.start_boot_ms;
  records_ = 0;
  gap_records_ = 0;
  gap_runs_ = 0;
  gap_ms_ = 0;
  last_gap_ = false;
  dropped_old_ = 0;
  not_a_read_ = 0;
  started_ = true;
  return true;
}

bool RecWriter::begin_next_part(int64_t start_boot_ms) {
  if (!started_ || !closed() || len_ != 0) return false;
  Config cfg = cfg_;
  cfg.start_boot_ms = start_boot_ms;
  return begin(cfg);  // cfg.channels points to channels_, which begin copies onto itself
}

PartHeader RecWriter::next_part_header(const PartHeader& h, int64_t start_boot_ms) {
  PartHeader n = h;
  n.part = h.part + 1;
  if (h.start_unix_ms != 0) n.start_unix_ms = h.start_unix_ms + (start_boot_ms - h.start_boot_ms);
  n.start_boot_ms = start_boot_ms;
  return n;
}

void RecWriter::reset_step() {
  count_ = 0;
  for (size_t c = 0; c < kMaxChannels; ++c) {
    min_[c] = kNaN;
    max_[c] = kNaN;
    sum_[c] = 0.0;
    n_vals_[c] = 0;
  }
  open_since_ms_ = -1;
}

void RecWriter::mark_pending(int64_t since_ms) {
  // The oldest of what is pending sets the age (bytes left after a cut write may look younger).
  if (len_ == 0 || since_ms < first_pending_ms_) first_pending_ms_ = since_ms;
}

void RecWriter::emit_gap() {
  StepRecord r;  // count 0: encoded as NaN
  mark_pending(last_t_ms_);
  len_ += encode_step(r, n_, buf_ + len_);
  ++next_;
  ++records_;
  ++gap_records_;
  note_step(true);
}

void RecWriter::note_step(bool gap) {
  // As scan_part: a gap is a run of gap records; its time is the records' steps.
  if (gap) {
    if (!last_gap_) ++gap_runs_;
    gap_ms_ += cfg_.step_ms;
  }
  last_gap_ = gap;
}

void RecWriter::fill_step(StepRecord& r) const {
  r.count = static_cast<uint16_t>(count_);
  for (size_t c = 0; c < n_; ++c) {
    if (n_vals_[c] == 0) {
      r.v[c] = StepValue{kNaN, kNaN, kNaN};
    } else {
      r.v[c] = StepValue{min_[c], max_[c], static_cast<float>(sum_[c] / static_cast<double>(n_vals_[c]))};
    }
  }
}

void RecWriter::emit_current() {
  StepRecord r;
  fill_step(r);
  // Its age: the oldest of its readings not on the flash yet. All of them are when a provisional
  // record holds them (none came since): then from now, as a gap record.
  mark_pending(open_since_ms_ >= 0 ? open_since_ms_ : last_t_ms_);
  len_ += encode_step(r, n_, buf_ + len_);
  if (r.count == 0) ++gap_records_;
  note_step(r.count == 0);
  ++records_;
  next_ = cur_ + 1;
  cur_open_ = false;
}

void RecWriter::fold(int64_t t_ms, const float* values, const bool* fresh) {
  if (open_since_ms_ < 0) open_since_ms_ = t_ms;
  if (count_ < kMaxCount) ++count_;
  for (size_t c = 0; c < n_; ++c) {
    const uint8_t idx = channels_[c];
    const float v = values[idx];
    if (!fresh[idx] || !std::isfinite(v)) continue;
    if (n_vals_[c] == 0 || v < min_[c]) min_[c] = v;
    if (n_vals_[c] == 0 || v > max_[c]) max_[c] = v;
    sum_[c] += static_cast<double>(v);
    ++n_vals_[c];
  }
}

AddResult RecWriter::add(int64_t t_ms, const float* values, const bool* fresh) {
  if (!started_ || closing_) return AddResult::closed;
  if (values == nullptr || fresh == nullptr) return AddResult::not_a_read;
  bool any = false;
  for (size_t c = 0; c < kChannelCount; ++c) any = any || fresh[c];
  const int64_t rel = t_ms - cfg_.start_boot_ms;

  if (cfg_.kind == Kind::readings) {
    if (rel < 0 || rel < last_t_rel_) {
      ++dropped_old_;
      return AddResult::dropped_old;
    }
    if (!any) {
      ++not_a_read_;
      return AddResult::not_a_read;
    }
    if (rel > kMaxReadingsPartMs) return AddResult::part_full;
    if (!room()) return AddResult::busy;
    float v[kMaxChannels];
    for (size_t c = 0; c < n_; ++c) {
      const uint8_t idx = channels_[c];
      v[c] = fresh[idx] && std::isfinite(values[idx]) ? values[idx] : kNaN;
    }
    if (t_ms > last_t_ms_) last_t_ms_ = t_ms;
    mark_pending(t_ms);
    len_ += encode_reading(static_cast<uint32_t>(rel), v, n_, buf_ + len_);
    ++records_;
    // As scan_part: a hole of more than kReadingsGapMs from the last reading (or the part's start)
    // is a gap of the hole less one nominal read.
    const int64_t hole = rel - (last_t_rel_ < 0 ? 0 : last_t_rel_);
    if (hole > kReadingsGapMs) {
      ++gap_runs_;
      gap_ms_ += hole - kNominalReadMs;
    }
    last_t_rel_ = rel;
    return AddResult::ok;
  }

  if (rel < 0) {
    ++dropped_old_;
    return AddResult::dropped_old;
  }
  const uint64_t s = static_cast<uint64_t>(rel) / cfg_.step_ms;
  if (s < cur_) {
    ++dropped_old_;
    return AddResult::dropped_old;
  }
  if (t_ms > last_t_ms_) last_t_ms_ = t_ms;
  if (s > cur_) {
    pump();
    if (next_ < cur_ || !room()) return AddResult::busy;
    emit_current();
    cur_ = s;
    cur_open_ = true;
    reset_step();
    pump();
  }
  if (!any) {
    ++not_a_read_;
    return AddResult::not_a_read;
  }
  fold(t_ms, values, fresh);
  return AddResult::ok;
}

void RecWriter::pump() {
  if (!started_ || cfg_.kind != Kind::steps) return;
  while (next_ < cur_ && room()) emit_gap();
  if (!closing_) return;
  if (cur_open_ && next_ == cur_ && room()) emit_current();
  while (!cur_open_ && next_ < end_ && room()) emit_gap();
}

FlushChunk RecWriter::flush(bool end_part, int64_t end_ms) {
  if (end_part && started_ && !closing_) {
    closing_ = true;
    if (cfg_.kind == Kind::steps) {
      // The last step to emit is the one that begins before end_ms (or the open one).
      const int64_t rel = end_ms - cfg_.start_boot_ms;
      const uint64_t last = rel > 0 ? static_cast<uint64_t>(rel - 1) / cfg_.step_ms : 0;
      end_ = (last > cur_ ? last : cur_) + 1;
    }
  }
  pump();
  FlushChunk f;
  f.data = buf_;
  f.size = len_;
  f.done = !closing_ || closed();
  return f;
}

void RecWriter::consume(size_t n) {
  if (n > len_) n = len_;
  if (n == 0) return;
  // A write cut at a block boundary leaves the newest bytes pending. Their age for the 30 s rule:
  // the share of the time since the first pending byte that the written part took (the bytes
  // came at about one rate). Keeping the old start would make the rest look 30 s old early, and
  // the 30 s write would then end in the middle of a block.
  if (n < len_ && last_t_ms_ > first_pending_ms_) {
    first_pending_ms_ += static_cast<int64_t>(static_cast<double>(last_t_ms_ - first_pending_ms_) *
                                              static_cast<double>(n) / static_cast<double>(len_));
  }
  std::memmove(buf_, buf_ + n, len_ - n);
  len_ -= n;
  pump();
}

bool RecWriter::closed() const {
  if (!closing_) return false;
  if (cfg_.kind == Kind::readings) return true;
  return !cur_open_ && next_ >= end_;
}

uint64_t RecWriter::owed_gaps() const {
  if (!started_ || cfg_.kind != Kind::steps) return 0;
  uint64_t owed = next_ < cur_ ? cur_ - next_ : 0;
  if (closing_ && end_ > cur_ + 1) owed += end_ - (next_ > cur_ + 1 ? next_ : cur_ + 1);
  return owed;
}

bool RecWriter::should_flush(int64_t now_ms) const {
  if (!started_) return false;
  if (len_ >= kFlushBytes) return true;
  if (owed_gaps() > 0) return true;
  return len_ > 0 && now_ms - first_pending_ms_ >= kFlushIntervalMs;
}

bool RecWriter::can_provisional() const {
  // An open step with readings not on the flash, nothing owed before it, and room after the
  // pending bytes for its record.
  return started_ && cfg_.kind == Kind::steps && !closing_ && cur_open_ && next_ >= cur_ && open_since_ms_ >= 0 &&
         room();
}

bool RecWriter::provisional_due(int64_t now_ms) const {
  return can_provisional() && now_ms - open_since_ms_ >= kFlushIntervalMs;
}

FlushChunk RecWriter::provisional() {
  FlushChunk f;
  f.data = buf_;
  f.done = false;
  if (!can_provisional()) return f;
  StepRecord r;
  fill_step(r);
  f.size = len_ + encode_step(r, n_, buf_ + len_);
  return f;
}

void RecWriter::consume_provisional() {
  consume(len_);
  open_since_ms_ = -1;  // the next reading starts the age again
}

size_t RecWriter::block_aligned(uint64_t file_size) const {
  // LittleFS's blocks hold 4,096 bytes less their skip-list pointers (lfs_layout.h): cut at the
  // last real block boundary the pending bytes reach.
  const uint64_t end = file_size + len_;
  uint64_t cut = lfs::next_block_start(file_size + 1, static_cast<uint32_t>(kFlushBytes));
  if (cut > end) return len_;
  for (;;) {
    const uint64_t next = lfs::next_block_start(cut + 1, static_cast<uint32_t>(kFlushBytes));
    if (next > end) break;
    cut = next;
  }
  return static_cast<size_t>(cut - file_size);
}

int64_t RecWriter::length_ms() const {
  if (!started_) return 0;
  if (cfg_.kind == Kind::readings) return last_t_rel_ < 0 ? 0 : last_t_rel_;
  if (closing_) return static_cast<int64_t>(end_) * cfg_.step_ms;
  if (cur_ == 0 && count_ == 0) return 0;
  return static_cast<int64_t>(cur_ + 1) * cfg_.step_ms;
}

}  // namespace rec
}  // namespace rdc
