/* The Automation screen against the mock device: quick starts (a soft start to its end, a timed
   output stopped early, a sweep with its table and CSV, constant power reaching its target), a
   copied built-in program edited, refused at its step, fixed and run, STOP during a run, auto-off
   armed and firing (and armed again after a restart), and a start refused while a charge runs.
   The mock's run time goes faster than real time (auto_speed). Set SHOTS_DIR to keep
   screenshots. */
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

/** A screenshot of the element (the app body scrolls by itself, so a full-page shot would not). */
async function shot(page: Page, name: string, el?: Locator): Promise<void> {
  if (!SHOTS) return;
  // without the toasts on top
  await expect(page.locator('.toast')).toHaveCount(0, { timeout: 12_000 });
  if (el) await el.screenshot({ path: join(SHOTS, `${name}.png`) });
  else await page.screenshot({ path: join(SHOTS, `${name}.png`) });
}

async function stopVisible(page: Page, width: number): Promise<void> {
  const box = await page.getByTestId('stop').boundingBox();
  expect(box).not.toBeNull();
  expect(box!.x + box!.width).toBeLessThanOrEqual(width);
}

/** A clean mock: nothing runs, output off, the resistor as the load, run time `speed` times
    faster than real time. */
async function setup(page: Page, speed = 4): Promise<void> {
  await post(page, '/api/run/stop');
  await post(page, '/api/charge/stop');
  await post(page, '/api/stop/release');
  await post(page, '/api/local', { on: false });
  await post(page, '/api/output', { on: false });
  // the end of a stopped run is confirmed after auto_confirm_ms
  await page.waitForTimeout(700);
  const r = await post(page, '/api/_mock', { auto_speed: speed, auto_confirm_ms: 600, auto_hold_end: false, sim_load: 'resistor', load_ohms: 10, probe_c: null, programs_fs_ok: true, clear_programs: true, clear_run: true, autooff_disarm: true, link: 'ok', sim_resistor: true });
  expect(r.ok()).toBe(true);
}

test.afterAll(async ({ request }) => {
  await request.post('/api/run/stop', { headers: H });
  await request.post('/api/charge/stop', { headers: H });
  await request.post('/api/stop/release', { headers: H });
  await request.post('/api/output', { data: { on: false }, headers: H });
  await request.post('/api/_mock', { data: { auto_speed: 1, sim_load: 'resistor', probe_c: null, clear_programs: true, autooff_disarm: true, sim_resistor: true, charge_speed: 60 }, headers: H });
});

