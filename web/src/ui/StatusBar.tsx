/* The status bar, always visible: brand, connection, Wi-Fi, clock, supply link, output, owner,
   the ⋯ menu and STOP. Below it, banners for what needs attention (STOP latched, Local mode,
   protection, lost connection). */
import { useEffect, useState } from 'react';
import { api, errorMessage } from '../api/client';
import type { DevEvent, Owner, PsuLink } from '../api/types';
import { fmtUtcClock, rssiBars } from '../lib/format';
import { Icon } from '../lib/icons';
import { isStale, selectBenchlink, selectCharge, selectMqtt, selectRecording, selectRemote, selectRun, useApp } from '../store/app';
import { sendStop } from '../store/live';
import { navigate, useRoute } from '../store/route';
import { setTheme, useTheme } from '../store/theme';
import { lockAdmin, unlockAdmin } from './dialogs';
import { openHelp } from './HelpButton';
import { Modal } from './Modal';
import { openOverlay, toast } from './overlay-store';
import { defaultsInUse, useSecurity } from './security';

/** [long, short] text of the supply link chip; the short one on a phone */
const LINK_TEXT: Record<PsuLink, [string, string]> = {
  ok: ['Supply OK', 'OK'],
  stale: ['Supply slow', 'Slow'],
  lost: ['Supply lost', 'Lost'],
  local: ['Local', 'Local'],
  none: ['No supply', 'None'],
};
const LINK_CLASS: Record<PsuLink, string> = { ok: 'ok', stale: 'warn', lost: 'bad', local: 'warn', none: 'bad' };
const LINK_TITLE: Record<PsuLink, string> = {
  ok: 'The supply answers.',
  stale: 'The supply has not answered for over 1 s.',
  lost: 'The supply has not answered for over 5 s. Check the cable on the back of the supply.',
  local: 'Local mode: the controller does not talk to the supply, so its front panel can be used.',
  none: 'No supply was found since the controller started. Check the cable and the supply’s interface setting (TTL).',
};
export const OWNER_TEXT: Record<Owner, string> = {
  manual: 'Manual',
  charger: 'Charger in control',
  sequence: 'Program in control',
  remote: 'Benchlink in control',
};

/** The device's UTC clock, ticking between heartbeats. */
function useUtc(): string | null {
  const utc = useApp((s) => s.status?.utc ?? null);
  const at = useApp((s) => s.lastOk);
  const [, tick] = useState(0);
  useEffect(() => {
    const id = setInterval(() => tick((x) => x + 1), 1000);
    return () => clearInterval(id);
  }, []);
  if (!utc) return null;
  const t = Date.parse(utc);
  if (!Number.isFinite(t)) return null;
  return new Date(t + Math.max(0, performance.now() - at)).toISOString();
}

