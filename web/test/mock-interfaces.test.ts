/* The mock's instrument interfaces follow docs/spec/api.md "Instrument interfaces": GET and PUT
   /api/interfaces (admin, 401, 422 with a sentence, the modes), "remote" in the state and the
   status, the events, and the fake clients of the test hook. */
import { describe, expect, it } from 'vitest';
import { ADMIN_PIN, MockDevice } from '../mock/device';
import type { DevEvent, Interfaces, WsServerMsg } from '../src/api/types';
import { allowEntryProblem } from '../src/lib/interfaces';

function device() {
  let t = 1_000_000;
  const d = new MockDevice({ now: () => t });
  const call = (method: string, path: string, body?: unknown, cookie?: string) => d.handle({ method, path, query: {}, body, cookie, csrf: true });
  const cookie = (call('POST', '/api/admin/unlock', { pin: ADMIN_PIN }).headers?.['Set-Cookie'] ?? '').split(';')[0];
  const get = () => (call('GET', '/api/interfaces').body as { interfaces: Interfaces }).interfaces;
  const put = (body: unknown) => call('PUT', '/api/interfaces', body, cookie);
  const events = (): DevEvent[] =>
    d
      .drain()
      .filter((m): m is Extract<WsServerMsg, { type: 'event' }> => m.type === 'event')
      .map((m) => m.event);
  d.drain();
  return { d, call, cookie, get, put, events, advance: (ms: number) => (t += ms) };
}

const errorOf = (r: { body?: unknown }) => (r.body as { error: string }).error;