test('a soft start runs to its end and leaves the output on in manual', async ({ page }) => {
  const errors = watchErrors(page);
  await setup(page);
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/automation');
  const q = page.getByTestId('q-soft');
  await expect(q.getByTestId('q-soft-run-start')).toBeDisabled();
  await q.getByTestId('q-soft-v').fill('12');
  await q.getByTestId('q-soft-i').fill('2');
  await q.getByTestId('q-soft-t').fill('3');
  await q.getByTestId('q-soft-run-check').click();
  await expect(q.getByTestId('run-check')).toContainText('Ready. "Soft start to 12 V": 2 steps, up to 12 V and 2 A, at most 63 s. At the end the output stays as the program leaves it.');
  await expect(q.getByTestId('run-check-pmax')).toHaveText('24.0 W');
  // a change after the check needs a new check
  await q.getByTestId('q-soft-v').fill('11');
  await expect(q.getByTestId('q-soft-run-start')).toBeDisabled();
  await q.getByTestId('q-soft-v').fill('12');
  await expect(q.getByTestId('q-soft-run-start')).toBeEnabled();
  // text that is not a number: nothing can be checked or started
  await q.getByTestId('q-soft-i').fill('2e');
  await expect(q.getByTestId('q-soft-i')).toHaveAttribute('aria-invalid', 'true');
  await expect(q.getByTestId('q-soft-run-check')).toBeDisabled();
  await expect(q.getByTestId('q-soft-run-start')).toBeDisabled();
  await expect(q).toContainText('The current limit is not a number.');
  await q.getByTestId('q-soft-i').fill('2');
  await expect(q.getByTestId('q-soft-run-start')).toBeEnabled();
  // the supply changed after the check (the output on, then off again): the check is old
  await post(page, '/api/output', { on: true });
  await expect(q.getByTestId('q-soft-run-start')).toBeDisabled();
  await expect(page.getByTestId('out-chip')).toContainText('ON');
  await post(page, '/api/output', { on: false });
  await expect(page.getByTestId('out-chip')).toContainText('OFF');
  await expect(q.getByTestId('q-soft-run-old')).toContainText('The supply changed since this check');
  await expect(q.getByTestId('q-soft-run-start')).toBeDisabled();
  await q.getByTestId('q-soft-run-check').click();
  await expect(q.getByTestId('q-soft-run-start')).toBeEnabled();
  await q.getByTestId('q-soft-run-start').click();

  const card = page.getByTestId('run-card');
  await expect(card).toHaveAttribute('data-outcome', 'running');
  await expect(page.getByTestId('run-chip')).toContainText('Program · step');
  await stopVisible(page, 1280);
  await expect(card).toHaveAttribute('data-outcome', 'done', { timeout: 20_000 });
  await expect(page.getByTestId('run-outcome')).toContainText('Done: it ran to its end.');
  await expect(page.getByTestId('run-outcome')).toContainText('The output stays as the program left it.');
  // handed back: manual, still on at 12 V
  await expect(page.getByTestId('run-chip')).toHaveCount(0);
  await expect(page.getByTestId('out-chip')).toContainText('ON');
  await page.getByTestId('run-close').click();
  await expect(card).toHaveCount(0);
  await post(page, '/api/output', { on: false });
  expect(errors).toEqual([]);
});

test('a timed output stopped early ends as stopped, the output off', async ({ page }) => {
  const errors = watchErrors(page);
  await setup(page, 2);
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/automation');
  const q = page.getByTestId('q-timed');
  await q.getByTestId('q-timed-run-check').click();
  await expect(q.getByTestId('run-check')).toContainText('"On for 10 min": 2 steps, up to 5 V and 1 A, at most 11 min. At the end the output goes off.');
  await q.getByTestId('q-timed-run-start').click();
  const card = page.getByTestId('run-card');
  await expect(card).toHaveAttribute('data-outcome', 'running');
  await expect(page.getByTestId('run-text')).toContainText(/Step 2 of 2: holding, \d+ min left\./);
  await expect(page.getByTestId('run-v')).toContainText('5.00');
  // another start is refused while it runs
  await expect(q.getByTestId('q-timed-run-start')).toBeDisabled();
  await page.getByTestId('run-stop').click();
  await expect(card).toHaveAttribute('data-outcome', 'aborted');
  await expect(page.getByTestId('run-outcome')).toContainText('Stopped: it was stopped (STOP, Stop, or the output switched off).');
  await expect(page.getByTestId('run-outcome')).toContainText('Stopped by STOP or "output off"; the output is off.');
  await expect(page.getByTestId('out-chip')).toContainText('OFF');
  await expect(page.getByTestId('banner-stop')).toHaveCount(0);
  expect(errors).toEqual([]);
});

