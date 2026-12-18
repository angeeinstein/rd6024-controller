#!/usr/bin/env python3
"""A simulated Riden RD60xx on a TCP port, speaking Modbus RTU frames (no Modbus TCP header).

For trying rd_probe.py and later the firmware's Modbus code without a supply:

    python tools/rd_sim.py --port 5020                     # simulated RD6024
    python tools/rd_probe.py --port socket://127.0.0.1:5020 identify

It models what the community documents, not what is verified: the register map of rdlib.py,
a resistive load (CV/CC), the keypad lock during remote access, and an answer delay like the
stock firmware's. Writes to the calibration registers (55-62) and the bootloader register (256)
are refused with exception 4, so a test notices them.
"""

from __future__ import annotations

import argparse
import socket
import socketserver
import struct
import threading
import time
from typing import Dict, List, Optional

try:  # run as a script from tools/, or imported by the tests
    import rdlib
except ImportError:  # pragma: no cover
    from tools import rdlib  # type: ignore

N_REGISTERS = 300


class SimRiden:
    """The register model. Thread-safe; one instance can serve several connections."""

    def __init__(self, model_name: str = "RD6024", firmware: int = 136, address: int = 1,
                 load_ohms: float = 10.0, latency_ms: float = 40.0, keypad_release_s: float = 2.0):
        self.model = rdlib.model_by_name(model_name)
        self.address = address
        self.load_ohms = load_ohms
        self.latency_s = latency_ms / 1000.0
        self.keypad_release_s = keypad_release_s
        self.lock = threading.Lock()
        self.regs: List[int] = [0] * N_REGISTERS
        self.last_access = 0.0
        self.writes: List[tuple] = []  # (register, value) of every accepted write
        self.refused_writes: List[tuple] = []
        self.reject_write_multiple = False  # pretend function 16 is not supported (tests)
        r = self.regs
        m = self.model
        r[0] = rdlib.first_id(model_name) + (1 if model_name.upper() == "RD6024" else 0)
        r[1], r[2] = 0, 12345
        r[3] = firmware
        r[5], r[7] = 25, 77
        r[8], r[9] = int(5.0 * m.v_div), int(1.0 * m.i_div)
        r[14] = int(65.0 * m.v_in_div)
        r[35], r[37] = 22, 72
        r[48:54] = [2026, 1, 1, 0, 0, 0]
        r[66:73] = [0, 0, 0, 1, 0, 0, 3]
        for n in range(10):
            base = 80 + 4 * n
            r[base:base + 4] = [int((n + 1) * m.v_div), int(m.i_div), int(62 * m.v_div), int(m.i_max * 1.05 * m.i_div)]

    # -- physics -----------------------------------------------------------------------------

    def _update(self) -> None:
        r, m = self.regs, self.model
        idiv = rdlib.current_divisor(m, {20: r[20]})
        if r[18]:
            v_set, i_set = r[8] / m.v_div, r[9] / idiv
            i_load = v_set / self.load_ohms
            if i_load > i_set:
                v, i, cc = i_set * self.load_ohms, i_set, 1
            else:
                v, i, cc = v_set, i_load, 0
        else:
            v, i, cc = 0.0, 0.0, 0
        r[10], r[11], r[17] = int(round(v * m.v_div)), int(round(i * idiv)), cc
        p = int(round(v * i * m.p_div))
        r[12], r[13] = (p >> 16) & 0xFFFF, p & 0xFFFF
        r[15] = 1 if time.monotonic() - self.last_access < self.keypad_release_s else 0

    def _write(self, register: int, value: int) -> Optional[int]:
        """Apply one register write; returns an exception code or None."""
        if register in rdlib.NEVER_WRITE:
            self.refused_writes.append((register, value))
            return 4
        if register >= N_REGISTERS:
            return 2
        self.regs[register] = value & 0xFFFF
        self.writes.append((register, value))
        if register == 19 and value < 10:  # preset recall: copy Mn to the setpoints and M0
            base = 80 + 4 * value
            self.regs[8], self.regs[9] = self.regs[base], self.regs[base + 1]
            self.regs[80:84] = self.regs[base:base + 4]
        return None

    # -- protocol ----------------------------------------------------------------------------

    def handle(self, frame: bytes) -> Optional[bytes]:
        """Answer one complete request frame. None means no answer (wrong address, bad CRC)."""
        if not rdlib.crc_ok(frame) or frame[0] != self.address:
            return None
        function = frame[1]
        with self.lock:
            self.last_access = time.monotonic()
            self._update()
            if function == rdlib.FC_READ_HOLDING:
                start, count = struct.unpack(">HH", frame[2:6])
                if count < 1 or count > 125 or start + count > N_REGISTERS:
                    return self._exception(function, 2)
                data = b"".join(struct.pack(">H", v) for v in self.regs[start:start + count])
                return rdlib.with_crc(bytes([self.address, function, 2 * count]) + data)
            if function == rdlib.FC_WRITE_SINGLE:
                register, value = struct.unpack(">HH", frame[2:6])
                code = self._write(register, value)
                if code:
                    return self._exception(function, code)
                self._update()
                return frame[:8]
            if function == rdlib.FC_WRITE_MULTIPLE:
                if self.reject_write_multiple:
                    return self._exception(function, 1)
                start, count = struct.unpack(">HH", frame[2:6])
                values = struct.unpack(f">{count}H", frame[7:7 + 2 * count])
                if any(start + k in rdlib.NEVER_WRITE for k in range(count)):
                    self.refused_writes.append((start, values))
                    return self._exception(function, 4)
                for k, v in enumerate(values):
                    code = self._write(start + k, v)
                    if code:
                        return self._exception(function, code)
                self._update()
                return rdlib.with_crc(frame[:6])
            return self._exception(function, 1)

    def _exception(self, function: int, code: int) -> bytes:
        return rdlib.with_crc(bytes([self.address, function | 0x80, code]))


