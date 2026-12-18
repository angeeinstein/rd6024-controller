#!/usr/bin/env python3
"""Check the charge profiles in profiles/ and generate src/core/profiles_builtin.inc.

Every file profiles/<id>.json is one charge profile (format: docs/spec/charging.md). This
script checks each one (known fields only, types, ranges, the rules between fields, at least one
source, ids unique and equal to the file name) and writes the C++ code that fills an
rdc::Profile per file, sorted by id. The output is deterministic and committed to git, so the
firmware build does not need Python for it; --check tells when it is out of date.

The same rules are in src/core/charge_profile.cpp (validate_profile), which the firmware uses
for profiles edited at run time. Change both together.

Usage (from the repository root):
    python tools/gen_profiles.py            check, then write src/core/profiles_builtin.inc
    python tools/gen_profiles.py --check    write nothing; exit 1 if a profile is invalid or
                                            the generated file is out of date

Python 3.9+, standard library only.
"""

import argparse
import json
import math
import re
import sys
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple

FORMAT = 1
MAX_OCV_POINTS = 16
MAX_STAGES = 8
MAX_SOURCES = 8
ID_RE = re.compile(r"^[a-z0-9][a-z0-9-]{1,30}$")
WEEK_S = 604800
DAY_S = 86400

FAMILIES = {
    "lithium": "lithium",
    "sodium": "sodium",
    "lead-acid": "lead_acid",
    "nickel": "nickel",
    "capacitor": "capacitor",
    "custom": "custom",
}
METHODS = ("cccv", "lead", "nickel", "stages")
STAGE_KINDS = ("cc", "cv", "cccv")

# ------------------------------------------------------------------------------------------
# Schema: (key, kind, required, default, lo, hi, lo_open, unit)
#   kind: "num", "bool", "str", or a nested schema name ("obj:<name>")
#   required False + default None = optional (null or absent = not set)
# ------------------------------------------------------------------------------------------
Field = Tuple[str, str, bool, Any, Optional[float], Optional[float], bool, str]

SCHEMA: Dict[str, List[Field]] = {
    "cell": [
        ("nominal_v", "num", True, None, 0, 5, True, "V"),
        ("floor_v", "num", True, None, 0, 5, False, "V"),
        ("full_v", "num", True, None, 0, 5, True, "V"),
        ("abort_v", "num", True, None, 0, 5, True, "V"),
    ],
    "current": [
        ("charge_c", "num", True, None, 0, 200, True, "C"),
        ("max_c", "num", True, None, 0, 200, True, "C"),
        ("max_a", "num", False, None, 0, 1000, True, "A"),
    ],
    "limits": [
        ("temp_min_c", "num", True, None, -40, 60, False, "°C"),
        ("temp_max_c", "num", True, None, 0, 100, False, "°C"),
        ("temp_rise_abort_c_per_min", "num", False, None, 0, 20, True, "°C/min"),
        ("max_time_s", "num", True, None, 60, WEEK_S, False, "s"),
        ("timer_factor", "num", False, None, 0, 10, True, ""),
        ("max_ah_factor", "num", True, None, 1, 3, False, ""),
        ("coulomb_eff", "num", False, 1.0, 0.5, 1, True, ""),
    ],
    "cccv": [
        ("v_cell", "num", True, None, 0, 5, True, "V"),
        ("term_c", "num", True, None, 0, 10, True, "C"),
        ("precharge", "obj:precharge", False, None, None, None, False, ""),
        ("storage_v", "num", False, None, 0, 5, True, "V"),
    ],
    "precharge": [
        ("below_v", "num", True, None, 0, 5, True, "V"),
        ("c", "num", True, None, 0, 10, True, "C"),
        ("max_s", "num", True, None, 60, DAY_S, False, "s"),
    ],
    "lead": [
        ("absorption_v", "num", True, None, 0, 5, True, "V"),
        ("absorption_end_c", "num", True, None, 0, 1, True, "C"),
        ("absorption_max_s", "num", True, None, 60, WEEK_S, False, "s"),
        ("float_v", "num", True, None, 0, 5, True, "V"),
        ("float_c", "num", True, None, 0, 10, True, "C"),
        ("tc_v_per_c", "num", True, None, -0.01, 0, False, "V/°C"),
        ("tc_ref_c", "num", False, 25.0, -20, 50, False, "°C"),
        ("tc_min_c", "num", False, 0.0, -40, 60, False, "°C"),
        ("tc_max_c", "num", False, 40.0, -40, 80, False, "°C"),
        ("equalize_allowed", "bool", False, False, None, None, False, ""),
        ("equalize", "obj:equalize", False, None, None, None, False, ""),
    ],
    "equalize": [
        ("v_cell", "num", True, None, 0, 5, True, "V"),
        ("c", "num", True, None, 0, 1, True, "C"),
        ("max_s", "num", True, None, 60, DAY_S, False, "s"),
    ],
    "nickel": [
        ("v_cap", "num", True, None, 0, 5, True, "V"),
        ("minus_dv_v", "num", False, None, 0, 0.05, True, "V"),
        ("holdoff_s", "num", False, 300.0, 0, 3600, False, "s"),
        ("plateau_v", "num", False, None, 0, 0.02, False, "V"),
        ("plateau_s", "num", False, 600.0, 60, 3600, False, "s"),  # the charger keeps 64 minutes
        ("dtdt_c_per_min", "num", False, None, 0, 10, True, "°C/min"),
        ("top_off", "obj:top_off", False, None, None, None, False, ""),
        ("trickle_c", "num", False, None, 0, 0.1, True, "C"),
        ("probe_required_above_c", "num", False, 0.1, 0, 0.1, True, "C"),  # above C/10: probe, always
    ],
    "top_off": [
        ("c", "num", True, None, 0, 1, True, "C"),
        ("time_s", "num", True, None, 60, DAY_S, False, "s"),
    ],
    "stage": [
        ("name", "str", False, "", None, 23, False, ""),
        ("kind", "str", True, None, None, None, False, ""),
        ("v_cell", "num", True, None, 0, 5, True, "V"),
        ("c", "num", False, None, 0, 200, True, "C"),
        ("a", "num", False, None, 0, 1000, True, "A"),
        ("end_below_c", "num", False, None, 0, 10, True, "C"),
        ("end_time_s", "num", False, None, 1, WEEK_S, False, "s"),
        ("end_v", "num", False, None, 0, 5, True, "V"),
    ],
}

