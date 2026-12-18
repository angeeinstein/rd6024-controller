"""Tests for gen_profiles: the profile checks, the generated C++ and --check. Run from the
repository root:

    python -m unittest discover -s tools/tests -v
"""

import copy
import io
import json
import os
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path

TOOLS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
sys.path.insert(0, os.path.abspath(TOOLS))

import gen_profiles  # noqa: E402

ROOT = Path(TOOLS).resolve().parent

LI = {
    "format": 1,
    "id": "test-li",
    "name": "Test Li-ion",
    "family": "lithium",
    "chemistry": "NMC",
    "method": "cccv",
    "notes": "For the tests.",
    "sources": ["A datasheet"],
    "cell": {"nominal_v": 3.6, "floor_v": 2.0, "full_v": 4.2, "abort_v": 4.25},
    "current": {"charge_c": 0.5, "max_c": 1.0},
    "limits": {"temp_min_c": 0, "temp_max_c": 45, "max_time_s": 86400, "max_ah_factor": 1.2},
    "ocv": [[0, 3.0], [0.5, 3.8], [1, 4.2]],
    "cccv": {"v_cell": 4.2, "term_c": 0.05, "precharge": {"below_v": 3.0, "c": 0.1, "max_s": 1800}},
}

STAGES = {
    "format": 1,
    "id": "test-stages",
    "name": "Test stages",
    "family": "custom",
    "chemistry": "custom",
    "method": "stages",
    "sources": ["Our own"],
    "cell": {"nominal_v": 2.0, "floor_v": 1.5, "full_v": 2.25, "abort_v": 2.6},
    "current": {"charge_c": 0.2, "max_c": 0.3},
    "limits": {"temp_min_c": 0, "temp_max_c": 50, "max_time_s": 86400, "max_ah_factor": 1.3},
    "ocv": [[0, 1.95], [1, 2.14]],
    "stages": [
        {"name": "bulk", "kind": "cc", "v_cell": 2.45, "c": 0.2, "end_v": 2.4},
        {"kind": "cv", "v_cell": 2.45, "a": 2.0, "end_below_c": 0.02, "end_time_s": 14400},
        {"kind": "cv", "v_cell": 2.27, "c": 0.05, "end_time_s": 86400},
    ],
}


def problems_of(data, stem=None):
    try:
        gen_profiles.validate(data, stem)
    except gen_profiles.ProfileError as e:
        return e.problems
    return []


def has(problems, fragment):
    return any(fragment in p for p in problems)


