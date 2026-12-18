// Modbus RTU framing: the CRC, request frames, and a parser for the answers.
//
// This is the byte level only. It knows nothing about serial ports or time: the master
// (modbus_master.h) moves the bytes and decides when to give up. The Python twin is
// tools/rdlib.py; the same test vectors hold for both.
//
// A Modbus RTU frame is: address (1 byte), function (1 byte), data, CRC-16 (2 bytes, low byte
// first). All 16-bit values inside the data are big-endian (high byte first).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace rdc {
namespace modbus {

// The three functions the Riden supplies understand.
constexpr uint8_t kReadHolding = 0x03;    // read holding registers
constexpr uint8_t kWriteSingle = 0x06;    // write one register
constexpr uint8_t kWriteMultiple = 0x10;  // write several consecutive registers (function 16)

// Limits from the Modbus specification.
constexpr uint16_t kMaxReadCount = 125;   // registers per read
constexpr uint16_t kMaxWriteCount = 123;  // registers per write-multiple
// The longest valid frame is 256 bytes (a write-multiple of 123 registers is 9 + 246 = 255).
constexpr size_t kMaxFrame = 256;

// How one transaction ended. The names are used in statistics and the API.
enum class Result : uint8_t {
  ok,         // a valid answer that matches the request
  timeout,    // no answer, or an answer cut short
  crc,        // an answer with a wrong checksum
  exception,  // the device answered with a Modbus exception (it is alive, but said no)
  frame,      // an answer with a valid checksum that does not fit the request
  refused,    // not sent at all: the master refuses to write a never-write register
};
constexpr size_t kResultCount = 6;

// "ok", "timeout", "crc", "exception", "frame", "refused".
const char* result_name(Result r);
// Plain name of a Modbus exception code, e.g. 4 -> "device failure"; "unknown" otherwise.
const char* exception_name(uint8_t code);

// Modbus CRC-16: polynomial 0xA001 (reflected 0x8005), start value 0xFFFF.
uint16_t crc16(const uint8_t* data, size_t len);
// True when the last two bytes of `frame` are the CRC of the bytes before them.
bool crc_ok(const uint8_t* frame, size_t len);

// Big-endian 16-bit value at p[0], p[1].
inline uint16_t get_u16(const uint8_t* p) {
  return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

// A frame in a fixed buffer (no heap). `len == 0` means "no frame", e.g. when a builder was
// given values it cannot encode.
struct Frame {
  std::array<uint8_t, kMaxFrame> bytes{};
  size_t len = 0;

  bool empty() const { return len == 0; }
  const uint8_t* data() const { return bytes.data(); }
  size_t size() const { return len; }
  uint8_t operator[](size_t i) const { return bytes[i]; }

  void push(uint8_t b);        // append one byte (ignored when full)
  void push_u16(uint16_t v);   // append big-endian
  void append_crc();           // append the CRC of everything so far, low byte first
};

// Request builders. They return an empty frame if count is 0 or above the Modbus limit.
Frame build_read(uint8_t address, uint16_t start, uint16_t count);
Frame build_write_single(uint8_t address, uint16_t reg, uint16_t value);
Frame build_write_multiple(uint8_t address, uint16_t start, const uint16_t* values, size_t count);

// Length of the first complete *request* frame in buf (what a device receives), or 0 if more
// bytes are needed. Same rule as rd_sim.split_frame: function 16 carries its byte count in
// byte 6, every other request is 8 bytes.
size_t request_length(const uint8_t* buf, size_t len);

// Parses the answer to one request, fed byte by byte as it arrives.
//
//   ResponseParser p;
//   p.begin(request);
//   while (!p.done()) p.feed(next_byte);   // the master stops feeding at its timeout
//   if (p.result() == Result::ok) ... p.register_at(0) ...
//
// It knows the expected length from the function code: read -> 3 + byte count + 2, write
// single and write multiple -> 8, exception -> 5. Checks, in this order (as rdlib.transact):
// an unknown function code ends the frame at once (frame); then the CRC (crc); then that the
// answer belongs to the request: address, function, byte count, the write echo (frame).
// An exception answer is checked for CRC, address and function too, then gives `exception`.
class ResponseParser {
 public:
  // Prepares for the answer to `request`. Returns false (and done() with Result::frame) when
  // the request is not a read, write single or write multiple frame.
  bool begin(const uint8_t* request, size_t len);
  bool begin(const Frame& request) { return begin(request.data(), request.size()); }

  // Adds one byte. Returns true once the answer is complete (bytes after that are ignored).
  bool feed(uint8_t byte);
  // Adds several bytes; returns how many were used (the rest belong to no frame).
  size_t feed(const uint8_t* data, size_t len);

  bool done() const { return done_; }
  // How many more bytes complete the frame, as far as known now (0 when done). Lets the master
  // read exactly the answer and leave stray bytes in the port's buffer.
  size_t bytes_wanted() const;
  // How the answer ended. Before done() this is Result::timeout: an answer that is still
  // incomplete when the time is up was cut short.
  Result result() const { return done_ ? result_ : Result::timeout; }
  uint8_t exception_code() const { return exception_code_; }  // valid for Result::exception

  // Register values of a read answer (valid for Result::ok of a read).
  size_t register_count() const { return register_count_; }
  uint16_t register_at(size_t i) const { return get_u16(&buf_[3 + 2 * i]); }

  // The bytes received so far (for logs).
  const uint8_t* frame() const { return buf_.data(); }
  size_t frame_len() const { return len_; }

 private:
  void finish(Result r);
  void check_complete();

  std::array<uint8_t, 6> request_head_{};  // address .. first 6 bytes of the request
  uint8_t address_ = 0;
  uint8_t function_ = 0;
  uint16_t count_ = 0;  // registers asked for (read and write multiple)
  std::array<uint8_t, kMaxFrame> buf_{};
  size_t len_ = 0;
  size_t expected_ = 0;  // total frame length once known, else 0
  bool done_ = true;
  Result result_ = Result::timeout;
  uint8_t exception_code_ = 0;
  size_t register_count_ = 0;
};

}  // namespace modbus
}  // namespace rdc
