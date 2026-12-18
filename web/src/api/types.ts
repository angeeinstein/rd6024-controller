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
  default_pin: boolean;
  default_ap_password: boolean;
}

export interface Status {
  t_ms: number;
  utc: Utc;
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

export interface SimRequest {
  enabled: boolean;
  model?: string;
  load_ohms?: number;
}
