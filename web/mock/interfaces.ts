/* The mock's instrument interfaces (docs/spec/instruments.md, api.md "Instrument interfaces"):
   the settings behind GET and PUT /api/interfaces with the controller's checks and sentences, and
   fake clients set by the test hook POST /api/_mock {"remote_clients": [...]}. No sockets: the
   mock only keeps the lists and raises the events.

   A stand-in for the firmware, not a copy of the UI's checks (src/lib/interfaces.ts): the address
   check here is written on its own, so the unit tests compare two implementations. */
import type { EventLevel, IfMode, IfName, Interfaces, RemoteClient } from '../src/api/types';

type Ev = { level: EventLevel; name: string; text: string };
type Client = RemoteClient & { iface: IfName };

const NAMES: IfName[] = ['scpi', 'modbus_tcp', 'rtu_bridge'];
const MODES: IfMode[] = ['off', 'read', 'control'];
const IF_LABEL: Record<IfName, string> = { scpi: 'SCPI', modbus_tcp: 'Modbus TCP', rtu_bridge: 'RTU bridge' };
const MAX_CLIENTS: Record<IfName, number> = { scpi: 2, modbus_tcp: 2, rtu_bridge: 1 };
const PORTS = { scpi: 5025, vxi11: 9009, modbus_tcp: 502, rtu_bridge: 8899 };
const VIA_TEXT = { socket: 'raw socket', vxi11: 'VXI-11' } as const;
const MODE_WORDS: Record<IfMode, string> = { off: 'off', read: 'read only', control: 'control' };
const ALLOW_MAX = 8;

/** An IPv4 address as a number, or null: four decimal numbers 0 to 255 without leading zeros. */
function ip(s: string): number | null {
  const m = /^(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})$/.exec(s);
  if (!m) return null;
  let v = 0;
  for (const p of m.slice(1)) {
    if ((p.length > 1 && p[0] === '0') || Number(p) > 255) return null;
    v = v * 256 + Number(p);
  }
  return v;
}

/** An entry as {net, bits}, or null when it is neither an address nor a network whose address
    is its first one. */
function entry(s: string): { net: number; bits: number } | null {
  const [a, b, extra] = s.split('/');
  if (extra !== undefined) return null;
  const v = ip(a);
  if (v === null) return null;
  if (b === undefined) return { net: v, bits: 32 };
  if (!/^(0|[1-9]\d?)$/.test(b) || Number(b) > 32) return null;
  const bits = Number(b);
  const size = 2 ** (32 - bits);
  return v % size === 0 ? { net: v, bits } : null;
}

function allowed(list: string[], address: string): boolean {
  if (!list.length) return true;
  const v = ip(address);
  if (v === null) return false;
  return list.some((s) => {
    const e = entry(s);
    if (!e) return false;
    const size = 2 ** (32 - e.bits);
    return Math.floor(v / size) * size === e.net;
  });
}

/** The controller's sentence for a refused list, or null. */
function allowProblem(list: string[]): string | null {
  if (list.length > ALLOW_MAX) return `At most ${ALLOW_MAX} allowed clients; this list has ${list.length}.`;
  for (const s of list) if (!entry(s)) return `“${s}” is not an IPv4 address (192.168.1.20) or network (192.168.1.0/24).`;
  if (new Set(list).size !== list.length) return 'An entry is in the list twice.';
  return null;
}

/** One refusal event a minute at most (api.md: remote_refused). */
const REFUSED_EVERY_MS = 60_000;

export class MockInterfaces {
  mode: Record<IfName, IfMode> = { scpi: 'off', modbus_tcp: 'off', rtu_bridge: 'off' };
  vxi11 = true;
  allow: string[] = [];
  clients: Client[] = [];
  errors = 0;
  /** events for the device to raise */
  events: Ev[] = [];
  private lastRefusedAt = -Infinity;

  view(): Interfaces {
    const of = (n: IfName) => this.clients.filter((c) => c.iface === n).map(({ address, since_ms, since_utc, via }) => (via ? { address, since_ms, since_utc, via } : { address, since_ms, since_utc }));
    return {
      scpi: { mode: this.mode.scpi, vxi11: this.vxi11, port: PORTS.scpi, vxi11_port: PORTS.vxi11, clients: of('scpi') },
      modbus_tcp: { mode: this.mode.modbus_tcp, port: PORTS.modbus_tcp, clients: of('modbus_tcp') },
      rtu_bridge: { mode: this.mode.rtu_bridge, port: PORTS.rtu_bridge, clients: of('rtu_bridge') },
      allow: [...this.allow],
      errors: this.errors,
    };
  }

  count(): number {
    return this.clients.length;
  }

