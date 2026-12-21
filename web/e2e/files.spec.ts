/* The Files screen and recording against the mock device: start a recording, see it grow, note,
   stop, rename, view and zoom it, export it with semicolon and decimal comma, delete it; a charge
   that records itself; the 2-days range of the Control chart (the long history); the status bar's
   REC chip and STOP down to 320 px. Set SHOTS_DIR to keep screenshots. */
import { expect, test, type ConsoleMessage, type Locator, type Page } from '@playwright/test';
import { mkdirSync, readFileSync } from 'node:fs';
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

async function shot(page: Page, name: string, el?: Locator): Promise<void> {
  if (!SHOTS) return;
  await expect(page.locator('.toast')).toHaveCount(0, { timeout: 12_000 });
  if (el) await el.screenshot({ path: join(SHOTS, `${name}.png`) });
  else await page.screenshot({ path: join(SHOTS, `${name}.png`) });
}

async function stopVisible(page: Page, width: number): Promise<void> {
  const box = await page.getByTestId('stop').boundingBox();
  expect(box).not.toBeNull();
  expect(box!.x + box!.width).toBeLessThanOrEqual(width);
}

async function setup(page: Page): Promise<void> {
  await post(page, '/api/recordings/stop');
  await post(page, '/api/charge/stop');
  await post(page, '/api/run/stop');
  await post(page, '/api/stop/release');
  await post(page, '/api/local', { on: false });
  expect((await post(page, '/api/_mock', { clear_recordings: true, rec_free_bytes: null, link: 'ok', sim_resistor: true, load_ohms: 10 })).ok()).toBe(true);
  await post(page, '/api/output', { v_set: 5, i_set: 1, on: true });
}

test.afterAll(async ({ request }) => {
  await request.post('/api/recordings/stop', { headers: H });
  await request.post('/api/charge/stop', { headers: H });
  await request.post('/api/output', { data: { on: false }, headers: H });
  await request.post('/api/_mock', { data: { clear_recordings: true, clear_batteries: true, sim_resistor: true, charge_speed: 60 }, headers: H });
});

