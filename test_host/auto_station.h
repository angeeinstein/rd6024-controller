// The firmware's psu task in miniature for the automation tests: scheduler -> Modbus master ->
// simulated RD6024 with a load -> state cache -> AutomationSession::poll (and the auto-off watcher)
// -> guard (Source::sequence) -> write queue, with the end read back. The same loop as the charge
// session's tests (test_charge_session.cpp), with an AutoPort.
#pragma once

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "bench_config.h"
#include "auto_off.h"
#include "automation_session.h"
#include "charge_link.h"
#include "guard.h"
#include "modbus_master.h"
#include "pending.h"
#include "poll_scheduler.h"
#include "rd_models.h"
#include "sim_loads.h"
#include "sim_rd60xx.h"
#include "transport.h"

namespace autotest {

using namespace rdc;
using modbus::Result;

inline const Model& rd6024() { return *model_by_name("RD6024"); }

struct Ev {
  EventLevel level;
  std::string name, text;
};

struct Station : AutoPort {
  SimRd60xx sim{rd6024()};
  ManualClock clock;
  SimTransport transport{sim, clock, rdtest::wide_bench() ? 95000 : 40000, 115200};
  ModbusMaster master{transport, clock};
  PollScheduler sched{rdtest::bench_config()};
  SupplyState state;
  const Model* model = nullptr;
  Guard guard;
  PendingSetpoints pending;
  std::optional<int64_t> status_ms, battery_ms, temperature_ms;
  int64_t clock_ms = -1;  // the last read of the supply's clock
  bool wrote_since_read = false;
  bool front_panel = false;
  bool dead = false;            // the supply stopped answering
  int refuse_setpoint_writes = 0;  // the supply refuses (exception) the next n writes to 8..19
  int swallow_output_writes = 0;   // the supply acknowledges the next n output writes (18) but ignores them
  int swallow_stop_writes = 0;     // the same for the next n STOP writes

  AutomationSession session;
  AutoOffWatcher watcher;
  bool watcher_on = false;
  int64_t unix_now = 0;
  std::vector<Ev> events;
  int markers_saved = 0, markers_erased = 0, latched_stops = 0, stop_writes = 0;
  bool commit_ok = true;
  int64_t commit_delay_ms = 0;
  int64_t last_marker_ms = 0;
  bool probe_fast_on = false;
  // Every setpoint write that went out on the wire: (time, register, value).
  struct Wire {
    int64_t t;
    uint16_t reg;
    uint16_t value;
  };
  std::vector<Wire> wire;

  Station() {
    sim.set_reg(reg::kOutput, 0);
    loop_for(2000);  // identity, model, first reads
  }

