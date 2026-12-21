// The deterministic sample recordings behind the golden files in tools/tests/data/, shared by
// the recording tests. tools/tests/test_rec2csv.py reads the same files and checks the same
// numbers, so the C++ writer and the Python reader agree on every byte.
//
// Regenerate the golden files (after a deliberate format change) with
//   RDC_UPDATE_GOLDEN=1 ctest --test-dir build/host -R rec --output-on-failure
// (PowerShell: $env:RDC_UPDATE_GOLDEN=1; ctest ...; Remove-Item Env:RDC_UPDATE_GOLDEN), then
// run the tests again without it and commit the files.
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "rec_format.h"
#include "rec_writer.h"

#ifndef RDC_TEST_DATA_DIR
#error "RDC_TEST_DATA_DIR is set by test_host/CMakeLists.txt"
#endif

namespace samples {

using namespace rdc::rec;

constexpr int64_t kStartBoot = 52000;
constexpr int64_t kStartUnix = 1766239380000;  // 2025-12-20 14:03:00 UTC

struct Reading {
  int64_t t = 0;
  float v[kChannelCount];
  bool fresh[kChannelCount];
  Reading() {
    for (size_t c = 0; c < kChannelCount; ++c) {
      v[c] = std::numeric_limits<float>::quiet_NaN();
      fresh[c] = false;
    }
  }
};

inline void drain(RecWriter& w, std::vector<uint8_t>& file) {
  file.insert(file.end(), w.data(), w.data() + w.pending());
  w.consume(w.pending());
}

inline void add(RecWriter& w, const Reading& r, std::vector<uint8_t>& file) {
  while (w.add(r.t, r.v, r.fresh) == AddResult::busy) drain(w, file);
  while (w.should_flush(r.t)) drain(w, file);
}

inline void finish(RecWriter& w, int64_t end_ms, std::vector<uint8_t>& file) {
  for (;;) {
    const FlushChunk f = w.flush(true, end_ms);
    file.insert(file.end(), f.data, f.data + f.size);
    w.consume(f.size);
    if (f.done) break;
  }
}

inline PartHeader sample_header() {
  PartHeader h;
  h.kind = Kind::steps;
  h.step_ms = 1000;
  h.part = 1;
  h.start_unix_ms = kStartUnix;
  h.start_boot_ms = kStartBoot;
  set_text(h.id, "r12");
  set_text(h.name, "Bench test");
  set_text(h.device_id, "rdc-a1b2c3");
  set_text(h.firmware, "0.4.0");
  set_text(h.model, "RD6024");
  const uint8_t ch[3] = {kOutV, kOutI, kTempExt};
  set_channels(h, ch, 3);
  return h;
}

struct WriterStats {
  uint64_t records = 0, gaps = 0;
  uint32_t dropped_old = 0, not_a_read = 0;
};

// sample.rec: kind 2, 1 s steps, out1.v, out1.i, temp.ext. Steps 0-2 and 4-5 get 5 readings
// each (t = 50, 250, ... 850 ms into the step); step 3 has none (a gap). Reading n (counting
// over the steps that have readings, 5 per step, n = 5 x step + k) has out1.v = 12 + 0.01 n and
// out1.i = 0.5 + 0.001 n. In step 1, reading k = 2 has no fresh current. temp.ext is fresh only
// in step 5 (21.5 + 0.1 k); before that it is missing (NaN). One reading that comes late
// (older than the current step) is dropped, one without any fresh value is not a read. The part
// ends at 6 s: 6 records.
inline std::vector<uint8_t> sample_rec(WriterStats* stats = nullptr) {
  const PartHeader h = sample_header();
  std::vector<uint8_t> file(kHeaderSize);
  encode_header(h, file.data());
  std::vector<uint8_t> buf(8192);
  RecWriter w(buf.data(), buf.size());
  const uint8_t ch[3] = {kOutV, kOutI, kTempExt};
  RecWriter::Config cfg;
  cfg.kind = Kind::steps;
  cfg.step_ms = 1000;
  cfg.start_boot_ms = kStartBoot;
  cfg.channels = ch;
  cfg.channel_count = 3;
  w.begin(cfg);
  for (int s = 0; s < 6; ++s) {
    if (s == 3) continue;
    for (int k = 0; k < 5; ++k) {
      const int n = 5 * s + k;
      Reading r;
      r.t = kStartBoot + 1000 * s + 200 * k + 50;
      for (size_t c = 0; c < kChannelCount; ++c) {
        r.v[c] = 1.0f;
        r.fresh[c] = true;
      }
      r.v[kOutV] = 12.0f + 0.01f * static_cast<float>(n);
      r.v[kOutI] = 0.5f + 0.001f * static_cast<float>(n);
      r.fresh[kOutI] = !(s == 1 && k == 2);
      r.fresh[kTempExt] = s == 5;
      r.v[kTempExt] = s == 5 ? 21.5f + 0.1f * static_cast<float>(k) : std::numeric_limits<float>::quiet_NaN();
      add(w, r, file);
    }
    if (s == 2) {
      Reading late;  // from step 1, after step 2 began
      late.t = kStartBoot + 1500;
      late.v[kOutV] = 99.0f;
      late.fresh[kOutV] = true;
      add(w, late, file);
    }
    if (s == 4) {
      Reading none;  // a status read that failed: nothing fresh
      none.t = kStartBoot + 4900;
      add(w, none, file);
    }
  }
  finish(w, kStartBoot + 6000, file);
  if (stats) {
    stats->records = w.records();
    stats->gaps = w.gap_records();
    stats->dropped_old = w.dropped_old();
    stats->not_a_read = w.not_a_read();
  }
  return file;
}

// sample_r1.rec: kind 1 (every reading), out1.v and out1.on, no clock. 10 readings, 200 ms apart
// from 20 ms, with a hole of 1.8 s between the 6th and the 7th. out1.v = 5 + 0.5 k (missing in
// reading 3), out1.on = 0 for the first 3, then 1.
inline PartHeader sample_r1_header() {
  PartHeader h;
  h.kind = Kind::readings;
  h.step_ms = 0;
  h.part = 1;
  h.start_unix_ms = 0;
  h.start_boot_ms = 1000;
  set_text(h.id, "r3");
  set_text(h.name, "Soft start");
  h.source = Source::run;
  set_text(h.source_name, "Soft start 12 V");
  set_text(h.device_id, "rdc-a1b2c3");
  set_text(h.firmware, "0.4.0");
  set_text(h.model, "RD6024");
  const uint8_t ch[2] = {kOutV, kOutOn};
  set_channels(h, ch, 2);
  return h;
}

inline std::vector<uint8_t> sample_r1() {
  const PartHeader h = sample_r1_header();
  std::vector<uint8_t> file(kHeaderSize);
  encode_header(h, file.data());
  std::vector<uint8_t> buf(8192);
  RecWriter w(buf.data(), buf.size());
  const uint8_t ch[2] = {kOutV, kOutOn};
  RecWriter::Config cfg;
  cfg.kind = Kind::readings;
  cfg.step_ms = 0;
  cfg.start_boot_ms = 1000;
  cfg.channels = ch;
  cfg.channel_count = 2;
  w.begin(cfg);
  for (int k = 0; k < 10; ++k) {
    Reading r;
    r.t = 1000 + 20 + 200 * k + (k >= 6 ? 1600 : 0);
    for (size_t c = 0; c < kChannelCount; ++c) r.fresh[c] = true;
    r.v[kOutV] = 5.0f + 0.5f * static_cast<float>(k);
    r.fresh[kOutV] = k != 3;
    r.v[kOutOn] = k >= 3 ? 1.0f : 0.0f;
    add(w, r, file);
  }
  finish(w, 4000, file);
  return file;
}

// sample_marks.bin: the markers of sample.rec (part 1), in the order they were added, and one
// of a part 2.
inline std::vector<uint8_t> sample_marks() {
  struct M {
    uint16_t part;
    MarkerKind kind;
    uint8_t level;
    uint32_t t;
    const char* name;
    const char* text;
  };
  const M ms[] = {
      {1, MarkerKind::note, 0, 1500, "", "Start, \"load\" on"},
      {1, MarkerKind::event, 1, 3200, "link_lost", "The supply does not answer."},
      {1, MarkerKind::note, 0, 9000, "", "After the end \xC3\xBC"},
      {1, MarkerKind::event, 0, 3700, "link_back", "Link back."},
      {2, MarkerKind::event, 1, 100, "recording_resumed", "The controller restarted."},
  };
  std::vector<uint8_t> file;
  for (const M& m : ms) {
    Marker mk;
    mk.part = m.part;
    mk.kind = m.kind;
    mk.level = m.level;
    mk.t_ms = m.t;
    set_text(mk.name, m.name);
    set_text(mk.text, m.text);
    uint8_t b[kMarkerSize];
    encode_marker(mk, b);
    file.insert(file.end(), b, b + kMarkerSize);
  }
  return file;
}

// ---- golden files ------------------------------------------------------------------------------

inline std::string data_path(const char* name) { return std::string(RDC_TEST_DATA_DIR) + "/" + name; }

inline bool update_golden() {
  const char* e = std::getenv("RDC_UPDATE_GOLDEN");
  return e != nullptr && e[0] != '\0' && std::strcmp(e, "0") != 0;
}

inline bool read_file(const std::string& path, std::vector<uint8_t>& out) {
  out.clear();
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  uint8_t b[4096];
  size_t n;
  while ((n = std::fread(b, 1, sizeof b, f)) > 0) out.insert(out.end(), b, b + n);
  std::fclose(f);
  return true;
}

inline bool write_file(const std::string& path, const void* data, size_t size) {
  FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return false;
  const bool ok = std::fwrite(data, 1, size, f) == size;
  return std::fclose(f) == 0 && ok;
}

// Compares bytes with the committed file (or writes it with RDC_UPDATE_GOLDEN).
inline bool golden(const char* name, const std::vector<uint8_t>& bytes) {
  const std::string path = data_path(name);
  if (update_golden()) {
    const bool ok = write_file(path, bytes.data(), bytes.size());
    std::printf("  wrote %s (%zu bytes)\n", path.c_str(), bytes.size());
    return ok;
  }
  std::vector<uint8_t> want;
  if (!read_file(path, want)) {
    std::printf("  missing %s: run with RDC_UPDATE_GOLDEN=1 to make it\n", path.c_str());
    return false;
  }
  if (want.size() != bytes.size()) {
    std::printf("  %s: %zu bytes, the code makes %zu\n", name, want.size(), bytes.size());
    return false;
  }
  for (size_t k = 0; k < want.size(); ++k) {
    if (want[k] != bytes[k]) {
      std::printf("  %s: first difference at byte %zu (file %02X, code %02X)\n", name, k, want[k], bytes[k]);
      return false;
    }
  }
  return true;
}

inline bool golden(const char* name, const std::string& text) {
  return golden(name, std::vector<uint8_t>(text.begin(), text.end()));
}

}  // namespace samples
