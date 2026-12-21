/* The running (or just ended) charge: the phase strip of its method, the engine's sentence,
   V, I, temperature, the state of charge and time remaining, Ah and Wh, the internal
   resistance, the supply's backstop settings (and which of them could not be set), Stop charge,
   and the live chart. STOP in the status bar works as everywhere. */
import { useState, type CSSProperties } from 'react';
import { api, errorMessage } from '../../api/client';
import type { Charge } from '../../api/types';
import { ChartPanel } from '../../chart/ChartPanel';
import { BACKSTOP_TEXT, fmtIr, fmtMs, fmtSoc, outcomeWords, phaseStrip, profileOf } from '../../lib/charge';
import { DASH, fmt, fmtLocal, fmtU, isNum } from '../../lib/format';
import { Icon } from '../../lib/icons';
import { modelInfo } from '../../lib/models';
import { applyState, isStale, selectRecording, useApp } from '../../store/app';
import { navigate } from '../../store/route';
import { fmtLength } from '../../lib/recording';
import { dismissLast, loadLast, useBattery } from '../../store/battery';
import { Row } from '../../ui/Card';
import { HelpButton } from '../../ui/HelpButton';
import { toast } from '../../ui/overlay-store';
import { openStartDialog } from './StartDialog';

function Readout({ label, value, unit, digits, color, stale, testId }: { label: string; value: number | null | undefined; unit: string; digits: number; color: string; stale: boolean; testId: string }) {
  return (
    <div className={`readout${stale ? ' stale' : ''}`} style={{ '--q': `var(${color})` } as CSSProperties}>
      <span className="ro-label">{label}</span>
      <span className="ro-value num" data-testid={testId}>
        {fmt(value, digits)}
        {/* a missing reading is a dash alone */}
        {isNum(value) ? <small>{unit}</small> : null}
      </span>
    </div>
  );
}

export function PhaseStrip({ c }: { c: Charge }) {
  const profiles = useBattery((s) => s.profiles);
  const p = profileOf(profiles, c.profile.id);
  const steps = phaseStrip(c.profile.method, p, c);
  return (
    <ol className="strip" aria-label="Phases of this charge" data-testid="phase-strip">
      {steps.map((s) => (
        <li key={s.key} className={`st ${s.state}`} title={s.hint} aria-current={s.state === 'now' ? 'step' : undefined}>
          <i aria-hidden="true">{s.state === 'done' ? <Icon name="check" size={12} /> : s.state === 'failed' ? '×' : null}</i>
          <span>{s.label}</span>
        </li>
      ))}
    </ol>
  );
}

function stopCharge(): void {
  api.chargeStop().then(
    (r) => {
      // the session ended: show it at once (state.charge becomes null within a second)
      const st = useApp.getState().supply;
      if (st) applyState({ ...st, charge: null, owner: 'manual' });
      if (r.charge) useBattery.setState({ last: r.charge });
      else void loadLast();
    },
    (e: unknown) => toast(`${errorMessage(e)} Use STOP (top right) to switch the output off.`, 'alarm'),
  );
}

