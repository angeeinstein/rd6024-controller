/* The Automation screen's data: the program list (built-in examples and saved ones), the
   programs fetched for viewing and editing, the last run since boot (GET /api/run) and its
   result table. The running run itself is live: state.run over the WebSocket and /api/status
   (store/app.ts). When it ends, state.run becomes null, so the ended run (done or aborted, and
   why) is fetched once, with its result table. */
import { create } from 'zustand';
import { api, ApiError, errorMessage } from '../api/client';
import type { Program, ProgramInfo, Run, RunCheck, RunRequest, RunResults } from '../api/types';
import { isActive, runKey } from '../lib/program';
import { selectRun, useApp } from './app';

const DISMISSED_KEY = 'rd6024.runDismissed';
function readDismissed(): string | null {
  try {
    return typeof sessionStorage === 'undefined' ? null : sessionStorage.getItem(DISMISSED_KEY);
  } catch {
    return null;
  }
}

export interface AutomationStore {
  programs: ProgramInfo[] | null;
  programsError: string | null;
  /** the controller's storage is not available: saving answers 503 */
  storageDown: string | null;
  /** the program whose details are shown */
  selected: string | null;
  /** programs fetched, by id */
  cache: Record<string, { program: Program; info: ProgramInfo }>;
  /** GET /api/run: the running one or the last one since boot */
  last: Run | null;
  /** the ended run put away by the user ("Close"), by its key */
  dismissed: string | null;
  /** the result table of the shown run, with the run's key */
  results: { key: string; data: RunResults } | null;
  resultsError: string | null;
  /** the end of a run could not be fetched, also after every retry: the sentence */
  lastError: string | null;
  /** the program each run executes (GET /api/run/program), by run id; null: none (constant power,
      or not known: older firmware, 404) */
  runPrograms: Record<number, Program | null>;
}

export const useAutomation = create<AutomationStore>(() => ({
  programs: null,
  programsError: null,
  storageDown: null,
  selected: null,
  cache: {},
  last: null,
  dismissed: readDismissed(),
  results: null,
  resultsError: null,
  lastError: null,
  runPrograms: {},
}));

export async function loadPrograms(): Promise<void> {
  try {
    const r = await api.programs();
    const st = useAutomation.getState();
    const sel = st.selected && r.programs.some((p) => p.id === st.selected) ? st.selected : (r.programs[0]?.id ?? null);
    useAutomation.setState({ programs: r.programs, programsError: null, selected: sel });
  } catch (e) {
    useAutomation.setState({ programsError: errorMessage(e) });
  }
}

export async function loadProgram(id: string, force = false): Promise<{ program: Program; info: ProgramInfo } | null> {
  const have = useAutomation.getState().cache[id];
  if (have && !force) return have;
  const r = await api.program(id);
  useAutomation.setState((s) => ({ cache: { ...s.cache, [id]: r } }));
  return r;
}

/** The content of a cached program as a key: a check is fresh only for the program as it was. */
export function programVersion(s: Pick<AutomationStore, 'cache'>, id: string): string {
  const e = s.cache[id];
  return e ? JSON.stringify(e.program) : '';
}

/** Fetches a program again (before a check or a start) and returns its version, or null when it
    could not be fetched. */
export async function refreshProgram(id: string): Promise<string | null> {
  try {
    await loadProgram(id, true);
    return programVersion(useAutomation.getState(), id);
  } catch {
    return null;
  }
}

export function selectProgram(id: string | null): void {
  useAutomation.setState({ selected: id });
}

/** After a save (the program changed): the list and the cached copy. */
export function programSaved(id: string, program: Program, info: ProgramInfo): void {
  useAutomation.setState((s) => ({ cache: { ...s.cache, [id]: { program, info } }, selected: id }));
  void loadPrograms();
}

export function programDeleted(id: string): void {
  useAutomation.setState((s) => {
    const cache = { ...s.cache };
    delete cache[id];
    return { cache, selected: s.selected === id ? null : s.selected };
  });
  void loadPrograms();
}

