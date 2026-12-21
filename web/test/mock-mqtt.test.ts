/* The mock's MQTT and notifications follow docs/spec/api.md "MQTT" and "Notifications": GET and
   PUT (admin, 401, 422 with the controller's sentences), secrets never sent back, the pretend
   connection and state.mqtt, commands with their refusals, the event list with its defaults, the
   counts and the test. */
import { describe, expect, it } from 'vitest';
import { ADMIN_PIN, MockDevice } from '../mock/device';
import type { DevEvent, Mqtt, Notify, WsServerMsg } from '../src/api/types';

function device() {
  let t = 1_000_000;
  const d = new MockDevice({ now: () => t });
  const call = (method: string, path: string, body?: unknown, cookie?: string) => d.handle({ method, path, query: {}, body, cookie, csrf: true });
  const cookie = (call('POST', '/api/admin/unlock', { pin: ADMIN_PIN }).headers?.['Set-Cookie'] ?? '').split(';')[0];
  const mqtt = () => (call('GET', '/api/mqtt').body as { mqtt: Mqtt }).mqtt;
  const notify = () => (call('GET', '/api/notify').body as { notify: Notify }).notify;
  const notifyAdmin = () => (call('GET', '/api/notify', undefined, cookie).body as { notify: Notify }).notify;
  const putMqtt = (body: unknown) => call('PUT', '/api/mqtt', body, cookie);
  const putNotify = (body: unknown) => call('PUT', '/api/notify', body, cookie);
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
  return { d, call, cookie, mqtt, notify, notifyAdmin, putMqtt, putNotify, hook, events, advance };
}

const errorOf = (r: { body?: unknown }) => (r.body as { error: string }).error;

