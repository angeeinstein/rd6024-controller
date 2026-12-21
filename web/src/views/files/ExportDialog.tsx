/* The CSV export (docs/spec/recording.md "Export"), with the windtunnel choices: delimiter,
   decimal sign (a comma is refused with the comma as the delimiter), time (UTC, local with this
   browser's offset, or seconds from the start), values (the mean, or min, mean and max), markers,
   the byte order mark (Excel needs it for °C), and an optional range. The last choices are kept.
   The raw part files download as they are. A chunk of its own, loaded when first opened. */
import { useEffect, useState } from 'react';
import { api } from '../../api/client';
import type { CsvChoices, Recording } from '../../api/types';
import { Icon } from '../../lib/icons';
import { CSV_DEFAULTS, csvProblem, csvUrl, dstNote, fmtLength, lengthOf, loadChoices, saveChoices, tzOffsetMin } from '../../lib/recording';
import { Toggle } from '../../ui/Card';
import { Modal } from '../../ui/Modal';
import { openOverlay, type Close } from '../../ui/overlay-store';
import { NumInput, Seg } from '../automation/fields';

export function openExportDialog(r: Recording, range: { from_s: number; to_s: number } | null): void {
  openOverlay((close) => <ExportDialog r={r} shown={range} close={close} />);
}

type RangeMode = 'all' | 'shown' | 'own';

