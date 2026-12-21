/* The program editor: name, notes, the maximum duration and the end; the steps as a numbered
   list (add, remove, move up and down, steps inside repeats, nested up to 4 deep), each opened to
   change its fields; the abort and stop conditions; the JSON as an alternative view. The
   controller checks the program (Check, Save): every problem it names is shown at its step. */
import { useMemo, useState } from 'react';
import { api, ApiError, errorMessage } from '../../api/client';
import type { Program, RunCheck, Step, StepKind } from '../../api/types';
import { Icon } from '../../lib/icons';
import {
  draftShapeError,
  editable,
  flatten,
  groupProblems,
  insertStep,
  KIND_HINT,
  KIND_TEXT,
  MAX_REPEAT_DEPTH,
  MAX_STEPS,
  movedPath,
  moveStep,
  newStep,
  hasNaN,
  problemBody,
  rampByRate,
  rampOfI,
  removeStep,
  replaceStep,
  samePath,
  siblings,
  stepAt,
  stepText,
  utf8Len,
  type StepPath,
} from '../../lib/program';
import { loadProgram, noteStorage, programSaved } from '../../store/automation';
import { ErrorBoundary } from '../../ui/ErrorBoundary';
import { Modal } from '../../ui/Modal';
import { openOverlay, toast, type Close } from '../../ui/overlay-store';
import { CheckStart, NOT_A_NUMBER } from './Check';
import { ConditionFields, ConditionList } from './Conditions';
import { DurationInput, Field, NumInput, Seg } from './fields';

export function openEditor(o: { program: Program; id: string | null }): void {
  openOverlay((close) => (
    <ErrorBoundary>
      <Editor initial={editable(o.program)} id={o.id} close={close} />
    </ErrorBoundary>
  ));
}

/** From this size of the JSON the editor says how close it is to the 32 KB a saved program may have. */
const SIZE_WARN = 28 * 1024;

const KINDS: StepKind[] = ['set', 'ramp', 'hold', 'wait_until', 'repeat', 'measure'];

