// Folds readings into the records of one recording part (docs/spec/recording.md "Writing",
// recording-format.md). No I/O: the records are appended to a buffer the caller gives, and the
// caller writes them to the file and says how many bytes it wrote (consume).
//
// A reading is (t_ms since boot, the 9 channel values, a fresh flag per value). A value counts
// only when it is fresh and finite; otherwise it is stored as missing (NaN), never as 0. A
// reading with no fresh value at all is not a status read (the supply did not answer): it adds
// nothing (kind 1) or leaves its time step without a read (kind 2: a gap if the step has none).
//
// Kind 1 (readings): one record per status read, t relative to the part's time 0
// (start_boot_ms). Readings must come in time order; an older one is dropped and counted.
//
// Kind 2 (time steps): record i covers [i * step, (i + 1) * step) ms after the part's time 0 and
// holds min, max and mean per channel and the number of status reads. A step without a read is
// a gap record (count 0, NaN). Every step gets its record, in order, so a record's position is
// its time. A reading older than the current step is dropped and counted.
//
// Long jumps: a reading 10 min after the last one at 1 s steps owes 600 gap records. They are
// emitted only as far as the buffer has room; the rest wait (owed_gaps()) and should_flush() is
// true until they are out. consume() emits the next batch. A reading that would close the
// current step while gaps are still owed, or without room for the record, is refused with
// AddResult::busy and must be given again after the caller wrote and consumed the buffer.
//
//   RecWriter w(buf, sizeof buf);
//   w.begin(cfg);
//   for each reading: while (w.add(t, v, fresh) == AddResult::busy) write_out(w);
//                     while (w.should_flush(now)) write_out(w);     // write data(), consume()
//   at the end:       for (;;) { auto f = w.flush(true, now); write f.data/f.size; consume;
//                                if (f.done) break; }
//
// The 30 s rule counts from the oldest reading not yet on the flash, the open step's included. A
// long step (60 s) would otherwise hold its readings in memory for its whole length and then
// another 30 s. When the open step's oldest unsaved reading is 30 s old (provisional_due), the
// caller writes the pending bytes followed by the open step as it stands (provisional(): a normal
// step record whose sample count says how many reads it has so far) and calls
// consume_provisional(). That record is not part of the pending bytes: the caller does not count
// it to the file's committed length, and its next write goes to the same place and replaces it
// (the step closed, or the next provisional record 30 s later). Kind 1 has no open step: nothing
// is ever provisional.
//
// The 49.7-day limit of kind 1 (t_ms is a u32): add() answers AddResult::part_full for a reading
// 2^32 ms or more after the part's start, and takes nothing. The recorder then closes the part as
// usual (flush(true, ...), write, consume), starts the next part file with
// next_part_header() and begin_next_part(t of that reading), and gives the reading again. The
// new part's time 0 is that reading. Kind 2 has no such limit.
//
// Not thread-safe: the firmware's recorder task owns it.
#pragma once

#include <cstddef>
#include <cstdint>

#include "rec_format.h"
#include "rec_reader.h"  // kReadingsGapMs, kNominalReadMs

namespace rdc {
namespace rec {

// The longest kind-1 part: t_ms is a u32.
constexpr int64_t kMaxReadingsPartMs = 4294967295LL;  // 49.7 days

// "4 KB or 30 s" (recording.md "Writing"): LittleFS copies the last, partly written block of a
// file at the next append. Writing whole blocks (cut where LittleFS's next block begins,
// block_aligned), or at most every 30 s, keeps the block erases below 3,000 a day; a power cut
// loses at most the last 30 s.
constexpr size_t kFlushBytes = 4096;        // one LittleFS block
constexpr int64_t kFlushIntervalMs = 30000; // the most a power cut may lose
// The buffer must hold a full block of pending bytes and the next record.
constexpr size_t kMinWriterBuffer = kFlushBytes + kMaxRecordSize;

enum class AddResult : uint8_t {
  ok,           // taken
  dropped_old,  // older than the current step (kind 2) or the last reading (kind 1); counted
  not_a_read,   // no fresh value at all; counted
  busy,         // not taken: write and consume the buffer, then give it again
  part_full,    // kind 1: t is more than 2^32 - 1 ms (49.7 days) after the part's start
  closed,       // after flush(true) or before begin()
};

struct FlushChunk {
  const uint8_t* data = nullptr;
  size_t size = 0;
  bool done = true;  // flush(true): every record of the part is in the buffer
};

class RecWriter {
 public:
  struct Config {
    Kind kind = Kind::steps;
    uint32_t step_ms = 1000;            // kind 2; ignored for kind 1
    int64_t start_boot_ms = 0;          // the part's time 0
    const uint8_t* channels = nullptr;  // indices into the reading (rec::Channel), 1..14 of them
    size_t channel_count = 0;
  };

  // buffer: at least kMinWriterBuffer bytes (not owned).
  RecWriter(uint8_t* buffer, size_t capacity);
  RecWriter(const RecWriter&) = delete;
  RecWriter& operator=(const RecWriter&) = delete;

  // Starts a part. False for an invalid config or a buffer below kMinWriterBuffer.
  bool begin(const Config& cfg);

