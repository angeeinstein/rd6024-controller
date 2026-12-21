// The part reader (rec_reader.h): header, record count with a torn tail, bad records, seek by
// time (also over bad records), buckets with History's rule, statistics, the cover curve.
#include <cmath>
#include <cstdio>
#include <limits>
#include <vector>

#include "history.h"
#include "rec_reader.h"
#include "rec_samples.h"
#include "rec_writer.h"
#include "testing.h"

using namespace rdc::rec;
using samples::Reading;

namespace {

// A part of kind 1 with `count` readings of out1.v = index, at t = 200 * index.
std::vector<uint8_t> kind1_part(size_t count, int64_t dt = 200) {
  PartHeader h;
  h.kind = Kind::readings;
  h.step_ms = 0;
  const uint8_t ch[1] = {kOutV};
  set_channels(h, ch, 1);
  std::vector<uint8_t> file(kHeaderSize);
  encode_header(h, file.data());
  std::vector<uint8_t> buf(8192);
  RecWriter w(buf.data(), buf.size());
  RecWriter::Config c;
  c.kind = Kind::readings;
  c.channels = ch;
  c.channel_count = 1;
  w.begin(c);
  for (size_t k = 0; k < count; ++k) {
    Reading r;
    r.t = static_cast<int64_t>(k) * dt;
    r.v[kOutV] = static_cast<float>(k);
    r.fresh[kOutV] = true;
    samples::add(w, r, file);
  }
  samples::finish(w, static_cast<int64_t>(count) * dt, file);
  return file;
}

// A part of kind 2 with `count` steps of 1 s, out1.v = index, one read each.
std::vector<uint8_t> kind2_part(size_t count) {
  PartHeader h;
  h.kind = Kind::steps;
  h.step_ms = 1000;
  const uint8_t ch[1] = {kOutV};
  set_channels(h, ch, 1);
  std::vector<uint8_t> file(kHeaderSize);
  encode_header(h, file.data());
  for (size_t k = 0; k < count; ++k) {
    StepRecord s;
    s.count = 1;
    const float v = static_cast<float>(k);
    s.v[0] = StepValue{v, v, v};
    uint8_t b[16];
    encode_step(s, 1, b);
    file.insert(file.end(), b, b + 16);
  }
  return file;
}

void corrupt_record(std::vector<uint8_t>& file, size_t rec_size, size_t index) {
  file[kHeaderSize + index * rec_size + rec_size - 1] ^= 0x55;
}

// A source that fails every read after `limit` bytes of the file.
class ShortSource final : public ByteSource {
 public:
  ShortSource(const std::vector<uint8_t>& d, size_t limit) : mem_(d.data(), d.size()), size_(d.size()), limit_(limit) {}
  size_t read_at(uint64_t off, uint8_t* buf, size_t len) override {
    if (off >= limit_) return 0;
    if (off + len > limit_) len = static_cast<size_t>(limit_ - off);
    return mem_.read_at(off, buf, len);
  }
  uint64_t size() override { return size_; }

 private:
  MemorySource mem_;
  size_t size_;
  size_t limit_;
};

}  // namespace

TEST(open_reads_the_header_and_counts_records) {
  const std::vector<uint8_t> file = samples::sample_rec();
  MemorySource src(file.data(), file.size());
  RecReader r;
  char err[160];
  REQUIRE(r.open(src, err, sizeof err));
  CHECK(r.kind() == Kind::steps);
  CHECK_EQ(r.channels(), 3u);
  CHECK_EQ(r.record_count(), 6u);
  CHECK(!r.partial_tail());
  CHECK_EQ(r.header().name.data(), "Bench test");
  CHECK_EQ(r.length_ms(), 6000);
  std::printf("  sizeof RecReader %zu, BucketCursor %zu, Record %zu\n", sizeof(RecReader), sizeof(BucketCursor),
              sizeof(Record));
  CHECK(sizeof(RecReader) < 1400u);
}

TEST(open_refuses_with_a_sentence) {
  std::vector<uint8_t> file = samples::sample_rec();
  file[8] = 9;
  MemorySource src(file.data(), file.size());
  RecReader r;
  char err[160];
  CHECK(!r.open(src, err, sizeof err));
  CHECK_EQ(err, "This part is in format version 9; this reader knows version 1 only.");
  CHECK(!r.is_open());
  MemorySource tiny(file.data(), 100);
  CHECK(!r.open(tiny, err, sizeof err));
  CHECK(std::strstr(err, "too short") != nullptr);
}

