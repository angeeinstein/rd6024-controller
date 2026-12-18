#include "charger.h"

#include <cmath>
#include <cstring>
#include <new>

#include "events.h"  // copy_text
#include "text_buf.h"

namespace rdc {

namespace {

constexpr int64_t kEndHoldMs = 30000;     // the current must be below the end for this long in the phase
constexpr int64_t kCapHoldMs = 30000;     // nickel: CV at the cap this long ends the charge
constexpr int64_t kIrSettleMs = 20000;    // IR: this long in CC before the first step
constexpr int64_t kIrStepMs = 2000;       // IR: the step lasts 2 s
constexpr int64_t kIrGiveUpMs = 8000;     // IR: the step did not show by then: give up this one
constexpr int64_t kIrRecoverMs = 30000;   // IR: the voltage settles this long after the step; nickel
                                          // end detection ignores it (it would look like -dV)
constexpr float kNothingSocBelow = 0.8f;   // done with < 1 % of the capacity from below 80 % ...
constexpr float kNothingAhFraction = 0.01f; // ... means nothing is connected
constexpr int64_t kGapMs = 3000;          // samples further apart count the higher current (Ah)
constexpr int64_t kStepWindowMs = 3000;   // a lowered setpoint counts as the old one this long
constexpr int64_t kFloatCcWarnMs = 30 * 60 * 1000;
constexpr float kFilterTauMs = 20000.0f;  // current and voltage filters
constexpr size_t kRiseMinutes = 5;        // temperature-rise abort window
constexpr size_t kDtdtMinutes = 3;        // nickel dT/dt window
constexpr size_t kPlateauMinutes = 10;    // raised-end current plateau window
constexpr float kNickelPlateauSoc = 0.8f; // zero-dV is armed from this estimated state of charge

bool finite(float x) { return std::isfinite(x); }

float round_down(float value, float step) {
  if (!(step > 0)) return value;
  const double k = std::floor(static_cast<double>(value) / static_cast<double>(step) + 1e-3);
  return static_cast<float>(k * static_cast<double>(step));
}

float round_up(float value, float step) {
  if (!(step > 0)) return value;
  const double k = std::ceil(static_cast<double>(value) / static_cast<double>(step) - 1e-3);
  return static_cast<float>(k * static_cast<double>(step));
}

bool is_multi_cell_unbalanced_family(ChemFamily f) {
  return f == ChemFamily::lithium || f == ChemFamily::sodium || f == ChemFamily::capacitor;
}

// "4 cells of NMC"
TextBuf& cells_of(TextBuf& t, uint16_t n, const Profile& p) {
  t.i(n).s(n == 1 ? " cell of " : " cells of ").s(p.chemistry);
  return t;
}

TextBuf& fits(TextBuf& t, const CellCountRange& r, const Profile& p) {
  if (r.empty()) return t.s(" No number of ").s(p.chemistry).s(" cells fits this voltage.");
  t.s(" It fits ");
  if (r.min == r.max)
    t.i(r.min);
  else
    t.i(r.min).s(" to ").i(r.max);
  return t.s(r.max == 1 ? " cell." : " cells.");
}

float clampf(float x, float lo, float hi) { return x < lo ? lo : (x > hi ? hi : x); }

}  // namespace

// ------------------------------------------------------------------------------------------
// Names
// ------------------------------------------------------------------------------------------

const char* phase_name(ChargePhase phase, ChargeMethod method) {
  switch (phase) {
    case ChargePhase::idle: return "idle";
    case ChargePhase::check: return "check";
    case ChargePhase::precharge: return "precharge";
    case ChargePhase::cc:
      return method == ChargeMethod::lead ? "bulk" : "constant current";
    case ChargePhase::cv:
      return method == ChargeMethod::lead ? "absorption" : "constant voltage";
    case ChargePhase::equalize: return "equalize";
    case ChargePhase::float_charge: return "float";
    case ChargePhase::top_off: return "top-off";
    case ChargePhase::trickle: return "trickle";
    case ChargePhase::stage: return "stage";
    case ChargePhase::done: return "done";
    case ChargePhase::aborted: return "aborted";
  }
  return "?";
}

const char* done_reason_name(DoneReason r) {
  switch (r) {
    case DoneReason::none: return "none";
    case DoneReason::current: return "current";
    case DoneReason::current_floor: return "current_floor";
    case DoneReason::current_plateau: return "current_plateau";
    case DoneReason::supply_cutoff: return "supply_cutoff";
    case DoneReason::minus_dv: return "minus_dv";
    case DoneReason::zero_dv: return "zero_dv";
    case DoneReason::dtdt: return "dtdt";
    case DoneReason::voltage_cap: return "voltage_cap";
    case DoneReason::timer: return "timer";
    case DoneReason::stages: return "stages";
  }
  return "?";
}

const char* abort_reason_name(AbortReason r) {
  switch (r) {
    case AbortReason::none: return "none";
    case AbortReason::stop: return "stop";
    case AbortReason::over_voltage: return "over_voltage";
    case AbortReason::over_current: return "over_current";
    case AbortReason::over_temperature: return "over_temperature";
    case AbortReason::under_temperature: return "under_temperature";
    case AbortReason::temperature_rise: return "temperature_rise";
    case AbortReason::max_time: return "max_time";
    case AbortReason::max_ah: return "max_ah";
    case AbortReason::battery_removed: return "battery_removed";
    case AbortReason::link_lost: return "link_lost";
    case AbortReason::probe_lost: return "probe_lost";
    case AbortReason::front_panel: return "front_panel";
    case AbortReason::protection: return "protection";
    case AbortReason::output_off: return "output_off";
    case AbortReason::precharge_timeout: return "precharge_timeout";
    case AbortReason::resume_refused: return "resume_refused";
    case AbortReason::external: return "external";
  }
  return "?";
}

CellCountRange plausible_cell_counts(float v, const Profile& p, const SupplyCaps& supply) {
  CellCountRange r;
  if (!finite(v) || v < 0 || !(p.cell.full_v > 0)) return r;  // empty
  const float acc = supply.v_acc.of(v);
  const float vmax_cell = max_setpoint_v_cell(p, false);
  long n_max = vmax_cell > 0 ? static_cast<long>(std::floor((supply.v_max + 1e-4f) / vmax_cell)) : 0;
  if (p.cell.floor_v > 0) {
    const long by_floor = static_cast<long>(std::floor((v + acc) / p.cell.floor_v));
    if (by_floor < n_max) n_max = by_floor;
  }
  long n_min = static_cast<long>(std::ceil((v - acc) / p.cell.full_v - 1e-6f));
  if (n_min < 1) n_min = 1;
  if (n_max > 65535) n_max = 65535;
  r.min = static_cast<uint16_t>(n_min > 65535 ? 65535 : n_min);
  r.max = static_cast<uint16_t>(n_max < 0 ? 0 : n_max);
  return r;
}

// ------------------------------------------------------------------------------------------
// Plan: currents, end current, voltages, limits
// ------------------------------------------------------------------------------------------

struct Charger::Plan {
  float i_charge = 0;
  float i_limit = 0;  // the highest current any phase may use
  float v_final = 0;
  float v_max_session = 0;
  float term_true = 0;
  float term_a = 0;
  bool term_raised = false;
  float v_abort = 0;
  float ah_limit = 0;
  int64_t time_limit_ms = 0;
  bool nickel_slow = false;
  bool minus_dv_usable = false;
  int64_t finish_by_el = -1;
};

namespace {

void add_note(CheckResult& r, const char* text) {
  if (r.note_count >= r.notes.size()) return;
  copy_text(r.notes[r.note_count].data(), r.notes[r.note_count].size(), text);
  ++r.note_count;
}

}  // namespace

bool Charger::make_plan(int64_t now_ms, const Battery& b, const Profile& p, const ChargeOptions& o,
                        std::optional<float> soc, CheckResult& r, Plan& plan) const {
  TextBuf msg(r.message, sizeof r.message);
  char note[160];
  const uint16_t n = b.cells;
  const float cap = b.capacity_ah;
  const SupplyCaps& s = o.supply;

  plan.v_final = n * final_v_cell(p, o.storage);
  plan.v_max_session = n * max_setpoint_v_cell(p, o.equalize);

  // The highest current the profile and the battery allow.
  float hard = p.current.max_c * cap;
  if (p.current.max_a) hard = std::fmin(hard, *p.current.max_a);
  if (b.max_charge_a) hard = std::fmin(hard, *b.max_charge_a);

  if (o.current_a && (!finite(*o.current_a) || *o.current_a <= 0)) {
    msg.s("The charge current must be a number above 0 A.");
    return false;
  }
  if (o.current_a && *o.current_a > hard * 1.0001f) {
    msg.s("The charge current of ").n(*o.current_a).s(" A is above what the profile and the battery allow (").f(hard, 2).s(" A).");
    return false;
  }
  float i = o.current_a ? *o.current_a : std::fmin(p.current.charge_c * cap, hard);

  // Nickel: faster than C/10 needs the probe.
  const float slow_limit = p.nickel.probe_required_above_c * cap;
  float limit = hard;
  if (p.method == ChargeMethod::nickel && !b.temp_probe) {
    limit = std::fmin(limit, slow_limit);
    if (i > slow_limit * 1.0001f) {
      if (o.current_a) {
        msg.s("Charging ").s(p.chemistry).s(" faster than C/").i(std::lround(1.0f / p.nickel.probe_required_above_c))
            .s(" (").f(slow_limit, 2).s(" A) needs the temperature probe on the battery: a constant current does not stop by itself.");
        return false;
      }
      i = slow_limit;
      TextBuf(note, sizeof note).s("No temperature probe: the charge runs at C/").i(std::lround(1.0f / p.nickel.probe_required_above_c))
          .s(" (").f(i, 2).s(" A) and ends by the timer. Put the probe on the battery for a fast charge.");
      add_note(r, note);
    }
  }

  // "Finish by": the current from the time left and the charge needed.
  if (o.finish_by_ms) {
    if (p.method == ChargeMethod::stages) {
      msg.s("\"Finish by\" is not available for a stage list: its stages set their own currents.");
      return false;
    }
    const int64_t left = *o.finish_by_ms - now_ms;
    if (left < 10 * 60 * 1000) {
      msg.s("The end time is less than 10 min away (or has passed); choose a later time.");
      return false;
    }
    const float hours = static_cast<float>(left) / 3.6e6f;
    const float soc0 = soc ? *soc : 0.0f;
    const float needed_ah = (1.0f - soc0) * cap / p.limits.coulomb_eff;
    const float k = p.method == ChargeMethod::cccv ? 1.25f : (p.method == ChargeMethod::lead ? 1.6f : 1.0f);
    float want = needed_ah * k / hours;
    // The lowest useful current: one step above twice the end current, on the step grid, so the
    // "too small for this supply" check below (end current >= half the charge current) passes.
    float lo = s.i_step;
    if (p.method == ChargeMethod::cccv)
      lo = std::fmax(lo, round_up(2.0f * std::fmax(p.cccv.term_c * cap, s.i_floor), s.i_step) + s.i_step);
    if (p.method == ChargeMethod::lead)
      lo = std::fmax(lo, round_up(2.0f * std::fmax(p.lead.absorption_end_c * cap, s.i_floor), s.i_step) + s.i_step);
    if (p.method == ChargeMethod::nickel) lo = std::fmax(lo, 0.05f * cap);
    lo = std::fmin(lo, limit);  // never above what the profile and the battery allow
    TextBuf t(note, sizeof note);
    if (want > limit) {
      const float late_h = needed_ah * k / limit - hours;
      t.s("The battery cannot be charged by then: the profile allows at most ").f(limit, 2).s(" A, so it should end about ")
          .dur_ms(static_cast<int64_t>(late_h * 3.6e6f)).s(" later.");
      want = limit;
    } else if (want < lo) {
      t.s("It will finish early: ").f(lo, 2).s(" A is the lowest useful current for this profile.");
      want = lo;
    } else {
      t.s("To finish by then, the charge runs at ").f(round_down(want, s.i_step), 2).s(" A.");
    }
    add_note(r, note);
    i = want;
    plan.finish_by_el = left;  // relative to the start; begin() keeps it as elapsed time
  }

  // The supply: current and power.
  if (i > s.i_max) {
    TextBuf(note, sizeof note).s("The supply gives at most ").n(s.i_max).s(" A; the charge runs at that current.");
    add_note(r, note);
    i = s.i_max;
  }
  if (s.p_available && plan.v_max_session > 0 && i * plan.v_max_session > *s.p_available) {
    i = *s.p_available / plan.v_max_session;
    TextBuf(note, sizeof note).s("The input power (").n(*s.p_available).s(" W) limits the charge current to ").f(round_down(i, s.i_step), 2).s(" A.");
    add_note(r, note);
  }
  i = round_down(i, s.i_step);
  if (i < s.i_step) {
    msg.s("The charge current would be below the supply's smallest step (").n(s.i_step).s(" A).");
    return false;
  }
  plan.i_charge = i;
  plan.i_limit = round_down(std::fmin(std::fmin(limit, s.i_max), s.p_available && plan.v_max_session > 0 ? *s.p_available / plan.v_max_session : s.i_max), s.i_step);
  if (plan.i_limit < i) plan.i_limit = i;

  // End current and the measurement floor.
  if (p.method == ChargeMethod::cccv || p.method == ChargeMethod::lead) {
    plan.term_true = p.method == ChargeMethod::cccv ? p.cccv.term_c * cap : p.lead.absorption_end_c * cap;
    plan.term_a = std::fmax(plan.term_true, s.i_floor);
    plan.term_raised = s.i_floor > plan.term_true * 1.0001f;
    if (plan.term_a >= 0.5f * i) {
      msg.s("This battery is too small for this supply: the charge current of ").f(i, 2)
          .s(" A is too close to the lowest current the supply measures reliably (").f(s.i_floor, 2)
          .s(" A), so the end of the charge cannot be seen. Use a smaller supply (1 mA steps) or a higher current.");
      return false;
    }
    if (plan.term_raised) {
      TextBuf(note, sizeof note).s("The supply cannot measure the profile's end current of ").n(plan.term_true)
          .s(" A reliably; the charge ends below ").f(plan.term_a, 2)
          .s(p.method == ChargeMethod::cccv ? " A, then runs an estimated time more, or ends when the current stops falling."
                                            : " A or at the absorption time.");
      add_note(r, note);
    }
  }

  plan.v_abort = n * p.cell.abort_v + s.v_acc.of(n * p.cell.abort_v);
  plan.ah_limit = p.limits.max_ah_factor * cap;
  double tl = static_cast<double>(p.limits.max_time_s) * 1000.0;
  if (p.limits.timer_factor && i > 0) {
    const double c_used = static_cast<double>(i) / static_cast<double>(cap);
    tl = std::fmin(tl, static_cast<double>(*p.limits.timer_factor) * 3.6e6 / c_used);
  }
  plan.time_limit_ms = static_cast<int64_t>(tl);
  plan.nickel_slow = p.method == ChargeMethod::nickel && i <= slow_limit * 1.0001f;
  if (p.method == ChargeMethod::nickel && p.nickel.minus_dv_v) {
    plan.minus_dv_usable = *p.nickel.minus_dv_v * n >= 2.0f * s.v_step - 1e-6f;
    if (!plan.minus_dv_usable && !plan.nickel_slow) {
      TextBuf(note, sizeof note).s("With ").i(n).s(n == 1 ? " cell" : " cells").s(", the voltage drop at full charge (")
          .n(*p.nickel.minus_dv_v * n * 1000.0f).s(" mV) is below what the supply resolves; the charge ends by zero-dV, dT/dt or the timer.");
      add_note(r, note);
    }
  }
  // A fast nickel charge (with the probe) must have an end it can see: -dV the supply resolves,
  // dT/dt, or zero-dV. The timer and the Ah limit alone are no end for a fast charge.
  if (p.method == ChargeMethod::nickel && !plan.nickel_slow && !plan.minus_dv_usable && !p.nickel.dtdt_c_per_min &&
      !p.nickel.plateau_v) {
    msg.s("A fast charge needs an end of charge the supply can see: with ").i(n).s(n == 1 ? " cell" : " cells")
        .s(" the voltage drop is too small and the profile has no dT/dt or zero-dV. Charge at C/")
        .i(std::lround(1.0f / p.nickel.probe_required_above_c)).s(" or lower.");
    return false;
  }
  return true;
}

// ------------------------------------------------------------------------------------------
// Pre-check
// ------------------------------------------------------------------------------------------

// The rules on the profile, the battery and the options alone (no measurement). Used by the
// pre-check and again by resume(), so a changed profile cannot slip past them after a reboot.
bool Charger::session_rules(const Battery& b, const Profile& p, const ChargeOptions& o, TextBuf& msg) {
  ProfileProblem problem;
  if (validate_profile(p, &problem, 1) > 0) {
    msg.s("The profile ").s(p.id).s(" is not valid: ").s(problem.text);
    return false;
  }
  if (b.cells < 1 || !(b.capacity_ah > 0) || !finite(b.capacity_ah)) {
    msg.s("The battery needs at least 1 cell in series and a capacity above 0 Ah.");
    return false;
  }
  if (b.max_charge_a && !(*b.max_charge_a > 0)) {
    msg.s("The battery's maximum charge current must be above 0 A.");
    return false;
  }
  const uint16_t n = b.cells;
  if (n > 1 && is_multi_cell_unbalanced_family(p.family) && !b.has_bms) {
    msg.s("A pack of ").i(n).s(" ").s(p.chemistry).s(" cells needs a BMS or a balancing circuit: this firmware cannot see single cells.");
    return false;
  }
  const float vmax = n * max_setpoint_v_cell(p, o.equalize);
  if (vmax > o.supply.v_max + 1e-3f) {
    cells_of(msg.s("This battery can reach ").f(vmax, 2).s(" V ("), n, p).s("), above the ").n(o.supply.v_max)
        .s(" V the supply allows. A higher battery voltage damages the supply.");
    return false;
  }
  if (o.storage && !(p.method == ChargeMethod::cccv && p.cccv.storage_v)) {
    msg.s("The profile ").s(p.id).s(" has no storage voltage.");
    return false;
  }
  if (o.equalize && !(p.method == ChargeMethod::lead && p.lead.equalize_allowed && p.lead.equalize)) {
    msg.s("The profile ").s(p.id).s(" does not allow equalizing (only flooded lead-acid batteries are equalized).");
    return false;
  }
  return true;
}

// The stored phase must exist in the profile (it may have been edited since).
bool Charger::phase_fits(const Profile& p, const ChargeOptions& o, ChargePhase phase, uint8_t stage) {
  switch (phase) {
    case ChargePhase::check: return true;
    case ChargePhase::precharge: return p.method == ChargeMethod::cccv && p.cccv.precharge.has_value();
    case ChargePhase::cc: return p.method != ChargeMethod::stages;
    case ChargePhase::cv: return p.method == ChargeMethod::cccv || p.method == ChargeMethod::lead;
    case ChargePhase::equalize: return p.method == ChargeMethod::lead && o.equalize && p.lead.equalize.has_value();
    case ChargePhase::float_charge: return p.method == ChargeMethod::lead && o.maintain;
    case ChargePhase::top_off: return p.method == ChargeMethod::nickel && p.nickel.top_off.has_value();
    case ChargePhase::trickle: return p.method == ChargeMethod::nickel && o.maintain && p.nickel.trickle_c.has_value();
    case ChargePhase::stage: return p.method == ChargeMethod::stages && stage < p.stages.count;
    default: return false;
  }
}

CheckResult Charger::precheck(int64_t now_ms, const Battery& b, const Profile& p, const ChargeOptions& o,
                              const Measurement& rest) const {
  CheckResult r;
  TextBuf msg(r.message, sizeof r.message);
  if (!session_rules(b, p, o, msg)) return r;
  const uint16_t n = b.cells;

  // The resting measurement
  if (!rest.link_ok || !rest.v || !finite(*rest.v)) {
    msg.s("No battery voltage was measured: check that the supply answers and the battery is connected.");
    return r;
  }
  if (!rest.output_on) {
    msg.s("The supply did not report whether its output is on; try again.");
    return r;
  }
  if (*rest.output_on) {
    msg.s("The output is on: the check needs the battery at rest, with the output off.");
    return r;
  }
  const float v = *rest.v;
  r.plausible = plausible_cell_counts(v, p, o.supply);
  const float acc = o.supply.v_acc.of(v);
  const float hi = n * p.cell.full_v;
  if (v > hi + acc) {
    cells_of(msg.n(v).s(" V is too high for "), n, p).s(" (at most ").f(hi, 2).s(" V at rest, ").n(p.cell.full_v).s(" V per cell).");
    fits(msg, r.plausible, p);
    return r;
  }
  const float lo = n * p.cell.floor_v;
  if (p.cell.floor_v > 0 && v < lo - acc) {
    cells_of(msg.n(v).s(" V is too low for "), n, p).s(" (at least ").f(lo, 2).s(" V, ").n(p.cell.floor_v)
        .s(" V per cell). Check the cell count; deep-discharged cells are not charged.");
    fits(msg, r.plausible, p);
    return r;
  }
  if (b.temp_probe) {
    if (!rest.temp_c || !finite(*rest.temp_c)) {
      msg.s("The battery has a temperature probe, but the supply reports no probe temperature.");
      return r;
    }
    const float t = *rest.temp_c;
    if (t < p.limits.temp_min_c || t > p.limits.temp_max_c) {
      msg.s("The battery is at ").n(t).s(" °C; this profile charges only from ").n(p.limits.temp_min_c).s(" to ")
          .n(p.limits.temp_max_c).s(" °C.");
      return r;
    }
  }
  r.soc = soc_from_ocv(p.ocv, v / n);
  if (o.storage && v >= n * *p.cccv.storage_v) {
    msg.s("The battery is already at or above the storage voltage (").n(v).s(" V, storage ").f(n * *p.cccv.storage_v, 2)
        .s(" V). This supply cannot discharge it.");
    return r;
  }

  Plan plan;
  if (!make_plan(now_ms, b, p, o, r.soc, r, plan)) return r;

  r.first_phase = ChargePhase::cc;
  if (p.method == ChargeMethod::cccv && p.cccv.precharge && v < n * p.cccv.precharge->below_v) {
    r.first_phase = ChargePhase::precharge;
    char note[160];
    TextBuf(note, sizeof note).s("Deeply discharged (").f(v / n, 2).s(" V per cell): the charge starts with a precharge at ")
        .f(std::fmax(round_down(std::fmin(p.cccv.precharge->c * b.capacity_ah, plan.i_charge), o.supply.i_step), o.supply.i_step), 2).s(" A.");
    add_note(r, note);
  }
  if (p.method == ChargeMethod::stages) r.first_phase = ChargePhase::stage;

  // Notes
  char note[160];
  if ((p.family == ChemFamily::lithium || p.family == ChemFamily::sodium) && b.capacity_ah < 3.0f) {
    add_note(r, "Small battery: a supply with 1 mA current steps (e.g. RD6006) measures the end of the charge better below about 3 Ah.");
  }
  if (o.terminal == Terminal::battery && b.has_bms)
    add_note(r, "Packs with a BMS belong on the red output terminal (the manual), not on the green battery terminal.");
  if (o.terminal == Terminal::output && !b.has_bms)
    add_note(r, "The green battery terminal adds the supply's own cut-off as a second stop; consider using it.");
  if (p.method == ChargeMethod::lead && !b.temp_probe) {
    TextBuf(note, sizeof note).s("No temperature probe: the voltages are not temperature-compensated (they are for ")
        .n(p.lead.tc_ref_c).s(" °C).");
    add_note(r, note);
  }

  r.i_charge_a = plan.i_charge;
  r.v_final_v = plan.v_final;
  r.term_a = plan.term_a;
  r.term_raised = plan.term_raised;
  r.ok = true;
  msg.s("Ready: ");
  cells_of(msg, n, p).s(", ").s(o.storage ? "to the storage voltage of " : "to ").f(plan.v_final, 2).s(" V at ").f(plan.i_charge, 2).s(" A");
  if (plan.term_a > 0) msg.s(", ending below ").f(plan.term_a, 2).s(" A");
  msg.s(".");
  if (r.soc) msg.s(" State of charge about ").i(std::lround(*r.soc * 100.0f)).s(" %.");
  return r;
}

// ------------------------------------------------------------------------------------------
// Start, stop, abort
// ------------------------------------------------------------------------------------------

void Charger::reset() {
  // In place, without a temporary copy of this large object on the (task) stack.
  this->~Charger();
  new (this) Charger();
}

void Charger::begin(int64_t now_ms, const Battery& b, const Profile& p, const ChargeOptions& o) {
  reset();
  bat_ = b;
  prof_ = p;
  opt_ = o;
  origin_ms_ = now_ms;
  outcome_ = ChargeOutcome::running;
}

void Charger::apply_plan(const Plan& plan) {
  i_charge_ = plan.i_charge;
  v_final_ = plan.v_final;
  v_max_session_ = plan.v_max_session;
  term_true_ = plan.term_true;
  term_a_ = plan.term_a;
  term_raised_ = plan.term_raised;
  v_abort_ = plan.v_abort;
  ah_limit_ = plan.ah_limit;
  time_limit_ms_ = plan.time_limit_ms;
  nickel_slow_ = plan.nickel_slow;
  minus_dv_usable_ = plan.minus_dv_usable;
  i_limit_ = plan.i_limit;
  finish_by_el_ = plan.finish_by_el;
  const SupplyCaps& s = opt_.supply;
  backstop_.max_power_w = round_up(plan.v_max_session * plan.i_limit * 1.05f + 1.0f, 1.0f);
  if (s.p_available) backstop_.max_power_w = std::fmin(backstop_.max_power_w, *s.p_available);
  backstop_.ovp_v = std::fmin(round_up(v_abort_, s.v_step), s.v_max * 1.05f);
  backstop_.ocp_a = std::fmin(round_up(plan.i_limit * 1.1f + s.i_acc.abs, s.i_step), s.i_max * 1.05f);
  backstop_.cutoff_temp_c.reset();
  if (opt_.terminal == Terminal::battery) backstop_.cutoff_temp_c = prof_.limits.temp_max_c;
}

CheckResult Charger::start(int64_t now_ms, const Battery& b, const Profile& p, const ChargeOptions& o,
                           const Measurement& rest) {
  if (outcome_ == ChargeOutcome::running) {
    CheckResult busy;
    TextBuf(busy.message, sizeof busy.message).s("A charge is running; stop it before starting another.");
    return busy;
  }
  CheckResult r = precheck(now_ms, b, p, o, rest);
  if (!r.ok) return r;
  Plan plan;
  CheckResult scratch;
  make_plan(now_ms, b, p, o, r.soc, scratch, plan);
  begin(now_ms, b, p, o);
  apply_plan(plan);
  soc_start_ = r.soc;
  // The pre-check's probe reading, so the very first lead setpoint is already compensated.
  if (b.temp_probe && rest.temp_c && finite(*rest.temp_c)) temp_c_ = *rest.temp_c;
  first_phase_ = r.first_phase;
  stage_ = 0;
  on_ = true;
  enter(0, ChargePhase::check);
  char text[128];
  TextBuf t(text, sizeof text);
  t.s("Charge started: ").s(b.name[0] ? b.name : "battery").s(", ").s(p.name).s(", ").f(i_charge_, 2).s(" A.");
  event(ChargeEventKind::info, text);
  set_targets(0);
  update_status(0, nullptr);
  build_command();
  return r;
}

ChargeCommand Charger::stop(int64_t now_ms) {
  if (outcome_ == ChargeOutcome::running) {
    finish_abort(el(now_ms), AbortReason::stop, "Stopped by STOP; the output is off.");
  } else {
    on_ = false;
    setpoints_dirty_ = true;
  }
  build_command();
  return cmd_;
}

ChargeCommand Charger::abort(int64_t now_ms, AbortReason reason, const char* text) {
  if (outcome_ == ChargeOutcome::running) finish_abort(el(now_ms), reason, text);
  build_command();
  return cmd_;
}

void Charger::event(ChargeEventKind kind, const char* text) {
  if (pending_count_ >= pending_.size()) {
    // Keep the newest: drop the oldest.
    for (size_t k = 1; k < pending_.size(); ++k) pending_[k - 1] = pending_[k];
    --pending_count_;
  }
  ChargeEvent& e = pending_[pending_count_++];
  e.kind = kind;
  copy_text(e.text, sizeof e.text, text);
}

// Called before any "charged" (done, float, equalize, top-off, trickle): almost nothing put in,
// from a battery that was far from full, means nothing is connected.
bool Charger::abort_if_nothing_connected(int64_t t) {
  if (opt_.storage || !soc_start_ || *soc_start_ >= kNothingSocBelow || ah_ >= kNothingAhFraction * bat_.capacity_ah)
    return false;
  char why[160];
  TextBuf(why, sizeof why).s("The charge ended after only ").f(ah_ * 1000.0f, 0)
      .s(" mAh, from a battery that was not full: nothing seems to be connected.");
  finish_abort(t, AbortReason::battery_removed, why);
  return true;
}

void Charger::finish_done(int64_t t, DoneReason reason, const char* text) {
  // An end by current with almost nothing put in, from a battery that was far from full: nothing
  // is connected (e.g. an empty supercapacitor terminal, where 0 V is a valid start).
  const bool by_current = reason == DoneReason::current || reason == DoneReason::current_floor ||
                          reason == DoneReason::current_plateau || reason == DoneReason::supply_cutoff ||
                          reason == DoneReason::stages || reason == DoneReason::voltage_cap;
  if (by_current && abort_if_nothing_connected(t)) return;
  ended_in_ = phase_;
  outcome_ = ChargeOutcome::done;
  done_ = reason;
  phase_ = ChargePhase::done;
  phase_start_ = t;
  on_ = false;
  charged_ = true;
  setpoints_dirty_ = true;
  ir_low_ = false;
  copy_text(status_.text, sizeof status_.text, text);
  event(ChargeEventKind::done, text);
  update_status(t, nullptr);
}

void Charger::finish_abort(int64_t t, AbortReason reason, const char* text) {
  if (phase_ != ChargePhase::aborted && phase_ != ChargePhase::done) ended_in_ = phase_;
  outcome_ = ChargeOutcome::aborted;
  abort_ = reason;
  phase_ = ChargePhase::aborted;
  phase_start_ = t;
  on_ = false;
  setpoints_dirty_ = true;
  ir_low_ = false;
  copy_text(status_.text, sizeof status_.text, text);
  event(ChargeEventKind::aborted, text);
  update_status(t, nullptr);
}

void Charger::enter(int64_t t, ChargePhase phase) {
  const bool changed = phase != phase_ || phase == ChargePhase::stage;
  phase_ = phase;
  phase_start_ = t;
  cv_ticks_ = 0;
  cv_since_ = -1;
  cap_since_ = -1;
  filt_init_ = false;
  v_filt_init_ = false;
  float_cc_since_ = -1;
  minute_mixed_ = true;
  if (phase == ChargePhase::cc) {
    // The first internal-resistance step comes after the current settles.
    if (opt_.ir_interval_ms >= 0 && next_ir_ < 0) next_ir_ = t + kIrSettleMs;
  }
  if (phase == ChargePhase::float_charge || phase == ChargePhase::trickle) charged_ = true;
  // Backstop for the phase: the supply's cut-off only where a falling current ends the phase.
  const SupplyCaps& s = opt_.supply;
  std::optional<float> cutoff;
  if (opt_.terminal == Terminal::battery) {
    if ((prof_.method == ChargeMethod::cccv &&
         (phase == ChargePhase::check || phase == ChargePhase::precharge || phase == ChargePhase::cc || phase == ChargePhase::cv)) ||
        (prof_.method == ChargeMethod::lead && !opt_.maintain && !opt_.equalize &&
         (phase == ChargePhase::check || phase == ChargePhase::cc || phase == ChargePhase::cv))) {
      cutoff = std::fmax(s.i_step, round_down(0.5f * term_true_, s.i_step));
    }
    if (prof_.method == ChargeMethod::stages && phase == ChargePhase::stage && stage_ + 1u == prof_.stages.count &&
        prof_.stages.list[stage_].end_below_c) {
      cutoff = std::fmax(s.i_step, round_down(0.5f * i_c(*prof_.stages.list[stage_].end_below_c), s.i_step));
    }
  }
  if (cutoff != backstop_.cutoff_current_a) {
    backstop_.cutoff_current_a = cutoff;
    backstop_dirty_ = true;
  }
  if (changed && phase != ChargePhase::check) {
    char text[128];
    TextBuf tb(text, sizeof text);
    if (phase == ChargePhase::stage) {
      tb.s("Stage ").i(stage_ + 1).s(" of ").i(prof_.stages.count);
      if (prof_.stages.list[stage_].name[0]) tb.s(" (").s(prof_.stages.list[stage_].name).s(")");
      tb.s(" started.");
    } else {
      tb.s("Phase: ").s(phase_name(phase, prof_.method)).s(".");
    }
    event(ChargeEventKind::phase, text);
  }
}

// ------------------------------------------------------------------------------------------
// Tick
// ------------------------------------------------------------------------------------------

ChargeCommand Charger::tick(int64_t now_ms, const Measurement& m) {
  const int64_t t = el(now_ms);
  if (outcome_ != ChargeOutcome::running) {
    build_command();
    return cmd_;
  }
  last_t_ = t;
  // The setpoints in effect during this measurement (commanded by the previous tick).
  const float v_in_effect = v_set_, i_in_effect = i_set_;
  // Missing data is never 0: without V, I or the output state the session holds (and aborts
  // after link_timeout_ms), rather than deciding on a guess.
  const bool valid = m.link_ok && m.v && m.i && m.output_on && finite(*m.v) && finite(*m.i);
  if (!valid) {
    if (missing_since_ < 0) missing_since_ = t;
    const int64_t gap = t - missing_since_;
    // The supply answers but has left battery mode (green terminal): no battery voltage, for a
    // reason of its own.
    const bool mode_off = m.battery_mode_off && m.link_ok;
    if (gap >= opt_.link_timeout_ms) {
      char text[160];
      if (mode_off) {
        TextBuf(text, sizeof text).s("The supply left battery mode: it has not seen a battery on the green terminal for ")
            .dur_ms(gap).s("; the charge stopped.");
        finish_abort(t, AbortReason::battery_removed, text);
      } else {
        TextBuf(text, sizeof text).s("No measurements from the supply for ").dur_ms(gap)
            .s("; the charge stopped. The supply keeps its safe setpoints, but switch it off if it does not answer.");
        finish_abort(t, AbortReason::link_lost, text);
      }
    } else if (mode_off) {
      TextBuf(status_.text, sizeof status_.text).s("The supply left battery mode (").dur_ms(gap)
          .s("): it does not see the battery on the green terminal.");
    } else {
      TextBuf(status_.text, sizeof status_.text).s("Waiting for measurements from the supply (").dur_ms(gap).s(").");
    }
    // The last good sample stays: integrate() bridges the gap with the higher of the two currents
    // (up to link_timeout_ms), so the Ah limit stays on the safe side.
    build_command();
    return cmd_;
  }
  missing_since_ = -1;

  if (bat_.temp_probe && m.temp_c && finite(*m.temp_c)) {
    temp_c_ = *m.temp_c;
    temp_missing_since_ = -1;
  } else if (bat_.temp_probe) {
    temp_c_.reset();
    if (temp_missing_since_ < 0) temp_missing_since_ = t;
  }

  if (!check_aborts(t, m)) {
    integrate(t, m);
    minute_log(t, m);
    // filters
    const float dt = have_last_ ? static_cast<float>(t - last_sample_t_) : 0.0f;
    const float a = dt > 0 ? dt / (kFilterTauMs + dt) : 0.0f;
    if (!filt_init_) {
      i_filt_ = *m.i;
      filt_init_ = true;
    } else {
      i_filt_ += a * (*m.i - i_filt_);
    }
    // The internal-resistance step (and a resume, which may come during one) lowers the voltage
    // for a while: keep it out of the voltage filter, and start the filter only once the voltage
    // has settled (nickel -dV would read a lowered voltage as full).
    if (!ir_low_ && t >= ir_recover_until_) {
      if (!v_filt_init_) {
        v_filt_ = *m.v;
        v_filt_init_ = true;
      } else {
        v_filt_ += a * (*m.v - v_filt_);
      }
    }
    run_phase(t, m);
    if (outcome_ == ChargeOutcome::running) {
      run_ir(t, m);
      set_targets(t);
    }
  }
  // remember this sample (for the next tick's removal check and the counting)
  have_last_ = true;
  last_v_ = *m.v;
  last_i_ = *m.i;
  last_sample_t_ = t;
  last_on_ = *m.output_on;
  last_cv_ = in_cv(m);
  last_phase_ = phase_;
  last_v_set_ = v_in_effect;
  last_i_set_ = i_in_effect;
  if (outcome_ == ChargeOutcome::running) update_status(t, &m);
  build_command();
  return cmd_;
}

bool Charger::charging_part() const {
  switch (phase_) {
    case ChargePhase::check:
    case ChargePhase::precharge:
    case ChargePhase::cc:
    case ChargePhase::cv:
    case ChargePhase::equalize:
    case ChargePhase::top_off:
    case ChargePhase::stage: return true;
    default: return false;
  }
}

bool Charger::check_aborts(int64_t t, const Measurement& m) {
  char text[160];
  TextBuf tb(text, sizeof text);
  const SupplyCaps& s = opt_.supply;
  const float v = *m.v;
  const float i = *m.i;
  const uint16_t n = bat_.cells;

  if (m.protection_tripped) {
    finish_abort(t, AbortReason::protection, "The supply's protection tripped (OVP, OCP or over-temperature); the charge stopped.");
    return true;
  }
  if (m.front_panel_change) {
    finish_abort(t, AbortReason::front_panel,
                 "The setpoints or the output were changed on the supply's front panel; the charge stopped.");
    return true;
  }

  // Voltage and temperature first: a stop with either out of range is never "charged".
  // Voltage
  if (v > v_abort_) {
    tb.s("The battery voltage of ").f(v, 2).s(" V is above the limit of ").f(v_abort_, 2).s(" V (").n(prof_.cell.abort_v)
        .s(" V per cell); the charge stopped.");
    finish_abort(t, AbortReason::over_voltage, text);
    return true;
  }

  // Temperature
  if (bat_.temp_probe) {
    if (!temp_c_) {
      if (t - temp_missing_since_ >= opt_.link_timeout_ms) {
        finish_abort(t, AbortReason::probe_lost, "The battery's temperature probe reads nothing; the charge stopped.");
        return true;
      }
    } else {
      const float tc = *temp_c_;
      if (tc > prof_.limits.temp_max_c) {
        tb.s("The battery is at ").n(tc).s(" °C, above the limit of ").n(prof_.limits.temp_max_c).s(" °C; the charge stopped.");
        finish_abort(t, AbortReason::over_temperature, text);
        return true;
      }
      if (tc < prof_.limits.temp_min_c) {
        tb.s("The battery is at ").n(tc).s(" °C, below the ").n(prof_.limits.temp_min_c)
            .s(" °C this profile charges at; the charge stopped.");
        finish_abort(t, AbortReason::under_temperature, text);
        return true;
      }
      if (prof_.limits.temp_rise_abort_c_per_min) {
        const auto t0 = minute_t(0), tk = minute_t(kRiseMinutes);
        if (t0 && tk) {
          const float rate = (*t0 - *tk) / static_cast<float>(kRiseMinutes);
          if (rate >= *prof_.limits.temp_rise_abort_c_per_min) {
            tb.s("The battery temperature rises by ").f(rate, 1).s(" °C per minute (limit ")
                .n(*prof_.limits.temp_rise_abort_c_per_min).s("); the charge stopped.");
            finish_abort(t, AbortReason::temperature_rise, text);
            return true;
          }
        }
      }
    }
  }

  // Output state (tick() holds the session while it is unknown)
  const bool out_on = *m.output_on;
  if (phase_ == ChargePhase::check) {
    if (!out_on && t - phase_start_ >= opt_.settle_ms) {
      tb.s("The output did not switch on within ").dur_ms(opt_.settle_ms).s("; the charge stopped.");
      finish_abort(t, AbortReason::output_off, text);
      return true;
    }
  } else if (on_ && !out_on && output_seen_on_) {
    const bool end_phase = phase_ == ChargePhase::cv || phase_ == ChargePhase::stage;
    // Only when the last sample was in CV, at the voltage: a low current in CC (a power limit)
    // before the output went off says nothing about a full battery.
    if (opt_.terminal == Terminal::battery && backstop_.cutoff_current_a && end_phase && have_last_ && last_cv_ &&
        last_i_ <= 2.0f * *backstop_.cutoff_current_a + s.i_acc.abs) {
      tb.s("Charged: the supply's own cut-off ended the charge at about ").f(last_i_, 2).s(" A.");
      finish_done(t, DoneReason::supply_cutoff, text);
      return true;
    }
    finish_abort(t, AbortReason::output_off,
                 "The output went off without a command from the charger (front panel, the supply's battery cut-off or a protection).");
    return true;
  }

  // Current above the setpoint
  if (out_on) {
    const float i_ref = (t - i_set_changed_ < kStepWindowMs) ? std::fmax(i_set_, i_set_prev_) : i_set_;
    const float i_max_ok = i_ref * 1.1f + s.i_acc.of(i_ref);
    if (i > i_max_ok) {
      tb.s("The current of ").f(i, 2).s(" A is above the setpoint of ").f(i_ref, 2).s(" A; the charge stopped.");
      finish_abort(t, AbortReason::over_current, text);
      return true;
    }
  }

  // Battery removed: the voltage jumps to the setpoint and the current collapses, with no
  // change of setpoints or phase by the charger in between.
  if (have_last_ && out_on && last_on_ && phase_ == last_phase_ && v_set_ == last_v_set_ && i_set_ == last_i_set_ &&
      phase_ != ChargePhase::check && t - i_set_changed_ >= kStepWindowMs) {
    const float tol = s.v_acc.of(v_set_) + 2.0f * s.v_step;
    const bool at_setpoint = v >= v_set_ - tol;
    const bool jump = v - last_v_ > std::fmax(0.03f * v_set_, 5.0f * s.v_step);
    const bool collapsed = i < s.i_floor && i < 0.2f * last_i_ && last_i_ >= 2.0f * s.i_floor;
    if (at_setpoint && i < s.i_floor && (jump || (collapsed && prof_.family != ChemFamily::capacitor))) {
      tb.s("The battery seems to be disconnected: the voltage is at the setpoint (").f(v, 2)
          .s(" V) with no current; the charge stopped.");
      finish_abort(t, AbortReason::battery_removed, text);
      return true;
    }
  }

  // Time and charge
  if (charging_part() && t >= time_limit_ms_ && !(nickel_slow_ && phase_ == ChargePhase::cc)) {
    tb.s("The charge took longer than its limit of ").dur_ms(time_limit_ms_).s("; it stopped.");
    finish_abort(t, AbortReason::max_time, text);
    return true;
  }
  if (charging_part() && ah_ > ah_limit_) {
    tb.s("The charge reached ").f(ah_, 2).s(" Ah, above the limit of ").f(ah_limit_, 2).s(" Ah (")
        .n(prof_.limits.max_ah_factor).s(" x capacity); it stopped.");
    finish_abort(t, AbortReason::max_ah, text);
    return true;
  }
  (void)n;
  return false;
}

void Charger::integrate(int64_t t, const Measurement& m) {
  if (have_last_ && *m.output_on && last_on_) {
    const int64_t dt = t - last_sample_t_;
    if (dt > 0 && dt <= opt_.link_timeout_ms) {
      const double h = static_cast<double>(dt) / 3.6e6;
      const double i0 = last_i_, i1 = *m.i, p0 = static_cast<double>(last_v_) * last_i_, p1 = static_cast<double>(*m.v) * *m.i;
      if (dt <= kGapMs) {  // trapezoid between neighbouring samples
        ah_ += static_cast<float>((i0 + i1) * 0.5 * h);
        wh_ += static_cast<float>((p0 + p1) * 0.5 * h);
      } else {  // across missing samples: the higher one, so the count errs high (Ah limit)
        ah_ += static_cast<float>(std::fmax(i0, i1) * h);
        wh_ += static_cast<float>(std::fmax(p0, p1) * h);
      }
    }
  }
}

// ------------------------------------------------------------------------------------------
// Minute log: averages of complete minutes for rates (dT/dt, plateaus, tau)
// ------------------------------------------------------------------------------------------

void Charger::minute_log(int64_t t, const Measurement& m) {
  const int64_t idx = t / 60000;
  if (minute_index_ < 0) minute_index_ = idx;
  if (idx != minute_index_) {
    if (n_vi_ > 0) {
      MinuteAvg a;
      a.v = static_cast<float>(sum_v_ / n_vi_);
      a.i = static_cast<float>(sum_i_ / n_vi_);
      a.t = n_t_ > 0 ? static_cast<float>(sum_t_ / n_t_) : NAN;
      a.phase = minute_mixed_ ? ChargePhase::idle : phase_;
      a.stage = stage_;
      minute_head_ = (minute_head_ + 1) % kMinutes;
      minutes_[minute_head_] = a;
      if (minute_count_ < kMinutes) ++minute_count_;
    }
    sum_v_ = sum_i_ = sum_t_ = 0;
    n_vi_ = n_t_ = 0;
    minute_index_ = idx;
    minute_mixed_ = false;
  }
  sum_v_ += *m.v;
  sum_i_ += *m.i;
  ++n_vi_;
  if (temp_c_) {
    sum_t_ += *temp_c_;
    ++n_t_;
  }
}

std::optional<float> Charger::minute_v(size_t ago) const {
  if (ago >= minute_count_) return std::nullopt;
  return minutes_[(minute_head_ + kMinutes - ago) % kMinutes].v;
}
std::optional<float> Charger::minute_i(size_t ago) const {
  if (ago >= minute_count_) return std::nullopt;
  return minutes_[(minute_head_ + kMinutes - ago) % kMinutes].i;
}
std::optional<float> Charger::minute_t(size_t ago) const {
  if (ago >= minute_count_) return std::nullopt;
  const float x = minutes_[(minute_head_ + kMinutes - ago) % kMinutes].t;
  if (!finite(x)) return std::nullopt;
  return x;
}

size_t Charger::minutes_in_phase() const {
  size_t k = 0;
  while (k < minute_count_) {
    const MinuteAvg& a = minutes_[(minute_head_ + kMinutes - k) % kMinutes];
    if (a.phase != phase_ || a.stage != stage_) break;
    ++k;
  }
  return k;
}

std::optional<float> Charger::tau_ms_cv() const {
  const size_t have = minutes_in_phase();
  if (have < 4) return std::nullopt;
  const size_t k = have - 1 < 10 ? have - 1 : 10;
  const auto i0 = minute_i(0), ik = minute_i(k);
  if (!i0 || !ik || !(*i0 > 0) || !(*ik > *i0 * 1.02f)) return std::nullopt;
  return static_cast<float>(k) * 60000.0f / std::log(*ik / *i0);
}

// ------------------------------------------------------------------------------------------
// Phases
// ------------------------------------------------------------------------------------------

float Charger::lead_comp_cell(float v_ref_cell) const {
  if (prof_.method != ChargeMethod::lead || !bat_.temp_probe || !temp_c_) return v_ref_cell;
  const LeadSpec& l = prof_.lead;
  const float tc = clampf(*temp_c_, l.tc_min_c, l.tc_max_c);
  return v_ref_cell + l.tc_v_per_c * (tc - l.tc_ref_c);
}

// CV from the supply's flag, or, when the flag is missing, from the voltage at the setpoint.
bool Charger::in_cv(const Measurement& m) const {
  if (m.mode) return *m.mode == OutputMode::cv;
  const SupplyCaps& s = opt_.supply;
  return *m.v >= v_set_ - (s.v_acc.of(v_set_) + 2.0f * s.v_step);
}

void Charger::run_phase(int64_t t, const Measurement& m) {
  char text[160];
  TextBuf tb(text, sizeof text);
  const SupplyCaps& s = opt_.supply;
  const uint16_t n = bat_.cells;
  const float v = *m.v;
  const float i = *m.i;
  const int64_t ph = t - phase_start_;
  const bool cv_mode = in_cv(m);
  const bool out_on = *m.output_on;

  switch (phase_) {
    case ChargePhase::check:
      if (out_on) {
        output_seen_on_ = true;
        if (first_phase_ == ChargePhase::stage) stage_ = 0;
        enter(t, first_phase_);
      }
      return;

    case ChargePhase::precharge: {
      const Precharge& q = *prof_.cccv.precharge;
      if (v_filt_init_ && v_filt_ >= n * q.below_v && ph >= 10000) {
        enter(t, ChargePhase::cc);
        return;
      }
      if (ph >= static_cast<int64_t>(q.max_s * 1000.0f)) {
        tb.s("The battery did not recover above ").f(n * q.below_v, 2).s(" V in ").dur_ms(ph)
            .s(" of precharge; it may be damaged. The charge stopped.");
        finish_abort(t, AbortReason::precharge_timeout, text);
      }
      return;
    }

    case ChargePhase::cc: {
      if (prof_.method == ChargeMethod::nickel) {
        run_nickel_cc(t, m);
        return;
      }
      if (ir_low_) return;  // the IR step holds the supply in CC on purpose
      if (cv_mode && i < 0.98f * i_set_ && ph >= 3000)
        ++cv_ticks_;
      else
        cv_ticks_ = 0;
      if (cv_ticks_ >= 2) enter(t, ChargePhase::cv);
      return;
    }

    case ChargePhase::cv: {
      // How long the supply has held CV without a break (the plateau needs it for its window).
      if (cv_mode) {
        if (cv_since_ < 0) cv_since_ = t;
      } else {
        cv_since_ = -1;
      }
      // Only while the supply holds the voltage: a current that falls in CC (a power or input
      // limit) says nothing about the battery being full.
      const bool below = ph >= kEndHoldMs && cv_mode && i_filt_ < term_a_ && i < term_a_;
      if (prof_.method == ChargeMethod::lead) {
        const bool timed = ph >= static_cast<int64_t>(prof_.lead.absorption_max_s * 1000.0f);
        if (below || timed) {
          if (abort_if_nothing_connected(t)) return;
          if (opt_.equalize) {
            enter(t, ChargePhase::equalize);
          } else if (opt_.maintain) {
            event(ChargeEventKind::info, below ? "Charged: absorption ended by the current. Float follows."
                                               : "Charged: absorption ended by its time. Float follows.");
            enter(t, ChargePhase::float_charge);
          } else {
            tb.s(below ? "Charged: the absorption current fell below " : "Charged: the absorption time of ");
            if (below)
              tb.f(term_a_, 2).s(" A.");
            else
              tb.dur_ms(ph).s(" ran out.");
            finish_done(t, below ? DoneReason::current : DoneReason::timer, text);
          }
        }
        return;
      }
      // cccv
      if (!term_raised_) {
        if (below) {
          tb.s(opt_.storage ? "Storage voltage reached: " : "Charged: ").s("the current fell below ").f(term_a_, 2).s(" A at ")
              .f(v_set_, 2).s(" V.");
          finish_done(t, DoneReason::current, text);
        }
        return;
      }
      if (floor_reached_ < 0 && below) {
        floor_reached_ = t;
        // Time constant of the falling current: from the last minutes, or, when the current
        // fell this fast, from the time since the start of the phase.
        std::optional<float> tau = tau_ms_cv();
        if (!tau && ph > 0 && i_charge_ > term_a_) tau = static_cast<float>(ph) / std::log(i_charge_ / term_a_);
        const float ratio = term_true_ > 0 ? term_a_ / term_true_ : 1.0f;
        float extra = tau ? *tau * std::log(ratio) : 0.5f * static_cast<float>(opt_.floor_extra_max_ms);
        extra = clampf(extra, 0.0f, static_cast<float>(opt_.floor_extra_max_ms));
        floor_extra_ms_ = static_cast<int64_t>(extra);
        tb.s("The current is below ").f(term_a_, 2).s(" A; charging ").dur_ms(floor_extra_ms_)
            .s(" more (estimated time to reach ").n(term_true_).s(" A, which the supply cannot measure).");
        event(ChargeEventKind::info, text);
        return;
      }
      // The estimate holds only for a current that keeps falling in CV. When the supply leaves CV
      // or the current rises past the end again (a load came on), start over.
      if (floor_reached_ >= 0 && (!cv_mode || (i_filt_ >= term_a_ && i >= term_a_))) {
        floor_reached_ = -1;
        floor_extra_ms_ = 0;
        event(ChargeEventKind::info, "The current rose again; the end of the charge is decided anew.");
        return;
      }
      if (floor_reached_ >= 0 && t - floor_reached_ >= floor_extra_ms_) {
        tb.s("Charged: the current fell below ").f(term_a_, 2).s(" A, then the estimated time to reach ").n(term_true_)
            .s(" A ran out.");
        finish_done(t, DoneReason::current_floor, text);
        return;
      }
      // Current plateau: no longer falling, near the floor.
      // Only over a window the supply spent entirely in CV: a flat current in CC is a limit.
      if (cv_mode && cv_since_ >= 0 && t - cv_since_ >= static_cast<int64_t>(kPlateauMinutes + 1) * 60000 &&
          minutes_in_phase() > kPlateauMinutes) {
        const auto i0 = minute_i(0), ik = minute_i(kPlateauMinutes);
        // The minute averages lag: the live and filtered currents must be near the floor too, and
        // not rising above the last minute (a load that just came on).
        const bool live_ok = i < 2.0f * term_a_ && i_filt_ < 2.0f * term_a_ &&
                             i0 && i <= *i0 + std::fmax(0.05f * *i0, 2.0f * s.i_step);
        if (live_ok && ik && *i0 < 2.0f * term_a_ && *i0 >= *ik - std::fmax(0.02f * *ik, s.i_step)) {
          tb.s("Charged: the current stopped falling at ").f(*i0, 2).s(" A, near what the supply measures reliably.");
          finish_done(t, DoneReason::current_plateau, text);
        }
      }
      return;
    }

    case ChargePhase::equalize:
      if (ph >= static_cast<int64_t>(prof_.lead.equalize->max_s * 1000.0f)) {
        if (opt_.maintain) {
          event(ChargeEventKind::info, "Charged and equalized. Float follows.");
          enter(t, ChargePhase::float_charge);
        } else {
          finish_done(t, DoneReason::timer, "Charged and equalized.");
        }
      }
      return;

    case ChargePhase::float_charge:
      if (!cv_mode) {
        if (float_cc_since_ < 0) float_cc_since_ = t;
        if (!float_cc_warned_ && t - float_cc_since_ >= kFloatCcWarnMs) {
          float_cc_warned_ = true;
          tb.s("The float current stays at its limit of ").f(i_set_, 2)
              .s(" A: a load on the battery, or a damaged cell. Check the battery.");
          event(ChargeEventKind::warning, text);
        }
      } else {
        float_cc_since_ = -1;
      }
      return;

    case ChargePhase::top_off:
      if (ph >= static_cast<int64_t>(prof_.nickel.top_off->time_s * 1000.0f)) nickel_after_full(t, false);
      return;

    case ChargePhase::trickle: return;

    case ChargePhase::stage: {
      const Stage& st = prof_.stages.list[stage_];
      bool end = false;
      if (st.end_below_c) {
        const float thr = std::fmax(i_c(*st.end_below_c), s.i_floor);
        // Only in CV: a current below the end in CC (the supply's or the power budget's limit)
        // says nothing about the battery being full.
        end = end || (ph >= kEndHoldMs && cv_mode && i_filt_ < thr && i < thr);
      }
      if (st.end_time_s) end = end || ph >= static_cast<int64_t>(*st.end_time_s * 1000.0f);
      if (st.end_v) {
        if (v >= n * *st.end_v)
          ++cv_ticks_;
        else
          cv_ticks_ = 0;
        end = end || cv_ticks_ >= 2;
      }
      if (end) {
        if (stage_ + 1u < prof_.stages.count) {
          ++stage_;
          enter(t, ChargePhase::stage);
        } else {
          tb.s("Charged: the last stage (").i(prof_.stages.count).s(" of ").i(prof_.stages.count).s(") ended.");
          finish_done(t, DoneReason::stages, text);
        }
      }
      return;
    }

    default: return;
  }
}

void Charger::run_nickel_cc(int64_t t, const Measurement& m) {
  const NickelSpec& k = prof_.nickel;
  const uint16_t n = bat_.cells;
  const int64_t ph = t - phase_start_;
  if (nickel_slow_ && t >= time_limit_ms_) {
    nickel_full(t, DoneReason::timer);
    return;
  }
  if (in_cv(m)) {
    if (cap_since_ < 0) cap_since_ = t;
    if (t - cap_since_ >= kCapHoldMs) {
      nickel_full(t, DoneReason::voltage_cap);
      return;
    }
  } else {
    cap_since_ = -1;
  }
  if (ph < static_cast<int64_t>(k.holdoff_s * 1000.0f) || ir_low_ || t < ir_recover_until_ || !v_filt_init_) return;
  if (!finite(v_peak_) || v_filt_ > v_peak_) v_peak_ = v_filt_;
  if (minus_dv_usable_ && v_peak_ - v_filt_ >= *k.minus_dv_v * n) {
    nickel_full(t, DoneReason::minus_dv);
    return;
  }
  if (k.dtdt_c_per_min && bat_.temp_probe && minutes_in_phase() > kDtdtMinutes) {
    const auto t0 = minute_t(0), tk = minute_t(kDtdtMinutes);
    if (t0 && tk && (*t0 - *tk) >= *k.dtdt_c_per_min * static_cast<float>(kDtdtMinutes)) {
      nickel_full(t, DoneReason::dtdt);
      return;
    }
  }
  if (k.plateau_v) {
    const size_t win = static_cast<size_t>(std::lround(k.plateau_s / 60.0f));
    const float soc = soc_start_.value_or(0.0f) + ah_ * prof_.limits.coulomb_eff / bat_.capacity_ah;
    if (soc >= kNickelPlateauSoc && ph >= static_cast<int64_t>((k.holdoff_s + k.plateau_s) * 1000.0f) &&
        minutes_in_phase() > win) {
      const auto v0 = minute_v(0), vk = minute_v(win);
      if (v0 && vk && *v0 - *vk <= *k.plateau_v * n) nickel_full(t, DoneReason::zero_dv);
    }
  }
}

void Charger::nickel_full(int64_t t, DoneReason reason) {
  if (abort_if_nothing_connected(t)) return;
  nickel_reason_ = reason;
  const bool fast = !nickel_slow_;
  const bool top = prof_.nickel.top_off && fast &&
                   (reason == DoneReason::minus_dv || reason == DoneReason::zero_dv || reason == DoneReason::dtdt);
  if (top) {
    char text[128];
    TextBuf(text, sizeof text).s("Full (").s(reason == DoneReason::minus_dv ? "voltage drop" : reason == DoneReason::zero_dv ? "voltage plateau" : "temperature rise")
        .s("). Top-off charge follows.");
    event(ChargeEventKind::info, text);
    enter(t, ChargePhase::top_off);
    return;
  }
  nickel_after_full(t, true);
}

void Charger::nickel_after_full(int64_t t, bool direct) {
  char text[160];
  TextBuf tb(text, sizeof text);
  const SupplyCaps& s = opt_.supply;
  const bool trickle = opt_.maintain && prof_.nickel.trickle_c && i_c(*prof_.nickel.trickle_c) >= s.i_step &&
                       nickel_reason_ != DoneReason::voltage_cap;
  if (trickle) {
    event(ChargeEventKind::info, "Charged. Trickle charge follows.");
    enter(t, ChargePhase::trickle);
    return;
  }
  switch (nickel_reason_) {
    case DoneReason::minus_dv: tb.s("Charged: the voltage dropped after its peak (-dV)"); break;
    case DoneReason::zero_dv: tb.s("Charged: the voltage stopped rising (zero-dV)"); break;
    case DoneReason::dtdt: tb.s("Charged: the temperature rose quickly (dT/dt)"); break;
    case DoneReason::voltage_cap: tb.s("Stopped at the voltage cap of ").f(v_set_, 2).s(" V: the battery may be cold or worn"); break;
    case DoneReason::timer: tb.s("Charged: the timed charge of ").dur_ms(time_limit_ms_).s(" ended"); break;
    default: tb.s("Charged"); break;
  }
  tb.s(direct ? "." : ", then the top-off ended.");
  finish_done(t, nickel_reason_, text);
}

// ------------------------------------------------------------------------------------------
// Internal resistance: a current step 100 % -> 50 % for 2 s during CC
// ------------------------------------------------------------------------------------------

void Charger::run_ir(int64_t t, const Measurement& m) {
  const SupplyCaps& s = opt_.supply;
  const float v = *m.v;
  const float i = *m.i;
  const bool cc_mode = m.mode ? *m.mode == OutputMode::cc : true;
  if (ir_low_) {
    const int64_t dt = t - ir_t0_;
    if (dt >= kIrStepMs && i <= 0.75f * ir_i1_ && cc_mode) {
      const float di = ir_i1_ - i;
      const float dv = ir_v1_ - v;
      ir_low_ = false;
      char text[128];
      TextBuf tb(text, sizeof text);
      // Uncertainty: each reading is within half a step, so the difference within one step;
      // plus the current steps and the supply's gain error (0.5 %).
      const float r = di > 0 ? dv / di : 0.0f;
      const float unc = di > 0 ? s.v_step / di + r * (s.i_step / di) + 0.005f * r : 0.0f;
      if (di > 0 && dv > 0 && unc <= 0.5f * r) {
        // Report the first value, and later ones only when they differ by more than the
        // uncertainty or 10 % (a rising resistance over the charge is worth an event).
        const bool news = !ir_reported_ || std::fabs(r - *ir_reported_) > std::fmax(unc, 0.1f * *ir_reported_);
        ir_ohm_ = r;
        ir_unc_ = unc;
        ++ir_count_;
        if (news) {
          ir_reported_ = r;
          tb.s("Internal resistance ").f(r * 1000.0f, 0).s(" mOhm (+/- ").f(unc * 1000.0f, 0).s(" mOhm) at ").f(ir_i1_, 2).s(" A.");
          event(ChargeEventKind::ir, text);
        }
      } else if (!ir_failed_reported_) {
        ir_failed_reported_ = true;
        tb.s("The internal resistance could not be measured: the voltage step (").f(dv * 1000.0f, 0)
            .s(" mV) is too small for the supply's ").f(s.v_step * 1000.0f, 0).s(" mV resolution.");
        event(ChargeEventKind::info, text);
      }
      next_ir_ = opt_.ir_interval_ms > 0 ? t + opt_.ir_interval_ms : -1;
      ir_recover_until_ = t + kIrRecoverMs;
    } else if (dt >= kIrGiveUpMs) {
      ir_low_ = false;
      next_ir_ = opt_.ir_interval_ms > 0 ? t + opt_.ir_interval_ms : -1;
      ir_recover_until_ = t + kIrRecoverMs;
    }
    return;
  }
  if (phase_ != ChargePhase::cc || next_ir_ < 0 || t < next_ir_) return;
  // A capacitor's voltage climbs during the step itself: the method does not apply.
  if (prof_.family == ChemFamily::capacitor) return;
  // Settled in CC at the full current, and a step large enough to see.
  const float di = i_charge_ - round_down(0.5f * i_charge_, s.i_step);
  if (!cc_mode || std::fabs(i - i_set_) > 0.05f * i_set_ + 2.0f * s.i_step || di < 5.0f * s.i_step ||
      i_set_ < i_charge_ - 1e-6f) {
    return;
  }
  ir_low_ = true;
  ir_t0_ = t;
  ir_v1_ = v;
  ir_i1_ = i;
}

// ------------------------------------------------------------------------------------------
// Setpoints of the phase
// ------------------------------------------------------------------------------------------

void Charger::set_targets(int64_t t) {
  const SupplyCaps& s = opt_.supply;
  const uint16_t n = bat_.cells;
  float v = v_set_, i = i_set_;
  ChargePhase ph = phase_ == ChargePhase::check ? first_phase_ : phase_;
  switch (ph) {
    case ChargePhase::precharge:
      v = v_final_;
      i = std::fmin(std::fmax(i_c(prof_.cccv.precharge->c), s.i_step), i_charge_);
      break;
    case ChargePhase::cc:
    case ChargePhase::cv:
      v = prof_.method == ChargeMethod::lead ? n * lead_comp_cell(prof_.lead.absorption_v) : v_final_;
      i = i_charge_;
      break;
    case ChargePhase::equalize:
      v = n * lead_comp_cell(prof_.lead.equalize->v_cell);
      i = std::fmin(i_c(prof_.lead.equalize->c), i_limit_);
      break;
    case ChargePhase::float_charge:
      v = n * lead_comp_cell(prof_.lead.float_v);
      i = std::fmin(i_c(prof_.lead.float_c), i_limit_);
      break;
    case ChargePhase::top_off:
      v = v_final_;
      i = std::fmin(i_c(prof_.nickel.top_off->c), i_charge_);
      break;
    case ChargePhase::trickle:
      v = v_final_;
      i = std::fmin(i_c(*prof_.nickel.trickle_c), i_charge_);
      break;
    case ChargePhase::stage: {
      const Stage& st = prof_.stages.list[stage_];
      v = n * st.v_cell;
      i = std::fmin(st.a ? *st.a : i_c(*st.c), i_limit_);
      break;
    }
    default: break;
  }
  if (ir_low_) i = 0.5f * i_charge_;
  v = round_down(v, s.v_step);
  i = std::fmax(round_down(i, s.i_step), s.i_step);
  if (v != v_set_ || i != i_set_) {
    if (i != i_set_) {
      i_set_prev_ = i_set_;
      i_set_changed_ = t;
    }
    v_set_ = v;
    i_set_ = i;
    setpoints_dirty_ = true;
  }
}

// ------------------------------------------------------------------------------------------
// Status and command
// ------------------------------------------------------------------------------------------

void Charger::update_status(int64_t t, const Measurement* m) {
  ChargeStatus& st = status_;
  st.phase = phase_;
  st.first_phase = first_phase_;
  st.ended_in = outcome_ == ChargeOutcome::done || outcome_ == ChargeOutcome::aborted ? ended_in_ : ChargePhase::idle;
  st.outcome = outcome_;
  st.done = done_;
  st.abort = abort_;
  st.elapsed_ms = t;
  st.phase_ms = t - phase_start_;
  st.ah = ah_;
  st.wh = wh_;
  st.soc_start = soc_start_;
  if (soc_start_) {
    float soc = *soc_start_ + ah_ * prof_.limits.coulomb_eff / bat_.capacity_ah;
    if (outcome_ == ChargeOutcome::done && !opt_.storage) soc = 1.0f;
    if (charged_ && !opt_.storage) soc = 1.0f;
    st.soc = clampf(soc, 0.0f, 1.0f);
  }
  st.ir_ohm = ir_ohm_;
  st.ir_uncertainty_ohm = ir_unc_;
  st.ir_count = ir_count_;
  st.i_charge_a = i_charge_;
  st.term_a = term_a_;
  st.term_true_a = term_true_;
  st.term_raised = term_raised_;
  st.stage_index = stage_;
  st.stage_count = prof_.method == ChargeMethod::stages ? prof_.stages.count : 0;
  st.temp_c = temp_c_;
  st.charged = charged_;
  st.v_final_v = prof_.method == ChargeMethod::lead ? bat_.cells * lead_comp_cell(prof_.lead.absorption_v) : v_final_;

  // Remaining time (an estimate)
  st.remaining_ms.reset();
  const float eff = prof_.limits.coulomb_eff;
  const float soc_now = st.soc.value_or(0.0f);
  const int64_t ph = t - phase_start_;
  auto charge_left = [&](float k) -> std::optional<int64_t> {
    float target = 1.0f;
    if (opt_.storage && prof_.cccv.storage_v) target = soc_from_ocv(prof_.ocv, *prof_.cccv.storage_v).value_or(1.0f);
    const float left_ah = std::fmax(0.0f, target - soc_now) * bat_.capacity_ah / eff;
    if (!(i_charge_ > 0)) return std::nullopt;
    return static_cast<int64_t>(left_ah / i_charge_ * 3.6e6f * k);
  };
  switch (phase_) {
    case ChargePhase::check:
    case ChargePhase::precharge:
    case ChargePhase::cc:
      if (prof_.method == ChargeMethod::cccv) st.remaining_ms = charge_left(1.15f);
      if (prof_.method == ChargeMethod::lead) st.remaining_ms = charge_left(1.4f);
      if (prof_.method == ChargeMethod::nickel) {
        if (nickel_slow_) {
          st.remaining_ms = time_limit_ms_ > t ? time_limit_ms_ - t : 0;
        } else {
          auto r = charge_left(1.0f);
          if (r && prof_.nickel.top_off) *r += static_cast<int64_t>(prof_.nickel.top_off->time_s * 1000.0f);
          st.remaining_ms = r;
        }
      }
      break;
    case ChargePhase::cv: {
      const auto tau = tau_ms_cv();
      if (floor_reached_ >= 0) {
        st.remaining_ms = std::max<int64_t>(0, floor_reached_ + floor_extra_ms_ - t);
      } else if (tau && i_filt_ > term_a_) {
        int64_t r = static_cast<int64_t>(*tau * std::log(i_filt_ / term_a_));
        if (term_raised_ && term_true_ > 0 && prof_.method == ChargeMethod::cccv)
          r += static_cast<int64_t>(std::fmin(*tau * std::log(term_a_ / term_true_), static_cast<float>(opt_.floor_extra_max_ms)));
        st.remaining_ms = r;
      }
      if (prof_.method == ChargeMethod::lead) {
        const int64_t cap_ms = static_cast<int64_t>(prof_.lead.absorption_max_s * 1000.0f) - ph;
        st.remaining_ms = st.remaining_ms ? std::min(*st.remaining_ms, cap_ms) : cap_ms;
        if (*st.remaining_ms < 0) st.remaining_ms = 0;
      }
      break;
    }
    case ChargePhase::equalize:
      st.remaining_ms = std::max<int64_t>(0, static_cast<int64_t>(prof_.lead.equalize->max_s * 1000.0f) - ph);
      break;
    case ChargePhase::top_off:
      st.remaining_ms = std::max<int64_t>(0, static_cast<int64_t>(prof_.nickel.top_off->time_s * 1000.0f) - ph);
      break;
    case ChargePhase::float_charge:
    case ChargePhase::trickle:
    case ChargePhase::done: st.remaining_ms = 0; break;
    default: break;
  }

  if (outcome_ != ChargeOutcome::running) return;  // the final sentence stays

  TextBuf tb(st.text, sizeof st.text);
  const uint16_t n = bat_.cells;
  const float i_now = m && m->i ? *m->i : NAN;
  switch (phase_) {
    case ChargePhase::check: tb.s("Switching the output on."); break;
    case ChargePhase::precharge:
      tb.s("Precharging at ").f(i_set_, 2).s(" A: the battery is deeply discharged. Normal charging starts at ")
          .f(n * prof_.cccv.precharge->below_v, 2).s(" V.");
      break;
    case ChargePhase::cc:
      if (prof_.method == ChargeMethod::lead) {
        tb.s("Bulk charge at ").f(i_charge_, 2).s(" A up to ").f(v_set_, 2).s(" V");
        if (bat_.temp_probe && temp_c_) tb.s(" (compensated for ").n(*temp_c_).s(" °C)");
        tb.s(".");
      } else if (prof_.method == ChargeMethod::nickel) {
        if (nickel_slow_)
          tb.s("Charging at ").f(i_charge_, 2).s(" A; the timer ends the charge in ").dur_ms(time_limit_ms_ - t).s(".");
        else
          tb.s("Charging at ").f(i_charge_, 2).s(" A (voltage cap ").f(v_set_, 2).s(" V); it ends at the voltage drop or the temperature rise.");
      } else {
        tb.s("Charging at ").f(i_charge_, 2).s(" A (constant current) up to ").s(opt_.storage ? "the storage voltage of " : "")
            .f(v_set_, 2).s(" V.");
      }
      if (ir_low_) tb.s(" Measuring the internal resistance.");
      break;
    case ChargePhase::cv:
      if (prof_.method == ChargeMethod::lead) {
        tb.s("Absorption at ").f(v_set_, 2).s(" V");
        if (finite(i_now)) tb.s(" (").f(i_now, 2).s(" A)");
        tb.s("; ends below ").f(term_a_, 2).s(" A or in ").dur_ms(static_cast<int64_t>(prof_.lead.absorption_max_s * 1000.0f) - ph).s(".");
      } else if (floor_reached_ >= 0) {
        tb.s("Below ").f(term_a_, 2).s(" A; finishing in about ").dur_ms(floor_reached_ + floor_extra_ms_ - t)
            .s(" (to reach ").n(term_true_).s(" A, which the supply cannot measure).");
      } else {
        tb.s("Holding ").f(v_set_, 2).s(" V");
        if (finite(i_now)) tb.s("; the current falls (").f(i_now, 2).s(" A)");
        tb.s(". Ends below ").f(term_a_, 2).s(" A");
        if (term_raised_) tb.s(" (raised from ").n(term_true_).s(" A: the supply cannot measure less reliably), then a little longer");
        tb.s(".");
      }
      break;
    case ChargePhase::equalize:
      tb.s("Equalizing at ").f(v_set_, 2).s(" V, at most ").f(i_set_, 2).s(" A, for ")
          .dur_ms(static_cast<int64_t>(prof_.lead.equalize->max_s * 1000.0f) - ph).s(" more.");
      break;
    case ChargePhase::float_charge:
      tb.s("Charged. Holding the float voltage of ").f(v_set_, 2).s(" V");
      if (finite(i_now)) tb.s(" (").f(i_now, 2).s(" A)");
      tb.s(".");
      break;
    case ChargePhase::top_off:
      tb.s("Top-off charge at ").f(i_set_, 2).s(" A for ").dur_ms(static_cast<int64_t>(prof_.nickel.top_off->time_s * 1000.0f) - ph).s(" more.");
      break;
    case ChargePhase::trickle: tb.s("Charged. Trickle charge at ").f(i_set_, 2).s(" A until stopped."); break;
    case ChargePhase::stage: {
      const Stage& s = prof_.stages.list[stage_];
      tb.s("Stage ").i(stage_ + 1).s(" of ").i(prof_.stages.count);
      if (s.name[0]) tb.s(" (").s(s.name).s(")");
      tb.s(": ").f(v_set_, 2).s(" V, at most ").f(i_set_, 2).s(" A.");
      break;
    }
    default: break;
  }
}

void Charger::build_command() {
  ChargeCommand& c = cmd_;
  c.setpoints.v_set = v_set_;
  c.setpoints.i_set = i_set_;
  c.setpoints.on = on_;
  c.setpoints_changed = setpoints_dirty_;
  c.backstop = backstop_;
  c.backstop_changed = backstop_dirty_;
  c.phase = phase_;
  c.outcome = outcome_;
  c.done = done_;
  c.abort = abort_;
  copy_text(c.status, sizeof c.status, status_.text);
  c.event_count = pending_count_;
  for (size_t k = 0; k < pending_count_; ++k) c.events[k] = pending_[k];
  pending_count_ = 0;
  setpoints_dirty_ = false;
  backstop_dirty_ = false;
}

// ------------------------------------------------------------------------------------------
// Save and resume
// ------------------------------------------------------------------------------------------

SessionState Charger::save(int64_t now_ms) const {
  SessionState s;
  s.size = static_cast<uint16_t>(sizeof(SessionState));
  s.battery = bat_;
  s.options = opt_;
  s.options.finish_by_ms.reset();
  copy_text(s.profile_id, sizeof s.profile_id, prof_.id);
  s.phase = phase_;
  s.first_phase = first_phase_;
  s.stage = stage_;
  s.on = on_;
  s.charged = charged_;
  s.term_raised = term_raised_;
  s.elapsed_ms = el(now_ms);
  s.phase_start_ms = phase_start_;
  s.finish_by_elapsed_ms = finish_by_el_;
  s.next_ir_ms = next_ir_;
  s.floor_reached_ms = floor_reached_;
  s.floor_extra_ms = floor_extra_ms_;
  s.ah = ah_;
  s.wh = wh_;
  s.soc_start = soc_start_ ? *soc_start_ : NAN;
  s.i_charge = i_charge_;
  s.v_final = v_final_;
  s.v_max_session = v_max_session_;
  s.term_a = term_a_;
  s.term_true = term_true_;
  s.v_set = v_set_;
  s.i_set = ir_low_ ? i_charge_ : i_set_;  // never store the IR step
  s.last_v = have_last_ ? last_v_ : NAN;
  s.last_i = have_last_ ? last_i_ : NAN;
  s.ir_ohm = ir_ohm_ ? *ir_ohm_ : NAN;
  s.ir_unc = ir_unc_ ? *ir_unc_ : NAN;
  s.ir_count = ir_count_;
  s.v_peak = v_peak_;
  s.nickel_reason = nickel_reason_;
  return s;
}

CheckResult Charger::resume(int64_t now_ms, const SessionState& st, const Profile& p, const Measurement& m,
                            std::optional<int64_t> off_ms) {
  CheckResult r;
  TextBuf msg(r.message, sizeof r.message);
  auto refuse = [&]() {
    // Leave an aborted session behind so that last_command() switches the output off.
    reset();
    outcome_ = ChargeOutcome::running;
    finish_abort(0, AbortReason::resume_refused, r.message);
    build_command();
    return r;
  };
  msg.s("The charge was not resumed: ");
  if (st.version != SessionState::kVersion || st.size != sizeof(SessionState)) {
    msg.s("it was stored by another firmware version.");
    return refuse();
  }
  if (std::strncmp(st.profile_id, p.id, kProfileIdSize) != 0) {
    msg.s("the profile is not the one it was started with.");
    return refuse();
  }
  if (st.phase == ChargePhase::idle || st.phase == ChargePhase::done || st.phase == ChargePhase::aborted) {
    msg.s("it had already ended.");
    return refuse();
  }
  if (!off_ms) {
    msg.s("the time the controller was off is not known.");
    return refuse();
  }
  if (*off_ms < 0 || *off_ms > st.options.resume_max_gap_ms) {
    msg.s("the controller was off for ").dur_ms(*off_ms).s(", more than ").dur_ms(st.options.resume_max_gap_ms).s(".");
    return refuse();
  }
  if (!m.link_ok || !m.v || !m.i || !finite(*m.v)) {
    msg.s("the supply does not answer.");
    return refuse();
  }
  if (!m.output_on || !m.v_set || !m.i_set) {
    msg.s("the supply did not report its output state and setpoints.");
    return refuse();
  }
  const bool out_on = *m.output_on;
  if (st.on && !out_on && st.phase != ChargePhase::check) {
    msg.s("the output is off (the supply's own cut-off may have ended the charge, or someone switched it off).");
    return refuse();
  }
  if (m.front_panel_change || m.protection_tripped) {
    msg.s("the supply reports a front-panel change or a protection trip.");
    return refuse();
  }
  const SupplyCaps& s = st.options.supply;
  if (std::fabs(*m.v_set - st.v_set) > 1.5f * s.v_step) {
    msg.s("the voltage setpoint is ").f(*m.v_set, 2).s(" V, not ").f(st.v_set, 2).s(" V as the charger left it.");
    return refuse();
  }
  if (std::fabs(*m.i_set - st.i_set) > 1.5f * s.i_step &&
      std::fabs(*m.i_set - 0.5f * st.i_charge) > 1.5f * s.i_step) {
    msg.s("the current setpoint is ").f(*m.i_set, 2).s(" A, not ").f(st.i_set, 2).s(" A as the charger left it.");
    return refuse();
  }
  // The battery voltage must fit the battery and be close to the last one.
  const uint16_t n = st.battery.cells;
  const float v = *m.v;
  const float lo = n * p.cell.floor_v - s.v_acc.of(n * p.cell.floor_v);
  const float v_abort = n * p.cell.abort_v + s.v_acc.of(n * p.cell.abort_v);
  if (v < lo || v > v_abort) {
    msg.s("the battery voltage of ").f(v, 2).s(" V does not fit ").i(n).s(" cells of ").s(p.chemistry).s(".");
    return refuse();
  }
  if (finite(st.last_v) && std::fabs(v - st.last_v) > std::fmax(0.05f * st.last_v, 0.2f)) {
    msg.s("the battery voltage changed from ").f(st.last_v, 2).s(" V to ").f(v, 2).s(" V (another battery?).");
    return refuse();
  }
  // The profile must still pass the pre-check's rules and give the same plan.
  Plan plan;
  CheckResult scratch;
  ChargeOptions o = st.options;
  o.finish_by_ms.reset();
  // "Finish by" chose its current at the start: plan with that current, so the timer and the
  // nickel slow/fast decision are the ones the session had (and it is checked against the limits).
  if (st.finish_by_elapsed_ms >= 0) o.current_a = st.i_charge;
  {
    char why[sizeof r.message];
    TextBuf wb(why, sizeof why);
    if (!session_rules(st.battery, p, o, wb)) {
      msg.s(why);
      return refuse();
    }
  }
  if (!make_plan(now_ms, st.battery, p, o, finite(st.soc_start) ? std::optional<float>(st.soc_start) : std::nullopt,
                 scratch, plan) ||
      !phase_fits(p, o, st.phase, st.stage) ||
      // A session saved in check has yet to enter its first phase: that one must exist, too.
      (st.phase == ChargePhase::check &&
       (st.first_phase == ChargePhase::check || !phase_fits(p, o, st.first_phase, st.stage)))) {
    msg.s("the profile is no longer valid for this battery.");
    return refuse();
  }
  // The same current and voltages ("finish by": make_plan refused a saved current above what the
  // profile and the battery allow).
  if (std::fabs(plan.i_charge - st.i_charge) > 1.5f * s.i_step || std::fabs(plan.v_final - st.v_final) > 1.5f * s.v_step ||
      std::fabs(plan.v_max_session - st.v_max_session) > 1.5f * s.v_step) {
    msg.s("the profile or the battery settings changed since the start.");
    return refuse();
  }

  // Continue.
  const int64_t elapsed = st.elapsed_ms + *off_ms;
  begin(now_ms - elapsed, st.battery, p, st.options);
  apply_plan(plan);
  i_charge_ = st.i_charge;  // "finish by" chose its current at the start
  i_limit_ = std::fmax(i_limit_, i_charge_);
  term_a_ = st.term_a;
  term_true_ = st.term_true;
  term_raised_ = st.term_raised;
  finish_by_el_ = st.finish_by_elapsed_ms;
  opt_.finish_by_ms.reset();
  first_phase_ = st.first_phase;
  stage_ = st.stage;
  on_ = st.on;
  charged_ = st.charged;
  ah_ = st.ah;
  wh_ = st.wh;
  if (finite(st.soc_start)) soc_start_ = st.soc_start;
  v_set_ = st.v_set;
  i_set_ = st.i_set;
  next_ir_ = st.next_ir_ms;
  floor_reached_ = st.floor_reached_ms;
  floor_extra_ms_ = st.floor_extra_ms;
  if (st.ir_count > 0 && finite(st.ir_ohm)) {
    ir_ohm_ = st.ir_ohm;
    ir_unc_ = st.ir_unc;
  }
  ir_count_ = st.ir_count;
  v_peak_ = st.v_peak;
  nickel_reason_ = st.nickel_reason;
  if (st.battery.temp_probe && m.temp_c && finite(*m.temp_c)) temp_c_ = *m.temp_c;
  output_seen_on_ = out_on || st.phase != ChargePhase::check;
  enter(elapsed, st.phase);
  phase_start_ = st.phase_start_ms;
  // The reboot may have come during an internal-resistance step (the supply kept the half current),
  // and the voltage settles after any change: the same recovery as after a step, so nickel end
  // detection does not compare a lowered voltage with the stored peak.
  ir_recover_until_ = elapsed + kIrRecoverMs;
  // A step missed during the reboot waits until the voltage has settled.
  if (next_ir_ >= 0 && next_ir_ < ir_recover_until_) next_ir_ = ir_recover_until_;
  // While the controller was off, the supply kept charging at its setpoints: count that charge
  // as an estimate (the last current for the time off), so the Ah limit stays conservative.
  if (out_on && finite(st.last_i) && st.last_i > 0) {
    const float h = static_cast<float>(*off_ms) / 3.6e6f;
    ah_ += st.last_i * h;
    wh_ += st.last_i * v * h;
  }
  setpoints_dirty_ = true;
  backstop_dirty_ = true;
  char text[128];
  TextBuf(text, sizeof text).s("Charge resumed after the controller was off for ").dur_ms(*off_ms).s(".");
  event(ChargeEventKind::info, text);
  update_status(elapsed, &m);
  build_command();
  r.ok = true;
  TextBuf(r.message, sizeof r.message).s("Charge resumed in phase ").s(phase_name(phase_, prof_.method)).s(" after ")
      .dur_ms(*off_ms).s(" off.");
  r.first_phase = phase_;
  r.i_charge_a = i_charge_;
  r.v_final_v = v_final_;
  r.term_a = term_a_;
  r.term_raised = term_raised_;
  r.soc = soc_start_;
  return r;
}

}  // namespace rdc