test('a sweep of an LED: the table, the X–Y chart and the CSV', async ({ page }) => {
  const errors = watchErrors(page);
  await setup(page, 6);
  await post(page, '/api/_mock', { sim_load: 'led' });
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/automation');
  const q = page.getByTestId('q-sweep');
  await q.getByTestId('q-sweep-from').fill('2.6');
  await q.getByTestId('q-sweep-to').fill('3.6');
  await q.getByTestId('q-sweep-step').fill('0.05');
  await q.getByTestId('q-sweep-limit').fill('0.4');
  await expect(q.getByTestId('q-sweep-points')).toHaveText('21 points: 2.6, 2.65 … 3.6 V');
  await q.getByTestId('q-sweep-run-check').click();
  await expect(q.getByTestId('run-check')).toContainText('Points measured');
  await q.getByTestId('q-sweep-run-start').click();
  const card = page.getByTestId('run-card');
  await expect(card).toHaveAttribute('data-outcome', 'running');
  await expect(page.getByTestId('results')).toBeVisible({ timeout: 15_000 });
  await expect(card).toHaveAttribute('data-outcome', 'done', { timeout: 30_000 });
  await expect(page.getByTestId('run-time')).toHaveAttribute('aria-valuenow', '100'); // done: full, long before its maximum
  await expect(page.getByTestId('run-time')).toContainText('finished');
  await expect(card).toHaveAttribute('data-end', 'stop_condition');
  await expect(page.getByTestId('run-outcome')).toContainText('Done: a stop condition was met');
  const rows = page.getByTestId('results-table').locator('tbody tr');
  await expect(rows.last()).toHaveClass(/atstop/);
  expect(await rows.count()).toBeGreaterThan(10);
  await expect(page.getByTestId('results-xy')).toBeVisible();
  await page.getByTestId('xy-vset').click();
  await page.getByTestId('xy-iv').click();
  await page.getByTestId('results').scrollIntoViewIfNeeded();
  await shot(page, 'automation-desktop-sweep-result', page.getByTestId('results'));
  const [dl] = await Promise.all([page.waitForEvent('download'), page.getByTestId('results-csv').click()]);
  expect(dl.suggestedFilename()).toMatch(/^Voltage_sweep_2\.6_to_3\.6_V_\d{4}-\d{2}-\d{2}_\d{6}\.csv$/);
  const text = readFileSync(await dl.path(), 'utf8');
  expect(text.split('\r\n')[0]).toBe('t_s,step,v_set_V,i_set_A,v_V,i_A,p_W,samples,cc,at_stop');
  expect(text.trim().split('\r\n').length).toBe((await rows.count()) + 1);

  // a phone: the table scrolls, STOP stays on screen
  await page.setViewportSize({ width: 360, height: 760 });
  await stopVisible(page, 360);
  await page.getByTestId('results').scrollIntoViewIfNeeded();
  await shot(page, 'automation-phone-sweep-result');
  expect(errors).toEqual([]);
});

test('constant power reaches its target on the 10 Ω load', async ({ page }) => {
  const errors = watchErrors(page);
  await setup(page, 6);
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/automation');
  const q = page.getByTestId('q-power');
  await expect(q.getByTestId('q-power-env')).toContainText('V × I limits = 90.0 W');
  // above the 100 W available: refused with the controller's sentence
  await q.getByTestId('q-power-vmax').fill('40');
  await q.getByTestId('q-power-run-check').click();
  await expect(q.getByTestId('run-check')).toContainText('Refused. V max x I limit = 40 V x 3 A = 120 W is above the power limit of 100 W.');
  await q.getByTestId('q-power-vmax').fill('30');
  await q.getByTestId('q-power-run-check').click();
  await expect(q.getByTestId('run-check')).toContainText('Ready. Constant power: 25 W, V up to 30 V with I at 3 A.');
  await q.getByTestId('q-power-run-start').click();
  const card = page.getByTestId('run-card');
  await expect(card).toHaveAttribute('data-outcome', 'running');
  await expect(page.getByTestId('run-text')).toContainText(/^Holding 25 W: /, { timeout: 30_000 });
  await expect(page.getByTestId('run-power')).toContainText('of 25.00 W target');
  await expect(page.getByTestId('run-chip')).toContainText(/Constant power · \d+\.\d of 25 W/);
  await expect(page.getByTestId('run-time')).toContainText('until stopped');
  await page.getByTestId('run-stop').click();
  await expect(card).toHaveAttribute('data-outcome', 'aborted');
  expect(errors).toEqual([]);
});

