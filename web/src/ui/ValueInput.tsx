/* A setpoint: the value (tap it for the keypad), a slider, and − / + buttons with a selector for
   their step (windtunnel D38). The compact one is only − value +. While the slider moves, values go out at most every 150 ms
   (the last position always); the dragged position is shown until the device's value catches
   up, or the device's value again when it was refused. */
import { useEffect, useRef, useState, type CSSProperties, type ReactNode } from 'react';
import { clamp, fmt, roundTo, stepDigits } from '../lib/format';
import { Icon } from '../lib/icons';
import { keypad } from './dialogs';

export interface ValueInputProps {
  label: string;
  unit: string;
  /** the device's setpoint (null when unknown) */
  value: number | null;
  min: number;
  max: number;
  digits: number;
  /** the steps the − and + buttons can use; the first is the default (a compact one has only that) */
  steps: number[];
  /** CSS colour variable of the quantity, e.g. "--c-v" */
  color: string;
  disabled?: boolean;
  /** a line under the slider */
  note?: ReactNode;
  /** sends a value; resolves false when it was refused (the caller shows why) */
  send: (v: number) => Promise<boolean>;
  testId?: string;
  /** only the value between − and +, for secondary values (the supply's protection) */
  compact?: boolean;
}

export function ValueInput({ label, unit, value, min, max, digits, steps, color, disabled, note, send, testId, compact }: ValueInputProps) {
  const [local, setLocal] = useState<number | null>(null);
  const [chosen, setStep] = useState(steps[0]);
  const step = steps.includes(chosen) ? chosen : steps[0];
  const lastSent = useRef(0);
  const trailing = useRef<ReturnType<typeof setTimeout> | null>(null);
  const latest = useRef(0);
  const settled = useRef(false);

  // the device's value caught up with the dragged one, or the last one was answered
  useEffect(() => {
    if (local === null) return;
    if (settled.current || (value !== null && Math.abs(value - local) < 10 ** -digits / 2)) {
      setLocal(null);
      settled.current = false;
    }
  }, [value, local, digits]);

  useEffect(() => () => {
    if (trailing.current) clearTimeout(trailing.current);
  }, []);

  const push = (v: number, atOnce: boolean) => {
    v = clamp(roundTo(v, 10 ** -digits), min, max);
    setLocal(v);
    settled.current = false;
    if (trailing.current) clearTimeout(trailing.current);
    trailing.current = null;
    const id = ++latest.current;
    const go = () => {
      lastSent.current = performance.now();
      trailing.current = null;
      void send(v).then((ok) => {
        if (id !== latest.current) return;
        if (ok) settled.current = true;
        else setLocal(null);
      });
    };
    const wait = atOnce ? 0 : 150 - (performance.now() - lastSent.current);
    if (wait <= 0) go();
    else trailing.current = setTimeout(go, wait);
  };

  const shown = local ?? value;
  const base = shown ?? min;
  const pct = max > min ? ((clamp(base, min, max) - min) / (max - min)) * 100 : 0;
  const off = disabled || shown === null;
  const valueButton = (
    <button
      className="vin-value num"
      disabled={disabled}
      aria-label={`${label}: ${fmt(shown, digits)} ${unit}. Tap to type a value.`}
      data-testid={testId ? `${testId}-value` : undefined}
      onClick={() =>
        keypad({
          title: label,
          unit,
          value: shown,
          min,
          max,
          dig: digits,
          onOk: (v) => push(v, true),
        })
      }
    >
      {fmt(shown, digits)}
      <small>{unit}</small>
    </button>
  );
  const down = (
    <button className="btn icon" disabled={off} aria-label={`${label} down by ${step} ${unit}`} onClick={() => push(base - step, true)}>
      <Icon name="minus" />
    </button>
  );
  const up = (
    <button className="btn icon" disabled={off} aria-label={`${label} up by ${step} ${unit}`} onClick={() => push(base + step, true)}>
      <Icon name="plus" />
    </button>
  );
  const style = { '--q': `var(${color})` } as CSSProperties;
  if (compact)
    return (
      <div className={`vin compact${disabled ? ' off' : ''}`} style={style} data-testid={testId}>
        <span className="label">{label}</span>
        <div className="vin-steps">
          {down}
          {valueButton}
          {up}
        </div>
      </div>
    );
  return (
    <div className={`vin${disabled ? ' off' : ''}`} style={style} data-testid={testId}>
      <div className="vin-head">
        <span className="vin-label">{label}</span>
        {valueButton}
      </div>
      <input
        type="range"
        min={min}
        max={max}
        step={10 ** -digits}
        value={clamp(base, min, max)}
        disabled={disabled}
        aria-label={`${label} slider`}
        style={{ '--pct': `${pct}%` } as CSSProperties}
        onChange={(e) => push(Number(e.target.value), false)}
      />
      <div className="vin-steps">
        {down}
        <div className="seg" role="group" aria-label={`Step of − and + for ${label}`} data-testid={testId ? `${testId}-steps` : undefined}>
          {[...steps]
            .sort((a, b) => a - b)
            .map((x) => (
              <button key={x} className={x === step ? 'on' : ''} aria-pressed={x === step} disabled={disabled} onClick={() => setStep(x)}>
                {fmt(x, stepDigits(x))} {unit}
              </button>
            ))}
        </div>
        {up}
      </div>
      {note ? <div className="vin-note">{note}</div> : null}
    </div>
  );
}
