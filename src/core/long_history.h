// The long history (docs/spec/recording.md "Long history", recording-format.md): two rings, 1-min
// buckets for 2 days and 10-min buckets for 30 days, each spread over files of 78 slots (one
// LittleFS block each, rec_format.h). No I/O: LongHistory folds readings into buckets and queues
// the encoded records with their place (tier, file, offset); the firmware writes them, one write
// and one fsync per file touched (plan_flush, fill, consume_file). LongCursor reads a range back
// through a LongSource and merges it to max_points.
//
// Folding: each status read (a reading with at least one fresh value, as in rec_writer.h) adds
// to the current 1-min bucket: out1.v and out1.i min/max/mean, out1.p mean/max, out1.on mean
// (the fraction of reads with the output on), temp.int mean, temp.ext mean. Values that are not
// fresh or not finite are left out (missing, never 0). A minute whose readings all had no fresh
// value is written with count 0 (no data). A minute without any reading is not written: its slot
// keeps an older minute, which a reader takes as no data.
//
// The 10-min buckets are merged from the 1-min records (min of minima, max of maxima, means
// weighted by the sample counts), so both tiers agree and the pre-clock hold below needs only
// 1-min buckets.
//
// The clock: records are keyed by Unix minute. Before the clock is set, closed 1-min buckets are
// keyed by boot minute and held in RAM, at most kLongHoldMinutes of them; older ones are
// dropped and counted. set_clock() converts them once: a bucket that began at boot minute b goes
// to the Unix minute nearest to its start, so times shift by at most 30 s. After that they are
// queued like the others.
//
// Writing: the fine tier every 10 minutes (ten records at once), the coarse tier every 10
// minutes (one record): due() turns true when a 10-min bucket closes. A crash loses at most the
// last 10 minutes. close_all() queues the open buckets as they are (a clean reboot).
//
// A flush, so each file is written once (LittleFS rewrites the block of a file that is changed in
// place; one write and one fsync per file is one block erase per file):
//
//   LongFileWrite w[kLongQueue];
//   const size_t n = lh.plan_flush(w, kLongQueue);
//   for each w[k]: if (w[k].read_first) read the file's bytes [begin, end) into span;
//                  lh.fill(w[k], span); write span at begin; fsync;
//                  only when that worked: lh.consume_file(w[k].tier, w[k].file);
//
// Not thread-safe: the firmware's recorder task owns it.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "rec_format.h"
#include "rec_reader.h"

namespace rdc {
namespace rec {

constexpr uint32_t kLongHoldMinutes = 60;  // buckets held while the clock is not set
constexpr size_t kLongQueue = 96;          // the hold (60) plus 10-min batches, with room
constexpr int64_t kMinuteMs = 60000;

// Merges long-history records: min of minima, max of maxima, means weighted by count.
class LongAccum {
 public:
  void clear();
  void add(const LongRecord& r);  // count 0 adds nothing
  bool empty() const { return count_ == 0; }
  uint32_t count() const { return count_; }
  LongRecord result(uint32_t unix_minute) const;  // count 0: all NaN

 private:
  uint32_t count_ = 0;
  std::array<float, kLongFields> f_{};
  std::array<double, kLongFields> sum_{};
  std::array<double, kLongFields> w_{};
};

struct LongWrite {
  LongPos pos;  // its file and the offset in it
  std::array<uint8_t, kLongRecordSize> bytes{};
};

// One file's share of a flush (LongHistory::plan_flush): the bytes [begin, end) of the file are
// written in one go. read_first: a slot inside the span has no pending record, so the span is
// read from the file first and the pending records are laid over it (fill).
struct LongFileWrite {
  LongTier tier = LongTier::fine;
  uint16_t file = 0;
  uint16_t begin = 0;
  uint16_t end = 0;
  bool read_first = false;
};

class LongHistory {
 public:
  LongHistory();

  // values[kChannelCount], fresh[kChannelCount], t in ms since boot.
  void add(int64_t boot_ms, const float* values, const bool* fresh);

  // unix_ms = boot_ms + offset_ms from now on. The first call converts the held buckets. Later
  // calls (a clock correction) only change the keys of new readings.
  void set_clock(int64_t offset_ms);
  bool clock_set() const { return clock_set_; }

  // After a reboot: the records already in the file for the buckets that are open now, so the
  // minutes before the reboot are kept. A clean reboot (close_all) wrote the current minute and
  // the current 10-min bucket as far as they had come; without seeding, the new boot would
  // overwrite both with only what it saw itself. The firmware, once the clock is set:
  //
  //   uint32_t m;
  //   if (lh.current_minute(now_boot_ms, m)) {
  //     read 52 B at long_pos(LongTier::fine, m) into b;   lh.seed_slot(LongTier::fine, b);
  //     read 52 B at long_pos(LongTier::coarse, m) into b; lh.seed_slot(LongTier::coarse, b);
  //   }
  //
  // before the current minute ends. Passing whatever the slot holds is safe: a record with a bad
  // CRC, count 0, or another bucket's minute (an older day, or a crash, after which the file has
  // nothing for the open buckets) is ignored. A seeded minute is merged into its 1-min record;
  // the 10-min record gets the seed once (the coarse slot already holds the seeded minute's part
  // from before the reboot, so it is not added twice).
  void seed(LongTier tier, const LongRecord& on_file);
  // The same from a slot's 52 bytes; false when they are not a record with data.
  bool seed_slot(LongTier tier, const uint8_t* bytes);
  // The Unix minute a reading at boot_ms falls in; false while the clock is not set.
  bool current_minute(int64_t boot_ms, uint32_t& unix_minute) const;

