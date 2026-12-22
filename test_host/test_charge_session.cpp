// A charge session (charge_session.h) through the same loop the firmware's psu task runs:
// scheduler (battery fast mode) -> Modbus master -> simulated RD6024 with a battery model ->
// state cache -> ChargeSession::poll -> charger -> guard (Source::charger) -> write queue, with the
// end of the session read back. Plus unit tests on a fake port.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "bench_config.h"
#include "battery_model.h"
#include "charge_link.h"
#include "charge_session.h"
#include "charger.h"
#include "guard.h"
#include "modbus_master.h"
#include "pending.h"
#include "poll_scheduler.h"
#include "rd_models.h"
#include "sim_rd60xx.h"
#include "testing.h"
#include "transport.h"

using namespace rdc;
using modbus::Result;

namespace {

const Model& rd6024() { return *model_by_name("RD6024"); }

struct Ev {
  EventLevel level;
  std::string name, text;
};

// The firmware's psu task in miniature (src/app/psu_service.cpp), and its ChargePort.
struct Station : ChargePort {
  SimRd60xx sim{rd6024()};
  ManualClock clock;
  SimTransport transport{sim, clock, rdtest::wide_bench() ? 95000 : 40000, 115200};
  ModbusMaster master{transport, clock};
  PollScheduler sched{rdtest::bench_config()};
  SupplyState state;
  const Model* model = nullptr;
  Guard guard;
  PendingSetpoints pending;
  std::unique_ptr<BatteryModel> battery;
  std::optional<int64_t> status_ms, battery_ms;
  bool wrote_since_read = false;
  bool front_panel = false;
  bool dead = false;  // the supply stopped answering

  ChargeSession session;
  int64_t unix_now = 0;  // the wall clock (0 = not set)
  std::vector<Ev> events;
  std::vector<SessionSummary> sessions;
  std::vector<ChargePhase> saves;  // the phase of every NVS save
  int erases = 0;
  int stop_writes = 0;
  std::vector<float> ovp_written;
  std::vector<int64_t> battery_reads;
  int64_t first_on_write_ms = -1;
  int64_t first_save_ms = -1;
  bool model_hidden = false;  // pretend the model is not known (protection restore)
  bool m0_unknown = false;    // pretend M0 was not read before the start
  int latched_stops = 0;
  int64_t last_save_ms = 0;
  int64_t commit_delay_ms = 0;  // the NVS worker's delay
  bool commit_fails = false;

  Station(const Profile& p, uint16_t cells, float capacity, float soc) {
    BatteryModelParams mp = BatteryModelParams::for_profile(p, cells, capacity, soc);
    battery = std::make_unique<BatteryModel>(mp);
    sim.set_load(battery.get());
    sim.set_reg(reg::kOutput, 0);
    // M0 OVP/OCP before any session.
    sim.set_reg(reg::kPresetsFirst + 2, 3000);  // 30 V
    sim.set_reg(reg::kPresetsFirst + 3, 500);   // 5 A
  }

  // ---- ChargePort
  Setpoints current() override {
    Setpoints s;
    s.v_set = state.v_set;
    s.i_set = state.i_set;
    s.on = state.output;
    return pending.effective(s);
  }
  float v_step() override { return 0.01f; }
  float i_step() override { return 0.01f; }
  bool writes_outstanding() override {
    return sched.pending_writes() > 0 || sched.write_in_flight() || !pending.empty();
  }
  int set_setpoints(const Setpoints& sp, char* why, size_t len) override {
    const Decision d = guard.check(Source::charger, sp, current());
    if (!d.ok()) {
      std::snprintf(why, len, "%s", d.text());
      return d.http();
    }
    if (sp.v_set && sp.i_set) {
      const uint16_t vi[] = {*encode_voltage(*model, *sp.v_set), *encode_current(*model, *sp.i_set)};
      sched.queue_write(reg::kVSet, vi, 2);
    } else if (sp.v_set) {
      sched.queue_write(reg::kVSet, *encode_voltage(*model, *sp.v_set));
    } else if (sp.i_set) {
      sched.queue_write(reg::kISet, *encode_current(*model, *sp.i_set));
    }
    if (sp.on) sched.queue_write(reg::kOutput, *sp.on ? 1 : 0);
    pending.accept(sp);
    return 200;
  }
  int set_protection(std::optional<float> ovp, std::optional<float> ocp, const Setpoints& against, char* why,
                     size_t len) override {
    if ((ovp && against.v_set && *ovp < *against.v_set) || (ocp && against.i_set && *ocp < *against.i_set)) {
      std::snprintf(why, len, "below the setpoint");
      return 422;
    }
    if (ovp) {
      ovp_written.push_back(*ovp);
      sched.queue_write(reg::kPresetsFirst + 2, *encode_voltage(*model, *ovp));
    }
    if (ocp) sched.queue_write(reg::kPresetsFirst + 3, *encode_current(*model, *ocp));
    return 200;
  }
  bool model_known() override { return model != nullptr && !model_hidden; }
  float ovp_ceiling() override { return rdc::ovp_ceiling(*model); }
  float ocp_ceiling() override { return rdc::ocp_ceiling(*model); }
  void stop_write() override {
    ++stop_writes;
    sched.request_stop();
    pending.clear();
    Setpoints off;
    off.on = false;
    pending.accept(off);
  }
  bool stop_write_pending() override { return sched.stop_pending(); }
  void latch_stop() override {
    ++latched_stops;
    guard.stop();
    sched.request_stop();
  }
  void release_output() override { guard.release_ownership(Source::charger); }
  void battery_fast(bool on) override { sched.set_battery_fast(on, clock.now_ms()); }
  void event(EventLevel level, const char* name, const char* text) override { events.push_back({level, name, text}); }
  void save(const SessionState& st, const SessionMeta&) override {
    if (first_save_ms < 0) first_save_ms = clock.now_ms();
    last_save_ms = clock.now_ms();
    saves.push_back(st.phase);
  }
  bool save_committed() override { return !commit_fails && clock.now_ms() >= last_save_ms + commit_delay_ms; }
  void erase() override { ++erases; }
  void history(const char*, const SessionSummary& s) override { sessions.push_back(s); }
  int64_t unix_ms() override { return unix_now; }

