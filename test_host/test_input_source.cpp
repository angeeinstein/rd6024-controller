// The input source: what the USB-C chips report, and the power budget that follows from it.
#include <array>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <map>
#include <string>

#include "input_source.h"
#include "testing.h"

using namespace rdc;

namespace {

// Chips as register tables.
struct FakeBus : I2cBus {
  std::map<uint8_t, std::array<uint8_t, 256>> chips;
  int reads = 0;
  bool read(uint8_t addr, uint8_t reg, uint8_t* out, size_t len) override {
    ++reads;
    const auto it = chips.find(addr);
    if (it == chips.end()) return false;
    for (size_t k = 0; k < len; ++k) out[k] = it->second[static_cast<uint8_t>(reg + k)];
    return true;
  }
  void set(uint8_t addr, uint8_t reg, std::initializer_list<uint8_t> v) {
    if (!chips.count(addr)) chips[addr].fill(0);
    for (const uint8_t b : v) chips[addr][reg++] = b;
  }
};

PdContract contract(float v, float i) {
  PdContract c;
  c.attached = c.pd = true;
  c.v = v;
  c.i = i;
  return c;
}

InputConfig pd_config(float pct = 75) {
  InputConfig c;
  c.kind = InputKind::usb_pd;
  c.usable_pct = pct;
  return c;
}

const PdDevice kDev{PdChip::husb238, 0x08};

std::string text_of(const InputSource& s, int64_t now) {
  char t[96];
  s.text(now, t, sizeof t);
  return t;
}

}  // namespace

TEST(no_chip_is_no_chip) {
  FakeBus b;
  CHECK(pd_detect(b).chip == PdChip::none);
  PdContract c;
  CHECK(!pd_read_contract(b, PdDevice(), c));
}

TEST(husb238) {
  FakeBus b;
  b.set(0x08, 0x00, {0x6B, 0x40 | 0x08});  // 20 V, 3.25 A, attached
  const PdDevice d = pd_detect(b);
  REQUIRE(d.chip == PdChip::husb238);
  PdContract c;
  REQUIRE(pd_read_contract(b, d, c));
  CHECK(c.attached && c.pd);
  CHECK_NEAR(c.v, 20, 1e-6);
  CHECK_NEAR(c.i, 3.25, 1e-6);
  b.set(0x08, 0x00, {0x00, 0x40 | 0x04 | 0x01});  // 5 V by the plug's resistors, 1.5 A
  REQUIRE(pd_read_contract(b, d, c));
  CHECK(c.attached && !c.pd);
  CHECK_NEAR(c.power_w(), 7.5, 1e-5);
  b.set(0x08, 0x00, {0x6B, 0x00});  // nothing attached: the old voltage code does not count
  REQUIRE(pd_read_contract(b, d, c));
  CHECK(!c.attached);
  CHECK_NEAR(c.power_w(), 0, 1e-6);
  b.set(0x08, 0x00, {0x70, 0x40});  // a voltage code that does not exist
  c = contract(9, 3);
  CHECK(!pd_read_contract(b, d, c));
  CHECK_NEAR(c.v, 9, 1e-6);  // unchanged
}

TEST(stusb4500) {
  FakeBus b;
  b.set(0x29, 0x2F, {0x25});
  b.set(0x29, 0x0E, {0x01});
  b.set(0x29, 0x29, {0x18});
  b.set(0x29, 0x21, {150});  // 15.0 V
  // Position 4, operating 2.8 A of 3.0 A.
  const uint32_t rdo = 4u << 28 | 280u << 10 | 300u;
  b.set(0x29, 0x91, {static_cast<uint8_t>(rdo), static_cast<uint8_t>(rdo >> 8), static_cast<uint8_t>(rdo >> 16),
                     static_cast<uint8_t>(rdo >> 24)});
  const PdDevice d = pd_detect(b);
  REQUIRE(d.chip == PdChip::stusb4500);
  CHECK_EQ(int{d.addr}, 0x29);
  PdContract c;
  REQUIRE(pd_read_contract(b, d, c));
  CHECK(c.pd);
  CHECK_NEAR(c.v, 15, 1e-4);
  CHECK_NEAR(c.i, 2.8, 1e-4);
  b.set(0x29, 0x29, {0x16});  // it negotiates again: no answer, the old value stays
  CHECK(!pd_read_contract(b, d, c));
  CHECK_NEAR(c.v, 15, 1e-4);
  b.set(0x29, 0x29, {0x13});       // no agreement
  b.set(0x29, 0x11, {0x03 << 2});  // CC2: 3 A
  REQUIRE(pd_read_contract(b, d, c));
  CHECK(c.attached && !c.pd);
  CHECK_NEAR(c.power_w(), 15, 1e-4);
  b.set(0x29, 0x0E, {0x00});
  REQUIRE(pd_read_contract(b, d, c));
  CHECK(!c.attached);
}

