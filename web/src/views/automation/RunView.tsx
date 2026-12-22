/* The running (or just ended) run: its name and kind, the engine's sentence, where it is (step N
   of M, its kind, the repeat passes) or the power against the target, elapsed against the maximum
   duration, V, I and P, the setpoints, Ah and Wh, Stop, the live chart; then the result table and
   its X–Y chart, with the CSV. Ending and finishing are shown as what they are: the output is
   still owned until the supply confirms. STOP in the status bar works as everywhere. */
import { useEffect, useState, type CSSProperties } from 'react';
import { api, errorMessage, RESULTS_CSV_URL } from '../../api/client';
import type { Run, RunResults } from '../../api/types';
import { ChartPanel } from '../../chart/ChartPanel';
import { DASH, fmt, fmtLocal, fmtU, isNum, powerDigits } from '../../lib/format';
import { Icon } from '../../lib/icons';
import { modelInfo } from '../../lib/models';
import { cellText, COLUMN_INFO, endClass, endWords, fmtSec, isActive, KIND_TEXT, runKey, stepLine, xyChoices, xyPoints } from '../../lib/program';
import { applyState, isStale, useApp } from '../../store/app';
import { dismissLast, loadLast, loadProgram, loadRunProgram, refreshProgram, useAutomation } from '../../store/automation';
import { Row } from '../../ui/Card';
import { HelpButton } from '../../ui/HelpButton';
import { toast } from '../../ui/overlay-store';
import { CheckStart } from './Check';
import { StepList } from './Programs';
import { XyChart } from './XyChart';

function Readout({ label, value, unit, digits, color, stale, testId }: { label: string; value: number | null | undefined; unit: string; digits: number; color: string; stale: boolean; testId: string }) {
  return (
    <div className={`readout${stale ? ' stale' : ''}`} style={{ '--q': `var(${color})` } as CSSProperties}>
      <span className="ro-label">{label}</span>
      <span className="ro-value num" data-testid={testId}>
        {fmt(value, digits)}
        {isNum(value) ? <small>{unit}</small> : null}
      </span>
    </div>
  );
}

function stopRun(): void {
  api.runStop().then(
    (r) => {
      if (r.run) {
        useAutomation.setState({ last: r.run });
        const st = useApp.getState().supply;
        if (st) applyState({ ...st, run: isActive(r.run) ? r.run : null });
      } else void loadLast();
    },
    (e: unknown) => toast(`${errorMessage(e)} Use STOP (top right) to switch the output off.`, 'alarm'),
  );
}

const OUTCOME_PILL: Record<Run['outcome'], [string, string]> = {
  running: ['running', 'live'],
  finishing: ['finishing…', ''],
  ending: ['ending…', ''],
  done: ['done', 'ok'],
  aborted: ['stopped', 'bad'],
};

