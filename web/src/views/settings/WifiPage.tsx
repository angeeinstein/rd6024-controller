/* Settings › Wi-Fi: the connection now, saved networks, scan, add (personal or enterprise) and
   delete. Changes need the admin PIN. */
import { useState } from 'react';
import { api, ApiError, errorMessage } from '../../api/client';
import type { NetworkAdd, ScanResult, WifiInfo } from '../../api/types';
import { fmtUtcClock, rssiBars } from '../../lib/format';
import { openApPassword, SecurityNotice } from '../../ui/security';
import { useLoad } from '../../lib/hooks';
import { Card, LoadState, Row, Toggle } from '../../ui/Card';
import { adminAction, confirmDialog } from '../../ui/dialogs';
import { Modal } from '../../ui/Modal';
import { openOverlay, toast, type Close } from '../../ui/overlay-store';

function Bars({ rssi }: { rssi: number | null }) {
  const n = rssiBars(rssi);
  return (
    <span className="wb" title={rssi === null ? '' : `${rssi} dBm`}>
      {[1, 2, 3, 4].map((b) => (
        <i key={b} className={b <= n ? '' : 'off'} />
      ))}
    </span>
  );
}

export default function WifiPage() {
  const { data, error, loading, reload } = useLoad(() => api.wifi());
  const [scan, setScan] = useState<ScanResult[] | null>(null);
  const [scanning, setScanning] = useState(false);
  const sorted = (r: ScanResult[]) => [...r].sort((a, b) => b.rssi - a.rssi);

  const startScan = async () => {
    setScanning(true);
    try {
      await api.wifiScanStart();
      // 200 with the list when done (a few seconds); 202 {scanning, results} with the previous
      // list meanwhile, shown greyed out
      for (let k = 0; k < 15; k++) {
        await new Promise((r) => setTimeout(r, 1000));
        const r = await api.wifiScanResults().catch((e: unknown) => {
          if (e instanceof ApiError && e.status === 409) return null;
          throw e;
        });
        if (Array.isArray(r)) {
          setScan(sorted(r));
          return;
        }
        if (r && Array.isArray(r.results) && scan === null) setScan(sorted(r.results));
      }
      toast('The scan found nothing in 15 s. Try again.', 'warn');
    } catch (e) {
      toast(errorMessage(e), 'err');
    } finally {
      setScanning(false);
    }
  };

  const del = (ssid: string) =>
    confirmDialog(
      'Forget this network?',
      <p>
        The controller forgets <b>{ssid}</b> and its password. If it is connected through this network now, it switches to another saved network or to its own access point, and this page may lose the connection.
      </p>,
      'Forget',
      () =>
        adminAction(
          () =>
            api.wifiDelete(ssid).then(() => {
              toast(`${ssid} forgotten.`, 'ok');
              reload();
            }),
          'Changing the Wi-Fi needs the admin PIN.',
        ),
      true,
    );

  const connect = (ssid: string) =>
    adminAction(
      () =>
        api.wifiConnect(ssid).then(() => {
          toast(`Connecting to ${ssid}. If this page loses the connection, join ${ssid} with this device too.`, 'ok');
          setTimeout(reload, 3000);
        }),
      'Changing the Wi-Fi needs the admin PIN.',
    );

  const add = (preset?: ScanResult) => openOverlay((close) => <AddDialog close={close} preset={preset} saved={reload} />);

  return (
    <>
      <SecurityNotice where="wifi" />
      <Card title="Wi-Fi" help="settings-wifi" testId="wifi" actions={<button className="btn sm" onClick={reload}>Refresh</button>}>
        <LoadState loading={loading && !data} error={error} reload={reload} />
        {data ? (
          <>
            <Row k="Connected to">
              {data.sta.connected ? (
                <>
                  <Bars rssi={data.sta.rssi} /> {data.sta.ssid} · {data.sta.ip}
                </>
              ) : (
                'no network'
              )}
            </Row>
            <Row k="Own access point" title="Always on, so the controller can always be reached">
              {data.ap.clients} {data.ap.clients === 1 ? 'device' : 'devices'} connected
            </Row>
            {data.reason ? <Row k="Last disconnect">{data.reason}</Row> : null}
            {data.time_synced !== undefined ? (
              <Row k="Clock" title="The controller sets its clock from the internet (NTP) when it can">
                {data.time_synced ? 'internet time' : 'no internet time yet: set from this browser'}
              </Row>
            ) : null}
            {data.tx_power_reduced ? (
              <p className="note warn" data-testid="tx-reduced">
                <b>Wi-Fi power is lowered.</b> The controller’s own power supply dipped while it was sending (a brownout), so it now sends more quietly: the range is shorter. Power the controller from a stronger 5 V source; full power comes back after a restart.
              </p>
            ) : null}
          </>
        ) : null}
      </Card>
      <Card title="Saved networks" sub="up to 8, the last one that worked is tried first" actions={<button className="btn sm pri" onClick={() => add()} data-testid="wifi-add">Add network</button>}>
        {data?.saved.length ? (
          data.saved.map((n) => (
            <div className="listrow" key={n.ssid} data-testid="saved-network">
              <span className="lr-main">
                <b>{n.ssid}</b>
                <small className="muted">
                  {n.enterprise ? 'Enterprise · ' : ''}
                  {n.connected ? 'connected now' : n.last_ok_utc ? `last connected ${fmtUtcClock(n.last_ok_utc)} on ${n.last_ok_utc.slice(0, 10)}` : 'never connected yet'}
                </small>
              </span>
              {n.connected ? <span className="mini ok">connected</span> : null}
              {n.wrong_password ? (
                <span className="mini bad" title="The router refused or did not finish the password check on the last tries.">
                  password refused?
                </span>
              ) : null}
              {n.connected ? null : (
                <button className="btn sm" onClick={() => connect(n.ssid)}>
                  Connect now
                </button>
              )}
              <button className="btn sm" onClick={() => del(n.ssid)}>
                Forget
              </button>
            </div>
          ))
        ) : data ? (
          <p className="muted">No saved networks. The controller is reachable on its own access point.</p>
        ) : null}
      </Card>
      <Card
        title="Networks nearby"
        actions={
          <button className="btn sm" disabled={scanning} onClick={() => void startScan()} data-testid="wifi-scan">
            {scanning ? 'Scanning…' : 'Scan'}
          </button>
        }
      >
        {scanning ? (
          <p className="scanning muted" role="status">
            <span className="spinner sm" aria-hidden="true" /> Scanning… {scan?.length ? 'The list below is from the last scan.' : ''}
          </p>
        ) : null}
        {scan === null ? (
          scanning ? null : <p className="muted">Tap Scan to list the networks the controller can see. Scanning takes a few seconds.</p>
        ) : scan.length ? (
          <div className={scanning ? 'stale-list' : undefined}>{scan.map((r) => (
            <button className="listrow btnrowlike" key={`${r.ssid}-${r.channel}`} onClick={() => add(r)} data-testid="scan-result">
              <Bars rssi={r.rssi} />
              <span className="lr-main">
                <b>{r.ssid || <i className="muted">(hidden)</i>}</b>
                <small className="muted">
                  channel {r.channel} · {r.enterprise ? 'enterprise' : r.secure ? 'password' : 'open'}
                  {r.saved ? ' · saved' : ''}
                </small>
              </span>
              <span className="chev">›</span>
            </button>
          ))}</div>
        ) : (
          <p className="muted">No networks found.</p>
        )}
      </Card>
      {data ? <ApCard ap={data.ap} mdns={data.mdns} reload={reload} /> : null}
    </>
  );
}

