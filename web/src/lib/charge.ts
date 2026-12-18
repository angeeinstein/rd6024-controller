/* Battery charging, the logic the screen needs without React: words for phases and reasons, the
   phase strip of a method, the key values of a profile (per cell and for the pack), the "to
   verify" parts of its notes, the battery form's checks, and number formats. What the engine
   does is in docs/spec/charging.md; the words here follow it. */
import type { AbortReason, Battery, BatteryInput, Charge, ChargeMethod, ChargeOptions, ChargePhase, DoneReason, Profile } from '../api/types';
import { DASH, fmt, fmtDuration, isNum } from './format';

export { FAMILY_LABEL, groupProfiles, profileOf } from './profiles';

// ------------------------------------------------------------------ words

export const METHOD_TEXT: Record<ChargeMethod, string> = {
  cccv: 'Constant current, then constant voltage (CC/CV)',
  lead: 'Bulk, absorption, then float (lead-acid)',
  nickel: 'Constant current with a voltage cap, ended by the voltage drop or the temperature rise (nickel)',
  stages: 'A list of stages, run in order',
};

/** The method's own name of a phase (lead cc is "bulk"), as the firmware's phase_name(). */
export function phaseWord(phase: ChargePhase, method: ChargeMethod): string {
  switch (phase) {
    case 'cc':
      return method === 'lead' ? 'bulk' : 'constant current';
    case 'cv':
      return method === 'lead' ? 'absorption' : 'constant voltage';
    case 'top_off':
      return 'top-off';
    default:
      return phase;
  }
}

/** What ended a charge that finished, in plain words. */
export const DONE_TEXT: Record<DoneReason, string> = {
  current: 'the current fell below the end current',
  current_floor: 'the current fell below what the supply measures reliably, then the estimated time to the true end current ran out',
  current_plateau: 'the current stopped falling, near what the supply measures reliably',
  supply_cutoff: 'the supply’s own cut-off on the battery terminal ended it',
  minus_dv: 'the voltage dropped after its peak (−ΔV): full',
  zero_dv: 'the voltage stopped rising (zero-ΔV): full',
  dtdt: 'the temperature rose quickly (dT/dt): full',
  voltage_cap: 'the voltage reached its cap: the battery may be cold or worn',
  timer: 'the timed slow charge ran its time',
  stages: 'the last stage ended',
};

/** Why a charge was stopped, in plain words, with what to do. */
export const ABORT_TEXT: Record<AbortReason, string> = {
  stop: 'it was stopped (STOP, Stop charge, or the output switched off)',
  over_voltage: 'the battery voltage went above the profile’s limit. Check the cell count and the profile',
  over_current: 'the current went above the setpoint. Check for a short or a second source on the battery',
  over_temperature: 'the battery got too hot. Let it cool; check it for damage',
  under_temperature: 'the battery is too cold to charge. Warm it up to the profile’s range first',
  temperature_rise: 'the battery temperature rose too fast. Check the battery: this can mean a damaged cell',
  max_time: 'the charge took longer than its time limit. The battery may be worn, or the capacity set too low',
  max_ah: 'more charge went in than the battery can hold (Ah limit). Check the capacity setting and the battery',
  battery_removed: 'the battery seems to have been disconnected, or nothing was connected',
  link_lost: 'the supply stopped answering. Check the cable to the supply',
  probe_lost: 'the temperature probe stopped reporting. Check the probe on the battery',
  front_panel: 'someone changed the supply on its front panel',
  protection: 'the supply’s own protection (OVP, OCP or over-temperature) tripped',
  output_off: 'the output went off without the charger asking',
  precharge_timeout: 'the deeply discharged battery did not recover during the precharge; it may be damaged',
  resume_refused: 'it could not continue after the controller restarted',
  external: 'the controller stopped it (for example a setpoint was refused)',
};

