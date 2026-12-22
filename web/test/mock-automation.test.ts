/* The mock's automation (web/mock/automation.ts and its routes in device.ts): the UI tests'
   stand-in for the firmware, so it must follow docs/spec/api.md "Automation" and the rules and
   sentences of docs/spec/automation.md. */
import { describe, expect, it } from 'vitest';
import type { AutoOff, Program, ProgramInfo, Run, RunCheck, RunResults, Status } from '../src/api/types';
import { confirmedMode, dur, parseProgram } from '../mock/automation';
import { ADMIN_PIN, MockDevice, resultsFileName } from '../mock/device';

const FILES = import.meta.glob('../../programs/*.json', { eager: true, import: 'default' }) as Record<string, unknown>;
const PROFILES = Object.values(import.meta.glob('../../profiles/*.json', { eager: true, import: 'default' })) as unknown[];
const BUILTIN = Object.entries(FILES).map(([f, program]) => ({ id: `builtin:${f.replace(/^.*\//, '').replace(/\.json$/, '')}`, program }));

function device(speed = 10) {
  let t = 1_000_000;
  const d = new MockDevice({ now: () => t, programs: BUILTIN, profiles: PROFILES });
  const call = (method: string, path: string, body?: unknown, cookie?: string) => d.handle({ method, path, query: {}, body, cookie, csrf: true });
  const step = (ms: number) => {
    for (let k = 0; k < ms / 200; k++) {
      t += 200;
      d.tick();
    }
  };
  call('POST', '/api/time', { unix_ms: Date.parse('2026-12-18T10:00:00Z') });
  call('POST', '/api/_mock', { auto_speed: speed, auto_confirm_ms: 400 });
  const run = () => (call('GET', '/api/run').body as { run: Run | null }).run;
  const start = (body: unknown) => call('POST', '/api/run/start', body);
  /** runs until the run is no longer active or the time is up; returns the outcomes seen */
  const runToEnd = (maxMs = 120_000) => {
    const seen: string[] = [];
    for (let ms = 0; ms < maxMs; ms += 200) {
      step(200);
      const r = run();
      if (r && seen[seen.length - 1] !== r.outcome) seen.push(r.outcome);
      if (r && (r.outcome === 'done' || r.outcome === 'aborted')) break;
    }
    return seen;
  };
  const status = () => call('GET', '/api/status').body as Status;
  return { d, call, step, run, start, runToEnd, status, now: () => t };
}

const soft = { builder: { kind: 'soft_start', v: 12, i: 2, ramp_s: 5 } };
/** two of the four at once */
const soft2 = () => ({ ...soft, program_id: 'builtin:soft-start-12v' });

