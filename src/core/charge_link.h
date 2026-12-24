// The glue between the charge engine (charger.h) and the supply side (poll scheduler, state
// cache, guard), kept here so that every decision the firmware makes around a session is tested
// on the PC (docs/spec/api.md "Battery charging", docs/spec/charging.md):
//
//  - make_measurement(): a charger Measurement from the state cache, the link, how fresh each
//    register group is, and the terminal. Stale or missing values stay empty (never 0).
//  - rest_problem(): why a pre-check cannot be made from the reading (no battery seen, ...).
//  - supply_caps(): what the supply can do (SupplyCaps) from the model and the limits in force.
//  - plan_backstop(): which backstop settings can be written now (M0 OVP/OCP, registers 82/83)
//    and which cannot because their registers are not known yet (not_set). No register is
//    guessed.
//  - SessionTracker: the session summary (<session> in api.md) from the engine's status plus
//    what the engine does not keep (start and end voltage, highest temperature, wall times).
//  - decide_resume(): the wall-clock rule around Charger::resume() after a reboot.
//  - phase_key(), outcome_key(): the API names.
//
// Pure: no clock reads (time is passed in), no heap, no I/O. Not thread-safe.
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <type_traits>

#include "charge_profile.h"
#include "charger.h"
#include "guard.h"
#include "poll_scheduler.h"
#include "rd_models.h"

