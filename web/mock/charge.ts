/* The mock's battery charging: the built-in profiles with their defaults filled in, a small
   battery model for the simulated supply, the pre-check and a charge engine that follows the
   phases of each method (docs/spec/charging.md):

     cccv:    check → [precharge] → cc → cv → done
     lead:    check → cc (bulk) → cv (absorption) → [equalize] → float (until stopped) | done
     nickel:  check → cc → [top-off] → [trickle (until stopped)] | done
     stages:  check → stage 1 → stage 2 → … → done

   It is believable, not exact: the firmware's engine (src/core/charger) is the reference, and the
   sentences follow it where the UI shows them. Time is "battery time": the device runs it faster
   (chargeSpeed) so a charge of hours takes seconds in the browser tests.

   Pure TypeScript without Node or browser APIs, like device.ts. */
import type { AbortReason, Battery, Charge, ChargeCheck, ChargeOptions, ChargePhase, ChargeSession, DoneReason, EventLevel, Profile, ProfileStage } from '../src/api/types';

// ------------------------------------------------------------------ the supply (RD6024)
export const V_STEP = 0.01;
export const I_STEP = 0.01;
/** currents below this are not measured reliably (SupplyCaps::i_floor) */
export const I_FLOOR = 0.15;
const vAcc = (v: number) => Math.abs(v) * 0.003 + 0.03;

const isNum = (v: unknown): v is number => typeof v === 'number' && Number.isFinite(v);
/** "12.5", "12", "0.25": a number as a person writes it (TextBuf::n) */
export const num = (v: number) => String(Number(v.toFixed(3)));
/** fixed decimals (TextBuf::f) */
const f2 = (v: number) => v.toFixed(2);
const roundDown = (v: number, step: number) => Math.floor(v / step + 1e-3) * step;
const roundUp = (v: number, step: number) => Math.ceil(v / step - 1e-3) * step;
/** "45 s", "12 min", "3 h 05 min" (TextBuf::dur_ms) */
export function durMs(ms: number): string {
  const sec = Math.round(Math.max(0, ms) / 1000);
  if (sec < 120) return `${sec} s`;
  const min = Math.floor((sec + 30) / 60);
  if (min < 120) return `${min} min`;
  return `${Math.floor(min / 60)} h ${String(min % 60).padStart(2, '0')} min`;
}

// ------------------------------------------------------------------ profiles

type Raw = Record<string, unknown>;
const obj = (v: unknown): Raw => (v && typeof v === 'object' ? (v as Raw) : {});
const orNull = (v: unknown): number | null => (isNum(v) ? v : null);

/** A profile file with every default filled in (docs/spec/charging.md, Format), as GET
    /api/charge/profiles gives it. */
export function fillProfile(raw: unknown): Profile {
  const r = obj(raw);
  const cur = obj(r.current);
  const lim = obj(r.limits);
  const p: Profile = {
    format: Number(r.format ?? 1),
    id: String(r.id),
    name: String(r.name),
    family: r.family as Profile['family'],
    chemistry: String(r.chemistry),
    method: r.method as Profile['method'],
    notes: typeof r.notes === 'string' ? r.notes : '',
    sources: Array.isArray(r.sources) ? r.sources.map(String) : [],
    cell: r.cell as Profile['cell'],
    current: { charge_c: Number(cur.charge_c), max_c: Number(cur.max_c), max_a: orNull(cur.max_a) },
    limits: {
      temp_min_c: Number(lim.temp_min_c),
      temp_max_c: Number(lim.temp_max_c),
      temp_rise_abort_c_per_min: orNull(lim.temp_rise_abort_c_per_min),
      max_time_s: Number(lim.max_time_s),
      timer_factor: orNull(lim.timer_factor),
      max_ah_factor: Number(lim.max_ah_factor),
      coulomb_eff: isNum(lim.coulomb_eff) ? lim.coulomb_eff : 1,
    },
    ocv: (r.ocv as [number, number][]) ?? [],
    builtin: true,
  };
  if (p.method === 'cccv') {
    const c = obj(r.cccv);
    const pre = c.precharge ? obj(c.precharge) : null;
    p.cccv = { v_cell: Number(c.v_cell), term_c: Number(c.term_c), precharge: pre ? { below_v: Number(pre.below_v), c: Number(pre.c), max_s: Number(pre.max_s) } : null, storage_v: orNull(c.storage_v) };
  } else if (p.method === 'lead') {
    const l = obj(r.lead);
    const eq = l.equalize ? obj(l.equalize) : null;
    p.lead = {
      absorption_v: Number(l.absorption_v),
      absorption_end_c: Number(l.absorption_end_c),
      absorption_max_s: Number(l.absorption_max_s),
      float_v: Number(l.float_v),
      float_c: Number(l.float_c),
      tc_v_per_c: Number(l.tc_v_per_c),
      tc_ref_c: isNum(l.tc_ref_c) ? l.tc_ref_c : 25,
      tc_min_c: isNum(l.tc_min_c) ? l.tc_min_c : 0,
      tc_max_c: isNum(l.tc_max_c) ? l.tc_max_c : 40,
      equalize_allowed: l.equalize_allowed === true,
      equalize: eq ? { v_cell: Number(eq.v_cell), c: Number(eq.c), max_s: Number(eq.max_s) } : null,
    };
  } else if (p.method === 'nickel') {
    const k = obj(r.nickel);
    const top = k.top_off ? obj(k.top_off) : null;
    p.nickel = {
      v_cap: Number(k.v_cap),
      minus_dv_v: orNull(k.minus_dv_v),
      holdoff_s: isNum(k.holdoff_s) ? k.holdoff_s : 300,
      plateau_v: orNull(k.plateau_v),
      plateau_s: isNum(k.plateau_s) ? k.plateau_s : 600,
      dtdt_c_per_min: orNull(k.dtdt_c_per_min),
      top_off: top ? { c: Number(top.c), time_s: Number(top.time_s) } : null,
      trickle_c: orNull(k.trickle_c),
      probe_required_above_c: isNum(k.probe_required_above_c) ? k.probe_required_above_c : 0.1,
    };
  } else if (p.method === 'stages') {
    p.stages = (Array.isArray(r.stages) ? r.stages : []).map((x): ProfileStage => {
      const s = obj(x);
      return {
        name: typeof s.name === 'string' ? s.name : null,
        kind: s.kind as ProfileStage['kind'],
        v_cell: Number(s.v_cell),
        c: orNull(s.c),
        a: orNull(s.a),
        end_below_c: orNull(s.end_below_c),
        end_time_s: orNull(s.end_time_s),
        end_v: orNull(s.end_v),
      };
    });
  }
  return p;
}

/** Profiles sorted by family and id, as the API lists them. */
export function sortProfiles(list: Profile[]): Profile[] {
  return [...list].sort((a, b) => (a.family === b.family ? a.id.localeCompare(b.id) : a.family.localeCompare(b.family)));
}

export function ocvAt(table: [number, number][], soc: number): number {
  if (!table.length) return 0;
  if (soc <= table[0][0]) return table[0][1];
  for (let k = 1; k < table.length; k++) {
    const [s1, v1] = table[k];
    const [s0, v0] = table[k - 1];
    if (soc <= s1) return s1 > s0 ? v0 + ((soc - s0) / (s1 - s0)) * (v1 - v0) : v1;
  }
  return table[table.length - 1][1];
}