export function StatusBar() {
  const status = useApp((s) => s.status);
  const online = useApp((s) => s.online);
  const supply = useApp((s) => s.supply);
  const utc = useUtc();
  const out = supply?.out ?? status?.out;
  const psu = supply?.psu ?? status?.psu;
  const owner = supply?.owner ?? status?.owner ?? 'manual';
  const sta = status?.wifi.sta;
  const bars = sta?.connected ? rssiBars(sta.rssi) : 0;
  const link = psu?.link;
  const model = psu?.model ?? 'RD6024';
  const stale = !online || link !== 'ok';
  return (
    <div className="sbar" data-testid="statusbar">
      <span className="brand">
        {/* the front of a bench supply: display and two terminals; the tab icon in index.html is the same */}
        <svg width="24" height="24" viewBox="0 0 32 32" aria-hidden="true">
          <rect width="32" height="32" rx="7" fill="var(--brand-bg)" />
          <rect x="4.7" y="5.2" width="22.6" height="14" rx="2.8" fill="none" stroke="#58a6ff" strokeWidth="2.4" />
          <path d="M17.2 7.4l-4.8 5.5h3.4l-1.1 4.2 4.9-5.5h-3.5z" fill="#f2cc60" />
          <circle cx="10.8" cy="25" r="2.8" fill="#ff7b72" />
          <circle cx="21.2" cy="25" r="2.8" fill="#e8eef6" />
        </svg>
        <span className="brand-text">{model}</span>
      </span>
      <span className="si" title={online ? 'Connected to the controller' : 'No answer from the controller for over 3.5 s'} data-testid="conn">
        <span className={`dot ${online ? 'live' : status ? 'bad' : ''}`} />
        <span className="si-text">{online ? 'live' : status ? 'offline' : 'connecting…'}</span>
      </span>
      <span className="si wifi" title={sta?.connected ? `Wi-Fi ${sta.ssid ?? ''}, ${sta.rssi ?? '?'} dBm` : 'Not connected to a Wi-Fi network; the access point is on'}>
        <span className="wb" aria-hidden="true">
          {[1, 2, 3, 4].map((b) => (
            <i key={b} className={b <= bars ? '' : 'off'} />
          ))}
        </span>
        <span className="si-text ssid">{sta?.connected ? sta.ssid : 'AP only'}</span>
      </span>
      <span className="si clock" title={utc ? 'The controller’s clock (UTC)' : 'The controller’s clock is not set yet'}>
        {utc ? fmtUtcClock(utc) : 'no clock'}
      </span>
      <span className="sp" />
      {link ? (
        <span className={`pill ${LINK_CLASS[link]}`} title={LINK_TITLE[link]} data-testid="link-chip">
          <span className="long">{LINK_TEXT[link][0]}</span>
          <span className="short">{LINK_TEXT[link][1]}</span>
          {psu?.sim ? <b className="sim" title="A simulated supply, not the real one">SIM</b> : null}
        </span>
      ) : null}
      {out ? (
        <span className={`pill out ${stale ? 'stale' : out.on ? 'on' : 'off'}`} data-testid="out-chip" title="The output">
          {out.on === null ? '—' : out.on ? 'ON' : 'OFF'}
          {out.on && out.mode && out.mode !== 'OFF' ? <b className={out.mode === 'CC' ? 'cc' : 'cv'}>{out.mode}</b> : null}
        </span>
      ) : null}
      {owner === 'charger' ? (
        <ChargerPill />
      ) : owner === 'sequence' ? (
        <RunPill />
      ) : owner !== 'manual' ? (
        <span className="pill acc owner">{OWNER_TEXT[owner]}</span>
      ) : null}
      <RecChip />
      <RemoteChip />
      <MqttChip />
      <BenchlinkChip />
      <QuickMenu />
      <StopButton />
    </div>
  );
}

/** "Program · step 4 of 12", "Constant power · 24.9 W", "Program ending…" while a run owns the
    output (null when no run is known). */
function useRunLine(): { line: string; title: string } | null {
  const r = useApp(selectRun);
  if (!r) return null;
  const what = r.kind === 'power' ? 'Constant power' : 'Program';
  let line: string;
  if (r.outcome === 'ending' || r.outcome === 'finishing') line = `${what} ending…`;
  else if (r.outcome !== 'running') line = `${what} ${r.outcome === 'done' ? 'done' : 'stopped'}`;
  else if (r.kind === 'power') line = `${what} · ${typeof r.power?.p_w === 'number' && Number.isFinite(r.power.p_w) ? `${r.power.p_w.toFixed(r.power.p_w >= 100 ? 0 : 1)} of ` : ''}${r.power?.target_w ?? '?'} W`;
  else line = `${what} · ${r.step ? `step ${r.step.index + 1} of ${r.step.count}` : r.name}`;
  return { line, title: `${what}: ${r.name}. ${r.text}` };
}

