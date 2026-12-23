/* The help articles: one Markdown file per screen in this folder (web/src/help/<topic>.md). A
   change to a screen updates its article in the same pull request (CLAUDE.md). An article links
   to another as [text](help:<topic>); the help sheet opens it in place. */
export const HELP_TOPICS = {
  overview: 'Getting started',
  control: 'Control',
  battery: 'Battery',
  automation: 'Automation',
  files: 'Files',
  'settings-supply': 'Settings: Supply',
  'settings-limits': 'Settings: Limits',
  'settings-wifi': 'Settings: Wi-Fi',
  'settings-interfaces': 'Settings: Interfaces',
  'settings-mqtt': 'Settings: MQTT',
  'settings-benchlink': 'Settings: Benchlink',
  'settings-notifications': 'Settings: Notifications',
  'settings-device': 'Settings: Device and firmware',
  'settings-appearance': 'Settings: Appearance',
} as const;

export type HelpTopic = keyof typeof HELP_TOPICS;

export function isHelpTopic(s: string): s is HelpTopic {
  return Object.prototype.hasOwnProperty.call(HELP_TOPICS, s);
}

/** The topic a link in an article points to ("help:battery"), or null for any other link. */
export function helpLinkTarget(href: string | null | undefined): HelpTopic | null {
  const m = /^help:([a-z-]+)$/.exec(href ?? '');
  return m && isHelpTopic(m[1]) ? m[1] : null;
}
