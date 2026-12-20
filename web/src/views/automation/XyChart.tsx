/* An X–Y chart of the result table (a sweep's curve): the points joined in their order, the row
   that ended the run as a ring, nice axis steps with units, the nearest point's values under the
   pointer. Canvas, redrawn on size, data and theme changes only. */
import { useEffect, useRef, useState } from 'react';
import { useTheme } from '../../store/theme';

export interface XyAxis {
  label: string;
  unit: string;
  digits: number;
  /** CSS variable of the colour */
  color: string;
}

function niceStep(range: number, n: number): number {
  const raw = range / n;
  const p = Math.pow(10, Math.floor(Math.log10(raw)));
  const f = raw / p;
  return (f < 1.5 ? 1 : f < 3 ? 2 : f < 7 ? 5 : 10) * p;
}

/** The axis range: from the data, a little wider, never thinner than `minSpan`. */
export function axisRange(vals: number[], minSpan: number): [number, number] {
  if (!vals.length) return [0, 1];
  let lo = Math.min(...vals);
  let hi = Math.max(...vals);
  if (hi - lo < minSpan) {
    const mid = (hi + lo) / 2;
    lo = mid - minSpan / 2;
    hi = mid + minSpan / 2;
  }
  const pad = (hi - lo) * 0.05;
  // a range that starts near 0 starts at 0 (a curve from the origin)
  lo = lo >= 0 && lo - pad < (hi - lo) * 0.15 ? 0 : lo - pad;
  return [lo, hi + pad];
}

const MIN_SPAN: Record<string, number> = { V: 0.1, A: 0.02, W: 0.1 };
const cssVar = (n: string) => getComputedStyle(document.documentElement).getPropertyValue(n).trim() || '#888';

export function XyChart({ points, x, y, testId }: { points: { x: number; y: number; stop: boolean }[]; x: XyAxis; y: XyAxis; testId?: string }) {
  const ref = useRef<HTMLCanvasElement>(null);
  const theme = useTheme((s) => s.resolved);
  const [size, setSize] = useState({ w: 300, h: 220 });
  const [hover, setHover] = useState<number | null>(null);

  useEffect(() => {
    const el = ref.current?.parentElement;
    if (!el) return;
    const ro = new ResizeObserver(() => setSize({ w: Math.max(200, el.clientWidth), h: Math.max(180, el.clientHeight) }));
    ro.observe(el);
    return () => ro.disconnect();
  }, []);

  const L = 52;
  const R = 14;
  const T = 12;
  const B = 34;
  const [x0, x1] = axisRange(
    points.map((p) => p.x),
    MIN_SPAN[x.unit] ?? 0.1,
  );
  const [y0, y1] = axisRange(
    points.map((p) => p.y),
    MIN_SPAN[y.unit] ?? 0.1,
  );
  const px = (v: number) => L + ((v - x0) / (x1 - x0)) * (size.w - L - R);
  const py = (v: number) => size.h - B - ((v - y0) / (y1 - y0)) * (size.h - T - B);

  useEffect(() => {
    const cv = ref.current;
    if (!cv) return;
    const d = window.devicePixelRatio || 1;
    cv.width = Math.round(size.w * d);
    cv.height = Math.round(size.h * d);
    cv.style.width = `${size.w}px`;
    cv.style.height = `${size.h}px`;
    const g = cv.getContext('2d');
    if (!g) return;
    g.setTransform(d, 0, 0, d, 0, 0);
    g.clearRect(0, 0, size.w, size.h);
    const grid = cssVar('--grid');
    const muted = cssVar('--muted');
    const line = cssVar(y.color);
    g.font = '11px system-ui, sans-serif';
    g.lineWidth = 1;
    // grid and labels
    const xs = niceStep(x1 - x0, Math.max(2, Math.floor((size.w - L - R) / 80)));
    const ys = niceStep(y1 - y0, Math.max(2, Math.floor((size.h - T - B) / 40)));
    const dig = (s: number) => Math.max(0, Math.min(4, -Math.floor(Math.log10(s) + 1e-9)));
    g.fillStyle = muted;
    g.strokeStyle = grid;
    g.textAlign = 'center';
    g.textBaseline = 'top';
    for (let v = Math.ceil(x0 / xs) * xs; v <= x1 + 1e-9; v += xs) {
      const X = Math.round(px(v)) + 0.5;
      g.beginPath();
      g.moveTo(X, T);
      g.lineTo(X, size.h - B);
      g.stroke();
      g.fillText(v.toFixed(dig(xs)), X, size.h - B + 4);
    }
    g.textAlign = 'right';
    g.textBaseline = 'middle';
    for (let v = Math.ceil(y0 / ys) * ys; v <= y1 + 1e-9; v += ys) {
      const Y = Math.round(py(v)) + 0.5;
      g.beginPath();
      g.moveTo(L, Y);
      g.lineTo(size.w - R, Y);
      g.stroke();
      g.fillText(v.toFixed(dig(ys)), L - 6, Y);
    }
    g.textAlign = 'center';
    g.textBaseline = 'bottom';
    g.fillStyle = cssVar(x.color);
    g.fillText(`${x.label} (${x.unit})`, L + (size.w - L - R) / 2, size.h - 2);
    g.save();
    g.translate(12, T + (size.h - T - B) / 2);
    g.rotate(-Math.PI / 2);
    g.textBaseline = 'middle';
    g.fillStyle = line;
    g.fillText(`${y.label} (${y.unit})`, 0, 0);
    g.restore();
    // the curve
    g.strokeStyle = line;
    g.fillStyle = line;
    g.lineWidth = 1.8;
    g.beginPath();
    points.forEach((p, k) => (k ? g.lineTo(px(p.x), py(p.y)) : g.moveTo(px(p.x), py(p.y))));
    g.stroke();
    for (const [k, p] of points.entries()) {
      g.beginPath();
      if (p.stop) {
        g.lineWidth = 2;
        g.strokeStyle = cssVar('--warn');
        g.arc(px(p.x), py(p.y), 6, 0, Math.PI * 2);
        g.stroke();
        g.strokeStyle = line;
      } else {
        g.arc(px(p.x), py(p.y), k === hover ? 5 : 3, 0, Math.PI * 2);
        g.fill();
      }
    }
    // the size, the data, the axes and the theme decide the picture
  }, [points, size, hover, theme, x0, x1, y0, y1, x.color, x.label, x.unit, y.color, y.label, y.unit]);

  const pick = (cx: number, cy: number) => {
    let best = -1;
    let bd = Infinity;
    points.forEach((p, k) => {
      const d = Math.hypot(px(p.x) - cx, py(p.y) - cy);
      if (d < bd) {
        bd = d;
        best = k;
      }
    });
    setHover(best >= 0 && bd < 40 ? best : null);
  };
  const h = hover !== null ? points[hover] : null;
  return (
    <div className="xy" data-testid={testId}>
      <div className="xy-plot">
        <canvas
          ref={ref}
          role="img"
          aria-label={`Chart: ${y.label} over ${x.label}, ${points.length} points.`}
          onPointerMove={(e) => {
            const r = e.currentTarget.getBoundingClientRect();
            pick(e.clientX - r.left, e.clientY - r.top);
          }}
          onPointerLeave={() => setHover(null)}
        />
      </div>
      <div className="muted small xy-read" aria-live="polite">
        {h ? `${h.x.toFixed(x.digits)} ${x.unit} · ${h.y.toFixed(y.digits)} ${y.unit}${h.stop ? ' (the reading that ended the run)' : ''}` : points.length ? 'Point at the chart to read a value.' : 'No points yet.'}
      </div>
    </div>
  );
}
