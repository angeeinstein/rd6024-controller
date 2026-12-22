/* Programs: the list (the built-in examples, read-only and marked, then the saved ones), the
   chosen program as a readable list of its numbered steps with its conditions, end and notes,
   Check and Start, Edit (a saved one), Copy (a built-in one is copied to edit), Delete. */
import { useEffect, useRef } from 'react';
import { api, errorMessage } from '../../api/client';
import type { Condition, Program, ProgramInfo } from '../../api/types';
import { fmtLocal } from '../../lib/format';
import { Icon } from '../../lib/icons';
import { useNarrow } from '../../lib/hooks';
import { blankProgram, conditionText, copyOf, flatten, fmtSec, KIND_TEXT, MAX_SAVED, stepText } from '../../lib/program';
import { selectRun, useApp } from '../../store/app';
import { loadProgram, loadPrograms, programDeleted, programVersion, refreshProgram, selectProgram, useAutomation } from '../../store/automation';
import { Card, Row } from '../../ui/Card';
import { deleteDialog } from '../../ui/dialogs';
import { toast } from '../../ui/overlay-store';
import { CheckStart } from './Check';
import { openEditor } from './Editor';

export function infoLine(p: ProgramInfo): string {
  return [`${p.steps} ${p.steps === 1 ? 'step' : 'steps'}`, `at most ${fmtSec(p.max_duration_s)}`, p.end === 'hold' ? 'stays on at the end' : 'off at the end', p.measures ? `${p.measures} ${p.measures === 1 ? 'point' : 'points'} measured` : null].filter(Boolean).join(' · ');
}

export function ProgramList() {
  const programs = useAutomation((s) => s.programs);
  const error = useAutomation((s) => s.programsError);
  const storageDown = useAutomation((s) => s.storageDown);
  const selected = useAutomation((s) => s.selected);
  const runningId = useApp((s) => selectRun(s)?.program_id ?? null);
  const narrow = useNarrow();
  const saved = programs?.filter((p) => !p.builtin).length ?? 0;
  return (
    <Card
      title="Programs"
      sub={programs ? `${saved} of ${MAX_SAVED} saved` : undefined}
      help="automation"
      testId="prog-list"
      className="prog-list"
      actions={
        <button className="btn sm pri" disabled={!programs || saved >= MAX_SAVED || !!storageDown} onClick={() => openEditor({ program: blankProgram(), id: null })} data-testid="prog-new" title={storageDown ?? undefined}>
          <Icon name="plus" /> New
        </button>
      }
    >
      {storageDown ? (
        <p className="note warn" data-testid="prog-storage-down">
          <b>Programs cannot be saved now.</b> {storageDown} The built-in examples and the quick starts still work; a program can still be checked and run from the editor without saving it.
        </p>
      ) : null}
      {error ? (
        <div className="note bad">
          {error}{' '}
          <button className="btn sm" onClick={() => void loadPrograms()}>
            Try again
          </button>
        </div>
      ) : null}
      {!programs && !error ? <p className="muted">Loading…</p> : null}
      {programs?.map((p) => (
        <button
          key={p.id}
          className={`listrow btnrowlike batrow${p.id === selected ? ' sel' : ''}`}
          aria-current={p.id === selected ? 'true' : undefined}
          onClick={() => {
            selectProgram(p.id);
            if (narrow) setTimeout(() => document.querySelector('[data-testid="prog-detail"]')?.scrollIntoView({ block: 'start' }), 0);
          }}
          data-testid="prog-row"
          data-id={p.id}
        >
          <span className="bat-ic">
            <Icon name={p.builtin ? 'list' : 'automation'} />
          </span>
          <span className="lr-main">
            <b>{p.name}</b>
            <small className="muted">{infoLine(p)}</small>
          </span>
          {p.builtin ? <span className="mini">example</span> : null}
          {p.id === runningId ? <span className="mini live">running</span> : null}
          <span className="chev">›</span>
        </button>
      ))}
      {programs && saved === 0 ? <p className="muted small">No saved programs yet. Copy an example or tap New; a saved program can be edited and run again.</p> : null}
    </Card>
  );
}

function CondLines({ title, list, testId }: { title: string; list: Condition[] | null | undefined; testId: string }) {
  if (!list?.length) return null;
  return (
    <Row k={title}>
      <span data-testid={testId}>
        {list.map((c, k) => (
          <span key={k} className="block">
            {conditionText(c)}
          </span>
        ))}
      </span>
    </Row>
  );
}

