/* Browser tests against the built UI and the mock device (playwright.config.ts starts
   `vite preview --mode mock`). Every screen at a phone, a tablet and a desktop size, dark and
   light, must load without console errors; then the main flows: set a voltage, a refused
   setpoint, STOP and release, Local mode, help, and a firmware upload with the restart (the
   Battery screen's flows are in battery.spec.ts). Set
   SHOTS_DIR to keep a screenshot of every screen. */
import { expect, test, type ConsoleMessage, type Page } from '@playwright/test';
import { mkdirSync } from 'node:fs';
import { join } from 'node:path';

const SIZES = [
  { name: 'phone', width: 360, height: 740 },
  { name: 'tablet', width: 768, height: 1024 },
  { name: 'desktop', width: 1920, height: 1080 },
];
const BIG = { name: 'wide', width: 2560, height: 1440 };
const THEMES = ['dark', 'light'] as const;
const SHOTS = process.env.SHOTS_DIR;
if (SHOTS) mkdirSync(SHOTS, { recursive: true });

/** Fails the test on console errors and uncaught exceptions. The browser also logs an HTTP
    error status as a console error: the ones a test provokes on purpose are allowed. */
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
  if (SHOTS) await page.screenshot({ path: join(SHOTS, `${name}.png`), fullPage: false });
}

/** A changing request as the page sends it: with the X-RD6024 header (spec: CSRF). */
const post = (page: Page, path: string, data?: unknown) => page.request.post(path, { data, headers: { 'X-RD6024': '1' } });

/** The visible one of the two tab bars' buttons (top on a desktop, bottom on a phone). */
const tab = (page: Page, t: string) => page.locator(`[data-testid="tab-${t}"]:visible`);

async function resetDevice(page: Page): Promise<void> {
  await post(page, '/api/_mock', { refuse_ota: false, ota_check_fails: false });
  await post(page, '/api/stop/release');
  await post(page, '/api/local', { on: false });
  await post(page, '/api/output', { on: false, v_set: 5, i_set: 1 });
}

async function waitLive(page: Page): Promise<void> {
  await expect(page.getByTestId('conn').locator('.dot.live')).toBeVisible();
  await expect(page.getByTestId('ro-v')).not.toHaveText('—');
}

for (const theme of THEMES) {
  for (const size of SIZES) {
    test(`every screen: ${size.name} ${theme}`, async ({ page }) => {
      const errors = watchErrors(page);
      await resetDevice(page);
      await page.setViewportSize({ width: size.width, height: size.height });
      await page.emulateMedia({ reducedMotion: 'reduce' });
      await page.addInitScript((t) => localStorage.setItem('rd6024.theme', t), theme);
      await page.goto('/control');
      await waitLive(page);
      await expect(page.locator('html')).toHaveAttribute('data-theme', theme);
      // let the chart get a few samples
      await page.waitForTimeout(1200);
      await shot(page, `${size.name}-${theme}-control`);
      if (size.name === 'phone') {
        await page.getByTestId('chart').scrollIntoViewIfNeeded();
        await shot(page, `${size.name}-${theme}-control-chart`);
      }

      await tab(page, 'battery').click();
      await expect(page.getByTestId('bat-library')).toBeVisible();
      await expect(page.getByText('Loading…')).toHaveCount(0);
      await shot(page, `${size.name}-${theme}-battery`);
      await tab(page, 'automation').click();
      await expect(page.getByTestId('prog-list')).toBeVisible();
      await expect(page.getByText('Loading…')).toHaveCount(0);
      await shot(page, `${size.name}-${theme}-automation`);
      await tab(page, 'files').click();
      await expect(page.getByTestId('rec-list')).toBeVisible();
      await expect(page.getByText('Loading…')).toHaveCount(0);
      await shot(page, `${size.name}-${theme}-files`);

      await tab(page, 'settings').click();
      for (const p of ['supply', 'limits', 'wifi', 'interfaces', 'device', 'appearance']) {
        if (size.name === 'phone') {
          await page.goto('/settings');
          await page.getByTestId(`snav-${p}`).click();
        } else await page.getByTestId(`snav-${p}`).click();
        await expect(page.locator('.spane .card').first()).toBeVisible();
        await expect(page.getByText('Loading…')).toHaveCount(0);
        await shot(page, `${size.name}-${theme}-settings-${p}`);
      }
      if (size.name === 'phone') {
        await page.goto('/settings');
        await expect(page.getByTestId('settings-list')).toBeVisible();
        await shot(page, `${size.name}-${theme}-settings-list`);
      }

      // help and the keypad as sheets
      await page.goto('/control');
      await waitLive(page);
      await page.getByRole('button', { name: 'Help: Control' }).click();
      await expect(page.getByTestId('help-sheet').locator('table').first()).toBeVisible();
      await shot(page, `${size.name}-${theme}-help`);
      await page.keyboard.press('Escape');
      await expect(page.getByTestId('help-sheet')).toHaveCount(0);
      await page.getByTestId('set-v-value').click();
      await expect(page.getByTestId('keypad')).toBeVisible();
      await shot(page, `${size.name}-${theme}-keypad`);
      await page.keyboard.press('Escape');

      expect(errors).toEqual([]);
    });
  }
}

