/* Settings › Benchlink: the page's checks (src/lib/benchlink.ts) against the mock's own (the vectors of
   test_host/test_bench_rules.cpp), the lines pasted from the dashboard, and the mock's API: the key
   never sent back, a key dropped with another address, the connection, its events and state. */
import { describe, expect, it } from 'vitest';
import { ADMIN_PIN, MockDevice } from '../mock/device';
import type { Benchlink, DevEvent, Status, WsServerMsg } from '../src/api/types';
import { deviceProblem, keyProblem, normalizeHub, offAfterText, pairInput, parseKeyLines } from '../src/lib/benchlink';

const KEY = 'k'.repeat(43); // made up
const SECRET = 'Ab3-_x' + 'Q'.repeat(16); // made up

function device() {
  let t = 1_000_000;
  const d = new MockDevice({ now: () => t });
  const call = (method: string, path: string, body?: unknown, cookie?: string) => d.handle({ method, path, query: {}, body, cookie, csrf: true });
  const cookie = (call('POST', '/api/admin/unlock', { pin: ADMIN_PIN }).headers?.['Set-Cookie'] ?? '').split(';')[0];
  const view = () => (call('GET', '/api/benchlink').body as { benchlink: Benchlink }).benchlink;
  const put = (body: unknown) => call('PUT', '/api/benchlink', body, cookie);
  const hook = (body: unknown) => call('POST', '/api/_mock', body, cookie);
  const events = (): DevEvent[] =>
    d
      .drain()
      .filter((m): m is Extract<WsServerMsg, { type: 'event' }> => m.type === 'event')
      .map((m) => m.event);
  const advance = (ms: number) => {
    t += ms;
    d.tick();
  };
  d.drain();
  return { call, view, put, hook, events, advance };
}

const errorOf = (r: { body?: unknown }) => (r.body as { error: string }).error;

describe('benchlink: the checks', () => {
  const good: [string, string][] = [
    ['benchlink.example.com', 'wss://benchlink.example.com'],
    ['https://benchlink.example.com/', 'wss://benchlink.example.com'],
    ['wss://benchlink.example.com:8443', 'wss://benchlink.example.com:8443'],
    ['https://example.com/bench/', 'wss://example.com/bench'],
    ['http://192.168.1.20:8799', 'ws://192.168.1.20:8799'],
    ['ws://[fd00::1]:8799', 'ws://[fd00::1]:8799'],
  ];
  const bad = ['', 'my hub', 'mqtt://host', 'wss://', 'wss://a:key@host', 'wss://host?key=1', 'wss://host#x', 'wss://host:0', 'wss://host:65536', 'wss://host:', 'wss://host:80x', 'ws://[fd00::1', 'ws://[]', 'wss://host,x', 'wss://hö.example', `wss://${'a'.repeat(200)}`];

  it('takes the same addresses as the controller, and stores them the same way', () => {
    const { put, view } = device();
    for (const [typed, stored] of good) {
      expect(normalizeHub(typed)).toMatchObject({ hub: stored });
      expect(put({ hub: typed }).status, typed).toBe(200);
      expect(view().hub).toBe(stored);
    }
    expect(normalizeHub('http://x')).toMatchObject({ plain: true });
    expect(normalizeHub('https://x')).toMatchObject({ plain: false });
  });

  it('refuses the same addresses with the same sentence', () => {
    const { put } = device();
    for (const typed of bad) {
      const mine = normalizeHub(typed);
      expect('error' in mine, typed).toBe(true);
      // "" is allowed while Benchlink is off
      const r = typed === '' ? put({ enabled: true }) : put({ hub: typed });
      expect(r.status, typed).toBe(422);
      if (typed !== '') expect(errorOf(r)).toBe((mine as { error: string }).error);
    }
  });

  it('checks the device ID and the key as the controller does', () => {
    const { put } = device();
    for (const id of ['psu-rd6024', 'a', '1_x', 'a'.repeat(64)]) {
      expect(deviceProblem(id)).toBeNull();
      expect(put({ device_id: id }).status, id).toBe(200);
    }
    for (const id of ['PSU', '-a', '_a', 'a b', 'ä', 'a'.repeat(65)]) expect(errorOf(put({ device_id: id })), id).toBe(deviceProblem(id));
    expect(put({ key: KEY }).status).toBe(200);
    for (const key of ['short', 'with space', 'k'.repeat(129)]) expect(errorOf(put({ key }))).toBe(keyProblem(key));
  });

  it('reads the lines the dashboard copies, and nothing else', () => {
    const lines = ['static const char* HUB_URL = "wss://benchlink.example.com";', 'static const char* DEVICE_ID = "psu-rd6024";', `static const char* DEVICE_KEY = "${KEY}";`];
    expect(parseKeyLines(lines.join('\n'))).toEqual({ hub: 'wss://benchlink.example.com', device_id: 'psu-rd6024', key: KEY });
    expect(parseKeyLines(lines.join('\r\n'))).not.toBeNull();
    expect(parseKeyLines(lines.slice(0, 2).join('\n'))).toBeNull();
    expect(parseKeyLines(KEY)).toBeNull();
    expect(parseKeyLines('')).toBeNull();
  });

  it('tells a pairing link from a code', () => {
    const link = `https://benchlink.example.com/device/connect/pair#${SECRET}`;
    expect(pairInput(` ${link}\n`)).toEqual({ kind: 'link', link });
    expect(pairInput(`benchlink://pair?hub=wss%3A%2F%2Fbenchlink.example.com&t=${SECRET}`).kind).toBe('link');
    for (const t of ['12345678', '1234 5678', ' 1234-5678 ']) expect(pairInput(t)).toEqual({ kind: 'code', code: '12345678' });
    expect(pairInput('1234 5').kind).toBe('partial');
    expect(pairInput('  ').kind).toBe('empty');
    for (const t of ['123456789', 'hello', 'https://benchlink.example.com', link.slice(0, -3), KEY]) expect(pairInput(t).kind, t).toBe('other');
  });

  it('says a time in words', () => {
    expect([10, 60, 90, 300, 3600, 86400].map(offAfterText)).toEqual(['10 seconds', '1 minute', '90 seconds', '5 minutes', '1 hour', '24 hours']);
  });
});