/** "Charged: …" or "Stopped: …" for a session that ended. */
export function outcomeWords(o: { outcome: string; done_reason: DoneReason | null; abort_reason: AbortReason | null }): string {
  if (o.outcome === 'done') return o.done_reason ? `Done: ${DONE_TEXT[o.done_reason] ?? o.done_reason}.` : 'Done.';
  if (o.outcome === 'aborted') return o.abort_reason ? `Stopped: ${ABORT_TEXT[o.abort_reason] ?? o.abort_reason}.` : 'Stopped.';
  return 'Running.';
}

/** Short result for a table cell. */
export function outcomeShort(o: { outcome: string; done_reason: DoneReason | null; abort_reason: AbortReason | null }): string {
  if (o.outcome === 'done') return 'charged';
  if (o.abort_reason === 'stop') return 'stopped';
  return o.outcome === 'aborted' ? 'aborted' : 'running';
}

// ------------------------------------------------------------------ the phase strip

export type StepState = 'done' | 'now' | 'next' | 'maybe' | 'failed';
export interface StripStep {
  key: string;
  label: string;
  state: StepState;
  /** a line for the tooltip: when the step happens */
  hint?: string;
}

interface StepDef {
  key: string;
  phase: ChargePhase;
  stage?: number;
  label: string;
  /** happens only in some sessions */
  optional?: boolean;
  hint?: string;
}

function stepDefs(method: ChargeMethod, profile: Profile | null, options: Partial<ChargeOptions> | null, firstPhase: ChargePhase | null | undefined): StepDef[] {
  const maintain = options?.maintain ?? true;
  const d: StepDef[] = [];
  if (method === 'cccv') {
    if (firstPhase === 'precharge') d.push({ key: 'precharge', phase: 'precharge', label: 'precharge', hint: 'The battery was deeply discharged: a small current until the voltage recovers.' });
    d.push({ key: 'cc', phase: 'cc', label: 'constant current' });
    d.push({ key: 'cv', phase: 'cv', label: 'constant voltage', hint: 'The voltage is held; the current falls until it reaches the end current.' });
    d.push({ key: 'done', phase: 'done', label: 'done' });
  } else if (method === 'lead') {
    d.push({ key: 'cc', phase: 'cc', label: 'bulk' });
    d.push({ key: 'cv', phase: 'cv', label: 'absorption' });
    if (options?.equalize) d.push({ key: 'equalize', phase: 'equalize', label: 'equalize' });
    if (maintain) d.push({ key: 'float', phase: 'float', label: 'float', hint: 'Charged; held at the float voltage until you stop it.' });
    else d.push({ key: 'done', phase: 'done', label: 'done' });
  } else if (method === 'nickel') {
    d.push({ key: 'cc', phase: 'cc', label: 'constant current' });
    const top = profile ? !!profile.nickel?.top_off : true;
    if (top) d.push({ key: 'top_off', phase: 'top_off', label: 'top-off', optional: true, hint: 'Only after a fast charge that ended by the voltage drop, the plateau or the temperature rise.' });
    const trickle = profile ? isNum(profile.nickel?.trickle_c) : false;
    if (maintain && trickle) d.push({ key: 'trickle', phase: 'trickle', label: 'trickle', optional: true, hint: 'A small current until you stop it, when the supply can set it.' });
    d.push({ key: 'done', phase: 'done', label: 'done', optional: maintain && trickle });
  } else {
    const list = profile?.stages ?? [];
    list.forEach((s, k) => d.push({ key: `stage${k}`, phase: 'stage', stage: k, label: s.name ? `${k + 1} ${s.name}` : `stage ${k + 1}` }));
    d.push({ key: 'done', phase: 'done', label: 'done' });
  }
  return d;
}

/**
 * The phases of a method as a strip, with where the session is: `first_phase` says whether it
 * began with a precharge, `ended_in` where it ended. Optional phases that were not reached (top-off,
 * trickle) stay "maybe": the session does not say whether they were skipped.
 */
