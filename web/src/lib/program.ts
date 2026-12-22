/* Automation, the logic the screen needs without React: the program's steps as a tree that the
   editor changes (add, remove, move, nested repeats), step numbers as the controller counts them,
   each step and condition in words, which step a problem sentence names, the end of a run in
   words, the sweep's points, the result table's columns, and the CSV file name. The format and
   the rules are docs/spec/automation.md; the words follow the firmware's sentences. */
import type { AutoEnd, Condition, Program, Quantity, Run, RunResults, Step, StepKind } from '../api/types';
import { DASH, isNum } from './format';

// ------------------------------------------------------------------ durations

/** A duration as the controller writes it (TextBuf::dur_ms): "45 s" below 2 min, "12 min" below
    2 h, then "2 h 05 min". Fractions of a second below 10 s are kept ("0.5 s"). */
export function fmtSec(s: number | null | undefined): string {
  if (!isNum(s) || s < 0) return DASH;
  if (s < 10 && Math.round(s) !== s) return `${Number(s.toFixed(2))} s`;
  const sec = Math.round(s);
  if (sec < 120) return `${sec} s`;
  const min = Math.round(sec / 60);
  if (min < 120) return `${min} min`;
  return `${Math.floor(min / 60)} h ${String(min % 60).padStart(2, '0')} min`;
}

export type TimeUnit = 's' | 'min' | 'h';
export const UNIT_S: Record<TimeUnit, number> = { s: 1, min: 60, h: 3600 };

/** The largest unit that shows a duration as a whole number: 600 s → 10 min, 90 s → 90 s. */
export function bestUnit(s: number): TimeUnit {
  if (s >= 3600 && s % 3600 === 0) return 'h';
  if (s >= 60 && s % 60 === 0) return 'min';
  return 's';
}

/** A field's text as a number; null when it is empty or not a number. */
export function numOf(text: string): number | null {
  const t = text.trim().replace(',', '.');
  if (t === '') return null;
  const v = Number(t);
  return Number.isFinite(v) ? v : null;
}

/** A request or program that holds NaN: a field whose text is not a number (never sent). */
export function hasNaN(v: unknown): boolean {
  if (typeof v === 'number') return Number.isNaN(v);
  if (Array.isArray(v)) return v.some(hasNaN);
  if (v && typeof v === 'object') return Object.values(v).some(hasNaN);
  return false;
}

/** A number as a person writes it in a field: 12, 0.25, 1e-6 kept short. */
export function numText(v: number | null | undefined): string {
  return isNum(v) ? String(Number(v.toPrecision(10))) : '';
}

// ------------------------------------------------------------------ words

export const KIND_TEXT: Record<StepKind, string> = {
  set: 'Set',
  ramp: 'Ramp',
  hold: 'Hold',
  wait_until: 'Wait until',
  repeat: 'Repeat',
  measure: 'Measure',
};

/** What each kind does, for the "add a step" menu. */
export const KIND_HINT: Record<StepKind, string> = {
  set: 'Voltage, current limit and/or output, at once.',
  ramp: 'Move the voltage (or the current) to a target, at a rate or over a time.',
  hold: 'Wait a time.',
  wait_until: 'Wait until a condition holds, at most a timeout.',
  repeat: 'Run a block of steps several times.',
  measure: 'Settle, then average readings into a row of the result table.',
};

export const QUANTITY_TEXT: Record<Quantity, string> = {
  v: 'the voltage',
  i: 'the current',
  p: 'the power',
  temp: 'the probe temperature',
  temp_int: 'the supply’s internal temperature',
  ah: 'the charge counted',
  wh: 'the energy counted',
  mode: 'the supply’s mode',
};

/** Short names for a choice list. */
export const QUANTITY_SHORT: Record<Quantity, string> = {
  v: 'Voltage (V)',
  i: 'Current (A)',
  p: 'Power (W)',
  temp: 'Probe temperature (°C)',
  temp_int: 'Internal temperature (°C)',
  ah: 'Charge counted (Ah)',
  wh: 'Energy counted (Wh)',
  mode: 'Mode (CC or CV)',
};

export const QUANTITY_UNIT: Record<Quantity, string> = { v: 'V', i: 'A', p: 'W', temp: '°C', temp_int: '°C', ah: 'Ah', wh: 'Wh', mode: '' };

const n = (v: number) => String(Number(v.toPrecision(6)));

