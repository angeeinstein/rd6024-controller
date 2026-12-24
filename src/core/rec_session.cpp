#include "rec_session.h"

#include <cmath>
#include <cstring>

#include "events.h"  // copy_text
#include "text_buf.h"

namespace rdc {
namespace rec {

namespace {

const char* const kEndKeys[] = {nullptr, "stopped", "session_ended", "full", "max_duration", "error", "parts"};
const char* const kSourceKeys[] = {"manual", "charge", "run"};

// "585 KB", "1.2 MB" (1024-based, as the space bar).
void size_text(TextBuf& t, uint64_t bytes) {
  if (bytes < 1024 * 1024) {
    t.i(static_cast<long long>((bytes + 512) / 1024)).s(" KB");
  } else {
    t.f(static_cast<float>(static_cast<double>(bytes) / (1024.0 * 1024.0)), 1).s(" MB");
  }
}

uint32_t rel_ms(int64_t now_boot, int64_t start_boot) {
  const int64_t d = now_boot - start_boot;
  if (d <= 0) return 0;
  return d > 0xFFFFFFFFLL ? 0xFFFFFFFFu : static_cast<uint32_t>(d);
}

}  // namespace

const char* rec_end_key(RecEnd e) {
  const size_t k = static_cast<size_t>(e);
  return k < sizeof kEndKeys / sizeof kEndKeys[0] ? kEndKeys[k] : nullptr;
}

bool parse_rec_end(const char* s, RecEnd& out) {
  if (s == nullptr) return false;
  for (size_t k = 1; k < sizeof kEndKeys / sizeof kEndKeys[0]; ++k)
    if (std::strcmp(s, kEndKeys[k]) == 0) {
      out = static_cast<RecEnd>(k);
      return true;
    }
  return false;
}

const char* rec_source_key(Source s) {
  const size_t k = static_cast<size_t>(s);
  return k < 3 ? kSourceKeys[k] : "manual";
}

bool parse_rec_source(const char* s, Source& out) {
  if (s == nullptr) return false;
  for (size_t k = 0; k < 3; ++k)
    if (std::strcmp(s, kSourceKeys[k]) == 0) {
      out = static_cast<Source>(k);
      return true;
    }
  return false;
}

double rec_bytes_per_s(const RecInfo& info) {
  const size_t rs = record_size(info.kind(), info.channel_count);
  if (info.step_ms == 0) return static_cast<double>(rs) * kNominalReadsPerS;
  return static_cast<double>(rs) * 1000.0 / static_cast<double>(info.step_ms);
}

// ---- start and resume -------------------------------------------------------------------------------

void RecSession::begin_part(int64_t start_boot, int64_t start_unix) {
  RecPart& p = info_.parts[info_.part_count++];
  p.k = static_cast<uint16_t>(info_.part_count);
  p.start_boot_ms = start_boot;
  p.start_unix_ms = start_unix > 0 ? start_unix : 0;
  header_.part = p.k;
  header_.start_boot_ms = p.start_boot_ms;
  header_.start_unix_ms = p.start_unix_ms;
  p.length_ms = 0;
  part_bytes_ = 0;
  tail_dirty_ = false;
  provisional_ = false;
  part_end_ = -1;
  parked_ = false;
}

bool RecSession::start(RecFiles& f, const RecInfo& info, const PartHeader& header, int64_t now_boot,
                       int64_t now_unix, char* why, size_t why_size) {
  TextBuf t(why, why_size);
  if (active_) {
    t.s("A recording is already running.");
    return false;
  }
  info_ = info;
  info_.created_unix_ms = now_unix > 0 ? now_unix : 0;
  info_.recording = true;
  info_.end = RecEnd::none;
  info_.end_text[0] = '\0';
  info_.ended_unix_ms = 0;
  info_.part_count = 0;
  info_.dropped_readings = 0;
  info_.markers_dropped = 0;
  header_ = header;
  header_.kind = info_.kind();
  header_.step_ms = info_.step_ms;
  set_text(header_.id, info_.id);
  set_text(header_.name, info_.name);
  header_.source = info_.source;
  set_text(header_.source_name, info_.source_name);
  if (!set_channels(header_, info_.channels, info_.channel_count)) {
    t.s("The channels are not valid.");
    return false;
  }
  closed_ = ClosedParts();
  closed_elapsed_ = 0;
  markers_ = 0;
  tail_until_ = -1;
  failures_ = 0;
  retry_at_ = 0;
  saved_at_ = -1;
  part_change_ = false;
  low_warned_ = false;
  full_ = false;
  begin_part(now_boot, now_unix);
  RecWriter::Config cfg;
  cfg.kind = info_.kind();
  cfg.step_ms = info_.step_ms;
  cfg.start_boot_ms = now_boot;
  cfg.channels = info_.channels;
  cfg.channel_count = info_.channel_count;
  uint8_t hdr[kHeaderSize];
  if (!w_.begin(cfg) || !encode_header(header_, hdr)) {
    t.s("The recording's settings are not valid.");
    return false;
  }
  if (!f.write_info(info_) || !f.create_part(info_, 1, hdr)) {
    t.s("The recording could not be created on the flash: ").s(f.last_error()).s(".");
    return false;
  }
  part_bytes_ = kHeaderSize;
  active_ = true;
  char text[kRecTextSize];
  TextBuf e(text, sizeof text);
  e.s("Recording \"").s(info_.name).s("\" started: ").i(info_.channel_count)
      .s(info_.channel_count == 1 ? " channel " : " channels ");
  if (info_.step_ms == 0) {
    e.s("at every reading");
  } else {
    e.s("every ").dur_ms(info_.step_ms);
  }
  const int64_t left = left_s(f.free_for_recordings());
  e.s(", room for about ").dur_ms(left * 1000).s(".");
  f.event(0, "recording_started", text);
  return true;
}

void RecSession::end_at_resume(RecFiles& f, RecEnd end, const char* text, const char* what, int64_t now_unix) {
  info_.recording = false;
  info_.end = end;
  copy_text(info_.end_text, sizeof info_.end_text, text);
  info_.ended_unix_ms = now_unix > 0 ? now_unix : 0;
  f.write_info(info_);
  char ev[kRecTextSize];
  TextBuf(ev, sizeof ev).s("Recording \"").s(info_.name).s("\" ").s(what);
  f.event(0, "recording_stopped", ev);
  active_ = false;
}

bool RecSession::resume(RecFiles& f, const RecInfo& stored, const PartHeader& header, const ClosedParts& closed,
                        int64_t now_boot, int64_t now_unix, int64_t prev_end_unix, bool session_alive) {
  info_ = stored;
  header_ = header;
  header_.kind = info_.kind();
  header_.step_ms = info_.step_ms;
  set_text(header_.id, info_.id);
  set_text(header_.name, info_.name);
  header_.source = info_.source;
  set_text(header_.source_name, info_.source_name);
  closed_ = closed;
  closed_elapsed_ = closed.elapsed_ms;
  markers_ = closed.markers;
  tail_until_ = -1;
  failures_ = 0;
  retry_at_ = 0;
  saved_at_ = -1;
  part_change_ = false;
  low_warned_ = false;
  full_ = false;
  if (!set_channels(header_, info_.channels, info_.channel_count) || info_.part_count == 0) {
    active_ = false;
    info_.recording = false;
    info_.end = RecEnd::error;
    copy_text(info_.end_text, sizeof info_.end_text, "The recording stopped: its stored settings could not be read.");
    info_.ended_unix_ms = now_unix > 0 ? now_unix : 0;
    f.write_info(info_);
    return false;
  }
  if (info_.part_count >= kMaxParts) {
    // A 16th restart would start part 17: a boot loop must not fill the flash with tiny parts.
    end_at_resume(f, RecEnd::parts, "Stopped after 16 restarts of the controller.",
                  "stopped after 16 restarts of the controller.", now_unix);
    return false;
  }
  if (info_.max_duration_ms > 0 && closed_elapsed_ >= info_.max_duration_ms) {
    // The set length was used up before the restart (it ended in the last moments): no new part.
    char text[kRecTextSize];
    TextBuf(text, sizeof text).s("Stopped after the set ").dur_ms(info_.max_duration_ms).s(".");
    char what[kRecTextSize];
    TextBuf(what, sizeof what).s("stopped after the set ").dur_ms(info_.max_duration_ms).s(".");
    end_at_resume(f, RecEnd::max_duration, text, what, now_unix);
    return false;
  }
  begin_part(now_boot, now_unix);
  RecWriter::Config cfg;
  cfg.kind = info_.kind();
  cfg.step_ms = info_.step_ms;
  cfg.start_boot_ms = now_boot;
  cfg.channels = info_.channels;
  cfg.channel_count = info_.channel_count;
  uint8_t hdr[kHeaderSize];
  if (!w_.begin(cfg) || !encode_header(header_, hdr) || !f.write_info(info_) ||
      !f.create_part(info_, part().k, hdr)) {
    active_ = false;
    info_.part_count--;
    info_.recording = false;
    info_.end = RecEnd::error;
    TextBuf(info_.end_text, sizeof info_.end_text)
        .s("The recording stopped: writing to the flash failed (").s(f.last_error()).s(").");
    info_.ended_unix_ms = now_unix > 0 ? now_unix : 0;
    f.write_info(info_);
    char text[kRecTextSize];
    TextBuf(text, sizeof text).s("Recording \"").s(info_.name).s("\" stopped: writing to the flash failed (")
        .s(f.last_error()).s(").");
    f.event(2, "recording_error", text);
    return false;
  }
  part_bytes_ = kHeaderSize;
  active_ = true;
  char text[kMarkerTextSize + 1];
  TextBuf m(text, sizeof text);
  if (prev_end_unix > 0 && now_unix > 0 && now_unix >= prev_end_unix) {
    m.s("The controller restarted; the recording was off for ").dur_ms(now_unix - prev_end_unix).s(".");
  } else {
    m.s("The controller restarted; how long the recording was off is not known (the clock was not set).");
  }
  put_marker(f, static_cast<uint8_t>(MarkerKind::event), 1, "recording_resumed", text, now_boot);
  char ev[kRecTextSize];
  TextBuf(ev, sizeof ev).s("Recording \"").s(info_.name).s("\" goes on after a restart of the controller (part ")
      .i(part().k).s(").");
  f.event(1, "recording_resumed", ev);
  if (!session_alive && info_.source != Source::manual) session_ended(now_boot);
  return true;
}

// ---- writing ------------------------------------------------------------------------------------------

bool RecSession::write_some(RecFiles& f, int64_t now_boot, size_t n, bool provisional) {
  if (n == 0) return true;
  if (now_boot < retry_at_) return false;
  if (f.free_for_recordings() < static_cast<int64_t>(n) + kFullMarginBytes) {
    full_ = true;  // a clean stop at the next poll, never an error
    return false;
  }
  // At the committed length: a retry overwrites what a failed write left (a part of it, or all of
  // it when only the fsync failed) instead of appending after it.
  if (provisional) provisional_ = true;  // also when it fails: the file may hold the record
  if (!f.write_part(info_, part().k, part_bytes_, w_.data(), n)) {
    tail_dirty_ = true;
    retry_at_ = now_boot + kRetryMs;
    if (++failures_ >= kMaxWriteFailures) {
      cut_tail(f);
      char text[kRecTextSize];
      TextBuf(text, sizeof text).s("The recording stopped: writing to the flash failed (").s(f.last_error()).s(").");
      active_ = false;  // stop() writes nothing more
      info_.recording = false;
      info_.end = RecEnd::error;
      copy_text(info_.end_text, sizeof info_.end_text, text);
      f.write_info(info_);
      char ev[kRecTextSize];
      TextBuf(ev, sizeof ev).s("Recording \"").s(info_.name).s("\" stopped: writing to the flash failed (")
          .s(f.last_error()).s(").");
      f.event(2, "recording_error", ev);
    }
    return false;
  }
  failures_ = 0;
  tail_dirty_ = false;  // the write cut the file to the committed length first
  if (provisional) {
    // The pending bytes are committed; the open step's record after them is not: the next write
    // goes after the pending bytes and replaces it.
    part_bytes_ += w_.pending();
    w_.consume_provisional();
    provisional_ = true;
  } else {
    part_bytes_ += n;
    w_.consume(n);
    provisional_ = false;
  }
  return true;
}

size_t RecSession::write_size() const {
  // After a provisional record the next write is not cut at a block boundary: it begins with the
  // step that replaces that record, and a cut inside it would leave the step's readings on the
  // flash only as a cut-off record until the write after it.
  return provisional_ ? w_.pending() : w_.block_aligned(part_bytes_);
}

bool RecSession::write_provisional(RecFiles& f, int64_t now_boot) {
  const FlushChunk c = w_.provisional();
  return write_some(f, now_boot, c.size, true);
}

void RecSession::cut_tail(RecFiles& f) {
  // What a failed write left after the committed length is a prefix of the bytes that were pending
  // then (the buffer only grows until a write works), each at its own place: a whole record there
  // is the true record of its step, never a repeat or a shifted one, and a cut-off one is ignored
  // by readers. (After a provisional write that failed, a whole record there is the open step's
  // record with the readings it had then: true too.) Cutting it keeps the file to what the session
  // counted; when the cut fails too, what stays is still correct. A provisional record that was
  // written and not replaced (the end found the flash full) is not cut: it holds good readings.
  if (tail_dirty_ && f.write_part(info_, part().k, part_bytes_, nullptr, 0)) tail_dirty_ = false;
}

bool RecSession::close_part(RecFiles& f, int64_t end_ms, int64_t now_boot) {
  for (int guard = 0; guard < 4096 && active_; ++guard) {
    const FlushChunk c = w_.flush(true, end_ms);
    if (c.size > 0) {
      retry_at_ = 0;
      if (!write_some(f, now_boot, c.size)) {
        if (full_ || !active_) return false;  // full: what did not fit is not written; error: ended
        continue;                              // a failed write: try again (up to the third failure)
      }
    }
    if (c.done && w_.pending() == 0) return true;
  }
  return false;
}

bool RecSession::write_pending(RecFiles& f, int64_t now_boot) {
  for (int guard = 0; guard < 64 && active_; ++guard) {
    if (w_.pending() > 0 && w_.should_flush(now_boot)) {
      // Cut where LittleFS's next block begins: the next append then has no partly written block to copy.
      if (!write_some(f, now_boot, write_size())) return false;
      continue;
    }
    // The open step's oldest reading not on the flash is 30 s old: the step as it stands, after
    // what is pending (a rest left by a block cut), so a power cut loses at most the last 30 s
    // also with long steps.
    if (w_.provisional_due(now_boot)) return write_provisional(f, now_boot);
    return true;
  }
  return true;
}

void RecSession::save_now(RecFiles& f, int64_t now_boot) {
  if (!active_ || parked_ || part_change_) return;
  if (saved_at_ >= 0 && now_boot - saved_at_ < kSaveNowGapMs) return;
  const FlushChunk c = w_.provisional();  // the pending bytes and the open step's readings
  const bool open = c.size > 0;
  const size_t n = open ? c.size : w_.pending();
  if (n > 0 && write_some(f, now_boot, n, open)) saved_at_ = now_boot;
}

void RecSession::new_part_at_limit(RecFiles& f, int64_t t_ms, int64_t now_boot, int64_t now_unix) {
  if (!part_change_) {
    part_change_ = true;
    part_change_t_ = t_ms;  // the next part's time 0: the first reading that did not fit
  }
  finish_part_change(f, now_boot, now_unix);
}

bool RecSession::finish_part_change(RecFiles& f, int64_t now_boot, int64_t now_unix) {
  if (!part_change_ || !active_) return false;
  // Close this part as usual. A failed write keeps the change pending: poll() tries again after
  // kRetryMs, and the third failure in a row ends the recording (write_some).
  for (int guard = 0; guard < 64; ++guard) {
    const FlushChunk c = w_.flush(true, part_change_t_);
    if (c.size > 0 && !write_some(f, now_boot, c.size)) return false;
    if (c.done && w_.pending() == 0) break;
  }
  if (w_.pending() > 0) return false;
  part_change_ = false;
  const int64_t t_ms = part_change_t_;
  if (info_.part_count >= kMaxParts) {
    // Before the part is counted as closed: the end's statistics count it once, as the current one.
    stop(f, RecEnd::parts, "Stopped after 16 parts.", now_boot, now_unix);
    return false;
  }
  closed_.bytes += part_bytes_;
  closed_.length_ms += w_.length_ms();
  closed_.gaps += w_.gap_runs();
  closed_.gap_ms += w_.gap_ms();
  // The old part ran up to the new part's time 0 (the first reading that did not fit).
  info_.parts[info_.part_count - 1].length_ms = t_ms - part().start_boot_ms;
  closed_elapsed_ += info_.parts[info_.part_count - 1].length_ms;
  const PartHeader next = RecWriter::next_part_header(header_, t_ms);
  info_.parts[info_.part_count].k = static_cast<uint16_t>(info_.part_count + 1);
  info_.parts[info_.part_count].start_boot_ms = next.start_boot_ms;
  info_.parts[info_.part_count].start_unix_ms = next.start_unix_ms;
  info_.parts[info_.part_count].length_ms = 0;
  info_.part_count++;
  header_ = next;
  uint8_t hdr[kHeaderSize];
  if (!encode_header(header_, hdr) || !w_.begin_next_part(t_ms) || !f.write_info(info_) ||
      !f.create_part(info_, part().k, hdr)) {
    info_.part_count--;
    stop(f, RecEnd::error, "The recording stopped: writing to the flash failed (a new part).", now_boot, now_unix);
    return false;
  }
  part_bytes_ = kHeaderSize;
  tail_dirty_ = false;
  put_marker(f, static_cast<uint8_t>(MarkerKind::event), 0, "recording_part",
             "A new part started after 49 days (the time field's limit).", t_ms);
  return true;
}

void RecSession::add(RecFiles& f, int64_t t_ms, const float* values, const bool* fresh, int64_t now_boot,
                     int64_t now_unix) {
  if (!active_ || parked_) return;
  if (past_limit(t_ms)) {
    // A reading at or after the set length is not part of the recording: it ends at the limit.
    stop_at_limit(f, now_boot, now_unix);
    return;
  }
  if (part_change_ && !finish_part_change(f, now_boot, now_unix)) {
    // The part at the 49.7-day limit could not be closed yet (a failed write): this reading has no
    // part to go to. Counted, never silently lost; poll() tries again.
    if (active_) ++info_.dropped_readings;
    return;
  }
  for (int guard = 0; guard < 64 && active_; ++guard) {
    const AddResult r = w_.add(t_ms, values, fresh);
    if (r == AddResult::busy) {
      // A full buffer or gaps still owed: write, then give it again.
      const size_t n = write_size();
      if (!write_some(f, now_boot, n > 0 ? n : w_.pending())) {
        ++info_.dropped_readings;  // no room to write now (it ends at the next poll if full)
        return;
      }
      continue;
    }
    if (r == AddResult::part_full) {
      new_part_at_limit(f, t_ms, now_boot, now_unix);
      if (part_change_) {
        if (active_) ++info_.dropped_readings;  // the new part is not made yet: this reading is lost
        return;
      }
      continue;
    }
    if (r == AddResult::dropped_old) ++info_.dropped_readings;
    break;
  }
  if (active_) write_pending(f, now_boot);
}

void RecSession::poll(RecFiles& f, int64_t now_boot, int64_t now_unix) {
  if (!active_ || parked_) return;
  if (part_change_) finish_part_change(f, now_boot, now_unix);  // a failed change at the 49.7-day limit
  if (!active_) return;
  write_pending(f, now_boot);
  if (!active_) return;
  if (full_) {
    char text[kRecTextSize];
    TextBuf(text, sizeof text).s("The flash is full: the recording stopped at ").dur_ms(elapsed_ms(now_boot))
        .s(". Delete old recordings to make room.");
    stop(f, RecEnd::full, text, now_boot, now_unix);
    return;
  }
  if (past_limit(now_boot)) {  // also while the supply does not answer: the clock goes on
    stop_at_limit(f, now_boot, now_unix);
    return;
  }
  if (tail_until_ >= 0 && now_boot >= tail_until_) {
    stop(f, RecEnd::session_ended,
         info_.source == Source::run ? "The run ended; recorded 60 s more." : "The charge ended; recorded 60 s more.",
         now_boot, now_unix);
    return;
  }
  if (!low_warned_) {
    const int64_t free_bytes = f.free_for_recordings();
    const int64_t left = left_s(free_bytes);
    if (left < kLowSpaceS || static_cast<double>(free_bytes) < 0.05 * static_cast<double>(bytes())) {
      low_warned_ = true;
      char text[kRecTextSize];
      TextBuf(text, sizeof text).s("Recording \"").s(info_.name).s("\": room for only ").dur_ms(left * 1000)
          .s(" more.");
      f.event(1, "recording_low_space", text);
    }
  }
}

bool RecSession::past_limit(int64_t t_boot) const {
  return info_.max_duration_ms > 0 && elapsed_ms(t_boot) >= info_.max_duration_ms;
}

void RecSession::stop_at_limit(RecFiles& f, int64_t now_boot, int64_t now_unix) {
  // It ends at the limit itself, not at this moment (a loop may come late): the steps up to the
  // limit are closed, none after it.
  int64_t at = part().start_boot_ms + (info_.max_duration_ms - closed_elapsed_);
  if (at > now_boot) at = now_boot;
  if (at < part().start_boot_ms) at = part().start_boot_ms;
  char text[kRecTextSize];
  TextBuf(text, sizeof text).s("Stopped after the set ").dur_ms(info_.max_duration_ms).s(".");
  stop(f, RecEnd::max_duration, text, at, now_unix > 0 ? now_unix - (now_boot - at) : 0);
}

void RecSession::flush_for_reboot(RecFiles& f, int64_t now_boot) {
  if (!active_ || parked_) return;
  // The part ends now (or where a 49.7-day change that waits for a write put its end): the open
  // step as it is, the steps without a reading up to then as gaps. After the boot the recording
  // goes on as the next part, which starts then; nothing of this part is carried over.
  const int64_t end = part_change_ ? part_change_t_ : now_boot;
  part_change_ = false;
  close_part(f, end, now_boot);
  if (!active_) return;  // ended by the write failure itself (end error)
  cut_tail(f);           // full: what did not fit is not written, and the resume finds it full
  parked_ = true;
  part_end_ = end;
  info_.parts[info_.part_count - 1].length_ms = end > part().start_boot_ms ? end - part().start_boot_ms : 0;
  f.write_info(info_);  // the length for the resume: the "off for" time and the maximum duration
}

void RecSession::session_ended(int64_t now_boot) {
  if (active_ && tail_until_ < 0) tail_until_ = now_boot + kSessionTailMs;
}

void RecSession::stop(RecFiles& f, RecEnd end, const char* text, int64_t now_boot, int64_t now_unix) {
  if (!active_) return;
  // The rest of the part: the open step, and the steps up to now as gaps, in batches. After a
  // reboot's flush the part is closed already: nothing more is written.
  if (!parked_) close_part(f, now_boot, now_boot);
  if (!active_ && info_.end == RecEnd::error) return;  // ended by the write failure itself
  cut_tail(f);
  if (!parked_) {
    part_end_ = now_boot;
    info_.parts[info_.part_count - 1].length_ms =
        now_boot > part().start_boot_ms ? now_boot - part().start_boot_ms : 0;
  }
  active_ = false;
  info_.recording = false;
  info_.end = end;
  copy_text(info_.end_text, sizeof info_.end_text, text);
  info_.ended_unix_ms = now_unix > 0 ? now_unix : 0;
  f.write_info(info_);
  char ev[kRecTextSize];
  TextBuf e(ev, sizeof ev);
  e.s("Recording \"").s(info_.name).s("\" stopped");
  if (end == RecEnd::full) {
    e.s(": the flash is full.");
    f.event(1, "recording_full", ev);
    return;
  }
  e.s(": ").dur_ms(duration_ms()).s(", ");
  size_text(e, bytes());
  e.s(".");
  f.event(0, "recording_stopped", ev);
}

void RecSession::rename(const char* name) { copy_text(info_.name, sizeof info_.name, name); }

// ---- markers ----------------------------------------------------------------------------------------

int RecSession::put_marker(RecFiles& f, uint8_t kind, uint8_t level, const char* name, const char* text,
                           int64_t now_boot) {
  // The space rule holds for markers as for records: a client must not fill the flash with notes.
  if (f.free_for_recordings() < static_cast<int64_t>(kMarkerSize) + kFullMarginBytes) return 507;
  Marker m;
  m.part = part().k;
  m.kind = static_cast<MarkerKind>(kind);
  m.level = level > 2 ? 2 : level;
  m.t_ms = rel_ms(now_boot, part().start_boot_ms);
  set_text(m.name, name != nullptr ? name : "");
  set_text(m.text, text != nullptr ? text : "");
  uint8_t rec[kMarkerSize];
  encode_marker(m, rec);
  // At its number: a marker whose write failed (and may have left bytes) is overwritten by the next.
  if (!f.write_marker(info_, markers_, rec)) return 500;
  ++markers_;
  return 0;
}

void RecSession::fill_part_clock(int64_t offset_ms, RecFiles& f) {
  if (!active_ || offset_ms <= 0 || info_.part_count == 0) return;
  RecPart& p = info_.parts[info_.part_count - 1];
  if (p.start_unix_ms > 0) return;
  p.start_unix_ms = p.start_boot_ms + offset_ms;
  f.write_info(info_);
}

void RecSession::event_marker(RecFiles& f, uint8_t level, const char* name, const char* text, int64_t event_boot) {
  if (!active_) return;
  if (markers_ >= kMaxMarkers || put_marker(f, static_cast<uint8_t>(MarkerKind::event), level, name, text, event_boot) != 0)
    ++info_.markers_dropped;
}

int RecSession::note(RecFiles& f, const char* text, int64_t now_boot) {
  if (!active_) return 409;
  if (text == nullptr || text[0] == '\0' || std::strlen(text) > kMarkerTextSize) return 422;
  if (markers_ >= kMaxMarkers) return 409;
  const int r = put_marker(f, static_cast<uint8_t>(MarkerKind::note), 0, "", text, now_boot);
  return r == 0 ? 200 : r;
}

// ---- statistics -------------------------------------------------------------------------------------

uint64_t RecSession::bytes() const { return closed_.bytes + part_bytes_ + w_.pending(); }

int64_t RecSession::duration_ms() const { return closed_.length_ms + w_.length_ms(); }

int64_t RecSession::elapsed_ms(int64_t now_boot) const {
  if (info_.part_count == 0) return closed_elapsed_;
  const int64_t end = part_end_ >= 0 && part_end_ < now_boot ? part_end_ : now_boot;
  const int64_t d = end - part().start_boot_ms;
  return closed_elapsed_ + (d > 0 ? d : 0);
}

int64_t RecSession::left_s(int64_t free_bytes) const {
  const double rate = rec_bytes_per_s(info_);
  const double room = static_cast<double>(free_bytes) - static_cast<double>(w_.pending());
  if (rate <= 0 || room <= 0) return 0;
  return static_cast<int64_t>(room / rate);
}

}  // namespace rec
}  // namespace rdc