TEST(ap33772s) {
  FakeBus b;
  b.set(0x52, 0x14, {0x30, 0x02});  // 560 x 50 mV = 28 V
  PdContract c;
  // The two words overlap in this flat table (0x14/0x15), so the current is chosen to fit: 0x0102.
  b.set(0x52, 0x15, {0x02, 0x01});  // V 0x0230, I 0x0102 = 2.58 A
  const PdDevice d = pd_detect(b);
  REQUIRE(d.chip == PdChip::ap33772s);
  REQUIRE(pd_read_contract(b, d, c));
  CHECK_NEAR(c.v, 28, 1e-3);
  CHECK_NEAR(c.i, 2.58, 1e-3);
}

TEST(another_chip_at_the_same_address_is_not_taken_for_one) {
  FakeBus b;
  b.set(0x52, 0x14, {0xFF, 0xFF, 0xFF});  // an empty EEPROM
  b.set(0x08, 0x00, {0xFF, 0xFF});
  b.set(0x28, 0x2F, {0xA0});
  CHECK(pd_detect(b).chip == PdChip::none);
}

TEST(a_source_set_by_hand) {
  InputSource s;
  CHECK(!s.state(0).active);
  CHECK(!s.state(0).budget_w.has_value());
  InputConfig c;
  c.kind = InputKind::manual;
  char why[120];
  CHECK(!c.valid(why, sizeof why));
  CHECK_EQ(why, "The power of the source must be from 1.0 to 5000.0 W.");
  c.source_w = 65;
  REQUIRE(c.valid(why, sizeof why));
  s.configure(0, c);
  CHECK_NEAR(*s.state(0).budget_w, 48.75, 1e-4);
  CHECK_EQ(text_of(s, 0), "set by hand");
  c.usable_pct = 5;
  CHECK(!c.valid(why, sizeof why));
  CHECK_EQ(why, "The usable share must be from 10.0 to 100.0 %.");
  c.usable_pct = NAN;
  CHECK(!c.valid(why, sizeof why));
}

TEST(a_lower_contract_counts_at_once_a_higher_one_after_two_seconds) {
  InputSource s;
  s.configure(0, pd_config());
  CHECK(!s.state(10).budget_w.has_value());  // not known yet
  s.on_chip(20, kDev, contract(20, 5));
  CHECK_NEAR(*s.state(20).budget_w, 75, 1e-4);
  CHECK_EQ(text_of(s, 20), "USB-C PD 20.0 V 5.0 A");
  s.on_chip(220, kDev, contract(9, 3));
  CHECK_NEAR(*s.state(220).source_w, 27, 1e-4);
  int64_t t = 420;
  for (; t < 420 + InputSource::kRaiseMs; t += 200) {
    s.on_chip(t, kDev, contract(20, 3));
    CHECK_NEAR(*s.state(t).source_w, 27, 1e-4);
  }
  s.on_chip(t, kDev, contract(20, 3));
  CHECK_NEAR(*s.state(t).source_w, 60, 1e-4);
}

TEST(an_offer_that_goes_up_and_down_is_not_used) {
  InputSource s;
  s.configure(0, pd_config(100));
  s.on_chip(0, kDev, contract(5, 3));
  for (int64_t t = 200; t < 20000; t += 200) {
    s.on_chip(t, kDev, contract(20, (t / 1000) % 2 != 0 ? 3.0f : 2.0f));
    CHECK(*s.state(t).source_w <= 40.001f);  // never the 60 W that hold for one second only
  }
}

