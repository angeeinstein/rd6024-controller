/* The mock's automation (docs/spec/api.md "Automation", docs/spec/automation.md): reading and
   checking programs with the controller's sentences, the builders, a program runner (steps,
   nested repeats, ramps in register steps about 4 times a second, wait_until, measure rows,
   stop_if and abort_if with their "for" times, the maximum duration, "end": "off" and "hold"),
   constant power on the simulated load, and the auto-off watcher of manual mode. Time is "run
   time": the device advances it faster than real time (autoSpeed), in steps of 0.2 s.

   A stand-in for the firmware for the UI and its tests, not a copy of src/core: it follows the
   same rules and words closely enough for the screen to be built and tried against it. */
import type { AutoEnd, AutoOff, AutoOffConfig, Condition, Program, ProgramInfo, Quantity, Run, RunCheck, RunOutcome, Step, StepKind } from '../src/api/types';
import type { EventLevel } from '../src/api/types';

export const SAMPLE_S = 0.2; // the mock's tick; the firmware reads 8 to 9 times a second
const WRITE_S = 0.5; // constant power
const WRITE_PROGRAM_S = SAMPLE_S; // a program, on a supply that answers fast: every reading
const V_STEP = 0.01;
const I_STEP = 0.01;
const I_FLOOR = 0.15;
const MAX_STEPS = 256;
const MAX_ROWS = 256;
const MAX_PROGRAM_S = 2_595_600;
const MAX_STEP_S = 30 * 86400;

/** "12.5", "12", "0.25": a number as the firmware's TextBuf::n writes it. */
export const num = (v: number) => String(Number(v.toPrecision(6)));
const fix = (v: number, d: number) => v.toFixed(d);

/** TextBuf::dur_ms: below 10 s with tenths ("0.5 s") */
export function dur(s: number): string {
  const tenths = Math.round(Math.max(0, s) * 10);
  if (tenths < 100 && tenths % 10 !== 0) return `${Math.floor(tenths / 10)}.${tenths % 10} s`;
  const sec = Math.round(Math.max(0, s));
  if (sec < 120) return `${sec} s`;
  const min = Math.round(sec / 60);
  if (min < 120) return `${min} min`;
  return `${Math.floor(min / 60)} h ${String(min % 60).padStart(2, '0')} min`;
}

export interface Caps {
  vMax: number;
  iMax: number;
  /** the power cap: the limit or the input budget, whichever is lower */
  pAvailable: number;
}

/** confirmed_mode (automation.h): the CV/CC flag only when the measurement backs it, the current
    (CC) or the voltage (CV) within 10 % of its setpoint, at least 0.02 A / 0.05 V, at most half the
    setpoint; otherwise null. The RD6024 reports CC at 0 V with nothing connected. */
export function confirmedMode(flag: 'CV' | 'CC', v: number | null, i: number | null, vSet: number, iSet: number): 'CV' | 'CC' | null {
  const cc = flag === 'CC';
  const got = cc ? i : v;
  const set = cc ? iSet : vSet;
  if (got === null || !Number.isFinite(set)) return null;
  const slack = Math.min(Math.max(set * 0.1, cc ? 0.02 : 0.05), set * 0.5);
  return got < set - slack ? null : flag;
}

/** What the engines read each tick; null = not measured. */
export interface AutoMeas {
  v: number | null;
  i: number | null;
  mode: 'CV' | 'CC' | 'OFF' | null;
  on: boolean | null;
  temp: number | null;
  tempInt: number | null;
}

export interface Setpoints {
  v: number;
  i: number;
  on: boolean;
}

export interface AutoEvent {
  level: EventLevel;
  name: string;
  text: string;
}

const isNum = (v: unknown): v is number => typeof v === 'number' && Number.isFinite(v);
const grid = (x: number, step: number) => Math.round(x / step) * step;
const r2 = (v: number) => Math.round(v * 100) / 100;

// ------------------------------------------------------------------ reading and checking

const QUANTITIES: Quantity[] = ['v', 'i', 'p', 'temp', 'temp_int', 'ah', 'wh', 'mode'];
const QWORDS: Record<Quantity, string> = {
  v: 'the voltage',
  i: 'the current',
  p: 'the power',
  temp: 'the probe temperature',
  temp_int: "the supply's internal temperature",
  ah: 'the charge counted',
  wh: 'the energy counted',
  mode: "the supply's mode",
};
const QUNIT: Record<Quantity, string> = { v: ' V', i: ' A', p: ' W', temp: ' °C', temp_int: ' °C', ah: ' Ah', wh: ' Wh', mode: '' };

export function describeCondition(c: Condition): string {
  let t = c.what === 'mode' ? (c.is === 'cc' ? 'the supply in constant current (CC)' : 'the supply in constant voltage (CV)') : `${QWORDS[c.what]} ${isNum(c.above) ? 'above' : 'below'} ${num((isNum(c.above) ? c.above : c.below) ?? 0)}${QUNIT[c.what]}`;
  if (isNum(c.for_s) && c.for_s > 0) t += ` for ${dur(c.for_s)}`;
  return t;
}

/** A flat step, as the firmware stores it: a repeat is followed by its block, `body` steps long. */
interface Flat {
  kind: StepKind;
  s: Record<string, unknown>;
  body: number;
}

interface Reader {
  problems: string[];
}

const typeName = (v: unknown) => (v === null ? 'null' : Array.isArray(v) ? 'a list' : typeof v === 'object' ? 'an object' : typeof v === 'string' ? 'text' : typeof v === 'number' ? 'a number' : typeof v === 'boolean' ? 'true or false' : 'unknown');

function only(r: Reader, obj: Record<string, unknown>, path: string, keys: string[]): void {
  for (const k of Object.keys(obj)) if (!keys.includes(k)) r.problems.push(`${path}: the field "${k}" is not known (a typo?).`);
}

function number(r: Reader, obj: Record<string, unknown>, key: string, path: string, required: boolean): number | null {
  const v = obj[key];
  if (v === undefined || v === null) {
    if (required) r.problems.push(`${path}.${key}: missing.`);
    return null;
  }
  if (typeof v !== 'number' || !Number.isFinite(v)) {
    r.problems.push(`${path}.${key}: must be a number, not ${typeName(v)}.`);
    return null;
  }
  return v;
}

function isObj(v: unknown): v is Record<string, unknown> {
  return typeof v === 'object' && v !== null && !Array.isArray(v);
}

function readCondition(r: Reader, raw: unknown, path: string, stepFields: boolean): Condition | null {
  if (!isObj(raw)) {
    r.problems.push(`${path}: must be an object, not ${typeName(raw)}.`);
    return null;
  }
  only(r, raw, path, stepFields ? ['what', 'above', 'below', 'is', 'for_s', 'timeout_s', 'on_timeout'] : ['what', 'above', 'below', 'is', 'for_s']);
  const what = raw.what;
  if (typeof what !== 'string' || !QUANTITIES.includes(what as Quantity)) {
    r.problems.push(`${path}.what: must be one of v, i, p, temp, temp_int, ah, wh, mode.`);
    return null;
  }
  const c: Condition = { what: what as Quantity };
  const has = (k: string) => raw[k] !== undefined && raw[k] !== null;
  if (what === 'mode') {
    if (has('above') || has('below')) r.problems.push(`${path}: a mode condition takes "is", not above or below.`);
    if (raw.is !== 'cc' && raw.is !== 'cv') {
      r.problems.push(`${path}: "is" must be "cc" or "cv".`);
      return null;
    }
    c.is = raw.is;
  } else {
    if (has('is')) r.problems.push(`${path}: "is" is only for a mode condition.`);
    if (has('above') === has('below')) {
      r.problems.push(`${path}: give either above or below.`);
      return null;
    }
    const k = has('above') ? 'above' : 'below';
    const v = number(r, raw, k, path, true);
    if (v === null) return null;
    c[k] = v;
  }
  c.for_s = number(r, raw, 'for_s', path, false) ?? 0;
  return c;
}

function readConditions(r: Reader, raw: unknown, path: string): Condition[] {
  if (raw === undefined || raw === null) return [];
  if (!Array.isArray(raw)) {
    r.problems.push(`${path}: must be a list, not ${typeName(raw)}.`);
    return [];
  }
  const out: Condition[] = [];
  raw.forEach((c, k) => {
    if (k >= 8) {
      if (k === 8) r.problems.push(`${path}: at most 8 conditions.`);
      return;
    }
    const x = readCondition(r, c, `${path}[${k}]`, false);
    if (x) out.push(x);
  });
  return out;
}

