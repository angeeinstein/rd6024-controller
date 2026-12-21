/* The instrument interfaces' rules in the UI (src/lib/interfaces.ts): the allowed-clients list as
   api.md describes it (IPv4 addresses or CIDR networks, at most 8), the address strings for the
   tools, and the names the controller can be reached by. */
import { describe, expect, it } from 'vitest';
import { addressLines, ALLOW_MAX, allowed, allowEntryProblem, allowListProblem, clientSinceText, hostChoices, MODE_TEXT, normalizeAllow } from '../src/lib/interfaces';
import { applyStatus, selectRemote, useApp } from '../src/store/app';
import type { Status, SupplyState } from '../src/api/types';

describe('allowed-clients entries', () => {
  it.each(['192.168.1.20', '10.0.0.5', '0.0.0.0', '255.255.255.255', '192.168.1.0/24', '10.0.0.0/8', '172.16.0.0/12', '0.0.0.0/0', '192.168.1.20/32', '192.168.1.128/25', ' 192.168.1.0/24 '])('accepts %s', (e) => {
    expect(allowEntryProblem(e)).toBeNull();
  });

  it.each([
    ['', /empty/],
    ['   ', /empty/],
    ['rd6024.local', /not an IPv4 address or network/],
    ['192.168.1', /not an IPv4 address or network/],
    ['192.168.1.1.1', /not an IPv4 address or network/],
    ['192.168.1.256', /each of the four numbers is 0 to 255/],
    ['300.1.1.1/8', /each of the four numbers is 0 to 255/],
    ['010.0.0.5', /without leading zeros/],
    ['192.168.1.-1', /not an IPv4 address or network/],
    ['192.168.1.0/33', /0 to 32/],
    ['192.168.1.0/', /0 to 32/],
    ['192.168.1.0/024', /0 to 32/],
    ['192.168.1.0/a', /0 to 32/],
    ['192.168.1.0/24/1', /0 to 32/],
    ['fe80::1', /IPv6/],
    ['::1/128', /IPv6/],
    ['192.168.1.0 /24', /not an IPv4 address or network/],
  ])('refuses %j', (e, re) => {
    expect(allowEntryProblem(e)).toMatch(re);
  });

  it('names the network when the address is not its first one', () => {
    expect(allowEntryProblem('192.168.1.20/24')).toBe('“192.168.1.20/24” is not the start of its network: write 192.168.1.0/24 for the whole network, or 192.168.1.20 for this one address.');
    expect(allowEntryProblem('10.1.2.3/8')).toMatch(/write 10\.0\.0\.0\/8/);
    expect(allowEntryProblem('192.168.1.129/25')).toMatch(/write 192\.168\.1\.128\/25/);
    expect(allowEntryProblem('1.2.3.4/0')).toMatch(/write 0\.0\.0\.0\/0/);
  });

  it('a list: at most 8 entries, none twice, every one good', () => {
    const eight = Array.from({ length: ALLOW_MAX }, (_, k) => `10.0.0.${k + 1}`);
    expect(ALLOW_MAX).toBe(8);
    expect(allowListProblem([])).toBeNull();
    expect(allowListProblem(eight)).toBeNull();
    expect(allowListProblem([...eight, '10.0.0.9'])).toBe('The list of allowed clients holds at most 8 entries.');
    expect(allowListProblem(['10.0.0.5', '10.0.0.5'])).toBe('10.0.0.5 is in the list twice.');
    expect(allowListProblem(['10.0.0.5', 'x'])).toMatch(/“x” is not an IPv4 address/);
    // one address with or without "/32" is the same entry
    expect(allowListProblem(['10.0.0.5', '10.0.0.5/32'])).toBe('10.0.0.5 is in the list twice.');
    expect(normalizeAllow(' 10.0.0.5/32 ')).toBe('10.0.0.5');
    expect(normalizeAllow('10.0.0.0/8')).toBe('10.0.0.0/8');
  });

  it('matches addresses against the list; empty allows any', () => {
    expect(allowed([], '1.2.3.4')).toBe(true);
    expect(allowed(['192.168.1.0/24'], '192.168.1.200')).toBe(true);
    expect(allowed(['192.168.1.0/24'], '192.168.2.1')).toBe(false);
    expect(allowed(['10.0.0.5'], '10.0.0.5')).toBe(true);
    expect(allowed(['10.0.0.5'], '10.0.0.6')).toBe(false);
    expect(allowed(['0.0.0.0/0'], '8.8.8.8')).toBe(true);
    expect(allowed(['172.16.0.0/12'], '172.31.255.255')).toBe(true);
    expect(allowed(['172.16.0.0/12'], '172.32.0.0')).toBe(false);
  });
});

