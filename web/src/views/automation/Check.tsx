/* Check, then Start: POST /api/run/check shows what would run (the controller's sentence, every
   problem, the highest V, I and V × I it may set, the maximum duration), and Start is possible
   only after a check that passed for exactly these fields (POST /api/run/start). */
import { useEffect, useState } from 'react';
import { api, ApiError, errorMessage } from '../../api/client';
import type { RecordOptions, Run, RunCheck, RunRequest } from '../../api/types';
import { fmtU, isNum } from '../../lib/format';
import { Icon } from '../../lib/icons';
import { fmtSec, hasNaN } from '../../lib/program';
import { applyState, selectRun, useApp } from '../../store/app';
import { loadLast, startChecked } from '../../store/automation';
import { DEFAULT_CHANNELS, fmtLength, RUN_STEP_S } from '../../lib/recording';
import { RecordOptionsField } from '../../ui/RecordOptions';
import { toast } from '../../ui/overlay-store';

/** After a start the run is shown at the top of the screen; on a phone it may be out of view. */
export function showRun(): void {
  let n = 0;
  const go = () => {
    const el = document.querySelector('[data-testid="run-card"]');
    if (el) el.scrollIntoView({ block: 'start' });
    else if (n++ < 20) setTimeout(go, 100);
  };
  setTimeout(go, 0);
}

/** The run started: shown at once (the live state follows within a second). */
export function started(r: Run): void {
  const st = useApp.getState().supply;
  if (st) applyState({ ...st, owner: 'sequence', run: r });
  void loadLast();
  showRun();
}

export function CheckView({ c, showProblems = true }: { c: RunCheck; showProblems?: boolean }) {
  const e = c.envelope;
  return (
    <div className={`checkres ${c.ok ? 'ok' : 'bad'}`} data-testid="run-check" role="status">
      <p className="lead">
        <b>{c.ok ? 'Ready.' : 'Refused.'}</b> {c.message}
      </p>
      {c.record_note ? (
        <p className="note warn small" data-testid="run-check-record-note">
          {c.record_note}
        </p>
      ) : null}
      {showProblems && c.problems.length > 1 ? (
        <ul className="checknotes" data-testid="run-check-problems">
          {c.problems.map((p) => (
            <li key={p}>{p}</li>
          ))}
        </ul>
      ) : null}
      {e ? (
        <div className="kv-list">
          <div className="row" title="The highest voltage setpoint the run may write. If the controller stopped, the supply would keep the last one.">
            <span className="k">Highest voltage set</span>
            <span className="v">{fmtU(e.v_max, 'V')}</span>
          </div>
          <div className="row" title="The highest current limit the run may write.">
            <span className="k">Highest current limit</span>
            <span className="v">{fmtU(e.i_max, 'A')}</span>
          </div>
          <div className="row" title="V set × I set at its highest: the most the supply could deliver at any point of the run, also if the controller stopped there.">
            <span className="k">Highest V set × I set</span>
            <span className="v" data-testid="run-check-pmax">
              {fmtU(e.p_max, 'W', 1)}
            </span>
          </div>
          <div className="row">
            <span className="k">At most</span>
            <span className="v">{c.max_duration_s === null ? 'until stopped' : fmtSec(c.max_duration_s)}</span>
          </div>
          {c.rows_max > 0 ? (
            <div className="row">
              <span className="k">Points measured</span>
              <span className="v">up to {c.rows_max}</span>
            </div>
          ) : null}
          {isNum(c.record_estimate_s) ? (
            <div className="row" title="How long a recording at the chosen rate fits into the space for recordings.">
              <span className="k">Recording</span>
              <span className={`v${c.record_estimate_s < 600 ? ' warn-text' : ''}`} data-testid="run-check-record">
                {c.record_estimate_s < 600 ? `room for only ${fmtLength(c.record_estimate_s)}: it starts without one` : `room for ${fmtLength(c.record_estimate_s, true)}`}
              </span>
            </div>
          ) : null}
        </div>
      ) : null}
    </div>
  );
}

/** What the check depended on besides the fields: the owner, the output, STOP, Local, the link
    and whether a run is shown as active. A change of any makes the check old. */
function useContextKey(): string {
  return useApp((s) => {
    const st = s.supply;
    const r = selectRun(s);
    return [st?.owner ?? s.status?.owner, st?.out.on ?? s.status?.out.on, st?.stop_latched ?? s.status?.stop_latched, st?.local ?? s.status?.local, st?.psu.link ?? s.status?.psu.link, r ? r.outcome : 'none'].join('|');
  });
}

/** The context of a check made old by a change of the supply. */
const OLD = 'old';

export const NOT_A_NUMBER = 'A field holds something that is not a number (marked red): correct it first.';

/**
 * Check and Start for a request. `request` is null while a field is missing or wrong; `problem`
 * then says what to fix; a field that is not a number (NaN in the request) disables both.
 * `onCheck` gets every check (an editor maps the problems to its steps).
 *
 * A check is fresh only for exactly this request, this `version` of what it names (a saved
 * program's content), and the supply as it was (owner, output, STOP, Local, link, a run). With
 * `refresh` the named program is fetched again before the check and before the start; a start
 * whose program changed since the check is not sent.
 */