/** Reads the steps into the filled-in program and the flat list. */
function readSteps(r: Reader, raw: unknown, path: string, depth: number, flat: Flat[]): Step[] {
  if (raw === undefined || raw === null) {
    r.problems.push(`${path}: missing.`);
    return [];
  }
  if (!Array.isArray(raw)) {
    r.problems.push(`${path}: must be a list, not ${typeName(raw)}.`);
    return [];
  }
  const out: Step[] = [];
  raw.forEach((e, k) => {
    const p = `${path}[${k}]`;
    if (!isObj(e)) {
      r.problems.push(`${p}: must be an object, not ${typeName(e)}.`);
      return;
    }
    const keys = Object.keys(e);
    if (keys.length !== 1) {
      r.problems.push(`${p}: a step is an object with one field, its kind: set, ramp, hold, wait_until, repeat or measure.`);
      return;
    }
    if (flat.length >= MAX_STEPS) {
      if (flat.length === MAX_STEPS) r.problems.push(`${p}: more than 256 steps (blocks included).`);
      flat.push({ kind: 'hold', s: {}, body: 0 });
      return;
    }
    const kind = keys[0];
    const body = e[kind];
    const q = `${p}.${kind}`;
    const object = () => {
      if (isObj(body)) return true;
      r.problems.push(`${q}: must be an object, not ${typeName(body)}.`);
      return false;
    };
    if (kind === 'set') {
      if (!object()) return;
      const b = body as Record<string, unknown>;
      only(r, b, q, ['v', 'i', 'on']);
      const s: Record<string, unknown> = {};
      const v = number(r, b, 'v', q, false);
      const i = number(r, b, 'i', q, false);
      if (v !== null) s.v = v;
      if (i !== null) s.i = i;
      if (b.on !== undefined && b.on !== null) {
        if (typeof b.on === 'boolean') s.on = b.on;
        else r.problems.push(`${q}.on: must be true or false, not ${typeName(b.on)}.`);
      }
      flat.push({ kind: 'set', s, body: 0 });
      out.push({ set: s });
    } else if (kind === 'ramp') {
      if (!object()) return;
      const b = body as Record<string, unknown>;
      only(r, b, q, ['v', 'i', 'rate', 'time_s']);
      const hv = b.v !== undefined && b.v !== null;
      const hi = b.i !== undefined && b.i !== null;
      if (hv === hi) {
        r.problems.push(`${q}: give either v or i: the target of the ramp.`);
        return;
      }
      const hr = b.rate !== undefined && b.rate !== null;
      const ht = b.time_s !== undefined && b.time_s !== null;
      if (hr === ht) {
        r.problems.push(`${q}: give either rate (per second) or time_s, not both.`);
        return;
      }
      const s: Record<string, unknown> = {};
      const to = number(r, b, hi ? 'i' : 'v', q, true);
      if (to !== null) s[hi ? 'i' : 'v'] = to;
      if (hr) {
        const x = number(r, b, 'rate', q, true);
        if (x !== null) s.rate = x;
      } else {
        const x = number(r, b, 'time_s', q, true);
        if (x !== null) s.time_s = x;
      }
      flat.push({ kind: 'ramp', s, body: 0 });
      out.push({ ramp: s });
    } else if (kind === 'hold') {
      if (!object()) return;
      const b = body as Record<string, unknown>;
      only(r, b, q, ['time_s']);
      const t = number(r, b, 'time_s', q, true);
      const s = { time_s: t ?? 0 };
      flat.push({ kind: 'hold', s, body: 0 });
      out.push({ hold: s });
    } else if (kind === 'wait_until') {
      const c = readCondition(r, body, q, true);
      if (!c) return;
      const b = body as Record<string, unknown>;
      const t = number(r, b, 'timeout_s', q, true);
      let ot: 'abort' | 'next' = 'abort';
      if (b.on_timeout !== undefined && b.on_timeout !== null) {
        if (b.on_timeout === 'abort' || b.on_timeout === 'next') ot = b.on_timeout;
        else r.problems.push(`${q}: on_timeout must be "abort" or "next".`);
      }
      const s = { ...c, timeout_s: t ?? 0, on_timeout: ot };
      flat.push({ kind: 'wait_until', s, body: 0 });
      out.push({ wait_until: s });
    } else if (kind === 'repeat') {
      if (!object()) return;
      const b = body as Record<string, unknown>;
      only(r, b, q, ['times', 'steps']);
      const t = number(r, b, 'times', q, true);
      let times = 1;
      if (t !== null) {
        if (t >= 1 && t <= 10000 && Number.isInteger(t)) times = t;
        else r.problems.push(`${q}: times must be a whole number from 1 to 10000.`);
      }
      if (depth >= 4) {
        r.problems.push(`${q}: repeats nest at most 4 deep.`);
        return;
      }
      const at = flat.length;
      const node: Flat = { kind: 'repeat', s: { times }, body: 0 };
      flat.push(node);
      const inner = readSteps(r, b.steps, `${q}.steps`, depth + 1, flat);
      node.body = flat.length - at - 1;
      out.push({ repeat: { times, steps: inner } });
    } else if (kind === 'measure') {
      if (!object()) return;
      const b = body as Record<string, unknown>;
      only(r, b, q, ['settle_s', 'samples']);
      const settle = number(r, b, 'settle_s', q, false) ?? 0.5;
      let samples = 3;
      const n = number(r, b, 'samples', q, false);
      if (n !== null) {
        if (n >= 1 && n <= 50 && Number.isInteger(n)) samples = n;
        else r.problems.push(`${q}: samples must be a whole number from 1 to 50.`);
      }
      const s = { settle_s: settle, samples };
      flat.push({ kind: 'measure', s, body: 0 });
      out.push({ measure: s });
    } else {
      r.problems.push(`${p}: unknown step; the kinds are set, ramp, hold, wait_until, repeat and measure.`);
    }
  });
  return out;
}

export interface Facts {
  vMax: number;
  iMax: number;
  pMax: number;
  minDuration: number;
  rows: number;
  usesTemp: boolean;
  usesTempInt: boolean;
}

const stepName = (k: number, kind: StepKind) => `Step ${k + 1} (${kind}): `;

/** Walks the program as it runs (each repeat's block twice), with the values on the register
    grid; with `caps`, refuses what the guard would refuse in the middle of the run. */
function walk(flat: Flat[], caps: Caps | null, problems: string[] | null): Facts {
  const f: Facts = { vMax: 0, iMax: 0, pMax: 0, minDuration: 0, rows: 0, usesTemp: false, usesTempInt: false };
  const reported = new Set<number>();
  const st = { v: null as number | null, i: null as number | null, on: false };
  const values = (k: number, setsV: boolean, setsI: boolean) => {
    if (st.v !== null) f.vMax = Math.max(f.vMax, st.v);
    if (st.i !== null) f.iMax = Math.max(f.iMax, st.i);
    if (st.v !== null && st.i !== null) f.pMax = Math.max(f.pMax, st.v * st.i);
    if (!caps || !problems || reported.has(k)) return;
    const kind = flat[k].kind;
    if (setsV && st.v !== null && st.v > caps.vMax + 1e-4) {
      reported.add(k);
      problems.push(`${stepName(k, kind)}${num(st.v)} V is above the voltage limit of ${num(caps.vMax)} V.`);
    } else if (setsI && st.i !== null && st.i > caps.iMax + 1e-5) {
      reported.add(k);
      problems.push(`${stepName(k, kind)}${num(st.i)} A is above the current limit of ${num(caps.iMax)} A.`);
    } else if (st.v !== null && st.i !== null && st.v * st.i > caps.pAvailable + 1e-3) {
      reported.add(k);
      problems.push(`${stepName(k, kind)}${num(st.v)} V x ${num(st.i)} A = ${num(st.v * st.i)} W is above the power limit of ${num(caps.pAvailable)} W; lower V or I there.`);
    }
  };
  const block = (b: number, e: number, mult: number): boolean => {
    let takes = false;
    let k = b;
    while (k < e && k < flat.length) {
      const n = flat[k];
      const s = n.s;
      if (n.kind === 'repeat') {
        const end = k + 1 + n.body;
        const times = s.times as number;
        let t = block(k + 1, end, mult);
        if (times > 1) t = block(k + 1, end, mult * (times - 1)) || t;
        if (!t && !caps && problems && !reported.has(k)) {
          reported.add(k);
          problems.push(`${stepName(k, 'repeat')}its block needs a step that takes time (hold, wait_until, measure, or a ramp that moves).`);
        }
        takes = takes || t;
        k = end;
        continue;
      }
      if (n.kind === 'set') {
        if (isNum(s.v)) st.v = grid(s.v, V_STEP);
        if (isNum(s.i)) st.i = grid(s.i, I_STEP);
        if (typeof s.on === 'boolean') st.on = s.on;
        values(k, isNum(s.v), isNum(s.i));
      } else if (n.kind === 'ramp') {
        const ofI = isNum(s.i);
        const step = ofI ? I_STEP : V_STEP;
        const to = grid((ofI ? s.i : s.v) as number, step);
        const x = ofI ? st.i : st.v;
        const moves = x === null || Math.round(x / step) !== Math.round(to / step);
        if (moves) {
          takes = true;
          if (x !== null && isNum(s.rate)) f.minDuration += (mult * Math.abs(to - x)) / s.rate;
          else if (isNum(s.time_s)) f.minDuration += mult * s.time_s;
        }
        if (ofI) st.i = to;
        else st.v = to;
        values(k, !ofI, ofI);
      } else if (n.kind === 'hold') {
        takes = true;
        f.minDuration += mult * (s.time_s as number);
      } else if (n.kind === 'wait_until') {
        takes = true;
      } else if (n.kind === 'measure') {
        takes = true;
        f.minDuration += mult * ((s.settle_s as number) + (s.samples as number) * SAMPLE_S);
        f.rows += mult;
        if (!st.on && !caps && problems && !reported.has(k)) {
          reported.add(k);
          problems.push(`${stepName(k, 'measure')}the output is off here; a measurement needs it on.`);
        }
      }
      k++;
    }
    return takes;
  };
  block(0, flat.length, 1);
  return f;
}

