/* The device API, typed by hand from docs/spec/api.md (the contract). Change the spec first,
   then this file, the firmware and the mock (web/mock/device.ts) in the same pull request.

   Conventions of the spec: SI units; `t_ms` is milliseconds since boot; `utc` is ISO 8601 or
   null while the clock is not set; missing data is null, never 0. */

export type Utc = string | null;

// ------------------------------------------------------------------ heartbeat
export type PsuLink = 'ok' | 'stale' | 'lost' | 'local' | 'none';
export type OutMode = 'CV' | 'CC' | 'OFF' | null;
export type Owner = 'manual' | 'charger' | 'sequence' | 'remote';
/** 'other': a protection code the firmware does not know yet (over-temperature, until phase 0). */
export type Protection = 'none' | 'OVP' | 'OCP' | 'other' | null;

export interface Out {
  on: boolean | null;
  mode: OutMode;
  v_set: number | null;
  i_set: number | null;
  v: number | null;
  i: number | null;
  p: number | null;
}

export interface Psu {
  link: PsuLink;
  model: string | null;
  firmware: string | null;
  sim: boolean;
}

export interface WifiSta {
  connected: boolean;
  ssid: string | null;
  rssi: number | null;
  ip: string | null;
}

export interface WifiAp {
  ssid: string;
  ip: string;
  clients: number;
  /** only in GET /api/wifi: the access point still has its factory password */
  default_password?: boolean;
}

/** Defaults still in use; the UI warns until they are changed. */
export interface Security {
  /** false: the admin PIN is switched off and every change is allowed (D17) */
  pin_required?: boolean;
  /** the PIN is asked for and is still the factory 1234 */
  default_pin: boolean;
  default_ap_password: boolean;
}

export interface Status {
  t_ms: number;
  utc: Utc;
  /** the controller's time zone; null: not set yet (absent from firmware before 0.1.5) */
  zone?: { name: string; tz: string } | null;
  uptime_s: number;
  fw: { version: string; ui_hash: string };
  wifi: { sta: WifiSta; ap: WifiAp };
  psu: Psu;
  out: Out;
  owner: Owner;
  stop_latched: boolean;
  local: boolean;
  admin: boolean;
  security?: Security;
  sd: { free_mb: number; total_mb: number } | null;
  heap: { internal_free: number; psram_free: number };
  /** the running charge session, or null (absent from firmware without the charger) */
  charge?: Charge | null;
  /** the running program or constant power, or null (absent from firmware without automation) */
  run?: Run | null;
  /** the running recording, or null (absent from firmware without recording) */
  recording?: RecState | null;
  /** the auto-off watcher of manual mode (absent from firmware without automation) */
  auto_off?: AutoOff | null;
  /** clients connected through the instrument interfaces (absent from firmware without them) */
  remote?: RemoteCount | null;
  /** MQTT on and connected (absent from firmware without MQTT) */
  mqtt?: MqttState | null;
  /** Benchlink on and connected (absent from firmware without it) */
  benchlink?: MqttState | null;
}

/** MQTT or Benchlink for the status bar: switched on, and connected. */
export interface MqttState {
  enabled: boolean;
  connected: boolean;
}

/** The number of clients connected through SCPI, Modbus TCP and the RTU bridge: something else
    may change the setpoints. */
export interface RemoteCount {
  clients: number;
}

// ------------------------------------------------------------------ live state (WebSocket)
export interface Limits {
  v_max: number;
  i_max: number;
  p_max: number;
}

/** Input power budget (PLAN 4.3). available_w limits V set × I set. */
export interface Budget {
  source: 'manual' | 'usb_pd';
  source_w: number | null;
  available_w: number | null;
  text: string | null;
}

/** The full supply state: out and psu are the same nested objects as in /api/status. */
export interface SupplyState {
  out: Out;
  psu: Psu;
  owner: Owner;
  stop_latched: boolean;
  local: boolean;
  v_in: number | null;
  temp_int: number | null;
  temp_ext: number | null;
  ah: number | null;
  wh: number | null;
  protection: Protection;
  ovp: number | null;
  ocp: number | null;
  cc_cv_since_ms: number | null;
  limits: Limits;
  budget: Budget | null;
  battery: { mode: boolean; v: number | null } | null;
  /** the running charge session, or null (absent from firmware without the charger) */
  charge?: Charge | null;
  /** the running program or constant power, or null (absent from firmware without automation) */
  run?: Run | null;
  /** the running recording, or null (absent from firmware without recording) */
  recording?: RecState | null;
  /** the auto-off watcher of manual mode (absent from firmware without automation) */
  auto_off?: AutoOff | null;
  /** clients of the instrument interfaces (absent from firmware without them) */
  remote?: RemoteCount | null;
  /** MQTT on and connected (absent from firmware without MQTT) */
  mqtt?: MqttState | null;
  /** Benchlink on and connected (absent from firmware without it) */
  benchlink?: MqttState | null;
}

