/* The controller's time zone. Only the supply's own clock needs it on the device; the firmware has no
   zone database, so the browser turns its zone into a rule the firmware can follow by itself, change
   to daylight saving time included: a POSIX TZ string (src/core/tz_rule.h). */

const HOUR = 3600_000;
const DAY = 24 * HOUR;

/** This browser's zone, e.g. "Europe/Vienna"; null when it does not say. */
export function browserZone(): string | null {
  try {
    return Intl.DateTimeFormat().resolvedOptions().timeZone || null;
  } catch {
    return null;
  }
}

/** Every zone the browser knows, `also` included. */
export function allZones(also: (string | null)[] = []): string[] {
  let list: string[] = [];
  try {
    list = Intl.supportedValuesOf('timeZone');
  } catch {
    /* an old browser: only the zones given */
  }
  return [...new Set([...also.filter((z): z is string => !!z), ...list, 'UTC'])].sort();
}

/** The last zone's formatter: making one takes far longer than using it. */
let format: { zone: string; f: Intl.DateTimeFormat } | null = null;

/** Milliseconds east of UTC in this zone at this time. */
export function zoneOffset(zone: string, t: number): number {
  if (format?.zone !== zone) {
    format = { zone, f: new Intl.DateTimeFormat('en-US', { timeZone: zone, hourCycle: 'h23', year: 'numeric', month: 'numeric', day: 'numeric', hour: 'numeric', minute: 'numeric', second: 'numeric' }) };
  }
  const p = format.f.formatToParts(t);
  const n = (type: string) => Number(p.find((x) => x.type === type)?.value);
  return Date.UTC(n('year'), n('month') - 1, n('day'), n('hour'), n('minute'), n('second')) - Math.floor(t / 1000) * 1000;
}

interface Change {
  /** the wall time before the change, as if it were UTC */
  wall: number;
  before: number;
  after: number;
}

function changesOf(zone: string, year: number): Change[] {
  const out: Change[] = [];
  const end = Date.UTC(year + 1, 0, 1);
  let t = Date.UTC(year, 0, 1);
  let off = zoneOffset(zone, t);
  while (t < end) {
    const next = Math.min(end, t + 7 * DAY);
    const o = zoneOffset(zone, next);
    if (o !== off) {
      let lo = t;
      let hi = next;
      while (hi - lo > 1000) {
        const mid = Math.floor((lo + hi) / 2000) * 1000;
        if (zoneOffset(zone, mid) === off) lo = mid;
        else hi = mid;
      }
      out.push({ wall: hi + off, before: off, after: o });
      off = o;
    }
    t = next;
  }
  return out;
}

const hms = (ms: number) => {
  const s = Math.abs(Math.round(ms / 1000));
  const [h, m, r] = [Math.floor(s / 3600), Math.floor(s / 60) % 60, s % 60];
  return `${ms < 0 ? '-' : ''}${h}${m || r ? `:${String(m).padStart(2, '0')}` : ''}${r ? `:${String(r).padStart(2, '0')}` : ''}`;
};

/** "M3.5.0/2" for changes that follow one rule every year; null when they do not. Some rules name
    another day than the one they fall on ("the Friday before the last Sunday"), so the day before and
    after are tried with a time beyond 24 h or below 0. */
function ruleOf(changes: Change[]): string | null {
  for (const shift of [0, 1, 2, 3, -1]) {
    const days = changes.map((c) => {
      const day = new Date(Math.floor(c.wall / DAY) * DAY - shift * DAY);
      const last = new Date(day.getTime() + 7 * DAY).getUTCMonth() !== day.getUTCMonth();
      const nth = Math.ceil(day.getUTCDate() / 7);
      return { month: day.getUTCMonth() + 1, wd: day.getUTCDay(), time: c.wall - day.getTime(), weeks: last ? [nth, 5] : [nth] };
    });
    const d = days[0];
    if (!days.every((x) => x.month === d.month && x.wd === d.wd && x.time === d.time)) continue;
    // (the fifth week is the last one, so 5 alone also fits a day that is always the last)
    const week = [1, 2, 3, 4, 5].find((w) => days.every((x) => x.weeks.includes(w)));
    if (week) return `M${d.month}.${week}.${d.wd}${d.time === 2 * HOUR ? '' : `/${hms(d.time)}`}`;
  }
  return null;
}

export interface ZoneRule {
  /** the rule for the controller */
  tz: string;
  /** false: the zone's changes follow no yearly rule (Morocco's Ramadan); the rule is today's offset */
  exact: boolean;
}

/** The zone as a rule, taken from this year and the six after it. */
export function zoneRule(zone: string, now = Date.now()): ZoneRule {
  const year = new Date(now).getUTCFullYear();
  const years = [0, 1, 2, 3, 4, 5, 6].map((k) => changesOf(zone, year + k));
  const fixed = (exact: boolean): ZoneRule => ({ tz: `STD${hms(-zoneOffset(zone, now))}`, exact });
  if (years.every((y) => y.length === 0)) return fixed(true);
  if (years.every((y) => y.length === 2)) {
    const at = (up: boolean) => years.map((y) => y.filter((c) => c.after > c.before === up)).flat();
    const [start, end] = [at(true), at(false)];
    const same = (l: Change[]) => l.length === years.length && l.every((c) => c.before === l[0].before && c.after === l[0].after);
    if (same(start) && same(end)) {
      const [a, b] = [ruleOf(start), ruleOf(end)];
      const [std, dst] = [end[0].after, start[0].after];
      if (a && b) return { tz: `STD${hms(-std)}DST${dst - std === HOUR ? '' : hms(-dst)},${a},${b}`, exact: true };
    }
  }
  return fixed(false);
}
