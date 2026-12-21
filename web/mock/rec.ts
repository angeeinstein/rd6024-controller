/* The recording format for the mock (docs/spec/recording-format.md): part files and marks.bin
   encoded and decoded byte for byte, the CSV export with the rules of src/core/rec_csv.cpp and
   tools/rec2csv.py (the reader of record), the CSV file name, the /data answer with buckets, and
   the long history's buckets. Pure TypeScript (no Node APIs), so the unit tests can feed it the
   golden files in tools/tests/data and compare the bytes. */

export const KIND_READINGS = 1;
export const KIND_STEPS = 2;
export const HEADER_SIZE = 512;
export const MARKER_SIZE = 256;
const MAGIC = [0x52, 0x44, 0x43, 0x52, 0x45, 0x43, 0x0d, 0x0a]; // RDCREC\r\n
const NAME_MAX = 48;
const READINGS_GAP_MS = 1000;
const NOMINAL_READ_MS = 200;

/** null: missing (NaN in the file) */
export type Value = number | null;

export interface RecChannel {
  name: string;
  decimals: number;
  unit: string;
}

export interface PartHeader {
  kind: number;
  step_ms: number;
  part: number;
  start_unix_ms: number;
  start_boot_ms: number;
  rec_id: string;
  name: string;
  source: 'manual' | 'charge' | 'run';
  source_name: string;
  device_id: string;
  firmware: string;
  model: string;
  channels: RecChannel[];
}

export interface RecRecord {
  ok: boolean;
  /** kind 2: index × step; kind 1: the reading's time */
  t_ms: number;
  /** status reads in the step; kind 1: 1; 0: a gap (or a bad record) */
  count: number;
  /** per channel: min, max, mean */
  values: [Value, Value, Value][];
}

export interface RecPart {
  header: PartHeader;
  records: RecRecord[];
}

export interface RecMark {
  index: number;
  part: number;
  kind: 0 | 1;
  level: 0 | 1 | 2;
  t_ms: number;
  name: string;
  text: string;
}

// ------------------------------------------------------------------ CRCs

const CRC16 = (() => {
  const t: number[] = [];
  for (let i = 0; i < 256; i++) {
    let c = i << 8;
    for (let k = 0; k < 8; k++) c = c & 0x8000 ? ((c << 1) ^ 0x1021) & 0xffff : (c << 1) & 0xffff;
    t.push(c);
  }
  return t;
})();
/** CRC-16/CCITT-FALSE */
export function crc16(b: Uint8Array, from = 0, to = b.length, crc = 0xffff): number {
  for (let i = from; i < to; i++) crc = ((crc << 8) & 0xffff) ^ CRC16[((crc >> 8) ^ b[i]) & 0xff];
  return crc;
}
const CRC32 = (() => {
  const t: number[] = [];
  for (let n = 0; n < 256; n++) {
    let c = n;
    for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
    t.push(c >>> 0);
  }
  return t;
})();
export function crc32(b: Uint8Array, from = 0, to = b.length): number {
  let c = 0xffffffff;
  for (let i = from; i < to; i++) c = CRC32[(c ^ b[i]) & 0xff] ^ (c >>> 8);
  return (c ^ 0xffffffff) >>> 0;
}

// ------------------------------------------------------------------ bytes

const enc = new TextEncoder();
const dec = new TextDecoder();

export function recordSize(kind: number, n: number): number {
  return kind === KIND_READINGS ? 8 + 4 * n : 4 + 12 * n;
}

/** Text into a fixed field: UTF-8, cut at a character boundary, NUL padded. */
function putText(b: Uint8Array, off: number, size: number, s: string): void {
  let bytes = enc.encode(s);
  if (bytes.length > size) {
    let n = size;
    while (n > 0 && (bytes[n] & 0xc0) === 0x80) n--;
    bytes = bytes.subarray(0, n);
  }
  b.set(bytes, off);
}
function getText(b: Uint8Array, off: number, size: number): string {
  let e = off;
  while (e < off + size && b[e] !== 0) e++;
  return dec.decode(b.subarray(off, e));
}

const SOURCES = ['manual', 'charge', 'run'] as const;

