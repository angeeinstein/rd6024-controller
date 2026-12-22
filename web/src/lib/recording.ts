/* Recording, the logic without React: the channels, the time steps, the estimate of a recording's
   length from the space and the record sizes (docs/spec/recording-format.md), lengths and sizes in
   words, the gap badge, the export URL with the windtunnel choices, the DST note, and the chart
   data (recording parts and the long history) as points with gaps (NaN, never 0). */
import type { CsvChoices, RecData, RecDataPart, Recording, RecSpace } from '../api/types';
import type { Points } from './longhistory';

export { longToPoints, type Points } from './longhistory';
import { isNum } from './format';

export interface ChannelInfo {
  name: string;
  label: string;
  unit: string;
  /** the decimals the CSV writes (rec_format.cpp) */
  digits: number;
  color: string;
}

/** The 9 channels a recording can hold (api.md), with the CSV's decimals. */
export const REC_CHANNELS: ChannelInfo[] = [
  { name: 'out1.v', label: 'Voltage', unit: 'V', digits: 3, color: '--c-v' },
  { name: 'out1.i', label: 'Current', unit: 'A', digits: 4, color: '--c-i' },
  { name: 'out1.p', label: 'Power', unit: 'W', digits: 3, color: '--c-p' },
  { name: 'out1.v_set', label: 'V set', unit: 'V', digits: 3, color: '--c-v' },
  { name: 'out1.i_set', label: 'I set', unit: 'A', digits: 4, color: '--c-i' },
  { name: 'out1.on', label: 'Output on', unit: '', digits: 0, color: '--accent' },
  { name: 'in.v', label: 'Input voltage', unit: 'V', digits: 2, color: '--c-vin' },
  { name: 'temp.int', label: 'Internal temp.', unit: '°C', digits: 1, color: '--c-t' },
  { name: 'temp.ext', label: 'Probe temp.', unit: '°C', digits: 1, color: '--c-t' },
];

export const channelInfo = (name: string): ChannelInfo => REC_CHANNELS.find((c) => c.name === name) ?? { name, label: name, unit: '', digits: 2, color: '--accent' };

/** The default of a recording started by hand, and of one started with a charge (recording.md). */
export const DEFAULT_CHANNELS = ['out1.v', 'out1.i', 'out1.p', 'out1.on'];
export const CHARGE_CHANNELS = ['out1.v', 'out1.i', 'out1.p', 'temp.ext'];
export const CHARGE_STEP_S = 10;
export const RUN_STEP_S = 1;

/** The time steps: 0 is every reading (each status read, 8 to 9 a second). */
export const STEPS_S = [0, 1, 2, 5, 10, 30, 60] as const;
export const stepText = (s: number) => (s === 0 ? 'every reading (8 to 9 a second)' : `${s} s`);

export const NAME_MAX = 48;
/** A part file's header (bytes). */
export const HEADER_BYTES = 512;
/** Status reads per second, at most (rec_session.h kNominalReadsPerS). */
export const READS_PER_S = 9;
/** Less than this much room refuses a recording (507). */
export const MIN_ROOM_S = 60;

/** Bytes per record (recording-format.md): every reading 8 + 4n, a time step 4 + 12n. */
export function recordBytes(channels: number, stepS: number): number {
  return stepS === 0 ? 8 + 4 * channels : 4 + 12 * channels;
}

/** Bytes per second of recording: every reading at 9 reads a second, else one record a step. */
export function bytesPerSecond(channels: number, stepS: number): number {
  return stepS === 0 ? recordBytes(channels, 0) * READS_PER_S : recordBytes(channels, stepS) / stepS;
}

/** How long a recording fits into the space for recordings (s): the free bytes, less one part
    header, at this rate. null without a space (an older firmware) or no channel. */
export function estimateSeconds(space: Pick<RecSpace, 'free_for_recordings'> | null | undefined, channels: number, stepS: number): number | null {
  if (!space || !isNum(space.free_for_recordings) || channels < 1) return null;
  return Math.max(0, (space.free_for_recordings - HEADER_BYTES) / bytesPerSecond(channels, stepS));
}

/** A length in words: "45 s", "12 min", "6 h 30 min", "3 d 4 h". With `about`, long ones are
    rounded to 10 min (an estimate is not more exact than that). */
export function fmtLength(s: number | null | undefined, about = false): string {
  if (!isNum(s) || s < 0) return '—';
  if (s < 60) return `${Math.floor(s)} s`;
  const m = about && s >= 3600 ? Math.floor(s / 600) * 10 : Math.floor(s / 60);
  if (m < 60) return `${m} min`;
  const h = Math.floor(m / 60);
  if (h < 48) return `${h} h${m % 60 ? ` ${m % 60} min` : ''}`;
  return `${Math.floor(h / 24)} d${h % 24 ? ` ${h % 24} h` : ''}`;
}

