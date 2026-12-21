/* Canvas time-series chart, ported from windtunnel-controller's TimeChart: live follow, pan
   (drag), zoom (pinch, wheel, buttons), tap or hover readout, double-tap (double-click) back to
   live, min/max per pixel column, one y axis per unit (the first on the left, the others on
   the right), and markers (the device's events) as thin lines.

   The live chart's times are device milliseconds since boot (t_ms); the labels show the local
   wall-clock time. Another source (a recording, the long history) brings its own series, time
   line and extent: it is not live, double-tap shows all of it, and its labels are the wall-clock
   time when it has one, else the time since its start.
   It redraws on requestAnimationFrame when something changed, never per message. */
import { devNow, toWall } from '../store/clock';
import { seriesStore, type Series } from '../store/series';
import { fmtTime } from '../lib/format';

const STEPS = [1, 2, 5, 10, 15, 30, 60, 120, 300, 600, 900, 1800, 3600, 7200, 10800, 21600, 43200, 86400, 172800, 604800].map((s) => s * 1000);

/** Where a chart's data comes from. */
export interface ChartSource {
  get(key: string): Series;
  readonly version: number;
  /** follows the newest data (the live chart) */
  live: boolean;
  /** the newest time there is (or can be) data, in the source's time */
  now(): number;
  /** the oldest time */
  min(): number;
  maxSpan: number;
  /** wall-clock ms of time t, or null (no clock: the labels show the time since min()) */
  wall(t: number): number | null;
  /** a step in time wider than this breaks the line (ms per pixel given); null: only NaN does */
  gapMs(msPerPx: number): number | null;
  /** lo..hi drawn as a band (min/max of buckets) */
  band?: boolean;
  /** the narrowest view (ms); default MIN_SPAN */
  minSpan?: number;
}

export const liveSource: ChartSource = {
  get: (k) => seriesStore.get(k),
  get version() {
    return seriesStore.version;
  },
  live: true,
  now: () => devNow(),
  min: () => 0,
  maxSpan: 24 * 3600_000,
  wall: (t) => toWall(t),
  gapMs: (mpp) => Math.max(1500, mpp * 3),
};

const pad2 = (n: number) => String(n).padStart(2, '0');
/** "1:02:03" (or "2 d 01:02") from ms since the start. */
function fmtElapsed(ms: number, seconds: boolean): string {
  const s = Math.max(0, Math.round(ms / 1000));
  const d = Math.floor(s / 86400);
  const h = Math.floor((s % 86400) / 3600);
  const m = Math.floor((s % 3600) / 60);
  const hm = `${h}:${pad2(m)}${seconds ? ':' + pad2(s % 60) : ''}`;
  return d ? `${d} d ${hm}` : hm;
}
/** "12-20 14:00" for spans of days. */
function fmtDayTime(ms: number): string {
  const d = new Date(ms);
  return `${pad2(d.getMonth() + 1)}-${pad2(d.getDate())} ${pad2(d.getHours())}:${pad2(d.getMinutes())}`;
}
export const MIN_SPAN = 10_000;
export const MAX_SPAN = 24 * 3600_000;
/** Live plots end this far before "now", so the newest samples have arrived. */
const LIVE_LAG = 400;
const AXIS_W = 48;

function niceStep(range: number, n: number): number {
  const raw = range / n;
  const p = Math.pow(10, Math.floor(Math.log10(raw)));
  const f = raw / p;
  return (f < 1.5 ? 1 : f < 3 ? 2 : f < 7 ? 5 : 10) * p;
}
function fmtY(v: number, step: number): string {
  const d = Math.max(0, -Math.floor(Math.log10(step) + 1e-9));
  const s = v.toFixed(Math.min(d, 4));
  return /^-0(\.0*)?$/.test(s) ? s.slice(1) : s;
}
const clamp = (x: number, a: number, b: number) => Math.min(b, Math.max(a, x));
const cssVar = (n: string) => getComputedStyle(document.documentElement).getPropertyValue(n).trim() || '#888';

