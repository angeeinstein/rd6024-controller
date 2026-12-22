// Reads one recording part (p<k>.rec, docs/spec/recording-format.md) through a byte source the
// caller gives: a FILE* in the firmware, memory in the tests.
//
// Bounded memory: the reader reads in chunks of kReaderChunk bytes into its own buffer, so a
// RecReader (about 1.3 KB, see sizeof) and the cursors below can live on an httpd task's stack.
// Nothing allocates.
//
// - Records: (size - 512) / record size; a last record cut short (a power cut) is ignored.
// - Bad records (CRC fails) are skipped and counted. In kind 2 a bad record is a gap at its
//   position (its time is known from its index).
// - Seek by time: kind 2 by arithmetic, kind 1 by a binary search on t_ms that steps over bad
//   records.
// - Buckets for max_points (BucketCursor), the same rule as History::plan/bucket: min of the
//   minima, max of the maxima, the mean weighted by the sample counts. Kind 2 buckets whole
//   records; kind 1 buckets time spans.
// - Statistics (records, bad records, gaps, gap time, length) and the 64-point cover curve.
//
// All times here are ms since the part's time 0 (start_boot_ms) unless they say otherwise.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "rec_format.h"

namespace rdc {
namespace rec {

// Where the bytes come from. read_at returns the bytes read: fewer at the end of the data or
// on a read error.
class ByteSource {
 public:
  virtual size_t read_at(uint64_t offset, uint8_t* buf, size_t len) = 0;
  virtual uint64_t size() = 0;

 protected:
  ~ByteSource() = default;
};

// A byte source over memory (not owned).
class MemorySource final : public ByteSource {
 public:
  MemorySource(const uint8_t* data, size_t size) : data_(data), size_(data ? size : 0) {}
  size_t read_at(uint64_t offset, uint8_t* buf, size_t len) override;
  uint64_t size() override { return size_; }

 private:
  const uint8_t* data_;
  size_t size_;
};

constexpr size_t kReaderChunk = 512;  // >= kMaxRecordSize
static_assert(kReaderChunk >= kMaxRecordSize, "a chunk holds at least one record");

// Kind 1: a hole of more than this between two readings is a gap (5 nominal status reads).
constexpr int64_t kReadingsGapMs = 1000;
constexpr int64_t kNominalReadMs = 200;  // two readings are at most about this far apart (recording.md)

// One record, the same for both kinds. Kind 1: count 1 and min = max = mean = the value.
struct Record {
  bool ok = false;      // CRC good
  int64_t t_ms = 0;     // kind 2: index * step; kind 1: t_ms (0 when bad)
  uint16_t count = 0;   // status reads; 0 = a gap (kind 2) or a bad record
  std::array<StepValue, kMaxChannels> v{};
};

class RecReader {
 public:
  RecReader() = default;
  RecReader(const RecReader&) = delete;
  RecReader& operator=(const RecReader&) = delete;

  // Reads and checks the header. False with a sentence in err (when given) on failure.
  bool open(ByteSource& src, char* err = nullptr, size_t err_size = 0);
  bool is_open() const { return src_ != nullptr; }

  const PartHeader& header() const { return header_; }
  Kind kind() const { return header_.kind; }
  size_t channels() const { return header_.channel_count; }
  uint32_t step_ms() const { return header_.step_ms; }
  size_t record_bytes() const { return rec_size_; }
  uint64_t record_count() const { return count_; }
  bool partial_tail() const { return tail_ != 0; }  // a last record cut short (ignored)

  // Record i. False (out.ok false, values NaN) when i is out of range, the bytes cannot be read
  // or the CRC fails. Kind 2 sets out.t_ms from i also then.
  bool read(uint64_t index, Record& out);

  // Index of the first record at or after t_ms (record_count() when none). Kind 2: the step
  // that contains t_ms. Kind 1: the first good record with t >= t_ms (bad records in front of
  // it may come first; iteration skips them).
  uint64_t seek(int64_t t_ms);

