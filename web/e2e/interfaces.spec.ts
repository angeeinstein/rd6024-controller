/* Settings › Interfaces against the mock device: unlock as admin, SCPI to read only, an allowed
   network (a wrong one first), the address strings for the chosen host, Modbus TCP to control
   (with its question), a fake client in the list and the status bar's remote chip, on the
   Control screen and on a phone down to 320 px with STOP fully visible, greyed while stale; then
   everything off again. Set SHOTS_DIR to keep screenshots. */
import { expect, test, type ConsoleMessage, type Page } from '@playwright/test';
import { mkdirSync } from 'node:fs';
import { join } from 'node:path';

const SHOTS = process.env.SHOTS_DIR;
if (SHOTS) mkdirSync(SHOTS, { recursive: true });
const H = { 'X-RD6024': '1' };
const post = (page: Page, path: string, data?: unknown) => page.request.post(path, { data, headers: H });
const tab = (page: Page, t: string) => page.locator(`[data-testid="tab-${t}"]:visible`);

/** Console errors and exceptions; the HTTP error statuses a test provokes on purpose are allowed. */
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
  if (SHOTS) await page.screenshot({ path: join(SHOTS, `${name}.png`) });
}

/** STOP is inside the window, whole: its right edge at most the width, its left edge at 0 or more. */
async function stopVisible(page: Page, width: number): Promise<void> {
  const stop = page.getByTestId('stop');
  await expect(stop).toBeVisible();
  const box = await stop.boundingBox();
  expect(box).not.toBeNull();
  expect(box!.x).toBeGreaterThanOrEqual(0);
  expect(box!.x + box!.width).toBeLessThanOrEqual(width);
  expect(box!.width).toBeGreaterThanOrEqual(60);
}

test.afterAll(async ({ request }) => {
  await request.post('/api/_mock', { data: { interfaces_reset: true, link: 'ok' }, headers: H });
});

