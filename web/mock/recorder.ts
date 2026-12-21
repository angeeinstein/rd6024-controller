/* The mock's recordings (docs/spec/recording.md, api.md "Recording"): recordings that grow from
   the simulated readings at their time step (min, max, mean and the read count per step, or every
   reading), gaps when nothing is read, markers from the events and notes, the space for
   recordings and the "full" rule, a new part after a restart of the mock, the end 60 s after a
   charge or run, and the long history (the mock's own readings since its start, plausible
   generated data before). The bytes, the CSV and /data come from rec.ts. */
import type { Channel, EventLevel, LongHistory, RecMarker, Recording, RecState } from '../src/api/types';
import { cover, csvFileName, dataAnswer, encodePart, exportCsv, HEADER_SIZE, KIND_READINGS, KIND_STEPS, MARKER_SIZE, partGaps, partLengthMs, partOffsets, recordSize, type CsvOptions, type RecMark, type RecPart, type Value } from './rec.ts';

/** The firmware's channel table (rec_format.cpp): unit and decimals. */
export const REC_CHANNEL_TABLE: Record<string, { unit: string; decimals: number; label: string }> = {
  'out1.v': { unit: 'V', decimals: 3, label: 'Voltage' },
  'out1.i': { unit: 'A', decimals: 4, label: 'Current' },
  'out1.p': { unit: 'W', decimals: 3, label: 'Power' },
  'out1.v_set': { unit: 'V', decimals: 3, label: 'Voltage setpoint' },
  'out1.i_set': { unit: 'A', decimals: 4, label: 'Current setpoint' },
  'out1.on': { unit: '', decimals: 0, label: 'Output on' },
  'in.v': { unit: 'V', decimals: 2, label: 'Input voltage' },
  'temp.int': { unit: '°C', decimals: 1, label: 'Internal temperature' },
  'temp.ext': { unit: '°C', decimals: 1, label: 'Probe temperature' },
};
export const STEPS_S = [0, 1, 2, 5, 10, 30, 60];
export const DEFAULT_CHANNELS = ['out1.v', 'out1.i', 'out1.p', 'out1.on'];
export const CHARGE_RECORD = { channels: ['out1.v', 'out1.i', 'out1.p', 'temp.ext'], step_s: 10 };
export const RUN_RECORD = { channels: DEFAULT_CHANNELS, step_s: 1 };

const TOTAL = 1_900_544;
const RESERVE = 262_144;
const LONG = 385_024; // the flash the 94 long-history files take: 94 blocks of 4 KB (recording-format.md)
/** the other files on the flash (settings, library, programs, the UI's state) */
const OTHER = 300_000;
const MAX_RECS = 64;
const MAX_MARKS = 1000;
const MAX_PARTS = 16;
const NAME_MAX = 48;
const NOTE_MAX = 214;
const READS_PER_S = 5;

const LEVEL: Record<EventLevel, 0 | 1 | 2> = { info: 0, warning: 1, alarm: 2 };
const LEVEL_NAME: EventLevel[] = ['info', 'warning', 'alarm'];

/** "3 h 12 min" (the firmware's TextBuf::dur_ms) */
export function dur(s: number): string {
  const sec = Math.round(Math.max(0, s));
  if (sec < 120) return `${sec} s`;
  const min = Math.round(sec / 60);
  if (min < 120) return `${min} min`;
  return `${Math.floor(min / 60)} h ${String(min % 60).padStart(2, '0')} min`;
}
const kb = (b: number) => `${Math.round(b / 1024)} KB`;
const iso = (ms: number) => new Date(ms).toISOString().replace(/\.\d+Z$/, 'Z');
const p2 = (n: number) => String(n).padStart(2, '0');

interface Acc {
  idx: number;
  count: number;
  min: number[];
  max: number[];
  sum: number[];
  n: number[];
}

export interface MockRec {
  id: string;
  name: string;
  channels: string[];
  step_ms: number;
  source: Recording['source'];
  source_name: string | null;
  state: Recording['state'];
  end: Recording['end'];
  end_text: string | null;
  max_duration_s: number | null;
  parts: RecPart[];
  marks: RecMark[];
  markers_dropped: number;
  dropped_readings: number;
  acc: Acc | null;
  /** device ms at which a session's 60 s tail ends */
  session_end_at: number | null;
  low_warned: boolean;
}

