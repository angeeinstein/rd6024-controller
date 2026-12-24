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
//   s.event_marker(...), s.note(...), s.session_ended(now), s.stop(...), s.flush_for_reboot(...)
//
// - Writes: on RecWriter::should_flush (4 KB pending or 30 s), cut where LittleFS's next block of
//   the part file begins (block_aligned, lfs_layout.h), each followed by the file layer's fsync. A
//   failed write is tried again after kRetryMs; the third failure in a row ends the recording (end
//   error). At the 49.7-day part change too: the change waits for the write, and the readings
//   meanwhile are counted in dropped_readings.
// - The open step: when its oldest reading not on the flash is 30 s old (a step of 60 s), it is
//   written as it stands after the pending bytes, as a provisional record that is not counted to
//   the committed length (RecWriter::provisional). The next write goes to the same place and
//   replaces it: the step closed (also at stop, the maximum duration, the tail's end or a reboot's
//   flush) or the next provisional record. A power cut finds the readings so far in a good record.
// - Every write goes to the committed length: the header and the writes that returned true. A
//   failed write may have left part or all of its bytes behind (a torn write, or a failed fsync
//   after a complete one); the retry writes at the same place and cuts what lies after it, so a
//   record is never shifted or written twice. At an end with what a failed write left still
//   behind the committed length, the file is cut back to it (cut_tail).
// - Clock: the maximum duration counts the time recorded (elapsed_ms: the closed parts' running
//   time and now less this part's start), not the records' length, which runs a step ahead and
//   stands still while the supply does not answer.
// - Space: a write needs free_for_recordings() >= its size + kFullMarginBytes, else the recording
//   ends cleanly (end full). The low-space event comes once, when less than 10 minutes, or less than
//   5 % of the recording's own size, remain at the current rate.
// - info.json (RecFiles::write_info) is written at the start, at a new part, at a clean reboot
//   (flush_for_reboot) and at the end; never per sample.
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
constexpr int64_t kNominalReadsPerS = 9;              // "every reading": 8 to 9 status reads/s

enum class RecEnd : uint8_t { none, stopped, session_ended, full, max_duration, error, parts };
const char* rec_end_key(RecEnd e);  // "stopped", ...; nullptr for none
bool parse_rec_end(const char* s, RecEnd& out);
const char* rec_source_key(Source s);  // "manual", "charge", "run"
bool parse_rec_source(const char* s, Source& out);

struct RecPart {
  uint16_t k = 0;
  int64_t start_unix_ms = 0;  // 0 = clock not set
  int64_t start_boot_ms = 0;
  // How long the part ran, ms from its time 0, set when it ended in order: the recording's end, a
  // clean reboot, the 49.7-day change. 0 = not known (a power cut): its file's length stands in.
  int64_t length_ms = 0;
};

