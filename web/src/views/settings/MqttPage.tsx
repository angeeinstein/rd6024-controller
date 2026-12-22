/* Settings › MQTT: the broker, the topics, Home Assistant discovery and commands from MQTT
   (docs/spec/mqtt-notify.md). The connection's state and sentence come from the controller.
   Reading needs nothing; every change needs the admin PIN. The password and the CA certificate
   are never shown: the controller only says whether they are set. */
import { useEffect, useState } from 'react';
import { api, ApiError, errorMessage } from '../../api/client';
import type { Mqtt, MqttConfig } from '../../api/types';
import { copyText } from '../../lib/clipboard';
import { fmtDuration } from '../../lib/format';
import { useLoad } from '../../lib/hooks';
import { Icon } from '../../lib/icons';
import { brokerProblem, caProblem, CONN_CLASS, CONN_LABEL, DEFAULT_PREFIX, parseBroker, passwordProblem, rootProblem, topicLines, userProblem } from '../../lib/mqtt';
import { onDeviceEvent, useApp } from '../../store/app';
import { navigate } from '../../store/route';
import { Card, LoadState, Toggle } from '../../ui/Card';
import { confirmDialog, lockAdmin, unlockAdmin } from '../../ui/dialogs';
import { usePinRequired } from '../../ui/security';
import { toast } from '../../ui/overlay-store';
import './mqtt.css';

const WHY = 'Changing the MQTT settings needs the admin PIN.';

/** Runs a change with admin rights: the PIN first when the page is locked, and again when the
    controller answers 401. Every other refusal (422 with the controller's sentence, 409, no
    answer) goes to fail. */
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

type Where = 'enabled' | 'broker' | 'topics' | 'ha' | 'commands';

