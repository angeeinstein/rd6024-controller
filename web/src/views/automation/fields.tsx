/* Form fields of the Automation screen: a number with its unit, a duration with a choice of s, min
   or h, and a choice of two or three. A field that is empty gives null (missing, never 0); a
   text that is not a number ("12e") gives NaN, so that nothing can be checked, started or saved
   with it (the typed text stays, marked red). */
import './automation.css';
import { useEffect, useRef, useState, type ReactNode } from 'react';
import { bestUnit, numOf, numText, UNIT_S, type TimeUnit } from '../../lib/program';

export function NumInput({
  value,
  onChange,
  label,
  unit,
  testId,
  min,
  placeholder,
  invalid,
  disabled,
}: {
  value: number | null | undefined;
  onChange: (v: number | null) => void;
  label: string;
  unit?: string;
  testId?: string;
  min?: number;
  placeholder?: string;
  invalid?: boolean;
  disabled?: boolean;
}) {
  const [text, setText] = useState(() => numText(value));
  const mine = useRef<number | null | undefined>(value);
  // a new value from outside (another field, the JSON view): show it, unless it is what was typed
  useEffect(() => {
    if (!Object.is(value, mine.current)) {
      mine.current = value;
      setText(numText(value));
    }
  }, [value]);
  const bad = text.trim() !== '' && numOf(text) === null;
  return (
    <span className="unit-input">
      <input
        type="text"
        inputMode="decimal"
        aria-label={label}
        aria-invalid={bad || invalid ? 'true' : undefined}
        value={text}
        placeholder={placeholder}
        min={min}
        disabled={disabled}
        onChange={(e) => {
          setText(e.target.value);
          const v = e.target.value.trim() === '' ? null : (numOf(e.target.value) ?? NaN);
          mine.current = v;
          onChange(v);
        }}
        data-testid={testId}
      />
      {unit ? <small>{unit}</small> : null}
    </span>
  );
}

/** A duration in seconds, entered in s, min or h. */
export function DurationInput({ value, onChange, label, testId, invalid }: { value: number | null | undefined; onChange: (s: number | null) => void; label: string; testId?: string; invalid?: boolean }) {
  const [unit, setUnit] = useState<TimeUnit>(() => (typeof value === 'number' && value > 0 ? bestUnit(value) : 's'));
  const shown = typeof value === 'number' ? Number((value / UNIT_S[unit]).toPrecision(10)) : null;
  return (
    <span className="dur-input">
      <NumInput value={shown} onChange={(v) => onChange(v === null ? null : Number((v * UNIT_S[unit]).toPrecision(12)))} label={label} testId={testId} invalid={invalid} />
      <select aria-label={`${label}: unit`} value={unit} onChange={(e) => setUnit(e.target.value as TimeUnit)} data-testid={testId ? `${testId}-unit` : undefined}>
        <option value="s">s</option>
        <option value="min">min</option>
        <option value="h">h</option>
      </select>
    </span>
  );
}

export function Field({ label, hint, children, error }: { label: ReactNode; hint?: ReactNode; children: ReactNode; error?: string | null }) {
  return (
    <div className="afield">
      <span className="label">{label}</span>
      {children}
      {hint ? <span className="muted small">{hint}</span> : null}
      {error ? <span className="err-text small">{error}</span> : null}
    </div>
  );
}

export function Seg<T extends string>({ value, options, onChange, label, testId }: { value: T; options: [T, string][]; onChange: (v: T) => void; label: string; testId?: string }) {
  return (
    <div className="seg" role="group" aria-label={label} data-testid={testId}>
      {options.map(([v, l]) => (
        <button key={v} type="button" className={v === value ? 'on' : ''} aria-pressed={v === value} onClick={() => onChange(v)} data-testid={testId ? `${testId}-${v}` : undefined}>
          {l}
        </button>
      ))}
    </div>
  );
}