export function noteStorage(e: unknown): void {
  if (e instanceof ApiError && e.status === 503) useAutomation.setState({ storageDown: e.message });
}

/** Waits before the next try of GET /api/run: 1, 2, 4 … s, at most 30 s. */
export function retryDelayMs(attempt: number): number {
  return Math.min(30_000, 1000 * 2 ** attempt);
}

export const REFRESH_FAILED = 'Could not read the program again: check it again.';
export const PROGRAM_CHANGED = 'The program changed since the check (edited or saved meanwhile): check it again.';

export type StartOutcome = { run: Run; recording?: string | null; record_note?: string | null } | { error: string } | { check: RunCheck };

/**
 * Starts a run after a check that passed. For a saved program: the program is read again first,
 * and a failed read blocks the start (REFRESH_FAILED), a changed one too (PROGRAM_CHANGED, an early
 * warning); the start always carries the revision of the passed check, so the controller refuses
 * a program changed meanwhile (409 with the check of the current version, shown as not passed).
 */
export async function startChecked(request: RunRequest, passed: RunCheck, version: string, refresh?: () => Promise<string | null>): Promise<StartOutcome> {
  let body = request;
  if ('program_id' in request) {
    if (refresh) {
      const v = await refresh();
      if (v === null) return { error: REFRESH_FAILED };
      if (v !== version) return { error: PROGRAM_CHANGED };
    }
    if (passed.revision) body = { ...request, revision: passed.revision };
  }
  try {
    const r = await api.runStart(body);
    return { run: r.run, recording: r.recording ?? null, record_note: r.record_note ?? null };
  } catch (e) {
    const c = e instanceof ApiError && e.data && typeof e.data === 'object' ? (e.data as { check?: RunCheck }).check : undefined;
    if (!c) return { error: errorMessage(e) };
    // a 409 (the program changed, or nothing can start now) is never a passed check
    return { check: e instanceof ApiError && e.status === 409 ? { ...c, ok: false, message: e.message } : c };
  }
}

const runProgramAsked = new Set<number>();
/** The steps a run executes, fetched once per run id (GET /api/run/program) and kept by run id:
    never taken from the library, which may have changed since the start. An answer for another
    run is dropped; a run without an id (older firmware) or a 404 shows no step list. */
export async function loadRunProgram(r: Pick<Run, 'id' | 'kind'>): Promise<void> {
  const id = r.id;
  if (typeof id !== 'number' || r.kind !== 'program' || runProgramAsked.has(id)) return;
  runProgramAsked.add(id);
  try {
    const a = await api.runProgram();
    if (a.run_id !== id) {
      // the answer is about a newer run: ask again for this one when it is shown again
      runProgramAsked.delete(id);
      return;
    }
    useAutomation.setState((s) => ({ runPrograms: { ...s.runPrograms, [id]: a.program } }));
  } catch (e) {
    if (e instanceof ApiError && e.status === 404) useAutomation.setState((s) => ({ runPrograms: { ...s.runPrograms, [id]: null } }));
    else runProgramAsked.delete(id); // a failed request: tried again when the card asks next
  }
}

/** Tries of GET /api/run for the end of a run (1 + 11 retries, about 3 min in all). */
export const LAST_TRIES = 12;

let lastGen = 0;
/** GET /api/run, tried again with a growing pause while a just-ended run still waits for its
    result. After the last try `lastError` says so, and the screen offers Close and Try again. */
export async function loadLast(attempt = 0): Promise<void> {
  const gen = attempt === 0 ? ++lastGen : lastGen;
  if (attempt === 0) useAutomation.setState({ lastError: null });
  try {
    const r = await api.run();
    if (gen !== lastGen) return;
    useAutomation.setState({ last: r.run, lastError: null });
    if (r.run && (r.run.rows > 0 || useAutomation.getState().results?.key === runKey(r.run))) void loadResults(r.run);
  } catch (e) {
    if (gen !== lastGen) return;
    const waiting = isActive(useAutomation.getState().last);
    if (!waiting) return;
    if (attempt + 1 < LAST_TRIES) setTimeout(() => void loadLast(attempt + 1), retryDelayMs(attempt));
    else useAutomation.setState({ lastError: errorMessage(e) });
  }
}

