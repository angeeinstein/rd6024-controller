/* Settings › Benchlink against the mock device: pairing by link and code, the lines copied from the dashboard fill the form, the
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

test('benchlink: pair by link and by code, what goes wrong, and pairing again', async ({ page }) => {
  const errors = watchErrors(page);
  const link = `https://benchlink.example.com/device/connect/pair#${'Q'.repeat(22)}`; // made up
  expect((await post(page, '/api/_mock', { benchlink_reset: true, link: 'ok' })).ok()).toBe(true);
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/settings/benchlink');
  await unlock(page);
  const input = page.getByTestId('benchlink-pair-input');
  const go = page.getByTestId('benchlink-pair');
  await expect(go).toBeDisabled();
  await expect(page.getByTestId('benchlink-pair-hub')).toHaveCount(0);
  await input.fill('hello');
  await go.click();
  await expect(page.getByTestId('benchlink-pair-error')).toContainText('not a pairing link or a code of 8 digits');

  // a code needs the address; not reachable: it can be sent again as it is
  await input.fill('1234 5678');
  await go.click();
  await expect(page.getByTestId('benchlink-pair-error')).toContainText('also needs the address');
  await page.getByTestId('benchlink-pair-hub').fill('benchlink.example.com');
  await shot(page, 'benchlink-pair-code');
  await post(page, '/api/_mock', { benchlink_pair: 'unreachable' });
  await go.click();
  await expect(page.getByTestId('benchlink-pairing')).toBeVisible();
  await expect(page.getByTestId('benchlink-pair-error')).toContainText('not reachable at benchlink.example.com');
  await expect(input).toHaveValue('1234 5678');
  await post(page, '/api/_mock', { benchlink_pair: 'refused' });
  await go.click();
  await expect(page.getByTestId('benchlink-pair-error')).toContainText('wrong, used or expired');
  await expect(input).toHaveValue('');
  await expect(page.getByTestId('benchlink-state')).toHaveText('Off');

  // a link
  await post(page, '/api/_mock', { benchlink_pair: 'ok' });
  await input.fill(link);
  await expect(page.getByTestId('benchlink-pair-hub')).toHaveCount(0);
  await go.click();
  await expect(page.getByTestId('benchlink-paired')).toHaveText('Paired with benchlink.example.com as rd6024.');
  await expect(page.getByTestId('benchlink-state')).toHaveText('Connected');
  await expect(input).toHaveValue('');
  await shot(page, 'benchlink-paired');

  // once more: asked first
  await input.fill(link);
  await go.click();
  await expect(page.getByRole('dialog')).toContainText('belongs to Benchlink already, as rd6024');
  await page.getByRole('dialog').getByRole('button', { name: 'Pair again' }).click();
  await expect(page.getByTestId('benchlink-paired')).toHaveText('Paired with benchlink.example.com as rd6024-2.');
  await page.setViewportSize({ width: 360, height: 740 });
  expect(await page.evaluate<number>('document.documentElement.scrollWidth')).toBeLessThanOrEqual(360);
  await shot(page, 'benchlink-pair-phone');
  expect(errors).toEqual([]);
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

  // by hand, without pairing: something else pasted is not taken; the three lines fill the fields, and the key leaves the text
  await page.getByText('Enter a key by hand').click();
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

for (const end of ['ok', 'refused'] as const)
  for (const wait of [0, 2500])
    test(`benchlink: the answer to Pair is lost (${end}, after ${wait} ms): the result counts`, async ({ page }) => {
      await post(page, '/api/_mock', { benchlink_reset: true });
      await post(page, '/api/_mock', { benchlink_pair: end });
      await page.goto('/settings/benchlink');
      await page.getByTestId('unlock').click();
      for (const d of '1234') await page.getByTestId('pin-dialog').getByRole('button', { name: d, exact: true }).click();
      await page.getByTestId('pin-dialog').getByRole('button', { name: 'Unlock' }).click();
      await page.route('**/api/benchlink/pair', async (r) => {
        await r.fetch();
        await new Promise((f) => setTimeout(f, wait));
        await r.abort();
      });
      await page.getByTestId('benchlink-pair-input').fill(`https://benchlink.example.com/device/connect/pair#${'Q'.repeat(22)}`);
      await page.getByTestId('benchlink-pair').click();
      if (end === 'ok') await expect(page.getByTestId('benchlink-paired')).toContainText('Paired');
      else await expect(page.getByTestId('benchlink-pair-error')).toContainText('wrong, used or expired');
    });

test('the restart sheet waits while the controller still answers before its restart', async ({ page }) => {
  await page.goto('/settings/device');
  await page.route('**/api/system/reboot', (r) => r.fulfill({ status: 200, json: { ok: true } })); // answered, and held for a pairing
  const t = ((await (await page.request.get('/api/status')).json()) as { t_ms: number }).t_ms;
  await page.route('**/api/status', async (r) => {
    const a = await r.fetch();
    await r.fulfill({ response: a, json: { ...((await a.json()) as object), t_ms: t + 3_600_000 } }); // running for an hour
  });
  await page.getByTestId('reboot').click();
  await page.getByTestId('confirm').getByRole('button').last().click();
  const pin = page.getByTestId('pin-dialog');
  await expect(pin.or(page.getByTestId('reboot-sheet'))).toBeVisible();
  if (await pin.isVisible()) {
    for (const d of '1234') await pin.getByRole('button', { name: d, exact: true }).click();
    await pin.getByRole('button', { name: 'Unlock' }).click();
  }
  await expect(page.getByTestId('reboot-sheet')).toContainText('finishing what it does');
  await page.unroute('**/api/status');
  await post(page, '/api/_mock', { reboot: true });
  await page.waitForEvent('load', { timeout: 30_000 });
  await expect(page.getByTestId('reboot-sheet')).toHaveCount(0);
});