export type ChannelName =
  | 'out1.v'
  | 'out1.i'
  | 'out1.p'
  | 'out1.v_set'
  | 'out1.i_set'
  | 'out1.on'
  | 'in.v'
  | 'temp.int'
  | 'temp.ext'
  // expansions add channels (cell3.v, temp.batt, ...): any name is accepted
  | (string & {});

export interface Channel {
  name: ChannelName;
  unit: string;
  label: string;
}

export type EventLevel = 'info' | 'warning' | 'alarm';

export interface DevEvent {
  id: number;
  t_ms: number;
  utc: Utc;
  level: EventLevel;
  name: string;
  text: string;
}

/** Samples of several channels on one time base: sample k is at t0_ms + k * dt_ms. */
export interface SampleBlock {
  t0_ms: number;
  dt_ms: number;
  ch: Record<string, (number | null)[]>;
}

export type WsServerMsg =
  | { type: 'snapshot'; state: SupplyState; channels: Channel[]; events: DevEvent[] }
  | { type: 'state'; state: SupplyState }
  | ({ type: 'samples' } & SampleBlock)
  | { type: 'event'; event: DevEvent }
  | { type: 'pong' };

export type WsClientMsg = { type: 'stop' } | { type: 'ping' };

// ------------------------------------------------------------------ history
export interface BucketBlock {
  t0_ms: number;
  dt_ms: number;
  ch: Record<string, { min: (number | null)[]; max: (number | null)[]; mean: (number | null)[] }>;
}

export interface History {
  t0_ms: number;
  dt_ms: number;
  ch: Record<string, (number | null)[]> | null;
  buckets: BucketBlock | null;
}

// ------------------------------------------------------------------ control
export interface OutputRequest {
  v_set?: number;
  i_set?: number;
  on?: boolean;
}

// ------------------------------------------------------------------ supply
export interface SupplyInfo {
  model: string | null;
  model_id: number | null;
  serial: string | null;
  firmware: string | null;
  interface: string | null;
}

/** The supply's own settings. Settings the firmware does not know yet are absent. */
export interface SupplySettings {
  backlight?: number | null;
  buzzer?: boolean | null;
  boot_power?: boolean | null;
  take_ok?: boolean | null;
  take_out?: boolean | null;
  logo?: boolean | null;
  language?: number | null;
  max_power?: number | null;
  update_rate?: number | null;
  cutoff_current?: number | null;
  cutoff_temp?: number | null;
  temp_unit?: string | null;
}

export interface Preset {
  n: number;
  v: number | null;
  i: number | null;
  ovp: number | null;
  ocp: number | null;
  name: string | null;
}

export interface ModbusStats {
  baud: number | null;
  rate_hz: number | null;
  errors: { timeout: number; crc: number; exception: number };
  latency_ms_median: number | null;
}

export interface Supply {
  info: SupplyInfo;
  settings: SupplySettings;
  presets: Preset[];
  calibration: Record<string, number | string | null>;
  modbus: ModbusStats;
  /** absent from firmware before 0.1.5 */
  clock?: SupplyClock;
}

/** The supply's own clock and the time zone it is set in. */
export interface SupplyClock {
  /** the date and time it shows ("2026-12-22T10:15:03", local, no offset); null: not read */
  shown: string | null;
  /** the controller sets it by itself */
  auto: boolean;
  zone: string | null;
  tz: string | null;
}

export interface PresetWrite {
  v: number;
  i: number;
  ovp: number;
  ocp: number;
  name?: string;
}

// ------------------------------------------------------------------ limits and admin
/** The owner's own limits; null means the hardware value applies. */
export interface UserLimits {
  v_max: number | null;
  i_max: number | null;
  p_max: number | null;
}

/** GET /api/limits: the limits in force (top level), the hardware's, the owner's, the budget. */
export interface LimitsInfo extends Limits {
  hardware: Limits;
  user?: UserLimits;
  budget?: Budget | null;
  /** absent from firmware before 0.1.6 */
  input?: InputSettings;
}

/** Where the supply's own power comes from (PUT /api/limits {"input": ...} takes the first three). */
export interface InputSettings {
  source: 'none' | 'manual' | 'usb_pd';
  source_w: number | null;
  usable_pct: number;
  /** the USB-C chip found, e.g. "HUSB238" */
  chip: string | null;
}

export interface AdminUnlock {
  admin: boolean;
  expires_s: number;
  default_pin?: boolean;
}

