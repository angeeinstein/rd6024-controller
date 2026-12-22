/* Standard dialogs: confirm, message, numeric keypad, admin PIN, text prompt. */
import { useEffect, useRef, useState, type ReactNode } from 'react';
import { api, ApiError, errorMessage } from '../api/client';
import { fmt } from '../lib/format';
import { useApp } from '../store/app';
import { liveSocket } from '../store/live';
import { Modal } from './Modal';
import { openOverlay, toast, type Close } from './overlay-store';

export function confirmDialog(title: string, text: ReactNode, okLabel: string, fn: () => void, danger = false, cancelLabel = 'Cancel'): void {
  openOverlay((close) => (
    <Modal
      title={title}
      close={close}
      testId="confirm"
      footer={
        <>
          <button className="btn" onClick={close}>
            {cancelLabel}
          </button>
          <button
            className={`btn ${danger ? 'danger' : 'pri'}`}
            onClick={() => {
              close();
              fn();
            }}
          >
            {okLabel}
          </button>
        </>
      }
    >
      <div className="lead">{text}</div>
    </Modal>
  ));
}

/** The one question after every trash can: Keep or Delete. */
export function deleteDialog(title: string, text: ReactNode, fn: () => void): void {
  confirmDialog(title, text, 'Delete', fn, true, 'Keep');
}

export function infoDialog(title: string, text: ReactNode): void {
  openOverlay((close) => (
    <Modal
      title={title}
      close={close}
      footer={
        <button className="btn pri" onClick={close}>
          OK
        </button>
      }
    >
      <div className="lead">{text}</div>
    </Modal>
  ));
}

// ---------------------------------------------------------------- keypad
export interface KeypadOpts {
  title: string;
  unit?: string;
  value?: number | null;
  min?: number;
  max?: number;
  /** decimals that can be typed */
  dig?: number;
  /** a line under the display instead of the range */
  hint?: string;
  onOk: (v: number) => void;
}

export function keypad(o: KeypadOpts): void {
  openOverlay((close) => <KeypadDialog {...o} close={close} />);
}

function KeypadDialog({ title, unit = '', value, min = -Infinity, max = Infinity, dig = 2, hint, onOk, close }: KeypadOpts & { close: Close }) {
  const [s, setS] = useState(value === null || value === undefined || !Number.isFinite(value) ? '' : String(Number(value.toFixed(dig))));
  const [fresh, setFresh] = useState(true);
  const [err, setErr] = useState('');
  const key = (k: string) => {
    setErr('');
    // the first key replaces the value shown, as on a calculator
    const cur = fresh ? '' : s;
    setFresh(false);
    let n = cur;
    if (k === '⌫') n = cur.slice(0, -1);
    else if (k === '.') n = cur.includes('.') || dig === 0 ? cur : (cur || '0') + '.';
    else {
      const frac = cur.split('.')[1];
      if (frac !== undefined && frac.length >= dig) n = cur;
      else if (cur.replace('.', '').length >= 7) n = cur;
      else n = cur === '0' ? k : cur + k;
    }
    setS(n);
  };
  const set = () => {
    const v = parseFloat(s || '0');
    if (!(v >= min && v <= max)) {
      setErr(`Enter a value from ${fmt(min, dig)} to ${fmt(max, dig)} ${unit}.`);
      return;
    }
    close();
    onOk(v);
  };
  const ref = useRef({ key, set });
  ref.current = { key, set };
  useEffect(() => {
    const kd = (e: KeyboardEvent) => {
      if (/^[0-9]$/.test(e.key)) ref.current.key(e.key);
      else if (e.key === 'Backspace') ref.current.key('⌫');
      else if (e.key === '.' || e.key === ',') ref.current.key('.');
      else if (e.key === 'Enter') {
        e.preventDefault();
        ref.current.set();
      }
    };
    document.addEventListener('keydown', kd);
    return () => document.removeEventListener('keydown', kd);
  }, []);
  const range = Number.isFinite(min) && Number.isFinite(max) ? `From ${fmt(min, dig)} to ${fmt(max, dig)} ${unit}` : '';
  return (
    <Modal
      title={title}
      close={close}
      testId="keypad"
      footer={
        <>
          <button className="btn" onClick={() => (setS(''), setFresh(false))}>
            Clear
          </button>
          <span className="sp" />
          <button className="btn" onClick={close}>
            Cancel
          </button>
          <button className="btn pri" data-testid="kp-set" onClick={set}>
            Set
          </button>
        </>
      }
    >
      <div className="keypad">
        <div className={`kp-disp${fresh ? ' fresh' : ''}`}>
          <span data-testid="kp-display">{s || '0'}</span>
          <small>{unit}</small>
        </div>
        <div className="kp-hint" role="status">
          {err ? <span className="err-text">{err}</span> : hint || range}
        </div>
        <div className="keys">
          {['7', '8', '9', '4', '5', '6', '1', '2', '3', '.', '0', '⌫'].map((k) => (
            <button key={k} className={k === '⌫' ? 'fn' : ''} onClick={() => key(k)} aria-label={k === '⌫' ? 'Delete' : k === '.' ? 'Decimal point' : k}>
              {k}
            </button>
          ))}
        </div>
      </div>
    </Modal>
  );
}

