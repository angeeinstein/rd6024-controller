/* The Automation screen's logic without React (src/lib/program.ts, src/lib/autooff.ts,
   src/store/automation.ts): the step tree the editor changes, the controller's step numbers, which
   step a problem names, the words for steps, conditions and ends, sweeps, the result table, the
   CSV name; and the live run in the app store. */
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import type { Program, Run, RunResults, Status, Step } from '../src/api/types';
import { autoOffConditions, autoOffSentence } from '../src/lib/autooff';
import {
  blankProgram,
  bestUnit,
  cellText,
  conditionText,
  condBelow,
  hasNaN,
  rampByRate,
  rampOfI,
  runKey,
  copyName,
  copyOf,
  draftShapeError,
  endClass,
  endWords,
  flatten,
  fmtSec,
  groupProblems,
  insertStep,
  knownDuration,
  movedPath,
  moveStep,
  newStep,
  numOf,
  problemBody,
  problemPlace,
  removeStep,
  repeatDepth,
  replaceStep,
  siblings,
  stepAt,
  stepLine,
  stepText,
  sweepPoints,
  xyChoices,
  xyPoints,
} from '../src/lib/program';
import { applySnapshot, applyState, applyStatus, selectAutoOff, selectRun, useApp } from '../src/store/app';
import { isFetchingEnd, LAST_TRIES, loadLast, loadResults, loadRunProgram, watchRun, PROGRAM_CHANGED, REFRESH_FAILED, retryDelayMs, shownRun, startChecked, useAutomation } from '../src/store/automation';
import { setFetch } from '../src/api/client';
import { MockDevice, resultsFileName } from '../mock/device';
import { parseProgram } from '../mock/automation';

/** The burn-in example's steps: set, repeat 3 [ repeat 10 [ on, hold 50, off, hold 10 ], hold 300 ]. */
const BURN: Step[] = [
  { set: { v: 12, i: 1.5, on: false } },
  { repeat: { times: 3, steps: [{ repeat: { times: 10, steps: [{ set: { on: true } }, { hold: { time_s: 50 } }, { set: { on: false } }, { hold: { time_s: 10 } }] } }, { hold: { time_s: 300 } }] } },
];

const run = (over: Partial<Run> = {}): Run => ({
  kind: 'program',
  name: 'P',
  program_id: null,
  outcome: 'running',
  end: null,
  text: '',
  started_utc: '2026-12-18T10:15:00Z',
  elapsed_ms: 0,
  max_duration_s: 60,
  step: null,
  power: null,
  v_set: 1,
  i_set: 1,
  on: true,
  v: 1,
  i: 0.1,
  p: 0.1,
  ah: 0,
  wh: 0,
  missed_ms: 0,
  rows: 0,
  end_off: true,
  ...over,
});

