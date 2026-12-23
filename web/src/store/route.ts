/* Client-side routes (the device answers index.html for every path outside /api and /ws):
   /control, /battery, /automation, /files, /settings/<page>. */
import { create } from 'zustand';

export const TABS = ['control', 'battery', 'automation', 'files', 'settings'] as const;
export type Tab = (typeof TABS)[number];

export const SETTINGS_PAGES = ['supply', 'limits', 'wifi', 'interfaces', 'mqtt', 'benchlink', 'notifications', 'device', 'appearance'] as const;
export type SettingsPage = (typeof SETTINGS_PAGES)[number];

export interface Route {
  tab: Tab;
  /** the Settings page; null shows the list (on a phone) or the first page (on a desktop) */
  page: SettingsPage | null;
}

export function parsePath(path: string): Route {
  const [a, b] = path.replace(/^\/+/, '').split('/');
  const tab = (TABS as readonly string[]).includes(a) ? (a as Tab) : 'control';
  const page = tab === 'settings' && (SETTINGS_PAGES as readonly string[]).includes(b) ? (b as SettingsPage) : null;
  return { tab, page };
}

export function routePath(r: Route): string {
  return r.tab === 'settings' && r.page ? `/settings/${r.page}` : `/${r.tab}`;
}

export const useRoute = create<Route>(() => parsePath(typeof location === 'undefined' ? '/' : location.pathname));

export function navigate(r: Partial<Route> & { tab: Tab }): void {
  const next: Route = { tab: r.tab, page: r.tab === 'settings' ? (r.page ?? null) : null };
  const path = routePath(next);
  if (location.pathname !== path) history.pushState(null, '', path);
  useRoute.setState(next);
  document.querySelector('.appbody')?.scrollTo?.({ top: 0 });
}

export function initRoute(): void {
  window.addEventListener('popstate', () => useRoute.setState(parsePath(location.pathname)));
}