export function phaseStrip(
  method: ChargeMethod,
  profile: Profile | null,
  charge: Pick<Charge, 'phase' | 'outcome' | 'stage' | 'options' | 'first_phase' | 'ended_in'> | null,
): StripStep[] {
  const defs = stepDefs(method, profile, charge?.options ?? null, charge?.first_phase);
  const idx = (phase: ChargePhase, stage: number | null | undefined) => defs.findIndex((s) => s.phase === phase && (s.phase !== 'stage' || s.stage === (stage ?? 0)));
  let cur = -1;
  let failed = false;
  if (charge) {
    if (charge.outcome === 'done' || charge.phase === 'done') cur = defs.length; // everything done
    else if (charge.outcome === 'aborted' || charge.phase === 'aborted') {
      failed = true;
      cur = charge.ended_in ? idx(charge.ended_in, charge.stage?.index) : -1;
    } else if (charge.phase === 'check') cur = -1;
    else cur = idx(charge.phase, charge.stage?.index);
  }
  return defs.map((s, k) => {
    let state: StepState;
    if (failed) state = k === cur ? 'failed' : k < cur ? (s.optional ? 'maybe' : 'done') : s.optional ? 'maybe' : 'next';
    else if (cur >= defs.length) state = s.optional && s.phase !== 'done' ? 'maybe' : 'done';
    else if (k === cur) state = 'now';
    else if (k < cur) state = s.optional ? 'maybe' : 'done';
    else state = s.optional ? 'maybe' : 'next';
    return { key: s.key, label: s.label, state, hint: s.hint };
  });
}

// ------------------------------------------------------------------ profiles

/** The profile's final voltage per cell (cccv: the charge voltage or storage; lead: absorption
    at the reference temperature; nickel: the cap; stages: the highest stage). */
export function finalVCell(p: Profile, storage = false): number | null {
  if (p.method === 'cccv' && p.cccv) return storage && isNum(p.cccv.storage_v) ? p.cccv.storage_v : p.cccv.v_cell;
  if (p.method === 'lead' && p.lead) return p.lead.absorption_v;
  if (p.method === 'nickel' && p.nickel) return p.nickel.v_cap;
  if (p.method === 'stages' && p.stages?.length) return Math.max(...p.stages.map((s) => s.v_cell));
  return null;
}

/** Multi-cell lithium, sodium and capacitor packs need a BMS (charging.md, Battery). */
export function needsBms(p: Profile | null | undefined, cells: number): boolean {
  return !!p && cells > 1 && (p.family === 'lithium' || p.family === 'sodium' || p.family === 'capacitor');
}

/** The profile's notes split into what it is for and the "To verify:" part (null when none). */
export function splitNotes(notes: string): { main: string; verify: string | null } {
  const i = notes.indexOf('To verify:');
  if (i < 0) return { main: notes.trim(), verify: null };
  return { main: notes.slice(0, i).trim(), verify: notes.slice(i + 'To verify:'.length).trim() };
}

/** Words in the "to verify" text that point at a value, per value. The notes are free text, so
    this is a pointer, not a proof: the full text is always shown beside the values. */
const VERIFY_WORDS: Record<string, string[]> = {
  nominal_v: ['nominal voltage'],
  floor_v: ['floor'],
  full_v: ['full voltage'],
  abort_v: ['abort voltage'],
  charge_c: ['charge current', 'charge rate', 'default current', 'standard charge current'],
  max_c: ['maximum current'],
  max_a: ['current limit'],
  temp: ['°c range', 'temperature range', 'charge range'],
  temp_rise: ['temp_rise_abort_c_per_min'],
  ocv: ['ocv'],
  end: ['end current'],
  precharge: ['precharge'],
  storage: ['storage voltage'],
  absorption_v: ['charge voltage'],
  absorption_time: ['absorption time'],
  float_v: ['float voltage'],
  float_c: ['float current', 'float limit', 'float and equalize current'],
  tc: ['coefficient', 'mv/°c', 'mv per °c'],
  equalize: ['equalize'],
  minus_dv: ['-dv'],
  plateau: ['plateau', 'zero-dv'],
  dtdt: ['dt/dt'],
  top_off: ['top-off'],
  trickle: ['trickle'],
};

