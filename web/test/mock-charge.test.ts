/* The mock's battery charging (web/mock/charge.ts and its routes in device.ts): it is the UI
   tests' stand-in for the firmware, so it must follow docs/spec/api.md "Battery charging" and
   the phases of docs/spec/charging.md. */
import { describe, expect, it } from 'vitest';
import type { Battery, Charge, ChargeCheck, ChargeSession, Profile, Status } from '../src/api/types';
import { BatteryModel, fillProfile, ocvAt, plausibleCells, socFromOcv } from '../mock/charge';
import { ADMIN_PIN, MockDevice } from '../mock/device';

const RAW = Object.values(import.meta.glob('../../profiles/*.json', { eager: true, import: 'default' })) as unknown[];

function device(speed = 2000) {
  let t = 1_000_000;
  const d = new MockDevice({ now: () => t, profiles: RAW, chargeSpeed: speed });
  const call = (method: string, path: string, body?: unknown, cookie?: string) => d.handle({ method, path, query: {}, body, cookie, csrf: true });
  const step = (ms: number) => {
    for (let k = 0; k < ms / 200; k++) {
      t += 200;
      d.tick();
    }
  };
  const admin = (call('POST', '/api/admin/unlock', { pin: ADMIN_PIN }).headers?.['Set-Cookie'] ?? '').split(';')[0];
  call('POST', '/api/time', { unix_ms: Date.parse('2026-12-18T10:00:00Z') });
  const simBattery = (battery: Record<string, unknown>) => call('POST', '/api/sim', { enabled: true, load: 'battery', battery }, admin);
  const addBattery = (b: Partial<Battery>) => call('POST', '/api/batteries', { name: 'Pack', profile_id: 'li-ion-nmc-4v20', cells: 4, capacity_ah: 5, max_charge_a: null, has_bms: true, temp_probe: false, notes: '', ...b }).body as { battery: Battery };
  const charge = () => (call('GET', '/api/charge').body as { charge: Charge | null }).charge;
  /** runs until the session ends or the time is up; returns the phases seen in order */
  const runToEnd = (maxMs = 120_000) => {
    const phases: string[] = [];
    for (let ms = 0; ms < maxMs; ms += 200) {
      step(200);
      const c = charge();
      if (c && phases[phases.length - 1] !== c.phase) phases.push(c.phase);
      if (!c?.active) break;
    }
    return phases;
  };
  return { d, call, step, admin, simBattery, addBattery, charge, runToEnd };
}

const OPTS = { terminal: 'output', current_a: null, finish_by_utc: null, storage: false, equalize: false, maintain: true };

describe('mock charge profiles', () => {
  it('lists every built-in profile with the defaults filled in, sorted by family and id', () => {
    const { call } = device();
    const list = (call('GET', '/api/charge/profiles').body as { profiles: Profile[] }).profiles;
    expect(list.length).toBe(RAW.length);
    expect(list.length).toBeGreaterThanOrEqual(20);
    const keys = list.map((p) => `${p.family}/${p.id}`);
    expect(keys).toEqual([...keys].sort());
    expect(list.every((p) => p.builtin)).toBe(true);
    const nmc = list.find((p) => p.id === 'li-ion-nmc-4v20')!;
    expect(nmc.cccv?.precharge?.below_v).toBe(3.0);
    expect(nmc.current.max_a).toBeNull();
    const stages = list.find((p) => p.method === 'stages')!;
    expect(stages.stages?.[0].a).toBeNull(); // missing optional fields are null, never absent
  });

  it('OCV table: linear between points, lowest state of charge on a flat part', () => {
    const t: [number, number][] = [
      [0, 3.0],
      [0.5, 3.3],
      [0.7, 3.3],
      [1, 3.6],
    ];
    expect(ocvAt(t, 0.25)).toBeCloseTo(3.15, 5);
    expect(socFromOcv(t, 3.15)).toBeCloseTo(0.25, 5);
    expect(socFromOcv(t, 3.3)).toBeCloseTo(0.5, 5);
    expect(socFromOcv(t, 2.5)).toBe(0);
  });

  it('plausible cell counts follow the floor and full voltages', () => {
    const nmc = fillProfile(RAW.find((r) => (r as { id: string }).id === 'li-ion-nmc-4v20'));
    expect(plausibleCells(14.8, nmc, 60)).toEqual({ min: 4, max: 7 });
    expect(plausibleCells(0, nmc, 60).min).toBeGreaterThan(plausibleCells(0, nmc, 60).max);
  });

  it('the battery model rests at its OCV and rises under charge', () => {
    const nmc = fillProfile(RAW.find((r) => (r as { id: string }).id === 'li-ion-nmc-4v20'));
    const b = new BatteryModel(nmc, 4, 5, 0.3, false);
    expect(b.emf()).toBeCloseTo(4 * 3.68, 2);
    b.advance(2.5, 3600);
    expect(b.soc).toBeCloseTo(0.3 + (2.5 * 0.99) / 5, 2);
    expect(b.emf()).toBeGreaterThan(4 * 3.68);
  });
});