export interface SeriesView {
  key: string;
  label: string;
  unit: string;
  digits: number;
  /** CSS variable of the colour, e.g. "--c-v" */
  color: string;
  dashed?: boolean;
}

export interface Marker {
  t: number;
  text: string;
  /** CSS variable of the colour */
  color: string;
}

export interface ChartOptions {
  series: SeriesView[];
  span?: number;
  onView?: (c: TimeChart) => void;
  /** markers in [t0, t1] */
  markers?: (t0: number, t1: number) => Marker[];
  /** called when the view starts before the loaded data (to load older history) */
  needData?: (t0: number, t1: number, pixels: number) => void;
  /** the data's source; default: the live channels */
  source?: ChartSource;
}

interface Ptr {
  x: number;
  x0: number;
  y0: number;
  t: number;
  touch: boolean;
}

/** Minimum axis span per unit, so noise does not fill the whole height. */
const MIN_AXIS: Record<string, number> = { V: 0.2, A: 0.05, W: 0.5, '°C': 2 };

export class TimeChart {
  private cv: HTMLCanvasElement;
  private ctx: CanvasRenderingContext2D;
  series: SeriesView[];
  span: number;
  live = true;
  private t1: number | null = null;
  private L = AXIS_W;
  private R = 14;
  private w = 300;
  private h = 150;
  private onView: (c: TimeChart) => void;
  private markers: (t0: number, t1: number) => Marker[];
  private needData: (t0: number, t1: number, pixels: number) => void;
  private cursor: number | null = null;
  private ptr = new Map<number, Ptr>();
  private panning = false;
  private panT1 = 0;
  private before = { live: true, t1: null as number | null, span: 0 };
  private moved = false;
  private pinch0: { dist: number; span: number; tMid: number } | null = null;
  private dirty = true;
  private dead = false;
  // every listener bind() adds, removed at once by destroy(): a chart made again on the same
  // canvas (another range) must not leave the old one's handlers and data alive
  private readonly listeners = new AbortController();
  private ro: ResizeObserver;
  private lastDraw = 0;
  private seenVersion = -1;
  private lastTap = 0;
  private colors: Record<string, string> = {};
  private needTimer: ReturnType<typeof setTimeout> | undefined;
  readonly src: ChartSource;

  constructor(canvas: HTMLCanvasElement, opts: ChartOptions) {
    this.cv = canvas;
    this.ctx = canvas.getContext('2d')!;
    this.series = opts.series;
    this.span = opts.span ?? 5 * 60_000;
    this.onView = opts.onView ?? (() => undefined);
    this.markers = opts.markers ?? (() => []);
    this.needData = opts.needData ?? (() => undefined);
    this.src = opts.source ?? liveSource;
    if (!this.src.live) {
      // a finished set of data: show all of it
      this.live = false;
      this.t1 = this.src.now();
      this.span = clamp(opts.span ?? this.src.now() - this.src.min(), this.src.minSpan ?? MIN_SPAN, this.src.maxSpan);
    }
    this.ro = new ResizeObserver(() => this.resize());
    this.ro.observe(canvas.parentElement!);
    this.bind();
    this.resize();
    this.readColors();
    const loop = () => {
      if (this.dead) return;
      if (this.src.version !== this.seenVersion) {
        this.seenVersion = this.src.version;
        this.dirty = true;
      }
      if (this.dirty || this.live || this.cursor !== null) this.draw();
      requestAnimationFrame(loop);
    };
    requestAnimationFrame(loop);
  }

  destroy(): void {
    this.dead = true;
    this.listeners.abort();
    this.ro.disconnect();
    clearTimeout(this.needTimer);
  }

  /** Theme changed: read the CSS colours again. */
  readColors(): void {
    const names = ['--fg', '--muted', '--line', '--grid', '--panel', '--accent', '--warn', '--bad', ...this.series.map((s) => s.color)];
    for (const n of names) this.colors[n] = cssVar(n);
    this.dirty = true;
  }

