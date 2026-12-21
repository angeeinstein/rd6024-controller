#include "rx_spill.h"

#include <cstring>

namespace rdc {

size_t RxSpill::push(const uint8_t* data, size_t len, ByteSink& sink, bool& stopped) {
  stopped = false;
  if (len == 0) return 0;
  size_t off = sink.take(data, len);
  while (off < len) {
    if (!sink.run()) {
      stopped = true;
      return off;
    }
    const size_t t = sink.take(data + off, len - off);
    if (t == 0) break;  // it cannot take more now (it waits): keep the rest
    off += t;
  }
  return off;
}

void RxSpill::drain(ByteSink& sink) {
  if (len_ == 0) return;
  bool stopped = false;
  const size_t took = push(buf_.data(), len_, sink, stopped);
  if (took > 0) {
    std::memmove(buf_.data(), buf_.data() + took, len_ - took);
    len_ -= took;
  }
}

bool RxSpill::receive(const uint8_t* data, size_t len, ByteSink& sink) {
  drain(sink);
  size_t off = 0;
  if (len_ == 0) {
    bool stopped = false;
    off = push(data, len, sink, stopped);
    if (stopped) return true;  // the connection closes anyway: the rest does not matter
  }
  // Kept bytes still waiting: the new ones wait behind them, in order.
  const size_t rest = len - off;
  if (len_ > limit_ || rest > limit_ - len_) return false;
  if (rest > 0) {
    std::memcpy(buf_.data() + len_, data + off, rest);
    len_ += rest;
  }
  return true;
}

}  // namespace rdc
