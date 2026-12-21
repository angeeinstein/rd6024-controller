// One named recording from its start to its end (docs/spec/recording.md, binding): the part files,
// the flush rule, the space rule, the maximum duration, the 60 s tail after a charge or a run, the
// parts after a restart and at the 49.7-day limit, the markers, the write failures. Portable and
// host-tested (test_host/test_rec_session.cpp with an in-memory file layer); the firmware's
// recorder task (src/app/recorder.cpp) drives it with LittleFS behind RecFiles.
//
//   RecSession s(buffer, size);               // the writer's buffer (>= kMinWriterBuffer, PSRAM)
//   s.start(files, info, header, now_boot, now_unix)        // a new recording, part 1
//   s.resume(files, stored, header, closed, now_boot, now_unix, prev_end_unix, session_alive)
//   per status read:  s.add(files, t, values, fresh, now_boot, now_unix)
//   every loop:       s.poll(files, now_boot, now_unix)      // flush rule, space, limits, tail
//   s.event_marker(...), s.note(...), s.session_ended(now), s.stop(...), s.flush_now(...)
//
// - Writes: on RecWriter::should_flush (4 KB pending or 30 s), cut where LittleFS's next block of
//   the part file begins (block_aligned, lfs_layout.h), each followed by the file layer's fsync. A
//   failed write is tried again after kRetryMs; the third failure in a row ends the recording (end
//   error). At the 49.7-day part change too: the change waits for the write, and the readings
//   meanwhile are counted in dropped_readings.
// - Space: a write needs free_for_recordings() >= its size + kFullMarginBytes, else the recording
//   ends cleanly (end full). The low-space event comes once, when less than 10 minutes, or less than
//   5 % of the recording's own size, remain at the current rate.
// - info.json (RecFiles::write_info) is written at the start, at a new part and at the end; never
//   per sample.
//
// Pure: no clock reads (times are passed in), no heap, no I/O of its own. Not thread-safe.
#pragma once

#include <cstddef>
#include <cstdint>

#include "rec_format.h"
#include "rec_reader.h"
#include "rec_writer.h"

namespace rdc {
namespace rec {

constexpr size_t kMaxParts = 16;
constexpr uint32_t kMaxMarkers = 1000;
constexpr size_t kRecNameChars = 48;                  // characters (UTF-8 code points)
constexpr size_t kRecNameBytes = kRecNameChars * 4 + 1;
constexpr size_t kRecTextSize = 160;                  // end_text, as an event's text
constexpr int64_t kSessionTailMs = 60000;             // recorded after a charge or a run ended
constexpr int kMaxWriteFailures = 3;                  // in a row: end error
constexpr int64_t kRetryMs = 2000;                    // between write attempts after a failure
constexpr int64_t kLowSpaceS = 600;                   // low-space warning below 10 minutes left
constexpr int64_t kFullMarginBytes = 4096;            // a write must leave at least this
constexpr int64_t kNominalReadsPerS = 5;              // "every reading": about 5 status reads/s

enum class RecEnd : uint8_t { none, stopped, session_ended, full, max_duration, error, parts };
const char* rec_end_key(RecEnd e);  // "stopped", ...; nullptr for none
bool parse_rec_end(const char* s, RecEnd& out);
const char* rec_source_key(Source s);  // "manual", "charge", "run"
bool parse_rec_source(const char* s, Source& out);

struct RecPart {
  uint16_t k = 0;
  int64_t start_unix_ms = 0;  // 0 = clock not set
  int64_t start_boot_ms = 0;
};

// info.json (recording-format.md), in memory. The firmware writes and reads it as JSON.
struct RecInfo {
  char id[kIdSize + 1] = {};
  char name[kRecNameBytes] = {};
  int64_t created_unix_ms = 0;
  uint8_t channels[kMaxChannels] = {};  // indices into a reading (rec::Channel)
  uint8_t channel_count = 0;
  uint32_t step_ms = 1000;  // 0 = every reading (kind 1)
  Source source = Source::manual;
  char source_name[kSourceNameSize + 1] = {};
  int64_t max_duration_ms = 0;  // 0 = none
  bool recording = false;       // state "recording" (else "done")
  RecEnd end = RecEnd::none;
  char end_text[kRecTextSize] = {};
  int64_t ended_unix_ms = 0;
  RecPart parts[kMaxParts] = {};
  uint8_t part_count = 0;
  uint32_t dropped_readings = 0;  // the ring was full, or late readings
  uint32_t markers_dropped = 0;   // events after 1,000 markers

  Kind kind() const { return step_ms == 0 ? Kind::readings : Kind::steps; }
};

// Bytes per second at this rate: record size x records per second (recording.md).
double rec_bytes_per_s(const RecInfo& info);

// The file layer: LittleFS in the firmware, memory in the tests.
class RecFiles {
 public:
  virtual bool write_info(const RecInfo& info) = 0;  // atomically
  // A new part file holding the 512 header bytes (replacing one of that name).
  virtual bool create_part(const RecInfo& info, uint16_t k, const uint8_t* header) = 0;
  // Appends to part k, then syncs. False on any error (nothing or part of it may be written).
  virtual bool append_part(const RecInfo& info, uint16_t k, const uint8_t* data, size_t n) = 0;
  virtual uint64_t part_bytes(const RecInfo& info, uint16_t k) = 0;  // the file's size
  virtual bool append_marker(const RecInfo& info, const uint8_t* rec) = 0;  // kMarkerSize bytes, synced
  // The flash's free space minus the reserve (may be negative).
  virtual int64_t free_for_recordings() = 0;
  virtual void event(uint8_t level, const char* name, const char* text) = 0;  // 0 info, 1 warning, 2 alarm
  virtual const char* last_error() = 0;  // a sentence for the last failure ("no space left")