namespace rdc {

// ---- the measurement --------------------------------------------------------------------------

// How old a value may be and still count as a reading. Both come 8 to 9 times a second
// (with short reads the status at 5 Hz, and the battery group at 1 Hz while a charge runs, see
// PollScheduler::set_battery_fast): each limit allows one missed read and some delay.
struct Freshness {
  int64_t status_max_age_ms = 1500;
  int64_t battery_max_age_ms = 2500;
};

// kProbeMinC / kProbeMaxC (rd_models.h): the decoder already drops probe readings outside them; the
// checks here stay for states that do not come from the decoder (tests, the simulated supply).

struct LinkSnapshot {
  const SupplyState* state = nullptr;
  LinkState link = LinkState::none;
  int64_t now_ms = 0;
  // When the last successful read of each group was sent (on the same clock as now_ms); nullopt
  // when it was never read (or the cache was cleared since).
  std::optional<int64_t> status_read_ms;
  std::optional<int64_t> battery_read_ms;
  // The temperature group (internal temperature, registers 4..7); only the automation engines use it.
  std::optional<int64_t> temperature_read_ms;
  // Setpoints or the output changed without a write from the controller since the last tick.
  bool front_panel_change = false;
  // Wide status reads and no back-off (PollScheduler::fast_bus()): there is room for more writes.
  bool fast_bus = false;
};

// The charger's view of the supply:
//  - battery terminal: v = register 33 (battery voltage) when the battery group is fresh and the
//    supply reports battery mode (register 32); with battery mode off the register holds no
//    battery voltage, so v stays empty;
//  - output terminal: v = the output voltage from the status block;
//  - i, mode, output_on, v_set, i_set from the status block when it is fresh;
//  - temp_c = the probe (registers 34/35) when the battery group is fresh and the value is within
//    kProbeMinC..kProbeMaxC;
//  - battery_mode_off = (battery terminal) the battery group is fresh and reports battery mode off;
//  - link_ok = the link is "ok"; protection_tripped = the status block reports OVP/OCP/other.
// Anything stale or unread is left empty.
Measurement make_measurement(const LinkSnapshot& in, Terminal terminal, const Freshness& f = Freshness());

// Why no pre-check can be made from this reading, as a sentence for the person; nullptr when the
// reading is complete enough for the engine's own pre-check (which then decides). In order: the
// link, Local mode, no fresh status, the output state unknown, (battery terminal) no fresh
// battery reading, battery mode off.
const char* rest_problem(const LinkSnapshot& in, Terminal terminal, const Freshness& f = Freshness());

// ---- front-panel changes ----------------------------------------------------------------------

enum class PanelChange : uint8_t { none, output_on, output_off, v_set, i_set };

struct FrontPanel {
  PanelChange kind = PanelChange::none;
  char text[160] = {};
};

// Setpoints or the output changed between two status reads with no write from the controller in
// between (the caller checks that): the first change found, with a sentence. Values that were not
// known in either read are no change.
FrontPanel detect_front_panel(const SupplyState& prev, const SupplyState& now);

// Whether an engine that owns the output should see the change as a front-panel change. The
// output going off is not one: the supply's own battery cut-off or protection switches it off,
// and the charger decides about an output that went off itself (done by the supply's cut-off, or
// aborted with output_off). A changed setpoint, or the output switched on, is.
bool front_panel_counts_for_engine(PanelChange kind);

// ---- the supply -------------------------------------------------------------------------------

// SupplyCaps for a model and the limits in force (guard): V/I max = min(limit, model rating),
// the register steps of the model (range models: the coarser range), the power available =
// power_cap (min of P max and the input budget). Measurement floor and accuracies keep the RD6024
// values (docs/hardware/rd6024.md); for other models they are conservative until measured.
SupplyCaps supply_caps(const Model& model, const Limits& limits, float power_cap_w);

// M0's ceilings, as PUT /api/protection: OVP up to v_max x 62/60, OCP up to i_max x 1.05.
float ovp_ceiling(const Model& model);
float ocp_ceiling(const Model& model);

// ---- the backstop -----------------------------------------------------------------------------

enum BackstopItem : uint8_t {
  kBackstopMaxPower = 1u << 0,       // "max_power_w"
  kBackstopCutoffCurrent = 1u << 1,  // "cutoff_current_a"
  kBackstopCutoffTemp = 1u << 2,     // "cutoff_temp_c"
};

struct BackstopWrite {
  std::optional<float> ovp_v;  // to write to M0 OVP (register 82); clamped to the ceiling
  std::optional<float> ocp_a;  // to write to M0 OCP (register 83); clamped to the ceiling
  uint8_t not_set = 0;         // BackstopItem bits: wanted, but the register is not known yet
};

// What of `b` the controller writes. OVP and OCP (registers 82/83, known) are written, clamped
// down to the model's ceilings (stricter is safe). The supply's Max Power, battery cut-off
// current and cut-off temperature have registers that phase 0 has not found yet: they are never
// written to a guessed register, and are reported in not_set instead:
//  - max_power_w always (the engine always wants it);
//  - cutoff_current_a always (a value, or "the supply's lowest value" when nullopt);
//  - cutoff_temp_c when the engine gives one (battery terminal only).
BackstopWrite plan_backstop(const Backstop& b, float ovp_max_v, float ocp_max_a);

// The names of the not_set bits, in the order of api.md; returns how many were written to out.
size_t backstop_not_set_names(uint8_t not_set, const char** out, size_t max);

// ---- applying a command ------------------------------------------------------------------------

// The part of a command's setpoints that differs from what is in effect (`current`: the last
// read overlaid with accepted writes): a field equal within half a register step is dropped, so
// an unchanged setpoint is not written again. A field whose current value is not known is kept.
// A command that switches the output off gives only "off": the voltage and current are left as
// they are (the engine ends there, and an off-only request passes every check).
Setpoints changed_setpoints(const Setpoints& want, const Setpoints& current, float v_step, float i_step);

// True for a request that only switches the output off (always allowed, also while STOP is
// latched and whoever owns the output).
bool off_only(const Setpoints& s);

// A write the charge session depends on: the setpoints and the output (registers 8..19) or M0's
// OVP/OCP (82/83). A failed write of these ends a running charge; other failed writes (clock,
// settings, presets) do not (a queue they cancel is caught by the read-back comparison).
bool charge_relevant_write(uint16_t start, uint16_t count);

// A write of the supply's clock (48..53) and nothing else: no other write depends on it, so when it
// fails, the writes queued after it still go out.
bool clock_only_write(uint16_t start, uint16_t count);

// True when any limit in force is lower after than before (a raise, a removed limit or an unchanged
// one is not).
bool limits_lowered(const Limits& before, const Limits& after);

// ---- API names --------------------------------------------------------------------------------

// "check", "precharge", "cc", "cv", "equalize", "float", "top_off", "trickle", "stage", "done",
// "aborted"; "idle" for no session.
const char* phase_key(ChargePhase phase);
// "running", "done", "aborted"; "none" for no session.
const char* outcome_key(ChargeOutcome outcome);

// ---- the session summary ----------------------------------------------------------------------

// <session> of api.md. Unknown values are empty (or 0 for the wall times: the clock was not set).
struct SessionSummary {
  int64_t started_unix_ms = 0;  // 0 = not known
  int64_t ended_unix_ms = 0;    // 0 = not known
  int64_t duration_ms = 0;
  char profile_id[kProfileIdSize] = {};
  ChargeOutcome outcome = ChargeOutcome::none;
  DoneReason done = DoneReason::none;
  AbortReason abort = AbortReason::none;
  char text[160] = {};
  float ah = 0;
  float wh = 0;
  std::optional<float> v_start;
  std::optional<float> v_end;
  std::optional<float> soc_start;
  std::optional<float> ir_ohm;
  std::optional<float> ir_unc_ohm;
  float i_charge = 0;
  float v_final = 0;
  std::optional<float> temp_max;
};

// What a session's summary needs beyond the engine's status. A plain, trivially copyable struct,
// so the firmware stores it next to the SessionState for a resume (NaN = not known).
class SessionTracker {
 public:
  static constexpr uint16_t kVersion = 1;

