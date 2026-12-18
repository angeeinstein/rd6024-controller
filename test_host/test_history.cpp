// History ring buffer: slots, gaps as NaN, "since" queries across the wrap, and bucketing.
#include <cmath>
#include <vector>

#include "history.h"
#include "testing.h"

using rdc::History;

namespace {

void push(History& h, int64_t t, float a, float b) {
  const float v[2] = {a, b};
  h.append(t, v);
}

}  // namespace

TEST(append_and_read_back) {
  History h(2, 10, 200);
  CHECK(h.empty());
  CHECK_EQ(h.since(0).count, 0u);
  push(h, 1000, 1.0f, 10.0f);
  push(h, 1200, 2.0f, 20.0f);
  push(h, 1400, 3.0f, 30.0f);
  CHECK_EQ(h.size(), 3u);
  const History::Span s = h.since(0);
  CHECK_EQ(s.count, 3u);
  CHECK_EQ(s.t0_ms, 1000);
  CHECK_EQ(s.dt_ms, 200);
  CHECK_EQ(h.at(0, s.first + 2), 3.0f);
  CHECK_EQ(h.at(1, s.first), 10.0f);
  CHECK(std::isnan(h.at(2, s.first)));  // no such channel
  CHECK(std::isnan(h.at(0, 99)));       // not held
}

TEST(times_snap_to_the_nearest_slot) {
  History h(1, 10, 200);
  const float a = 1, b = 2, c = 3;
  h.append(1000, &a);
  h.append(1190, &b);  // slot 1 (1200)
  h.append(1250, &c);  // still slot 1: overwrites
  CHECK_EQ(h.size(), 2u);
  CHECK_EQ(h.at(0, 1), 3.0f);
  const float old = 9;
  h.append(900, &old);  // before the first sample: ignored
  h.append(1000, &old); // an older slot: ignored
  CHECK_EQ(h.at(0, 0), 1.0f);
}

TEST(gaps_are_nan_never_zero) {
  History h(2, 10, 200);
  push(h, 0, 1.0f, 1.0f);
  push(h, 800, 5.0f, 5.0f);  // slots 1..3 were missed
  CHECK_EQ(h.size(), 5u);
  for (uint64_t k = 1; k <= 3; ++k) {
    CHECK(std::isnan(h.at(0, k)));
    CHECK(std::isnan(h.at(1, k)));
  }
  const float nan = std::nanf("");
  push(h, 1000, nan, 2.0f);  // one channel missing
  CHECK(std::isnan(h.at(0, 5)));
  CHECK_EQ(h.at(1, 5), 2.0f);
}

TEST(ring_wraps_and_since_counts_on) {
  History h(1, 5, 100);
  for (int k = 0; k < 12; ++k) {
    const float v = static_cast<float>(k);
    h.append(100 * k, &v);
  }
  CHECK_EQ(h.size(), 5u);
  CHECK_EQ(h.first_index(), 7u);
  CHECK_EQ(h.end_index(), 12u);
  History::Span s = h.since(0);  // older than what is held: everything held
  CHECK_EQ(s.first, 7u);
  CHECK_EQ(s.count, 5u);
  CHECK_EQ(s.t0_ms, 700);
  CHECK_EQ(h.at(0, 7), 7.0f);
  s = h.since(950);  // t >= 950: 1000 and 1100
  CHECK_EQ(s.first, 10u);
  CHECK_EQ(s.count, 2u);
  CHECK_EQ(s.t0_ms, 1000);
  s = h.since(1100);
  CHECK_EQ(s.count, 1u);
  s = h.since(5000);  // in the future: nothing
  CHECK_EQ(s.count, 0u);
}

TEST(a_gap_longer_than_the_ring) {
  History h(1, 4, 100);
  const float a = 1, b = 2;
  h.append(0, &a);
  h.append(100000, &b);
  CHECK_EQ(h.size(), 4u);
  CHECK_EQ(h.at(0, h.end_index() - 1), 2.0f);
  for (uint64_t k = h.first_index(); k + 1 < h.end_index(); ++k) CHECK(std::isnan(h.at(0, k)));
}

TEST(bucketing_min_max_mean) {
  History h(1, 100, 10);
  for (int k = 0; k < 10; ++k) {
    const float v = static_cast<float>(k);
    h.append(10 * k, &v);
  }
  const History::Span s = h.since(0);
  // Few points: no bucketing.
  History::Buckets p = History::plan(s, 2000);
  CHECK(!p.bucketed);
  CHECK_EQ(p.count, 10u);
  // 10 samples into at most 4 points: 3 per bucket, 4 buckets (the last holds 1).
  p = History::plan(s, 4);
  CHECK(p.bucketed);
  CHECK_EQ(p.per_bucket, 3u);
  CHECK_EQ(p.count, 4u);
  CHECK_EQ(p.dt_ms, 30);
  CHECK_EQ(p.t0_ms, 0);
  History::Bucket b = h.bucket(0, s, p, 0);
  CHECK_EQ(b.min, 0.0f);
  CHECK_EQ(b.max, 2.0f);
  CHECK_NEAR(b.mean, 1.0, 1e-6);
  b = h.bucket(0, s, p, 3);
  CHECK_EQ(b.min, 9.0f);
  CHECK_EQ(b.max, 9.0f);
  CHECK_NEAR(b.mean, 9.0, 1e-6);
}

TEST(buckets_skip_missing_samples) {
  History h(1, 100, 10);
  const float nan = std::nanf("");
  const float vals[] = {1.0f, nan, 3.0f, nan, nan, nan};
  for (int k = 0; k < 6; ++k) h.append(10 * k, &vals[k]);
  const History::Span s = h.since(0);
  const History::Buckets p = History::plan(s, 2);  // 3 per bucket
  History::Bucket b = h.bucket(0, s, p, 0);
  CHECK_EQ(b.min, 1.0f);
  CHECK_EQ(b.max, 3.0f);
  CHECK_NEAR(b.mean, 2.0, 1e-6);  // the missing sample does not count as 0
  b = h.bucket(0, s, p, 1);
  CHECK(std::isnan(b.min));
  CHECK(std::isnan(b.max));
  CHECK(std::isnan(b.mean));
}

TEST(caller_storage) {
  std::vector<float> mem(3 * 8, 123.0f);
  History h(3, 8, 200, mem.data());
  CHECK(std::isnan(mem[0]));  // cleared to "missing"
  const float v[3] = {1, 2, 3};
  h.append(0, v);
  CHECK_EQ(mem[2], 3.0f);
  h.clear();
  CHECK(h.empty());
}
