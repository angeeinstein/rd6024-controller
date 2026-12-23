/* REST client. Every error the device sends is a plain sentence ({"error": "..."}) that the UI
   shows as it is (spec: Errors). Network failures get a sentence of their own. */
import type {
  AdminUnlock,
  AutoOff,
  AutoOffConfig,
  Battery,
  BatteryInput,
  Benchlink,
  BenchlinkConfig,
  BenchlinkPair,
  Charge,
  ChargeCheck,
  ChargeRequest,
  ChargeSession,
  DevEvent,
  Health,
  History,
  Info,
  Interfaces,
  InterfacesConfig,
  Mqtt,
  MqttConfig,
  Notify,
  NotifyConfig,
  InputSettings,
  LimitsInfo,
  NetworkAdd,
  OtaCheck,
  OtaStatus,
  OutputRequest,
  PresetWrite,
  Profile,
  Program,
  ProgramInfo,
  LongHistory,
  RecData,
  RecMarker,
  RecSpace,
  Recording,
  RecordingRequest,
  Run,
  RunCheck,
  RunRequest,
  RunResults,
  ScanAnswer,
  SimRequest,
  Status,
  Supply,
  SupplySettings,
  SupplyState,
  WifiInfo,
  WifiSettings,
} from './types';

export class ApiError extends Error {
  /** HTTP status, or 0 when the device did not answer */
  readonly status: number;
  /** the parsed body of the answer (e.g. the refused check of POST /api/charge/start) */
  readonly data: unknown;
  constructor(status: number, message: string, data: unknown = null) {
    super(message);
    this.name = 'ApiError';
    this.status = status;
    this.data = data;
  }
  /** 401: the admin PIN is needed */
  get needsAdmin(): boolean {
    return this.status === 401;
  }
}

/** Every request that changes something carries this header (spec: against requests from other
    web sites). A page on another site cannot add it without a CORS preflight, which the device
    never approves. */
export const CSRF_HEADER = 'X-RD6024';

export const NO_ANSWER = 'The controller did not answer. Check the Wi-Fi connection and try again.';

export function errorMessage(e: unknown): string {
  if (e instanceof ApiError) return e.message;
  if (e instanceof Error && e.name === 'AbortError') return NO_ANSWER;
  if (e instanceof Error) return e.message || NO_ANSWER;
  return String(e);
}

/** A sentence for an HTTP status without a usable body. */
function fallbackText(status: number): string {
  if (status === 401) return 'This needs the admin PIN.';
  if (status === 404) return 'The controller does not know this request. Its firmware may be older than this page.';
  if (status === 409) return 'Not possible right now.';
  if (status === 429) return 'Too many wrong PINs. Wait a while and try again.';
  if (status === 403) return 'The controller refused this request: it must come from the controller’s own web page.';
  if (status === 421) return 'The controller refused this request because of the address used to open the page. Open it by its IP address or its .local name.';
  if (status === 502) return 'The controller could not reach the internet (GitHub). Check its Wi-Fi connection.';
  if (status === 422) return 'The value was refused.';
  if (status >= 500) return `The controller had a problem (HTTP ${status}). Try again.`;
  return `The request failed (HTTP ${status}).`;
}

export interface RequestOpts {
  body?: unknown;
  /** a raw body (a firmware file); sent as application/octet-stream */
  raw?: Blob | ArrayBuffer;
  timeoutMs?: number;
  signal?: AbortSignal;
}

type FetchFn = typeof fetch;
let fetchFn: FetchFn = (...a) => fetch(...a);
/** Tests replace fetch. */
export function setFetch(f: FetchFn): void {
  fetchFn = f;
}