/** `fetching`: the live state says nothing runs, but this run's end is not fetched yet. */
export function RunView({ run: r, fetching = false }: { run: Run; fetching?: boolean }) {
  const stale = useApp(isStale);
  const model = useApp((s) => modelInfo(s.supply?.psu.model ?? s.status?.psu.model));
  const programs = useAutomation((s) => s.programs);
  const results = useAutomation((s) => (s.results?.key === runKey(r) ? s.results.data : null));
  // the steps the run executes, by run id (never the library's copy, which may have changed)
  const program = useAutomation((s) => (typeof r.id === 'number' ? (s.runPrograms[r.id] ?? null) : null));
  useEffect(() => {
    void loadRunProgram(r);
  }, [r.id, r.kind]);
  // "Run it again" starts the saved program as it is now: the library's copy
  const saved = useAutomation((s) => (r.program_id ? (s.cache[r.program_id]?.program ?? null) : null));
  const ended0 = r.outcome === 'done' || r.outcome === 'aborted';
  useEffect(() => {
    if (r.program_id && ended0) loadProgram(r.program_id).catch(() => undefined);
  }, [r.program_id, ended0]);
  const lastError = useAutomation((s) => s.lastError);
  const [stopping, setStopping] = useState(false);
  const running = r.outcome === 'running' && !fetching;
  const ending = r.outcome === 'ending' || r.outcome === 'finishing' || fetching;
  const ended = r.outcome === 'done' || r.outcome === 'aborted';
  const grey = (stale && running) || ending;
  const vStale = stale || !running;
  const info = r.program_id ? programs?.find((p) => p.id === r.program_id) : null;
  const what = r.kind === 'power' ? 'Constant power' : 'Program';
  const title = ended ? (r.outcome === 'done' ? `${what} done` : `${what} stopped`) : ending ? `${what} ending` : `${what} running`;
  const [pillText, pillClass] = fetching ? ['ending…', ''] : r.outcome === 'aborted' && r.end !== 'stop' ? ['aborted', 'bad'] : OUTCOME_PILL[r.outcome];
  const sub = r.kind === 'power' ? (r.power ? `${fmt(r.power.target_w, 1)} W, adjusting ${r.power.adjust === 'v' ? 'the voltage' : 'the current'}` : 'constant power') : info ? (info.builtin ? 'built-in example' : 'saved program') : r.program_id ? 'saved program' : 'quick start';
  const el = isNum(r.elapsed_ms) ? r.elapsed_ms / 1000 : null;
  const frac = el !== null && isNum(r.max_duration_s) && r.max_duration_s > 0 ? Math.min(1, el / r.max_duration_s) : null;
  // A run that is done fills the bar, however long before the maximum it was.
  const bar = ended && r.outcome === 'done' ? 1 : frac;
  const line = stepLine(r);
  return (
    <div className="session run" data-testid="run">
      <section className={`card sess-card run-card${grey ? ' grey' : ''}`} data-testid="run-card" data-outcome={fetching ? 'ending' : r.outcome} data-end={r.end ?? ''}>
        <h2>
          {title}: {r.name}
          <span className="sub">{sub}</span>
          <span className="sp" />
          <span className={`pill ${pillClass}`} data-testid="run-pill">
            {pillText}
          </span>
          <HelpButton topic="automation" />
        </h2>
        {fetching && lastError ? (
          <div className="note warn" role="alert" data-testid="run-fetch-failed">
            <b>The result of this run could not be fetched.</b> {lastError} The controller reports that no run owns the output any more; the values below are the last ones received.
            <div className="btnrow">
              <button className="btn" onClick={() => void loadLast()} data-testid="run-fetch-again">
                Try again
              </button>
              <button className="btn" onClick={dismissLast} data-testid="run-fetch-close">
                Close
              </button>
            </div>
          </div>
        ) : fetching ? (
          <p className="note" role="status" data-testid="run-ending">
            <b>Ending, fetching the result…</b> The controller reports that no run owns the output any more; the values below are the last ones received.
          </p>
        ) : r.outcome === 'ending' ? (
          <p className="note warn" role="status" data-testid="run-ending">
            <b>Ending, waiting for the supply to confirm the off.</b> The output stays with the run until a reading shows it off (at most 30 s; then STOP is latched and an alarm says so). {r.text}
          </p>
        ) : r.outcome === 'finishing' ? (
          <p className="note" role="status" data-testid="run-ending">
            <b>Finishing, waiting for the supply to confirm the last setpoints.</b> Then the output goes back to manual control, still on as the program left it. {r.text}
          </p>
        ) : ended ? (
          <p className={`note ${endClass(r)}`} role="status" data-testid="run-outcome">
            <b>{endWords(r)}</b>
            <span className="block">{r.text}</span>
          </p>
        ) : (
          <p className="sess-text" data-testid="run-text">
            {r.text}
          </p>
        )}
        {line && running && r.step ? (
          <div className="run-step" data-testid="run-step" aria-label={line}>
            <span className="mini live">
              step {r.step.index + 1} of {r.step.count}
            </span>
            <span className="mini">{KIND_TEXT[r.step.kind] ?? r.step.kind}</span>
            {r.step.repeat.map((x, k) => (
              <span key={k} className="mini" title={k ? 'a repeat inside a repeat' : 'a repeat'}>
                pass {x.pass} of {x.times}
              </span>
            ))}
          </div>
        ) : null}
        {program && r.kind === 'program' ? (
          <details className="run-steps" open={!ended && program.steps.length <= 12}>
            <summary>The program’s steps</summary>
            <StepList p={program} current={running && r.step ? r.step.index : null} />
          </details>
        ) : null}
        {r.kind === 'power' && r.power ? (
          <div className="socbar pbar" role="meter" aria-label="Power against the target" aria-valuemin={0} aria-valuemax={r.power.target_w} aria-valuenow={isNum(r.power.p_w) ? r.power.p_w : undefined} data-testid="run-power">
            <i style={{ width: isNum(r.power.p_w) ? `${Math.min(100, (r.power.p_w / r.power.target_w) * 100)}%` : 0 }} />
            <span>
              <b>{fmtU(r.power.p_w, 'W', powerDigits(r.power.p_w))}</b> of {fmtU(r.power.target_w, 'W', powerDigits(r.power.target_w))} target
            </span>
          </div>
        ) : null}
        <div className="socbar tbar" role="progressbar" aria-label="Time against the maximum duration" aria-valuemin={0} aria-valuemax={100} aria-valuenow={bar !== null ? Math.round(bar * 100) : undefined} data-testid="run-time">
          <i style={{ width: bar !== null ? `${bar * 100}%` : 0 }} />
          <span>
            <b>{fmtSec(el)}</b>
            {bar === 1 && ended ? ', finished' : isNum(r.max_duration_s) ? ` of at most ${fmtSec(r.max_duration_s)}` : r.kind === 'power' ? ', until stopped' : ''}
          </span>
        </div>
        <div className="ro-grid">
          <Readout label="Voltage" value={r.v} unit="V" digits={model.v_dig} color="--c-v" stale={vStale} testId="run-v" />
          <Readout label="Current" value={r.i} unit="A" digits={model.i_dig} color="--c-i" stale={vStale} testId="run-i" />
          <Readout label="Power" value={r.p} unit="W" digits={powerDigits(r.p)} color="--c-p" stale={vStale} testId="run-p" />
        </div>
        <div className="btnrow">
          {running ? (
            <button
              className="btn danger"
              disabled={stopping}
              onClick={() => {
                setStopping(true);
                stopRun();
                setTimeout(() => setStopping(false), 1500);
              }}
              data-testid="run-stop"
            >
              <Icon name="power" /> {stopping ? 'Stopping…' : 'Stop'}
            </button>
          ) : ended ? (
            <button className="btn" onClick={dismissLast} data-testid="run-close">
              Close
            </button>
          ) : null}
          {running ? <span className="muted small">Stop switches the output off; STOP (top right) also latches it off.</span> : null}
        </div>
        {ended && r.program_id ? (
          <details className="again">
            <summary>Run it again</summary>
            <CheckStart recordable request={{ program_id: r.program_id }} testId="run-again" version={saved ? JSON.stringify(saved) : ''} refresh={() => refreshProgram(r.program_id as string)} />
          </details>
        ) : null}
        <div className={`kv-grid sess-kv${grey ? ' stale' : ''}`}>
          <Row k={ended ? 'Last setpoints' : 'Setpoints'}>
            <span data-testid="run-setpoints">
              {fmtU(r.v_set, 'V', model.v_dig)} · {fmtU(r.i_set, 'A', model.i_dig)} · {r.on === null ? DASH : r.on ? 'output on' : 'output off'}
            </span>
          </Row>
          <Row k="Delivered" title="Counted by the run since it started, only while the output was on.">
            {fmtU(r.ah, 'Ah', 3)} · {fmtU(r.wh, 'Wh', 2)}
          </Row>
          {r.rows > 0 ? <Row k="Points measured">{r.rows}</Row> : null}
          {isNum(r.missed_ms) && r.missed_ms > 0 ? (
            <Row k="Without readings" title="Time without readings from the supply: not counted in Ah and Wh.">
              <span className="warn-text">{fmtSec(r.missed_ms / 1000)}</span>
            </Row>
          ) : null}
          <Row k="At the end">{r.end_off ? 'the output goes off' : 'the output stays on, back in manual control'}</Row>
          <Row k="Started">{r.started_utc ? fmtLocal(Date.parse(r.started_utc), false) : 'clock not set'}</Row>
        </div>
      </section>
      <ChartPanel title="Voltage and current" />
      {r.rows > 0 || results?.rows.length ? <ResultsCard r={r} res={results} /> : null}
    </div>
  );
}

