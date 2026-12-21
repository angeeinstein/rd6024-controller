/* Start a charge: the terminal (asked every time, no default), the current or an end time, the
   options the profile allows, then "Check" (POST /api/charge/check: the battery at rest is
   measured and every rule applied) and only after a check that passed for exactly these choices,
   "Start". */
import { useState } from 'react';
import { api, ApiError, errorMessage } from '../../api/client';
import type { Battery, BatteryInput, ChargeCheck, ChargeOptions, ChargeRequest, Profile, RecordOptions } from '../../api/types';
import { CHARGE_CHANNELS, CHARGE_STEP_S } from '../../lib/recording';
import { RecordOptionsField } from '../../ui/RecordOptions';
import { modelInfo } from '../../lib/models';
import { fmtU, isNum } from '../../lib/format';
import { finalVCell, localInputToUtc, phaseWord, profileCurrent, profileMaxCurrent, utcToLocalInput } from '../../lib/charge';
import { applyState, useApp } from '../../store/app';
import { loadLast } from '../../store/battery';
import { Toggle } from '../../ui/Card';
import { Modal } from '../../ui/Modal';
import { openOverlay, toast, type Close } from '../../ui/overlay-store';

/** `inline`: the battery's values for this charge only (the library is unavailable). */
export function openStartDialog(b: Battery, p: Profile, inline: BatteryInput | null = null): void {
  openOverlay((close) => <StartDialog b={b} p={p} inline={inline} close={close} />);
}

/** "Finish by" must be at least this far ahead (the controller refuses less). */
export const FINISH_MIN_MS = 10 * 60_000;

/** After a start: the running charge is at the top of the Battery screen; on a phone it may be
    out of view. */
function showSession(): void {
  let n = 0;
  const go = () => {
    const el = document.querySelector('[data-testid="session-card"]');
    if (el) el.scrollIntoView({ block: 'start' });
    else if (n++ < 20) setTimeout(go, 100);
  };
  setTimeout(go, 0);
}

type CurrentMode = 'profile' | 'own' | 'finish';

export function CheckResult({ c, cells, method, iDig = 2 }: { c: ChargeCheck; cells: number; method: Profile['method']; iDig?: number }) {
  return (
    <div className={`checkres ${c.ok ? 'ok' : 'bad'}`} data-testid="check-result" role="status">
      <p className="lead">
        <b>{c.ok ? 'Ready to charge.' : 'Refused.'}</b> {c.message}
      </p>
      {c.record_note ? (
        <p className="note warn small" data-testid="check-record-note">
          {c.record_note}
        </p>
      ) : null}
      {c.notes.length ? (
        <ul className="checknotes">
          {c.notes.map((n) => (
            <li key={n}>{n}</li>
          ))}
        </ul>
      ) : null}
      <div className="kv-list">
        <div className="row">
          <span className="k">Battery voltage measured (at rest)</span>
          <span className="v">{fmtU(c.v_measured, 'V')}</span>
        </div>
        {c.plausible_cells ? (
          <div className="row" title="The number of cells in series this resting voltage fits, for this chemistry.">
            <span className="k">Fits</span>
            <span className={`v${c.plausible_cells.min > cells || c.plausible_cells.max < cells ? ' warn-text' : ''}`} data-testid="check-plausible">
              {c.plausible_cells.min > c.plausible_cells.max
                ? 'no number of cells'
                : c.plausible_cells.min === c.plausible_cells.max
                  ? `${c.plausible_cells.min} ${c.plausible_cells.min === 1 ? 'cell' : 'cells'}`
                  : `${c.plausible_cells.min} to ${c.plausible_cells.max} cells`}{' '}
              (set: {cells})
            </span>
          </div>
        ) : null}
        {c.ok ? (
          <>
            <div className="row" title="Estimated from the resting voltage; rough for flat curves such as LiFePO4.">
              <span className="k">State of charge (estimate)</span>
              <span className="v">{isNum(c.soc) ? `about ${Math.round(c.soc * 100)} %` : '—'}</span>
            </div>
            <div className="row">
              <span className="k">Charge current</span>
              <span className="v">{fmtU(c.i_charge, 'A', iDig)}</span>
            </div>
            <div className="row">
              <span className="k">Final voltage</span>
              <span className="v">{fmtU(c.v_final, 'V')}</span>
            </div>
            {isNum(c.term_a) && c.term_a > 0 ? (
              <div className="row">
                <span className="k">Ends below</span>
                <span className="v">
                  {fmtU(c.term_a, 'A', iDig)}
                  {c.term_raised ? <span className="mini warn" title="The profile’s end current is below what the supply measures reliably, so it was raised; the charge then runs a little longer.">raised</span> : null}
                </span>
              </div>
            ) : null}
            {c.first_phase ? (
              <div className="row">
                <span className="k">Starts with</span>
                <span className="v">{c.first_phase === 'precharge' ? 'a precharge (deeply discharged)' : phaseWord(c.first_phase, method)}</span>
              </div>
            ) : null}
          </>
        ) : null}
      </div>
    </div>
  );
}