export default function MqttPage() {
  const { data, error, loading, reload, setData } = useLoad(() => api.mqtt().then((r) => r.mqtt));
  const admin = useApp((s) => s.status?.admin ?? false);
  const pinOn = usePinRequired();
  const [busy, setBusy] = useState<Where | null>(null);
  const [errs, setErrs] = useState<Partial<Record<Where, string>>>({});
  /** bumped after a save: the forms start again from what the controller has */
  const [formKey, setFormKey] = useState(0);

  // the connection changes on its own: follow its events, and look again every 3 s while it is
  // on its way
  useEffect(() => onDeviceEvent((e) => e.name.startsWith('mqtt_') && reload()), [reload]);
  const pending = data?.enabled && data.status.state !== 'connected';
  useEffect(() => {
    if (!pending) return;
    const id = setInterval(reload, 3000);
    return () => clearInterval(id);
  }, [pending, reload]);

  const apply = (where: Where, body: MqttConfig, onOk?: () => void) => {
    setErrs((e) => ({ ...e, [where]: undefined }));
    withAdmin(
      () => {
        setBusy(where);
        return api.mqttWrite(body).then(
          (r) => {
            setBusy(null);
            if (r?.mqtt) setData(r.mqtt);
            else reload();
            setFormKey((k) => k + 1);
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

  const setCommands = (on: boolean) => {
    if (!on) return apply('commands', { commands: false });
    confirmDialog(
      'Allow commands from MQTT?',
      <>
        <p>
          Anything that can publish to <b>your broker</b> can then switch the output on and change the setpoints, within your limits. Protect the broker with a user name and password.
        </p>
        <p>Without commands, MQTT can still switch the output off and press STOP: both only make the supply safer.</p>
      </>,
      'Allow commands',
      () => apply('commands', { commands: true }),
    );
  };

  return (
    <>
      <Card
        title="MQTT"
        help="settings-mqtt"
        testId="mqtt"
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
          The controller sends the supply’s values, the charge, the program and every event to an MQTT broker, such as Mosquitto in Home Assistant. With Home Assistant discovery the supply shows up there as a device by itself, without YAML. For a message on your phone, see{' '}
          <button className="linkbtn" onClick={() => navigate({ tab: 'settings', page: 'notifications' })}>
            Notifications
          </button>
          .
        </p>
        <LoadState loading={loading && !data} error={error} reload={reload} />
        {data ? (
          <>
            <div className="mq-on">
              <Toggle label="MQTT on" on={data.enabled} disabled={busy !== null} onChange={(v) => apply('enabled', { enabled: v })} />
              <b>MQTT {data.enabled ? 'on' : 'off'}</b>
              <span className={`pill ${CONN_CLASS[data.status.state]}`} data-testid="mqtt-state">
                {CONN_LABEL[data.status.state]}
              </span>
            </div>
            <p className="small" data-testid="mqtt-status">
              {data.status.text}
              <SinceText since={data.status.since_ms} />
            </p>
            {errs.enabled ? (
              <p className="err-text" role="alert" data-testid="mqtt-enabled-error">
                {errs.enabled}
              </p>
            ) : null}
            {data.enabled ? (
              <p className="muted small" data-testid="mqtt-counts">
                {countsLine(data.counts)}
              </p>
            ) : null}
            {admin ? null : <p className="note">Changing anything here needs the admin PIN: tap “Unlock to change”, or just change it, and the PIN is asked for.</p>}
          </>
        ) : null}
      </Card>
      {data ? (
        <>
          <BrokerCard key={`b${formKey}`} data={data} busy={busy !== null} err={errs.broker} save={(b) => apply('broker', b)} />
          <TopicsCard key={`t${formKey}`} data={data} busy={busy !== null} err={errs.topics} save={(b) => apply('topics', b)} />
          <HaCard key={`h${formKey}`} data={data} busy={busy !== null} err={errs.ha} save={(b) => apply('ha', b)} />
          <Card title="Commands from MQTT" sub="off unless you allow them" testId="mqtt-commands">
            <div className="mq-on">
              <Toggle label="Commands from MQTT" on={data.commands} disabled={busy !== null} onChange={setCommands} />
              <b>{data.commands ? 'Allowed' : 'Off'}</b>
            </div>
            <p>
              {data.commands
                ? 'A client of the broker can switch the output on and off, set the voltage and the current, press STOP and release it. Each command goes through your limits, as from this page.'
                : 'A client of the broker can only switch the output off and press STOP. Everything else is refused, and the refusal shows as an event.'}
            </p>
            <p className="note">
              <b>STOP always works</b>: <code>{data.root}/set/stop</code> with any message, also with commands off. Commands sent with the retain flag are refused (except output off and STOP, which then run again at every connect: clear them by publishing an empty retained message to the topic), so a stored “ON” never switches the output on at the next connect. A command that could not run within 2 s is refused rather than run late; STOP runs the moment it arrives.
            </p>
            {errs.commands ? (
              <p className="err-text" role="alert">
                {errs.commands}
              </p>
            ) : null}
          </Card>
        </>
      ) : null}
    </>
  );
}

/** "12 messages published, 1 command taken, 0 refused, 1 connection since the controller started." */
function countsLine(c: Mqtt['counts']): string {
  const n = (k: number, one: string, many: string) => `${k} ${k === 1 ? one : many}`;
  return `${n(c.published, 'message', 'messages')} published, ${n(c.commands, 'command', 'commands')} taken, ${c.refused} refused, ${n(c.connects, 'connection', 'connections')} since the controller started.`;
}

function SinceText({ since }: { since: number | null }) {
  const tMs = useApp((s) => s.status?.t_ms ?? null);
  if (since === null || tMs === null) return null;
  return <span className="muted"> Connected for {fmtDuration(Math.max(0, (tMs - since) / 1000))}.</span>;
}

function FieldError({ text, id }: { text?: string | null; id?: string }) {
  return text ? (
    <p className="err-text" role="alert" data-testid={id}>
      {text}
    </p>
  ) : null;
}

function BrokerCard({ data, busy, err, save }: { data: Mqtt; busy: boolean; err?: string; save: (b: MqttConfig) => void }) {
  const [broker, setBroker] = useState(data.broker);
  const [user, setUser] = useState(data.user);
  const [password, setPassword] = useState('');
  const [ca, setCa] = useState('');
  const [problem, setProblem] = useState<string | null>(null);
  const tls = broker.startsWith('mqtts://');
  const parsed = parseBroker(broker);
  const dirty = broker !== data.broker || user !== data.user || password !== '' || ca !== '';
  const submit = () => {
    const p = (broker ? brokerProblem(broker) : null) ?? userProblem(user) ?? passwordProblem(password) ?? (ca ? caProblem(ca) : null);
    setProblem(p);
    if (p) return;
    const body: MqttConfig = { broker, user };
    if (password) body.password = password;
    if (ca) body.ca = ca;
    save(body);
  };
  return (
    <Card title="Broker" sub="where the messages go" testId="mqtt-broker">
      <label className="field">
        <span className="label">Broker address</span>
        <input
          value={broker}
          placeholder="mqtt://192.168.1.10"
          onChange={(e) => {
            setBroker(e.target.value.trim());
            setProblem(null);
          }}
          spellCheck={false}
          autoCapitalize="off"
          maxLength={128}
          data-testid="mqtt-broker-input"
        />
        <small className="muted">
          {parsed
            ? `${parsed.tls ? 'TLS' : 'Plain, not encrypted'}: ${parsed.host}, port ${parsed.port}.`
            : 'mqtt://host for a broker on your network (port 1883), mqtts://host for TLS (port 8883); add :port for another port.'}
        </small>
      </label>
      <div className="formgrid">
        <label className="field">
          <span className="label">User name (optional)</span>
          <input value={user} onChange={(e) => setUser(e.target.value)} autoComplete="off" spellCheck={false} maxLength={64} data-testid="mqtt-user-input" />
        </label>
        <label className="field">
          <span className="label">Password {data.password_set ? '(set)' : '(optional)'}</span>
          <input
            type="password"
            value={password}
            placeholder={data.password_set ? 'Leave empty to keep it' : ''}
            onChange={(e) => setPassword(e.target.value)}
            autoComplete="new-password"
            maxLength={64}
            data-testid="mqtt-password-input"
          />
        </label>
      </div>
      {data.password_set ? (
        <p className="small">
          A password is set; it is never shown.{' '}
          <button className="linkbtn" disabled={busy} onClick={() => save({ password: '' })} data-testid="mqtt-password-remove">
            Remove the password
          </button>
        </p>
      ) : null}
      {tls || data.ca_set ? (
        <label className="field">
          <span className="label">The broker’s CA certificate (optional, PEM)</span>
          <textarea
            rows={4}
            value={ca}
            placeholder={data.ca_set ? 'A certificate is set. Paste another to replace it.' : '-----BEGIN CERTIFICATE-----\n…\n-----END CERTIFICATE-----'}
            onChange={(e) => setCa(e.target.value)}
            spellCheck={false}
            className="mono"
            data-testid="mqtt-ca-input"
          />
          <small className="muted">
            {data.ca_set
              ? 'The broker’s certificate is checked against this one.'
              : 'Empty: the broker’s certificate is checked against the built-in list of public certificate authorities, as a browser does. For a self-signed broker (Mosquitto with your own certificate), paste its CA certificate here.'}
          </small>
        </label>
      ) : null}
      {data.ca_set ? (
        <p className="small">
          <button className="linkbtn" disabled={busy} onClick={() => save({ ca: '' })} data-testid="mqtt-ca-remove">
            Remove the certificate
          </button>{' '}
          (then the built-in list is used).
        </p>
      ) : null}
      {tls ? null : parsed ? <p className="muted small">Plain MQTT is not encrypted: the password and the values can be read on the network. Fine at home; use mqtts:// across the internet.</p> : null}
      <FieldError text={problem ?? err} id="mqtt-broker-error" />
      <div className="btnrow">
        <button className="btn pri" disabled={busy || !dirty} onClick={submit} data-testid="mqtt-broker-save">
          Save
        </button>
        <span className="muted small">
          Client id <code>{data.client_id}</code>
        </span>
      </div>
    </Card>
  );
}

function TopicsCard({ data, busy, err, save }: { data: Mqtt; busy: boolean; err?: string; save: (b: MqttConfig) => void }) {
  const custom = data.root !== data.root_default;
  const [root, setRoot] = useState(custom ? data.root : '');
  const [problem, setProblem] = useState<string | null>(null);
  const shown = root || data.root_default;
  const submit = () => {
    const p = root ? rootProblem(root) : null;
    setProblem(p);
    if (!p) save({ root });
  };
  return (
    <Card title="Topics" sub="what a client subscribes to" testId="mqtt-topics">
      <label className="field">
        <span className="label">Topic root</span>
        <input
          value={root}
          placeholder={data.root_default}
          onChange={(e) => {
            setRoot(e.target.value.trim());
            setProblem(null);
          }}
          spellCheck={false}
          autoCapitalize="off"
          maxLength={64}
          data-testid="mqtt-root-input"
        />
        <small className="muted">Empty: {data.root_default}, from this controller’s name. Every topic starts with it.</small>
      </label>
      <FieldError text={problem ?? err} id="mqtt-root-error" />
      <div className="btnrow">
        <button className="btn pri" disabled={busy || (root || data.root_default) === data.root} onClick={submit} data-testid="mqtt-root-save">
          Save
        </button>
      </div>
      <ul className="mq-topics" data-testid="mqtt-topic-list">
        {topicLines(shown, data.commands).map((t) => (
          <li key={t.topic}>
            <code className="mono">{t.topic}</code>
            <span className="muted small">{t.what}</span>
            <button className="btn sm" aria-label={`Copy ${t.topic}`} title="Copy" onClick={() => void copyText(t.topic).then((ok) => toast(ok ? `Copied ${t.topic}` : 'This browser did not allow copying.', ok ? 'ok' : 'warn'))}>
              <Icon name="copy" size={15} />
            </button>
          </li>
        ))}
      </ul>
      <p className="muted small">Values are JSON; a value that is not known is null, never 0. The topics with values are retained, so a client sees the last state at once.</p>
    </Card>
  );
}

function HaCard({ data, busy, err, save }: { data: Mqtt; busy: boolean; err?: string; save: (b: MqttConfig) => void }) {
  const custom = data.prefix !== DEFAULT_PREFIX;
  const [prefix, setPrefix] = useState(custom ? data.prefix : '');
  const [problem, setProblem] = useState<string | null>(null);
  const submit = () => {
    const p = prefix ? rootProblem(prefix, 'discovery prefix') : null;
    setProblem(p);
    if (!p) save({ prefix });
  };
  return (
    <Card title="Home Assistant" sub="discovery" testId="mqtt-ha">
      <div className="mq-on">
        <Toggle label="Home Assistant discovery" on={data.discovery} disabled={busy} onChange={(v) => save({ discovery: v })} />
        <b>Discovery {data.discovery ? 'on' : 'off'}</b>
      </div>
      <p>
        {data.discovery
          ? `Home Assistant finds the supply as the device “RD6024 (${data.device_id})” with its voltage, current, power, energy, charge and program sensors, and a STOP button${data.commands ? ', plus the output switch and the voltage and current setpoints' : ''}. Nothing to write in YAML.`
          : 'The supply is not announced to Home Assistant; the topics are still published. Switching discovery off removes the device from Home Assistant.'}
      </p>
      <label className="field">
        <span className="label">Discovery prefix</span>
        <input
          value={prefix}
          placeholder={DEFAULT_PREFIX}
          onChange={(e) => {
            setPrefix(e.target.value.trim());
            setProblem(null);
          }}
          spellCheck={false}
          autoCapitalize="off"
          maxLength={64}
          data-testid="mqtt-prefix-input"
        />
        <small className="muted">Empty: homeassistant, Home Assistant’s default. Change it only if you changed it in Home Assistant’s MQTT settings.</small>
      </label>
      <FieldError text={problem ?? err} id="mqtt-prefix-error" />
      <div className="btnrow">
        <button className="btn pri" disabled={busy || (prefix || DEFAULT_PREFIX) === data.prefix} onClick={submit} data-testid="mqtt-prefix-save">
          Save
        </button>
      </div>
    </Card>
  );
}
