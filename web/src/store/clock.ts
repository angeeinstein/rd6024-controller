/* The device's time base. Samples carry t_ms (milliseconds since the device booted); the chart
   needs "now" in that time base and a wall-clock time for its labels. Both come from the
   heartbeat: t_ms with utc (when the device clock is set) or else the browser's clock. */

interface ClockState {
  devMs: number;
  at: number;
  /** wall-clock ms = device ms + offset */
  offset: number;
  /** the offset is from the device's own UTC (true) or the browser's clock (false) */
  exact: boolean;
  known: boolean;
}

const c: ClockState = { devMs: 0, at: 0, offset: 0, exact: false, known: false };

let now = () => performance.now();
/** Tests replace the monotonic clock. */
export function setNowFn(f: () => number): void {
  now = f;
}

/** Feeds a device time seen now: from the heartbeat (`exact`, it sets the clock) or the newest
    sample (it only moves the clock forward). Returns true when the device clock went back by
    more than 5 s, i.e. the device restarted. */
export function feedClock(tMs: number, utc: string | null = null, heartbeat = true): boolean {
  const local = now();
  const restarted = c.known && tMs < devNow() - 5000;
  if (!c.known || restarted || heartbeat || tMs > devNow()) {
    c.devMs = tMs;
    c.at = local;
    c.known = true;
  }
  if (!heartbeat && !restarted) return false;
  const u = utc ? Date.parse(utc) : NaN;
  if (Number.isFinite(u)) {
    c.offset = u - tMs;
    c.exact = true;
  } else if (!c.exact || restarted) {
    c.offset = Date.now() - tMs;
    c.exact = false;
  }
  return restarted;
}

/** The device time now, estimated. */
export function devNow(): number {
  return c.known ? c.devMs + (now() - c.at) : 0;
}

export function clockKnown(): boolean {
  return c.known;
}

/** Device ms → wall-clock ms (UTC epoch). */
export function toWall(tMs: number): number {
  return tMs + c.offset;
}

/** The wall-clock time is from the device's clock, not the browser's estimate. */
export function wallExact(): boolean {
  return c.exact;
}

export function resetClock(): void {
  c.known = false;
  c.exact = false;
  c.offset = 0;
}