describe('mock: instrument interfaces', () => {
  it('starts with everything off, the fixed ports, no clients and an empty allow list', () => {
    const { get, d } = device();
    expect(get()).toEqual({
      scpi: { mode: 'off', vxi11: true, port: 5025, vxi11_port: 9009, clients: [] },
      modbus_tcp: { mode: 'off', port: 502, clients: [] },
      rtu_bridge: { mode: 'off', port: 8899, clients: [] },
      allow: [],
      errors: 0,
    });
    expect(d.state().remote).toEqual({ clients: 0 });
    expect(d.status(false).remote).toEqual({ clients: 0 });
  });

  it('needs the admin PIN to change anything (401 with a sentence); reading needs nothing', () => {
    const { call, get } = device();
    const r = call('PUT', '/api/interfaces', { scpi: { mode: 'read' } });
    expect(r.status).toBe(401);
    expect(errorOf(r)).toBe('Changing the instrument interfaces needs the admin PIN.');
    expect(get().scpi.mode).toBe('off');
    expect(call('GET', '/api/interfaces').status).toBe(200);
  });

  it('PUT is partial: each mode on its own, VXI-11, the allow list; answers the whole view', () => {
    const { put, get } = device();
    const r = put({ scpi: { mode: 'read' } });
    expect(r.status).toBe(200);
    expect((r.body as { interfaces: Interfaces }).interfaces.scpi.mode).toBe('read');
    expect(put({ modbus_tcp: { mode: 'control' }, rtu_bridge: { mode: 'read' } }).status).toBe(200);
    expect(put({ scpi: { vxi11: false } }).status).toBe(200);
    expect(put({ allow: ['192.168.1.0/24', ' 10.0.0.5/32 '] }).status).toBe(200);
    const v = get();
    expect([v.scpi.mode, v.modbus_tcp.mode, v.rtu_bridge.mode]).toEqual(['read', 'control', 'read']);
    expect(v.scpi.vxi11).toBe(false);
    expect(v.allow).toEqual(['192.168.1.0/24', '10.0.0.5']);
    expect(put({ allow: [] }).status).toBe(200);
    expect(get().allow).toEqual([]);
  });

  it('refuses a bad body with 422 and a sentence, and changes nothing', () => {
    const { put, get } = device();
    const cases: [unknown, RegExp][] = [
      [{ scpi: { mode: 'on' } }, /“on” is not a mode for SCPI: use "off", "read" or "control"\./],
      [{ modbus_tcp: { mode: 1 } }, /is not a mode for Modbus TCP/],
      [{ scpi: { vxi11: 'yes' } }, /"vxi11" must be true or false/],
      [{ modbus_tcp: { vxi11: true } }, /The field "modbus_tcp.vxi11" is not known/],
      [{ telnet: { mode: 'read' } }, /The field "telnet" is not known/],
      [{ scpi: 'read' }, /"scpi" must be an object/],
      [{ allow: '192.168.1.0/24' }, /"allow" must be a list/],
      [{ allow: ['192.168.1.20/24'] }, /is not an IPv4 address .* or network/],
      [{ allow: ['rd6024.local'] }, /is not an IPv4 address/],
      [{ allow: ['10.0.0.5', '10.0.0.5'] }, /twice/],
      [{ allow: Array.from({ length: 9 }, (_, k) => `10.0.0.${k}`) }, /At most 8 allowed clients; this list has 9\./],
      [[1, 2], /The body must be an object/],
    ];
    for (const [body, re] of cases) {
      const r = put(body);
      expect(r.status, JSON.stringify(body)).toBe(422);
      expect(errorOf(r)).toMatch(re);
    }
    // a good part next to a bad one: nothing is applied
    expect(put({ scpi: { mode: 'control' }, allow: ['x'] }).status).toBe(422);
    expect(get().scpi.mode).toBe('off');
  });

  it('agrees with the UI check on which entries are good (two implementations)', () => {
    const { put } = device();
    for (const e of ['192.168.1.20', '10.0.0.0/8', '0.0.0.0/0', '255.255.255.255/32', '192.168.1.20/24', '010.0.0.1', '1.2.3.4/33', '1.2.3', 'fe80::1', '256.0.0.0', '1.2.3.4/']) {
      const ui = allowEntryProblem(e) === null;
      expect(put({ allow: [e] }).status === 200, e).toBe(ui);
    }
  });

  it('fake clients: connect and disconnect with events, the count in state and status', () => {
    const { call, put, get, d, events, advance } = device();
    // an interface that is off takes no client
    let r = call('POST', '/api/_mock', { remote_clients: [{ interface: 'scpi', address: '192.168.1.20' }] });
    expect(r.status).toBe(409);
    expect(errorOf(r)).toBe('SCPI is off: no client can connect.');
    put({ scpi: { mode: 'read' }, modbus_tcp: { mode: 'control' } });
    events();
    advance(5000);
    r = call('POST', '/api/_mock', {
      remote_clients: [
        { interface: 'scpi', address: '192.168.1.20', via: 'socket' },
        { interface: 'modbus_tcp', address: '192.168.1.30' },
      ],
    });
    expect(r.status).toBe(200);
    expect(events().map((e) => [e.name, e.level, e.text])).toEqual([
      ['remote_connected', 'info', 'SCPI client 192.168.1.20 connected (raw socket).'],
      ['remote_connected', 'info', 'Modbus TCP client 192.168.1.30 connected.'],
    ]);
    expect(d.state().remote).toEqual({ clients: 2 });
    expect(d.status(false).remote).toEqual({ clients: 2 });
    // since_ms always (ms since boot), since_utc null while the clock is not set
    expect(get().scpi.clients).toEqual([{ address: '192.168.1.20', since_ms: 5000, since_utc: null, via: 'socket' }]);
    expect(get().modbus_tcp.clients).toEqual([{ address: '192.168.1.30', since_ms: 5000, since_utc: null }]);
    // the same list again changes nothing; a shorter one disconnects
    call('POST', '/api/_mock', { remote_clients: [{ interface: 'scpi', address: '192.168.1.20', via: 'socket' }, { interface: 'modbus_tcp', address: '192.168.1.30' }] });
    expect(events()).toEqual([]);
    call('POST', '/api/_mock', { remote_clients: [{ interface: 'scpi', address: '192.168.1.20', via: 'socket' }] });
    expect(events().map((e) => e.text)).toEqual(['Modbus TCP client 192.168.1.30 disconnected: it closed the connection.']);
    expect(d.state().remote).toEqual({ clients: 1 });
  });

  it('switching an interface off disconnects its clients', () => {
    const { call, put, get, d, events } = device();
    put({ scpi: { mode: 'control' } });
    call('POST', '/api/_mock', { remote_clients: [{ interface: 'scpi', address: '10.0.0.5', via: 'vxi11' }] });
    events();
    put({ scpi: { vxi11: false } });
    expect(events().map((e) => e.text)).toEqual(['VXI-11: on → off.', 'SCPI client 10.0.0.5 disconnected: VXI-11 was switched off.']);
    call('POST', '/api/_mock', { remote_clients: [{ interface: 'scpi', address: '10.0.0.5' }] });
    events();
    put({ scpi: { mode: 'off' } });
    expect(events().map((e) => e.name)).toEqual(['interfaces_changed', 'remote_disconnected']);
    expect(get().scpi.clients).toEqual([]);
    expect(d.state().remote).toEqual({ clients: 0 });
  });

  it('a client outside the allow list is refused (a warning at most once a minute)', () => {
    const { call, put, get, events, advance } = device();
    put({ rtu_bridge: { mode: 'read' }, allow: ['192.168.1.0/24'] });
    events();
    call('POST', '/api/_mock', { remote_clients: [{ interface: 'rtu_bridge', address: '10.0.0.9' }] });
    expect(events().map((e) => [e.name, e.level, e.text])).toEqual([['remote_refused', 'warning', '10.0.0.9 tried to connect to RTU bridge but is not in the allowed clients; it was disconnected.']]);
    expect(get().rtu_bridge.clients).toEqual([]);
    call('POST', '/api/_mock', { remote_clients: [] });
    call('POST', '/api/_mock', { remote_clients: [{ interface: 'rtu_bridge', address: '10.0.0.9' }] });
    expect(events()).toEqual([]);
    advance(60_000);
    call('POST', '/api/_mock', { remote_clients: [{ interface: 'rtu_bridge', address: '10.0.0.8' }] });
    expect(events().map((e) => e.name)).toEqual(['remote_refused']);
    // the bridge takes one client at a time
    const r = call('POST', '/api/_mock', {
      remote_clients: [
        { interface: 'rtu_bridge', address: '192.168.1.2' },
        { interface: 'rtu_bridge', address: '192.168.1.3' },
      ],
    });
    expect(r.status).toBe(409);
    expect(errorOf(r)).toBe('RTU bridge takes at most 1 client at a time.');
    // a new list disconnects clients it no longer allows
    call('POST', '/api/_mock', { remote_clients: [{ interface: 'rtu_bridge', address: '192.168.1.2' }] });
    events();
    put({ allow: ['192.168.2.0/24'] });
    expect(events().map((e) => e.text)).toEqual(['allow list: 1 entry.', 'RTU bridge client 192.168.1.2 disconnected: it is not in the allowed clients.']);
  });

  it('every change raises interfaces_changed (info) saying what changed; no change, no event', () => {
    const { put, events } = device();
    put({ scpi: { mode: 'read' } });
    expect(events().map((e) => [e.name, e.level, e.text])).toEqual([['interfaces_changed', 'info', 'SCPI: off → read only.']]);
    put({ scpi: { mode: 'control' }, modbus_tcp: { mode: 'read' }, allow: ['192.168.1.0/24', '10.0.0.5'] });
    expect(events().map((e) => e.text)).toEqual(['SCPI: read only → control; Modbus TCP: off → read only; allow list: 2 entries.']);
    put({ allow: [] });
    expect(events().map((e) => e.text)).toEqual(['allow list: empty (any address).']);
    put({ scpi: { mode: 'control' }, allow: [] });
    expect(events()).toEqual([]);
    // a refused change raises nothing
    put({ rtu_bridge: { mode: 'on' } });
    expect(events()).toEqual([]);
  });

  it('the refused-requests count and the reset hook', () => {
    const { call, put, get } = device();
    call('POST', '/api/_mock', { remote_errors: 3 });
    expect(get().errors).toBe(3);
    put({ scpi: { mode: 'control' }, allow: ['10.0.0.5'] });
    call('POST', '/api/_mock', { interfaces_reset: true });
    const v = get();
    expect([v.scpi.mode, v.modbus_tcp.mode, v.rtu_bridge.mode, v.allow, v.errors]).toEqual(['off', 'off', 'off', [], 0]);
  });

  it('a restart drops the clients and keeps the settings', () => {
    const { call, put, get, d, advance } = device();
    put({ scpi: { mode: 'read' } });
    call('POST', '/api/_mock', { remote_clients: [{ interface: 'scpi', address: '10.0.0.5' }] });
    call('POST', '/api/_mock', { reboot: true });
    d.tick();
    advance(5000);
    d.tick();
    expect(get().scpi.mode).toBe('read');
    expect(get().scpi.clients).toEqual([]);
    expect(d.state().remote).toEqual({ clients: 0 });
  });
});
