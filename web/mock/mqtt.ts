/* The mock's MQTT and notifications (docs/spec/mqtt-notify.md, api.md "MQTT" and
   "Notifications"): the settings behind GET/PUT /api/mqtt and /api/notify with the controller's
   checks and sentences, a pretend connection, counts and tests. No broker and no HTTP: the test
   hooks of POST /api/_mock decide what the broker and the channels do (mqtt_fail, notify_fail,
   mqtt_message).

   A stand-in for the firmware, not a copy of the UI's checks (src/lib/mqtt.ts, src/lib/notify.ts):
   the checks here are written on their own, so the unit tests compare two implementations. The
   event table is the firmware's (src/core/notify.cpp). */
import type { EventLevel, Mqtt, MqttConnState, Notify, NotifyCounts, NotifyTestState } from '../src/api/types';

type Ev = { level: EventLevel; name: string; text: string };

export const DEVICE_ID = '1a2b3c';
const ROOT_DEFAULT = `rd6024/${DEVICE_ID}`;
const CONNECT_MS = 800;
const TEST_MS = 1200;

// ------------------------------------------------------------------ checks (firmware sentences)

/** The broker address as core/mqtt_topics.cpp parse_broker() checks it. */
function brokerError(url: string): string | null {
  if (url === '') return 'The broker address is missing, such as mqtt://192.168.1.10.';
  if (new TextEncoder().encode(url).length > 128) return 'The broker address is longer than 128 characters.';
  const m = /^(mqtts?):\/\/(.*)$/.exec(url);
  if (!m) return 'The broker address must start with mqtt:// (plain) or mqtts:// (TLS), such as mqtt://192.168.1.10.';
  let rest = m[2];
  if (rest.indexOf('@') >= 0) return 'Put the user name and the password in their own fields, not in the broker address.';
  let host = '';
  if (rest[0] === '[') {
    const v6 = /^\[([0-9A-Fa-f:.]+)\](.*)$/.exec(rest);
    if (!v6) return 'An IPv6 address in the broker address must be in brackets, such as mqtt://[fd00::1].';
    host = v6[1];
    rest = v6[2];
  } else {
    let k = 0;
    while (k < rest.length && rest[k] !== ':' && rest[k] !== '/') k++;
    host = rest.slice(0, k);
    rest = rest.slice(k);
    if (host === '') return 'The broker address needs a host name or an IP address after the //.';
    for (const ch of host) if (!/[A-Za-z0-9._-]/.test(ch)) return "The broker's host name may only have letters, digits, dots, - and _ (no spaces).";
  }
  if (host.length > 100) return "The broker's host name is longer than 100 characters.";
  if (rest[0] === ':') {
    const p = /^:([1-9][0-9]{0,4})(?=$|\/)/.exec(rest);
    if (!p || Number(p[1]) > 65535) return 'The broker port must be a number from 1 to 65535, such as mqtt://192.168.1.10:1883.';
    rest = rest.slice(p[0].length);
  }
  if (rest === '/' || rest === '') return null;
  return 'The broker address must end after the host name and the port: no path.';
}

/** A topic root or discovery prefix as mqtt::check_root() checks it. */
function rootError(root: string, what: string): string | null {
  const bytes = new TextEncoder().encode(root).length;
  if (bytes === 0) return `The ${what} is empty.`;
  if (bytes > 64) return `The ${what} is longer than 64 characters.`;
  if (root.includes('+') || root.includes('#')) return `The ${what} must not contain + or #: they are wildcards.`;
  for (const ch of root) {
    const c = ch.codePointAt(0) ?? 0;
    if (c <= 0x20 || c >= 0x7f) return `The ${what} may only use letters, digits and the signs of plain ASCII, without spaces.`;
  }
  if (root[0] === '/') return `The ${what} must not start with /.`;
  if (root[root.length - 1] === '/') return `The ${what} must not end with /.`;
  if (root.includes('//')) return `The ${what} must not contain an empty level (//).`;
  if (root[0] === '$') return `The ${what} must not start with $: such topics belong to the broker.`;
  return null;
}