export interface Ctx {
  /** device ms since boot */
  t: number;
  /** wall-clock ms, or null without a clock */
  unix: number | null;
  model: string;
  firmware: string;
}

export type RecEvent = { level: EventLevel; name: string; text: string };

export class MockRecorder {
  recs: MockRec[] = [];
  private nextN = 1;
  running: MockRec | null = null;
  /** test hook: the free space for recordings, instead of the flash's (bytes) */
  freeOverride: number | null = null;
  /** events to raise (the device turns them into events, and so into markers) */
  events: RecEvent[] = [];
  /** test hook: the next N records are written damaged (their CRC fails: bad records) */
  damageNext = 0;

  /** A record as it lands in the file: damaged while the test hook asks for it. */
  private land<T extends { ok: boolean }>(rec: T): T {
    if (this.damageNext > 0) {
      this.damageNext--;
      rec.ok = false;
    }
    return rec;
  }

  // ------------------------------------------------------------------ space
  bytesOf(r: MockRec): number {
    const n = r.channels.length;
    const kind = r.step_ms === 0 ? KIND_READINGS : KIND_STEPS;
    return r.parts.reduce((a, p) => a + HEADER_SIZE + p.records.length * recordSize(kind, n), 0) + r.marks.length * MARKER_SIZE;
  }

  space(): { total: number; used: number; reserve: number; free_for_recordings: number; long_history: number } {
    const recs = this.recs.reduce((a, r) => a + this.bytesOf(r) + 300, 0);
    const used = OTHER + LONG + recs;
    const free = this.freeOverride !== null ? Math.max(0, this.freeOverride - (this.running ? this.bytesOf(this.running) : 0)) : Math.max(0, TOTAL - used - RESERVE);
    return { total: TOTAL, used, reserve: RESERVE, free_for_recordings: free, long_history: LONG };
  }

  /** Bytes a second at this rate. */
  static bps(channels: number, stepMs: number): number {
    return stepMs === 0 ? recordSize(KIND_READINGS, channels) * READS_PER_S : (recordSize(KIND_STEPS, channels) * 1000) / stepMs;
  }

  /** How long the space allows at this rate (s). */
  estimate(channels: number, stepS: number): number {
    return Math.max(0, (this.space().free_for_recordings - HEADER_SIZE) / MockRecorder.bps(channels, stepS * 1000));
  }

  // ------------------------------------------------------------------ start and stop
  /** The checks of a start: null, or the refusal. */
  refuse(req: { name?: unknown; channels?: unknown; step_s?: unknown; max_duration_s?: unknown }): { status: number; text: string } | null {
    for (const k of Object.keys(req)) if (!['name', 'channels', 'step_s', 'max_duration_s'].includes(k)) return { status: 422, text: `A recording does not know the setting "${k}".` };
    if (this.running) return { status: 409, text: 'A recording is already running. Stop it first.' };
    if (this.recs.length >= MAX_RECS) return { status: 409, text: 'There are 64 recordings, the most the controller keeps. Delete one first.' };
    const ch = req.channels ?? DEFAULT_CHANNELS;
    if (!Array.isArray(ch) || !ch.length) return { status: 422, text: 'Choose at least one channel.' };
    for (const c of ch) if (typeof c !== 'string' || !REC_CHANNEL_TABLE[c]) return { status: 422, text: `The channel "${String(c).slice(0, 20)}" is not known. The channels are out1.v, out1.i, out1.p, out1.v_set, out1.i_set, out1.on, in.v, temp.int and temp.ext.` };
    const step = req.step_s ?? 1;
    if (typeof step !== 'number' || !STEPS_S.includes(step)) return { status: 422, text: 'The time step must be 0 (every reading), 1, 2, 5, 10, 30 or 60 s.' };
    if (req.name !== undefined && req.name !== null && (typeof req.name !== 'string' || !req.name.trim() || [...req.name.trim()].length > NAME_MAX)) return { status: 422, text: 'The name must be text of at most 48 characters.' };
    const md = req.max_duration_s;
    if (md !== undefined && md !== null && !(typeof md === 'number' && md >= 1 && md <= 366 * 86400)) return { status: 422, text: 'The length must be empty (until stopped) or from 1 s to 366 days.' };
    // a channel named twice is kept once, as the firmware does at a start
    const room = this.estimate(new Set(ch).size, step);
    if (room < 60) return { status: 507, text: 'The flash has room for less than 1 minute at this rate. Delete old recordings, or choose fewer channels or a longer time step.' };
    return null;
  }

