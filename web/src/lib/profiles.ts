/* Charge profiles as lists: by family, by id. Small on purpose: Settings › Device uses it too,
   without loading the Battery screen's logic (charge.ts). */
import type { ChemFamily, Profile } from '../api/types';

export const FAMILY_LABEL: Record<ChemFamily, string> = {
  lithium: 'Lithium',
  sodium: 'Sodium-ion',
  'lead-acid': 'Lead-acid',
  nickel: 'Nickel',
  capacitor: 'Supercapacitor',
  custom: 'Custom',
};
const FAMILY_ORDER: ChemFamily[] = ['lithium', 'sodium', 'lead-acid', 'nickel', 'capacitor', 'custom'];

export function profileOf(profiles: Profile[] | null | undefined, id: string | null | undefined): Profile | null {
  return profiles?.find((p) => p.id === id) ?? null;
}

/** Profiles grouped by family, in a fixed family order; inside, as the device sorted them. */
export function groupProfiles(list: Profile[]): { family: ChemFamily; label: string; profiles: Profile[] }[] {
  const out: { family: ChemFamily; label: string; profiles: Profile[] }[] = [];
  const known = new Set<string>(FAMILY_ORDER);
  for (const f of [...FAMILY_ORDER, ...new Set(list.map((p) => p.family).filter((f) => !known.has(f)))]) {
    const ps = list.filter((p) => p.family === f);
    if (ps.length) out.push({ family: f, label: FAMILY_LABEL[f] ?? f, profiles: ps });
  }
  return out;
}
