/* A mock RD6024 controller implementing docs/spec/api.md, for UI development
   (`npm run dev:mock`) and the browser tests. A simulated supply with a resistive load (10 Ω):
   CV/CC, setpoint limits and the input power budget with the same kind of sentences as the
   firmware, STOP latch, Local mode, protection, events, a history ring, presets, Wi-Fi with a
   scan list, OTA upload/install with a "reboot", and the admin PIN 1234.

   Pure TypeScript without Node or browser APIs, so the unit tests can drive it directly; the
   Vite plugin (plugin.ts) puts it behind HTTP and a WebSocket. */
import type {
  Channel,
  DevEvent,
  EventLevel,
  History,
  LimitsInfo,
  Owner,
  Preset,
  ScanResult,
  Status,
  SupplySettings,
  SupplyState,
  WifiInfo,
  WsServerMsg,
} from '../src/api/types';

export const ADMIN_PIN = '1234';
export const UI_HASH = 'mock00000000';
const SAMPLE_MS = 200;
const HISTORY_FRAMES = (30 * 60 * 1000) / SAMPLE_MS;
const REBOOT_MS = 4000;

export interface MockRequest {
  method: string;
  path: string;
  query: Record<string, string>;
  /** parsed JSON body, or undefined */
  body?: unknown;
  /** length of a raw body (firmware upload) */
  rawLength?: number;
  cookie?: string;
  /** the request carried the header X-RD6024 (needed for every POST, PUT and DELETE) */
  csrf?: boolean;
  /** the Host header; undefined skips the check (unit tests) */
  host?: string;
}

/** Spec: the Host must be an IP address, a *.local name or the device's own hostname, against
    DNS rebinding. localhost passes too (development). */
export function hostAllowed(host: string): boolean {
  const h = host.trim().toLowerCase();
  if (/^\[[0-9a-f:.]+\](:\d+)?$/.test(h)) return true; // IPv6 literal
  const name = h.replace(/:\d+$/, '');
  if (/^\d{1,3}(\.\d{1,3}){3}$/.test(name)) return true;
  return name === 'localhost' || name.endsWith('.local') || name === 'rd6024-1a2b3c';
}

export const CSRF_SENTENCE = "This request must come from the controller's own web page (header X-RD6024 missing).";

export interface MockResponse {
  status: number;
  body?: unknown;
  headers?: Record<string, string>;
}

const CHANNELS: Channel[] = [
  { name: 'out1.v', unit: 'V', label: 'Voltage' },
  { name: 'out1.i', unit: 'A', label: 'Current' },
  { name: 'out1.p', unit: 'W', label: 'Power' },
  { name: 'out1.v_set', unit: 'V', label: 'Voltage setpoint' },
  { name: 'out1.i_set', unit: 'A', label: 'Current setpoint' },
  { name: 'out1.on', unit: '', label: 'Output on' },
  { name: 'in.v', unit: 'V', label: 'Input voltage' },
  { name: 'temp.int', unit: '°C', label: 'Internal temperature' },
  { name: 'temp.ext', unit: '°C', label: 'Probe temperature' },
];

const MODEL_IDS: Record<string, number> = { RD6006: 60062, RD6012: 60121, RD6018: 60181, RD6024: 60241, RD6030: 60301, RD6006P: 60065, RD6012P: 60125 };
const MODEL_RATINGS: Record<string, { v: number; i: number; p: number }> = {
  RD6006: { v: 60, i: 6, p: 360 },
  RD6006P: { v: 60, i: 6, p: 360 },
  RD6012: { v: 60, i: 12, p: 720 },
  RD6012P: { v: 60, i: 12, p: 720 },
  RD6018: { v: 60, i: 18, p: 1080 },
  RD6024: { v: 60, i: 24, p: 1440 },
  RD6030: { v: 60, i: 30, p: 1800 },
};

const r2 = (v: number) => Math.round(v * 100) / 100;
const r3 = (v: number) => Math.round(v * 1000) / 1000;
/** "12.5", "12", "0.25": a number as a person writes it */
const num = (v: number) => String(Number(v.toFixed(3)));

const err = (status: number, error: string): MockResponse => ({ status, body: { error } });
const ok = (body: unknown = { ok: true }, status = 200): MockResponse => ({ status, body });

/** A deterministic noise source, so screenshots and tests are stable enough. */
function noise(seed: { s: number }): number {
  seed.s = (seed.s * 1664525 + 1013904223) % 4294967296;
  return seed.s / 4294967296 - 0.5;
}

export class MockDevice {
  private now: () => number;
  private bootAt: number;
  private downUntil = 0;
  private seed = { s: 12345 };
  private lastTick: number;
  private lastSampleT: number;
  bootCount = 1;