for (const theme of THEMES) {
  test(`control at 2560×1440: ${theme}`, async ({ page }) => {
    const errors = watchErrors(page);
    await page.setViewportSize({ width: BIG.width, height: BIG.height });
    await page.emulateMedia({ reducedMotion: 'reduce' });
    await page.addInitScript((t) => localStorage.setItem('rd6024.theme', t), theme);
    await page.goto('/control');
    await waitLive(page);
    await page.waitForTimeout(800);
    await shot(page, `${BIG.name}-${theme}-control`);
    expect(errors).toEqual([]);
  });
}

test('the browser sets the controller’s clock when it has none', async ({ page }) => {
  await page.goto('/control');
  await waitLive(page);
  await expect(async () => {
    const s = (await (await page.request.get('/api/status')).json()) as { utc: string | null };
    expect(s.utc).not.toBeNull();
  }).toPass();
});

test('the browser gives the controller its time zone; the supply’s clock is set by itself or now', async ({ page }) => {
  const errors = watchErrors(page, []);
  const status = async () => (await (await page.request.get('/api/status')).json()) as { zone: { name: string; tz: string } | null };
  await page.goto('/settings/supply');
  await expect(async () => expect((await status()).zone?.name).toBeTruthy()).toPass();
  const card = page.getByTestId('supply-clock');
  const auto = card.getByRole('switch', { name: 'Set the supply’s clock automatically' });
  await expect(auto).toHaveAttribute('aria-checked', 'true');
  await card.getByLabel('Time zone', { exact: true }).selectOption('Europe/Vienna');
  await expect(async () => expect((await status()).zone).toEqual({ name: 'Europe/Vienna', tz: 'STD-1DST,M3.5.0,M10.5.0/3' })).toPass();
  await auto.click();
  await expect(auto).toHaveAttribute('aria-checked', 'false');
  await card.getByRole('button', { name: 'Set the supply’s clock now' }).click();
  await expect(page.getByText('The supply’s clock was set.')).toBeVisible();
  await page.reload(); // the zone stays as chosen: the browser gives its own only when there is none
  await expect(card.getByLabel('Time zone', { exact: true })).toHaveValue('Europe/Vienna');
  await shot(page, 'supply-clock');
  await auto.click();
  await expect(auto).toHaveAttribute('aria-checked', 'true');
  expect(errors).toEqual([]);
});