TOP_KEYS = ("format", "id", "name", "family", "chemistry", "method", "notes", "sources", "cell", "current", "limits", "ocv")


def field_paths() -> List[str]:
    """Every field path of the format, for the documentation check."""
    paths = list(TOP_KEYS)
    for sec in ("cell", "current", "limits"):
        paths += [f"{sec}.{f[0]}" for f in SCHEMA[sec]]
    paths += [f"cccv.{f[0]}" for f in SCHEMA["cccv"]]
    paths += [f"cccv.precharge.{f[0]}" for f in SCHEMA["precharge"]]
    paths += [f"lead.{f[0]}" for f in SCHEMA["lead"]]
    paths += [f"lead.equalize.{f[0]}" for f in SCHEMA["equalize"]]
    paths += [f"nickel.{f[0]}" for f in SCHEMA["nickel"]]
    paths += [f"nickel.top_off.{f[0]}" for f in SCHEMA["top_off"]]
    paths += [f"stages[].{f[0]}" for f in SCHEMA["stage"]]
    return paths


class ProfileError(Exception):
    """One or more problems in a profile file."""

    def __init__(self, problems: List[str]):
        super().__init__("\n".join(problems))
        self.problems = problems


def is_num(v: Any) -> bool:
    return isinstance(v, (int, float)) and not isinstance(v, bool) and math.isfinite(float(v))


def fmt(v: float) -> str:
    """A number for messages: 4.2, 14400, 0.05."""
    v = float(v)
    return str(int(v)) if v == int(v) and abs(v) < 1e15 else repr(v)