// ------------------------------------------------------------------ Wi-Fi
export interface SavedNetwork {
  ssid: string;
  enterprise: boolean;
  last_ok_utc: Utc;
  wrong_password: boolean;
  connected?: boolean;
}

export interface WifiInfo {
  saved: SavedNetwork[];
  sta: WifiSta;
  ap: WifiAp;
  reason: string | null;
  /** the transmit power was lowered after brownouts (a weak supply to the controller) */
  tx_power_reduced?: boolean;
  /** the clock is set from internet time (NTP) */
  time_synced?: boolean;
  mdns?: { shared?: boolean; hostname?: string; [k: string]: unknown };
}

/** GET /api/wifi/scan: the results (200), or 202 while scanning with the previous results. */
export type ScanAnswer = ScanResult[] | { scanning: boolean; results?: ScanResult[] | null };

export interface WifiSettings {
  ap_password?: string;
  mdns_shared?: boolean;
}

export interface ScanResult {
  ssid: string;
  rssi: number;
  channel: number;
  secure: boolean;
  enterprise: boolean;
  saved: boolean;
}

export interface NetworkAdd {
  ssid: string;
  password?: string;
  eap?: { method: 'peap' | 'ttls'; identity: string; username: string; password: string };
}

// ------------------------------------------------------------------ firmware and system
export interface Info {
  name: string;
  version: string;
  build: string;
  idf: string;
  chip: string;
  flash_mb: number;
  psram_mb: number;
  device_id: string;
  hostname: string;
  partition: string;
  ui_hash: string;
}

export interface OtaCheck {
  /** the check runs in the background: poll while "checking" */
  state?: 'idle' | 'checking' | 'done' | 'error';
  /** a sentence when state is "error", e.g. GitHub could not be reached */
  error?: string | null;
  current: string;
  latest: string | null;
  newer: boolean;
  /** latest is a pre-release: published, but not tested on the board yet */
  prerelease?: boolean;
  /** the setting: checks and installs also take pre-releases */
  prereleases?: boolean;
  /** the release has an image this controller can install */
  installable?: boolean;
  /** size of the image in bytes */
  size?: number | null;
  /** the release page */
  url: string | null;
}

export interface OtaStatus {
  state: 'idle' | 'downloading' | 'writing' | 'done' | 'error';
  progress: number | null;
  error: string | null;
  source?: string | null;
  partition?: string | null;
  /** bytes the update partition can hold */
  available?: number | null;
}

export interface Health {
  reset_reason: string;
  boot_count: number;
  last_crash: { task: string; pc: string; backtrace: string } | null;
  heap: Record<string, number>;
  tasks: { name: string; stack_free?: number; core?: number; prio?: number }[];
  boot_stages_ms: Record<string, number>;
}

export interface SimBattery {
  profile_id: string;
  cells: number;
  capacity_ah: number;
  /** state of charge at the start, 0..1 */
  soc: number;
  temp_probe: boolean;
}

export interface SimRequest {
  enabled: boolean;
  model?: string;
  /** "resistor" (default, with load_ohms) or "battery" (the battery model) */
  load?: 'resistor' | 'battery';
  load_ohms?: number;
  battery?: SimBattery;
}

// ------------------------------------------------------------------ battery charging
/* docs/spec/api.md "Battery charging"; what the engine does is in docs/spec/charging.md. */

export type ChargeMethod = 'cccv' | 'lead' | 'nickel' | 'stages';
export type ChemFamily = 'lithium' | 'sodium' | 'lead-acid' | 'nickel' | 'capacitor' | 'custom';

export interface ProfileCccv {
  v_cell: number;
  term_c: number;
  precharge: { below_v: number; c: number; max_s: number } | null;
  storage_v: number | null;
}

export interface ProfileLead {
  absorption_v: number;
  absorption_end_c: number;
  absorption_max_s: number;
  float_v: number;
  float_c: number;
  tc_v_per_c: number;
  tc_ref_c: number;
  tc_min_c: number;
  tc_max_c: number;
  equalize_allowed: boolean;
  equalize: { v_cell: number; c: number; max_s: number } | null;
}

export interface ProfileNickel {
  v_cap: number;
  minus_dv_v: number | null;
  holdoff_s: number;
  plateau_v: number | null;
  plateau_s: number;
  dtdt_c_per_min: number | null;
  top_off: { c: number; time_s: number } | null;
  trickle_c: number | null;
  probe_required_above_c: number;
}

export interface ProfileStage {
  name: string | null;
  kind: 'cc' | 'cv' | 'cccv';
  v_cell: number;
  c: number | null;
  a: number | null;
  end_below_c: number | null;
  end_time_s: number | null;
  end_v: number | null;
}

/** A charge profile as GET /api/charge/profiles gives it: the file in profiles/ with every
    default filled in. Only the section of its own method is present. */
