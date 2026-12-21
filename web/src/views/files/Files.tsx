/* Files: the recordings as objects (docs/spec/recording.md "The Files screen"). The running one on
   top with its time, size, the time left, Note and Stop; the space as a bar; New recording; the
   list (name, source, start, length, size, a cover curve of the first channel, clean or gaps)
   with view, CSV, raw, rename and delete; and the chosen recording in the chart. */
import { useEffect, useRef, useState } from 'react';
import { api, ApiError, errorMessage } from '../../api/client';
import type { Recording } from '../../api/types';
import { fmtLocal } from '../../lib/format';
import { Icon } from '../../lib/icons';
import { coverPath, fmtLength, fmtSize, gapText, lengthOf, sizeOf, SOURCE_TEXT, stepText } from '../../lib/recording';
import { isStale, selectRecording, useApp } from '../../store/app';
import { loadRecordings, recordingChanged, useRecordings, viewRecording, watchRecordings } from '../../store/recording';
import { Card } from '../../ui/Card';
import { confirmDialog, promptText } from '../../ui/dialogs';
import { HelpButton } from '../../ui/HelpButton';
import { toast } from '../../ui/overlay-store';
import { fmtClock } from '../../ui/StatusBar';
import { openNewRecording } from './NewRecording';
import { RecordingView } from './RecordingView';
import './files.css';

/** The export dialog is a chunk of its own, loaded when it is first opened. */
export function openExport(r: Recording, range: { from_s: number; to_s: number } | null = null): void {
  void import('./ExportDialog').then(
    (m) => m.openExportDialog(r, range),
    () => toast('The export dialog could not be loaded. Reload the page and try again.', 'err'),
  );
}

export function Cover({ r, w = 120, h = 34 }: { r: Pick<Recording, 'cover'>; w?: number; h?: number }) {
  const d = coverPath(r.cover, w, h);
  return (
    <svg className="cover" width={w} height={h} viewBox={`0 0 ${w} ${h}`} aria-hidden="true">
      {d ? <path d={d} fill="none" stroke="var(--c-v)" strokeWidth="1.5" strokeLinejoin="round" /> : null}
    </svg>
  );
}

function note(id: string): void {
  promptText(
    'Add a note',
    'Note (marked at this moment)',
    '',
    (text) =>
      void api.recordingNote(id, text).then(
        () => toast('Note added.', 'ok'),
        (e: unknown) => toast(errorMessage(e), 'err'),
      ),
    { maxLength: 214, hint: 'At most 214 characters (fewer with accents or symbols). It shows as a line in the chart and in the CSV’s marker column.' },
  );
}

function stopRecording(): void {
  api.recordingStop().then(
    (r) => {
      if (r.recording) recordingChanged(r.recording);
      void loadRecordings();
      toast('Recording stopped.', 'ok');
    },
    (e: unknown) => {
      // no answer within 12 s: the stop may still be on its way; the live state shows when it is
      if (e instanceof ApiError && e.status === 0) {
        toast('The controller has not answered yet. The recording ends as soon as it has stopped; the list updates by itself.', 'info');
        setTimeout(() => void loadRecordings(), 3000);
      } else toast(errorMessage(e), 'err');
    },
  );
}

function RunningCard() {
  const live = useApp(selectRecording);
  const stale = useApp(isStale);
  const r = useRecordings((s) => s.list?.find((x) => x.id === live?.id) ?? null);
  if (!live) return null;
  return (
    <section className={`card rec-running${stale ? ' ao-stale' : ''}`} data-testid="rec-running">
      <h2>
        <i className="recdot" aria-hidden="true" />
        Recording: {live.name}
        <span className="sub">{r?.source_name ? `${SOURCE_TEXT[live.source]} · ${r.source_name}` : SOURCE_TEXT[live.source]}</span>
        <span className="sp" />
        <HelpButton topic="files" />
      </h2>
      <div className="rec-figures">
        <div>
          <span className="label">Recorded</span>
          <b className="num" data-testid="rec-elapsed">
            {fmtClock(live.elapsed_s)}
          </b>
        </div>
        <div>
          <span className="label">Size</span>
          <b className="num" data-testid="rec-size">
            {fmtSize(live.bytes)}
          </b>
        </div>
        <div>
          <span className="label">Time left</span>
          <b className="num">{live.left_s === null ? '—' : `about ${fmtLength(live.left_s, true)}`}</b>
        </div>
        <div>
          <span className="label">Time step</span>
          <b>{stepText(live.step_s)}</b>
        </div>
      </div>
      {r ? <p className="muted small">{r.channels.map((c) => c.label).join(', ')} · {gapText(r)} · {r.markers ?? '…'} {r.markers === 1 ? 'marker' : 'markers'}</p> : null}
      <div className="btnrow">
        <button className="btn" onClick={() => note(live.id)} data-testid="rec-note">
          <Icon name="edit" /> Note
        </button>
        <button className="btn" onClick={() => viewRecording(live.id)} data-testid="rec-view-running">
          View
        </button>
        <button className="btn danger" onClick={stopRecording} data-testid="rec-stop">
          <Icon name="power" /> Stop recording
        </button>
      </div>
    </section>
  );
}

