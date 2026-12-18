/* The help sheet: one article, rendered from Markdown. This module and `marked` are a chunk of
   their own, loaded the first time help is opened. */
import { useEffect, useState } from 'react';
import { Marked } from 'marked';
import { Modal } from '../ui/Modal';
import type { Close } from '../ui/overlay-store';
import { HELP_TOPICS, type HelpTopic } from './topics';

const SOURCES = import.meta.glob<string>('./*.md', { query: '?raw', import: 'default' });

const marked = new Marked({ gfm: true, breaks: false });

/** Markdown to HTML. The articles are our own files, bundled with the app, not user input. */
export function renderHelp(md: string): string {
  return marked.parse(md, { async: false });
}

export function HelpSheet({ topic, close }: { topic: HelpTopic; close: Close }) {
  const [html, setHtml] = useState<string | null>(null);
  const [failed, setFailed] = useState(false);
  useEffect(() => {
    const load = SOURCES[`./${topic}.md`];
    if (!load) {
      setFailed(true);
      return;
    }
    load().then(
      (md) => setHtml(renderHelp(md.replace(/^# .*\n/, ''))),
      () => setFailed(true),
    );
  }, [topic]);
  return (
    <Modal title={`Help: ${HELP_TOPICS[topic]}`} close={close} wide testId="help-sheet">
      {failed ? (
        <p>This help page could not be loaded. Reload the page and try again.</p>
      ) : html === null ? (
        <p className="muted">Loading…</p>
      ) : (
        <article className="help" dangerouslySetInnerHTML={{ __html: html }} />
      )}
    </Modal>
  );
}