function checkCondition(c: Condition, where: string, out: string[]): void {
  if (!isNum(c.for_s) || c.for_s < 0 || c.for_s > 86400) out.push(`${where}for_s must be 0 to 86400 s (one day).`);
  if (c.what === 'mode') return;
  const v = (isNum(c.above) ? c.above : c.below) as number;
  if (c.what === 'temp' || c.what === 'temp_int') {
    if (v < -40 || v > 125) out.push(`${where}a temperature must be from -40 to 125 °C (what the probe can read).`);
  } else if (v < 0 || v > 1e6) out.push(`${where}the value must be from 0 to 1000000.`);
}

/** validate_program(): the rules of docs/spec/automation.md, with the controller's sentences. */
function validate(p: Program, flat: Flat[]): string[] {
  const out: string[] = [];
  if (!p.name) out.push('The program needs a name.');
  if (!(p.max_duration_s >= 1 && p.max_duration_s <= MAX_PROGRAM_S)) out.push('max_duration_s must be from 1 s to 2595600 s (30 days and 1 hour).');
  (p.abort_if ?? []).forEach((c, k) => checkCondition(c, `abort_if[${k}]: `, out));
  (p.stop_if ?? []).forEach((c, k) => checkCondition(c, `stop_if[${k}]: `, out));
  if (!flat.length) {
    out.push('The program has no steps.');
    return out;
  }
  if (flat.length > MAX_STEPS) {
    out.push('The program has more than 256 steps (blocks included).');
    return out;
  }
  const s0 = flat[0];
  if (s0.kind !== 'set' || !isNum(s0.s.v) || !isNum(s0.s.i)) out.push("Step 1 must be a set that gives both v and i: a program never starts from whatever the supply's knobs were left at.");
  flat.forEach((n, k) => {
    const w = stepName(k, n.kind);
    const s = n.s;
    if (n.kind === 'set') {
      if (!isNum(s.v) && !isNum(s.i) && typeof s.on !== 'boolean') out.push(`${w}give at least one of v, i and on.`);
      if ((isNum(s.v) && !(s.v >= 0 && s.v <= 1000)) || (isNum(s.i) && !(s.i >= 0 && s.i <= 1000))) out.push(`${w}v and i must be numbers from 0 to 1000.`);
    } else if (n.kind === 'ramp') {
      const to = (isNum(s.i) ? s.i : s.v) as number;
      if (!(to >= 0 && to <= 1000)) out.push(`${w}the target must be from 0 to 1000.`);
      if (isNum(s.rate)) {
        if (!(s.rate >= 0.000001 && s.rate <= 1000)) out.push(`${w}rate must be from 0.000001 to 1000 per second.`);
      } else if (!(isNum(s.time_s) && s.time_s > 0 && s.time_s <= MAX_STEP_S)) out.push(`${w}time_s must be above 0 and at most 30 days.`);
    } else if (n.kind === 'hold') {
      if (!((s.time_s as number) > 0 && (s.time_s as number) <= MAX_STEP_S)) out.push(`${w}time_s must be above 0 and at most 30 days.`);
    } else if (n.kind === 'wait_until') {
      checkCondition(s as unknown as Condition, w, out);
      const t = s.timeout_s as number;
      if (!(t > 0 && t <= MAX_STEP_S)) out.push(`${w}timeout_s must be above 0 and at most 30 days.`);
      else if (((s.for_s as number) ?? 0) >= t) out.push(`${w}for_s must be shorter than timeout_s, or the wait can never end in time.`);
    } else if (n.kind === 'repeat') {
      if (n.body < 1) out.push(`${w}its block must hold at least one step and lie inside the program.`);
    } else if (n.kind === 'measure') {
      if (!((s.settle_s as number) >= 0 && (s.settle_s as number) <= 3600)) out.push(`${w}settle_s must be from 0 to 3600 s.`);
    }
  });
  const f = walk(flat, null, out);
  if (f.rows > MAX_ROWS) out.push(`The program would make ${f.rows} result rows; the table holds 256.`);
  if (f.minDuration > p.max_duration_s && p.max_duration_s >= 1) out.push(`The steps alone take at least ${dur(f.minDuration)}, more than max_duration_s (${dur(p.max_duration_s)}).`);
  return out;
}

export interface Parsed {
  program: Program | null;
  flat: Flat[];
  problems: string[];
  facts: Facts | null;
}

/** parse_program() + validate_program(): the program with every default filled in, or the
    problems. */
export function parseProgram(raw: unknown): Parsed {
  const r: Reader = { problems: [] };
  if (!isObj(raw)) return { program: null, flat: [], problems: [`The program: must be an object, not ${typeName(raw)}.`], facts: null };
  only(r, raw, 'The program', ['format', 'name', 'notes', 'max_duration_s', 'end', 'abort_if', 'stop_if', 'steps']);
  const fmt = number(r, raw, 'format', 'The program', true);
  if (fmt !== null && fmt !== 1) r.problems.push('format: must be 1 (this firmware reads format 1).');
  let name = '';
  if (typeof raw.name !== 'string') r.problems.push('name: missing (text, at most 63 bytes).');
  else if (new TextEncoder().encode(raw.name).length > 63) r.problems.push('name: longer than 63 bytes.');
  else name = raw.name;
  if (raw.notes !== undefined && raw.notes !== null && typeof raw.notes !== 'string') r.problems.push(`notes: must be text, not ${typeName(raw.notes)}.`);
  const maxD = number(r, raw, 'max_duration_s', 'The program', true);
  let end: 'off' | 'hold' = 'off';
  if (raw.end !== undefined && raw.end !== null) {
    if (raw.end === 'off' || raw.end === 'hold') end = raw.end;
    else r.problems.push('end: must be "off" or "hold".');
  }
  const abortIf = readConditions(r, raw.abort_if, 'abort_if');
  const stopIf = readConditions(r, raw.stop_if, 'stop_if');
  const flat: Flat[] = [];
  const steps = readSteps(r, raw.steps, 'steps', 0, flat);
  if (r.problems.length) return { program: null, flat, problems: r.problems, facts: null };
  const program: Program = { format: 1, name, notes: typeof raw.notes === 'string' ? raw.notes : '', max_duration_s: maxD ?? 0, end, abort_if: abortIf, stop_if: stopIf, steps };
  const problems = validate(program, flat);
  if (problems.length) return { program: null, flat, problems, facts: null };
  const facts = walk(flat, null, null);
  for (const c of [...abortIf, ...stopIf, ...flat.filter((x) => x.kind === 'wait_until').map((x) => x.s as unknown as Condition)]) {
    if (c.what === 'temp') facts.usesTemp = true;
    if (c.what === 'temp_int') facts.usesTempInt = true;
  }
  return { program, flat, problems: [], facts };
}

/** check_program_supply(): the guard's refusals, before anything starts. */
export function supplyProblems(flat: Flat[], caps: Caps): string[] {
  const out: string[] = [];
  walk(flat, caps, out);
  return out;
}

export function programInfo(id: string, p: Program, builtin: boolean, createdUtc: string | null): ProgramInfo {
  const parsed = parseProgram(p);
  return {
    id,
    name: p.name,
    notes: p.notes ?? null,
    builtin,
    steps: parsed.flat.length,
    max_duration_s: p.max_duration_s,
    end: p.end ?? 'off',
    measures: parsed.flat.filter((f) => f.kind === 'measure').length,
    created_utc: createdUtc,
    revision: revisionOf(p),
  };
}

const CRC_TABLE = Array.from({ length: 256 }, (_, n) => {
  let c = n;
  for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
  return c >>> 0;
});

/** CRC-32 (IEEE) of a text's UTF-8 bytes, as 8 hex digits. */
export function crc32(text: string): string {
  let c = 0xffffffff;
  for (const b of new TextEncoder().encode(text)) c = CRC_TABLE[(c ^ b) & 0xff] ^ (c >>> 8);
  return ((c ^ 0xffffffff) >>> 0).toString(16).padStart(8, '0');
}

/** A stored program's revision: the CRC-32 of its JSON as stored (the firmware: of the file). */
export const revisionOf = (p: Program) => crc32(JSON.stringify(p));

// ------------------------------------------------------------------ builders

const positive = (v: unknown): v is number => isNum(v) && v > 0;

const BUILDER_FIELDS: Record<string, string[]> = {
  soft_start: ['kind', 'v', 'i', 'ramp_s'],
  timed_output: ['kind', 'v', 'i', 'on_s'],
  sweep: ['kind', 'of', 'from', 'to', 'step', 'limit', 'settle_s', 'samples', 'stop_at_compliance', 'compliance_for_s', 'stop_i_above', 'stop_v_above', 'stop_p_above', 'name'],
};

/** A builder request that cannot be read at all (422), or null. */
export function builderRequestError(b: unknown): string | null {
  if (!isObj(b)) return '"builder" must be an object.';
  const known = typeof b.kind === 'string' ? BUILDER_FIELDS[b.kind] : undefined;
  if (!known) return 'The builder must be "soft_start", "timed_output" or "sweep".';
  for (const k of Object.keys(b)) if (!known.includes(k)) return `builder: the field "${k}" is not known (a typo?).`;
  return null;
}

