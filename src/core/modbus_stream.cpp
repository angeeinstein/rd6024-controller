#include "modbus_stream.h"

#include <cstring>

namespace rdc {
namespace modbus {

namespace {

// An RTU frame (address, PDU, CRC) as a request.
void from_rtu(const Frame& f, Request& out) {
  out.transaction = 0;
  out.unit = f[0];
  out.pdu.len = f.size() - 3;
  std::memcpy(out.pdu.bytes.data(), f.data() + 1, out.pdu.len);
}

void from_tcp(const TcpFrame& f, Request& out) {
  out.transaction = f.transaction;
  out.unit = f.unit;
  out.pdu = f.pdu;
}

}  // namespace

size_t RequestStream::feed(const uint8_t* data, size_t len, int64_t now_ms) {
  return framing_ == Framing::tcp ? tcp_.feed(data, len) : rtu_.feed(data, len, now_ms);
}

RequestStream::Next RequestStream::next(bool forwarding, int64_t now_ms, Request& out) {
  if (framing_ == Framing::tcp) {
    TcpFrame f;
    if (forwarding) {
      if (!tcp_.take_first(is_output_off_request, f)) return Next::none;
      from_tcp(f, out);
      return Next::request;
    }
    switch (tcp_.next(f)) {
      case TcpDeframer::Result::frame:
        from_tcp(f, out);
        return Next::request;
      case TcpDeframer::Result::bad: return Next::bad;
      case TcpDeframer::Result::none: break;
    }
    return Next::none;
  }
  Frame f;
  if (forwarding) {
    if (!rtu_.take_first(kBridgeAddress, is_output_off_request, f)) return Next::none;
    from_rtu(f, out);
    return Next::request;
  }
  for (;;) {
    switch (rtu_.next(f, now_ms)) {
      case RtuDeframer::Result::none: return Next::none;
      case RtuDeframer::Result::dropped: continue;  // a bad CRC or a cut frame: no answer
      case RtuDeframer::Result::frame: break;
    }
    // Broadcasts (0) and other addresses get no answer and change nothing.
    if (f[0] != kBridgeAddress || f.size() < 4) continue;
    from_rtu(f, out);
    return Next::request;
  }
}

int64_t RequestStream::gap_due_ms() const { return framing_ == Framing::rtu ? rtu_.gap_due_ms() : -1; }

size_t RequestStream::buffered() const { return framing_ == Framing::tcp ? tcp_.buffered() : rtu_.buffered(); }

}  // namespace modbus
}  // namespace rdc
