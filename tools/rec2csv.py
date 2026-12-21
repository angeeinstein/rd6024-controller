#!/usr/bin/env python3
"""Turn recording parts (p1.rec, p2.rec, ...) into the same CSV as the controller's export.

This is the reader of record for the recording format (docs/spec/recording-format.md). It reads
the raw part files from GET /api/recordings/<id>/parts/<k>.rec (or copied from the controller's
flash or, later, its SD card) and writes the CSV that GET /api/recordings/<id>/csv makes for
the same choices, byte for byte. The C++ side is src/core/rec_format.cpp and rec_csv.cpp;
change both together. tools/tests/test_rec2csv.py checks both against the golden files in
tools/tests/data/.

    python tools/rec2csv.py r12/p1.rec r12/p2.rec -o bench.csv       (finds r12/marks.bin, r12/info.json)
    python tools/rec2csv.py p1.rec --delimiter semicolon --decimal comma --time local --tz-offset-min 60
    python tools/rec2csv.py p1.rec --time seconds --values all -o -          (to stdout)

Choices (the export dialog's, docs/spec/recording.md "Export"):
    --delimiter comma|semicolon|tab   (default comma)
    --decimal point|comma             (comma is refused with the comma delimiter)
    --time utc|local|seconds          (default utc when the clock was set, else seconds)
    --tz-offset-min N                 for --time local: minutes east of UTC, -720..840
    --values mean|all                 all: min, mean and max columns (time steps of 1 s and more)
    --marks FILE                      the markers; default: marks.bin next to the first part
    --info FILE                       the recording's info.json; default: the one next to the
                                      first part. A part whose header has no clock (it began
                                      before the controller's clock was set) takes its start
                                      time from info.json's parts[].start_unix_ms
    --no-marks                        no marker column (it is on by default, as in the API; it
                                      stays empty without a marks.bin)
    --bom / --no-bom                  the UTF-8 byte order mark first (default on: Excel needs it
                                      to show "°C" right)
    --from-s S --to-s S               a part of the recording, in seconds from its start
Without -o the file name is the controller's: <name>_<YYYY-MM-DD_HHMMSS>.csv.

A part whose header is damaged is refused with a sentence. Records whose CRC fails are skipped
and counted: a time step reads as a gap (an empty row), a reading has no row. A last record cut
short by a power cut is ignored. A summary goes to stderr.

Python 3.9+, standard library only.
"""

from __future__ import annotations

import argparse
import datetime
import json
import math
import struct
import sys
import zlib
from dataclasses import dataclass, field
from pathlib import Path
from typing import List, Optional, Sequence, Tuple

VERSION = 1
HEADER_SIZE = 512
MAX_CHANNELS = 14
MARKER_SIZE = 256
MARKER_CRC = 254  # CRC-16 over bytes 0-253
BOM = b"\xef\xbb\xbf"
MAGIC = b"RDCREC\r\n"
KIND_READINGS = 1
KIND_STEPS = 2
MAX_DECIMALS = 6
NAME_MAX = 48  # bytes of the recording name kept in the file name
MARKER_JOIN = b" | "
MIN_TZ, MAX_TZ = -720, 840
READINGS_GAP_MS = 1000  # kind 1: a longer hole between two readings is a gap
NOMINAL_READ_MS = 200
SOURCES = ("manual", "charge", "run")


class FormatError(Exception):
    """A part that cannot be read; the message is a sentence for a person."""


# ---- CRC -------------------------------------------------------------------------------------


def _crc16_table() -> List[int]:
    table = []
    for i in range(256):
        c = i << 8
        for _ in range(8):
            c = ((c << 1) ^ 0x1021) & 0xFFFF if c & 0x8000 else (c << 1) & 0xFFFF
        table.append(c)
    return table


_CRC16 = _crc16_table()


def crc16_ccitt(data: bytes, crc: int = 0xFFFF) -> int:
    """CRC-16/CCITT-FALSE (poly 0x1021, init 0xFFFF, no reflection, no final XOR)."""
    for b in data:
        crc = ((crc << 8) & 0xFFFF) ^ _CRC16[((crc >> 8) ^ b) & 0xFF]
    return crc


def record_crc_ok(rec: bytes, crc_offset: int) -> bool:
    want = struct.unpack_from("<H", rec, crc_offset)[0]
    return crc16_ccitt(rec[:crc_offset] + rec[crc_offset + 2 :]) == want


# ---- header ----------------------------------------------------------------------------------