function ApCard({ ap, mdns, reload }: { ap: WifiInfo['ap']; mdns: WifiInfo['mdns']; reload: () => void }) {
  const [shared, setShared] = useState<boolean | null>(mdns?.shared ?? null);
  const setMdns = (v: boolean) => {
    setShared(v);
    adminAction(
      () =>
        api.wifiSettings({ mdns_shared: v }).then(
          () => toast(v ? 'The controller also answers as rd6024.local.' : 'The controller answers only under its own name now.', 'ok'),
          (e: unknown) => {
            setShared(!v);
            throw e;
          },
        ),
      'Changing the Wi-Fi needs the admin PIN.',
    );
  };
  return (
    <Card title="Access point and name" testId="ap-card">
      <Row k="Own network" title="Always on, so the controller can be reached without a router">
        {ap.ssid} · http://{ap.ip}
      </Row>
      <div className="row">
        <span className="k">
          Its password
          <small className="muted block">{ap.default_password ? 'still the factory password (see the help): change it' : 'changed'}</small>
        </span>
        <span className="v">
          {ap.default_password ? <span className="mini warn">factory</span> : null}{' '}
          <button className="btn sm" onClick={() => openApPassword(reload)} data-testid="ap-password-open">
            Change
          </button>
        </span>
      </div>
      {mdns ? (
        <div className="row">
          <span className="k">
            Also answer as rd6024.local
            <small className="muted block">
              It is always reachable as {mdns.hostname ?? 'rd6024-xxxxxx'}.local. Turn this off when two controllers share a network.
            </small>
          </span>
          <span className="v">
            <Toggle label="Also answer as rd6024.local" on={shared} onChange={setMdns} />
          </span>
        </div>
      ) : null}
    </Card>
  );
}