test('a copied built-in program: edited, a problem at its step, fixed, saved and run', async ({ page }) => {
  const errors = watchErrors(page, [409, 422]);
  await setup(page, 4);
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/automation');
  const row = page.getByTestId('prog-row').filter({ hasText: '5 V for 10 minutes' });
  await expect(row.locator('.mini')).toHaveText('example');
  await row.click();
  const detail = page.getByTestId('prog-detail');
  await expect(detail).toContainText('built-in example (read-only)');
  await expect(detail.getByTestId('step-line')).toHaveCount(2);
  await expect(detail.getByTestId('prog-edit')).toHaveCount(0);
  await detail.getByTestId('prog-copy').click();

  const ed = page.getByTestId('editor');
  await expect(ed.getByTestId('ed-name')).toHaveValue('5 V for 10 minutes (copy)');
  await ed.getByTestId('ed-name').fill('E2E short output');
  // emptying a "below" value keeps it "below" (the direction is not taken from the value)
  await ed.getByTestId('ed-abort-add').click();
  const c0 = ed.getByTestId('ed-abort-0');
  await c0.getByLabel('Above or below').selectOption('below');
  await c0.getByTestId('ed-abort-0-value').fill('');
  await expect(c0.getByLabel('Above or below')).toHaveValue('below');
  await ed.getByRole('button', { name: 'Remove this condition' }).click();
  await expect(c0).toHaveCount(0);
  const step2 = ed.locator('[data-testid="ed-step"][data-num="2"]');
  await step2.getByTestId('ed-step-open').click();
  await ed.getByTestId('ed-hold-unit').selectOption('s');
  await ed.getByTestId('ed-hold').fill('0');
  await ed.getByTestId('ed-run-check').click();
  await expect(step2.getByTestId('ed-step-problem')).toHaveText('time_s must be above 0 and at most 30 days.');
  await expect(ed.getByTestId('run-check')).toContainText('Refused. Step 2 (hold): time_s must be above 0 and at most 30 days.');
  // saving refuses it too, with the problem at the same step
  await ed.getByTestId('ed-save').click();
  await expect(ed.getByTestId('ed-error')).toContainText('The controller found a problem; nothing was saved.');
  await ed.getByTestId('ed-hold').fill('3');
  await expect(ed.getByText('The problems below are from before your last change: check again.')).toBeVisible();
  await ed.getByTestId('ed-run-check').click();
  await expect(ed.getByTestId('run-check')).toContainText('Ready. "E2E short output": 2 steps, up to 5 V and 1 A');
  await expect(step2.getByTestId('ed-step-problem')).toHaveCount(0);
  // the JSON view shows the same program
  await ed.getByTestId('ed-view-json').click();
  await expect(ed.getByTestId('ed-json')).toHaveValue(/"time_s": 3/);
  // a malformed draft (a null step, a repeat without steps) is checked and refused without
  // crashing the editor, and the steps view will not open on it
  const good = await ed.getByTestId('ed-json').inputValue();
  const broken = JSON.parse(good) as { steps: unknown[] };
  broken.steps = [null, { repeat: { times: 2, steps: null } }, ...broken.steps];
  await ed.getByTestId('ed-json').fill(JSON.stringify(broken, null, 2));
  await ed.getByTestId('ed-run-check').click();
  await expect(ed.getByTestId('run-check')).toContainText('Refused.');
  await expect(ed.getByTestId('ed-json')).toBeVisible();
  await ed.getByTestId('ed-view-steps').click();
  await expect(ed.getByTestId('ed-json-error')).toContainText('The steps view cannot show this program: steps[0] must be an object with one step kind.');
  await ed.getByTestId('ed-json').fill(good);
  await ed.getByTestId('ed-view-steps').click();
  await ed.getByTestId('ed-save').click();
  await expect(ed).toHaveCount(0);
  await expect(page.locator('.toast').filter({ hasText: '“E2E short output” saved.' })).toBeVisible();

  const saved = page.getByTestId('prog-row').filter({ hasText: 'E2E short output' });
  await expect(saved).toHaveAttribute('aria-current', 'true');
  await expect(saved).toContainText('2 steps · at most 11 min · off at the end');
  await expect(detail).toContainText('saved program');
  await expect(detail.getByTestId('step-line').nth(1)).toContainText('Hold 3 s');
  await detail.getByTestId('prog-run-check').click();
  await expect(detail.getByTestId('run-check')).toContainText('up to 5 V and 1 A');
  await expect(detail.getByTestId('prog-run-start')).toBeEnabled();
  // edited after the check (a different voltage, saved): the old "Ready" must not start it
  await detail.getByTestId('prog-edit').click();
  await ed.locator('[data-testid="ed-step"][data-num="1"]').getByTestId('ed-step-open').click();
  await ed.getByTestId('ed-set-v').fill('6');
  await ed.getByTestId('ed-save').click();
  await expect(ed).toHaveCount(0);
  await expect(detail.getByTestId('step-line').first()).toContainText('Set 6 V, 1 A, output on');
  await expect(detail.getByTestId('prog-run-start')).toBeDisabled();
  await expect(detail.getByTestId('prog-run-old')).toContainText('The fields or the program changed since this check');
  await detail.getByTestId('prog-run-check').click();
  await expect(detail.getByTestId('run-check')).toContainText('up to 6 V and 1 A');
  await detail.getByTestId('prog-run-start').click();
  const card = page.getByTestId('run-card');
  await expect(card).toHaveAttribute('data-outcome', 'running');
  await expect(card).toContainText('saved program');
  await expect(card).toHaveAttribute('data-outcome', 'done', { timeout: 20_000 });
  await expect(page.getByTestId('run-outcome')).toContainText('The program ran to its end. The output was switched off.');
  // the card shows the steps the run executed, also after the program was changed since (a reload
  // fetches the library again)
  const pid = await saved.getAttribute('data-id');
  const later = { format: 1, name: 'E2E short output', max_duration_s: 660, steps: [{ set: { v: 7, i: 1, on: true } }, { hold: { time_s: 3 } }] };
  expect((await page.request.put(`/api/programs/${pid}`, { data: later, headers: H })).ok()).toBe(true);
  await page.reload();
  await saved.click();
  await card.locator('.run-steps summary').click();
  await expect(card.getByTestId('step-line').first()).toContainText('Set 6 V, 1 A, output on');
  await expect(detail.getByTestId('step-line').first()).toContainText('Set 7 V, 1 A, output on');

  // changed behind the page's back between the check and the start: the controller refuses the
  // old revision (409) and nothing runs
  await card.getByTestId('run-close').click();
  await detail.getByTestId('prog-run-check').click();
  await expect(detail.getByTestId('run-check')).toContainText('Ready.');
  const id = await saved.getAttribute('data-id');
  await post(page, '/api/_mock', { edit_on_start: { id, program: { format: 1, name: 'E2E short output', max_duration_s: 660, steps: [{ set: { v: 9, i: 1, on: true } }, { hold: { time_s: 3 } }] } } });
  await detail.getByTestId('prog-run-start').click();
  await expect(detail.getByTestId('run-check')).toContainText('Refused. The program was changed since the check: check it again.');
  await expect(detail.getByTestId('prog-run-start')).toBeDisabled();
  await expect(card).toHaveCount(0);
  await expect(page.getByTestId('out-chip')).toContainText('OFF');

  // delete, with a confirmation
  await detail.getByTestId('prog-delete').click();
  await page.getByTestId('confirm').getByRole('button', { name: 'Delete' }).click();
  await expect(saved).toHaveCount(0);
  expect(errors).toEqual([]);
});

