#include "charge_profile.h"

#include <cmath>
#include <cstring>

#include "events.h"  // copy_text
#include "text_buf.h"

namespace rdc {

const char* method_name(ChargeMethod m) {
  switch (m) {
    case ChargeMethod::cccv: return "cccv";
    case ChargeMethod::lead: return "lead";
    case ChargeMethod::nickel: return "nickel";
    case ChargeMethod::stages: return "stages";
  }
  return "?";
}

const char* family_name(ChemFamily f) {
  switch (f) {
    case ChemFamily::lithium: return "lithium";
    case ChemFamily::sodium: return "sodium";
    case ChemFamily::lead_acid: return "lead-acid";
    case ChemFamily::nickel: return "nickel";
    case ChemFamily::capacitor: return "capacitor";
    case ChemFamily::custom: return "custom";
  }
  return "?";
}

const char* stage_kind_name(StageKind k) {
  switch (k) {
    case StageKind::cc: return "cc";
    case StageKind::cv: return "cv";
    case StageKind::cccv: return "cccv";
  }
  return "?";
}

std::optional<ChargeMethod> method_from_name(const char* name) {
  if (name == nullptr) return std::nullopt;
  for (ChargeMethod m : {ChargeMethod::cccv, ChargeMethod::lead, ChargeMethod::nickel, ChargeMethod::stages})
    if (std::strcmp(name, method_name(m)) == 0) return m;
  return std::nullopt;
}

std::optional<ChemFamily> family_from_name(const char* name) {
  if (name == nullptr) return std::nullopt;
  for (ChemFamily f : {ChemFamily::lithium, ChemFamily::sodium, ChemFamily::lead_acid, ChemFamily::nickel,
                       ChemFamily::capacitor, ChemFamily::custom})
    if (std::strcmp(name, family_name(f)) == 0) return f;
  return std::nullopt;
}

std::optional<StageKind> stage_kind_from_name(const char* name) {
  if (name == nullptr) return std::nullopt;
  for (StageKind k : {StageKind::cc, StageKind::cv, StageKind::cccv})
    if (std::strcmp(name, stage_kind_name(k)) == 0) return k;
  return std::nullopt;
}

// ------------------------------------------------------------------------------------------
// OCV table
// ------------------------------------------------------------------------------------------

float ocv_voltage(const OcvTable& t, float soc) {
  if (t.count == 0) return NAN;
  const OcvPoint* p = t.points.data();
  if (t.count == 1 || soc <= p[0].soc) return p[0].v;
  for (size_t k = 1; k < t.count; ++k) {
    if (soc <= p[k].soc) {
      const float span = p[k].soc - p[k - 1].soc;
      if (span <= 0) return p[k].v;
      return p[k - 1].v + (p[k].v - p[k - 1].v) * (soc - p[k - 1].soc) / span;
    }
  }
  return p[t.count - 1].v;
}

std::optional<float> soc_from_ocv(const OcvTable& t, float v_cell) {
  if (t.count == 0 || !std::isfinite(v_cell)) return std::nullopt;
  const OcvPoint* p = t.points.data();
  if (v_cell <= p[0].v) return p[0].soc < 0 ? 0.0f : p[0].soc;
  for (size_t k = 1; k < t.count; ++k) {
    if (v_cell <= p[k].v) {
      const float dv = p[k].v - p[k - 1].v;
      float soc = dv <= 0 ? p[k - 1].soc : p[k - 1].soc + (p[k].soc - p[k - 1].soc) * (v_cell - p[k - 1].v) / dv;
      if (soc < 0) soc = 0;
      if (soc > 1) soc = 1;
      return soc;
    }
  }
  const float last = p[t.count - 1].soc;
  return last > 1 ? 1.0f : last;
}

float final_v_cell(const Profile& p, bool storage) {
  switch (p.method) {
    case ChargeMethod::cccv:
      return (storage && p.cccv.storage_v) ? *p.cccv.storage_v : p.cccv.v_cell;
    case ChargeMethod::lead: return p.lead.absorption_v;
    case ChargeMethod::nickel: return p.nickel.v_cap;
    case ChargeMethod::stages: {
      float v = 0;
      for (size_t k = 0; k < p.stages.count; ++k) v = std::fmax(v, p.stages.list[k].v_cell);
      return v;
    }
  }
  return 0;
}

float max_setpoint_v_cell(const Profile& p, bool equalize) {
  float v = final_v_cell(p, false);
  if (p.method == ChargeMethod::lead) {
    const LeadSpec& l = p.lead;
    float top = l.absorption_v;
    if (equalize && l.equalize_allowed && l.equalize) top = std::fmax(top, l.equalize->v_cell);
    // The compensation raises the voltage when it is cold (tc is negative).
    v = top + std::fabs(l.tc_v_per_c) * std::fmax(0.0f, l.tc_ref_c - l.tc_min_c);
  }
  return v;
}

// ------------------------------------------------------------------------------------------
// Validation
// ------------------------------------------------------------------------------------------

namespace {

class Problems {
 public:
  Problems(ProfileProblem* out, size_t max) : out_(out), max_(max) {}