describe('mock: MQTT', () => {
  it('starts off, with the default root, prefix and client id, and no secrets', () => {
    const { mqtt } = device();
    expect(mqtt()).toEqual({
      enabled: false,
      broker: '',
      user: '',
      password_set: false,
      ca_set: false,
      root: 'rd6024/1a2b3c',
      root_default: 'rd6024/1a2b3c',
      prefix: 'homeassistant',
      discovery: true,
      commands: false,
      client_id: 'rd6024-1a2b3c',
      device_id: '1a2b3c',
      status: { state: 'off', text: 'MQTT is off.', since_ms: null },
      counts: { published: 0, commands: 0, refused: 0, connects: 0 },
    });
  });

  it('needs the admin PIN to change anything', () => {
    const { call, mqtt } = device();
    const r = call('PUT', '/api/mqtt', { enabled: true });
    expect(r.status).toBe(401);
    expect(errorOf(r)).toBe('This needs the admin PIN.');
    expect(mqtt().enabled).toBe(false);
  });

  it('refuses with the controller’s sentences', () => {
    const { putMqtt } = device();
    const cases: [unknown, string][] = [
      [[1], 'Send a JSON object.'],
      [{ host: 'x' }, 'Unknown field "host".'],
      [{ enabled: 'yes' }, '"enabled" must be true or false.'],
      [{ broker: 5 }, '"broker" must be text.'],
      [{ enabled: true }, "Enter the broker's address first, such as mqtt://192.168.1.10."],
      [{ broker: 'tcp://x' }, 'The broker address must start with mqtt:// (plain) or mqtts:// (TLS), such as mqtt://192.168.1.10.'],
      [{ root: 'lab/#' }, 'The topic root must not contain + or #: they are wildcards.'],
      [{ prefix: '/ha' }, 'The discovery prefix must not start with /.'],
      [{ root: 'homeassistant' }, 'The topic root and the discovery prefix must differ.'],
      [{ ca: 'MIIB' }, 'The CA certificate must be PEM text, from -----BEGIN CERTIFICATE----- to -----END CERTIFICATE-----.'],
      [{ user: 'u'.repeat(65) }, 'The MQTT user name may have at most 64 characters and no control characters.'],
    ];
    for (const [body, sentence] of cases) {
      const r = putMqtt(body);
      expect(r.status, JSON.stringify(body)).toBe(422);
      expect(errorOf(r)).toBe(sentence);
    }
  });

  it('keeps the password and the certificate secret; "" removes them', () => {
    const { putMqtt, mqtt, events } = device();
    // A made-up value, built at run time so secret scanners do not take it for a real password.
    const testPassword = ['test', 'only', 'value'].join('-');
    expect(putMqtt({ broker: 'mqtts://broker.example.com', user: 'ha', password: testPassword, ca: '-----BEGIN CERTIFICATE-----\nMIIB\n-----END CERTIFICATE-----' }).status).toBe(200);
    const m = mqtt();
    expect(m.password_set).toBe(true);
    expect(m.ca_set).toBe(true);
    expect(JSON.stringify(m)).not.toContain(testPassword);
    expect(JSON.stringify(m)).not.toContain('MIIB');
    expect(events().map((e) => e.text)).toEqual(['MQTT: broker mqtts://broker.example.com; user name changed; password changed; CA certificate changed.']);
    expect(putMqtt({ user: 'ha2' }).status).toBe(200);
    expect(mqtt().password_set).toBe(true); // left out: kept
    expect(putMqtt({ password: '', ca: '' }).status).toBe(200);
    expect(mqtt().password_set).toBe(false);
    expect(mqtt().ca_set).toBe(false);
  });

  it('connects after it is switched on, says so in state.mqtt and as an event', () => {
    const { putMqtt, mqtt, events, advance, d } = device();
    expect(putMqtt({ broker: 'mqtt://192.168.1.10', enabled: true }).status).toBe(200);
    expect(mqtt().status.state).toBe('connecting');
    expect(d.state().mqtt).toEqual({ enabled: true, connected: false });
    events();
    advance(1000);
    const m = mqtt();
    expect(m.status.state).toBe('connected');
    expect(m.status.text).toBe('Connected to the MQTT broker 192.168.1.10:1883 as rd6024-1a2b3c; topics under rd6024/1a2b3c/.');
    expect(m.counts.connects).toBe(1);
    expect(d.state().mqtt).toEqual({ enabled: true, connected: true });
    expect(d.status(false).mqtt).toEqual({ enabled: true, connected: true });
    expect(events().map((e) => e.name)).toContain('mqtt_connected');
    expect(putMqtt({ enabled: false }).status).toBe(200);
    expect(mqtt().status).toEqual({ state: 'off', text: 'MQTT is off.', since_ms: null });
  });

  it('shows why the broker refused, once as an event, and when it tries again', () => {
    const { putMqtt, mqtt, events, advance, hook } = device();
    hook({ mqtt_fail: 'The broker refused the user name or the password.' });
    putMqtt({ broker: 'mqtt://192.168.1.10', enabled: true });
    events();
    advance(1000);
    expect(mqtt().status).toMatchObject({ state: 'error', text: 'The broker refused the user name or the password. Trying again in 2 s.' });
    advance(2500);
    const ev = events().filter((e) => e.name === 'mqtt_failed');
    expect(ev.length).toBe(1);
    expect(ev[0].level).toBe('warning');
  });

  it('runs commands as the controller does: STOP always, the rest only with commands on', () => {
    const { putMqtt, advance, hook, d, events, mqtt } = device();
    putMqtt({ broker: 'mqtt://192.168.1.10', enabled: true });
    advance(1000);
    events();
    // STOP with commands off, any payload, retained
    hook({ mqtt_message: { topic: 'rd6024/1a2b3c/set/stop', payload: '', retained: true } });
    expect(d.state().stop_latched).toBe(true);
    expect(events().filter((e) => e.name === 'mqtt_retained').map((e) => e.text)).toEqual([
      'STOP from a retained MQTT message (set/stop): it repeats at every connect. To clear it, publish an empty retained message to that topic (that presses STOP once more).',
    ]);
    // v_set with commands off: refused with the core's sentence
    hook({ mqtt_message: { topic: 'rd6024/1a2b3c/set/v_set', payload: '12' } });
    let refused = events().filter((e) => e.name === 'mqtt_command_refused');
    expect(refused.map((e) => e.text)).toEqual(['MQTT commands are off: only set/output OFF and set/stop are accepted. An admin can turn them on in the MQTT settings.']);
    // with commands on: a number goes through the guard
    putMqtt({ commands: true });
    hook({ mqtt_message: { topic: 'rd6024/1a2b3c/set/stop_release', payload: 'PRESS' } });
    expect(d.state().stop_latched).toBe(false);
    hook({ mqtt_message: { topic: 'rd6024/1a2b3c/set/v_set', payload: '7.5' } });
    expect(d.state().out.v_set).toBe(7.5);
    hook({ mqtt_message: { topic: 'rd6024/1a2b3c/set/v_set', payload: '12 V' } });
    hook({ mqtt_message: { topic: 'rd6024/1a2b3c/set/output', payload: 'ON', retained: true } });
    hook({ mqtt_message: { topic: 'rd6024/1a2b3c/set/nothing', payload: '1' } });
    hook({ mqtt_message: { topic: 'other/topic', payload: '1' } }); // not ours: nothing
    refused = events().filter((e) => e.name === 'mqtt_command_refused');
    expect(refused.map((e) => e.text)).toEqual([
      'set/v_set needs a plain number such as 12.5 (a point for decimals, no unit, no spaces).',
      'Ignored a retained output ON command: a stored command is never run when the controller connects. Publish commands without the retain flag.',
      'Unknown MQTT command topic: the commands are set/output, set/v_set, set/i_set, set/stop and set/stop_release.',
    ]);
    expect(mqtt().counts).toMatchObject({ commands: 3, refused: 4 });
  });
});