 protected:
  ~RecFiles() = default;
};

// What is known of the parts before this boot (resume): summed over their files.
struct ClosedParts {
  uint64_t bytes = 0;
  int64_t length_ms = 0;
  uint64_t gaps = 0;
  int64_t gap_ms = 0;
  uint64_t bad_records = 0;
  uint32_t markers = 0;  // records in marks.bin
};

class RecSession {
 public:
  RecSession(uint8_t* buffer, size_t capacity) : w_(buffer, capacity) {}
  RecSession(const RecSession&) = delete;
  RecSession& operator=(const RecSession&) = delete;

  // A new recording: info (id, name, channels, step, source, max duration; created and parts are
  // set here), the header template (device id, firmware, model). Writes info.json and p1.rec and
  // raises recording_started. False (nothing running) when a file cannot be written: why holds a
  // sentence.
  bool start(RecFiles& f, const RecInfo& info, const PartHeader& header, int64_t now_boot, int64_t now_unix,
             char* why, size_t why_size);

  // After a reboot, a recording whose info.json says "recording": the next part, the marker "The
  // controller restarted." (with the time it was off when prev_end_unix and now_unix are known),
  // recording_resumed. With 16 parts already it ends instead (end parts) and returns false.
  // session_alive false (a run, or a charge that did not resume): the 60 s tail starts now.
  bool resume(RecFiles& f, const RecInfo& stored, const PartHeader& header, const ClosedParts& closed,
              int64_t now_boot, int64_t now_unix, int64_t prev_end_unix, bool session_alive);

  // One status read (t in ms since boot, the 9 values and fresh flags).
  void add(RecFiles& f, int64_t t_ms, const float* values, const bool* fresh, int64_t now_boot, int64_t now_unix);
  // Every loop: the flush rule, the space rule, the maximum duration, the tail.
  void poll(RecFiles& f, int64_t now_boot, int64_t now_unix);

  // An event raised while recording: a marker (counted and dropped after kMaxMarkers).
  void event_marker(RecFiles& f, uint8_t level, const char* name, const char* text, int64_t now_boot);
  // A note now: 200, 409 (1,000 markers), 422 (empty or longer than kMarkerTextSize bytes), 507
  // (no space: markers keep the space rule too), 500 (the write failed). An event without space
  // counts toward markers_dropped.
  int note(RecFiles& f, const char* text, int64_t now_boot);

  // The charge or run it belongs to ended: the recording ends kSessionTailMs later.
  void session_ended(int64_t now_boot);
  bool tail_running() const { return tail_until_ >= 0; }

  // Ends it: the rest written, info.json done, the event. No-op when not active.
  void stop(RecFiles& f, RecEnd end, const char* text, int64_t now_boot, int64_t now_unix);
  // A clean reboot: everything pending written now (the part stays open).
  void flush_now(RecFiles& f, int64_t now_boot);

  bool active() const { return active_; }
  const RecInfo& info() const { return info_; }
  void rename(const char* name);  // the caller writes info.json (RecFiles::write_info)

  // Live statistics (closed parts + this part, the bytes pending included).
  uint64_t bytes() const;
  int64_t duration_ms() const;
  uint64_t gaps() const { return closed_.gaps + w_.gap_runs(); }
  int64_t gap_ms() const { return closed_.gap_ms + w_.gap_ms(); }
  uint64_t bad_records() const { return closed_.bad_records; }
  uint32_t markers() const { return markers_; }
  uint32_t dropped_readings() const { return info_.dropped_readings; }
  void count_dropped(uint32_t n) { info_.dropped_readings += n; }  // the ring was full
  // Events the ring lost before they became markers.
  void count_markers_dropped(uint32_t n) { info_.markers_dropped += n; }
  // A part started before the clock was set (a reboot: the clock comes seconds later): once the
  // clock is known (unix = boot + offset_ms), its wall-clock start is filled in info.json. The
  // part header keeps 0; info.json's value wins (recording-format.md). No-op when known.
  void fill_part_clock(int64_t offset_ms, RecFiles& f);
  // Seconds left at this rate in `free_bytes` (free_for_recordings()); 0 when none.
  int64_t left_s(int64_t free_bytes) const;
  const RecPart& part() const { return info_.parts[info_.part_count - 1]; }

 private:
  void begin_part(int64_t start_boot, int64_t start_unix);
  bool write_some(RecFiles& f, int64_t now_boot, size_t n);
  bool write_pending(RecFiles& f, int64_t now_boot, bool all);
  // The 49.7-day limit (kind 1): close the part, then the next one starts at t_ms. A failed write
  // keeps the change pending (part_change_); add() and poll() finish it, add() counts the readings
  // that come meanwhile in dropped_readings.
  void new_part_at_limit(RecFiles& f, int64_t t_ms, int64_t now_boot, int64_t now_unix);
  bool finish_part_change(RecFiles& f, int64_t now_boot, int64_t now_unix);  // true when the new part began
  // 0 written, 507 no space, 500 failed.
  int put_marker(RecFiles& f, uint8_t kind, uint8_t level, const char* name, const char* text, int64_t now_boot);

  RecWriter w_;
  RecInfo info_;
  PartHeader header_;
  ClosedParts closed_;
  bool active_ = false;
  uint64_t part_bytes_ = 0;    // the current part file's size
  uint32_t markers_ = 0;
  int64_t tail_until_ = -1;
  int failures_ = 0;
  int64_t retry_at_ = 0;
  bool low_warned_ = false;
  bool full_ = false;          // a write found no room: end full at the next poll
  bool part_change_ = false;   // the 49.7-day part change waits for a write that failed
  int64_t part_change_t_ = 0;  // the next part's time 0 (ms since boot)
};

}  // namespace rec
}  // namespace rdc