  // Starts a new problem and returns its sentence builder (or a scratch one past `max`).
  TextBuf add() {
    ++count_;
    if (out_ != nullptr && count_ <= max_) return TextBuf(out_[count_ - 1].text, sizeof out_[0].text);
    return TextBuf(scratch_, sizeof scratch_);
  }

  // `value` must be within lo..hi (inclusive unless open), a finite number.
  void range(const char* field, float value, float lo, float hi, const char* unit, bool lo_open = false) {
    const bool ok = std::isfinite(value) && (lo_open ? value > lo : value >= lo) && value <= hi;
    if (ok) return;
    TextBuf t = add();
    t.s(field).s(" is ");
    if (std::isfinite(value))
      t.n(value).s(unit);
    else
      t.s("not a number");
    t.s("; it must be ").s(lo_open ? "above " : "from ").n(lo).s(unit).s(lo_open ? " and at most " : " to ").n(hi).s(unit).s(".");
  }

  // a < b (or a <= b)
  void less(const char* fa, float a, const char* fb, float b, const char* unit, bool or_equal = false) {
    if (!std::isfinite(a) || !std::isfinite(b)) return;  // reported by range()
    if (or_equal ? a <= b : a < b) return;
    add().s(fa).s(" (").n(a).s(unit).s(") must be ").s(or_equal ? "at most " : "below ").s(fb).s(" (").n(b).s(unit).s(").");
  }

  size_t count() const { return count_; }