test('set voltage and current, readout follows; a refused setpoint shows the sentence', async ({ page }) => {
  const errors = watchErrors(page, [422]);
  await resetDevice(page);
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/control');
  await waitLive(page);

  const keypadSet = async (testId: string, digits: string) => {
    await page.getByTestId(`${testId}-value`).click();
    for (const d of digits) await page.getByTestId('keypad').getByRole('button', { name: d === '.' ? 'Decimal point' : d, exact: true }).click();
    await page.getByTestId('kp-set').click();
  };

  await keypadSet('set-i', '2');
  await expect(page.getByTestId('set-i-value')).toContainText('2.00');
  await keypadSet('set-v', '12');
  await expect(page.getByTestId('set-v-value')).toContainText('12.00');
  await page.getByTestId('out-switch').click();
  await expect(page.getByTestId('out-switch')).toHaveText('Switch off');
  await expect(page.getByTestId('out-state')).toHaveText('Output is on');
  // 12 V on 10 Ω: 1.2 A, constant voltage
  await expect(async () => {
    const v = parseFloat((await page.getByTestId('ro-v').innerText()).replace(/[^\d.]/g, ''));
    expect(Math.abs(v - 12)).toBeLessThan(0.05);
  }).toPass();
  await expect(page.getByTestId('mode')).toHaveText('Constant voltage');
  await expect(page.getByTestId('out-chip')).toContainText('ON');

  // 12 V × 10 A = 120 W is above the mock's 100 W input budget: 422 and its sentence
  await keypadSet('set-i', '10');
  await expect(page.locator('.toast').filter({ hasText: 'the input can deliver' }).first()).toBeVisible();
  await expect(page.getByTestId('set-i-value')).toContainText('2.00');

  // a current limit below 1.2 A: constant current
  await keypadSet('set-i', '0.5');
  await expect(page.getByTestId('mode')).toHaveText('Constant current');

  // the supply's own OVP: set it, and a value below V set is refused with the sentence
  await keypadSet('set-ovp', '30');
  await expect(page.getByTestId('set-ovp-value')).toContainText('30.00');
  await keypadSet('set-ovp', '3');
  await expect(page.locator('.toast').filter({ hasText: 'below the voltage setpoint' }).first()).toBeVisible();
  await expect(page.getByTestId('set-ovp-value')).toContainText('30.00');
  await keypadSet('set-ovp', '62');
  await expect(page.getByTestId('set-ovp-value')).toContainText('62.00');
  await expect(page.getByTestId('avail')).toHaveText('100.0 W of 100 W (set by hand)');
  await page.getByTestId('out-switch').click();
  await expect(page.getByTestId('out-switch')).toHaveText('Switch on');
  await expect(page.getByTestId('out-state')).toHaveText('Output is off');
  expect(errors).toEqual([]);
});

test('STOP latches, blocks the output, and is released', async ({ page }) => {
  const errors = watchErrors(page);
  await resetDevice(page);
  await page.setViewportSize({ width: 360, height: 740 });
  await page.goto('/control');
  await waitLive(page);
  await page.getByTestId('out-switch').click();
  await expect(page.getByTestId('out-chip')).toContainText('ON');
  // STOP works with a dialog open: it stays above the sheet
  await page.getByTestId('set-v-value').click();
  await expect(page.getByTestId('keypad')).toBeVisible();
  await page.getByTestId('stop').click();
  await expect(page.getByTestId('banner-stop')).toBeVisible();
  await page.keyboard.press('Escape');
  await expect(page.getByTestId('keypad')).toHaveCount(0);
  await expect(page.getByTestId('out-chip')).toContainText('OFF');
  await expect(page.getByTestId('out-switch')).toBeDisabled();
  await expect(page.getByTestId('out-line')).toContainText('STOP is latched.');
  await shot(page, 'phone-dark-stop-latched');
  await page.getByTestId('stop-release').click();
  await expect(page.getByTestId('banner-stop')).toHaveCount(0);
  await expect(page.getByTestId('out-switch')).toBeEnabled();
  await expect(page.getByTestId('out-chip')).toContainText('OFF');
  expect(errors).toEqual([]);
});

test('the output button waits for the supply, and says so', async ({ page }) => {
  const errors = watchErrors(page, [422]);
  await resetDevice(page);
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/control');
  await waitLive(page);
  const btn = page.getByTestId('out-switch');
  const state = page.getByTestId('out-state');
  await expect(page.getByTestId('out-line')).toHaveText('Ready: 5.00 V, up to 1.00 A');

  // the request takes a moment: neither "on" nor a second tap until the supply reports it
  let go: () => void = () => undefined;
  const held = new Promise<void>((r) => (go = r));
  await page.route('**/api/output', async (route) => {
    await held;
    await route.continue();
  });
  await btn.click();
  await expect(state).toHaveText('Switching on…');
  await expect(btn).toBeDisabled();
  go();
  await expect(state).toHaveText('Output is on');
  await expect(btn).toHaveText('Switch off');
  await expect(btn).toBeEnabled();
  await btn.click();
  await expect(state).toHaveText('Output is off');
  await page.unroute('**/api/output');

  // refused: the state as read again at once, and the device's sentence
  await page.route('**/api/output', (route) => route.fulfill({ status: 422, json: { error: 'Refused for the test.' } }));
  await btn.click();
  await expect(page.locator('.toast').filter({ hasText: 'Refused for the test.' })).toBeVisible();
  await expect(state).toHaveText('Output is off');
  await expect(btn).toBeEnabled();
  await page.unroute('**/api/output');
  // no answer at all: after 3 s it stops waiting
  await page.route('**/api/output', () => undefined);
  await btn.click();
  await expect(state).toHaveText('Switching on…');
  await expect(state).toHaveText('Output is off', { timeout: 5000 });
  await page.unroute('**/api/output');
  expect(errors).toEqual([]);
});

