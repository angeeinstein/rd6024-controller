// The recording file format, version 1 (docs/spec/recording-format.md, binding): the part header
// (512 B, CRC-32), the records of kind 1 (readings) and kind 2 (time steps) with their CRC-16,
// the markers (128 B) and the long history's header and records.
//
// Pure functions on byte buffers: no I/O, no heap. Every number is little-endian. A missing
// value is written as the NaN 0x7FC00000 (any non-finite float is written that way), so the same
// input always gives the same bytes. Text fields are UTF-8, padded with NUL bytes, and cut at a
// UTF-8 character boundary when the text is longer than the field.
//
// The reader of record is tools/rec2csv.py; change both together.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "crc32.h"

namespace rdc {
namespace rec {

constexpr uint16_t kVersion = 1;
constexpr size_t kHeaderSize = 512;
constexpr size_t kMaxChannels = 14;  // the channel table's size
constexpr size_t kChannelCount = 9;  // the channels of a reading (api.md), in this order
constexpr uint32_t kNaNBits = 0x7FC00000u;

// Text field sizes in bytes (the structs below keep one more byte for the terminator).
constexpr size_t kIdSize = 8;
constexpr size_t kNameSize = 64;
constexpr size_t kSourceNameSize = 64;
constexpr size_t kDeviceIdSize = 24;
constexpr size_t kFirmwareSize = 24;
constexpr size_t kModelSize = 16;
constexpr size_t kChannelNameSize = 11;
constexpr size_t kUnitSize = 4;

// The 9 channels of a reading, with the unit and decimals the firmware shows (psu_service.cpp).
enum Channel : uint8_t {
  kOutV = 0,
  kOutI,
  kOutP,
  kOutVSet,
  kOutISet,
  kOutOn,
  kInV,
  kTempInt,
  kTempExt,
};
struct ChannelDef {
  const char* name;
  const char* unit;  // "" for out1.on
  uint8_t decimals;
};
const ChannelDef& channel_def(size_t index);  // index < kChannelCount
int channel_index(const char* name);          // -1 for an unknown name

// Length of the longest prefix of s (NUL-terminated) of at most max_bytes bytes that does not
// end in the middle of a UTF-8 character.
size_t utf8_prefix(const char* s, size_t max_bytes);

// CRC-16/CCITT-FALSE: polynomial 0x1021, initial 0xFFFF, no reflection, no final XOR.
// crc16_ccitt("123456789") == 0x29B1. Pass the previous result as `crc` to continue.
uint16_t crc16_ccitt(const uint8_t* data, size_t len, uint16_t crc = 0xFFFF);
// CRC-32: the core's shared one (crc32.h, as zlib's: crc32("123456789") == 0xCBF43926).
using rdc::crc32;
// The CRC-32 the part header and the long history header use (over the bytes given).
uint32_t file_crc32(const uint8_t* data, size_t len);

// ---- part header -------------------------------------------------------------------------------

enum class Kind : uint8_t { readings = 1, steps = 2 };
enum class Source : uint8_t { manual = 0, charge = 1, run = 2 };

struct ChannelEntry {
  std::array<char, kChannelNameSize + 1> name{};
  uint8_t decimals = 0;
  std::array<char, kUnitSize + 1> unit{};
};

struct PartHeader {
  uint16_t version = kVersion;
  uint16_t header_size = kHeaderSize;
  uint16_t record_size = 0;  // set by encode_header from kind and channel_count
  Kind kind = Kind::steps;
  uint8_t channel_count = 0;  // 1..kMaxChannels
  uint32_t step_ms = 0;       // kind 2: > 0; kind 1: 0
  uint32_t part = 1;          // k, from 1
  int64_t start_unix_ms = 0;  // 0 = clock not set
  int64_t start_boot_ms = 0;
  std::array<char, kIdSize + 1> id{};
  std::array<char, kNameSize + 1> name{};
  Source source = Source::manual;
  std::array<char, kSourceNameSize + 1> source_name{};
  std::array<char, kDeviceIdSize + 1> device_id{};
  std::array<char, kFirmwareSize + 1> firmware{};
  std::array<char, kModelSize + 1> model{};
  std::array<ChannelEntry, kMaxChannels> channels{};
};

// Copies text into a header field (cut at a UTF-8 boundary to the field's size).
template <size_t N>
void set_text(std::array<char, N>& field, const char* text) {
  const size_t n = text ? utf8_prefix(text, N - 1) : 0;
  for (size_t k = 0; k < N; ++k) field[k] = k < n ? text[k] : '\0';
}

// Fills the channel table from channel indices (each < kChannelCount) with the names, units and
// decimals of channel_def(). False (and nothing changed) for a count outside 1..kMaxChannels or
// an unknown index.
bool set_channels(PartHeader& h, const uint8_t* indices, size_t count);

// The channels a request names ("out1.v,out1.i", a comma list) as positions in a recording's
// channel table (rec_channels[rec_count], reading indices). Each name must be one of the
// recording's channels, once; at most rec_count of them. An empty or null list selects every
// channel in table order. False with a sentence for an unknown channel, one the recording does not
// have, or one named twice: the caller answers 422. positions must hold kMaxChannels entries.
bool select_channels(const char* list, const uint8_t* rec_channels, size_t rec_count, uint8_t* positions,
                     size_t* count, char* err, size_t err_size);

size_t record_size(Kind kind, size_t channels);  // 8 + 4n or 4 + 12n; 0 for an invalid kind or n
constexpr size_t kMaxRecordSize = 4 + 12 * kMaxChannels;  // 172

// Writes the 512 header bytes, with the CRC-32. Returns false (out untouched) for an invalid
// header: kind, a channel count outside 1..14, a time step of 0 for kind 2 or not 0 for kind 1.
bool encode_header(const PartHeader& h, uint8_t* out);

// Reads and checks a header: length, magic, version, CRC, sizes, kind and channel count. On
// failure returns false with a sentence in err (when err is given).
bool decode_header(const uint8_t* in, size_t len, PartHeader& out, char* err, size_t err_size);

// ---- records -----------------------------------------------------------------------------------

struct StepValue {
  float min, max, mean;
};

// Kind 2: the reads of one time step. count 0 = a gap (all values NaN).
struct StepRecord {
  uint16_t count = 0;
  std::array<StepValue, kMaxChannels> v{};
};

// Kind 1: one status read.
struct ReadingRecord {
  uint32_t t_ms = 0;  // ms since the part's time 0
  std::array<float, kMaxChannels> v{};
};

// Encode into out (record_size bytes), returning that size; 0 for n outside 1..14.
size_t encode_reading(uint32_t t_ms, const float* values, size_t n, uint8_t* out);
size_t encode_step(const StepRecord& r, size_t n, uint8_t* out);
// Decode; false when the CRC fails (out then holds NaN values, count 0) or n is invalid.
bool decode_reading(const uint8_t* in, size_t n, ReadingRecord& out);
bool decode_step(const uint8_t* in, size_t n, StepRecord& out);
// The CRC check alone (record of `size` bytes, CRC at `crc_offset`).
bool record_crc_ok(const uint8_t* in, size_t size, size_t crc_offset);

// ---- markers (marks.bin) -----------------------------------------------------------------------

// 256 B, so a whole event fits (events.h: name 32 B, text 160 B with its terminator). A note may
// be up to kMarkerTextSize bytes.
constexpr size_t kMarkerSize = 256;
constexpr size_t kMarkerNameSize = 32;
constexpr size_t kMarkerTextSize = 214;
constexpr size_t kMarkerCrcOffset = 254;  // CRC-16 over bytes 0-253

enum class MarkerKind : uint8_t { note = 0, event = 1 };

struct Marker {
  uint16_t part = 1;
  MarkerKind kind = MarkerKind::note;
  uint8_t level = 0;  // 0 info, 1 warning, 2 alarm
  uint32_t t_ms = 0;  // ms since the part's time 0
  std::array<char, kMarkerNameSize + 1> name{};
  std::array<char, kMarkerTextSize + 1> text{};
};

void encode_marker(const Marker& m, uint8_t* out);  // kMarkerSize bytes
bool decode_marker(const uint8_t* in, Marker& out);  // false when the CRC fails

// ---- the long history (/data/hist/) -------------------------------------------------------------
//
// One header file and one file per 78 slots of each tier (recording-format.md "The long
// history"): header.bin, fine_00.bin .. fine_36.bin, coarse_00.bin .. coarse_55.bin. A file of 78
// records (4,056 B) fits in one 4 KB LittleFS block, so the update of a slot rewrites that one
// block and nothing else.

constexpr size_t kLongHeaderSize = 512;
constexpr size_t kLongRecordSize = 52;
constexpr size_t kLongFields = 11;
constexpr uint32_t kLongFineCount = 2880;    // 2 days of 1-min buckets
constexpr uint32_t kLongFineMinutes = 1;
constexpr uint32_t kLongCoarseCount = 4320;  // 30 days of 10-min buckets
constexpr uint32_t kLongCoarseMinutes = 10;
constexpr uint32_t kLongFileRecords = 78;    // slots per file: 78 x 52 = 4,056 B <= one 4 KB block
constexpr size_t kLongFileBytes = kLongFileRecords * kLongRecordSize;
static_assert(kLongFileBytes == 4056 && kLongFileBytes <= 4096, "a tier file fits in one LittleFS block");
constexpr uint32_t kLongFineFiles = (kLongFineCount + kLongFileRecords - 1) / kLongFileRecords;      // 37
constexpr uint32_t kLongCoarseFiles = (kLongCoarseCount + kLongFileRecords - 1) / kLongFileRecords;  // 56
static_assert(kLongFineFiles == 37 && kLongCoarseFiles == 56, "recording-format.md: 37 and 56 files");
constexpr uint32_t kLongFiles = 1 + kLongFineFiles + kLongCoarseFiles;  // the header and the tiers: 94
// The bytes of all files: the header and 7,200 records.
constexpr size_t kLongDataBytes =
    kLongHeaderSize + (kLongFineCount + kLongCoarseCount) * kLongRecordSize;  // 374,912
static_assert(kLongDataBytes == 374912, "recording-format.md: 374,912 bytes");

enum class LongTier : uint8_t { fine, coarse };

// The record's values, in file order.
enum LongField : uint8_t {
  kLVMin = 0,
  kLVMax,
  kLVMean,
  kLIMin,
  kLIMax,
  kLIMean,
  kLPMean,
  kLPMax,
  kLOnMean,
  kLTempIntMean,
  kLTempExtMean,
};

struct LongRecord {
  uint32_t unix_minute = 0;  // the bucket's start
  uint16_t count = 0;        // status reads; 0 = no data
  std::array<float, kLongFields> f{};
};

void encode_long_header(uint8_t* out);  // kLongHeaderSize bytes
bool decode_long_header(const uint8_t* in, size_t len, char* err, size_t err_size);
void encode_long_record(const LongRecord& r, uint8_t* out);  // kLongRecordSize bytes
bool decode_long_record(const uint8_t* in, LongRecord& out);  // false when the CRC fails

uint32_t long_bucket_minutes(LongTier t);  // 1 or 10
uint32_t long_count(LongTier t);           // 2880 or 4320
// The slot of the bucket that starts at unix_minute: (m / bucket) % count.
uint32_t long_slot(LongTier t, uint32_t unix_minute);

// Where a slot is: slot s is in file s / 78 of its tier, at byte (s % 78) x 52.
struct LongPos {
  LongTier tier = LongTier::fine;
  uint16_t file = 0;    // 0..36 (fine), 0..55 (coarse)
  uint16_t offset = 0;  // bytes from the file's start
};
LongPos long_pos_of_slot(LongTier t, uint32_t slot);
LongPos long_pos(LongTier t, uint32_t unix_minute);  // the slot of unix_minute
uint32_t long_files(LongTier t);                      // 37 or 56
// Records in file `file` of the tier: 78, the last file the remainder (fine 72, coarse 30); 0
// for a file the tier does not have.
uint32_t long_file_records(LongTier t, uint32_t file);
inline size_t long_file_bytes(LongTier t, uint32_t file) { return long_file_records(t, file) * kLongRecordSize; }
// "fine_07.bin", "coarse_55.bin" (no directory). Returns the length; 0 when it does not fit.
size_t long_file_name(LongTier t, uint32_t file, char* out, size_t size);
constexpr const char* kLongHeaderName = "header.bin";

}  // namespace rec
}  // namespace rdc