TEST(a_torn_last_record_is_ignored) {
  std::vector<uint8_t> file = samples::sample_rec();
  file.resize(file.size() - 7);  // a power cut in the last write
  MemorySource src(file.data(), file.size());
  RecReader r;
  REQUIRE(r.open(src));
  CHECK_EQ(r.record_count(), 5u);
  CHECK(r.partial_tail());
  const PartStats s = scan_part(r);
  CHECK_EQ(s.bad_records, 0u);
  CHECK_EQ(s.length_ms, 5000);
  Record rec;
  CHECK(!r.read(5, rec));  // past the end
}

TEST(a_corrupted_record_is_skipped_counted_and_a_gap) {
  std::vector<uint8_t> file = samples::sample_rec();
  corrupt_record(file, 40, 1);
  MemorySource src(file.data(), file.size());
  RecReader r;
  REQUIRE(r.open(src));
  Record rec;
  CHECK(!r.read(1, rec));
  CHECK_EQ(rec.t_ms, 1000);  // its place is known
  CHECK(std::isnan(rec.v[0].mean));
  CHECK(r.read(2, rec));
  const PartStats s = scan_part(r);
  CHECK_EQ(s.records, 6u);
  CHECK_EQ(s.bad_records, 1u);
  CHECK_EQ(s.gaps, 2u);  // the bad step and the gap at step 3
  CHECK_EQ(s.gap_ms, 2000);
  // A corrupted byte in the middle of the data, in a value.
  std::vector<uint8_t> f2 = samples::sample_rec();
  f2[kHeaderSize + 2 * 40 + 9] ^= 0x01;
  MemorySource src2(f2.data(), f2.size());
  REQUIRE(r.open(src2));
  CHECK_EQ(scan_part(r).bad_records, 1u);
}

TEST(statistics_of_the_samples) {
  const std::vector<uint8_t> file = samples::sample_rec();
  MemorySource src(file.data(), file.size());
  RecReader r;
  REQUIRE(r.open(src));
  PartStats s = scan_part(r);
  CHECK_EQ(s.records, 6u);
  CHECK_EQ(s.bad_records, 0u);
  CHECK_EQ(s.gaps, 1u);
  CHECK_EQ(s.gap_ms, 1000);
  CHECK_EQ(s.length_ms, 6000);

  const std::vector<uint8_t> f1 = samples::sample_r1();
  MemorySource src1(f1.data(), f1.size());
  REQUIRE(r.open(src1));
  s = scan_part(r);
  CHECK_EQ(s.records, 10u);
  CHECK_EQ(s.gaps, 1u);  // the 1.8 s hole
  CHECK_EQ(s.gap_ms, 1600);
  CHECK_EQ(s.length_ms, 3420);
  CHECK_EQ(r.length_ms(), 3420);
}

TEST(seek_kind2_by_arithmetic) {
  const std::vector<uint8_t> file = samples::sample_rec();
  MemorySource src(file.data(), file.size());
  RecReader r;
  REQUIRE(r.open(src));
  CHECK_EQ(r.seek(-5), 0u);
  CHECK_EQ(r.seek(0), 0u);
  CHECK_EQ(r.seek(2500), 2u);
  CHECK_EQ(r.seek(3000), 3u);
  CHECK_EQ(r.seek(99999), 6u);
}

TEST(seek_kind1_binary_search_over_bad_records) {
  const size_t n = 1000;
  std::vector<uint8_t> file = kind1_part(n);
  // Bad records, among them the first probes of the search (500, 250, 750) and a run.
  const size_t bad[] = {0, 250, 499, 500, 501, 502, 750, 900, 901, 902, 903, 904, 905, 999};
  for (size_t b : bad) corrupt_record(file, 12, b);
  MemorySource src(file.data(), file.size());
  RecReader r;
  REQUIRE(r.open(src));
  auto is_bad = [&](size_t i) {
    for (size_t b : bad)
      if (b == i) return true;
    return false;
  };
  Record rec;
  int wrong = 0;
  for (int64_t target = -100; target <= static_cast<int64_t>(n) * 200 + 100; target += 37) {
    // Expected: the first good record with t >= target.
    size_t want = n;
    for (size_t i = 0; i < n; ++i) {
      if (!is_bad(i) && static_cast<int64_t>(i) * 200 >= target) {
        want = i;
        break;
      }
    }
    uint64_t got = r.seek(target);
    while (got < n && !r.read(got, rec)) ++got;  // bad records in front are allowed
    if (got != want) ++wrong;
  }
  CHECK_EQ(wrong, 0);
  CHECK_EQ(r.seek(0), 0u);
  CHECK_EQ(r.seek(200 * 400), 400u);
}

