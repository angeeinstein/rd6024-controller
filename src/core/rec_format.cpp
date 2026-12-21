#include "rec_format.h"

#include <cstdio>
#include <cstring>

#include <cmath>
#include <cstring>
#include <limits>

#include "text_buf.h"

namespace rdc {
namespace rec {

namespace {

const float kNaN = std::numeric_limits<float>::quiet_NaN();

const uint8_t kMagic[8] = {'R', 'D', 'C', 'R', 'E', 'C', '\r', '\n'};
const uint8_t kLongMagic[8] = {'R', 'D', 'C', 'L', 'H', 'I', '\r', '\n'};

const ChannelDef kDefs[kChannelCount] = {
    {"out1.v", "V", 3},
    {"out1.i", "A", 4},
    {"out1.p", "W", 3},
    {"out1.v_set", "V", 3},
    {"out1.i_set", "A", 4},
    {"out1.on", "", 0},
    {"in.v", "V", 2},
    {"temp.int", "\xC2\xB0"
                 "C",
     1},
    {"temp.ext", "\xC2\xB0"
                 "C",
     1},
};

struct Crc16Table {
  uint16_t t[256];
  constexpr Crc16Table() : t() {
    for (int i = 0; i < 256; ++i) {
      uint16_t c = static_cast<uint16_t>(i << 8);
      for (int b = 0; b < 8; ++b) c = (c & 0x8000) ? static_cast<uint16_t>((c << 1) ^ 0x1021) : static_cast<uint16_t>(c << 1);
      t[i] = c;
    }
  }
};
constexpr Crc16Table kCrc16;

void put_u16(uint8_t* p, uint16_t v) {
  p[0] = static_cast<uint8_t>(v);
  p[1] = static_cast<uint8_t>(v >> 8);
}
void put_u32(uint8_t* p, uint32_t v) {
  for (int k = 0; k < 4; ++k) p[k] = static_cast<uint8_t>(v >> (8 * k));
}
void put_i64(uint8_t* p, int64_t v) {
  const uint64_t u = static_cast<uint64_t>(v);
  for (int k = 0; k < 8; ++k) p[k] = static_cast<uint8_t>(u >> (8 * k));
}
void put_f32(uint8_t* p, float v) {
  uint32_t bits = kNaNBits;
  if (std::isfinite(v)) std::memcpy(&bits, &v, 4);
  put_u32(p, bits);
}
uint16_t get_u16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
uint32_t get_u32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
int64_t get_i64(const uint8_t* p) {
  uint64_t u = 0;
  for (int k = 0; k < 8; ++k) u |= static_cast<uint64_t>(p[k]) << (8 * k);
  return static_cast<int64_t>(u);
}
float get_f32(const uint8_t* p) {
  const uint32_t bits = get_u32(p);
  float v;
  std::memcpy(&v, &bits, 4);
  return std::isfinite(v) ? v : kNaN;
}

// A text field of `size` bytes: the text cut at a UTF-8 boundary, then NUL bytes.
void put_text(uint8_t* p, size_t size, const char* text) {
  const size_t n = text ? utf8_prefix(text, size) : 0;
  for (size_t k = 0; k < size; ++k) p[k] = k < n ? static_cast<uint8_t>(text[k]) : 0;
}
// Reads a text field (not always NUL-terminated) into dst of size + 1 bytes.
void get_text(const uint8_t* p, size_t size, char* dst) {
  size_t n = 0;
  while (n < size && p[n] != 0) {
    dst[n] = static_cast<char>(p[n]);
    ++n;
  }
  dst[n] = '\0';
}

void say(char* err, size_t err_size, const char* text) {
  if (err == nullptr || err_size == 0) return;
  TextBuf(err, err_size).s(text);
}

void nan_values(StepRecord& r) {
  for (auto& v : r.v) v = StepValue{kNaN, kNaN, kNaN};
}

}  // namespace

const ChannelDef& channel_def(size_t index) { return kDefs[index < kChannelCount ? index : 0]; }

int channel_index(const char* name) {
  if (name == nullptr) return -1;
  for (size_t k = 0; k < kChannelCount; ++k)
    if (std::strcmp(kDefs[k].name, name) == 0) return static_cast<int>(k);
  return -1;
}

size_t utf8_prefix(const char* s, size_t max_bytes) {
  if (s == nullptr) return 0;
  size_t n = 0;
  while (n < max_bytes && s[n] != '\0') ++n;
  if (n == max_bytes && s[n] != '\0') {
    // Cut: when the next byte continues a character (10xxxxxx), the character at the end is
    // incomplete; go back to its first byte and drop it.
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
  }
  return n;
}

uint16_t crc16_ccitt(const uint8_t* data, size_t len, uint16_t crc) {
  for (size_t k = 0; k < len; ++k)
    crc = static_cast<uint16_t>((crc << 8) ^ kCrc16.t[((crc >> 8) ^ data[k]) & 0xFF]);
  return crc;
}

uint32_t file_crc32(const uint8_t* data, size_t len) {
  return rdc::crc32(data, len);  // the core's shared CRC-32 (crc32.h)
}

// ---- header ------------------------------------------------------------------------------------

bool set_channels(PartHeader& h, const uint8_t* indices, size_t count) {
  if (indices == nullptr || count == 0 || count > kMaxChannels) return false;
  for (size_t k = 0; k < count; ++k)
    if (indices[k] >= kChannelCount) return false;
  h.channel_count = static_cast<uint8_t>(count);
  for (size_t k = 0; k < kMaxChannels; ++k) {
    ChannelEntry& e = h.channels[k];
    if (k < count) {
      const ChannelDef& d = kDefs[indices[k]];
      set_text(e.name, d.name);
      set_text(e.unit, d.unit);
      e.decimals = d.decimals;
    } else {
      e = ChannelEntry{};
    }
  }
  return true;
}

size_t record_size(Kind kind, size_t channels) {
  if (channels == 0 || channels > kMaxChannels) return 0;
  switch (kind) {
    case Kind::readings: return 8 + 4 * channels;
    case Kind::steps: return 4 + 12 * channels;
  }
  return 0;
}

bool encode_header(const PartHeader& h, uint8_t* out) {
  const size_t rs = record_size(h.kind, h.channel_count);
  if (rs == 0 || out == nullptr) return false;
  if (h.kind == Kind::steps && h.step_ms == 0) return false;
  if (h.kind == Kind::readings && h.step_ms != 0) return false;
  std::memset(out, 0, kHeaderSize);
  std::memcpy(out, kMagic, 8);
  put_u16(out + 8, kVersion);
  put_u16(out + 10, kHeaderSize);
  put_u16(out + 12, static_cast<uint16_t>(rs));
  out[14] = static_cast<uint8_t>(h.kind);
  out[15] = h.channel_count;
  put_u32(out + 16, h.step_ms);
  put_u32(out + 20, h.part);
  put_i64(out + 24, h.start_unix_ms);
  put_i64(out + 32, h.start_boot_ms);
  put_text(out + 40, kIdSize, h.id.data());
  put_text(out + 48, kNameSize, h.name.data());
  out[112] = static_cast<uint8_t>(h.source);
  put_text(out + 116, kSourceNameSize, h.source_name.data());
  put_text(out + 180, kDeviceIdSize, h.device_id.data());
  put_text(out + 204, kFirmwareSize, h.firmware.data());
  put_text(out + 228, kModelSize, h.model.data());
  for (size_t k = 0; k < h.channel_count; ++k) {
    uint8_t* e = out + 256 + 16 * k;
    put_text(e, kChannelNameSize, h.channels[k].name.data());
    e[11] = h.channels[k].decimals;
    put_text(e + 12, kUnitSize, h.channels[k].unit.data());
  }
  put_u32(out + 508, file_crc32(out, 508));
  return true;
}

bool decode_header(const uint8_t* in, size_t len, PartHeader& out, char* err, size_t err_size) {
  if (in == nullptr || len < kHeaderSize) {
    say(err, err_size, "The file is too short for a recording part (it needs a 512-byte header).");
    return false;
  }
  if (std::memcmp(in, kMagic, 6) != 0) {
    say(err, err_size, "This is not a recording part: it does not start with RDCREC.");
    return false;
  }
  if (std::memcmp(in, kMagic, 8) != 0) {
    say(err, err_size,
        "The file was damaged by a text-mode copy (its CR LF bytes were changed); copy it as a "
        "binary file.");
    return false;
  }
  const uint16_t version = get_u16(in + 8);
  if (version != kVersion) {
    if (err != nullptr && err_size > 0)
      TextBuf(err, err_size)
          .s("This part is in format version ")
          .i(version)
          .s("; this reader knows version ")
          .i(kVersion)
          .s(" only.");
    return false;
  }
  if (file_crc32(in, 508) != get_u32(in + 508)) {
    say(err, err_size, "The part's header is damaged (its CRC-32 does not match); it is not read.");
    return false;
  }
  PartHeader h;
  h.version = version;
  h.header_size = get_u16(in + 10);
  h.record_size = get_u16(in + 12);
  const uint8_t kind = in[14];
  h.channel_count = in[15];
  h.step_ms = get_u32(in + 16);
  h.part = get_u32(in + 20);
  h.start_unix_ms = get_i64(in + 24);
  h.start_boot_ms = get_i64(in + 32);
  if (h.header_size != kHeaderSize) {
    say(err, err_size, "The part's header size is not 512 bytes, as version 1 has it.");
    return false;
  }
  if (kind != 1 && kind != 2) {
    say(err, err_size, "The part's kind is unknown (only 1, readings, and 2, time steps, exist).");
    return false;
  }
  h.kind = static_cast<Kind>(kind);
  if (h.channel_count == 0 || h.channel_count > kMaxChannels) {
    say(err, err_size, "The part's channel count is not between 1 and 14.");
    return false;
  }
  if (h.record_size != record_size(h.kind, h.channel_count)) {
    say(err, err_size, "The part's record size does not match its kind and channel count.");
    return false;
  }
  if (h.kind == Kind::steps && h.step_ms == 0) {
    say(err, err_size, "The part has time steps of 0 ms.");
    return false;
  }
  get_text(in + 40, kIdSize, h.id.data());
  get_text(in + 48, kNameSize, h.name.data());
  h.source = in[112] <= 2 ? static_cast<Source>(in[112]) : Source::manual;
  get_text(in + 116, kSourceNameSize, h.source_name.data());
  get_text(in + 180, kDeviceIdSize, h.device_id.data());
  get_text(in + 204, kFirmwareSize, h.firmware.data());
  get_text(in + 228, kModelSize, h.model.data());
  for (size_t k = 0; k < h.channel_count; ++k) {
    const uint8_t* e = in + 256 + 16 * k;
    get_text(e, kChannelNameSize, h.channels[k].name.data());
    h.channels[k].decimals = e[11];
    get_text(e + 12, kUnitSize, h.channels[k].unit.data());
  }
  out = h;
  if (err != nullptr && err_size > 0) err[0] = '\0';
  return true;
}

// ---- records -----------------------------------------------------------------------------------

bool record_crc_ok(const uint8_t* in, size_t size, size_t crc_offset) {
  if (in == nullptr || crc_offset + 2 > size) return false;
  uint16_t crc = crc16_ccitt(in, crc_offset);
  crc = crc16_ccitt(in + crc_offset + 2, size - crc_offset - 2, crc);
  return crc == get_u16(in + crc_offset);
}

namespace {
void put_record_crc(uint8_t* out, size_t size, size_t crc_offset) {
  uint16_t crc = crc16_ccitt(out, crc_offset);
  crc = crc16_ccitt(out + crc_offset + 2, size - crc_offset - 2, crc);
  put_u16(out + crc_offset, crc);
}
}  // namespace

size_t encode_reading(uint32_t t_ms, const float* values, size_t n, uint8_t* out) {
  const size_t rs = record_size(Kind::readings, n);
  if (rs == 0 || out == nullptr || values == nullptr) return 0;
  put_u32(out, t_ms);
  put_u16(out + 4, 0);
  for (size_t c = 0; c < n; ++c) put_f32(out + 8 + 4 * c, values[c]);
  put_record_crc(out, rs, 6);
  return rs;
}

bool decode_reading(const uint8_t* in, size_t n, ReadingRecord& out) {
  for (auto& v : out.v) v = kNaN;
  out.t_ms = 0;
  const size_t rs = record_size(Kind::readings, n);
  if (rs == 0 || !record_crc_ok(in, rs, 6)) return false;
  out.t_ms = get_u32(in);
  for (size_t c = 0; c < n; ++c) out.v[c] = get_f32(in + 8 + 4 * c);
  return true;
}

size_t encode_step(const StepRecord& r, size_t n, uint8_t* out) {
  const size_t rs = record_size(Kind::steps, n);
  if (rs == 0 || out == nullptr) return 0;
  put_u16(out, r.count);
  put_u16(out + 2, 0);
  for (size_t c = 0; c < n; ++c) {
    uint8_t* p = out + 4 + 12 * c;
    const bool gap = r.count == 0;
    put_f32(p, gap ? kNaN : r.v[c].min);
    put_f32(p + 4, gap ? kNaN : r.v[c].max);
    put_f32(p + 8, gap ? kNaN : r.v[c].mean);
  }
  put_record_crc(out, rs, 2);
  return rs;
}

bool decode_step(const uint8_t* in, size_t n, StepRecord& out) {
  out.count = 0;
  nan_values(out);
  const size_t rs = record_size(Kind::steps, n);
  if (rs == 0 || !record_crc_ok(in, rs, 2)) return false;
  out.count = get_u16(in);
  if (out.count == 0) return true;  // a gap: all values missing, whatever the bytes say
  for (size_t c = 0; c < n; ++c) {
    const uint8_t* p = in + 4 + 12 * c;
    out.v[c] = StepValue{get_f32(p), get_f32(p + 4), get_f32(p + 8)};
  }
  return true;
}

// ---- markers -----------------------------------------------------------------------------------

void encode_marker(const Marker& m, uint8_t* out) {
  std::memset(out, 0, kMarkerSize);
  put_u16(out, m.part);
  out[2] = static_cast<uint8_t>(m.kind);
  out[3] = m.level <= 2 ? m.level : 2;
  put_u32(out + 4, m.t_ms);
  put_text(out + 8, kMarkerNameSize, m.name.data());
  put_text(out + 40, kMarkerTextSize, m.text.data());
  put_u16(out + kMarkerCrcOffset, crc16_ccitt(out, kMarkerCrcOffset));
}

bool decode_marker(const uint8_t* in, Marker& out) {
  out = Marker{};
  if (in == nullptr || crc16_ccitt(in, kMarkerCrcOffset) != get_u16(in + kMarkerCrcOffset)) return false;
  out.part = get_u16(in);
  out.kind = in[2] == 1 ? MarkerKind::event : MarkerKind::note;
  out.level = in[3];
  out.t_ms = get_u32(in + 4);
  get_text(in + 8, kMarkerNameSize, out.name.data());
  get_text(in + 40, kMarkerTextSize, out.text.data());
  return true;
}

// ---- long history ------------------------------------------------------------------------------

void encode_long_header(uint8_t* out) {
  std::memset(out, 0, kLongHeaderSize);
  std::memcpy(out, kLongMagic, 8);
  put_u16(out + 8, kVersion);
  put_u16(out + 10, kLongHeaderSize);
  put_u16(out + 12, kLongRecordSize);
  put_u32(out + 16, kLongFineCount);
  put_u32(out + 20, kLongFineMinutes);
  put_u32(out + 24, kLongCoarseCount);
  put_u32(out + 28, kLongCoarseMinutes);
  put_u32(out + 32, kLongFileRecords);
  put_u32(out + 508, file_crc32(out, 508));
}

bool decode_long_header(const uint8_t* in, size_t len, char* err, size_t err_size) {
  if (in == nullptr || len < kLongHeaderSize) {
    say(err, err_size, "The long history file is too short (it needs a 512-byte header).");
    return false;
  }
  if (std::memcmp(in, kLongMagic, 8) != 0) {
    say(err, err_size, "This is not a long history file: it does not start with RDCLHI.");
    return false;
  }
  const uint16_t version = get_u16(in + 8);
  if (version != kVersion) {
    if (err != nullptr && err_size > 0)
      TextBuf(err, err_size)
          .s("The long history is in format version ")
          .i(version)
          .s("; this reader knows version ")
          .i(kVersion)
          .s(" only.");
    return false;
  }
  if (file_crc32(in, 508) != get_u32(in + 508)) {
    say(err, err_size, "The long history's header is damaged (its CRC-32 does not match).");
    return false;
  }
  if (get_u16(in + 10) != kLongHeaderSize || get_u16(in + 12) != kLongRecordSize ||
      get_u32(in + 16) != kLongFineCount || get_u32(in + 20) != kLongFineMinutes ||
      get_u32(in + 24) != kLongCoarseCount || get_u32(in + 28) != kLongCoarseMinutes ||
      get_u32(in + 32) != kLongFileRecords) {
    say(err, err_size, "The long history has other sizes than this firmware (records, tiers, files).");
    return false;
  }
  if (err != nullptr && err_size > 0) err[0] = '\0';
  return true;
}

void encode_long_record(const LongRecord& r, uint8_t* out) {
  put_u32(out, r.unix_minute);
  put_u16(out + 4, r.count);
  for (size_t k = 0; k < kLongFields; ++k) put_f32(out + 8 + 4 * k, r.count == 0 ? kNaN : r.f[k]);
  put_record_crc(out, kLongRecordSize, 6);
}

bool decode_long_record(const uint8_t* in, LongRecord& out) {
  out = LongRecord{};
  for (auto& f : out.f) f = kNaN;
  if (!record_crc_ok(in, kLongRecordSize, 6)) return false;
  out.unix_minute = get_u32(in);
  out.count = get_u16(in + 4);
  if (out.count > 0)
    for (size_t k = 0; k < kLongFields; ++k) out.f[k] = get_f32(in + 8 + 4 * k);
  return true;
}

uint32_t long_bucket_minutes(LongTier t) { return t == LongTier::fine ? kLongFineMinutes : kLongCoarseMinutes; }
uint32_t long_count(LongTier t) { return t == LongTier::fine ? kLongFineCount : kLongCoarseCount; }

uint32_t long_slot(LongTier t, uint32_t unix_minute) {
  return (unix_minute / long_bucket_minutes(t)) % long_count(t);
}

LongPos long_pos_of_slot(LongTier t, uint32_t slot) {
  LongPos p;
  p.tier = t;
  p.file = static_cast<uint16_t>(slot / kLongFileRecords);
  p.offset = static_cast<uint16_t>((slot % kLongFileRecords) * kLongRecordSize);
  return p;
}

LongPos long_pos(LongTier t, uint32_t unix_minute) { return long_pos_of_slot(t, long_slot(t, unix_minute)); }

uint32_t long_files(LongTier t) { return t == LongTier::fine ? kLongFineFiles : kLongCoarseFiles; }

uint32_t long_file_records(LongTier t, uint32_t file) {
  const uint32_t first = file * kLongFileRecords;
  const uint32_t count = long_count(t);
  if (file >= long_files(t) || first >= count) return 0;
  const uint32_t left = count - first;
  return left < kLongFileRecords ? left : kLongFileRecords;
}

size_t long_file_name(LongTier t, uint32_t file, char* out, size_t size) {
  if (out == nullptr || size == 0) return 0;
  const int n = std::snprintf(out, size, "%s_%02u.bin", t == LongTier::fine ? "fine" : "coarse",
                              static_cast<unsigned>(file));
  if (n < 0 || static_cast<size_t>(n) >= size) {
    out[0] = '\0';
    return 0;
  }
  return static_cast<size_t>(n);
}

}  // namespace rec
}  // namespace rdc