const hasControl = (s: string) => [...s].some((ch) => (ch.codePointAt(0) ?? 0) < 0x20 || ch.codePointAt(0) === 0x7f);
const bytes = (s: string) => new TextEncoder().encode(s).length;

function unknownField(b: Record<string, unknown>, keys: string[], where = ''): string | null {
  for (const k of Object.keys(b)) if (!keys.includes(k)) return `Unknown field "${k.slice(0, 40)}"${where ? ` in ${where}` : ''}.`;
  return null;
}

const isObj = (v: unknown): v is Record<string, unknown> => !!v && typeof v === 'object' && !Array.isArray(v);

// ------------------------------------------------------------------ MQTT

export class MockMqtt {
  enabled = false;
  broker = '';
  user = '';
  password = '';
  ca = '';
  root = '';
  prefix = '';
  discovery = true;
  commands = false;
  state: MqttConnState = 'off';
  text = 'MQTT is off.';
  sinceMs: number | null = null;
  counts = { published: 0, commands: 0, refused: 0, connects: 0 };
  /** test hook: the broker's refusal ("The broker refused the user name or the password."), or null */
  fail: string | null = null;
  /** events for the device to raise */
  events: Ev[] = [];
  private connectAt: number | null = null;
  private failTold = false;

  rootInUse(): string {
    return this.root || ROOT_DEFAULT;
  }

  view(): Mqtt {
    return {
      enabled: this.enabled,
      broker: this.broker,
      user: this.user,
      password_set: this.password !== '',
      ca_set: this.ca !== '',
      root: this.rootInUse(),
      root_default: ROOT_DEFAULT,
      prefix: this.prefix || 'homeassistant',
      discovery: this.discovery,
      commands: this.commands,
      client_id: `rd6024-${DEVICE_ID}`,
      device_id: DEVICE_ID,
      status: { state: this.state, text: this.text, since_ms: this.sinceMs },
      counts: { ...this.counts },
    };
  }

  connected(): boolean {
    return this.state === 'connected';
  }

