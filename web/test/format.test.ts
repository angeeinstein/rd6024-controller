import { describe, expect, it } from 'vitest';
import { DASH, fmt, fmtDuration, fmtU, fmtUtcClock, powerDigits, roundTo, rssiBars, stepDigits } from '../src/lib/format';
import { modelInfo } from '../src/lib/models';

describe('format', () => {
  it('shows missing data as a dash, never as 0', () => {
    expect(fmt(null)).toBe(DASH);
    expect(fmt(undefined)).toBe(DASH);
    expect(fmt(NaN)).toBe(DASH);
    expect(fmtU(null, 'V')).toBe(DASH);
    expect(fmt(0)).toBe('0.00');
  });
  it('formats with fixed decimals and no negative zero', () => {
    expect(fmt(12.345, 2)).toBe('12.35');
    expect(fmt(-0.001, 2)).toBe('0.00');
    expect(fmt(-1.5, 1)).toBe('-1.5');
    expect(fmtU(5, 'V', 1)).toBe('5.0 V');
  });
  it('uses fewer decimals for large powers', () => {
    expect(powerDigits(99.99)).toBe(2);
    expect(powerDigits(150)).toBe(1);
    expect(powerDigits(null)).toBe(2);
  });
  it('rounds to a step without float noise', () => {
    expect(roundTo(0.1 + 0.2, 0.01)).toBe(0.3);
    expect(roundTo(12.345, 0.1)).toBe(12.3);
    expect(stepDigits(0.01)).toBe(2);
    expect(stepDigits(1)).toBe(0);
    expect(stepDigits(0.5)).toBe(1);
  });
  it('maps RSSI to bars', () => {
    expect(rssiBars(-50)).toBe(4);
    expect(rssiBars(-60)).toBe(3);
    expect(rssiBars(-70)).toBe(2);
    expect(rssiBars(-80)).toBe(1);
    expect(rssiBars(-95)).toBe(0);
    expect(rssiBars(null)).toBe(0);
  });
  it('says durations in plain words', () => {
    expect(fmtDuration(42)).toBe('42 s');
    expect(fmtDuration(600)).toBe('10 min');
    expect(fmtDuration(3 * 3600 + 5 * 60)).toBe('3 h 5 min');
    expect(fmtDuration(50 * 3600)).toBe('2 d 2 h');
    expect(fmtDuration(null)).toBe(DASH);
  });
  it('shows the UTC clock', () => {
    expect(fmtUtcClock('2026-12-18T10:04:07Z')).toBe('10:04 UTC');
    expect(fmtUtcClock('2026-12-18T10:04:07Z', true)).toBe('10:04:07 UTC');
    expect(fmtUtcClock(null)).toBe(DASH);
  });
  it('knows the RD60xx models, with the RD6024 as the default', () => {
    expect(modelInfo('RD6006').i_dig).toBe(3);
    expect(modelInfo('rd6024').i_max).toBe(24);
    expect(modelInfo('RD6012-W').i_max).toBe(12);
    expect(modelInfo(null).p_max).toBe(1440);
    expect(modelInfo('XYZ').v_max).toBe(60);
  });
});