export interface Profile {
  format: number;
  id: string;
  name: string;
  family: ChemFamily;
  chemistry: string;
  method: ChargeMethod;
  notes: string;
  sources: string[];
  cell: { nominal_v: number; floor_v: number; full_v: number; abort_v: number };
  current: { charge_c: number; max_c: number; max_a: number | null };
  limits: {
    temp_min_c: number;
    temp_max_c: number;
    temp_rise_abort_c_per_min: number | null;
    max_time_s: number;
    timer_factor: number | null;
    max_ah_factor: number;
    coulomb_eff: number;
  };
  /** [state of charge, volts per cell] pairs */
  ocv: [number, number][];
  cccv?: ProfileCccv;
  lead?: ProfileLead;
  nickel?: ProfileNickel;
  stages?: ProfileStage[];
  builtin: boolean;
}

/** A battery in the library. */
export interface Battery {
  id: string;
  name: string;
  profile_id: string;
  cells: number;
  capacity_ah: number;
  /** null: the profile's C-rate decides */
  max_charge_a: number | null;
  has_bms: boolean;
  temp_probe: boolean;
  notes: string;
  created_utc: Utc;
}

export type BatteryInput = Omit<Battery, 'id' | 'created_utc'>;

export type ChargePhase = 'check' | 'precharge' | 'cc' | 'cv' | 'equalize' | 'float' | 'top_off' | 'trickle' | 'stage' | 'done' | 'aborted';
export type ChargeOutcome = 'running' | 'done' | 'aborted';
export type DoneReason = 'current' | 'current_floor' | 'current_plateau' | 'supply_cutoff' | 'minus_dv' | 'zero_dv' | 'dtdt' | 'voltage_cap' | 'timer' | 'stages';
export type AbortReason =
  | 'stop'
  | 'over_voltage'
  | 'over_current'
  | 'over_temperature'
  | 'under_temperature'
  | 'temperature_rise'
  | 'max_time'
  | 'max_ah'
  | 'battery_removed'
  | 'link_lost'
  | 'probe_lost'
  | 'front_panel'
  | 'protection'
  | 'output_off'
  | 'precharge_timeout'
  | 'resume_refused'
  | 'external';

/** The summary kept after a session ends (GET /api/batteries/<id>/sessions). */
export interface ChargeSession {
  started_utc: Utc;
  ended_utc: Utc;
  duration_ms: number | null;
  profile_id: string;
  outcome: 'done' | 'aborted';
  done_reason: DoneReason | null;
  abort_reason: AbortReason | null;
  text: string;
  ah: number | null;
  wh: number | null;
  v_start: number | null;
  v_end: number | null;
  soc_start: number | null;
  ir_ohm: number | null;
  ir_unc_ohm: number | null;
  i_charge: number | null;
  v_final: number | null;
  temp_max: number | null;
}

export interface ChargeOptions {
  /** green battery terminal or red output terminal; no default: the UI asks */
  terminal: 'battery' | 'output';
  /** null: the profile's C-rate within the battery's max_charge_a */
  current_a: number | null;
  /** an end time instead of a current (needs the controller's clock) */
  finish_by_utc: string | null;
  storage: boolean;
  equalize: boolean;
  maintain: boolean;
  /** record the charge: false, null (the default: on, 4 channels every 10 s) or the choices */
  record?: RecordOptions | false | null;
}

export interface ChargeRequest {
  /** null with an inline battery (the library is unavailable) */
  battery_id: string | null;
  /** a battery for this charge only, when the library is unavailable */
  battery?: BatteryInput;
  /** null: the battery's own */
  profile_id: string | null;
  options: ChargeOptions;
}

export interface ChargeCheck {
  ok: boolean;
  /** the refusal, or what will happen */
  message: string;
  notes: string[];
  plausible_cells: { min: number; max: number } | null;
  soc: number | null;
  first_phase: ChargePhase | null;
  i_charge: number | null;
  v_final: number | null;
  term_a: number | null;
  term_raised: boolean;
  v_measured: number | null;
  /** how long a recording at the chosen rate fits into the space (s) */
  record_estimate_s?: number | null;
  /** a sentence when there is room for less than 10 min, or a recording already runs */
  record_note?: string | null;
}

export interface Backstop {
  ovp: number | null;
  ocp: number | null;
  max_power_w: number | null;
  cutoff_current_a: number | null;
  cutoff_temp_c: number | null;
  /** settings the controller could not write to the supply (register not known yet) */
  not_set: string[];
}

