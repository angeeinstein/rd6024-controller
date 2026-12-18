// Charge profiles: the built-in ones (generated from profiles/*.json), validation, OCV helpers
// and the plausible cell counts.
#include <cstring>

#include "charge_profile.h"
#include "charger.h"
#include "testing.h"

using namespace rdc;

namespace {

Profile builtin(const char* id) {
  Profile p;
  find_builtin_profile(id, p);
  return p;
}

bool has_problem(const Profile& p, const char* fragment) {
  ProfileProblem out[16];
  const size_t n = validate_profile(p, out, 16);
  for (size_t k = 0; k < n && k < 16; ++k)
    if (std::strstr(out[k].text, fragment) != nullptr) return true;
  if (n > 0) {
    std::printf("  problems were:\n");
    for (size_t k = 0; k < n && k < 16; ++k) std::printf("   - %s\n", out[k].text);
  }
  return false;
}

}  // namespace

TEST(builtin_profiles_are_all_valid_and_sorted) {
  CHECK_EQ(builtin_profile_count(), 23u);
  for (size_t k = 0; k < builtin_profile_count(); ++k) {
    Profile p;
    REQUIRE(builtin_profile(k, p));
    ProfileProblem out[4];
    const size_t n = validate_profile(p, out, 4);
    if (n) std::printf("  %s: %s\n", p.id, out[0].text);
    CHECK_EQ(n, 0u);
    CHECK_EQ(p.id, builtin_profile_id(k));
    CHECK_EQ(p.name, builtin_profile_name(k));
    CHECK(p.source_count >= 1);
    CHECK(p.notes != nullptr);
    if (k > 0) CHECK(std::strcmp(builtin_profile_id(k - 1), builtin_profile_id(k)) < 0);
  }
  Profile p;
  CHECK(!builtin_profile(builtin_profile_count(), p));
  CHECK(builtin_profile_id(99) == nullptr);
  CHECK(!find_builtin_profile("no-such-profile", p));
  CHECK(!find_builtin_profile(nullptr, p));
}

TEST(builtin_values_match_the_json_files) {
  const Profile li = builtin("li-ion-nmc-4v20");
  CHECK_EQ(li.method, ChargeMethod::cccv);
  CHECK_EQ(li.family, ChemFamily::lithium);
  CHECK_NEAR(li.cccv.v_cell, 4.2, 1e-6);
  CHECK_NEAR(li.cccv.term_c, 0.05, 1e-6);
  REQUIRE(li.cccv.precharge.has_value());
  CHECK_NEAR(li.cccv.precharge->below_v, 3.0, 1e-6);
  CHECK_NEAR(*li.cccv.storage_v, 3.8, 1e-6);
  CHECK_EQ(li.ocv.count, 12);
  CHECK(!li.current.max_a.has_value());

  const Profile agm = builtin("lead-agm");
  CHECK_EQ(agm.method, ChargeMethod::lead);
  CHECK_NEAR(agm.lead.absorption_v, 2.45, 1e-6);
  CHECK_NEAR(agm.lead.tc_ref_c, 20.0, 1e-6);
  CHECK(!agm.lead.equalize_allowed);
  CHECK(!agm.lead.equalize.has_value());

  const Profile ni = builtin("nimh");
  CHECK_EQ(ni.method, ChargeMethod::nickel);
  CHECK_NEAR(*ni.nickel.minus_dv_v, 0.004, 1e-6);
  CHECK_NEAR(*ni.nickel.dtdt_c_per_min, 1.0, 1e-6);
  CHECK(!ni.nickel.trickle_c.has_value());

  const Profile cap = builtin("supercap-edlc");
  CHECK_EQ(cap.family, ChemFamily::capacitor);
  CHECK_NEAR(cap.cell.floor_v, 0.0, 1e-6);
}