/** State of charge from a resting voltage per cell (linear; on a flat part the lowest). */
export function socFromOcv(table: [number, number][], v: number): number | null {
  if (table.length < 2 || !isNum(v)) return null;
  if (v <= table[0][1]) return 0;
  for (let k = 1; k < table.length; k++) {
    const [s0, v0] = table[k - 1];
    const [s1, v1] = table[k];
    if (v <= v1) return v1 > v0 ? s0 + ((v - v0) / (v1 - v0)) * (s1 - s0) : s0;
  }
  return 1;
}

export function finalVCell(p: Profile, storage: boolean): number {
  if (p.method === 'cccv' && p.cccv) return storage && isNum(p.cccv.storage_v) ? p.cccv.storage_v : p.cccv.v_cell;
  if (p.method === 'lead' && p.lead) return p.lead.absorption_v;
  if (p.method === 'nickel' && p.nickel) return p.nickel.v_cap;
  return Math.max(0, ...(p.stages ?? []).map((s) => s.v_cell));
}

export function maxSetpointVCell(p: Profile, equalize: boolean): number {
  let v = finalVCell(p, false);
  if (p.method === 'lead' && p.lead) {
    const l = p.lead;
    let top = l.absorption_v;
    if (equalize && l.equalize_allowed && l.equalize) top = Math.max(top, l.equalize.v_cell);
    v = top + Math.abs(l.tc_v_per_c) * Math.max(0, l.tc_ref_c - l.tc_min_c);
  }
  return v;
}

export function plausibleCells(v: number, p: Profile, vMax: number): { min: number; max: number } {
  const acc = vAcc(v);
  const vmaxCell = maxSetpointVCell(p, false);
  let nMax = vmaxCell > 0 ? Math.floor((vMax + 1e-4) / vmaxCell) : 0;
  if (p.cell.floor_v > 0) nMax = Math.min(nMax, Math.floor((v + acc) / p.cell.floor_v));
  const nMin = Math.max(1, Math.ceil((v - acc) / p.cell.full_v - 1e-6));
  return { min: nMin, max: Math.max(0, nMax) };
}

const cellsOf = (n: number, p: Profile) => `${n} ${n === 1 ? 'cell' : 'cells'} of ${p.chemistry}`;
function fits(r: { min: number; max: number }, p: Profile): string {
  if (r.min > r.max) return ` No number of ${p.chemistry} cells fits this voltage.`;
  return ` It fits ${r.min === r.max ? r.min : `${r.min} to ${r.max}`} ${r.max === 1 ? 'cell' : 'cells'}.`;
}
const multiUnbalanced = (p: Profile) => p.family === 'lithium' || p.family === 'sodium' || p.family === 'capacitor';

// ------------------------------------------------------------------ the battery model

/** A battery on the simulated supply: resting voltage from the profile's OCV table, a
    polarization that builds up near full (lead, nickel) and relaxes at rest, an internal
    resistance, a temperature, and for nickel the voltage drop (−ΔV) and heating after full. */
export class BatteryModel {
  readonly profile: Profile;
  readonly cells: number;
  readonly capacityAh: number;
  soc: number;
  tempC = 25;
  readonly probe: boolean;
  /** polarization per cell (V) */
  private pol = 0;
  /** internal resistance of the pack (Ω) */
  readonly rPack: number;
  private readonly iRef: number;

  constructor(profile: Profile, cells: number, capacityAh: number, soc: number, probe: boolean) {
    this.profile = profile;
    this.cells = cells;
    this.capacityAh = capacityAh;
    this.soc = soc;
    this.probe = probe;
    this.iRef = Math.max(0.01, profile.current.charge_c * capacityAh);
    const kv = profile.family === 'lead-acid' || profile.family === 'custom' ? 0.08 : profile.family === 'nickel' ? 0.05 : profile.family === 'capacitor' ? 0.03 : 0.12;
    this.rPack = (kv / this.iRef) * cells;
  }

  private topCell(): number {
    const p = this.profile;
    if (p.method === 'lead' && p.lead) return p.lead.absorption_v + 0.005;
    if (p.method === 'nickel') return p.cell.full_v + 0.05;
    if (p.method === 'stages') return finalVCell(p, false) + 0.005;
    return ocvAt(p.ocv, 1);
  }

  /** The battery's own voltage (pack) without the I×R drop: what the terminals show at rest. */
  emf(): number {
    const p = this.profile;
    let v = ocvAt(p.ocv, Math.min(1, this.soc)) + this.pol;
    // nickel past full: the voltage falls (−ΔV)
    if (p.family === 'nickel' && this.soc > 1) v -= 0.4 * (this.soc - 1);
    return v * this.cells;
  }

  /** Charge with current i (A) for h seconds. */
  advance(i: number, h: number): void {
    const p = this.profile;
    const eff = p.limits.coulomb_eff;
    const dSoc = (Math.max(0, i) * h * eff) / 3600 / this.capacityAh;
    const maxSoc = p.family === 'nickel' ? 1.15 : 1;
    const before = this.soc;
    this.soc = Math.min(maxSoc, this.soc + dSoc);
    // polarization towards its target: near full while current flows, back to 0 at rest
    const extra = Math.max(0, this.topCell() - ocvAt(p.ocv, 1));
    const target = extra * Math.pow(Math.min(1, this.soc), 4) * Math.min(1, Math.max(0, i) / (0.02 * this.iRef));
    this.pol += (target - this.pol) * Math.min(1, h / 120);
    // temperature: I²R and, for nickel past full, most of the power turns into heat
    let watts = i * i * this.rPack;
    if (p.family === 'nickel' && before >= 1) watts += i * this.emf() * 0.8;
    const cth = 1000 * Math.max(0.05, this.capacityAh / 5); // J/K
    this.tempC += (watts / cth - (this.tempC - 25) / 1800) * h;
  }
}

// ------------------------------------------------------------------ the pre-check

export interface SupplyCaps {
  vMax: number;
  iMax: number;
  /** the input power budget, W (null: none) */
  pAvailable: number | null;
}

/** A resting measurement: the output off. */
export interface Rest {
  linkOk: boolean;
  v: number | null;
  outputOn: boolean | null;
  temp: number | null;
}

export interface Plan {
  iCharge: number;
  iLimit: number;
  vFinal: number;
  vMaxSession: number;
  termTrue: number;
  termA: number;
  termRaised: boolean;
  vAbort: number;
  ahLimit: number;
  timeLimitS: number;
  nickelSlow: boolean;
  minusDvUsable: boolean;
  firstPhase: ChargePhase;
  soc: number | null;
  vRest: number;
}

function emptyCheck(message: string): ChargeCheck {
  return { ok: false, message, notes: [], plausible_cells: null, soc: null, first_phase: null, i_charge: null, v_final: null, term_a: null, term_raised: false, v_measured: null };
}