function ExportDialog({ r, shown, close }: { r: Recording; shown: { from_s: number; to_s: number } | null; close: Close }) {
  const clock = !!r.started_utc;
  const [c, setC] = useState<CsvChoices>(() => {
    const l = loadChoices();
    // without a clock there are no UTC or local times: seconds from the start
    return clock ? l : { ...l, time: 'seconds' };
  });
  const [mode, setMode] = useState<RangeMode>(shown ? 'shown' : 'all');
  const [from, setFrom] = useState<number | null>(shown?.from_s ?? 0);
  const [to, setTo] = useState<number | null>(shown?.to_s ?? null);
  const set = (p: Partial<CsvChoices>) => {
    const n = { ...c, ...p };
    // a decimal comma needs another delimiter: switch to the semicolon instead of refusing
    if (p.decimal === 'comma' && n.delimiter === 'comma') n.delimiter = 'semicolon';
    setC(n);
  };
  const problem = csvProblem(c);
  const rng = mode === 'all' ? null : mode === 'shown' && shown ? shown : { from_s: from, to_s: to };
  const badRange = mode === 'own' && ((from !== null && !(from >= 0)) || (to !== null && !(to > (from ?? 0))));
  // the offset sent is the one of this browser at the recording's start
  const tz = tzOffsetMin(r.started_utc ? Date.parse(r.started_utc) : Date.now());
  const url = badRange ? null : csvUrl(r.id, c, rng, tz);
  // the real time span, restart gaps included: the end of the last part on the time line
  const [spanS, setSpanS] = useState<number | null>(null);
  useEffect(() => {
    api.recordingData(r.id, null, null, 10, [r.channels[0]?.name].filter(Boolean) as string[]).then(
      (d) => setSpanS(Math.max(0, ...d.parts.map((p) => p.t0_s + (p.t?.length ? p.t[p.t.length - 1] : p.count * (p.dt_s ?? 0))))),
      () => setSpanS(null),
    );
  }, [r.id]);
  const dst = c.time === 'local' ? dstNote(r.started_utc, spanS ?? r.duration_s ?? 0) : null;
  return (
    <Modal title={`Export “${r.name}”`} close={close} wide help="files" testId="export-dialog">
      <div className="fgrid export-grid">
        <div className="afield">
          <span className="label">Delimiter</span>
          <Seg
            value={c.delimiter}
            options={[
              ['comma', 'comma ,'],
              ['semicolon', 'semicolon ;'],
              ['tab', 'tab'],
            ]}
            onChange={(delimiter) => set({ delimiter, ...(delimiter === 'comma' && c.decimal === 'comma' ? { decimal: 'point' as const } : {}) })}
            label="Delimiter"
            testId="exp-delim"
          />
        </div>
        <div className="afield">
          <span className="label">Decimal sign</span>
          <Seg
            value={c.decimal}
            options={[
              ['point', 'point 1.5'],
              ['comma', 'comma 1,5'],
            ]}
            onChange={(decimal) => set({ decimal })}
            label="Decimal sign"
            testId="exp-decimal"
          />
          <span className="muted small">A comma needs another delimiter (Excel in German and many other languages: semicolon and comma).</span>
        </div>
        <div className="afield">
          <span className="label">Time</span>
          <Seg
            value={c.time}
            options={[
              ['utc', 'UTC'],
              ['local', 'local'],
              ['seconds', 'seconds'],
            ]}
            onChange={(time) => set({ time })}
            label="Time"
            testId="exp-time"
          />
          <span className="muted small">
            {!clock
              ? 'The clock was not set when this was recorded: only seconds from the start are known.'
              : c.time === 'local'
                ? `One offset for the whole file: this browser’s at the recording’s start, UTC${tz >= 0 ? '+' : '−'}${Math.abs(tz) / 60} h.`
                : c.time === 'utc'
                  ? 'ISO 8601 with milliseconds, e.g. 2026-12-20T14:03:00.000Z.'
                  : 'Seconds from the recording’s start, three decimals.'}
          </span>
        </div>
        <div className="afield">
          <span className="label">Values</span>
          <Seg
            value={c.values}
            options={[
              ['mean', 'the mean'],
              ['all', 'min, mean, max'],
            ]}
            onChange={(values) => set({ values })}
            label="Values"
            testId="exp-values"
          />
          <span className="muted small">{r.step_s === 0 ? 'Every reading has one value: both give one column per channel.' : 'Min and max show the peaks within each time step.'}</span>
        </div>
      </div>
      {dst ? (
        <p className="note warn small" data-testid="exp-dst">
          {dst}
          <button className="btn sm" onClick={() => set({ time: 'utc' })}>
            Use UTC
          </button>
        </p>
      ) : null}
      <div className="row">
        <span className="k">
          Markers
          <small className="muted block">A last column “marker” with the notes and events of each row.</small>
        </span>
        <span className="v">
          <Toggle label="Markers" on={c.markers} onChange={(markers) => set({ markers })} />
        </span>
      </div>
      <div className="row">
        <span className="k">
          Byte order mark
          <small className="muted block">Excel on Windows needs it to read the file as UTF-8 (and show °C right); other programs ignore it.</small>
        </span>
        <span className="v">
          <Toggle label="Byte order mark" on={c.bom} onChange={(bom) => set({ bom })} />
        </span>
      </div>
      <span className="label">Range</span>
      <Seg
        value={mode}
        options={(
          [
            ['all', `all of it (${lengthOf(r.duration_s)})`],
            ...(shown ? ([['shown', 'as shown in the chart']] as [RangeMode, string][]) : []),
            ['own', 'from … to …'],
          ] as [RangeMode, string][]
        )}
        onChange={setMode}
        label="Range"
        testId="exp-range"
      />
      {mode === 'shown' && shown ? (
        <p className="muted small">
          From {fmtLength(shown.from_s)} to {fmtLength(shown.to_s)} after the start.
        </p>
      ) : null}
      {mode === 'own' ? (
        <div className="fgrid">
          <div className="afield">
            <span className="label">From (s after the start)</span>
            <NumInput value={from} onChange={setFrom} label="From" unit="s" testId="exp-from" />
          </div>
          <div className="afield">
            <span className="label">To (s; empty: the end)</span>
            <NumInput value={to} onChange={setTo} label="To" unit="s" testId="exp-to" invalid={badRange} />
          </div>
        </div>
      ) : null}
      {problem ? <p className="note bad small">{problem}</p> : null}
      <div className="btnrow">
        {url ? (
          <a
            className="btn pri"
            href={url}
            download
            onClick={() => {
              saveChoices(c);
              setTimeout(close, 50);
            }}
            data-testid="exp-download"
          >
            <Icon name="download" /> Download CSV
          </a>
        ) : (
          <button className="btn pri" disabled>
            <Icon name="download" /> Download CSV
          </button>
        )}
        <button className="btn" onClick={() => setC(clock ? { ...CSV_DEFAULTS } : { ...CSV_DEFAULTS, time: 'seconds' })}>
          Defaults
        </button>
      </div>
      <details className="rawparts">
        <summary>Raw part files</summary>
        <p className="muted small">
          The data as the controller stores it, one file per part ({r.parts ?? '…'} {r.parts === 1 ? 'part' : 'parts'}; a new part starts after each restart). <code>tools/rec2csv.py</code> makes the same CSV from them on a PC; its format is in <code>docs/spec/recording-format.md</code>.
        </p>
        <div className="btnrow">
          {Array.from({ length: r.parts ?? 1 }, (_, k) => (
            <a key={k} className="btn sm" href={`/api/recordings/${encodeURIComponent(r.id)}/parts/${k + 1}.rec`} download data-testid={`exp-raw-${k + 1}`}>
              <Icon name="download" /> p{k + 1}.rec
            </a>
          ))}
        </div>
      </details>
    </Modal>
  );
}