test('the step selector sets what − and + do', async ({ page }) => {
  const errors = watchErrors(page);
  await resetDevice(page);
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/control');
  await waitLive(page);
  const v = page.getByTestId('set-v');
  await expect(page.getByTestId('set-v-value')).toContainText('5.00');
  await v.getByRole('button', { name: 'Voltage up by 0.1 V' }).click();
  await expect(page.getByTestId('set-v-value')).toContainText('5.10');
  await v.getByRole('button', { name: '0.01 V', exact: true }).click();
  await expect(v.getByRole('button', { name: '0.01 V', exact: true })).toHaveAttribute('aria-pressed', 'true');
  await v.getByRole('button', { name: 'Voltage down by 0.01 V' }).click();
  await expect(page.getByTestId('set-v-value')).toContainText('5.09');
  expect(errors).toEqual([]);
});

/** The big values that reach over the edge of their field; with `values`, shows those first (in one
    step with the measurement, so that no new values come in between). */
const readoutsTooWide = (page: Page, values: string[] = []) =>
  page.locator('.ro-grid .readout').evaluateAll((all, texts) =>
    all.flatMap((r, n) => {
      const value = r.querySelector('.ro-value')!;
      if (texts[n]) value.firstChild!.textContent = texts[n];
      const text = r.ownerDocument.createRange();
      text.selectNodeContents(value);
      return text.getBoundingClientRect().right > r.getBoundingClientRect().right ? [r.textContent] : [];
    }), values);

test('the output values fit their fields at full power, on every width', async ({ page }) => {
  await page.goto('/control');
  await expect(page.getByTestId('ro-p')).toContainText('W');
  for (const width of [320, 360, 390, 421, 460, 520, 600, 700, 768, 820, 900, 1000, 1180, 1280, 1500, 1920]) {
    await page.setViewportSize({ width, height: 900 });
    expect(await readoutsTooWide(page, ['60.00', '24.00', '1440.0']), `at ${width} px`).toEqual([]);
    if (width === 360) await shot(page, 'phone-full-power');
  }
});

