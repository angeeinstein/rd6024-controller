"""Tests for gen_programs: what it checks before embedding, the generated C++ and --check. Run
from the repository root:

    python -m unittest discover -s tools/tests -v

The program rules themselves are C++ (validate_program); test_host/test_program.cpp parses and
validates every embedded program with the core.
"""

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

import gen_programs  # noqa: E402

ROOT = Path(TOOLS).resolve().parent

PROG = {
    "format": 1,
    "name": "Test: on for 10 s",
    "max_duration_s": 70,
    "steps": [{"set": {"v": 5, "i": 1, "on": True}}, {"hold": {"time_s": 10}}],
}


def problem(raw: bytes, stem: str = "test-prog") -> str:
    try:
        gen_programs.check_text(raw, stem)
    except gen_programs.ProgramError as e:
        return str(e)
    return ""


class CheckTest(unittest.TestCase):
    def test_a_good_program_passes_and_keeps_its_text(self):
        raw = json.dumps(PROG, indent=2).encode("utf-8")
        text, doc = gen_programs.check_text(raw, "test-prog")
        self.assertEqual(text, raw.decode("utf-8"))
        self.assertEqual(doc["name"], PROG["name"])

    def test_crlf_becomes_lf(self):
        raw = json.dumps(PROG, indent=2).replace("\n", "\r\n").encode("utf-8")
        text, _ = gen_programs.check_text(raw, "test-prog")
        self.assertNotIn("\r", text)

    def test_what_cannot_be_embedded_is_refused_with_a_sentence(self):
        self.assertIn("not valid JSON", problem(b"{ not json"))
        self.assertIn("appears twice", problem(b'{"format": 1, "name": "a", "name": "b"}'))
        self.assertIn("is not JSON", problem(b'{"format": 1, "name": "a", "x": NaN}'))
        self.assertIn("a program is a JSON object", problem(b"[1, 2]"))
        self.assertIn('"format" must be 1', problem(b'{"format": 2, "name": "a"}'))
        self.assertIn('"format" must be 1', problem(b'{"format": true, "name": "a"}'))
        self.assertIn('"name" must be text', problem(b'{"format": 1, "name": ""}'))
        self.assertIn('"name" must be text', problem(json.dumps({"format": 1, "name": "\u00e9" * 32}).encode()))
        self.assertIn("not UTF-8", problem(b'{"format": 1, "name": "\xff"}'))
        self.assertIn("byte order mark", problem(b'\xef\xbb\xbf{"format": 1, "name": "a"}'))
        self.assertIn("at most 32768 bytes", problem(b" " * 40000))
        self.assertIn("file name", problem(json.dumps(PROG).encode(), "Bad Name"))
        # "builtin:" + the id must fit the firmware's 48-byte id (kProgramIdSize, with its NUL).
        self.assertEqual(problem(json.dumps(PROG).encode(), "a" * 39), "")
        self.assertIn("2-39", problem(json.dumps(PROG).encode(), "a" * 40))
        self.assertLessEqual(len("builtin:") + 39 + 1, 48)

    def test_c_strings_escape_everything_outside_printable_ascii(self):
        self.assertEqual(gen_programs.c_str('a"b\\c\n'), '"a\\"b\\\\c\\n"')
        self.assertEqual(gen_programs.c_str("\u00b0C"), '"\\302\\260C"')
        self.assertEqual(gen_programs.c_str("??="), '"\\?\\?="')  # no trigraphs


class GenerateTest(unittest.TestCase):
    def make_root(self, tmp: str) -> Path:
        root = Path(tmp)
        (root / "programs").mkdir()
        (root / "src" / "core").mkdir(parents=True)
        (root / "programs" / "test-prog.json").write_text(json.dumps(PROG, indent=2), encoding="utf-8")
        return root

    def run_main(self, argv, root):
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            code = gen_programs.main(argv, root)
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
            inc = root / "src" / "core" / "programs_builtin.inc"
            first = inc.read_text(encoding="utf-8")
            self.assertIn("constexpr size_t kCount = 1;", first)
            self.assertIn('"test-prog",', first)
            self.assertIn("Test: on for 10 s", first)
            code, out, _ = self.run_main([], root)
            self.assertIn("unchanged", out)
            self.assertEqual(self.run_main(["--check"], root)[0], 0)
            # A changed program makes the generated file stale; --check writes nothing.
            d = dict(PROG, max_duration_s=80)
            (root / "programs" / "test-prog.json").write_text(json.dumps(d), encoding="utf-8")
            self.assertEqual(self.run_main(["--check"], root)[0], 1)
            self.assertEqual(inc.read_text(encoding="utf-8"), first)
            self.assertEqual(self.run_main([], root)[0], 0)
            self.assertIn("80", inc.read_text(encoding="utf-8"))

    def test_sorted_by_id_with_lengths(self):
        text = gen_programs.generate([("b-prog", "{}\n"), ("a-prog", '{"x": "\u00b0"}\n')])
        self.assertLess(text.index('"a-prog"'), text.index('"b-prog"'))
        lengths = text[text.index("kLengths"):]
        self.assertIn("    12,", lengths)  # {"x": "°"} and a newline: the degree sign is 2 bytes
        self.assertIn("    3,", lengths)

    def test_unusable_files_write_nothing(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = self.make_root(tmp)
            (root / "programs" / "broken.json").write_text("{ not json", encoding="utf-8")
            code, _, err = self.run_main([], root)
            self.assertEqual(code, 1)
            self.assertIn("broken.json: not valid JSON", err)
            self.assertFalse((root / "src" / "core" / "programs_builtin.inc").exists())


class RepositoryTest(unittest.TestCase):
    def test_repository_programs_are_embedded_and_current(self):
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            code = gen_programs.main(["--check"], ROOT)
        self.assertEqual(code, 0, err.getvalue())

    def test_the_documented_examples_exist(self):
        programs, problems = gen_programs.load_dir(ROOT / "programs")
        self.assertEqual(problems, [])
        ids = {p for p, _ in programs}
        for want in ("soft-start-12v", "timed-output-10min", "led-iv-sweep", "burn-in-cycle", "lowest-start-voltage"):
            self.assertIn(want, ids)
        doc = (ROOT / "docs" / "spec" / "automation.md").read_text(encoding="utf-8")
        for pid in ids:
            self.assertIn(f"`{pid}.json`", doc, "every example is described in docs/spec/automation.md")


if __name__ == "__main__":
    unittest.main()