export async function request<T>(method: string, path: string, o: RequestOpts = {}): Promise<T> {
  const ctl = new AbortController();
  const timer = setTimeout(() => ctl.abort(), o.timeoutMs ?? 8000);
  const abort = () => ctl.abort();
  o.signal?.addEventListener('abort', abort);
  let res: Response;
  let text: string;
  try {
    const headers: Record<string, string> = method === 'GET' || method === 'HEAD' ? {} : { [CSRF_HEADER]: '1' };
    let body: BodyInit | undefined;
    if (o.raw !== undefined) {
      headers['Content-Type'] = 'application/octet-stream';
      body = o.raw;
    } else if (o.body !== undefined) {
      headers['Content-Type'] = 'application/json';
      body = JSON.stringify(o.body);
    }
    res = await fetchFn(path, { method, headers, body, signal: ctl.signal, cache: 'no-store', credentials: 'same-origin' });
    // The body is read inside the timeout too: a connection can stall after the headers, and a
    // pending heartbeat would otherwise block every later one.
    text = await res.text();
  } catch (e) {
    if (o.signal?.aborted) throw e;
    throw new ApiError(0, NO_ANSWER);
  } finally {
    clearTimeout(timer);
    o.signal?.removeEventListener('abort', abort);
  }
  let data: unknown = null;
  if (text) {
    try {
      data = JSON.parse(text);
    } catch {
      data = null;
    }
  }
  if (!res.ok) {
    const msg = data && typeof data === 'object' && typeof (data as { error?: unknown }).error === 'string' ? (data as { error: string }).error : fallbackText(res.status);
    throw new ApiError(res.status, msg, data);
  }
  return data as T;
}

const get = <T>(p: string, o?: RequestOpts) => request<T>('GET', p, o);
const post = <T>(p: string, body?: unknown, o?: RequestOpts) => request<T>('POST', p, { ...o, body });
const put = <T>(p: string, body?: unknown, o?: RequestOpts) => request<T>('PUT', p, { ...o, body });
const del = <T>(p: string, o?: RequestOpts) => request<T>('DELETE', p, o);