  // Starts the next part of the same recording (same kind, step and channels) with its time 0
  // at start_boot_ms. Only once this part is closed (flush(true) done) and its bytes consumed;
  // false otherwise. The counters start again for the new part.
  bool begin_next_part(int64_t start_boot_ms);

  // The header of the next part, from this part's: part + 1, start_boot_ms as given, and
  // start_unix_ms moved by the same time (0 stays 0, clock not set).
  static PartHeader next_part_header(const PartHeader& h, int64_t start_boot_ms);

  // values[kChannelCount], fresh[kChannelCount].
  AddResult add(int64_t t_ms, const float* values, const bool* fresh);

  // Emits owed gap records while the buffer has room (consume() calls it).
  void pump();

  // The pending bytes. With end_part, also closes the part: the current step is emitted as it is,
  // and the steps up to end_ms (the part's end, ms since boot) as gaps. When that does not all
  // fit, done is false: write and consume, then call flush(true, end_ms) again.
  FlushChunk flush(bool end_part = false, int64_t end_ms = 0);

  // The caller wrote the first n pending bytes.
  void consume(size_t n);

  // True when the caller should write now: kFlushBytes pending, owed gaps, or bytes pending
  // for kFlushIntervalMs (counted from the oldest reading in them that is not on the flash; a
  // gap record from the reading that made it).
  bool should_flush(int64_t now_ms) const;

  // Kind 2: the open step's oldest reading not yet on the flash is kFlushIntervalMs old, no gaps
  // are owed and the buffer has room for one more record. The caller then writes provisional().
  bool provisional_due(int64_t now_ms) const;
  // The pending bytes followed by the open step's record as it stands (size: pending() + one
  // record); size 0 when the open step has no reading that is not on the flash yet. The record
  // lies after the pending bytes in the buffer and is not counted in pending().
  FlushChunk provisional();
  // The caller wrote all of provisional(): the pending bytes are on the flash (as consume) and the
  // open step's readings so far are too, in a record the next write replaces. Nothing may be
  // added between provisional() and this.
  void consume_provisional();

  // How much of the pending data to write so the file ends where a LittleFS block of kFlushBytes
  // begins (lfs_layout.h: the CTZ layout, not multiples of 4 KB), given the file's size now; all
  // of it when no boundary is reached.
  size_t block_aligned(uint64_t file_size) const;

  const uint8_t* data() const { return buf_; }
  size_t pending() const { return len_; }
  bool started() const { return started_; }
  bool closed() const;
  Kind kind() const { return cfg_.kind; }
  size_t record_bytes() const { return rec_size_; }

  uint64_t records() const { return records_; }  // emitted so far (written + pending)
  uint64_t gap_records() const { return gap_records_; }
  // The gaps as scan_part() counts them in the bytes emitted so far: runs of gap records (kind 2)
  // or holes of more than kReadingsGapMs (kind 1), and their time. For the running recording's
  // statistics without reading its file back.
  uint64_t gap_runs() const { return gap_runs_; }
  int64_t gap_ms() const { return gap_ms_; }
  uint64_t owed_gaps() const;
  uint32_t dropped_old() const { return dropped_old_; }
  uint32_t not_a_read() const { return not_a_read_; }
  // The part's length so far: kind 2 the steps begun (incl. the open one) x step; kind 1 the
  // last reading's t.
  int64_t length_ms() const;

 private:
  bool room() const { return len_ + rec_size_ <= cap_; }
  bool can_provisional() const;
  void mark_pending(int64_t since_ms);
  void emit_gap();
  void fill_step(StepRecord& r) const;
  void emit_current();
  void reset_step();
  void note_step(bool gap);
  void fold(int64_t t_ms, const float* values, const bool* fresh);

  uint8_t* buf_;
  size_t cap_;
  size_t len_ = 0;
  Config cfg_;
  uint8_t channels_[kMaxChannels] = {};
  size_t n_ = 0;
  size_t rec_size_ = 0;
  bool started_ = false;
  bool closing_ = false;

  // Kind 2: records [next_, cur_) are owed gaps; cur_ is the open step (unless cur_open_ false).
  uint64_t next_ = 0;
  uint64_t cur_ = 0;
  bool cur_open_ = true;
  uint64_t end_ = 0;  // closing: one past the last record of the part
  uint32_t count_ = 0;
  float min_[kMaxChannels] = {};
  float max_[kMaxChannels] = {};
  double sum_[kMaxChannels] = {};
  uint32_t n_vals_[kMaxChannels] = {};
  int64_t open_since_ms_ = -1;  // the open step's oldest reading not on the flash; -1 none

  // Kind 1
  int64_t last_t_rel_ = -1;

  int64_t last_t_ms_ = 0;
  int64_t first_pending_ms_ = 0;  // the age of the pending bytes for the 30 s rule
  uint64_t records_ = 0;
  uint64_t gap_records_ = 0;
  uint64_t gap_runs_ = 0;
  int64_t gap_ms_ = 0;
  bool last_gap_ = false;
  uint32_t dropped_old_ = 0;
  uint32_t not_a_read_ = 0;
};

}  // namespace rec
}  // namespace rdc