export function verifyMarks(verify: string | null): Set<string> {
  const s = new Set<string>();
  if (!verify) return s;
  const t = verify.toLowerCase();
  for (const [k, words] of Object.entries(VERIFY_WORDS)) if (words.some((w) => t.includes(w))) s.add(k);
  return s;
}

export interface ProfileRow {
  group: string;
  label: string;
  /** the value per cell (or for any battery: a C-rate, a time) */
  cell: string;
  /** the value for this battery (cells × V, C × capacity), or null when it does not scale */
  pack: string | null;
  /** key for the "to verify" marks */
  vkey?: string;
}

const v3 = (v: number) => `${fmt(v, v < 10 ? 3 : 2).replace(/0$/, '')} V`;
const packV = (v: number, cells: number | null) => (cells ? `${fmt(v * cells, 2)} V` : null);
const cRate = (c: number) => {
  if (c > 0 && c < 1) {
    const inv = 1 / c;
    if (Math.abs(inv - Math.round(inv)) < 1e-6) return `C/${Math.round(inv)}`;
  }
  return `${fmt(c, c < 0.1 ? 3 : 2).replace(/\.?0+$/, '')}C`;
};
const packA = (c: number, cap: number | null) => (cap ? `${fmt(c * cap, 2)} A` : null);
const dur = (s: number) => fmtDuration(s);

