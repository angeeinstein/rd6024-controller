/* Settings › Limits: the controller's hard limits for voltage, current and power. Per quantity:
   what the supply can do, the owner's own limit (empty: none), and the limit in force (the lower
   of the two). Changing them needs the admin PIN; reading does not. */
import { useEffect, useState } from 'react';
import { api } from '../../api/client';
import type { LimitsInfo } from '../../api/types';
import { fmt, fmtU } from '../../lib/format';
import { useLoad } from '../../lib/hooks';
import { useApp } from '../../store/app';
import { Card, LoadState, Row } from '../../ui/Card';
import { adminAction, lockAdmin, unlockAdmin } from '../../ui/dialogs';
import { openChangePin, usePinRequired } from '../../ui/security';
import { toast } from '../../ui/overlay-store';

type K = 'v_max' | 'i_max' | 'p_max';
const FIELDS: { k: K; label: string; unit: string; dig: number }[] = [
  { k: 'v_max', label: 'Voltage', unit: 'V', dig: 2 },
  { k: 'i_max', label: 'Current', unit: 'A', dig: 2 },
  { k: 'p_max', label: 'Power', unit: 'W', dig: 0 },
];
type Edit = Record<K, string>;

/** The owner's limit as typed: '' when none (the hardware value applies). */
function userOf(d: LimitsInfo, k: K): string {
  const u = d.user ? d.user[k] : d[k] < d.hardware[k] ? d[k] : null;
  return u === null || u === undefined ? '' : String(u);
}

export default function LimitsPage() {
  const { data, error, loading, reload } = useLoad(() => api.limits());
  const admin = useApp((s) => s.status?.admin ?? false);
  const pinOn = usePinRequired();
  const [edit, setEdit] = useState<Edit | null>(null);
  const initial = (d: LimitsInfo): Edit => ({ v_max: userOf(d, 'v_max'), i_max: userOf(d, 'i_max'), p_max: userOf(d, 'p_max') });
  useEffect(() => {
    if (data) setEdit(initial(data));
  }, [data]);
  const changed = !!data && !!edit && FIELDS.some((f) => edit[f.k].trim() !== userOf(data, f.k));
  const bad = (d: LimitsInfo, k: K) => {
    const t = edit?.[k].trim() ?? '';
    if (t === '') return false;
    const v = Number(t);
    return !Number.isFinite(v) || v <= 0 || v > d.hardware[k];
  };
  const save = () => {
    if (!data || !edit) return;
    if (FIELDS.some((f) => bad(data, f.k))) {
      toast('Each limit must be above 0 and at most what the supply can do, or empty for no limit of your own.', 'warn');
      return;
    }
    const body: Partial<Record<K, number | null>> = {};
    for (const f of FIELDS) {
      const t = edit[f.k].trim();
      if (t !== userOf(data, f.k)) body[f.k] = t === '' ? null : Number(t);
    }
    adminAction(
      () =>
        api.limitsWrite(body).then(() => {
          toast('Limits saved. Setpoints above them were lowered.', 'ok');
          reload();
        }),
      'Changing the limits needs the admin PIN.',
    );
  };
  const budget = data?.budget ?? null;
  return (
    <>
      <Card
        title="Limits"
        help="settings-limits"
        testId="limits"
        actions={
          admin ? (
            pinOn ? (
              <>
                <button className="btn sm" onClick={openChangePin}>
                  Change PIN
                </button>
                <button className="btn sm" onClick={() => void lockAdmin()}>
                  Lock
                </button>
              </>
            ) : null
          ) : (
            <button className="btn sm" onClick={() => unlockAdmin()} data-testid="unlock">
              Unlock to change
            </button>
          )
        }
      >
        <p>The controller refuses every setpoint above the limits in force, from this page, from presets, from the charger and from benchlink. Set your own, lower limits to protect what is connected; leave a field empty to use what the supply can do.</p>
        <LoadState loading={loading && !data} error={error} reload={reload} />
        {data && edit ? (
          <>
            <div className="tablewrap">
              <table className="tbl limits-tbl">
                <thead>
                  <tr>
                    <th />
                    <th className="r">Supply can do</th>
                    <th>Your limit</th>
                    <th className="r">In force</th>
                  </tr>
                </thead>
                <tbody>
                  {FIELDS.map((f) => (
                    <tr key={f.k}>
                      <td>
                        <b>{f.label}</b>
                      </td>
                      <td className="r num">{fmtU(data.hardware[f.k], f.unit, f.dig)}</td>
                      <td>
                        <span className="unit-input">
                          <input
                            type="number"
                            inputMode="decimal"
                            min={0}
                            max={data.hardware[f.k]}
                            step={f.dig ? 0.01 : 1}
                            value={edit[f.k]}
                            placeholder="none"
                            disabled={!admin}
                            aria-label={`Your ${f.label.toLowerCase()} limit in ${f.unit}`}
                            aria-invalid={bad(data, f.k)}
                            onChange={(e) => setEdit({ ...edit, [f.k]: e.target.value })}
                            data-testid={`limit-${f.k}`}
                          />
                          <small>{f.unit}</small>
                        </span>
                      </td>
                      <td className="r num" data-testid={`inforce-${f.k}`}>
                        <b>{fmtU(data[f.k], f.unit, f.dig)}</b>
                      </td>
                    </tr>
                  ))}
                </tbody>
              </table>
            </div>
            {admin ? null : <p className="note">Changing the limits needs the admin PIN: tap “Unlock to change”.</p>}
            <div className="btnrow">
              <button className="btn pri" disabled={!admin || !changed} onClick={save} data-testid="limits-save">
                Save limits
              </button>
              <button className="btn" disabled={!changed} onClick={() => setEdit(initial(data))}>
                Undo
              </button>
            </div>
          </>
        ) : null}
      </Card>
      {data ? (
        <Card title="Input power budget" sub="what the input source can deliver">
          {budget ? (
            <>
              <Row k="Source">{budget.source === 'usb_pd' ? 'USB-C power delivery' : 'set by hand'}</Row>
              <Row k="Source power">{fmtU(budget.source_w, 'W', 0)}</Row>
              <Row k="Available at the output" title="After the step-up converter's and the supply's losses; V set × I set must stay below it">
                {fmtU(budget.available_w, 'W', 1)}
                {budget.text && budget.source !== 'manual' ? ` (${budget.text})` : ''}
              </Row>
            </>
          ) : (
            <p className="muted">No input budget: the supply’s power ({fmt(data.p_max, 0)} W in force) is the limit.</p>
          )}
          <p className="muted small">V set × I set must stay below the available power, so the input source never shuts down.</p>
        </Card>
      ) : null}
    </>
  );
}