/** The steps as a readable list with the controller's step numbers (repeats indented). */
export function StepList({ p, current = null, problems }: { p: Program; current?: number | null; problems?: Map<number, string[]> }) {
  const flat = flatten(p.steps);
  const ref = useRef<HTMLOListElement>(null);
  // keep the current step in view inside the list (not the page)
  useEffect(() => {
    const ol = ref.current;
    const li = current !== null ? (ol?.children[current] as HTMLElement | undefined) : undefined;
    if (!ol || !li) return;
    if (li.offsetTop < ol.scrollTop || li.offsetTop + li.offsetHeight > ol.scrollTop + ol.clientHeight) ol.scrollTop = li.offsetTop - ol.clientHeight / 3;
  }, [current]);
  return (
    <ol className="steplist" data-testid="step-list" ref={ref}>
      {flat.map((f) => (
        <li key={f.num} className={`${f.num - 1 === current ? 'now' : ''}${problems?.get(f.num)?.length ? ' bad' : ''}`} aria-current={f.num - 1 === current ? 'step' : undefined} style={{ paddingLeft: `${8 + f.depth * 18}px` }} data-testid="step-line">
          <span className="snum">{f.num}</span>
          <span className={`skind k-${f.kind}`}>{KIND_TEXT[f.kind]}</span>
          <span className="stext">{stepText(f.step)}</span>
        </li>
      ))}
    </ol>
  );
}

export function ProgramDetail({ id }: { id: string }) {
  const entry = useAutomation((s) => s.cache[id]);
  const programs = useAutomation((s) => s.programs);
  const storageDown = useAutomation((s) => s.storageDown);
  const runningId = useApp((s) => selectRun(s)?.program_id ?? null);
  const info = entry?.info ?? programs?.find((p) => p.id === id) ?? null;
  // a check is for the program's content: after an edit (here or elsewhere) it is old
  const version = useAutomation((s) => programVersion(s, id));
  useEffect(() => {
    loadProgram(id).catch((e: unknown) => toast(errorMessage(e), 'err'));
  }, [id]);
  if (!info) return null;
  const p = entry?.program ?? null;
  const running = runningId === id;
  const saved = programs?.filter((x) => !x.builtin).length ?? 0;
  const del = () =>
    deleteDialog(
      `Delete “${info.name}”?`,
      <p>The program is deleted from the controller. This cannot be undone.</p>,
      () =>
        void api.programDelete(id).then(
          () => {
            toast(`“${info.name}” deleted.`, 'ok');
            programDeleted(id);
          },
          (e: unknown) => toast(errorMessage(e), 'err'),
        ),
    );
  const canCopy = !!p && saved < MAX_SAVED && !storageDown;
  return (
    <Card
      title={info.name}
      sub={info.builtin ? 'built-in example (read-only)' : 'saved program'}
      testId="prog-detail"
      className="prog-detail"
      actions={
        <>
          {!info.builtin ? (
            <button className="btn sm" onClick={() => p && openEditor({ program: p, id })} disabled={!p || running || !!storageDown} title={running ? 'It is running: stop it to edit it.' : undefined} data-testid="prog-edit">
              <Icon name="edit" /> Edit
            </button>
          ) : null}
          <button className="btn sm" onClick={() => p && openEditor({ program: copyOf(p), id: null })} disabled={!canCopy} title={info.builtin ? 'Built-in examples are read-only: copy one to change it.' : undefined} data-testid="prog-copy">
            <Icon name="plus" /> {info.builtin ? 'Copy to edit' : 'Copy'}
          </button>
          {!info.builtin ? (
            <button className="iconbtn del" onClick={del} disabled={running} title={running ? 'It is running: stop it to delete it.' : 'Delete'} data-testid="prog-delete">
              <Icon name="trash" />
              <span className="sr-only">Delete</span>
            </button>
          ) : null}
        </>
      }
    >
      {info.notes ? <p className="pnotes small">{info.notes}</p> : null}
      {p ? (
        <>
          <StepList p={p} />
          <div className="kv-list">
            <CondLines title="Aborts (output off) when" list={p.abort_if} testId="prog-abort" />
            <CondLines title="Ends as done when" list={p.stop_if} testId="prog-stop" />
            <Row k="At the end">{(p.end ?? 'off') === 'hold' ? 'the output stays as the program left it, back in manual control' : 'the output goes off'}</Row>
            <Row k="Maximum duration">{fmtSec(p.max_duration_s)}</Row>
            {info.created_utc ? <Row k="Saved">{fmtLocal(Date.parse(info.created_utc), false)}</Row> : null}
          </div>
        </>
      ) : (
        <p className="muted">Loading…</p>
      )}
      <span className="label">Run it</span>
      <CheckStart recordable request={{ program_id: id }} testId="prog-run" version={version} refresh={() => refreshProgram(id)} />
    </Card>
  );
}
