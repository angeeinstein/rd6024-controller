/* Add or edit a battery: name, profile (grouped by family), cells in series, capacity, the
   charge current limit (the profile's C-rate or an own maximum), BMS, probe, notes. The form
   checks the library's rules as the controller does; a refusal from the controller is shown as
   it is. */
import { useState } from 'react';
import { api, errorMessage } from '../../api/client';
import type { Battery, Profile } from '../../api/types';
import { finalVCell, formOf, groupProfiles, METHOD_TEXT, needsBms, profileCurrent, splitNotes, validateBattery, type BatteryForm, type FormErrors } from '../../lib/charge';
import { loadBatteries, selectBattery, useBattery } from '../../store/battery';
import { Toggle } from '../../ui/Card';
import { Modal } from '../../ui/Modal';
import { modelInfo } from '../../lib/models';
import { useApp } from '../../store/app';
import { openStartDialog } from './StartDialog';
import { openOverlay, toast, type Close } from '../../ui/overlay-store';

/** `once`: the library is unavailable: the values are for one charge only (not saved); "Next"
    opens the start dialog with them. */
export function openBatteryDialog(b: Battery | null, once = false): void {
  openOverlay((close) => <BatteryDialog b={b} once={once} close={close} />);
}

function Summary({ p, f }: { p: Profile; f: BatteryForm }) {
  const iDig = useApp((s) => modelInfo(s.supply?.psu.model ?? s.status?.psu.model).i_dig);
  const n = Number(f.cells);
  const cap = Number(f.capacity_ah);
  const okN = Number.isInteger(n) && n >= 1;
  const okC = cap > 0;
  const vf = finalVCell(p);
  const own = f.limit === 'own' && Number(f.max_a) > 0 ? Number(f.max_a) : null;
  const verify = splitNotes(p.notes).verify;
  return (
    <div className="note" data-testid="bat-profile-summary">
      <b>{p.name}</b>: {METHOD_TEXT[p.method]}.
      {okN && vf !== null ? (
        <>
          {' '}
          {n} {n === 1 ? 'cell' : 'cells'}: {(p.cell.nominal_v * n).toFixed(1)} V nominal, charged to {(vf * n).toFixed(2)} V ({vf} V per cell).
        </>
      ) : null}
      {okC ? <> Charge current {profileCurrent(p, { capacity_ah: cap, max_charge_a: own }, iDig).toFixed(iDig)} A ({p.current.charge_c}C, at most {p.current.max_c}C).</> : null}
      {verify ? <span className="block muted small">Some values of this profile are still to be verified: see the profile’s notes below the battery.</span> : null}
    </div>
  );
}

