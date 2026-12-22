/* Settings › Appearance: light or dark, and the colours of the quantities, for this browser only. */
import type { CSSProperties } from 'react';
import { COLOR_KEYS, COLOR_NAME, COLOR_SETS, colorName, readable, setOf, STANDARD, SUPPLY_COLORS, type ColorKey } from '../../lib/colors';
import { applyColorSet, applyOwnColors, setColor, setNamedColor, setTheme, useTheme, type ThemePref } from '../../store/theme';
import { Card } from '../../ui/Card';

const CHOICES: { v: ThemePref; label: string; what: string }[] = [
  { v: 'auto', label: 'Like this device', what: 'Follows the light or dark setting of your phone or computer.' },
  { v: 'dark', label: 'Dark', what: 'Easy on the eyes in a dim workshop.' },
  { v: 'light', label: 'Light', what: 'Easier to read on a bright bench or in sunlight.' },
];

const SAMPLE: Record<ColorKey, [string, string]> = { v: ['12.00', 'V'], i: ['1.50', 'A'], p: ['18.00', 'W'], t: ['25', '°C'] };

/** The supply's 15 colours by name. A colour that is none of them is shown as what it is. */
function NamedSelect({ k }: { k: ColorKey }) {
  const theme = useTheme((s) => s.resolved);
  const color = useTheme((s) => s.colors[s.resolved][k]);
  const { supply, label } = colorName(k, color, theme);
  return (
    <select
      value={supply ?? ''}
      aria-label={`Colour of ${COLOR_NAME[k].toLowerCase()}, as on the supply`}
      data-testid={`color-${k}-named`}
      onChange={(e) => {
        const c = SUPPLY_COLORS.find((x) => x.name === e.target.value);
        if (c) setNamedColor(k, c);
      }}
    >
      {supply ? null : (
        <option value="" disabled>
          {label}
        </option>
      )}
      <optgroup label="As on the supply">
        {SUPPLY_COLORS.map((c) => (
          <option key={c.name}>{c.name}</option>
        ))}
      </optgroup>
    </select>
  );
}

function ColorsCard() {
  const theme = useTheme((s) => s.resolved);
  const colors = useTheme((s) => s.colors[s.resolved]);
  const current = useTheme((s) => setOf(s.colors));
  const own = useTheme((s) => s.own);
  const hard = COLOR_KEYS.filter((k) => !readable(colors[k], theme));
  return (
    <Card title="Colours of the quantities" help="settings-appearance" testId="colors">
      <p>Used for the values, the sliders and the charts. The dark and the light theme each keep their own colours; you are changing the {theme} one now. A ready-made set and a colour by its name change both.</p>
      <span className="label">Ready-made sets</span>
      <div>
        <div className="seg" role="group" aria-label="Ready-made colour sets" data-testid="color-sets">
          {COLOR_SETS.map((s) => (
            <button key={s.id} className={current === s ? 'on' : ''} aria-pressed={current === s} onClick={() => applyColorSet(s)} data-testid={`color-set-${s.id}`}>
              {s.label}
            </button>
          ))}
          {own ? (
            <button className={current ? '' : 'on'} aria-pressed={!current} onClick={applyOwnColors} data-testid="color-set-own">
              My own
            </button>
          ) : null}
        </div>
      </div>
      <div className="colorrows">
        {COLOR_KEYS.map((k) => (
          <div className="colorrow" key={k} data-testid={`color-${k}`}>
            <input type="color" value={colors[k]} aria-label={`Colour of ${COLOR_NAME[k].toLowerCase()}`} onChange={(e) => setColor(k, e.target.value)} />
            <b>{COLOR_NAME[k]}</b>
            <NamedSelect k={k} />
            <span className="sample num" style={{ color: `var(--c-${k})` }}>
              {SAMPLE[k][0]} {SAMPLE[k][1]}
            </span>
            <span className={`mini${hard.includes(k) ? ' warn' : ''}`}>{hard.includes(k) ? 'hard to read' : 'easy to read'}</span>
            <button className="btn sm" disabled={colors[k] === STANDARD[theme][k]} onClick={() => setColor(k, STANDARD[theme][k])} aria-label={`Reset the colour of ${COLOR_NAME[k].toLowerCase()}`}>
              Reset
            </button>
          </div>
        ))}
      </div>
      <p className="muted small">
        Any colour: tap the colour field. By name: the list has the 15 colours of the supply’s own screen, to match them by hand; the supply does not share its colours with the controller.
      </p>
      {hard.length ? (
        <p className="note warn" data-testid="color-hard">
          <b>Hard to read:</b> {hard.map((k) => COLOR_NAME[k]).join(', ')} on the {theme} background. The colour is used anyway; a {theme === 'dark' ? 'lighter' : 'darker'} one reads better.
        </p>
      ) : null}
      <span className="label">Preview</span>
      <div className="ro-grid" aria-hidden="true">
        {(['v', 'i', 'p'] as const).map((k) => (
          <div className="readout" key={k} style={{ '--q': `var(--c-${k})` } as CSSProperties}>
            <span className="ro-label">{COLOR_NAME[k]}</span>
            <span className="ro-value num">
              {SAMPLE[k][0]}
              <small>{SAMPLE[k][1]}</small>
            </span>
          </div>
        ))}
      </div>
    </Card>
  );
}

export default function AppearancePage() {
  const pref = useTheme((s) => s.pref);
  return (
    <>
      <Card title="Appearance" help="settings-appearance" testId="appearance">
        <p>What you choose on this page is stored in this browser only; other phones and computers keep their own.</p>
        <div className="choices" role="radiogroup" aria-label="Theme">
          {CHOICES.map((c) => (
            <button key={c.v} role="radio" aria-checked={pref === c.v} className={`choice${pref === c.v ? ' on' : ''}`} onClick={() => setTheme(c.v)} data-testid={`theme-${c.v}`}>
              <span className={`swatch ${c.v}`} aria-hidden="true" />
              <span>
                <b>{c.label}</b>
                <small>{c.what}</small>
              </span>
            </button>
          ))}
        </div>
      </Card>
      <ColorsCard />
    </>
  );
}
