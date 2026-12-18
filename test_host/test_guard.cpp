// The guard: limits, power budget, STOP, Local, ownership, and the sentences it gives.
#include <cmath>

#include "guard.h"
#include "rd_models.h"
#include "testing.h"

using namespace rdc;

namespace {

Guard rd6024_guard() { return Guard(hardware_limits(*model_by_name("RD6024")), 0.01f); }

Setpoints sp(std::optional<float> v, std::optional<float> i, std::optional<bool> on = std::nullopt) {
  Setpoints s;
  s.v_set = v;
  s.i_set = i;
  s.on = on;
  return s;
}

const Setpoints kCurrent = sp(5.0f, 1.0f, false);  // what the supply holds

}  // namespace

TEST(hardware_limits_are_the_default) {
  Guard g = rd6024_guard();
  CHECK_NEAR(g.limits().v_max, 60.0, 1e-6);
  CHECK_NEAR(g.limits().i_max, 24.0, 1e-6);
  CHECK_NEAR(g.limits().p_max, 1440.0, 1e-3);
  CHECK_NEAR(g.power_cap(), 1440.0, 1e-3);
  CHECK(!g.budget_w().has_value());
  CHECK_EQ(g.owner(), Source::manual);
}

TEST(accepts_a_valid_request) {
  Guard g = rd6024_guard();
  const Decision d = g.check(Source::manual, sp(12.0f, 2.0f, true), kCurrent);
  CHECK(d.ok());
  CHECK_EQ(d.http(), 200);
  CHECK_EQ(d.text(), "");
  CHECK_NEAR(*d.setpoints.v_set, 12.0, 1e-6);
  CHECK(*d.setpoints.on);
}

TEST(voltage_above_the_limit_is_refused_with_numbers) {
  Guard g = rd6024_guard();
  REQUIRE(g.set_limits(12.0f, std::nullopt, std::nullopt, kCurrent).ok());
  const Decision d = g.check(Source::manual, sp(12.5f, std::nullopt), kCurrent);
  CHECK_EQ(d.verdict, Verdict::refused);
  CHECK_EQ(d.http(), 422);
  CHECK_EQ(d.text(), "12.5 V is above the limit of 12.0 V.");
}

TEST(current_above_the_limit_is_refused) {
  Guard g = rd6024_guard();
  const Decision d = g.check(Source::manual, sp(std::nullopt, 24.5f), kCurrent);
  CHECK_EQ(d.verdict, Verdict::refused);
  CHECK_EQ(d.text(), "24.5 A is above the limit of 24.0 A.");
}

TEST(invalid_numbers_are_refused) {
  Guard g = rd6024_guard();
  CHECK_EQ(g.check(Source::manual, sp(-1.0f, std::nullopt), kCurrent).verdict, Verdict::refused);
  const Decision d = g.check(Source::manual, sp(std::nullopt, std::nanf("")), kCurrent);
  CHECK_EQ(d.verdict, Verdict::refused);
  CHECK_EQ(d.text(), "The current setpoint must be a number of 0 A or more.");
}

TEST(power_limit_and_budget) {
  Guard g = rd6024_guard();
  REQUIRE(g.set_limits(std::nullopt, std::nullopt, 60.0f, kCurrent).ok());
  Decision d = g.check(Source::manual, sp(12.0f, 6.0f), kCurrent);
  CHECK_EQ(d.verdict, Verdict::refused);
  CHECK_EQ(d.text(), "12.0 V \xC3\x97 6.0 A = 72.0 W is above the power limit of 60.0 W.");
  CHECK(g.check(Source::manual, sp(12.0f, 5.0f), kCurrent).ok());  // exactly 60 W
  // A budget below P max takes over, and the sentence says which one.
  REQUIRE(g.set_budget(58.5f, kCurrent).ok());
  CHECK_NEAR(g.power_cap(), 58.5, 1e-6);
  d = g.check(Source::manual, sp(12.0f, 5.0f), kCurrent);
  CHECK_EQ(d.text(), "12.0 V \xC3\x97 5.0 A = 60.0 W is above the input power budget of 58.5 W.");
  // A budget above P max changes nothing.
  REQUIRE(g.set_budget(100.0f, kCurrent).ok());
  CHECK_NEAR(g.power_cap(), 60.0, 1e-6);
  REQUIRE(g.set_budget(std::nullopt, kCurrent).ok());
  CHECK(!g.budget_w().has_value());
  CHECK_EQ(g.set_budget(0.0f, kCurrent).verdict, Verdict::refused);
}

