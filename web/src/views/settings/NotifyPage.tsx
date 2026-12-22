/* Settings › Notifications: a message on the phone when something worth knowing happens, through
   ntfy or a webhook (docs/spec/mqtt-notify.md "Notifications"); the MQTT event topic is shown as
   the third way. Per channel its settings, its counts and a test; then every event the controller
   knows, each on or off. Reading needs nothing; every change and the test need the admin PIN. The
   ntfy token and the webhook secret are never shown. */
import { useEffect, useMemo, useRef, useState } from 'react';
import { api, ApiError, errorMessage } from '../../api/client';
import type { Notify, NotifyConfig, NotifyCounts, NotifyEvent } from '../../api/types';
import { useLoad } from '../../lib/hooks';
import { countsText, groupEvents, LEVEL_LABEL, NTFY_DEFAULT_SERVER, ntfyProblem, randomTopic, RATE_PER_MINUTE, testText, webhookProblem } from '../../lib/notify';
import { onDeviceEvent, useApp } from '../../store/app';
import { navigate } from '../../store/route';
import { Card, LoadState, Toggle } from '../../ui/Card';
import { lockAdmin, unlockAdmin } from '../../ui/dialogs';
import { usePinRequired } from '../../ui/security';
import './mqtt.css';

const WHY = 'Changing the notifications needs the admin PIN.';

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

type Where = 'ntfy' | 'webhook' | 'events' | 'test';

