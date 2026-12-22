/* The live chart card: which quantities are shown, the time span, back to live, export as CSV
   or PNG, and full screen. With `longRanges` (the Control screen) also "2 days" and "30 days"
   from the long history (GET /api/history/long): the mean line with the min/max band, missing
   minutes as gaps. */
import { useEffect, useRef, useState, type CSSProperties } from 'react';
import { api, errorMessage } from '../api/client';
import { fmtLocal } from '../lib/format';
import { Icon } from '../lib/icons';
import { longToPoints } from '../lib/longhistory';
import { useApp } from '../store/app';
import { devNow, toWall } from '../store/clock';
import { seriesStore, StaticStore } from '../store/series';
import { usePalette } from '../store/theme';
import { toast } from '../ui/overlay-store';
import { liveSource, TimeChart, type ChartSource, type Marker, type SeriesView } from './TimeChart';

/** The channels the long history keeps (recording.md "Long history"). */
export const LONG_CHANNELS = ['out1.v', 'out1.i', 'out1.p', 'out1.on', 'temp.int', 'temp.ext'];

export type ChartRange = 'live' | '2d' | '30d';
const RANGE_DAYS: Record<Exclude<ChartRange, 'live'>, number> = { '2d': 2, '30d': 30 };

/** The long history as a chart source: Unix ms, loaded for the visible range. */
export class LongSource implements ChartSource {
  readonly store = new StaticStore();
  readonly live = false;
  readonly band = true;
  readonly maxSpan: number;
  /** at least 2 buckets: 2 min (fine tier), 20 min (coarse) */
  readonly minSpan: number;
  private seq = 0;
  constructor(
    readonly days: number,
    private onStatus: (s: { error: string | null; tier: 'fine' | 'coarse' | null; dt_s: number | null }) => void = () => undefined,
  ) {
    this.maxSpan = days * 86400_000;
    this.minSpan = (days <= 2 ? 2 * 60 : 2 * 600) * 1000;
  }
  get version(): number {
    return this.store.version;
  }
  get(k: string) {
    return this.store.get(k);
  }
  now(): number {
    // the controller's clock (its wall time now)
    return toWall(devNow());
  }
  min(): number {
    return this.now() - this.maxSpan;
  }
  wall(t: number): number {
    return t;
  }
  gapMs(): null {
    return null;
  }
  /** The buckets for [t0, t1] (Unix ms), about `px` of them. */
  async load(t0: number, t1: number, px: number): Promise<void> {
    const id = ++this.seq;
    // a minute inside the range, so that the clocks' small difference never asks the 2-day range
    // from the coarse tier
    const a = Math.max(this.min() + 60_000, t0);
    const b = Math.min(this.now(), t1);
    // a view panned past the edges asks only what is there, never a range that ends before it starts
    if (!(b > a)) return;
    try {
      const h = await api.historyLong(new Date(a).toISOString(), new Date(b).toISOString(), Math.min(2000, Math.max(100, px)));
      if (id !== this.seq) return;
      const pts = longToPoints(h);
      for (const c of LONG_CHANNELS) this.store.set(c, pts[c] ?? { t: [], lo: [], hi: [], mid: [] });
      this.onStatus({ error: null, tier: h.tier, dt_s: h.dt_s });
    } catch (e) {
      if (id === this.seq) this.onStatus({ error: errorMessage(e), tier: null, dt_s: null });
    }
  }
}

export const CHART_SERIES: (SeriesView & { on: boolean })[] = [
  { key: 'out1.v', label: 'Voltage', unit: 'V', digits: 2, color: '--c-v', on: true },
  { key: 'out1.i', label: 'Current', unit: 'A', digits: 2, color: '--c-i', on: true },
  { key: 'out1.p', label: 'Power', unit: 'W', digits: 1, color: '--c-p', on: false },
  { key: 'out1.v_set', label: 'V set', unit: 'V', digits: 2, color: '--c-v', dashed: true, on: false },
  { key: 'out1.i_set', label: 'I set', unit: 'A', digits: 2, color: '--c-i', dashed: true, on: false },
  { key: 'in.v', label: 'V in', unit: 'V', digits: 2, color: '--c-vin', on: false },
  { key: 'temp.int', label: 'Temp.', unit: '°C', digits: 1, color: '--c-t', on: false },
];

const SPANS: [string, number][] = [
  ['1 min', 60_000],
  ['5 min', 300_000],
  ['15 min', 900_000],
  ['30 min', 1_800_000],
  ['2 h', 7_200_000],
];

const LEVEL_COLOR = { info: '--accent', warning: '--warn', alarm: '--bad' } as const;

/** Older history for a view that starts before the loaded data; one request at a time. */
let loadedSince = Infinity;
let loading = false;
function loadOlder(t0: number, pixels: number, keys: string[]): void {
  t0 = Math.max(0, t0);
  const first = seriesStore.first();
  if (loading || first === null || t0 >= first - 2000 || t0 >= loadedSince - 2000) return;
  loading = true;
  api
    .history(t0, keys, Math.max(500, pixels * 2))
    .then((h) => {
      seriesStore.addHistory(h);
      loadedSince = t0;
    })
    .catch(() => undefined)
    .finally(() => {
      loading = false;
    });
}