  setSeries(s: SeriesView[]): void {
    this.series = s;
    this.readColors();
    this.changed();
  }

  setSpan(s: number): void {
    const c = this.end() - this.span / 2;
    this.span = s;
    if (!this.live) this.t1 = c + s / 2;
    this.changed();
  }

  goLive(): void {
    this.cursor = null;
    if (!this.src.live) {
      // not live data: back to all of it
      this.t1 = this.src.now();
      this.span = clamp(this.src.now() - this.src.min(), this.src.minSpan ?? MIN_SPAN, this.src.maxSpan);
      this.changed();
      return;
    }
    this.live = true;
    this.t1 = null;
    this.changed();
  }

  /** The source's extent changed (a recording grew): a view showing its end follows it. */
  extentChanged(followEnd: boolean): void {
    if (!this.src.live && followEnd) this.t1 = this.src.now();
    this.changed();
  }

  end(): number {
    return this.live || this.t1 === null ? this.src.now() - LIVE_LAG : this.t1;
  }
  start(): number {
    return this.end() - this.span;
  }

  zoom(f: number, atT?: number): void {
    const e = this.end();
    const a = atT ?? e - this.span / 2;
    const ns = clamp(this.span * f, this.src.minSpan ?? MIN_SPAN, this.src.maxSpan);
    const frac = (e - a) / this.span;
    if (this.live && atT === undefined) this.span = ns;
    else {
      this.live = false;
      this.t1 = a + frac * ns;
      this.span = ns;
    }
    this.changed();
  }

  /** The canvas as a PNG, for the export. */
  toBlob(): Promise<Blob | null> {
    return new Promise((r) => this.cv.toBlob(r, 'image/png'));
  }

  private changed(): void {
    this.clampView();
    this.dirty = true;
    this.onView(this);
    clearTimeout(this.needTimer);
    this.needTimer = setTimeout(() => {
      if (!this.dead) this.needData(this.start(), this.end(), Math.max(100, this.w - this.L - this.R));
    }, 250);
  }

  private clampView(): void {
    this.span = clamp(this.span, this.src.minSpan ?? MIN_SPAN, this.src.maxSpan);
    if (!this.src.live) {
      // a finished set of data: the view stays near it
      const lo = this.src.min();
      const hi = this.src.now();
      if (this.t1 !== null) this.t1 = clamp(this.t1, lo + this.span * 0.2, Math.max(hi + this.span * 0.05, lo + this.span * 0.2));
      return;
    }
    const hi = devNow() - LIVE_LAG;
    if (!this.live && this.t1 !== null) {
      this.t1 = clamp(this.t1, Math.max(0, hi - this.src.maxSpan) + this.span * 0.2, hi);
      if (this.t1 >= hi - 50) {
        this.live = true;
        this.t1 = null;
      }
    }
  }

  private resize(): void {
    const r = this.cv.parentElement!.getBoundingClientRect();
    const d = window.devicePixelRatio || 1;
    this.w = Math.max(50, r.width);
    this.h = Math.max(50, r.height);
    this.cv.width = Math.round(this.w * d);
    this.cv.height = Math.round(this.h * d);
    this.ctx.setTransform(d, 0, 0, d, 0, 0);
    this.dirty = true;
  }

  private xOf(t: number): number {
    return this.L + ((t - (this.end() - this.span)) / this.span) * (this.w - this.L - this.R);
  }
  private tOf(x: number): number {
    return this.end() - this.span + ((x - this.L) / (this.w - this.L - this.R)) * this.span;
  }