test('interfaces: read only, allowed clients, addresses, a client and the remote chip, all off again', async ({ page, context }) => {
  const errors = watchErrors(page);
  expect((await post(page, '/api/_mock', { interfaces_reset: true, link: 'ok' })).ok()).toBe(true);
  await context.grantPermissions(['clipboard-read', 'clipboard-write']);
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/settings/interfaces');

  // the warning first, everything off, the addresses with the controller's shared name
  await expect(page.getByTestId('if-warning')).toContainText('These protocols have no login.');
  await expect(page.getByTestId('if-summary')).toHaveText('All interfaces are off.');
  for (const n of ['scpi', 'modbus_tcp', 'rtu_bridge']) await expect(page.getByTestId(`if-${n}-off`)).toHaveAttribute('aria-checked', 'true');
  await expect(page.getByTestId('if-scpi-address')).toContainText('TCPIP::rd6024.local::5025::SOCKET');
  await expect(page.getByTestId('if-rtu_bridge-address')).toContainText('socket://rd6024.local:8899');
  await expect(page.getByTestId('if-bridge-unchecked')).toContainText('original Riden PC software');

  // unlock as admin
  await page.getByTestId('unlock').click();
  const pin = page.getByTestId('pin-dialog');
  for (const d of '1234') await page.keyboard.press(d);
  await pin.getByRole('button', { name: 'Unlock' }).click();
  await expect(pin).toHaveCount(0);

  // SCPI to read only
  await page.getByTestId('if-scpi-read').click();
  await expect(page.getByTestId('if-scpi-read')).toHaveAttribute('aria-checked', 'true');
  // the controller's event interfaces_changed is the confirmation, as a toast
  await expect(page.locator('.toast').filter({ hasText: 'SCPI: off → read only.' })).toBeVisible();
  await expect(page.getByTestId('if-scpi-clients')).toContainText('No program is connected.');

  // an allowed network: the address that is not the network's first one is refused in the page
  await expect(page.getByTestId('if-allow-empty')).toBeVisible();
  await page.getByTestId('if-allow-input').fill('192.168.1.20/24');
  await page.getByTestId('if-allow-add').click();
  await expect(page.getByTestId('if-allow-error')).toHaveText('“192.168.1.20/24” is not the start of its network: write 192.168.1.0/24 for the whole network, or 192.168.1.20 for this one address.');
  await page.getByTestId('if-allow-input').fill('192.168.1.0/24');
  await page.getByTestId('if-allow-input').press('Enter');
  await expect(page.getByTestId('if-allow-list')).toContainText('192.168.1.0/24');
  await expect(page.locator('.toast').filter({ hasText: 'allow list: 1 entry.' })).toBeVisible();
  await expect(page.getByTestId('if-allow-error')).toHaveCount(0);

  // the address strings follow the chosen host: by IP address now
  await page.getByTestId('if-host').getByRole('radio', { name: '192.168.1.50' }).click();
  await expect(page.getByTestId('if-scpi-address')).toContainText('TCPIP::192.168.1.50::5025::SOCKET');
  await expect(page.getByTestId('if-scpi-address')).toContainText('TCPIP::192.168.1.50::INSTR');
  await expect(page.getByTestId('if-modbus_tcp-address')).toContainText('192.168.1.50:502');
  await page.getByTestId('if-scpi-address').getByRole('button', { name: 'Copy TCPIP::192.168.1.50::5025::SOCKET' }).click();
  await expect(page.locator('.toast').filter({ hasText: 'Copied TCPIP::192.168.1.50::5025::SOCKET' })).toBeVisible();
  expect(await page.evaluate('navigator.clipboard.readText()')).toBe('TCPIP::192.168.1.50::5025::SOCKET');

  // Modbus TCP to control asks first
  await page.getByTestId('if-modbus_tcp-control').click();
  const ask = page.getByTestId('confirm');
  await expect(ask).toContainText('Allow control through Modbus TCP?');
  await expect(ask).toContainText('from an allowed client');
  await ask.getByRole('button', { name: 'Allow control' }).click();
  await expect(page.getByTestId('if-modbus_tcp-control')).toHaveAttribute('aria-checked', 'true');
  await shot(page, 'interfaces-desktop');

  // a fake client connects: listed with its address and how, and the remote chip shows
  expect((await post(page, '/api/_mock', { remote_clients: [{ interface: 'scpi', address: '192.168.1.20', via: 'socket' }] })).ok()).toBe(true);
  const client = page.getByTestId('if-scpi-clients').getByTestId('if-client');
  await expect(client).toContainText('192.168.1.20');
  await expect(client).toContainText('raw socket');
  await expect(client).toContainText(/since \d\d:\d\d:\d\d \(\d+ s\)|connected \d+ s ago/);
  await expect(page.getByTestId('if-summary')).toContainText('1 program is connected now.');
  await expect(page.getByTestId('remote-chip')).toHaveText('1 remote client');

  // on the Control screen
  await tab(page, 'control').click();
  await expect(page.getByTestId('remote-chip')).toBeVisible();
  await expect(page.getByTestId('remote-chip')).toHaveText('1 remote client');
  await expect(page.getByTestId('remote-chip')).not.toHaveClass(/stale/);

  // on a phone: a line under the status bar instead of the chip; STOP keeps its room down to 320 px
  await page.setViewportSize({ width: 360, height: 740 });
  await expect(page.getByTestId('remote-chip')).toBeHidden();
  await expect(page.getByTestId('remote-banner')).toBeVisible();
  await expect(page.getByTestId('remote-banner')).toContainText('1 remote client');
  await stopVisible(page, 360);
  await page.setViewportSize({ width: 320, height: 640 });
  await expect(page.getByTestId('remote-banner')).toBeVisible();
  await stopVisible(page, 320);
  // the line does not reach into the status bar
  const bar = await page.getByTestId('statusbar').boundingBox();
  const line = await page.getByTestId('remote-banner').boundingBox();
  expect(line!.y).toBeGreaterThanOrEqual(bar!.y + bar!.height - 1);
  await shot(page, 'interfaces-control-320');

  // greyed out while the values are not current
  await post(page, '/api/_mock', { link: 'lost' });
  await expect(page.getByTestId('remote-banner')).toHaveClass(/stale/);
  await post(page, '/api/_mock', { link: 'ok' });
  await expect(page.getByTestId('remote-banner')).not.toHaveClass(/stale/);

  // a second client: the count follows
  await post(page, '/api/_mock', {
    remote_clients: [
      { interface: 'scpi', address: '192.168.1.20', via: 'socket' },
      { interface: 'modbus_tcp', address: '192.168.1.30' },
    ],
  });
  await expect(page.getByTestId('remote-banner')).toContainText('2 remote clients');
  await stopVisible(page, 320);

  // the line opens the Interfaces page, where it is not shown
  await page.getByTestId('remote-banner').click();
  await expect(page).toHaveURL(/\/settings\/interfaces$/);
  await expect(page.getByTestId('remote-banner')).toHaveCount(0);
  await expect(page.getByTestId('if-modbus_tcp-clients').getByTestId('if-client')).toContainText('192.168.1.30');
  await shot(page, 'interfaces-phone-320');

  // everything off again: the clients are disconnected, the chip goes
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.getByTestId('if-scpi-off').click();
  await expect(page.getByTestId('if-scpi-off')).toHaveAttribute('aria-checked', 'true');
  await expect(page.getByTestId('if-scpi-clients')).toContainText('None: the port is closed.');
  await page.getByTestId('if-modbus_tcp-off').click();
  await expect(page.getByTestId('if-modbus_tcp-off')).toHaveAttribute('aria-checked', 'true');
  await expect(page.getByTestId('remote-chip')).toHaveCount(0);
  await page.getByRole('button', { name: 'Remove 192.168.1.0/24' }).click();
  await expect(page.getByTestId('if-allow-empty')).toBeVisible();
  await expect(page.getByTestId('if-summary')).toHaveText('All interfaces are off.');

  // help opens from the page
  await page.getByRole('button', { name: 'Help: Settings: Interfaces' }).click();
  await expect(page.getByTestId('help-sheet')).toContainText('These protocols have no login.');
  await expect(page.getByTestId('help-sheet')).toContainText('SYST:STOP');

  expect(errors).toEqual([]);
});

