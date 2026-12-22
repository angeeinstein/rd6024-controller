// Model table, register groups and decoding. The values are those of
// tools/tests/test_rd_tools.py (ModelTest), so C++ and Python decode alike.
#include <cmath>
#include <cstring>

#include "rd_models.h"
#include "testing.h"

using namespace rdc;

namespace {

// Decodes registers start.. (values in a list) into a fresh state.
SupplyState decode(const Model* m, uint16_t start, std::initializer_list<uint16_t> values) {
  SupplyState s;
  decode_block(m, start, values.begin(), values.size(), s);
  return s;
}

}  // namespace

TEST(model_ids) {
  CHECK_EQ(model_for_id(60241)->name, "RD6024");
  CHECK_EQ(model_for_id(60062)->name, "RD6006");
  CHECK_EQ(model_for_id(60065)->name, "RD6006P");
  CHECK_EQ(model_for_id(60066)->name, "RK6006");
  CHECK_EQ(model_for_id(60125)->name, "RD6012P");
  CHECK_EQ(model_for_id(60301)->name, "RD6030");
  CHECK(model_for_id(12345) == nullptr);  // unknown: never guessed
  CHECK(model_for_id(60245) == nullptr);
}

TEST(model_table_matches_rdlib) {
  CHECK_EQ(model_count(), 9u);
  const Model* m = model_by_name("rd6024");
  REQUIRE(m != nullptr);
  CHECK_EQ(m->v_div, 100);
  CHECK_EQ(m->i_div, 100);
  CHECK_EQ(m->p_div, 100);
  CHECK_NEAR(m->v_max, 60.0, 1e-6);
  CHECK_NEAR(m->i_max, 24.0, 1e-6);
  CHECK_NEAR(m->p_max(), 1440.0, 1e-3);
  CHECK_EQ(sim_id(*m), 60241);
  const Model* p = model_by_name("RD6006P");
  REQUIRE(p != nullptr);
  CHECK_EQ(p->v_div, 1000);
  CHECK_EQ(p->i_div, 10000);
  const Model* r = model_by_name("RD6012P");
  REQUIRE(r != nullptr);
  CHECK(r->has_ranges());
  CHECK_EQ(r->i_div_by_range[0], 10000);
  CHECK_EQ(r->i_div_by_range[1], 1000);
  CHECK_EQ(sim_id(*r), 60125);
  CHECK(model_by_name("RD9999") == nullptr);
}

TEST(decode_scaling_per_model) {
  // regs {8:1234, 9:500, 10:1200, 11:480, 12:0, 13:5760, 14:6500}
  const SupplyState a = decode(model_by_name("RD6024"), 8, {1234, 500, 1200, 480, 0, 5760, 6500});
  REQUIRE(a.v_set && a.i_set && a.v_out && a.i_out && a.p_out && a.v_in);
  CHECK_NEAR(*a.v_set, 12.34, 1e-5);
  CHECK_NEAR(*a.i_set, 5.00, 1e-5);
  CHECK_NEAR(*a.v_out, 12.00, 1e-5);
  CHECK_NEAR(*a.i_out, 4.80, 1e-5);
  CHECK_NEAR(*a.p_out, 57.60, 1e-4);
  CHECK_NEAR(*a.v_in, 65.00, 1e-5);
  const SupplyState b = decode(model_by_name("RD6006"), 8, {1234, 500, 1200, 480, 0, 5760, 6500});
  REQUIRE(b.i_set);
  CHECK_NEAR(*b.i_set, 0.500, 1e-6);
}

// Registers 34/35 (sign, °C) without a probe read 1/191 on the owner's RD6024 (phase 0): that is
// "no reading", never -191 °C. A plugged-in probe reads normally, also below 0.
TEST(decode_probe_without_probe_is_missing) {
  const Model* m = model_by_name("RD6024");
  CHECK(!decode(m, 34, {1, 191}).temp_ext_c.has_value());
  CHECK(!decode(m, 34, {0, 200}).temp_ext_c.has_value());
  const SupplyState warm = decode(m, 34, {0, 27});
  REQUIRE(warm.temp_ext_c);
  CHECK_NEAR(*warm.temp_ext_c, 27.0, 1e-6);
  const SupplyState cold = decode(m, 34, {1, 5});
  REQUIRE(cold.temp_ext_c);
  CHECK_NEAR(*cold.temp_ext_c, -5.0, 1e-6);
  // A probe pulled out later: the old reading does not stay.
  SupplyState s = warm;
  const uint16_t gone[] = {1, 191};
  decode_block(m, 34, gone, 2, s);
  CHECK(!s.temp_ext_c.has_value());
}