TEST(a_silent_chip_ends_in_the_fallback) {
  InputSource s;
  s.configure(1000, pd_config());
  CHECK(!s.state(1000 + InputSource::kHoldMs).source_w.has_value());
  CHECK_EQ(text_of(s, 1000), "looking for the USB-C chip");
  CHECK_NEAR(*s.state(1001 + InputSource::kHoldMs).source_w, 15, 1e-6);
  CHECK(s.state(1001 + InputSource::kHoldMs).fallback);
  s.on_chip(9000, kDev, contract(20, 5));  // it answers after all: used at once
  CHECK_NEAR(*s.state(9000).source_w, 100, 1e-4);
  s.on_chip(9200, kDev, std::nullopt);
  CHECK_NEAR(*s.state(9000 + InputSource::kHoldMs).source_w, 100, 1e-4);  // one lost answer is nothing
  CHECK_NEAR(*s.state(9001 + InputSource::kHoldMs).source_w, 15, 1e-6);
  CHECK_EQ(text_of(s, 13000), "the USB-C chip does not answer, 15.0 W assumed");
  s.on_chip(14000, kDev, PdContract());
  CHECK(s.state(14000).fallback);
  CHECK_EQ(text_of(s, 14000), "no source at the USB-C chip, 15.0 W assumed");
}

TEST(a_source_weaker_than_the_fallback_counts_at_once) {
  // Found in review: "nothing attached" counted as 0 W, so 2.5 W looked like a rise from it.
  PdContract weak;
  weak.attached = true;
  weak.v = 5;
  weak.i = 0.5f;
  InputSource s;
  s.configure(0, pd_config(100));
  s.on_chip(0, kDev, PdContract());
  CHECK_NEAR(*s.state(0).source_w, 15, 1e-6);
  s.on_chip(200, kDev, weak);
  CHECK_NEAR(*s.state(200).source_w, 2.5, 1e-6);
  s.on_chip(400, kDev, PdContract());  // unplugged: 15 W is more, so only after 2 s
  CHECK_NEAR(*s.state(400).source_w, 2.5, 1e-6);
  CHECK_NEAR(*s.state(401 + InputSource::kHoldMs).source_w, 2.5, 1e-6);  // silent: not more either
  CHECK(s.state(401 + InputSource::kHoldMs).fallback);
}

TEST(only_what_was_offered_for_two_seconds_counts) {
  // Found in review: 27 W for 1.9 s, then 100 W, had the 100 W in force after 0.1 s.
  InputSource s;
  s.configure(0, pd_config(100));
  s.on_chip(0, kDev, contract(5, 3));
  int64_t t = 200;
  for (; t < 2100; t += 200) s.on_chip(t, kDev, contract(9, 3));
  for (; t < 2200 + InputSource::kRaiseMs; t += 200) {
    s.on_chip(t, kDev, contract(20, 5));
    CHECK(*s.state(t).source_w <= 27.001f);
  }
  for (; t < 5000; t += 200) s.on_chip(t, kDev, contract(20, 5));
  CHECK_NEAR(*s.state(5000).source_w, 100, 1e-4);
}

TEST(the_old_budget_holds_until_the_chip_answers) {
  // Found in review: changing from "by hand" to the chip left no budget for 3 s.
  InputConfig hand;
  hand.kind = InputKind::manual;
  hand.source_w = 20;
  InputSource s;
  s.configure(0, hand);
  s.configure(10000, pd_config());
  CHECK_NEAR(*s.state(10001).budget_w, 15, 1e-4);
  CHECK(!s.state(10001).source_w.has_value());
  InputSource answered = s;
  answered.on_chip(10200, kDev, contract(20, 5));
  CHECK_NEAR(*answered.state(10200).budget_w, 75, 1e-4);
  CHECK_NEAR(*s.state(10001 + InputSource::kHoldMs).budget_w, 11.25, 1e-4);  // silent: the fallback
}

TEST(a_new_kind_forgets_the_chip_a_new_share_does_not) {
  InputSource s;
  s.configure(0, pd_config(75));
  s.on_chip(0, kDev, contract(20, 5));
  s.configure(100, pd_config(50));
  CHECK_NEAR(*s.state(100).budget_w, 50, 1e-4);
  s.configure(200, InputConfig());
  CHECK(!s.state(200).active);
  s.on_chip(300, kDev, contract(20, 5));  // a late answer
  CHECK(!s.state(300).budget_w.has_value());
  s.configure(400, pd_config());
  CHECK(!s.state(400).source_w.has_value());
}

TEST(the_names) {
  for (const InputKind k : {InputKind::none, InputKind::manual, InputKind::usb_pd})
    CHECK(input_kind_from(input_kind_name(k)) == k);
  CHECK(!input_kind_from("usb").has_value());
  CHECK(!input_kind_from(nullptr).has_value());
}
