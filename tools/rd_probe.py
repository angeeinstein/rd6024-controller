#!/usr/bin/env python3
"""Phase 0 probe for Riden RD60xx power supplies: what does this supply really do over Modbus?

Talks to the supply through a USB-TTL adapter on the Wi-Fi module header (or any pyserial URL,
e.g. socket://host:port for rd_sim.py or a TCP-to-UART bridge). Reading is always safe. The only
writes are setpoints and the clock, and only in `write-test` and `keypad`, after asking.

Every command adds its results to a JSON file (default: rd-probe-results.json), and `report`
turns that file into Markdown for docs/hardware/. See docs/hardware/phase0.md for the steps.

    python tools/rd_probe.py --port COM5 --baud 9600 identify
    python tools/rd_probe.py --port COM5 --baud 9600 dump
    python tools/rd_probe.py --port COM5 --baud 9600 speed
    python tools/rd_probe.py --port COM5 --baud 9600 watch
    python tools/rd_probe.py --port COM5 --baud 9600 keypad
    python tools/rd_probe.py --port COM5 --baud 9600 write-test
    python tools/rd_probe.py --port COM5 --baud 9600 scan-diff
    python tools/rd_probe.py --port COM5 --baud 9600 sniff
    python tools/rd_probe.py report
"""

from __future__ import annotations

import argparse
import csv
import json
import os
import platform
import statistics
import sys
import time
from datetime import datetime, timezone
from typing import Callable, Dict, List, Optional

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rdlib  # noqa: E402
from rdlib import ModbusError, RtuClient  # noqa: E402

DEFAULT_RESULTS = "rd-probe-results.json"


# --------------------------------------------------------------------------------------------
# Results file
# --------------------------------------------------------------------------------------------


def load_results(path: str) -> Dict:
    if os.path.exists(path):
        with open(path, encoding="utf-8") as f:
            return json.load(f)
    return {"tool": "rd_probe", "runs": []}


def save_run(path: str, command: str, args: argparse.Namespace, data: Dict) -> None:
    results = load_results(path)
    results["runs"].append({
        "command": command,
        "time": datetime.now(timezone.utc).isoformat(timespec="seconds"),
        "port": getattr(args, "port", None),
        "baud": getattr(args, "baud", None),
        "address": getattr(args, "address", None),
        "host": platform.platform(),
        "data": data,
    })
    with open(path, "w", encoding="utf-8") as f:
        json.dump(results, f, indent=1)
    print(f"\nSaved to {path}")


# --------------------------------------------------------------------------------------------
# Helpers
# --------------------------------------------------------------------------------------------


def connect(args: argparse.Namespace) -> RtuClient:
    try:
        return RtuClient(args.port, args.baud, args.address, args.timeout_ms / 1000.0, args.gap_ms)
    except Exception as e:  # pyserial raises SerialException and others
        sys.exit(f"Could not open {args.port}: {e}")


def ask(question: str, args: argparse.Namespace, default: str = "") -> str:
    """Ask a person. `default` is used only with --yes; closed input is an empty answer."""
    if args.yes:  # unattended (tests): take the default answer
        return default
    try:
        return input(question).strip()
    except EOFError:  # no person there (stdin closed or empty): never counts as consent
        print()
        return ""


def confirm(question: str, args: argparse.Namespace) -> bool:
    return ask(f"{question} [y/N] ", args, "y").lower() in ("y", "yes", "j", "ja")


def identify_model(client: RtuClient) -> tuple:
    regs = client.read_holding(0, 4)
    model = rdlib.model_for_id(regs[0])
    return regs, model


def read_registers(client: RtuClient, start: int, count: int) -> Dict[int, int]:
    return dict(zip(range(start, start + count), client.read_holding(start, count)))


def status_block(model: Optional[rdlib.Model]) -> tuple:
    """(start, count) of the status block. Range-switching models (RD6012P) also need register 20,
    or their current is decoded with the wrong divisor."""
    return (8, 13) if model is not None and model.i_div_by_range else (8, 11)


def fmt(value: object) -> str:
    if isinstance(value, float):
        return f"{value:.4g}"
    return str(value)


