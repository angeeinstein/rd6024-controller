"""Tests for rec2csv, the reader of record for the recording format. Run from the repository root:

    python -m unittest discover -s tools/tests -v

The golden files in tools/tests/data/ are written by the C++ writer (test_host/rec_samples.h,
RDC_UPDATE_GOLDEN=1); the expected CSV files there are made by the C++ formatter. Here the
Python reader must find the same numbers and make the same CSV bytes.
"""

from __future__ import annotations

import io
import json
import math
import os
import sys
import tempfile
import unittest
from contextlib import redirect_stderr
from pathlib import Path

TOOLS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
sys.path.insert(0, os.path.abspath(TOOLS))

import rec2csv  # noqa: E402

DATA = Path(__file__).resolve().parent / "data"

# The same text as test_host/test_rec_csv.cpp expected_csv_files_match checks (without the byte
# order mark; the defaults put EF BB BF before it).
EXPECTED_DEFAULT = (
    "time_utc,out1.v_V,out1.i_A,temp.ext_\u00b0C,marker\r\n"
    "2025-12-20T14:03:00.000Z,12.020,0.5020,,\r\n"
    '2025-12-20T14:03:01.000Z,12.070,0.5070,,"Start, ""load"" on"\r\n'
    "2025-12-20T14:03:02.000Z,12.120,0.5120,,\r\n"
    '2025-12-20T14:03:03.000Z,,,,"The supply does not answer. | Link back."\r\n'
    "2025-12-20T14:03:04.000Z,12.220,0.5220,,\r\n"
    '2025-12-20T14:03:05.000Z,12.270,0.5270,21.7,"After the end \u00fc"\r\n'
).encode("utf-8")


def sample() -> bytes:
    return (DATA / "sample.rec").read_bytes()


def marks():
    return rec2csv.parse_marks((DATA / "sample_marks.bin").read_bytes())[0]


class CrcTest(unittest.TestCase):
    def test_vectors(self):
        self.assertEqual(rec2csv.crc16_ccitt(b"123456789"), 0x29B1)


class GoldenFileTest(unittest.TestCase):
    def test_header(self):
        p = rec2csv.parse_part(sample())
        h = p.header
        self.assertEqual(h.kind, rec2csv.KIND_STEPS)
        self.assertEqual(h.step_ms, 1000)
        self.assertEqual(h.part, 1)
        self.assertEqual(h.start_unix_ms, 1766239380000)
        self.assertEqual(h.start_boot_ms, 52000)
        self.assertEqual(h.rec_id, b"r12")
        self.assertEqual(h.name, b"Bench test")
        self.assertEqual(h.model, b"RD6024")
        self.assertEqual([c.name for c in h.channels], [b"out1.v", b"out1.i", b"temp.ext"])
        self.assertEqual([c.decimals for c in h.channels], [3, 4, 1])
        self.assertEqual(h.channels[2].unit, "\u00b0C".encode())

    def test_values_and_gaps(self):
        p = rec2csv.parse_part(sample())
        self.assertEqual(len(p.records), 6)
        self.assertEqual(p.bad_records, 0)
        self.assertFalse(p.partial_tail)
        self.assertEqual(p.gaps(), (1, 1000))
        self.assertEqual(p.length_ms(), 6000)
        self.assertEqual([r.count for r in p.records], [5, 5, 5, 0, 5, 5])
        means_v = [12.02, 12.07, 12.12, None, 12.22, 12.27]
        for r, want in zip(p.records, means_v):
            if want is None:
                self.assertEqual(r.values[0], (None, None, None))
            else:
                self.assertAlmostEqual(r.values[0][2], want, places=5)
        vmin, vmax, vmean = p.records[0].values[0]
        self.assertAlmostEqual(vmin, 12.0, places=6)
        self.assertAlmostEqual(vmax, 12.04, places=5)
        # Step 1: one read without a current; the mean is of the other four.
        self.assertAlmostEqual(p.records[1].values[1][2], (0.505 + 0.506 + 0.508 + 0.509) / 4, places=6)
        # temp.ext: missing (never 0) until the probe in step 5.
        for r in p.records[:5]:
            self.assertEqual(r.values[2], (None, None, None))
        self.assertAlmostEqual(p.records[5].values[2][0], 21.5, places=5)
        self.assertAlmostEqual(p.records[5].values[2][2], 21.7, places=5)
        self.assertAlmostEqual(p.records[5].values[2][1], 21.9, places=5)

    def test_readings_part(self):
        p = rec2csv.parse_part((DATA / "sample_r1.rec").read_bytes())
        self.assertEqual(p.header.kind, rec2csv.KIND_READINGS)
        self.assertEqual(p.header.start_unix_ms, 0)
        self.assertEqual(p.header.source, "run")
        self.assertEqual(len(p.records), 10)
        self.assertEqual([r.t_ms for r in p.records][:3], [20, 220, 420])
        self.assertIsNone(p.records[3].values[0][2])
        self.assertEqual(p.records[9].values[0][2], 9.5)
        self.assertEqual([r.values[1][2] for r in p.records][:4], [0.0, 0.0, 0.0, 1.0])
        self.assertEqual(p.gaps(), (1, 1600))
        self.assertEqual(p.length_ms(), 3420)

    def test_marks(self):
        data = (DATA / "sample_marks.bin").read_bytes()
        self.assertEqual(len(data), 5 * 256)
        ms, bad = rec2csv.parse_marks(data)
        self.assertEqual(bad, 0)
        self.assertEqual(len(ms), 5)
        self.assertEqual(ms[1].name, b"link_lost")
        self.assertEqual(ms[1].text, b"The supply does not answer.")
        self.assertEqual(ms[1].level, 1)
        self.assertEqual(ms[4].part, 2)
        self.assertEqual(ms[4].name, b"recording_resumed")
        damaged = bytearray(data)
        damaged[256 + 100] ^= 1
        ms, bad = rec2csv.parse_marks(bytes(damaged))
        self.assertEqual((len(ms), bad), (4, 1))


