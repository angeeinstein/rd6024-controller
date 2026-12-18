"""Tests for rdlib, rd_sim and rd_probe. Run from the repository root:

    python -m unittest discover -s tools/tests -v
"""

from __future__ import annotations

import csv
import io
import json
import os
import sys
import tempfile
import threading
import unittest
from contextlib import redirect_stdout

TOOLS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
sys.path.insert(0, os.path.abspath(TOOLS))

import rd_probe  # noqa: E402
import rd_sim  # noqa: E402
import rdlib  # noqa: E402


class FramingTest(unittest.TestCase):
    def test_crc_known_frame(self):
        # Read 1 holding register at 0 from address 1: the well-known frame 01 03 00 00 00 01 84 0A.
        self.assertEqual(rdlib.build_read(1, 0, 1).hex(" "), "01 03 00 00 00 01 84 0a")

    def test_crc_ok_detects_corruption(self):
        frame = bytearray(rdlib.build_read(1, 8, 11))
        self.assertTrue(rdlib.crc_ok(bytes(frame)))
        frame[3] ^= 0x01
        self.assertFalse(rdlib.crc_ok(bytes(frame)))

    def test_write_multiple_frame(self):
        frame = rdlib.build_write_multiple(1, 48, [2026, 12, 18, 9, 30, 0])
        self.assertEqual(frame[:7], bytes([1, 0x10, 0, 48, 0, 6, 12]))
        self.assertEqual(len(frame), 9 + 12)
        self.assertTrue(rdlib.crc_ok(frame))

    def test_sim_split_frame(self):
        self.assertIsNone(rd_sim.split_frame(b"\x01"))
        self.assertEqual(rd_sim.split_frame(rdlib.build_read(1, 0, 4) + b"\x01"), 8)
        multi = rdlib.build_write_multiple(1, 8, [1, 2])
        self.assertIsNone(rd_sim.split_frame(multi[:-1]))
        self.assertEqual(rd_sim.split_frame(multi), len(multi))


class ModelTest(unittest.TestCase):
    def test_model_ids(self):
        self.assertEqual(rdlib.model_for_id(60241).name, "RD6024")
        self.assertEqual(rdlib.model_for_id(60062).name, "RD6006")
        self.assertEqual(rdlib.model_for_id(60065).name, "RD6006P")
        self.assertEqual(rdlib.model_for_id(60301).name, "RD6030")
        self.assertIsNone(rdlib.model_for_id(12345))

    def test_decode_scaling_per_model(self):
        regs = {8: 1234, 9: 500, 10: 1200, 11: 480, 12: 0, 13: 5760, 14: 6500}
        rd6024 = rdlib.decode(regs, rdlib.model_by_name("RD6024"))
        self.assertAlmostEqual(rd6024["v_set"], 12.34)
        self.assertAlmostEqual(rd6024["i_set"], 5.00)
        self.assertAlmostEqual(rd6024["p_out"], 57.60)
        rd6006 = rdlib.decode(regs, rdlib.model_by_name("RD6006"))
        self.assertAlmostEqual(rd6006["i_set"], 0.500)

    def test_decode_range_model_uses_register_20(self):
        model = rdlib.model_by_name("RD6012P")
        self.assertAlmostEqual(rdlib.decode({9: 10000, 20: 0}, model)["i_set"], 1.0)
        self.assertAlmostEqual(rdlib.decode({9: 10000, 20: 1}, model)["i_set"], 10.0)

    def test_decode_signed_temperature_and_32_bit(self):
        out = rdlib.decode({4: 1, 5: 7, 38: 1, 39: 0}, None)
        self.assertEqual(out["int_temp_c"], -7)
        self.assertAlmostEqual(out["ah"], 65.536)

    def test_probe_never_writes_dangerous_registers(self):
        self.assertEqual(rdlib.PROBE_WRITABLE & {18, 19, 256}, set())
        self.assertEqual(rdlib.PROBE_WRITABLE & rdlib.NEVER_WRITE, set())


