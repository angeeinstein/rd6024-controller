/* The mock's recording format and CSV (web/mock/rec.ts) against the golden files of
   tools/tests/data, which the firmware's C++ writer and formatter made and tools/rec2csv.py reads:
   the same bytes for the part and marker files, the same CSV text for the same choices. */
import { describe, expect, it } from 'vitest';
import { csvFileName, CSV_DEFAULTS, decodeMarks, decodePart, encodeMarks, encodePart, exportCsv, fmtNumber, partGaps, partLengthMs, type CsvOptions } from '../mock/rec';

const FILES = import.meta.glob('../../tools/tests/data/*', { eager: true, query: '?inline', import: 'default' }) as Record<string, string>;
function bytes(name: string): Uint8Array {
  const url = FILES[`../../tools/tests/data/${name}`];
  const bin = atob(url.slice(url.indexOf(',') + 1));
  return Uint8Array.from(bin, (c) => c.charCodeAt(0));
}
const utf8 = (s: string) => new TextEncoder().encode(s);
const opts = (o: Partial<CsvOptions>): CsvOptions => ({ ...CSV_DEFAULTS, ...o });

describe('the recording format in the mock', () => {
  it('decodes the golden part and marker files and encodes them back to the same bytes', () => {
    for (const f of ['sample.rec', 'sample_r1.rec']) {
      const b = bytes(f);
      const p = decodePart(b);
      expect(encodePart(p), f).toEqual(b);
    }
    const p = decodePart(bytes('sample.rec'));
    expect(p.header.channels.map((c) => [c.name, c.decimals, c.unit])).toEqual([
      ['out1.v', 3, 'V'],
      ['out1.i', 4, 'A'],
      ['temp.ext', 1, '°C'],
    ]);
    expect(p.records.map((r) => r.count)).toEqual([5, 5, 5, 0, 5, 5]);
    expect(partGaps(p)).toEqual([1, 1000]);
    expect(partLengthMs(p)).toBe(6000);
    const r1 = decodePart(bytes('sample_r1.rec'));
    expect(partGaps(r1)).toEqual([1, 1600]);
    expect(partLengthMs(r1)).toBe(3420);
    const m = bytes('sample_marks.bin');
    const marks = decodeMarks(m);
    expect(marks.length).toBe(5);
    expect(marks[1].text).toBe('The supply does not answer.');
    expect(encodeMarks(marks)).toEqual(m);
  });

  it('makes the same CSV as the firmware and rec2csv for the same choices', () => {
    const p = decodePart(bytes('sample.rec'));
    const marks = decodeMarks(bytes('sample_marks.bin'));
    expect(utf8(exportCsv([p], marks, opts({ bom: false })))).toEqual(bytes('sample_expected.csv'));
    expect(utf8(exportCsv([p], marks, opts({})))).toEqual(bytes('sample_expected_bom.csv'));
    expect(utf8(exportCsv([p], marks, opts({ delimiter: 'semicolon', decimal: 'comma', time: 'local', tz_offset_min: 60, values: 'all', bom: false })))).toEqual(bytes('sample_expected_all.csv'));
    const r1 = decodePart(bytes('sample_r1.rec'));
    expect(utf8(exportCsv([r1], [], opts({ delimiter: 'tab', time: 'seconds', values: 'all', markers: false, bom: false })))).toEqual(bytes('sample_r1_expected.csv'));
  });

  it('rounds half away from zero, names the file as the firmware', () => {
    expect(fmtNumber(1.0005, 3, '.')).toBe('1.001');
    expect(fmtNumber(-1.25, 1, ',')).toBe('-1,3');
    expect(fmtNumber(null, 2, '.')).toBe('');
    expect(fmtNumber(0.5, 0, '.')).toBe('1');
    expect(csvFileName('Bürotest: 5 A', Date.parse('2026-12-20T14:03:00Z'))).toBe('B_rotest_5_A_2026-12-20_140300.csv');
    expect(csvFileName('***', 0)).toBe('recording.csv');
    expect(csvFileName('.hidden_', 0)).toBe('hidden.csv');
  });
});