def read_section(obj: Any, schema_name: str, path: str, problems: List[str]) -> Optional[Dict[str, Any]]:
    """Checks one object against its schema; returns the values with defaults filled in."""
    if not isinstance(obj, dict):
        problems.append(f"{path} must be an object.")
        return None
    fields = SCHEMA[schema_name]
    known = {f[0] for f in fields}
    for k in obj:
        if k not in known:
            problems.append(f"{path}.{k} is not a known field (a typo?). Known: {', '.join(sorted(known))}.")
    out: Dict[str, Any] = {}
    for key, kind, required, default, lo, hi, lo_open, unit in fields:
        p = f"{path}.{key}"
        v = obj.get(key)
        if v is None:
            if required:
                problems.append(f"{p} is missing.")
            out[key] = default
            continue
        if kind == "num":
            if not is_num(v):
                problems.append(f"{p} must be a number.")
                out[key] = default
                continue
            v = float(v)
            ok = (v > lo if lo_open else v >= lo) and v <= hi
            if not ok:
                u = f" {unit}" if unit else ""
                lo_word = "above" if lo_open else "from"
                mid = "and at most" if lo_open else "to"
                problems.append(f"{p} is {fmt(v)}{u}; it must be {lo_word} {fmt(lo)}{u} {mid} {fmt(hi)}{u}.")
            out[key] = v
        elif kind == "bool":
            if not isinstance(v, bool):
                problems.append(f"{p} must be true or false.")
                v = default
            out[key] = v
        elif kind == "str":
            if not isinstance(v, str):
                problems.append(f"{p} must be text.")
                v = default
            elif hi is not None and len(v.encode("utf-8")) > hi:
                problems.append(f"{p} is longer than {int(hi)} bytes.")
            out[key] = v
        else:
            out[key] = read_section(v, kind[4:], p, problems)
    return out


def less(problems: List[str], fa: str, a: Optional[float], fb: str, b: Optional[float], unit: str, or_equal: bool = False) -> None:
    if a is None or b is None:
        return
    if (a <= b) if or_equal else (a < b):
        return
    u = f" {unit}" if unit else ""
    problems.append(f"{fa} ({fmt(a)}{u}) must be {'at most' if or_equal else 'below'} {fb} ({fmt(b)}{u}).")


def validate(data: Any, stem: Optional[str] = None) -> Dict[str, Any]:
    """Checks one profile (the parsed JSON). Returns it with defaults filled in, or raises
    ProfileError with every problem found."""
    problems: List[str] = []
    if not isinstance(data, dict):
        raise ProfileError(["The file must contain one JSON object."])
    method = data.get("method")
    allowed = set(TOP_KEYS) | set(METHODS)
    for k in data:
        if k not in allowed:
            problems.append(f"{k} is not a known field (a typo?).")
    for m in METHODS:
        if m != method and data.get(m) is not None:
            problems.append(f"{m} is set, but the method is {method!r}; remove it (only the method's own section is used).")

    if data.get("format") != FORMAT:
        problems.append(f"format must be {FORMAT}.")
    pid = data.get("id")
    if not isinstance(pid, str) or not ID_RE.match(pid):
        problems.append("id must be 2 to 31 characters of a-z, 0-9 and '-', not starting with '-'.")
    elif stem is not None and pid != stem:
        problems.append(f"id {pid!r} must be the file name ({stem}.json).")
    name = data.get("name")
    if not isinstance(name, str) or not name:
        problems.append("name is missing.")
    elif len(name.encode("utf-8")) > 63:
        problems.append("name is longer than 63 bytes.")
    family = data.get("family")
    if family not in FAMILIES:
        problems.append(f"family must be one of {', '.join(FAMILIES)}.")
    chem = data.get("chemistry")
    if not isinstance(chem, str) or not chem:
        problems.append("chemistry is missing.")
    elif len(chem.encode("utf-8")) > 23:
        problems.append("chemistry is longer than 23 bytes.")
    if method not in METHODS:
        problems.append(f"method must be one of {', '.join(METHODS)}.")
    notes = data.get("notes", "")
    if not isinstance(notes, str):
        problems.append("notes must be text.")
    sources = data.get("sources")
    if not isinstance(sources, list) or not (1 <= len(sources) <= MAX_SOURCES):
        problems.append(f"sources must list 1 to {MAX_SOURCES} sources (datasheet or maker's guide).")
    elif not all(isinstance(s, str) and s.strip() for s in sources):
        problems.append("every entry of sources must be non-empty text.")

    out: Dict[str, Any] = {k: data.get(k) for k in ("format", "id", "name", "family", "chemistry", "method", "sources")}
    out["notes"] = notes if isinstance(notes, str) else ""
    for sec in ("cell", "current", "limits"):
        out[sec] = read_section(data.get(sec), sec, sec, problems) if sec in data else None
        if out[sec] is None and sec not in data:
            problems.append(f"{sec} is missing.")

    # OCV table
    ocv = data.get("ocv")
    pts: List[Tuple[float, float]] = []
    if not isinstance(ocv, list) or not (2 <= len(ocv) <= MAX_OCV_POINTS):
        problems.append(f"ocv must be a list of 2 to {MAX_OCV_POINTS} [state of charge, volts per cell] pairs.")
    else:
        for k, p in enumerate(ocv):
            if not (isinstance(p, list) and len(p) == 2 and is_num(p[0]) and is_num(p[1])):
                problems.append(f"ocv[{k}] must be a pair of numbers [state of charge, volts per cell].")
                continue
            pts.append((float(p[0]), float(p[1])))
        if len(pts) == len(ocv):
            if pts[0][0] != 0.0 or pts[-1][0] != 1.0:
                problems.append("ocv must start at state of charge 0 and end at 1.")
            full = (out.get("cell") or {}).get("full_v")
            for k, (soc, v) in enumerate(pts):
                if v < 0 or (full is not None and v > full + 1e-4):
                    problems.append(f"ocv[{k}] voltage {fmt(v)} V must be from 0 to cell.full_v ({fmt(full) if full is not None else '?'} V).")
                if k > 0 and not soc > pts[k - 1][0]:
                    problems.append(f"ocv[{k}] state of charge must be above the one before.")
                if k > 0 and v < pts[k - 1][1]:
                    problems.append(f"ocv[{k}] voltage must not be below the one before.")
    out["ocv"] = pts

    # The method's section
    if method in ("cccv", "lead", "nickel"):
        if data.get(method) is None:
            problems.append(f"{method} is missing (the section of the method).")
            out[method] = None
        else:
            out[method] = read_section(data[method], method, method, problems)
    elif method == "stages":
        st = data.get("stages")
        if not isinstance(st, list) or not (1 <= len(st) <= MAX_STAGES):
            problems.append(f"stages must be a list of 1 to {MAX_STAGES} stages.")
            out["stages"] = None
        else:
            out["stages"] = [read_section(s, "stage", f"stages[{k}]", problems) for k, s in enumerate(st)]

    if not problems:
        cross_rules(out, problems)
    if problems:
        raise ProfileError(problems)
    return out


