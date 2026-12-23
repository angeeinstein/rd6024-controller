"""The controller's Benchlink part (src/bench), tested on a PC against a simulated controller.

1. Benchlink's own device test tool (benchlink-agent conform) checks the description, every
   read-only answer, STOP, reconnects and the live values.
2. A small hub sends what the tool does not: setpoints, STOP and its release, protections, and every
   action's request to the controller (compared with docs/spec/api.md).

    cmake -S test_bench -B build/bench && cmake --build build/bench -j
    python test_bench/test_bench.py            (needs: pip install websockets)
"""

import asyncio
import base64
import json
import os
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path

BUILD = Path(os.environ.get("BENCH_BUILD", Path(__file__).resolve().parents[1] / "build" / "bench"))
BIN = BUILD / "sim_controller"
sys.path.insert(0, str(Path((BUILD / "benchlink_dir.txt").read_text().strip()) / "agent"))

from websockets.asyncio.server import serve  # noqa: E402

from benchlink_agent.conform import Conformance  # noqa: E402

KEY = "k" * 43


class Sim:
    """The simulated controller as a process, with its command line."""

    def __init__(self, port, off_after_s=0):
        self.proc = subprocess.Popen([str(BIN), f"ws://127.0.0.1:{port}", "psu-test", KEY, str(off_after_s)], stdin=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        self.log = []
        self.reader = threading.Thread(target=lambda: self.log.extend(iter(self.proc.stderr.readline, "")), daemon=True)
        self.reader.start()

    async def do(self, line):
        n = len(self.log)
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()
        await self.seen(f"sim: ok {line}", n)

    async def seen(self, text, start=0, timeout=5.0):
        end = time.monotonic() + timeout
        while not any(text in x for x in self.log[start:]):
            if time.monotonic() > end:
                raise AssertionError(f"not seen: {text}\n" + "".join(self.log))
            await asyncio.sleep(0.005)
        return next(x for x in self.log[start:] if text in x)

    def stop(self):
        self.proc.terminate()
        try:
            self.proc.wait(5)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
        self.reader.join(2)
        self.proc.stdin.close()
        self.proc.stderr.close()
        return "".join(self.log)


class ConformTest(unittest.IsolatedAsyncioTestCase):
    async def test_conformance(self):
        lines = []
        tool = Conformance(host="127.0.0.1", port=0, quick=True, ping_interval_s=1, telemetry_interval_s=1, action_timeout_s=5, reply_timeout_s=2, wait_s=10, out=lines.append)
        task = asyncio.ensure_future(tool.run())
        await asyncio.wait_for(tool.listening.wait(), 5)
        sim = Sim(tool.port)
        await sim.do("real on")
        try:
            report = await asyncio.wait_for(task, 100)
        finally:
            log = sim.stop()
        text = "\n".join(lines) + "\n--- device ---\n" + log
        self.assertNotIn("Sanitizer", log)
        self.assertNotIn("runtime error", log)
        self.assertFalse(report.failed, text)
        self.assertEqual([c for c in report.checks if c.status not in ("pass", "skip")], [], text)
        if os.environ.get("BENCH_VERBOSE"):
            print(text)


class Hub:
    def __init__(self):
        self.ws, self.n = None, 0
        self.connected, self.new_msg = asyncio.Event(), asyncio.Event()
        self.msgs = []

    async def handler(self, ws):
        self.hello = json.loads(await ws.recv())
        await ws.send(json.dumps({"type": "welcome", "protocol": 1, "device_id": self.hello["device_id"], "server_time": time.strftime("%Y-%m-%dT%H:%M:%S.000Z", time.gmtime()),
                                  "ping_interval_s": 1, "offline_after_s": 60, "max_frame_bytes": 262144, "chunk_bytes": 49152, "features": ["telemetry", "event_levels", "telemetry_live", "files", "manifest"], "telemetry_interval_s": 1}))
        self.ws = ws
        self.connected.set()
        try:
            async for frame in ws:
                msg = json.loads(frame)
                if msg["type"] == "ping":
                    await ws.send('{"type":"pong"}')
                    continue
                self.msgs.append(msg)
                self.new_msg.set()
        finally:
            self.connected.clear()

    async def wait_for(self, pred, timeout=5.0):
        end = time.monotonic() + timeout
        while True:
            for m in self.msgs:
                if pred(m):
                    return m
            left = end - time.monotonic()
            if left <= 0:
                raise AssertionError(f"timed out; got {[(m.get('type'), m.get('name') or m.get('id')) for m in self.msgs]}")
            self.new_msg.clear()
            try:
                await asyncio.wait_for(self.new_msg.wait(), left)
            except asyncio.TimeoutError:
                pass

    async def send(self, action, args=None, by=None):
        self.n += 1
        await self.ws.send(json.dumps({"type": "request", "id": f"h-{self.n}", "action": action, "args": args or {}, "timeout_ms": 30000, **({"by": by} if by else {})}))
        return f"h-{self.n}"

    async def answer(self, rid, timeout=5.0):
        return await self.wait_for(lambda m: m.get("type") == "response" and m.get("id") == rid, timeout)

    async def call(self, action, args=None, by=None):
        return await self.answer(await self.send(action, args, by))


class DeviceTest(unittest.IsolatedAsyncioTestCase):
    off_after_s = 0

    async def asyncSetUp(self):
        self.hub = Hub()
        self.server = await serve(self.hub.handler, "127.0.0.1", 0)
        self.port = self.server.sockets[0].getsockname()[1]
        self.sim = Sim(self.port, self.off_after_s)
        await asyncio.wait_for(self.hub.connected.wait(), 10)

    async def asyncTearDown(self):
        log = self.sim.stop()
        self.server.close()
        await self.server.wait_closed()
        self.assertNotIn("Sanitizer", log)
        self.assertNotIn("runtime error", log)

    def data(self, r):
        self.assertTrue(r["ok"], r)
        return next(i["data"] for i in r["content"] if i["type"] == "json")

    async def ok(self, action, args=None):
        return self.data(await self.hub.call(action, args))

    async def refused(self, action, args, *parts):
        r = await self.hub.call(action, args)
        self.assertFalse(r["ok"], r)
        for p in parts:
            self.assertIn(p, r["error"])
        return r["error"]

    async def out(self):
        return (await self.ok("get_status"))["outputs"][0]


class OutputTest(DeviceTest):
    async def test_status_and_setpoints(self):
        st = await self.ok("get_status")
        self.assertEqual(st["outputs"][0], {"id": "out1", "enabled": False, "v_set": 12, "i_set": 1, "v_meas": 0, "i_meas": 0, "p_meas": 0, "mode": "OFF"})
        self.assertEqual(st["limits"], {"v_max": 30, "i_max": 5, "p_max": 150})
        self.assertIsNone(st["protection"])
        self.assertIsNone(st["locked"])
        self.assertIsNone(st["temp_probe_c"])  # no probe: unknown, not 0
        t0 = time.monotonic()
        o = (await self.ok("set_output", {"voltage_v": 5, "current_a": 2, "enabled": True}))["outputs"][0]
        self.assertGreater(time.monotonic() - t0, 0.12)  # answered once the supply has it
        self.assertEqual((o["enabled"], o["v_set"], o["i_set"], o["v_meas"], o["mode"]), (True, 5, 2, 5, "CV"))
        await self.refused("set_output", {"voltage_v": 31}, "<= 30")  # the range follows the limits
        await self.refused("set_output", {}, "Give voltage_v")
        await self.refused("set_output", {"voltage_v": 61}, "<= 30")  # above the limit in force
        self.assertEqual((await self.out())["v_set"], 5)

    async def test_a_simulated_supply_is_named_as_one(self):
        self.assertIs((await self.ok("get_status"))["simulated"], False)
        await self.sim.do("simulated on")
        self.assertIs((await self.ok("get_status"))["simulated"], True)

    async def test_the_supply_does_not_take_it(self):
        await self.sim.do("fail")
        await self.refused("set_output", {"voltage_v": 7}, "did not take")

    async def test_an_unknown_supply_is_null_not_zero(self):
        await self.sim.do("link off")
        st = await self.ok("get_status")
        self.assertEqual(set(st["outputs"][0].values()), {"out1", None})
        self.assertEqual((st["protection"], st["supply_answers"], st["input_v"]), ("unknown", False, None))
        self.hub.msgs.clear()
        s = (await self.hub.wait_for(lambda m: m.get("type") == "telemetry", 4))["samples"][-1]["values"]
        self.assertEqual(set(s.values()), {None}, s)

    async def test_stop_and_its_release(self):
        await self.ok("set_output", {"enabled": True})
        await self.sim.do("slow 3000")
        waiting = await self.hub.send("list_recordings")
        r = await self.hub.call("emergency_stop", by={"source": "mcp", "user": "octocat", "client": "Claude"})
        self.assertTrue(r["ok"])
        self.assertIn("confirmed by the supply", json.dumps(r))
        await self.sim.seen("STOP by Claude")
        self.assertFalse((await self.hub.answer(waiting))["ok"])  # ended by the STOP
        self.assertFalse((await self.out())["enabled"])
        for action, args in (("set_output", {"enabled": True}), ("set_output", {"voltage_v": 3}), ("recall_preset", {"n": 1}), ("start_charge", {"battery_id": "b1", "terminal": "battery"}),
                             ("run_sequence", {"sequence_id": "p1"}), ("run_constant_power", {"target_w": 5, "v_max": 5, "i_max": 1})):
            await self.refused(action, args, "STOP", "release_stop")
        self.assertTrue((await self.hub.call("set_output", {"enabled": False}))["ok"])  # off always works
        st = await self.ok("release_stop")
        self.assertEqual((st["stop_active"], st["outputs"][0]["enabled"]), (False, False))
        self.assertTrue((await self.ok("set_output", {"enabled": True}))["outputs"][0]["enabled"])

    async def test_a_stop_is_not_released_while_the_output_is_not_known(self):
        await self.sim.do("link off")
        await self.refused("emergency_stop", None, "STOP is active", "does not answer")
        await self.refused("release_stop", None, "stays active")
        await self.sim.do("link on")
        await self.sim.do("local on")
        await self.refused("release_stop", None, "Local mode")
        await self.sim.do("local off")
        self.assertTrue((await self.ok("get_status"))["stop_active"])
        self.assertFalse((await self.ok("release_stop"))["stop_active"])

    async def test_a_tripped_protection(self):
        await self.ok("set_output", {"enabled": True})
        await self.sim.do("trip OCP")
        st = await self.ok("get_status")
        self.assertEqual(st["protection"], "OCP")
        self.assertIn("reset_protection", st["locked"])
        await self.refused("set_output", {"enabled": True}, "OCP", "reset_protection")
        self.assertTrue((await self.hub.call("set_output", {"voltage_v": 4}))["ok"])  # the cause can be set right first
        r = await self.hub.call("reset_protection")
        self.assertIn("stays off", json.dumps(r))
        self.assertIsNone(self.data(r)["protection"])
        self.assertFalse((await self.out())["enabled"])

    async def test_an_off_is_not_a_reset(self):
        # the supply forgets a trip at the next "off", the controller does not: only reset_protection releases it
        for off in ("set_output", "emergency_stop"):
            await self.ok("set_output", {"enabled": True})
            await self.sim.do("trip OCP")
            self.assertTrue((await self.hub.call(off, {"enabled": False} if off == "set_output" else None))["ok"])
            if off == "emergency_stop":
                await self.ok("release_stop")
            st = await self.ok("get_status")
            self.assertEqual(st["protection"], "OCP")
            self.assertIn("reset_protection", st["locked"])
            for action, args in (("set_output", {"enabled": True}), ("recall_preset", {"n": 1}), ("start_charge", {"battery_id": "b1", "terminal": "battery"}), ("run_sequence", {"sequence_id": "p1"})):
                await self.refused(action, args, "OCP", "reset_protection")
            self.assertIsNone((await self.ok("reset_protection"))["protection"])
        self.assertTrue((await self.ok("set_output", {"enabled": True}))["outputs"][0]["enabled"])

    async def test_a_reset_without_a_trip_changes_nothing(self):
        await self.ok("set_output", {"enabled": True})
        r = await self.hub.call("reset_protection")
        self.assertIn("Nothing was changed", json.dumps(r))
        self.assertTrue((await self.out())["enabled"])
        await self.sim.do("link off")
        await self.refused("reset_protection", None, "does not answer")

    async def test_a_reset_that_fails_leaves_the_trip(self):
        await self.ok("set_output", {"enabled": True})
        await self.sim.do("stuck on")
        await self.sim.do("trip OCP")
        await self.refused("reset_protection", None, "still tripped")
        await self.sim.do("stuck off")
        self.assertTrue((await self.hub.call("set_output", {"enabled": False}))["ok"])
        await self.refused("set_output", {"enabled": True}, "OCP", "reset_protection")
        self.assertIsNone((await self.ok("reset_protection"))["protection"])

    async def test_an_output_that_trips_at_once(self):
        await self.sim.do("tripnext")
        await self.refused("set_output", {"enabled": True}, "OCP", "tripped at once")

    async def test_the_end_of_a_charge(self):
        await self.ok("set_output", {"enabled": True})
        await self.sim.do("charge on")
        self.assertEqual((await self.ok("stop_charge"))["op"], "charge_get")  # its last state, read after the end
        self.assertFalse((await self.out())["enabled"])

    async def test_nothing_is_claimed_before_the_supply_confirms_it(self):
        await self.ok("set_output", {"enabled": True})
        await self.sim.do("charge on")
        await self.sim.do("mute on")
        self.assertIn("has not confirmed", json.dumps(await self.hub.call("stop_charge")))
        self.assertIn("No charge was running", json.dumps(await self.hub.call("stop_charge")))
        self.assertIn("has not confirmed", json.dumps(await self.hub.call("set_output", {"enabled": False})))
        self.assertIn("has not confirmed", json.dumps(await self.hub.call("save_preset", {"n": 1, "voltage_v": 5, "current_a": 1, "ovp_v": 6, "ocp_a": 2})))
        t0 = time.monotonic()
        await self.refused("emergency_stop", None, "STOP is active", "not confirmed")
        self.assertLess(time.monotonic() - t0, 2.4)
        await self.refused("release_stop", None, "not confirmed", "stays active")
        self.assertTrue((await self.ok("get_status"))["stop_active"])
        await self.sim.do("mute off")
        await self.hub.call("emergency_stop")
        self.assertIn("The output stays off", json.dumps(await self.hub.call("release_stop")))
        self.assertIn("No STOP was active", json.dumps(await self.hub.call("release_stop")))

    async def test_a_stop_during_a_long_answer_is_confirmed(self):
        await self.sim.do("settle 400")
        await self.ok("set_output", {"enabled": True})
        await self.sim.do("big 9000000")
        await self.hub.send("get_recording_csv", {"recording_id": "r1"})
        await asyncio.sleep(0.05)
        time.sleep(2.6)  # a slow network: the controller is still sending, longer than a STOP may take
        r = await self.hub.call("emergency_stop")
        self.assertTrue(r["ok"], r)
        self.assertIn("confirmed by the supply", json.dumps(r))

    async def test_a_stop_drops_the_setting_on_its_way(self):
        await self.sim.do("settle 1500")
        waiting = await self.hub.send("set_protection", {"ovp_v": 20})
        await asyncio.sleep(0.5)  # it is accepted, and on its way to the supply
        await self.sim.do("stop")
        r = await self.hub.answer(waiting)
        self.assertFalse(r["ok"], r)
        self.assertIn("STOP was pressed", json.dumps(r))

    async def test_limits_stay_changed_when_a_setpoint_cannot_be_lowered(self):
        await self.sim.do("fail")
        self.assertEqual((await self.ok("set_limits", {"v_max": 10}))["v_max"], 10)
        await self.ok("set_output", {"voltage_v": 5, "current_a": 2})
        self.assertIn("setpoint above them", json.dumps(await self.hub.call("set_limits", {"p_max": 5})))
        await self.sim.do("mute on")
        self.assertIn("not confirmed", json.dumps(await self.hub.call("set_limits", {"v_max": 9})))

    async def test_an_off_with_a_voltage_that_was_not_taken(self):
        await self.sim.do("fail")
        await self.refused("set_output", {"voltage_v": 5, "enabled": False}, "output is off, but")
        await self.sim.do("fail")
        self.assertTrue((await self.hub.call("set_output", {"enabled": False}))["ok"])

    async def test_limits(self):
        r = await self.ok("set_limits", {"v_max": 10})
        self.assertEqual((r["v_max"], r["setpoints_lowered"], r["hardware"]["v_max"]), (10, {"v_set": 10}, 60))
        self.assertEqual((await self.ok("get_limits"))["v_max"], 10)
        await self.refused("set_limits", {}, "Give")

    async def test_the_ranges_follow_the_limits(self):
        def top(manifest, action, arg):
            return next(a for a in manifest["actions"] if a["name"] == action)["input_schema"]["properties"][arg]["maximum"]

        self.assertEqual(top(self.hub.hello["manifest"], "set_output", "voltage_v"), 30)
        self.hub.msgs.clear()
        await self.ok("set_limits", {"v_max": 10})
        m = (await self.hub.wait_for(lambda m: m.get("type") == "manifest"))["manifest"]
        self.assertEqual((top(m, "set_output", "voltage_v"), top(m, "run_constant_power", "v_max"), top(m, "set_limits", "v_max")), (10, 10, 60))
        await self.refused("set_output", {"voltage_v": 11}, "<= 10")

    async def test_the_controllers_own_page(self):
        self.assertEqual(self.hub.hello["manifest"]["local_url"], "http://192.0.2.10")
        await self.sim.do("url http://192.0.2.11")
        m = await self.hub.wait_for(lambda m: m.get("type") == "manifest")
        self.assertEqual(m["manifest"]["local_url"], "http://192.0.2.11")

    async def test_live_values_while_somebody_watches(self):
        await self.hub.ws.send(json.dumps({"type": "telemetry_live", "on": True, "period_s": 0.25, "for_s": 60}))
        await asyncio.sleep(0.5)
        self.hub.msgs.clear()
        await asyncio.sleep(2)
        self.assertGreaterEqual(sum(len(m["samples"]) for m in self.hub.msgs if m["type"] == "telemetry"), 6)

    async def test_an_event_that_resolves_an_alarm(self):
        for name, clears in (("protection_reset", ["protection_tripped"]), ("stop_released", ["stop", "output_on_during_stop"]), ("limits_changed", None)):
            await self.sim.do(f"event info {name} Text.")
            m = await self.hub.wait_for(lambda m: m.get("name") == name)
            self.assertEqual(m.get("clears"), clears)

    async def test_events_and_levels(self):
        for line, level in (("event alarm protection_tripped OVP tripped.", "alarm"), ("event info limits_changed New limits.", "warning")):
            await self.sim.do(line)
            m = await self.hub.wait_for(lambda m: m.get("name") == line.split()[2])
            self.assertEqual((m["level"], m["data"]["message"], m["data"]["utc"]), (level, line.split(" ", 3)[3], "2026-12-23T10:00:00Z"))


# loops four deep, as deep as a program may go
PROGRAM = {"format": 1, "name": "Loops", "max_duration_s": 600, "abort_if": [{"what": "i", "above": 1.5, "for_s": 2}],
           "steps": [{"set": {"v": 5, "i": 1, "on": True}}, {"repeat": {"times": 2, "steps": [{"repeat": {"times": 2, "steps": [{"repeat": {"times": 2, "steps": [{"repeat": {"times": 2, "steps": [{"hold": {"time_s": 1}}]}}]}}]}}]}}]}


class JobTest(DeviceTest):
    """Answers in the form of Benchlink's battery_charger/1, sequencer/1 and recorder/1, and wait_until."""

    async def asyncSetUp(self):
        await super().asyncSetUp()
        await self.sim.do("real on")

    async def test_a_charge(self):
        self.assertEqual((await self.ok("get_charge_status"))["active"], False)
        c = await self.ok("check_charge", {"battery_id": "b1", "terminal": "battery"})
        self.assertEqual((c["ok"], c["message"]), (False, "This looks like 3 cells, not 4."))
        s = await self.ok("start_charge", {"battery_id": "b1", "terminal": "battery"})
        self.assertEqual({k: s[k] for k in ("active", "phase", "text", "soc", "elapsed_s", "remaining_s", "outcome")},
                         {"active": True, "phase": "cc", "text": "Charging at 2.50 A.", "soc": 0.48, "elapsed_s": 1.2, "remaining_s": None, "outcome": "running"})
        self.assertNotIn("elapsed_ms", s)
        self.assertEqual(s["recording"], "r7")
        self.assertEqual((await self.ok("get_charge_history", {"battery_id": "b1"}))["charges"][0]["ah"], 3.2)
        self.assertEqual((await self.ok("stop_charge"))["active"], False)

    async def test_a_program(self):
        self.assertEqual((await self.ok("list_sequences"))["sequences"], [{"id": "builtin:soft-start-12v", "name": "Soft start", "steps": 3}])
        self.assertEqual((await self.ok("save_sequence", {"program": PROGRAM}))["id"], "p3")
        self.assertTrue((await self.ok("check_sequence", {"program": PROGRAM}))["ok"])
        answer = await self.hub.call("run_sequence", {"program": PROGRAM, "record": True})
        self.assertIn("starts without one", answer["content"][0]["text"])
        s = self.data(answer)
        self.assertIsNone(s["recording"])
        self.assertEqual({k: s[k] for k in ("active", "state", "name", "step", "steps", "progress", "elapsed_s", "remaining_s")},
                         {"active": True, "state": "running", "name": "Sweep", "step": 1, "steps": 2, "progress": 0.25, "elapsed_s": 15, "remaining_s": None})
        s = await self.ok("stop_sequence")
        self.assertEqual((s["active"], s["state"], s["progress"], s["step"]), (False, "done", 1, None))
        r = await self.ok("get_sequence_results")
        self.assertEqual([c["name"] for c in r["columns"]], ["step", "v_set", "i_set", "time", "samples", "cc", "at_stop", "p", "v", "i"])
        self.assertEqual((r["name"], r["rows"]), ("Sweep", [[2, 5, 1, 1.5, 3, False, False, 0.5, 4.99, 0.1]]))
        for args in ({}, {"sequence_id": "p1", "program": PROGRAM}):
            await self.refused("run_sequence", args, "either sequence_id")
            c = await self.ok("check_sequence", args)
            self.assertFalse(c["ok"])
            self.assertIn("either sequence_id", c["message"])

    async def test_recordings(self):
        r = (await self.ok("list_recordings"))["recordings"]
        self.assertEqual([(x["id"], x["active"], "cover" in x) for x in r], [("r2", True, False), ("r1", False, False)])
        self.assertTrue((await self.ok("start_recording"))["active"])
        self.assertFalse((await self.ok("stop_recording"))["active"])
        f = next(i for i in (await self.hub.call("get_recording_csv", {"recording_id": "r1"}))["content"] if i["type"] == "file")
        self.assertEqual((f["name"], f["mime_type"], base64.b64decode(f["data"])), ("Old_2026-12-18_100000.csv", "text/csv", b"time,V\n0,1\n"))

    async def test_who_asked(self):
        await self.hub.call("list_batteries", by={"source": "mcp", "user": "octocat", "client": "Claude"})
        await self.sim.do("real off")
        await self.hub.call("list_batteries", by={"source": "dashboard", "user": "octocat"})
        await self.sim.seen("by=Benchlink (octocat) did=-")
        await self.hub.call("delete_battery", {"battery_id": "b1"}, by={"source": "mcp", "user": "octocat", "client": "A very long name\nof an agent that goes on and on"})
        await self.sim.seen("by=Benchlink (A very long nameof an agent that) did=battery deleted")

    async def test_the_dashboard_gets_its_lists_and_checks(self):
        acts = {a["name"]: a for a in self.hub.hello["manifest"]["actions"]}
        self.assertEqual((acts["start_charge"]["check_action"], acts["run_sequence"]["check_action"]), ("check_charge", "check_sequence"))
        self.assertTrue(acts["wait_until"]["concurrent"])
        self.assertEqual({n for n, a in acts.items() if a.get("concurrent")}, {"wait_until"})
        for action, arg, source in (("start_charge", "battery_id", "list_batteries"), ("run_sequence", "sequence_id", "list_sequences"), ("get_recording_csv", "recording_id", "list_recordings"), ("save_battery", "profile_id", "list_charge_profiles")):
            self.assertEqual(acts[action]["input_schema"]["properties"][arg]["ui"]["options_from"]["action"], source)
        # as GET /api/charge/profiles names it
        self.assertEqual(acts["save_battery"]["input_schema"]["properties"]["profile_id"]["ui"]["options_from"]["value"], "profile_id")
        self.assertLess(len(json.dumps(self.hub.hello["manifest"])), 55000)  # the hub takes 65536

    async def test_waiting_for_the_end_of_a_charge(self):
        r = await self.ok("wait_until", {"what": "charge_end"})
        self.assertEqual((r["reached"], r["charge"]["active"]), (True, False))
        await self.ok("start_charge", {"battery_id": "b1", "terminal": "battery"})
        waiting = await self.hub.send("wait_until", {"what": "charge_end", "timeout_s": 20})
        await asyncio.sleep(0.3)
        self.assertTrue((await self.ok("list_batteries"))["batteries"])  # it holds up nobody
        self.assertFalse(any(m.get("id") == waiting for m in self.hub.msgs))
        await self.sim.do("charge off")
        r = self.data(await self.hub.answer(waiting))
        self.assertTrue(r["reached"])
        self.assertIn("The charge has ended", r["message"])

    async def test_waiting_for_a_reading(self):
        await self.sim.do("volts 1")
        waiting = await self.hub.send("wait_until", {"what": "voltage_v", "above": 4, "for_s": 0.5, "timeout_s": 10})
        await asyncio.sleep(0.8)
        t0 = time.monotonic()
        await self.sim.do("volts 5")
        r = self.data(await self.hub.answer(waiting))
        self.assertGreater(time.monotonic() - t0, 0.45)
        self.assertEqual((r["reached"], r["status"]["outputs"][0]["v_meas"]), (True, 5))
        r = await self.ok("wait_until", {"what": "voltage_v", "within": 0.1, "for_s": 1})
        self.assertTrue(r["reached"])
        self.assertGreaterEqual(r["waited_s"], 1)
        r = await self.ok("wait_until", {"what": "current_a", "above": 9, "timeout_s": 1})
        self.assertEqual((r["reached"], r["waited_s"]), (False, 1))
        await self.sim.do("link off")
        r = await self.ok("wait_until", {"what": "voltage_v", "above": 4, "timeout_s": 1})
        self.assertFalse(r["reached"])  # an old value is no value
        self.assertIn("does not answer", r["message"])

    async def test_requests_that_waited_for_a_long_answer(self):
        await self.sim.do("real off")
        await self.sim.do("volts 5")
        await self.sim.do("big 9000000")
        long = await self.hub.send("get_recording_csv", {"recording_id": "r1"})
        await asyncio.sleep(0.05)
        steady = await self.hub.send("wait_until", {"what": "voltage_v", "within": 0.1, "for_s": 1.5})
        late = await self.hub.send("wait_until", {"what": "current_a", "above": 9, "timeout_s": 1.5})
        time.sleep(2.5)  # a slow network
        n = (await self.hub.answer(long))["chunks"]
        await self.hub.wait_for(lambda m: m.get("type") == "chunk" and m["seq"] == n - 1)
        t0 = time.monotonic()  # their time starts now
        r = self.data(await self.hub.answer(late))  # first: a wrong clock ends it at once
        self.assertGreater(time.monotonic() - t0, 1.2)
        self.assertFalse(r["reached"])
        r = self.data(await self.hub.answer(steady))
        self.assertTrue(r["reached"])
        self.assertGreaterEqual(r["waited_s"], 1.5)

    async def test_a_charge_that_waits_to_resume(self):
        await self.sim.do("waiting on")
        s = await self.ok("get_charge_status")
        self.assertTrue(s["active"])
        self.assertIn("waits to resume", s["text"])
        self.assertFalse((await self.ok("wait_until", {"what": "charge_end", "timeout_s": 1}))["reached"])
        waiting = await self.hub.send("wait_until", {"what": "charge_end", "timeout_s": 20})
        s = await self.ok("stop_charge")
        self.assertFalse(s["active"])
        self.assertIn("was waiting to resume is ended", s["text"])
        self.assertEqual(self.data(await self.hub.answer(waiting))["message"], "The charge has ended.")
        self.assertFalse((await self.ok("get_charge_status"))["active"])

    async def test_a_stop_ends_the_waiting(self):
        for how in ("stop", "trip OCP"):
            waiting = await self.hub.send("wait_until", {"what": "current_a", "above": 9})
            await asyncio.sleep(0.4)
            await self.sim.do(how)
            r = self.data(await self.hub.answer(waiting))
            self.assertFalse(r["reached"])
            self.assertIn("the waiting ends", r["message"])
        waiting = await self.hub.send("wait_until", {"what": "current_a", "above": 9})
        await asyncio.sleep(0.2)
        self.assertTrue((await self.hub.call("emergency_stop"))["ok"])
        self.assertFalse((await self.hub.answer(waiting))["ok"])

    async def test_a_wait_that_makes_no_sense(self):
        for args, part in (({"what": "current_a"}, "Give above"), ({"what": "charge_end", "above": 1}, "for a reading"), ({"what": "voltage_v", "within": 0}, "above 0"), ({"what": "voltage_v", "within": 0.1, "for_s": 0}, "for_s"), ({"what": "voltage_v", "above": 1, "for_s": 60}, "longer than")):
            await self.refused("wait_until", args, part)


class RequestTest(DeviceTest):
    async def test_every_request_in_the_form_of_the_api(self):
        opt = {"terminal": "output"}
        cases = [  # action, arguments, op, what of {id, n, query, body} is not empty
            ("get_presets", {}, "presets_get", {}),
            ("save_preset", {"n": 3, "voltage_v": 5, "current_a": 1, "ovp_v": 6, "ocp_a": 2, "name": "USB"}, "preset_put", {"n": 3, "body": {"v": 5, "i": 1, "ovp": 6, "ocp": 2, "name": "USB"}}),
            ("get_auto_off", {}, "auto_off_get", {}),
            ("set_auto_off", {"enabled": True, "on_for_s": 60, "i_below_a": 0.1, "i_below_for_s": 5}, "auto_off_set", {"body": {"on_for_s": 60, "i_below_a": 0.1, "i_below_for_s": 5}}),
            ("set_auto_off", {"enabled": False}, "auto_off_clear", {}),
            ("list_charge_profiles", {}, "profiles", {}),
            ("check_charge", {"battery_id": "b1", "terminal": "OUTPUT", "current_a": 2, "storage": True}, "charge_check", {"body": {"battery_id": "b1", "options": {**opt, "current_a": 2, "storage": True}}}),
            ("start_charge", {"battery_id": "b1", "terminal": "output", "record": False}, "charge_start", {"body": {"battery_id": "b1", "options": {**opt, "record": False}}}),
            ("start_charge", {"battery_id": "b1", "terminal": "output", "record": True}, "charge_start", {"body": {"battery_id": "b1", "options": opt}}),
            ("get_charge_status", {}, "charge_get", {}),
            ("stop_charge", {}, "charge_stop", {}),
            ("list_batteries", {}, "batteries", {}),
            ("save_battery", {"name": "Bike", "profile_id": "li-ion", "cells": 10, "capacity_ah": 14, "max_charge_a": 0}, "battery_create", {"body": {"name": "Bike", "profile_id": "li-ion", "cells": 10, "capacity_ah": 14, "max_charge_a": None}}),
            ("save_battery", {"battery_id": "b2", "max_charge_a": 3}, "battery_update", {"id": "b2", "body": {"max_charge_a": 3}}),
            ("delete_battery", {"battery_id": "b2"}, "battery_delete", {"id": "b2"}),
            ("get_charge_history", {"battery_id": "b2"}, "battery_history", {"id": "b2"}),
            ("list_sequences", {}, "programs", {}),
            ("get_sequence", {"sequence_id": "p3"}, "program_get", {"id": "p3"}),
            ("save_sequence", {"program": PROGRAM}, "program_create", {"body": PROGRAM}),
            ("save_sequence", {"program": PROGRAM, "sequence_id": "p3"}, "program_update", {"id": "p3", "body": PROGRAM}),
            ("delete_sequence", {"sequence_id": "p3"}, "program_delete", {"id": "p3"}),
            ("check_sequence", {"program": PROGRAM}, "run_check", {"body": {"program": PROGRAM}}),
            ("run_sequence", {"program": PROGRAM, "record": True}, "run_start", {"body": {"program": PROGRAM, "record": {}}}),
            ("check_sequence", {"sequence_id": "p3"}, "run_check", {"body": {"program_id": "p3"}}),
            ("run_sequence", {"sequence_id": "p3", "revision": "1a2b", "record": True}, "run_start", {"body": {"program_id": "p3", "revision": "1a2b", "record": {}}}),
            ("run_constant_power", {"target_w": 5, "v_max": 12, "i_max": 1, "adjust": "V", "duration_s": 60, "abort_if": [{"what": "temp", "above": 60}]}, "run_start", {"body": {"power": {"target_w": 5, "v_max": 12, "i_max": 1, "adjust": "v", "duration_s": 60, "abort_if": [{"what": "temp", "above": 60}]}}}),
            ("get_sequence_status", {}, "run_get", {}),
            ("get_sequence_results", {}, "run_results", {}),
            ("stop_sequence", {}, "run_stop", {}),
            ("list_recordings", {}, "recordings", {}),
            ("start_recording", {"name": "x", "channels": "out1.v,,temp.ext", "step_s": 1}, "recording_start", {"body": {"name": "x", "channels": ["out1.v", "temp.ext"], "step_s": 1}}),
            ("stop_recording", {}, "recording_stop", {}),
            ("add_marker", {"recording_id": "r1", "text": "now"}, "recording_marker", {"id": "r1", "body": {"text": "now"}}),
            ("delete_recording", {"recording_id": "r1"}, "recording_delete", {"id": "r1"}),
            ("get_recording_data", {"recording_id": "r1", "channels": "out1.v", "from_s": 1.5}, "recording_data", {"id": "r1", "query": "channels=out1.v&from_s=1.5&max_points=500"}),
            ("get_recording_csv", {"recording_id": "r1", "to_s": 100000}, "recording_csv", {"id": "r1", "query": "bom=false&to_s=100000"}),
            ("get_history", {}, "history_recent", {"n": 10, "query": "max_points=300"}),
            ("get_history", {"minutes": 60, "max_points": 50}, "history_long", {"n": 60, "query": "max_points=50"}),
            ("get_info", {}, "info", {}),
            ("get_health", {}, "health", {}),
            ("check_update", {}, "update_result", {}),
            ("install_update", {"version": "0.2.0"}, "update_install", {"id": "0.2.0"}),
        ]
        for action, args, op, want in cases:
            with self.subTest(action=action, args=args):
                got = await self.ok(action, args)
                if op in ("preset_put", "charge_stop", "run_stop"):  # these answer with the state after it
                    self.assertIn("outputs", got)
                    line = await self.sim.seen(f'got {{"op":"{op}"')
                    got = json.loads(line.split("got ", 1)[1].split(" by=")[0])
                self.assertEqual(got["op"], op)
                self.assertEqual({k: v for k, v in got.items() if k != "op" and v}, want)
        # Every action of the manifest is in the table above or has its own test.
        own = {"get_status", "set_output", "release_stop", "reset_protection", "set_protection", "recall_preset", "get_limits", "set_limits", "set_supply_settings", "emergency_stop", "wait_until"}
        names = {a["name"] for a in self.hub.hello["manifest"]["actions"]}
        self.assertEqual(names - own - {c[0] for c in cases}, set())

    async def test_access_levels(self):
        acts = {a["name"]: a for a in self.hub.hello["manifest"]["actions"]}
        explicit = {n for n, a in acts.items() if a.get("access") == "explicit"}
        self.assertEqual(explicit, {"release_stop", "reset_protection", "set_limits", "start_charge", "save_battery", "delete_battery", "delete_recording", "set_supply_settings"})
        self.assertEqual({n for n, a in acts.items() if a.get("access") == "dashboard"}, {"check_update", "install_update"})

    async def test_settings_and_protection(self):
        for action, args in (("set_supply_settings", {"backlight": 3}), ("set_protection", {"ovp_v": 13}), ("recall_preset", {"n": 2})):
            self.assertIn("outputs", await self.ok(action, args))
        await self.refused("set_supply_settings", {}, "Give")
        await self.refused("set_protection", {}, "Give")

    async def test_refusals_come_with_their_reasons(self):
        await self.sim.do("refuse The supply does not answer.")
        self.assertEqual(await self.refused("get_info", {}), "The supply does not answer.")
        await self.sim.do("check It cannot start.")
        self.assertEqual(await self.refused("check_sequence", {"sequence_id": "p1"}), "It cannot start. First. Second.")

    async def test_nothing_but_channel_names_gets_into_a_query(self):
        await self.refused("get_recording_data", {"recording_id": "r1", "channels": "out1.v&from_s=9"}, "channels")
        await self.refused("start_recording", {"channels": 'a"b'}, "channels")

    async def test_one_long_request_at_a_time_and_the_rest_goes_on(self):
        await self.sim.do("slow 800")
        first = await self.hub.send("list_batteries")
        await self.refused("list_sequences", {}, "busy")
        self.assertTrue((await self.hub.call("get_status"))["ok"])
        self.assertTrue((await self.hub.answer(first))["ok"])
        self.assertTrue((await self.hub.call("list_sequences"))["ok"])

    async def test_an_answer_nobody_waits_for_any_more(self):
        await self.sim.do("slow 500")
        rid = await self.hub.send("list_batteries")
        await asyncio.sleep(0.1)
        await self.hub.ws.send(json.dumps({"type": "cancel", "id": rid, "reason": "timeout"}))
        await asyncio.sleep(0.8)
        self.assertFalse(any(m.get("id") == rid for m in self.hub.msgs))
        self.assertEqual((await self.ok("list_batteries"))["op"], "batteries")

    async def test_long_answers_go_in_pieces(self):
        for action, args in (("get_recording_data", {"recording_id": "r1"}), ("get_recording_csv", {"recording_id": "r1"})):
            await self.sim.do("big 200000")
            r = await self.hub.call(action, args)
            self.assertTrue(r["ok"], r)
            n = r["chunks"]
            await self.hub.wait_for(lambda m: m.get("type") == "chunk" and m.get("id") == r["id"] and m["seq"] == n - 1)
            data = b"".join(base64.b64decode(m["data_b64"]) for m in self.hub.msgs if m.get("type") == "chunk" and m.get("id") == r["id"])
            self.assertGreaterEqual(len(data), 200000)


    async def test_loops_deeper_than_allowed_reach_the_check(self):
        steps = [{"hold": {"time_s": 1}}]
        for depth in range(1, 9):
            steps = [{"repeat": {"times": 2, "steps": steps}}]
            program = {"format": 1, "name": "Deep", "max_duration_s": 60, "steps": steps}
            r = await self.hub.call("check_sequence", {"program": program})
            self.assertTrue(r["ok"], r)
            self.assertEqual(json.loads("".join(self.sim.log).split("got ")[-1].split(" by=")[0])["body"], {"program": program})


class AwayTest(DeviceTest):
    off_after_s = 10

    async def test_the_output_goes_off_while_benchlink_is_away(self):
        self.assertIn("after 10 s", self.hub.hello["manifest"]["description"])
        await self.ok("set_output", {"enabled": True})
        self.server.close()
        await self.hub.ws.close(1001, "going away")
        t0 = time.monotonic()
        await self.sim.seen("output off (Benchlink away)", timeout=20)
        self.assertGreater(time.monotonic() - t0, 9.5)


class PairTest(unittest.IsolatedAsyncioTestCase):
    """The controller's pairing against a stand-in for the hub's /device/connect/pair."""

    SECRET = "Ab3-_x" + "Q" * 16

    async def asyncSetUp(self):
        self.asked = []
        self.answer = (200, {"ok": True, "device_id": "rd6024-2", "label": "rd6024-a1b2c3", "key": KEY, "hub_url": "ws://127.0.0.1:1"})
        self.server = await asyncio.start_server(self.serve, "127.0.0.1", 0)
        self.port = self.server.sockets[0].getsockname()[1]
        self.dir = tempfile.TemporaryDirectory()
        self.saved = Path(self.dir.name) / "saved"

    async def asyncTearDown(self):
        self.server.close()
        self.dir.cleanup()

    async def serve(self, reader, writer):
        head = (await reader.readuntil(b"\r\n\r\n")).decode()
        n = int(next(x for x in head.split("\r\n") if x.lower().startswith("content-length:")).split(":")[1])
        self.asked.append((head.split("\r\n")[0], json.loads(await reader.readexactly(n))))
        body = json.dumps(self.answer[1]).encode()
        writer.write(f"HTTP/1.1 {self.answer[0]} X\r\nContent-Length: {len(body)}\r\n\r\n".encode() + body)
        await writer.drain()
        writer.close()

    async def pair(self, what, address="-", *more):
        """(ok, the same link works again, text); neither the secret nor the key is in anything printed."""
        p = await asyncio.create_subprocess_exec(str(BIN), "pair", what, address, *more, env={**os.environ, "BENCH_SAVED": str(self.saved)}, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        out, log = (x.decode() for x in await asyncio.wait_for(p.communicate(), 30))
        self.assertEqual(p.returncode, 0, log)
        for secret in (self.SECRET, "12345678", "1234 5678", KEY):
            self.assertNotIn(secret, out + log)
        word, again, text = out.strip().split(" ", 2)
        return word == "ok", again == "again", text

    def link(self):
        return f"http://127.0.0.1:{self.port}/device/connect/pair#{self.SECRET}"

    async def test_a_link(self):
        ok, _, text = await self.pair(self.link())
        self.assertTrue(ok, text)
        self.assertEqual(text, "Paired with 127.0.0.1:1 as rd6024-2.")
        self.assertEqual(self.saved.read_text().split(), ["ws://127.0.0.1:1", "rd6024-2", KEY])
        self.assertEqual(self.asked, [("POST /device/connect/pair HTTP/1.1", {"token": self.SECRET, "name": "RD6024", "label": "rd6024-a1b2c3"})])

    async def test_a_code(self):
        ok, _, text = await self.pair("1234 5678", f"ws://127.0.0.1:{self.port}")
        self.assertTrue(ok, text)
        self.assertEqual(self.asked[0][1]["token"], "12345678")
        self.assertIn("rd6024-2", self.saved.read_text())

    async def test_input_that_cannot_work_is_not_sent(self):
        for what, address, part in (("1234 5678", "-", "address"), ("hello", "-", "not a pairing link"), ("a", "-", "not a pairing link"), (f"http://127.0.0.1:{self.port}/", "-", "not a pairing link")):
            ok, again, text = await self.pair(what, address)
            self.assertEqual((ok, again), (False, True), text)
            self.assertIn(part, text)
        self.assertEqual(self.asked, [])
        self.assertFalse(self.saved.exists())

    async def test_refused(self):
        self.answer = (410, {"ok": False, "error": "This link was used already."})
        self.assertEqual(await self.pair(self.link()), (False, False, "This link was used already."))
        self.answer = (410, {"ok": False, "error": f"Unknown link {self.SECRET}"})  # a hub that repeats it
        ok, _, text = await self.pair(self.link())
        self.assertIn("Make a new link", text)
        self.assertFalse(ok or self.saved.exists())
        for what, address in ((self.link() + "\n", "-"), (f"benchlink://pair?hub=ws%3A%2F%2F127.0.0.1%3A{self.port}&t={self.SECRET}#x", "-"),
                              (f"benchlink://pair?hub=ws%3A%2F%2F127.0.0.1%3A{self.port}&t=%{ord(self.SECRET[0]):02X}{self.SECRET[1:]}", "-")):
            self.assertIn("Make a new link", (await self.pair(what, address))[2])
        self.answer = (410, {"ok": False, "error": "Unknown code 1234 5678."})
        self.assertIn("Make a new link", (await self.pair("12345678", f"ws://127.0.0.1:{self.port}"))[2])

    async def test_not_reachable(self):
        self.server.close()
        ok, again, text = await self.pair(self.link())
        self.assertEqual((ok, again), (False, True))
        self.assertIn("not reachable", text)

    async def test_an_answer_that_cannot_be_used(self):
        self.answer = (200, {"ok": True, "device_id": "RD 6024", "key": KEY, "hub_url": "ws://127.0.0.1:1"})
        ok, again, text = await self.pair(self.link())
        self.assertEqual((ok, again, self.saved.exists()), (False, False, False))
        self.assertIn("used up", text)

    async def test_the_controller_cannot_store_it(self):
        ok, again, text = await self.pair(self.link(), "-", "nosave")
        self.assertEqual((ok, again), (False, False))
        self.assertIn("could not be saved", text)
        self.assertIn("used up", text)


if __name__ == "__main__":
    unittest.main()