TEST(buckets_kind2_follow_history_plan) {
  const std::vector<uint8_t> file = samples::sample_rec();
  MemorySource src(file.data(), file.size());
  RecReader r;
  REQUIRE(r.open(src));
  BucketCursor c;
  Bucket b;
  REQUIRE(c.begin(r, 0, BucketCursor::kAll, 2000));
  CHECK(!c.plan().bucketed);
  CHECK_EQ(c.plan().count, 6u);
  int k = 0;
  while (c.next(b)) {
    if (k == 3) {
      CHECK_EQ(b.count, 0u);
      CHECK(std::isnan(b.v[0].mean));
    }
    if (k == 5) CHECK_NEAR(b.v[2].mean, 21.7, 1e-5);
    ++k;
  }
  CHECK_EQ(k, 6);

  // The same plan as History for the same count.
  for (size_t mp : {1u, 2u, 4u, 5u, 6u, 7u}) {
    rdc::History::Span span;
    span.dt_ms = 1000;
    span.count = 6;
    const rdc::History::Buckets hp = rdc::History::plan(span, mp);
    REQUIRE(c.begin(r, 0, BucketCursor::kAll, mp));
    CHECK_EQ(c.plan().count, hp.count);
    CHECK_EQ(c.plan().per_bucket, hp.per_bucket);
    CHECK_EQ(c.plan().dt_ms, hp.dt_ms);
    CHECK_EQ(c.plan().bucketed, hp.bucketed);
  }

  REQUIRE(c.begin(r, 0, BucketCursor::kAll, 2));
  CHECK(c.plan().bucketed);
  CHECK_EQ(c.plan().per_bucket, 3u);
  REQUIRE(c.next(b));
  CHECK_EQ(b.t_ms, 0);
  CHECK_EQ(b.count, 15u);
  CHECK_EQ(b.records, 3u);
  CHECK_EQ(b.v[0].min, 12.0f);
  CHECK_NEAR(b.v[0].max, 12.14, 1e-5);
  CHECK_NEAR(b.v[0].mean, 12.07, 1e-5);
  CHECK(std::isnan(b.v[2].mean));
  REQUIRE(c.next(b));
  CHECK_EQ(b.t_ms, 3000);
  CHECK_EQ(b.count, 10u);  // the gap adds no reads
  CHECK_NEAR(b.v[0].mean, 12.245, 1e-5);
  CHECK_NEAR(b.v[2].mean, 21.7, 1e-5);  // only step 5 has the probe
  CHECK(!c.next(b));
}

TEST(buckets_weight_the_mean_by_sample_counts) {
  PartHeader h;
  h.kind = Kind::steps;
  h.step_ms = 1000;
  const uint8_t ch[1] = {kOutV};
  set_channels(h, ch, 1);
  std::vector<uint8_t> file(kHeaderSize);
  encode_header(h, file.data());
  const uint16_t counts[2] = {1, 3};
  const float means[2] = {10.0f, 2.0f};
  for (int k = 0; k < 2; ++k) {
    StepRecord s;
    s.count = counts[k];
    s.v[0] = StepValue{means[k], means[k], means[k]};
    uint8_t b[16];
    encode_step(s, 1, b);
    file.insert(file.end(), b, b + 16);
  }
  MemorySource src(file.data(), file.size());
  RecReader r;
  REQUIRE(r.open(src));
  BucketCursor c;
  REQUIRE(c.begin(r, 0, BucketCursor::kAll, 1));
  Bucket b;
  REQUIRE(c.next(b));
  CHECK_EQ(b.v[0].mean, 4.0f);  // (10 x 1 + 2 x 3) / 4, not (10 + 2) / 2
  CHECK_EQ(b.v[0].min, 2.0f);
  CHECK_EQ(b.v[0].max, 10.0f);
}

