/* Factory defaults still in use (the admin PIN 1234, the access point's printed password):
   a calm reminder until they are changed, like a router's first-setup notice, and the dialogs
   that change them. */
import { useState } from 'react';
import { api, errorMessage } from '../api/client';
import type { Security } from '../api/types';
import { useApp } from '../store/app';
import { navigate } from '../store/route';
import { adminAction } from './dialogs';
import { Modal } from './Modal';
import { openOverlay, toast, type Close } from './overlay-store';

/** The defaults still in use, or null while unknown. */
export function useSecurity(): Security | null {
  return useApp((s) => s.status?.security ?? null);
}

/** False while the admin PIN is switched off (D17): then there is nothing to lock or unlock. An older
    firmware without the switch always asks for the PIN. */
export function usePinRequired(): boolean {
  return useApp((s) => s.status?.security?.pin_required !== false);
}

export function defaultsInUse(sec: Security | null): number {
  return sec ? Number(sec.default_pin) + Number(sec.default_ap_password) : 0;
}

/** The reminder card on Settings › Device and Wi-Fi; nothing when no default is in use. */
export function SecurityNotice({ where }: { where: 'device' | 'wifi' }) {
  const sec = useSecurity();
  if (!defaultsInUse(sec)) return null;
  return (
    <div className="notice" role="note" data-testid="security-notice">
      <b>Finish the setup: {sec!.default_pin && sec!.default_ap_password ? 'two factory defaults are' : 'a factory default is'} still in use.</b>
      <ul>
        {sec!.default_pin ? (
          <li>
            The admin PIN is still <b>1234</b>. Anyone on the same network could change the limits or the firmware.{' '}
            <button className="linkbtn" onClick={() => openChangePin()}>
              Change the PIN
            </button>
          </li>
        ) : null}
        {sec!.default_ap_password ? (
          <li>
            The controller’s own Wi-Fi (access point) still has its factory password.{' '}
            {where === 'wifi' ? (
              <button className="linkbtn" onClick={() => openApPassword()}>
                Set a new password
              </button>
            ) : (
              <button className="linkbtn" onClick={() => navigate({ tab: 'settings', page: 'wifi' })}>
                Change it under Wi-Fi
              </button>
            )}
          </li>
        ) : null}
      </ul>
    </div>
  );
}

const PIN_RE = /^\d{4,12}$/;

function ChangePinDialog({ close }: { close: Close }) {
  const [old, setOld] = useState('');
  const [pin, setPin] = useState('');
  const [again, setAgain] = useState('');
  const [err, setErr] = useState('');
  const [busy, setBusy] = useState(false);
  const problem = !PIN_RE.test(pin) ? 'The new PIN has 4 to 12 digits.' : pin !== again ? 'The two new PINs differ.' : pin === '1234' ? 'Choose a PIN other than 1234.' : '';
  const save = async () => {
    if (problem || !old) {
      setErr(problem || 'Enter the current PIN.');
      return;
    }
    setBusy(true);
    try {
      await api.adminPin(old, pin);
      const st = useApp.getState().status;
      if (st?.security) useApp.setState({ status: { ...st, security: { ...st.security, default_pin: false } } });
      close();
      toast('Admin PIN changed. Keep it somewhere safe: there is no way to read it back.', 'ok');
    } catch (e) {
      setErr(errorMessage(e));
    } finally {
      setBusy(false);
    }
  };
  const digits = (set: (v: string) => void) => (e: React.ChangeEvent<HTMLInputElement>) => {
    setErr('');
    set(e.target.value.replace(/\D/g, '').slice(0, 12));
  };
  return (
    <Modal
      title="Change the admin PIN"
      close={close}
      form
      help="settings-device"
      testId="pin-change"
      footer={
        <>
          <button className="btn" onClick={close}>
            Cancel
          </button>
          <button className="btn pri" disabled={busy} onClick={() => void save()}>
            Change PIN
          </button>
        </>
      }
    >
      <p>The admin PIN protects the limits, the Wi-Fi settings and firmware updates. Use 4 to 12 digits.</p>
      <label className="field">
        <span className="label">Current PIN</span>
        <input type="password" inputMode="numeric" autoComplete="current-password" value={old} onChange={digits(setOld)} autoFocus />
      </label>
      <div className="formgrid">
        <label className="field">
          <span className="label">New PIN</span>
          <input type="password" inputMode="numeric" autoComplete="new-password" value={pin} onChange={digits(setPin)} />
        </label>
        <label className="field">
          <span className="label">New PIN again</span>
          <input type="password" inputMode="numeric" autoComplete="new-password" value={again} onChange={digits(setAgain)} onKeyDown={(e) => e.key === 'Enter' && void save()} />
        </label>
      </div>
      {err ? <p className="err-text">{err}</p> : null}
    </Modal>
  );
}

export function openChangePin(): void {
  openOverlay((close) => <ChangePinDialog close={close} />);
}