class ValidateTest(unittest.TestCase):
    def test_a_good_profile_gets_its_defaults(self):
        p = gen_profiles.validate(copy.deepcopy(LI), "test-li")
        self.assertEqual(p["limits"]["coulomb_eff"], 1.0)
        self.assertIsNone(p["limits"]["timer_factor"])
        self.assertIsNone(p["current"]["max_a"])
        self.assertIsNone(p["cccv"]["storage_v"])
        self.assertEqual(p["ocv"], [(0.0, 3.0), (0.5, 3.8), (1.0, 4.2)])

    def test_stages_profile_is_valid(self):
        p = gen_profiles.validate(copy.deepcopy(STAGES), "test-stages")
        self.assertEqual(len(p["stages"]), 3)
        self.assertEqual(p["stages"][1]["name"], "")

    def test_missing_and_empty_sources(self):
        d = copy.deepcopy(LI)
        del d["sources"]
        self.assertTrue(has(problems_of(d), "sources must list 1 to 8 sources"))
        d["sources"] = ["  "]
        self.assertTrue(has(problems_of(d), "every entry of sources must be non-empty text"))

    def test_unknown_fields_are_typos(self):
        d = copy.deepcopy(LI)
        d["cccv"]["v_cel"] = 4.2
        self.assertTrue(has(problems_of(d), "cccv.v_cel is not a known field (a typo?)"))
        d = copy.deepcopy(LI)
        d["colour"] = "red"
        self.assertTrue(has(problems_of(d), "colour is not a known field"))
        d = copy.deepcopy(LI)
        d["lead"] = {"absorption_v": 2.45}
        self.assertTrue(has(problems_of(d), "lead is set, but the method is 'cccv'"))

    def test_ranges_and_types(self):
        d = copy.deepcopy(LI)
        d["limits"]["max_time_s"] = 10
        self.assertTrue(has(problems_of(d), "limits.max_time_s is 10 s; it must be from 60 s to 604800 s."))
        d = copy.deepcopy(LI)
        d["current"]["charge_c"] = "fast"
        self.assertTrue(has(problems_of(d), "current.charge_c must be a number."))
        d = copy.deepcopy(LI)
        d["current"]["charge_c"] = True  # a bool is not a number
        self.assertTrue(has(problems_of(d), "current.charge_c must be a number."))
        d = copy.deepcopy(LI)
        del d["cell"]["abort_v"]
        self.assertTrue(has(problems_of(d), "cell.abort_v is missing."))

    def test_id_must_match_the_file_name(self):
        self.assertTrue(has(problems_of(copy.deepcopy(LI), "other"), "must be the file name (other.json)"))
        d = copy.deepcopy(LI)
        d["id"] = "Bad_Id"
        self.assertTrue(has(problems_of(d), "id must be 2 to 31 characters"))

    def test_cross_field_rules(self):
        d = copy.deepcopy(LI)
        d["cccv"]["v_cell"] = 4.3
        self.assertTrue(has(problems_of(d), "cccv.v_cell (4.3 V) must be below cell.abort_v (4.25 V)."))
        d = copy.deepcopy(LI)
        d["ocv"] = [[0, 3.0], [0.5, 3.9], [1, 3.8]]
        self.assertTrue(has(problems_of(d), "ocv[2] voltage must not be below the one before."))
        d = copy.deepcopy(LI)
        d["ocv"] = [[0.1, 3.0], [1, 4.2]]
        self.assertTrue(has(problems_of(d), "ocv must start at state of charge 0 and end at 1."))
        d = copy.deepcopy(LI)
        d["cccv"]["storage_v"] = 4.2
        self.assertTrue(has(problems_of(d), "cccv.storage_v (4.2 V) must be below cccv.v_cell (4.2 V)."))

    def test_lead_equalize_needs_permission(self):
        d = json.loads((ROOT / "profiles" / "lead-agm.json").read_text(encoding="utf-8"))
        d["lead"]["equalize"] = {"v_cell": 2.5, "c": 0.05, "max_s": 7200}
        self.assertTrue(has(problems_of(d, "lead-agm"), "lead.equalize_allowed is false"))
        d["lead"]["equalize_allowed"] = True
        self.assertEqual(problems_of(d, "lead-agm"), [])
        d["lead"]["equalize"]["v_cell"] = 2.62  # 2.68 V at 0 °C, above abort_v 2.6
        self.assertTrue(has(problems_of(d, "lead-agm"), "lead.equalize.v_cell at lead.tc_min_c"))

    def test_nickel_fast_charge_needs_an_end(self):
        d = json.loads((ROOT / "profiles" / "nimh.json").read_text(encoding="utf-8"))
        for k in ("minus_dv_v", "plateau_v", "dtdt_c_per_min"):
            d["nickel"][k] = None
        self.assertTrue(has(problems_of(d, "nimh"), "A fast nickel charge"))

    def test_nickel_probe_threshold_and_plateau_window_are_capped(self):
        # Above C/10 a constant current needs the probe, whatever the profile says; and the
        # charger keeps 64 one-minute averages, so a plateau window above an hour never fires.
        d = json.loads((ROOT / "profiles" / "nimh.json").read_text(encoding="utf-8"))
        d["nickel"]["probe_required_above_c"] = 0.2
        self.assertTrue(has(problems_of(d, "nimh"), "nickel.probe_required_above_c"))
        d["nickel"]["probe_required_above_c"] = 0.1
        d["nickel"]["plateau_s"] = 3601
        self.assertTrue(has(problems_of(d, "nimh"), "nickel.plateau_s"))
        d["nickel"]["plateau_s"] = 3600
        self.assertEqual(problems_of(d, "nimh"), [])

    def test_stage_rules(self):
        d = copy.deepcopy(STAGES)
        d["stages"][0].pop("end_v")
        d["stages"][0]["end_below_c"] = 0.05
        d["stages"][1]["c"] = 0.1  # both c and a
        d["stages"][2]["kind"] = "float"
        p = problems_of(d)
        self.assertTrue(has(p, "stages[0] is a cc stage; it needs end_v or end_time_s"))
        self.assertTrue(has(p, "stages[1] needs exactly one current"))
        self.assertTrue(has(p, "stages[2].kind must be one of cc, cv, cccv."))
        d = copy.deepcopy(STAGES)
        d["stages"] = []
        self.assertTrue(has(problems_of(d), "stages must be a list of 1 to 8 stages."))