const AXIS_COLOR: Record<string, string> = { v: '--c-v', v_set: '--c-v', i: '--c-i', i_set: '--c-i', p: '--c-p' };

export function ResultsCard({ r, res }: { r: Run; res: RunResults | null }) {
  const err = useAutomation((s) => s.resultsError);
  const choices = res ? xyChoices(res) : [];
  const [view, setView] = useState<string | null>(null);
  const ch = choices.find((c) => c.key === view) ?? choices[0] ?? null;
  const pts = res && ch ? xyPoints(res, ch.x, ch.y) : [];
  const axis = (c: string) => ({ label: COLUMN_INFO[c]?.label ?? c, unit: COLUMN_INFO[c]?.unit ?? '', digits: COLUMN_INFO[c]?.digits ?? 2, color: AXIS_COLOR[c] ?? '--accent' });
  const shownCols = res ? res.columns.filter((c) => c !== 'at_stop') : [];
  return (
    <section className="card results" data-testid="results">
      <h2>
        Result table
        <span className="sub">
          {res ? `${res.rows.length} ${res.rows.length === 1 ? 'row' : 'rows'}` : 'loading…'}
          {isActive(r) ? ' · grows as points are measured' : ''}
        </span>
        <span className="sp" />
        {/* the controller names the file (Content-Disposition) */}
        <a className="btn sm" href={RESULTS_CSV_URL} download data-testid="results-csv" title="Download the table as a CSV file">
          <Icon name="download" /> CSV
        </a>
        <HelpButton topic="automation" />
      </h2>
      {err ? <p className="note bad">{err}</p> : null}
      {choices.length > 1 ? (
        <div className="seg" role="group" aria-label="Chart view">
          {choices.map((c) => (
            <button key={c.key} className={c.key === ch?.key ? 'on' : ''} aria-pressed={c.key === ch?.key} onClick={() => setView(c.key)} data-testid={`xy-${c.key}`}>
              {c.label}
            </button>
          ))}
        </div>
      ) : null}
      {ch ? <XyChart points={pts} x={axis(ch.x)} y={axis(ch.y)} testId="results-xy" /> : null}
      {res ? (
        <div className="tablewrap rtable">
          <table className="tbl" data-testid="results-table">
            <thead>
              <tr>
                {shownCols.map((c) => (
                  <th key={c} className={c === 'cc' ? '' : 'r'}>
                    {COLUMN_INFO[c]?.label ?? c}
                    {COLUMN_INFO[c]?.unit ? ` (${COLUMN_INFO[c].unit})` : ''}
                  </th>
                ))}
              </tr>
            </thead>
            <tbody>
              {res.rows.map((row, k) => {
                const stop = row[res.columns.indexOf('at_stop')] === true;
                return (
                  <tr key={k} className={stop ? 'atstop' : ''} title={stop ? 'The reading that ended the run (one reading, not an average)' : undefined}>
                    {shownCols.map((c) => (
                      <td key={c} className={c === 'cc' ? '' : 'r num'}>
                        {cellText(c, row[res.columns.indexOf(c)])}
                      </td>
                    ))}
                  </tr>
                );
              })}
            </tbody>
          </table>
        </div>
      ) : null}
      {res?.rows.some((x) => x[res.columns.indexOf('at_stop')] === true) ? <p className="muted small">The marked last row is the single reading that ended the run (a stop condition), not an average.</p> : null}
    </section>
  );
}
