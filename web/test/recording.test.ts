/* The recording logic of the UI (src/lib/recording.ts, src/lib/longhistory.ts): the estimate
   from the space and the record sizes, lengths and sizes in words, the export URL and its one
   refusal, the DST note, the chart points of /data and the long history with their gaps (NaN,
   never 0), and the cover curve. */
import { afterEach, describe, expect, it, vi } from 'vitest';
import type { LongHistory, RecData, Recording } from '../src/api/types';
import { setFetch } from '../src/api/client';
import { RecSource } from '../src/views/files/RecordingView';
import { bytesPerSecond, coverPath, CSV_DEFAULTS, csvProblem, csvUrl, dataToPoints, dstNote, estimateSeconds, estimateText, fmtLength, fmtSize, gapText, loadChoices, longToPoints, recordBytes } from '../src/lib/recording';
import { dataAnswer, decodePart } from '../mock/rec';
import { MockDevice } from '../mock/device';

describe('the estimate', () => {
  it('uses the record sizes of recording-format.md', () => {
    expect(recordBytes(4, 0)).toBe(24); // 8 + 4 × 4
    expect(recordBytes(4, 1)).toBe(52); // 4 + 12 × 4
    expect(bytesPerSecond(4, 1)).toBe(52);
    expect(bytesPerSecond(4, 10)).toBeCloseTo(5.2);
    expect(bytesPerSecond(4, 0)).toBe(120); // about 5 reads a second
  });

  it('says how long the free space lasts at this rate (the spec’s example: about 6.5 h)', () => {
    const s = estimateSeconds({ free_for_recordings: 1_200_000 }, 4, 1)!;
    expect(s / 3600).toBeCloseTo(6.4, 1);
    expect(estimateText(s)).toBe('about 6 h 20 min with the free space');
    expect(estimateText(estimateSeconds({ free_for_recordings: 1_200_000 }, 4, 10))).toBe('about 2 d 16 h with the free space');
    expect(estimateText(estimateSeconds({ free_for_recordings: 2000 }, 4, 1))).toBe('not even 1 minute with the free space: delete old recordings first');
    expect(estimateSeconds(null, 4, 1)).toBeNull();
    expect(estimateText(null)).toBe('the free space is not known');
  });

  it('writes lengths, sizes and the gap badge', () => {
    expect(fmtLength(45)).toBe('45 s');
    expect(fmtLength(3 * 3600 + 12 * 60)).toBe('3 h 12 min');
    expect(fmtLength(3 * 86400 + 4 * 3600)).toBe('3 d 4 h');
    expect(fmtLength(null)).toBe('—');
    expect(fmtSize(599040)).toBe('585 KB');
    expect(fmtSize(1_300_000)).toBe('1.2 MB');
    expect(gapText({ gaps: 0, gap_s: 0 })).toBe('clean');
    expect(gapText({ gaps: 3, gap_s: 41 })).toBe('3 gaps, 41 s in all');
    expect(gapText({ gaps: 1, gap_s: 4 })).toBe('1 gap, 4 s in all');
  });
});

describe('the export', () => {
  it('builds the CSV URL with every choice, the browser’s offset for local times, and a range', () => {
    expect(csvUrl('r12', CSV_DEFAULTS, null, 60)).toBe('/api/recordings/r12/csv?delimiter=comma&decimal=point&time=utc&values=mean&markers=true&bom=true');
    expect(csvUrl('r12', { ...CSV_DEFAULTS, delimiter: 'semicolon', decimal: 'comma', time: 'local', values: 'all', markers: false, bom: false }, { from_s: 10, to_s: 70.5 }, -300)).toBe(
      '/api/recordings/r12/csv?delimiter=semicolon&decimal=comma&time=local&tz_offset_min=-300&values=all&markers=false&bom=false&from_s=10&to_s=70.5',
    );
    expect(csvUrl('r12', { ...CSV_DEFAULTS, decimal: 'comma' }, null, 0)).toBeNull();
    expect(csvProblem({ ...CSV_DEFAULTS, decimal: 'comma' })).toMatch(/^A decimal comma needs another delimiter/);
  });

  it('the URL is one the mock (the firmware’s stand-in) accepts with the same choices', () => {
    let t = 1_000_000;
    const d = new MockDevice({ now: () => t });
    const call = (method: string, path: string, body?: unknown, query: Record<string, string> = {}) => d.handle({ method, path, query, body, csrf: true });
    call('POST', '/api/time', { unix_ms: Date.parse('2026-12-20T14:03:00Z') });
    const id = (call('POST', '/api/recordings/start', { channels: ['out1.v'], step_s: 1 }).body as { recording: { id: string } }).recording.id;
    for (let k = 0; k < 20; k++) {
      t += 200;
      d.tick();
    }
    const url = new URL(csvUrl(id, { ...CSV_DEFAULTS, delimiter: 'tab', time: 'seconds', bom: false }, null, 0)!, 'http://x');
    const r = call('GET', url.pathname, undefined, Object.fromEntries(url.searchParams));
    expect(r.status).toBe(200);
    expect(r.text?.split('\r\n')[0]).toBe('time_s\tout1.v_V\tmarker');
  });

  it('notes a change of daylight saving time during a recording (one offset for the file)', () => {
    // this test runs in the machine's time zone: only check what the offsets say
    const a = Date.parse('2026-03-28T12:00:00Z');
    const across = dstNote('2026-03-28T12:00:00Z', 2 * 86400);
    const same = -new Date(a).getTimezoneOffset() === -new Date(a + 2 * 86400_000).getTimezoneOffset();
    expect(across === null).toBe(same);
    expect(dstNote(null, 1000)).toBeNull();
    expect(dstNote('2026-07-01T12:00:00Z', 60)).toBeNull();
  });
});

