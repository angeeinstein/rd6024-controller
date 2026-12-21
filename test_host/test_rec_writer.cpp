// The time-step folder (rec_writer.h): kind 1 and kind 2 records, gaps, long gaps in batches,
// late readings, NaN handling, the flush rule, and the golden files in tools/tests/data/.
#include <cmath>
#include <limits>
#include <vector>

#include "rec_format.h"
#include "rec_samples.h"
#include "rec_writer.h"
#include "testing.h"

using namespace rdc::rec;
using samples::Reading;

namespace {

const float kNaN = std::numeric_limits<float>::quiet_NaN();

Reading reading(int64_t t, float v, float i) {
  Reading r;
  r.t = t;
  for (size_t c = 0; c < kChannelCount; ++c) r.fresh[c] = true;
  r.v[kOutV] = v;
  r.v[kOutI] = i;
  return r;
}

RecWriter::Config steps(const uint8_t* ch, size_t n, uint32_t step_ms = 1000, int64_t start = 0) {
  RecWriter::Config c;
  c.kind = Kind::steps;
  c.step_ms = step_ms;
  c.start_boot_ms = start;
  c.channels = ch;
  c.channel_count = n;
  return c;
}

StepRecord step_at(const std::vector<uint8_t>& body, size_t n, size_t index) {
  StepRecord r;
  decode_step(body.data() + index * record_size(Kind::steps, n), n, r);
  return r;
}

}  // namespace

TEST(golden_sample_rec_is_byte_exact) {
  samples::WriterStats st;
  const std::vector<uint8_t> file = samples::sample_rec(&st);
  CHECK_EQ(file.size(), 512u + 6u * 40u);
  CHECK_EQ(st.records, 6u);
  CHECK_EQ(st.gaps, 1u);
  CHECK_EQ(st.dropped_old, 1u);
  CHECK_EQ(st.not_a_read, 1u);
  CHECK(samples::golden("sample.rec", file));
}

TEST(golden_sample_r1_and_marks_are_byte_exact) {
  const std::vector<uint8_t> r1 = samples::sample_r1();
  CHECK_EQ(r1.size(), 512u + 10u * 16u);
  CHECK(samples::golden("sample_r1.rec", r1));
  const std::vector<uint8_t> marks = samples::sample_marks();
  CHECK_EQ(marks.size(), 5u * 256u);
  CHECK(samples::golden("sample_marks.bin", marks));
}

TEST(sample_rec_holds_the_expected_numbers) {
  const std::vector<uint8_t> file = samples::sample_rec();
  const std::vector<uint8_t> body(file.begin() + 512, file.end());
  const StepRecord s0 = step_at(body, 3, 0);
  CHECK_EQ(s0.count, 5);
  CHECK_EQ(s0.v[0].min, 12.0f);
  CHECK_NEAR(s0.v[0].max, 12.04, 1e-5);
  CHECK_NEAR(s0.v[0].mean, 12.02, 1e-5);
  CHECK(std::isnan(s0.v[2].mean));  // temp.ext missing: NaN, never 0
  const StepRecord s1 = step_at(body, 3, 1);
  CHECK_EQ(s1.count, 5);  // the read without a current still counts
  CHECK_NEAR(s1.v[1].mean, (0.505 + 0.506 + 0.508 + 0.509) / 4, 1e-6);
  CHECK_NEAR(s1.v[0].max, 12.09, 1e-5);  // the late 99 V reading was dropped
  const StepRecord s3 = step_at(body, 3, 3);
  CHECK_EQ(s3.count, 0);
  CHECK(std::isnan(s3.v[0].min));
  const StepRecord s4 = step_at(body, 3, 4);
  CHECK_EQ(s4.count, 5);  // the reading without fresh values is not a read
  const StepRecord s5 = step_at(body, 3, 5);
  CHECK_NEAR(s5.v[2].min, 21.5, 1e-5);
  CHECK_NEAR(s5.v[2].mean, 21.7, 1e-5);
  CHECK_NEAR(s5.v[2].max, 21.9, 1e-5);
}

