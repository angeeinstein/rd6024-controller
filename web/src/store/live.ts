/* Wires the data layer together: the 1 s heartbeat, the WebSocket and the chart buffers. */
import { api } from '../api/client';
import type { Status } from '../api/types';
import { backfillHistory, LiveSocket, type WsLike } from '../api/ws';
import { browserZone, zoneRule } from '../lib/zone';
import { addEvent, applySnapshot, applyState, applyStatus, checkOnline, clearEvents, setWsOpen, useApp } from './app';
import { devNow, feedClock } from './clock';
import { seriesStore } from './series';

export const HEARTBEAT_MS = 1000;
/** On the first connect the chart gets this much history. */
export const INITIAL_HISTORY_MS = 10 * 60_000;

function wsUrl(): string {
  const proto = location.protocol === 'https:' ? 'wss:' : 'ws:';
  return `${proto}//${location.host}/ws`;
}

let socket: LiveSocket | null = null;

export function liveSocket(): LiveSocket | null {
  return socket;
}

function restarted(): void {
  seriesStore.clear();
  clearEvents(); // event ids start again at 1 after a restart
}

/** The controller's clock is not set (no internet time yet): give it the browser's, once per
    connection (POST /api/time; the firmware uses it only until NTP syncs). */
let timeSent = false;
function offerTime(utc: string | null): void {
  if (utc !== null || timeSent) return;
  timeSent = true;
  api.time(Date.now()).catch(() => {
    timeSent = false;
  });
}

/** The controller has no time zone yet: give it this browser's. It has one: renew its rule if this
    browser knows a newer one (countries change their daylight saving time). Once per page load. */
let zoneSent = false;
export function offerZone(zone: Status['zone']): void {
  if (zone === undefined || zoneSent) return; // an older firmware, or done
  zoneSent = true;
  const name = zone?.name ?? browserZone();
  if (!name) return;
  let tz: string;
  try {
    tz = zoneRule(name).tz;
  } catch {
    return; // a zone this browser does not know
  }
  if (tz === zone?.tz) return;
  api.clock({ zone: name, tz }).catch(() => {
    zoneSent = false;
  });
}

let pollBusy = false;
async function poll(): Promise<void> {
  if (pollBusy) return;
  pollBusy = true;
  try {
    const s = await api.status();
    if (feedClock(s.t_ms, s.utc)) restarted();
    offerTime(s.utc);
    offerZone(s.zone);
    const { reload } = applyStatus(s, performance.now());
    if (reload) location.reload();
  } catch {
    /* the dot goes offline by itself after 3.5 s */
  } finally {
    pollBusy = false;
    checkOnline(performance.now());
  }
}

let started = false;
export function startLive(): void {
  if (started) return;
  started = true;
  void poll();
  setInterval(() => void poll(), HEARTBEAT_MS);
  setInterval(() => checkOnline(performance.now()), 500);
  socket = new LiveSocket(wsUrl(), (u) => new WebSocket(u) as unknown as WsLike, {
    snapshot: (state, channels, events) => applySnapshot(state, channels, events),
    state: (s) => applyState(s),
    samples: (b) => {
      const n = Object.values(b.ch)[0]?.length ?? 0;
      const end = b.t0_ms + Math.max(0, n - 1) * b.dt_ms;
      if (seriesStore.lastLiveMs !== null && b.t0_ms < seriesStore.lastLiveMs - 5000) restarted();
      if (feedClock(end, null, false)) restarted();
      seriesStore.addSamples(b);
    },
    event: (e) => addEvent(e),
    open: (o) => {
      setWsOpen(o);
      // a new connection (maybe after a restart): offer the clock again if it is not set
      if (o) timeSent = false;
    },
    backfill: () =>
      backfillHistory(
        seriesStore,
        (since, ch, max) => api.history(since, ch, max),
        useApp.getState().channels.map((c) => c.name),
        devNow(),
        INITIAL_HISTORY_MS,
      ).then(() => undefined),
  });
  socket.start();
}

/** STOP from the UI: over the WebSocket and over REST, so either way reaches the device.
    Resolves when REST confirmed it; rejects with `viaSocket` telling whether the WebSocket
    copy at least went out. */
export async function sendStop(): Promise<void> {
  const viaSocket = socket?.send({ type: 'stop' }) ?? false;
  try {
    await api.stop();
  } catch (e) {
    throw Object.assign(e instanceof Error ? e : new Error(String(e)), { viaSocket });
  }
}
