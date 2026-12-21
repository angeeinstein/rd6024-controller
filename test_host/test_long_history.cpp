// The long history (long_history.h): folding into 1-min buckets, the 10-min tier, the write
// queue and slot wrap, the pre-clock hold and its 60-min drop, tier selection and reading back.
#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

#include "long_history.h"
#include "rec_format.h"
#include "testing.h"

using namespace rdc::rec;

namespace {

const float kNaN = std::numeric_limits<float>::quiet_NaN();
constexpr uint32_t kM0 = 29437320;  // a Unix minute that starts a 10-min bucket
constexpr int64_t kOffset = static_cast<int64_t>(kM0) * 60000;  // boot 0 = minute kM0

struct In {
  float v[kChannelCount];
  bool fresh[kChannelCount];
};

In full(float v, float i, bool on) {
  In r;
  for (size_t c = 0; c < kChannelCount; ++c) {
    r.v[c] = 0.0f;
    r.fresh[c] = true;
  }
  r.v[kOutV] = v;
  r.v[kOutI] = i;
  r.v[kOutP] = v * i;
  r.v[kOutOn] = on ? 1.0f : 0.0f;
  r.v[kTempInt] = 30.0f;
  r.v[kTempExt] = kNaN;
  r.fresh[kTempExt] = false;
  return r;
}

// Readings every 200 ms in [from, to): out1.v 12 V, out1.i 1 A, on.
void feed(LongHistory& h, int64_t from, int64_t to) {
  In r = full(12.0f, 1.0f, true);
  for (int64_t t = from; t < to; t += 200) h.add(t, r.v, r.fresh);
}

LongRecord pending_record(const LongHistory& h, size_t i) {
  LongRecord r;
  decode_long_record(h.pending_at(i).bytes.data(), r);
  return r;
}

// The long history's files in memory, made as the firmware makes them (zeros), and written the
// way the firmware writes them: plan_flush, read the span when needed, fill, then consume_file.
struct MemLong final : LongSource {
  std::vector<uint8_t> header = std::vector<uint8_t>(kLongHeaderSize, 0);
  std::vector<std::vector<uint8_t>> fine, coarse;
  int writes = 0;  // one per file per flush
  int reads = 0;   // read_first spans
  int cursor_reads = 0;
  bool fail_coarse = false;

  MemLong() {
    encode_long_header(header.data());
    for (uint32_t k = 0; k < kLongFineFiles; ++k) fine.emplace_back(long_file_bytes(LongTier::fine, k), 0);
    for (uint32_t k = 0; k < kLongCoarseFiles; ++k) coarse.emplace_back(long_file_bytes(LongTier::coarse, k), 0);
  }
  std::vector<uint8_t>& file(LongTier t, uint32_t k) { return t == LongTier::fine ? fine[k] : coarse[k]; }
  uint8_t* slot(LongTier t, uint32_t minute) {
    const LongPos p = long_pos(t, minute);
    return file(t, p.file).data() + p.offset;
  }
  size_t read(LongTier tier, uint32_t k, uint32_t offset, uint8_t* buf, size_t len) override {
    ++cursor_reads;
    const std::vector<uint8_t>& f = file(tier, k);
    if (offset >= f.size()) return 0;
    const size_t n = std::min(len, f.size() - offset);
    std::copy(f.begin() + offset, f.begin() + offset + static_cast<std::ptrdiff_t>(n), buf);
    return n;
  }
  // One flush; false when a file "failed" (fail_coarse) and kept its records.
  bool flush(LongHistory& h) {
    LongFileWrite w[kLongQueue];
    const size_t n = h.plan_flush(w, kLongQueue);
    bool ok = true;
    for (size_t k = 0; k < n; ++k) {
      if (fail_coarse && w[k].tier == LongTier::coarse) {
        ok = false;
        continue;
      }
      std::vector<uint8_t>& f = file(w[k].tier, w[k].file);
      std::vector<uint8_t> span(w[k].end - w[k].begin, 0xEE);
      if (w[k].read_first) {
        ++reads;
        std::copy(f.begin() + w[k].begin, f.begin() + w[k].end, span.begin());
      }
      h.fill(w[k], span.data());
      std::copy(span.begin(), span.end(), f.begin() + w[k].begin);
      ++writes;
      h.consume_file(w[k].tier, w[k].file);
    }
    return ok;
  }
};

void write_out(LongHistory& h, MemLong& files) {
  REQUIRE(files.flush(h));
  CHECK_EQ(h.pending(), 0u);
}

}  // namespace