test('the colours of the quantities can be chosen, per theme, and are kept', async ({ page }) => {
  const errors = watchErrors(page);
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/settings/appearance');
  await page.getByTestId('theme-dark').click();
  const css = (n: string) => page.evaluate<string>(`getComputedStyle(document.documentElement).getPropertyValue('${n}').trim()`);
  expect(await css('--c-v')).toBe('#f2cc60');
  await page.getByTestId('color-set-vivid').click();
  expect(await css('--c-v')).toBe('#ffd500');
  await page.getByTestId('color-i').locator('input').fill('#336699');
  expect(await css('--c-i')).toBe('#336699');
  await expect(page.getByTestId('color-set-own')).toBeVisible();
  await expect(page.getByTestId('color-hard')).toContainText('Current on the dark background');
  await shot(page, 'desktop-dark-own-colours');
  // the light theme has the set, not the dark theme's own colour
  await page.getByTestId('theme-light').click();
  expect(await css('--c-i')).toBe('#006f99');
  await expect(page.getByTestId('color-hard')).toHaveCount(0);
  // a colour of the supply by its name: its shade in each theme
  const list = page.getByTestId('color-p-named');
  await list.selectOption('Teal');
  expect(await css('--c-p')).toBe('#00695c');
  await page.getByTestId('theme-dark').click();
  expect(await css('--c-p')).toBe('#1fb5a5');
  await expect(list).toHaveValue('Teal');
  await expect(page.getByTestId('color-i-named').locator('option:checked')).toHaveText('My own');
  await shot(page, 'desktop-dark-named-colours');
  // every control of a row stays inside its card and off its neighbours, whatever the width
  for (const width of [320, 360, 421, 430, 480, 600, 680, 768, 820, 900, 1024]) {
    await page.setViewportSize({ width, height: 1500 });
    if (width === 360 || width === 430 || width === 768) await shot(page, `width-${width}-named-colours`);
    // The settled page counts (up to 2 s): on a very fast machine one CI run measured the last column
    // still at the previous width. The numbers are there to find the cause if it ever stays wrong.
    const faults = () => page.getByTestId('color-t').evaluate((row) => {
      const r = row.getBoundingClientRect();
      const boxes = [...row.children].map((c) => ({ c: c.className || c.tagName, b: c.getBoundingClientRect() }));
      const out = boxes.filter(({ b }) => b.left < r.left - 0.5 || b.right > r.right + 0.5).map(({ c, b }) => `${c} sticks out: ${b.left} to ${b.right}, row ${r.left} to ${r.right}, window ${row.ownerDocument.documentElement.clientWidth}`);
      boxes.forEach(({ c, b }, i) =>
        boxes.slice(i + 1).forEach(({ c: d, b: e }) => {
          if (b.left < e.right - 0.5 && e.left < b.right - 0.5 && b.top < e.bottom - 0.5 && e.top < b.bottom - 0.5) out.push(`${c} over ${d}`);
        }),
      );
      return out;
    });
    await expect.poll(faults, { message: `at ${width} px`, timeout: 2000 }).toEqual([]);
    expect(await readoutsTooWide(page), `preview at ${width} px`).toEqual([]);
  }
  await page.setViewportSize({ width: 1280, height: 900 });
  // kept after a reload, and used on the Control screen
  await page.getByTestId('theme-dark').click();
  await page.goto('/control');
  await waitLive(page);
  await expect(page.getByTestId('ro-i')).toHaveCSS('color', 'rgb(51, 102, 153)');
  await page.goto('/settings/appearance');
  await page.getByRole('button', { name: 'Reset the colour of current' }).click();
  expect(await css('--c-i')).toBe('#56d4dd');
  await page.getByTestId('color-i').locator('input').fill('#336699');
  const own = page.getByTestId('color-set-own');
  await expect(own).toHaveAttribute('aria-pressed', 'true');
  // a ready-made set keeps the own colours, also over a reload, and "My own" brings them back
  await page.getByTestId('color-set-standard').click();
  expect(await page.evaluate(() => localStorage.getItem('rd6024.colors'))).toBeNull();
  expect(await css('--c-i')).toBe('#56d4dd');
  await expect(own).toHaveAttribute('aria-pressed', 'false');
  await page.reload();
  await page.getByTestId('color-set-cvd').click();
  await own.click();
  expect([await css('--c-i'), await css('--c-p')]).toEqual(['#336699', '#1fb5a5']);
  await expect(own).toHaveAttribute('aria-pressed', 'true');
  // own colours made by 0.1.3, which kept no copy, survive a set as well
  await page.evaluate(() => localStorage.removeItem('rd6024.colors.own'));
  await page.reload();
  await page.getByTestId('color-set-vivid').click();
  await page.reload();
  await own.click();
  expect(await css('--c-i')).toBe('#336699');
  // nobody who never made own colours is offered them
  await page.evaluate(() => localStorage.clear());
  await page.reload();
  await expect(page.getByTestId('color-sets')).toBeVisible();
  await expect(own).toHaveCount(0);
  expect(errors).toEqual([]);
});

test('Local mode greys the values and comes back', async ({ page }) => {
  const errors = watchErrors(page);
  await resetDevice(page);
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/control');
  await waitLive(page);
  await page.getByTestId('local-on').click();
  await page.getByTestId('confirm').getByRole('button', { name: 'Switch to Local' }).click();
  await expect(page.getByTestId('banner-local')).toBeVisible();
  await expect(page.getByTestId('link-chip')).toContainText('Local');
  await expect(page.locator('.readout.stale').first()).toBeVisible();
  await expect(page.getByTestId('out-state')).toHaveText('Output unknown');
  await expect(page.getByTestId('out-switch')).toBeDisabled();
  await page.getByTestId('local-off').click();
  await expect(page.getByTestId('banner-local')).toHaveCount(0);
  await expect(page.getByTestId('link-chip')).toContainText('Supply OK');
  expect(errors).toEqual([]);
});

test('limits need the admin PIN', async ({ page }) => {
  const errors = watchErrors(page, [401]);
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/settings/limits');
  await expect(page.getByTestId('limit-v_max')).toBeDisabled();
  await page.getByTestId('unlock').click();
  const pin = page.getByTestId('pin-dialog');
  await pin.getByRole('button', { name: '9', exact: true }).click();
  for (let k = 0; k < 3; k++) await pin.getByRole('button', { name: '9', exact: true }).click();
  await pin.getByRole('button', { name: 'Unlock' }).click();
  await expect(pin.getByText('Wrong PIN')).toBeVisible();
  for (const d of '1234') await page.keyboard.press(d);
  await page.keyboard.press('Enter');
  await expect(pin).toHaveCount(0);
  await expect(page.getByTestId('limit-v_max')).toBeEnabled();
  await page.getByTestId('limit-v_max').fill('30');
  await page.getByTestId('limits-save').click();
  await expect(page.locator('.toast').filter({ hasText: 'Limits saved' })).toBeVisible();
  await page.getByTestId('limit-v_max').fill('60');
  await page.getByTestId('limits-save').click();
  await expect(page.locator('.toast').filter({ hasText: 'Limits saved' }).first()).toBeVisible();
  expect(errors).toEqual([]);
});

