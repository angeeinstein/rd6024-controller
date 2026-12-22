/* Control: what the output does now (V, I, P), the setpoints, the output button, the
   protection values, the power that is available, presets, Local mode, and the live chart. */
import { useEffect, useState, type CSSProperties } from 'react';
import { api, ApiError, errorMessage } from '../api/client';
import type { OutputRequest, Preset, SupplyState } from '../api/types';
import { ChartPanel } from '../chart/ChartPanel';
import { DASH, fmt, fmtDuration, fmtU, isNum, powerDigits } from '../lib/format';
import { Icon } from '../lib/icons';
import { modelInfo } from '../lib/models';
import { applyState, isStale, selectAutoOff, useApp } from '../store/app';
import { AUTO_OFF_PILL, AUTO_OFF_STATE, autoOffSentence, OFF_SENT_TEXT } from '../lib/autooff';
import { devNow } from '../store/clock';
import { confirmDialog } from '../ui/dialogs';
import { HelpButton } from '../ui/HelpButton';
import { toast } from '../ui/overlay-store';
import { OWNER_TEXT } from '../ui/StatusBar';
import { ValueInput } from '../ui/ValueInput';

/** Sends an output request; a refusal (409, 422) is shown as the device's sentence. */
export async function sendOutput(r: OutputRequest): Promise<boolean> {
  try {
    const res = await api.output(r);
    if (res?.state) applyState(res.state);
    return true;
  } catch (e) {
    toast(errorMessage(e), e instanceof ApiError && e.status === 422 ? 'warn' : 'err');
    return false;
  }
}

/** Sets the supply's own OVP/OCP; a refusal is shown as the device's sentence. */
async function sendProtection(p: { ovp?: number; ocp?: number }): Promise<boolean> {
  try {
    const res = await api.protection(p);
    if (res?.state) applyState(res.state);
    return true;
  } catch (e) {
    toast(errorMessage(e), e instanceof ApiError && e.status === 422 ? 'warn' : 'err');
    return false;
  }
}

/** Why the output cannot be changed from here now, or null. */
function blockedReason(s: SupplyState | null, online: boolean): string | null {
  if (!online) return 'No connection to the controller.';
  if (!s) return 'Waiting for the first values from the supply.';
  if (s.stop_latched) return 'STOP is latched. Release it in the red bar above first.';
  if (s.local) return 'Local mode: the front panel has the supply. Tap “Back to remote” first.';
  if (s.owner !== 'manual') return `${OWNER_TEXT[s.owner]}. Stop it first to change the output by hand.`;
  if (s.psu.link === 'none' || s.psu.link === 'lost') return 'The supply does not answer.';
  return null;
}

function Readout({ label, value, unit, digits, color, stale, testId }: { label: string; value: number | null | undefined; unit: string; digits: number; color: string; stale: boolean; testId: string }) {
  return (
    <div className={`readout${stale ? ' stale' : ''}`} style={{ '--q': `var(${color})` } as CSSProperties}>
      <span className="ro-label">{label}</span>
      <span className="ro-value num" data-testid={testId}>
        {fmt(value, digits)}
        <small>{unit}</small>
      </span>
    </div>
  );
}

function useSinceTick(): number {
  const [, t] = useState(0);
  useEffect(() => {
    const id = setInterval(() => t((x) => x + 1), 1000);
    return () => clearInterval(id);
  }, []);
  return devNow();
}