TEST(a_minute_folds_into_one_record) {
  LongHistory h;
  h.set_clock(kOffset);
  for (int k = 0; k < 300; ++k) {
    In r = full(12.0f + (k % 3) * 0.1f, 1.0f + (k % 2) * 0.5f, k < 150);
    if (k == 7) r.fresh[kOutV] = false;  // a stale voltage is left out, not 0
    h.add(static_cast<int64_t>(k) * 200, r.v, r.fresh);
  }
  CHECK_EQ(h.pending(), 0u);  // the minute is still open
  h.add(60000, full(1, 1, true).v, full(1, 1, true).fresh);  // the next minute closes it
  REQUIRE(h.pending() == 1u);
  CHECK(h.pending_at(0).pos.tier == LongTier::fine);
  CHECK_EQ(h.pending_at(0).pos.file, long_pos(LongTier::fine, kM0).file);
  CHECK_EQ(h.pending_at(0).pos.offset, long_pos(LongTier::fine, kM0).offset);
  const LongRecord r = pending_record(h, 0);
  CHECK_EQ(r.unix_minute, kM0);
  CHECK_EQ(r.count, 300);
  CHECK_NEAR(r.f[kLVMin], 12.0, 1e-6);
  CHECK_NEAR(r.f[kLVMax], 12.2, 1e-5);
  CHECK_NEAR(r.f[kLIMin], 1.0, 1e-6);
  CHECK_NEAR(r.f[kLIMax], 1.5, 1e-6);
  CHECK_NEAR(r.f[kLIMean], 1.25, 1e-6);
  CHECK_NEAR(r.f[kLOnMean], 0.5, 1e-6);
  CHECK_NEAR(r.f[kLTempIntMean], 30.0, 1e-6);
  CHECK(std::isnan(r.f[kLTempExtMean]));  // no probe: missing
  CHECK(r.f[kLPMax] >= r.f[kLPMean]);
  CHECK(!h.due());
}

TEST(ten_minutes_make_ten_fine_and_one_coarse_record) {
  LongHistory h;
  h.set_clock(kOffset);
  feed(h, 0, 10 * 60000);
  // Minute 9 closes with the first reading of minute 10, and with it the 10-min bucket.
  CHECK(!h.due());
  In r = full(12.0f, 1.0f, true);
  h.add(10 * 60000, r.v, r.fresh);
  CHECK(h.due());
  REQUIRE(h.pending() == 11u);
  // kM0 is fine slot 840 (file 10, slots 780..857): the ten fine records are one write to one
  // file, the coarse record (slot 1812: file 23) one write to another, and nothing needs reading
  // first.
  CHECK_EQ(long_slot(LongTier::fine, kM0), 840u);
  LongFileWrite w[4];
  REQUIRE(h.plan_flush(w, 4) == 2u);
  CHECK(w[0].tier == LongTier::fine);
  CHECK_EQ(w[0].file, 10u);
  CHECK_EQ(w[0].begin, 60u * 52u);
  CHECK_EQ(w[0].end, 70u * 52u);
  CHECK(!w[0].read_first);
  CHECK(w[1].tier == LongTier::coarse);
  CHECK_EQ(w[1].file, 23u);
  CHECK_EQ(w[1].begin, 18u * 52u);
  CHECK_EQ(w[1].end, 19u * 52u);
  CHECK(!w[1].read_first);
  const LongWrite& c = h.pending_at(10);
  CHECK(c.pos.tier == LongTier::coarse);
  CHECK_EQ(c.pos.file, long_pos(LongTier::coarse, kM0).file);
  CHECK_EQ(c.pos.offset, long_pos(LongTier::coarse, kM0).offset);
  LongRecord cr;
  REQUIRE(decode_long_record(c.bytes.data(), cr));
  CHECK_EQ(cr.unix_minute, kM0);
  CHECK_EQ(cr.count, 3000);
  CHECK_NEAR(cr.f[kLVMean], 12.0, 1e-6);
  h.consume(11);
  CHECK(!h.due());
  CHECK_EQ(h.pending(), 0u);
}

