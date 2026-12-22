/* A recording in the chart: zoom and pan in the existing TimeChart; the buckets for the visible
   range are fetched again after each zoom or pan (GET /data?from_s&to_s&max_points), so a 3-day
   recording opens as fast as a short one. Parts are drawn with their restart gaps, gaps and
   missing values as gaps (never 0), markers as lines with their text on hover. A running
   recording grows while it is shown. */
import { useEffect, useRef, useState, type CSSProperties } from 'react';
import { api, ApiError, errorMessage } from '../../api/client';
import type { RecMarker, Recording } from '../../api/types';
import { TimeChart, type ChartSource, type SeriesView } from '../../chart/TimeChart';
import { fmtLocal } from '../../lib/format';
import { Icon } from '../../lib/icons';
import { channelInfo, dataToPoints, END_TEXT, fmtLength, lengthOf, sizeOf, gapText, SOURCE_TEXT, stepText } from '../../lib/recording';
import { StaticStore } from '../../store/series';
import { usePalette } from '../../store/theme';
import { Card, Row } from '../../ui/Card';

const LEVEL_COLOR = { info: '--accent', warning: '--warn', alarm: '--bad' } as const;
/** A busy controller (503) is asked once more after this pause. */
export const RETRY_MS = 800;
/** A running recording is fetched again this often. */
export const REFRESH_MS = 5000;

/** A recording as a chart source: ms on the recording's time line from its start. */
export class RecSource implements ChartSource {
  readonly store = new StaticStore();
  readonly live = false;
  readonly band = true;
  readonly maxSpan: number;
  /** down to 2 s: an "every reading" recording has 5 points a second */
  readonly minSpan = 2000;
  markers: RecMarker[] = [];
  /** the end of the time line (ms), from the last answer covering it */
  endMs: number;
  constructor(
    readonly rec: Recording,
    private onError: (e: string | null) => void,
  ) {
    this.endMs = Math.max(10_000, (rec.duration_s ?? 0) * 1000);
    this.maxSpan = Math.max(60_000, this.endMs * 1.2, 366 * 86400_000);
  }
  get version(): number {
    return this.store.version;
  }
  get(k: string) {
    return this.store.get(k);
  }
  now(): number {
    return this.endMs;
  }
  min(): number {
    return 0;
  }
  wall(t: number): number | null {
    return this.rec.started_utc ? Date.parse(this.rec.started_utc) + t : null;
  }
  gapMs(): null {
    return null;
  }
  /** The request in flight: a newer one aborts it (the view moved on). */
  private ctl: AbortController | null = null;
  /** The buckets of [t0, t1] (ms), about `px` points; null: all of it. One request at a time: a
      new one aborts the superseded one. A 503 ("another download is running") is tried once
      more after a short pause. */
  async load(t0: number | null, t1: number | null, px: number, retry = true): Promise<boolean> {
    this.ctl?.abort();
    const ctl = new AbortController();
    this.ctl = ctl;
    const chans = this.rec.channels.map((c) => c.name);
    try {
      const d = await api.recordingData(this.rec.id, t0 === null ? null : Math.max(0, t0 / 1000), t1 === null ? null : t1 / 1000, Math.min(4000, Math.max(200, px)), chans, ctl.signal);
      if (ctl.signal.aborted) return false;
      const pts = dataToPoints(d, chans);
      for (const c of chans) this.store.set(c, pts[c]);
      this.markers = d.markers;
      if (t0 === null && t1 === null) {
        // the whole time line: the last part's end
        const ends = d.parts.map((p) => (p.t0_s + (p.t ? (p.t[p.t.length - 1] ?? 0) : p.count * (p.dt_s ?? 0))) * 1000);
        if (ends.length) this.endMs = Math.max(1000, ...ends);
      }
      this.onError(null);
      return true;
    } catch (e) {
      if (ctl.signal.aborted) return false;
      if (retry && e instanceof ApiError && e.status === 503) {
        await new Promise((r) => setTimeout(r, RETRY_MS));
        if (this.ctl !== ctl) return false;
        return this.load(t0, t1, px, false);
      }
      this.onError(errorMessage(e));
      return false;
    } finally {
      if (this.ctl === ctl) this.ctl = null;
    }
  }

  /** The view is gone: nothing more to fetch. */
  cancel(): void {
    this.ctl?.abort();
    this.ctl = null;
  }
}