class WithSimulator(unittest.TestCase):
    """Runs the probe against rd_sim over TCP, as a user would against a real supply."""

    def setUp(self):
        self.sim = rd_sim.SimRiden("RD6024", latency_ms=2)
        self.server = rd_sim.SimServer(self.sim, port=0)
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()
        self.tmp = tempfile.TemporaryDirectory()
        self.results = os.path.join(self.tmp.name, "results.json")

    def tearDown(self):
        self.server.shutdown()
        self.server.server_close()
        self.tmp.cleanup()

    def probe(self, *argv: str) -> str:
        buf = io.StringIO()
        with redirect_stdout(buf):
            code = rd_probe.main(["--port", self.server.url, "--baud", "115200", "--yes",
                                  "--results", self.results, *argv])
        self.assertEqual(code, 0, buf.getvalue())
        return buf.getvalue()

    def last_run(self) -> dict:
        with open(self.results, encoding="utf-8") as f:
            return json.load(f)["runs"][-1]

    def test_identify(self):
        out = self.probe("identify")
        self.assertIn("RD6024", out)
        data = self.last_run()["data"]
        self.assertEqual(data["decoded"]["model_id"], 60241)
        self.assertEqual(data["decoded"]["firmware"], "1.36")

    def test_dump_reads_every_group_as_a_block(self):
        self.probe("dump", "--scan", "120-130")
        data = self.last_run()["data"]
        self.assertTrue(all(g["block"] for g in data["groups"].values()))
        self.assertAlmostEqual(data["decoded"]["v_set"], 5.0)
        self.assertAlmostEqual(data["decoded"]["v_in"], 65.0)
        self.assertEqual(data["decoded"]["m1"]["v"], 2.0)
        self.assertEqual(len(data["scan"]), 11)

    def test_speed(self):
        self.probe("speed", "--count", "5")
        data = self.last_run()["data"]
        self.assertEqual(len(data["patterns"]), len(rd_probe.SPEED_PATTERNS))
        self.assertTrue(all(p["ok"] == 5 for p in data["patterns"]))
        self.assertEqual(data["block_sizes"]["120"], "ok")

    def test_watch(self):
        self.probe("watch", "--rate", "20", "--seconds", "0.3")
        self.assertGreater(self.last_run()["data"]["samples"], 2)

    def test_write_test_restores_setpoints_and_sets_clock(self):
        before = list(self.sim.regs[8:10])
        self.probe("write-test")
        self.assertEqual(self.sim.regs[8:10], before)
        written = {reg for reg, _ in self.sim.writes}
        self.assertTrue(written <= rdlib.PROBE_WRITABLE, written)
        self.assertEqual(self.sim.refused_writes, [])
        self.assertNotEqual(self.sim.regs[48], 2026 - 1)

    def test_write_test_without_a_person_writes_nothing(self):
        # No --yes and stdin closed (e.g. redirected from an empty file): that is not consent.
        import builtins

        def eof(_prompt=""):
            raise EOFError

        original_input = builtins.input
        builtins.input = eof
        try:
            buf = io.StringIO()
            with redirect_stdout(buf):
                code = rd_probe.main(["--port", self.server.url, "--baud", "115200",
                                      "--results", self.results, "write-test"])
        finally:
            builtins.input = original_input
        self.assertEqual(code, 1)
        self.assertEqual(self.sim.writes, [])
        self.assertEqual(self.last_run()["data"]["error"], "cancelled")

    def test_write_test_restores_setpoints_when_readback_fails(self):
        before = list(self.sim.regs[8:10])
        original = rd_probe.time_until

        def failing_readback(*_a, **_k):
            raise rdlib.ModbusTimeout("simulated lost answer")

        rd_probe.time_until = failing_readback
        try:
            buf = io.StringIO()
            with redirect_stdout(buf):
                code = rd_probe.main(["--port", self.server.url, "--baud", "115200", "--yes",
                                      "--results", self.results, "write-test"])
        finally:
            rd_probe.time_until = original
        self.assertEqual(code, 1)
        self.assertEqual(self.sim.regs[8:10], before)
        self.assertTrue(self.last_run()["data"]["setpoints_restored"])

    def test_write_test_restores_with_single_writes_when_multiple_is_refused(self):
        self.sim.reject_write_multiple = True  # a firmware with function 6 but without 16
        before = list(self.sim.regs[8:10])
        buf = io.StringIO()
        with redirect_stdout(buf):
            code = rd_probe.main(["--port", self.server.url, "--baud", "115200", "--yes",
                                  "--results", self.results, "write-test"])
        self.assertEqual(code, 1)  # the multiple-write test fails, as it should
        self.assertEqual(self.sim.regs[8:10], before)
        data = self.last_run()["data"]
        self.assertTrue(data["setpoints_restored"])
        self.assertTrue(all(t["restored"] for t in data["tests"]))

    def test_write_test_rereads_after_confirmation(self):
        original_ask = rd_probe.ask
        try:
            # The output is switched on at the front panel while the question waits.
            def output_on(question, args, default=""):
                self.sim.regs[18] = 1
                return original_ask(question, args, default)

            rd_probe.ask = output_on
            buf = io.StringIO()
            with redirect_stdout(buf):
                code = rd_probe.main(["--port", self.server.url, "--baud", "115200", "--yes",
                                      "--results", self.results, "write-test"])
            self.assertEqual(code, 1)
            self.assertEqual(self.sim.writes, [])

            # The setpoint is changed at the panel while the question waits: that value is restored.
            self.sim.regs[18] = 0

            def new_setpoint(question, args, default=""):
                self.sim.regs[8] = 1234
                return original_ask(question, args, default)

            rd_probe.ask = new_setpoint
            with redirect_stdout(buf):
                code = rd_probe.main(["--port", self.server.url, "--baud", "115200", "--yes",
                                      "--results", self.results, "write-test"])
            self.assertEqual(code, 0)
            self.assertEqual(self.sim.regs[8], 1234)
        finally:
            rd_probe.ask = original_ask

    def test_write_test_refuses_when_output_is_on(self):
        self.sim.regs[18] = 1
        buf = io.StringIO()
        with redirect_stdout(buf):
            code = rd_probe.main(["--port", self.server.url, "--baud", "115200", "--yes",
                                  "--results", self.results, "write-test"])
        self.assertEqual(code, 1)
        self.assertEqual(self.sim.writes, [])

    def test_safe_writer_refuses_output_register(self):
        client = rdlib.RtuClient(self.server.url, 115200)
        try:
            with self.assertRaises(RuntimeError):
                rd_probe.SafeWriter(client).write_single(18, 1)
        finally:
            client.close()
        self.assertEqual(self.sim.regs[18], 0)

    def test_sim_cv_cc_and_keypad(self):
        client = rdlib.RtuClient(self.server.url, 115200)
        try:
            client.write_single(18, 1)  # direct client: only the test turns the simulated output on
            regs = dict(zip(range(8, 19), client.read_holding(8, 11)))
            values = rdlib.decode(regs, self.sim.model)
            self.assertEqual(values["mode"], "CV")
            self.assertAlmostEqual(values["i_out"], 0.5)  # 5 V into 10 ohm
            self.assertTrue(values["keypad_lock"])
            client.write_single(9, 20)  # 0.2 A: current limited
            values = rdlib.decode(dict(zip(range(8, 19), client.read_holding(8, 11))), self.sim.model)
            self.assertEqual(values["mode"], "CC")
            self.assertAlmostEqual(values["v_out"], 2.0)
            with self.assertRaises(rdlib.ModbusException):
                client.write_single(56, 1)  # calibration: refused by the simulator
        finally:
            client.close()

    def test_unanswered_request_times_out(self):
        client = rdlib.RtuClient(self.server.url, 115200, address=7, timeout_s=0.1)
        try:
            with self.assertRaises(rdlib.ModbusTimeout):
                client.read_holding(0, 4)
        finally:
            client.close()

    def test_scan_diff_finds_the_changed_setting(self):
        original_ask = rd_probe.ask

        def fake_ask(question, args, default=""):
            if "press Enter" in question:
                self.sim.regs[150] = 1234  # "the user changed a setting on the front panel"
            return original_ask(question, args, default)

        rd_probe.ask = fake_ask
        try:
            self.probe("scan-diff", "--range", "100-160")
        finally:
            rd_probe.ask = original_ask
        change = self.last_run()["data"]["changes"][0]
        self.assertEqual(change["changed"], {"150": [0, 1234]})

    def test_sniff_never_sends_and_classifies_chunks(self):
        import socket
        import time as _time

        received = []
        listener = socket.socket()
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)

        def talker():
            conn, _ = listener.accept()
            conn.settimeout(0.5)
            # pyserial's socket:// open() empties the input buffer after connecting, like a real
            # port that starts listening: wait until the sniffer surely listens before talking.
            _time.sleep(0.3)
            conn.sendall(b"AT+CWMODE=1\r\n")
            _time.sleep(0.1)
            conn.sendall(rdlib.build_read(1, 0, 4))
            try:
                received.append(conn.recv(100))
            except OSError:
                pass
            conn.close()

        t = threading.Thread(target=talker, daemon=True)
        t.start()
        port = listener.getsockname()[1]
        buf = io.StringIO()
        with redirect_stdout(buf):
            rd_probe.main(["--port", f"socket://127.0.0.1:{port}", "--baud", "115200",
                           "--results", self.results, "sniff", "--seconds", "1.0"])
        t.join(2)
        listener.close()
        kinds = [c["kind"] for c in self.last_run()["data"]["chunks"]]
        self.assertEqual(kinds, ["text", "Modbus RTU frame (CRC ok)"])
        self.assertEqual(b"".join(received), b"")  # the sniffer sent nothing

    def test_report(self):
        self.probe("identify")
        self.probe("speed", "--count", "3")
        md = os.path.join(self.tmp.name, "r.md")
        rd_probe.main(["--results", self.results, "report", "--md", md])
        with open(md, encoding="utf-8") as f:
            text = f.read()
        self.assertIn("**RD6024**", text)
        self.assertIn("| status block 8-18 |", text)


class RangeModelWatch(unittest.TestCase):
    """RD6012P: the current divisor depends on register 20, so watch must read it."""

    def test_watch_decodes_current_with_the_range(self):
        sim = rd_sim.SimRiden("RD6012P", latency_ms=1)
        sim.regs[20] = 0          # 6 A range: 0.1 mA per unit
        sim.regs[9] = 10000       # 1.0 A in that range (10 A if decoded with the wrong divisor)
        server = rd_sim.SimServer(sim, port=0)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        with tempfile.TemporaryDirectory() as tmp:
            csv_path = os.path.join(tmp, "w.csv")
            buf = io.StringIO()
            with redirect_stdout(buf):
                rd_probe.main(["--port", server.url, "--baud", "115200", "--yes",
                               "--results", os.path.join(tmp, "r.json"),
                               "watch", "--rate", "20", "--seconds", "0.2", "--csv", csv_path])
            server.shutdown()
            server.server_close()
            with open(csv_path, encoding="utf-8") as f:
                rows = list(csv.DictReader(f))
        self.assertTrue(rows)
        self.assertAlmostEqual(float(rows[0]["i_set"]), 1.0)


if __name__ == "__main__":
    unittest.main()