/** The rules on the profile, the battery and the options alone (charger.cpp session_rules). */
function sessionRules(b: Battery, p: Profile, o: ChargeOptions, caps: SupplyCaps): string | null {
  if (b.cells < 1 || !(b.capacity_ah > 0)) return 'The battery needs at least 1 cell in series and a capacity above 0 Ah.';
  if (b.max_charge_a !== null && !(b.max_charge_a > 0)) return 'The battery’s maximum charge current must be above 0 A.';
  const n = b.cells;
  if (n > 1 && multiUnbalanced(p) && !b.has_bms) return `A pack of ${n} ${p.chemistry} cells needs a BMS or a balancing circuit: this firmware cannot see single cells.`;
  const vmax = n * maxSetpointVCell(p, o.equalize);
  if (vmax > caps.vMax + 1e-3) return `This battery can reach ${f2(vmax)} V (${cellsOf(n, p)}), above the ${num(caps.vMax)} V the supply allows. A higher battery voltage damages the supply.`;
  if (o.storage && !(p.method === 'cccv' && isNum(p.cccv?.storage_v))) return `The profile ${p.id} has no storage voltage.`;
  if (o.equalize && !(p.method === 'lead' && p.lead?.equalize_allowed && p.lead.equalize)) return `The profile ${p.id} does not allow equalizing (only flooded lead-acid batteries are equalized).`;
  return null;
}

/** The pre-check (charger.cpp precheck + make_plan): what a start would do, or why not.
    `nowWallMs` is the controller's wall clock (null when it is not set). */
export function precheck(nowWallMs: number | null, b: Battery, p: Profile, o: ChargeOptions, caps: SupplyCaps, rest: Rest): { check: ChargeCheck; plan: Plan | null } {
  const rule = sessionRules(b, p, o, caps);
  if (rule) return { check: emptyCheck(rule), plan: null };
  const n = b.cells;
  const cap = b.capacity_ah;
  if (!rest.linkOk || !isNum(rest.v)) return { check: emptyCheck('No battery voltage was measured: check that the supply answers and the battery is connected.'), plan: null };
  if (rest.outputOn === null) return { check: emptyCheck('The supply did not report whether its output is on; try again.'), plan: null };
  if (rest.outputOn) return { check: emptyCheck('The output is on: the check needs the battery at rest, with the output off.'), plan: null };
  const v = rest.v;
  const c = emptyCheck('');
  c.v_measured = Math.round(v * 100) / 100;
  c.plausible_cells = plausibleCells(v, p, caps.vMax);
  const acc = vAcc(v);
  const hi = n * p.cell.full_v;
  if (v > hi + acc) {
    c.message = `${num(v)} V is too high for ${cellsOf(n, p)} (at most ${f2(hi)} V at rest, ${num(p.cell.full_v)} V per cell).` + fits(c.plausible_cells, p);
    return { check: c, plan: null };
  }
  const lo = n * p.cell.floor_v;
  if (p.cell.floor_v > 0 && v < lo - acc) {
    c.message = `${num(v)} V is too low for ${cellsOf(n, p)} (at least ${f2(lo)} V, ${num(p.cell.floor_v)} V per cell). Check the cell count; deep-discharged cells are not charged.` + fits(c.plausible_cells, p);
    return { check: c, plan: null };
  }
  if (b.temp_probe) {
    if (!isNum(rest.temp)) {
      c.message = 'The battery has a temperature probe, but the supply reports no probe temperature.';
      return { check: c, plan: null };
    }
    if (rest.temp < p.limits.temp_min_c || rest.temp > p.limits.temp_max_c) {
      c.message = `The battery is at ${num(Math.round(rest.temp * 10) / 10)} °C; this profile charges only from ${num(p.limits.temp_min_c)} to ${num(p.limits.temp_max_c)} °C.`;
      return { check: c, plan: null };
    }
  }
  const soc = socFromOcv(p.ocv, v / n);
  c.soc = soc === null ? null : Math.round(soc * 1000) / 1000;
  if (o.storage && isNum(p.cccv?.storage_v) && v >= n * p.cccv.storage_v) {
    c.message = `The battery is already at or above the storage voltage (${num(v)} V, storage ${f2(n * p.cccv.storage_v)} V). This supply cannot discharge it.`;
    return { check: c, plan: null };
  }

  // ---- the plan: currents, end current, limits
  const vFinal = n * finalVCell(p, o.storage);
  const vMaxSession = n * maxSetpointVCell(p, o.equalize);
  let hard = p.current.max_c * cap;
  if (isNum(p.current.max_a)) hard = Math.min(hard, p.current.max_a);
  if (isNum(b.max_charge_a)) hard = Math.min(hard, b.max_charge_a);
  if (o.current_a !== null && !(o.current_a > 0)) {
    c.message = 'The charge current must be a number above 0 A.';
    return { check: c, plan: null };
  }
  if (o.current_a !== null && o.current_a > hard * 1.0001) {
    c.message = `The charge current of ${num(o.current_a)} A is above what the profile and the battery allow (${f2(hard)} A).`;
    return { check: c, plan: null };
  }
  let i = o.current_a ?? Math.min(p.current.charge_c * cap, hard);
  let limit = hard;
  const slowLimit = (p.nickel?.probe_required_above_c ?? 0.1) * cap;
  const denom = Math.round(1 / (p.nickel?.probe_required_above_c ?? 0.1));
  if (p.method === 'nickel' && !b.temp_probe) {
    limit = Math.min(limit, slowLimit);
    if (i > slowLimit * 1.0001) {
      if (o.current_a !== null) {
        c.message = `Charging ${p.chemistry} faster than C/${denom} (${f2(slowLimit)} A) needs the temperature probe on the battery: a constant current does not stop by itself.`;
        return { check: c, plan: null };
      }
      i = slowLimit;
      c.notes.push(`No temperature probe: the charge runs at C/${denom} (${f2(i)} A) and ends by the timer. Put the probe on the battery for a fast charge.`);
    }
  }
  if (o.finish_by_utc) {
    if (p.method === 'stages') {
      c.message = '"Finish by" is not available for a stage list: its stages set their own currents.';
      return { check: c, plan: null };
    }
    const left = Date.parse(o.finish_by_utc) - (nowWallMs ?? 0);
    if (!(left >= 10 * 60_000)) {
      c.message = 'The end time is less than 10 min away (or has passed); choose a later time.';
      return { check: c, plan: null };
    }
    const hours = left / 3.6e6;
    const needed = ((1 - (soc ?? 0)) * cap) / p.limits.coulomb_eff;
    const k = p.method === 'cccv' ? 1.25 : p.method === 'lead' ? 1.6 : 1.0;
    let want = (needed * k) / hours;
    let lo2 = I_STEP;
    if (p.method === 'cccv' && p.cccv) lo2 = Math.max(lo2, roundUp(2 * Math.max(p.cccv.term_c * cap, I_FLOOR), I_STEP) + I_STEP);
    if (p.method === 'lead' && p.lead) lo2 = Math.max(lo2, roundUp(2 * Math.max(p.lead.absorption_end_c * cap, I_FLOOR), I_STEP) + I_STEP);
    if (p.method === 'nickel') lo2 = Math.max(lo2, 0.05 * cap);
    lo2 = Math.min(lo2, limit);
    if (want > limit) {
      c.notes.push(`The battery cannot be charged by then: the profile allows at most ${f2(limit)} A, so it should end about ${durMs(((needed * k) / limit - hours) * 3.6e6)} later.`);
      want = limit;
    } else if (want < lo2) {
      c.notes.push(`It will finish early: ${f2(lo2)} A is the lowest useful current for this profile.`);
      want = lo2;
    } else c.notes.push(`To finish by then, the charge runs at ${f2(roundDown(want, I_STEP))} A.`);
    i = want;
  }
  if (i > caps.iMax) {
    c.notes.push(`The supply gives at most ${num(caps.iMax)} A; the charge runs at that current.`);
    i = caps.iMax;
  }
  if (caps.pAvailable !== null && vMaxSession > 0 && i * vMaxSession > caps.pAvailable) {
    i = caps.pAvailable / vMaxSession;
    c.notes.push(`The input power (${num(caps.pAvailable)} W) limits the charge current to ${f2(roundDown(i, I_STEP))} A.`);
  }
  i = roundDown(i, I_STEP);
  if (i < I_STEP) {
    c.message = `The charge current would be below the supply’s smallest step (${num(I_STEP)} A).`;
    return { check: c, plan: null };
  }
  let termTrue = 0;
  let termA = 0;
  let termRaised = false;
  if ((p.method === 'cccv' && p.cccv) || (p.method === 'lead' && p.lead)) {
    termTrue = p.method === 'cccv' ? p.cccv!.term_c * cap : p.lead!.absorption_end_c * cap;
    termA = Math.max(termTrue, I_FLOOR);
    termRaised = I_FLOOR > termTrue * 1.0001;
    if (termA >= 0.5 * i) {
      c.message = `This battery is too small for this supply: the charge current of ${f2(i)} A is too close to the lowest current the supply measures reliably (${f2(I_FLOOR)} A), so the end of the charge cannot be seen. Use a smaller supply (1 mA steps) or a higher current.`;
      return { check: c, plan: null };
    }
    if (termRaised)
      c.notes.push(
        `The supply cannot measure the profile’s end current of ${num(termTrue)} A reliably; the charge ends below ${f2(termA)}${p.method === 'cccv' ? ' A, then runs an estimated time more, or ends when the current stops falling.' : ' A or at the absorption time.'}`,
      );
  }
  let timeLimitS = p.limits.max_time_s;
  if (isNum(p.limits.timer_factor) && i > 0) timeLimitS = Math.min(timeLimitS, (p.limits.timer_factor * 3600) / (i / cap));
  const nickelSlow = p.method === 'nickel' && i <= slowLimit * 1.0001;
  let minusDvUsable = false;
  if (p.method === 'nickel' && p.nickel) {
    if (isNum(p.nickel.minus_dv_v)) {
      minusDvUsable = p.nickel.minus_dv_v * n >= 2 * V_STEP - 1e-6;
      if (!minusDvUsable && !nickelSlow) c.notes.push(`With ${n} ${n === 1 ? 'cell' : 'cells'}, the voltage drop at full charge (${num(p.nickel.minus_dv_v * n * 1000)} mV) is below what the supply resolves; the charge ends by zero-dV, dT/dt or the timer.`);
    }
    if (!nickelSlow && !minusDvUsable && !isNum(p.nickel.dtdt_c_per_min) && !isNum(p.nickel.plateau_v)) {
      c.message = `A fast charge needs an end of charge the supply can see: with ${n} ${n === 1 ? 'cell' : 'cells'} the voltage drop is too small and the profile has no dT/dt or zero-dV. Charge at C/${denom} or lower.`;
      return { check: c, plan: null };
    }
  }
  let first: ChargePhase = p.method === 'stages' ? 'stage' : 'cc';
  if (p.method === 'cccv' && p.cccv?.precharge && v < n * p.cccv.precharge.below_v) {
    first = 'precharge';
    c.notes.push(`Deeply discharged (${f2(v / n)} V per cell): the charge starts with a precharge at ${f2(Math.max(roundDown(Math.min(p.cccv.precharge.c * cap, i), I_STEP), I_STEP))} A.`);
  }
  if ((p.family === 'lithium' || p.family === 'sodium') && cap < 3) c.notes.push('Small battery: a supply with 1 mA current steps (e.g. RD6006) measures the end of the charge better below about 3 Ah.');
  if (o.terminal === 'battery' && b.has_bms) c.notes.push('Packs with a BMS belong on the red output terminal (the manual), not on the green battery terminal.');
  if (o.terminal === 'output' && !b.has_bms) c.notes.push('The green battery terminal adds the supply’s own cut-off as a second stop; consider using it.');
  if (p.method === 'lead' && !b.temp_probe && p.lead) c.notes.push(`No temperature probe: the voltages are not temperature-compensated (they are for ${num(p.lead.tc_ref_c)} °C).`);

  const iLimit = roundDown(Math.max(i, Math.min(limit, caps.iMax, caps.pAvailable !== null && vMaxSession > 0 ? caps.pAvailable / vMaxSession : caps.iMax)), I_STEP);
  c.ok = true;
  c.first_phase = first;
  c.i_charge = Math.round(i * 100) / 100;
  c.v_final = Math.round(vFinal * 100) / 100;
  c.term_a = termA > 0 ? Math.round(termA * 1000) / 1000 : null;
  c.term_raised = termRaised;
  c.message = `Ready: ${cellsOf(n, p)}, ${o.storage ? 'to the storage voltage of ' : 'to '}${f2(vFinal)} V at ${f2(i)} A${termA > 0 ? `, ending below ${f2(termA)} A` : ''}.${soc !== null ? ` State of charge about ${Math.round(soc * 100)} %.` : ''}`;
  const vAbort = n * p.cell.abort_v + vAcc(n * p.cell.abort_v);
  return {
    check: c,
    plan: { iCharge: i, iLimit, vFinal, vMaxSession, termTrue, termA, termRaised, vAbort, ahLimit: p.limits.max_ah_factor * cap, timeLimitS, nickelSlow, minusDvUsable, firstPhase: first, soc, vRest: v },
  };
}

