// The simulator at frame level: the same behaviour as tools/rd_sim.py.
#include <optional>

#include "modbus_rtu.h"
#include "rd_models.h"
#include "sim_rd60xx.h"
#include "testing.h"

using namespace rdc;
using namespace rdc::modbus;

namespace {

const Model& rd6024() { return *model_by_name("RD6024"); }

std::optional<Frame> send(SimRd60xx& sim, const Frame& req, int64_t now_ms = 0) {
  return sim.handle(req.data(), req.size(), now_ms);
}

// Reads registers through frames, as a master would. Returns false on anything but ok.
bool read(SimRd60xx& sim, uint16_t start, uint16_t count, uint16_t* out, int64_t now_ms = 0) {
  const Frame req = build_read(1, start, count);
  const std::optional<Frame> ans = send(sim, req, now_ms);
  if (!ans) return false;
  ResponseParser p;
  p.begin(req);
  p.feed(ans->data(), ans->size());
  if (p.result() != Result::ok) return false;
  for (uint16_t k = 0; k < count; ++k) out[k] = p.register_at(k);
  return true;
}

uint8_t exception_of(const std::optional<Frame>& ans) {
  if (!ans || ans->size() != 5 || !((*ans)[1] & 0x80)) return 0;
  return (*ans)[2];
}

}  // namespace

TEST(initial_registers_like_rd_sim) {
  SimRd60xx sim(rd6024());
  uint16_t id[4];
  REQUIRE(read(sim, 0, 4, id));
  CHECK_EQ(id[0], 60241);
  CHECK_EQ(id[2], 12345);
  CHECK_EQ(id[3], 136);
  CHECK_EQ(sim.reg(8), 500);    // 5 V
  CHECK_EQ(sim.reg(9), 100);    // 1 A
  CHECK_EQ(sim.reg(14), 6500);  // 65 V in
  CHECK_EQ(sim.reg(5), 25);
  CHECK_EQ(sim.reg(35), 22);
  CHECK_EQ(sim.reg(48), 2026);
  CHECK_EQ(sim.reg(69), 1);     // buzzer
  CHECK_EQ(sim.reg(72), 3);     // backlight
  // Presets: M1 = 2 V, 1 A, OVP 62 V, OCP 25.2 A (values printed by rd_sim).
  CHECK_EQ(sim.reg(84), 200);
  CHECK_EQ(sim.reg(85), 100);
  CHECK_EQ(sim.reg(86), 6200);
  CHECK_EQ(sim.reg(87), 2520);
  SimRd60xx p(*model_by_name("RD6012P"));
  CHECK_EQ(p.reg(0), 60125);
  CHECK_EQ(p.reg(8), 5000);
  CHECK_EQ(p.reg(9), 1000);
  CHECK_EQ(p.reg(83), 12600);
}

TEST(cv_and_cc_with_the_resistive_load) {
  SimRd60xx sim(rd6024());
  CHECK(send(sim, build_write_single(1, 18, 1)).has_value());  // output on
  uint16_t st[11];
  REQUIRE(read(sim, 8, 11, st));
  SupplyState s;
  decode_block(&rd6024(), 8, st, 11, s);
  CHECK_EQ(*s.mode, OutputMode::cv);
  CHECK_NEAR(*s.v_out, 5.0, 1e-5);
  CHECK_NEAR(*s.i_out, 0.5, 1e-5);  // 5 V into 10 ohm
  CHECK_NEAR(*s.p_out, 2.5, 1e-5);
  CHECK(*s.keypad_lock);
  CHECK(*s.output);
  send(sim, build_write_single(1, 9, 20));  // 0.2 A: current limited
  REQUIRE(read(sim, 8, 11, st));
  decode_block(&rd6024(), 8, st, 11, s);
  CHECK_EQ(*s.mode, OutputMode::cc);
  CHECK_NEAR(*s.v_out, 2.0, 1e-5);
  CHECK_NEAR(*s.i_out, 0.2, 1e-5);
  send(sim, build_write_single(1, 18, 0));  // off: 0 V, 0 A, CV
  REQUIRE(read(sim, 8, 11, st));
  decode_block(&rd6024(), 8, st, 11, s);
  CHECK_NEAR(*s.v_out, 0.0, 1e-6);
  CHECK_NEAR(*s.i_out, 0.0, 1e-6);
  CHECK(!*s.output);
}

TEST(pluggable_load) {
  struct Fixed : LoadModel {
    OperatingPoint solve(float v_set, float, int64_t) override {
      OperatingPoint p;
      p.v = v_set;
      p.i = 3.0f;
      return p;
    }
  } fixed;
  SimRd60xx sim(rd6024());
  sim.set_load(&fixed);
  send(sim, build_write_single(1, 18, 1));
  CHECK_EQ(sim.reg(11), 300);
  sim.set_load(nullptr);
  sim.internal_load().set_ohms(5.0f);
  sim.update(0);
  CHECK_EQ(sim.reg(11), 100);  // 5 V / 5 ohm
}

