// The CSV export of a recording (docs/spec/recording.md "Export"), shared by the firmware's
// GET /api/recordings/<id>/csv and the host tests; tools/rec2csv.py makes the same bytes on a PC.
// Change both together.
//
// - Choices: delimiter comma/semicolon/tab; decimal point/comma (not comma with comma); time
//   utc (ISO 8601, ms, "Z"), local (one fixed offset, "+01:00"), seconds since the recording's
//   start; values mean, or all (min, mean, max columns, time steps only); the marker column.
// - The header names each column with its unit ("out1.v_V"; "out1.on" has none). Lines end in
//   CRLF, the text is UTF-8 (with a byte order mark first when `bom`, the default: Excel needs it
//   to show "°C" right), a missing value is an empty cell. Each channel has the decimals of
//   the part's channel table. Numbers are rounded half away from zero, without float printf.
// - A row's time is its time step's start (kind 2) or the reading's time (kind 1). A time step
//   that is a gap or a bad record is a row of empty cells; a bad kind-1 record has no row.
// - Markers go into the row whose time step (kind 2) or reading-to-next-reading span (kind 1)
//   holds their time; markers before the first row go into the first, after the last into the
//   last. Several are joined with " | ". A non-empty marker cell is always quoted, with " as "".
//
// No heap: rows are formatted into the caller's buffer.
#pragma once

#include <cstddef>
#include <cstdint>

#include "rec_format.h"
#include "rec_reader.h"

namespace rdc {
namespace rec {

enum class CsvDelimiter : uint8_t { comma, semicolon, tab };
enum class CsvDecimal : uint8_t { point, comma };
enum class CsvTime : uint8_t { utc, local, seconds };
enum class CsvValues : uint8_t { mean, all };

constexpr int32_t kMinTzOffsetMin = -720;  // UTC-12:00
constexpr int32_t kMaxTzOffsetMin = 840;   // UTC+14:00
constexpr int kMaxCsvDecimals = 6;
constexpr size_t kCsvNameMax = 48;      // bytes of the recording name kept in the file name
constexpr size_t kCsvMaxPiece = 1024;   // CsvPartRows::fill writes pieces of at most this
constexpr const char* kMarkerJoin = " | ";

struct CsvOptions {
  CsvDelimiter delimiter = CsvDelimiter::comma;
  CsvDecimal decimal = CsvDecimal::point;
  CsvTime time = CsvTime::utc;
  int32_t tz_offset_min = 0;  // time = local: minutes east of UTC
  CsvValues values = CsvValues::mean;
  bool markers = true;
  bool bom = true;  // the UTF-8 byte order mark EF BB BF before the header (Excel on Windows)
};

// The API's words: "comma", "semicolon", "tab"; "point", "comma"; "utc", "local", "seconds";
// "mean", "all". False for any other text.
bool parse_csv_delimiter(const char* s, CsvDelimiter& out);
bool parse_csv_decimal(const char* s, CsvDecimal& out);
bool parse_csv_time(const char* s, CsvTime& out);
bool parse_csv_values(const char* s, CsvValues& out);
// False with a sentence for decimal comma with delimiter comma, or an offset out of range.
bool csv_options_ok(const CsvOptions& o, char* err, size_t err_size);

// A number with `decimals` digits after the separator ("12.345", "-0,50"). Returns its length;
// 0 (an empty cell) for NaN, infinity or |value| x 10^decimals >= 9e15.
size_t csv_number(float value, int decimals, char separator, char* out, size_t size);
// "2026-12-20T14:03:00.000Z" (offset_min 0, utc) or "...+01:00" (local). Returns the length.
size_t csv_iso_time(int64_t unix_ms, int32_t offset_min, bool zulu, char* out, size_t size);

// The header line, with CRLF, after the byte order mark when o.bom. Returns its length, 0 when it
// does not fit.
size_t csv_header(const CsvOptions& o, const PartHeader& h, char* out, size_t size);

struct CsvRowTime {
  bool has_unix = false;    // false: the utc and local cells are empty (no clock)
  int64_t unix_ms = 0;
  int64_t since_start_ms = 0;
};

// One whole line (CRLF included) for the values v[h.channel_count] and the marker texts.
// Returns its length, 0 when it does not fit.
size_t csv_row(const CsvOptions& o, const PartHeader& h, const CsvRowTime& t, const StepValue* v,
               const char* const* markers, size_t marker_count, char* out, size_t size);

// "<name>_<YYYY-MM-DD_HHMMSS>.csv" from the start in UTC, or "<name>.csv" without a clock
// (start_unix_ms <= 0). Of the name only ASCII letters, digits, - and . are kept; every other
// character (a UTF-8 character counts once) becomes _, runs of _ become one, _ and . at the ends
// are dropped, and at most kCsvNameMax bytes are kept. An empty result uses `fallback`.
// Returns the length, 0 (out empty) when it does not fit.
size_t csv_file_name(const char* name, int64_t start_unix_ms, const char* fallback, char* out, size_t size);

// ---- the export of a part ----------------------------------------------------------------------

struct MarkRef {
  uint32_t t_ms;   // ms since the part's time 0
  uint32_t index;  // record index in marks.bin
};

// The markers of part `part` in marks.bin, sorted by time (equal times in file order), at most
// max. Returns how many; *bad (when given) counts records whose CRC fails, *more those that did
// not fit.
size_t build_mark_index(ByteSource& marks, uint16_t part, MarkRef* out, size_t max, uint32_t* bad,
                        uint32_t* more);

// Streams the rows of one part. t0_ms places the part on the recording's time line
// (part_t0_ms); from_ms/to_ms are a range in that time ([from, to); use 0 and
// BucketCursor::kAll for everything). marks/refs may be null/0 (no marker texts).
// info_start_unix_ms: the part's wall-clock start from info.json (parts[].start_unix_ms). It is
// used when the part header's start_unix_ms is 0 (the part began before the clock was set and the
// recorder filled the time in later, recording-format.md); 0 when not known.
//   CsvPartRows rows; rows.begin(...);  while (size_t n = rows.fill(buf, sizeof buf)) send(buf, n);
class CsvPartRows {
 public:
  bool begin(const CsvOptions& o, RecReader& part, int64_t t0_ms, int64_t from_ms, int64_t to_ms,
             ByteSource* marks, const MarkRef* refs, size_t ref_count, int64_t info_start_unix_ms = 0);
  // Appends whole pieces (a row's cells, one marker, a line end) while kCsvMaxPiece bytes are
  // free. Returns the bytes written; 0 when the part is done (or size < kCsvMaxPiece).
  size_t fill(char* out, size_t size);
  bool done() const { return state_ == State::done; }

 private:
  enum class State : uint8_t { row, marker, done };
  bool load_row();  // the next row's record and its markers; false at the end
  size_t piece(char* out, size_t size);

  CsvOptions o_;
  RecReader* r_ = nullptr;
  int64_t t0_ = 0, from_ = 0, to_ = 0;
  int64_t unix0_ = 0;  // the part's wall-clock start (header, else info.json); 0 = not known
  ByteSource* marks_ = nullptr;
  const MarkRef* refs_ = nullptr;
  size_t ref_count_ = 0;
  size_t mk_ = 0;          // next marker to place
  size_t mk_end_ = 0;      // one past the last marker in the range
  size_t row_mk_end_ = 0;  // one past the last marker of the current row
  bool first_mark_ = true;
  uint64_t pos_ = 0, end_ = 0;  // record indices
  State state_ = State::done;
  Record row_;
  bool have_ahead_ = false;
  Record ahead_;  // kind 1: the next good record
};

}  // namespace rec
}  // namespace rdc