  private bind(): void {
    // Touch: the canvas has touch-action: pan-y. A vertical swipe scrolls the page; a sideways
    // drag moves through time; two fingers zoom. Mouse: drag, wheel, double-click for live.
    const cv = this.cv;
    const signal = this.listeners.signal;
    cv.addEventListener('pointerdown', (e) => {
      cv.setPointerCapture?.(e.pointerId);
      if (this.ptr.size === 0) {
        this.before = { live: this.live, t1: this.t1, span: this.span };
        this.moved = false;
      }
      this.ptr.set(e.pointerId, { x: e.offsetX, x0: e.offsetX, y0: e.offsetY, t: performance.now(), touch: e.pointerType === 'touch' });
      this.panT1 = this.end();
      this.pinch0 = null;
    }, { signal });
    cv.addEventListener('pointermove', (e) => {
      const p = this.ptr.get(e.pointerId);
      if (!p) {
        if (e.pointerType === 'mouse') {
          this.cursor = this.tOf(e.offsetX);
          this.dirty = true;
        }
        return;
      }
      p.x = e.offsetX;
      if (this.ptr.size === 1) {
        const dx = p.x - p.x0;
        if (!this.panning) {
          if (Math.abs(dx) < (p.touch ? 8 : 4)) return;
          if (p.touch && Math.abs(dx) < Math.abs(e.offsetY - p.y0)) return;
        }
        this.panning = true;
        this.moved = true;
        this.live = false;
        this.cursor = null;
        this.t1 = this.panT1 - (dx / (this.w - this.L - this.R)) * this.span;
        this.changed();
      } else if (this.ptr.size === 2) {
        const [a, b] = [...this.ptr.values()];
        const dist = Math.abs(a.x - b.x) + 1;
        const mid = (a.x + b.x) / 2;
        if (!this.pinch0) {
          this.pinch0 = { dist, span: this.span, tMid: this.tOf(mid) };
          return;
        }
        const ns = clamp(this.pinch0.span * (this.pinch0.dist / dist), this.src.minSpan ?? MIN_SPAN, this.src.maxSpan);
        this.live = false;
        this.moved = true;
        const frac = (mid - this.L) / (this.w - this.L - this.R);
        this.span = ns;
        this.t1 = this.pinch0.tMid + (1 - frac) * ns;
        this.changed();
      }
    }, { signal });
    const up = (e: PointerEvent) => {
      const p = this.ptr.get(e.pointerId);
      this.ptr.delete(e.pointerId);
      if (e.type === 'pointercancel') {
        if (this.ptr.size === 0 && this.moved) {
          this.live = this.before.live;
          this.t1 = this.before.t1;
          this.span = this.before.span;
          this.moved = false;
          this.changed();
        }
      } else if (p && !this.panning && this.ptr.size === 0 && performance.now() - p.t < 300 && e.pointerType !== 'mouse') {
        const now = performance.now();
        if (now - this.lastTap < 350) this.goLive();
        else {
          this.cursor = this.tOf(p.x);
          this.dirty = true;
        }
        this.lastTap = now;
      }
      if (this.ptr.size === 0) {
        this.panning = false;
        this.pinch0 = null;
      } else if (this.ptr.size === 1) {
        const rest = [...this.ptr.values()][0];
        rest.x0 = rest.x;
        this.panT1 = this.end();
        this.pinch0 = null;
        this.panning = true;
      }
    };
    cv.addEventListener('pointerup', up, { signal });
    cv.addEventListener('pointercancel', up, { signal });
    cv.addEventListener('pointerleave', (e) => {
      if (e.pointerType === 'mouse') {
        this.cursor = null;
        this.dirty = true;
      }
    }, { signal });
    cv.addEventListener(
      'wheel',
      (e) => {
        e.preventDefault();
        this.zoom(e.deltaY > 0 ? 1.2 : 1 / 1.2, this.tOf(e.offsetX));
      },
      { passive: false, signal },
    );
    cv.addEventListener('dblclick', () => this.goLive(), { signal });
  }