function StartDialog({ b, p, inline, close }: { b: Battery; p: Profile; inline: BatteryInput | null; close: Close }) {
  const utc = useApp((s) => s.status?.utc ?? null);
  const iDig = useApp((s) => modelInfo(s.supply?.psu.model ?? s.status?.psu.model).i_dig);
  const [terminal, setTerminal] = useState<ChargeOptions['terminal'] | null>(null);
  const [mode, setMode] = useState<CurrentMode>('profile');
  const [ownA, setOwnA] = useState('');
  const [finish, setFinish] = useState(() => utcToLocalInput(Math.ceil((Date.now() + 8 * 3600_000) / 900_000) * 900_000));
  const [storage, setStorage] = useState(false);
  const [equalize, setEqualize] = useState(false);
  const [maintain, setMaintain] = useState(true);
  // a charge records by default: 4 channels every 10 s (recording.md)
  const [record, setRecord] = useState<RecordOptions | false>({ channels: CHARGE_CHANNELS, step_s: CHARGE_STEP_S, name: null });
  const [check, setCheck] = useState<{ key: string; c: ChargeCheck } | null>(null);
  const [busy, setBusy] = useState<'check' | 'start' | null>(null);
  const [error, setError] = useState<string | null>(null);

  const canStorage = p.method === 'cccv' && isNum(p.cccv?.storage_v);
  const canEqualize = p.method === 'lead' && !!p.lead?.equalize_allowed && !!p.lead.equalize;
  const maintainWhat = p.method === 'lead' ? 'float' : p.method === 'nickel' && isNum(p.nickel?.trickle_c) ? 'trickle' : null;
  const canFinish = p.method !== 'stages';
  const def = profileCurrent(p, b, iDig);
  const max = profileMaxCurrent(p, b, iDig);
  const vf = finalVCell(p, storage);

  const own = Number(ownA);
  const finishUtc = localInputToUtc(finish);
  const problem =
    terminal === null
      ? 'Choose the terminal the battery is connected to.'
      : mode === 'own' && !(ownA.trim() !== '' && own > 0)
        ? 'Enter the charge current, above 0 A.'
        : mode === 'finish' && !utc
          ? 'The controller’s clock is not set, so “finish by” cannot be used.'
          : mode === 'finish' && !finishUtc
            ? 'Enter the time the charge should end.'
            : mode === 'finish' && finishUtc && Date.parse(finishUtc) < Date.now() + FINISH_MIN_MS
              ? 'Choose an end at least 10 minutes from now: a shorter time is too little to plan a charge.'
              : null;
  const req: ChargeRequest | null =
    problem === null && terminal !== null
      ? {
          battery_id: inline ? null : b.id,
          ...(inline ? { battery: inline } : {}),
          profile_id: null,
          options: {
            terminal,
            current_a: mode === 'own' ? own : null,
            finish_by_utc: mode === 'finish' ? finishUtc : null,
            storage: canStorage && storage,
            equalize: canEqualize && equalize,
            maintain: maintainWhat ? maintain : true,
            record,
          },
        }
      : null;
  const key = req ? JSON.stringify(req) : '';
  const fresh = check !== null && check.key === key;
  const startable = fresh && check.c.ok;

  const doCheck = () => {
    if (!req) return;
    setBusy('check');
    setError(null);
    api.chargeCheck(req).then(
      (r) => {
        setBusy(null);
        setCheck({ key, c: r.check });
      },
      (e: unknown) => {
        setBusy(null);
        setCheck(null);
        setError(errorMessage(e));
      },
    );
  };
  const doStart = () => {
    if (!req || !startable) return;
    setBusy('start');
    setError(null);
    api.chargeStart(req).then(
      (r) => {
        close();
        showSession();
        if (r.record_note) toast(r.record_note, 'warn');
        void loadLast();
        // the live state follows within a second; show the session at once
        const st = useApp.getState().supply;
        if (st) applyState({ ...st, owner: 'charger', charge: r.charge });
      },
      (e: unknown) => {
        setBusy(null);
        const c = e instanceof ApiError && e.data && typeof e.data === 'object' ? (e.data as { check?: ChargeCheck }).check : undefined;
        if (c) setCheck({ key, c });
        else setError(errorMessage(e));
      },
    );
  };

  const choice = (t: ChargeOptions['terminal'], title: string, text: string) => (
    <button className={`choice term term-${t}${terminal === t ? ' on' : ''}`} aria-pressed={terminal === t} onClick={() => setTerminal(t)} data-testid={`term-${t}`}>
      <i className="term-dot" aria-hidden="true" />
      <span>
        <b>{title}</b>
        <small>{text}</small>
      </span>
    </button>
  );

  return (
    <Modal
      title={`Charge ${b.name}`}
      close={close}
      form
      wide
      help="battery"
      testId="start-dialog"
      footer={
        <>
          <button className="btn" onClick={close}>
            Cancel
          </button>
          <button className="btn" disabled={!req || busy !== null} onClick={doCheck} data-testid="charge-check">
            {busy === 'check' ? 'Checking…' : fresh ? 'Check again' : 'Check'}
          </button>
          <button className="btn pri" disabled={!startable || busy !== null} onClick={doStart} data-testid="charge-start" title={startable ? undefined : 'Check first: Start is possible after a check that passed for exactly these choices.'}>
            {busy === 'start' ? 'Starting…' : 'Start'}
          </button>
        </>
      }
    >
      <p className="small muted">
        {b.cells} {b.cells === 1 ? 'cell' : 'cells'} of {p.chemistry}, {b.capacity_ah} Ah · {p.name}
        {vf !== null ? ` · to ${(vf * b.cells).toFixed(2)} V` : ''}
      </p>

      {inline ? <p className="note warn">The battery list cannot be read, so these values are used for this charge only: they are not saved, and the charge is not added to a history.</p> : null}
      <span className="label">1. Where is the battery connected?</span>
      <div className="choices two">
        {choice('battery', 'Green battery terminal', 'For batteries without a BMS: the supply also measures the battery there and its own cut-off ends the charge as a second stop.')}
        {choice('output', 'Red output terminal', 'For packs with their own BMS, as the supply’s manual says: only the controller ends the charge.')}
      </div>
      {terminal === 'battery' && b.has_bms ? <p className="note warn">This battery has a BMS: the supply’s manual puts packs with a BMS on the red output terminal.</p> : null}
      {terminal === 'output' && !b.has_bms ? <p className="note warn">This battery has no BMS: the green battery terminal adds the supply’s own cut-off as a second stop.</p> : null}

      <span className="label">2. Current</span>
      <div className="seg wide" role="group" aria-label="Charge current">
        <button className={mode === 'profile' ? 'on' : ''} aria-pressed={mode === 'profile'} onClick={() => setMode('profile')} data-testid="cur-profile">
          Profile ({def.toFixed(iDig)} A)
        </button>
        <button className={mode === 'own' ? 'on' : ''} aria-pressed={mode === 'own'} onClick={() => setMode('own')} data-testid="cur-own">
          Own current
        </button>
        {canFinish ? (
          <button className={mode === 'finish' ? 'on' : ''} aria-pressed={mode === 'finish'} onClick={() => setMode('finish')} data-testid="cur-finish">
            Finish by…
          </button>
        ) : null}
      </div>
      {mode === 'own' ? (
        <label className="field">
          <span className="label">
            Charge current (A), at most {max.toFixed(iDig)} A
          </span>
          <input type="number" inputMode="decimal" min={0} max={max} step="any" value={ownA} onChange={(e) => setOwnA(e.target.value)} data-testid="cur-own-a" />
        </label>
      ) : null}
      {mode === 'finish' ? (
        <label className="field">
          <span className="label">End by (your local time)</span>
          <input type="datetime-local" value={finish} min={utcToLocalInput(Date.now() + FINISH_MIN_MS)} onChange={(e) => setFinish(e.target.value)} disabled={!utc} data-testid="cur-finish-at" />
          <span className="muted small">
            {utc ? 'At least 10 minutes from now. The controller works out the current from the state of charge, within the profile’s maximum. The check says when it cannot make it.' : 'The controller’s clock is not set yet, so it cannot plan to a time.'}
          </span>
        </label>
      ) : null}

      {canStorage || canEqualize || maintainWhat ? <span className="label">3. Options</span> : null}
      {canStorage ? (
        <div className="row">
          <span className="k">
            Storage charge
            <small className="muted block">
              Only to {isNum(p.cccv?.storage_v) ? `${(p.cccv.storage_v * b.cells).toFixed(2)} V (${p.cccv.storage_v} V per cell)` : 'the storage voltage'}, for a battery that will be stored. The supply cannot discharge: a battery already above it is refused.
            </small>
          </span>
          <span className="v">
            <Toggle label="Storage charge" on={storage} onChange={setStorage} />
          </span>
        </div>
      ) : null}
      {canEqualize ? (
        <div className="row">
          <span className="k">
            Equalize after absorption
            <small className="muted block">
              {p.lead?.equalize ? `${(p.lead.equalize.v_cell * b.cells).toFixed(2)} V for up to ${Math.round(p.lead.equalize.max_s / 60)} min. ` : ''}Only for flooded batteries whose maker allows it; check the electrolyte level before and after.
            </small>
          </span>
          <span className="v">
            <Toggle label="Equalize after absorption" on={equalize} onChange={setEqualize} />
          </span>
        </div>
      ) : null}
      {maintainWhat ? (
        <div className="row">
          <span className="k">
            Maintain when charged
            <small className="muted block">
              {maintainWhat === 'float' ? 'Hold the float voltage until you stop it. Off: the charge ends when absorption ends.' : 'A small trickle current until you stop it. Off: the charge ends when it is full.'}
            </small>
          </span>
          <span className="v">
            <Toggle label="Maintain when charged" on={maintain} onChange={setMaintain} />
          </span>
        </div>
      ) : null}
      {p.method === 'nickel' ? (
        <p className="note warn">
          Nickel batteries are the exception: a constant current does not stop by itself when they are full. The voltage cap, the supply’s OVP, OCP and cut-off temperature, the timer and the Ah limit stand in for it, and charging faster than C/10 needs the probe on the battery.
        </p>
      ) : null}

      <span className="label">Recording</span>
      <RecordOptionsField value={record} onChange={setRecord} defaults={{ channels: CHARGE_CHANNELS, step_s: CHARGE_STEP_S }} label="Record this charge" what="the charge" serverEstimate={fresh ? (check?.c.record_estimate_s ?? null) : null} testId="charge-record" />

      <p className="small muted">
        Before the check: the output is off, the battery is connected with a fuse in the line, and nothing else charges or loads it. The check measures the battery at rest and applies every rule of the profile; nothing is switched on.
      </p>
      {problem && terminal === null ? null : problem ? <p className="note warn">{problem}</p> : null}
      {error ? (
        <p className="note bad" role="alert" data-testid="check-error">
          {error}
        </p>
      ) : null}
      {check ? (
        <>
          {!fresh ? <p className="note warn">The choices changed since this check: check again before starting.</p> : null}
          <div className={fresh ? '' : 'oldcheck'}>
            <CheckResult c={check.c} cells={b.cells} method={p.method} iDig={iDig} />
          </div>
        </>
      ) : null}
    </Modal>
  );
}