test('STOP during a program ends it; the status bar shows the run down to 320 px', async ({ page }) => {
  const errors = watchErrors(page, [409]);
  await setup(page, 1);
  await post(page, '/api/_mock', { probe_c: 25 });
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/automation');
  const row = page.getByTestId('prog-row').filter({ hasText: 'Burn-in' });
  await row.click();
  const detail = page.getByTestId('prog-detail');
  await expect(detail.getByTestId('prog-abort')).toContainText('the probe temperature above 70 °C');
  await expect(detail.getByTestId('prog-abort')).toContainText('the current above 1.4 A for 5 s');
  await detail.getByTestId('prog-run-check').click();
  await expect(detail.getByTestId('run-check')).toContainText('Ready. "Burn-in: 3 x 10 on/off cycles": 8 steps, up to 12 V and 1.5 A, at most 50 min.');
  await detail.getByTestId('prog-run-start').click();
  const card = page.getByTestId('run-card');
  await expect(card).toHaveAttribute('data-outcome', 'running');
  await expect(page.getByTestId('run-step')).toContainText('pass 1 of 3', { timeout: 10_000 });
  await expect(page.getByTestId('run-step')).toContainText('pass 1 of 10');
  await expect(card.locator('.steplist li[aria-current="step"]')).toHaveCount(1);
  await page.locator('.appbody').evaluate((el) => el.scrollTo({ top: 0 }));
  await shot(page, 'automation-desktop-running-program');
  // a phone: the run is a line under the status bar on the other screens; STOP keeps its room
  await page.setViewportSize({ width: 360, height: 760 });
  await stopVisible(page, 360);
  await expect(page.getByTestId('run-chip')).toBeHidden();
  await shot(page, 'automation-phone-running-program');
  await page.locator('[data-testid="tab-control"]:visible').click();
  await expect(page.getByTestId('run-banner')).toContainText('Program · step');
  await page.setViewportSize({ width: 320, height: 640 });
  await stopVisible(page, 320);
  await page.getByTestId('stop').click();
  await expect(page.getByTestId('banner-stop')).toBeVisible();
  await expect(page.getByTestId('run-banner')).toHaveCount(0);
  await page.locator('[data-testid="tab-automation"]:visible').click();
  await expect(card).toHaveAttribute('data-outcome', 'aborted');
  await expect(page.getByTestId('run-outcome')).toContainText('Stopped by STOP or "output off"; the output is off.');
  await expect(page.getByTestId('out-chip')).toContainText('OFF');
  // nothing starts while STOP is latched: the sentence is shown as it is
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.getByTestId('q-soft-run-check').click();
  await expect(page.getByTestId('q-soft').getByTestId('run-check')).toContainText('Refused. STOP is latched. Release it first.');
  await expect(page.getByTestId('q-soft-run-start')).toBeDisabled();
  await page.getByTestId('stop-release').click();
  await expect(page.getByTestId('banner-stop')).toHaveCount(0);
  expect(errors).toEqual([]);
});