 private:
  ProfileProblem* out_;
  size_t max_;
  size_t count_ = 0;
  char scratch_[160] = {};
};

constexpr float kWeekS = 604800.0f;
constexpr float kDayS = 86400.0f;

bool id_char_ok(char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; }

void validate_cccv(const Profile& p, Problems& pr) {
  const CccvSpec& s = p.cccv;
  pr.range("cccv.v_cell", s.v_cell, 0, 5, " V", true);
  pr.less("cell.nominal_v", p.cell.nominal_v, "cccv.v_cell", s.v_cell, " V", true);
  pr.less("cccv.v_cell", s.v_cell, "cell.abort_v", p.cell.abort_v, " V");
  pr.range("cccv.term_c", s.term_c, 0, 10, " C", true);
  pr.less("cccv.term_c", s.term_c, "current.charge_c", p.current.charge_c, " C");
  if (s.precharge) {
    const Precharge& q = *s.precharge;
    pr.range("cccv.precharge.below_v", q.below_v, 0, 5, " V", true);
    pr.less("cell.floor_v", p.cell.floor_v, "cccv.precharge.below_v", q.below_v, " V");
    pr.less("cccv.precharge.below_v", q.below_v, "cccv.v_cell", s.v_cell, " V");
    pr.range("cccv.precharge.c", q.c, 0, 10, " C", true);
    pr.less("cccv.precharge.c", q.c, "current.charge_c", p.current.charge_c, " C", true);
    pr.range("cccv.precharge.max_s", q.max_s, 60, kDayS, " s");
  }
  if (s.storage_v) {
    pr.range("cccv.storage_v", *s.storage_v, 0, 5, " V", true);
    pr.less("cell.floor_v", p.cell.floor_v, "cccv.storage_v", *s.storage_v, " V");
    pr.less("cccv.storage_v", *s.storage_v, "cccv.v_cell", s.v_cell, " V");
  }
}

void validate_lead(const Profile& p, Problems& pr) {
  const LeadSpec& s = p.lead;
  pr.range("lead.absorption_v", s.absorption_v, 0, 5, " V", true);
  pr.range("lead.absorption_end_c", s.absorption_end_c, 0, 1, " C", true);
  pr.less("lead.absorption_end_c", s.absorption_end_c, "current.charge_c", p.current.charge_c, " C");
  pr.range("lead.absorption_max_s", s.absorption_max_s, 60, kWeekS, " s");
  pr.range("lead.float_v", s.float_v, 0, 5, " V", true);
  pr.less("cell.nominal_v", p.cell.nominal_v, "lead.float_v", s.float_v, " V");
  pr.less("lead.float_v", s.float_v, "lead.absorption_v", s.absorption_v, " V");
  pr.range("lead.float_c", s.float_c, 0, 10, " C", true);
  pr.less("lead.float_c", s.float_c, "current.max_c", p.current.max_c, " C", true);
  pr.range("lead.tc_v_per_c", s.tc_v_per_c, -0.01f, 0, " V/°C");
  pr.range("lead.tc_ref_c", s.tc_ref_c, -20, 50, " °C");
  pr.range("lead.tc_min_c", s.tc_min_c, -40, 60, " °C");
  pr.range("lead.tc_max_c", s.tc_max_c, -40, 80, " °C");
  pr.less("lead.tc_min_c", s.tc_min_c, "lead.tc_max_c", s.tc_max_c, " °C");
  const float cold = std::fabs(s.tc_v_per_c) * std::fmax(0.0f, s.tc_ref_c - s.tc_min_c);
  pr.less("lead.absorption_v at lead.tc_min_c", s.absorption_v + cold, "cell.abort_v", p.cell.abort_v, " V");
  if (s.equalize) {
    const Equalize& e = *s.equalize;
    if (!s.equalize_allowed)
      pr.add().s("lead.equalize is set, but lead.equalize_allowed is false; equalize only batteries whose maker allows it (flooded).");
    pr.range("lead.equalize.v_cell", e.v_cell, 0, 5, " V", true);
    pr.less("lead.absorption_v", s.absorption_v, "lead.equalize.v_cell", e.v_cell, " V");
    pr.less("lead.equalize.v_cell at lead.tc_min_c", e.v_cell + cold, "cell.abort_v", p.cell.abort_v, " V");
    pr.range("lead.equalize.c", e.c, 0, 1, " C", true);
    pr.less("lead.equalize.c", e.c, "current.charge_c", p.current.charge_c, " C", true);
    pr.range("lead.equalize.max_s", e.max_s, 60, kDayS, " s");
  }
}

void validate_nickel(const Profile& p, Problems& pr) {
  const NickelSpec& s = p.nickel;
  pr.range("nickel.v_cap", s.v_cap, 0, 5, " V", true);
  pr.less("cell.full_v", p.cell.full_v, "nickel.v_cap", s.v_cap, " V", true);
  pr.less("nickel.v_cap", s.v_cap, "cell.abort_v", p.cell.abort_v, " V");
  if (s.minus_dv_v) pr.range("nickel.minus_dv_v", *s.minus_dv_v, 0, 0.05f, " V", true);
  pr.range("nickel.holdoff_s", s.holdoff_s, 0, 3600, " s");
  if (s.plateau_v) pr.range("nickel.plateau_v", *s.plateau_v, 0, 0.02f, " V");
  pr.range("nickel.plateau_s", s.plateau_s, 60, 3600, " s");  // the charger keeps 64 minutes
  if (s.dtdt_c_per_min) pr.range("nickel.dtdt_c_per_min", *s.dtdt_c_per_min, 0, 10, " °C/min", true);
  if (s.top_off) {
    pr.range("nickel.top_off.c", s.top_off->c, 0, 1, " C", true);
    pr.less("nickel.top_off.c", s.top_off->c, "current.charge_c", p.current.charge_c, " C", true);
    pr.range("nickel.top_off.time_s", s.top_off->time_s, 60, kDayS, " s");
  }
  if (s.trickle_c) pr.range("nickel.trickle_c", *s.trickle_c, 0, 0.1f, " C", true);
  // Above C/10 a constant current must not run without the probe (PLAN 6.3), whatever a profile says.
  pr.range("nickel.probe_required_above_c", s.probe_required_above_c, 0, 0.1f, " C", true);
  if (p.current.max_c > s.probe_required_above_c && !s.minus_dv_v && !s.plateau_v && !s.dtdt_c_per_min)
    pr.add().s("A fast nickel charge (current.max_c above nickel.probe_required_above_c) needs an end of charge: set nickel.minus_dv_v, nickel.plateau_v or nickel.dtdt_c_per_min.");
}

void validate_stages(const Profile& p, Problems& pr) {
  const StagesSpec& s = p.stages;
  if (s.count < 1 || s.count > kMaxStages) {
    pr.add().s("stages has ").i(s.count).s(" stages; it must have 1 to ").i(static_cast<long long>(kMaxStages)).s(".");
    return;
  }
  for (size_t k = 0; k < s.count; ++k) {
    const Stage& st = s.list[k];
    char field[48];
    TextBuf f(field, sizeof field);
    f.s("stages[").i(static_cast<long long>(k)).s("]");
    // Two buffers: a rule may name two fields of the same stage.
    char name_a[64], name_b[64];
    auto fld = [&](const char* suffix, bool second = false) {
      char* buf = second ? name_b : name_a;
      TextBuf(buf, sizeof name_a).s(field).s(".").s(suffix);
      return buf;
    };
    pr.range(fld("v_cell"), st.v_cell, 0, 5, " V", true);
    pr.less(fld("v_cell"), st.v_cell, "cell.abort_v", p.cell.abort_v, " V");
    if (st.c.has_value() == st.a.has_value())
      pr.add().s(field).s(" needs exactly one current: c (C-rate) or a (amperes).");
    if (st.c) {
      pr.range(fld("c"), *st.c, 0, 200, " C", true);
      pr.less(fld("c"), *st.c, "current.max_c", p.current.max_c, " C", true);
    }
    if (st.a) pr.range(fld("a"), *st.a, 0, 1000, " A", true);
    if (!st.end_below_c && !st.end_time_s && !st.end_v)
      pr.add().s(field).s(" has no end condition; set end_below_c, end_time_s or end_v.");
    if (st.kind == StageKind::cc && !st.end_v && !st.end_time_s)
      pr.add().s(field).s(" is a cc stage; it needs end_v or end_time_s, because its current does not fall.");
    if (st.end_below_c) pr.range(fld("end_below_c"), *st.end_below_c, 0, 10, " C", true);
    if (st.end_time_s) pr.range(fld("end_time_s"), *st.end_time_s, 1, kWeekS, " s");
    if (st.end_v) {
      pr.range(fld("end_v"), *st.end_v, 0, 5, " V", true);
      pr.less(fld("end_v"), *st.end_v, fld("v_cell", true), st.v_cell, " V", true);
    }
  }
}

}  // namespace

size_t validate_profile(const Profile& p, ProfileProblem* out, size_t max) {
  Problems pr(out, max);

  // Identity and text
  size_t id_len = 0;
  while (id_len < kProfileIdSize && p.id[id_len] != '\0') ++id_len;
  bool id_ok = id_len >= 2 && id_len < kProfileIdSize && p.id[0] != '-';
  for (size_t k = 0; k < id_len && id_ok; ++k) id_ok = id_char_ok(p.id[k]);
  if (!id_ok) pr.add().s("id must be 2 to 31 characters of a-z, 0-9 and '-', not starting with '-'.");
  if (p.name[0] == '\0') pr.add().s("name is empty.");
  if (p.chemistry[0] == '\0') pr.add().s("chemistry is empty.");
  if (p.notes == nullptr) pr.add().s("notes is missing (use empty text).");
  if (p.source_count < 1 || p.source_count > kMaxSources) {
    pr.add().s("sources must list 1 to ").i(static_cast<long long>(kMaxSources)).s(" sources (datasheet or maker's guide).");
  } else {
    for (size_t k = 0; k < p.source_count; ++k)
      if (p.sources[k] == nullptr || p.sources[k][0] == '\0') pr.add().s("sources[").i(static_cast<long long>(k)).s("] is empty.");
  }

  // Cell
  const CellSpec& c = p.cell;
  pr.range("cell.floor_v", c.floor_v, 0, 5, " V");
  pr.range("cell.nominal_v", c.nominal_v, 0, 5, " V", true);
  pr.range("cell.full_v", c.full_v, 0, 5, " V", true);
  pr.range("cell.abort_v", c.abort_v, 0, 5, " V", true);
  pr.less("cell.floor_v", c.floor_v, "cell.nominal_v", c.nominal_v, " V", true);
  pr.less("cell.floor_v", c.floor_v, "cell.full_v", c.full_v, " V");
  pr.less("cell.nominal_v", c.nominal_v, "cell.full_v", c.full_v, " V", true);
  pr.less("cell.full_v", c.full_v, "cell.abort_v", c.abort_v, " V");

  // Current
  pr.range("current.charge_c", p.current.charge_c, 0, 200, " C", true);
  pr.range("current.max_c", p.current.max_c, 0, 200, " C", true);
  pr.less("current.charge_c", p.current.charge_c, "current.max_c", p.current.max_c, " C", true);
  if (p.current.max_a) pr.range("current.max_a", *p.current.max_a, 0, 1000, " A", true);

  // Limits
  const LimitSpec& l = p.limits;
  pr.range("limits.temp_min_c", l.temp_min_c, -40, 60, " °C");
  pr.range("limits.temp_max_c", l.temp_max_c, 0, 100, " °C");
  pr.less("limits.temp_min_c", l.temp_min_c, "limits.temp_max_c", l.temp_max_c, " °C");
  if (l.temp_rise_abort_c_per_min) pr.range("limits.temp_rise_abort_c_per_min", *l.temp_rise_abort_c_per_min, 0, 20, " °C/min", true);
  pr.range("limits.max_time_s", l.max_time_s, 60, kWeekS, " s");
  if (l.timer_factor) pr.range("limits.timer_factor", *l.timer_factor, 0, 10, "", true);
  pr.range("limits.max_ah_factor", l.max_ah_factor, 1, 3, "");
  pr.range("limits.coulomb_eff", l.coulomb_eff, 0.5f, 1, "", true);

  // OCV table
  const OcvTable& t = p.ocv;
  if (t.count < 2 || t.count > kMaxOcvPoints) {
    pr.add().s("ocv has ").i(t.count).s(" points; it needs 2 to ").i(static_cast<long long>(kMaxOcvPoints)).s(".");
  } else {
    if (t.points[0].soc != 0.0f || t.points[t.count - 1].soc != 1.0f)
      pr.add().s("ocv must start at state of charge 0 and end at 1.");
    for (size_t k = 0; k < t.count; ++k) {
      const OcvPoint& q = t.points[k];
      if (!std::isfinite(q.v) || q.v < 0 || q.v > c.full_v + 1e-4f)
        pr.add().s("ocv[").i(static_cast<long long>(k)).s("] voltage ").n(q.v).s(" V must be from 0 to cell.full_v (").n(c.full_v).s(" V).");
      if (k > 0 && !(q.soc > t.points[k - 1].soc))
        pr.add().s("ocv[").i(static_cast<long long>(k)).s("] state of charge must be above the one before.");
      if (k > 0 && q.v < t.points[k - 1].v)
        pr.add().s("ocv[").i(static_cast<long long>(k)).s("] voltage must not be below the one before.");
    }
  }

  switch (p.method) {
    case ChargeMethod::cccv: validate_cccv(p, pr); break;
    case ChargeMethod::lead: validate_lead(p, pr); break;
    case ChargeMethod::nickel: validate_nickel(p, pr); break;
    case ChargeMethod::stages: validate_stages(p, pr); break;
  }
  return pr.count();
}

// ------------------------------------------------------------------------------------------
// Built-in profiles
// ------------------------------------------------------------------------------------------

namespace builtin {
namespace {
#include "profiles_builtin.inc"
}  // namespace
}  // namespace builtin

size_t builtin_profile_count() { return builtin::kCount; }

const char* builtin_profile_id(size_t index) { return index < builtin::kCount ? builtin::kIds[index] : nullptr; }

const char* builtin_profile_name(size_t index) {
  return index < builtin::kCount ? builtin::kNames[index] : nullptr;
}

bool builtin_profile(size_t index, Profile& out) {
  if (index >= builtin::kCount) return false;
  out = Profile{};
  builtin::kFill[index](out);
  return true;
}

bool find_builtin_profile(const char* id, Profile& out) {
  if (id == nullptr) return false;
  for (size_t k = 0; k < builtin::kCount; ++k)
    if (std::strcmp(id, builtin::kIds[k]) == 0) return builtin_profile(k, out);
  return false;
}

}  // namespace rdc