/** `ending`: the live state says nothing runs, but this session's result is not fetched yet. */
export function SessionView({ charge: c, ending = false }: { charge: Charge; ending?: boolean }) {
  const stale = useApp(isStale);
  const rec = useApp(selectRecording);
  const model = useApp((s) => modelInfo(s.supply?.psu.model ?? s.status?.psu.model));
  const batteries = useBattery((s) => s.batteries);
  const profiles = useBattery((s) => s.profiles);
  const [stopping, setStopping] = useState(false);
  const running = c.outcome === 'running' && !ending;
  const ended = c.outcome !== 'running';
  const b = c.battery.id ? (batteries?.find((x) => x.id === c.battery.id) ?? null) : null;
  const p = profileOf(profiles, c.profile.id);
  // not current: offline, the supply link not ok, or the session's end still being fetched
  const grey = (stale && running) || ending;
  const vStale = stale || ended || ending;
  const bs = c.backstop;
  const notSet = new Set(bs?.not_set ?? []);
  const iDig = model.i_dig;
  const title = ending ? 'Charge ending' : running ? (c.charged ? 'Charged' : 'Charging') : c.outcome === 'done' ? 'Charge done' : 'Charge stopped';
  const pill = ending ? (
    <span className="pill">ending…</span>
  ) : running ? (
    <span className="pill live">{c.charged ? 'charged' : c.phase_name}</span>
  ) : c.outcome === 'done' ? (
    <span className="pill ok">done</span>
  ) : (
    <span className="pill bad">{c.abort_reason === 'stop' ? 'stopped' : 'aborted'}</span>
  );
  const soc = isNum(c.soc) ? Math.max(0, Math.min(1, c.soc)) : null;
  const irNone = p?.family === 'capacitor' ? 'not measured for supercapacitors' : running ? 'not measured yet' : DASH;
  return (
    <div className="session" data-testid="session">
      <section className={`card sess-card${grey ? ' grey' : ''}`} data-testid="session-card" data-outcome={ending ? 'ending' : c.outcome}>
        <h2>
          {title}: {c.battery.name}
          <span className="sub">{c.profile.name}</span>
          <span className="sp" />
          <span data-testid="session-phase">{pill}</span>
          <HelpButton topic="battery" />
        </h2>
        <PhaseStrip c={c} />
        {ending ? (
          <p className="note" data-testid="session-ending" role="status">
            <b>Ending, fetching the result…</b> The controller reports that no charge runs any more; the values below are the last ones received.
          </p>
        ) : ended ? (
          <p className={`note ${c.outcome === 'done' ? 'ok' : c.abort_reason === 'stop' ? 'warn' : 'bad'}`} data-testid="session-outcome" role="status">
            <b>{outcomeWords(c)}</b>
            <span className="block">{c.text}</span>
          </p>
        ) : (
          <p className="sess-text" data-testid="session-text">
            {c.text}
          </p>
        )}
        <div className="ro-grid">
          <Readout label="Voltage" value={c.v} unit="V" digits={model.v_dig} color="--c-v" stale={vStale} testId="sess-v" />
          <Readout label="Current" value={c.i} unit="A" digits={iDig} color="--c-i" stale={vStale} testId="sess-i" />
          {b && !b.temp_probe && !isNum(c.temp) ? (
            <div className="readout noprobe" style={{ '--q': 'var(--c-t)' } as CSSProperties} data-testid="sess-t">
              <span className="ro-label">Battery temp.</span>
              <span className="muted small">no probe on this battery</span>
            </div>
          ) : (
            <Readout label="Battery temp." value={c.temp} unit="°C" digits={1} color="--c-t" stale={vStale} testId="sess-t" />
          )}
        </div>
        <div className="socbar" role="meter" aria-label="State of charge (estimate)" aria-valuemin={0} aria-valuemax={100} aria-valuenow={soc !== null ? Math.round(soc * 100) : undefined} data-testid="sess-soc">
          <i style={{ width: soc !== null ? `${soc * 100}%` : 0 }} />
          <span>
            <b>{fmtSoc(c.soc)}</b> charged (estimate)
            {running && isNum(c.remaining_ms) && !c.charged ? <> · about {fmtMs(c.remaining_ms)} left</> : null}
            {running && c.charged ? <> · held until you stop it</> : null}
          </span>
        </div>
        <div className="btnrow">
          {running ? (
            <button
              className="btn danger"
              disabled={stopping}
              onClick={() => {
                setStopping(true);
                stopCharge();
                setTimeout(() => setStopping(false), 1500);
              }}
              data-testid="charge-stop"
            >
              <Icon name="power" /> {stopping ? 'Stopping…' : 'Stop charge'}
            </button>
          ) : ending ? null : (
            <>
              <button className="btn" onClick={dismissLast} data-testid="session-close">
                Close
              </button>
              {b && p ? (
                <button className="btn" onClick={() => openStartDialog(b, p)}>
                  Charge again…
                </button>
              ) : null}
            </>
          )}
          {running ? <span className="muted small">Stop charge switches the output off; STOP (top right) also latches it off.</span> : null}
        </div>
        <div className={`kv-grid sess-kv${grey ? ' stale' : ''}`}>
          <Row k="Charged in">
            {fmtU(c.ah, 'Ah', 3)} · {fmtU(c.wh, 'Wh', 1)}
          </Row>
          <Row k="Time">
            {fmtMs(c.elapsed_ms)}
            {running && isNum(c.phase_ms) ? <span className="muted"> · {fmtMs(c.phase_ms)} in {c.phase_name}</span> : null}
          </Row>
          <Row k="Internal resistance" title="Measured in constant current with a short current step: R = ΔV ÷ ΔI, with its uncertainty.">
            <span data-testid="sess-ir">{isNum(c.ir_ohm) ? fmtIr(c.ir_ohm, c.ir_unc_ohm) : irNone}</span>
          </Row>
          <Row k="Charge current · final voltage">
            {fmtU(c.i_charge, 'A', iDig)} · {fmtU(c.v_final, 'V', model.v_dig)}
          </Row>
          {isNum(c.term_a) && c.term_a > 0 ? (
            <Row k="Ends below" title={c.term_raised ? 'The profile’s end current is below what the supply measures reliably (about 0.15 A), so the charge ends at this current and then runs an estimated time more.' : undefined}>
              {fmtU(c.term_a, 'A', iDig)}
              {c.term_raised ? <span className="mini warn">raised</span> : null}
            </Row>
          ) : null}
          <Row k="Terminal">{c.options.terminal === 'battery' ? 'green battery terminal' : 'red output terminal'}</Row>
          <Row k="Started">{c.started_utc ? fmtLocal(Date.parse(c.started_utc), false) : 'clock not set'}</Row>
          {rec && rec.source === 'charge' ? (
            <Row k="Recording">
              <button className="linkbtn" onClick={() => navigate({ tab: 'files' })} data-testid="sess-recording">
                {rec.name} · {fmtLength(rec.elapsed_s)} ›
              </button>
            </Row>
          ) : null}
        </div>
        {/* only while it runs: after the end the supply's own OVP and OCP are back */}
        {bs && running ? (
          <details className="backstop" open={notSet.size > 0} data-testid="backstop">
            <summary>
              <b>Backstop:</b> what the supply does by itself if the controller stops
            </summary>
            <div className="kv-list">
              {(['ovp', 'ocp', 'max_power_w', 'cutoff_current_a', 'cutoff_temp_c'] as const).map((k) => {
                const v = bs[k];
                const unit = k === 'ovp' ? 'V' : k === 'ocp' || k === 'cutoff_current_a' ? 'A' : k === 'max_power_w' ? 'W' : '°C';
                // null: the cut-off current at the supply's lowest value; no cut-off temperature
                // on the red output terminal
                const what = isNum(v) ? `${fmt(v, unit === 'W' ? 1 : unit === 'A' ? iDig : unit === 'V' ? model.v_dig : 1)} ${unit}` : k === 'cutoff_current_a' ? 'the supply’s lowest value' : k === 'cutoff_temp_c' ? 'not used on the red output terminal' : DASH;
                return (
                  <Row key={k} k={BACKSTOP_TEXT[k]}>
                    {notSet.has(k) ? (
                      <span className="warn-text" data-testid={`backstop-notset-${k}`}>
                        {what}: not set on the supply (register not known yet)
                      </span>
                    ) : (
                      what
                    )}
                  </Row>
                );
              })}
            </div>
            {notSet.size ? <p className="muted small">Settings marked “not set” do not protect this charge yet: the controller does not know their registers. Do not count on them.</p> : null}
            <p className="muted small">The supply’s own OVP and OCP from before the charge are put back when it ends.</p>
          </details>
        ) : null}
      </section>
      <ChartPanel title="Voltage and current" />
    </div>
  );
}
