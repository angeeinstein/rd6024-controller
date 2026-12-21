/* The quick starts: soft start, timed output and sweep (the controller builds the program from
   two or three fields), and constant power. Each has Check, then Start. */
import { useState, type ReactNode } from 'react';
import type { Condition, PowerRequest, RunRequest, SweepBuilder } from '../../api/types';
import { fmt, isNum } from '../../lib/format';
import { MAX_SWEEP_POINTS, sweepPoints } from '../../lib/program';
import { useApp } from '../../store/app';
import { Card } from '../../ui/Card';
import { Toggle } from '../../ui/Card';
import { CheckStart } from './Check';
import { ConditionList } from './Conditions';
import { DurationInput, Field, NumInput, Seg } from './fields';

/** The first field that is missing or not a number, as a sentence, or null. */
function missing(fields: [string, number | null][]): string | null {
  const f = fields.find(([, v]) => !isNum(v));
  if (!f) return null;
  return f[1] !== null && Number.isNaN(f[1]) ? `${f[0][0].toUpperCase()}${f[0].slice(1)} is not a number.` : `Enter ${f[0]}.`;
}

function QuickCard({ title, sub, testId, children }: { title: string; sub: string; testId: string; children: ReactNode }) {
  return (
    <Card title={title} sub={sub} help="automation" testId={testId} className="qcard">
      {children}
    </Card>
  );
}

export function SoftStartCard() {
  const [v, setV] = useState<number | null>(12);
  const [i, setI] = useState<number | null>(2);
  const [ramp, setRamp] = useState<number | null>(5);
  const problem = missing([
    ['the voltage', v],
    ['the current limit', i],
    ['the ramp time', ramp],
  ]);
  const req: RunRequest | null = problem ? null : { builder: { kind: 'soft_start', v: v!, i: i!, ramp_s: ramp! } };
  return (
    <QuickCard title="Soft start" sub="0 V up to the voltage, then on in manual" testId="q-soft">
      <p className="muted small">Switches on at 0 V and raises the voltage over the ramp time, then leaves the output on and hands it back to you. For motors, capacitors and lamps with a large inrush.</p>
      <div className="fgrid">
        <Field label="Voltage">
          <NumInput value={v} onChange={setV} label="Voltage" unit="V" testId="q-soft-v" />
        </Field>
        <Field label="Current limit">
          <NumInput value={i} onChange={setI} label="Current limit" unit="A" testId="q-soft-i" />
        </Field>
        <Field label="Ramp time" hint="0.1 s to 1 h">
          <DurationInput value={ramp} onChange={setRamp} label="Ramp time" testId="q-soft-t" />
        </Field>
      </div>
      <CheckStart recordable request={req} problem={problem} testId="q-soft-run" />
    </QuickCard>
  );
}

export function TimedCard() {
  const [v, setV] = useState<number | null>(5);
  const [i, setI] = useState<number | null>(1);
  const [on, setOn] = useState<number | null>(600);
  const problem = missing([
    ['the voltage', v],
    ['the current limit', i],
    ['the time', on],
  ]);
  const req: RunRequest | null = problem ? null : { builder: { kind: 'timed_output', v: v!, i: i!, on_s: on! } };
  return (
    <QuickCard title="Timed output" sub="on for a time, then off" testId="q-timed">
      <p className="muted small">Switches on at the voltage and current limit, and off again after the time. If the controller stopped meanwhile, the supply would stay on at these setpoints.</p>
      <div className="fgrid">
        <Field label="Voltage">
          <NumInput value={v} onChange={setV} label="Voltage" unit="V" testId="q-timed-v" />
        </Field>
        <Field label="Current limit">
          <NumInput value={i} onChange={setI} label="Current limit" unit="A" testId="q-timed-i" />
        </Field>
        <Field label="On for" hint="1 s to 30 days">
          <DurationInput value={on} onChange={setOn} label="On for" testId="q-timed-t" />
        </Field>
      </div>
      <CheckStart recordable request={req} problem={problem} testId="q-timed-run" />
    </QuickCard>
  );
}

