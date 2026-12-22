/* Settings › Interfaces: SCPI, Modbus TCP and the RTU bridge for lab software
   (docs/spec/instruments.md). Per interface its mode (off, read only, control), the address to
   paste into a tool and the clients connected now; for all three the allowed-clients list. These
   protocols have no login, so the page says so first. Reading needs nothing; every change needs
   the admin PIN. */
import { useEffect, useMemo, useRef, useState } from 'react';
import { api, ApiError, errorMessage } from '../../api/client';
import type { IfMode, IfName, Interfaces, InterfacesConfig, RemoteClient } from '../../api/types';
import { copyText } from '../../lib/clipboard';
import { useLoad } from '../../lib/hooks';
import { Icon } from '../../lib/icons';
import { addressLines, ALLOW_MAX, allowEntryProblem, clientSinceText, hostChoices, IF_LABEL, MAX_CLIENTS, MODE_LABEL, MODE_TEXT, MODES, normalizeAllow } from '../../lib/interfaces';
import { onDeviceEvent, selectRemote, useApp } from '../../store/app';
import { Card, LoadState, Toggle } from '../../ui/Card';
import { confirmDialog, lockAdmin, unlockAdmin } from '../../ui/dialogs';
import { usePinRequired } from '../../ui/security';
import { toast } from '../../ui/overlay-store';
import './interfaces.css';

const WHY = 'Changing the instrument interfaces needs the admin PIN.';

/** Runs a change with admin rights: the PIN first when the page is locked, and again when the
    controller answers 401 (its sentence is shown in the PIN dialog). Every other refusal (422
    with the controller's sentence, 409, no answer) goes to fail. */
function withAdmin(fn: () => Promise<unknown>, fail: (msg: string) => void): void {
  const show = (e: unknown) => fail(errorMessage(e));
  const run = () =>
    fn().catch((e: unknown) => {
      if (e instanceof ApiError && e.needsAdmin) unlockAdmin(() => void fn().catch(show), e.message);
      else show(e);
    });
  if (useApp.getState().status?.admin) run();
  else unlockAdmin(run, WHY);
}

type Where = IfName | 'allow';

const SUB: Record<IfName, string> = {
  scpi: 'commands for lab software, TCP 5025',
  modbus_tcp: 'the supply’s registers, TCP 502',
  rtu_bridge: 'Modbus RTU frames over TCP 8899',
};

const FOR: Record<IfName, string> = {
  scpi: 'For PyVISA, lxi-tools, EEZ Studio and your own scripts: text commands such as MEAS:VOLT? and VOLT 12.',
  modbus_tcp: 'For pymodbus, Home Assistant’s Modbus integration and PLCs: the supply’s own register map, as over its serial cable, with the same scaling.',
  rtu_bridge: 'For programs that only know a serial port: raw Modbus RTU frames over TCP, with the controller as device address 1. rd_probe.py uses it as socket://…:8899.',
};

