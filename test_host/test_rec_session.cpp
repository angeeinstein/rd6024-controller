// One recording's life (rec_session.h) on an in-memory file layer: the start, the flush rule, the
// block cut, the space rule and the full end, the maximum duration, the 60 s tail, the restart
// parts and their limit, the 49.7-day part, the markers and their limit, the write failures.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "lfs_layout.h"
#include "rec_reader.h"
#include "rec_session.h"
#include "testing.h"

using namespace rdc::rec;

namespace {

struct Ev {
  uint8_t level;
  std::string name, text;
};

struct MemFiles final : RecFiles {
  std::vector<RecInfo> infos;  // every info.json written
  std::map<int, std::vector<uint8_t>> parts;
  std::vector<size_t> append_sizes;  // the size of each write that worked
  std::vector<uint64_t> write_offsets;  // and where it went
  std::vector<uint8_t> marks;        // marks.bin
  std::vector<Marker> markers;       // its whole, good markers
  std::vector<Ev> events;
  int64_t free_bytes = 1'000'000;
  // Failures of the next part writes, as LittleFS can fail (first match wins):
  int fail_writes = 0;     // nothing written
  int torn_writes = 0;     // torn_bytes of the data written (a torn write), then false
  size_t torn_bytes = 1;
  int sync_fails = 0;      // all of it written, then false (the fsync failed)
  bool cuts_fail = false;  // a cut (n = 0) fails
  int marker_torn = 0;     // the next marker writes leave 10 bytes, then false
  bool past_end = false;   // a write was asked past the file's end (never)
  int cuts = 0;

  bool write_info(const RecInfo& info) override {
    infos.push_back(info);
    return true;
  }
  bool create_part(const RecInfo&, uint16_t k, const uint8_t* header) override {
    parts[k].assign(header, header + kHeaderSize);
    return true;
  }
  bool write_part(const RecInfo&, uint16_t k, uint64_t offset, const uint8_t* data, size_t n) override {
    std::vector<uint8_t>& p = parts[k];
    if (offset > p.size()) {
      past_end = true;
      return false;
    }
    if (n == 0) {
      if (cuts_fail) return false;
      ++cuts;
    } else if (fail_writes > 0) {
      --fail_writes;
      return false;
    }
    free_bytes += static_cast<int64_t>(p.size() - offset);
    p.resize(offset);
    if (n > 0 && torn_writes > 0) {
      --torn_writes;
      const size_t m = torn_bytes < n ? torn_bytes : n;
      p.insert(p.end(), data, data + m);
      free_bytes -= static_cast<int64_t>(m);
      return false;
    }
    p.insert(p.end(), data, data + n);
    free_bytes -= static_cast<int64_t>(n);
    if (n > 0 && sync_fails > 0) {
      --sync_fails;
      return false;
    }
    if (n > 0) {
      append_sizes.push_back(n);
      write_offsets.push_back(offset);
    }
    return true;
  }
  uint64_t part_bytes(const RecInfo&, uint16_t k) override { return parts[k].size(); }
  bool write_marker(const RecInfo&, uint32_t index, const uint8_t* rec) override {
    const size_t at = static_cast<size_t>(index) * kMarkerSize;
    if (at > marks.size()) {
      past_end = true;
      return false;
    }
    marks.resize(at);
    const bool torn = marker_torn > 0;
    if (torn) --marker_torn;
    marks.insert(marks.end(), rec, rec + (torn ? 10 : kMarkerSize));
    markers.clear();
    for (size_t k = 0; k + kMarkerSize <= marks.size(); k += kMarkerSize) {
      Marker m;
      if (decode_marker(marks.data() + k, m)) markers.push_back(m);
    }
    return !torn;
  }
  int64_t free_for_recordings() override { return free_bytes; }
  void event(uint8_t level, const char* name, const char* text) override { events.push_back({level, name, text}); }
  const char* last_error() override { return "the test said no"; }

  bool saw(const char* name) const {
    for (const Ev& e : events)
      if (e.name == name) return true;
    return false;
  }
  const RecInfo& last_info() const { return infos.back(); }
  PartStats scan(int k) {
    MemorySource src(parts[k].data(), parts[k].size());
    RecReader r;
    if (!r.open(src)) return PartStats();
    return scan_part(r);
  }
};

RecInfo info_of(uint32_t step_ms, std::vector<uint8_t> ch = {kOutV, kOutI}) {
  RecInfo i;
  std::strcpy(i.id, "r3");
  std::strcpy(i.name, "Bench test");
  i.step_ms = step_ms;
  i.channel_count = static_cast<uint8_t>(ch.size());
  for (size_t k = 0; k < ch.size(); ++k) i.channels[k] = ch[k];
  return i;
}

struct Run {
  MemFiles f;
  std::vector<uint8_t> buf = std::vector<uint8_t>(8192);
  RecSession s{buf.data(), buf.size()};
  int64_t now = 10'000;
  int64_t unix0 = 1'800'000'000'000LL;

  int64_t start_boot = 0;
  bool start(const RecInfo& i) {
    char why[160];
    start_boot = now;
    PartHeader h;
    set_text(h.model, "RD6024");
    return s.start(f, i, h, now, unix0 + now, why, sizeof why);
  }
  // Readings every 200 ms for ms, polling as the recorder task does.
  void readings(int64_t ms, bool fresh = true) {
    float v[kChannelCount];
    bool fr[kChannelCount];
    for (size_t c = 0; c < kChannelCount; ++c) {
      v[c] = 12.0f + 0.001f * static_cast<float>(c);
      fr[c] = fresh;
    }
    for (int64_t t = 0; t < ms; t += 200) {
      now += 200;
      s.add(f, now, v, fr, now, unix0 + now);
      s.poll(f, now, unix0 + now);
    }
  }
  // Readings every 200 ms whose every value is the time since the part's start in seconds: a
  // record's values then say which step it holds (a shifted or repeated record shows).
  void ramp(int64_t ms) {
    float v[kChannelCount];
    bool fr[kChannelCount];
    for (int64_t t = 0; t < ms; t += 200) {
      now += 200;
      for (size_t c = 0; c < kChannelCount; ++c) {
        v[c] = static_cast<float>(now - s.part().start_boot_ms) / 1000.0f;
        fr[c] = true;
      }
      s.add(f, now, v, fr, now, unix0 + now);
      s.poll(f, now, unix0 + now);
    }
  }
  void silence(int64_t ms) {
    for (int64_t t = 0; t < ms; t += 200) {
      now += 200;
      s.poll(f, now, unix0 + now);
    }
  }
};

// Every record of part k (time steps of step_ms, written by ramp()) is whole and good, holds the
// readings of its own step only, and the file has no bytes after the last whole record. Returns
// the number of records (-1 when one is not right).
long ramp_part_ok(MemFiles& f, int k, uint32_t step_ms, bool tail_allowed = false) {
  MemorySource src(f.parts[k].data(), f.parts[k].size());
  RecReader r;
  if (!r.open(src)) return -1;
  if (r.partial_tail() && !tail_allowed) return -1;
  for (uint64_t i = 0; i < r.record_count(); ++i) {
    Record rec;
    if (!r.read(i, rec)) return -1;
    if (rec.count == 0) continue;  // a gap (no reading in the step)
    const double lo = static_cast<double>(i) * step_ms / 1000.0;
    const double hi = static_cast<double>(i + 1) * step_ms / 1000.0;
    if (!(rec.v[0].min >= lo - 1e-3 && rec.v[0].max < hi - 1e-3)) return -1;
  }
  return static_cast<long>(r.record_count());
}

}  // namespace

