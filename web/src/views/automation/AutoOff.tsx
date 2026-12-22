/* Auto-off in manual mode: the knobs stay with you; the watcher only switches the output off,
   once, when one of its conditions is met, then disarms. The card shows its live state (armed,
   watching with the time on and Ah/Wh, paused while a program, constant power or a charge owns
   the output, switching off), the D15 note after a re-arm on a reboot, and Arm/Change/Disarm. The
   dialog sets the conditions (PUT /api/auto_off). Also opened from the Control screen. */
import { useState, type ReactNode } from 'react';
import { api, errorMessage } from '../../api/client';
import type { AutoOff, AutoOffConfig } from '../../api/types';
import { AUTO_OFF_PILL, AUTO_OFF_STATE, autoOffConditions, OFF_SENT_TEXT } from '../../lib/autooff';
import { fmtLocal, fmtU, isNum, localInputToUtc, utcToLocalInput } from '../../lib/format';
import { Icon } from '../../lib/icons';
import { fmtSec } from '../../lib/program';
import { applyState, isStale, selectAutoOff, useApp } from '../../store/app';
import { Card, Row, Toggle } from '../../ui/Card';
import { Modal } from '../../ui/Modal';
import { openOverlay, toast, type Close } from '../../ui/overlay-store';
import { DurationInput, NumInput } from './fields';
// the dialog can be opened from the Control screen first: its styles come with it
import './automation.css';

export function openAutoOffDialog(): void {
  openOverlay((close) => <AutoOffDialog close={close} />);
}

function show(a: AutoOff): void {
  const st = useApp.getState().supply;
  if (st) applyState({ ...st, auto_off: a });
}

export function disarm(): void {
  api.autoOffDisarm().then(
    (r) => {
      if (r?.auto_off) show(r.auto_off);
      toast('Auto-off disarmed.', 'ok');
    },
    (e: unknown) => toast(errorMessage(e), 'err'),
  );
}

/** The live state of the watcher, as rows (also used by the dialog). */
export function AutoOffState({ a }: { a: AutoOff }) {
  const conds = autoOffConditions(a.config, (ms) => fmtLocal(ms, false));
  return (
    <>
      {a.state === 'off_sent' ? (
        <p className="note warn" role="status" data-testid="ao-offsent">
          <b>{OFF_SENT_TEXT}</b> It is done once a reading shows the output off (if not within 30 s, STOP is latched and an alarm says so).
        </p>
      ) : null}
      <p className={`sess-text${a.state === 'paused' ? ' warn-text' : ''}`} data-testid="ao-text">
        {a.text}
      </p>
      {a.rearmed ? (
        <p className="note" data-testid="ao-rearmed">
          <b>Armed again after a controller restart.</b> The output was still on with the same setpoints, so the watcher went on (D15). Its time conditions keep their moments (the time while the controller restarted counts), and Ah and Wh go on from the stored count plus the time off at the last current, on the safe side.
        </p>
      ) : null}
      {conds.length ? (
        <Row k="Switches off when">
          <span data-testid="ao-conds">
            {conds.map((c, k) => (
              <span key={c} className="block">
                {k ? 'or ' : ''}
                {c}
              </span>
            ))}
          </span>
        </Row>
      ) : null}
      {a.state === 'watching' || a.state === 'paused' || a.state === 'off_sent' ? (
        <>
          <Row k="On since">{a.on_since_utc ? fmtLocal(Date.parse(a.on_since_utc)) : a.state === 'watching' ? 'clock not set' : '—'}</Row>
          <Row k="Delivered since then" title="Counted by the watcher from the output on; a gap without readings longer than 10 s is not counted.">
            {fmtU(a.ah, 'Ah', 3)} · {fmtU(a.wh, 'Wh', 2)}
          </Row>
          {isNum(a.missed_ms) && a.missed_ms > 0 ? (
            <Row k="Without readings (not counted)">
              <span className="warn-text">{fmtSec(a.missed_ms / 1000)}</span>
            </Row>
          ) : null}
        </>
      ) : null}
    </>
  );
}