/** The key values of a profile, per cell and (with a battery) for the pack. */
export function profileRows(p: Profile, bat: Pick<Battery, 'cells' | 'capacity_ah'> | null = null): ProfileRow[] {
  const n = bat?.cells ?? null;
  const cap = bat?.capacity_ah ?? null;
  const rows: ProfileRow[] = [];
  const add = (group: string, label: string, cell: string, pack: string | null, vkey?: string) => rows.push({ group, label, cell, pack, vkey });

  const g1 = 'Charge';
  if (p.method === 'cccv' && p.cccv) {
    const c = p.cccv;
    add(g1, 'Charge voltage (held in constant voltage)', v3(c.v_cell), packV(c.v_cell, n));
    add(g1, 'End current (the charge ends below it)', cRate(c.term_c), packA(c.term_c, cap), 'end');
    if (c.precharge) add(g1, `Precharge below ${v3(c.precharge.below_v)} (at most ${dur(c.precharge.max_s)})`, cRate(c.precharge.c), packA(c.precharge.c, cap), 'precharge');
    if (isNum(c.storage_v)) add(g1, 'Storage voltage (storage mode)', v3(c.storage_v), packV(c.storage_v, n), 'storage');
  } else if (p.method === 'lead' && p.lead) {
    const l = p.lead;
    add(g1, `Absorption voltage (at ${fmt(l.tc_ref_c, 0)} °C)`, v3(l.absorption_v), packV(l.absorption_v, n), 'absorption_v');
    add(g1, 'Absorption ends below', cRate(l.absorption_end_c), packA(l.absorption_end_c, cap), 'end');
    add(g1, 'Absorption at most', dur(l.absorption_max_s), null, 'absorption_time');
    add(g1, `Float voltage (at ${fmt(l.tc_ref_c, 0)} °C)`, v3(l.float_v), packV(l.float_v, n), 'float_v');
    add(g1, 'Float current limit', cRate(l.float_c), packA(l.float_c, cap), 'float_c');
    add(g1, `Temperature compensation (probe, ${fmt(l.tc_min_c, 0)} to ${fmt(l.tc_max_c, 0)} °C)`, `${fmt(l.tc_v_per_c * 1000, 1)} mV/°C`, n ? `${fmt(l.tc_v_per_c * 1000 * n, 1)} mV/°C` : null, 'tc');
    if (l.equalize_allowed && l.equalize) add(g1, `Equalize (only when asked; ${dur(l.equalize.max_s)}, at most ${cRate(l.equalize.c)})`, v3(l.equalize.v_cell), packV(l.equalize.v_cell, n), 'equalize');
    else add(g1, 'Equalize', 'not allowed', null);
  } else if (p.method === 'nickel' && p.nickel) {
    const k = p.nickel;
    add(g1, 'Voltage cap (the setpoint, not a charge voltage)', v3(k.v_cap), packV(k.v_cap, n));
    if (isNum(k.minus_dv_v)) add(g1, 'Full at a voltage drop (−ΔV) of', `${fmt(k.minus_dv_v * 1000, 1)} mV`, n ? `${fmt(k.minus_dv_v * 1000 * n, 0)} mV` : null, 'minus_dv');
    if (isNum(k.plateau_v)) add(g1, `Full when the voltage rises less than (in ${dur(k.plateau_s)})`, `${fmt(k.plateau_v * 1000, 1)} mV`, n ? `${fmt(k.plateau_v * 1000 * n, 0)} mV` : null, 'plateau');
    if (isNum(k.dtdt_c_per_min)) add(g1, 'Full at a temperature rise of (probe)', `${fmt(k.dtdt_c_per_min, 1)} °C/min`, null, 'dtdt');
    add(g1, 'These are ignored for the first', dur(k.holdoff_s), null);
    if (k.top_off) add(g1, `Top-off for ${dur(k.top_off.time_s)}`, cRate(k.top_off.c), packA(k.top_off.c, cap), 'top_off');
    if (isNum(k.trickle_c)) add(g1, 'Trickle (with “maintain”)', cRate(k.trickle_c), packA(k.trickle_c, cap), 'trickle');
    add(g1, 'Faster than this needs the probe', cRate(k.probe_required_above_c), packA(k.probe_required_above_c, cap));
  } else if (p.method === 'stages' && p.stages) {
    p.stages.forEach((s, k) => {
      const cur = isNum(s.c) ? cRate(s.c) : isNum(s.a) ? `${fmt(s.a, 2)} A` : DASH;
      const ends = [
        isNum(s.end_v) ? `at ${v3(s.end_v)}` : null,
        isNum(s.end_below_c) ? `below ${cRate(s.end_below_c)}` : null,
        isNum(s.end_time_s) ? `after ${dur(s.end_time_s)}` : null,
      ].filter(Boolean);
      add(g1, `Stage ${k + 1}${s.name ? ` (${s.name})` : ''}: ${s.kind.toUpperCase()}, ${cur}, ends ${ends.join(' or ')}`, v3(s.v_cell), packV(s.v_cell, n));
    });
  }

  const g2 = 'Current';
  add(g2, 'Charge current (default)', cRate(p.current.charge_c), packA(p.current.charge_c, cap), 'charge_c');
  add(g2, 'Highest current the profile allows', cRate(p.current.max_c), packA(p.current.max_c, cap), 'max_c');
  if (isNum(p.current.max_a)) add(g2, 'Highest current, whatever the capacity', `${fmt(p.current.max_a, 2)} A`, null, 'max_a');

  const g3 = 'Cell voltages';
  add(g3, 'Nominal', v3(p.cell.nominal_v), packV(p.cell.nominal_v, n), 'nominal_v');
  add(g3, 'Full, at rest (highest a healthy cell shows)', v3(p.cell.full_v), packV(p.cell.full_v, n), 'full_v');
  add(g3, p.cell.floor_v > 0 ? 'Floor (below it: deep-discharged, not charged)' : 'Floor', p.cell.floor_v > 0 ? v3(p.cell.floor_v) : 'none', p.cell.floor_v > 0 ? packV(p.cell.floor_v, n) : null, 'floor_v');
  add(g3, 'The charge stops above', v3(p.cell.abort_v), packV(p.cell.abort_v, n), 'abort_v');

  const g4 = 'Limits';
  const L = p.limits;
  add(g4, 'Charge temperature (probe)', `${fmt(L.temp_min_c, 0)} to ${fmt(L.temp_max_c, 0)} °C`, null, 'temp');
  if (isNum(L.temp_rise_abort_c_per_min)) add(g4, 'Stops at a temperature rise of', `${fmt(L.temp_rise_abort_c_per_min, 1)} °C/min`, null, 'temp_rise');
  add(g4, 'Longest charge', dur(L.max_time_s) + (isNum(L.timer_factor) ? `, or ${fmt(L.timer_factor, 1)} h ÷ C-rate if shorter` : ''), null);
  add(g4, 'Most charge counted', `${fmt(L.max_ah_factor, 2)} × capacity`, cap ? `${fmt(L.max_ah_factor * cap, 2)} Ah` : null);
  add(g4, 'Charge efficiency (for the state of charge)', `${fmt(L.coulomb_eff * 100, 0)} %`, null);
  add(g4, 'Resting voltage table (state of charge)', `${p.ocv.length} points, ${v3(p.ocv[0]?.[1] ?? 0)} to ${v3(p.ocv[p.ocv.length - 1]?.[1] ?? 0)}`, null, 'ocv');
  return rows;
}