TEST(power_check_uses_the_current_setpoint_for_the_missing_one) {
  Guard g = rd6024_guard();
  g.set_limits(std::nullopt, std::nullopt, 60.0f, kCurrent);
  const Setpoints now = sp(12.0f, 4.0f, true);  // 48 W
  CHECK_EQ(g.check(Source::manual, sp(std::nullopt, 6.0f), now).verdict, Verdict::refused);
  CHECK_EQ(g.check(Source::manual, sp(20.0f, std::nullopt), now).verdict, Verdict::refused);
  CHECK(g.check(Source::manual, sp(std::nullopt, 5.0f), now).ok());
}

TEST(lowering_is_never_refused_for_power) {
  Guard g = rd6024_guard();
  // The supply holds 30 V x 4 A = 120 W (set before the budget came down to 50 W).
  const Setpoints now = sp(30.0f, 4.0f, true);
  g.set_budget(50.0f, Setpoints());  // setpoints unknown: no corrections
  CHECK(g.check(Source::manual, sp(std::nullopt, 3.0f), now).ok());   // 90 W: lower, allowed
  CHECK(g.check(Source::manual, sp(std::nullopt, std::nullopt, false), now).ok());  // off
  CHECK_EQ(g.check(Source::manual, sp(std::nullopt, 4.5f), now).verdict, Verdict::refused);
}

TEST(switching_on_checks_the_setpoints_that_will_apply) {
  Guard g = rd6024_guard();
  g.set_limits(12.0f, std::nullopt, 100.0f, Setpoints());
  // The front panel left 30 V: switching on is refused until it is lowered.
  const Setpoints now = sp(30.0f, 1.0f, false);
  const Decision d = g.check(Source::manual, sp(std::nullopt, std::nullopt, true), now);
  CHECK_EQ(d.verdict, Verdict::refused);
  CHECK_EQ(d.text(), "The voltage setpoint of 30.0 V is above the limit of 12.0 V. Lower it before switching the output on.");
  CHECK(g.check(Source::manual, sp(12.0f, std::nullopt, true), now).ok());
  // Switching on with 10 V x 11 A = 110 W > 100 W.
  CHECK_EQ(g.check(Source::manual, sp(std::nullopt, std::nullopt, true), sp(10.0f, 11.0f, false)).verdict,
           Verdict::refused);
}

TEST(unknown_setpoints_are_a_conflict_not_a_guess) {
  Guard g = rd6024_guard();
  const Decision d = g.check(Source::manual, sp(12.0f, std::nullopt), Setpoints());
  CHECK_EQ(d.verdict, Verdict::conflict);
  CHECK_EQ(d.http(), 409);
  CHECK_EQ(d.text(), "The supply's setpoints are not known yet. Wait for the supply to answer, then try again.");
  CHECK(g.check(Source::manual, sp(std::nullopt, std::nullopt, false), Setpoints()).ok());  // off needs nothing
}

TEST(stop_is_always_accepted_and_latches) {
  Guard g = rd6024_guard();
  REQUIRE(g.take_ownership(Source::charger).ok());
  g.stop();
  CHECK(g.stop_latched());
  CHECK_EQ(g.owner(), Source::manual);  // every engine stops
  Decision d = g.check(Source::manual, sp(5.0f, 1.0f, true), kCurrent);
  CHECK_EQ(d.verdict, Verdict::conflict);
  CHECK_EQ(d.text(), "STOP is active. Release STOP before changing the output.");
  CHECK(g.check(Source::manual, sp(std::nullopt, std::nullopt, false), kCurrent).ok());  // off is fine
  CHECK_EQ(g.take_ownership(Source::sequence).verdict, Verdict::conflict);
  g.stop();  // again: still fine
  g.release_stop();
  CHECK(!g.stop_latched());
  CHECK(g.check(Source::manual, sp(5.0f, 1.0f, true), kCurrent).ok());
}

TEST(local_mode_refuses_everything) {
  Guard g = rd6024_guard();
  REQUIRE(g.set_local(true).ok());
  CHECK(g.local());
  const Decision d = g.check(Source::manual, sp(5.0f, std::nullopt), kCurrent);
  CHECK_EQ(d.verdict, Verdict::conflict);
  CHECK_EQ(d.text(), "Local mode is on: the front panel is in use. Switch to Remote first.");
  CHECK_EQ(g.take_ownership(Source::remote).verdict, Verdict::conflict);
  REQUIRE(g.set_local(false).ok());
  CHECK(g.check(Source::manual, sp(5.0f, std::nullopt), kCurrent).ok());
  g.set_local(true);
  g.stop();  // STOP ends Local mode
  CHECK(!g.local());
}