describe('mock: notifications', () => {
  it('lists every known event with title, level, default and choice; both channels off', () => {
    const { notify } = device();
    const n = notify();
    expect(n.ntfy).toMatchObject({ on: false, server: 'https://ntfy.sh', topic: null, topic_set: false, token_set: false, sent: 0, test: 'none' });
    expect(n.webhook).toMatchObject({ on: false, url: null, url_set: false, secret_set: false });
    expect(n.device).toBe('RD6024 (1a2b3c)');
    const byName = Object.fromEntries(n.events.map((e) => [e.name, e]));
    expect(byName.charge_done).toEqual({ name: 'charge_done', title: 'Charge done', level: 'info', default: true, on: true });
    expect(byName.setpoint_refused).toMatchObject({ default: false, on: false });
    expect(byName.model_unknown).toMatchObject({ level: 'alarm', default: true, on: true }); // every alarm
    expect(byName.mqtt_command_refused).toMatchObject({ title: 'MQTT command refused', default: false });
    expect(new Set(n.events.map((e) => e.name)).size).toBe(n.events.length);
  });

  it('refuses a channel that cannot work, with the controller’s sentences', () => {
    const { putNotify, call } = device();
    expect(call('PUT', '/api/notify', { ntfy: { on: true } }).status).toBe(401);
    const cases: [unknown, string][] = [
      [{ ntfy: { on: true } }, 'The ntfy topic is missing.'],
      [{ ntfy: { on: true, topic: 'a b' } }, 'The ntfy topic may have at most 64 letters, digits, - and _ (as ntfy allows).'],
      [{ ntfy: { on: true, server: 'ntfy.sh', topic: 'x' } }, 'The ntfy server must be an http:// or https:// address of at most 190 characters, without spaces, ? or #.'],
      [{ ntfy: { colour: 'red' } }, 'Unknown field "colour" in ntfy.'],
      [{ webhook: { on: true, url: 'ftp://x' } }, 'The webhook must be an http:// or https:// address of at most 255 characters, without spaces.'],
      [{ webhook: { secret: 's'.repeat(129) } }, 'The webhook secret is longer than 128 characters.'],
      [{ events: { no_such_event: true } }, '"no_such_event" is not an event the controller knows.'],
      [{ events: { stop: 'yes' } }, '"stop" must be true, false or null (the default).'],
      [{ other: 1 }, 'Unknown field "other".'],
    ];
    for (const [body, sentence] of cases) {
      const r = putNotify(body);
      expect(r.status, JSON.stringify(body)).toBe(422);
      expect(errorOf(r)).toBe(sentence);
    }
  });

  it('shows the ntfy topic and the webhook address only to an admin', () => {
    const { putNotify, notify, notifyAdmin } = device();
    expect(putNotify({ ntfy: { topic: 'rd6024-private' }, webhook: { url: 'http://ha.local:8123/api/webhook/abc123' } }).status).toBe(200);
    const anyone = notify();
    expect(anyone.ntfy).toMatchObject({ topic: null, topic_set: true });
    expect(anyone.webhook).toMatchObject({ url: null, url_set: true });
    expect(JSON.stringify(anyone)).not.toMatch(/rd6024-private|abc123/);
    const admin = notifyAdmin();
    expect(admin.ntfy.topic).toBe('rd6024-private');
    expect(admin.webhook.url).toBe('http://ha.local:8123/api/webhook/abc123');
  });

  it('keeps the token and the secret secret, and records the change without them', () => {
    const { putNotify, notify, events } = device();
    expect(putNotify({ ntfy: { on: true, topic: 'rd6024-test', token: 'tk_secret' }, webhook: { url: 'http://ha.local/hook', secret: 'hush', on: true } }).status).toBe(200);
    const n = notify();
    expect(n.ntfy.token_set).toBe(true);
    expect(n.webhook.secret_set).toBe(true);
    expect(JSON.stringify(n)).not.toMatch(/tk_secret|hush/);
    const ev = events().find((e) => e.name === 'notify_changed');
    expect(ev?.text).toBe('Notifications: ntfy on; ntfy token changed; webhook on; webhook secret changed.');
    expect(ev?.text).not.toMatch(/tk_secret|hush/);
  });

  it('per-event choices; the default or null goes back to the default', () => {
    const { putNotify, notify } = device();
    expect(putNotify({ events: { stop: false, write_failed: true } }).status).toBe(200);
    let byName = Object.fromEntries(notify().events.map((e) => [e.name, e]));
    expect(byName.stop.on).toBe(false);
    expect(byName.write_failed.on).toBe(true);
    expect(putNotify({ events: { stop: null, write_failed: false } }).status).toBe(200);
    byName = Object.fromEntries(notify().events.map((e) => [e.name, e]));
    expect(byName.stop.on).toBe(true);
    expect(byName.write_failed.on).toBe(false);
  });

  it('sends the wanted events, at most 6 a minute; the rest are folded', () => {
    const { putNotify, notify, d, call } = device();
    putNotify({ ntfy: { on: true, topic: 'rd6024-test' } });
    // STOP is on the default list, STOP released is not: 9 STOPs within a minute
    for (let k = 0; k < 9; k++) {
      d.stop();
      call('POST', '/api/stop/release', {});
    }
    const n = notify().ntfy;
    expect(n.sent).toBe(6);
    expect(n.folded).toBe(3);
  });

  it('a test goes to every channel that is on and says delivered or why not', () => {
    const { call, cookie, putNotify, notify, advance, hook } = device();
    let r = call('POST', '/api/notify/test', {}, cookie);
    expect(r.status).toBe(409);
    expect(errorOf(r)).toBe('Switch on ntfy or the webhook first: a test goes through every channel that is on.');
    putNotify({ ntfy: { on: true, topic: 'rd6024-test' }, webhook: { on: true, url: 'http://ha.local/hook' } });
    hook({ notify_fail: { webhook: 'ha.local answered HTTP 404: check the address.' } });
    r = call('POST', '/api/notify/test', {}, cookie);
    expect(r.status).toBe(200);
    expect(notify().ntfy.test).toBe('waiting');
    advance(1500);
    const n = notify();
    expect(n.ntfy).toMatchObject({ test: 'delivered', test_error: null });
    expect(n.webhook).toMatchObject({ test: 'failed', test_error: 'ha.local answered HTTP 404: check the address.' });
  });

  it('shows the MQTT event topic and whether MQTT is on', () => {
    const { putMqtt, notify } = device();
    expect(notify().mqtt).toEqual({ enabled: false, connected: false, topic: 'rd6024/1a2b3c/event' });
    putMqtt({ broker: 'mqtt://x', root: 'lab/psu', enabled: true });
    expect(notify().mqtt).toMatchObject({ enabled: true, topic: 'lab/psu/event' });
  });

  // Codex review: a full filter and a restore that names a changed event first. Resets are applied
  // before changes, so the room is checked against the selection asked for.
  it('restores a selection whatever the order of its entries, with every override slot in use', () => {
    const { putNotify, notifyAdmin } = device();
    const others = notifyAdmin().events.filter((e) => e.name !== 'stop');
    const flip: Record<string, boolean> = {};
    for (const e of others.slice(-64)) flip[e.name] = !e.default;
    expect(putNotify({ events: flip }).status).toBe(200);
    expect(notifyAdmin().events.filter((e) => e.on !== e.default)).toHaveLength(64);
    const restore: Record<string, boolean> = { stop: false };
    for (const e of others) restore[e.name] = e.default;
    expect(putNotify({ events: restore }).status).toBe(200);
    const changed = notifyAdmin().events.filter((e) => e.on !== e.default).map((e) => e.name);
    expect(changed).toEqual(['stop']);
  });

  // Codex review: the server address is shown without admin, so no credentials in it, on or off.
  it('refuses a user name or password in the ntfy server address, also with the channel off', () => {
    const { putNotify, notify } = device();
    for (const on of [false, true]) {
      const r = putNotify({ ntfy: { on, server: 'https://alice:private@example.org', topic: 'rd6024-test' } });
      expect(r.status).toBe(422);
      expect(errorOf(r)).toMatch(/^The ntfy server address may not hold a user name or password/);
    }
    expect(JSON.stringify(notify())).not.toContain('private');
  });
});
