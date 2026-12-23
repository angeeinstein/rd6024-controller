/* Settings › Benchlink against the mock device: the lines copied from the dashboard fill the form, the
   key is never shown again, the connection and the status bar's chip on a desktop and a phone (STOP
   fully visible), a refused key, the time after which the output goes off, and "Forget". Set
   SHOTS_DIR to keep screenshots. */
import { expect, test, type ConsoleMessage, type Page } from '@playwright/test';
import { mkdirSync } from 'node:fs';
import { join } from 'node:path';

const SHOTS = process.env.SHOTS_DIR;
if (SHOTS) mkdirSync(SHOTS, { recursive: true });
const H = { 'X-RD6024': '1' };
const post = (page: Page, path: string, data?: unknown) => page.request.post(path, { data, headers: H });
const KEY = 'k'.repeat(43); // made up
const lines = (id: string) => `static const char* HUB_URL = "wss://benchlink.example.com";\nstatic const char* DEVICE_ID = "${id}";\nstatic const char* DEVICE_KEY = "${KEY}";`;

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
  await request.post('/api/_mock', { data: { benchlink_reset: true }, headers: H });
});

test('benchlink: paste the lines, connect, the chip, a refused key, output off after a time, forget', async ({ page }) => {
  const errors = watchErrors(page, [422]);
  expect((await post(page, '/api/_mock', { benchlink_reset: true, link: 'ok' })).ok()).toBe(true);
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/settings/benchlink');
  await expect(page.getByTestId('benchlink-state')).toHaveText('Off');
  await expect(page.getByTestId('benchlink-chip')).toHaveCount(0);
  await shot(page, 'benchlink-off');
  await unlock(page);

  // switched on with nothing set: the controller says what is missing
  await page.getByRole('switch', { name: 'Benchlink on' }).click();
  await expect(page.getByTestId('benchlink-enabled-error')).toHaveText('Enter the Benchlink address first, such as wss://benchlink.example.com.');

  // something else pasted is not taken; the three lines fill the fields, and the key leaves the text
  await page.getByTestId('benchlink-lines').fill('hello');
  await expect(page.getByTestId('benchlink-lines-note')).toContainText('These are not the three lines');
  await page.getByTestId('benchlink-lines').fill(lines('psu-rd6024'));
  await expect(page.getByTestId('benchlink-lines')).toHaveValue('');
  await expect(page.getByTestId('benchlink-hub')).toHaveValue('wss://benchlink.example.com');
  await expect(page.getByTestId('benchlink-device')).toHaveValue('psu-rd6024');
  await expect(page.getByTestId('benchlink-key')).toHaveAttribute('type', 'password');
  await page.getByTestId('benchlink-save').click();

  await expect(page.getByTestId('benchlink-state')).toHaveText('Connected');
  await expect(page.getByTestId('benchlink-status')).toContainText('Connected to benchlink.example.com as psu-rd6024.');
  await expect(page.getByRole('switch', { name: 'Benchlink on' })).toHaveAttribute('aria-checked', 'true');
  await expect(page.getByTestId('benchlink-key')).toHaveValue('');
  await expect(page.getByTestId('benchlink-enabled-error')).toHaveCount(0); // the refusal from before
  await expect(page.getByTestId('benchlink-connection')).toContainText('Device key (set)');
  await expect(page.getByTestId('benchlink-chip')).toBeVisible();
  await shot(page, 'benchlink-connected');

  // another device ID needs its own key
  await page.getByTestId('benchlink-device').fill('PSU 2');
  await page.getByTestId('benchlink-save').click();
  await expect(page.getByTestId('benchlink-connection-error')).toContainText('The device ID has 1 to 64 lowercase letters');
  await page.getByTestId('benchlink-device').fill('psu-2');
  await page.getByTestId('benchlink-save').click();
  await expect(page.getByTestId('benchlink-connection-error')).toContainText('Enter the device key again');

  // the output goes off after a time: saved at once, what is typed above stays
  await expect(page.getByTestId('benchlink-off-after')).toHaveValue('');
  await page.getByTestId('benchlink-off-after').selectOption('300');
  await expect(page.getByTestId('benchlink-away')).toContainText('When Benchlink has been away for 5 minutes, the output is switched off once');
  await expect(page.getByTestId('benchlink-device')).toHaveValue('psu-2');

  // a refused key: the page and the chip say it, on a phone too, where STOP keeps its room
  expect((await post(page, '/api/_mock', { benchlink_fail: 'HTTP 401' })).ok()).toBe(true);
  await page.getByTestId('benchlink-key').fill(KEY);
  await page.getByTestId('benchlink-save').click();
  await expect(page.getByTestId('benchlink-state')).toHaveText('Not connected');
  await expect(page.getByTestId('benchlink-status')).toContainText('benchlink.example.com refused the device ID or the key.');
  await expect(page.getByTestId('benchlink-chip').locator('.long')).toHaveText('Benchlink offline');
  await page.setViewportSize({ width: 360, height: 740 });
  await expect(page.getByTestId('benchlink-chip')).toBeVisible();
  const stop = await page.getByRole('button', { name: 'STOP' }).first().boundingBox();
  expect(stop && stop.x >= 0 && stop.x + stop.width <= 360).toBe(true);
  expect(await page.evaluate<number>('document.documentElement.scrollWidth')).toBeLessThanOrEqual(360);
  await shot(page, 'benchlink-phone');

  // forget: asked once more, then everything is empty and off
  await page.getByTestId('benchlink-forget').click();
  await page.getByRole('dialog').getByRole('button', { name: 'Forget' }).click();
  await expect(page.getByTestId('benchlink-state')).toHaveText('Off');
  await expect(page.getByTestId('benchlink-hub')).toHaveValue('');
  await expect(page.getByTestId('benchlink-forget')).toHaveCount(0);
  await expect(page.getByTestId('benchlink-chip')).toHaveCount(0);
  expect(errors).toEqual([]);
});
