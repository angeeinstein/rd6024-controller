"""Riden RD60xx power supplies over Modbus RTU: framing, model table, register map, decoding.

Shared by rd_probe.py (talks to a real supply) and rd_sim.py (pretends to be one). Pure Python
plus pyserial. The register map and the model table come from the community projects
Baldanos/rd6006, ShayBox/Riden and morgendagen/riden-dongle; everything here is to be confirmed on
real supplies, which is what rd_probe.py is for.
"""

from __future__ import annotations

import struct
import time
from dataclasses import dataclass
from datetime import datetime
from typing import Callable, Dict, List, Optional, Sequence, Tuple

# --------------------------------------------------------------------------------------------
# Modbus RTU framing
# --------------------------------------------------------------------------------------------

FC_READ_HOLDING = 0x03
FC_WRITE_SINGLE = 0x06
FC_WRITE_MULTIPLE = 0x10

EXCEPTION_NAMES = {
    1: "illegal function",
    2: "illegal data address",
    3: "illegal data value",
    4: "device failure",
}


def crc16(data: bytes) -> int:
    """Modbus CRC-16 (polynomial 0xA001, start 0xFFFF)."""
    crc = 0xFFFF
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ 0xA001 if crc & 1 else crc >> 1
    return crc


def with_crc(pdu: bytes) -> bytes:
    """Append the CRC, low byte first, as Modbus RTU sends it."""
    return pdu + struct.pack("<H", crc16(pdu))


def crc_ok(frame: bytes) -> bool:
    return len(frame) >= 4 and crc16(frame[:-2]) == struct.unpack("<H", frame[-2:])[0]


def build_read(address: int, start: int, count: int) -> bytes:
    return with_crc(struct.pack(">BBHH", address, FC_READ_HOLDING, start, count))


def build_write_single(address: int, register: int, value: int) -> bytes:
    return with_crc(struct.pack(">BBHH", address, FC_WRITE_SINGLE, register, value & 0xFFFF))


def build_write_multiple(address: int, start: int, values: Sequence[int]) -> bytes:
    body = struct.pack(">BBHHB", address, FC_WRITE_MULTIPLE, start, len(values), 2 * len(values))
    body += b"".join(struct.pack(">H", v & 0xFFFF) for v in values)
    return with_crc(body)


def wire_time_s(n_bytes: int, baud: int) -> float:
    """Time n bytes take on the wire with 8N1 (10 bits per byte)."""
    return n_bytes * 10.0 / baud


class ModbusError(Exception):
    """Base class; `kind` is a short word used in statistics."""

    kind = "error"


class ModbusTimeout(ModbusError):
    kind = "timeout"


class ModbusCrcError(ModbusError):
    kind = "crc"


class ModbusFrameError(ModbusError):
    kind = "frame"


class ModbusException(ModbusError):
    """The device answered with a Modbus exception."""

    kind = "exception"

    def __init__(self, function: int, code: int):
        self.function = function
        self.code = code
        super().__init__(f"function {function:#04x}: exception {code} ({EXCEPTION_NAMES.get(code, '?')})")


@dataclass
class Transaction:
    """One request and its answer, with times in seconds."""

    request: bytes
    response: bytes
    latency_s: float  # from the end of sending to the end of receiving