/** A power request with an unknown field (422), or null. */
export function powerRequestError(p: unknown): string | null {
  if (!isObj(p)) return '"power" must be an object.';
  const known = ['target_w', 'adjust', 'v_max', 'i_max', 'start', 'duration_s', 'tolerance', 'abort_if', 'name'];
  for (const k of Object.keys(p)) if (!known.includes(k)) return `power: the field "${k}" is not known (a typo?).`;
  return null;
}

export function buildProgram(b: Record<string, unknown>): { program: Program } | { error: string } {
  if (b.kind === 'soft_start') {
    const { v, i, ramp_s } = b;
    if (!positive(v) || !positive(i)) return { error: 'The voltage and the current limit must be above 0.' };
    if (!isNum(ramp_s) || ramp_s < 0.1 || ramp_s > 3600) return { error: 'The ramp time must be from 0.1 s to 1 hour.' };
    return { program: { format: 1, name: `Soft start to ${num(v)} V`, notes: '', max_duration_s: ramp_s + 60, end: 'hold', abort_if: [], stop_if: [], steps: [{ set: { v: 0, i, on: true } }, { ramp: { v, time_s: ramp_s } }] } };
  }
  if (b.kind === 'timed_output') {
    const { v, i, on_s } = b;
    if (!isNum(v) || v < 0 || !positive(i)) return { error: 'The voltage must be 0 or more and the current limit above 0.' };
    if (!isNum(on_s) || on_s < 1 || on_s > MAX_STEP_S) return { error: 'The time must be from 1 s to 30 days.' };
    return { program: { format: 1, name: `On for ${dur(on_s)}`, notes: '', max_duration_s: on_s + 60, end: 'off', abort_if: [], stop_if: [], steps: [{ set: { v, i, on: true } }, { hold: { time_s: on_s } }] } };
  }
  if (b.kind === 'sweep') {
    const ofI = b.of === 'i';
    if (b.of !== 'v' && b.of !== 'i') return { error: 'Sweep "v" (the voltage) or "i" (the current).' };
    const { from, to, step, limit } = b;
    if (!isNum(from) || !isNum(to) || from < 0 || to < 0 || from > 1000 || to > 1000) return { error: 'From and to must be numbers from 0 to 1000.' };
    if (!positive(step) || step > 1000) return { error: 'The step must be above 0 and at most 1000.' };
    if (Math.abs(to - from) / step > 128) return { error: 'That is more than 128 points; a sweep has at most 128. Use a larger step.' };
    if (!positive(limit)) return { error: ofI ? 'The voltage limit must be above 0.' : 'The current limit must be above 0.' };
    const samples = isNum(b.samples) ? b.samples : 3;
    const settle = isNum(b.settle_s) ? b.settle_s : 0.5;
    if (samples < 1 || samples > 50 || !Number.isInteger(samples)) return { error: 'Samples must be from 1 to 50.' };
    if (settle < 0 || settle > 3600) return { error: 'The settle time must be from 0 to 3600 s.' };
    const exact = Math.abs(to - from) / step;
    const whole = Math.floor(exact + 1e-6);
    const tail = exact - whole > 1e-3;
    const points = whole + 1 + (tail ? 1 : 0);
    if (points > 128) return { error: `That is ${points} points; a sweep has at most 128. Use a larger step.` };
    const dir = to >= from ? 1 : -1;
    const steps: Step[] = [];
    for (let k = 0; k < points; k++) {
      const x = tail && k === points - 1 ? to : Math.round((from + dir * step * k) * 1e4) / 1e4;
      if (k === 0) steps.push({ set: ofI ? { v: limit, i: x, on: true } : { v: x, i: limit, on: true } });
      else steps.push({ set: ofI ? { i: x } : { v: x } });
      steps.push({ measure: { settle_s: settle, samples } });
    }
    const stopIf: Condition[] = [];
    if (b.stop_at_compliance !== false) stopIf.push({ what: 'mode', is: ofI ? 'cv' : 'cc', for_s: isNum(b.compliance_for_s) ? b.compliance_for_s : 0.5 });
    if (isNum(b.stop_i_above)) stopIf.push({ what: 'i', above: b.stop_i_above, for_s: 0 });
    if (isNum(b.stop_v_above)) stopIf.push({ what: 'v', above: b.stop_v_above, for_s: 0 });
    if (isNum(b.stop_p_above)) stopIf.push({ what: 'p', above: b.stop_p_above, for_s: 0 });
    const name = typeof b.name === 'string' && b.name ? b.name : `${ofI ? 'Current' : 'Voltage'} sweep ${num(from)} to ${num(to)} ${ofI ? 'A' : 'V'}`;
    const maxD = Math.min(MAX_PROGRAM_S, points * (settle + samples * SAMPLE_S + 2) + 60);
    return { program: { format: 1, name, notes: '', max_duration_s: Math.round(maxD * 10) / 10, end: 'off', abort_if: [], stop_if: stopIf, steps } };
  }
  return { error: 'The builder must be "soft_start", "timed_output" or "sweep".' };
}

// ------------------------------------------------------------------ constant power

export interface PowerConfig {
  name: string;
  target_w: number;
  adjust: 'v' | 'i';
  v_max: number;
  i_max: number;
  start: number | null;
  duration_s: number;
  tolerance: number;
  abort_if: Condition[];
}

/** validate_regulator(), with its sentences; returns the config or the refusal. */
export function readPower(raw: unknown, caps: Caps): { cfg: PowerConfig } | { error: string } {
  if (!isObj(raw)) return { error: '"power" must be an object.' };
  const known = ['target_w', 'adjust', 'v_max', 'i_max', 'start', 'duration_s', 'tolerance', 'abort_if', 'name'];
  for (const k of Object.keys(raw)) if (!known.includes(k)) return { error: `power: the field "${k}" is not known (a typo?).` };
  const t = raw.target_w;
  if (!positive(t)) return { error: 'The target power must be above 0 W.' };
  if (raw.adjust !== 'v' && raw.adjust !== 'i') return { error: 'Adjust "v" (the voltage) or "i" (the current).' };
  const vMax = raw.v_max;
  const iMax = raw.i_max;
  if (!positive(vMax) || !positive(iMax)) return { error: 'The voltage and current limits must be above 0.' };
  if (vMax > caps.vMax) return { error: `The voltage limit of ${num(vMax)} V is above the supply's limit of ${num(caps.vMax)} V.` };
  if (iMax > caps.iMax) return { error: `The current limit of ${num(iMax)} A is above the supply's limit of ${num(caps.iMax)} A.` };
  if (vMax < V_STEP || iMax < I_STEP) return { error: `The voltage and current limits must be at least one register step (${num(V_STEP)} V, ${num(I_STEP)} A).` };
  const ai = raw.adjust === 'i';
  const pEnv = Math.floor(vMax / V_STEP + 1e-6) * V_STEP * (Math.floor(iMax / I_STEP + 1e-6) * I_STEP);
  if (pEnv > caps.pAvailable + 1e-3)
    return { error: `${ai ? 'I max' : 'V max'} x ${ai ? 'V' : 'I'} limit = ${num(vMax)} V x ${num(iMax)} A = ${num(pEnv)} W is above the power limit of ${num(caps.pAvailable)} W. If the controller stopped, the supply could deliver that much; lower one of them.` };
  if (t > pEnv + 1e-6) return { error: `The target of ${num(t)} W cannot be reached with ${num(vMax)} V and ${num(iMax)} A (${num(pEnv)} W at most).` };
  const start = raw.start === null || raw.start === undefined ? null : raw.start;
  const xMax = ai ? iMax : vMax;
  if (start !== null && !(positive(start) && start <= xMax)) return { error: `The start value must be above 0 and at most ${num(xMax)}${ai ? ' A.' : ' V.'}` };
  const d = raw.duration_s ?? 0;
  if (!isNum(d) || (d !== 0 && (d < 1 || d > MAX_STEP_S))) return { error: 'The duration must be from 1 s to 30 days, or none.' };
  const tol = raw.tolerance ?? 0.01;
  if (!isNum(tol) || tol < 0.001 || tol > 0.2) return { error: 'The tolerance must be from 0.1 % to 20 %.' };
  const r: Reader = { problems: [] };
  const abortIf = readConditions(r, raw.abort_if, 'abort_if');
  if (r.problems.length) return { error: r.problems[0] };
  const cp: string[] = [];
  abortIf.forEach((c, k) => checkCondition(c, `abort_if[${k}]: `, cp));
  if (cp.length) return { error: cp[0] };
  const name = typeof raw.name === 'string' && raw.name ? raw.name : `Constant power ${num(t)} W`;
  return { cfg: { name, target_w: t, adjust: raw.adjust, v_max: vMax, i_max: iMax, start: start as number | null, duration_s: d, tolerance: tol, abort_if: abortIf } };
}

// ------------------------------------------------------------------ conditions while running

function value(q: Quantity, m: AutoMeas, ah: number, wh: number): number | null {
  switch (q) {
    case 'v':
      return m.v;
    case 'i':
      return m.i;
    case 'p':
      return m.v !== null && m.i !== null ? m.v * m.i : null;
    case 'temp':
      return m.temp;
    case 'temp_int':
      return m.tempInt;
    case 'ah':
      return ah;
    case 'wh':
      return wh;
    default:
      return null;
  }
}

