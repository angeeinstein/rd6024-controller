/* A condition (what, above or below a value, or the mode, and how long it must hold) and a list
   of them (abort_if, stop_if, constant power's abort conditions). Problems the controller names
   for a condition are shown under it. */
import type { Condition, Quantity } from '../../api/types';
import { Icon } from '../../lib/icons';
import { condBelow, problemBody, QUANTITY_SHORT, QUANTITY_UNIT } from '../../lib/program';
import { DurationInput, NumInput } from './fields';

const QUANTITIES = Object.keys(QUANTITY_SHORT) as Quantity[];

export function ConditionFields<C extends Condition>({ c, onChange, testId }: { c: C; onChange: (c: C) => void; testId?: string }) {
  // the direction is the field that is present, not the one with a value: emptying the value
  // keeps it (only the choice below changes it)
  const above = c.what !== 'mode' && !condBelow(c);
  const val = above ? c.above : c.below;
  const setWhat = (what: Quantity) => {
    if (what === 'mode') onChange({ ...c, what, is: 'cc', above: undefined, below: undefined });
    else if (c.what === 'mode') onChange({ ...c, what, is: undefined, above: 1, below: undefined });
    else onChange({ ...c, what });
  };
  return (
    <span className="cond-fields" data-testid={testId}>
      <select aria-label="Quantity" value={c.what} onChange={(e) => setWhat(e.target.value as Quantity)} data-testid={testId ? `${testId}-what` : undefined}>
        {QUANTITIES.map((q) => (
          <option key={q} value={q}>
            {QUANTITY_SHORT[q]}
          </option>
        ))}
      </select>
      {c.what === 'mode' ? (
        <select aria-label="Mode" value={c.is ?? 'cc'} onChange={(e) => onChange({ ...c, is: e.target.value as 'cc' | 'cv' })}>
          <option value="cc">is constant current (CC)</option>
          <option value="cv">is constant voltage (CV)</option>
        </select>
      ) : (
        <>
          <select aria-label="Above or below" value={above ? 'above' : 'below'} onChange={(e) => onChange(e.target.value === 'above' ? { ...c, above: val ?? null, below: undefined } : { ...c, below: val ?? null, above: undefined })}>
            <option value="above">above</option>
            <option value="below">below</option>
          </select>
          <NumInput value={val} onChange={(v) => onChange(above ? { ...c, above: v } : { ...c, below: v })} label="Value" unit={QUANTITY_UNIT[c.what]} testId={testId ? `${testId}-value` : undefined} />
        </>
      )}
      <span className="muted small">for</span>
      <DurationInput value={c.for_s ?? 0} onChange={(v) => onChange({ ...c, for_s: v ?? 0 })} label="For at least" testId={testId ? `${testId}-for` : undefined} />
    </span>
  );
}

export function ConditionList({ list, onChange, problems, testId, empty, addLabel }: { list: Condition[]; onChange: (l: Condition[]) => void; problems?: Map<number, string[]>; testId: string; empty: string; addLabel: string }) {
  return (
    <div className="cond-list" data-testid={testId}>
      {!list.length ? <p className="muted small">{empty}</p> : null}
      {list.map((c, k) => (
        <div key={k} className={`cond-row${problems?.get(k)?.length ? ' bad' : ''}`}>
          <ConditionFields c={c} onChange={(x) => onChange(list.map((y, j) => (j === k ? x : y)))} testId={`${testId}-${k}`} />
          <button type="button" className="iconbtn" aria-label="Remove this condition" onClick={() => onChange(list.filter((_, j) => j !== k))}>
            <Icon name="trash" />
          </button>
          {problems?.get(k)?.map((p) => (
            <span key={p} className="err-text small block">
              {problemBody(p.replace(/^(abort_if|stop_if)\[\d+\](\.\w+)?: /, ''))}
            </span>
          ))}
        </div>
      ))}
      {list.length < 8 ? (
        <button type="button" className="btn sm" onClick={() => onChange([...list, { what: 'i', above: 1, for_s: 0 }])} data-testid={`${testId}-add`}>
          <Icon name="plus" /> {addLabel}
        </button>
      ) : (
        <p className="muted small">At most 8 conditions.</p>
      )}
    </div>
  );
}
