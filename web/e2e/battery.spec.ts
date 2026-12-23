/* The Battery screen against the mock device: add a battery, a refused and a passed check, a
   charge that runs through its phases to done (the mock's battery time runs fast), Stop charge,
   STOP from the status bar, the history, and delete. The mock's simulated supply gets a battery
   as its load (POST /api/sim), and the resistor back at the end. Set SHOTS_DIR to keep
   screenshots of the running charge. */
import { expect, test, type ConsoleMessage, type Page } from '@playwright/test';
import { mkdirSync } from 'node:fs';
import { join } from 'node:path';

const SHOTS = process.env.SHOTS_DIR;
if (SHOTS) mkdirSync(SHOTS, { recursive: true });

const post = (page: Page, path: string, data?: unknown) => page.request.post(path, { data, headers: { 'X-RD6024': '1' } });

function watchErrors(page: Page, allowStatus: number[] = []): string[] {
  const errors: string[] = [];
  page.on('console', (m: ConsoleMessage) => {
    if (m.type() !== 'error') return;
    // a failed request is reported by the response listener below, with its method and URL
    if (/status of \d{3}/.test(m.text())) return;
    errors.push(`console: ${m.text()}`);
  });
  page.on('response', (r) => {
    if (r.status() >= 400 && !allowStatus.includes(r.status()))
      errors.push(`HTTP ${r.status()} ${r.request().method()} ${new URL(r.url()).pathname}`);
  });
  page.on('pageerror', (e) => errors.push(`exception: ${e.message}`));
  return errors;
}

async function shot(page: Page, name: string): Promise<void> {
  if (SHOTS) await page.screenshot({ path: join(SHOTS, `${name}.png`), fullPage: false });
}

/** STOP stays fully on screen while a charge runs (the charger chip must not push it out). */
async function stopVisible(page: Page, width: number): Promise<void> {
  const box = await page.getByTestId('stop').boundingBox();
  expect(box).not.toBeNull();
  expect(box!.x + box!.width).toBeLessThanOrEqual(width);
}

/** A clean mock: no batteries, a 4-cell NMC battery at 30 % as the simulated load, battery time
    `speed` times faster than real time. */
async function setup(page: Page, speed: number): Promise<void> {
  await post(page, '/api/charge/stop');
  await post(page, '/api/stop/release');
  await post(page, '/api/local', { on: false });
  await post(page, '/api/output', { on: false });
  expect((await post(page, '/api/_mock', { clear_batteries: true, charge_speed: speed, link: 'ok', library_ok: true, battery_mode: true })).ok()).toBe(true);
  expect((await post(page, '/api/admin/unlock', { pin: '1234' })).ok()).toBe(true);
  const sim = await post(page, '/api/sim', { enabled: true, load: 'battery', battery: { profile_id: 'li-ion-nmc-4v20', cells: 4, capacity_ah: 5, soc: 0.3, temp_probe: false } });
  expect(sim.ok()).toBe(true);
}

async function addByApi(page: Page, name: string, cells = 4): Promise<string> {
  const r = await post(page, '/api/batteries', { name, profile_id: 'li-ion-nmc-4v20', cells, capacity_ah: 5, max_charge_a: null, has_bms: true, temp_probe: false, notes: '' });
  expect(r.ok()).toBe(true);
  return ((await r.json()) as { battery: { id: string } }).battery.id;
}

test.afterAll(async ({ request }) => {
  const h = { 'X-RD6024': '1' };
  await request.post('/api/charge/stop', { headers: h });
  await request.post('/api/stop/release', { headers: h });
  await request.post('/api/_mock', { data: { sim_resistor: true, charge_speed: 60, link: 'ok', library_ok: true }, headers: h });
});