  // supply
  model = 'RD6024';
  loadOhms = 10;
  sim = true;
  out = { on: false, v_set: 5, i_set: 1, v: 0, i: 0, p: 0 };
  ovp = 62;
  ocp = 24.5;
  vIn = 48;
  tempInt = 24.5;
  ah = 0;
  wh = 0;
  protection: 'none' | 'OVP' | 'OCP' | 'other' = 'none';
  owner: Owner = 'manual';
  stopLatched = false;
  local = false;
  ccCvSince: number | null = null;
  mode: 'CV' | 'CC' | 'OFF' = 'OFF';
  /** the owner's own limits (null: the hardware value applies) */
  userLimits: { v_max: number | null; i_max: number | null; p_max: number | null } = { v_max: null, i_max: null, p_max: null };
  /** the limits in force: per field the lower of the owner's and the hardware's */
  get limits(): { v_max: number; i_max: number; p_max: number } {
    const r = MODEL_RATINGS[this.model] ?? MODEL_RATINGS.RD6024;
    return { v_max: Math.min(this.userLimits.v_max ?? r.v, r.v), i_max: Math.min(this.userLimits.i_max ?? r.i, r.i), p_max: Math.min(this.userLimits.p_max ?? r.p, r.p) };
  }
  /** a manual 100 W input budget, so refusals by the budget can be tried */
  budgetW: number | null = 100;
  /** the controller's clock is not set until NTP or the browser (POST /api/time) sets it */
  clockSet = false;
  private clockOffset = 0;
  adminPin = ADMIN_PIN;
  /** false until the access point's password is changed from the factory default */
  apPasswordChanged = false;
  mdnsShared = true;
  staSsid = 'workshop';
  private wrongPins = 0;
  private lockedUntil = 0;
  private prevScan: ScanResult[] | null = null;
  /** test hook (POST /api/_mock): refuse firmware uploads with 409, as while a charge runs */
  refuseOta = false;
  /** test hook: the next update checks fail as if GitHub could not be reached */
  otaCheckFails = false;
  private otaCheck: { state: 'idle' | 'checking' | 'done' | 'error'; doneAt: number } = { state: 'idle', doneAt: 0 };
  /** lockout rounds: 30 s, doubling each round up to 15 min */
  private lockRounds = 0;
  settings: SupplySettings = { backlight: 4, buzzer: true, boot_power: false, take_ok: true, take_out: false, logo: true, language: 0 };
  presets: Preset[] = Array.from({ length: 9 }, (_, k) => ({
    n: k + 1,
    v: [3.3, 5, 12, 13.8, 24, 14.4, 28.8, 48, 54.6][k],
    i: [1, 2, 3, 5, 2, 2, 1, 1, 0.5][k],
    ovp: 62,
    ocp: 24.5,
    name: ['3.3 V logic', '5 V USB', '12 V', '13.8 V car', '24 V', 'LiFePO4 4S', null, '48 V', null][k],
  }));

  // controller
  private events: DevEvent[] = [];
  private nextEventId = 1;
  private pending: WsServerMsg[] = [];
  private adminTokens = new Set<string>();
  private tokenSeq = 1;
  wifiSaved = [
    { ssid: 'workshop', enterprise: false, last_ok_utc: '2026-12-18T08:12:00Z', wrong_password: false, password: 'secret123' },
    { ssid: 'eduroam', enterprise: true, last_ok_utc: null as string | null, wrong_password: false, password: 'x' },
  ];
  private scanDoneAt = 0;
  private scanStarted = false;
  private ota = { state: 'idle' as 'idle' | 'downloading' | 'writing' | 'done' | 'error', progress: 0, startedAt: 0 };
  fwVersion = '0.1.0';
  private rebootAt = 0;

  // history: one frame per sample
  private hT: number[] = [];
  private hV: Record<string, (number | null)[]> = {};
  private lastStateJson = '';

  constructor(opts: { now?: () => number } = {}) {
    this.now = opts.now ?? (() => Date.now());
    this.bootAt = this.now();
    this.lastTick = this.now();
    this.lastSampleT = 0;
    for (const c of CHANNELS) this.hV[c.name] = [];
    this.event('info', 'boot', 'The controller started. Simulated supply RD6024 with a 10 Ω load.');
    this.pending = [];
  }

  // ------------------------------------------------------------------ time
  tMs(): number {
    return this.now() - this.bootAt;
  }
  private utc(): string | null {
    return this.clockSet ? new Date(this.now() + this.clockOffset).toISOString().replace(/\.\d+Z$/, 'Z') : null;
  }
  /** Rebooting: no HTTP answers and no WebSocket. */
  isDown(): boolean {
    return this.now() < this.downUntil;
  }
  private reboot(): void {
    this.downUntil = this.now() + REBOOT_MS;
    this.rebootAt = 0;
    this.bootCount++;
    // the output state is not touched by a restart (safe boot); RAM is
    this.bootAt = this.downUntil;
    this.lastSampleT = 0;
    this.hT = [];
    for (const c of CHANNELS) this.hV[c.name] = [];
    this.events = [];
    this.adminTokens.clear();
    this.ota = { state: 'idle', progress: 0, startedAt: 0 };
    this.lastStateJson = '';
    this.event('info', 'boot', `The controller started (start ${this.bootCount}).`);
    this.pending = [];
  }

  // ------------------------------------------------------------------ events
  private event(level: EventLevel, name: string, text: string): DevEvent {
    const e: DevEvent = { id: this.nextEventId++, t_ms: Math.max(0, this.tMs()), utc: this.utc(), level, name, text };
    this.events.push(e);
    if (this.events.length > 200) this.events.shift();
    this.pending.push({ type: 'event', event: e });
    return e;
  }

  // ------------------------------------------------------------------ state
  private link(): 'ok' | 'local' {
    return this.local ? 'local' : 'ok';
  }

  state(): SupplyState {
    const r = MODEL_RATINGS[this.model] ?? MODEL_RATINGS.RD6024;
    return {
      out: { on: this.out.on, mode: this.out.on ? this.mode : 'OFF', v_set: this.out.v_set, i_set: this.out.i_set, v: r2(this.out.v), i: r3(this.out.i), p: r2(this.out.p) },
      psu: { link: this.link(), model: this.model, firmware: '1.36', sim: this.sim },
      owner: this.owner,
      stop_latched: this.stopLatched,
      local: this.local,
      v_in: r2(this.vIn),
      temp_int: Math.round(this.tempInt),
      temp_ext: null,
      ah: r3(this.ah),
      wh: r3(this.wh),
      protection: this.protection,
      ovp: this.ovp,
      ocp: this.ocp,
      cc_cv_since_ms: this.ccCvSince,
      limits: { ...this.limits, p_max: Math.min(this.limits.p_max, r.p) },
      budget: this.budget(),
      battery: { mode: false, v: null },
    };
  }