class SafeWriter:
    """The only way this tool writes: allowlisted registers only (rdlib.PROBE_WRITABLE)."""

    def __init__(self, client: RtuClient):
        self.client = client

    def write_single(self, register: int, value: int) -> None:
        if register not in rdlib.PROBE_WRITABLE:
            raise RuntimeError(f"rd_probe never writes register {register}")
        self.client.write_single(register, value)

    def write_multiple(self, start: int, values: List[int]) -> None:
        if any(start + k not in rdlib.PROBE_WRITABLE for k in range(len(values))):
            raise RuntimeError(f"rd_probe never writes registers {start}..{start + len(values) - 1}")
        self.client.write_multiple(start, values)


# --------------------------------------------------------------------------------------------
# identify
# --------------------------------------------------------------------------------------------


def cmd_identify(args: argparse.Namespace) -> Dict:
    client = connect(args)
    try:
        regs, model = identify_model(client)
    except ModbusError as e:
        print(f"No valid answer: {e}")
        print("Check: wiring (TX to RX), GND, the supply's interface setting (TTL), baud rate and address.")
        return {"ok": False, "error": str(e)}
    finally:
        client.close()
    raw = dict(zip(range(4), regs))
    info = rdlib.decode(raw, model)
    latency_ms = client.last.latency_s * 1000 if client.last else None
    print(f"Model id     {regs[0]}  ->  {model.name if model else 'UNKNOWN (please report this id)'}")
    print(f"Serial       {info['serial']}")
    print(f"Firmware     {info['firmware']}  (raw {regs[3]})")
    if model:
        print(f"Scaling      V /{model.v_div}, I /{model.i_div}, P /{model.p_div}  (to confirm with `dump`)")
    print(f"Answer took  {latency_ms:.1f} ms")
    return {"ok": True, "registers": raw, "decoded": info, "latency_ms": latency_ms,
            "model_known": model is not None}


# --------------------------------------------------------------------------------------------
# dump
# --------------------------------------------------------------------------------------------


def read_group(client: RtuClient, group: rdlib.Group) -> Dict:
    """Read a group as one block; if that fails, register by register to see which exist."""
    try:
        return {"block": True, "registers": read_registers(client, group.start, group.count), "errors": {}}
    except ModbusError as e:
        block_error = str(e)
    regs, errors = {}, {}
    for reg in range(group.start, group.start + group.count):
        try:
            regs[reg] = client.read_holding(reg, 1)[0]
        except ModbusError as e:
            errors[reg] = f"{e.kind}: {e}"
    return {"block": False, "block_error": block_error, "registers": regs, "errors": errors}


def cmd_dump(args: argparse.Namespace) -> Dict:
    client = connect(args)
    try:
        ident, model = identify_model(client)
        groups = {}
        all_regs: Dict[int, int] = {}
        for group in rdlib.GROUPS:
            result = read_group(client, group)
            groups[group.name] = result
            all_regs.update(result["registers"])
        scan = {}
        if args.scan:
            first, last = (int(x) for x in args.scan.split("-"))
            print(f"Scanning registers {first}..{last} one by one (read only) ...")
            for reg in range(first, last + 1):
                if reg in all_regs:
                    continue
                try:
                    scan[reg] = client.read_holding(reg, 1)[0]
                except ModbusError as e:
                    scan[reg] = f"{e.kind}"
    except ModbusError as e:
        print(f"Failed: {e}")
        return {"ok": False, "error": str(e)}
    finally:
        client.close()

    decoded = rdlib.decode(all_regs, model)
    print(f"{'reg':>4}  {'raw':>6}  name")
    for reg in sorted(all_regs):
        print(f"{reg:>4}  {all_regs[reg]:>6}  {rdlib.REGISTER_NAMES.get(reg, '?')}")
    for group in rdlib.GROUPS:
        g = groups[group.name]
        if not g["block"]:
            print(f"! group {group.name}: block read failed ({g['block_error']}); "
                  f"{len(g['errors'])} single registers failed")
    print("\nDecoded (compare with the supply's display):")
    for key, value in decoded.items():
        if not isinstance(value, dict):
            print(f"  {key:<16} {fmt(value)}")
    if scan:
        found = {r: v for r, v in scan.items() if isinstance(v, int)}
        nonzero = {r: v for r, v in found.items() if v}
        print(f"\nScan: {len(found)} registers answered, {len(nonzero)} of them not 0: {nonzero}")
    print("\nCheck: do v_set, i_set, v_out, i_out, p_out and v_in match the display? If not, "
          "note the factor; the model's scaling is then wrong.")
    return {"ok": True, "model_id": ident[0], "groups": groups, "decoded": decoded,
            "scan": {str(k): v for k, v in scan.items()}}