describe('the step tree', () => {
  it('numbers every step in reading order, the ones inside repeats included (as the controller)', () => {
    const f = flatten(BURN);
    expect(f.map((x) => `${x.num}:${x.kind}@${x.depth}`)).toEqual(['1:set@0', '2:repeat@0', '3:repeat@1', '4:set@2', '5:hold@2', '6:set@2', '7:hold@2', '8:hold@1']);
    expect(f[3].path).toEqual([1, 0, 0]);
    expect(repeatDepth(BURN)).toBe(2);
    // the mock (the firmware's stand-in) counts the same steps
    expect(parseProgram({ format: 1, name: 'x', max_duration_s: 3000, steps: BURN }).flat.length).toBe(f.length);
  });

  it('adds, removes, replaces and moves steps without changing the original', () => {
    const copy = JSON.stringify(BURN);
    const a = insertStep(BURN, [1, 0], 4, { hold: { time_s: 1 } });
    expect(flatten(a).length).toBe(9);
    expect(stepAt(a, [1, 0, 4])).toEqual({ hold: { time_s: 1 } });
    const b = removeStep(a, [1, 1]);
    expect(flatten(b).map((x) => x.num).length).toBe(8);
    expect(stepAt(b, [1, 1])).toBeNull();
    const c = replaceStep(BURN, [1, 0, 1], { hold: { time_s: 5 } });
    expect(stepText(stepAt(c, [1, 0, 1])!)).toBe('Hold 5 s');
    const d = moveStep(BURN, [1, 0, 0], 1);
    expect(stepText(stepAt(d, [1, 0, 0])!)).toBe('Hold 50 s');
    expect(stepText(stepAt(d, [1, 0, 1])!)).toBe('Set output on');
    expect(moveStep(BURN, [0], -1)).toEqual(BURN); // already first: unchanged
    expect(movedPath([1, 0, 0], 1, siblings(BURN, [1, 0, 0]))).toEqual([1, 0, 1]);
    expect(movedPath([1, 0, 3], 1, 4)).toEqual([1, 0, 3]);
    expect(siblings(BURN, [1, 1])).toBe(2);
    expect(JSON.stringify(BURN)).toBe(copy);
  });

  it('new steps of every kind pass the controller’s reading', () => {
    for (const k of ['set', 'ramp', 'hold', 'wait_until', 'repeat', 'measure'] as const) {
      const p = { format: 1, name: 'x', max_duration_s: 3600, steps: [{ set: { v: 1, i: 1, on: true } }, newStep(k)] };
      expect(parseProgram(p).problems, k).toEqual([]);
    }
    expect(parseProgram(blankProgram()).problems).toEqual([]);
  });

  it('copies a program to edit, with a name within 63 bytes', () => {
    expect(copyOf({ ...blankProgram(), name: 'Soft start' }).name).toBe('Soft start (copy)');
    const long = copyOf({ ...blankProgram(), name: 'é'.repeat(31) });
    expect(new TextEncoder().encode(long.name).length).toBeLessThanOrEqual(63);
    expect(long.name.endsWith('(copy)')).toBe(true);
  });

  it('copies names of every length up to 63 bytes without hanging (ASCII, 2-, 3- and 4-byte characters)', () => {
    const enc = new TextEncoder();
    for (const ch of ['a', 'é', '€', '😀']) {
      for (let k = 0; k <= 64; k++) {
        const name = ch.repeat(k);
        if (enc.encode(name).length > 63) break;
        const c = copyName(name);
        expect(enc.encode(c).length).toBeLessThanOrEqual(63);
        expect(c.endsWith(' (copy)')).toBe(true);
        expect(c).not.toContain('\uFFFD');
        // Never cut inside a character: the kept part is a prefix of the name, by code points.
        const kept = c.endsWith('… (copy)') ? c.slice(0, -'… (copy)'.length) : c.slice(0, -' (copy)'.length);
        expect(name.startsWith(kept)).toBe(true);
      }
    }
    expect(copyName('a'.repeat(63))).toBe(`${'a'.repeat(53)}… (copy)`);
  });

  it('refuses drafts the steps view cannot show, also deep inside repeats', () => {
    const base = { ...blankProgram() } as Record<string, unknown>;
    expect(draftShapeError(base)).toBeNull();
    expect(draftShapeError({ ...base, steps: [{ set: null }] })).toMatch(/steps\[0\]\.set must be an object/);
    expect(draftShapeError({ ...base, steps: [{ ramp: 5 }] })).toMatch(/must be an object/);
    expect(draftShapeError({ ...base, steps: [{ repeat: { times: 2, steps: [{ hold: [] }] } }] })).toMatch(/steps\[0\]\.repeat\.steps\[0\]\.hold must be an object/);
    expect(draftShapeError({ ...base, steps: [{ repeat: { times: 2 } }] })).toMatch(/repeat\.steps" must be a list/);
    expect(draftShapeError({ ...base, steps: [{ jump: {} }] })).toMatch(/not a step kind/);
    expect(draftShapeError({ ...base, abort_if: [null] })).toMatch(/abort_if/);
    expect(draftShapeError({ ...base, stop_if: {} })).toMatch(/stop_if/);
    expect(draftShapeError([])).toMatch(/JSON object/);
  });

  it('maps problems of malformed drafts without throwing', () => {
    const bad = [null, 5, [], { set: 1, hold: 2 }, { repeat: null }, { repeat: { times: 2, steps: null } }, { repeat: { times: 2, steps: [null, { hold: { time_s: 1 } }] } }] as unknown as Step[];
    expect(() => flatten(bad)).not.toThrow();
    const g = groupProblems(['steps[0]: a step must be an object.', 'steps[6].repeat.steps[1].hold.time_s: too short.', 'max_duration_s: missing.'], bad);
    expect(g.program).toContain('steps[0]: a step must be an object.');
    expect(g.program).toContain('max_duration_s: missing.');
  });

  it('adds up the time the steps take that it knows', () => {
    expect(knownDuration(BURN)).toBe(3 * (10 * 60 + 300));
  });
});

describe('problems at their step', () => {
  it('maps "Step N (kind)", JSON paths and condition lists', () => {
    expect(problemPlace('Step 3 (repeat): its block needs a step that takes time.', BURN)).toEqual({ at: 'step', num: 3 });
    expect(problemPlace('steps[1].repeat.steps[0].repeat.steps[1].hold.time_s: must be a number, not text.', BURN)).toEqual({ at: 'step', num: 5 });
    expect(problemPlace('steps[1].repeat.steps[1].hold: …', BURN)).toEqual({ at: 'step', num: 8 });
    expect(problemPlace('abort_if[1].what: must be one of v, i, p, temp, temp_int, ah, wh, mode.', BURN)).toEqual({ at: 'abort_if', index: 1 });
    expect(problemPlace('stop_if[0]: give either above or below.', BURN)).toEqual({ at: 'stop_if', index: 0 });
    expect(problemPlace('The program has no steps.', BURN)).toEqual({ at: 'program' });
    expect(problemPlace("Step 1 must be a set that gives both v and i: …", BURN)).toEqual({ at: 'step', num: 1 });
    // a path that does not exist (the JSON changed): the program as a whole
    expect(problemPlace('steps[9].hold: …', BURN)).toEqual({ at: 'program' });
  });

  it('groups the controller’s problems and shows them without the place', () => {
    const p = parseProgram({ format: 1, name: 'x', max_duration_s: 10, steps: [{ set: { v: 1, i: 1, on: true } }, { hold: { time_s: 0 } }, { repeat: { times: 2, steps: [{ set: { v: 2 } }] } }] });
    const g = groupProblems(p.problems, [{ set: { v: 1, i: 1, on: true } }, { hold: { time_s: 0 } }, { repeat: { times: 2, steps: [{ set: { v: 2 } }] } }]);
    expect(g.steps.get(2)?.map(problemBody)).toEqual(['time_s must be above 0 and at most 30 days.']);
    expect(g.steps.get(3)?.map(problemBody)).toEqual(['its block needs a step that takes time (hold, wait_until, measure, or a ramp that moves).']);
    expect(problemBody('steps[1].ramp: give either rate (per second) or time_s, not both.')).toBe('give either rate (per second) or time_s, not both.');
    expect(problemBody('steps[1].repeat.steps[0].hold.time_s: missing.')).toBe('missing.');
  });
});

describe('words', () => {
  it('writes durations as the controller does', () => {
    expect(fmtSec(45)).toBe('45 s');
    expect(fmtSec(0.5)).toBe('0.5 s');
    expect(fmtSec(119)).toBe('119 s');
    expect(fmtSec(600)).toBe('10 min');
    expect(fmtSec(7500)).toBe('2 h 05 min');
    expect(fmtSec(null)).toBe('—');
    expect(bestUnit(600)).toBe('min');
    expect(bestUnit(7200)).toBe('h');
    expect(bestUnit(90)).toBe('s');
    expect(bestUnit(5400)).toBe('min');
    expect(bestUnit(45)).toBe('s');
    expect(numOf(' 0,5 ')).toBe(0.5);
    expect(numOf('')).toBeNull();
    expect(numOf('1..2')).toBeNull();
  });

  it('describes steps and conditions', () => {
    expect(stepText({ set: { v: 12, i: 1.5, on: true } })).toBe('Set 12 V, 1.5 A, output on');
    expect(stepText({ ramp: { v: 12, time_s: 5 } })).toBe('Ramp the voltage to 12 V over 5 s');
    expect(stepText({ ramp: { i: 2, rate: 0.1 } })).toBe('Ramp the current to 2 A at 0.1 A/s');
    expect(stepText({ wait_until: { what: 'i', below: 0.02, for_s: 60, timeout_s: 7200, on_timeout: 'next' } })).toBe('Wait until the current below 0.02 A for 60 s, at most 2 h 00 min; then go on with a warning');
    expect(stepText({ repeat: { times: 1, steps: [] } })).toBe('Repeat 1 time');
    expect(stepText({ measure: {} })).toBe('Measure: settle 0.5 s, average 3 readings');
    expect(conditionText({ what: 'temp', above: 70 })).toBe('the probe temperature above 70 °C');
    expect(conditionText({ what: 'mode', is: 'cc', for_s: 0.5 })).toBe('the supply in constant current (CC) for 0.5 s');
  });

  it('says how a run ended, done or stopped, with the class of its note', () => {
    expect(endWords({ outcome: 'done', end: 'finished' })).toBe('Done: it ran to its end.');
    expect(endWords({ outcome: 'aborted', end: 'stop' })).toBe('Stopped: it was stopped (STOP, Stop, or the output switched off).');
    expect(endClass({ outcome: 'aborted', end: 'stop' })).toBe('warn');
    expect(endClass({ outcome: 'aborted', end: 'link_lost' })).toBe('bad');
    expect(endClass({ outcome: 'done', end: 'stop_condition' })).toBe('ok');
    expect(endWords({ outcome: 'running', end: null })).toBe('');
    expect(stepLine({ step: { index: 4, count: 8, kind: 'hold', repeat: [{ pass: 1, times: 3 }, { pass: 2, times: 10 }] } })).toBe('Step 5 of 8 · hold · pass 1 of 3 · pass 2 of 10');
  });

  it('describes auto-off conditions', () => {
    expect(autoOffConditions({ i_below_a: 0.2, i_below_for_s: 5, on_for_s: 600, at_utc: '2026-12-18T10:00:00Z' }, () => '11:00')).toEqual(['the current stays below 0.2 A for 5 s', 'the output has been on for 10 min', 'the clock reaches 11:00']);
    expect(autoOffSentence({ ah_above: 0.5, v_above: 13 })).toBe('Off when more than 0.5 Ah went out, or the voltage goes above 13 V.');
    expect(autoOffSentence(null)).toBe('');
  });
});

describe('sweeps and results', () => {
  it('makes the points as the builder: the last one is "to" when the step does not land on it', () => {
    expect(sweepPoints(0, 1, 0.25)).toEqual([0, 0.25, 0.5, 0.75, 1]);
    expect(sweepPoints(0, 1, 0.3)).toEqual([0, 0.3, 0.6, 0.9, 1]);
    expect(sweepPoints(3, 2, 0.5)).toEqual([3, 2.5, 2]);
    expect(sweepPoints(2.4, 3.4, 0.05)?.length).toBe(21);
    expect(sweepPoints(0, 1, 0)).toBeNull();
    expect(sweepPoints(null, 1, 0.1)).toBeNull();
  });

  const RES: RunResults = {
    columns: ['t_s', 'step', 'v_set', 'i_set', 'v', 'i', 'p', 'samples', 'cc', 'at_stop'],
    rows: [
      [1.2, 1, 2.6, 0.4, 2.6, 0.002, 0.005, 3, false, false],
      [2.2, 3, 2.7, 0.4, 2.7, null, null, 3, false, false],
      [3.2, 5, 2.8, 0.4, 2.8, 0.05, 0.14, 3, true, false],
      [3.5, 5, 2.8, 0.4, 2.79, 0.4, 1.1, 1, true, true],
    ],
    run: { name: 'LED', started_utc: null },
  };

  it('offers the X–Y views whose columns are there, and skips missing values (never 0)', () => {
    expect(xyChoices(RES).map((c) => c.key)).toEqual(['iv', 'vset', 'pv']);
    const pts = xyPoints(RES, 'v', 'i');
    expect(pts.length).toBe(3);
    expect(pts[2]).toEqual({ x: 2.79, y: 0.4, stop: true });
    expect(xyPoints(RES, 'v', 'nothing')).toEqual([]);
  });

  it('formats cells: the step number as it is (from 1), yes for CC, a dash for missing', () => {
    expect(cellText('step', 2)).toBe('2');
    expect(cellText('i', 0.002)).toBe('0.002');
    expect(cellText('cc', true)).toBe('yes');
    expect(cellText('cc', false)).toBe('');
    expect(cellText('i', null)).toBe('—');
    expect(cellText('other', 1.23456)).toBe('1.23456');
  });

  it('the mock names the CSV as the firmware’s csv_filename() (the UI leaves the name to the controller): the name kept to letters, digits, - and ., the start in UTC', () => {
    expect(resultsFileName('Power LED I-V curve, 2.4 to 3.4 V', '2026-12-18T10:15:03Z')).toBe('Power_LED_I-V_curve_2.4_to_3.4_V_2026-12-18_101503.csv');
    expect(resultsFileName('Prüfung ÄÖ', '2026-01-02T03:04:05Z')).toBe('Pr_fung_2026-01-02_030405.csv');
    expect(resultsFileName('_a__b_.', '2026-01-02T03:04:05Z')).toBe('a_b_2026-01-02_030405.csv');
    expect(resultsFileName('***', '2026-01-02T03:04:05Z')).toBe('run_2026-01-02_030405.csv');
    expect(resultsFileName('x', null, 123456)).toBe('run_123456.csv');
    expect(resultsFileName('a'.repeat(80), '2026-01-02T03:04:05Z')).toBe(`${'a'.repeat(40)}_2026-01-02_030405.csv`);
  });
});

describe('the live run in the app store', () => {
  const dev = new MockDevice();
  beforeEach(() => {
    useApp.setState({ status: null, lastOk: 0, online: false, supply: null, channels: [], events: [], wsOpen: false, uiHash: null, rebooting: false });
  });

  it('takes the run and the auto-off watcher from the WebSocket state, and the heartbeat copy before', () => {
    const st: Status = { ...dev.status(false), run: run({ name: 'From heartbeat' }) };
    applyStatus(st, 1);
    expect(selectRun(useApp.getState())?.name).toBe('From heartbeat');
    expect(selectAutoOff(useApp.getState())?.state).toBe('disarmed');
    // the WebSocket state wins: its null is the newest word
    applySnapshot({ ...dev.state(), run: null }, [], []);
    expect(selectRun(useApp.getState())).toBeNull();
    // a later heartbeat with a run updates the state copy
    applyStatus({ ...st, run: run({ name: 'Later' }) }, 2);
    expect(selectRun(useApp.getState())?.name).toBe('Later');
    // a firmware without automation: no run field, the state keeps what it had
    const { run: _r, auto_off: _a, ...old } = st;
    applyStatus(old as Status, 3);
    expect(selectRun(useApp.getState())?.name).toBe('Later');
  });

  it('shows the live run, else the last ended one until it is put away; "fetching" while its end is not in', () => {
    const live = run();
    const ended = run({ outcome: 'done', end: 'finished' });
    expect(shownRun(live, { last: ended, dismissed: null })).toBe(live);
    expect(shownRun(null, { last: ended, dismissed: null })).toBe(ended);
    expect(shownRun(null, { last: ended, dismissed: 'program::P' })).toBeNull();
    expect(isFetchingEnd(live, null, true)).toBe(true);
    expect(isFetchingEnd(run({ outcome: 'ending' }), null, true)).toBe(true);
    expect(isFetchingEnd(ended, null, true)).toBe(false);
    expect(isFetchingEnd(live, null, false)).toBe(false);
    expect(retryDelayMs(0)).toBe(1000);
    expect(retryDelayMs(10)).toBe(30_000);
  });

  it('follows a run seen only through the heartbeat (no WebSocket) and fetches its end', async () => {
    const calls: string[] = [];
    setFetch((url) => {
      calls.push(String(url));
      return Promise.resolve(new Response(JSON.stringify({ run: run({ name: 'Heartbeat only', outcome: 'done', end: 'finished' }) }), { status: 200 }));
    });
    try {
      useAutomation.setState({ last: null, lastError: null, results: null });
      watchRun();
      applyStatus({ ...dev.status(false), run: run({ name: 'Heartbeat only' }) }, 1);
      expect(useApp.getState().supply).toBeNull();
      applyStatus({ ...dev.status(false), run: null }, 2);
      await vi.waitFor(() => expect(useAutomation.getState().last?.outcome).toBe('done'));
      expect(calls.some((u) => u.endsWith('/api/run'))).toBe(true);
    } finally {
      setFetch((...a) => fetch(...a));
    }
  });

  it('two starts of the same program (same name, program_id and rows) are told apart by their id: the old table is not shown', async () => {
    let serverId = 101;
    const asked: string[] = [];
    setFetch((url) => {
      asked.push(String(url));
      const table = { columns: ['t_s', 'step'], rows: [[serverId, 2]], run: { id: serverId, name: 'Same', started_utc: null } };
      return Promise.resolve(new Response(JSON.stringify(String(url).endsWith('/api/run/results') ? table : { run: null }), { status: 200 }));
    });
    try {
      useAutomation.setState({ last: null, lastError: null, results: null });
      watchRun();
      const a = run({ id: 101, name: 'Same', program_id: 'p1', rows: 1 });
      const b = run({ id: 102, name: 'Same', program_id: 'p1', rows: 1 });
      expect(runKey(a)).not.toBe(runKey(b));
      expect(runKey({ ...a, id: undefined })).toBe('program:p1:Same'); // older firmware: as before
      applySnapshot({ ...dev.state(), run: a }, [], []);
      await vi.waitFor(() => expect(useAutomation.getState().results?.data.rows[0][0]).toBe(101));
      expect(useAutomation.getState().results?.key).toBe(runKey(a));
      // the next start: the old table goes at once, the new one is fetched
      serverId = 102;
      const before = asked.length;
      applyState({ ...dev.state(), run: b });
      expect(useAutomation.getState().results).toBeNull();
      await vi.waitFor(() => expect(useAutomation.getState().results?.data.rows[0][0]).toBe(102));
      expect(useAutomation.getState().results?.key).toBe(runKey(b));
      expect(asked.length).toBeGreaterThan(before);
      // an answer for another run than the one asked for is dropped
      await loadResults(a);
      expect(useAutomation.getState().results?.key).toBe(runKey(b));
      expect(useAutomation.getState().results?.data.rows[0][0]).toBe(102);
    } finally {
      applySnapshot({ ...dev.state(), run: null }, [], []);
      setFetch((...a) => fetch(...a));
    }
  });

  it('replays a results refresh asked for meanwhile from the heartbeat run (no WebSocket)', async () => {
    const r1 = run({ name: 'Heartbeat rows', id: 7, rows: 1 });
    let calls = 0;
    let release: () => void = () => {};
    const first = new Promise<void>((res) => (release = res));
    setFetch(async () => {
      calls++;
      if (calls === 1) await first;
      const rows = calls === 1 ? [[0.1, 1, 1, 0.1, 1, 0.1, 0.1, 3, false, false]] : [[0.1, 1, 1, 0.1, 1, 0.1, 0.1, 3, false, false], [0.2, 1, 2, 0.1, 2, 0.1, 0.2, 3, false, false]];
      return new Response(JSON.stringify({ columns: ['t_s', 'step', 'v_set', 'i_set', 'v', 'i', 'p', 'samples', 'cc', 'at_stop'], rows, run: { id: 7, name: 'Heartbeat rows', started_utc: null } }), { status: 200 });
    });
    try {
      useAutomation.setState({ last: null, results: null, resultsError: null });
      applyStatus({ ...dev.status(false), run: r1 }, 1);
      expect(useApp.getState().supply).toBeNull();
      const busy = loadResults(r1);
      // a second row arrives while the first answer is out: queued
      applyStatus({ ...dev.status(false), run: { ...r1, rows: 2 } }, 2);
      void loadResults({ ...r1, rows: 2 });
      release();
      await busy;
      await vi.waitFor(() => expect(useAutomation.getState().results?.data.rows.length).toBe(2));
      expect(calls).toBe(2);
    } finally {
      setFetch((...a) => fetch(...a));
    }
  });

  it('a program from the editor reads back as the same program in the mock', () => {
    const p: Program = { ...blankProgram(), steps: insertStep(blankProgram().steps, [], 2, newStep('repeat')) };
    const parsed = parseProgram(p);
    expect(parsed.problems).toEqual([]);
    expect(parsed.program?.steps.length).toBe(3);
  });
});

describe('fields: choices and values apart', () => {
  it('an emptied value keeps the choice: below stays below, a current ramp stays a current ramp', () => {
    expect(condBelow({ what: 'i', below: null })).toBe(true);
    expect(condBelow({ what: 'i', below: 0.2 })).toBe(true);
    expect(condBelow({ what: 'i', above: null })).toBe(false);
    expect(condBelow({ what: 'i', above: 1, below: undefined })).toBe(false);
    expect(condBelow({ what: 'mode', is: 'cc' })).toBe(false);
    expect(rampOfI({ i: null })).toBe(true);
    expect(rampOfI({ v: null })).toBe(false);
    expect(rampOfI({ v: 12 })).toBe(false);
    expect(rampOfI({ v: null, i: 2 })).toBe(true);
    expect(rampByRate({ rate: null })).toBe(true);
    expect(rampByRate({ time_s: null })).toBe(false);
    expect(rampByRate({ time_s: 5 })).toBe(false);
    expect(stepText({ ramp: { i: null, rate: 0.5 } })).toBe('Ramp the current to ? A at 0.5 A/s');
    expect(stepText({ ramp: { v: 3, rate: null } })).toBe('Ramp the voltage to 3 V (no rate)');
    expect(conditionText({ what: 'i', below: null })).toBe('the current below ?');
  });

  it('finds a field that is not a number anywhere in a request (it is never sent)', () => {
    expect(hasNaN({ builder: { kind: 'soft_start', v: 12, i: NaN, ramp_s: 5 } })).toBe(true);
    expect(hasNaN({ program: { steps: [{ repeat: { times: 2, steps: [{ hold: { time_s: NaN } }] } }] } })).toBe(true);
    expect(hasNaN({ power: { abort_if: [{ what: 'i', above: 1, for_s: 0 }], start: null } })).toBe(false);
  });
});

describe('the end of a run that cannot be fetched', () => {
  afterEach(() => {
    vi.useRealTimers();
    setFetch((...a) => fetch(...a));
  });

  it('tries LAST_TRIES times with growing pauses, then says so (Close and Try again are offered)', async () => {
    vi.useFakeTimers();
    let calls = 0;
    setFetch(() => {
      calls++;
      return Promise.reject(new Error('down'));
    });
    useAutomation.setState({ last: run(), lastError: null });
    await loadLast();
    for (let k = 0; k < LAST_TRIES + 2; k++) await vi.advanceTimersByTimeAsync(31_000);
    expect(calls).toBe(LAST_TRIES);
    expect(useAutomation.getState().lastError).toBe('The controller did not answer. Check the Wi-Fi connection and try again.');
    // Try again starts over and clears the sentence
    setFetch(() => Promise.resolve(new Response(JSON.stringify({ run: run({ outcome: 'done', end: 'finished' }) }), { status: 200 })));
    await loadLast();
    expect(useAutomation.getState().lastError).toBeNull();
    expect(useAutomation.getState().last?.outcome).toBe('done');
  });
});

describe('starting a checked program', () => {
  afterEach(() => setFetch((...a) => fetch(...a)));
  const passed = { ok: true, message: 'Ready.', problems: [], program: null, max_duration_s: 60, rows_max: 0, envelope: null, revision: '0a1b2c3d' };

  it('a failed read of the program blocks the start: no start request is sent', async () => {
    const sent: string[] = [];
    setFetch((url) => {
      sent.push(String(url));
      return Promise.resolve(new Response('{}'));
    });
    expect(await startChecked({ program_id: 'p1' }, passed, 'v1', () => Promise.resolve(null))).toEqual({ error: REFRESH_FAILED });
    expect(await startChecked({ program_id: 'p1' }, passed, 'v1', () => Promise.resolve('v2'))).toEqual({ error: PROGRAM_CHANGED });
    expect(sent).toEqual([]);
  });

  it('sends the revision of the passed check; a 409 for a changed program is shown as not passed', async () => {
    const bodies: unknown[] = [];
    const current = { ...passed, revision: 'ffffffff' };
    setFetch((_u, init) => {
      bodies.push(JSON.parse(String(init?.body)));
      return Promise.resolve(new Response(JSON.stringify({ error: 'The program was changed since the check: check it again.', check: current }), { status: 409 }));
    });
    const r = await startChecked({ program_id: 'p1' }, passed, 'v1', () => Promise.resolve('v1'));
    expect(bodies).toEqual([{ program_id: 'p1', revision: '0a1b2c3d' }]);
    expect(r).toEqual({ check: { ...current, ok: false, message: 'The program was changed since the check: check it again.' } });
  });
});

describe('the steps a run executes', () => {
  afterEach(() => setFetch((...a) => fetch(...a)));

  it('come from GET /api/run/program by run id, not from the library: an edit after the start does not change them', async () => {
    const asIt: Program = { ...blankProgram(), name: 'Mine', steps: [{ set: { v: 5, i: 1, on: true } }, { hold: { time_s: 10 } }] };
    const edited: Program = { ...asIt, steps: [{ set: { v: 9, i: 1, on: true } }, { hold: { time_s: 99 } }] };
    let answer: Response | (() => Response) = () => new Response(JSON.stringify({ run_id: 7, program: asIt }), { status: 200 });
    const asked: string[] = [];
    setFetch((url) => {
      asked.push(String(url));
      return Promise.resolve(typeof answer === 'function' ? answer() : answer);
    });
    useAutomation.setState({ runPrograms: {}, cache: {} });
    await loadRunProgram({ id: 7, kind: 'program' });
    expect(asked).toEqual(['/api/run/program']);
    // the program is edited in the library afterwards: the run keeps its own steps
    useAutomation.setState({ cache: { p1: { program: edited, info: {} as never } } });
    expect(useAutomation.getState().runPrograms[7]?.steps).toEqual(asIt.steps);
    // once per run id
    await loadRunProgram({ id: 7, kind: 'program' });
    expect(asked.length).toBe(1);
    // an answer about another run is dropped
    await loadRunProgram({ id: 8, kind: 'program' });
    expect(useAutomation.getState().runPrograms[8]).toBeUndefined();
    // 404 (or older firmware without the endpoint): no step list
    answer = () => new Response(JSON.stringify({ error: 'No program.' }), { status: 404 });
    await loadRunProgram({ id: 9, kind: 'program' });
    expect(useAutomation.getState().runPrograms[9]).toBeNull();
    // without a run id, or for constant power: not asked at all
    const n = asked.length;
    await loadRunProgram({ kind: 'program' });
    await loadRunProgram({ id: 10, kind: 'power' });
    expect(asked.length).toBe(n);
  });
});
