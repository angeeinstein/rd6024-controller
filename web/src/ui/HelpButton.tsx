/* The "?" button beside a screen's or a dialog's title: opens the screen's help article in a
   sheet. */
import { lazy, Suspense } from 'react';
import { HELP_TOPICS, type HelpTopic } from '../help/topics';
import { Icon } from '../lib/icons';
import { openOverlay } from './overlay-store';

const HelpSheet = lazy(() => import('../help/HelpSheet').then((m) => ({ default: m.HelpSheet })));

export function openHelp(topic: HelpTopic): void {
  openOverlay((close) => (
    <Suspense fallback={null}>
      <HelpSheet topic={topic} close={close} />
    </Suspense>
  ));
}

export function HelpButton({ topic }: { topic: HelpTopic }) {
  return (
    <button type="button" className="helpbtn" aria-label={`Help: ${HELP_TOPICS[topic]}`} title={`Help: ${HELP_TOPICS[topic]}`} onClick={() => openHelp(topic)}>
      <Icon name="help" />
    </button>
  );
}