TEST(decode_range_model_uses_register_20) {
  const Model* m = model_by_name("RD6012P");
  // Register 9 and 20 in one block (as the 8..20 status block of a range model).
  uint16_t regs[13] = {};
  regs[1] = 10000;  // register 9
  regs[12] = 0;     // register 20: range 0 -> /10000
  SupplyState s;
  decode_block(m, 8, regs, 13, s);
  REQUIRE(s.i_set);
  CHECK_NEAR(*s.i_set, 1.0, 1e-6);
  regs[12] = 1;  // range 1 -> /1000
  decode_block(m, 8, regs, 13, s);
  CHECK_NEAR(*s.i_set, 10.0, 1e-5);
  CHECK_EQ(*s.current_range, 1);
}

TEST(decode_range_model_without_range_leaves_currents_empty) {
  const Model* m = model_by_name("RD6012P");
  SupplyState s;
  const uint16_t regs[] = {5000, 10000};  // 8, 9 without register 20
  decode_block(m, 8, regs, 2, s);
  CHECK(s.v_set.has_value());
  CHECK(!s.i_set.has_value());  // not guessed
  s.current_range = 0;          // known from an earlier block
  decode_block(m, 8, regs, 2, s);
  REQUIRE(s.i_set);
  CHECK_NEAR(*s.i_set, 1.0, 1e-6);
}

TEST(decode_signed_temperature_and_32_bit) {
  SupplyState s;
  const uint16_t temps[] = {1, 7, 0, 19};  // 4..7: -7 °C
  decode_block(nullptr, 4, temps, 4, s);
  REQUIRE(s.temp_int_c);
  CHECK_NEAR(*s.temp_int_c, -7.0, 1e-6);
  uint16_t bat[10] = {};
  bat[0] = 1;       // 32 battery mode
  bat[1] = 1260;    // 33 V battery (needs the model)
  bat[2] = 1;       // 34 sign
  bat[3] = 5;       // 35 -> -5 °C
  bat[6] = 1;       // 38 Ah hi
  bat[7] = 0;       // 39 Ah lo -> 65.536 Ah
  bat[8] = 0;       // 40
  bat[9] = 12345;   // 41 -> 12.345 Wh
  decode_block(nullptr, 32, bat, 10, s);
  CHECK(*s.battery_mode);
  CHECK(!s.v_battery.has_value());  // no model, no scaling
  CHECK_NEAR(*s.temp_ext_c, -5.0, 1e-6);
  CHECK_NEAR(*s.ah, 65.536, 1e-4);
  CHECK_NEAR(*s.wh, 12.345, 1e-4);
  decode_block(model_by_name("RD6024"), 32, bat, 10, s);
  CHECK_NEAR(*s.v_battery, 12.60, 1e-5);
}

TEST(decode_power_is_32_bit) {
  SupplyState s;
  const uint16_t p[] = {1, 0};  // 65536 / 100 = 655.36 W
  decode_block(model_by_name("RD6024"), 12, p, 2, s);
  CHECK_NEAR(*s.p_out, 655.36, 1e-3);
}

TEST(decode_flags_identity_clock_settings) {
  SupplyState s;
  const uint16_t id[] = {60241, 0, 12345, 136};
  decode_block(nullptr, 0, id, 4, s);
  CHECK_EQ(*s.model_id, 60241);
  CHECK_EQ(*s.serial, 12345u);
  CHECK_EQ(*s.firmware_raw, 136);
  char buf[8];
  CHECK_EQ(format_firmware(136, buf, sizeof(buf)), "1.36");
  CHECK_EQ(format_firmware(205, buf, sizeof(buf)), "2.05");

  const uint16_t flags[] = {1, 2, 1, 1};  // 15..18: keypad, OCP, CC, on
  decode_block(nullptr, 15, flags, 4, s);
  CHECK(*s.keypad_lock);
  CHECK_EQ(*s.protection, Protection::ocp);
  CHECK_EQ(*s.mode, OutputMode::cc);
  CHECK(*s.output);
  const uint16_t odd[] = {7};
  decode_block(nullptr, 16, odd, 1, s);
  CHECK_EQ(*s.protection, Protection::other);
  CHECK_EQ(*s.protection_code, 7);

  const uint16_t clock[] = {2026, 12, 18, 9, 30, 5};
  decode_block(nullptr, 48, clock, 6, s);
  REQUIRE(s.clock);
  CHECK_EQ(s.clock->year, 2026);
  CHECK_EQ(s.clock->second, 5);
  const auto regs = clock_registers(*s.clock);
  CHECK_EQ(regs[1], 12);

  const uint16_t settings[] = {0, 0, 0, 1, 0, 0, 3};
  decode_block(nullptr, 66, settings, 7, s);
  REQUIRE(s.settings);
  CHECK_EQ(s.settings->buzzer, 1);
  CHECK_EQ(s.settings->backlight, 3);
}

