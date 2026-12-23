/* Settings › Benchlink: the connection to a Benchlink hub, through which AI agents such as Claude and
   Benchlink's dashboard read and control the supply (docs/spec/benchlink.md). The connection's state
   and sentence come from the controller. Reading needs nothing; every change needs the admin PIN.
   The device key is never shown: the controller only says whether one is set. */
import { useEffect, useState, type ReactNode } from 'react';
import { api, ApiError, errorMessage } from '../../api/client';
import type { Benchlink, BenchlinkConfig, BenchlinkPair } from '../../api/types';
import { BL_CLASS, BL_LABEL, DEVICE_MAX, deviceProblem, HUB_MAX, KEY_MAX, keyProblem, normalizeHub, OFF_AFTER_CHOICES, offAfterText, pairInput, parseKeyLines } from '../../lib/benchlink';
import { fmtDuration } from '../../lib/format';
import { useLoad } from '../../lib/hooks';
import { onDeviceEvent, useApp } from '../../store/app';
import { Card, LoadState, Toggle } from '../../ui/Card';
import { confirmDialog, lockAdmin, unlockAdmin } from '../../ui/dialogs';
import { usePinRequired } from '../../ui/security';
import './mqtt.css';

const WHY = 'Changing the Benchlink settings needs the admin PIN.';

/** Runs a change with admin rights: the PIN first when the page is locked, and again when the
    controller answers 401. Every other refusal goes to fail. */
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

type Where = 'enabled' | 'pair' | 'connection' | 'away';

export default function BenchlinkPage() {
  const { data, error, loading, reload, setData } = useLoad(() => api.benchlink().then((r) => r.benchlink));
  const admin = useApp((s) => s.status?.admin ?? false);
  const pinOn = usePinRequired();
  const [busy, setBusy] = useState<Where | null>(null);
  const [errs, setErrs] = useState<Partial<Record<Where, string>>>({});
  /** bumped after a save: the form starts again from what the controller has */
  const [formKey, setFormKey] = useState(0);

  // the connection changes on its own: follow its events, and look again every 3 s while it is
  // on its way
  useEffect(() => onDeviceEvent((e) => e.name.startsWith('benchlink_') && reload()), [reload]);
  const pending = data?.enabled && data.status.state !== 'connected';
  useEffect(() => {
    if (!pending) return;
    const id = setInterval(reload, 3000);
    return () => clearInterval(id);
  }, [pending, reload]);
  // pairing takes some seconds: its end is looked for every second
  const pairing = data?.pair?.state === 'running';
  useEffect(() => {
    if (!pairing) return;
    setErrs((e) => ({ ...e, pair: undefined })); // of an earlier try
    const id = setInterval(reload, 1000);
    return () => clearInterval(id);
  }, [pairing, reload]);

  const apply = (where: Where, body: BenchlinkConfig) => change(where, () => api.benchlinkWrite(body));

  const change = (where: Where, send: () => Promise<{ benchlink: Benchlink }>) => {
    setErrs((e) => ({ ...e, [where]: undefined }));
    withAdmin(
      () => {
        setBusy(where);
        const before = JSON.stringify(data?.pair);
        return send().then(
          (r) => {
            setBusy(null);
            setErrs({}); // also of another card: "enter the address first" is done now
            if (r?.benchlink) setData(r.benchlink);
            else reload();
            // only a saved connection empties its form: another card's save keeps what is typed there
            if (where === 'connection') setFormKey((k) => k + 1);
          },
          (e: unknown) => {
            setBusy(null);
            if (where === 'pair') {
              // it may have started, or even ended, although no answer came: then its result counts
              api.benchlink().then(
                (r) => {
                  setData(r.benchlink);
                  if (JSON.stringify(r.benchlink.pair) !== before) setErrs((x) => ({ ...x, pair: undefined }));
                },
                () => undefined,
              );
            }
            throw e;
          },
        );
      },
      (msg) => setErrs((e) => ({ ...e, [where]: msg })),
    );
  };

  const pair = (body: BenchlinkPair) => {
    const start = () => change('pair', () => api.benchlinkPair(body));
    if (!data?.key_set) return start();
    confirmDialog(
      'Replace the connection?',
      <p>
        The controller belongs to Benchlink already, as <b>{data.device_id}</b>. When the new pairing works, it takes its place, and Benchlink then has a new device. Delete the old one there. Pairing itself does not change the output{data.off_after_s ? `, but without a connection it still goes off after ${offAfterText(data.off_after_s)}` : ''}.
      </p>,
      'Pair again',
      start,
    );
  };

  const forget = () =>
    confirmDialog(
      'Forget this connection?',
      <p>
        The controller disconnects and deletes the address, the device ID and the key. To connect again you need a new link or code from the Benchlink dashboard. The supply and its output are not changed.
      </p>,
      'Forget',
      () => apply('connection', { enabled: false, hub: '', device_id: '', key: '' }),
      true,
    );

  return (
    <>
      <Card
        title="Benchlink"
        help="settings-benchlink"
        testId="benchlink"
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
        <p>
          Benchlink connects this supply to an AI agent such as Claude and to Benchlink’s own dashboard, also from outside your network. They can then read the values, set the output, charge batteries and run programs, always within your limits.
        </p>
        <LoadState loading={loading && !data} error={error} reload={reload} />
        {data ? (
          <>
            <div className="mq-on">
              <Toggle label="Benchlink on" on={data.enabled} disabled={busy !== null} onChange={(v) => apply('enabled', { enabled: v })} />
              <b>Benchlink {data.enabled ? 'on' : 'off'}</b>
              <span className={`pill ${BL_CLASS[data.status.state]}`} data-testid="benchlink-state">
                {BL_LABEL[data.status.state]}
              </span>
            </div>
            <p className="small" data-testid="benchlink-status">
              {data.status.text}
              <SinceText status={data.status} />
            </p>
            {errs.enabled ? (
              <p className="err-text" role="alert" data-testid="benchlink-enabled-error">
                {errs.enabled}
              </p>
            ) : null}
            {admin ? null : <p className="note">Changing anything here needs the admin PIN: tap “Unlock to change”, or just change it, and the PIN is asked for.</p>}
          </>
        ) : null}
      </Card>
      {data ? (
        <>
          <PairCard data={data} busy={busy !== null || pairing} pairing={pairing || busy === 'pair'} err={errs.pair} pair={pair} forget={forget}>
            <KeyForm key={`${formKey} ${data.hub} ${data.device_id}`} data={data} busy={busy !== null || pairing} err={errs.connection} save={(b) => apply('connection', b)} />
          </PairCard>
          <AwayCard data={data} busy={busy !== null} err={errs.away} save={(s) => apply('away', { off_after_s: s })} />
          <RightsCard />
        </>
      ) : null}
    </>
  );
}