test('add a battery, a refused and a passed check, charge to done, history', async ({ page }) => {
  const errors = watchErrors(page, [409, 422]);
  await setup(page, 500);
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/battery');
  await expect(page.getByTestId('bat-library')).toContainText('No batteries yet');

  // add: 3 cells on purpose (the simulated battery has 4)
  await page.getByTestId('bat-add').click();
  const dlg = page.getByTestId('bat-dialog');
  await dlg.getByTestId('bat-save').click();
  await expect(dlg.getByText('The name must have 1 to 31 characters (fewer with accents or symbols).')).toBeVisible();
  await dlg.getByTestId('bat-name').fill('E2E pack');
  await dlg.getByTestId('bat-profile').selectOption('li-ion-nmc-4v20');
  await dlg.getByTestId('bat-cells').fill('3');
  await dlg.getByTestId('bat-capacity').fill('5');
  await expect(dlg.getByTestId('bat-profile-summary')).toContainText('charged to 12.60 V');
  await dlg.getByRole('switch', { name: 'It has a BMS or a balancing circuit' }).click();
  await dlg.getByTestId('bat-save').click();
  await expect(dlg).toHaveCount(0);
  await expect(page.getByTestId('bat-row')).toHaveCount(1);
  await expect(page.getByTestId('bat-detail')).toContainText('E2E pack');
  await expect(page.getByTestId('profile-card')).toContainText('Values the profile’s notes mark as to verify');
  await expect(page.getByTestId('profile-table')).toContainText('12.60 V');

  // the check refuses 3 cells and names the counts that fit
  await page.getByTestId('bat-charge').click();
  const sd = page.getByTestId('start-dialog');
  await expect(sd.getByTestId('charge-check')).toBeDisabled();
  await sd.getByTestId('term-output').click();
  await sd.getByTestId('charge-check').click();
  await expect(sd.getByTestId('check-result')).toContainText('Refused.');
  await expect(sd.getByTestId('check-result')).toContainText('too high for 3 cells of NMC');
  await expect(sd.getByTestId('check-plausible')).toContainText('4 to 7 cells');
  await expect(sd.getByTestId('charge-start')).toBeDisabled();
  await sd.getByRole('button', { name: 'Cancel' }).click();

  // fix the battery: 4 cells
  await page.getByTestId('bat-edit').click();
  await dlg.getByTestId('bat-cells').fill('4');
  await dlg.getByTestId('bat-save').click();
  await expect(dlg).toHaveCount(0);

  await page.getByTestId('bat-charge').click();
  await sd.getByTestId('term-output').click();
  await sd.getByTestId('charge-check').click();
  await expect(sd.getByTestId('check-result')).toContainText('Ready: 4 cells of NMC, to 16.80 V at 2.50 A');
  // a change after the check needs a new check
  await sd.getByTestId('term-battery').click();
  await expect(sd.getByTestId('charge-start')).toBeDisabled();
  await sd.getByTestId('term-output').click();
  await expect(sd.getByTestId('charge-start')).toBeEnabled();
  await sd.getByTestId('charge-start').click();
  await expect(sd).toHaveCount(0);

  // running: the phase strip, the status bar, the backstop
  const card = page.getByTestId('session-card');
  await expect(card).toHaveAttribute('data-outcome', 'running');
  await expect(page.getByTestId('charger-chip')).toContainText('Charging');
  await stopVisible(page, 1280);
  await expect(page.getByTestId('phase-strip').locator('.st.now')).toHaveText('constant current');
  await expect(page.getByTestId('backstop-notset-cutoff_temp_c').or(page.getByTestId('backstop-notset-max_power_w')).first()).toContainText('not set on the supply (register not known yet)');
  await expect(page.getByTestId('sess-ir')).toContainText('mΩ ±');
  await shot(page, 'battery-desktop-running');
  await expect(page.getByTestId('phase-strip').locator('.st.now')).toHaveText('constant voltage', { timeout: 30_000 });
  await expect(page.getByTestId('phase-strip').locator('.st.done').first()).toHaveText('constant current');
  await expect(card).toHaveAttribute('data-outcome', 'done', { timeout: 30_000 });
  await expect(page.getByTestId('session-outcome')).toContainText('Done: the current fell below the end current.');
  await expect(page.getByTestId('charger-chip')).toHaveCount(0);
  await expect(page.getByTestId('session-row')).toHaveCount(1);
  await expect(page.getByTestId('session-row').first()).toContainText('charged');
  await page.getByTestId('session-close').click();
  await expect(page.getByTestId('session-card')).toHaveCount(0);
  expect(errors).toEqual([]);
});

