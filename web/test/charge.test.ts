/* The Battery screen's logic without React (src/lib/charge.ts, src/store/battery.ts): words,
   phase strips per method, the profile's values per cell and pack, the "to verify" marks, the
   battery form's checks, formats; and the live charge in the app store. */
import { describe, expect, it } from 'vitest';
import type { Charge, ChargeOptions, Profile, Status } from '../src/api/types';
import {
  ABORT_TEXT,
  DONE_TEXT,
  finalVCell,
  fmtIr,
  fmtSoc,
  formOf,
  groupProfiles,
  localInputToUtc,
  needsBms,
  outcomeShort,
  outcomeWords,
  phaseStrip,
  phaseWord,
  profileCurrent,
  profileMaxCurrent,
  profileRows,
  splitNotes,
  utcToLocalInput,
  validateBattery,
  verifyMarks,
} from '../src/lib/charge';
import { applySnapshot, applyStatus, selectCharge, useApp } from '../src/store/app';
import { isEnding, retryDelayMs, shownCharge } from '../src/store/battery';
import { fillProfile } from '../mock/charge';
import { MockDevice } from '../mock/device';

const RAW = Object.values(import.meta.glob('../../profiles/*.json', { eager: true, import: 'default' })) as unknown[];
const PROFILES = RAW.map(fillProfile);
const P = (id: string): Profile => PROFILES.find((p) => p.id === id)!;
const OPTS: ChargeOptions = { terminal: 'battery', current_a: null, finish_by_utc: null, storage: false, equalize: false, maintain: true };
type StripCharge = Pick<Charge, 'phase' | 'outcome' | 'stage' | 'options' | 'first_phase' | 'ended_in'>;
const run = (phase: Charge['phase'], extra: Partial<StripCharge> = {}): StripCharge => ({ phase, outcome: 'running', stage: null, options: OPTS, first_phase: 'cc', ended_in: null, ...extra });
const states = (s: { label: string; state: string }[]) => s.map((x) => `${x.label}:${x.state}`);

describe('phase strips', () => {
  it('cccv: a precharge only when the session started with one, then cc, cv, done', () => {
    const p = P('li-ion-nmc-4v20');
    expect(states(phaseStrip('cccv', p, run('cc')))).toEqual(['constant current:now', 'constant voltage:next', 'done:next']);
    expect(states(phaseStrip('cccv', p, run('cv', { first_phase: 'cc' })))).toEqual(['constant current:done', 'constant voltage:now', 'done:next']);
    expect(states(phaseStrip('cccv', p, run('precharge', { first_phase: 'precharge' })))).toEqual(['precharge:now', 'constant current:next', 'constant voltage:next', 'done:next']);
    expect(states(phaseStrip('cccv', p, run('done', { outcome: 'done', ended_in: 'cv' })))).toEqual(['constant current:done', 'constant voltage:done', 'done:done']);
    // nothing started yet (the check): every step is still to come
    expect(states(phaseStrip('cccv', P('nizn'), run('check')))).toEqual(['constant current:next', 'constant voltage:next', 'done:next']);
  });

  it('lead: bulk, absorption, equalize only when asked, float with maintain, else done', () => {
    const p = P('lead-flooded');
    expect(states(phaseStrip('lead', p, run('cv')))).toEqual(['bulk:done', 'absorption:now', 'float:next']);
    expect(states(phaseStrip('lead', p, run('equalize', { options: { ...OPTS, equalize: true } })))).toEqual(['bulk:done', 'absorption:done', 'equalize:now', 'float:next']);
    expect(states(phaseStrip('lead', p, run('cc', { options: { ...OPTS, maintain: false } })))).toEqual(['bulk:now', 'absorption:next', 'done:next']);
    expect(states(phaseStrip('lead', p, run('float')))).toEqual(['bulk:done', 'absorption:done', 'float:now']);
  });

  it('nickel: cc, top-off as a maybe, trickle only when the profile has it', () => {
    expect(states(phaseStrip('nickel', P('nimh'), run('cc')))).toEqual(['constant current:now', 'top-off:maybe', 'done:next']);
    expect(states(phaseStrip('nickel', P('nicd'), run('top_off')))).toEqual(['constant current:done', 'top-off:now', 'trickle:maybe', 'done:maybe']);
  });

  it('stages: one step per stage, named from the profile', () => {
    const p = P('custom-example-lead-3stage');
    expect(states(phaseStrip('stages', p, run('stage', { stage: { index: 1, count: 3, name: 'absorption' } })))).toEqual(['1 bulk:done', '2 absorption:now', '3 float:next', 'done:next']);
  });

  it('an aborted charge marks the phase it ended in', () => {
    const p = P('li-ion-nmc-4v20');
    expect(states(phaseStrip('cccv', p, run('aborted', { outcome: 'aborted', ended_in: 'cv' })))).toEqual(['constant current:done', 'constant voltage:failed', 'done:next']);
    expect(states(phaseStrip('cccv', p, run('aborted', { outcome: 'aborted', first_phase: 'precharge', ended_in: 'precharge' })))).toEqual(['precharge:failed', 'constant current:next', 'constant voltage:next', 'done:next']);
    // aborted during "check": nothing was reached
    expect(states(phaseStrip('cccv', p, run('aborted', { outcome: 'aborted', ended_in: 'check' })))).toEqual(['constant current:next', 'constant voltage:next', 'done:next']);
  });

  it('phase words follow the method', () => {
    expect(phaseWord('cc', 'lead')).toBe('bulk');
    expect(phaseWord('cv', 'lead')).toBe('absorption');
    expect(phaseWord('cc', 'cccv')).toBe('constant current');
    expect(phaseWord('top_off', 'nickel')).toBe('top-off');
  });
});