  status(admin: boolean): Status {
    const s = this.state();
    return {
      t_ms: this.tMs(),
      utc: this.utc(),
      uptime_s: Math.floor(this.tMs() / 1000),
      fw: { version: this.fwVersion, ui_hash: UI_HASH },
      wifi: { sta: { connected: true, ssid: this.staSsid, rssi: -58, ip: '192.168.1.50' }, ap: { ssid: 'RD6024-1A2B3C', ip: '192.168.4.1', clients: 0 } },
      psu: s.psu,
      out: s.out,
      owner: s.owner,
      stop_latched: s.stop_latched,
      local: s.local,
      admin,
      security: { default_pin: this.adminPin === ADMIN_PIN, default_ap_password: !this.apPasswordChanged },
      sd: null,
      heap: { internal_free: 182_344, psram_free: 7_912_448 },
    };
  }

  snapshot(): WsServerMsg {
    return { type: 'snapshot', state: this.state(), channels: CHANNELS, events: this.events.slice(-20) };
  }

  /** Messages for every WebSocket client since the last call: samples, state changes, events. */
  drain(): WsServerMsg[] {
    const out = this.pending;
    this.pending = [];
    const js = JSON.stringify(this.state());
    if (js !== this.lastStateJson) {
      this.lastStateJson = js;
      out.unshift({ type: 'state', state: this.state() });
    }
    return out;
  }

  // ------------------------------------------------------------------ simulation
  /** Advances the simulation to now; makes a samples message every 200 ms. */
  tick(): void {
    const t = this.now();
    if (this.rebootAt && t >= this.rebootAt) this.reboot();
    if (this.isDown()) return;
    if (this.ota.state === 'downloading' || this.ota.state === 'writing') {
      const p = Math.min(1, (t - this.ota.startedAt) / 4000);
      this.ota.progress = p;
      this.ota.state = p < 0.7 ? 'downloading' : 'writing';
      if (p >= 1) {
        this.ota.state = 'done';
        this.fwVersion = '0.2.0';
        this.rebootAt = t + 1500;
      }
    }
    const dt = Math.min(2, (t - this.lastTick) / 1000);
    this.lastTick = t;
    this.simulate(dt);
    const tm = this.tMs();
    const ch: Record<string, (number | null)[]> = {};
    for (const c of CHANNELS) ch[c.name] = [];
    let t0 = -1;
    if (this.lastSampleT === 0) this.lastSampleT = Math.max(0, tm - SAMPLE_MS);
    while (this.lastSampleT + SAMPLE_MS <= tm) {
      this.lastSampleT += SAMPLE_MS;
      if (t0 < 0) t0 = this.lastSampleT;
      const frame = this.frame();
      this.hT.push(this.lastSampleT);
      for (const c of CHANNELS) {
        ch[c.name].push(frame[c.name]);
        this.hV[c.name].push(frame[c.name]);
      }
    }
    if (this.hT.length > HISTORY_FRAMES) {
      const drop = this.hT.length - HISTORY_FRAMES;
      this.hT.splice(0, drop);
      for (const c of CHANNELS) this.hV[c.name].splice(0, drop);
    }
    if (t0 >= 0) this.pending.push({ type: 'samples', t0_ms: t0, dt_ms: SAMPLE_MS, ch });
  }

  private frame(): Record<string, number | null> {
    if (this.local) {
      // Local mode: no traffic to the supply, so nothing is measured (missing, never 0)
      return { 'out1.v': null, 'out1.i': null, 'out1.p': null, 'out1.v_set': null, 'out1.i_set': null, 'out1.on': null, 'in.v': null, 'temp.int': null, 'temp.ext': null };
    }
    return {
      'out1.v': r2(this.out.v),
      'out1.i': r3(this.out.i),
      'out1.p': r2(this.out.p),
      'out1.v_set': this.out.v_set,
      'out1.i_set': this.out.i_set,
      'out1.on': this.out.on ? 1 : 0,
      'in.v': r2(this.vIn),
      'temp.int': Math.round(this.tempInt * 10) / 10,
      'temp.ext': null,
    };
  }

  private simulate(dt: number): void {
    if (this.local) return;
    const R = this.loadOhms;
    let mode: 'CV' | 'CC' | 'OFF' = 'OFF';
    if (this.out.on) {
      const iCv = this.out.v_set / R;
      if (iCv <= this.out.i_set) {
        mode = 'CV';
        this.out.v = this.out.v_set + noise(this.seed) * 0.006;
        this.out.i = this.out.v / R;
      } else {
        mode = 'CC';
        this.out.i = this.out.i_set + noise(this.seed) * 0.004;
        this.out.v = this.out.i * R;
      }
      this.out.v = Math.max(0, this.out.v);
      this.out.i = Math.max(0, this.out.i);
      this.out.p = this.out.v * this.out.i;
      this.ah += (this.out.i * dt) / 3600;
      this.wh += (this.out.p * dt) / 3600;
      if (this.out.v > this.ovp) this.trip('OVP');
      else if (this.out.i > this.ocp) this.trip('OCP');
    } else {
      this.out.v = 0;
      this.out.i = 0;
      this.out.p = 0;
    }
    if (mode !== this.mode) {
      this.mode = mode;
      this.ccCvSince = mode === 'OFF' ? null : this.tMs();
      if (mode === 'CC') this.event('info', 'cc', `Constant current: the load takes the full ${num(this.out.i_set)} A, so the voltage is lower than set.`);
    }
    this.vIn = 48 - this.out.p * 0.004 + noise(this.seed) * 0.02;
    const target = 25 + this.out.p * 0.04;
    this.tempInt += (target - this.tempInt) * Math.min(1, dt / 60);
  }

