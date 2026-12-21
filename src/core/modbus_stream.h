// The requests of one Modbus TCP or RTU-bridge client, in the order they may run
// (docs/spec/instruments.md, "Output off never waits"):
//
//   RequestStream s(RequestStream::Framing::tcp);   // or ::rtu (the bridge)
//   s.feed(bytes, n, now_ms);                        // what the client sent; returns what it took
//   Request r;
//   while (s.next(forwarding, now_ms, r) == RequestStream::Next::request) run(r);
//
// Without a forwarded read on its way (forwarding false), next() gives every request in order.
// While one is on its way, the requests after it must wait for its answer, all but one kind:
// a write of 0 to register 18 (is_output_off_request) runs at once. So with forwarding true,
// next() gives only output-off requests, from anywhere in what is buffered (the deframer's
// take_first); every other request stays buffered, in order, and comes once the forward is done.
// The whole buffer is scanned on every call, so an output off is found however many requests
// wait before it: up to kRequestKeep (1 KB) of them and the frame being received. A client that
// sends more while a read is forwarded is closed by the firmware (the bytes no longer fit).
//
// On the bridge the controller is the device at address 1: frames for other addresses and
// broadcasts (0) are skipped, and frames with a bad CRC or cut short by the gap are dropped,
// as a serial device does (rtu_frame.h).
//
// Pure: time is passed in; no heap, no I/O.
#pragma once

#include <cstddef>
#include <cstdint>

#include "modbus_tcp.h"
#include "modbus_view.h"
#include "rtu_frame.h"

namespace rdc {
namespace modbus {

// One request: the PDU, and the transaction and unit to answer with (RTU: 0 and the address).
struct Request {
  uint16_t transaction = 0;
  uint8_t unit = 0;
  Pdu pdu;
};

// The address the controller answers on the RTU bridge (the supply's default).
constexpr uint8_t kBridgeAddress = 1;

class RequestStream {
 public:
  enum class Framing : uint8_t { tcp, rtu };
  explicit RequestStream(Framing f) : framing_(f) {}

  enum class Next : uint8_t {
    none,     // nothing to run now
    request,  // `out` holds the next request to run
    bad,      // Modbus TCP only: the stream cannot be framed; close the connection
  };

  // Adds received bytes; returns how many were taken (fewer: the buffer is full).
  size_t feed(const uint8_t* data, size_t len, int64_t now_ms);
  // The next request to run now (above).
  Next next(bool forwarding, int64_t now_ms, Request& out);

  // RTU: when the bytes buffered now can be decided by the gap (-1: nothing waits for it).
  int64_t gap_due_ms() const;
  size_t buffered() const;

 private:
  Framing framing_;
  TcpDeframer tcp_;
  RtuDeframer rtu_;
};

}  // namespace modbus
}  // namespace rdc