class DamageTest(unittest.TestCase):
    def test_corrupted_record_is_skipped_and_counted(self):
        data = bytearray(sample())
        data[512 + 1 * 40 + 9] ^= 0x01  # a value byte of step 1
        p = rec2csv.parse_part(bytes(data))
        self.assertEqual(p.bad_records, 1)
        self.assertFalse(p.records[1].ok)
        self.assertEqual(p.records[1].t_ms, 1000)  # its place is kept
        self.assertEqual(p.gaps(), (2, 2000))
        csv = rec2csv.export([p], [], rec2csv.CsvOptions(markers=False))
        self.assertIn(b"2025-12-20T14:03:01.000Z,,,\r\n", csv)
        self.assertEqual(csv.count(b"\r\n"), 7)

    def test_corrupted_reading_has_no_row(self):
        data = bytearray((DATA / "sample_r1.rec").read_bytes())
        data[512 + 2 * 16 + 15] ^= 0x10
        p = rec2csv.parse_part(bytes(data))
        self.assertEqual(p.bad_records, 1)
        csv = rec2csv.export([p], [], rec2csv.CsvOptions(time="seconds", markers=False))
        self.assertNotIn(b"0.420", csv)
        self.assertEqual(csv.count(b"\r\n"), 10)

    def test_torn_last_record_is_ignored(self):
        p = rec2csv.parse_part(sample()[:-7])
        self.assertEqual(len(p.records), 5)
        self.assertTrue(p.partial_tail)
        self.assertEqual(p.bad_records, 0)

    def test_header_refusals(self):
        data = bytearray(sample())
        data[8] = 2
        with self.assertRaises(rec2csv.FormatError) as e:
            rec2csv.parse_part(bytes(data))
        self.assertEqual(str(e.exception), "This part is in format version 2; this reader knows version 1 only.")
        text_mode = sample().replace(b"RDCREC\r\n", b"RDCREC\n", 1)
        with self.assertRaises(rec2csv.FormatError) as e:
            rec2csv.parse_part(text_mode)
        self.assertIn("text-mode", str(e.exception))
        data = bytearray(sample())
        data[300] ^= 1
        with self.assertRaises(rec2csv.FormatError) as e:
            rec2csv.parse_part(bytes(data))
        self.assertIn("CRC-32", str(e.exception))
        with self.assertRaises(rec2csv.FormatError):
            rec2csv.parse_part(b"RDCREC\r\n")


