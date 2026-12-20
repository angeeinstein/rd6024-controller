/* Number and time formatting. Missing data is shown as a dash, never as 0. */

export const DASH = '—';

export function isNum(v: unknown): v is number {
  return typeof v === 'number' && Number.isFinite(v);
}

/** A number with fixed decimals, or a dash when it is missing. -0.00 is shown as 0.00. */
export function fmt(v: number | null | undefined, digits = 2): string {
  if (!isNum(v)) return DASH;
  const s = v.toFixed(digits);
  return /^-0(\.0*)?$/.test(s) ? s.slice(1) : s;
}

/** Number and unit, e.g. "12.00 V", or a dash. */
export function fmtU(v: number | null | undefined, unit: string, digits = 2): string {
  return isNum(v) ? `${fmt(v, digits)} ${unit}` : DASH;
}

/** Power: two decimals below 100 W, one above (the display has room for 6 characters). */
export function powerDigits(p: number | null | undefined): number {
  return isNum(p) && Math.abs(p) >= 100 ? 1 : 2;
}

/** Wi-Fi signal: 0 to 4 bars from the RSSI in dBm. */
export function rssiBars(rssi: number | null | undefined): number {
  if (!isNum(rssi)) return 0;
  if (rssi >= -55) return 4;
  if (rssi >= -67) return 3;
  if (rssi >= -75) return 2;
  if (rssi >= -85) return 1;
  return 0;
}

/** Duration in plain words: "45 s", "12 min", "3 h 5 min", "2 d 4 h". */
export function fmtDuration(s: number | null | undefined): string {
  if (!isNum(s) || s < 0) return DASH;
  if (s < 60) return `${Math.floor(s)} s`;
  const m = Math.floor(s / 60);
  if (m < 60) return `${m} min`;
  const h = Math.floor(m / 60);
  if (h < 48) return `${h} h ${m % 60} min`;
  return `${Math.floor(h / 24)} d ${h % 24} h`;
}

export function fmtBytes(n: number | null | undefined): string {
  if (!isNum(n)) return DASH;
  if (n < 1024) return `${n} B`;
  if (n < 1024 * 1024) return `${(n / 1024).toFixed(1)} KB`;
  return `${(n / 1024 / 1024).toFixed(2)} MB`;
}

const pad2 = (n: number) => String(n).padStart(2, '0');

/** "10:04:07 UTC" from an ISO time, or a dash while the clock is not set. */
export function fmtUtcClock(utc: string | null | undefined, withSeconds = false): string {
  if (!utc) return DASH;
  const d = new Date(utc);
  if (Number.isNaN(d.getTime())) return DASH;
  return `${pad2(d.getUTCHours())}:${pad2(d.getUTCMinutes())}${withSeconds ? ':' + pad2(d.getUTCSeconds()) : ''} UTC`;
}

/** Local date and time from epoch ms, e.g. "2026-12-18 11:04:07". */
export function fmtLocal(ms: number, seconds = true): string {
  const d = new Date(ms);
  return `${d.getFullYear()}-${pad2(d.getMonth() + 1)}-${pad2(d.getDate())} ${pad2(d.getHours())}:${pad2(d.getMinutes())}${seconds ? ':' + pad2(d.getSeconds()) : ''}`;
}

/** Local time of day from epoch ms: "11:04" or "11:04:07". */
export function fmtTime(ms: number, seconds = true): string {
  const d = new Date(ms);
  return `${pad2(d.getHours())}:${pad2(d.getMinutes())}${seconds ? ':' + pad2(d.getSeconds()) : ''}`;
}

/** Rounds to a step without float noise: roundTo(0.1 + 0.2, 0.01) === 0.3. */
export function roundTo(v: number, step: number): number {
  const d = Math.max(0, Math.round(-Math.log10(step)));
  return Number((Math.round(v / step) * step).toFixed(d));
}

export function clamp(v: number, lo: number, hi: number): number {
  return Math.min(hi, Math.max(lo, v));
}

/** Decimals of a step: 0.01 → 2. */
export function stepDigits(step: number): number {
  const s = String(step);
  return s.includes('e-') ? Number(s.split('e-')[1]) : s.includes('.') ? s.split('.')[1].length : 0;
}

/** The value of a <input type="datetime-local"> (the browser's local time) as UTC ISO 8601. */
export function localInputToUtc(v: string): string | null {
  if (!/^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}/.test(v)) return null;
  const t = new Date(v).getTime();
  return Number.isFinite(t) ? new Date(t).toISOString().replace(/\.\d+Z$/, 'Z') : null;
}

/** Epoch ms as the value of a <input type="datetime-local"> (local time, minutes). */
export function utcToLocalInput(ms: number): string {
  const d = new Date(ms);
  const p = (n: number) => String(n).padStart(2, '0');
  return `${d.getFullYear()}-${p(d.getMonth() + 1)}-${p(d.getDate())}T${p(d.getHours())}:${p(d.getMinutes())}`;
}