  /** PUT /api/mqtt after the admin check: a sentence for 422, or null when applied. */
  put(body: unknown, tMs: number): string | null {
    if (!isObj(body)) return 'Send a JSON object.';
    const unk = unknownField(body, ['enabled', 'broker', 'user', 'password', 'ca', 'root', 'prefix', 'discovery', 'commands']);
    if (unk) return unk;
    const next = { enabled: this.enabled, broker: this.broker, user: this.user, password: this.password, ca: this.ca, root: this.root, prefix: this.prefix, discovery: this.discovery, commands: this.commands };
    for (const k of ['enabled', 'discovery', 'commands'] as const) {
      if (body[k] === undefined) continue;
      if (typeof body[k] !== 'boolean') return `"${k}" must be true or false.`;
      next[k] = body[k] as boolean;
    }
    for (const k of ['broker', 'user', 'password', 'ca', 'root', 'prefix'] as const) {
      if (body[k] !== undefined && typeof body[k] !== 'string') return `"${k}" must be text.`;
    }
    const s = (k: string) => body[k] as string | undefined;
    if (s('broker') !== undefined) {
      const e = s('broker') ? brokerError(s('broker') as string) : null;
      if (e) return e;
      next.broker = s('broker') as string;
    }
    if (s('user') !== undefined) {
      const u = s('user') as string;
      if (bytes(u) > 64 || hasControl(u)) return 'The MQTT user name may have at most 64 characters and no control characters.';
      next.user = u;
    }
    if (s('password') !== undefined) {
      const p = s('password') as string;
      if (bytes(p) > 64 || hasControl(p)) return 'The MQTT password may have at most 64 characters and no control characters.';
      next.password = p;
    }
    if (s('root') !== undefined) {
      const r = s('root') as string;
      const e = r ? rootError(r, 'topic root') : null;
      if (e) return e;
      next.root = r;
    }
    if (s('prefix') !== undefined) {
      const p = s('prefix') as string;
      const e = p ? rootError(p, 'discovery prefix') : null;
      if (e) return e;
      next.prefix = p === 'homeassistant' ? '' : p;
    }
    if (s('ca') !== undefined && s('ca') !== '') {
      const ca = s('ca') as string;
      if (ca.length > 6144) return 'The CA certificate is longer than 6144 characters.';
      if (!ca.includes('-----BEGIN CERTIFICATE-----') || !ca.includes('-----END CERTIFICATE-----'))
        return 'The CA certificate must be PEM text, from -----BEGIN CERTIFICATE----- to -----END CERTIFICATE-----.';
    }
    if (s('ca') !== undefined) next.ca = s('ca') as string;
    if (next.enabled && (next.broker === '' || brokerError(next.broker))) return "Enter the broker's address first, such as mqtt://192.168.1.10.";
    if ((next.root || ROOT_DEFAULT) === (next.prefix || 'homeassistant')) return 'The topic root and the discovery prefix must differ.';

    // mqtt_changed: what changed (no secrets)
    const what: string[] = [];
    const onoff = (v: boolean) => (v ? 'on' : 'off');
    if (next.enabled !== this.enabled) what.push(`${onoff(this.enabled)} → ${onoff(next.enabled)}`);
    if (next.broker !== this.broker) what.push(`broker ${next.broker || '(none)'}`);
    if (next.user !== this.user) what.push('user name changed');
    if (s('password') !== undefined && next.password !== this.password) what.push(next.password ? 'password changed' : 'password removed');
    if (next.ca !== this.ca) what.push('CA certificate changed');
    if (next.root !== this.root) what.push(`topic root ${next.root || 'back to the default'}`);
    if ((next.prefix || 'homeassistant') !== (this.prefix || 'homeassistant')) what.push(`discovery prefix ${next.prefix || 'homeassistant'}`);
    if (next.discovery !== this.discovery) what.push(`Home Assistant discovery ${onoff(this.discovery)} → ${onoff(next.discovery)}`);
    if (next.commands !== this.commands) what.push(`commands ${onoff(this.commands)} → ${onoff(next.commands)}`);
    const reconnect = next.enabled !== this.enabled || next.broker !== this.broker || next.user !== this.user || next.password !== this.password || next.root !== this.root || next.ca !== this.ca;
    Object.assign(this, next);
    if (what.length) this.events.push({ level: 'info', name: 'mqtt_changed', text: `MQTT: ${what.join('; ')}.` });
    if (reconnect) {
      this.sinceMs = null;
      this.failTold = false;
      if (!this.enabled) {
        this.state = 'off';
        this.text = 'MQTT is off.';
        this.connectAt = null;
      } else {
        this.state = 'connecting';
        this.text = `Connecting to ${this.broker}.`;
        this.connectAt = tMs + CONNECT_MS;
      }
    }
    return null;
  }