export function encodeHeader(h: PartHeader): Uint8Array {
  const b = new Uint8Array(HEADER_SIZE);
  const v = new DataView(b.buffer);
  b.set(MAGIC, 0);
  v.setUint16(8, 1, true);
  v.setUint16(10, HEADER_SIZE, true);
  v.setUint16(12, recordSize(h.kind, h.channels.length), true);
  b[14] = h.kind;
  b[15] = h.channels.length;
  v.setUint32(16, h.step_ms, true);
  v.setUint32(20, h.part, true);
  v.setBigInt64(24, BigInt(Math.round(h.start_unix_ms)), true);
  v.setBigInt64(32, BigInt(Math.round(h.start_boot_ms)), true);
  putText(b, 40, 8, h.rec_id);
  putText(b, 48, 64, h.name);
  b[112] = Math.max(0, SOURCES.indexOf(h.source));
  putText(b, 116, 64, h.source_name);
  putText(b, 180, 24, h.device_id);
  putText(b, 204, 24, h.firmware);
  putText(b, 228, 16, h.model);
  h.channels.forEach((c, k) => {
    putText(b, 256 + 16 * k, 11, c.name);
    b[256 + 16 * k + 11] = c.decimals;
    putText(b, 256 + 16 * k + 12, 4, c.unit);
  });
  v.setUint32(508, crc32(b, 0, 508), true);
  return b;
}

const f32 = (x: Value) => (x === null ? NaN : x);
const val = (x: number): Value => (Number.isFinite(x) ? x : null);

/** A part file: the header, then the records back to back (a bad record is written as a gap). */
export function encodePart(p: RecPart): Uint8Array {
  const h = p.header;
  const n = h.channels.length;
  const size = recordSize(h.kind, n);
  const b = new Uint8Array(HEADER_SIZE + size * p.records.length);
  b.set(encodeHeader(h), 0);
  const v = new DataView(b.buffer);
  p.records.forEach((r, i) => {
    const o = HEADER_SIZE + i * size;
    if (h.kind === KIND_READINGS) {
      v.setUint32(o, r.t_ms >>> 0, true);
      r.values.forEach((x, c) => v.setFloat32(o + 8 + 4 * c, f32(x[2]), true));
      // the CRC covers every byte but its own two: bytes 0-5 then 8-end
      v.setUint16(o + 6, crcSkip(b, o, size, 6), true);
    } else {
      v.setUint16(o, Math.min(65535, r.count), true);
      r.values.forEach((x, c) => {
        const gap = r.count === 0;
        v.setFloat32(o + 4 + 12 * c, gap ? NaN : f32(x[0]), true);
        v.setFloat32(o + 8 + 12 * c, gap ? NaN : f32(x[1]), true);
        v.setFloat32(o + 12 + 12 * c, gap ? NaN : f32(x[2]), true);
      });
      v.setUint16(o + 2, crcSkip(b, o, size, 2), true);
    }
  });
  return b;
}

/** The CRC-16 over a record's bytes except the two at `at`. */
function crcSkip(b: Uint8Array, o: number, size: number, at: number): number {
  return crc16(b, o + at + 2, o + size, crc16(b, o, o + at));
}

export function decodePart(b: Uint8Array): RecPart {
  const v = new DataView(b.buffer, b.byteOffset, b.byteLength);
  for (let i = 0; i < 8; i++) if (b[i] !== MAGIC[i]) throw new Error('This is not a recording part: it does not start with RDCREC.');
  if (crc32(b, 0, 508) !== v.getUint32(508, true)) throw new Error('The part’s header is damaged.');
  const kind = b[14];
  const n = b[15];
  const channels: RecChannel[] = [];
  for (let k = 0; k < n; k++) channels.push({ name: getText(b, 256 + 16 * k, 11), decimals: b[256 + 16 * k + 11], unit: getText(b, 256 + 16 * k + 12, 4) });
  const header: PartHeader = {
    kind,
    step_ms: v.getUint32(16, true),
    part: v.getUint32(20, true),
    start_unix_ms: Number(v.getBigInt64(24, true)),
    start_boot_ms: Number(v.getBigInt64(32, true)),
    rec_id: getText(b, 40, 8),
    name: getText(b, 48, 64),
    source: SOURCES[b[112]] ?? 'manual',
    source_name: getText(b, 116, 64),
    device_id: getText(b, 180, 24),
    firmware: getText(b, 204, 24),
    model: getText(b, 228, 16),
    channels,
  };
  const size = recordSize(kind, n);
  const records: RecRecord[] = [];
  const count = Math.floor((b.length - HEADER_SIZE) / size);
  const nan3 = (): [Value, Value, Value][] => channels.map(() => [null, null, null]);
  for (let i = 0; i < count; i++) {
    const o = HEADER_SIZE + i * size;
    if (kind === KIND_READINGS) {
      if (crcSkip(b, o, size, 6) !== v.getUint16(o + 6, true)) {
        records.push({ ok: false, t_ms: 0, count: 0, values: nan3() });
        continue;
      }
      records.push({ ok: true, t_ms: v.getUint32(o, true), count: 1, values: channels.map((_, c) => { const x = val(v.getFloat32(o + 8 + 4 * c, true)); return [x, x, x]; }) });
    } else {
      const t = i * header.step_ms;
      if (crcSkip(b, o, size, 2) !== v.getUint16(o + 2, true)) {
        records.push({ ok: false, t_ms: t, count: 0, values: nan3() });
        continue;
      }
      const cnt = v.getUint16(o, true);
      records.push({ ok: true, t_ms: t, count: cnt, values: cnt === 0 ? nan3() : channels.map((_, c) => [val(v.getFloat32(o + 4 + 12 * c, true)), val(v.getFloat32(o + 8 + 12 * c, true)), val(v.getFloat32(o + 12 + 12 * c, true))]) });
    }
  }
  return { header, records };
}