  private trip(p: 'OVP' | 'OCP'): void {
    this.protection = p;
    this.out.on = false;
    this.event('alarm', 'protection', p === 'OVP' ? `Over-voltage protection: the output went above ${num(this.ovp)} V and the supply switched it off.` : `Over-current protection: the output went above ${num(this.ocp)} A and the supply switched it off.`);
  }

  // ------------------------------------------------------------------ guard
  /** The firmware's guard: a sentence when refused, else null. */
  private guard(v: number, i: number): { status: number; text: string } | null {
    if (!(v >= 0)) return { status: 422, text: 'The voltage must be a number of 0 V or more.' };
    if (!(i >= 0)) return { status: 422, text: 'The current must be a number of 0 A or more.' };
    const r = MODEL_RATINGS[this.model] ?? MODEL_RATINGS.RD6024;
    const vMax = Math.min(this.limits.v_max, r.v);
    const iMax = Math.min(this.limits.i_max, r.i);
    if (v > vMax + 1e-9) return { status: 422, text: `${num(v)} V is above the limit of ${num(vMax)} V.` };
    if (i > iMax + 1e-9) return { status: 422, text: `${num(i)} A is above the limit of ${num(iMax)} A.` };
    const pMax = Math.min(this.limits.p_max, r.p);
    if (v * i > pMax + 1e-9) return { status: 422, text: `${num(v)} V × ${num(i)} A = ${num(Math.round(v * i * 10) / 10)} W is above the power limit of ${num(pMax)} W.` };
    if (this.budgetW !== null && v * i > this.budgetW + 1e-9)
      return { status: 422, text: `${num(v)} V × ${num(i)} A = ${num(Math.round(v * i * 10) / 10)} W is more than the ${num(this.budgetW)} W the input can deliver. Lower the voltage or the current limit.` };
    return null;
  }

  private busy(): string | null {
    if (this.stopLatched) return 'STOP is latched. Release it first.';
    if (this.local) return 'Local mode is on: the front panel has the supply. Switch back to remote first.';
    if (this.owner === 'charger') return 'The charger controls the output. Stop the charge first.';
    if (this.owner === 'sequence') return 'A sequence controls the output. Stop it first.';
    if (this.owner === 'remote') return 'benchlink controls the output. Release it there first.';
    return null;
  }

  private setOutput(b: { v_set?: unknown; i_set?: unknown; on?: unknown }): MockResponse {
    const busy = this.busy();
    if (busy) return err(409, busy);
    if (b.v_set !== undefined && typeof b.v_set !== 'number') return err(422, 'The voltage must be a number.');
    if (b.i_set !== undefined && typeof b.i_set !== 'number') return err(422, 'The current must be a number.');
    if (b.on !== undefined && typeof b.on !== 'boolean') return err(422, '"on" must be true or false.');
    const v = (b.v_set as number | undefined) ?? this.out.v_set;
    const i = (b.i_set as number | undefined) ?? this.out.i_set;
    const g = this.guard(v, i);
    if (g) {
      this.event('warning', 'setpoint_refused', g.text);
      return err(g.status, g.text);
    }
    if (b.on === true && this.protection !== 'none') return err(409, `The supply’s ${this.protection} protection tripped. Reset the protection first.`);
    this.out.v_set = r2(v);
    this.out.i_set = r3(i);
    if (typeof b.on === 'boolean' && b.on !== this.out.on) {
      this.out.on = b.on;
      this.event('info', b.on ? 'output_on' : 'output_off', b.on ? 'Output switched on.' : 'Output switched off.');
    }
    this.simulate(0);
    return ok({ state: this.state() });
  }

  // ------------------------------------------------------------------ admin
  private adminOf(cookie: string | undefined): boolean {
    const m = /(?:^|;\s*)rd_admin=([^;]+)/.exec(cookie ?? '');
    return !!m && this.adminTokens.has(m[1]);
  }

  /** The STOP over the WebSocket (and POST /api/stop). */
  stop(source = 'web page'): void {
    // STOP from two paths at once (WebSocket and REST) is one STOP
    if (this.stopLatched && !this.out.on) return;
    this.out.on = false;
    this.owner = 'manual';
    this.stopLatched = true;
    this.simulate(0);
    this.event('alarm', 'stop', `STOP from the ${source}: the output is off and stays off until STOP is released.`);
  }

  // ------------------------------------------------------------------ history
  history(sinceMs: number, channels: string[], maxPoints: number): History {
    let a = 0;
    while (a < this.hT.length && this.hT[a] < sinceMs) a++;
    const n = this.hT.length - a;
    const chans = channels.filter((c) => this.hV[c]);
    const t0 = n ? this.hT[a] : Math.max(0, sinceMs);
    if (n <= maxPoints) {
      const ch: Record<string, (number | null)[]> = {};
      for (const c of chans) ch[c] = this.hV[c].slice(a);
      return { t0_ms: t0, dt_ms: SAMPLE_MS, ch, buckets: null };
    }
    const per = Math.ceil(n / maxPoints);
    const bch: Record<string, { min: (number | null)[]; max: (number | null)[]; mean: (number | null)[] }> = {};
    for (const c of chans) {
      const src = this.hV[c];
      const mn: (number | null)[] = [];
      const mx: (number | null)[] = [];
      const me: (number | null)[] = [];
      for (let k = a; k < this.hT.length; k += per) {
        let lo = Infinity;
        let hi = -Infinity;
        let sum = 0;
        let cnt = 0;
        for (let j = k; j < Math.min(k + per, this.hT.length); j++) {
          const v = src[j];
          if (v === null) continue;
          if (v < lo) lo = v;
          if (v > hi) hi = v;
          sum += v;
          cnt++;
        }
        mn.push(cnt ? lo : null);
        mx.push(cnt ? hi : null);
        me.push(cnt ? Math.round((sum / cnt) * 1000) / 1000 : null);
      }
      bch[c] = { min: mn, max: mx, mean: me };
    }
    return { t0_ms: t0, dt_ms: SAMPLE_MS, ch: null, buckets: { t0_ms: t0, dt_ms: SAMPLE_MS * per, ch: bch } };
  }