export function SweepCard() {
  const [of, setOf] = useState<'v' | 'i'>('v');
  const [from, setFrom] = useState<number | null>(0);
  const [to, setTo] = useState<number | null>(5);
  const [step, setStep] = useState<number | null>(0.1);
  const [limit, setLimit] = useState<number | null>(0.4);
  const [settle, setSettle] = useState<number | null>(0.5);
  const [samples, setSamples] = useState<number | null>(3);
  const [compliance, setCompliance] = useState(true);
  const [compFor, setCompFor] = useState<number | null>(0.5);
  const [iAbove, setIAbove] = useState<number | null>(null);
  const [vAbove, setVAbove] = useState<number | null>(null);
  const [pAbove, setPAbove] = useState<number | null>(null);
  const [name, setName] = useState('');
  const u = of === 'v' ? 'V' : 'A';
  const other = of === 'v' ? 'A' : 'V';
  const pts = sweepPoints(from, to, step);
  const problem =
    missing([
      ['where it starts', from],
      ['where it ends', to],
      ['the step', step],
      [of === 'v' ? 'the current limit' : 'the voltage limit', limit],
      ['the settle time', settle],
      ['the number of readings', samples],
      ...(compliance ? ([['how long the compliance must hold', compFor]] as [string, number | null][]) : []),
    ]) ?? (pts && pts.length > MAX_SWEEP_POINTS ? `That is ${pts.length} points; a sweep has at most ${MAX_SWEEP_POINTS}. Use a larger step.` : null);
  const b: SweepBuilder | null = problem
    ? null
    : { kind: 'sweep', of, from: from!, to: to!, step: step!, limit: limit!, settle_s: settle!, samples: samples!, stop_at_compliance: compliance, compliance_for_s: compFor ?? 0.5, stop_i_above: iAbove, stop_v_above: vAbove, stop_p_above: pAbove, name: name.trim() };
  return (
    <QuickCard title="Sweep" sub="step V or I, measure each point" testId="q-sweep">
      <p className="muted small">Sets the {of === 'v' ? 'voltage' : 'current'} point by point with the other one fixed as the limit, and measures each point into a table: an LED’s or a diode’s curve, a solar cell, a load’s resistance.</p>
      <Seg
        value={of}
        options={[
          ['v', 'Sweep the voltage'],
          ['i', 'Sweep the current'],
        ]}
        onChange={setOf}
        label="What to sweep"
        testId="q-sweep-of"
      />
      <div className="fgrid">
        <Field label="From">
          <NumInput value={from} onChange={setFrom} label="From" unit={u} testId="q-sweep-from" />
        </Field>
        <Field label="To">
          <NumInput value={to} onChange={setTo} label="To" unit={u} testId="q-sweep-to" />
        </Field>
        <Field label="Step">
          <NumInput value={step} onChange={setStep} label="Step" unit={u} testId="q-sweep-step" />
        </Field>
        <Field label={of === 'v' ? 'Current limit (compliance)' : 'Voltage limit (compliance)'} hint="Choose what the device can take indefinitely: if the controller stopped, the supply would hold it.">
          <NumInput value={limit} onChange={setLimit} label="Limit" unit={other} testId="q-sweep-limit" />
        </Field>
      </div>
      <p className="muted small" data-testid="q-sweep-points">
        {pts ? `${pts.length} ${pts.length === 1 ? 'point' : 'points'}${pts.length > 1 ? `: ${fmt(pts[0], 3).replace(/\.?0+$/, '')}, ${fmt(pts[1], 3).replace(/\.?0+$/, '')} … ${fmt(pts[pts.length - 1], 3).replace(/\.?0+$/, '')} ${u}` : ''}` : '—'}
      </p>
      <details className="adv">
        <summary>Measuring and stopping</summary>
        <div className="fgrid">
          <Field label="Settle time per point" hint="before the readings">
            <DurationInput value={settle} onChange={setSettle} label="Settle time" testId="q-sweep-settle" />
          </Field>
          <Field label="Readings averaged" hint="1 to 50, 0.2 s each">
            <NumInput value={samples} onChange={setSamples} label="Readings averaged" testId="q-sweep-samples" />
          </Field>
          <Field label="Name (optional)">
            <input type="text" value={name} maxLength={63} onChange={(e) => setName(e.target.value)} aria-label="Name" placeholder={`${of === 'v' ? 'Voltage' : 'Current'} sweep …`} />
          </Field>
        </div>
        <div className="row">
          <span className="k">
            Stop at the compliance
            <small className="muted block">{of === 'v' ? 'Ends when the supply goes into constant current: the device takes the full current limit.' : 'Ends when the supply goes into constant voltage: the voltage limit is reached.'}</small>
          </span>
          <span className="v">
            <Toggle label="Stop at the compliance" on={compliance} onChange={setCompliance} />
          </span>
        </div>
        {compliance ? (
          <Field label="… when it holds for" hint="A capacitive load can show CC for a moment after a step.">
            <DurationInput value={compFor} onChange={setCompFor} label="Compliance holds for" />
          </Field>
        ) : null}
        <div className="fgrid">
          <Field label="Also stop above a current">
            <NumInput value={iAbove} onChange={setIAbove} label="Stop above a current" unit="A" placeholder="not used" />
          </Field>
          <Field label="… a voltage">
            <NumInput value={vAbove} onChange={setVAbove} label="Stop above a voltage" unit="V" placeholder="not used" />
          </Field>
          <Field label="… a power">
            <NumInput value={pAbove} onChange={setPAbove} label="Stop above a power" unit="W" placeholder="not used" />
          </Field>
        </div>
      </details>
      <CheckStart recordable request={b ? { builder: b } : null} problem={problem} testId="q-sweep-run" />
    </QuickCard>
  );
}