export function encodeMarks(ms: RecMark[]): Uint8Array {
  const b = new Uint8Array(ms.length * MARKER_SIZE);
  const v = new DataView(b.buffer);
  ms.forEach((m, i) => {
    const o = i * MARKER_SIZE;
    v.setUint16(o, m.part, true);
    b[o + 2] = m.kind;
    b[o + 3] = m.level;
    v.setUint32(o + 4, m.t_ms >>> 0, true);
    putText(b, o + 8, 32, m.name);
    putText(b, o + 40, 214, m.text);
    v.setUint16(o + 254, crc16(b, o, o + 254), true);
  });
  return b;
}

export function decodeMarks(b: Uint8Array): RecMark[] {
  const v = new DataView(b.buffer, b.byteOffset, b.byteLength);
  const out: RecMark[] = [];
  for (let i = 0; i < Math.floor(b.length / MARKER_SIZE); i++) {
    const o = i * MARKER_SIZE;
    if (crc16(b, o, o + 254) !== v.getUint16(o + 254, true)) continue;
    out.push({ index: i, part: v.getUint16(o, true), kind: b[o + 2] as 0 | 1, level: b[o + 3] as 0 | 1 | 2, t_ms: v.getUint32(o + 4, true), name: getText(b, o + 8, 32), text: getText(b, o + 40, 214) });
  }
  return out;
}

// ------------------------------------------------------------------ parts on the time line

export function partLengthMs(p: RecPart): number {
  if (p.header.kind === KIND_STEPS) return p.records.length * p.header.step_ms;
  for (let i = p.records.length - 1; i >= 0; i--) if (p.records[i].ok) return p.records[i].t_ms;
  return 0;
}

/** Each part's place on the recording's time line (ms): by its real start with the clock set,
    else right after the part before. */
export function partOffsets(parts: RecPart[]): number[] {
  const out: number[] = [];
  let t0 = 0;
  let prevLen = 0;
  const first = parts[0]?.header.start_unix_ms ?? 0;
  parts.forEach((p, k) => {
    if (k === 0) t0 = 0;
    else {
      const follow = t0 + prevLen;
      t0 = first !== 0 && p.header.start_unix_ms !== 0 ? Math.max(p.header.start_unix_ms - first, follow) : follow;
    }
    prevLen = partLengthMs(p);
    out.push(t0);
  });
  return out;
}

/** (gaps, gap ms) of a part: runs of gap records; in readings, holes above 1 s less 200 ms. */
export function partGaps(p: RecPart): [number, number] {
  let gaps = 0;
  let ms = 0;
  if (p.header.kind === KIND_STEPS) {
    let prev = false;
    for (const r of p.records) {
      const g = !r.ok || r.count === 0;
      if (g) {
        if (!prev) gaps++;
        ms += p.header.step_ms;
      }
      prev = g;
    }
    return [gaps, ms];
  }
  let prevT = 0;
  for (const r of p.records) {
    if (!r.ok) continue;
    if (r.t_ms - prevT > READINGS_GAP_MS) {
      gaps++;
      ms += r.t_ms - prevT - NOMINAL_READ_MS;
    }
    prevT = r.t_ms;
  }
  return [gaps, ms];
}