// ------------------------------------------------------------------ the engine

/** One reading of the supply for the engine; missing values are null (never 0). */
export interface Meas {
  v: number | null;
  i: number | null;
  mode: 'CV' | 'CC' | 'OFF' | null;
  on: boolean | null;
  temp: number | null;
}

export interface Setpoints {
  v_set: number;
  i_set: number;
  on: boolean;
}

export interface ChargeEventOut {
  level: EventLevel;
  name: string;
  text: string;
}

const PHASE_WORDS = (phase: ChargePhase, method: Profile['method']): string =>
  phase === 'cc' ? (method === 'lead' ? 'bulk' : 'constant current') : phase === 'cv' ? (method === 'lead' ? 'absorption' : 'constant voltage') : phase === 'top_off' ? 'top-off' : phase;

/** A charge session: the engine of the mock. step() advances it by h seconds of battery time
    with a measurement and returns the setpoints the supply should have. */
export class MockCharger {
  readonly battery: Battery;
  readonly profile: Profile;
  readonly options: ChargeOptions;
  readonly plan: Plan;
  readonly startedUtc: string | null;
  phase: ChargePhase = 'check';
  /** the phase it was in when it ended */
  endedIn: ChargePhase | null = null;
  stageIx = 0;
  outcome: 'running' | 'done' | 'aborted' = 'running';
  doneReason: DoneReason | null = null;
  abortReason: AbortReason | null = null;
  text = 'Switching the output on.';
  elapsedS = 0;
  phaseS = 0;
  ah = 0;
  wh = 0;
  charged = false;
  irOhm: number | null = null;
  irUnc: number | null = null;
  endedUtc: string | null = null;
  events: ChargeEventOut[] = [];
  private setp: Setpoints;
  private last: Meas = { v: null, i: null, mode: null, on: null, temp: null };
  private iFilt: number | null = null;
  private cvTicks = 0;
  private nextIrS = 20;
  private vPeak = 0;
  private nickelReason: DoneReason | null = null;
  private floorAt: number | null = null;
  private floorExtraS = 0;
  private iHist: { t: number; i: number }[] = [];
  private tHist: { t: number; v: number }[] = [];
  private stageVHits = 0;
  /** seconds held at the nickel voltage cap */
  private capS = 0;
  private missingS = 0;
  tempMax: number | null = null;
  vEnd: number | null = null;