TEST(local_mode_is_refused_while_an_engine_owns_the_output) {
  Guard g = rd6024_guard();
  REQUIRE(g.take_ownership(Source::charger).ok());
  const Decision d = g.set_local(true);
  CHECK_EQ(d.verdict, Verdict::conflict);
  CHECK_EQ(d.text(), "The output is controlled by the charger. Stop it before switching to Local mode: it would run unsupervised.");
  CHECK(!g.local());
}

TEST(owner_rules) {
  Guard g = rd6024_guard();
  // Manual may act while manual owns the output; others must take over first.
  CHECK(g.check(Source::manual, sp(5.0f, std::nullopt), kCurrent).ok());
  Decision d = g.check(Source::remote, sp(5.0f, std::nullopt), kCurrent);
  CHECK_EQ(d.verdict, Verdict::conflict);
  CHECK_EQ(d.text(), "The output is under manual control. Take over first.");
  REQUIRE(g.take_ownership(Source::sequence).ok());
  CHECK(g.check(Source::sequence, sp(5.0f, std::nullopt), kCurrent).ok());
  d = g.check(Source::manual, sp(5.0f, std::nullopt), kCurrent);
  CHECK_EQ(d.verdict, Verdict::conflict);
  CHECK_EQ(d.text(), "The output is controlled by a sequence. Stop it first.");
  d = g.take_ownership(Source::charger);
  CHECK_EQ(d.text(), "The output is controlled by a sequence. Stop it first.");
  g.release_ownership(Source::charger);  // not the owner: nothing changes
  CHECK_EQ(g.owner(), Source::sequence);
  g.release_ownership(Source::sequence);
  CHECK_EQ(g.owner(), Source::manual);
}

TEST(lowering_limits_lowers_the_setpoints_above_them) {
  Guard g = rd6024_guard();
  const Setpoints now = sp(24.0f, 10.0f, true);
  Decision d = g.set_limits(12.0f, 8.0f, std::nullopt, now);
  REQUIRE(d.ok());
  CHECK_NEAR(*d.setpoints.v_set, 12.0, 1e-6);
  CHECK_NEAR(*d.setpoints.i_set, 8.0, 1e-6);
  CHECK(!d.setpoints.on.has_value());
  // Power: 12 V x 8 A = 96 W > 50 W, so the current goes down to 4.16 A (rounded down to 10 mA).
  d = g.set_limits(std::nullopt, std::nullopt, 50.0f, sp(12.0f, 8.0f, true));
  REQUIRE(d.ok());
  CHECK(!d.setpoints.v_set.has_value());  // the voltage keeps priority
  CHECK_NEAR(*d.setpoints.i_set, 4.16, 1e-4);
  CHECK(12.0f * *d.setpoints.i_set <= 50.0f);
  // Exact fit: 12 V x 5 A at a 60 W budget stays 5.00 A, not 4.99 A.
  Guard fresh = rd6024_guard();
  d = fresh.set_budget(60.0f, sp(12.0f, 6.0f, true));
  CHECK_NEAR(*d.setpoints.i_set, 5.0, 1e-4);
  // Nothing to lower.
  d = g.set_limits(std::nullopt, std::nullopt, 50.0f, sp(5.0f, 1.0f, true));
  CHECK(!d.setpoints.v_set.has_value());
  CHECK(!d.setpoints.i_set.has_value());
}

TEST(limits_above_the_hardware_are_refused) {
  Guard g = rd6024_guard();
  Decision d = g.set_limits(65.0f, std::nullopt, std::nullopt, kCurrent);
  CHECK_EQ(d.verdict, Verdict::refused);
  CHECK_EQ(d.text(), "65.0 V is above the supply's rating of 60.0 V.");
  CHECK_NEAR(g.limits().v_max, 60.0, 1e-6);  // unchanged
  d = g.set_limits(std::nullopt, 0.0f, std::nullopt, kCurrent);
  CHECK_EQ(d.text(), "The current limit must be a number above 0 A.");
}