TEST(decode_only_whole_pairs_and_leaves_the_rest) {
  SupplyState s;
  s.v_set = 1.0f;
  const uint16_t half[] = {0};  // register 13 alone: power needs 12 and 13
  decode_block(model_by_name("RD6024"), 13, half, 1, s);
  CHECK(!s.p_out.has_value());
  CHECK_NEAR(*s.v_set, 1.0, 1e-6);  // untouched
  CHECK(!s.temp_int_c.has_value());
}

TEST(decode_presets_and_calibration) {
  uint16_t regs[40] = {};
  for (int n = 0; n < 10; ++n) {
    regs[4 * n] = static_cast<uint16_t>((n + 1) * 100);
    regs[4 * n + 1] = 100;
    regs[4 * n + 2] = 6200;
    regs[4 * n + 3] = 2520;
  }
  SupplyState s;
  decode_block(model_by_name("RD6024"), 80, regs, 40, s);
  REQUIRE(s.presets[1]);
  CHECK_NEAR(s.presets[1]->v, 2.0, 1e-6);
  CHECK_NEAR(s.presets[1]->i, 1.0, 1e-6);
  CHECK_NEAR(s.presets[1]->ovp, 62.0, 1e-5);
  CHECK_NEAR(s.presets[1]->ocp, 25.2, 1e-5);
  const uint16_t cal[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  decode_block(nullptr, 55, cal, 8, s);
  REQUIRE(s.calibration);
  CHECK_EQ((*s.calibration)[7], 8);
}

TEST(unknown_model_decodes_unscaled_values_only) {
  const SupplyState s = decode(nullptr, 8, {1234, 500, 1200, 480, 0, 5760, 6500, 1, 0, 0, 1});
  CHECK(!s.v_set.has_value());
  CHECK(!s.i_set.has_value());
  CHECK(!s.p_out.has_value());
  CHECK(!s.v_in.has_value());
  CHECK(*s.keypad_lock);
  CHECK(*s.output);
}

TEST(groups) {
  const Group st = group(GroupId::status, model_by_name("RD6024"));
  CHECK_EQ(st.start, 8);
  CHECK_EQ(st.count, 11);  // 8..18
  const Group sr = group(GroupId::status, model_by_name("RD6012P"));
  CHECK_EQ(sr.count, 13);  // 8..20
  CHECK_EQ(group(GroupId::status).count, 11);
  CHECK_EQ(group(GroupId::identity).count, 4);
  CHECK_EQ(group(GroupId::temperature).start, 4);
  CHECK_EQ(group(GroupId::battery).start, 32);
  CHECK_EQ(group(GroupId::battery).count, 10);
  CHECK_EQ(group(GroupId::clock).start, 48);
  CHECK_EQ(group(GroupId::calibration).start, 55);
  CHECK_EQ(group(GroupId::calibration).count, 8);
  CHECK_EQ(group(GroupId::settings).start, 66);
  CHECK_EQ(group(GroupId::settings).count, 7);
  CHECK_EQ(group(GroupId::presets).start, 80);
  CHECK_EQ(group(GroupId::presets).count, 40);
  CHECK_EQ(group_name(GroupId::presets), "presets");
}

TEST(never_write_set) {
  for (uint16_t r = 55; r <= 62; ++r) CHECK(never_write(r));
  CHECK(never_write(256));
  CHECK(!never_write(54));
  CHECK(!never_write(63));
  CHECK(!never_write(8));
  CHECK(!never_write(18));
  CHECK(touches_never_write(50, 6));   // 50..55
  CHECK(!touches_never_write(48, 6));  // 48..53: the clock
  CHECK(touches_never_write(256, 1));
}

TEST(encode_rounds_to_nearest_and_refuses_out_of_range) {
  const Model& m = *model_by_name("RD6024");
  CHECK_EQ(*encode_voltage(m, 12.34f), 1234);
  CHECK_EQ(*encode_voltage(m, 12.345f), 1235);  // nearest, not truncated
  CHECK_EQ(*encode_voltage(m, 12.3449f), 1234);
  CHECK_EQ(*encode_current(m, 5.0f), 500);
  CHECK(!encode_voltage(m, -0.1f).has_value());
  CHECK(!encode_voltage(m, 700.0f).has_value());  // 70000 does not fit 16 bit
  CHECK(!encode_voltage(m, std::nanf("")).has_value());
  CHECK_EQ(*encode_scaled(655.35f, 100), 65535);
  CHECK(!encode_scaled(655.36f, 100).has_value());
  const Model& r = *model_by_name("RD6012P");
  CHECK(!encode_current(r, 1.0f).has_value());  // range unknown
  CHECK_EQ(*encode_current(r, 1.0f, uint16_t{0}), 10000);
  CHECK_EQ(*encode_current(r, 10.0f, uint16_t{1}), 10000);
  CHECK(!encode_current(r, 1.0f, uint16_t{2}).has_value());
}