TEST(names_round_trip) {
  for (ChargeMethod m : {ChargeMethod::cccv, ChargeMethod::lead, ChargeMethod::nickel, ChargeMethod::stages})
    CHECK(method_from_name(method_name(m)) == m);
  for (ChemFamily f : {ChemFamily::lithium, ChemFamily::sodium, ChemFamily::lead_acid, ChemFamily::nickel,
                       ChemFamily::capacitor, ChemFamily::custom})
    CHECK(family_from_name(family_name(f)) == f);
  CHECK(!method_from_name("cc-cv").has_value());
  CHECK(stage_kind_from_name("cv") == StageKind::cv);
  CHECK_EQ(family_name(ChemFamily::lead_acid), "lead-acid");
}

TEST(validation_finds_cross_field_problems) {
  Profile p = builtin("li-ion-nmc-4v20");
  p.cccv.v_cell = 4.3f;  // above abort_v 4.25
  CHECK(has_problem(p, "cccv.v_cell (4.3 V) must be below cell.abort_v (4.25 V)"));

  p = builtin("li-ion-nmc-4v20");
  p.cccv.term_c = 0.6f;  // above the charge current
  CHECK(has_problem(p, "cccv.term_c"));

  p = builtin("li-ion-nmc-4v20");
  p.cccv.storage_v = 4.25f;
  CHECK(has_problem(p, "cccv.storage_v"));

  p = builtin("li-ion-nmc-4v20");
  p.source_count = 0;
  CHECK(has_problem(p, "sources must list"));

  p = builtin("li-ion-nmc-4v20");
  p.ocv.points[0].soc = 0.1f;
  CHECK(has_problem(p, "ocv must start at state of charge 0"));

  p = builtin("li-ion-nmc-4v20");
  p.ocv.points[3].v = 3.0f;  // falls
  CHECK(has_problem(p, "ocv[3] voltage must not be below"));

  p = builtin("li-ion-nmc-4v20");
  copy_text(p.id, sizeof p.id, "Bad Id");
  CHECK(has_problem(p, "id must be"));

  p = builtin("li-ion-nmc-4v20");
  p.limits.max_time_s = 10;
  CHECK(has_problem(p, "limits.max_time_s is 10.0 s; it must be from 60.0 s to 604800.0 s."));

  p = builtin("lead-agm");
  p.lead.equalize = Equalize{2.5f, 0.05f, 7200};
  CHECK(has_problem(p, "lead.equalize_allowed is false"));
  p.lead.equalize_allowed = true;
  ProfileProblem none[2];
  CHECK_EQ(validate_profile(p, none, 2), 0u);
  p.lead.equalize->v_cell = 2.62f;  // compensated at 0 °C: 2.68 V, above abort 2.6
  CHECK(has_problem(p, "lead.equalize.v_cell at lead.tc_min_c"));

  p = builtin("lead-agm");
  p.lead.float_v = 2.5f;
  CHECK(has_problem(p, "lead.float_v (2.5 V) must be below lead.absorption_v (2.45 V)"));

  p = builtin("nimh");
  p.nickel.minus_dv_v.reset();
  p.nickel.plateau_v.reset();
  p.nickel.dtdt_c_per_min.reset();
  CHECK(has_problem(p, "fast nickel charge"));

  // Counting works without an output array.
  p = builtin("li-ion-nmc-4v20");
  p.cell.abort_v = 4.0f;
  CHECK(validate_profile(p, nullptr, 0) >= 2u);
}

TEST(validation_of_stage_lists) {
  Profile p = builtin("li-ion-nmc-4v20");
  p.method = ChargeMethod::stages;
  CHECK(has_problem(p, "stages has 0 stages"));
  p.stages.count = 2;
  Stage& a = p.stages.list[0];
  a.kind = StageKind::cc;
  a.v_cell = 4.1f;
  a.c = 0.5f;
  a.end_below_c = 0.1f;  // a cc stage needs end_v or end_time_s
  Stage& b = p.stages.list[1];
  b.kind = StageKind::cccv;
  b.v_cell = 4.2f;
  b.c = 0.3f;
  b.a = 1.0f;  // both
  CHECK(has_problem(p, "stages[0] is a cc stage"));
  CHECK(has_problem(p, "stages[1] needs exactly one current"));
  CHECK(has_problem(p, "stages[1] has no end condition"));
  a.end_v = 4.15f;  // above its v_cell
  CHECK(has_problem(p, "stages[0].end_v (4.15 V) must be at most stages[0].v_cell (4.1 V)"));
  a.end_v = 4.0f;
  b.a.reset();
  b.end_time_s = 3600;
  ProfileProblem out[4];
  const size_t n = validate_profile(p, out, 4);
  if (n) std::printf("  %s\n", out[0].text);
  CHECK_EQ(n, 0u);
  CHECK_NEAR(final_v_cell(p), 4.2, 1e-6);
}

