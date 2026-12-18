// A fixed-size ring buffer of samples for the live chart and GET /api/history.
//
// Every channel (out1.v, out1.i, ...) gets one float per time slot; slots are dt_ms apart. A
// missing sample is NaN (the API sends it as null): "missing data is never 0". The memory is
// taken once, at construction, or given by the caller (e.g. a PSRAM block); appending never
// allocates.
//
// Sample k (counted from the first sample ever) is at t0 + k * dt_ms, where t0 is the time of
// the first append. Indices keep counting when old samples drop out of the ring, so a client
// can ask "since t" across the wrap.
//
// Not thread-safe: the firmware guards it with a mutex (one writer, the logger; readers in
// httpd).
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace rdc {

class History {
 public:
  // Owns its storage: channels * capacity floats, allocated here once.
  History(size_t channels, size_t capacity, int64_t dt_ms);
  // Uses the caller's storage of at least channels * capacity floats (not owned).
  History(size_t channels, size_t capacity, int64_t dt_ms, float* storage);

  History(const History&) = delete;
  History& operator=(const History&) = delete;

  // Stores one value per channel (values[channels]; NaN = missing) at time t_ms, in the slot
  // nearest to t_ms. A later slot than the next one leaves NaN in the slots skipped; the same
  // slot as the newest overwrites it; an older slot is ignored.
  void append(int64_t t_ms, const float* values);

  size_t channels() const { return channels_; }
  size_t capacity() const { return capacity_; }
  int64_t dt_ms() const { return dt_ms_; }
  size_t size() const;           // samples held now
  bool empty() const { return total_ == 0; }
  uint64_t first_index() const;  // oldest sample held
  uint64_t end_index() const { return total_; }  // one past the newest
  int64_t time_of(uint64_t index) const { return t0_ms_ + static_cast<int64_t>(index) * dt_ms_; }

  // The samples with t >= since_ms that are still held.
  struct Span {
    int64_t t0_ms = 0;   // time of the first sample of the span
    int64_t dt_ms = 0;
    uint64_t first = 0;  // index of the first sample
    size_t count = 0;
  };
  Span since(int64_t since_ms) const;

  // Value of a channel at a sample index; NaN when not held or the channel does not exist.
  float at(size_t channel, uint64_t index) const;

  // Bucketing for more samples than max_points: per_bucket samples per bucket
  // (ceil(count / max_points)), the last bucket may be shorter.
  struct Buckets {
    int64_t t0_ms = 0;
    int64_t dt_ms = 0;        // per_bucket * dt
    size_t per_bucket = 1;
    size_t count = 0;         // number of buckets
    bool bucketed = false;    // false: count <= max_points, send the samples as they are
  };
  static Buckets plan(const Span& span, size_t max_points);

  // Min, max and mean of the finite values in bucket b; all NaN when the bucket has none.
  struct Bucket {
    float min, max, mean;
  };
  Bucket bucket(size_t channel, const Span& span, const Buckets& plan, size_t b) const;

  void clear();

 private:
  float* row(uint64_t index) { return data_ + (index % capacity_) * channels_; }
  const float* row(uint64_t index) const { return data_ + (index % capacity_) * channels_; }

  size_t channels_;
  size_t capacity_;
  int64_t dt_ms_;
  std::vector<float> owned_;
  float* data_;
  uint64_t total_ = 0;  // samples ever appended (incl. gap slots): the next index
  int64_t t0_ms_ = 0;
};

}  // namespace rdc