function ReadoutCard() {
  const s = useApp((x) => x.supply);
  const status = useApp((x) => x.status);
  const stale = useApp(isStale);
  const now = useSinceTick();
  const out = s?.out ?? status?.out;
  const m = modelInfo(s?.psu.model ?? status?.psu.model);
  const mode = out?.on === false ? 'OFF' : (out?.mode ?? null);
  const modeText = mode === 'CV' ? 'Constant voltage' : mode === 'CC' ? 'Constant current' : mode === 'OFF' ? 'Off' : DASH;
  const since = s?.cc_cv_since_ms;
  return (
    <section className="card readouts" data-testid="readouts">
      <h2>
        Output
        <span className={`mode ${mode ? mode.toLowerCase() : 'unknown'}${stale ? ' stale' : ''}`} data-testid="mode">
          {modeText}
        </span>
        {mode && mode !== 'OFF' && isNum(since) ? <span className="sub">for {fmtDuration((now - since) / 1000)}</span> : null}
        <span className="sp" />
        <HelpButton topic="control" />
      </h2>
      <div className="ro-grid">
        <Readout label="Voltage" value={out?.v} unit="V" digits={m.v_dig} color="--c-v" stale={stale} testId="ro-v" />
        <Readout label="Current" value={out?.i} unit="A" digits={m.i_dig} color="--c-i" stale={stale} testId="ro-i" />
        <Readout label="Power" value={out?.p} unit="W" digits={powerDigits(out?.p)} color="--c-p" stale={stale} testId="ro-p" />
      </div>
      <div className={`kv-grid${stale ? ' stale' : ''}`}>
        <div className="row">
          <span className="k">Input voltage</span>
          <span className="v">{fmtU(s?.v_in, 'V')}</span>
        </div>
        <div className="row">
          <span className="k">Temperature</span>
          <span className="v" style={{ color: 'var(--c-t)' }}>
            {fmtU(s?.temp_int, '°C', 0)}
            {isNum(s?.temp_ext) ? ` · probe ${fmtU(s?.temp_ext, '°C', 0)}` : ''}
          </span>
        </div>
        <div className="row">
          <span className="k">Charge counted</span>
          <span className="v">
            {fmtU(s?.ah, 'Ah', 3)} · {fmtU(s?.wh, 'Wh', 3)}
          </span>
        </div>
        {s?.battery?.mode ? (
          <div className="row">
            <span className="k">Battery terminal</span>
            <span className="v">{fmtU(s.battery.v, 'V')}</span>
          </div>
        ) : null}
      </div>
    </section>
  );
}

/** How long "Switching on…" waits for the supply's answer before it shows the state as read again. */
const CONFIRM_MS = 3000;

/** The output: a lamp and a sentence say what it does, the button says what a tap does. After a
    tap it says "Switching on…" until the supply itself reports the new state. */
function OutputControl({ reason }: { reason: string | null }) {
  const s = useApp((x) => x.supply);
  const status = useApp((x) => x.status);
  const online = useApp((x) => x.online);
  const out = s?.out ?? status?.out;
  const on = out?.on ?? null;
  const m = modelInfo(s?.psu.model ?? status?.psu.model);
  const [want, setWant] = useState<boolean | null>(null);
  useEffect(() => {
    if (want === null) return;
    if (on === want) {
      setWant(null);
      return;
    }
    const id = setTimeout(() => setWant(null), CONFIRM_MS);
    return () => clearTimeout(id);
  }, [on, want]);
  // the last state read says nothing about the output now
  const unknown = on === null || !online || !s || s.local || s.psu.link === 'none' || s.psu.link === 'lost';
  const busy = want !== null && reason === null;
  const lamp = unknown || busy ? 'warn' : on ? 'live' : s.stop_latched ? 'bad' : '';
  const title = unknown ? 'Output unknown' : busy ? (want ? 'Switching on…' : 'Switching off…') : on ? 'Output is on' : 'Output is off';
  const line =
    reason ??
    (busy
      ? 'Waiting for the supply to confirm.'
      : on
        ? `${fmtU(out?.v, 'V', m.v_dig)} · ${fmtU(out?.i, 'A', m.i_dig)}`
        : `Ready: ${fmtU(out?.v_set, 'V', m.v_dig)}, up to ${fmtU(out?.i_set, 'A', m.i_dig)}`);
  return (
    <div className={`outctl${reason ? ' why' : ''}`} data-testid="out-control">
      <span className={`dot ${lamp}`} aria-hidden="true" />
      <b role="status" data-testid="out-state">
        {title}
      </b>
      <small className={reason ? 'warn-text' : 'muted num'} data-testid="out-line">
        {line}
      </small>
      <button
        className={`btn big ${on ? 'off' : 'go'}`}
        disabled={reason !== null || busy || on === null}
        data-testid="out-switch"
        onClick={() => {
          setWant(!on);
          void sendOutput({ on: !on }).then((ok) => {
            if (!ok) setWant(null);
          });
        }}
      >
        <Icon name="power" size={20} /> {on ? 'Switch off' : 'Switch on'}
      </button>
    </div>
  );
}

