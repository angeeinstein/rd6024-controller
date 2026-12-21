/* The long history (GET /api/history/long) as chart points. Small, because the Control screen's
   chart uses it; the rest of the recording logic is in recording.ts. */
import type { LongHistory } from '../api/types';

/** Points of one channel for the chart: time (ms), low, high, middle; NaN is a gap. */
export interface Points {
  t: number[];
  lo: number[];
  hi: number[];
  mid: number[];
}

const nanOf = (v: number | null | undefined) => (typeof v === 'number' && Number.isFinite(v) ? v : NaN);

/** The long history as points per channel, in Unix ms at each bucket's middle; null is NaN. */
export function longToPoints(h: LongHistory): Record<string, Points> {
  const t0 = Date.parse(h.t0_utc);
  const out: Record<string, Points> = {};
  for (const [c, v] of Object.entries(h.ch)) {
    const o: Points = { t: [], lo: [], hi: [], mid: [] };
    for (let i = 0; i < h.count; i++) {
      const mean = nanOf(v.mean?.[i]);
      const lo = v.min ? nanOf(v.min[i]) : mean;
      const hi = v.max ? nanOf(v.max[i]) : mean;
      o.t.push(t0 + (i + 0.5) * h.dt_s * 1000);
      o.mid.push(mean);
      o.lo.push(Number.isNaN(lo) ? mean : lo);
      o.hi.push(Number.isNaN(hi) ? mean : hi);
    }
    out[c] = o;
  }
  return out;
}

