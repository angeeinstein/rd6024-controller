/* The mock device is the UI tests' stand-in for the firmware: it must follow docs/spec/api.md. */
import { describe, expect, it } from 'vitest';
import { ADMIN_PIN, CSRF_SENTENCE, hostAllowed, MockDevice } from '../mock/device';

function device() {
  let t = 1_000_000;
  const d = new MockDevice({ now: () => t });
  const step = (ms: number) => {
    for (let k = 0; k < ms / 200; k++) {
      t += 200;
      d.tick();
    }
  };
  const call = (method: string, path: string, body?: unknown, cookie?: string) => d.handle({ method, path, query: {}, body, cookie, csrf: true });
  return { d, step, call, now: () => t, advance: (ms: number) => (t += ms) };
}

describe('mock device', () => {
  it('answers every response with no-store', () => {
    const { call } = device();
    expect(call('GET', '/api/status').headers?.['Cache-Control']).toBe('no-store');
  });

  it('simulates CV and CC on a 10 Ω load', () => {
    const { d, step, call } = device();
    expect(call('POST', '/api/output', { v_set: 5, i_set: 1, on: true }).status).toBe(200);
    step(400);
    expect(d.state().out.mode).toBe('CV');
    expect(d.state().out.i).toBeCloseTo(0.5, 1);
    call('POST', '/api/output', { i_set: 0.2 });
    step(400);
    expect(d.state().out.mode).toBe('CC');
    expect(d.state().out.v).toBeCloseTo(2, 1);
  });

  it('refuses setpoints above the limits and the budget with a sentence (422)', () => {
    const { call } = device();
    const r1 = call('POST', '/api/output', { v_set: 61 });
    expect(r1.status).toBe(422);
    expect((r1.body as { error: string }).error).toBe('61 V is above the limit of 60 V.');
    const r2 = call('POST', '/api/output', { v_set: 20, i_set: 10 });
    expect(r2.status).toBe(422);
    expect((r2.body as { error: string }).error).toMatch(/200 W is more than the 100 W the input can deliver/);
  });

  it('latches STOP: 409 until released, and the output stays off', () => {
    const { d, call } = device();
    call('POST', '/api/output', { on: true });
    call('POST', '/api/stop');
    expect(d.state().stop_latched).toBe(true);
    expect(d.state().out.on).toBe(false);
    const r = call('POST', '/api/output', { on: true });
    expect(r.status).toBe(409);
    call('POST', '/api/stop/release');
    expect(d.state().stop_latched).toBe(false);
    expect(d.state().out.on).toBe(false);
  });

  it('Local mode: link "local", no measurements (null), 409 for setpoints', () => {
    const { d, step, call } = device();
    call('POST', '/api/local', { on: true });
    expect(d.state().psu.link).toBe('local');
    d.drain();
    step(400);
    const samples = d.drain().find((m) => m.type === 'samples');
    expect(samples && samples.type === 'samples' ? samples.ch['out1.v'][0] : 'x').toBeNull();
    expect(call('POST', '/api/output', { v_set: 3 }).status).toBe(409);
  });

  it('needs the admin PIN for limits, with an HttpOnly cookie', () => {
    const { d, call } = device();
    expect(call('PUT', '/api/limits', { v_max: 30 }).status).toBe(401);
    expect(call('POST', '/api/admin/unlock', { pin: '0000' }).status).toBe(401);
    const u = call('POST', '/api/admin/unlock', { pin: ADMIN_PIN });
    const cookie = u.headers?.['Set-Cookie'] ?? '';
    expect(cookie).toMatch(/HttpOnly/);
    const c = cookie.split(';')[0];
    expect(d.status(true).admin).toBe(true);
    call('POST', '/api/output', { v_set: 40 });
    expect(call('PUT', '/api/limits', { v_max: 30 }, c).status).toBe(200);
    expect(d.state().out.v_set).toBe(30);
  });

  it('keeps a history and buckets it above max_points', () => {
    const { d, step } = device();
    step(10_000);
    const full = d.history(0, ['out1.v'], 1000);
    expect(full.buckets).toBeNull();
    expect(full.ch?.['out1.v'].length).toBe(50);
    const b = d.history(0, ['out1.v'], 10);
    expect(b.ch).toBeNull();
    expect(b.buckets?.ch['out1.v'].min.length).toBe(10);
    expect(b.buckets?.dt_ms).toBe(1000);
  });

  it('goes down for a while after an OTA upload and comes back with a new time base', () => {
    const { d, step, call } = device();
    const c = (call('POST', '/api/admin/unlock', { pin: ADMIN_PIN }).headers?.['Set-Cookie'] ?? '').split(';')[0];
    step(5000);
    expect(d.handle({ method: 'POST', path: '/api/ota/upload', query: {}, rawLength: 1000, cookie: c, csrf: true }).status).toBe(200);
    step(1600);
    expect(d.isDown()).toBe(true);
    step(5000);
    expect(d.isDown()).toBe(false);
    expect(d.tMs()).toBeLessThan(2000);
  });

  it('has a manual 100 W budget object in the state', () => {
    const { d } = device();
    expect(d.state().budget).toEqual({ source: 'manual', source_w: 100, available_w: 100, text: 'set by hand' });
  });

  it('takes the input source, lowers the setpoints to it and refuses what is not possible', () => {
    const { d, call } = device();
    expect(call('PUT', '/api/limits', { input: { source: 'none' } }).status).toBe(401);
    const c = String(call('POST', '/api/admin/unlock', { pin: '1234' }).headers?.['Set-Cookie']).split(';')[0];
    call('POST', '/api/output', { v_set: 20, i_set: 4 });
    expect(call('PUT', '/api/limits', { input: { source: 'usb_pd', usable_pct: 75 } }, c).status).toBe(200);
    expect(d.state().budget).toEqual({ source: 'usb_pd', source_w: 65, available_w: 48.75, text: 'USB-C PD 20 V 3.25 A' });
    expect(d.state().out.i_set).toBe(2.43);
    expect(call('PUT', '/api/limits', { input: { source: 'usb' } }, c).status).toBe(422);
    expect(call('PUT', '/api/limits', { input: { source: 'manual', source_w: 0 } }, c).status).toBe(422);
    expect(call('PUT', '/api/limits', { input: { source: 'none' } }, c).status).toBe(200);
    expect(d.state().budget).toBeNull();
  });

  it('sets OVP/OCP within the rules and refuses with a sentence', () => {
    const { d, call } = device();
    expect(call('PUT', '/api/protection', { ovp: 30, ocp: 10 }).status).toBe(200);
    expect(d.state().ovp).toBe(30);
    expect(d.state().ocp).toBe(10);
    const low = call('PUT', '/api/protection', { ovp: 3 });
    expect(low.status).toBe(422);
    expect((low.body as { error: string }).error).toMatch(/below the voltage setpoint of 5 V/);
    expect(call('PUT', '/api/protection', { ocp: 26 }).status).toBe(422);
  });

  it('locks unlocking for 30 s after five wrong PINs (429) and changes the PIN', () => {
    const { d, call } = device();
    for (let k = 0; k < 4; k++) expect(call('POST', '/api/admin/unlock', { pin: '0000' }).status).toBe(401);
    const r = call('POST', '/api/admin/unlock', { pin: '0000' });
    expect(r.status).toBe(429);
    expect((r.body as { error: string }).error).toMatch(/30 s/);
    expect(call('POST', '/api/admin/unlock', { pin: ADMIN_PIN }).status).toBe(429);
    expect(d.status(false).security?.default_pin).toBe(true);
    expect(call('POST', '/api/admin/pin', { old: ADMIN_PIN, new: '12' }).status).toBe(422);
    expect(call('POST', '/api/admin/pin', { old: ADMIN_PIN, new: '5678' }).status).toBe(200);
    expect(d.status(false).security?.default_pin).toBe(false);
  });

  it('switches the PIN off and on again (D17)', () => {
    const { call } = device();
    const info = (cookie?: string) => call('GET', '/api/status', undefined, cookie).body as { admin: boolean; security: { pin_required: boolean; default_pin: boolean } };
    // Off needs admin while the PIN is on.
    expect(call('POST', '/api/admin/required', { on: false }).status).toBe(401);
    const c = (call('POST', '/api/admin/unlock', { pin: ADMIN_PIN }).headers?.['Set-Cookie'] ?? '').split(';')[0];
    expect(call('POST', '/api/admin/required', { on: false }, c).status).toBe(200);
    // Off: every request has admin rights, and the factory PIN is no longer a warning.
    expect(info()).toMatchObject({ admin: true, security: { pin_required: false, default_pin: false } });
    expect(call('PUT', '/api/limits', { v_max: 30 }).status).toBe(200);
    // On again only with a new PIN, not 1234; then admin is needed again.
    expect(call('POST', '/api/admin/required', { on: true }).status).toBe(422);
    expect(call('POST', '/api/admin/required', { on: true, pin: ADMIN_PIN }).status).toBe(422);
    expect(call('POST', '/api/admin/required', { on: true, pin: '4711' }).status).toBe(200);
    expect(info()).toMatchObject({ admin: false, security: { pin_required: true, default_pin: false } });
    expect(call('PUT', '/api/limits', { v_max: 20 }).status).toBe(401);
    expect(call('POST', '/api/admin/unlock', { pin: '4711' }).status).toBe(200);
  });

  it('has no clock until the browser sends one', () => {
    const { d, call } = device();
    expect(d.status(false).utc).toBeNull();
    expect(call('POST', '/api/time', { unix_ms: Date.parse('2026-12-18T10:00:00Z') }).status).toBe(200);
    expect(d.status(false).utc).toBe('2026-12-18T10:00:00Z');
  });

  it('keeps own limits apart from the hardware ones; null removes them', () => {
    const { call } = device();
    const c = (call('POST', '/api/admin/unlock', { pin: ADMIN_PIN }).headers?.['Set-Cookie'] ?? '').split(';')[0];
    call('PUT', '/api/limits', { v_max: 30 }, c);
    let l = call('GET', '/api/limits').body as { v_max: number; user: { v_max: number | null } };
    expect(l.v_max).toBe(30);
    expect(l.user.v_max).toBe(30);
    call('PUT', '/api/limits', { v_max: null }, c);
    l = call('GET', '/api/limits').body as { v_max: number; user: { v_max: number | null } };
    expect(l.v_max).toBe(60);
    expect(l.user.v_max).toBeNull();
  });

  it('answers a scan with the previous results while scanning', () => {
    const { step, call } = device();
    call('POST', '/api/wifi/scan');
    step(2000);
    expect(Array.isArray(call('GET', '/api/wifi/scan').body)).toBe(true);
    call('POST', '/api/wifi/scan');
    const r = call('GET', '/api/wifi/scan');
    expect(r.status).toBe(202);
    expect((r.body as { results: unknown[] }).results.length).toBeGreaterThan(0);
  });

  it('refuses an upload before the body: 401 without admin', () => {
    const { d } = device();
    expect(d.otaPrecheck(undefined)?.status).toBe(401);
  });

  it('refuses changes without the X-RD6024 header (403), except STOP', () => {
    const { d } = device();
    const r = d.handle({ method: 'POST', path: '/api/output', query: {}, body: { on: true } });
    expect(r.status).toBe(403);
    expect((r.body as { error: string }).error).toBe(CSRF_SENTENCE);
    expect(d.state().out.on).toBe(false);
    expect(d.handle({ method: 'GET', path: '/api/status', query: {} }).status).toBe(200);
    expect(d.handle({ method: 'POST', path: '/api/stop', query: {} }).status).toBe(200);
    expect(d.state().stop_latched).toBe(true);
  });

  it('answers 421 to a foreign Host (DNS rebinding)', () => {
    const { d } = device();
    expect(d.handle({ method: 'GET', path: '/api/status', query: {}, host: 'evil.example.com' }).status).toBe(421);
    for (const h of ['192.168.1.50', '127.0.0.1:4179', 'localhost:5173', 'rd6024.local', 'rd6024-1a2b3c.local:80', '[::1]:5173']) expect(hostAllowed(h), h).toBe(true);
    for (const h of ['example.com', 'rd6024.local.evil.com', 'localhost.example.com', '']) expect(hostAllowed(h), h).toBe(false);
  });

  it('refuses an upload while the output is on, before the body', () => {
    const { d, call } = device();
    const c = (call('POST', '/api/admin/unlock', { pin: ADMIN_PIN }).headers?.['Set-Cookie'] ?? '').split(';')[0];
    call('POST', '/api/output', { on: true });
    const r = d.otaPrecheck(c);
    expect(r?.status).toBe(409);
    expect((r?.body as { error: string }).error).toMatch(/^Switch the output off before updating/);
  });

  it('checks for updates in the background', () => {
    const { d, call, advance } = device();
    expect((call('GET', '/api/ota/check').body as { state: string }).state).toBe('idle');
    expect(call('POST', '/api/ota/check').status).toBe(202);
    expect((call('GET', '/api/ota/check').body as { state: string }).state).toBe('checking');
    advance(1500);
    const done = call('GET', '/api/ota/check').body as { state: string; latest: string; newer: boolean };
    expect(done).toMatchObject({ state: 'done', latest: '0.2.0', newer: true });
    d.otaCheckFails = true;
    call('POST', '/api/ota/check');
    advance(1500);
    expect(call('GET', '/api/ota/check').body).toMatchObject({ state: 'error', error: expect.stringMatching(/GitHub/) });
  });

  it('offers pre-releases only when that is switched on', () => {
    const { call, advance } = device();
    const check = () => {
      call('POST', '/api/ota/check');
      advance(1500);
      return call('GET', '/api/ota/check').body;
    };
    expect(check()).toMatchObject({ latest: '0.2.0', prerelease: false, prereleases: false });
    expect(call('PUT', '/api/ota/settings', { prereleases: true }).status).toBe(401);
    const c = (call('POST', '/api/admin/unlock', { pin: ADMIN_PIN }).headers?.['Set-Cookie'] ?? '').split(';')[0];
    expect(call('PUT', '/api/ota/settings', {}, c).status).toBe(422);
    expect(call('PUT', '/api/ota/settings', { prereleases: true }, c).status).toBe(200);
    // the last check was made with the other choice
    expect(call('GET', '/api/ota/check').body).toMatchObject({ state: 'idle', prereleases: true });
    expect(check()).toMatchObject({ latest: '0.2.1', prerelease: true, prereleases: true });
    call('POST', '/api/ota/check');
    expect(call('PUT', '/api/ota/settings', { prereleases: false }, c).status).toBe(409);
    advance(1500);
    // only the version that was shown is installed
    expect(call('POST', '/api/ota/install', {}, c).status).toBe(422);
    expect(call('POST', '/api/ota/install', { version: '0.2.0' }, c).status).toBe(202);
    expect(call('GET', '/api/ota/status').body).toMatchObject({ state: 'error', error: expect.stringMatching(/0\.2\.1 instead of 0\.2\.0/) });
    expect(call('POST', '/api/ota/install', { version: '0.2.1' }, c).status).toBe(202);
    expect(call('GET', '/api/ota/status').body).toMatchObject({ state: 'downloading', error: null });
  });

  it('doubles the lockout each round, up to 15 min', () => {
    const { call, advance } = device();
    const round = () => {
      let r = call('POST', '/api/admin/unlock', { pin: '0000' });
      for (let k = 0; k < 4; k++) r = call('POST', '/api/admin/unlock', { pin: '0000' });
      return (r.body as { error: string }).error;
    };
    expect(round()).toMatch(/30 s/);
    advance(31_000);
    expect(round()).toMatch(/60 s/);
    advance(61_000);
    expect(round()).toMatch(/120 s/);
  });
});