  private draw(): void {
    const nowP = performance.now();
    // live and idle: about 12 frames a second are plenty for 5 Hz data
    if (this.live && !this.dirty && this.cursor === null && nowP - this.lastDraw < 80) return;
    if (this.live) this.clampView();
    this.lastDraw = nowP;
    this.dirty = false;
    const ctx = this.ctx;
    const { w, h } = this;
    const C = this.colors;
    const muted = C['--muted'];
    const grid = C['--grid'];
    const line = C['--line'];
    const ser = this.series.map((s) => ({ s, data: this.src.get(s.key), col: C[s.color] ?? cssVar(s.color) }));
    const units = [...new Set(ser.map((x) => x.s.unit))];
    this.L = AXIS_W;
    this.R = units.length > 1 ? AXIS_W * (units.length - 1) : 14;
    const T = 20;
    const B = 24;
    const pw = w - this.L - this.R;
    const ph = h - T - B;
    ctx.clearRect(0, 0, w, h);
    const t1 = this.end();
    const t0 = t1 - this.span;
    const ax: Record<string, { mn: number; mx: number; step: number; side: 'l' | 'r'; idx: number; y: (v: number) => number }> = {};
    let any = false;
    units.forEach((u, i) => {
      let mn = Infinity;
      let mx = -Infinity;
      for (const x of ser) {
        if (x.s.unit !== u) continue;
        const [a, b] = x.data.minMax(t0, t1);
        if (a < mn) mn = a;
        if (b > mx) mx = b;
      }
      if (!Number.isFinite(mn) || !Number.isFinite(mx)) {
        mn = 0;
        mx = 1;
      } else any = true;
      // V, A and W are never negative on this supply: keep 0 in view when the values are near it
      if (mn >= 0 && mn < (mx - mn) * 0.5) mn = 0;
      const ms = MIN_AXIS[u] ?? 0.01;
      if (mx - mn < ms) {
        if (mn === 0) mx = ms;
        else {
          const c = (mn + mx) / 2;
          mn = c - ms / 2;
          mx = c + ms / 2;
        }
      }
      const p = (mx - mn) * 0.08;
      mx += p;
      if (mn !== 0) mn -= p;
      const step = niceStep(mx - mn, Math.max(2, Math.floor(ph / 44)));
      ax[u] = { mn, mx, step, side: i === 0 ? 'l' : 'r', idx: i, y: (v: number) => T + ph - ((v - mn) / (mx - mn)) * ph };
    });
    ctx.font = '11px system-ui, sans-serif';
    ctx.textBaseline = 'middle';
    for (const u of units) {
      const A = ax[u];
      const rx = w - this.R + 6 + (A.idx - 1) * AXIS_W;
      ctx.lineWidth = 1;
      for (let v = Math.ceil(A.mn / A.step) * A.step; v <= A.mx + 1e-9; v += A.step) {
        const y = Math.round(A.y(v)) + 0.5;
        if (A.side === 'l') {
          ctx.strokeStyle = grid;
          ctx.beginPath();
          ctx.moveTo(this.L, y);
          ctx.lineTo(w - this.R, y);
          ctx.stroke();
        }
        ctx.fillStyle = muted;
        ctx.textAlign = A.side === 'l' ? 'right' : 'left';
        ctx.fillText(fmtY(v, A.step), A.side === 'l' ? this.L - 6 : rx, y);
      }
      // the unit above the axis, in the colour of the axis's first series
      const first = ser.find((x) => x.s.unit === u);
      ctx.save();
      ctx.fillStyle = first?.col ?? muted;
      ctx.textBaseline = 'top';
      ctx.font = '700 11px system-ui, sans-serif';
      ctx.textAlign = A.side === 'l' ? 'right' : 'left';
      ctx.fillText(u || '–', A.side === 'l' ? this.L - 6 : rx, 2);
      ctx.restore();
    }
    // x ticks: local wall-clock time (or the time since the start, without a clock)
    const days = this.span > 36 * 3600_000;
    const tstep = STEPS.find((s) => pw / (this.span / s) >= (days ? 90 : 80)) ?? STEPS[STEPS.length - 1];
    ctx.textAlign = 'center';
    ctx.textBaseline = 'top';
    const w0 = this.src.wall(t0);
    const off = w0 === null ? -this.src.min() : w0 - t0;
    const tz = w0 === null ? 0 : new Date(w0).getTimezoneOffset() * -60_000;
    for (let tw = Math.ceil((t0 + off + tz) / tstep) * tstep - tz; tw - off <= t1; tw += tstep) {
      const x = Math.round(this.xOf(tw - off)) + 0.5;
      ctx.strokeStyle = grid;
      ctx.beginPath();
      ctx.moveTo(x, T);
      ctx.lineTo(x, T + ph);
      ctx.stroke();
      ctx.fillStyle = muted;
      ctx.fillText(w0 === null ? fmtElapsed(tw, tstep < 60_000) : days ? fmtDayTime(tw) : fmtTime(tw, tstep < 60_000), x, T + ph + 6);
    }
    ctx.strokeStyle = line;
    ctx.strokeRect(this.L + 0.5, T + 0.5, pw - 1, ph - 1);
    // series: per pixel column the min..max as a bar, one line through the columns
    ctx.save();
    ctx.beginPath();
    ctx.rect(this.L, T, pw, ph);
    ctx.clip();
    const k = pw / this.span;
    const xBase = this.L - t0 * k;
    for (const x of ser) {
      const A = ax[x.s.unit];
      const Y = A.y;
      const d = x.data;
      ctx.strokeStyle = x.col;
      ctx.fillStyle = x.col;
      ctx.lineWidth = x.s.dashed ? 1.4 : 1.8;
      ctx.setLineDash(x.s.dashed ? [6, 4] : []);
      ctx.lineJoin = 'round';
      ctx.beginPath();
      const lw = ctx.lineWidth;
      let pen = false;
      let col = -1;
      let cmin = 0;
      let cmax = 0;
      let last = 0;
      let prevT = -Infinity;
      // a gap in time wider than 3 samples (or 3 pixels) breaks the line (live); NaN always does
      const gapMs = this.src.gapMs(this.span / pw) ?? Infinity;
      const pad0 = this.span * 0.02;
      if (this.src.band) {
        // min..max of the buckets as a band under the mean line, one polygon per run of values
        ctx.save();
        ctx.globalAlpha = 0.22;
        const j0 = Math.max(0, d.lower(t0 - pad0) - 1);
        let run: number[] = [];
        const fill = () => {
          if (run.length) {
            ctx.beginPath();
            for (let q = 0; q < run.length; q++) ctx.lineTo(xBase + d.t[run[q]] * k, Y(d.hi[run[q]]));
            for (let q = run.length - 1; q >= 0; q--) ctx.lineTo(xBase + d.t[run[q]] * k, Y(d.lo[run[q]]));
            ctx.closePath();
            ctx.fill();
          }
          run = [];
        };
        for (let j = j0; j < d.n && d.t[j] <= t1 + pad0; j++) {
          if (d.mid[j] !== d.mid[j]) fill();
          else run.push(j);
        }
        fill();
        ctx.restore();
        ctx.beginPath(); // the mean line starts a path of its own
      }
      const flush = () => {
        if (col < 0) return;
        const xx = col + 0.5;
        const yl = Y(last);
        if (!pen) {
          ctx.moveTo(xx, yl);
          // a lone point still shows
          ctx.lineTo(xx + 0.01, yl);
          pen = true;
        } else ctx.lineTo(xx, yl);
        const y0 = Y(cmax);
        const y1 = Y(cmin);
        if (y1 - y0 > 1 && !this.src.band) ctx.fillRect(xx - lw / 2, y0 - lw / 2, lw, y1 - y0 + lw);
      };
      const pad = this.span * 0.02;
      const i0 = Math.max(0, d.lower(t0 - pad) - 1);
      for (let i = i0; i < d.n; i++) {
        const t = d.t[i];
        if (t > t1 + pad) break;
        const v = d.mid[i];
        if (v !== v || t - prevT > gapMs) {
          flush();
          col = -1;
          pen = false;
          if (v !== v) {
            prevT = t;
            continue;
          }
        }
        prevT = t;
        const xx = Math.floor(xBase + t * k);
        const lo = d.lo[i];
        const hi = d.hi[i];
        if (xx !== col) {
          flush();
          col = xx;
          cmin = lo;
          cmax = hi;
        } else {
          if (lo < cmin) cmin = lo;
          if (hi > cmax) cmax = hi;
        }
        last = v;
      }
      flush();
      ctx.stroke();
    }
    ctx.setLineDash([]);
    ctx.restore();
    if (!any) {
      ctx.fillStyle = muted;
      ctx.textAlign = 'center';
      ctx.textBaseline = 'middle';
      ctx.font = '13px system-ui, sans-serif';
      ctx.fillText('No data in this time range yet', this.L + pw / 2, T + ph / 2);
    }
    // markers: a thin dashed line with a small flag at the top
    const marks = this.markers(t0, t1);
    ctx.lineWidth = 1;
    ctx.setLineDash([3, 3]);
    for (const m of marks) {
      const col = C[m.color] ?? cssVar(m.color);
      ctx.strokeStyle = col;
      ctx.fillStyle = col;
      const x = Math.round(this.xOf(m.t)) + 0.5;
      ctx.beginPath();
      ctx.moveTo(x, T);
      ctx.lineTo(x, T + ph);
      ctx.stroke();
      ctx.beginPath();
      ctx.moveTo(x, T);
      ctx.lineTo(x + 7, T + 4);
      ctx.lineTo(x, T + 8);
      ctx.fill();
    }
    ctx.setLineDash([]);
    // readout
    if (this.cursor !== null && this.cursor > t0 && this.cursor < t1) {
      const x = this.xOf(this.cursor);
      ctx.strokeStyle = C['--fg'];
      ctx.globalAlpha = 0.5;
      ctx.beginPath();
      ctx.moveTo(x, T);
      ctx.lineTo(x, T + ph);
      ctx.stroke();
      ctx.globalAlpha = 1;
      const tol = Math.max(600, (this.span / pw) * 6);
      const near = marks.filter((m) => Math.abs(this.xOf(m.t) - x) <= 6);
      const wc = this.src.wall(this.cursor);
      const rows: { text: string; col: string }[] = [{ text: wc === null ? `${fmtElapsed(this.cursor - this.src.min(), true)} from the start` : this.span > 36 * 3600_000 ? `${fmtDayTime(wc)}` : fmtTime(wc), col: muted }];
      for (const m of near) rows.push({ text: `▸ ${m.text}`, col: C[m.color] ?? muted });
      for (const s of ser) {
        const v = s.data.valueAt(this.cursor, tol);
        rows.push({ text: `${s.s.label}: ${Number.isFinite(v) ? v.toFixed(s.s.digits) : '—'} ${s.s.unit}`, col: s.col });
      }
      ctx.font = '12px system-ui, sans-serif';
      const bw = Math.min(w - 20, Math.max(...rows.map((r) => ctx.measureText(r.text).width)) + 20);
      const bh = rows.length * 17 + 10;
      let bx = x + 10;
      if (bx + bw > w - this.R) bx = Math.max(this.L, x - bw - 10);
      ctx.fillStyle = C['--panel'];
      ctx.strokeStyle = line;
      ctx.fillRect(bx, T + 6, bw, bh);
      ctx.strokeRect(bx + 0.5, T + 6.5, bw - 1, bh - 1);
      ctx.textAlign = 'left';
      ctx.textBaseline = 'top';
      rows.forEach((r, i) => {
        ctx.fillStyle = r.col;
        ctx.fillText(r.text, bx + 10, T + 12 + i * 17, bw - 20);
      });
    }
  }
}