TEST(buckets_kind2_range) {
  const std::vector<uint8_t> file = samples::sample_rec();
  MemorySource src(file.data(), file.size());
  RecReader r;
  REQUIRE(r.open(src));
  BucketCursor c;
  REQUIRE(c.begin(r, 1000, 4000, 2000));
  CHECK_EQ(c.plan().first, 1u);
  CHECK_EQ(c.plan().count, 3u);
  CHECK_EQ(c.plan().t0_ms, 1000);
  REQUIRE(c.begin(r, 1000, 3500, 2000));  // step 3 begins before 3.5 s
  CHECK_EQ(c.plan().count, 3u);
  REQUIRE(c.begin(r, 5000, 1000, 2000));  // to before from: nothing
  CHECK_EQ(c.plan().count, 0u);
  // A bad record in a bucket is counted there.
  std::vector<uint8_t> f2 = file;
  corrupt_record(f2, 40, 0);
  MemorySource src2(f2.data(), f2.size());
  REQUIRE(r.open(src2));
  REQUIRE(c.begin(r, 0, BucketCursor::kAll, 2));
  Bucket b;
  REQUIRE(c.next(b));
  CHECK_EQ(b.bad, 1u);
  CHECK_EQ(b.records, 2u);
  CHECK_EQ(b.count, 10u);
  CHECK_EQ(c.bad_records(), 1u);
}

TEST(buckets_kind1_points_and_time_spans) {
  std::vector<uint8_t> file = samples::sample_r1();
  MemorySource src(file.data(), file.size());
  RecReader r;
  REQUIRE(r.open(src));
  BucketCursor c;
  Bucket b;
  REQUIRE(c.begin(r, 0, BucketCursor::kAll, 2000));
  CHECK(!c.plan().bucketed);
  CHECK_EQ(c.plan().count, 10u);
  REQUIRE(c.next(b));
  CHECK_EQ(b.t_ms, 20);
  CHECK_EQ(b.v[0].mean, 5.0f);
  for (int k = 1; k < 4; ++k) REQUIRE(c.next(b));
  CHECK_EQ(b.t_ms, 620);
  CHECK(std::isnan(b.v[0].mean));  // missing in reading 3
  CHECK_EQ(b.v[1].mean, 1.0f);

  // 4 points over 0..3421 ms: 856 ms each.
  REQUIRE(c.begin(r, 0, BucketCursor::kAll, 4));
  CHECK(c.plan().bucketed);
  CHECK_EQ(c.plan().dt_ms, 856);
  CHECK_EQ(c.plan().count, 4u);
  REQUIRE(c.next(b));
  CHECK_EQ(b.records, 5u);
  CHECK_EQ(b.v[0].min, 5.0f);
  CHECK_EQ(b.v[0].max, 7.0f);
  CHECK_NEAR(b.v[0].mean, 5.875, 1e-6);
  REQUIRE(c.next(b));
  CHECK_EQ(b.t_ms, 856);
  CHECK_EQ(b.records, 1u);
  CHECK_EQ(b.v[0].mean, 7.5f);
  REQUIRE(c.next(b));
  CHECK_EQ(b.count, 0u);  // inside the hole: no data
  CHECK(std::isnan(b.v[0].mean));
  REQUIRE(c.next(b));
  CHECK_EQ(b.records, 4u);
  CHECK_NEAR(b.v[0].mean, 8.75, 1e-6);
  CHECK(!c.next(b));

  // A range, and a bad record is left out: no point with a made-up time.
  corrupt_record(file, 16, 2);
  MemorySource src2(file.data(), file.size());
  REQUIRE(r.open(src2));
  REQUIRE(c.begin(r, 200, 1100, 2000));
  CHECK_EQ(c.plan().count, 5u);  // records 1..5 (t 220 .. 1020), at most
  int points = 0;
  int64_t prev_t = -1;
  while (c.next(b)) {
    ++points;
    CHECK_EQ(b.bad, 0u);
    CHECK_EQ(b.records, 1u);
    CHECK(b.t_ms > prev_t);  // every point has its own, later time
    prev_t = b.t_ms;
  }
  CHECK_EQ(points, 4);
  CHECK_EQ(c.bad_records(), 1u);
  CHECK(!c.next(b));
  // Bucketed, the bad record still counts in its bucket.
  REQUIRE(c.begin(r, 0, BucketCursor::kAll, 4));
  CHECK(c.plan().bucketed);
  uint32_t bad = 0;
  size_t n = 0;
  while (c.next(b)) {
    bad += b.bad;
    ++n;
  }
  CHECK_EQ(bad, 1u);
  CHECK_EQ(n, 4u);  // every bucket a point; one without data is null
}