/** "about 6 h 30 min with the free space" */
export function estimateText(s: number | null): string {
  if (s === null) return 'the free space is not known';
  if (s < MIN_ROOM_S) return 'not even 1 minute with the free space: delete old recordings first';
  return `about ${fmtLength(s, true)} with the free space`;
}

/** Bytes in words: "585 KB", "1.2 MB". */
export function fmtSize(b: number | null | undefined): string {
  if (!isNum(b)) return '—';
  if (b < 1024) return `${b} B`;
  if (b < 1024 * 1024) return `${Math.round(b / 1024)} KB`;
  return `${(b / 1024 / 1024).toFixed(1)} MB`;
}

/** A stat the controller has not counted yet (after a boot, until it scanned its recordings). */
export const SCANNING = '…';
/** A length, or "…" while not counted yet (never 0). */
export const lengthOf = (s: number | null) => (s === null ? SCANNING : fmtLength(s));
/** A size, or "…" while not counted yet (never 0). */
export const sizeOf = (b: number | null) => (b === null ? SCANNING : fmtSize(b));

/** "clean", or "3 gaps, 41 s in all"; "…" while not counted yet. */
export function gapText(r: Pick<Recording, 'gaps' | 'gap_s'>): string {
  if (r.gaps === null) return SCANNING;
  if (!r.gaps) return 'clean';
  return `${r.gaps} ${r.gaps === 1 ? 'gap' : 'gaps'}, ${fmtLength(r.gap_s)} in all`;
}

export const SOURCE_TEXT: Record<Recording['source'], string> = { manual: 'by hand', charge: 'charge', run: 'program' };

export const END_TEXT: Record<string, string> = {
  stopped: 'stopped',
  session_ended: 'ended 60 s after its session',
  full: 'stopped: the flash was full',
  max_duration: 'stopped after its set length',
  error: 'stopped: writing to the flash failed',
  parts: 'stopped after 16 restarts',
};

// ------------------------------------------------------------------ export

export const CSV_DEFAULTS: CsvChoices = { delimiter: 'comma', decimal: 'point', time: 'utc', values: 'mean', markers: true, bom: true };

/** The one refusal of the choices (the controller answers 422 for it too), or null. */
export function csvProblem(c: CsvChoices): string | null {
  return c.decimal === 'comma' && c.delimiter === 'comma' ? 'A decimal comma needs another delimiter than the comma: choose semicolon or tab.' : null;
}

/** The browser's offset from UTC in minutes at a time (east positive, as tz_offset_min). */
export const tzOffsetMin = (ms: number) => -new Date(ms).getTimezoneOffset();

/** GET /api/recordings/<id>/csv with the choices; null when they are refused. */
export function csvUrl(id: string, c: CsvChoices, range: { from_s: number | null; to_s: number | null } | null, tzMin: number): string | null {
  if (csvProblem(c)) return null;
  const q = new URLSearchParams({ delimiter: c.delimiter, decimal: c.decimal, time: c.time });
  if (c.time === 'local') q.set('tz_offset_min', String(Math.round(tzMin)));
  q.set('values', c.values);
  q.set('markers', String(c.markers));
  q.set('bom', String(c.bom));
  if (range && isNum(range.from_s)) q.set('from_s', String(range.from_s));
  if (range && isNum(range.to_s)) q.set('to_s', String(range.to_s));
  return `/api/recordings/${encodeURIComponent(id)}/csv?${q.toString()}`;
}

/** The DST note: the browser's offset changes between the start and the end of the recording, so
    one offset for the whole file is off by an hour after the change. null when it does not. */
export function dstNote(startUtc: string | null, durationS: number): string | null {
  if (!startUtc) return null;
  const a = Date.parse(startUtc);
  if (!Number.isFinite(a)) return null;
  const o0 = tzOffsetMin(a);
  const o1 = tzOffsetMin(a + durationS * 1000);
  if (o0 === o1) return null;
  return `Daylight saving time changed during this recording: the file uses one offset (UTC${o0 >= 0 ? '+' : '−'}${Math.abs(o0) / 60} h, the one at the start), so the local times after the change are off by an hour. Choose UTC for times that are right throughout.`;
}