def split_frame(buf: bytes) -> Optional[int]:
    """Length of the first complete request in buf, or None if more bytes are needed."""
    if len(buf) < 2:
        return None
    function = buf[1]
    if function == rdlib.FC_WRITE_MULTIPLE:
        if len(buf) < 7:
            return None
        n = 9 + buf[6]
    else:
        n = 8
    return n if len(buf) >= n else None


class _Handler(socketserver.BaseRequestHandler):
    def handle(self) -> None:
        sim: SimRiden = self.server.sim  # type: ignore[attr-defined]
        self.request.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        buf = b""
        while True:
            try:
                chunk = self.request.recv(512)
            except OSError:
                return
            if not chunk:
                return
            buf += chunk
            while True:
                n = split_frame(buf)
                if n is None:
                    break
                frame, buf = buf[:n], buf[n:]
                answer = sim.handle(frame)
                if not rdlib.crc_ok(frame):
                    buf = b""  # resynchronise, as a real device does after a pause
                if answer is not None:
                    time.sleep(sim.latency_s)
                    try:
                        self.request.sendall(answer)
                    except OSError:
                        return


class SimServer(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True

    def __init__(self, sim: SimRiden, host: str = "127.0.0.1", port: int = 5020):
        super().__init__((host, port), _Handler)
        self.sim = sim

    @property
    def url(self) -> str:
        host, port = self.server_address[:2]
        return f"socket://{host}:{port}"


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--port", type=int, default=5020, help="TCP port (default 5020)")
    ap.add_argument("--host", default="127.0.0.1", help="address to listen on (default 127.0.0.1)")
    ap.add_argument("--model", default="RD6024", help="RD6006, RD6012, RD6018, RD6024, ... (default RD6024)")
    ap.add_argument("--firmware", type=int, default=136, help="firmware register value (136 = 1.36)")
    ap.add_argument("--latency-ms", type=float, default=40.0, help="answer delay (default 40 ms)")
    ap.add_argument("--load-ohms", type=float, default=10.0, help="simulated load (default 10 ohm)")
    args = ap.parse_args(argv)
    sim = SimRiden(args.model, args.firmware, latency_ms=args.latency_ms, load_ohms=args.load_ohms)
    with SimServer(sim, args.host, args.port) as server:
        print(f"Simulated {args.model} at {server.url} (Ctrl+C to stop)")
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
