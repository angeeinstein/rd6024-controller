/* Settings › Device and firmware: version, firmware update (upload a file or install the latest
   release), health, restart, configuration backup and restore, and the simulated supply. */
import { useRef, useState, type DragEvent } from 'react';
import { api, ApiError, errorMessage, uploadFirmware } from '../../api/client';
import type { OtaCheck } from '../../api/types';
import { download } from '../../chart/ChartPanel';
import { fmtBytes, fmtDuration, fmtLocal } from '../../lib/format';
import { useLoad } from '../../lib/hooks';
import { MODEL_NAMES } from '../../lib/models';
import { useApp } from '../../store/app';
import { Card, LoadState, Row } from '../../ui/Card';
import { adminAction, confirmDialog } from '../../ui/dialogs';
import { toast } from '../../ui/overlay-store';
import { waitForReboot } from '../../ui/reboot';
import { openApPassword, openChangePin, SecurityNotice, useSecurity } from '../../ui/security';
import { navigate } from '../../store/route';

export default function DevicePage() {
  return (
    <>
      <SecurityNotice where="device" />
      <FirmwareCard />
      <UpdateCard />
      <SecurityCard />
      <SimCard />
      <BackupCard />
      <HealthCard />
    </>
  );
}

function FirmwareCard() {
  const { data, error, loading, reload } = useLoad(() => api.info());
  const status = useApp((s) => s.status);
  return (
    <Card title="Device and firmware" help="settings-device" testId="fw-info">
      <LoadState loading={loading && !data} error={error} reload={reload} />
      {data ? (
        <>
          <Row k="Firmware">
            <b data-testid="fw-version">{data.version}</b> <span className="muted">({data.build})</span>
          </Row>
          <Row k="Running from" title="The controller has two firmware slots; an update goes to the other one">
            {data.partition}
          </Row>
          <Row k="Web page version">{data.ui_hash}</Row>
          <Row k="Chip">
            {data.chip} · {data.flash_mb} MB flash · {data.psram_mb} MB PSRAM
          </Row>
          <Row k="ESP-IDF">{data.idf}</Row>
          <Row k="Device ID">{data.device_id}</Row>
          <Row k="Name on the network">{data.hostname}.local</Row>
          <Row k="Running for">{fmtDuration(status?.uptime_s)}</Row>
        </>
      ) : null}
    </Card>
  );
}

function SecurityCard() {
  const sec = useSecurity();
  return (
    <Card title="Security" testId="security">
      <div className="row">
        <span className="k">
          Admin PIN
          <small className="muted block">protects limits, Wi-Fi, firmware and restore</small>
        </span>
        <span className="v">
          {sec?.default_pin ? <span className="mini warn">factory 1234</span> : sec ? <span className="mini ok">changed</span> : null}{' '}
          <button className="btn sm" onClick={openChangePin} data-testid="change-pin">
            Change PIN
          </button>
        </span>
      </div>
      <div className="row">
        <span className="k">
          Access point password
          <small className="muted block">the controller’s own Wi-Fi network</small>
        </span>
        <span className="v">
          {sec?.default_ap_password ? <span className="mini warn">factory</span> : sec ? <span className="mini ok">changed</span> : null}{' '}
          <button className="btn sm" onClick={() => (sec?.default_ap_password ? openApPassword() : navigate({ tab: 'settings', page: 'wifi' }))}>
            {sec?.default_ap_password ? 'Change' : 'Wi-Fi settings'}
          </button>
        </span>
      </div>
    </Card>
  );
}

function busyOwner(): string | null {
  const o = useApp.getState().supply?.owner;
  return o === 'charger' || o === 'sequence' ? `A ${o === 'charger' ? 'charge' : 'sequence'} is running. Stop it before updating: the controller restarts.` : null;
}