function SetpointCard() {
  const s = useApp((x) => x.supply);
  const online = useApp((x) => x.online);
  const status = useApp((x) => x.status);
  const out = s?.out ?? status?.out;
  const m = modelInfo(s?.psu.model ?? status?.psu.model);
  const reason = blockedReason(s, online);
  const blocked = reason !== null;
  const vMax = s?.limits.v_max ?? m.v_max;
  const iMax = s?.limits.i_max ?? m.i_max;
  const pMax = s?.limits.p_max ?? m.p_max;
  const budget = s?.budget ?? null;
  const avail = Math.min(pMax, budget?.available_w ?? Infinity);
  const asked = isNum(out?.v_set) && isNum(out?.i_set) ? out.v_set * out.i_set : null;
  const over = asked !== null && asked > avail + 1e-9;
  // the supply's own protection can be changed whenever the supply is reachable, but not while a
  // charge, a program or constant power owns the output (the firmware refuses it with 409 then)
  const protOff = !online || !s || s.local || s.owner === 'charger' || s.owner === 'sequence' || s.psu.link === 'none' || s.psu.link === 'lost';
  return (
    <section className="card setpoints" data-testid="setpoints">
      <h2>
        Setpoints
        <span className="sp" />
        <LocalButton disabled={!online || !s || s.local || s.owner !== 'manual'} />
      </h2>
      <OutputControl reason={reason} />
      <div className="vinbox">
        <ValueInput
          label="Voltage"
          unit="V"
          value={out?.v_set ?? null}
          min={0}
          max={vMax}
          digits={m.v_dig}
          steps={[0.1, 1, 0.01]}
          color="--c-v"
          disabled={blocked}
          send={(v) => sendOutput({ v_set: v })}
          testId="set-v"
        />
        <ValueInput
          label="Current limit"
          unit="A"
          value={out?.i_set ?? null}
          min={0}
          max={iMax}
          digits={m.i_dig}
          steps={[0.1, 1, 0.01]}
          color="--c-i"
          disabled={blocked}
          send={(v) => sendOutput({ i_set: v })}
          testId="set-i"
        />
      </div>
      <div className="prot">
        <h3>Protection of the supply</h3>
        <span className="muted small">The supply switches the output off by itself above these, even if the controller stops.</span>
        <div className="prot-grid">
          <ValueInput
            label="Over-voltage (OVP)"
            unit="V"
            value={s?.ovp ?? null}
            min={0}
            max={m.v_max + 2}
            digits={m.v_dig}
            steps={[0.5]}
            color="--c-v"
            compact
            disabled={protOff}
            send={(v) => sendProtection({ ovp: v })}
            testId="set-ovp"
          />
          <ValueInput
            label="Over-current (OCP)"
            unit="A"
            value={s?.ocp ?? null}
            min={0}
            max={Math.round(m.i_max * 1.05 * 100) / 100}
            digits={m.i_dig}
            steps={[0.1]}
            color="--c-i"
            compact
            disabled={protOff}
            send={(v) => sendProtection({ ocp: v })}
            testId="set-ocp"
          />
        </div>
      </div>
      <div className="kv-list">
        <div className="row" title="The controller refuses setpoints above these limits (Settings › Limits).">
          <span className="k">Limits</span>
          <span className="v">
            {fmtU(vMax, 'V', 1)} · {fmtU(iMax, 'A', 1)} · {fmtU(pMax, 'W', 0)}
          </span>
        </div>
        <div className="row" title="Voltage setpoint × current limit: the most the output can deliver with these setpoints.">
          <span className="k">V set × I set</span>
          <span className={`v${over ? ' warn-text' : ''}`}>{fmtU(asked, 'W', 1)}</span>
        </div>
        <div className="row" title="V set × I set must stay below what the input can deliver, or the input source shuts down.">
          <span className="k">Available</span>
          <span className="v" data-testid="avail">
            {budget && isNum(budget.available_w)
              ? `${fmt(budget.available_w, 1)} W of ${fmt(budget.source_w, 0)} W${budget.text ? ` (${budget.text})` : ''}`
              : `${fmt(avail, 0)} W (power limit)`}
          </span>
        </div>
      </div>
      <Presets disabled={blocked} />
      <AutoOffLine />
    </section>
  );
}

