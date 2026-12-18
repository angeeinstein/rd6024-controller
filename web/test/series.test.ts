import { beforeEach, describe, expect, it } from 'vitest';
import { MAX_POINTS, Series, seriesStore } from '../src/store/series';

const vals = (s: Series) => Array.from(s.mid.subarray(0, s.n));
const times = (s: Series) => Array.from(s.t.subarray(0, s.n));

describe('Series', () => {
  it('appends in order and finds ranges', () => {
    const s = new Series();
    for (let k = 0; k < 10; k++) s.push(k * 200, k, k, k);
    expect(s.n).toBe(10);
    expect(s.lower(450)).toBe(3);
    expect(s.minMax(400, 1000)).toEqual([2, 5]);
    expect(s.valueAt(610, 50)).toBe(3);
    expect(s.valueAt(700, 50)).toBeNaN();
  });

  it('merges history into a gap without replacing live samples', () => {
    const s = new Series();
    for (const t of [0, 200, 400]) s.push(t, 1, 1, 1);
    for (const t of [2000, 2200]) s.push(t, 2, 2, 2);
    // history covers the gap and overlaps both sides with other values
    const t = [400, 600, 800, 1000, 1200, 1400, 1600, 1800, 2000];
    const v = t.map(() => 9);
    const added = s.merge(t, v, v, v, 100);
    expect(added).toBe(7);
    expect(times(s)).toEqual([0, 200, 400, 600, 800, 1000, 1200, 1400, 1600, 1800, 2000, 2200]);
    // the live values at 400 and 2000 are kept
    expect(s.valueAt(400, 1)).toBe(1);
    expect(s.valueAt(2000, 1)).toBe(2);
    expect(s.valueAt(1000, 1)).toBe(9);
  });

  it('keeps a missing sample as NaN (a gap), never 0', () => {
    const s = new Series();
    s.push(0, 1, 1, 1);
    s.push(200, NaN, NaN, NaN);
    s.push(400, 3, 3, 3);
    expect(vals(s)[1]).toBeNaN();
    expect(s.minMax(0, 400)).toEqual([1, 3]);
  });

  it('drops the oldest points above the cap', () => {
    const s = new Series();
    for (let k = 0; k < MAX_POINTS + 10; k++) s.push(k, k, k, k);
    expect(s.n).toBeLessThanOrEqual(MAX_POINTS);
    expect(s.last).toBe(MAX_POINTS + 9);
    expect(s.first).toBeGreaterThan(0);
  });
});

describe('seriesStore', () => {
  beforeEach(() => seriesStore.clear());

  it('adds WebSocket sample blocks on their time base', () => {
    seriesStore.addSamples({ t0_ms: 1000, dt_ms: 200, ch: { 'out1.v': [12, null, 12.02] } });
    const s = seriesStore.get('out1.v');
    expect(times(s)).toEqual([1000, 1200, 1400]);
    expect(vals(s)[1]).toBeNaN();
    expect(seriesStore.lastLiveMs).toBe(1400);
  });

  it('adds bucketed history with min/max/mean, drawn at the bucket middle', () => {
    const v0 = seriesStore.version;
    const n = seriesStore.addHistory({
      t0_ms: 0,
      dt_ms: 200,
      ch: null,
      buckets: { t0_ms: 0, dt_ms: 2000, ch: { 'out1.i': { min: [0.9, null], max: [1.1, null], mean: [1, null] } } },
    });
    expect(n).toBe(2);
    expect(seriesStore.version).toBeGreaterThan(v0);
    const s = seriesStore.get('out1.i');
    expect(times(s)).toEqual([1000, 3000]);
    expect(s.lo[0]).toBeCloseTo(0.9);
    expect(s.hi[0]).toBeCloseTo(1.1);
    expect(vals(s)[1]).toBeNaN();
  });
});