  constructor(b: Battery, p: Profile, o: ChargeOptions, plan: Plan, startedUtc: string | null) {
    this.battery = b;
    this.profile = p;
    this.options = o;
    this.plan = plan;
    this.startedUtc = startedUtc;
    this.setp = { ...this.targets(plan.firstPhase), on: true };
    this.events.push({ level: 'info', name: 'charge_started', text: `Charge started: ${b.name || 'battery'}, ${p.name}, ${f2(plan.iCharge)} A.` });
  }

  get active(): boolean {
    return this.outcome === 'running';
  }
  get cap(): number {
    return this.battery.capacity_ah;
  }
  get n(): number {
    return this.battery.cells;
  }
  setpoints(): Setpoints {
    return this.setp;
  }

  /** A part of the session that counts towards the time and Ah limits (not float or trickle). */
  private charging(): boolean {
    return this.phase !== 'float' && this.phase !== 'trickle';
  }

  private leadComp(vRefCell: number): number {
    const l = this.profile.lead!;
    if (!this.battery.temp_probe || !isNum(this.last.temp)) return vRefCell;
    const t = Math.min(l.tc_max_c, Math.max(l.tc_min_c, this.last.temp));
    return vRefCell + l.tc_v_per_c * (t - l.tc_ref_c);
  }

  /** The setpoints of a phase; the voltage never above the session's final voltage. */
  private targets(phase: ChargePhase): { v_set: number; i_set: number } {
    const p = this.profile;
    const n = this.n;
    const cap = this.cap;
    const i = this.plan.iCharge;
    const vd = (v: number) => roundDown(v, V_STEP);
    const id = (a: number) => Math.max(I_STEP, roundDown(a, I_STEP));
    switch (phase) {
      case 'precharge':
        return { v_set: vd(this.plan.vFinal), i_set: id(Math.min(p.cccv!.precharge!.c * cap, i)) };
      case 'equalize':
        return { v_set: vd(n * this.leadComp(p.lead!.equalize!.v_cell)), i_set: id(Math.min(p.lead!.equalize!.c * cap, i)) };
      case 'float':
        return { v_set: vd(n * this.leadComp(p.lead!.float_v)), i_set: id(Math.min(p.lead!.float_c * cap, this.plan.iLimit)) };
      case 'top_off':
        return { v_set: vd(this.plan.vFinal), i_set: id(Math.min(p.nickel!.top_off!.c * cap, i)) };
      case 'trickle':
        return { v_set: vd(this.plan.vFinal), i_set: id((p.nickel!.trickle_c ?? 0) * cap) };
      case 'stage': {
        const s = p.stages![this.stageIx];
        return { v_set: vd(n * s.v_cell), i_set: id(isNum(s.c) ? s.c * cap : (s.a ?? i)) };
      }
      default:
        if (p.method === 'lead') return { v_set: vd(n * this.leadComp(p.lead!.absorption_v)), i_set: id(i) };
        return { v_set: vd(this.plan.vFinal), i_set: id(i) };
    }
  }

  private enter(phase: ChargePhase): void {
    this.phase = phase;
    this.phaseS = 0;
    this.cvTicks = 0;
    this.iHist = [];
    this.floorAt = null;
    this.stageVHits = 0;
    const t = this.targets(phase);
    this.setp = { ...t, on: true };
    let text: string;
    if (phase === 'stage') {
      const s = this.profile.stages![this.stageIx];
      text = `Stage ${this.stageIx + 1} of ${this.profile.stages!.length}${s.name ? ` (${s.name})` : ''} started.`;
    } else text = `Phase: ${PHASE_WORDS(phase, this.profile.method)}.`;
    if (phase === 'float' || phase === 'trickle') this.charged = true;
    this.events.push({ level: 'info', name: 'charge_phase', text });
  }

  private finishDone(reason: DoneReason, text: string): void {
    this.outcome = 'done';
    this.doneReason = reason;
    this.endedIn = this.phase;
    this.phase = 'done';
    this.charged = !this.options.storage;
    this.text = text;
    this.setp = { ...this.setp, on: false };
    this.events.push({ level: 'info', name: 'charge_done', text });
  }

  /** Ends the session as aborted with its sentence; the output goes off. */
  abort(reason: AbortReason, text: string): void {
    if (!this.active) return;
    this.outcome = 'aborted';
    this.abortReason = reason;
    this.endedIn = this.phase;
    this.phase = 'aborted';
    this.text = text;
    this.setp = { ...this.setp, on: false };
    this.events.push({ level: reason === 'stop' ? 'warning' : 'alarm', name: reason === 'resume_refused' ? 'charge_resume_refused' : 'charge_aborted', text });
  }

  soc(): number | null {
    if (this.charged && !this.options.storage) return 1;
    if (this.plan.soc === null) return null;
    return Math.min(1, this.plan.soc + (this.ah * this.profile.limits.coulomb_eff) / this.cap);
  }

  /** Advances by h seconds of battery time. */
  step(h: number, m: Meas): Setpoints {
    if (!this.active) return this.setp;
    // missing data is never 0: the session holds, and aborts after 10 s
    if (!isNum(m.v) || !isNum(m.i) || m.on === null) {
      this.missingS += h;
      if (this.missingS >= 10) this.abort('link_lost', `No measurements from the supply for ${durMs(this.missingS * 1000)}; the charge stopped. The supply keeps its safe setpoints, but switch it off if it does not answer.`);
      else this.text = `Waiting for measurements from the supply (${durMs(this.missingS * 1000)}).`;
      return this.setp;
    }
    this.missingS = 0;
    this.last = m;
    this.elapsedS += h;
    this.phaseS += h;
    if (m.on) {
      this.ah += (m.i * h) / 3600;
      this.wh += (m.i * m.v * h) / 3600;
    }
    this.iFilt = this.iFilt === null ? m.i : this.iFilt + (m.i - this.iFilt) * Math.min(1, h / 20);
    if (isNum(m.temp)) this.tempMax = Math.max(this.tempMax ?? -Infinity, m.temp);
    this.vEnd = m.v;
    if (this.phase === 'check') {
      if (m.on) this.enter(this.plan.firstPhase);
      else if (this.phaseS > 5) this.abort('output_off', 'The output did not switch on within 5 s; the charge stopped.');
      this.status();
      return this.setp;
    }
    if (this.checkAborts(m)) return this.setp;
    this.run(h, m);
    if (this.active) this.status();
    return this.setp;
  }