  // At the start: the wall time (0 = clock not set), the profile and the resting voltage.
  void begin(int64_t start_unix_ms, const char* profile_id, std::optional<float> v_start);
  // Every tick: the last valid voltage and the highest probe temperature.
  void observe(const Measurement& m);
  // After a resume, the start time can still be filled in once the clock is known.
  bool active() const { return active_; }
  // The summary when the session ended (`status` is the engine's last status, `end_unix_ms` the
  // wall time now, 0 = not set). A start time that was not known is worked out from the end time
  // and the session's length.
  SessionSummary finish(const ChargeStatus& status, int64_t end_unix_ms) const;
  void clear() { *this = SessionTracker(); }

  int64_t start_unix_ms() const { return start_unix_ms_; }
  std::optional<float> v_start() const;
  std::optional<float> v_end() const;
  std::optional<float> temp_max() const;
  const char* profile_id() const { return profile_id_; }

 private:
  uint16_t version_ = kVersion;
  bool active_ = false;
  int64_t start_unix_ms_ = 0;
  char profile_id_[kProfileIdSize] = {};
  float v_start_ = NAN;
  float v_end_ = NAN;
  float temp_max_ = NAN;
};
static_assert(std::is_trivially_copyable<SessionTracker>::value, "SessionTracker is stored as a blob");

// The status of a stored session that is not continued (a refused resume): what the session had
// counted when it was saved, ended as aborted with `reason` and `text`. For its summary.
ChargeStatus status_from_saved(const SessionState& saved, AbortReason reason, const char* text);

// ---- resume after a reboot ----------------------------------------------------------------------

enum class ResumeStep : uint8_t {
  wait,    // not yet: the wall clock or the first readings are still to come
  refuse,  // the session cannot continue: `text` says why; the output goes off
  resume,  // call Charger::resume() with off_ms
};

struct ResumeInputs {
  int64_t saved_unix_ms = 0;  // wall time of the last save (0 = the clock was not set then)
  int64_t now_unix_ms = 0;    // wall time now (0 = not set yet)
  int64_t uptime_ms = 0;      // since this boot
  bool readings_ready = false;  // a fresh status and battery reading of the supply exist
  int64_t wait_ms = 60000;    // how long after the boot the clock and the readings may take
};

struct ResumeDecision {
  ResumeStep step = ResumeStep::wait;
  std::optional<int64_t> off_ms;  // for resume: the time since the last save
  char text[160] = {};            // for refuse
};

// api.md: a session continues only when the wall clock was set before the reboot and again within
// 60 s after it. The time off is measured from the last save on the wall clock (saves come at
// least every 5 min, so this errs long: a resume is refused rather than continued blindly). The
// readings may take up to the same 60 s; after that the engine's resume() decides on what there
// is (and refuses when the supply does not answer).
ResumeDecision decide_resume(const ResumeInputs& in);

// ---- wall time ----------------------------------------------------------------------------------

// "2026-12-18T10:00:00Z", also with fractions of a second and a "+01:00" / "-05:30" offset (as
// browsers send it) -> Unix milliseconds. nullopt for anything else (also a date without a time
// or without a zone: the time would be ambiguous).
std::optional<int64_t> parse_utc_iso8601(const char* text);

}  // namespace rdc