  defaultName(ctx: Ctx): string {
    if (ctx.unix === null) return `Recording ${this.nextN}`;
    const d = new Date(ctx.unix);
    return `Recording ${d.getUTCFullYear()}-${p2(d.getUTCMonth() + 1)}-${p2(d.getUTCDate())} ${p2(d.getUTCHours())}:${p2(d.getUTCMinutes())}`;
  }

  start(req: { name?: string | null; channels?: string[]; step_s?: number; max_duration_s?: number | null }, ctx: Ctx, source: Recording['source'] = 'manual', sourceName: string | null = null): MockRec {
    const channels = [...new Set(req.channels ?? DEFAULT_CHANNELS)];
    const stepMs = (req.step_s ?? 1) * 1000;
    const r: MockRec = {
      id: `r${this.nextN}`,
      name: req.name?.trim() || this.defaultName(ctx),
      channels,
      step_ms: stepMs,
      source,
      source_name: sourceName,
      state: 'recording',
      end: null,
      end_text: null,
      max_duration_s: req.max_duration_s ?? null,
      parts: [],
      marks: [],
      markers_dropped: 0,
      dropped_readings: 0,
      acc: null,
      session_end_at: null,
      low_warned: false,
    };
    this.nextN++;
    this.newPart(r, ctx);
    this.recs.unshift(r);
    this.running = r;
    const room = this.estimate(channels.length, stepMs / 1000);
    this.events.push({ level: 'info', name: 'recording_started', text: `Recording "${r.name}" started: ${channels.length} ${channels.length === 1 ? 'channel' : 'channels'} ${stepMs === 0 ? 'at every reading' : `every ${stepMs / 1000} s`}, room for about ${dur(room)}.` });
    return r;
  }

  private newPart(r: MockRec, ctx: Ctx): void {
    r.parts.push({
      header: {
        kind: r.step_ms === 0 ? KIND_READINGS : KIND_STEPS,
        step_ms: r.step_ms,
        part: r.parts.length + 1,
        start_unix_ms: ctx.unix ?? 0,
        start_boot_ms: Math.max(0, ctx.t),
        rec_id: r.id,
        name: r.name,
        source: r.source,
        source_name: r.source_name ?? '',
        device_id: '1A2B3C',
        firmware: ctx.firmware,
        model: ctx.model,
        channels: r.channels.map((c) => ({ name: c, decimals: REC_CHANNEL_TABLE[c].decimals, unit: REC_CHANNEL_TABLE[c].unit })),
      },
      records: [],
    });
    r.acc = null;
  }

  stop(end: NonNullable<Recording['end']>, text: string, ctx: Ctx): MockRec | null {
    const r = this.running;
    if (!r) return null;
    this.flush(r, ctx);
    r.state = 'done';
    r.end = end;
    r.end_text = text;
    this.running = null;
    const d = this.durationS(r);
    this.events.push(
      end === 'full'
        ? { level: 'warning', name: 'recording_full', text: `Recording "${r.name}" stopped: the flash is full.` }
        : end === 'error'
          ? { level: 'alarm', name: 'recording_error', text: `Recording "${r.name}" stopped: ${text}` }
          : { level: 'info', name: 'recording_stopped', text: `Recording "${r.name}" stopped: ${dur(d)}, ${kb(this.bytesOf(r))}.` },
    );
    return r;
  }

  /** A charge or a run that this recording belongs to ended: 60 s more, then it ends. */
  sessionEnded(ctx: Ctx): void {
    const r = this.running;
    if (r && r.source !== 'manual' && r.session_end_at === null) r.session_end_at = ctx.t + 60_000;
  }