class RtuClient:
    """A Modbus RTU master on a serial port or a pyserial URL (e.g. socket://host:port).

    No retries: the probe wants to see every error. `last` holds the newest transaction.
    """

    def __init__(self, port: str, baud: int, address: int = 1, timeout_s: float = 0.5,
                 gap_ms: float = 0.0, serial_obj=None):
        if serial_obj is None:
            import serial  # pyserial

            serial_obj = serial.serial_for_url(port, baudrate=baud, bytesize=8, parity="N",
                                               stopbits=1, timeout=timeout_s)
        self.ser = serial_obj
        self.port = port
        self.baud = baud
        self.address = address
        self.timeout_s = timeout_s
        # Silence between frames: 3.5 characters, fixed 1.75 ms above 19200 baud (Modbus spec),
        # or longer if asked for.
        t35 = 3.5 * 10.0 / baud if baud <= 19200 else 0.00175
        self.gap_s = max(t35, gap_ms / 1000.0)
        self._last_activity = 0.0
        self.last: Optional[Transaction] = None
        # Over a network URL (socket://, rfc2217://) the baud rate does not set the wire time.
        self.is_network = "://" in port

    def wire_time_s(self, n_bytes: int) -> float:
        return 0.0 if self.is_network else wire_time_s(n_bytes, self.baud)

    def close(self) -> None:
        self.ser.close()

    # -- low level ---------------------------------------------------------------------------

    def _read_exact(self, n: int, deadline: float) -> bytes:
        buf = b""
        while len(buf) < n:
            remaining = deadline - time.perf_counter()
            if remaining <= 0:
                break
            self.ser.timeout = remaining
            chunk = self.ser.read(n - len(buf))
            if chunk:
                buf += chunk
        return buf

    def transact(self, request: bytes) -> bytes:
        """Send one frame and return the checked answer frame (address .. CRC)."""
        wait = self._last_activity + self.gap_s - time.perf_counter()
        if wait > 0:
            time.sleep(wait)
        self.ser.reset_input_buffer()
        self.ser.write(request)
        self.ser.flush()
        sent = time.perf_counter()
        # The answer can only start after our request has left the wire.
        deadline = sent + self.wire_time_s(len(request)) + self.timeout_s
        try:
            head = self._read_exact(2, deadline)
            if len(head) < 2:
                raise ModbusTimeout(f"no answer within {self.timeout_s * 1000:.0f} ms")
            address, function = head[0], head[1]
            if function & 0x80:
                rest = self._read_exact(3, deadline)
                frame = head + rest
                if len(frame) < 5:
                    raise ModbusTimeout("exception answer cut short")
                if not crc_ok(frame):
                    raise ModbusCrcError(f"bad CRC in {frame.hex(' ')}")
                raise ModbusException(function & 0x7F, frame[2])
            if function == FC_READ_HOLDING:
                count = self._read_exact(1, deadline)
                if not count:
                    raise ModbusTimeout("answer cut short after the header")
                rest = self._read_exact(count[0] + 2, deadline)
                frame = head + count + rest
                if len(rest) < count[0] + 2:
                    raise ModbusTimeout(f"answer cut short ({len(frame)} bytes)")
            elif function in (FC_WRITE_SINGLE, FC_WRITE_MULTIPLE):
                rest = self._read_exact(6, deadline)
                frame = head + rest
                if len(rest) < 6:
                    raise ModbusTimeout(f"answer cut short ({len(frame)} bytes)")
            else:
                raise ModbusFrameError(f"unexpected function {function:#04x} in the answer")
            if not crc_ok(frame):
                raise ModbusCrcError(f"bad CRC in {frame.hex(' ')}")
            if address != request[0] or function != request[1]:
                raise ModbusFrameError(f"answer for address {address} function {function:#04x}, "
                                       f"asked address {request[0]} function {request[1]:#04x}")
            self.last = Transaction(request, frame, time.perf_counter() - sent)
            return frame
        finally:
            self._last_activity = time.perf_counter()

    # -- functions ---------------------------------------------------------------------------

    def read_holding(self, start: int, count: int) -> List[int]:
        frame = self.transact(build_read(self.address, start, count))
        if frame[2] != 2 * count:
            raise ModbusFrameError(f"asked {count} registers, got {frame[2]} bytes")
        return list(struct.unpack(f">{count}H", frame[3:3 + 2 * count]))

    def write_single(self, register: int, value: int) -> None:
        request = build_write_single(self.address, register, value)
        frame = self.transact(request)
        if frame[:6] != request[:6]:
            raise ModbusFrameError(f"write echo differs: {frame.hex(' ')}")

    def write_multiple(self, start: int, values: Sequence[int]) -> None:
        frame = self.transact(build_write_multiple(self.address, start, values))
        got_start, got_count = struct.unpack(">HH", frame[2:6])
        if (got_start, got_count) != (start, len(values)):
            raise ModbusFrameError(f"write answer for {got_start}+{got_count}, asked {start}+{len(values)}")


# --------------------------------------------------------------------------------------------
# Models
# --------------------------------------------------------------------------------------------


@dataclass(frozen=True)
class Model:
    name: str
    v_div: int  # raw units per volt (setpoints, output, battery)
    i_div: int  # raw units per ampere
    p_div: int  # raw units per watt
    v_max: float
    i_max: float
    v_in_div: int = 100
    # Models that switch current ranges (RD6012P): divisor per value of register 20.
    i_div_by_range: Optional[Tuple[int, ...]] = None