TEST(fine_slots_wrap_at_two_days) {
  const uint32_t m = 2880u * 10222u - 3u;  // 3 minutes before the fine ring wraps
  LongHistory h;
  h.set_clock(static_cast<int64_t>(m) * 60000);
  feed(h, 0, 6 * 60000 + 200);
  REQUIRE(h.pending() >= 6u);
  // m .. m+2 are the last three slots (the last fine file, 72 slots), m+3 .. is slot 0 again.
  CHECK_EQ(long_slot(LongTier::fine, m + 2), 2879u);
  CHECK_EQ(long_slot(LongTier::fine, m + 3), 0u);
  CHECK_EQ(h.pending_at(0).pos.file, 36u);
  CHECK_EQ(h.pending_at(0).pos.offset, 69u * 52u);
  // m + 2 ends a 10-min bucket (m % 10 == 7): its coarse record comes next in the queue.
  CHECK(h.pending_at(3).pos.tier == LongTier::coarse);
  CHECK(h.pending_at(4).pos.tier == LongTier::fine);
  CHECK_EQ(h.pending_at(4).pos.file, 0u);
  CHECK_EQ(h.pending_at(4).pos.offset, 0u);
  // The write splits at the wrap: two fine files and one coarse file.
  LongFileWrite w[8];
  REQUIRE(h.plan_flush(w, 8) == 3u);
  CHECK_EQ(w[0].file, 36u);
  CHECK_EQ(w[0].begin, 69u * 52u);
  CHECK_EQ(w[0].end, 72u * 52u);  // the end of the last file
  CHECK(w[1].tier == LongTier::coarse);
  CHECK_EQ(w[2].file, 0u);
  CHECK_EQ(w[2].begin, 0u);
}

TEST(a_minute_without_status_reads_is_written_as_no_data) {
  LongHistory h;
  h.set_clock(kOffset);
  In none = full(0, 0, false);
  for (size_t c = 0; c < kChannelCount; ++c) none.fresh[c] = false;
  for (int64_t t = 0; t < 60000; t += 200) h.add(t, none.v, none.fresh);
  feed(h, 60000, 60200);
  REQUIRE(h.pending() == 1u);
  const LongRecord r = pending_record(h, 0);
  CHECK_EQ(r.count, 0);
  CHECK(std::isnan(r.f[kLVMean]));
  // A minute without any reading at all is not written.
  feed(h, 5 * 60000, 5 * 60000 + 200);
  CHECK_EQ(h.pending(), 2u);
  CHECK_EQ(pending_record(h, 1).unix_minute, kM0 + 1);
}

TEST(pre_clock_buckets_are_held_and_converted) {
  LongHistory h;
  feed(h, 0, 30 * 60000 + 200);  // 30 min without a clock: 30 closed buckets, one open
  CHECK_EQ(h.pending(), 0u);
  CHECK_EQ(h.held(), 30u);
  LongRecord r;
  CHECK(!h.find(LongTier::fine, kM0, r));  // nothing has a Unix time yet
  // The clock: boot 0 was kM0 + 40 s, so every bucket moves to the nearest minute, kM0 + 1.
  h.set_clock(kOffset + 40000);
  CHECK_EQ(h.held(), 0u);
  CHECK(h.due());
  REQUIRE(h.pending() == 30u + 3u);  // 30 fine, and the 10-min buckets kM0 .. kM0 + 20
  size_t fine = 0, coarse = 0;
  uint32_t first_fine = 0;
  for (size_t i = 0; i < h.pending(); ++i) {
    const bool is_coarse = h.pending_at(i).pos.tier == LongTier::coarse;
    const LongRecord p = pending_record(h, i);
    if (is_coarse) {
      ++coarse;
    } else {
      if (fine == 0) first_fine = p.unix_minute;
      ++fine;
      CHECK_EQ(p.count, 300);
    }
  }
  CHECK_EQ(fine, 30u);
  CHECK_EQ(coarse, 3u);
  CHECK_EQ(first_fine, kM0 + 1);
  CHECK_EQ(h.dropped(), 0u);
  // The open bucket (boot minute 30) is now kM0 + 31; the next readings fold into it.
  h.consume(h.pending());
  feed(h, 30 * 60000 + 200, 31 * 60000 + 30000);
  REQUIRE(h.pending() >= 1u);
  CHECK_EQ(pending_record(h, 0).unix_minute, kM0 + 31);
  // 20 s past the minute rounds down.
  LongHistory g;
  feed(g, 0, 60000 + 200);
  g.set_clock(kOffset + 20000);
  REQUIRE(g.pending() >= 1u);
  CHECK_EQ(pending_record(g, 0).unix_minute, kM0);
}

