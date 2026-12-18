#include "transport.h"

namespace rdc {

int64_t wire_time_us(size_t n_bytes, uint32_t baud) {
  if (baud == 0) return 0;
  return static_cast<int64_t>(n_bytes) * 10 * 1000000 / baud;
}

SimTransport::SimTransport(SimRd60xx& sim, Clock& clock, int64_t latency_us, uint32_t baud)
    : sim_(sim), clock_(clock), latency_us_(latency_us), baud_(baud) {}

bool SimTransport::write(const uint8_t* data, size_t len) {
  for (size_t k = 0; k < len; ++k) rx_.push(data[k]);
  const size_t n = modbus::request_length(rx_.data(), rx_.size());
  if (n == 0) {
    if (rx_.size() >= modbus::kMaxFrame) rx_.len = 0;  // garbage that never forms a frame
    return true;
  }
  const int64_t now = clock_.now_us();
  std::optional<modbus::Frame> answer = sim_.handle(rx_.data(), n, now / 1000);
  rx_.len = 0;  // the device resynchronises after each frame (a pause follows on a real line)
  if (!answer) return true;
  if (drop_next_ > 0) {
    --drop_next_;
    return true;
  }
  if (corrupt_next_ > 0 && answer->len >= 5) {
    --corrupt_next_;
    answer->bytes[answer->len - 3] ^= 0x01;  // the last byte before the CRC: lengths stay valid
  }
  // Noise injected earlier stays in front of the answer.
  for (size_t k = 0; k < answer->len; ++k) pending_.push(answer->bytes[k]);
  ready_at_us_ = now + wire_time_us(n, baud_) + latency_us_ + wire_time_us(answer->len, baud_);
  return true;
}

void SimTransport::inject_noise(const uint8_t* data, size_t len) {
  for (size_t k = 0; k < len; ++k) pending_.push(data[k]);
  ready_at_us_ = clock_.now_us();
}

size_t SimTransport::read(uint8_t* buf, size_t max, int64_t timeout_us) {
  const int64_t now = clock_.now_us();
  const bool have = pending_pos_ < pending_.len;
  if (!have || ready_at_us_ > now + timeout_us) {
    clock_.sleep_us(timeout_us);
    return 0;
  }
  if (ready_at_us_ > now) clock_.sleep_us(ready_at_us_ - now);
  size_t n = 0;
  while (n < max && pending_pos_ < pending_.len) buf[n++] = pending_.bytes[pending_pos_++];
  if (pending_pos_ >= pending_.len) {
    pending_.len = 0;
    pending_pos_ = 0;
  }
  return n;
}

void SimTransport::flush_input() {
  // Only bytes that have already "arrived" are dropped, as on a real port. An answer still on
  // its way stays (it would arrive later and confuse the next transaction, as on a real line).
  if (pending_pos_ < pending_.len && ready_at_us_ <= clock_.now_us()) {
    pending_.len = 0;
    pending_pos_ = 0;
  }
}

}  // namespace rdc
