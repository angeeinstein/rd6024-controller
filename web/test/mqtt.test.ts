/* MQTT and notifications in the UI (src/lib/mqtt.ts, src/lib/notify.ts): the controller's checks
   with its sentences (the vectors of test_host/test_mqtt_topics.cpp and core/notify.cpp), compared
   with the mock's own implementation, the topic list, the event groups and the words for a
   channel; state.mqtt in the store. */
import { describe, expect, it } from 'vitest';
import { MockDevice } from '../mock/device';
import { brokerProblem, caProblem, parseBroker, passwordProblem, rootProblem, topicLines, userProblem } from '../src/lib/mqtt';
import { countsText, groupEvents, ntfyProblem, randomTopic, testText, webhookProblem } from '../src/lib/notify';
import { applyStatus, selectMqtt, useApp } from '../src/store/app';
import type { Mqtt, NotifyEvent, Status, SupplyState } from '../src/api/types';
import { ADMIN_PIN } from '../mock/device';

/** The mock's answer to PUT /api/mqtt {broker}: its own implementation of the same rule. */
function mockBrokerProblem(url: string): string | null {
  const d = new MockDevice({ now: () => 1_000_000 });
  const call = (method: string, path: string, body?: unknown, cookie?: string) => d.handle({ method, path, query: {}, body, cookie, csrf: true });
  const cookie = (call('POST', '/api/admin/unlock', { pin: ADMIN_PIN }).headers?.['Set-Cookie'] ?? '').split(';')[0];
  const r = call('PUT', '/api/mqtt', { broker: url }, cookie);
  return r.status === 200 ? null : (r.body as { error: string }).error;
}

describe('the broker address', () => {
  it.each([
    ['mqtt://192.168.1.10', false, '192.168.1.10', 1883],
    ['mqtts://broker.example.com', true, 'broker.example.com', 8883],
    ['mqtt://homeassistant.local:1884/', false, 'homeassistant.local', 1884],
    ['mqtts://[fd00::1]:8884', true, 'fd00::1', 8884],
    ['mqtt://my_broker:65535', false, 'my_broker', 65535],
  ])('reads %s', (url, tls, host, port) => {
    expect(brokerProblem(url)).toBeNull();
    expect(mockBrokerProblem(url)).toBeNull();
    expect(parseBroker(url)).toEqual({ tls, host, port });
  });

  const scheme = 'The broker address must start with mqtt:// (plain) or mqtts:// (TLS), such as mqtt://192.168.1.10.';
  const port = 'The broker port must be a number from 1 to 65535, such as mqtt://192.168.1.10:1883.';
  const ipv6 = 'An IPv6 address in the broker address must be in brackets, such as mqtt://[fd00::1].';
  const path = 'The broker address must end after the host name and the port: no path.';
  it.each([
    ['', 'The broker address is missing, such as mqtt://192.168.1.10.'],
    ['192.168.1.10', scheme],
    ['tcp://192.168.1.10', scheme],
    ['MQTT://x', scheme],
    ['mqtt://user:pw@host', 'Put the user name and the password in their own fields, not in the broker address.'],
    ['mqtt://', 'The broker address needs a host name or an IP address after the //.'],
    ['mqtt://:1883', 'The broker address needs a host name or an IP address after the //.'],
    ['mqtt://my broker', "The broker's host name may only have letters, digits, dots, - and _ (no spaces)."],
    ['mqtt://häst', "The broker's host name may only have letters, digits, dots, - and _ (no spaces)."],
    ['mqtt://host:', port],
    ['mqtt://host:0', port],
    ['mqtt://host:01883', port],
    ['mqtt://host:65536', port],
    ['mqtt://host:123456', port],
    ['mqtt://host:18a3', port],
    ['mqtt://host/mqtt', path],
    ['mqtt://host:1883/x', path],
    ['mqtt://[]', ipv6],
    ['mqtt://[fd00::1', ipv6],
    [`mqtt://${'a'.repeat(101)}`, "The broker's host name is longer than 100 characters."],
    [`mqtt://${'a'.repeat(122)}`, 'The broker address is longer than 128 characters.'],
  ])('refuses %j with the controller’s sentence', (url, sentence) => {
    expect(brokerProblem(url)).toBe(sentence);
    // "" is "no broker" for PUT (allowed while MQTT is off): the mock checks it on "enabled"
    if (url) expect(mockBrokerProblem(url)).toBe(sentence);
    expect(parseBroker(url)).toBeNull();
  });
});