// ------------------------------------------------------------------ the battery form

export interface BatteryForm {
  name: string;
  profile_id: string;
  cells: string;
  capacity_ah: string;
  /** "profile": the profile's C-rate decides; "own": max_a */
  limit: 'profile' | 'own';
  max_a: string;
  has_bms: boolean;
  temp_probe: boolean;
  notes: string;
}

export type FormErrors = Partial<Record<'name' | 'profile_id' | 'cells' | 'capacity_ah' | 'max_a' | 'notes', string>>;

export function formOf(b: Battery | null, profileId = ''): BatteryForm {
  return {
    name: b?.name ?? '',
    profile_id: b?.profile_id ?? profileId,
    cells: b ? String(b.cells) : '1',
    capacity_ah: b ? String(b.capacity_ah) : '',
    limit: b && b.max_charge_a !== null ? 'own' : 'profile',
    max_a: b && b.max_charge_a !== null ? String(b.max_charge_a) : '',
    has_bms: b?.has_bms ?? false,
    temp_probe: b?.temp_probe ?? false,
    notes: b?.notes ?? '',
  };
}

/** Length in bytes of UTF-8: the controller stores fixed-size fields (a letter with an accent
    counts 2, many symbols 3 or 4). */
export const utf8Len = (s: string) => new TextEncoder().encode(s).length;
export const NAME_RULE = 'The name must have 1 to 31 characters (fewer with accents or symbols).';
export const NOTES_RULE = 'The notes can have at most 200 characters (fewer with accents or symbols).';

/** The library's rules (docs/spec/api.md, Battery library), with the same sentences as the
    controller. Returns the errors per field and, when there are none, the body to send. */
export function validateBattery(f: BatteryForm, profileIds: string[]): { errors: FormErrors; input: BatteryInput | null } {
  const e: FormErrors = {};
  const name = f.name.trim();
  if (name.length < 1 || utf8Len(name) > 31) e.name = NAME_RULE;
  if (!f.profile_id) e.profile_id = 'Choose a profile.';
  else if (profileIds.length && !profileIds.includes(f.profile_id)) e.profile_id = `The profile “${f.profile_id}” is not built into this firmware; choose another.`;
  const cells = Number(f.cells);
  if (!(f.cells.trim() !== '' && Number.isInteger(cells) && cells >= 1 && cells <= 64)) e.cells = 'The number of cells in series must be a whole number from 1 to 64.';
  const cap = Number(f.capacity_ah);
  if (!(f.capacity_ah.trim() !== '' && Number.isFinite(cap) && cap >= 0.001 && cap <= 10000)) e.capacity_ah = 'The capacity must be from 0.001 Ah to 10000 Ah.';
  let maxA: number | null = null;
  if (f.limit === 'own') {
    maxA = Number(f.max_a);
    if (!(f.max_a.trim() !== '' && Number.isFinite(maxA) && maxA >= 0.001)) e.max_a = 'The maximum charge current must be at least 0.001 A (or let the profile decide).';
  }
  if (utf8Len(f.notes) > 200) e.notes = NOTES_RULE;
  if (Object.keys(e).length) return { errors: e, input: null };
  return {
    errors: e,
    input: { name, profile_id: f.profile_id, cells, capacity_ah: cap, max_charge_a: maxA, has_bms: f.has_bms, temp_probe: f.temp_probe, notes: f.notes },
  };
}

