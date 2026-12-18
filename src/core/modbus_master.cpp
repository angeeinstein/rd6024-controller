#include "modbus_master.h"

#include <algorithm>

#include "rd_models.h"

namespace rdc {

using modbus::Result;

// ------------------------------------------------------------------------------------------
// MasterStats
// ------------------------------------------------------------------------------------------

void MasterStats::record(Result r, int64_t latency_us) {
  ++counts_[static_cast<size_t>(r)];
  if (r != Result::ok) return;
  latencies_[latency_next_] = latency_us;
  latency_next_ = (latency_next_ + 1) % kWindow;
  if (latency_count_ < kWindow) ++latency_count_;
}

uint32_t MasterStats::total() const {
  uint32_t n = 0;
  for (uint32_t c : counts_) n += c;
  return n;
}

std::optional<float> MasterStats::percentile_ms(float p) const {
  if (latency_count_ == 0) return std::nullopt;
  std::array<int64_t, kWindow> sorted{};
  std::copy(latencies_.begin(), latencies_.begin() + static_cast<std::ptrdiff_t>(latency_count_),
            sorted.begin());
  std::sort(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(latency_count_));
  const float k = static_cast<float>(latency_count_ - 1) * p / 100.0f;
  const size_t lo = static_cast<size_t>(k);
  const size_t hi = std::min(lo + 1, latency_count_ - 1);
  const float a = static_cast<float>(sorted[lo]);
  const float b = static_cast<float>(sorted[hi]);
  return (a + (b - a) * (k - static_cast<float>(lo))) / 1000.0f;
}

void MasterStats::reset() { *this = MasterStats(); }

// ------------------------------------------------------------------------------------------
// ModbusMaster
// ------------------------------------------------------------------------------------------

ModbusMaster::ModbusMaster(Transport& transport, Clock& clock, const MasterConfig& config)
    : transport_(transport), clock_(clock), config_(config) {}

int64_t ModbusMaster::gap_us() const {
  const uint32_t baud = transport_.baud();
  int64_t t35 = 0;
  if (baud == 0) {
    t35 = 0;
  } else if (baud <= 19200) {
    t35 = static_cast<int64_t>(35) * 1000000 / baud;  // 3.5 characters of 10 bits
  } else {
    t35 = 1750;
  }
  return std::max(t35, config_.min_gap_us);
}

Reply ModbusMaster::read_holding(uint16_t start, uint16_t count) {
  return transact(modbus::build_read(config_.address, start, count));
}

Reply ModbusMaster::write_single(uint16_t reg, uint16_t value) {
  return transact(modbus::build_write_single(config_.address, reg, value));
}

Reply ModbusMaster::write_multiple(uint16_t start, const uint16_t* values, uint16_t count) {
  return transact(modbus::build_write_multiple(config_.address, start, values, count));
}

Reply ModbusMaster::finish(Reply reply) {
  stats_.record(reply.result, reply.latency_us);
  return reply;
}

Reply ModbusMaster::transact(const modbus::Frame& request) {
  Reply reply;
  if (request.size() < 8) {  // a builder refused its values: nothing to send
    reply.result = Result::frame;
    return finish(reply);
  }
  // Never-write registers: refuse before anything goes on the wire.
  const uint8_t fn = request[1];
  if (fn == modbus::kWriteSingle && never_write(modbus::get_u16(&request.bytes[2]))) {
    reply.result = Result::refused;
    return finish(reply);
  }
  if (fn == modbus::kWriteMultiple &&
      touches_never_write(modbus::get_u16(&request.bytes[2]), modbus::get_u16(&request.bytes[4]))) {
    reply.result = Result::refused;
    return finish(reply);
  }

  if (!parser_.begin(request)) {  // not a read or write frame: not something we send
    reply.result = Result::frame;
    return finish(reply);
  }

  // Silence since the last frame on the line.
  if (any_activity_) {
    const int64_t wait = last_activity_us_ + gap_us() - clock_.now_us();
    if (wait > 0) clock_.sleep_us(wait);
  }
  transport_.flush_input();

  const bool sent_ok = transport_.write(request.data(), request.size());
  const int64_t sent = clock_.now_us();
  if (sent_ok) {
    // The answer can only start after the request has left the wire.
    const int64_t deadline =
        sent + wire_time_us(request.size(), transport_.baud()) + config_.timeout_us;
    std::array<uint8_t, modbus::kMaxFrame> chunk{};
    while (!parser_.done()) {
      const int64_t remaining = deadline - clock_.now_us();
      if (remaining <= 0) break;
      const size_t want = std::min(parser_.bytes_wanted(), chunk.size());
      const size_t n = transport_.read(chunk.data(), want, remaining);
      parser_.feed(chunk.data(), n);
    }
  }
  const int64_t end = clock_.now_us();
  last_activity_us_ = end;
  any_activity_ = true;

  // A write that could not be sent counts as "no answer".
  reply.result = sent_ok ? parser_.result() : Result::timeout;
  reply.latency_us = end - sent;
  if (reply.result == Result::exception) reply.exception_code = parser_.exception_code();
  if (reply.result == Result::ok && fn == modbus::kReadHolding) {
    reply.count = static_cast<uint16_t>(parser_.register_count());
    for (uint16_t k = 0; k < reply.count; ++k) reply.regs[k] = parser_.register_at(k);
  }
  return finish(reply);
}

}  // namespace rdc