test('Stop charge ends a running charge; STOP from the status bar ends it too', async ({ page }) => {
  const errors = watchErrors(page, [409]);
  await setup(page, 20);
  const id = await addByApi(page, 'E2E stop');
  await page.setViewportSize({ width: 360, height: 740 });
  await page.goto('/battery');
  await expect(page.getByTestId('bat-row')).toHaveCount(1);
  await page.setViewportSize({ width: 320, height: 640 });
  await stopVisible(page, 320);
  await page.setViewportSize({ width: 360, height: 740 });

  const start = async () => {
    const r = await post(page, '/api/charge/start', { battery_id: id, profile_id: null, options: { terminal: 'output', current_a: null, finish_by_utc: null, storage: false, equalize: false, maintain: true } });
    expect(r.ok()).toBe(true);
  };
  await start();
  const card = page.getByTestId('session-card');
  await expect(card).toHaveAttribute('data-outcome', 'running');
  await expect(page.getByTestId('sess-ir')).toContainText('mΩ');
  // on a phone the charge is a line under the status bar on the other screens; STOP keeps its room
  await expect(page.getByTestId('charger-chip')).toBeHidden();
  await stopVisible(page, 360);
  // the smallest phones: STOP stays fully on screen too, while charging
  await page.setViewportSize({ width: 320, height: 640 });
  await stopVisible(page, 320);
  await page.setViewportSize({ width: 360, height: 740 });
  await shot(page, 'battery-phone-running');
  await page.locator('[data-testid="tab-control"]:visible').click();
  await expect(page.getByTestId('charger-banner')).toContainText('Charging · constant current');
  await stopVisible(page, 360);
  await page.getByTestId('charger-banner').click();
  await expect(card).toBeVisible();
  await page.getByTestId('chart').scrollIntoViewIfNeeded();
  await shot(page, 'battery-phone-running-chart');
  await card.scrollIntoViewIfNeeded();
  await page.getByTestId('charge-stop').click();
  await expect(card).toHaveAttribute('data-outcome', 'aborted');
  await expect(page.getByTestId('session-outcome')).toContainText('Stopped: it was stopped');
  await expect(page.getByTestId('banner-stop')).toHaveCount(0);
  await expect(page.getByTestId('out-chip')).toContainText('OFF');

  await start();
  await expect(card).toHaveAttribute('data-outcome', 'running');
  await page.getByTestId('stop').click();
  await expect(page.getByTestId('banner-stop')).toBeVisible();
  await expect(card).toHaveAttribute('data-outcome', 'aborted');
  await expect(page.getByTestId('session-outcome')).toContainText('Stopped by STOP');
  await expect(page.getByTestId('out-chip')).toContainText('OFF');
  // the check is not possible while STOP is latched: the sentence is shown as it is
  await page.getByTestId('session-close').click();
  await page.getByTestId('bat-charge').click();
  const sd = page.getByTestId('start-dialog');
  await sd.getByTestId('term-output').click();
  await sd.getByTestId('charge-check').click();
  await expect(sd.getByTestId('check-error')).toContainText('STOP is latched');
  await sd.getByRole('button', { name: 'Cancel' }).click();
  await page.getByTestId('stop-release').click();
  await expect(page.getByTestId('banner-stop')).toHaveCount(0);
  await expect(page.getByTestId('session-row')).toHaveCount(2);
  expect(errors).toEqual([]);
});

test('delete a battery (refused while it charges)', async ({ page }) => {
  const errors = watchErrors(page, [409]);
  await setup(page, 20);
  const id = await addByApi(page, 'E2E delete');
  await page.setViewportSize({ width: 768, height: 1024 });
  await page.goto('/battery');
  await expect(page.getByTestId('bat-row')).toHaveCount(1);
  await post(page, '/api/charge/start', { battery_id: id, profile_id: null, options: { terminal: 'battery', current_a: null, finish_by_utc: null, storage: false, equalize: false, maintain: true } });
  await expect(page.getByTestId('bat-delete')).toBeDisabled();
  await expect(page.getByTestId('bat-row').locator('.mini.live')).toHaveText('charging');
  await expect(page.getByTestId('charger-chip')).toBeVisible();
  await stopVisible(page, 768);
  await shot(page, 'battery-tablet-running');
  await page.getByTestId('charge-stop').click();
  await expect(page.getByTestId('bat-delete')).toBeEnabled();
  await expect(page.getByTestId('session-row')).toHaveCount(1); // its history has loaded: deleting now asks for nothing of a battery that is gone
  await page.getByTestId('bat-delete').click();
  await page.getByTestId('confirm').getByRole('button', { name: 'Delete' }).click();
  await expect(page.getByTestId('bat-row')).toHaveCount(0);
  await expect(page.locator('.toast').filter({ hasText: 'E2E delete deleted.' })).toBeVisible();
  expect(errors).toEqual([]);
});