function SpaceBar() {
  const space = useRecordings((s) => s.space);
  const list = useRecordings((s) => s.list);
  if (!space) return null;
  // before the controller's first measurement total, used and free are null: "…", never 0
  const known = space.total !== null && space.used !== null && space.free_for_recordings !== null;
  const recs = list && list.every((r) => r.bytes !== null) ? list.reduce((a, r) => a + (r.bytes ?? 0), 0) : null;
  const other = known && recs !== null ? Math.max(0, (space.used as number) - recs - space.long_history) : null;
  const pct = (b: number | null) => (known && b !== null ? `${Math.max(0, (b / (space.total as number)) * 100)}%` : '0%');
  return (
    <div className="spacebar" data-testid="rec-space">
      <div className="sbar-track" role="img" aria-label={known ? `Flash: ${sizeOf(recs)} recordings, ${sizeOf(space.free_for_recordings)} free for recordings, ${fmtSize(space.reserve)} reserve.` : 'Flash: not measured yet.'}>
        {known ? (
          <>
            <i className="s-other" style={{ width: pct(other) }} />
            <i className="s-long" style={{ width: pct(space.long_history) }} />
            <i className="s-recs" style={{ width: pct(recs) }} />
            <i className="s-free" style={{ width: pct(space.free_for_recordings) }} />
            <i className="s-reserve" style={{ width: pct(space.reserve) }} />
          </>
        ) : null}
      </div>
      <div className="sbar-legend small">
        <span>
          <i className="s-recs" /> recordings {sizeOf(recs)}
        </span>
        <span>
          <i className="s-free" /> free for recordings <b data-testid="rec-free">{sizeOf(space.free_for_recordings)}</b>
        </span>
        <span title="Kept free for the battery library, charge sessions, programs and settings.">
          <i className="s-reserve" /> reserve {fmtSize(space.reserve)}
        </span>
        <span title="The long history: always on, 2 days at 1 min and 30 days at 10 min.">
          <i className="s-long" /> long history {fmtSize(space.long_history)}
        </span>
        <span>
          <i className="s-other" /> other files {sizeOf(other)}
        </span>
      </div>
    </div>
  );
}

function rename(r: Recording): void {
  promptText(
    'Rename the recording',
    'Name',
    r.name,
    (name) =>
      void api.recordingRename(r.id, name).then(
        (a) => {
          recordingChanged(a.recording);
          toast('Renamed.', 'ok');
        },
        (e: unknown) => toast(errorMessage(e), 'err'),
      ),
    { maxLength: 48, hint: '1 to 48 characters. It is also the start of the CSV file’s name.' },
  );
}

function remove(r: Recording): void {
  confirmDialog(
    `Delete “${r.name}”?`,
    <p>
      The recording ({lengthOf(r.duration_s)}, {sizeOf(r.bytes)}) and its markers are deleted from the controller. This cannot be undone; download its CSV first if you still need it.
    </p>,
    'Delete',
    () =>
      void api.recordingDelete(r.id).then(
        () => {
          toast(`“${r.name}” deleted.`, 'ok');
          if (useRecordings.getState().viewing === r.id) viewRecording(null);
          void loadRecordings();
        },
        (e: unknown) => toast(errorMessage(e), 'err'),
      ),
    true,
  );
}