/** The current the profile gives this battery before the check: its C-rate, within the
    profile's and the battery's maxima, down to the supply's 10 mA step. The check has the last
    word (supply, power budget, probe rules). */
export function profileCurrent(p: Profile, b: Pick<Battery, 'capacity_ah' | 'max_charge_a'>, iDig = 2): number {
  let hard = p.current.max_c * b.capacity_ah;
  if (isNum(p.current.max_a)) hard = Math.min(hard, p.current.max_a);
  if (isNum(b.max_charge_a)) hard = Math.min(hard, b.max_charge_a);
  return floorDig(Math.min(p.current.charge_c * b.capacity_ah, hard), iDig);
}

/** The highest current the profile and the battery allow (a user's choice above is refused). */
export function profileMaxCurrent(p: Profile, b: Pick<Battery, 'capacity_ah' | 'max_charge_a'>, iDig = 2): number {
  let hard = p.current.max_c * b.capacity_ah;
  if (isNum(p.current.max_a)) hard = Math.min(hard, p.current.max_a);
  if (isNum(b.max_charge_a)) hard = Math.min(hard, b.max_charge_a);
  return floorDig(hard, iDig);
}

/** Down to the supply's current step: `iDig` decimals (RD6024: 2, i.e. 10 mA; RD6006: 3). */
function floorDig(v: number, dig: number): number {
  const k = 10 ** dig;
  return Math.floor(v * k + 1e-6) / k;
}

// ------------------------------------------------------------------ formats

/** "48 %", or a dash. */
export function fmtSoc(soc: number | null | undefined): string {
  return isNum(soc) ? `${Math.round(Math.max(0, Math.min(1, soc)) * 100)} %` : DASH;
}

/** "42 mΩ ± 4 mΩ", or a dash. Above 10 Ω in ohms. */
export function fmtIr(r: number | null | undefined, unc: number | null | undefined): string {
  if (!isNum(r)) return DASH;
  // one unit and one precision for the value and its uncertainty, chosen by the value
  const big = r >= 10;
  const dig = big ? 2 : r < 0.01 ? 1 : 0;
  const v = (x: number) => (big ? `${fmt(x, dig)} Ω` : `${fmt(x * 1000, dig)} mΩ`);
  return isNum(unc) ? `${v(r)} ± ${v(unc)}` : v(r);
}

/** A duration from milliseconds, or a dash. */
export function fmtMs(ms: number | null | undefined): string {
  return isNum(ms) ? fmtDuration(ms / 1000) : DASH;
}

/** The value of a <input type="datetime-local"> (the browser's local time) as UTC ISO 8601. */
export function localInputToUtc(v: string): string | null {
  if (!/^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}/.test(v)) return null;
  const t = new Date(v).getTime();
  return Number.isFinite(t) ? new Date(t).toISOString().replace(/\.\d+Z$/, 'Z') : null;
}

/** Epoch ms as the value of a <input type="datetime-local"> (local time, minutes). */
export function utcToLocalInput(ms: number): string {
  const d = new Date(ms);
  const p = (n: number) => String(n).padStart(2, '0');
  return `${d.getFullYear()}-${p(d.getMonth() + 1)}-${p(d.getDate())}T${p(d.getHours())}:${p(d.getMinutes())}`;
}

/** Backstop setting names in words. */
export const BACKSTOP_TEXT: Record<string, string> = {
  ovp: 'Over-voltage protection (OVP)',
  ocp: 'Over-current protection (OCP)',
  max_power_w: 'Max Power',
  cutoff_current_a: 'Battery cut-off current (green terminal)',
  cutoff_temp_c: 'Battery cut-off temperature (green terminal)',
};
