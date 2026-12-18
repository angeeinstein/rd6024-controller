#include "history.h"

#include <cmath>
#include <limits>

namespace rdc {

namespace {
const float kNaN = std::numeric_limits<float>::quiet_NaN();
}

History::History(size_t channels, size_t capacity, int64_t dt_ms)
    : channels_(channels),
      capacity_(capacity > 0 ? capacity : 1),
      dt_ms_(dt_ms > 0 ? dt_ms : 1),
      owned_(channels_ * capacity_, kNaN),
      data_(owned_.data()) {}

History::History(size_t channels, size_t capacity, int64_t dt_ms, float* storage)
    : channels_(channels),
      capacity_(capacity > 0 ? capacity : 1),
      dt_ms_(dt_ms > 0 ? dt_ms : 1),
      data_(storage) {
  clear();
}

void History::clear() {
  for (size_t k = 0; k < channels_ * capacity_; ++k) data_[k] = kNaN;
  total_ = 0;
  t0_ms_ = 0;
}

size_t History::size() const {
  return total_ < capacity_ ? static_cast<size_t>(total_) : capacity_;
}

uint64_t History::first_index() const { return total_ - size(); }

void History::append(int64_t t_ms, const float* values) {
  if (channels_ == 0 || values == nullptr) return;
  if (total_ == 0) {
    t0_ms_ = t_ms;
    float* r = row(0);
    for (size_t c = 0; c < channels_; ++c) r[c] = values[c];
    total_ = 1;
    return;
  }
  const int64_t offset = t_ms - t0_ms_;
  if (offset < 0) return;
  const uint64_t slot = static_cast<uint64_t>((offset + dt_ms_ / 2) / dt_ms_);
  if (slot + 1 < total_) return;  // older than the newest slot: ignore
  if (slot >= total_) {
    // Fill skipped slots with NaN. More than a whole ring of them: only the last ring matters.
    uint64_t from = total_;
    if (slot - from > capacity_) from = slot - capacity_;
    for (uint64_t k = from; k < slot; ++k) {
      float* r = row(k);
      for (size_t c = 0; c < channels_; ++c) r[c] = kNaN;
    }
    total_ = slot + 1;
  }
  float* r = row(slot);
  for (size_t c = 0; c < channels_; ++c) r[c] = values[c];
}

History::Span History::since(int64_t since_ms) const {
  Span s;
  s.dt_ms = dt_ms_;
  if (total_ == 0) return s;
  uint64_t first = first_index();
  if (since_ms > time_of(first)) {
    // First index with t >= since_ms.
    const int64_t offset = since_ms - t0_ms_;
    const uint64_t k = static_cast<uint64_t>((offset + dt_ms_ - 1) / dt_ms_);
    first = k;
  }
  if (first >= total_) {
    s.first = total_;
    s.t0_ms = time_of(total_);
    return s;
  }
  s.first = first;
  s.count = static_cast<size_t>(total_ - first);
  s.t0_ms = time_of(first);
  return s;
}

float History::at(size_t channel, uint64_t index) const {
  if (channel >= channels_ || total_ == 0 || index < first_index() || index >= total_) return kNaN;
  return row(index)[channel];
}

History::Buckets History::plan(const Span& span, size_t max_points) {
  Buckets b;
  b.t0_ms = span.t0_ms;
  if (max_points == 0) max_points = 1;
  if (span.count <= max_points) {
    b.dt_ms = span.dt_ms;
    b.per_bucket = 1;
    b.count = span.count;
    b.bucketed = false;
    return b;
  }
  b.per_bucket = (span.count + max_points - 1) / max_points;
  b.count = (span.count + b.per_bucket - 1) / b.per_bucket;
  b.dt_ms = span.dt_ms * static_cast<int64_t>(b.per_bucket);
  b.bucketed = true;
  return b;
}

History::Bucket History::bucket(size_t channel, const Span& span, const Buckets& p, size_t b) const {
  Bucket out{kNaN, kNaN, kNaN};
  const uint64_t begin = span.first + static_cast<uint64_t>(b) * p.per_bucket;
  const uint64_t end_of_span = span.first + span.count;
  uint64_t end = begin + p.per_bucket;
  if (end > end_of_span) end = end_of_span;
  double sum = 0.0;
  size_t n = 0;
  for (uint64_t k = begin; k < end; ++k) {
    const float v = at(channel, k);
    if (!std::isfinite(v)) continue;
    if (n == 0 || v < out.min) out.min = v;
    if (n == 0 || v > out.max) out.max = v;
    sum += static_cast<double>(v);
    ++n;
  }
  if (n > 0) out.mean = static_cast<float>(sum / static_cast<double>(n));
  return out;
}

}  // namespace rdc