describe('mock battery library', () => {
  it('adds, refuses bad fields with a sentence, edits, lists sessions and deletes', () => {
    const { call, addBattery } = device();
    expect((call('GET', '/api/batteries').body as { batteries: Battery[] }).batteries.map((b) => b.name)).toEqual(['Drone pack 1']);
    const b = addBattery({ name: 'Bike' }).battery;
    expect(b.id).toBe('b2');
    expect(b.created_utc).toBe('2026-12-18T10:00:00Z');
    const bad = call('POST', '/api/batteries', { name: '', profile_id: 'li-ion-nmc-4v20', cells: 4, capacity_ah: 5, max_charge_a: null, has_bms: true, temp_probe: false, notes: '' });
    expect(bad.status).toBe(422);
    expect((bad.body as { error: string }).error).toBe('The name must have 1 to 31 characters (fewer with accents or symbols).');
    expect(call('PUT', '/api/batteries/b2', { cells: 65 }).status).toBe(422);
    expect(call('PUT', '/api/batteries/b2', { profile_id: 'nope' }).status).toBe(422);
    const upd = call('PUT', '/api/batteries/b2', { cells: 3 });
    expect((upd.body as { battery: Battery }).battery.cells).toBe(3);
    expect((call('GET', '/api/batteries/b2/sessions').body as { sessions: unknown[] }).sessions).toEqual([]);
    expect(call('DELETE', '/api/batteries/b2').status).toBe(200);
    expect(call('DELETE', '/api/batteries/b2').status).toBe(404);
    // ids are never reused
    expect(addBattery({ name: 'Next' }).battery.id).toBe('b3');
  });

  it('holds at most 32 batteries', () => {
    const { call, addBattery } = device();
    for (let k = 0; k < 31; k++) addBattery({ name: `B${k}` });
    const r = call('POST', '/api/batteries', { name: 'one too many', profile_id: 'li-ion-nmc-4v20', cells: 1, capacity_ah: 1, max_charge_a: null, has_bms: false, temp_probe: false, notes: '' });
    expect(r.status).toBe(409);
  });
});

