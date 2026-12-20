/* Automation: the running (or just ended) run on top, with its chart and result table; the quick
   starts (soft start, timed output, sweep, constant power); the programs (built-in examples and
   saved ones) with the chosen one's steps; and auto-off for manual mode.
   docs/spec/api.md "Automation"; the program format and the ends are docs/spec/automation.md. */
import { useEffect, useRef } from 'react';
import { selectRun, useApp } from '../../store/app';
import { isFetchingEnd, loadLast, loadPrograms, shownRun, useAutomation, watchRun } from '../../store/automation';
import { AutoOffCard } from './AutoOff';
import { ProgramDetail, ProgramList } from './Programs';
import { PowerCard, SoftStartCard, SweepCard, TimedCard } from './QuickStart';
import { RunView } from './RunView';
import './automation.css';

export default function AutomationView() {
  const live = useApp(selectRun);
  const last = useAutomation((s) => s.last);
  const dismissed = useAutomation((s) => s.dismissed);
  const selected = useAutomation((s) => s.selected);
  const liveKnown = useApp((s) => s.supply !== null || s.status !== null);
  const shown = shownRun(live, { last, dismissed });
  const fetching = isFetchingEnd(shown, live, liveKnown);
  const loaded = useRef(false);

  useEffect(() => {
    watchRun();
    if (loaded.current) return;
    loaded.current = true;
    void loadPrograms();
    void loadLast();
  }, []);

  return (
    <div className="automation" data-testid="automation">
      {shown ? <RunView run={shown} fetching={fetching} /> : null}
      <h3 className="sect">Quick start</h3>
      <div className="qgrid">
        <SoftStartCard />
        <TimedCard />
        <SweepCard />
        <PowerCard />
      </div>
      <h3 className="sect">Programs and auto-off</h3>
      <div className="bat-grid">
        <div className="bat-side">
          <ProgramList />
          <AutoOffCard />
        </div>
        <div className="bat-side">{selected ? <ProgramDetail id={selected} /> : null}</div>
      </div>
    </div>
  );
}
