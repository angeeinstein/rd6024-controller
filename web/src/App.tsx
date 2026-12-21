/* The app shell: status bar, banners, tabs (top on a desktop, bottom on a phone), the screen,
   and the dialogs and toasts above everything. */
import { lazy, Suspense, useEffect } from 'react';
import { QUIET_EVENTS, REMOTE_QUIET_EVENTS } from './api/types';
import { Icon, type IconName } from './lib/icons';
import { onDeviceEvent } from './store/app';
import { navigate, useRoute, type Tab } from './store/route';
import { Banners, StatusBar } from './ui/StatusBar';
import { ErrorBoundary } from './ui/ErrorBoundary';
import { Overlays } from './ui/Overlays';
import { toast } from './ui/overlay-store';
import { ControlView } from './views/Control';

const SettingsView = lazy(() => import('./views/settings/Settings'));
const BatteryView = lazy(() => import('./views/battery/Battery'));
const AutomationView = lazy(() => import('./views/automation/Automation'));
const FilesView = lazy(() => import('./views/files/Files'));

const TAB_INFO: Record<Tab, { label: string; icon: IconName }> = {
  control: { label: 'Control', icon: 'control' },
  battery: { label: 'Battery', icon: 'battery' },
  automation: { label: 'Automation', icon: 'automation' },
  files: { label: 'Files', icon: 'files' },
  settings: { label: 'Settings', icon: 'settings' },
};
const TAB_ORDER: Tab[] = ['control', 'battery', 'automation', 'files', 'settings'];

function NavButtons() {
  const tab = useRoute((s) => s.tab);
  return (
    <>
      {TAB_ORDER.map((t) => (
        <button key={t} className={t === tab ? 'active' : ''} aria-current={t === tab ? 'page' : undefined} onClick={() => navigate({ tab: t })} data-testid={`tab-${t}`}>
          <Icon name={TAB_INFO[t].icon} />
          <span>{TAB_INFO[t].label}</span>
        </button>
      ))}
    </>
  );
}

function Screen() {
  const tab = useRoute((s) => s.tab);
  if (tab === 'control') return <ControlView />;
  if (tab === 'settings') return <SettingsView />;
  if (tab === 'battery') return <BatteryView />;
  if (tab === 'automation') return <AutomationView />;
  if (tab === 'files') return <FilesView />;
  return null;
}

export function App() {
  const tab = useRoute((s) => s.tab);
  useEffect(() => {
    document.title = `${TAB_INFO[tab].label} · RD6024`;
  }, [tab]);
  useEffect(
    () =>
      onDeviceEvent((e) => {
        // a new internal resistance is shown in the running charge, a measured point or a repeat
        // pass in the running program, an instrument client connecting or leaving in the status
        // bar's remote chip: no toast for them
        if (e.name === 'charge_ir' || QUIET_EVENTS.includes(e.name) || REMOTE_QUIET_EVENTS.includes(e.name)) return;
        toast(e.text, e.level === 'alarm' ? 'alarm' : e.level === 'warning' ? 'warn' : 'info');
      }),
    [],
  );
  return (
    <>
      <header className="apphead">
        <StatusBar />
        <nav className="navtabs" aria-label="Screens">
          <NavButtons />
        </nav>
        <Banners />
      </header>
      <main className="appbody">
        <ErrorBoundary key={tab}>
          <Suspense fallback={<div className="muted loading">Loading…</div>}>
            <Screen />
          </Suspense>
        </ErrorBoundary>
      </main>
      <nav className="bottomnav" aria-label="Screens">
        <NavButtons />
      </nav>
      <Overlays />
    </>
  );
}