  /** Time passes: the pretend connection comes up (or fails by the test hook). */
  tick(tMs: number): void {
    if (!this.enabled || this.connectAt === null || tMs < this.connectAt) {
      if (this.connected()) this.counts.published++;
      return;
    }
    if (this.fail) {
      this.state = 'error';
      this.text = `${this.fail} Trying again in 2 s.`;
      this.connectAt = tMs + 2000;
      if (!this.failTold) this.events.push({ level: 'warning', name: 'mqtt_failed', text: `Cannot connect to the MQTT broker: ${this.fail}` });
      this.failTold = true;
      return;
    }
    const host = this.broker.replace(/^mqtts?:\/\//, '').replace(/\/$/, '');
    const port = /:\d+$/.test(host) ? '' : this.broker.startsWith('mqtts') ? ':8883' : ':1883';
    this.state = 'connected';
    this.text = `Connected to the MQTT broker ${host}${port} as rd6024-${DEVICE_ID}; topics under ${this.rootInUse()}/.`;
    this.sinceMs = tMs;
    this.connectAt = null;
    this.failTold = false;
    this.counts.connects++;
    this.events.push({ level: 'info', name: 'mqtt_connected', text: this.text });
  }

  /** Test hook: a message arrives on a topic under <root>/set/ (or anywhere). Returns the
      accepted command for the device to run, or null (refused: an event; not ours: nothing). */
  message(topic: string, payload: string, retained: boolean): { stop?: true; release?: true; output?: boolean; v_set?: number; i_set?: number } | null {
    if (!this.connected()) return null;
    const pre = `${this.rootInUse()}/set/`;
    if (!topic.startsWith(pre)) return null;
    const what = topic.slice(pre.length);
    const refuse = (text: string) => {
      this.counts.refused++;
      this.events.push({ level: 'warning', name: 'mqtt_command_refused', text });
      return null;
    };
    // the order of core/mqtt_commands.cpp: STOP, the topic, the payload's form, the setting, the
    // retain flag, the number
    if (what === 'stop') {
      this.counts.commands++;
      if (retained) this.events.push({ level: 'warning', name: 'mqtt_retained', text: 'STOP from a retained MQTT message (set/stop): it repeats at every connect. To clear it, publish an empty retained message to that topic (that presses STOP once more).' });
      return { stop: true };
    }
    if (!['output', 'v_set', 'i_set', 'stop_release'].includes(what)) return refuse('Unknown MQTT command topic: the commands are set/output, set/v_set, set/i_set, set/stop and set/stop_release.');
    if (what === 'output') {
      if (payload === 'OFF') {
        this.counts.commands++;
        if (retained) this.events.push({ level: 'warning', name: 'mqtt_retained', text: 'Output off from a retained MQTT message (set/output OFF): it repeats at every connect. To clear it, publish an empty retained message to that topic.' });
        return { output: false };
      }
      if (payload !== 'ON') return refuse('set/output takes ON or OFF (in capitals).');
    }
    if (what === 'stop_release' && payload !== 'PRESS') return refuse('set/stop_release takes PRESS.');
    if (!this.commands) return refuse('MQTT commands are off: only set/output OFF and set/stop are accepted. An admin can turn them on in the MQTT settings.');
    const label = what === 'output' ? 'output ON' : what;
    if (retained) return refuse(`Ignored a retained ${label} command: a stored command is never run when the controller connects. Publish commands without the retain flag.`);
    if (what === 'output') {
      this.counts.commands++;
      return { output: true };
    }
    if (what === 'stop_release') {
      this.counts.commands++;
      return { release: true };
    }
    if (payload === '') return refuse(`set/${what} needs a number; the message was empty.`);
    if (payload.length > 24) return refuse(`set/${what} needs a plain number; the message is too long to be one.`);
    if (!/^-?(0|[1-9]\d*)(\.\d+)?([eE][+-]?\d+)?$/.test(payload)) return refuse(`set/${what} needs a plain number such as 12.5 (a point for decimals, no unit, no spaces).`);
    const n = Number(payload);
    if (!Number.isFinite(n) || Math.abs(n) > 1e6) return refuse(`set/${what} needs a number within the supply's range.`);
    if (n < 0) return refuse(`set/${what} cannot be negative.`);
    this.counts.commands++;
    return what === 'v_set' ? { v_set: n === 0 ? 0 : n } : { i_set: n === 0 ? 0 : n };
  }
}

// ------------------------------------------------------------------ notifications

const I: EventLevel = 'info';
const W: EventLevel = 'warning';
const A: EventLevel = 'alarm';

/** The firmware's table (core/notify.cpp kEvents): name, level, on by default, title. */
export const KNOWN_EVENTS: [string, EventLevel, boolean, string][] = [
  ['stop', W, true, 'STOP'],
  ['stop_released', I, false, 'STOP released'],
  ['protection_tripped', A, true, 'Protection tripped'],
  ['protection_changed', I, false, 'Protection settings changed'],
  ['protection_reset', I, false, 'Protection reset'],
  ['link_lost', W, true, 'Supply not answering'],
  ['link_restored', I, false, 'Supply answers again'],
  ['psu_found', I, false, 'Supply found'],
  ['psu_failed', A, false, 'Supply service failed'],
  ['model_unknown', A, false, 'Unknown supply model'],
  ['output_on_during_stop', A, false, 'Output on during STOP'],
  ['setpoint_refused', W, false, 'Setpoint refused'],
  ['setpoint_lowered', W, false, 'Setpoint lowered'],
  ['write_failed', W, false, 'Write to the supply failed'],
  ['front_panel_change', W, false, 'Changed at the front panel'],
  ['limits_changed', I, false, 'Limits changed'],
  ['input_power', W, false, 'Input power changed'],
  ['local_on', I, false, 'Local mode on'],
  ['local_off', I, false, 'Local mode off'],
  ['sim_on', I, false, 'Simulator on'],
  ['sim_off', I, false, 'Simulator off'],
  ['charge_started', I, false, 'Charge started'],
  ['charge_phase', I, false, 'Charge phase'],
  ['charge_info', I, false, 'Charge'],
  ['charge_ir', I, false, 'Battery resistance'],
  ['charge_warning', W, false, 'Charge warning'],
  ['charge_done', I, true, 'Charge done'],
  ['charge_aborted', A, true, 'Charge aborted'],
  ['charge_resumed', I, false, 'Charge resumed'],
  ['charge_resume_refused', A, true, 'Charge not resumed'],
  ['charge_off_unconfirmed', A, true, 'Output not confirmed off'],
  ['program_started', I, false, 'Program started'],
  ['program_step', I, false, 'Program step'],
  ['program_warning', W, false, 'Program warning'],
  ['program_info', I, false, 'Program'],
  ['program_done', I, true, 'Program done'],
  ['program_aborted', A, true, 'Program aborted'],
  ['program_off_unconfirmed', A, true, 'Output not confirmed off'],
  ['program_resume_refused', A, true, 'Program not resumed'],
  ['power_started', I, false, 'Constant power started'],
  ['power_warning', W, false, 'Constant power warning'],
  ['power_info', I, false, 'Constant power'],
  ['power_done', I, true, 'Constant power done'],
  ['power_aborted', A, true, 'Constant power aborted'],
  ['power_off_unconfirmed', A, true, 'Output not confirmed off'],
  ['power_resume_refused', A, true, 'Constant power not resumed'],
  ['autooff_fired', I, true, 'Auto-off'],
  ['autooff_warning', W, false, 'Auto-off warning'],
  ['autooff_unconfirmed', A, true, 'Output not confirmed off'],
  ['autooff_rearmed', I, false, 'Auto-off re-armed'],
  ['autooff_not_rearmed', W, false, 'Auto-off not re-armed'],
  ['recording_started', I, false, 'Recording started'],
  ['recording_stopped', I, false, 'Recording stopped'],
  ['recording_resumed', W, false, 'Recording resumed'],
  ['recording_low_space', W, false, 'Recording: little space left'],
  ['recording_full', W, true, 'Recording stopped: flash full'],
  ['recording_error', A, true, 'Recording failed'],
  ['reboot', I, false, 'Controller restarted'],
  ['ota_started', I, false, 'Update started'],
  ['ota_installed', I, false, 'Update installed'],
  ['ota_failed', W, false, 'Update failed'],
  ['pin_changed', I, false, 'Admin PIN changed'],
  ['config_restored', I, false, 'Configuration restored'],
  ['button_stuck', A, false, 'Button stuck'],
  ['programs_damaged', W, false, 'Program library damaged'],
  ['batteries_damaged', W, false, 'Battery library damaged'],
  ['boot', I, false, 'Controller started'],
  ['default_credentials', W, false, 'Default PIN or password'],
  ['fs_failed', W, false, 'File system not mounted'],
  ['time_synced', I, false, 'Clock set'],
  ['wifi_connected', I, false, 'Wi-Fi connected'],
  ['wifi_disconnected', W, false, 'Wi-Fi disconnected'],
  ['wifi_failed', A, false, 'Wi-Fi failed'],
  ['interfaces_changed', I, false, 'Interfaces changed'],
  ['remote_connected', I, false, 'Interface client connected'],
  ['remote_disconnected', I, false, 'Interface client disconnected'],
  ['remote_refused', W, false, 'Interface client refused'],
  ['mqtt_connected', I, false, 'MQTT connected'],
  ['mqtt_disconnected', W, false, 'MQTT connection lost'],
  ['mqtt_failed', W, false, 'MQTT broker not reachable'],
  ['mqtt_changed', I, false, 'MQTT settings changed'],
  ['mqtt_command_refused', W, false, 'MQTT command refused'],
  ['mqtt_retained', W, false, 'Retained MQTT command'],
  ['mqtt_subscribe_failed', W, false, 'MQTT commands not subscribed'],
  ['benchlink_connected', I, false, 'Benchlink connected'],
  ['benchlink_disconnected', W, false, 'Benchlink connection lost'],
  ['benchlink_failed', W, false, 'Benchlink not reachable'],
  ['benchlink_changed', I, false, 'Benchlink settings changed'],
  ['benchlink_lost_off', W, true, 'Output off: Benchlink away'],
  ['notify_changed', I, false, 'Notification settings changed'],
];

/** On by default: the table's list, every *_off_unconfirmed, and every alarm. */
function defaultOn(name: string, level: EventLevel): boolean {
  if (level === 'alarm' || name.endsWith('_off_unconfirmed')) return true;
  return KNOWN_EVENTS.find((e) => e[0] === name)?.[2] ?? false;
}

type Channel = 'ntfy' | 'webhook';

class ChannelState {
  sent = 0;
  waiting = 0;
  dropped = 0;
  folded = 0;
  test: NotifyTestState = 'none';
  testError: string | null = null;
  lastError: string | null = null;
  testAt = 0;
  window: number[] = [];

