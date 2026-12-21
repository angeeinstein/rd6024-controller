/* The help articles: one Markdown file per screen in this folder (web/src/help/<topic>.md). A
   change to a screen updates its article in the same pull request (CLAUDE.md). */
export const HELP_TOPICS = {
  control: 'Control',
  battery: 'Battery',
  automation: 'Automation',
  files: 'Files',
  'settings-supply': 'Settings: Supply',
  'settings-limits': 'Settings: Limits',
  'settings-wifi': 'Settings: Wi-Fi',
  'settings-interfaces': 'Settings: Interfaces',
  'settings-mqtt': 'Settings: MQTT',
  'settings-notifications': 'Settings: Notifications',
  'settings-device': 'Settings: Device and firmware',
  'settings-appearance': 'Settings: Appearance',
} as const;

export type HelpTopic = keyof typeof HELP_TOPICS;
