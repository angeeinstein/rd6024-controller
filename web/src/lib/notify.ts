/* Notifications (docs/spec/mqtt-notify.md "Notifications"): the controller's checks of a channel
   with its sentences, the groups of the event list, and plain words for a channel's state. Pure
   functions, shared with the unit tests. The controller checks again (core/notify.cpp): its answer
   wins. */
import type { EventLevel, NotifyCounts, NotifyEvent } from '../api/types';

export const NTFY_DEFAULT_SERVER = 'https://ntfy.sh';
export const SERVER_MAX = 190;
export const TOPIC_MAX = 64;
export const TOKEN_MAX = 128;
export const URL_MAX = 255;
export const SECRET_MAX = 128;
/** messages per channel in any 60 s (the rest are folded into one "N more events") */
export const RATE_PER_MINUTE = 6;

const visibleAscii = (s: string, max: number) => s.length > 0 && s.length <= max && /^[\x21-\x7e]+$/.test(s);

/** http(s)://host... without spaces; no ? or # when plain (a base a path is added to). */
function httpUrl(url: string, max: number, plain: boolean): boolean {
  if (!visibleAscii(url, max)) return false;
  const rest = url.startsWith('http://') ? url.slice(7) : url.startsWith('https://') ? url.slice(8) : null;
  if (rest === null || rest === '' || rest.startsWith('/')) return false;
  return !(plain && /[?#]/.test(url));
}

/** Why the ntfy settings cannot work, or null (notify::check_ntfy). */
export function ntfyProblem(c: { server: string; topic: string; token?: string }): string | null {
  if (!httpUrl(c.server, SERVER_MAX, true)) return 'The ntfy server must be an http:// or https:// address of at most 190 characters, without spaces, ? or #.';
  if (c.server.includes('@')) return 'The ntfy server address may not hold a user name or password (an @): it is shown without the admin PIN. Put the credential in the access token.';
  if (!c.topic) return 'The ntfy topic is missing.';
  if (c.topic.length > TOPIC_MAX || !/^[A-Za-z0-9_-]+$/.test(c.topic)) return 'The ntfy topic may have at most 64 letters, digits, - and _ (as ntfy allows).';
  if (c.token && !visibleAscii(c.token, TOKEN_MAX)) return 'The ntfy access token must be plain text without spaces, at most 128 characters.';
  return null;
}

/** Why the webhook settings cannot work, or null (notify::check_webhook). */
export function webhookProblem(c: { url: string; secret?: string }): string | null {
  if (!httpUrl(c.url, URL_MAX, false)) return 'The webhook must be an http:// or https:// address of at most 255 characters, without spaces.';
  if (c.secret && c.secret.length > SECRET_MAX) return 'The webhook secret may have at most 128 characters.';
  return null;
}

/** A random ntfy topic: anyone who knows a topic on ntfy.sh can read it, so it should be hard to
    guess. 20 characters of a–z and 0–9 (about 103 bits). */
export function randomTopic(rand: (n: number) => number = (n) => Math.floor(Math.random() * n)): string {
  const abc = 'abcdefghijklmnopqrstuvwxyz0123456789';
  let s = 'rd6024-';
  for (let k = 0; k < 20; k++) s += abc[rand(abc.length)];
  return s;
}

export const LEVEL_LABEL: Record<EventLevel, string> = { alarm: 'Alarm', warning: 'Warning', info: 'Note' };

/** The groups of the event list, in the order shown; each event falls into the first that matches. */
export const EVENT_GROUPS: { title: string; match: (name: string) => boolean }[] = [
  { title: 'Charging', match: (n) => n.startsWith('charge_') },
  { title: 'Programs and constant power', match: (n) => n.startsWith('program_') || n.startsWith('power_') },
  { title: 'Auto-off', match: (n) => n.startsWith('autooff_') },
  { title: 'Recording', match: (n) => n.startsWith('recording_') },
  { title: 'MQTT, Benchlink, interfaces and notifications', match: (n) => /^(mqtt_|benchlink_|remote_|interfaces_|notify_)/.test(n) },
  { title: 'Network and controller', match: (n) => /^(wifi_|time_|boot|reboot|ota_|pin_|config_|default_|fs_|button_|programs_|batteries_)/.test(n) },
  { title: 'The supply', match: () => true },
];

/** The events in their groups, each group in the controller's order. */
export function groupEvents(events: NotifyEvent[]): { title: string; events: NotifyEvent[] }[] {
  const out = EVENT_GROUPS.map((g) => ({ title: g.title, events: [] as NotifyEvent[] }));
  for (const e of events) {
    const k = EVENT_GROUPS.findIndex((g) => g.match(e.name));
    out[k].events.push(e);
  }
  // the supply first: it holds the events most people want (STOP, protection, the link)
  const supply = out.pop();
  return [...(supply ? [supply] : []), ...out].filter((g) => g.events.length > 0);
}

/** The test's result in plain words, or null when no test was sent. */
export function testText(c: Pick<NotifyCounts, 'test' | 'test_error'>): string | null {
  switch (c.test) {
    case 'waiting':
      return 'Test: sending…';
    case 'delivered':
      return 'Test: delivered. Check that it arrived.';
    case 'failed':
      return `Test failed: ${c.test_error ?? 'it could not be sent.'}`;
    default:
      return null;
  }
}

/** "12 sent", "12 sent, 1 waiting, 2 dropped, 3 folded": the counts since the controller started. */
export function countsText(c: Pick<NotifyCounts, 'sent' | 'waiting' | 'dropped' | 'folded'>): string {
  const parts = [`${c.sent} sent`];
  if (c.waiting) parts.push(`${c.waiting} waiting`);
  if (c.dropped) parts.push(`${c.dropped} could not be delivered`);
  if (c.folded) parts.push(`${c.folded} folded into “more events”`);
  return `${parts.join(', ')} since the controller started.`;
}