TEST(a_new_model_clamps_the_limits) {
  Guard g = rd6024_guard();
  g.set_limits(50.0f, 20.0f, 1000.0f, kCurrent);
  g.set_hardware(hardware_limits(*model_by_name("RD6006")), 0.001f);
  CHECK_NEAR(g.limits().v_max, 50.0, 1e-6);
  CHECK_NEAR(g.limits().i_max, 6.0, 1e-6);
  CHECK_NEAR(g.limits().p_max, 360.0, 1e-3);
  CHECK_NEAR(*g.user_limits().i_max, 20.0, 1e-6);  // kept: back on the RD6024 it applies again
  g.set_hardware(hardware_limits(*model_by_name("RD6024")), 0.01f);
  CHECK_NEAR(g.limits().i_max, 20.0, 1e-6);
}

TEST(before_the_model_is_known) {
  Guard g;
  CHECK(!g.hardware_known());
  const Decision d = g.check(Source::manual, sp(5.0f, 1.0f, true), kCurrent);
  CHECK_EQ(d.verdict, Verdict::conflict);
  CHECK_EQ(d.text(), "The supply's model is not known yet. Wait for the supply to answer, then try again.");
  CHECK(g.check(Source::manual, sp(std::nullopt, std::nullopt, false), kCurrent).ok());
  CHECK_EQ(g.set_limits(12.0f, std::nullopt, std::nullopt, kCurrent).verdict, Verdict::conflict);
  // Saved user limits are restored at boot and apply once the model is known.
  UserLimits saved;
  saved.v_max = 12.0f;
  saved.i_max = -1.0f;  // invalid: dropped
  g.restore_user_limits(saved);
  CHECK_NEAR(g.limits().v_max, 0.0, 1e-6);
  g.set_hardware(hardware_limits(*model_by_name("RD6024")), 0.01f);
  CHECK_NEAR(g.limits().v_max, 12.0, 1e-6);
  CHECK_NEAR(g.limits().i_max, 24.0, 1e-6);
  CHECK(!g.user_limits().i_max.has_value());
}

TEST(number_format) {
  char buf[32];
  format_number(12.0f, buf, sizeof(buf));
  CHECK_EQ(buf, "12.0");
  format_number(12.5f, buf, sizeof(buf));
  CHECK_EQ(buf, "12.5");
  format_number(0.125f, buf, sizeof(buf));
  CHECK_EQ(buf, "0.125");
  format_number(57.6f, buf, sizeof(buf));
  CHECK_EQ(buf, "57.6");
  format_number(-3.25f, buf, sizeof(buf));
  CHECK_EQ(buf, "-3.25");
  format_number(1440.0f, buf, sizeof(buf));
  CHECK_EQ(buf, "1440.0");
  format_number(0.0004f, buf, sizeof(buf));
  CHECK_EQ(buf, "0.0");
  char tiny[4];
  CHECK_EQ(format_number(1234.5f, tiny, sizeof(tiny)), 3u);  // cut, always terminated
  CHECK_EQ(tiny, "123");
}

TEST(names) {
  CHECK_EQ(source_name(Source::charger), "charger");
  CHECK_EQ(source_name(Source::remote), "remote");
  CHECK_EQ(http_status(Verdict::conflict), 409);
  CHECK_EQ(http_status(Verdict::refused), 422);
}

// A limit between two register steps is rounded down to a step, so no setpoint above it can be
// encoded (review finding: 12.006 V on a 10 mV supply encoded to 12.01 V and was rewritten forever).
TEST(limits_are_rounded_down_to_the_register_step) {
  Guard g(hardware_limits(*model_by_name("RD6024")), 0.01f, 0.01f);
  CHECK(g.set_limits(12.006f, 5.007f, std::nullopt, kCurrent).ok());
  CHECK(std::fabs(g.limits().v_max - 12.00f) < 1e-5f);
  CHECK(std::fabs(g.limits().i_max - 5.00f) < 1e-5f);
  const Decision d = g.check(Source::manual, sp(12.006f, std::nullopt), kCurrent);
  CHECK(!d.ok());
  CHECK_EQ(d.http(), 422);
  // A limit that is already on a step stays exactly there.
  CHECK(g.set_limits(12.0f, std::nullopt, std::nullopt, kCurrent).ok());
  CHECK(std::fabs(g.limits().v_max - 12.0f) < 1e-5f);
  CHECK(g.check(Source::manual, sp(12.0f, std::nullopt), kCurrent).ok());
}
