/* The app's live state: the heartbeat (/api/status), the supply state and events (WebSocket),
   the connection. Components read it with useApp(selector). */
import { create } from 'zustand';
import type { AutoOff, Channel, Charge, DevEvent, MqttState, RecState, RemoteCount, Run, Status, SupplyState } from '../api/types';

/** The connection dot turns "offline" after this long without a good heartbeat (VibraShock). */
export const OFFLINE_AFTER_MS = 3500;
const MAX_EVENTS = 200;

export interface AppStore {
  status: Status | null;
  /** performance.now() of the last good heartbeat, 0 before the first */
  lastOk: number;
  online: boolean;
  supply: SupplyState | null;
  channels: Channel[];
  /** newest first */
  events: DevEvent[];
  wsOpen: boolean;
  /** the UI hash of the first heartbeat: when it changes, the firmware (and UI) was updated */
  uiHash: string | null;
  /** a firmware update or reboot is in progress: the heartbeat does not reload the page */
  rebooting: boolean;
}

export const useApp = create<AppStore>(() => ({
  status: null,
  lastOk: 0,
  online: false,
  supply: null,
  channels: [],
  events: [],
  wsOpen: false,
  uiHash: null,
  rebooting: false,
}));

type EventListener = (e: DevEvent, fresh: boolean) => void;
const eventListeners = new Set<EventListener>();
/** Called for every new event (not for the ones in a snapshot). */
export function onDeviceEvent(f: EventListener): () => void {
  eventListeners.add(f);
  return () => eventListeners.delete(f);
}

/** Result of a heartbeat for the caller: reload the page when the UI changed. */
export function applyStatus(s: Status, at: number): { reload: boolean } {
  const st = useApp.getState();
  const prev = st.supply;
  const supply: SupplyState | null = prev
    ? {
        ...prev,
        out: s.out,
        psu: s.psu,
        owner: s.owner,
        stop_latched: s.stop_latched,
        local: s.local,
        ...(s.charge !== undefined ? { charge: s.charge } : {}),
        ...(s.run !== undefined ? { run: s.run } : {}),
        ...(s.auto_off !== undefined ? { auto_off: s.auto_off } : {}),
        ...(s.recording !== undefined ? { recording: s.recording } : {}),
        ...(s.remote !== undefined ? { remote: s.remote } : {}),
        ...(s.mqtt !== undefined ? { mqtt: s.mqtt } : {}),
        ...(s.benchlink !== undefined ? { benchlink: s.benchlink } : {}),
      }
    : null;
  const uiHash = st.uiHash ?? s.fw.ui_hash;
  useApp.setState({ status: s, lastOk: at, online: true, supply, uiHash });
  return { reload: !st.rebooting && st.uiHash !== null && s.fw.ui_hash !== st.uiHash };
}

/** The heartbeat failed or is late: offline after OFFLINE_AFTER_MS. */
export function checkOnline(now: number): void {
  const st = useApp.getState();
  const online = st.lastOk > 0 && now - st.lastOk < OFFLINE_AFTER_MS;
  if (online !== st.online) useApp.setState({ online });
}

/** A snapshot (sent on every WebSocket connection) is the device's own current list of events,
    so it replaces the cached list rather than being merged into it. Event ids start again at 1
    after the controller restarts (and a restart always ends the WebSocket); merging by id would
    then take new events, alarms included, for old ones and drop them. Older entries of earlier
    connections were only shown; GET /api/events fetches more. */
export function applySnapshot(state: SupplyState, channels: Channel[], events: DevEvent[]): void {
  const fresh = [...events].sort((a, b) => b.id - a.id);
  const cached = useApp.getState().events;
  useApp.setState({ supply: state, channels, events: fresh.slice(0, MAX_EVENTS) });
  // A snapshot can also be a resync after the device skipped messages to this page (it was
  // behind): events newer than any it had seen are announced, so a skipped alarm still shows its
  // toast. Not on the first snapshot (nothing seen yet: no toast flood on page load).
  if (cached.length > 0) {
    const seenMax = Math.max(...cached.map((e) => e.id));
    for (const e of fresh.filter((x) => x.id > seenMax).reverse()) {
      for (const f of eventListeners) f(e, true);
    }
  }
}

/** Forget the cached events (the controller restarted: its event ids start again). */
export function clearEvents(): void {
  useApp.setState({ events: [] });
}

export function applyState(state: SupplyState): void {
  useApp.setState({ supply: state });
}

export function addEvent(e: DevEvent): void {
  const evs = useApp.getState().events;
  if (evs.some((x) => x.id === e.id)) return;
  useApp.setState({ events: [e, ...evs].slice(0, MAX_EVENTS) });
  for (const f of eventListeners) f(e, true);
}

export function setWsOpen(open: boolean): void {
  if (useApp.getState().wsOpen !== open) useApp.setState({ wsOpen: open });
}

export function setRebooting(on: boolean): void {
  useApp.setState({ rebooting: on });
}

/** The charge session as the page knows it: the WebSocket state when there is one (its null
    wins over a heartbeat copy up to 1 s old), else the heartbeat's. */
export function selectCharge(s: Pick<AppStore, 'supply' | 'status'>): Charge | null {
  return s.supply ? (s.supply.charge ?? null) : (s.status?.charge ?? null);
}

/** The running program or constant power, as for the charge: the WebSocket state wins over the
    heartbeat copy. */
export function selectRun(s: Pick<AppStore, 'supply' | 'status'>): Run | null {
  return s.supply ? (s.supply.run ?? null) : (s.status?.run ?? null);
}

/** The running recording (state.recording), as for the run: the WebSocket state wins. */
export function selectRecording(s: Pick<AppStore, 'supply' | 'status'>): RecState | null {
  return s.supply ? (s.supply.recording ?? null) : (s.status?.recording ?? null);
}

/** The auto-off watcher; null when the firmware has none (or nothing was received yet). */
export function selectAutoOff(s: Pick<AppStore, 'supply' | 'status'>): AutoOff | null {
  return s.supply ? (s.supply.auto_off ?? null) : (s.status?.auto_off ?? null);
}

/** The clients of the instrument interfaces, as for the run: the WebSocket state wins; null when
    the firmware has none (or nothing was received yet). */
export function selectRemote(s: Pick<AppStore, 'supply' | 'status'>): RemoteCount | null {
  return s.supply ? (s.supply.remote ?? null) : (s.status?.remote ?? null);
}

/** MQTT on and connected, as for the run: the WebSocket state wins; null when the firmware has
    no MQTT (or nothing was received yet). */
export function selectMqtt(s: Pick<AppStore, 'supply' | 'status'>): MqttState | null {
  return s.supply ? (s.supply.mqtt ?? null) : (s.status?.mqtt ?? null);
}

/** Benchlink on and connected, as for MQTT. */
export function selectBenchlink(s: Pick<AppStore, 'supply' | 'status'>): MqttState | null {
  return s.supply ? (s.supply.benchlink ?? null) : (s.status?.benchlink ?? null);
}

/** The values on screen are not current: offline, the supply link is not ok, or Local mode. */
export function isStale(s: Pick<AppStore, 'online' | 'supply' | 'status'>): boolean {
  if (!s.online) return true;
  const link = s.supply?.psu.link ?? s.status?.psu.link;
  return link !== 'ok';
}
