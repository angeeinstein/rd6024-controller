/* Time-series buffers for the chart and the CSV export.

   One Series per channel: points sorted by time (device milliseconds since boot), each with a
   low, a high and a middle value. Live samples (WebSocket) have lo = hi = mid; history buckets
   (GET /api/history, bucketed) carry min/max/mean. A missing sample is NaN and breaks the line
   (missing data is never 0).

   The supply is polled at about 5 Hz, so a day is ~430 000 points per channel: plain typed
   arrays and a min/max per pixel column in the chart are fast enough without a level-of-detail
   tree. */
import type { History, SampleBlock } from '../api/types';

/** Points kept per channel before the oldest are dropped (~11 h at 5 Hz). */
export const MAX_POINTS = 200_000;

export class Series {
  t = new Float64Array(1024);
  lo = new Float32Array(1024);
  hi = new Float32Array(1024);
  mid = new Float32Array(1024);
  n = 0;

  get first(): number {
    return this.n ? this.t[0] : NaN;
  }
  get last(): number {
    return this.n ? this.t[this.n - 1] : NaN;
  }

  private ensure(cap: number): void {
    if (cap <= this.t.length) return;
    let c = this.t.length;
    while (c < cap) c *= 2;
    const g = <T extends Float64Array | Float32Array>(a: T): T => {
      const b = new (a.constructor as new (n: number) => T)(c);
      b.set(a.subarray(0, this.n));
      return b;
    };
    this.t = g(this.t);
    this.lo = g(this.lo);
    this.hi = g(this.hi);
    this.mid = g(this.mid);
  }

  /** Appends a point after the last one; a point at or before the last is merged instead. */
  push(t: number, lo: number, hi: number, mid: number): void {
    if (this.n && t <= this.t[this.n - 1]) {
      this.merge([t], [lo], [hi], [mid], 0.5);
      return;
    }
    this.ensure(this.n + 1);
    const i = this.n++;
    this.t[i] = t;
    this.lo[i] = lo;
    this.hi[i] = hi;
    this.mid[i] = mid;
    this.trim();
  }

  /** Merges sorted points into the series. A new point closer than `tol` ms to a point already
      there is skipped: what is already there (live samples) wins over history. */
  merge(t: ArrayLike<number>, lo: ArrayLike<number>, hi: ArrayLike<number>, mid: ArrayLike<number>, tol: number): number {
    const m = t.length;
    if (!m) return 0;
    if (!this.n || t[0] > this.last + tol) {
      // the common case: everything is newer
      this.ensure(this.n + m);
      for (let k = 0; k < m; k++) {
        if (k && t[k] <= this.t[this.n - 1]) continue;
        const i = this.n++;
        this.t[i] = t[k];
        this.lo[i] = lo[k];
        this.hi[i] = hi[k];
        this.mid[i] = mid[k];
      }
      this.trim();
      return m;
    }
    const n = this.n;
    const T = new Float64Array(n + m);
    const L = new Float32Array(n + m);
    const H = new Float32Array(n + m);
    const M = new Float32Array(n + m);
    let i = 0;
    let k = 0;
    let o = 0;
    let added = 0;
    while (i < n || k < m) {
      if (k >= m || (i < n && this.t[i] <= t[k])) {
        T[o] = this.t[i];
        L[o] = this.lo[i];
        H[o] = this.hi[i];
        M[o] = this.mid[i];
        o++;
        i++;
        continue;
      }
      const tk = t[k];
      const near = (i < n && this.t[i] - tk < tol) || (o > 0 && tk - T[o - 1] < tol);
      if (!near) {
        T[o] = tk;
        L[o] = lo[k];
        H[o] = hi[k];
        M[o] = mid[k];
        o++;
        added++;
      }
      k++;
    }
    this.t = T;
    this.lo = L;
    this.hi = H;
    this.mid = M;
    this.n = o;
    this.trim();
    return added;
  }

  private trim(): void {
    if (this.n <= MAX_POINTS) return;
    const drop = this.n - Math.floor(MAX_POINTS * 0.9);
    this.t.copyWithin(0, drop, this.n);
    this.lo.copyWithin(0, drop, this.n);
    this.hi.copyWithin(0, drop, this.n);
    this.mid.copyWithin(0, drop, this.n);
    this.n -= drop;
  }

  /** First index with t >= x. */
  lower(x: number): number {
    let a = 0;
    let b = this.n;
    while (a < b) {
      const m = (a + b) >> 1;
      if (this.t[m] < x) a = m + 1;
      else b = m;
    }
    return a;
  }