# (first id, last id, model). From ShayBox/Riden and riden-dongle; ranges cover variants.
MODELS: List[Tuple[int, int, Model]] = [
    (60060, 60064, Model("RD6006", 100, 1000, 100, 60.0, 6.0)),
    (60065, 60065, Model("RD6006P", 1000, 10000, 1000, 60.0, 6.0)),
    (60066, 60066, Model("RK6006", 100, 1000, 100, 60.0, 6.0)),
    (60120, 60124, Model("RD6012", 100, 100, 100, 60.0, 12.0)),
    (60125, 60129, Model("RD6012P", 1000, 1000, 1000, 60.0, 12.0, i_div_by_range=(10000, 1000))),
    (60180, 60184, Model("RD6018", 100, 100, 100, 60.0, 18.0)),
    (60185, 60189, Model("RD6018P", 1000, 1000, 1000, 60.0, 18.0)),
    (60240, 60244, Model("RD6024", 100, 100, 100, 60.0, 24.0)),
    (60300, 60304, Model("RD6030", 100, 100, 100, 60.0, 30.0)),
]


def model_for_id(model_id: int) -> Optional[Model]:
    for first, last, model in MODELS:
        if first <= model_id <= last:
            return model
    return None


def model_by_name(name: str) -> Model:
    for _, _, model in MODELS:
        if model.name.lower() == name.lower():
            return model
    raise KeyError(name)


def first_id(name: str) -> int:
    for first, _, model in MODELS:
        if model.name.lower() == name.lower():
            return first
    raise KeyError(name)


# --------------------------------------------------------------------------------------------
# Register map
# --------------------------------------------------------------------------------------------

REGISTER_NAMES: Dict[int, str] = {
    0: "id", 1: "serial_hi", 2: "serial_lo", 3: "firmware",
    4: "int_temp_c_sign", 5: "int_temp_c", 6: "int_temp_f_sign", 7: "int_temp_f",
    8: "v_set", 9: "i_set", 10: "v_out", 11: "i_out", 12: "p_out_hi", 13: "p_out_lo",
    14: "v_in", 15: "keypad_lock", 16: "protection", 17: "cv_cc", 18: "output", 19: "preset",
    20: "current_range",
    32: "battery_mode", 33: "v_battery",
    34: "ext_temp_c_sign", 35: "ext_temp_c", 36: "ext_temp_f_sign", 37: "ext_temp_f",
    38: "ah_hi", 39: "ah_lo", 40: "wh_hi", 41: "wh_lo",
    48: "year", 49: "month", 50: "day", 51: "hour", 52: "minute", 53: "second",
    55: "cal_v_out_zero", 56: "cal_v_out_scale", 57: "cal_v_back_zero", 58: "cal_v_back_scale",
    59: "cal_i_out_zero", 60: "cal_i_out_scale", 61: "cal_i_back_zero", 62: "cal_i_back_scale",
    66: "take_ok", 67: "take_out", 68: "boot_power", 69: "buzzer", 70: "logo", 71: "language",
    72: "backlight",
}
for _m in range(10):
    for _k, _suffix in enumerate(("v", "i", "ovp", "ocp")):
        REGISTER_NAMES[80 + 4 * _m + _k] = f"m{_m}_{_suffix}"
REGISTER_NAMES[256] = "system"


@dataclass(frozen=True)
class Group:
    name: str
    start: int
    count: int
    note: str = ""


# The blocks a controller reads. `status` is the one read every poll cycle.
GROUPS: List[Group] = [
    Group("identity", 0, 4, "model, serial, firmware"),
    Group("temperature", 4, 4, "internal temperature"),
    Group("status", 8, 11, "setpoints, measurements, V in, protection, CV/CC, output"),
    Group("preset_range", 19, 2, "active preset, current range (RD6012P)"),
    Group("battery", 32, 10, "battery mode and voltage, probe temperature, Ah, Wh"),
    Group("clock", 48, 6, "date and time"),
    Group("calibration", 55, 8, "read only, never written"),
    Group("settings", 66, 7, "take ok/out, boot power, buzzer, logo, language, backlight"),
    Group("presets", 80, 40, "M0-M9: V, I, OVP, OCP"),
]

