/* Settings › MQTT and Settings › Notifications against the mock device: unlock as admin, a broker
   address refused in the page, then saved with a password that is never shown again; MQTT on and
   connected, the status bar's chip on a desktop and a phone (STOP fully visible); a broker that
   refuses, shown as "Not connected" and "MQTT offline"; commands allowed after the question. Then
   ntfy with a made-up topic, a webhook refused and then taken, a test delivered on one channel and
   failed on the other, an event switched off and back to the defaults. Set SHOTS_DIR to keep
   screenshots. */
import { expect, test, type ConsoleMessage, type Page } from '@playwright/test';
import { mkdirSync } from 'node:fs';
import { join } from 'node:path';

const SHOTS = process.env.SHOTS_DIR;
if (SHOTS) mkdirSync(SHOTS, { recursive: true });
const H = { 'X-RD6024': '1' };
const post = (page: Page, path: string, data?: unknown) => page.request.post(path, { data, headers: H });

function watchErrors(page: Page, allowStatus: number[] = []): string[] {
  const errors: string[] = [];
  page.on('console', (m: ConsoleMessage) => {
    if (m.type() !== 'error') return;
    const st = /status of (\d{3})/.exec(m.text());
    if (st && allowStatus.includes(Number(st[1]))) return;
    errors.push(`console: ${m.text()}`);
  });
  page.on('pageerror', (e) => errors.push(`exception: ${e.message}`));
  return errors;
}

async function shot(page: Page, name: string): Promise<void> {
  if (SHOTS) await page.screenshot({ path: join(SHOTS, `${name}.png`), fullPage: true });
}

async function unlock(page: Page): Promise<void> {
  await page.getByTestId('unlock').click();
  const pin = page.getByTestId('pin-dialog');
  for (const d of '1234') await page.keyboard.press(d);
  await pin.getByRole('button', { name: 'Unlock' }).click();
  await expect(pin).toHaveCount(0);
}

test.afterAll(async ({ request }) => {
  await request.post('/api/_mock', { data: { mqtt_reset: true, mqtt_fail: null, notify_fail: null }, headers: H });
});

test('mqtt: broker, password kept secret, connected, the status bar chip, a refusing broker, commands', async ({ page }) => {
  const errors = watchErrors(page, [422]);
  expect((await post(page, '/api/_mock', { mqtt_reset: true, mqtt_fail: null, link: 'ok' })).ok()).toBe(true);
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/settings/mqtt');
  await expect(page.getByTestId('mqtt-state')).toHaveText('Off');
  await expect(page.getByTestId('mqtt-status')).toContainText('MQTT is off.');
  await expect(page.getByTestId('mqtt-chip')).toHaveCount(0);
  await unlock(page);

  // a broker address without mqtt:// is refused in the page, with the controller's sentence
  const broker = page.getByTestId('mqtt-broker');
  await page.getByTestId('mqtt-broker-input').fill('192.168.1.10');
  await page.getByTestId('mqtt-broker-save').click();
  await expect(page.getByTestId('mqtt-broker-error')).toHaveText('The broker address must start with mqtt:// (plain) or mqtts:// (TLS), such as mqtt://192.168.1.10.');
  await page.getByTestId('mqtt-broker-input').fill('mqtt://192.168.1.10');
  await expect(broker).toContainText('Plain, not encrypted: 192.168.1.10, port 1883.');
  await page.getByTestId('mqtt-user-input').fill('homeassistant');
  await page.getByTestId('mqtt-password-input').fill(['test', 'only', 'value'].join('-')); // made up
  await page.getByTestId('mqtt-broker-save').click();
  await expect(page.locator('.toast').filter({ hasText: 'MQTT: broker mqtt://192.168.1.10; user name changed; password changed.' })).toBeVisible();
  // the password is never shown again: the field is empty, the label says it is set
  await expect(page.getByTestId('mqtt-password-input')).toHaveValue('');
  await expect(broker).toContainText('Password (set)');
  await expect(page.getByTestId('mqtt-password-remove')).toBeVisible();

  // MQTT on: connected within a second, the chip in the status bar
  await page.getByRole('switch', { name: 'MQTT on' }).click();
  await expect(page.getByTestId('mqtt-state')).toHaveText('Connected');
  await expect(page.getByTestId('mqtt-status')).toContainText('Connected to the MQTT broker 192.168.1.10:1883 as rd6024-1a2b3c; topics under rd6024/1a2b3c/.');
  await expect(page.getByTestId('mqtt-chip')).toBeVisible();
  await expect(page.getByTestId('mqtt-chip')).toHaveAttribute('title', /connected to the broker/);
  await expect(page.getByTestId('mqtt-topic-list')).toContainText('rd6024/1a2b3c/state');
  await expect(page.getByTestId('mqtt-topic-list')).not.toContainText('set/v_set');
  await shot(page, 'mqtt-connected');

  // a broker that refuses: a new root reconnects, the page and the chip say it
  expect((await post(page, '/api/_mock', { mqtt_fail: 'The broker refused the user name or the password.' })).ok()).toBe(true);
  await page.getByTestId('mqtt-root-input').fill('lab/#');
  await page.getByTestId('mqtt-root-save').click();
  await expect(page.getByTestId('mqtt-root-error')).toHaveText('The topic root must not contain + or #: they are wildcards.');
  await page.getByTestId('mqtt-root-input').fill('lab/psu');
  await page.getByTestId('mqtt-root-save').click();
  await expect(page.getByTestId('mqtt-state')).toHaveText('Not connected');
  await expect(page.getByTestId('mqtt-status')).toContainText('The broker refused the user name or the password. Trying again in 2 s.');
  await expect(page.getByTestId('mqtt-chip').locator('.long')).toHaveText('MQTT offline');
  await expect(page.getByTestId('mqtt-chip').locator('.long')).toBeVisible();
  await expect(page.getByTestId('mqtt-topic-list')).toContainText('lab/psu/state');
  await shot(page, 'mqtt-refused');

  // on a phone: the short chip, STOP whole
  await page.setViewportSize({ width: 360, height: 760 });
  await expect(page.getByTestId('mqtt-chip').locator('.short')).toBeVisible();
  await expect(page.getByTestId('mqtt-chip').locator('.long')).toBeHidden();
  const box = await page.getByTestId('stop').boundingBox();
  expect(box).not.toBeNull();
  expect(box!.x + box!.width).toBeLessThanOrEqual(360);
  await page.setViewportSize({ width: 1280, height: 900 });

  // the broker accepts again; commands after the question
  expect((await post(page, '/api/_mock', { mqtt_fail: null })).ok()).toBe(true);
  await expect(page.getByTestId('mqtt-state')).toHaveText('Connected', { timeout: 15_000 });
  await page.getByRole('switch', { name: 'Commands from MQTT' }).click();
  await page.getByRole('button', { name: 'Allow commands' }).click();
  await expect(page.getByTestId('mqtt-commands')).toContainText('Allowed');
  await expect(page.getByTestId('mqtt-topic-list')).toContainText('lab/psu/set/v_set');

  // MQTT off: the chip goes
  await page.getByRole('switch', { name: 'MQTT on' }).click();
  await expect(page.getByTestId('mqtt-state')).toHaveText('Off');
  await expect(page.getByTestId('mqtt-chip')).toHaveCount(0);
  expect(errors).toEqual([]);
});

