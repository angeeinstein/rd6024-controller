/* Settings › Supply: what the supply is, its own settings, presets M1–M9, its clock, the
   Modbus statistics and the calibration values (read only). */
import { useState } from 'react';
import { api, errorMessage } from '../../api/client';
import type { Preset, Supply, SupplySettings } from '../../api/types';
import { download } from '../../chart/ChartPanel';
import { fmt, fmtU, isNum } from '../../lib/format';
import { useLoad } from '../../lib/hooks';
import { modelInfo } from '../../lib/models';
import { useApp } from '../../store/app';
import { Card, LoadState, Row, Toggle } from '../../ui/Card';
import { Modal } from '../../ui/Modal';
import { openOverlay, toast, type Close } from '../../ui/overlay-store';

const LANGUAGES = ['English', 'Chinese', 'German', 'French', 'Russian'];

const BOOL_SETTINGS: { key: keyof SupplySettings; label: string; what: string }[] = [
  { key: 'buzzer', label: 'Buzzer', what: 'Beep on key presses and alarms' },
  { key: 'boot_power', label: 'Output on at power-up', what: 'Switch the output on when the supply is switched on' },
  { key: 'take_ok', label: 'Ask before recalling a preset', what: 'The supply asks before it loads M1–M9 (“Take OK”)' },
  { key: 'take_out', label: 'Output on when recalling a preset', what: 'Recalling M1–M9 also switches the output on (“Take Out”)' },
  { key: 'logo', label: 'Boot logo', what: 'Show the logo while the supply starts' },
];

export default function SupplyPage() {
  const { data, error, loading, reload, setData } = useLoad(() => api.supply());
  const link = useApp((s) => s.supply?.psu.link ?? s.status?.psu.link);
  const save = (patch: SupplySettings) => {
    if (data) setData({ ...data, settings: { ...data.settings, ...patch } });
    api.supplySettings(patch).then(
      () => toast('Saved on the supply.', 'ok'),
      (e: unknown) => {
        toast(errorMessage(e), 'err');
        reload();
      },
    );
  };
  return (
    <>
      <Card title="Supply" help="settings-supply" testId="supply-info" actions={<button className="btn sm" onClick={reload}>Read again</button>}>
        <LoadState loading={loading && !data} error={error} reload={reload} />
        {link && link !== 'ok' ? <p className="note warn">The supply is not answering right now ({link}). The values below may be old.</p> : null}
        {data ? (
          <>
            <Row k="Model">{data.info.model ?? '—'}{isNum(data.info.model_id) ? ` (id ${data.info.model_id})` : ''}</Row>
            <Row k="Serial number">{data.info.serial ?? '—'}</Row>
            <Row k="Supply firmware">{data.info.firmware ?? '—'}</Row>
            <Row k="Connected by">{data.info.interface ? data.info.interface.toUpperCase() : '—'}</Row>
          </>
        ) : null}
      </Card>
      {data ? <SettingsCard s={data.settings} save={save} /> : null}
      {data ? <PresetsCard supply={data} reload={reload} /> : null}
      <ClockCard />
      {data ? <ModbusCard d={data} /> : null}
      {data ? <CalibrationCard d={data} /> : null}
    </>
  );
}