TEST(kind1_records_are_relative_and_in_order) {
  std::vector<uint8_t> buf(kMinWriterBuffer);
  RecWriter w(buf.data(), buf.size());
  const uint8_t ch[2] = {kOutV, kOutI};
  RecWriter::Config c;
  c.kind = Kind::readings;
  c.start_boot_ms = 10000;
  c.channels = ch;
  c.channel_count = 2;
  REQUIRE(w.begin(c));
  Reading r = reading(10200, 3.0f, 0.25f);
  CHECK(w.add(r.t, r.v, r.fresh) == AddResult::ok);
  r.t = 10100;  // older than the last reading
  CHECK(w.add(r.t, r.v, r.fresh) == AddResult::dropped_old);
  r.t = 9000;  // before the part
  CHECK(w.add(r.t, r.v, r.fresh) == AddResult::dropped_old);
  r.t = 10200;  // the same time is in order
  r.fresh[kOutI] = false;
  CHECK(w.add(r.t, r.v, r.fresh) == AddResult::ok);
  Reading none;
  none.t = 10400;
  CHECK(w.add(none.t, none.v, none.fresh) == AddResult::not_a_read);
  r.t = 10000 + 4294967295LL;  // 2^32 - 1 ms after the start: still fits
  Reading far = r;
  far.t = 10000 + 4294967296LL;  // 2^32 ms: the next part
  CHECK(w.add(far.t, far.v, far.fresh) == AddResult::part_full);
  CHECK_EQ(w.dropped_old(), 2u);
  CHECK_EQ(w.not_a_read(), 1u);
  CHECK_EQ(w.records(), 2u);
  CHECK_EQ(w.pending(), 32u);
  CHECK(!w.begin_next_part(far.t));  // not before the part is closed
  ReadingRecord a, b;
  REQUIRE(decode_reading(w.data(), 2, a));
  REQUIRE(decode_reading(w.data() + 16, 2, b));
  CHECK_EQ(a.t_ms, 200u);
  CHECK_EQ(a.v[1], 0.25f);
  CHECK(std::isnan(b.v[1]));  // not fresh: NaN
  CHECK_EQ(w.length_ms(), 200);
  const FlushChunk f = w.flush(true, 20000);
  CHECK(f.done);
  CHECK(w.closed());
  CHECK(w.add(r.t, r.v, r.fresh) == AddResult::closed);
}

TEST(fresh_nan_and_stale_values_are_missing) {
  std::vector<uint8_t> buf(kMinWriterBuffer);
  RecWriter w(buf.data(), buf.size());
  const uint8_t ch[2] = {kOutV, kTempExt};
  REQUIRE(w.begin(steps(ch, 2)));
  Reading r = reading(100, 0.0f, 0.0f);  // a real 0 V stays 0
  r.v[kTempExt] = kNaN;                  // fresh but NaN (no probe)
  w.add(r.t, r.v, r.fresh);
  r.t = 300;
  r.v[kTempExt] = 25.0f;
  r.fresh[kTempExt] = false;  // stale
  w.add(r.t, r.v, r.fresh);
  w.flush(true, 1000);
  StepRecord s;
  REQUIRE(decode_step(w.data(), 2, s));
  CHECK_EQ(s.count, 2);
  CHECK_EQ(s.v[0].mean, 0.0f);
  CHECK(std::isnan(s.v[1].mean));
  CHECK(std::isnan(s.v[1].min));
}