describe('chart points', () => {
  it('draws each step at its middle, nulls and the restart gap as NaN (never 0)', () => {
    const d: RecData = {
      markers: [],
      parts: [
        { k: 1, t0_s: 0, start_utc: null, dt_s: 1, count: 3, bucketed: false, ch: { 'out1.v': { min: [11.9, null, 12.0], max: [12.1, null, 12.2], mean: [12, null, 12.1] } } },
        { k: 2, t0_s: 60, start_utc: null, dt_s: 1, count: 2, bucketed: false, ch: { 'out1.v': { min: [0, 0], max: [0, 0], mean: [0, 0] } } },
      ],
    };
    const p = dataToPoints(d, ['out1.v', 'out1.i'])['out1.v'];
    expect(p.t.slice(0, 3)).toEqual([500, 1500, 2500]);
    expect(p.mid[1]).toBeNaN();
    expect(p.lo[0]).toBe(11.9);
    expect(p.hi[2]).toBe(12.2);
    // a break before part 2, then its real 0 V
    expect(p.mid[3]).toBeNaN();
    expect(p.t[3]).toBeLessThan(60_500);
    expect(p.t[4]).toBe(60_500);
    expect(p.mid[4]).toBe(0);
    // a channel the answer does not have: no points at all
    expect(dataToPoints(d, ['out1.i'])['out1.i'].mid.every((x) => Number.isNaN(x))).toBe(true);
  });

  it('every reading: t from t0_s; buckets: t0_s + (i + ½) dt_s, from the mock’s real answer', () => {
    const r: RecData = { markers: [], parts: [{ k: 1, t0_s: 10, start_utc: null, dt_s: null, count: 3, bucketed: false, t: [0, 0.2, 1.6], ch: { 'out1.v': { v: [5, null, 5.5] } } }] };
    const p = dataToPoints(r, ['out1.v'])['out1.v'];
    // a hole of more than 1 s between two readings (a lost link, a bad record left out) is a gap
    expect(p.t).toEqual([10_000, 10_200, 10_201, 11_600]);
    expect(p.mid[1]).toBeNaN();
    expect(p.mid[2]).toBeNaN();
    expect(p.mid[3]).toBe(5.5);
    // readings 1 s apart or closer stay joined
    const q = dataToPoints({ parts: [{ ...r.parts[0], t: [0, 1, 2], ch: { 'out1.v': { v: [1, 2, 3] } } }] }, ['out1.v'])['out1.v'];
    expect(q.mid).toEqual([1, 2, 3]);
    // the golden part: 6 steps of 1 s with a gap, bucketed into 3
    const FILES = import.meta.glob('../../tools/tests/data/sample.rec', { eager: true, query: '?inline', import: 'default' }) as Record<string, string>;
    const url = Object.values(FILES)[0];
    const bytes = Uint8Array.from(atob(url.slice(url.indexOf(',') + 1)), (c) => c.charCodeAt(0));
    const part = decodePart(bytes);
    const ans = dataAnswer([part], ['out1.v'], null, null, 3);
    expect(ans[0].bucketed).toBe(true);
    expect(ans[0].dt_s).toBe(2);
    const b = dataToPoints({ parts: ans }, ['out1.v'])['out1.v'];
    expect(b.t).toEqual([1000, 3000, 5000]);
    expect(b.lo[0]).toBeCloseTo(12.0, 4);
    expect(b.mid[1]).toBeCloseTo(12.12, 3); // the gap does not pull the mean to 0
    expect(b.hi[2]).toBeCloseTo(12.29, 2);
  });

  it('the long history: each bucket at its middle, a band where min/max are given, null as NaN', () => {
    const h: LongHistory = {
      tier: 'fine',
      t0_utc: '2026-12-20T00:00:00Z',
      dt_s: 60,
      count: 3,
      ch: { 'out1.v': { min: [11, null, 0], max: [13, null, 0], mean: [12, null, 0] }, 'out1.p': { max: [30, null, 0], mean: [24, null, 0] } },
    };
    const p = longToPoints(h);
    const t0 = Date.parse('2026-12-20T00:00:00Z');
    expect(p['out1.v'].t).toEqual([t0 + 30_000, t0 + 90_000, t0 + 150_000]);
    expect(p['out1.v'].lo[0]).toBe(11);
    expect(p['out1.v'].mid[1]).toBeNaN();
    expect(p['out1.v'].mid[2]).toBe(0); // the output was off: a real 0
    expect(p['out1.p'].lo[0]).toBe(24); // no minimum: the band starts at the mean
    expect(p['out1.p'].hi[0]).toBe(30);
  });

  it('the cover curve breaks at gaps', () => {
    expect(coverPath([1, 2, null, 3], 30, 10)).toBe('M0.0 9.0L10.0 5.0M30.0 1.0');
    expect(coverPath([null, null], 30, 10)).toBe('');
  });
});