// ---------------------------------------------------------------- admin PIN
/** Runs fn with admin rights: asks for the PIN first when needed, and again when the device
    answers 401 (the admin session ran out meanwhile). Errors are shown as toasts. */
export function adminAction(fn: () => Promise<unknown>, why = 'This change needs the admin PIN.'): void {
  const run = () =>
    fn().catch((e: unknown) => {
      if (e instanceof ApiError && e.needsAdmin) {
        openOverlay((close) => <PinDialog close={close} why={why} onOk={() => void fn().catch((e2: unknown) => toast(errorMessage(e2), 'err'))} />);
      } else toast(errorMessage(e), 'err');
    });
  if (useApp.getState().status?.admin) run();
  else openOverlay((close) => <PinDialog close={close} why={why} onOk={run} />);
}

/** Opens the PIN dialog; fn runs once unlocked. */
export function unlockAdmin(onOk: () => void = () => undefined, why = 'Changes to limits, Wi-Fi and firmware need the admin PIN.'): void {
  openOverlay((close) => <PinDialog close={close} why={why} onOk={onOk} />);
}

export async function lockAdmin(): Promise<void> {
  try {
    await api.adminLock();
    const st = useApp.getState().status;
    if (st) useApp.setState({ status: { ...st, admin: false } });
    liveSocket()?.reconnectNow();
    toast('Admin locked.');
  } catch (e) {
    toast(errorMessage(e), 'err');
  }
}

function PinDialog({ close, why, onOk }: { close: Close; why: string; onOk: () => void }) {
  const [pin, setPin] = useState('');
  const [err, setErr] = useState('');
  const [busy, setBusy] = useState(false);
  const submit = async (p: string) => {
    if (p.length < 4) return;
    setBusy(true);
    try {
      const r = await api.adminUnlock(p);
      const st = useApp.getState().status;
      if (st) useApp.setState({ status: { ...st, admin: true } });
      // the WebSocket learns about the session cookie only when it connects
      liveSocket()?.reconnectNow();
      close();
      toast(`Admin unlocked for ${Math.round((r?.expires_s ?? 600) / 60)} minutes.`, 'ok');
      onOk();
    } catch (e) {
      setErr(errorMessage(e));
      setPin('');
    } finally {
      setBusy(false);
    }
  };
  const press = (k: string) => {
    if (busy) return;
    setErr('');
    if (k === '⌫') setPin((p) => p.slice(0, -1));
    else if (k === 'ok') void submit(pin);
    else if (pin.length < 12) setPin(pin + k);
  };
  const ref = useRef(press);
  ref.current = press;
  useEffect(() => {
    const kd = (e: KeyboardEvent) => {
      if (/^[0-9]$/.test(e.key)) ref.current(e.key);
      else if (e.key === 'Backspace') ref.current('⌫');
      else if (e.key === 'Enter') {
        e.preventDefault();
        ref.current('ok');
      }
    };
    document.addEventListener('keydown', kd);
    return () => document.removeEventListener('keydown', kd);
  }, []);
  return (
    <Modal title="Admin PIN" close={close} testId="pin-dialog">
      <p className="lead">{why}</p>
      <div className="pin-dots" aria-label={`${pin.length} digits entered`}>
        {Array.from({ length: Math.max(4, pin.length) }, (_, i) => (
          <i key={i} className={i < pin.length ? 'f' : ''} />
        ))}
      </div>
      <div className="kp-hint" role="status">
        {err ? <span className="err-text">{err}</span> : busy ? 'Checking…' : '4 to 12 digits'}
      </div>
      <div className="keys pin">
        {['1', '2', '3', '4', '5', '6', '7', '8', '9', '⌫', '0', 'ok'].map((k) => (
          <button
            key={k}
            className={k === 'ok' ? 'pri' : k === '⌫' ? 'fn' : ''}
            onClick={() => press(k)}
            disabled={busy || (k === 'ok' && pin.length < 4)}
            aria-label={k === '⌫' ? 'Delete' : k === 'ok' ? 'Unlock' : k}
          >
            {k === 'ok' ? 'Unlock' : k}
          </button>
        ))}
      </div>
    </Modal>
  );
}

// ---------------------------------------------------------------- text prompt
export function promptText(title: string, label: string, value: string, onOk: (v: string) => void, opts: { hint?: string; allowEmpty?: boolean; maxLength?: number } = {}): void {
  openOverlay((close) => <PromptDialog close={close} title={title} label={label} value={value} onOk={onOk} {...opts} />);
}

function PromptDialog({ close, title, label, value, onOk, hint, allowEmpty, maxLength }: { close: Close; title: string; label: string; value: string; onOk: (v: string) => void; hint?: string; allowEmpty?: boolean; maxLength?: number }) {
  const [v, setV] = useState(value);
  const ok = allowEmpty || v.trim() !== '';
  const save = () => {
    if (!ok) return;
    close();
    onOk(v.trim());
  };
  return (
    <Modal
      title={title}
      close={close}
      unsaved={v.trim() !== value.trim() ? 'Discard the text you typed?' : null}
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
      <label className="field">
        <span className="label">{label}</span>
        <input value={v} autoFocus maxLength={maxLength} onChange={(e) => setV(e.target.value)} onKeyDown={(e) => e.key === 'Enter' && save()} />
      </label>
      {hint ? <p className="muted small">{hint}</p> : null}
    </Modal>
  );
}