  // The part's length: kind 2 records x step; kind 1 the last good record's t (0 when none).
  int64_t length_ms();

 private:
  const uint8_t* record_bytes(uint64_t index);  // nullptr when unreadable

  ByteSource* src_ = nullptr;
  PartHeader header_;
  size_t rec_size_ = 0;
  uint64_t count_ = 0;
  size_t tail_ = 0;
  uint8_t chunk_[kReaderChunk] = {};
  uint64_t chunk_first_ = 0;  // index of the first record in the chunk
  size_t chunk_records_ = 0;
};

// ---- statistics --------------------------------------------------------------------------------

struct PartStats {
  uint64_t records = 0;
  uint64_t bad_records = 0;
  uint64_t gaps = 0;      // runs of gap records (kind 2) or holes > kReadingsGapMs (kind 1)
  int64_t gap_ms = 0;     // kind 2: gap records x step; kind 1: each hole less kNominalReadMs
  int64_t length_ms = 0;  // as RecReader::length_ms()
};
PartStats scan_part(RecReader& r);

// The cover curve: `points` means of channel `channel`, NaN for a stretch without data. Kind 2
// (and kind 1 with fewer records than points) by record index, kind 1 by time span. Every point
// is written.
void cover(RecReader& r, size_t channel, float* out, size_t points);

// ---- buckets -----------------------------------------------------------------------------------

struct BucketPlan {
  int64_t t0_ms = 0;      // time of the first bucket
  int64_t dt_ms = 0;      // bucket length (kind 1 not bucketed: 0, each point has its own t)
  uint64_t first = 0;     // first record index
  uint64_t end = 0;       // one past the last
  size_t per_bucket = 1;  // kind 2: records per bucket
  size_t count = 0;       // number of buckets (points); kind 1 not bucketed: at most (bad records are left out)
  bool bucketed = false;  // false: every record is a point of its own
};

struct Bucket {
  int64_t t_ms = 0;       // start of the bucket (not bucketed: the record's time)
  uint32_t count = 0;     // status reads in it; 0 = no data (null)
  uint32_t records = 0;   // good records in it
  uint32_t bad = 0;       // bad records in it
  std::array<StepValue, kMaxChannels> v{};
};

// Iterates the points of [from_ms, to_ms) for at most max_points points. Kind 1 not bucketed:
// one point per good record; a bad record is left out (counted in bad_records()), since it has no
// time of its own. Bucketed (both kinds) and kind 2: a bad record counts in its bucket (Bucket::bad)
// and a bucket without data is a point with count 0 (null).
//   BucketCursor c; c.begin(reader, from, to, 2000);  c.plan() ...;  while (c.next(b)) ...
// Use to_ms = kAll for "to the end".
class BucketCursor {
 public:
  static constexpr int64_t kAll = INT64_MAX;
  bool begin(RecReader& r, int64_t from_ms, int64_t to_ms, size_t max_points);
  const BucketPlan& plan() const { return plan_; }
  bool next(Bucket& out);
  uint64_t bad_records() const { return bad_; }

 private:
  RecReader* r_ = nullptr;
  BucketPlan plan_;
  size_t done_ = 0;     // buckets returned
  uint64_t pos_ = 0;    // next record index
  uint64_t bad_ = 0;
  // Kind 1 bucketed: a record read ahead that belongs to a later bucket.
  bool have_ahead_ = false;
  Record ahead_;
};

// ---- parts on the recording's time line ----------------------------------------------------------

// t0 of a part, in ms from the recording's start (api.md "Each part has its own t0_s"): with
// the clock set for both this part and the first, its real start; otherwise it follows the
// previous part with no gap. Never before the previous part's end.
int64_t part_t0_ms(bool first_part, int64_t first_start_unix_ms, int64_t start_unix_ms, int64_t prev_t0_ms,
                   int64_t prev_length_ms);

}  // namespace rec
}  // namespace rdc