TEST(pre_clock_hold_drops_buckets_older_than_60_min) {
  LongHistory h;
  feed(h, 0, 90 * 60000 + 200);  // 90 closed buckets
  CHECK_EQ(h.held(), 60u);
  CHECK_EQ(h.dropped(), 30u);
  h.set_clock(kOffset);
  REQUIRE(h.pending() > 0u);
  CHECK_EQ(pending_record(h, 0).unix_minute, kM0 + 30);  // the oldest kept
}

TEST(close_all_queues_the_open_buckets) {
  LongHistory h;
  h.set_clock(kOffset);
  feed(h, 0, 3 * 60000 + 30000);
  CHECK_EQ(h.pending(), 3u);
  h.close_all();
  CHECK(h.due());
  REQUIRE(h.pending() == 5u);  // minute 3 (half), and the 10-min bucket so far
  CHECK_EQ(pending_record(h, 3).count, 150);
  CHECK_EQ(pending_record(h, 4).count, 3 * 300 + 150);
}

namespace {

LongRecord find_pending(const LongHistory& h, LongTier tier, uint32_t minute) {
  LongRecord r;
  for (size_t i = 0; i < h.pending(); ++i) {
    const LongPos p = long_pos(tier, minute);
    if (h.pending_at(i).pos.tier != tier || h.pending_at(i).pos.file != p.file ||
        h.pending_at(i).pos.offset != p.offset)
      continue;
    LongRecord x;
    if (decode_long_record(h.pending_at(i).bytes.data(), x) && x.unix_minute == minute) r = x;
  }
  return r;
}

}  // namespace

// The firmware's reboot path (long_history.h, seed()): a clean reboot writes the open buckets
// with close_all(); the new boot reads the current fine and coarse slots back and seeds them.
TEST(seed_after_a_clean_reboot_keeps_every_minute_once) {
  MemLong file;
  LongHistory before;
  before.set_clock(kOffset);
  feed(before, 0, 3 * 60000 + 30000);  // minutes 0..2, and 150 reads of minute 3
  before.close_all();
  write_out(before, file);

  // The new boot: boot time starts at 0 again, 10 s after the last reading.
  const int64_t offset = kOffset + 3 * 60000 + 40000;
  LongHistory after;
  after.set_clock(offset);
  uint32_t m = 0;
  REQUIRE(after.current_minute(0, m));
  CHECK_EQ(m, kM0 + 3);
  CHECK(after.seed_slot(LongTier::fine, file.slot(LongTier::fine, m)));
  CHECK(after.seed_slot(LongTier::coarse, file.slot(LongTier::coarse, m)));
  feed(after, 0, 20000);  // the rest of minute 3: 100 reads
  LongRecord r;
  REQUIRE(after.find(LongTier::fine, kM0 + 3, r));
  CHECK_EQ(r.count, 250);
  REQUIRE(after.find(LongTier::coarse, kM0, r));
  CHECK_EQ(r.count, 3 * 300 + 150 + 100);  // the seeded minute counted once
  feed(after, 20000, 380000 + 200);  // minutes 4..9, then the first read of minute 10
  REQUIRE(after.due());
  CHECK_EQ(find_pending(after, LongTier::fine, kM0 + 3).count, 250);
  const LongRecord c = find_pending(after, LongTier::coarse, kM0);
  CHECK_EQ(c.count, 3 * 300 + 250 + 6 * 300);
  // The 10-min record agrees with its ten 1-min records.
  write_out(after, file);
  uint32_t sum = 0;
  for (uint32_t k = 0; k < 10; ++k) {
    LongRecord f;
    REQUIRE(decode_long_record(file.slot(LongTier::fine, kM0 + k), f));
    CHECK_EQ(f.unix_minute, kM0 + k);
    sum += f.count;
  }
  CHECK_EQ(sum, static_cast<uint32_t>(c.count));
}