/** A session: the running one, or the last one since boot. */
export interface Charge {
  active: boolean;
  /** id null: a session started with an inline battery (no library) */
  battery: { id: string | null; name: string };
  profile: { id: string; name: string; method: ChargeMethod };
  options: ChargeOptions;
  phase: ChargePhase;
  /** the method's own word (lead cc is "bulk") */
  phase_name: string;
  stage: { index: number; count: number; name: string | null } | null;
  /** the phase the session started with after "check" (precharge for a deeply discharged battery) */
  first_phase: ChargePhase | null;
  /** once ended: the phase it was in at the end (where an abort happened); null while it runs */
  ended_in: ChargePhase | null;
  outcome: ChargeOutcome;
  done_reason: DoneReason | null;
  abort_reason: AbortReason | null;
  text: string;
  started_utc: Utc;
  elapsed_ms: number | null;
  phase_ms: number | null;
  v: number | null;
  i: number | null;
  temp: number | null;
  ah: number | null;
  wh: number | null;
  soc: number | null;
  remaining_ms: number | null;
  ir_ohm: number | null;
  ir_unc_ohm: number | null;
  i_charge: number | null;
  v_final: number | null;
  term_a: number | null;
  term_raised: boolean;
  charged: boolean;
  backstop: Backstop | null;
}

// ------------------------------------------------------------------ automation
/* docs/spec/api.md "Automation: programs, constant power, auto-off"; the program format, the
   step kinds, the ends and their sentences are in docs/spec/automation.md. */

export type Quantity = 'v' | 'i' | 'p' | 'temp' | 'temp_int' | 'ah' | 'wh' | 'mode';

/** {"what": "i", "below": 0.05, "for_s": 30} or {"what": "mode", "is": "cc"}. null and a
    missing field mean the same. */
export interface Condition {
  what: Quantity;
  above?: number | null;
  below?: number | null;
  is?: 'cc' | 'cv' | null;
  for_s?: number | null;
}

export interface SetStep {
  set: { v?: number | null; i?: number | null; on?: boolean | null };
}
export interface RampStep {
  ramp: { v?: number | null; i?: number | null; rate?: number | null; time_s?: number | null };
}
export interface HoldStep {
  hold: { time_s: number };
}
export interface WaitStep {
  wait_until: Condition & { timeout_s: number; on_timeout?: 'abort' | 'next' | null };
}
export interface RepeatStep {
  repeat: { times: number; steps: Step[] };
}
export interface MeasureStep {
  measure: { settle_s?: number | null; samples?: number | null };
}
export type Step = SetStep | RampStep | HoldStep | WaitStep | RepeatStep | MeasureStep;
export type StepKind = 'set' | 'ramp' | 'hold' | 'wait_until' | 'repeat' | 'measure';

/** A program (format 1). Answers carry it with every default filled in. */
export interface Program {
  format: 1;
  name: string;
  notes?: string | null;
  max_duration_s: number;
  end?: 'off' | 'hold' | null;
  abort_if?: Condition[] | null;
  stop_if?: Condition[] | null;
  steps: Step[];
}

export interface ProgramInfo {
  /** "p3" (saved) or "builtin:soft-start-12v" */
  id: string;
  name: string;
  notes: string | null;
  builtin: boolean;
  /** every step, the ones inside repeats included */
  steps: number;
  max_duration_s: number;
  end: 'off' | 'hold';
  /** measure steps (a program with them makes a result table) */
  measures: number;
  created_utc: Utc;
  /** the stored file's CRC-32, 8 hex digits: a start with an old one is refused (409) */
  revision: string;
}

export interface SoftStartBuilder {
  kind: 'soft_start';
  v: number;
  i: number;
  ramp_s: number;
}
export interface TimedOutputBuilder {
  kind: 'timed_output';
  v: number;
  i: number;
  on_s: number;
}
export interface SweepBuilder {
  kind: 'sweep';
  of: 'v' | 'i';
  from: number;
  to: number;
  step: number;
  /** the other setpoint, fixed: the compliance */
  limit: number;
  settle_s: number;
  samples: number;
  stop_at_compliance: boolean;
  compliance_for_s: number;
  stop_i_above: number | null;
  stop_v_above: number | null;
  stop_p_above: number | null;
  name: string;
}
export type Builder = SoftStartBuilder | TimedOutputBuilder | SweepBuilder;

export interface PowerRequest {
  target_w: number;
  /** "v": adjust V with I set fixed at i_max; "i": adjust I with V set fixed at v_max */
  adjust: 'v' | 'i';
  v_max: number;
  i_max: number;
  /** the first value of the adjusted quantity (null: 0.5 V or 0.1 A) */
  start: number | null;
  /** 0: until stopped */
  duration_s: number;
  /** relative, 0.001 to 0.2 */
  tolerance: number;
  abort_if: Condition[];
  name: string;
}

/** Exactly one of these. `revision` (of the passed check) makes the start refuse a program that
    was changed since (409, with the check of the current version). */