namespace rdc {
namespace rec {

bool select_channels(const char* list, const uint8_t* rec_channels, size_t rec_count, uint8_t* positions,
                     size_t* count, char* err, size_t err_size) {
  *count = 0;
  if (rec_count > kMaxChannels) rec_count = kMaxChannels;
  if (list == nullptr || list[0] == '\0') {
    for (size_t c = 0; c < rec_count; ++c) positions[(*count)++] = static_cast<uint8_t>(c);
    return true;
  }
  const char* p = list;
  for (;;) {
    const char* end = std::strchr(p, ',');
    const size_t n = end != nullptr ? static_cast<size_t>(end - p) : std::strlen(p);
    char name[kChannelNameSize + 2] = {};
    const bool fits = n > 0 && n < sizeof name;
    if (fits) std::memcpy(name, p, n);
    const int idx = fits ? channel_index(name) : -1;
    size_t pos = 0;
    while (idx >= 0 && pos < rec_count && rec_channels[pos] != idx) ++pos;
    if (idx < 0 || pos == rec_count) {
      if (err != nullptr && err_size > 0) {
        std::snprintf(err, err_size, "The recording has no channel \"%.*s\".", static_cast<int>(n < 20 ? n : 20), p);
      }
      *count = 0;
      return false;
    }
    for (size_t k = 0; k < *count; ++k) {
      if (positions[k] == pos) {
        if (err != nullptr && err_size > 0) std::snprintf(err, err_size, "The channel %s is named twice.", name);
        *count = 0;
        return false;
      }
    }
    // Each position at most once, and positions are < rec_count: never more than rec_count.
    positions[(*count)++] = static_cast<uint8_t>(pos);
    if (end == nullptr) break;
    p = end + 1;
  }
  return true;
}

}  // namespace rec
}  // namespace rdc
