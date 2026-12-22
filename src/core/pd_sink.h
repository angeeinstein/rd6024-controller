// USB-C power delivery sink controllers on the I2C expansion bus (PLAN 4.3, D10, D23).
//
// Three chips are known: HUSB238, STUSB4500 and AP33772S. All of them negotiate with the source by
// themselves; this code only READS what they agreed on. Asking for another voltage is left out on
// purpose: which voltages the step-up converter behind the chip can take is not known here, and a
// wrong request could destroy it. The profile is chosen on the board (HUSB238: resistors,
// STUSB4500: its own memory).
//
// Register facts come from the chips' public drivers; none of it has run on real hardware yet.
//
// Portable: the bus is an interface, the tests use register tables.
#pragma once

#include <cstddef>
#include <cstdint>

namespace rdc {

// One I2C bus. read(): writes the register number, then reads `len` bytes. False when nothing
// answered (or the transfer failed).
class I2cBus {
 public:
  virtual ~I2cBus() = default;
  virtual bool read(uint8_t addr, uint8_t reg, uint8_t* out, size_t len) = 0;
};

enum class PdChip : uint8_t { none, husb238, stusb4500, ap33772s };
const char* pd_chip_name(PdChip c);  // "HUSB238", ...; "" for none

struct PdDevice {
  PdChip chip = PdChip::none;
  uint8_t addr = 0;
};

// Looks at the known addresses only. Two of the chips have no ID register: they are taken for
// what they are when their registers hold possible values.
PdDevice pd_detect(I2cBus& bus);

// What the source has agreed to deliver.
struct PdContract {
  bool attached = false;  // a source is connected
  bool pd = false;        // agreed by power delivery; false: only what the plug's resistors say
  float v = 0;            // V
  float i = 0;            // A
  float power_w() const { return v * i; }
};

// False: the chip did not answer, or answered something impossible; `out` is unchanged then.
bool pd_read_contract(I2cBus& bus, const PdDevice& dev, PdContract& out);

}  // namespace rdc
