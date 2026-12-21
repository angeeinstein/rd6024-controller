#include "rec_reader.h"

#include <cmath>
#include <cstring>
#include <limits>

namespace rdc {
namespace rec {

namespace {

const float kNaN = std::numeric_limits<float>::quiet_NaN();

void nan_values(std::array<StepValue, kMaxChannels>& v) {
  for (auto& x : v) x = StepValue{kNaN, kNaN, kNaN};
}

// Min of the minima, max of the maxima, the mean weighted by the sample counts (History::bucket,
// api.md "the mean weighted by the sample counts").
struct Acc {
  double sum[kMaxChannels];
  double w[kMaxChannels];
  void clear() {
    for (size_t c = 0; c < kMaxChannels; ++c) sum[c] = w[c] = 0.0;
  }
};

void merge(Bucket& b, Acc& a, const Record& rec, size_t n) {
  if (!rec.ok || rec.count == 0) return;
  b.count += rec.count;
  for (size_t c = 0; c < n; ++c) {
    const StepValue& v = rec.v[c];
    if (std::isfinite(v.min) && (!std::isfinite(b.v[c].min) || v.min < b.v[c].min)) b.v[c].min = v.min;
    if (std::isfinite(v.max) && (!std::isfinite(b.v[c].max) || v.max > b.v[c].max)) b.v[c].max = v.max;
    if (std::isfinite(v.mean)) {
      a.sum[c] += static_cast<double>(v.mean) * rec.count;
      a.w[c] += rec.count;
    }
  }
}

void finish(Bucket& b, const Acc& a, size_t n) {
  for (size_t c = 0; c < n; ++c) b.v[c].mean = a.w[c] > 0 ? static_cast<float>(a.sum[c] / a.w[c]) : kNaN;
}

}  // namespace

size_t MemorySource::read_at(uint64_t offset, uint8_t* buf, size_t len) {
  if (buf == nullptr || offset >= size_) return 0;
  const uint64_t avail = size_ - offset;
  const size_t n = static_cast<size_t>(len < avail ? len : avail);
  std::memcpy(buf, data_ + offset, n);
  return n;
}

// ---- RecReader ---------------------------------------------------------------------------------

bool RecReader::open(ByteSource& src, char* err, size_t err_size) {
  src_ = nullptr;
  count_ = 0;
  tail_ = 0;
  chunk_records_ = 0;
  const uint64_t size = src.size();
  const size_t got = src.read_at(0, chunk_, kHeaderSize);
  if (!decode_header(chunk_, got, header_, err, err_size)) return false;  // header_ kept on failure
  rec_size_ = header_.record_size;
  const uint64_t body = size > kHeaderSize ? size - kHeaderSize : 0;
  count_ = body / rec_size_;
  tail_ = static_cast<size_t>(body % rec_size_);
  src_ = &src;
  return true;
}

const uint8_t* RecReader::record_bytes(uint64_t index) {
  if (src_ == nullptr || index >= count_) return nullptr;
  if (index >= chunk_first_ && index < chunk_first_ + chunk_records_)
    return chunk_ + (index - chunk_first_) * rec_size_;
  const size_t per = kReaderChunk / rec_size_;
  const uint64_t first = index - index % per;
  uint64_t n = count_ - first;
  if (n > per) n = per;
  const size_t got = src_->read_at(kHeaderSize + first * rec_size_, chunk_, static_cast<size_t>(n) * rec_size_);
  chunk_first_ = first;
  chunk_records_ = got / rec_size_;
  if (index >= chunk_first_ + chunk_records_) return nullptr;
  return chunk_ + (index - chunk_first_) * rec_size_;
}

bool RecReader::read(uint64_t index, Record& out) {
  out.ok = false;
  out.count = 0;
  out.t_ms = header_.kind == Kind::steps ? static_cast<int64_t>(index) * header_.step_ms : 0;
  nan_values(out.v);
  const uint8_t* p = record_bytes(index);
  if (p == nullptr) return false;
  const size_t n = header_.channel_count;
  if (header_.kind == Kind::readings) {
    ReadingRecord rr;
    if (!decode_reading(p, n, rr)) return false;
    out.t_ms = rr.t_ms;
    out.count = 1;
    for (size_t c = 0; c < n; ++c) out.v[c] = StepValue{rr.v[c], rr.v[c], rr.v[c]};
  } else {
    StepRecord sr;
    if (!decode_step(p, n, sr)) return false;
    out.count = sr.count;
    for (size_t c = 0; c < n; ++c) out.v[c] = sr.v[c];
  }
  out.ok = true;
  return true;
}

uint64_t RecReader::seek(int64_t t_ms) {
  if (src_ == nullptr || t_ms <= 0) return 0;
  if (header_.kind == Kind::steps) {
    const uint64_t i = static_cast<uint64_t>(t_ms) / header_.step_ms;
    return i < count_ ? i : count_;
  }
  // Binary search for the first good record with t >= t_ms. A probe that lands on a bad record
  // uses the next good one; when [mid, hi) holds none, the answer is at or before mid.
  uint64_t lo = 0, hi = count_;
  Record rec;
  while (lo < hi) {
    const uint64_t mid = lo + (hi - lo) / 2;
    uint64_t j = mid;
    bool found = false;
    while (j < hi) {
      if (read(j, rec)) {
        found = true;
        break;
      }
      ++j;
    }
    if (!found || rec.t_ms >= t_ms) {
      hi = mid;
    } else {
      lo = j + 1;
    }
  }
  return lo;
}

int64_t RecReader::length_ms() {
  if (src_ == nullptr) return 0;
  if (header_.kind == Kind::steps) return static_cast<int64_t>(count_) * header_.step_ms;
  Record rec;
  for (uint64_t i = count_; i > 0; --i)
    if (read(i - 1, rec)) return rec.t_ms;
  return 0;
}

// ---- statistics --------------------------------------------------------------------------------

PartStats scan_part(RecReader& r) {
  PartStats s;
  if (!r.is_open()) return s;
  s.records = r.record_count();
  Record rec;
  bool prev_gap = false;
  int64_t prev_t = 0;
  int64_t last_good_t = 0;
  for (uint64_t i = 0; i < s.records; ++i) {
    const bool ok = r.read(i, rec);
    if (!ok) ++s.bad_records;
    if (r.kind() == Kind::steps) {
      const bool gap = !ok || rec.count == 0;
      if (gap) {
        if (!prev_gap) ++s.gaps;
        s.gap_ms += r.step_ms();
      }
      prev_gap = gap;
      continue;
    }
    if (!ok) continue;
    const int64_t hole = rec.t_ms - prev_t;
    if (hole > kReadingsGapMs) {
      ++s.gaps;
      s.gap_ms += hole - kNominalReadMs;
    }
    prev_t = rec.t_ms;
    last_good_t = rec.t_ms;
  }
  s.length_ms = r.kind() == Kind::steps ? static_cast<int64_t>(s.records) * r.step_ms() : last_good_t;
  return s;
}

void cover(RecReader& r, size_t channel, float* out, size_t points) {
  if (out == nullptr) return;
  for (size_t p = 0; p < points; ++p) out[p] = kNaN;
  const uint64_t n = r.record_count();
  if (!r.is_open() || n == 0 || points == 0 || channel >= r.channels()) return;
  Record rec;
  if (r.kind() == Kind::steps || n < points) {
    for (size_t p = 0; p < points; ++p) {
      const uint64_t a = static_cast<uint64_t>(p) * n / points;
      uint64_t b = static_cast<uint64_t>(p + 1) * n / points;
      if (b <= a) b = a + 1;  // fewer records than points: a record covers several points
      double sum = 0.0, w = 0.0;
      for (uint64_t i = a; i < b; ++i) {
        if (!r.read(i, rec) || rec.count == 0 || !std::isfinite(rec.v[channel].mean)) continue;
        sum += static_cast<double>(rec.v[channel].mean) * rec.count;
        w += rec.count;
      }
      if (w > 0) out[p] = static_cast<float>(sum / w);
    }
    return;
  }
  // Kind 1: equal time spans from the first good record to the last.
  uint64_t first = 0;
  while (first < n && !r.read(first, rec)) ++first;
  if (first == n) return;
  const int64_t t_first = rec.t_ms;
  const int64_t span = r.length_ms() - t_first + 1;
  size_t cur = 0;
  double sum = 0.0, w = 0.0;
  for (uint64_t i = first; i < n; ++i) {
    if (!r.read(i, rec)) continue;
    size_t p = static_cast<size_t>(static_cast<uint64_t>(rec.t_ms - t_first) * points / static_cast<uint64_t>(span));
    if (p >= points) p = points - 1;
    if (p != cur) {
      if (w > 0) out[cur] = static_cast<float>(sum / w);
      sum = w = 0.0;
      cur = p;
    }
    if (std::isfinite(rec.v[channel].mean)) {
      sum += rec.v[channel].mean;
      w += 1.0;
    }
  }
  if (w > 0) out[cur] = static_cast<float>(sum / w);
}

// ---- buckets -----------------------------------------------------------------------------------

bool BucketCursor::begin(RecReader& r, int64_t from_ms, int64_t to_ms, size_t max_points) {
  r_ = nullptr;
  plan_ = BucketPlan{};
  done_ = 0;
  bad_ = 0;
  have_ahead_ = false;
  if (!r.is_open()) return false;
  if (max_points == 0) max_points = 1;
  if (from_ms < 0) from_ms = 0;
  r_ = &r;
  const uint64_t count = r.record_count();
  if (r.kind() == Kind::steps) {
    const int64_t step = r.step_ms();
    uint64_t first = static_cast<uint64_t>(from_ms / step);
    if (first > count) first = count;
    uint64_t end = count;
    if (to_ms != kAll) {
      const uint64_t e = to_ms <= 0 ? 0 : static_cast<uint64_t>((to_ms - 1) / step) + 1;  // steps that begin before to_ms
      if (e < end) end = e;
    }
    if (end < first) end = first;
    const uint64_t n = end - first;
    plan_.first = first;
    plan_.end = end;
    plan_.t0_ms = static_cast<int64_t>(first) * step;
    if (n <= max_points) {
      plan_.per_bucket = 1;
      plan_.count = static_cast<size_t>(n);
      plan_.dt_ms = step;
    } else {
      plan_.per_bucket = static_cast<size_t>((n + max_points - 1) / max_points);
      plan_.count = static_cast<size_t>((n + plan_.per_bucket - 1) / plan_.per_bucket);
      plan_.dt_ms = step * static_cast<int64_t>(plan_.per_bucket);
      plan_.bucketed = true;
    }
    pos_ = first;
    return true;
  }
  const uint64_t first = r.seek(from_ms);
  uint64_t end = to_ms == kAll ? count : r.seek(to_ms);
  if (end < first) end = first;
  plan_.first = first;
  plan_.end = end;
  plan_.t0_ms = from_ms;
  pos_ = first;
  const uint64_t n = end - first;
  if (n <= max_points) {
    plan_.count = static_cast<size_t>(n);
    plan_.dt_ms = 0;
    return true;
  }
  const int64_t t_end = to_ms == kAll ? r.length_ms() + 1 : to_ms;
  const int64_t span = t_end > from_ms ? t_end - from_ms : 1;
  const int64_t mp = static_cast<int64_t>(max_points);
  plan_.dt_ms = (span + mp - 1) / mp;
  plan_.count = static_cast<size_t>((span + plan_.dt_ms - 1) / plan_.dt_ms);
  plan_.bucketed = true;
  return true;
}

bool BucketCursor::next(Bucket& out) {
  if (r_ == nullptr || done_ >= plan_.count) return false;
  out = Bucket{};
  nan_values(out.v);
  const size_t n = r_->channels();
  Acc acc;
  acc.clear();
  Record rec;
  if (r_->kind() == Kind::steps) {
    const uint64_t a = plan_.first + static_cast<uint64_t>(done_) * plan_.per_bucket;
    uint64_t e = a + plan_.per_bucket;
    if (e > plan_.end) e = plan_.end;
    out.t_ms = static_cast<int64_t>(a) * r_->step_ms();
    for (uint64_t i = a; i < e; ++i) {
      if (!r_->read(i, rec)) {
        ++out.bad;
        ++bad_;
        continue;
      }
      ++out.records;
      merge(out, acc, rec, n);
    }
    finish(out, acc, n);
    ++done_;
    return true;
  }
  if (!plan_.bucketed) {
    // One point per good record. A bad record has no time of its own, so it is left out (and
    // counted): the hole shows like a link loss, where clients break the line (api.md).
    for (;;) {
      if (pos_ >= plan_.end) {
        done_ = plan_.count;
        return false;
      }
      if (r_->read(pos_++, rec)) break;
      ++bad_;
    }
    out.t_ms = rec.t_ms;
    out.records = 1;
    merge(out, acc, rec, n);
    finish(out, acc, n);
    ++done_;
    return true;
  }
  out.t_ms = plan_.t0_ms + static_cast<int64_t>(done_) * plan_.dt_ms;
  const int64_t bucket_end = out.t_ms + plan_.dt_ms;
  for (;;) {
    if (have_ahead_) {
      rec = ahead_;
      have_ahead_ = false;
    } else {
      if (pos_ >= plan_.end) break;
      if (!r_->read(pos_++, rec)) {
        ++out.bad;
        ++bad_;
        continue;
      }
    }
    if (rec.t_ms >= bucket_end && done_ + 1 < plan_.count) {
      ahead_ = rec;
      have_ahead_ = true;
      break;
    }
    ++out.records;
    merge(out, acc, rec, n);
  }
  finish(out, acc, n);
  ++done_;
  return true;
}

// ---- parts -------------------------------------------------------------------------------------

int64_t part_t0_ms(bool first_part, int64_t first_start_unix_ms, int64_t start_unix_ms, int64_t prev_t0_ms,
                   int64_t prev_length_ms) {
  if (first_part) return 0;
  const int64_t follow = prev_t0_ms + prev_length_ms;
  if (first_start_unix_ms != 0 && start_unix_ms != 0) {
    const int64_t t = start_unix_ms - first_start_unix_ms;
    return t > follow ? t : follow;
  }
  return follow;
}

}  // namespace rec
}  // namespace rdc