describe('words for the end of a charge', () => {
  it('has words for every done and abort reason of the spec', () => {
    expect(Object.keys(DONE_TEXT).sort()).toEqual(['current', 'current_floor', 'current_plateau', 'dtdt', 'minus_dv', 'stages', 'supply_cutoff', 'timer', 'voltage_cap', 'zero_dv'].sort());
    expect(Object.keys(ABORT_TEXT).length).toBe(17);
    expect(outcomeWords({ outcome: 'done', done_reason: 'current', abort_reason: null })).toBe('Done: the current fell below the end current.');
    expect(outcomeWords({ outcome: 'aborted', done_reason: null, abort_reason: 'max_ah' })).toMatch(/^Stopped: more charge went in/);
    expect(outcomeShort({ outcome: 'aborted', done_reason: null, abort_reason: 'stop' })).toBe('stopped');
    expect(outcomeShort({ outcome: 'aborted', done_reason: null, abort_reason: 'over_voltage' })).toBe('aborted');
  });
});

describe('profiles', () => {
  it('groups by family in a fixed order', () => {
    const g = groupProfiles(PROFILES);
    expect(g.map((x) => x.family)).toEqual(['lithium', 'sodium', 'lead-acid', 'nickel', 'capacitor', 'custom']);
    expect(g.reduce((n, x) => n + x.profiles.length, 0)).toBe(PROFILES.length);
  });

  it('gives the values per cell and for the pack', () => {
    const rows = profileRows(P('li-ion-nmc-4v20'), { cells: 4, capacity_ah: 5 });
    const r = (label: string) => rows.find((x) => x.label.startsWith(label))!;
    expect(r('Charge voltage')).toMatchObject({ cell: '4.20 V', pack: '16.80 V' });
    expect(r('End current')).toMatchObject({ cell: 'C/20', pack: '0.25 A' });
    expect(r('Charge current')).toMatchObject({ cell: 'C/2', pack: '2.50 A' });
    expect(r('Most charge counted')).toMatchObject({ pack: '6.00 Ah' });
    const lead = profileRows(P('lead-agm'), { cells: 6, capacity_ah: 20 });
    expect(lead.find((x) => x.label.startsWith('Temperature compensation'))).toMatchObject({ cell: '-3.0 mV/°C', pack: '-18.0 mV/°C' });
    // without a battery: no pack column
    expect(profileRows(P('nimh')).every((x) => x.pack === null)).toBe(true);
  });

  it('shows the "to verify" part of the notes and marks the values it names', () => {
    const p = P('li-ion-nmc-4v20');
    const n = splitNotes(p.notes);
    expect(n.main).toMatch(/^Standard lithium-ion cells/);
    expect(n.verify).toMatch(/^the OCV table is a typical NMC curve/);
    const marks = verifyMarks(n.verify);
    expect([...marks].sort()).toEqual(['floor_v', 'ocv', 'precharge', 'temp_rise']);
    // "to verify" in the middle of a sentence is not the section
    expect(splitNotes("everything marked 'to verify' there applies here").verify).toBeNull();
  });

  it('final voltage per method, BMS rule, profile currents', () => {
    expect(finalVCell(P('li-ion-nmc-4v20'))).toBe(4.2);
    expect(finalVCell(P('li-ion-nmc-4v20'), true)).toBe(3.8);
    expect(finalVCell(P('lead-agm'))).toBe(P('lead-agm').lead!.absorption_v);
    expect(finalVCell(P('custom-example-lead-3stage'))).toBe(2.45);
    expect(needsBms(P('li-ion-nmc-4v20'), 4)).toBe(true);
    expect(needsBms(P('li-ion-nmc-4v20'), 1)).toBe(false);
    expect(needsBms(P('lead-agm'), 6)).toBe(false);
    expect(profileCurrent(P('li-ion-nmc-4v20'), { capacity_ah: 5, max_charge_a: null })).toBe(2.5);
    expect(profileCurrent(P('li-ion-nmc-4v20'), { capacity_ah: 5, max_charge_a: 1.234 })).toBe(1.23);
    expect(profileMaxCurrent(P('li-ion-nmc-4v20'), { capacity_ah: 5, max_charge_a: null })).toBe(5);
    // a supply with 1 mA steps (RD6006: 3 decimals) keeps the mA
    expect(profileCurrent(P('li-ion-nmc-4v20'), { capacity_ah: 2.555, max_charge_a: null }, 3)).toBe(1.277);
    expect(profileCurrent(P('li-ion-nmc-4v20'), { capacity_ah: 2.555, max_charge_a: null })).toBe(1.27);
    expect(profileMaxCurrent(P('li-ion-nmc-4v20'), { capacity_ah: 2.5555, max_charge_a: null }, 3)).toBe(2.555);
  });
});

