/* The help sheet: one article, rendered from Markdown. A link to another article
   ([text](help:battery)) opens it in the same sheet, with a way back; every article but the
   overview ends with a link to it, the list of all topics. This module and `marked` are a chunk
   of their own, loaded the first time help is opened. */
import { useEffect, useRef, useState, type MouseEvent } from 'react';
import { Marked } from 'marked';
import { Modal } from '../ui/Modal';
import type { Close } from '../ui/overlay-store';
import { HELP_TOPICS, helpLinkTarget, type HelpTopic } from './topics';

const SOURCES = import.meta.glob<string>('./*.md', { query: '?raw', import: 'default' });

const marked = new Marked({ gfm: true, breaks: false });

/** Markdown to HTML. The articles are our own files, bundled with the app, not user input. */
export function renderHelp(md: string): string {
  return marked.parse(md, { async: false });
}

export function HelpSheet({ topic, close }: { topic: HelpTopic; close: Close }) {
  // the articles opened in this sheet, the one shown last
  const [trail, setTrail] = useState<HelpTopic[]>([topic]);
  const current = trail[trail.length - 1];
  const [html, setHtml] = useState<string | null>(null);
  const [failed, setFailed] = useState(false);
  const top = useRef<HTMLDivElement>(null);
  useEffect(() => {
    setHtml(null);
    setFailed(false);
    top.current?.closest('.mb')?.scrollTo?.({ top: 0 });
    const load = SOURCES[`./${current}.md`];
    if (!load) {
      setFailed(true);
      return;
    }
    let dead = false;
    load().then(
      (md) => !dead && setHtml(renderHelp(md.replace(/^# .*\n/, ''))),
      () => !dead && setFailed(true),
    );
    return () => {
      dead = true;
    };
  }, [current]);
  const open = (t: HelpTopic) => {
    if (t !== current) setTrail((x) => [...x, t]);
  };
  // a link to another article opens it here; any other link works as a link
  const onClick = (e: MouseEvent) => {
    const a = (e.target as HTMLElement).closest('a');
    const t = helpLinkTarget(a?.getAttribute('href'));
    if (!t) return;
    e.preventDefault();
    open(t);
  };
  const back = trail.length > 1 ? trail[trail.length - 2] : null;
  return (
    <Modal title={`Help: ${HELP_TOPICS[current]}`} close={close} wide testId="help-sheet">
      <div ref={top}>
        {back ? (
          <p>
            <button className="linkbtn" onClick={() => setTrail((x) => x.slice(0, -1))} data-testid="help-back">
              ‹ Back to {HELP_TOPICS[back]}
            </button>
          </p>
        ) : null}
        {failed ? (
          <p>This help page could not be loaded. Reload the page and try again.</p>
        ) : html === null ? (
          <p className="muted">Loading…</p>
        ) : (
          <article className="help" data-topic={current} onClick={onClick} dangerouslySetInnerHTML={{ __html: html }} />
        )}
        {current !== 'overview' ? (
          <p className="muted small">
            <button className="linkbtn" onClick={() => open('overview')} data-testid="help-index">
              All help topics
            </button>
          </p>
        ) : null}
      </div>
    </Modal>
  );
}