TEST(seed_after_a_crash_finds_nothing_to_keep) {
  // A crash: close_all did not run, and the 10-min write was not due. The slots hold nothing for
  // the open buckets: one is blank, the other holds the same minute two days ago.
  MemLong file;
  LongRecord old;
  old.unix_minute = kM0 + 3 - 2880;
  old.count = 5;
  for (auto& f : old.f) f = 99.0f;
  encode_long_record(old, file.slot(LongTier::fine, kM0 + 3));
  LongHistory after;
  after.set_clock(kOffset + 3 * 60000 + 40000);
  uint32_t m = 0;
  REQUIRE(after.current_minute(0, m));
  after.seed_slot(LongTier::fine, file.slot(LongTier::fine, m));  // another minute
  CHECK(!after.seed_slot(LongTier::coarse, file.slot(LongTier::coarse, m)));  // blank
  uint8_t damaged[kLongRecordSize];
  encode_long_record(old, damaged);
  damaged[20] ^= 1;
  CHECK(!after.seed_slot(LongTier::coarse, damaged));  // bad CRC
  feed(after, 0, 380000 + 200);
  const LongRecord f = find_pending(after, LongTier::fine, kM0 + 3);
  CHECK_EQ(f.count, 100);
  CHECK_EQ(f.f[kLVMax], 12.0f);  // nothing of the old 99 V
  CHECK_EQ(find_pending(after, LongTier::coarse, kM0).count, 100 + 6 * 300);
}

TEST(seed_needs_the_clock_and_its_own_minute) {
  LongHistory h;
  uint32_t m = 0;
  CHECK(!h.current_minute(0, m));  // no clock: the slots cannot be found yet
  h.set_clock(kOffset);
  LongRecord seed;
  seed.unix_minute = kM0 + 1;  // a minute that is not the open one
  seed.count = 50;
  for (auto& f : seed.f) f = 1.0f;
  h.seed(LongTier::fine, seed);
  feed(h, 5 * 60000, 7 * 60000 + 200);  // minutes 5 and 6
  CHECK_EQ(find_pending(h, LongTier::fine, kM0 + 5).count, 300);
  CHECK_EQ(find_pending(h, LongTier::fine, kM0 + 6).count, 300);
  CHECK_EQ(h.pending(), 2u);  // the seed was not written anywhere
}

TEST(queue_overflow_drops_the_oldest) {
  LongHistory h;
  h.set_clock(kOffset);
  feed(h, 0, 200 * 60000 + 200);  // never drained: 200 fine + 20 coarse records
  CHECK_EQ(h.pending(), kLongQueue);
  CHECK_EQ(h.dropped(), 200u + 20u - kLongQueue);
}

TEST(find_gives_what_is_not_written_yet) {
  LongHistory h;
  h.set_clock(kOffset);
  feed(h, 0, 2 * 60000 + 30000);
  LongRecord r;
  REQUIRE(h.find(LongTier::fine, kM0 + 1, r));  // in the queue
  CHECK_EQ(r.count, 300);
  REQUIRE(h.find(LongTier::fine, kM0 + 2, r));  // the open minute
  CHECK_EQ(r.count, 150);
  REQUIRE(h.find(LongTier::coarse, kM0, r));    // the open 10-min bucket, with the open minute
  CHECK_EQ(r.count, 750);
  CHECK(!h.find(LongTier::fine, kM0 + 5, r));
}

