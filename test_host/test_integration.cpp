// The core pieces together, as the firmware's psu task will use them: the scheduler picks the
// transaction, the master runs it over SimTransport against the simulator, the answers are
// decoded into the state, and the guard checks every setpoint before it is queued.
#include "guard.h"
#include "modbus_master.h"
#include "poll_scheduler.h"
#include "rd_models.h"
#include "sim_rd60xx.h"
#include "testing.h"
#include "transport.h"

using namespace rdc;
using modbus::Result;

namespace {

struct Psu {
  SimRd60xx sim{*model_by_name("RD6024")};
  ManualClock clock;
  SimTransport transport{sim, clock, 40000, 115200};
  ModbusMaster master{transport, clock};
  PollScheduler sched;
  SupplyState state;
  const Model* model = nullptr;
  Guard guard;  // the model is not known yet
  int transactions = 0;

  Reply run(const PollTx& tx) {
    if (tx.kind == PollKind::read) return master.read_holding(tx.start, tx.count);
    if (tx.single()) return master.write_single(tx.start, tx.values[0]);
    return master.write_multiple(tx.start, tx.values.data(), tx.count);
  }

  // Runs the psu loop for `ms` milliseconds of simulated time.
  void loop_for(int64_t ms) {
    const int64_t until = clock.now_ms() + ms;
    while (clock.now_ms() < until) {
      const int64_t now = clock.now_ms();
      const PollTx tx = sched.next(now);
      if (tx.none()) {
        int64_t due = sched.next_due_ms(now);
        if (due > until) due = until;
        clock.sleep_us((due > now ? due - now : 1) * 1000);
        continue;
      }
      const Reply r = run(tx);
      ++transactions;
      if (tx.kind == PollKind::read && r.ok()) {
        decode_block(model, tx.start, r.regs.data(), r.count, state);
        if (tx.group == GroupId::identity && state.model_id) {
          model = model_for_id(*state.model_id);
          sched.set_model(model);
          if (model) guard.set_hardware(hardware_limits(*model), 1.0f / static_cast<float>(model->i_div));
        }
      }
      sched.on_result(tx, r.result, clock.now_ms());
    }
  }

  Setpoints current() const {
    Setpoints s;
    s.v_set = state.v_set;
    s.i_set = state.i_set;
    s.on = state.output;
    return s;
  }

  // What the API handler of POST /api/output will do.
  Decision apply(Source src, const Setpoints& req) {
    Decision d = guard.check(src, req, current());
    if (!d.ok()) return d;
    if (d.setpoints.v_set && d.setpoints.i_set) {
      const uint16_t vi[] = {*encode_voltage(*model, *d.setpoints.v_set),
                             *encode_current(*model, *d.setpoints.i_set, state.current_range)};
      sched.queue_write(reg::kVSet, vi, 2);
    } else if (d.setpoints.v_set) {
      sched.queue_write(reg::kVSet, *encode_voltage(*model, *d.setpoints.v_set));
    } else if (d.setpoints.i_set) {
      sched.queue_write(reg::kISet, *encode_current(*model, *d.setpoints.i_set, state.current_range));
    }
    if (d.setpoints.on) sched.queue_write(reg::kOutput, *d.setpoints.on ? 1 : 0);
    return d;
  }
};

}  // namespace

TEST(finds_the_model_and_polls_at_5_hz) {
  Psu p;
  p.loop_for(2000);
  REQUIRE(p.model != nullptr);
  CHECK_EQ(p.model->name, "RD6024");
  CHECK_EQ(p.sched.link(p.clock.now_ms()), LinkState::ok);
  REQUIRE(p.state.v_set && p.state.v_in && p.state.temp_int_c && p.state.clock && p.state.presets[9]);
  CHECK_NEAR(*p.state.v_set, 5.0, 1e-5);
  CHECK_NEAR(*p.state.v_in, 65.0, 1e-4);
  CHECK(*p.state.keypad_lock);  // the supply is locked while we talk
  CHECK_NEAR(p.guard.limits().i_max, 24.0, 1e-6);
  const int before = p.transactions;
  p.loop_for(10000);
  // 50 status reads plus one slow group per cycle: about 100 transactions in 10 s.
  CHECK(p.transactions - before >= 95 && p.transactions - before <= 105);
  CHECK_EQ(p.master.stats().count(Result::timeout), 0u);
  CHECK(*p.master.stats().latency_ms_median() > 40.0f);
}

TEST(setpoints_through_the_guard_reach_the_supply) {
  Psu p;
  p.loop_for(1000);
  Setpoints req;
  req.v_set = 12.0f;
  req.i_set = 2.0f;
  req.on = true;
  REQUIRE(p.apply(Source::manual, req).ok());
  p.loop_for(1000);
  CHECK_EQ(p.sim.reg(8), 1200);
  CHECK_EQ(p.sim.reg(9), 200);
  CHECK(*p.state.output);
  CHECK_NEAR(*p.state.v_out, 12.0, 1e-4);
  CHECK_NEAR(*p.state.i_out, 1.2, 1e-4);  // 12 V into 10 ohm
  CHECK_EQ(*p.state.mode, OutputMode::cv);

  // A refused request changes nothing on the supply.
  p.guard.set_limits(std::nullopt, std::nullopt, 20.0f, p.current());
  Setpoints big;
  big.i_set = 5.0f;
  const Decision d = p.apply(Source::manual, big);
  CHECK_EQ(d.verdict, Verdict::refused);
  CHECK_EQ(d.text(), "12.0 V \xC3\x97 5.0 A = 60.0 W is above the power limit of 20.0 W.");
  p.loop_for(500);
  CHECK_EQ(p.sim.reg(9), 200);
}

TEST(stop_switches_off_and_local_mode_unlocks_the_keypad) {
  Psu p;
  p.loop_for(1000);
  Setpoints on;
  on.on = true;
  REQUIRE(p.apply(Source::manual, on).ok());
  p.loop_for(500);
  CHECK_EQ(p.sim.reg(18), 1);

  p.guard.stop();
  p.sched.request_stop();
  p.loop_for(300);
  CHECK_EQ(p.sim.reg(18), 0);
  CHECK(!*p.state.output);
  CHECK_EQ(p.apply(Source::manual, on).verdict, Verdict::conflict);  // latched
  p.guard.release_stop();

  REQUIRE(p.guard.set_local(true).ok());
  p.sched.set_local(true, p.clock.now_ms());
  const size_t answered = p.sim.answered();
  p.loop_for(3000);
  CHECK_EQ(p.sim.answered(), answered);  // no traffic at all
  p.sim.update(p.clock.now_ms());
  CHECK_EQ(p.sim.reg(15), 0);  // the front panel is free
  CHECK_EQ(p.sched.link(p.clock.now_ms()), LinkState::local);

  p.sim.set_reg(8, 2400);  // someone turns the knob to 24 V
  p.guard.set_local(false);
  p.sched.set_local(false, p.clock.now_ms());
  p.loop_for(500);
  CHECK_NEAR(*p.state.v_set, 24.0, 1e-4);  // read fresh after Remote
}

TEST(a_supply_that_does_not_answer) {
  Psu p;
  p.transport.drop_next(1000000);
  p.loop_for(10000);
  CHECK_EQ(p.sched.link(p.clock.now_ms()), LinkState::none);
  CHECK(p.model == nullptr);
  CHECK(!p.state.v_set.has_value());  // nothing invented
  CHECK_EQ(p.sched.backoff(), 3);
  CHECK(p.master.stats().count(Result::timeout) >= 5u);
  CHECK_EQ(p.master.stats().count(Result::ok), 0u);
}