/** "Charging · constant current 48 %" while a charge owns the output, else the owner. */
function useOwnerLine(): { line: string; title: string } | null {
  const owner = useApp((s) => s.supply?.owner ?? s.status?.owner ?? 'manual');
  const c = useApp(selectCharge);
  const run = useRunLine();
  if (owner === 'manual') return null;
  if (owner === 'sequence') return run ?? { line: OWNER_TEXT.sequence, title: OWNER_TEXT.sequence };
  if (owner !== 'charger' || !c) return { line: OWNER_TEXT[owner], title: OWNER_TEXT[owner] };
  const soc = typeof c.soc === 'number' && Number.isFinite(c.soc) ? ` ${Math.round(Math.max(0, Math.min(1, c.soc)) * 100)} %` : '';
  return { line: `Charging · ${c.charged ? 'charged' : c.phase_name}${soc}`, title: `${OWNER_TEXT.charger}: ${c.battery.name}. ${c.text}` };
}

/** The charger owns the output: its phase and state of charge; a tap opens the Battery screen.
    On a phone it is a line under the status bar instead (OwnerBanner), so STOP keeps its room. */
function ChargerPill() {
  const o = useOwnerLine();
  return (
    <button className="pill acc chg owner" onClick={() => navigate({ tab: 'battery' })} title={o?.title} data-testid="charger-chip">
      <Icon name="battery" size={15} />
      <span>{o?.line ?? OWNER_TEXT.charger}</span>
    </button>
  );
}

/** A program or constant power owns the output: where it is; a tap opens the Automation screen.
    On a phone a line under the status bar instead (OwnerBanner). */
function RunPill() {
  const o = useOwnerLine();
  return (
    <button className="pill acc chg owner" onClick={() => navigate({ tab: 'automation' })} title={o?.title} data-testid="run-chip">
      <Icon name="automation" size={15} />
      <span>{o?.line ?? OWNER_TEXT.sequence}</span>
    </button>
  );
}

/** "1:02:03" or "12:34" for the time a recording has run. */
export function fmtClock(s: number): string {
  const t = Math.max(0, Math.floor(s));
  const h = Math.floor(t / 3600);
  const m = Math.floor((t % 3600) / 60);
  const ss = String(t % 60).padStart(2, '0');
  return h ? `${h}:${String(m).padStart(2, '0')}:${ss}` : `${m}:${ss}`;
}

/** A recording runs: its time; a tap opens the Files screen. On a phone a line under the status
    bar instead (RecBanner), so STOP keeps its room. */
function RecChip() {
  const r = useApp(selectRecording);
  const stale = useApp(isStale);
  if (!r) return null;
  return (
    <button className={`pill rec chg owner${stale ? ' stale' : ''}`} onClick={() => navigate({ tab: 'files' })} title={`Recording “${r.name}”: ${fmtClock(r.elapsed_s)} so far. Tap for the Files screen.`} data-testid="rec-chip">
      <i className="recdot" aria-hidden="true" />
      <span>REC {fmtClock(r.elapsed_s)}</span>
    </button>
  );
}

/** On a phone: the running recording as a line under the status bar (not on the Files screen). */
function RecBanner() {
  const r = useApp(selectRecording);
  const stale = useApp(isStale);
  const tab = useRoute((s) => s.tab);
  if (!r || tab === 'files') return null;
  return (
    <button className={`banner live ownerbar recbar${stale ? ' stale' : ''}`} onClick={() => navigate({ tab: 'files' })} data-testid="rec-banner">
      <i className="recdot" aria-hidden="true" />
      <b>Recording · {fmtClock(r.elapsed_s)}</b>
      <span className="muted lr-main">{r.name}</span>
      <span className="chev">›</span>
    </button>
  );
}

const REMOTE_TITLE = 'Programs are connected through the instrument interfaces (SCPI, Modbus TCP, RTU bridge). In control mode they may change the setpoints and the output. Tap for Settings › Interfaces.';

/** "1 remote client", "2 remote clients". */
export function remoteClientsText(n: number): string {
  return `${n} remote ${n === 1 ? 'client' : 'clients'}`;
}

function useRemoteCount(): number {
  const r = useApp(selectRemote);
  return r && typeof r.clients === 'number' && r.clients > 0 ? r.clients : 0;
}