export function CheckStart({
  request: req,
  problem,
  testId,
  onCheck,
  onStarted,
  startLabel = 'Start',
  showProblems = true,
  recordable = false,
  version = '',
  refresh,
}: {
  request: RunRequest | null;
  problem?: string | null;
  testId: string;
  onCheck?: (c: RunCheck | null) => void;
  onStarted?: () => void;
  startLabel?: string;
  showProblems?: boolean;
  /** offers "Record this run" (off by default) */
  recordable?: boolean;
  version?: string;
  refresh?: () => Promise<string | null>;
}) {
  const [check, setCheck] = useState<{ key: string; ctx: string; c: RunCheck } | null>(null);
  const [busy, setBusy] = useState<'check' | 'start' | null>(null);
  const [error, setError] = useState<string | null>(null);
  const active = useApp((s) => selectRun(s)?.outcome);
  const ctx = useContextKey();
  // once the supply changed after the check, the check stays old (also if it changes back)
  useEffect(() => {
    if (check && check.ctx !== ctx && check.ctx !== OLD) setCheck({ ...check, ctx: OLD });
  }, [ctx, check]);
  const [record, setRecord] = useState<RecordOptions | false>(false);
  const withRecord = req && recordable ? { ...req, record } : req;
  const nan = withRecord !== null && hasNaN(withRecord);
  const request = nan ? null : withRecord;
  const keyOf = (v: string) => (request ? `${JSON.stringify(request)}#${v}` : '');
  const key = keyOf(version);
  const sameFields = check !== null && check.key === key;
  const fresh = sameFields && check.ctx === ctx;
  const startable = fresh && check.c.ok && !active;

  /** The check (or start) answer that carries a check: 200, 409 and 422 alike. */
  const take = (c: RunCheck, k: string) => {
    setCheck({ key: k, ctx, c });
    onCheck?.(c);
  };
  const checkOf = (e: unknown) => (e instanceof ApiError && e.data && typeof e.data === 'object' ? (e.data as { check?: RunCheck }).check : undefined);

  const doCheck = async () => {
    if (!request) return;
    setBusy('check');
    setError(null);
    try {
      const v = refresh ? ((await refresh()) ?? version) : version;
      const r = await api.runCheck(request);
      take(r.check, keyOf(v));
    } catch (e) {
      const c = checkOf(e);
      if (c) take(c, key);
      else {
        setCheck(null);
        onCheck?.(null);
        setError(errorMessage(e));
      }
    } finally {
      setBusy(null);
    }
  };
  const doStart = async () => {
    if (!request || !startable) return;
    setBusy('start');
    setError(null);
    try {
      const r = await startChecked(request, check.c, version, refresh);
      if ('run' in r) {
        setCheck(null);
        onStarted?.();
        started(r.run);
        if (r.record_note) toast(r.record_note, 'warn');
      } else if ('check' in r) take(r.check, key);
      else setError(r.error);
    } finally {
      setBusy(null);
    }
  };

  return (
    <div className="checkstart" data-testid={testId}>
      {nan ? <p className="note warn small">{NOT_A_NUMBER}</p> : problem ? <p className="note warn small">{problem}</p> : null}
      {recordable ? <RecordOptionsField value={record} onChange={setRecord} defaults={{ channels: DEFAULT_CHANNELS, step_s: RUN_STEP_S }} label="Record this run" what="the run" serverEstimate={fresh ? (check?.c.record_estimate_s ?? null) : null} testId={`${testId}-record`} /> : null}
      <div className="btnrow">
        <button className="btn" disabled={!request || busy !== null} onClick={() => void doCheck()} data-testid={`${testId}-check`}>
          {busy === 'check' ? 'Checking…' : fresh ? 'Check again' : 'Check'}
        </button>
        <button className="btn pri" disabled={!startable || busy !== null} onClick={() => void doStart()} data-testid={`${testId}-start`} title={startable ? undefined : active ? 'A run owns the output: wait until it has ended.' : 'Check first: Start is possible after a check that passed for exactly these fields and the supply as it is now.'}>
          <Icon name="play" /> {busy === 'start' ? 'Starting…' : startLabel}
        </button>
      </div>
      {error ? (
        <p className="note bad" role="alert" data-testid={`${testId}-error`}>
          {error}
        </p>
      ) : null}
      {check ? (
        <>
          {!fresh ? (
            <p className="note warn small" data-testid={`${testId}-old`}>
              {!sameFields ? 'The fields or the program changed since this check: check again before starting.' : 'The supply changed since this check (the output, the owner, STOP, Local, the link or a run): check again before starting.'}
            </p>
          ) : null}
          <div className={fresh ? '' : 'oldcheck'}>
            <CheckView c={check.c} showProblems={showProblems} />
          </div>
        </>
      ) : null}
    </div>
  );
}