test('a recording: start, grow, note, stop, rename, view and zoom, export, delete', async ({ page }) => {
  const errors = watchErrors(page);
  await setup(page);
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/files');
  await expect(page.getByTestId('rec-list')).toContainText('No recordings yet.');
  await expect(page.getByTestId('rec-space')).toContainText('free for recordings');

  await page.getByTestId('rec-new').click();
  const dlg = page.getByTestId('rec-new-dialog');
  await expect(dlg.getByTestId('rec-estimate')).toContainText(/^about \d+ h( \d+ min)? with the free space/);
  await expect(dlg.getByTestId('rec-estimate')).toContainText('4 channels every 1 s: 52 bytes a second');
  // fewer channels and a longer step last longer
  await dlg.getByTestId('rec-step').selectOption('0');
  await expect(dlg.getByTestId('rec-estimate')).toContainText('at every reading: 120 bytes a second');
  await dlg.getByTestId('rec-step').selectOption('1');
  await dlg.getByTestId('rec-name').fill('Bench test');
  await dlg.getByTestId('rec-start').click();
  await expect(dlg).toHaveCount(0);

  const running = page.getByTestId('rec-running');
  await expect(running).toContainText('Recording: Bench test');
  await expect(page.getByTestId('rec-chip')).toContainText('REC');
  await expect(page.getByTestId('rec-new')).toBeDisabled();
  // it grows
  await expect(running.getByTestId('rec-elapsed')).toHaveText(/^0:0[3-9]$/, { timeout: 10_000 });
  await post(page, '/api/output', { v_set: 8, i_set: 1, on: true });
  await running.getByTestId('rec-note').click();
  const note = page.getByRole('dialog', { name: 'Add a note' });
  await note.getByRole('textbox').fill('Load "B" on');
  await note.getByRole('button', { name: 'Save' }).click();
  await expect(page.locator('.toast').filter({ hasText: 'Note added.' })).toBeVisible();
  await expect(running.getByTestId('rec-elapsed')).toHaveText(/^0:(0[8-9]|1\d)$/, { timeout: 12_000 });
  await expect(page.getByTestId('rec-row').first()).toContainText(/\d+ s · \d+ KB/, { timeout: 8_000 });
  await shot(page, 'files-desktop-running');
  // shown while it runs: it grows; a stop while shown fetches it once more for its end
  await running.getByTestId('rec-view-running').click();
  await expect(page.getByTestId('rec-view')).toBeVisible();
  await page.waitForTimeout(600);
  const last = page.waitForRequest((r) => /\/api\/recordings\/r\d+\/data\?/.test(r.url()));
  await running.getByTestId('rec-stop').click();
  await last;
  await expect(running).toHaveCount(0);
  await expect(page.getByTestId('rec-chip')).toHaveCount(0);
  const row = page.getByTestId('rec-row').first();
  await expect(row.getByTestId('rec-gaps')).toHaveText('clean');

  // rename
  await row.getByTestId('rec-rename').click();
  const rn = page.getByRole('dialog', { name: 'Rename the recording' });
  await rn.getByRole('textbox').fill('Bürotest: 5 A');
  await rn.getByRole('button', { name: 'Save' }).click();
  await expect(row).toContainText('Bürotest: 5 A');

  // view: the whole recording, then zoomed (the chart fetches the shown range again)
  await row.getByTestId('rec-open').click();
  const view = page.getByTestId('rec-view');
  await expect(view).toContainText('Bürotest: 5 A');
  await view.getByTestId('rec-markers').locator('summary').click();
  await expect(view.getByTestId('rec-markers')).toContainText('Load "B" on');
  const zoomed = page.waitForRequest((r) => /\/api\/recordings\/r\d+\/data\?.*from_s=.*to_s=/.test(r.url()));
  await view.getByTestId('rec-zoom-in').click();
  await zoomed;
  await expect(view.getByTestId('rec-zoom-all')).toBeEnabled();
  await view.getByTestId('rec-plot').locator('canvas').hover({ position: { x: 400, y: 120 } });
  await shot(page, 'files-desktop-view', view);
  await view.getByTestId('rec-zoom-all').click();

  // export: semicolon and decimal comma (the comma delimiter switches to the semicolon)
  await view.getByTestId('rec-view-csv').click();
  const ex = page.getByTestId('export-dialog');
  await ex.getByTestId('exp-decimal-comma').click();
  await expect(ex.getByTestId('exp-delim-semicolon')).toHaveAttribute('aria-pressed', 'true');
  await ex.getByTestId('exp-time-seconds').click();
  await shot(page, 'files-desktop-export', ex);
  const [dl] = await Promise.all([page.waitForEvent('download'), ex.getByTestId('exp-download').click()]);
  expect(dl.suggestedFilename()).toMatch(/^B_rotest_5_A_\d{4}-\d{2}-\d{2}_\d{6}\.csv$/);
  const text = readFileSync(await dl.path(), 'utf8');
  expect(text.startsWith('\uFEFFtime_s;out1.v_V;out1.i_A;out1.p_W;out1.on;marker\r\n')).toBe(true);
  const lines = text.split('\r\n');
  expect(lines[1]).toMatch(/^0,000;5,\d{3};0,\d{4};\d,\d{3};1;/);
  expect(lines.some((l) => l.endsWith(';"Load ""B"" on"'))).toBe(true);
  expect(lines.some((l) => /;8,\d{3};0,8\d{3};/.test(l))).toBe(true);
  // the choices are remembered
  await view.getByTestId('rec-view-csv').click();
  await expect(ex.getByTestId('exp-decimal-comma')).toHaveAttribute('aria-pressed', 'true');
  await ex.getByRole('button', { name: 'Close' }).click();

  // delete, with a confirmation
  await row.getByTestId('rec-delete').click();
  await page.getByTestId('confirm').getByRole('button', { name: 'Delete' }).click();
  await expect(page.getByTestId('rec-row')).toHaveCount(0);
  await expect(page.getByTestId('rec-view')).toHaveCount(0);
  expect(errors).toEqual([]);
});