TEST(first_steps_without_reading_are_gaps) {
  std::vector<uint8_t> buf(kMinWriterBuffer);
  RecWriter w(buf.data(), buf.size());
  const uint8_t ch[1] = {kOutV};
  REQUIRE(w.begin(steps(ch, 1, 1000, 5000)));
  CHECK_EQ(w.length_ms(), 0);
  Reading r = reading(7500, 1.0f, 0.0f);  // step 2
  CHECK(w.add(r.t, r.v, r.fresh) == AddResult::ok);
  CHECK_EQ(w.records(), 2u);  // steps 0 and 1: gaps
  CHECK_EQ(w.gap_records(), 2u);
  CHECK_EQ(w.length_ms(), 3000);
  r.t = 6999;  // step 1: older than the current step
  CHECK(w.add(r.t, r.v, r.fresh) == AddResult::dropped_old);
  // The part ends 5.2 s after its start: step 2 as it is, then steps 3, 4 and 5 (which begins
  // before the end) as gaps.
  const FlushChunk f = w.flush(true, 10200);
  CHECK(f.done);
  CHECK_EQ(w.records(), 6u);
  CHECK_EQ(w.gap_records(), 5u);
  CHECK_EQ(w.length_ms(), 6000);
  StepRecord s;
  REQUIRE(decode_step(w.data() + 2 * 16, 1, s));
  CHECK_EQ(s.count, 1);
  // An end at exactly a step boundary does not add the step that begins there.
  REQUIRE(w.begin(steps(ch, 1, 1000, 0)));
  w.add(500, r.v, r.fresh);
  w.flush(true, 2000);
  CHECK_EQ(w.records(), 2u);
}

TEST(long_gap_comes_in_bounded_batches) {
  const size_t n = 9;
  const size_t rs = record_size(Kind::steps, n);  // 112
  std::vector<uint8_t> buf(kMinWriterBuffer);
  RecWriter w(buf.data(), buf.size());
  const uint8_t ch[9] = {0, 1, 2, 3, 4, 5, 6, 7, 8};
  REQUIRE(w.begin(steps(ch, n)));
  std::vector<uint8_t> file;
  Reading r = reading(100, 1.0f, 2.0f);
  CHECK(w.add(r.t, r.v, r.fresh) == AddResult::ok);
  // 10 minutes without a reading: 599 gap records are owed.
  r.t = 600 * 1000 + 100;
  CHECK(w.add(r.t, r.v, r.fresh) == AddResult::ok);
  CHECK(w.pending() <= buf.size());
  CHECK(w.owed_gaps() > 0u);
  CHECK(w.should_flush(r.t));
  // A reading of the next step must wait until the gaps are out.
  Reading next = reading(601 * 1000 + 100, 3.0f, 4.0f);
  CHECK(w.add(next.t, next.v, next.fresh) == AddResult::busy);
  size_t batches = 0;
  size_t biggest = 0;
  while (w.should_flush(r.t)) {
    if (w.pending() > biggest) biggest = w.pending();
    samples::drain(w, file);
    ++batches;
  }
  CHECK(batches >= 15u);  // 600 x 112 B through a 4.2 KB buffer; the rest goes at the end
  CHECK(biggest <= buf.size());
  CHECK_EQ(w.owed_gaps(), 0u);
  CHECK(w.add(next.t, next.v, next.fresh) == AddResult::ok);
  samples::finish(w, 602 * 1000, file);
  CHECK_EQ(file.size(), 602u * rs);
  CHECK_EQ(step_at(file, n, 0).count, 1);
  for (size_t k = 1; k < 600; ++k) {
    if (step_at(file, n, k).count != 0) {
      CHECK(false);
      break;
    }
  }
  CHECK_EQ(step_at(file, n, 600).count, 1);
  CHECK_EQ(step_at(file, n, 600).v[0].mean, 1.0f);
  CHECK_EQ(step_at(file, n, 601).v[0].mean, 3.0f);
  CHECK_EQ(w.gap_records(), 599u);
}