describe('mock: Benchlink', () => {
  const set = { enabled: true, hub: 'https://benchlink.example.com/', device_id: 'psu-rd6024', key: KEY };

  it('starts off, and needs admin for a change', () => {
    const { view, call } = device();
    expect(view()).toEqual({ enabled: false, hub: '', device_id: '', key_set: false, off_after_s: null, status: { state: 'off', text: 'Benchlink is off.', since_ms: null, connects: 0 }, pair: { state: 'none', text: '', again: false } });
    expect(call('PUT', '/api/benchlink', set).status).toBe(401);
    expect(view().enabled).toBe(false);
  });

  it('pairs with a link or a code, once at a time, and keeps the connection when it fails', () => {
    const { call, view, put, hook, advance } = device();
    const cookie = (call('POST', '/api/admin/unlock', { pin: ADMIN_PIN }).headers?.['Set-Cookie'] ?? '').split(';')[0];
    const pair = (body: unknown) => call('POST', '/api/benchlink/pair', body, cookie);
    const link = `https://benchlink.example.com/device/connect/pair#${SECRET}`;
    expect(call('POST', '/api/benchlink/pair', { link }).status).toBe(401);
    for (const [body, part] of [[{}, 'Send either'], [{ link, code: '1' }, 'Send either'], [{ code: '1234' }, '8 digits'], [{ code: '1234 5678' }, 'address'], [{ code: '12345678', hub: 'a b' }, 'spaces'], [{ link, key: KEY }, 'Unknown field']] as const) {
      const r = pair(body);
      expect(r.status).toBe(422);
      expect(errorOf(r)).toContain(part);
    }
    const r = pair({ link });
    expect(r.status).toBe(202);
    expect(view().pair?.state).toBe('running');
    expect(pair({ link }).status).toBe(409);
    expect(put({ enabled: false }).status).toBe(409);
    advance(1000);
    expect(view()).toMatchObject({ enabled: true, hub: 'wss://benchlink.example.com', device_id: 'rd6024', key_set: true, pair: { state: 'done', text: 'Paired with benchlink.example.com as rd6024.' } });
    expect(JSON.stringify([r.body, view(), call('GET', '/api/config').body])).not.toContain(SECRET);
    expect(pair({ link: '' }).status).toBe(422);
    expect(pair({ link: `benchlink://pair?hub=wss%3A%2F%2Fbenchlink.example.com&t=${SECRET}` }).status).toBe(202);
    advance(1000);
    expect(view()).toMatchObject({ hub: 'wss://benchlink.example.com', device_id: 'rd6024-2', pair: { state: 'done' } });
    for (const [end, again] of [['refused', false], ['unreachable', true], ['nvs', false]] as const) {
      hook({ benchlink_pair: end });
      expect(pair({ code: '1234 5678', hub: 'other.example.com' }).status).toBe(202);
      advance(1000);
      expect(view()).toMatchObject({ hub: 'wss://benchlink.example.com', device_id: 'rd6024-2', key_set: true, pair: { state: 'failed', again } });
    }
  });

  it('connects, never sends the key back, and says it in the state and as an event', () => {
    const { put, view, advance, events, call } = device();
    const r = put(set);
    expect(r.status).toBe(200);
    expect(JSON.stringify(r.body)).not.toContain(KEY);
    expect(view().status.state).toBe('connecting');
    advance(1000);
    expect(view()).toMatchObject({ key_set: true, status: { state: 'connected', text: 'Connected to benchlink.example.com as psu-rd6024.', connects: 1 } });
    expect(events().map((e) => e.name)).toEqual(expect.arrayContaining(['benchlink_changed', 'benchlink_connected']));
    expect((call('GET', '/api/status').body as Status).benchlink).toEqual({ enabled: true, connected: true });
    expect(JSON.stringify(call('GET', '/api/config').body)).not.toContain(KEY);
  });

  it('drops the key with another address or device ID', () => {
    const { put, view } = device();
    put({ ...set, enabled: false });
    expect(errorOf(put({ enabled: true, device_id: 'psu-2' }))).toBe('Enter the device key again: the saved one belongs to the previous address or device ID.');
    expect(view()).toMatchObject({ device_id: 'psu-rd6024', key_set: true }); // nothing changed
    expect(put({ device_id: 'psu-2' }).status).toBe(200);
    expect(view().key_set).toBe(false);
    // the same address written another way keeps it
    put({ ...set, enabled: false });
    expect(put({ enabled: true, hub: 'wss://benchlink.example.com' }).status).toBe(200);
    expect(view().key_set).toBe(true);
  });

  it('says what is missing before it can be switched on, and forgets everything', () => {
    const { put, view } = device();
    expect(errorOf(put({ enabled: true }))).toBe('Enter the Benchlink address first, such as wss://benchlink.example.com.');
    expect(errorOf(put({ enabled: true, hub: 'x.example' }))).toBe('Enter the device ID first, as in the Benchlink dashboard.');
    expect(errorOf(put({ enabled: true, hub: 'x.example', device_id: 'a' }))).toBe('Enter the device key first. The Benchlink dashboard shows it once, when the device is added.');
    put(set);
    expect(put({ enabled: false, hub: '', device_id: '', key: '' }).status).toBe(200);
    expect(view()).toMatchObject({ enabled: false, hub: '', device_id: '', key_set: false, status: { state: 'off' } });
  });

  it('takes a time of 10 s to 24 h, or null for never', () => {
    const { put, view } = device();
    for (const s of [0, 9, 86401, 12.5, '60', true]) expect(put({ off_after_s: s }).status, String(s)).toBe(422);
    expect(put({ off_after_s: 60 }).status).toBe(200);
    expect(view().off_after_s).toBe(60);
    expect(put({ off_after_s: null }).status).toBe(200);
    expect(view().off_after_s).toBeNull();
    expect(errorOf(put({ colour: 1 }))).toBe('Unknown field "colour".');
  });

  it('tells a failure and a lost connection once', () => {
    const { put, hook, view, advance, events } = device();
    hook({ benchlink_fail: 'HTTP 401' });
    put(set);
    for (let k = 0; k < 5; k++) advance(2500);
    expect(view().status).toMatchObject({ state: 'error', text: 'benchlink.example.com refused the device ID or the key. Check both in the Benchlink dashboard (HTTP 401).' });
    expect(events().filter((e) => e.name === 'benchlink_failed')).toHaveLength(1);
    hook({ benchlink_fail: null });
    advance(2500);
    expect(view().status.state).toBe('connected');
    hook({ benchlink_fail: 'the hub closed the connection' });
    for (let k = 0; k < 3; k++) advance(2500);
    expect(events().filter((e) => /benchlink_(failed|disconnected)/.test(e.name)).map((e) => e.name)).toEqual(['benchlink_disconnected']);
  });
});
