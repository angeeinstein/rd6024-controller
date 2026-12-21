/* The mock's recordings (web/mock/recorder.ts and its routes in device.ts): the UI tests'
   stand-in for the firmware, so it must follow docs/spec/api.md "Recording" and the rules of
   docs/spec/recording.md: growth at the time step, gaps, markers, the space, parts after a
   restart, a charge's recording, the CSV and the long history. */
import { describe, expect, it } from 'vitest';
import type { LongHistory, RecData, RecMarker, Recording, RecSpace, Status } from '../src/api/types';
import { ADMIN_PIN, MockDevice } from '../mock/device';
import { decodePart } from '../mock/rec';
import { dataToPoints } from '../src/lib/recording';

const PROFILES = Object.values(import.meta.glob('../../profiles/*.json', { eager: true, import: 'default' })) as unknown[];

function device() {
  let t = 1_000_000;
  const d = new MockDevice({ now: () => t, profiles: PROFILES });
  const call = (method: string, path: string, body?: unknown, cookie?: string, query: Record<string, string> = {}) => d.handle({ method, path, query, body, cookie, csrf: true });
  const step = (ms: number) => {
    for (let k = 0; k < ms / 200; k++) {
      t += 200;
      d.tick();
    }
  };
  call('POST', '/api/time', { unix_ms: Date.parse('2026-12-20T14:03:00Z') });
  const list = () => call('GET', '/api/recordings').body as { recordings: Recording[]; running: string | null; space: RecSpace };
  const status = () => call('GET', '/api/status').body as Status;
  return { d, call, step, list, status, now: () => t };
}