def cross_rules(p: Dict[str, Any], problems: List[str]) -> None:
    """The rules between fields; the same as validate_profile() in charge_profile.cpp."""
    cell, cur, lim = p["cell"], p["current"], p["limits"]
    less(problems, "cell.floor_v", cell["floor_v"], "cell.nominal_v", cell["nominal_v"], "V", True)
    less(problems, "cell.floor_v", cell["floor_v"], "cell.full_v", cell["full_v"], "V")
    less(problems, "cell.nominal_v", cell["nominal_v"], "cell.full_v", cell["full_v"], "V", True)
    less(problems, "cell.full_v", cell["full_v"], "cell.abort_v", cell["abort_v"], "V")
    less(problems, "current.charge_c", cur["charge_c"], "current.max_c", cur["max_c"], "C", True)
    less(problems, "limits.temp_min_c", lim["temp_min_c"], "limits.temp_max_c", lim["temp_max_c"], "°C")
    m = p["method"]
    if m == "cccv":
        s = p["cccv"]
        less(problems, "cell.nominal_v", cell["nominal_v"], "cccv.v_cell", s["v_cell"], "V", True)
        less(problems, "cccv.v_cell", s["v_cell"], "cell.abort_v", cell["abort_v"], "V")
        less(problems, "cccv.term_c", s["term_c"], "current.charge_c", cur["charge_c"], "C")
        q = s["precharge"]
        if q:
            less(problems, "cell.floor_v", cell["floor_v"], "cccv.precharge.below_v", q["below_v"], "V")
            less(problems, "cccv.precharge.below_v", q["below_v"], "cccv.v_cell", s["v_cell"], "V")
            less(problems, "cccv.precharge.c", q["c"], "current.charge_c", cur["charge_c"], "C", True)
        if s["storage_v"] is not None:
            less(problems, "cell.floor_v", cell["floor_v"], "cccv.storage_v", s["storage_v"], "V")
            less(problems, "cccv.storage_v", s["storage_v"], "cccv.v_cell", s["v_cell"], "V")
    elif m == "lead":
        s = p["lead"]
        less(problems, "lead.absorption_end_c", s["absorption_end_c"], "current.charge_c", cur["charge_c"], "C")
        less(problems, "cell.nominal_v", cell["nominal_v"], "lead.float_v", s["float_v"], "V")
        less(problems, "lead.float_v", s["float_v"], "lead.absorption_v", s["absorption_v"], "V")
        less(problems, "lead.float_c", s["float_c"], "current.max_c", cur["max_c"], "C", True)
        less(problems, "lead.tc_min_c", s["tc_min_c"], "lead.tc_max_c", s["tc_max_c"], "°C")
        cold = abs(s["tc_v_per_c"]) * max(0.0, s["tc_ref_c"] - s["tc_min_c"])
        less(problems, "lead.absorption_v at lead.tc_min_c", s["absorption_v"] + cold, "cell.abort_v", cell["abort_v"], "V")
        e = s["equalize"]
        if e:
            if not s["equalize_allowed"]:
                problems.append("lead.equalize is set, but lead.equalize_allowed is false; equalize only batteries whose maker allows it (flooded).")
            less(problems, "lead.absorption_v", s["absorption_v"], "lead.equalize.v_cell", e["v_cell"], "V")
            less(problems, "lead.equalize.v_cell at lead.tc_min_c", e["v_cell"] + cold, "cell.abort_v", cell["abort_v"], "V")
            less(problems, "lead.equalize.c", e["c"], "current.charge_c", cur["charge_c"], "C", True)
    elif m == "nickel":
        s = p["nickel"]
        less(problems, "cell.full_v", cell["full_v"], "nickel.v_cap", s["v_cap"], "V", True)
        less(problems, "nickel.v_cap", s["v_cap"], "cell.abort_v", cell["abort_v"], "V")
        if s["top_off"]:
            less(problems, "nickel.top_off.c", s["top_off"]["c"], "current.charge_c", cur["charge_c"], "C", True)
        if cur["max_c"] > s["probe_required_above_c"] and s["minus_dv_v"] is None and s["plateau_v"] is None and s["dtdt_c_per_min"] is None:
            problems.append("A fast nickel charge (current.max_c above nickel.probe_required_above_c) needs an end of charge: set nickel.minus_dv_v, nickel.plateau_v or nickel.dtdt_c_per_min.")
    elif m == "stages":
        for k, st in enumerate(p["stages"]):
            f = f"stages[{k}]"
            if st["kind"] not in STAGE_KINDS:
                problems.append(f"{f}.kind must be one of {', '.join(STAGE_KINDS)}.")
            less(problems, f"{f}.v_cell", st["v_cell"], "cell.abort_v", cell["abort_v"], "V")
            if (st["c"] is None) == (st["a"] is None):
                problems.append(f"{f} needs exactly one current: c (C-rate) or a (amperes).")
            if st["c"] is not None:
                less(problems, f"{f}.c", st["c"], "current.max_c", cur["max_c"], "C", True)
            if st["end_below_c"] is None and st["end_time_s"] is None and st["end_v"] is None:
                problems.append(f"{f} has no end condition; set end_below_c, end_time_s or end_v.")
            if st["kind"] == "cc" and st["end_v"] is None and st["end_time_s"] is None:
                problems.append(f"{f} is a cc stage; it needs end_v or end_time_s, because its current does not fall.")
            if st["end_v"] is not None:
                less(problems, f"{f}.end_v", st["end_v"], f"{f}.v_cell", st["v_cell"], "V", True)


