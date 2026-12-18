import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import type { History, SupplyState, WsServerMsg } from '../src/api/types';
import { backfillHistory, LiveSocket, RECONNECT_MS, SILENT_MS, type LiveHandlers, type WsLike } from '../src/api/ws';
import { seriesStore } from '../src/store/series';
import { MockDevice } from '../mock/device';

class FakeWs implements WsLike {
  static all: FakeWs[] = [];
  readyState = 0;
  sent: string[] = [];
  onopen: ((ev: unknown) => void) | null = null;
  onclose: ((ev: unknown) => void) | null = null;
  onerror: ((ev: unknown) => void) | null = null;
  onmessage: ((ev: { data: unknown }) => void) | null = null;
  closed = false;
  constructor(public url: string) {
    FakeWs.all.push(this);
  }
  send(d: string) {
    this.sent.push(d);
  }
  close() {
    this.closed = true;
    this.readyState = 3;
  }
  // test side
  open() {
    this.readyState = 1;
    this.onopen?.({});
  }
  msg(m: WsServerMsg) {
    this.onmessage?.({ data: JSON.stringify(m) });
  }
  drop() {
    this.readyState = 3;
    this.onclose?.({});
  }
}

const state = (dev = new MockDevice()) => dev.state() as SupplyState;

function handlers(over: Partial<LiveHandlers> = {}): LiveHandlers & { log: string[] } {
  const log: string[] = [];
  return {
    log,
    snapshot: () => log.push('snapshot'),
    state: () => log.push('state'),
    samples: (b) => {
      log.push('samples');
      seriesStore.addSamples(b);
    },
    event: (e) => log.push(`event:${e.name}`),
    open: (o) => log.push(o ? 'open' : 'closed'),
    backfill: () => {
      log.push('backfill');
    },
    ...over,
  };
}

describe('LiveSocket', () => {
  let clock = 0;
  beforeEach(() => {
    vi.useFakeTimers();
    FakeWs.all = [];
    clock = 0;
    seriesStore.clear();
  });
  afterEach(() => vi.useRealTimers());

  const make = (h: LiveHandlers) => new LiveSocket('ws://x/ws', (u) => new FakeWs(u), h, () => clock);

  it('dispatches snapshot, state, samples and events, and asks for a backfill after the snapshot', () => {
    const h = handlers();
    const s = make(h);
    s.start();
    const ws = FakeWs.all[0];
    ws.open();
    ws.msg({ type: 'snapshot', state: state(), channels: [], events: [] });
    ws.msg({ type: 'state', state: state() });
    ws.msg({ type: 'samples', t0_ms: 0, dt_ms: 200, ch: { 'out1.v': [1] } });
    ws.msg({ type: 'event', event: { id: 1, t_ms: 0, utc: null, level: 'info', name: 'x', text: 'x' } });
    expect(h.log).toEqual(['open', 'snapshot', 'backfill', 'state', 'samples', 'event:x']);
  });

  it('reconnects 1 s after the connection closes', () => {
    const h = handlers();
    const s = make(h);
    s.start();
    FakeWs.all[0].open();
    FakeWs.all[0].drop();
    expect(h.log).toContain('closed');
    expect(FakeWs.all).toHaveLength(1);
    vi.advanceTimersByTime(RECONNECT_MS - 1);
    expect(FakeWs.all).toHaveLength(1);
    vi.advanceTimersByTime(1);
    expect(FakeWs.all).toHaveLength(2);
    expect(s.connects).toBe(2);
  });

  it('treats a silent connection as dead and pings while it is alive', () => {
    const s = make(handlers());
    s.start();
    const ws = FakeWs.all[0];
    ws.open();
    clock = 10_000;
    vi.advanceTimersByTime(1000);
    // silent for 10 s > SILENT_MS: dropped, and a new one 1 s later
    expect(ws.closed).toBe(true);
    vi.advanceTimersByTime(RECONNECT_MS);
    const ws2 = FakeWs.all[1];
    ws2.open();
    for (let k = 1; k <= 11; k++) {
      clock = 10_000 + k * 1000;
      ws2.msg({ type: 'samples', t0_ms: k * 1000, dt_ms: 200, ch: {} });
      vi.advanceTimersByTime(1000);
    }
    expect(ws2.closed).toBe(false);
    expect(ws2.sent.some((x) => JSON.parse(x).type === 'ping')).toBe(true);
    expect(SILENT_MS).toBeLessThan(10_000);
  });

  it('sends STOP only while open', () => {
    const s = make(handlers());
    s.start();
    expect(s.send({ type: 'stop' })).toBe(false);
    FakeWs.all[0].open();
    expect(s.send({ type: 'stop' })).toBe(true);
    expect(FakeWs.all[0].sent).toContain('{"type":"stop"}');
  });

  it('after a reconnect, the history fills the gap: the chart has no holes', async () => {
    const dev = new MockDevice({ now: () => clock });
    const fetchHistory = vi.fn(async (since: number, ch: string[], max: number): Promise<History> => dev.history(since, ch, max));
    const h = handlers({
      backfill: () => backfillHistory(seriesStore, fetchHistory, ['out1.v'], dev.tMs(), 600_000).then(() => undefined),
    });
    const s = make(h);
    s.start();
    let ws = FakeWs.all[0];
    ws.open();
    const pump = (to: FakeWs | null, ms: number) => {
      for (let k = 0; k < ms / 200; k++) {
        clock += 200;
        dev.tick();
        for (const m of dev.drain()) if (to && m.type === 'samples') to.msg(m);
      }
    };
    ws.msg(dev.snapshot());
    await vi.runOnlyPendingTimersAsync();
    pump(ws, 4000); // 4 s live
    ws.drop();
    pump(null, 6000); // 6 s without a connection: the device goes on sampling
    vi.advanceTimersByTime(RECONNECT_MS);
    ws = FakeWs.all[FakeWs.all.length - 1];
    ws.open();
    ws.msg(dev.snapshot());
    pump(ws, 2000); // live samples arrive before the history answer is merged
    await Promise.resolve();
    await Promise.resolve();
    expect(fetchHistory).toHaveBeenCalledTimes(2);
    const sr = seriesStore.get('out1.v');
    const t = Array.from(sr.t.subarray(0, sr.n));
    expect(t.length).toBeGreaterThan(55);
    for (let k = 1; k < t.length; k++) expect(t[k] - t[k - 1]).toBe(200);
  });
});