describe('battery form', () => {
  const ids = PROFILES.map((p) => p.id);
  const good = { ...formOf(null, 'li-ion-nmc-4v20'), name: 'Pack', cells: '4', capacity_ah: '5' };

  it('accepts a valid battery and builds the body', () => {
    const r = validateBattery(good, ids);
    expect(r.errors).toEqual({});
    expect(r.input).toEqual({ name: 'Pack', profile_id: 'li-ion-nmc-4v20', cells: 4, capacity_ah: 5, max_charge_a: null, has_bms: false, temp_probe: false, notes: '' });
    expect(validateBattery({ ...good, limit: 'own', max_a: '1.5' }, ids).input?.max_charge_a).toBe(1.5);
  });

  it('refuses each bad field with the controller’s sentence', () => {
    const e = (f: Partial<typeof good>) => validateBattery({ ...good, ...f }, ids).errors;
    expect(e({ name: ' ' }).name).toBe('The name must have 1 to 31 characters (fewer with accents or symbols).');
    expect(e({ name: 'x'.repeat(32) }).name).toBeDefined();
    // bytes of UTF-8: 16 letters with accents are 32 bytes
    expect(e({ name: 'é'.repeat(16) }).name).toBeDefined();
    expect(e({ name: 'é'.repeat(15) }).name).toBeUndefined();
    expect(e({ profile_id: '' }).profile_id).toBe('Choose a profile.');
    expect(e({ profile_id: 'nope' }).profile_id).toMatch(/not built into this firmware/);
    expect(e({ cells: '0' }).cells).toBe('The number of cells in series must be a whole number from 1 to 64.');
    expect(e({ cells: '2.5' }).cells).toBeDefined();
    expect(e({ cells: '65' }).cells).toBeDefined();
    expect(e({ capacity_ah: '0' }).capacity_ah).toBe('The capacity must be from 0.001 Ah to 10000 Ah.');
    expect(e({ capacity_ah: '0.0005' }).capacity_ah).toBeDefined();
    expect(e({ capacity_ah: '0.001' }).capacity_ah).toBeUndefined();
    expect(e({ limit: 'own', max_a: '0.0009' }).max_a).toBeDefined();
    expect(e({ capacity_ah: '' }).capacity_ah).toBeDefined();
    expect(e({ limit: 'own', max_a: '' }).max_a).toMatch(/at least 0\.001 A/);
    expect(e({ notes: 'é'.repeat(101) }).notes).toBe('The notes can have at most 200 characters (fewer with accents or symbols).');
  });

  it('agrees with the mock device on what it refuses', () => {
    const dev = new MockDevice({ profiles: RAW });
    const send = (f: typeof good) => {
      const local = validateBattery(f, ids);
      const body = local.input ?? { name: f.name, profile_id: f.profile_id, cells: Number(f.cells), capacity_ah: Number(f.capacity_ah), max_charge_a: f.limit === 'own' ? Number(f.max_a) : null, has_bms: f.has_bms, temp_probe: f.temp_probe, notes: f.notes };
      const r = dev.handle({ method: 'POST', path: '/api/batteries', query: {}, body, csrf: true });
      return { local: Object.values(local.errors)[0] ?? null, server: r.status === 200 ? null : (r.body as { error: string }).error };
    };
    for (const f of [good, { ...good, name: '' }, { ...good, name: 'é'.repeat(16) }, { ...good, cells: '65' }, { ...good, capacity_ah: '20000' }, { ...good, capacity_ah: '0.0005' }, { ...good, limit: 'own' as const, max_a: '0.0005' }, { ...good, notes: 'x'.repeat(201) }]) {
      const r = send(f);
      expect(r.server).toBe(r.local);
    }
  });
});