  counts(): NotifyCounts {
    return { sent: this.sent, waiting: this.waiting, dropped: this.dropped, folded: this.folded, test: this.test, test_error: this.testError, last_error: this.lastError };
  }
}

export class MockNotify {
  ntfy = { on: false, server: 'https://ntfy.sh', topic: '', token: '' };
  webhook = { on: false, url: '', secret: '' };
  /** the owner's choices that differ from the defaults */
  choices = new Map<string, boolean>();
  ch: Record<Channel, ChannelState> = { ntfy: new ChannelState(), webhook: new ChannelState() };
  /** test hook: a channel's failure sentence (every message and test on it fails), or absent */
  fail: Partial<Record<Channel, string>> = {};
  events: Ev[] = [];

  wants(name: string, level: EventLevel): boolean {
    return this.choices.get(name) ?? defaultOn(name, level);
  }

  /** The topic and the webhook address only for an admin (they work like passwords). */
  view(mqtt: { enabled: boolean; connected: boolean; topic: string }, admin: boolean): Notify {
    return {
      ntfy: { on: this.ntfy.on, server: this.ntfy.server, topic: admin ? this.ntfy.topic : null, topic_set: this.ntfy.topic !== '', token_set: this.ntfy.token !== '', ...this.ch.ntfy.counts() },
      webhook: { on: this.webhook.on, url: admin ? this.webhook.url : null, url_set: this.webhook.url !== '', secret_set: this.webhook.secret !== '', ...this.ch.webhook.counts() },
      mqtt,
      events: KNOWN_EVENTS.map(([name, level, , title]) => ({ name, title, level, default: defaultOn(name, level), on: this.wants(name, level) })),
      device: `RD6024 (${DEVICE_ID})`,
    };
  }