export function PowerCard() {
  const limits = useApp((s) => s.supply?.limits ?? null);
  const budget = useApp((s) => s.supply?.budget?.available_w ?? null);
  const [target, setTarget] = useState<number | null>(25);
  const [adjust, setAdjust] = useState<'v' | 'i'>('v');
  const [vMax, setVMax] = useState<number | null>(30);
  const [iMax, setIMax] = useState<number | null>(3);
  const [duration, setDuration] = useState<number | null>(null);
  const [start, setStart] = useState<number | null>(null);
  const [tol, setTol] = useState<number | null>(1);
  const [abortIf, setAbortIf] = useState<Condition[]>([]);
  const cap = Math.min(limits?.p_max ?? Infinity, budget ?? Infinity);
  const env = isNum(vMax) && isNum(iMax) ? vMax * iMax : null;
  const problem = missing([
    ['the target power', target],
    ['the voltage limit', vMax],
    ['the current limit', iMax],
    ['the tolerance', tol],
  ]);
  const req: PowerRequest | null = problem
    ? null
    : { target_w: target!, adjust, v_max: vMax!, i_max: iMax!, start, duration_s: duration ?? 0, tolerance: Number((tol! / 100).toPrecision(6)), abort_if: abortIf, name: '' };
  return (
    <QuickCard title="Constant power" sub="holds V × I at a target" testId="q-power">
      <p className="muted small">Adjusts the voltage (or the current) until the output delivers the target power, and holds it there: heaters, lamps, resistors (adjust V), Peltier elements and LEDs (adjust I).</p>
      <div className="fgrid">
        <Field label="Target power">
          <NumInput value={target} onChange={setTarget} label="Target power" unit="W" testId="q-power-w" />
        </Field>
        <Field label="Adjust">
          <Seg
            value={adjust}
            options={[
              ['v', 'the voltage'],
              ['i', 'the current'],
            ]}
            onChange={(a) => {
              // the start value is a voltage or a current: it does not carry over
              setAdjust(a);
              setStart(null);
            }}
            label="Adjust"
            testId="q-power-adjust"
          />
        </Field>
        <Field label={adjust === 'v' ? 'Voltage ceiling' : 'Voltage (fixed)'} hint={adjust === 'v' ? 'the highest V it sets' : 'V set stays here'}>
          <NumInput value={vMax} onChange={setVMax} label="Voltage limit" unit="V" testId="q-power-vmax" />
        </Field>
        <Field label={adjust === 'v' ? 'Current limit (fixed)' : 'Current ceiling'} hint={adjust === 'v' ? 'I set stays here' : 'the highest I it sets'}>
          <NumInput value={iMax} onChange={setIMax} label="Current limit" unit="A" testId="q-power-imax" />
        </Field>
        <Field label="Run for" hint="empty: until you stop it">
          <DurationInput value={duration} onChange={setDuration} label="Run for" testId="q-power-dur" />
        </Field>
      </div>
      <p className={`small ${env !== null && env > cap + 1e-9 ? 'warn-text' : 'muted'}`} data-testid="q-power-env">
        {env !== null ? `V × I limits = ${fmt(env, 1)} W: what the supply could deliver if the controller stopped. It must stay within ${Number.isFinite(cap) ? `the ${fmt(cap, 0)} W available` : 'the power limit'}.` : null}
      </p>
      <details className="adv">
        <summary>Start value, tolerance, abort conditions</summary>
        <div className="fgrid">
          <Field label={`Start at (${adjust === 'v' ? 'V' : 'A'})`} hint={`empty: ${adjust === 'v' ? '0.5 V' : '0.1 A'}, a soft start`}>
            <NumInput value={start} onChange={setStart} label="Start value" unit={adjust === 'v' ? 'V' : 'A'} placeholder="default" />
          </Field>
          <Field label="Tolerance" hint="0.1 to 20 %; inside it nothing is written">
            <NumInput value={tol} onChange={setTol} label="Tolerance" unit="%" />
          </Field>
        </div>
        <span className="label">Abort when</span>
        <ConditionList list={abortIf} onChange={setAbortIf} testId="q-power-abort" empty="No abort conditions. The limits above and the supply’s own protection still apply." addLabel="Add an abort condition" />
      </details>
      <CheckStart recordable request={req ? { power: req } : null} problem={problem} testId="q-power-run" />
    </QuickCard>
  );
}