TEST(close_after_a_long_silence_comes_in_batches) {
  std::vector<uint8_t> buf(kMinWriterBuffer);
  RecWriter w(buf.data(), buf.size());
  const uint8_t ch[9] = {0, 1, 2, 3, 4, 5, 6, 7, 8};
  REQUIRE(w.begin(steps(ch, 9)));
  Reading r = reading(100, 1.0f, 2.0f);
  w.add(r.t, r.v, r.fresh);
  FlushChunk f = w.flush(true, 3600 * 1000);  // an hour later
  CHECK(!f.done);
  CHECK(f.size <= buf.size());
  std::vector<uint8_t> file;
  for (;;) {
    file.insert(file.end(), f.data, f.data + f.size);
    w.consume(f.size);
    if (f.done) break;
    f = w.flush(true, 3600 * 1000);
  }
  CHECK_EQ(file.size(), 3600u * 112u);
  CHECK(w.closed());
}

TEST(flush_rule_4kb_or_30s) {
  std::vector<uint8_t> buf(8192);
  RecWriter w(buf.data(), buf.size());
  const uint8_t ch[1] = {kOutV};
  REQUIRE(w.begin(steps(ch, 1)));  // 16 B records
  Reading r = reading(0, 1.0f, 0.0f);
  w.add(r.t, r.v, r.fresh);
  CHECK(!w.should_flush(0));
  r.t = 1000;
  w.add(r.t, r.v, r.fresh);  // closes step 0: 16 B pending, whose reading (t = 0) is not on the flash
  CHECK_EQ(w.pending(), 16u);
  CHECK(!w.should_flush(29999));
  CHECK(w.should_flush(30000));
  CHECK(!w.provisional_due(30000));  // the open step's reading (t = 1000) is younger
  w.consume(w.pending());
  CHECK(!w.should_flush(100000));
  CHECK(!w.provisional_due(30999));
  CHECK(w.provisional_due(31000));  // no reading for 30 s: the open step would go out as it stands
  // 4096 B: 256 records of 16 B.
  for (int k = 2; k <= 257; ++k) {
    r.t = 1000 * k;
    w.add(r.t, r.v, r.fresh);
  }
  CHECK_EQ(w.pending(), 4096u);
  CHECK(w.should_flush(257000));
  // Writing whole blocks: with a file of 512 + 40 B, 4096 - 552 B reach the boundary.
  CHECK_EQ(w.block_aligned(552), 4096u - 552u);
  // LittleFS's block 1 holds 4,092 bytes (one pointer): from 4,096 the cut is at 8,188, not 8,192.
  CHECK_EQ(w.block_aligned(4096), 4092u);
  CHECK_EQ(w.block_aligned(8000), 188u);  // 8,188 is reached; 12,276 is not
  w.consume(100);
  CHECK_EQ(w.block_aligned(0), 3996u);  // below a block: all of it
  CHECK_EQ(w.pending(), 3996u);
  // The rest's age for the 30 s rule: the bytes hold the readings from t = 1 s to 256 s (each
  // step's reading, made pending when the next one came, up to 257 s); 100 of 4,096 written moves
  // its start by 256 s x 100 / 4,096 = 6.25 s, to 7.25 s.
  CHECK(!w.should_flush(37249));
  CHECK(w.should_flush(37250));
}

TEST(begin_refuses_bad_configs) {
  std::vector<uint8_t> small(kMinWriterBuffer - 1);
  RecWriter a(small.data(), small.size());
  const uint8_t ch[2] = {kOutV, 9};
  CHECK(!a.begin(steps(ch, 1)));
  std::vector<uint8_t> buf(kMinWriterBuffer);
  RecWriter w(buf.data(), buf.size());
  CHECK(!w.begin(steps(ch, 2)));      // channel 9 does not exist
  CHECK(!w.begin(steps(ch, 0)));      // no channel
  CHECK(!w.begin(steps(ch, 1, 0)));   // step 0
  CHECK(w.add(0, nullptr, nullptr) == AddResult::closed);
  CHECK(w.begin(steps(ch, 1)));
}