export default function InterfacesPage() {
  const { data, error, loading, reload, setData } = useLoad(() => api.interfaces().then((r) => r.interfaces));
  const info = useLoad(() => api.info().catch(() => null));
  const wifi = useLoad(() => api.wifi().catch(() => null));
  const admin = useApp((s) => s.status?.admin ?? false);
  const pinOn = usePinRequired();
  const staIp = useApp((s) => (s.status?.wifi.sta.connected ? s.status.wifi.sta.ip : null));
  const apIp = useApp((s) => s.status?.wifi.ap.ip ?? null);
  const remote = useApp(selectRemote);
  const [busy, setBusy] = useState<Where | null>(null);
  const [errs, setErrs] = useState<Partial<Record<Where, string>>>({});

  // the lists follow the connections and changes from elsewhere: reload on their events and when
  // the count changes
  useEffect(() => onDeviceEvent((e) => (e.name.startsWith('remote_') || e.name === 'interfaces_changed') && reload()), [reload]);
  const count = remote?.clients;
  const lastCount = useRef(count);
  useEffect(() => {
    if (count === lastCount.current) return;
    lastCount.current = count;
    reload();
  }, [count, reload]);

  const hosts = useMemo(
    () => hostChoices({ hostname: info.data?.hostname ?? wifi.data?.mdns?.hostname ?? null, shared: wifi.data?.mdns?.shared ?? null, staIp, apIp }),
    [info.data, wifi.data, staIp, apIp],
  );
  const [hostPick, setHost] = useState<string | null>(null);
  const host = hostPick && hosts.includes(hostPick) ? hostPick : hosts[0];

  /** The controller confirms a change with the event interfaces_changed, shown as a toast like
      every event: no toast of the page's own. */
  const apply = (where: Where, body: InterfacesConfig, onOk?: () => void) => {
    setErrs((e) => ({ ...e, [where]: undefined }));
    withAdmin(
      () => {
        setBusy(where);
        return api.interfacesWrite(body).then(
          (r) => {
            setBusy(null);
            if (r?.interfaces) setData(r.interfaces);
            else reload();
            onOk?.();
          },
          (e: unknown) => {
            setBusy(null);
            throw e;
          },
        );
      },
      (msg) => setErrs((e) => ({ ...e, [where]: msg })),
    );
  };

  const setMode = (n: IfName, mode: IfMode) => {
    if (!data || data[n].mode === mode) return;
    const go = () => apply(n, { [n]: { mode } });
    if (mode !== 'control') return go();
    confirmDialog(
      `Allow control through ${IF_LABEL[n]}?`,
      <>
        <p>
          Any program that can reach port {data[n].port} {data.allow.length ? 'from an allowed client' : <b>from any address on the network</b>} can then change the setpoints and switch the output on, within your limits. There is no login.
        </p>
        {data.allow.length ? null : <p>Consider adding your computer or network to the allowed clients first.</p>}
      </>,
      'Allow control',
      go,
    );
  };

  const all = data ? (['scpi', 'modbus_tcp', 'rtu_bridge'] as IfName[]) : [];
  const anyOn = data ? all.some((n) => data[n].mode !== 'off') : false;
  return (
    <>
      <Card
        title="Instrument interfaces"
        help="settings-interfaces"
        testId="interfaces"
        actions={
          admin ? (
            pinOn ? (
              <button className="btn sm" onClick={() => void lockAdmin()}>
                Lock
              </button>
            ) : null
          ) : (
            <button className="btn sm" onClick={() => unlockAdmin(undefined, WHY)} data-testid="unlock">
              Unlock to change
            </button>
          )
        }
      >
        <p>Lab software can read and set the supply through the controller over the network: SCPI (as a bench instrument), Modbus TCP (the supply’s own registers) and the RTU bridge (for programs that expect a serial port). All three are off until you switch them on.</p>
        <div className="note warn" role="note" data-testid="if-warning">
          <b>These protocols have no login.</b> Anyone who can reach the controller on the network can use an interface that is on: no PIN, no password. Prefer <b>Read only</b>, switch on only what you use, and limit the allowed clients to your own computer or network. Output off and STOP are always accepted.
        </div>
        <LoadState loading={loading && !data} error={error} reload={reload} />
        {data ? (
          <>
            <div className="if-host">
              <span className="label">Address the controller as</span>
              <div className="seg" role="radiogroup" aria-label="Address the controller as" data-testid="if-host">
                {hosts.map((h) => (
                  <button key={h} role="radio" aria-checked={h === host} className={h === host ? 'on' : ''} onClick={() => setHost(h)}>
                    {h}
                  </button>
                ))}
              </div>
              <p className="muted small">A .local name keeps working when the IP address changes; the IP address works where .local names are not resolved.</p>
            </div>
            <p className="small" data-testid="if-summary">
              {anyOn ? connectedText(all.reduce((k, n) => k + data[n].clients.length, 0)) : 'All interfaces are off.'}
              {data.errors > 0 ? ` Since the controller started, ${data.errors} ${data.errors === 1 ? 'request from a program was' : 'requests from programs were'} refused or not understood (SCPI errors and refused Modbus requests): a SCPI script sees why with SYST:ERR?.` : ''}
            </p>
            {admin ? null : <p className="note">Changing anything here needs the admin PIN: tap “Unlock to change”, or just choose, and the PIN is asked for.</p>}
          </>
        ) : null}
      </Card>
      {data
        ? all.map((n) => (
            <IfCard key={n} name={n} data={data} host={host} busy={busy !== null} err={errs[n]} setMode={(m) => setMode(n, m)} setVxi11={(v) => apply('scpi', { scpi: { vxi11: v } })} />
          ))
        : null}
      {data ? <AllowCard data={data} busy={busy !== null} err={errs.allow} staIp={staIp} save={(list, onOk) => apply('allow', { allow: list }, onOk)} clearErr={() => setErrs((e) => ({ ...e, allow: undefined }))} /> : null}
    </>
  );
}

