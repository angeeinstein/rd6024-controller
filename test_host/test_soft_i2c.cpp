// The software I2C master against a simulated chip that follows the two lines bit by bit.
#include <array>

#include "soft_i2c.h"
#include "testing.h"

using namespace rdc;

namespace {

struct Wire : I2cPins {
  // lines as the master and the chip pull them (false: low)
  bool m_scl = true, m_sda = true, c_scl = true, c_sda = true;
  bool short_scl = false, short_sda = false;
  int64_t waits = 0;

  // the chip
  uint8_t addr = 0x28;
  bool present = true;
  std::array<uint8_t, 256> regs{};
  int stretch = 0;       // holds the clock this long after every byte
  int stretch_left = 0;
  int starts = 0, stops = 0;
  enum class St { idle, addr, reg, send, ignore } st = St::idle;
  int bits = 0;
  uint8_t shift = 0, ptr = 0;
  bool acking = false, master_acked = true;
  int dies_after_bits = -1;  // the plug is pulled after so many clocks

  bool line_scl() const { return m_scl && c_scl && !short_scl; }
  bool line_sda() const { return m_sda && c_sda && !short_sda; }

  void scl(bool h) override { change([&] { m_scl = h; }); }
  void sda(bool h) override { change([&] { m_sda = h; }); }
  bool scl_in() override { return line_scl(); }
  bool sda_in() override { return line_sda(); }
  void wait() override {
    ++waits;
    if (stretch_left > 0 && --stretch_left == 0) change([&] { c_scl = true; });
  }

  template <typename F>
  void change(F f) {
    const bool c0 = line_scl(), d0 = line_sda();
    f();
    const bool c1 = line_scl(), d1 = line_sda();
    if (!present) return;
    if (c0 && c1 && d0 != d1) {
      if (d0) {
        ++starts;
        st = St::addr;
      } else {
        ++stops;
        st = St::idle;
      }
      bits = 0;
      acking = false;
      c_sda = true;
    } else if (!c0 && c1) {
      rise();
    } else if (c0 && !c1) {
      fall();
    }
  }

  void rise() {
    if (dies_after_bits > 0 && --dies_after_bits == 0) {
      present = false;
      c_sda = c_scl = true;
      return;
    }
    if (st == St::idle || st == St::ignore) return;
    if (acking) {
      if (st == St::send) master_acked = !line_sda();
      return;
    }
    if (st != St::send) shift = static_cast<uint8_t>(shift << 1 | (line_sda() ? 1 : 0));
    ++bits;
  }

  void put_bit() { c_sda = (regs[ptr] >> (7 - bits) & 1) != 0; }

  void fall() {
    if (st == St::idle || st == St::ignore) return;
    if (acking) {  // the ninth clock is over
      acking = false;
      bits = 0;
      c_sda = true;
      if (st == St::addr) {
        st = (shift & 1) != 0 ? St::send : St::reg;
      } else if (st == St::send) {
        ++ptr;
        if (!master_acked) st = St::idle;
      }
      if (st == St::send) put_bit();
      return;
    }
    if (bits < 8) {
      if (st == St::send) put_bit();
      return;
    }
    acking = true;
    if (st == St::send) {
      c_sda = true;  // the master answers
    } else if (st == St::addr && shift >> 1 != addr) {
      st = St::ignore;
      acking = false;
      return;
    } else {
      if (st == St::reg) ptr = shift;
      c_sda = false;
    }
    if (stretch > 0) {
      c_scl = false;
      stretch_left = stretch;
    }
  }
};

}  // namespace

TEST(reads_registers) {
  Wire w;
  w.regs[0x91] = 0xA5;
  w.regs[0x92] = 0x00;
  w.regs[0x93] = 0xFF;
  w.regs[0x94] = 0x3C;
  SoftI2c b(w);
  for (int round = 0; round < 3; ++round) {
    uint8_t v[4] = {};
    REQUIRE(b.read(0x28, 0x91, v, 4));
    CHECK_EQ(int{v[0]}, 0xA5);
    CHECK_EQ(int{v[1]}, 0x00);
    CHECK_EQ(int{v[2]}, 0xFF);
    CHECK_EQ(int{v[3]}, 0x3C);
    CHECK(w.line_scl() && w.line_sda());  // the bus is free again
  }
  CHECK_EQ(w.starts, 6);
  CHECK_EQ(w.stops, 3);
}

TEST(an_address_nobody_has_is_no_answer_and_the_next_read_works) {
  Wire w;
  w.regs[0x2F] = 0x25;
  SoftI2c b(w);
  uint8_t v = 0;
  CHECK(!b.read(0x08, 0x00, &v, 1));
  CHECK(w.line_scl() && w.line_sda());
  REQUIRE(b.read(0x28, 0x2F, &v, 1));
  CHECK_EQ(int{v}, 0x25);
}

TEST(a_chip_that_holds_the_clock_is_waited_for_but_not_forever) {
  Wire w;
  w.regs[1] = 0x81;
  w.stretch = 300;
  SoftI2c b(w);
  uint8_t v = 0;
  REQUIRE(b.read(0x28, 1, &v, 1));
  CHECK_EQ(int{v}, 0x81);
  w.stretch = 100000;
  CHECK(!b.read(0x28, 1, &v, 1));
}

TEST(a_line_held_low_ends_at_once) {
  for (const bool clock : {true, false}) {
    Wire w;
    (clock ? w.short_scl : w.short_sda) = true;
    SoftI2c b(w);
    uint8_t v = 0;
    CHECK(!b.read(0x28, 0, &v, 1));
    CHECK(w.waits <= SoftI2c::kStretch + 100);
    w.short_scl = w.short_sda = false;
    CHECK(b.read(0x28, 0, &v, 1));  // the short is gone
  }
}

TEST(a_plug_pulled_at_any_moment_never_blocks_the_next_read) {
  for (int n = 1; n < 45; ++n) {
    Wire w;
    w.regs[0x10] = 0x00;
    w.regs[0x11] = 0x5A;
    w.dies_after_bits = n;
    SoftI2c b(w);
    uint8_t v[2] = {};
    b.read(0x28, 0x10, v, 2);
    CHECK(w.waits < 3 * SoftI2c::kStretch);
    w.dies_after_bits = -1;
    w.present = true;
    w.st = Wire::St::idle;
    REQUIRE(b.read(0x28, 0x10, v, 2));
    CHECK_EQ(int{v[1]}, 0x5A);
  }
}

TEST(a_chip_left_in_the_middle_of_a_byte_is_freed) {
  // The controller restarted while the chip was sending a 0: it still holds the data line.
  Wire w;
  w.regs[0] = 0x00;
  w.regs[1] = 0x77;
  w.st = Wire::St::send;
  w.ptr = 0;
  w.bits = 3;
  w.c_sda = false;
  SoftI2c b(w);
  uint8_t v = 0;
  REQUIRE(b.read(0x28, 1, &v, 1));
  CHECK_EQ(int{v}, 0x77);
}
