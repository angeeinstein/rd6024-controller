// Modbus TCP framing (Modbus Messaging on TCP/IP Implementation Guide 1.0b, section 3.1.3): the
// MBAP header in front of a PDU.
//
//   transaction id  2 bytes  echoed in the answer
//   protocol id     2 bytes  0 = Modbus
//   length          2 bytes  bytes that follow: the unit id and the PDU (2..254)
//   unit id         1 byte   echoed; any value is served here (the controller is one device)
//   PDU             function code and data (modbus_view.h)
//
// All big-endian. The deframer takes bytes as TCP delivers them (several frames per segment, or a
// frame split over segments). Pure: no heap, no I/O.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "modbus_view.h"  // Pdu, kMaxPdu

namespace rdc {
namespace modbus {

constexpr size_t kMbapHeader = 7;
constexpr size_t kMaxTcpFrame = kMbapHeader + kMaxPdu;  // 260: the header (with the unit id) and a 253-byte PDU

struct TcpFrame {
  uint16_t transaction = 0;
  uint16_t protocol = 0;
  uint8_t unit = 0;
  Pdu pdu;
};

class TcpDeframer {
 public:
  enum class Result : uint8_t {
    none,   // no complete frame yet
    frame,  // `out` holds the next frame
    bad,    // the stream cannot be framed (a length outside 2..254): close the connection
  };
  // Adds bytes; returns how many were taken (fewer when the buffer is full: feed the rest after
  // next() has taken a frame out).
  size_t feed(const uint8_t* data, size_t len);
  // The next complete frame. Frames whose protocol id is not 0 are skipped (not Modbus).
  Result next(TcpFrame& out);
  // Takes the first complete Modbus frame whose PDU matches, wherever it is in the buffer; the
  // frames before it stay, in order. The scan stops at the first frame that is not complete or
  // cannot be framed (next() reports that one in its turn). False when none matches.
  bool take_first(bool (*match)(const uint8_t* pdu, size_t len), TcpFrame& out);
  size_t buffered() const { return len_; }
  void clear() { len_ = 0; }

 private:
  std::array<uint8_t, kRequestKeep + kMaxTcpFrame> buf_{};
  size_t len_ = 0;
};

// The answer frame: the request's transaction and unit id with `pdu`. Returns the length written
// to out (0 if out is too small or the PDU empty).
size_t build_tcp_frame(uint16_t transaction, uint8_t unit, const Pdu& pdu, uint8_t* out, size_t size);

}  // namespace modbus
}  // namespace rdc
