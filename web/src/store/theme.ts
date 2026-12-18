/* Light or dark: follows the system (prefers-color-scheme) unless chosen in Settings ›
   Appearance; the choice is kept in this browser (localStorage). */
import { create } from 'zustand';

export type ThemePref = 'auto' | 'dark' | 'light';
const KEY = 'rd6024.theme';

function systemDark(): boolean {
  return typeof matchMedia === 'function' ? !matchMedia('(prefers-color-scheme: light)').matches : true;
}

function readPref(): ThemePref {
  try {
    const v = localStorage.getItem(KEY);
    return v === 'dark' || v === 'light' ? v : 'auto';
  } catch {
    return 'auto';
  }
}

const resolve = (p: ThemePref): 'dark' | 'light' => (p === 'auto' ? (systemDark() ? 'dark' : 'light') : p);

interface ThemeStore {
  pref: ThemePref;
  resolved: 'dark' | 'light';
}

export const useTheme = create<ThemeStore>(() => {
  const pref = readPref();
  return { pref, resolved: resolve(pref) };
});

function apply(): void {
  const r = useTheme.getState().resolved;
  document.documentElement.dataset.theme = r;
  document.querySelector('meta[name="theme-color"]')?.setAttribute('content', r === 'dark' ? '#0a0e16' : '#f6f8fa');
}

export function setTheme(pref: ThemePref): void {
  try {
    if (pref === 'auto') localStorage.removeItem(KEY);
    else localStorage.setItem(KEY, pref);
  } catch {
    /* private mode: the choice holds until the page is closed */
  }
  useTheme.setState({ pref, resolved: resolve(pref) });
  apply();
}

export function initTheme(): void {
  apply();
  if (typeof matchMedia === 'function') {
    matchMedia('(prefers-color-scheme: light)').addEventListener('change', () => {
      const { pref } = useTheme.getState();
      useTheme.setState({ resolved: resolve(pref) });
      apply();
    });
  }
}