describe('the topic root and the discovery prefix', () => {
  it.each(['rd6024/1a2b3c', 'lab/bench-2/psu_a', 'x', 'a'.repeat(64)])('accepts %s', (r) => {
    expect(rootProblem(r)).toBeNull();
  });

  it.each([
    ['', 'The topic root is empty.'],
    ['a'.repeat(65), 'The topic root is longer than 64 characters.'],
    ['lab/+/psu', 'The topic root must not contain + or #: they are wildcards.'],
    ['lab/#', 'The topic root must not contain + or #: they are wildcards.'],
    ['/lab', 'The topic root must not start with /.'],
    ['lab/', 'The topic root must not end with /.'],
    ['lab//psu', 'The topic root must not contain an empty level (//).'],
    ['$SYS/x', 'The topic root must not start with $: such topics belong to the broker.'],
    ['my lab', 'The topic root may only use letters, digits and the signs of plain ASCII, without spaces.'],
    ['läb', 'The topic root may only use letters, digits and the signs of plain ASCII, without spaces.'],
  ])('refuses %j', (r, sentence) => {
    expect(rootProblem(r)).toBe(sentence);
  });

  it('names the prefix in its sentences', () => {
    expect(rootProblem('/ha', 'discovery prefix')).toBe('The discovery prefix must not start with /.');
  });
});

describe('user name, password, certificate', () => {
  it('takes up to 64 bytes without control characters', () => {
    expect(userProblem('')).toBeNull();
    expect(userProblem('u'.repeat(64))).toBeNull();
    expect(userProblem('u'.repeat(65))).toBe('The MQTT user name may have at most 64 characters and no control characters.');
    expect(userProblem('a\nb')).not.toBeNull();
    expect(passwordProblem('p w ä!')).toBeNull();
    expect(passwordProblem('p'.repeat(65))).toBe('The MQTT password may have at most 64 characters and no control characters.');
    expect(passwordProblem('a\x7f')).not.toBeNull();
  });

  it('wants PEM text for the certificate', () => {
    expect(caProblem('-----BEGIN CERTIFICATE-----\nMIIB\n-----END CERTIFICATE-----\n')).toBeNull();
    expect(caProblem('MIIB...')).toBe('The CA certificate must be PEM text, from -----BEGIN CERTIFICATE----- to -----END CERTIFICATE-----.');
    expect(caProblem('x'.repeat(6145))).toBe('The CA certificate is longer than 6144 characters.');
  });
});

describe('the topics', () => {
  it('lists the published topics, STOP, and the commands only when they are on', () => {
    const off = topicLines('lab/psu', false).map((t) => t.topic);
    expect(off).toEqual(['lab/psu/status', 'lab/psu/state', 'lab/psu/charge', 'lab/psu/run', 'lab/psu/recording', 'lab/psu/event', 'lab/psu/set/stop', 'lab/psu/set/output']);
    const on = topicLines('lab/psu', true).map((t) => t.topic);
    expect(on).toContain('lab/psu/set/v_set');
    expect(on).toContain('lab/psu/set/stop_release');
  });
});