/** Which of two fields that exclude each other is meant: the second when it is present and the
    first is not. A field emptied by the user is null (still present), so emptying the value never
    switches the choice; only the choice itself does (it removes the other field). */
function second(first: unknown, other: unknown): boolean {
  return first === undefined ? other !== undefined : first === null && isNum(other);
}
/** A ramp of the current (else of the voltage). */
export const rampOfI = (r: { v?: number | null; i?: number | null }) => second(r.v, r.i);
/** A ramp at a rate (else over a time). */
export const rampByRate = (r: { time_s?: number | null; rate?: number | null }) => second(r.time_s, r.rate);
/** A condition "below" (else "above"; a mode condition is neither). */
export const condBelow = (c: Condition) => c.what !== 'mode' && second(c.above, c.below);

/** "the current below 0.05 A for 30 s", as the firmware's describe_condition(). */
export function conditionText(c: Condition): string {
  let t: string;
  if (c.what === 'mode') t = c.is === 'cv' ? 'the supply in constant voltage (CV)' : 'the supply in constant current (CC)';
  else {
    const above = !condBelow(c);
    const v = above ? c.above : c.below;
    t = `${QUANTITY_TEXT[c.what] ?? c.what} ${above ? 'above' : 'below'} ${isNum(v) ? `${n(v)} ${QUANTITY_UNIT[c.what]}` : '?'}`;
  }
  if (isNum(c.for_s) && c.for_s > 0) t += ` for ${fmtSec(c.for_s)}`;
  return t;
}

export function stepKind(s: Step): StepKind {
  return Object.keys(s)[0] as StepKind;
}

/** A step in words: "Set 12 V, 1.5 A, output on", "Ramp the voltage to 12 V over 5 s". */
export function stepText(s: Step): string {
  if ('set' in s) {
    const b = s.set;
    const parts = [isNum(b.v) ? `${n(b.v)} V` : null, isNum(b.i) ? `${n(b.i)} A` : null, b.on === true ? 'output on' : b.on === false ? 'output off' : null].filter(Boolean);
    return parts.length ? `Set ${parts.join(', ')}` : 'Set (nothing chosen)';
  }
  if ('ramp' in s) {
    const r = s.ramp;
    const ofI = rampOfI(r);
    const to = ofI ? r.i : r.v;
    const unit = ofI ? 'A' : 'V';
    const how = rampByRate(r) ? (isNum(r.rate) ? `at ${n(r.rate)} ${unit}/s` : '(no rate)') : isNum(r.time_s) ? `over ${fmtSec(r.time_s)}` : '(no time)';
    return `Ramp ${ofI ? 'the current' : 'the voltage'} to ${isNum(to) ? n(to) : '?'} ${unit} ${how}`;
  }
  if ('hold' in s) return `Hold ${fmtSec(s.hold.time_s)}`;
  if ('wait_until' in s) {
    const w = s.wait_until;
    return `Wait until ${conditionText(w)}, at most ${fmtSec(w.timeout_s)}; then ${w.on_timeout === 'next' ? 'go on with a warning' : 'stop the program'}`;
  }
  if ('repeat' in s) return `Repeat ${s.repeat.times} ${s.repeat.times === 1 ? 'time' : 'times'}`;
  if ('measure' in s) {
    const m = s.measure;
    const settle = isNum(m.settle_s) ? m.settle_s : 0.5;
    const k = isNum(m.samples) ? m.samples : 3;
    return `Measure: settle ${fmtSec(settle)}, average ${k} ${k === 1 ? 'reading' : 'readings'}`;
  }
  return 'Unknown step';
}

/** A new step of a kind, with values that pass the controller's check where they can. */
export function newStep(kind: StepKind): Step {
  switch (kind) {
    case 'set':
      return { set: { v: 5, i: 1, on: true } };
    case 'ramp':
      return { ramp: { v: 12, time_s: 5 } };
    case 'hold':
      return { hold: { time_s: 10 } };
    case 'wait_until':
      return { wait_until: { what: 'i', below: 0.2, for_s: 5, timeout_s: 600, on_timeout: 'abort' } };
    case 'repeat':
      return { repeat: { times: 2, steps: [{ hold: { time_s: 10 } }] } };
    case 'measure':
      return { measure: { settle_s: 0.5, samples: 3 } };
  }
}

// ------------------------------------------------------------------ the step tree

/** A place in the tree: the index in the top list, then in each repeat's block. */
export type StepPath = number[];