/** Auto-off for manual mode (the Automation screen has the whole card): its state in one line,
    and the dialog to arm, change or disarm it. The dialog is loaded when it is first opened. */
function AutoOffLine() {
  const a = useApp(selectAutoOff);
  const stale = useApp(isStale);
  if (!a) return null;
  const armed = a.state !== 'disarmed';
  const open = () =>
    void import('./automation/AutoOff').then(
      (m) => m.openAutoOffDialog(),
      () => toast('The auto-off settings could not be loaded. Reload the page and try again.', 'err'),
    );
  return (
    <div className={`aoline${stale ? ' ao-stale' : ''}`} data-testid="ctl-autooff" title={stale ? 'Not current: the last state received.' : undefined}>
      <h3>Auto-off</h3>
      <div className="aoline-row">
        <span className={`pill ${AUTO_OFF_PILL[a.state]}`} data-testid="ctl-autooff-state">
          {AUTO_OFF_STATE[a.state]}
        </span>
        <span className="small aoline-text">{a.state === 'off_sent' ? OFF_SENT_TEXT : armed ? (a.state === 'watching' || a.state === 'paused' ? a.text : autoOffSentence(a.config)) : 'Switches the output off once, when a condition is met: a time, a low current, Ah or Wh, a voltage, the probe.'}</span>
        <button className="btn sm" onClick={open} disabled={a.state === 'off_sent'} data-testid="ctl-autooff-open">
          {armed ? 'Change' : 'Set up'}
        </button>
      </div>
      {a.rearmed ? <span className="muted small">Armed again after a controller restart (the output was still on with the same setpoints).</span> : null}
    </div>
  );
}

function LocalButton({ disabled }: { disabled: boolean }) {
  return (
    <button
      className="btn sm"
      disabled={disabled}
      data-testid="local-on"
      title="Stop talking to the supply so its front panel can be used"
      onClick={() =>
        confirmDialog(
          'Use the front panel (Local)?',
          <>
            <p>The controller stops talking to the supply. Its keypad unlocks within 3 s, so you can use the front panel.</p>
            <p>The values here stay as they were last read and are shown greyed out. Tap “Back to remote” to read the supply again; changes made on the front panel are picked up then.</p>
          </>,
          'Switch to Local',
          () =>
            void api.local(true).then(
              () => toast('Local: the front panel unlocks within 3 s.', 'ok'),
              (e: unknown) => toast(errorMessage(e), 'err'),
            ),
        )
      }
    >
      Local control
    </button>
  );
}

function Presets({ disabled }: { disabled: boolean }) {
  const [presets, setPresets] = useState<Preset[] | null>(null);
  const linkOk = useApp((x) => x.supply?.psu.link === 'ok');
  useEffect(() => {
    if (!linkOk || presets) return;
    api.supply().then(
      (s) => setPresets(s.presets),
      () => undefined,
    );
  }, [linkOk, presets]);
  if (!presets?.length) return null;
  return (
    <div className="presets">
      <h3>Presets</h3>
      <div className="chips">
        {presets.map((p) => (
          <button
            key={p.n}
            className="btn preset"
            disabled={disabled}
            title={`M${p.n}: ${fmtU(p.v, 'V')}, ${fmtU(p.i, 'A')} — tap to recall`}
            onClick={() =>
              void api.presetRecall(p.n).then(
                () => toast(`Preset M${p.n} recalled: ${fmtU(p.v, 'V')}, ${fmtU(p.i, 'A')}.`, 'ok'),
                (e: unknown) => toast(errorMessage(e), 'err'),
              )
            }
          >
            <b>M{p.n}</b>
            <span>{p.name || `${fmt(p.v, 1)} V`}</span>
          </button>
        ))}
      </div>
    </div>
  );
}

export function ControlView() {
  return (
    <div className="control">
      <ReadoutCard />
      <SetpointCard />
      <ChartPanel longRanges />
    </div>
  );
}