def _text(raw: bytes) -> bytes:
    """A text field: the bytes up to the first NUL (not always NUL-terminated)."""
    n = raw.find(b"\0")
    return raw if n < 0 else raw[:n]


@dataclass
class Channel:
    name: bytes
    decimals: int
    unit: bytes


@dataclass
class PartHeader:
    record_size: int
    kind: int
    channel_count: int
    step_ms: int
    part: int
    start_unix_ms: int
    start_boot_ms: int
    rec_id: bytes
    name: bytes
    source: str
    source_name: bytes
    device_id: bytes
    firmware: bytes
    model: bytes
    channels: List[Channel]


def record_size(kind: int, n: int) -> int:
    if not 1 <= n <= MAX_CHANNELS:
        return 0
    return {KIND_READINGS: 8 + 4 * n, KIND_STEPS: 4 + 12 * n}.get(kind, 0)


def parse_header(buf: bytes) -> PartHeader:
    """Checks and reads the 512-byte header; FormatError with the controller's sentences."""
    if len(buf) < HEADER_SIZE:
        raise FormatError("The file is too short for a recording part (it needs a 512-byte header).")
    if buf[:6] != MAGIC[:6]:
        raise FormatError("This is not a recording part: it does not start with RDCREC.")
    if buf[:8] != MAGIC:
        raise FormatError(
            "The file was damaged by a text-mode copy (its CR LF bytes were changed); copy it as a binary file."
        )
    version = struct.unpack_from("<H", buf, 8)[0]
    if version != VERSION:
        raise FormatError(f"This part is in format version {version}; this reader knows version {VERSION} only.")
    if zlib.crc32(buf[:508]) != struct.unpack_from("<I", buf, 508)[0]:
        raise FormatError("The part's header is damaged (its CRC-32 does not match); it is not read.")
    header_size, rec_size, kind, n, step_ms, part, start_unix, start_boot = struct.unpack_from("<HHBBIIqq", buf, 10)
    if header_size != HEADER_SIZE:
        raise FormatError("The part's header size is not 512 bytes, as version 1 has it.")
    if kind not in (KIND_READINGS, KIND_STEPS):
        raise FormatError("The part's kind is unknown (only 1, readings, and 2, time steps, exist).")
    if not 1 <= n <= MAX_CHANNELS:
        raise FormatError("The part's channel count is not between 1 and 14.")
    if rec_size != record_size(kind, n):
        raise FormatError("The part's record size does not match its kind and channel count.")
    if kind == KIND_STEPS and step_ms == 0:
        raise FormatError("The part has time steps of 0 ms.")
    channels = []
    for k in range(n):
        e = buf[256 + 16 * k : 272 + 16 * k]
        channels.append(Channel(_text(e[:11]), e[11], _text(e[12:16])))
    return PartHeader(
        record_size=rec_size,
        kind=kind,
        channel_count=n,
        step_ms=step_ms,
        part=part,
        start_unix_ms=start_unix,
        start_boot_ms=start_boot,
        rec_id=_text(buf[40:48]),
        name=_text(buf[48:112]),
        source=SOURCES[buf[112]] if buf[112] < len(SOURCES) else "manual",
        source_name=_text(buf[116:180]),
        device_id=_text(buf[180:204]),
        firmware=_text(buf[204:228]),
        model=_text(buf[228:244]),
        channels=channels,
    )


# ---- records ---------------------------------------------------------------------------------

Value = Optional[float]  # None = missing (NaN in the file)


def _f32(raw: bytes, offset: int) -> Value:
    v = struct.unpack_from("<f", raw, offset)[0]
    return v if math.isfinite(v) else None


@dataclass
class Record:
    ok: bool  # CRC good
    t_ms: int  # kind 2: index x step; kind 1: t (0 when bad)
    count: int  # status reads; 0 = a gap or a bad record
    values: List[Tuple[Value, Value, Value]]  # per channel: min, max, mean