# ------------------------------------------------------------------------------------------
# C++ generation
# ------------------------------------------------------------------------------------------

def c_float(v: float) -> str:
    s = repr(float(v))
    if "e" not in s and "." not in s:
        s += ".0"
    return s + "f"


def c_str(s: str) -> str:
    out = ['"']
    for ch in s:
        o = ord(ch)
        if ch == "\\":
            out.append("\\\\")
        elif ch == '"':
            out.append('\\"')
        elif ch == "\n":
            out.append("\\n")
        elif o < 0x20 or o == 0x7F:
            out.append(f"\\{o:03o}")
        elif ch == "?":
            out.append("\\?")  # no trigraphs
        else:
            out.append(ch)  # UTF-8 text stays as it is
    out.append('"')
    return "".join(out)


def c_opt(v: Optional[float]) -> str:
    return "std::nullopt" if v is None else c_float(v)


def c_ident(pid: str) -> str:
    return "fill_" + pid.replace("-", "_")


def gen_fill(p: Dict[str, Any]) -> List[str]:
    L: List[str] = []
    a = L.append
    a(f"void {c_ident(p['id'])}(Profile& p) {{")
    a(f"  copy_text(p.id, sizeof p.id, {c_str(p['id'])});")
    a(f"  copy_text(p.name, sizeof p.name, {c_str(p['name'])});")
    a(f"  p.family = ChemFamily::{FAMILIES[p['family']]};")
    a(f"  copy_text(p.chemistry, sizeof p.chemistry, {c_str(p['chemistry'])});")
    a(f"  p.method = ChargeMethod::{p['method']};")
    a(f"  p.notes = {c_str(p['notes'])};")
    for k, s in enumerate(p["sources"]):
        a(f"  p.sources[{k}] = {c_str(s)};")
    a(f"  p.source_count = {len(p['sources'])};")
    c = p["cell"]
    for k in ("nominal_v", "floor_v", "full_v", "abort_v"):
        a(f"  p.cell.{k} = {c_float(c[k])};")
    cur = p["current"]
    a(f"  p.current.charge_c = {c_float(cur['charge_c'])};")
    a(f"  p.current.max_c = {c_float(cur['max_c'])};")
    a(f"  p.current.max_a = {c_opt(cur['max_a'])};")
    lim = p["limits"]
    a(f"  p.limits.temp_min_c = {c_float(lim['temp_min_c'])};")
    a(f"  p.limits.temp_max_c = {c_float(lim['temp_max_c'])};")
    a(f"  p.limits.temp_rise_abort_c_per_min = {c_opt(lim['temp_rise_abort_c_per_min'])};")
    a(f"  p.limits.max_time_s = {c_float(lim['max_time_s'])};")
    a(f"  p.limits.timer_factor = {c_opt(lim['timer_factor'])};")
    a(f"  p.limits.max_ah_factor = {c_float(lim['max_ah_factor'])};")
    a(f"  p.limits.coulomb_eff = {c_float(lim['coulomb_eff'])};")
    for k, (soc, v) in enumerate(p["ocv"]):
        a(f"  p.ocv.points[{k}] = OcvPoint{{{c_float(soc)}, {c_float(v)}}};")
    a(f"  p.ocv.count = {len(p['ocv'])};")
    m = p["method"]
    if m == "cccv":
        s = p["cccv"]
        a(f"  p.cccv.v_cell = {c_float(s['v_cell'])};")
        a(f"  p.cccv.term_c = {c_float(s['term_c'])};")
        q = s["precharge"]
        if q:
            a(f"  p.cccv.precharge = Precharge{{{c_float(q['below_v'])}, {c_float(q['c'])}, {c_float(q['max_s'])}}};")
        else:
            a("  p.cccv.precharge = std::nullopt;")
        a(f"  p.cccv.storage_v = {c_opt(s['storage_v'])};")
    elif m == "lead":
        s = p["lead"]
        for k in ("absorption_v", "absorption_end_c", "absorption_max_s", "float_v", "float_c", "tc_v_per_c", "tc_ref_c", "tc_min_c", "tc_max_c"):
            a(f"  p.lead.{k} = {c_float(s[k])};")
        a(f"  p.lead.equalize_allowed = {'true' if s['equalize_allowed'] else 'false'};")
        e = s["equalize"]
        if e:
            a(f"  p.lead.equalize = Equalize{{{c_float(e['v_cell'])}, {c_float(e['c'])}, {c_float(e['max_s'])}}};")
        else:
            a("  p.lead.equalize = std::nullopt;")
    elif m == "nickel":
        s = p["nickel"]
        a(f"  p.nickel.v_cap = {c_float(s['v_cap'])};")
        a(f"  p.nickel.minus_dv_v = {c_opt(s['minus_dv_v'])};")
        a(f"  p.nickel.holdoff_s = {c_float(s['holdoff_s'])};")
        a(f"  p.nickel.plateau_v = {c_opt(s['plateau_v'])};")
        a(f"  p.nickel.plateau_s = {c_float(s['plateau_s'])};")
        a(f"  p.nickel.dtdt_c_per_min = {c_opt(s['dtdt_c_per_min'])};")
        t = s["top_off"]
        if t:
            a(f"  p.nickel.top_off = TopOff{{{c_float(t['c'])}, {c_float(t['time_s'])}}};")
        else:
            a("  p.nickel.top_off = std::nullopt;")
        a(f"  p.nickel.trickle_c = {c_opt(s['trickle_c'])};")
        a(f"  p.nickel.probe_required_above_c = {c_float(s['probe_required_above_c'])};")
    elif m == "stages":
        for k, st in enumerate(p["stages"]):
            b = f"p.stages.list[{k}]"
            a(f"  copy_text({b}.name, sizeof {b}.name, {c_str(st['name'])});")
            a(f"  {b}.kind = StageKind::{st['kind']};")
            a(f"  {b}.v_cell = {c_float(st['v_cell'])};")
            for key in ("c", "a", "end_below_c", "end_time_s", "end_v"):
                a(f"  {b}.{key} = {c_opt(st[key])};")
        a(f"  p.stages.count = {len(p['stages'])};")
    a("}")
    return L