test('the input source: by hand, then the USB-C chip, and back to none', async ({ page }) => {
  const errors = watchErrors(page, []);
  await resetDevice(page);
  await post(page, '/api/admin/unlock', { pin: '1234' });
  await page.setViewportSize({ width: 390, height: 844 });
  await page.goto('/settings/limits');
  const card = page.getByTestId('input-power');
  await expect(card.getByTestId('input-now')).toHaveText('100.0 W (set by hand)');
  await expect(card.getByTestId('input-save')).toBeDisabled();
  await card.getByTestId('input-w').fill('0');
  await card.getByTestId('input-save').click();
  await expect(page.locator('.toast').filter({ hasText: 'from 1 to 5000 W' })).toBeVisible();
  await card.getByTestId('input-w').fill('65');
  await card.getByTestId('input-pct').fill('75');
  await card.getByTestId('input-save').click();
  await expect(card.getByTestId('input-avail')).toHaveText('48.7 W');
  await card.getByTestId('input-source').selectOption('usb_pd');
  await expect(card.getByTestId('input-w')).toHaveCount(0);
  await card.getByTestId('input-save').click();
  await expect(card.getByTestId('input-now')).toHaveText('65.0 W (USB-C PD 20 V 3.25 A)');
  await expect(card.getByText('HUSB238', { exact: true })).toBeVisible();
  await card.getByTestId('input-source').selectOption('none');
  await card.getByTestId('input-save').click();
  await expect(card.getByText('The power limit of 1440 W applies.')).toBeVisible();
  // as it was, for the other tests
  await card.getByTestId('input-source').selectOption('manual');
  await card.getByTestId('input-w').fill('100');
  await card.getByTestId('input-pct').fill('100');
  await card.getByTestId('input-save').click();
  await expect(card.getByTestId('input-now')).toHaveText('100.0 W (set by hand)');
  expect(errors).toEqual([]);
});

test('an upload while the output is on is refused at once, before the file is sent', async ({ page }) => {
  const errors = watchErrors(page, [409]);
  await resetDevice(page);
  await post(page, '/api/admin/unlock', { pin: '1234' });
  await post(page, '/api/output', { on: true });
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/settings/device');
  await expect(page.getByTestId('fw-version')).toHaveText('0.1.0');
  await expect(page.getByTestId('ota-output-on')).toBeVisible();
  await page.getByTestId('ota-file').setInputFiles({ name: 'big.bin', mimeType: 'application/octet-stream', buffer: Buffer.alloc(40 * 1024 * 1024, 0xe9) });
  await page.getByTestId('ota-upload').click();
  const t0 = Date.now();
  await page.getByTestId('confirm').getByRole('button', { name: 'Install' }).click();
  await expect(page.locator('.toast').filter({ hasText: 'Switch the output off before updating' }).first()).toBeVisible();
  expect(Date.now() - t0).toBeLessThan(5000);
  await expect(page.getByTestId('ota-progress')).toHaveCount(0);
  await expect(page.getByTestId('reboot-sheet')).toHaveCount(0);
  await post(page, '/api/output', { on: false });
  expect(errors.filter((e) => !/ERR_/.test(e))).toEqual([]);
});

test('a failed check for updates shows its sentence', async ({ page }) => {
  const errors = watchErrors(page);
  await resetDevice(page);
  await post(page, '/api/_mock', { ota_check_fails: true });
  await page.setViewportSize({ width: 360, height: 740 });
  await page.goto('/settings/device');
  await page.getByTestId('ota-check').click();
  await expect(page.getByTestId('ota-check')).toHaveText('Checking…');
  await expect(page.locator('.toast').filter({ hasText: 'GitHub could not be reached' })).toBeVisible();
  await expect(page.getByTestId('ota-check')).toHaveText('Check for updates');
  await post(page, '/api/_mock', { ota_check_fails: false });
  expect(errors).toEqual([]);
});