/** Programs are connected through the instrument interfaces (SCPI, Modbus TCP, the RTU bridge):
    something else may change the setpoints. A tap opens Settings › Interfaces. On a phone a line
    under the status bar instead (RemoteBanner), so STOP keeps its room. */
function RemoteChip() {
  const n = useRemoteCount();
  const stale = useApp(isStale);
  if (!n) return null;
  return (
    <button className={`pill acc chg owner remote${stale ? ' stale' : ''}`} onClick={() => navigate({ tab: 'settings', page: 'interfaces' })} title={REMOTE_TITLE} data-testid="remote-chip">
      <Icon name="plug" size={15} />
      <span>{remoteClientsText(n)}</span>
    </button>
  );
}

/** MQTT, while it is on: a quiet "MQTT" with a green dot while connected (not on a phone, where
    room is short), a warning chip while it is not. A tap opens Settings › MQTT. */
function MqttChip() {
  const m = useApp(selectMqtt);
  if (!m?.enabled) return null;
  const go = () => navigate({ tab: 'settings', page: 'mqtt' });
  if (m.connected)
    return (
      <button className="si mqtt-ok" onClick={go} title="MQTT: connected to the broker. Tap for Settings › MQTT." data-testid="mqtt-chip">
        <span className="dot live" />
        <span className="si-text">MQTT</span>
      </button>
    );
  return (
    <button className="pill warn" onClick={go} title="MQTT is on but not connected to the broker: Home Assistant and MQTT clients get no values now. Tap for Settings › MQTT." data-testid="mqtt-chip">
      <span className="long">MQTT offline</span>
      <span className="short">MQTT</span>
    </button>
  );
}

/** Benchlink, while it is on: as MQTT's chip. A tap opens Settings › Benchlink. */
function BenchlinkChip() {
  const b = useApp(selectBenchlink);
  if (!b?.enabled) return null;
  const go = () => navigate({ tab: 'settings', page: 'benchlink' });
  if (b.connected)
    return (
      <button className="si mqtt-ok" onClick={go} title="Benchlink: connected. AI agents and the Benchlink dashboard can use the supply. Tap for Settings › Benchlink." data-testid="benchlink-chip">
        <span className="dot live" />
        <span className="si-text">Benchlink</span>
      </button>
    );
  return (
    <button className="pill warn" onClick={go} title="Benchlink is on but not connected. Tap for Settings › Benchlink." data-testid="benchlink-chip">
      <span className="long">Benchlink offline</span>
      <span className="short">BL</span>
    </button>
  );
}

/** On a phone: the remote clients as a line under the status bar (not on the Interfaces page,
    which lists them). */
function RemoteBanner() {
  const n = useRemoteCount();
  const stale = useApp(isStale);
  const page = useRoute((s) => (s.tab === 'settings' ? s.page : null));
  if (!n || page === 'interfaces') return null;
  return (
    <button className={`banner live ownerbar remotebar${stale ? ' stale' : ''}`} onClick={() => navigate({ tab: 'settings', page: 'interfaces' })} title={REMOTE_TITLE} data-testid="remote-banner">
      <Icon name="plug" size={16} />
      <b>{remoteClientsText(n)}</b>
      <span className="muted lr-main">may change the setpoints</span>
      <span className="chev">›</span>
    </button>
  );
}

/** On a phone: who owns the output, as a line under the status bar (not on the screen that
    shows it: the Battery screen for a charge, the Automation screen for a run). */
function OwnerBanner() {
  const o = useOwnerLine();
  const owner = useApp((s) => s.supply?.owner ?? s.status?.owner ?? 'manual');
  const tab = useRoute((s) => s.tab);
  if (!o || (owner === 'charger' && tab === 'battery') || (owner === 'sequence' && tab === 'automation')) return null;
  return owner === 'charger' ? (
    <button className="banner live ownerbar" onClick={() => navigate({ tab: 'battery' })} data-testid="charger-banner">
      <Icon name="battery" size={16} />
      <b>{o.line}</b>
      <span className="chev">›</span>
    </button>
  ) : owner === 'sequence' ? (
    <button className="banner live ownerbar" onClick={() => navigate({ tab: 'automation' })} data-testid="run-banner">
      <Icon name="automation" size={16} />
      <b>{o.line}</b>
      <span className="chev">›</span>
    </button>
  ) : (
    <div className="banner live ownerbar">
      <b>{o.line}</b>
    </div>
  );
}