def generate(profiles: Sequence[Dict[str, Any]]) -> str:
    """The text of profiles_builtin.inc for checked profiles (any order; sorted by id)."""
    ps = sorted(profiles, key=lambda p: p["id"])
    L = [
        "// Generated by tools/gen_profiles.py from profiles/*.json. Do not edit: change the JSON",
        "// files and run `python tools/gen_profiles.py`. Included by charge_profile.cpp inside",
        "// namespace rdc::builtin.",
        "// clang-format off",
        "",
        f"constexpr size_t kCount = {len(ps)};",
        "",
        "const char* const kIds[kCount] = {",
    ]
    L += [f"    {c_str(p['id'])}," for p in ps]
    L += ["};", "", "const char* const kNames[kCount] = {"]
    L += [f"    {c_str(p['name'])}," for p in ps]
    L += ["};", ""]
    for p in ps:
        L += gen_fill(p)
        L.append("")
    L.append("void (*const kFill[kCount])(Profile&) = {")
    L += [f"    {c_ident(p['id'])}," for p in ps]
    L += ["};", ""]
    return "\n".join(L)


def load_dir(profiles_dir: Path) -> Tuple[List[Dict[str, Any]], List[str]]:
    """Reads and checks every *.json file. Returns (profiles, problems as 'file: text')."""
    profiles: List[Dict[str, Any]] = []
    problems: List[str] = []
    files = sorted(profiles_dir.glob("*.json"))
    if not files:
        problems.append(f"{profiles_dir}: no profile files (*.json).")
    seen: Dict[str, str] = {}
    for f in files:
        try:
            data = json.loads(f.read_text(encoding="utf-8"))
        except (OSError, UnicodeDecodeError, json.JSONDecodeError) as e:
            problems.append(f"{f.name}: not valid JSON ({e}).")
            continue
        try:
            p = validate(data, f.stem)
        except ProfileError as e:
            problems += [f"{f.name}: {t}" for t in e.problems]
            continue
        if p["id"] in seen:
            problems.append(f"{f.name}: id {p['id']!r} is already used by {seen[p['id']]}.")
            continue
        seen[p["id"]] = f.name
        profiles.append(p)
    return profiles, problems


