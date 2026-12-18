/* A profile's key values, per cell and for this battery (cells × V, C-rate × capacity), its
   method, notes, sources, and the values its notes mark "to verify", so it is clear where each
   number comes from and which are not confirmed yet. */
import { useState } from 'react';
import type { Battery, Profile } from '../../api/types';
import { FAMILY_LABEL, METHOD_TEXT, profileRows, splitNotes, verifyMarks } from '../../lib/charge';
import { Card } from '../../ui/Card';

export function ProfileTable({ p, b }: { p: Profile; b: Pick<Battery, 'cells' | 'capacity_ah'> | null }) {
  const rows = profileRows(p, b);
  const marks = verifyMarks(splitNotes(p.notes).verify);
  const groups = [...new Set(rows.map((r) => r.group))];
  return (
    <div className="tablewrap">
      <table className="tbl ptbl" data-testid="profile-table">
        <thead>
          <tr>
            <th>Value</th>
            <th className="r">Per cell</th>
            {b ? <th className="r">This battery</th> : null}
          </tr>
        </thead>
        {groups.map((g) => (
          <tbody key={g}>
            <tr className="grp">
              <td colSpan={b ? 3 : 2}>{g}</td>
            </tr>
            {rows
              .filter((r) => r.group === g)
              .map((r) => (
                <tr key={r.label}>
                  <td className="wrap">
                    {r.label}
                    {r.vkey && marks.has(r.vkey) ? (
                      <span className="mini warn verify" title="The profile’s notes mark this value as to verify (found from the words of the notes; the full text is below the table).">
                        to verify
                      </span>
                    ) : null}
                  </td>
                  <td className="r">{r.cell}</td>
                  {b ? <td className="r">{r.pack ?? ''}</td> : null}
                </tr>
              ))}
          </tbody>
        ))}
      </table>
    </div>
  );
}

export function ProfileCard({ p, b }: { p: Profile | null; b: Battery }) {
  const [open, setOpen] = useState(true);
  if (!p) return null;
  const { main, verify } = splitNotes(p.notes);
  return (
    <Card
      title="Profile"
      sub={p.name}
      testId="profile-card"
      actions={
        <button className="btn sm" aria-expanded={open} onClick={() => setOpen(!open)}>
          {open ? 'Hide' : 'Show'}
        </button>
      }
    >
      {open ? (
        <>
          <p className="small">
            <b>{FAMILY_LABEL[p.family] ?? p.family}</b>, {p.chemistry} · <span className="muted">id {p.id}</span>
            <br />
            {METHOD_TEXT[p.method]}.
          </p>
          {p.method === 'nickel' ? (
            <p className="note warn">
              A constant current does not stop by itself when a nickel battery is full. What stands in for it: the voltage cap, the supply’s own OVP, OCP and cut-off temperature, the probe for anything faster than C/10, the timer and the Ah limit.
            </p>
          ) : null}
          <ProfileTable p={p} b={b} />
          {verify ? <p className="muted small">A “to verify” mark points at a value the profile’s notes mark as to verify; it is found from the words of the notes, so read the full text below.</p> : null}
          {main ? <p className="small pnotes">{main}</p> : null}
          {verify ? (
            <div className="note warn" data-testid="profile-verify">
              <b>Values the profile’s notes mark as to verify:</b> {verify}
            </div>
          ) : null}
          <span className="label">Sources</span>
          <ol className="sources small">
            {p.sources.map((s) => (
              <li key={s}>{s}</li>
            ))}
          </ol>
        </>
      ) : null}
    </Card>
  );
}
