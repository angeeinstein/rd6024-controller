/* Battery: the running (or just ended) charge on top, then the battery library and the chosen
   battery: its values, Charge, Edit, Delete, its charge history and its profile with sources.
   docs/spec/api.md "Battery charging"; the engine is docs/spec/charging.md. */
import { useEffect, useRef } from 'react';
import { api, errorMessage } from '../../api/client';
import type { Battery, Profile } from '../../api/types';
import { fmtLocal, fmtU } from '../../lib/format';
import { finalVCell, needsBms, profileCurrent, profileOf } from '../../lib/charge';
import { useNarrow } from '../../lib/hooks';
import { Icon } from '../../lib/icons';
import { selectCharge, useApp } from '../../store/app';
import { isEnding, loadBatteries, loadLast, loadProfiles, loadSessions, selectBattery, shownCharge, useBattery, watchCharge } from '../../store/battery';
import { modelInfo } from '../../lib/models';
import { Card, Row } from '../../ui/Card';
import { confirmDialog } from '../../ui/dialogs';
import { toast } from '../../ui/overlay-store';
import { openBatteryDialog } from './BatteryDialog';
import { HistoryCard } from './History';
import { ProfileCard } from './ProfileView';
import { SessionView } from './Session';
import { openStartDialog } from './StartDialog';

/** "4 × NMC · 5 Ah · to 16.80 V" */
export function batteryLine(b: Battery, p: Profile | null): string {
  const v = p ? finalVCell(p) : null;
  return [`${b.cells} × ${p?.chemistry ?? b.profile_id}`, `${b.capacity_ah} Ah`, v !== null ? `to ${(v * b.cells).toFixed(2)} V` : null, b.has_bms ? 'BMS' : null, b.temp_probe ? 'probe' : null]
    .filter(Boolean)
    .join(' · ');
}

function Library() {
  const batteries = useBattery((s) => s.batteries);
  const error = useBattery((s) => s.batteriesError);
  const libraryDown = useBattery((s) => s.libraryDown);
  const profiles = useBattery((s) => s.profiles);
  const selected = useBattery((s) => s.selected);
  const chargingId = useApp((s) => (s.supply?.charge?.outcome === 'running' ? s.supply.charge.battery.id : null));
  const narrow = useNarrow();
  return (
    <Card
      title="Batteries"
      sub={batteries ? `${batteries.length} of 32` : undefined}
      help="battery"
      testId="bat-library"
      className="bat-lib"
      actions={
        <button className="btn sm pri" disabled={!profiles || libraryDown || (batteries?.length ?? 0) >= 32} onClick={() => openBatteryDialog(null)} data-testid="bat-add">
          <Icon name="plus" /> Add
        </button>
      }
    >
      {libraryDown ? (
        <div className="note warn" data-testid="bat-library-down">
          <b>The battery list cannot be read.</b> {error} A battery can still be charged: enter its values for this one charge. They are not saved, and the charge is not added to a history.
          <div className="btnrow">
            <button className="btn pri" disabled={!profiles} onClick={() => openBatteryDialog(null, true)} data-testid="bat-once">
              <Icon name="play" /> Charge without the list…
            </button>
            <button className="btn" onClick={() => void loadBatteries()}>
              Try again
            </button>
          </div>
        </div>
      ) : error ? (
        <div className="note bad">
          {error}{' '}
          <button className="btn sm" onClick={() => void loadBatteries()}>
            Try again
          </button>
        </div>
      ) : null}
      {!batteries && !error ? <p className="muted">Loading…</p> : null}
      {batteries && !batteries.length ? (
        <div className="bat-empty">
          <p className="lead">No batteries yet.</p>
          <p className="muted">Add a battery with its chemistry (profile), the number of cells in series and its capacity. Then it can be checked and charged.</p>
        </div>
      ) : null}
      {batteries?.map((b) => {
        const p = profileOf(profiles, b.profile_id);
        return (
          <button
            key={b.id}
            className={`listrow btnrowlike batrow${b.id === selected ? ' sel' : ''}`}
            aria-current={b.id === selected ? 'true' : undefined}
            onClick={() => {
              selectBattery(b.id);
              if (narrow) setTimeout(() => document.querySelector('[data-testid="bat-detail"]')?.scrollIntoView({ block: 'start' }), 0);
            }}
            data-testid="bat-row"
            data-id={b.id}
          >
            <span className="bat-ic">
              <Icon name="battery" />
            </span>
            <span className="lr-main">
              <b>{b.name}</b>
              <small className="muted">{batteryLine(b, p)}</small>
            </span>
            {profiles && !p ? (
              <span className="mini warn" data-testid="bat-noprofile">
                profile not available
              </span>
            ) : null}
            {b.id === chargingId ? <span className="mini live">charging</span> : null}
            <span className="chev">›</span>
          </button>
        );
      })}
    </Card>
  );
}

