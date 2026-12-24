// A fake RemoteSupply for the SCPI, Modbus view and VXI-11 tests: it records every request and the
// registers the firmware's psu service would write for it (psu_service.cpp: set_output writes 8, 9
// and 18, a recall 19, the clock 48..53, the settings 66..72, protection 82 and 83, preset n
// 80+4n..83+4n, STOP and protection reset 18), so the tests can prove that no request path reaches
// the calibration registers (55..62) or the system register (256).
#pragma once

#include <cstring>
#include <optional>
#include <vector>

#include "remote.h"

struct FakeRemote : rdc::RemoteSupply {
  enum class Kind { set_output, stop, stop_release, protection_set, protection_clear, recall, preset_put, settings, clock };
  struct Call {
    Kind kind;
    rdc::Setpoints sp;
    std::optional<float> ovp, ocp;
    int n = 0;
    rdc::PresetValue preset;
    rdc::SettingsRequest settings;
    rdc::ClockValue clock;
  };

  rdc::RemoteReadings rd;
  std::vector<Call> calls;
  std::vector<uint16_t> written;  // registers the service would write
  rdc::RemoteOutcome outcome = rdc::RemoteOutcome::ok;
  const char* sentence = "";
  bool settled = true;
  uint32_t moments = 0;  // moments at which every write was confirmed
  uint32_t failures = 0;
  // The clock write the supply would end up with: the psu service only queues a write, and the
  // scheduler replaces the values of the newest queued write to the same registers
  // (poll_scheduler.h), so of clock writes queued back to back only the last one is sent. The
  // readings (rd.st.clock) do not change by a write: a test moves them on itself.
  std::optional<rdc::ClockValue> queued_clock;
  int readings_calls = 0;
  // Room in the psu service's write queue (unset: always room). The service queues the writes of
  // one request all or none (PollScheduler::queue_writes): a request that needs more writes than
  // there are free slots is refused as busy and writes nothing; one that fits takes its slots.
  // Writes per request as the service queues them: set_output one for V and I together and one
  // for the output, the settings one per setting, every other request one; STOP none.
  std::optional<size_t> free_slots;

  FakeRemote() { rd.controller_version = "0.1.0"; }

  // The supply as a running RD6024 with fresh readings.
  void live() {
    rd.model = rdc::model_by_name("RD6024");
    rd.st.model_id = 60241;
    rd.st.serial = 12345;
    rd.st.firmware_raw = 136;
    rd.st.v_set = 12.0f;
    rd.st.i_set = 1.5f;
    rd.st.v_out = 11.98f;
    rd.st.i_out = 0.75f;
    rd.st.p_out = 8.98f;
    rd.st.v_in = 65.0f;
    rd.st.output = true;
    rd.st.mode = rdc::OutputMode::cv;
    rd.st.protection = rdc::Protection::none;
    rd.st.temp_int_c = 31.0f;
    rd.st.temp_ext_c = -71.0f;  // no probe
    rd.st.ah = 0.125f;
    rd.st.wh = 1.5f;
    rdc::PresetValue m0;
    m0.v = 12.0f;
    m0.i = 1.5f;
    m0.ovp = 13.0f;
    m0.ocp = 2.0f;
    rd.st.presets[0] = m0;
    rdc::SettingsValue s;
    s.buzzer = 1;
    s.backlight = 4;
    rd.st.settings = s;
    rdc::ClockValue c;
    c.year = 2026;
    c.month = 12;
    c.day = 21;
    c.hour = 10;
    c.minute = 30;
    c.second = 5;
    rd.st.clock = c;
    rd.v_max = 60.0f;
    rd.i_max = 24.0f;
    rd.ovp_max = 62.0f;
    rd.ocp_max = 25.2f;
  }

  void readings(rdc::RemoteReadings& out, int64_t) override {
    ++readings_calls;
    out = rd;
  }

  rdc::RemoteResult result() { return rdc::RemoteResult::make(outcome, sentence); }

  Call& add(Kind k) {
    calls.push_back(Call{k, {}, {}, {}, 0, {}, {}, {}});
    return calls.back();
  }
  void w(uint16_t r) { written.push_back(r); }
  // Takes the slots of a request's writes; false (nothing taken) when they do not all fit.
  bool room(size_t needed) {
    if (!free_slots) return true;
    if (needed > *free_slots) return false;
    *free_slots -= needed;
    return true;
  }
  static rdc::RemoteResult busy() {
    return rdc::RemoteResult::make(rdc::RemoteOutcome::busy, "The supply is busy. Try again in a moment.");
  }

  rdc::RemoteResult set_output(const rdc::Setpoints& sp) override {
    add(Kind::set_output).sp = sp;
    if (!room(((sp.v_set || sp.i_set) ? 1u : 0u) + (sp.on ? 1u : 0u))) return busy();
    if (sp.v_set) w(8);
    if (sp.i_set) w(9);
    if (sp.on) w(18);
    return result();
  }
  void stop() override {
    add(Kind::stop);
    w(18);
  }
  rdc::RemoteResult stop_release() override {
    add(Kind::stop_release);
    return result();
  }
  rdc::RemoteResult protection_set(std::optional<float> ovp, std::optional<float> ocp) override {
    Call& c = add(Kind::protection_set);
    c.ovp = ovp;
    c.ocp = ocp;
    if (!room(1)) return busy();
    if (ovp) w(82);
    if (ocp) w(83);
    return result();
  }
  rdc::RemoteResult protection_clear() override {
    add(Kind::protection_clear);
    if (!room(1)) return busy();
    w(18);
    return result();
  }
  rdc::RemoteResult preset_recall(int n) override {
    add(Kind::recall).n = n;
    if (!room(1)) return busy();
    w(19);
    return result();
  }
  rdc::RemoteResult preset_put(int n, const rdc::PresetValue& p) override {
    Call& c = add(Kind::preset_put);
    c.n = n;
    c.preset = p;
    if (!room(1)) return busy();
    for (int k = 0; k < 4; ++k) w(static_cast<uint16_t>(80 + 4 * n + k));
    return result();
  }
  rdc::RemoteResult settings_set(const rdc::SettingsRequest& s) override {
    add(Kind::settings).settings = s;
    size_t needed = 0;
    for (const auto& v : s.value) needed += v ? 1u : 0u;
    if (!room(needed)) return busy();
    for (size_t k = 0; k < s.value.size(); ++k) {
      if (s.value[k]) w(static_cast<uint16_t>(66 + k));
    }
    return result();
  }
  rdc::RemoteResult clock_set(const rdc::ClockValue& c) override {
    add(Kind::clock).clock = c;
    if (!room(1)) return busy();
    for (uint16_t r = 48; r <= 53; ++r) w(r);
    const rdc::RemoteResult r = result();
    if (r.ok()) queued_clock = c;  // coalesced into the newest queued clock write
    return r;
  }
  uint32_t settled_mark() override { return moments; }
  bool settled_since(uint32_t mark) override { return settled || moments != mark; }
  uint32_t write_failures() override { return failures; }

  bool wrote_never_write() const {
    for (uint16_t r : written) {
      if (rdc::never_write(r)) return true;
    }
    return false;
  }
};