# --------------------------------------------------------------------------------------------
# speed
# --------------------------------------------------------------------------------------------

SPEED_PATTERNS = [
    ("one register (v_out)", 10, 1),
    ("status block 8-18", 8, 11),
    ("identity+status 0-20", 0, 21),
    ("battery block 32-41", 32, 10),
    ("presets 80-119", 80, 40),
]


def measure(client: RtuClient, start: int, count: int, n: int) -> Dict:
    latencies: List[float] = []
    errors: Dict[str, int] = {}
    t0 = time.perf_counter()
    for _ in range(n):
        try:
            client.read_holding(start, count)
            latencies.append(client.last.latency_s)
        except ModbusError as e:
            errors[e.kind] = errors.get(e.kind, 0) + 1
    elapsed = time.perf_counter() - t0
    response_bytes = 5 + 2 * count
    wire_ms = client.wire_time_s(response_bytes) * 1000
    ms = [x * 1000 for x in latencies]
    result = {
        "start": start, "count": count, "requests": n, "ok": len(latencies), "errors": errors,
        "rate_hz": len(latencies) / elapsed if elapsed else 0.0,
        "response_wire_ms": wire_ms,
    }
    if ms:
        result.update({
            "latency_ms_min": min(ms), "latency_ms_median": statistics.median(ms),
            "latency_ms_p95": rdlib.percentile(ms, 95), "latency_ms_max": max(ms),
            # time the supply needs before it starts answering (latency minus the answer's wire time)
            "device_ms_median": statistics.median(ms) - wire_ms,
        })
    return result


def cmd_speed(args: argparse.Namespace) -> Dict:
    client = connect(args)
    out: Dict = {"patterns": [], "block_sizes": {}}
    try:
        print(f"Speed at {args.baud} baud, {args.count} requests per pattern, gap {client.gap_s * 1000:.2f} ms\n")
        print(f"{'pattern':<24} {'ok':>5} {'err':>4} {'rate/s':>7} {'median':>8} {'p95':>8} {'max':>8} {'device':>8}")
        for name, start, count in SPEED_PATTERNS:
            r = measure(client, start, count, args.count)
            r["name"] = name
            out["patterns"].append(r)
            nerr = sum(r["errors"].values())
            if r["ok"]:
                print(f"{name:<24} {r['ok']:>5} {nerr:>4} {r['rate_hz']:>7.1f} {r['latency_ms_median']:>7.1f}m "
                      f"{r['latency_ms_p95']:>7.1f}m {r['latency_ms_max']:>7.1f}m {r['device_ms_median']:>7.1f}m")
            else:
                print(f"{name:<24} {0:>5} {nerr:>4}  no answers: {r['errors']}")
        print("\nLargest block the supply answers (from register 0):")
        for size in (1, 8, 16, 32, 42, 64, 100, 120):
            try:
                client.read_holding(0, size)
                out["block_sizes"][str(size)] = "ok"
            except ModbusError as e:
                out["block_sizes"][str(size)] = e.kind
            print(f"  {size:>3} registers: {out['block_sizes'][str(size)]}")
    finally:
        client.close()
    print("\n'device' = time until the supply starts answering. Run this at each baud rate you can set "
          "on the supply (change it in its menu, then pass --baud).")
    return out


# --------------------------------------------------------------------------------------------
# watch
# --------------------------------------------------------------------------------------------