describe('mock programs', () => {
  it('lists the built-in examples first, each valid and filled in', () => {
    const { call } = device();
    const list = (call('GET', '/api/programs').body as { programs: ProgramInfo[] }).programs;
    expect(list.length).toBe(BUILTIN.length);
    expect(list.every((p) => p.builtin && p.id.startsWith('builtin:'))).toBe(true);
    const burn = list.find((p) => p.id === 'builtin:burn-in-cycle')!;
    expect(burn.steps).toBe(8);
    expect(burn.end).toBe('off');
    const led = list.find((p) => p.id === 'builtin:led-iv-sweep')!;
    expect(led.measures).toBe(21);
    const one = call('GET', '/api/programs/builtin%3Aled-iv-sweep').body as { program: Program };
    expect(one.program.steps[1]).toEqual({ measure: { settle_s: 0.5, samples: 3 } });
    expect(one.program.abort_if).toEqual([]);
  });

  it('refuses a broken program with every problem, at its step or JSON path', () => {
    const { call } = device();
    const bad = { format: 1, name: 'Bad', max_duration_s: 10, steps: [{ ramp: { v: 5, time_s: 2 } }, { hold: { time_s: 30 } }, { repeat: { times: 2, steps: [{ set: { on: true } }] } }] };
    const r = call('POST', '/api/programs', bad);
    expect(r.status).toBe(422);
    const problems = (r.body as { problems: string[] }).problems;
    expect(problems).toContain("Step 1 must be a set that gives both v and i: a program never starts from whatever the supply's knobs were left at.");
    expect(problems).toContain('Step 3 (repeat): its block needs a step that takes time (hold, wait_until, measure, or a ramp that moves).');
    expect(problems.some((p) => p.startsWith('The steps alone take at least 32 s'))).toBe(true);
    const json = call('POST', '/api/programs', { ...bad, steps: [{ set: { v: 1, i: 1 } }, { repeat: { times: 2, steps: [{ ramp: { v: 3, rate: 1, time_s: 2 } }] } }] });
    expect((json.body as { problems: string[] }).problems).toEqual(['steps[1].repeat.steps[0].ramp: give either rate (per second) or time_s, not both.']);
    expect(parseProgram({ format: 1, name: 'x', max_duration_s: 5, steps: [{ set: { v: 1, i: 1, on: false } }, { measure: {} }] }).problems).toEqual(['Step 2 (measure): the output is off here; a measurement needs it on.']);
  });

  it('a start with the revision of an old check is refused (409) with the check of the current version', () => {
    const { call, run } = device();
    const p = (call('GET', '/api/programs/builtin%3Asoft-start-12v').body as { program: Program }).program;
    const id = (call('POST', '/api/programs', { ...p, name: 'Mine' }).body as { info: ProgramInfo }).info.id;
    const info = (call('GET', `/api/programs/${id}`).body as { info: ProgramInfo }).info;
    expect(info.revision).toMatch(/^[0-9a-f]{8}$/);
    const ck = (call('POST', '/api/run/check', { program_id: id }).body as { check: RunCheck }).check;
    expect(ck.revision).toBe(info.revision);
    expect((call('POST', '/api/run/check', soft).body as { check: RunCheck }).check.revision).toBeNull();
    const put = call('PUT', `/api/programs/${id}`, { ...p, name: 'Mine', steps: [{ set: { v: 0, i: 1, on: true } }, { ramp: { v: 6, time_s: 5 } }] }).body as { info: ProgramInfo };
    expect(put.info.revision).not.toBe(info.revision);
    const r = call('POST', '/api/run/start', { program_id: id, revision: info.revision });
    expect(r.status).toBe(409);
    expect((r.body as { error: string }).error).toBe('The program was changed since the check: check it again.');
    expect((r.body as { check: RunCheck }).check.revision).toBe(put.info.revision);
    expect(run()).toBeNull();
    expect(call('POST', '/api/run/start', { program_id: id, revision: put.info.revision }).status).toBe(200);
  });

  it('GET /api/run/program serves the program the run executes, also after the stored one is changed', () => {
    const { call } = device();
    expect(call('GET', '/api/run/program').status).toBe(404);
    const p = (call('GET', '/api/programs/builtin%3Atimed-output-10min').body as { program: Program }).program;
    const id = (call('POST', '/api/programs', { ...p, name: 'Mine' }).body as { info: ProgramInfo }).info.id;
    const r = (call('POST', '/api/run/start', { program_id: id }).body as { run: Run }).run;
    call('PUT', `/api/programs/${id}`, { ...p, name: 'Mine', steps: [{ set: { v: 9, i: 1, on: true } }, { hold: { time_s: 5 } }] });
    const a = call('GET', '/api/run/program').body as { run_id: number; program: Program };
    expect(a.run_id).toBe(r.id);
    expect(a.program.steps[0]).toEqual({ set: { v: 5, i: 1, on: true } });
    call('POST', '/api/run/stop');
  });

  it('saves, changes and deletes; built-in ones are read-only; 503 without storage', () => {
    const { call } = device();
    const p = (call('GET', '/api/programs/builtin%3Asoft-start-12v').body as { program: Program }).program;
    const add = call('POST', '/api/programs', { ...p, name: 'Mine' });
    expect(add.status).toBe(200);
    const id = (add.body as { info: ProgramInfo }).info.id;
    expect(id).toBe('p1');
    expect(call('PUT', `/api/programs/${id}`, { ...p, name: 'Mine 2' }).status).toBe(200);
    expect((call('GET', `/api/programs/${id}`).body as { info: ProgramInfo }).info.name).toBe('Mine 2');
    expect(call('PUT', '/api/programs/builtin%3Asoft-start-12v', p).status).toBe(409);
    expect(call('DELETE', '/api/programs/builtin%3Asoft-start-12v').status).toBe(409);
    expect(call('DELETE', `/api/programs/${id}`).status).toBe(200);
    expect(call('DELETE', `/api/programs/${id}`).status).toBe(404);
    call('POST', '/api/_mock', { programs_fs_ok: false });
    const down = call('POST', '/api/programs', p);
    expect(down.status).toBe(503);
    expect((call('GET', '/api/programs').body as { programs: ProgramInfo[] }).programs.every((x) => x.builtin)).toBe(true);
  });
});