describe('mock recordings', () => {
  it('grows one record per time step with min, max and mean; state.recording follows', () => {
    const { call, step, list, status } = device();
    call('POST', '/api/output', { v_set: 5, i_set: 1, on: true });
    const r = call('POST', '/api/recordings/start', { name: 'Bench test', channels: ['out1.v', 'out1.i', 'out1.p', 'out1.on'], step_s: 1, max_duration_s: null });
    expect(r.status).toBe(200);
    const rec = (r.body as { recording: Recording }).recording;
    expect(rec.channels[0]).toEqual({ name: 'out1.v', unit: 'V', label: 'Voltage' });
    step(10_000);
    const l = list();
    expect(l.running).toBe(rec.id);
    const now = l.recordings[0];
    expect(now.duration_s).toBeGreaterThanOrEqual(9);
    expect(now.bytes).toBe(512 + Math.round(now.duration_s!) * 52 + now.markers! * 256); // 4 + 12 × 4 bytes a step, 256 a marker
    expect(now.markers).toBeGreaterThanOrEqual(1); // its own "started" event
    expect(now.gaps).toBe(0);
    expect(now.left_s).toBeGreaterThan(3600);
    expect(status().recording?.name).toBe('Bench test');
    const data = call('GET', `/api/recordings/${rec.id}/data`).body as RecData;
    expect(data.parts[0].bucketed).toBe(false);
    expect(data.parts[0].dt_s).toBe(1);
    const v = data.parts[0].ch['out1.v'];
    expect(v.mean?.[2]).toBeCloseTo(5, 1);
    expect(v.max?.[2] as number).toBeGreaterThanOrEqual(v.min?.[2] as number);
    const stop = call('POST', '/api/recordings/stop').body as { recording: Recording };
    expect(stop.recording.state).toBe('done');
    expect(stop.recording.end).toBe('stopped');
    expect(stop.recording.left_s).toBeNull();
    expect(status().recording ?? null).toBeNull();
  });

  it('a lost link is a gap (never 0); events and notes become markers', () => {
    const { call, step } = device();
    const id = ((call('POST', '/api/recordings/start', { channels: ['out1.v'], step_s: 1 }).body as { recording: Recording }).recording).id;
    step(3000);
    call('POST', '/api/_mock', { link: 'lost' });
    step(4000);
    call('POST', '/api/_mock', { link: 'ok' });
    step(3000);
    expect(call('POST', `/api/recordings/${id}/markers`, { text: 'Load "A" on' }).status).toBe(200);
    call('POST', '/api/output', { on: true });
    step(2000);
    call('POST', '/api/recordings/stop');
    const r = (call('GET', `/api/recordings/${id}`).body as { recording: Recording }).recording;
    expect(r.gaps).toBe(1);
    expect(r.gap_s).toBeGreaterThanOrEqual(3);
    expect(r.gap_s).toBeLessThanOrEqual(4);
    expect(r.text).toBe('Stopped.');
    expect(r.cover!.some((x) => x === null)).toBe(true);
    const data = call('GET', `/api/recordings/${id}/data`).body as RecData;
    const mean = data.parts[0].ch['out1.v'].mean as (number | null)[];
    expect(mean.filter((x) => x === null).length).toBe(r.gap_s);
    expect(mean.includes(0)).toBe(true); // the output was off: 0 V is a real reading, the gap is null
    const marks = (call('GET', `/api/recordings/${id}/markers`).body as { markers: RecMarker[] }).markers;
    expect(marks.some((m) => m.kind === 'note' && m.text === 'Load "A" on')).toBe(true);
    expect(marks.some((m) => m.kind === 'event' && m.name === 'output_on')).toBe(true);
    // a note now is refused once it is done; with a time it is added
    expect(call('POST', `/api/recordings/${id}/markers`, { text: 'late' }).status).toBe(409);
    expect(call('POST', `/api/recordings/${id}/markers`, { text: 'late', t_s: 1.5 }).status).toBe(200);
    expect(call('POST', `/api/recordings/${id}/markers`, { text: 'x'.repeat(215), t_s: 1 }).status).toBe(422);
  });

  it('buckets a long range: min of the minima, max of the maxima, a weighted mean', () => {
    const { call, step } = device();
    call('POST', '/api/output', { v_set: 5, i_set: 1, on: true });
    const id = ((call('POST', '/api/recordings/start', { channels: ['out1.v'], step_s: 0 }).body as { recording: Recording }).recording).id;
    step(20_000);
    const full = call('GET', `/api/recordings/${id}/data`).body as RecData;
    expect(full.parts[0].bucketed).toBe(false);
    expect(full.parts[0].t?.length).toBeGreaterThan(90); // every reading
    const b = call('GET', `/api/recordings/${id}/data`, undefined, undefined, { max_points: '20', from_s: '5', to_s: '15' }).body as RecData;
    const p = b.parts[0];
    expect(p.bucketed).toBe(true);
    expect(p.count).toBeLessThanOrEqual(21);
    expect(p.t0_s).toBeGreaterThanOrEqual(5);
    expect(p.t0_s).toBeLessThan(5.3);
    expect(p.ch['out1.v'].min?.[0]).toBeLessThanOrEqual(p.ch['out1.v'].mean?.[0] as number);
  });

  it('refuses what the contract refuses: a second start, unknown channels, a bad step, no room (507)', () => {
    const { call } = device();
    expect(call('POST', '/api/recordings/start', { channels: ['out1.x'] }).status).toBe(422);
    expect(call('POST', '/api/recordings/start', { step_s: 3 }).status).toBe(422);
    expect(call('POST', '/api/recordings/start', { name: 'x'.repeat(49) }).status).toBe(422);
    call('POST', '/api/_mock', { rec_free_bytes: 2000 });
    expect(call('POST', '/api/recordings/start', {}).status).toBe(507);
    call('POST', '/api/_mock', { rec_free_bytes: null });
    expect(call('POST', '/api/recordings/start', {}).status).toBe(200);
    expect(call('POST', '/api/recordings/start', {}).status).toBe(409);
    const id = (call('GET', '/api/recordings').body as { running: string }).running;
    expect(call('DELETE', `/api/recordings/${id}`).status).toBe(409);
    expect(call('PATCH', `/api/recordings/${id}`, { name: '' }).status).toBe(422);
    expect((call('PATCH', `/api/recordings/${id}`, { name: 'Renamed' }).body as { recording: Recording }).recording.name).toBe('Renamed');
    call('POST', '/api/recordings/stop');
    expect(call('DELETE', `/api/recordings/${id}`).status).toBe(200);
  });

  it('stops cleanly when the space is used up (end "full"), with the low-space warning first', () => {
    const { call, step, list, d } = device();
    call('POST', '/api/_mock', { rec_free_bytes: 512 + 52 * 70 });
    call('POST', '/api/recordings/start', { step_s: 1 });
    step(80_000);
    const r = list().recordings[0];
    expect(r.state).toBe('done');
    expect(r.end).toBe('full');
    expect(r.text).toMatch(/^The flash is full: the recording stopped at \d+ s\. Delete old recordings to make room\.$/);
    const names = (call('GET', '/api/events', undefined, undefined, { limit: '50' }).body as { name: string }[]).map((e) => e.name);
    expect(names).toContain('recording_low_space');
    expect(names).toContain('recording_full');
    void d;
  });

  it('goes on as a new part after a restart, with a marker and the restart gap', () => {
    const { call, step, list } = device();
    const id = ((call('POST', '/api/recordings/start', { channels: ['out1.v'], step_s: 1 }).body as { recording: Recording }).recording).id;
    step(5000);
    call('POST', '/api/_mock', { reboot: true });
    step(5000); // 4 s down, then up again
    step(3000);
    const r = list().recordings[0];
    expect(r.state).toBe('recording');
    expect(r.parts).toBe(2);
    const data = call('GET', `/api/recordings/${id}/data`).body as RecData;
    expect(data.parts.map((p) => p.k)).toEqual([1, 2]);
    expect(data.parts[1].t0_s).toBeGreaterThan(data.parts[0].t0_s + data.parts[0].count * data.parts[0].dt_s! + 3); // the restart gap
    expect(data.markers.some((m) => m.name === 'recording_resumed' && m.part === 2)).toBe(true);
    // the raw part files are real part files
    const raw = call('GET', `/api/recordings/${id}/parts/2.rec`);
    expect(raw.headers?.['Content-Type']).toBe('application/octet-stream');
    expect(decodePart(raw.bin as Uint8Array).header.part).toBe(2);
    expect(call('GET', `/api/recordings/${id}/parts/3.rec`).status).toBe(404);
  });

  it('exports CSV with every choice; refuses a decimal comma with the comma as delimiter', () => {
    const { call, step } = device();
    call('POST', '/api/output', { v_set: 5, i_set: 1, on: true });
    const id = ((call('POST', '/api/recordings/start', { name: 'Bürotest: 5 A', channels: ['out1.v', 'temp.ext'], step_s: 1 }).body as { recording: Recording }).recording).id;
    step(3000);
    call('POST', `/api/recordings/${id}/markers`, { text: 'here' });
    step(2000);
    call('POST', '/api/recordings/stop');
    const csv = call('GET', `/api/recordings/${id}/csv`, undefined, undefined, { delimiter: 'semicolon', decimal: 'comma', time: 'local', tz_offset_min: '60', values: 'all', markers: 'true', bom: 'false' });
    expect(csv.headers?.['Content-Disposition']).toBe('attachment; filename="B_rotest_5_A_2026-12-20_140300.csv"');
    const lines = (csv.text as string).split('\r\n');
    expect(lines[0]).toBe('time_local;out1.v_min_V;out1.v_mean_V;out1.v_max_V;temp.ext_min_°C;temp.ext_mean_°C;temp.ext_max_°C;marker');
    // the recording's own "started" event is its first marker; a quote in it is doubled
    expect(lines[1]).toMatch(/^2026-12-20T15:03:00\.000\+01:00;5,\d{3};5,\d{3};5,\d{3};;;;"Recording ""Bürotest: 5 A"" started: /);
    expect(lines[2]).toMatch(/^2026-12-20T15:03:01\.000\+01:00;5,\d{3};5,\d{3};5,\d{3};;;;$/);
    expect(lines.some((l) => l.endsWith(';"here"'))).toBe(true);
    const bom = call('GET', `/api/recordings/${id}/csv`).text as string;
    expect(bom.startsWith('\uFEFFtime_utc,out1.v_V,temp.ext_°C,marker\r\n')).toBe(true);
    expect(call('GET', `/api/recordings/${id}/csv`, undefined, undefined, { decimal: 'comma' }).status).toBe(422);
    expect(call('GET', `/api/recordings/${id}/csv`, undefined, undefined, { delimiter: 'pipe' }).status).toBe(422);
    const sec = call('GET', `/api/recordings/${id}/csv`, undefined, undefined, { time: 'seconds', markers: 'false', bom: 'false', from_s: '2', to_s: '4' }).text as string;
    expect(sec.split('\r\n').slice(0, 3)).toEqual(['time_s,out1.v_V,temp.ext_°C', expect.stringMatching(/^2\.000,5\.\d{3},$/), expect.stringMatching(/^3\.000,5\.\d{3},$/)]);
  });

  it('a charge records by default (4 channels every 10 s) and ends 60 s after it; a second one gets a note', () => {
    const { call, step, list } = device();
    const unlock = (call('POST', '/api/admin/unlock', { pin: ADMIN_PIN }).headers?.['Set-Cookie'] ?? '').split(';')[0];
    call('POST', '/api/sim', { enabled: true, load: 'battery', battery: { profile_id: 'li-ion-nmc-4v20', cells: 4, capacity_ah: 5, soc: 0.3, temp_probe: false } }, unlock);
    const opts = { terminal: 'output', current_a: null, finish_by_utc: null, storage: false, equalize: false, maintain: true };
    const ck = call('POST', '/api/charge/check', { battery_id: 'b1', profile_id: null, options: opts }).body as { check: { record_estimate_s: number } };
    expect(ck.check.record_estimate_s).toBeGreaterThan(24 * 3600);
    const s = call('POST', '/api/charge/start', { battery_id: 'b1', profile_id: null, options: opts }).body as { recording: string | null };
    expect(s.recording).toMatch(/^r\d+$/);
    const r = list().recordings[0];
    expect(r.source).toBe('charge');
    expect(r.source_name).toBe('Drone pack 1');
    expect(r.step_s).toBe(10);
    expect(r.channels.map((c) => c.name)).toEqual(['out1.v', 'out1.i', 'out1.p', 'temp.ext']);
    expect(r.name).toBe('Drone pack 1, 2026-12-20 14:03');
    call('POST', '/api/charge/stop');
    step(30_000);
    expect(list().recordings[0].state).toBe('recording');
    step(31_000);
    expect(list().recordings[0].end).toBe('session_ended');
    expect(list().recordings[0].text).toBe('The charge ended; recorded 60 s more.');
    // a run with "record" while a recording runs: the note
    call('POST', '/api/recordings/start', {});
    const run = call('POST', '/api/run/start', { builder: { kind: 'timed_output', v: 5, i: 1, on_s: 60 }, record: { channels: ['out1.v'], step_s: 1, name: null } }).body as { recording: null; record_note: string };
    expect(run.recording).toBeNull();
    expect(run.record_note).toMatch(/^Recording ".+" is already running; the run's events are marked in it\.$/);
  });

  it('the long history: the fine tier for the last 2 days, the coarse one for 30, gaps as null', () => {
    const { call, now } = device();
    const wall = Date.parse('2026-12-20T14:03:00Z') + (now() - 1_000_000);
    const fine = call('GET', '/api/history/long', undefined, undefined, { max_points: '5000' }).body as LongHistory;
    expect(fine.tier).toBe('fine');
    expect(fine.dt_s).toBe(60);
    expect(fine.count).toBeGreaterThan(2800);
    expect(fine.ch['out1.v'].mean?.some((x) => x === null)).toBe(true);
    expect(fine.ch['out1.p'].min).toBeUndefined();
    const merged = call('GET', '/api/history/long', undefined, undefined, { max_points: '500' }).body as LongHistory;
    expect(merged.count).toBeLessThanOrEqual(500);
    expect(merged.dt_s).toBe(360);
    const coarse = call('GET', '/api/history/long', undefined, undefined, { from_utc: new Date(wall - 30 * 86400_000).toISOString(), to_utc: new Date(wall).toISOString(), max_points: '5000' }).body as LongHistory;
    expect(coarse.tier).toBe('coarse');
    expect(coarse.dt_s).toBe(600);
    // the 3 hours the controller was off, four days ago: null, never 0
    const t0 = Date.parse(coarse.t0_utc);
    const off = new Date(wall - 4 * 86400_000);
    off.setUTCHours(15, 0, 0, 0);
    const k = Math.floor((off.getTime() - t0) / 600_000);
    expect(coarse.ch['out1.v'].mean?.[k]).toBeNull();
    const d = new MockDevice({ now: () => 1 });
    expect(d.handle({ method: 'GET', path: '/api/history/long', query: {}, csrf: true }).status).toBe(409);
  });

  it('the contract’s details: 503 without a file system, 422 for unknown keys, nulls before the scan, dt_s null for every reading, record_note in checks', () => {
    const { call, step } = device();
    expect(call('POST', '/api/recordings/start', { channels: ['out1.v'], step: 1 }).status).toBe(422);
    const id = ((call('POST', '/api/recordings/start', { channels: ['out1.v'], step_s: 0 }).body as { recording: Recording }).recording).id;
    step(2000);
    const d = call('GET', `/api/recordings/${id}/data`).body as RecData;
    expect(d.parts[0].dt_s).toBeNull();
    expect(d.parts[0].t?.length).toBeGreaterThan(5);
    // a run's check while it records: the note, and a record object with an unknown key is 422
    const ck = call('POST', '/api/run/check', { builder: { kind: 'timed_output', v: 5, i: 1, on_s: 60 }, record: { channels: ['out1.v'], step_s: 1, name: null } }).body as { check: { record_note: string; record_estimate_s: number } };
    expect(ck.check.record_note).toMatch(/is already running; the run's events are marked in it\.$/);
    expect(ck.check.record_estimate_s).toBeGreaterThan(0);
    expect(call('POST', '/api/run/check', { builder: { kind: 'timed_output', v: 5, i: 1, on_s: 60 }, record: { channels: ['out1.v'], step_s: 1, every: 2 } }).status).toBe(422);
    call('POST', '/api/_mock', { rec_scanning: true });
    const l = call('GET', '/api/recordings').body as { recordings: Recording[] };
    expect(l.recordings[0].duration_s).toBeNull();
    expect(l.recordings[0].cover).toBeNull();
    expect(l.recordings[0].gaps).toBeNull();
    call('POST', '/api/_mock', { rec_scanning: false, rec_fs_ok: false });
    const down = call('GET', '/api/recordings');
    expect(down.status).toBe(503);
    expect((down.body as { error: string }).error).toBe("Recording is not available: the controller's flash file system is not mounted.");
    call('POST', '/api/_mock', { rec_fs_ok: true });
  });

  it('every reading: a lost link and bad records leave holes (then gaps in the chart), bad ones counted', () => {
    const { call, step } = device();
    call('POST', '/api/output', { v_set: 5, i_set: 1, on: true });
    const id = ((call('POST', '/api/recordings/start', { channels: ['out1.v'], step_s: 0 }).body as { recording: Recording }).recording).id;
    step(2000);
    call('POST', '/api/_mock', { link: 'lost' });
    step(3000);
    call('POST', '/api/_mock', { link: 'ok' });
    step(1000);
    call('POST', '/api/_mock', { rec_damage: 8 });
    step(3000);
    call('POST', '/api/recordings/stop');
    const r = (call('GET', `/api/recordings/${id}`).body as { recording: Recording }).recording;
    expect(r.bad_records).toBe(8);
    expect(r.gaps).toBeGreaterThanOrEqual(2); // the lost link and the damaged readings
    const d = call('GET', `/api/recordings/${id}/data`).body as RecData;
    const t = d.parts[0].t as number[];
    const holes = t.slice(1).filter((x, k) => x - t[k] > 1);
    expect(holes.length).toBeGreaterThanOrEqual(2);
    const pts = dataToPoints(d, ['out1.v'])['out1.v'];
    expect(pts.mid.filter((x) => Number.isNaN(x)).length).toBeGreaterThanOrEqual(2);
    expect(pts.mid.filter((x) => x === 0).length).toBe(0); // never 0
  });

  it('the firmware’s sentences and limits', () => {
    const { call, step } = device();
    // a channel named twice is kept once at a start, as the firmware does
    const dup = call('POST', '/api/recordings/start', { channels: ['out1.v', 'out1.v'] });
    expect(dup.status).toBe(200);
    expect((dup.body as { recording: { channels: { name: string }[] } }).recording.channels.map((c) => c.name)).toEqual(['out1.v']);
    call('POST', '/api/recordings/stop', {});
    // in the chart data a channel named twice is refused, as the firmware's select_channels does
    const dupId = (dup.body as { recording: { id: string } }).recording.id;
    expect((call('GET', `/api/recordings/${dupId}/data`, undefined, undefined, { channels: 'out1.v,out1.v' }).body as { error: string }).error).toBe('The channel out1.v is named twice.');
    expect((call('POST', '/api/recordings/start', { channels: ['out1.x'] }).body as { error: string }).error).toMatch(/^The channel "out1.x" is not known\. The channels are out1\.v/);
    expect((call('POST', '/api/recordings/start', { step_s: 3 }).body as { error: string }).error).toBe('The time step must be 0 (every reading), 1, 2, 5, 10, 30 or 60 s.');
    expect((call('POST', '/api/recordings/start', { max_duration_s: 0.5 }).body as { error: string }).error).toBe('The length must be empty (until stopped) or from 1 s to 366 days.');
    call('POST', '/api/_mock', { rec_free_bytes: 2000 });
    expect((call('POST', '/api/recordings/start', {}).body as { error: string }).error).toBe('The flash has room for less than 1 minute at this rate. Delete old recordings, or choose fewer channels or a longer time step.');
    // a run's check with little room: the length in seconds below 2 minutes, never "0 min"
    call('POST', '/api/_mock', { rec_free_bytes: 512 + 52 * 45 });
    const ck = (call('POST', '/api/run/check', { builder: { kind: 'timed_output', v: 5, i: 1, on_s: 60 }, record: { channels: ['out1.v', 'out1.i', 'out1.p', 'out1.on'], step_s: 1, name: null } }).body as { check: { record_note: string } }).check;
    expect(ck.record_note).toBe('There is room for only 45 s of recording; the run starts without one.');
    call('POST', '/api/_mock', { rec_free_bytes: null });
    const r = (call('POST', '/api/recordings/start', { max_duration_s: 1 }).body as { recording: Recording }).recording;
    expect(r.max_duration_s).toBe(1);
    expect((call('POST', '/api/recordings/start', {}).body as { error: string }).error).toBe('A recording is already running. Stop it first.');
    step(3000);
    expect((call('GET', `/api/recordings/${r.id}`).body as { recording: Recording }).recording.end).toBe('max_duration');
    expect((call('GET', '/api/recordings/r999').body as { error: string }).error).toBe('There is no recording with this id.');
    expect(call('GET', `/api/recordings/${r.id}/parts/1.rec`).headers?.['Content-Disposition']).toBe('attachment; filename="p1.rec"');
    expect((call('GET', `/api/recordings/${r.id}/parts/2.rec`).body as { error: string }).error).toBe('The recording has no part 2.');
    expect((call('POST', `/api/recordings/${r.id}/markers`, { text: 'late' }).body as { error: string }).error).toBe('The recording is not running: give the note a time (t_s).');
    call('POST', '/api/_mock', { rec_busy: 1, rec_downloading: r.id });
    expect((call('GET', `/api/recordings/${r.id}/data`).body as { error: string }).error).toBe('Another download is running. Try again in a moment.');
    expect(call('GET', `/api/recordings/${r.id}/data`).status).toBe(200);
    expect((call('DELETE', `/api/recordings/${r.id}`).body as { error: string }).error).toBe('The recording is being downloaded. Try again when that is done.');
    call('POST', '/api/_mock', { rec_downloading: null });
    expect(call('DELETE', `/api/recordings/${r.id}`).status).toBe(200);
  });
});