test('auto-off: armed from the Control screen, watching, firing; armed again after a restart', async ({ page }) => {
  const errors = watchErrors(page, [409, 422]);
  await setup(page);
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/control');
  const line = page.getByTestId('ctl-autooff');
  await expect(line.getByTestId('ctl-autooff-state')).toHaveText('not armed');
  await line.getByTestId('ctl-autooff-open').click();
  const dlg = page.getByTestId('ao-dialog');
  await expect(dlg.getByTestId('ao-save')).toBeDisabled();
  // the controller's sentence for a "for" time it refuses
  await dlg.getByTestId('ao-c-i').getByRole('switch').click();
  await dlg.getByTestId('ao-i-for').fill('0.5');
  await dlg.getByTestId('ao-save').click();
  await expect(dlg.getByTestId('ao-error')).toContainText('"For" must be from 1 s to 24 h');
  await dlg.getByTestId('ao-c-i').getByRole('switch').click();
  await dlg.getByTestId('ao-c-on').getByRole('switch').click();
  await dlg.getByTestId('ao-on-unit').selectOption('s');
  await dlg.getByTestId('ao-on').fill('3');
  await dlg.getByTestId('ao-save').click();
  await expect(dlg).toHaveCount(0);
  await expect(line.getByTestId('ctl-autooff-state')).toHaveText('armed');
  await expect(line).toContainText('Off when the output has been on for 3 s.');
  // the supply confirms the off slowly: "switching off" meanwhile
  await post(page, '/api/_mock', { auto_confirm_ms: 2500 });
  await page.getByTestId('out-switch').click();
  await expect(line.getByTestId('ctl-autooff-state')).toHaveText('watching');
  await expect(line).toContainText('Switching off, waiting for the supply to confirm…', { timeout: 10_000 });
  await expect(line.getByTestId('ctl-autooff-open')).toBeDisabled();
  await expect(page.locator('.toast').filter({ hasText: 'The output was on for 3 s, the time set; the output was switched off.' })).toBeVisible({ timeout: 10_000 });
  await expect(page.getByTestId('out-chip')).toContainText('OFF');
  await expect(line.getByTestId('ctl-autooff-state')).toHaveText('not armed');
  // not latched: the output can be switched on again
  await expect(page.getByTestId('banner-stop')).toHaveCount(0);
  await post(page, '/api/_mock', { auto_confirm_ms: 600 });
  // not current while the supply link is down: greyed
  await post(page, '/api/_mock', { link: 'lost' });
  await expect(line).toHaveClass(/ao-stale/);
  await post(page, '/api/_mock', { link: 'ok' });
  await expect(line).not.toHaveClass(/ao-stale/);

  // armed with the output on, then the controller restarts: armed again (D15)
  await page.goto('/automation');
  await post(page, '/api/output', { on: true });
  await page.getByTestId('ao-arm').click();
  await dlg.getByTestId('ao-c-on').getByRole('switch').click();
  await dlg.getByTestId('ao-on-unit').selectOption('h');
  await dlg.getByTestId('ao-on').fill('2');
  await dlg.getByTestId('ao-save').click();
  const card = page.getByTestId('ao-card');
  await expect(card.getByTestId('ao-state')).toHaveText('watching');
  await expect(card.getByTestId('ao-conds')).toContainText('the output has been on for 2 h 00 min');
  await post(page, '/api/_mock', { reboot: true });
  await expect(page.getByTestId('conn')).toContainText('offline', { timeout: 10_000 });
  await expect(card.getByTestId('ao-rearmed')).toContainText('Armed again after a controller restart.', { timeout: 20_000 });
  await card.getByTestId('ao-disarm').click();
  await expect(card.getByTestId('ao-state')).toHaveText('not armed');
  await post(page, '/api/output', { on: false });
  expect(errors.filter((e) => !/WebSocket|ERR_CONNECTION|Failed to load resource|net::/.test(e))).toEqual([]);
});

