/* After a firmware update or a restart: a sheet that waits for the controller to come back
   (GET /api/status every 2 s, VibraShock's waitForReboot) and then reloads the page, so the new
   UI is loaded. An answer alone is not "back": before the restart the controller still answers, for
   up to half a minute while it ends a pairing with Benchlink and writes a recording. */
import { useEffect, useState } from 'react';
import { setRebooting } from '../store/app';
import { openOverlay } from './overlay-store';

const FIRST_WAIT_MS = 3000;
const EVERY_MS = 2000;
const MAX_TRIES = 60;
/** The restart may have begun this long before the sheet opened (an update noticed late). */
const EARLIER_MS = 15_000;

function RebootSheet({ why }: { why: string }) {
  const [text, setText] = useState('Restarting…');
  const [failed, setFailed] = useState(false);
  useEffect(() => {
    let tries = 0;
    let dead = false;
    let timer: ReturnType<typeof setTimeout>;
    const opened = Date.now();
    const poll = () => {
      if (dead) return;
      tries++;
      fetch('/api/status', { cache: 'no-store' })
        .then(async (r) => {
          const up = r.ok ? ((await r.json()) as { t_ms?: number }).t_ms : undefined; // since its start
          if (dead) return;
          if (up !== undefined && up < Date.now() - opened + EARLIER_MS) {
            setText('Back. Reloading the page…');
            timer = setTimeout(() => location.reload(), 800);
          } else next(r.ok);
        })
        .catch(() => !dead && next());
    };
    const next = (still = false) => {
      if (tries >= MAX_TRIES) {
        setFailed(true);
        setText('The controller did not come back within 2 minutes.');
        setRebooting(false);
        return;
      }
      setText(`${still ? 'The controller is finishing what it does and then restarts…' : 'Waiting for the controller to come back…'} (${tries * 2} s)`);
      timer = setTimeout(poll, EVERY_MS);
    };
    timer = setTimeout(poll, FIRST_WAIT_MS);
    return () => {
      dead = true;
      clearTimeout(timer);
    };
  }, []);
  return (
    <div className="scrim">
      <div className="modal small" role="alertdialog" aria-modal="true" aria-label="Restarting" data-testid="reboot-sheet">
        <div className="mb center">
          {failed ? null : <div className="spinner" aria-hidden="true" />}
          <p className="lead">{why}</p>
          <p className="muted" role="status">
            {text}
          </p>
          {failed ? (
            <>
              <p>Check that the controller has power and that this device is on the same Wi-Fi (or on the controller’s own access point), then reload.</p>
              <button className="btn pri" onClick={() => location.reload()}>
                Reload the page
              </button>
            </>
          ) : null}
        </div>
      </div>
    </div>
  );
}

export function waitForReboot(why: string): void {
  setRebooting(true);
  openOverlay(() => <RebootSheet why={why} />);
}