# Registers rd_probe may write. Setpoints and the clock only: never output (18), preset recall
# (19), calibration (55-62), settings or the bootloader register (256).
PROBE_WRITABLE = frozenset({8, 9, 48, 49, 50, 51, 52, 53})

# Registers that nothing in this project ever writes.
NEVER_WRITE = frozenset(range(55, 63)) | {256}


def _signed(sign: int, value: int) -> int:
    return -value if sign else value


def _u32(hi: int, lo: int) -> int:
    return (hi << 16) | lo


def current_divisor(model: Model, regs: Dict[int, int]) -> int:
    if model.i_div_by_range and 20 in regs and regs[20] < len(model.i_div_by_range):
        return model.i_div_by_range[regs[20]]
    return model.i_div


def decode(regs: Dict[int, int], model: Optional[Model]) -> Dict[str, object]:
    """Turn raw registers into named values. Only registers present in `regs` are decoded."""
    out: Dict[str, object] = {}
    has = regs.__contains__
    if has(0):
        out["model_id"] = regs[0]
        out["model"] = model.name if model else "unknown"
    if has(1) and has(2):
        out["serial"] = _u32(regs[1], regs[2])
    if has(3):
        out["firmware_raw"] = regs[3]
        out["firmware"] = f"{regs[3] // 100}.{regs[3] % 100:02d}"
    if has(4) and has(5):
        out["int_temp_c"] = _signed(regs[4], regs[5])
    if model is not None:
        vd, pd = model.v_div, model.p_div
        idiv = current_divisor(model, regs)
        for reg, name, div in ((8, "v_set", vd), (9, "i_set", idiv), (10, "v_out", vd),
                               (11, "i_out", idiv), (33, "v_battery", vd)):
            if has(reg):
                out[name] = regs[reg] / div
        if has(12) and has(13):
            out["p_out"] = _u32(regs[12], regs[13]) / pd
        if has(14):
            out["v_in"] = regs[14] / model.v_in_div
        for m in range(10):
            base = 80 + 4 * m
            if all(has(base + k) for k in range(4)):
                out[f"m{m}"] = {"v": regs[base] / vd, "i": regs[base + 1] / idiv,
                                "ovp": regs[base + 2] / vd, "ocp": regs[base + 3] / idiv}
    if has(15):
        out["keypad_lock"] = bool(regs[15])
    if has(16):
        out["protection"] = {0: "none", 1: "OVP", 2: "OCP"}.get(regs[16], f"code {regs[16]}")
    if has(17):
        out["mode"] = "CC" if regs[17] else "CV"
    if has(18):
        out["output"] = bool(regs[18])
    if has(19):
        out["preset"] = regs[19]
    if has(20):
        out["current_range"] = regs[20]
    if has(32):
        out["battery_mode"] = bool(regs[32])
    if has(34) and has(35):
        out["ext_temp_c"] = _signed(regs[34], regs[35])
    if has(38) and has(39):
        out["ah"] = _u32(regs[38], regs[39]) / 1000
    if has(40) and has(41):
        out["wh"] = _u32(regs[40], regs[41]) / 1000
    if all(has(r) for r in range(48, 54)):
        y, mo, d, h, mi, s = (regs[r] for r in range(48, 54))
        out["clock"] = f"{y:04d}-{mo:02d}-{d:02d} {h:02d}:{mi:02d}:{s:02d}"
    for reg in range(66, 73):
        if has(reg):
            out[REGISTER_NAMES[reg]] = regs[reg]
    for reg in range(55, 63):
        if has(reg):
            out[REGISTER_NAMES[reg]] = regs[reg]
    return out


def clock_registers(now: Optional[datetime] = None) -> List[int]:
    now = now or datetime.now()
    return [now.year, now.month, now.day, now.hour, now.minute, now.second]


def percentile(values: Sequence[float], p: float) -> float:
    if not values:
        return float("nan")
    s = sorted(values)
    k = (len(s) - 1) * p / 100.0
    lo = int(k)
    hi = min(lo + 1, len(s) - 1)
    return s[lo] + (s[hi] - s[lo]) * (k - lo)


def timed(fn: Callable[[], object]) -> Tuple[object, float]:
    t0 = time.perf_counter()
    result = fn()
    return result, time.perf_counter() - t0