TEST(sample_counts_saturate_at_u16) {
  std::vector<uint8_t> buf(kMinWriterBuffer);
  RecWriter w(buf.data(), buf.size());
  const uint8_t ch[1] = {kOutV};
  REQUIRE(w.begin(steps(ch, 1, 100000)));
  Reading r = reading(0, 1.0f, 0.0f);
  for (int k = 0; k < 70000; ++k) w.add(k, r.v, r.fresh);
  w.flush(true, 50000);
  StepRecord s;
  REQUIRE(decode_step(w.data(), 1, s));
  CHECK_EQ(s.count, 65535);
}

TEST(kind1_part_full_starts_the_next_part) {
  std::vector<uint8_t> buf(kMinWriterBuffer);
  RecWriter w(buf.data(), buf.size());
  const uint8_t ch[1] = {kOutV};
  RecWriter::Config c;
  c.kind = Kind::readings;
  c.start_boot_ms = 5000;
  c.channels = ch;
  c.channel_count = 1;
  REQUIRE(w.begin(c));
  std::vector<uint8_t> part1, part2;
  Reading r = reading(5000 + kMaxReadingsPartMs, 1.0f, 0.0f);  // the last ms of part 1
  CHECK(w.add(r.t, r.v, r.fresh) == AddResult::ok);
  Reading next = reading(r.t + 200, 2.0f, 0.0f);
  CHECK(w.add(next.t, next.v, next.fresh) == AddResult::part_full);
  CHECK_EQ(w.records(), 1u);  // nothing taken
  // The recorder closes part 1, starts part 2 at that reading and gives it again.
  samples::finish(w, next.t, part1);
  CHECK_EQ(part1.size(), 12u);  // one record of 8 + 4 bytes
  REQUIRE(w.closed());
  REQUIRE(w.begin_next_part(next.t));
  PartHeader h1;
  h1.kind = Kind::readings;
  h1.part = 1;
  h1.start_boot_ms = 5000;
  h1.start_unix_ms = 1766239380000;
  const PartHeader h2 = RecWriter::next_part_header(h1, next.t);
  CHECK_EQ(h2.part, 2u);
  CHECK_EQ(h2.start_boot_ms, next.t);
  CHECK_EQ(h2.start_unix_ms, 1766239380000 + (next.t - 5000));
  h1.start_unix_ms = 0;  // no clock: stays 0
  CHECK_EQ(RecWriter::next_part_header(h1, next.t).start_unix_ms, 0);
  CHECK(w.add(next.t, next.v, next.fresh) == AddResult::ok);
  samples::drain(w, part2);
  ReadingRecord rr;
  REQUIRE(decode_reading(part2.data(), 1, rr));
  CHECK_EQ(rr.t_ms, 0u);  // the new part's time 0
  CHECK_EQ(rr.v[0], 2.0f);
  CHECK(w.kind() == Kind::readings);
  // The same channels, and the counters begin again.
  CHECK_EQ(w.records(), 1u);
  CHECK_EQ(w.dropped_old(), 0u);
}

TEST(begin_next_part_waits_for_the_close_and_the_write) {
  std::vector<uint8_t> buf(kMinWriterBuffer);
  RecWriter w(buf.data(), buf.size());
  const uint8_t ch[1] = {kOutV};
  REQUIRE(w.begin(steps(ch, 1)));
  Reading r = reading(100, 1.0f, 0.0f);
  w.add(r.t, r.v, r.fresh);
  CHECK(!w.begin_next_part(5000));  // open
  w.flush(true, 1000);
  CHECK(!w.begin_next_part(5000));  // closed, but its record is not written yet
  w.consume(w.pending());
  CHECK(w.begin_next_part(5000));
  CHECK(w.add(5100, r.v, r.fresh) == AddResult::ok);
  CHECK_EQ(w.length_ms(), 1000);
}

// ---- the live gap counters equal what scan_part finds in the bytes ----------------------------------

#include "rec_reader.h"

