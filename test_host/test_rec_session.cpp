// One recording's life (rec_session.h) on an in-memory file layer: the start, the flush rule, the
// block cut, the space rule and the full end, the maximum duration, the 60 s tail, the restart
// parts and their limit, the 49.7-day part, the markers and their limit, the write failures.
#include <cmath>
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
  std::vector<std::vector<uint8_t>> appends;  // the size of each append
  std::vector<size_t> append_sizes;
  std::vector<Marker> markers;
  std::vector<Ev> events;
  int64_t free_bytes = 1'000'000;
  int fail_appends = 0;  // the next n appends fail

  bool write_info(const RecInfo& info) override {
    infos.push_back(info);
    return true;
  }
  bool create_part(const RecInfo&, uint16_t k, const uint8_t* header) override {
    parts[k].assign(header, header + kHeaderSize);
    return true;
  }
  bool append_part(const RecInfo&, uint16_t k, const uint8_t* data, size_t n) override {
    if (fail_appends > 0) {
      --fail_appends;
      return false;
    }
    parts[k].insert(parts[k].end(), data, data + n);
    append_sizes.push_back(n);
    free_bytes -= static_cast<int64_t>(n);
    return true;
  }
  uint64_t part_bytes(const RecInfo&, uint16_t k) override { return parts[k].size(); }
  bool append_marker(const RecInfo&, const uint8_t* rec) override {
    Marker m;
    if (!decode_marker(rec, m)) return false;
    markers.push_back(m);
    return true;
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

  bool start(const RecInfo& i) {
    char why[160];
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
  void silence(int64_t ms) {
    for (int64_t t = 0; t < ms; t += 200) {
      now += 200;
      s.poll(f, now, unix0 + now);
    }
  }
};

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
  r.f.fail_appends = 2;
  r.readings(40'000);  // the 30 s write fails twice, then works
  CHECK(r.s.active());
  CHECK(!r.f.append_sizes.empty());
  r.f.fail_appends = 100;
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
  r.s.flush_now(r.f, r.now);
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
  r.f.fail_appends = 1;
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
  r.f.fail_appends = 3;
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
  CHECK_NEAR(rec_bytes_per_s(i), 24.0 * 5, 1e-9);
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
