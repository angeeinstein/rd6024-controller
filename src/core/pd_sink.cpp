#include "pd_sink.h"

#include <initializer_list>

namespace rdc {

namespace {

// HUSB238
constexpr uint8_t kHusbAddr = 0x08;
constexpr uint8_t kHusbStatus0 = 0x00;  // 7..4 voltage code, 3..0 current code
constexpr uint8_t kHusbStatus1 = 0x01;  // 6 attached, 2: 5 V agreed, 1..0 its current code
constexpr float kHusbVolts[] = {0, 5, 9, 12, 15, 18, 20};
constexpr float kHusbAmps[] = {0.5f, 0.7f, 1.0f,  1.25f, 1.5f,  1.75f, 2.0f, 2.25f,
                               2.5f, 2.75f, 3.0f, 3.25f, 3.5f, 4.0f,  4.5f, 5.0f};
constexpr float kHusb5vAmps[] = {0.5f, 1.5f, 2.4f, 3.0f};

// STUSB4500: 0x28 to 0x2B by two address pins.
constexpr uint8_t kStusbAddrFirst = 0x28;
constexpr uint8_t kStusbAddrLast = 0x2B;
constexpr uint8_t kStusbDeviceId = 0x2F;
constexpr uint8_t kStusbPortStatus = 0x0E;  // 0 attached
constexpr uint8_t kStusbCcStatus = 0x11;    // 1..0 CC1, 3..2 CC2: 0 none, 1 default, 2 1.5 A, 3 3 A
constexpr uint8_t kStusbVbusSel = 0x21;     // the voltage in use, 0.1 V per step
constexpr uint8_t kStusbPeState = 0x29;     // 0x18, 0x19: a contract is in force
constexpr uint8_t kStusbRdo = 0x91;         // the request sent to the source, 4 bytes, low byte first
constexpr float kCcAmps[] = {0.5f, 0.5f, 1.5f, 3.0f};

// AP33772S (words low byte first)
constexpr uint8_t kApAddr = 0x52;
constexpr uint8_t kApVreq = 0x14;  // 50 mV per step
constexpr uint8_t kApIreq = 0x15;  // 10 mA per step

// Power delivery ends at 48 V and 5 A; a little above, for rounding in the chips.
constexpr float kMaxV = 50.0f;
constexpr float kMaxI = 5.1f;

uint16_t word(const uint8_t* b) { return static_cast<uint16_t>(b[0] | (b[1] << 8)); }

bool possible(const PdContract& c) {
  if (!c.attached) return true;
  return c.v >= 3.0f && c.v <= kMaxV && c.i > 0 && c.i <= kMaxI;
}

bool read_husb(I2cBus& bus, uint8_t addr, PdContract& c) {
  uint8_t s0 = 0, s1 = 0;
  if (!bus.read(addr, kHusbStatus0, &s0, 1) || !bus.read(addr, kHusbStatus1, &s1, 1)) return false;
  const uint8_t volts = s0 >> 4;
  if (volts >= sizeof kHusbVolts / sizeof kHusbVolts[0]) return false;
  c.attached = (s1 & 0x40) != 0;
  if (!c.attached) return true;
  if (volts != 0) {
    c.pd = true;
    c.v = kHusbVolts[volts];
    c.i = kHusbAmps[s0 & 0x0F];
  } else {
    c.v = 5;
    c.i = (s1 & 0x04) != 0 ? kHusb5vAmps[s1 & 0x03] : kHusb5vAmps[0];
  }
  return true;
}

bool read_stusb(I2cBus& bus, uint8_t addr, PdContract& c) {
  uint8_t port = 0, state = 0;
  if (!bus.read(addr, kStusbPortStatus, &port, 1) || !bus.read(addr, kStusbPeState, &state, 1)) return false;
  c.attached = (port & 0x01) != 0;
  if (!c.attached) return true;
  if (state == 0x18 || state == 0x19) {
    // The voltage comes from what the chip watches on its input: the request itself names only the
    // position in the source's list.
    uint8_t vsel = 0, rdo[4] = {};
    if (!bus.read(addr, kStusbVbusSel, &vsel, 1) || !bus.read(addr, kStusbRdo, rdo, 4)) return false;
    const uint32_t r = static_cast<uint32_t>(rdo[0]) | static_cast<uint32_t>(rdo[1]) << 8 |
                       static_cast<uint32_t>(rdo[2]) << 16 | static_cast<uint32_t>(rdo[3]) << 24;
    c.pd = true;
    c.v = static_cast<float>(vsel) * 0.1f;
    c.i = static_cast<float>((r >> 10) & 0x3FF) * 0.01f;  // the operating current
    return true;
  }
  // Evaluating, requesting, waiting for the new voltage: a source may offer again at any time, and the
  // old agreement holds meanwhile. No answer, so the last value stays (InputSource::kHoldMs).
  if (state >= 0x15 && state <= 0x17) return false;
  uint8_t cc = 0;
  if (!bus.read(addr, kStusbCcStatus, &cc, 1)) return false;
  const uint8_t cc1 = cc & 0x03, cc2 = (cc >> 2) & 0x03;
  c.v = 5;
  c.i = kCcAmps[cc1 > cc2 ? cc1 : cc2];
  return true;
}

bool read_ap(I2cBus& bus, uint8_t addr, PdContract& c) {
  uint8_t v[2] = {}, i[2] = {};
  if (!bus.read(addr, kApVreq, v, 2) || !bus.read(addr, kApIreq, i, 2)) return false;
  c.v = static_cast<float>(word(v)) * 0.05f;
  c.i = static_cast<float>(word(i)) * 0.01f;
  c.attached = c.pd = word(v) != 0 && word(i) != 0;
  return true;
}

}  // namespace

const char* pd_chip_name(PdChip c) {
  switch (c) {
    case PdChip::husb238: return "HUSB238";
    case PdChip::stusb4500: return "STUSB4500";
    case PdChip::ap33772s: return "AP33772S";
    case PdChip::none: break;
  }
  return "";
}

bool pd_read_contract(I2cBus& bus, const PdDevice& dev, PdContract& out) {
  PdContract c;
  bool ok = false;
  switch (dev.chip) {
    case PdChip::husb238: ok = read_husb(bus, dev.addr, c); break;
    case PdChip::stusb4500: ok = read_stusb(bus, dev.addr, c); break;
    case PdChip::ap33772s: ok = read_ap(bus, dev.addr, c); break;
    case PdChip::none: break;
  }
  if (!ok || !possible(c)) return false;
  if (!c.attached) c = PdContract();
  out = c;
  return true;
}

PdDevice pd_detect(I2cBus& bus) {
  // The one with an ID first.
  for (uint8_t a = kStusbAddrFirst; a <= kStusbAddrLast; ++a) {
    uint8_t id = 0;
    if (bus.read(a, kStusbDeviceId, &id, 1) && (id == 0x21 || id == 0x25)) return {PdChip::stusb4500, a};
  }
  PdContract c;
  for (const PdDevice d : {PdDevice{PdChip::husb238, kHusbAddr}, PdDevice{PdChip::ap33772s, kApAddr}})
    if (pd_read_contract(bus, d, c)) return d;
  return {};
}

}  // namespace rdc