describe('mock pre-check', () => {
  it('a resistor is no battery: the supply sees no battery on the green terminal', () => {
    const { call } = device();
    const r = call('POST', '/api/charge/check', { battery_id: 'b1', profile_id: null, options: { ...OPTS, terminal: 'battery' } });
    expect(r.status).toBe(200);
    const c = (r.body as { check: ChargeCheck }).check;
    expect(c.ok).toBe(false);
    expect(c.message).toMatch(/does not see a battery on the green battery terminal/);
  });

  it('refuses a wrong cell count with the plausible counts, the BMS rule and the 60 V rule', () => {
    const { call, simBattery, addBattery } = device();
    expect(simBattery({ profile_id: 'li-ion-nmc-4v20', cells: 4, capacity_ah: 5, soc: 0.3, temp_probe: false }).status).toBe(200);
    const three = addBattery({ name: '3S', cells: 3 }).battery;
    let c = (call('POST', '/api/charge/check', { battery_id: three.id, profile_id: null, options: OPTS }).body as { check: ChargeCheck }).check;
    expect(c.ok).toBe(false);
    expect(c.message).toMatch(/V is too high for 3 cells of NMC \(at most 12\.60 V at rest, 4\.2 V per cell\)\. It fits 4 to 7 cells\.$/);
    expect(c.plausible_cells).toEqual({ min: 4, max: 7 });
    const noBms = addBattery({ name: 'no BMS', has_bms: false }).battery;
    c = (call('POST', '/api/charge/check', { battery_id: noBms.id, profile_id: null, options: OPTS }).body as { check: ChargeCheck }).check;
    expect(c.message).toBe('A pack of 4 NMC cells needs a BMS or a balancing circuit: this firmware cannot see single cells.');
    const big = addBattery({ name: '15S', cells: 15 }).battery;
    c = (call('POST', '/api/charge/check', { battery_id: big.id, profile_id: null, options: OPTS }).body as { check: ChargeCheck }).check;
    expect(c.message).toMatch(/This battery can reach 63\.00 V .* A higher battery voltage damages the supply\./);
    c = (call('POST', '/api/charge/check', { battery_id: 'b1', profile_id: null, options: OPTS }).body as { check: ChargeCheck }).check;
    expect(c.ok).toBe(true);
    expect(c.message).toMatch(/^Ready: 4 cells of NMC, to 16\.80 V at /);
    expect(c.soc).toBeCloseTo(0.3, 1);
    expect(c.first_phase).toBe('cc');
  });

  it('answers 409 with a sentence when the battery cannot be checked now', () => {
    const { call, simBattery } = device();
    simBattery({ profile_id: 'li-ion-nmc-4v20', cells: 4, capacity_ah: 5, soc: 0.3, temp_probe: false });
    call('POST', '/api/output', { v_set: 5, i_set: 0.1, on: true });
    const on = call('POST', '/api/charge/check', { battery_id: 'b1', profile_id: null, options: OPTS });
    expect(on.status).toBe(409);
    expect((on.body as { error: string }).error).toMatch(/output is on/);
    call('POST', '/api/output', { on: false });
    call('POST', '/api/_mock', { link: 'lost' });
    const lost = call('POST', '/api/charge/check', { battery_id: 'b1', profile_id: null, options: OPTS });
    expect(lost.status).toBe(409);
    expect((lost.body as { error: string }).error).toMatch(/does not answer/);
    call('POST', '/api/_mock', { link: 'ok' });
    expect(call('POST', '/api/charge/check', { battery_id: 'b1', profile_id: null, options: { ...OPTS, terminal: undefined } }).status).toBe(422);
    expect(call('POST', '/api/charge/check', { battery_id: 'b9', profile_id: null, options: OPTS }).status).toBe(422);
  });

  it('the green terminal needs the supply’s battery mode', () => {
    const { call, simBattery } = device();
    simBattery({ profile_id: 'li-ion-nmc-4v20', cells: 4, capacity_ah: 5, soc: 0.3, temp_probe: false });
    call('POST', '/api/_mock', { battery_mode: false });
    const c = (call('POST', '/api/charge/check', { battery_id: 'b1', profile_id: null, options: { ...OPTS, terminal: 'battery' } }).body as { check: ChargeCheck }).check;
    expect(c.ok).toBe(false);
    expect(c.message).toMatch(/battery mode is off/);
    call('POST', '/api/_mock', { battery_mode: true });
    expect((call('POST', '/api/charge/check', { battery_id: 'b1', profile_id: null, options: { ...OPTS, terminal: 'battery' } }).body as { check: ChargeCheck }).check.ok).toBe(true);
  });

  it('without the library: 503 for the battery endpoints and a battery_id, an inline battery still charges', () => {
    const { call, simBattery } = device();
    simBattery({ profile_id: 'li-ion-nmc-4v20', cells: 4, capacity_ah: 5, soc: 0.3, temp_probe: false });
    call('POST', '/api/_mock', { library_ok: false });
    expect(call('GET', '/api/batteries').status).toBe(503);
    expect(call('POST', '/api/charge/check', { battery_id: 'b1', profile_id: null, options: OPTS }).status).toBe(503);
    const inline = { name: 'Inline', profile_id: 'li-ion-nmc-4v20', cells: 4, capacity_ah: 5, max_charge_a: null, has_bms: true, temp_probe: false, notes: '' };
    expect(call('POST', '/api/charge/start', { battery: inline, profile_id: null, options: OPTS }).status).toBe(200);
    call('POST', '/api/charge/stop');
  });

  it('a battery whose profile is no longer built in stays listed; check and start answer 422', () => {
    const { call, simBattery } = device();
    simBattery({ profile_id: 'li-ion-nmc-4v20', cells: 4, capacity_ah: 5, soc: 0.3, temp_probe: false });
    call('POST', '/api/_mock', { orphan_battery: true });
    const old = (call('GET', '/api/batteries').body as { batteries: Battery[] }).batteries.find((b) => b.profile_id === 'li-ion-old-4v15')!;
    expect(old).toBeDefined();
    for (const path of ['/api/charge/check', '/api/charge/start']) {
      const r = call('POST', path, { battery_id: old.id, profile_id: null, options: OPTS });
      expect(r.status).toBe(422);
      expect((r.body as { error: string }).error).toMatch(/no longer built into this firmware\. Edit the battery and choose another profile\./);
    }
    // a change that keeps the old profile is refused; choosing a built-in one fixes it
    expect(call('PUT', `/api/batteries/${old.id}`, { name: 'Old pack 2' }).status).toBe(422);
    expect(call('PUT', `/api/batteries/${old.id}`, { profile_id: 'li-ion-nmc-4v20' }).status).toBe(200);
  });

  it('a refused start answers 422 with the check', () => {
    const { call, simBattery, addBattery } = device();
    simBattery({ profile_id: 'li-ion-nmc-4v20', cells: 4, capacity_ah: 5, soc: 0.3, temp_probe: false });
    const three = addBattery({ name: '3S', cells: 3 }).battery;
    const r = call('POST', '/api/charge/start', { battery_id: three.id, profile_id: null, options: OPTS });
    expect(r.status).toBe(422);
    const body = r.body as { error: string; check: ChargeCheck };
    expect(body.check.ok).toBe(false);
    expect(body.error).toBe(body.check.message);
  });
});

