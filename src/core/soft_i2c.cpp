#include "soft_i2c.h"

namespace rdc {

bool SoftI2c::clock_up() {
  p_.scl(true);
  for (int k = 0; k < kStretch; ++k) {
    p_.wait();
    if (p_.scl_in()) return true;
  }
  return false;
}

bool SoftI2c::idle() {
  p_.sda(true);
  if (!clock_up()) return false;
  // A chip that was interrupted while sending a 0 holds the data line until it has seen its clocks.
  for (int k = 0; k < 9 && !p_.sda_in(); ++k) {
    p_.scl(false);
    p_.wait();
    if (!clock_up()) return false;
  }
  return p_.sda_in();
}

// Data falls while the clock is high. Also as the repeated start (the clock is low then).
bool SoftI2c::start() {
  p_.sda(true);
  p_.wait();
  if (!clock_up() || !p_.sda_in()) return false;
  p_.sda(false);
  p_.wait();
  p_.scl(false);
  p_.wait();
  return true;
}

void SoftI2c::stop() {
  p_.scl(false);
  p_.sda(false);
  p_.wait();
  clock_up();
  p_.sda(true);
  p_.wait();
}

bool SoftI2c::put(uint8_t byte, bool& ack) {
  for (int bit = 7; bit >= 0; --bit) {
    p_.sda((byte >> bit & 1) != 0);
    p_.wait();
    if (!clock_up()) return false;
    p_.scl(false);
  }
  p_.sda(true);
  p_.wait();
  if (!clock_up()) return false;
  ack = !p_.sda_in();
  p_.scl(false);
  p_.wait();
  return true;
}

bool SoftI2c::get(uint8_t& byte, bool ack) {
  byte = 0;
  p_.sda(true);
  for (int bit = 0; bit < 8; ++bit) {
    p_.wait();
    if (!clock_up()) return false;
    byte = static_cast<uint8_t>(byte << 1 | (p_.sda_in() ? 1 : 0));
    p_.scl(false);
  }
  p_.sda(!ack);
  p_.wait();
  if (!clock_up()) return false;
  p_.scl(false);
  p_.wait();
  return true;
}

bool SoftI2c::transfer(uint8_t addr, uint8_t reg, uint8_t* out, size_t len) {
  bool ack = false;
  if (!start()) return false;
  if (!put(static_cast<uint8_t>(addr << 1), ack) || !ack) return false;
  if (!put(reg, ack) || !ack) return false;
  if (!start()) return false;
  if (!put(static_cast<uint8_t>(addr << 1 | 1), ack) || !ack) return false;
  for (size_t k = 0; k < len; ++k)
    if (!get(out[k], k + 1 < len)) return false;
  return true;
}

bool SoftI2c::read(uint8_t addr, uint8_t reg, uint8_t* out, size_t len) {
  if (len == 0 || !idle()) return false;
  const bool ok = transfer(addr, reg, out, len);
  stop();
  return ok;
}

}  // namespace rdc