  private checkAborts(m: Meas): boolean {
    const p = this.profile;
    const v = m.v!;
    const i = m.i!;
    if (v > this.plan.vAbort) {
      this.abort('over_voltage', `The battery voltage of ${f2(v)} V is above the limit of ${f2(this.plan.vAbort)} V (${num(p.cell.abort_v)} V per cell); the charge stopped.`);
      return true;
    }
    if (this.battery.temp_probe) {
      if (!isNum(m.temp)) {
        this.abort('probe_lost', 'The battery has a probe, but the supply reports no probe temperature; the charge stopped.');
        return true;
      }
      if (m.temp > p.limits.temp_max_c) {
        this.abort('over_temperature', `The battery is at ${num(Math.round(m.temp))} °C, above the limit of ${num(p.limits.temp_max_c)} °C; the charge stopped.`);
        return true;
      }
      if (m.temp < p.limits.temp_min_c) {
        this.abort('under_temperature', `The battery is at ${num(Math.round(m.temp))} °C, below the ${num(p.limits.temp_min_c)} °C this profile charges at; the charge stopped.`);
        return true;
      }
    }
    if (!m.on) {
      this.abort('output_off', 'The output went off without a command; the charge stopped.');
      return true;
    }
    if (i > this.setp.i_set * 1.1 + 0.05 + 0.005 * i) {
      this.abort('over_current', `The current of ${f2(i)} A is above the setpoint of ${f2(this.setp.i_set)} A; the charge stopped.`);
      return true;
    }
    if (this.charging() && this.elapsedS > this.plan.timeLimitS && !(p.method === 'nickel' && this.plan.nickelSlow)) {
      this.abort('max_time', `The charge took longer than its limit of ${durMs(this.plan.timeLimitS * 1000)}; it stopped.`);
      return true;
    }
    if (this.charging() && this.ah > this.plan.ahLimit) {
      this.abort('max_ah', `The charge reached ${f2(this.ah)} Ah, above the limit of ${f2(this.plan.ahLimit)} Ah (${num(p.limits.max_ah_factor)} x capacity); it stopped.`);
      return true;
    }
    return false;
  }

  /** Internal resistance in constant current: a 50 % current step, R = ΔV / ΔI. */
  private ir(m: Meas, rTrue: () => number): void {
    if (this.phase !== 'cc' || this.profile.family === 'capacitor' || this.phaseS < this.nextIrS) return;
    this.nextIrS = this.phaseS + 600;
    const di = this.setp.i_set / 2;
    if (!(di > 0)) return;
    const r = rTrue() * (1 + 0.04 * Math.sin(this.elapsedS));
    const unc = V_STEP / di + (I_STEP / di) * r + 0.005 * r;
    if (unc > r / 2) {
      this.events.push({ level: 'warning', name: 'charge_warning', text: `The internal resistance could not be measured: the voltage step (${Math.round(r * di * 1000)} mV) is too small for the supply's ${Math.round(V_STEP * 1000)} mV resolution.` });
      return;
    }
    const first = this.irOhm === null;
    const changed = !first && Math.abs(r - this.irOhm!) > Math.max(unc, 0.1 * this.irOhm!);
    this.irOhm = r;
    this.irUnc = unc;
    if (first || changed) this.events.push({ level: 'info', name: 'charge_ir', text: `Internal resistance ${Math.round(r * 1000)} mOhm (+/- ${Math.round(unc * 1000)} mOhm) at ${f2(m.i!)} A.` });
  }

  /** The device gives the model's resistance for the IR measurement. */
  rProvider: () => number = () => 0.05;

  private inCv(m: Meas): boolean {
    return m.mode === 'CV' || (m.mode === null && Math.abs((m.v ?? 0) - this.setp.v_set) < 0.02);
  }

  private run(h: number, m: Meas): void {
    const p = this.profile;
    const v = m.v!;
    const i = m.i!;
    const n = this.n;
    this.ir(m, this.rProvider);
    // lead: follow the probe temperature
    if (p.method === 'lead' && this.battery.temp_probe && (this.phase === 'cc' || this.phase === 'cv' || this.phase === 'equalize' || this.phase === 'float')) this.setp = { ...this.setp, v_set: this.targets(this.phase).v_set };

    switch (this.phase) {
      case 'precharge': {
        const pre = p.cccv!.precharge!;
        if (v >= n * pre.below_v && this.phaseS >= 10) this.enter('cc');
        else if (this.phaseS > pre.max_s)
          this.abort('precharge_timeout', `The battery did not recover above ${f2(n * pre.below_v)} V in ${durMs(this.phaseS * 1000)} of precharge; it may be damaged. The charge stopped.`);
        return;
      }
      case 'cc': {
        if (p.method === 'nickel') return this.nickelCc(h, m);
        if (this.inCv(m) && i < 0.98 * this.setp.i_set) this.cvTicks++;
        else this.cvTicks = 0;
        if (this.cvTicks >= 2 && this.phaseS >= 3) this.enter('cv');
        return;
      }
      case 'cv': {
        this.iHist.push({ t: this.phaseS, i });
        if (this.iHist.length > 400) this.iHist.shift();
        const below = (this.iFilt ?? i) < this.plan.termA && i < this.plan.termA && this.phaseS >= 30 && this.inCv(m);
        if (p.method === 'lead') {
          if (below) return this.afterAbsorption(`Absorption ended: the current fell below ${f2(this.plan.termA)} A.`);
          if (this.phaseS >= p.lead!.absorption_max_s) return this.afterAbsorption(`Absorption ended: its time of ${durMs(p.lead!.absorption_max_s * 1000)} ran out.`);
          return;
        }
        if (!below) {
          if (this.floorAt !== null && i > this.plan.termA) this.floorAt = null; // a load came on: decide anew
          return;
        }
        if (!this.plan.termRaised) return this.finishDone('current', `${this.options.storage ? 'Storage voltage reached: ' : 'Charged: '}the current fell below ${f2(this.plan.termA)} A at ${f2(this.setp.v_set)} V.`);
        if (this.floorAt === null) {
          this.floorAt = this.phaseS;
          const tau = this.tau() ?? 600;
          this.floorExtraS = Math.min(3600, tau * Math.log(this.plan.termA / Math.max(0.001, this.plan.termTrue)));
          this.events.push({ level: 'info', name: 'charge_info', text: `The current is below ${f2(this.plan.termA)} A; charging ${durMs(this.floorExtraS * 1000)} more (estimated time to reach ${num(this.plan.termTrue)} A, which the supply cannot measure).` });
        }
        if (this.phaseS - this.floorAt >= this.floorExtraS)
          this.finishDone('current_floor', `Charged: the current fell below ${f2(this.plan.termA)} A, then the estimated time to reach ${num(this.plan.termTrue)} A ran out.`);
        return;
      }
      case 'equalize':
        if (this.phaseS >= p.lead!.equalize!.max_s) {
          if (this.options.maintain) this.enter('float');
          else this.finishDone('current', 'Charged: equalizing ended.');
        }
        return;
      case 'float':
        return;
      case 'top_off':
        if (this.phaseS >= p.nickel!.top_off!.time_s) this.nickelAfterFull(false);
        return;
      case 'trickle':
        return;
      case 'stage':
        return this.runStage(m);
      default:
        return;
    }
  }

