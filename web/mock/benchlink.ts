/* The mock's Benchlink connection (docs/spec/api.md "Benchlink"): the settings behind GET/PUT
   /api/benchlink with the controller's checks and sentences, and a pretend connection. No hub: the
   test hook of POST /api/_mock decides what it does (benchlink_fail).

   A stand-in for the firmware (src/app/benchlink_service.cpp, src/core/bench_rules.cpp), not a copy
   of the page's checks (src/lib/benchlink.ts): the unit tests compare the two. */
import type { Benchlink, BenchlinkConnState, EventLevel } from '../src/api/types';

const CONNECT_MS = 800;
const HUB_MAX = 200;

/** core/bench_rules.cpp normalize_hub(): the address as it is stored, or why it is refused. */
function normalizeHub(typed: string): { hub: string } | { error: string } {
  if (typed === '') return { error: 'The Benchlink address is missing, such as wss://benchlink.example.com.' };
  if ([...typed].some((ch) => ch <= ' ' || ch > '~')) return { error: 'The Benchlink address may not have spaces or special characters.' };
  let scheme = 'wss://';
  let rest = typed;
  const cut = typed.indexOf('://');
  if (cut >= 0) {
    const s = typed.slice(0, cut);
    if (s === 'ws' || s === 'http') scheme = 'ws://';
    else if (s !== 'wss' && s !== 'https') return { error: 'The Benchlink address must start with wss:// or https://.' };
    rest = typed.slice(cut + 3);
  }
  if ('@?#'.split('').some((c) => rest.includes(c))) return { error: 'The Benchlink address must be only the address: the device ID and the key have their own fields.' };
  let after: string;
  if (rest[0] === '[') {
    const end = rest.indexOf(']');
    if (end < 2 || !/^[0-9A-Fa-f:.]+$/.test(rest.slice(1, end))) return { error: 'An IPv6 address must be in brackets, such as ws://[fd00::1].' };
    after = rest.slice(end + 1);
  } else {
    let k = 0;
    while (k < rest.length && /[A-Za-z0-9._-]/.test(rest[k])) k++;
    if (k === 0) return { error: 'The Benchlink address needs a host name, such as benchlink.example.com.' };
    after = rest.slice(k);
  }
  if (after[0] === ':') {
    const digits = after.slice(1).split('/')[0];
    if (!/^\d{1,6}$/.test(digits) || Number(digits) < 1 || Number(digits) > 65535) return { error: 'The port in the Benchlink address must be a number from 1 to 65535.' };
    after = after.slice(1 + digits.length);
  }
  if (after !== '' && after[0] !== '/') return { error: 'The host name in the Benchlink address may only have letters, digits, dots, - and _.' };
  while (rest.endsWith('/')) rest = rest.slice(0, -1);
  if (scheme.length + rest.length > HUB_MAX) return { error: 'The Benchlink address is longer than 200 characters.' };
  return { hub: scheme + rest };
}

