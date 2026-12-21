// Modbus RTU frames over a byte stream (the RTU bridge, instruments.md "The RTU bridge"): what a
// serial device does with the bytes on its line, for bytes that arrive over TCP.
//
// A request frame is address, function, data, CRC-16 (modbus_rtu.h). A frame ends
//  - at the length its function implies: functions 1..6 are 8 bytes, 15 and 16 are 9 plus the byte
//    count in byte 6; or
//  - for any other function, at the inter-frame gap: no byte for `gap_ms` (3.5 characters at
//    9,600 baud = 4 ms), as on a serial line.
// A frame with a wrong CRC, or one cut short by the gap, is dropped with everything buffered so
// far (resynchronisation), as a serial device would drop it. Pure: time is passed in; no heap.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "modbus_rtu.h"
#include "modbus_view.h"  // Pdu

namespace rdc {
namespace modbus {

constexpr int64_t kRtuGapMs = 4;

class RtuDeframer {
 public:
  explicit RtuDeframer(int64_t gap_ms = kRtuGapMs) : gap_ms_(gap_ms) {}

  enum class Result : uint8_t {
    none,     // no complete frame yet
    frame,    // `out` holds a frame with a good CRC
    dropped,  // a frame was dropped (bad CRC, cut short); call next() again
  };

  // Adds bytes received at now_ms; returns how many were taken.
  size_t feed(const uint8_t* data, size_t len, int64_t now_ms);
  Result next(Frame& out, int64_t now_ms);
  // Takes the first frame for `address` whose PDU matches, wherever it is in the buffer; the frames
  // before it stay, in order. Only frames whose length the function gives are scanned: the scan
  // stops at a frame that is not complete, has a bad CRC (next() drops it with everything after
  // it) or ends only at the gap (everything up to the gap is that frame). False when none matches.
  bool take_first(uint8_t address, bool (*match)(const uint8_t* pdu, size_t len), Frame& out);
  // The time when next() can decide about the bytes buffered now by the gap (-1: nothing waits
  // for the gap).
  int64_t gap_due_ms() const;
  size_t buffered() const { return len_; }
  void clear() { len_ = 0; }

 private:
  std::array<uint8_t, kRequestKeep + kMaxFrame> buf_{};
  size_t len_ = 0;
  int64_t last_rx_ms_ = 0;
  int64_t gap_ms_;
};

// The length a request frame of this function has, from what is buffered: 0 when more bytes are
// needed to tell, kRtuLengthByGap when only the gap can tell.
constexpr size_t kRtuLengthByGap = static_cast<size_t>(-1);
size_t rtu_request_length(const uint8_t* buf, size_t len);

// The answer as an RTU frame: address, PDU, CRC.
Frame build_rtu_answer(uint8_t address, const Pdu& pdu);

}  // namespace modbus
}  // namespace rdc
