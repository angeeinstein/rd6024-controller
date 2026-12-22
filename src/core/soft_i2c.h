// An I2C master in software, for the few slow reads of the expansion bus (D11, D23).
//
// Why not the chip's I2C unit: the driver of the pinned ESP-IDF (5.2.1) keeps its lock after a failed
// transfer, and waits without a limit when a line is held low. A pulled plug would have ended the
// reader, a short could have taken the start-up with it. Here every wait has an end, and it is tested
// on the PC against a simulated chip.
//
// About 100 kHz when wait() is 5 us. Portable: the pins are an interface.
#pragma once

#include <cstddef>
#include <cstdint>

#include "pd_sink.h"

namespace rdc {

// Two open-drain lines with pull-ups: true lets a line go high, false pulls it low.
class I2cPins {
 public:
  virtual ~I2cPins() = default;
  virtual void scl(bool high) = 0;
  virtual void sda(bool high) = 0;
  virtual bool scl_in() = 0;
  virtual bool sda_in() = 0;
  virtual void wait() = 0;  // half a clock period
};

class SoftI2c : public I2cBus {
 public:
  // How long a chip may hold the clock low (clock stretching), in half periods: 5 ms at 5 us.
  static constexpr int kStretch = 1000;

  explicit SoftI2c(I2cPins& pins) : p_(pins) {}

  // Writes the register number, then reads `len` bytes after a repeated start. False: a line is held
  // low, nothing answered at the address, or the chip held the clock for too long.
  bool read(uint8_t addr, uint8_t reg, uint8_t* out, size_t len) override;

 private:
  bool clock_up();                     // false: the clock stayed low
  bool idle();                         // both lines high; frees a chip stuck in the middle of a byte
  bool start();
  void stop();
  bool put(uint8_t byte, bool& ack);   // false: the clock stayed low
  bool get(uint8_t& byte, bool ack);
  bool transfer(uint8_t addr, uint8_t reg, uint8_t* out, size_t len);

  I2cPins& p_;
};

}  // namespace rdc