describe('mock runs', () => {
  it('a soft start ramps in register steps, finishes and leaves the output on in manual', () => {
    const { start, run, status, runToEnd } = device(4);
    const r = start(soft);
    expect(r.status).toBe(200);
    expect(status().owner).toBe('sequence');
    const seen = runToEnd();
    expect(seen).toEqual(['running', 'finishing', 'done']);
    const end = run()!;
    expect(end.outcome).toBe('done');
    expect(end.end).toBe('finished');
    expect(end.text).toBe('The program ran to its end. The output stays as the program left it.');
    expect(end.v).toBeNull(); // an ended run has no live readings
    const st = status();
    expect(st.owner).toBe('manual');
    expect(st.out.on).toBe(true);
    expect(st.out.v_set).toBe(12);
  });

  it('a timed output ends with the output off after "ending"; STOP ends it as stopped', () => {
    const { start, run, step, status, call } = device(2);
    start({ builder: { kind: 'timed_output', v: 5, i: 1, on_s: 4 } });
    step(400);
    expect(run()!.text).toMatch(/^Step 2 of 2: holding, \d+(\.\d)? s left\.$/);
    step(1800);
    const r = run()!;
    expect(r.outcome).toBe('ending');
    expect(r.end).toBe('finished');
    expect(status().owner).toBe('sequence'); // owned until the off is read back
    expect(status().out.on).toBe(false);
    step(600);
    expect(run()!.outcome).toBe('done');
    expect(status().owner).toBe('manual');
    expect(status().out.on).toBe(false);

    start({ builder: { kind: 'timed_output', v: 5, i: 1, on_s: 600 } });
    step(400);
    call('POST', '/api/stop');
    const s = run()!;
    expect(s.outcome).toBe('aborted');
    expect(s.end).toBe('stop');
    expect(status().stop_latched).toBe(true);
  });

  it('a 409 carries the check with the program’s own problems', () => {
    const { call } = device();
    call('POST', '/api/output', { on: true });
    const r = call('POST', '/api/run/check', { program: { format: 1, name: 'x', max_duration_s: 5, steps: [{ hold: { time_s: 1 } }] } });
    expect(r.status).toBe(409);
    const c = (r.body as { error: string; check: RunCheck }).check;
    expect(c.ok).toBe(false);
    expect(c.message).toBe((r.body as { error: string }).error);
    expect(c.problems).toEqual(["Step 1 must be a set that gives both v and i: a program never starts from whatever the supply's knobs were left at."]);
    const good = (call('POST', '/api/run/check', soft).body as { check: RunCheck }).check;
    expect(good.problems).toEqual([]);
    expect(good.envelope).toEqual({ v_max: 12, i_max: 2, p_max: 24 });
  });

  it('refuses a start while a charge runs, the output is on, or STOP is latched (409); a refused check is 422', () => {
    const { call, start } = device();
    call('POST', '/api/output', { on: true });
    expect(start(soft).status).toBe(409);
    expect((call('POST', '/api/run/check', soft).body as { error: string }).error).toBe('The output is on. Switch it off first: a program or constant power starts from the output off.');
    call('POST', '/api/output', { on: false });
    const big = call('POST', '/api/run/start', { builder: { kind: 'timed_output', v: 30, i: 5, on_s: 60 } });
    expect(big.status).toBe(422);
    const ck = (big.body as { check: RunCheck }).check;
    expect(ck.ok).toBe(false);
    expect(ck.problems[0]).toBe('Step 1 (set): 30 V x 5 A = 150 W is above the power limit of 100 W; lower V or I there.');
    call('POST', '/api/stop');
    expect((call('POST', '/api/run/check', soft).body as { error: string }).error).toBe('STOP is latched. Release it first.');
    call('POST', '/api/stop/release');
    const unlock = (call('POST', '/api/admin/unlock', { pin: ADMIN_PIN }).headers?.['Set-Cookie'] ?? '').split(';')[0];
    call('POST', '/api/sim', { enabled: true, load: 'battery', battery: { profile_id: 'li-ion-nmc-4v20', cells: 4, capacity_ah: 5, soc: 0.3, temp_probe: false } }, unlock);
    const ch = call('POST', '/api/charge/start', { battery_id: 'b1', profile_id: null, options: { terminal: 'output', current_a: null, finish_by_utc: null, storage: false, equalize: false, maintain: true } });
    expect(ch.status).toBe(200);
    const refused = start(soft);
    expect(refused.status).toBe(409);
    expect((refused.body as { error: string }).error).toBe('A charge owns the output. Stop the charge first.');
  });

  it('a voltage sweep of an LED measures rows and stops at compliance with the row at the stop', () => {
    const { call, start, runToEnd } = device(20);
    call('POST', '/api/_mock', { sim_load: 'led' });
    const r = start({ builder: { kind: 'sweep', of: 'v', from: 2.6, to: 3.6, step: 0.05, limit: 0.4, settle_s: 0.5, samples: 3, stop_at_compliance: true, compliance_for_s: 0.5, stop_i_above: null, stop_v_above: null, stop_p_above: null, name: '' } });
    expect(r.status).toBe(200);
    expect((r.body as { run: Run }).run.name).toBe('Voltage sweep 2.6 to 3.6 V');
    runToEnd();
    const end = (call('GET', '/api/run').body as { run: Run }).run;
    expect(end.outcome).toBe('done');
    expect(end.end).toBe('stop_condition');
    expect(end.text).toMatch(/^Ended because of the supply in constant current \(CC\) for 0\.5 s, at \d\.\d\d V and 0\.4\d\d A measured\. The output was switched off\.$/);
    const res = call('GET', '/api/run/results').body as RunResults;
    // the table names its run by the run's id; every start gets a new one
    expect(typeof end.id).toBe('number');
    expect(res.run.id).toBe(end.id);
    expect(res.columns).toEqual(['t_s', 'step', 'v_set', 'i_set', 'v', 'i', 'p', 'samples', 'cc', 'at_stop']);
    // the step counts from 1: the first measure is step 2
    expect(res.rows[0][1]).toBe(2);
    expect(res.rows.length).toBeGreaterThan(8);
    const last = res.rows[res.rows.length - 1];
    expect(last[9]).toBe(true); // at_stop
    // the current rises with the voltage (an LED's curve)
    const cur = res.rows.filter((x) => x[9] === false).map((x) => x[5] as number);
    for (let k = 1; k < cur.length; k++) expect(cur[k]).toBeGreaterThanOrEqual(cur[k - 1] - 0.005);
    expect(cur[0]).toBeLessThan(0.05);
    const csv = call('GET', '/api/run/results.csv');
    expect(csv.headers?.['Content-Type']).toBe('text/csv; charset=utf-8');
    expect(csv.text?.split('\r\n')[0]).toBe('t_s,step,v_set_V,i_set_A,v_V,i_A,p_W,samples,cc,at_stop');
    expect(csv.text?.split('\r\n')[1]).toMatch(/^[\d.]+,2,2\.6,0\.4,[\d.]+,[\d.]+,[\d.]+,3,false,false$/);
    const name = /filename="([^"]+)"/.exec(csv.headers?.['Content-Disposition'] ?? '')![1];
    expect(name).toMatch(/^Voltage_sweep_2\.6_to_3\.6_V_2026-12-18_\d{6}\.csv$/);
    expect(resultsFileName('x', null, 1234)).toBe('run_1234.csv');
  });

  it('nested repeats count their passes; abort_if ends the run as aborted', () => {
    const { call, start, step, run } = device(2);
    const p: Program = {
      format: 1,
      name: 'Cycles',
      max_duration_s: 600,
      abort_if: [{ what: 'i', above: 0.3, for_s: 1 }],
      steps: [{ set: { v: 1, i: 1, on: true } }, { repeat: { times: 2, steps: [{ repeat: { times: 3, steps: [{ hold: { time_s: 1 } }] } }] } }, { set: { v: 5 } }, { hold: { time_s: 30 } }],
    };
    expect(start({ program: p }).status).toBe(200);
    const passes: string[] = [];
    for (let k = 0; k < 40; k++) {
      step(200);
      const r = run()!;
      if (r.step?.repeat.length === 2) passes.push(r.step.repeat.map((x) => `${x.pass}/${x.times}`).join(' '));
    }
    expect(passes).toContain('1/2 1/3');
    expect(passes).toContain('2/2 3/3');
    step(4000);
    const end = run()!;
    expect(end.outcome).toBe('aborted');
    expect(end.end).toBe('abort_condition');
    expect(end.text).toBe('Stopped because of the current above 0.3 A for 1 s (it was 0.500 A).');
    const evs = (call('GET', '/api/events').body as { name: string; level: string }[]).filter((e) => e.name.startsWith('program_'));
    expect(evs.find((e) => e.name === 'program_aborted')?.level).toBe('alarm');
  });

  it('wait_until goes on when its condition holds; a timeout aborts it', () => {
    const { start, step, run } = device(20);
    const p: Program = { format: 1, name: 'Wait', max_duration_s: 300, steps: [{ set: { v: 2, i: 1, on: true } }, { wait_until: { what: 'i', above: 0.15, for_s: 1, timeout_s: 20 } }, { set: { v: 0.5 } }, { wait_until: { what: 'i', above: 0.15, timeout_s: 5 } }] };
    start({ program: p });
    step(1200);
    const r = run()!;
    expect(r.outcome).toBe('aborted');
    expect(r.end).toBe('wait_timeout');
    expect(r.text).toBe('Step 4: the current above 0.15 A did not happen within 5 s; the program stopped.');
  });

  it('constant power settles on the 10 Ω load within its tolerance', () => {
    const { start, step, run, call } = device(10);
    const r = start({ power: { target_w: 25, adjust: 'v', v_max: 30, i_max: 3, start: null, duration_s: 0, tolerance: 0.01, abort_if: [], name: '' } });
    expect(r.status).toBe(200);
    step(6000); // 60 s of run time
    const x = run()!;
    expect(x.kind).toBe('power');
    expect(x.outcome).toBe('running');
    expect(x.power?.target_w).toBe(25);
    expect(Math.abs((x.power?.p_w ?? 0) - 25)).toBeLessThan(0.8);
    expect(x.text).toMatch(/^Holding 25 W: /);
    expect(x.max_duration_s).toBeNull();
    // constant power has no result rows
    expect((call('GET', '/api/run/results').body as RunResults).rows).toEqual([]);
  });

  it('a request that cannot be read is 422; an unknown program 422; a program that does not validate: ok false, nulls', () => {
    const { call } = device();
    expect(call('POST', '/api/run/check', { program_id: 'p9' }).status).toBe(422);
    expect(call('POST', '/api/run/check', { builder: { kind: 'nope' } }).status).toBe(422);
    expect(call('POST', '/api/run/check', { builder: { kind: 'soft_start', v: 1, i: 1, ramp_s: 1, extra: 1 } }).status).toBe(422);
    expect(call('POST', '/api/run/check', { power: { target_w: 1, typo: 1 } }).status).toBe(422);
    expect(call('POST', '/api/run/check', soft2(), undefined).status).toBe(422);
    const bad = (call('POST', '/api/run/check', { program: { format: 1, name: 'x', max_duration_s: 5, steps: [{ hold: { time_s: 1 } }] } }).body as { check: RunCheck }).check;
    expect(bad.ok).toBe(false);
    expect(bad.program).toBeNull();
    expect(bad.max_duration_s).toBeNull();
    expect(bad.envelope).toBeNull();
    // a body may be up to 48 KB; a saved program at most 32 KB as stored
    const huge = { format: 1, name: 'x', notes: 'x'.repeat(49 * 1024), max_duration_s: 5, steps: [] };
    expect(call('POST', '/api/run/check', { program: huge }).status).toBe(413);
    expect(call('POST', '/api/programs', huge).status).toBe(413);
    const big = { format: 1, name: 'x', notes: 'x'.repeat(34 * 1024), max_duration_s: 60, steps: [{ set: { v: 1, i: 1, on: true } }, { hold: { time_s: 1 } }] };
    expect((call('POST', '/api/run/check', { program: big }).body as { check: RunCheck }).check.ok).toBe(true);
    const save = call('POST', '/api/programs', big);
    expect(save.status).toBe(413);
    expect((save.body as { error: string }).error).toMatch(/^The program is 34\.\d KB as stored, more than 32 KB\./);
    expect(call('DELETE', '/api/auto_off').body).toHaveProperty('auto_off');
  });

  it('constant power refuses an envelope above the power cap, with the sentence', () => {
    const { call } = device();
    const c = (call('POST', '/api/run/check', { power: { target_w: 25, adjust: 'v', v_max: 60, i_max: 3, start: null, duration_s: 0, tolerance: 0.01, abort_if: [], name: '' } }).body as { check: RunCheck }).check;
    expect(c.ok).toBe(false);
    expect(c.message).toBe('V max x I limit = 60 V x 3 A = 180 W is above the power limit of 100 W. If the controller stopped, the supply could deliver that much; lower one of them.');
  });

  it('a program on the probe is refused without a probe reading; the state carries the run', () => {
    const { call, status } = device();
    const c = (call('POST', '/api/run/check', { program_id: 'builtin:burn-in-cycle' }).body as { check: RunCheck }).check;
    expect(c.ok).toBe(false);
    expect(c.message).toMatch(/^A condition watches the probe temperature/);
    call('POST', '/api/_mock', { probe_c: 25 });
    const ok = (call('POST', '/api/run/check', { program_id: 'builtin:burn-in-cycle' }).body as { check: RunCheck }).check;
    expect(ok.ok).toBe(true);
    expect(ok.envelope).toEqual({ v_max: 12, i_max: 1.5, p_max: 18 });
    expect(status().run ?? null).toBeNull();
    call('POST', '/api/run/start', { program_id: 'builtin:burn-in-cycle' });
    expect(status().run?.program_id).toBe('builtin:burn-in-cycle');
  });
});