function RecRow({ r }: { r: Recording }) {
  const viewing = useRecordings((s) => s.viewing === r.id);
  const running = r.state === 'recording';
  return (
    <div className={`recrow${viewing ? ' sel' : ''}`} data-testid="rec-row" data-id={r.id}>
      <button className="recmain" onClick={() => viewRecording(r.id)} aria-current={viewing ? 'true' : undefined} data-testid="rec-open">
        <Cover r={r} />
        <span className="lr-main">
          <b>{r.name}</b>
          <small className="muted">
            {[r.source_name ? `${SOURCE_TEXT[r.source]}: ${r.source_name}` : SOURCE_TEXT[r.source], r.started_utc ? fmtLocal(Date.parse(r.started_utc), false) : 'clock not set', lengthOf(r.duration_s), sizeOf(r.bytes)].join(' · ')}
          </small>
        </span>
      </button>
      <span className="recbadges">
        {running ? <span className="mini live">recording</span> : null}
        <span className={`mini ${r.gaps ? 'warn' : 'ok'}`} data-testid="rec-gaps" title={r.gaps ? 'Time steps without a reading (the link was lost, or the controller restarted); they are empty, never 0.' : 'No time step without a reading.'}>
          {gapText(r)}
        </span>
        {(r.parts ?? 0) > 1 ? <span className="mini">{r.parts} parts</span> : null}
      </span>
      <span className="recactions">
        <button className="btn sm" onClick={() => openExport(r)} data-testid="rec-csv">
          <Icon name="download" /> CSV
        </button>
        <button className="iconbtn" aria-label={`Rename ${r.name}`} onClick={() => rename(r)} data-testid="rec-rename">
          <Icon name="edit" />
        </button>
        <button className="iconbtn" aria-label={`Delete ${r.name}`} onClick={() => remove(r)} disabled={running} title={running ? 'Stop the recording first.' : undefined} data-testid="rec-delete">
          <Icon name="trash" />
        </button>
      </span>
    </div>
  );
}

function List() {
  const list = useRecordings((s) => s.list);
  const error = useRecordings((s) => s.error);
  const running = useApp((s) => !!selectRecording(s));
  return (
    <Card
      title="Recordings"
      sub={list ? `${list.length} of 64` : undefined}
      help="files"
      testId="rec-list"
      className="rec-list"
      actions={
        <button className="btn sm pri" onClick={openNewRecording} disabled={running || !list || list.length >= 64} title={running ? 'A recording is running: one at a time.' : undefined} data-testid="rec-new">
          <Icon name="plus" /> New recording
        </button>
      }
    >
      <SpaceBar />
      {error ? (
        <div className="note bad">
          {error}{' '}
          <button className="btn sm" onClick={() => void loadRecordings()}>
            Try again
          </button>
        </div>
      ) : null}
      {!list && !error ? <p className="muted">Loading…</p> : null}
      {list && !list.length ? (
        <div className="bat-empty">
          <p className="lead">No recordings yet.</p>
          <p className="muted">Start one with New recording, or let a charge record itself (it does by default). The chart on the Control screen also keeps the last 30 days at a coarse step, without a recording.</p>
        </div>
      ) : null}
      {list?.map((r) => <RecRow key={r.id} r={r} />)}
    </Card>
  );
}

function Viewer() {
  const id = useRecordings((s) => s.viewing);
  const r = useRecordings((s) => s.list?.find((x) => x.id === id) ?? null);
  const ref = useRef<HTMLDivElement>(null);
  useEffect(() => {
    if (id) setTimeout(() => ref.current?.scrollIntoView({ block: 'start', behavior: 'smooth' }), 0);
  }, [id]);
  if (!r) return null;
  return (
    <div ref={ref}>
      <RecordingView key={r.id} r={r} onRename={() => rename(r)} onDelete={() => remove(r)} onExport={(range) => openExport(r, range)} />
    </div>
  );
}

export default function FilesView() {
  const [ready, setReady] = useState(false);
  useEffect(() => {
    // the list follows the recording only while this screen is open
    const unwatch = watchRecordings();
    void loadRecordings().then(() => setReady(true));
    return unwatch;
  }, []);
  return (
    <div className="files-view" data-testid="files" data-ready={ready ? 'yes' : 'no'}>
      <RunningCard />
      <List />
      <Viewer />
    </div>
  );
}
