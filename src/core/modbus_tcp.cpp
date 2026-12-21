#include "modbus_tcp.h"

#include <cstring>

namespace rdc {
namespace modbus {

size_t TcpDeframer::feed(const uint8_t* data, size_t len) {
  const size_t room = buf_.size() - len_;
  const size_t take = len < room ? len : room;
  if (take > 0) {
    std::memcpy(buf_.data() + len_, data, take);
    len_ += take;
  }
  return take;
}

TcpDeframer::Result TcpDeframer::next(TcpFrame& out) {
  for (;;) {
    if (len_ < kMbapHeader) return Result::none;
    const uint16_t length = get_u16(buf_.data() + 4);
    if (length < 2 || length > kMaxPdu + 1) return Result::bad;
    const size_t total = 6u + length;
    if (len_ < total) return Result::none;
    const uint16_t protocol = get_u16(buf_.data() + 2);
    const bool modbus = protocol == 0;
    if (modbus) {
      out.transaction = get_u16(buf_.data());
      out.protocol = protocol;
      out.unit = buf_[6];
      out.pdu.len = length - 1u;
      std::memcpy(out.pdu.bytes.data(), buf_.data() + kMbapHeader, out.pdu.len);
    }
    std::memmove(buf_.data(), buf_.data() + total, len_ - total);
    len_ -= total;
    if (modbus) return Result::frame;
  }
}

bool TcpDeframer::take_first(bool (*match)(const uint8_t* pdu, size_t len), TcpFrame& out) {
  size_t pos = 0;
  while (len_ - pos >= kMbapHeader) {
    const uint8_t* f = buf_.data() + pos;
    const uint16_t length = get_u16(f + 4);
    if (length < 2 || length > kMaxPdu + 1) return false;
    const size_t total = 6u + length;
    if (len_ - pos < total) return false;
    if (get_u16(f + 2) == 0 && match(f + kMbapHeader, length - 1u)) {
      out.transaction = get_u16(f);
      out.protocol = 0;
      out.unit = f[6];
      out.pdu.len = length - 1u;
      std::memcpy(out.pdu.bytes.data(), f + kMbapHeader, out.pdu.len);
      std::memmove(buf_.data() + pos, buf_.data() + pos + total, len_ - pos - total);
      len_ -= total;
      return true;
    }
    pos += total;
  }
  return false;
}

size_t build_tcp_frame(uint16_t transaction, uint8_t unit, const Pdu& pdu, uint8_t* out, size_t size) {
  if (pdu.len == 0 || pdu.len > kMaxPdu || size < kMbapHeader + pdu.len) return 0;
  const uint16_t length = static_cast<uint16_t>(pdu.len + 1);
  out[0] = static_cast<uint8_t>(transaction >> 8);
  out[1] = static_cast<uint8_t>(transaction & 0xFF);
  out[2] = 0;
  out[3] = 0;
  out[4] = static_cast<uint8_t>(length >> 8);
  out[5] = static_cast<uint8_t>(length & 0xFF);
  out[6] = unit;
  std::memcpy(out + kMbapHeader, pdu.bytes.data(), pdu.len);
  return kMbapHeader + pdu.len;
}

}  // namespace modbus
}  // namespace rdc