/** A condition with its "for" time; missing data never makes it true and restarts the time. */
class Watch {
  since: number | null = null;
  last: number | null = null;
  constructor(readonly c: Condition) {}
  /** true once it held for for_s */
  update(t: number, m: AutoMeas, ah: number, wh: number, judge = true): boolean {
    if (!judge) {
      this.since = null;
      return false;
    }
    let holds: boolean;
    if (this.c.what === 'mode') holds = m.on === true && (m.mode === 'CC' ? 'cc' : m.mode === 'CV' ? 'cv' : null) === this.c.is;
    else {
      const v = value(this.c.what, m, ah, wh);
      this.last = v;
      holds = v !== null && (isNum(this.c.above) ? v > this.c.above : v < (this.c.below as number));
    }
    if (!holds) {
      this.since = null;
      return false;
    }
    if (this.since === null) this.since = t;
    return t - this.since >= (this.c.for_s ?? 0) - 1e-9;
  }
}

const fmtVal = (q: Quantity, v: number) => (q === 'temp' || q === 'temp_int' ? `${fix(v, 1)} °C` : q === 'i' ? `${fix(v, 3)} A` : q === 'v' ? `${fix(v, 2)} V` : q === 'p' ? `${fix(v, 2)} W` : `${num(v)}${QUNIT[q]}`);

// ------------------------------------------------------------------ a run (program or power)

export interface ResultRow {
  t_s: number;
  step: number;
  v_set: number;
  i_set: number;
  v: number;
  i: number;
  p: number;
  n: number;
  cc: boolean;
  at_stop: boolean;
}

export const RESULT_COLUMNS = ['t_s', 'step', 'v_set', 'i_set', 'v', 'i', 'p', 'samples', 'cc', 'at_stop'];
/** The CSV header names the units (docs/spec/api.md). */
export const CSV_HEADER = 't_s,step,v_set_V,i_set_A,v_V,i_A,p_W,samples,cc,at_stop';

abstract class MockRunBase {
  abstract readonly kind: 'program' | 'power';
  name: string;
  /** different for every start (u32); the device assigns it */
  id = 0;
  programId: string | null = null;
  startedUtc: string | null;
  /** run time, s */
  t = 0;
  outcome: RunOutcome = 'running';
  end: AutoEnd | null = null;
  text = '';
  sp: Setpoints;
  ah = 0;
  wh = 0;
  missed = 0;
  rows: ResultRow[] = [];
  events: AutoEvent[] = [];
  /** the end is waiting for the supply to confirm (real ms left) */
  confirmLeftMs = 0;
  endedUtc: string | null = null;
  protected lastWrite = -1;
  protected abortWatch: Watch[];
  protected missingSince: number | null = null;
  protected maxS: number | null;
  last: AutoMeas = { v: null, i: null, mode: null, on: null, temp: null, tempInt: null };
  protected what: string;

  constructor(name: string, startedUtc: string | null, abortIf: Condition[], maxS: number | null, what: string) {
    this.name = name;
    this.startedUtc = startedUtc;
    this.abortWatch = abortIf.map((c) => new Watch(c));
    this.maxS = maxS;
    this.sp = { v: 0, i: 0, on: false };
    this.what = what;
  }

  get active(): boolean {
    return this.outcome === 'running' || this.outcome === 'finishing' || this.outcome === 'ending';
  }
  /** the output is commanded off at the end */
  abstract get endOff(): boolean;

  protected ev(level: EventLevel, name: string, text: string): void {
    this.events.push({ level, name, text });
  }

  /** Ends the run: the "off" goes out (ending), or the last setpoints wait for their read-back
      (finishing); the device confirms after confirmLeftMs. */
  finish(outcome: 'done' | 'aborted', end: AutoEnd, text: string, confirmMs: number): void {
    if (this.outcome !== 'running') return;
    this.end = end;
    this.text = text;
    const pre = this.kind === 'power' ? 'power' : 'program';
    if (outcome === 'done') this.ev('info', `${pre}_done`, text);
    else this.ev(end === 'stop' ? 'warning' : 'alarm', `${pre}_aborted`, text);
    const hold = outcome === 'done' && !this.endOff;
    if (!hold) this.sp = { ...this.sp, on: false };
    this.outcome = hold ? 'finishing' : 'ending';
    this.final = outcome;
    this.confirmLeftMs = confirmMs;
  }
  protected final: 'done' | 'aborted' = 'done';

  /** The supply confirmed the end (the off read back, or the last setpoints). */
  confirm(utc: string | null): void {
    if (this.outcome !== 'ending' && this.outcome !== 'finishing') return;
    this.outcome = this.final;
    this.endedUtc = utc;
  }

  abort(end: AutoEnd, text: string, confirmMs: number): void {
    this.finish('aborted', end, text, confirmMs);
  }

  /** The checks every owning engine makes: missing readings, abort_if, the maximum duration. */
  protected common(m: AutoMeas, confirmMs: number): boolean {
    const seen = m.v !== null && m.i !== null && m.on !== null;
    if (!seen) {
      if (this.missingSince === null) this.missingSince = this.t;
      this.missed += SAMPLE_S;
      if (this.t - this.missingSince >= 5) {
        this.abort('link_lost', `No readings from the supply for ${dur(this.t - this.missingSince)}; ${this.what} stopped. The supply keeps its last setpoints; switch it off at the supply if it does not answer.`, confirmMs);
        return false;
      }
    } else this.missingSince = null;
    if (seen && m.on) {
      this.ah += ((m.i as number) * SAMPLE_S) / 3600;
      this.wh += ((m.v as number) * (m.i as number) * SAMPLE_S) / 3600;
    }
    for (const w of this.abortWatch) {
      if (w.c.what === 'temp' && m.temp === null && this.t >= 10) {
        this.abort('probe_lost', `No reading of the probe temperature for 10 s, so "${describeCondition(w.c)}" cannot be watched; ${this.what} stopped.`, confirmMs);
        return false;
      }
      if (w.update(this.t, m, this.ah, this.wh)) {
        const v = w.last;
        this.abort('abort_condition', `Stopped because of ${describeCondition(w.c)}${v !== null && w.c.what !== 'mode' ? ` (it was ${fmtVal(w.c.what, v)})` : ''}.`, confirmMs);
        return false;
      }
    }
    if (this.maxS !== null && this.t >= this.maxS) {
      this.abort('max_duration', `The maximum duration of ${dur(this.maxS)} is over; ${this.what} stopped.`, confirmMs);
      return false;
    }
    return true;
  }

  protected canWrite(): boolean {
    return this.lastWrite < 0 || this.t - this.lastWrite >= WRITE_PROGRAM_S - 1e-9 || this.lastWrite === this.t;
  }

  abstract step(m: AutoMeas, confirmMs: number): void;
  abstract statusText(): string;

  toRun(): Run {
    const ended = !this.active;
    return {
      kind: this.kind,
      name: this.name,
      id: this.id,
      program_id: this.programId,
      outcome: this.outcome,
      end: this.end,
      text: this.outcome === 'running' ? this.statusText() : this.text,
      started_utc: this.startedUtc,
      elapsed_ms: Math.round(this.t * 1000),
      max_duration_s: this.maxShown(),
      step: this.stepInfo(),
      power: this.powerInfo(),
      v_set: r2(this.sp.v),
      i_set: r2(this.sp.i),
      on: this.sp.on,
      v: ended ? null : this.last.v,
      i: ended ? null : this.last.i,
      p: ended ? null : this.last.v !== null && this.last.i !== null ? Math.round(this.last.v * this.last.i * 100) / 100 : null,
      ah: Math.round(this.ah * 1e4) / 1e4,
      wh: Math.round(this.wh * 1e3) / 1e3,
      missed_ms: Math.round(this.missed * 1000),
      rows: this.rows.length,
      end_off: this.endOff,
    };
  }
  protected maxShown(): number | null {
    return this.maxS;
  }
  protected stepInfo(): Run['step'] {
    return null;
  }
  protected powerInfo(): Run['power'] {
    return null;
  }
}

interface Loop {
  start: number;
  end: number;
  pass: number;
  times: number;
}

export class MockProgramRun extends MockRunBase {
  readonly kind = 'program' as const;
  readonly program: Program;
  private flat: Flat[];
  private pc = 0;
  private loops: Loop[] = [];
  private stepStart: number | null = null;
  private stopWatch: Watch[];
  private waitWatch: Watch | null = null;
  private rampFrom = 0;
  private meas: { n: number; v: number; i: number; p: number; cc: boolean } | null = null;
  private lastSample = -1;

  constructor(p: Program, flat: Flat[], startedUtc: string | null) {
    super(p.name, startedUtc, p.abort_if ?? [], p.max_duration_s, 'the program');
    this.program = p;
    this.flat = flat;
    this.stopWatch = (p.stop_if ?? []).map((c) => new Watch(c));
    const f = walk(flat, null, null);
    this.ev('info', 'program_started', `Program "${p.name}" started: ${flat.length} ${flat.length === 1 ? 'step' : 'steps'}, at most ${dur(p.max_duration_s)}.${f.rows > 0 ? ` It measures ${f.rows} ${f.rows === 1 ? 'point' : 'points'}.` : ''}`);
  }

