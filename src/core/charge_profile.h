// Charge profiles and battery definitions (PLAN section 6, D5).
//
// A profile is the set of parameters for ONE charge method. The charger (charger.h) implements
// four methods, and every chemistry is a profile, i.e. data:
//
//   cccv    constant current, then constant voltage (lithium, sodium-ion, supercapacitors),
//           with an optional precharge for deeply discharged cells and an optional storage
//           voltage
//   lead    bulk (constant current) -> absorption (constant voltage) -> float, with temperature
//           compensation and an optional equalize stage (only where the profile allows it)
//   nickel  constant current with a voltage cap, ended by -dV, zero-dV, dT/dt or a timer, then
//           an optional top-off and trickle (NiMH, NiCd)
//   stages  a free list of stages (custom)
//
// Profiles are JSON files in profiles/ (format: docs/spec/charging.md). tools/gen_profiles.py
// checks them and turns them into profiles_builtin.inc, which builtin_profile() reads. The
// firmware can also load edited profiles at run time; validate_profile() checks them with the
// same rules as the generator.
//
// Units: SI, PER CELL. Volts per cell, C-rates (1/h, multiples of the capacity in Ah), seconds,
// degrees Celsius. Two named exceptions: temperature rates are in °C per minute and the
// temperature coefficient is in V per °C per cell, because every datasheet gives them so.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "events.h"  // copy_text

namespace rdc {

enum class ChargeMethod : uint8_t { cccv, lead, nickel, stages };
enum class ChemFamily : uint8_t { lithium, sodium, lead_acid, nickel, capacitor, custom };

const char* method_name(ChargeMethod m);  // "cccv", "lead", "nickel", "stages"
const char* family_name(ChemFamily f);    // "lithium", "sodium", "lead-acid", "nickel", "capacitor", "custom"
std::optional<ChargeMethod> method_from_name(const char* name);
std::optional<ChemFamily> family_from_name(const char* name);

constexpr size_t kProfileIdSize = 32;    // id: up to 31 characters [a-z0-9-]
constexpr size_t kProfileNameSize = 64;  // name: up to 63 bytes (UTF-8)
constexpr size_t kChemistrySize = 24;    // chemistry: up to 23 bytes
constexpr size_t kStageNameSize = 24;
constexpr size_t kMaxOcvPoints = 16;
constexpr size_t kMaxStages = 8;
constexpr size_t kMaxSources = 8;

// Open-circuit (resting) voltage per cell against state of charge, at about 25 °C. Used for the
// state-of-charge estimate before a charge and by the simulator's battery model.
struct OcvPoint {
  float soc = 0;  // 0..1
  float v = 0;    // V per cell
};
struct OcvTable {
  std::array<OcvPoint, kMaxOcvPoints> points{};
  uint8_t count = 0;
};

// Voltages of one cell that decide what the charger accepts.
struct CellSpec {
  float nominal_v = 0;  // for display and the cell-count hint
  float floor_v = 0;    // resting below this: deep-discharged, not charged (0 = any, supercaps)
  float full_v = 0;     // highest resting voltage of a healthy cell (just after a charge)
  float abort_v = 0;    // terminal voltage that aborts a charge (plus the supply's accuracy)
};

struct CurrentSpec {
  float charge_c = 0;  // default charge current, C-rate
  float max_c = 0;     // highest C-rate the profile allows (user choice, "finish by")
  std::optional<float> max_a;  // absolute cap in A for the whole battery (none = no cap)
};

struct LimitSpec {
  float temp_min_c = 0;  // charging allowed from ... (probe)
  float temp_max_c = 45;  // ... to (probe); also the supply's cut-off temperature
  // A temperature rise faster than this aborts (probe). Not the nickel end-of-charge dT/dt.
  std::optional<float> temp_rise_abort_c_per_min;
  float max_time_s = 0;  // the charge (not float or trickle) is aborted after this
  // When set, the time limit is also timer_factor x (1 / C-rate used) hours, if lower.
  std::optional<float> timer_factor;
  float max_ah_factor = 1.2f;  // abort above max_ah_factor x capacity charged
  float coulomb_eff = 1.0f;    // charge efficiency, for the state-of-charge estimate
};

// ---- cccv --------------------------------------------------------------------------------
struct Precharge {
  float below_v = 0;  // resting voltage per cell below which the charge starts with a precharge
  float c = 0;        // precharge current, C-rate
  float max_s = 0;    // abort when the voltage has not risen above below_v by then
};
struct CccvSpec {
  float v_cell = 0;  // charge voltage per cell
  float term_c = 0;  // the charge ends when the current falls below this (C-rate)
  std::optional<Precharge> precharge;
  std::optional<float> storage_v;  // storage mode charges only to this voltage per cell
};

// ---- lead --------------------------------------------------------------------------------
struct Equalize {
  float v_cell = 0;  // at tc_ref_c
  float c = 0;       // current limit, C-rate
  float max_s = 0;   // duration
};
struct LeadSpec {
  float absorption_v = 0;      // V per cell at tc_ref_c
  float absorption_end_c = 0;  // absorption ends when the current falls below this (C-rate) ...
  float absorption_max_s = 0;  // ... or after this time
  float float_v = 0;           // V per cell at tc_ref_c
  float float_c = 0;           // current limit in float, C-rate
  float tc_v_per_c = 0;        // temperature compensation, V per °C per cell (negative)
  float tc_ref_c = 25;         // the voltages above are for this temperature
  float tc_min_c = 0;          // the probe temperature is clamped to tc_min_c..tc_max_c
  float tc_max_c = 40;
  bool equalize_allowed = false;  // e.g. flooded batteries only
  std::optional<Equalize> equalize;
};

// ---- nickel ------------------------------------------------------------------------------
struct TopOff {
  float c = 0;       // C-rate
  float time_s = 0;  // duration
};
struct NickelSpec {
  float v_cap = 0;                    // voltage cap per cell (the supply's CV setpoint)
  std::optional<float> minus_dv_v;    // -dV per cell that ends the charge
  float holdoff_s = 300;              // -dV and zero-dV are ignored for this long after the start
  std::optional<float> plateau_v;     // zero-dV: no rise above this per cell ...
  float plateau_s = 600;              // ... within this time ends the charge
  std::optional<float> dtdt_c_per_min;  // temperature rise that ends the charge (needs the probe)
  std::optional<TopOff> top_off;      // after a fast charge
  std::optional<float> trickle_c;     // after everything, until stopped
  float probe_required_above_c = 0.1f;  // faster charges need the temperature probe
};

// ---- stages ------------------------------------------------------------------------------
enum class StageKind : uint8_t { cc, cv, cccv };
const char* stage_kind_name(StageKind k);  // "cc", "cv", "cccv"
std::optional<StageKind> stage_kind_from_name(const char* name);

struct Stage {
  char name[kStageNameSize] = {};
  StageKind kind = StageKind::cccv;
  float v_cell = 0;           // the CV voltage (cc: the voltage cap)
  std::optional<float> c;     // current as C-rate, or ...
  std::optional<float> a;     // ... in A (exactly one of the two)
  // End conditions: the stage ends at the first one met (at least one is required).
  std::optional<float> end_below_c;  // current below (C-rate)
  std::optional<float> end_time_s;   // time in the stage
  std::optional<float> end_v;        // voltage per cell reached (cc)
};
struct StagesSpec {
  std::array<Stage, kMaxStages> list{};
  uint8_t count = 0;
};

struct Profile {
  char id[kProfileIdSize] = {};
  char name[kProfileNameSize] = {};
  ChemFamily family = ChemFamily::custom;
  char chemistry[kChemistrySize] = {};
  ChargeMethod method = ChargeMethod::cccv;
  // Text for people. Not owned: built-in profiles point to static text; a profile loaded at run
  // time points into storage its loader keeps. Never nullptr (empty text instead).
  const char* notes = "";
  std::array<const char*, kMaxSources> sources{};
  uint8_t source_count = 0;