/** Puts the answer of POST /api/admin/required into the status, so the UI follows at once. */
function applyRequired(r: { pin_required: boolean; admin: boolean }): void {
  const st = useApp.getState().status;
  if (st?.security) useApp.setState({ status: { ...st, admin: r.admin, security: { ...st.security, pin_required: r.pin_required, default_pin: false } } });
}

/** D17: switching the PIN on always sets a new one; every session ends, this page's too. */
function PinOnDialog({ close }: { close: Close }) {
  const [pin, setPin] = useState('');
  const [again, setAgain] = useState('');
  const [err, setErr] = useState('');
  const [busy, setBusy] = useState(false);
  const problem = !PIN_RE.test(pin) ? 'The PIN has 4 to 12 digits.' : pin !== again ? 'The two PINs differ.' : pin === '1234' ? 'Choose a PIN other than 1234.' : '';
  const save = async () => {
    if (problem) {
      setErr(problem);
      return;
    }
    setBusy(true);
    try {
      applyRequired(await api.adminRequired(true, pin));
      close();
      toast('Admin PIN on. Changes to limits, Wi-Fi and firmware ask for it from now on. Keep it somewhere safe: there is no way to read it back.', 'ok');
    } catch (e) {
      setErr(errorMessage(e));
    } finally {
      setBusy(false);
    }
  };
  const digits = (set: (v: string) => void) => (e: React.ChangeEvent<HTMLInputElement>) => {
    setErr('');
    set(e.target.value.replace(/\D/g, '').slice(0, 12));
  };
  return (
    <Modal
      title="Switch the admin PIN on"
      close={close}
      form
      help="settings-device"
      testId="pin-on"
      footer={
        <>
          <button className="btn" onClick={close}>
            Cancel
          </button>
          <button className="btn pri" disabled={busy} onClick={() => void save()}>
            Switch on
          </button>
        </>
      }
    >
      <p>With the PIN on, changes to the limits, the Wi-Fi and the firmware ask for it. Reading values and switching the output never do. Choose a PIN of 4 to 12 digits.</p>
      <div className="formgrid">
        <label className="field">
          <span className="label">PIN</span>
          <input type="password" inputMode="numeric" autoComplete="new-password" value={pin} onChange={digits(setPin)} autoFocus />
        </label>
        <label className="field">
          <span className="label">PIN again</span>
          <input type="password" inputMode="numeric" autoComplete="new-password" value={again} onChange={digits(setAgain)} onKeyDown={(e) => e.key === 'Enter' && void save()} />
        </label>
      </div>
      {err ? <p className="err-text">{err}</p> : null}
    </Modal>
  );
}

/** The switch on Settings › Device and firmware: on asks for a new PIN, off asks for the current one. */
export function setPinRequired(on: boolean): void {
  if (on) {
    openOverlay((close) => <PinOnDialog close={close} />);
    return;
  }
  adminAction(
    () =>
      api.adminRequired(false).then((r) => {
        applyRequired(r);
        toast('Admin PIN off. Settings can be changed without it.', 'ok');
      }),
    'Switching the PIN off needs the PIN once more.',
  );
}

function ApPasswordDialog({ close, saved }: { close: Close; saved?: () => void }) {
  const [pw, setPw] = useState('');
  const [show, setShow] = useState(false);
  const ok = pw.length >= 8 && pw.length <= 63;
  const save = () =>
    adminAction(
      () =>
        api.wifiSettings({ ap_password: pw }).then(() => {
          const st = useApp.getState().status;
          if (st?.security) useApp.setState({ status: { ...st, security: { ...st.security, default_ap_password: false } } });
          close();
          toast('Access point password changed. Phones connected to it must reconnect with the new one.', 'ok');
          saved?.();
        }),
      'Changing the Wi-Fi needs the admin PIN.',
    );
  return (
    <Modal
      title="Access point password"
      close={close}
      form
      help="settings-wifi"
      testId="ap-password"
      footer={
        <>
          <button className="btn" onClick={close}>
            Cancel
          </button>
          <button className="btn pri" disabled={!ok} onClick={save}>
            Save
          </button>
        </>
      }
    >
      <p>The password of the controller’s own Wi-Fi network, the one you join when no other network is around. If you are connected through it now, you will need to reconnect with the new password.</p>
      <label className="field">
        <span className="label">New password (8 to 63 characters)</span>
        <input type={show ? 'text' : 'password'} value={pw} maxLength={63} autoComplete="new-password" onChange={(e) => setPw(e.target.value)} autoFocus />
      </label>
      <label className="check">
        <input type="checkbox" checked={show} onChange={(e) => setShow(e.target.checked)} /> Show the password
      </label>
      {pw && !ok ? <p className="err-text">Use 8 to 63 characters.</p> : null}
    </Modal>
  );
}

export function openApPassword(saved?: () => void): void {
  openOverlay((close) => <ApPasswordDialog close={close} saved={saved} />);
}