// ------------------------------------------------------------------ CSV

export interface CsvOptions {
  delimiter: 'comma' | 'semicolon' | 'tab';
  decimal: 'point' | 'comma';
  time: 'utc' | 'local' | 'seconds';
  tz_offset_min: number;
  values: 'mean' | 'all';
  markers: boolean;
  bom: boolean;
}

export const CSV_DEFAULTS: CsvOptions = { delimiter: 'comma', decimal: 'point', time: 'utc', tz_offset_min: 0, values: 'mean', markers: true, bom: true };

/** A number as rec_csv.cpp csv_number: rounded half away from zero; empty for missing or huge. */
export function fmtNumber(v: Value, decimals: number, sep: string): string {
  if (v === null || !Number.isFinite(v)) return '';
  const d = Math.max(0, Math.min(6, decimals));
  const scale = 10 ** d;
  const x = v * scale;
  if (!(x > -9e15 && x < 9e15)) return '';
  const r = Math.trunc(x < 0 ? x - 0.5 : x + 0.5);
  const neg = r < 0;
  const a = Math.abs(r);
  let s = (neg ? '-' : '') + String(Math.floor(a / scale));
  if (d > 0) s += sep + String(a % scale).padStart(d, '0');
  return s;
}

const p2 = (n: number, w = 2) => String(n).padStart(w, '0');
export function fmtIso(unixMs: number, offsetMin: number, zulu: boolean): string {
  const d = new Date(unixMs + offsetMin * 60000);
  let s = `${p2(d.getUTCFullYear(), 4)}-${p2(d.getUTCMonth() + 1)}-${p2(d.getUTCDate())}T${p2(d.getUTCHours())}:${p2(d.getUTCMinutes())}:${p2(d.getUTCSeconds())}.${p2(d.getUTCMilliseconds(), 3)}`;
  if (zulu) s += 'Z';
  else {
    const a = Math.abs(offsetMin);
    s += `${offsetMin < 0 ? '-' : '+'}${p2(Math.floor(a / 60))}:${p2(a % 60)}`;
  }
  return s;
}
function fmtSeconds(ms: number, sep: string): string {
  const a = Math.abs(ms);
  return `${ms < 0 ? '-' : ''}${Math.floor(a / 1000)}${sep}${p2(a % 1000, 3)}`;
}

const DELIM = { comma: ',', semicolon: ';', tab: '\t' } as const;

export function csvProblem(o: CsvOptions): string | null {
  if (o.decimal === 'comma' && o.delimiter === 'comma') return 'A decimal comma needs another delimiter than the comma (semicolon or tab).';
  if (!(o.tz_offset_min >= -720 && o.tz_offset_min <= 840)) return 'The time zone offset must be between -720 and 840 minutes.';
  return null;
}

/** The whole CSV of a recording's parts (rec2csv.py export()), as a string; with `bom` it starts
    with U+FEFF, which UTF-8 makes EF BB BF. */