namespace {

// Writes everything the writer emits into a part file (header + records).
struct Sink {
  std::vector<uint8_t> file;
  void take(RecWriter& w) {
    file.insert(file.end(), w.data(), w.data() + w.pending());
    w.consume(w.pending());
  }
};

PartStats scan(Kind kind, const uint8_t* ch, size_t n, uint32_t step, std::vector<uint8_t> body) {
  PartHeader h;
  h.kind = kind;
  h.step_ms = kind == Kind::steps ? step : 0;
  std::vector<uint8_t> file(512);
  const bool ok = set_channels(h, ch, n) && encode_header(h, file.data());
  CHECK(ok);
  file.insert(file.end(), body.begin(), body.end());
  MemorySource src(file.data(), file.size());
  RecReader r;
  CHECK(r.open(src));
  return scan_part(r);
}

}  // namespace

TEST(the_live_gap_counters_match_scan_part) {
  const uint8_t ch[] = {kOutV, kOutI};
  uint8_t buf[kMinWriterBuffer + 512];
  // Kind 2 at 1 s: reads in 0..4 s, a silence to 12 s, a step with readings that had no fresh
  // value (a gap too), then reads again; a gap at the start (from 0 to 2 s) as well.
  RecWriter w(buf, sizeof buf);
  REQUIRE(w.begin(steps(ch, 2)));
  Sink s;
  for (int64_t t = 2000; t < 5000; t += 200) {
    const Reading r = reading(t, 12, 1);
    while (w.add(t, r.v, r.fresh) == AddResult::busy) s.take(w);
  }
  Reading none = reading(12100, 12, 1);
  for (bool& f : none.fresh) f = false;
  while (w.add(none.t, none.v, none.fresh) == AddResult::busy) s.take(w);
  for (int64_t t = 13000; t < 16000; t += 200) {
    const Reading r = reading(t, 12, 1);
    while (w.add(t, r.v, r.fresh) == AddResult::busy) s.take(w);
  }
  for (;;) {
    const FlushChunk f = w.flush(true, 16000);
    s.take(w);
    if (f.done) break;
  }
  const PartStats st = scan(Kind::steps, ch, 2, 1000, s.file);
  CHECK_EQ(w.gap_runs(), st.gaps);
  CHECK_EQ(w.gap_ms(), st.gap_ms);
  CHECK_EQ(st.gaps, 2u);        // 0-2 s, and 5-13 s (the step without a fresh value joins it)
  CHECK_EQ(st.gap_ms, 10000);   // 2 + 8 steps
  // Kind 1: a first reading 1.5 s after the start, then 200 ms apart, a hole of 3 s, then on.
  RecWriter k(buf, sizeof buf);
  RecWriter::Config c = steps(ch, 2);
  c.kind = Kind::readings;
  c.step_ms = 0;
  REQUIRE(k.begin(c));
  Sink s1;
  std::vector<int64_t> times = {1500, 1700, 1900, 4900, 5100};
  for (int64_t t : times) {
    const Reading r = reading(t, 5, 0.5f);
    while (k.add(t, r.v, r.fresh) == AddResult::busy) s1.take(k);
  }
  s1.take(k);
  const PartStats st1 = scan(Kind::readings, ch, 2, 0, s1.file);
  CHECK_EQ(k.gap_runs(), st1.gaps);
  CHECK_EQ(k.gap_ms(), st1.gap_ms);
  CHECK_EQ(st1.gaps, 2u);
  CHECK_EQ(st1.gap_ms, (1500 - 200) + (3000 - 200));
}

