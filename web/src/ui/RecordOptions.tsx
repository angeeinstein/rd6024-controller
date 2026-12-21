/* "Record this charge" / "Record this run": a switch, and in a folded part the channels and the
   time step, with the estimate of how long the space allows at this rate. A charge records by
   default (4 channels every 10 s), a run does not (recording.md). */
import { useEffect, useState } from 'react';
import { api } from '../api/client';
import type { RecordOptions, RecSpace } from '../api/types';
import { channelInfo, estimateSeconds, estimateText, fmtLength, REC_CHANNELS, stepText, STEPS_S } from '../lib/recording';
import { Toggle } from './Card';

/** The space for recordings, fetched when the field appears (each time a dialog opens). */
function useSpace(on: boolean): RecSpace | null {
  const [s, setS] = useState<RecSpace | null>(null);
  useEffect(() => {
    if (!on) return;
    let live = true;
    api.recordings().then(
      (r) => live && setS(r.space),
      () => undefined,
    );
    return () => {
      live = false;
    };
  }, [on]);
  return s;
}

export function RecordOptionsField({
  value,
  onChange,
  defaults,
  label,
  what,
  serverEstimate,
  testId,
}: {
  value: RecordOptions | false;
  onChange: (v: RecordOptions | false) => void;
  defaults: { channels: string[]; step_s: number };
  label: string;
  /** "the charge", "the run" */
  what: string;
  /** record_estimate_s of the last check, when it is for these choices */
  serverEstimate?: number | null;
  testId: string;
}) {
  const on = value !== false;
  const space = useSpace(on);
  const cur = value === false ? { ...defaults, name: null } : value;
  const est = serverEstimate ?? estimateSeconds(space, cur.channels.length, cur.step_s);
  const toggleChannel = (c: string) => {
    const has = cur.channels.includes(c);
    const next = has ? cur.channels.filter((x) => x !== c) : REC_CHANNELS.map((x) => x.name).filter((x) => x === c || cur.channels.includes(x));
    if (next.length) onChange({ ...cur, channels: next });
  };
  return (
    <div className="recopt" data-testid={testId}>
      <div className="row">
        <span className="k">
          {label}
          <small className="muted block">
            {on ? `${cur.channels.length} ${cur.channels.length === 1 ? 'channel' : 'channels'}, ${stepText(cur.step_s)}; ${est === null ? 'the room is not known yet' : est < 600 ? `room for only ${fmtLength(est)}: ${what} starts without a recording` : `room for ${estimateText(est).replace(' with the free space', '')}`}. The recording ends 60 s after ${what}.` : `Into the Files screen, with ${what}'s events as markers.`}
          </small>
        </span>
        <span className="v">
          <Toggle label={label} on={on} onChange={(v) => onChange(v ? { ...cur } : false)} />
        </span>
      </div>
      {on ? (
        <details className="recopt-more">
          <summary>Channels and time step</summary>
          <div className="chips" role="group" aria-label="Channels">
            {REC_CHANNELS.map((c) => (
              <button key={c.name} type="button" className={`chip${cur.channels.includes(c.name) ? ' on' : ''}`} aria-pressed={cur.channels.includes(c.name)} onClick={() => toggleChannel(c.name)} data-testid={`${testId}-ch-${c.name}`}>
                {channelInfo(c.name).label}
              </button>
            ))}
          </div>
          <label className="field">
            <span className="label">Time step</span>
            <select value={cur.step_s} onChange={(e) => onChange({ ...cur, step_s: Number(e.target.value) })} data-testid={`${testId}-step`}>
              {STEPS_S.map((s) => (
                <option key={s} value={s}>
                  {stepText(s)}
                </option>
              ))}
            </select>
          </label>
        </details>
      ) : null}
    </div>
  );
}
