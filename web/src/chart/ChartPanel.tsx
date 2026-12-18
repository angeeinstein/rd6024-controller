/* The live chart card: which quantities are shown, the time span, back to live, export as CSV
   or PNG, and full screen. */
import { useEffect, useRef, useState, type CSSProperties } from 'react';
import { api, errorMessage } from '../api/client';
import { fmtLocal } from '../lib/format';
import { Icon } from '../lib/icons';
import { useApp } from '../store/app';
import { toWall } from '../store/clock';
import { seriesStore } from '../store/series';
import { useTheme } from '../store/theme';
import { toast } from '../ui/overlay-store';
import { TimeChart, type Marker, type SeriesView } from './TimeChart';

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

export function ChartPanel({ title = 'Live chart' }: { title?: string }) {
  const ref = useRef<HTMLCanvasElement>(null);
  const chart = useRef<TimeChart | null>(null);
  const [on, setOn] = useState(() => CHART_SERIES.filter((s) => s.on).map((s) => s.key));
  const [span, setSpan] = useState(300_000);
  const [live, setLive] = useState(true);
  const [full, setFull] = useState(false);
  const [menu, setMenu] = useState(false);
  const theme = useTheme((s) => s.resolved);

  useEffect(() => {
    const cv = ref.current!;
    const c = new TimeChart(cv, {
      series: CHART_SERIES.filter((s) => on.includes(s.key)),
      span,
      onView: (x) => {
        setLive(x.live);
        setSpan(x.span);
      },
      markers: (t0, t1): Marker[] =>
        useApp
          .getState()
          // warnings and alarms only: info events (output on, CC) would crowd the chart
          .events.filter((e) => e.level !== 'info' && e.t_ms >= t0 && e.t_ms <= t1)
          .map((e) => ({ t: e.t_ms, text: e.text, color: LEVEL_COLOR[e.level] ?? '--accent' })),
      needData: (t0, _t1, px) => loadOlder(t0, px, CHART_SERIES.map((s) => s.key)),
    });
    chart.current = c;
    return () => c.destroy();
    // the chart is made once; series and span changes go through its methods
  }, []);

  useEffect(() => {
    chart.current?.setSeries(CHART_SERIES.filter((s) => on.includes(s.key)));
  }, [on]);

  useEffect(() => {
    // colours come from CSS variables: read them again after the theme changed
    const id = requestAnimationFrame(() => chart.current?.readColors());
    return () => cancelAnimationFrame(id);
  }, [theme]);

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
    const shown = CHART_SERIES.filter((s) => on.includes(s.key));
    const times = new Set<number>();
    for (const s of shown) {
      const d = seriesStore.get(s.key);
      for (let i = d.lower(t0); i < d.n && d.t[i] <= t1; i++) times.add(d.t[i]);
    }
    const ts = [...times].sort((a, b) => a - b);
    if (!ts.length) {
      toast('There is no data in the visible time range to export.', 'warn');
      return;
    }
    const head = ['time_utc', 't_ms', ...shown.map((s) => `${s.key} [${s.unit}]`)];
    const lines = [head.join(',')];
    for (const t of ts) {
      const row = [new Date(toWall(t)).toISOString(), String(Math.round(t))];
      for (const s of shown) {
        const v = seriesStore.get(s.key).valueAt(t, 1);
        row.push(Number.isFinite(v) ? v.toFixed(s.digits + 1) : '');
      }
      lines.push(row.join(','));
    }
    download(new Blob([lines.join('\r\n') + '\r\n'], { type: 'text/csv' }), `rd6024_${fileStamp(toWall(t0))}.csv`);
  };

  const exportPng = () => {
    setMenu(false);
    const c = chart.current;
    if (!c) return;
    c.toBlob().then(
      (b) => (b ? download(b, `rd6024_${fileStamp(toWall(c.start()))}.png`) : toast('The picture could not be made.', 'err')),
      (e: unknown) => toast(errorMessage(e), 'err'),
    );
  };

  return (
    <section className={`card chartcard${full ? ' fullscreen' : ''}`} data-testid="chart">
      <h2>
        {title}
        <span className="sp" />
        {!live ? (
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
      <div className="chart-tools">
        <div className="chips" role="group" aria-label="Quantities shown">
          {CHART_SERIES.map((s) => (
            <button key={s.key} className={`chip${on.includes(s.key) ? ' on' : ''}`} style={{ '--q': `var(${s.color})` } as CSSProperties} aria-pressed={on.includes(s.key)} onClick={() => toggle(s.key)}>
              <i className={s.dashed ? 'dashed' : ''} />
              {s.label}
            </button>
          ))}
        </div>
        <div className="seg" role="group" aria-label="Time span">
          {SPANS.map(([l, ms]) => (
            <button key={ms} className={Math.abs(span - ms) < 1000 ? 'on' : ''} onClick={() => chart.current?.setSpan(ms)}>
              {l}
            </button>
          ))}
        </div>
      </div>
      <div className="plot">
        <canvas ref={ref} aria-label="Chart of the output over time. Drag sideways to move in time, pinch or scroll to zoom, double-tap to go back to live." role="img" />
      </div>
      <div className="chart-hint muted small">Drag to look back · pinch or scroll to zoom · double-tap for live</div>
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