function Detail({ b }: { b: Battery }) {
  const profiles = useBattery((s) => s.profiles);
  const charge = useApp((s) => s.supply?.charge ?? null);
  const p = profileOf(profiles, b.profile_id);
  const running = charge?.outcome === 'running';
  const thisCharging = running && charge?.battery.id === b.id;
  const nSessions = useBattery((s) => s.sessions[b.id]?.list?.length ?? null);
  const del = () =>
    confirmDialog(
      `Delete ${b.name}?`,
      <>
        <p>The battery and its charge history{nSessions ? ` (${nSessions} ${nSessions === 1 ? 'session' : 'sessions'})` : ''} are deleted from the controller. This cannot be undone.</p>
      </>,
      'Delete',
      () =>
        void api.batteryDelete(b.id).then(
          () => {
            toast(`${b.name} deleted.`, 'ok');
            void loadBatteries();
          },
          (e: unknown) => toast(errorMessage(e), 'err'),
        ),
      true,
    );
  const iDig = useApp((s) => modelInfo(s.supply?.psu.model ?? s.status?.psu.model).i_dig);
  const cur = p ? profileCurrent(p, b, iDig) : null;
  return (
    <Card
      title={b.name}
      sub={p?.name ?? b.profile_id}
      testId="bat-detail"
      className="bat-detail"
      actions={
        <>
          <button className="btn sm" onClick={() => openBatteryDialog(b)} disabled={thisCharging} title={thisCharging ? 'It is charging: stop the charge to edit it.' : undefined} data-testid="bat-edit">
            <Icon name="edit" /> Edit
          </button>
          <button className="btn sm danger" onClick={del} disabled={thisCharging} title={thisCharging ? 'It is charging: stop the charge to delete it.' : undefined} data-testid="bat-delete">
            <Icon name="trash" />
            <span className="sr-only">Delete</span>
          </button>
        </>
      }
    >
      {!p && profiles ? (
        <p className="note warn" data-testid="bat-noprofile-note">
          <b>Profile not available.</b> “{b.profile_id}” is no longer built into this firmware (it was probably removed or renamed by an update), so this battery cannot be checked or charged. Tap <b>Edit</b> and choose another profile; its history stays.
        </p>
      ) : null}
      <Row k="Profile">{p?.name ?? b.profile_id}</Row>
      <Row k="Cells in series">
        {b.cells} {p ? `(${(p.cell.nominal_v * b.cells).toFixed(1)} V nominal)` : ''}
      </Row>
      <Row k="Capacity">{fmtU(b.capacity_ah, 'Ah', b.capacity_ah < 10 ? 2 : 1)}</Row>
      <Row k="Charge current" title="The profile’s C-rate gives the current; the battery’s own maximum limits it.">
        {b.max_charge_a === null ? `the profile’s C-rate${cur !== null ? ` (${cur.toFixed(iDig)} A)` : ''}` : `at most ${fmtU(b.max_charge_a, 'A', iDig)}${cur !== null ? ` (charges at ${cur.toFixed(iDig)} A)` : ''}`}
      </Row>
      <Row k="BMS or balancer">
        {b.has_bms ? 'yes' : 'no'}
        {needsBms(p, b.cells) && !b.has_bms ? <span className="mini bad">needed</span> : null}
      </Row>
      <Row k="Temperature probe on it">{b.temp_probe ? 'yes' : 'no'}</Row>
      {b.notes ? <Row k="Notes">{b.notes}</Row> : null}
      <Row k="Added">{b.created_utc ? fmtLocal(Date.parse(b.created_utc), false) : 'clock was not set'}</Row>
      {needsBms(p, b.cells) && !b.has_bms ? (
        <p className="note warn">A pack of {b.cells} {p?.chemistry} cells needs a BMS or a balancing circuit: the controller cannot see single cells, so the check refuses it.</p>
      ) : null}
      <div className="btnrow">
        <button className="btn pri" disabled={!p || running} onClick={() => p && openStartDialog(b, p)} data-testid="bat-charge">
          <Icon name="play" /> Charge…
        </button>
        {running && !thisCharging ? <span className="muted small">Another battery is charging.</span> : null}
        {thisCharging ? <span className="muted small">Charging now (above).</span> : null}
      </div>
    </Card>
  );
}

export default function BatteryView() {
  const live = useApp(selectCharge);
  const last = useBattery((s) => s.last);
  const dismissed = useBattery((s) => s.dismissed);
  const batteries = useBattery((s) => s.batteries);
  const selected = useBattery((s) => s.selected);
  const profiles = useBattery((s) => s.profiles);
  const profilesError = useBattery((s) => s.profilesError);
  const liveKnown = useApp((s) => s.supply !== null || s.status !== null);
  const shown = shownCharge(live, { last, dismissed });
  const ending = isEnding(shown, live, liveKnown);
  const b = batteries?.find((x) => x.id === selected) ?? null;
  const loaded = useRef(false);

  useEffect(() => {
    watchCharge();
    if (loaded.current) return;
    loaded.current = true;
    void loadProfiles();
    void loadBatteries();
    void loadLast();
  }, []);

  useEffect(() => {
    if (selected) void loadSessions(selected);
  }, [selected]);

  return (
    <div className="battery-view" data-testid="battery">
      {shown ? <SessionView charge={shown} ending={ending} /> : null}
      {profilesError ? (
        <div className="note bad">
          The charge profiles could not be loaded: {profilesError}{' '}
          <button className="btn sm" onClick={() => void loadProfiles()}>
            Try again
          </button>
        </div>
      ) : null}
      <div className="bat-grid">
        <Library />
        <div className="bat-side">
          {b ? <Detail b={b} /> : null}
          {b ? <HistoryCard b={b} /> : null}
          {b ? <ProfileCard p={profileOf(profiles, b.profile_id)} b={b} /> : null}
        </div>
      </div>
    </div>
  );
}
