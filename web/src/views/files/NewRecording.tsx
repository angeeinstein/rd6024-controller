/* New recording: a name (empty: the default), the channels (any of the 9, the default 4), the
   time step, an optional length, and the estimate of how long the space allows at this rate. */
import { useState } from 'react';
import { api, errorMessage } from '../../api/client';
import { bytesPerSecond, channelInfo, DEFAULT_CHANNELS, estimateSeconds, estimateText, MIN_ROOM_S, NAME_MAX, REC_CHANNELS, stepText, STEPS_S } from '../../lib/recording';
import { useApp } from '../../store/app';
import { loadRecordings, useRecordings, viewRecording } from '../../store/recording';
import { Modal } from '../../ui/Modal';
import { openOverlay, toast, type Close } from '../../ui/overlay-store';
import { DurationInput } from '../automation/fields';

export function openNewRecording(): void {
  openOverlay((close) => <NewRecording close={close} />);
}

function NewRecording({ close }: { close: Close }) {
  const space = useRecordings((s) => s.space);
  const clock = useApp((s) => !!s.status?.utc);
  const [name, setName] = useState('');
  const [channels, setChannels] = useState<string[]>(DEFAULT_CHANNELS);
  const [step, setStep] = useState(1);
  const [limit, setLimit] = useState<number | null>(null);
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const est = estimateSeconds(space, channels.length, step);
  const tooLong = [...name.trim()].length > NAME_MAX;
  const badLimit = limit !== null && (!Number.isFinite(limit) || limit < 60);
  const noRoom = est !== null && est < MIN_ROOM_S;
  const canStart = channels.length > 0 && !tooLong && !badLimit && !noRoom && !busy;
  const toggle = (c: string) => setChannels((cur) => (cur.includes(c) ? cur.filter((x) => x !== c) : REC_CHANNELS.map((x) => x.name).filter((x) => x === c || cur.includes(x))));
  const start = () => {
    setBusy(true);
    setError(null);
    api.recordingStart({ name: name.trim() || null, channels, step_s: step, max_duration_s: limit }).then(
      (r) => {
        close();
        toast(`Recording “${r.recording.name}” started.`, 'ok');
        void loadRecordings();
        viewRecording(null);
      },
      (e: unknown) => {
        setBusy(false);
        setError(errorMessage(e));
      },
    );
  };
  return (
    <Modal
      title="New recording"
      close={close}
      form
      help="files"
      testId="rec-new-dialog"
      footer={
        <>
          <button className="btn" onClick={close}>
            Cancel
          </button>
          <button className="btn pri" disabled={!canStart} onClick={start} data-testid="rec-start">
            {busy ? 'Starting…' : 'Start recording'}
          </button>
        </>
      }
    >
      <label className="field">
        <span className="label">Name</span>
        <input type="text" value={name} placeholder={clock ? 'Recording <date and time, UTC>' : 'Recording <number>'} onChange={(e) => setName(e.target.value)} aria-invalid={tooLong ? 'true' : undefined} data-testid="rec-name" />
        <span className={`small ${tooLong ? 'err-text' : 'muted'}`}>{tooLong ? 'At most 48 characters.' : 'Empty: “Recording” and the start’s date and time in UTC. Also the start of the CSV file’s name.'}</span>
      </label>
      <span className="label">Channels</span>
      <div className="chips rec-chans" role="group" aria-label="Channels">
        {REC_CHANNELS.map((c) => (
          <button key={c.name} type="button" className={`chip${channels.includes(c.name) ? ' on' : ''}`} aria-pressed={channels.includes(c.name)} onClick={() => toggle(c.name)} data-testid={`rec-ch-${c.name}`}>
            {channelInfo(c.name).label}
            {c.unit ? <small className="muted"> {c.unit}</small> : null}
          </button>
        ))}
      </div>
      {!channels.length ? <p className="note warn small">Choose at least one channel.</p> : <p className="muted small">Fewer channels make the recording last longer.</p>}
      <label className="field">
        <span className="label">Time step</span>
        <select value={step} onChange={(e) => setStep(Number(e.target.value))} data-testid="rec-step">
          {STEPS_S.map((s) => (
            <option key={s} value={s}>
              {stepText(s)}
            </option>
          ))}
        </select>
        <span className="muted small">{step === 0 ? 'Every status read with its own time, about 5 a second.' : `The lowest, highest and mean value of the reads in each ${step} s, so short peaks are not lost.`}</span>
      </label>
      <div className="field">
        <span className="label">Stop after (optional)</span>
        <DurationInput value={limit} onChange={setLimit} label="Stop after" testId="rec-limit" invalid={badLimit} />
        <span className={`small ${badLimit ? 'err-text' : 'muted'}`}>{badLimit ? 'At least 1 minute, or empty.' : 'Empty: until you stop it, or the space is used up.'}</span>
      </div>
      <p className={`note ${noRoom ? 'bad' : ''}`} data-testid="rec-estimate">
        <b>{channels.length ? estimateText(est) : '—'}</b>
        {channels.length ? (
          <span className="block small muted">
            {channels.length} {channels.length === 1 ? 'channel' : 'channels'} {step === 0 ? 'at every reading' : `every ${step} s`}: {Math.round(bytesPerSecond(channels.length, step))} bytes a second, {Math.round((bytesPerSecond(channels.length, step) * 3600) / 1024)} KB an hour.
          </span>
        ) : null}
      </p>
      {error ? (
        <p className="note bad" role="alert" data-testid="rec-start-error">
          {error}
        </p>
      ) : null}
    </Modal>
  );
}