  // Queues the open 1-min and 10-min buckets as they are (clean reboot). Without a clock, the
  // held buckets cannot be written and stay held.
  void close_all();

  // The queue of records to write, oldest first.
  size_t pending() const { return q_len_; }
  const LongWrite& pending_at(size_t i) const { return q_[(q_head_ + i) % kLongQueue]; }
  void consume(size_t n);  // the first n were written
  bool due() const { return due_ || q_len_ >= 10; }

  // The files the pending records go to, each once, in the order they first come in the queue;
  // at most `max` (the others wait for the next flush). Returns how many were put in out.
  size_t plan_flush(LongFileWrite* out, size_t max) const;
  // Lays the pending records of w's file over span (the file's bytes [w.begin, w.end)), in queue
  // order: a later record for the same slot wins.
  void fill(const LongFileWrite& w, uint8_t* span) const;
  // The file was written and synced: its pending records leave the queue; the others keep their
  // order.
  void consume_file(LongTier tier, uint16_t file);

  // The newest data for a bucket that is not in the file yet: the queue or the open bucket.
  bool find(LongTier tier, uint32_t unix_minute, LongRecord& out) const;

  size_t held() const { return hold_len_; }
  uint32_t dropped() const { return dropped_; }  // held buckets dropped (60 min) or queue overflow

 private:
  struct Fine {
    bool open = false;
    int64_t key = 0;  // unix minute, or boot minute before the clock
    uint32_t count = 0;
    float v_min, v_max, i_min, i_max, p_max;
    double v_sum, i_sum, p_sum, on_sum, ti_sum, te_sum;
    uint32_t v_n, i_n, p_n, on_n, ti_n, te_n;
  };
  void reset_fine(int64_t key);
  LongRecord fine_record() const;
  void close_fine();
  void fold_coarse(const LongRecord& r);
  void close_coarse();
  void push(LongTier tier, const LongRecord& r);
  bool coarse_seeded(uint32_t coarse_minute) const;
  LongRecord fine_with_seed(const LongRecord& r) const;  // r merged with a fine seed for its minute

  Fine fine_{};
  bool coarse_open_ = false;
  bool coarse_from_seed_ = false;  // the open 10-min bucket began with a seed
  uint32_t coarse_key_ = 0;
  LongAccum coarse_;

  bool clock_set_ = false;
  int64_t offset_ms_ = 0;

  std::array<LongRecord, kLongHoldMinutes> hold_{};
  size_t hold_head_ = 0;
  size_t hold_len_ = 0;

  std::array<LongWrite, kLongQueue> q_{};
  size_t q_head_ = 0;
  size_t q_len_ = 0;
  bool due_ = false;
  uint32_t dropped_ = 0;

  bool seed_fine_set_ = false, seed_coarse_set_ = false;
  LongRecord seed_fine_{}, seed_coarse_{};
};

// ---- reading a range ---------------------------------------------------------------------------

struct LongPlan {
  LongTier tier = LongTier::fine;
  uint32_t first_minute = 0;    // start of the first bucket
  uint32_t bucket_minutes = 1;  // 1 or 10
  uint32_t buckets = 0;         // buckets in the range
  uint32_t per_point = 1;       // buckets merged into one point
  uint32_t points = 0;          // what the answer holds
  bool merged = false;
};

// The tier and the buckets for [from_unix_ms, to_unix_ms) (api.md "Long history"): the fine tier
// for a range that starts within the last 2 days, else the coarse tier. The range is cut to what
// the tier holds (fine: the last 2,880 minutes; coarse: the last 4,320 10-min buckets) and to
// now. More buckets than max_points are merged, per_point = ceil(buckets / max_points).
LongPlan plan_long(int64_t from_unix_ms, int64_t to_unix_ms, int64_t now_unix_ms, size_t max_points);

// Where LongCursor reads the files: LittleFS in the firmware, memory in the tests.
class LongSource {
 public:
  // Up to len bytes of the tier's file `file` from offset. Returns the bytes read; 0 when the
  // file cannot be read.
  virtual size_t read(LongTier tier, uint32_t file, uint32_t offset, uint8_t* buf, size_t len) = 0;

 protected:
  ~LongSource() = default;
};

// Reads the points of a plan: from `ram` (LongHistory::find) when it has the bucket, else from
// the files. A slot counts only when its unix_minute is the bucket's and its CRC is good. Reads
// from the first slot it needs to the end of that file at once, so a range in time order opens
// each file once (about 4 KB on the stack of whoever owns the cursor: keep it off small stacks).
class LongCursor {
 public:
  bool begin(LongSource& files, const LongHistory* ram, const LongPlan& plan);
  // The next point; out.unix_minute is its start, out.count 0 = no data (null).
  bool next(LongRecord& out);
  uint32_t bad_records() const { return bad_; }

 private:
  bool bucket(uint32_t minute, LongRecord& out);

  LongSource* files_ = nullptr;
  const LongHistory* ram_ = nullptr;
  LongPlan plan_;
  uint32_t done_ = 0;
  uint32_t bad_ = 0;
  uint8_t chunk_[kLongFileBytes] = {};
  bool chunk_set_ = false;
  uint16_t chunk_file_ = 0;
  uint32_t chunk_offset_ = 0;  // the file's bytes [chunk_offset_, chunk_end_) were asked for
  uint32_t chunk_end_ = 0;
  size_t chunk_bytes_ = 0;     // and these many came (a file that cannot be read: 0, no data)
};

}  // namespace rec
}  // namespace rdc