// The open step's provisional record (recording.md "Writing"): due when the step's oldest reading
// not on the flash is 30 s old, after the pending bytes, not counted in them; written, it resets
// that age, and the closed step's record counts its age from the first reading after it.
TEST(the_open_step_goes_out_provisionally_after_30_s) {
  std::vector<uint8_t> buf(kMinWriterBuffer);
  RecWriter w(buf.data(), buf.size());
  const uint8_t ch[1] = {kOutV};
  REQUIRE(w.begin(steps(ch, 1, 60'000)));
  for (int64_t t = 200; t <= 29'800; t += 200) {
    Reading r = reading(t, static_cast<float>(t) / 1000.0f, 0.0f);
    REQUIRE(w.add(r.t, r.v, r.fresh) == AddResult::ok);
  }
  CHECK(!w.provisional_due(30'199));
  CHECK(w.provisional_due(30'200));
  CHECK(!w.should_flush(30'200));  // nothing pending
  FlushChunk p = w.provisional();
  REQUIRE(p.size == record_size(Kind::steps, 1));
  CHECK_EQ(w.pending(), 0u);
  StepRecord s;
  REQUIRE(decode_step(p.data, 1, s));
  CHECK_EQ(s.count, 149);  // 0.2 ... 29.8 s
  CHECK_NEAR(s.v[0].min, 0.2, 1e-5);
  CHECK_NEAR(s.v[0].max, 29.8, 1e-5);
  w.consume_provisional();
  CHECK(!w.provisional_due(100'000));  // every reading of the step is on the flash
  CHECK_EQ(w.provisional().size, 0u);
  CHECK_EQ(w.records(), 0u);  // not a record of its own
  for (int64_t t = 30'000; t <= 60'000; t += 200) {
    Reading r = reading(t, static_cast<float>(t) / 1000.0f, 0.0f);
    REQUIRE(w.add(r.t, r.v, r.fresh) == AddResult::ok);
  }
  // Step 0 closed at 60 s: its record is pending, aged from 30.0 s (its first reading after the
  // provisional record), not from 60 s.
  CHECK_EQ(w.pending(), record_size(Kind::steps, 1));
  CHECK(!w.should_flush(59'999));
  CHECK(w.should_flush(60'000));
  REQUIRE(decode_step(w.data(), 1, s));
  CHECK_EQ(s.count, 299);
  // The provisional record of step 1 comes after the pending bytes.
  CHECK(!w.provisional_due(89'999));
  CHECK(w.provisional_due(90'000));
  p = w.provisional();
  CHECK_EQ(p.size, 2 * record_size(Kind::steps, 1));
  CHECK_EQ(w.pending(), record_size(Kind::steps, 1));
  REQUIRE(decode_step(p.data + record_size(Kind::steps, 1), 1, s));
  CHECK_EQ(s.count, 1);  // the reading at 60 s
  w.consume_provisional();
  CHECK_EQ(w.pending(), 0u);
  // The end closes the open step for real.
  std::vector<uint8_t> file;
  samples::finish(w, 70'000, file);
  CHECK_EQ(file.size(), record_size(Kind::steps, 1));
  CHECK_EQ(w.records(), 2u);
}

// Short steps with a reading every 200 ms never have an open step 30 s old; "every reading" has no
// open step at all.
TEST(short_steps_and_every_reading_have_no_provisional_record) {
  std::vector<uint8_t> buf(kMinWriterBuffer);
  RecWriter w(buf.data(), buf.size());
  const uint8_t ch[1] = {kOutV};
  REQUIRE(w.begin(steps(ch, 1, 1000)));
  std::vector<uint8_t> file;
  for (int64_t t = 200; t <= 300'000; t += 200) {
    samples::add(w, reading(t, 1.0f, 0.0f), file);
    CHECK(!w.provisional_due(t));
  }
  RecWriter::Config c;
  c.kind = Kind::readings;
  c.channels = ch;
  c.channel_count = 1;
  REQUIRE(w.begin(c));
  Reading r = reading(200, 1.0f, 0.0f);
  REQUIRE(w.add(r.t, r.v, r.fresh) == AddResult::ok);
  CHECK(!w.provisional_due(1'000'000));
  CHECK_EQ(w.provisional().size, 0u);
  CHECK(w.should_flush(30'200));
}