export type RunRequest = ({ program: Program } | { program_id: string; revision?: string } | { builder: Builder } | { power: PowerRequest }) & {
  /** record the run: false (the default) or the choices */
  record?: RecordOptions | false;
};

export interface RunCheck {
  ok: boolean;
  /** sums up, or says why nothing can start */
  message: string;
  /** every validation problem as a sentence ("Step 3 (ramp): ..." or "steps[1].ramp: ...") */
  problems: string[];
  /** the program that would run (a builder's too), or null for constant power */
  program: Program | null;
  max_duration_s: number | null;
  /** result rows the program makes if it runs to its end */
  rows_max: number;
  /** the highest V, I and V × I the run may set */
  envelope: { v_max: number; i_max: number; p_max: number } | null;
  /** the checked program's revision, for a program_id request; null otherwise */
  revision?: string | null;
  /** how long a recording at the chosen rate fits into the space (s) */
  record_estimate_s?: number | null;
  /** a sentence when there is room for less than 10 min, or a recording already runs */
  record_note?: string | null;
}

export type RunOutcome = 'running' | 'finishing' | 'ending' | 'done' | 'aborted';
export type AutoEnd =
  | 'finished'
  | 'stop_condition'
  | 'stop'
  | 'abort_condition'
  | 'wait_timeout'
  | 'max_duration'
  | 'link_lost'
  | 'probe_lost'
  | 'front_panel'
  | 'output_off'
  | 'protection'
  | 'external'
  | 'reboot'
  | 'no_load';

export interface Run {
  /** different for every start (u32); absent from firmware before it */
  id?: number;
  kind: 'program' | 'power';
  name: string;
  /** null for a builder, an inline program, and constant power */
  program_id: string | null;
  outcome: RunOutcome;
  end: AutoEnd | null;
  /** the engine's sentence: where it is, or how it ended */
  text: string;
  started_utc: Utc;
  elapsed_ms: number | null;
  max_duration_s: number | null;
  /** index: the flat step (0-based, reading order); repeat: the enclosing repeats, outermost first */
  step: { index: number; count: number; kind: StepKind; repeat: { pass: number; times: number }[] } | null;
  power: { target_w: number; p_w: number | null; adjust: 'v' | 'i' } | null;
  v_set: number | null;
  i_set: number | null;
  on: boolean | null;
  /** null in an ended run */
  v: number | null;
  i: number | null;
  p: number | null;
  ah: number | null;
  wh: number | null;
  missed_ms: number | null;
  rows: number;
  /** the run ends with the output off ("end": "off", or constant power) */
  end_off: boolean;
}

/** The events of automation (docs/spec/api.md "Events"); DevEvent.name carries them. */
export type AutomationEventName =
  | 'program_started'
  | 'program_step'
  | 'program_info'
  | 'program_warning'
  | 'program_done'
  | 'program_aborted'
  | 'program_off_unconfirmed'
  | 'program_resume_refused'
  | 'power_started'
  | 'power_step'
  | 'power_info'
  | 'power_warning'
  | 'power_done'
  | 'power_aborted'
  | 'power_off_unconfirmed'
  | 'power_resume_refused'
  | 'autooff_fired'
  | 'autooff_warning'
  | 'autooff_unconfirmed'
  | 'autooff_rearmed'
  | 'autooff_not_rearmed';

/** Events shown in the running run itself, not as a toast: measured points and repeat passes. */
export const QUIET_EVENTS: readonly string[] = ['program_step', 'power_step'] satisfies AutomationEventName[];

export interface RunResults {
  columns: string[];
  rows: (number | boolean | null)[][];
  /** id: the run the table belongs to (as Run.id; absent from older firmware) */
  run: { id?: number; name: string; started_utc: Utc };
}

/** At least one; null or missing = not used. */
export interface AutoOffConfig {
  i_below_a?: number | null;
  i_below_for_s?: number | null;
  ah_above?: number | null;
  wh_above?: number | null;
  v_above?: number | null;
  temp_above_c?: number | null;
  at_utc?: string | null;
  on_for_s?: number | null;
}

export type AutoOffState = 'disarmed' | 'armed' | 'watching' | 'paused' | 'off_sent';

export interface AutoOff {
  state: AutoOffState;
  config: AutoOffConfig | null;
  text: string;
  on_since_utc: Utc;
  ah: number | null;
  wh: number | null;
  missed_ms: number | null;
  /** re-armed after a controller reboot (D15), until it fires or is changed */
  rearmed: boolean;
}

// ------------------------------------------------------------------ recording
/* docs/spec/api.md "Recording"; the behaviour is docs/spec/recording.md, the files
   docs/spec/recording-format.md. */