test('notifications: ntfy, a webhook, a test on both channels, the event list', async ({ page }) => {
  const errors = watchErrors(page, [409, 422]);
  expect((await post(page, '/api/_mock', { mqtt_reset: true, notify_fail: null, link: 'ok' })).ok()).toBe(true);
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/settings/notifications');
  await expect(page.getByTestId('notify-test')).toBeDisabled();
  await expect(page.getByTestId('notify-mqtt')).toContainText('MQTT is off.');
  await unlock(page);

  // ntfy with a made-up topic
  await page.getByTestId('ntfy-random').click();
  await expect(page.getByTestId('ntfy-topic-input')).toHaveValue(/^rd6024-[a-z0-9]{20}$/);
  await page.getByRole('switch', { name: 'ntfy on' }).click();
  await expect(page.getByTestId('notify-ntfy')).toContainText('ntfy on');
  await expect(page.getByTestId('ntfy-status')).toContainText('0 sent since the controller started.');
  await expect(page.getByTestId('notify-ntfy')).toContainText('In the ntfy app, subscribe to');

  // a webhook address that cannot work is refused in the page; a good one is taken
  await page.getByTestId('webhook-url-input').fill('ftp://ha.local/hook');
  await page.getByRole('switch', { name: 'Webhook on' }).click();
  await expect(page.getByTestId('webhook-error')).toHaveText('The webhook must be an http:// or https:// address of at most 255 characters, without spaces.');
  await page.getByTestId('webhook-url-input').fill('http://ha.local/hook');
  await page.getByTestId('webhook-secret-input').fill('hush');
  await page.getByRole('switch', { name: 'Webhook on' }).click();
  await expect(page.getByTestId('notify-webhook')).toContainText('Webhook on');
  await expect(page.getByTestId('notify-webhook')).toContainText('Secret (set)');
  await expect(page.getByTestId('webhook-secret-input')).toHaveValue('');

  // a test: delivered on ntfy, failed on the webhook with the reason
  expect((await post(page, '/api/_mock', { notify_fail: { webhook: 'ha.local answered HTTP 404: check the address.' } })).ok()).toBe(true);
  await page.getByTestId('notify-test').click();
  await expect(page.getByTestId('ntfy-status')).toContainText('Test: delivered.');
  await expect(page.getByTestId('webhook-status')).toContainText('Test failed: ha.local answered HTTP 404: check the address.');
  await expect(page.getByTestId('ntfy-status')).toContainText('1 sent since the controller started.');
  await shot(page, 'notify-test');

  // the event list: STOP is on by default; off, then back to the defaults
  const ev = page.getByTestId('notify-events');
  await expect(page.getByTestId('ev-stop')).toBeChecked();
  await expect(page.getByTestId('ev-setpoint_refused')).not.toBeChecked();
  await expect(page.getByTestId('ev-model_unknown')).toBeChecked(); // every alarm
  await page.getByTestId('ev-stop').click();
  await expect(page.getByTestId('ev-stop')).not.toBeChecked();
  await expect(ev).toContainText('1 event differs from the default.');
  await page.getByTestId('events-defaults').click();
  await expect(page.getByTestId('ev-stop')).toBeChecked();
  await expect(ev).toContainText('All as by default.');

  // locked again: the topic and the address are not shown any more
  await page.getByTestId('notify').getByRole('button', { name: 'Lock' }).click();
  await expect(page.getByTestId('ntfy-topic-input')).toBeDisabled();
  await expect(page.getByTestId('ntfy-topic-input')).toHaveValue('');
  await expect(page.getByTestId('ntfy-topic-input')).toHaveAttribute('placeholder', 'Set: unlock to see or change it');
  await expect(page.getByTestId('webhook-url-input')).toHaveValue('');
  await expect(page.getByTestId('notify-ntfy')).toContainText('ntfy on');

  // the help article opens from the card
  await page.getByTestId('notify').getByRole('button', { name: /help/i }).click();
  await expect(page.getByText('Not too many messages')).toBeVisible();
  expect(errors).toEqual([]);
});
