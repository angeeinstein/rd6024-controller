import { describe, expect, it } from 'vitest';
// the same file is read by test_host/test_tz_rule.cpp, which checks the firmware against the offsets
import golden from '../../test_host/data/zones.txt?raw';
import { allZones, browserZone, zoneOffset, zoneRule } from '../src/lib/zone';

const NOW = Date.UTC(2026, 11, 22);
const ZONES = ['UTC', 'Europe/Vienna', 'Europe/London', 'Europe/Dublin', 'America/New_York', 'America/Los_Angeles', 'America/St_Johns', 'America/Santiago', 'America/Phoenix', 'Asia/Kolkata', 'Asia/Kathmandu', 'Asia/Tokyo', 'Asia/Jerusalem', 'Australia/Sydney', 'Australia/Lord_Howe', 'Pacific/Auckland', 'Pacific/Chatham', 'America/Havana'];

/** Every 9 days and 5 hours for 4 years, and one second around every change. */
function samples(zone: string): number[] {
  const out: number[] = [];
  let off: number | null = null;
  for (let t = Date.UTC(2026, 0, 1); t < Date.UTC(2030, 0, 1); t += 1800_000) {
    const o = zoneOffset(zone, t);
    if (off !== null && o !== off) out.push(t - 1000, t);
    off = o;
  }
  for (let t = Date.UTC(2026, 0, 1); t < Date.UTC(2030, 0, 1); t += 221 * 3600_000) out.push(t);
  return [...new Set(out)].sort((a, b) => a - b);
}

export function goldenText(): string {
  const lines = ['# Time zones: name, rule (web/src/lib/zone.ts), then unix seconds:offset seconds (goldenText() in web/test/zone.test.ts)'];
  for (const z of ZONES) lines.push(`${z} ${zoneRule(z, NOW).tz} ${samples(z).map((t) => `${t / 1000}:${zoneOffset(z, t) / 1000}`).join(' ')}`);
  return `${lines.join('\n')}\n`;
}

describe('time zones', () => {
  it('turns a zone into a rule with its daylight saving time', () => {
    expect(zoneRule('Europe/Vienna', NOW)).toEqual({ tz: 'STD-1DST,M3.5.0,M10.5.0/3', exact: true });
    expect(zoneRule('America/New_York', NOW)).toEqual({ tz: 'STD5DST,M3.2.0,M11.1.0', exact: true });
    expect(zoneRule('Asia/Kolkata', NOW)).toEqual({ tz: 'STD-5:30', exact: true });
    expect(zoneRule('UTC', NOW)).toEqual({ tz: 'STD0', exact: true });
  });

  it('says when a zone has no yearly rule', () => {
    expect(zoneRule('Africa/Casablanca', NOW).exact).toBe(false);
  });

  it('gives every zone a rule the controller takes', () => {
    // one form for all of them, checked by tz_parse() in the firmware; most of them exact
    const rules = allZones().map((z) => zoneRule(z, NOW));
    const form = /^STD-?\d{1,2}(:\d\d(:\d\d)?)?(DST(-?\d{1,2}(:\d\d)?)?(,M\d{1,2}\.[1-5]\.[0-6](\/-?\d{1,3}(:\d\d)?)?){2})?$/;
    for (const r of rules) expect(r.tz).toMatch(form);
    expect(Math.max(...rules.map((r) => r.tz.length))).toBeLessThan(64);
    expect(rules.filter((r) => !r.exact).length).toBeLessThan(10);
  }, 60_000);

  it('matches the golden file the firmware is tested with', () => {
    expect(goldenText()).toBe(golden);
  }, 30_000);

  it('knows this browser’s zone', () => {
    expect(allZones([browserZone()])).toContain(browserZone());
  });
});
