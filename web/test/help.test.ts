// The help articles: every topic has a non-empty article and every article a topic; every link
// between articles points to a topic; every help button, dialog and help call in the UI names a
// topic; and every topic can be reached from the UI (or from the overview, which lists them all).
import { describe, expect, it } from 'vitest';
import { HELP_TOPICS, helpLinkTarget, isHelpTopic } from '../src/help/topics';

const ARTICLES = import.meta.glob('../src/help/*.md', { eager: true, query: '?raw', import: 'default' }) as Record<string, string>;
const SOURCES = import.meta.glob(['../src/**/*.tsx', '../src/**/*.ts', '!../src/help/**'], { eager: true, query: '?raw', import: 'default' }) as Record<string, string>;
const topics = Object.keys(HELP_TOPICS);
const article = (t: string) => ARTICLES[`../src/help/${t}.md`] ?? '';
const source = (f: string) => SOURCES[`../src/${f}`] ?? '';

/** The topics the UI opens: help="…" on cards and dialogs, topic="…" on help buttons, openHelp('…'). */
function topicsUsedInUi(): { file: string; topic: string }[] {
  const out: { file: string; topic: string }[] = [];
  for (const [file, text] of Object.entries(SOURCES)) {
    for (const m of text.matchAll(/\b(?:help|topic)="([^"]+)"|openHelp\('([^']+)'\)/g)) out.push({ file, topic: m[1] ?? m[2] });
  }
  return out;
}

describe('help articles', () => {
  it('has a non-empty article with a title for every topic', () => {
    for (const t of topics) {
      const md = article(t);
      expect(md.startsWith('# '), `${t}.md starts with its title`).toBe(true);
      // more than the title line
      expect(md.replace(/^# .*\n/, '').trim().length, `${t}.md has text`).toBeGreaterThan(200);
    }
  });

  it('has a topic for every article', () => {
    const files = Object.keys(ARTICLES);
    for (const f of files) expect(isHelpTopic(f.replace(/^.*\/|\.md$/g, '')), `${f} is in topics.ts`).toBe(true);
    expect(files.length).toBe(topics.length);
  });

  it('links only to existing topics', () => {
    for (const t of topics) {
      for (const m of article(t).matchAll(/\]\((help:[^)]*)\)/g)) expect(helpLinkTarget(m[1]), `${t}.md links to ${m[1]}`).not.toBeNull();
    }
  });

  it('lists every topic in the overview', () => {
    const md = article('overview');
    for (const t of topics) if (t !== 'overview') expect(md, `overview links to ${t}`).toContain(`](help:${t})`);
  });

  it('reads help links', () => {
    expect(helpLinkTarget('help:battery')).toBe('battery');
    expect(helpLinkTarget('help:settings-wifi')).toBe('settings-wifi');
    expect(helpLinkTarget('help:nothing')).toBeNull();
    expect(helpLinkTarget('https://ntfy.sh')).toBeNull();
    expect(helpLinkTarget(null)).toBeNull();
  });
});

describe('help in the UI', () => {
  const used = topicsUsedInUi();

  it('names only existing topics', () => {
    expect(used.length).toBeGreaterThan(10);
    for (const u of used) expect(isHelpTopic(u.topic), `${u.file} opens help "${u.topic}"`).toBe(true);
  });

  it('opens every topic from somewhere', () => {
    const opened = new Set(used.map((u) => u.topic));
    for (const t of topics) expect(opened.has(t), `the UI opens help "${t}"`).toBe(true);
  });

  it('has a help button on every screen and settings page', () => {
    const views = Object.keys(SOURCES).filter((f) => /\/views\/(Control|settings\/\w+Page|battery\/Battery|automation\/Automation|files\/Files)\.tsx$/.test(f));
    expect(views.length).toBe(13);
    const hasHelp = (text: string) => /\b(?:help|topic)="[^"]+"/.test(text);
    for (const f of views) {
      // the Automation screen is made of cards that each carry the help button
      const own = f.endsWith('Automation.tsx') ? ['QuickStart', 'Programs', 'AutoOff'].every((p) => hasHelp(source(`views/automation/${p}.tsx`))) : hasHelp(SOURCES[f]);
      expect(own, `${f} offers its help`).toBe(true);
    }
  });
});