TEST(ocv_interpolation_and_inverse) {
  const Profile li = builtin("li-ion-nmc-4v20");
  CHECK_NEAR(ocv_voltage(li.ocv, 0.0f), 3.0, 1e-6);
  CHECK_NEAR(ocv_voltage(li.ocv, 0.5f), 3.8, 1e-6);
  CHECK_NEAR(ocv_voltage(li.ocv, 0.55f), 3.835, 1e-5);
  CHECK_NEAR(ocv_voltage(li.ocv, 2.0f), 4.2, 1e-6);  // clamped
  CHECK_NEAR(*soc_from_ocv(li.ocv, 3.835f), 0.55, 1e-4);
  CHECK_NEAR(*soc_from_ocv(li.ocv, 2.5f), 0.0, 1e-6);
  CHECK_NEAR(*soc_from_ocv(li.ocv, 4.5f), 1.0, 1e-6);
  OcvTable empty;
  CHECK(!soc_from_ocv(empty, 3.7f).has_value());
  CHECK(std::isnan(ocv_voltage(empty, 0.5f)));
  CHECK(!soc_from_ocv(li.ocv, NAN).has_value());
}

TEST(final_and_max_setpoint_voltages) {
  const Profile li = builtin("li-ion-nmc-4v20");
  CHECK_NEAR(final_v_cell(li), 4.2, 1e-6);
  CHECK_NEAR(final_v_cell(li, true), 3.8, 1e-6);
  CHECK_NEAR(max_setpoint_v_cell(li), 4.2, 1e-6);
  Profile agm = builtin("lead-agm");
  CHECK_NEAR(final_v_cell(agm), 2.45, 1e-6);
  // Cold: 2.45 + 0.003 x (20 - 0) = 2.51 V per cell.
  CHECK_NEAR(max_setpoint_v_cell(agm), 2.51, 1e-5);
  agm.lead.equalize_allowed = true;
  agm.lead.equalize = Equalize{2.55f, 0.05f, 7200};
  CHECK_NEAR(max_setpoint_v_cell(agm, true), 2.61, 1e-5);
  CHECK_NEAR(final_v_cell(builtin("nimh")), 1.6, 1e-6);
}

TEST(plausible_cell_counts_for_a_voltage) {
  const Profile li = builtin("li-ion-nmc-4v20");
  // 11.2 V: at least 3 cells (4.2 V each), at most 5 (2.0 V floor).
  CellCountRange r = plausible_cell_counts(11.2f, li);
  CHECK_EQ(r.min, 3);
  CHECK_EQ(r.max, 5);
  r = plausible_cell_counts(7.4f, li);
  CHECK_EQ(r.min, 2);
  CHECK_EQ(r.max, 3);
  // A supercapacitor at 0 V fits any count up to what 60 V allows (60 / 2.7 = 22).
  r = plausible_cell_counts(0.0f, builtin("supercap-edlc"));
  CHECK_EQ(r.min, 1);
  CHECK_EQ(r.max, 22);
  // Lead 12.6 V: 6 cells (2.25 V full) up to 8 (1.5 V floor).
  r = plausible_cell_counts(12.6f, builtin("lead-agm"));
  CHECK_EQ(r.min, 6);
  CHECK_EQ(r.max, 8);
  CHECK(plausible_cell_counts(NAN, li).empty());
  // Above what any count can charge within 60 V: 70 V of NMC needs 17 cells, 17 x 4.2 > 60.
  CHECK(plausible_cell_counts(70.0f, li).empty());
}