export interface FlatStep {
  path: StepPath;
  depth: number;
  /** the controller's step number: every step in reading order, repeats included, from 1 */
  num: number;
  step: Step;
  kind: StepKind;
}

/** Every step in reading order with the number the controller's messages use. */
export function flatten(steps: Step[]): FlatStep[] {
  const out: FlatStep[] = [];
  // Tolerant of a malformed draft (a hand-written JSON view): an entry that is not an object of
  // one step is skipped, and so is a repeat without a list of steps, instead of throwing.
  const walk = (list: unknown, base: StepPath) => {
    if (!Array.isArray(list)) return;
    list.forEach((s: unknown, k) => {
      if (typeof s !== 'object' || s === null || Array.isArray(s) || Object.keys(s).length !== 1) return;
      const step = s as Step;
      const path = [...base, k];
      out.push({ path, depth: base.length, num: out.length + 1, step, kind: stepKind(step) });
      if ('repeat' in step && typeof step.repeat === 'object' && step.repeat !== null) walk(step.repeat.steps, path);
    });
  };
  walk(steps, []);
  return out;
}

export const samePath = (a: StepPath, b: StepPath) => a.length === b.length && a.every((x, k) => x === b[k]);

/** The list a path's step is in, rebuilt (immutably) by `f`. */
function editList(steps: Step[], parent: StepPath, f: (list: Step[]) => Step[]): Step[] {
  if (!parent.length) return f(steps);
  const [k, ...rest] = parent;
  return steps.map((s, j) => (j === k && 'repeat' in s ? { repeat: { ...s.repeat, steps: editList(s.repeat.steps, rest, f) } } : s));
}

export function stepAt(steps: Step[], path: StepPath): Step | null {
  let list = steps;
  let s: Step | null = null;
  for (let d = 0; d < path.length; d++) {
    s = list[path[d]] ?? null;
    if (!s) return null;
    if (d < path.length - 1) {
      if (!('repeat' in s)) return null;
      list = s.repeat.steps;
    }
  }
  return s;
}

export function replaceStep(steps: Step[], path: StepPath, step: Step): Step[] {
  const k = path[path.length - 1];
  return editList(steps, path.slice(0, -1), (l) => l.map((s, j) => (j === k ? step : s)));
}

export function removeStep(steps: Step[], path: StepPath): Step[] {
  const k = path[path.length - 1];
  return editList(steps, path.slice(0, -1), (l) => l.filter((_, j) => j !== k));
}

/** Inserts into the list `parent` (the top list: []) at `index`. */
export function insertStep(steps: Step[], parent: StepPath, index: number, step: Step): Step[] {
  return editList(steps, parent, (l) => [...l.slice(0, index), step, ...l.slice(index)]);
}

/** Moves a step up (-1) or down (+1) within its list; unchanged at either end. */
export function moveStep(steps: Step[], path: StepPath, dir: -1 | 1): Step[] {
  const k = path[path.length - 1];
  const j = k + dir;
  return editList(steps, path.slice(0, -1), (l) => {
    if (j < 0 || j >= l.length) return l;
    const c = [...l];
    [c[k], c[j]] = [c[j], c[k]];
    return c;
  });
}

/** The path of a step after moveStep (for keeping the selection on it). */
export function movedPath(path: StepPath, dir: -1 | 1, listLength: number): StepPath {
  const k = path[path.length - 1] + dir;
  if (k < 0 || k >= listLength) return path;
  return [...path.slice(0, -1), k];
}

/** The length of the list a path's step is in. */
export function siblings(steps: Step[], path: StepPath): number {
  if (path.length === 1) return steps.length;
  const p = stepAt(steps, path.slice(0, -1));
  return p && 'repeat' in p ? p.repeat.steps.length : 0;
}

/** How deep repeats nest (0: none). The controller allows 4. */
export function repeatDepth(steps: Step[]): number {
  let max = 0;
  for (const f of flatten(steps)) if (f.kind === 'repeat') max = Math.max(max, f.depth + 1);
  return max;
}

export const MAX_STEPS = 256;
export const MAX_REPEAT_DEPTH = 4;
export const MAX_SAVED = 32;

// ------------------------------------------------------------------ problems at their step

export type ProblemPlace = { at: 'step'; num: number } | { at: 'abort_if' | 'stop_if'; index: number } | { at: 'program' };

/** Which part a problem sentence names: "Step 3 (ramp): …" (the controller's step numbers),
    "steps[1].repeat.steps[0].ramp: …" (a JSON path, from reading the JSON), "abort_if[0]…", or the
    program as a whole. */
