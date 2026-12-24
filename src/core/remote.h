// What the instrument interfaces (docs/spec/instruments.md) share: the mode of an interface, the
// supply as a remote client sees it (RemoteSupply, implemented by the firmware on top of the psu
// service, and by a fake in the host tests), the outcome of a remote request, and the controller's
// copy of the supply's registers with its freshness rules.
//
// A remote client never writes a register directly. Every write is one of the typed requests of
// RemoteSupply (setpoints, output, STOP, protection, a preset, the settings 66..72, the clock),
// which the firmware sends through the same service functions as the web UI, so the guard, the
// limits, the output owner, Local mode and the STOP latch apply unchanged. There is no request
// that could reach the calibration registers (55..62) or the system register (256).
//
// Pure: no clock reads (time is passed in), no heap, no I/O. Not thread-safe.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "guard.h"      // Setpoints
#include "rd_models.h"  // SupplyState, GroupId, ClockValue, PresetValue

namespace rdc {

// The mode of one interface (instruments.md "Rules for all three").
enum class RemoteMode : uint8_t {
  off,      // the port is closed
  read,     // everything can be read; writes are refused, except output off and STOP
  control,  // writes too, through the guard
};
const char* remote_mode_name(RemoteMode m);  // "off", "read", "control"
// "off", "read", "control" (exact, lower case). False for anything else.
bool parse_remote_mode(const char* text, RemoteMode& out);

// How a remote request ended.
enum class RemoteOutcome : uint8_t {
  ok,
  conflict,  // the guard said "not now": an engine owns the output, Local mode, STOP latched
  refused,   // a value above a limit or the budget, or out of the parameter's range
  link,      // the supply link is not ok, or a value the request needs is not known
  busy,      // the write queue is full; try again
};

struct RemoteResult {
  RemoteOutcome outcome = RemoteOutcome::ok;
  std::array<char, 160> text{};  // the controller's sentence; empty when ok

  bool ok() const { return outcome == RemoteOutcome::ok; }
  static RemoteResult make(RemoteOutcome o, const char* sentence);
};

// The supply's registers 66..72 as a request: a field without a value is left as it is.
struct SettingsRequest {
  // In register order: take_ok, take_out, boot_power, buzzer, logo, language, backlight.
  std::array<std::optional<uint16_t>, 7> value;
  bool empty() const;
};
// The largest value each settings register accepts (1 = a switch), as the web UI's
// PUT /api/supply/settings: language 0..15, backlight 0..5.
uint16_t settings_register_max(size_t index);

// What a remote client may read. Every value is fresh (see RegisterCopy) or missing: never a
// stale value as if it were current, never 0 for "not known".
struct RemoteReadings {
  SupplyState st;              // decoded from fresh groups of the copy only
  const Model* model = nullptr;
  bool stop_latched = false;
  // For MIN/MAX: the limits in force and the model's OVP/OCP ceilings (missing before the model
  // is known).
  std::optional<float> v_max, i_max, ovp_max, ocp_max;
  const char* controller_version = "";  // FIRMWARE_VERSION
  // A charge or a run owns the output (*RST then refuses instead of ending it).
  bool engine_owns = false;
  // How old st.clock is (ms since its read), -1 when not known. A date or time written alone keeps
  // the other half from st.clock advanced by this age (clock_advance()).
  int64_t clock_age_ms = -1;
};

// The supply as the instrument interfaces use it. One implementation per client in the firmware
// (it names the client in events: "SCPI 192.168.1.20"). Every call comes from one task.
class RemoteSupply {
 public:
  virtual ~RemoteSupply() = default;

  virtual void readings(RemoteReadings& out, int64_t now_ms) = 0;

  // POST /api/output: any of V set, I set, output. "Output off" alone always passes.
  virtual RemoteResult set_output(const Setpoints& request) = 0;
  // STOP, exactly as the STOP button: latched, no preconditions, never refused.
  virtual void stop() = 0;
  // POST /api/stop/release: the output stays off.
  virtual RemoteResult stop_release() = 0;
  // PUT /api/protection: M0's OVP and/or OCP.
  virtual RemoteResult protection_set(std::optional<float> ovp, std::optional<float> ocp) = 0;
  // POST /api/protection/reset: clears a tripped OVP/OCP; the output stays off.
  virtual RemoteResult protection_clear() = 0;
  // POST /api/supply/presets/<n>/recall, n = 1..9.
  virtual RemoteResult preset_recall(int n) = 0;
  // PUT /api/supply/presets/<n>, n = 1..9 (V, I, OVP, OCP; the name stays).
  virtual RemoteResult preset_put(int n, const PresetValue& p) = 0;
  // PUT /api/supply/settings (registers 66..72 only).
  virtual RemoteResult settings_set(const SettingsRequest& s) = 0;
  // The supply's clock, all six registers 48..53 as one write.
  virtual RemoteResult clock_set(const ClockValue& c) = 0;

