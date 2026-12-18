// The byte pipe under the Modbus master, and the clock it uses.
//
// D7: the master does not care how bytes reach the supply. The firmware implements Transport
// for UART1 on the module header (TTL or RS485 mode); SimTransport here connects the master to
// the in-process simulator. Time comes from a Clock so that the host tests run without waiting
// (ManualClock) and the firmware uses its real timer.
#pragma once

#include <cstddef>
#include <cstdint>

#include "modbus_rtu.h"
#include "sim_rd60xx.h"

namespace rdc {

// Microsecond clock. The Modbus inter-frame gap is 1.75 ms at high baud rates, so
// milliseconds are too coarse here.
class Clock {
 public:
  virtual ~Clock() = default;
  virtual int64_t now_us() = 0;          // monotonic
  virtual void sleep_us(int64_t us) = 0;  // block for at least `us` (no-op for us <= 0)
  int64_t now_ms() { return now_us() / 1000; }
};

// A clock that moves only when told to: sleep_us() and advance_us() add to it. For tests, and
// for the simulator's own time line.
class ManualClock : public Clock {
 public:
  explicit ManualClock(int64_t start_us = 0) : t_us_(start_us) {}
  int64_t now_us() override { return t_us_; }
  void sleep_us(int64_t us) override {
    if (us > 0) t_us_ += us;
  }
  void advance_us(int64_t us) { sleep_us(us); }
  void advance_ms(int64_t ms) { sleep_us(ms * 1000); }

 private:
  int64_t t_us_;
};

class Transport {
 public:
  virtual ~Transport() = default;
  // Sends a whole frame. Returns false when the bytes could not be sent.
  virtual bool write(const uint8_t* data, size_t len) = 0;
  // Waits up to timeout_us for at least one byte, then returns what is there, at most `max`
  // bytes. 0 means nothing arrived in time.
  virtual size_t read(uint8_t* buf, size_t max, int64_t timeout_us) = 0;
  // Drops every byte received so far (stray bytes from an earlier, late answer).
  virtual void flush_input() = 0;
  // The line's baud rate, for the inter-frame gap and the wire time. 0 when there is no serial
  // line under it (no wire time is added).
  virtual uint32_t baud() const = 0;
};

// Time n bytes take on a serial line with 8N1 framing (10 bits per byte), in µs. 0 for baud 0.
int64_t wire_time_us(size_t n_bytes, uint32_t baud);

// Connects a ModbusMaster to a SimRd60xx in the same program.
//
// write() hands the request to the simulator at once; its answer becomes readable after
// latency_us plus the wire time of request and answer at the given baud rate (rd_sim answers
// after 40 ms by default, like the stock firmware). read() waits on the clock: with a
// ManualClock the time jumps, with the firmware's clock the task really waits.
class SimTransport : public Transport {
 public:
  SimTransport(SimRd60xx& sim, Clock& clock, int64_t latency_us = 40000, uint32_t baud = 115200);

  bool write(const uint8_t* data, size_t len) override;
  size_t read(uint8_t* buf, size_t max, int64_t timeout_us) override;
  void flush_input() override;
  uint32_t baud() const override { return baud_; }

  void set_latency_us(int64_t us) { latency_us_ = us; }

  // Fault injection for tests: the next n answers are lost / have one byte flipped (CRC error).
  void drop_next(int n) { drop_next_ = n; }
  void corrupt_next(int n) { corrupt_next_ = n; }
  // Bytes sent ahead of the next answer (e.g. garbage on the line).
  void inject_noise(const uint8_t* data, size_t len);

 private:
  SimRd60xx& sim_;
  Clock& clock_;
  int64_t latency_us_;
  uint32_t baud_;
  modbus::Frame rx_;       // what the simulator has received of the current request
  modbus::Frame pending_;  // the answer on its way back
  size_t pending_pos_ = 0;
  int64_t ready_at_us_ = 0;
  int drop_next_ = 0;
  int corrupt_next_ = 0;
};

}  // namespace rdc