WATCH_FIELDS = ["v_set", "i_set", "v_out", "i_out", "p_out", "v_in", "mode", "output", "protection", "keypad_lock"]


def cmd_watch(args: argparse.Namespace) -> Dict:
    client = connect(args)
    try:
        _, model = identify_model(client)
    except ModbusError as e:
        client.close()
        print(f"No valid answer: {e}")
        return {"ok": False, "error": str(e)}
    if model is None:
        print("Unknown model: values are shown raw.")
    period = 1.0 / args.rate
    writer = None
    csv_file = None
    if args.csv:
        csv_file = open(args.csv, "w", newline="", encoding="utf-8")
        writer = csv.writer(csv_file)
        writer.writerow(["time_s"] + WATCH_FIELDS)
    changes: List[Dict] = []
    errors: Dict[str, int] = {}
    samples = 0
    previous: Optional[Dict] = None
    t_start = time.perf_counter()
    print("Polling the status block. Change things on the front panel and watch them appear. Ctrl+C to stop.\n")
    print(f"{'t/s':>7} " + " ".join(f"{f:>9}" for f in WATCH_FIELDS))
    try:
        while args.seconds <= 0 or time.perf_counter() - t_start < args.seconds:
            t_cycle = time.perf_counter()
            try:
                regs = read_registers(client, *status_block(model))
            except ModbusError as e:
                errors[e.kind] = errors.get(e.kind, 0) + 1
                print(f"{t_cycle - t_start:7.2f} error: {e}")
                time.sleep(period)
                continue
            samples += 1
            values = rdlib.decode(regs, model) if model else {rdlib.REGISTER_NAMES[r]: v for r, v in regs.items()}
            t = t_cycle - t_start
            changed = [f for f in ("v_set", "i_set", "output") if previous and values.get(f) != previous.get(f)]
            if changed:
                changes.append({"t": round(t, 3), "fields": {f: [previous.get(f), values.get(f)] for f in changed}})
            row = [values.get(f, "") for f in WATCH_FIELDS]
            mark = "  * " + ", ".join(changed) if changed else ""
            print(f"{t:7.2f} " + " ".join(f"{fmt(v):>9}" for v in row) + mark)
            if writer:
                writer.writerow([f"{t:.3f}"] + row)
            previous = values
            rest = period - (time.perf_counter() - t_cycle)
            if rest > 0:
                time.sleep(rest)
    except KeyboardInterrupt:
        pass
    finally:
        client.close()
        if csv_file:
            csv_file.close()
    print(f"\n{samples} samples, errors {errors}, {len(changes)} setpoint/output changes seen")
    return {"rate_hz": args.rate, "samples": samples, "errors": errors, "changes": changes}


# --------------------------------------------------------------------------------------------
# keypad
# --------------------------------------------------------------------------------------------


def poll_for(client: RtuClient, seconds: float, rate_hz: float) -> List[int]:
    """Read the status block for a while; returns the keypad register values seen."""
    seen = []
    end = time.perf_counter() + seconds
    while time.perf_counter() < end:
        try:
            seen.append(read_registers(client, 8, 11)[15])
        except ModbusError:
            pass
        time.sleep(1.0 / rate_hz)
    return seen


def cmd_keypad(args: argparse.Namespace) -> Dict:
    """Does remote access lock the front panel, and for how long? Needs a person at the supply."""
    client = connect(args)
    writer = SafeWriter(client)
    out: Dict = {"steps": []}
    print("Keypad test. You need to be at the supply. Use a harmless key that only shows something,\n"
          "e.g. the one that opens the preset or settings view, then leave it again.\n")
    try:
        client.read_holding(8, 11)
        print("Step 1: no traffic for 10 s ...")
        time.sleep(10)
        a = ask("  Now press a key. Does the supply react? [y/n] ", args, "?")
        out["steps"].append({"step": "idle 10 s", "reacts": a})

        for rate in (1.0, 5.0):
            print(f"Step: reading the status block {rate:g} times per second for 15 s. Try the keys meanwhile.")
            seen = poll_for(client, 15, rate)
            a = ask(f"  Did the supply react to keys while reading at {rate:g}/s? [y/n] ", args, "?")
            out["steps"].append({"step": f"reading {rate:g}/s", "reacts": a, "keypad_register": sorted(set(seen))})

        if confirm("Last step writes the voltage setpoint with its own current value (changes nothing). Go on?", args):
            v_set = client.read_holding(8, 1)[0]
            writer.write_single(8, v_set)
            t_write = time.perf_counter()
            print("  Written. Press a key every second. Press Enter here as soon as the keys work again.")
            ask("  ", args, "")
            unlocked_after = time.perf_counter() - t_write
            print(f"  Keys worked again after about {unlocked_after:.1f} s (includes your reaction time).")
            out["steps"].append({"step": "after one write", "unlocked_after_s": round(unlocked_after, 1)})
    finally:
        client.close()
    return out