function StepFields({ step, onChange, depth }: { step: Step; onChange: (s: Step) => void; depth: number }) {
  if ('set' in step) {
    const b = step.set;
    return (
      <div className="fgrid">
        <Field label="Voltage" hint="empty: unchanged">
          <NumInput value={b.v} onChange={(v) => onChange({ set: { ...b, v } })} label="Voltage" unit="V" placeholder="unchanged" testId="ed-set-v" />
        </Field>
        <Field label="Current limit" hint="empty: unchanged">
          <NumInput value={b.i} onChange={(i) => onChange({ set: { ...b, i } })} label="Current limit" unit="A" placeholder="unchanged" testId="ed-set-i" />
        </Field>
        <Field label="Output">
          <select value={b.on === true ? 'on' : b.on === false ? 'off' : ''} onChange={(e) => onChange({ set: { ...b, on: e.target.value === '' ? null : e.target.value === 'on' } })} aria-label="Output" data-testid="ed-set-on">
            <option value="">unchanged</option>
            <option value="on">switch on</option>
            <option value="off">switch off</option>
          </select>
        </Field>
      </div>
    );
  }
  if ('ramp' in step) {
    const r = step.ramp;
    // what is ramped and how come from the fields present, not from their values: emptying the
    // target or the rate keeps the choice (only the choices change it)
    const ofI = rampOfI(r);
    const byTime = !rampByRate(r);
    return (
      <div className="fgrid">
        <Field label="Ramp">
          <Seg
            value={ofI ? 'i' : 'v'}
            options={[
              ['v', 'the voltage'],
              ['i', 'the current'],
            ]}
            onChange={(k) => onChange({ ramp: { ...(k === 'i' ? { i: ofI ? r.i : r.v } : { v: ofI ? r.i : r.v }), rate: r.rate, time_s: r.time_s } })}
            label="What to ramp"
          />
        </Field>
        <Field label="To">
          <NumInput value={ofI ? r.i : r.v} onChange={(x) => onChange({ ramp: { ...r, ...(ofI ? { i: x } : { v: x }) } })} label="Target" unit={ofI ? 'A' : 'V'} testId="ed-ramp-to" />
        </Field>
        <Field label="By">
          <Seg
            value={byTime ? 't' : 'r'}
            options={[
              ['t', 'a time'],
              ['r', 'a rate'],
            ]}
            onChange={(k) => onChange({ ramp: { ...(ofI ? { i: r.i } : { v: r.v }), ...(k === 't' ? { time_s: r.time_s ?? 5 } : { rate: r.rate ?? 1 }) } })}
            label="Over a time or at a rate"
          />
        </Field>
        {byTime ? (
          <Field label="Over">
            <DurationInput value={r.time_s} onChange={(t) => onChange({ ramp: { ...r, time_s: t } })} label="Ramp time" testId="ed-ramp-time" />
          </Field>
        ) : (
          <Field label="Rate" hint="0.000001 to 1000 per second">
            <NumInput value={r.rate} onChange={(x) => onChange({ ramp: { ...r, rate: x } })} label="Rate" unit={ofI ? 'A/s' : 'V/s'} testId="ed-ramp-rate" />
          </Field>
        )}
      </div>
    );
  }
  if ('hold' in step)
    return (
      <div className="fgrid">
        <Field label="Hold for" hint="above 0, at most 30 days">
          <DurationInput value={step.hold.time_s} onChange={(t) => onChange({ hold: { time_s: t as number } })} label="Hold for" testId="ed-hold" />
        </Field>
      </div>
    );
  if ('wait_until' in step) {
    const w = step.wait_until;
    return (
      <div className="fgrid">
        <Field label="Until">
          <ConditionFields c={w} onChange={(c) => onChange({ wait_until: c })} testId="ed-wait" />
        </Field>
        <Field label="At most" hint="longer than the condition’s time">
          <DurationInput value={w.timeout_s} onChange={(t) => onChange({ wait_until: { ...w, timeout_s: t as number } })} label="Timeout" testId="ed-wait-timeout" />
        </Field>
        <Field label="Then, if it did not happen">
          <select value={w.on_timeout ?? 'abort'} onChange={(e) => onChange({ wait_until: { ...w, on_timeout: e.target.value as 'abort' | 'next' } })} aria-label="On timeout">
            <option value="abort">stop the program (output off)</option>
            <option value="next">go on with a warning</option>
          </select>
        </Field>
      </div>
    );
  }
  if ('repeat' in step)
    return (
      <div className="fgrid">
        <Field label="Times" hint={`1 to 10000; repeats nest at most ${MAX_REPEAT_DEPTH} deep${depth + 1 >= MAX_REPEAT_DEPTH ? ' (this one is the deepest)' : ''}`}>
          <NumInput value={step.repeat.times} onChange={(t) => onChange({ repeat: { ...step.repeat, times: t as number } })} label="Times" testId="ed-repeat-times" />
        </Field>
      </div>
    );
  const m = step.measure;
  return (
    <div className="fgrid">
      <Field label="Settle" hint="0 to 3600 s, before the readings">
        <DurationInput value={m.settle_s ?? 0.5} onChange={(t) => onChange({ measure: { ...m, settle_s: t } })} label="Settle" testId="ed-measure-settle" />
      </Field>
      <Field label="Readings averaged" hint="1 to 50">
        <NumInput value={m.samples ?? 3} onChange={(n) => onChange({ measure: { ...m, samples: n } })} label="Readings averaged" testId="ed-measure-samples" />
      </Field>
    </div>
  );
}