export function problemPlace(text: string, steps: Step[]): ProblemPlace {
  let m = /^Step (\d+)\b/.exec(text);
  if (m) return { at: 'step', num: Number(m[1]) };
  m = /^steps((?:\[\d+\](?:\.repeat\.steps)?)+)/.exec(text);
  if (m) {
    const path = [...m[1].matchAll(/\[(\d+)\]/g)].map((x) => Number(x[1]));
    const f = flatten(steps).find((x) => samePath(x.path, path));
    if (f) return { at: 'step', num: f.num };
  }
  m = /^(abort_if|stop_if)\[(\d+)\]/.exec(text);
  if (m) return { at: m[1] as 'abort_if' | 'stop_if', index: Number(m[2]) };
  return { at: 'program' };
}

/** The problems grouped by where they belong. */
export function groupProblems(problems: string[], steps: Step[]): { steps: Map<number, string[]>; abort_if: Map<number, string[]>; stop_if: Map<number, string[]>; program: string[] } {
  const g = { steps: new Map<number, string[]>(), abort_if: new Map<number, string[]>(), stop_if: new Map<number, string[]>(), program: [] as string[] };
  const add = (m: Map<number, string[]>, k: number, t: string) => m.set(k, [...(m.get(k) ?? []), t]);
  for (const t of problems) {
    const p = problemPlace(t, steps);
    if (p.at === 'step') add(g.steps, p.num, t);
    else if (p.at === 'program') g.program.push(t);
    else add(g[p.at], p.index, t);
  }
  return g;
}

/** The problem without the place at its start, for showing it at its step. */
export function problemBody(text: string): string {
  return text.replace(/^Step \d+ \([a-z_]+\): /, '').replace(/^steps(\[\d+\](\.repeat\.steps)?)+\.?[a-z_]*(\.[a-z_]+)?: /, '');
}

// ------------------------------------------------------------------ the end of a run

/** What an end means, in plain words with what to do (the run's own sentence says the details). */
export const END_TEXT: Record<AutoEnd, string> = {
  finished: 'it ran to its end',
  stop_condition: 'a stop condition was met (for a sweep: the device reached the limit, the result is complete)',
  stop: 'it was stopped (STOP, Stop, or the output switched off)',
  abort_condition: 'an abort condition was met. Check the device under test',
  wait_timeout: 'a “wait until” did not happen in time',
  max_duration: 'it took longer than its maximum duration',
  link_lost: 'the supply stopped answering. Check the cable to the supply; if it does not answer, switch it off at the supply',
  probe_lost: 'the temperature probe stopped reporting, so a condition on it could not be watched',
  front_panel: 'someone changed the supply on its front panel',
  output_off: 'the output went off without a command (at the supply, or by its own cut-off)',
  protection: 'the supply’s own protection (OVP, OCP or over-temperature) tripped',
  external: 'the supply did not hold what was set, or a setpoint was refused',
  reboot: 'the controller restarted. Runs never continue after a restart; the output was switched off',
  no_load: 'there was no load, or it needs less current than the supply can measure (0.15 A)',
};

export function endWords(r: Pick<Run, 'outcome' | 'end'>): string {
  const why = r.end ? (END_TEXT[r.end] ?? r.end) : null;
  if (r.outcome === 'done') return why ? `Done: ${why}.` : 'Done.';
  if (r.outcome === 'aborted') return why ? `Stopped: ${why}.` : 'Stopped.';
  return '';
}

/** A run that ended: done, or aborted (a warning for STOP, an alarm otherwise). */
export function endClass(r: Pick<Run, 'outcome' | 'end'>): 'ok' | 'warn' | 'bad' {
  if (r.outcome === 'done') return 'ok';
  return r.end === 'stop' ? 'warn' : 'bad';
}

/** A key for a run: its kind, what it runs and its name. Not its start time: that is null until
    the clock is set. Two runs of the same program share it, so a new run clears what belonged to
    the last one (store/automation.ts, watchRun). */
export function runKey(r: Pick<Run, 'kind' | 'name' | 'program_id' | 'id'> | null): string {
  if (!r) return '';
  // the run's id tells two starts of the same program apart (older firmware has none)
  return `${r.kind}:${r.program_id ?? ''}:${r.name}${typeof r.id === 'number' ? `#${r.id}` : ''}`;
}