# --------------------------------------------------------------------------------------------
# write-test
# --------------------------------------------------------------------------------------------


def time_until(predicate: Callable[[], bool], timeout_s: float = 3.0) -> Optional[float]:
    t0 = time.perf_counter()
    while time.perf_counter() - t0 < timeout_s:
        if predicate():
            return time.perf_counter() - t0
    return None


def restore_setpoints(client: RtuClient, writer: "SafeWriter", values: List[int], attempts: int = 3) -> bool:
    """Write v_set and i_set back and confirm it by reading; retried, because a write whose
    answer was lost may or may not have been applied. Uses one multiple-register write, and
    falls back to two single-register writes if the supply refuses or does not apply that, since
    which write functions a firmware supports is what write-test finds out."""
    for _ in range(attempts):
        try:
            try:
                writer.write_multiple(8, values)
                if client.read_holding(8, 2) == list(values):
                    return True
            except rdlib.ModbusException:  # e.g. function 16 not supported
                pass
            writer.write_single(8, values[0])
            writer.write_single(9, values[1])
            if client.read_holding(8, 2) == list(values):
                return True
        except ModbusError:
            time.sleep(0.2)
    return False


def cmd_write_test(args: argparse.Namespace) -> Dict:
    client = connect(args)
    writer = SafeWriter(client)
    out: Dict = {"ok": True, "tests": []}
    originals: Optional[List[int]] = None  # set once a temporary write may have happened
    try:
        _, model = identify_model(client)
        status = read_registers(client, *status_block(model))
        if status[18]:
            print("The output is ON. Switch it off on the supply first; this test does not touch the output.")
            return {"ok": False, "error": "output on"}
        print("Writes the voltage and current setpoints by one step and back, and sets the supply's clock.\n"
              "The output stays off. Nothing else is written.")
        if not confirm("Go on?", args):
            return {"ok": False, "error": "cancelled"}
        # The keys unlock while we wait for the answer, so the panel may have changed things:
        # read again, and take the original setpoints from this read.
        status = read_registers(client, *status_block(model))
        if status[18]:
            print("The output was switched ON meanwhile. Stopping; nothing was written.")
            return {"ok": False, "error": "output on"}
        v0, i0 = status[8], status[9]

        def read_reg(reg: int) -> int:
            return client.read_holding(reg, 1)[0]

        for reg, name, original in ((8, "v_set", v0), (9, "i_set", i0)):
            target = original + 1 if original < 0xFFFE else original - 1
            originals = [v0, i0]
            try:
                writer.write_single(reg, target)
                write_ms = client.last.latency_s * 1000
                seen = time_until(lambda: read_reg(reg) == target)
            finally:
                restored = restore_setpoints(client, writer, [v0, i0])
            out["tests"].append({"test": f"write single {name}", "write_ms": write_ms,
                                 "readback_s": seen, "restored": restored})
            print(f"  {name}: write answered in {write_ms:.1f} ms, read back after "
                  f"{'%.0f ms' % (seen * 1000) if seen is not None else 'NOT SEEN'}, restored: {restored}")
            if not restored:
                print("  Stopping: the original setpoints could not be confirmed, so no further writes.")
                out.update({"ok": False, "error": "setpoints not restored"})
                return out

        try:
            writer.write_multiple(8, [v0 + 1, i0 + 1])
            write_ms = client.last.latency_s * 1000
            ok = client.read_holding(8, 2) == [v0 + 1, i0 + 1]
        finally:
            restored = restore_setpoints(client, writer, [v0, i0])
        out["tests"].append({"test": "write multiple 8-9", "write_ms": write_ms, "applied": ok,
                             "restored": restored})
        print(f"  write multiple v_set+i_set: {write_ms:.1f} ms, applied: {ok}, restored: {restored}")

        now = rdlib.clock_registers()
        writer.write_multiple(48, now)
        clock = client.read_holding(48, 6)
        out["tests"].append({"test": "set clock", "sent": now, "read_back": clock})
        print(f"  clock set to {now}, reads back {clock}")
    except ModbusError as e:
        print(f"Failed: {e}")
        out.update({"ok": False, "error": str(e)})
    finally:
        # Last line of defence (also after Ctrl+C): the setpoints must be the original ones.
        if originals is not None:
            try:
                back = client.read_holding(8, 2) == originals or restore_setpoints(client, writer, originals)
            except ModbusError:
                back = restore_setpoints(client, writer, originals)
            out["setpoints_restored"] = back
            if back:
                if model:
                    shown = {8: originals[0], 9: originals[1]}
                    if 20 in status:
                        shown[20] = status[20]  # current range of RD6012P
                    print(f"\nSetpoints are the original ones again: {rdlib.decode(shown, model)}")
            else:
                print(f"\n!!! Could not confirm that the setpoints are back to the original raw values "
                      f"{originals} (v_set, i_set). Check them on the supply.")
                out["ok"] = False
        client.close()
    return out


