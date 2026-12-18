/* The live WebSocket /ws: the server pushes a snapshot on connect, then state, samples and
   events. This client reconnects 1 s after a loss, pings every 10 s, treats 6 s of silence as a
   dead connection (samples come every 200 ms), and after each (re)connect fills the chart's
   gap from GET /api/history. STOP is also sent here, so it works when REST is slow. */
import type { Channel, DevEvent, History, SampleBlock, SupplyState, WsClientMsg, WsServerMsg } from './types';
import type { SeriesStore } from '../store/series';

export const RECONNECT_MS = 1000;
export const PING_MS = 10_000;
export const SILENT_MS = 6000;

/** The part of the browser's WebSocket this client uses (tests give a fake). */
export interface WsLike {
  readyState: number;
  onopen: ((ev: unknown) => void) | null;
  onclose: ((ev: unknown) => void) | null;
  onerror: ((ev: unknown) => void) | null;
  onmessage: ((ev: { data: unknown }) => void) | null;
  send(data: string): void;
  close(): void;
}

export interface LiveHandlers {
  snapshot(state: SupplyState, channels: Channel[], events: DevEvent[]): void;
  state(state: SupplyState): void;
  samples(b: SampleBlock): void;
  event(e: DevEvent): void;
  open(isOpen: boolean): void;
  /** called after every snapshot: fetch what the chart missed */
  backfill(): void | Promise<void>;
}

const OPEN = 1;

export class LiveSocket {
  private ws: WsLike | null = null;
  private stopped = true;
  private retry: ReturnType<typeof setTimeout> | undefined;
  private ping: ReturnType<typeof setInterval> | undefined;
  private lastMsg = 0;
  /** number of connections opened, for tests and the status */
  connects = 0;
  private readonly url: string;
  private readonly make: (url: string) => WsLike;
  private readonly h: LiveHandlers;
  private readonly now: () => number;

  constructor(url: string, make: (url: string) => WsLike, h: LiveHandlers, now: () => number = () => Date.now()) {
    this.url = url;
    this.make = make;
    this.h = h;
    this.now = now;
  }

  start(): void {
    if (!this.stopped) return;
    this.stopped = false;
    this.connect();
  }

  stop(): void {
    this.stopped = true;
    clearTimeout(this.retry);
    clearInterval(this.ping);
    const ws = this.ws;
    this.ws = null;
    if (ws) {
      ws.onclose = null;
      ws.close();
    }
    this.h.open(false);
  }

  get isOpen(): boolean {
    return this.ws?.readyState === OPEN;
  }

  /** Sends a message when the socket is open; false otherwise. */
  send(m: WsClientMsg): boolean {
    if (!this.ws || this.ws.readyState !== OPEN) return false;
    try {
      this.ws.send(JSON.stringify(m));
      return true;
    } catch {
      return false;
    }
  }

  /** Drops the connection and connects again at once (e.g. after an admin unlock). */
  reconnectNow(): void {
    if (this.stopped) return;
    clearTimeout(this.retry);
    this.drop(false);
    this.connect();
  }

  private connect(): void {
    if (this.stopped) return;
    let ws: WsLike;
    try {
      ws = this.make(this.url);
    } catch {
      this.schedule();
      return;
    }
    this.ws = ws;
    this.connects++;
    ws.onopen = () => {
      if (this.ws !== ws) return;
      this.lastMsg = this.now();
      this.h.open(true);
      clearInterval(this.ping);
      this.ping = setInterval(() => this.tick(), 1000);
    };
    ws.onmessage = (ev) => {
      if (this.ws !== ws) return;
      this.lastMsg = this.now();
      let m: WsServerMsg;
      try {
        m = JSON.parse(String(ev.data)) as WsServerMsg;
      } catch {
        return;
      }
      this.dispatch(m);
    };
    ws.onerror = () => {
      /* onclose follows */
    };
    ws.onclose = () => {
      if (this.ws !== ws) return;
      this.drop(true);
    };
  }

  private lastPing = 0;
  private tick(): void {
    const t = this.now();
    if (t - this.lastMsg > SILENT_MS) {
      this.drop(true);
      return;
    }
    if (t - this.lastPing >= PING_MS) {
      this.lastPing = t;
      this.send({ type: 'ping' });
    }
  }

  private drop(reconnect: boolean): void {
    clearInterval(this.ping);
    const ws = this.ws;
    this.ws = null;
    if (ws) {
      ws.onclose = null;
      ws.onmessage = null;
      try {
        ws.close();
      } catch {
        /* already closed */
      }
    }
    this.h.open(false);
    if (reconnect) this.schedule();
  }

  private schedule(): void {
    clearTimeout(this.retry);
    if (!this.stopped) this.retry = setTimeout(() => this.connect(), RECONNECT_MS);
  }

  private dispatch(m: WsServerMsg): void {
    switch (m.type) {
      case 'snapshot':
        this.h.snapshot(m.state, m.channels ?? [], m.events ?? []);
        void Promise.resolve(this.h.backfill()).catch(() => undefined);
        break;
      case 'state':
        this.h.state(m.state);
        break;
      case 'samples':
        this.h.samples({ t0_ms: m.t0_ms, dt_ms: m.dt_ms, ch: m.ch });
        break;
      case 'event':
        this.h.event(m.event);
        break;
      default:
        break;
    }
  }
}

/** Fills the chart's buffers from GET /api/history: since the newest live sample after a
    reconnect, or the last `initialMs` on the first connect. `nowMs` is the device time now. */
export async function backfillHistory(
  store: SeriesStore,
  fetchHistory: (sinceMs: number, channels: string[], maxPoints: number) => Promise<History>,
  channels: string[],
  nowMs: number,
  initialMs: number,
): Promise<number> {
  if (!channels.length) return 0;
  const since = store.lastLiveMs ?? Math.max(0, nowMs - initialMs);
  // full rate for up to 15 min at 5 Hz; a longer gap comes as min/max buckets
  const h = await fetchHistory(since, channels, 4500);
  return store.addHistory(h);
}