export default function NotifyPage() {
  const { data, error, loading, reload, setData } = useLoad(() => api.notify().then((r) => r.notify));
  const admin = useApp((s) => s.status?.admin ?? false);
  const pinOn = usePinRequired();
  const [busy, setBusy] = useState<Where | null>(null);
  const [errs, setErrs] = useState<Partial<Record<Where, string>>>({});
  const [formKey, setFormKey] = useState(0);

  // counts and tests move on their own: look again every 1.5 s while a test waits, every 10 s
  // while a channel is on, and on the settings' event
  useEffect(() => onDeviceEvent((e) => e.name === 'notify_changed' && reload()), [reload]);
  // the ntfy topic and the webhook address come only with admin: load again when that changes
  const first = useRef(true);
  useEffect(() => {
    if (first.current) {
      first.current = false;
      return;
    }
    reload(); // the cards start again when the topic and the address appear or go (their keys)
  }, [admin, reload]);
  const testing = data ? data.ntfy.test === 'waiting' || data.webhook.test === 'waiting' : false;
  const anyOn = data ? data.ntfy.on || data.webhook.on : false;
  useEffect(() => {
    if (!testing && !anyOn) return;
    const id = setInterval(reload, testing ? 1500 : 10000);
    return () => clearInterval(id);
  }, [testing, anyOn, reload]);

  const run = (where: Where, call: () => Promise<{ notify: Notify }>, onOk?: () => void) => {
    setErrs((e) => ({ ...e, [where]: undefined }));
    withAdmin(
      () => {
        setBusy(where);
        return call().then(
          (r) => {
            setBusy(null);
            if (r?.notify) setData(r.notify);
            else reload();
            if (where !== 'test' && where !== 'events') setFormKey((k) => k + 1);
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
  const save = (where: Where, body: NotifyConfig) => run(where, () => api.notifyWrite(body));

  return (
    <>
      <Card
        title="Notifications"
        help="settings-notifications"
        testId="notify"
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
          A message on your phone when something worth knowing happens: a charge is done, a program aborted, the supply stopped answering, a protection tripped. Through <b>ntfy</b> (a free phone app; ntfy.sh or your own server) or a <b>webhook</b> (Home Assistant, Node-RED, anything that takes a POST). Browsers cannot show notifications from this page, because it is not served over HTTPS.
        </p>
        <LoadState loading={loading && !data} error={error} reload={reload} />
        {data ? (
          <>
            <div className="btnrow">
              <button className="btn" disabled={busy !== null || !anyOn} onClick={() => run('test', () => api.notifyTest())} data-testid="notify-test">
                Send a test
              </button>
              <span className="muted small">{anyOn ? 'Sends “Test from RD6024” through every channel that is on.' : 'Switch on a channel below first.'}</span>
            </div>
            {errs.test ? (
              <p className="err-text" role="alert" data-testid="notify-test-error">
                {errs.test}
              </p>
            ) : null}
            <p className="muted small">
              At most {RATE_PER_MINUTE} messages a minute per channel: more events within a minute go out as one “N more events” message. A message that cannot be sent is tried again for 10 minutes; the next one that gets through says how many were lost.
            </p>
            {admin ? null : <p className="note">Changing anything here needs the admin PIN: tap “Unlock to change”, or just change it, and the PIN is asked for.</p>}
          </>
        ) : null}
      </Card>
      {data ? (
        <>
          <NtfyCard key={`n${formKey}-${data.ntfy.topic === null ? 'h' : 's'}`} data={data} busy={busy !== null} err={errs.ntfy} save={(b) => save('ntfy', { ntfy: b })} />
          <WebhookCard key={`w${formKey}-${data.webhook.url === null ? 'h' : 's'}`} data={data} busy={busy !== null} err={errs.webhook} save={(b) => save('webhook', { webhook: b })} />
          <Card title="MQTT" sub="every event, for automations" testId="notify-mqtt">
            {data.mqtt.enabled ? (
              <p>
                Every event goes to <code className="mono">{data.mqtt.topic}</code> as it happens ({data.mqtt.connected ? 'connected now' : 'not connected now'}), unfiltered: a Home Assistant automation can turn the ones you want into a notification of its own. The list below does not apply to it.
              </p>
            ) : (
              <p>MQTT is off. With MQTT on, every event also goes to the broker, for Home Assistant automations.</p>
            )}
            <button className="linkbtn" onClick={() => navigate({ tab: 'settings', page: 'mqtt' })}>
              MQTT settings
            </button>
          </Card>
          <EventsCard data={data} busy={busy !== null} err={errs.events} save={(ev) => save('events', { events: ev })} />
        </>
      ) : null}
    </>
  );
}

function ChannelStatus({ c, on, testId }: { c: NotifyCounts; on: boolean; testId: string }) {
  const t = testText(c);
  if (!on) return null;
  return (
    <div data-testid={testId}>
      {t ? <p className={`nt-result ${c.test === 'delivered' ? 'ok' : c.test === 'failed' ? 'bad' : ''}`}>{t}</p> : null}
      {c.last_error && c.test !== 'failed' ? <p className="nt-result bad">Last try failed: {c.last_error}</p> : null}
      <p className="muted small">{countsText(c)}</p>
    </div>
  );
}

function NtfyCard({ data, busy, err, save }: { data: Notify; busy: boolean; err?: string; save: (b: NonNullable<NotifyConfig['ntfy']>) => void }) {
  const n = data.ntfy;
  /** without admin the controller does not send the topic: it can be neither shown nor changed */
  const hidden = n.topic === null;
  const [server, setServer] = useState(n.server || NTFY_DEFAULT_SERVER);
  const [topic, setTopic] = useState(n.topic ?? '');
  const [token, setToken] = useState('');
  const [problem, setProblem] = useState<string | null>(null);
  const dirty = server !== n.server || (!hidden && topic !== n.topic) || token !== '';
  const submit = (on: boolean) => {
    // checked here only when the whole setting is known (a hidden topic is checked by the controller)
    const p = on && !hidden ? ntfyProblem({ server, topic, token }) : null;
    setProblem(p);
    if (p) return;
    // only what changed: switching on or off never sends a topic the page does not know
    save({ on, ...(server !== n.server ? { server } : {}), ...(!hidden && topic !== n.topic ? { topic } : {}), ...(token ? { token } : {}) });
  };
  const subscribe = `${server.replace(/\/+$/, '')}/${topic}`;
  return (
    <Card title="ntfy" sub="a message in the ntfy phone app" testId="notify-ntfy" className="nt-card">
      <div className="mq-on">
        <Toggle label="ntfy on" on={n.on} disabled={busy} onChange={(v) => submit(v)} />
        <b>ntfy {n.on ? 'on' : 'off'}</b>
      </div>
      <div className="formgrid">
        <label className="field">
          <span className="label">Server</span>
          <input value={server} onChange={(e) => (setServer(e.target.value.trim()), setProblem(null))} placeholder={NTFY_DEFAULT_SERVER} spellCheck={false} autoCapitalize="off" maxLength={190} data-testid="ntfy-server-input" />
        </label>
        <label className="field">
          <span className="label">Topic</span>
          <input
            value={topic}
            disabled={hidden}
            onChange={(e) => (setTopic(e.target.value.trim()), setProblem(null))}
            placeholder={hidden ? (n.topic_set ? 'Set: unlock to see or change it' : 'Unlock to set it') : 'rd6024-…'}
            spellCheck={false}
            autoCapitalize="off"
            maxLength={64}
            data-testid="ntfy-topic-input"
          />
          <small>
            {hidden ? null : (
              <>
                <button className="linkbtn" onClick={() => (setTopic(randomTopic()), setProblem(null))} data-testid="ntfy-random">
                  Make up a topic
                </button>{' '}
              </>
            )}
            <span className="muted">On ntfy.sh anyone who knows the topic can read it: make it hard to guess. It is shown only with the admin PIN.</span>
          </small>
        </label>
      </div>
      <label className="field">
        <span className="label">Access token {n.token_set ? '(set)' : '(optional)'}</span>
        <input type="password" value={token} onChange={(e) => (setToken(e.target.value), setProblem(null))} placeholder={n.token_set ? 'Leave empty to keep it' : 'tk_… for a protected topic'} autoComplete="new-password" maxLength={128} data-testid="ntfy-token-input" />
        {n.token_set ? (
          <small>
            <button className="linkbtn" disabled={busy} onClick={() => save({ token: '' })}>
              Remove the token
            </button>
          </small>
        ) : null}
      </label>
      {topic && !hidden ? (
        <p className="small">
          In the ntfy app, subscribe to <code>{topic}</code>
          {server.replace(/\/+$/, '') !== NTFY_DEFAULT_SERVER ? (
            <>
              {' '}
              on the server <code>{server}</code>
            </>
          ) : null}
          , or open <code>{subscribe}</code> in a browser.
        </p>
      ) : null}
      {problem || err ? (
        <p className="err-text" role="alert" data-testid="ntfy-error">
          {problem ?? err}
        </p>
      ) : null}
      <div className="btnrow">
        <button className="btn pri" disabled={busy || !dirty} onClick={() => submit(n.on)} data-testid="ntfy-save">
          Save
        </button>
      </div>
      <ChannelStatus c={n} on={n.on} testId="ntfy-status" />
    </Card>
  );
}

function WebhookCard({ data, busy, err, save }: { data: Notify; busy: boolean; err?: string; save: (b: NonNullable<NotifyConfig['webhook']>) => void }) {
  const w = data.webhook;
  /** without admin the controller does not send the address */
  const hidden = w.url === null;
  const [url, setUrl] = useState(w.url ?? '');
  const [secret, setSecret] = useState('');
  const [problem, setProblem] = useState<string | null>(null);
  const dirty = (!hidden && url !== w.url) || secret !== '';
  const submit = (on: boolean) => {
    const p = on && !hidden ? webhookProblem({ url, secret }) : null;
    setProblem(p);
    if (p) return;
    save({ on, ...(!hidden && url !== w.url ? { url } : {}), ...(secret ? { secret } : {}) });
  };
  return (
    <Card title="Webhook" sub="a POST to an address of yours" testId="notify-webhook" className="nt-card">
      <div className="mq-on">
        <Toggle label="Webhook on" on={w.on} disabled={busy} onChange={(v) => submit(v)} />
        <b>Webhook {w.on ? 'on' : 'off'}</b>
      </div>
      <label className="field">
        <span className="label">Address</span>
        <input
          value={url}
          disabled={hidden}
          onChange={(e) => (setUrl(e.target.value.trim()), setProblem(null))}
          placeholder={hidden ? (w.url_set ? 'Set: unlock to see or change it' : 'Unlock to set it') : 'http://homeassistant.local:8123/api/webhook/rd6024'}
          spellCheck={false}
          autoCapitalize="off"
          maxLength={255}
          data-testid="webhook-url-input"
        />
        <small className="muted">The controller sends a JSON body with the event, its title and its sentence. In Home Assistant: an automation with a webhook trigger. The address is shown only with the admin PIN: a Home Assistant webhook id is its only key.</small>
      </label>
      <label className="field">
        <span className="label">Secret {w.secret_set ? '(set)' : '(optional)'}</span>
        <input type="password" value={secret} onChange={(e) => (setSecret(e.target.value), setProblem(null))} placeholder={w.secret_set ? 'Leave empty to keep it' : 'signs every message'} autoComplete="new-password" maxLength={128} data-testid="webhook-secret-input" />
        <small className="muted">
          With a secret, each message carries <code>X-RD6024-Signature: sha256=…</code>, the HMAC-SHA256 of the body, so the receiver can tell it came from here.
          {w.secret_set ? (
            <>
              {' '}
              <button className="linkbtn" disabled={busy} onClick={() => save({ secret: '' })}>
                Remove the secret
              </button>
            </>
          ) : null}
        </small>
      </label>
      {problem || err ? (
        <p className="err-text" role="alert" data-testid="webhook-error">
          {problem ?? err}
        </p>
      ) : null}
      <div className="btnrow">
        <button className="btn pri" disabled={busy || !dirty} onClick={() => submit(w.on)} data-testid="webhook-save">
          Save
        </button>
      </div>
      <ChannelStatus c={w} on={w.on} testId="webhook-status" />
    </Card>
  );
}

function EventsCard({ data, busy, err, save }: { data: Notify; busy: boolean; err?: string; save: (ev: Record<string, boolean | null>) => void }) {
  const groups = useMemo(() => groupEvents(data.events), [data.events]);
  const changed = data.events.filter((e) => e.on !== e.default);
  return (
    <Card title="What is sent" sub="through ntfy and the webhook" testId="notify-events">
      <p>
        Ticked events are sent. On by default: the ends of a charge, a program or constant power, auto-off, a tripped protection, the supply not answering, STOP, a full or failed recording, and <b>every alarm</b>. Bold ones differ from the default.
      </p>
      {groups.map((g) => (
        <div className="nt-group" key={g.title}>
          <h3>{g.title}</h3>
          <ul className="nt-events">
            {g.events.map((e) => (
              <EventRow key={e.name} e={e} busy={busy} toggle={(on) => save({ [e.name]: on })} />
            ))}
          </ul>
        </div>
      ))}
      {err ? (
        <p className="err-text" role="alert" data-testid="events-error">
          {err}
        </p>
      ) : null}
      <div className="btnrow">
        <button className="btn" disabled={busy || !changed.length} onClick={() => save(Object.fromEntries(changed.map((e) => [e.name, null])))} data-testid="events-defaults">
          Back to the defaults
        </button>
        <span className="muted small">{changed.length ? `${changed.length} ${changed.length === 1 ? 'event differs' : 'events differ'} from the default.` : 'All as by default.'}</span>
      </div>
    </Card>
  );
}

function EventRow({ e, busy, toggle }: { e: NotifyEvent; busy: boolean; toggle: (on: boolean) => void }) {
  return (
    <li>
      <label title={`${e.name} (${LEVEL_LABEL[e.level].toLowerCase()}); ${e.default ? 'on' : 'off'} by default`} className={e.on !== e.default ? 'changed' : ''}>
        <input type="checkbox" checked={e.on} disabled={busy} onChange={(ev) => toggle(ev.target.checked)} data-testid={`ev-${e.name}`} />
        <span>{e.title}</span>
        {e.level !== 'info' ? <span className={`mini ${e.level === 'alarm' ? 'bad' : 'warn'}`}>{LEVEL_LABEL[e.level]}</span> : null}
      </label>
    </li>
  );
}
