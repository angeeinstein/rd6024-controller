/* Auto-off in words (docs/spec/api.md "Auto-off"): the state, and each condition of the config.
   Small, because the Control screen shows the watcher's line too. */
import type { AutoOff, AutoOffConfig } from '../api/types';
import { isNum } from './format';

export const AUTO_OFF_STATE: Record<AutoOff['state'], string> = {
  disarmed: 'not armed',
  armed: 'armed',
  watching: 'watching',
  paused: 'paused',
  off_sent: 'switching off…',
};

/** The state off_sent in a sentence. */
export const OFF_SENT_TEXT = 'Switching off, waiting for the supply to confirm…';

export const AUTO_OFF_PILL: Record<AutoOff['state'], string> = { disarmed: '', armed: 'acc', watching: 'live', paused: 'warn', off_sent: 'warn' };

const n = (v: number) => String(Number(v.toPrecision(6)));

/** A duration as the controller writes it ("45 s", "10 min", "2 h 05 min"). */
function dur(s: number): string {
  const sec = Math.round(s);
  if (sec < 120) return `${sec} s`;
  const min = Math.round(sec / 60);
  if (min < 120) return `${min} min`;
  return `${Math.floor(min / 60)} h ${String(min % 60).padStart(2, '0')} min`;
}

/** Each condition of a config in words, in the order of the form. `localTime` formats a clock
    time for the reader (default: the browser's local time). */
export function autoOffConditions(c: AutoOffConfig | null | undefined, localTime: (ms: number) => string = (ms) => new Date(ms).toLocaleString()): string[] {
  if (!c) return [];
  const out: string[] = [];
  if (isNum(c.i_below_a)) out.push(`the current stays below ${n(c.i_below_a)} A for ${dur(c.i_below_for_s ?? 0)}`);
  if (isNum(c.on_for_s)) out.push(`the output has been on for ${dur(c.on_for_s)}`);
  if (c.at_utc) out.push(`the clock reaches ${localTime(Date.parse(c.at_utc))}`);
  if (isNum(c.ah_above)) out.push(`more than ${n(c.ah_above)} Ah went out`);
  if (isNum(c.wh_above)) out.push(`more than ${n(c.wh_above)} Wh went out`);
  if (isNum(c.v_above)) out.push(`the voltage goes above ${n(c.v_above)} V`);
  if (isNum(c.temp_above_c)) out.push(`the probe reads above ${n(c.temp_above_c)} °C`);
  return out;
}

/** "Off when the current stays below 0.2 A for 5 s, or the output has been on for 10 min." */
export function autoOffSentence(c: AutoOffConfig | null | undefined): string {
  const l = autoOffConditions(c);
  return l.length ? `Off when ${l.join(', or ')}.` : '';
}
