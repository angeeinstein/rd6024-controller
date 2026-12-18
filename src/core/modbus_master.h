// Modbus RTU master: one synchronous transaction at a time over a Transport.
//
// The same behaviour as rdlib.RtuClient: wait out the inter-frame gap, drop stray input, send,
// read the answer until it is complete or the time is up. No hidden retries: every error is
// returned and counted, and the caller (the poll scheduler) decides what to do.
//
// Safety: the master refuses to send a write to a never-write register (calibration 55..62,
// 256). Such a request returns Result::refused and nothing goes on the wire. This is the last
// line of defence; the layers above refuse them too.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "modbus_rtu.h"
#include "transport.h"

namespace rdc {

struct MasterConfig {
  uint8_t address = 1;          // the supply's Modbus address (menu: Address, 1..255)
  int64_t timeout_us = 500000;  // how long to wait for an answer after the request left the wire
  int64_t min_gap_us = 0;       // a longer silence between frames than Modbus needs, if wanted
};

// The outcome of one transaction.
struct Reply {
  modbus::Result result = modbus::Result::timeout;
  uint8_t exception_code = 0;  // for Result::exception
  int64_t latency_us = 0;      // from the end of sending to the end of the answer
  uint16_t count = 0;          // registers in `regs` (reads)
  std::array<uint16_t, modbus::kMaxReadCount> regs{};

  bool ok() const { return result == modbus::Result::ok; }
  // True when the device answered at all (ok or a Modbus exception): it is alive.
  bool answered() const {
    return result == modbus::Result::ok || result == modbus::Result::exception;
  }
};

// Counts per result and the latency of the last successful transactions.
class MasterStats {
 public:
  static constexpr size_t kWindow = 64;  // latencies kept for median and p95

  void record(modbus::Result r, int64_t latency_us);
  uint32_t count(modbus::Result r) const { return counts_[static_cast<size_t>(r)]; }
  uint32_t total() const;
  // Median and 95th percentile of the latency of the last kWindow ok transactions, in ms
  // (linear interpolation, as rdlib.percentile). nullopt before the first ok transaction.
  std::optional<float> latency_ms_median() const { return percentile_ms(50.0f); }
  std::optional<float> latency_ms_p95() const { return percentile_ms(95.0f); }
  std::optional<float> percentile_ms(float p) const;
  void reset();

 private:
  std::array<uint32_t, modbus::kResultCount> counts_{};
  std::array<int64_t, kWindow> latencies_{};
  size_t latency_count_ = 0;  // how many of the window are filled
  size_t latency_next_ = 0;   // where the next one goes
};

class ModbusMaster {
 public:
  ModbusMaster(Transport& transport, Clock& clock, const MasterConfig& config = MasterConfig());

  Reply read_holding(uint16_t start, uint16_t count);
  Reply write_single(uint16_t reg, uint16_t value);
  Reply write_multiple(uint16_t start, const uint16_t* values, uint16_t count);
  // Sends a prepared request frame (built for this master's address) and waits for the answer.
  Reply transact(const modbus::Frame& request);

  // Silence between frames: 3.5 characters at the line's baud rate, a fixed 1.75 ms above
  // 19200 baud (Modbus specification), or min_gap_us if that is longer.
  int64_t gap_us() const;

  const MasterStats& stats() const { return stats_; }
  MasterStats& stats() { return stats_; }
  const MasterConfig& config() const { return config_; }
  void set_config(const MasterConfig& config) { config_ = config; }

 private:
  Reply finish(Reply reply);

  Transport& transport_;
  Clock& clock_;
  MasterConfig config_;
  MasterStats stats_;
  modbus::ResponseParser parser_;
  int64_t last_activity_us_ = 0;
  bool any_activity_ = false;
};

}  // namespace rdc