export function AutoOffCard() {
  const a = useApp(selectAutoOff);
  const stale = useApp(isStale);
  const armed = !!a && a.state !== 'disarmed';
  return (
    <Card
      title="Auto-off"
      sub="for manual mode: switches the output off once"
      help="automation"
      testId="ao-card"
      className={`ao-card${stale ? ' ao-stale' : ''}`}
      actions={
        a ? (
          <span className={`pill ${AUTO_OFF_PILL[a.state]}`} data-testid="ao-state">
            {AUTO_OFF_STATE[a.state]}
          </span>
        ) : null
      }
    >
      {!a ? (
        <p className="muted">The controller reports no auto-off watcher: its firmware may be older than this page, or it had no memory left for the engines at its start.</p>
      ) : (
        <>
          <p className="muted small">You keep the knobs. When one of its conditions is met it switches the output off, once, and disarms. It pauses while a program, constant power or a charge owns the output.</p>
          {stale ? (
            <p className="note small" data-testid="ao-stale">
              Not current: the connection or the supply link is down. This is the last state received.
            </p>
          ) : null}
          <AutoOffState a={a} />
          <div className="btnrow">
            <button className="btn pri" onClick={openAutoOffDialog} disabled={a.state === 'off_sent'} data-testid="ao-arm">
              <Icon name="clock" /> {armed ? 'Change' : 'Set up'}
            </button>
            {armed && a.state !== 'off_sent' ? (
              <button className="btn" onClick={disarm} data-testid="ao-disarm">
                Disarm
              </button>
            ) : null}
          </div>
        </>
      )}
    </Card>
  );
}

interface Form {
  iOn: boolean;
  i: number | null;
  iFor: number | null;
  onOn: boolean;
  onFor: number | null;
  atOn: boolean;
  at: string;
  ahOn: boolean;
  ah: number | null;
  whOn: boolean;
  wh: number | null;
  vOn: boolean;
  v: number | null;
  tOn: boolean;
  t: number | null;
}

function formOf(c: AutoOffConfig | null | undefined): Form {
  const soon = Math.ceil((Date.now() + 3600_000) / 900_000) * 900_000;
  return {
    iOn: isNum(c?.i_below_a),
    i: c?.i_below_a ?? 0.2,
    iFor: c?.i_below_for_s ?? 10,
    onOn: isNum(c?.on_for_s),
    onFor: c?.on_for_s ?? 600,
    atOn: !!c?.at_utc,
    at: c?.at_utc ? utcToLocalInput(Date.parse(c.at_utc)) : utcToLocalInput(soon),
    ahOn: isNum(c?.ah_above),
    ah: c?.ah_above ?? 1,
    whOn: isNum(c?.wh_above),
    wh: c?.wh_above ?? 10,
    vOn: isNum(c?.v_above),
    v: c?.v_above ?? null,
    tOn: isNum(c?.temp_above_c),
    t: c?.temp_above_c ?? 50,
  };
}

/** The config to send, or what is missing. */
export function configOf(f: Form): { config: AutoOffConfig | null; problem: string | null } {
  const c: AutoOffConfig = {};
  const need = (on: boolean, v: number | null, what: string) => (on && !isNum(v) ? (v !== null && Number.isNaN(v) ? `The field for ${what} is not a number.` : `Enter ${what}.`) : null);
  const p =
    need(f.iOn, f.i, 'the current') ??
    need(f.iOn, f.iFor, 'how long the current must stay below') ??
    need(f.onOn, f.onFor, 'the time on') ??
    need(f.ahOn, f.ah, 'the Ah') ??
    need(f.whOn, f.wh, 'the Wh') ??
    need(f.vOn, f.v, 'the voltage') ??
    need(f.tOn, f.t, 'the temperature') ??
    (f.atOn && !localInputToUtc(f.at) ? 'Enter the time of day.' : null);
  if (p) return { config: null, problem: p };
  if (f.iOn) {
    c.i_below_a = f.i;
    c.i_below_for_s = f.iFor;
  }
  if (f.onOn) c.on_for_s = f.onFor;
  if (f.atOn) c.at_utc = localInputToUtc(f.at);
  if (f.ahOn) c.ah_above = f.ah;
  if (f.whOn) c.wh_above = f.wh;
  if (f.vOn) c.v_above = f.v;
  if (f.tOn) c.temp_above_c = f.t;
  if (!Object.keys(c).length) return { config: null, problem: 'Choose at least one condition.' };
  return { config: c, problem: null };
}