export const isActive = (r: Pick<Run, 'outcome'> | null | undefined) => !!r && (r.outcome === 'running' || r.outcome === 'finishing' || r.outcome === 'ending');

// ------------------------------------------------------------------ sweeps and results

/** The points of a sweep as build_sweep() makes them: from, from ± step …, and `to` itself when
    the step does not land on it. Null when a field is missing or the step is not above 0. */
export function sweepPoints(from: number | null, to: number | null, step: number | null): number[] | null {
  if (!isNum(from) || !isNum(to) || !isNum(step) || !(step > 0)) return null;
  const span = Math.abs(to - from);
  const exact = span / step;
  if (exact > 10000) return [];
  const whole = Math.floor(exact + 1e-6);
  const tail = exact - whole > 1e-3;
  const dir = to >= from ? 1 : -1;
  const pts: number[] = [];
  for (let k = 0; k <= whole; k++) pts.push(Math.round((from + dir * step * k) * 1e4) / 1e4);
  if (tail) pts.push(to);
  return pts;
}

export const MAX_SWEEP_POINTS = 128;

/** The result table's columns (GET /api/run/results) in words, with their unit and decimals. */
export const COLUMN_INFO: Record<string, { label: string; unit: string; digits: number }> = {
  t_s: { label: 'Time', unit: 's', digits: 1 },
  step: { label: 'Step', unit: '', digits: 0 },
  v_set: { label: 'V set', unit: 'V', digits: 2 },
  i_set: { label: 'I set', unit: 'A', digits: 3 },
  v: { label: 'Voltage', unit: 'V', digits: 3 },
  i: { label: 'Current', unit: 'A', digits: 3 },
  p: { label: 'Power', unit: 'W', digits: 3 },
  samples: { label: 'Readings', unit: '', digits: 0 },
  cc: { label: 'CC', unit: '', digits: 0 },
  at_stop: { label: 'At the stop', unit: '', digits: 0 },
};

/** A cell for the table: numbers with the column's decimals, yes/no, a dash for missing. */
export function cellText(col: string, v: number | boolean | null | undefined): string {
  if (typeof v === 'boolean') return v ? 'yes' : '';
  if (!isNum(v)) return DASH;
  const info = COLUMN_INFO[col];
  return info ? v.toFixed(info.digits) : String(v);
}

export interface XyChoice {
  key: string;
  label: string;
  x: string;
  y: string;
}

/** The X–Y views of a result table: current over voltage (the I–V curve), and the swept setpoint
    against the measured value. Only views whose columns are there. */
export function xyChoices(res: Pick<RunResults, 'columns' | 'rows'>): XyChoice[] {
  const has = (c: string) => res.columns.includes(c);
  const out: XyChoice[] = [];
  if (has('v') && has('i')) out.push({ key: 'iv', label: 'Current over voltage', x: 'v', y: 'i' });
  // the swept one is the setpoint that changes from row to row
  const varies = (c: string) => {
    const k = res.columns.indexOf(c);
    if (k < 0) return false;
    const vals = new Set(res.rows.map((r) => r[k]).filter(isNum));
    return vals.size > 1;
  };
  if (has('v_set') && has('v') && varies('v_set')) out.push({ key: 'vset', label: 'V set → V measured', x: 'v_set', y: 'v' });
  if (has('i_set') && has('i') && varies('i_set')) out.push({ key: 'iset', label: 'I set → I measured', x: 'i_set', y: 'i' });
  if (has('v') && has('p')) out.push({ key: 'pv', label: 'Power over voltage', x: 'v', y: 'p' });
  return out;
}

/** The points of one view: rows with both values present (missing is skipped, never 0). */
export function xyPoints(res: Pick<RunResults, 'columns' | 'rows'>, x: string, y: string): { x: number; y: number; stop: boolean }[] {
  const kx = res.columns.indexOf(x);
  const ky = res.columns.indexOf(y);
  const ks = res.columns.indexOf('at_stop');
  if (kx < 0 || ky < 0) return [];
  const out: { x: number; y: number; stop: boolean }[] = [];
  for (const r of res.rows) {
    const a = r[kx];
    const b = r[ky];
    if (isNum(a) && isNum(b)) out.push({ x: a, y: b, stop: ks >= 0 && r[ks] === true });
  }
  return out;
}

// ------------------------------------------------------------------ the program as a whole

/** A program with every list present, for the editor. */
export function editable(p: Program): Program {
  return { ...p, format: 1, notes: p.notes ?? '', end: p.end ?? 'off', abort_if: p.abort_if ?? [], stop_if: p.stop_if ?? [], steps: p.steps ?? [] };
}