function Editor({ initial, id, close }: { initial: Program; id: string | null; close: Close }) {
  const [p, setP] = useState<Program>(initial);
  const [view, setView] = useState<'steps' | 'json'>('steps');
  const [json, setJson] = useState('');
  const [jsonError, setJsonError] = useState<string | null>(null);
  const [sel, setSel] = useState<StepPath | null>(null);
  const [addKind, setAddKind] = useState<StepKind>('hold');
  const [found, setFound] = useState<{ key: string; problems: string[] } | null>(null);
  const [saving, setSaving] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const initialText = useMemo(() => JSON.stringify(initial), [initial]);

  // in the JSON view the text is the program (once it reads as JSON)
  const parsed = useMemo((): { program: Program | null; error: string | null } => {
    if (view !== 'json') return { program: p, error: null };
    try {
      const v = JSON.parse(json) as unknown;
      if (!v || typeof v !== 'object' || Array.isArray(v)) return { program: null, error: 'The program must be a JSON object: { "format": 1, "name": …, "steps": [ … ] }.' };
      return { program: v as Program, error: null };
    } catch (e) {
      return { program: null, error: `This is not valid JSON: ${(e as Error).message}` };
    }
  }, [view, json, p]);
  const cur = parsed.program;
  const key = cur ? JSON.stringify(cur) : '';
  // a field whose text is not a number: nothing can be saved, checked or run
  const nan = cur !== null && hasNaN(cur);
  const bytes = useMemo(() => (key ? new TextEncoder().encode(key).length : 0), [key]);
  const changed = key !== initialText;
  const flat = useMemo(() => (Array.isArray(p.steps) ? flatten(p.steps) : []), [p.steps]);
  const g = useMemo(() => groupProblems(found?.problems ?? [], cur && draftShapeError(cur) === null ? cur.steps : []), [found, cur]);
  const old = found !== null && found.key !== key;

  const setSteps = (steps: Step[]) => setP({ ...p, steps });
  const toJson = () => {
    setJson(JSON.stringify(p, null, 2));
    setJsonError(null);
    setView('json');
  };
  const toSteps = () => {
    if (!cur) {
      setJsonError(parsed.error);
      return;
    }
    const shape = draftShapeError(cur);
    if (shape) {
      setJsonError(`The steps view cannot show this program: ${shape} Fix it here, or Check to see what the controller says.`);
      return;
    }
    setP(editable(cur));
    setJsonError(null);
    setView('steps');
  };

  const add = (inside: boolean) => {
    const s = newStep(addKind);
    if (inside && sel) {
      const r = stepAt(p.steps, sel);
      if (r && 'repeat' in r) {
        setSteps(insertStep(p.steps, sel, r.repeat.steps.length, s));
        setSel([...sel, r.repeat.steps.length]);
        return;
      }
    }
    if (sel) {
      const k = sel[sel.length - 1] + 1;
      setSteps(insertStep(p.steps, sel.slice(0, -1), k, s));
      setSel([...sel.slice(0, -1), k]);
    } else {
      setSteps(insertStep(p.steps, [], p.steps.length, s));
      setSel([p.steps.length]);
    }
  };
  const selStep = sel ? stepAt(p.steps, sel) : null;
  const selDepth = sel ? sel.length - 1 : 0;

  const save = () => {
    if (!cur) return;
    setSaving(true);
    setError(null);
    (id ? api.programSave(id, cur) : api.programAdd(cur)).then(
      (r) => {
        setSaving(false);
        toast(`“${r.info.name}” saved.`, 'ok');
        void loadProgram(r.info.id, true).then((x) => x && programSaved(r.info.id, x.program, x.info));
        close();
      },
      (e: unknown) => {
        setSaving(false);
        noteStorage(e);
        const probs = e instanceof ApiError && e.data && typeof e.data === 'object' ? (e.data as { problems?: string[] }).problems : undefined;
        if (probs?.length) setFound({ key, problems: probs });
        setError(probs?.length ? `${probs.length === 1 ? 'The controller found a problem' : `The controller found ${probs.length} problems`}; nothing was saved.` : errorMessage(e));
      },
    );
  };
  const onCheck = (c: RunCheck | null) => setFound(c ? { key, problems: c.problems } : null);
  const nameBytes = utf8Len(p.name ?? '');

  return (
    <Modal
      title={id ? `Edit “${initial.name}”` : 'New program'}
      close={close}
      wide
      form
      unsaved={changed ? 'Discard the changes to this program?' : null}
      help="automation"
      testId="editor"
      footer={
        <>
          <button className="btn" onClick={close}>
            Cancel
          </button>
          <button className="btn pri" disabled={!cur || nan || saving} onClick={save} data-testid="ed-save" title={nan ? NOT_A_NUMBER : undefined}>
            {saving ? 'Saving…' : 'Save'}
          </button>
        </>
      }
    >
      <div className="seg" role="group" aria-label="View">
        <button className={view === 'steps' ? 'on' : ''} aria-pressed={view === 'steps'} onClick={() => view === 'json' && toSteps()} data-testid="ed-view-steps">
          Steps
        </button>
        <button className={view === 'json' ? 'on' : ''} aria-pressed={view === 'json'} onClick={() => view === 'steps' && toJson()} data-testid="ed-view-json">
          JSON
        </button>
      </div>
      {old ? <p className="note warn small">The problems below are from before your last change: check again.</p> : null}
      {g.program.length ? (
        <div className="note bad" data-testid="ed-problems">
          {g.program.map((t) => (
            <span key={t} className="block">
              {t}
            </span>
          ))}
        </div>
      ) : null}
      {view === 'json' ? (
        <>
          <textarea className="mono jsonbox" value={json} onChange={(e) => setJson(e.target.value)} spellCheck={false} aria-label="The program as JSON" data-testid="ed-json" />
          {parsed.error || jsonError ? (
            <p className="note bad small" data-testid="ed-json-error">
              {jsonError ?? parsed.error}
            </p>
          ) : (
            <p className="muted small">The format is in the help (?). Unknown fields are refused: they are usually typos. A program can be at most 32 KB once saved (as the controller stores it, with every default filled in).</p>
          )}
        </>
      ) : (
        <>
          <div className="fgrid">
            <Field label="Name" error={nameBytes > 63 ? 'At most 63 characters (fewer with accents or symbols).' : null}>
              <input type="text" value={p.name} onChange={(e) => setP({ ...p, name: e.target.value })} aria-label="Name" aria-invalid={nameBytes > 63 ? 'true' : undefined} data-testid="ed-name" />
            </Field>
            <Field label="Maximum duration" hint="the run stops when it is over; 1 s up to 30 days and 1 hour (2,595,600 s), so that a 30-day step plus its end fits">
              <DurationInput value={p.max_duration_s} onChange={(v) => setP({ ...p, max_duration_s: v as number })} label="Maximum duration" testId="ed-maxdur" />
            </Field>
            <Field label="At the end">
              <Seg
                value={(p.end ?? 'off') as 'off' | 'hold'}
                options={[
                  ['off', 'output off'],
                  ['hold', 'leave it as it is'],
                ]}
                onChange={(end) => setP({ ...p, end })}
                label="At the end"
                testId="ed-end"
              />
            </Field>
          </div>
          <Field label="Notes" hint="for people: what it is for and what it needs">
            <textarea value={p.notes ?? ''} rows={2} onChange={(e) => setP({ ...p, notes: e.target.value })} aria-label="Notes" />
          </Field>
          <span className="label">Steps</span>
          <p className="muted small">Step 1 must set both the voltage and the current limit: a program never starts from whatever the knobs were left at. Tap a step to change it.</p>
          <ol className="edsteps" data-testid="ed-steps">
            {flat.map((f) => {
              const open = sel !== null && samePath(sel, f.path);
              const probs = g.steps.get(f.num) ?? [];
              const n = siblings(p.steps, f.path);
              const k = f.path[f.path.length - 1];
              return (
                <li key={f.path.join('.')} className={`edrow${open ? ' open' : ''}${probs.length ? ' bad' : ''}`} style={{ marginLeft: `${f.depth * 18}px` }} data-testid="ed-step" data-num={f.num}>
                  <div className="edhead">
                    <button type="button" className="edsel" onClick={() => setSel(open ? null : f.path)} aria-expanded={open} data-testid="ed-step-open">
                      <span className="snum">{f.num}</span>
                      <span className={`skind k-${f.kind}`}>{KIND_TEXT[f.kind]}</span>
                      <span className="stext">{stepText(f.step)}</span>
                    </button>
                    <button
                      type="button"
                      className="iconbtn"
                      aria-label={`Move step ${f.num} up`}
                      disabled={k === 0}
                      onClick={() => {
                        setSteps(moveStep(p.steps, f.path, -1));
                        if (open) setSel(movedPath(f.path, -1, n));
                      }}
                    >
                      <Icon name="up" />
                    </button>
                    <button
                      type="button"
                      className="iconbtn"
                      aria-label={`Move step ${f.num} down`}
                      disabled={k >= n - 1}
                      onClick={() => {
                        setSteps(moveStep(p.steps, f.path, 1));
                        if (open) setSel(movedPath(f.path, 1, n));
                      }}
                    >
                      <Icon name="down" />
                    </button>
                    <button
                      type="button"
                      className="iconbtn"
                      aria-label={`Remove step ${f.num}`}
                      onClick={() => {
                        setSteps(removeStep(p.steps, f.path));
                        setSel(null);
                      }}
                      data-testid="ed-step-remove"
                    >
                      <Icon name="trash" />
                    </button>
                  </div>
                  {probs.map((t) => (
                    <span key={t} className="err-text small block" data-testid="ed-step-problem">
                      {problemBody(t)}
                    </span>
                  ))}
                  {open ? (
                    <div className="edbody">
                      <StepFields step={f.step} depth={f.depth} onChange={(s) => setSteps(replaceStep(p.steps, f.path, s))} />
                    </div>
                  ) : null}
                </li>
              );
            })}
          </ol>
          {!flat.length ? <p className="muted small">No steps yet. Add a set first: the voltage and the current limit.</p> : null}
          <div className="edadd">
            <select value={addKind} onChange={(e) => setAddKind(e.target.value as StepKind)} aria-label="Kind of step to add" data-testid="ed-add-kind">
              {KINDS.map((k) => (
                <option key={k} value={k}>
                  {KIND_TEXT[k]}: {KIND_HINT[k]}
                </option>
              ))}
            </select>
            <button type="button" className="btn sm" onClick={() => add(false)} disabled={flat.length >= MAX_STEPS} data-testid="ed-add">
              <Icon name="plus" /> {sel ? `Add after step ${flat.find((f) => samePath(f.path, sel))?.num ?? ''}` : 'Add at the end'}
            </button>
            {selStep && 'repeat' in selStep ? (
              <button type="button" className="btn sm" onClick={() => add(true)} disabled={flat.length >= MAX_STEPS || (addKind === 'repeat' && selDepth + 1 >= MAX_REPEAT_DEPTH)} data-testid="ed-add-inside">
                <Icon name="plus" /> Add inside the repeat
              </button>
            ) : null}
          </div>
          <span className="label">Abort (output off) when</span>
          <ConditionList list={p.abort_if ?? []} onChange={(l) => setP({ ...p, abort_if: l })} problems={g.abort_if} testId="ed-abort" empty="No abort conditions: the setpoints, the limits and the supply’s own protection still apply." addLabel="Add an abort condition" />
          <span className="label">End as done when</span>
          <ConditionList list={p.stop_if ?? []} onChange={(l) => setP({ ...p, stop_if: l })} problems={g.stop_if} testId="ed-stop" empty="No stop conditions: it runs to its last step. (A sweep stops at its compliance with one.)" addLabel="Add a stop condition" />
        </>
      )}
      {bytes > SIZE_WARN ? (
        <p className={`note ${bytes > 32 * 1024 ? 'bad' : 'warn'} small`} data-testid="ed-size">
          About {(bytes / 1024).toFixed(1)} KB: a program can be at most 32 KB once saved (with every default filled in, a little more than here).
        </p>
      ) : null}
      {error ? (
        <p className="note bad" role="alert" data-testid="ed-error">
          {error}
        </p>
      ) : null}
      <span className="label">Check it, or run it without saving</span>
      <CheckStart recordable request={cur ? { program: cur } : null} problem={cur ? null : parsed.error} testId="ed-run" onCheck={onCheck} onStarted={close} startLabel="Run without saving" showProblems={false} />
    </Modal>
  );
}