function connectedText(n: number): string {
  return n === 0 ? 'No program is connected now.' : `${n} ${n === 1 ? 'program is' : 'programs are'} connected now.`;
}

function IfCard({ name, data, host, busy, err, setMode, setVxi11 }: { name: IfName; data: Interfaces; host: string; busy: boolean; err?: string; setMode: (m: IfMode) => void; setVxi11: (v: boolean) => void }) {
  const d = data[name];
  const vxi11 = name === 'scpi' ? data.scpi.vxi11 : false;
  const lines = addressLines(name, host, { port: d.port, vxi11 });
  const max = MAX_CLIENTS[name];
  return (
    <Card title={IF_LABEL[name]} sub={SUB[name]} testId={`if-${name}`} className={d.mode === 'off' ? 'if-off' : ''}>
      <p>{FOR[name]}</p>
      <div className="choices if-modes" role="radiogroup" aria-label={`${IF_LABEL[name]} mode`}>
        {MODES.map((m) => (
          <button key={m} role="radio" aria-checked={d.mode === m} className={`choice${d.mode === m ? ' on' : ''}`} disabled={busy} onClick={() => setMode(m)} data-testid={`if-${name}-${m}`}>
            <span>
              <b>{MODE_LABEL[m]}</b>
              <small>{MODE_TEXT[m]}</small>
            </span>
          </button>
        ))}
      </div>
      {err ? (
        <p className="err-text" role="alert" data-testid={`if-${name}-error`}>
          {err}
        </p>
      ) : null}
      {name === 'scpi' ? (
        <div className="if-switch">
          <Toggle label="VXI-11" on={vxi11} onChange={setVxi11} disabled={busy} />
          <span>
            <b>VXI-11</b> as well <span className="muted">(TCP and UDP 111, TCP {data.scpi.vxi11_port})</span>: PyVISA’s <code>TCPIP::…::INSTR</code> addresses, NI-MAX and LabVIEW find the controller by itself.
          </span>
        </div>
      ) : null}
      <div className="if-addr" data-testid={`if-${name}-address`}>
        <span className="label">Address{d.mode === 'off' ? ' (once it is on)' : ''}</span>
        {lines.map((l) => (
          <div key={l.text} className="addrline">
            <code className="mono" data-testid="if-address-text">
              {l.text}
            </code>
            <span className="muted small">{l.what}</span>
            <CopyButton text={l.text} />
          </div>
        ))}
      </div>
      <div className="if-clients" data-testid={`if-${name}-clients`}>
        <span className="label">
          Connected now{d.mode === 'off' ? '' : ` (at most ${max} at a time)`}
        </span>
        {d.mode === 'off' ? (
          <p className="muted small">None: the port is closed.</p>
        ) : d.clients.length ? (
          d.clients.map((c, k) => <ClientRow key={`${c.address}-${c.via ?? ''}-${k}`} c={c} />)
        ) : (
          <p className="muted small">No program is connected. A program silent for 10 minutes is disconnected.</p>
        )}
      </div>
      {name === 'rtu_bridge' ? (
        <p className="note" data-testid="if-bridge-unchecked">
          <b>Not checked yet:</b> whether the original Riden PC software works through a virtual COM port connected to this bridge. It is tried when the supply is on the bench (phase 0).
        </p>
      ) : null}
    </Card>
  );
}

