/* Settings › Appearance: light or dark, for this browser only. */
import { setTheme, useTheme, type ThemePref } from '../../store/theme';
import { Card } from '../../ui/Card';

const CHOICES: { v: ThemePref; label: string; what: string }[] = [
  { v: 'auto', label: 'Like this device', what: 'Follows the light or dark setting of your phone or computer.' },
  { v: 'dark', label: 'Dark', what: 'Easy on the eyes in a dim workshop.' },
  { v: 'light', label: 'Light', what: 'Easier to read on a bright bench or in sunlight.' },
];

export default function AppearancePage() {
  const pref = useTheme((s) => s.pref);
  return (
    <Card title="Appearance" help="settings-appearance" testId="appearance">
      <p>The choice is stored in this browser only; other phones and computers keep their own.</p>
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
      <div className="legend-colors">
        <span className="label">Colours of the quantities</span>
        <span style={{ color: 'var(--c-v)' }}>■ Voltage</span>
        <span style={{ color: 'var(--c-i)' }}>■ Current</span>
        <span style={{ color: 'var(--c-p)' }}>■ Power</span>
        <span style={{ color: 'var(--c-t)' }}>■ Temperature</span>
      </div>
    </Card>
  );
}