describe('mock auto-off', () => {
  it('a change while watching keeps the time on and the Ah/Wh; the off of one that fired keeps its config', () => {
    const { call, step, status } = device();
    call('PUT', '/api/auto_off', { on_for_s: 3600 });
    call('POST', '/api/output', { on: true });
    step(3000);
    const before = status().auto_off!;
    expect(before.state).toBe('watching');
    expect(before.ah).toBeGreaterThan(0);
    call('PUT', '/api/auto_off', { on_for_s: 7200, v_above: 50 });
    const after = status().auto_off!;
    expect(after.state).toBe('watching');
    expect(after.on_since_utc).toBe(before.on_since_utc);
    expect(after.ah).toBeGreaterThanOrEqual(before.ah!);
    expect(after.config).toEqual({ on_for_s: 7200, v_above: 50 });
    // fire it, with a slow confirmation: disarm then changes nothing
    call('POST', '/api/_mock', { auto_confirm_ms: 5000 });
    call('PUT', '/api/auto_off', { on_for_s: 1 });
    step(1400);
    expect(status().auto_off?.state).toBe('off_sent');
    call('DELETE', '/api/auto_off');
    expect(status().auto_off?.state).toBe('off_sent');
    expect(status().auto_off?.config).toEqual({ on_for_s: 1 });
    expect(call('PUT', '/api/auto_off', { on_for_s: 5 }).status).toBe(409);
    step(6000);
    expect(status().auto_off?.state).toBe('disarmed');
    expect(status().auto_off?.config).toBeNull();
  });

  it('fires once the output was on for the time set, then disarms', () => {
    const { call, step, status } = device();
    const a = call('PUT', '/api/auto_off', { on_for_s: 3 });
    expect(a.status).toBe(200);
    expect((a.body as { auto_off: AutoOff }).auto_off.state).toBe('armed');
    call('POST', '/api/output', { on: true });
    step(400);
    expect(status().auto_off?.state).toBe('watching');
    step(3000);
    const st = status();
    expect(['off_sent', 'disarmed']).toContain(st.auto_off?.state);
    expect(st.out.on).toBe(false);
    step(1000);
    expect(status().auto_off?.state).toBe('disarmed');
    expect(status().auto_off?.text).toBe('The output was on for 3 s, the time set; the output was switched off.');
    expect(status().stop_latched).toBe(false);
  });

  it('refuses a bad config with the sentence, pauses while a run owns the output', () => {
    const { call, start, step, status } = device();
    expect((call('PUT', '/api/auto_off', {}).body as { error: string }).error).toBe('Choose at least one condition for the auto-off.');
    expect((call('PUT', '/api/auto_off', { i_below_a: 0.2, i_below_for_s: 0.5 }).body as { error: string }).error).toMatch(/^"For" must be from 1 s to 24 h/);
    call('PUT', '/api/auto_off', { i_below_a: 0.2, i_below_for_s: 5 });
    start({ builder: { kind: 'timed_output', v: 5, i: 1, on_s: 60 } });
    step(400);
    expect(status().auto_off?.state).toBe('paused');
    call('DELETE', '/api/auto_off');
    expect(status().auto_off?.state).toBe('disarmed');
  });

  it('after a reboot it is armed again only with the output still on at the same setpoints (D15)', () => {
    const { call, step, status } = device();
    call('POST', '/api/output', { on: true });
    call('PUT', '/api/auto_off', { on_for_s: 3600 });
    step(400);
    call('POST', '/api/_mock', { reboot: true });
    step(5000);
    const a = status().auto_off!;
    expect(a.rearmed).toBe(true);
    expect(['watching', 'armed']).toContain(a.state);
    const evs = call('GET', '/api/events').body as { name: string }[];
    expect(evs.some((e) => e.name === 'autooff_rearmed')).toBe(true);
  });
});

// Mirrors confirmed_mode and TextBuf::dur_ms in the firmware (test_host/test_auto_off.cpp,
// test_program.cpp): the RD6024 reports CC at 0 V with nothing connected.
describe('confirmed mode and short durations (as the firmware)', () => {
  it('keeps the CC flag only with the current at the limit', () => {
    expect(confirmedMode('CC', 0, 0, 0, 0.4)).toBeNull();
    expect(confirmedMode('CC', 0, 0.395, 0, 0.4)).toBe('CC');
    expect(confirmedMode('CC', 0, 0, 0, 0.02)).toBeNull(); // an LED compliance: at most half slack
    expect(confirmedMode('CC', 0, 0.01, 0, 0.01)).toBe('CC');
    expect(confirmedMode('CV', 0, 0, 5, 0.4)).toBeNull();
    expect(confirmedMode('CV', 4.98, 0, 5, 0.4)).toBe('CV');
    expect(confirmedMode('CC', null, null, 0, 0.4)).toBeNull();
  });
  it('shows tenths below 10 s', () => {
    expect(dur(0.5)).toBe('0.5 s');
    expect(dur(1)).toBe('1 s');
    expect(dur(2.25)).toBe('2.3 s');
    expect(dur(45)).toBe('45 s');
  });
});

