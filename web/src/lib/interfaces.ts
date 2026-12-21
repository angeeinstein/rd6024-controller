/* The instrument interfaces (docs/spec/instruments.md): the allowed-clients list as the
   controller checks it, the address strings lab software uses, and the plain words for the
   modes. Pure functions, shared with the mock device and the unit tests. */
import type { IfMode, IfName, RemoteClient } from '../api/types';
import { fmtDuration, fmtTime } from './format';

/** The allowed-clients list holds at most this many entries (api.md). */
export const ALLOW_MAX = 8;

/** The fixed ports (instruments.md): the defaults of every tool. */
export const PORTS = { scpi: 5025, vxi11: 9009, portmapper: 111, modbus_tcp: 502, rtu_bridge: 8899 } as const;

/** At most this many clients at a time per interface (instruments.md). */
export const MAX_CLIENTS: Record<IfName, number> = { scpi: 2, modbus_tcp: 2, rtu_bridge: 1 };

export const IF_LABEL: Record<IfName, string> = { scpi: 'SCPI', modbus_tcp: 'Modbus TCP', rtu_bridge: 'RTU bridge' };

export const MODES: IfMode[] = ['off', 'read', 'control'];

export const MODE_LABEL: Record<IfMode, string> = { off: 'Off', read: 'Read only', control: 'Control' };

/** One plain sentence per mode: what a program connected to the interface may do. */
export const MODE_TEXT: Record<IfMode, string> = {
  off: 'The port is closed: nothing can connect.',
  read: 'Programs can read every value, but change nothing; only switching the output off and STOP are accepted.',
  control: 'Programs can also change the setpoints, the output, presets, protection, the supply’s settings and its clock, within your limits, as this page can.',
};

const EXAMPLE = 'Write an address such as 192.168.1.20, or a network such as 192.168.1.0/24.';

/** The four numbers of a dotted IPv4 address, or null when s is not one. Each number is 0 to 255
    in plain decimal: no leading zeros, which some programs read as octal. */
function parseIpv4(s: string): number[] | null {
  const parts = s.split('.');
  if (parts.length !== 4) return null;
  const out: number[] = [];
  for (const p of parts) {
    if (!/^(0|[1-9]\d{0,2})$/.test(p)) return null;
    const n = Number(p);
    if (n > 255) return null;
    out.push(n);
  }
  return out;
}

/** The address as a 32-bit unsigned number. */
function toU32(o: number[]): number {
  return ((o[0] << 24) | (o[1] << 16) | (o[2] << 8) | o[3]) >>> 0;
}

function fromU32(v: number): string {
  return [v >>> 24, (v >>> 16) & 255, (v >>> 8) & 255, v & 255].join('.');
}

/** Why one entry of the allowed-clients list is refused, or null when it is good: an IPv4
    address ("192.168.1.20") or an IPv4 network in CIDR form ("192.168.1.0/24", the prefix 0 to
    32, the address the network's first one). */
export function allowEntryProblem(entry: string): string | null {
  const s = entry.trim();
  if (!s) return `The entry is empty. ${EXAMPLE}`;
  if (s.includes(':')) return `“${s}” is an IPv6 address; the allowed-clients list takes IPv4 addresses and networks only. ${EXAMPLE}`;
  const m = /^([^/]*)(?:\/(.*))?$/.exec(s);
  const addr = m?.[1] ?? '';
  const prefixText = m?.[2];
  const o = parseIpv4(addr);
  if (!o) {
    const nums = addr.split('.');
    if (nums.length === 4 && nums.every((p) => /^\d+$/.test(p)))
      return nums.some((p) => Number(p) > 255) ? `“${s}”: each of the four numbers is 0 to 255.` : `“${s}”: write the numbers without leading zeros (10.0.0.5, not 010.000.000.005).`;
    return `“${s}” is not an IPv4 address or network. ${EXAMPLE}`;
  }
  if (prefixText === undefined) return null;
  if (!/^(0|[1-9]\d?)$/.test(prefixText) || Number(prefixText) > 32) return `“${s}”: the number after “/” is the length of the network, 0 to 32 (24 for 192.168.1.0 to 192.168.1.255).`;
  const prefix = Number(prefixText);
  const mask = prefix === 0 ? 0 : (0xffffffff << (32 - prefix)) >>> 0;
  const v = toU32(o);
  if ((v & mask) >>> 0 !== v) {
    const net = `${fromU32((v & mask) >>> 0)}/${prefix}`;
    return `“${s}” is not the start of its network: write ${net} for the whole network, or ${addr} for this one address.`;
  }
  return null;
}