  /** Closes the time steps before `idx` (a reading's step, or now): the open one with its
      reads, the ones without any as gaps. */
  private advance(r: MockRec, p: RecPart, idx: number): void {
    const n = r.channels.length;
    while (p.records.length < idx) {
      const i = p.records.length;
      const a = r.acc && r.acc.idx === i ? r.acc : null;
      if (a && a.count > 0) {
        p.records.push(this.land({
          ok: true,
          t_ms: i * r.step_ms,
          count: Math.min(65535, a.count),
          values: Array.from({ length: n }, (_, c) => (a.n[c] ? [Math.fround(a.min[c]), Math.fround(a.max[c]), Math.fround(a.sum[c] / a.n[c])] : [null, null, null]) as [Value, Value, Value]),
        }));
      } else p.records.push({ ok: true, t_ms: i * r.step_ms, count: 0, values: Array.from({ length: n }, () => [null, null, null] as [Value, Value, Value]) });
      if (a) r.acc = null;
    }
  }

  /** The steps that are over before a stop (the open one is cut: it ends with the recording). */
  private flush(r: MockRec, ctx: Ctx): void {
    const p = r.parts[r.parts.length - 1];
    if (!p || r.step_ms === 0) return;
    const idx = Math.floor((ctx.t - p.header.start_boot_ms) / r.step_ms);
    this.advance(r, p, idx);
    // the open step with reads is kept too
    if (r.acc && r.acc.count > 0) this.advance(r, p, r.acc.idx + 1);
  }

  /** One status read: the values of the 9 channels, null when not fresh (the link lost: all). */
  feed(values: Record<string, number | null>, ctx: Ctx): void {
    const r = this.running;
    if (!r) return;
    const p = r.parts[r.parts.length - 1];
    const rel = ctx.t - p.header.start_boot_ms;
    if (rel < 0) return;
    const vals = r.channels.map((c) => {
      const v = values[c];
      return typeof v === 'number' && Number.isFinite(v) ? v : null;
    });
    const fresh = vals.some((v) => v !== null);
    if (r.step_ms === 0) {
      if (fresh) p.records.push(this.land({ ok: true, t_ms: Math.round(rel), count: 1, values: vals.map((v): [Value, Value, Value] => { const x = v === null ? null : Math.fround(v); return [x, x, x]; }) }));
    } else {
      const idx = Math.floor(rel / r.step_ms);
      this.advance(r, p, idx);
      if (fresh) {
        if (!r.acc || r.acc.idx !== idx) r.acc = { idx, count: 0, min: vals.map(() => Infinity), max: vals.map(() => -Infinity), sum: vals.map(() => 0), n: vals.map(() => 0) };
        const a = r.acc;
        a.count++;
        vals.forEach((v, c) => {
          if (v === null) return;
          a.min[c] = Math.min(a.min[c], v);
          a.max[c] = Math.max(a.max[c], v);
          a.sum[c] += v;
          a.n[c]++;
        });
      }
    }
    this.checkLimits(r, ctx);
  }

  private checkLimits(r: MockRec, ctx: Ctx): void {
    const s = this.space();
    const d = this.durationS(r);
    if (s.free_for_recordings <= 0) {
      this.stop('full', `The flash is full: the recording stopped at ${dur(d)}. Delete old recordings to make room.`, ctx);
      return;
    }
    const left = s.free_for_recordings / MockRecorder.bps(r.channels.length, r.step_ms);
    if (!r.low_warned && (left < 600 || left < d * 0.05)) {
      r.low_warned = true;
      this.events.push({ level: 'warning', name: 'recording_low_space', text: `Recording "${r.name}": room for only ${dur(left)} more.` });
    }
    if (r.max_duration_s !== null && d >= r.max_duration_s) {
      this.stop('max_duration', `Stopped after the set ${dur(r.max_duration_s)}.`, ctx);
      return;
    }
    if (r.session_end_at !== null && ctx.t >= r.session_end_at) this.stop('session_ended', `The ${r.source === 'charge' ? 'charge' : 'run'} ended; recorded 60 s more.`, ctx);
  }

  /** The mock restarted: a running recording goes on as a new part (a run's or a charge's ends
      60 s later, as its session does not go on), at most 16. */
  restarted(before: { unix: number | null }, ctx: Ctx): void {
    const r = this.running;
    if (!r) return;
    const last = r.parts[r.parts.length - 1];
    if (r.parts.length >= MAX_PARTS) {
      r.state = 'done';
      r.end = 'parts';
      r.end_text = 'Stopped after 16 restarts of the controller.';
      this.running = null;
      return;
    }
    r.acc = null;
    this.newPart(r, ctx);
    const gap = before.unix !== null && ctx.unix !== null ? (ctx.unix - before.unix) / 1000 : null;
    const text = gap !== null ? `The controller restarted; the recording was off for ${dur(gap)}.` : 'The controller restarted; how long the recording was off is not known (the clock was not set).';
    this.addMark(r, { kind: 1, level: 1, name: 'recording_resumed', text }, ctx);
    this.events.push({ level: 'warning', name: 'recording_resumed', text: `Recording "${r.name}" goes on after a restart of the controller (part ${r.parts.length}).` });
    if (r.source !== 'manual') r.session_end_at = ctx.t + 60_000;
    void last;
  }

