/* The Files screen's data: the recordings (GET /api/recordings, newest first), the running one's
   id and the space. The running recording's progress is live (state.recording, store/app.ts);
   the list is fetched again when it starts or ends, and every few seconds while one runs, so
   its size, length and cover grow. */
import { create } from 'zustand';
import { api, errorMessage } from '../api/client';
import type { Recording, RecSpace } from '../api/types';
import { selectRecording, useApp } from './app';

export interface RecordingStore {
  list: Recording[] | null;
  running: string | null;
  space: RecSpace | null;
  error: string | null;
  /** the recording shown in the chart */
  viewing: string | null;
}

export const useRecordings = create<RecordingStore>(() => ({ list: null, running: null, space: null, error: null, viewing: null }));

let seq = 0;
export async function loadRecordings(): Promise<void> {
  const id = ++seq;
  try {
    const r = await api.recordings();
    if (id !== seq) return;
    useRecordings.setState({ list: r.recordings, running: r.running, space: r.space, error: null });
  } catch (e) {
    if (id === seq) useRecordings.setState({ error: errorMessage(e) });
  }
}

export function viewRecording(id: string | null): void {
  useRecordings.setState({ viewing: id });
}

/** A recording changed (renamed, stopped): it replaces the one in the list. */
export function recordingChanged(r: Recording): void {
  useRecordings.setState((s) => ({ list: s.list ? s.list.map((x) => (x.id === r.id ? r : x)) : s.list }));
}

let watchers = 0;
let unsub: (() => void) | null = null;
let timer: ReturnType<typeof setInterval> | undefined;
/** The list follows the live state while a screen that shows it is open: fetched again when a
    recording starts or ends, and every 5 s only while one runs (its length, size and cover
    grow). Returns the function that stops it. */
export function watchRecordings(): () => void {
  if (watchers++ === 0) {
    let prev = selectRecording(useApp.getState())?.id ?? null;
    unsub = useApp.subscribe((s) => {
      const r = selectRecording(s)?.id ?? null;
      if (r !== prev) void loadRecordings();
      prev = r;
    });
    timer = setInterval(() => {
      if (selectRecording(useApp.getState()) && typeof document !== 'undefined' && document.visibilityState !== 'hidden') void loadRecordings();
    }, 5000);
  }
  let done = false;
  return () => {
    if (done) return;
    done = true;
    if (--watchers > 0) return;
    unsub?.();
    unsub = null;
    clearInterval(timer);
  };
}