# --------------------------------------------------------------------------------------------
# scan-diff
# --------------------------------------------------------------------------------------------


def scan_range(client: RtuClient, first: int, last: int) -> Dict[int, object]:
    """Read registers first..last in blocks of 50; a failing block is read one by one."""
    out: Dict[int, object] = {}
    start = first
    while start <= last:
        count = min(50, last - start + 1)
        try:
            out.update(read_registers(client, start, count))
        except ModbusError:
            for reg in range(start, start + count):
                try:
                    out[reg] = client.read_holding(reg, 1)[0]
                except ModbusError as e:
                    out[reg] = e.kind
        start += count
    return out


def cmd_scan_diff(args: argparse.Namespace) -> Dict:
    """Find the register behind a front-panel setting: scan, change the setting, scan again."""
    first, last = (int(x) for x in args.range.split("-"))
    client = connect(args)
    changes: List[Dict] = []
    try:
        base = scan_range(client, first, last)
        print(f"Read registers {first}..{last}. Now change ONE setting at a time on the supply.\n"
              "The keys unlock about 3 s after the last request; this tool sends nothing while it waits.")
        rounds = 0
        while True:
            label = ask("\nWhat will you change (e.g. 'max power 740 -> 500 W')? Empty to stop: ", args,
                        "automatic" if rounds == 0 else "")
            if not label:
                break
            rounds += 1
            ask("  Change it on the supply, leave the menu, then press Enter here. ", args, "")
            new = scan_range(client, first, last)
            diff = {reg: [base.get(reg), value] for reg, value in new.items() if base.get(reg) != value}
            # Measurements move by themselves; show them apart so they do not hide the setting.
            live = {10, 11, 12, 13, 14, 4, 5, 6, 7, 15, 33, 34, 35, 36, 37, 53, 52}
            settings = {r: d for r, d in diff.items() if r not in live}
            print(f"  Changed: {settings or 'nothing (besides live values)'}")
            moving = {r: d for r, d in diff.items() if r in live}
            if moving:
                print(f"  Live values that moved too: {moving}")
            changes.append({"label": label, "changed": {str(r): d for r, d in settings.items()},
                            "live": {str(r): d for r, d in moving.items()}})
            base = new
    finally:
        client.close()
    return {"range": args.range, "changes": changes}


# --------------------------------------------------------------------------------------------
# sniff
# --------------------------------------------------------------------------------------------