@dataclass
class Part:
    path: str
    header: PartHeader
    records: List[Record]
    partial_tail: bool
    bad_records: int = 0
    # The part's running length from info.json (parts[].length_ms), set after a clean reboot: its
    # last time step may be only partly filled, so the file's extent would place the next part late.
    ran_ms: Optional[int] = None

    def placed_length_ms(self) -> int:
        """The length that places the next part (rec_session.h part_ran_ms): info.json's running
        length when known, else the file's extent (an unclean shutdown)."""
        return self.ran_ms if self.ran_ms is not None and self.ran_ms > 0 else self.length_ms()

    def length_ms(self) -> int:
        """Kind 2: records x step; kind 1: the last good record's t."""
        if self.header.kind == KIND_STEPS:
            return len(self.records) * self.header.step_ms
        for r in reversed(self.records):
            if r.ok:
                return r.t_ms
        return 0

    def gaps(self) -> Tuple[int, int]:
        """(gaps, gap ms): kind 2 runs of gap records; kind 1 holes above 1 s, less 200 ms each."""
        gaps = gap_ms = 0
        if self.header.kind == KIND_STEPS:
            prev = False
            for r in self.records:
                gap = not r.ok or r.count == 0
                if gap:
                    gaps += 0 if prev else 1
                    gap_ms += self.header.step_ms
                prev = gap
            return gaps, gap_ms
        prev_t = 0
        for r in self.records:
            if not r.ok:
                continue
            if r.t_ms - prev_t > READINGS_GAP_MS:
                gaps += 1
                gap_ms += r.t_ms - prev_t - NOMINAL_READ_MS
            prev_t = r.t_ms
        return gaps, gap_ms


def parse_part(data: bytes, path: str = "") -> Part:
    h = parse_header(data)
    n = h.channel_count
    size = h.record_size
    body = data[HEADER_SIZE:]
    count = len(body) // size
    nan3 = [(None, None, None)] * n
    records: List[Record] = []
    bad = 0
    for i in range(count):
        raw = body[i * size : (i + 1) * size]
        if h.kind == KIND_READINGS:
            if not record_crc_ok(raw, 6):
                bad += 1
                records.append(Record(False, 0, 0, list(nan3)))
                continue
            t = struct.unpack_from("<I", raw, 0)[0]
            vals = []
            for c in range(n):
                v = _f32(raw, 8 + 4 * c)
                vals.append((v, v, v))
            records.append(Record(True, t, 1, vals))
        else:
            t = i * h.step_ms
            if not record_crc_ok(raw, 2):
                bad += 1
                records.append(Record(False, t, 0, list(nan3)))
                continue
            cnt = struct.unpack_from("<H", raw, 0)[0]
            if cnt == 0:
                records.append(Record(True, t, 0, list(nan3)))
                continue
            vals = [(_f32(raw, 4 + 12 * c), _f32(raw, 8 + 12 * c), _f32(raw, 12 + 12 * c)) for c in range(n)]
            records.append(Record(True, t, cnt, vals))
    return Part(path, h, records, partial_tail=len(body) % size != 0, bad_records=bad)


def read_part(path: str) -> Part:
    return parse_part(Path(path).read_bytes(), path)


@dataclass
class Marker:
    index: int
    part: int
    kind: int  # 0 note, 1 event
    level: int
    t_ms: int
    name: bytes
    text: bytes