TEST(tier_selection) {
  const int64_t now = (static_cast<int64_t>(kM0) + 100000) * 60000 + 30000;
  const int64_t now_min = now / 60000;
  const int64_t day = 86400000;
  // The default, the last 2 days: fine, cut to the 2,880 minutes the ring holds.
  LongPlan p = plan_long(now - 2 * day, now, now, 2000);
  CHECK(p.tier == LongTier::fine);
  CHECK_EQ(static_cast<int64_t>(p.first_minute), now_min - 2879);
  CHECK_EQ(p.buckets, 2880u);
  CHECK_EQ(p.per_point, 2u);
  CHECK_EQ(p.points, 1440u);
  CHECK(p.merged);
  // An hour, an hour ago (30 s into a minute): fine, the 61 minutes it touches.
  p = plan_long(now - 2 * 3600000, now - 3600000, now, 2000);
  CHECK(p.tier == LongTier::fine);
  CHECK_EQ(p.buckets, 61u);
  CHECK(!p.merged);
  // Older than 2 days: coarse, 10-min buckets.
  p = plan_long(now - 3 * day, now - 3 * day + 3600000, now, 2000);
  CHECK(p.tier == LongTier::coarse);
  CHECK_EQ(p.bucket_minutes, 10u);
  CHECK_EQ(p.buckets, 7u);  // 30 s into a bucket: the hour touches 7 of them
  CHECK_EQ(p.first_minute % 10, 0u);
  // Longer than 2 days: coarse, cut to the 30 days held.
  p = plan_long(now - 40 * day, now, now, 2000);
  CHECK(p.tier == LongTier::coarse);
  CHECK_EQ(p.buckets, 4320u);
  CHECK_EQ(p.per_point, 3u);
  CHECK_EQ(p.points, 1440u);
  // The future and empty ranges.
  p = plan_long(now, now + day, now, 2000);
  CHECK_EQ(p.buckets, 1u);  // only the current minute
  p = plan_long(now, now, now, 2000);
  CHECK_EQ(p.points, 0u);
}

TEST(reading_back_a_range) {
  MemLong file;
  char err[160];
  REQUIRE(decode_long_header(file.header.data(), file.header.size(), err, sizeof err));
  LongHistory h;
  h.set_clock(kOffset);
  feed(h, 0, 20 * 60000 + 200);  // minutes 0..19 closed
  write_out(h, file);
  // Two days earlier, the same slots held other minutes: they must read as no data.
  LongRecord old;
  old.unix_minute = kM0 + 25 - 2880;
  old.count = 5;
  for (auto& f : old.f) f = 99.0f;
  encode_long_record(old, file.slot(LongTier::fine, kM0 + 25));
  // A damaged slot.
  file.slot(LongTier::fine, kM0 + 4)[10] ^= 0xFF;
  feed(h, 20 * 60000 + 200, 21 * 60000 + 30000);  // minute 20 in the queue, 21 open

  const int64_t now = kOffset + 21 * 60000 + 30000;
  LongPlan p = plan_long(kOffset, kOffset + 30 * 60000, now, 2000);
  CHECK(p.tier == LongTier::fine);
  CHECK_EQ(p.buckets, 22u);  // up to the current minute
  LongCursor c;
  REQUIRE(c.begin(file, &h, p));
  LongRecord r;
  int k = 0;
  int nulls = 0;
  while (c.next(r)) {
    CHECK_EQ(r.unix_minute, kM0 + static_cast<uint32_t>(k));
    if (r.count == 0) ++nulls;
    if (k == 20 || k == 21) CHECK(r.count > 0);  // from RAM
    ++k;
  }
  CHECK_EQ(k, 22);
  CHECK_EQ(nulls, 1);  // the damaged minute 4
  CHECK_EQ(c.bad_records(), 1u);
  // Slots 840..859 are in files 10 (..857) and 11: each read once.
  CHECK_EQ(file.cursor_reads, 2);

  // Merged to 5 points: min of minima, max of maxima, weighted means.
  p = plan_long(kOffset, kOffset + 20 * 60000, now, 5);
  CHECK_EQ(p.per_point, 4u);
  REQUIRE(c.begin(file, nullptr, p));
  REQUIRE(c.next(r));
  CHECK_EQ(r.count, 1200);
  CHECK_NEAR(r.f[kLVMean], 12.0, 1e-6);
  REQUIRE(c.next(r));
  CHECK_EQ(r.count, 900);  // minute 4 is no data

  // The slot of minute 25 holds an older minute: no data.
  p = plan_long(kOffset + 25 * 60000, kOffset + 26 * 60000, now + 10 * 60000, 2000);
  REQUIRE(c.begin(file, nullptr, p));
  REQUIRE(c.next(r));
  CHECK_EQ(r.count, 0);
  CHECK(std::isnan(r.f[kLVMean]));
  CHECK_EQ(c.bad_records(), 0u);  // blank slots and old minutes are not damage
}


