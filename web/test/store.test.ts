import { beforeEach, describe, expect, it } from 'vitest';
import type { DevEvent, Status } from '../src/api/types';
import { addEvent, applySnapshot, applyStatus, checkOnline, isStale, OFFLINE_AFTER_MS, onDeviceEvent, setRebooting, useApp } from '../src/store/app';
import { devNow, feedClock, resetClock, setNowFn, toWall } from '../src/store/clock';
import { MockDevice } from '../mock/device';

const dev = new MockDevice();
const status = (over: Partial<Status> = {}): Status => ({ ...dev.status(false), ...over });
const ev = (id: number, level: DevEvent['level'] = 'info'): DevEvent => ({ id, t_ms: id * 1000, utc: null, level, name: 'n', text: `event ${id}` });

describe('app store', () => {
  beforeEach(() => {
    useApp.setState({ status: null, lastOk: 0, online: false, supply: null, channels: [], events: [], wsOpen: false, uiHash: null, rebooting: false });
  });

  it('goes offline 3.5 s after the last good heartbeat', () => {
    applyStatus(status(), 1000);
    expect(useApp.getState().online).toBe(true);
    checkOnline(1000 + OFFLINE_AFTER_MS - 1);
    expect(useApp.getState().online).toBe(true);
    checkOnline(1000 + OFFLINE_AFTER_MS);
    expect(useApp.getState().online).toBe(false);
  });

  it('asks for a reload when the UI hash changes, not during a planned restart', () => {
    expect(applyStatus(status(), 1).reload).toBe(false);
    expect(applyStatus(status(), 2).reload).toBe(false);
    const changed = status({ fw: { version: '0.2.0', ui_hash: 'ffffffffffff' } });
    setRebooting(true);
    expect(applyStatus(changed, 3).reload).toBe(false);
    setRebooting(false);
    useApp.setState({ uiHash: 'mock00000000' });
    expect(applyStatus(changed, 4).reload).toBe(true);
  });

  it('keeps the supply state in step with the heartbeat', () => {
    applySnapshot(dev.state(), [], []);
    applyStatus(status({ stop_latched: true, out: { ...dev.state().out, on: false } }), 1);
    expect(useApp.getState().supply?.stop_latched).toBe(true);
  });

  it('keeps events without duplicates, newest first; a snapshot is the device’s own list and replaces the cache', () => {
    const heard: number[] = [];
    const off = onDeviceEvent((e) => heard.push(e.id));
    applySnapshot(dev.state(), [], [ev(1), ev(2)]);
    addEvent(ev(3, 'alarm'));
    addEvent(ev(3, 'alarm')); // the same event twice: kept once, announced once
    expect(useApp.getState().events.map((e) => e.id)).toEqual([3, 2, 1]);
    // A new connection's snapshot replaces the list (ids restart after a reboot, see below).
    applySnapshot(dev.state(), [], [ev(2), ev(3)]);
    off();
    expect(useApp.getState().events.map((e) => e.id)).toEqual([3, 2]);
    expect(heard).toEqual([3]);
  });

  it('calls values stale when offline, in Local mode or with the supply link down', () => {
    applySnapshot(dev.state(), [], []);
    applyStatus(status(), 1);
    expect(isStale(useApp.getState())).toBe(false);
    useApp.setState({ supply: { ...useApp.getState().supply!, psu: { ...useApp.getState().supply!.psu, link: 'local' } } });
    expect(isStale(useApp.getState())).toBe(true);
    useApp.setState({ online: false });
    expect(isStale(useApp.getState())).toBe(true);
  });
});

describe('device clock', () => {
  let now = 0;
  beforeEach(() => {
    now = 0;
    setNowFn(() => now);
    resetClock();
  });

  it('runs on between heartbeats and maps to the wall clock', () => {
    feedClock(5000, '2026-12-18T10:00:05Z');
    now = 750;
    expect(devNow()).toBe(5750);
    expect(new Date(toWall(5000)).toISOString()).toBe('2026-12-18T10:00:05.000Z');
  });

  it('lets samples move the clock only forward', () => {
    feedClock(5000);
    feedClock(4800, null, false);
    expect(devNow()).toBe(5000);
    feedClock(5100, null, false);
    expect(devNow()).toBe(5100);
  });

  it('notices a restart (the device time went back)', () => {
    feedClock(600_000);
    expect(feedClock(2000)).toBe(true);
    expect(devNow()).toBe(2000);
  });
});

describe('events across a controller restart', () => {
  it('takes new events after a reboot even when their ids were used before', () => {
    useApp.setState({ events: [] });
    let toasts = 0;
    onDeviceEvent(() => {
      toasts++;
    });
    // First boot: events 1..3 were seen.
    applySnapshot(dev.state(), [], [ev(1), ev(2), ev(3)]);
    // The controller restarts; its ids start again. The new connection's snapshot holds 1..2 of
    // the new boot, and then a new alarm with id 3 arrives.
    applySnapshot(dev.state(), [], [ev(1), ev(2)]);
    const before = toasts;
    addEvent({ ...ev(3, 'alarm'), text: 'new boot: protection tripped' });
    expect(useApp.getState().events[0].text).toBe('new boot: protection tripped');
    expect(toasts).toBe(before + 1);
  });
});

describe('resync snapshot after the device skipped messages', () => {
  it('announces events the page had not seen, oldest first, but not on the first snapshot', () => {
    useApp.setState({ events: [] });
    const heard: number[] = [];
    const off = onDeviceEvent((e) => heard.push(e.id));
    applySnapshot(dev.state(), [], [ev(1), ev(2)]); // page load: no toasts
    expect(heard).toEqual([]);
    // The page was behind; the device skipped two messages (events 3 and 4) and resyncs it.
    applySnapshot(dev.state(), [], [ev(1), ev(2), ev(3, 'alarm'), ev(4)]);
    off();
    expect(heard).toEqual([3, 4]);
    expect(useApp.getState().events.map((e) => e.id)).toEqual([4, 3, 2, 1]);
  });
});