def parse_marks(data: bytes) -> Tuple[List[Marker], int]:
    """The markers of marks.bin with a good CRC, and the count of bad ones."""
    out: List[Marker] = []
    bad = 0
    for i in range(len(data) // MARKER_SIZE):
        raw = data[i * MARKER_SIZE : (i + 1) * MARKER_SIZE]
        if crc16_ccitt(raw[:MARKER_CRC]) != struct.unpack_from("<H", raw, MARKER_CRC)[0]:
            bad += 1
            continue
        part, kind, level, t = struct.unpack_from("<HBBI", raw, 0)
        out.append(Marker(i, part, kind, level, t, _text(raw[8:40]), _text(raw[40:MARKER_CRC])))
    return out, bad


def part_t0_ms(first: bool, first_unix: int, start_unix: int, prev_t0: int, prev_length: int) -> int:
    """The part's place on the recording's time line (api.md "Each part has its own t0_s")."""
    if first:
        return 0
    follow = prev_t0 + prev_length
    if first_unix != 0 and start_unix != 0:
        return max(start_unix - first_unix, follow)
    return follow


# ---- CSV -------------------------------------------------------------------------------------


@dataclass
class CsvOptions:
    delimiter: str = "comma"  # comma, semicolon, tab
    decimal: str = "point"  # point, comma
    time: str = "utc"  # utc, local, seconds
    tz_offset_min: int = 0
    values: str = "mean"  # mean, all
    markers: bool = True
    bom: bool = True  # the UTF-8 byte order mark before the header

    def delim(self) -> bytes:
        return {"comma": b",", "semicolon": b";", "tab": b"\t"}[self.delimiter]

    def sep(self) -> str:
        return "," if self.decimal == "comma" else "."

    def check(self) -> None:
        if self.decimal == "comma" and self.delimiter == "comma":
            raise ValueError("A decimal comma needs another delimiter than the comma (semicolon or tab).")
        if not MIN_TZ <= self.tz_offset_min <= MAX_TZ:
            raise ValueError("The time zone offset must be between -720 and 840 minutes.")


def fmt_number(v: Value, decimals: int, sep: str) -> bytes:
    """As rec_csv.cpp csv_number: rounded half away from zero; empty for missing or huge."""
    if v is None or not math.isfinite(v):
        return b""
    d = max(0, min(MAX_DECIMALS, decimals))
    scale = 10**d
    x = v * float(scale)
    if not (-9e15 < x < 9e15):
        return b""
    r = int(x - 0.5) if x < 0 else int(x + 0.5)  # int() truncates, as the C++ cast
    neg = r < 0
    r = -r if neg else r
    s = ("-" if neg else "") + str(r // scale)
    if d > 0:
        s += sep + str(r % scale).zfill(d)
    return s.encode()


_EPOCH = datetime.datetime(1970, 1, 1)


def _civil(ms: int) -> datetime.datetime:
    return _EPOCH + datetime.timedelta(milliseconds=ms)


def fmt_iso(unix_ms: int, offset_min: int, zulu: bool) -> bytes:
    t = _civil(unix_ms + offset_min * 60000)
    s = f"{t.year:04d}-{t.month:02d}-{t.day:02d}T{t.hour:02d}:{t.minute:02d}:{t.second:02d}.{t.microsecond // 1000:03d}"
    if zulu:
        s += "Z"
    else:
        a = abs(offset_min)
        s += f"{'-' if offset_min < 0 else '+'}{a // 60:02d}:{a % 60:02d}"
    return s.encode()


def fmt_seconds(ms: int, sep: str) -> bytes:
    a = abs(ms)
    return f"{'-' if ms < 0 else ''}{a // 1000}{sep}{a % 1000:03d}".encode()


def header_line(o: CsvOptions, h: PartHeader) -> bytes:
    d = o.delim()
    cells = [{"utc": b"time_utc", "local": b"time_local", "seconds": b"time_s"}[o.time]]
    all_values = o.values == "all" and h.kind == KIND_STEPS
    for ch in h.channels:
        for part in (b"_min", b"_mean", b"_max") if all_values else (b"",):
            cells.append(ch.name + part + (b"_" + ch.unit if ch.unit else b""))
    if o.markers:
        cells.append(b"marker")
    return (BOM if o.bom else b"") + d.join(cells) + b"\r\n"


def _row_cells(o: CsvOptions, h: PartHeader, t0: int, rec: Record) -> bytes:
    d = o.delim()
    sep = o.sep()
    if o.time == "seconds":
        time = fmt_seconds(t0 + rec.t_ms, sep)
    elif h.start_unix_ms != 0:
        utc = o.time == "utc"
        time = fmt_iso(h.start_unix_ms + rec.t_ms, 0 if utc else o.tz_offset_min, utc)
    else:
        time = b""  # no clock
    cells = [time]
    all_values = o.values == "all" and h.kind == KIND_STEPS
    for c, ch in enumerate(h.channels):
        vmin, vmax, vmean = rec.values[c]
        if all_values:
            cells += [fmt_number(vmin, ch.decimals, sep), fmt_number(vmean, ch.decimals, sep),
                      fmt_number(vmax, ch.decimals, sep)]
        else:
            cells.append(fmt_number(vmean, ch.decimals, sep))
    return d.join(cells)


def part_rows(o: CsvOptions, part: Part, t0: int, from_ms: int, to_ms: Optional[int],
              marks: Sequence[Marker]) -> bytes:
    """The rows of one part, as rec_csv.cpp CsvPartRows: rows in [from_ms, to_ms) on the
    recording's time line, markers in the row whose step (or reading-to-next-reading span) holds
    them; before the first row into the first, after the last into the last."""
    h = part.header
    from_rel = from_ms - t0
    to_rel = None if to_ms is None else to_ms - t0
    recs = part.records
    if h.kind == KIND_STEPS:
        step = h.step_ms
        a = 0 if from_rel <= 0 else -(-from_rel // step)
        e = len(recs) if to_rel is None else (0 if to_rel <= 0 else -(-to_rel // step))
        a = min(a, len(recs))
        e = max(min(e, len(recs)), a)
        rows = recs[a:e]
    else:
        rows = [r for r in recs if r.ok and r.t_ms >= from_rel and (to_rel is None or r.t_ms < to_rel)]
    mine = sorted(
        (m for m in marks if m.part == h.part and t0 + m.t_ms >= from_ms and (to_ms is None or t0 + m.t_ms < to_ms)),
        key=lambda m: (m.t_ms, m.index),
    )
    out = bytearray()
    mk = 0
    d = o.delim()
    for j, rec in enumerate(rows):
        last = j == len(rows) - 1
        next_t = rec.t_ms + h.step_ms if h.kind == KIND_STEPS else (0 if last else rows[j + 1].t_ms)
        end = mk
        while end < len(mine) and (last or mine[end].t_ms < next_t):
            end += 1
        out += _row_cells(o, h, t0, rec)
        if o.markers:
            out += d
            if end > mk:
                out += b'"' + MARKER_JOIN.join(m.text.replace(b'"', b'""') for m in mine[mk:end]) + b'"'
        mk = end
        out += b"\r\n"
    return bytes(out)


def export(parts: Sequence[Part], marks: Sequence[Marker], o: CsvOptions, from_ms: int = 0,
           to_ms: Optional[int] = None) -> bytes:
    """The whole CSV of a recording's parts, in their order."""
    o.check()
    out = bytearray(header_line(o, parts[0].header))
    t0 = prev_len = 0
    first_unix = parts[0].header.start_unix_ms
    for k, p in enumerate(parts):
        t0 = part_t0_ms(k == 0, first_unix, p.header.start_unix_ms, t0, prev_len)
        prev_len = p.placed_length_ms()
        out += part_rows(o, p, t0, from_ms, to_ms, marks)
    return bytes(out)


def apply_info_clock(parts: Sequence[Part], info: object) -> int:
    """The clock from info.json (recording-format.md): a part whose header's start_unix_ms is 0
    takes parts[].start_unix_ms of the same k when that is set. The header's own value wins.
    Lenient like the controller: entries that do not fit are ignored. Returns how many parts got
    a time."""
    starts = {}
    lengths = {}
    entries = info.get("parts") if isinstance(info, dict) else None
    num = lambda v: isinstance(v, (int, float)) and not isinstance(v, bool) and v > 0  # noqa: E731
    for e in entries if isinstance(entries, list) else []:
        if not isinstance(e, dict) or not isinstance(e.get("k"), int):
            continue
        k, t, ln = e["k"], e.get("start_unix_ms"), e.get("length_ms")
        if num(t):
            starts[k] = int(t)
        if num(ln):
            lengths[k] = int(ln)
    n = 0
    for p in parts:
        if p.header.part in lengths:
            p.ran_ms = lengths[p.header.part]
        if p.header.start_unix_ms == 0 and p.header.part in starts:
            p.header.start_unix_ms = starts[p.header.part]
            n += 1
    return n


def csv_file_name(name: bytes, start_unix_ms: int, fallback: str = "recording") -> str:
    """As rec_csv.cpp csv_file_name: <name>_<YYYY-MM-DD_HHMMSS>.csv, or <name>.csv without a
    clock. Only ASCII letters, digits, - and . are kept; any other character becomes _, runs of
    _ become one, _ and . at the ends are dropped, at most 48 bytes."""
    stem = bytearray()
    i = 0
    while i < len(name) and len(stem) < NAME_MAX:
        ch = name[i]
        i += 1
        if chr(ch).isascii() and (chr(ch).isalnum() or ch in b"-."):
            stem.append(ch)
            continue
        if ch >= 0xC0:
            while i < len(name) and name[i] & 0xC0 == 0x80:
                i += 1
        if stem and stem[-1] != ord("_"):
            stem.append(ord("_"))
    s = stem.decode("ascii").strip("_.")
    s = s or fallback
    if start_unix_ms > 0:
        t = _civil(start_unix_ms)
        s += f"_{t.year:04d}-{t.month:02d}-{t.day:02d}_{t.hour:02d}{t.minute:02d}{t.second:02d}"
    return s + ".csv"


# ---- command line ----------------------------------------------------------------------------


def _summary(p: Part) -> str:
    gaps, gap_ms = p.gaps()
    text = f"{p.path}: part {p.header.part}, {len(p.records)} records"
    text += ", clean" if gaps == 0 else f", {gaps} gap{'s' if gaps != 1 else ''} ({gap_ms / 1000:g} s)"
    if p.bad_records:
        text += f", {p.bad_records} bad record{'s' if p.bad_records != 1 else ''} skipped (CRC)"
    if p.partial_tail:
        text += ", a last record cut short (ignored)"
    return text + "."


def main(argv: Optional[Sequence[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Recording parts (p<k>.rec) to the controller's CSV.")
    ap.add_argument("parts", nargs="+", help="p1.rec p2.rec ... of one recording, in order")
    ap.add_argument("--delimiter", choices=("comma", "semicolon", "tab"), default="comma")
    ap.add_argument("--decimal", choices=("point", "comma"), default="point")
    ap.add_argument("--time", choices=("utc", "local", "seconds"), default=None,
                    help="default: utc when the clock was set, else seconds")
    ap.add_argument("--tz-offset-min", type=int, default=0, help="for --time local: minutes east of UTC")
    ap.add_argument("--values", choices=("mean", "all"), default="mean")
    ap.add_argument("--marks", help="marks.bin; default: the one next to the first part, if there is one")
    ap.add_argument("--no-marks", action="store_true", help="no marker column")
    ap.add_argument("--info", help="info.json; default: the one next to the first part, if there is one")
    ap.add_argument("--bom", dest="bom", action="store_true", default=True,
                    help="the UTF-8 byte order mark first (default)")
    ap.add_argument("--no-bom", dest="bom", action="store_false", help="no byte order mark")
    ap.add_argument("--from-s", type=float, default=None, help="from this many seconds after the start")
    ap.add_argument("--to-s", type=float, default=None, help="up to this many seconds after the start")
    ap.add_argument("-o", "--output", help="the CSV file; - for stdout; default: the controller's file name")
    args = ap.parse_args(argv)

    try:
        parts = [read_part(p) for p in args.parts]
    except FormatError as e:
        print(f"rec2csv: {e}", file=sys.stderr)
        return 1
    except OSError as e:
        print(f"rec2csv: {e}", file=sys.stderr)
        return 1
    info_path = args.info
    if info_path is None:
        beside = Path(args.parts[0]).resolve().parent / "info.json"
        info_path = str(beside) if beside.is_file() else None
    if info_path:
        try:
            info = json.loads(Path(info_path).read_text(encoding="utf-8"))
        except (OSError, ValueError) as e:
            print(f"rec2csv: {info_path} cannot be read ({e}); the part headers' times are used.", file=sys.stderr)
        else:
            n = apply_info_clock(parts, info)
            if n:
                print(f"{info_path}: the start time of {n} part(s) without a clock.", file=sys.stderr)
    first = parts[0].header
    for p in parts[1:]:
        h = p.header
        same = (h.rec_id, h.kind, h.step_ms, [(c.name, c.unit) for c in h.channels]) == (
            first.rec_id, first.kind, first.step_ms, [(c.name, c.unit) for c in first.channels])
        if not same:
            print(f"rec2csv: {p.path} is not a part of the same recording as {parts[0].path}.", file=sys.stderr)
            return 1
    marks: List[Marker] = []
    marks_path = args.marks
    if marks_path is None and not args.no_marks:
        beside = Path(args.parts[0]).resolve().parent / "marks.bin"  # the recording's directory
        marks_path = str(beside) if beside.is_file() else None
    if marks_path and not args.no_marks:
        try:
            marks, bad_marks = parse_marks(Path(marks_path).read_bytes())
        except OSError as e:
            print(f"rec2csv: {e}", file=sys.stderr)
            return 1
        print(f"{marks_path}: {len(marks)} marker(s)"
              + (f", {bad_marks} bad one(s) skipped (CRC)." if bad_marks else "."), file=sys.stderr)
    o = CsvOptions(
        delimiter=args.delimiter,
        decimal=args.decimal,
        time=args.time or ("utc" if first.start_unix_ms != 0 else "seconds"),
        tz_offset_min=args.tz_offset_min,
        values=args.values,
        markers=not args.no_marks,
        bom=args.bom,
    )
    from_ms = 0 if args.from_s is None else int(round(args.from_s * 1000))
    to_ms = None if args.to_s is None else int(round(args.to_s * 1000))
    try:
        data = export(parts, marks, o, from_ms, to_ms)
    except ValueError as e:
        print(f"rec2csv: {e}", file=sys.stderr)
        return 1
    for p in parts:
        print(_summary(p), file=sys.stderr)
    out = args.output or csv_file_name(first.name, first.start_unix_ms)
    if out == "-":
        sys.stdout.buffer.write(data)
    else:
        Path(out).write_bytes(data)
        print(f"Wrote {out}.", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