class CsvTest(unittest.TestCase):
    """The same bytes as the C++ formatter (the expected files are written by test_rec_csv)."""

    def test_default_choices(self):
        out = rec2csv.export([rec2csv.parse_part(sample())], marks(), rec2csv.CsvOptions(bom=False))
        self.assertEqual(out, EXPECTED_DEFAULT)
        self.assertEqual(out, (DATA / "sample_expected.csv").read_bytes())

    def test_default_has_the_byte_order_mark(self):
        out = rec2csv.export([rec2csv.parse_part(sample())], marks(), rec2csv.CsvOptions())
        self.assertEqual(out, b"\xef\xbb\xbf" + EXPECTED_DEFAULT)
        self.assertEqual(out, (DATA / "sample_expected_bom.csv").read_bytes())

    def test_semicolon_decimal_comma_local_all(self):
        o = rec2csv.CsvOptions(delimiter="semicolon", decimal="comma", time="local", tz_offset_min=60, values="all",
                                bom=False)
        out = rec2csv.export([rec2csv.parse_part(sample())], marks(), o)
        self.assertEqual(out, (DATA / "sample_expected_all.csv").read_bytes())
        self.assertIn(b"2025-12-20T15:03:05.000+01:00;12,250;12,270;12,290;", out)

    def test_readings_tab_seconds(self):
        o = rec2csv.CsvOptions(delimiter="tab", time="seconds", values="all", markers=False, bom=False)
        out = rec2csv.export([rec2csv.parse_part((DATA / "sample_r1.rec").read_bytes())], [], o)
        self.assertEqual(out, (DATA / "sample_r1_expected.csv").read_bytes())
        self.assertTrue(out.startswith(b"time_s\tout1.v_V\tout1.on\r\n0.020\t5.000\t0\r\n"))
        self.assertIn(b"0.620\t\t1\r\n", out)  # missing: an empty cell

    def test_range(self):
        o = rec2csv.CsvOptions(time="seconds", bom=False)
        out = rec2csv.export([rec2csv.parse_part(sample())], marks(), o, 1500, 4000)
        self.assertEqual(
            out.decode("utf-8"),
            "time_s,out1.v_V,out1.i_A,temp.ext_\u00b0C,marker\r\n"
            '2.000,12.120,0.5120,,"Start, ""load"" on"\r\n'
            '3.000,,,,"The supply does not answer. | Link back."\r\n',
        )

    def test_parts_follow_each_other(self):
        p1 = rec2csv.parse_part((DATA / "sample_r1.rec").read_bytes())
        p2 = rec2csv.parse_part((DATA / "sample_r1.rec").read_bytes())
        p2.header.part = 2
        out = rec2csv.export([p1, p2], [], rec2csv.CsvOptions(time="seconds", markers=False))
        self.assertIn(b"3.420,9.500,1\r\n3.440,5.000,0\r\n", out)

    def test_a_clean_reboot_places_the_next_part_by_the_saved_running_length(self):
        # A clean reboot closes a part with its last time step only partly filled and saves the
        # real running length in info.json (parts[].length_ms). The next part (no clock) must follow
        # that length, not the file's extent, or its rows come up to a step late.
        p1 = rec2csv.parse_part(sample())
        p2 = rec2csv.parse_part(sample())
        p2.header.part = 2
        extent = p1.length_ms()
        ran = extent - p1.header.step_ms // 2
        opts = rec2csv.CsvOptions(time="seconds", markers=False, bom=False)

        def first_row_of_part2(parts):
            rows = rec2csv.export(parts, [], opts).split(b"\r\n")[1:]  # without the header
            return float(rows[len(p1.records)].split(b",")[0])

        self.assertAlmostEqual(first_row_of_part2([p1, p2]), extent / 1000)
        rec2csv.apply_info_clock([p1, p2], {"parts": [{"k": 1, "length_ms": ran}, {"k": 2}]})
        self.assertEqual(p1.ran_ms, ran)
        self.assertAlmostEqual(first_row_of_part2([p1, p2]), ran / 1000)
        # without a saved length (an unclean shutdown) the file's extent places it, as before
        p1.ran_ms = None
        self.assertAlmostEqual(first_row_of_part2([p1, p2]), extent / 1000)

    def test_numbers(self):
        f = rec2csv.fmt_number
        self.assertEqual(f(12.345600128173828, 3, "."), b"12.346")
        self.assertEqual(f(12.5, 0, "."), b"13")
        self.assertEqual(f(-12.5, 0, "."), b"-13")
        self.assertEqual(f(0.125, 2, "."), b"0.13")
        self.assertEqual(f(-0.0001, 3, "."), b"0.000")
        self.assertEqual(f(-0.5, 3, ","), b"-0,500")
        self.assertEqual(f(5.0, 9, "."), b"5.000000")
        self.assertEqual(f(None, 3, "."), b"")
        self.assertEqual(f(math.inf, 3, "."), b"")
        self.assertEqual(f(1e20, 3, "."), b"")

    def test_times(self):
        self.assertEqual(rec2csv.fmt_iso(1766239380000, 0, True), b"2025-12-20T14:03:00.000Z")
        self.assertEqual(rec2csv.fmt_iso(1766239380000, -330, False), b"2025-12-20T08:33:00.000-05:30")
        self.assertEqual(rec2csv.fmt_iso(1767223800000, 60, False), b"2026-01-01T00:30:00.000+01:00")
        self.assertEqual(rec2csv.fmt_iso(1709164800000, 0, True), b"2024-02-29T00:00:00.000Z")

    def test_decimal_comma_needs_another_delimiter(self):
        with self.assertRaises(ValueError):
            rec2csv.export([rec2csv.parse_part(sample())], [], rec2csv.CsvOptions(decimal="comma"))

    def test_file_names(self):
        n = rec2csv.csv_file_name
        self.assertEqual(n(b"Bench test", 1766239380000), "Bench_test_2025-12-20_140300.csv")
        self.assertEqual(n("B\u00fcrotest: 5 A / 12 V".encode(), 1766239380000), "B_rotest_5_A_12_V_2025-12-20_140300.csv")
        self.assertEqual(n(b"..hidden..", 1766239380000), "hidden_2025-12-20_140300.csv")
        self.assertEqual(n(b"v1.2-test", 0), "v1.2-test.csv")
        self.assertEqual(n(b"", 1766239380000), "recording_2025-12-20_140300.csv")
        self.assertEqual(n("\u20ac\u20ac".encode(), 0), "recording.csv")
        self.assertEqual(n(b"x" * 60, 0), "x" * 48 + ".csv")