/** What to record with a charge or a run; name null gives the default. */
export interface RecordOptions {
  channels: string[];
  step_s: number;
  name: string | null;
}

export type RecEnd = 'stopped' | 'session_ended' | 'full' | 'max_duration' | 'error' | 'parts';

export interface Recording {
  id: string;
  name: string;
  state: 'recording' | 'done';
  source: 'manual' | 'charge' | 'run';
  /** the battery or program name, or null */
  source_name: string | null;
  channels: Channel[];
  /** 0: every reading */
  step_s: number;
  started_utc: Utc;
  /* The stats and the cover are null until the controller has scanned its recordings after a
     boot: shown as "…", never as 0. */
  /** the parts' lengths; restart gaps do not count */
  duration_s: number | null;
  bytes: number | null;
  parts: number | null;
  gaps: number | null;
  gap_s: number | null;
  bad_records: number | null;
  dropped_readings: number | null;
  markers: number | null;
  end: RecEnd | null;
  text: string;
  max_duration_s: number | null;
  /** only while recording: the time left at this rate */
  left_s: number | null;
  /** 64 means of the first channel; null for gaps; null itself until scanned */
  cover: (number | null)[] | null;
}

/** total, used and free_for_recordings are null before the controller's first measurement. */
export interface RecSpace {
  total: number | null;
  used: number | null;
  reserve: number;
  free_for_recordings: number | null;
  long_history: number;
}

export interface RecordingRequest {
  name: string | null;
  channels: string[];
  step_s: number;
  max_duration_s: number | null;
}

/** state.recording while one runs. */
export interface RecState {
  id: string;
  name: string;
  source: Recording['source'];
  elapsed_s: number;
  bytes: number;
  left_s: number | null;
  step_s: number;
}

export interface RecMarker {
  t_s: number;
  part: number;
  kind: 'note' | 'event';
  level: EventLevel;
  name: string;
  text: string;
}

export interface MinMaxMean {
  min?: (number | null)[];
  max?: (number | null)[];
  mean?: (number | null)[];
}

/** One part of GET /api/recordings/<id>/data, only parts that overlap the range. t0_s is the time
    of the part's first point in this answer, on the recording's time line; point (or bucket) i is
    at t0_s + i × dt_s. Not bucketed "every reading" parts give "t" (from t0_s) and "v". */
export interface RecDataPart {
  k: number;
  t0_s: number;
  start_utc: Utc;
  /** null for an every-reading part that is not bucketed (its points carry t) */
  dt_s: number | null;
  count: number;
  bucketed: boolean;
  t?: number[];
  ch: Record<string, MinMaxMean & { v?: (number | null)[] }>;
}

export interface RecData {
  parts: RecDataPart[];
  markers: RecMarker[];
}

export interface LongHistory {
  tier: 'fine' | 'coarse';
  t0_utc: string;
  dt_s: number;
  count: number;
  ch: Record<string, MinMaxMean>;
}

export interface CsvChoices {
  delimiter: 'comma' | 'semicolon' | 'tab';
  decimal: 'point' | 'comma';
  time: 'utc' | 'local' | 'seconds';
  values: 'mean' | 'all';
  markers: boolean;
  bom: boolean;
}

// ------------------------------------------------------------------ instrument interfaces
/** off: the port is closed; read: everything can be read, only output off and STOP are
    accepted; control: also setpoints, output, presets, protection, settings and the clock. */
export type IfMode = 'off' | 'read' | 'control';
export type IfName = 'scpi' | 'modbus_tcp' | 'rtu_bridge';

export interface RemoteClient {
  address: string;
  /** when it connected, in ms since boot (always known) */
  since_ms: number;
  /** when it connected; null while the controller's clock is not set */
  since_utc: Utc;
  /** SCPI only: the raw socket or VXI-11 */
  via?: 'socket' | 'vxi11';
}

/** PUT /api/interfaces: any part of it. */
export interface InterfacesConfig {
  scpi?: { mode?: IfMode; vxi11?: boolean };
  modbus_tcp?: { mode?: IfMode };
  rtu_bridge?: { mode?: IfMode };
  /** IPv4 addresses or networks in CIDR form, at most 8; empty means any client */
  allow?: string[];
}

/** GET /api/interfaces: the settings and what is live. */
export interface Interfaces {
  scpi: { mode: IfMode; vxi11: boolean; port: number; vxi11_port: number; clients: RemoteClient[] };
  modbus_tcp: { mode: IfMode; port: number; clients: RemoteClient[] };
  rtu_bridge: { mode: IfMode; port: number; clients: RemoteClient[] };
  allow: string[];
  /** SCPI errors and refused Modbus requests since the controller started */
  errors: number;
}