let resultsBusy = false;
let resultsAgain = false;
/** GET /api/run/results for the shown run. One request at a time; a change meanwhile asks again
    once the answer is in. 404 means the run has no table. */
export async function loadResults(r: Run): Promise<void> {
  if (resultsBusy) {
    resultsAgain = true;
    return;
  }
  resultsBusy = true;
  try {
    const data = await api.runResults();
    // the table of another run (a newer start answered first): not this run's; the newer run
    // fetches its own
    if (typeof data.run?.id === 'number' && typeof r.id === 'number' && data.run.id !== r.id) return;
    useAutomation.setState({ results: { key: runKey(r), data }, resultsError: null });
  } catch (e) {
    if (e instanceof ApiError && e.status === 404) useAutomation.setState({ results: null, resultsError: null });
    else useAutomation.setState({ resultsError: errorMessage(e) });
  } finally {
    resultsBusy = false;
    if (resultsAgain) {
      resultsAgain = false;
      // the live run from the same source as the screen and watchRun (the heartbeat's copy while
      // the WebSocket is down), else the ended one
      const cur = selectRun(useApp.getState()) ?? useAutomation.getState().last;
      if (cur) void loadResults(cur);
    }
  }
}

/** Puts the ended run away (the screen shows the quick starts again), also after a reload. */
export function dismissLast(): void {
  const key = runKey(useAutomation.getState().last);
  useAutomation.setState({ dismissed: key });
  try {
    sessionStorage.setItem(DISMISSED_KEY, key);
  } catch {
    /* private mode: only for this page */
  }
}

/** The run to show: the live one while it runs, else the last ended one (not dismissed). */
export function shownRun(live: Run | null | undefined, st: Pick<AutomationStore, 'last' | 'dismissed'>): Run | null {
  if (live) return live;
  const l = st.last;
  if (!l) return null;
  return runKey(l) === st.dismissed ? null : l;
}

/** A run shown as active although the live state says none runs: it has just ended and its result
    is still being fetched. Only when the live state is known. */
export function isFetchingEnd(shown: Run | null, live: Run | null | undefined, liveKnown: boolean): boolean {
  return !!shown && !live && liveKnown && isActive(shown);
}

let watching = false;
/** Follows the live run: a new measure row fetches the table again; when state.run goes back to
    null, the ended run stays on screen and is fetched with its table. Started once, by the
    Automation screen (and by the status bar's run chip, which needs nothing more). */
export function watchRun(): void {
  if (watching) return;
  watching = true;
  // The same source as the screen (selectRun): the WebSocket state, or the heartbeat's copy while
  // the WebSocket is not up, so a run seen only through /api/status is followed too.
  let prev: Run | null = selectRun(useApp.getState());
  useApp.subscribe((s) => {
    const r = selectRun(s);
    if (prev && !r) {
      useAutomation.setState({ last: prev });
      void loadLast();
    }
    // a new run (another key: with the firmware's run id, every start is one): forget the last
    // one's table first, then fetch this one's
    const fresh = !!r && (!prev || runKey(prev) !== runKey(r));
    if (r && fresh && useAutomation.getState().results?.key !== runKey(r)) useAutomation.setState({ results: null, lastError: null });
    if (r && r.rows > 0 && (fresh || prev?.rows !== r.rows)) void loadResults(r);
    if (fresh && r && isActive(r)) {
      if (useAutomation.getState().dismissed !== null) {
        useAutomation.setState({ dismissed: null });
        try {
          sessionStorage.removeItem(DISMISSED_KEY);
        } catch {
          /* nothing stored */
        }
      }
    }
    prev = r;
  });
}