  // ------------------------------------------------------------------ HTTP
  handle(req: MockRequest): MockResponse {
    const res =
      req.host !== undefined && !hostAllowed(req.host)
        ? err(421, 'This controller answers only under its IP address or its .local name.')
        : req.method !== 'GET' && req.method !== 'HEAD' && !req.csrf && req.path !== '/api/stop'
          ? err(403, CSRF_SENTENCE)
          : this.route(req);
    res.headers = { 'Cache-Control': 'no-store', ...(res.headers ?? {}) };
    return res;
  }

  private route(req: MockRequest): MockResponse {
    const { method, path } = req;
    const admin = this.adminOf(req.cookie);
    const b = (req.body ?? {}) as Record<string, unknown>;
    const needAdmin = () => err(401, 'This needs the admin PIN.');
    const key = `${method} ${path}`;
    let m: RegExpExecArray | null;

    switch (key) {
      case 'GET /api/status':
        return ok(this.status(admin));
      case 'GET /api/history': {
        const since = Number(req.query.since_ms ?? 0);
        const chans = (req.query.channels ?? '').split(',').filter(Boolean);
        const max = Math.max(1, Number(req.query.max_points ?? 2000));
        return ok(this.history(Number.isFinite(since) ? since : 0, chans.length ? chans : CHANNELS.map((c) => c.name), max));
      }
      case 'POST /api/output':
        return this.setOutput(b);
      case 'POST /api/stop':
        this.stop();
        return ok();
      case 'POST /api/stop/release':
        if (this.stopLatched) {
          this.stopLatched = false;
          this.event('info', 'stop_released', 'STOP released. The output stays off until it is switched on.');
        }
        return ok();
      case 'POST /api/local': {
        if (typeof b.on !== 'boolean') return err(422, '"on" must be true or false.');
        if (b.on && this.owner !== 'manual') return err(409, 'Local mode is not possible while the charger or a sequence controls the output: it would run unsupervised. Stop it first.');
        if (b.on !== this.local) {
          this.local = b.on;
          this.event('info', b.on ? 'local_on' : 'local_off', b.on ? 'Local mode: the controller stopped talking to the supply. Its front panel unlocks within 3 s.' : 'Remote again: reading everything from the supply.');
        }
        return ok();
      }
      case 'POST /api/protection/reset':
        if (this.protection !== 'none') {
          this.protection = 'none';
          this.event('info', 'protection_reset', 'Protection reset. The output stays off.');
        }
        return ok();
      case 'GET /api/supply':
        return ok({
          info: { model: this.model, model_id: MODEL_IDS[this.model] ?? null, serial: '00012345', firmware: '1.36', interface: 'ttl' },
          settings: this.settings,
          presets: this.presets,
          calibration: { v_out_zero: 0.012, v_out_scale: 1.0003, i_out_zero: -0.004, i_out_scale: 0.9991, v_back_zero: 0.008, v_back_scale: 1.0002, i_back_zero: 0.002, i_back_scale: 0.9997 },
          modbus: { baud: 115200, rate_hz: 5, errors: { timeout: 3, crc: 0, exception: 0 }, latency_ms_median: 21 },
        });
      case 'PUT /api/supply/settings': {
        const allowed = ['backlight', 'buzzer', 'boot_power', 'take_ok', 'take_out', 'logo', 'language'];
        for (const k of Object.keys(b)) if (!allowed.includes(k)) return err(422, `The setting "${k}" is not known for this supply.`);
        if (b.backlight !== undefined && !(typeof b.backlight === 'number' && b.backlight >= 0 && b.backlight <= 5)) return err(422, 'The backlight goes from 0 to 5.');
        this.settings = { ...this.settings, ...(b as SupplySettings) };
        return ok();
      }
      case 'POST /api/supply/clock/sync': {
        const u = this.utc();
        if (!u) return err(409, 'The controller’s own clock is not set yet, so there is nothing to copy to the supply.');
        this.event('info', 'clock_sync', `The supply’s clock was set to ${u.replace('T', ' ').replace('Z', ' UTC')}.`);
        return ok();
      }
      case 'GET /api/limits':
        return ok(this.limitsInfo());
      case 'PUT /api/limits':
        return admin ? this.putLimits(b) : needAdmin();
      case 'POST /api/admin/unlock': {
        if (this.now() < this.lockedUntil) return err(429, `Too many wrong PINs. Try again in ${Math.ceil((this.lockedUntil - this.now()) / 1000)} s.`);
        if (b.pin !== this.adminPin) {
          if (++this.wrongPins >= 5) {
            this.wrongPins = 0;
            const s = Math.min(900, 30 * 2 ** this.lockRounds++);
            this.lockedUntil = this.now() + s * 1000;
            this.event('warning', 'pin_lockout', `Five wrong admin PINs: unlocking is blocked for ${s} s.`);
            return err(429, `Too many wrong PINs. Try again in ${s} s.`);
          }
          return err(401, 'Wrong PIN. Try again.');
        }
        this.wrongPins = 0;
        this.lockRounds = 0;
        const tok = `t${this.tokenSeq++}x${Math.floor(this.now() % 100000)}`;
        this.adminTokens.add(tok);
        return { status: 200, body: { admin: true, expires_s: 600, default_pin: this.adminPin === ADMIN_PIN }, headers: { 'Set-Cookie': `rd_admin=${tok}; HttpOnly; Path=/; SameSite=Strict; Max-Age=600` } };
      }
      case 'POST /api/admin/pin': {
        if (b.old !== this.adminPin) return err(401, 'The current PIN is wrong.');
        if (typeof b.new !== 'string' || !/^\d{4,12}$/.test(b.new)) return err(422, 'The new PIN must have 4 to 12 digits.');
        if (b.new === ADMIN_PIN) return err(422, 'Choose a PIN other than the factory PIN 1234.');
        this.adminPin = b.new;
        this.event('info', 'pin_changed', 'The admin PIN was changed.');
        return ok();
      }
      case 'PUT /api/wifi/settings': {
        if (!admin) return needAdmin();
        if (b.ap_password !== undefined) {
          if (typeof b.ap_password !== 'string' || b.ap_password.length < 8 || b.ap_password.length > 63) return err(422, 'The access point password must have 8 to 63 characters.');
          this.apPasswordChanged = true; // the mock keeps no password, only that it was changed
          this.event('info', 'ap_password', 'The access point password was changed. Devices connected to it must reconnect with the new one.');
        }
        if (b.mdns_shared !== undefined) {
          if (typeof b.mdns_shared !== 'boolean') return err(422, '"mdns_shared" must be true or false.');
          this.mdnsShared = b.mdns_shared;
        }
        return ok();
      }
      case 'POST /api/time': {
        const u = b.unix_ms;
        if (typeof u !== 'number' || !(u > 1.6e12)) return err(422, '"unix_ms" must be the time in milliseconds since 1970.');
        if (!this.clockSet) {
          this.clockOffset = u - this.now();
          this.clockSet = true;
          this.event('info', 'clock_set', 'The clock was set from the browser (no internet time yet).');
        }
        return ok();
      }
      case 'PUT /api/protection':
        return this.putProtection(b);
      case 'POST /api/_mock': {
        // test hooks of the mock only (not in the spec)
        if (typeof b.refuse_ota === 'boolean') this.refuseOta = b.refuse_ota;
        if (typeof b.ota_check_fails === 'boolean') this.otaCheckFails = b.ota_check_fails;
        return ok();
      }
      case 'POST /api/admin/lock': {
        const m2 = /(?:^|;\s*)rd_admin=([^;]+)/.exec(req.cookie ?? '');
        if (m2) this.adminTokens.delete(m2[1]);
        return { status: 200, body: { admin: false }, headers: { 'Set-Cookie': 'rd_admin=; HttpOnly; Path=/; SameSite=Strict; Max-Age=0' } };
      }
      case 'GET /api/wifi':
        return ok(this.wifi());
      case 'POST /api/wifi/scan':
        if (this.scanStarted && this.now() >= this.scanDoneAt) this.prevScan = this.scanList();
        this.scanStarted = true;
        this.scanDoneAt = this.now() + 1500;
        return ok({ scanning: true }, 202);
      case 'GET /api/wifi/scan':
        if (!this.scanStarted || this.now() < this.scanDoneAt) return ok({ scanning: this.scanStarted, results: this.prevScan }, 202);
        return ok(this.scanList());
      case 'POST /api/wifi/networks': {
        if (!admin) return needAdmin();
        const ssid = typeof b.ssid === 'string' ? b.ssid.trim() : '';
        if (!ssid || ssid.length > 32) return err(422, 'The network name must have 1 to 32 characters.');
        const pw = typeof b.password === 'string' ? b.password : '';
        if (!b.eap && pw && pw.length < 8) return err(422, 'A Wi-Fi password has at least 8 characters.');
        this.wifiSaved = this.wifiSaved.filter((n) => n.ssid !== ssid);
        if (this.wifiSaved.length >= 8) return err(409, 'There are already 8 saved networks. Forget one first.');
        this.wifiSaved.unshift({ ssid, enterprise: !!b.eap, last_ok_utc: null, wrong_password: false, password: pw });
        this.event('info', 'wifi_saved', `Wi-Fi network ${ssid} saved.`);
        return ok();
      }
      case 'GET /api/info':
        return ok({ name: 'rd6024-controller', version: this.fwVersion, build: '2026-12-18 10:00', idf: 'v5.2.1', chip: 'ESP32-S3', flash_mb: 16, psram_mb: 8, device_id: '1A2B3C', hostname: 'rd6024-1a2b3c', partition: this.bootCount % 2 ? 'ota_0' : 'ota_1', ui_hash: UI_HASH });
      case 'POST /api/ota/upload': {
        const pre = this.otaPrecheck(req.cookie);
        if (pre) return pre;
        if (!req.rawLength) return err(400, 'The file is empty.');
        this.rebootAt = this.now() + 1500;
        this.event('info', 'ota', 'Firmware received. The controller restarts in 1.5 s.');
        return ok();
      }
      case 'POST /api/ota/check':
        if (this.otaCheck.state !== 'checking') this.otaCheck = { state: 'checking', doneAt: this.now() + 1200 };
        return ok({ state: 'checking' }, 202);
      case 'GET /api/ota/check': {
        const c = this.otaCheck;
        if (c.state === 'checking' && this.now() >= c.doneAt) c.state = this.otaCheckFails ? 'error' : 'done';
        const base = { current: this.fwVersion, latest: null as string | null, newer: false, installable: false, size: null as number | null, url: null as string | null, error: null as string | null };
        if (c.state === 'done') return ok({ ...base, state: 'done', latest: '0.2.0', newer: this.fwVersion !== '0.2.0', installable: true, size: 1_482_752, url: 'https://github.com/angeeinstein/rd6024-controller/releases/tag/v0.2.0' });
        if (c.state === 'error') return ok({ ...base, state: 'error', error: 'GitHub could not be reached. Check that the controller’s Wi-Fi has internet access.' });
        return ok({ ...base, state: c.state });
      }
      case 'POST /api/ota/install':
        if (!admin) return needAdmin();
        if (this.ota.state === 'downloading' || this.ota.state === 'writing') return err(409, 'An update is already running.');
        this.ota = { state: 'downloading', progress: 0, startedAt: this.now() };
        return ok({ ok: true }, 202);
      case 'GET /api/ota/status':
        return ok({
          state: this.ota.state,
          progress: this.ota.state === 'idle' ? null : Math.round(this.ota.progress * 100) / 100,
          error: null,
          source: this.ota.state === 'idle' ? null : 'github',
          partition: this.bootCount % 2 ? 'ota_1' : 'ota_0',
          available: 3 * 1024 * 1024,
        });
      case 'GET /api/health':
        return ok({
          reset_reason: this.bootCount > 1 ? 'software restart' : 'power on',
          boot_count: this.bootCount,
          last_crash: null,
          heap: { internal_free: 182_344, internal_min: 151_020, psram_free: 7_912_448 },
          tasks: [
            { name: 'psu', stack_free: 2100, core: 1, prio: 10 },
            { name: 'httpd', stack_free: 3400, core: 0, prio: 5 },
            { name: 'wifi', stack_free: 1800, core: 0, prio: 23 },
            { name: 'logger', stack_free: 2600, core: 1, prio: 3 },
          ],
          boot_stages_ms: { nvs: 12, wifi: 310, psu: 420, web: 460 },
        });
      case 'POST /api/system/reboot':
        if (!admin) return needAdmin();
        this.rebootAt = this.now() + 1500;
        return ok();
      case 'GET /api/config':
        return ok({ version: 1, limits: this.limits, presets: this.presets.map((p) => ({ n: p.n, name: p.name })), wifi: this.wifiSaved.map((n) => ({ ssid: n.ssid, enterprise: n.enterprise })), budget: this.budgetW });
      case 'PUT /api/config':
        if (!admin) return needAdmin();
        if (!b || typeof b !== 'object' || (b as { version?: unknown }).version !== 1) return err(422, 'This is not a configuration backup of this controller.');
        this.event('info', 'config_restored', 'Configuration restored.');
        return ok();
      case 'GET /api/events': {
        const limit = Math.max(1, Math.min(200, Number(req.query.limit ?? 100)));
        return ok(this.events.slice(-limit).reverse());
      }
      case 'POST /api/sim': {
        if (!admin) return needAdmin();
        if (typeof b.enabled !== 'boolean') return err(422, '"enabled" must be true or false.');
        if (!b.enabled) return err(409, 'There is no real supply connected to this mock.');
        if (b.model !== undefined && !(typeof b.model === 'string' && MODEL_RATINGS[b.model])) return err(422, `Unknown model "${String(b.model)}".`);
        if (b.load_ohms !== undefined && !(typeof b.load_ohms === 'number' && b.load_ohms > 0)) return err(422, 'The load must be above 0 Ω.');
        if (typeof b.model === 'string') this.model = b.model;
        if (typeof b.load_ohms === 'number') this.loadOhms = b.load_ohms;
        this.event('info', 'sim', `Simulated supply ${this.model} with a ${num(this.loadOhms)} Ω load.`);
        return ok();
      }
      default:
        break;
    }
    if ((m = /^\/api\/supply\/presets\/(\d+)$/.exec(path)) && method === 'PUT') {
      const n = Number(m[1]);
      if (n < 1 || n > 9) return err(404, 'Presets are M1 to M9.');
      const nums = ['v', 'i', 'ovp', 'ocp'].map((k) => b[k]);
      if (nums.some((x) => typeof x !== 'number' || !(x >= 0))) return err(422, 'Voltage, current, OVP and OCP must be numbers of 0 or more.');
      const [v, i, ovp, ocp] = nums as number[];
      const g = this.guard(v, i);
      if (g && !g.text.includes('input can deliver')) return err(422, g.text);
      this.presets[n - 1] = { n, v, i, ovp, ocp, name: typeof b.name === 'string' && b.name ? b.name : null };
      return ok();
    }
    if ((m = /^\/api\/supply\/presets\/(\d+)\/recall$/.exec(path)) && method === 'POST') {
      const n = Number(m[1]);
      const p = this.presets[n - 1];
      if (!p) return err(404, 'Presets are M1 to M9.');
      const r = this.setOutput({ v_set: p.v ?? undefined, i_set: p.i ?? undefined });
      if (r.status !== 200) return r;
      this.ovp = p.ovp ?? this.ovp;
      this.ocp = p.ocp ?? this.ocp;
      this.event('info', 'preset_recalled', `Preset M${n} recalled: ${num(p.v ?? 0)} V, ${num(p.i ?? 0)} A.`);
      return ok({ state: this.state() });
    }
    if ((m = /^\/api\/wifi\/networks\/(.+)\/connect$/.exec(path)) && method === 'POST') {
      if (!admin) return needAdmin();
      const ssid = decodeURIComponent(m[1]);
      const n = this.wifiSaved.find((x) => x.ssid === ssid);
      if (!n) return err(404, `${ssid} is not saved.`);
      if (n.enterprise && n.ssid === 'eduroam') return err(409, `${ssid} is not in range.`);
      this.staSsid = ssid;
      n.last_ok_utc = this.utc();
      this.event('info', 'wifi_connected', `Connected to ${ssid}.`);
      return ok();
    }
    if ((m = /^\/api\/wifi\/networks\/(.+)$/.exec(path)) && method === 'DELETE') {
      if (!admin) return needAdmin();
      const ssid = decodeURIComponent(m[1]);
      if (!this.wifiSaved.some((n) => n.ssid === ssid)) return err(404, `${ssid} is not saved.`);
      this.wifiSaved = this.wifiSaved.filter((n) => n.ssid !== ssid);
      return ok();
    }
    if (path.startsWith('/api/')) return err(404, `Unknown request ${method} ${path}.`);
    return err(404, 'Not found.');
  }