  // ---- the loop
  Reply run(const PollTx& tx) {
    if (dead) {
      Reply r;
      r.result = Result::timeout;
      clock.sleep_us(500000);
      return r;
    }
    if (tx.kind == PollKind::read) return master.read_holding(tx.start, tx.count);
    if (tx.single()) return master.write_single(tx.start, tx.values[0]);
    return master.write_multiple(tx.start, tx.values.data(), tx.count);
  }

  LinkSnapshot snapshot() {
    LinkSnapshot s;
    s.state = &state;
    s.now_ms = clock.now_ms();
    s.link = sched.link(s.now_ms);
    s.status_read_ms = status_ms;
    s.battery_read_ms = battery_ms;
    s.front_panel_change = front_panel;
    return s;
  }

  void poll(bool status_read) {
    session.poll(*this, snapshot(), guard.owner() == Source::charger, status_read);
    front_panel = false;  // the session keeps it until its next tick
  }

  void loop_for(int64_t ms) {
    const int64_t until = clock.now_ms() + ms;
    while (clock.now_ms() < until) {
      poll(false);
      const int64_t now = clock.now_ms();
      const PollTx tx = sched.next(now);
      if (tx.none()) {
        int64_t due = sched.next_due_ms(now);
        if (due > until) due = until;
        clock.sleep_us((due > now ? due - now : 1) * 1000);
        continue;
      }
      if (tx.kind == PollKind::write && tx.start <= reg::kOutput && tx.start + tx.count > reg::kOutput &&
          tx.values[reg::kOutput - tx.start] != 0 && first_on_write_ms < 0)
        first_on_write_ms = now;
      const Reply r = run(tx);
      if ((tx.kind == PollKind::write || tx.kind == PollKind::stop) && tx.start <= reg::kPreset &&
          tx.start + tx.count > reg::kVSet)
        wrote_since_read = true;
      bool status_read = false;
      if (tx.kind == PollKind::read && r.ok()) {
        const SupplyState prev = state;
        decode_block(model, tx.start, r.regs.data(), r.count, state);
        if (tx.group == GroupId::identity && state.model_id && model == nullptr) {
          model = model_for_id(*state.model_id);
          sched.set_model(model);
          if (model) guard.set_hardware(hardware_limits(*model), 0.01f, 0.01f);
        }
        if (tx.covers(group(GroupId::battery))) {
          battery_ms = now;
          if (session.running()) battery_reads.push_back(now);
        }
        if (tx.group == GroupId::status) {
          status_ms = now;
          status_read = true;
          if (!wrote_since_read) {
            const FrontPanel f = detect_front_panel(prev, state);
            if (f.kind != PanelChange::none &&
                (guard.owner() == Source::manual || front_panel_counts_for_engine(f.kind)))
              front_panel = true;
          }
          wrote_since_read = false;
          Setpoints read;
          read.v_set = state.v_set;
          read.i_set = state.i_set;
          read.on = state.output;
          pending.on_status(read, 0.006f, 0.006f, 3,
                            sched.pending_writes() > 0 || sched.write_in_flight());
        }
      }
      const TxOutcome out = sched.on_result(tx, r.result, clock.now_ms());
      if (out == TxOutcome::failed && tx.kind == PollKind::write) {
        // As psu_service.cpp: cancel what depends on it; a running session ends when the write was
        // one of its own registers.
        sched.cancel_writes();
        pending.clear();
        if (charge_relevant_write(tx.start, tx.count)) session.write_failed(*this, clock.now_ms());
      }
      poll(status_read);
    }
  }