describe('notification channels', () => {
  it('checks ntfy as the controller does', () => {
    expect(ntfyProblem({ server: 'https://ntfy.sh', topic: 'rd6024-abc_1' })).toBeNull();
    expect(ntfyProblem({ server: 'http://ntfy.local:8080/base', topic: 'x', token: 'tk_abc' })).toBeNull();
    expect(ntfyProblem({ server: 'https://alice:private@example.org', topic: 'x' })).toMatch(/^The ntfy server address may not hold a user name or password/);
    const server = 'The ntfy server must be an http:// or https:// address of at most 190 characters, without spaces, ? or #.';
    expect(ntfyProblem({ server: 'ntfy.sh', topic: 'x' })).toBe(server);
    expect(ntfyProblem({ server: 'https://ntfy.sh?x=1', topic: 'x' })).toBe(server);
    expect(ntfyProblem({ server: 'https://', topic: 'x' })).toBe(server);
    expect(ntfyProblem({ server: `https://${'a'.repeat(190)}`, topic: 'x' })).toBe(server);
    expect(ntfyProblem({ server: 'https://ntfy.sh', topic: '' })).toBe('The ntfy topic is missing.');
    expect(ntfyProblem({ server: 'https://ntfy.sh', topic: 'my topic' })).toBe('The ntfy topic may have at most 64 letters, digits, - and _ (as ntfy allows).');
    expect(ntfyProblem({ server: 'https://ntfy.sh', topic: 'a'.repeat(65) })).not.toBeNull();
    expect(ntfyProblem({ server: 'https://ntfy.sh', topic: 'x', token: 'has space' })).toBe('The ntfy access token must be plain text without spaces, at most 128 characters.');
  });

  it('checks the webhook as the controller does', () => {
    expect(webhookProblem({ url: 'http://homeassistant.local:8123/api/webhook/abc?x=1' })).toBeNull();
    expect(webhookProblem({ url: 'ftp://x' })).toBe('The webhook must be an http:// or https:// address of at most 255 characters, without spaces.');
    expect(webhookProblem({ url: 'https://x', secret: 's'.repeat(129) })).toBe('The webhook secret may have at most 128 characters.');
  });

  it('makes up a topic ntfy accepts and nobody guesses', () => {
    const t = randomTopic();
    expect(t).toMatch(/^rd6024-[a-z0-9]{20}$/);
    expect(ntfyProblem({ server: 'https://ntfy.sh', topic: t })).toBeNull();
    expect(randomTopic()).not.toBe(t);
  });

  it('says what the test did and what the counts mean', () => {
    expect(testText({ test: 'none', test_error: null })).toBeNull();
    expect(testText({ test: 'waiting', test_error: null })).toBe('Test: sending…');
    expect(testText({ test: 'delivered', test_error: null })).toMatch(/delivered/);
    expect(testText({ test: 'failed', test_error: 'ntfy.sh answered HTTP 500.' })).toBe('Test failed: ntfy.sh answered HTTP 500.');
    expect(countsText({ sent: 3, waiting: 0, dropped: 0, folded: 0 })).toBe('3 sent since the controller started.');
    expect(countsText({ sent: 3, waiting: 1, dropped: 2, folded: 4 })).toBe('3 sent, 1 waiting, 2 could not be delivered, 4 folded into “more events” since the controller started.');
  });

  it('groups the events, the supply first, every event once', () => {
    const ev = (name: string): NotifyEvent => ({ name, title: name, level: 'info', default: false, on: false });
    const names = ['stop', 'charge_done', 'program_done', 'power_aborted', 'autooff_fired', 'recording_full', 'mqtt_command_refused', 'remote_refused', 'wifi_failed', 'boot', 'link_lost'];
    const g = groupEvents(names.map(ev));
    expect(g.map((x) => x.title)).toEqual(['The supply', 'Charging', 'Programs and constant power', 'Auto-off', 'Recording', 'MQTT, Benchlink, interfaces and notifications', 'Network and controller']);
    expect(g[0].events.map((e) => e.name)).toEqual(['stop', 'link_lost']);
    expect(g.flatMap((x) => x.events).length).toBe(names.length);
  });
});

describe('state.mqtt in the store', () => {
  it('takes it from the status and lets the WebSocket state win', () => {
    const status = { fw: { version: '0.1.0', ui_hash: 'x' }, mqtt: { enabled: true, connected: false } } as unknown as Status;
    useApp.setState({ supply: null, status: null, uiHash: null });
    applyStatus(status, 1);
    expect(selectMqtt(useApp.getState())).toEqual({ enabled: true, connected: false });
    useApp.setState({ supply: { mqtt: { enabled: true, connected: true } } as unknown as SupplyState });
    expect(selectMqtt(useApp.getState())).toEqual({ enabled: true, connected: true });
    useApp.setState({ supply: {} as SupplyState, status: {} as Status });
    expect(selectMqtt(useApp.getState())).toBeNull(); // firmware without MQTT
  });

  it('the mock shows MQTT off at first', () => {
    const d = new MockDevice({ now: () => 1 });
    const m = (d.handle({ method: 'GET', path: '/api/mqtt', query: {}, csrf: true }).body as { mqtt: Mqtt }).mqtt;
    expect(m.enabled).toBe(false);
    expect(d.state().mqtt).toEqual({ enabled: false, connected: false });
  });
});