function SettingsCard({ s, save }: { s: SupplySettings; save: (p: SupplySettings) => void }) {
  return (
    <Card title="Supply settings" sub="stored in the supply">
      {s.backlight !== undefined ? (
        <div className="row">
          <span className="k">Backlight</span>
          <span className="v seg" role="group" aria-label="Backlight">
            {[0, 1, 2, 3, 4, 5].map((b) => (
              <button key={b} className={s.backlight === b ? 'on' : ''} onClick={() => save({ backlight: b })}>
                {b}
              </button>
            ))}
          </span>
        </div>
      ) : null}
      {BOOL_SETTINGS.filter((b) => s[b.key] !== undefined).map((b) => (
        <div className="row" key={b.key}>
          <span className="k">
            {b.label}
            <small className="muted block">{b.what}</small>
          </span>
          <span className="v">
            <Toggle label={b.label} on={s[b.key] as boolean | null} onChange={(v) => save({ [b.key]: v })} />
          </span>
        </div>
      ))}
      {s.language !== undefined ? (
        <div className="row">
          <span className="k">Language on the display</span>
          <span className="v">
            <select value={s.language ?? ''} onChange={(e) => save({ language: Number(e.target.value) })} aria-label="Language">
              {LANGUAGES.map((l, i) => (
                <option key={l} value={i}>
                  {l}
                </option>
              ))}
            </select>
          </span>
        </div>
      ) : null}
      {s.max_power !== undefined ? <Row k="Max power (supply)">{fmtU(s.max_power, 'W', 0)}</Row> : null}
      {s.cutoff_current !== undefined ? <Row k="Battery cut-off current">{fmtU(s.cutoff_current, 'A', 2)}</Row> : null}
      {s.cutoff_temp !== undefined ? <Row k="Battery cut-off temperature">{fmtU(s.cutoff_temp, '°C', 0)}</Row> : null}
      <p className="muted small">More settings (update rate, max power, temperature unit, the charger’s cut-off values) appear here once their registers are known.</p>
    </Card>
  );
}

function PresetsCard({ supply, reload }: { supply: Supply; reload: () => void }) {
  const m = modelInfo(supply.info.model);
  const recall = (p: Preset) =>
    api.presetRecall(p.n).then(
      () => toast(`Preset M${p.n} recalled.`, 'ok'),
      (e: unknown) => toast(errorMessage(e), 'err'),
    );
  return (
    <Card title="Presets M1–M9" sub="voltage, current and protection, stored in the supply">
      <div className="tablewrap">
        <table className="tbl" data-testid="presets">
          <thead>
            <tr>
              <th>#</th>
              <th>Name</th>
              <th className="r">V</th>
              <th className="r">I</th>
              <th className="r">OVP</th>
              <th className="r">OCP</th>
              <th />
            </tr>
          </thead>
          <tbody>
            {supply.presets.map((p) => (
              <tr key={p.n}>
                <td>
                  <b>M{p.n}</b>
                </td>
                <td className="nm">{p.name || <span className="muted">—</span>}</td>
                <td className="r num">{fmt(p.v, m.v_dig)}</td>
                <td className="r num">{fmt(p.i, m.i_dig)}</td>
                <td className="r num">{fmt(p.ovp, m.v_dig)}</td>
                <td className="r num">{fmt(p.ocp, m.i_dig)}</td>
                <td className="r">
                  <span className="actions">
                  <button className="btn sm" onClick={() => openOverlay((close) => <PresetDialog p={p} close={close} saved={reload} vMax={m.v_max} iMax={m.i_max} />)}>
                    Edit
                  </button>
                  <button className="btn sm" onClick={() => void recall(p)}>
                    Recall
                  </button>
                  </span>
                </td>
              </tr>
            ))}
          </tbody>
        </table>
      </div>
      <p className="muted small">Recall goes through the controller’s limits like any setpoint. Names are kept by the controller; the supply only stores the numbers.</p>
    </Card>
  );
}

function NumField({ label, unit, value, set, max }: { label: string; unit: string; value: string; set: (v: string) => void; max: number }) {
  return (
    <label className="field">
      <span className="label">
        {label} ({unit})
      </span>
      <input type="number" inputMode="decimal" min={0} max={max} step="0.01" value={value} onChange={(e) => set(e.target.value)} />
    </label>
  );
}

