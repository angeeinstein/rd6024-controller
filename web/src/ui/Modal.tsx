/* A modal sheet: header with title, optional "?" and close button, a scrolling body and a
   footer with the actions. On a phone it rises from the bottom; on a desktop it is centred. */
import { useContext, useEffect, useLayoutEffect, useRef, useState, type ReactNode } from 'react';
import { Icon } from '../lib/icons';
import { HelpButton } from './HelpButton';
import { OverlayId, setDismisser, type Close } from './overlay-store';
import type { HelpTopic } from '../help/topics';

export interface ModalProps {
  title: ReactNode;
  close: Close;
  wide?: boolean;
  footer?: ReactNode;
  children?: ReactNode;
  /** The dialog holds input: a tap beside it does not close it (X, Cancel and Escape do). */
  form?: boolean;
  /** What closing would lose, as a question, or null when nothing would be lost. */
  unsaved?: string | null;
  help?: HelpTopic;
  testId?: string;
}

export function Modal({ title, close, wide, footer, children, form, unsaved, help, testId }: ModalProps) {
  const id = useContext(OverlayId);
  const [asking, setAsking] = useState(false);
  const holdsInput = form || unsaved !== undefined;
  const dismiss = () => {
    if (asking) setAsking(false);
    else if (unsaved) setAsking(true);
    else close();
  };
  const ref = useRef(dismiss);
  ref.current = dismiss;
  useLayoutEffect(() => {
    if (id === null) return;
    setDismisser(id, () => ref.current());
    return () => setDismisser(id, null);
  }, [id]);
  // Focus moves into the dialog when it opens (unless a field took it with autoFocus) and back
  // to where it was when it closes, for keyboards and screen readers.
  const box = useRef<HTMLDivElement>(null);
  useEffect(() => {
    const before = document.activeElement instanceof HTMLElement ? document.activeElement : null;
    const el = box.current;
    if (el && !el.contains(document.activeElement)) el.focus({ preventScroll: true });
    return () => {
      const now = document.activeElement;
      const lost = !now || now === document.body || !document.contains(now) || (el?.contains(now) ?? false);
      if (before && lost && document.contains(before)) before.focus({ preventScroll: true });
    };
  }, []);
  return (
    <div
      className="scrim"
      onPointerDown={(e) => {
        if (e.target === e.currentTarget && !holdsInput) dismiss();
      }}
    >
      <div ref={box} tabIndex={-1} className={`modal${wide ? ' wide' : ''}`} role="dialog" aria-modal="true" aria-label={typeof title === 'string' ? title : undefined} data-testid={testId}>
        <div className="mh">
          <h2>{title}</h2>
          {help ? <HelpButton topic={help} /> : null}
          <span className="sp" />
          <button className="iconbtn" aria-label="Close" onClick={dismiss}>
            <Icon name="x" />
          </button>
        </div>
        <div className="mb">{children}</div>
        {footer ? <div className="mf">{footer}</div> : null}
      </div>
      {asking && unsaved ? (
        <div className="scrim" onPointerDown={(e) => e.target === e.currentTarget && setAsking(false)}>
          <div className="modal small" role="alertdialog" aria-modal="true" aria-label={unsaved}>
            <div className="mb">
              <p className="lead">{unsaved}</p>
            </div>
            <div className="mf">
              <button className="btn" autoFocus onClick={() => setAsking(false)}>
                Keep editing
              </button>
              <button className="btn danger" onClick={close}>
                Discard
              </button>
            </div>
          </div>
        </div>
      ) : null}
    </div>
  );
}