  get endOff(): boolean {
    return (this.program.end ?? 'off') === 'off';
  }

  /** One tick of 0.2 s run time: m was read after the last tick's setpoints. */
  step(m: AutoMeas, confirmMs: number): void {
    if (this.outcome !== 'running') return;
    this.t = Math.round((this.t + SAMPLE_S) * 1000) / 1000;
    this.last = m;
    if (!this.common(m, confirmMs)) return;
    // stop_if: only with the output commanded on, on a settled reading after the last write was
    // read back (a status read after the write, and a fresh one after that)
    const settled = this.sp.on && m.on === true && this.lastWrite >= 0 && this.t - this.lastWrite >= 2 * SAMPLE_S - 1e-6;
    for (const w of this.stopWatch) {
      if (w.update(this.t, m, this.ah, this.wh, settled)) {
        const v = w.last;
        if (m.v !== null && m.i !== null) this.rows.push({ t_s: this.t, step: this.pc, v_set: this.sp.v, i_set: this.sp.i, v: m.v, i: m.i, p: m.v * m.i, n: 1, cc: m.mode === 'CC', at_stop: true });
        const at = m.v !== null && m.i !== null ? `, at ${fix(m.v, 2)} V and ${fix(m.i, 3)} A measured.` : '.';
        this.finish('done', 'stop_condition', `Ended because of ${describeCondition(w.c)}${v !== null && w.c.what !== 'mode' ? ` (it was ${fmtVal(w.c.what, v)})` : ''}${at}${this.endOff ? ' The output was switched off.' : ' The output stays as the program left it.'}`, confirmMs);
        return;
      }
    }
    if (m.v === null || m.i === null || m.on === null) return; // no writes while the supply is not seen
    this.advance(m, confirmMs);
  }

  private write(): void {
    this.lastWrite = this.t;
  }

  private lastStepEvent = -Infinity;
  /** program_step: for measure rows and repeat passes, at most one every 30 s */
  private stepEvent(text: string): void {
    if (this.t - this.lastStepEvent < 30) return;
    this.lastStepEvent = this.t;
    this.ev('info', 'program_step', text);
  }

  private advance(m: AutoMeas, confirmMs: number): void {
    for (let guard = 0; guard < 10000; guard++) {
      const top = this.loops[this.loops.length - 1];
      if (top && this.pc >= top.end) {
        if (top.pass < top.times) {
          top.pass++;
          this.pc = top.start;
          this.stepEvent(`Step ${top.start} (repeat): pass ${top.pass} of ${top.times}.`);
          continue;
        }
        this.loops.pop();
        continue;
      }
      if (this.pc >= this.flat.length) {
        this.finish('done', 'finished', `The program ran to its end.${this.endOff ? ' The output was switched off.' : ' The output stays as the program left it.'}`, confirmMs);
        return;
      }
      const n = this.flat[this.pc];
      const s = n.s;
      if (n.kind === 'set') {
        const next = { v: isNum(s.v) ? grid(s.v, V_STEP) : this.sp.v, i: isNum(s.i) ? grid(s.i, I_STEP) : this.sp.i, on: typeof s.on === 'boolean' ? s.on : this.sp.on };
        const changes = next.v !== this.sp.v || next.i !== this.sp.i || next.on !== this.sp.on;
        if (changes && !this.canWrite()) return;
        if (changes) {
          this.sp = next;
          this.write();
        }
        this.pc++;
        continue;
      }
      if (n.kind === 'repeat') {
        this.loops.push({ start: this.pc + 1, end: this.pc + 1 + n.body, pass: 1, times: s.times as number });
        this.pc++;
        continue;
      }
      if (this.stepStart === null) {
        this.stepStart = this.t;
        if (n.kind === 'ramp') this.rampFrom = isNum(s.i) ? this.sp.i : this.sp.v;
        if (n.kind === 'wait_until') this.waitWatch = new Watch(s as unknown as Condition);
        if (n.kind === 'measure') this.meas = null;
      }
      const el = this.t - this.stepStart;
      if (n.kind === 'hold') {
        if (el + 1e-9 < (s.time_s as number)) return;
      } else if (n.kind === 'ramp') {
        const ofI = isNum(s.i);
        const step = ofI ? I_STEP : V_STEP;
        const to = grid((ofI ? s.i : s.v) as number, step);
        const rate = isNum(s.rate) ? s.rate : Math.abs(to - this.rampFrom) / Math.max(1e-6, s.time_s as number);
        const dir = to >= this.rampFrom ? 1 : -1;
        let ideal = this.rampFrom + dir * rate * el;
        if ((dir > 0 && ideal > to) || (dir < 0 && ideal < to)) ideal = to;
        const x = grid(ideal, step);
        const cur = ofI ? this.sp.i : this.sp.v;
        if (Math.round(x / step) !== Math.round(cur / step) && this.canWrite()) {
          this.sp = ofI ? { ...this.sp, i: x } : { ...this.sp, v: x };
          this.write();
        }
        const now = ofI ? this.sp.i : this.sp.v;
        if (Math.round(now / step) !== Math.round(to / step)) return;
      } else if (n.kind === 'wait_until') {
        const fresh = this.t - this.lastWrite >= SAMPLE_S;
        if (!(fresh && this.waitWatch?.update(this.t, m, this.ah, this.wh))) {
          if (el + 1e-9 < (s.timeout_s as number)) return;
          const text = `Step ${this.pc + 1}: ${describeCondition(s as unknown as Condition)} did not happen within ${dur(s.timeout_s as number)}`;
          if (s.on_timeout === 'next') this.ev('warning', 'program_warning', `${text}; the program goes on.`);
          else {
            this.finish('aborted', 'wait_timeout', `${text}; the program stopped.`, confirmMs);
            return;
          }
        }
      } else if (n.kind === 'measure') {
        if (el + 1e-9 < (s.settle_s as number)) return;
        if (this.t - this.lastWrite < SAMPLE_S) return;
        if (!this.meas) this.meas = { n: 0, v: 0, i: 0, p: 0, cc: false };
        if (this.lastSample !== this.t) {
          this.lastSample = this.t;
          this.meas.n++;
          this.meas.v += m.v as number;
          this.meas.i += m.i as number;
          this.meas.p += (m.v as number) * (m.i as number);
          if (m.mode === 'CC') this.meas.cc = true;
        }
        const k = s.samples as number;
        if (this.meas.n < k) return;
        const row: ResultRow = { t_s: this.t, step: this.pc, v_set: this.sp.v, i_set: this.sp.i, v: this.meas.v / k, i: this.meas.i / k, p: this.meas.p / k, n: k, cc: this.meas.cc, at_stop: false };
        this.rows.push(row);
        this.stepEvent(`Point ${this.rows.length}: ${fix(row.v, 3)} V, ${fix(row.i, 3)} A${row.cc ? ' (CC)' : ''}.`);
        this.meas = null;
      }
      this.stepStart = null;
      this.waitWatch = null;
      this.pc++;
    }
  }

  protected stepInfo(): Run['step'] {
    if (!this.active) return null;
    const k = Math.min(this.pc, this.flat.length - 1);
    return { index: k, count: this.flat.length, kind: this.flat[k].kind, repeat: this.loops.map((l) => ({ pass: l.pass, times: l.times })) };
  }

  statusText(): string {
    const k = Math.min(this.pc, this.flat.length - 1);
    const n = this.flat[k];
    const s = n.s;
    const el = this.stepStart === null ? 0 : this.t - this.stepStart;
    let t = `Step ${k + 1} of ${this.flat.length}: `;
    if (n.kind === 'set') t += 'waiting to write the setpoints.';
    else if (n.kind === 'repeat') t += 'starting a repeat.';
    else if (n.kind === 'hold') t += `holding, ${dur((s.time_s as number) - el)} left.`;
    else if (n.kind === 'ramp') {
      const ofI = isNum(s.i);
      t += `ramping ${ofI ? 'the current' : 'the voltage'} to ${num((ofI ? s.i : s.v) as number)}${ofI ? ' A' : ' V'}, now ${num(ofI ? this.sp.i : this.sp.v)}${ofI ? ' A.' : ' V.'}`;
    } else if (n.kind === 'wait_until') t += `waiting until ${describeCondition(s as unknown as Condition)} (timeout in ${dur((s.timeout_s as number) - el)}).`;
    else if (n.kind === 'measure') t += el < (s.settle_s as number) || !this.meas ? 'settling before a measurement.' : `measuring, ${this.meas.n} of ${s.samples as number} readings.`;
    for (const l of this.loops) t += ` Pass ${l.pass} of ${l.times}.`;
    return t;
  }
}

/** Constant power (regulator.h), simplified: V (or I) moves by (target/P)^(0.6/2) per write, at
    most ×1.25 up (I: ×1.15), at once down; below the measurement floor it searches upward;
    within the tolerance nothing is written. */
export class MockPowerRun extends MockRunBase {
  readonly kind = 'power' as const;
  readonly cfg: PowerConfig;
  private x: number;
  private fixed: number;
  private ceiling: number;
  private noLoadSince: number | null = null;
  private state: 'search' | 'adjust' | 'hold' | 'limited' | 'ceiling' | 'down' = 'search';
  private pPrev: number | null = null;

