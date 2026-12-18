// Pending setpoints: checks must see accepted writes that a status read has not shown yet.
#include "guard.h"
#include "pending.h"
#include "rd_models.h"
#include "testing.h"

using namespace rdc;

namespace {

Setpoints sp(std::optional<float> v, std::optional<float> i, std::optional<bool> on = std::nullopt) {
  Setpoints s;
  s.v_set = v;
  s.i_set = i;
  s.on = on;
  return s;
}

Guard guard_with_100w() {
  Guard g(hardware_limits(*model_by_name("RD6024")), 0.01f);
  CHECK(g.set_limits(std::nullopt, std::nullopt, 100.0f, sp(1.0f, 1.0f, true)).ok());
  return g;
}

const Setpoints kRead = sp(1.0f, 1.0f, true);  // what the last status read showed

}  // namespace

TEST(two_requests_between_reads_cannot_pass_a_limit_together) {
  Guard g = guard_with_100w();
  PendingSetpoints pending;

  const Decision first = g.check(Source::manual, sp(30.0f, std::nullopt), pending.effective(kRead));
  CHECK(first.ok());  // 30 V x 1 A = 30 W
  pending.accept(first.setpoints);

  const Decision second = g.check(Source::manual, sp(std::nullopt, 10.0f), pending.effective(kRead));
  CHECK(!second.ok());  // 30 V x 10 A = 300 W
  CHECK_EQ(second.http(), 422);

  // Checked against the read values alone, the second request would have passed: the bug.
  CHECK(g.check(Source::manual, sp(std::nullopt, 10.0f), kRead).ok());
}

TEST(a_status_read_confirms_what_it_shows) {
  PendingSetpoints pending;
  pending.accept(sp(12.0f, 2.0f, true));
  CHECK(!pending.on_status(sp(12.004f, 1.0f, true), 0.006f, 0.006f, 3));  // V and on confirmed
  const Setpoints e = pending.effective(sp(12.004f, 1.0f, true));
  CHECK(e.i_set.has_value());
  CHECK(*e.i_set == 2.0f);  // I still pending
  CHECK(!pending.on_status(sp(12.0f, 2.0f, true), 0.006f, 0.006f, 3));
  CHECK(pending.empty());
}

TEST(a_write_that_never_shows_is_given_up) {
  PendingSetpoints pending;
  pending.accept(sp(12.0f, std::nullopt));
  CHECK(!pending.on_status(sp(5.0f, 1.0f), 0.006f, 0.006f, 3));
  CHECK(!pending.on_status(sp(5.0f, 1.0f), 0.006f, 0.006f, 3));
  CHECK(pending.on_status(sp(5.0f, 1.0f), 0.006f, 0.006f, 3));  // given up: check the limits
  CHECK(pending.empty());
  CHECK(*pending.effective(sp(5.0f, 1.0f)).v_set == 5.0f);
}

TEST(a_later_request_replaces_an_earlier_pending_value) {
  PendingSetpoints pending;
  pending.accept(sp(12.0f, std::nullopt));
  pending.accept(sp(9.0f, std::nullopt));
  CHECK(*pending.effective(kRead).v_set == 9.0f);
  pending.clear();
  CHECK(pending.empty());
  CHECK(*pending.effective(kRead).v_set == 1.0f);
}

// Review finding: with slow answers and a backlog, the overlay expired after 3 reads while its
// writes were still queued. Nothing expires while writes are outstanding.
TEST(nothing_expires_while_writes_are_outstanding) {
  PendingSetpoints pending;
  pending.accept(sp(std::nullopt, 1.0f));
  for (int k = 0; k < 10; ++k) {
    CHECK(!pending.on_status(sp(30.0f, 3.0f), 0.006f, 0.006f, 3, true));
  }
  CHECK(*pending.effective(sp(30.0f, 3.0f)).i_set == 1.0f);  // still pending
  // Once every write went out, the count starts: three reads without it, then it is given up.
  CHECK(!pending.on_status(sp(30.0f, 3.0f), 0.006f, 0.006f, 3, false));
  CHECK(!pending.on_status(sp(30.0f, 3.0f), 0.006f, 0.006f, 3, false));
  CHECK(pending.on_status(sp(30.0f, 3.0f), 0.006f, 0.006f, 3, false));
}