function SinceText({ status }: { status: Benchlink['status'] }) {
  const tMs = useApp((s) => s.status?.t_ms ?? null);
  if (status.state !== 'connected' || status.since_ms === null || tMs === null) return null;
  const again = status.connects > 1 ? ` ${status.connects} connections since the controller started.` : '';
  return (
    <span className="muted">
      {' '}
      Connected for {fmtDuration(Math.max(0, (tMs - status.since_ms) / 1000))}.{again}
    </span>
  );
}

function PairCard({ data, busy, pairing, err, pair, forget, children }: { data: Benchlink; busy: boolean; pairing: boolean; err?: string; pair: (b: BenchlinkPair) => void; forget: () => void; children: ReactNode }) {
  const [text, setText] = useState('');
  const [hub, setHub] = useState(data.hub);
  const [problem, setProblem] = useState<string | null>(null);
  const input = pairInput(text);
  const known = data.hub !== '' || data.device_id !== '' || data.key_set;
  const state = data.pair?.state ?? 'none';
  const failed = state === 'failed' ? data.pair?.text : undefined;
  const plain = (input.kind === 'link' && /^http:|hub=ws(:|%3a)/i.test(input.link)) || (input.kind === 'code' && /^(ws|http):/.test(hub));

  // used up or done: the field is empty again; after "not reachable" the same link can be sent once more
  const again = data.pair?.again;
  useEffect(() => {
    if (state === 'done' || (state === 'failed' && !again)) setText('');
  }, [state, again]);

  useEffect(() => setHub(data.hub), [data.hub]);

  const submit = () => {
    setProblem(null);
    if (input.kind === 'link') return pair({ link: input.link });
    if (input.kind !== 'code') {
      setProblem('This is not a pairing link or a code of 8 digits. Copy it again from the Benchlink dashboard.');
      return;
    }
    if (!hub) {
      setProblem('A code also needs the address of Benchlink, such as benchlink.example.com.');
      return;
    }
    const h = normalizeHub(hub);
    if ('error' in h) return setProblem(h.error);
    pair({ code: input.code, hub });
  };

  return (
    <Card title={known ? 'Pair again' : 'Pair with Benchlink'} testId="benchlink-connection">
      <ol className="small bl-steps">
        <li>
          In the Benchlink dashboard, open <b>Devices</b> and tap <b>+ Add device</b>. It shows a link and a code of 8 digits.
        </li>
        <li>Paste the link here, or type the code. Both work once, for 10 minutes.</li>
      </ol>
      <label className="field">
        <span className="label">Pairing link or code</span>
        <input
          value={text}
          placeholder="https://…/device/connect/pair#…  or  1234 5678"
          onChange={(e) => {
            setText(e.target.value);
            setProblem(null);
          }}
          disabled={pairing}
          spellCheck={false}
          autoCapitalize="off"
          autoComplete="off"
          maxLength={400}
          data-testid="benchlink-pair-input"
        />
      </label>
      {input.kind === 'code' || input.kind === 'partial' ? (
        <label className="field">
          <span className="label">Benchlink address</span>
          <input
            value={hub}
            placeholder="benchlink.example.com"
            onChange={(e) => {
              setHub(e.target.value.trim());
              setProblem(null);
            }}
            disabled={pairing}
            spellCheck={false}
            autoCapitalize="off"
            maxLength={HUB_MAX}
            data-testid="benchlink-pair-hub"
          />
        </label>
      ) : null}
      {plain ? (
        <p className="note" data-testid="benchlink-pair-plain">
          This address is not encrypted: the key that Benchlink sends can be read on the network. Use it only for a test on your own network.
        </p>
      ) : null}
      {pairing ? (
        <p className="small" role="status" data-testid="benchlink-pairing">
          Pairing… This takes up to 15 seconds.
        </p>
      ) : (problem ?? err ?? failed) ? (
        <p className="err-text" role="alert" data-testid="benchlink-pair-error">
          {problem ?? err ?? failed}
        </p>
      ) : state === 'done' ? (
        <p className="small" role="status" data-testid="benchlink-paired">
          {data.pair?.text}
        </p>
      ) : null}
      {!data.key_set && data.off_after_s ? (
        <p className="note" data-testid="benchlink-pair-away">
          Pairing switches Benchlink on, and with it your rule below: without a connection, the output goes off after {offAfterText(data.off_after_s)}.
        </p>
      ) : null}
      <div className="btnrow">
        <button className="btn pri" disabled={busy || input.kind === 'empty'} onClick={submit} data-testid="benchlink-pair">
          Pair
        </button>
        {known ? (
          <button className="btn" disabled={busy} onClick={forget} data-testid="benchlink-forget">
            Forget
          </button>
        ) : null}
      </div>
      <details className="bl-hand" data-testid="benchlink-by-hand">
        <summary>Enter a key by hand</summary>
        {children}
      </details>
    </Card>
  );
}