export function exportCsv(parts: RecPart[], marks: RecMark[], o: CsvOptions, fromMs = 0, toMs: number | null = null): string {
  const d = DELIM[o.delimiter];
  const sep = o.decimal === 'comma' ? ',' : '.';
  const h0 = parts[0].header;
  const allValues = (h: PartHeader) => o.values === 'all' && h.kind === KIND_STEPS;
  const cells = [{ utc: 'time_utc', local: 'time_local', seconds: 'time_s' }[o.time]];
  for (const ch of h0.channels) for (const part of allValues(h0) ? ['_min', '_mean', '_max'] : ['']) cells.push(ch.name + part + (ch.unit ? `_${ch.unit}` : ''));
  if (o.markers) cells.push('marker');
  let out = (o.bom ? '\uFEFF' : '') + cells.join(d) + '\r\n';
  const offs = partOffsets(parts);
  parts.forEach((p, k) => {
    const h = p.header;
    const t0 = offs[k];
    const fromRel = fromMs - t0;
    const toRel = toMs === null ? null : toMs - t0;
    let rows: RecRecord[];
    if (h.kind === KIND_STEPS) {
      const step = h.step_ms;
      let a = fromRel <= 0 ? 0 : Math.ceil(fromRel / step);
      let e = toRel === null ? p.records.length : toRel <= 0 ? 0 : Math.ceil(toRel / step);
      a = Math.min(a, p.records.length);
      e = Math.max(Math.min(e, p.records.length), a);
      rows = p.records.slice(a, e);
    } else rows = p.records.filter((r) => r.ok && r.t_ms >= fromRel && (toRel === null || r.t_ms < toRel));
    const mine = marks
      .filter((m) => m.part === h.part && t0 + m.t_ms >= fromMs && (toMs === null || t0 + m.t_ms < toMs))
      .sort((a, b) => a.t_ms - b.t_ms || a.index - b.index);
    let mk = 0;
    rows.forEach((r, j) => {
      const last = j === rows.length - 1;
      const nextT = h.kind === KIND_STEPS ? r.t_ms + h.step_ms : last ? 0 : rows[j + 1].t_ms;
      let end = mk;
      while (end < mine.length && (last || mine[end].t_ms < nextT)) end++;
      let time: string;
      if (o.time === 'seconds') time = fmtSeconds(t0 + r.t_ms, sep);
      else if (h.start_unix_ms !== 0) time = fmtIso(h.start_unix_ms + r.t_ms, o.time === 'utc' ? 0 : o.tz_offset_min, o.time === 'utc');
      else time = '';
      const row = [time];
      h.channels.forEach((ch, c) => {
        const [mn, mx, me] = r.values[c];
        if (allValues(h)) row.push(fmtNumber(mn, ch.decimals, sep), fmtNumber(me, ch.decimals, sep), fmtNumber(mx, ch.decimals, sep));
        else row.push(fmtNumber(me, ch.decimals, sep));
      });
      out += row.join(d);
      if (o.markers) {
        out += d;
        if (end > mk) out += `"${mine.slice(mk, end).map((m) => m.text.replace(/"/g, '""')).join(' | ')}"`;
      }
      mk = end;
      out += '\r\n';
    });
  });
  return out;
}

/** rec_csv.cpp csv_file_name: <name>_<YYYY-MM-DD_HHMMSS>.csv (UTC), or <name>.csv without a
    clock; only ASCII letters, digits, - and . are kept, any other character (a UTF-8 character
    once) becomes _, runs of _ one, _ and . at the ends dropped, at most 48 bytes. */
export function csvFileName(name: string, startUnixMs: number, fallback = 'recording'): string {
  let stem = '';
  for (const ch of name) {
    if (stem.length >= NAME_MAX) break;
    if (/^[A-Za-z0-9.-]$/.test(ch)) stem += ch;
    else if (stem && !stem.endsWith('_')) stem += '_';
  }
  let s = stem.replace(/^[_.]+|[_.]+$/g, '') || fallback;
  if (startUnixMs > 0) {
    const d = new Date(startUnixMs);
    s += `_${p2(d.getUTCFullYear(), 4)}-${p2(d.getUTCMonth() + 1)}-${p2(d.getUTCDate())}_${p2(d.getUTCHours())}${p2(d.getUTCMinutes())}${p2(d.getUTCSeconds())}`;
  }
  return `${s}.csv`;
}

// ------------------------------------------------------------------ /data with buckets

type Arr = (number | null)[];
export interface DataPartOut {
  k: number;
  t0_s: number;
  start_utc: string | null;
  dt_s: number | null;
  count: number;
  bucketed: boolean;
  t?: number[];
  ch: Record<string, { min?: Arr; max?: Arr; mean?: Arr; v?: Arr }>;
}

const r6 = (x: number) => Math.round(x * 1e6) / 1e6;
const iso = (ms: number) => new Date(ms).toISOString().replace(/\.\d+Z$/, 'Z');

/**
 * GET /api/recordings/<id>/data: the parts that overlap [from, to) (seconds on the recording's
 * time line), with the chosen channels; more points than `maxPoints` (over all parts) go into
 * buckets of equal time: min of the minima, max of the maxima, mean weighted by the read counts.
 * t0_s is the time of each part's first point in the answer.
 */