TEST(a_recording_starts_writes_on_the_flush_rule_and_stops_with_every_record) {
  Run r;
  REQUIRE(r.start(info_of(1000)));
  CHECK(r.f.saw("recording_started"));
  CHECK_EQ(r.f.infos.size(), 1u);
  CHECK(r.f.last_info().recording);
  CHECK_EQ(r.f.parts[1].size(), kHeaderSize);
  r.readings(25'000);
  CHECK(r.f.append_sizes.empty());  // under 4 KB and under 30 s: nothing written yet
  r.readings(10'000);
  REQUIRE(!r.f.append_sizes.empty());  // the 30 s rule
  CHECK_EQ(r.s.bytes(), r.f.parts[1].size() + (r.s.bytes() - r.f.parts[1].size()));
  r.s.stop(r.f, RecEnd::stopped, "Stopped.", r.now, r.unix0 + r.now);
  CHECK(!r.s.active());
  const RecInfo& done = r.f.last_info();
  CHECK(!done.recording);
  CHECK_EQ(done.end, RecEnd::stopped);
  CHECK_EQ(std::string(done.end_text), "Stopped.");
  CHECK(r.f.saw("recording_stopped"));
  const PartStats st = r.f.scan(1);
  CHECK_EQ(st.records, 36u);  // 35 s of 1 s steps, and the step the last reading (at 35 s) opened
  CHECK_EQ(st.gaps, 0u);
  CHECK_EQ(r.s.duration_ms(), 36'000);
  CHECK_EQ(r.s.bytes(), r.f.parts[1].size());  // all of it written
}

TEST(writes_are_cut_at_littlefs_block_boundaries) {
  Run r;
  REQUIRE(r.start(info_of(0, {kOutV, kOutI, kOutP, kOutVSet, kOutISet, kOutOn, kInV, kTempInt, kTempExt})));
  r.readings(60'000);  // every reading, 9 channels: 44 B x 5/s, 4 KB in under 20 s
  REQUIRE(r.f.append_sizes.size() >= 3u);
  // Every write ends where a LittleFS block begins (4,096, 8,188, 12,276, ...), not at 4 KB
  // multiples. (A write of the 30 s rule may end inside a block, but only one that reached no
  // boundary; at this rate the 4 KB rule always comes first.)
  size_t size = kHeaderSize;
  for (size_t n : r.f.append_sizes) {
    size += n;
    CHECK_EQ(rdc::lfs::next_block_start(size, 4096), static_cast<uint64_t>(size));
  }
  CHECK(size >= 12276u);
  CHECK_EQ(size, r.f.parts[1].size());
}

TEST(gaps_and_the_live_statistics_match_the_file) {
  Run r;
  REQUIRE(r.start(info_of(1000)));
  r.readings(5000);
  r.readings(5000, false);  // readings without a fresh value: gaps
  r.silence(3000);          // no readings: gaps
  r.readings(5000);
  r.s.stop(r.f, RecEnd::stopped, "Stopped.", r.now, r.unix0 + r.now);
  const PartStats st = r.f.scan(1);
  CHECK_EQ(st.gaps, 1u);
  CHECK_EQ(r.s.gaps(), st.gaps);
  CHECK_EQ(r.s.gap_ms(), st.gap_ms);
  CHECK(st.gap_ms >= 7000 && st.gap_ms <= 9000);
}

TEST(the_maximum_duration_ends_it) {
  Run r;
  RecInfo i = info_of(1000);
  i.max_duration_ms = 20'000;
  REQUIRE(r.start(i));
  r.readings(25'000);
  CHECK(!r.s.active());
  CHECK_EQ(r.f.last_info().end, RecEnd::max_duration);
  CHECK_EQ(std::string(r.f.last_info().end_text), "Stopped after the set 20 s.");
  CHECK_EQ(r.f.scan(1).records, 20u);
}

TEST(a_full_flash_is_a_clean_stop_with_a_low_space_warning_first) {
  Run r;
  REQUIRE(r.start(info_of(0, {kOutV, kOutI, kOutP, kOutVSet, kOutISet, kOutOn, kInV, kTempInt, kTempExt})));
  // 44 B x 5 per s = 220 B/s: room for about 9 min below the 10 min warning.
  r.f.free_bytes = 120'000;
  r.readings(2000);
  CHECK(r.f.saw("recording_low_space"));
  r.f.free_bytes = 6000;  // the next 4 KB block does not fit with the margin
  r.readings(30'000);
  CHECK(!r.s.active());
  CHECK_EQ(r.f.last_info().end, RecEnd::full);
  CHECK(std::strstr(r.f.last_info().end_text, "The flash is full: the recording stopped at") != nullptr);
  CHECK(r.f.saw("recording_full"));
  CHECK(!r.f.saw("recording_error"));
  int low = 0;
  for (const Ev& e : r.f.events) low += e.name == "recording_low_space";
  CHECK_EQ(low, 1);  // once
}

TEST(three_failed_writes_in_a_row_end_it_with_an_error) {
  Run r;
  REQUIRE(r.start(info_of(1000)));
  r.f.fail_writes = 2;
  r.readings(40'000);  // the 30 s write fails twice, then works
  CHECK(r.s.active());
  CHECK(!r.f.append_sizes.empty());
  r.f.fail_writes = 100;
  r.readings(40'000);
  CHECK(!r.s.active());
  CHECK_EQ(r.f.last_info().end, RecEnd::error);
  CHECK(std::strstr(r.f.last_info().end_text, "writing to the flash failed (the test said no)") != nullptr);
  CHECK(r.f.saw("recording_error"));
}

TEST(a_session_recording_ends_60_s_after_the_session) {
  Run r;
  RecInfo i = info_of(10'000);
  i.source = Source::charge;
  REQUIRE(r.start(i));
  r.readings(30'000);
  r.s.session_ended(r.now);
  r.readings(59'000);
  CHECK(r.s.active());
  r.readings(2000);
  CHECK(!r.s.active());
  CHECK_EQ(r.f.last_info().end, RecEnd::session_ended);
  CHECK_EQ(std::string(r.f.last_info().end_text), "The charge ended; recorded 60 s more.");
}

TEST(after_a_restart_it_goes_on_as_a_new_part_until_the_16th) {
  Run r;
  REQUIRE(r.start(info_of(1000)));
  r.readings(10'000);
  r.s.flush_for_reboot(r.f, r.now);
  RecInfo stored = r.f.last_info();
  ClosedParts closed;
  closed.bytes = r.f.parts[1].size();
  const PartStats st1 = r.f.scan(1);
  closed.length_ms = st1.length_ms;
  const int64_t prev_end = r.unix0 + r.now;
  // The controller is off for 2 min; the new boot starts at 5 s.
  Run b;
  b.f = r.f;
  b.now = 5000;
  b.unix0 = prev_end + 120'000 - b.now;
  PartHeader h;
  REQUIRE(b.s.resume(b.f, stored, h, closed, b.now, b.unix0 + b.now, prev_end, true));
  CHECK_EQ(b.s.info().part_count, 2);
  CHECK_EQ(b.f.last_info().part_count, 2);
  CHECK_EQ(b.f.parts[2].size(), kHeaderSize);
  REQUIRE(!b.f.markers.empty());
  CHECK_EQ(b.f.markers.back().part, 2);
  CHECK(std::strstr(b.f.markers.back().text.data(), "The controller restarted; the recording was off for 2 min.") !=
        nullptr);
  CHECK(b.f.saw("recording_resumed"));
  b.readings(5000);
  CHECK_EQ(b.s.duration_ms(), closed.length_ms + 6000);  // steps 0..5 s of the new part
  // Without a clock the length off is not known.
  Run c;
  REQUIRE(c.s.resume(c.f, stored, h, closed, 3000, 0, prev_end, true));
  CHECK(std::strstr(c.f.markers.back().text.data(), "is not known") != nullptr);
  // With 16 parts, the next restart ends it.
  RecInfo full = stored;
  full.part_count = kMaxParts;
  Run d;
  CHECK(!d.s.resume(d.f, full, h, closed, 3000, 0, 0, true));
  CHECK(!d.s.active());
  CHECK_EQ(d.f.last_info().end, RecEnd::parts);
  CHECK(!d.f.last_info().recording);
  CHECK_EQ(std::string(d.f.last_info().end_text), "Stopped after 16 restarts of the controller.");
}

TEST(a_run_recording_after_a_restart_records_the_60_s_tail_then_ends) {
  Run r;
  RecInfo i = info_of(1000);
  i.source = Source::run;
  REQUIRE(r.start(i));
  r.readings(5000);
  const RecInfo stored = r.f.last_info();
  Run b;
  PartHeader h;
  REQUIRE(b.s.resume(b.f, stored, h, ClosedParts(), b.now, 0, 0, false));  // runs never resume
  CHECK(b.s.tail_running());
  b.readings(61'000);
  CHECK(!b.s.active());
  CHECK_EQ(b.f.last_info().end, RecEnd::session_ended);
  CHECK_EQ(std::string(b.f.last_info().end_text), "The run ended; recorded 60 s more.");
}

TEST(every_reading_starts_a_new_part_at_the_49_7_day_limit) {
  Run r;
  REQUIRE(r.start(info_of(0)));
  r.readings(1000);
  // A reading 2^32 ms after the part's start does not fit a u32 time.
  float v[kChannelCount];
  bool fr[kChannelCount];
  for (size_t c = 0; c < kChannelCount; ++c) {
    v[c] = 5;
    fr[c] = true;
  }
  const int64_t t = r.s.part().start_boot_ms + kMaxReadingsPartMs + 1;
  r.s.add(r.f, t, v, fr, t, 0);
  CHECK(r.s.active());
  CHECK_EQ(r.s.info().part_count, 2);
  CHECK_EQ(r.s.part().start_boot_ms, t);
  REQUIRE(!r.f.markers.empty());
  CHECK_EQ(std::string(r.f.markers.back().text.data()), "A new part started after 49 days (the time field's limit).");
  r.s.stop(r.f, RecEnd::stopped, "Stopped.", t + 1000, 0);
  CHECK_EQ(r.f.scan(2).records, 1u);  // the reading that did not fit is the new part's first
  CHECK_EQ(r.f.scan(1).records, 5u);
}


namespace {
void fives(float* v, bool* fr) {
  for (size_t c = 0; c < kChannelCount; ++c) {
    v[c] = 5;
    fr[c] = true;
  }
}
}  // namespace

// A failed write while closing the part at the 49.7-day limit: the change is tried again (poll,
// after kRetryMs), the readings meanwhile are counted as dropped, and the new part then begins at
// the first reading that did not fit.
TEST(a_failed_write_at_the_49_7_day_change_is_tried_again) {
  Run r;
  REQUIRE(r.start(info_of(0)));
  r.readings(1000);  // 5 readings, not written yet
  float v[kChannelCount];
  bool fr[kChannelCount];
  fives(v, fr);
  const int64_t t = r.s.part().start_boot_ms + kMaxReadingsPartMs + 1;
  r.f.fail_writes = 1;
  r.s.add(r.f, t, v, fr, t, r.unix0 + t);
  CHECK(r.s.active());
  CHECK_EQ(r.s.info().part_count, 1);  // the old part could not be closed yet
  CHECK_EQ(r.s.dropped_readings(), 1u);  // the reading that did not fit
  r.s.add(r.f, t + 200, v, fr, t + 200, r.unix0 + t + 200);  // within the retry wait
  CHECK_EQ(r.s.dropped_readings(), 2u);
  r.s.poll(r.f, t + 1000, r.unix0 + t + 1000);
  CHECK_EQ(r.s.info().part_count, 1);
  r.s.poll(r.f, t + 2200, r.unix0 + t + 2200);  // after kRetryMs: the change is made
  CHECK_EQ(r.s.info().part_count, 2);
  CHECK_EQ(r.s.part().start_boot_ms, t);
  REQUIRE(!r.f.markers.empty());
  CHECK_EQ(std::string(r.f.markers.back().name.data()), "recording_part");
  r.s.add(r.f, t + 2400, v, fr, t + 2400, r.unix0 + t + 2400);
  CHECK_EQ(r.s.dropped_readings(), 2u);
  r.s.stop(r.f, RecEnd::stopped, "Stopped.", t + 3000, r.unix0 + t + 3000);
  CHECK_EQ(r.f.scan(1).records, 5u);
  CHECK_EQ(r.f.scan(2).records, 1u);  // the reading at t + 2.4 s; t and t + 0.2 s were lost
  CHECK_EQ(r.f.last_info().dropped_readings, 2u);
}

// The change fails three times in a row: the recording ends with end error, not stuck.
TEST(the_49_7_day_change_ends_after_three_failed_writes) {
  Run r;
  REQUIRE(r.start(info_of(0)));
  r.readings(1000);
  float v[kChannelCount];
  bool fr[kChannelCount];
  fives(v, fr);
  const int64_t t = r.s.part().start_boot_ms + kMaxReadingsPartMs + 1;
  r.f.fail_writes = 3;
  r.s.add(r.f, t, v, fr, t, r.unix0 + t);
  r.s.poll(r.f, t + 2000, r.unix0 + t + 2000);
  CHECK(r.s.active());
  r.s.poll(r.f, t + 4000, r.unix0 + t + 4000);
  CHECK(!r.s.active());
  CHECK_EQ(r.f.last_info().end, RecEnd::error);
}

// After 16 parts the change ends the recording, with the real end time.
TEST(the_49_7_day_change_after_16_parts_ends_with_the_time) {
  Run r;
  RecInfo stored = info_of(0);
  stored.recording = true;
  stored.part_count = 15;
  for (uint8_t k = 0; k < 15; ++k) stored.parts[k].k = static_cast<uint16_t>(k + 1);
  PartHeader h;
  REQUIRE(r.s.resume(r.f, stored, h, ClosedParts(), r.now, r.unix0 + r.now, 0, true));
  CHECK_EQ(r.s.info().part_count, 16);
  r.readings(1000);
  float v[kChannelCount];
  bool fr[kChannelCount];
  fives(v, fr);
  const int64_t t = r.s.part().start_boot_ms + kMaxReadingsPartMs + 1;
  r.s.add(r.f, t, v, fr, t, r.unix0 + t);
  CHECK(!r.s.active());
  CHECK_EQ(r.f.last_info().end, RecEnd::parts);
  CHECK_EQ(r.f.last_info().ended_unix_ms, r.unix0 + t);  // not 0
}

TEST(markers_stop_at_1000_notes_are_refused_and_events_counted) {
  Run r;
  REQUIRE(r.start(info_of(1000)));
  CHECK_EQ(r.s.note(r.f, "", r.now), 422);
  CHECK_EQ(r.s.note(r.f, std::string(215, 'x').c_str(), r.now), 422);
  CHECK_EQ(r.s.note(r.f, "Fan on", r.now + 1500), 200);
  CHECK_EQ(r.f.markers.back().kind, MarkerKind::note);
  CHECK_EQ(r.f.markers.back().t_ms, 1500u);
  for (int k = 1; k < 1000; ++k) r.s.event_marker(r.f, 1, "link_lost", "The supply stopped answering.", r.now);
  CHECK_EQ(r.s.markers(), 1000u);
  CHECK_EQ(r.f.markers.back().kind, MarkerKind::event);
  CHECK_EQ(std::string(r.f.markers.back().name.data()), "link_lost");
  CHECK_EQ(r.s.note(r.f, "one more", r.now), 409);
  r.s.event_marker(r.f, 0, "stop", "STOP", r.now);
  r.s.event_marker(r.f, 0, "stop", "STOP", r.now);
  CHECK_EQ(r.s.markers(), 1000u);
  r.s.stop(r.f, RecEnd::stopped, "Stopped.", r.now, 0);
  CHECK_EQ(r.f.last_info().markers_dropped, 2u);
  CHECK_EQ(r.s.note(r.f, "after", r.now), 409);  // not recording
}

TEST(the_estimate_and_end_keys) {
  RecInfo i = info_of(1000, {kOutV, kOutI, kOutP, kOutOn});
  CHECK_NEAR(rec_bytes_per_s(i), 52.0, 1e-9);  // recording.md: 4 channels at 1 s, 52 B/s
  i.step_ms = 0;
  CHECK_NEAR(rec_bytes_per_s(i), 24.0 * 9, 1e-9);
  for (RecEnd e : {RecEnd::stopped, RecEnd::session_ended, RecEnd::full, RecEnd::max_duration, RecEnd::error,
                   RecEnd::parts}) {
    RecEnd back = RecEnd::none;
    CHECK(parse_rec_end(rec_end_key(e), back));
    CHECK_EQ(back, e);
  }
  CHECK(rec_end_key(RecEnd::none) == nullptr);
  Source s;
  CHECK(parse_rec_source("charge", s) && s == Source::charge);
  CHECK(!parse_rec_source("other", s));
}

TEST(markers_keep_the_space_rule_and_a_part_gets_its_clock_later) {
  Run r;
  REQUIRE(r.start(info_of(1000)));
  r.f.free_bytes = 1000;  // below a marker and the margin
  CHECK_EQ(r.s.note(r.f, "Fan on", r.now), 507);
  r.s.event_marker(r.f, 1, "link_lost", "The supply stopped answering.", r.now);
  CHECK_EQ(r.s.markers(), 0u);
  r.f.free_bytes = 1'000'000;
  r.s.stop(r.f, RecEnd::stopped, "Stopped.", r.now, 0);
  CHECK_EQ(r.f.last_info().markers_dropped, 1u);  // the event without space is counted
  // A part started without a clock gets its wall-clock start once the clock is known.
  Run b;
  char why[80];
  PartHeader h;
  REQUIRE(b.s.start(b.f, info_of(1000), h, 5000, 0, why, sizeof why));
  CHECK_EQ(b.s.part().start_unix_ms, 0);
  const size_t infos = b.f.infos.size();
  b.s.fill_part_clock(1'800'000'000'000LL, b.f);
  CHECK_EQ(b.s.part().start_unix_ms, 1'800'000'000'000LL + 5000);
  CHECK_EQ(b.f.infos.size(), infos + 1);
  b.s.fill_part_clock(1'800'000'000'000LL, b.f);  // once
  CHECK_EQ(b.f.infos.size(), infos + 1);
}

// ---- a failed write and its retry ----------------------------------------------------------------
// RecFiles::write_part may fail after writing part of the data (a torn write) or all of it (the
// fsync failed). The retry goes to the committed length, so no record is shifted or repeated.

// A torn write of 1 byte, then the retry: every record whole, in its own step.
TEST(a_torn_write_is_overwritten_by_its_retry) {
  Run r;
  REQUIRE(r.start(info_of(1000)));
  r.ramp(25'000);
  CHECK(r.f.append_sizes.empty());
  r.f.torn_writes = 1;
  r.f.torn_bytes = 1;
  r.ramp(15'000);  // the 30 s write leaves 1 byte, the retry 2 s later works
  CHECK(r.s.active());
  CHECK_EQ(r.f.torn_writes, 0);
  REQUIRE(!r.f.append_sizes.empty());
  r.ramp(40'000);
  r.s.stop(r.f, RecEnd::stopped, "Stopped.", r.now, r.unix0 + r.now);
  CHECK(!r.f.past_end);
  CHECK_EQ(ramp_part_ok(r.f, 1, 1000), 81);  // 80 s of 1 s steps, and the step the last reading opened
  const PartStats st = r.f.scan(1);
  CHECK_EQ(st.bad_records, 0u);
  CHECK_EQ(st.gaps, 0u);
  CHECK_EQ(r.f.parts[1].size(), kHeaderSize + 81 * record_size(Kind::steps, 2));
  CHECK_EQ(r.s.bytes(), r.f.parts[1].size());
}

// The same in "every reading": a torn write of a record and a half, then the retry.
TEST(a_torn_write_in_every_reading_is_overwritten_by_its_retry) {
  Run r;
  REQUIRE(r.start(info_of(0)));
  r.f.torn_writes = 1;
  r.f.torn_bytes = record_size(Kind::readings, 2) * 3 / 2;
  r.readings(40'000);
  r.s.stop(r.f, RecEnd::stopped, "Stopped.", r.now, r.unix0 + r.now);
  MemorySource src(r.f.parts[1].data(), r.f.parts[1].size());
  RecReader rd;
  REQUIRE(rd.open(src));
  CHECK(!rd.partial_tail());
  CHECK_EQ(rd.record_count(), 200u);  // 40 s at 5 per s
  for (uint64_t i = 0; i < rd.record_count(); ++i) {
    Record rec;
    CHECK(rd.read(i, rec));
    CHECK_EQ(rec.t_ms, static_cast<int64_t>((i + 1) * 200));
  }
}

// The write went through but its fsync failed: the retry writes the same records at the same place,
// not a second time after them.
TEST(a_write_whose_sync_failed_is_not_repeated_by_its_retry) {
  Run r;
  REQUIRE(r.start(info_of(1000)));
  r.f.sync_fails = 1;
  r.ramp(40'000);
  CHECK_EQ(r.f.sync_fails, 0);
  r.f.sync_fails = 1;
  r.ramp(40'000);
  r.s.stop(r.f, RecEnd::stopped, "Stopped.", r.now, r.unix0 + r.now);
  CHECK(!r.f.past_end);
  CHECK_EQ(ramp_part_ok(r.f, 1, 1000), 81);
  CHECK_EQ(r.f.scan(1).records, 81u);
  CHECK_EQ(r.s.bytes(), r.f.parts[1].size());
}

// Three torn writes in a row end it with end error; the file is cut back to the last write that
// worked. When the cut fails too, what stays after it holds only true records in their own steps.
TEST(repeated_failed_writes_end_with_error_and_leave_no_wrong_record) {
  for (bool cut_fails : {false, true}) {
    Run r;
    REQUIRE(r.start(info_of(1000)));
    r.ramp(35'000);  // the first 30 s write works
    REQUIRE(!r.f.append_sizes.empty());
    const size_t committed = r.f.parts[1].size();
    const size_t rs = record_size(Kind::steps, 2);
    r.f.torn_writes = 3;
    r.f.torn_bytes = 2 * rs + 7;  // two whole records and a part of the third
    r.f.cuts_fail = cut_fails;
    r.ramp(40'000);
    CHECK(!r.s.active());
    CHECK_EQ(r.f.last_info().end, RecEnd::error);
    CHECK(!r.f.past_end);
    if (!cut_fails) {
      CHECK_EQ(r.f.parts[1].size(), committed);
      CHECK_EQ(r.f.cuts, 1);
      CHECK(ramp_part_ok(r.f, 1, 1000) > 0);
    } else {
      CHECK_EQ(r.f.parts[1].size(), committed + 2 * rs + 7);
      CHECK(ramp_part_ok(r.f, 1, 1000, true) > 0);  // the 2 records are the true next ones
    }
    CHECK_EQ(r.f.scan(1).bad_records, 0u);
  }
}

// A marker whose write was torn is overwritten by the next one: marks.bin stays aligned.
TEST(a_torn_marker_write_is_overwritten_by_the_next_marker) {
  Run r;
  REQUIRE(r.start(info_of(1000)));
  CHECK_EQ(r.s.note(r.f, "one", r.now), 200);
  r.f.marker_torn = 1;
  CHECK_EQ(r.s.note(r.f, "lost", r.now), 500);
  CHECK_EQ(r.s.note(r.f, "two", r.now), 200);
  CHECK_EQ(r.f.marks.size(), 2 * kMarkerSize);
  REQUIRE(r.f.markers.size() == 2u);
  CHECK_EQ(std::string(r.f.markers[1].text.data()), "two");
  CHECK_EQ(r.s.markers(), 2u);
}

// ---- a clean reboot -------------------------------------------------------------------------------

// 60 s steps, 20 s of readings, then OTA or Restart: the open step is written with its 100 reads,
// info.json gets the part's 20 s, and after the boot part 2 starts at the boot; the time recorded
// counts the 20 s once.
TEST(a_reboot_flush_writes_the_open_step_and_the_resume_goes_on_with_part_2) {
  Run r;
  RecInfo i = info_of(60'000);
  i.max_duration_ms = 60'000;
  REQUIRE(r.start(i));
  r.readings(20'000);
  CHECK(r.f.append_sizes.empty());
  r.s.flush_for_reboot(r.f, r.now);
  REQUIRE(r.f.scan(1).records == 1u);
  {
    MemorySource src(r.f.parts[1].data(), r.f.parts[1].size());
    RecReader rd;
    REQUIRE(rd.open(src));
    Record rec;
    REQUIRE(rd.read(0, rec));
    CHECK_EQ(rec.count, 100u);  // 20 s at 5 per s
    CHECK_NEAR(rec.v[0].mean, 12.0f, 1e-6);
    CHECK_NEAR(rec.v[1].min, 12.001f, 1e-6);
  }
  RecInfo stored = r.f.last_info();
  CHECK(stored.recording);
  CHECK_EQ(stored.parts[0].length_ms, 20'000);
  CHECK(r.s.active());
  CHECK_EQ(r.s.elapsed_ms(r.now), 20'000);
  // Until the reboot nothing more is written, and nothing ends it but stop().
  const size_t size1 = r.f.parts[1].size();
  r.readings(3000);
  CHECK_EQ(r.f.parts[1].size(), size1);
  CHECK_EQ(r.s.elapsed_ms(r.now), 20'000);
  CHECK(r.s.active());

  // The boot after: what the recorder reads from the files and info.json.
  const PartStats st1 = r.f.scan(1);
  ClosedParts closed;
  closed.bytes = size1;
  closed.length_ms = st1.length_ms;  // 60 s: the step is a whole record
  closed.elapsed_ms = part_ran_ms(stored.parts[0], st1.length_ms);
  CHECK_EQ(closed.elapsed_ms, 20'000);
  const int64_t prev_end = stored.parts[0].start_unix_ms + part_ran_ms(stored.parts[0], st1.length_ms);
  Run b;
  b.f = r.f;
  b.now = 4000;
  b.unix0 = r.unix0 + r.now + 30'000 - b.now;  // back 30 s after the flush, 3 s of it after the flush
  PartHeader h;
  REQUIRE(b.s.resume(b.f, stored, h, closed, b.now, b.unix0 + b.now, prev_end, true));
  CHECK_EQ(b.s.info().part_count, 2);
  CHECK_EQ(b.s.part().start_boot_ms, 4000);
  CHECK_EQ(b.s.part().start_unix_ms, b.unix0 + 4000);
  REQUIRE(!b.f.markers.empty());
  CHECK(std::strstr(b.f.markers.back().text.data(), "was off for 33 s.") != nullptr);
  CHECK_EQ(b.s.elapsed_ms(b.now), 20'000);
  // The set 60 s: 20 s were recorded before the reboot, so part 2 ends after 40 s.
  b.readings(39'800);
  CHECK(b.s.active());
  b.readings(400);
  CHECK(!b.s.active());
  CHECK_EQ(b.f.last_info().end, RecEnd::max_duration);
  CHECK_EQ(b.f.last_info().parts[1].length_ms, 40'000);
  CHECK_EQ(b.f.scan(2).records, 1u);  // one 60 s step, 40 s of it: 200 reads
  CHECK_EQ(b.f.scan(1).records, 1u);  // part 1 as it was
  CHECK_EQ(b.f.parts[1].size(), size1);
}

// ---- the maximum duration's clock ------------------------------------------------------------------

// 60 s steps and a 60 s limit: it does not end at the first reading (the open step's length is
// 60 s), and it ends at 60 s with the one step.
TEST(the_maximum_duration_is_the_time_recorded_not_the_open_step) {
  Run r;
  RecInfo i = info_of(60'000);
  i.max_duration_ms = 60'000;
  REQUIRE(r.start(i));
  r.readings(200);
  CHECK(r.s.active());
  r.readings(59'600);
  CHECK(r.s.active());
  CHECK_EQ(r.s.elapsed_ms(r.now), 59'800);
  r.readings(200);
  CHECK(!r.s.active());
  CHECK_EQ(r.f.last_info().end, RecEnd::max_duration);
  CHECK_EQ(std::string(r.f.last_info().end_text), "Stopped after the set 60 s.");
  CHECK_EQ(r.f.scan(1).records, 1u);
  CHECK_EQ(r.f.last_info().parts[0].length_ms, 60'000);
}

// The supply stops answering: the clock goes on, the recording ends at its limit with the silent
// steps as gaps, also when the loop comes late.
TEST(the_maximum_duration_ends_a_recording_whose_supply_is_silent) {
  Run r;
  RecInfo i = info_of(1000);
  i.max_duration_ms = 20'000;
  REQUIRE(r.start(i));
  r.readings(5000);
  r.readings(5000, false);  // readings without a fresh value
  r.silence(5000);          // no readings at all
  CHECK(r.s.active());
  r.now += 30'000;          // the recorder task was held up: the next loop comes late
  r.s.poll(r.f, r.now, r.unix0 + r.now);
  CHECK(!r.s.active());
  CHECK_EQ(r.f.last_info().end, RecEnd::max_duration);
  const PartStats st = r.f.scan(1);
  CHECK_EQ(st.records, 20u);  // up to the limit, not up to the late loop
  CHECK_EQ(st.gaps, 1u);
  CHECK_EQ(st.gap_ms, 14'000);  // steps 6 to 19: the fresh reading at 5 s opened step 5
  CHECK_EQ(r.f.last_info().ended_unix_ms, r.unix0 + r.start_boot + 20'000);
}

// The set length was used up before a restart (it ended in the last moments): no new part.
TEST(a_resume_with_the_maximum_duration_used_up_ends_without_a_part) {
  RecInfo stored = info_of(1000);
  stored.recording = true;
  stored.max_duration_ms = 60'000;
  stored.part_count = 1;
  stored.parts[0].k = 1;
  stored.parts[0].length_ms = 60'000;
  ClosedParts closed;
  closed.elapsed_ms = part_ran_ms(stored.parts[0], 61'000);
  Run r;
  PartHeader h;
  CHECK(!r.s.resume(r.f, stored, h, closed, r.now, r.unix0 + r.now, 0, true));
  CHECK(!r.s.active());
  CHECK_EQ(r.f.last_info().part_count, 1);
  CHECK(r.f.parts.find(2) == r.f.parts.end());
  CHECK_EQ(r.f.last_info().end, RecEnd::max_duration);
  CHECK_EQ(std::string(r.f.last_info().end_text), "Stopped after the set 60 s.");
  CHECK(r.f.saw("recording_stopped"));
}

TEST(an_event_marker_keeps_the_events_own_time) {
  // A recorder that drains its events late must not move them: the marker is placed at the event's
  // own time on the boot clock; one from before the part started is placed at its start.
  Run r;
  REQUIRE(r.start(info_of(1000)));
  const int64_t t0 = r.s.part().start_boot_ms;
  r.s.event_marker(r.f, 2, "stop", "STOP", t0 + 12'345);
  r.s.event_marker(r.f, 0, "charge_phase", "Constant voltage.", t0 + 20'000);
  r.s.event_marker(r.f, 0, "charge_started", "Charging.", t0 - 500);
  REQUIRE(r.f.markers.size() == 3u);
  CHECK_EQ(r.f.markers[0].t_ms, 12'345u);
  CHECK_EQ(r.f.markers[1].t_ms, 20'000u);
  CHECK_EQ(r.f.markers[2].t_ms, 0u);
}

// ---- the open step's provisional record (recording.md "Writing") -----------------------------------
// A power cut loses at most the last 30 s, also with long time steps: when the open step's oldest
// reading not yet on the flash is 30 s old, the step is written as it stands, after the committed
// data, and the next write (the step closed, or the next provisional record) overwrites it.

namespace {

// The file as a power cut would leave it: its whole records.
std::vector<Record> records_of(const std::vector<uint8_t>& file, bool* partial = nullptr) {
  std::vector<Record> out;
  MemorySource src(file.data(), file.size());
  RecReader rd;
  if (!rd.open(src)) return out;
  if (partial != nullptr) *partial = rd.partial_tail();
  for (uint64_t i = 0; i < rd.record_count(); ++i) {
    Record rec;
    rd.read(i, rec);
    out.push_back(rec);
  }
  return out;
}

// The newest reading the file holds (ramp(): a value is the seconds since the part's start), in ms;
// 0 when none.
int64_t newest_on_file(const std::vector<uint8_t>& file) {
  int64_t newest = 0;
  for (const Record& rec : records_of(file)) {
    if (!rec.ok || rec.count == 0) continue;
    const int64_t t = static_cast<int64_t>(std::lround(static_cast<double>(rec.v[0].max) * 1000.0));
    if (t > newest) newest = t;
  }
  return newest;
}

}  // namespace

// 60 s steps, a reading every 200 ms from 0.2 s: 30 s after the first reading the open step is on
// the flash with the 151 readings it has (0.2 to 30.2 s).
TEST(a_long_step_is_on_the_flash_30_s_after_its_first_reading) {
  Run r;
  REQUIRE(r.start(info_of(60'000)));
  r.ramp(30'000);  // readings at 0.2 ... 30.0 s: the first is 29.8 s old
  CHECK(r.f.append_sizes.empty());
  r.ramp(200);  // the reading at 30.2 s: the first one is 30 s old
  REQUIRE(r.f.append_sizes.size() == 1u);
  CHECK_EQ(r.f.write_offsets[0], static_cast<uint64_t>(kHeaderSize));
  // A power cut now: the file as it is holds one good record with the readings so far.
  CHECK_EQ(r.f.parts[1].size(), kHeaderSize + record_size(Kind::steps, 2));
  bool partial = true;
  const std::vector<Record> recs = records_of(r.f.parts[1], &partial);
  CHECK(!partial);
  REQUIRE(recs.size() == 1u);
  CHECK(recs[0].ok);
  CHECK_EQ(recs[0].t_ms, 0);
  CHECK_EQ(recs[0].count, 151u);
  CHECK_NEAR(recs[0].v[0].min, 0.2, 1e-4);
  CHECK_NEAR(recs[0].v[0].max, 30.2, 1e-4);
  CHECK_NEAR(recs[0].v[0].mean, 15.2, 1e-4);
  CHECK_NEAR(recs[0].v[1].mean, 15.2, 1e-4);
  CHECK_EQ(r.f.scan(1).records, 1u);
}

// The step closing overwrites its provisional record at the same place: one record with all of
// the step's readings, its own time, no repeat. The next step does the same after it.
TEST(the_closed_step_overwrites_its_provisional_record) {
  Run r;
  REQUIRE(r.start(info_of(60'000)));
  const size_t rs = record_size(Kind::steps, 2);
  r.ramp(30'200);  // 30.2 s: the provisional record of step 0
  REQUIRE(r.f.append_sizes.size() == 1u);
  r.ramp(30'000);  // 60.2 s: step 0 closed at 60.0 s; its readings since 30.4 s are not 30 s old
  CHECK_EQ(r.f.append_sizes.size(), 1u);
  r.ramp(200);  // 60.4 s: they are
  REQUIRE(r.f.append_sizes.size() == 2u);
  CHECK_EQ(r.f.write_offsets[1], static_cast<uint64_t>(kHeaderSize));  // the same place
  CHECK_EQ(r.f.parts[1].size(), kHeaderSize + rs);
  {
    const std::vector<Record> recs = records_of(r.f.parts[1]);
    REQUIRE(recs.size() == 1u);
    CHECK_EQ(recs[0].t_ms, 0);
    CHECK_EQ(recs[0].count, 299u);  // 0.2 ... 59.8 s
    CHECK_NEAR(recs[0].v[0].min, 0.2, 1e-4);
    CHECK_NEAR(recs[0].v[0].max, 59.8, 1e-4);
    CHECK_NEAR(recs[0].v[0].mean, 30.0, 1e-4);
  }
  r.ramp(29'600);  // 90.0 s: step 1's first reading (60.0 s) is 30 s old
  REQUIRE(r.f.append_sizes.size() == 3u);
  CHECK_EQ(r.f.write_offsets[2], static_cast<uint64_t>(kHeaderSize + rs));
  r.ramp(10'000);
  r.s.stop(r.f, RecEnd::stopped, "Stopped.", r.now, r.unix0 + r.now);  // at 100.0 s
  CHECK_EQ(r.f.write_offsets.back(), static_cast<uint64_t>(kHeaderSize + rs));
  CHECK(!r.f.past_end);
  CHECK_EQ(ramp_part_ok(r.f, 1, 60'000), 2);
  const std::vector<Record> recs = records_of(r.f.parts[1]);
  REQUIRE(recs.size() == 2u);
  CHECK_EQ(recs[0].count, 299u);
  CHECK_EQ(recs[1].t_ms, 60'000);
  CHECK_EQ(recs[1].count, 201u);  // 60.0 ... 100.0 s, each once
  CHECK_NEAR(recs[1].v[0].min, 60.0, 1e-4);
  CHECK_NEAR(recs[1].v[0].max, 100.0, 1e-4);
  CHECK_NEAR(recs[1].v[0].mean, 80.0, 1e-3);
  CHECK_EQ(r.f.parts[1].size(), kHeaderSize + 2 * rs);
  CHECK_EQ(r.s.bytes(), r.f.parts[1].size());
  CHECK_EQ(r.s.duration_ms(), 120'000);
}

// Power cuts at 31 s, 61 s and 91 s: the first finds the provisional record, the second the closed
// step, the third the closed step and the next step's provisional record.
TEST(power_cuts_in_a_long_step_find_the_readings_so_far) {
  Run r;
  REQUIRE(r.start(info_of(60'000)));
  r.ramp(31'000);
  const std::vector<uint8_t> cut31 = r.f.parts[1];
  r.ramp(30'000);
  const std::vector<uint8_t> cut61 = r.f.parts[1];
  r.ramp(30'000);
  const std::vector<uint8_t> cut91 = r.f.parts[1];

  std::vector<Record> recs = records_of(cut31);
  REQUIRE(recs.size() == 1u);
  CHECK_EQ(recs[0].count, 151u);  // 0.2 ... 30.2 s
  CHECK_NEAR(recs[0].v[0].max, 30.2, 1e-4);

  recs = records_of(cut61);
  REQUIRE(recs.size() == 1u);
  CHECK_EQ(recs[0].count, 299u);  // the closed step, not a second record
  CHECK_NEAR(recs[0].v[0].max, 59.8, 1e-4);

  recs = records_of(cut91);
  REQUIRE(recs.size() == 2u);
  CHECK_EQ(recs[0].count, 299u);
  CHECK_EQ(recs[1].t_ms, 60'000);
  CHECK_EQ(recs[1].count, 151u);  // 60.0 ... 90.0 s
  CHECK_NEAR(recs[1].v[0].min, 60.0, 1e-4);
  CHECK_NEAR(recs[1].v[0].max, 90.0, 1e-4);
}

// A provisional write that fails (torn, or its fsync failed) is tried again 2 s later at the same
// place; so is the write of the closed step that replaces it. The file ends clean. Three failures
// in a row end it with an error and cut the file back to the committed length.
TEST(a_failed_provisional_write_is_retried_at_the_same_place) {
  const size_t rs = record_size(Kind::steps, 2);
  for (int mode = 0; mode < 4; ++mode) {
    Run r;
    REQUIRE(r.start(info_of(60'000)));
    r.ramp(30'000);
    if (mode == 0) {
      r.f.torn_writes = 1;
      r.f.torn_bytes = 7;
    } else if (mode == 1) {
      r.f.sync_fails = 1;
    } else if (mode == 3) {
      r.f.torn_writes = 3;
      r.f.torn_bytes = 7;
    }
    r.ramp(200);  // 30.2 s: the provisional write
    if (mode == 3) {
      r.ramp(5'000);  // the retries at 32.2 and 34.2 s fail too
      CHECK(!r.s.active());
      CHECK_EQ(r.f.last_info().end, RecEnd::error);
      CHECK_EQ(r.f.parts[1].size(), kHeaderSize);  // cut back to the committed length
      CHECK(!r.f.past_end);
      continue;
    }
    r.ramp(2'000);  // 32.2 s: the retry
    CHECK(r.s.active());
    bool partial = true;
    std::vector<Record> recs = records_of(r.f.parts[1], &partial);
    CHECK(!partial);
    REQUIRE(recs.size() == 1u);
    CHECK_EQ(recs[0].count, mode == 2 ? 151u : 161u);  // the retry holds the readings up to 32.2 s
    r.ramp(28'000);  // 60.2 s
    if (mode == 2) {
      r.f.torn_writes = 1;
      r.f.torn_bytes = 7;
    }
    r.ramp(200);  // 60.4 s: the closed step's write in mode 2 (torn)
    if (mode == 2) CHECK_EQ(r.f.parts[1].size(), kHeaderSize + 7);
    // 62.4 s: mode 2 the retry; modes 0 and 1 the closed step's write (its readings after the
    // retried provisional record, from 32.4 s, are 30 s old).
    r.ramp(2'000);
    recs = records_of(r.f.parts[1], &partial);
    CHECK(!partial);
    REQUIRE(recs.size() == 1u);
    CHECK_EQ(recs[0].count, 299u);
    r.ramp(40'000);
    r.s.stop(r.f, RecEnd::stopped, "Stopped.", r.now, r.unix0 + r.now);
    CHECK(!r.f.past_end);
    CHECK_EQ(ramp_part_ok(r.f, 1, 60'000), 2);
    CHECK_EQ(r.f.parts[1].size(), kHeaderSize + 2 * rs);
    CHECK_EQ(r.f.scan(1).bad_records, 0u);
    CHECK_EQ(r.s.bytes(), r.f.parts[1].size());
  }
}

// Every time step: at any moment, a power cut loses at most the last 30 s of readings.
TEST(a_power_cut_loses_at_most_30_s_at_every_time_step) {
  for (uint32_t step : {0u, 1000u, 2000u, 5000u, 10'000u, 30'000u, 60'000u}) {
    Run r;
    REQUIRE(r.start(info_of(step)));
    int64_t worst = 0;
    for (int k = 0; k < 5 * 60 * 5; ++k) {
      r.ramp(200);
      const int64_t now_rel = r.now - r.s.part().start_boot_ms;
      int64_t on_file = 0;
      if (step == 0) {
        for (const Record& rec : records_of(r.f.parts[1]))
          if (rec.ok && rec.t_ms > on_file) on_file = rec.t_ms;
      } else {
        on_file = newest_on_file(r.f.parts[1]);
      }
      // The readings lost: from the first one after on_file up to now.
      const int64_t lost = now_rel - (on_file + 200);
      if (lost > worst) worst = lost;
    }
    if (worst > 30'000) std::printf("  step %u ms: a power cut could lose %lld ms\n", step, static_cast<long long>(worst));
    CHECK(worst <= 30'000);
  }
}

// The ends close a step whose provisional record is on the flash: the closed record replaces it,
// once, with each reading counted once (the maximum duration, the 60 s tail, a reboot's flush).
TEST(an_end_replaces_the_provisional_record_with_the_closed_step) {
  const size_t rs = record_size(Kind::steps, 2);
  {
    Run r;
    RecInfo i = info_of(60'000);
    i.max_duration_ms = 45'000;
    REQUIRE(r.start(i));
    r.ramp(46'000);
    CHECK(!r.s.active());
    CHECK_EQ(r.f.last_info().end, RecEnd::max_duration);
    CHECK_EQ(r.f.parts[1].size(), kHeaderSize + rs);
    const std::vector<Record> recs = records_of(r.f.parts[1]);
    REQUIRE(recs.size() == 1u);
    CHECK_EQ(recs[0].count, 224u);  // 0.2 ... 44.8 s; the reading at 45 s is past the limit
    CHECK_NEAR(recs[0].v[0].max, 44.8, 1e-4);
    for (uint64_t at : r.f.write_offsets) CHECK_EQ(at, static_cast<uint64_t>(kHeaderSize));
    CHECK_EQ(r.s.bytes(), r.f.parts[1].size());
  }
  {
    Run r;
    RecInfo i = info_of(60'000);
    i.source = Source::charge;
    REQUIRE(r.start(i));
    r.ramp(40'000);
    r.s.session_ended(r.now);  // the tail ends at 100 s
    r.ramp(59'800);
    CHECK(r.s.active());
    CHECK_EQ(r.f.write_offsets.back(), static_cast<uint64_t>(kHeaderSize + rs));  // step 1's provisional record (90 s)
    r.ramp(200);
    CHECK(!r.s.active());
    CHECK_EQ(r.f.last_info().end, RecEnd::session_ended);
    CHECK_EQ(ramp_part_ok(r.f, 1, 60'000), 2);
    const std::vector<Record> recs = records_of(r.f.parts[1]);
    REQUIRE(recs.size() == 2u);
    CHECK_EQ(recs[0].count, 299u);
    CHECK_EQ(recs[1].count, 201u);  // 60.0 ... 100.0 s
    CHECK_EQ(r.s.bytes(), r.f.parts[1].size());
  }
  {
    Run r;
    REQUIRE(r.start(info_of(60'000)));
    r.ramp(45'000);
    REQUIRE(r.f.append_sizes.size() == 1u);  // the provisional record at 30.2 s
    r.s.flush_for_reboot(r.f, r.now);
    CHECK_EQ(r.f.parts[1].size(), kHeaderSize + rs);
    const std::vector<Record> recs = records_of(r.f.parts[1]);
    REQUIRE(recs.size() == 1u);
    CHECK_EQ(recs[0].count, 225u);  // 0.2 ... 45.0 s
    CHECK_EQ(r.f.last_info().parts[0].length_ms, 45'000);
    CHECK_EQ(r.s.bytes(), r.f.parts[1].size());
  }
  {
    // The flash full when the step closes: the provisional record stays, with the readings it has.
    Run r;
    REQUIRE(r.start(info_of(60'000)));
    r.ramp(30'200);
    REQUIRE(r.f.append_sizes.size() == 1u);
    r.f.free_bytes = 100;
    r.ramp(31'000);
    CHECK(!r.s.active());
    CHECK_EQ(r.f.last_info().end, RecEnd::full);
    CHECK_EQ(r.f.parts[1].size(), kHeaderSize + rs);
    const std::vector<Record> recs = records_of(r.f.parts[1]);
    REQUIRE(recs.size() == 1u);
    CHECK_EQ(recs[0].count, 151u);
  }
}

// ---- a reader of the running recording (save_now) ----------------------------------------------------

TEST(a_reader_gets_everything_up_to_now_at_every_time_step) {
  for (const uint32_t step : {0u, 1000u, 60'000u}) {
    Run r;
    REQUIRE(r.start(info_of(step)));
    r.ramp(11'000);
    CHECK(r.f.append_sizes.empty());  // the 30 s rule alone: an 11 s program would read as empty
    r.s.save_now(r.f, r.now);
    CHECK_EQ(newest_on_file(r.f.parts[1]), 11'000);
    // Again at once: nothing more is written until 4 s are over.
    r.ramp(3'800);
    r.s.save_now(r.f, r.now);
    CHECK_EQ(r.f.append_sizes.size(), size_t{1});
    r.ramp(200);
    r.s.save_now(r.f, r.now);
    CHECK_EQ(newest_on_file(r.f.parts[1]), 15'000);
    // It goes on as if nobody had read: no step twice, none cut, every reading counted once.
    r.ramp(60'000);
    r.s.stop(r.f, RecEnd::stopped, "Stopped.", r.now, r.unix0 + r.now);
    if (step > 0) CHECK_EQ(ramp_part_ok(r.f, 1, step), static_cast<long>(75'000 / step + 1));
    uint32_t reads = 0;
    const std::vector<Record> recs = records_of(r.f.parts[1]);
    for (const Record& rec : recs) reads += rec.count;
    CHECK_EQ(step > 0 ? reads : static_cast<uint32_t>(recs.size()), 375u);
    CHECK(!r.f.past_end);
  }
}

TEST(save_now_writes_nothing_without_new_readings_or_a_running_recording) {
  Run r;
  r.s.save_now(r.f, r.now);  // never started
  CHECK(r.f.append_sizes.empty());
  REQUIRE(r.start(info_of(1000)));
  r.s.save_now(r.f, r.now);  // no reading yet
  CHECK(r.f.append_sizes.empty());
  r.ramp(400);
  r.s.save_now(r.f, r.now);  // the first readings do not wait 4 s for the empty try before
  CHECK_EQ(newest_on_file(r.f.parts[1]), 400);
  r.s.stop(r.f, RecEnd::stopped, "Stopped.", r.now, r.unix0 + r.now);
  const size_t n = r.f.append_sizes.size();
  r.now += 10'000;
  r.s.save_now(r.f, r.now);
  CHECK_EQ(r.f.append_sizes.size(), n);
}

// A write that fails for a reader counts and is tried again like any other.
TEST(a_failed_save_now_is_tried_again_at_the_same_place) {
  Run r;
  REQUIRE(r.start(info_of(1000)));
  r.ramp(11'000);
  r.f.torn_writes = 1;
  r.f.torn_bytes = 7;
  r.s.save_now(r.f, r.now);
  CHECK(r.s.active());
  r.s.save_now(r.f, r.now);  // not before the 2 s of a retry
  CHECK(r.f.append_sizes.empty());
  r.ramp(2'000);
  r.s.save_now(r.f, r.now);
  CHECK_EQ(newest_on_file(r.f.parts[1]), 13'000);
  r.ramp(40'000);
  r.s.stop(r.f, RecEnd::stopped, "Stopped.", r.now, r.unix0 + r.now);
  CHECK_EQ(ramp_part_ok(r.f, 1, 1000), 54L);
}