export function StopButton() {
  const [busy, setBusy] = useState(false);
  return (
    <button
      className="stop"
      data-testid="stop"
      title="Switches the output off and stops everything. It stays off until you release STOP."
      onClick={() => {
        setBusy(true);
        sendStop()
          .catch((e: unknown) => {
            const sent = (e as { viaSocket?: boolean }).viaSocket;
            toast(
              sent
                ? 'STOP was sent over the live connection, but the controller did not confirm it. Check that the output is off; if not, use the STOP button on the controller or the supply’s own switch.'
                : `STOP could not be sent: ${errorMessage(e)} Use the STOP button on the controller or the supply’s own switch.`,
              'alarm',
            );
          })
          .finally(() => setBusy(false));
      }}
    >
      STOP{busy ? '…' : ''}
    </button>
  );
}

function QuickMenu() {
  const [open, setOpen] = useState(false);
  const admin = useApp((s) => s.status?.admin ?? false);
  const pinOff = useApp((s) => s.status?.security?.pin_required === false);
  const theme = useTheme((s) => s.resolved);
  const defaults = defaultsInUse(useSecurity());
  useEffect(() => {
    if (!open) return;
    const close = (e: PointerEvent) => {
      if (!(e.target as HTMLElement).closest?.('.qmenu')) setOpen(false);
    };
    document.addEventListener('pointerdown', close);
    return () => document.removeEventListener('pointerdown', close);
  }, [open]);
  const item = (f: () => void) => () => {
    setOpen(false);
    f();
  };
  return (
    <span className="menuwrap qmenu">
      <button className="iconbtn sbtn" aria-label={defaults ? 'Quick actions (setup not finished)' : 'Quick actions'} aria-expanded={open} onClick={() => setOpen(!open)} data-testid="quick-menu">
        <Icon name="more" />
        {defaults ? <i className="badge-dot" aria-hidden="true" /> : null}
      </button>
      {open ? (
        <div className="menu right" role="menu">
          {defaults ? (
            <>
              <button role="menuitem" className="menu-warn" onClick={item(() => navigate({ tab: 'settings', page: 'device' }))} data-testid="menu-security">
                <Icon name="limits" /> Finish the setup: {defaults === 1 ? '1 factory default' : `${defaults} factory defaults`} in use
              </button>
              <div className="mdiv" />
            </>
          ) : null}
          <button role="menuitem" onClick={item(openEvents)}>
            <Icon name="list" /> Recent events
          </button>
          {pinOff ? null : (
            <button role="menuitem" onClick={item(() => (admin ? void lockAdmin() : unlockAdmin()))}>
              <Icon name={admin ? 'lock' : 'unlock'} /> {admin ? 'Lock admin' : 'Unlock admin'}
            </button>
          )}
          <button role="menuitem" onClick={item(() => setTheme(theme === 'dark' ? 'light' : 'dark'))}>
            <Icon name={theme === 'dark' ? 'sun' : 'moon'} /> {theme === 'dark' ? 'Light theme' : 'Dark theme'}
          </button>
          <button role="menuitem" onClick={item(() => navigate({ tab: 'settings', page: 'device' }))}>
            <Icon name="chip" /> Device and firmware
          </button>
          <button role="menuitem" onClick={item(() => openHelp('overview'))} data-testid="menu-help">
            <Icon name="help" /> Help: getting started
          </button>
          <div className="mdiv" />
          <button role="menuitem" onClick={item(() => location.reload())}>
            <Icon name="refresh" /> Reload the page
          </button>
        </div>
      ) : null}
    </span>
  );
}

const LEVEL_PILL = { info: 'pending', warning: 'warn', alarm: 'bad' } as const;