function AddDialog({ close, preset, saved }: { close: Close; preset?: ScanResult; saved: () => void }) {
  const [ssid, setSsid] = useState(preset?.ssid ?? '');
  const [ent, setEnt] = useState(preset?.enterprise ?? false);
  const [password, setPassword] = useState('');
  const [method, setMethod] = useState<'peap' | 'ttls'>('peap');
  const [identity, setIdentity] = useState('');
  const [username, setUsername] = useState('');
  const [err, setErr] = useState('');
  const open = preset ? !preset.secure && !preset.enterprise : false;
  const ok = ssid.trim() !== '' && (ent ? username.trim() !== '' && password !== '' : open || password === '' || password.length >= 8);
  const submit = () => {
    const body: NetworkAdd = ent ? { ssid: ssid.trim(), eap: { method, identity: identity.trim() || username.trim(), username: username.trim(), password } } : { ssid: ssid.trim(), ...(password ? { password } : {}) };
    adminAction(
      () =>
        api.wifiAdd(body).then(
          () => {
            toast(`${body.ssid} saved. The controller tries it now.`, 'ok');
            close();
            saved();
          },
          (e: unknown) => {
            if (e instanceof ApiError && e.needsAdmin) throw e;
            setErr(errorMessage(e));
          },
        ),
      'Changing the Wi-Fi needs the admin PIN.',
    );
  };
  return (
    <Modal
      title="Add a network"
      close={close}
      form
      help="settings-wifi"
      testId="wifi-add-dialog"
      footer={
        <>
          <button className="btn" onClick={close}>
            Cancel
          </button>
          <button className="btn pri" disabled={!ok} onClick={submit}>
            Save and connect
          </button>
        </>
      }
    >
      <label className="field">
        <span className="label">Network name (SSID)</span>
        <input value={ssid} onChange={(e) => setSsid(e.target.value)} maxLength={32} autoFocus={!preset} />
      </label>
      <div className="seg wide" role="group" aria-label="Kind of network">
        <button className={!ent ? 'on' : ''} onClick={() => setEnt(false)}>
          Personal (password)
        </button>
        <button className={ent ? 'on' : ''} onClick={() => setEnt(true)}>
          Enterprise (user name)
        </button>
      </div>
      {ent ? (
        <>
          <div className="formgrid">
            <label className="field">
              <span className="label">Method</span>
              <select value={method} onChange={(e) => setMethod(e.target.value as 'peap' | 'ttls')}>
                <option value="peap">PEAP</option>
                <option value="ttls">TTLS</option>
              </select>
            </label>
            <label className="field">
              <span className="label">User name</span>
              <input value={username} onChange={(e) => setUsername(e.target.value)} autoComplete="username" />
            </label>
          </div>
          <label className="field">
            <span className="label">Outer identity (optional; the user name if empty)</span>
            <input value={identity} onChange={(e) => setIdentity(e.target.value)} placeholder="e.g. anonymous@example.org" />
          </label>
        </>
      ) : null}
      {open && !ent ? (
        <p className="muted">This network is open: it needs no password.</p>
      ) : (
        <label className="field">
          <span className="label">Password</span>
          <input type="password" value={password} onChange={(e) => setPassword(e.target.value)} autoComplete="current-password" />
          {!ent && password !== '' && password.length < 8 ? <small className="err-text">A Wi-Fi password has at least 8 characters.</small> : null}
        </label>
      )}
      {err ? <p className="err-text">{err}</p> : null}
    </Modal>
  );
}
