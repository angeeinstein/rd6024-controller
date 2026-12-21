#include "rtu_frame.h"

#include <cstring>

namespace rdc {
namespace modbus {

size_t rtu_request_length(const uint8_t* buf, size_t len) {
  if (len < 2) return 0;
  const uint8_t fn = buf[1];
  if (fn >= 1 && fn <= 6) return 8;
  if (fn == 15 || fn == 16) {
    if (len < 7) return 0;
    return 9u + buf[6];
  }
  return kRtuLengthByGap;
}

size_t RtuDeframer::feed(const uint8_t* data, size_t len, int64_t now_ms) {
  const size_t room = buf_.size() - len_;
  const size_t take = len < room ? len : room;
  if (take > 0) {
    std::memcpy(buf_.data() + len_, data, take);
    len_ += take;
    last_rx_ms_ = now_ms;
  }
  return take;
}

int64_t RtuDeframer::gap_due_ms() const {
  if (len_ == 0) return -1;
  const size_t want = rtu_request_length(buf_.data(), len_);
  if (want != kRtuLengthByGap && want != 0 && len_ >= want) return -1;  // complete: no gap needed
  return last_rx_ms_ + gap_ms_;
}

RtuDeframer::Result RtuDeframer::next(Frame& out, int64_t now_ms) {
  if (len_ == 0) return Result::none;
  const bool gap = now_ms - last_rx_ms_ >= gap_ms_;
  size_t want = rtu_request_length(buf_.data(), len_);
  if (want == kRtuLengthByGap) {
    if (!gap) return Result::none;
    want = len_;  // everything up to the gap is one frame
  } else if (want == 0 || len_ < want) {
    if (!gap) return Result::none;
    len_ = 0;  // cut short by the gap
    return Result::dropped;
  }
  if (want < 4 || want > kMaxFrame || !crc_ok(buf_.data(), want)) {
    len_ = 0;  // a bad frame: drop everything buffered, the next frame starts after a gap
    return Result::dropped;
  }
  out = Frame();
  for (size_t k = 0; k < want; ++k) out.push(buf_[k]);
  std::memmove(buf_.data(), buf_.data() + want, len_ - want);
  len_ -= want;
  return Result::frame;
}

bool RtuDeframer::take_first(uint8_t address, bool (*match)(const uint8_t* pdu, size_t len), Frame& out) {
  size_t pos = 0;
  while (pos < len_) {
    const uint8_t* f = buf_.data() + pos;
    const size_t want = rtu_request_length(f, len_ - pos);
    if (want == 0 || want == kRtuLengthByGap || len_ - pos < want) return false;
    if (want < 4 || want > kMaxFrame || !crc_ok(f, want)) return false;
    if (f[0] == address && match(f + 1, want - 3)) {
      out = Frame();
      for (size_t k = 0; k < want; ++k) out.push(f[k]);
      std::memmove(buf_.data() + pos, buf_.data() + pos + want, len_ - pos - want);
      len_ -= want;
      return true;
    }
    pos += want;
  }
  return false;
}

Frame build_rtu_answer(uint8_t address, const Pdu& pdu) {
  Frame f;
  f.push(address);
  for (size_t k = 0; k < pdu.len; ++k) f.push(pdu.bytes[k]);
  f.append_crc();
  return f;
}

}  // namespace modbus
}  // namespace rdc