/** The device API (docs/spec/api.md), one function per endpoint. */
export const api = {
  status: (signal?: AbortSignal) => get<Status>('/api/status', { timeoutMs: 3000, signal }),
  history: (sinceMs: number, channels: string[], maxPoints: number) =>
    get<History>(`/api/history?since_ms=${Math.max(0, Math.floor(sinceMs))}&channels=${channels.map(encodeURIComponent).join(',')}&max_points=${Math.max(1, Math.floor(maxPoints))}`),

  output: (r: OutputRequest) => post<{ state: SupplyState }>('/api/output', r),
  stop: () => post<unknown>('/api/stop', undefined, { timeoutMs: 3000 }),
  stopRelease: () => post<unknown>('/api/stop/release'),
  local: (on: boolean) => post<unknown>('/api/local', { on }),
  protectionReset: () => post<unknown>('/api/protection/reset'),
  protection: (p: { ovp?: number; ocp?: number }) => put<{ state?: SupplyState } | null>('/api/protection', p),

  supply: () => get<Supply>('/api/supply'),
  supplySettings: (s: SupplySettings) => put<unknown>('/api/supply/settings', s),
  presetWrite: (n: number, p: PresetWrite) => put<unknown>(`/api/supply/presets/${n}`, p),
  presetRecall: (n: number) => post<unknown>(`/api/supply/presets/${n}/recall`),
  /** `zone` and `tz` (lib/zone.ts) together */
  clock: (c: { zone?: string; tz?: string; auto?: boolean }) => put<unknown>('/api/supply/clock', c),
  clockSync: () => post<unknown>('/api/supply/clock/sync'),

  limits: () => get<LimitsInfo>('/api/limits'),
  limitsWrite: (l: { v_max?: number | null; i_max?: number | null; p_max?: number | null; input?: Partial<InputSettings> }) => put<LimitsInfo | null>('/api/limits', l),
  adminUnlock: (pin: string) => post<AdminUnlock>('/api/admin/unlock', { pin }),
  adminLock: () => post<unknown>('/api/admin/lock'),
  adminPin: (oldPin: string, newPin: string) => post<unknown>('/api/admin/pin', { old: oldPin, new: newPin }),
  /** D17: switches the PIN off, or on with a new PIN; needs admin (the PIN while it is on) */
  adminRequired: (on: boolean, pin?: string) => post<{ pin_required: boolean; admin: boolean }>('/api/admin/required', on ? { on, pin } : { on }),

  wifi: () => get<WifiInfo>('/api/wifi'),
  wifiScanStart: () => post<unknown>('/api/wifi/scan'),
  wifiScanResults: () => get<ScanAnswer | null>('/api/wifi/scan'),
  wifiConnect: (ssid: string) => post<unknown>(`/api/wifi/networks/${encodeURIComponent(ssid)}/connect`, undefined, { timeoutMs: 15000 }),
  wifiSettings: (w: WifiSettings) => put<unknown>('/api/wifi/settings', w),
  wifiAdd: (n: NetworkAdd) => post<unknown>('/api/wifi/networks', n, { timeoutMs: 15000 }),
  wifiDelete: (ssid: string) => del<unknown>(`/api/wifi/networks/${encodeURIComponent(ssid)}`),

  info: () => get<Info>('/api/info'),
  /** starts a check of GitHub Releases in the background (202) */
  otaCheckStart: () => post<unknown>('/api/ota/check'),
  /** the last check; state "checking" while it runs */
  otaCheck: () => get<OtaCheck>('/api/ota/check'),
  /** whether checks and installs also take pre-releases (admin) */
  otaSettings: (s: { prereleases: boolean }) => put<{ prereleases: boolean }>('/api/ota/settings', s),
  otaInstall: (version: string) => post<unknown>('/api/ota/install', { version }),
  otaStatus: () => get<OtaStatus>('/api/ota/status'),
  health: () => get<Health>('/api/health'),
  time: (unixMs: number) => post<unknown>('/api/time', { unix_ms: Math.round(unixMs) }),
  reboot: () => post<unknown>('/api/system/reboot'),
  config: () => get<unknown>('/api/config'),
  configRestore: (cfg: unknown) => put<unknown>('/api/config', cfg, { timeoutMs: 15000 }),
  events: (limit = 100) => get<DevEvent[]>(`/api/events?limit=${limit}`),
  sim: (r: SimRequest) => post<unknown>('/api/sim', r),

  chargeProfiles: () => get<{ profiles: Profile[] }>('/api/charge/profiles'),
  batteries: () => get<{ batteries: Battery[] }>('/api/batteries'),
  batteryAdd: (b: BatteryInput) => post<{ battery: Battery }>('/api/batteries', b),
  batteryUpdate: (id: string, b: Partial<BatteryInput>) => put<{ battery: Battery }>(`/api/batteries/${encodeURIComponent(id)}`, b),
  batteryDelete: (id: string) => del<unknown>(`/api/batteries/${encodeURIComponent(id)}`),
  batterySessions: (id: string) => get<{ sessions: ChargeSession[] }>(`/api/batteries/${encodeURIComponent(id)}/sessions`),
  /** the running session, or the last one since boot */
  charge: () => get<{ charge: Charge | null }>('/api/charge'),
  /** the firmware waits up to 2 s for a fresh battery reading */
  chargeCheck: (r: ChargeRequest) => post<{ check: ChargeCheck }>('/api/charge/check', r, { timeoutMs: 10000 }),
  /** a refused check answers 422 with {"error", "check"} (ApiError.data) */
  chargeStart: (r: ChargeRequest) => post<{ charge: Charge; recording?: string | null; record_note?: string | null }>('/api/charge/start', r, { timeoutMs: 10000 }),
  /** always accepted, like STOP but without the latch */
  chargeStop: () => post<{ charge: Charge | null }>('/api/charge/stop', undefined, { timeoutMs: 3000 }),

  /** built-in examples first, then the saved ones in creation order */
  programs: () => get<{ programs: ProgramInfo[] }>('/api/programs'),
  program: (id: string) => get<{ program: Program; info: ProgramInfo }>(`/api/programs/${encodeURIComponent(id)}`),
  /** 422 {"error", "problems"} when it does not validate (ApiError.data) */
  programAdd: (p: Program) => post<{ info: ProgramInfo }>('/api/programs', p),
  programSave: (id: string, p: Program) => put<{ info: ProgramInfo }>(`/api/programs/${encodeURIComponent(id)}`, p),
  programDelete: (id: string) => del<unknown>(`/api/programs/${encodeURIComponent(id)}`),
  /** the running run, or the last one since boot */
  run: () => get<{ run: Run | null }>('/api/run'),
  /** 200 also when check.ok is false; 409 when nothing could start now */
  runCheck: (r: RunRequest) => post<{ check: RunCheck }>('/api/run/check', r, { timeoutMs: 10000 }),
  /** a refused check answers 422 with {"error", "check"} (ApiError.data) */
  runStart: (r: RunRequest) => post<{ run: Run; recording?: string | null; record_note?: string | null }>('/api/run/start', r, { timeoutMs: 10000 }),
  /** always accepted, like STOP but without the latch */
  runStop: () => post<{ run: Run | null }>('/api/run/stop', undefined, { timeoutMs: 3000 }),
  runResults: () => get<RunResults>('/api/run/results'),
  /** the program the running or last run executes, as it runs; 404 for constant power or none */
  runProgram: () => get<{ run_id: number; program: Program }>('/api/run/program'),
  recordings: () => get<{ recordings: Recording[]; running: string | null; space: RecSpace }>('/api/recordings'),
  recording: (id: string) => get<{ recording: Recording }>(`/api/recordings/${encodeURIComponent(id)}`),
  // start, stop, note and rename go through the recorder's worker on the controller: they may
  // take a moment, so they wait up to 12 s
  recordingRename: (id: string, name: string) => request<{ recording: Recording }>('PATCH', `/api/recordings/${encodeURIComponent(id)}`, { body: { name }, timeoutMs: 12000 }),
  recordingDelete: (id: string) => del<unknown>(`/api/recordings/${encodeURIComponent(id)}`),
  recordingStart: (r: RecordingRequest) => post<{ recording: Recording }>('/api/recordings/start', r, { timeoutMs: 12000 }),
  /** always accepted */
  recordingStop: () => post<{ recording: Recording | null }>('/api/recordings/stop', undefined, { timeoutMs: 12000 }),
  recordingData: (id: string, fromS: number | null, toS: number | null, maxPoints: number, channels?: string[], signal?: AbortSignal) => {
    const q = new URLSearchParams();
    if (fromS !== null) q.set('from_s', String(Math.max(0, Math.floor(fromS * 1000) / 1000)));
    if (toS !== null) q.set('to_s', String(Math.ceil(toS * 1000) / 1000));
    if (channels?.length) q.set('channels', channels.join(','));
    q.set('max_points', String(Math.min(5000, Math.max(10, Math.round(maxPoints)))));
    return get<RecData>(`/api/recordings/${encodeURIComponent(id)}/data?${q.toString()}`, { timeoutMs: 15000, signal });
  },
  recordingMarkers: (id: string) => get<{ markers: RecMarker[] }>(`/api/recordings/${encodeURIComponent(id)}/markers`),
  /** without t_s: a note now, only while it records */
  recordingNote: (id: string, text: string, tS?: number) => post<unknown>(`/api/recordings/${encodeURIComponent(id)}/markers`, tS === undefined ? { text } : { text, t_s: tS }, { timeoutMs: 12000 }),
  /** 409 "The clock is not set." */
  historyLong: (fromUtc: string, toUtc: string, maxPoints: number) =>
    get<LongHistory>(`/api/history/long?from_utc=${encodeURIComponent(fromUtc)}&to_utc=${encodeURIComponent(toUtc)}&max_points=${Math.max(10, Math.round(maxPoints))}`, { timeoutMs: 15000 }),
  /** SCPI, Modbus TCP and the RTU bridge: the settings and the connected clients */
  interfaces: () => get<{ interfaces: Interfaces }>('/api/interfaces'),
  /** any part of the settings; admin (401), 422 with a sentence for a bad mode or address */
  interfacesWrite: (c: InterfacesConfig) => put<{ interfaces: Interfaces }>('/api/interfaces', c),
  /** MQTT and Home Assistant: the settings (no secrets) and the connection */
  mqtt: () => get<{ mqtt: Mqtt }>('/api/mqtt'),
  /** any part of the settings; admin (401), 422 with a sentence */
  mqttWrite: (c: MqttConfig) => put<{ mqtt: Mqtt }>('/api/mqtt', c),
  /** Benchlink: the settings (no key) and the connection */
  benchlink: () => get<{ benchlink: Benchlink }>('/api/benchlink'),
  /** any part of the settings; admin (401), 422 with a sentence */
  benchlinkWrite: (c: BenchlinkConfig) => put<{ benchlink: Benchlink }>('/api/benchlink', c),
  /** starts pairing (202); benchlink.pair says how it goes */
  benchlinkPair: (p: BenchlinkPair) => post<{ benchlink: Benchlink }>('/api/benchlink/pair', p),
  /** notifications: the channels, their counts and tests, every event */
  notify: () => get<{ notify: Notify }>('/api/notify'),
  /** any part of the settings; admin (401), 422 with a sentence */
  notifyWrite: (c: NotifyConfig) => put<{ notify: Notify }>('/api/notify', c),
  /** a test through every channel that is on; admin; 409 when none is on */
  notifyTest: () => post<{ notify: Notify }>('/api/notify/test'),
  autoOff: () => get<{ auto_off: AutoOff }>('/api/auto_off'),
  autoOffArm: (c: AutoOffConfig) => put<{ auto_off: AutoOff }>('/api/auto_off', c),
  autoOffDisarm: () => del<{ auto_off?: AutoOff } | null>('/api/auto_off'),
};