export function RecordingView({ r, onRename, onDelete, onExport }: { r: Recording; onRename: () => void; onDelete: () => void; onExport: (range: { from_s: number; to_s: number } | null) => void }) {
  const ref = useRef<HTMLCanvasElement>(null);
  const chart = useRef<TimeChart | null>(null);
  const src = useRef<RecSource | null>(null);
  const [error, setError] = useState<string | null>(null);
  const [on, setOn] = useState(() => r.channels.slice(0, 2).map((c) => c.name));
  const [marks, setMarks] = useState<RecMarker[]>([]);
  const [zoomed, setZoomed] = useState(false);
  const palette = usePalette();
  const series = (keys: string[]): SeriesView[] =>
    r.channels
      .filter((c) => keys.includes(c.name))
      .map((c) => {
        const i = channelInfo(c.name);
        return { key: c.name, label: c.label || i.label, unit: c.unit, digits: Math.min(3, i.digits), color: i.color };
      });

  useEffect(() => {
    const cv = ref.current!;
    const s = new RecSource(r, setError);
    src.current = s;
    let first = true;
    const c = new TimeChart(cv, {
      series: series(on),
      source: s,
      onView: (x) => setZoomed(x.span < s.now() * 0.98 || x.end() < s.now() * 0.98),
      markers: (t0, t1) => s.markers.filter((m) => m.t_s * 1000 >= t0 && m.t_s * 1000 <= t1).map((m) => ({ t: m.t_s * 1000, text: m.text, color: m.kind === 'note' ? '--accent' : LEVEL_COLOR[m.level] })),
      needData: (t0, t1, px) => {
        if (first) return;
        void s.load(t0, t1, px * 1.5);
      },
    });
    chart.current = c;
    void s.load(null, null, Math.max(300, cv.clientWidth) * 1.5).then((ok) => {
      first = false;
      if (ok) {
        setMarks(s.markers);
        c.goLive(); // all of it
      }
    });
    return () => {
      s.cancel();
      c.destroy();
    };
    // made once per recording (the view is keyed on its id)
  }, []);

  useEffect(() => {
    chart.current?.setSeries(series(on));
  }, [on]);
  useEffect(() => {
    const id = requestAnimationFrame(() => chart.current?.readColors());
    return () => cancelAnimationFrame(id);
  }, [palette]);

  // a running recording grows: what is shown is fetched again, the whole time line only while
  // all of it is shown (a zoomed view keeps its detail), once more after it stopped
  const running = r.state === 'recording';
  const wasRunning = useRef(running);
  const refresh = () => {
    const s = src.current;
    const c = chart.current;
    if (!s || !c) return;
    const px = Math.max(300, ref.current?.clientWidth ?? 600) * 1.5;
    // both against the extent before this refresh grows it: a view at the end follows the new data
    const all = c.start() <= 1000 && c.end() >= s.now() - 1500;
    const atEnd = c.end() >= s.now() - 1500;
    s.endMs = Math.max(s.endMs, (r.duration_s ?? 0) * 1000);
    if (all) {
      void s.load(null, null, px).then((ok) => {
        if (!ok) return;
        setMarks(s.markers);
        c.goLive();
      });
    } else {
      void s.load(c.start(), c.end(), px).then((ok) => {
        if (!ok) return;
        setMarks(s.markers);
        c.extentChanged(atEnd);
      });
    }
  };
  const refreshRef = useRef(refresh);
  refreshRef.current = refresh;
  useEffect(() => {
    if (!running) {
      // it stopped while shown: one last load for its end
      if (wasRunning.current) refreshRef.current();
      wasRunning.current = false;
      return;
    }
    wasRunning.current = true;
    const id = setInterval(() => refreshRef.current(), REFRESH_MS);
    return () => clearInterval(id);
  }, [running]);

  const toggle = (k: string) => setOn((cur) => (cur.includes(k) ? (cur.length > 1 ? cur.filter((x) => x !== k) : cur) : [...cur, k]));
  const range = (): { from_s: number; to_s: number } | null => {
    const c = chart.current;
    if (!c || !zoomed) return null;
    return { from_s: Math.max(0, Math.floor(c.start()) / 1000), to_s: Math.ceil(c.end()) / 1000 };
  };
  return (
    <Card
      title={r.name}
      sub={`${SOURCE_TEXT[r.source]}${r.source_name ? `: ${r.source_name}` : ''}`}
      help="files"
      testId="rec-view"
      className="rec-view"
      actions={
        <>
          <button className="btn sm" onClick={() => onExport(range())} data-testid="rec-view-csv">
            <Icon name="download" /> CSV
          </button>
          <button className="iconbtn" aria-label="Rename" onClick={onRename}>
            <Icon name="edit" />
          </button>
          <button className="iconbtn del" aria-label="Delete" title="Delete" onClick={onDelete} disabled={running}>
            <Icon name="trash" />
          </button>
        </>
      }
    >
      <div className="chart-tools">
        <div className="chips" role="group" aria-label="Channels shown">
          {series(r.channels.map((c) => c.name)).map((s) => (
            <button key={s.key} className={`chip${on.includes(s.key) ? ' on' : ''}`} style={{ '--q': `var(${s.color})` } as CSSProperties} aria-pressed={on.includes(s.key)} onClick={() => toggle(s.key)} data-testid={`rec-chip-${s.key}`}>
              <i />
              {s.label}
            </button>
          ))}
        </div>
        <div className="btnrow tight">
          <button className="btn sm" onClick={() => chart.current?.zoom(1 / 2)} aria-label="Zoom in" data-testid="rec-zoom-in">
            +
          </button>
          <button className="btn sm" onClick={() => chart.current?.zoom(2)} aria-label="Zoom out" data-testid="rec-zoom-out">
            −
          </button>
          <button className="btn sm" onClick={() => chart.current?.goLive()} disabled={!zoomed} data-testid="rec-zoom-all">
            All
          </button>
        </div>
      </div>
      {error ? <p className="note bad">{error}</p> : null}
      <div className="plot" data-testid="rec-plot">
        <canvas ref={ref} role="img" aria-label={`Chart of the recording “${r.name}”. Drag sideways to move, pinch or scroll to zoom, double-tap to see all of it.`} />
      </div>
      <div className="chart-hint muted small">Drag to move · pinch, scroll or + and − to zoom · double-tap for all · gaps are empty, never 0 · dashed lines are markers (point at one for its text)</div>
      <div className="kv-grid">
        <Row k="Started">{r.started_utc ? fmtLocal(Date.parse(r.started_utc), false) : 'clock not set'}</Row>
        <Row k="Length">{lengthOf(r.duration_s)}{(r.parts ?? 0) > 1 ? ` in ${r.parts} parts (the controller restarted)` : ''}</Row>
        <Row k="Time step">{stepText(r.step_s)}</Row>
        <Row k="Size">{sizeOf(r.bytes)}</Row>
        <Row k="Gaps">
          <span data-testid="rec-view-gaps">{gapText(r)}</span>
        </Row>
        <Row k="Channels">{r.channels.map((c) => c.label).join(', ')}</Row>
        {r.bad_records || r.dropped_readings ? (
          <Row k="Not recorded">
            <span className="warn-text">
              {r.bad_records ? `${r.bad_records} damaged records (shown as gaps)` : ''}
              {r.bad_records && r.dropped_readings ? ' · ' : ''}
              {r.dropped_readings ? `${r.dropped_readings} readings dropped (the recorder was behind)` : ''}
            </span>
          </Row>
        ) : null}
        <EndLine r={r} />
      </div>
      {marks.length ? (
        <details className="rec-marks" data-testid="rec-markers">
          <summary>
            {marks.length} {marks.length === 1 ? 'marker' : 'markers'}
          </summary>
          <ul>
            {marks.map((m, k) => (
              <li key={k}>
                <span className="muted num">{fmtLength(m.t_s)}</span> <span className={`mini ${m.kind === 'note' ? 'live' : m.level === 'alarm' ? 'bad' : m.level === 'warning' ? 'warn' : ''}`}>{m.kind === 'note' ? 'note' : m.level}</span> {m.text}
              </li>
            ))}
          </ul>
        </details>
      ) : null}
    </Card>
  );
}

function EndLine({ r }: { r: Recording }) {
  if (r.state === 'recording') return null;
  return (
    <Row k="End">
      {r.end ? (END_TEXT[r.end] ?? r.end) : '—'}
      {r.text && r.end !== 'stopped' ? <span className="muted block small">{r.text}</span> : null}
    </Row>
  );
}