/** The way without pairing: the lines the dashboard shows under "With a device key". */
function KeyForm({ data, busy, err, save }: { data: Benchlink; busy: boolean; err?: string; save: (b: BenchlinkConfig) => void }) {
  const [hub, setHub] = useState(data.hub);
  const [device, setDevice] = useState(data.device_id);
  const [key, setKey] = useState('');
  const [lines, setLines] = useState('');
  const [linesNote, setLinesNote] = useState<{ ok: boolean; text: string } | null>(null);
  const [problem, setProblem] = useState<string | null>(null);
  const parsed = hub ? normalizeHub(hub) : null;
  const plain = parsed !== null && 'hub' in parsed && parsed.plain;
  const sameDevice = parsed !== null && 'hub' in parsed && parsed.hub === data.hub && device === data.device_id;
  const dirty = !sameDevice || key !== '';

  const takeLines = (text: string) => {
    const r = parseKeyLines(text);
    if (!r) {
      setLines(text);
      setLinesNote(text.trim() ? { ok: false, text: 'These are not the three lines from the dashboard (HUB_URL, DEVICE_ID and DEVICE_KEY). Copy them with “Copy the lines”, or fill in the fields below.' } : null);
      return;
    }
    setHub(r.hub);
    setDevice(r.device_id);
    setKey(r.key);
    setLines(''); // the key does not stay readable on the page
    setProblem(null);
    setLinesNote({ ok: true, text: 'The address, the device ID and the key are filled in below. Tap Save and connect.' });
  };

  const submit = () => {
    const h = normalizeHub(hub);
    const p =
      ('error' in h ? h.error : null) ??
      deviceProblem(device) ??
      (key ? keyProblem(key) : data.key_set && sameDevice ? null : data.key_set ? 'Enter the device key again: the saved one belongs to the previous address or device ID.' : 'Enter the device key first. The Benchlink dashboard shows it once, when the device is added.');
    setProblem(p);
    if (p) return;
    const body: BenchlinkConfig = { enabled: true, hub, device_id: device };
    if (key) body.key = key;
    save(body);
  };

  return (
    <>
      <p className="small">
        In the Benchlink dashboard, choose <b>With a device key</b> under <b>+ Add device</b> and tap <b>Copy the lines</b>. It shows the key only once.
      </p>
      <label className="field">
        <span className="label">Paste the lines from the dashboard</span>
        <textarea
          rows={3}
          value={lines}
          className="mono"
          placeholder={'… HUB_URL = "wss://…";\n… DEVICE_ID = "…";\n… DEVICE_KEY = "…";'}
          onChange={(e) => takeLines(e.target.value)}
          spellCheck={false}
          autoCapitalize="off"
          data-testid="benchlink-lines"
        />
        {linesNote ? (
          <small className={linesNote.ok ? 'muted' : 'err-text'} data-testid="benchlink-lines-note">
            {linesNote.text}
          </small>
        ) : null}
      </label>
      <label className="field">
        <span className="label">Benchlink address</span>
        <input
          value={hub}
          placeholder="wss://benchlink.example.com"
          onChange={(e) => {
            setHub(e.target.value.trim());
            setProblem(null);
          }}
          spellCheck={false}
          autoCapitalize="off"
          maxLength={HUB_MAX}
          data-testid="benchlink-hub"
        />
      </label>
      <div className="formgrid">
        <label className="field">
          <span className="label">Device ID</span>
          <input
            value={device}
            placeholder="psu-rd6024"
            onChange={(e) => {
              setDevice(e.target.value.trim());
              setProblem(null);
            }}
            spellCheck={false}
            autoCapitalize="off"
            autoComplete="off"
            maxLength={DEVICE_MAX}
            data-testid="benchlink-device"
          />
        </label>
        <label className="field">
          <span className="label">Device key {data.key_set ? '(set)' : ''}</span>
          <input
            type="password"
            value={key}
            placeholder={data.key_set ? 'Leave empty to keep it' : ''}
            onChange={(e) => {
              setKey(e.target.value.trim());
              setProblem(null);
            }}
            autoComplete="new-password"
            maxLength={KEY_MAX}
            data-testid="benchlink-key"
          />
        </label>
      </div>
      {plain ? (
        <p className="note" data-testid="benchlink-plain">
          This address is not encrypted: the device key can be read on the network. Use it only for a test on your own network, and wss:// otherwise.
        </p>
      ) : null}
      {(problem ?? err) ? (
        <p className="err-text" role="alert" data-testid="benchlink-connection-error">
          {problem ?? err}
        </p>
      ) : null}
      <div className="btnrow">
        <button className="btn" disabled={busy || !dirty} onClick={submit} data-testid="benchlink-save">
          Save and connect
        </button>
      </div>
    </>
  );
}