def main(argv: Optional[Sequence[str]] = None, root: Optional[Path] = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--check", action="store_true", help="write nothing; exit 1 if a profile is invalid or the generated file is out of date")
    args = ap.parse_args(argv)
    root = root or Path(__file__).resolve().parent.parent
    profiles_dir = root / "profiles"
    out = root / "src" / "core" / "profiles_builtin.inc"

    profiles, problems = load_dir(profiles_dir)
    if problems:
        for p in problems:
            print(f"gen_profiles: {p}", file=sys.stderr)
        print(f"gen_profiles: {len(problems)} problem(s); nothing written.", file=sys.stderr)
        return 1
    text = generate(profiles)
    current = out.read_text(encoding="utf-8") if out.exists() else None
    if args.check:
        if current != text:
            print(f"gen_profiles: {out.relative_to(root)} is out of date; run: python tools/gen_profiles.py", file=sys.stderr)
            return 1
        print(f"gen_profiles: {len(profiles)} profiles valid, {out.relative_to(root)} up to date.")
        return 0
    if current != text:
        # LF on every system (Path.write_text has no newline argument before Python 3.10).
        with open(out, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(text)
        print(f"gen_profiles: wrote {out.relative_to(root)} ({len(profiles)} profiles).")
    else:
        print(f"gen_profiles: {len(profiles)} profiles valid, {out.relative_to(root)} unchanged.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