  constructor(cfg: PowerConfig, startedUtc: string | null) {
    // its duration ends it as done, so it is not the maximum duration of the common checks
    super(cfg.name, startedUtc, cfg.abort_if, null, 'constant power');
    this.cfg = cfg;
    const ai = cfg.adjust === 'i';
    this.ceiling = ai ? Math.floor(cfg.i_max / I_STEP + 1e-6) * I_STEP : Math.floor(cfg.v_max / V_STEP + 1e-6) * V_STEP;
    this.fixed = ai ? Math.floor(cfg.v_max / V_STEP + 1e-6) * V_STEP : Math.floor(cfg.i_max / I_STEP + 1e-6) * I_STEP;
    this.x = Math.min(this.ceiling, cfg.start ?? (ai ? 0.1 : 0.5));
    this.apply();
    this.lastWrite = 0;
    this.ev('info', 'power_started', `Constant power started: ${num(cfg.target_w)} W, adjusting ${ai ? 'I up to ' : 'V up to '}${num(ai ? cfg.i_max : cfg.v_max)}${ai ? ' A with V at ' : ' V with I at '}${num(ai ? cfg.v_max : cfg.i_max)}${ai ? ' V.' : ' A.'}`);
  }

  get endOff(): boolean {
    return true;
  }

  private apply(): void {
    const ai = this.cfg.adjust === 'i';
    this.sp = { v: r2(ai ? this.fixed : this.x), i: r2(ai ? this.x : this.fixed), on: true };
  }

  step(m: AutoMeas, confirmMs: number): void {
    if (this.outcome !== 'running') return;
    this.t = Math.round((this.t + SAMPLE_S) * 1000) / 1000;
    this.last = m;
    if (!this.common(m, confirmMs)) return;
    if (this.cfg.duration_s > 0 && this.t >= this.cfg.duration_s - 1e-9) {
      this.finish('done', 'finished', `Constant power ran its ${dur(this.cfg.duration_s)}; the output was switched off.`, confirmMs);
      return;
    }
    if (m.v === null || m.i === null) return;
    if (this.t - this.lastWrite < WRITE_S - 1e-9) return;
    const ai = this.cfg.adjust === 'i';
    const step = ai ? I_STEP : V_STEP;
    const target = this.cfg.target_w;
    const p = m.v * m.i;
    const settling = this.pPrev !== null && Math.abs(p - this.pPrev) > (ai ? 0.005 : 0.02) * Math.max(p, 1e-3);
    this.pPrev = p;
    // the other limit holds the output: no raise (anti-windup)
    const limited = ai ? m.mode === 'CV' : m.mode === 'CC';
    if (m.i < I_FLOOR) {
      const atCeil = this.x >= this.ceiling - step / 2 || limited;
      if (atCeil) {
        if (this.noLoadSince === null) this.noLoadSince = this.t;
        if (this.t - this.noLoadSince >= 10) {
          this.abort('no_load', `No load, or the load needs less current than the supply measures (${num(I_FLOOR)} A); constant power stopped.`, confirmMs);
          return;
        }
      } else this.noLoadSince = null;
      if (p >= target) {
        this.state = 'hold';
        return;
      }
      this.state = 'search';
      if (!atCeil) {
        this.x = Math.min(this.ceiling, grid(Math.max(this.x * 1.25, this.x + 10 * step), step));
        this.apply();
        this.lastWrite = this.t;
      }
      return;
    }
    this.noLoadSince = null;
    const err = target / Math.max(p, 1e-6);
    const band = Math.max(this.cfg.tolerance, (2 * 1.25 * step) / Math.max(this.x, step));
    if (Math.abs(p - target) <= band * target) {
      this.state = 'hold';
      return;
    }
    if (err > 1) {
      if (limited) {
        this.state = 'limited';
        return;
      }
      if (this.x >= this.ceiling - step / 2) {
        this.state = 'ceiling';
        return;
      }
      if (settling) {
        this.state = 'adjust';
        return;
      }
      const f = Math.min(ai ? 1.15 : 1.25, err ** (0.6 / 2));
      this.x = Math.min(this.ceiling, grid(this.x * f, step));
      this.state = 'adjust';
    } else {
      const f = err < 1 / 1.1 ? Math.sqrt(err) : Math.max(1 / 1.25, err ** (0.6 / 2));
      this.x = Math.max(step, grid(this.x * f, step));
      this.state = 'down';
    }
    this.apply();
    this.lastWrite = this.t;
  }

  statusText(): string {
    const m = this.last;
    const target = num(this.cfg.target_w);
    const p = m.v !== null && m.i !== null ? m.v * m.i : null;
    const ai = this.cfg.adjust === 'i';
    if (p === null) return `Waiting for readings of the supply; target ${target} W.`;
    switch (this.state) {
      case 'hold':
        return `Holding ${target} W: ${fix(m.v as number, 2)} V x ${fix(m.i as number, 3)} A = ${fix(p, 2)} W${(m.i as number) < I_FLOOR ? ' (approximate: the current is below what the supply measures reliably)' : ''}.`;
      case 'down':
        return `Adjusting down: ${fix(p, 2)} W, target ${target} W.`;
      case 'limited':
        return `The ${ai ? 'voltage' : 'current'} limit of ${num(this.fixed)}${ai ? ' V' : ' A'} holds the output: ${fix(p, 2)} W, below the target of ${target} W.`;
      case 'ceiling':
        return `At the ${ai ? 'current' : 'voltage'} ceiling of ${num(this.x)}${ai ? ' A: ' : ' V: '}${fix(p, 2)} W, below the target of ${target} W.`;
      case 'search':
        return `Searching: the current (${num(r2(m.i as number))} A) is below the ${num(I_FLOOR)} A the supply measures reliably; raising ${ai ? 'I.' : 'V.'}`;
      default:
        return `Adjusting: ${fix(p, 2)} W, target ${target} W.`;
    }
  }

  protected maxShown(): number | null {
    return this.cfg.duration_s > 0 ? this.cfg.duration_s : null;
  }

  protected powerInfo(): Run['power'] {
    const m = this.last;
    return { target_w: this.cfg.target_w, p_w: this.active && m.v !== null && m.i !== null ? Math.round(m.v * m.i * 100) / 100 : null, adjust: this.cfg.adjust };
  }
}

export type MockRun = MockProgramRun | MockPowerRun;

/** The check's answer for a program that passed reading and validation. */
export function programCheck(parsed: Parsed, caps: Caps, probe: boolean): RunCheck {
  const p = parsed.program as Program;
  const f = parsed.facts as Facts;
  const supply = supplyProblems(parsed.flat, caps);
  const envelope = { v_max: r2(f.vMax), i_max: r2(f.iMax), p_max: Math.round(f.pMax * 100) / 100 };
  const base = { program: p, max_duration_s: p.max_duration_s, rows_max: f.rows, envelope };
  if (supply.length) return { ok: false, message: `${supply[0]}${supply.length > 1 ? ` (${supply.length - 1} more ${supply.length === 2 ? 'problem' : 'problems'})` : ''}`, problems: supply, ...base };
  if (f.usesTemp && !probe) return { ok: false, message: 'A condition watches the probe temperature, but the supply reports no probe reading. Connect the probe, or remove the condition.', problems: [], ...base };
  return {
    ok: true,
    message: `"${p.name}": ${parsed.flat.length} ${parsed.flat.length === 1 ? 'step' : 'steps'}, up to ${num(f.vMax)} V and ${num(f.iMax)} A, at most ${dur(p.max_duration_s)}. At the end the output ${(p.end ?? 'off') === 'off' ? 'goes off.' : 'stays as the program leaves it.'}`,
    problems: [],
    ...base,
  };
}

export function refusedCheck(problems: string[], program: Program | null = null): RunCheck {
  return { ok: false, message: `${problems[0]}${problems.length > 1 ? ` (${problems.length - 1} more ${problems.length === 2 ? 'problem' : 'problems'})` : ''}`, problems, program, max_duration_s: null, rows_max: 0, envelope: null };
}

export function powerCheck(cfg: PowerConfig, probe: boolean): RunCheck {
  const ai = cfg.adjust === 'i';
  const env = { v_max: cfg.v_max, i_max: cfg.i_max, p_max: Math.round(cfg.v_max * cfg.i_max * 100) / 100 };
  if (cfg.abort_if.some((c) => c.what === 'temp') && !probe)
    return { ok: false, message: 'A condition watches the probe temperature, but the supply reports no probe reading. Connect the probe, or remove the condition.', problems: [], program: null, max_duration_s: cfg.duration_s || null, rows_max: 0, envelope: env };
  return {
    ok: true,
    message: `Constant power: ${num(cfg.target_w)} W, ${ai ? 'I up to ' : 'V up to '}${num(ai ? cfg.i_max : cfg.v_max)}${ai ? ' A with V at ' : ' V with I at '}${num(ai ? cfg.v_max : cfg.i_max)}${ai ? ' V.' : ' A.'}`,
    problems: [],
    program: null,
    max_duration_s: cfg.duration_s || null,
    rows_max: 0,
    envelope: env,
  };
}