  /** The checks of an upload that come before the body is read (spec: at once). */
  otaPrecheck(cookie: string | undefined): MockResponse | null {
    if (!this.adminOf(cookie)) return err(401, 'This needs the admin PIN.');
    if (this.out.on) return err(409, 'Switch the output off before updating: STOP over the network does not work while the firmware is uploading.');
    if (this.refuseOta || this.owner === 'charger' || this.owner === 'sequence') return err(409, 'A charge or sequence controls the output. Stop it before updating.');
    return null;
  }

  private putProtection(b: Record<string, unknown>): MockResponse {
    const r = MODEL_RATINGS[this.model] ?? MODEL_RATINGS.RD6024;
    const ovpMax = r.v + 2;
    const ocpMax = Math.round(r.i * 1.05 * 100) / 100;
    if (b.ovp !== undefined) {
      if (typeof b.ovp !== 'number' || !Number.isFinite(b.ovp)) return err(422, 'OVP must be a number.');
      if (b.ovp < this.out.v_set) return err(422, `OVP ${num(b.ovp)} V is below the voltage setpoint of ${num(this.out.v_set)} V: the supply would trip at once. Lower the setpoint first.`);
      if (b.ovp > ovpMax) return err(422, `OVP ${num(b.ovp)} V is above the highest the ${this.model} allows (${num(ovpMax)} V).`);
    }
    if (b.ocp !== undefined) {
      if (typeof b.ocp !== 'number' || !Number.isFinite(b.ocp)) return err(422, 'OCP must be a number.');
      if (b.ocp < this.out.i_set) return err(422, `OCP ${num(b.ocp)} A is below the current limit of ${num(this.out.i_set)} A. Lower the current limit first.`);
      if (b.ocp > ocpMax) return err(422, `OCP ${num(b.ocp)} A is above the highest the ${this.model} allows (${num(ocpMax)} A).`);
    }
    if (typeof b.ovp === 'number') this.ovp = r2(b.ovp);
    if (typeof b.ocp === 'number') this.ocp = r3(b.ocp);
    this.event('info', 'protection_changed', `Protection set: OVP ${num(this.ovp)} V, OCP ${num(this.ocp)} A.`);
    return ok({ state: this.state() });
  }