describe('mock charge sessions', () => {
  it('cccv: constant current, constant voltage, done; the history keeps it', () => {
    const { d, call, simBattery, charge, runToEnd } = device();
    simBattery({ profile_id: 'li-ion-nmc-4v20', cells: 4, capacity_ah: 5, soc: 0.3, temp_probe: false });
    const st = call('POST', '/api/charge/start', { battery_id: 'b1', profile_id: null, options: OPTS });
    expect(st.status).toBe(200);
    expect(d.state().owner).toBe('charger');
    expect((call('GET', '/api/status').body as Status).charge?.battery.id).toBe('b1');
    expect(call('POST', '/api/output', { v_set: 3 }).status).toBe(409);
    expect(call('PUT', '/api/batteries/b1', { cells: 3 }).status).toBe(409);
    expect(call('DELETE', '/api/batteries/b1').status).toBe(409);
    const phases = runToEnd();
    expect(phases).toEqual(['cc', 'cv', 'done']);
    const c = charge()!;
    expect(c.outcome).toBe('done');
    expect(c.done_reason).toBe('current');
    expect(c.soc).toBe(1);
    expect(c.ir_ohm).toBeGreaterThan(0);
    expect(c.ah).toBeGreaterThan(3);
    expect(d.state().owner).toBe('manual');
    expect(d.state().out.on).toBe(false);
    // the last state message with the session shows it ended; the ones after it have null
    const msgs = d.drain();
    const sm = msgs.find((m) => m.type === 'state');
    expect(sm && sm.type === 'state' ? sm.state.charge?.outcome : null).toBe('done');
    expect(d.state().charge).toBeNull();
    expect(c.first_phase).toBe('cc');
    expect(c.ended_in).toBe('cv');
    expect(c.v).toBeNull();
    expect(c.i).toBeNull();
    expect(c.remaining_ms).toBeNull();
    const ss = (call('GET', '/api/batteries/b1/sessions').body as { sessions: ChargeSession[] }).sessions;
    expect(ss.length).toBe(1);
    expect(ss[0].outcome).toBe('done');
    expect(ss[0].soc_start).toBeCloseTo(0.3, 1);
    const names = msgs.flatMap((m) => (m.type === 'event' ? [m.event.name] : []));
    const lv = (n: string) => msgs.flatMap((m) => (m.type === 'event' && m.event.name === n ? [m.event.level] : []))[0];
    expect(lv('charge_started')).toBe('info');
    expect(lv('charge_done')).toBe('info');
    expect(names).toContain('charge_started');
    expect(names).toContain('charge_phase');
    expect(names).toContain('charge_ir');
    expect(names).toContain('charge_done');
  });

  it('lead: bulk, absorption, float until stopped; Stop charge ends it without the latch', () => {
    const { d, call, simBattery, addBattery, charge, runToEnd } = device();
    simBattery({ profile_id: 'lead-agm', cells: 6, capacity_ah: 20, soc: 0.5, temp_probe: false });
    const b = addBattery({ name: 'Car', profile_id: 'lead-agm', cells: 6, capacity_ah: 20, has_bms: false }).battery;
    expect(call('POST', '/api/charge/start', { battery_id: b.id, profile_id: null, options: OPTS }).status).toBe(200);
    const phases = runToEnd(30_000);
    expect(phases.slice(0, 3)).toEqual(['cc', 'cv', 'float']);
    expect(charge()!.charged).toBe(true);
    expect(charge()!.phase_name).toBe('float');
    const r = call('POST', '/api/charge/stop');
    expect((r.body as { charge: Charge }).charge.abort_reason).toBe('stop');
    expect(d.state().stop_latched).toBe(false);
    expect(d.state().out.on).toBe(false);
  });

  it('nickel with the probe: constant current, ended by the voltage drop or the temperature, then top-off', () => {
    const { call, simBattery, addBattery, charge, runToEnd } = device();
    simBattery({ profile_id: 'nimh', cells: 8, capacity_ah: 2, soc: 0.2, temp_probe: true });
    const b = addBattery({ name: 'NiMH', profile_id: 'nimh', cells: 8, capacity_ah: 2, has_bms: false, temp_probe: true }).battery;
    const st = call('POST', '/api/charge/start', { battery_id: b.id, profile_id: null, options: OPTS });
    expect(st.status).toBe(200);
    const phases = runToEnd();
    expect(phases).toEqual(['cc', 'top_off', 'done']);
    expect(['minus_dv', 'dtdt', 'zero_dv']).toContain(charge()!.done_reason);
  });

  it('nickel without the probe charges at C/10 and ends by the timer', () => {
    const { call, simBattery, addBattery, charge, runToEnd } = device(20000);
    simBattery({ profile_id: 'nimh', cells: 8, capacity_ah: 2, soc: 0.2, temp_probe: false });
    const b = addBattery({ name: 'NiMH', profile_id: 'nimh', cells: 8, capacity_ah: 2, has_bms: false }).battery;
    const chk = (call('POST', '/api/charge/check', { battery_id: b.id, profile_id: null, options: OPTS }).body as { check: ChargeCheck }).check;
    expect(chk.i_charge).toBe(0.2);
    expect(chk.notes.join(' ')).toMatch(/No temperature probe: the charge runs at C\/10/);
    call('POST', '/api/charge/start', { battery_id: b.id, profile_id: null, options: OPTS });
    runToEnd();
    expect(charge()!.done_reason).toBe('timer');
  });

  it('a stage list runs its stages in order', () => {
    const { call, simBattery, addBattery, charge, runToEnd } = device();
    simBattery({ profile_id: 'custom-example-lead-3stage', cells: 6, capacity_ah: 10, soc: 0.4, temp_probe: false });
    const b = addBattery({ name: 'Stages', profile_id: 'custom-example-lead-3stage', cells: 6, capacity_ah: 10, has_bms: false }).battery;
    expect(call('POST', '/api/charge/start', { battery_id: b.id, profile_id: null, options: OPTS }).status).toBe(200);
    const seen = new Set<number>();
    for (let k = 0; k < 600 && charge()?.active; k++) {
      runToEnd(200);
      const c = charge();
      if (c?.stage) seen.add(c.stage.index);
    }
    expect([...seen]).toEqual([0, 1, 2]);
    expect(charge()!.done_reason).toBe('stages');
  });

  it('switching the output off ends the charge as a stop; protection and sim are refused meanwhile; OVP/OCP come back', () => {
    const { d, call, simBattery, charge, step, admin } = device();
    simBattery({ profile_id: 'li-ion-nmc-4v20', cells: 4, capacity_ah: 5, soc: 0.3, temp_probe: false });
    const before = { ovp: d.ovp, ocp: d.ocp };
    call('POST', '/api/charge/start', { battery_id: 'b1', profile_id: null, options: OPTS });
    step(400);
    expect(d.ovp).not.toBe(before.ovp);
    expect(charge()!.backstop!.not_set).toEqual(['max_power_w', 'cutoff_current_a']);
    expect(call('PUT', '/api/protection', { ovp: 20 }).status).toBe(409);
    expect(call('POST', '/api/sim', { enabled: true, load: 'resistor' }, admin).status).toBe(409);
    expect(call('POST', '/api/output', { on: false }).status).toBe(200);
    expect(charge()!.abort_reason).toBe('stop');
    expect(d.state().stop_latched).toBe(false);
    expect({ ovp: d.ovp, ocp: d.ocp }).toEqual(before);
  });

  it('STOP ends a running charge at once and latches', () => {
    const { d, call, simBattery, charge, step } = device();
    simBattery({ profile_id: 'li-ion-nmc-4v20', cells: 4, capacity_ah: 5, soc: 0.3, temp_probe: false });
    call('POST', '/api/charge/start', { battery_id: 'b1', profile_id: null, options: OPTS });
    step(400);
    d.stop();
    const c = charge()!;
    expect(c.outcome).toBe('aborted');
    expect(c.abort_reason).toBe('stop');
    expect(c.ended_in).toBe('cc');
    expect(d.drain().flatMap((m) => (m.type === 'event' && m.event.name === 'charge_aborted' ? [m.event.level] : []))).toEqual(['warning']);
    expect(d.state().stop_latched).toBe(true);
    expect(d.state().owner).toBe('manual');
    expect(call('POST', '/api/charge/check', { battery_id: 'b1', profile_id: null, options: OPTS }).status).toBe(409);
  });

  it('a lost link holds the session, then aborts it after 10 s', () => {
    const { call, simBattery, charge, step } = device(10);
    simBattery({ profile_id: 'li-ion-nmc-4v20', cells: 4, capacity_ah: 5, soc: 0.3, temp_probe: false });
    call('POST', '/api/charge/start', { battery_id: 'b1', profile_id: null, options: OPTS });
    step(1000);
    call('POST', '/api/_mock', { link: 'lost' });
    step(600);
    expect(charge()!.text).toMatch(/Waiting for measurements/);
    step(1000);
    expect(charge()!.abort_reason).toBe('link_lost');
    call('POST', '/api/_mock', { link: 'ok' });
  });

  it('finish by: the current follows from the time left', () => {
    const { call, simBattery } = device();
    simBattery({ profile_id: 'li-ion-nmc-4v20', cells: 4, capacity_ah: 5, soc: 0.3, temp_probe: false });
    const at = new Date(Date.parse('2026-12-18T10:00:00Z') + 5 * 3600_000).toISOString();
    const c = (call('POST', '/api/charge/check', { battery_id: 'b1', profile_id: null, options: { ...OPTS, finish_by_utc: at } }).body as { check: ChargeCheck }).check;
    expect(c.ok).toBe(true);
    expect(c.notes.join(' ')).toMatch(/To finish by then, the charge runs at 0\.8\d A\./);
    const soon = new Date(Date.parse('2026-12-18T10:00:00Z') + 5 * 60_000).toISOString();
    const c2 = (call('POST', '/api/charge/check', { battery_id: 'b1', profile_id: null, options: { ...OPTS, finish_by_utc: soon } }).body as { check: ChargeCheck }).check;
    expect(c2.message).toMatch(/less than 10 min away/);
  });
});
