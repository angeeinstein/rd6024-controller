// A simulated Riden RD60xx at register level, answering Modbus RTU request frames.
//
// The C++ twin of tools/rd_sim.py (SimRiden): the same register start values, the same
// resistive-load physics (CV/CC), the keypad lock during remote access, preset recall through
// register 19, and the same refusals. It is used by the firmware's simulated-supply mode and by
// the host tests, always through SimTransport (modbus_master.h) so that the real Modbus code
// runs.
//
// No clock is read: every call gets the time (now_ms) from the caller.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "modbus_rtu.h"
#include "rd_models.h"

namespace rdc {

// What the output terminals are connected to. The simulator asks it for the operating point
// each time the registers are updated. BatteryModel (battery_model.h) implements it too.
struct OperatingPoint {
  float v = 0;      // V at the output
  float i = 0;      // A out of the supply
  bool cc = false;  // true when the current limit holds the output (CC), false for CV
};

class LoadModel {
 public:
  virtual ~LoadModel() = default;
  // The operating point for the setpoints. Called only while the output is on.
  virtual OperatingPoint solve(float v_set, float i_set, int64_t now_ms) = 0;
  // A load with a voltage of its own (a battery, battery_model.h). The simulator then shows it
  // in the battery registers (32 = 1, 33 = the voltage), also while the output is off.
  virtual bool has_own_voltage() const { return false; }
  // The voltage at the terminals while the output is off; also tells the load that no current
  // flows since the last call. Called only while the output is off, and only when
  // has_own_voltage().
  virtual float idle_voltage(int64_t now_ms) {
    (void)now_ms;
    return 0.0f;
  }
  // The temperature the supply's probe reads on this load; nullopt = no probe on it (the
  // probe registers keep their value).
  virtual std::optional<float> probe_temp_c() const { return std::nullopt; }
};

// A fixed resistor: CV while V set / R is within the current limit, else CC at I set.
class ResistiveLoad : public LoadModel {
 public:
  explicit ResistiveLoad(float ohms = 10.0f) : ohms_(ohms) {}
  void set_ohms(float ohms) { ohms_ = ohms; }
  float ohms() const { return ohms_; }
  OperatingPoint solve(float v_set, float i_set, int64_t now_ms) override;

 private:
  float ohms_;
};

class SimRd60xx {
 public:
  static constexpr size_t kRegisterCount = 300;  // registers 0..299 exist
  static constexpr int64_t kKeypadReleaseMs = 2000;

  // Starts like rd_sim.SimRiden: id from sim_id(model), serial 12345, V set 5 V, I set 1 A,
  // V in 65 V, temperatures 25 °C / 22 °C, clock 2026-01-01 00:00:00, presets Mn = (n+1) V,
  // 1 A, OVP 62 V, OCP i_max * 1.05. The load is an internal 10 ohm resistor until set_load().
  explicit SimRd60xx(const Model& model, uint16_t firmware = 136, uint8_t address = 1);

  // Answers one complete request frame. nullopt means no answer at all (wrong address or bad
  // CRC), as a real device on a shared line does.
  std::optional<modbus::Frame> handle(const uint8_t* frame, size_t len, int64_t now_ms);

  // Recomputes the measured values and the keypad lock for `now_ms` (as before each answer).
  void update(int64_t now_ms);

  // The load on the output (not owned; nullptr = the internal resistor). A load with its own
  // voltage (a battery) also fills the battery registers 32/33, and a load with a probe
  // temperature the probe registers 34..37, at every update.
  void set_load(LoadModel* load) { load_ = load; }
  ResistiveLoad& internal_load() { return resistor_; }

  // The external probe temperature (registers 34..37: sign and value in °C, then in °F,
  // whole degrees as the supply reports them).
  void set_external_temp_c(float c);

  // Direct register access for tests and "someone turned the knob on the front panel".
  uint16_t reg(uint16_t r) const { return r < kRegisterCount ? regs_[r] : 0; }
  void set_reg(uint16_t r, uint16_t value) {
    if (r < kRegisterCount) regs_[r] = value;
  }

  const Model& model() const { return model_; }
  uint8_t address() const { return address_; }

  // Pretend function 16 (write multiple) is not supported: answer exception 1 (tests).
  bool refuse_write_multiple = false;

  // Counters for tests.
  size_t accepted_writes() const { return accepted_writes_; }
  size_t refused_writes() const { return refused_writes_; }
  std::optional<uint16_t> last_refused_register() const { return last_refused_; }
  size_t answered() const { return answered_; }

 private:
  // Applies one register write; returns a Modbus exception code, or 0 when accepted.
  uint8_t write(uint16_t r, uint16_t value);
  modbus::Frame exception(uint8_t function, uint8_t code) const;

  const Model& model_;
  uint8_t address_;
  std::array<uint16_t, kRegisterCount> regs_{};
  ResistiveLoad resistor_{10.0f};
  LoadModel* load_ = nullptr;
  bool accessed_ = false;
  int64_t last_access_ms_ = 0;
  int64_t clock_ms_ = -1;  // up to when the clock registers have run
  size_t accepted_writes_ = 0;
  size_t refused_writes_ = 0;
  size_t answered_ = 0;
  std::optional<uint16_t> last_refused_;
};

}  // namespace rdc
