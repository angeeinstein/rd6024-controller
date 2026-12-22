// The colours of the quantities: the ready-made sets can be read in both themes, the standard set
// is what the style sheet has, and what is stored survives damage.
import { describe, expect, it } from 'vitest';
import { COLOR_KEYS, COLOR_SETS, colorName, contrast, parseColors, readable, serializeColors, setOf, STANDARD, SUPPLY_COLORS, VALUE_BACKGROUNDS, type ThemeName } from '../src/lib/colors';

// vitest empties style sheets unless test.css is on (vite.config.ts)
const css = Object.values(import.meta.glob('../src/styles/global.css', { eager: true, query: '?raw', import: 'default' }) as Record<string, string>)[0];
/** A custom property as the style sheet sets it for a theme. */
function cssVar(theme: ThemeName, name: string): string | undefined {
  const block = css.slice(css.indexOf(`[data-theme='${theme}'] {`)).split('\n}')[0];
  return new RegExp(`--${name}: ([^;]+);`).exec(block)?.[1].toLowerCase().replace(/^#(.)(.)(.)$/, '#$1$1$2$2$3$3');
}

describe('colours of the quantities', () => {
  it('has the standard set and the backgrounds as in the style sheet', () => {
    for (const t of ['dark', 'light'] as const) {
      for (const k of COLOR_KEYS) expect(cssVar(t, `c-${k}`), `${t} --c-${k}`).toBe(STANDARD[t][k]);
      expect([cssVar(t, 'bg2'), cssVar(t, 'panel')], t).toEqual(VALUE_BACKGROUNDS[t]);
    }
  });

  it('has only sets that can be read in both themes', () => {
    for (const s of COLOR_SETS) for (const t of ['dark', 'light'] as const) for (const k of COLOR_KEYS) expect(readable(s[t][k], t), `${s.id} ${t} ${k}`).toBe(true);
  });

  it('has the 15 colours of the supply, each readable and different in both themes', () => {
    expect(SUPPLY_COLORS.map((c) => c.name).join(' ')).toBe('Red Green Blue White Yellow Magenta Cyan Light blue Gray Brown Orange Olive Teal Pink Maroon');
    for (const t of ['dark', 'light'] as const) {
      for (const c of SUPPLY_COLORS) expect(readable(c[t], t), `${c.name} ${t}`).toBe(true);
      expect(new Set(SUPPLY_COLORS.map((c) => c[t])).size, t).toBe(15);
    }
  });

  it('says what a colour is called', () => {
    const teal = SUPPLY_COLORS.find((c) => c.name === 'Teal')!;
    expect(colorName('i', teal.dark, 'dark')).toEqual({ supply: 'Teal', label: 'Teal' });
    expect(colorName('i', STANDARD.dark.i, 'dark')).toEqual({ supply: null, label: 'Standard' });
    expect(colorName('v', COLOR_SETS[2].light.v, 'light')).toEqual({ supply: null, label: 'Vivid' });
    expect(colorName('v', '#123456', 'dark')).toEqual({ supply: null, label: 'My own' });
  });

  it('measures contrast as WCAG does', () => {
    expect(contrast('#ffffff', '#000000')).toBeCloseTo(21, 5);
    expect(contrast('#777777', '#ffffff')).toBeCloseTo(4.48, 2);
    expect(readable('#ffff99', 'light')).toBe(false);
    expect(readable('#ffff99', 'dark')).toBe(true);
  });

  it('knows a ready-made set from own colours', () => {
    for (const s of COLOR_SETS) expect(setOf({ dark: s.dark, light: s.light })).toBe(s);
    // own in one theme only, or two sets mixed, is own as well
    expect(setOf({ dark: { ...STANDARD.dark, i: '#123456' }, light: STANDARD.light })).toBeNull();
    expect(setOf({ dark: STANDARD.dark, light: COLOR_SETS[2].light })).toBeNull();
  });

  it('stores only what differs from the standard set', () => {
    expect(serializeColors(STANDARD)).toBe('');
    const own = { dark: { ...STANDARD.dark, p: '#abcdef' }, light: STANDARD.light };
    expect(serializeColors(own)).toBe('{"dark":{"p":"#abcdef"}}');
    expect(parseColors(serializeColors(own))).toEqual(own);
    const vivid = { dark: COLOR_SETS[2].dark, light: COLOR_SETS[2].light };
    expect(parseColors(serializeColors(vivid))).toEqual(vivid);
  });

  it('falls back to the standard set for anything missing or damaged', () => {
    const std = { dark: STANDARD.dark, light: STANDARD.light };
    for (const t of [null, '', '{', 'null', '3', '"x"', '[]', '{"dark":null}', '{"dark":{"v":"red","i":5,"p":"#12345","t":"#fff;}"}}']) expect(parseColors(t), String(t)).toEqual(std);
    expect(parseColors('{"dark":{"v":"#010203"}}').dark).toEqual({ ...STANDARD.dark, v: '#010203' });
  });
});