describe('the recording chart’s fetches', () => {
  const rec = { id: 'r1', name: 'x', channels: [{ name: 'out1.v', unit: 'V', label: 'Voltage' }], started_utc: null, duration_s: 10 } as unknown as Recording;
  const answer = (v: number) => new Response(JSON.stringify({ parts: [{ k: 1, t0_s: 0, start_utc: null, dt_s: 1, count: 1, bucketed: false, ch: { 'out1.v': { min: [v], max: [v], mean: [v] } } }], markers: [] }), { status: 200 });
  afterEach(() => setFetch((...a) => fetch(...a)));

  it('a newer request aborts the one in flight; a 503 is tried once more', async () => {
    const urls: string[] = [];
    let first: ((r: Response) => void) | null = null;
    setFetch((url, init) => {
      urls.push(String(url));
      if (urls.length === 1)
        return new Promise<Response>((res, rej) => {
          first = res;
          init?.signal?.addEventListener('abort', () => rej(Object.assign(new Error('aborted'), { name: 'AbortError' })));
        });
      if (urls.length === 2) return Promise.resolve(new Response(JSON.stringify({ error: 'Another download is running. Try again in a moment.' }), { status: 503 }));
      return Promise.resolve(answer(7));
    });
    const errors: (string | null)[] = [];
    const s = new RecSource(rec, (e) => errors.push(e));
    const a = s.load(0, 5000, 300);
    const b = s.load(5000, 10000, 300);
    expect(await a).toBe(false); // superseded: dropped, no error shown
    expect(first).not.toBeNull();
    expect(await b).toBe(true); // after one retry
    expect(urls.length).toBe(3);
    expect(urls[2]).toContain('from_s=5&to_s=10');
    expect(s.get('out1.v').mid[0]).toBe(7);
    expect(errors.filter((e) => e !== null)).toEqual([]);
  });

  it('a second 503 is shown as the controller’s sentence', async () => {
    setFetch(() => Promise.resolve(new Response(JSON.stringify({ error: 'Another download is running. Try again in a moment.' }), { status: 503 })));
    const errors: (string | null)[] = [];
    const s = new RecSource(rec, (e) => errors.push(e));
    expect(await s.load(null, null, 300)).toBe(false);
    expect(errors).toEqual(['Another download is running. Try again in a moment.']);
  });
});

describe('the export choices', () => {
  it('restores the last choices, never a decimal comma with the comma as delimiter', () => {
    const store = new Map<string, string>();
    const ls = { getItem: (k: string) => store.get(k) ?? null, setItem: (k: string, v: string) => void store.set(k, v) };
    vi.stubGlobal('localStorage', ls);
    try {
      store.set('rd6024.csvChoices', JSON.stringify({ delimiter: 'comma', decimal: 'comma', time: 'local', values: 'all', markers: false, bom: false }));
      expect(loadChoices()).toEqual({ delimiter: 'semicolon', decimal: 'comma', time: 'local', values: 'all', markers: false, bom: false });
      store.set('rd6024.csvChoices', '{"delimiter":"pipe"}');
      expect(loadChoices()).toEqual(CSV_DEFAULTS);
    } finally {
      vi.unstubAllGlobals();
    }
  });
});
