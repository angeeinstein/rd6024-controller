/* The Battery screen's data: the built-in profiles, the battery library, the session history per
   battery, and the last session since boot (GET /api/charge). The running session itself is
   live: state.charge over the WebSocket and /api/status (store/app.ts). When it ends, state.charge
   becomes null, so the ended session (done or aborted, with its reason) is fetched once. */
import { create } from 'zustand';
import { api, ApiError, errorMessage } from '../api/client';
import type { Battery, Charge, ChargeSession, Profile } from '../api/types';
import { onDeviceEvent, useApp } from './app';

/** sessionStorage: the ended session put away with Close (it stays away after a reload) */
const DISMISSED_KEY = 'rd6024.chargeDismissed';
function readDismissed(): string | null {
  try {
    return typeof sessionStorage === 'undefined' ? null : sessionStorage.getItem(DISMISSED_KEY);
  } catch {
    return null;
  }
}

export interface BatteryStore {
  profiles: Profile[] | null;
  profilesError: string | null;
  batteries: Battery[] | null;
  batteriesError: string | null;
  /** the library answered 503: the controller's storage is not available */
  libraryDown: boolean;
  /** the battery whose details are shown */
  selected: string | null;
  /** GET /api/charge: the running session or the last one since boot */
  last: Charge | null;
  /** the ended session was put away by the user ("Close"); keyed by its start */
  dismissed: string | null;
  sessions: Record<string, { list: ChargeSession[] | null; error: string | null }>;
}

export const useBattery = create<BatteryStore>(() => ({
  profiles: null,
  profilesError: null,
  batteries: null,
  batteriesError: null,
  libraryDown: false,
  selected: null,
  last: null,
  dismissed: readDismissed(),
  sessions: {},
}));

/** A key that tells sessions apart: the battery and the start time. */
export function sessionKey(c: Pick<Charge, 'battery' | 'started_utc' | 'elapsed_ms'> | null): string {
  if (!c) return '';
  return `${c.battery.id}@${c.started_utc ?? 'no-clock'}`;
}

export async function loadProfiles(): Promise<void> {
  try {
    const r = await api.chargeProfiles();
    useBattery.setState({ profiles: r.profiles, profilesError: null });
  } catch (e) {
    useBattery.setState({ profilesError: errorMessage(e) });
  }
}

export async function loadBatteries(): Promise<void> {
  try {
    const r = await api.batteries();
    const st = useBattery.getState();
    const sel = st.selected && r.batteries.some((b) => b.id === st.selected) ? st.selected : (r.batteries[0]?.id ?? null);
    useBattery.setState({ batteries: r.batteries, batteriesError: null, libraryDown: false, selected: sel });
  } catch (e) {
    useBattery.setState({ batteriesError: errorMessage(e), libraryDown: e instanceof ApiError && e.status === 503 });
  }
}

/** Waits before the next try of GET /api/charge: 1, 2, 4 … s, at most 30 s. */
export function retryDelayMs(attempt: number): number {
  return Math.min(30_000, 1000 * 2 ** attempt);
}

let lastGen = 0;
/** GET /api/charge. A failure is tried again with a growing pause while a just-ended session
    still waits for its result (shown as "ending" meanwhile). */
export async function loadLast(attempt = 0): Promise<void> {
  const gen = attempt === 0 ? ++lastGen : lastGen;
  try {
    const r = await api.charge();
    if (gen === lastGen) useBattery.setState({ last: r.charge });
  } catch {
    if (gen !== lastGen) return;
    const waiting = useBattery.getState().last?.outcome === 'running';
    if (waiting && attempt < 12) setTimeout(() => void loadLast(attempt + 1), retryDelayMs(attempt));
  }
}

export async function loadSessions(id: string): Promise<void> {
  const cur = useBattery.getState().sessions[id];
  useBattery.setState((s) => ({ sessions: { ...s.sessions, [id]: { list: cur?.list ?? null, error: null } } }));
  try {
    const r = await api.batterySessions(id);
    useBattery.setState((s) => ({ sessions: { ...s.sessions, [id]: { list: r.sessions, error: null } } }));
  } catch (e) {
    useBattery.setState((s) => ({ sessions: { ...s.sessions, [id]: { list: cur?.list ?? null, error: errorMessage(e) } } }));
  }
}

export function selectBattery(id: string | null): void {
  useBattery.setState({ selected: id });
}

/** Puts the ended session away (the screen shows the library again), also after a reload. */
export function dismissLast(): void {
  const key = sessionKey(useBattery.getState().last);
  useBattery.setState({ dismissed: key });
  try {
    sessionStorage.setItem(DISMISSED_KEY, key);
  } catch {
    /* private mode: only for this page */
  }
}

/** The session to show: the live one while it runs, else the last ended one (not dismissed). */
export function shownCharge(live: Charge | null | undefined, st: Pick<BatteryStore, 'last' | 'dismissed'>): Charge | null {
  if (live) return live;
  const l = st.last;
  if (!l) return null;
  return sessionKey(l) === st.dismissed ? null : l;
}

/** A session shown as running although the live state says none runs: it has just ended and
    its result is still being fetched. Only when the live state is known (`liveKnown`). */
export function isEnding(shown: Charge | null, live: Charge | null | undefined, liveKnown: boolean): boolean {
  return !!shown && !live && liveKnown && shown.outcome === 'running';
}

let watching = false;
/** Follows the live session: when state.charge goes back to null (the state before showed the
    ended session), keeps that one on screen and fetches it and the battery's history again.
    Started once, by the Battery screen. */
export function watchCharge(): void {
  if (watching) return;
  watching = true;
  let prev: Charge | null = useApp.getState().supply?.charge ?? null;
  useApp.subscribe((s) => {
    const c = s.supply?.charge ?? null;
    if (prev && !c) {
      const id = prev.battery.id;
      // keep the session on screen until its end (done or aborted, and why) has been fetched
      useBattery.setState({ last: prev });
      void loadLast();
      if (id && useBattery.getState().batteries?.some((b) => b.id === id)) void loadSessions(id);
    }
    // a new session: forget the put-away one (two sessions without a clock share a key)
    if (!prev && c && c.outcome === 'running' && useBattery.getState().dismissed !== null) {
      useBattery.setState({ dismissed: null });
      try {
        sessionStorage.removeItem(DISMISSED_KEY);
      } catch {
        /* nothing stored */
      }
    }
    prev = c;
  });
  onDeviceEvent((e) => {
    // an end the live state shows is handled above; a refused resume after a restart is not
    if (e.name === 'charge_resume_refused') {
      void loadLast().then(() => {
        const id = useBattery.getState().last?.battery.id;
        if (id && useBattery.getState().batteries?.some((b) => b.id === id)) void loadSessions(id);
      });
    }
  });
}