test('Wi-Fi: scan shows the last list while scanning again; connect now', async ({ page }) => {
  const errors = watchErrors(page, [409]);
  await post(page, '/api/admin/unlock', { pin: '1234' });
  await page.setViewportSize({ width: 768, height: 1024 });
  await page.goto('/settings/wifi');
  await expect(page.getByTestId('saved-network').filter({ hasText: 'workshop' }).locator('.mini.ok')).toHaveText('connected');
  await page.getByTestId('wifi-scan').click();
  await expect(page.getByTestId('scan-result').first()).toBeVisible();
  await page.getByTestId('wifi-scan').click();
  await expect(page.locator('.stale-list')).toBeVisible();
  await shot(page, 'tablet-light-wifi-rescan');
  await expect(page.locator('.stale-list')).toHaveCount(0);
  await page.getByTestId('saved-network').filter({ hasText: 'eduroam' }).getByRole('button', { name: 'Connect now' }).click();
  await expect(page.locator('.toast').filter({ hasText: 'not in range' })).toBeVisible();
  expect(errors).toEqual([]);
});

test('firmware upload: progress, restart, page reloads', async ({ page }) => {
  const errors = watchErrors(page);
  await resetDevice(page);
  await page.setViewportSize({ width: 1280, height: 900 });
  await page.goto('/settings/device');
  await expect(page.getByTestId('fw-version')).toHaveText('0.1.0');
  await page.getByTestId('ota-file').setInputFiles({ name: 'rd6024-v0.2.0.bin', mimeType: 'application/octet-stream', buffer: Buffer.alloc(256 * 1024, 0xe9) });
  await expect(page.getByTestId('ota-drop')).toContainText('rd6024-v0.2.0.bin');
  await page.getByTestId('ota-upload').click();
  await page.getByTestId('confirm').getByRole('button', { name: 'Install' }).click();
  // not admin yet: the PIN first, then the upload goes on by itself
  const pin = page.getByTestId('pin-dialog');
  await expect(pin).toBeVisible();
  for (const d of '1234') await pin.getByRole('button', { name: d, exact: true }).click();
  await pin.getByRole('button', { name: 'Unlock' }).click();
  await expect(page.getByTestId('reboot-sheet')).toBeVisible();
  await shot(page, 'desktop-dark-ota-reboot');
  // the mock is down for 4 s after 1.5 s; the sheet polls every 2 s and reloads the page
  await page.waitForEvent('load', { timeout: 30_000 });
  await expect(page.getByTestId('reboot-sheet')).toHaveCount(0);
  await expect(page.getByTestId('conn').locator('.dot.live')).toBeVisible();
  // errors while the device was down (failed requests) are expected; none after the reload
  expect(errors.filter((e) => !/Failed to load resource|ERR_|WebSocket/.test(e))).toEqual([]);
});

test('pre-releases are offered only when switched on', async ({ page }) => {
  await page.setViewportSize({ width: 360, height: 740 });
  await page.goto('/settings/device');
  const sw = page.getByRole('switch', { name: 'Offer pre-releases' });
  await expect(sw).toBeEnabled();
  await expect(sw).toHaveAttribute('aria-checked', 'false');
  await sw.click();
  const pin = page.getByTestId('pin-dialog');
  for (const d of '1234') await pin.getByRole('button', { name: d, exact: true }).click();
  await pin.getByRole('button', { name: 'Unlock' }).click();
  await expect(sw).toHaveAttribute('aria-checked', 'true');
  await page.getByTestId('ota-check').click();
  await expect(page.getByTestId('ota-check-result')).toContainText('Pre-release 0.2.1 is available');
  await expect(page.getByTestId('ota-check-result')).toContainText('may not have been tested');
  await page.getByTestId('ota').scrollIntoViewIfNeeded();
  await shot(page, 'phone-prereleases');
  const setPre = async (prereleases: boolean) => {
    const r = await page.request.put('/api/ota/settings', { data: { prereleases }, headers: { 'X-RD6024': '1' } });
    expect(r.status()).toBe(200);
  };
  // changed in another browser meanwhile: nothing else than the version shown is installed
  await setPre(false);
  await page.getByRole('button', { name: 'Install 0.2.1' }).click();
  await expect(page.getByText('GitHub now offers version 0.2.0 instead of 0.2.1')).toBeVisible();
  await expect(page.getByTestId('ota-check-result')).toContainText('Version 0.2.0 is available');
  await setPre(true);
  // off again: the result of the other choice goes away
  await sw.click();
  await expect(sw).toHaveAttribute('aria-checked', 'false');
  await expect(page.getByTestId('ota-check-result')).toHaveCount(0);
});