export function EventRow({ e }: { e: DevEvent }) {
  return (
    <div className="evrow">
      <span className={`mini ${LEVEL_PILL[e.level]}`}>{e.level}</span>
      <span className="evtext">{e.text}</span>
      <span className="evtime muted">{e.utc ? fmtUtcClock(e.utc, true) : `${Math.round(e.t_ms / 1000)} s after start`}</span>
    </div>
  );
}

function EventsSheet({ close }: { close: () => void }) {
  const events = useApp((s) => s.events);
  const [older, setOlder] = useState<DevEvent[] | null>(null);
  useEffect(() => {
    api.events(100).then(setOlder, () => setOlder(null));
  }, []);
  const all = new Map<number, DevEvent>();
  for (const e of [...(older ?? []), ...events]) all.set(e.id, e);
  const list = [...all.values()].sort((a, b) => b.id - a.id);
  return (
    <Modal title="Recent events" close={close} wide help="overview" testId="events-sheet">
      {list.length ? list.map((e) => <EventRow key={e.id} e={e} />) : <p className="muted">No events yet.</p>}
    </Modal>
  );
}

export function openEvents(): void {
  openOverlay((close) => <EventsSheet close={close} />);
}

/** Banners under the status bar: what needs attention now. */
export function Banners() {
  const status = useApp((s) => s.status);
  const online = useApp((s) => s.online);
  const supply = useApp((s) => s.supply);
  const latched = supply?.stop_latched ?? status?.stop_latched ?? false;
  const local = supply?.local ?? status?.local ?? false;
  const protection = supply?.protection ?? null;
  const link = supply?.psu.link ?? status?.psu.link;
  const call = (f: () => Promise<unknown>, ok: string) => () =>
    f().then(
      () => toast(ok, 'ok'),
      (e: unknown) => toast(errorMessage(e), 'err'),
    );
  return (
    <div className="banners">
      <OwnerBanner />
      <RecBanner />
      <RemoteBanner />
      {status && !online ? (
        <div className="banner bad" role="alert" data-testid="banner-offline">
          <b>No connection to the controller.</b> The values shown are the last ones received. Check the Wi-Fi; the page reconnects by itself.
        </div>
      ) : null}
      {latched ? (
        <div className="banner bad" role="alert" data-testid="banner-stop">
          <b>STOP is latched.</b> The output is off and stays off until you release STOP. Releasing does not switch the output on.
          <button className="btn" onClick={call(api.stopRelease, 'STOP released. The output stays off.')} data-testid="stop-release">
            Release STOP
          </button>
        </div>
      ) : null}
      {protection && protection !== 'none' ? (
        <div className="banner bad" role="alert" data-testid="banner-protection">
          <b>{protection === 'OVP' ? 'Over-voltage protection tripped.' : protection === 'OCP' ? 'Over-current protection tripped.' : 'Protection tripped (code unknown).'}</b> The supply switched the output off.
          {protection === 'other' ? ' It may be over-temperature: check that the fan turns and the vents are free.' : ''}
          <button className="btn" onClick={call(api.protectionReset, 'Protection reset. The output stays off.')}>
            Reset protection
          </button>
        </div>
      ) : null}
      {local ? (
        <div className="banner warn" data-testid="banner-local">
          <b>Local: front panel in use.</b> The controller does not talk to the supply, so its keys work. The values shown are the last ones read.
          <button className="btn" onClick={call(() => api.local(false), 'Back to remote: reading the supply again.')} data-testid="local-off">
            Back to remote
          </button>
        </div>
      ) : null}
      {online && !local && link === 'lost' ? (
        <div className="banner bad" role="alert">
          <b>The supply does not answer.</b> Check the cable on the back of the supply and that its interface is set to TTL.
        </div>
      ) : null}
      {online && link === 'none' ? (
        <div className="banner warn">
          <b>No supply found.</b> Connect the controller to the supply, or switch to the simulated supply in Settings › Device and firmware.
        </div>
      ) : null}
    </div>
  );
}