  /** PUT /api/interfaces after the admin check: a sentence for 422, or null when applied. The
      whole body is checked before anything changes. */
  put(body: unknown): string | null {
    if (!body || typeof body !== 'object' || Array.isArray(body)) return 'The body must be an object such as {"scpi": {"mode": "read"}}.';
    const b = body as Record<string, unknown>;
    const next = { mode: { ...this.mode }, vxi11: this.vxi11, allow: this.allow };
    for (const k of Object.keys(b)) {
      if (k === 'allow') {
        const a = b.allow;
        if (!Array.isArray(a) || a.some((x) => typeof x !== 'string')) return '"allow" must be a list of addresses or networks, such as ["192.168.1.0/24", "10.0.0.5"].';
        // as the controller lists them: one address without "/32"
        const list = (a as string[]).map((x) => x.trim().replace(/\/32$/, ''));
        const p = allowProblem(list);
        if (p) return p;
        next.allow = list;
        continue;
      }
      if (!(NAMES as string[]).includes(k)) return `The field "${k}" is not known.`;
      const n = k as IfName;
      const o = b[k];
      if (!o || typeof o !== 'object' || Array.isArray(o)) return `"${k}" must be an object such as {"mode": "read"}.`;
      for (const [f, v] of Object.entries(o as Record<string, unknown>)) {
        if (f === 'mode') {
          if (typeof v !== 'string' || !(MODES as string[]).includes(v)) return `“${String(v)}” is not a mode for ${IF_LABEL[n]}: use "off", "read" or "control".`;
          next.mode[n] = v as IfMode;
        } else if (f === 'vxi11' && n === 'scpi') {
          if (typeof v !== 'boolean') return '"vxi11" must be true or false.';
          next.vxi11 = v;
        } else return `The field "${k}.${f}" is not known.`;
      }
    }
    // interfaces_changed: what changed, as a record of who opened a port
    const what: string[] = [];
    for (const n of NAMES) if (next.mode[n] !== this.mode[n]) what.push(`${IF_LABEL[n]}: ${MODE_WORDS[this.mode[n]]} → ${MODE_WORDS[next.mode[n]]}`);
    if (next.vxi11 !== this.vxi11) what.push(`VXI-11: ${this.vxi11 ? 'on' : 'off'} → ${next.vxi11 ? 'on' : 'off'}`);
    if (next.allow.join(',') !== this.allow.join(',')) what.push(`allow list: ${next.allow.length ? `${next.allow.length} ${next.allow.length === 1 ? 'entry' : 'entries'}` : 'empty (any address)'}`);
    if (what.length) this.events.push({ level: 'info', name: 'interfaces_changed', text: `${what.join('; ')}.` });
    for (const n of NAMES) if (next.mode[n] === 'off' && this.mode[n] !== 'off') this.dropWhere((c) => c.iface === n, `${IF_LABEL[n]} was switched off`);
    if (!next.vxi11 && this.vxi11) this.dropWhere((c) => c.iface === 'scpi' && c.via === 'vxi11', 'VXI-11 was switched off');
    this.mode = next.mode;
    this.vxi11 = next.vxi11;
    this.allow = next.allow;
    this.dropWhere((c) => !allowed(this.allow, c.address), 'it is not in the allowed clients');
    return null;
  }

  private dropWhere(f: (c: Client) => boolean, why: string): void {
    for (const c of this.clients.filter(f)) this.events.push({ level: 'info', name: 'remote_disconnected', text: `${IF_LABEL[c.iface]} client ${c.address} disconnected: ${why}.` });
    this.clients = this.clients.filter((c) => !f(c));
  }

  /** Test hook: the clients connected now. New ones connect (refused when not allowed), missing
      ones disconnect. A sentence for 409 when one cannot connect at all. */
  setClients(list: unknown, utc: string | null, tMs: number): string | null {
    if (!Array.isArray(list)) return '"remote_clients" must be a list.';
    const want: Client[] = [];
    for (const x of list as Record<string, unknown>[]) {
      const iface = x?.interface as IfName;
      if (!NAMES.includes(iface) || typeof x.address !== 'string') return 'Each fake client needs "interface" (scpi, modbus_tcp, rtu_bridge) and "address".';
      if (this.mode[iface] === 'off') return `${IF_LABEL[iface]} is off: no client can connect.`;
      const via = iface === 'scpi' ? (x.via === 'vxi11' ? 'vxi11' : 'socket') : undefined;
      if (via === 'vxi11' && !this.vxi11) return 'VXI-11 is off: no client can connect through it.';
      want.push({ iface, address: x.address, via, since_ms: typeof x.since_ms === 'number' ? x.since_ms : tMs, since_utc: x.since_utc === null || typeof x.since_utc === 'string' ? (x.since_utc as string | null) : utc });
    }
    for (const n of NAMES) {
      const k = want.filter((c) => c.iface === n && allowed(this.allow, c.address)).length;
      if (k > MAX_CLIENTS[n]) return `${IF_LABEL[n]} takes at most ${MAX_CLIENTS[n]} ${MAX_CLIENTS[n] === 1 ? 'client' : 'clients'} at a time.`;
    }
    const key = (c: Client) => `${c.iface} ${c.address} ${c.via ?? ''}`;
    const have = new Set(this.clients.map(key));
    const keep = new Set(want.map(key));
    this.dropWhere((c) => !keep.has(key(c)), 'it closed the connection');
    for (const c of want) {
      if (have.has(key(c))) continue;
      if (!allowed(this.allow, c.address)) {
        if (tMs - this.lastRefusedAt >= REFUSED_EVERY_MS) {
          this.lastRefusedAt = tMs;
          this.events.push({ level: 'warning', name: 'remote_refused', text: `${c.address} tried to connect to ${IF_LABEL[c.iface]} but is not in the allowed clients; it was disconnected.` });
        }
        continue;
      }
      this.clients.push(c);
      this.events.push({ level: 'info', name: 'remote_connected', text: `${IF_LABEL[c.iface]} client ${c.address} connected${c.via ? ` (${VIA_TEXT[c.via]})` : ''}.` });
    }
    return null;
  }

  /** The controller restarted: every connection is gone; the settings stay (NVS). */
  restarted(): void {
    this.clients = [];
    this.events = [];
    this.errors = 0;
  }
}