  // ------------------------------------------------------------------ markers
  private addMark(r: MockRec, m: { kind: 0 | 1; level: 0 | 1 | 2; name: string; text: string; t_ms?: number; part?: number }, ctx: Ctx): boolean {
    if (r.marks.length >= MAX_MARKS) {
      r.markers_dropped++;
      return false;
    }
    const p = m.part ? r.parts[m.part - 1] : r.parts[r.parts.length - 1];
    r.marks.push({ index: r.marks.length, part: p.header.part, kind: m.kind, level: m.level, t_ms: m.t_ms ?? Math.max(0, Math.round(ctx.t - p.header.start_boot_ms)), name: m.name.slice(0, 31), text: m.text });
    return true;
  }

  /** An event while a recording runs: a marker. */
  event(level: EventLevel, name: string, text: string, ctx: Ctx): void {
    if (this.running) this.addMark(this.running, { kind: 1, level: LEVEL[level], name, text }, ctx);
  }

  /** A note: now (while recording), or at t_s in a recording (finished ones too). */
  note(r: MockRec, text: unknown, tS: unknown, ctx: Ctx): { status: number; text: string } | null {
    if (typeof text !== 'string' || !text.trim()) return { status: 422, text: 'Write the note first.' };
    if (new TextEncoder().encode(text).length > NOTE_MAX) return { status: 422, text: 'A note can have at most 214 bytes (fewer characters with accents or symbols).' };
    if (r.marks.length >= MAX_MARKS) return { status: 409, text: 'The recording has 1,000 markers, the most it keeps.' };
    if (tS === undefined || tS === null) {
      if (r.state !== 'recording') return { status: 409, text: 'The recording is not running: give the note a time (t_s).' };
      this.addMark(r, { kind: 0, level: 0, name: '', text: text.trim() }, ctx);
      return null;
    }
    if (typeof tS !== 'number' || tS < 0) return { status: 422, text: 'The time of the note (t_s) must be a number of seconds from the start.' };
    // the part that holds that time
    const offs = partOffsets(r.parts);
    let k = 0;
    for (let i = 0; i < offs.length; i++) if (tS * 1000 >= offs[i]) k = i;
    this.addMark(r, { kind: 0, level: 0, name: '', text: text.trim(), part: k + 1, t_ms: Math.round(tS * 1000 - offs[k]) }, ctx);
    return null;
  }

  markers(r: MockRec): RecMarker[] {
    const offs = partOffsets(r.parts);
    return r.marks.map((m) => ({ t_s: Math.round((offs[m.part - 1] ?? 0) + m.t_ms) / 1000, part: m.part, kind: m.kind === 0 ? 'note' : 'event', level: LEVEL_NAME[m.level], name: m.name, text: m.text }));
  }

  // ------------------------------------------------------------------ answers
  durationS(r: MockRec): number {
    return r.parts.reduce((a, p) => a + partLengthMs(p), 0) / 1000;
  }

  toRecording(r: MockRec): Recording {
    const g = r.parts.map(partGaps);
    const start = r.parts[0]?.header.start_unix_ms ?? 0;
    const running = this.running === r;
    const d = this.durationS(r);
    const bytes = this.bytesOf(r);
    const left = running ? Math.round(this.space().free_for_recordings / MockRecorder.bps(r.channels.length, r.step_ms)) : null;
    return {
      id: r.id,
      name: r.name,
      state: r.state,
      source: r.source,
      source_name: r.source_name,
      channels: r.channels.map((c): Channel => ({ name: c, unit: REC_CHANNEL_TABLE[c].unit, label: REC_CHANNEL_TABLE[c].label })),
      step_s: r.step_ms / 1000,
      started_utc: start ? iso(start) : null,
      duration_s: Math.round(d * 10) / 10,
      bytes,
      parts: r.parts.length,
      gaps: g.reduce((a, x) => a + x[0], 0),
      gap_s: g.reduce((a, x) => a + x[1], 0) / 1000,
      bad_records: r.parts.reduce((a, p) => a + p.records.filter((x) => !x.ok).length, 0),
      dropped_readings: r.dropped_readings,
      markers: r.marks.length,
      end: r.end,
      text: running ? `Recording: ${dur(d)}, ${kb(bytes)}.` : (r.end_text ?? 'Stopped.'),
      max_duration_s: r.max_duration_s,
      left_s: left,
      cover: cover(r.parts),
    };
  }

