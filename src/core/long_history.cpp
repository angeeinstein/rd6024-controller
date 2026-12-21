#include "long_history.h"

#include <cmath>
#include <cstring>
#include <limits>

namespace rdc {
namespace rec {

namespace {

const float kNaN = std::numeric_limits<float>::quiet_NaN();

int64_t floor_div(int64_t a, int64_t b) {
  int64_t q = a / b;
  if ((a % b != 0) && ((a < 0) != (b < 0))) --q;
  return q;
}
int64_t ceil_div(int64_t a, int64_t b) { return -floor_div(-a, b); }

bool is_min_field(size_t k) { return k == kLVMin || k == kLIMin; }
bool is_max_field(size_t k) { return k == kLVMax || k == kLIMax || k == kLPMax; }

bool usable(const float* values, const bool* fresh, size_t c) { return fresh[c] && std::isfinite(values[c]); }

float mean_or_nan(double sum, uint32_t n) { return n > 0 ? static_cast<float>(sum / n) : kNaN; }

// A clock correction may step a reading's minute back by this much; it is folded into the open
// bucket instead of reopening (and overwriting) an older one.
constexpr int64_t kBackwardFoldMinutes = 2;

}  // namespace

// ---- LongAccum ---------------------------------------------------------------------------------

void LongAccum::clear() {
  count_ = 0;
  for (size_t k = 0; k < kLongFields; ++k) {
    f_[k] = kNaN;
    sum_[k] = 0.0;
    w_[k] = 0.0;
  }
}

void LongAccum::add(const LongRecord& r) {
  if (r.count == 0) return;
  if (count_ == 0) clear();
  count_ += r.count;
  for (size_t k = 0; k < kLongFields; ++k) {
    const float v = r.f[k];
    if (!std::isfinite(v)) continue;
    if (is_min_field(k)) {
      if (!std::isfinite(f_[k]) || v < f_[k]) f_[k] = v;
    } else if (is_max_field(k)) {
      if (!std::isfinite(f_[k]) || v > f_[k]) f_[k] = v;
    } else {
      sum_[k] += static_cast<double>(v) * r.count;
      w_[k] += r.count;
    }
  }
}

LongRecord LongAccum::result(uint32_t unix_minute) const {
  LongRecord r;
  r.unix_minute = unix_minute;
  r.count = static_cast<uint16_t>(count_ > 0xFFFF ? 0xFFFF : count_);
  for (size_t k = 0; k < kLongFields; ++k) {
    if (count_ == 0) {
      r.f[k] = kNaN;
    } else if (is_min_field(k) || is_max_field(k)) {
      r.f[k] = f_[k];
    } else {
      r.f[k] = w_[k] > 0 ? static_cast<float>(sum_[k] / w_[k]) : kNaN;
    }
  }
  return r;
}

// ---- LongHistory -------------------------------------------------------------------------------

LongHistory::LongHistory() { coarse_.clear(); }

void LongHistory::reset_fine(int64_t key) {
  fine_ = Fine{};
  fine_.open = true;
  fine_.key = key;
  fine_.v_min = fine_.v_max = fine_.i_min = fine_.i_max = fine_.p_max = kNaN;
}

void LongHistory::add(int64_t boot_ms, const float* values, const bool* fresh) {
  if (values == nullptr || fresh == nullptr) return;
  const int64_t key = floor_div(clock_set_ ? boot_ms + offset_ms_ : boot_ms, kMinuteMs);
  if (!fine_.open) {
    reset_fine(key);
  } else if (key != fine_.key) {
    const bool small_step_back = key < fine_.key && fine_.key - key <= kBackwardFoldMinutes;
    if (!small_step_back) {
      close_fine();
      reset_fine(key);
    }
  }
  bool any = false;
  for (size_t c = 0; c < kChannelCount; ++c) any = any || fresh[c];
  if (!any) return;  // not a status read: the bucket stays without one
  if (fine_.count < 0xFFFF) ++fine_.count;
  Fine& f = fine_;
  if (usable(values, fresh, kOutV)) {
    const float v = values[kOutV];
    if (f.v_n == 0 || v < f.v_min) f.v_min = v;
    if (f.v_n == 0 || v > f.v_max) f.v_max = v;
    f.v_sum += v;
    ++f.v_n;
  }
  if (usable(values, fresh, kOutI)) {
    const float v = values[kOutI];
    if (f.i_n == 0 || v < f.i_min) f.i_min = v;
    if (f.i_n == 0 || v > f.i_max) f.i_max = v;
    f.i_sum += v;
    ++f.i_n;
  }
  if (usable(values, fresh, kOutP)) {
    const float v = values[kOutP];
    if (f.p_n == 0 || v > f.p_max) f.p_max = v;
    f.p_sum += v;
    ++f.p_n;
  }
  if (usable(values, fresh, kOutOn)) {
    f.on_sum += values[kOutOn] >= 0.5f ? 1.0 : 0.0;
    ++f.on_n;
  }
  if (usable(values, fresh, kTempInt)) {
    f.ti_sum += values[kTempInt];
    ++f.ti_n;
  }
  if (usable(values, fresh, kTempExt)) {
    f.te_sum += values[kTempExt];
    ++f.te_n;
  }
}

LongRecord LongHistory::fine_record() const {
  LongRecord r;
  r.unix_minute = static_cast<uint32_t>(fine_.key < 0 ? 0 : fine_.key);
  r.count = static_cast<uint16_t>(fine_.count);
  const Fine& f = fine_;
  r.f[kLVMin] = f.v_n ? f.v_min : kNaN;
  r.f[kLVMax] = f.v_n ? f.v_max : kNaN;
  r.f[kLVMean] = mean_or_nan(f.v_sum, f.v_n);
  r.f[kLIMin] = f.i_n ? f.i_min : kNaN;
  r.f[kLIMax] = f.i_n ? f.i_max : kNaN;
  r.f[kLIMean] = mean_or_nan(f.i_sum, f.i_n);
  r.f[kLPMean] = mean_or_nan(f.p_sum, f.p_n);
  r.f[kLPMax] = f.p_n ? f.p_max : kNaN;
  r.f[kLOnMean] = mean_or_nan(f.on_sum, f.on_n);
  r.f[kLTempIntMean] = mean_or_nan(f.ti_sum, f.ti_n);
  r.f[kLTempExtMean] = mean_or_nan(f.te_sum, f.te_n);
  if (r.count == 0)
    for (auto& x : r.f) x = kNaN;
  return r;
}

void LongHistory::push(LongTier tier, const LongRecord& r) {
  if (q_len_ == kLongQueue) {  // not drained (the file cannot be written): drop the oldest
    q_head_ = (q_head_ + 1) % kLongQueue;
    --q_len_;
    ++dropped_;
  }
  LongWrite& w = q_[(q_head_ + q_len_) % kLongQueue];
  w.pos = long_pos(tier, r.unix_minute);
  encode_long_record(r, w.bytes.data());
  ++q_len_;
}

void LongHistory::close_fine() {
  if (!fine_.open) return;
  LongRecord r = fine_record();
  fine_.open = false;
  if (!clock_set_) {
    if (hold_len_ == kLongHoldMinutes) {  // older than 60 min: dropped
      hold_head_ = (hold_head_ + 1) % kLongHoldMinutes;
      --hold_len_;
      ++dropped_;
    }
    hold_[(hold_head_ + hold_len_) % kLongHoldMinutes] = r;
    ++hold_len_;
    return;
  }
  const LongRecord merged = fine_with_seed(r);
  if (seed_fine_set_ && seed_fine_.unix_minute <= r.unix_minute) seed_fine_set_ = false;  // used or past
  push(LongTier::fine, merged);
  // A seeded 10-min bucket already holds this minute's part from before the reboot.
  fold_coarse(coarse_seeded(r.unix_minute - r.unix_minute % kLongCoarseMinutes) ? r : merged);
}

LongRecord LongHistory::fine_with_seed(const LongRecord& r) const {
  if (!seed_fine_set_ || seed_fine_.unix_minute != r.unix_minute) return r;
  LongAccum a;
  a.clear();
  a.add(seed_fine_);
  a.add(r);
  return a.result(r.unix_minute);
}

bool LongHistory::coarse_seeded(uint32_t c) const {
  if (coarse_open_ && coarse_key_ == c) return coarse_from_seed_;
  return seed_coarse_set_ && seed_coarse_.unix_minute == c;
}

void LongHistory::fold_coarse(const LongRecord& r) {
  const uint32_t c = r.unix_minute - r.unix_minute % kLongCoarseMinutes;
  if (coarse_open_ && c != coarse_key_) close_coarse();
  if (!coarse_open_) {
    coarse_.clear();
    coarse_key_ = c;
    coarse_open_ = true;
    coarse_from_seed_ = seed_coarse_set_ && seed_coarse_.unix_minute == c;
    if (coarse_from_seed_) coarse_.add(seed_coarse_);
    if (seed_coarse_set_ && seed_coarse_.unix_minute <= c) seed_coarse_set_ = false;  // used or past
  }
  coarse_.add(r);
  // The last minute of the 10 closes the 10-min bucket at once.
  if (r.unix_minute % kLongCoarseMinutes == kLongCoarseMinutes - 1) close_coarse();
}

void LongHistory::close_coarse() {
  if (!coarse_open_) return;
  push(LongTier::coarse, coarse_.result(coarse_key_));
  coarse_open_ = false;
  due_ = true;
}

void LongHistory::set_clock(int64_t offset_ms) {
  const bool first = !clock_set_;
  clock_set_ = true;
  offset_ms_ = offset_ms;
  if (!first) return;
  // A bucket that began at boot minute b began at Unix ms b * 60000 + offset: take the nearest
  // Unix minute. The shift is the same for every bucket.
  const int64_t shift = floor_div(offset_ms + kMinuteMs / 2, kMinuteMs);
  for (size_t k = 0; k < hold_len_; ++k) {
    LongRecord r = hold_[(hold_head_ + k) % kLongHoldMinutes];
    const int64_t m = static_cast<int64_t>(r.unix_minute) + shift;
    if (m < 0) continue;
    r.unix_minute = static_cast<uint32_t>(m);
    push(LongTier::fine, r);
    fold_coarse(r);
  }
  hold_len_ = 0;
  hold_head_ = 0;
  if (fine_.open) fine_.key += shift;
  if (q_len_ > 0) due_ = true;
}

void LongHistory::seed(LongTier tier, const LongRecord& on_file) {
  if (tier == LongTier::fine) {
    seed_fine_ = on_file;
    seed_fine_set_ = on_file.count > 0;
  } else {
    seed_coarse_ = on_file;
    seed_coarse_set_ = on_file.count > 0;
  }
}

bool LongHistory::seed_slot(LongTier tier, const uint8_t* bytes) {
  LongRecord r;
  if (bytes == nullptr || !decode_long_record(bytes, r) || r.count == 0) return false;
  seed(tier, r);
  return true;
}

bool LongHistory::current_minute(int64_t boot_ms, uint32_t& unix_minute) const {
  if (!clock_set_) return false;
  const int64_t m = floor_div(boot_ms + offset_ms_, kMinuteMs);
  if (m < 0) return false;
  unix_minute = static_cast<uint32_t>(m);
  return true;
}

void LongHistory::close_all() {
  close_fine();
  if (clock_set_) close_coarse();
  if (q_len_ > 0) due_ = true;
}

void LongHistory::consume(size_t n) {
  if (n > q_len_) n = q_len_;
  q_head_ = (q_head_ + n) % kLongQueue;
  q_len_ -= n;
  if (q_len_ == 0) {
    q_head_ = 0;
    due_ = false;
  }
}

size_t LongHistory::plan_flush(LongFileWrite* out, size_t max) const {
  if (out == nullptr) return 0;
  size_t n = 0;
  for (size_t i = 0; i < q_len_ && n < max; ++i) {
    const LongPos& p = pending_at(i).pos;
    bool seen = false;
    for (size_t k = 0; k < n && !seen; ++k) seen = out[k].tier == p.tier && out[k].file == p.file;
    if (seen) continue;
    LongFileWrite w;
    w.tier = p.tier;
    w.file = p.file;
    w.begin = p.offset;
    w.end = static_cast<uint16_t>(p.offset + kLongRecordSize);
    uint8_t covered[(kLongFileRecords + 7) / 8] = {};
    for (size_t j = i; j < q_len_; ++j) {
      const LongPos& q = pending_at(j).pos;
      if (q.tier != p.tier || q.file != p.file) continue;
      if (q.offset < w.begin) w.begin = q.offset;
      if (q.offset + kLongRecordSize > w.end) w.end = static_cast<uint16_t>(q.offset + kLongRecordSize);
      const size_t s = q.offset / kLongRecordSize;
      covered[s / 8] = static_cast<uint8_t>(covered[s / 8] | (1u << (s % 8)));
    }
    for (size_t s = w.begin / kLongRecordSize; s < w.end / kLongRecordSize && !w.read_first; ++s)
      w.read_first = (covered[s / 8] & (1u << (s % 8))) == 0;
    out[n++] = w;
  }
  return n;
}

void LongHistory::fill(const LongFileWrite& w, uint8_t* span) const {
  if (span == nullptr) return;
  for (size_t i = 0; i < q_len_; ++i) {
    const LongWrite& q = pending_at(i);
    if (q.pos.tier != w.tier || q.pos.file != w.file || q.pos.offset < w.begin ||
        q.pos.offset + kLongRecordSize > w.end)
      continue;
    std::memcpy(span + (q.pos.offset - w.begin), q.bytes.data(), kLongRecordSize);
  }
}

void LongHistory::consume_file(LongTier tier, uint16_t file) {
  size_t kept = 0;
  for (size_t i = 0; i < q_len_; ++i) {
    const LongWrite& w = q_[(q_head_ + i) % kLongQueue];
    if (w.pos.tier == tier && w.pos.file == file) continue;
    if (kept != i) q_[(q_head_ + kept) % kLongQueue] = w;  // kept <= i: never overwrites one still to read
    ++kept;
  }
  q_len_ = kept;
  if (q_len_ == 0) {
    q_head_ = 0;
    due_ = false;
  }
}

bool LongHistory::find(LongTier tier, uint32_t unix_minute, LongRecord& out) const {
  if (!clock_set_) return false;
  const LongPos pos = long_pos(tier, unix_minute);
  for (size_t k = q_len_; k > 0; --k) {
    const LongWrite& w = pending_at(k - 1);
    if (w.pos.tier != tier || w.pos.file != pos.file || w.pos.offset != pos.offset) continue;
    LongRecord r;
    if (decode_long_record(w.bytes.data(), r) && r.unix_minute == unix_minute) {
      out = r;
      return true;
    }
  }
  const bool fine_here = fine_.open && fine_.key >= 0;
  if (tier == LongTier::fine) {
    if (fine_here && static_cast<uint32_t>(fine_.key) == unix_minute) {
      out = fine_with_seed(fine_record());
      return true;
    }
    return false;
  }
  const uint32_t fine_coarse =
      fine_here ? static_cast<uint32_t>(fine_.key) - static_cast<uint32_t>(fine_.key) % kLongCoarseMinutes : 0;
  const bool coarse_here = coarse_open_ && coarse_key_ == unix_minute;
  const bool fine_in = fine_here && fine_coarse == unix_minute;
  if (!coarse_here && !fine_in) return false;
  LongAccum a = coarse_here ? coarse_ : LongAccum{};
  if (!coarse_here) {
    a.clear();
    if (seed_coarse_set_ && seed_coarse_.unix_minute == unix_minute) a.add(seed_coarse_);
  }
  if (fine_in) {
    const LongRecord f = fine_record();
    a.add(coarse_seeded(unix_minute) ? f : fine_with_seed(f));
  }
  out = a.result(unix_minute);
  return true;
}

// ---- reading a range ---------------------------------------------------------------------------

LongPlan plan_long(int64_t from_unix_ms, int64_t to_unix_ms, int64_t now_unix_ms, size_t max_points) {
  LongPlan p;
  if (max_points == 0) max_points = 1;
  const int64_t two_days_ms = static_cast<int64_t>(kLongFineCount) * kMinuteMs;
  p.tier = from_unix_ms >= now_unix_ms - two_days_ms ? LongTier::fine : LongTier::coarse;
  const int64_t bm = long_bucket_minutes(p.tier);
  p.bucket_minutes = static_cast<uint32_t>(bm);
  if (to_unix_ms <= from_unix_ms) return p;
  const int64_t now_min = floor_div(now_unix_ms, kMinuteMs);
  int64_t to_min = ceil_div(to_unix_ms, kMinuteMs);
  if (to_min > now_min + 1) to_min = now_min + 1;  // nothing after the current minute
  int64_t first = floor_div(floor_div(from_unix_ms, kMinuteMs), bm) * bm;
  const int64_t end = ceil_div(to_min, bm) * bm;
  const int64_t oldest = p.tier == LongTier::fine
                             ? now_min - (static_cast<int64_t>(kLongFineCount) - 1)
                             : floor_div(now_min, bm) * bm - (static_cast<int64_t>(kLongCoarseCount) - 1) * bm;
  if (first < oldest) first = oldest;
  if (first < 0) first = 0;
  if (end <= first) return p;
  p.first_minute = static_cast<uint32_t>(first);
  p.buckets = static_cast<uint32_t>((end - first) / bm);
  const uint64_t mp64 = max_points;  // size_t is 32 bits on the ESP32
  const uint32_t mp = static_cast<uint32_t>(mp64 > 0xFFFFFFFFull ? 0xFFFFFFFFull : mp64);
  p.per_point = (p.buckets + mp - 1) / mp;
  p.points = (p.buckets + p.per_point - 1) / p.per_point;
  p.merged = p.per_point > 1;
  return p;
}

bool LongCursor::begin(LongSource& files, const LongHistory* ram, const LongPlan& plan) {
  files_ = &files;
  ram_ = ram;
  plan_ = plan;
  done_ = 0;
  bad_ = 0;
  chunk_set_ = false;
  chunk_bytes_ = 0;
  chunk_offset_ = 0;
  chunk_end_ = 0;
  return true;
}

bool LongCursor::bucket(uint32_t minute, LongRecord& out) {
  if (ram_ != nullptr && ram_->find(plan_.tier, minute, out)) return true;
  const LongPos pos = long_pos(plan_.tier, minute);
  const uint32_t off = pos.offset;
  const bool in_chunk =
      chunk_set_ && chunk_file_ == pos.file && off >= chunk_offset_ && off + kLongRecordSize <= chunk_end_;
  if (!in_chunk) {
    // From this slot to the end of its file: a range in time order reads each file once.
    const uint32_t file_end = static_cast<uint32_t>(long_file_bytes(plan_.tier, pos.file));
    chunk_set_ = true;
    chunk_file_ = pos.file;
    chunk_offset_ = off;
    chunk_end_ = file_end;
    chunk_bytes_ = file_end > off ? files_->read(plan_.tier, pos.file, off, chunk_, file_end - off) : 0;
  }
  if (off + kLongRecordSize > chunk_offset_ + chunk_bytes_) return false;  // not readable: no data
  const uint8_t* p = chunk_ + (off - chunk_offset_);
  LongRecord r;
  if (!decode_long_record(p, r)) {
    bool blank = true;  // a slot never written (the files are made with zeros) is no data, not damage
    for (size_t k = 0; k < kLongRecordSize && blank; ++k) blank = p[k] == 0;
    if (!blank) ++bad_;
    return false;
  }
  if (r.unix_minute != minute) return false;
  out = r;
  return true;
}

bool LongCursor::next(LongRecord& out) {
  if (files_ == nullptr || done_ >= plan_.points) return false;
  const uint32_t bm = plan_.bucket_minutes;
  const uint32_t start = plan_.first_minute + done_ * plan_.per_point * bm;
  const uint32_t range_end = plan_.first_minute + plan_.buckets * bm;
  LongAccum acc;
  acc.clear();
  for (uint32_t j = 0; j < plan_.per_point; ++j) {
    const uint32_t m = start + j * bm;
    if (m >= range_end) break;
    LongRecord r;
    if (bucket(m, r)) acc.add(r);
  }
  out = acc.result(start);
  ++done_;
  return true;
}

}  // namespace rec
}  // namespace rdc