// How long a closed part ran: its length_ms when known, else its file's length (records x step,
// or the last reading's time). For ClosedParts::elapsed_ms and the "off for" time after a restart.
inline int64_t part_ran_ms(const RecPart& p, int64_t file_length_ms) {
  return p.length_ms > 0 ? p.length_ms : file_length_ms;
}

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
  // Writes n bytes at offset into part k, then syncs; afterwards the file is exactly offset + n
  // bytes: what lay after offset (the rest of a write that failed) is cut off first. offset is the
  // session's committed length: the file's end, unless a write failed, so this is an append in
  // the normal case (no rewrite in the middle of the file). An offset past the file's end is
  // refused. n = 0 only cuts the file to offset. False on any error: the file then holds its first
  // offset bytes as they were, and after them nothing, a part, or all of data.
  virtual bool write_part(const RecInfo& info, uint16_t k, uint64_t offset, const uint8_t* data, size_t n) = 0;
  virtual uint64_t part_bytes(const RecInfo& info, uint16_t k) = 0;  // the file's size
  // Marker number `index` (from 0) at index x kMarkerSize in marks.bin, as write_part: what lies
  // after it is cut off, then synced. A retry after a failed write takes the same place.
  virtual bool write_marker(const RecInfo& info, uint32_t index, const uint8_t* rec) = 0;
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
  int64_t length_ms = 0;   // the files' lengths (the recorded data)
  int64_t elapsed_ms = 0;  // the time the parts ran: part_ran_ms() summed (the maximum duration)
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

  // Someone reads the running recording: what is not on the flash yet is written now, the open step as
  // it stands included (a provisional record), so the reader gets everything up to this moment. At
  // most once every kSaveNowGapMs, so a reader that asks all the time does not wear the flash. Shorter than the recording page's refresh (5 s,
  // RecordingView.tsx), so each refresh gets a save.
  static constexpr int64_t kSaveNowGapMs = 4000;
  void save_now(RecFiles& f, int64_t now_boot);

  // An event raised while recording: a marker (counted and dropped after kMaxMarkers), placed at
  // event_boot, the event's own time on the boot clock (not when the recorder got to it). An event
  // from before the part started is placed at the part's start.
  void event_marker(RecFiles& f, uint8_t level, const char* name, const char* text, int64_t event_boot);
  // A note now: 200, 409 (1,000 markers), 422 (empty or longer than kMarkerTextSize bytes), 507
  // (no space: markers keep the space rule too), 500 (the write failed). An event without space
  // counts toward markers_dropped.
  int note(RecFiles& f, const char* text, int64_t now_boot);

  // The charge or run it belongs to ended: the recording ends kSessionTailMs later.
  void session_ended(int64_t now_boot);
  bool tail_running() const { return tail_until_ >= 0; }

  // Ends it: the rest written, info.json done, the event. No-op when not active.
  void stop(RecFiles& f, RecEnd end, const char* text, int64_t now_boot, int64_t now_unix);
  // A clean reboot (OTA, Restart): closes the part now. The open time step is written as it is
  // (its sample count says how many reads it holds), then everything pending, and info.json gets
  // the part's length (RecPart::length_ms) for the resume after the boot. The recording stays
  // "recording": after the boot it goes on as the next part. Until then readings are ignored and
  // poll() does nothing; stop() still ends it.
  void flush_for_reboot(RecFiles& f, int64_t now_boot);

  bool active() const { return active_; }
  const RecInfo& info() const { return info_; }
  void rename(const char* name);  // the caller writes info.json (RecFiles::write_info)

  // Live statistics (closed parts + this part, the bytes pending included).
  uint64_t bytes() const;
  int64_t duration_ms() const;  // the records' length (kind 2: the open step counts whole)
  // The time recorded: the closed parts' running time and this part's from its start to now (or to
  // its end: stop, a reboot's flush). The time between parts (the controller off or restarting)
  // does not count. The maximum duration is measured on this.
  int64_t elapsed_ms(int64_t now_boot) const;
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
  // Writes the first n bytes of the writer's buffer at the committed length. provisional: they are
  // RecWriter::provisional(), of which only the pending bytes are committed.
  bool write_some(RecFiles& f, int64_t now_boot, size_t n, bool provisional = false);
  // The size of the next write of pending bytes: cut at LittleFS's next block, or all of them
  // after a provisional record.
  size_t write_size() const;
  bool write_provisional(RecFiles& f, int64_t now_boot);
  // Closes the part's records up to end_ms and writes them; a failed write is tried again at once
  // up to the failure limit. True when all of it is written.
  bool close_part(RecFiles& f, int64_t end_ms, int64_t now_boot);
  // Cuts the part file back to the committed length when a failed write left bytes after it.
  void cut_tail(RecFiles& f);
  // The maximum duration: reached at t (ms since boot)? Then it ends at the limit itself.
  bool past_limit(int64_t t_boot) const;
  void stop_at_limit(RecFiles& f, int64_t now_boot, int64_t now_unix);
  // resume() that does not start a part (16 parts, or the maximum duration already used up).
  void end_at_resume(RecFiles& f, RecEnd end, const char* text, const char* what, int64_t now_unix);
  bool write_pending(RecFiles& f, int64_t now_boot);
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
  uint64_t part_bytes_ = 0;    // the committed length of the current part file
  bool tail_dirty_ = false;    // a failed write may have left bytes after part_bytes_
  // The file holds the open step's provisional record after part_bytes_ (or held it before a write
  // that failed): the next write replaces it and is not cut at a block boundary.
  bool provisional_ = false;
  int64_t closed_elapsed_ = 0; // the closed parts' running time (elapsed_ms)
  int64_t part_end_ = -1;      // ms since boot when this part was closed (stop, reboot); -1 open
  bool parked_ = false;        // flush_for_reboot closed the part: waiting for the reboot
  uint32_t markers_ = 0;
  int64_t tail_until_ = -1;
  int failures_ = 0;
  int64_t retry_at_ = 0;
  int64_t saved_at_ = -1;      // the last save_now() that wrote
  bool low_warned_ = false;
  bool full_ = false;          // a write found no room: end full at the next poll
  bool part_change_ = false;   // the 49.7-day part change waits for a write that failed
  int64_t part_change_t_ = 0;  // the next part's time 0 (ms since boot)
};

}  // namespace rec
}  // namespace rdc