  /** As the list answers before the controller has scanned its recordings after a boot: the
      stats and the cover are not known yet (null, never 0). */
  unscanned(r: MockRec): Recording {
    return { ...this.toRecording(r), duration_s: null, bytes: null, parts: null, gaps: null, gap_s: null, bad_records: null, dropped_readings: null, markers: null, cover: null };
  }

  state(ctx: Ctx): RecState | null {
    const r = this.running;
    if (!r) return null;
    const p = r.parts[r.parts.length - 1];
    // elapsed: the finished parts and this part up to now
    const before = r.parts.slice(0, -1).reduce((a, x) => a + partLengthMs(x), 0);
    return {
      id: r.id,
      name: r.name,
      source: r.source,
      elapsed_s: Math.round((before + Math.max(0, ctx.t - p.header.start_boot_ms)) / 100) / 10,
      bytes: this.bytesOf(r),
      left_s: Math.round(this.space().free_for_recordings / MockRecorder.bps(r.channels.length, r.step_ms)),
      step_s: r.step_ms / 1000,
    };
  }

  find(id: string): MockRec | null {
    return this.recs.find((r) => r.id === id) ?? null;
  }

  data(r: MockRec, fromS: number | null, toS: number | null, maxPoints: number, channels: string[] | null) {
    return { parts: dataAnswer(r.parts, channels ?? r.channels, fromS, toS, maxPoints), markers: this.markers(r) };
  }

  csv(r: MockRec, o: CsvOptions, fromS: number | null, toS: number | null): { text: string; name: string } {
    return { text: exportCsv(r.parts, r.marks, o, fromS === null ? 0 : fromS * 1000, toS === null ? null : toS * 1000), name: csvFileName(r.name, r.parts[0]?.header.start_unix_ms ?? 0) };
  }

  partFile(r: MockRec, k: number): Uint8Array | null {
    const p = r.parts[k - 1];
    return p ? encodePart(p) : null;
  }
}

// ------------------------------------------------------------------ the long history

export interface MinuteBucket {
  count: number;
  v: [number, number, number];
  i: [number, number, number];
  p: [number, number];
  on: number;
  tint: number;
  text: number | null;
}

/** A plausible minute before the mock started: weekday benches from 08:00 to 17:00 UTC at 12 V
    with a slowly changing load, nights off, a 3-hour gap four days ago (the controller off), a
    probe for two days, and a missing minute now and then. Deterministic per minute. */
export function synthMinute(m: number, nowMin: number): MinuteBucket | null {
  const h = (x: number) => {
    let s = (x * 2654435761) >>> 0;
    s ^= s >>> 13;
    s = Math.imul(s, 1274126177) >>> 0;
    return (s & 0xffff) / 0xffff;
  };
  const day = Math.floor(m / 1440);
  // calendar days (UTC) before today
  const daysAgo = Math.floor(nowMin / 1440) - day;
  const hour = Math.floor((m % 1440) / 60);
  if (daysAgo === 4 && hour >= 14 && hour < 17) return null; // the controller was off
  if (h(m) < 0.004) return null;
  const weekday = (day + 4) % 7 < 5;
  const on = weekday && hour >= 8 && hour < 17 && h(day) > 0.15;
  const load = 8 + 4 * Math.sin(m / 97) + h(m + 7) * 0.6;
  const v = on ? 12 + (h(m + 1) - 0.5) * 0.02 : 0;
  const i = on ? v / load : 0;
  const p = v * i;
  const spike = on && h(m + 3) < 0.02 ? 1.5 : 1;
  return {
    count: 300,
    v: [on ? v - 0.01 : 0, on ? v + 0.01 : 0, v],
    i: [on ? i * 0.97 : 0, on ? i * 1.03 * spike : 0, i],
    p: [p, on ? p * 1.04 * spike : 0],
    on: on ? 1 : 0,
    tint: 24 + p * 0.04 + (h(m + 5) - 0.5),
    text: daysAgo >= 8 && daysAgo < 10 ? 28 + p * 0.3 + (h(m + 9) - 0.5) : null,
  };
}

