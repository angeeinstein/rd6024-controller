/* The colours of the quantities (voltage, current, power, temperature): the ready-made sets, how
   the choice is stored, and how well a colour can be read. Each theme has its own four colours,
   because what reads well on dark does not on light. */

export const COLOR_KEYS = ['v', 'i', 'p', 't'] as const;
export type ColorKey = (typeof COLOR_KEYS)[number];
export type QuantityColors = Record<ColorKey, string>;
export type ThemeName = 'dark' | 'light';
export type ColorChoice = Record<ThemeName, QuantityColors>;

export const COLOR_NAME: Record<ColorKey, string> = { v: 'Voltage', i: 'Current', p: 'Power', t: 'Temperature' };

const four = (v: string, i: string, p: string, t: string): QuantityColors => ({ v, i, p, t });

export interface ColorSet extends ColorChoice {
  id: string;
  label: string;
}

/** The first set is the standard one: the same values as --c-v … --c-t in global.css (tested). The
    colour-blind friendly set stays the furthest apart under red, green and blue blindness. */
export const COLOR_SETS: ColorSet[] = [
  { id: 'standard', label: 'Standard', dark: four('#f2cc60', '#56d4dd', '#d2a8ff', '#ffa657'), light: four('#7d5b00', '#0b7285', '#7a3fc4', '#a84300') },
  { id: 'cvd', label: 'Colour-blind friendly', dark: four('#f0e442', '#56b4e9', '#cc79a7', '#e8743b'), light: four('#826a00', '#005ea8', '#ab4b85', '#8f2d00') },
  { id: 'vivid', label: 'Vivid', dark: four('#ffd500', '#00d0ff', '#c77dff', '#ff7a1a'), light: four('#8a5a00', '#006f99', '#8a2be2', '#c23a00') },
];
export const STANDARD = COLOR_SETS[0];

/** The backgrounds the coloured values stand on: --bg2 and --panel of each theme (tested). */
export const VALUE_BACKGROUNDS: Record<ThemeName, string[]> = { dark: ['#0d1420', '#121a28'], light: ['#f3f5f8', '#ffffff'] };

/** Below this the text is hard to read (WCAG AA for normal text). */
export const MIN_CONTRAST = 4.5;

const HEX = /^#[0-9a-f]{6}$/;

function luminance(hex: string): number {
  const [r, g, b] = [1, 3, 5].map((k) => {
    const x = parseInt(hex.slice(k, k + 2), 16) / 255;
    return x <= 0.04045 ? x / 12.92 : ((x + 0.055) / 1.055) ** 2.4;
  });
  return 0.2126 * r + 0.7152 * g + 0.0722 * b;
}

/** The WCAG contrast of two #rrggbb colours, 1 to 21. */
export function contrast(a: string, b: string): number {
  const x = luminance(a);
  const y = luminance(b);
  return (Math.max(x, y) + 0.05) / (Math.min(x, y) + 0.05);
}

/** Whether values in this colour can be read on every background they stand on in the theme. */
export function readable(color: string, theme: ThemeName): boolean {
  return VALUE_BACKGROUNDS[theme].every((bg) => contrast(color, bg) >= MIN_CONTRAST);
}

const same = (a: QuantityColors, b: QuantityColors) => COLOR_KEYS.every((k) => a[k] === b[k]);

/** The ready-made set these colours are, in this theme; null for own colours. */
export function setOf(c: QuantityColors, theme: ThemeName): ColorSet | null {
  return COLOR_SETS.find((s) => same(s[theme], c)) ?? null;
}

/** What is stored in the browser: only the colours that differ from the standard set, so that a
    later change of the standard set reaches everyone who did not choose. '' for nothing to store. */
export function serializeColors(c: ColorChoice): string {
  const out: Partial<Record<ThemeName, Partial<QuantityColors>>> = {};
  for (const t of ['dark', 'light'] as const) {
    const own = Object.fromEntries(COLOR_KEYS.filter((k) => c[t][k] !== STANDARD[t][k]).map((k) => [k, c[t][k]]));
    if (Object.keys(own).length) out[t] = own;
  }
  return Object.keys(out).length ? JSON.stringify(out) : '';
}

/** Reads the stored colours; anything missing or damaged falls back to the standard set. */
export function parseColors(text: string | null): ColorChoice {
  let raw: unknown = null;
  try {
    raw = text ? JSON.parse(text) : null;
  } catch {
    /* damaged: the standard set */
  }
  const theme = (t: ThemeName): QuantityColors => {
    const own = raw && typeof raw === 'object' ? (raw as Record<string, unknown>)[t] : null;
    const pick = (k: ColorKey) => {
      const x = own && typeof own === 'object' ? (own as Record<string, unknown>)[k] : null;
      return typeof x === 'string' && HEX.test(x) ? x : STANDARD[t][k];
    };
    return four(pick('v'), pick('i'), pick('p'), pick('t'));
  };
  return { dark: theme('dark'), light: theme('light') };
}