  // POST /api/charge/start (after a fresh reading).
  CheckResult start(const Battery& b, const Profile& p, ChargeOptions o) {
    sched.refresh(GroupId::battery);
    loop_for(1500);
    const LinkSnapshot s = snapshot();
    CheckResult r;
    if (const char* why = rest_problem(s, o.terminal)) {
      std::snprintf(r.message, sizeof r.message, "%s", why);
      return r;
    }
    o.supply = supply_caps(*model, guard.limits(), guard.power_cap());
    const Measurement rest = make_measurement(s, o.terminal);
    if (!guard.take_ownership(Source::charger).ok()) return r;
    SessionIdentity id;
    std::snprintf(id.battery_id, sizeof id.battery_id, "b1");
    id.echo.terminal = o.terminal;
    if (state.presets[0] && !m0_unknown) {
      id.prev_ovp = state.presets[0]->ovp;
      id.prev_ocp = state.presets[0]->ocp;
    }
    r = session.start(*this, clock.now_ms(), b, p, o, rest, id);
    if (!r.ok) guard.release_ownership(Source::charger);
    return r;
  }

  bool saw_event(const char* name, EventLevel level) const {
    for (const Ev& e : events)
      if (e.name == name && e.level == level) return true;
    return false;
  }
  bool saw_text(const char* fragment) const {
    for (const Ev& e : events)
      if (e.text.find(fragment) != std::string::npos) return true;
    return false;
  }
};

Battery bat(const char* profile_id, uint16_t cells, float cap, bool bms) {
  Battery b;
  std::snprintf(b.name, sizeof b.name, "pack");
  std::snprintf(b.profile_id, sizeof b.profile_id, "%s", profile_id);
  b.cells = cells;
  b.capacity_ah = cap;
  b.has_bms = bms;
  return b;
}

Profile prof(const char* id) {
  Profile p;
  find_builtin_profile(id, p);
  return p;
}

// A started 1-cell NMC session in CC.
struct Running {
  Profile p = prof("li-ion-nmc-4v20");
  Station s{p, 1, 2.0f, 0.3f};
  Running() {
    s.loop_for(3000);
    ChargeOptions o;
    o.ir_interval_ms = -1;
    const CheckResult r = s.start(bat(p.id, 1, 2.0f, false), p, o);
    if (!r.ok) std::printf("  start refused: %s\n", r.message);
    s.loop_for(30'000);
  }
};

}  // namespace

// ---- the whole session ------------------------------------------------------------------------------

TEST(a_whole_charge_ends_with_the_off_read_back) {
  const Profile p = prof("li-ion-nmc-4v20");
  Station s(p, 1, 1.0f, 0.4f);
  s.loop_for(3000);
  ChargeOptions o;
  o.current_a = 1.0f;
  REQUIRE(s.start(bat(p.id, 1, 1.0f, false), p, o).ok);
  CHECK(s.sched.battery_fast());
  CHECK_EQ(s.guard.owner(), Source::charger);
  // Stored before the output went on (a reboot from then on finds the session).
  REQUIRE(s.first_save_ms >= 0);
  s.loop_for(2000);
  REQUIRE(s.first_on_write_ms >= 0);
  CHECK(s.first_save_ms <= s.first_on_write_ms);
  REQUIRE(!s.saves.empty());
  CHECK_EQ(s.saves.front(), ChargePhase::check);
  REQUIRE(!s.ovp_written.empty());
  CHECK_NEAR(s.ovp_written.front(), 4.28, 0.02);
  for (int k = 0; k < 4 * 60 && s.session.running(); ++k) s.loop_for(60'000);
  CHECK_EQ(s.session.charger().outcome(), ChargeOutcome::done);
  // The battery group came at least once a second during the whole charge.
  REQUIRE(s.battery_reads.size() > 100);
  int64_t gap = 0;
  for (size_t k = 1; k < s.battery_reads.size(); ++k) gap = std::max(gap, s.battery_reads[k] - s.battery_reads[k - 1]);
  CHECK(gap <= 1100);
  s.loop_for(2000);
  CHECK_EQ(s.session.mode(), ChargeSession::Mode::idle);
  CHECK_EQ(s.guard.owner(), Source::manual);
  CHECK(!s.sched.battery_fast());
  CHECK_EQ(s.sim.reg(reg::kOutput), 0);
  CHECK(s.sim.reg(reg::kVSet) <= 420);
  CHECK_EQ(s.erases, 1);
  CHECK_EQ(s.saves.back(), ChargePhase::done);  // stored as ended before the erase
  REQUIRE(s.sessions.size() == 1);
  CHECK_EQ(s.sessions[0].outcome, ChargeOutcome::done);
  CHECK(s.sessions[0].ah > 0.5f && s.sessions[0].ah < 0.75f);
  CHECK_EQ(s.session.charger().status().ended_in, ChargePhase::cv);
  // M0 OVP/OCP are put back as they were before the session.
  CHECK_EQ(s.sim.reg(reg::kPresetsFirst + 2), 3000);
  CHECK_EQ(s.sim.reg(reg::kPresetsFirst + 3), 500);
  CHECK(s.saw_event("charge_started", EventLevel::info));
  CHECK(s.saw_event("charge_done", EventLevel::info));
}

// P1-a: the end's "off" is a STOP write, retried until confirmed; the output stays owned until a
// status read shows it off.
TEST(the_end_off_survives_a_dead_link_and_is_read_back) {
  Running r;
  Station& s = r.s;
  REQUIRE(s.session.running());
  s.dead = true;  // the supply stops answering
  s.loop_for(15'000);
  // The engine ended with link_lost; the off is being sent as a STOP write and is not dropped.
  CHECK_EQ(s.session.charger().status().abort, AbortReason::link_lost);
  CHECK_EQ(s.session.mode(), ChargeSession::Mode::ending);
  CHECK(s.sched.stop_pending());
  CHECK_EQ(s.guard.owner(), Source::charger);  // still owned
  CHECK_EQ(s.erases, 0);                       // still stored (as ended)
  CHECK_EQ(s.saves.back(), ChargePhase::aborted);
  CHECK_EQ(s.sim.reg(reg::kOutput), 1);  // the supply has not got it yet
  // The supply answers again: the STOP write lands, a status read shows the output off.
  s.dead = false;
  s.loop_for(3000);
  CHECK_EQ(s.sim.reg(reg::kOutput), 0);
  CHECK_EQ(s.session.mode(), ChargeSession::Mode::idle);
  CHECK_EQ(s.guard.owner(), Source::manual);
  CHECK_EQ(s.erases, 1);
  CHECK(!s.guard.stop_latched());  // STOP itself is not latched
}

TEST(an_off_that_is_never_confirmed_raises_an_alarm_and_keeps_sending) {
  Running r;
  Station& s = r.s;
  s.dead = true;
  s.loop_for(15'000 + ChargeSession::kEndConfirmMs + 2000);
  CHECK(s.saw_event("charge_off_unconfirmed", EventLevel::alarm));
  CHECK(s.saw_text("STOP is now latched"));
  CHECK_EQ(s.session.mode(), ChargeSession::Mode::idle);
  CHECK(s.guard.stop_latched());  // never left on unwatched
  CHECK(s.sched.stop_pending());  // the STOP write is still being sent
  CHECK_EQ(s.erases, 0);          // the stored session (as ended) stays until the off reads back
  s.dead = false;
  s.loop_for(2000);
  CHECK_EQ(s.sim.reg(reg::kOutput), 0);
  CHECK_EQ(s.erases, 1);
}

// P1-b: a write that fails mid-session ends the session.
TEST(a_failed_write_ends_the_session) {
  Running r;
  Station& t = r.s;
  REQUIRE(t.session.running());
  t.session.write_failed(t, t.clock.now_ms());
  CHECK_EQ(t.session.charger().status().abort, AbortReason::external);
  CHECK(std::strstr(t.session.charger().status().text, "A write to the supply failed") != nullptr);
  CHECK_EQ(t.session.mode(), ChargeSession::Mode::ending);
  t.loop_for(3000);
  CHECK_EQ(t.sim.reg(reg::kOutput), 0);
  CHECK_EQ(t.session.mode(), ChargeSession::Mode::idle);
}

TEST(a_write_lost_on_the_wire_ends_the_session_through_the_loop) {
  Running r;
  Station& s = r.s;
  REQUIRE(s.session.running());
  // A write of the session goes out and is lost on the wire three times (the scheduler then drops
  // it): the psu loop reports it, and the session ends.
  Setpoints sp;
  sp.i_set = 0.5f;
  char why[120];
  REQUIRE(s.set_setpoints(sp, why, sizeof why) == 200);
  s.transport.drop_next(6);  // the write's three tries (and a read in between)
  s.loop_for(4000);
  CHECK(!s.session.running());
  CHECK_EQ(s.session.charger().status().abort, AbortReason::external);
}

// P1-b: once no write is outstanding, the setpoints read back must be the commanded ones.
TEST(a_setpoint_the_charger_did_not_command_ends_the_session) {
  Running r;
  Station& s = r.s;
  REQUIRE(s.session.running());
  // The supply holds another current, with no front-panel report (e.g. a write that was lost
  // after the overlay gave it up).
  s.sim.set_reg(reg::kISet, 50);  // 0.5 A instead of 1.0 A
  s.wrote_since_read = true;      // not seen as a front-panel change
  s.loop_for(3000);
  CHECK(!s.session.running());
  CHECK_EQ(s.session.charger().status().abort, AbortReason::external);
  CHECK(std::strstr(s.session.charger().status().text, "not the") != nullptr);
}

// P2-3: the supply switching its output off is the engine's decision, not a front-panel change.
TEST(output_off_at_the_supply_is_not_a_front_panel_change_for_the_charger) {
  Running r;
  Station& s = r.s;
  REQUIRE(s.session.running());
  s.sim.set_reg(reg::kOutput, 0);  // the supply's own cut-off (or protection) switched off
  s.loop_for(3000);
  CHECK(!s.session.running());
  CHECK_EQ(s.session.charger().status().abort, AbortReason::output_off);
  // A changed setpoint still is one.
  Running r2;
  r2.s.sim.set_reg(reg::kVSet, 300);
  r2.s.loop_for(3000);
  CHECK_EQ(r2.s.session.charger().status().abort, AbortReason::front_panel);
}

TEST(stop_ends_the_session_and_the_off_is_read_back) {
  Running r;
  Station& s = r.s;
  REQUIRE(s.session.running());
  s.guard.stop();  // as psu_service_stop() leaves it
  s.sched.request_stop();
  s.loop_for(2000);
  CHECK_EQ(s.session.charger().status().abort, AbortReason::stop);
  CHECK_EQ(s.session.mode(), ChargeSession::Mode::idle);
  CHECK_EQ(s.sim.reg(reg::kOutput), 0);
  CHECK(s.saw_event("charge_aborted", EventLevel::warning));  // a stop is a warning
}

TEST(a_guard_refusal_aborts_as_an_alarm) {
  const Profile p = prof("li-ion-nmc-4v20");
  Station s(p, 1, 2.0f, 0.3f);
  s.loop_for(3000);
  ChargeOptions o;  // with the internal-resistance step 20 s into CC
  REQUIRE(s.start(bat(p.id, 1, 2.0f, false), p, o).ok);
  s.loop_for(5000);
  REQUIRE(s.session.running());
  // The owner lowers the current limit below the charge current: the step back up from the
  // internal-resistance step is refused, and the session aborts with the guard's sentence.
  s.guard.set_limits(std::nullopt, 0.6f, std::nullopt, s.current());
  s.loop_for(60'000);
  CHECK(!s.session.running());
  CHECK_EQ(s.session.charger().status().abort, AbortReason::external);
  CHECK(std::strstr(s.session.charger().status().text, "above the limit") != nullptr);
  CHECK(s.saw_event("setpoint_refused", EventLevel::warning));
  CHECK(s.saw_event("charge_aborted", EventLevel::alarm));
  s.loop_for(2000);
  CHECK_EQ(s.session.mode(), ChargeSession::Mode::idle);
  CHECK_EQ(s.sim.reg(reg::kOutput), 0);
}

// P3: M0 is put back once the model is known; without the old values, a warning says so.
TEST(protection_is_restored_once_the_model_is_known) {
  Running r;
  Station& s = r.s;
  s.model_hidden = true;
  s.guard.stop();
  s.sched.request_stop();
  s.loop_for(2000);
  REQUIRE(s.session.mode() == ChargeSession::Mode::idle);
  CHECK(s.sim.reg(reg::kPresetsFirst + 2) != 3000);  // still the charger's
  s.model_hidden = false;
  s.loop_for(2000);
  CHECK_EQ(s.sim.reg(reg::kPresetsFirst + 2), 3000);
  // Not known at the start: a warning instead.
  const Profile p = prof("li-ion-nmc-4v20");
  Station t(p, 1, 2.0f, 0.3f);
  t.loop_for(1000);
  t.m0_unknown = true;
  ChargeOptions o;
  REQUIRE(t.start(bat(p.id, 1, 2.0f, false), p, o).ok);
  t.loop_for(5000);
  t.guard.stop();
  t.sched.request_stop();
  t.loop_for(2000);
  CHECK(t.saw_text("keep the charger's values"));
}

// ---- resume ---------------------------------------------------------------------------------------

TEST(a_stored_session_resumes_through_the_loop) {
  Running r;
  Station& s = r.s;
  s.unix_now = 1'800'000'000'000LL;
  s.loop_for(10'000);
  REQUIRE(s.session.running());
  const SessionState saved = s.session.charger().save(s.clock.now_ms());
  SessionMeta meta = s.session.meta();
  meta.saved_unix_ms = s.unix_now;
  // "Reboot": a new session; the supply kept charging for 20 s.
  s.session = ChargeSession();
  s.loop_for(20'000);
  s.unix_now += 20'000;
  s.session.stored(&saved, &meta, nullptr);
  s.loop_for(2000);
  CHECK(s.session.running());
  CHECK(s.saw_event("charge_resumed", EventLevel::info));
}

// API 1 / P2-2: a stored session that cannot be resumed is refused like any other: alarm, output
// off (it is on), owned until the off is read back.
TEST(a_stored_session_of_another_format_is_refused_with_the_output_off) {
  Running r;
  Station& s = r.s;
  REQUIRE(s.sim.reg(reg::kOutput) == 1);
  s.session = ChargeSession();
  s.session.stored(nullptr, nullptr, "The charge was not resumed: it was stored by another firmware version.");
  s.loop_for(500);
  CHECK(s.saw_event("charge_resume_refused", EventLevel::alarm));
  s.loop_for(3000);
  CHECK_EQ(s.sim.reg(reg::kOutput), 0);
  CHECK_EQ(s.session.mode(), ChargeSession::Mode::idle);
  CHECK_EQ(s.guard.owner(), Source::manual);
  CHECK(s.erases >= 1);
  CHECK(s.sessions.empty() || s.sessions.size() == 0u);  // no meta: no history entry
}

TEST(a_refused_resume_is_stored_as_ended_until_the_off_is_read_back) {
  Running r;
  Station& s = r.s;
  const SessionState saved = s.session.charger().save(s.clock.now_ms());
  SessionMeta meta = s.session.meta();
  meta.saved_unix_ms = 0;  // the clock was not set before the reboot: refused
  s.session = ChargeSession();
  const size_t saves_before = s.saves.size();
  s.dead = true;  // and the off cannot land yet
  s.session.stored(&saved, &meta, nullptr);
  s.loop_for(1000);
  CHECK(s.saw_text("the clock was not set before the reboot"));
  REQUIRE(s.saves.size() > saves_before);
  CHECK_EQ(s.saves.back(), ChargePhase::aborted);
  CHECK_EQ(s.session.mode(), ChargeSession::Mode::ending);
  CHECK_EQ(s.erases, 0);
  REQUIRE(s.sessions.size() == 1);  // into the battery's history
  CHECK_EQ(s.sessions[0].abort, AbortReason::resume_refused);
}

// ---- unit: a fake port ------------------------------------------------------------------------------

namespace {

struct FakePort : ChargePort {
  Setpoints cur;
  bool outstanding = false;
  bool stop_pending = false;
  int stops = 0, saves = 0, erases = 0, releases = 0, latches = 0;
  bool committed = true;
  std::vector<Ev> events;
  Setpoints current() override { return cur; }
  float v_step() override { return 0.01f; }
  float i_step() override { return 0.01f; }
  bool writes_outstanding() override { return outstanding; }
  int set_setpoints(const Setpoints& sp, char*, size_t) override {
    if (sp.v_set) cur.v_set = sp.v_set;
    if (sp.i_set) cur.i_set = sp.i_set;
    if (sp.on) cur.on = sp.on;
    return 200;
  }
  int set_protection(std::optional<float>, std::optional<float>, const Setpoints&, char*, size_t) override { return 200; }
  bool model_known() override { return true; }
  float ovp_ceiling() override { return 62.0f; }
  float ocp_ceiling() override { return 25.2f; }
  void stop_write() override {
    ++stops;
    stop_pending = true;
  }
  bool stop_write_pending() override { return stop_pending; }
  void latch_stop() override {
    ++latches;
    stop_pending = true;
  }
  void release_output() override { ++releases; }
  void battery_fast(bool) override {}
  void event(EventLevel l, const char* n, const char* t) override { events.push_back({l, n, t}); }
  void save(const SessionState&, const SessionMeta&) override { ++saves; }
  bool save_committed() override { return committed; }
  void erase() override { ++erases; }
  void history(const char*, const SessionSummary&) override {}
  int64_t unix_ms() override { return 0; }
};

SupplyState rest_state(float v) {
  SupplyState st;
  st.v_set = 5.0f;
  st.i_set = 1.0f;
  st.v_out = v;
  st.i_out = 0.0f;
  st.output = false;
  st.mode = OutputMode::cv;
  st.protection = Protection::none;
  st.battery_mode = true;
  st.v_battery = v;
  return st;
}

LinkSnapshot snap_of(const SupplyState& st, int64_t now) {
  LinkSnapshot s;
  s.state = &st;
  s.link = LinkState::ok;
  s.now_ms = now;
  s.status_read_ms = now - 100;
  s.battery_read_ms = now - 100;
  return s;
}

}  // namespace

TEST(read_back_is_compared_only_once_no_write_is_outstanding) {
  const Profile p = prof("li-ion-nmc-4v20");
  FakePort port;
  ChargeSession s;
  SupplyState st = rest_state(3.7f);
  ChargeOptions o;
  o.ir_interval_ms = -1;
  REQUIRE(s.start(port, 0, bat(p.id, 1, 2.0f, false), p, o, make_measurement(snap_of(st, 0), Terminal::battery),
                  SessionIdentity()).ok);
  // The supply is on at the commanded values.
  st.output = true;
  st.v_set = *port.cur.v_set;
  st.i_set = *port.cur.i_set;
  st.i_out = *port.cur.i_set;
  st.v_battery = 3.8f;
  st.mode = OutputMode::cc;
  s.poll(port, snap_of(st, 1000), true, true);
  REQUIRE(s.running());
  // A different read-back while a write is still outstanding: not decided yet.
  st.i_set = 0.2f;
  port.outstanding = true;
  s.poll(port, snap_of(st, 2000), true, true);
  CHECK(s.running());
  // Nothing outstanding any more: the mismatch ends the session.
  port.outstanding = false;
  s.poll(port, snap_of(st, 3000), true, true);
  CHECK(!s.running());
  CHECK_EQ(s.charger().status().abort, AbortReason::external);
  CHECK_EQ(port.stops, 1);
  // Ending: owned until a status read sent after the confirmed STOP shows the output off.
  CHECK_EQ(s.mode(), ChargeSession::Mode::ending);
  port.stop_pending = false;
  s.poll(port, snap_of(st, 3100), true, true);  // STOP confirmed now; the output still reads on
  CHECK_EQ(s.mode(), ChargeSession::Mode::ending);
  CHECK_EQ(port.releases, 0);
  st.output = false;
  LinkSnapshot old = snap_of(st, 3150);
  old.status_read_ms = 3050;  // a read sent before the confirmation does not count
  s.poll(port, old, true, true);
  CHECK_EQ(s.mode(), ChargeSession::Mode::ending);
  s.poll(port, snap_of(st, 3300), true, true);
  CHECK_EQ(s.mode(), ChargeSession::Mode::idle);
  CHECK_EQ(port.releases, 1);
  CHECK_EQ(port.erases, 1);
}

TEST(event_levels_follow_the_api) {
  const Profile p = prof("li-ion-nmc-4v20");
  FakePort port;
  ChargeSession s;
  SupplyState st = rest_state(3.7f);
  REQUIRE(s.start(port, 0, bat(p.id, 1, 2.0f, false), p, ChargeOptions(),
                  make_measurement(snap_of(st, 0), Terminal::battery), SessionIdentity()).ok);
  REQUIRE(!port.events.empty());
  CHECK_EQ(port.events[0].name.c_str(), "charge_started");
  CHECK_EQ(port.events[0].level, EventLevel::info);
  s.abort(port, 1000, AbortReason::stop, "Stopped.");
  CHECK_EQ(port.events.back().name.c_str(), "charge_aborted");
  CHECK_EQ(port.events.back().level, EventLevel::warning);
  CHECK(s.busy_battery("") == false);
}

// ---- ending (re-review) -------------------------------------------------------------------------------

namespace {

// A fake-port session that ended (stopped) and whose STOP write was confirmed.
struct Ended {
  Profile p = prof("li-ion-nmc-4v20");
  FakePort port;
  ChargeSession s;
  SupplyState st = rest_state(3.7f);
  int64_t now = 0;
  Ended() {
    ChargeOptions o;
    o.ir_interval_ms = -1;
    s.start(port, 0, bat(p.id, 1, 2.0f, false), p, o, make_measurement(snap_of(st, 0), Terminal::battery),
            SessionIdentity());
    st.output = true;
    st.v_set = *port.cur.v_set;
    st.i_set = *port.cur.i_set;
    st.i_out = *port.cur.i_set;
    st.mode = OutputMode::cc;
    s.poll(port, snap_of(st, 1000), true, true);
    s.abort(port, 2000, AbortReason::stop, "Stopped.");  // ending, STOP write #1
    now = 2000;
  }
  void confirm() {  // the STOP write lands
    port.stop_pending = false;
    now += 50;
    LinkSnapshot q = snap_of(st, now);
    q.status_read_ms = now - 500;  // an older read: no decision yet
    s.poll(port, q, true, false);
  }
};

}  // namespace

TEST(ending_sends_the_off_again_when_the_output_reads_on_after_the_confirmation) {
  Ended e;
  REQUIRE(e.s.mode() == ChargeSession::Mode::ending);
  CHECK_EQ(e.port.stops, 1);
  e.confirm();
  // Someone switched the output on at the supply: the next status read shows it on.
  e.now += 200;
  e.s.poll(e.port, snap_of(e.st, e.now), true, true);
  CHECK_EQ(e.port.stops, 2);  // sent again
  CHECK_EQ(e.s.mode(), ChargeSession::Mode::ending);
  e.confirm();
  e.st.output = false;
  e.now += 200;
  e.s.poll(e.port, snap_of(e.st, e.now), true, true);
  CHECK_EQ(e.s.mode(), ChargeSession::Mode::idle);
  CHECK_EQ(e.port.latches, 0);
}

TEST(off_retries_keep_the_end_deadline) {
  // The supply acknowledges every off but keeps reading on (found by Codex): the retries must
  // not restart the 30 s, so STOP latches and the alarm comes.
  Ended e;
  const int64_t t0 = e.now;
  int rounds = 0;
  while (e.s.mode() == ChargeSession::Mode::ending && e.now - t0 < 2 * ChargeSession::kEndConfirmMs) {
    e.confirm();
    e.now += 200;
    e.s.poll(e.port, snap_of(e.st, e.now), true, true);  // a fresh read: still on
    ++rounds;
  }
  CHECK(rounds > 10);  // the off was sent again many times
  CHECK_EQ(e.port.latches, 1);
  CHECK(e.now - t0 <= ChargeSession::kEndConfirmMs + 1000);
  bool alarm = false;
  for (const Ev& ev : e.port.events) alarm = alarm || ev.name == "charge_off_unconfirmed";
  CHECK(alarm);
  // "output off" during the end does not restart the deadline either.
  Ended f;
  for (int k = 0; k < 40; ++k) {
    f.now += 1000;
    f.s.abort(f.port, f.now, AbortReason::stop, "Stopped again.");
    f.s.poll(f.port, snap_of(f.st, f.now), true, false);
  }
  CHECK_EQ(f.port.latches, 1);
}

TEST(abort_while_ending_sends_the_off_again) {
  Ended e;
  e.confirm();
  e.s.abort(e.port, e.now, AbortReason::stop, "Stopped again.");  // "output off" or the stop button
  CHECK_EQ(e.port.stops, 2);
  CHECK(e.port.stop_pending);
}

TEST(an_unconfirmed_end_latches_stop_and_keeps_the_stored_session) {
  Ended e;
  // The supply never answers: no STOP confirmation, no status read.
  e.s.poll(e.port, snap_of(e.st, e.now + ChargeSession::kEndConfirmMs + 10), true, false);
  CHECK_EQ(e.port.latches, 1);
  bool alarm = false;
  for (const Ev& ev : e.port.events)
    alarm = alarm || (ev.name == "charge_off_unconfirmed" && ev.level == EventLevel::alarm &&
                      ev.text == "The supply did not confirm the output off within 30 s; STOP is now latched.");
  CHECK(alarm);
  CHECK_EQ(e.s.mode(), ChargeSession::Mode::idle);
  CHECK_EQ(e.port.erases, 0);  // kept: a reboot refuses it and switches off
  // Later the supply answers and reads off: then it is erased.
  e.port.stop_pending = false;
  int64_t t = e.now + ChargeSession::kEndConfirmMs + 100;
  e.s.poll(e.port, snap_of(e.st, t), true, false);  // STOP confirmed; that read was older
  e.st.output = false;
  t += 300;
  e.s.poll(e.port, snap_of(e.st, t), true, true);
  CHECK_EQ(e.port.erases, 1);
}

TEST(stop_then_local_mode_during_ending_completes_without_an_alarm) {
  Ended e;
  // STOP from the person: the guard takes the output; its STOP write is confirmed; then Local mode
  // (no status reads any more).
  e.port.stop_pending = false;
  e.s.poll(e.port, snap_of(e.st, e.now + 100), false, false);
  CHECK_EQ(e.s.mode(), ChargeSession::Mode::idle);
  e.s.poll(e.port, snap_of(e.st, e.now + ChargeSession::kEndConfirmMs + 1000), false, false);
  for (const Ev& ev : e.port.events) CHECK(ev.name != "charge_off_unconfirmed");
  CHECK_EQ(e.port.latches, 0);
  CHECK_EQ(e.port.erases, 1);
}

TEST(stop_released_and_output_on_by_hand_during_ending_is_no_alarm) {
  Ended e;
  // STOP (owner manual), confirmed; released, output switched on by hand.
  e.port.stop_pending = false;
  e.s.poll(e.port, snap_of(e.st, e.now + 100), false, true);
  CHECK_EQ(e.s.mode(), ChargeSession::Mode::idle);
  e.s.poll(e.port, snap_of(e.st, e.now + ChargeSession::kEndConfirmMs + 1000), false, true);
  CHECK_EQ(e.port.stops, 1);  // nothing fights the person's own "on"
  for (const Ev& ev : e.port.events) CHECK(ev.name != "charge_off_unconfirmed");
}

// ---- NVS commit before the first "on" ------------------------------------------------------------------

TEST(the_first_on_waits_for_the_nvs_commit) {
  const Profile p = prof("li-ion-nmc-4v20");
  Station s(p, 1, 2.0f, 0.3f);
  s.loop_for(3000);
  s.commit_delay_ms = 600;
  ChargeOptions o;
  REQUIRE(s.start(bat(p.id, 1, 2.0f, false), p, o).ok);
  s.loop_for(3000);
  REQUIRE(s.first_on_write_ms >= 0);
  CHECK(s.first_on_write_ms >= s.first_save_ms + 600);
  CHECK(!s.saw_text("cannot resume after a reboot"));
  CHECK(s.session.running());
}

TEST(an_nvs_commit_that_never_comes_starts_after_2_s_with_a_warning) {
  const Profile p = prof("li-ion-nmc-4v20");
  Station s(p, 1, 2.0f, 0.3f);
  s.loop_for(3000);
  s.commit_fails = true;
  ChargeOptions o;
  REQUIRE(s.start(bat(p.id, 1, 2.0f, false), p, o).ok);
  s.loop_for(4000);
  REQUIRE(s.first_on_write_ms >= 0);
  CHECK(s.first_on_write_ms >= s.first_save_ms + ChargeSession::kCommitWaitMs);
  CHECK(s.saw_event("charge_warning", EventLevel::warning));
  CHECK(s.saw_text("cannot resume after a reboot"));
  CHECK(s.session.running());
  s.loop_for(10'000);
  CHECK_EQ(s.sim.reg(reg::kOutput), 1);
}

TEST(a_failed_clock_write_does_not_end_the_charge) {
  Running r;
  Station& s = r.s;
  REQUIRE(s.session.running());
  const uint16_t clock[6] = {2026, 12, 18, 10, 0, 0};
  s.sched.queue_write(reg::kYear, clock, 6);
  s.transport.drop_next(3);  // the clock write's three tries
  s.loop_for(5000);
  CHECK(s.session.running());
}
