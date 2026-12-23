/* Settings: a sub-navigation on the left (a list of its own on a phone) and one page. One-time
   and diagnostic cards live here, so the main screens stay uncluttered (VibraShock rule). */
import { lazy, Suspense } from 'react';
import { Icon, type IconName } from '../../lib/icons';
import { useNarrow } from '../../lib/hooks';
import { navigate, useRoute, type SettingsPage } from '../../store/route';

const PAGES: Record<SettingsPage, { label: string; icon: IconName; what: string; C: React.LazyExoticComponent<() => React.JSX.Element> }> = {
  supply: { label: 'Supply', icon: 'supply', what: 'Its settings, presets M1–M9, clock, Modbus', C: lazy(() => import('./SupplyPage')) },
  limits: { label: 'Limits', icon: 'limits', what: 'Highest voltage, current and power', C: lazy(() => import('./LimitsPage')) },
  wifi: { label: 'Wi-Fi', icon: 'wifi', what: 'Networks, scan, access point', C: lazy(() => import('./WifiPage')) },
  interfaces: { label: 'Interfaces', icon: 'plug', what: 'SCPI, Modbus TCP, RTU bridge for lab software', C: lazy(() => import('./InterfacesPage')) },
  mqtt: { label: 'MQTT', icon: 'nodes', what: 'A broker and Home Assistant', C: lazy(() => import('./MqttPage')) },
  benchlink: { label: 'Benchlink', icon: 'chat', what: 'AI agents such as Claude, and a dashboard', C: lazy(() => import('./BenchlinkPage')) },
  notifications: { label: 'Notifications', icon: 'bell', what: 'ntfy, webhooks: a message when it matters', C: lazy(() => import('./NotifyPage')) },
  device: { label: 'Device and firmware', icon: 'chip', what: 'Version, update, health, backup', C: lazy(() => import('./DevicePage')) },
  appearance: { label: 'Appearance', icon: 'palette', what: 'Light or dark', C: lazy(() => import('./AppearancePage')) },
};
const ORDER: SettingsPage[] = ['supply', 'limits', 'wifi', 'interfaces', 'mqtt', 'benchlink', 'notifications', 'device', 'appearance'];

export default function SettingsView() {
  const page = useRoute((s) => s.page);
  const narrow = useNarrow();
  const shown: SettingsPage | null = page ?? (narrow ? null : 'supply');
  if (narrow && !shown) {
    return (
      <div className="settings-list" data-testid="settings-list">
        {ORDER.map((p) => (
          <button key={p} className="slist-item" onClick={() => navigate({ tab: 'settings', page: p })} data-testid={`snav-${p}`}>
            <Icon name={PAGES[p].icon} />
            <span>
              <b>{PAGES[p].label}</b>
              <small>{PAGES[p].what}</small>
            </span>
            <span className="chev">›</span>
          </button>
        ))}
      </div>
    );
  }
  const P = PAGES[shown ?? 'supply'];
  return (
    <div className="settings">
      {narrow ? null : (
        <nav className="snav" aria-label="Settings">
          {ORDER.map((p) => (
            <button key={p} className={`sitem${p === shown ? ' active' : ''}`} aria-current={p === shown ? 'page' : undefined} onClick={() => navigate({ tab: 'settings', page: p })} data-testid={`snav-${p}`}>
              <Icon name={PAGES[p].icon} />
              {PAGES[p].label}
            </button>
          ))}
        </nav>
      )}
      <div className="spane">
        {narrow ? (
          <button className="backlink" onClick={() => navigate({ tab: 'settings', page: null })}>
            ‹ Settings
          </button>
        ) : null}
        <Suspense fallback={<p className="muted">Loading…</p>}>
          <P.C />
        </Suspense>
      </div>
    </div>
  );
}