// The flush: a minute without any reading leaves a hole in the span, which is read from the file
// first so the slot keeps what it held; a file that fails keeps its records, the others leave.
TEST(flush_reads_holes_and_keeps_failed_files) {
  MemLong files;
  LongRecord old;
  old.unix_minute = kM0 + 2 - 2880;  // two days ago, in the slot of minute 2
  old.count = 7;
  for (auto& f : old.f) f = 5.0f;
  encode_long_record(old, files.slot(LongTier::fine, kM0 + 2));
  LongHistory h;
  h.set_clock(kOffset);
  feed(h, 0, 2 * 60000);              // minutes 0, 1
  feed(h, 3 * 60000, 10 * 60000 + 200);  // no reading in minute 2; minutes 3..9 and the 10-min bucket
  REQUIRE(h.due());
  CHECK_EQ(h.pending(), 10u);  // 9 fine, 1 coarse
  LongFileWrite w[4];
  REQUIRE(h.plan_flush(w, 4) == 2u);
  CHECK(w[0].read_first);  // the hole at minute 2
  CHECK_EQ(w[0].end - w[0].begin, 10u * 52u);
  files.fail_coarse = true;
  CHECK(!files.flush(h));
  CHECK_EQ(files.reads, 1);
  CHECK_EQ(files.writes, 1);
  REQUIRE(h.pending() == 1u);  // the coarse record waits for the next flush
  CHECK(h.pending_at(0).pos.tier == LongTier::coarse);
  CHECK(h.due());
  LongRecord r;
  REQUIRE(decode_long_record(files.slot(LongTier::fine, kM0 + 2), r));
  CHECK_EQ(r.unix_minute, kM0 + 2 - 2880);  // not overwritten: no data for minute 2
  REQUIRE(decode_long_record(files.slot(LongTier::fine, kM0 + 3), r));
  CHECK_EQ(r.count, 300);
  files.fail_coarse = false;
  CHECK(files.flush(h));
  CHECK_EQ(h.pending(), 0u);
  CHECK(!h.due());
  REQUIRE(decode_long_record(files.slot(LongTier::coarse, kM0), r));
  CHECK_EQ(r.count, 9 * 300);
}

// Two records for one slot in one flush (a clock stepped back): the later one wins.
TEST(flush_later_record_for_a_slot_wins) {
  LongHistory h;
  h.set_clock(kOffset);
  feed(h, 0, 60000 + 200);  // minute 0 closed, minute 1 open
  h.set_clock(kOffset - 5 * 60000);  // a correction 5 minutes back: minute 1 becomes minute -4 ...
  In r = full(20.0f, 2.0f, true);
  for (int64_t t = 60200; t < 6 * 60000 + 200; t += 200) h.add(t, r.v, r.fresh);  // ... and minute 0 again
  MemLong files;
  REQUIRE(files.flush(h));
  LongRecord x;
  REQUIRE(decode_long_record(files.slot(LongTier::fine, kM0), x));
  CHECK_EQ(x.unix_minute, kM0);
  CHECK_EQ(x.f[kLVMax], 20.0f);  // the later record
}

TEST(accum_merges_like_history_buckets) {
  LongAccum a;
  a.clear();
  LongRecord x, y;
  x.count = 1;
  y.count = 3;
  for (size_t k = 0; k < kLongFields; ++k) {
    x.f[k] = 10.0f;
    y.f[k] = 2.0f;
  }
  y.f[kLTempExtMean] = kNaN;
  a.add(x);
  a.add(y);
  LongRecord empty;  // count 0 adds nothing
  a.add(empty);
  const LongRecord r = a.result(5);
  CHECK_EQ(r.count, 4);
  CHECK_EQ(r.f[kLVMin], 2.0f);
  CHECK_EQ(r.f[kLVMax], 10.0f);
  CHECK_EQ(r.f[kLPMax], 10.0f);
  CHECK_EQ(r.f[kLVMean], 4.0f);
  CHECK_EQ(r.f[kLTempExtMean], 10.0f);  // only x had it
  LongAccum none;
  none.clear();
  CHECK(std::isnan(none.result(0).f[kLVMean]));
}
