/* A mock RD6024 controller implementing docs/spec/api.md, for UI development
   (`npm run dev:mock`) and the browser tests. A simulated supply with a resistive load (10 Ω):
   CV/CC, setpoint limits and the input power budget with the same kind of sentences as the
   firmware, STOP latch, Local mode, protection, events, a history ring, presets, Wi-Fi with a
   scan list, OTA upload/install with a "reboot", and the admin PIN 1234. Battery charging
   (charge.ts): the profiles, a battery library with its history, the pre-check and a charge
   that runs faster than real time (chargeSpeed), and a battery model as the simulated load.

   Pure TypeScript without Node or browser APIs, so the unit tests can drive it directly; the
   Vite plugin (plugin.ts) puts it behind HTTP and a WebSocket. */
import type {
  Battery,
  ChargeOptions,
  ChargeSession,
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
import { BatteryModel, fillProfile, MockCharger, precheck, sortProfiles, type Meas, type Rest } from './charge.ts';
import type { Program, Profile, RunCheck } from '../src/api/types';
import { CHARGE_RECORD, dur as recDur, longHistory, MockRecorder, REC_CHANNEL_TABLE, RUN_RECORD, STEPS_S, synthMinute, type Ctx, type MinuteBucket } from './recorder.ts';
import { CSV_DEFAULTS, csvProblem, type CsvOptions } from './rec.ts';
import { MockInterfaces } from './interfaces.ts';
import { zoneOffset } from '../src/lib/zone.ts';
import { MockBenchlink } from './benchlink.ts';
import { MockMqtt, MockNotify } from './mqtt.ts';
import {
  buildProgram,
  type Caps,
  MockAutoOff,
  MockPowerRun,
  MockProgramRun,
  type AutoMeas,
  confirmedMode,
  type MockRun,
  parseProgram,
  powerCheck,
  programCheck,
  programInfo,
  readPower,
  refusedCheck,
  RESULT_COLUMNS,
  CSV_HEADER,
  builderRequestError,
  powerRequestError,
  SAMPLE_S,
  revisionOf,
} from './automation.ts';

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

export const LIBRARY_DOWN = 'The battery library cannot be read: the controller’s storage is not available.';

export const CSRF_SENTENCE = "This request must come from the controller's own web page (header X-RD6024 missing).";

export interface MockResponse {
  status: number;
  body?: unknown;
  headers?: Record<string, string>;
  /** a body that is not JSON (the CSV), sent as it is with its own Content-Type header */
  text?: string;
  /** a binary body (a part file) */
  bin?: Uint8Array;
}

/** A request body (a program to save, or a run request) may be up to 48 KB, so that the API
    always accepts its own output, whitespace included. */
const BODY_MAX = 48 * 1024;
const BODY_TOO_LARGE = 'The request is larger than 48 KB.';
/** A saved program is at most 32 KB of JSON as stored, with every default filled in. */
function storedTooLarge(p: Program): string | null {
  const n = new TextEncoder().encode(JSON.stringify(p)).length;
  return n > 32 * 1024 ? `The program is ${(n / 1024).toFixed(1)} KB as stored, more than 32 KB. Make it shorter (fewer steps or shorter notes).` : null;
}

export const STORAGE_DOWN = 'The program cannot be saved: the controller’s storage is not available.';

/** The file name of the result CSV (docs/spec/api.md): the run's name and its start in UTC;
    without a clock run_<t_ms>.csv. */
export function resultsFileName(name: string, startedUtc: string | null, tMs = 0): string {
  if (!startedUtc) return `run_${Math.round(tMs)}.csv`;
  const d = new Date(startedUtc);
  const p = (x: number) => String(x).padStart(2, '0');
  // as the firmware's csv_filename(): letters, digits, "-" and "." kept, anything else one "_"
  // (none at the start), at most 40, no "_" or "." at the end
  let base = '';
  for (const ch of new TextEncoder().encode(name)) {
    if (base.length >= 40) break;
    const c = String.fromCharCode(ch);
    if (/[A-Za-z0-9.-]/.test(c)) base += c;
    else if (base && !base.endsWith('_')) base += '_';
  }
  base = base.replace(/[_.]+$/, '') || 'run';
  return `${base}_${d.getUTCFullYear()}-${p(d.getUTCMonth() + 1)}-${p(d.getUTCDate())}_${p(d.getUTCHours())}${p(d.getUTCMinutes())}${p(d.getUTCSeconds())}.csv`;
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
  /** the mode of the last simulation step (the charger reads it between steps) */
  private liveMode: 'CV' | 'CC' | 'OFF' = 'OFF';
  /** the owner's own limits (null: the hardware value applies) */
  userLimits: { v_max: number | null; i_max: number | null; p_max: number | null } = { v_max: null, i_max: null, p_max: null };
  /** the limits in force: per field the lower of the owner's and the hardware's */
  get limits(): { v_max: number; i_max: number; p_max: number } {
    const r = MODEL_RATINGS[this.model] ?? MODEL_RATINGS.RD6024;
    return { v_max: Math.min(this.userLimits.v_max ?? r.v, r.v), i_max: Math.min(this.userLimits.i_max ?? r.i, r.i), p_max: Math.min(this.userLimits.p_max ?? r.p, r.p) };
  }
  /** a source of 100 W set by hand, so refusals by the budget can be tried */
  inputSource: { source: 'none' | 'manual' | 'usb_pd'; source_w: number | null; usable_pct: number } = { source: 'manual', source_w: 100, usable_pct: 100 };
  /** what the USB-C chip of the mock agreed on */
  pdContract = { v: 20, i: 3.25 };
  get budgetW(): number | null {
    const w = this.sourceW();
    return w === null ? null : Math.floor((w * this.inputSource.usable_pct) / 10 + 1e-6) / 10;
  }
  private sourceW(): number | null {
    const c = this.inputSource;
    return c.source === 'none' ? null : c.source === 'manual' ? c.source_w : this.pdContract.v * this.pdContract.i;
  }
  /** the controller's clock is not set until NTP or the browser (POST /api/time) sets it */
  clockSet = false;
  /** the controller's time zone (PUT /api/supply/clock), and whether it sets the supply's clock */
  zone: { name: string; tz: string } | null = null;
  clockAuto = true;
  private clockSynced = false;
  private clockOffset = 0;
  adminPin = ADMIN_PIN;
  /** D17: the PIN can be switched off; then every request has admin rights. On by default here so
      the tests exercise it; the dev server starts like a new controller, with it off (plugin.ts). */
  pinRequired = true;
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
  /** the version GitHub offers for the current setting */
  private githubVersion(): string {
    return this.prereleases ? '0.2.1' : '0.2.0';
  }
  /** updates also take pre-releases (default off) */
  private prereleases = false;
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

  // battery charging
  profiles: Profile[] = [];
  batteries: Battery[] = [];
  private nextBatteryId = 1;
  sessions: Record<string, ChargeSession[]> = {};
  /** the simulated load is a battery (POST /api/sim with "load": "battery"), else the resistor */
  simBattery: BatteryModel | null = null;
  /** the running session, or the last one since boot */
  charger: MockCharger | null = null;
  /** battery time runs this much faster than real time (test hook: charge_speed) */
  chargeSpeed = 60;
  /** test hook: the supply link as reported ("lost": nothing is measured) */
  linkOverride: 'ok' | 'stale' | 'lost' = 'ok';
  /** test hook: the supply's battery mode (register 32) with a simulated battery */
  batteryMode = true;
  /** test hook: false as if the file system could not be mounted (battery endpoints: 503) */
  libraryOk = true;
  /** the last state message with the session shows it ended; the next ones have null */
  private showEnded = false;
  /** M0's OVP and OCP before the session, put back when it ends */
  private savedProtection: { ovp: number; ocp: number } | null = null;

  // automation
  /** the built-in examples (programs/*.json), "builtin:<file name>" */
  builtinPrograms: { id: string; program: Program }[] = [];
  savedPrograms: { id: string; program: Program; created_utc: string | null }[] = [];
  private nextProgramId = 1;
  /** test hook: false as if the file system could not be mounted (saving: 503) */
  programsFsOk = true;
  /** the running run, or the last one since boot */
  auto: MockRun | null = null;
  /** run time goes this much faster than real time (test hook: auto_speed) */
  autoSpeed = 1;
  /** real ms until the supply "confirms" the end of a run (test hook: auto_confirm_ms) */
  autoConfirmMs = 600;
  /** test hook: the end of a run is never confirmed (ending forever, until 30 s) */
  autoHoldEnd = false;
  private autoAcc = 0;
  private autoEndWaitMs = 0;
  private showEndedRun = false;
  /** recordings, markers and the space (recorder.ts) */
  recorder = new MockRecorder();
  /** test hook: false as if the file system could not be mounted (recordings: 503) */
  recFsOk = true;
  /** test hook: the controller has not scanned its recordings yet (stats and covers null) */
  recScanning = false;
  /** test hook: a download holds this recording (DELETE answers 409) */
  recDownloading: string | null = null;
  /** test hook: the next N /data requests answer 503 (another download is running) */
  recBusy = 0;
  /** the id of the next run (u32) */
  private nextRunId = (Math.random() * 2 ** 32) >>> 0;
  /** test hook: change this saved program when the next start arrives */
  editOnStart: { id: string; program: unknown } | null = null;
  /** the simulated load: the resistor (loadOhms), or a power LED (test hook: sim_load) */
  simLoad: 'resistor' | 'led' = 'resistor';
  /** test hook: a probe temperature without a battery (°C), or null */
  probeC: number | null = null;
  autoOff = new MockAutoOff();
  private autoOffWaitMs = 0;
  /** SCPI, Modbus TCP and the RTU bridge: the settings and fake clients (interfaces.ts) */
  ifc = new MockInterfaces();
  /** MQTT and notifications: the settings, a pretend connection, counts and tests (mqtt.ts) */
  mqtt = new MockMqtt();
  /** Benchlink: the settings and a pretend connection (benchlink.ts) */
  benchlink = new MockBenchlink();
  notify = new MockNotify();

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
  private ota = { state: 'idle' as 'idle' | 'downloading' | 'writing' | 'done' | 'error', progress: 0, startedAt: 0, error: undefined as string | undefined };
  fwVersion = '0.1.0';
  private rebootAt = 0;

  // history: one frame per sample
  private hT: number[] = [];
  private hV: Record<string, (number | null)[]> = {};
  private lastStateJson = '';

  constructor(opts: { now?: () => number; profiles?: unknown[]; chargeSpeed?: number; programs?: { id: string; program: unknown }[]; pinRequired?: boolean } = {}) {
    this.now = opts.now ?? (() => Date.now());
    if (opts.pinRequired !== undefined) this.pinRequired = opts.pinRequired;
    this.profiles = sortProfiles((opts.profiles ?? []).map(fillProfile));
    for (const b of opts.programs ?? []) {
      const parsed = parseProgram(b.program);
      if (parsed.program) this.builtinPrograms.push({ id: b.id, program: parsed.program });
      else console.warn(`mock: the example ${b.id} does not validate: ${parsed.problems.join(' ')}`);
    }
    if (opts.chargeSpeed) this.chargeSpeed = opts.chargeSpeed;
    if (this.profiles.some((p) => p.id === 'li-ion-nmc-4v20'))
      this.batteries.push({ id: `b${this.nextBatteryId++}`, name: 'Drone pack 1', profile_id: 'li-ion-nmc-4v20', cells: 4, capacity_ah: 5, max_charge_a: null, has_bms: true, temp_probe: false, notes: '', created_utc: null });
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
  /** The date and time on the supply: right once it was set, else as after a flat battery. */
  private supplyClock(): string | null {
    if (this.clockAuto && this.clockSet && this.zone) this.clockSynced = true;
    if (!this.clockSynced || !this.zone) return new Date(Date.UTC(2026, 0, 1) + this.tMs()).toISOString().slice(0, 19);
    const t = this.now() + this.clockOffset;
    return new Date(t + zoneOffset(this.zone.name, t)).toISOString().slice(0, 19);
  }
  private utc(): string | null {
    return this.clockSet ? new Date(this.now() + this.clockOffset).toISOString().replace(/\.\d+Z$/, 'Z') : null;
  }
  /** Rebooting: no HTTP answers and no WebSocket. */
  isDown(): boolean {
    return this.now() < this.downUntil;
  }
  private reboot(): void {
    const wallBefore = this.clockSet ? this.now() + this.clockOffset : null;
    this.downUntil = this.now() + REBOOT_MS;
    this.rebootAt = 0;
    this.bootCount++;
    // the output state is not touched by a restart (safe boot); RAM is
    this.bootAt = this.downUntil;
    this.lastSampleT = 0;
    this.hT = [];
    for (const c of CHANNELS) this.hV[c.name] = [];
    this.events = [];
    if (this.charger?.active) {
      this.charger.abort('resume_refused', 'The charge was not resumed: the controller restarted (the mock does not resume sessions).');
      this.endCharge();
    }
    const wasRun = this.auto?.active ? this.auto : null;
    const ao = this.autoOff;
    const aoArmed = ao.state === 'armed' || ao.state === 'watching' || ao.state === 'paused';
    this.adminTokens.clear();
    this.ifc.restarted();
    this.ota = { state: 'idle', progress: 0, startedAt: 0, error: undefined };
    this.lastStateJson = '';
    this.event('info', 'boot', `The controller started (start ${this.bootCount}).`);
    // a running recording goes on as a new part from the moment the controller is up
    this.recorder.restarted({ unix: wallBefore }, { t: 0, unix: this.clockSet ? this.downUntil + this.clockOffset : null, model: this.model, firmware: this.fwVersion });
    this.flushRecEvents();
    if (wasRun) {
      // a run is never resumed after a restart: the output is switched off
      const text = `A ${wasRun.kind === 'power' ? 'constant-power run' : 'program'} ("${wasRun.name}") was running when the controller restarted. Runs do not resume after a restart; the output is switched off.`;
      wasRun.outcome = 'aborted';
      wasRun.end = 'reboot';
      wasRun.text = text;
      wasRun.events = [];
      this.out.on = false;
      this.owner = 'manual';
      this.event('alarm', wasRun.kind === 'power' ? 'power_resume_refused' : 'program_resume_refused', text);
    }
    if (aoArmed) {
      // D15: re-armed only with the output still on at the same setpoints
      const same = ao.armedSetpoints && Math.abs(ao.armedSetpoints.v - this.out.v_set) < 0.005 && Math.abs(ao.armedSetpoints.i - this.out.i_set) < 0.005;
      if (this.out.on && same && this.owner === 'manual') {
        ao.rearmed = true;
        this.event('info', 'autooff_rearmed', 'Auto-off was armed again after the restart: the output is still on with the same setpoints. The time conditions keep their moments; Ah and Wh go on from the stored count.');
      } else {
        const why = !this.out.on ? 'the output is off' : 'the setpoints are not the same as before';
        ao.disarm();
        this.event('warning', 'autooff_not_rearmed', `Auto-off was not armed again after the restart: ${why}. Arm it again if you still need it.`);
      }
    }
    this.pending = [];
  }

  // ------------------------------------------------------------------ events
  private event(level: EventLevel, name: string, text: string): DevEvent {
    const e: DevEvent = { id: this.nextEventId++, t_ms: Math.max(0, this.tMs()), utc: this.utc(), level, name, text };
    this.events.push(e);
    if (this.events.length > 200) this.events.shift();
    this.pending.push({ type: 'event', event: e });
    // a notification for the events the owner wants (mqtt.ts)
    this.notify.onEvent(name, level, e.t_ms);
    // a recording keeps every event as a marker
    this.recorder.event(level, name, text, this.recCtx());
    return e;
  }

  /** The recorder's context: the time since boot, the wall clock. */
  recCtx(t = this.tMs()): Ctx {
    return { t, unix: this.clockSet ? this.now() + this.clockOffset - (this.tMs() - t) : null, model: this.model, firmware: this.fwVersion };
  }

  /** The instrument interfaces' events (clients connected, disconnected, refused). */
  private flushIfcEvents(): void {
    const evs = this.ifc.events;
    this.ifc.events = [];
    for (const e of evs) this.event(e.level, e.name, e.text);
  }

  /** MQTT's, Benchlink's and the notifications' events (connected, settings changed, commands refused). */
  private flushMqttEvents(): void {
    const evs = [...this.mqtt.events, ...this.benchlink.events, ...this.notify.events];
    this.mqtt.events = [];
    this.benchlink.events = [];
    this.notify.events = [];
    for (const e of evs) this.event(e.level, e.name, e.text);
  }

  /** The recorder's own events (started, stopped, full, low space). */
  private flushRecEvents(): void {
    const evs = this.recorder.events;
    this.recorder.events = [];
    for (const e of evs) this.event(e.level, e.name, e.text);
  }

  // ------------------------------------------------------------------ state
  private link(): 'ok' | 'local' | 'stale' | 'lost' {
    return this.local ? 'local' : this.linkOverride;
  }
  private budgetNow(): number | null {
    return this.budgetW;
  }
  /** The probe on the battery (the supply's external temperature), when the sim battery has one. */
  private probeTemp(): number | null {
    if (this.simBattery?.probe) return Math.round(this.simBattery.tempC * 10) / 10;
    return this.probeC;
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
      temp_ext: this.probeTemp(),
      ah: r3(this.ah),
      wh: r3(this.wh),
      protection: this.protection,
      ovp: this.ovp,
      ocp: this.ocp,
      cc_cv_since_ms: this.ccCvSince,
      limits: { ...this.limits, p_max: Math.min(this.limits.p_max, r.p) },
      budget: this.budget(),
      battery: this.simBattery && this.batteryMode ? { mode: true, v: r2(this.simBattery.emf()) } : { mode: false, v: null },
      charge: this.liveCharge(),
      run: this.liveRun(),
      auto_off: this.autoOff.toAutoOff(this.tMs()),
      recording: this.recorder.state(this.recCtx()),
      remote: { clients: this.ifc.count() },
      mqtt: { enabled: this.mqtt.enabled, connected: this.mqtt.connected() },
      benchlink: { enabled: this.benchlink.enabled, connected: this.benchlink.connected() },
    };
  }

  /** The running run for state.run, or null (the ended one shows in one state message). */
  private liveRun() {
    return this.auto && (this.auto.active || this.showEndedRun) ? this.auto.toRun() : null;
  }

  /** The running session for state.charge, or null. */
  private liveCharge() {
    return this.charger && (this.charger.active || this.showEnded) ? this.charger.toCharge(this.budgetNow()) : null;
  }

  status(admin: boolean): Status {
    const s = this.state();
    return {
      t_ms: this.tMs(),
      utc: this.utc(),
      zone: this.zone,
      uptime_s: Math.floor(this.tMs() / 1000),
      fw: { version: this.fwVersion, ui_hash: UI_HASH },
      wifi: { sta: { connected: true, ssid: this.staSsid, rssi: -58, ip: '192.168.1.50' }, ap: { ssid: 'RD6024-1A2B3C', ip: '192.168.4.1', clients: 0 } },
      psu: s.psu,
      out: s.out,
      owner: s.owner,
      stop_latched: s.stop_latched,
      local: s.local,
      admin,
      security: { pin_required: this.pinRequired, default_pin: this.pinRequired && this.adminPin === ADMIN_PIN, default_ap_password: !this.apPasswordChanged },
      sd: null,
      heap: { internal_free: 182_344, psram_free: 7_912_448 },
      charge: s.charge ?? null,
      run: s.run ?? null,
      auto_off: s.auto_off ?? null,
      recording: s.recording ?? null,
      remote: s.remote ?? null,
      mqtt: s.mqtt ?? null,
      benchlink: s.benchlink ?? null,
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
    // the ended session went out in this state message; from the next one on: null
    if (this.showEnded) this.showEnded = false;
    if (this.showEndedRun) this.showEndedRun = false;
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
        this.fwVersion = this.githubVersion();
        this.rebootAt = t + 1500;
      }
    }
    const dt = Math.min(2, (t - this.lastTick) / 1000);
    this.lastTick = t;
    this.simulate(dt);
    this.mqtt.tick(this.tMs());
    this.benchlink.tick(this.tMs());
    this.notify.tick(this.tMs());
    this.flushMqttEvents();
    const tm = this.tMs();
    const ch: Record<string, (number | null)[]> = {};
    for (const c of CHANNELS) ch[c.name] = [];
    let t0 = -1;
    if (this.lastSampleT === 0) this.lastSampleT = Math.max(0, tm - SAMPLE_MS);
    while (this.lastSampleT + SAMPLE_MS <= tm) {
      this.lastSampleT += SAMPLE_MS;
      if (t0 < 0) t0 = this.lastSampleT;
      const frame = this.frame();
      this.recorder.feed(frame, this.recCtx(this.lastSampleT));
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
    if (this.recorder.events.length) this.flushRecEvents();
  }

  private frame(): Record<string, number | null> {
    if (this.local || this.linkOverride === 'lost') {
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
      'temp.ext': this.probeTemp(),
    };
  }

  private simulate(dt: number): void {
    if (this.local) return;
    if (this.auto?.active) this.simulateAuto(dt);
    else this.simulateSupply(dt);
    this.autoOffTick(dt);
  }

  /** The load's current at a voltage, and the voltage at a current (the resistor, or a power
      LED: 0.35 A at 3.2 V, 110 mV per factor e, with 0.3 Ω in series). */
  private loadI(v: number): number {
    if (this.simLoad === 'led') return v <= 0 ? 0 : this.ledI(v);
    return v / this.loadOhms;
  }
  private loadV(i: number): number {
    if (this.simLoad === 'led') {
      if (i <= 0) return 0;
      // solve v = vd(i) + i R: the diode's voltage at the current, plus the series resistance
      return 3.2 + 0.11 * Math.log(i / 0.35) + 0.3 * i;
    }
    return i * this.loadOhms;
  }
  private ledI(v: number): number {
    // i = 0.35 exp((v - 0.3 i - 3.2) / 0.11), by a few Newton steps
    let i = Math.min(10, 0.35 * Math.exp((v - 3.2) / 0.11));
    for (let k = 0; k < 30; k++) {
      const f = i - 0.35 * Math.exp((v - 0.3 * i - 3.2) / 0.11);
      const df = 1 + ((0.35 * 0.3) / 0.11) * Math.exp((v - 0.3 * i - 3.2) / 0.11);
      i = Math.max(0, i - f / df);
    }
    return i;
  }

  private simulateSupply(dt: number): void {
    if (this.simBattery || this.charger?.active) {
      this.simulateBattery(dt);
      return;
    }
    let mode: 'CV' | 'CC' | 'OFF' = 'OFF';
    if (this.out.on) {
      const iCv = this.loadI(this.out.v_set);
      if (iCv <= this.out.i_set) {
        mode = 'CV';
        this.out.v = this.out.v_set + noise(this.seed) * 0.006;
        this.out.i = this.loadI(this.out.v);
      } else {
        mode = 'CC';
        this.out.i = this.out.i_set + noise(this.seed) * 0.004;
        this.out.v = this.loadV(this.out.i);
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
    this.afterPhysics(mode, dt);
  }

  private afterPhysics(mode: 'CV' | 'CC' | 'OFF', dt: number): void {
    if (mode !== this.mode) {
      this.mode = mode;
      this.ccCvSince = mode === 'OFF' ? null : this.tMs();
      if (mode === 'CC' && this.owner === 'manual') this.event('info', 'cc', `Constant current: the load takes the full ${num(this.out.i_set)} A, so the voltage is lower than set.`);
    }
    this.vIn = 48 - this.out.p * 0.004 + noise(this.seed) * 0.02;
    const target = 25 + this.out.p * 0.04;
    this.tempInt += (target - this.tempInt) * Math.min(1, dt / 60);
  }

  // ------------------------------------------------------------------ battery and charger
  /** What the charger reads: nothing while the link is lost (missing, never 0). */
  private measure(): Meas {
    if (this.linkOverride === 'lost') return { v: null, i: null, mode: null, on: null, temp: null };
    return { v: r2(this.out.v), i: r3(this.out.i), mode: this.out.on ? this.liveMode : 'OFF', on: this.out.on, temp: this.probeTemp() };
  }

  /** The supply on a battery (or, during a charge, on the resistor): battery time runs
      chargeSpeed× faster, in steps of at most 2 s, with the charger deciding before each. */
  private simulateBattery(dt: number): void {
    const total = dt * this.chargeSpeed;
    const steps = Math.max(1, Math.ceil(total / 2));
    const h = total / steps;
    let mode: 'CV' | 'CC' | 'OFF' = this.liveMode;
    for (let k = 0; k < steps; k++) {
      const ch = this.charger;
      if (ch?.active) {
        const sp = ch.step(h, this.measure());
        this.out.v_set = r2(sp.v_set);
        this.out.i_set = r3(sp.i_set);
        if (this.out.on !== sp.on) this.out.on = sp.on;
        this.flushChargeEvents();
        if (!ch.active) this.endCharge();
      }
      mode = this.physics(h);
      this.liveMode = mode;
      if (this.protection !== 'none') break;
    }
    this.afterPhysics(mode, dt);
  }

  /** One step of the supply and its load; returns CV, CC or OFF. */
  private physics(h: number): 'CV' | 'CC' | 'OFF' {
    const bat = this.simBattery;
    let mode: 'CV' | 'CC' | 'OFF' = 'OFF';
    if (this.out.on) {
      if (bat) {
        const emf = bat.emf();
        const R = bat.rPack;
        const iCv = (this.out.v_set - emf) / R;
        if (iCv <= this.out.i_set) {
          mode = 'CV';
          // a battery above the setpoint: no current flows back into the supply
          this.out.i = Math.max(0, iCv + noise(this.seed) * 0.002);
          this.out.v = iCv > 0 ? this.out.v_set + noise(this.seed) * 0.004 : emf;
        } else {
          mode = 'CC';
          this.out.i = this.out.i_set + noise(this.seed) * 0.002;
          this.out.v = emf + this.out.i * R;
        }
        bat.advance(this.out.i, h);
      } else {
        if (this.loadI(this.out.v_set) <= this.out.i_set) {
          mode = 'CV';
          this.out.v = this.out.v_set + noise(this.seed) * 0.004;
          this.out.i = this.loadI(this.out.v);
        } else {
          mode = 'CC';
          this.out.i = this.out.i_set + noise(this.seed) * 0.003;
          this.out.v = this.loadV(this.out.i);
        }
      }
      this.out.v = Math.max(0, this.out.v);
      this.out.i = Math.max(0, this.out.i);
      this.out.p = this.out.v * this.out.i;
      this.ah += (this.out.i * h) / 3600;
      this.wh += (this.out.p * h) / 3600;
      if (this.out.v > this.ovp) this.trip('OVP');
      else if (this.out.i > this.ocp) this.trip('OCP');
    } else {
      // output off: the battery's own voltage is still on the terminals
      this.out.v = bat ? bat.emf() + noise(this.seed) * 0.004 : 0;
      this.out.i = 0;
      this.out.p = 0;
      bat?.advance(0, h);
    }
    return mode;
  }

  private flushChargeEvents(): void {
    const ch = this.charger;
    if (!ch) return;
    for (const e of ch.events) this.event(e.level, e.name, e.text);
    ch.events = [];
  }

  /** A session ended: the output is off, the history gets its summary. */
  private endCharge(): void {
    const ch = this.charger;
    if (!ch) return;
    this.recorder.sessionEnded(this.recCtx());
    this.flushChargeEvents();
    this.out.on = false;
    if (this.owner === 'charger') this.owner = 'manual';
    ch.endedUtc = this.utc();
    this.showEnded = true;
    if (this.savedProtection) {
      this.ovp = this.savedProtection.ovp;
      this.ocp = this.savedProtection.ocp;
      this.savedProtection = null;
    }
    // an inline battery (library unavailable) has no history
    if (!ch.battery.id || !this.batteries.some((b) => b.id === ch.battery.id)) return;
    const list = this.sessions[ch.battery.id] ?? [];
    list.unshift(ch.summary());
    this.sessions[ch.battery.id] = list.slice(0, 50);
  }

  private trip(p: 'OVP' | 'OCP'): void {
    this.protection = p;
    this.out.on = false;
    this.event('alarm', 'protection', p === 'OVP' ? `Over-voltage protection: the output went above ${num(this.ovp)} V and the supply switched it off.` : `Over-current protection: the output went above ${num(this.ocp)} A and the supply switched it off.`);
    if (this.charger?.active) {
      this.charger.abort('protection', "The supply's protection tripped (OVP, OCP or over-temperature); the charge stopped.");
      this.endCharge();
    }
    if (this.auto?.outcome === 'running') this.auto.abort('protection', `The supply's own protection (OVP, OCP or temperature) switched the output off; ${this.auto.kind === 'power' ? 'constant power' : 'the program'} stopped.`, this.autoConfirmMs);
  }

  // ------------------------------------------------------------------ automation
  /** What the engines read: nothing while the link is lost (missing, never 0). */
  private autoMeas(): AutoMeas {
    const m = this.measure();
    const mode = m.mode === 'CC' || m.mode === 'CV' ? confirmedMode(m.mode, m.v, m.i, this.out.v_set, this.out.i_set) : m.mode;
    return { ...m, mode, tempInt: this.linkOverride === 'lost' ? null : Math.round(this.tempInt * 10) / 10 };
  }

  /** The supply's limits for a check: the limits in force and the power cap. */
  private caps(): Caps {
    const r = MODEL_RATINGS[this.model] ?? MODEL_RATINGS.RD6024;
    return { vMax: Math.min(this.limits.v_max, r.v), iMax: Math.min(this.limits.i_max, r.i), pAvailable: Math.min(this.budgetW ?? Infinity, this.limits.p_max, r.p) };
  }

  private flushAutoEvents(): void {
    if (this.auto) {
      for (const e of this.auto.events) this.event(e.level, e.name, e.text);
      this.auto.events = [];
    }
    for (const e of this.autoOff.events) this.event(e.level, e.name, e.text);
    this.autoOff.events = [];
  }

  /** A run owns the output: run time goes autoSpeed× faster, in ticks of 0.2 s, the engine
      deciding before each and the supply following its setpoints. Then the end waits for the
      supply's confirmation (autoConfirmMs of real time). */
  private simulateAuto(dt: number): void {
    const run = this.auto as MockRun;
    let mode: 'CV' | 'CC' | 'OFF' = this.liveMode;
    if (run.outcome === 'running') {
      this.autoAcc += dt * this.autoSpeed;
      const n = Math.floor(this.autoAcc / SAMPLE_S + 1e-9);
      this.autoAcc -= n * SAMPLE_S;
      for (let k = 0; k < n && run.outcome === 'running'; k++) {
        run.step(this.autoMeas(), this.autoConfirmMs);
        this.applyRun(run);
        mode = this.physics(SAMPLE_S);
        this.liveMode = mode;
        this.flushAutoEvents();
        if (this.protection !== 'none') break;
      }
    }
    if (run.outcome !== 'running') {
      this.applyRun(run);
      this.autoEndWaitMs += dt * 1000;
      if (!this.autoHoldEnd) run.confirmLeftMs -= dt * 1000;
      if (run.confirmLeftMs <= 0) this.endRun();
      else if (this.autoEndWaitMs >= 30_000 && run.outcome === 'ending') {
        // not confirmed in 30 s: STOP is latched, an alarm says so (the output is never left on unwatched)
        this.stopLatched = true;
        this.event('alarm', run.kind === 'power' ? 'power_off_unconfirmed' : 'program_off_unconfirmed', 'The supply did not confirm that the output is off within 30 s. STOP is latched; check the supply.');
        this.endRun();
      }
    }
    if (dt === 0 || run.outcome !== 'running') {
      mode = this.physics(0);
      this.liveMode = mode;
    }
    this.flushAutoEvents();
    this.afterPhysics(mode, dt);
  }

  private applyRun(run: MockRun): void {
    this.out.v_set = Math.round(run.sp.v * 100) / 100;
    this.out.i_set = Math.round(run.sp.i * 1000) / 1000;
    if (this.protection === 'none' || !run.sp.on) this.out.on = run.sp.on;
  }

  /** The end was confirmed: the output is manual again (on, after a "hold" end). */
  private endRun(): void {
    this.recorder.sessionEnded(this.recCtx());
    const run = this.auto;
    if (!run) return;
    run.confirm(this.utc());
    this.autoEndWaitMs = 0;
    if (this.owner === 'sequence') this.owner = 'manual';
    this.showEndedRun = true;
    this.flushAutoEvents();
  }

  /** STOP, "output off" and POST /api/run/stop: the run ends as stopped. */
  private stopRun(): void {
    const run = this.auto;
    if (!run?.active) return;
    if (run.outcome === 'running') run.abort('stop', 'Stopped by STOP or "output off"; the output is off.', this.autoConfirmMs);
    run.sp = { ...run.sp, on: false };
    this.out.on = false;
    this.flushAutoEvents();
  }

  /** The auto-off watcher, in real time, on the supply as it is. */
  private autoOffTick(dt: number): void {
    const ao = this.autoOff;
    if (ao.state === 'off_sent') {
      this.out.on = false;
      this.autoOffWaitMs -= dt * 1000;
      if (this.autoOffWaitMs <= 0) {
        ao.confirmed();
        this.flushAutoEvents();
      }
      return;
    }
    const wall = this.clockSet ? this.now() + this.clockOffset : null;
    const fire = ao.tick(dt, this.autoMeas(), this.owner === 'manual', wall, this.utc(), this.tMs());
    if (fire) {
      // the scheduler's STOP write, without the latch
      this.out.on = false;
      this.autoOffWaitMs = this.autoConfirmMs;
      this.simulateSupply(0);
    }
    this.flushAutoEvents();
  }

  // ------------------------------------------------------------------ recording
  /** The record choice of a charge or a run: false; null/undefined (the default: on for a charge,
      off for a run); or {channels, step_s, name}. */
  private recordChoice(raw: unknown, def: { channels: string[]; step_s: number }, defaultOn: boolean): { error: MockResponse } | { opts: { channels: string[]; step_s: number; name: string | null } | null } {
    if (raw === false) return { opts: null };
    if (raw === undefined || raw === null) return { opts: defaultOn ? { ...def, name: null } : null };
    if (typeof raw !== 'object') return { error: err(422, '"record" must be false or {"channels", "step_s", "name"}.') };
    const r = raw as Record<string, unknown>;
    for (const k of Object.keys(r)) if (!['channels', 'step_s', 'name'].includes(k)) return { error: err(422, `The recording does not know the setting "${k}".`) };
    const channels = (r.channels ?? def.channels) as unknown;
    if (!Array.isArray(channels) || !channels.length || channels.some((c) => typeof c !== 'string' || !REC_CHANNEL_TABLE[c])) return { error: err(422, 'Choose at least one channel.') };
    const step = r.step_s ?? def.step_s;
    if (typeof step !== 'number' || !STEPS_S.includes(step)) return { error: err(422, 'The time step must be 0 (every reading), 1, 2, 5, 10, 30 or 60 s.') };
    const name = typeof r.name === 'string' && r.name.trim() ? r.name.trim().slice(0, 48) : null;
    return { opts: { channels: channels as string[], step_s: step, name } };
  }

  /** The check's record_note: a recording already runs, or room for less than 10 min; else null. */
  private recordNote(opts: { channels: string[]; step_s: number }, what: string): string | null {
    const run = this.recorder.running;
    if (run) return `Recording "${run.name}" is already running; ${what}'s events are marked in it.`;
    const room = this.recorder.estimate(opts.channels.length, opts.step_s);
    if (room < 600) return `There is room for only ${recDur(room)} of recording; ${what} starts without one.`;
    return null;
  }

  /** The recording of a charge or a run that just started: its id, or the note why there is none. */
  private sessionRecording(opts: { channels: string[]; step_s: number; name: string | null } | null, source: 'charge' | 'run', sourceName: string, defName?: string): { recording: string | null; record_note?: string } {
    if (!opts) return { recording: null };
    const what = source === 'charge' ? 'the charge' : 'the run';
    const run = this.recorder.running;
    if (run) {
      this.recorder.event('info', `${source}_started`, `${source === 'charge' ? 'Charge' : 'Run'} "${sourceName}" started.`, this.recCtx());
      return { recording: null, record_note: `Recording "${run.name}" is already running; ${what}'s events are marked in it.` };
    }
    const room = this.recorder.estimate(opts.channels.length, opts.step_s);
    if (room < 600) return { recording: null, record_note: `There is room for only ${recDur(room)} of recording; ${what} starts without one.` };
    const r = this.recorder.start({ name: opts.name ?? defName ?? null, channels: opts.channels, step_s: opts.step_s, max_duration_s: null }, this.recCtx(), source, sourceName);
    this.flushRecEvents();
    return { recording: r.id };
  }

  private routeRecording(method: string, path: string, b: Record<string, unknown>, q: Record<string, string>): MockResponse | null {
    const rec = this.recorder;
    const ctx = this.recCtx();
    const key = `${method} ${path}`;
    if (path.startsWith('/api/recordings') && !this.recFsOk) return err(503, "Recording is not available: the controller's flash file system is not mounted.");
    if (key === 'GET /api/recordings') return ok({ recordings: rec.recs.map((r) => (this.recScanning ? rec.unscanned(r) : rec.toRecording(r))), running: rec.running?.id ?? null, space: rec.space() });
    if (key === 'POST /api/recordings/start') {
      const bad = rec.refuse(b);
      if (bad) return err(bad.status, bad.text);
      const r = rec.start({ name: (b.name as string | null) ?? null, channels: (b.channels as string[]) ?? undefined, step_s: (b.step_s as number) ?? undefined, max_duration_s: (b.max_duration_s as number | null) ?? null }, ctx);
      this.flushRecEvents();
      return ok({ recording: rec.toRecording(r) });
    }
    if (key === 'POST /api/recordings/stop') {
      const r = rec.stop('stopped', 'Stopped.', ctx);
      this.flushRecEvents();
      return ok({ recording: r ? rec.toRecording(r) : null });
    }
    if (key === 'GET /api/history/long') {
      if (!this.clockSet) return err(409, 'The clock is not set.');
      const now = this.now() + this.clockOffset;
      const f = q.from_utc ? Date.parse(q.from_utc) : null;
      const t = q.to_utc ? Date.parse(q.to_utc) : null;
      if ((f !== null && !Number.isFinite(f)) || (t !== null && !Number.isFinite(t))) return err(422, 'from_utc and to_utc must be times (ISO 8601).');
      const max = Math.max(10, Math.min(5000, Number(q.max_points ?? 2000) || 2000));
      return ok(longHistory(now, f, t, Math.min(5000, max), this.minuteSource(now)));
    }
    const m = /^\/api\/recordings\/([^/]+)(\/.*)?$/.exec(path);
    if (!m) return null;
    const r = rec.find(decodeURIComponent(m[1]));
    if (!r) return err(404, 'There is no recording with this id.');
    const sub = m[2] ?? '';
    if (sub === '' && method === 'GET') return ok({ recording: rec.toRecording(r) });
    if (sub === '' && method === 'PATCH') {
      const name = typeof b.name === 'string' ? b.name.trim() : '';
      if (!name || [...name].length > 48) return err(422, 'The name must be 1 to 48 characters.');
      r.name = name;
      return ok({ recording: rec.toRecording(r) });
    }
    if (sub === '' && method === 'DELETE') {
      if (rec.running === r) return err(409, 'Stop the recording first.');
      if (this.recDownloading === r.id) return err(409, 'The recording is being downloaded. Try again when that is done.');
      rec.recs = rec.recs.filter((x) => x !== r);
      return ok();
    }
    if (sub === '/data' && method === 'GET') {
      const num = (x: string | undefined) => (x === undefined || x === '' ? null : Number(x));
      const ch = q.channels ? q.channels.split(',').filter(Boolean) : null;
      const missing = ch?.find((c) => !r.channels.includes(c));
      if (missing) return err(422, `The recording has no channel "${missing.slice(0, 20)}".`);
      const twice = ch?.find((c, k) => ch.indexOf(c) !== k);
      if (twice) return err(422, `The channel ${twice} is named twice.`);
      if (this.recBusy > 0) {
        this.recBusy--;
        return err(503, 'Another download is running. Try again in a moment.');
      }
      return ok(rec.data(r, num(q.from_s), num(q.to_s), Math.min(5000, Math.max(10, Number(q.max_points ?? 2000) || 2000)), ch));
    }
    if (sub === '/markers' && method === 'GET') return ok({ markers: rec.markers(r) });
    if (sub === '/markers' && method === 'POST') {
      const bad = rec.note(r, b.text, b.t_s, ctx);
      return bad ? err(bad.status, bad.text) : ok();
    }
    if (sub === '/csv' && method === 'GET') {
      const pick = <T extends string>(k: string, list: readonly T[], def: T): T | null => (q[k] === undefined ? def : list.includes(q[k] as T) ? (q[k] as T) : null);
      const bool = (k: string, def: boolean) => (q[k] === undefined ? def : q[k] === 'true' ? true : q[k] === 'false' ? false : null);
      const o = {
        delimiter: pick('delimiter', ['comma', 'semicolon', 'tab'] as const, 'comma'),
        decimal: pick('decimal', ['point', 'comma'] as const, 'point'),
        time: pick('time', ['utc', 'local', 'seconds'] as const, r.parts[0]?.header.start_unix_ms ? 'utc' : 'seconds'),
        tz_offset_min: q.tz_offset_min === undefined ? 0 : Number(q.tz_offset_min),
        values: pick('values', ['mean', 'all'] as const, 'mean'),
        markers: bool('markers', true),
        bom: bool('bom', true),
      };
      if (Object.values(o).some((v) => v === null) || !Number.isInteger(o.tz_offset_min)) return err(422, 'A choice is not in the list.');
      const opts = { ...CSV_DEFAULTS, ...o } as CsvOptions;
      const problem = csvProblem(opts);
      if (problem) return err(422, problem);
      const num = (x: string | undefined) => (x === undefined || x === '' ? null : Number(x));
      const c = rec.csv(r, opts, num(q.from_s), num(q.to_s));
      return { status: 200, text: c.text, headers: { 'Content-Type': 'text/csv; charset=utf-8', 'Content-Disposition': `attachment; filename="${c.name}"` } };
    }
    const pm = /^\/parts\/(\d+)\.rec$/.exec(sub);
    if (pm && method === 'GET') {
      const bytes = rec.partFile(r, Number(pm[1]));
      if (!bytes) return err(404, `The recording has no part ${pm[1]}.`);
      return { status: 200, bin: bytes, headers: { 'Content-Type': 'application/octet-stream', 'Content-Disposition': `attachment; filename="p${pm[1]}.rec"` } };
    }
    return null;
  }

  /** The long history's minutes: the mock's own readings (the RAM history) where it has them,
      plausible generated ones before its start. */
  private minuteSource(nowWall: number): (m: number) => MinuteBucket | null {
    const bootWall = nowWall - this.tMs();
    const bootMin = Math.floor(bootWall / 60000);
    const nowMin = Math.floor(nowWall / 60000);
    const acc = new Map<number, { n: number; v: number[]; i: number[]; p: number[]; on: number; t: number[]; e: number[] }>();
    this.hT.forEach((t, k) => {
      const v = this.hV['out1.v'][k];
      const i = this.hV['out1.i'][k];
      if (v === null || i === null) return;
      const m = Math.floor((bootWall + t) / 60000);
      let a = acc.get(m);
      if (!a) acc.set(m, (a = { n: 0, v: [], i: [], p: [], on: 0, t: [], e: [] }));
      a.n++;
      a.v.push(v);
      a.i.push(i);
      a.p.push(this.hV['out1.p'][k] ?? v * i);
      a.on += this.hV['out1.on'][k] ? 1 : 0;
      const ti = this.hV['temp.int'][k];
      const te = this.hV['temp.ext'][k];
      if (ti !== null) a.t.push(ti);
      if (te !== null) a.e.push(te);
    });
    const mean = (x: number[]) => x.reduce((s, y) => s + y, 0) / x.length;
    return (m) => {
      const a = acc.get(m);
      if (a) return { count: a.n, v: [Math.min(...a.v), Math.max(...a.v), mean(a.v)], i: [Math.min(...a.i), Math.max(...a.i), mean(a.i)], p: [mean(a.p), Math.max(...a.p)], on: a.on / a.n, tint: a.t.length ? mean(a.t) : 25, text: a.e.length ? mean(a.e) : null };
      if (m >= bootMin) return null; // the controller ran, but no reading is left of that minute
      return synthMinute(m, nowMin);
    };
  }

  /** Why no run can start now (409), or null. */
  private runBusy(): string | null {
    const a = this.auto;
    if (a?.outcome === 'ending') return 'The last run is still ending (waiting for the supply to confirm its output is off).';
    if (a?.outcome === 'finishing') return 'The last run is still ending (waiting for its last setpoints to be read back).';
    if (a?.active) return 'A program or constant power is running. Stop it first.';
    if (this.local) return 'Local mode is on: the front panel is in use. Switch to Remote first.';
    if (this.linkOverride !== 'ok') return 'The supply is not answering right now; try again when the link is back.';
    if (this.stopLatched) return 'STOP is latched. Release it first.';
    if (this.charger?.active || this.owner === 'charger') return 'A charge owns the output. Stop the charge first.';
    if (this.owner === 'remote') return 'benchlink controls the output. Release it there first.';
    if (this.out.on) return 'The output is on. Switch it off first: a program or constant power starts from the output off.';
    return null;
  }

  private findProgram(id: string): { id: string; program: Program; builtin: boolean; created_utc: string | null } | null {
    const b = this.builtinPrograms.find((x) => x.id === id);
    if (b) return { ...b, builtin: true, created_utc: null };
    const s = this.programsFsOk ? this.savedPrograms.find((x) => x.id === id) : undefined;
    return s ? { ...s, builtin: false } : null;
  }

  /** The check of a run request; `error` for a request that cannot be read or names nothing. */
  private autoCheck(b: Record<string, unknown>): { error: MockResponse } | { check: RunCheck; start: () => MockRun | null } {
    const keys = ['program', 'program_id', 'builder', 'power'].filter((k) => b[k] !== undefined && b[k] !== null);
    // "revision" goes only with "program_id"
    const extra = Object.keys(b).filter((k) => !(keys[0] === 'program_id' && k === 'revision') && k !== 'record');
    if (keys.length !== 1 || extra.length !== 1) return { error: err(422, 'Give exactly one of "program", "program_id", "builder" and "power".') };
    if (keys[0] === 'builder') {
      const e = builderRequestError(b.builder);
      if (e) return { error: err(422, e) };
    }
    if (keys[0] === 'power') {
      const e = powerRequestError(b.power);
      if (e) return { error: err(422, e) };
    }
    if (keys[0] === 'program_id' && (typeof b.program_id !== 'string' || !this.findProgram(b.program_id))) return { error: err(422, `There is no program "${String(b.program_id)}".`) };
    const busy = this.runBusy();
    if (busy) return { error: { status: 409, body: { error: busy, check: this.busyCheck(b, keys[0], busy) } } };
    const caps = this.caps();
    const probe = this.probeTemp() !== null;
    if (keys[0] === 'power') {
      const r = readPower(b.power, caps);
      if ('error' in r) return { check: refusedCheck([r.error]), start: () => null };
      const check = powerCheck(r.cfg, probe);
      return { check, start: () => new MockPowerRun(r.cfg, this.utc()) };
    }
    let raw: unknown;
    let id: string | null = null;
    if (keys[0] === 'program_id') {
      if (typeof b.program_id !== 'string') return { error: err(422, '"program_id" must be text.') };
      const f = this.findProgram(b.program_id);
      if (!f) return { error: err(422, `There is no program "${b.program_id}".`) };
      raw = f.program;
      id = f.id;
    } else if (keys[0] === 'builder') {
      const r = buildProgram((b.builder ?? {}) as Record<string, unknown>);
      if ('error' in r) return { check: refusedCheck([r.error]), start: () => null };
      raw = r.program;
    } else raw = b.program;
    const parsed = parseProgram(raw);
    if (!parsed.program) return { check: refusedCheck(parsed.problems), start: () => null };
    const check = programCheck(parsed, caps, probe);
    return {
      check,
      start: () => {
        const run = new MockProgramRun(parsed.program as Program, parsed.flat, this.utc());
        run.programId = id;
        return run;
      },
    };
  }

  /** The check a 409 carries: why nothing can start now, and the program's own problems when the
      request names a program (so that an editor can show them while the output is on). */
  private busyCheck(b: Record<string, unknown>, kind: string, busy: string): RunCheck {
    const none: RunCheck = { ok: false, message: busy, problems: [], program: null, max_duration_s: null, rows_max: 0, envelope: null };
    if (kind === 'power') {
      const r = readPower(b.power, this.caps());
      return 'error' in r ? { ...none, problems: [r.error] } : { ...none, max_duration_s: r.cfg.duration_s || null, envelope: { v_max: r.cfg.v_max, i_max: r.cfg.i_max, p_max: Math.round(r.cfg.v_max * r.cfg.i_max * 100) / 100 } };
    }
    let raw: unknown = b.program;
    if (kind === 'program_id') raw = this.findProgram(b.program_id as string)?.program;
    if (kind === 'builder') {
      const r = buildProgram((b.builder ?? {}) as Record<string, unknown>);
      if ('error' in r) return { ...none, problems: [r.error] };
      raw = r.program;
    }
    const parsed = parseProgram(raw);
    if (!parsed.program) return { ...none, problems: parsed.problems };
    const c = programCheck(parsed, this.caps(), true);
    return { ...c, ok: false, message: busy, problems: c.ok ? [] : c.problems };
  }

  private resultsBody(): { columns: string[]; rows: (number | boolean)[][]; run: { id: number; name: string; started_utc: string | null } } | null {
    const a = this.auto;
    if (!a) return null;
    const rd = (v: number, d: number) => Number(v.toFixed(d));
    return {
      columns: RESULT_COLUMNS,
      // the step counts from 1, as in the messages
      rows: a.rows.map((r) => [rd(r.t_s, 3), r.step + 1, rd(r.v_set, 3), rd(r.i_set, 4), rd(r.v, 4), rd(r.i, 4), rd(r.p, 4), r.n, r.cc, r.at_stop]),
      run: { id: a.id, name: a.name, started_utc: a.startedUtc },
    };
  }

  private routeAutomation(method: string, path: string, b: Record<string, unknown>): MockResponse | null {
    const key = `${method} ${path}`;
    switch (key) {
      case 'GET /api/programs': {
        const list = [
          ...this.builtinPrograms.map((x) => programInfo(x.id, x.program, true, null)),
          ...(this.programsFsOk ? this.savedPrograms.map((x) => programInfo(x.id, x.program, false, x.created_utc)) : []),
        ];
        return ok({ programs: list });
      }
      case 'POST /api/programs': {
        if (!this.programsFsOk) return err(503, STORAGE_DOWN);
        if (JSON.stringify(b).length > BODY_MAX) return err(413, BODY_TOO_LARGE);
        const parsed = parseProgram(b);
        if (!parsed.program) return { status: 422, body: { error: refusedCheck(parsed.problems).message, problems: parsed.problems } };
        if (storedTooLarge(parsed.program)) return err(413, storedTooLarge(parsed.program) as string);
        if (this.savedPrograms.length >= 32) return err(409, 'There are already 32 saved programs. Delete one first.');
        const id = `p${this.nextProgramId++}`;
        this.savedPrograms.push({ id, program: parsed.program, created_utc: this.utc() });
        return ok({ info: programInfo(id, parsed.program, false, this.utc()) });
      }
      case 'GET /api/run':
        return ok({ run: this.auto ? this.auto.toRun() : null });
      case 'POST /api/run/check':
      case 'POST /api/run/start': {
        if (JSON.stringify(b).length > BODY_MAX) return err(413, BODY_TOO_LARGE);
        // test hook: the program is changed just before this start (behind the page's back)
        if (key === 'POST /api/run/start' && this.editOnStart) {
          const e = this.editOnStart;
          this.editOnStart = null;
          const ix = this.savedPrograms.findIndex((x) => x.id === e.id);
          const parsed = parseProgram(e.program);
          if (ix >= 0 && parsed.program) this.savedPrograms[ix] = { ...this.savedPrograms[ix], program: parsed.program };
        }
        const c = this.autoCheck(b);
        if ('error' in c) return c.error;
        c.check.revision = typeof b.program_id === 'string' ? revisionOf(this.findProgram(b.program_id)!.program) : null;
        const rec = this.recordChoice(b.record, RUN_RECORD, false);
        if ('error' in rec) return rec.error;
        if (rec.opts) {
          c.check.record_estimate_s = Math.round(this.recorder.estimate(rec.opts.channels.length, rec.opts.step_s));
          c.check.record_note = this.recordNote(rec.opts, 'the run');
        }
        if (key === 'POST /api/run/check') return ok({ check: c.check });
        if (typeof b.revision === 'string' && b.revision !== c.check.revision) return { status: 409, body: { error: 'The program was changed since the check: check it again.', check: c.check } };
        if (!c.check.ok) return { status: 422, body: { error: c.check.message, check: c.check } };
        const run = c.start();
        if (run) {
          // a u32, different for every start: a counter from a random start, as the firmware
          run.id = this.nextRunId;
          this.nextRunId = (this.nextRunId + 1) >>> 0;
        }
        if (!run) return { status: 422, body: { error: c.check.message, check: c.check } };
        this.auto = run;
        this.autoAcc = 0;
        this.autoEndWaitMs = 0;
        this.showEndedRun = false;
        this.owner = 'sequence';
        this.flushAutoEvents();
        this.simulate(0);
        const started = this.sessionRecording(rec.opts, 'run', run.name);
        return ok({ run: run.toRun(), ...started });
      }
      case 'POST /api/run/stop': {
        if (this.auto?.active) {
          this.stopRun();
          this.simulate(0);
        }
        return ok({ run: this.auto ? this.auto.toRun() : null });
      }
      case 'GET /api/run/program': {
        // the program the run executes, as it runs (not the library's copy)
        const a = this.auto;
        if (!a) return err(404, 'No program has run since the controller started.');
        if (a.kind !== 'program') return err(404, 'Constant power runs no program.');
        return ok({ run_id: a.id, program: a.program });
      }
      case 'GET /api/run/results': {
        const r = this.resultsBody();
        return r ? ok(r) : err(404, 'No program has run since the controller started.');
      }
      case 'GET /api/run/results.csv': {
        const r = this.resultsBody();
        if (!r || !this.auto) return err(404, 'No program has run since the controller started.');
        const lines = [CSV_HEADER, ...r.rows.map((x) => x.map((v) => String(v)).join(','))];
        const name = resultsFileName(this.auto.name, this.auto.startedUtc, this.tMs());
        return { status: 200, text: lines.join('\r\n') + '\r\n', headers: { 'Content-Type': 'text/csv; charset=utf-8', 'Content-Disposition': `attachment; filename="${name}"` } };
      }
      case 'GET /api/auto_off':
        return ok({ auto_off: this.autoOff.toAutoOff(this.tMs()) });
      case 'PUT /api/auto_off': {
        if (this.autoOff.state === 'off_sent') return err(409, 'The output is still being switched off by the last auto-off; try again once it reads off.');
        const wall = this.clockSet ? this.now() + this.clockOffset : null;
        const r = MockAutoOff.read(b, this.caps(), wall);
        if ('error' in r) return err(422, r.error);
        this.autoOff.arm(r.cfg, { v: this.out.v_set, i: this.out.i_set });
        this.simulate(0);
        return ok({ auto_off: this.autoOff.toAutoOff(this.tMs()) });
      }
      case 'DELETE /api/auto_off':
        this.autoOff.disarm();
        return ok({ auto_off: this.autoOff.toAutoOff(this.tMs()) });
      default:
        break;
    }
    const m = /^\/api\/programs\/([^/]+)$/.exec(path);
    if (!m) return null;
    const id = decodeURIComponent(m[1]);
    const f = this.findProgram(id);
    if (method === 'GET') return f ? ok({ program: f.program, info: programInfo(f.id, f.program, f.builtin, f.created_utc) }) : err(404, `There is no program "${id}".`);
    if (method !== 'PUT' && method !== 'DELETE') return null;
    if (!this.programsFsOk) return err(503, STORAGE_DOWN);
    if (!f) return err(404, `There is no program "${id}".`);
    if (f.builtin) return err(409, 'A built-in example cannot be changed or deleted; copy it to edit it.');
    if (this.auto?.active && this.auto.programId === id) return err(409, 'This program is running; stop it first.');
    const ix = this.savedPrograms.findIndex((x) => x.id === id);
    if (method === 'DELETE') {
      this.savedPrograms.splice(ix, 1);
      return ok();
    }
    if (JSON.stringify(b).length > BODY_MAX) return err(413, BODY_TOO_LARGE);
    const parsed = parseProgram(b);
    if (!parsed.program) return { status: 422, body: { error: refusedCheck(parsed.problems).message, problems: parsed.problems } };
    if (storedTooLarge(parsed.program)) return err(413, storedTooLarge(parsed.program) as string);
    this.savedPrograms[ix] = { ...this.savedPrograms[ix], program: parsed.program };
    return ok({ info: programInfo(id, parsed.program, false, this.savedPrograms[ix].created_utc) });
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
    if (this.owner === 'sequence') return 'A program or constant power controls the output. Stop it first.';
    if (this.owner === 'remote') return 'benchlink controls the output. Release it there first.';
    return null;
  }

  private setOutput(b: { v_set?: unknown; i_set?: unknown; on?: unknown }): MockResponse {
    // switching the output off always passes (spec), also while the charger owns it: the
    // charger then stops with "output_off"
    const offOnly = b.on === false && b.v_set === undefined && b.i_set === undefined;
    if (offOnly && !this.local && this.owner === 'charger') {
      // switching off always passes; it ends the charge (abort_reason "stop")
      this.charger?.abort('stop', 'The output was switched off from the web interface; the charge is stopped.');
      this.endCharge();
      this.out.on = false;
      this.simulate(0);
      return ok({ state: this.state() });
    }
    if (offOnly && !this.local && this.owner === 'sequence') {
      // "output off" always passes; it ends the run as stopped
      this.stopRun();
      this.simulate(0);
      return ok({ state: this.state() });
    }
    const busy = this.busy();
    if (busy && !(offOnly && !this.local)) return err(409, busy);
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

  /** GET /api/notify: the MQTT event topic carries every event while MQTT is on. */
  private notifyView(admin: boolean) {
    return this.notify.view({ enabled: this.mqtt.enabled, connected: this.mqtt.connected(), topic: `${this.mqtt.rootInUse()}/event` }, admin);
  }

  // ------------------------------------------------------------------ admin
  private adminOf(cookie: string | undefined): boolean {
    if (!this.pinRequired) return true;
    const m = /(?:^|;\s*)rd_admin=([^;]+)/.exec(cookie ?? '');
    return !!m && this.adminTokens.has(m[1]);
  }

  /** The STOP over the WebSocket (and POST /api/stop). */
  stop(source = 'web page'): void {
    // STOP from two paths at once (WebSocket and REST) is one STOP
    if (this.stopLatched && !this.out.on) return;
    this.out.on = false;
    if (this.charger?.active) {
      this.charger.abort('stop', 'Stopped by STOP; the output is off.');
      this.endCharge();
    }
    if (this.auto?.active) {
      this.stopRun();
      // STOP takes the output at once: the end is complete when the off is read back
      this.auto.confirm(this.utc());
      this.flushAutoEvents();
      this.showEndedRun = true;
    }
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
          modbus: { baud: 115200, rate_hz: 8.4, errors: { timeout: 3, crc: 0, exception: 0 }, latency_ms_median: 105 },
          clock: { shown: this.supplyClock(), auto: this.clockAuto, zone: this.zone?.name ?? null, tz: this.zone?.tz ?? null },
        });
      case 'PUT /api/supply/settings': {
        const allowed = ['backlight', 'buzzer', 'boot_power', 'take_ok', 'take_out', 'logo', 'language'];
        for (const k of Object.keys(b)) if (!allowed.includes(k)) return err(422, `The setting "${k}" is not known for this supply.`);
        if (b.backlight !== undefined && !(typeof b.backlight === 'number' && b.backlight >= 0 && b.backlight <= 5)) return err(422, 'The backlight goes from 0 to 5.');
        this.settings = { ...this.settings, ...(b as SupplySettings) };
        return ok();
      }
      case 'PUT /api/supply/clock': {
        if (b.zone !== undefined || b.tz !== undefined) {
          if (typeof b.zone !== 'string' || !/^[\w/+-]{1,47}$/.test(b.zone)) return err(422, '"zone" must be the name of a time zone, like Europe/Vienna.');
          if (typeof b.tz !== 'string' || !/^STD-?\d/.test(b.tz) || b.tz.length > 63) return err(422, '"tz" must be the zone\'s rule, like STD-1DST,M3.5.0,M10.5.0/3.');
          if (this.zone?.name !== b.zone) this.event('info', 'time_zone', `The controller's time zone is now ${b.zone}.`);
          this.zone = { name: b.zone, tz: b.tz };
        }
        if (b.auto !== undefined) {
          if (typeof b.auto !== 'boolean') return err(422, '"auto" must be true or false.');
          this.clockAuto = b.auto;
        }
        return ok();
      }
      case 'POST /api/supply/clock/sync': {
        const u = this.utc();
        if (!u) return err(409, "The controller's clock is not set yet (no internet time and no browser time).");
        if (!this.zone) return err(409, 'The controller does not know its time zone yet. Choose it under Settings, Supply.');
        if (this.linkOverride !== 'ok') return err(409, 'The supply is not answering right now; try again when the link is back.');
        this.clockSynced = true;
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
        return { status: 200, body: { admin: true, expires_s: 600, default_pin: this.pinRequired && this.adminPin === ADMIN_PIN }, headers: { 'Set-Cookie': `rd_admin=${tok}; HttpOnly; Path=/; SameSite=Strict; Max-Age=600` } };
      }
      case 'POST /api/admin/required': {
        if (!admin) return needAdmin();
        if (typeof b.on !== 'boolean') return err(422, 'Say whether the PIN is on: {"on": true} or false.');
        if (b.on) {
          if (typeof b.pin !== 'string' || !/^\d{4,12}$/.test(b.pin)) return err(422, 'The PIN has 4 to 12 digits.');
          if (b.pin === ADMIN_PIN) return err(422, 'Choose a PIN other than 1234.');
          this.adminPin = b.pin;
          this.adminTokens.clear();
        }
        this.pinRequired = b.on;
        this.event('info', 'pin_required', b.on ? 'The admin PIN was switched on.' : 'The admin PIN was switched off.');
        return ok({ pin_required: this.pinRequired, admin: !this.pinRequired });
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
      case 'GET /api/interfaces':
        return ok({ interfaces: this.ifc.view() });
      case 'PUT /api/interfaces': {
        if (!admin) return err(401, 'Changing the instrument interfaces needs the admin PIN.');
        const problem = this.ifc.put(req.body);
        this.flushIfcEvents();
        return problem ? err(422, problem) : ok({ interfaces: this.ifc.view() });
      }
      case 'GET /api/mqtt':
        return ok({ mqtt: this.mqtt.view() });
      case 'PUT /api/mqtt': {
        if (!admin) return needAdmin();
        const problem = this.mqtt.put(req.body, this.tMs());
        this.flushMqttEvents();
        return problem ? err(422, problem) : ok({ mqtt: this.mqtt.view() });
      }
      case 'GET /api/benchlink':
        return ok({ benchlink: this.benchlink.view() });
      case 'PUT /api/benchlink': {
        if (!admin) return needAdmin();
        if (this.benchlink.view().pair?.state === 'running') return err(409, 'The controller is being paired with Benchlink. Try again in a moment.');
        const problem = this.benchlink.put(req.body, this.tMs());
        this.flushMqttEvents();
        return problem ? err(422, problem) : ok({ benchlink: this.benchlink.view() });
      }
      case 'POST /api/benchlink/pair': {
        if (!admin) return needAdmin();
        const no = this.benchlink.startPair(req.body, this.tMs());
        return no ? err(no.status, no.error) : { status: 202, body: { benchlink: this.benchlink.view() } };
      }
      case 'GET /api/notify':
        return ok({ notify: this.notifyView(admin) });
      case 'PUT /api/notify': {
        if (!admin) return needAdmin();
        const problem = this.notify.put(req.body);
        this.flushMqttEvents();
        return problem ? err(422, problem) : ok({ notify: this.notifyView(true) });
      }
      case 'POST /api/notify/test': {
        if (!admin) return needAdmin();
        const problem = this.notify.test(this.tMs());
        return problem ? err(409, problem) : ok({ notify: this.notifyView(true) });
      }
      case 'POST /api/_mock': {
        // test hooks of the mock only (not in the spec)
        if (typeof b.refuse_ota === 'boolean') this.refuseOta = b.refuse_ota;
        if (typeof b.ota_check_fails === 'boolean') this.otaCheckFails = b.ota_check_fails;
        if (b.orphan_battery === true && this.batteries.length < 32)
          // a battery stored by an older firmware whose profile is no longer built in
          this.batteries.push({ id: `b${this.nextBatteryId++}`, name: 'Old pack', profile_id: 'li-ion-old-4v15', cells: 3, capacity_ah: 2.2, max_charge_a: null, has_bms: true, temp_probe: false, notes: '', created_utc: null });
        if (typeof b.charge_speed === 'number' && b.charge_speed > 0) this.chargeSpeed = b.charge_speed;
        if (b.link === 'ok' || b.link === 'stale' || b.link === 'lost') this.linkOverride = b.link;
        if (b.clear_batteries === true) {
          if (this.charger?.active) return err(409, 'A charge is running; stop it first.');
          this.batteries = [];
          this.sessions = {};
          this.charger = null;
        }
        if (b.sim_resistor === true && !this.charger?.active) this.simBattery = null;
        if (typeof b.battery_mode === 'boolean') this.batteryMode = b.battery_mode;
        if (typeof b.library_ok === 'boolean') this.libraryOk = b.library_ok;
        // automation
        if (typeof b.auto_speed === 'number' && b.auto_speed > 0) this.autoSpeed = b.auto_speed;
        if (typeof b.auto_confirm_ms === 'number' && b.auto_confirm_ms >= 0) this.autoConfirmMs = b.auto_confirm_ms;
        if (typeof b.auto_hold_end === 'boolean') this.autoHoldEnd = b.auto_hold_end;
        if (b.sim_load === 'resistor' || b.sim_load === 'led') this.simLoad = b.sim_load;
        if (typeof b.load_ohms === 'number' && b.load_ohms > 0) this.loadOhms = b.load_ohms;
        if (b.probe_c === null || typeof b.probe_c === 'number') this.probeC = b.probe_c;
        if (typeof b.programs_fs_ok === 'boolean') this.programsFsOk = b.programs_fs_ok;
        if (b.clear_programs === true) this.savedPrograms = [];
        if (b.clear_run === true && !this.auto?.active) this.auto = null;
        if (b.autooff_disarm === true) this.autoOff.disarm();
        if (b.reboot === true) this.rebootAt = this.now();
        if (b.rec_free_bytes === null || typeof b.rec_free_bytes === 'number') this.recorder.freeOverride = b.rec_free_bytes;
        if (typeof b.rec_fs_ok === 'boolean') this.recFsOk = b.rec_fs_ok;
        if (typeof b.rec_scanning === 'boolean') this.recScanning = b.rec_scanning;
        if (b.rec_downloading === null || typeof b.rec_downloading === 'string') this.recDownloading = b.rec_downloading;
        if (typeof b.rec_busy === 'number') this.recBusy = b.rec_busy;
        if (typeof b.rec_damage === 'number' && this.recorder.running) this.recorder.damageNext = b.rec_damage;
        if (b.clear_recordings === true) {
          this.recorder.stop('stopped', 'Stopped.', this.recCtx());
          this.recorder.recs = [];
          this.recorder.events = [];
        }
        if (b.edit_on_start && typeof b.edit_on_start === 'object') this.editOnStart = b.edit_on_start as { id: string; program: unknown };
        // instrument interfaces: fake clients, the error count, everything back to off
        if (b.interfaces_reset === true) {
          this.ifc.put({ scpi: { mode: 'off', vxi11: true }, modbus_tcp: { mode: 'off' }, rtu_bridge: { mode: 'off' }, allow: [] });
          this.ifc.errors = 0;
          this.flushIfcEvents();
        }
        if (typeof b.remote_errors === 'number' && b.remote_errors >= 0) this.ifc.errors = b.remote_errors;
        // MQTT and notifications: the broker refuses (a sentence) or not (null); a channel fails;
        // a message arrives; everything back to off
        if (b.mqtt_fail === null || typeof b.mqtt_fail === 'string') this.mqtt.fail = b.mqtt_fail;
        if (b.notify_fail === null || (b.notify_fail && typeof b.notify_fail === 'object')) this.notify.fail = (b.notify_fail ?? {}) as Partial<Record<'ntfy' | 'webhook', string>>;
        if (b.benchlink_fail === null || typeof b.benchlink_fail === 'string') this.benchlink.fail = b.benchlink_fail;
        if (b.benchlink_pair === 'ok' || b.benchlink_pair === 'refused' || b.benchlink_pair === 'unreachable' || b.benchlink_pair === 'nvs') this.benchlink.pairEnd = b.benchlink_pair;
        if (b.benchlink_reset === true) this.benchlink = new MockBenchlink();
        if (b.mqtt_reset === true) {
          this.mqtt = new MockMqtt();
          this.notify = new MockNotify();
        }
        if (b.mqtt_message && typeof b.mqtt_message === 'object') {
          const mm = b.mqtt_message as { topic?: unknown; payload?: unknown; retained?: unknown };
          const c = this.mqtt.message(String(mm.topic ?? ''), String(mm.payload ?? ''), mm.retained === true);
          if (c?.stop) this.stop('MQTT');
          else if (c?.release) this.route({ ...req, method: 'POST', path: '/api/stop/release', body: {} });
          else if (c) this.setOutput(c.output !== undefined ? { on: c.output } : c.v_set !== undefined ? { v_set: c.v_set } : { i_set: c.i_set });
          this.flushMqttEvents();
        }
        if (b.remote_clients !== undefined) {
          const problem = this.ifc.setClients(b.remote_clients, this.utc(), this.tMs());
          this.flushIfcEvents();
          if (problem) return err(409, problem);
        }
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
        const base = { current: this.fwVersion, latest: null as string | null, newer: false, installable: false, size: null as number | null, url: null as string | null, error: null as string | null, prerelease: false, prereleases: this.prereleases };
        if (c.state === 'done') {
          const v = this.githubVersion();
          return ok({ ...base, state: 'done', latest: v, newer: this.fwVersion !== v, prerelease: this.prereleases, installable: true, size: 1_482_752, url: `https://github.com/angeeinstein/rd6024-controller/releases/tag/v${v}` });
        }
        if (c.state === 'error') return ok({ ...base, state: 'error', error: 'GitHub could not be reached. Check that the controller’s Wi-Fi has internet access.' });
        return ok({ ...base, state: c.state });
      }
      case 'PUT /api/ota/settings':
        if (!admin) return needAdmin();
        if (typeof b.prereleases !== 'boolean') return err(422, 'Say whether to offer pre-releases: {"prereleases": true} or false.');
        if (b.prereleases !== this.prereleases) {
          if (this.otaCheck.state === 'checking' && this.now() < this.otaCheck.doneAt) return err(409, 'An update or check is running. Try again when it is done.');
          this.prereleases = b.prereleases;
          this.otaCheck = { state: 'idle', doneAt: 0 };
        }
        this.event('info', 'ota_prereleases', this.prereleases ? 'Updates now include pre-releases.' : 'Updates offer full releases only.');
        return ok({ prereleases: this.prereleases });
      case 'POST /api/ota/install':
        if (!admin) return needAdmin();
        if (typeof b.version !== 'string' || !b.version) return err(422, 'Say which version to install, as the check showed it: {"version": "0.1.2"}.');
        if (this.ota.state === 'downloading' || this.ota.state === 'writing') return err(409, 'An update is already running.');
        if (b.version !== this.githubVersion()) {
          this.otaCheck = { state: 'done', doneAt: this.now() };
          this.ota = { state: 'error', progress: 0, startedAt: this.now(), error: `GitHub now offers version ${this.githubVersion()} instead of ${b.version}. Nothing was installed.` };
          return ok({ ok: true }, 202);
        }
        this.ota = { state: 'downloading', progress: 0, startedAt: this.now(), error: undefined };
        return ok({ ok: true }, 202);
      case 'GET /api/ota/status':
        return ok({
          state: this.ota.state,
          progress: this.ota.state === 'idle' ? null : Math.round(this.ota.progress * 100) / 100,
          error: this.ota.error ?? null,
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
        return ok({
          psu: {
            sim: {
              enabled: this.sim,
              model: this.model,
              load_ohms: this.loadOhms,
              load: this.simBattery ? 'battery' : 'resistor',
              battery: this.simBattery
                ? { profile_id: this.simBattery.profile.id, cells: this.simBattery.cells, capacity_ah: this.simBattery.capacityAh, soc: Math.round(this.simBattery.soc * 1000) / 1000, temp_probe: this.simBattery.probe }
                : null,
            },
          },
          version: 1, limits: this.limits, presets: this.presets.map((p) => ({ n: p.n, name: p.name })), wifi: this.wifiSaved.map((n) => ({ ssid: n.ssid, enterprise: n.enterprise })), input: { ...this.inputSource } });
      case 'PUT /api/config':
        if (!admin) return needAdmin();
        if (!b || typeof b !== 'object' || (b as { version?: unknown }).version !== 1) return err(422, 'This is not a configuration backup of this controller.');
        if (this.benchlink.isPairing() && 'benchlink' in b) return err(409, 'The controller is being paired with Benchlink. Try again in a moment. Nothing was restored.');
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
        if (b.load !== undefined && b.load !== 'resistor' && b.load !== 'battery') return err(422, 'The load must be "resistor" or "battery".');
        if (this.charger?.active) return err(409, 'A charge owns the output. Stop it before switching the supply.');
        let model: BatteryModel | null = null;
        if (b.load === 'battery') {
          const sb = (b.battery ?? {}) as Record<string, unknown>;
          const prof = this.profiles.find((x) => x.id === sb.profile_id);
          if (!prof) return err(422, `The profile "${String(sb.profile_id)}" is not built in.`);
          if (!(typeof sb.cells === 'number' && Number.isInteger(sb.cells) && sb.cells >= 1 && sb.cells <= 64)) return err(422, 'The number of cells in series must be a whole number from 1 to 64.');
          if (!(typeof sb.capacity_ah === 'number' && sb.capacity_ah > 0 && sb.capacity_ah <= 10000)) return err(422, 'The capacity must be above 0 Ah and at most 10000 Ah.');
          if (!(typeof sb.soc === 'number' && sb.soc >= 0 && sb.soc <= 1)) return err(422, 'The state of charge must be from 0 to 1.');
          model = new BatteryModel(prof, sb.cells, sb.capacity_ah, sb.soc, sb.temp_probe === true);
        }
        if (typeof b.model === 'string') this.model = b.model;
        if (typeof b.load_ohms === 'number') this.loadOhms = b.load_ohms;
        if (b.load !== undefined) this.simBattery = model;
        this.simulate(0);
        this.event(
          'info',
          'sim',
          this.simBattery
            ? `Simulated supply ${this.model} with a battery: ${this.simBattery.cells} cells of ${this.simBattery.profile.chemistry}, ${num(this.simBattery.capacityAh)} Ah, ${Math.round(this.simBattery.soc * 100)} % charged.`
            : `Simulated supply ${this.model} with a ${num(this.loadOhms)} Ω load.`,
        );
        return ok();
      }
      default:
        break;
    }
    const charging = this.routeCharging(method, path, b);
    if (charging) return charging;
    const automation = this.routeAutomation(method, path, b);
    if (automation) return automation;
    const recording = this.routeRecording(method, path, b, req.query);
    if (recording) return recording;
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

  // ------------------------------------------------------------------ battery charging (HTTP)
  /** The library's rules, with the same sentences as the controller. */
  private batteryFields(b: Record<string, unknown>, base: Battery | null): { error: MockResponse } | { value: Omit<Battery, 'id' | 'created_utc'> } {
    const known = ['name', 'profile_id', 'cells', 'capacity_ah', 'max_charge_a', 'has_bms', 'temp_probe', 'notes'];
    for (const k of Object.keys(b)) if (!known.includes(k)) return { error: err(422, `The field "${k}" is not known.`) };
    const v = { ...(base ?? { name: '', profile_id: '', cells: 0, capacity_ah: 0, max_charge_a: null, has_bms: false, temp_probe: false, notes: '' }), ...b } as Record<string, unknown>;
    const len = (x: string) => new TextEncoder().encode(x).length;
    if (typeof v.name !== 'string' || v.name.trim().length < 1 || len(v.name.trim()) > 31) return { error: err(422, 'The name must have 1 to 31 characters (fewer with accents or symbols).') };
    if (typeof v.profile_id !== 'string' || !this.profiles.some((p) => p.id === v.profile_id)) return { error: err(422, `The profile “${String(v.profile_id)}” is not built into this firmware; choose another.`) };
    if (!(typeof v.cells === 'number' && Number.isInteger(v.cells) && v.cells >= 1 && v.cells <= 64)) return { error: err(422, 'The number of cells in series must be a whole number from 1 to 64.') };
    if (!(typeof v.capacity_ah === 'number' && v.capacity_ah >= 0.001 && v.capacity_ah <= 10000)) return { error: err(422, 'The capacity must be from 0.001 Ah to 10000 Ah.') };
    if (!(v.max_charge_a === null || (typeof v.max_charge_a === 'number' && v.max_charge_a >= 0.001))) return { error: err(422, 'The maximum charge current must be at least 0.001 A (or let the profile decide).') };
    if (typeof v.has_bms !== 'boolean' || typeof v.temp_probe !== 'boolean') return { error: err(422, '"has_bms" and "temp_probe" must be true or false.') };
    if (typeof v.notes !== 'string' || len(v.notes) > 200) return { error: err(422, 'The notes can have at most 200 characters (fewer with accents or symbols).') };
    return {
      value: { name: v.name.trim(), profile_id: v.profile_id, cells: v.cells, capacity_ah: v.capacity_ah, max_charge_a: v.max_charge_a as number | null, has_bms: v.has_bms, temp_probe: v.temp_probe, notes: v.notes },
    };
  }

  private chargingNow(id: string): boolean {
    return !!this.charger?.active && this.charger.battery.id === id;
  }

  /** Why the supply cannot be checked or charged now (409), or null. */
  private chargeBusy(): string | null {
    if (this.charger?.active) return 'A charge is running; stop it before starting another.';
    if (this.link() !== 'ok') return this.local ? 'Local mode is on: the front panel has the supply. Switch back to remote first.' : 'The supply does not answer, so the battery cannot be measured.';
    if (this.stopLatched) return 'STOP is latched. Release it first.';
    if (this.owner !== 'manual') return this.busy();
    if (this.out.on) return 'The output is on: switch it off first; the check needs the battery at rest.';
    return null;
  }

  /** A charge request: the battery, the profile and the options, or the refusal. */
  private chargeRequest(b: Record<string, unknown>): { error: MockResponse } | { bat: Battery; prof: Profile; opts: ChargeOptions } {
    let bat: Battery | undefined;
    if (b.battery_id !== undefined && b.battery_id !== null) {
      if (!this.libraryOk) return { error: err(503, LIBRARY_DOWN) };
      bat = this.batteries.find((x) => x.id === b.battery_id);
      if (!bat) return { error: err(422, `There is no battery "${String(b.battery_id)}".`) };
    } else if (b.battery && typeof b.battery === 'object') {
      // an inline battery, for when the library is unavailable
      const r = this.batteryFields(b.battery as Record<string, unknown>, null);
      if ('error' in r) return r;
      bat = { id: '', ...r.value, created_utc: null };
    } else return { error: err(422, 'Give the battery: "battery_id" (or an inline "battery").') };
    const pid = b.profile_id === null || b.profile_id === undefined ? bat.profile_id : b.profile_id;
    const prof = this.profiles.find((p) => p.id === pid);
    if (!prof)
      return {
        error: err(422, b.profile_id ? `The profile “${String(pid)}” is not built into this firmware.` : `The profile “${String(pid)}” of ${bat.name} is no longer built into this firmware. Edit the battery and choose another profile.`),
      };
    const o = (b.options ?? {}) as Record<string, unknown>;
    if (o.terminal !== 'battery' && o.terminal !== 'output') return { error: err(422, 'Choose the terminal: "battery" (the green battery terminal) or "output" (the red output terminal).') };
    const cur = o.current_a ?? null;
    if (cur !== null && typeof cur !== 'number') return { error: err(422, 'The charge current must be a number.') };
    const fb = o.finish_by_utc ?? null;
    if (fb !== null && (typeof fb !== 'string' || !Number.isFinite(Date.parse(fb)))) return { error: err(422, '"finish_by_utc" must be a time (ISO 8601).') };
    if (fb !== null && cur !== null) return { error: err(422, 'Give a charge current or a "finish by" time, not both.') };
    if (fb !== null && !this.clockSet) return { error: err(422, 'The controller’s clock is not set, so “finish by” cannot be used.') };
    for (const k of ['storage', 'equalize', 'maintain']) if (o[k] !== undefined && typeof o[k] !== 'boolean') return { error: err(422, `"${k}" must be true or false.`) };
    const opts: ChargeOptions = { terminal: o.terminal, current_a: cur, finish_by_utc: fb, storage: o.storage === true, equalize: o.equalize === true, maintain: o.maintain !== false };
    return { bat, prof, opts };
  }

  private runCheck(bat: Battery, prof: Profile, opts: ChargeOptions) {
    const bm = this.simBattery;
    const v = this.linkOverride === 'lost' ? null : bm ? r2(bm.emf() + noise(this.seed) * 0.004) : opts.terminal === 'output' ? r2(this.out.v) : null;
    const rest: Rest = { linkOk: this.link() === 'ok', v, outputOn: this.out.on, temp: this.probeTemp() };
    if (opts.terminal === 'battery' && (!bm || !this.batteryMode)) {
      // the green terminal needs the supply's battery mode (register 32)
      const message = 'The supply does not see a battery on the green battery terminal (its battery mode is off). Check the connection and the polarity, or choose the red output terminal for a pack with a BMS.';
      return { check: { ok: false, message, notes: [], plausible_cells: null, soc: null, first_phase: null, i_charge: null, v_final: null, term_a: null, term_raised: false, v_measured: null }, plan: null };
    }
    const r = MODEL_RATINGS[this.model] ?? MODEL_RATINGS.RD6024;
    const lim = this.limits;
    const caps = { vMax: Math.min(lim.v_max, r.v), iMax: Math.min(lim.i_max, r.i), pAvailable: Math.min(this.budgetW ?? Infinity, lim.p_max, r.p) };
    const wall = this.clockSet ? this.now() + this.clockOffset : null;
    return precheck(wall, bat, prof, opts, caps, rest);
  }

  private routeCharging(method: string, path: string, b: Record<string, unknown>): MockResponse | null {
    let m: RegExpExecArray | null;
    const key = `${method} ${path}`;
    if (!this.libraryOk && path.startsWith('/api/batteries')) return err(503, LIBRARY_DOWN);
    switch (key) {
      case 'GET /api/charge/profiles':
        return ok({ profiles: this.profiles });
      case 'GET /api/batteries':
        return ok({ batteries: this.batteries });
      case 'POST /api/batteries': {
        if (this.batteries.length >= 32) return err(409, 'There are already 32 batteries. Delete one first.');
        const r = this.batteryFields(b, null);
        if ('error' in r) return r.error;
        const bat: Battery = { id: `b${this.nextBatteryId++}`, ...r.value, created_utc: this.utc() };
        this.batteries.push(bat);
        return ok({ battery: bat });
      }
      case 'GET /api/charge':
        return ok({ charge: this.charger ? this.charger.toCharge(this.budgetNow()) : null });
      case 'POST /api/charge/check':
      case 'POST /api/charge/start': {
        const q = this.chargeRequest(b);
        if ('error' in q) return q.error;
        const busy = this.chargeBusy();
        if (busy) return err(409, busy);
        const { check, plan } = this.runCheck(q.bat, q.prof, q.opts);
        const rec = this.recordChoice((b.options as Record<string, unknown> | undefined)?.record, CHARGE_RECORD, true);
        if ('error' in rec) return rec.error;
        if (rec.opts) {
          check.record_estimate_s = Math.round(this.recorder.estimate(rec.opts.channels.length, rec.opts.step_s));
          check.record_note = this.recordNote(rec.opts, 'the charge');
        }
        if (key === 'POST /api/charge/check') return ok({ check });
        if (!check.ok || !plan) return { status: 422, body: { error: check.message, check } };
        const opts = { ...q.opts };
        if (opts.finish_by_utc) opts.finish_by_utc = new Date(Date.parse(opts.finish_by_utc)).toISOString().replace(/\.\d+Z$/, 'Z');
        this.savedProtection = { ovp: this.ovp, ocp: this.ocp };
        const ch = new MockCharger(q.bat, q.prof, opts, plan, this.utc());
        // the current step sees the ohmic part of the battery's resistance only
        ch.rProvider = () => (this.simBattery ? this.simBattery.rPack * 0.35 : this.loadOhms);
        this.charger = ch;
        this.owner = 'charger';
        // the backstop: the supply's own OVP and OCP (M0) before the setpoints
        const bs = ch.backstop(this.budgetNow());
        if (bs?.ovp) this.ovp = bs.ovp;
        if (bs?.ocp) this.ocp = bs.ocp;
        const sp = ch.setpoints();
        this.out.v_set = r2(sp.v_set);
        this.out.i_set = r3(sp.i_set);
        this.out.on = true;
        this.flushChargeEvents();
        this.simulate(0);
        const started = this.sessionRecording(rec.opts, 'charge', q.bat.name, `${q.bat.name}, ${this.utc()?.slice(0, 16).replace('T', ' ') ?? 'no clock'}`);
        return ok({ charge: ch.toCharge(this.budgetNow()), ...started });
      }
      case 'POST /api/charge/stop': {
        const ch = this.charger;
        if (ch?.active) {
          ch.abort('stop', 'Charge stopped from the web interface. The output is off.');
          this.endCharge();
          this.simulate(0);
        }
        return ok({ charge: ch ? ch.toCharge(this.budgetNow()) : null });
      }
      default:
        break;
    }
    if ((m = /^\/api\/batteries\/([^/]+)\/sessions$/.exec(path)) && method === 'GET') {
      const id = decodeURIComponent(m[1]);
      if (!this.batteries.some((x) => x.id === id)) return err(404, `There is no battery "${id}".`);
      return ok({ sessions: this.sessions[id] ?? [] });
    }
    if ((m = /^\/api\/batteries\/([^/]+)$/.exec(path)) && (method === 'PUT' || method === 'DELETE')) {
      const id = decodeURIComponent(m[1]);
      const ix = this.batteries.findIndex((x) => x.id === id);
      if (ix < 0) return err(404, `There is no battery "${id}".`);
      if (this.chargingNow(id)) return err(409, `${this.batteries[ix].name} is charging. Stop the charge first.`);
      if (method === 'DELETE') {
        this.batteries.splice(ix, 1);
        delete this.sessions[id];
        return ok();
      }
      const r = this.batteryFields(b, this.batteries[ix]);
      if ('error' in r) return r.error;
      this.batteries[ix] = { ...this.batteries[ix], ...r.value };
      return ok({ battery: this.batteries[ix] });
    }
    return null;
  }

  /** The checks of an upload that come before the body is read (spec: at once). */
  otaPrecheck(cookie: string | undefined): MockResponse | null {
    if (!this.adminOf(cookie)) return err(401, 'This needs the admin PIN.');
    if (this.out.on) return err(409, 'Switch the output off before updating: STOP over the network does not work while the firmware is uploading.');
    if (this.refuseOta || this.owner === 'charger' || this.owner === 'sequence') return err(409, 'A charge or sequence controls the output. Stop it before updating.');
    return null;
  }

  private putProtection(b: Record<string, unknown>): MockResponse {
    if (this.owner === 'charger') return err(409, 'A charge owns the output and sets the supply’s protection itself. Stop the charge first.');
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
    const c = this.inputSource;
    if (c.source === 'none') return null;
    const text = c.source === 'manual' ? 'set by hand' : `USB-C PD ${num(this.pdContract.v)} V ${num(this.pdContract.i)} A`;
    return { source: c.source, source_w: this.sourceW(), available_w: this.budgetW, text };
  }

  private limitsInfo(): LimitsInfo {
    const r = MODEL_RATINGS[this.model] ?? MODEL_RATINGS.RD6024;
    return { ...this.limits, hardware: { v_max: r.v, i_max: r.i, p_max: r.p }, user: { ...this.userLimits }, budget: this.budget(), input: { ...this.inputSource, chip: this.inputSource.source === 'usb_pd' ? 'HUSB238' : null } };
  }

  /** PUT /api/limits {"input": ...}: the source, then setpoints above its power come down. */
  private putInput(x: unknown): MockResponse {
    if (typeof x !== 'object' || x === null || Array.isArray(x)) return err(422, '"input" must be an object with source, source_w and usable_pct.');
    const next = { ...this.inputSource, ...(x as Partial<MockDevice['inputSource']>) };
    if (!['none', 'manual', 'usb_pd'].includes(next.source)) return err(422, 'The input source is "none", "manual" or "usb_pd".');
    if (next.source === 'manual' && !(typeof next.source_w === 'number' && next.source_w >= 1 && next.source_w <= 5000)) return err(422, 'The power of the source must be from 1.0 to 5000.0 W.');
    if (!(typeof next.usable_pct === 'number' && next.usable_pct >= 10 && next.usable_pct <= 100)) return err(422, 'The usable share must be from 10.0 to 100.0 %.');
    this.inputSource = { source: next.source, source_w: next.source_w, usable_pct: next.usable_pct };
    const b = this.budget();
    if (b && this.budgetW !== null && this.out.v_set > 0 && this.out.v_set * this.out.i_set > this.budgetW + 1e-9) {
      this.out.i_set = Math.floor((this.budgetW / this.out.v_set) * 100) / 100;
      this.event('warning', 'setpoint_lowered', 'Setpoints above the input power were lowered.');
    }
    this.event('info', 'input_power', b ? `Input power: ${num(b.source_w ?? 0)} W (${b.text}), ${num(b.available_w ?? 0)} W usable at the output.` : 'Input power: no source is set any more; only the limits apply.');
    return ok(this.limitsInfo());
  }

  private putLimits(b: Record<string, unknown>): MockResponse {
    if (b.input !== undefined && b.v_max === undefined && b.i_max === undefined && b.p_max === undefined) return this.putInput(b.input);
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