const STORE_KEY = 'rd6024.csvChoices';
/** The last choices of the export dialog. */
export function loadChoices(): CsvChoices {
  try {
    const s = typeof localStorage === 'undefined' ? null : localStorage.getItem(STORE_KEY);
    if (!s) return { ...CSV_DEFAULTS };
    const v = JSON.parse(s) as Partial<CsvChoices>;
    const pick = <K extends keyof CsvChoices>(k: K, ok: readonly CsvChoices[K][]) => (ok.includes(v[k] as CsvChoices[K]) ? (v[k] as CsvChoices[K]) : CSV_DEFAULTS[k]);
    const c: CsvChoices = {
      delimiter: pick('delimiter', ['comma', 'semicolon', 'tab']),
      decimal: pick('decimal', ['point', 'comma']),
      time: pick('time', ['utc', 'local', 'seconds']),
      values: pick('values', ['mean', 'all']),
      markers: pick('markers', [true, false]),
      bom: pick('bom', [true, false]),
    };
    // the dialog's rule: a decimal comma never goes with the comma as the delimiter
    if (c.decimal === 'comma' && c.delimiter === 'comma') c.delimiter = 'semicolon';
    return c;
  } catch {
    return { ...CSV_DEFAULTS };
  }
}
export function saveChoices(c: CsvChoices): void {
  try {
    localStorage.setItem(STORE_KEY, JSON.stringify(c));
  } catch {
    /* private mode */
  }
}

// ------------------------------------------------------------------ chart data

const nanOf = (v: number | null | undefined) => (isNum(v) ? v : NaN);

/** Every reading: a longer hole between two readings is a gap (rec_format kReadingsGapMs). */
export const READINGS_GAP_MS = 1000;

/**
 * The parts of a /data answer as points per channel, on the recording's time line in ms. Each
 * point is drawn at the middle of its time step or bucket (an "every reading" point at its
 * time). Between parts, and wherever a value is null, a NaN point breaks the line: a restart gap
 * and a missing value are gaps, never 0.
 */
export function dataToPoints(d: Pick<RecData, 'parts'>, channels: string[]): Record<string, Points> {
  const out: Record<string, Points> = {};
  for (const c of channels) out[c] = { t: [], lo: [], hi: [], mid: [] };
  const parts = [...d.parts].sort((a, b) => a.t0_s - b.t0_s);
  parts.forEach((p, k) => {
    const times = partTimes(p);
    for (const c of channels) {
      const o = out[c];
      const ch = p.ch[c];
      if (k > 0 && o.t.length) {
        // a break between parts (the restart gap)
        const tb = times.length ? times[0] - 1 : p.t0_s * 1000;
        o.t.push(Math.max(o.t[o.t.length - 1] + 0.5, tb));
        o.lo.push(NaN);
        o.hi.push(NaN);
        o.mid.push(NaN);
      }
      const readings = !p.bucketed && !!p.t;
      for (let i = 0; i < times.length; i++) {
        // every reading: the controller leaves bad records out, and a lost link makes no reading,
        // so a hole of more than 1 s between two readings is a gap (kReadingsGapMs)
        if (readings && i > 0 && times[i] - times[i - 1] > READINGS_GAP_MS) {
          o.t.push(times[i - 1] + 1);
          o.lo.push(NaN);
          o.hi.push(NaN);
          o.mid.push(NaN);
        }
        const mean = ch ? nanOf((ch.v ?? ch.mean)?.[i]) : NaN;
        const lo = ch?.min ? nanOf(ch.min[i]) : mean;
        const hi = ch?.max ? nanOf(ch.max[i]) : mean;
        o.t.push(times[i]);
        o.mid.push(mean);
        o.lo.push(Number.isNaN(lo) ? mean : lo);
        o.hi.push(Number.isNaN(hi) ? mean : hi);
      }
    }
  });
  return out;
}

/** The times (ms) of a part's points. */
export function partTimes(p: RecDataPart): number[] {
  if (!p.bucketed && p.t) return p.t.map((t) => (p.t0_s + t) * 1000);
  const out: number[] = [];
  const dt = p.dt_s ?? 0;
  for (let i = 0; i < p.count; i++) out.push((p.t0_s + (i + 0.5) * dt) * 1000);
  return out;
}

/** The SVG path of a cover curve (64 means of the first channel): one subpath per run of values,
    a null breaks it. Empty when there are no values. */
export function coverPath(cover: (number | null)[] | null, w: number, h: number): string {
  if (!cover) return '';
  const vals = cover.filter(isNum);
  if (!vals.length) return '';
  let lo = Math.min(...vals);
  let hi = Math.max(...vals);
  if (hi - lo < 1e-9) {
    lo -= 1;
    hi += 1;
  }
  const n = Math.max(1, cover.length - 1);
  let d = '';
  let pen = false;
  cover.forEach((v, i) => {
    if (!isNum(v)) {
      pen = false;
      return;
    }
    const x = (i / n) * w;
    const y = h - 1 - ((v - lo) / (hi - lo)) * (h - 2);
    d += `${pen ? 'L' : 'M'}${x.toFixed(1)} ${y.toFixed(1)}`;
    pen = true;
  });
  return d;
}