  // ---- AutoPort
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
  int setpoint_requests = 0;  // setpoints the session handed over (queued, whether or not they arrive)
  int set_setpoints(const Setpoints& sp, char* why, size_t len) override {
    ++setpoint_requests;
    const Decision d = guard.check(Source::sequence, sp, current());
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
  void release_output() override { guard.release_ownership(Source::sequence); }
  void event(EventLevel level, const char* name, const char* text) override { events.push_back({level, name, text}); }
  int64_t unix_ms() override { return unix_now; }
  void probe_fast(bool on) override {
    probe_fast_on = on;
    sched.set_battery_fast(on, clock.now_ms());
  }
  void save_marker(const AutoMarker&) override {
    ++markers_saved;
    last_marker_ms = clock.now_ms();
  }
  bool marker_committed() override { return commit_ok && clock.now_ms() >= last_marker_ms + commit_delay_ms; }
  void erase_marker() override { ++markers_erased; }

  // ---- the loop
  Reply run(const PollTx& tx) {
    if (dead) {
      Reply r;
      r.result = Result::timeout;
      clock.sleep_us(500000);
      return r;
    }
    if (tx.kind == PollKind::read) return master.read_holding(tx.start, tx.count);
    if (tx.kind == PollKind::write && refuse_setpoint_writes > 0 && tx.start <= reg::kPreset &&
        tx.start + tx.count > reg::kVSet) {
      --refuse_setpoint_writes;
      Reply r;
      r.result = Result::exception;
      clock.sleep_us(50000);
      return r;
    }
    if (tx.kind == PollKind::stop && swallow_stop_writes > 0) {
      --swallow_stop_writes;
      Reply r;
      r.result = Result::ok;  // acknowledged, not applied
      clock.sleep_us(20000);
      return r;
    }
    if (tx.kind == PollKind::write && swallow_output_writes > 0 && tx.start <= reg::kOutput &&
        tx.start + tx.count > reg::kOutput) {
      --swallow_output_writes;
      Reply r;
      r.result = Result::ok;  // acknowledged, not applied
      clock.sleep_us(20000);
      return r;
    }
    if (rdtest::wide_bench()) clock.sleep_us(38000);  // the real supply: a write takes 143 ms, a read 105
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
    s.temperature_read_ms = temperature_ms;
    s.front_panel_change = front_panel;
    s.fast_bus = sched.fast_bus();
    return s;
  }

  void poll(bool status_read) {
    const LinkSnapshot s = snapshot();
    session.poll(*this, s, guard.owner() == Source::sequence, status_read);
    if (watcher_on) watcher.poll(*this, s, guard.owner() == Source::manual, status_read);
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
      const Reply r = run(tx);
      if ((tx.kind == PollKind::write || tx.kind == PollKind::stop) && tx.start <= reg::kPreset &&
          tx.start + tx.count > reg::kVSet) {
        wrote_since_read = true;
        if (r.ok() && tx.kind == PollKind::write)
          for (uint16_t k = 0; k < tx.count; ++k) wire.push_back({now, static_cast<uint16_t>(tx.start + k), tx.values[k]});
      }
      bool status_read = false;
      if (tx.kind == PollKind::read && r.ok()) {
        const SupplyState prev = state;
        decode_block(model, tx.start, r.regs.data(), r.count, state);
        if (tx.group == GroupId::identity && state.model_id && model == nullptr) {
          model = model_for_id(*state.model_id);
          sched.set_model(model);
          if (model) guard.set_hardware(hardware_limits(*model), 0.01f, 0.01f);
        }
        if (tx.covers(group(GroupId::battery))) battery_ms = now;
        if (tx.covers(group(GroupId::temperature))) temperature_ms = now;
        if (tx.group == GroupId::clock) clock_ms = now;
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
          pending.on_status(read, 0.006f, 0.006f, 3, sched.pending_writes() > 0 || sched.write_in_flight());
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

  SupplyCaps caps() const { return supply_caps(*model, guard.limits(), guard.power_cap()); }

  // POST /api/program/start, as the firmware must do it (charge_ready_locked): refuse while a run
  // owns the output or someone else does, touching nothing; then take the output; give it back on
  // a refusal unless the session says busy.
  template <typename C>
  AutoCheck start_any(const C& c, bool use_caller_check = true) {
    AutoCheck r;
    if (use_caller_check && (session.owns_output() || guard.owner() != Source::manual)) {
      r.busy = session.owns_output();
      std::snprintf(r.message, sizeof r.message, "busy");
      return r;
    }
    if (!guard.take_ownership(Source::sequence).ok()) {
      std::snprintf(r.message, sizeof r.message, "not the owner");
      return r;
    }
    r = begin_run(c);
    if (!r.ok && !r.busy) guard.release_ownership(Source::sequence);
    return r;
  }
  AutoCheck begin_run(const Program& p) { return session.start_program(*this, p, caps(), snapshot()); }
  AutoCheck begin_run(const RegulatorConfig& c) { return session.start_regulator(*this, c, caps(), snapshot()); }
  AutoCheck start(const Program& p) { return start_any(p); }
  AutoCheck start(const RegulatorConfig& c) { return start_any(c); }

  // Runs until the session is idle again (or max_ms).
  bool run_to_idle(int64_t max_ms) {
    const int64_t until = clock.now_ms() + max_ms;
    while (clock.now_ms() < until) {
      loop_for(200);
      if (session.mode() == AutomationSession::Mode::idle) return true;
    }
    return false;
  }

  bool saw_event(const char* name, EventLevel level) const {
    for (const Ev& e : events)
      if (e.name == name && e.level == level) return true;
    return false;
  }
  bool saw(const char* name) const {
    for (const Ev& e : events)
      if (e.name == name) return true;
    return false;
  }
  bool saw_text(const char* fragment) const {
    for (const Ev& e : events)
      if (e.text.find(fragment) != std::string::npos) return true;
    return false;
  }
  void dump_events() const {
    for (const Ev& e : events) std::printf("    [%s] %s: %s\n", event_level_name(e.level), e.name.c_str(), e.text.c_str());
  }
  float v_set() const { return static_cast<float>(sim.reg(reg::kVSet)) / 100.0f; }
  float i_set() const { return static_cast<float>(sim.reg(reg::kISet)) / 100.0f; }
  bool output() const { return sim.reg(reg::kOutput) != 0; }
};

// A program from JSON text, for the tests (fails loudly).
inline bool program_of(const char* json, Program& out) {
  static JsonToken tokens[4096];
  ProgramProblem pr[4];
  const size_t n = parse_program(json, std::strlen(json), tokens, 4096, out, pr, 4);
  for (size_t k = 0; k < n && k < 4; ++k) std::printf("    problem: %s\n", pr[k].text);
  return n == 0;
}

}  // namespace autotest