  // *OPC?, *WAI: was every write accepted before `mark` (settled_mark() at that time) confirmed? True
  // when, now or at some moment since, no write was queued or on the wire, every accepted setpoint
  // was read back (or given up), and a status read sent after the last write had arrived. "Now"
  // alone is not enough: a program's ramp queues its next write in the same step that confirms the
  // last one, so nobody ever sees such a moment.
  virtual uint32_t settled_mark() = 0;
  virtual bool settled_since(uint32_t mark) = 0;
  // Counts the writes to the supply that failed since boot (a later failure of an accepted write).
  virtual uint32_t write_failures() = 0;
};

// ------------------------------------------------------------------------------------------
// The controller's copy of the supply's registers
// ------------------------------------------------------------------------------------------

// Registers 0..119: every group the psu task reads (rd_models.h, Group).
constexpr size_t kCopyRegs = 120;

// How old a group's copy may be and still count as current:
//  - the status block (8..18, 8..20 on range models): 2 s (it is read 5 times a second);
//  - the slow groups (temperature, battery, clock, settings, presets): 5 s (with the long read
//    the first two come with every status, the others every 3 to 4 s; the recorder's rule too);
//  - identity and calibration never change for one supply: read once since the link came up.
// And always: the link is ok (an answer within the last second).
constexpr int64_t kCopyStatusMaxAgeMs = 2000;
constexpr int64_t kCopySlowMaxAgeMs = 5000;

struct RegisterCopy {
  std::array<uint16_t, kCopyRegs> regs{};
  // When each group (GroupId order) was last read successfully (the time the read was sent), -1
  // when it was not read since the transport was set up.
  std::array<int64_t, kGroupCount> read_ms{};
  bool link_ok = false;
  // Bit n: preset Mn was written and no presets read has confirmed it yet, so the copy's values of
  // Mn may be old: a preset written in parts cannot take its missing parts from the copy then.
  uint16_t presets_unconfirmed = 0;

  RegisterCopy() { read_ms.fill(-1); }
};

// The model from the copy's identity (register 0), nullptr when the identity is not current or
// the id is unknown.
const Model* copy_model(const RegisterCopy& copy, int64_t now_ms);
// The group whose copy holds `reg` (the status block depends on the model), or nullopt for a
// register no group reads (19 and 20 on most models, 21..31, 42..47, 54, 63..65, 73..79, 120..).
std::optional<GroupId> copy_group_of(uint16_t reg, const Model* model);
// Whether a group's copy counts as current now (the rules above).
bool copy_fresh(const RegisterCopy& copy, GroupId group, int64_t now_ms);
// The supply's clock `seconds` later (whole seconds, over minutes, hours, days, months and years),
// so a clock read some time ago stands for now. A clock that is not a valid date stays as it is.
ClockValue clock_advance(const ClockValue& c, int64_t seconds);
// A date of 2000..2099 and a time that exist.
bool clock_valid(const ClockValue& c);

// The supply's clock as one client last set it, for a date or time written alone (SCPI's
// SYSTem:DATE and SYSTem:TIME, the Modbus clock registers 48..53 in parts). The clock is written
// as a whole, so the half not given must come from the clock as it stands now. A write is only
// queued (the psu task sends it a moment later, and the next clock read after that shows it), so
// for a while the readings still show the old clock: a time written right after a date would
// restore the old date from them. So the last write counts, advanced by its age, until the
// readings show it:
//  - a clock read sent after the write (read time = now - its age) that is within kMatchS of the
//    written clock (both taken to now) shows it; from then on the readings count again. A read
//    sent after the write but before it was on the wire (the moment between the client's pass and
//    the queue) still shows the old clock, so a later read alone is not enough;
//  - after kMaxAgeMs the readings count again whatever they show (the write failed, or someone
//    else set the clock since: the web UI, the front panel).
class ClockMemo {
 public:
  static constexpr int64_t kMaxAgeMs = 10000;
  static constexpr int64_t kMatchS = 2;

  // A clock write of this client was accepted (queued) at now_ms. A clock that is not a valid date
  // is not kept (the supply refuses it anyway).
  void wrote(const ClockValue& c, int64_t now_ms) {
    if (!clock_valid(c)) return;
    value_ = c;
    at_ms_ = now_ms;
  }
  void forget() { at_ms_ = -1; }
  bool active() const { return at_ms_ >= 0; }

  // The supply's clock now: the last write advanced by its age while the readings do not show it
  // yet (above); else `read` advanced by `read_age_ms` (-1: age not known, taken as 0). nullopt
  // when neither is known.
  std::optional<ClockValue> now(const std::optional<ClockValue>& read, int64_t read_age_ms, int64_t now_ms);

 private:
  ClockValue value_{};
  int64_t at_ms_ = -1;
};

// Decodes every current group of the copy into `out` (which starts empty): anything not current
// stays missing.
void decode_fresh(const RegisterCopy& copy, int64_t now_ms, SupplyState& out, const Model** model = nullptr);

}  // namespace rdc