def describe_chunk(chunk: bytes) -> str:
    if rdlib.crc_ok(chunk) and len(chunk) >= 5:
        return "Modbus RTU frame (CRC ok)"
    text = chunk.decode("ascii", errors="replace")
    if text.strip() and all(32 <= b < 127 or b in (9, 10, 13) for b in chunk):
        return "text"
    return ""


def cmd_sniff(args: argparse.Namespace) -> Dict:
    """Listen only: print what goes over one line, split at pauses. Never sends a byte."""
    import serial  # pyserial

    try:
        ser = serial.serial_for_url(args.port, baudrate=args.baud, timeout=0.002)
    except Exception as e:
        sys.exit(f"Could not open {args.port}: {e}")
    gap = args.gap_ms / 1000.0
    chunks: List[Dict] = []
    buf = b""
    last_byte = 0.0
    t_start = time.perf_counter()
    log = open(args.log, "w", encoding="utf-8") if args.log else None
    print(f"Listening on {args.port} at {args.baud} baud (nothing is sent). Ctrl+C to stop.\n")

    def flush(t: float) -> None:
        nonlocal buf
        if not buf:
            return
        kind = describe_chunk(buf)
        text = buf.decode("ascii", errors="replace").replace("\r", "\\r").replace("\n", "\\n")
        line = f"{t:9.3f}  {len(buf):4d} B  {kind:<26} {buf.hex(' ')}"
        if kind == "text" or not kind:
            line += f"  |{text}|"
        print(line)
        if log:
            log.write(line + "\n")
        if len(chunks) < 2000:
            chunks.append({"t": round(t, 4), "hex": buf.hex(), "kind": kind})
        buf = b""

    closed = ""
    try:
        while args.seconds <= 0 or time.perf_counter() - t_start < args.seconds:
            try:
                data = ser.read(256)
            except serial.SerialException as e:  # adapter unplugged, connection closed
                closed = str(e)
                print(f"\nThe line went away ({e}); stopping and keeping what was recorded.")
                break
            now = time.perf_counter()
            if data:
                if buf and now - last_byte > gap:
                    flush(last_byte - t_start)
                buf += data
                last_byte = now
            elif buf and now - last_byte > gap:
                flush(last_byte - t_start)
    except KeyboardInterrupt:
        pass
    finally:
        flush(last_byte - t_start)
        ser.close()
        if log:
            log.close()
    print(f"\n{len(chunks)} chunks")
    return {"baud": args.baud, "chunks": chunks, "line_closed": closed}


# --------------------------------------------------------------------------------------------
# report
# --------------------------------------------------------------------------------------------


def cmd_report(args: argparse.Namespace) -> None:
    results = load_results(args.results)
    runs = results.get("runs", [])
    if not runs:
        sys.exit(f"No runs in {args.results}")
    lines = ["# Probe results", ""]
    ident = next((r for r in reversed(runs) if r["command"] == "identify" and r["data"].get("ok")), None)
    if ident:
        d = ident["data"]["decoded"]
        lines += [f"- Model: **{d.get('model')}** (id {d.get('model_id')})",
                  f"- Firmware: **{d.get('firmware')}** (raw {d.get('firmware_raw')})",
                  f"- Serial: {d.get('serial')}", ""]
    for run in runs:
        data = run["data"]
        head = f"## {run['command']} · {run['time']} · {run.get('port')} @ {run.get('baud')} baud"
        if run["command"] == "speed":
            lines += [head, "", "| Pattern | OK | Errors | Rate /s | Median ms | p95 ms | Max ms | Device ms |",
                      "|---|---|---|---|---|---|---|---|"]
            for p in data["patterns"]:
                if p["ok"]:
                    lines.append(f"| {p['name']} | {p['ok']} | {p['errors'] or '-'} | {p['rate_hz']:.1f} | "
                                 f"{p['latency_ms_median']:.1f} | {p['latency_ms_p95']:.1f} | "
                                 f"{p['latency_ms_max']:.1f} | {p['device_ms_median']:.1f} |")
                else:
                    lines.append(f"| {p['name']} | 0 | {p['errors']} | | | | | |")
            lines += ["", "Block sizes: " + ", ".join(f"{k}: {v}" for k, v in data["block_sizes"].items()), ""]
        elif run["command"] == "dump" and data.get("ok"):
            lines += [head, "", "| Value | Read |", "|---|---|"]
            lines += [f"| {k} | {fmt(v)} |" for k, v in data["decoded"].items() if not isinstance(v, dict)]
            lines.append("")
        else:
            lines += [head, "", "```json", json.dumps(data, indent=1)[:4000], "```", ""]
    text = "\n".join(lines)
    if args.md:
        with open(args.md, "w", encoding="utf-8") as f:
            f.write(text)
        print(f"Written to {args.md}")
    else:
        print(text)