  private afterAbsorption(why: string): void {
    this.events.push({ level: 'info', name: 'charge_info', text: why });
    if (this.options.equalize && this.profile.lead?.equalize) this.enter('equalize');
    else if (this.options.maintain) this.enter('float');
    else this.finishDone('current', `Charged: the absorption ended at ${f2(this.setp.v_set)} V.`);
  }

  private nickelCc(h: number, m: Meas): void {
    const k = this.profile.nickel!;
    const v = m.v!;
    const n = this.n;
    if (this.plan.nickelSlow) {
      if (this.elapsedS >= this.plan.timeLimitS) {
        this.nickelReason = 'timer';
        this.nickelAfterFull(true);
      }
      return;
    }
    this.capS = this.inCv(m) ? this.capS + h : 0;
    if (this.capS >= 30) {
      this.finishDone('voltage_cap', `Stopped at the voltage cap of ${f2(this.setp.v_set)} V: the battery may be cold or worn.`);
      return;
    }
    if (this.elapsedS < k.holdoff_s) {
      this.vPeak = Math.max(this.vPeak, v);
      return;
    }
    this.vPeak = Math.max(this.vPeak, v);
    if (this.plan.minusDvUsable && isNum(k.minus_dv_v) && v < this.vPeak - n * k.minus_dv_v) return this.nickelFull('minus_dv');
    if (this.battery.temp_probe && isNum(k.dtdt_c_per_min) && isNum(m.temp)) {
      this.tHist.push({ t: this.elapsedS, v: m.temp });
      while (this.tHist.length && this.tHist[0].t < this.elapsedS - 180) this.tHist.shift();
      const t0 = this.tHist[0];
      if (t0 && this.elapsedS - t0.t >= 170 && ((m.temp - t0.v) / (this.elapsedS - t0.t)) * 60 >= k.dtdt_c_per_min) return this.nickelFull('dtdt');
    }
  }

  private nickelFull(reason: DoneReason): void {
    this.nickelReason = reason;
    const what = reason === 'minus_dv' ? 'voltage drop' : reason === 'zero_dv' ? 'voltage plateau' : 'temperature rise';
    if (this.profile.nickel!.top_off) {
      this.events.push({ level: 'info', name: 'charge_info', text: `Full (${what}). Top-off charge follows.` });
      this.enter('top_off');
    } else this.nickelAfterFull(true);
  }

  private nickelAfterFull(_direct: boolean): void {
    const k = this.profile.nickel!;
    if (this.options.maintain && isNum(k.trickle_c) && k.trickle_c * this.cap >= I_STEP) {
      this.charged = true;
      this.enter('trickle');
      return;
    }
    const r = this.nickelReason ?? 'timer';
    const t =
      r === 'minus_dv'
        ? 'Charged: the voltage dropped after its peak (-dV)'
        : r === 'zero_dv'
          ? 'Charged: the voltage stopped rising (zero-dV)'
          : r === 'dtdt'
            ? 'Charged: the temperature rose quickly (dT/dt)'
            : `Charged: the timed charge of ${durMs(this.plan.timeLimitS * 1000)} ended`;
    this.finishDone(r, `${t}.`);
  }

  private runStage(m: Meas): void {
    const s = this.profile.stages![this.stageIx];
    const n = this.n;
    let end = false;
    if (isNum(s.end_v)) {
      this.stageVHits = m.v! >= n * s.end_v ? this.stageVHits + 1 : 0;
      if (this.stageVHits >= 2) end = true;
    }
    if (isNum(s.end_below_c) && this.inCv(m) && this.phaseS >= 30 && m.i! < Math.max(s.end_below_c * this.cap, I_FLOOR)) end = true;
    if (isNum(s.end_time_s) && this.phaseS >= s.end_time_s) end = true;
    if (!end) return;
    if (this.stageIx + 1 < this.profile.stages!.length) {
      this.stageIx++;
      this.enter('stage');
    } else this.finishDone('stages', `Charged: the last stage (${this.stageIx + 1} of ${this.profile.stages!.length}) ended.`);
  }

  /** The current's time constant in CV from the last minutes, seconds. */
  private tau(): number | null {
    const h = this.iHist;
    if (h.length < 4) return null;
    const a = h[Math.max(0, h.length - 60)];
    const b = h[h.length - 1];
    if (!(a.i > b.i && b.i > 0) || b.t <= a.t) return null;
    return (b.t - a.t) / Math.log(a.i / b.i);
  }

  private remainingS(): number | null {
    const p = this.profile;
    const soc = this.soc();
    const i = this.last.i;
    if (!isNum(i) || this.charged) return null;
    if (this.phase === 'cc' || this.phase === 'precharge' || this.phase === 'check') {
      if (soc === null) return null;
      const iUse = Math.max(this.setp.i_set, I_STEP);
      let s = (((1 - soc) * this.cap) / p.limits.coulomb_eff / iUse) * 3600;
      if (p.method === 'cccv') s *= 1.15;
      if (p.method === 'lead') s *= 1.4;
      if (p.method === 'nickel' && p.nickel?.top_off && !this.plan.nickelSlow) s += p.nickel.top_off.time_s;
      if (p.method === 'nickel' && this.plan.nickelSlow) s = Math.max(0, this.plan.timeLimitS - this.elapsedS);
      return s;
    }
    if (this.phase === 'cv') {
      if (this.floorAt !== null) return Math.max(0, this.floorAt + this.floorExtraS - this.phaseS);
      const tau = this.tau();
      let s = tau !== null && i > this.plan.termA ? tau * Math.log(i / this.plan.termA) : null;
      if (p.method === 'lead') s = Math.min(s ?? Infinity, p.lead!.absorption_max_s - this.phaseS);
      return s !== null && Number.isFinite(s) ? Math.max(0, s) : null;
    }
    if (this.phase === 'equalize') return Math.max(0, p.lead!.equalize!.max_s - this.phaseS);
    if (this.phase === 'top_off') return Math.max(0, p.nickel!.top_off!.time_s - this.phaseS);
    if (this.phase === 'stage') {
      const s = p.stages![this.stageIx];
      return isNum(s.end_time_s) ? Math.max(0, s.end_time_s - this.phaseS) : null;
    }
    return null;
  }