test('check for updates and install: progress, restart, new version', async ({ page }) => {
  const errors = watchErrors(page);
  await page.setViewportSize({ width: 360, height: 740 });
  await page.goto('/settings/device');
  await page.getByTestId('ota-check').click();
  await expect(page.getByTestId('ota-check-result')).toContainText('0.2.0 is available');
  await page.getByRole('button', { name: 'Install 0.2.0' }).click();
  // each test has its own browser context, so no admin cookie yet: the PIN first
  const pin = page.getByTestId('pin-dialog');
  await expect(pin).toBeVisible();
  for (const d of '1234') await pin.getByRole('button', { name: d, exact: true }).click();
  await pin.getByRole('button', { name: 'Unlock' }).click();
  await expect(page.getByRole('progressbar')).toBeVisible();
  await expect(page.getByTestId('reboot-sheet')).toBeVisible({ timeout: 15_000 });
  await page.waitForEvent('load', { timeout: 30_000 });
  await expect(page.getByTestId('fw-version')).toHaveText('0.2.0');
  expect(errors.filter((e) => !/Failed to load resource|ERR_|WebSocket/.test(e))).toEqual([]);
});

test('security reminder until the PIN and the access point password are changed', async ({ page }) => {
  const errors = watchErrors(page);
  await page.setViewportSize({ width: 360, height: 740 });
  await page.emulateMedia({ reducedMotion: 'reduce' });
  await page.goto('/control');
  await waitLive(page);
  await expect(page.locator('[data-testid="quick-menu"] .badge-dot')).toBeVisible();
  await page.getByTestId('quick-menu').click();
  await page.getByTestId('menu-security').click();
  await expect(page.getByTestId('security-notice')).toBeVisible();
  await shot(page, 'phone-dark-security-notice');
  await page.getByTestId('change-pin').click();
  const d = page.getByTestId('pin-change');
  const inputs = d.locator('input');
  await inputs.nth(0).fill('1234');
  await inputs.nth(1).fill('5678');
  await inputs.nth(2).fill('5678');
  await shot(page, 'phone-dark-change-pin');
  await d.getByRole('button', { name: 'Change PIN' }).click();
  await expect(d).toHaveCount(0);
  await expect(page.getByTestId('security-notice')).toContainText('access point');
  // the access point password, on the Wi-Fi page (needs admin: the new PIN)
  await page.goto('/settings/wifi');
  await page.getByTestId('ap-password-open').click();
  await page.getByTestId('ap-password').locator('input[type=password]').fill('a-long-new-password');
  await page.getByTestId('ap-password').getByRole('button', { name: 'Save' }).click();
  const pin = page.getByTestId('pin-dialog');
  for (const k of '5678') await pin.getByRole('button', { name: k, exact: true }).click();
  await pin.getByRole('button', { name: 'Unlock' }).click();
  await expect(page.getByTestId('security-notice')).toHaveCount(0);
  await expect(page.locator('[data-testid="quick-menu"] .badge-dot')).toHaveCount(0);
  expect(errors).toEqual([]);
});

test('help: getting started from the menu, links between articles, back and the index', async ({ page }) => {
  const errors = watchErrors(page);
  await page.goto('/control');
  await waitLive(page);
  await page.getByTestId('quick-menu').click();
  await page.getByTestId('menu-help').click();
  const sheet = page.getByTestId('help-sheet');
  await expect(sheet).toContainText('Help: Getting started');
  await expect(sheet.getByTestId('help-index')).toHaveCount(0);
  // a link to another article opens it in the same sheet
  await sheet.locator('article a[href="help:battery"]').first().click();
  await expect(sheet).toContainText('Help: Battery');
  await expect(sheet).toContainText('Charge a battery');
  await sheet.getByTestId('help-back').click();
  await expect(sheet).toContainText('Help: Getting started');
  await expect(sheet.getByTestId('help-back')).toHaveCount(0);
  await page.keyboard.press('Escape');
  await expect(sheet).toHaveCount(0);
  // every article ends with the way to all topics
  await page.getByRole('button', { name: 'Help: Control' }).click();
  await sheet.getByTestId('help-index').click();
  await expect(sheet).toContainText('Help: Getting started');
  await expect(sheet.getByTestId('help-back')).toContainText('Back to Control');
  expect(errors).toEqual([]);
});