  /** A new event on the controller: each channel that is on and wants it sends it (at most 6 a
      minute; the rest are folded). */
  onEvent(name: string, level: EventLevel, tMs: number): void {
    if (!this.wants(name, level)) return;
    for (const c of ['ntfy', 'webhook'] as Channel[]) {
      if (!(c === 'ntfy' ? this.ntfy.on : this.webhook.on)) continue;
      const s = this.ch[c];
      s.window = s.window.filter((t) => tMs - t < 60_000);
      if (s.window.length >= 6) {
        s.folded++;
        continue;
      }
      s.window.push(tMs);
      if (this.fail[c]) {
        s.lastError = this.fail[c] ?? null;
        s.dropped++;
      } else {
        s.lastError = null;
        s.sent++;
      }
    }
  }

  /** PUT /api/notify after the admin check: a sentence for 422, or null when applied. */
  put(body: unknown): string | null {
    if (!isObj(body)) return 'Send a JSON object.';
    const unk = unknownField(body, ['ntfy', 'webhook', 'events']);
    if (unk) return unk;
    const ntfy = { ...this.ntfy };
    const webhook = { ...this.webhook };
    const choices = new Map(this.choices);
    let tokenChanged = false;
    let secretChanged = false;
    if (body.ntfy !== undefined) {
      const n = body.ntfy;
      if (!isObj(n)) return '"ntfy" must be an object.';
      const u = unknownField(n, ['on', 'server', 'topic', 'token'], 'ntfy');
      if (u) return u;
      if (n.on !== undefined && typeof n.on !== 'boolean') return 'ntfy: "on" must be true or false.';
      for (const [k, what, max] of [['server', 'The ntfy server', 190], ['topic', 'The ntfy topic', 64], ['token', 'The ntfy access token', 128]] as const) {
        const v = n[k];
        if (v === undefined) continue;
        if (typeof v !== 'string') return `${what} must be text.`;
        if (bytes(v) > max) return `${what} is longer than ${max} characters.`;
      }
      if (typeof n.on === 'boolean') ntfy.on = n.on;
      if (typeof n.server === 'string') ntfy.server = n.server || 'https://ntfy.sh';
      if (typeof n.topic === 'string') ntfy.topic = n.topic;
      if (typeof n.token === 'string') {
        tokenChanged = n.token !== ntfy.token;
        ntfy.token = n.token;
      }
    }
    if (body.webhook !== undefined) {
      const w = body.webhook;
      if (!isObj(w)) return '"webhook" must be an object.';
      const u = unknownField(w, ['on', 'url', 'secret'], 'webhook');
      if (u) return u;
      if (w.on !== undefined && typeof w.on !== 'boolean') return 'webhook: "on" must be true or false.';
      for (const [k, what, max] of [['url', 'The webhook address', 255], ['secret', 'The webhook secret', 128]] as const) {
        const v = w[k];
        if (v === undefined) continue;
        if (typeof v !== 'string') return `${what} must be text.`;
        if (bytes(v) > max) return `${what} is longer than ${max} characters.`;
      }
      if (typeof w.on === 'boolean') webhook.on = w.on;
      if (typeof w.url === 'string') webhook.url = w.url;
      if (typeof w.secret === 'string') {
        secretChanged = w.secret !== webhook.secret;
        webhook.secret = w.secret;
      }
    }
    // a channel that is on must work (core/notify.cpp check_ntfy, check_webhook)
    const plainUrl = (u: string, max: number, noQuery: boolean) => /^https?:\/\/[^/\s]/.test(u) && /^[\x21-\x7e]+$/.test(u) && u.length <= max && !(noQuery && /[?#]/.test(u));
    // the server address is shown without admin: never credentials in it, on or off
    if (ntfy.server.includes('@')) return 'The ntfy server address may not hold a user name or password (an @): it is shown without the admin PIN. Put the credential in the access token.';
    if (ntfy.on) {
      if (!plainUrl(ntfy.server, 190, true)) return 'The ntfy server must be an http:// or https:// address of at most 190 characters, without spaces, ? or #.';
      if (!ntfy.topic) return 'The ntfy topic is missing.';
      if (!/^[A-Za-z0-9_-]{1,64}$/.test(ntfy.topic)) return 'The ntfy topic may have at most 64 letters, digits, - and _ (as ntfy allows).';
      if (ntfy.token && !/^[\x21-\x7e]{1,128}$/.test(ntfy.token)) return 'The ntfy access token must be plain text without spaces, at most 128 characters.';
    }
    if (webhook.on) {
      if (!plainUrl(webhook.url, 255, false)) return 'The webhook must be an http:// or https:// address of at most 255 characters, without spaces.';
    }
    let eventsChanged = false;
    if (body.events !== undefined) {
      const ev = body.events;
      if (!isObj(ev)) return '"events" must be an object such as {"charge_done": true, "stop": false}.';
      // As the firmware: resets first, then the choices that differ, so the 64-override room is
      // checked against the selection asked for, whatever the order of its entries.
      for (const pass of [0, 1]) {
        for (const [name, v] of Object.entries(ev)) {
          const k = KNOWN_EVENTS.find((e) => e[0] === name);
          if (!k) return `"${name.slice(0, 40)}" is not an event the controller knows.`;
          if (v !== null && typeof v !== 'boolean') return `"${name}" must be true, false or null (the default).`;
          const toDefault = v === null || v === defaultOn(name, k[1]);
          if (toDefault !== (pass === 0)) continue;
          const was = choices.get(name);
          if (toDefault) choices.delete(name);
          else {
            if (!choices.has(name) && choices.size >= 64) return 'At most 64 events can differ from the defaults.';
            choices.set(name, v as boolean);
          }
          if (choices.get(name) !== was) eventsChanged = true;
        }
      }
    }
    // notify_changed (no secrets)
    const what: string[] = [];
    if (ntfy.on !== this.ntfy.on) what.push(ntfy.on ? 'ntfy on' : 'ntfy off');
    else if (ntfy.server !== this.ntfy.server || ntfy.topic !== this.ntfy.topic) what.push('ntfy settings changed');
    if (tokenChanged) what.push(ntfy.token ? 'ntfy token changed' : 'ntfy token removed');
    if (webhook.on !== this.webhook.on) what.push(webhook.on ? 'webhook on' : 'webhook off');
    else if (webhook.url !== this.webhook.url) what.push('webhook address changed');
    if (secretChanged) what.push(webhook.secret ? 'webhook secret changed' : 'webhook secret removed');
    if (eventsChanged) what.push('the events to send changed');
    if (!ntfy.on) this.ch.ntfy = new ChannelState();
    if (!webhook.on) this.ch.webhook = new ChannelState();
    this.ntfy = ntfy;
    this.webhook = webhook;
    this.choices = choices;
    if (what.length) this.events.push({ level: 'info', name: 'notify_changed', text: `Notifications: ${what.join('; ')}.` });
    return null;
  }

  /** POST /api/notify/test: a sentence for 409, or null when a test went to every channel that is on. */
  test(tMs: number): string | null {
    const on = (['ntfy', 'webhook'] as Channel[]).filter((c) => (c === 'ntfy' ? this.ntfy.on : this.webhook.on));
    if (!on.length) return 'Switch on ntfy or the webhook first: a test goes through every channel that is on.';
    for (const c of on) {
      const s = this.ch[c];
      s.test = 'waiting';
      s.testError = null;
      s.testAt = tMs + TEST_MS;
    }
    return null;
  }

  /** Time passes: a waiting test is delivered (or fails by the test hook). */
  tick(tMs: number): void {
    for (const c of ['ntfy', 'webhook'] as Channel[]) {
      const s = this.ch[c];
      if (s.test !== 'waiting' || tMs < s.testAt) continue;
      const f = this.fail[c];
      s.test = f ? 'failed' : 'delivered';
      s.testError = f ?? null;
      if (f) s.lastError = f;
      else {
        s.sent++;
        s.lastError = null;
      }
    }
  }
}