function deviceError(id: string): string | null {
  const ok = id.length >= 1 && id.length <= 64 && id[0] !== '_' && id[0] !== '-' && [...id].every((c) => (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c === '_' || c === '-');
  return ok ? null : 'The device ID has 1 to 64 lowercase letters, digits, _ and -, exactly as in the Benchlink dashboard.';
}

function keyError(key: string): string | null {
  const ok = key.length >= 8 && key.length <= 128 && [...key].every((c) => c > ' ' && c <= '~');
  return ok ? null : 'The device key has 8 to 128 characters without spaces. Copy it from the Benchlink dashboard.';
}

const hostOf = (hub: string) => hub.replace(/^wss?:\/\//, '').split('/')[0];

export class MockBenchlink {
  enabled = false;
  hub = '';
  device = '';
  key = '';
  offAfterS: number | null = null;
  state: BenchlinkConnState = 'off';
  text = 'Benchlink is off.';
  sinceMs: number | null = null;
  connects = 0;
  /** test hook: why the hub cannot be reached, or null */
  fail: string | null = null;
  /** events for the device to raise */
  events: { level: EventLevel; name: string; text: string }[] = [];
  private connectAt: number | null = null;
  private failTold = false;

  view(): Benchlink {
    return {
      enabled: this.enabled,
      hub: this.hub,
      device_id: this.device,
      key_set: this.key !== '',
      off_after_s: this.offAfterS,
      status: { state: this.state, text: this.text, since_ms: this.sinceMs, connects: this.connects },
    };
  }

  connected(): boolean {
    return this.state === 'connected';
  }

  /** PUT /api/benchlink after the admin check: a sentence for 422, or null when applied. */
  put(body: unknown, tMs: number): string | null {
    if (!body || typeof body !== 'object' || Array.isArray(body)) return 'Send a JSON object.';
    const b = body as Record<string, unknown>;
    for (const k of Object.keys(b)) if (!['enabled', 'hub', 'device_id', 'key', 'off_after_s'].includes(k)) return `Unknown field "${k.slice(0, 40)}".`;
    const next = { enabled: this.enabled, hub: this.hub, device: this.device, key: this.key, off: this.offAfterS };
    if (b.enabled !== undefined) {
      if (typeof b.enabled !== 'boolean') return '"enabled" must be true or false.';
      next.enabled = b.enabled;
    }
    if (b.off_after_s === null) next.off = null;
    else if (b.off_after_s !== undefined) {
      const s = b.off_after_s;
      if (typeof s !== 'number' || !Number.isInteger(s) || s < 10 || s > 86400) return 'The time until the output is switched off must be 10 s to 24 h, or empty for never.';
      next.off = s;
    }
    for (const k of ['hub', 'device_id', 'key']) if (b[k] !== undefined && typeof b[k] !== 'string') return `"${k}" must be text.`;
    if (b.hub !== undefined) {
      next.hub = '';
      if (b.hub !== '') {
        const r = normalizeHub(b.hub as string);
        if ('error' in r) return r.error;
        next.hub = r.hub;
      }
    }
    if (b.device_id !== undefined) {
      const e = b.device_id === '' ? null : deviceError(b.device_id as string);
      if (e) return e;
      next.device = b.device_id as string;
    }
    if (next.hub !== this.hub || next.device !== this.device) next.key = '';
    if (b.key !== undefined) {
      const e = b.key === '' ? null : keyError(b.key as string);
      if (e) return e;
      next.key = b.key as string;
    }
    if (next.enabled) {
      if (!next.hub) return 'Enter the Benchlink address first, such as wss://benchlink.example.com.';
      if (!next.device) return 'Enter the device ID first, as in the Benchlink dashboard.';
      if (!next.key)
        return this.key && b.key === undefined
          ? 'Enter the device key again: the saved one belongs to the previous address or device ID.'
          : 'Enter the device key first. The Benchlink dashboard shows it once, when the device is added.';
    }
    const changed = next.enabled !== this.enabled || next.hub !== this.hub || next.device !== this.device || next.key !== this.key || next.off !== this.offAfterS;
    Object.assign(this, { enabled: next.enabled, hub: next.hub, device: next.device, key: next.key, offAfterS: next.off });
    if (!changed) return null;
    this.events.push({
      level: 'info',
      name: 'benchlink_changed',
      text: !next.enabled
        ? 'Benchlink: off.'
        : next.off === null
          ? `Benchlink: on, ${hostOf(next.hub)}. The output goes on while Benchlink is away.`
          : `Benchlink: on, ${hostOf(next.hub)}. The output goes off after ${next.off} s without Benchlink.`,
    });
    this.failTold = false;
    this.sinceMs = tMs;
    if (next.enabled) {
      this.state = 'connecting';
      this.text = `Connecting to ${hostOf(next.hub)}.`;
      this.connectAt = tMs + CONNECT_MS;
    } else {
      this.state = 'off';
      this.text = 'Benchlink is off.';
      this.connectAt = null;
    }
    return null;
  }

  /** Time passes: the pretend connection comes up, or fails by the test hook (also a running one). */
  tick(tMs: number): void {
    if (!this.enabled) return;
    if (this.connected() && !this.fail) return;
    if (this.connected()) {
      this.state = 'error';
      this.sinceMs = tMs;
      this.connectAt = tMs + CONNECT_MS;
      this.text = `No connection to ${hostOf(this.hub)}: ${this.fail}. The controller tries again by itself.`;
      this.events.push({ level: 'warning', name: 'benchlink_disconnected', text: `The connection to Benchlink was lost. ${this.text}` });
      this.failTold = true;
      return;
    }
    if (this.connectAt === null || tMs < this.connectAt) return;
    if (this.fail) {
      if (this.state !== 'error') this.sinceMs = tMs;
      this.state = 'error';
      this.text = /401|403/.test(this.fail)
        ? `${hostOf(this.hub)} refused the device ID or the key. Check both in the Benchlink dashboard (${this.fail}).`
        : `No connection to ${hostOf(this.hub)}: ${this.fail}. The controller tries again by itself.`;
      this.connectAt = tMs + 2000;
      if (!this.failTold) this.events.push({ level: 'warning', name: 'benchlink_failed', text: this.text });
      this.failTold = true;
      return;
    }
    this.state = 'connected';
    this.text = `Connected to ${hostOf(this.hub)} as ${this.device}.`;
    this.sinceMs = tMs;
    this.connects++;
    this.connectAt = null;
    this.failTold = false;
    this.events.push({ level: 'info', name: 'benchlink_connected', text: this.text });
  }
}