describe('address strings', () => {
  it('SCPI: the raw socket for PyVISA, VXI-11 only when on, host:port for lxi-tools', () => {
    expect(addressLines('scpi', 'rd6024.local', { port: 5025, vxi11: true }).map((l) => l.text)).toEqual(['TCPIP::rd6024.local::5025::SOCKET', 'TCPIP::rd6024.local::INSTR', 'rd6024.local:5025']);
    expect(addressLines('scpi', '192.168.1.50', { vxi11: false }).map((l) => l.text)).toEqual(['TCPIP::192.168.1.50::5025::SOCKET', '192.168.1.50:5025']);
  });

  it('Modbus TCP and the RTU bridge', () => {
    expect(addressLines('modbus_tcp', '192.168.1.50').map((l) => l.text)).toEqual(['192.168.1.50:502']);
    expect(addressLines('rtu_bridge', 'rd6024.local').map((l) => l.text)).toEqual(['socket://rd6024.local:8899', 'rd6024.local:8899']);
  });

  it('the names to reach the controller by: shared name, own name, IP, access point', () => {
    expect(hostChoices({ hostname: 'rd6024-1a2b3c', shared: true, staIp: '192.168.1.50', apIp: '192.168.4.1' })).toEqual(['rd6024.local', 'rd6024-1a2b3c.local', '192.168.1.50', '192.168.4.1']);
    expect(hostChoices({ hostname: 'rd6024-1a2b3c', shared: false, staIp: null, apIp: '192.168.4.1' })).toEqual(['rd6024-1a2b3c.local', '192.168.4.1']);
    expect(hostChoices({})).toEqual(['rd6024.local']);
  });

  it('when a client connected: from since_ms without the clock, never a made-up time', () => {
    expect(clientSinceText({ since_ms: 60_000, since_utc: null }, 60_000 + 12 * 60_000)).toBe('connected 12 min ago');
    expect(clientSinceText({ since_ms: 1000, since_utc: null }, 31_000)).toBe('connected 30 s ago');
    expect(clientSinceText({ since_ms: 1000, since_utc: null }, null)).toBe('connected: time unknown');
    expect(clientSinceText({ since_ms: 0, since_utc: '2026-12-21T10:00:00Z' }, 5 * 60_000)).toMatch(/^since \d\d:\d\d:\d\d \(5 min\)$/);
  });

  it('says what read only allows, output off and STOP included', () => {
    expect(MODE_TEXT.read).toMatch(/output off and STOP/);
  });
});

describe('remote clients in the store', () => {
  const status = (remote: Status['remote']): Status =>
    ({
      t_ms: 1,
      utc: null,
      uptime_s: 1,
      fw: { version: '0', ui_hash: 'x' },
      wifi: { sta: { connected: false, ssid: null, rssi: null, ip: null }, ap: { ssid: 'a', ip: '192.168.4.1', clients: 0 } },
      psu: { link: 'ok', model: 'RD6024', firmware: '1', sim: true },
      out: { on: false, mode: 'OFF', v_set: 1, i_set: 1, v: 0, i: 0, p: 0 },
      owner: 'manual',
      stop_latched: false,
      local: false,
      admin: false,
      sd: null,
      heap: { internal_free: 1, psram_free: 1 },
      remote,
    }) as Status;

  it('takes the count from the heartbeat, and from the WebSocket state when there is one', () => {
    useApp.setState({ supply: null, status: null, uiHash: null });
    applyStatus(status({ clients: 2 }), 1);
    expect(selectRemote(useApp.getState())).toEqual({ clients: 2 });
    useApp.setState({ supply: { out: status(null).out, psu: status(null).psu, owner: 'manual', stop_latched: false, local: false, remote: { clients: 1 } } as SupplyState });
    expect(selectRemote(useApp.getState())).toEqual({ clients: 1 });
    // a heartbeat updates the copy in the WebSocket state
    applyStatus(status({ clients: 0 }), 2);
    expect(selectRemote(useApp.getState())).toEqual({ clients: 0 });
  });
});