  CellSpec cell;
  CurrentSpec current;
  LimitSpec limits;
  OcvTable ocv;

  // Only the section of `method` is used.
  CccvSpec cccv;
  LeadSpec lead;
  NickelSpec nickel;
  StagesSpec stages;
};

// A battery in the library (PLAN 6.1).
struct Battery {
  char name[32] = {};
  char profile_id[kProfileIdSize] = {};
  uint16_t cells = 1;  // in series
  float capacity_ah = 0;  // supercapacitors: farads of one cell x rated V per cell / 3600
  std::optional<float> max_charge_a;  // the battery's own limit
  bool has_bms = false;     // a BMS or balancing circuit protects every cell
  bool temp_probe = false;  // the supply's temperature probe is on the battery
};

// ---- validation --------------------------------------------------------------------------
struct ProfileProblem {
  char text[160] = {};
};
// Checks ranges and the rules between fields (docs/spec/charging.md, "Rules"). Writes up to
// `max` problems as sentences and returns how many there are in total (0 = valid).
size_t validate_profile(const Profile& p, ProfileProblem* out, size_t max);

// ---- helpers -----------------------------------------------------------------------------
// Resting voltage per cell at `soc` (0..1), linear between the table points. NaN for an
// empty table.
float ocv_voltage(const OcvTable& t, float soc);
// State of charge (0..1) for a resting voltage per cell; nullopt for an empty table. Clamped
// to 0..1. Where the table is flat, the first matching state of charge is returned.
std::optional<float> soc_from_ocv(const OcvTable& t, float v_cell);

// The voltage per cell the method charges to at the reference temperature: cccv v_cell (or
// storage_v), lead absorption_v, nickel v_cap, stages: the highest stage voltage.
float final_v_cell(const Profile& p, bool storage = false);
// The highest voltage per cell the profile may ever set: final_v_cell, equalize (if `equalize`),
// lead compensation at the coldest clamp. The "60 V" check uses it.
float max_setpoint_v_cell(const Profile& p, bool equalize = false);

// copy_text() (into the fixed text fields, cut at a UTF-8 boundary) is in events.h.

// ---- built-in profiles (profiles_builtin.inc, generated) ---------------------------------
size_t builtin_profile_count();
const char* builtin_profile_id(size_t index);    // nullptr past the end
const char* builtin_profile_name(size_t index);  // nullptr past the end
bool builtin_profile(size_t index, Profile& out);
bool find_builtin_profile(const char* id, Profile& out);

}  // namespace rdc