describe('formats', () => {
  it('state of charge, internal resistance, times', () => {
    expect(fmtSoc(0.484)).toBe('48 %');
    expect(fmtSoc(1.2)).toBe('100 %');
    expect(fmtSoc(null)).toBe('—');
    // one precision for the value and its uncertainty, chosen by the value
    expect(fmtIr(0.042, 0.004)).toBe('42 mΩ ± 4 mΩ');
    expect(fmtIr(0.0068, 0.0012)).toBe('6.8 mΩ ± 1.2 mΩ');
    expect(fmtIr(0.0421, null)).toBe('42 mΩ');
    expect(fmtIr(12.5, 0.5)).toBe('12.50 Ω ± 0.50 Ω');
    expect(fmtIr(null, 0.1)).toBe('—');
    const ms = Date.parse('2026-12-18T18:30:00Z');
    expect(localInputToUtc(utcToLocalInput(ms))).toBe('2026-12-18T18:30:00Z');
    expect(localInputToUtc('')).toBeNull();
  });
});

describe('the live charge', () => {
  it('comes from the heartbeat as well as the WebSocket state; an ended one stays until put away', () => {
    const dev = new MockDevice();
    useApp.setState({ status: null, supply: null });
    applySnapshot(dev.state(), [], []);
    const c = { battery: { id: 'b1', name: 'x' }, started_utc: '2026-12-18T10:00:00Z', outcome: 'running' } as Charge;
    applyStatus({ ...dev.status(false), charge: c } as Status, 1);
    expect(useApp.getState().supply?.charge).toBe(c);
    applyStatus({ ...dev.status(false), charge: null } as Status, 2);
    expect(useApp.getState().supply?.charge).toBeNull();
    const done = { ...c, outcome: 'done' } as Charge;
    expect(shownCharge(c, { last: done, dismissed: null })).toBe(c);
    expect(shownCharge(null, { last: done, dismissed: null })).toBe(done);
    expect(shownCharge(null, { last: done, dismissed: 'b1@2026-12-18T10:00:00Z' })).toBeNull();
  });
});

describe('a session that has just ended', () => {
  const run = { battery: { id: 'b1', name: 'x' }, started_utc: '2026-12-18T10:00:00Z', outcome: 'running' } as Charge;
  it('is shown as ending while its result is fetched, only when the live state is known', () => {
    expect(isEnding(run, null, true)).toBe(true);
    expect(isEnding(run, run, true)).toBe(false);
    expect(isEnding(run, null, false)).toBe(false);
    expect(isEnding({ ...run, outcome: 'done' } as Charge, null, true)).toBe(false);
    expect(isEnding(null, null, true)).toBe(false);
  });

  it('fetches the result again with a growing pause, at most 30 s', () => {
    expect([0, 1, 2, 3, 4, 5, 6].map(retryDelayMs)).toEqual([1000, 2000, 4000, 8000, 16000, 30000, 30000]);
  });

  it('the WebSocket state wins over the heartbeat copy (up to 1 s old)', () => {
    const dev = new MockDevice();
    const st = { ...dev.status(false), charge: run } as Status;
    expect(selectCharge({ supply: { ...dev.state(), charge: null }, status: st })).toBeNull();
    expect(selectCharge({ supply: null, status: st })).toBe(run);
    expect(selectCharge({ supply: null, status: null })).toBeNull();
  });
});