  /** The status sentence of the phase (charger.cpp update_status). */
  private status(): void {
    const p = this.profile;
    const n = this.n;
    const i = this.last.i;
    const sp = this.setp;
    switch (this.phase) {
      case 'check':
        this.text = 'Switching the output on.';
        break;
      case 'precharge':
        this.text = `Precharging at ${f2(sp.i_set)} A: the battery is deeply discharged. Normal charging starts at ${f2(n * p.cccv!.precharge!.below_v)} V.`;
        break;
      case 'cc':
        if (p.method === 'lead') this.text = `Bulk charge at ${f2(this.plan.iCharge)} A up to ${f2(sp.v_set)} V${this.battery.temp_probe && isNum(this.last.temp) ? ` (compensated for ${num(Math.round(this.last.temp))} °C)` : ''}.`;
        else if (p.method === 'nickel')
          this.text = this.plan.nickelSlow
            ? `Charging at ${f2(this.plan.iCharge)} A; the timer ends the charge in ${durMs((this.plan.timeLimitS - this.elapsedS) * 1000)}.`
            : `Charging at ${f2(this.plan.iCharge)} A (voltage cap ${f2(sp.v_set)} V); it ends at the voltage drop or the temperature rise.`;
        else this.text = `Charging at ${f2(this.plan.iCharge)} A (constant current) up to ${this.options.storage ? 'the storage voltage of ' : ''}${f2(sp.v_set)} V.`;
        break;
      case 'cv':
        if (p.method === 'lead') this.text = `Absorption at ${f2(sp.v_set)} V${isNum(i) ? ` (${f2(i)} A)` : ''}; ends below ${f2(this.plan.termA)} A or in ${durMs((p.lead!.absorption_max_s - this.phaseS) * 1000)}.`;
        else if (this.floorAt !== null) this.text = `Below ${f2(this.plan.termA)} A; finishing in about ${durMs((this.floorAt + this.floorExtraS - this.phaseS) * 1000)} (to reach ${num(this.plan.termTrue)} A, which the supply cannot measure).`;
        else
          this.text = `Holding ${f2(sp.v_set)} V${isNum(i) ? `; the current falls (${f2(i)} A)` : ''}. Ends below ${f2(this.plan.termA)} A${this.plan.termRaised ? ` (raised from ${num(this.plan.termTrue)} A: the supply cannot measure less reliably), then a little longer` : ''}.`;
        break;
      case 'equalize':
        this.text = `Equalizing at ${f2(sp.v_set)} V, at most ${f2(sp.i_set)} A, for ${durMs((p.lead!.equalize!.max_s - this.phaseS) * 1000)} more.`;
        break;
      case 'float':
        this.text = `Charged. Holding the float voltage of ${f2(sp.v_set)} V${isNum(i) ? ` (${f2(i)} A)` : ''}.`;
        break;
      case 'top_off':
        this.text = `Top-off charge at ${f2(sp.i_set)} A for ${durMs((p.nickel!.top_off!.time_s - this.phaseS) * 1000)} more.`;
        break;
      case 'trickle':
        this.text = `Charged. Trickle charge at ${f2(sp.i_set)} A until stopped.`;
        break;
      case 'stage': {
        const s = p.stages![this.stageIx];
        this.text = `Stage ${this.stageIx + 1} of ${p.stages!.length}${s.name ? ` (${s.name})` : ''}: ${f2(sp.v_set)} V, at most ${f2(sp.i_set)} A.`;
        break;
      }
      default:
        break;
    }
  }

  /** The supply's own settings that act without the controller (charging.md, Backstop). */
  backstop(budgetW: number | null): Charge['backstop'] {
    const p = this.profile;
    const o = this.options;
    const ovp = roundUp(this.n * p.cell.abort_v + vAcc(this.n * p.cell.abort_v), V_STEP);
    const ocp = Math.round((this.plan.iLimit * 1.1 + 0.05) * 100) / 100;
    let maxP = this.plan.vMaxSession * this.plan.iLimit * 1.05 + 1;
    if (budgetW !== null) maxP = Math.min(maxP, budgetW);
    const endsByCurrent = p.method === 'cccv' || (p.method === 'lead' && !o.maintain) || (p.method === 'stages' && isNum(p.stages?.[p.stages.length - 1]?.end_below_c));
    const cutoff = o.terminal === 'battery' && endsByCurrent && this.phase !== 'float' && this.phase !== 'trickle' ? Math.round(Math.max(0.01, this.plan.termA / 2) * 100) / 100 : null;
    return {
      ovp: Math.round(ovp * 100) / 100,
      ocp,
      max_power_w: Math.round(maxP * 10) / 10,
      // null: the supply's lowest value
      cutoff_current_a: cutoff,
      cutoff_temp_c: o.terminal === 'battery' ? p.limits.temp_max_c : null,
      // phase 0 has not found these registers yet: the controller cannot write them
      not_set: o.terminal === 'battery' ? ['max_power_w', 'cutoff_current_a', 'cutoff_temp_c'] : ['max_power_w', 'cutoff_current_a'],
    };
  }

  toCharge(budgetW: number | null): Charge {
    const p = this.profile;
    const inStage = this.phase === 'stage' || this.endedIn === 'stage';
    const stage = p.method === 'stages' && inStage ? { index: this.stageIx, count: p.stages!.length, name: p.stages![this.stageIx].name } : null;
    const rem = this.active ? this.remainingS() : null;
    const r3 = (v: number | null) => (isNum(v) ? Math.round(v * 1000) / 1000 : null);
    return {
      active: this.active,
      battery: { id: this.battery.id || null, name: this.battery.name },
      profile: { id: p.id, name: p.name, method: p.method },
      options: { ...this.options },
      phase: this.phase,
      phase_name: PHASE_WORDS(this.phase, p.method),
      first_phase: this.plan.firstPhase,
      ended_in: this.endedIn,
      stage,
      outcome: this.outcome,
      done_reason: this.doneReason,
      abort_reason: this.abortReason,
      text: this.text,
      started_utc: this.startedUtc,
      elapsed_ms: Math.round(this.elapsedS * 1000),
      phase_ms: Math.round(this.phaseS * 1000),
      v: this.active ? r3(this.last.v) : null,
      i: this.active ? r3(this.last.i) : null,
      // an ended session: the output is off, so no V, I, temperature or time left
      temp: this.active && isNum(this.last.temp) ? Math.round(this.last.temp * 10) / 10 : null,
      ah: r3(this.ah),
      wh: Math.round(this.wh * 100) / 100,
      soc: r3(this.soc()),
      remaining_ms: rem === null ? null : Math.round(rem * 1000),
      ir_ohm: r3(this.irOhm),
      ir_unc_ohm: r3(this.irUnc),
      i_charge: Math.round(this.plan.iCharge * 100) / 100,
      v_final: Math.round(this.plan.vFinal * 100) / 100,
      term_a: this.plan.termA > 0 ? r3(this.plan.termA) : null,
      term_raised: this.plan.termRaised,
      charged: this.charged,
      backstop: this.backstop(budgetW),
    };
  }

  /** The summary kept in the battery's history. */
  summary(): ChargeSession {
    return {
      started_utc: this.startedUtc,
      ended_utc: this.endedUtc,
      duration_ms: Math.round(this.elapsedS * 1000),
      profile_id: this.profile.id,
      outcome: this.outcome === 'done' ? 'done' : 'aborted',
      done_reason: this.doneReason,
      abort_reason: this.abortReason,
      text: this.text,
      ah: Math.round(this.ah * 1000) / 1000,
      wh: Math.round(this.wh * 10) / 10,
      v_start: Math.round(this.plan.vRest * 100) / 100,
      v_end: isNum(this.vEnd) ? Math.round(this.vEnd * 100) / 100 : null,
      soc_start: this.plan.soc === null ? null : Math.round(this.plan.soc * 1000) / 1000,
      ir_ohm: isNum(this.irOhm) ? Math.round(this.irOhm * 1000) / 1000 : null,
      ir_unc_ohm: isNum(this.irUnc) ? Math.round(this.irUnc * 1000) / 1000 : null,
      i_charge: Math.round(this.plan.iCharge * 100) / 100,
      v_final: Math.round(this.plan.vFinal * 100) / 100,
      temp_max: isNum(this.tempMax) ? Math.round(this.tempMax * 10) / 10 : null,
    };
  }
}
