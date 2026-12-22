/* Settings › Limits, the input power: where the supply's own power comes from, and how much of it
   can be used at the output (PLAN 4.3). The values shown are the live ones, because a USB-C source
   can change its offer at any time. */
import { useEffect, useState } from 'react';
import { api } from '../../api/client';
import type { InputSettings, LimitsInfo } from '../../api/types';
import { fmt, fmtU } from '../../lib/format';
import { useApp } from '../../store/app';
import { Card, Row } from '../../ui/Card';
import { adminAction } from '../../ui/dialogs';
import { toast } from '../../ui/overlay-store';

const W = { min: 1, max: 5000 };
const PCT = { min: 10, max: 100 };
const within = (t: string, r: { min: number; max: number }) => t.trim() !== '' && Number(t) >= r.min && Number(t) <= r.max;

export function InputPowerCard({ data, input, reload }: { data: LimitsInfo; input: InputSettings; reload: () => void }) {
  const admin = useApp((s) => s.status?.admin ?? false);
  const live = useApp((s) => s.supply?.budget);
  const budget = live === undefined ? (data.budget ?? null) : live;
  const [source, setSource] = useState(input.source);
  const [w, setW] = useState('');
  const [pct, setPct] = useState('');
  const reset = () => {
    setSource(input.source);
    setW(input.source_w === null ? '' : String(input.source_w));
    setPct(String(input.usable_pct));
  };
  // Only a changed setting resets the fields, not every reload (the other card saves, the chip answers).
  useEffect(reset, [input.source, input.source_w, input.usable_pct]);
  // The chip's name comes with the settings, and it is found a moment after the source was chosen.
  const now = budget?.text ?? null;
  const missing = input.source === 'usb_pd' && !input.chip;
  useEffect(() => {
    if (missing && now) reload();
  }, [now, missing]);
  const changed =
    source !== input.source ||
    (source === 'manual' && w.trim() !== (input.source_w === null ? '' : String(input.source_w))) ||
    (source !== 'none' && pct.trim() !== String(input.usable_pct));
  const save = () => {
    if (source === 'manual' && !within(w, W)) return toast(`The power of the source must be from ${W.min} to ${W.max} W.`, 'warn');
    if (source !== 'none' && !within(pct, PCT)) return toast(`The usable share must be from ${PCT.min} to ${PCT.max} %.`, 'warn');
    const body: Partial<InputSettings> = { source };
    if (source === 'manual') body.source_w = Number(w);
    if (source !== 'none') body.usable_pct = Number(pct);
    adminAction(
      () =>
        api.limitsWrite({ input: body }).then(() => {
          toast('Input source saved.', 'ok');
          reload();
        }),
      'Changing the input source needs the admin PIN.',
    );
  };
  return (
    <Card title="Input power" sub="what the supply itself is fed from" testId="input-power">
      <div className="formgrid">
        <label className="field">
          <span>Source</span>
          <select value={source} disabled={!admin} onChange={(e) => setSource(e.target.value as InputSettings['source'])} data-testid="input-source">
            <option value="none">Strong enough for the supply</option>
            <option value="manual">Limited, set by hand</option>
            <option value="usb_pd">USB-C, read from its chip</option>
          </select>
        </label>
        {source === 'manual' ? (
          <label className="field">
            <span>Power of the source</span>
            <span className="unit-input">
              <input type="number" inputMode="decimal" min={W.min} max={W.max} value={w} disabled={!admin} aria-invalid={w !== '' && !within(w, W)} onChange={(e) => setW(e.target.value)} data-testid="input-w" />
              <small>W</small>
            </span>
          </label>
        ) : null}
        {source !== 'none' ? (
          <label className="field">
            <span>Usable at the output</span>
            <span className="unit-input">
              <input type="number" inputMode="decimal" min={PCT.min} max={PCT.max} value={pct} disabled={!admin} aria-invalid={!within(pct, PCT)} onChange={(e) => setPct(e.target.value)} data-testid="input-pct" />
              <small>%</small>
            </span>
          </label>
        ) : null}
      </div>
      {source === 'usb_pd' ? (
        <p className="muted small">Needs a USB-C power delivery chip (HUSB238, STUSB4500 or AP33772S) wired to the controller: data to pin 8, clock to pin 9. Not tried on real hardware yet.</p>
      ) : null}
      {budget ? (
        <>
          <Row k="Source now">
            <span data-testid="input-now">
              {fmtU(budget.source_w, 'W', 1)}
              {budget.text ? ` (${budget.text})` : ''}
            </span>
          </Row>
          {input.chip ? <Row k="Chip">{input.chip}</Row> : null}
          <Row k="Available at the output">
            <span data-testid="input-avail">{fmtU(budget.available_w, 'W', 1)}</span>
          </Row>
        </>
      ) : (
        <p className="muted">The power limit of {fmt(data.p_max, 0)} W applies.</p>
      )}
      <p className="muted small">V set × I set must stay below the available power, or a weak source shuts down, and the supply and the controller with it.</p>
      <div className="btnrow">
        <button className="btn pri" disabled={!admin || !changed} onClick={save} data-testid="input-save">
          Save input source
        </button>
        <button className="btn" disabled={!changed} onClick={reset}>
          Undo
        </button>
      </div>
    </Card>
  );
}