class CommandLineTest(unittest.TestCase):
    def test_writes_the_expected_csv(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = os.path.join(tmp, "out.csv")
            err = io.StringIO()
            with redirect_stderr(err):
                rc = rec2csv.main([str(DATA / "sample.rec"), "--marks", str(DATA / "sample_marks.bin"), "-o", out])
            self.assertEqual(rc, 0)
            self.assertEqual(Path(out).read_bytes(), b"\xef\xbb\xbf" + EXPECTED_DEFAULT)
            self.assertIn("1 gap (1 s)", err.getvalue())

    def test_finds_marks_next_to_the_parts(self):
        # A recording's directory, as on the controller: p1.rec and marks.bin side by side.
        with tempfile.TemporaryDirectory() as tmp:
            rec_dir = Path(tmp) / "r12"
            rec_dir.mkdir()
            (rec_dir / "p1.rec").write_bytes(sample())
            (rec_dir / "marks.bin").write_bytes((DATA / "sample_marks.bin").read_bytes())
            out = Path(tmp) / "out.csv"

            def run(*extra):
                with redirect_stderr(io.StringIO()):
                    self.assertEqual(rec2csv.main([str(rec_dir / "p1.rec"), "-o", str(out), *extra]), 0)
                return out.read_bytes()

            self.assertEqual(run(), (DATA / "sample_expected_bom.csv").read_bytes())
            self.assertEqual(run("--no-bom"), (DATA / "sample_expected.csv").read_bytes())
            no_marks = run("--no-marks", "--no-bom")
            self.assertTrue(no_marks.startswith(b"time_utc,out1.v_V,out1.i_A,temp.ext_\xc2\xb0C\r\n"))
            self.assertNotIn(b"Link back", no_marks)

    def test_takes_the_clock_from_info_json(self):
        # A part that began before the clock was set: the header has no clock, info.json the start
        # the controller filled in later. The same CSV as the C++ formatter's
        # (test_rec_csv.cpp info_json_gives_the_clock_a_header_lacks).
        with tempfile.TemporaryDirectory() as tmp:
            rec_dir = Path(tmp) / "r3"
            rec_dir.mkdir()
            (rec_dir / "p1.rec").write_bytes((DATA / "sample_r1.rec").read_bytes())
            info = {"format": 1, "id": "r3", "name": "Soft start", "step_ms": 0,
                    "parts": [{"k": 1, "start_unix_ms": 1766239380000, "start_boot_ms": 1000}]}
            (rec_dir / "info.json").write_text(json.dumps(info), encoding="utf-8")
            out = Path(tmp) / "out.csv"
            with redirect_stderr(io.StringIO()):
                self.assertEqual(rec2csv.main([str(rec_dir / "p1.rec"), "--no-marks", "--no-bom", "-o", str(out)]), 0)
            self.assertEqual(out.read_bytes(), (DATA / "sample_r1_info_expected.csv").read_bytes())
            # The default file name has the start too.
            cwd = os.getcwd()
            os.chdir(tmp)
            try:
                with redirect_stderr(io.StringIO()):
                    self.assertEqual(rec2csv.main([str(rec_dir / "p1.rec"), "--no-marks"]), 0)
                self.assertTrue((Path(tmp) / "Soft_start_2025-12-20_140300.csv").is_file())
            finally:
                os.chdir(cwd)
            # A header with its own clock keeps it; an info.json that cannot be read is skipped.
            parts = [rec2csv.parse_part(sample())]
            self.assertEqual(rec2csv.apply_info_clock(parts, {"parts": [{"k": 1, "start_unix_ms": 5}]}), 0)
            self.assertEqual(parts[0].header.start_unix_ms, 1766239380000)
            (rec_dir / "info.json").write_text("{not json", encoding="utf-8")
            err = io.StringIO()
            with redirect_stderr(err):
                self.assertEqual(rec2csv.main([str(rec_dir / "p1.rec"), "--no-marks", "--no-bom", "-o", str(out)]), 0)
            self.assertIn("cannot be read", err.getvalue())
            self.assertTrue(out.read_bytes().startswith(b"time_s,"))  # no clock: seconds

    def test_marker_column_stays_without_a_marks_file(self):
        # As the API's markers=true: the column is there, empty.
        with tempfile.TemporaryDirectory() as tmp:
            part = Path(tmp) / "p1.rec"
            part.write_bytes((DATA / "sample_r1.rec").read_bytes())
            out = Path(tmp) / "out.csv"
            with redirect_stderr(io.StringIO()):
                self.assertEqual(rec2csv.main([str(part), "--no-bom", "-o", str(out)]), 0)
            data = out.read_bytes()
            self.assertTrue(data.startswith(b"time_s,out1.v_V,out1.on,marker\r\n0.020,5.000,0,\r\n"))

    def test_reports_bad_records(self):
        with tempfile.TemporaryDirectory() as tmp:
            bad = os.path.join(tmp, "p1.rec")
            data = bytearray(sample())
            data[512 + 4 * 40 + 20] ^= 0x01
            Path(bad).write_bytes(bytes(data))
            out = os.path.join(tmp, "out.csv")
            err = io.StringIO()
            with redirect_stderr(err):
                rc = rec2csv.main([bad, "--time", "seconds", "-o", out])
            self.assertEqual(rc, 0)
            self.assertIn("1 bad record skipped", err.getvalue())
            self.assertIn(b"4.000,,,,\r\n", Path(out).read_bytes())  # the marker column, empty

    def test_refuses_with_a_sentence(self):
        with tempfile.TemporaryDirectory() as tmp:
            bad = os.path.join(tmp, "p1.rec")
            Path(bad).write_bytes(b"not a recording" * 50)
            err = io.StringIO()
            with redirect_stderr(err):
                rc = rec2csv.main([bad, "-o", os.path.join(tmp, "x.csv")])
            self.assertEqual(rc, 1)
            self.assertIn("not a recording part", err.getvalue())
            err = io.StringIO()
            with redirect_stderr(err):
                rc = rec2csv.main([str(DATA / "sample.rec"), "--decimal", "comma", "-o", os.path.join(tmp, "y.csv")])
            self.assertEqual(rc, 1)
            self.assertIn("decimal comma", err.getvalue())


if __name__ == "__main__":
    unittest.main()