TEST(keypad_lock_follows_access_for_2_s) {
  SimRd60xx sim(rd6024());
  sim.update(0);
  CHECK_EQ(sim.reg(15), 0);  // never accessed
  uint16_t v;
  REQUIRE(read(sim, 15, 1, &v, 1000));
  CHECK_EQ(v, 1);
  sim.update(2999);
  CHECK_EQ(sim.reg(15), 1);
  sim.update(3000);
  CHECK_EQ(sim.reg(15), 0);  // released 2 s after the last access
}

TEST(preset_recall_copies_mn_to_setpoints_and_m0) {
  SimRd60xx sim(rd6024());
  CHECK(send(sim, build_write_single(1, 19, 3)).has_value());
  CHECK_EQ(sim.reg(8), 400);  // M3: 4 V
  CHECK_EQ(sim.reg(9), 100);
  CHECK_EQ(sim.reg(80), 400);
  CHECK_EQ(sim.reg(81), 100);
  CHECK_EQ(sim.reg(82), 6200);
  CHECK_EQ(sim.reg(83), 2520);
  CHECK_EQ(sim.reg(19), 3);
}

TEST(refuses_calibration_and_system_writes) {
  SimRd60xx sim(rd6024());
  CHECK_EQ(exception_of(send(sim, build_write_single(1, 56, 1))), 4);
  CHECK_EQ(exception_of(send(sim, build_write_single(1, 256, 1))), 4);
  const uint16_t v[] = {1, 2, 3};
  CHECK_EQ(exception_of(send(sim, build_write_multiple(1, 54, v, 3))), 4);
  CHECK_EQ(sim.reg(56), 0);
  CHECK_EQ(sim.reg(54), 0);  // nothing of the refused block was written
  CHECK_EQ(sim.refused_writes(), 3u);
  CHECK_EQ(*sim.last_refused_register(), 54);
  CHECK_EQ(sim.accepted_writes(), 0u);
}

TEST(write_multiple_and_its_refusal_flag) {
  SimRd60xx sim(rd6024());
  const uint16_t v[] = {1200, 250};
  const Frame req = build_write_multiple(1, 8, v, 2);
  std::optional<Frame> ans = send(sim, req);
  REQUIRE(ans.has_value());
  CHECK_EQ(ans->size(), 8u);
  CHECK(crc_ok(ans->data(), ans->size()));
  CHECK_EQ(sim.reg(8), 1200);
  CHECK_EQ(sim.reg(9), 250);
  sim.refuse_write_multiple = true;
  CHECK_EQ(exception_of(send(sim, req)), 1);
}

TEST(no_answer_for_wrong_address_or_bad_crc) {
  SimRd60xx sim(rd6024());
  CHECK(!send(sim, build_read(7, 0, 4)).has_value());
  Frame bad = build_read(1, 0, 4);
  bad.bytes[7] ^= 0xFF;
  CHECK(!send(sim, bad).has_value());
  CHECK_EQ(sim.answered(), 0u);
}

TEST(bad_reads_get_exception_2_unknown_functions_1) {
  SimRd60xx sim(rd6024());
  CHECK_EQ(exception_of(send(sim, build_read(1, 290, 20))), 2);  // past the end
  Frame f;
  f.push(1);
  f.push(0x05);  // write coil: not supported
  f.push_u16(0);
  f.push_u16(0xFF00);
  f.append_crc();
  CHECK_EQ(exception_of(send(sim, f)), 1);
}

TEST(range_model_currents_follow_register_20) {
  SimRd60xx sim(*model_by_name("RD6012P"));
  sim.set_reg(20, 0);
  sim.set_reg(9, 10000);  // 1 A in the 6 A range
  sim.set_reg(18, 1);
  sim.internal_load().set_ohms(1.0f);  // 5 V / 1 ohm = 5 A > 1 A: CC
  sim.update(0);
  CHECK_EQ(sim.reg(17), 1);
  CHECK_EQ(sim.reg(11), 10000);  // 1 A at /10000
  CHECK_EQ(sim.reg(10), 1000);   // 1 V at /1000
}

TEST(the_clock_runs_from_what_it_was_set_to) {
  SimRd60xx sim(*model_by_name("RD6024"));
  sim.update(1000);
  CHECK_EQ(sim.reg(reg::kYear), 2026);
  const uint16_t eve[6] = {2027, 12, 31, 23, 59, 58};
  for (uint16_t k = 0; k < 6; ++k) sim.set_reg(static_cast<uint16_t>(reg::kYear + k), eve[k]);
  sim.update(4500);
  CHECK_EQ(sim.reg(reg::kYear), 2028);
  CHECK_EQ(sim.reg(reg::kYear + 1), 1);
  CHECK_EQ(sim.reg(reg::kYear + 2), 1);
  CHECK_EQ(sim.reg(reg::kYear + 3), 0);
  CHECK_EQ(sim.reg(reg::kYear + 5), 1);
}