test('before the controller has counted its recordings, the stats show as … (never 0)', async ({ page }) => {
  const errors = watchErrors(page);
  await setup(page);
  expect((await post(page, '/api/recordings/start', { name: 'Counted later', channels: ['out1.v'], step_s: 1 })).ok()).toBe(true);
  await page.waitForTimeout(1500);
  await post(page, '/api/recordings/stop');
  await post(page, '/api/_mock', { rec_scanning: true });
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/files');
  const row = page.getByTestId('rec-row').first();
  await expect(row).toContainText('Counted later');
  await expect(row).toContainText('· … · …');
  await expect(row.getByTestId('rec-gaps')).toHaveText('…');
  await expect(row).not.toContainText(' 0 s');
  await post(page, '/api/_mock', { rec_scanning: false });
  expect(errors).toEqual([]);
});

test('a charge records itself by default and shows its recording', async ({ page }) => {
  const errors = watchErrors(page, [409]);
  await setup(page);
  await post(page, '/api/output', { on: false });
  expect((await post(page, '/api/_mock', { clear_batteries: true, charge_speed: 20, battery_mode: true })).ok()).toBe(true);
  expect((await post(page, '/api/admin/unlock', { pin: '1234' })).ok()).toBe(true);
  expect((await post(page, '/api/sim', { enabled: true, load: 'battery', battery: { profile_id: 'li-ion-nmc-4v20', cells: 4, capacity_ah: 5, soc: 0.3, temp_probe: false } })).ok()).toBe(true);
  expect((await post(page, '/api/batteries', { name: 'Drone pack 1', profile_id: 'li-ion-nmc-4v20', cells: 4, capacity_ah: 5, max_charge_a: null, has_bms: true, temp_probe: false, notes: '' })).ok()).toBe(true);
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/battery');
  await page.getByTestId('bat-charge').click();
  const sd = page.getByTestId('start-dialog');
  const rec = sd.getByTestId('charge-record');
  await expect(rec.getByRole('switch', { name: 'Record this charge' })).toHaveAttribute('aria-checked', 'true');
  await expect(rec).toContainText('4 channels, 10 s; room for about');
  await sd.getByTestId('term-output').click();
  await sd.getByTestId('charge-check').click();
  await expect(sd.getByTestId('check-result')).toContainText('Ready');
  await sd.getByTestId('charge-start').click();
  await expect(page.getByTestId('session-card')).toHaveAttribute('data-outcome', 'running');
  await expect(page.getByTestId('sess-recording')).toContainText('Drone pack 1, ');
  await page.getByTestId('sess-recording').click();
  const row = page.getByTestId('rec-row').first();
  await expect(row).toContainText('charge: Drone pack 1');
  await expect(row.locator('.mini.live')).toHaveText('recording');
  await expect(page.getByTestId('rec-running')).toContainText('10 s');
  await post(page, '/api/charge/stop');
  await post(page, '/api/recordings/stop');
  await post(page, '/api/_mock', { clear_batteries: true, sim_resistor: true });
  expect(errors).toEqual([]);
});