function AwayCard({ data, busy, err, save }: { data: Benchlink; busy: boolean; err?: string; save: (s: number | null) => void }) {
  const s = data.off_after_s;
  const choices = s !== null && !OFF_AFTER_CHOICES.includes(s) ? [...OFF_AFTER_CHOICES, s].sort((a, b) => a - b) : OFF_AFTER_CHOICES;
  return (
    <Card title="When the connection is lost" testId="benchlink-away">
      <label className="field">
        <span className="label">The output</span>
        <select value={s ?? ''} disabled={busy} onChange={(e) => save(e.target.value === '' ? null : Number(e.target.value))} data-testid="benchlink-off-after">
          <option value="">goes on</option>
          {choices.map((c) => (
            <option key={c} value={c}>
              is switched off after {offAfterText(c)}
            </option>
          ))}
        </select>
      </label>
      <p className="small">
        {s === null
          ? 'A charge or a program supervises itself in the controller, so it goes on as planned without Benchlink. What was set by hand stays as it is.'
          : `When Benchlink has been away for ${offAfterText(s)}, the output is switched off once, whoever switched it on. That also ends a charge or a program. You can switch it on again here at any time.`}
      </p>
      {err ? (
        <p className="err-text" role="alert" data-testid="benchlink-away-error">
          {err}
        </p>
      ) : null}
    </Card>
  );
}

function RightsCard() {
  return (
    <Card title="What Benchlink can do" testId="benchlink-rights">
      <ul className="small bl-rights">
        <li>
          <b>Freely:</b> read everything, set the output and its protection, use presets, run stored programs and constant power, record, and stop anything.
        </li>
        <li>
          <b>Only when you ask for exactly this:</b> start a charge, change the limits, a battery or the supply’s settings, delete a recording, release a STOP and reset a tripped protection. A release never switches the output on.
        </li>
        <li>
          <b>Only you, in the dashboard:</b> look for an update and install it.
        </li>
        <li>
          <b>Never:</b> Wi-Fi, MQTT, notifications, interfaces, the PIN and the calibration. These stay on this page.
        </li>
      </ul>
      <p className="small">In the Benchlink dashboard you can take rights away from AI agents, or make the supply read-only.</p>
    </Card>
  );
}