function PresetDialog({ p, close, saved, vMax, iMax }: { p: Preset; close: Close; saved: () => void; vMax: number; iMax: number }) {
  const s = (v: number | null) => (isNum(v) ? String(v) : '');
  const [v, setV] = useState(s(p.v));
  const [i, setI] = useState(s(p.i));
  const [ovp, setOvp] = useState(s(p.ovp));
  const [ocp, setOcp] = useState(s(p.ocp));
  const [name, setName] = useState(p.name ?? '');
  const [err, setErr] = useState('');
  const [busy, setBusy] = useState(false);
  const changed = v !== s(p.v) || i !== s(p.i) || ovp !== s(p.ovp) || ocp !== s(p.ocp) || name !== (p.name ?? '');
  const submit = async () => {
    const nums = [v, i, ovp, ocp].map(Number);
    if ([v, i, ovp, ocp].some((x) => x.trim() === '') || nums.some((x) => !Number.isFinite(x) || x < 0)) {
      setErr('Fill in all four numbers (0 or more).');
      return;
    }
    setBusy(true);
    try {
      await api.presetWrite(p.n, { v: nums[0], i: nums[1], ovp: nums[2], ocp: nums[3], name: name.trim() || undefined });
      toast(`Preset M${p.n} saved.`, 'ok');
      close();
      saved();
    } catch (e) {
      setErr(errorMessage(e));
    } finally {
      setBusy(false);
    }
  };
  return (
    <Modal
      title={`Preset M${p.n}`}
      close={close}
      help="settings-supply"
      unsaved={changed ? 'Discard the changes to this preset?' : null}
      footer={
        <>
          <button className="btn" onClick={close}>
            Cancel
          </button>
          <button className="btn pri" disabled={busy || !changed} onClick={() => void submit()}>
            Save
          </button>
        </>
      }
    >
      <label className="field">
        <span className="label">Name (optional)</span>
        <input value={name} maxLength={24} onChange={(e) => setName(e.target.value)} placeholder="e.g. 12 V lead-acid" />
      </label>
      <div className="formgrid">
        <NumField label="Voltage" unit="V" value={v} set={setV} max={vMax} />
        <NumField label="Current" unit="A" value={i} set={setI} max={iMax} />
        <NumField label="Over-voltage protection" unit="V" value={ovp} set={setOvp} max={vMax * 1.1} />
        <NumField label="Over-current protection" unit="A" value={ocp} set={setOcp} max={iMax * 1.1} />
      </div>
      {err ? <p className="err-text">{err}</p> : null}
    </Modal>
  );
}

function ClockCard() {
  const [busy, setBusy] = useState(false);
  return (
    <Card title="Clock">
      <p>The supply’s clock follows the controller’s automatically (internet time, or this browser’s clock as a fallback). Sync it now if the time on the supply is wrong.</p>
      <div className="btnrow">
        <button
          className="btn"
          disabled={busy}
          onClick={() => {
            setBusy(true);
            api
              .clockSync()
              .then(
                () => toast('The supply’s clock was set.', 'ok'),
                (e: unknown) => toast(errorMessage(e), 'err'),
              )
              .finally(() => setBusy(false));
          }}
        >
          Sync the supply’s clock now
        </button>
      </div>
    </Card>
  );
}

function ModbusCard({ d }: { d: Supply }) {
  const m = d.modbus;
  return (
    <Card title="Modbus statistics" sub="the link to the supply">
      <Row k="Baud rate">{m.baud ?? '—'}</Row>
      <Row k="Readings per second">{fmt(m.rate_hz, 1)}</Row>
      <Row k="Answer time (median)">{fmtU(m.latency_ms_median, 'ms', 0)}</Row>
      <Row k="No answer (timeouts)" title="Each lowers the polling rate for a while">{m.errors.timeout}</Row>
      <Row k="Damaged answers (CRC)">{m.errors.crc}</Row>
      <Row k="Refused by the supply (exceptions)">{m.errors.exception}</Row>
    </Card>
  );
}

function CalibrationCard({ d }: { d: Supply }) {
  const entries = Object.entries(d.calibration ?? {});
  return (
    <Card
      title="Calibration"
      sub="read only"
      actions={
        <button className="btn sm" disabled={!entries.length} onClick={() => download(new Blob([JSON.stringify({ model: d.info.model, serial: d.info.serial, calibration: d.calibration }, null, 2)], { type: 'application/json' }), `calibration_${d.info.serial ?? 'supply'}.json`)}>
          Save a copy
        </button>
      }
    >
      {entries.length ? entries.map(([k, v]) => <Row key={k} k={k}>{v === null ? '—' : String(v)}</Row>) : <p className="muted">Not read yet.</p>}
      <p className="muted small">The controller never writes calibration. Keep a copy: it is the factory fine-tuning of this unit.</p>
    </Card>
  );
}