function merge(bs: (MinuteBucket | null)[]): MinuteBucket | null {
  const ok = bs.filter((b): b is MinuteBucket => !!b && b.count > 0);
  if (!ok.length) return null;
  const n = ok.reduce((a, b) => a + b.count, 0);
  const w = (f: (b: MinuteBucket) => number) => ok.reduce((a, b) => a + f(b) * b.count, 0) / n;
  const te = ok.filter((b) => b.text !== null);
  return {
    count: n,
    v: [Math.min(...ok.map((b) => b.v[0])), Math.max(...ok.map((b) => b.v[1])), w((b) => b.v[2])],
    i: [Math.min(...ok.map((b) => b.i[0])), Math.max(...ok.map((b) => b.i[1])), w((b) => b.i[2])],
    p: [w((b) => b.p[0]), Math.max(...ok.map((b) => b.p[1]))],
    on: w((b) => b.on),
    tint: w((b) => b.tint),
    text: te.length ? te.reduce((a, b) => a + (b.text as number) * b.count, 0) / te.reduce((a, b) => a + b.count, 0) : null,
  };
}

/**
 * GET /api/history/long: the fine tier (1 min, the last 2 days) for a range that starts within
 * the last 2 days, else the coarse one (10 min, 30 days); cut to what the tier holds and to now;
 * with more buckets than `maxPoints`, merged (min of minima, max of maxima, weighted means).
 * `minute(m)` gives a Unix minute's data, or null.
 */
export function longHistory(nowMs: number, fromMs: number | null, toMs: number | null, maxPoints: number, minute: (m: number) => MinuteBucket | null): LongHistory {
  const nowMin = Math.floor(nowMs / 60000);
  const to = Math.min(toMs ?? nowMs, nowMs);
  const from = fromMs ?? nowMs - 2 * 86400_000;
  // a range that starts within the last 2 days: the fine tier (recording.md "Range rule")
  const fine = from >= nowMs - 2 * 86400_000;
  const dtMin = fine ? 1 : 10;
  const oldest = fine ? nowMin - 2880 + 1 : Math.floor(nowMin / 10) * 10 - 4320 * 10 + 10;
  let a = Math.max(Math.floor(from / 60000 / dtMin) * dtMin, oldest);
  const b = Math.floor(to / 60000 / dtMin) * dtMin;
  if (b < a) a = b;
  let buckets: (MinuteBucket | null)[] = [];
  for (let m = a; m <= b; m += dtMin) buckets.push(dtMin === 1 ? minute(m) : merge(Array.from({ length: 10 }, (_, k) => minute(m + k))));
  let dt = dtMin * 60;
  if (buckets.length > maxPoints) {
    const f = Math.ceil(buckets.length / maxPoints);
    const out: (MinuteBucket | null)[] = [];
    for (let i = 0; i < buckets.length; i += f) out.push(merge(buckets.slice(i, i + f)));
    buckets = out;
    dt *= f;
  }
  const r = (x: number, d: number) => Math.round(x * 10 ** d) / 10 ** d;
  const col = (f: (b: MinuteBucket) => number | null, d: number) => buckets.map((x) => (x ? (f(x) === null ? null : r(f(x) as number, d)) : null));
  return {
    tier: fine ? 'fine' : 'coarse',
    t0_utc: iso(a * 60000),
    dt_s: dt,
    count: buckets.length,
    ch: {
      'out1.v': { min: col((x) => x.v[0], 3), max: col((x) => x.v[1], 3), mean: col((x) => x.v[2], 3) },
      'out1.i': { min: col((x) => x.i[0], 4), max: col((x) => x.i[1], 4), mean: col((x) => x.i[2], 4) },
      'out1.p': { max: col((x) => x.p[1], 3), mean: col((x) => x.p[0], 3) },
      'out1.on': { mean: col((x) => x.on, 3) },
      'temp.int': { mean: col((x) => x.tint, 1) },
      'temp.ext': { mean: col((x) => x.text, 1) },
    },
  };
}