// ------------------------------------------------------------------ auto-off

/** The auto-off watcher of manual mode (auto_off.h): it never owns the output, it only switches it
    off once, then disarms. */
export class MockAutoOff {
  state: AutoOff['state'] = 'disarmed';
  config: AutoOffConfig | null = null;
  private onSince: number | null = null;
  private onSinceUtc: string | null = null;
  private iBelowSince: number | null = null;
  ah = 0;
  wh = 0;
  missed = 0;
  rearmed = false;
  /** the setpoints when armed (for the re-arm after a reboot) */
  armedSetpoints: { v: number; i: number } | null = null;
  confirmLeftMs = 0;
  lastText = 'Auto-off is not armed.';
  events: AutoEvent[] = [];
  private blindSince: number | null = null;
  private warned = false;

  /** arm(): the config or the refusal sentence. */
  static read(raw: unknown, caps: Caps, wallMs: number | null): { cfg: AutoOffConfig } | { error: string } {
    if (!isObj(raw)) return { error: 'Choose at least one condition for the auto-off.' };
    const known = ['i_below_a', 'i_below_for_s', 'ah_above', 'wh_above', 'v_above', 'temp_above_c', 'at_utc', 'on_for_s'];
    for (const k of Object.keys(raw)) if (!known.includes(k)) return { error: `The field "${k}" is not known.` };
    const g = (k: string) => (raw[k] === undefined || raw[k] === null ? null : raw[k]);
    const c: AutoOffConfig = {};
    const iBelow = g('i_below_a');
    if (iBelow !== null) {
      if (!positive(iBelow) || iBelow > caps.iMax) return { error: `The current must be above 0 and at most ${num(caps.iMax)} A.` };
      const f = g('i_below_for_s');
      if (!isNum(f) || f < 1 || f > 86400) return { error: '"For" must be from 1 s to 24 h: the current is near 0 for a moment whenever the output comes on.' };
      c.i_below_a = iBelow;
      c.i_below_for_s = f;
    }
    for (const k of ['ah_above', 'wh_above'] as const) {
      const v = g(k);
      if (v === null) continue;
      if (!positive(v)) return { error: 'Ah and Wh must be above 0.' };
      c[k] = v;
    }
    const vA = g('v_above');
    if (vA !== null) {
      if (!positive(vA) || vA > caps.vMax * 1.1) return { error: `The voltage must be above 0 and at most ${num(caps.vMax * 1.1)} V.` };
      c.v_above = vA;
    }
    const tA = g('temp_above_c');
    if (tA !== null) {
      if (!isNum(tA) || tA < -40 || tA > 125) return { error: 'The temperature must be from -40 to 125 °C (what the probe can read).' };
      c.temp_above_c = tA;
    }
    const at = g('at_utc');
    if (at !== null) {
      if (wallMs === null) return { error: "The controller's clock is not set, so it cannot switch off at a time of day." };
      const ms = typeof at === 'string' ? Date.parse(at) : NaN;
      if (!Number.isFinite(ms)) return { error: '"at_utc" must be a time (ISO 8601).' };
      if (ms <= wallMs) return { error: 'That time has already passed.' };
      c.at_utc = new Date(ms).toISOString().replace(/\.\d+Z$/, 'Z');
    }
    const on = g('on_for_s');
    if (on !== null) {
      if (!isNum(on) || on < 1 || on > MAX_STEP_S) return { error: 'The time must be from 1 s to 30 days.' };
      c.on_for_s = on;
    }
    if (Object.keys(c).length === 0) return { error: 'Choose at least one condition for the auto-off.' };
    return { cfg: c };
  }

  /** Arms, or changes the conditions. A change while watching (the output on, manual) keeps the
      time on and the Ah/Wh so far; only the conditions change (as the firmware). */
  arm(cfg: AutoOffConfig, sp: { v: number; i: number }): void {
    const keep = this.state === 'watching' && this.onSince !== null;
    this.config = cfg;
    this.rearmed = false;
    if (keep) {
      this.iBelowSince = null;
    } else {
      this.state = 'armed';
      this.resetCount();
    }
    this.armedSetpoints = sp;
    this.warned = false;
    this.blindSince = null;
  }

  disarm(): void {
    // the off of one that already fired still finishes, with its config (as the firmware)
    if (this.state === 'off_sent') return;
    this.state = 'disarmed';
    this.config = null;
    this.rearmed = false;
    this.resetCount();
  }

  private resetCount(): void {
    this.onSince = null;
    this.onSinceUtc = null;
    this.iBelowSince = null;
    this.ah = 0;
    this.wh = 0;
    this.missed = 0;
  }

  /** One tick of h seconds (real time: auto-off runs at the supply's own pace). */
  tick(h: number, m: AutoMeas, manual: boolean, wallMs: number | null, utc: string | null, tMs: number): 'fire' | null {
    if (this.state === 'disarmed' || this.state === 'off_sent' || !this.config) return null;
    if (!manual) {
      this.state = 'paused';
      this.resetCount();
      return null;
    }
    const c = this.config;
    const seen = m.on !== null && m.v !== null && m.i !== null;
    if (!seen) {
      if (this.blindSince === null) this.blindSince = tMs;
      if (!this.warned && tMs - this.blindSince >= 10000) {
        this.warned = true;
        this.events.push({ level: 'warning', name: 'autooff_warning', text: 'Auto-off has no readings from the supply. Its current, energy, voltage and temperature conditions wait for readings; its timer and clock time still switch off.' });
      }
      if (this.onSince !== null) this.missed += h;
    } else this.blindSince = null;
    if (seen && !m.on) {
      this.state = 'armed';
      this.resetCount();
    } else if (seen && m.on) {
      if (this.onSince === null) {
        this.onSince = tMs;
        this.onSinceUtc = utc;
      }
      this.state = 'watching';
      this.ah += ((m.i as number) * h) / 3600;
      this.wh += ((m.v as number) * (m.i as number) * h) / 3600;
    }
    let why: string | null = null;
    const onS = this.onSince === null ? null : (tMs - this.onSince) / 1000;
    if (isNum(c.on_for_s) && onS !== null && onS >= c.on_for_s) why = `The output was on for ${dur(c.on_for_s)}, the time set`;
    else if (c.at_utc && wallMs !== null && wallMs >= Date.parse(c.at_utc)) why = 'The switch-off time set was reached';
    else if (seen && m.on && isNum(c.v_above) && (m.v as number) > c.v_above) why = `The voltage was ${num(r2(m.v as number))} V, above the ${num(c.v_above)} V set`;
    else if (isNum(c.temp_above_c) && m.temp !== null && m.temp > c.temp_above_c) why = `The probe read ${num(m.temp)} °C, above the ${num(c.temp_above_c)} °C set`;
    else if (isNum(c.ah_above) && this.ah > c.ah_above) why = `${fix(this.ah, 3)} Ah went out since the output came on, more than the ${num(c.ah_above)} Ah set`;
    else if (isNum(c.wh_above) && this.wh > c.wh_above) why = `${fix(this.wh, 2)} Wh went out since the output came on, more than the ${num(c.wh_above)} Wh set`;
    else if (isNum(c.i_below_a) && seen && m.on) {
      if ((m.i as number) < c.i_below_a) {
        if (this.iBelowSince === null) this.iBelowSince = tMs;
        if ((tMs - this.iBelowSince) / 1000 >= (c.i_below_for_s ?? 1)) why = `The current stayed below ${num(c.i_below_a)} A for ${dur(c.i_below_for_s ?? 1)} (last ${num(r2(m.i as number))} A)`;
      } else this.iBelowSince = null;
    }
    if (!why) return null;
    this.lastText = `${why}; the output was switched off.`;
    this.events.push({ level: 'info', name: 'autooff_fired', text: this.lastText });
    this.state = 'off_sent';
    return 'fire';
  }

  /** The off was read back: done, disarmed. */
  confirmed(): void {
    if (this.state !== 'off_sent') return;
    this.state = 'disarmed';
    this.config = null;
    this.rearmed = false;
  }

  toAutoOff(tMs: number): AutoOff {
    const onS = this.onSince === null ? null : (tMs - this.onSince) / 1000;
    let text: string;
    if (this.state === 'disarmed') text = this.lastText;
    else if (this.state === 'off_sent') text = `${this.lastText.replace(/; the output was switched off\.$/, '')}: switching the output off, waiting for the supply to confirm.`;
    else if (this.state === 'paused') text = 'Paused: a program, constant power or a charge owns the output (they have their own conditions). Counting starts again once the output is manual and on.';
    else if (this.state === 'armed') text = 'Armed: watching starts when the output comes on.';
    else text = `Watching: on for ${dur(onS ?? 0)}, ${fix(this.ah, 3)} Ah, ${fix(this.wh, 2)} Wh${this.missed > 0 ? ` (${dur(this.missed)} without readings not counted)` : ''}.`;
    return {
      state: this.state,
      config: this.config,
      text,
      on_since_utc: this.onSinceUtc,
      ah: this.onSince === null ? null : Math.round(this.ah * 1e4) / 1e4,
      wh: this.onSince === null ? null : Math.round(this.wh * 1e3) / 1e3,
      missed_ms: Math.round(this.missed * 1000),
      rearmed: this.rearmed,
    };
  }
}