class GenerateTest(unittest.TestCase):
    def test_float_and_string_literals(self):
        self.assertEqual(gen_profiles.c_float(4.2), "4.2f")
        self.assertEqual(gen_profiles.c_float(14400), "14400.0f")
        self.assertEqual(gen_profiles.c_float(-0.003), "-0.003f")
        self.assertEqual(gen_profiles.c_float(1e-05), "1e-05f")
        self.assertEqual(gen_profiles.c_str('a "b" \\ c?\n°C'), '"a \\"b\\" \\\\ c\\?\\n°C"')
        self.assertEqual(gen_profiles.c_str("\x01"), '"\\001"')

    def test_output_is_sorted_and_deterministic(self):
        a = gen_profiles.validate(copy.deepcopy(LI), "test-li")
        b = gen_profiles.validate(copy.deepcopy(STAGES), "test-stages")
        one = gen_profiles.generate([b, a])
        two = gen_profiles.generate([a, b])
        self.assertEqual(one, two)
        self.assertIn("constexpr size_t kCount = 2;", one)
        self.assertLess(one.index('"test-li"'), one.index('"test-stages"'))
        self.assertIn("void fill_test_li(Profile& p) {", one)
        self.assertIn("  p.cccv.precharge = Precharge{3.0f, 0.1f, 1800.0f};", one)
        self.assertIn("  p.cccv.storage_v = std::nullopt;", one)
        self.assertIn("  p.limits.coulomb_eff = 1.0f;", one)  # the default, written out
        self.assertIn("  p.stages.list[0].kind = StageKind::cc;", one)
        self.assertIn("  p.stages.list[1].a = 2.0f;", one)
        self.assertIn("  p.stages.count = 3;", one)
        self.assertIn("void (*const kFill[kCount])(Profile&) = {", one)


class MainTest(unittest.TestCase):
    def make_root(self, tmp: str) -> Path:
        root = Path(tmp)
        (root / "profiles").mkdir()
        (root / "src" / "core").mkdir(parents=True)
        (root / "profiles" / "test-li.json").write_text(json.dumps(LI), encoding="utf-8")
        (root / "profiles" / "test-stages.json").write_text(json.dumps(STAGES), encoding="utf-8")
        return root

    def run_main(self, argv, root):
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            code = gen_profiles.main(argv, root)
        return code, out.getvalue(), err.getvalue()

    def test_write_then_check_then_stale(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = self.make_root(tmp)
            code, _, err = self.run_main(["--check"], root)
            self.assertEqual(code, 1)  # not written yet
            self.assertIn("out of date", err)
            code, out, _ = self.run_main([], root)
            self.assertEqual(code, 0)
            self.assertIn("wrote", out)
            inc = root / "src" / "core" / "profiles_builtin.inc"
            first = inc.read_text(encoding="utf-8")
            code, out, _ = self.run_main([], root)
            self.assertIn("unchanged", out)
            self.assertEqual(self.run_main(["--check"], root)[0], 0)
            # A changed profile makes the generated file stale.
            d = copy.deepcopy(LI)
            d["cccv"]["term_c"] = 0.02
            (root / "profiles" / "test-li.json").write_text(json.dumps(d), encoding="utf-8")
            self.assertEqual(self.run_main(["--check"], root)[0], 1)
            self.assertEqual(inc.read_text(encoding="utf-8"), first)  # --check writes nothing
            self.assertEqual(self.run_main([], root)[0], 0)
            self.assertIn("p.cccv.term_c = 0.02f;", inc.read_text(encoding="utf-8"))

    def test_invalid_profiles_write_nothing(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = self.make_root(tmp)
            d = copy.deepcopy(STAGES)
            d["id"] = "test-li"  # a duplicate id, and not its file name
            (root / "profiles" / "dup.json").write_text(json.dumps(d), encoding="utf-8")
            (root / "profiles" / "broken.json").write_text("{ not json", encoding="utf-8")
            code, _, err = self.run_main([], root)
            self.assertEqual(code, 1)
            self.assertIn("broken.json: not valid JSON", err)
            self.assertIn("dup.json: id 'test-li' must be the file name (dup.json).", err)
            self.assertFalse((root / "src" / "core" / "profiles_builtin.inc").exists())


class RepositoryTest(unittest.TestCase):
    def test_repository_profiles_are_valid_and_the_generated_file_is_current(self):
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            code = gen_profiles.main(["--check"], ROOT)
        self.assertEqual(code, 0, err.getvalue())

    def test_reference_profiles_exist_with_sources(self):
        profiles, problems = gen_profiles.load_dir(ROOT / "profiles")
        self.assertEqual(problems, [])
        ids = {p["id"] for p in profiles}
        for want in ("li-ion-nmc-4v20", "lifepo4-3v60", "lead-agm", "nimh", "supercap-edlc"):
            self.assertIn(want, ids)
        for p in profiles:
            self.assertTrue(p["sources"], p["id"])

    def test_the_format_document_names_every_field(self):
        doc = (ROOT / "docs" / "spec" / "charging.md").read_text(encoding="utf-8")
        missing = [f for f in gen_profiles.field_paths() if f"`{f}`" not in doc]
        self.assertEqual(missing, [], "fields not documented in docs/spec/charging.md")


if __name__ == "__main__":
    unittest.main()