test('a battery whose profile is no longer built in: shown as such, fixed in Edit', async ({ page }) => {
  const errors = watchErrors(page, [422]);
  await setup(page, 20);
  await post(page, '/api/_mock', { orphan_battery: true });
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/battery');
  const row = page.getByTestId('bat-row').filter({ hasText: 'Old pack' });
  await expect(row.getByTestId('bat-noprofile')).toHaveText('profile not available');
  await row.click();
  await expect(page.getByTestId('bat-noprofile-note')).toContainText('li-ion-old-4v15');
  await expect(page.getByTestId('bat-charge')).toBeDisabled();
  // the controller refuses a check with it, with a sentence
  const r = await post(page, '/api/charge/check', { battery_id: await row.getAttribute('data-id'), profile_id: null, options: { terminal: 'output', current_a: null, finish_by_utc: null, storage: false, equalize: false, maintain: true } });
  expect(r.status()).toBe(422);
  await page.getByTestId('bat-edit').click();
  const dlg = page.getByTestId('bat-dialog');
  await expect(dlg.getByText('not built into this firmware; choose another')).toBeVisible();
  await expect(dlg.getByTestId('bat-save')).toBeDisabled();
  await dlg.getByTestId('bat-profile').selectOption('li-ion-nmc-4v20');
  await dlg.getByTestId('bat-save').click();
  await expect(dlg).toHaveCount(0);
  await expect(row.getByTestId('bat-noprofile')).toHaveCount(0);
  await expect(page.getByTestId('bat-charge')).toBeEnabled();
  expect(errors).toEqual([]);
});

test('without the battery list (storage unavailable) a battery can still be charged', async ({ page }) => {
  const errors = watchErrors(page, [503]);
  await setup(page, 20);
  await post(page, '/api/_mock', { library_ok: false });
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/battery');
  const down = page.getByTestId('bat-library-down');
  await expect(down).toContainText('The battery list cannot be read.');
  await expect(down).toContainText('storage is not available');
  await expect(page.getByTestId('bat-add')).toBeDisabled();
  await down.getByTestId('bat-once').click();
  const dlg = page.getByTestId('bat-dialog');
  await expect(dlg).toContainText('The battery for this charge');
  await dlg.getByTestId('bat-name').fill('Borrowed pack');
  await dlg.getByTestId('bat-profile').selectOption('li-ion-nmc-4v20');
  await dlg.getByTestId('bat-cells').fill('4');
  await dlg.getByTestId('bat-capacity').fill('5');
  await dlg.getByRole('switch', { name: 'It has a BMS or a balancing circuit' }).click();
  await dlg.getByTestId('bat-save').click();
  const sd = page.getByTestId('start-dialog');
  await expect(sd).toContainText('these values are used for this charge only');
  await sd.getByTestId('term-output').click();
  await sd.getByTestId('charge-check').click();
  await expect(sd.getByTestId('check-result')).toContainText('Ready: 4 cells of NMC');
  await sd.getByTestId('charge-start').click();
  const card = page.getByTestId('session-card');
  await expect(card).toHaveAttribute('data-outcome', 'running');
  await expect(card).toContainText('Borrowed pack');
  await page.getByTestId('charge-stop').click();
  await expect(card).toHaveAttribute('data-outcome', 'aborted');
  // no history for it; "Charge again" needs a stored battery
  await expect(page.getByRole('button', { name: 'Charge again' })).toHaveCount(0);
  await page.getByTestId('session-close').click();
  await expect(card).toHaveCount(0);
  // a reload keeps it put away
  await page.reload();
  await expect(page.getByTestId('bat-library-down')).toBeVisible();
  await page.waitForTimeout(800);
  await expect(page.getByTestId('session-card')).toHaveCount(0);
  await post(page, '/api/_mock', { library_ok: true });
  expect(errors.filter((e) => !/status of 503/.test(e))).toEqual([]);
});