test('a start is refused while a charge runs, with the controller’s sentence', async ({ page }) => {
  const errors = watchErrors(page, [409]);
  await setup(page);
  expect((await post(page, '/api/_mock', { clear_batteries: true, charge_speed: 20, battery_mode: true })).ok()).toBe(true);
  expect((await post(page, '/api/admin/unlock', { pin: '1234' })).ok()).toBe(true);
  expect((await post(page, '/api/sim', { enabled: true, load: 'battery', battery: { profile_id: 'li-ion-nmc-4v20', cells: 4, capacity_ah: 5, soc: 0.3, temp_probe: false } })).ok()).toBe(true);
  const b = await post(page, '/api/batteries', { name: 'E2E pack', profile_id: 'li-ion-nmc-4v20', cells: 4, capacity_ah: 5, max_charge_a: null, has_bms: true, temp_probe: false, notes: '' });
  const id = ((await b.json()) as { battery: { id: string } }).battery.id;
  const c = await post(page, '/api/charge/start', { battery_id: id, profile_id: null, options: { terminal: 'output', current_a: null, finish_by_utc: null, storage: false, equalize: false, maintain: true } });
  expect(c.ok()).toBe(true);
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/automation');
  await expect(page.getByTestId('charger-chip')).toContainText('Charging');
  await page.getByTestId('q-soft-run-check').click();
  await expect(page.getByTestId('q-soft').getByTestId('run-check')).toContainText('Refused. A charge owns the output. Stop the charge first.');
  await expect(page.getByTestId('q-soft-run-start')).toBeDisabled();
  // auto-off pauses while the charger owns the output
  await page.request.put('/api/auto_off', { data: { on_for_s: 600 }, headers: H });
  await expect(page.getByTestId('ao-card').getByTestId('ao-state')).toHaveText('paused');
  await post(page, '/api/charge/stop');
  await page.request.delete('/api/auto_off', { headers: H });
  await post(page, '/api/_mock', { clear_batteries: true, sim_resistor: true });
  expect(errors).toEqual([]);
});