function AutoOffDialog({ close }: { close: Close }) {
  const a = useApp(selectAutoOff);
  const clock = useApp((s) => !!s.status?.utc);
  const owner = useApp((s) => s.supply?.owner ?? s.status?.owner ?? 'manual');
  const [f, setF] = useState<Form>(() => formOf(a?.state !== 'disarmed' ? a?.config : null));
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const set = (p: Partial<Form>) => setF({ ...f, ...p });
  const { config, problem } = configOf(f);
  const arm = () => {
    if (!config) return;
    setBusy(true);
    setError(null);
    api.autoOffArm(config).then(
      (r) => {
        show(r.auto_off);
        toast('Auto-off armed.', 'ok');
        close();
      },
      (e: unknown) => {
        setBusy(false);
        setError(errorMessage(e));
      },
    );
  };
  const line = (on: boolean, toggle: (v: boolean) => void, label: string, hint: string, fields: ReactNode, testId: string) => (
    <div className={`ao-cond${on ? ' on' : ''}`} data-testid={testId}>
      <div className="row">
        <span className="k">
          <b>{label}</b>
          <small className="muted block">{hint}</small>
        </span>
        <span className="v">
          <Toggle label={label} on={on} onChange={toggle} />
        </span>
      </div>
      {on ? <div className="ao-fields">{fields}</div> : null}
    </div>
  );
  return (
    <Modal
      title={a && a.state !== 'disarmed' ? 'Change auto-off' : 'Arm auto-off'}
      close={close}
      form
      help="automation"
      testId="ao-dialog"
      footer={
        <>
          <button className="btn" onClick={close}>
            Cancel
          </button>
          <button className="btn pri" disabled={!config || busy} onClick={arm} data-testid="ao-save">
            {busy ? 'Arming…' : 'Arm'}
          </button>
        </>
      }
    >
      <p className="small muted">The output switches off when <b>any</b> of the chosen conditions is met, once; then auto-off is disarmed and you can switch on again. Missing readings never switch off by themselves; the timer and the clock time need none.</p>
      {owner !== 'manual' ? <p className="note warn small">Something else owns the output now: auto-off pauses until it is manual and on again.</p> : null}
      {a?.state === 'watching' ? (
        <p className="note small" data-testid="ao-keeps">
          It is watching now: a change sets the new conditions only. The time on and the Ah/Wh so far are kept.
        </p>
      ) : null}
      {line(
        f.iOn,
        (v) => set({ iOn: v }),
        'Current below',
        'For a load that is done when it draws little (a charger without its own cut-off, a heater with a thermostat).',
        <>
          <NumInput value={f.i} onChange={(v) => set({ i: v })} label="Current below" unit="A" testId="ao-i" />
          <span className="muted small">for</span>
          <DurationInput value={f.iFor} onChange={(v) => set({ iFor: v })} label="Current below for" testId="ao-i-for" />
        </>,
        'ao-c-i',
      )}
      {line(f.onOn, (v) => set({ onOn: v }), 'On for', 'A timed output in manual mode: counted from when the output comes on.', <DurationInput value={f.onFor} onChange={(v) => set({ onFor: v })} label="On for" testId="ao-on" />, 'ao-c-on')}
      {line(
        f.atOn,
        (v) => set({ atOn: v }),
        'At a time of day',
        clock ? 'Your local time. A correction of the controller’s clock moves it.' : 'The controller’s clock is not set yet, so this is refused.',
        <input type="datetime-local" value={f.at} onChange={(e) => set({ at: e.target.value })} aria-label="Switch off at" data-testid="ao-at" />,
        'ao-c-at',
      )}
      {line(f.ahOn, (v) => set({ ahOn: v }), 'Charge delivered above', 'Ah counted from the output on.', <NumInput value={f.ah} onChange={(v) => set({ ah: v })} label="Ah above" unit="Ah" testId="ao-ah" />, 'ao-c-ah')}
      {line(f.whOn, (v) => set({ whOn: v }), 'Energy delivered above', 'Wh counted from the output on.', <NumInput value={f.wh} onChange={(v) => set({ wh: v })} label="Wh above" unit="Wh" testId="ao-wh" />, 'ao-c-wh')}
      {line(f.vOn, (v) => set({ vOn: v }), 'Voltage above', 'One fresh reading above it is enough.', <NumInput value={f.v} onChange={(v) => set({ v })} label="Voltage above" unit="V" testId="ao-v" />, 'ao-c-v')}
      {line(f.tOn, (v) => set({ tOn: v }), 'Probe temperature above', 'The supply’s temperature probe, on the device.', <NumInput value={f.t} onChange={(v) => set({ t: v })} label="Temperature above" unit="°C" testId="ao-t" />, 'ao-c-t')}
      {problem && problem !== 'Choose at least one condition.' ? <p className="note warn small">{problem}</p> : null}
      {error ? (
        <p className="note bad" role="alert" data-testid="ao-error">
          {error}
        </p>
      ) : null}
      <p className="muted small">Auto-off is a convenience, not a limit: if the controller stops, nothing switches off. The setpoints and the supply’s own OVP and OCP are the limits.</p>
    </Modal>
  );
}