function UpdateCard() {
  const [file, setFile] = useState<File | null>(null);
  const [progress, setProgress] = useState<number | null>(null);
  const [hot, setHot] = useState(false);
  const [check, setCheck] = useState<OtaCheck | null>(null);
  const [checking, setChecking] = useState(false);
  const [install, setInstall] = useState<{ state: string; progress: number | null; source?: string | null; partition?: string | null } | null>(null);
  const input = useRef<HTMLInputElement>(null);
  const outOn = useApp((s) => (s.supply?.out.on ?? s.status?.out.on) === true);

  const pick = (f: File | undefined | null) => {
    if (!f) return;
    if (!/\.bin$/i.test(f.name)) {
      toast('Choose the firmware file: it ends in .bin (for example rd6024-v0.2.0.bin).', 'warn');
      return;
    }
    setFile(f);
  };

  const upload = () => {
    if (!file) return;
    const why = busyOwner();
    if (why) {
      toast(why, 'warn');
      return;
    }
    confirmDialog(
      'Install this firmware?',
      <>
        <p>
          <b>{file.name}</b> ({fmtBytes(file.size)}) is sent to the controller, which then restarts. The output of the supply stays as it is; the supply keeps its setpoints while the controller restarts.
        </p>
        <p>Sending the file takes up to about two minutes; keep this page open. Switch the output off first: while the file is sent, STOP over the network cannot reach the controller.</p>
      </>,
      'Install',
      () =>
        adminAction(async () => {
          setProgress(0);
          try {
            await uploadFirmware(file, setProgress);
            setProgress(1);
            waitForReboot('The new firmware is installed. The controller restarts.');
          } catch (e) {
            setProgress(null);
            throw e;
          }
        }, 'A firmware update needs the admin PIN.'),
    );
  };

  // the check runs on the controller in the background: start it, then ask every second
  const doCheck = async () => {
    setChecking(true);
    setCheck(null);
    try {
      await api.otaCheckStart();
      for (let k = 0; k < 60; k++) {
        await new Promise((r) => setTimeout(r, 1000));
        const c = await api.otaCheck();
        if (c.state === 'checking') continue;
        if (c.state === 'error') {
          toast(c.error ?? 'The check for updates failed. Try again later.', 'err');
          return;
        }
        setCheck(c);
        return;
      }
      toast('The check for updates took longer than a minute. Try again later.', 'err');
    } catch (e) {
      toast(errorMessage(e), 'err');
    } finally {
      setChecking(false);
    }
  };

  const doInstall = () => {
    const why = busyOwner();
    if (why) {
      toast(why, 'warn');
      return;
    }
    adminAction(async () => {
      await api.otaInstall();
      setInstall({ state: 'downloading', progress: 0 });
      for (;;) {
        await new Promise((r) => setTimeout(r, 1000));
        let s;
        try {
          s = await api.otaStatus();
        } catch (e) {
          // the controller restarts right after "done": no answer then is expected
          if (e instanceof ApiError && e.status === 0) {
            waitForReboot('The update is installed. The controller restarts.');
            return;
          }
          throw e;
        }
        setInstall({ state: s.state, progress: s.progress, source: s.source, partition: s.partition });
        if (s.state === 'done') {
          waitForReboot('The update is installed. The controller restarts.');
          return;
        }
        if (s.state === 'error') {
          setInstall(null);
          toast(s.error ?? 'The update failed. The controller keeps running the old firmware.', 'err');
          return;
        }
      }
    }, 'A firmware update needs the admin PIN.');
  };

  const onDrop = (e: DragEvent) => {
    e.preventDefault();
    setHot(false);
    pick(e.dataTransfer.files?.[0]);
  };

  return (
    <Card title="Firmware update" testId="ota">
      <p>An update replaces the firmware and this web page together. Settings are kept. If the new firmware does not start, the controller goes back to the old one by itself.</p>
      {outOn ? (
        <p className="note warn" data-testid="ota-output-on">
          The output is on. Switch it off before updating: while the file is sent (up to about two minutes), STOP over the network does not work.
        </p>
      ) : null}
      <div
        className={`dropzone${hot ? ' hot' : ''}`}
        onDragOver={(e) => {
          e.preventDefault();
          setHot(true);
        }}
        onDragLeave={() => setHot(false)}
        onDrop={onDrop}
        data-testid="ota-drop"
      >
        <input ref={input} type="file" accept=".bin,application/octet-stream" hidden onChange={(e) => pick(e.target.files?.[0])} data-testid="ota-file" />
        {file ? (
          <span>
            <b>{file.name}</b> · {fmtBytes(file.size)}
          </span>
        ) : (
          <span className="muted">Drop the .bin file here, or</span>
        )}
        <button className="btn sm" onClick={() => input.current?.click()}>
          {file ? 'Choose another' : 'Choose file'}
        </button>
      </div>
      {progress !== null ? (
        <div className="progress" role="progressbar" aria-valuenow={Math.round(progress * 100)} aria-valuemin={0} aria-valuemax={100} data-testid="ota-progress">
          <i style={{ width: `${Math.round(progress * 100)}%` }} />
          <span>{progress < 1 ? `Uploading… ${Math.round(progress * 100)} %` : 'Uploaded. Checking and restarting…'}</span>
        </div>
      ) : null}
      <div className="btnrow">
        <button className="btn pri" disabled={!file || progress !== null} onClick={upload} data-testid="ota-upload">
          Install file
        </button>
        <span className="sp" />
        <button className="btn" disabled={checking || install !== null} onClick={() => void doCheck()} data-testid="ota-check">
          {checking ? 'Checking…' : 'Check for updates'}
        </button>
      </div>
      {check ? (
        <div className="note" data-testid="ota-check-result">
          {check.newer && check.latest && check.installable !== false ? (
            <>
              Version <b>{check.latest}</b> is available (this one is {check.current}
              {check.size ? `; ${fmtBytes(check.size)} to download` : ''}).{' '}
              {check.url ? (
                <a href={check.url} target="_blank" rel="noreferrer">
                  What is new
                </a>
              ) : null}{' '}
              <button className="btn sm pri" disabled={install !== null} onClick={doInstall}>
                Install {check.latest}
              </button>
            </>
          ) : check.newer && check.latest ? (
            <>
              Version <b>{check.latest}</b> exists, but it has no firmware file this controller can install by itself.{' '}
              {check.url ? (
                <a href={check.url} target="_blank" rel="noreferrer">
                  Open the release page
                </a>
              ) : null}{' '}
              to download it, then install the file above.
            </>
          ) : check.latest ? (
            <>This is the newest version ({check.current}).</>
          ) : (
            <>No release found.</>
          )}
        </div>
      ) : null}
      {install ? (
        <div className="progress" role="progressbar" aria-valuenow={Math.round((install.progress ?? 0) * 100)}>
          <i style={{ width: `${Math.round((install.progress ?? 0) * 100)}%` }} />
          <span>
            {install.state === 'downloading' ? `Downloading${install.source === 'github' ? ' from GitHub' : ''}` : install.state === 'writing' ? 'Writing' : 'Installing'}
            {install.partition ? ` to ${install.partition}` : ''}… {install.progress === null ? '' : `${Math.round(install.progress * 100)} %`}
          </span>
        </div>
      ) : null}
    </Card>
  );
}

