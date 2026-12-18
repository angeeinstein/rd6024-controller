/* Battery, Automation and Files: not built yet. Each says in one line what is coming and when. */
import type { HelpTopic } from '../help/topics';
import { Icon, type IconName } from '../lib/icons';
import type { Tab } from '../store/route';
import { HelpButton } from '../ui/HelpButton';

const TEXT: Partial<Record<Tab, { title: string; icon: IconName; line: string; phase: string; topic: HelpTopic }>> = {
  battery: {
    title: 'Battery charging',
    icon: 'battery',
    line: 'Charge batteries of every common chemistry with profiles, live curves, time remaining and a history per battery.',
    phase: 'Coming in phase 5.',
    topic: 'battery',
  },
  automation: {
    title: 'Automation',
    icon: 'automation',
    line: 'Ramps, timers, switch-off conditions, constant power, step sequences and sweeps.',
    phase: 'Coming in phase 4.',
    topic: 'automation',
  },
  files: {
    title: 'Files',
    icon: 'files',
    line: 'Recordings and charge sessions on the SD card, with a preview curve, download as CSV, rename and delete.',
    phase: 'Coming in phase 4.',
    topic: 'files',
  },
};

export default function PlaceholderView({ tab }: { tab: Tab }) {
  const t = TEXT[tab];
  if (!t) return null;
  return (
    <div className="placeholder" data-testid={`placeholder-${tab}`}>
      <section className="card">
        <h2>
          {t.title}
          <span className="sp" />
          <HelpButton topic={t.topic} />
        </h2>
        <div className="ph-body">
          <span className="ph-icon">
            <Icon name={t.icon} size={40} />
          </span>
          <p className="lead">{t.line}</p>
          <p className="muted">{t.phase} Until then, the Control screen does everything by hand.</p>
        </div>
      </section>
    </div>
  );
}
