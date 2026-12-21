/* MQTT and Home Assistant (docs/spec/mqtt-notify.md): the checks the controller makes on the
   settings, with its sentences, so the page can say what is wrong before sending; the topics a
   broker shows; plain words for the connection. Pure functions, shared with the unit tests. The
   controller checks again (core/mqtt_topics.cpp): its answer wins. */
import type { MqttConnState } from '../api/types';

export const BROKER_MAX = 128;
export const HOST_MAX = 100;
export const ROOT_MAX = 64;
export const USER_MAX = 64;
export const PASSWORD_MAX = 64;
export const CA_MAX = 6144;
export const DEFAULT_PREFIX = 'homeassistant';

const utf8 = (s: string) => new TextEncoder().encode(s).length;

/** The broker address as the controller reads it, or null. */
export function parseBroker(url: string): { tls: boolean; host: string; port: number } | null {
  return brokerProblem(url) === null ? brokerOf(url) : null;
}

function brokerOf(url: string): { tls: boolean; host: string; port: number } {
  const tls = url.startsWith('mqtts://');
  let rest = url.slice(tls ? 8 : 7);
  let host: string;
  if (rest.startsWith('[')) {
    const close = rest.indexOf(']');
    host = rest.slice(1, close);
    rest = rest.slice(close + 1);
  } else {
    const m = /^[^:/]*/.exec(rest)?.[0] ?? '';
    host = m;
    rest = rest.slice(m.length);
  }
  const port = rest.startsWith(':') ? Number(/^:(\d+)/.exec(rest)?.[1]) : tls ? 8883 : 1883;
  return { tls, host, port };
}

/** Why the broker address cannot work, or null: "mqtt://host[:port]" (plain, port 1883) or
    "mqtts://host[:port]" (TLS, 8883), a name, an IPv4 address or an IPv6 address in brackets; no
    user name or password in it, no path. */
export function brokerProblem(url: string): string | null {
  if (!url) return 'The broker address is missing, such as mqtt://192.168.1.10.';
  if (utf8(url) > BROKER_MAX) return 'The broker address is longer than 128 characters.';
  let rest: string;
  if (url.startsWith('mqtt://')) rest = url.slice(7);
  else if (url.startsWith('mqtts://')) rest = url.slice(8);
  else return 'The broker address must start with mqtt:// (plain) or mqtts:// (TLS), such as mqtt://192.168.1.10.';
  if (rest.includes('@')) return 'Put the user name and the password in their own fields, not in the broker address.';
  let host: string;
  if (rest.startsWith('[')) {
    const close = rest.indexOf(']');
    const ipv6 = 'An IPv6 address in the broker address must be in brackets, such as mqtt://[fd00::1].';
    if (close <= 1) return ipv6;
    host = rest.slice(1, close);
    if (!/^[0-9a-fA-F:.]+$/.test(host)) return ipv6;
    rest = rest.slice(close + 1);
  } else {
    host = /^[^:/]*/.exec(rest)?.[0] ?? '';
    if (!host) return 'The broker address needs a host name or an IP address after the //.';
    if (!/^[A-Za-z0-9._-]+$/.test(host)) return "The broker's host name may only have letters, digits, dots, - and _ (no spaces).";
    rest = rest.slice(host.length);
  }
  if (host.length > HOST_MAX) return "The broker's host name is longer than 100 characters.";
  if (rest.startsWith(':')) {
    const m = /^:(\d*)(.*)$/.exec(rest) ?? ['', '', ''];
    const digits = m[1];
    const after = m[2];
    if (!digits || digits.length > 5 || digits[0] === '0' || Number(digits) > 65535 || (after !== '' && !after.startsWith('/')))
      return 'The broker port must be a number from 1 to 65535, such as mqtt://192.168.1.10:1883.';
    rest = after;
  }
  if (rest.startsWith('/')) rest = rest.slice(1);
  if (rest) return 'The broker address must end after the host name and the port: no path.';
  return null;
}

/** Why a topic root (or the discovery prefix) is refused, or null (mqtt::check_root). */
export function rootProblem(root: string, what = 'topic root'): string | null {
  if (!root) return `The ${what} is empty.`;
  if (utf8(root) > ROOT_MAX) return `The ${what} is longer than 64 characters.`;
  if (/[+#]/.test(root)) return `The ${what} must not contain + or #: they are wildcards.`;
  if (!/^[\x21-\x7e]+$/.test(root)) return `The ${what} may only use letters, digits and the signs of plain ASCII, without spaces.`;
  if (root.startsWith('/')) return `The ${what} must not start with /.`;
  if (root.endsWith('/')) return `The ${what} must not end with /.`;
  if (root.includes('//')) return `The ${what} must not contain an empty level (//).`;
  if (root.startsWith('$')) return `The ${what} must not start with $: such topics belong to the broker.`;
  return null;
}

// eslint-disable-next-line no-control-regex
const CONTROL = /[\x00-\x1f\x7f]/;

export function userProblem(user: string): string | null {
  return utf8(user) > USER_MAX || CONTROL.test(user) ? 'The MQTT user name may have at most 64 characters and no control characters.' : null;
}

export function passwordProblem(pw: string): string | null {
  return utf8(pw) > PASSWORD_MAX || CONTROL.test(pw) ? 'The MQTT password may have at most 64 characters and no control characters.' : null;
}

/** The broker's CA certificate: PEM text. The controller also reads it with mbedTLS. */
export function caProblem(pem: string): string | null {
  if (pem.length > CA_MAX) return `The CA certificate is longer than ${CA_MAX} characters.`;
  if (!pem.includes('-----BEGIN CERTIFICATE-----') || !pem.includes('-----END CERTIFICATE-----'))
    return 'The CA certificate must be PEM text, from -----BEGIN CERTIFICATE----- to -----END CERTIFICATE-----.';
  return null;
}

/** One topic under the root: its name and what it carries. */
export interface TopicLine {
  topic: string;
  what: string;
}

/** The topics a broker shows for this root, for the page and the help. */
export function topicLines(root: string, commands: boolean): TopicLine[] {
  const lines: TopicLine[] = [
    { topic: `${root}/status`, what: 'online or offline (the last will), retained' },
    { topic: `${root}/state`, what: 'the supply: setpoints, readings, output, protection; every 2 s while it changes, else every 30 s' },
    { topic: `${root}/charge`, what: 'the running or last charge' },
    { topic: `${root}/run`, what: 'the running or last program or constant power' },
    { topic: `${root}/recording`, what: 'the running recording, or null' },
    { topic: `${root}/event`, what: 'every event, as it happens (not retained)' },
    { topic: `${root}/set/stop`, what: 'STOP: any message, always accepted' },
  ];
  if (commands) {
    lines.push(
      { topic: `${root}/set/output`, what: 'ON or OFF' },
      { topic: `${root}/set/v_set`, what: 'the voltage in V, such as 12.5' },
      { topic: `${root}/set/i_set`, what: 'the current in A, such as 1.5' },
      { topic: `${root}/set/stop_release`, what: 'PRESS releases STOP' },
    );
  } else lines.push({ topic: `${root}/set/output`, what: 'only OFF while commands are off' });
  return lines;
}

/** The connection in a word, for the badge. */
export const CONN_LABEL: Record<MqttConnState, string> = {
  off: 'Off',
  waiting: 'Waiting for Wi-Fi',
  connecting: 'Connecting',
  connected: 'Connected',
  error: 'Not connected',
};

export const CONN_CLASS: Record<MqttConnState, string> = { off: '', waiting: 'warn', connecting: 'warn', connected: 'ok', error: 'bad' };
