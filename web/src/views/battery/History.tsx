/* The charge history of one battery (GET /api/batteries/<id>/sessions, newest first, at most the
   last 50): a compact table; a row opens all of its values. */
import type { Battery, ChargeSession } from '../../api/types';
import { fmtLocal, fmtU } from '../../lib/format';
import { fmtIr, fmtMs, fmtSoc, outcomeShort, outcomeWords, profileOf } from '../../lib/charge';
import { loadSessions, useBattery } from '../../store/battery';
import { useApp } from '../../store/app';
import { modelInfo } from '../../lib/models';
import { Card, Row } from '../../ui/Card';
import { Modal } from '../../ui/Modal';
import { openOverlay } from '../../ui/overlay-store';

const when = (utc: string | null) => (utc ? fmtLocal(Date.parse(utc), false) : 'clock not set');

function openSession(s: ChargeSession, b: Battery, profileName: string, iDig: number): void {
  openOverlay((close) => (
    <Modal title={`${b.name}: ${when(s.started_utc)}`} close={close} help="battery" testId="session-sheet">
      <p className={`note${s.outcome === 'done' ? '' : ' warn'}`}>{outcomeWords(s)}</p>
      <p>{s.text}</p>
      <Row k="Profile">{profileName}</Row>
      <Row k="Started">{when(s.started_utc)}</Row>
      <Row k="Ended">{when(s.ended_utc)}</Row>
      <Row k="Duration">{fmtMs(s.duration_ms)}</Row>
      <Row k="Charged">
        {fmtU(s.ah, 'Ah', 3)} · {fmtU(s.wh, 'Wh', 1)}
      </Row>
      <Row k="Voltage at the start → end">
        {fmtU(s.v_start, 'V')} → {fmtU(s.v_end, 'V')}
      </Row>
      <Row k="State of charge at the start">{fmtSoc(s.soc_start)}</Row>
      <Row k="Charge current">{fmtU(s.i_charge, 'A', iDig)}</Row>
      <Row k="Final voltage">{fmtU(s.v_final, 'V')}</Row>
      <Row k="Internal resistance">{fmtIr(s.ir_ohm, s.ir_unc_ohm)}</Row>
      <Row k="Highest temperature (probe)">{fmtU(s.temp_max, '°C', 1)}</Row>
    </Modal>
  ));
}

export function HistoryCard({ b }: { b: Battery }) {
  const entry = useBattery((s) => s.sessions[b.id]);
  const list = entry?.list ?? null;
  const profiles = useBattery((s) => s.profiles);
  const iDig = useApp((s) => modelInfo(s.supply?.psu.model ?? s.status?.psu.model).i_dig);
  const open = (s: ChargeSession) => openSession(s, b, profileOf(profiles, s.profile_id)?.name ?? s.profile_id, iDig);
  return (
    <Card title="Charge history" sub={list ? `${list.length} ${list.length === 1 ? 'session' : 'sessions'}` : undefined} testId="bat-history">
      {entry?.error ? (
        <div className="note bad">
          {entry.error}{' '}
          <button className="btn sm" onClick={() => void loadSessions(b.id)}>
            Try again
          </button>
        </div>
      ) : null}
      {!list && !entry?.error ? <p className="muted">Loading…</p> : null}
      {list && !list.length ? <p className="muted">No charges yet. Each charge of this battery is listed here when it ends.</p> : null}
      {list?.length ? (
        <div className="tablewrap">
          <table className="tbl htbl">
            <thead>
              <tr>
                <th>Started</th>
                <th>Result</th>
                <th className="r">Time</th>
                <th className="r">Ah</th>
                <th className="r">Wh</th>
                <th className="r">V start → end</th>
                <th className="r">SoC start</th>
                <th className="r">IR</th>
              </tr>
            </thead>
            <tbody>
              {list.map((s, k) => (
                <tr
                  key={`${s.started_utc}-${k}`}
                  className="click"
                  tabIndex={0}
                  role="button"
                  aria-label={`Charge of ${when(s.started_utc)}: ${outcomeShort(s)}. Open all its values.`}
                  onClick={() => open(s)}
                  onKeyDown={(e) => {
                    if (e.key === 'Enter' || e.key === ' ') {
                      e.preventDefault();
                      open(s);
                    }
                  }}
                  title={s.text}
                  data-testid="session-row"
                >
                  <td>{when(s.started_utc)}</td>
                  <td>
                    <span className={`mini ${s.outcome === 'done' ? 'ok' : s.abort_reason === 'stop' ? '' : 'bad'}`}>{outcomeShort(s)}</span>
                  </td>
                  <td className="r">{fmtMs(s.duration_ms)}</td>
                  <td className="r">{fmtU(s.ah, '', 2).trim()}</td>
                  <td className="r">{fmtU(s.wh, '', 1).trim()}</td>
                  <td className="r">
                    {fmtU(s.v_start, '', 2).trim()} → {fmtU(s.v_end, '', 2).trim()}
                  </td>
                  <td className="r">{fmtSoc(s.soc_start)}</td>
                  <td className="r">{fmtIr(s.ir_ohm, null)}</td>
                </tr>
              ))}
            </tbody>
          </table>
        </div>
      ) : null}
    </Card>
  );
}