  private budget(): SupplyState['budget'] {
    return this.budgetW === null ? null : { source: 'manual', source_w: this.budgetW, available_w: this.budgetW, text: 'set by hand' };
  }

  private limitsInfo(): LimitsInfo {
    const r = MODEL_RATINGS[this.model] ?? MODEL_RATINGS.RD6024;
    return { ...this.limits, hardware: { v_max: r.v, i_max: r.i, p_max: r.p }, user: { ...this.userLimits }, budget: this.budget() };
  }

  private putLimits(b: Record<string, unknown>): MockResponse {
    const hw = this.limitsInfo().hardware;
    const user = { ...this.userLimits };
    for (const k of ['v_max', 'i_max', 'p_max'] as const) {
      if (b[k] === undefined) continue;
      const v = b[k];
      // null: no own limit, the hardware value applies
      if (v === null) {
        user[k] = null;
        continue;
      }
      if (typeof v !== 'number' || !(v > 0)) return err(422, `${k} must be a number above 0.`);
      if (v > hw[k]) return err(422, `${num(v)} is above what the supply can do (${num(hw[k])}).`);
      user[k] = v;
    }
    this.userLimits = user;
    const next = this.limits;
    let lowered = false;
    if (this.out.v_set > next.v_max) {
      this.out.v_set = next.v_max;
      lowered = true;
    }
    if (this.out.i_set > next.i_max) {
      this.out.i_set = next.i_max;
      lowered = true;
    }
    this.event('info', 'limits_changed', `Limits set to ${num(next.v_max)} V, ${num(next.i_max)} A, ${num(next.p_max)} W.${lowered ? ' Setpoints above them were lowered.' : ''}`);
    return ok(this.limitsInfo());
  }