test('the Control chart shows the last 2 days and 30 days from the long history', async ({ page }) => {
  const errors = watchErrors(page);
  await setup(page);
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/control');
  const chart = page.getByTestId('chart');
  await expect(chart.getByTestId('chart-range-live')).toHaveAttribute('aria-pressed', 'true');
  const asked = page.waitForResponse((r) => r.url().includes('/api/history/long') && r.status() === 200);
  await chart.getByTestId('chart-range-2d').click();
  const a = await (await asked).json();
  expect(a.tier).toBe('fine');
  expect(a.dt_s).toBeGreaterThanOrEqual(60);
  await expect(chart.getByTestId('chart-long-note')).toContainText(/\(its 1-minute tier\): one point every \d+ (s|min)/);
  await expect(chart).toContainText('Long history');
  await expect(chart.getByRole('button', { name: 'Show all' })).toBeVisible();
  await page.waitForTimeout(600);
  await shot(page, 'control-desktop-2days', chart);
  const coarse = page.waitForResponse((r) => r.url().includes('/api/history/long') && r.status() === 200);
  await chart.getByTestId('chart-range-30d').click();
  expect((await (await coarse).json()).tier).toBe('coarse');
  await expect(chart.getByTestId('chart-long-note')).toContainText('(its 10-minute tier)');
  await chart.getByTestId('chart-range-live').click();
  await expect(chart.locator('.pill.live')).toBeVisible();
  // Each range makes a new chart on the same canvas: the old one's handlers must be gone, or every
  // switch keeps another chart (and its data) alive. One chart binds 7 listeners.
  const cdp = await page.context().newCDPSession(page);
  const listeners = async () => {
    const { result } = await cdp.send('Runtime.evaluate', { expression: 'document.querySelector("[data-testid=chart] canvas")' });
    const { listeners: l } = await cdp.send('DOMDebugger.getEventListeners', { objectId: result.objectId! });
    return l.length;
  };
  const one = await listeners();
  expect(one).toBe(7);
  for (const r of ['chart-range-2d', 'chart-range-30d', 'chart-range-live', 'chart-range-2d', 'chart-range-live']) {
    await chart.getByTestId(r).click();
    await page.waitForTimeout(150);
  }
  expect(await listeners()).toBe(one);
  expect(errors).toEqual([]);
});

test('the status bar shows a running recording; STOP stays fully visible down to 320 px', async ({ page }) => {
  const errors = watchErrors(page);
  await setup(page);
  expect((await post(page, '/api/recordings/start', { name: 'Long test', channels: ['out1.v', 'out1.i'], step_s: 10 })).ok()).toBe(true);
  await post(page, '/api/run/start', { builder: { kind: 'timed_output', v: 5, i: 1, on_s: 600 } });
  await post(page, '/api/output', { on: false });
  await post(page, '/api/run/start', { builder: { kind: 'timed_output', v: 5, i: 1, on_s: 600 } });
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/control');
  await expect(page.getByTestId('rec-chip')).toContainText(/^REC \d+:\d\d$/);
  // not current while the supply link is down: greyed, as stale values
  await post(page, '/api/_mock', { link: 'lost' });
  await expect(page.getByTestId('rec-chip')).toHaveClass(/stale/);
  await post(page, '/api/_mock', { link: 'ok' });
  await expect(page.getByTestId('rec-chip')).not.toHaveClass(/stale/);
  await expect(page.getByTestId('run-chip')).toBeVisible();
  await stopVisible(page, 1280);
  await page.setViewportSize({ width: 360, height: 760 });
  await expect(page.getByTestId('rec-chip')).toBeHidden();
  await expect(page.getByTestId('rec-banner')).toContainText('Recording ·');
  await expect(page.getByTestId('run-banner')).toBeVisible();
  await stopVisible(page, 360);
  await page.setViewportSize({ width: 320, height: 640 });
  await stopVisible(page, 320);
  await shot(page, 'phone-320-recording-and-run');
  await page.getByTestId('rec-banner').click();
  await expect(page.getByTestId('rec-running')).toContainText('Long test');
  await page.setViewportSize({ width: 360, height: 760 });
  await shot(page, 'files-phone-running');
  // STOP ends the run; the recording goes on (it is not an engine)
  await page.getByTestId('stop').click();
  await expect(page.getByTestId('banner-stop')).toBeVisible();
  await expect(page.getByTestId('rec-running')).toBeVisible();
  await page.getByTestId('stop-release').click();
  await page.getByTestId('rec-stop').click();
  await expect(page.getByTestId('rec-running')).toHaveCount(0);
  expect(errors).toEqual([]);
});
