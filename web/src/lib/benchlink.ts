/* Benchlink (docs/spec/benchlink.md): the checks the controller makes on the settings, with its
   sentences, so the page can say what is wrong before sending. Pure functions, shared with the unit
   tests. The controller checks again (core/bench_rules.cpp): its answer wins. */
import type { BenchlinkConnState } from '../api/types';

export const HUB_MAX = 200;
export const DEVICE_MAX = 64;
export const KEY_MAX = 128;
export const OFF_AFTER_MIN_S = 10;
export const OFF_AFTER_MAX_S = 86400;

/** The address as the controller stores it ("wss://host[:port][/path]"), or why it is refused.
    "https://…" and a bare host name are taken too: that is what one copies from the browser. */
export function normalizeHub(typed: string): { hub: string; plain: boolean } | { error: string } {
  if (!typed) return { error: 'The Benchlink address is missing, such as wss://benchlink.example.com.' };
  if (!/^[\x21-\x7e]+$/.test(typed)) return { error: 'The Benchlink address may not have spaces or special characters.' };
  const m = /^(wss|https|ws|http):\/\//.exec(typed);
  if (!m && typed.includes('://')) return { error: 'The Benchlink address must start with wss:// or https://.' };
  const plain = m?.[1] === 'ws' || m?.[1] === 'http';
  const rest = m ? typed.slice(m[0].length) : typed;
  if (/[@?#]/.test(rest)) return { error: 'The Benchlink address must be only the address: the device ID and the key have their own fields.' };
  const host = (rest.startsWith('[') ? /^\[[0-9A-Fa-f:.]+\]/ : /^[A-Za-z0-9._-]+/).exec(rest);
  if (!host) {
    return { error: rest.startsWith('[') ? 'An IPv6 address must be in brackets, such as ws://[fd00::1].' : 'The Benchlink address needs a host name, such as benchlink.example.com.' };
  }
  let tail = rest.slice(host[0].length);
  if (tail.startsWith(':')) {
    const p = /^:(\d{1,6})(?=\/|$)/.exec(tail);
    if (!p || Number(p[1]) < 1 || Number(p[1]) > 65535) return { error: 'The port in the Benchlink address must be a number from 1 to 65535.' };
    tail = tail.slice(p[0].length);
  }
  if (tail && !tail.startsWith('/')) return { error: 'The host name in the Benchlink address may only have letters, digits, dots, - and _.' };
  const hub = (plain ? 'ws://' : 'wss://') + rest.replace(/\/+$/, '');
  return hub.length > HUB_MAX ? { error: 'The Benchlink address is longer than 200 characters.' } : { hub, plain };
}

export function deviceProblem(id: string): string | null {
  return /^[a-z0-9][a-z0-9_-]{0,63}$/.test(id) ? null : 'The device ID has 1 to 64 lowercase letters, digits, _ and -, exactly as in the Benchlink dashboard.';
}

export function keyProblem(key: string): string | null {
  return /^[\x21-\x7e]{8,128}$/.test(key) ? null : 'The device key has 8 to 128 characters without spaces. Copy it from the Benchlink dashboard.';
}

/** The choices for "switch the output off when Benchlink has been away for …"; a time set through the
    API that is not in the list is shown as well. */
export const OFF_AFTER_CHOICES: readonly number[] = [10, 30, 60, 300, 900, 3600, 6 * 3600, 86400];

export function offAfterText(s: number): string {
  const unit = (n: number, one: string) => `${n} ${one}${n === 1 ? '' : 's'}`;
  if (s % 3600 === 0) return unit(s / 3600, 'hour');
  if (s % 60 === 0) return unit(s / 60, 'minute');
  return unit(s, 'second');
}

/** The connection in a word, for the badge. */
export const BL_LABEL: Record<BenchlinkConnState, string> = {
  off: 'Off',
  waiting: 'Waiting for Wi-Fi',
  connecting: 'Connecting',
  connected: 'Connected',
  error: 'Not connected',
};

export const BL_CLASS: Record<BenchlinkConnState, string> = { off: '', waiting: 'warn', connecting: 'warn', connected: 'ok', error: 'bad' };

/** What "Copy the lines" in the Benchlink dashboard puts on the clipboard for a new device key:
      static const char* HUB_URL = "wss://…";
      static const char* DEVICE_ID = "…";
      static const char* DEVICE_KEY = "…";
    as the three fields, or null when the text is something else. */
export function parseKeyLines(text: string): { hub: string; device_id: string; key: string } | null {
  const get = (name: string) => new RegExp(`\\b${name}\\s*=\\s*"([^"\\\\]*)"`).exec(text)?.[1] ?? null;
  const hub = get('HUB_URL');
  const device_id = get('DEVICE_ID');
  const key = get('DEVICE_KEY');
  return hub && device_id && key ? { hub, device_id, key } : null;
}

/** What was pasted or typed for pairing: a link (it brings its address), a code of 8 digits (it needs
    one), the beginning of a code, or something else. */
export function pairInput(text: string): { kind: 'empty' | 'partial' | 'other' } | { kind: 'link'; link: string } | { kind: 'code'; code: string } {
  const t = text.trim();
  if (!t) return { kind: 'empty' };
  if (/^[\d -]+$/.test(t)) {
    const code = t.replace(/[ -]/g, '');
    return code.length === 8 ? { kind: 'code', code } : { kind: code.length < 8 ? 'partial' : 'other' };
  }
  const link = /^https?:\/\/\S+\/device\/connect\/pair#[\w-]{22}$/.test(t) || /^benchlink:\/\/pair\?\S+$/.test(t);
  return link ? { kind: 'link', link: t } : { kind: 'other' };
}