export function ChartPanel({ title = 'Live chart', longRanges = false }: { title?: string; longRanges?: boolean }) {
  const ref = useRef<HTMLCanvasElement>(null);
  const chart = useRef<TimeChart | null>(null);
  const [on, setOn] = useState(() => CHART_SERIES.filter((s) => s.on).map((s) => s.key));
  const [span, setSpan] = useState(300_000);
  const [live, setLive] = useState(true);
  const [full, setFull] = useState(false);
  const [menu, setMenu] = useState(false);
  const [range, setRange] = useState<ChartRange>('live');
  const [longStatus, setLongStatus] = useState<{ error: string | null; tier: 'fine' | 'coarse' | null; dt_s: number | null }>({ error: null, tier: null, dt_s: null });
  const longError = longStatus.error;
  const palette = usePalette();
  const shown = (keys: string[]) => CHART_SERIES.filter((s) => keys.includes(s.key) && (range === 'live' || LONG_CHANNELS.includes(s.key)));

  useEffect(() => {
    const cv = ref.current!;
    const src: ChartSource = range === 'live' ? liveSource : new LongSource(RANGE_DAYS[range], setLongStatus);
    const long = src instanceof LongSource ? src : null;
    setLongStatus({ error: null, tier: null, dt_s: null });
    // back to Live: it follows the newest data again
    if (!long) setLive(true);
    const c = new TimeChart(cv, {
      series: shown(on),
      span: range === 'live' ? span : undefined,
      source: src,
      onView: (x) => {
        setLive(x.live);
        if (range === 'live') setSpan(x.span);
      },
      markers: (t0, t1): Marker[] =>
        range !== 'live'
          ? []
          : useApp
              .getState()
              // warnings and alarms only: info events (output on, CC) would crowd the chart
              .events.filter((e) => e.level !== 'info' && e.t_ms >= t0 && e.t_ms <= t1)
              .map((e) => ({ t: e.t_ms, text: e.text, color: LEVEL_COLOR[e.level] ?? '--accent' })),
      needData: (t0, t1, px) => (long ? void long.load(t0, t1, px) : loadOlder(t0, px, CHART_SERIES.map((s) => s.key))),
    });
    chart.current = c;
    if (long) void long.load(c.start(), c.end(), Math.max(300, cv.clientWidth));
    return () => c.destroy();
    // the chart is made per range; series and span changes go through its methods
  }, [range]);

  useEffect(() => {
    chart.current?.setSeries(shown(on));
  }, [on, range]);

  useEffect(() => {
    // colours come from CSS variables: read them again after the theme or a colour changed
    const id = requestAnimationFrame(() => chart.current?.readColors());
    return () => cancelAnimationFrame(id);
  }, [palette]);

  // the menu closes on a tap anywhere else
  const menuRef = useRef<HTMLSpanElement>(null);
  useEffect(() => {
    if (!menu) return;
    const close = (e: PointerEvent) => {
      if (!menuRef.current?.contains(e.target as Node)) setMenu(false);
    };
    document.addEventListener('pointerdown', close);
    return () => document.removeEventListener('pointerdown', close);
  }, [menu]);

  useEffect(() => {
    if (!full) return;
    const k = (e: KeyboardEvent) => e.key === 'Escape' && setFull(false);
    document.addEventListener('keydown', k);
    return () => document.removeEventListener('keydown', k);
  }, [full]);

  const toggle = (k: string) => setOn((cur) => (cur.includes(k) ? (cur.length > 1 ? cur.filter((x) => x !== k) : cur) : [...cur, k]));

  const exportCsv = () => {
    setMenu(false);
    const c = chart.current;
    if (!c) return;
    const t0 = c.start();
    const t1 = c.end();
    const shownS = shown(on);
    const times = new Set<number>();
    for (const s of shownS) {
      const d = c.src.get(s.key);
      for (let i = d.lower(t0); i < d.n && d.t[i] <= t1; i++) times.add(d.t[i]);
    }
    const ts = [...times].sort((a, b) => a - b);
    if (!ts.length) {
      toast('There is no data in the visible time range to export.', 'warn');
      return;
    }
    // the live chart's times are the device's ms since boot (t_ms); the long history's are wall
    // times already (UTC only)
    const live = c.src.live;
    const head = ['time_utc', ...(live ? ['t_ms'] : []), ...shownS.map((s) => `${s.key} [${s.unit}]`)];
    const lines = [head.join(',')];
    for (const t of ts) {
      const row = [new Date(c.src.wall(t) ?? toWall(t)).toISOString(), ...(live ? [String(Math.round(t))] : [])];
      for (const s of shownS) {
        const v = c.src.get(s.key).valueAt(t, 1);
        row.push(Number.isFinite(v) ? v.toFixed(s.digits + 1) : '');
      }
      lines.push(row.join(','));
    }
    download(new Blob([lines.join('\r\n') + '\r\n'], { type: 'text/csv' }), `rd6024_${fileStamp(c.src.wall(t0) ?? toWall(t0))}.csv`);
  };

  const exportPng = () => {
    setMenu(false);
    const c = chart.current;
    if (!c) return;
    c.toBlob().then(
      (b) => (b ? download(b, `rd6024_${fileStamp(c.src.wall(c.start()) ?? toWall(c.start()))}.png`) : toast('The picture could not be made.', 'err')),
      (e: unknown) => toast(errorMessage(e), 'err'),
    );
  };

  return (
    <section className={`card chartcard${full ? ' fullscreen' : ''}`} data-testid="chart">
      <h2>
        {range === 'live' ? title : 'Long history'}
        <span className="sp" />
        {range !== 'live' ? (
          <button className="btn sm" onClick={() => chart.current?.goLive()} data-testid="chart-all" title="Show the whole range again">
            Show all
          </button>
        ) : !live ? (
          <button className="btn sm pri" onClick={() => chart.current?.goLive()} data-testid="chart-live">
            <Icon name="live" /> Back to live
          </button>
        ) : (
          <span className="pill live">live</span>
        )}
        <span className="menuwrap" ref={menuRef}>
          <button className="iconbtn" aria-label="Chart options" aria-expanded={menu} onClick={() => setMenu(!menu)}>
            <Icon name="more" />
          </button>
          {menu ? (
            <div className="menu" role="menu">
              <button role="menuitem" onClick={exportCsv}>
                <Icon name="download" /> Export visible range as CSV
              </button>
              <button role="menuitem" onClick={exportPng}>
                <Icon name="download" /> Save as picture (PNG)
              </button>
              <button
                role="menuitem"
                onClick={() => {
                  setMenu(false);
                  setFull(!full);
                }}
              >
                <Icon name="fullscreen" /> {full ? 'Leave full screen' : 'Full screen'}
              </button>
            </div>
          ) : null}
        </span>
      </h2>
      {longRanges ? (
        <div className="seg chart-range" role="group" aria-label="Range" data-testid="chart-range">
          {(
            [
              ['live', 'Live'],
              ['2d', '2 days'],
              ['30d', '30 days'],
            ] as [ChartRange, string][]
          ).map(([r, l]) => (
            <button key={r} className={range === r ? 'on' : ''} aria-pressed={range === r} onClick={() => setRange(r)} data-testid={`chart-range-${r}`}>
              {l}
            </button>
          ))}
        </div>
      ) : null}
      {range !== 'live' ? (
        <p className={`small ${longError ? 'note warn' : 'muted'}`} data-testid="chart-long-note">
          {longError
            ? `The long history cannot be shown: ${longError}`
            : `From the long history${longStatus.tier ? ` (its ${longStatus.tier === 'fine' ? '1-minute' : '10-minute'} tier)` : ''}: ${longStatus.dt_s ? `one point every ${longStatus.dt_s < 120 ? `${longStatus.dt_s} s` : `${Math.round(longStatus.dt_s / 60)} min`}` : '…'}, the mean as the line and the lowest to highest as the band. Times without data are gaps.`}
        </p>
      ) : null}
      <div className="chart-tools">
        <div className="chips" role="group" aria-label="Quantities shown">
          {CHART_SERIES.filter((s) => range === 'live' || LONG_CHANNELS.includes(s.key)).map((s) => (
            <button key={s.key} className={`chip${on.includes(s.key) ? ' on' : ''}`} style={{ '--q': `var(${s.color})` } as CSSProperties} aria-pressed={on.includes(s.key)} onClick={() => toggle(s.key)}>
              <i className={s.dashed ? 'dashed' : ''} />
              {s.label}
            </button>
          ))}
        </div>
        {range === 'live' ? (
          <div className="seg" role="group" aria-label="Time span">
            {SPANS.map(([l, ms]) => (
              <button key={ms} className={Math.abs(span - ms) < 1000 ? 'on' : ''} onClick={() => chart.current?.setSpan(ms)}>
                {l}
              </button>
            ))}
          </div>
        ) : null}
      </div>
      <div className="plot">
        <canvas ref={ref} aria-label="Chart of the output over time. Drag sideways to move in time, pinch or scroll to zoom, double-tap to go back to live." role="img" />
      </div>
      <div className="chart-hint muted small">{range === 'live' ? 'Drag to look back · pinch or scroll to zoom · double-tap for live' : 'Drag to move · pinch or scroll to zoom · double-tap to show all'}</div>
    </section>
  );
}

function fileStamp(ms: number): string {
  return fmtLocal(ms).replace(/[-:]/g, '').replace(' ', '_');
}

export function download(b: Blob, name: string): void {
  const url = URL.createObjectURL(b);
  const a = document.createElement('a');
  a.href = url;
  a.download = name;
  document.body.appendChild(a);
  a.click();
  a.remove();
  setTimeout(() => URL.revokeObjectURL(url), 5000);
}