function SimCard() {
  const sim = useApp((s) => s.status?.psu.sim ?? s.supply?.psu.sim ?? false);
  const model = useApp((s) => s.status?.psu.model ?? null);
  const [m, setM] = useState('RD6024');
  const [load, setLoad] = useState('10');
  const apply = (enabled: boolean) => {
    const ohms = Number(load);
    if (enabled && !(ohms > 0)) {
      toast('Enter a load above 0 Ω.', 'warn');
      return;
    }
    const go = () =>
      adminAction(
        () => api.sim(enabled ? { enabled, model: m, load_ohms: ohms } : { enabled }).then(() => toast(enabled ? `Simulated ${m} with ${ohms} Ω load.` : 'Back to the real supply.', 'ok')),
        'Switching the supply needs the admin PIN.',
      );
    if (enabled && !sim) confirmDialog('Use the simulated supply?', <p>The controller stops talking to the real supply and simulates one instead. The real supply keeps its last setpoints and output state.</p>, 'Simulate', go);
    else go();
  };
  return (
    <Card title="Simulated supply" sub={sim ? `on (${model ?? '?'})` : 'off'} testId="sim">
      <p>For trying things out without a supply: the controller simulates one, with a resistor as the load.</p>
      <div className="formgrid">
        <label className="field">
          <span className="label">Model</span>
          <select value={m} onChange={(e) => setM(e.target.value)}>
            {MODEL_NAMES.map((n) => (
              <option key={n}>{n}</option>
            ))}
          </select>
        </label>
        <label className="field">
          <span className="label">Load (Ω)</span>
          <input type="number" inputMode="decimal" min={0.1} step={0.1} value={load} onChange={(e) => setLoad(e.target.value)} />
        </label>
      </div>
      <div className="btnrow">
        <button className="btn pri" onClick={() => apply(true)}>
          {sim ? 'Apply' : 'Simulate'}
        </button>
        {sim ? (
          <button className="btn" onClick={() => apply(false)}>
            Use the real supply
          </button>
        ) : null}
      </div>
    </Card>
  );
}