/** A copy to edit: "(copy)" after the name, within 63 bytes. */
export function copyOf(p: Program): Program {
  return editable({ ...p, name: copyName(p.name) });
}

/** `<name> (copy)` within 63 bytes: the name is shortened one character (code point) at a time,
    never inside a character, with "…" where it was cut. Always ends: the kept part only shrinks. */
export function copyName(name: string): string {
  const fits = (t: string) => new TextEncoder().encode(t).length <= 63;
  const full = `${name} (copy)`;
  if (fits(full)) return full;
  const chars = Array.from(name);
  for (let keep = chars.length - 1; keep > 0; keep--) {
    const t = `${chars.slice(0, keep).join('')}… (copy)`;
    if (fits(t)) return t;
  }
  return '… (copy)';
}

const KIND_NAMES = ['set', 'ramp', 'hold', 'wait_until', 'repeat', 'measure'] as const;

const isObj = (v: unknown): v is Record<string, unknown> => typeof v === 'object' && v !== null && !Array.isArray(v);

/** Why a draft from the JSON view cannot be shown as steps, or null when it can: every step is
    an object with exactly one known kind whose body is an object, a repeat holds a list of such
    steps, and abort_if / stop_if are lists of objects. The values themselves are the
    controller's to check. */
export function draftShapeError(p: unknown): string | null {
  if (!isObj(p)) return 'The program must be a JSON object.';
  const steps = (list: unknown, path: string): string | null => {
    if (!Array.isArray(list)) return `"${path}" must be a list of steps.`;
    for (let k = 0; k < list.length; k++) {
      const s: unknown = list[k];
      const at = `${path}[${k}]`;
      if (!isObj(s) || Object.keys(s).length !== 1) return `${at} must be an object with one step kind.`;
      const kind = Object.keys(s)[0];
      if (!(KIND_NAMES as readonly string[]).includes(kind)) return `${at}: "${kind}" is not a step kind (set, ramp, hold, wait_until, repeat or measure).`;
      const body = s[kind];
      if (!isObj(body)) return `${at}.${kind} must be an object.`;
      if (kind === 'repeat') {
        const e = steps(body.steps, `${at}.repeat.steps`);
        if (e) return e;
      }
    }
    return null;
  };
  const e = steps(p.steps, 'steps');
  if (e) return e;
  for (const key of ['abort_if', 'stop_if'] as const) {
    const v = p[key];
    if (v === undefined || v === null) continue;
    if (!Array.isArray(v) || v.some((c) => !isObj(c))) return `"${key}" must be a list of conditions (objects).`;
  }
  return null;
}

/** A new program: switch on at 5 V / 1 A, hold 10 s, off. */
export function blankProgram(): Program {
  return { format: 1, name: 'New program', notes: '', max_duration_s: 60, end: 'off', abort_if: [], stop_if: [], steps: [{ set: { v: 5, i: 1, on: true } }, { hold: { time_s: 10 } }] };
}

/** The program's steps that take a known time (holds, ramps over a time, settling and 0.12 s per
    sample), repeats counted; waits and ramps at a rate are not known here. For a hint only:
    the controller's check has the last word. */
export function knownDuration(steps: Step[]): number {
  let t = 0;
  for (const s of steps) {
    if ('hold' in s) t += s.hold.time_s || 0;
    else if ('ramp' in s && isNum(s.ramp.time_s)) t += s.ramp.time_s;
    else if ('measure' in s) t += (isNum(s.measure.settle_s) ? s.measure.settle_s : 0.5) + 0.12 * (isNum(s.measure.samples) ? s.measure.samples : 3);
    else if ('repeat' in s) t += (s.repeat.times || 0) * knownDuration(s.repeat.steps ?? []);
  }
  return t;
}

/** "Step 4 of 12 · hold · pass 3 of 10" for a running program. */
export function stepLine(r: Pick<Run, 'step'>): string | null {
  const s = r.step;
  if (!s) return null;
  const parts = [`Step ${s.index + 1} of ${s.count}`, KIND_TEXT[s.kind]?.toLowerCase() ?? s.kind, ...s.repeat.map((x) => `pass ${x.pass} of ${x.times}`)];
  return parts.join(' · ');
}

/** The UTF-8 length (the controller stores 63 bytes of name). */
export const utf8Len = (s: string) => new TextEncoder().encode(s).length;