/** Connections come and go with every script run: they are in the events list, not toasts. */
export const REMOTE_QUIET_EVENTS: readonly string[] = ['remote_connected', 'remote_disconnected'];

// ------------------------------------------------------------------ MQTT
/** off: MQTT is off; waiting: for the Wi-Fi; connecting; connected; error: the last try failed
    (text says why and when it tries again). */
export type MqttConnState = 'off' | 'waiting' | 'connecting' | 'connected' | 'error';

/** GET /api/mqtt: the settings (no secrets) and the connection. */
export interface Mqtt {
  enabled: boolean;
  /** "mqtt://host[:port]" or "mqtts://host[:port]"; "" when not set */
  broker: string;
  user: string;
  password_set: boolean;
  /** the broker's own CA certificate is set (else the built-in CA bundle is used for mqtts) */
  ca_set: boolean;
  /** the topic root in force */
  root: string;
  root_default: string;
  /** the Home Assistant discovery prefix in force */
  prefix: string;
  discovery: boolean;
  commands: boolean;
  client_id: string;
  device_id: string;
  status: { state: MqttConnState; text: string; since_ms: number | null };
  counts: { published: number; commands: number; refused: number; connects: number };
}

/** PUT /api/mqtt: any part. A password or certificate of "" removes it; leaving it out keeps it.
    A root or prefix of "" goes back to the default. */
export interface MqttConfig {
  enabled?: boolean;
  broker?: string;
  user?: string;
  password?: string;
  ca?: string;
  root?: string;
  prefix?: string;
  discovery?: boolean;
  commands?: boolean;
}

// ------------------------------------------------------------------ Benchlink
/** off: Benchlink is off; waiting: for the Wi-Fi; connecting; connected; error: the last try failed. */
export type BenchlinkConnState = 'off' | 'waiting' | 'connecting' | 'connected' | 'error';

/** GET /api/benchlink: the settings (no key) and the connection. */
export interface Benchlink {
  enabled: boolean;
  /** "wss://host[:port][/path]"; "" when not set */
  hub: string;
  device_id: string;
  key_set: boolean;
  /** seconds without Benchlink after which the output is switched off, or null: it goes on */
  off_after_s: number | null;
  status: { state: BenchlinkConnState; text: string; since_ms: number | null; connects: number };
  /** the last pairing since the start (absent before 0.1.8). again: the same link or code still works */
  pair?: { state: 'none' | 'running' | 'done' | 'failed'; text: string; again: boolean };
}

/** POST /api/benchlink/pair: a link brings its own address, a code of 8 digits needs one. */
export type BenchlinkPair = { link: string } | { code: string; hub: string };

/** PUT /api/benchlink: any part. A new address or device ID drops the stored key. */
export interface BenchlinkConfig {
  enabled?: boolean;
  hub?: string;
  device_id?: string;
  key?: string;
  off_after_s?: number | null;
}

// ------------------------------------------------------------------ notifications
export type NotifyTestState = 'none' | 'waiting' | 'delivered' | 'failed';

/** A channel's counts since the controller started, and its test. */
export interface NotifyCounts {
  sent: number;
  /** in the queue now */
  waiting: number;
  /** given up (10 min of failures) or pushed out of a full queue */
  dropped: number;
  /** events folded into an "N more events" message by the rate limit (6 a minute) */
  folded: number;
  test: NotifyTestState;
  test_error: string | null;
  /** the last failed try, null after a delivery */
  last_error: string | null;
}

export interface NotifyEvent {
  name: string;
  title: string;
  level: EventLevel;
  /** sent unless the owner chose otherwise */
  default: boolean;
  /** sent now */
  on: boolean;
}

/** GET /api/notify. */
export interface Notify {
  /** topic: null without admin (anyone who knows a topic on ntfy.sh can read it); topic_set says
      whether one is set */
  ntfy: { on: boolean; server: string; topic: string | null; topic_set: boolean; token_set: boolean } & NotifyCounts;
  /** url: null without admin (a Home Assistant webhook id is its only key); url_set says whether
      one is set */
  webhook: { on: boolean; url: string | null; url_set: boolean; secret_set: boolean } & NotifyCounts;
  /** the MQTT event topic carries every event while MQTT is on */
  mqtt: { enabled: boolean; connected: boolean; topic: string };
  events: NotifyEvent[];
  /** the name the messages carry: "RD6024 (1a2b3c)" */
  device: string;
}

/** PUT /api/notify: any part. A token or secret of "" removes it; leaving it out keeps it.
    events: true or false per event name; null goes back to the default. */
export interface NotifyConfig {
  ntfy?: { on?: boolean; server?: string; topic?: string; token?: string };
  webhook?: { on?: boolean; url?: string; secret?: string };
  events?: Record<string, boolean | null>;
}