/** The result table of the running or last run as a CSV file (the controller names it). */
export const RESULTS_CSV_URL = '/api/run/results.csv';

/** Uploads a firmware file with progress (fetch has no upload progress; XHR has). */
export function uploadFirmware(file: Blob, onProgress: (f: number) => void): Promise<void> {
  return new Promise((resolve, reject) => {
    const xhr = new XMLHttpRequest();
    xhr.open('POST', '/api/ota/upload');
    xhr.setRequestHeader('Content-Type', 'application/octet-stream');
    xhr.setRequestHeader(CSRF_HEADER, '1');
    xhr.upload.onprogress = (e) => {
      if (e.lengthComputable && e.total > 0) onProgress(e.loaded / e.total);
    };
    let done = false;
    let early: ReturnType<typeof setTimeout> | undefined;
    const fail = (status: number, text: string) => {
      if (done) return;
      done = true;
      clearTimeout(early);
      let msg = status === 0 ? 'The upload was interrupted. Check the Wi-Fi connection and try again.' : fallbackText(status);
      try {
        const d = JSON.parse(text) as { error?: unknown };
        if (typeof d.error === 'string') msg = d.error;
      } catch {
        /* keep the fallback */
      }
      reject(new ApiError(status, msg));
    };
    xhr.onload = () => {
      if (xhr.status >= 200 && xhr.status < 300) {
        if (!done) resolve();
        done = true;
        return;
      }
      fail(xhr.status, xhr.responseText);
    };
    // The device refuses (401, 409) before it reads the file. Show that at once instead of
    // after the whole upload: when the refusal has arrived, stop sending.
    xhr.onreadystatechange = () => {
      if (xhr.readyState >= 2 && xhr.status >= 400 && !early) {
        early = setTimeout(() => {
          const status = xhr.status;
          const text = xhr.readyState >= 3 ? xhr.responseText : '';
          xhr.abort();
          fail(status, text);
        }, 300);
      }
    };
    xhr.onerror = () => {
      if (xhr.status >= 400) fail(xhr.status, xhr.responseText);
      else fail(0, '');
    };
    xhr.send(file);
  });
}
