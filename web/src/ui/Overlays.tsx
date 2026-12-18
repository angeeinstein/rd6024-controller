/* Renders the open dialogs (topmost last) and the toasts. */
import { useEffect } from 'react';
import { dismissToast, dismissTop, OverlayId, useOverlays } from './overlay-store';

export function Overlays() {
  const overlays = useOverlays((s) => s.overlays);
  const toasts = useOverlays((s) => s.toasts);
  useEffect(() => {
    const k = (e: KeyboardEvent) => {
      if (e.key === 'Escape' && dismissTop()) e.preventDefault();
    };
    document.addEventListener('keydown', k);
    return () => document.removeEventListener('keydown', k);
  }, []);
  useEffect(() => {
    document.body.classList.toggle('noscroll', overlays.length > 0);
  }, [overlays.length]);
  return (
    <>
      {overlays.map((o) => (
        <OverlayId.Provider key={o.id} value={o.id}>
          {o.render(o.close)}
        </OverlayId.Provider>
      ))}
      <div className="toasts" aria-live="polite">
        {toasts.map((t) => (
          <div key={t.id} className={`toast ${t.kind}`} role={t.kind === 'alarm' || t.kind === 'err' ? 'alert' : 'status'} onClick={() => dismissToast(t.id)}>
            {t.text}
          </div>
        ))}
      </div>
    </>
  );
}