function BatteryDialog({ b, once, close }: { b: Battery | null; once: boolean; close: Close }) {
  const profiles = useBattery((s) => s.profiles) ?? [];
  const [f, setF] = useState<BatteryForm>(() => formOf(b));
  // a stored battery whose profile is no longer built in: say so at once
  const [touched, setTouched] = useState<Set<string>>(() => new Set(b && profiles.length && !profiles.some((p) => p.id === b.profile_id) ? ['profile_id'] : []));
  const [busy, setBusy] = useState(false);
  const [serverErr, setServerErr] = useState<string | null>(null);
  const initial = formOf(b);
  const changed = JSON.stringify(initial) !== JSON.stringify(f);
  const { errors, input } = validateBattery(f, profiles.map((p) => p.id));
  const p = profiles.find((x) => x.id === f.profile_id) ?? null;
  const set = <K extends keyof BatteryForm>(k: K, v: BatteryForm[K]) => {
    setF((x) => ({ ...x, [k]: v }));
    setServerErr(null);
  };
  const touch = (k: string) => setTouched((t) => new Set(t).add(k));
  const shown = (k: keyof FormErrors) => (touched.has(k) || touched.has('*') ? errors[k] : undefined);
  const save = () => {
    setTouched(new Set(['*']));
    if (!input) return;
    if (once) {
      const p = profiles.find((x) => x.id === input.profile_id);
      if (!p) return;
      close();
      openStartDialog({ ...input, id: '', created_utc: null }, p, input);
      return;
    }
    setBusy(true);
    (b ? api.batteryUpdate(b.id, input) : api.batteryAdd(input)).then(
      (r) => {
        toast(b ? `${input.name} saved.` : `${input.name} added.`, 'ok');
        close();
        void loadBatteries().then(() => selectBattery(r.battery.id));
      },
      (e: unknown) => {
        setBusy(false);
        setServerErr(errorMessage(e));
      },
    );
  };
  const field = (k: keyof FormErrors) => ({ 'aria-invalid': shown(k) ? true : undefined, onBlur: () => touch(k) });
  return (
    <Modal
      title={once ? 'The battery for this charge' : b ? `Edit ${b.name}` : 'Add a battery'}
      close={close}
      unsaved={changed ? (once ? 'Discard these values?' : b ? 'Discard the changes to this battery?' : 'Discard this new battery?') : null}
      help="battery"
      testId="bat-dialog"
      footer={
        <>
          <button className="btn" onClick={close}>
            Cancel
          </button>
          <button className="btn pri" disabled={busy || (!input && (touched.has('*') || (Object.keys(errors) as (keyof FormErrors)[]).some((k) => shown(k))))} onClick={save} data-testid="bat-save">
            {once ? 'Next' : busy ? 'Saving…' : b ? 'Save' : 'Add'}
          </button>
        </>
      }
    >
      <label className="field">
        <span className="label">Name</span>
        <input value={f.name} onChange={(e) => set('name', e.target.value)} maxLength={40} autoFocus={!b} placeholder="e.g. Drone pack 1" data-testid="bat-name" {...field('name')} />
        {shown('name') ? <span className="err-text small">{shown('name')}</span> : null}
      </label>
      <label className="field">
        <span className="label">Profile (chemistry)</span>
        <select value={f.profile_id} onChange={(e) => set('profile_id', e.target.value)} data-testid="bat-profile" {...field('profile_id')}>
          <option value="">Choose a profile</option>
          {f.profile_id && profiles.length && !profiles.some((x) => x.id === f.profile_id) ? (
            <option value={f.profile_id} disabled>
              {f.profile_id} (not available)
            </option>
          ) : null}
          {groupProfiles(profiles).map((g) => (
            <optgroup key={g.family} label={g.label}>
              {g.profiles.map((x) => (
                <option key={x.id} value={x.id}>
                  {x.name}
                </option>
              ))}
            </optgroup>
          ))}
        </select>
        {shown('profile_id') ? <span className="err-text small">{shown('profile_id')}</span> : null}
      </label>
      <div className="formgrid">
        <label className="field">
          <span className="label">Cells in series</span>
          <input type="number" inputMode="numeric" min={1} max={64} step={1} value={f.cells} onChange={(e) => set('cells', e.target.value)} data-testid="bat-cells" {...field('cells')} />
          {shown('cells') ? <span className="err-text small">{shown('cells')}</span> : null}
        </label>
        <label className="field">
          <span className="label">Capacity (Ah)</span>
          <input type="number" inputMode="decimal" min={0} step="any" value={f.capacity_ah} onChange={(e) => set('capacity_ah', e.target.value)} data-testid="bat-capacity" {...field('capacity_ah')} />
          {shown('capacity_ah') ? <span className="err-text small">{shown('capacity_ah')}</span> : null}
          {p?.family === 'capacitor' ? <span className="muted small">For a supercapacitor: farads of one cell × rated volts per cell ÷ 3600 (100 F × 2.7 V = 0.075 Ah).</span> : null}
        </label>
      </div>
      {p ? <Summary p={p} f={f} /> : null}
      <span className="label">Charge current</span>
      <div className="seg wide" role="group" aria-label="Charge current">
        <button className={f.limit === 'profile' ? 'on' : ''} aria-pressed={f.limit === 'profile'} onClick={() => set('limit', 'profile')} data-testid="bat-limit-profile">
          The profile’s C-rate
        </button>
        <button className={f.limit === 'own' ? 'on' : ''} aria-pressed={f.limit === 'own'} onClick={() => set('limit', 'own')} data-testid="bat-limit-own">
          At most
        </button>
      </div>
      {f.limit === 'own' ? (
        <label className="field">
          <span className="label">The battery’s own maximum charge current (A)</span>
          <input type="number" inputMode="decimal" min={0} step="any" value={f.max_a} onChange={(e) => set('max_a', e.target.value)} data-testid="bat-max-a" {...field('max_a')} />
          {shown('max_a') ? <span className="err-text small">{shown('max_a')}</span> : <span className="muted small">From the battery’s datasheet or label. The charge never goes above it, nor above the profile’s maximum.</span>}
        </label>
      ) : null}
      <div className="row">
        <span className="k">
          It has a BMS or a balancing circuit
          <small className="muted block">A protection board that watches every cell. Multi-cell lithium, sodium and supercapacitor packs need one: the controller cannot see single cells.</small>
        </span>
        <span className="v">
          <Toggle label="It has a BMS or a balancing circuit" on={f.has_bms} onChange={(v) => set('has_bms', v)} />
        </span>
      </div>
      {needsBms(p, Number(f.cells)) && !f.has_bms ? <p className="note warn">Without a BMS, a pack of {f.cells} {p?.chemistry} cells is refused when it is checked.</p> : null}
      <div className="row">
        <span className="k">
          The supply’s temperature probe is on it
          <small className="muted block">Then the charge stops when the battery gets too hot or too cold, or the probe is lost; lead-acid voltages follow the temperature; nickel can charge faster than C/10.</small>
        </span>
        <span className="v">
          <Toggle label="The supply’s temperature probe is on it" on={f.temp_probe} onChange={(v) => set('temp_probe', v)} />
        </span>
      </div>
      <label className="field" style={{ marginTop: 10 }}>
        <span className="label">Notes ({200 - new TextEncoder().encode(f.notes).length} left)</span>
        <textarea rows={2} value={f.notes} onChange={(e) => set('notes', e.target.value)} {...field('notes')} />
        {shown('notes') ? <span className="err-text small">{shown('notes')}</span> : null}
      </label>
      {serverErr ? (
        <p className="note bad" role="alert" data-testid="bat-server-error">
          {serverErr}
        </p>
      ) : null}
    </Modal>
  );
}
