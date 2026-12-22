/* Light or dark: follows the system (prefers-color-scheme) unless chosen in Settings ›
   Appearance; and the colours of the quantities, chosen there too. Both are kept in this browser
   (localStorage), not in the controller. */
import { create } from 'zustand';
import { COLOR_KEYS, parseColors, serializeColors, setOf, STANDARD, type ColorChoice, type ColorKey, type ColorSet, type NamedColor, type ThemeName } from '../lib/colors';

export type ThemePref = 'auto' | 'dark' | 'light';
const KEY = 'rd6024.theme';
const COLORS_KEY = 'rd6024.colors';
/** the last own colours, kept while a ready-made set is in use */
const OWN_KEY = 'rd6024.colors.own';

function systemDark(): boolean {
  return typeof matchMedia === 'function' ? !matchMedia('(prefers-color-scheme: light)').matches : true;
}

function read(key: string): string | null {
  try {
    return localStorage.getItem(key);
  } catch {
    return null;
  }
}

/** Stores the value; an empty one removes the key. */
function write(key: string, value: string): void {
  try {
    if (value) localStorage.setItem(key, value);
    else localStorage.removeItem(key);
  } catch {
    /* private mode: the choice holds until the page is closed */
  }
}

function readPref(): ThemePref {
  const v = read(KEY);
  return v === 'dark' || v === 'light' ? v : 'auto';
}

const resolve = (p: ThemePref): ThemeName => (p === 'auto' ? (systemDark() ? 'dark' : 'light') : p);

interface ThemeStore {
  pref: ThemePref;
  resolved: ThemeName;
  /** the colours of the quantities, per theme */
  colors: ColorChoice;
  /** the last own colours, to go back to from a ready-made set; null: none made yet */
  own: ColorChoice | null;
}

export const useTheme = create<ThemeStore>(() => {
  const pref = readPref();
  const colors = parseColors(read(COLORS_KEY));
  // own colours in use are the last own ones, also when they were made before OWN_KEY existed
  const kept = setOf(colors) ? parseColors(read(OWN_KEY)) : colors;
  return { pref, resolved: resolve(pref), colors, own: setOf(kept) ? null : kept };
});

/** Changes whenever a drawn colour changes: a chart (canvas) reads its colours again then. */
export const usePalette = (): string => useTheme((s) => `${s.resolved} ${COLOR_KEYS.map((k) => s.colors[s.resolved][k]).join(' ')}`);

function apply(): void {
  const { resolved: r, colors } = useTheme.getState();
  const root = document.documentElement;
  root.dataset.theme = r;
  for (const k of COLOR_KEYS) {
    // a standard colour is left to the style sheet
    if (colors[r][k] === STANDARD[r][k]) root.style.removeProperty(`--c-${k}`);
    else root.style.setProperty(`--c-${k}`, colors[r][k]);
  }
  document.querySelector('meta[name="theme-color"]')?.setAttribute('content', r === 'dark' ? '#0a0e16' : '#f6f8fa');
}

export function setTheme(pref: ThemePref): void {
  write(KEY, pref === 'auto' ? '' : pref);
  useTheme.setState({ pref, resolved: resolve(pref) });
  apply();
}

function setColors(colors: ColorChoice): void {
  write(COLORS_KEY, serializeColors(colors));
  if (setOf(colors)) {
    useTheme.setState({ colors });
  } else {
    write(OWN_KEY, serializeColors(colors));
    useTheme.setState({ colors, own: colors });
  }
  apply();
}

/** One quantity's colour (#rrggbb) in the theme shown now. */
export function setColor(k: ColorKey, color: string): void {
  const { resolved: r, colors } = useTheme.getState();
  setColors({ ...colors, [r]: { ...colors[r], [k]: color.toLowerCase() } });
}

/** One of the supply's colours for a quantity: its shade for each theme. */
export function setNamedColor(k: ColorKey, c: NamedColor): void {
  const { colors } = useTheme.getState();
  setColors({ dark: { ...colors.dark, [k]: c.dark }, light: { ...colors.light, [k]: c.light } });
}

/** A ready-made set, for both themes. The own colours are kept for applyOwnColors(). */
export function applyColorSet(s: ColorSet): void {
  // they may be in use from before OWN_KEY existed, and then not be stored there yet
  const { own } = useTheme.getState();
  if (own) write(OWN_KEY, serializeColors(own));
  setColors({ dark: s.dark, light: s.light });
}

/** Back to the last own colours. */
export function applyOwnColors(): void {
  const { own } = useTheme.getState();
  if (own) setColors(own);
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