function ClientRow({ c }: { c: RemoteClient }) {
  const tMs = useApp((s) => s.status?.t_ms ?? null);
  return (
    <div className="clientrow" data-testid="if-client">
      <code className="mono">{c.address}</code>
      {c.via ? <span className="mini">{c.via === 'vxi11' ? 'VXI-11' : 'raw socket'}</span> : null}
      <span className="muted small">
        {clientSinceText(c, tMs)}
      </span>
    </div>
  );
}

function CopyButton({ text }: { text: string }) {
  return (
    <button
      className="btn sm"
      aria-label={`Copy ${text}`}
      title="Copy"
      onClick={() =>
        void copyText(text).then((ok) => toast(ok ? `Copied ${text}` : 'This browser did not allow copying: select the address and copy it by hand.', ok ? 'ok' : 'warn'))
      }
    >
      <Icon name="copy" size={15} />
      Copy
    </button>
  );
}

function AllowCard({ data, busy, err, staIp, save, clearErr }: { data: Interfaces; busy: boolean; err?: string; staIp: string | null; save: (list: string[], onOk?: () => void) => void; clearErr: () => void }) {
  const [text, setText] = useState('');
  const [problem, setProblem] = useState<string | null>(null);
  const list = data.allow;
  const example = staIp && /^\d+\.\d+\.\d+\.\d+$/.test(staIp) ? `${staIp.split('.').slice(0, 3).join('.')}.0/24` : '192.168.1.0/24';
  const add = () => {
    const e = normalizeAllow(text);
    const p = list.length >= ALLOW_MAX ? `The list holds at most ${ALLOW_MAX} entries. Remove one first.` : allowEntryProblem(e) ?? (list.includes(e) ? `${e} is in the list already.` : null);
    setProblem(p);
    if (p) return;
    // the field is emptied once the controller has taken the entry
    save([...list, e], () => setText(''));
  };
  const remove = (e: string) => save(list.filter((x) => x !== e));
  return (
    <Card title="Allowed clients" sub="for all three interfaces" testId="if-allow">
      <p>
        Only these addresses and networks may connect to SCPI, Modbus TCP and the RTU bridge; any other is disconnected at once, without an answer. <b>Empty means any address</b> that can reach the controller. This web page is not affected. At most {ALLOW_MAX} entries.
      </p>
      {list.length ? (
        <ul className="allowlist" data-testid="if-allow-list">
          {list.map((e) => (
            <li key={e}>
              <code className="mono">{e}</code>
              <span className="muted small">{e.includes('/') ? 'a network' : 'one address'}</span>
              <button className="btn sm" disabled={busy} onClick={() => remove(e)} aria-label={`Remove ${e}`}>
                Remove
              </button>
            </li>
          ))}
        </ul>
      ) : (
        <p className="muted" data-testid="if-allow-empty">
          No entries: any address may connect.
        </p>
      )}
      <div className="allow-add">
        <input
          value={text}
          placeholder={`e.g. 192.168.1.20 or ${example}`}
          aria-label="Address or network to allow"
          aria-invalid={!!problem}
          maxLength={18}
          onChange={(e) => {
            setText(e.target.value);
            setProblem(null);
            clearErr();
          }}
          onKeyDown={(e) => e.key === 'Enter' && add()}
          data-testid="if-allow-input"
        />
        <button className="btn pri" disabled={busy || !text.trim()} onClick={add} data-testid="if-allow-add">
          Add
        </button>
      </div>
      {problem || err ? (
        <p className="err-text" role="alert" data-testid="if-allow-error">
          {problem ?? err}
        </p>
      ) : null}
    </Card>
  );
}