# --------------------------------------------------------------------------------------------
# main
# --------------------------------------------------------------------------------------------


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(description="Phase 0 probe for Riden RD60xx supplies (see docs/hardware/phase0.md).")
    ap.add_argument("--port", help="COM5, /dev/ttyUSB0, or a pyserial URL such as socket://127.0.0.1:5020")
    ap.add_argument("--baud", type=int, default=9600, help="as set in the supply's menu (default 9600)")
    ap.add_argument("--address", type=int, default=1, help="Modbus address (default 1)")
    ap.add_argument("--timeout-ms", type=float, default=500, help="answer timeout (default 500 ms)")
    ap.add_argument("--gap-ms", type=float, default=0, help="extra silence between requests")
    ap.add_argument("--results", default=DEFAULT_RESULTS, help=f"results file (default {DEFAULT_RESULTS})")
    ap.add_argument("--yes", action="store_true", help="answer every question with yes (tests)")
    sub = ap.add_subparsers(dest="command", required=True)
    sub.add_parser("identify", help="model, serial, firmware")
    p = sub.add_parser("dump", help="read and decode every known register")
    p.add_argument("--scan", metavar="FIRST-LAST", help="also read unknown registers one by one, e.g. 0-300")
    p = sub.add_parser("speed", help="how many requests per second, latency, largest block")
    p.add_argument("--count", type=int, default=100, help="requests per pattern (default 100)")
    p = sub.add_parser("watch", help="live values; shows front-panel changes")
    p.add_argument("--rate", type=float, default=5.0, help="reads per second (default 5)")
    p.add_argument("--seconds", type=float, default=0, help="stop after this long (default: Ctrl+C)")
    p.add_argument("--csv", help="also write the samples to this CSV file")
    sub.add_parser("keypad", help="does remote access lock the front panel? (interactive)")
    sub.add_parser("write-test", help="write setpoints by one step and back, set the clock (output must be off)")
    p = sub.add_parser("scan-diff", help="find the register behind a front-panel setting (interactive)")
    p.add_argument("--range", default="0-300", help="registers to compare (default 0-300)")
    p = sub.add_parser("sniff", help="listen only: show what goes over one line (e.g. supply <-> Wi-Fi module)")
    p.add_argument("--seconds", type=float, default=0, help="stop after this long (default: Ctrl+C)")
    p.add_argument("--gap-ms", type=float, default=5.0, help="a pause this long starts a new chunk (default 5)")
    p.add_argument("--log", help="also write the lines to this text file")
    p = sub.add_parser("report", help="turn the results file into Markdown")
    p.add_argument("--md", help="write to this file instead of the screen")
    return ap


COMMANDS = {"identify": cmd_identify, "dump": cmd_dump, "speed": cmd_speed, "watch": cmd_watch,
            "keypad": cmd_keypad, "write-test": cmd_write_test, "scan-diff": cmd_scan_diff,
            "sniff": cmd_sniff}


def main(argv: Optional[List[str]] = None) -> int:
    args = build_parser().parse_args(argv)
    if args.command == "report":
        cmd_report(args)
        return 0
    if not args.port:
        sys.exit("--port is needed, e.g. --port COM5 or --port /dev/ttyUSB0")
    data = COMMANDS[args.command](args)
    save_run(args.results, args.command, args, data)
    return 0 if data.get("ok", True) else 1


if __name__ == "__main__":
    raise SystemExit(main())