test('interfaces: a change asks for the PIN; the controller’s 401 and 422 sentences are shown', async ({ page }) => {
  const errors = watchErrors(page, [401, 422]);
  expect((await post(page, '/api/_mock', { interfaces_reset: true })).ok()).toBe(true);
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/settings/interfaces');
  // without admin: the PIN first; cancelled, nothing changes
  await page.getByTestId('if-rtu_bridge-read').click();
  const pin = page.getByTestId('pin-dialog');
  await expect(pin).toContainText('Changing the instrument interfaces needs the admin PIN.');
  await page.keyboard.press('Escape');
  await expect(pin).toHaveCount(0);
  await expect(page.getByTestId('if-rtu_bridge-off')).toHaveAttribute('aria-checked', 'true');
  // with the PIN the change goes through
  await page.getByTestId('if-rtu_bridge-read').click();
  for (const d of '1234') await page.keyboard.press(d);
  await page.keyboard.press('Enter');
  await expect(page.getByTestId('if-rtu_bridge-read')).toHaveAttribute('aria-checked', 'true');

  // the controller refuses (422): its sentence under the card, nothing changes
  await page.route('**/api/interfaces', (route) =>
    route.request().method() === 'PUT' ? route.fulfill({ status: 422, contentType: 'application/json', body: JSON.stringify({ error: 'The controller refused this on purpose.' }) }) : route.fallback(),
  );
  await page.getByTestId('if-rtu_bridge-control').click();
  await page.getByTestId('confirm').getByRole('button', { name: 'Allow control' }).click();
  await expect(page.getByTestId('if-rtu_bridge-error')).toHaveText('The controller refused this on purpose.');
  await expect(page.getByTestId('if-rtu_bridge-read')).toHaveAttribute('aria-checked', 'true');
  await page.unroute('**/api/interfaces');

  // the admin session ran out (401): the PIN dialog shows the controller's sentence, then retries
  let once = true;
  await page.route('**/api/interfaces', (route) => {
    if (route.request().method() === 'PUT' && once) {
      once = false;
      return route.fulfill({ status: 401, contentType: 'application/json', body: JSON.stringify({ error: 'Your admin session ended. Enter the PIN again.' }) });
    }
    return route.fallback();
  });
  await page.getByTestId('if-rtu_bridge-off').click();
  await expect(pin).toContainText('Your admin session ended. Enter the PIN again.');
  for (const d of '1234') await page.keyboard.press(d);
  await page.keyboard.press('Enter');
  await expect(page.getByTestId('if-rtu_bridge-off')).toHaveAttribute('aria-checked', 'true');
  await expect(page.getByTestId('if-rtu_bridge-error')).toHaveCount(0);
  await page.unroute('**/api/interfaces');

  // the controller's own sentence for a bad mode
  const r = await page.request.put('/api/interfaces', { data: { scpi: { mode: 'on' } }, headers: H });
  expect(r.status()).toBe(422);
  expect(((await r.json()) as { error: string }).error).toBe('“on” is not a mode for SCPI: use "off", "read" or "control".');
  expect(errors).toEqual([]);
});