// A bad first or last record, and a part of only bad records.
TEST(buckets_kind1_bad_records_at_the_ends) {
  std::vector<uint8_t> file = samples::sample_r1();
  corrupt_record(file, 16, 0);
  corrupt_record(file, 16, 9);
  MemorySource src(file.data(), file.size());
  RecReader r;
  REQUIRE(r.open(src));
  BucketCursor c;
  Bucket b;
  REQUIRE(c.begin(r, 0, BucketCursor::kAll, 2000));
  int points = 0;
  while (c.next(b)) ++points;
  CHECK_EQ(points, 8);
  CHECK_EQ(c.bad_records(), 2u);
  for (int k = 1; k < 9; ++k) corrupt_record(file, 16, static_cast<size_t>(k));
  MemorySource src2(file.data(), file.size());
  REQUIRE(r.open(src2));
  REQUIRE(c.begin(r, 0, BucketCursor::kAll, 2000));
  CHECK(!c.next(b));
  CHECK_EQ(c.bad_records(), 10u);
}

TEST(cover_curve) {
  const std::vector<uint8_t> file = samples::sample_rec();
  MemorySource src(file.data(), file.size());
  RecReader r;
  REQUIRE(r.open(src));
  float cv[64];
  cover(r, 0, cv, 64);
  CHECK_NEAR(cv[0], 12.02, 1e-5);
  CHECK(std::isnan(cv[32]));  // the gap (record 3 covers points 32..42)
  CHECK(std::isnan(cv[42]));
  CHECK(!std::isnan(cv[43]));
  CHECK_NEAR(cv[63], 12.27, 1e-5);
  cover(r, 2, cv, 64);  // temp.ext only in the last step
  CHECK(std::isnan(cv[0]));
  CHECK_NEAR(cv[63], 21.7, 1e-5);
  cover(r, 7, cv, 64);  // no such channel: all NaN
  CHECK(std::isnan(cv[10]));

  const std::vector<uint8_t> big = kind2_part(640);
  MemorySource sb(big.data(), big.size());
  REQUIRE(r.open(sb));
  cover(r, 0, cv, 64);
  CHECK_NEAR(cv[0], 4.5, 1e-6);
  CHECK_NEAR(cv[63], 634.5, 1e-6);

  const std::vector<uint8_t> k1 = kind1_part(6400);
  MemorySource s1(k1.data(), k1.size());
  REQUIRE(r.open(s1));
  cover(r, 0, cv, 64);
  CHECK_NEAR(cv[0], 49.5, 1e-3);  // records 0..99 in the first 1/64 of the time
  bool rising = true;
  for (int p = 1; p < 64; ++p) rising = rising && cv[p] > cv[p - 1];
  CHECK(rising);
}

TEST(read_errors_are_bad_records) {
  const std::vector<uint8_t> file = samples::sample_rec();
  ShortSource src(file, kHeaderSize + 2 * 40);  // the card fails after record 1
  RecReader r;
  REQUIRE(r.open(src));
  CHECK_EQ(r.record_count(), 6u);
  Record rec;
  CHECK(r.read(1, rec));
  CHECK(!r.read(2, rec));
  CHECK_EQ(scan_part(r).bad_records, 4u);
}

TEST(parts_on_the_time_line) {
  CHECK_EQ(part_t0_ms(true, 1000, 1000, 0, 0), 0);
  // With the clock: placed by the real start, the restart gap in between.
  CHECK_EQ(part_t0_ms(false, 1766239380000, 1766239380000 + 7200000, 0, 3600000), 7200000);
  // Without a clock: right after the previous part.
  CHECK_EQ(part_t0_ms(false, 0, 1766239380000, 0, 3600000), 3600000);
  CHECK_EQ(part_t0_ms(false, 1766239380000, 0, 100, 3600000), 3600100);
  // A clock set back never places a part before the end of the previous one.
  CHECK_EQ(part_t0_ms(false, 1766239380000, 1766239380000 + 1000, 0, 3600000), 3600000);
}