  /** Lowest and highest value in [t0, t1]; [NaN, NaN] when there is none. */
  minMax(t0: number, t1: number): [number, number] {
    let mn = Infinity;
    let mx = -Infinity;
    for (let i = this.lower(t0); i < this.n && this.t[i] <= t1; i++) {
      const a = this.lo[i];
      const b = this.hi[i];
      if (a === a && a < mn) mn = a;
      if (b === b && b > mx) mx = b;
    }
    return Number.isFinite(mn) ? [mn, mx] : [NaN, NaN];
  }

  /** The value nearest to t within tol, or NaN. */
  valueAt(t: number, tol: number): number {
    const i = this.lower(t);
    let best = NaN;
    let bd = tol;
    for (const j of [i - 1, i]) {
      if (j < 0 || j >= this.n) continue;
      const d = Math.abs(this.t[j] - t);
      if (d <= bd) {
        bd = d;
        best = this.mid[j];
      }
    }
    return best;
  }

  clear(): void {
    this.n = 0;
  }
}

const nanOf = (v: number | null | undefined) => (v === null || v === undefined || !Number.isFinite(v) ? NaN : v);

class SeriesStore {
  private map = new Map<string, Series>();
  /** Bumped on every change: the chart redraws when it moved. */
  version = 0;
  /** Device time of the newest live sample, the start of a backfill after a reconnect. */
  lastLiveMs: number | null = null;

  get(key: string): Series {
    let s = this.map.get(key);
    if (!s) {
      s = new Series();
      this.map.set(key, s);
    }
    return s;
  }

  keys(): string[] {
    return [...this.map.keys()];
  }

  /** The oldest time any series holds, or null. */
  first(): number | null {
    let f = Infinity;
    for (const s of this.map.values()) if (s.n && s.first < f) f = s.first;
    return Number.isFinite(f) ? f : null;
  }

  /** A `samples` message from the WebSocket. */
  addSamples(b: SampleBlock): void {
    let end = -Infinity;
    for (const [key, vals] of Object.entries(b.ch)) {
      const s = this.get(key);
      for (let k = 0; k < vals.length; k++) {
        const t = b.t0_ms + k * b.dt_ms;
        const v = nanOf(vals[k]);
        s.push(t, v, v, v);
        if (t > end) end = t;
      }
    }
    if (Number.isFinite(end)) this.lastLiveMs = this.lastLiveMs === null ? end : Math.max(this.lastLiveMs, end);
    this.version++;
  }

  /** A GET /api/history answer: full-rate samples or min/max/mean buckets, merged without
      replacing what is already there. Returns the number of points added. */
  addHistory(h: History): number {
    let added = 0;
    if (h.ch) {
      for (const [key, vals] of Object.entries(h.ch)) {
        const t = vals.map((_, k) => h.t0_ms + k * h.dt_ms);
        const v = vals.map(nanOf);
        added += this.get(key).merge(t, v, v, v, h.dt_ms / 2);
      }
    }
    const b = h.buckets;
    if (b) {
      for (const [key, c] of Object.entries(b.ch)) {
        const n = Math.min(c.min.length, c.max.length, c.mean.length);
        const t: number[] = [];
        const lo: number[] = [];
        const hi: number[] = [];
        const mid: number[] = [];
        for (let k = 0; k < n; k++) {
          // a bucket is drawn at its middle
          t.push(b.t0_ms + (k + 0.5) * b.dt_ms);
          const m = nanOf(c.mean[k]);
          lo.push(c.min[k] === null ? m : nanOf(c.min[k]));
          hi.push(c.max[k] === null ? m : nanOf(c.max[k]));
          mid.push(m);
        }
        added += this.get(key).merge(t, lo, hi, mid, b.dt_ms / 2);
      }
    }
    if (added) this.version++;
    return added;
  }

  /** The device restarted (its clock went back): the old points belong to another time base. */
  clear(): void {
    for (const s of this.map.values()) s.clear();
    this.lastLiveMs = null;
    this.version++;
  }
}

export const seriesStore = new SeriesStore();

/** Series that are replaced as a whole (a recording's or the long history's points for the visible
    range), for a chart that does not show the live data. */
export class StaticStore {
  private map = new Map<string, Series>();
  version = 0;

  get(key: string): Series {
    let s = this.map.get(key);
    if (!s) {
      s = new Series();
      this.map.set(key, s);
    }
    return s;
  }

  /** Replaces a series by these points (sorted by time; NaN breaks the line). */
  set(key: string, p: { t: number[]; lo: number[]; hi: number[]; mid: number[] }): void {
    const s = this.get(key);
    s.clear();
    s.merge(p.t, p.lo, p.hi, p.mid, 0);
    this.version++;
  }

  clear(): void {
    for (const s of this.map.values()) s.clear();
    this.version++;
  }
}
export type { SeriesStore };