  private wifi(): WifiInfo {
    return {
      saved: this.wifiSaved.map(({ ssid, enterprise, last_ok_utc, wrong_password }) => ({ ssid, enterprise, last_ok_utc, wrong_password, connected: ssid === this.staSsid })),
      sta: { connected: true, ssid: this.staSsid, rssi: -58, ip: '192.168.1.50' },
      ap: { ssid: 'RD6024-1A2B3C', ip: '192.168.4.1', clients: 0, default_password: !this.apPasswordChanged },
      reason: null,
      tx_power_reduced: false,
      time_synced: false,
      mdns: { shared: this.mdnsShared, hostname: 'rd6024-1a2b3c' },
    };
  }

  private scanList(): ScanResult[] {
    const saved = new Set(this.wifiSaved.map((n) => n.ssid));
    const l: Omit<ScanResult, 'saved'>[] = [
      { ssid: 'workshop', rssi: -58, channel: 6, secure: true, enterprise: false },
      { ssid: 'eduroam', rssi: -71, channel: 11, secure: true, enterprise: true },
      { ssid: 'Neighbour 5G', rssi: -83, channel: 36, secure: true, enterprise: false },
      { ssid: 'Guest', rssi: -66, channel: 1, secure: false, enterprise: false },
    ];
    return l.map((n) => ({ ...n, saved: saved.has(n.ssid) }));
  }
}