/** The entry as the controller stores and lists it: trimmed, and one address without "/32". */
export function normalizeAllow(entry: string): string {
  const s = entry.trim();
  return s.endsWith('/32') ? s.slice(0, -3) : s;
}

/** Why a whole allowed-clients list is refused, or null: at most 8 good entries, none twice. */
export function allowListProblem(list: string[]): string | null {
  if (list.length > ALLOW_MAX) return `The list of allowed clients holds at most ${ALLOW_MAX} entries.`;
  const seen = new Set<string>();
  for (const e of list) {
    const p = allowEntryProblem(e);
    if (p) return p;
    const n = normalizeAllow(e);
    if (seen.has(n)) return `${n} is in the list twice.`;
    seen.add(n);
  }
  return null;
}

/** True when the IPv4 address is in the list (an empty list allows every client). */
export function allowed(list: string[], address: string): boolean {
  if (!list.length) return true;
  const a = parseIpv4(address.trim());
  if (!a) return false;
  const v = toU32(a);
  return list.some((e) => {
    const [ip, pre] = normalizeAllow(e).split('/');
    const o = parseIpv4(ip);
    if (!o) return false;
    const prefix = pre === undefined ? 32 : Number(pre);
    const mask = prefix === 0 ? 0 : (0xffffffff << (32 - prefix)) >>> 0;
    return (v & mask) >>> 0 === (toU32(o) & mask) >>> 0;
  });
}

/** One way to reach an interface: what it is for and the text to paste. */
export interface AddressLine {
  what: string;
  text: string;
}

/** The address strings of an interface for a host name or IP address, as the tools want them. */
export function addressLines(name: IfName, host: string, opts: { port?: number; vxi11?: boolean } = {}): AddressLine[] {
  const h = host.trim() || 'rd6024.local';
  if (name === 'scpi') {
    const lines: AddressLine[] = [{ what: 'PyVISA, raw socket', text: `TCPIP::${h}::${opts.port ?? PORTS.scpi}::SOCKET` }];
    if (opts.vxi11) lines.push({ what: 'PyVISA, NI-MAX, LabVIEW (VXI-11)', text: `TCPIP::${h}::INSTR` });
    lines.push({ what: 'lxi-tools, EEZ Studio, netcat', text: `${h}:${opts.port ?? PORTS.scpi}` });
    return lines;
  }
  if (name === 'modbus_tcp') return [{ what: 'pymodbus, Home Assistant, PLCs (any unit id)', text: `${h}:${opts.port ?? PORTS.modbus_tcp}` }];
  return [
    { what: 'pyserial, rd_probe.py', text: `socket://${h}:${opts.port ?? PORTS.rtu_bridge}` },
    { what: 'a virtual COM port (TCP client)', text: `${h}:${opts.port ?? PORTS.rtu_bridge}` },
  ];
}

/** The names the controller can be reached by, best first: the shared name rd6024.local (when it
    answers to it), its own name, then its IP address on the Wi-Fi and on its access point. */
export function hostChoices(o: { hostname?: string | null; shared?: boolean | null; staIp?: string | null; apIp?: string | null }): string[] {
  const out: string[] = [];
  const add = (h: string | null | undefined) => {
    if (h && !out.includes(h)) out.push(h);
  };
  if (o.shared) add('rd6024.local');
  if (o.hostname) add(o.hostname.endsWith('.local') ? o.hostname : `${o.hostname}.local`);
  add(o.staIp);
  add(o.apIp);
  if (!out.length) out.push('rd6024.local');
  return out;
}

/** When a client connected: "since 11:04:07 (12 min)" with the controller's clock (local time),
    "connected 12 min ago" from the time since boot without it. tMs: the controller's time since
    boot now (the heartbeat), or null. */
export function clientSinceText(c: Pick<RemoteClient, 'since_ms' | 'since_utc'>, tMs: number | null): string {
  const at = c.since_utc ? Date.parse(c.since_utc) : NaN;
  const forS = typeof c.since_ms === 'number' && Number.isFinite(c.since_ms) && typeof tMs === 'number' ? Math.max(0, (tMs - c.since_ms) / 1000) : null;
  if (Number.isFinite(at)) return `since ${fmtTime(at)}${forS !== null ? ` (${fmtDuration(forS)})` : ''}`;
  return forS !== null ? `connected ${fmtDuration(forS)} ago` : 'connected: time unknown';
}