function BackupCard() {
  const input = useRef<HTMLInputElement>(null);
  const backup = () =>
    api.config().then(
      (c) => download(new Blob([JSON.stringify(c, null, 2)], { type: 'application/json' }), `rd6024-config_${fmtLocal(Date.now(), false).replace(/[-: ]/g, '')}.json`),
      (e: unknown) => toast(errorMessage(e), 'err'),
    );
  const restore = (f: File | undefined) => {
    if (!f) return;
    f.text().then((t) => {
      let cfg: unknown;
      try {
        cfg = JSON.parse(t);
      } catch {
        toast('This file is not a configuration backup (it is not JSON).', 'err');
        return;
      }
      confirmDialog(
        'Restore this configuration?',
        <p>
          The settings in <b>{f.name}</b> replace the current ones: limits, presets’ names, Wi-Fi networks (without passwords) and the rest. The output is not changed.
        </p>,
        'Restore',
        () => adminAction(() => api.configRestore(cfg).then(() => toast('Configuration restored.', 'ok')), 'Restoring the configuration needs the admin PIN.'),
        true,
      );
    });
    if (input.current) input.current.value = '';
  };
  const reboot = () =>
    confirmDialog(
      'Restart the controller?',
      <p>The controller restarts; the page reconnects by itself after about 10 s. The supply keeps its output and setpoints meanwhile.</p>,
      'Restart',
      () => {
        const why = busyOwner();
        if (why) return toast(why, 'warn');
        adminAction(() => api.reboot().then(() => waitForReboot('The controller restarts.')), 'Restarting needs the admin PIN.');
      },
    );
  return (
    <Card title="Configuration and restart">
      <p>A backup holds every setting of the controller, without passwords. Keep one before an update.</p>
      <input ref={input} type="file" accept=".json,application/json" hidden onChange={(e) => restore(e.target.files?.[0])} />
      <div className="btnrow">
        <button className="btn" onClick={() => void backup()}>
          Download backup
        </button>
        <button className="btn" onClick={() => input.current?.click()}>
          Restore from a file…
        </button>
        <span className="sp" />
        <button className="btn danger" onClick={reboot} data-testid="reboot">
          Restart
        </button>
      </div>
    </Card>
  );
}

function HealthCard() {
  const { data, error, loading, reload } = useLoad(() => api.health());
  const [tasks, setTasks] = useState(false);
  return (
    <Card title="Health" sub="for finding problems" actions={<button className="btn sm" onClick={reload}>Refresh</button>}>
      <LoadState loading={loading && !data} error={error} reload={reload} />
      {data ? (
        <>
          <Row k="Last start because of">{data.reset_reason}</Row>
          <Row k="Starts so far">{data.boot_count}</Row>
          <Row k="Last crash">{data.last_crash ? `${data.last_crash.task} at ${data.last_crash.pc}` : 'none'}</Row>
          {data.last_crash ? <pre className="logbox">{data.last_crash.backtrace}</pre> : null}
          {Object.entries(data.heap).map(([k, v]) => (
            <Row key={k} k={`Free memory: ${k.replace(/_/g, ' ')}`}>
              {fmtBytes(v)}
            </Row>
          ))}
          {Object.keys(data.boot_stages_ms).length ? (
            <Row k="Start-up">
              {Object.entries(data.boot_stages_ms)
                .map(([k, v]) => `${k} ${v} ms`)
                .join(' · ')}
            </Row>
          ) : null}
          <button className="btn sm" onClick={() => setTasks(!tasks)}>
            {tasks ? 'Hide tasks' : `Show tasks (${data.tasks.length})`}
          </button>
          {tasks ? (
            <div className="tablewrap">
              <table className="tbl">
                <thead>
                  <tr>
                    <th>Task</th>
                    <th className="r">Stack free</th>
                    <th className="r">Core</th>
                    <th className="r">Priority</th>
                  </tr>
                </thead>
                <tbody>
                  {data.tasks.map((t) => (
                    <tr key={t.name}>
                      <td>{t.name}</td>
                      <td className="r num">{t.stack_free ?? '—'}</td>
                      <td className="r num">{t.core ?? '—'}</td>
                      <td className="r num">{t.prio ?? '—'}</td>
                    </tr>
                  ))}
                </tbody>
              </table>
            </div>
          ) : null}
        </>
      ) : null}
    </Card>
  );
}