export function dataAnswer(parts: RecPart[], channels: string[], fromS: number | null, toS: number | null, maxPoints: number): DataPartOut[] {
  const offs = partOffsets(parts);
  const lens = parts.map(partLengthMs);
  const from = (fromS ?? 0) * 1000;
  const total = parts.length ? offs[parts.length - 1] + lens[parts.length - 1] : 0;
  const to = toS === null ? Math.max(total, from + 1) : toS * 1000;
  // the points in range per part, to share max_points
  const sel = parts.map((p, k) => {
    const t0 = offs[k];
    if (t0 >= to || t0 + lens[k] < from) return null;
    const recs = p.records.map((r, i) => ({ r, i })).filter(({ r }) => {
      const t = t0 + r.t_ms;
      return (p.header.kind === KIND_STEPS || r.ok) && t + (p.header.kind === KIND_STEPS ? p.header.step_ms : 0) > from && t < to;
    });
    return { p, k, t0, recs };
  });
  const n = sel.reduce((a, s) => a + (s ? s.recs.length : 0), 0);
  const bucketed = n > maxPoints;
  const span = Math.max(1, to - from);
  const out: DataPartOut[] = [];
  for (const s of sel) {
    if (!s || !s.recs.length) continue;
    const h = s.p.header;
    const idx = channels.map((c) => h.channels.findIndex((x) => x.name === c));
    const first = s.recs[0].r;
    const startUtc = h.start_unix_ms ? iso(h.start_unix_ms) : null;
    if (!bucketed) {
      // every reading, not bucketed: no time step (its points carry t)
      const o: DataPartOut = { k: h.part, t0_s: r6((s.t0 + first.t_ms) / 1000), start_utc: startUtc, dt_s: h.kind === KIND_STEPS ? h.step_ms / 1000 : null, count: s.recs.length, bucketed: false, ch: {} };
      if (h.kind === KIND_READINGS) o.t = s.recs.map(({ r }) => r6((r.t_ms - first.t_ms) / 1000));
      channels.forEach((c, j) => {
        const ci = idx[j];
        if (ci < 0) return;
        const pick = (m: 0 | 1 | 2) => s.recs.map(({ r }) => (r.ok && r.count > 0 ? r.values[ci][m] : null));
        o.ch[c] = h.kind === KIND_READINGS ? { v: pick(2) } : { min: pick(0), max: pick(1), mean: pick(2) };
      });
      out.push(o);
      continue;
    }
    // buckets of equal time, the same length in every part
    // a whole number of time steps (every reading: of 100 ms)
    const unit = h.kind === KIND_STEPS ? h.step_ms : 100;
    const dt = Math.max(h.kind === KIND_STEPS ? h.step_ms : 200, Math.ceil(span / maxPoints / unit) * unit);
    const a = s.t0 + first.t_ms;
    const last = s.recs[s.recs.length - 1].r;
    const nb = Math.max(1, Math.floor((s.t0 + last.t_ms - a) / dt) + 1);
    const o: DataPartOut = { k: h.part, t0_s: r6(a / 1000), start_utc: startUtc, dt_s: dt / 1000, count: nb, bucketed: true, ch: {} };
    channels.forEach((c, j) => {
      const ci = idx[j];
      if (ci < 0) return;
      const mn: Arr = new Array(nb).fill(null);
      const mx: Arr = new Array(nb).fill(null);
      const sum = new Array(nb).fill(0);
      const cnt = new Array(nb).fill(0);
      for (const { r } of s.recs) {
        if (!r.ok || r.count === 0) continue;
        const [lo, hi, me] = r.values[ci];
        if (me === null) continue;
        const b = Math.min(nb - 1, Math.floor((s.t0 + r.t_ms - a) / dt));
        const w = r.count;
        if (lo !== null) mn[b] = mn[b] === null ? lo : Math.min(mn[b] as number, lo);
        if (hi !== null) mx[b] = mx[b] === null ? hi : Math.max(mx[b] as number, hi);
        sum[b] += me * w;
        cnt[b] += w;
      }
      o.ch[c] = { min: mn, max: mx, mean: cnt.map((k, i) => (k ? sum[i] / k : null)) };
    });
    out.push(o);
  }
  return out;
}

/** The 64 means of the first channel for the list's cover curve (null for gaps). */
export function cover(parts: RecPart[]): (number | null)[] {
  if (!parts.length) return [];
  const ch = parts[0].header.channels[0]?.name;
  if (!ch) return [];
  const d = dataAnswer(parts, [ch], null, null, 64);
  const out: (number | null)[] = [];
  for (const p of d) {
    const m = p.ch[ch];
    out.push(...((m.mean ?? m.v ?? []) as (number | null)[]).map((x) => (x === null ? null : Math.round(x * 1000) / 1000)));
  }
  // at most 64
  if (out.length <= 64) return out;
  const k = out.length / 64;
  return Array.from({ length: 64 }, (_, i) => out[Math.floor(i * k)]);
}
