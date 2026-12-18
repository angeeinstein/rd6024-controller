/* Card building blocks: a card with a header strip, key/value rows, load states. */
import type { ReactNode } from 'react';
import type { HelpTopic } from '../help/topics';
import { HelpButton } from './HelpButton';

export function Card({ title, sub, help, actions, children, testId, className }: { title: ReactNode; sub?: ReactNode; help?: HelpTopic; actions?: ReactNode; children?: ReactNode; testId?: string; className?: string }) {
  return (
    <section className={`card${className ? ' ' + className : ''}`} data-testid={testId}>
      <h2>
        {title}
        {sub ? <span className="sub">{sub}</span> : null}
        <span className="sp" />
        {actions}
        {help ? <HelpButton topic={help} /> : null}
      </h2>
      {children}
    </section>
  );
}

export function Row({ k, children, title }: { k: ReactNode; children?: ReactNode; title?: string }) {
  return (
    <div className="row" title={title}>
      <span className="k">{k}</span>
      <span className="v">{children}</span>
    </div>
  );
}

export function LoadState({ loading, error, reload }: { loading: boolean; error: string | null; reload: () => void }) {
  if (error)
    return (
      <div className="note bad">
        {error}{' '}
        <button className="btn sm" onClick={reload}>
          Try again
        </button>
      </div>
    );
  if (loading) return <p className="muted">Loading…</p>;
  return null;
}

/** A switch for a boolean setting. */
export function Toggle({ on, onChange, disabled, label }: { on: boolean | null | undefined; onChange: (v: boolean) => void; disabled?: boolean; label: string }) {
  return (
    <button className={`toggle${on ? ' on' : ''}`} role="switch" aria-checked={!!on} aria-label={label} disabled={disabled || on === null || on === undefined} onClick={() => onChange(!on)}>
      <i />
    </button>
  );
}
